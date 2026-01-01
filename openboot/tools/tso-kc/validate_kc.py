#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Host-only parser/validator for the no-boot-exec OpenBoot KC (Mach-O).

Pure format/bounds logic — no hardware, no kmutil. This is the gate the
build script runs before the artifact is handed over for the read-only

    kmutil inspect -B openboot-nobx-kc.macho --show-mach-boot-properties -v

checks (kcep = raw _start VA, kcbf/kcbz = 0, __info present).

Checks (all failures exit 1 / raise KCError):
  * magic/cputype/cpusubtype/filetype (MH_FILESET)/flags
  * exactly 7 load commands: LC_UNIXTHREAD + 6x LC_SEGMENT_64, zero
    LC_FILESET_ENTRY, no __TEXT_BOOT_EXEC segment anywhere (kcbz=0)
  * LC_UNIXTHREAD pc = VA of _start and inside __TEXT_EXEC
  * segment set and order __TEXT __DATA_SPTM __TEXT_EXEC __PRELINK_INFO
    __DATA __LINKEDIT; vmaddr-fileoff == _va_base; vmsize == filesize;
    0x4000 alignment; fileoff+filesize within the file (no PYLD-overhang
    style defect)
  * __PRELINK_INFO has exactly one section __PRELINK_INFO,__info whose
    bytes carry the minimal KC plist keys
  * sizeofcmds consistency

Usage:
  validate_kc.py <file>            validate, print one-line verdict
  validate_kc.py --inspect <file>  validate + full proof dump (entry, cmds,
                                   segments, __info section, sha256)
"""
import hashlib
import struct
import sys

VA_BASE = 0xFFFFFE0007004000
PAGE = 0x4000

LC_UNIXTHREAD = 0x5
LC_SEGMENT_64 = 0x19
LC_FILESET_ENTRY = 0x80000035
ARM_THREAD64 = 6

EXPECTED_SEGMENTS = ["__TEXT", "__DATA_SPTM", "__TEXT_EXEC",
                     "__PRELINK_INFO", "__DATA", "__LINKEDIT"]

REQUIRED_PLIST_KEYS = [
    b"KMBuildVersion",
    b"ManagerVersion",
    b"OSPrelinkInfoContainsUUIDs",
    b"_PrelinkInfoDictionary",
    b"_PrelinkKCID",
]


class KCError(Exception):
    pass


def _cstr(b):
    return b.split(b"\0")[0].decode("ascii", "replace")


class Segment:
    def __init__(self, name, vmaddr, vmsize, fileoff, filesize, maxprot,
                 initprot, nsects, flags, sections):
        self.name = name
        self.vmaddr = vmaddr
        self.vmsize = vmsize
        self.fileoff = fileoff
        self.filesize = filesize
        self.maxprot = maxprot
        self.initprot = initprot
        self.nsects = nsects
        self.flags = flags
        # sections: list of (sectname, segname, addr, size, offset, align,
        #                     reloff, nreloc, flags, reserved1..3)
        self.sections = sections

    def contains_va(self, va):
        return self.vmaddr <= va < self.vmaddr + self.vmsize


class KcImage:
    def __init__(self, data):
        self.data = data
        if len(data) < 32:
            raise KCError("file smaller than mach_header_64")
        (self.magic, self.cputype, self.cpusubtype, self.filetype,
         self.ncmds, self.sizeofcmds, self.flags,
         self.reserved) = struct.unpack_from("<8I", data, 0)
        self.entry_pc = None
        self.segments = []
        self.other_cmds = []
        off = 32
        for _ in range(self.ncmds):
            if off + 8 > len(data):
                raise KCError(f"load command at {off:#x} truncated")
            cmd, cmdsize = struct.unpack_from("<II", data, off)
            if cmdsize < 8 or off + cmdsize > len(data):
                raise KCError(f"load command {cmd:#x} at {off:#x} has bad cmdsize {cmdsize:#x}")
            if cmd == LC_UNIXTHREAD:
                self._parse_unixthread(data, off, cmdsize)
            elif cmd == LC_SEGMENT_64:
                self.segments.append(self._parse_segment(data, off))
            else:
                self.other_cmds.append(cmd)
            off += cmdsize
        self.cmds_end = off

    def _parse_unixthread(self, data, off, cmdsize):
        if cmdsize < 0x120:
            raise KCError("LC_UNIXTHREAD cmdsize too small")
        flavor, count = struct.unpack_from("<II", data, off + 8)
        if flavor != ARM_THREAD64:
            raise KCError(f"LC_UNIXTHREAD flavor {flavor}, expected ARM_THREAD64({ARM_THREAD64})")
        # ARM_THREAD64 state: x0..x31 (0x100 bytes), then pc, then cpsr
        self.entry_pc = struct.unpack_from("<Q", data, off + 0x110)[0]

    def _parse_segment(self, data, off):
        (segname, vmaddr, vmsize, fileoff, filesize, maxprot, initprot,
         nsects, flags) = struct.unpack_from("<16sQQQQIIII", data, off + 8)
        sections = []
        soff = off + 72
        for _ in range(nsects):
            if soff + 80 > len(data):
                raise KCError("section_64 truncated")
            sections.append(struct.unpack_from("<16s16sQQIIIIIIII", data, soff))
            soff += 80
        return Segment(_cstr(segname), vmaddr, vmsize, fileoff, filesize,
                       maxprot, initprot, nsects, flags, sections)

    def find_segment(self, name):
        for s in self.segments:
            if s.name == name:
                return s
        return None

    def info_section(self):
        s = self.find_segment("__PRELINK_INFO")
        if s is None or len(s.sections) != 1:
            return None
        sec = s.sections[0]
        if _cstr(sec[0]) != "__info" or _cstr(sec[1]) != "__PRELINK_INFO":
            return None
        return sec


def exec_within_map(segments, map_end_off):
    """Return violations: every PROT_EXEC segment's file range must lie in
    [0, map_end_off). Direct-EL2 XN: memory.c maps only [_base, _rodata_end)
    executable, so an exec byte at/after map_end_off is an EL2 instruction
    abort once the MMU is on. segments: (name, fileoff, filesize, initprot).
    """
    if map_end_off <= 0:
        return [("map", 0, 0)]
    bad = []
    for name, fileoff, filesize, initprot in segments:
        if not (initprot & 0x4):  # PROT_EXECUTE
            continue
        if filesize == 0:
            continue
        if fileoff < 0 or fileoff + filesize > map_end_off:
            bad.append((name, fileoff, fileoff + filesize))
    return bad


def _nm_symbols(elf_path):
    import subprocess
    out = subprocess.run(["llvm-nm", elf_path], capture_output=True, text=True)
    if out.returncode != 0:
        raise KCError(f"llvm-nm failed on {elf_path}: {out.stderr.strip()}")
    syms = {}
    for line in out.stdout.splitlines():
        f = line.split()
        if len(f) >= 3 and f[1] in ("T", "t", "D", "d", "B", "b", "A", "R", "r"):
            syms[f[2]] = int(f[0], 16)
    return syms


def validate(kc: KcImage, filesize: int):
    """Raise KCError on the first violated invariant. Pure checks only."""
    if kc.magic != 0xFEEDFACF:
        raise KCError(f"magic {kc.magic:#x}, expected 0xfeedfacf")
    if kc.cputype != 0x100000C or kc.cpusubtype != 2:
        raise KCError(f"cputype/cpusubtype {kc.cputype:#x}/{kc.cpusubtype}")
    if kc.filetype != 0xC:
        raise KCError(f"filetype {kc.filetype:#x}, expected MH_FILESET(0xc)")
    if kc.flags != 4:
        raise KCError(f"flags {kc.flags:#x}, expected 4")

    names = [s.name for s in kc.segments]
    if names != EXPECTED_SEGMENTS:
        raise KCError(f"segment set/order {names}, expected {EXPECTED_SEGMENTS}")
    if kc.find_segment("__TEXT_BOOT_EXEC") is not None:
        raise KCError("__TEXT_BOOT_EXEC segment present (kcbz would be != 0)")

    if kc.ncmds != 7:
        raise KCError(f"ncmds {kc.ncmds}, expected 7 (UNIXTHREAD + 6 segments)")
    if kc.other_cmds:
        raise KCError(f"unexpected load commands: {[hex(c) for c in kc.other_cmds]}")
    if LC_FILESET_ENTRY in kc.other_cmds:
        raise KCError("LC_FILESET_ENTRY present, expected zero")

    # load commands must live in __TEXT at the head of the file
    if kc.cmds_end - 32 != kc.sizeofcmds:
        raise KCError(f"sizeofcmds {kc.sizeofcmds:#x} != walked {kc.cmds_end - 32:#x}")

    # per-segment invariants
    for s in kc.segments:
        if s.vmaddr - s.fileoff != VA_BASE:
            raise KCError(
                f"segment {s.name}: vmaddr-fileoff = {s.vmaddr - s.fileoff:#x}, "
                f"expected constant {_va_base_str()}")
        if s.vmsize != s.filesize:
            raise KCError(f"segment {s.name}: vmsize {s.vmsize:#x} != filesize {s.filesize:#x}")
        if s.vmaddr % PAGE or s.fileoff % PAGE:
            raise KCError(f"segment {s.name}: not {PAGE:#x}-aligned "
                          f"(vmaddr {s.vmaddr:#x}, fileoff {s.fileoff:#x})")
        if s.fileoff + s.filesize > filesize:
            raise KCError(f"segment {s.name} overflows file "
                          f"({s.fileoff:#x}+{s.filesize:#x} > {filesize:#x})")

    # entry: raw _start VA inside __TEXT_EXEC, file-backed
    te = kc.find_segment("__TEXT_EXEC")
    if kc.entry_pc is None:
        raise KCError("no LC_UNIXTHREAD pc")
    if not te.contains_va(kc.entry_pc):
        raise KCError(f"entry pc {kc.entry_pc:#x} not inside __TEXT_EXEC "
                      f"[{te.vmaddr:#x},{te.vmaddr + te.vmsize:#x})")
    entry_off = kc.entry_pc - VA_BASE
    if entry_off + 4 > filesize:
        raise KCError(f"entry pc {kc.entry_pc:#x} not file-backed")

    # __PRELINK_INFO,__info minimal plist
    sec = kc.info_section()
    if sec is None:
        raise KCError("missing __PRELINK_INFO,__info section")
    addr, size, offset = sec[2], sec[3], sec[4]
    if offset + size > filesize:
        raise KCError("__info section overflows file")
    if size < PAGE:
        raise KCError(f"__info section too small ({size:#x})")
    payload = kc.data[offset:offset + size].split(b"\0")[0]
    for key in REQUIRED_PLIST_KEYS:
        if key not in payload:
            raise KCError(f"__info plist missing key {key.decode()}")
    if b"<array></array>" not in payload:
        raise KCError("__info plist missing empty _PrelinkInfoDictionary")


def _va_base_str():
    return f"{VA_BASE:#x}"


def inspect_report(kc: KcImage, filesize: int, path: str) -> str:
    lines = []
    sha = hashlib.sha256(kc.data).hexdigest()
    lines.append(f"file: {path}")
    lines.append(f"sha256: {sha}")
    lines.append(f"size: {filesize} bytes")
    lines.append(f"mach_header: magic=0x{kc.magic:08x} cputype=0x{kc.cputype:x} "
                 f"cpusubtype={kc.cpusubtype} filetype=0x{kc.filetype:x}(MH_FILESET) "
                 f"ncmds={kc.ncmds} sizeofcmds=0x{kc.sizeofcmds:x} flags={kc.flags}")
    lines.append(f"LC_UNIXTHREAD pc = 0x{kc.entry_pc:x} "
                 f"(file offset 0x{kc.entry_pc - VA_BASE:x}, inside __TEXT_EXEC)")
    for s in kc.segments:
        lines.append(
            f"LC_SEGMENT_64 {s.name:16s} vmaddr=0x{s.vmaddr:012x} vmsize=0x{s.vmsize:08x} "
            f"fileoff=0x{s.fileoff:08x} filesize=0x{s.filesize:08x} "
            f"vmaddr-fileoff=0x{s.vmaddr - s.fileoff:x} prot={s.initprot} nsects={s.nsects}")
    sec = kc.info_section()
    lines.append(f"section __PRELINK_INFO,__info addr=0x{sec[2]:x} size=0x{sec[3]:x} "
                 f"offset=0x{sec[4]:x}")
    payload = kc.data[sec[4]:sec[4] + sec[3]].split(b"\0")[0]
    lines.append(f"__info plist sha256: {hashlib.sha256(payload).hexdigest()}")
    lines.append(f"__info plist ({len(payload)} bytes):")
    lines.append(payload.decode())
    return "\n".join(lines)


def main(argv):
    do_inspect = "--inspect" in argv
    expect_pc = None
    elf_path = None
    rest = []
    it = iter(a for a in argv[1:] if a != "--inspect")
    for a in it:
        if a == "--expect-pc":
            expect_pc = int(next(it), 16)
        elif a == "--elf":
            elf_path = next(it)
        else:
            rest.append(a)
    if len(rest) != 1:
        raise SystemExit(__doc__)
    path = rest[0]
    data = open(path, "rb").read()
    kc = KcImage(data)
    validate(kc, len(data))
    if expect_pc is not None and kc.entry_pc != expect_pc:
        raise SystemExit(f"entry pc 0x{kc.entry_pc:x} != expected _start VA 0x{expect_pc:x}")
    if elf_path is not None:
        syms = _nm_symbols(elf_path)
        try:
            base = syms["_base"]
            rodata_end = syms["_rodata_end"]
            start = syms["_start"]
        except KeyError as e:
            raise SystemExit(f"{elf_path}: symbol {e} missing")
        if kc.entry_pc != VA_BASE + start - base:
            raise SystemExit(
                f"entry pc 0x{kc.entry_pc:x} != _start VA 0x{VA_BASE + start - base:x} "
                f"from {elf_path}")
        map_end = rodata_end - base
        segs = [(s.name, s.fileoff, s.filesize, s.initprot) for s in kc.segments]
        bad = exec_within_map(segs, map_end)
        if bad:
            raise SystemExit(
                f"executable content outside the EL2 XN map [_base, _rodata_end) "
                f"(map_end off 0x{map_end:x}): {bad}")
        print(f"direct-EL2 XN coverage: all PROT_EXEC segments inside "
              f"[0, 0x{map_end:x}) = [_base, _rodata_end) of {elf_path}")
    if do_inspect:
        print(inspect_report(kc, len(data), path))
    else:
        print(f"OK: {path}: 7 cmds, no __TEXT_BOOT_EXEC, entry 0x{kc.entry_pc:x} "
              f"in __TEXT_EXEC, __PRELINK_INFO,__info present, linear VA-0x{VA_BASE:x}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
