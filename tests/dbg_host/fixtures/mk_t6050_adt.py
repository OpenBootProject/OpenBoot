#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Trim a full M5 Pro runtime ADT to the nodes devlayout reads (no per-unit identifiers) and write the fixture.
usage: mk_t6050_adt.py <full openboot-adt.bin> <out t6050_adt_min.bin>
Source of the committed fixture: the unedited runtime ADT of raw EL2 OpenBoot on Mac17,8 / J716s / T6050,
SHA-256 d8c6055388bfc63278984c235979ed343933b038c6e03bbe156ba40ad51d0fff.
Kept: /chosen {name chip-id board-id dram-base dram-size} + /chosen/carveout-memory-map (all, addresses only),
/arm-io {name #address-cells #size-cells ranges} + /arm-io/aic (the aic-* and reg properties), /cpus + cpuN (topology)."""
import struct, sys

def parse(b, off=0):
    np_, nc = struct.unpack_from('<II', b, off); off += 8
    props = []
    for _ in range(np_):
        name = b[off:off+32].split(b'\0')[0].decode()
        sz = struct.unpack_from('<I', b, off+32)[0]; n = sz & 0x7fffffff
        props.append((name, sz, b[off+36:off+36+n])); off += 36 + (n+3)//4*4
    ch = []
    for _ in range(nc):
        c, off = parse(b, off); ch.append(c)
    return (props, ch), off

def emit(node, keep=None, kids=None):
    props, ch = node
    out = bytearray()
    sel = [p for p in props if keep is None or keep(p[0])]
    sel_ch = [c for c in ch if kids is None or kids(c)]
    out += struct.pack('<II', len(sel), len(sel_ch))
    for name, sz, val in sel:
        out += name.encode().ljust(32, b'\0') + struct.pack('<I', sz) + val + b'\0' * ((-len(val)) % 4)
    return out, sel_ch

def nm(n):
    for p in n[0]:
        if p[0] == 'name':
            return p[2].rstrip(b'\0').decode()

def build(node, rule):
    """rule(node, depth path) -> (keep, kids, childrule)"""
    keep, kids, sub = rule
    out, sel_ch = emit(node, keep, kids)
    for c in sel_ch:
        out += build(c, sub(nm(c)))
    return bytes(out)

ALL = (None, None, lambda n: ALL)
CHOSEN = (lambda p: p in ('name', 'chip-id', 'board-id', 'dram-base', 'dram-size'),
          lambda c: nm(c) == 'carveout-memory-map', lambda n: ALL)
AIC = (lambda p: p in ('name', 'reg', '#main-cpus') or p.startswith('aic-'), lambda c: False, lambda n: ALL)
ARMIO = (lambda p: p in ('name', '#address-cells', '#size-cells', 'ranges'), lambda c: nm(c) == 'aic', lambda n: AIC)
CPU = (lambda p: p in ('name', 'reg', 'cluster-id', 'cluster-core-id', 'interrupts', 'cluster-type'), lambda c: False, lambda n: ALL)
CPUS = (lambda p: p in ('name', '#address-cells', '#size-cells', 'max_cpus', 'cpu-cluster-count'), None, lambda n: CPU)
ROOT = (lambda p: p == 'name', lambda c: nm(c) in ('chosen', 'arm-io', 'cpus'),
        lambda n: {'chosen': CHOSEN, 'arm-io': ARMIO, 'cpus': CPUS}[n])

if __name__ == '__main__':
    root, _ = parse(open(sys.argv[1], 'rb').read())
    open(sys.argv[2], 'wb').write(build(root, ROOT))
