#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Host side of the EL2 sampling profiler (`monitor prof`, openboot/src/el2_prof.h).

Input is monitor reply text: any files holding `prof dump` blocks (`P <index> <b64>` lines) and `prof page` blocks (`G <offset> <b64>` lines),
e.g. hw-run's health-*.txt or a saved monitor log. Every block is checked against the CRC-32 its end line carries.

  prof.py top   FILES... [--by page|func|module|ttbr|vcpu|el] [--modules MODS] [--funcs SYMS] [--ttbr T] [--vcpu N] [-n 30]
  prof.py pages FILES... [-n 16] [--ttbr T]        `prof page <ttbr0> <va>` monitor lines for the hottest code pages
  prof.py dump-cmds --kept K [--stride 32|64]      the `prof dump <from>` lines that fetch K records
  prof.py extract FILES... -o DIR                   the captured pages as DIR/<va>.bin (+ .txt llvm-objdump listing with --disasm)
  prof.py samples FILES... [-o out.csv]            every record as CSV

MODS: lines `<base> <size> <name>` (hex or decimal), the Windows module list when there is one.
SYMS: lines `<addr> <name>` (any order); a PC is attributed to the highest symbol at or below it: inside its module when MODS is given,
else within 1 MiB.
Without either, `--by func` groups PCs into 256-byte regions of their page.
"""
import argparse, base64, binascii, collections, os, re, struct, subprocess, sys

REC_BASE = struct.Struct("<QQQIHBB")      # pc lr ttbr0 t vcpu el flags   (32 bytes)
INSN = struct.Struct("<8I")              # words at pc-8 .. pc+20
TTBR_BADDR = 0x0000FFFFFFFFFFFE

DUMP_HEAD = re.compile(r"prof dump gen=(\d+) from=(\d+) n=(\d+) kept=(\d+) stride=(\d+)")
DUMP_END = re.compile(r"prof dump end next=(\d+) crc=0x([0-9a-fA-F]+)")
PAGE_HEAD = re.compile(r"prof page va=0x([0-9a-fA-F]+) pa=0x([0-9a-fA-F]+) tcr=0x([0-9a-fA-F]+) crc=0x([0-9a-fA-F]+)")
P_LINE = re.compile(r"^P ([0-9a-fA-F]{8,}) ([A-Za-z0-9+/=]+)\s*$")
G_LINE = re.compile(r"^G ([0-9a-fA-F]{8}) ([A-Za-z0-9+/=]+)\s*$")


class Rec:
    __slots__ = ("idx", "pc", "lr", "ttbr0", "t", "vcpu", "el", "flags", "insn")

    def __init__(self, idx, raw):
        self.idx = idx
        self.pc, self.lr, self.ttbr0, self.t, self.vcpu, self.el, self.flags = REC_BASE.unpack_from(raw, 0)
        self.insn = INSN.unpack_from(raw, 32) if len(raw) >= 64 else None

    @property
    def asid(self):
        return self.ttbr0 >> 48

    @property
    def ttbr(self):
        return self.ttbr0 & TTBR_BADDR


def parse_text(lines):
    """-> (records by index, pages by va, problems). A dump block whose CRC does not match is dropped as a whole."""
    recs, pages, bad = {}, {}, []
    blk = page = None
    for ln in lines:
        ln = ln.rstrip("\r\n")
        m = DUMP_HEAD.search(ln)
        if m:
            blk = dict(gen=int(m[1]), frm=int(m[2]), n=int(m[3]), stride=int(m[5]), data=bytearray(), first=None)
            page = None
            continue
        m = PAGE_HEAD.search(ln)
        if m:
            page = dict(va=int(m[1], 16), pa=int(m[2], 16), crc=int(m[4], 16), data=bytearray())
            blk = None
            continue
        if blk is not None:
            m = P_LINE.match(ln)
            if m:
                if blk["first"] is None:
                    blk["first"] = int(m[1], 16)
                blk["data"] += base64.b64decode(m[2])
                continue
            m = DUMP_END.search(ln)
            if m:
                data, st = bytes(blk["data"]), blk["stride"]
                if binascii.crc32(data) != int(m[2], 16) or len(data) != blk["n"] * st:
                    bad.append("dump from=%d: crc/length mismatch, dropped" % blk["frm"])
                else:
                    for i in range(blk["n"]):
                        recs[blk["frm"] + i] = Rec(blk["frm"] + i, data[i * st:(i + 1) * st])
                blk = None
            continue
        if page is not None:
            m = G_LINE.match(ln)
            if m:
                page["data"] += base64.b64decode(m[2])
                if len(page["data"]) >= 4096:
                    data = bytes(page["data"][:4096])
                    if binascii.crc32(data) == page["crc"]:
                        pages[page["va"]] = data
                    else:
                        bad.append("page va=0x%x: crc mismatch, dropped" % page["va"])
                    page = None
    return recs, pages, bad


def load(files):
    recs, pages, bad = {}, {}, []
    for f in files:
        with open(f, errors="replace") as fh:
            r, p, b = parse_text(fh)
        recs.update(r)
        pages.update(p)
        bad += ["%s: %s" % (f, x) for x in b]
    return [recs[i] for i in sorted(recs)], pages, bad


def read_modules(path):
    mods = []
    if path:
        for ln in open(path):
            w = ln.split()
            if len(w) >= 3 and not ln.startswith("#"):
                mods.append((int(w[0], 0), int(w[1], 0), " ".join(w[2:])))
    return sorted(mods)


def read_syms(path):
    syms = []
    if path:
        for ln in open(path):
            w = ln.split()
            if len(w) >= 2 and not ln.startswith("#"):
                syms.append((int(w[0], 16 if not w[0].startswith("0x") else 0), w[1]))
    syms.sort()
    return syms


def module_of(pc, mods):
    for base, size, name in mods:
        if base <= pc < base + size:
            return base, name
    return None, None


def func_key(pc, mods, syms):
    """A function region: the nearest symbol at or below pc (inside the module when known), else the 256-byte region of pc."""
    mbase, mname = module_of(pc, mods)
    lo, hi = 0, len(syms)
    while lo < hi:
        mid = (lo + hi) // 2
        if syms[mid][0] <= pc:
            lo = mid + 1
        else:
            hi = mid
    if lo:
        a, n = syms[lo - 1]
        # inside a known module only that module's symbols count; outside every module (or with no module list) a symbol counts within 1 MiB
        if (mbase is not None and a >= mbase) or (mbase is None and not mods and pc - a < 0x100000):
            return "%s+0x%x" % (n, pc - a)
    if mname:
        return "%s+0x%x" % (mname, (pc - mbase) & ~0xff)
    return "0x%x" % (pc & ~0xff)


def keyfn(by, mods, syms):
    if by == "page":
        return lambda r: "0x%x" % (r.pc & ~0xfff) + ("  [%s]" % module_of(r.pc, mods)[1] if module_of(r.pc, mods)[1] else "")
    if by == "func":
        return lambda r: func_key(r.pc, mods, syms)
    if by == "module":
        return lambda r: module_of(r.pc, mods)[1] or ("private-0x%x" % (r.pc & ~0xffff) if mods else "?")
    if by == "ttbr":
        return lambda r: "ttbr=0x%x asid=0x%x" % (r.ttbr, r.asid)
    if by == "vcpu":
        return lambda r: "vcpu%d" % r.vcpu
    if by == "el":
        return lambda r: "el%d" % r.el
    raise SystemExit("unknown --by " + by)


def aggregate(recs, key):
    c = collections.Counter(key(r) for r in recs)
    return c.most_common()


def select(recs, a):
    out = recs
    if a.ttbr is not None:
        out = [r for r in out if r.ttbr == (a.ttbr & TTBR_BADDR)]
    if a.vcpu is not None:
        out = [r for r in out if r.vcpu == a.vcpu]
    if a.el0:
        out = [r for r in out if r.el == 0]
    return out


def dominant_ttbr(recs):
    c = collections.Counter(r.ttbr0 for r in recs)
    return c.most_common(1)[0][0] if c else None


def cmd_top(a):
    recs, _, bad = load(a.files)
    for b in bad:
        print("warning:", b, file=sys.stderr)
    recs = select(recs, a)
    total = len(recs)
    print("%d samples" % total)
    if not total:
        return
    for k, n in aggregate(recs, keyfn(a.by, read_modules(a.modules), read_syms(a.funcs)))[:a.n]:
        print("%7d %6.2f%%  %s" % (n, 100.0 * n / total, k))


def cmd_pages(a):
    recs, _, _ = load(a.files)
    if a.ttbr is None:
        t = dominant_ttbr([r for r in recs if r.el == 0])
        if t is None:
            raise SystemExit("no EL0 samples")
    else:
        t = a.ttbr
    sel = [r for r in recs if r.el == 0 and r.ttbr == (t & TTBR_BADDR)]
    for va, n in collections.Counter(r.pc & ~0xfff for r in sel).most_common(a.n):
        print("prof page 0x%x 0x%x" % (t, va))


def cmd_dump_cmds(a):
    from_ = 0
    per = a.per
    while from_ < a.kept:
        print("prof dump %d" % from_)
        from_ += per


def cmd_extract(a):
    _, pages, bad = load(a.files)
    for b in bad:
        print("warning:", b, file=sys.stderr)
    os.makedirs(a.out, exist_ok=True)
    for va, data in sorted(pages.items()):
        p = os.path.join(a.out, "%016x.bin" % va)
        with open(p, "wb") as fh:
            fh.write(data)
        print(p)
        if a.disasm:
            with open(p[:-4] + ".txt", "w") as fh:
                fh.write(disasm(p, va, a))


LISTING_ADDR = re.compile(r"^(\s*)([0-9a-f]+):", re.M)


def disasm(path, va, a):
    """The page at path as an AArch64 listing at its guest VA. llvm-objdump reads no raw binary, so the page is wrapped in an ELF whose .text it is
    (llvm-objcopy -I binary) and the listing's offsets are moved to the VA here."""
    elf = path[:-4] + ".o"
    cp = subprocess.run([a.objcopy, "-I", "binary", "-O", "elf64-littleaarch64", "--rename-section", ".data=.text,code", "--strip-all", path, elf],
                        capture_output=True, text=True)
    if cp.returncode:
        return cp.stderr
    d = subprocess.run([a.objdump, "-d"] + (["--no-show-raw-insn"] if a.no_raw else []) + [elf], capture_output=True, text=True)
    os.remove(elf)
    if d.returncode:
        return d.stderr
    return LISTING_ADDR.sub(lambda m: "%s%x:" % (m[1], va + int(m[2], 16)), d.stdout)


def cmd_samples(a):
    recs, _, _ = load(a.files)
    out = open(a.out, "w") if a.out else sys.stdout
    out.write("idx,vcpu,el,pc,lr,ttbr0,t,insn\n")
    for r in recs:
        ins = " ".join("%08x" % w for w in r.insn) if r.insn else ""
        out.write("%d,%d,%d,0x%x,0x%x,0x%x,%d,%s\n" % (r.idx, r.vcpu, r.el, r.pc, r.lr, r.ttbr0, r.t, ins))


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)

    def common(p):
        p.add_argument("files", nargs="+")
        p.add_argument("--ttbr", type=lambda s: int(s, 0))
        p.add_argument("--vcpu", type=int)
        p.add_argument("--el0", action="store_true", help="EL0 samples only (a run started with `all`)")

    p = sub.add_parser("top"); common(p)
    p.add_argument("--by", default="page", choices=["page", "func", "module", "ttbr", "vcpu", "el"])
    p.add_argument("--modules"); p.add_argument("--funcs"); p.add_argument("-n", type=int, default=30)
    p.set_defaults(fn=cmd_top)
    p = sub.add_parser("pages"); common(p)
    p.add_argument("-n", type=int, default=16)
    p.set_defaults(fn=cmd_pages)
    p = sub.add_parser("dump-cmds")
    p.add_argument("--kept", type=int, required=True)
    p.add_argument("--per", type=int, default=259, help="records per reply (the dump line says n=; at most 259 at stride 32, 135 at 64)")
    p.set_defaults(fn=cmd_dump_cmds)
    p = sub.add_parser("extract"); common(p)
    p.add_argument("-o", "--out", required=True)
    p.add_argument("--disasm", action="store_true")
    p.add_argument("--objdump", default="llvm-objdump")
    p.add_argument("--objcopy", default="llvm-objcopy")
    p.add_argument("--no-raw", action="store_true", help="leave the instruction words out of the listing")
    p.set_defaults(fn=cmd_extract)
    p = sub.add_parser("samples"); common(p)
    p.add_argument("-o", "--out")
    p.set_defaults(fn=cmd_samples)
    a = ap.parse_args(argv)
    a.fn(a)


if __name__ == "__main__":
    main()
