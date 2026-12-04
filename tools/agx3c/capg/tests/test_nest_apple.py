#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""CAPTURE-G-COMPILER.md section 18: control-flow nest amounts (AGX3C_NEST_APPLE).
 1. the csnest kernels of win/apps/d3d12tri/scenes (csnest_if4 / csnest_loop2 / csnest_mix: the containers of scene_shaders.h; s21_oracle kernels: local dxc -Od) compile with the flag on, and with it off where the depth numbering
    accepts the shape (if4), and every program gives the exact expected words in tools/agx3c/interp (counter model of the execution mask; the stack model as well for the flag-off program);
 2. every control-flow instruction of the flag-on programs has the bytes of an instruction of Apple's programs of the same kernels (oracle, tests/s21_oracle/*.dis), flag register aside;
 3. the op593 forms the compiler can emit (#3 .. #8) decode with Apple's decoder as op593 with that amount.
Env: AGX3COV (the native build's agx3cov), DXC.  Exit 0 = all pass."""
import os, re, subprocess, sys
H = os.path.dirname(os.path.abspath(__file__)); ROOT = os.path.abspath(os.path.join(H, '..', '..', '..', '..'))
sys.path.insert(0, ROOT)
from tools.agx3c.interp import ktab, runner, textasm
DXC = os.environ.get('DXC', './scratch/agxdxil-build/dl-dxc/bin/dxc')
COV = os.environ.get('AGX3COV', './scratch/agx-c21-build/native/agx3cov')
PY = './scratch/agxmetal-g17x/emu/uv/bin/python'
W = os.environ.get('CT_DIR', '/tmp/scratch/nest_apple')
os.makedirs(W, exist_ok=True)
M = 0xffffffff
SCN = os.path.join(ROOT, 'win', 'apps', 'd3d12tri', 'scenes')
NWORDS, PAD, SENT, ADD = 1280, 16, 0xdeadbeef, 0x1000       # the scenes' buffer: 5 x 256 words + 16 sentinels; root constants (add, scale) = (0x1000, 3)
CF = (602, 603, 597, 595, 598, 599, 593, 478, 482)


def want(kind):
    """the CPU reference of the scenes (d3d12scenes.cpp cs_nest_want): NWORDS + PAD words"""
    o = [SENT] * (NWORDS + PAD)
    for i in range(256):
        u = (i * 0x9e3779b1 & M) ^ ADD
        if kind == 'if4':
            c = e = 0
            if u & 0x10000:
                c |= 1; o[256 + i] = c
                if u & 0x20000:
                    c |= 2; o[512 + i] = c
                    if u & 0x40000:
                        c |= 4; o[768 + i] = c
                        if u & 0x80000: c |= 8; o[1024 + i] = c
                        else: e = 4; o[1024 + i] = c | 0x100
                    else: e = 3; o[768 + i] = c | 0x100
                else: e = 2; o[512 + i] = c | 0x100
            else: e = 1; o[256 + i] = c | 0x100
            o[i] = c | e << 4 | 0x80000000
        elif kind == 'loop2':
            n, m, la, lb = (u >> 28) + 1, ((u >> 24) & 7) + 1, (u & 0xff) + 16, ((u >> 8) & 0x3f) + 8
            acc = ti = tj = 0
            for a in range(n):
                if acc > la: break
                ti += 1
                for j in range(m):
                    if (acc & 0x3f) > lb: break
                    acc = (acc + a * 3 + j + 1) & M; tj += 1
                    o[256 + i] = j | a << 8
            o[i] = ((acc & 0xffff) | ti << 16 | tj << 20 | 0x80000000) & M
        elif kind == 'break_in_if':
            n, lim = (u >> 27) + 1, (u & 0x1ff) + 32
            acc = t = 0
            for a in range(n):
                t += 1
                if (u >> a) & 1:
                    acc = (acc + a * 5 + 3) & M; o[256 + i] = acc
                    if acc > lim: o[768 + i] = acc | 0x10000; break
                else:
                    acc ^= a + 1; o[512 + i] = acc
            o[i] = (acc & 0xffff) | t << 16 | 0x80000000
        elif kind == 'loop3':
            acc = 0
            if u & 1:
                for a in range((u >> 29) + 1):
                    if acc > (u & 0xfff): break
                    for j in range(((u >> 26) & 7) + 1):
                        if (acc & 0xff) > ((u >> 8) & 0xff): break
                        for k in range(((u >> 23) & 7) + 1):
                            if (acc & 0x3f) == 17: break
                            acc = (acc + a * 7 + j * 3 + k + 1) & M; o[256 + i] = acc
            o[i] = acc
        else:
            n, lim = (u >> 27) + 1, (u & 0x1ff) + 32
            acc = t = nt = 0
            for a in range(n):
                th = (u >> a) & 1
                if th:
                    acc = (acc + a * 5 + 3) & M; o[256 + i] = acc
                    if acc > lim: o[768 + i] = acc | 0x10000; break
                else:
                    acc ^= a + 1; o[512 + i] = acc
                t += 1; nt += th
            o[i] = (t << 16 | nt << 8 | 0x80000000) & M
    return o


def compile_(kind, flag):
    src = os.path.join(SCN, 'csnest_%s_cs.hlsl' % kind) if kind in ('if4', 'loop2', 'mix') else os.path.join(H, 's21_oracle', kind + '.hlsl')
    dx, lst = '%s/%s.dxil' % (W, kind), '%s/%s.%d.lst' % (W, kind, flag)
    hdr = open(os.path.join(ROOT, 'win', 'apps', 'd3d12tri', 'scene_shaders.h')).read()
    m = re.search(r'g_csnest_%s_cs\[\d+\] = \{(.*?)\};' % kind, hdr, re.S)
    if m:          # the scenes' own container (build-vm dxc -Od, gen_scene_shaders.sh): the bytes the package runs
        open(dx, 'wb').write(bytes(int(x, 16) for x in re.findall(r'0x([0-9a-f]{2})', m.group(1))))
    else:
        subprocess.run([DXC, '-nologo', '-T', 'cs_6_0', '-E', 'main', '-Od', '-Fo', dx, src], check=True, capture_output=True)
    if os.path.exists(lst): os.remove(lst)
    r = subprocess.run([COV, 'cs', dx], capture_output=True, text=True, env=dict(os.environ, AGX3COV_LIST=lst, AGX3C_NEST_APPLE=str(flag)))
    line = (r.stdout.strip().splitlines() or [''])[-1]
    return line.startswith('PASS'), line, (open(lst).read() if os.path.exists(lst) else '')


def run(txt, counter):
    os.environ['AGX3_INTERP_CF'] = 'counter' if counter else 'stack'
    cfg = ktab.Cfg(grid=(256, 1, 1), local=(64, 1, 1), nin=NWORDS + PAD, nout=NWORDS + PAD, nbuf=2, ninit=2, init=[ADD, 3])
    k = ktab.Kernel(0, 'csnest', 0, 0, b'', [SENT] * (NWORDS + PAD), [0] * (NWORDS + PAD), cfg)
    m = runner.setup(k, prog=textasm.load(txt))
    m.run()
    return [int.from_bytes(m.area[ktab.X_IN + 4 * i:ktab.X_IN + 4 * i + 4], 'little') for i in range(NWORDS + PAD)]


def cf_bytes_of_listing(txt):
    """assemble-free: the bytes of our CF instructions come from the decoded program (disbin on the agx3cov binary)"""
    return [(int(m.group(1)), m.group(2)) for m in re.finditer(r'^\s*[0-9a-f]{4}\s+\d+ op(\d+) [^;]*;(?:.*;)? ([0-9a-f]+)$', txt, re.M) if int(m.group(1)) in CF]


def norm(op, b):
    """flag register number aside (byte 1 bits 4..6) and op478 / op482 displacements aside"""
    x = bytearray(bytes.fromhex(b))
    if op in (478, 482):
        return (op, len(x))
    x[1] &= 0x8f
    return (op, bytes(x).hex())


fails = 0
apple = set()
# Apple's control-flow forms: every gpudb program (corpora 1..5, G, O) and the oracle programs of tests/s21_oracle
try:
    import sqlite3
    for op, b in sqlite3.connect('./scratch/gpudb/gpu.sqlite').execute('select opcode_id, bytes from insns where opcode_id in (%s)' % ','.join(map(str, CF))):
        apple.add(norm(op, b))
except Exception as e:      # noqa: BLE001
    print('gpudb not read (%s): oracle programs only' % e)
for f in sorted(os.listdir(os.path.join(H, 's21_oracle'))):
    if f.endswith('.dis'):
        for l in open(os.path.join(H, 's21_oracle', f)):
            mm = re.match(r'[0-9a-f]{4}\s+\d+ op(\d+) .*; ([0-9a-f]+)$', l.rstrip())
            if mm and int(mm.group(1)) in CF:
                apple.add(norm(int(mm.group(1)), mm.group(2)))
for kind in ('if4', 'loop2', 'mix', 'break_in_if', 'loop3'):
    exp = want(kind)
    for flag in (0, 1):
        ok, line, txt = compile_(kind, flag)
        if not ok:
            print('%-6s flag %d: refused (%s)' % (kind, flag, line[:110]))
            if flag == 1 or kind == 'if4':
                fails += 1
            continue
        for counter in (True,):
            try:
                got = run(txt, counter)
                bad = [i for i in range(len(exp)) if got[i] != exp[i]]
            except Exception as e:      # noqa: BLE001
                bad, got = ['%s: %s' % (type(e).__name__, e)], None
            print('%-6s flag %d %-7s model: %s' % (kind, flag, 'counter' if counter else 'stack', 'PASS' if not bad else '%d words wrong, first %s' % (len(bad), [(i, '%08x' % got[i], '%08x' % exp[i]) if got else i for i in bad[:3]])))
            fails += bool(bad)
        if flag == 1:
            binf = '%s/%s.1.bin' % (W, kind)
            subprocess.run([COV, 'cs', '%s/%s.dxil' % (W, kind)], capture_output=True, text=True, env=dict(os.environ, AGX3COV_OUT=binf, AGX3C_NEST_APPLE='1'))
            dis = subprocess.run([PY, os.path.join(H, '..', 'disbin.py'), binf], capture_output=True, text=True).stdout
            ours = [norm(op, b) for op, b in cf_bytes_of_listing(dis)]
            miss = sorted(set(x for x in ours if x not in apple))
            print('%-6s flag 1: %d control-flow instructions, forms not in Apple\'s programs: %s' % (kind, len(ours), miss or 'none'))
            fails += bool(miss) or not ours
# 3. op593 #3 .. #8 through Apple's decoder (the encoder's forms, tools/agx3c/native/agx3c_emit.c)
rows = '\n'.join('593\t#0x0,FLAG0,#0x%x\t00\tprobe' % n for n in range(1, 9))
open(W + '/p593.tsv', 'w').write('# probe\n' + rows + '\n')
r = subprocess.run([os.path.join(os.path.dirname(COV), 'test_capg_bytes'), W + '/p593.tsv'], capture_output=True, text=True)
got = re.findall(r'op593 #0x0,FLAG0,#0x([0-9a-f]+) want 00 got ([0-9a-f]+)', r.stdout)
open(W + '/p593.bin', 'wb').write(b''.join(bytes.fromhex(b) for _, b in got) + bytes.fromhex('0e000000'))
dis = subprocess.run([PY, os.path.join(H, '..', 'disbin.py'), W + '/p593.bin'], capture_output=True, text=True).stdout
dec = re.findall(r'op593 #0x0, FLAG0, #0x([0-9a-f]+)', dis)
ok593 = [int(a, 16) for a, _ in got] == list(range(1, 9)) and [int(x, 16) for x in dec] == list(range(1, 9))
print('op593 #1..#8 encoder -> Apple decoder: %s (%s)' % ('PASS' if ok593 else 'FAIL', ' '.join(b for _, b in got)))
fails += not ok593
print('test_nest_apple: %s' % ('PASS' if not fails else '%d FAIL' % fails))
sys.exit(1 if fails else 0)
