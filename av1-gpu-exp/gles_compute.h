/* SPDX-License-Identifier: MIT */
/*
 * Dynamic-loaded Headless EGL + OpenGL ES 3.1 Compute backend for Mali-G57 (Panfrost).
 * Zero compile-time EGL/GLES/GBM header or sysroot dependencies.
 */
#ifndef GLES_COMPUTE_H
#define GLES_COMPUTE_H

#include "av1_filters_ref.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct gpu_ctx;

struct gpu_caps {
	char vendor[128];
	char renderer[128];
	char version[128];
	char backend_mode[64];
	int max_wg_count[3];
	int max_wg_size[3];
	int max_wg_invocations;
	int max_shared_mem;
	bool has_dmabuf_import;
	bool has_egl_image;
};

struct gpu_bench_result {
	/* Per-frame average times in milliseconds */
	double cdef_gpu_ms;           /* GPU-resident CDEF (glFinish each frame) */
	double wiener_gpu_ms;         /* GPU-resident Wiener (glFinish each frame) */
	double combined_gpu_ms;       /* GPU-resident CDEF -> Wiener chained (glFinish each frame) */
	double combined_pipelined_ms; /* GPU-resident CDEF -> Wiener pipelined (glFinish at end of batch) */
	double roundtrip_map_ms;      /* CPU write via glMapBufferRange + CDEF + Wiener + CPU readback */
	double upload_only_ms;        /* CPU write via glMapBufferRange + CDEF + Wiener (display-out, no CPU readback) */
	double dmabuf_import_ms;      /* DMA-BUF system-uncached -> EGLImage texture read + Wiener -> SSBO (0 if unavailable) */
	bool dmabuf_tested;
	bool cdef_bit_exact;
	bool wiener_bit_exact;
	bool combined_bit_exact;
	size_t cdef_mismatches;
	size_t wiener_mismatches;
	size_t combined_mismatches;
};

int gpu_ctx_create(struct gpu_ctx **out, struct gpu_caps *caps_out, const char *drm_node);
void gpu_ctx_destroy(struct gpu_ctx *ctx);

/* Run bit-exactness check + full benchmark suite on width x height frame */
int gpu_run_av1_bench(struct gpu_ctx *ctx,
		      int width, int height,
		      int warmup_frames, int bench_frames,
		      const uint8_t *src_frame,
		      const struct av1_cdef_params *cdef_sb,
		      const struct av1_wiener_unit *wiener_ru,
		      const uint8_t *ref_cdef,
		      const uint8_t *ref_wiener,
		      const uint8_t *ref_combined,
		      struct gpu_bench_result *res_out);

/* Run N frames of GPU CDEF + Wiener continuously (for CPU+GPU concurrency stress test) */
int gpu_run_av1_loop(struct gpu_ctx *ctx,
		     int width, int height, int frames,
		     const uint8_t *src_frame,
		     const struct av1_cdef_params *cdef_sb,
		     const struct av1_wiener_unit *wiener_ru,
		     double *avg_ms_out);

#ifdef __cplusplus
}
#endif

#endif /* GLES_COMPUTE_H */
