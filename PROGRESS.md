# p30-libva-sprd-vsp Progress

Standalone VA-API (`libva`) hardware video decode driver (`sprd_vsp_drv_video.so`) for Teclast P30 (UNISOC UMS9230 / T606, VSP IP20).

## Milestone Status

- [x] **Milestone 1** — Project Layout, Headers & Minimal Loadable `libva` Driver Skeleton
  - Created `meson.build`, `meson_options.txt`, `src/vsp_drv.h`, `src/vsp_drv.c`.
  - Implemented `VA_DRIVER_INIT_FUNC` + VA-API 1.14/1.17/1.18/1.20/1.22 entrypoints.
  - Implemented runtime probing of `P30_VSP_LIB_DIR` (`/usr/lib/p30/vsp`) for `libp30.so` and vendor codec `.so`s (H.264 Baseline/ConstrainedBaseline/Main/High + gated hooks for HEVC Main, VP8, VP9).
  - Implemented config, context, buffer, surface (`system-uncached` DMA-BUF with `system` fallback), `vaExportSurfaceHandle` (`VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2` linear NV12 composed & separate layers), and NV12 image readback (`vaDeriveImage` / `vaGetImage`).
- [x] **Milestone 2** — H.264 VA-API Stateless -> Annex-B Bitstream Reconstructor + Host Unit Test
  - Created `src/h264_bitstream.h`, `src/h264_bitstream.c`, and `tests/test_h264_bitstream.c`; registered unit test in `meson.build`.
  - Implemented Exp-Golomb (`ue(v)`, `se(v)`), `rbsp_trailing_bits`, emulation-prevention byte (`0x00 0x00 0x03`) framing, slice header `pic_parameter_set_id` peeking, SPS/PPS synthesis (Constrained Baseline, Baseline, Main, High + custom 4x4/8x8 IQ matrices + frame cropping), and Annex-B slice assembly + NAL iteration.
  - Verified on Arch VM (`/tmp/vaapi-build/`): compiled with `gcc -Wall -Wextra -Werror` and `aarch64-linux-gnu-gcc -Wall -Wextra -Werror`, and passed all tests (including `-fsanitize=address,undefined`).
- [x] **Milestone 3** — VSP IP20 C Decode Backend (`vsp_backend.h` / `vsp_backend.c`)
  - Created `src/vsp_backend.h` and `src/vsp_backend.c`, and wired into `src/vsp_drv.h`, `src/vsp_drv.c`, and `meson.build`.
  - Implemented runtime `dlopen` of `libp30.so` (`RTLD_GLOBAL`) + `libomx_avcdec_hw_sprd.so` (`RTLD_LOCAL`) from `$P30_VSP_LIB_DIR` (default `/usr/lib/p30/vsp`).
  - Implemented `/dev/dma_heap/system-uncached` (fallback `/dev/dma_heap/system`) workspace arena (`bitstream`, `extra`, `mv`) mapped via `VPU_GET_IOVA` with strict `[0x20000000, 0x30000000)` aperture validation and `_Static_assert(sizeof(struct vpu_iommu_map_data) == 32)`.
  - Implemented zero-copy `VASurfaceID` DMA-BUF picture slot pool with reference-counted `bind`/`unbind` callbacks, `alloc_extra` (`H264DecMemInit`), and `alloc_mv` callbacks.
  - Implemented automatic `-10` resolution-change / `used=0` single-retry handling, SPS/PPS caching across P/B frames, and clean teardown (`H264Dec_ReleaseRefBuffers`, `VPU_FREE_IOVA`, `H264DecRelease`).
  - Verified clean `-std=gnu11 -O2 -fPIC -Wall -Wextra -Werror` compilation of `vsp_backend.c` and `h264_bitstream.c` on both x86_64 `gcc` and `aarch64-linux-gnu-gcc` in `/tmp/vaapi-build/`.
- [x] **Milestone 4** — Cross-Compile Check & Multi-Distro Packaging Stubs
  - Checked Arch VM toolchain: `aarch64-linux-gnu-gcc`, `gcc`, `linux/dma-buf.h`, `linux/dma-heap.h`, and `drm/drm_fourcc.h` are present (`libva` system headers are not installed on the VM).
  - Verified full `aarch64-linux-gnu-gcc -std=gnu11 -O2 -fPIC -fvisibility=hidden -Wall -Wextra -Werror -shared -Wl,--no-undefined` compile & link of `src/vsp_drv.c`, `src/h264_bitstream.c`, and `src/vsp_backend.c` into an ARM64 `sprd_vsp_drv_video.so` against upstream VA-API 1.22 declarations in `/tmp/vaapi-build/`; confirmed via `aarch64-linux-gnu-nm -D --defined-only` that only `__vaDriverInit_1_{14,17,18,20,22}` are exported.
  - Verified dynamic VA-API frontend lifecycle (`dlopen`, `__vaDriverInit_1_22`, runtime vendor `.so` probing, config/surface-attrib/context/buffer create+map+destroy, `vaTerminate`) on x86_64 under `-fsanitize=address,undefined` (`VA_LIFECYCLE_SMOKE_PASS`).
  - Added multi-distro packaging stubs (`packaging/arch/PKGBUILD`, `packaging/fedora/libva-sprd-vsp.spec`) and `README.md` with Debian, Arch Linux ARM, and Fedora build/install/test commands.

## Verified Commands

- H.264 bitstream unit tests (x86_64 `gcc` + ASan/UBSan + `aarch64-linux-gnu-gcc` object compile):
  - `gcc -std=gnu11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -DH264_BITSTREAM_STANDALONE -Isrc src/h264_bitstream.c tests/test_h264_bitstream.c -o test_h264_asan && ./test_h264_asan` -> **PASS** (`ALL H264 BITSTREAM TESTS PASSED`)
- VSP backend cross-compile check:
  - `aarch64-linux-gnu-gcc -std=gnu11 -O2 -fPIC -Wall -Wextra -Werror -Isrc -c src/vsp_backend.c -o vsp_backend.aarch64.o` -> **PASS** (0 warnings)
- Full ARM64 shared module link & export audit (in `/tmp/vaapi-build/`, cleaned after verification):
  - `aarch64-linux-gnu-gcc -std=gnu11 -O2 -fPIC -fvisibility=hidden -Wall -Wextra -Werror -D_GNU_SOURCE -Isrc -Icheck_inc -shared -Wl,--no-undefined src/vsp_drv.c src/h264_bitstream.c src/vsp_backend.c -lpthread -ldl -o sprd_vsp_drv_video.so` -> **PASS** (`ELF 64-bit LSB shared object, ARM aarch64`, exports `__vaDriverInit_1_{14,17,18,20,22}`)

## Next Steps

1. **On-device build & H.264 verification on Teclast P30**:
   - Build natively against Debian ARM64 `libva-dev` via `meson setup build && meson compile -C build && meson test -C build`.
   - Verify `LIBVA_DRIVER_NAME=sprd_vsp vainfo --display drm --device /dev/dri/renderD128`.
   - Run `ffmpeg -hwaccel vaapi` decode accuracy check (SHA256 against software reference) and `mpv --hwdec=vaapi --gpu-context=wayland` zero-copy Panfrost playback.
2. **Additional codecs on VSP IP20**:
   - HEVC Main (`VAPictureParameterBufferHEVC` + `VASliceParameterBufferHEVC` -> Annex-B VPS/SPS/PPS/slice + `libomx_hevcdec_hw_sprd.so` backend, including `used=0` first-slice retry).
   - VP8 (`VAPictureParameterBufferVP8` -> raw VP8 frame + `libomx_vpxdec_hw_sprd.so` backend with `-10` retry).
   - VP9 Profile 0 (`VADecPictureParameterBufferVP9` -> raw VP9 frame + `libomx_vp9dec_hw_sprd.so` backend using `system-uncached` arena + `-10` retry).
3. **DPB & multi-frame robustness**:
   - Validate B-frame reordering, mid-stream resolution changes, and seeking with `mpv` / `ffmpeg` on long 1080p streams.

## Milestone 5 — Frontend hardening after comparing with Cn8001/libva-v4l2-request

Reference: `Cn8001/libva-v4l2-request` (MIT, Intel 2007 + Bootlin 2018 headers).
Only its VA-API frontend was consulted; the V4L2 Request backend does not apply
to `/dev/sprd_vsp`.

### Fixed outright bugs found during the comparison

1. **`vaDeriveImage` -> `vaGetImage` always failed.** `vsp_DeriveImage` claimed a
   buffer slot without any backing store, and `vsp_GetImage` began with
   `if (!buf || !buf->data) return VA_STATUS_ERROR_INVALID_BUFFER;`. Derived
   images now alias the surface DMA-BUF: `vaGetImage` just makes the surface
   CPU-visible, and `vaMapBuffer` keeps handing out the surface mapping.
2. **The driver could never load under real libva.**
   - `#include <va/va_dec_h264.h>` does not exist; the H.264 decode structures
     live in `va.h`. Removed from both `vsp_drv.h` and `h264_bitstream.h`.
   - `VA_DRIVER_INIT_FUNC` is not defined by libva — every driver's build passes
     it in. Without a default the module exported a literal symbol named
     `VA_DRIVER_INIT_FUNC`, which libva never looks up. It now defaults to
     `__vaDriverInit_1_<VA_MINOR_VERSION>`.
   - `VAProfileH264Baseline` is deprecated in current headers and broke
     `-Werror`. The ABI value (5) is referenced numerically via
     `VSP_VA_PROFILE_H264_BASELINE`, and the profile is no longer advertised
     (Constrained Baseline is the equivalent, non-deprecated entry).

### Adopted from the reference frontend

- `vaBufferInfo`, `vaAcquireBufferHandle`, `vaReleaseBufferHandle` implemented
  (they were missing vtable slots).
- `vaCreateBuffer` now rejects buffer types outside the five a VLD decode
  consumes (`VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE`), so a misbehaving client
  cannot drain the fixed 256-slot pool.
- `vaDeriveImage` syncs a still-`VASurfaceRendering` surface before exposing it.
- `vaBeginPicture` clears a stale `VASurfaceRendering` status instead of
  inheriting it.
- `vaLockSurface` / `vaUnlockSurface` implemented for the linear NV12 layout.
- Buffer ownership is now explicit (`owns_data`), so releasing a buffer never
  frees memory it does not own; exported handles are closed on release.

### Deliberately not adopted

- `src/request.c`, `src/v4l2.c`, `src/media.c` (V4L2 Request API backend)
- `src/h264.c` / `src/h265.c` control translation (we emit Annex-B instead)
- `src/tiled_yuv.c` / `.S` (Allwinner tiled layout)
- its unchecked `malloc` in `RequestQuerySurfaceAttributes`

### Verification

- `gcc -std=gnu11 -O2 -fPIC -fvisibility=hidden -Wall -Wextra -Werror -D_GNU_SOURCE -Isrc -I<real libva headers> -shared -Wl,--no-undefined src/vsp_drv.c src/h264_bitstream.c src/vsp_backend.c -lpthread -ldl` -> **PASS** (x86_64)
- same with `aarch64-linux-gnu-gcc` -> **PASS** (`ELF 64-bit LSB shared object, ARM aarch64`)
- exported symbols now include `__vaDriverInit_1_{14,17,18,20,22}`
- `test_h264_bitstream` under `-fsanitize=address,undefined` -> **PASS**

## On-device verification attempt — blocked (2026-12-20)

Target state checked over the ACM console on the running P30 (`#146`, `taint=0`):

| Item | State |
|---|---|
| `/dev/sprd_vsp` | present |
| `/dev/dma_heap/system-uncached` | present |
| `/dev/dri/renderD128` | present (Panfrost) |
| `libva2` / `libva-drm2` / `libva-wayland2` | **2.22.0-3 installed** |
| `mpv` | **0.40.0 installed** |
| `vainfo` (`libva-utils`) | **not installed** |
| Vendor decode libs in `/usr/lib/p30/vsp/` | **absent — directory does not exist** |

Two blockers, neither of them in the driver:

1. **`libva-utils` is unavailable.** `apt-get -s install libva-utils` returns
   "无法定位软件包"; `apt-get update` over the 115200-baud ACM console exceeds
   the 120 s command timeout, so the package lists are stale. Fix: run
   `apt-get update` from an SSH session (or a systemd unit) rather than the
   console.
2. **The vendor codec libraries are not deployed.** The earlier VSP smoke
   tests ran the `.so` files from `/run/vp9-test/`, which is a tmpfs and is
   gone after reboot. Until `libp30.so` + `libomx_avcdec_hw_sprd.so` are
   installed to `/usr/lib/p30/vsp/`, `vsp_probe_caps()` finds no codec and the
   driver correctly advertises zero profiles — `vainfo` would print an empty
   profile list even if it were installed.

So no on-device result is claimed. The driver has only been verified to
compile and link against real libva 1.22 headers on both x86_64 and aarch64,
plus the H.264 bitstream unit tests.

## Milestone 6 — On-device VA-API verification PASSED (2026-12-21, kernel #147)

Environment: Teclast P30, Debian 13, `libva 2.22.0`, `mpv 0.40.0`,
`vainfo 2.22.0` (fetched from the Debian pool as a `.deb`; `libva-utils` is not
in the tablet's stale apt lists), Panfrost `renderD128`, `/dev/sprd_vsp`.

### Load and capabilities

```
libva info: Found init function __vaDriverInit_1_22
libva info: va_openDriver() returns 0
vainfo: Driver version: UNISOC UMS9230 VSP IP20 VA-API driver (libva-sprd-vsp 0.1.0)
      VAProfileH264ConstrainedBaseline:  VAEntrypointVLD
      VAProfileH264Main               :  VAEntrypointVLD
      VAProfileH264High               :  VAEntrypointVLD
```

### Pixel-exactness (1080p H.264, 30 frames)

```
ffmpeg -hwaccel vaapi -vaapi_device /dev/dri/renderD128 -i fhd.h264 -f rawvideo -pix_fmt nv12 out_vaapi.nv12
ffmpeg                                -i fhd.h264 -f rawvideo -pix_fmt nv12 out_sw.nv12
cmp out_vaapi.nv12 out_sw.nv12  ->  PIXEL_IDENTICAL   (93,312,000 bytes)
```

### Zero-copy presentation in mpv (both 720p and 1080p)

```
runuser -u p30 -- env XDG_RUNTIME_DIR=/run/user/1000 WAYLAND_DISPLAY=wayland-0 \
  LIBVA_DRIVER_NAME=sprd mpv --vo=gpu-next --gpu-context=wayland --hwdec=vaapi <file>
  -> "Using hardware decoding (vaapi)."
  -> "VO: [gpu-next] 1280x720 vaapi[nv12]"    (720p)
  -> "VO: [gpu-next] 1920x1080 vaapi[nv12]"   (1080p)
```

No `hw-download` / `autoconvert` fallback: the decoded DMA-BUF goes straight to
the GPU.

### Bugs found and fixed during on-device bring-up

1. **Wrong vendor AVC library deployed.** The `converted/` build lacks the
   0xc000 VSP mapping patch (`mov w1,#0x14000` at 0x15280/0x169d0), so the
   vendor library mmaps past the end of the UMS9230 VSP aperture and faults.
   The correct build is the one pinned by `avc_smoke.py`:
   SHA256 `ff64a08ad1f7cf825cc51c98cd8ecfb1a0425708a118f490ca27afecc9935007`.
2. **Teardown SIGSEGV.** `vsp_hw_destroy()` called `H264Dec_ReleaseRefBuffers`
   before `H264DecRelease`; that faults inside the vendor library
   (`+0x114`). The verified `avc_smoke.py` path never calls it — removed.
3. **Unbalanced unbind.** Slots were released before `H264DecRelease`, but the
   release path still issues one final unbind callback. Reordered so slots are
   freed after the vendor release returns. Result is now
   `H264DecRelease=0 binds=30 unbinds=30 cb_err=0`.
4. **16x16 probe surfaces rejected.** mpv creates a 16x16 HW-uploader surface
   before the real size is known; the 64x64 floor rejected it with
   `VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED`. Floor lowered to 16x16.
5. **Device permissions.** `/dev/sprd_vsp` and `/dev/dma_heap/*` were
   `root:root 0600`, so a desktop user could not allocate surfaces. Added
   `device/root/usr/lib/udev/rules.d/90-p30-video.rules` (shipped in
   `p30-device-support 0.147`) granting `root:video 0660`.

### Diagnostic aids added

- `P30_VSP_DEBUG=<n>` — driver verbosity (existing).
- `P30_VSP_CRASH_TRACE=1` — installs SIGSEGV/SIGBUS/SIGABRT handlers that print
  a backtrace before exiting. Off by default. This is what localized bug 2.

### Not yet verified

- HEVC / VP8 / VP9 through VA-API (vendor libs for those are not converted and
  deployed yet; the driver currently advertises only H.264).
- Chrome / Firefox VA-API playback (browser sandbox policies still to test).

## Milestone 7 — Codec-generic backend, HEVC Main path, 64-aligned layout, MV ring (2026-12-21)

Host-side work only; no device access was needed or used.

### Backend is now codec-generic

`src/vsp_backend.h` / `src/vsp_backend.c` no longer name H.264. A
`struct vsp_codec_ops` table per codec carries the vendor library name, backing
store size, NAL splitting policy and the five `dlsym` names; the session keeps
the resolved pointers plus one `set_pic` variant per calling convention.

| Codec | Vendor library | `SetCurRecPic` | Capacity field | Slice-type byte |
|---|---|---|---|---|
| H.264 | `libomx_avcdec_hw_sprd.so` | `H264Dec_SetCurRecPic` (6 args) | `inp+0xc4` | — |
| HEVC | `libomx_hevcdec_hw_sprd.so` | `H265Dec_SetCurRecPic` (7 args) | `inp+0xbc` | `inp+0xa0` = 3 for NAL 19/20 |

`inp+0xa1` must stay 0 (otherwise the vendor skips slice parsing), and the
`used == 0` / `rc == -10` single retry is shared by both codecs.

### HEVC Main: stateless -> Annex-B

`src/hevc_bitstream.{h,c}` (self-contained, unit-testable without libva) build
VPS (NAL 32), SPS (NAL 33) and PPS (NAL 34) from
`VAPictureParameterBufferHEVC` with a 2-byte HEVC NAL header, 4-byte start
codes and emulation-prevention bytes. `vsp_decode_hevc_locked()` in
`src/vsp_drv.c` collects `VASliceParameterBufferHEVC` + slice data with the
same pairing rules as H.264, peeks `slice_pic_parameter_set_id`, decides IDR
from `IdrPicFlag` or the first slice's NAL type, and appends each slice with a
start code.

**Known, deliberate limitation.** VA-API exposes no short-term RPS *contents*
(only `num_short_term_ref_pic_sets` and `st_rps_bits`), and FFmpeg never
rewrites slice data, so a stream that carries its RPS in the SPS cannot be
reconstructed. Such a picture is rejected up front with
`VA_STATUS_ERROR_UNSUPPORTED_PROFILE` and a log line, instead of feeding the
vendor a stream whose slice headers it would misparse. The P5Y6 x265 fixtures
(`num_short_term_ref_pic_sets == 0`, RPS inline per slice) are exactly the
supported shape.

### Parameter sets verified against the real fixtures

Decoding the fixture parameter sets by hand exposed one field VA-API cannot
report: `deblocking_filter_control_present_flag`. x265 leaves it 0, so its
slice headers carry no `slice_deblocking_filter_*` syntax; emitting the flag
unconditionally (the previous code did) would shift every slice header by
three bits. It is now written only when the picture parameters report a
deblocking configuration that a PPS can only express with the flag set
(override enabled, filter disabled, or non-zero beta/tc offsets).

With that fix, the synthesised VPS and PPS are **byte-identical** to the ones
x265 wrote for `out/tmp/vsp-check/hevc-{run,hd,fhd}`; the SPS matches up to the
point where x265 writes a VUI (not exposed by VA-API, not needed to decode).
`tests/test_hevc_bitstream.c` pins all three as fixtures.

### Output geometry

H.264 is 16-aligned, HEVC 64-aligned (720p HEVC needs 768 coded lines). Every
surface DMA-BUF is therefore sized for the 64-aligned superset, while the
exported `stride` / `uv_offset` (`vsp_set_surface_layout()`) follow the codec
that actually decoded into it. 720p HEVC would corrupt a 16-aligned buffer.

### MV scratch is now a ring, not a bump allocator

On-device logs show the vendor requests one motion-vector block per decoded
picture and never frees it: `motion vector request=653824` at 1080p H.264 and
`HEVC mv=164224` at 1080p HEVC, once per frame. The old fixed arena therefore
died after ~48 frames at 1080p; the 30-frame smoke test never reached it.
`cb_alloc_mv()` now hands out blocks back to back and wraps to offset 0 when
the next one would not fit, so a 32 MiB arena reuses a block ~50 pictures
later — far beyond the 16-entry DPB, so temporal-direct co-located vectors are
never clobbered while still needed. A request larger than the primary arena
gets an additional segment sized for 16 pictures.

### Verified (Arch VM, `plink -load "Arch Linux"`)

- `gcc` and `aarch64-linux-gnu-gcc`, `-D_GNU_SOURCE -fvisibility=hidden
  -Wall -Wextra -Werror -O2 -fPIC -shared -Wl,--no-undefined` over
  `vsp_drv.c h264_bitstream.c hevc_bitstream.c vsp_backend.c -lpthread -ldl`
  -> **PASS** on both targets.
- `aarch64-linux-gnu-nm -D --defined-only` exports only
  `__vaDriverInit_1_{14,17,18,20,22}`.
- `test_h264_bitstream` and `test_hevc_bitstream` under
  `-fsanitize=address,undefined` -> **PASS**
  (`ALL H264 BITSTREAM TESTS PASSED`, `ALL HEVC BITSTREAM TESTS PASSED`).

### Next (needs the tablet, so deferred)

1. Deploy `libomx_hevcdec_hw_sprd.so` (SHA256 `eee8a22311a9f692…`) to
   `/usr/lib/p30/vsp/`, rebuild natively, `P30_VSP_ENABLE_WIP=1 vainfo` must
   list `VAProfileHEVCMain`.
2. `ffmpeg -hwaccel vaapi` pixel-identity against the `hevc-hd` / `hevc-fhd`
   fixtures (the smoke-test references in `hevc.json`), then mpv zero-copy.
3. VP8 / VP9 backends (whole-frame submission, not NAL splitting;
   `VP8DecReleaseRefBuffers` *is* used by the VP8 smoke test).

## Milestone 8 — Full 4-Codec On-Device Bring-Up PASSED: H.264, HEVC, VP8 & VP9 (2026-12-21)

All four hardware codecs on UNISOC UMS9230 VSP IP20 are now implemented,
deployed to `/usr/lib/p30/vsp/` and `/usr/lib/aarch64-linux-gnu/dri/`, enabled
by default (no `P30_VSP_ENABLE_WIP` needed), and verified pixel-identical and
zero-copy on the Teclast P30 tablet.

### Changes landed

1. **VP8 & VP9 whole-frame backend (`src/vsp_backend.c`)**:
   - Wired `VSP_HW_CODEC_VP8` (`libomx_vpxdec_hw_sprd.so`, 1 MiB backing,
     5-arg `VP8DecInit`, 5-arg `VP8DecSetCurRecPic`, `VP8DecMemInit` at create,
     `VP8DecReleaseRefBuffers` before `VP8DecRelease`, 16-aligned NV12).
   - Wired `VSP_HW_CODEC_VP9` (`libomx_vp9dec_hw_sprd.so`, 4 MiB backing,
     4-arg `VP9DecInit`, 6-arg `VP9DecSetCurRecPic` [no underscore],
     16/32 MiB `system-uncached` `VP9DecMemInit` at create, `inp+0xa8=3`,
     `inp+0xac=capacity`, 64-aligned NV12).
   - Shared `-10` resolution-change single-retry path in `decode_whole_frame()`.
2. **VP8 & VP9 VA-API frontend (`src/vsp_drv.c`)**:
   - Added `VAProbabilityBufferType` to the `vsp_CreateBuffer()` whitelist
     (required by FFmpeg `vaapi_vp8`).
   - Implemented `vsp_decode_vpx_locked()`:
     - For VP9, forwards the full compressed frame from `VASliceDataBufferType`
       directly to `VP9DecDecode`.
     - For VP8, reconstructs the 3-byte uncompressed frame tag (+ 7-byte
       keyframe header `9d 01 2a w h`) stripped by FFmpeg `libavcodec/vaapi_vp8.c`,
       deriving exact `first_part_size` from `VASliceParameterBufferVP8`
       partition sizes (handles both single- and multi-token-partition frames).
   - Enabled HEVC Main, VP8, and VP9 by default whenever their vendor `.so` +
     `libp30.so` are present in `P30_VSP_LIB_DIR`.
3. **Deferred surface unmap (`src/vsp_backend.c`)**:
   - When FFmpeg destroys surfaces before `vaDestroyContext` while the vendor
     decoder still holds a reference (`ref_count > 0`), `vsp_hw_unmap_surface()`
     now marks the slot `deferred_free` and keeps its dup fd / VSP IOVA alive
     until `cb_unbind_frame` drops `ref_count` to 0 or `vsp_hw_destroy()`
     tears down the session. Eliminates unbalanced-unbind errors (`cb_err=0`).

### Deployed vendor libraries (`/usr/lib/p30/vsp/`, all 0xc000-adapted)

| File | SHA256 |
|---|---|
| `libp30.so` | `420a603c6c3edb3d847dc332597629b5ffc2604b40a86f765690bbe728343c55` |
| `libomx_avcdec_hw_sprd.so` | `ff64a08ad1f7cf825cc51c98cd8ecfb1a0425708a118f490ca27afecc9935007` |
| `libomx_hevcdec_hw_sprd.so` | `eee8a22311a9f6921c7848ee4d3d7fc6b9bd27d1284effdf66c714dbaedeed2b` |
| `libomx_vpxdec_hw_sprd.so` | `c4c90af7e715d3010287eb5adf9c8c490d3fcde61a5c757c15d9317c8d8bb424` |
| `libomx_vp9dec_hw_sprd.so` | `db0b5c402f6d614934fb5b05e8d3b94eb78e4795df3940a41ff00f5c3ff6fe7e` |

### On-device verification results (default env, no WIP flags)

- **`LIBVA_DRIVER_NAME=sprd_vsp vainfo --display drm --device /dev/dri/renderD128`**:
  lists all 6 profiles (`H264ConstrainedBaseline`, `H264Main`, `H264High`,
  `HEVCMain`, `VP8Version0_3`, `VP9Profile0`).
- **Byte-for-byte `ffmpeg -hwaccel vaapi` vs software decode (`cmp` = 0 diff)**:
  - H.264 1080p (30 frames) -> **PIXEL_IDENTICAL**
  - HEVC Main 720p (11,059,200 B), 1080p (24,883,200 B), and default `libx265`
    with B-frames + `b-pyramid` -> **PIXEL_IDENTICAL** (`cb_err=0`)
  - VP8 320x256, 720p (41,472,000 B), 1080p (93,312,000 B), and 720p 4-token-partition
    (`-slices 4`) -> **PIXEL_IDENTICAL** (`binds=8 unbinds=8 cb_err=0`)
  - VP9 320x256, 720p (41,472,000 B), 1080p (93,312,000 B), and YouTube-style
    720p with `auto-alt-ref=1` + `lag-in-frames=16` -> **PIXEL_IDENTICAL** (`binds=9 unbinds=9 cb_err=0`)
- **Zero-copy `mpv --vo=gpu-next --gpu-context=wayland --hwdec=vaapi`**:
  - H.264 1080p, HEVC 1080p, VP8 1080p, and VP9 1080p all report
    `Using hardware decoding (vaapi).` + `VO: [gpu-next] 1920x1080 vaapi[nv12]`
    directly on Panfrost with zero fallback, `taint=0`, `ext4 errors_count=0`.

### Also recorded: AV1 GPU Compute feasibility (`vaapi/av1-gpu-exp/`)

Phase 0 GLES 3.1 Compute experiment on Mali-G57 MC1 (`Panfrost` Mesa 25.0.7)
verified bit-exact AV1 CDEF (71 ms) and 7x7 Wiener LR (8.51 ms SSBO / 9.53 ms
DMA-BUF zero-copy) at 1080p, with 100% concurrent CPU throughput at 850 MHz.
However, `libdav1d` on the P30's 8-core `neon_dotprod` CPU already decodes full
1080p AV1 in 11.3 ms/frame (89 fps), and offloading AV1 Film Grain to Mali-G57
(`--vd-lavc-film-grain=gpu`) saves 27.5% CPU (82 -> 94 fps on 1080p60 18 Mbps).
So AV1 should stay on `libdav1d` + GPU film-grain/presentation, while VSP IP20
VA-API accelerates H.264, HEVC, VP8, and VP9.

## Milestone 9 — `qualcomm-iris-vaapi`-Style 8-Gate Hardware Suite & HEVC CTB Layout Fix (2026-12-21)

Added `vaapi/tests/p30_vaapi_suite.sh`, modeled after `qualcomm-iris-vaapi`'s
target verification gates (`iris-matrix`, `iris-structure-matrix`,
`iris-dynamic-resolution`, `iris-throughput`, `iris-two-player-gate`, lifecycle
soak, and zero-copy presentation).

### Initial full-suite run on P30 (`PASS=32 FAIL=1 SKIP=0`, `taint: 0 -> 0`)

- **Gate 0 (`vainfo`)**: 6/6 PASS (all 6 profiles advertised by default).
- **Gate 1 (4-codec odd-height `320x180`, 48f)**: 4/4 PASS (`framemd5` exact on
  H.264, HEVC, VP8, VP9).
- **Gate 2 (GOP & B-frame structure matrix, `640x360`, 48f)**: 7/7 PASS:
  H.264 `all-i`, `ip-g12`, `b2-g48` (High), `b4-g48` (`b-pyramid`),
  HEVC `b3-g48` (`b-pyramid`), VP9 `altref` (hidden frames), VP8 `slices=4 + altref`.
- **Gate 3 (Dynamic resolution `640x360 <-> 1280x720`)**:
  - H.264 10 transitions (99/99 frames): **PASS** (`framemd5` exact).
  - HEVC 4 transitions (45/45 frames): **FAIL** on the 1280x720 segments only
    (640x360 segments before and after matched exact).
- **Gate 4 (Long-stream 1080p MV ring wrap-around soak)**: 4/4 PASS —
  H.264 150f (`bf=2`, wraps 32 MiB MV ring >3x), HEVC 120f (`bf=2`),
  VP9 120f, VP8 120f all `framemd5` exact.
- **Gate 5 (1080p zero-copy throughput vs SW CPU)**:
  - H.264: **79.4 fps** (`utime 0.271s` vs SW `2.839s`, **-90.5% CPU**)
  - HEVC: **151.3 fps** (`utime 0.145s` vs SW `3.843s`, **-96.2% CPU**)
  - VP8: **79.8 fps** (`utime 0.079s` vs SW `1.255s`, **-93.7% CPU**)
  - VP9: **106.1 fps** (`utime 0.135s` vs SW `3.054s`, **-95.6% CPU**)
- **Gate 6 (Two-player concurrent 1080p)**: **PASS** — simultaneous H.264 150f +
  VP9 120f parallel `framemd5` exact.
- **Gate 7 (20-cycle session lifecycle)**: **PASS** (5x all 4 codecs, zero errors).
- **Gate 8 (`mpv --vo=gpu-next --hwdec=vaapi` 1080p zero-copy)**: 4/4 PASS.

### Real bug uncovered & fixed

Diagnosing the lone Gate 3 HEVC failure on 1280x720 (`x265 -preset ultrafast`)
proved the Y plane was byte-exact and the mismatch started at byte 921,601
(byte 0 of the UV plane), whereas `x265 -preset medium` 1280x720 was full-exact.
Root cause: VSP IP20 aligns HEVC output coded height/UV offset to the stream's
**CTB size** (`1 << (log2_min_luma_coding_block_size_minus3 + 3 + log2_diff_max_min_luma_coding_block_size)`),
so `CTB=32` (`ultrafast`) writes 720p UV at 736 lines while `CTB=64` (`medium`)
writes at 768 lines. Fixed both `vsp_decode_hevc_locked()` (compute `hevc_align`
16/32/64 from SPS CTB fields) and `vsp_set_surface_layout()` (allow `align == 32U`,
which was previously rejected by `align != 16U && align != 64U`) in `src/vsp_drv.c`.

### Post-fix full-suite verification on P30 (`PASS=35 FAIL=0 SKIP=0`, `taint: 0 -> 0`)

- Installed `/usr/lib/aarch64-linux-gnu/dri/sprd_vsp_drv_video.so`
  (SHA256 `39e4e469cf260f1630eb573682fe9a8e79f0b025ab03d6dedebecbf0de0d5193`).
- Re-ran the full 8-gate `vaapi/tests/p30_vaapi_suite.sh`:
  - `structure hevc 720p CTB=32 (736 coded lines)`: **PASS** (12/12 `framemd5` exact)
  - `structure hevc 720p CTB=64 (768 coded lines)`: **PASS** (12/12 `framemd5` exact)
  - `dynamic-res hevc 640x360<->1280x720 (4 switches)`: **PASS** (45/45 `framemd5` exact)
  - `dynamic-res h264 640x360<->1280x720 (10 switches)`: **PASS** (99/99 `framemd5` exact)
  - 1080p throughput: H.264 **79.0 fps** (-90.7% CPU), HEVC **154.2 fps** (-95.9% CPU),
    VP8 **80.6 fps** (-95.4% CPU), VP9 **103.4 fps** (-96.3% CPU).
  - Overall: **`SUMMARY: PASS=35 FAIL=0 SKIP=0 | taint: 0 -> 0`**.

## Milestone 10 — Chrome & Firefox Browser VA-API Acceptance PASSED (2026-12-21)

Added `vaapi/tests/p30_browser_vaapi_test.py` (stdlib-only CDP WebSocket + local
HTTP telemetry + canvas pixel verification + `/proc/interrupts` `sprd-vsp` IRQ
counter check) and created the `panfrost_drv_video.so -> sprd_vsp_drv_video.so`
symlink in `/usr/lib/aarch64-linux-gnu/dri/` so `libva` auto-discovers the VSP
driver on `/dev/dri/renderD128` with **zero `LIBVA_DRIVER_NAME` env var**.

### Google Chrome (`google-chrome-stable 159.0.8154.112-1`, Wayland)

Works **out of the box with zero extra Chrome flags and zero `LIBVA_DRIVER_NAME`**:
- `h264_720`: `VaapiVideoDecoder` (`platform=true`, `frames=107`, `px_ok=True`, `vsp_irq=+120`)
- `vp9_720`: `VaapiVideoDecoder` (`platform=true`, `frames=109`, `drop=0`, `px_ok=True`, `vsp_irq=+492`)
- `hevc_720`: `VaapiVideoDecoder` (`platform=true`, `frames=109`, `drop=0`, `px_ok=True`, `vsp_irq=+120`)
- `h264_1080`: `VaapiVideoDecoder` (`platform=true`, `frames=108`, `drop=0`, `px_ok=True`, `vsp_irq=+120`)
- `vp9_1080`: `VaapiVideoDecoder` (`platform=true`, `frames=108`, `drop=0`, `px_ok=True`, `vsp_irq=+492`)
- `vp8_720`: `VpxVideoDecoder` (`platform=false`, expected — desktop Linux Chrome does not enable VA-API VP8).
- Note: Chrome's GPU process logs `InitializeSandbox() called with multiple threads in process gpu-process` (`Seccomp=0`), which is normal on Panfrost/Mesa ARM64 (shader compiler threads spawn before GPU sandbox init), so `/dev/dma_heap/system-uncached` and `/dev/sprd_vsp` are accessible without `--disable-gpu-sandbox`.

### Mozilla Firefox ESR (`firefox-esr 153.9.0esr-1~deb13u1`, Wayland)

- **Default RDD sandbox ON**: Firefox loads `panfrost_drv_video.so` and probes
  `/usr/lib/p30/vsp/` cleanly, then its RDD file broker denies `/dev/dma_heap/*`
  (`DMA-BUF alloc failed: Permission denied`), falling back cleanly to software.
- **With `MOZ_DISABLE_RDD_SANDBOX=1` + VA-API prefs** (standard Linux requirement
  for custom device nodes, same as `nvidia-vaapi-driver`; still zero `LIBVA_DRIVER_NAME`):
  **all four hardware codecs + 1080p PASS**:
  - `h264_720`: `frames=91`, `px_ok=True`, `vsp_irq=+106`
  - `vp9_720`: `frames=81`, `px_ok=True`, `vsp_irq=+376`
  - `hevc_720`: `frames=78`, `px_ok=True`, `vsp_irq=+92`
  - `vp8_720`: `frames=80`, `px_ok=True`, `vsp_irq=+90`
  - `h264_1080`: `frames=78`, `px_ok=True`, `vsp_irq=+95`
  - `vp9_1080`: `frames=78`, `px_ok=True`, `vsp_irq=+403`
- Final device state: `taint=0`, `ext4 errors_count=0`.

## Milestone 11 — Packaging & Desktop Configuration (2026-12-21)

### Packages

`scripts/pack_vaapi.py` (new) builds `tar.gz` + `install.sh`, Debian `.deb`,
Arch `PKGBUILD` and Fedora `.spec` for two independent packages:

| Package | Contents | License |
|---|---|---|
| `libva-sprd-vsp 0.1.0` | `sprd_vsp_drv_video.so` + `sprd_drv_video.so` / `panfrost_drv_video.so` symlinks | MIT |
| `p30-vsp-vendor 0.1.0` | `libp30.so` + H.264/HEVC/VP8/VP9 vendor decoders in `/usr/lib/p30/vsp` | Proprietary, local |

Vendor blobs are hash-pinned to the values the `src/vsp/*_smoke.py` probes
require, so a stale conversion cannot be packaged. Both `.deb`s were installed
on the tablet with `dpkg -i`; `dpkg -L` lists exactly the expected nine paths and
`dpkg -V` reports no differences. `vainfo` still enumerates all six profiles
afterwards, confirming the packages reproduce the hand-deployed state.

### Desktop configuration (`p30-device-support 0.158`)

| File | Purpose |
|---|---|
| `usr/lib/udev/rules.d/90-p30-video.rules` | (existing) `root:video 0660` for `/dev/sprd_vsp` and `/dev/dma_heap/*` |
| `/etc/mpv/mpv.conf` | `hwdec=auto-safe`, `vo=gpu-next`, **`gpu-api=opengl`**, `profile=fast`, `vd-lavc-threads=8`, `vd-lavc-film-grain=gpu` |
| `/usr/local/bin/firefox-esr` | wrapper exporting `MOZ_DISABLE_RDD_SANDBOX=1` (RDD broker denies `/dev/dma_heap/*`) |
| `/usr/local/share/applications/firefox-esr.desktop` | desktop entry pointing at the wrapper |
| `/etc/environment.d/90-p30-video.conf` | same variable for systemd user sessions |
| `/etc/firefox-esr/policies/policies.json` | VA-API prefs + `security.sandbox.rdd.level=0` |

`gpu-api=opengl` is not cosmetic: this image ships Mesa's `llvmpipe` Vulkan ICD,
`mpv --vo=gpu-next` selects Vulkan by default, and that routes scaling and colour
conversion through the CPU. Measured on device, a 1080p30 AV1 clip dropped 72 of
120 frames with the default and 2 of 120 with `gpu-api=opengl`.

Firefox's RDD file broker whitelists only `/dev/dri`; the driver's
`/dev/dma_heap/system-uncached` allocation fails with `EACCES` and Firefox falls
back to software silently. `security.sandbox.rdd.level=0` in `policies.json` did
**not** take effect on this ESR build, so the shipped wrapper sets
`MOZ_DISABLE_RDD_SANDBOX=1` instead.

### Verification after packaging

- Firefox launched through the installed wrapper with no caller-set environment
  variables: H.264, VP9, HEVC and VP8 at 720p plus H.264 and VP9 at 1080p all
  report `HW_PASS` with `sprd-vsp` IRQ deltas of +89 to +384 and non-black
  canvas readback.
- mpv with the shipped `/etc/mpv/mpv.conf`: H.264 1080p reports
  `Using hardware decoding (vaapi)` with `VO: [gpu-next] 1920x1080 vaapi[nv12]`
  on `Mali-G57 (Panfrost)`; 1080p30 AV1 drops 2 of 120 frames.
- Chrome still decodes without flags after the package installs.

## Arch Linux ARM browser verification (2026-12-26)

On the P30 with the same VSP backend, Chromium 159.0.8154.112 used software decoders even with the VA-API feature flags. Google Chrome ARM64 159.0.8154.112 in a separate profile selected VaapiVideoDecoder. Default 1080p runs produced valid video pixels and +116 VSP interrupts for H.264 and +496 for VP9. HEVC Main passed at 720p. VP8 used VpxVideoDecoder.

Run `python tests/p30_browser_vaapi_test.py --only chrome --chrome /usr/bin/google-chrome-stable` inside the Wayland session. The added WebCodecs probe stops playback before checking prefer-hardware. H.264, VP8 and VP9 encoding reported unsupported, including a separate AcceleratedVideoEncoder trial. The driver exposes VAEntrypointVLD only. Browser switches cannot supply the missing VA encoding backend.
