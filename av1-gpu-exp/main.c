/* SPDX-License-Identifier: MIT */
/*
 * Phase 0 Feasibility Benchmark: AV1 CDEF + 7x7 Wiener Loop Restoration
 * CPU (1T / 4T / 8T) vs Mali-G57 GPU Compute (GLES 3.1 + DMA-BUF) + Concurrent Hybrid Test.
 */

#define _GNU_SOURCE
#include "av1_filters_ref.h"
#include "gles_compute.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static double now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static void print_sysfs_freq(const char *label, const char *path)
{
	FILE *f = fopen(path, "r");
	if (!f) return;
	char buf[64] = { 0 };
	if (fgets(buf, sizeof(buf), f)) {
		size_t n = strlen(buf);
		while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = '\0';
		printf("  %s: %s\n", label, buf);
	}
	fclose(f);
}

static int run_self_test(void)
{
	printf("=== AV1 Filter CPU Reference Self-Test ===\n");

	/* 1. Flat block direction invariance */
	uint8_t flat[64];
	memset(flat, 100, sizeof(flat));
	int var = -1;
	int dir = av1_cdef_find_dir_8x8(flat, 8, &var);
	if (var != 0) {
		fprintf(stderr, "FAIL: flat block var=%d (expected 0), dir=%d\n", var, dir);
		return 1;
	}

	/* 2. Horizontal stripes -> dir 2, vertical stripes -> dir 6 */
	uint8_t hstripe[64], vstripe[64];
	for (int y = 0; y < 8; y++) {
		for (int x = 0; x < 8; x++) {
			hstripe[y * 8 + x] = (y & 1) ? 220 : 30;
			vstripe[y * 8 + x] = (x & 1) ? 220 : 30;
		}
	}
	int hvar = 0, vvar = 0;
	int hdir = av1_cdef_find_dir_8x8(hstripe, 8, &hvar);
	int vdir = av1_cdef_find_dir_8x8(vstripe, 8, &vvar);
	if (hdir != 2 || hvar <= 0 || vdir != 6 || vvar <= 0) {
		fprintf(stderr, "FAIL: stripe dir h=(%d,%d) v=(%d,%d)\n", hdir, hvar, vdir, vvar);
		return 1;
	}

	/* 3. Identity Wiener filter preserves all pixel values 0..255 */
	const int w = 256, h = 128;
	uint8_t *src = malloc((size_t)w * h);
	uint8_t *out1 = malloc((size_t)w * h);
	uint8_t *out2 = malloc((size_t)w * h);
	int sb_cols = (w + 63) >> 6;
	int sb_rows = (h + 63) >> 6;
	struct av1_cdef_params *cp = calloc((size_t)sb_cols * sb_rows, sizeof(*cp));
	struct av1_wiener_unit *wp = calloc((size_t)sb_cols * sb_rows, sizeof(*wp));
	av1_gen_test_frame(src, w, h, w, 0x1111U);
	for (int i = 0; i < sb_cols * sb_rows; i++) {
		wp[i].enabled = 1;
		/* h0=h1=h2=0 -> h3=128 (identity) */
	}
	av1_wiener_frame_cpu(out1, src, w, h, w, wp, 1);
	int md = 0, fx = 0, fy = 0;
	size_t mm = av1_compare_frames(src, out1, w, h, w, &md, &fx, &fy);
	if (mm != 0) {
		fprintf(stderr, "FAIL: identity wiener mismatch=%zu max_diff=%d at (%d,%d)\n",
			mm, md, fx, fy);
		return 1;
	}

	/* 4. Single-thread vs 8-thread bit-exactness on non-trivial params */
	av1_gen_test_params(cp, wp, sb_cols, sb_rows, 0x2222U);
	av1_cdef_frame_cpu(out1, src, w, h, w, cp, 1);
	av1_cdef_frame_cpu(out2, src, w, h, w, cp, 8);
	if (av1_compare_frames(out1, out2, w, h, w, &md, &fx, &fy) != 0) {
		fprintf(stderr, "FAIL: CDEF 1T vs 8T mismatch!\n");
		return 1;
	}
	av1_wiener_frame_cpu(out1, src, w, h, w, wp, 1);
	av1_wiener_frame_cpu(out2, src, w, h, w, wp, 8);
	if (av1_compare_frames(out1, out2, w, h, w, &md, &fx, &fy) != 0) {
		fprintf(stderr, "FAIL: Wiener 1T vs 8T mismatch!\n");
		return 1;
	}

	free(src); free(out1); free(out2); free(cp); free(wp);
	printf("ALL CPU REFERENCE SELF-TESTS PASSED (dir h=%d/v=%d, identity wiener=0 diff, MT=bit-exact)\n",
	       hdir, vdir);
	return 0;
}

/* ---------- Simulated CPU Entropy/Reconstruction Load for Concurrency Test ---------- */

struct cpu_load_ctx {
	atomic_int stop;
	atomic_ullong ops;
};

static void *cpu_entropy_worker(void *arg)
{
	struct cpu_load_ctx *c = (struct cpu_load_ctx *)arg;
	uint32_t rng = 0x13579bdfU ^ (uint32_t)(uintptr_t)&arg;
	uint32_t cdf[16];
	for (int i = 0; i < 16; i++) cdf[i] = (uint32_t)((16 - i) * 2048);

	unsigned long long local_ops = 0;
	while (!atomic_load_explicit(&c->stop, memory_order_relaxed)) {
		uint32_t acc = 0;
		for (int i = 0; i < 4096; i++) {
			/* Simulate branchy serial CDF symbol decode + update */
			rng = rng * 1664525U + 1013904223U;
			uint32_t val = (rng >> 17) & 32767U;
			int sym = 0;
			while (sym < 15 && val < cdf[sym]) sym++;
			cdf[sym] += (32768U - cdf[sym]) >> 5;
			acc += (uint32_t)sym;
		}
		if (acc == 0xFFFFFFFFU) printf("%u", acc); /* prevent DCE */
		local_ops += 4096ULL;
	}
	atomic_fetch_add(&c->ops, local_ops);
	return NULL;
}

static int run_resolution_bench(struct gpu_ctx *gctx, int width, int height, int bench_frames)
{
	size_t nbytes = (size_t)width * (size_t)height;
	int sb_cols = (width + 63) >> 6;
	int sb_rows = (height + 63) >> 6;
	int sb_count = sb_cols * sb_rows;

	uint8_t *src = malloc(nbytes);
	uint8_t *ref_cdef = malloc(nbytes);
	uint8_t *ref_wiener = malloc(nbytes);
	uint8_t *ref_comb = malloc(nbytes);
	struct av1_cdef_params *cdef_sb = calloc((size_t)sb_count, sizeof(*cdef_sb));
	struct av1_wiener_unit *wiener_ru = calloc((size_t)sb_count, sizeof(*wiener_ru));

	if (!src || !ref_cdef || !ref_wiener || !ref_comb || !cdef_sb || !wiener_ru) {
		fprintf(stderr, "OOM for %dx%d\n", width, height);
		return 1;
	}

	av1_gen_test_frame(src, width, height, width, 0xCAFEBABEU ^ (uint32_t)width);
	av1_gen_test_params(cdef_sb, wiener_ru, sb_cols, sb_rows, 0xDEADBEEFU ^ (uint32_t)height);

	printf("\n===========================================================\n");
	printf("Resolution: %dx%d (Y plane = %.2f MiB, %d SBs/RUs, %d frames)\n",
	       width, height, (double)nbytes / (1024.0 * 1024.0), sb_count, bench_frames);
	printf("===========================================================\n");

	/* Reference outputs + CPU timing */
	int cpu_iters = (width >= 1920) ? 10 : 20;
	int thread_counts[3] = { 1, 4, 8 };
	double cpu_cdef_ms[3] = { 0 }, cpu_wiener_ms[3] = { 0 };

	for (int ti = 0; ti < 3; ti++) {
		int nt = thread_counts[ti];
		/* Warmup */
		av1_cdef_frame_cpu(ref_cdef, src, width, height, width, cdef_sb, nt);
		double t0 = now_ms();
		for (int i = 0; i < cpu_iters; i++)
			av1_cdef_frame_cpu(ref_cdef, src, width, height, width, cdef_sb, nt);
		cpu_cdef_ms[ti] = (now_ms() - t0) / cpu_iters;

		av1_wiener_frame_cpu(ref_wiener, src, width, height, width, wiener_ru, nt);
		t0 = now_ms();
		for (int i = 0; i < cpu_iters; i++)
			av1_wiener_frame_cpu(ref_wiener, src, width, height, width, wiener_ru, nt);
		cpu_wiener_ms[ti] = (now_ms() - t0) / cpu_iters;

		printf("  CPU %dT : CDEF = %6.2f ms | Wiener = %6.2f ms | Total = %6.2f ms (%.1f fps)\n",
		       nt, cpu_cdef_ms[ti], cpu_wiener_ms[ti],
		       cpu_cdef_ms[ti] + cpu_wiener_ms[ti],
		       1000.0 / (cpu_cdef_ms[ti] + cpu_wiener_ms[ti]));
	}
	/* Compute chained reference: CDEF -> Wiener */
	av1_wiener_frame_cpu(ref_comb, ref_cdef, width, height, width, wiener_ru, 8);

	if (gctx) {
		struct gpu_bench_result gres;
		int rc = gpu_run_av1_bench(gctx, width, height, 5, bench_frames,
					   src, cdef_sb, wiener_ru,
					   ref_cdef, ref_wiener, ref_comb, &gres);
		if (rc != 0) {
			fprintf(stderr, "  GPU bench failed: rc=%d\n", rc);
		} else {
			printf("\n  Bit-Exactness vs AV1 CPU Reference:\n");
			printf("    CDEF     : %s (mismatches=%zu)\n",
			       gres.cdef_bit_exact ? "BIT_EXACT_PASS" : "FAIL", gres.cdef_mismatches);
			printf("    Wiener   : %s (mismatches=%zu)\n",
			       gres.wiener_bit_exact ? "BIT_EXACT_PASS" : "FAIL", gres.wiener_mismatches);
			printf("    Combined : %s (mismatches=%zu)\n",
			       gres.combined_bit_exact ? "BIT_EXACT_PASS" : "FAIL", gres.combined_mismatches);

			printf("\n  GPU Compute Timings (Mali-G57 GLES 3.1):\n");
			printf("    CDEF only (glFinish/frame)         : %6.2f ms\n", gres.cdef_gpu_ms);
			printf("    Wiener only (glFinish/frame)       : %6.2f ms\n", gres.wiener_gpu_ms);
			printf("    CDEF+Wiener chained (glFinish/frm) : %6.2f ms (%.1f fps)\n",
			       gres.combined_gpu_ms, 1000.0 / gres.combined_gpu_ms);
			printf("    CDEF+Wiener pipelined (batch)      : %6.2f ms (%.1f fps)\n",
			       gres.combined_pipelined_ms, 1000.0 / gres.combined_pipelined_ms);
			printf("    CPU->GPU map + CDEF+Wiener (disp)  : %6.2f ms (%.1f fps)\n",
			       gres.upload_only_ms, 1000.0 / gres.upload_only_ms);
			printf("    CPU->GPU + CDEF+Wiener + CPU read  : %6.2f ms (%.1f fps)\n",
			       gres.roundtrip_map_ms, 1000.0 / gres.roundtrip_map_ms);
			if (gres.dmabuf_tested) {
				printf("    DMA-BUF EGLImage Wiener (0-copy)   : %6.2f ms (BIT_EXACT_PASS)\n",
				       gres.dmabuf_import_ms);
			} else {
				printf("    DMA-BUF EGLImage Wiener            : skipped/unavailable\n");
			}

			double cpu8 = cpu_cdef_ms[2] + cpu_wiener_ms[2];
			printf("\n  Speedup vs CPU 8T (%.2f ms):\n", cpu8);
			printf("    GPU-resident pipelined : %.2fx\n", cpu8 / gres.combined_pipelined_ms);
			printf("    Upload+Compute (disp)  : %.2fx\n", cpu8 / gres.upload_only_ms);
			printf("    Full CPU roundtrip     : %.2fx\n", cpu8 / gres.roundtrip_map_ms);
		}
	}

	/* Concurrency stress test on 1080p: 6 CPU threads + GPU simultaneously */
	if (gctx && width >= 1920) {
		printf("\n--- Hybrid Concurrency Test (6 CPU entropy threads + Mali-G57 1080p) ---\n");
		struct cpu_load_ctx cload;
		pthread_t ctids[6];

		/* Baseline: 6 CPU threads alone for 2.0s */
		atomic_store(&cload.stop, 0);
		atomic_store(&cload.ops, 0);
		double t0 = now_ms();
		for (int i = 0; i < 6; i++)
			pthread_create(&ctids[i], NULL, cpu_entropy_worker, &cload);
		usleep(2000000);
		atomic_store(&cload.stop, 1);
		for (int i = 0; i < 6; i++) pthread_join(ctids[i], NULL);
		double solo_ms = now_ms() - t0;
		double solo_mops = (double)atomic_load(&cload.ops) / (solo_ms * 1000.0);

		/* Concurrent: 6 CPU threads + GPU running 60 frames of 1080p CDEF+Wiener */
		atomic_store(&cload.stop, 0);
		atomic_store(&cload.ops, 0);
		for (int i = 0; i < 6; i++)
			pthread_create(&ctids[i], NULL, cpu_entropy_worker, &cload);
		double gpu_conc_ms = 0.0;
		t0 = now_ms();
		gpu_run_av1_loop(gctx, width, height, 60, src, cdef_sb, wiener_ru, &gpu_conc_ms);
		double conc_elapsed = now_ms() - t0;
		atomic_store(&cload.stop, 1);
		for (int i = 0; i < 6; i++) pthread_join(ctids[i], NULL);
		double conc_mops = (double)atomic_load(&cload.ops) / (conc_elapsed * 1000.0);

		printf("  CPU 6T solo throughput       : %.2f Mops/s\n", solo_mops);
		printf("  CPU 6T concurrent w/ GPU     : %.2f Mops/s (%.1f%% of solo)\n",
		       conc_mops, 100.0 * conc_mops / solo_mops);
		printf("  GPU 1080p CDEF+Wiener (conc) : %.2f ms/frame (%.1f fps)\n",
		       gpu_conc_ms, 1000.0 / gpu_conc_ms);
		print_sysfs_freq("CPU0 freq (kHz)", "/sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq");
		print_sysfs_freq("CPU6 freq (kHz)", "/sys/devices/system/cpu/cpu6/cpufreq/scaling_cur_freq");
		print_sysfs_freq("GPU  freq (Hz) ", "/sys/class/devfreq/23100000.gpu/cur_freq");
	}

	free(src); free(ref_cdef); free(ref_wiener); free(ref_comb);
	free(cdef_sb); free(wiener_ru);
	return 0;
}

int main(int argc, char **argv)
{
	bool self_test_only = false;
	bool cpu_only = false;
	const char *drm_node = "/dev/dri/renderD128";
	int frames = 40;

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--self-test") == 0) {
			self_test_only = true;
		} else if (strcmp(argv[i], "--cpu-only") == 0) {
			cpu_only = true;
		} else if (strcmp(argv[i], "--node") == 0 && i + 1 < argc) {
			drm_node = argv[++i];
		} else if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc) {
			frames = atoi(argv[++i]);
			if (frames < 1) frames = 1;
		}
	}

	if (run_self_test() != 0)
		return 1;
	if (self_test_only)
		return 0;

	struct gpu_ctx *gctx = NULL;
	struct gpu_caps caps;
	if (!cpu_only) {
		int rc = gpu_ctx_create(&gctx, &caps, drm_node);
		if (rc != 0) {
			fprintf(stderr, "WARNING: GPU init failed (%d); continuing with CPU-only.\n", rc);
		} else {
			printf("\n=== GPU Context Ready ===\n");
			printf("  Backend   : %s (%s)\n", caps.backend_mode, drm_node);
			printf("  Vendor    : %s\n", caps.vendor);
			printf("  Renderer  : %s\n", caps.renderer);
			printf("  Version   : %s\n", caps.version);
			printf("  WG count  : %d x %d x %d\n",
			       caps.max_wg_count[0], caps.max_wg_count[1], caps.max_wg_count[2]);
			printf("  WG size   : %d x %d x %d (max invocations=%d, shared=%d B)\n",
			       caps.max_wg_size[0], caps.max_wg_size[1], caps.max_wg_size[2],
			       caps.max_wg_invocations, caps.max_shared_mem);
			printf("  DMA-BUF   : import=%d egl_image=%d\n",
			       caps.has_dmabuf_import, caps.has_egl_image);
			print_sysfs_freq("CPU0 freq (kHz)", "/sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq");
			print_sysfs_freq("CPU6 freq (kHz)", "/sys/devices/system/cpu/cpu6/cpufreq/scaling_cur_freq");
			print_sysfs_freq("GPU  freq (Hz) ", "/sys/class/devfreq/23100000.gpu/cur_freq");
		}
	}

	run_resolution_bench(gctx, 1280, 720, frames);
	run_resolution_bench(gctx, 1920, 1080, frames);

	gpu_ctx_destroy(gctx);
	return 0;
}
