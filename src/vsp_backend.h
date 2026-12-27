/* SPDX-License-Identifier: MIT */
/*
 * VSP IP20 hardware decode backend interface (UNISOC UMS9230 /dev/sprd_vsp)
 *
 * Independent of libva headers so it can be unit-tested and cross-compiled
 * cleanly alongside or independently of the VA-API frontend.
 */

#ifndef VSP_BACKEND_H
#define VSP_BACKEND_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct vsp_hw_session;

/*
 * Vendor decoder families.  Each maps to one libomx_*dec_hw_sprd.so and one
 * entrypoint prefix (H264Dec*, H265Dec*, VP8Dec*, VP9Dec*).  The ABI of those
 * libraries differs per family (callback arity, decode-input layout, whether
 * the bitstream is split per NAL); the differences are pinned by the verified
 * src/vsp/{avc,hevc,vp8,vp9}_smoke.py probes.
 */
enum vsp_hw_codec {
	VSP_HW_CODEC_H264 = 0,
	VSP_HW_CODEC_HEVC,
	VSP_HW_CODEC_VP8,
	VSP_HW_CODEC_VP9,
};

struct vsp_hw_config {
	const char *lib_dir;     /* NULL -> $P30_VSP_LIB_DIR or /usr/lib/p30/vsp */
	enum vsp_hw_codec codec;
	uint32_t width;          /* Visible picture width */
	uint32_t height;         /* Visible picture height */
	int debug_level;         /* 0=quiet, 1=errors/warnings, 2=verbose */
};

struct vsp_hw_surface_desc {
	uint32_t surface_id;     /* Opaque caller surface identifier */
	int dmabuf_fd;           /* DMA-BUF fd of linear NV12 surface */
	size_t alloc_size;       /* Total DMA-BUF byte size (page-aligned) */
	bool is_uncached;        /* True if allocated from system-uncached heap */
};

/*
 * Open and initialize a UNISOC VSP IP20 decode session for cfg->codec.
 * Loads libp30.so + the matching vendor codec library, runs its *DecInit,
 * allocates the workspace DMA-BUFs the verified probe uses, and maps them
 * into /dev/sprd_vsp IOVA space.
 */
int vsp_hw_create(const struct vsp_hw_config *cfg, struct vsp_hw_session **out);

/*
 * Decode one access unit into the target surface's DMA-BUF (zero-copy).
 *
 * For H.264/HEVC `data` is an Annex-B buffer and every NAL unit is submitted
 * separately, exactly as the vendor probes do.  For VP8/VP9 the whole frame
 * (including the uncompressed header) is submitted as a single packet.
 *
 * Automatically maps the target surface's DMA-BUF into VSP IOVA on first use,
 * caches the mapping across frames, tracks VSP reference holds via bind/unbind
 * callbacks, and retries once on -10 resolution-change status (and, for the
 * NAL-split codecs, on the used=0 first-slice-after-new-headers status).
 */
int vsp_hw_decode(struct vsp_hw_session *session,
		  const struct vsp_hw_surface_desc *target,
		  const uint8_t *data, size_t len,
		  uint32_t frame_id);

/*
 * Check whether the given parameter-set NALs need to be emitted for the
 * upcoming frame and update the session's cached comparison state.
 * `count` is 2 for H.264 (SPS, PPS) and 3 for HEVC (VPS, SPS, PPS).
 */
bool vsp_hw_need_headers(struct vsp_hw_session *session,
			 const uint8_t *const *hdrs, const size_t *lens,
			 int count, bool is_idr);

/*
 * Unmap and release a previously mapped surface slot (called when the VA-API
 * client destroys a VASurfaceID while the context is still alive).
 */
void vsp_hw_unmap_surface(struct vsp_hw_session *session, uint32_t surface_id);

/*
 * Tear down the VSP IP20 session: unmap all IOVAs, call *DecRelease, free
 * DMA-BUFs, and close dlopen handles.  The vendor's *DecReleaseRefBuffers
 * entrypoint is deliberately never called; see the note in vsp_backend.c.
 */
void vsp_hw_destroy(struct vsp_hw_session *session);

/*
 * Low-level DMA-BUF allocation/sync helpers shared with vsp_drv.c.
 */
int vsp_backend_dmabuf_alloc(size_t size, int *out_fd, bool *out_uncached);
int vsp_backend_dmabuf_sync(int fd, uint64_t flags);

struct vsp_encoder;
void vsp_enc_destroy(struct vsp_encoder *);
int vsp_enc_frame(struct vsp_encoder **, unsigned, unsigned, const uint8_t *,
                  unsigned, unsigned, size_t, uint8_t *, size_t, unsigned, unsigned, bool, bool, unsigned, bool, bool);

#endif /* VSP_BACKEND_H */
