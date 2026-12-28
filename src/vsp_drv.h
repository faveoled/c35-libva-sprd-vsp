/* SPDX-License-Identifier: MIT */
/*
 * libva-sprd-vsp: VA-API video decode driver for UNISOC UMS9230 (VSP IP20)
 */

#ifndef VSP_DRV_H
#define VSP_DRV_H

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <va/va.h>
#include <va/va_backend.h>
#include <va/va_drmcommon.h>

/*
 * libva does not define VA_DRIVER_INIT_FUNC: every driver's build system is
 * expected to pass it in.  Without it the source would export a literal
 * symbol named "VA_DRIVER_INIT_FUNC", which libva never looks up.  Default to
 * the version-specific entry point matching the headers we compile against so
 * the generated alias block below never produces a duplicate definition.
 */
#ifndef VA_DRIVER_INIT_FUNC
#define VSP_VA_CAT_(a, b) a##b
#define VSP_VA_CAT(a, b) VSP_VA_CAT_(a, b)
#define VA_DRIVER_INIT_FUNC VSP_VA_CAT(__vaDriverInit_1_, VA_MINOR_VERSION)
#endif

#include "h264_bitstream.h"
#include "hevc_bitstream.h"
#include "vsp_backend.h"

#define VSP_DRV_VENDOR          "UNISOC UMS9230 VSP IP20 VA-API driver (libva-sprd-vsp 0.1.0)"
#define VSP_DRV_DEFAULT_LIBDIR  "/usr/lib/p30/vsp"

#define VSP_MAX_PROFILES        8
#define VSP_MAX_ENTRYPOINTS     2
#define VSP_MAX_CONFIG_ATTRIBS  8
#define VSP_MAX_IMAGE_FORMATS   2
#define VSP_MAX_SUBPIC_FORMATS  1
#define VSP_MAX_DISPLAY_ATTRIBS 1

#define VSP_MAX_CONFIGS         32
#define VSP_MAX_CONTEXTS        16
#define VSP_MAX_SURFACES        128
#define VSP_MAX_BUFFERS         256
#define VSP_MAX_IMAGES          64

#define VSP_MAX_WIDTH           1920
#define VSP_MAX_HEIGHT          1088
/*
 * Clients create tiny probe surfaces (mpv uses 16x16 for its HW uploader)
 * before the real picture size is known, so the floor must be low.  VSP IP20
 * has no meaningful lower bound of its own; the allocation is aligned to 16.
 */
#define VSP_MIN_WIDTH           16
#define VSP_MIN_HEIGHT          16

/* Object ID namespaces (non-zero, distinct high bits for easy debugging) */
#define VSP_ID_CONFIG_BASE      0x01000000U
#define VSP_ID_CONTEXT_BASE     0x02000000U
#define VSP_ID_SURFACE_BASE     0x04000000U
#define VSP_ID_BUFFER_BASE      0x08000000U
#define VSP_ID_IMAGE_BASE       0x10000000U

#define VSP_ALIGN(val, align)   (((val) + ((align) - 1U)) & ~((align) - 1U))

enum vsp_codec_id {
	VSP_CODEC_NONE = 0,
	VSP_CODEC_H264,
	VSP_CODEC_HEVC,
	VSP_CODEC_VP8,
	VSP_CODEC_VP9,
};

struct vsp_codec_caps {
	bool has_compat_shim;
	bool has_avc_lib;
	bool has_hevc_lib;
	bool has_vp8_lib;
	bool has_vp9_lib;
	bool advertise_wip;
	char lib_dir[512];
};

struct vsp_config {
	bool in_use;
	VAConfigID id;
	VAProfile profile;
	VAEntrypoint entrypoint;
	enum vsp_codec_id codec;
	uint32_t rt_format;
	bool vbr;
};

struct vsp_surface {
	bool in_use;
	VASurfaceID id;
	uint32_t width;
	uint32_t height;
	uint32_t coded_width;
	uint32_t coded_height;
	uint32_t stride;
	uint32_t uv_offset;
	/*
	 * Alignment of the active output layout.  H.264 writes 16-aligned
	 * (stride = ALIGN(w,16), UV at stride*ALIGN(h,16)); HEVC writes
	 * 64-aligned (720p uses 768 coded lines, 1080p uses 1088).  The
	 * DMA-BUF is always sized for the 64-aligned geometry.
	 */
	uint32_t layout_align;
	uint32_t rt_format;
	uint32_t fourcc;

	int dmabuf_fd;
	size_t alloc_size;
	void *cpu_map;
	bool is_uncached;
	bool imported_fd;
	bool exported;
	/* Native VSP reference when a previously exported layout differs. */
	int native_fd;
	bool native_uncached;
	void *native_map;
	uint32_t native_stride, native_uv;

	VASurfaceStatus status;
	uint64_t frame_seq;
};

struct vsp_buffer {
	bool in_use;
	VABufferID id;
	VAContextID context_id;
	VABufferType type;
	uint32_t element_size;
	uint32_t num_elements;
	size_t alloc_size;
	void *data;

	/* True when data was allocated here and must be freed on release. */
	bool owns_data;
	VACodedBufferSegment segment;

	/* Optional backing for vaDeriveImage / vaCreateImage */
	VASurfaceID derived_surface;
	bool mapped;

	/* vaAcquireBufferHandle export, (uintptr_t)-1 when not acquired */
	uintptr_t handle;
};

struct vsp_image {
	bool in_use;
	VAImageID id;
	VABufferID buf_id;
	VASurfaceID derived_surface;
	VAImage va_image;
};

/* Forward declaration for Milestone 3 VSP IP20 hardware session */
struct vsp_hw_session;

struct vsp_context {
	bool in_use;
	VAContextID id;
	VAConfigID config_id;
	VAProfile profile;
	enum vsp_codec_id codec;
	uint32_t picture_width;
	uint32_t picture_height;

	/* Render target tracking for BeginPicture -> RenderPicture -> EndPicture */
	bool in_picture;
	VASurfaceID current_target;
	VABufferID pic_param_buf;
	VABufferID iq_matrix_buf;
	VABufferID *slice_param_bufs;
	uint32_t num_slice_param_bufs;
	uint32_t cap_slice_param_bufs;
	VABufferID *slice_data_bufs;
	uint32_t num_slice_data_bufs;
	uint32_t cap_slice_data_bufs;

	/* Hardware decode session (NULL until initialized on first decode) */
	struct vsp_hw_session *hw;
	bool encoding, idr;
	unsigned bitrate, fps, peak, target, visible_w, visible_h;
	bool vbr;
	VABufferID coded;
	struct vsp_encoder *encoder;
	struct h264_annexb_buf annexb_buf;
	uint64_t decoded_frames;
};

struct vsp_driver_data {
	pthread_mutex_t lock;
	struct vsp_codec_caps caps;
	int debug_level;

	struct vsp_config configs[VSP_MAX_CONFIGS];
	struct vsp_context contexts[VSP_MAX_CONTEXTS];
	struct vsp_surface surfaces[VSP_MAX_SURFACES];
	struct vsp_buffer buffers[VSP_MAX_BUFFERS];
	struct vsp_image images[VSP_MAX_IMAGES];
};

/* Logging helper */
void vsp_log(const struct vsp_driver_data *drv, int level, const char *fmt, ...)
	__attribute__((format(printf, 3, 4)));

#endif /* VSP_DRV_H */
