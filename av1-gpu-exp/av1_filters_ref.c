/* SPDX-License-Identifier: MIT */
/*
 * AV1 CDEF (Spec 7.15) & 7x7 Separable Wiener Loop Restoration (Spec 7.17.4)
 * Bit-exact 8-bit CPU reference implementation (single & multi-threaded).
 */

#include "av1_filters_ref.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

static inline int clamp_i(int v, int lo, int hi)
{
	return v < lo ? lo : (v > hi ? hi : v);
}

static inline int min_i(int a, int b) { return a < b ? a : b; }
static inline int max_i(int a, int b) { return a > b ? a : b; }
static inline int abs_i(int a) { return a < 0 ? -a : a; }

static inline int floor_log2_pos(int x)
{
	int r = 0;
	while (x > 1) {
		x >>= 1;
		r++;
	}
	return r;
}

/* AV1 Spec 7.15.2 direction tables */
static const int cdef_directions[8][2][2] = {
	/* dir: { {dy1, dx1}, {dy2, dx2} } */
	{ { -1,  1 }, { -2,  2 } }, /* 0: 45 deg */
	{ {  0,  1 }, { -1,  2 } }, /* 1: 63 deg */
	{ {  0,  1 }, {  0,  2 } }, /* 2: 0 deg (horizontal) */
	{ {  0,  1 }, {  1,  2 } }, /* 3: 117 deg */
	{ {  1,  1 }, {  2,  2 } }, /* 4: 135 deg */
	{ {  1,  0 }, {  2,  1 } }, /* 5: 153 deg */
	{ {  1,  0 }, {  2,  0 } }, /* 6: 90 deg (vertical) */
	{ {  1,  0 }, {  2, -1 } }, /* 7: 27 deg */
};

static const int cdef_div_table[9] = {
	0, 840, 420, 280, 210, 168, 140, 120, 105
};

static inline int cdef_constrain(int diff, int threshold, int damping)
{
	if (!threshold)
		return 0;
	int shift = max_i(0, damping - floor_log2_pos(threshold));
	int adiff = abs_i(diff);
	int mag = min_i(adiff, max_i(0, threshold - (adiff >> shift)));
	return diff < 0 ? -mag : mag;
}

int av1_cdef_find_dir_8x8(const uint8_t *src, int stride, int *var_out)
{
	int partial[8][15];
	int cost[8];
	int best_dir = 0;
	int best_cost = 0;
	int x, y, i;

	memset(partial, 0, sizeof(partial));

	for (y = 0; y < 8; y++) {
		const uint8_t *row = src + y * stride;
		for (x = 0; x < 8; x++) {
			int px = (int)row[x] - 128;
			partial[0][y + x] += px;
			partial[1][y + (x >> 1)] += px;
			partial[2][y] += px;
			partial[3][3 + y - (x >> 1)] += px;
			partial[4][7 + y - x] += px;
			partial[5][3 - (y >> 1) + x] += px;
			partial[6][x] += px;
			partial[7][(y >> 1) + x] += px;
		}
	}

	cost[2] = 0;
	cost[6] = 0;
	for (i = 0; i < 8; i++) {
		cost[2] += partial[2][i] * partial[2][i];
		cost[6] += partial[6][i] * partial[6][i];
	}
	cost[2] *= 105;
	cost[6] *= 105;

	cost[0] = partial[0][7] * partial[0][7] * 105;
	cost[4] = partial[4][7] * partial[4][7] * 105;
	for (i = 0; i < 7; i++) {
		int w = cdef_div_table[i + 1];
		cost[0] += (partial[0][i] * partial[0][i] +
			    partial[0][14 - i] * partial[0][14 - i]) * w;
		cost[4] += (partial[4][i] * partial[4][i] +
			    partial[4][14 - i] * partial[4][14 - i]) * w;
	}

	for (int d = 1; d < 8; d += 2) {
		int c = 0;
		for (i = 0; i < 3; i++) {
			int w = cdef_div_table[(i + 1) * 2];
			c += (partial[d][i] * partial[d][i] +
			      partial[d][10 - i] * partial[d][10 - i]) * w;
		}
		for (i = 3; i < 8; i++)
			c += partial[d][i] * partial[d][i] * 105;
		cost[d] = c;
	}

	for (i = 0; i < 8; i++) {
		if (cost[i] > best_cost) {
			best_cost = cost[i];
			best_dir = i;
		}
	}

	if (var_out)
		*var_out = (best_cost - cost[(best_dir + 4) & 7]) >> 10;
	return best_dir;
}

static void cdef_filter_8x8(uint8_t *dst, const uint8_t *src,
			    int width, int height, int stride,
			    int bx, int by,
			    const struct av1_cdef_params *p)
{
	int bw = min_i(8, width - bx);
	int bh = min_i(8, height - by);
	int pri = (int)p->pri_strength;
	int sec = (int)p->sec_strength;
	int damping = (int)p->damping;
	int dir = 0, var = 0;

	if (pri == 0 && sec == 0) {
		for (int y = 0; y < bh; y++)
			memcpy(dst + (by + y) * stride + bx,
			       src + (by + y) * stride + bx, (size_t)bw);
		return;
	}

	/* Only compute direction when full 8x8 block is in bounds (matches shader) */
	if (bw == 8 && bh == 8) {
		dir = av1_cdef_find_dir_8x8(src + by * stride + bx, stride, &var);
	} else {
		uint8_t tmp[64];
		for (int y = 0; y < 8; y++) {
			int sy = clamp_i(by + y, 0, height - 1);
			for (int x = 0; x < 8; x++) {
				int sx = clamp_i(bx + x, 0, width - 1);
				tmp[y * 8 + x] = src[sy * stride + sx];
			}
		}
		dir = av1_cdef_find_dir_8x8(tmp, 8, &var);
	}

	int pri_taps[2];
	if (pri & 1) {
		pri_taps[0] = 3;
		pri_taps[1] = 3;
	} else {
		pri_taps[0] = 4;
		pri_taps[1] = 2;
	}
	int sec_taps[2] = { 2, 1 };

	int adj_pri = var ? ((pri * (4 + min_i(var >> 6, 12)) + 8) >> 4) : 0;
	int dir_s1 = (dir + 2) & 7;
	int dir_s2 = (dir + 6) & 7;

	for (int ly = 0; ly < bh; ly++) {
		int y = by + ly;
		for (int lx = 0; lx < bw; lx++) {
			int x = bx + lx;
			int px = (int)src[y * stride + x];
			int sum = 0;
			int min_v = px;
			int max_v = px;

			for (int k = 0; k < 2; k++) {
				int dy = cdef_directions[dir][k][0];
				int dx = cdef_directions[dir][k][1];
				int w = pri_taps[k];

				int ny0 = y + dy, nx0 = x + dx;
				if ((unsigned)nx0 < (unsigned)width && (unsigned)ny0 < (unsigned)height) {
					int v = (int)src[ny0 * stride + nx0];
					sum += w * cdef_constrain(v - px, adj_pri, damping);
					if (v < min_v) min_v = v;
					if (v > max_v) max_v = v;
				}
				int ny1 = y - dy, nx1 = x - dx;
				if ((unsigned)nx1 < (unsigned)width && (unsigned)ny1 < (unsigned)height) {
					int v = (int)src[ny1 * stride + nx1];
					sum += w * cdef_constrain(v - px, adj_pri, damping);
					if (v < min_v) min_v = v;
					if (v > max_v) max_v = v;
				}

				int sw = sec_taps[k];
				int sdy1 = cdef_directions[dir_s1][k][0];
				int sdx1 = cdef_directions[dir_s1][k][1];
				int sdy2 = cdef_directions[dir_s2][k][0];
				int sdx2 = cdef_directions[dir_s2][k][1];

				const int offs[4][2] = {
					{  sdy1,  sdx1 },
					{ -sdy1, -sdx1 },
					{  sdy2,  sdx2 },
					{ -sdy2, -sdx2 },
				};
				for (int j = 0; j < 4; j++) {
					int sy = y + offs[j][0];
					int sx = x + offs[j][1];
					if ((unsigned)sx < (unsigned)width && (unsigned)sy < (unsigned)height) {
						int v = (int)src[sy * stride + sx];
						sum += sw * cdef_constrain(v - px, sec, damping);
						if (v < min_v) min_v = v;
						if (v > max_v) max_v = v;
					}
				}
			}

			int res = px + ((8 + sum - (sum < 0 ? 1 : 0)) >> 4);
			dst[y * stride + x] = (uint8_t)clamp_i(res, min_v, max_v);
		}
	}
}

/* ---------- Multithreaded CDEF ---------- */

struct cdef_job {
	uint8_t *dst;
	const uint8_t *src;
	int width, height, stride;
	const struct av1_cdef_params *sb_params;
	int sb_cols;
	int by_start, by_end;
};

static void *cdef_worker(void *arg)
{
	struct cdef_job *j = (struct cdef_job *)arg;
	for (int by = j->by_start; by < j->by_end; by += 8) {
		int sby = by >> 6;
		for (int bx = 0; bx < j->width; bx += 8) {
			int sbx = bx >> 6;
			cdef_filter_8x8(j->dst, j->src, j->width, j->height, j->stride,
					bx, by, &j->sb_params[sby * j->sb_cols + sbx]);
		}
	}
	return NULL;
}

void av1_cdef_frame_cpu(uint8_t *dst, const uint8_t *src,
			int width, int height, int stride,
			const struct av1_cdef_params *sb_params,
			int num_threads)
{
	int sb_cols = (width + 63) >> 6;
	int block_rows = (height + 7) >> 3;

	if (num_threads <= 1 || block_rows < 2) {
		struct cdef_job j = { dst, src, width, height, stride, sb_params, sb_cols, 0, height };
		cdef_worker(&j);
		return;
	}
	if (num_threads > 16) num_threads = 16;
	if (num_threads > block_rows) num_threads = block_rows;

	pthread_t tids[16];
	struct cdef_job jobs[16];
	for (int t = 0; t < num_threads; t++) {
		int r0 = (block_rows * t) / num_threads;
		int r1 = (block_rows * (t + 1)) / num_threads;
		jobs[t] = (struct cdef_job){
			.dst = dst, .src = src,
			.width = width, .height = height, .stride = stride,
			.sb_params = sb_params, .sb_cols = sb_cols,
			.by_start = r0 * 8,
			.by_end = min_i(r1 * 8, height),
		};
		if (t > 0)
			pthread_create(&tids[t], NULL, cdef_worker, &jobs[t]);
	}
	cdef_worker(&jobs[0]);
	for (int t = 1; t < num_threads; t++)
		pthread_join(tids[t], NULL);
}

/* ---------- 7x7 Separable Wiener Loop Restoration (AV1 Spec 7.17.4) ---------- */

static void wiener_unit_64x64(uint8_t *dst, const uint8_t *src,
			      int width, int height, int stride,
			      int ux, int uy,
			      const struct av1_wiener_unit *ru)
{
	int uw = min_i(64, width - ux);
	int uh = min_i(64, height - uy);

	if (!ru->enabled) {
		for (int y = 0; y < uh; y++)
			memcpy(dst + (uy + y) * stride + ux,
			       src + (uy + y) * stride + ux, (size_t)uw);
		return;
	}

	int h0 = ru->h[0], h1 = ru->h[1], h2 = ru->h[2];
	int h3 = 128 - 2 * (h0 + h1 + h2);
	int v0 = ru->v[0], v1 = ru->v[1], v2 = ru->v[2];
	int v3 = 128 - 2 * (v0 + v1 + v2);

	/* Intermediate buffer: (uh + 6) rows x uw cols, values in [0, 8191] */
	uint16_t tmp[(64 + 6) * 64];

	for (int ry = -3; ry < uh + 3; ry++) {
		int sy = clamp_i(uy + ry, 0, height - 1);
		const uint8_t *row = src + sy * stride;
		uint16_t *trow = tmp + (ry + 3) * 64;

		/* Fast path when interior x has 3-pixel margin on both sides */
		int lx = 0;
		for (; lx < uw; lx++) {
			int x = ux + lx;
			int p_m3 = row[clamp_i(x - 3, 0, width - 1)];
			int p_m2 = row[clamp_i(x - 2, 0, width - 1)];
			int p_m1 = row[clamp_i(x - 1, 0, width - 1)];
			int p_0  = row[x];
			int p_p1 = row[clamp_i(x + 1, 0, width - 1)];
			int p_p2 = row[clamp_i(x + 2, 0, width - 1)];
			int p_p3 = row[clamp_i(x + 3, 0, width - 1)];

			int sum_h = h0 * (p_m3 + p_p3) +
				    h1 * (p_m2 + p_p2) +
				    h2 * (p_m1 + p_p1) +
				    h3 * p_0;
			int hv = (sum_h + 16384 + 4) >> 3;
			trow[lx] = (uint16_t)clamp_i(hv, 0, 8191);
		}
	}

	for (int ly = 0; ly < uh; ly++) {
		const uint16_t *r0 = tmp + (ly + 0) * 64;
		const uint16_t *r1 = tmp + (ly + 1) * 64;
		const uint16_t *r2 = tmp + (ly + 2) * 64;
		const uint16_t *r3 = tmp + (ly + 3) * 64;
		const uint16_t *r4 = tmp + (ly + 4) * 64;
		const uint16_t *r5 = tmp + (ly + 5) * 64;
		const uint16_t *r6 = tmp + (ly + 6) * 64;
		uint8_t *drow = dst + (uy + ly) * stride + ux;

		for (int lx = 0; lx < uw; lx++) {
			int sum_v = v0 * ((int)r0[lx] + (int)r6[lx]) +
				    v1 * ((int)r1[lx] + (int)r5[lx]) +
				    v2 * ((int)r2[lx] + (int)r4[lx]) +
				    v3 * (int)r3[lx];
			int out = (sum_v - 262144 + 1024) >> 11;
			drow[lx] = (uint8_t)clamp_i(out, 0, 255);
		}
	}
}

struct wiener_job {
	uint8_t *dst;
	const uint8_t *src;
	int width, height, stride;
	const struct av1_wiener_unit *ru_params;
	int ru_cols;
	int ruy_start, ruy_end;
};

static void *wiener_worker(void *arg)
{
	struct wiener_job *j = (struct wiener_job *)arg;
	for (int ruy = j->ruy_start; ruy < j->ruy_end; ruy++) {
		int uy = ruy * 64;
		for (int rux = 0; rux < j->ru_cols; rux++) {
			wiener_unit_64x64(j->dst, j->src, j->width, j->height, j->stride,
					  rux * 64, uy, &j->ru_params[ruy * j->ru_cols + rux]);
		}
	}
	return NULL;
}

void av1_wiener_frame_cpu(uint8_t *dst, const uint8_t *src,
			  int width, int height, int stride,
			  const struct av1_wiener_unit *ru_params,
			  int num_threads)
{
	int ru_cols = (width + 63) >> 6;
	int ru_rows = (height + 63) >> 6;

	if (num_threads <= 1 || ru_rows < 2) {
		struct wiener_job j = { dst, src, width, height, stride, ru_params, ru_cols, 0, ru_rows };
		wiener_worker(&j);
		return;
	}
	if (num_threads > 16) num_threads = 16;
	if (num_threads > ru_rows) num_threads = ru_rows;

	pthread_t tids[16];
	struct wiener_job jobs[16];
	for (int t = 0; t < num_threads; t++) {
		int r0 = (ru_rows * t) / num_threads;
		int r1 = (ru_rows * (t + 1)) / num_threads;
		jobs[t] = (struct wiener_job){
			.dst = dst, .src = src,
			.width = width, .height = height, .stride = stride,
			.ru_params = ru_params, .ru_cols = ru_cols,
			.ruy_start = r0, .ruy_end = r1,
		};
		if (t > 0)
			pthread_create(&tids[t], NULL, wiener_worker, &jobs[t]);
	}
	wiener_worker(&jobs[0]);
	for (int t = 1; t < num_threads; t++)
		pthread_join(tids[t], NULL);
}

/* ---------- Synthetic Test Generators & Verifier ---------- */

static inline uint32_t xorshift32(uint32_t *s)
{
	uint32_t x = *s;
	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	*s = x;
	return x;
}

void av1_gen_test_frame(uint8_t *dst, int width, int height, int stride, uint32_t seed)
{
	uint32_t rng = seed ? seed : 0x12345678U;
	for (int y = 0; y < height; y++) {
		uint8_t *row = dst + y * stride;
		for (int x = 0; x < width; x++) {
			int v;
			/* Mix directional stripes, sharp edges, gradients, and noise */
			int block = ((x >> 6) + (y >> 6) * 3) & 3;
			if (block == 0) {
				v = (((x + y) & 15) < 8) ? 210 : 40;
			} else if (block == 1) {
				v = (((x * 2 - y) & 31) < 16) ? 190 : 60;
			} else if (block == 2) {
				v = (x * 255) / (width > 1 ? width - 1 : 1);
			} else {
				v = 128 + (((x & 7) == 0 || (y & 7) == 0) ? 70 : -30);
			}
			int noise = (int)(xorshift32(&rng) % 25U) - 12;
			row[x] = (uint8_t)clamp_i(v + noise, 0, 255);
		}
	}
}

void av1_gen_test_params(struct av1_cdef_params *cdef_sb,
			 struct av1_wiener_unit *wiener_ru,
			 int sb_cols, int sb_rows, uint32_t seed)
{
	uint32_t rng = seed ? seed : 0x9e3779b9U;
	static const uint8_t sec_vals[4] = { 0, 1, 2, 4 };
	int total = sb_cols * sb_rows;

	for (int i = 0; i < total; i++) {
		uint32_t r = xorshift32(&rng);
		if (cdef_sb) {
			/* Include mix of active strengths and occasional skip (0) */
			if ((r & 15U) == 0U) {
				cdef_sb[i].pri_strength = 0;
				cdef_sb[i].sec_strength = 0;
			} else {
				cdef_sb[i].pri_strength = (uint8_t)((r >> 4) & 15U);
				cdef_sb[i].sec_strength = sec_vals[(r >> 8) & 3U];
			}
			cdef_sb[i].damping = (uint8_t)(3 + ((r >> 10) & 3U));
			cdef_sb[i]._pad = 0;
		}
		if (wiener_ru) {
			/* Valid AV1 Wiener tap ranges: h0[-5,10], h1[-23,8], h2[-17,46] */
			uint32_t r2 = xorshift32(&rng);
			wiener_ru[i].enabled = ((r2 & 15U) == 0U) ? 0U : 1U;
			wiener_ru[i].h[0] = (int16_t)((int)(r2 % 16U) - 5);
			wiener_ru[i].h[1] = (int16_t)((int)((r2 >> 4) % 32U) - 23);
			wiener_ru[i].h[2] = (int16_t)((int)((r2 >> 10) % 64U) - 17);
			uint32_t r3 = xorshift32(&rng);
			wiener_ru[i].v[0] = (int16_t)((int)(r3 % 16U) - 5);
			wiener_ru[i].v[1] = (int16_t)((int)((r3 >> 4) % 32U) - 23);
			wiener_ru[i].v[2] = (int16_t)((int)((r3 >> 10) % 64U) - 17);
		}
	}
}

size_t av1_compare_frames(const uint8_t *a, const uint8_t *b,
			  int width, int height, int stride,
			  int *max_abs_diff, int *first_x, int *first_y)
{
	size_t mismatches = 0;
	int max_d = 0, fx = -1, fy = -1;

	for (int y = 0; y < height; y++) {
		const uint8_t *ra = a + y * stride;
		const uint8_t *rb = b + y * stride;
		for (int x = 0; x < width; x++) {
			int d = abs_i((int)ra[x] - (int)rb[x]);
			if (d != 0) {
				if (mismatches == 0) {
					fx = x;
					fy = y;
				}
				mismatches++;
				if (d > max_d)
					max_d = d;
			}
		}
	}
	if (max_abs_diff) *max_abs_diff = max_d;
	if (first_x) *first_x = fx;
	if (first_y) *first_y = fy;
	return mismatches;
}
