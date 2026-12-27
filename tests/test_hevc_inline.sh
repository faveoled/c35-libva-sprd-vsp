#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Requires ffmpeg with libx265. Set P30_TEST_VAAPI=1 to require the VSP path.
set -euo pipefail
filter=$(command -v "${1:-p30-hevc-inline}")
filter=$(realpath "$filter")
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
cd "$tmp"
if printf invalid | "$filter" > /dev/null 2>&1; then exit 1; fi
for b in 0 3; do
  for pass in 1 2; do
    ffmpeg -v error -y -f lavfi -i testsrc2=s=640x360:r=30 -frames:v 60 \
      -c:v libx265 -b:v 800k -preset fast -x265-params \
      "pools=2:frame-threads=1:stats=pass$b:pass=$pass:multi-pass-opt-rps=1:log-level=error:bframes=$b:keyint=30:open-gop=0" \
      -f hevc original.hevc
  done
  "$filter" < original.hevc > converted.hevc
  for f in original converted; do
    ffmpeg -v info -i "$f.hevc" -c copy -bsf:v trace_headers -f null - 2>"$f.log"
  done
  grep -Eq 'num_short_term_ref_pic_sets .* = [1-9]' original.log
  grep -Eq 'num_short_term_ref_pic_sets .* = 0$' converted.log
  if grep -Eq 'num_short_term_ref_pic_sets .* = [1-9]' converted.log; then exit 1; fi
  "$filter" < converted.hevc | cmp converted.hevc -
  ffmpeg -y -v error -xerror -i original.hevc -pix_fmt nv12 -f framemd5 expected 2>decode.log
  if [[ -s decode.log ]]; then cat decode.log >&2; exit 1; fi
  ffmpeg -v error -xerror -i converted.hevc -pix_fmt nv12 -f framemd5 - | cmp expected -
  if [[ ${P30_TEST_VAAPI:-0} == 1 ]]; then
    LIBVA_DRIVER_NAME=sprd_vsp ffmpeg -v error -xerror -hwaccel vaapi \
      -hwaccel_device /dev/dri/renderD128 -hwaccel_output_format vaapi \
      -i converted.hevc -vf hwdownload,format=nv12 -f framemd5 - | cmp expected -
  fi
  echo "PASS bframes=$b"
done
