#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Pre-apply R_AARCH64_RELATIVE relocations to the flat no-boot-exec KC image.

Same algorithm as the recovered, proven tools/preapply_rela.py (deleted in
7a8613b1): the .rela.dyn of the ELF describes {u64 off, u64 type, u64 addend}
against the 0-based link address; the flat image has the same in-file offsets;
we write value = VA_BASE + addend at each target (the KC VAs are fixed at
build time, so all relocations resolve now and runtime apply_rela is not
needed for correctness).

Difference vs the recovered tool: any relocation type other than
R_AARCH64_RELATIVE is REFUSED (exit 1), not skipped. The no-boot-exec image
must not silently carry an unsupported dynamic relocation into a file iBoot
copies verbatim and kmutil parses.

Usage: preapply_rela.py <openboot-nobx-kc.elf> <openboot-nobx-kc.macho>
"""
import struct
import sys

VA_BASE = 0xFFFFFE0007004000
R_AARCH64_RELATIVE = 1027


def read_rela_dyn(elf: bytes):
    """Return the list of (off, type, addend) from the ELF's .rela.dyn."""
    assert elf[0:4] == b"\x7fELF" and elf[4] == 2 and elf[5] == 1, "not a little-endian ELF64"

    e_shoff = int.from_bytes(elf[0x28:0x30], "little")
    e_shentsize = int.from_bytes(elf[0x3A:0x3C], "little")
    e_shnum = int.from_bytes(elf[0x3C:0x3E], "little")
    e_shstrndx = int.from_bytes(elf[0x3E:0x40], "little")

    def shdr(i):
        b = elf[e_shoff + i * e_shentsize: e_shoff + (i + 1) * e_shentsize]
        return {
            "name": int.from_bytes(b[0:4], "little"),
            "type": int.from_bytes(b[4:8], "little"),
            "addr": int.from_bytes(b[16:24], "little"),
            "offset": int.from_bytes(b[24:32], "little"),
            "size": int.from_bytes(b[32:40], "little"),
        }

    shstr = shdr(e_shstrndx)

    def secname(h):
        s = shstr["offset"] + h["name"]
        return elf[s:elf.index(b"\0", s)].decode()

    rela = None
    for i in range(e_shnum):
        h = shdr(i)
        if secname(h) == ".rela.dyn":
            rela = h
            break
    if rela is None:
        return []
    entries = []
    for i in range(rela["size"] // 24):
        e = elf[rela["offset"] + i * 24: rela["offset"] + (i + 1) * 24]
        entries.append(tuple(int.from_bytes(e[j * 8:(j + 1) * 8], "little") for j in range(3)))
    return entries


def apply_rela(img: bytearray, entries, va_base=VA_BASE):
    """Apply RELATIVE relocs to img in place.

    Fully-zero entries are ld ALIGN padding inside the output .rela.dyn
    section (real table is size//24 entries; the pad tails to the 0x4000
    alignment) and are skipped. Any non-zero entry whose type is not
    R_AARCH64_RELATIVE is refused.
    """
    applied = skipped = 0
    for off, typ, addend in entries:
        if off == 0 and typ == 0 and addend == 0:
            skipped += 1
            continue
        if typ != R_AARCH64_RELATIVE:
            raise SystemExit(
                f"unsupported relocation type {typ} at target {off:#x} "
                f"(only R_AARCH64_RELATIVE={R_AARCH64_RELATIVE} is permitted)")
        if off + 8 > len(img):
            raise SystemExit(f"reloc target {off:#x} beyond image")
        cur = int.from_bytes(img[off:off + 8], "little")
        # RELA targets are not required to hold the addend in-place; accept
        # either the link-time value or a hole.
        if cur not in (addend, 0):
            raise SystemExit(
                f"reloc target {off:#x} holds unexpected {cur:#x} (addend {addend:#x})")
        img[off:off + 8] = struct.pack("<Q", va_base + addend)
        applied += 1
    return applied, skipped


def main():
    elf_path, img_path = sys.argv[1], sys.argv[2]
    elf = open(elf_path, "rb").read()
    entries = read_rela_dyn(elf)
    if not entries:
        print("no .rela.dyn; nothing to do")
        return
    img = bytearray(open(img_path, "rb").read())
    applied, skipped = apply_rela(img, entries)
    open(img_path, "wb").write(img)
    print(f"pre-applied {applied} relocations ({skipped} zero-padding entries skipped); "
          f"0 unsupported")


if __name__ == "__main__":
    main()
