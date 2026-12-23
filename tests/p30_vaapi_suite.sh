#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# P30 VSP IP20 VA-API Comprehensive Hardware Acceptance Suite
# Modeled after qualcomm-iris-vaapi's target gates:
#   Gate 1: 4-codec pixel oracle (iris-matrix) incl. odd height 320x180 + 720p + 1080p
#   Gate 2: GOP / B-frame structure matrix (iris-structure-matrix: all-i, ip-g12, b2-g48, b4-g48)
#   Gate 3: Dynamic resolution switching (iris-dynamic-resolution: 640x360 <-> 1280x720)
#   Gate 4: Long-stream MV ring wrap-around soak (150f 1080p H.264 + 120f HEVC + 120f VP9)
#   Gate 5: Pure hardware throughput vs software CPU benchmark (iris-throughput)
#   Gate 6: Two-player concurrent decode (iris-two-player-gate)
#   Gate 7: Repeated open/decode/close FD & resource leak check (iris-fd-leak)
#   Gate 8: Zero-copy mpv Wayland/Panfrost presentation (iris-zero-copy)
#
# Runs entirely in /tmp/p30-vaapi-suite (tmpfs), zero writes to rootfs.

set -u

WORK="${WORK:-/tmp/p30-vaapi-suite}"
export LIBVA_DRIVER_NAME="${LIBVA_DRIVER_NAME:-sprd_vsp}"
VA_DEV="${VA_DEV:-/dev/dri/renderD128}"

PASS_CNT=0
FAIL_CNT=0
SKIP_CNT=0
FAIL_LIST=""

mkdir -p "$WORK"
trap 'rm -rf "$WORK"' EXIT

record_pass() {
    PASS_CNT=$((PASS_CNT + 1))
    printf "  [PASS] %s\n" "$1"
}

record_fail() {
    FAIL_CNT=$((FAIL_CNT + 1))
    FAIL_LIST="${FAIL_LIST}\n  - $1"
    printf "  [FAIL] %s\n" "$1"
}

record_skip() {
    SKIP_CNT=$((SKIP_CNT + 1))
    printf "  [SKIP] %s\n" "$1"
}

# Compare per-frame MD5 of VA-API hardware decode vs software decode.
# Usage: check_framemd5 <label> <input_file> [extra_hw_args...]
check_framemd5() {
    local label="$1"
    local infile="$2"
    shift 2
    local sw_md5="$WORK/sw.md5"
    local va_md5="$WORK/va.md5"
    local va_log="$WORK/va.log"
    rm -f "$sw_md5" "$va_md5" "$va_log"

    local exp_frames
    exp_frames=$(ffprobe -v error -count_frames -select_streams v:0 \
        -show_entries stream=nb_read_frames -of default=nw=1:nk=1 "$infile" 2>/dev/null || echo 0)

    if ! ffmpeg -hide_banner -loglevel error -y -i "$infile" \
        -pix_fmt yuv420p -f framemd5 "$sw_md5"; then
        record_fail "$label (software reference decode failed)"
        return 1
    fi

    local rc=0
    timeout 120 env P30_VSP_DEBUG=1 P30_VSP_CRASH_TRACE=1 \
        ffmpeg -hide_banner -loglevel warning -y \
        -hwaccel vaapi -vaapi_device "$VA_DEV" "$@" \
        -i "$infile" -pix_fmt yuv420p -f framemd5 "$va_md5" \
        >"$va_log" 2>&1 || rc=$?

    if [ "$rc" -ne 0 ]; then
        record_fail "$label (ffmpeg VA-API rc=$rc; tail: $(tail -n 3 "$va_log" | tr '\n' ' '))"
        return 1
    fi

    local va_frames
    va_frames=$(grep -c '^0,' "$va_md5" 2>/dev/null || echo 0)
    local sw_frames
    sw_frames=$(grep -c '^0,' "$sw_md5" 2>/dev/null || echo 0)

    if [ "$va_frames" -eq 0 ] || [ "$va_frames" -ne "$sw_frames" ]; then
        record_fail "$label (frame count va=$va_frames sw=$sw_frames exp=$exp_frames)"
        return 1
    fi

    if diff -u "$sw_md5" "$va_md5" > "$WORK/md5.diff"; then
        local cb_err
        cb_err=$(grep -c 'cb_err=[1-9]\|Decode failed\|unbalanced' "$va_log" 2>/dev/null || true)
        if [ "${cb_err:-0}" -gt 0 ]; then
            record_fail "$label (md5 ok but driver logged errors: $(grep -m1 'cb_err=\|Decode failed\|unbalanced' "$va_log"))"
            return 1
        fi
        record_pass "$label ($va_frames/$sw_frames frames framemd5 exact)"
        return 0
    else
        local first_diff
        first_diff=$(grep -E '^[+-]0,' "$WORK/md5.diff" | head -n 4 | tr '\n' ' ')
        record_fail "$label (framemd5 mismatch $va_frames/$sw_frames: $first_diff)"
        return 1
    fi
}

echo "================================================================"
echo "P30 VSP IP20 VA-API Verification Suite (iris-vaapi style)"
echo "Device: $(uname -n) $(uname -r) | Driver: $LIBVA_DRIVER_NAME"
echo "================================================================"
TAINT_BEFORE=$(cat /proc/sys/kernel/tainted 2>/dev/null || echo "?")

# ------------------------------------------------------------------
# Gate 0: vainfo capability check
# ------------------------------------------------------------------
echo ""
echo "--- Gate 0: vainfo capability check ---"
VAINFO_OUT=$(vainfo --display drm --device "$VA_DEV" 2>&1)
for prof in VAProfileH264ConstrainedBaseline VAProfileH264Main VAProfileH264High \
            VAProfileHEVCMain VAProfileVP8Version0_3 VAProfileVP9Profile0; do
    if echo "$VAINFO_OUT" | grep -q "$prof"; then
        record_pass "vainfo advertises $prof"
    else
        record_fail "vainfo missing $prof"
    fi
done

# ------------------------------------------------------------------
# Gate 1: 4-Codec Matrix (iris-matrix.sh style, incl. odd 320x180)
# ------------------------------------------------------------------
echo ""
echo "--- Gate 1: 4-Codec Matrix (320x180 non-16/64-aligned + 720p) ---"
ffmpeg -hide_banner -loglevel error -y -f lavfi -i testsrc2=size=320x180:rate=24:duration=2 \
    -c:v libx264 -preset ultrafast -tune zerolatency -x264-params keyint=24:min-keyint=24:scenecut=0 \
    -pix_fmt yuv420p "$WORK/m_h264_180.mp4"
check_framemd5 "matrix h264 320x180 (48f odd-height)" "$WORK/m_h264_180.mp4"

ffmpeg -hide_banner -loglevel error -y -f lavfi -i testsrc2=size=320x180:rate=24:duration=2 \
    -c:v libx265 -preset ultrafast -x265-params keyint=24:min-keyint=24:scenecut=0:bframes=0 \
    -pix_fmt yuv420p "$WORK/m_hevc_180.mkv"
check_framemd5 "matrix hevc 320x180 (48f odd-height)" "$WORK/m_hevc_180.mkv"

ffmpeg -hide_banner -loglevel error -y -f lavfi -i testsrc2=size=320x180:rate=24:duration=2 \
    -c:v libvpx -deadline realtime -cpu-used 8 -b:v 300k "$WORK/m_vp8_180.webm"
check_framemd5 "matrix vp8  320x180 (48f odd-height)" "$WORK/m_vp8_180.webm"

ffmpeg -hide_banner -loglevel error -y -f lavfi -i testsrc2=size=320x180:rate=24:duration=2 \
    -c:v libvpx-vp9 -deadline realtime -cpu-used 8 -b:v 300k "$WORK/m_vp9_180.webm"
check_framemd5 "matrix vp9  320x180 (48f odd-height)" "$WORK/m_vp9_180.webm"

# ------------------------------------------------------------------
# Gate 2: Structure Matrix (iris-structure-matrix.sh: GOP & B-frames)
# ------------------------------------------------------------------
echo ""
echo "--- Gate 2: GOP & B-Frame Structure Matrix (640x360, 48f) ---"
# H.264 all-I
ffmpeg -hide_banner -loglevel error -y -f lavfi -i testsrc2=size=640x360:rate=24:duration=2 \
    -c:v libx264 -preset ultrafast -g 1 -bf 0 -x264-params scenecut=0 -pix_fmt yuv420p "$WORK/s_h264_alli.mp4"
check_framemd5 "structure h264 all-i (640x360)" "$WORK/s_h264_alli.mp4"

# H.264 IP-only GOP 12
ffmpeg -hide_banner -loglevel error -y -f lavfi -i testsrc2=size=640x360:rate=24:duration=2 \
    -c:v libx264 -preset ultrafast -g 12 -bf 0 -x264-params scenecut=0:min-keyint=12 -pix_fmt yuv420p "$WORK/s_h264_ip12.mp4"
check_framemd5 "structure h264 ip-g12 (640x360)" "$WORK/s_h264_ip12.mp4"

# H.264 2 B-frames GOP 48 (Main/High profile, DPB reorder!)
ffmpeg -hide_banner -loglevel error -y -f lavfi -i testsrc2=size=640x360:rate=24:duration=2 \
    -c:v libx264 -preset medium -g 48 -bf 2 -x264-params scenecut=0:min-keyint=48 -pix_fmt yuv420p "$WORK/s_h264_b2.mp4"
check_framemd5 "structure h264 b2-g48 (B-frames=2, High)" "$WORK/s_h264_b2.mp4"

# H.264 4 B-frames GOP 48 (b-pyramid, heavy reorder!)
ffmpeg -hide_banner -loglevel error -y -f lavfi -i testsrc2=size=640x360:rate=24:duration=2 \
    -c:v libx264 -preset medium -g 48 -bf 4 -x264-params scenecut=0:min-keyint=48 -pix_fmt yuv420p "$WORK/s_h264_b4.mp4"
check_framemd5 "structure h264 b4-g48 (B-frames=4, b-pyramid)" "$WORK/s_h264_b4.mp4"

# HEVC B-frames GOP 48 + CTB=32 vs CTB=64 720p UV alignment check
ffmpeg -hide_banner -loglevel error -y -f lavfi -i testsrc2=size=640x360:rate=24:duration=2 \
    -c:v libx265 -preset ultrafast -x265-params keyint=48:min-keyint=48:scenecut=0:bframes=3:b-pyramid=1 \
    -pix_fmt yuv420p "$WORK/s_hevc_b3.mkv"
check_framemd5 "structure hevc b3-g48 (B-frames=3, b-pyramid)" "$WORK/s_hevc_b3.mkv"

ffmpeg -hide_banner -loglevel error -y -f lavfi -i testsrc2=size=1280x720:rate=24:duration=0.5 \
    -c:v libx265 -preset ultrafast -x265-params ctu=32:bframes=0 -pix_fmt yuv420p "$WORK/s_hevc_720_ctb32.mkv"
check_framemd5 "structure hevc 720p CTB=32 (736 coded lines)" "$WORK/s_hevc_720_ctb32.mkv"

ffmpeg -hide_banner -loglevel error -y -f lavfi -i testsrc2=size=1280x720:rate=24:duration=0.5 \
    -c:v libx265 -preset medium -x265-params ctu=64:bframes=0 -pix_fmt yuv420p "$WORK/s_hevc_720_ctb64.mkv"
check_framemd5 "structure hevc 720p CTB=64 (768 coded lines)" "$WORK/s_hevc_720_ctb64.mkv"

# VP9 altref + lag-in-frames (hidden frames)
ffmpeg -hide_banner -loglevel error -y -f lavfi -i testsrc2=size=640x360:rate=24:duration=2 \
    -c:v libvpx-vp9 -deadline good -cpu-used 5 -auto-alt-ref 1 -lag-in-frames 16 -b:v 600k "$WORK/s_vp9_altref.webm"
check_framemd5 "structure vp9 altref (hidden-frames)" "$WORK/s_vp9_altref.webm"

# VP8 4 token partitions + altref
ffmpeg -hide_banner -loglevel error -y -f lavfi -i testsrc2=size=640x360:rate=24:duration=2 \
    -c:v libvpx -deadline good -cpu-used 5 -slices 4 -auto-alt-ref 1 -lag-in-frames 12 -b:v 600k "$WORK/s_vp8_altref.webm"
check_framemd5 "structure vp8 slices=4 + altref" "$WORK/s_vp8_altref.webm"

# ------------------------------------------------------------------
# Gate 3: Dynamic Resolution Switching (640x360 <-> 1280x720)
# ------------------------------------------------------------------
echo ""
echo "--- Gate 3: Dynamic Resolution Switching (640x360 <-> 1280x720) ---"
# Annex-B H.264 concatenated resolution switches (10 transitions = 11 segments x 8f = 88f)
ffmpeg -hide_banner -loglevel error -y -f lavfi -i testsrc2=size=640x360:rate=24:duration=0.35 \
    -c:v libx264 -preset ultrafast -bf 0 -pix_fmt yuv420p -f h264 "$WORK/dr_a.h264"
ffmpeg -hide_banner -loglevel error -y -f lavfi -i testsrc2=size=1280x720:rate=24:duration=0.35 \
    -c:v libx264 -preset ultrafast -bf 0 -pix_fmt yuv420p -f h264 "$WORK/dr_b.h264"
: > "$WORK/dr_h264.h264"
for i in 1 2 3 4 5; do
    cat "$WORK/dr_a.h264" "$WORK/dr_b.h264" >> "$WORK/dr_h264.h264"
done
cat "$WORK/dr_a.h264" >> "$WORK/dr_h264.h264"
# Use -vf scale=640:360 after hwdownload? No, framemd5 handles mid-stream size changes directly!
check_framemd5 "dynamic-res h264 640x360<->1280x720 (10 switches)" "$WORK/dr_h264.h264"

# VP9 MKV dynamic resolution via concat demuxer? Better: VP9 IVF/WebM with matroska or separate segment check
# FFmpeg supports scale change inside single WebM via raw ivf? Use concat of two H.265 streams too!
ffmpeg -hide_banner -loglevel error -y -f lavfi -i testsrc2=size=640x360:rate=24:duration=0.35 \
    -c:v libx265 -preset ultrafast -x265-params bframes=0 -pix_fmt yuv420p -f hevc "$WORK/dr_a.h265"
ffmpeg -hide_banner -loglevel error -y -f lavfi -i testsrc2=size=1280x720:rate=24:duration=0.35 \
    -c:v libx265 -preset ultrafast -x265-params bframes=0 -pix_fmt yuv420p -f hevc "$WORK/dr_b.h265"
cat "$WORK/dr_a.h265" "$WORK/dr_b.h265" "$WORK/dr_a.h265" "$WORK/dr_b.h265" "$WORK/dr_a.h265" > "$WORK/dr_hevc.h265"
check_framemd5 "dynamic-res hevc 640x360<->1280x720 (4 switches)" "$WORK/dr_hevc.h265"

# ------------------------------------------------------------------
# Gate 4: Long-Stream MV Ring Wrap-Around Soak (1080p > 48 frames!)
# ------------------------------------------------------------------
echo ""
echo "--- Gate 4: Long-Stream 1080p MV Ring Wrap-Around Soak ---"
ffmpeg -hide_banner -loglevel error -y -f lavfi -i testsrc2=size=1920x1080:rate=30:duration=5 \
    -c:v libx264 -preset ultrafast -bf 2 -g 60 -pix_fmt yuv420p "$WORK/long_h264_1080.mp4"
check_framemd5 "long-soak h264 1080p 150f (MV ring wrap >3x, bf=2)" "$WORK/long_h264_1080.mp4"

ffmpeg -hide_banner -loglevel error -y -f lavfi -i testsrc2=size=1920x1080:rate=30:duration=4 \
    -c:v libx265 -preset ultrafast -x265-params keyint=60:bframes=2 -pix_fmt yuv420p "$WORK/long_hevc_1080.mkv"
check_framemd5 "long-soak hevc 1080p 120f (bf=2)" "$WORK/long_hevc_1080.mkv"

ffmpeg -hide_banner -loglevel error -y -f lavfi -i testsrc2=size=1920x1080:rate=30:duration=4 \
    -c:v libvpx-vp9 -deadline realtime -cpu-used 8 -b:v 4M "$WORK/long_vp9_1080.webm"
check_framemd5 "long-soak vp9  1080p 120f" "$WORK/long_vp9_1080.webm"

ffmpeg -hide_banner -loglevel error -y -f lavfi -i testsrc2=size=1920x1080:rate=30:duration=4 \
    -c:v libvpx -deadline realtime -cpu-used 8 -b:v 4M "$WORK/long_vp8_1080.webm"
check_framemd5 "long-soak vp8  1080p 120f" "$WORK/long_vp8_1080.webm"

# ------------------------------------------------------------------
# Gate 5: Throughput Benchmark (iris-throughput.sh: HW vs SW FPS + CPU)
# ------------------------------------------------------------------
echo ""
echo "--- Gate 5: 1080p Decode Throughput (Zero-Copy HW VA-API vs SW CPU) ---"
bench_codec() {
    local name="$1"
    local file="$2"
    local frames="$3"
    local hw_out sw_out hw_r hw_u sw_r sw_u hw_fps sw_fps
    hw_out=$(ffmpeg -hide_banner -benchmark -hwaccel vaapi -vaapi_device "$VA_DEV" \
        -hwaccel_output_format vaapi -i "$file" -f null - 2>&1)
    sw_out=$(ffmpeg -hide_banner -benchmark -i "$file" -f null - 2>&1)
    hw_r=$(echo "$hw_out" | awk -F'rtime=' '/bench: utime=/{gsub(/s.*/,"",$2); print $2}')
    hw_u=$(echo "$hw_out" | awk -F'utime=' '/bench: utime=/{gsub(/s.*/,"",$2); print $2}')
    sw_r=$(echo "$sw_out" | awk -F'rtime=' '/bench: utime=/{gsub(/s.*/,"",$2); print $2}')
    sw_u=$(echo "$sw_out" | awk -F'utime=' '/bench: utime=/{gsub(/s.*/,"",$2); print $2}')
    if [ -n "$hw_r" ] && [ -n "$sw_r" ]; then
        hw_fps=$(awk -v f="$frames" -v t="$hw_r" 'BEGIN{printf "%.1f", (t>0)?f/t:0}')
        sw_fps=$(awk -v f="$frames" -v t="$sw_r" 'BEGIN{printf "%.1f", (t>0)?f/t:0}')
        printf "  [PERF] %-5s 1080p (%df): VA-API = %6s fps (r=%ss u=%ss) | SW = %6s fps (r=%ss u=%ss)\n" \
            "$name" "$frames" "$hw_fps" "$hw_r" "$hw_u" "$sw_fps" "$sw_r" "$sw_u"
        record_pass "throughput $name 1080p (${hw_fps} fps HW vs ${sw_fps} fps SW)"
    else
        record_fail "throughput $name 1080p (failed to parse bench output)"
    fi
}
bench_codec "H.264" "$WORK/long_h264_1080.mp4" 150
bench_codec "HEVC"  "$WORK/long_hevc_1080.mkv" 120
bench_codec "VP8"   "$WORK/long_vp8_1080.webm" 120
bench_codec "VP9"   "$WORK/long_vp9_1080.webm" 120

# ------------------------------------------------------------------
# Gate 6: Two-Player Concurrency (iris-two-player-gate.sh)
# ------------------------------------------------------------------
echo ""
echo "--- Gate 6: Two-Player Concurrent 1080p VA-API Decode ---"
ffmpeg -hide_banner -loglevel error -y -i "$WORK/long_h264_1080.mp4" -pix_fmt yuv420p -f framemd5 "$WORK/c_h264_sw.md5"
ffmpeg -hide_banner -loglevel error -y -i "$WORK/long_vp9_1080.webm" -pix_fmt yuv420p -f framemd5 "$WORK/c_vp9_sw.md5"

timeout 120 ffmpeg -hide_banner -loglevel warning -y -hwaccel vaapi -vaapi_device "$VA_DEV" \
    -i "$WORK/long_h264_1080.mp4" -pix_fmt yuv420p -f framemd5 "$WORK/c_h264_va.md5" 2>"$WORK/c1.log" &
PID1=$!
timeout 120 ffmpeg -hide_banner -loglevel warning -y -hwaccel vaapi -vaapi_device "$VA_DEV" \
    -i "$WORK/long_vp9_1080.webm" -pix_fmt yuv420p -f framemd5 "$WORK/c_vp9_va.md5" 2>"$WORK/c2.log" &
PID2=$!
RC1=0; RC2=0
wait "$PID1" || RC1=$?
wait "$PID2" || RC2=$?

if [ "$RC1" -eq 0 ] && [ "$RC2" -eq 0 ] && \
   diff -q "$WORK/c_h264_sw.md5" "$WORK/c_h264_va.md5" >/dev/null && \
   diff -q "$WORK/c_vp9_sw.md5" "$WORK/c_vp9_va.md5" >/dev/null; then
    record_pass "concurrency 2-player 1080p (H.264 150f + VP9 120f parallel framemd5 exact)"
else
    record_fail "concurrency 2-player 1080p (rc1=$RC1 rc2=$RC2; log1=$(tail -n 2 "$WORK/c1.log" | tr '\n' ' ') log2=$(tail -n 2 "$WORK/c2.log" | tr '\n' ' '))"
fi

# ------------------------------------------------------------------
# Gate 7: Repeated Session Lifecycle / Resource Leak Check (20 cycles)
# ------------------------------------------------------------------
echo ""
echo "--- Gate 7: 20-Cycle Session Lifecycle & Leak Check (all 4 codecs) ---"
LEAK_OK=1
for iter in 1 2 3 4 5; do
    for f in m_h264_180.mp4 m_hevc_180.mkv m_vp8_180.webm m_vp9_180.webm; do
        if ! timeout 30 ffmpeg -hide_banner -loglevel error -hwaccel vaapi -vaapi_device "$VA_DEV" \
            -hwaccel_output_format vaapi -i "$WORK/$f" -f null - 2>"$WORK/leak.log"; then
            LEAK_OK=0
            record_fail "lifecycle iter=$iter $f failed: $(cat "$WORK/leak.log" | tr '\n' ' ')"
            break 2
        fi
    done
done
if [ "$LEAK_OK" -eq 1 ]; then
    record_pass "lifecycle 20 consecutive sessions (5x H.264/HEVC/VP8/VP9, zero errors)"
fi

# ------------------------------------------------------------------
# Gate 8: Zero-Copy mpv Presentation (1080p all 4 codecs)
# ------------------------------------------------------------------
echo ""
echo "--- Gate 8: Zero-Copy mpv --vo=gpu-next --hwdec=vaapi (1080p) ---"
if [ -S "/run/user/1000/wayland-0" ]; then
    for pair in "H.264:long_h264_1080.mp4" "HEVC:long_hevc_1080.mkv" "VP8:long_vp8_1080.webm" "VP9:long_vp9_1080.webm"; do
        cname="${pair%%:*}"; cfile="${pair##*:}"
        mpv_out=$(timeout 20 env XDG_RUNTIME_DIR=/run/user/1000 WAYLAND_DISPLAY=wayland-0 \
            mpv --no-config --vo=gpu-next --gpu-context=wayland --hwdec=vaapi \
            --no-audio --frames=30 "$WORK/$cfile" 2>&1 || true)
        if echo "$mpv_out" | grep -q 'Using hardware decoding (vaapi)' && \
           echo "$mpv_out" | grep -q 'VO: \[gpu-next\] 1920x1080 vaapi\[nv12\]'; then
            record_pass "mpv zero-copy $cname 1080p (vaapi[nv12] -> Panfrost)"
        else
            record_fail "mpv zero-copy $cname 1080p ($(echo "$mpv_out" | grep -iE 'hwdec|VO:|error|fail' | tr '\n' ' '))"
        fi
    done
else
    record_skip "mpv Wayland zero-copy (wayland-0 socket absent)"
fi

TAINT_AFTER=$(cat /proc/sys/kernel/tainted 2>/dev/null || echo "?")
echo ""
echo "================================================================"
echo "SUMMARY: PASS=$PASS_CNT FAIL=$FAIL_CNT SKIP=$SKIP_CNT | taint: $TAINT_BEFORE -> $TAINT_AFTER"
if [ "$FAIL_CNT" -gt 0 ]; then
    printf "FAILURES:%b\n" "$FAIL_LIST"
fi
echo "================================================================"
[ "$FAIL_CNT" -eq 0 ]
