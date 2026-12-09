#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""el2crash.py: read a frozen / live Windows ARM64 guest through the EL2 debug monitor (read only).

Transport, chosen by EL2CRASH_LINK:
  oblink  oblinkd's TCP front end (tools/oblink; OBLINK_CTL=host:port, default 127.0.0.1:7766): one MON_REQ per command over the plain-USB OBLink link.
  kis     (default for now) ssh m1 python3 /tmp/fbmb.py (one native-KIS ch-0 session, many monitor commands); goes away with native KIS.
Only `rd64`, `crc32`, `el2regs`, `el2cpus`, `el2brk`, `bootargs`, `hwprobe agxlog` are used. Never wr*.
Physical reads are allowed only inside the DRAM ranges found from the monitor's own DRAM clamp (crc32
answers "range is not DRAM" outside); a stage-1 walk that lands outside DRAM stops with an error.
Stage 2 is the identity (el2_stage2.c), so a guest PA is the host PA.
"""
import argparse, bisect, json, os, re, struct, subprocess, sys, time

M1 = os.environ.get("EL2CRASH_M1", "m1")
DBG_BASE, DBG_SIZE = 0x10007a00000, 0x400000          # openboot/src/dbg/dbg_region.h: the DBG region is not DRAM to the clamp
BIN = os.environ.get("EL2CRASH_BIN", "./scratch/h-artifacts/m2/el2crash/bin")
SYMS = os.environ.get("EL2CRASH_SYMS", "./scratch/static analysis-dxgkrnl28000")   # syms_<module>.tsv: "<rva hex>\t<F|D>\t<name>" from the matching public PDB
CACHE = os.environ.get("EL2CRASH_CACHE", "/tmp/el2crash-cache.json")
HERE = os.path.dirname(os.path.abspath(__file__))
END = "\x01END\n"


class GuestFault(Exception):
    pass


def Mon():
    """The monitor session for EL2CRASH_LINK (oblink | kis)."""
    link = os.environ.get("EL2CRASH_LINK", "kis")
    if link == "oblink":
        return OblinkMon()
    if link == "kis":
        return KisMon()
    raise SystemExit("EL2CRASH_LINK must be oblink or kis, not %r" % link)


WR = re.compile(r"\s*wr(8|16|32|64)\b")


class OblinkMon:
    """Monitor commands through oblinkd. cmd() returns the reply text also for an E01 reply (the clamp's `range is not DRAM` and `fault ESR` are answers
    this tool reads); transport trouble raises: ConnectionError (link down or daemon gone) or TimeoutError (no MON_END in `timeout` s, tried twice)."""
    timeout = 20.0

    def __init__(self, hostport=None):
        sys.path.insert(0, os.path.join(HERE, "..", "oblink"))
        from oblink.client import Oblink
        if hostport:
            host, _, port = hostport.rpartition(":")
            self.c = Oblink(host or "127.0.0.1", int(port))
        else:
            self.c = Oblink()
        self.n = 0
        self.t = 0.0

    def cmd(self, c, retry=False):
        assert not WR.match(c), "write commands are not allowed"
        t0 = time.time()
        try:
            text, st = self.c.mon_status(c, self.timeout)
        except TimeoutError:
            if retry:
                raise
            return self.cmd(c, True)
        if st == 0x10:
            raise RuntimeError("monitor busy: %s" % c)
        self.n += 1
        self.t += time.time() - t0
        return text.rstrip("\n")

    def close(self):
        self.c.close()


class KisMon:
    """One persistent monitor session on the M1."""

    def __init__(self):
        self.p = None
        self.n = 0
        self.t = 0.0

    def open(self):
        if self.p:
            return
        subprocess.run(["scp", "-q", os.path.join(HERE, "fbmb.py"), M1 + ":/tmp/fbmb.py"], check=True)
        self.p = subprocess.Popen(["ssh", M1, "python3 /tmp/fbmb.py"], stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE, text=True, bufsize=1)

    def cmd(self, c, retry=False):
        assert not WR.match(c), "write commands are not allowed"
        self.open()
        t0 = time.time()
        self.p.stdin.write(c + "\n"); self.p.stdin.flush()
        buf = ""
        while not buf.endswith(END):
            line = self.p.stdout.readline()
            if not line:
                raise RuntimeError("monitor session closed: " + buf[:200])
            buf += line
        self.n += 1; self.t += time.time() - t0
        r = buf[:-len(END)].rstrip("\n")
        if "@@TIMEOUT" in r and not retry:
            return self.cmd(c, True)
        return r

    def close(self):
        if self.p:
            try:
                self.p.stdin.close(); self.p.wait(timeout=10)
            except Exception:
                self.p.kill()
            self.p = None


class Guest:
    def __init__(self, mon, vcpu=0):
        self.m = mon
        self.vcpu = vcpu
        self.pcache = {}
        self.qcache = {}
        self.dram = None
        self.ttbr1 = self.tcr = None

    # ---- DRAM ranges (the monitor's own clamp, bisected once) ----
    def is_dram(self, pa):
        return "range is not DRAM" not in self.m.cmd("crc32 0x%x 8" % (pa & ~7))

    def find_dram(self):
        base = 0x10000000000
        if not self.is_dram(base):
            raise GuestFault("DRAM base guess 0x%x is not DRAM" % base)
        ba = self.m.cmd("bootargs")
        ms = int(re.search(r"mem_size: (0x[0-9a-f]+)", ba).group(1), 16)
        lo, hi = base, base + ms + (1 << 33)          # lo is DRAM, hi must not be
        if self.is_dram(hi):
            raise GuestFault("DRAM end guess is still DRAM")
        while hi - lo > 0x1000:
            mid = ((lo + hi) // 2) & ~0xfff
            if mid == lo:
                break
            if self.is_dram(mid): lo = mid
            else: hi = mid
        self.dram = [(base, DBG_BASE), (DBG_BASE + DBG_SIZE, lo + 0x1000)]
        return self.dram

    def in_dram(self, pa):
        if self.dram is None:
            self.find_dram()
        return any(a <= pa < b for a, b in self.dram)

    # ---- physical reads ----
    def rdpa(self, pa):
        pa &= ~7
        if pa in self.qcache:
            return self.qcache[pa]
        if not self.in_dram(pa):
            raise GuestFault("physical 0x%x is outside DRAM: refused" % pa)
        r = self.m.cmd("rd64 0x%x" % pa)
        mm = re.match(r"0x([0-9a-f]{16})$", r.strip())
        if not mm:
            raise GuestFault("rd64 0x%x: %r" % (pa, r))
        v = int(mm.group(1), 16)
        self.qcache[pa] = v
        return v

    # ---- vCPU state ----
    def regs(self, vcpu=None):
        v = self.vcpu if vcpu is None else vcpu
        t = self.m.cmd("el2regs %d" % v)
        g = re.search(r"vcpu%d guest: (.*)" % v, t)
        d = dict(re.findall(r"(\w+)=(0x[0-9a-f]+)", g.group(1)))
        return {k: int(x, 16) for k, x in d.items()}, t

    def load_tt(self, vcpu=None):
        r, _ = self.regs(vcpu)
        self.ttbr1, self.tcr = r["ttbr1"], r["tcr"]
        return r

    # ---- stage-1 walk (4 KB granule, TTBR1) ----
    def va2pa(self, va):
        if self.ttbr1 is None:
            self.load_tt()
        pg = va & ~0xfff
        if pg in self.pcache:
            return self.pcache[pg] | (va & 0xfff)
        if (va >> 48) != 0xffff:
            raise GuestFault("va 0x%x is not in the TTBR1 half" % va)
        t1sz = (self.tcr >> 16) & 0x3f
        top = 64 - t1sz                                 # VA bits used
        start = 0 if top > 39 else (1 if top > 30 else 2)
        shifts = {0: 39, 1: 30, 2: 21, 3: 12}
        lvl = start
        # the start table holds 2^(top-shift) entries (8 bytes each): its base is aligned to that size (at least 64 bytes)
        tsz = 3 + (top - shifts[start])
        table = self.ttbr1 & 0x0000ffffffffffff & ~((1 << max(tsz, 6)) - 1)
        while True:
            sh = shifts[lvl]
            if lvl == start:
                idx = (va >> sh) & ((1 << (top - sh)) - 1)
            else:
                idx = (va >> sh) & 0x1ff
            d = self.rdpa(table + idx * 8)
            if not d & 1:
                raise GuestFault("va 0x%x: invalid descriptor 0x%x at level %d" % (va, d, lvl))
            if lvl == 3:
                if not d & 2:
                    raise GuestFault("va 0x%x: reserved L3 descriptor 0x%x" % (va, d))
                pa = d & 0x0000fffffffff000
                break
            if d & 2:
                table = d & 0x0000fffffffff000
                lvl += 1
                continue
            if lvl == 0:
                raise GuestFault("va 0x%x: L0 block descriptor 0x%x" % (va, d))
            blk = (1 << sh) - 1
            pa = (d & 0x0000ffffffffe000 & ~blk) | (va & blk & ~0xfff)
            break
        if not self.in_dram(pa):
            raise GuestFault("va 0x%x -> pa 0x%x outside DRAM: refused" % (va, pa))
        self.pcache[pg] = pa
        return pa | (va & 0xfff)

    def rdva(self, va, n):
        out = b""
        a = va & ~7
        end = va + n
        while a < end:
            pa = self.va2pa(a)
            out += struct.pack("<Q", self.rdpa(pa))
            a += 8
        s = va - (va & ~7)
        return out[s:s + n]

    def q(self, va):
        return struct.unpack("<Q", self.rdva(va, 8))[0]

    def try_q(self, va):
        try:
            return self.q(va)
        except GuestFault:
            return None


# ---------------- modules ----------------
class Mod:
    def __init__(self, name, base, size, path=""):
        self.name, self.base, self.size, self.path = name, base, size, path
        self._pe = None
        self._syms = None
        self._pdata = None

    def local(self):
        if self._pe is None:
            f = os.path.join(BIN, self.name)
            if not os.path.exists(f):
                f = os.path.join(BIN, self.name.lower())
            if os.path.exists(f):
                import pefile
                self._pe = pefile.PE(f, fast_load=False)
            else:
                self._pe = False
            if self._pe:
                syms = []
                if hasattr(self._pe, "DIRECTORY_ENTRY_EXPORT"):
                    for e in self._pe.DIRECTORY_ENTRY_EXPORT.symbols:
                        syms.append((e.address, e.name.decode() if e.name else "#%d" % e.ordinal))
                syms.sort()
                self._syms = syms
                self._syms_k = [a for a, _ in syms]
                pd = []
                for sec in self._pe.sections:
                    if sec.Name.rstrip(b"\0") == b".pdata":
                        data = sec.get_data()
                        for i in range(0, len(data) - 7, 8):
                            b, u = struct.unpack_from("<II", data, i)
                            if b: pd.append(b)
                pd.sort()
                self._pdata = pd
        return self._pe

    def pdb(self, rva):
        """nearest preceding public symbol from syms_<module>.tsv (only valid when the PDB GUID matches the image)."""
        if not hasattr(self, "_pdb"):
            self._pdb = None
            f = os.path.join(SYMS, "syms_%s.tsv" % os.path.splitext(self.name.lower())[0])
            if os.path.exists(f):
                rows = []
                for l in open(f, errors="replace"):
                    p = l.rstrip("\n").split("\t")
                    if len(p) == 3 and p[1] == "F":
                        try: rows.append((int(p[0], 16), p[2]))
                        except ValueError: pass
                rows.sort()
                self._pdb = ([a for a, _ in rows], rows)
        if not self._pdb:
            return None
        i = bisect.bisect_right(self._pdb[0], rva) - 1
        if i < 0 or rva - self._pdb[1][i][0] > 0x4000:
            return None
        nm = self._pdb[1][i][1]
        if nm.startswith("?"):
            try:
                nm = subprocess.run(["llvm-undname"], input=nm + "\n", capture_output=True, text=True).stdout.strip().splitlines()[-1] or nm
            except Exception:
                pass
        return "%s+0x%x" % (nm, rva - self._pdb[1][i][0])

    def describe(self, rva):
        s = "%s+0x%x" % (self.name, rva)
        pd = self.pdb(rva)
        if pd:
            return s + " [" + pd + "]"
        if self.local():
            extra = []
            if self._pdata:
                i = bisect.bisect_right(self._pdata, rva) - 1
                if i >= 0 and rva - self._pdata[i] < 0x20000:
                    extra.append("func 0x%x+0x%x" % (self._pdata[i], rva - self._pdata[i]))
            if self._syms:
                i = bisect.bisect_right(self._syms_k, rva) - 1
                if i >= 0 and rva - self._syms[i][0] < 0x10000:
                    extra.append("%s+0x%x" % (self._syms[i][1], rva - self._syms[i][0]))
            if extra:
                s += " (" + ", ".join(extra) + ")"
        return s


class Modules:
    def __init__(self, g):
        self.g = g
        self.list = []
        self.nt = None

    def find_nt(self, hint):
        g = self.g
        a = hint & ~0xffff
        for i in range(0x400):                      # 64 MB at 64 KB steps
            va = a - i * 0x10000
            w = g.try_q(va)
            if w is not None and (w & 0xffff) == 0x5a4d:
                lfa = (w >> 32) & 0xffffffff
                try:
                    sig = struct.unpack("<I", g.rdva(va + (struct.unpack("<I", g.rdva(va + 0x3c, 4))[0]), 4))[0]
                except GuestFault:
                    continue
                if sig == 0x4550:
                    return va
        raise GuestFault("no MZ/PE found below 0x%x" % hint)

    def export(self, base, name):
        g = self.g
        pe = struct.unpack("<I", g.rdva(base + 0x3c, 4))[0]
        hdr = g.rdva(base + pe, 0x108)
        magic = struct.unpack_from("<H", hdr, 0x18)[0]
        assert magic == 0x20b
        erva, esz = struct.unpack_from("<II", hdr, 0x18 + 0x70)
        ed = g.rdva(base + erva, 0x28)
        nfun, nnames, afun, anames, aord = struct.unpack_from("<IIIII", ed, 0x14)
        lo, hi = 0, nnames - 1
        while lo <= hi:
            mid = (lo + hi) // 2
            nrva = struct.unpack("<I", g.rdva(base + anames + 4 * mid, 4))[0]
            nm = g.rdva(base + nrva, len(name) + 1)
            want = name.encode() + b"\0"
            if nm == want:
                ordn = struct.unpack("<H", g.rdva(base + aord + 2 * mid, 2))[0]
                return struct.unpack("<I", g.rdva(base + afun + 4 * ordn, 4))[0]
            if nm < want: lo = mid + 1
            else: hi = mid - 1
        raise GuestFault("export %s not found" % name)

    def load(self, hint, use_cache=True):
        g = self.g
        if use_cache and os.path.exists(CACHE):
            try:
                c = json.load(open(CACHE))
                self.nt = c["nt"]
                w = g.try_q(self.nt)
                if w is not None and (w & 0xffff) == 0x5a4d and c.get("ttbr1") == g.ttbr1:
                    self.list = [Mod(m[0], m[1], m[2], m[3]) for m in c["mods"]]
                    return self.list
            except Exception:
                pass
        self.nt = self.find_nt(hint)
        head = self.export(self.nt, "PsLoadedModuleList")
        lh = self.nt + head
        out = []
        e = g.q(lh)
        n = 0
        while e != lh and n < 2000:
            try:
                raw = g.rdva(e, 0x68)
                base, ep, size = struct.unpack_from("<QQI", raw, 0x30)
                nl, nm, nb = struct.unpack_from("<HHxxxxQ", raw, 0x58)
                fl, fm, fb = struct.unpack_from("<HHxxxxQ", raw, 0x48)
                name = g.rdva(nb, nl).decode("utf-16le") if nl and nl < 512 else "?"
                path = g.rdva(fb, fl).decode("utf-16le") if fl and fl < 1024 else ""
                out.append(Mod(name, base, size, path))
            except GuestFault as ex:
                out.append(Mod("<unreadable entry 0x%x: %s>" % (e, ex), 0, 0))
            nxt = g.try_q(e)
            if nxt is None:
                break
            e = nxt
            n += 1
        self.list = out
        json.dump({"nt": self.nt, "ttbr1": g.ttbr1, "mods": [[m.name, m.base, m.size, m.path] for m in out]},
                  open(CACHE, "w"))
        return out

    def find(self, va):
        for m in self.list:
            if m.base and m.base <= va < m.base + m.size:
                return m
        return None

    def sym(self, va):
        m = self.find(va)
        if not m:
            return None
        return m.describe(va - m.base)


# ---------------- CONTEXT ----------------
CTX_SIZE = 0x390


def decode_ctx(raw):
    d = {"ContextFlags": struct.unpack_from("<I", raw, 0)[0], "Cpsr": struct.unpack_from("<I", raw, 4)[0]}
    for i in range(29):
        d["X%d" % i] = struct.unpack_from("<Q", raw, 8 + 8 * i)[0]
    d["Fp"], d["Lr"], d["Sp"], d["Pc"] = struct.unpack_from("<QQQQ", raw, 0xf0)
    d["Fpcr"], d["Fpsr"] = struct.unpack_from("<II", raw, 0x310)
    return d


def fmtv(mods, v):
    s = mods.sym(v) if mods else None
    return "0x%016x%s" % (v, "  " + s if s else "")


def cmd_regs(args, g, mods):
    for v in ([args.vcpu] if args.vcpu is not None else [0]):
        r, t = g.regs(v)
        print(t)


def cmd_va2pa(args, g, mods):
    va = int(args.va, 0)
    print("va 0x%x -> pa 0x%x" % (va, g.va2pa(va)))


def cmd_rdva(args, g, mods):
    va, n = int(args.va, 0), int(args.n, 0)
    data = g.rdva(va, n)
    for i in range(0, n, 16):
        ch = data[i:i + 16]
        print("%016x  %-47s  %s" % (va + i, " ".join("%02x" % b for b in ch),
                                    "".join(chr(b) if 32 <= b < 127 else "." for b in ch)))


def load_mods(g, use_cache=True):
    r = g.load_tt()
    m = Modules(g)
    m.load(r["pc"], use_cache)
    return m


def cmd_modules(args, g, mods):
    for m in mods.list:
        print("0x%016x %8x %s" % (m.base, m.size, m.name))
    print("%d modules, nt 0x%x" % (len(mods.list), mods.nt))


def cmd_sym(args, g, mods):
    va = int(args.va, 0)
    print("0x%x %s" % (va, mods.sym(va) or "no module"))


def cmd_bugcheck(args, g, mods):
    """KiBugCheckData (ntoskrnl export: code, p1..p4) of the frozen guest. Exit 2 = a bugcheck is recorded, 0 = none."""
    rva = mods.export(mods.nt, "KiBugCheckData")
    w = struct.unpack("<5Q", g.rdva(mods.nt + rva, 40))
    if w[0]:
        print("BUGCHECK 0x%x 0x%x 0x%x 0x%x 0x%x" % w)
        sys.exit(2)
    print("no bugcheck recorded (KiBugCheckData code 0)")


def print_ctx(g, mods, p3, p2=None, out=print):
    raw = g.rdva(p3, CTX_SIZE)
    c = decode_ctx(raw)
    out("CONTEXT @ 0x%x: flags 0x%x cpsr 0x%x (EL%d)" % (p3, c["ContextFlags"], c["Cpsr"], (c["Cpsr"] >> 2) & 3))
    out("  Pc  " + fmtv(mods, c["Pc"]))
    out("  Lr  " + fmtv(mods, c["Lr"]))
    out("  Sp  0x%016x" % c["Sp"])
    out("  Fp  " + fmtv(mods, c["Fp"]))
    if p2 is not None:
        out("  p2 == Pc: %s; p2 - p3 = 0x%x; Lr == Pc: %s" % (p2 == c["Pc"], p2 - p3, c["Lr"] == c["Pc"]))
    for i in range(29):
        out("  X%-2d " % i + fmtv(mods, c["X%d" % i]))
    return c


def print_exrec(g, mods, p2, pc, out=print):
    """EXCEPTION_RECORD64 at p2 (for 0x3B on this build p2 is the record's address, NOT the faulting pc)."""
    raw = g.rdva(p2, 0x98)
    code, flags, nxt, addr, np_ = struct.unpack_from("<IIQQI", raw, 0)
    prm = struct.unpack_from("<15Q", raw, 0x20)
    out("EXCEPTION_RECORD @ 0x%x: code 0x%x flags 0x%x next 0x%x" % (p2, code, flags, nxt))
    out("  ExceptionAddress " + fmtv(mods, addr) + ("   (== CONTEXT.Pc)" if addr == pc else "   (!= CONTEXT.Pc)"))
    out("  NumberParameters %d: %s" % (np_, " ".join("0x%x" % p for p in prm[:np_ % 16])))
    return code, addr, prm[:np_]


def fp_chain(g, mods, fp, sp, out=print, maxn=16):
    out("Fp chain from 0x%x (frame record = [prev fp, return address]):" % fp)
    n = 0
    prev = sp - 1
    while n < maxn:
        if fp & 0xf or fp <= prev or fp - sp > 0x100000:
            out("  stop: fp 0x%x" % fp); break
        try:
            nfp, lr = struct.unpack("<QQ", g.rdva(fp, 16))
        except GuestFault as e:
            out("  stop at 0x%x: %s" % (fp, e)); break
        out("  [%d] fp 0x%x  lr " % (n, fp) + fmtv(mods, lr))
        prev = fp; fp = nfp; n += 1
        if not fp:
            break


def stack_scan(g, mods, sp, nbytes, out=print):
    out("raw scan of %d bytes from sp 0x%x: qwords that fall inside a module image" % (nbytes, sp))
    data = b""
    while len(data) < nbytes:                     # read page-wise, stop at the end of the mapped stack
        a = sp + len(data)
        n = min(0x1000 - (a & 0xfff), nbytes - len(data))
        try:
            data += g.rdva(a, n)
        except GuestFault as e:
            out("  stack mapping ends at 0x%x (%s)" % (a, e)); break
    nbytes = len(data)
    hits = 0
    for i in range(0, nbytes, 8):
        v = struct.unpack_from("<Q", data, i)[0]
        s = mods.sym(v) if (v >> 47) == 0x1ffff else None
        if s:
            out("  sp+0x%04x [0x%x] = 0x%x  %s" % (i, sp + i, v, s)); hits += 1
    out("  %d hits" % hits)
    return data


def cmd_ctx(args, g, mods):
    c = print_ctx(g, mods, int(args.p3, 0))
    fp_chain(g, mods, c["Fp"], c["Sp"])


def cmd_stack(args, g, mods):
    sp = int(args.sp, 0)
    n = int(args.n, 0) if args.n else 0x400
    fp = g.q(sp) if False else None
    stack_scan(g, mods, sp, n)


def parse_bugcheck(text):
    last = None
    for l in text.splitlines():
        m = re.search(r"BUGCHECK (0x[0-9a-f]+) p1 (0x[0-9a-f]+) p2 (0x[0-9a-f]+) p3 (0x[0-9a-f]+) p4 (0x[0-9a-f]+)", l)
        if m:
            last = [int(x, 16) for x in m.groups()]
    return last


def cmd_crash(args, g, mons):
    od = args.out
    os.makedirs(od, exist_ok=True)

    def save(name, text):
        open(os.path.join(od, name), "w").write(text + "\n")
    t0 = time.time()
    agx = g.m.cmd("hwprobe agxlog"); save("agxlog.txt", agx)
    save("el2brk.txt", g.m.cmd("el2brk"))
    save("el2cpus.txt", g.m.cmd("el2cpus"))
    regs = "\n".join(g.m.cmd("el2regs %d" % v) for v in range(0, 17)); save("el2regs.txt", regs)
    save("bootargs.txt", g.m.cmd("bootargs"))
    bc = parse_bugcheck(agx)
    log = []

    def out(s=""):
        print(s); log.append(s)
    if not bc:
        out("no BUGCHECK line in agxlog; saved the monitor state only")
        save("crash.txt", "\n".join(log)); return
    code, p1, p2, p3, p4 = bc
    out("BUGCHECK 0x%x p1 0x%x p2 0x%x p3 0x%x p4 0x%x" % (code, p1, p2, p3, p4))
    g.dram = None
    ok = False
    for v in range(0, 17):
        try:
            g.load_tt(v); g.va2pa(p3); ok = True; out("TTBR1 from vcpu%d: 0x%x TCR 0x%x" % (v, g.ttbr1, g.tcr)); break
        except GuestFault as e:
            out("vcpu%d: %s" % (v, e)); g.pcache.clear()
    if not ok:
        save("crash.txt", "\n".join(log)); return
    pc_hint = None
    for ln in regs.splitlines():
        m = re.search(r"guest: pc=(0x[0-9a-f]+)", ln)
        if m and int(m.group(1), 16) >> 47:
            pc_hint = int(m.group(1), 16); break
    mods = Modules(g)
    try:
        mods.load(pc_hint, use_cache=True)
        mt = "\n".join("0x%016x %8x %s" % (m.base, m.size, m.name) for m in mods.list)
        save("modules.txt", mt + "\n%d modules, nt 0x%x" % (len(mods.list), mods.nt))
        out("modules: %d, nt 0x%x" % (len(mods.list), mods.nt))
    except GuestFault as e:
        out("module list failed: %s" % e)
    try:
        c = print_ctx(g, mods, p3, p2, out)
        try:
            print_exrec(g, mods, p2, c["Pc"], out)
        except GuestFault as e:
            out("EXCEPTION_RECORD at p2 unreadable: %s" % e)
        open(os.path.join(od, "context.bin"), "wb").write(g.rdva(p3, CTX_SIZE))
        fp_chain(g, mods, c["Fp"], c["Sp"], out)
        try:
            sd = stack_scan(g, mods, c["Sp"], 0x2000, out)
            open(os.path.join(od, "stack-8k.bin"), "wb").write(sd)
        except GuestFault as e:
            out("stack read failed: %s" % e)
        # the code at Pc (a stack address): what bytes are there, and the 64 bytes below p2
        try:
            raw = g.rdva(c["Pc"] & ~0xf, 0x40)
            out("bytes at Pc&~0xf: " + raw.hex())
        except GuestFault as e:
            out("Pc not readable: %s" % e)
        out("instruction before Lr (the call site):")
        lr = c["Lr"]
        m = mods.find(lr)
        if m:
            try:
                raw = g.rdva(lr - 8, 8)
                out("  [Lr-8..Lr] = " + raw.hex() + "  (Lr-4 word 0x%08x)" % struct.unpack_from("<I", raw, 4)[0])
            except GuestFault as e:
                out("  unreadable: %s" % e)
    except GuestFault as e:
        out("CONTEXT read failed: %s" % e)
    out("done: %d monitor commands, %.1f s" % (g.m.n, time.time() - t0))
    save("crash.txt", "\n".join(log))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--vcpu", type=int, default=0)
    ap.add_argument("--fresh", action="store_true", help="ignore the module cache")
    sub = ap.add_subparsers(dest="c", required=True)
    sub.add_parser("regs")
    s = sub.add_parser("va2pa"); s.add_argument("va")
    s = sub.add_parser("rdva"); s.add_argument("va"); s.add_argument("n")
    sub.add_parser("modules")
    s = sub.add_parser("sym"); s.add_argument("va")
    s = sub.add_parser("ctx"); s.add_argument("p3")
    s = sub.add_parser("stack"); s.add_argument("sp"); s.add_argument("n", nargs="?")
    s = sub.add_parser("crash"); s.add_argument("--out", default="./scratch/h-artifacts/m2/el2crash/repro1")
    s = sub.add_parser("dram")
    sub.add_parser("bugcheck", help="print the bugcheck code + params (exit 2) or 'no bugcheck' (exit 0)")
    args = ap.parse_args()
    mon = Mon()
    g = Guest(mon, args.vcpu)
    try:
        if args.c == "regs":
            cmd_regs(args, g, None); return
        if args.c == "dram":
            print([(hex(a), hex(b)) for a, b in g.find_dram()]); return
        if args.c == "crash":
            cmd_crash(args, g, None); return
        g.load_tt()
        if args.c == "va2pa":
            cmd_va2pa(args, g, None); return
        if args.c == "rdva":
            cmd_rdva(args, g, None); return
        mods = load_mods(g, not args.fresh)
        {"modules": cmd_modules, "sym": cmd_sym, "ctx": cmd_ctx, "stack": cmd_stack, "bugcheck": cmd_bugcheck}[args.c](args, g, mods)
    finally:
        sys.stderr.write("[%d monitor commands, %.1f ms avg]\n" % (mon.n, 1000 * mon.t / max(mon.n, 1)))
        mon.close()


if __name__ == "__main__":
    main()
