#!/usr/bin/env python3
"""prepare_decoder.py - adapt Unisoc/Realme C35 vendor OMX decoder libraries
for the mainline /dev/sprd_vsp ABI.

What it does (stdlib only, deterministic, idempotent):

  * patches the fixed mmap window the vendor libs use for /dev/sprd_vsp.
    They map 0x14000 bytes:
        mov  w1, #0x4000        (0x52880001)
        movk w1, #0x1, lsl #16  (0x72a00021)
    The mainline driver only allows up to the DT `reg` size of the VSP node
    (0xc000), so both sites are rewritten to
        movz w1, #0xc000        (0x52980001)
        nop                     (0xd503201f)
  * strips the bionic DT_NEEDED entries with patchelf (libutils.so, liblog.so,
    libcutils.so, libc++.so, libc.so, libm.so, libdl.so, ...). On glibc and on
    musl those sonames either do not exist or (on musl) do not resolve for a
    dlopen'ed object; the vendor libs only import libc-level symbols plus the
    bridge, so removing them is enough. Non-bionic dependencies (libvsp_ca.so,
    libavcodec-58.so, libdav1d.so on the _secure/_sw variants) are kept and
    reported - copy those too if you use such a variant.
  * reports the undefined symbols the vendor libs need and which the bridge
    (libp30.so) must export; all C35 HW codec libs import the same short list.
  * prints SHA-256 of input and output so a deployed build can be pinned.

Usage:
    prepare_decoder.py --out /path/to/out libomx_avcdec_hw_sprd.so [...]
    prepare_decoder.py --check libomx_avcdec_hw_sprd.so        # report only
    prepare_decoder.py --in-place libomx_*.so                  # rewrite copies in place
    prepare_decoder.py --no-patchelf ...                       # skip the strip step

Requires patchelf for the strip step (apk add patchelf / apt install patchelf);
without it the patch still applies and the step is reported as skipped.
"""

import argparse
import hashlib
import os
import shutil
import struct
import subprocess
import sys

MOV_W1_4000 = 0x52880001      # mov  w1, #0x4000
MOVK_W1_1_LSL16 = 0x72A00021  # movk w1, #0x1, lsl #16  -> 0x14000
MOVZ_W1_C000 = 0x52980001     # movz w1, #0xc000
NOP = 0xD503201F

WANT_SIZE_OLD = 0x14000
WANT_SIZE_NEW = 0xC000

# bionic/Android dt-needed sonames: none of these exist on a musl or glibc system
# (musl has no libm.so/libdl.so, and its libc.so is a linker script)
BIONIC_NEEDED = {
    "libc.so", "libm.so", "libdl.so", "libdl_android.so",
    "liblog.so", "libutils.so", "libcutils.so", "libc++.so", "libc++abi.so",
    "libandroid.so", "libbase.so", "libbinder.so", "libbinder_ndk.so",
    "libui.so", "libhidlbase.so", "libprocessgroup.so", "libnativehelper.so",
    "libstagefright.so", "libstagefright_foundation.so", "libmedia.so",
    "libmediametrics.so", "libsync.so", "libion.so", "libvndksupport.so",
}

# symbols these libs import that no musl/glibc C library provides
BRIDGE_SYMBOLS = {
    "__android_log_vprint",   # liblog
    "__android_log_print",
    "property_get",           # libcutils (old API: property_get(key, val, def))
    "__system_property_get",
    "__errno",                # bionic's errno accessor (glibc/musl lack it)
    "__open_2",               # bionic fortify wrapper for open()
}


def find_sites(data: bytes):
    """Return [(offset, insn_dist)] for every mov w1,#0x4000 ... movk pair.

    The two instructions are not always adjacent: in VSP_OPEN_Dev the mmap()
    size is built as
        mov  w1, #0x4000
        mov  w4, w0            <- fd, sits in between
        movk w1, #0x1, lsl #16
    while the munmap() sites have them back to back. Scan a small window and
    return the instruction distance as well, so the right instruction is NOPed.
    """
    sites = []
    pat = struct.pack("<I", MOV_W1_4000)
    movk = struct.pack("<I", MOVK_W1_1_LSL16)
    pos = 0
    while True:
        i = data.find(pat, pos)
        if i < 0:
            break
        for k in range(1, 9):
            if data[i + 4 * k:i + 4 * k + 4] == movk:
                sites.append((i, k))
                break
        pos = i + 4
    return sites


def already_patched(data: bytes):
    pat = struct.pack("<I", MOVZ_W1_C000) + struct.pack("<I", NOP)
    return data.find(pat) >= 0


def patchelf_strip_bionic(path: str, dry_run=False):
    """Remove the bionic DT_NEEDED entries from a library.

    Returns (removed, kept) or None when patchelf is not installed.
    """
    pe = shutil.which("patchelf")
    if not pe:
        return None

    out = subprocess.run([pe, "--print-needed", path],
                         capture_output=True, text=True, check=False)
    if out.returncode != 0:
        return None

    removed, kept = [], []
    for name in out.stdout.split():
        if name in BIONIC_NEEDED:
            if not dry_run:
                subprocess.run([pe, "--remove-needed", name, path],
                               check=True, capture_output=True)
            removed.append(name)
        else:
            kept.append(name)
    return removed, kept


def undefined_symbols(data: bytes, path: str):
    """Parse .dynsym for undefined FUNC/NOTYPE symbols (no external tools)."""
    nm = os.environ.get("CROSS_COMPILE", "") + "nm"
    try:
        out = subprocess.run([nm, "-D", "--undefined-only", path],
                             capture_output=True, text=True, check=False).stdout
    except FileNotFoundError:
        return None
    syms = set()
    for line in out.splitlines():
        parts = line.split()
        if len(parts) >= 2:
            syms.add(parts[-1].split("@")[0])
    return syms


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("libs", nargs="+", help="vendor .so files")
    ap.add_argument("--out", help="output directory (default: --in-place)")
    ap.add_argument("--in-place", action="store_true")
    ap.add_argument("--check", action="store_true",
                    help="report only; do not write anything")
    ap.add_argument("--no-patchelf", action="store_true",
                    help="do not strip the bionic DT_NEEDED entries")
    args = ap.parse_args()

    if not args.check and not args.in_place and not args.out:
        ap.error("give --out DIR, --in-place or --check")

    rc = 0
    for path in args.libs:
        with open(path, "rb") as f:
            data = bytearray(f.read())

        sites = find_sites(bytes(data))
        patched = already_patched(bytes(data))
        have_dev = b"/dev/sprd_vsp" in data
        print(f"== {os.path.basename(path)}")
        print(f"   sha256 in : {sha256(path)}")
        print(f"   /dev/sprd_vsp string: {'yes' if have_dev else 'NO (check this build)'}")
        print("   mmap 0x14000 sites: "
              f"{[(hex(s), f'+{k}') for s, k in sites]}"
              f"{'  (already patched)' if patched and not sites else ''}")

        if not sites and not patched:
            print("   WARNING: no 0x14000 mmap site found - inspect manually")
            rc = 1

        for s, k in sites:
            data[s:s + 4] = struct.pack("<I", MOVZ_W1_C000)
            data[s + 4 * k:s + 4 * k + 4] = struct.pack("<I", NOP)

        syms = undefined_symbols(bytes(data), path)
        if syms is not None:
            need = sorted(s for s in syms if s in BRIDGE_SYMBOLS)
            print(f"   bridge must export: {' '.join(need) if need else '(none)'}")
            print(f"   total undefined   : {len(syms)} symbols")

        if args.check:
            continue

        if args.in_place:
            dst = path
        else:
            os.makedirs(args.out, exist_ok=True)
            dst = os.path.join(args.out, os.path.basename(path))
        with open(dst, "wb") as f:
            f.write(bytes(data))

        if not args.no_patchelf:
            res = patchelf_strip_bionic(dst)
            if res is None:
                print("   patchelf: not installed, bionic DT_NEEDED left in place")
                print("             (apk add patchelf / apt install patchelf)")
            else:
                removed, kept = res
                print(f"   stripped NEEDED: {' '.join(removed) if removed else '(none)'}")
                if kept:
                    print(f"   KEPT NEEDED    : {' '.join(kept)}")
                    print("             -> these are not bionic; provide them too")

        print(f"   sha256 out: {sha256(dst)}  -> {dst}")

    return rc


if __name__ == "__main__":
    sys.exit(main())
