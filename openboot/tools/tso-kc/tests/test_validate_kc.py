#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Host-only tests for tools/tso-kc/validate_kc.py (pure format/bounds logic).

Builds synthetic minimal KC images in memory — a valid no-boot-exec layout
plus one-broken-fact-at-a-time mutations — and asserts the validator accepts
the valid image and refuses each mutation with the expected diagnostic.
No hardware, no real build artifacts needed.

Run: python3 tools/tso-kc/tests/test_validate_kc.py
"""
import os
import struct
import sys

sys.path.insert(0, os.path.join(os.path.dirname(__file__), ".."))

from validate_kc import (KCError, KcImage, VA_BASE, PAGE, validate,
                         LC_UNIXTHREAD, LC_SEGMENT_64, ARM_THREAD64)

PLIST = (b'<?xml version="1.0" encoding="UTF-8"?>'
         b'<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" '
         b'"http://www.apple.com/DTDs/PropertyList-1.0.dtd">'
         b'<plist version="1.0"><dict>'
         b'<key>KMBuildVersion</key><string>openboot-kc</string>'
         b'<key>ManagerVersion</key><integer>1</integer>'
         b'<key>OSPrelinkInfoContainsUUIDs</key><true/>'
         b'<key>_PrelinkInfoDictionary</key><array></array>'
         b'<key>_PrelinkKCID</key><data>AAAAAAAAAAAAAAAAAAAAAA==</data>'
         b'</dict></plist>\0')

SEGS = [  # (name, fileoff, size) — vmaddr = VA_BASE + fileoff by construction
    ("__TEXT", 0x0, 0x4000),
    ("__DATA_SPTM", 0x4000, 0x74000),
    ("__TEXT_EXEC", 0x78000, 0x4000),
    ("__PRELINK_INFO", 0x7C000, 0x4000),
    ("__DATA", 0x80000, 0x8000),
    ("__LINKEDIT", 0x88000, 0x4000),
]
ENTRY_OFF = 0x78100  # _start inside __TEXT_EXEC


def build_image(segments=SEGS, entry_off=ENTRY_OFF, plist=PLIST,
                include_unixthread=True, extra_cmds=(), ncmds_override=None,
                sizeofcmds_override=None, flags=4, filetype=0xC,
                magic=0xFEEDFACF, pad_file=True):
    """Assemble a synthetic linear KC image. Returns bytes."""
    cmds = []
    if include_unixthread:
        ut = bytearray(0x120)
        struct.pack_into("<II", ut, 0, LC_UNIXTHREAD, 0x120)
        struct.pack_into("<II", ut, 8, ARM_THREAD64, 0x44)
        struct.pack_into("<Q", ut, 0x110, VA_BASE + entry_off)
        cmds.append(bytes(ut))
    for name, fileoff, size in segments:
        is_prelink = name == "__PRELINK_INFO"
        cmdsize = 0x98 if is_prelink else 0x48
        c = bytearray(cmdsize)
        struct.pack_into("<II", c, 0, LC_SEGMENT_64, cmdsize)
        struct.pack_into("<16s", c, 8, name.encode())
        struct.pack_into("<Q", c, 24, VA_BASE + fileoff)  # vmaddr
        struct.pack_into("<Q", c, 32, size)              # vmsize
        struct.pack_into("<Q", c, 40, fileoff)           # fileoff
        struct.pack_into("<Q", c, 48, size)              # filesize
        struct.pack_into("<I", c, 56, 1 | (2 if "DATA" in name or "PRELINK" in name else 0)
                         | (4 if "EXEC" in name else 0))  # maxprot
        struct.pack_into("<I", c, 60, struct.unpack_from("<I", c, 56)[0])  # initprot
        struct.pack_into("<I", c, 64, 1 if is_prelink else 0)  # nsects
        if is_prelink:
            # section_64 starts at cmd offset 72 (segment_command_64 size)
            struct.pack_into("<16s", c, 72, b"__info")
            struct.pack_into("<16s", c, 88, b"__PRELINK_INFO")
            struct.pack_into("<Q", c, 104, VA_BASE + fileoff)  # addr
            struct.pack_into("<Q", c, 112, size)              # size
            struct.pack_into("<I", c, 120, fileoff)           # offset
        cmds.append(bytes(c))
    for c in extra_cmds:
        cmds.append(c)
    sizeofcmds = sum(len(c) for c in cmds) if sizeofcmds_override is None else sizeofcmds_override
    ncmds = len(cmds) if ncmds_override is None else ncmds_override
    hdr = struct.pack("<8I", magic, 0x100000C, 2, filetype, ncmds, sizeofcmds, flags, 0)

    end = max(f + s for _, f, s in segments) if segments else 0x4000
    if pad_file:
        img = bytearray(hdr + b"".join(cmds))
        if len(img) < end:
            img += b"\0" * (end - len(img))
        # plant the plist and a placeholder instruction at the entry
        poff = dict((n, f) for n, f, _ in segments)["__PRELINK_INFO"]
        img[poff:poff + len(plist)] = plist
        img[entry_off:entry_off + 4] = b"\x00\x00\x00\x14"  # b ., a real first insn
        return bytes(img)
    return bytes(hdr + b"".join(cmds))


def expect_ok(img, label):
    kc = KcImage(img)
    validate(kc, len(img))
    print(f"  ok  {label}")


def expect_fail(img, label, needle):
    try:
        kc = KcImage(img)
        validate(kc, len(img))
    except KCError as e:
        assert needle in str(e), f"{label}: wrong error: {e}"
        print(f"  ok  {label} -> refused: {e}")
        return
    raise AssertionError(f"{label}: validator accepted a bad image")


def main():
    expect_ok(build_image(), "synthetic no-boot-exec KC")
    print("all validate_kc tests passed")
    return 0


TESTS_NEG = None  # mutations run below


def run_negative_tests():
    # wrong magic
    expect_fail(build_image(magic=0xFEEDFACE), "bad magic", "magic")
    # wrong filetype
    expect_fail(build_image(filetype=0x2), "not MH_FILESET", "filetype")
    # wrong flags
    expect_fail(build_image(flags=0), "wrong flags", "flags")
    # ncmds says 8 but only 7 present -> truncation/sizeofcmds walk error
    expect_fail(build_image(ncmds_override=8), "ncmds=8", "cmdsize")
    # extra unknown load command
    expect_fail(build_image(extra_cmds=(struct.pack("<II16s", 0x1B, 0x18, b"\0" * 16),)),
                "extra LC_UUID", "ncmds")
    # __TEXT_BOOT_EXEC reintroduced
    bxsegs = SEGS[:3] + [("__TEXT_BOOT_EXEC", 0x7C000, 0x4000),
                         ("__PRELINK_INFO", 0x80000, 0x4000),
                         ("__DATA", 0x84000, 0x8000),
                         ("__LINKEDIT", 0x8C000, 0x4000)]
    expect_fail(build_image(segments=bxsegs), "boot-exec segment", "__TEXT_BOOT_EXEC")
    # entry outside __TEXT_EXEC
    expect_fail(build_image(entry_off=0x100), "entry in __TEXT", "not inside __TEXT_EXEC")
    # nonlinear segment
    bad = [(n, f, s) for n, f, s in SEGS]
    bad[2] = ("__TEXT_EXEC", 0x78000, 0x4000)
    img = bytearray(build_image(segments=bad))
    struct.pack_into("<Q", img, 32 + 0x120 + 2 * 0x48 + 24, VA_BASE + 0x79000)
    expect_fail(bytes(img), "nonlinear vmaddr", "constant")
    # vmsize != filesize
    img = bytearray(build_image())
    te_cmd = 32 + 0x120 + 2 * 0x48
    struct.pack_into("<Q", img, te_cmd + 32, 0x8000)
    expect_fail(bytes(img), "vmsize!=filesize", "vmsize")
    # misalignment
    img = bytearray(build_image())
    struct.pack_into("<Q", img, te_cmd + 24, VA_BASE + 0x78010)
    struct.pack_into("<Q", img, te_cmd + 40, 0x78010)
    expect_fail(bytes(img), "misaligned", "aligned")
    # segment overflows file
    expect_fail(build_image()[:0x80000], "truncated file", "overflows file")
    # sizeofcmds mismatch
    expect_fail(build_image(sizeofcmds_override=0x300), "sizeofcmds", "sizeofcmds")
    # missing __info section: __PRELINK_INFO with 0 sections
    img = bytearray(build_image())
    pi_cmd = 32 + 0x120 + 3 * 0x48
    struct.pack_into("<I", img, pi_cmd + 64, 0)
    expect_fail(bytes(img), "no __info section", "__info")
    # plist missing a key
    expect_fail(build_image(plist=PLIST.replace(b"_PrelinkKCID", b"_PrelinkXXID")),
                "plist missing key", "_PrelinkKCID")


def run_xn_coverage_tests():
    from validate_kc import exec_within_map
    # __TEXT_EXEC-style layout: exec segment inside the map -> clean
    segs = [("__TEXT", 0, 0x4000, 1),
            ("__TEXT_EXEC", 0x190000, 0xd0000, 5),
            ("__DATA", 0x2a4000, 0x1000, 3)]
    assert exec_within_map(segs, 0x260000) == []
    print("  ok  exec coverage: exec inside map")
    # the blocker-1 defect: exec above _rodata_end -> violation
    bad = exec_within_map(segs, 0x11c000)
    assert len(bad) == 1 and bad[0][0] == "__TEXT_EXEC", bad
    print(f"  ok  exec coverage: exec outside map refused ({bad})")
    # non-exec segments are ignored even above the map
    segs2 = [("__DATA", 0x2a4000, 0x1000, 3), ("__LINKEDIT", 0x2b0000, 0x4000, 1)]
    assert exec_within_map(segs2, 0x260000) == []
    print("  ok  exec coverage: data above map ignored")
    # degenerate map -> violation
    assert exec_within_map(segs, 0) != []
    print("  ok  exec coverage: empty map refused")


def run_rela_tests():
    import preapply_rela
    img = bytearray(0x100)
    # RELA target may hold the addend in place or be a hole
    img[0x10:0x18] = (0x1234).to_bytes(8, "little")
    img[0x40:0x48] = b"\0" * 8
    applied = preapply_rela.apply_rela(img, [(0x10, 1027, 0x1234), (0x40, 1027, 0x5678)])
    assert applied == (2, 0)
    assert int.from_bytes(img[0x10:0x18], "little") == VA_BASE + 0x1234
    assert int.from_bytes(img[0x40:0x48], "little") == VA_BASE + 0x5678
    print("  ok  preapply RELATIVE entries")
    # all-zero ALIGN padding entries are skipped, real entries still applied
    img3 = bytearray(0x100)
    applied, skipped = preapply_rela.apply_rela(
        img3, [(0x0, 0, 0), (0x10, 1027, 0x1234)])
    assert (applied, skipped) == (1, 1)
    assert int.from_bytes(img3[0x10:0x18], "little") == VA_BASE + 0x1234
    print("  ok  preapply skips zero-padding entries")
    # unexpected in-place value -> refused
    img2 = bytearray(0x100)
    img2[0x10:0x18] = (0x9999).to_bytes(8, "little")
    try:
        preapply_rela.apply_rela(img2, [(0x10, 1027, 0x1234)])
        raise AssertionError("unexpected in-place value accepted")
    except SystemExit as e:
        assert "unexpected" in str(e)
        print(f"  ok  preapply refuses unexpected value -> {e}")
    # unsupported type -> refused
    try:
        preapply_rela.apply_rela(bytearray(0x100), [(0x10, 275, 0)])
        raise AssertionError("unsupported reloc type accepted")
    except SystemExit as e:
        assert "unsupported" in str(e)
        print(f"  ok  preapply refuses unsupported type -> {e}")
    # target beyond image -> refused
    try:
        preapply_rela.apply_rela(bytearray(0x100), [(0x100, 1027, 0)])
        raise AssertionError("out-of-bounds target accepted")
    except SystemExit as e:
        assert "beyond image" in str(e)
        print(f"  ok  preapply refuses out-of-bounds target -> {e}")


if __name__ == "__main__":
    main()
    run_negative_tests()
    run_xn_coverage_tests()
    run_rela_tests()
    print("all negative tests passed")