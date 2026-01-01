#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""validate.py: read-only check of el2crash on the live guest.
1. translate vCPU0's pc, read the instruction + its page, compare with the ntoskrnl.exe pulled from the guest at that RVA;
2. compare pages of dxgkrnl.sys / win32kbase.sys / agxkmd.sys text with local copies;
3. module list names vs the guest's own list (guest_drivers.txt: Win32_SystemDriver names, one per line);
4. read speed."""
import sys, os, struct, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import el2crash as E
import pefile

mon = E.Mon(); g = E.Guest(mon)
r = g.load_tt()
mods = E.Modules(g); mods.load(r["pc"], use_cache=True)
print("pc 0x%x -> pa 0x%x" % (r["pc"], g.va2pa(r["pc"])))
insn = struct.unpack("<I", g.rdva(r["pc"], 4))[0]
print("instruction at pc: 0x%08x%s" % (insn, " (WFI)" if insn == 0xd503207f else ""))

UNEXPL = []
def cmp_page(modname, rva):
    m = next(m for m in mods.list if m.name.lower() == modname.lower())
    pe = pefile.PE(os.path.join(E.BIN, modname), fast_load=True)
    pg = rva & ~0xfff
    live = g.rdva(m.base + pg, 0x1000)
    off = pe.get_offset_from_rva(pg)
    loc = open(os.path.join(E.BIN, modname), "rb").read()[off:off + 0x1000]
    words = [(live[i:i + 4], loc[i:i + 4]) for i in range(0, 0x1000, 4) if live[i:i + 4] != loc[i:i + 4]]
    def reloc_class(w):                      # BL / B (imm26), ADRP (immlo, immhi), ADD/LDR imm12 of a page-relative pair
        x = struct.unpack("<I", w)[0]
        return (x >> 26) in (0x25, 0x05) or (x & 0x9f000000) == 0x90000000
    def patched(a, b):                       # live a, file b: BL/B/ADRP both, or file blr/ldr/adrp/br -> live bl/b/nop (import optimisation)
        la, lb = struct.unpack("<I", a)[0], struct.unpack("<I", b)[0]
        if reloc_class(a) and reloc_class(b): return True
        return (lb & 0xfffffc1f) == 0xd63f0000 and (la >> 26) in (0x25, 0x05) or \
               la == 0xd503201f and ((lb & 0xbf000000) == 0x18000000 or (lb & 0xffc00000) == 0xf9400000 or (lb & 0x9f000000) == 0x90000000) or \
               (lb & 0xfffffc1f) == 0xd61f0000 and (la >> 26) in (0x25, 0x05)
    patch = sum(1 for a, b in words if patched(a, b))
    for a, b in words:
        if not patched(a, b): UNEXPL.append((modname, a.hex(), b.hex()))
    print("%-14s base 0x%x rva 0x%x: %d / 1024 words differ, %d of them BL/B/ADRP (boot-time import / relocation patching), %d unexplained"
          % (modname, m.base, pg, len(words), patch, len(words) - patch))
    return len(words) - patch
nt = next(m for m in mods.list if m.name == "ntoskrnl.exe")
t0 = time.time(); n0 = mon.n
d = cmp_page("ntoskrnl.exe", r["pc"] - nt.base)
dt = time.time() - t0
print("4 KB page = %d reads in %.2f s (%.1f ms / read)" % (mon.n - n0, dt, 1000 * dt / max(mon.n - n0, 1)))
print("pc symbol:", mods.sym(r["pc"]))
for mn in ("dxgkrnl.sys", "win32kbase.sys", "dxgmms2.sys"):
    m = next(m for m in mods.list if m.name.lower() == mn)
    pe = pefile.PE(os.path.join(E.BIN, mn), fast_load=True)
    text = [s for s in pe.sections if s.Name.startswith(b".text")][0]
    cmp_page(mn, text.VirtualAddress + 0x5000)
print('unexplained words (live, file):', UNEXPL[:16])
if os.path.exists(sys.argv[1] if len(sys.argv) > 1 else "x"):
    guest = {l.strip().lower() for l in open(sys.argv[1]) if l.strip()}
    live = {m.name.lower() for m in mods.list}
    gsys = {n for n in guest if n.endswith(".sys")}
    lsys = {n for n in live if n.endswith(".sys")}
    print("guest list: %d names (.sys %d); live walk: %d modules (.sys %d)" % (len(guest), len(gsys), len(live), len(lsys)))
    print("in walk, not in guest .sys list:", sorted(lsys - gsys)[:30])
    print("in guest .sys list, not in walk:", sorted(gsys - lsys)[:60])
mon.close()
