/* SPDX-License-Identifier: MIT */
/*
 * UNISOC UMS9230 VSP IP20 hardware decode backend
 *
 * Ports the verified P30 /dev/sprd_vsp + libomx_*dec_hw_sprd.so lifecycle into
 * clean, zero-copy C.  The vendor ABI differs per codec family and is pinned
 * by the verified probes in src/vsp/{avc,hevc}_smoke.py:
 *
 *   H.264  libomx_avcdec_hw_sprd.so   H264DecInit/H264DecMemInit/
 *          H264Dec_SetCurRecPic/H264DecDecode/H264DecRelease
 *          Annex-B, one NAL per Decode call, capacity at inp+0xc4
 *   HEVC   libomx_hevcdec_hw_sprd.so  H265Dec* (note: "H265", not HEVC)
 *          Annex-B, one NAL per Decode call, capacity at inp+0xbc,
 *          slice type byte at inp+0xa0, SetCurRecPic takes an extra arg
 *   VP8    libomx_vpxdec_hw_sprd.so   VP8Dec* (5-arg Init, 5-arg SetCurRecPic,
 *          whole-frame packet, MemInit at create, ReleaseRefBuffers on teardown)
 *   VP9    libomx_vp9dec_hw_sprd.so   VP9Dec* (4-arg Init, 6-arg SetCurRecPic,
 *          whole-frame packet, system-uncached MemInit at create, inp+0xa8=3)
 *
 * Common to all four: runtime dlopen of libp30.so (RTLD_GLOBAL), system-uncached
 * DMA-BUF workspaces mapped into VSP IOVA space [0x20000000, 0x30000000),
 * bind/unbind-refcounted picture slots backed by caller VASurface DMA-BUFs,
 * and clean teardown.
 */

#include "vsp_backend.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <linux/dma-buf.h>
#include <linux/dma-heap.h>

/* ---------- /dev/sprd_vsp UAPI (matches src/vsp/sprd_vsp.c) ---------- */

#define SPRD_VPU_IOCTL_MAGIC    'm'
#define VPU_VERSION             _IO(SPRD_VPU_IOCTL_MAGIC, 10)
#define VPU_GET_IOVA            _IOWR(SPRD_VPU_IOCTL_MAGIC, 11, struct vpu_iommu_map_data)
#define VPU_FREE_IOVA           _IOW(SPRD_VPU_IOCTL_MAGIC, 12, struct vpu_iommu_map_data)

struct vpu_iommu_map_data {
	int32_t  fd;
	uint32_t pad;
	uint64_t size;
	uint64_t iova_addr;
	uint8_t  need_cache_sync;
	uint8_t  reserved[7];
};

_Static_assert(sizeof(struct vpu_iommu_map_data) == 32,
	       "vpu_iommu_map_data ABI size must be 32 bytes");

#define VSP_IOVA_MIN            0x20000000ULL
#define VSP_IOVA_MAX            0x30000000ULL
#define VSP_EXPECTED_IP_VER     20
#define VSP_BACKING_SIZE_H264   (2U << 20)
#define VSP_BACKING_SIZE_HEVC   (4U << 20)
#define VSP_BACKING_SIZE_VP8    (1U << 20)
#define VSP_BACKING_SIZE_VP9    (4U << 20)
/* The 64-bit C35 VP9 lib wants 0 here; the P30 build used 3. Non-zero values
 * make `write_glb_reg` set a different 0x61201020 mode and the VSP faults
 * (irq status 0x5044).  P30_VP9_REFS overrides for a sweep. */
#define VSP_VP9_INTERNAL_REFS   0U
#define VSP_SENTINEL_SIZE       256U
#define VSP_MAX_PICTURE_SLOTS   64
#define VSP_MAX_MV_SEGMENTS     8
#define VSP_MV_MIN_BLOCKS       16
#define VSP_DEFAULT_LIBDIR      "/usr/lib/p30/vsp"

#define VSP_PAGE_ALIGN(x)       (((x) + 4095ULL) & ~4095ULL)

/* ---------- Vendor codec Function Signatures ---------- */

typedef int  (*fn_dec_init)(void *handle, void *internal_mem, void *cfg, void *opts);
typedef int  (*fn_dec_init_vp8)(void *handle, void *internal_mem, void *cfg, void *opts,
				void *extra_opts);
typedef int  (*fn_dec_mem_init)(void *handle, void *desc);
typedef int  (*fn_dec_decode)(void *handle, void *inp, void *out);
typedef int  (*fn_dec_release)(void *handle);
typedef void (*fn_dec_release_ref)(void *handle);

/* H.264: (handle, y_virt, y_iova, token, frame_id, fd) */
typedef void (*fn_set_cur_rec_pic_h264)(void *handle, void *y_virt, void *y_iova,
					void *token, uint32_t frame_id, int fd);
/* HEVC: (handle, y_virt, y_iova, token, frame_id, fd) - same as H.264 */
typedef void (*fn_set_cur_rec_pic_h265)(void *handle, void *y_virt, void *y_iova,
					void *token, uint32_t frame_id, int fd);
/* VP8: (handle, y_virt, y_iova, token, frame_id) */
typedef void (*fn_set_cur_rec_pic_vp8)(void *handle, void *y_virt, void *y_iova,
				       void *token, uint32_t frame_id);
/* VP9: (handle, y_virt, y_iova, token, frame_id, reserved) */
typedef void (*fn_set_cur_rec_pic_vp9)(void *handle, void *y_virt, void *y_iova,
				       void *token, uint32_t frame_id,
				       uint32_t reserved);

/* ---------- Per-codec Family Description ---------- */

struct vsp_codec_ops {
	enum vsp_hw_codec codec;
	const char *lib_name;
	size_t backing_size;
	bool split_nals;          /* Annex-B, one Decode call per NAL */
	bool mem_init_at_create;  /* *DecMemInit once with the whole external arena */
	bool has_mv_arena;        /* vendor asks for per-picture MV scratch */

	const char *sym_init;
	const char *sym_mem_init;
	const char *sym_set_cur_rec_pic;
	const char *sym_decode;
	const char *sym_release;
	const char *sym_release_ref; /* optional: VP8DecReleaseRefBuffers only */
};

static const struct vsp_codec_ops vsp_codec_ops[] = {
	{
		.codec = VSP_HW_CODEC_H264,
		.lib_name = "libomx_avcdec_hw_sprd.so",
		.backing_size = VSP_BACKING_SIZE_H264,
		.split_nals = true,
		.mem_init_at_create = false,
		.has_mv_arena = true,
		.sym_init = "H264DecInit",
		.sym_mem_init = "H264DecMemInit",
		.sym_set_cur_rec_pic = "H264Dec_SetCurRecPic",
		.sym_decode = "H264DecDecode",
		.sym_release = "H264DecRelease",
		.sym_release_ref = NULL,
	},
	{
		.codec = VSP_HW_CODEC_HEVC,
		.lib_name = "libomx_hevcdec_hw_sprd.so",
		.backing_size = VSP_BACKING_SIZE_HEVC,
		.split_nals = true,
		.mem_init_at_create = false,
		.has_mv_arena = true,
		.sym_init = "H265DecInit",
		.sym_mem_init = "H265DecMemInit",
		.sym_set_cur_rec_pic = "H265Dec_SetCurRecPic",
		.sym_decode = "H265DecDecode",
		.sym_release = "H265DecRelease",
		.sym_release_ref = NULL,
	},
	{
		/* Whole compressed VP8 frame per packet; 5-arg init; ReleaseRefBuffers on teardown. */
		.codec = VSP_HW_CODEC_VP8,
		.lib_name = "libomx_vpxdec_hw_sprd.so",
		.backing_size = VSP_BACKING_SIZE_VP8,
		.split_nals = false,
		.mem_init_at_create = true,
		.has_mv_arena = false,
		.sym_init = "VP8DecInit",
		.sym_mem_init = "VP8DecMemInit",
		.sym_set_cur_rec_pic = "VP8DecSetCurRecPic",
		.sym_decode = "VP8DecDecode",
		.sym_release = "VP8DecRelease",
		.sym_release_ref = "VP8DecReleaseRefBuffers",
	},
	{
		/* Whole compressed VP9 frame per packet; requires system-uncached external arena. */
		.codec = VSP_HW_CODEC_VP9,
		.lib_name = "libomx_vp9dec_hw_sprd.so",
		.backing_size = VSP_BACKING_SIZE_VP9,
		.split_nals = false,
		.mem_init_at_create = true,
		.has_mv_arena = false,
		.sym_init = "VP9DecInit",
		.sym_mem_init = "VP9DecMemInit",
		.sym_set_cur_rec_pic = "VP9DecSetCurRecPic",
		.sym_decode = "VP9DecDecode",
		.sym_release = "VP9DecRelease",
		.sym_release_ref = NULL,
	},
};

static const struct vsp_codec_ops *vsp_ops_for(enum vsp_hw_codec codec)
{
	size_t i;

	for (i = 0; i < sizeof(vsp_codec_ops) / sizeof(vsp_codec_ops[0]); i++) {
		if (vsp_codec_ops[i].codec == codec)
			return &vsp_codec_ops[i];
	}
	return NULL;
}

/* ---------- Internal Buffers & Session State ---------- */

struct vsp_dma_buf {
	int fd;
	void *virt;
	uint64_t iova;
	size_t size;
	bool is_uncached;
	bool mapped_vsp;
};

struct vsp_pic_slot {
	bool in_use;
	bool deferred_free;
	uint32_t surface_id;
	int dup_fd;
	void *virt;
	uint64_t iova;
	size_t size;
	bool is_uncached;
	int ref_count;
};

struct vsp_hw_session {
	enum vsp_hw_codec codec;
	const struct vsp_codec_ops *ops;
	int debug_level;
	uint32_t width;
	uint32_t height;

	/* dlopen handles & resolved vendor symbols */
	void *compat_so;
	void *codec_so;
	fn_dec_init                dec_init;
	fn_dec_init_vp8            dec_init_vp8;
	fn_dec_mem_init            dec_mem_init;
	fn_dec_decode              dec_decode;
	fn_dec_release             dec_release;
	fn_dec_release_ref         dec_release_ref;
	fn_set_cur_rec_pic_h264    set_pic_h264;
	fn_set_cur_rec_pic_h265    set_pic_h265;
	fn_set_cur_rec_pic_vp8     set_pic_vp8;
	fn_set_cur_rec_pic_vp9     set_pic_vp9;

	/* Vendor decoder context & /dev/sprd_vsp fd owned by vendor library */
	void *backing;
	size_t backing_size;
	void *handle[16];
	int vsp_fd;
	bool initialized;
	bool destroying;

	/* Workspace DMA-BUFs mapped into vsp_fd */
	struct vsp_dma_buf bitstream;
	struct vsp_dma_buf extra;
	size_t extra_limit;
	struct vsp_dma_buf mv;
	/*
	 * Motion-vector scratch.  The vendor asks for a fresh block once per
	 * decoded picture (~640 KiB at 1080p H.264, ~160 KiB at 1080p HEVC)
	 * and never tells us when it is done with it, so the arena is used as
	 * a ring; see cb_alloc_mv().  Segments after the first exist only for
	 * a session whose frames turn out larger than the size chosen at
	 * create time.  mv_segment is -1 while only the primary arena is used.
	 */
	struct vsp_dma_buf mv_extra[VSP_MAX_MV_SEGMENTS];
	size_t mv_extra_used[VSP_MAX_MV_SEGMENTS];
	int mv_segment;
	size_t mv_used;

	/* Zero-copy surface slot table */
	struct vsp_pic_slot slots[VSP_MAX_PICTURE_SLOTS];
	uint64_t bind_count;
	uint64_t unbind_count;
	int callback_errors;

	/* Cached parameter sets so P/B frames do not re-send headers */
	uint8_t last_hdr[3][1024];
	size_t last_hdr_len[3];
	int last_hdr_count;
	bool have_sent_headers;
};

/* ---------- Logging ---------- */

static void backend_log(const struct vsp_hw_session *s, int level, const char *fmt, ...)
{
	int max_level = s ? s->debug_level : 1;
	va_list ap;

	if (level > max_level)
		return;

	fprintf(stderr, "libva-sprd-vsp[hw]: ");
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

/* ---------- Little-Endian Unaligned Helpers ---------- */

static inline void put_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xffU);
	p[1] = (uint8_t)((v >> 8) & 0xffU);
	p[2] = (uint8_t)((v >> 16) & 0xffU);
	p[3] = (uint8_t)((v >> 24) & 0xffU);
}

static inline void put_le64(uint8_t *p, uint64_t v)
{
	put_le32(p, (uint32_t)(v & 0xffffffffULL));
	put_le32(p + 4, (uint32_t)(v >> 32));
}

static inline uint32_t get_le32(const uint8_t *p)
{
	return (uint32_t)p[0] |
	       ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) |
	       ((uint32_t)p[3] << 24);
}

static inline int32_t get_le32s(const uint8_t *p)
{
	return (int32_t)get_le32(p);
}

/* ---------- DMA-BUF Heap & VSP IOVA Helpers ---------- */

static int dmabuf_alloc_heap(const char *heap_path, size_t size, int *out_fd)
{
	struct dma_heap_allocation_data alloc;
	int heap_fd;

	heap_fd = open(heap_path, O_RDWR | O_CLOEXEC);
	if (heap_fd < 0)
		return -errno;

	memset(&alloc, 0, sizeof(alloc));
	alloc.len = (uint64_t)size;
	alloc.fd_flags = O_RDWR | O_CLOEXEC;
	alloc.heap_flags = 0;

	if (ioctl(heap_fd, DMA_HEAP_IOCTL_ALLOC, &alloc) < 0) {
		int err = -errno;
		close(heap_fd);
		return err;
	}

	close(heap_fd);
	*out_fd = (int)alloc.fd;
	return 0;
}

int vsp_backend_dmabuf_alloc(size_t size, int *out_fd, bool *out_uncached)
{
	size_t aligned;
	int rc;

	if (!out_fd || size == 0)
		return -EINVAL;

	aligned = (size_t)VSP_PAGE_ALIGN(size);
	rc = dmabuf_alloc_heap("/dev/dma_heap/system-uncached", aligned, out_fd);
	if (rc == 0) {
		if (out_uncached)
			*out_uncached = true;
		return 0;
	}

	rc = dmabuf_alloc_heap("/dev/dma_heap/system", aligned, out_fd);
	if (rc == 0) {
		if (out_uncached)
			*out_uncached = false;
		return 0;
	}
	return rc;
}

int vsp_backend_dmabuf_sync(int fd, uint64_t flags)
{
	struct dma_buf_sync sync;

	if (fd < 0)
		return -EINVAL;
	sync.flags = flags;
	if (ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync) < 0)
		return -errno;
	return 0;
}

static int vsp_map_iova(int vsp_fd, int dmabuf_fd, size_t expected_size, uint64_t *out_iova)
{
	struct vpu_iommu_map_data req;

	if (vsp_fd < 0 || dmabuf_fd < 0 || !out_iova)
		return -EINVAL;

	memset(&req, 0, sizeof(req));
	req.fd = dmabuf_fd;
	req.need_cache_sync = 1;

	if (ioctl(vsp_fd, VPU_GET_IOVA, &req) < 0)
		return -errno;

	if (req.size != (uint64_t)expected_size ||
	    req.iova_addr < VSP_IOVA_MIN ||
	    req.iova_addr >= VSP_IOVA_MAX ||
	    req.size > VSP_IOVA_MAX - req.iova_addr ||
	    (req.iova_addr & 4095ULL) != 0) {
		/* Unmap invalid range defensively */
		ioctl(vsp_fd, VPU_FREE_IOVA, &req);
		return -ERANGE;
	}

	*out_iova = req.iova_addr;
	return 0;
}

static void vsp_unmap_iova(int vsp_fd, int dmabuf_fd, uint64_t iova, size_t size)
{
	struct vpu_iommu_map_data req;

	if (vsp_fd < 0 || iova == 0 || size == 0)
		return;

	memset(&req, 0, sizeof(req));
	req.fd = dmabuf_fd;
	req.size = (uint64_t)size;
	req.iova_addr = iova;
	(void)ioctl(vsp_fd, VPU_FREE_IOVA, &req);
}

static int vsp_dma_buf_init(struct vsp_hw_session *s, struct vsp_dma_buf *buf, size_t size)
{
	size_t aligned = (size_t)VSP_PAGE_ALIGN(size);
	int rc;

	memset(buf, 0, sizeof(*buf));
	buf->fd = -1;

	rc = vsp_backend_dmabuf_alloc(aligned, &buf->fd, &buf->is_uncached);
	if (rc < 0) {
		backend_log(s, 1, "DMA-BUF alloc (%zu bytes) failed: %s",
			    aligned, strerror(-rc));
		return rc;
	}

	buf->virt = mmap(NULL, aligned, PROT_READ | PROT_WRITE, MAP_SHARED, buf->fd, 0);
	if (buf->virt == MAP_FAILED) {
		rc = -errno;
		buf->virt = NULL;
		close(buf->fd);
		buf->fd = -1;
		return rc;
	}
	buf->size = aligned;

	rc = vsp_map_iova(s->vsp_fd, buf->fd, buf->size, &buf->iova);
	if (rc < 0) {
		backend_log(s, 1, "VPU_GET_IOVA (%zu bytes) failed: %s",
			    buf->size, strerror(-rc));
		munmap(buf->virt, buf->size);
		buf->virt = NULL;
		close(buf->fd);
		buf->fd = -1;
		return rc;
	}
	buf->mapped_vsp = true;

	backend_log(s, 2, "mapped workspace fd=%d iova=0x%llx size=%zu uncached=%d",
		    buf->fd, (unsigned long long)buf->iova, buf->size, buf->is_uncached);
	return 0;
}

static void vsp_dma_buf_unmap_vsp(struct vsp_hw_session *s, struct vsp_dma_buf *buf)
{
	if (buf->mapped_vsp && s->vsp_fd >= 0) {
		vsp_unmap_iova(s->vsp_fd, buf->fd, buf->iova, buf->size);
		buf->mapped_vsp = false;
		buf->iova = 0;
	}
}

static void vsp_dma_buf_close(struct vsp_dma_buf *buf)
{
	if (buf->virt) {
		munmap(buf->virt, buf->size);
		buf->virt = NULL;
	}
	if (buf->fd >= 0) {
		close(buf->fd);
		buf->fd = -1;
	}
	buf->size = 0;
}

/* ---------- Picture Slot Pool & Vendor Callbacks ---------- */

static struct vsp_pic_slot *find_slot_by_token(struct vsp_hw_session *s, void *token)
{
	int i;

	for (i = 0; i < VSP_MAX_PICTURE_SLOTS; i++) {
		if (s->slots[i].in_use && s->slots[i].virt == token)
			return &s->slots[i];
	}
	return NULL;
}

static int cb_bind_frame(void *opaque, void *picture_token)
{
	struct vsp_hw_session *s = opaque;
	struct vsp_pic_slot *slot;

	if (!s)
		return -1;

	slot = find_slot_by_token(s, picture_token);
	if (!slot) {
		s->callback_errors++;
		backend_log(s, 1, "cb_bind: unknown picture token %p", picture_token);
		return -1;
	}
	slot->ref_count++;
	s->bind_count++;
	return 0;
}

static void release_pic_slot(struct vsp_hw_session *s, struct vsp_pic_slot *slot);

static int cb_unbind_frame(void *opaque, void *picture_token)
{
	struct vsp_hw_session *s = opaque;
	struct vsp_pic_slot *slot;

	if (!s)
		return -1;

	slot = find_slot_by_token(s, picture_token);
	if (!slot || slot->ref_count <= 0) {
		s->callback_errors++;
		backend_log(s, 1, "cb_unbind: unbalanced release for token %p", picture_token);
		return -1;
	}
	slot->ref_count--;
	s->unbind_count++;
	if (slot->ref_count == 0 && slot->deferred_free && !s->destroying)
		release_pic_slot(s, slot);
	return 0;
}

static int cb_alloc_extra(void *opaque, uint32_t size)
{
	struct vsp_hw_session *s = opaque;
	uint64_t desc[10];
	int rc;

	if (!s)
		return -1;

	/* The VSP aperture is shared by all players. AVC/HEVC tell us the
	 * actual size before DecMemInit. Keep a live mapping stable, even
	 * when a later request exceeds it. Never resize an active DMA buffer. */
	if (!s->ops->mem_init_at_create && !s->extra.mapped_vsp &&
	    size && size <= s->extra_limit) {
		if (vsp_dma_buf_init(s, &s->extra, size) < 0) {
			s->callback_errors++;
			return -1;
		}
	}
	backend_log(s, 2, "cb_alloc_extra request=%u (capacity=%zu)", size, s->extra.size);
	if (size == 0 || (size_t)size > s->extra.size || s->extra.iova == 0) {
		s->callback_errors++;
		backend_log(s, 1, "cb_alloc_extra: request %u exceeds capacity %zu",
			    size, s->extra.size);
		return -1;
	}

	/*
	 * VP8 already bound the entire external arena via VP8DecMemInit at create
	 * time; its alloc_extra callback only validates the requested size and
	 * returns 0 (matching src/vsp/vp8_smoke.py).
	 */
	if (s->codec == VSP_HW_CODEC_VP8)
		return 0;

	/* *DecMemInit selects the second 40-byte memory descriptor (desc[5..7]) */
	memset(desc, 0, sizeof(desc));
	desc[5] = (uint64_t)(uintptr_t)s->extra.virt;
	desc[6] = s->extra.iova;
	desc[7] = (uint64_t)size;

	if (!s->extra.is_uncached)
		vsp_backend_dmabuf_sync(s->extra.fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_RW);

	rc = s->dec_mem_init(s->handle, desc);

	if (!s->extra.is_uncached)
		vsp_backend_dmabuf_sync(s->extra.fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_RW);

	if (rc != 0) {
		s->callback_errors++;
		backend_log(s, 1, "DecMemInit failed: rc=%d", rc);
	}
	return rc;
}

/*
 * The vendor asks for a per-picture motion-vector block through this
 * callback and never releases it, so each arena is used as a ring: blocks
 * are handed out back to back and the cursor restarts once the next one
 * would overrun.  The request size is constant for a given resolution
 * (~640 KiB at 1080p H.264, ~160 KiB at 1080p HEVC). Allocate a
 * 32-picture ring on the first callback, twice the 16-entry DPB.
 * Additional segments remain available for larger requests.
 */
static int mv_arena_alloc(struct vsp_dma_buf *arena, size_t *used,
			  size_t aligned, uint64_t *out_iova)
{
	if (arena->iova == 0 || aligned > arena->size)
		return -ENOSPC;

	if (*used + aligned > arena->size)
		*used = 0;

	*out_iova = arena->iova + *used;
	*used += aligned;
	return 0;
}

static int cb_alloc_mv(void *opaque, uint32_t size, uint64_t *out_iova)
{
	struct vsp_hw_session *s = opaque;
	size_t aligned, seg_size;
	int i;

	if (!s || !out_iova || size == 0)
		return -1;

	aligned = (size_t)VSP_PAGE_ALIGN(size);

	if (!s->mv.mapped_vsp) {
		if (aligned > (32U << 20) / 32 ||
		    vsp_dma_buf_init(s, &s->mv, aligned * 32) < 0) {
			s->callback_errors++;
			return -1;
		}
	}
	if (mv_arena_alloc(&s->mv, &s->mv_used, aligned, out_iova) == 0)
		goto out;

	for (i = 0; i <= s->mv_segment && i < VSP_MAX_MV_SEGMENTS; i++) {
		if (mv_arena_alloc(&s->mv_extra[i], &s->mv_extra_used[i],
				   aligned, out_iova) == 0)
			goto out;
	}

	if (s->mv_segment + 1 >= VSP_MAX_MV_SEGMENTS) {
		s->callback_errors++;
		backend_log(s, 1, "cb_alloc_mv: out of MV segments for %zu bytes", aligned);
		return -1;
	}

	seg_size = aligned * VSP_MV_MIN_BLOCKS;
	if (vsp_dma_buf_init(s, &s->mv_extra[s->mv_segment + 1], seg_size) < 0) {
		s->callback_errors++;
		return -1;
	}
	s->mv_segment++;
	backend_log(s, 1, "cb_alloc_mv: grew MV arena with a %zu-byte segment", seg_size);
	if (mv_arena_alloc(&s->mv_extra[s->mv_segment], &s->mv_extra_used[s->mv_segment],
			   aligned, out_iova) < 0) {
		s->callback_errors++;
		return -1;
	}

out:
	backend_log(s, 2, "cb_alloc_mv request=%u aligned=%zu used=%zu/%zu seg=%d",
		    size, aligned, s->mv_segment < 0 ? s->mv_used : s->mv_extra_used[s->mv_segment],
		    s->mv_segment < 0 ? s->mv.size : s->mv_extra[s->mv_segment].size,
		    s->mv_segment);
	return 0;
}

static struct vsp_pic_slot *get_or_map_surface_slot(struct vsp_hw_session *s,
						    const struct vsp_hw_surface_desc *desc)
{
	struct vsp_pic_slot *free_slot = NULL;
	int i, dup_fd, rc;
	void *virt;
	uint64_t iova = 0;

	for (i = 0; i < VSP_MAX_PICTURE_SLOTS; i++) {
		struct vsp_pic_slot *sl = &s->slots[i];
		if (sl->in_use && sl->surface_id == desc->surface_id)
			return sl;
		if (!sl->in_use && !free_slot)
			free_slot = sl;
	}

	/* A VA surface owns its DMA-BUF independently of the decoder.
	 * Between completed frames retain only two idle mappings per
	 * session. Never evict a vendor reference or pending release. */
	if (s->bind_count && !s->callback_errors) {
		unsigned idle = 0;
		for (i = 0; i < VSP_MAX_PICTURE_SLOTS; i++) {
			struct vsp_pic_slot *sl = &s->slots[i];
			if (sl->in_use && !sl->ref_count && !sl->deferred_free &&
			    ++idle > 2) {
				release_pic_slot(s, sl);
				if (!free_slot)
					free_slot = sl;
			}
		}
	}
	if (!free_slot) {
		backend_log(s, 1, "picture slot table full (%d slots)", VSP_MAX_PICTURE_SLOTS);
		return NULL;
	}

	dup_fd = fcntl(desc->dmabuf_fd, F_DUPFD_CLOEXEC, 0);
	if (dup_fd < 0)
		return NULL;

	virt = mmap(NULL, desc->alloc_size, PROT_READ | PROT_WRITE, MAP_SHARED, dup_fd, 0);
	if (virt == MAP_FAILED) {
		close(dup_fd);
		return NULL;
	}

	rc = vsp_map_iova(s->vsp_fd, dup_fd, desc->alloc_size, &iova);
	if (rc < 0) {
		backend_log(s, 1, "VPU_GET_IOVA failed for surface %#x: %s",
			    desc->surface_id, strerror(-rc));
		munmap(virt, desc->alloc_size);
		close(dup_fd);
		return NULL;
	}

	memset(free_slot, 0, sizeof(*free_slot));
	free_slot->in_use = true;
	free_slot->surface_id = desc->surface_id;
	free_slot->dup_fd = dup_fd;
	free_slot->virt = virt;
	free_slot->iova = iova;
	free_slot->size = desc->alloc_size;
	free_slot->is_uncached = desc->is_uncached;
	free_slot->ref_count = 0;

	backend_log(s, 2, "mapped surface %#x fd=%d iova=0x%llx size=%zu",
		    desc->surface_id, dup_fd, (unsigned long long)iova, desc->alloc_size);
	return free_slot;
}

static void release_pic_slot(struct vsp_hw_session *s, struct vsp_pic_slot *slot)
{
	if (!slot || !slot->in_use)
		return;
	if (s->vsp_fd >= 0 && slot->iova != 0)
		vsp_unmap_iova(s->vsp_fd, slot->dup_fd, slot->iova, slot->size);
	if (slot->virt)
		munmap(slot->virt, slot->size);
	if (slot->dup_fd >= 0)
		close(slot->dup_fd);
	memset(slot, 0, sizeof(*slot));
	slot->dup_fd = -1;
}

/* ---------- Annex-B NAL Splitter (local copy so vsp_backend.c is self-contained) ---------- */

static size_t find_sc(const uint8_t *data, size_t len, size_t start, size_t *sc_len)
{
	size_t i;

	for (i = start; i + 2 < len; i++) {
		if (data[i] == 0x00 && data[i + 1] == 0x00) {
			if (data[i + 2] == 0x01) {
				*sc_len = 3;
				return i;
			}
			if (i + 3 < len && data[i + 2] == 0x00 && data[i + 3] == 0x01) {
				*sc_len = 4;
				return i;
			}
		}
	}
	return len;
}

static bool next_nal(const uint8_t *data, size_t len, size_t *cursor,
		     const uint8_t **nal_ptr, size_t *nal_len)
{
	size_t sc_pos, sc_len = 0, nal_start, next_sc, next_sc_len = 0;

	if (*cursor >= len)
		return false;

	sc_pos = find_sc(data, len, *cursor, &sc_len);
	if (sc_pos >= len) {
		*cursor = len;
		return false;
	}

	nal_start = sc_pos + sc_len;
	next_sc = find_sc(data, len, nal_start, &next_sc_len);

	*nal_ptr = data + nal_start;
	*nal_len = next_sc - nal_start;
	*cursor = next_sc;
	return *nal_len > 0;
}

/* ---------- Public Backend API ---------- */

static bool verify_vsp_fd_target(int fd)
{
	char link_path[64];
	char target[128];
	ssize_t n;

	snprintf(link_path, sizeof(link_path), "/proc/self/fd/%d", fd);
	n = readlink(link_path, target, sizeof(target) - 1);
	if (n <= 0)
		return false;
	target[n] = '\0';
	return strcmp(target, "/dev/sprd_vsp") == 0;
}

static int vsp_session_alloc_workspace(struct vsp_hw_session *s,
				       const struct vsp_hw_config *cfg)
{
	uint64_t pixels = (uint64_t)cfg->width * (uint64_t)cfg->height;
	size_t bs_size, extra_size;
	int rc;

	if (s->codec == VSP_HW_CODEC_HEVC) {
		/* Matches src/vsp/hevc_smoke.py: stream 1 MiB,
		 * extra memory capped at 64/4 MiB. */
		bool high_res = pixels > 320ULL * 256ULL;

		bs_size = 1U << 20;
		extra_size = high_res ? 64U << 20 : 4U << 20;
	} else if (s->codec == VSP_HW_CODEC_VP9) {
		/* Matches src/vsp/vp9_smoke.py: 16 MiB uncached external arena for <=720p,
		 * 32 MiB for 1080p; no separate MV arena. */
		bs_size = (pixels > 1280ULL * 720ULL) ? (2U << 20) : (1U << 20);
		extra_size = (pixels > 1280ULL * 720ULL) ? (32U << 20) : (16U << 20);
	} else if (s->codec == VSP_HW_CODEC_VP8) {
		/* Matches src/vsp/vp8_smoke.py: 4 MiB external arena for <=320x256,
		 * scaled up for 720p/1080p; no separate MV arena. */
		bs_size = (pixels > 1280ULL * 720ULL) ? (2U << 20) : (1U << 20);
		extra_size = (pixels > 1280ULL * 720ULL) ? (16U << 20) :
			     (pixels > 320ULL * 256ULL)  ? (8U << 20)  : (4U << 20);
	} else if (pixels > 1280ULL * 720ULL) {
		bs_size = 2U << 20;
		extra_size = 16U << 20;
	} else if (pixels > 320ULL * 256ULL) {
		bs_size = 2U << 20;
		extra_size = 8U << 20;
	} else {
		bs_size = 1U << 20;
		extra_size = 4U << 20;
	}

	s->extra_limit = extra_size;
	rc = vsp_dma_buf_init(s, &s->bitstream, bs_size);
	if (rc < 0 || !s->ops->mem_init_at_create)
		return rc;
	rc = vsp_dma_buf_init(s, &s->extra, extra_size);
	if (rc < 0)
		return rc;

	if (s->codec == VSP_HW_CODEC_VP9 && !s->extra.is_uncached) {
		backend_log(s, 1, "VP9 requires /dev/dma_heap/system-uncached for external arena");
		return -ENODEV;
	}

	if (s->ops->mem_init_at_create) {
		uint64_t desc[10];

		memset(desc, 0, sizeof(desc));
		desc[5] = (uint64_t)(uintptr_t)s->extra.virt;
		desc[6] = s->extra.iova;
		desc[7] = (uint64_t)s->extra.size;

		if (!s->extra.is_uncached)
			vsp_backend_dmabuf_sync(s->extra.fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_RW);
		rc = s->dec_mem_init(s->handle, desc);
		if (!s->extra.is_uncached)
			vsp_backend_dmabuf_sync(s->extra.fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_RW);
		if (rc != 0) {
			backend_log(s, 1, "%s(create) failed: rc=%d", s->ops->sym_mem_init, rc);
			return -EIO;
		}
		backend_log(s, 2, "%s(create) ok: size=%zu iova=0x%llx uncached=%d",
			    s->ops->sym_mem_init, s->extra.size,
			    (unsigned long long)s->extra.iova, s->extra.is_uncached);
	}
	return 0;
}

int vsp_hw_create(const struct vsp_hw_config *cfg, struct vsp_hw_session **out)
{
	struct vsp_hw_session *s;
	const struct vsp_codec_ops *ops;
	const char *env_dir;
	const char *dir;
	char compat_path[PATH_MAX];
	char codec_path[PATH_MAX];
	uint64_t internal_mem[5];
	uint32_t cfg_words[32];
	uint32_t opts[32];
	uint32_t extra_opts[32];
	bool has_set_pic = false;
	int i, rc;
	int32_t vsp_fd, vsp_ip;

	if (!cfg || !out)
		return -EINVAL;

	ops = vsp_ops_for(cfg->codec);
	if (!ops)
		return -ENOTSUP;

	s = calloc(1, sizeof(*s));
	if (!s)
		return -ENOMEM;

	s->codec = cfg->codec;
	s->ops = ops;
	s->debug_level = cfg->debug_level;
	s->width = cfg->width;
	s->height = cfg->height;
	s->vsp_fd = -1;
	s->bitstream.fd = -1;
	s->extra.fd = -1;
	s->mv.fd = -1;
	s->mv_segment = -1;
	for (i = 0; i < VSP_MAX_MV_SEGMENTS; i++)
		s->mv_extra[i].fd = -1;
	for (i = 0; i < VSP_MAX_PICTURE_SLOTS; i++)
		s->slots[i].dup_fd = -1;

	env_dir = getenv("P30_VSP_LIB_DIR");
	dir = (cfg->lib_dir && cfg->lib_dir[0]) ? cfg->lib_dir :
	      (env_dir && env_dir[0]) ? env_dir : VSP_DEFAULT_LIBDIR;

	if (snprintf(compat_path, sizeof(compat_path), "%s/libp30.so", dir) >= (int)sizeof(compat_path) ||
	    snprintf(codec_path, sizeof(codec_path), "%s/%s", dir, ops->lib_name) >= (int)sizeof(codec_path)) {
		rc = -ENAMETOOLONG;
		goto err;
	}

	/* Load compat shim globally so vendor library resolves Android/Bionic symbols */
	s->compat_so = dlopen(compat_path, RTLD_NOW | RTLD_GLOBAL);
	if (!s->compat_so) {
		backend_log(s, 1, "dlopen(%s) failed: %s", compat_path, dlerror());
		rc = -ENOENT;
		goto err;
	}

	s->codec_so = dlopen(codec_path, RTLD_NOW | RTLD_LOCAL);
	if (!s->codec_so) {
		backend_log(s, 1, "dlopen(%s) failed: %s", codec_path, dlerror());
		rc = -ENOENT;
		goto err;
	}

	/* Resolve vendor entrypoints */
	if (cfg->codec == VSP_HW_CODEC_VP8)
		*(void **)(&s->dec_init_vp8) = dlsym(s->codec_so, ops->sym_init);
	else
		*(void **)(&s->dec_init) = dlsym(s->codec_so, ops->sym_init);
	*(void **)(&s->dec_mem_init) = dlsym(s->codec_so, ops->sym_mem_init);
	*(void **)(&s->dec_decode) = dlsym(s->codec_so, ops->sym_decode);
	*(void **)(&s->dec_release) = dlsym(s->codec_so, ops->sym_release);
	if (ops->sym_release_ref)
		*(void **)(&s->dec_release_ref) = dlsym(s->codec_so, ops->sym_release_ref);

	switch (cfg->codec) {
	case VSP_HW_CODEC_H264:
		*(void **)(&s->set_pic_h264) = dlsym(s->codec_so, ops->sym_set_cur_rec_pic);
		has_set_pic = (s->set_pic_h264 != NULL);
		break;
	case VSP_HW_CODEC_HEVC:
		*(void **)(&s->set_pic_h265) = dlsym(s->codec_so, ops->sym_set_cur_rec_pic);
		has_set_pic = (s->set_pic_h265 != NULL);
		break;
	case VSP_HW_CODEC_VP8:
		*(void **)(&s->set_pic_vp8) = dlsym(s->codec_so, ops->sym_set_cur_rec_pic);
		has_set_pic = (s->set_pic_vp8 != NULL);
		break;
	case VSP_HW_CODEC_VP9:
		*(void **)(&s->set_pic_vp9) = dlsym(s->codec_so, ops->sym_set_cur_rec_pic);
		has_set_pic = (s->set_pic_vp9 != NULL);
		break;
	}

	if ((cfg->codec == VSP_HW_CODEC_VP8 ? !s->dec_init_vp8 : !s->dec_init) ||
	    !s->dec_mem_init || !s->dec_decode || !s->dec_release || !has_set_pic ||
	    (ops->sym_release_ref && !s->dec_release_ref)) {
		backend_log(s, 1, "missing required vendor symbol in %s", codec_path);
		rc = -ENOSYS;
		goto err;
	}

	s->backing_size = ops->backing_size;
	s->backing = mmap(NULL, s->backing_size, PROT_READ | PROT_WRITE,
			  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (s->backing == MAP_FAILED) {
		s->backing = NULL;
		rc = -errno;
		goto err;
	}

	memset(internal_mem, 0, sizeof(internal_mem));
	internal_mem[0] = (uint64_t)(uintptr_t)s->backing;
	internal_mem[1] = 0;
	internal_mem[2] = (uint64_t)s->backing_size;

	memset(s->handle, 0, sizeof(s->handle));
	s->handle[1] = s;
	s->handle[2] = (void *)(uintptr_t)cb_bind_frame;
	s->handle[3] = (void *)(uintptr_t)cb_unbind_frame;
	s->handle[4] = (void *)(uintptr_t)cb_alloc_extra;
	if (ops->has_mv_arena)
		s->handle[5] = (void *)(uintptr_t)cb_alloc_mv;

	memset(cfg_words, 0, sizeof(cfg_words));
	memset(opts, 0, sizeof(opts));
	memset(extra_opts, 0, sizeof(extra_opts));

	if (cfg->codec == VSP_HW_CODEC_VP8)
		rc = s->dec_init_vp8(s->handle, internal_mem, cfg_words, opts, extra_opts);
	else
		rc = s->dec_init(s->handle, internal_mem, cfg_words, opts);
	if (rc != 0) {
		backend_log(s, 1, "%s failed: rc=%d", ops->sym_init, rc);
		rc = -EIO;
		goto err;
	}
	s->initialized = true;

	vsp_fd = get_le32s((const uint8_t *)s->backing + 8);
	vsp_ip = get_le32s((const uint8_t *)s->backing + 20);
	backend_log(s, 2, "%s ok: vsp_fd=%d ip=%d", ops->sym_init, vsp_fd, vsp_ip);

	if (vsp_fd < 0 || vsp_ip != VSP_EXPECTED_IP_VER || !verify_vsp_fd_target(vsp_fd)) {
		backend_log(s, 1, "unexpected vendor VSP context: fd=%d ip=%d", vsp_fd, vsp_ip);
		rc = -ENODEV;
		goto err;
	}
	s->vsp_fd = vsp_fd;

	if ((rc = vsp_session_alloc_workspace(s, cfg)) < 0)
		goto err;

	*out = s;
	return 0;

err:
	vsp_hw_destroy(s);
	return rc;
}

bool vsp_hw_need_headers(struct vsp_hw_session *s,
			 const uint8_t *const *hdrs, const size_t *lens,
			 int count, bool is_idr)
{
	bool changed;
	int i;

	if (!s || !hdrs || !lens || count <= 0 || count > 3)
		return true;

	changed = !s->have_sent_headers || is_idr || count != s->last_hdr_count;
	for (i = 0; i < count && !changed; i++) {
		if (!hdrs[i] || lens[i] > sizeof(s->last_hdr[i]) ||
		    lens[i] != s->last_hdr_len[i] ||
		    memcmp(s->last_hdr[i], hdrs[i], lens[i]) != 0)
			changed = true;
	}
	if (!changed)
		return false;

	for (i = 0; i < count; i++) {
		if (!hdrs[i] || lens[i] > sizeof(s->last_hdr[i]))
			return true;
		memcpy(s->last_hdr[i], hdrs[i], lens[i]);
		s->last_hdr_len[i] = lens[i];
	}
	s->last_hdr_count = count;
	s->have_sent_headers = true;
	return true;
}

static int decode_single_nal(struct vsp_hw_session *s,
			     struct vsp_pic_slot *slot,
			     const uint8_t *nal, size_t nal_len,
			     uint32_t frame_id)
{
	uint8_t *bs_dst = (uint8_t *)s->bitstream.virt;
	size_t packet_len = 4U + nal_len;
	uint8_t inp[256];
	uint8_t out[256];
	int attempt;

	if (packet_len + VSP_SENTINEL_SIZE > s->bitstream.size) {
		backend_log(s, 1, "NAL too large (%zu bytes) for bitstream buffer (%zu)",
			    nal_len, s->bitstream.size);
		return -EMSGSIZE;
	}

	if (!s->bitstream.is_uncached)
		vsp_backend_dmabuf_sync(s->bitstream.fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);

	/* 00 00 00 01 + NAL payload + 256-byte sentinel (00 00 00 01 + 252 zeros) */
	bs_dst[0] = 0x00;
	bs_dst[1] = 0x00;
	bs_dst[2] = 0x00;
	bs_dst[3] = 0x01;
	memcpy(bs_dst + 4, nal, nal_len);
	bs_dst[packet_len + 0] = 0x00;
	bs_dst[packet_len + 1] = 0x00;
	bs_dst[packet_len + 2] = 0x00;
	bs_dst[packet_len + 3] = 0x01;
	memset(bs_dst + packet_len + 4, 0, VSP_SENTINEL_SIZE - 4U);

	if (!s->bitstream.is_uncached)
		vsp_backend_dmabuf_sync(s->bitstream.fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);

	for (attempt = 0; attempt < 2; attempt++) {
		uint32_t used;
		int rc;

		memset(inp, 0, sizeof(inp));
		memset(out, 0, sizeof(out));

		put_le64(inp + 0x00, (uint64_t)(uintptr_t)s->bitstream.virt);
		put_le64(inp + 0x08, s->bitstream.iova);
		put_le32(inp + 0x10, (uint32_t)packet_len);

		if (s->codec == VSP_HW_CODEC_HEVC) {
			unsigned int nal_type = (unsigned int)(nal[0] >> 1) & 0x3fU;

			/* H265DecDecode copies +0xbc to BSM_CFG0 as the buffer
			 * capacity and reads +0xa0 as the caller's slice type.
			 * 3 is the IDR value; +0xa1 must stay zero or slice
			 * parsing is skipped (see hevc_smoke.py). */
			/* Input flags needed by this build's H265DecDecode. */
			put_le32(inp + 0xbc, (uint32_t)s->bitstream.size);
			put_le32(inp + 0x18, 1);
			put_le32(inp + 0x20, 1);
			put_le32(inp + 0x28, 1);
			inp[0xa0] = (nal_type == 19U || nal_type == 20U) ? 3U : 0U;
			inp[0xa1] = 0;
			inp[0xa2] = 0;
		} else {
			/* +0xc4 sets BSM_CFG0 buffer capacity in H264Dec_cfg_bsm */
			put_le32(inp + 0xc4, (uint32_t)s->bitstream.size);
		}

		if (s->codec == VSP_HW_CODEC_HEVC) {
			/* C35 build takes the same 6-argument layout as H.264:
			 * (handle, y_virt, y_iova, token, frame_id, fd). */
			s->set_pic_h265(s->handle,
					slot->virt,
					(void *)(uintptr_t)slot->iova,
					slot->virt,
					frame_id,
					slot->dup_fd);
		} else {
			s->set_pic_h264(s->handle,
					slot->virt,
					(void *)(uintptr_t)slot->iova,
					slot->virt,
					frame_id,
					slot->dup_fd);
		}

		rc = s->dec_decode(s->handle, inp, out);
		used = get_le32(inp + 0x10);

		backend_log(s, 2, "NAL=%u len=%zu attempt=%d rc=%d used=%u",
			    (unsigned int)(nal[0] & 0x1fU), packet_len, attempt, rc, used);

		/*
		 * Handle -10 resolution switch, or a used=0 "first slice after
		 * new parameter sets" status, by retrying the same NAL once.
		 */
		if ((rc == -10 || (rc == 0 && used == 0)) && attempt == 0) {
			backend_log(s, 2, "retrying NAL=%u after rc=%d used=%u",
				    (unsigned int)(nal[0] & 0x1fU), rc, used);
			continue;
		}

		if (rc != 0 || used != (uint32_t)packet_len || s->callback_errors > 0) {
			backend_log(s, 1, "Decode failed: NAL=%u rc=%d used=%u/%zu cb_err=%d",
				    (unsigned int)(nal[0] & 0x1fU), rc, used, packet_len,
				    s->callback_errors);
			return -EIO;
		}
		return 0;
	}

	return -EIO;
}

static int decode_whole_frame(struct vsp_hw_session *s,
			      struct vsp_pic_slot *slot,
			      const uint8_t *data, size_t len,
			      uint32_t frame_id)
{
	uint8_t *bs_dst = (uint8_t *)s->bitstream.virt;
	uint8_t inp[256];
	uint8_t out[256];
	size_t pad_len;
	int attempt;

	if (len + VSP_SENTINEL_SIZE > s->bitstream.size) {
		backend_log(s, 1, "frame too large (%zu bytes) for bitstream buffer (%zu)",
			    len, s->bitstream.size);
		return -EMSGSIZE;
	}

	if (!s->bitstream.is_uncached)
		vsp_backend_dmabuf_sync(s->bitstream.fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);

	memcpy(bs_dst, data, len);
	pad_len = s->bitstream.size - len;
	if (pad_len > 4096U)
		pad_len = 4096U;
	memset(bs_dst + len, 0, pad_len);

	if (!s->bitstream.is_uncached)
		vsp_backend_dmabuf_sync(s->bitstream.fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);

	for (attempt = 0; attempt < 2; attempt++) {
		int rc;

		memset(inp, 0, sizeof(inp));
		memset(out, 0, sizeof(out));

		put_le64(inp + 0x00, (uint64_t)(uintptr_t)s->bitstream.virt);
		put_le64(inp + 0x08, s->bitstream.iova);
		put_le32(inp + 0x10, (uint32_t)len);

		if (s->codec == VSP_HW_CODEC_VP9) {
			/* +0x18 flushes the decoder DPB (VP9DecDecode:
			 * `if (*(int *)(param_2 + 3) != 0) flush_dpb()`).
			 * Only on the first frame - flushing on every frame
			 * drops the references and inter frames fail with rc=-1. */
			put_le32(inp + 0x18, frame_id == 1 ? 1U : 0U);
			/* 32-bit MMDecInput has +0x20 = 1 as well (dump from the
			 * stock Codec2 stack); 64-bit layout shifts it to +0x28. */
			put_le32(inp + 0x20, 1);
			put_le32(inp + 0x28, 1);
			/* Number of internal reference frames; must be 0 on this build
			 * (see VSP_VP9_INTERNAL_REFS). */
			inp[0xa8] = (uint8_t)VSP_VP9_INTERNAL_REFS;
			inp[0xa9] = 0;
			inp[0xaa] = 0;
			put_le32(inp + 0xac, (uint32_t)s->bitstream.size);

			s->set_pic_vp9(s->handle,
				       slot->virt,
				       (void *)(uintptr_t)slot->iova,
				       slot->virt,
				       frame_id,
				       slot->dup_fd);
		} else {
			/* VP8: matches src/vsp/vp8_smoke.py */
			s->set_pic_vp8(s->handle,
				       slot->virt,
				       (void *)(uintptr_t)slot->iova,
				       slot->virt,
				       frame_id);
		}

		rc = s->dec_decode(s->handle, inp, out);

		if (s->codec == VSP_HW_CODEC_VP9) {
			uint32_t used = get_le32(inp + 0x10);
			uint32_t show = get_le32(out + 0x30);
			uint32_t out_w = get_le32(out + 0x18);
			uint32_t out_h = get_le32(out + 0x1c);
			backend_log(s, 2,
				    "VP9 frame=%u len=%zu attempt=%d rc=%d used=%u show=%u out=%ux%u show_flag=%u",
				    frame_id, len, attempt, rc, used, show, out_w, out_h,
				    (unsigned int)out[0x48]);
		} else {
			uint32_t show = get_le32(out + 0x28);
			uint32_t out_w = get_le32(out + 0x18);
			uint32_t out_h = get_le32(out + 0x1c);
			backend_log(s, 2,
				    "VP8 frame=%u len=%zu attempt=%d rc=%d show=%u out=%ux%u",
				    frame_id, len, attempt, rc, show, out_w, out_h);
		}

		if (rc == -10 && attempt == 0) {
			backend_log(s, 2, "retrying %s frame=%u after rc=-10",
				    s->codec == VSP_HW_CODEC_VP9 ? "VP9" : "VP8", frame_id);
			continue;
		}

		if (rc != 0 || s->callback_errors > 0) {
			backend_log(s, 1, "%s Decode failed: frame=%u len=%zu rc=%d cb_err=%d",
				    s->codec == VSP_HW_CODEC_VP9 ? "VP9" : "VP8",
				    frame_id, len, rc, s->callback_errors);
			return -EIO;
		}


		return 0;
	}

	return -EIO;
}

int vsp_hw_decode(struct vsp_hw_session *s,
		  const struct vsp_hw_surface_desc *target,
		  const uint8_t *data, size_t len,
		  uint32_t frame_id)
{
	struct vsp_pic_slot *slot;
	size_t cursor = 0;
	const uint8_t *nal = NULL;
	size_t nal_len = 0;
	int nal_count = 0;

	if (!s || !s->initialized || !target || !data || len == 0)
		return -EINVAL;

	slot = get_or_map_surface_slot(s, target);
	if (!slot)
		return -ENOMEM;

	if (slot->ref_count > 0) {
		backend_log(s, 1, "warning: decoding into surface %#x with ref_count=%d",
			    slot->surface_id, slot->ref_count);
	}

	if (!s->ops)
		return -ENOTSUP;

	if (!s->ops->split_nals)
		return decode_whole_frame(s, slot, data, len, frame_id);

	while (next_nal(data, len, &cursor, &nal, &nal_len)) {
		int rc = decode_single_nal(s, slot, nal, nal_len, frame_id);
		if (rc < 0)
			return rc;
		nal_count++;
	}

	if (nal_count == 0)
		return -EINVAL;

	return 0;
}

void vsp_hw_unmap_surface(struct vsp_hw_session *s, uint32_t surface_id)
{
	int i;

	if (!s)
		return;

	for (i = 0; i < VSP_MAX_PICTURE_SLOTS; i++) {
		if (s->slots[i].in_use && !s->slots[i].deferred_free &&
		    s->slots[i].surface_id == surface_id) {
			if (s->slots[i].ref_count > 0) {
				/* Keep our dup_fd/IOVA alive until vendor unbinds or destroy */
				s->slots[i].deferred_free = true;
				s->slots[i].surface_id = 0xffffffffU;
				backend_log(s, 2, "deferring unmap of surface %#x (ref_count=%d)",
					    surface_id, s->slots[i].ref_count);
				return;
			}
			release_pic_slot(s, &s->slots[i]);
			return;
		}
	}
}

void vsp_hw_destroy(struct vsp_hw_session *s)
{
	int i;

	if (!s)
		return;

	s->destroying = true;

	if (s->initialized) {
		/*
		 * Teardown order matters:
		 *  - VP8 explicitly requires VP8DecReleaseRefBuffers while the
		 *    picture slots and workspace are still mapped (vp8_smoke.py).
		 *  - Do NOT call H264Dec_ReleaseRefBuffers / H265Dec_ReleaseRefBuffers
		 *    / VP9DecReleaseRefBuffers; those paths rely on *DecRelease alone
		 *    (calling H264Dec_ReleaseRefBuffers first faulted at +0x114).
		 *  - *DecRelease still issues a final unbind callback, so the
		 *    slot pool must stay alive until after it returns.
		 */
		if (s->dec_release_ref)
			s->dec_release_ref(s->handle);

		vsp_dma_buf_unmap_vsp(s, &s->bitstream);
		vsp_dma_buf_unmap_vsp(s, &s->extra);
		vsp_dma_buf_unmap_vsp(s, &s->mv);
		for (i = 0; i < VSP_MAX_MV_SEGMENTS; i++)
			vsp_dma_buf_unmap_vsp(s, &s->mv_extra[i]);

		if (s->dec_release) {
			int rc = s->dec_release(s->handle);
			backend_log(s, 2, "DecRelease=%d binds=%llu unbinds=%llu cb_err=%d",
				    rc, (unsigned long long)s->bind_count,
				    (unsigned long long)s->unbind_count,
				    s->callback_errors);
		}
		s->initialized = false;
		s->vsp_fd = -1;
	}

	for (i = 0; i < VSP_MAX_PICTURE_SLOTS; i++)
		release_pic_slot(s, &s->slots[i]);

	vsp_dma_buf_close(&s->bitstream);
	vsp_dma_buf_close(&s->extra);
	vsp_dma_buf_close(&s->mv);
	for (i = 0; i < VSP_MAX_MV_SEGMENTS; i++)
		vsp_dma_buf_close(&s->mv_extra[i]);

	if (s->backing) {
		munmap(s->backing, s->backing_size);
		s->backing = NULL;
	}

	if (s->codec_so) {
		dlclose(s->codec_so);
		s->codec_so = NULL;
	}
	if (s->compat_so) {
		dlclose(s->compat_so);
		s->compat_so = NULL;
	}

	free(s);
}

/* P5Y6 AVC encoder, pinned 64-bit OMX ABI. One hardware session per
 * context. Stage NV12 so external surfaces never supply device addresses. */
struct vsp_encoder {
	struct vsp_hw_session dma;
	struct vsp_dma_buf stream, workspace, input;
	void *compat, *lib, *mem;
	uint64_t handle[32], desc[5], streams[128];
	int (*release)(void *);
	int (*header)(void *, void *, int);
	int (*encode)(void *, void *, void *);
	unsigned count, width, height;
	int64_t credit;
	unsigned last_rate;
	uint8_t headers[1024];
	size_t headers_size;
	bool ready;
};

static int enc_alloc(void *opaque, unsigned bytes, uint64_t *dst)
{
	struct vsp_encoder *e = opaque;
	if (bytes > e->workspace.size)
		return -1;
	dst[0] = (uintptr_t)e->workspace.virt;
	dst[1] = e->workspace.iova;
	dst[2] = e->workspace.size;
	return 0;
}

void vsp_enc_destroy(struct vsp_encoder *e)
{
	if (!e)
		return;
	vsp_dma_buf_unmap_vsp(&e->dma, &e->input);
	vsp_dma_buf_unmap_vsp(&e->dma, &e->stream);
	vsp_dma_buf_unmap_vsp(&e->dma, &e->workspace);
	if (e->ready)
		e->release(e->handle);
	vsp_dma_buf_close(&e->input);
	vsp_dma_buf_close(&e->stream);
	vsp_dma_buf_close(&e->workspace);
	if (e->lib)
		dlclose(e->lib);
	if (e->compat)
		dlclose(e->compat);
	free(e->mem);
	free(e);
}

static struct vsp_encoder *enc_open(unsigned w, unsigned h, unsigned rate, unsigned fps, bool hevc)
{
	struct vsp_encoder *e = calloc(1, sizeof(*e));
	if (!e)
		return NULL;
	e->input.fd = e->stream.fd = e->workspace.fd = e->dma.vsp_fd = -1;
	e->mem = calloc(1, 2 << 20);
	e->compat = dlopen("/usr/lib/p30/vsp/libp30.so", RTLD_NOW | RTLD_GLOBAL);
	e->lib = dlopen(hevc ? "/usr/lib/p30/vsp/libomx_hevcenc_hw_sprd.so" :
			"/usr/lib/p30/vsp/libomx_avcenc_hw_sprd.so", RTLD_NOW | RTLD_LOCAL);
	if (!e->compat || !e->lib || !e->mem)
		goto fail;
	int (*pre)(void *, void *) = dlsym(e->lib, hevc ? "H265EncPreInit" : "H264EncPreInit");
	int (*init)(void *, void *, void *, void *) = dlsym(e->lib, hevc ? "H265EncInit" : "H264EncInit");
	int (*set)(void *, void *) = dlsym(e->lib, hevc ? "H265EncSetConf" : "H264EncSetConf");
	e->release = dlsym(e->lib, hevc ? "H265EncRelease" : "H264EncRelease");
	e->header = dlsym(e->lib, hevc ? "H265EncGenHeader" : "H264EncGenHeader");
	e->encode = dlsym(e->lib, hevc ? "H265EncStrmEncode" : "H264EncStrmEncode");
	e->desc[0] = (uintptr_t)e->mem;
	e->desc[2] = 2 << 20;
	if (!pre || !init || !set || !e->release || !e->header || !e->encode ||
	    pre(e->handle, e->desc))
		goto fail;
	e->ready = true;
	e->width = w;
	e->height = h;
	int *state = e->mem;
	e->dma.vsp_fd = state[2];
	if (state[5] != 20 || e->dma.vsp_fd < 0 ||
	    vsp_dma_buf_init(&e->dma, &e->stream, 4 << 20) ||
	    vsp_dma_buf_init(&e->dma, &e->workspace, 4 << 20) ||
	    vsp_dma_buf_init(&e->dma, &e->input, 4 << 20))
		goto fail;
	e->handle[1] = (uintptr_t)e;
	e->handle[6] = (uintptr_t)enc_alloc;
	e->streams[0] = (uintptr_t)e->stream.virt;
	e->streams[32] = e->stream.iova;
	e->streams[64] = e->stream.size;
	unsigned info[32] = { w, h, w, h, 0, 0, 2 };
	unsigned options[16] = {0};
	unsigned conf[32] = { 1, rate, fps, 29, 0, 25, 27, [16] = 10, 40, 10, 40 };
	if (init(e->handle, e->streams, info, options) || set(e->handle, conf))
		goto fail;
	return e;
fail:
	vsp_enc_destroy(e);
	return NULL;
}

int vsp_enc_frame(struct vsp_encoder **slot, unsigned w, unsigned h,
		  const uint8_t *src, unsigned stride, unsigned uv, size_t size,
		  uint8_t *dst, size_t cap, unsigned rate, unsigned fps, bool idr,
		  bool vbr, unsigned peak, bool main_profile, bool hevc)
{
	if (!src || !dst || w < 160 || h < 96 || w > 1280 || h > 720 ||
	    (w & 1) || (h & 1) || stride < w || (uint64_t)stride * h > uv ||
	    uv + (uint64_t)stride * (h / 2) > size)
		return -1;
	if (rate < 64000 || rate > 20000000)
		rate = 3000000;
	if (!fps || fps > 60)
		fps = 30;
	if (idr || (*slot && ((*slot)->width != w || (*slot)->height != h))) {
		vsp_enc_destroy(*slot);
		*slot = NULL;
	}
	if (!*slot)
		*slot = enc_open(w, h, rate, fps, hevc);
	struct vsp_encoder *e = *slot;
	if (!e)
		return -1;
	unsigned pitch = (w + 15) & ~15U, lines = (h + 15) & ~15U;
	size_t plane = pitch * lines;
	uint8_t *base = e->input.virt;
	if (vsp_backend_dmabuf_sync(e->input.fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE))
		return -1;
	memset(base, 16, plane);
	memset(base + plane, 128, plane / 2);
	for (unsigned i = 0; i < h; ++i)
		memcpy(base + i * pitch, src + (size_t)i * stride, w);
	for (unsigned i = 0; i < h / 2; ++i)
		memcpy(base + plane + i * pitch, src + uv + (size_t)i * stride, w);
	if (vsp_backend_dmabuf_sync(e->input.fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE))
		return -1;
	uint64_t in[256] = { (uintptr_t)base, (uintptr_t)(base + plane), 0,
			      e->input.iova, e->input.iova + plane };
	/* Spend up to half a second of unused bits on more complex frames.
	 * The VSP accepts a new target in bits/s with each input buffer. */
	unsigned target = rate;
	if (vbr) {
		if (!peak)
			peak = rate + rate / 2;
		if (peak < target)
			peak = target;
		if (peak > 20000000)
			peak = 20000000;
		int64_t adjusted = rate + e->credit * 2;
		if (adjusted < 64000)
			adjusted = 64000;
		rate = adjusted > peak ? peak : (unsigned)adjusted;
	}
	unsigned params[] = { (uint64_t)e->count * 1000 / fps, 0, 0, w, h, 0, 0, rate, 2 };
	memcpy(in + 0xc0, params, sizeof(params));
	/* P5Y6 H264EncStrmEncode checks the change flag at byte 1648
	 * before consuming params[7]. Each update resets the rate model. */
	if (!e->count)
		e->last_rate = rate;
	if (!hevc && e->count && ((vbr && !(e->count % 15)) || (!vbr && e->last_rate != rate))) {
		((uint8_t *)in)[1648] = 1;
		e->last_rate = rate;
	}
	size_t used = 0, headers = 0;
	/* AVC requests SPS/PPS as 1,0. HEVC uses VPS/SPS/PPS as 0,1,2. */
	for (int i = e->count ? -1 : (hevc ? 2 : 1); i >= -1; --i) {
		int type = hevc && i >= 0 ? 2 - i : i;
		uint64_t out[128] = {0};
		int rc = type < 0 ? e->encode(e->handle, in, out) : e->header(e->handle, out, type);
		if (rc || out[0] != (uintptr_t)e->stream.virt || out[64] < (hevc ? 6u : 5u) ||
		    out[64] > e->stream.size || out[64] > cap - used)
			return -1;
		if (vsp_backend_dmabuf_sync(e->stream.fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ))
			return -1;
		memcpy(dst + used, e->stream.virt, out[64]);
		memcpy(dst + used, "\0\0\0\1", 4);
		used += out[64];
		if (i == 0)
			headers = used;
		if (vsp_backend_dmabuf_sync(e->stream.fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ))
			return -1;
		if (hevc && type >= 0 && ((dst[used - out[64] + 4] >> 1) & 63) != 32 + type)
			return -1;
	}
	unsigned nal = hevc ? (dst[headers + 4] >> 1) & 63 : dst[headers + 4] & 31;
	bool keyframe = hevc ? (nal == 19 || nal == 20) : nal == 5;
	if (hevc && !e->count) {
		if (headers > sizeof(e->headers) || !keyframe)
			return -1;
		memcpy(e->headers, dst, headers);
		e->headers_size = headers;
	}
	/* P5Y6 emits progressive I/P CAVLC with one slice group and no
	 * redundant pictures. This subset has identical Main slice syntax.
	 * Only adapt the known AVC SPS, never change an unknown profile. */
	if (!hevc && !e->count) {
		if (used < 8 || (dst[4] & 31) != 7 || dst[5] != 66)
			return -1;
		if (main_profile) {
			dst[5] = 77;
			dst[6] = 0;
		} else {
			dst[6] |= 0x40;
		}
		/* The vendor SPS can report level 2.0 even at 640x360p30. */
		unsigned mbs = (pitch / 16) * (lines / 16);
		unsigned level = mbs * fps > 108000 || (vbr ? peak : target) > 14000000 ? 32 : 31;
		if (dst[7] < level)
			dst[7] = level;
		if (headers < 8 || headers > sizeof(e->headers))
			return -1;
		memcpy(e->headers, dst, headers);
		e->headers_size = headers;
	} else if (e->count && keyframe) {
		/* Vendor periodic IDRs can arrive without a VA keyframe request.
		 * WebRTC needs a self-contained access unit for resolution parsing. */
		if (e->headers_size > cap - used)
			return -1;
		memmove(dst + e->headers_size, dst, used);
		memcpy(dst, e->headers, e->headers_size);
		used += e->headers_size;
	}
	if (vbr) {
		int64_t limit = target / 2;
		e->credit += (int64_t)target / fps - (int64_t)used * 8;
		if (e->credit > limit) e->credit = limit;
		if (e->credit < -limit) e->credit = -limit;
	}
	e->count++;
	return (int)used;
}
