/* SPDX-License-Identifier: MIT */
/*
 * AV1 CDEF (Spec 7.15) & 7x7 Separable Wiener Loop Restoration (Spec 7.17.4)
 * Bit-exact 8-bit CPU reference + multithreaded benchmark harness.
 */
#ifndef AV1_FILTERS_REF_H
#define AV1_FILTERS_REF_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Per-64x64 superblock CDEF parameters (matching AV1 spec 7.15) */
struct av1_cdef_params {
	uint8_t pri_strength; /* 0..60 (step 4 in spec: pri_strength = strength & ~3, or 0..15 << 2) */
	uint8_t sec_strength; /* 0, 1, 2, 4 */
	uint8_t damping;      /* 3..6 for 8-bit */
	uint8_t _pad;
};

/* Per-64x64 restoration unit symmetric 7-tap Wiener taps:
 * full taps = [t0, t1, t2, 128 - 2*(t0+t1+t2), t2, t1, t0]
 */
struct av1_wiener_unit {
	int16_t h[3]; /* h0 in [-5,10], h1 in [-23,8], h2 in [-17,46] */
	int16_t v[3]; /* v0 in [-5,10], v1 in [-23,8], v2 in [-17,46] */
	uint32_t enabled; /* 1 = apply wiener, 0 = pass-through */
};

/* Fill deterministic test image with edges, diagonals, gradients and texture */
void av1_gen_test_frame(uint8_t *dst, int width, int height, int stride, uint32_t seed);

/* Fill deterministic per-64x64 CDEF & Wiener parameters */
void av1_gen_test_params(struct av1_cdef_params *cdef_sb,
			 struct av1_wiener_unit *wiener_ru,
			 int sb_cols, int sb_rows, uint32_t seed);

/* Single-block CDEF direction estimation (AV1 Spec 7.15.2) */
int av1_cdef_find_dir_8x8(const uint8_t *src, int stride, int *var_out);

/* Full-frame CDEF (8-bit, 8x8 blocks, per-64x64 SB params), single or multi-threaded */
void av1_cdef_frame_cpu(uint8_t *dst, const uint8_t *src,
			int width, int height, int stride,
			const struct av1_cdef_params *sb_params,
			int num_threads);

/* Full-frame 7x7 Wiener Loop Restoration (8-bit, per-64x64 RU params), single or multi-threaded */
void av1_wiener_frame_cpu(uint8_t *dst, const uint8_t *src,
			  int width, int height, int stride,
			  const struct av1_wiener_unit *ru_params,
			  int num_threads);

/* Compare two frames; returns mismatch count, sets max_abs_diff and first mismatch coords */
size_t av1_compare_frames(const uint8_t *a, const uint8_t *b,
			  int width, int height, int stride,
			  int *max_abs_diff, int *first_x, int *first_y);

#ifdef __cplusplus
}
#endif

#endif /* AV1_FILTERS_REF_H */
