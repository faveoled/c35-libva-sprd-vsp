#!/usr/bin/env python3
"""fix_android_relocs.py - make Android-packed relocations loadable by musl.

The vendor codec libraries use Android's packed relocation tables:

    DT_ANDROID_RELA      (0x60000011)  APS2-compressed ELF RELA stream
    DT_ANDROID_RELASZ    (0x60000012)
    DT_ANDROID_RELR      (0x6fffe000)  standard-format RELR stream, old tag
    DT_ANDROID_RELRSZ    (0x6fffe001)
    DT_ANDROID_RELRENT   (0x6fffe003)

glibc's and musl's dynamic linkers only understand DT_RELA / DT_RELR, so on
musl none of those relocations are applied: GOT slots and .data.rel.ro
pointers stay zero and the vendor decoder segfaults in memcpy() from a NULL
table (H264Dec_init_img_buffer, vp8_default_coef_probs, ...).

This tool rewrites a copy of the library so the standard dynamic tags are
used:

  * ANDROID_RELA (APS2) is decoded and expanded into a normal RELA array that
    is appended to the file; the last PT_LOAD is grown to cover it.
  * ANDROID_RELR tags are renamed to DT_RELR/DT_RELRSZ/DT_RELRENT in place
    (the payload already is the standard bitmap format).

Usage: fix_android_relocs.py file.so [more.so ...]   (edits in place)
"""

import struct
import sys

PT_LOAD = 1
PT_DYNAMIC = 2

DT_NULL = 0
DT_RELA = 7
DT_RELASZ = 8
DT_RELR = 0x24
DT_RELRSZ = 0x23
DT_RELRENT = 0x25
DT_ANDROID_RELA = 0x60000011
DT_ANDROID_RELASZ = 0x60000012
DT_ANDROID_RELR = 0x6FFFE000
DT_ANDROID_RELRSZ = 0x6FFFE001
DT_ANDROID_RELRENT = 0x6FFFE003

R_AARCH64_RELATIVE = 0x403


def sleb(buf, i):
    """Read one SLEB128 from buf at i; return (value, new_pos)."""
    r = 0
    s = 0
    while True:
        b = buf[i]
        i += 1
        r |= (b & 0x7F) << s
        s += 7
        if not (b & 0x80):
            if b & 0x40:
                r -= 1 << s
            return r, i


def aps2_decode(blob):
    """Decode an APS2 packed RELA stream into [(r_offset, r_info, r_addend)].

    Layout (bionic linker_relocation_packer.cpp):
        magic "APS2"
        sleb128 relocation_count
        repeat until relocation_count entries are produced:
            sleb128 group_size
            sleb128 group_flags
            [grouped by offset delta] sleb128 offset_delta
            [grouped by info]         sleb128 r_info
            [has addend & grouped]    sleb128 r_addend
            per entry, for non-grouped fields, sleb128 in this order:
                offset_delta, r_info, r_addend
    Offsets are cumulative deltas starting from 0.
    """
    if blob[:4] != b"APS2":
        raise ValueError("not an APS2 stream: %r" % blob[:4])

    i = 4
    total, i = sleb(blob, i)

    r_offset = 0
    out = []
    while len(out) < total:
        group_size, i = sleb(blob, i)
        if group_size == 0:
            # empty group / padding slot before the first real group
            group_size, i = sleb(blob, i)
        group_flags, i = sleb(blob, i)

        grouped_by_info = bool(group_flags & 1)
        grouped_by_offset_delta = bool(group_flags & 2)
        grouped_by_addend = bool(group_flags & 4)
        has_addend = bool(group_flags & 8)

        r_info = 0
        r_offset_delta = 0
        r_addend = 0
        if grouped_by_offset_delta:
            r_offset_delta, i = sleb(blob, i)
        if grouped_by_info:
            r_info, i = sleb(blob, i)
        if has_addend and grouped_by_addend:
            r_addend, i = sleb(blob, i)

        for _ in range(group_size):
            if not grouped_by_offset_delta:
                r_offset_delta, i = sleb(blob, i)
            r_offset += r_offset_delta
            if not grouped_by_info:
                r_info, i = sleb(blob, i)
            if has_addend and not grouped_by_addend:
                r_addend, i = sleb(blob, i)
            out.append((r_offset, r_info & 0xFFFFFFFFFFFFFFFF,
                        r_addend & 0xFFFFFFFFFFFFFFFF))
    return out


def find_segment(phdrs, vaddr):
    for idx, (p_type, p_flags, p_offset, p_vaddr, p_filesz, p_memsz) in enumerate(phdrs):
        if p_type == PT_LOAD and p_vaddr <= vaddr < p_vaddr + p_memsz:
            return idx
    return None


def vaddr_to_off(phdrs, vaddr):
    idx = find_segment(phdrs, vaddr)
    if idx is None:
        raise ValueError("vaddr %#x not in any LOAD segment" % vaddr)
    _, _, p_offset, p_vaddr, _, _ = phdrs[idx]
    return vaddr - p_vaddr + p_offset


def convert(path):
    with open(path, "rb") as f:
        data = bytearray(f.read())

    e_phoff = struct.unpack_from("<Q", data, 0x20)[0]
    e_phentsize = struct.unpack_from("<H", data, 0x36)[0]
    e_phnum = struct.unpack_from("<H", data, 0x38)[0]

    phoff = e_phoff
    phdrs = []
    for n in range(e_phnum):
        o = phoff + n * e_phentsize
        p_type, p_flags = struct.unpack_from("<II", data, o)
        p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align = \
            struct.unpack_from("<QQQQQQ", data, o + 8)
        phdrs.append([p_type, p_flags, p_offset, p_vaddr, p_filesz, p_memsz])
        if p_type == PT_DYNAMIC:
            dyn_off = p_offset
            dyn_size = p_memsz

    # collect dynamic entries
    entries = []
    for o in range(dyn_off, dyn_off + dyn_size, 16):
        tag, val = struct.unpack_from("<qQ", data, o)
        if tag == DT_NULL:
            break
        entries.append((o, tag, val))

    tags = {tag: (o, val) for o, tag, val in entries}

    if DT_ANDROID_RELA not in tags:
        print("%s: no ANDROID_RELA, nothing to do" % path)
        return

    rela_vaddr = tags[DT_ANDROID_RELA][1]
    rela_size = tags[DT_ANDROID_RELASZ][1]
    rela_off = vaddr_to_off(phdrs, rela_vaddr)
    relocs = aps2_decode(bytes(data[rela_off:rela_off + rela_size]))

    # convert any ANDROID_RELR tags first (same payload format)
    for old, new in ((DT_ANDROID_RELR, DT_RELR),
                     (DT_ANDROID_RELRSZ, DT_RELRSZ),
                     (DT_ANDROID_RELRENT, DT_RELRENT)):
        if old in tags:
            o, val = tags[old]
            struct.pack_into("<qQ", data, o, new, val)
            print("  %s: tag %#x -> %#x" % (path, old, new))

    # build the standard RELA array and append it
    payload = b"".join(struct.pack("<QQQ", r_off, r_info, r_addend)
                       for r_off, r_info, r_addend in relocs)

    # grow the last PT_LOAD (the RW data segment)
    last = max(i for i, p in enumerate(phdrs) if p[0] == PT_LOAD)
    p_type, p_flags, p_offset, p_vaddr, p_filesz, p_memsz = phdrs[last]

    pad = (-(len(data) - p_offset - p_filesz)) % 8
    new_off = len(data) + pad
    new_vaddr = p_vaddr + (new_off - p_offset)

    data += b"\0" * pad + payload
    new_filesz = new_off + len(payload) - p_offset
    phdrs[last][4] = new_filesz
    phdrs[last][5] = max(p_memsz, new_filesz)

    # write back the program header entry we changed
    n = last
    struct.pack_into("<QQQQQQ", data, e_phoff + n * e_phentsize + 8,
                     p_offset, p_vaddr, p_vaddr, new_filesz, phdrs[last][5], 0x1000)

    # point DT_RELA / DT_RELASZ at the expanded table
    for tag, val, name in ((DT_RELA, new_vaddr, "DT_RELA"),
                           (DT_RELASZ, len(payload), "DT_RELASZ")):
        o = tags[tag if tag in tags else (DT_ANDROID_RELA if tag == DT_RELA
                                          else DT_ANDROID_RELASZ)][0]
        struct.pack_into("<qQ", data, o, tag, val)
        print("  %s: %s -> vaddr %#x size %#x" % (path, name, val, len(payload)))

    with open(path, "wb") as f:
        f.write(bytes(data))
    print("%s: expanded %d packed relocations" % (path, len(relocs)))


def main():
    for p in sys.argv[1:]:
        convert(p)


if __name__ == "__main__":
    main()
