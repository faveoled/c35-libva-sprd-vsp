# AV1 Mali-G57 GPU Compute Hybrid Offload — Phase 0 Benchmark

Experimental study evaluating whether offloading AV1 loop filters (CDEF + 7x7 separable Wiener Loop Restoration) to Mali-G57 MC1 (`Panfrost` OpenGL ES 3.1 Compute) improves AV1 decode performance on Teclast P30 (UNISOC UMS9230 / T606).

## Build

```sh
make host      # x86_64 CPU self-test
make aarch64   # ARM64 binary (zero EGL/GLES/GBM compile-time header deps via dlopen)
```

## On-Device Results (Teclast P30, Mali-G57 MC1 @ 850 MHz, Mesa 25.0.7 Panfrost GLES 3.1)

All compute shaders (CDEF, Wiener, chained CDEF->Wiener, and DMA-BUF `system-uncached` -> `EGLImage` zero-copy Wiener) verified **100% BIT-EXACT (`mismatches=0`)** against the AV1 Spec 7.15 / 7.17.4 CPU reference.

### 1. Shader Optimization Impact (v1 naive vs v2 Valhall register-only)

| Kernel (1080p Y plane) | v1 (shared mem + dynamic local array) | v2 (Valhall register-only, zero TLS) | Speedup |
|---|---:|---:|---:|
| AV1 CDEF (dir + filter) | 403.27 ms | **70.97 ms** | 5.7x |
| AV1 7x7 Wiener LR (SSBO) | 37.42 ms | **8.51 ms** (117 fps) | 4.4x |
| AV1 7x7 Wiener LR (DMA-BUF 0-copy) | 35.30 ms | **9.53 ms** (105 fps) | 3.7x |

### 2. Concurrency & UMA Memory Overhead (1080p)

- CPU->GPU UMA map + copy (2 MiB): **0.81 ms**
- GPU->CPU readback (2 MiB): **3.38 ms**
- **6 CPU threads + Mali-G57 @ 850 MHz concurrent stress**: CPU throughput remained **100.0%** (`234.32` vs `234.37 Mops/s`), GPU remained **78.84 ms/frame** (no `DCDC_GPU` contention slowdown).

### 3. Comparison vs Real `libdav1d` (ARM64 `neon_dotprod` assembly, 8 cores)

| Workload (on P30) | Wall time (rtime) | FPS | CPU time (utime) |
|---|---:|---:|---:|
| 720p30 AV1 full decode (`libdav1d`) | 0.508 s / 60f | **118 fps** | 1.243 s |
| 1080p30 AV1 full decode (`libdav1d`, 8T) | 0.676 s / 60f | **89 fps** | 2.050 s |
| 1080p60 18 Mbps Film Grain (`grain=CPU`) | 1.468 s / 120f | **82 fps** | 6.440 s |
| 1080p60 18 Mbps Film Grain (`grain=GPU` offload) | 1.273 s / 120f | **94 fps** | **4.672 s (-27.5% CPU)** |

## Engineering Conclusion

1. **Mali-G57 MC1 GLES 3.1 Compute works reliably and bit-exactly** for AV1 kernels, with negligible UMA copy cost (< 1 ms upload) and zero CPU-GPU rail contention at 850 MHz.
2. **Wiener 7x7 on Mali-G57 reaches 4.14 ms (720p) / 8.51 ms (1080p)**, which is genuinely fast — faster than scalar C on 8 cores (12.72 ms).
3. **However, against real `libdav1d` hand-written ARM64 `neon_dotprod` assembly**, `libdav1d` decodes an *entire* 1080p AV1 frame (entropy + intra/inter + ITX + deblock + CDEF + LR combined) in only **11.27 ms (89 fps)**. Offloading CDEF (71 ms) or even Wiener (8.51 ms + 3.4 ms readback = ~12 ms) to Mali-G57 MC1 is **slower than letting `libdav1d` finish the whole frame on CPU NEON**.
4. **The one GPU offload that delivers real, measurable win today is Film Grain + presentation**: offloading AV1 Film Grain (`--vd-lavc-film-grain=gpu` with `--vo=gpu-next` / `libplacebo`) cuts CPU time by **27.5%** and raises 1080p60 18 Mbps AV1 decode from **82 fps to 94 fps** with zero custom decoder maintenance.
