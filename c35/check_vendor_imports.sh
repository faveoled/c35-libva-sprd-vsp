#!/bin/sh
# check_vendor_imports.sh - list vendor (bionic) library imports that the target
# libc cannot satisfy, i.e. the symbols the libp30.so bridge must export.
#
# usage:
#   check_vendor_imports.sh <libc.so-or-ld-musl> <vendor.so> [vendor.so ...]
#
# examples:
#   # postmarketOS / Vulpini (musl), on the target
#   check_vendor_imports.sh /lib/ld-musl-aarch64.so.1 /usr/lib/p30/vsp/libomx_*.so
#   # glibc host, cross-checking aarch64 blobs (run with the aarch64 toolchain)
#   CROSS_COMPILE=aarch64-linux-gnu- check_vendor_imports.sh /lib/x86_64-linux-gnu/libc.so.6 vendor/lib64/libomx_*.so
#
# Output: every dynamic import of the vendor objects that the given libc does
# not export, sorted by how many objects need it. Undefined *weak* symbols are
# skipped (they do not fail load).
set -eu

NM="${CROSS_COMPILE:-}nm"
if ! command -v "$NM" >/dev/null 2>&1; then
	NM=nm
fi

if [ "$#" -lt 2 ]; then
	echo "usage: $0 <libc.so|ld-musl> <vendor.so> [...]" >&2
	exit 2
fi

libc="$1"
shift
[ -r "$libc" ] || { echo "cannot read libc: $libc" >&2; exit 2; }

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

# Symbols the target libc already provides (version tags stripped).
"$NM" -D --defined-only "$libc" 2>/dev/null |
	awk 'NF>=3 && $2 ~ /^[A-Za-z]$/ {print $3}' |
	sed 's/@.*//' | LC_ALL=C sort -u >"$tmp/libc.syms"

# Collect non-weak undefined symbols across all vendor objects, with a count.
: >"$tmp/imports"
for f in "$@"; do
	[ -r "$f" ] || { echo "skip (unreadable): $f" >&2; continue; }
	"$NM" -D --undefined-only --with-symbol-versions "$f" 2>/dev/null |
		awk 'NF>=2 && $1 !~ /^[wvV]$/ {print $NF}' |
		sed 's/@.*//' >>"$tmp/imports"
done

LC_ALL=C sort "$tmp/imports" | uniq -c | sort -k1,1nr -k2,2 >"$tmp/counts"
LC_ALL=C sort -u "$tmp/imports" >"$tmp/imported.uniq"

LC_ALL=C comm -23 "$tmp/imported.uniq" "$tmp/libc.syms" >"$tmp/missing"

echo "== imported by vendor objects: $(wc -l <"$tmp/imported.uniq") symbols"
echo "== not provided by $libc: $(wc -l <"$tmp/missing")"
echo
echo "--- must be provided by the bridge (libp30.so) ---"
while read -r n sym; do
	[ -n "${sym:-}" ] || continue
	grep -qxF -- "$sym" "$tmp/missing" && printf '%4d  %s\n' "$n" "$sym"
done <"$tmp/counts"
echo
echo "--- hints ---"
echo "C++ (libc++/libstdc++ ABI)  : suggest -lc++ or a static lc++_static in the vendor blobs"
echo "Android (liblog/libutils)   : implement or stub in the bridge"
echo "Everything else             : glibc-only or absent in musl -> implement in the bridge"
echo
echo "--- undefined weak (informational, no action needed) ---"
for f in "$@"; do
	[ -r "$f" ] || continue
	"$NM" -D --undefined-only "$f" 2>/dev/null |
		awk 'NF>=2 && $1 ~ /^[wvV]$/ {print $NF}' | sed 's/@.*//'
done | LC_ALL=C sort -u | sed 's/^/  /'
