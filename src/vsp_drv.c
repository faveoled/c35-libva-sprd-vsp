/* SPDX-License-Identifier: MIT */
/*
 * libva-sprd-vsp: VA-API driver entry points and core resource management
 * Target: UNISOC UMS9230 (T606) VSP IP20 on mainline Linux (/dev/sprd_vsp)
 */

#include "vsp_drv.h"

#include <errno.h>
#if defined(__GLIBC__)
#include <execinfo.h>
#endif
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <drm/drm_fourcc.h>
#include <linux/dma-buf.h>

#ifndef DRM_FORMAT_MOD_LINEAR
#define DRM_FORMAT_MOD_LINEAR 0ULL
#endif

#ifndef DRM_FORMAT_NV12
#define DRM_FORMAT_NV12 fourcc_code('N', 'V', '1', '2')
#endif

#ifndef DRM_FORMAT_R8
#define DRM_FORMAT_R8 fourcc_code('R', '8', ' ', ' ')
#endif

#ifndef DRM_FORMAT_GR88
#define DRM_FORMAT_GR88 fourcc_code('G', 'R', '8', '8')
#endif

/* ---------- Logging ---------- */

/*
 * Optional crash diagnostics for on-device debugging.  Set
 * P30_VSP_CRASH_TRACE=1 and the driver installs a SIGSEGV/SIGABRT handler that
 * dumps a backtrace before the process dies.  Off by default: a driver has no
 * business replacing a host application's signal handlers.
 */
static void vsp_crash_handler(int sig, siginfo_t *info, void *uctx)
{
#if defined(__GLIBC__)
	void *frames[32];
	int n;
#endif

	(void)uctx;
	dprintf(2, "\nlibva-sprd-vsp: caught signal %d at %p\n", sig, info ? info->si_addr : NULL);
#if defined(__GLIBC__)
	n = backtrace(frames, (int)(sizeof(frames) / sizeof(frames[0])));
	backtrace_symbols_fd(frames, n, 2);
#endif
	_exit(128 + sig);
}

static void vsp_install_crash_handler(void)
{
	const char *env = getenv("P30_VSP_CRASH_TRACE");
	struct sigaction sa;

	if (!env || env[0] != '1')
		return;

	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = vsp_crash_handler;
	sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGBUS, &sa, NULL);
	sigaction(SIGABRT, &sa, NULL);
}

void vsp_log(const struct vsp_driver_data *drv, int level, const char *fmt, ...)
{
	int max_level = drv ? drv->debug_level : 1;
	va_list ap;

	if (level > max_level)
		return;

	fprintf(stderr, "libva-sprd-vsp: ");
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

/* ---------- Runtime vendor library probing ---------- */

static bool vsp_file_readable(const char *dir, const char *filename)
{
	char path[PATH_MAX];
	int n;

	n = snprintf(path, sizeof(path), "%s/%s", dir, filename);
	if (n <= 0 || (size_t)n >= sizeof(path))
		return false;

	return access(path, R_OK) == 0;
}

static void vsp_probe_caps(struct vsp_driver_data *drv)
{
	const char *env_dir = getenv("P30_VSP_LIB_DIR");
	const char *env_wip = getenv("P30_VSP_ENABLE_WIP");
	const char *dir = (env_dir && env_dir[0]) ? env_dir : VSP_DRV_DEFAULT_LIBDIR;

	memset(&drv->caps, 0, sizeof(drv->caps));
	snprintf(drv->caps.lib_dir, sizeof(drv->caps.lib_dir), "%s", dir);

	drv->caps.has_compat_shim = vsp_file_readable(dir, "libp30.so");
	drv->caps.has_avc_lib = vsp_file_readable(dir, "libomx_avcdec_hw_sprd.so");
	drv->caps.has_hevc_lib = vsp_file_readable(dir, "libomx_hevcdec_hw_sprd.so");
	drv->caps.has_vp8_lib = vsp_file_readable(dir, "libomx_vpxdec_hw_sprd.so");
	drv->caps.has_vp9_lib = vsp_file_readable(dir, "libomx_vp9dec_hw_sprd.so");
	drv->caps.advertise_wip = (env_wip && strcmp(env_wip, "1") == 0);

	vsp_log(drv, 2, "lib_dir=%s compat=%d avc=%d hevc=%d vp8=%d vp9=%d wip=%d",
		drv->caps.lib_dir,
		drv->caps.has_compat_shim,
		drv->caps.has_avc_lib,
		drv->caps.has_hevc_lib,
		drv->caps.has_vp8_lib,
		drv->caps.has_vp9_lib,
		drv->caps.advertise_wip);
}

static enum vsp_codec_id vsp_profile_to_codec(VAProfile profile)
{
	switch (profile) {
	case VAProfileH264ConstrainedBaseline:
	case VAProfileH264Main:
	case VAProfileH264High:
		return VSP_CODEC_H264;
	case VAProfileHEVCMain:
		return VSP_CODEC_HEVC;
	case VAProfileVP8Version0_3:
		return VSP_CODEC_VP8;
	case VAProfileVP9Profile0:
		return VSP_CODEC_VP9;
	default:
		return VSP_CODEC_NONE;
	}
}

static bool vsp_codec_enabled(const struct vsp_driver_data *drv, enum vsp_codec_id codec)
{
	if (!drv->caps.has_compat_shim)
		return false;

	switch (codec) {
	case VSP_CODEC_H264:
		return drv->caps.has_avc_lib;
	case VSP_CODEC_HEVC:
		return drv->caps.has_hevc_lib;
	case VSP_CODEC_VP8:
		return drv->caps.has_vp8_lib;
	case VSP_CODEC_VP9:
		return drv->caps.has_vp9_lib;
	default:
		return false;
	}
}

/* ---------- Object table lookup helpers (caller holds drv->lock) ---------- */

static struct vsp_config *vsp_find_config(struct vsp_driver_data *drv, VAConfigID id)
{
	uint32_t idx;

	if (id < VSP_ID_CONFIG_BASE)
		return NULL;
	idx = id - VSP_ID_CONFIG_BASE;
	if (idx >= VSP_MAX_CONFIGS || !drv->configs[idx].in_use)
		return NULL;
	return &drv->configs[idx];
}

static struct vsp_context *vsp_find_context(struct vsp_driver_data *drv, VAContextID id)
{
	uint32_t idx;

	if (id < VSP_ID_CONTEXT_BASE)
		return NULL;
	idx = id - VSP_ID_CONTEXT_BASE;
	if (idx >= VSP_MAX_CONTEXTS || !drv->contexts[idx].in_use)
		return NULL;
	return &drv->contexts[idx];
}

static struct vsp_surface *vsp_find_surface(struct vsp_driver_data *drv, VASurfaceID id)
{
	uint32_t idx;

	if (id < VSP_ID_SURFACE_BASE)
		return NULL;
	idx = id - VSP_ID_SURFACE_BASE;
	if (idx >= VSP_MAX_SURFACES || !drv->surfaces[idx].in_use)
		return NULL;
	return &drv->surfaces[idx];
}

static struct vsp_buffer *vsp_find_buffer(struct vsp_driver_data *drv, VABufferID id)
{
	uint32_t idx;

	if (id < VSP_ID_BUFFER_BASE)
		return NULL;
	idx = id - VSP_ID_BUFFER_BASE;
	if (idx >= VSP_MAX_BUFFERS || !drv->buffers[idx].in_use)
		return NULL;
	return &drv->buffers[idx];
}

static struct vsp_image *vsp_find_image(struct vsp_driver_data *drv, VAImageID id)
{
	uint32_t idx;

	if (id < VSP_ID_IMAGE_BASE)
		return NULL;
	idx = id - VSP_ID_IMAGE_BASE;
	if (idx >= VSP_MAX_IMAGES || !drv->images[idx].in_use)
		return NULL;
	return &drv->images[idx];
}

static void vsp_surface_release_locked(struct vsp_surface *surf)
{
	if (!surf || !surf->in_use)
		return;
	if (surf->native_map)
		munmap(surf->native_map, surf->alloc_size);
	if (surf->native_fd >= 0)
		close(surf->native_fd);
	if (surf->cpu_map && surf->cpu_map != MAP_FAILED) {
		munmap(surf->cpu_map, surf->alloc_size);
		surf->cpu_map = NULL;
	}
	if (surf->dmabuf_fd >= 0) {
		close(surf->dmabuf_fd);
		surf->dmabuf_fd = -1;
	}
	memset(surf, 0, sizeof(*surf));
	surf->dmabuf_fd = -1;
}

static void vsp_buffer_release_locked(struct vsp_buffer *buf)
{
	if (!buf || !buf->in_use)
		return;
	if (buf->data && buf->owns_data)
		free(buf->data);
	if (buf->handle != (uintptr_t)-1)
		close((int)buf->handle);
	memset(buf, 0, sizeof(*buf));
	buf->handle = (uintptr_t)-1;
}

static void vsp_context_clear_picture_locked(struct vsp_context *ctx){
	ctx->in_picture = false;
	ctx->current_target = VA_INVALID_SURFACE;
	ctx->pic_param_buf = VA_INVALID_ID;
	ctx->iq_matrix_buf = VA_INVALID_ID;
	ctx->num_slice_param_bufs = 0;
	ctx->num_slice_data_bufs = 0;
}

/* PRIME clients can export before the first picture. Their pitch and UV
 * offset then remain fixed for the lifetime of that buffer. Never repack
 * in place: the firmware may still use this picture as a reference. */
static int vsp_prepare_target(struct vsp_driver_data *drv, struct vsp_surface *s,
			      uint32_t align,
			      struct vsp_hw_surface_desc *target)
{
	uint32_t pitch = VSP_ALIGN(s->width, align);
	uint32_t uv = pitch * VSP_ALIGN(s->height, align);

	if (!s->exported) {
		s->stride = pitch;
		s->uv_offset = uv;
		s->layout_align = align;
	} else if (s->native_fd < 0 && (s->stride != pitch || s->uv_offset != uv)) {
		if (vsp_backend_dmabuf_alloc(s->alloc_size, &s->native_fd,
					     &s->native_uncached))
			return -1;
		/* A late export followed by a CTB change may already have a
		 * mapping under this surface ID. Retire it before switching fds.
		 * The backend defers release of pictures still referenced. */
		for (int c = 0; c < VSP_MAX_CONTEXTS; c++) {
			if (drv->contexts[c].in_use && drv->contexts[c].hw)
				vsp_hw_unmap_surface(drv->contexts[c].hw, s->id);
		}
	}
	s->native_stride = pitch;
	s->native_uv = uv;
	target->surface_id = s->id;
	target->dmabuf_fd = s->native_fd < 0 ? s->dmabuf_fd : s->native_fd;
	target->alloc_size = s->alloc_size;
	target->is_uncached = s->native_fd < 0 ? s->is_uncached : s->native_uncached;
	return 0;
}

static int vsp_present_native(struct vsp_surface *s)
{
	uint8_t *dst, *src;
	uint32_t y, rows = (s->height + 1) / 2, width = (s->width + 1) & ~1U;
	int ret = 0;

	if (!s->native_map) {
		void *map = mmap(NULL, s->alloc_size, PROT_READ, MAP_SHARED, s->native_fd, 0);
		if (map == MAP_FAILED)
			return -1;
		s->native_map = map;
	}
	if (!s->cpu_map) {
		void *map = mmap(NULL, s->alloc_size, PROT_READ | PROT_WRITE,
				 MAP_SHARED, s->dmabuf_fd, 0);
		if (map == MAP_FAILED)
			return -1;
		s->cpu_map = map;
	}
	if (!s->native_uncached &&
	    vsp_backend_dmabuf_sync(s->native_fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ))
		return -1;
	if (!s->is_uncached &&
	    vsp_backend_dmabuf_sync(s->dmabuf_fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE)) {
		ret = -1;
		goto end_read;
	}
	dst = s->cpu_map;
	src = s->native_map;
	for (y = 0; y < s->height; y++)
		memcpy(dst + y * s->stride, src + y * s->native_stride, s->width);
	for (y = 0; y < rows; y++)
		memcpy(dst + s->uv_offset + y * s->stride,
		       src + s->native_uv + y * s->native_stride, width);
	if (!s->is_uncached &&
	    vsp_backend_dmabuf_sync(s->dmabuf_fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE))
		ret = -1;
end_read:
	if (!s->native_uncached &&
	    vsp_backend_dmabuf_sync(s->native_fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ))
		ret = -1;
	return ret;
}

static void vsp_context_release_locked(struct vsp_context *ctx)
{
	if (!ctx || !ctx->in_use)
		return;
	vsp_enc_destroy(ctx->encoder);
	if (ctx->hw) {
		vsp_hw_destroy(ctx->hw);
		ctx->hw = NULL;
	}
	h264_annexb_buf_free(&ctx->annexb_buf);
	free(ctx->slice_param_bufs);
	free(ctx->slice_data_bufs);
	memset(ctx, 0, sizeof(*ctx));
}

/* ---------- VA-API Config & Profile Queries ---------- */

static VAStatus vsp_QueryConfigProfiles(VADriverContextP ctx,
					VAProfile *profile_list,
					int *num_profiles)
{
	struct vsp_driver_data *drv = ctx->pDriverData;
	int n = 0;

	if (!profile_list || !num_profiles)
		return VA_STATUS_ERROR_INVALID_PARAMETER;

	pthread_mutex_lock(&drv->lock);

	if (vsp_codec_enabled(drv, VSP_CODEC_H264)) {
		/* VAProfileH264Baseline is deprecated in libva; clients that still
		 * request it are mapped to Constrained Baseline by vsp_profile_to_codec. */
		profile_list[n++] = VAProfileH264ConstrainedBaseline;
		profile_list[n++] = VAProfileH264Main;
		profile_list[n++] = VAProfileH264High;
	}
	if (vsp_codec_enabled(drv, VSP_CODEC_HEVC))
		profile_list[n++] = VAProfileHEVCMain;
	if (vsp_codec_enabled(drv, VSP_CODEC_VP8))
		profile_list[n++] = VAProfileVP8Version0_3;
	if (vsp_codec_enabled(drv, VSP_CODEC_VP9))
		profile_list[n++] = VAProfileVP9Profile0;

	pthread_mutex_unlock(&drv->lock);

	*num_profiles = n;
	return VA_STATUS_SUCCESS;
}

static bool enc_available(VAProfile profile)
{
	if (profile == VAProfileHEVCMain)
		return access("/usr/lib/p30/vsp/libomx_hevcenc_hw_sprd.so", R_OK) == 0;
	return (profile == VAProfileH264ConstrainedBaseline || profile == VAProfileH264Main) &&
	       access("/usr/lib/p30/vsp/libomx_avcenc_hw_sprd.so", R_OK) == 0;
}

static VAStatus vsp_QueryConfigEntrypoints(VADriverContextP ctx,
					   VAProfile profile,
					   VAEntrypoint *entrypoint_list,
					   int *num_entrypoints)
{
	struct vsp_driver_data *drv = ctx->pDriverData;
	enum vsp_codec_id codec = vsp_profile_to_codec(profile);

	if (!entrypoint_list || !num_entrypoints)
		return VA_STATUS_ERROR_INVALID_PARAMETER;

	pthread_mutex_lock(&drv->lock);
	if (codec == VSP_CODEC_NONE || !vsp_codec_enabled(drv, codec)) {
		pthread_mutex_unlock(&drv->lock);
		*num_entrypoints = 0;
		return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
	}
	pthread_mutex_unlock(&drv->lock);

	entrypoint_list[0] = VAEntrypointVLD;
	*num_entrypoints = 1;
	if (enc_available(profile))
		entrypoint_list[(*num_entrypoints)++] = VAEntrypointEncSlice;
	return VA_STATUS_SUCCESS;
}

static VAStatus vsp_GetConfigAttributes(VADriverContextP ctx,
					VAProfile profile,
					VAEntrypoint entrypoint,
					VAConfigAttrib *attrib_list,
					int num_attribs)
{
	struct vsp_driver_data *drv = ctx->pDriverData;
	enum vsp_codec_id codec = vsp_profile_to_codec(profile);
	int i;

	if (!attrib_list || num_attribs < 0)
		return VA_STATUS_ERROR_INVALID_PARAMETER;

	pthread_mutex_lock(&drv->lock);
	if (codec == VSP_CODEC_NONE || !vsp_codec_enabled(drv, codec)) {
		pthread_mutex_unlock(&drv->lock);
		return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
	}
	pthread_mutex_unlock(&drv->lock);

	if (entrypoint == VAEntrypointEncSlice && enc_available(profile)) {
		for (i = 0; i < num_attribs; ++i) {
			unsigned v = VA_ATTRIB_NOT_SUPPORTED;
			switch (attrib_list[i].type) {
			case VAConfigAttribRTFormat: v = VA_RT_FORMAT_YUV420; break;
			case VAConfigAttribRateControl: v = profile == VAProfileHEVCMain ? VA_RC_CBR : VA_RC_CBR | VA_RC_VBR; break;
			case VAConfigAttribEncPackedHeaders: v = 0; break;
			case VAConfigAttribEncMaxRefFrames: v = 1; break;
			case VAConfigAttribEncMaxSlices: v = 1; break;
			case VAConfigAttribMaxPictureWidth: v = 1280; break;
			case VAConfigAttribMaxPictureHeight: v = 720; break;
			default: break;
			}
			attrib_list[i].value = v;
		}
		return VA_STATUS_SUCCESS;
	}
	if (entrypoint != VAEntrypointVLD)
		return VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT;

	for (i = 0; i < num_attribs; i++) {
		switch (attrib_list[i].type) {
		case VAConfigAttribRTFormat:
			attrib_list[i].value = VA_RT_FORMAT_YUV420;
			break;
		case VAConfigAttribDecSliceMode:
			attrib_list[i].value = VA_DEC_SLICE_MODE_NORMAL;
			break;
		case VAConfigAttribDecProcessing:
			attrib_list[i].value = VA_DEC_PROCESSING_NONE;
			break;
		case VAConfigAttribMaxPictureWidth:
			attrib_list[i].value = VSP_MAX_WIDTH;
			break;
		case VAConfigAttribMaxPictureHeight:
			attrib_list[i].value = VSP_MAX_HEIGHT;
			break;
		default:
			attrib_list[i].value = VA_ATTRIB_NOT_SUPPORTED;
			break;
		}
	}

	return VA_STATUS_SUCCESS;
}

static VAStatus vsp_CreateConfig(VADriverContextP ctx,
				 VAProfile profile,
				 VAEntrypoint entrypoint,
				 VAConfigAttrib *attrib_list,
				 int num_attribs,
				 VAConfigID *config_id)
{
	struct vsp_driver_data *drv = ctx->pDriverData;
	enum vsp_codec_id codec = vsp_profile_to_codec(profile);
	uint32_t rt_format = VA_RT_FORMAT_YUV420;
	bool vbr = false;
	int i;

	if (!config_id || (num_attribs > 0 && !attrib_list))
		return VA_STATUS_ERROR_INVALID_PARAMETER;

	if (entrypoint != VAEntrypointVLD && !(entrypoint == VAEntrypointEncSlice && enc_available(profile)))
		return VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT;

	for (i = 0; i < num_attribs; i++) {
		if (entrypoint == VAEntrypointEncSlice && attrib_list[i].type == VAConfigAttribRateControl) {
			if (attrib_list[i].value != VA_RC_CBR && attrib_list[i].value != VA_RC_VBR)
				return VA_STATUS_ERROR_ATTR_NOT_SUPPORTED;
			if (profile == VAProfileHEVCMain && attrib_list[i].value != VA_RC_CBR)
				return VA_STATUS_ERROR_ATTR_NOT_SUPPORTED;
			vbr = attrib_list[i].value == VA_RC_VBR;
		}
		if (attrib_list[i].type == VAConfigAttribRTFormat) {
			if (!(attrib_list[i].value & VA_RT_FORMAT_YUV420))
				return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
			rt_format = VA_RT_FORMAT_YUV420;
		}
	}

	pthread_mutex_lock(&drv->lock);
	if (codec == VSP_CODEC_NONE || !vsp_codec_enabled(drv, codec)) {
		pthread_mutex_unlock(&drv->lock);
		return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
	}

	for (i = 0; i < VSP_MAX_CONFIGS; i++) {
		if (!drv->configs[i].in_use) {
			struct vsp_config *cfg = &drv->configs[i];
			cfg->in_use = true;
			cfg->id = VSP_ID_CONFIG_BASE + (VAConfigID)i;
			cfg->profile = profile;
			cfg->entrypoint = entrypoint;
			cfg->codec = codec;
			cfg->rt_format = rt_format;
			cfg->vbr = vbr;
			*config_id = cfg->id;
			pthread_mutex_unlock(&drv->lock);
			return VA_STATUS_SUCCESS;
		}
	}

	pthread_mutex_unlock(&drv->lock);
	return VA_STATUS_ERROR_ALLOCATION_FAILED;
}

static VAStatus vsp_DestroyConfig(VADriverContextP ctx, VAConfigID config_id)
{
	struct vsp_driver_data *drv = ctx->pDriverData;
	struct vsp_config *cfg;

	pthread_mutex_lock(&drv->lock);
	cfg = vsp_find_config(drv, config_id);
	if (!cfg) {
		pthread_mutex_unlock(&drv->lock);
		return VA_STATUS_ERROR_INVALID_CONFIG;
	}
	memset(cfg, 0, sizeof(*cfg));
	pthread_mutex_unlock(&drv->lock);
	return VA_STATUS_SUCCESS;
}

static VAStatus vsp_QueryConfigAttributes(VADriverContextP ctx,
					  VAConfigID config_id,
					  VAProfile *profile,
					  VAEntrypoint *entrypoint,
					  VAConfigAttrib *attrib_list,
					  int *num_attribs)
{
	struct vsp_driver_data *drv = ctx->pDriverData;
	struct vsp_config *cfg;

	if (!profile || !entrypoint || !attrib_list || !num_attribs)
		return VA_STATUS_ERROR_INVALID_PARAMETER;

	pthread_mutex_lock(&drv->lock);
	cfg = vsp_find_config(drv, config_id);
	if (!cfg) {
		pthread_mutex_unlock(&drv->lock);
		return VA_STATUS_ERROR_INVALID_CONFIG;
	}

	*profile = cfg->profile;
	*entrypoint = cfg->entrypoint;
	attrib_list[0].type = VAConfigAttribRTFormat;
	attrib_list[0].value = cfg->rt_format;
	*num_attribs = 1;
	if (cfg->entrypoint == VAEntrypointEncSlice) {
		attrib_list[1].type = VAConfigAttribRateControl;
		attrib_list[1].value = cfg->vbr ? VA_RC_VBR : VA_RC_CBR;
		*num_attribs = 2;
	}

	pthread_mutex_unlock(&drv->lock);
	return VA_STATUS_SUCCESS;
}

/* ---------- Surfaces (Linear NV12 DMA-BUF) ---------- */

static VAStatus vsp_QuerySurfaceAttributes(VADriverContextP ctx,
					   VAConfigID config,
					   VASurfaceAttrib *attrib_list,
					   unsigned int *num_attribs)
{
	struct vsp_driver_data *drv = ctx->pDriverData;
	VASurfaceAttrib attribs[6];
	unsigned int count = 0;

	if (!num_attribs)
		return VA_STATUS_ERROR_INVALID_PARAMETER;

	pthread_mutex_lock(&drv->lock);
	struct vsp_config *query_cfg = vsp_find_config(drv, config);
	if (!query_cfg) {
		pthread_mutex_unlock(&drv->lock);
		return VA_STATUS_ERROR_INVALID_CONFIG;
	}
	bool enc = query_cfg->entrypoint == VAEntrypointEncSlice;
	pthread_mutex_unlock(&drv->lock);

	memset(attribs, 0, sizeof(attribs));

	attribs[count].type = VASurfaceAttribPixelFormat;
	attribs[count].flags = VA_SURFACE_ATTRIB_GETTABLE | VA_SURFACE_ATTRIB_SETTABLE;
	attribs[count].value.type = VAGenericValueTypeInteger;
	attribs[count].value.value.i = VA_FOURCC_NV12;
	count++;

	attribs[count].type = VASurfaceAttribMinWidth;
	attribs[count].flags = VA_SURFACE_ATTRIB_GETTABLE;
	attribs[count].value.type = VAGenericValueTypeInteger;
	attribs[count].value.value.i = enc ? 160 : VSP_MIN_WIDTH;
	count++;

	attribs[count].type = VASurfaceAttribMaxWidth;
	attribs[count].flags = VA_SURFACE_ATTRIB_GETTABLE;
	attribs[count].value.type = VAGenericValueTypeInteger;
	attribs[count].value.value.i = enc ? 1280 : VSP_MAX_WIDTH;
	count++;

	attribs[count].type = VASurfaceAttribMinHeight;
	attribs[count].flags = VA_SURFACE_ATTRIB_GETTABLE;
	attribs[count].value.type = VAGenericValueTypeInteger;
	attribs[count].value.value.i = enc ? 96 : VSP_MIN_HEIGHT;
	count++;

	attribs[count].type = VASurfaceAttribMaxHeight;
	attribs[count].flags = VA_SURFACE_ATTRIB_GETTABLE;
	attribs[count].value.type = VAGenericValueTypeInteger;
	attribs[count].value.value.i = enc ? 720 : VSP_MAX_HEIGHT;
	count++;

	attribs[count].type = VASurfaceAttribMemoryType;
	attribs[count].flags = VA_SURFACE_ATTRIB_GETTABLE | VA_SURFACE_ATTRIB_SETTABLE;
	attribs[count].value.type = VAGenericValueTypeInteger;
	attribs[count].value.value.i =
		VA_SURFACE_ATTRIB_MEM_TYPE_VA | (enc ? VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME : 0);
	count++;

	if (!attrib_list) {
		*num_attribs = count;
		return VA_STATUS_SUCCESS;
	}

	if (*num_attribs < count) {
		*num_attribs = count;
		return VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
	}

	memcpy(attrib_list, attribs, count * sizeof(VASurfaceAttrib));
	*num_attribs = count;
	return VA_STATUS_SUCCESS;
}

static VAStatus vsp_CreateSurfaces2(VADriverContextP ctx,
				    unsigned int format,
				    unsigned int width,
				    unsigned int height,
				    VASurfaceID *surfaces,
				    unsigned int num_surfaces,
				    VASurfaceAttrib *attrib_list,
				    unsigned int num_attribs)
{
	struct vsp_driver_data *drv = ctx->pDriverData;
	uint32_t fourcc = VA_FOURCC_NV12;
	uint32_t coded_w, coded_h, stride, uv_offset;
	size_t plane_bytes, alloc_size;
	long page_sz;
	unsigned int i, created = 0;
	VASurfaceAttribExternalBuffers *external = NULL;
	int mem_type = VA_SURFACE_ATTRIB_MEM_TYPE_VA;

	if (!surfaces || num_surfaces == 0)
		return VA_STATUS_ERROR_INVALID_PARAMETER;
	if (format != VA_RT_FORMAT_YUV420) {
		vsp_log(drv, 1, "CreateSurfaces2: unsupported rt_format %#x (%ux%u x%u)",
			format, width, height, num_surfaces);
		return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
	}
	if (width < VSP_MIN_WIDTH || width > VSP_MAX_WIDTH ||
	    height < VSP_MIN_HEIGHT || height > VSP_MAX_HEIGHT) {
		vsp_log(drv, 1, "CreateSurfaces2: %ux%u out of range (%u..%u x %u..%u)",
			width, height, VSP_MIN_WIDTH, VSP_MAX_WIDTH,
			VSP_MIN_HEIGHT, VSP_MAX_HEIGHT);
		return VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED;
	}

	for (i = 0; i < num_attribs; i++) {
		if (!attrib_list)
			return VA_STATUS_ERROR_INVALID_PARAMETER;
		if (attrib_list[i].type == VASurfaceAttribExternalBufferDescriptor) {
			if (attrib_list[i].value.type != VAGenericValueTypePointer)
				return VA_STATUS_ERROR_INVALID_PARAMETER;
			external = attrib_list[i].value.value.p;
		} else if (attrib_list[i].type == VASurfaceAttribPixelFormat) {
			if (attrib_list[i].value.type != VAGenericValueTypeInteger)
				return VA_STATUS_ERROR_INVALID_PARAMETER;
			fourcc = (uint32_t)attrib_list[i].value.value.i;
			if (fourcc != VA_FOURCC_NV12)
				return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
		} else if (attrib_list[i].type == VASurfaceAttribMemoryType) {
			mem_type = attrib_list[i].value.value.i;
			if (mem_type != VA_SURFACE_ATTRIB_MEM_TYPE_VA &&
			    mem_type != VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME)
				return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
		}
	}

	/*
	 * UNISOC VSP IP20 writes linear NV12 into the caller's DMA-BUF.  The
	 * buffer is always sized for the widest (64-aligned) geometry so that a
	 * surface can serve either codec:
	 *   H.264: stride = ALIGN(w,16), UV at stride*ALIGN(h,16)
	 *          (verified: 320x256, 1280x720, 1920x1080 -> 1920x1088)
	 *   HEVC : stride = ALIGN(w,64), UV at stride*ALIGN(h,64)
	 *          (verified: 1280x720 -> 1280x768, 1920x1080 -> 1920x1088)
	 * The layout actually exported to the client is set by the decoding
	 * codec in vsp_prepare_target().
	 */
	coded_w = VSP_ALIGN(width, 64U);
	coded_h = VSP_ALIGN(height, 64U);
	stride = coded_w;
	uv_offset = stride * coded_h;
	plane_bytes = (size_t)stride * (size_t)coded_h * 3U / 2U;

	page_sz = sysconf(_SC_PAGESIZE);
	if (page_sz <= 0)
		page_sz = 4096;
	alloc_size = VSP_ALIGN(plane_bytes, (size_t)page_sz);
	/* Chrome passes a single linear NV12 DMA-BUF, including row padding.
	 * Only allow CPU staging for encoding. Never submit it as a decode target. */
	if (mem_type == VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME) {
		struct stat st;
		if (!external || num_surfaces != 1 || !external->buffers ||
		    external->num_buffers != 1 || external->num_planes != 2 ||
		    external->pixel_format != VA_FOURCC_NV12 || external->offsets[0] ||
		    external->pitches[0] != external->pitches[1] ||
		    external->pitches[0] < width || external->pitches[0] > 8192 ||
		    external->offsets[1] < height * external->pitches[0] ||
		    external->buffers[0] > INT_MAX || fstat((int)external->buffers[0], &st) ||
		    st.st_size <= 0 || st.st_size > 32 * 1024 * 1024 ||
		    external->offsets[1] + (uint64_t)external->pitches[1] * ((height+1)/2) > (uint64_t)st.st_size)
			return VA_STATUS_ERROR_INVALID_PARAMETER;
		stride = external->pitches[0];
		uv_offset = external->offsets[1];
		alloc_size = st.st_size;
		coded_w = stride;
		coded_h = uv_offset / stride;
	} else if (external) {
		return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
	}

	pthread_mutex_lock(&drv->lock);

	for (created = 0; created < num_surfaces; created++) {
		struct vsp_surface *surf = NULL;
		int dmabuf_fd = -1;
		bool is_uncached = false;
		int slot, rc;

		for (slot = 0; slot < VSP_MAX_SURFACES; slot++) {
			if (!drv->surfaces[slot].in_use) {
				surf = &drv->surfaces[slot];
				break;
			}
		}
		if (!surf)
			goto err_rollback;

		if (external) {
			dmabuf_fd = fcntl((int)external->buffers[0], F_DUPFD_CLOEXEC, 0);
			rc = dmabuf_fd < 0 ? -errno : 0;
		} else {
			rc = vsp_backend_dmabuf_alloc(alloc_size, &dmabuf_fd, &is_uncached);
		}
		if (rc < 0) {
			vsp_log(drv, 1, "DMA-BUF alloc (%zu bytes) failed: %s",
				alloc_size, strerror(-rc));
			goto err_rollback;
		}

		memset(surf, 0, sizeof(*surf));
		surf->in_use = true;
		surf->id = VSP_ID_SURFACE_BASE + (VASurfaceID)slot;
		surf->width = width;
		surf->height = height;
		surf->coded_width = coded_w;
		surf->coded_height = coded_h;
		surf->layout_align = 64;
		surf->stride = stride;
		surf->uv_offset = uv_offset;
		surf->rt_format = format;
		surf->fourcc = fourcc;
		surf->native_fd = -1;
		surf->imported_fd = external != NULL;
		surf->dmabuf_fd = dmabuf_fd;
		surf->alloc_size = alloc_size;
		surf->is_uncached = is_uncached;
		surf->status = VASurfaceReady;

		surfaces[created] = surf->id;
	}

	pthread_mutex_unlock(&drv->lock);
	return VA_STATUS_SUCCESS;

err_rollback:
	for (i = 0; i < created; i++) {
		struct vsp_surface *s = vsp_find_surface(drv, surfaces[i]);
		if (s)
			vsp_surface_release_locked(s);
		surfaces[i] = VA_INVALID_SURFACE;
	}
	pthread_mutex_unlock(&drv->lock);
	return VA_STATUS_ERROR_ALLOCATION_FAILED;
}

static VAStatus vsp_CreateSurfaces(VADriverContextP ctx,
				   int width,
				   int height,
				   int format,
				   int num_surfaces,
				   VASurfaceID *surfaces)
{
	if (width <= 0 || height <= 0 || num_surfaces <= 0)
		return VA_STATUS_ERROR_INVALID_PARAMETER;
	return vsp_CreateSurfaces2(ctx, (unsigned int)format,
				   (unsigned int)width, (unsigned int)height,
				   surfaces, (unsigned int)num_surfaces,
				   NULL, 0);
}

static VAStatus vsp_DestroySurfaces(VADriverContextP ctx,
				    VASurfaceID *surface_list,
				    int num_surfaces)
{
	struct vsp_driver_data *drv = ctx->pDriverData;
	int i;

	if (!surface_list || num_surfaces < 0)
		return VA_STATUS_ERROR_INVALID_PARAMETER;

	pthread_mutex_lock(&drv->lock);
	for (i = 0; i < num_surfaces; i++) {
		struct vsp_surface *surf = vsp_find_surface(drv, surface_list[i]);
		int c;
		if (!surf) {
			pthread_mutex_unlock(&drv->lock);
			return VA_STATUS_ERROR_INVALID_SURFACE;
		}
		for (c = 0; c < VSP_MAX_CONTEXTS; c++) {
			if (drv->contexts[c].in_use && drv->contexts[c].hw)
				vsp_hw_unmap_surface(drv->contexts[c].hw, surf->id);
		}
		vsp_surface_release_locked(surf);
	}
	pthread_mutex_unlock(&drv->lock);
	return VA_STATUS_SUCCESS;
}

static VAStatus vsp_SyncSurface(VADriverContextP ctx, VASurfaceID render_target)
{
	struct vsp_driver_data *drv = ctx->pDriverData;
	struct vsp_surface *surf;

	pthread_mutex_lock(&drv->lock);
	surf = vsp_find_surface(drv, render_target);
	if (!surf) {
		pthread_mutex_unlock(&drv->lock);
		return VA_STATUS_ERROR_INVALID_SURFACE;
	}
	/* Synchronous decode completes in vaEndPicture */
	surf->status = VASurfaceReady;
	pthread_mutex_unlock(&drv->lock);
	return VA_STATUS_SUCCESS;
}

static VAStatus vsp_QuerySurfaceStatus(VADriverContextP ctx,
				       VASurfaceID render_target,
				       VASurfaceStatus *status)
{
	struct vsp_driver_data *drv = ctx->pDriverData;
	struct vsp_surface *surf;

	if (!status)
		return VA_STATUS_ERROR_INVALID_PARAMETER;

	pthread_mutex_lock(&drv->lock);
	surf = vsp_find_surface(drv, render_target);
	if (!surf) {
		pthread_mutex_unlock(&drv->lock);
		return VA_STATUS_ERROR_INVALID_SURFACE;
	}
	*status = surf->status;
	pthread_mutex_unlock(&drv->lock);
	return VA_STATUS_SUCCESS;
}

static VAStatus vsp_QuerySurfaceError(VADriverContextP ctx,
				      VASurfaceID render_target,
				      VAStatus error_status,
				      void **error_info)
{
	(void)ctx;
	(void)render_target;
	(void)error_status;
	if (error_info)
		*error_info = NULL;
	return VA_STATUS_SUCCESS;
}

static VAStatus vsp_ExportSurfaceHandle(VADriverContextP ctx,
					VASurfaceID surface_id,
					uint32_t mem_type,
					uint32_t flags,
					void *descriptor)
{
	struct vsp_driver_data *drv = ctx->pDriverData;
	struct vsp_surface *surf;
	VADRMPRIMESurfaceDescriptor *desc = descriptor;
	int dup_fd;

	if (!desc)
		return VA_STATUS_ERROR_INVALID_PARAMETER;
	if (mem_type != VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2)
		return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;

	pthread_mutex_lock(&drv->lock);
	surf = vsp_find_surface(drv, surface_id);
	if (!surf || surf->dmabuf_fd < 0) {
		pthread_mutex_unlock(&drv->lock);
		return VA_STATUS_ERROR_INVALID_SURFACE;
	}

	dup_fd = fcntl(surf->dmabuf_fd, F_DUPFD_CLOEXEC, 0);
	if (dup_fd < 0) {
		pthread_mutex_unlock(&drv->lock);
		return VA_STATUS_ERROR_ALLOCATION_FAILED;
	}

	surf->exported = true;
	memset(desc, 0, sizeof(*desc));
	desc->fourcc = VA_FOURCC_NV12;
	desc->width = surf->width;
	desc->height = surf->height;

	desc->num_objects = 1;
	desc->objects[0].fd = dup_fd;
	desc->objects[0].size = (uint32_t)surf->alloc_size;
	desc->objects[0].drm_format_modifier = DRM_FORMAT_MOD_LINEAR;

	if (flags & VA_EXPORT_SURFACE_SEPARATE_LAYERS) {
		desc->num_layers = 2;

		desc->layers[0].drm_format = DRM_FORMAT_R8;
		desc->layers[0].num_planes = 1;
		desc->layers[0].object_index[0] = 0;
		desc->layers[0].offset[0] = 0;
		desc->layers[0].pitch[0] = surf->stride;

		desc->layers[1].drm_format = DRM_FORMAT_GR88;
		desc->layers[1].num_planes = 1;
		desc->layers[1].object_index[0] = 0;
		desc->layers[1].offset[0] = surf->uv_offset;
		desc->layers[1].pitch[0] = surf->stride;
	} else {
		/* VA_EXPORT_SURFACE_COMPOSED_LAYERS (default) */
		desc->num_layers = 1;
		desc->layers[0].drm_format = DRM_FORMAT_NV12;
		desc->layers[0].num_planes = 2;
		desc->layers[0].object_index[0] = 0;
		desc->layers[0].offset[0] = 0;
		desc->layers[0].pitch[0] = surf->stride;
		desc->layers[0].object_index[1] = 0;
		desc->layers[0].offset[1] = surf->uv_offset;
		desc->layers[0].pitch[1] = surf->stride;
	}

	pthread_mutex_unlock(&drv->lock);
	return VA_STATUS_SUCCESS;
}

static VAStatus vsp_CreateContext(VADriverContextP ctx,
				  VAConfigID config_id,
				  int picture_width,
				  int picture_height,
				  int flag,
				  VASurfaceID *render_targets,
				  int num_render_targets,
				  VAContextID *context)
{
	struct vsp_driver_data *drv = ctx->pDriverData;
	struct vsp_config *cfg;
	int i;

	(void)flag;
	(void)render_targets;
	(void)num_render_targets;

	if (!context || picture_width <= 0 || picture_height <= 0)
		return VA_STATUS_ERROR_INVALID_PARAMETER;

	pthread_mutex_lock(&drv->lock);
	cfg = vsp_find_config(drv, config_id);
	if (!cfg) {
		pthread_mutex_unlock(&drv->lock);
		return VA_STATUS_ERROR_INVALID_CONFIG;
	}

	/* Clients may create the decoder before allocating any surfaces. */
	if (cfg->entrypoint == VAEntrypointVLD &&
	    (picture_width > VSP_MAX_WIDTH || picture_height > VSP_MAX_HEIGHT)) {
		pthread_mutex_unlock(&drv->lock);
		return VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED;
	}

	for (i = 0; i < VSP_MAX_CONTEXTS; i++) {
		if (!drv->contexts[i].in_use) {
			struct vsp_context *vctx = &drv->contexts[i];
			memset(vctx, 0, sizeof(*vctx));
			vctx->in_use = true;
			vctx->id = VSP_ID_CONTEXT_BASE + (VAContextID)i;
			vctx->config_id = config_id;
			vctx->encoding = cfg->entrypoint == VAEntrypointEncSlice;
			vctx->profile = cfg->profile;
			vctx->vbr = cfg->vbr;
			vctx->codec = cfg->codec;
			vctx->picture_width = (uint32_t)picture_width;
			vctx->picture_height = (uint32_t)picture_height;
			vsp_context_clear_picture_locked(vctx);
			*context = vctx->id;
			pthread_mutex_unlock(&drv->lock);
			return VA_STATUS_SUCCESS;
		}
	}

	pthread_mutex_unlock(&drv->lock);
	return VA_STATUS_ERROR_ALLOCATION_FAILED;
}

static VAStatus vsp_DestroyContext(VADriverContextP ctx, VAContextID context)
{
	struct vsp_driver_data *drv = ctx->pDriverData;
	struct vsp_context *vctx;

	pthread_mutex_lock(&drv->lock);
	vctx = vsp_find_context(drv, context);
	if (!vctx) {
		pthread_mutex_unlock(&drv->lock);
		return VA_STATUS_ERROR_INVALID_CONTEXT;
	}
	vsp_context_release_locked(vctx);
	pthread_mutex_unlock(&drv->lock);
	return VA_STATUS_SUCCESS;
}

/* ---------- Buffers ---------- */

static VAStatus vsp_CreateBuffer(VADriverContextP ctx,
				 VAContextID context,
				 VABufferType type,
				 unsigned int size,
				 unsigned int num_elements,
				 void *data,
				 VABufferID *buf_id)
{
	struct vsp_driver_data *drv = ctx->pDriverData;
	size_t total_size;
	void *mem;
	int i;

	if (!buf_id || size == 0 || num_elements == 0)
		return VA_STATUS_ERROR_INVALID_PARAMETER;

	/* Only the buffers the supported codecs consume are accepted; letting
	 * arbitrary types through would silently exhaust the fixed pool. */
	switch (type) {
	case VAPictureParameterBufferType:
	case VAIQMatrixBufferType:
	case VAProbabilityBufferType:
	case VASliceParameterBufferType:
	case VASliceDataBufferType:
	case VAEncCodedBufferType:
	case VAEncSequenceParameterBufferType:
	case VAEncPictureParameterBufferType:
	case VAEncSliceParameterBufferType:
	case VAEncMiscParameterBufferType:
	case VAImageBufferType:
		break;
	default:
		return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
	}

	if ((size_t)size > SIZE_MAX / (size_t)num_elements)
		return VA_STATUS_ERROR_ALLOCATION_FAILED;
	total_size = (size_t)size * (size_t)num_elements;

	mem = calloc(1, total_size);
	if (!mem)
		return VA_STATUS_ERROR_ALLOCATION_FAILED;
	if (data)
		memcpy(mem, data, total_size);

	pthread_mutex_lock(&drv->lock);
	for (i = 0; i < VSP_MAX_BUFFERS; i++) {
		if (!drv->buffers[i].in_use) {
			struct vsp_buffer *buf = &drv->buffers[i];
			memset(buf, 0, sizeof(*buf));
			buf->in_use = true;
			buf->id = VSP_ID_BUFFER_BASE + (VABufferID)i;
			buf->context_id = context;
			buf->type = type;
			buf->element_size = size;
			buf->num_elements = num_elements;
			buf->alloc_size = total_size;
			buf->data = mem;
			buf->owns_data = true;
			buf->derived_surface = VA_INVALID_SURFACE;
			buf->handle = (uintptr_t)-1;
			*buf_id = buf->id;
			pthread_mutex_unlock(&drv->lock);
			return VA_STATUS_SUCCESS;
		}
	}
	pthread_mutex_unlock(&drv->lock);

	free(mem);
	return VA_STATUS_ERROR_ALLOCATION_FAILED;
}

static VAStatus vsp_BufferSetNumElements(VADriverContextP ctx,
					 VABufferID buf_id,
					 unsigned int num_elements)
{
	struct vsp_driver_data *drv = ctx->pDriverData;
	struct vsp_buffer *buf;
	size_t needed;

	if (num_elements == 0)
		return VA_STATUS_ERROR_INVALID_PARAMETER;

	pthread_mutex_lock(&drv->lock);
	buf = vsp_find_buffer(drv, buf_id);
	if (!buf) {
		pthread_mutex_unlock(&drv->lock);
		return VA_STATUS_ERROR_INVALID_BUFFER;
	}
	if ((size_t)buf->element_size > SIZE_MAX / (size_t)num_elements) {
		pthread_mutex_unlock(&drv->lock);
		return VA_STATUS_ERROR_ALLOCATION_FAILED;
	}
	needed = (size_t)buf->element_size * (size_t)num_elements;
	if (needed > buf->alloc_size) {
		pthread_mutex_unlock(&drv->lock);
		return VA_STATUS_ERROR_INVALID_PARAMETER;
	}
	buf->num_elements = num_elements;
	pthread_mutex_unlock(&drv->lock);
	return VA_STATUS_SUCCESS;
}

static VAStatus vsp_MapBuffer(VADriverContextP ctx, VABufferID buf_id, void **pbuf)
{
	struct vsp_driver_data *drv = ctx->pDriverData;
	struct vsp_buffer *buf;

	if (!pbuf)
		return VA_STATUS_ERROR_INVALID_PARAMETER;

	pthread_mutex_lock(&drv->lock);
	buf = vsp_find_buffer(drv, buf_id);
	if (!buf) {
		pthread_mutex_unlock(&drv->lock);
		return VA_STATUS_ERROR_INVALID_BUFFER;
	}

	if (buf->derived_surface != VA_INVALID_SURFACE) {
		struct vsp_surface *surf = vsp_find_surface(drv, buf->derived_surface);
		if (!surf || surf->dmabuf_fd < 0) {
			pthread_mutex_unlock(&drv->lock);
			return VA_STATUS_ERROR_INVALID_SURFACE;
		}
		if (!surf->cpu_map) {
			void *addr = mmap(NULL, surf->alloc_size,
					  PROT_READ | PROT_WRITE, MAP_SHARED,
					  surf->dmabuf_fd, 0);
			if (addr == MAP_FAILED) {
				pthread_mutex_unlock(&drv->lock);
				return VA_STATUS_ERROR_ALLOCATION_FAILED;
			}
			surf->cpu_map = addr;
		}
		if (!surf->is_uncached)
			vsp_backend_dmabuf_sync(surf->dmabuf_fd,
						DMA_BUF_SYNC_START | DMA_BUF_SYNC_RW);
		buf->data = surf->cpu_map;
	}

	buf->mapped = true;
	*pbuf = buf->type == VAEncCodedBufferType ? &buf->segment : buf->data;
	pthread_mutex_unlock(&drv->lock);
	return VA_STATUS_SUCCESS;
}

static VAStatus vsp_BufferInfo(VADriverContextP ctx, VABufferID buf_id,
			       VABufferType *type, unsigned int *size,
			       unsigned int *num_elements)
{
	struct vsp_driver_data *drv = ctx->pDriverData;
	struct vsp_buffer *buf;

	if (!type || !size || !num_elements)
		return VA_STATUS_ERROR_INVALID_PARAMETER;

	pthread_mutex_lock(&drv->lock);
	buf = vsp_find_buffer(drv, buf_id);
	if (!buf) {
		pthread_mutex_unlock(&drv->lock);
		return VA_STATUS_ERROR_INVALID_BUFFER;
	}
	*type = buf->type;
	*size = buf->element_size;
	*num_elements = buf->num_elements;
	pthread_mutex_unlock(&drv->lock);
	return VA_STATUS_SUCCESS;
}

/* Export the DMA-BUF backing an image buffer as a DRM PRIME handle.  Only
 * linear image buffers that were derived from a surface can be exported; the
 * caller owns the returned fd and must release it via vaReleaseBufferHandle. */
static VAStatus vsp_AcquireBufferHandle(VADriverContextP ctx, VABufferID buf_id,
					VABufferInfo *buf_info)
{
	struct vsp_driver_data *drv = ctx->pDriverData;
	struct vsp_buffer *buf;
	struct vsp_surface *surf;
	int export_fd;

	if (!buf_info)
		return VA_STATUS_ERROR_INVALID_PARAMETER;
	if (buf_info->mem_type != VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME)
		return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;

	pthread_mutex_lock(&drv->lock);
	buf = vsp_find_buffer(drv, buf_id);
	if (!buf || buf->type != VAImageBufferType) {
		pthread_mutex_unlock(&drv->lock);
		return VA_STATUS_ERROR_INVALID_BUFFER;
	}
	if (buf->derived_surface == VA_INVALID_SURFACE) {
		pthread_mutex_unlock(&drv->lock);
		return VA_STATUS_ERROR_INVALID_BUFFER;
	}
	surf = vsp_find_surface(drv, buf->derived_surface);
	if (!surf || surf->dmabuf_fd < 0) {
		pthread_mutex_unlock(&drv->lock);
		return VA_STATUS_ERROR_INVALID_BUFFER;
	}
	if (buf->handle != (uintptr_t)-1) {
		pthread_mutex_unlock(&drv->lock);
		return VA_STATUS_ERROR_INVALID_PARAMETER;
	}

	export_fd = fcntl(surf->dmabuf_fd, F_DUPFD_CLOEXEC, 0);
	if (export_fd < 0) {
		pthread_mutex_unlock(&drv->lock);
		return VA_STATUS_ERROR_ALLOCATION_FAILED;
	}

	buf->handle = (uintptr_t)export_fd;
	buf_info->handle = buf->handle;
	buf_info->type = buf->type;
	buf_info->mem_size = buf->alloc_size;
	pthread_mutex_unlock(&drv->lock);
	return VA_STATUS_SUCCESS;
}

static VAStatus vsp_ReleaseBufferHandle(VADriverContextP ctx, VABufferID buf_id)
{
	struct vsp_driver_data *drv = ctx->pDriverData;
	struct vsp_buffer *buf;

	pthread_mutex_lock(&drv->lock);
	buf = vsp_find_buffer(drv, buf_id);
	if (!buf) {
		pthread_mutex_unlock(&drv->lock);
		return VA_STATUS_ERROR_INVALID_BUFFER;
	}
	if (buf->handle != (uintptr_t)-1) {
		close((int)buf->handle);
		buf->handle = (uintptr_t)-1;
	}
	pthread_mutex_unlock(&drv->lock);
	return VA_STATUS_SUCCESS;
}

static VAStatus vsp_UnmapBuffer(VADriverContextP ctx, VABufferID buf_id)
{
	struct vsp_driver_data *drv = ctx->pDriverData;
	struct vsp_buffer *buf;

	pthread_mutex_lock(&drv->lock);
	buf = vsp_find_buffer(drv, buf_id);
	if (!buf) {
		pthread_mutex_unlock(&drv->lock);
		return VA_STATUS_ERROR_INVALID_BUFFER;
	}

	if (buf->mapped && buf->derived_surface != VA_INVALID_SURFACE) {
		struct vsp_surface *surf = vsp_find_surface(drv, buf->derived_surface);
		if (surf && surf->dmabuf_fd >= 0 && !surf->is_uncached)
			vsp_backend_dmabuf_sync(surf->dmabuf_fd,
						DMA_BUF_SYNC_END | DMA_BUF_SYNC_RW);
	}

	buf->mapped = false;
	pthread_mutex_unlock(&drv->lock);
	return VA_STATUS_SUCCESS;
}

static VAStatus vsp_DestroyBuffer(VADriverContextP ctx, VABufferID buffer_id)
{
	struct vsp_driver_data *drv = ctx->pDriverData;
	struct vsp_buffer *buf;

	pthread_mutex_lock(&drv->lock);
	buf = vsp_find_buffer(drv, buffer_id);
	if (!buf) {
		pthread_mutex_unlock(&drv->lock);
		return VA_STATUS_ERROR_INVALID_BUFFER;
	}
	vsp_buffer_release_locked(buf);
	pthread_mutex_unlock(&drv->lock);
	return VA_STATUS_SUCCESS;
}

/* ---------- Decode Picture Lifecycle ---------- */

static int vsp_push_buf_id(VABufferID **arr, uint32_t *count, uint32_t *cap, VABufferID id)
{
	if (*count >= *cap) {
		uint32_t new_cap = (*cap == 0) ? 8U : (*cap * 2U);
		VABufferID *new_arr = realloc(*arr, new_cap * sizeof(VABufferID));
		if (!new_arr)
			return -ENOMEM;
		*arr = new_arr;
		*cap = new_cap;
	}
	(*arr)[(*count)++] = id;
	return 0;
}

static VAStatus vsp_BeginPicture(VADriverContextP ctx,
				 VAContextID context,
				 VASurfaceID render_target)
{
	struct vsp_driver_data *drv = ctx->pDriverData;
	struct vsp_context *vctx;
	struct vsp_surface *surf;

	pthread_mutex_lock(&drv->lock);
	vctx = vsp_find_context(drv, context);
	if (!vctx) {
		pthread_mutex_unlock(&drv->lock);
		return VA_STATUS_ERROR_INVALID_CONTEXT;
	}
	surf = vsp_find_surface(drv, render_target);
	if (!surf) {
		pthread_mutex_unlock(&drv->lock);
		return VA_STATUS_ERROR_INVALID_SURFACE;
	}

	if (surf->imported_fd && !vctx->encoding) {
		pthread_mutex_unlock(&drv->lock);
		return VA_STATUS_ERROR_INVALID_SURFACE;
	}

	/* Synchronous decode: nothing can still be rendering here, but a client
	 * that re-arms a surface without EndPicture must not inherit Rendering. */
	if (surf->status == VASurfaceRendering)
		surf->status = VASurfaceReady;

	vsp_context_clear_picture_locked(vctx);
	vctx->coded = VA_INVALID_ID;
	vctx->idr = false;
	vctx->in_picture = true;
	vctx->current_target = render_target;
	surf->status = VASurfaceRendering;

	pthread_mutex_unlock(&drv->lock);
	return VA_STATUS_SUCCESS;
}

static VAStatus vsp_RenderPicture(VADriverContextP ctx,
				  VAContextID context,
				  VABufferID *buffers,
				  int num_buffers)
{
	struct vsp_driver_data *drv = ctx->pDriverData;
	struct vsp_context *vctx;
	int i;

	if (!buffers || num_buffers <= 0)
		return VA_STATUS_ERROR_INVALID_PARAMETER;

	pthread_mutex_lock(&drv->lock);
	vctx = vsp_find_context(drv, context);
	if (!vctx || !vctx->in_picture) {
		pthread_mutex_unlock(&drv->lock);
		return VA_STATUS_ERROR_INVALID_CONTEXT;
	}

	for (i = 0; i < num_buffers; i++) {
		struct vsp_buffer *buf = vsp_find_buffer(drv, buffers[i]);
		if (!buf) {
			pthread_mutex_unlock(&drv->lock);
			return VA_STATUS_ERROR_INVALID_BUFFER;
		}
		if (vctx->encoding) {
			if (buf->context_id != context || !buf->data) {
				pthread_mutex_unlock(&drv->lock);
				return VA_STATUS_ERROR_INVALID_BUFFER;
			}
			if (vctx->profile == VAProfileHEVCMain &&
			    (buf->type == VAEncPictureParameterBufferType ||
			     buf->type == VAEncSequenceParameterBufferType)) {
				if (buf->type == VAEncPictureParameterBufferType &&
				    buf->alloc_size >= sizeof(VAEncPictureParameterBufferHEVC)) {
					VAEncPictureParameterBufferHEVC *pic = buf->data;
					vctx->coded = pic->coded_buf;
					vctx->idr = pic->pic_fields.bits.idr_pic_flag;
				} else if (buf->type == VAEncSequenceParameterBufferType &&
					   buf->alloc_size >= sizeof(VAEncSequenceParameterBufferHEVC)) {
					VAEncSequenceParameterBufferHEVC *seq = buf->data;
					vctx->bitrate = seq->bits_per_second;
					vctx->visible_w = seq->pic_width_in_luma_samples;
					vctx->visible_h = seq->pic_height_in_luma_samples;
					if (seq->vui_num_units_in_tick)
						vctx->fps = seq->vui_time_scale / seq->vui_num_units_in_tick;
				} else {
					pthread_mutex_unlock(&drv->lock);
					return VA_STATUS_ERROR_INVALID_BUFFER;
				}
			} else if (buf->type == VAEncPictureParameterBufferType &&
			    buf->alloc_size >= sizeof(VAEncPictureParameterBufferH264)) {
				VAEncPictureParameterBufferH264 *pic = buf->data;
				vctx->coded = pic->coded_buf;
				vctx->idr = pic->pic_fields.bits.idr_pic_flag;
			} else if (buf->type == VAEncSequenceParameterBufferType &&
				   buf->alloc_size >= sizeof(VAEncSequenceParameterBufferH264)) {
				VAEncSequenceParameterBufferH264 *seq = buf->data;
				vctx->bitrate = seq->bits_per_second;
				/* WebRTC submits macroblock-aligned NV12 surfaces. Only trim
				 * trailing padding on progressive 4:2:0 pictures. */
				vctx->visible_w = vctx->visible_h = 0;
				if (seq->frame_cropping_flag && !seq->frame_crop_top_offset &&
				    !seq->frame_crop_left_offset && seq->frame_crop_right_offset < 8 &&
				    seq->frame_crop_bottom_offset < 8 && seq->picture_width_in_mbs &&
				    seq->picture_height_in_mbs) {
					vctx->visible_w = 16u * seq->picture_width_in_mbs - 2u * seq->frame_crop_right_offset;
					vctx->visible_h = 16u * seq->picture_height_in_mbs - 2u * seq->frame_crop_bottom_offset;
				}
				if (seq->num_units_in_tick)
					vctx->fps = seq->time_scale / seq->num_units_in_tick / 2;
			} else if (buf->type == VAEncMiscParameterBufferType &&
				   buf->alloc_size >= sizeof(VAEncMiscParameterBuffer) + sizeof(VAEncMiscParameterRateControl)) {
				VAEncMiscParameterBuffer *misc = buf->data;
				if (misc->type == VAEncMiscParameterTypeRateControl) {
					VAEncMiscParameterRateControl *rc = (void *)misc->data;
					unsigned pct = rc->target_percentage;
					if (!pct || pct > 100)
						pct = 100;
					vctx->peak = rc->bits_per_second;
					vctx->target = vctx->vbr ? (uint64_t)vctx->peak * pct / 100 : vctx->peak;
				}
			}
			continue;
		}
		switch (buf->type) {
		case VAPictureParameterBufferType:
			vctx->pic_param_buf = buf->id;
			break;
		case VAIQMatrixBufferType:
			vctx->iq_matrix_buf = buf->id;
			break;
		case VASliceParameterBufferType:
			if (vsp_push_buf_id(&vctx->slice_param_bufs,
					    &vctx->num_slice_param_bufs,
					    &vctx->cap_slice_param_bufs,
					    buf->id) < 0) {
				pthread_mutex_unlock(&drv->lock);
				return VA_STATUS_ERROR_ALLOCATION_FAILED;
			}
			break;
		case VASliceDataBufferType:
			if (vsp_push_buf_id(&vctx->slice_data_bufs,
					    &vctx->num_slice_data_bufs,
					    &vctx->cap_slice_data_bufs,
					    buf->id) < 0) {
				pthread_mutex_unlock(&drv->lock);
				return VA_STATUS_ERROR_ALLOCATION_FAILED;
			}
			break;
		default:
			/* Ignore unsupported auxiliary buffers gracefully */
			break;
		}
	}

	pthread_mutex_unlock(&drv->lock);
	return VA_STATUS_SUCCESS;
}

static bool vsp_slice_is_idr(const struct h264_slice_input *slice)
{
	const uint8_t *p;
	size_t off = 0, len;

	if (!slice || !slice->data || slice->data_len == 0)
		return false;

	p = slice->data;
	len = slice->data_len;
	if (slice->param) {
		if (slice->param->slice_data_offset >= len)
			return false;
		p += slice->param->slice_data_offset;
		len -= slice->param->slice_data_offset;
		if (slice->param->slice_data_size > 0 && slice->param->slice_data_size < len)
			len = slice->param->slice_data_size;
	}

	if (len >= 4 && p[0] == 0x00 && p[1] == 0x00 && p[2] == 0x00 && p[3] == 0x01)
		off = 4;
	else if (len >= 3 && p[0] == 0x00 && p[1] == 0x00 && p[2] == 0x01)
		off = 3;

	if (off >= len)
		return false;
	return (p[off] & 0x1fU) == 5U;
}

static VAStatus vsp_decode_h264_locked(struct vsp_driver_data *drv,
				       struct vsp_context *vctx,
				       struct vsp_surface *surf)
{
	struct vsp_buffer *pic_buf;
	struct vsp_buffer *iq_buf = NULL;
	const VAPictureParameterBufferH264 *pic;
	const VAIQMatrixBufferH264 *iq = NULL;
	struct h264_slice_input stack_slices[16];
	struct h264_slice_input *slices = stack_slices;
	size_t total_slices = 0, idx = 0;
	uint32_t b, e;
	uint8_t sps_nal[256], pps_nal[768];
	size_t sps_len = 0, pps_len = 0;
	uint32_t pps_id = 0;
	bool is_idr, emit_headers;
	struct vsp_hw_surface_desc target_desc;
	int rc;

	pic_buf = vsp_find_buffer(drv, vctx->pic_param_buf);
	if (!pic_buf || !pic_buf->data ||
	    pic_buf->alloc_size < sizeof(VAPictureParameterBufferH264)) {
		vsp_log(drv, 1, "H.264 EndPicture missing valid VAPictureParameterBufferH264");
		return VA_STATUS_ERROR_INVALID_BUFFER;
	}
	pic = (const VAPictureParameterBufferH264 *)pic_buf->data;

	if (vctx->iq_matrix_buf != VA_INVALID_ID) {
		iq_buf = vsp_find_buffer(drv, vctx->iq_matrix_buf);
		if (iq_buf && iq_buf->data &&
		    iq_buf->alloc_size >= sizeof(VAIQMatrixBufferH264))
			iq = (const VAIQMatrixBufferH264 *)iq_buf->data;
	}

	if (vctx->num_slice_param_bufs == 0 || vctx->num_slice_data_bufs == 0) {
		vsp_log(drv, 1, "H.264 EndPicture missing slice parameter or slice data buffers");
		return VA_STATUS_ERROR_INVALID_BUFFER;
	}

	/* Count total slices across all submitted slice parameter buffers */
	for (b = 0; b < vctx->num_slice_param_bufs; b++) {
		struct vsp_buffer *sp = vsp_find_buffer(drv, vctx->slice_param_bufs[b]);
		if (!sp || !sp->data || sp->element_size < sizeof(VASliceParameterBufferH264))
			return VA_STATUS_ERROR_INVALID_BUFFER;
		total_slices += sp->num_elements;
	}
	if (total_slices == 0)
		return VA_STATUS_ERROR_INVALID_BUFFER;

	if (total_slices > sizeof(stack_slices) / sizeof(stack_slices[0])) {
		slices = calloc(total_slices, sizeof(*slices));
		if (!slices)
			return VA_STATUS_ERROR_ALLOCATION_FAILED;
	}

	/* Pair each VASliceParameterBufferH264 element with its corresponding slice data buffer */
	if (vctx->num_slice_param_bufs == vctx->num_slice_data_bufs) {
		for (b = 0; b < vctx->num_slice_param_bufs; b++) {
			struct vsp_buffer *sp = vsp_find_buffer(drv, vctx->slice_param_bufs[b]);
			struct vsp_buffer *sd = vsp_find_buffer(drv, vctx->slice_data_bufs[b]);
			const uint8_t *sp_bytes;

			if (!sp || !sd || !sd->data) {
				if (slices != stack_slices)
					free(slices);
				return VA_STATUS_ERROR_INVALID_BUFFER;
			}
			sp_bytes = (const uint8_t *)sp->data;
			for (e = 0; e < sp->num_elements; e++) {
				slices[idx].param = (const VASliceParameterBufferH264 *)
					(sp_bytes + (size_t)e * sp->element_size);
				slices[idx].data = (const uint8_t *)sd->data;
				slices[idx].data_len = sd->alloc_size;
				idx++;
			}
		}
	} else if (vctx->num_slice_param_bufs == 1 &&
		   total_slices == vctx->num_slice_data_bufs) {
		struct vsp_buffer *sp = vsp_find_buffer(drv, vctx->slice_param_bufs[0]);
		const uint8_t *sp_bytes = (const uint8_t *)sp->data;

		for (e = 0; e < sp->num_elements; e++) {
			struct vsp_buffer *sd = vsp_find_buffer(drv, vctx->slice_data_bufs[e]);
			if (!sd || !sd->data) {
				if (slices != stack_slices)
					free(slices);
				return VA_STATUS_ERROR_INVALID_BUFFER;
			}
			slices[idx].param = (const VASliceParameterBufferH264 *)
				(sp_bytes + (size_t)e * sp->element_size);
			slices[idx].data = (const uint8_t *)sd->data;
			slices[idx].data_len = sd->alloc_size;
			idx++;
		}
	} else {
		vsp_log(drv, 1, "H.264 slice buffer count mismatch: params=%u data=%u total=%zu",
			vctx->num_slice_param_bufs, vctx->num_slice_data_bufs, total_slices);
		if (slices != stack_slices)
			free(slices);
		return VA_STATUS_ERROR_INVALID_BUFFER;
	}

	/* Lazily open VSP IP20 hardware decoder session on first picture */
	if (!vctx->hw) {
		struct vsp_hw_config hw_cfg;

		memset(&hw_cfg, 0, sizeof(hw_cfg));
		hw_cfg.lib_dir = drv->caps.lib_dir;
		hw_cfg.codec = VSP_HW_CODEC_H264;
		hw_cfg.width = surf->width;
		hw_cfg.height = surf->height;
		hw_cfg.debug_level = drv->debug_level;

		rc = vsp_hw_create(&hw_cfg, &vctx->hw);
		if (rc < 0) {
			vsp_log(drv, 1, "vsp_hw_create(H.264) failed: %s", strerror(-rc));
			if (slices != stack_slices)
				free(slices);
			return VA_STATUS_ERROR_OPERATION_FAILED;
		}
	}

	/* Determine whether SPS/PPS need to be prepended for this frame */
	is_idr = vsp_slice_is_idr(&slices[0]);
	if (slices[0].data && slices[0].data_len > 0) {
		size_t sl_off = slices[0].param ? slices[0].param->slice_data_offset : 0;
		size_t sl_len = (slices[0].param && slices[0].param->slice_data_size > 0) ?
				slices[0].param->slice_data_size : slices[0].data_len;
		if (sl_off < slices[0].data_len) {
			if (sl_len > slices[0].data_len - sl_off)
				sl_len = slices[0].data_len - sl_off;
			pps_id = h264_peek_slice_pps_id(slices[0].data + sl_off, sl_len);
		}
	}

	rc = h264_build_sps_nal(vctx->profile, surf->width, surf->height,
				pic, sps_nal, sizeof(sps_nal), &sps_len);
	if (rc == 0)
		rc = h264_build_pps_nal(vctx->profile, pps_id, pic,
					slices[0].param, iq,
					pps_nal, sizeof(pps_nal), &pps_len);
	if (rc < 0) {
		vsp_log(drv, 1, "H.264 SPS/PPS synthesis failed: %s", strerror(-rc));
		if (slices != stack_slices)
			free(slices);
		return VA_STATUS_ERROR_INVALID_PARAMETER;
	}

	{
		const uint8_t *hdrs[2] = { sps_nal, pps_nal };
		size_t hdr_lens[2] = { sps_len, pps_len };

		emit_headers = vsp_hw_need_headers(vctx->hw, hdrs, hdr_lens, 2, is_idr);
	}

	rc = h264_assemble_frame(vctx->profile, surf->width, surf->height,
				 pic, iq, slices, total_slices,
				 emit_headers, &vctx->annexb_buf);
	if (slices != stack_slices)
		free(slices);
	if (rc < 0) {
		vsp_log(drv, 1, "h264_assemble_frame failed: %s", strerror(-rc));
		return VA_STATUS_ERROR_OPERATION_FAILED;
	}

	if (vsp_prepare_target(drv, surf, 16U, &target_desc))
		return VA_STATUS_ERROR_ALLOCATION_FAILED;

	vctx->decoded_frames++;
	rc = vsp_hw_decode(vctx->hw, &target_desc,
			   vctx->annexb_buf.data, vctx->annexb_buf.size,
			   (uint32_t)vctx->decoded_frames);
	if (rc < 0) {
		vsp_log(drv, 1, "vsp_hw_decode(H.264) frame=%llu failed: %s",
			(unsigned long long)vctx->decoded_frames, strerror(-rc));
		return VA_STATUS_ERROR_DECODING_ERROR;
	}

	surf->frame_seq = vctx->decoded_frames;
	return VA_STATUS_SUCCESS;
}

/* ---------- HEVC decode path ---------- */

struct vsp_hevc_slice_ref {
	const VASliceParameterBufferHEVC *param;
	const uint8_t *data;
	size_t data_len;
};

static VAStatus vsp_collect_hevc_slices(struct vsp_driver_data *drv,
					struct vsp_context *vctx,
					struct vsp_hevc_slice_ref *stack, size_t stack_cap,
					struct vsp_hevc_slice_ref **out, size_t *out_count)
{
	struct vsp_hevc_slice_ref *slices = stack;
	size_t total = 0, idx = 0;
	uint32_t b, e;

	*out = NULL;
	*out_count = 0;

	if (vctx->num_slice_param_bufs == 0 || vctx->num_slice_data_bufs == 0)
		return VA_STATUS_ERROR_INVALID_BUFFER;

	for (b = 0; b < vctx->num_slice_param_bufs; b++) {
		struct vsp_buffer *sp = vsp_find_buffer(drv, vctx->slice_param_bufs[b]);
		if (!sp || !sp->data || sp->element_size < sizeof(VASliceParameterBufferHEVC))
			return VA_STATUS_ERROR_INVALID_BUFFER;
		total += sp->num_elements;
	}
	if (total == 0)
		return VA_STATUS_ERROR_INVALID_BUFFER;

	if (total > stack_cap) {
		slices = calloc(total, sizeof(*slices));
		if (!slices)
			return VA_STATUS_ERROR_ALLOCATION_FAILED;
	}

	if (vctx->num_slice_param_bufs == vctx->num_slice_data_bufs) {
		for (b = 0; b < vctx->num_slice_param_bufs; b++) {
			struct vsp_buffer *sp = vsp_find_buffer(drv, vctx->slice_param_bufs[b]);
			struct vsp_buffer *sd = vsp_find_buffer(drv, vctx->slice_data_bufs[b]);
			const uint8_t *sp_bytes;

			if (!sp || !sd || !sd->data) {
				if (slices != stack)
					free(slices);
				return VA_STATUS_ERROR_INVALID_BUFFER;
			}
			sp_bytes = (const uint8_t *)sp->data;
			for (e = 0; e < sp->num_elements; e++) {
				slices[idx].param = (const VASliceParameterBufferHEVC *)
					(sp_bytes + (size_t)e * sp->element_size);
				slices[idx].data = (const uint8_t *)sd->data;
				slices[idx].data_len = sd->alloc_size;
				idx++;
			}
		}
	} else if (vctx->num_slice_param_bufs == 1 &&
		   total == vctx->num_slice_data_bufs) {
		struct vsp_buffer *sp = vsp_find_buffer(drv, vctx->slice_param_bufs[0]);
		const uint8_t *sp_bytes = (const uint8_t *)sp->data;

		for (e = 0; e < sp->num_elements; e++) {
			struct vsp_buffer *sd = vsp_find_buffer(drv, vctx->slice_data_bufs[e]);
			if (!sd || !sd->data) {
				if (slices != stack)
					free(slices);
				return VA_STATUS_ERROR_INVALID_BUFFER;
			}
			slices[idx].param = (const VASliceParameterBufferHEVC *)
				(sp_bytes + (size_t)e * sp->element_size);
			slices[idx].data = (const uint8_t *)sd->data;
			slices[idx].data_len = sd->alloc_size;
			idx++;
		}
	} else {
		vsp_log(drv, 1, "HEVC slice buffer count mismatch: params=%u data=%u total=%zu",
			vctx->num_slice_param_bufs, vctx->num_slice_data_bufs, total);
		if (slices != stack)
			free(slices);
		return VA_STATUS_ERROR_INVALID_BUFFER;
	}

	*out = slices;
	*out_count = total;
	return VA_STATUS_SUCCESS;
}

static void vsp_fill_hevc_sps(const VAPictureParameterBufferHEVC *pic,
			      struct hevc_sps_params *sps)
{
	memset(sps, 0, sizeof(*sps));
	sps->vps_id = 0;
	sps->max_sub_layers_minus1 = 0;
	sps->pic_width_in_luma_samples = pic->pic_width_in_luma_samples;
	sps->pic_height_in_luma_samples = pic->pic_height_in_luma_samples;
	sps->chroma_format_idc = pic->pic_fields.bits.chroma_format_idc;
	sps->separate_colour_plane_flag = pic->pic_fields.bits.separate_colour_plane_flag;
	sps->bit_depth_luma_minus8 = pic->bit_depth_luma_minus8;
	sps->bit_depth_chroma_minus8 = pic->bit_depth_chroma_minus8;
	sps->log2_max_pic_order_cnt_lsb_minus4 = pic->log2_max_pic_order_cnt_lsb_minus4;
	sps->max_dec_pic_buffering_minus1 = pic->sps_max_dec_pic_buffering_minus1;
	/*
	 * VA-API does not expose sps_max_num_reorder_pics, and the VSP decoder
	 * never reorders: it writes each picture into the surface the client
	 * picked, and display order is the client's business.  Declaring zero
	 * reordering keeps the DPB description consistent with that.
	 */
	sps->max_num_reorder_pics = 0;
	sps->max_latency_increase_plus1 = 0;
	sps->log2_min_luma_coding_block_size_minus3 =
		pic->log2_min_luma_coding_block_size_minus3;
	sps->log2_diff_max_min_luma_coding_block_size =
		pic->log2_diff_max_min_luma_coding_block_size;
	sps->log2_min_luma_transform_block_size_minus2 =
		pic->log2_min_transform_block_size_minus2;
	sps->log2_diff_max_min_luma_transform_block_size =
		pic->log2_diff_max_min_transform_block_size;
	sps->max_transform_hierarchy_depth_inter = pic->max_transform_hierarchy_depth_inter;
	sps->max_transform_hierarchy_depth_intra = pic->max_transform_hierarchy_depth_intra;
	sps->scaling_list_enabled_flag = pic->pic_fields.bits.scaling_list_enabled_flag;
	sps->amp_enabled_flag = pic->pic_fields.bits.amp_enabled_flag;
	sps->sao_enabled_flag =
		pic->slice_parsing_fields.bits.sample_adaptive_offset_enabled_flag;
	sps->pcm_enabled_flag = pic->pic_fields.bits.pcm_enabled_flag;
	sps->pcm_sample_bit_depth_luma_minus1 = pic->pcm_sample_bit_depth_luma_minus1;
	sps->pcm_sample_bit_depth_chroma_minus1 = pic->pcm_sample_bit_depth_chroma_minus1;
	sps->log2_min_pcm_luma_coding_block_size_minus3 =
		pic->log2_min_pcm_luma_coding_block_size_minus3;
	sps->log2_diff_max_min_pcm_luma_coding_block_size =
		pic->log2_diff_max_min_pcm_luma_coding_block_size;
	sps->pcm_loop_filter_disabled_flag = pic->pic_fields.bits.pcm_loop_filter_disabled_flag;
	sps->num_short_term_ref_pic_sets = pic->num_short_term_ref_pic_sets;
	sps->long_term_ref_pics_present_flag =
		pic->slice_parsing_fields.bits.long_term_ref_pics_present_flag;
	sps->num_long_term_ref_pics_sps = pic->num_long_term_ref_pic_sps;
	sps->temporal_mvp_enabled_flag =
		pic->slice_parsing_fields.bits.sps_temporal_mvp_enabled_flag;
	sps->strong_intra_smoothing_enabled_flag =
		pic->pic_fields.bits.strong_intra_smoothing_enabled_flag;
}

static void vsp_fill_hevc_pps(const VAPictureParameterBufferHEVC *pic,
			      uint32_t pps_id, struct hevc_pps_params *pps)
{
	memset(pps, 0, sizeof(*pps));
	pps->pps_id = (uint8_t)pps_id;
	pps->sps_id = 0;
	pps->dependent_slice_segments_enabled_flag =
		pic->slice_parsing_fields.bits.dependent_slice_segments_enabled_flag;
	pps->output_flag_present_flag =
		pic->slice_parsing_fields.bits.output_flag_present_flag;
	pps->num_extra_slice_header_bits = pic->num_extra_slice_header_bits;
	pps->sign_data_hiding_enabled_flag =
		pic->pic_fields.bits.sign_data_hiding_enabled_flag;
	pps->cabac_init_present_flag =
		pic->slice_parsing_fields.bits.cabac_init_present_flag;
	pps->num_ref_idx_l0_default_active_minus1 = pic->num_ref_idx_l0_default_active_minus1;
	pps->num_ref_idx_l1_default_active_minus1 = pic->num_ref_idx_l1_default_active_minus1;
	pps->init_qp_minus26 = pic->init_qp_minus26;
	pps->constrained_intra_pred_flag = pic->pic_fields.bits.constrained_intra_pred_flag;
	pps->transform_skip_enabled_flag = pic->pic_fields.bits.transform_skip_enabled_flag;
	pps->cu_qp_delta_enabled_flag = pic->pic_fields.bits.cu_qp_delta_enabled_flag;
	pps->diff_cu_qp_delta_depth = pic->diff_cu_qp_delta_depth;
	pps->pps_cb_qp_offset = pic->pps_cb_qp_offset;
	pps->pps_cr_qp_offset = pic->pps_cr_qp_offset;
	pps->pps_slice_chroma_qp_offsets_present_flag =
		pic->slice_parsing_fields.bits.pps_slice_chroma_qp_offsets_present_flag;
	pps->weighted_pred_flag = pic->pic_fields.bits.weighted_pred_flag;
	pps->weighted_bipred_flag = pic->pic_fields.bits.weighted_bipred_flag;
	pps->transquant_bypass_enabled_flag = pic->pic_fields.bits.transquant_bypass_enabled_flag;
	pps->tiles_enabled_flag = pic->pic_fields.bits.tiles_enabled_flag;
	pps->entropy_coding_sync_enabled_flag =
		pic->pic_fields.bits.entropy_coding_sync_enabled_flag;
	pps->num_tile_columns_minus1 = pic->num_tile_columns_minus1;
	pps->num_tile_rows_minus1 = pic->num_tile_rows_minus1;
	memcpy(pps->column_width_minus1, pic->column_width_minus1,
	       sizeof(pps->column_width_minus1));
	memcpy(pps->row_height_minus1, pic->row_height_minus1,
	       sizeof(pps->row_height_minus1));
	pps->loop_filter_across_tiles_enabled_flag =
		pic->pic_fields.bits.loop_filter_across_tiles_enabled_flag;
	pps->pps_loop_filter_across_slices_enabled_flag =
		pic->pic_fields.bits.pps_loop_filter_across_slices_enabled_flag;
	pps->deblocking_filter_override_enabled_flag =
		pic->slice_parsing_fields.bits.deblocking_filter_override_enabled_flag;
	pps->pps_deblocking_filter_disabled_flag =
		pic->slice_parsing_fields.bits.pps_disable_deblocking_filter_flag;
	pps->pps_beta_offset_div2 = pic->pps_beta_offset_div2;
	pps->pps_tc_offset_div2 = pic->pps_tc_offset_div2;
	pps->lists_modification_present_flag =
		pic->slice_parsing_fields.bits.lists_modification_present_flag;
	pps->log2_parallel_merge_level_minus2 = pic->log2_parallel_merge_level_minus2;
	pps->slice_segment_header_extension_present_flag =
		pic->slice_parsing_fields.bits.slice_segment_header_extension_present_flag;
}

static VAStatus vsp_decode_hevc_locked(struct vsp_driver_data *drv,
				       struct vsp_context *vctx,
				       struct vsp_surface *surf)
{
	struct vsp_buffer *pic_buf;
	const VAPictureParameterBufferHEVC *pic;
	struct vsp_hevc_slice_ref stack_slices[16];
	struct vsp_hevc_slice_ref *slices = NULL;
	size_t total_slices = 0;
	struct hevc_sps_params sps;
	struct hevc_pps_params pps;
	uint8_t vps_nal[64], sps_nal[512], pps_nal[256];
	size_t vps_len = 0, sps_len = 0, pps_len = 0;
	uint32_t pps_id = 0;
	bool is_idr, emit_headers;
	struct vsp_hw_surface_desc target_desc;
	VAStatus st;
	int rc;
	size_t i;

	pic_buf = vsp_find_buffer(drv, vctx->pic_param_buf);
	if (!pic_buf || !pic_buf->data ||
	    pic_buf->alloc_size < sizeof(VAPictureParameterBufferHEVC)) {
		vsp_log(drv, 1, "HEVC EndPicture missing valid VAPictureParameterBufferHEVC");
		return VA_STATUS_ERROR_INVALID_BUFFER;
	}
	pic = (const VAPictureParameterBufferHEVC *)pic_buf->data;

	st = vsp_collect_hevc_slices(drv, vctx, stack_slices,
				     sizeof(stack_slices) / sizeof(stack_slices[0]),
				     &slices, &total_slices);
	if (st != VA_STATUS_SUCCESS)
		return st;

	/* The short-term RPS contents are not exposed by VA-API; only streams
	 * that carry the RPS inline in every slice header are reconstructible. */
	if (pic->num_short_term_ref_pic_sets != 0 ||
	    pic->slice_parsing_fields.bits.long_term_ref_pics_present_flag ||
	    pic->num_long_term_ref_pic_sps != 0) {
		vsp_log(drv, 1, "HEVC SPS-carried RPS/LTR not supported (st_rps=%u)",
			pic->num_short_term_ref_pic_sets);
		if (slices != stack_slices)
			free(slices);
		return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
	}

	/* On P5Y6, reusing the HEVC DPB across a seek to IDR can fault
	 * inside H265DecDecode_NALU. Only IDR discards all references;
	 * keep the session for CRA pictures with leading frames. */
	if (vctx->hw && vctx->decoded_frames) {
		size_t off = slices[0].param ? slices[0].param->slice_data_offset : 0;
		unsigned type = 0;
		if (slices[0].data && off < slices[0].data_len && slices[0].data_len - off >= 2)
			type = (slices[0].data[off] >> 1) & 63;
		if (type == 19 || type == 20 || pic->slice_parsing_fields.bits.IdrPicFlag) {
			vsp_hw_destroy(vctx->hw);
			vctx->hw = NULL;
		}
	}

	if (!vctx->hw) {
		struct vsp_hw_config hw_cfg;

		memset(&hw_cfg, 0, sizeof(hw_cfg));
		hw_cfg.lib_dir = drv->caps.lib_dir;
		hw_cfg.codec = VSP_HW_CODEC_HEVC;
		hw_cfg.width = surf->width;
		hw_cfg.height = surf->height;
		hw_cfg.debug_level = drv->debug_level;

		rc = vsp_hw_create(&hw_cfg, &vctx->hw);
		if (rc < 0) {
			vsp_log(drv, 1, "vsp_hw_create(HEVC) failed: %s", strerror(-rc));
			if (slices != stack_slices)
				free(slices);
			return VA_STATUS_ERROR_OPERATION_FAILED;
		}
	}

	/* Peek slice_pic_parameter_set_id and the first NAL type */
	if (slices[0].data && slices[0].data_len > 0) {
		size_t sl_off = slices[0].param ? slices[0].param->slice_data_offset : 0;
		size_t sl_len = (slices[0].param && slices[0].param->slice_data_size > 0) ?
				slices[0].param->slice_data_size : slices[0].data_len;
		if (sl_off < slices[0].data_len) {
			if (sl_len > slices[0].data_len - sl_off)
				sl_len = slices[0].data_len - sl_off;
			pps_id = hevc_peek_slice_pps_id(slices[0].data + sl_off, sl_len);
		}
	}

	vsp_fill_hevc_sps(pic, &sps);
	vsp_fill_hevc_pps(pic, pps_id, &pps);

	rc = hevc_build_vps_nal(&sps, vps_nal, sizeof(vps_nal), &vps_len);
	if (rc == 0)
		rc = hevc_build_sps_nal(&sps, sps_nal, sizeof(sps_nal), &sps_len);
	if (rc == 0)
		rc = hevc_build_pps_nal(&pps, pps_nal, sizeof(pps_nal), &pps_len);
	if (rc < 0) {
		vsp_log(drv, 1, "HEVC VPS/SPS/PPS synthesis failed: %s", strerror(-rc));
		if (slices != stack_slices)
			free(slices);
		return VA_STATUS_ERROR_INVALID_PARAMETER;
	}

	/* IDR: first slice NAL type 19/20, or the picture parameter flag */
	is_idr = pic->slice_parsing_fields.bits.IdrPicFlag;
	if (!is_idr && slices[0].data && slices[0].data_len > 0) {
		size_t off = slices[0].param ? slices[0].param->slice_data_offset : 0;
		if (off + 2 < slices[0].data_len)
			is_idr = hevc_nal_is_irap(slices[0].data + off,
						  slices[0].data_len - off);
	}

	{
		const uint8_t *hdrs[3] = { vps_nal, sps_nal, pps_nal };
		size_t hdr_lens[3] = { vps_len, sps_len, pps_len };

		emit_headers = vsp_hw_need_headers(vctx->hw, hdrs, hdr_lens, 3, is_idr);
	}

	h264_annexb_buf_reset(&vctx->annexb_buf);
	if (emit_headers) {
		if ((rc = h264_annexb_buf_append(&vctx->annexb_buf, vps_nal, vps_len)) < 0 ||
		    (rc = h264_annexb_buf_append(&vctx->annexb_buf, sps_nal, sps_len)) < 0 ||
		    (rc = h264_annexb_buf_append(&vctx->annexb_buf, pps_nal, pps_len)) < 0) {
			vsp_log(drv, 1, "HEVC header append failed: %s", strerror(-rc));
			if (slices != stack_slices)
				free(slices);
			return VA_STATUS_ERROR_ALLOCATION_FAILED;
		}
	}

	for (i = 0; i < total_slices; i++) {
		static const uint8_t start_code[4] = { 0x00, 0x00, 0x00, 0x01 };
		const uint8_t *raw = slices[i].data;
		size_t raw_len = slices[i].data_len;
		size_t off = 0, len = raw_len, sc_len = 0;

		if (!raw || raw_len == 0) {
			if (slices != stack_slices)
				free(slices);
			return VA_STATUS_ERROR_INVALID_BUFFER;
		}
		if (slices[i].param) {
			off = slices[i].param->slice_data_offset;
			len = slices[i].param->slice_data_size;
			if (off > raw_len || len == 0 || len > raw_len - off) {
				if (slices != stack_slices)
					free(slices);
				return VA_STATUS_ERROR_INVALID_BUFFER;
			}
		}
		raw += off;
		if (len >= 4 && raw[0] == 0x00 && raw[1] == 0x00 &&
		    raw[2] == 0x00 && raw[3] == 0x01)
			sc_len = 4;
		else if (len >= 3 && raw[0] == 0x00 && raw[1] == 0x00 &&
			 raw[2] == 0x01)
			sc_len = 3;
		raw += sc_len;
		len -= sc_len;
		if (len == 0) {
			if (slices != stack_slices)
				free(slices);
			return VA_STATUS_ERROR_INVALID_BUFFER;
		}
		rc = h264_annexb_buf_append(&vctx->annexb_buf, start_code, sizeof(start_code));
		if (rc == 0)
			rc = h264_annexb_buf_append(&vctx->annexb_buf, raw, len);
		if (rc < 0) {
			vsp_log(drv, 1, "HEVC slice append failed: %s", strerror(-rc));
			if (slices != stack_slices)
				free(slices);
			return VA_STATUS_ERROR_ALLOCATION_FAILED;
		}
	}
	if (slices != stack_slices)
		free(slices);

	/*
	 * VSP IP20 aligns HEVC output stride and coded height (UV plane offset)
	 * to the stream's CTB size (16, 32, or 64), not unconditionally 64:
	 * 1280x720 with CTB=32 (e.g. x265 -preset ultrafast) uses 736 lines,
	 * while CTB=64 (-preset medium) uses 768 lines.
	 */
	{
		unsigned int log2_ctb = (unsigned int)pic->log2_min_luma_coding_block_size_minus3 +
					3U +
					(unsigned int)pic->log2_diff_max_min_luma_coding_block_size;
		uint32_t hevc_align = (log2_ctb >= 4U && log2_ctb <= 6U) ? (1U << log2_ctb) : 64U;

		if (vsp_prepare_target(drv, surf, hevc_align, &target_desc))
			return VA_STATUS_ERROR_ALLOCATION_FAILED;
	}

	vctx->decoded_frames++;
	rc = vsp_hw_decode(vctx->hw, &target_desc,
			   vctx->annexb_buf.data, vctx->annexb_buf.size,
			   (uint32_t)vctx->decoded_frames);
	if (rc < 0) {
		vsp_log(drv, 1, "vsp_hw_decode(HEVC) frame=%llu failed: %s",
			(unsigned long long)vctx->decoded_frames, strerror(-rc));
		return VA_STATUS_ERROR_DECODING_ERROR;
	}

	surf->frame_seq = vctx->decoded_frames;
	return VA_STATUS_SUCCESS;
}

static VAStatus vsp_decode_vpx_locked(struct vsp_driver_data *drv,
				      struct vsp_context *vctx,
				      struct vsp_surface *surf)
{
	bool is_vp9 = (vctx->codec == VSP_CODEC_VP9);
	bool whole_vp8 = false;
	const char *cname = is_vp9 ? "VP9" : "VP8";
	struct vsp_hw_surface_desc target_desc;
	const uint8_t *payload = NULL;
	size_t payload_len = 0;
	uint32_t i;
	int rc;

	if (vctx->num_slice_data_bufs == 0) {
		vsp_log(drv, 1, "%s vaEndPicture: missing slice data buffer", cname);
		return VA_STATUS_ERROR_INVALID_BUFFER;
	}

	if (!vctx->hw) {
		struct vsp_hw_config hw_cfg;

		memset(&hw_cfg, 0, sizeof(hw_cfg));
		hw_cfg.lib_dir = drv->caps.lib_dir;
		hw_cfg.codec = is_vp9 ? VSP_HW_CODEC_VP9 : VSP_HW_CODEC_VP8;
		hw_cfg.width = surf->width;
		hw_cfg.height = surf->height;
		hw_cfg.debug_level = drv->debug_level;

		rc = vsp_hw_create(&hw_cfg, &vctx->hw);
		if (rc < 0) {
			vsp_log(drv, 1, "vsp_hw_create(%s) failed: %s", cname, strerror(-rc));
			return VA_STATUS_ERROR_OPERATION_FAILED;
		}
	}

	/*
	 * Assemble the raw VP8/VP9 frame bytes from VASliceDataBufferType.
	 * In VA-API VP9, VASliceParameterBufferVP9.slice_data_size is the full
	 * compressed frame byte count starting at slice_data_offset (usually 0).
	 * In VA-API VP8, FFmpeg strips the 3-byte uncompressed frame tag (and
	 * 7-byte keyframe header 9d 01 2a w h) and passes only the compressed
	 * partitions; libomx_vpxdec_hw_sprd.so expects the full VP8 frame, so we
	 * reconstruct the 3-byte / 10-byte uncompressed chunk from the picture
	 * and slice parameter buffers (RFC 6386 Section 9.1).
	 */
	h264_annexb_buf_reset(&vctx->annexb_buf);
	if (!is_vp9) {
		struct vsp_buffer *pic_buf = vsp_find_buffer(drv, vctx->pic_param_buf);
		struct vsp_buffer *sp_buf = (vctx->num_slice_param_bufs > 0) ?
					    vsp_find_buffer(drv, vctx->slice_param_bufs[0]) : NULL;
		const VAPictureParameterBufferVP8 *pic =
			(pic_buf && pic_buf->data &&
			 pic_buf->alloc_size >= sizeof(VAPictureParameterBufferVP8)) ?
			pic_buf->data : NULL;
		const VASliceParameterBufferVP8 *sp0 =
			(sp_buf && sp_buf->data &&
			 sp_buf->alloc_size >= sizeof(VASliceParameterBufferVP8)) ?
			sp_buf->data : NULL;
		size_t body_len = 0;
		bool already_has_hdr = false;

		for (i = 0; i < vctx->num_slice_data_bufs; i++) {
			struct vsp_buffer *dbuf = vsp_find_buffer(drv, vctx->slice_data_bufs[i]);
			size_t off = 0, len = 0;

			if (!dbuf || !dbuf->data || dbuf->alloc_size == 0)
				return VA_STATUS_ERROR_INVALID_BUFFER;
			len = dbuf->alloc_size;
			if (i < vctx->num_slice_param_bufs) {
				struct vsp_buffer *pbuf = vsp_find_buffer(drv, vctx->slice_param_bufs[i]);
				if (pbuf && pbuf->data &&
				    pbuf->alloc_size >= sizeof(VASliceParameterBufferVP8)) {
					const VASliceParameterBufferVP8 *sp = pbuf->data;
					off = sp->slice_data_offset;
					if (sp->slice_data_size > 0)
						len = sp->slice_data_size;
				}
			}
			/* Chromium includes the uncompressed header in both the data
			 * buffer and the size. Its offset points past that header.
			 * Preserve the original tag, including show_frame, verbatim. */
			if (pic && sp0 && vctx->num_slice_data_bufs == 1 &&
			    vctx->num_slice_param_bufs == 1 &&
			    sp0->slice_data_size == dbuf->alloc_size &&
			    sp0->slice_data_flag == VA_SLICE_DATA_FLAG_ALL &&
			    off == (pic->pic_fields.bits.key_frame ? 3u : 10u) && len > off) {
				const uint8_t *p = dbuf->data;
				unsigned tag = p[0] | (p[1] << 8) | (p[2] << 16);
				if ((tag & 1) == pic->pic_fields.bits.key_frame &&
				    (tag >> 5) <= len - off &&
				    (off == 3 || (p[3] == 0x9d && p[4] == 1 && p[5] == 0x2a))) {
					whole_vp8 = true;
					already_has_hdr = true;
					off = 0;
				}
			}
			if (off > dbuf->alloc_size || len == 0 || len > dbuf->alloc_size - off) {
				vsp_log(drv, 1, "VP8 invalid slice range: off=%zu len=%zu total=%zu",
					off, len, dbuf->alloc_size);
				return VA_STATUS_ERROR_INVALID_BUFFER;
			}
			if (i == 0 && pic && pic->pic_fields.bits.key_frame == 0 && len >= 10) {
				const uint8_t *p0 = (const uint8_t *)dbuf->data + off;
				if (p0[3] == 0x9d && p0[4] == 0x01 && p0[5] == 0x2a)
					already_has_hdr = true;
			}
			body_len += len;
		}

		if (pic && !already_has_hdr) {
			uint32_t key_bit = pic->pic_fields.bits.key_frame & 1U;
			uint32_t ver = pic->pic_fields.bits.version & 7U;
			uint32_t first_part_size = 0;
			uint8_t vp8_hdr[10];
			size_t hdr_len = 3U;

			if (sp0 && sp0->num_of_partitions >= 2 && sp0->num_of_partitions <= 9) {
				size_t n_tok = (size_t)sp0->num_of_partitions - 1U;
				size_t tail = (n_tok - 1U) * 3U;
				size_t k;

				for (k = 1; k <= n_tok; k++)
					tail += (size_t)sp0->partition_size[k];
				if (tail < body_len)
					first_part_size = (uint32_t)(body_len - tail);
			}
			if (first_part_size == 0 && sp0) {
				first_part_size = ((sp0->macroblock_offset + 7U) >> 3) +
						  sp0->partition_size[0];
			}
			if (first_part_size == 0 || first_part_size > body_len)
				first_part_size = (uint32_t)body_len;

			uint32_t tag = key_bit | (ver << 1) | (1U << 4) |
				       ((first_part_size & 0x7ffffU) << 5);
			vp8_hdr[0] = (uint8_t)(tag & 0xffU);
			vp8_hdr[1] = (uint8_t)((tag >> 8) & 0xffU);
			vp8_hdr[2] = (uint8_t)((tag >> 16) & 0xffU);
			if (key_bit == 0) {
				uint16_t fw = (uint16_t)(pic->frame_width & 0x3fffU);
				uint16_t fh = (uint16_t)(pic->frame_height & 0x3fffU);

				vp8_hdr[3] = 0x9d;
				vp8_hdr[4] = 0x01;
				vp8_hdr[5] = 0x2a;
				vp8_hdr[6] = (uint8_t)(fw & 0xffU);
				vp8_hdr[7] = (uint8_t)(fw >> 8);
				vp8_hdr[8] = (uint8_t)(fh & 0xffU);
				vp8_hdr[9] = (uint8_t)(fh >> 8);
				hdr_len = 10U;
			}
			rc = h264_annexb_buf_append(&vctx->annexb_buf, vp8_hdr, hdr_len);
			if (rc < 0)
				return VA_STATUS_ERROR_ALLOCATION_FAILED;
		}
	}

	for (i = 0; i < vctx->num_slice_data_bufs; i++) {
		struct vsp_buffer *dbuf = vsp_find_buffer(drv, vctx->slice_data_bufs[i]);
		size_t off = 0, len = 0;

		if (!dbuf || !dbuf->data || dbuf->alloc_size == 0)
			return VA_STATUS_ERROR_INVALID_BUFFER;
		len = dbuf->alloc_size;

		if (i < vctx->num_slice_param_bufs) {
			struct vsp_buffer *pbuf = vsp_find_buffer(drv, vctx->slice_param_bufs[i]);
			if (pbuf && pbuf->data) {
				if (is_vp9 && pbuf->alloc_size >= sizeof(VASliceParameterBufferVP9)) {
					const VASliceParameterBufferVP9 *sp = pbuf->data;
					off = sp->slice_data_offset;
					if (sp->slice_data_size > 0)
						len = sp->slice_data_size;
				} else if (!is_vp9 && !whole_vp8 && pbuf->alloc_size >= sizeof(VASliceParameterBufferVP8)) {
					const VASliceParameterBufferVP8 *sp = pbuf->data;
					off = sp->slice_data_offset;
					if (sp->slice_data_size > 0)
						len = sp->slice_data_size;
				}
			}
		}

		if (off > dbuf->alloc_size || len == 0 || len > dbuf->alloc_size - off) {
			vsp_log(drv, 1, "%s invalid slice range: off=%zu len=%zu total=%zu",
				cname, off, len, dbuf->alloc_size);
			return VA_STATUS_ERROR_INVALID_BUFFER;
		}

		if (vctx->num_slice_data_bufs == 1 && vctx->annexb_buf.size == 0) {
			payload = (const uint8_t *)dbuf->data + off;
			payload_len = len;
		} else {
			rc = h264_annexb_buf_append(&vctx->annexb_buf,
						    (const uint8_t *)dbuf->data + off, len);
			if (rc < 0)
				return VA_STATUS_ERROR_ALLOCATION_FAILED;
		}
	}
	if (vctx->annexb_buf.size > 0) {
		payload = vctx->annexb_buf.data;
		payload_len = vctx->annexb_buf.size;
	}
	if (!payload || payload_len == 0)
		return VA_STATUS_ERROR_INVALID_BUFFER;

	if (drv->debug_level >= 2) {
		vsp_log(drv, 2,
			"%s frame=%llu len=%zu hdr=%02x %02x %02x %02x %02x %02x %02x %02x",
			cname, (unsigned long long)(vctx->decoded_frames + 1), payload_len,
			payload_len > 0 ? payload[0] : 0,
			payload_len > 1 ? payload[1] : 0,
			payload_len > 2 ? payload[2] : 0,
			payload_len > 3 ? payload[3] : 0,
			payload_len > 4 ? payload[4] : 0,
			payload_len > 5 ? payload[5] : 0,
			payload_len > 6 ? payload[6] : 0,
			payload_len > 7 ? payload[7] : 0);
	}

	if (vsp_prepare_target(drv, surf, is_vp9 ? 64U : 16U, &target_desc))
		return VA_STATUS_ERROR_ALLOCATION_FAILED;

	vctx->decoded_frames++;
	rc = vsp_hw_decode(vctx->hw, &target_desc, payload, payload_len,
			   (uint32_t)vctx->decoded_frames);
	if (rc < 0) {
		vsp_log(drv, 1, "vsp_hw_decode(%s) frame=%llu failed: %s",
			cname, (unsigned long long)vctx->decoded_frames, strerror(-rc));
		return VA_STATUS_ERROR_DECODING_ERROR;
	}

	surf->frame_seq = vctx->decoded_frames;
	return VA_STATUS_SUCCESS;
}

static VAStatus vsp_EndPicture(VADriverContextP ctx, VAContextID context)
{
	struct vsp_driver_data *drv = ctx->pDriverData;
	struct vsp_context *vctx;
	struct vsp_surface *surf;
	VAStatus status = VA_STATUS_ERROR_UNIMPLEMENTED;

	pthread_mutex_lock(&drv->lock);
	vctx = vsp_find_context(drv, context);
	if (!vctx || !vctx->in_picture) {
		pthread_mutex_unlock(&drv->lock);
		return VA_STATUS_ERROR_INVALID_CONTEXT;
	}
	surf = vsp_find_surface(drv, vctx->current_target);
	if (!surf) {
		vsp_context_clear_picture_locked(vctx);
		pthread_mutex_unlock(&drv->lock);
		return VA_STATUS_ERROR_INVALID_SURFACE;
	}

	if (vctx->encoding) {
		struct vsp_buffer *out = vsp_find_buffer(drv, vctx->coded);
		status = VA_STATUS_ERROR_INVALID_BUFFER;
		if (out && out->type == VAEncCodedBufferType && out->context_id == context &&
		    out->data && surf->fourcc == VA_FOURCC_NV12 &&
		    VSP_ALIGN(surf->width, 16) == VSP_ALIGN(vctx->picture_width, 16) &&
		    VSP_ALIGN(surf->height, 16) == VSP_ALIGN(vctx->picture_height, 16)) {
			out->segment = (VACodedBufferSegment){0};
			void *src = mmap(NULL, surf->alloc_size, PROT_READ, MAP_SHARED, surf->dmabuf_fd, 0);
			status = VA_STATUS_ERROR_ENCODING_ERROR;
			if (src != MAP_FAILED) {
				vsp_backend_dmabuf_sync(surf->dmabuf_fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
				unsigned w = surf->width, h = surf->height;
				if (vctx->visible_w && vctx->visible_w <= w && w - vctx->visible_w < 16)
					w = vctx->visible_w;
				if (vctx->visible_h && vctx->visible_h <= h && h - vctx->visible_h < 16)
					h = vctx->visible_h;
				int n = vsp_enc_frame(&vctx->encoder, w, h,
					src, surf->stride, surf->uv_offset, surf->alloc_size,
					out->data, out->alloc_size, vctx->target ? vctx->target : vctx->bitrate,
					vctx->fps, vctx->idr, vctx->vbr, vctx->peak,
					vctx->profile == VAProfileH264Main, vctx->profile == VAProfileHEVCMain);
				vsp_backend_dmabuf_sync(surf->dmabuf_fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
				munmap(src, surf->alloc_size);
				if (n > 0) {
					out->segment.buf = out->data;
					out->segment.size = n;
					status = VA_STATUS_SUCCESS;
				}
			}
		}
	} else switch (vctx->codec) {
	case VSP_CODEC_H264:
		status = vsp_decode_h264_locked(drv, vctx, surf);
		break;
	case VSP_CODEC_HEVC:
		status = vsp_decode_hevc_locked(drv, vctx, surf);
		break;
	case VSP_CODEC_VP8:
	case VSP_CODEC_VP9:
		status = vsp_decode_vpx_locked(drv, vctx, surf);
		break;
	default:
		status = VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
		break;
	}

	if (!vctx->encoding && status == VA_STATUS_SUCCESS && surf->native_fd >= 0 &&
	    vsp_present_native(surf))
		status = VA_STATUS_ERROR_OPERATION_FAILED;
	surf->status = VASurfaceReady;
	vsp_context_clear_picture_locked(vctx);
	pthread_mutex_unlock(&drv->lock);
	return status;
}

/* ---------- Images (NV12 CPU readback & derive support) ---------- */

static const VAImageFormat vsp_nv12_format = {
	.fourcc = VA_FOURCC_NV12,
	.byte_order = VA_LSB_FIRST,
	.bits_per_pixel = 12,
};

static VAStatus vsp_QueryImageFormats(VADriverContextP ctx,
				      VAImageFormat *format_list,
				      int *num_formats)
{
	(void)ctx;
	if (!format_list || !num_formats)
		return VA_STATUS_ERROR_INVALID_PARAMETER;
	format_list[0] = vsp_nv12_format;
	*num_formats = 1;
	return VA_STATUS_SUCCESS;
}

static VAStatus vsp_CreateImage(VADriverContextP ctx,
				VAImageFormat *format,
				int width,
				int height,
				VAImage *image)
{
	struct vsp_driver_data *drv = ctx->pDriverData;
	uint32_t stride, coded_h, uv_offset;
	size_t data_size;
	VABufferID buf_id = VA_INVALID_ID;
	VAStatus st;
	int i;

	if (!format || !image || width <= 0 || height <= 0)
		return VA_STATUS_ERROR_INVALID_PARAMETER;
	if (format->fourcc != VA_FOURCC_NV12)
		return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;

	stride = VSP_ALIGN((uint32_t)width, 16U);
	coded_h = VSP_ALIGN((uint32_t)height, 16U);
	uv_offset = stride * coded_h;
	data_size = (size_t)stride * (size_t)coded_h * 3U / 2U;

	st = vsp_CreateBuffer(ctx, VA_INVALID_ID, VAImageBufferType,
			      (unsigned int)data_size, 1, NULL, &buf_id);
	if (st != VA_STATUS_SUCCESS)
		return st;

	pthread_mutex_lock(&drv->lock);
	for (i = 0; i < VSP_MAX_IMAGES; i++) {
		if (!drv->images[i].in_use) {
			struct vsp_image *img = &drv->images[i];
			memset(img, 0, sizeof(*img));
			img->in_use = true;
			img->id = VSP_ID_IMAGE_BASE + (VAImageID)i;
			img->buf_id = buf_id;
			img->derived_surface = VA_INVALID_SURFACE;

			img->va_image.image_id = img->id;
			img->va_image.format = vsp_nv12_format;
			img->va_image.buf = buf_id;
			img->va_image.width = (uint16_t)width;
			img->va_image.height = (uint16_t)height;
			img->va_image.data_size = (uint32_t)data_size;
			img->va_image.num_planes = 2;
			img->va_image.pitches[0] = stride;
			img->va_image.pitches[1] = stride;
			img->va_image.offsets[0] = 0;
			img->va_image.offsets[1] = uv_offset;

			*image = img->va_image;
			pthread_mutex_unlock(&drv->lock);
			return VA_STATUS_SUCCESS;
		}
	}
	pthread_mutex_unlock(&drv->lock);

	vsp_DestroyBuffer(ctx, buf_id);
	return VA_STATUS_ERROR_ALLOCATION_FAILED;
}

static VAStatus vsp_DeriveImage(VADriverContextP ctx,
				VASurfaceID surface,
				VAImage *image)
{
	struct vsp_driver_data *drv = ctx->pDriverData;
	struct vsp_surface *surf;
	struct vsp_buffer *buf = NULL;
	struct vsp_image *img = NULL;
	int i;

	if (!image)
		return VA_STATUS_ERROR_INVALID_PARAMETER;

	pthread_mutex_lock(&drv->lock);
	surf = vsp_find_surface(drv, surface);
	if (!surf) {
		pthread_mutex_unlock(&drv->lock);
		return VA_STATUS_ERROR_INVALID_SURFACE;
	}

	/* A surface still being rendered must finish before it is exposed. */
	if (surf->status == VASurfaceRendering) {
		pthread_mutex_unlock(&drv->lock);
		if (vsp_SyncSurface(ctx, surface) != VA_STATUS_SUCCESS)
			return VA_STATUS_ERROR_INVALID_SURFACE;
		pthread_mutex_lock(&drv->lock);
		surf = vsp_find_surface(drv, surface);
		if (!surf) {
			pthread_mutex_unlock(&drv->lock);
			return VA_STATUS_ERROR_INVALID_SURFACE;
		}
	}

	for (i = 0; i < VSP_MAX_BUFFERS; i++) {
		if (!drv->buffers[i].in_use) {
			buf = &drv->buffers[i];
			break;
		}
	}
	for (i = 0; i < VSP_MAX_IMAGES; i++) {
		if (!drv->images[i].in_use) {
			img = &drv->images[i];
			break;
		}
	}
	if (!buf || !img) {
		pthread_mutex_unlock(&drv->lock);
		return VA_STATUS_ERROR_ALLOCATION_FAILED;
	}

	memset(buf, 0, sizeof(*buf));
	buf->in_use = true;
	buf->id = VSP_ID_BUFFER_BASE + (VABufferID)(buf - drv->buffers);
	buf->context_id = VA_INVALID_ID;
	buf->type = VAImageBufferType;
	buf->element_size = (uint32_t)surf->alloc_size;
	buf->num_elements = 1;
	buf->alloc_size = surf->alloc_size;
	buf->derived_surface = surf->id;
	buf->handle = (uintptr_t)-1;

	memset(img, 0, sizeof(*img));
	img->in_use = true;
	img->id = VSP_ID_IMAGE_BASE + (VAImageID)(img - drv->images);
	img->buf_id = buf->id;
	img->derived_surface = surf->id;

	img->va_image.image_id = img->id;
	img->va_image.format = vsp_nv12_format;
	img->va_image.buf = buf->id;
	img->va_image.width = (uint16_t)surf->width;
	img->va_image.height = (uint16_t)surf->height;
	img->va_image.data_size = (uint32_t)surf->alloc_size;
	img->va_image.num_planes = 2;
	img->va_image.pitches[0] = surf->stride;
	img->va_image.pitches[1] = surf->stride;
	img->va_image.offsets[0] = 0;
	img->va_image.offsets[1] = surf->uv_offset;

	*image = img->va_image;
	pthread_mutex_unlock(&drv->lock);
	return VA_STATUS_SUCCESS;
}

static VAStatus vsp_DestroyImage(VADriverContextP ctx, VAImageID image)
{
	struct vsp_driver_data *drv = ctx->pDriverData;
	struct vsp_image *img;
	struct vsp_buffer *buf;

	pthread_mutex_lock(&drv->lock);
	img = vsp_find_image(drv, image);
	if (!img) {
		pthread_mutex_unlock(&drv->lock);
		return VA_STATUS_ERROR_INVALID_IMAGE;
	}
	buf = vsp_find_buffer(drv, img->buf_id);
	if (buf)
		vsp_buffer_release_locked(buf);
	memset(img, 0, sizeof(*img));
	pthread_mutex_unlock(&drv->lock);
	return VA_STATUS_SUCCESS;
}

static VAStatus vsp_GetImage(VADriverContextP ctx,
			     VASurfaceID surface,
			     int x,
			     int y,
			     unsigned int width,
			     unsigned int height,
			     VAImageID image)
{
	struct vsp_driver_data *drv = ctx->pDriverData;
	struct vsp_surface *surf;
	struct vsp_image *img;
	struct vsp_buffer *buf;
	const uint8_t *src;
	uint8_t *dst;
	unsigned int row, copy_w, copy_h;

	if (x < 0 || y < 0)
		return VA_STATUS_ERROR_INVALID_PARAMETER;

	pthread_mutex_lock(&drv->lock);
	surf = vsp_find_surface(drv, surface);
	img = vsp_find_image(drv, image);
	if (!surf || !img) {
		pthread_mutex_unlock(&drv->lock);
		return surf ? VA_STATUS_ERROR_INVALID_IMAGE : VA_STATUS_ERROR_INVALID_SURFACE;
	}
	buf = vsp_find_buffer(drv, img->buf_id);
	if (!buf) {
		pthread_mutex_unlock(&drv->lock);
		return VA_STATUS_ERROR_INVALID_BUFFER;
	}

	/*
	 * Derived images alias the surface DMA-BUF, so there is no private copy
	 * to fill: making the surface CPU-visible is the whole operation.
	 */
	if (buf->derived_surface != VA_INVALID_SURFACE) {
		if (!surf->cpu_map) {
			void *addr = mmap(NULL, surf->alloc_size,
					  PROT_READ | PROT_WRITE, MAP_SHARED,
					  surf->dmabuf_fd, 0);
			if (addr == MAP_FAILED) {
				pthread_mutex_unlock(&drv->lock);
				return VA_STATUS_ERROR_ALLOCATION_FAILED;
			}
			surf->cpu_map = addr;
		}
		if (!surf->is_uncached) {
			vsp_backend_dmabuf_sync(surf->dmabuf_fd,
						DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
			vsp_backend_dmabuf_sync(surf->dmabuf_fd,
						DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
		}
		pthread_mutex_unlock(&drv->lock);
		return VA_STATUS_SUCCESS;
	}

	if (!buf->data) {
		pthread_mutex_unlock(&drv->lock);
		return VA_STATUS_ERROR_INVALID_BUFFER;
	}

	if (!surf->cpu_map) {
		void *addr = mmap(NULL, surf->alloc_size,
				  PROT_READ | PROT_WRITE, MAP_SHARED,
				  surf->dmabuf_fd, 0);
		if (addr == MAP_FAILED) {
			pthread_mutex_unlock(&drv->lock);
			return VA_STATUS_ERROR_ALLOCATION_FAILED;
		}
		surf->cpu_map = addr;
	}

	if (!surf->is_uncached)
		vsp_backend_dmabuf_sync(surf->dmabuf_fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);

	src = (const uint8_t *)surf->cpu_map;
	dst = (uint8_t *)buf->data;
	copy_w = width;
	copy_h = height;
	if ((uint32_t)x + copy_w > surf->width)
		copy_w = surf->width - (uint32_t)x;
	if ((uint32_t)y + copy_h > surf->height)
		copy_h = surf->height - (uint32_t)y;

	for (row = 0; row < copy_h; row++) {
		memcpy(dst + (size_t)img->va_image.offsets[0] + (size_t)row * img->va_image.pitches[0],
		       src + (size_t)((uint32_t)y + row) * surf->stride + (uint32_t)x,
		       copy_w);
	}
	for (row = 0; row < copy_h / 2U; row++) {
		memcpy(dst + (size_t)img->va_image.offsets[1] + (size_t)row * img->va_image.pitches[1],
		       src + surf->uv_offset + (size_t)((uint32_t)y / 2U + row) * surf->stride + ((uint32_t)x & ~1U),
		       copy_w & ~1U);
	}

	if (!surf->is_uncached)
		vsp_backend_dmabuf_sync(surf->dmabuf_fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);

	pthread_mutex_unlock(&drv->lock);
	return VA_STATUS_SUCCESS;
}

/* ---------- Stubbed optional VA-API entrypoints ---------- */

/* Legacy vaLockSurface/vaUnlockSurface pair.  The surface DMA-BUF is mapped on
 * demand and stays mapped for the surface lifetime, so locking only needs to
 * hand back the layout of the linear NV12 buffer. */
static VAStatus vsp_LockSurface(VADriverContextP ctx,
				VASurfaceID surface,
				unsigned int *fourcc,
				unsigned int *luma_stride,
				unsigned int *chroma_u_stride,
				unsigned int *chroma_v_stride,
				unsigned int *luma_offset,
				unsigned int *chroma_u_offset,
				unsigned int *chroma_v_offset,
				unsigned int *buffer_name,
				void **buffer)
{
	struct vsp_driver_data *drv = ctx->pDriverData;
	struct vsp_surface *surf;
	VAStatus status = VA_STATUS_SUCCESS;

	pthread_mutex_lock(&drv->lock);
	surf = vsp_find_surface(drv, surface);
	if (!surf || surf->dmabuf_fd < 0) {
		pthread_mutex_unlock(&drv->lock);
		return VA_STATUS_ERROR_INVALID_SURFACE;
	}

	if (!surf->cpu_map) {
		void *addr = mmap(NULL, surf->alloc_size, PROT_READ | PROT_WRITE,
				  MAP_SHARED, surf->dmabuf_fd, 0);
		if (addr == MAP_FAILED) {
			pthread_mutex_unlock(&drv->lock);
			return VA_STATUS_ERROR_ALLOCATION_FAILED;
		}
		surf->cpu_map = addr;
	}
	if (!surf->is_uncached)
		vsp_backend_dmabuf_sync(surf->dmabuf_fd,
					DMA_BUF_SYNC_START | DMA_BUF_SYNC_RW);

	if (fourcc)
		*fourcc = surf->fourcc;
	if (luma_stride)
		*luma_stride = surf->stride;
	if (chroma_u_stride)
		*chroma_u_stride = surf->stride;
	if (chroma_v_stride)
		*chroma_v_stride = surf->stride;
	if (luma_offset)
		*luma_offset = 0;
	if (chroma_u_offset)
		*chroma_u_offset = surf->uv_offset;
	if (chroma_v_offset)
		*chroma_v_offset = surf->uv_offset + 1;
	if (buffer_name)
		*buffer_name = (unsigned int)surf->dmabuf_fd;
	if (buffer)
		*buffer = surf->cpu_map;

	pthread_mutex_unlock(&drv->lock);
	return status;
}

static VAStatus vsp_UnlockSurface(VADriverContextP ctx, VASurfaceID surface)
{
	struct vsp_driver_data *drv = ctx->pDriverData;
	struct vsp_surface *surf;

	pthread_mutex_lock(&drv->lock);
	surf = vsp_find_surface(drv, surface);
	if (!surf || surf->dmabuf_fd < 0) {
		pthread_mutex_unlock(&drv->lock);
		return VA_STATUS_ERROR_INVALID_SURFACE;
	}
	if (surf->cpu_map && !surf->is_uncached)
		vsp_backend_dmabuf_sync(surf->dmabuf_fd,
					DMA_BUF_SYNC_END | DMA_BUF_SYNC_RW);
	pthread_mutex_unlock(&drv->lock);
	return VA_STATUS_SUCCESS;
}

static VAStatus vsp_PutSurface(VADriverContextP ctx, VASurfaceID surface, void *draw,
			       short srcx, short srcy, unsigned short srcw, unsigned short srch,
			       short destx, short desty, unsigned short destw, unsigned short desth,
			       VARectangle *cliprects, unsigned int number_cliprects,
			       unsigned int flags)
{
	(void)ctx; (void)surface; (void)draw;
	(void)srcx; (void)srcy; (void)srcw; (void)srch;
	(void)destx; (void)desty; (void)destw; (void)desth;
	(void)cliprects; (void)number_cliprects; (void)flags;
	return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus vsp_SetImagePalette(VADriverContextP ctx, VAImageID image, unsigned char *palette)
{
	(void)ctx; (void)image; (void)palette;
	return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus vsp_PutImage(VADriverContextP ctx, VASurfaceID surface, VAImageID image,
			     int src_x, int src_y, unsigned int src_width, unsigned int src_height,
			     int dest_x, int dest_y, unsigned int dest_width, unsigned int dest_height)
{
	(void)ctx; (void)surface; (void)image;
	(void)src_x; (void)src_y; (void)src_width; (void)src_height;
	(void)dest_x; (void)dest_y; (void)dest_width; (void)dest_height;
	return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus vsp_QuerySubpictureFormats(VADriverContextP ctx, VAImageFormat *format_list,
					   unsigned int *flags, unsigned int *num_formats)
{
	(void)ctx; (void)format_list; (void)flags;
	if (num_formats)
		*num_formats = 0;
	return VA_STATUS_SUCCESS;
}

static VAStatus vsp_CreateSubpicture(VADriverContextP ctx, VAImageID image,
				     VASubpictureID *subpicture)
{
	(void)ctx; (void)image; (void)subpicture;
	return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus vsp_DestroySubpicture(VADriverContextP ctx, VASubpictureID subpicture)
{
	(void)ctx; (void)subpicture;
	return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus vsp_SetSubpictureImage(VADriverContextP ctx, VASubpictureID subpicture,
				       VAImageID image)
{
	(void)ctx; (void)subpicture; (void)image;
	return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus vsp_SetSubpictureChromakey(VADriverContextP ctx, VASubpictureID subpicture,
					   unsigned int chromakey_min, unsigned int chromakey_max,
					   unsigned int chromakey_mask)
{
	(void)ctx; (void)subpicture;
	(void)chromakey_min; (void)chromakey_max; (void)chromakey_mask;
	return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus vsp_SetSubpictureGlobalAlpha(VADriverContextP ctx, VASubpictureID subpicture,
					     float global_alpha)
{
	(void)ctx; (void)subpicture; (void)global_alpha;
	return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus vsp_AssociateSubpicture(VADriverContextP ctx, VASubpictureID subpicture,
					VASurfaceID *target_surfaces, int num_surfaces,
					int16_t src_x, int16_t src_y,
					uint16_t src_width, uint16_t src_height,
					int16_t dest_x, int16_t dest_y,
					uint16_t dest_width, uint16_t dest_height,
					uint32_t flags)
{
	(void)ctx; (void)subpicture; (void)target_surfaces; (void)num_surfaces;
	(void)src_x; (void)src_y; (void)src_width; (void)src_height;
	(void)dest_x; (void)dest_y; (void)dest_width; (void)dest_height;
	(void)flags;
	return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus vsp_DeassociateSubpicture(VADriverContextP ctx, VASubpictureID subpicture,
					  VASurfaceID *target_surfaces, int num_surfaces)
{
	(void)ctx; (void)subpicture; (void)target_surfaces; (void)num_surfaces;
	return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus vsp_QueryDisplayAttributes(VADriverContextP ctx,
					   VADisplayAttribute *attr_list,
					   int *num_attributes)
{
	(void)ctx; (void)attr_list;
	if (num_attributes)
		*num_attributes = 0;
	return VA_STATUS_SUCCESS;
}

static VAStatus vsp_GetDisplayAttributes(VADriverContextP ctx,
					 VADisplayAttribute *attr_list,
					 int num_attributes)
{
	(void)ctx; (void)attr_list; (void)num_attributes;
	return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus vsp_SetDisplayAttributes(VADriverContextP ctx,
					 VADisplayAttribute *attr_list,
					 int num_attributes)
{
	(void)ctx; (void)attr_list; (void)num_attributes;
	return VA_STATUS_ERROR_UNIMPLEMENTED;
}

/* ---------- Driver Init & Terminate ---------- */

static VAStatus vsp_Terminate(VADriverContextP ctx)
{
	struct vsp_driver_data *drv = ctx->pDriverData;
	int i;

	if (!drv)
		return VA_STATUS_SUCCESS;

	pthread_mutex_lock(&drv->lock);
	for (i = 0; i < VSP_MAX_CONTEXTS; i++)
		vsp_context_release_locked(&drv->contexts[i]);
	for (i = 0; i < VSP_MAX_IMAGES; i++)
		memset(&drv->images[i], 0, sizeof(drv->images[i]));
	for (i = 0; i < VSP_MAX_BUFFERS; i++)
		vsp_buffer_release_locked(&drv->buffers[i]);
	for (i = 0; i < VSP_MAX_SURFACES; i++)
		vsp_surface_release_locked(&drv->surfaces[i]);
	pthread_mutex_unlock(&drv->lock);

	pthread_mutex_destroy(&drv->lock);
	free(drv);
	ctx->pDriverData = NULL;
	return VA_STATUS_SUCCESS;
}

static VAStatus vsp_driver_init_version(VADriverContextP ctx, int major, int minor)
{
	struct vsp_driver_data *drv;
	struct VADriverVTable *vtable;
	const char *dbg;
	int i;

	if (!ctx || !ctx->vtable)
		return VA_STATUS_ERROR_INVALID_CONTEXT;

	drv = calloc(1, sizeof(*drv));
	if (!drv)
		return VA_STATUS_ERROR_ALLOCATION_FAILED;

	pthread_mutex_init(&drv->lock, NULL);
	for (i = 0; i < VSP_MAX_SURFACES; i++)
		drv->surfaces[i].dmabuf_fd = -1;

	dbg = getenv("P30_VSP_DEBUG");
	drv->debug_level = dbg ? atoi(dbg) : 1;

	vsp_install_crash_handler();

	vsp_probe_caps(drv);

	ctx->version_major = major;
	ctx->version_minor = minor;
	ctx->max_profiles = VSP_MAX_PROFILES;
	ctx->max_entrypoints = VSP_MAX_ENTRYPOINTS;
	ctx->max_attributes = VSP_MAX_CONFIG_ATTRIBS;
	ctx->max_image_formats = VSP_MAX_IMAGE_FORMATS;
	ctx->max_subpic_formats = VSP_MAX_SUBPIC_FORMATS;
	ctx->max_display_attributes = VSP_MAX_DISPLAY_ATTRIBS;
	ctx->str_vendor = VSP_DRV_VENDOR;
	ctx->pDriverData = drv;

	vtable = ctx->vtable;
	vtable->vaTerminate = vsp_Terminate;
	vtable->vaQueryConfigProfiles = vsp_QueryConfigProfiles;
	vtable->vaQueryConfigEntrypoints = vsp_QueryConfigEntrypoints;
	vtable->vaGetConfigAttributes = vsp_GetConfigAttributes;
	vtable->vaCreateConfig = vsp_CreateConfig;
	vtable->vaDestroyConfig = vsp_DestroyConfig;
	vtable->vaQueryConfigAttributes = vsp_QueryConfigAttributes;
	vtable->vaCreateSurfaces = vsp_CreateSurfaces;
	vtable->vaCreateSurfaces2 = vsp_CreateSurfaces2;
	vtable->vaDestroySurfaces = vsp_DestroySurfaces;
	vtable->vaCreateContext = vsp_CreateContext;
	vtable->vaDestroyContext = vsp_DestroyContext;
	vtable->vaCreateBuffer = vsp_CreateBuffer;
	vtable->vaBufferSetNumElements = vsp_BufferSetNumElements;
	vtable->vaMapBuffer = vsp_MapBuffer;
	vtable->vaUnmapBuffer = vsp_UnmapBuffer;
	vtable->vaDestroyBuffer = vsp_DestroyBuffer;
	vtable->vaBufferInfo = vsp_BufferInfo;
	vtable->vaAcquireBufferHandle = vsp_AcquireBufferHandle;
	vtable->vaReleaseBufferHandle = vsp_ReleaseBufferHandle;
	vtable->vaBeginPicture = vsp_BeginPicture;
	vtable->vaRenderPicture = vsp_RenderPicture;
	vtable->vaEndPicture = vsp_EndPicture;
	vtable->vaSyncSurface = vsp_SyncSurface;
	vtable->vaQuerySurfaceStatus = vsp_QuerySurfaceStatus;
	vtable->vaQuerySurfaceError = vsp_QuerySurfaceError;
	vtable->vaPutSurface = vsp_PutSurface;
	vtable->vaQueryImageFormats = vsp_QueryImageFormats;
	vtable->vaCreateImage = vsp_CreateImage;
	vtable->vaDeriveImage = vsp_DeriveImage;
	vtable->vaDestroyImage = vsp_DestroyImage;
	vtable->vaSetImagePalette = vsp_SetImagePalette;
	vtable->vaGetImage = vsp_GetImage;
	vtable->vaPutImage = vsp_PutImage;
	vtable->vaQuerySubpictureFormats = vsp_QuerySubpictureFormats;
	vtable->vaCreateSubpicture = vsp_CreateSubpicture;
	vtable->vaDestroySubpicture = vsp_DestroySubpicture;
	vtable->vaSetSubpictureImage = vsp_SetSubpictureImage;
	vtable->vaSetSubpictureChromakey = vsp_SetSubpictureChromakey;
	vtable->vaSetSubpictureGlobalAlpha = vsp_SetSubpictureGlobalAlpha;
	vtable->vaAssociateSubpicture = vsp_AssociateSubpicture;
	vtable->vaDeassociateSubpicture = vsp_DeassociateSubpicture;
	vtable->vaQueryDisplayAttributes = vsp_QueryDisplayAttributes;
	vtable->vaGetDisplayAttributes = vsp_GetDisplayAttributes;
	vtable->vaSetDisplayAttributes = vsp_SetDisplayAttributes;
	vtable->vaQuerySurfaceAttributes = vsp_QuerySurfaceAttributes;
	vtable->vaExportSurfaceHandle = vsp_ExportSurfaceHandle;
	vtable->vaLockSurface = vsp_LockSurface;
	vtable->vaUnlockSurface = vsp_UnlockSurface;

	return VA_STATUS_SUCCESS;
}

__attribute__((visibility("default")))
VAStatus VA_DRIVER_INIT_FUNC(VADriverContextP ctx)
{
	return vsp_driver_init_version(ctx, VA_MAJOR_VERSION, VA_MINOR_VERSION);
}

/*
 * Compatibility aliases for common VA-API 1.x minor versions across Debian,
 * Arch Linux ARM, and Fedora. All vtable slots populated above have been
 * ABI-stable since VA-API 1.1.
 */
#if defined(VA_MAJOR_VERSION) && VA_MAJOR_VERSION == 1
#if VA_MINOR_VERSION != 14
__attribute__((visibility("default")))
VAStatus __vaDriverInit_1_14(VADriverContextP ctx)
{
	return vsp_driver_init_version(ctx, 1, 14);
}
#endif
#if VA_MINOR_VERSION != 17
__attribute__((visibility("default")))
VAStatus __vaDriverInit_1_17(VADriverContextP ctx)
{
	return vsp_driver_init_version(ctx, 1, 17);
}
#endif
#if VA_MINOR_VERSION != 18
__attribute__((visibility("default")))
VAStatus __vaDriverInit_1_18(VADriverContextP ctx)
{
	return vsp_driver_init_version(ctx, 1, 18);
}
#endif
#if VA_MINOR_VERSION != 20
__attribute__((visibility("default")))
VAStatus __vaDriverInit_1_20(VADriverContextP ctx)
{
	return vsp_driver_init_version(ctx, 1, 20);
}
#endif
#if VA_MINOR_VERSION != 22
__attribute__((visibility("default")))
VAStatus __vaDriverInit_1_22(VADriverContextP ctx)
{
	return vsp_driver_init_version(ctx, 1, 22);
}
#endif
#endif
