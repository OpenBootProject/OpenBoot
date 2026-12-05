# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Blending in the native compiler (BLEND.md): the program `agx3cc --blend ...` makes for a pixel shader that returns the interpolated colour, run in the host fragment interpreter
(interp/frag.py: lldcol / unpackflt added) against a D3D12 reference of the blend equation, per pixel, 32 pixels per case; plus the structure of the eleven captured r_bl_* programs
(tests/data/blend_corpus.tsv, every instruction of them re-encoded by the compiler's own encoder: tests/agxumd_host/check_blend_encodings.sh does that in C).

Needs the native compiler: AGX3CC=/path/to/agx3cc (make -C tools/agx3c/native OUT=... RA_GEN=... agx3cc); the tests SKIP without it.
"""
import itertools
import os
import random
import re
import struct
import subprocess
import tempfile

import pytest

from tools.agx3c.interp import fp, frag

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, '../../..'))
VC_PS = os.path.join(ROOT, 'tests/agxumd_host/data/vc_ps.cso')
DUAL_PS = os.path.join(ROOT, 'tests/agxumd_host/data/dual_ps.cso')
CONST_PS = os.path.join(ROOT, 'tests/agxumd_host/data/const_ps.cso')       # returns (0.5, 0.25, 0.75, 0.5)
AGX3CC = os.environ.get('AGX3CC', './scratch/agx-blend-build/native/agx3cc')

pytestmark = pytest.mark.skipif(not os.access(AGX3CC, os.X_OK) or not os.path.exists(VC_PS), reason='agx3cc (native compiler) not built')

FACT = ['zero', 'one', 'src_color', 'inv_src_color', 'src_alpha', 'inv_src_alpha', 'dest_alpha', 'inv_dest_alpha', 'dest_color', 'inv_dest_color', 'src_alpha_sat',
        'blend_factor', 'inv_blend_factor', 'src1_color', 'inv_src1_color', 'src1_alpha', 'inv_src1_alpha']
OPS = ['add', 'subtract', 'reverse_subtract', 'min', 'max']


def gg_bit(name):
    """the mask bit of a gg bit by NAME (win/gpu/agxumd/gg_bits.tsv: numbers are reused after a retirement, hazard 68)"""
    for ln in open(os.path.join(ROOT, 'win/gpu/agxumd/gg_bits.tsv')):
        f = ln.split('\t')
        if len(f) > 2 and f[1] == name and f[0].isdigit():
            return 1 << int(f[0])
    return 0      # a retired bit (GGRETIRE7): unconditional, no mask bit


def compile_ps(blend=None, mask=None, shader=VC_PS, fmt='rgba8_unorm', gg=0):
    d = tempfile.mkdtemp()
    cmd = [AGX3CC, '--stage', 'ps', '--listing', '--rt-format', fmt, '--name', 't', '-o', d]
    if gg:
        cmd += ['--gg', hex(gg)]
    if blend:
        cmd += ['--blend', ','.join(blend)]
    if mask is not None:
        cmd += ['--write-mask', str(mask)]
    r = subprocess.run(cmd + [shader], capture_output=True, text=True)
    if r.returncode:
        return None, r.stderr.strip()
    return open(os.path.join(d, 't.s')).read().splitlines(), r.stdout


F32 = struct.Struct('<f')


def f32(x):
    return F32.unpack(F32.pack(x))[0]


def clamp8(x):
    x = min(max(x, 0.0), 1.0)
    return int(x * 255 + 0.5)


def factor(name, ch, s, d, bc, s1):
    """D3D12 factor value for channel ch (3 = alpha equation)"""
    a = ch == 3
    if a:
        name = {'src_color': 'src_alpha', 'inv_src_color': 'inv_src_alpha', 'dest_color': 'dest_alpha', 'inv_dest_color': 'inv_dest_alpha', 'src1_color': 'src1_alpha',
                'inv_src1_color': 'inv_src1_alpha'}.get(name, name)
    return {'zero': 0.0, 'one': 1.0, 'src_color': s[ch], 'inv_src_color': 1 - s[ch], 'src_alpha': s[3], 'inv_src_alpha': 1 - s[3], 'dest_alpha': d[3], 'inv_dest_alpha': 1 - d[3],
            'dest_color': d[ch], 'inv_dest_color': 1 - d[ch], 'src_alpha_sat': 1.0 if a else min(s[3], 1 - d[3]), 'blend_factor': bc[ch], 'inv_blend_factor': 1 - bc[ch],
            'src1_color': s1[ch], 'inv_src1_color': 1 - s1[ch], 'src1_alpha': s1[3], 'inv_src1_alpha': 1 - s1[3]}[name]


def reference(blend, s, d, bc, s1, enc=None):
    op, sf, df, opa, sfa, dfa = blend
    out = []
    for ch in range(4):
        o, f1, f2 = (opa, sfa, dfa) if ch == 3 else (op, sf, df)
        if o == 'min':
            v = min(s[ch], d[ch])
        elif o == 'max':
            v = max(s[ch], d[ch])
        else:
            a = s[ch] * factor(f1, ch, s, d, bc, s1)
            b = d[ch] * factor(f2, ch, s, d, bc, s1)
            v = {'add': a + b, 'subtract': a - b, 'reverse_subtract': b - a}[o]
        out.append(enc(v) if enc and ch < 3 else clamp8(v))
    return out


def srgb_dec(x):
    return x / 12.92 if x <= 0.04045 else ((x + 0.055) / 1.055) ** 2.4


def srgb_enc8(x):
    x = min(max(x, 0.0), 1.0)
    return int((12.92 * x if x <= 0.0031308 else 1.055 * x ** (1 / 2.4) - 0.055) * 255 + 0.5)


def run_case(lines, blend, seed, shader_out1=None, src_const=None, srgb=False):
    rnd = random.Random(seed)
    n = 32
    px = list(range(n))
    src = [[rnd.choice([0.0, 1.0, rnd.random()]) for _ in range(4)] for _ in range(n)]
    if src_const:
        src = [list(src_const) for _ in range(n)]
    tile = [[rnd.randrange(256) for _ in range(4)] for _ in range(n)]
    bc = [rnd.random(), rnd.random(), rnd.random(), rnd.random()]
    coef = {k + 1: [fp.f2b(src[l][k]) for l in range(n)] for k in range(4)}
    uni = {4: fp.f2b(bc[0]), 5: fp.f2b(bc[1]), 6: fp.f2b(bc[2]), 7: fp.f2b(bc[3])}     # round 28: alpha in U7 (oracle bc_tex_full: Apple U4..U7)
    words = [t[0] | t[1] << 8 | t[2] << 16 | t[3] << 24 for t in tile]
    m = frag.run(lines, px, [0] * n, iw=[fp.f2b(1.0)] * n, coef=coef, uniforms=uni, tile=words, strict=True)
    bad = []
    for l in range(n):
        s = [f32(x) for x in src[l]]
        d = [srgb_dec(t / 255.0) if srgb and k < 3 else t / 255.0 for k, t in enumerate(tile[l])]       # sRGB target: r, g, b are sRGB codes, alpha is linear
        want = reference(blend, s, d, [f32(x) for x in bc], shader_out1(s) if shader_out1 else s, enc=srgb_enc8 if srgb else None)
        w = m.colour[l]
        got = [w >> (8 * k) & 0xff for k in range(4)]
        if any(abs(g - e) > (2 if srgb else 1) for g, e in zip(got, want)):
            bad.append((l, s, d, got, want))
    return bad


# the eleven captured families (the r_bl_* scenes: tools/agxgen/scenes/r_bl_*.json); dual and f16 need another shader / format (below)
FAMILIES = {
    'alpha': ('add', 'src_alpha', 'inv_src_alpha', 'add', 'one', 'zero'),
    'premul': ('add', 'one', 'inv_src_alpha', 'add', 'one', 'zero'),
    'add': ('add', 'one', 'one', 'add', 'one', 'one'),
    'revsub': ('reverse_subtract', 'one', 'one', 'reverse_subtract', 'one', 'one'),
    'min': ('min', 'one', 'one', 'min', 'one', 'zero'),
    'max': ('max', 'one', 'one', 'max', 'one', 'zero'),
    'mult': ('add', 'dest_color', 'zero', 'add', 'one', 'zero'),
    'const': ('add', 'blend_factor', 'inv_blend_factor', 'add', 'one', 'zero'),
}


@pytest.mark.parametrize('fam', sorted(FAMILIES))
def test_family_matches_reference(fam):
    lines, why = compile_ps(FAMILIES[fam])
    assert lines, why
    for seed in range(4):
        bad = run_case(lines, FAMILIES[fam], seed)
        assert not bad, bad[:2]


@pytest.mark.parametrize('fam', sorted(FAMILIES))
def test_family_skeleton(fam):
    """the shape of every r_bl_* program: pixwait #1 #0x200, pixwait #2 #0x8, lldcol first; pixwait #2 #0x4, lstcol, pixrel, end last; unpackflt only for the channels read"""
    lines, why = compile_ps(FAMILIES[fam])
    ids = [int(l.split()[0][2:]) for l in lines]
    assert lines[0] == 'op14764 #0x0, #0x1, #0x200' and lines[1] == 'op14764 #0x0, #0x2, #0x8'
    assert lines[2].startswith('op12999 ') and lines[2].endswith(', #0x2000800040, #0xf0, #0x0, #0x1, #0x0, #0x0, #0x0'.replace('#0x2000800040', lines[2].split(', ')[1]))
    assert lines[2].split(', ')[1] == '#0x2000800040' or fam == 'x'
    assert lines[-4] == 'op14764 #0x0, #0x2, #0x4' and lines[-3].startswith('op13971 ') and lines[-2] == 'op14763 #0x0, #0x20c' and lines[-1] == 'op706 #0x0'
    assert ids.count(12999) == 1 and ids.count(13971) == 1
    n_unpack = ids.count(14433) + ids.count(14432)
    if fam in ('min', 'max', 'add', 'revsub'):
        assert ids.count(14433) == 2 and not ids.count(14432)
    if fam in ('alpha', 'premul', 'mult', 'const'):
        assert ids.count(14433) == 1 and ids.count(14432) == 1     # r, g as a pair, b alone: the alpha equation never reads the destination alpha
    assert n_unpack >= 1
    assert 3184 in ids and 3248 not in ids


def test_blend_constant_is_a_uniform_operand_of_the_fma():
    lines, _ = compile_ps(FAMILIES['const'])
    fm = [l for l in lines if l.startswith('op2212 ')]
    assert [l.split(', ')[4] for l in fm] == ['U4/4', 'U5/4', 'U6/4']


def test_no_blend_program_is_unchanged():
    lines, _ = compile_ps(None)
    ids = [int(l.split()[0][2:]) for l in lines]
    assert 12999 not in ids and 14433 not in ids and 3184 not in ids and ids[0] == 2550


def test_write_mask_ra_is_the_captured_form():
    lines, why = compile_ps(None, mask=9)
    assert lines, why
    ids = [int(l.split()[0][2:]) for l in lines]
    assert ids.count(10246) == 1 and 13963 in ids and 13971 not in ids
    st = [l for l in lines if l.startswith('op13963 ')][0]
    assert st.endswith('#0x10, #0x90, #0x0, #0x1, #0x0, #0x0, #0x0') and st.split()[1].endswith('L,')
    m = frag.run(lines, [0, 1], [0, 0], iw=[fp.f2b(1.0)] * 2, coef={1: [fp.f2b(0.25)] * 2, 2: [fp.f2b(.5)] * 2, 3: [fp.f2b(.75)] * 2, 4: [fp.f2b(1.0)] * 2})
    assert m.colour[0] & 0xffff == (clamp8(0.25) | clamp8(1.0) << 8)


@pytest.mark.parametrize("seed", range(int(os.environ.get("BLEND_SEEDS", "24"))))
def test_random_equations(seed):
    rnd = random.Random(1000 + seed)
    op, opa = rnd.choice(OPS), rnd.choice(OPS)
    pool = [f for f in FACT if 'src1' not in f]
    blend = (op, rnd.choice(pool), rnd.choice(pool), opa, rnd.choice(pool), rnd.choice(pool))
    lines, why = compile_ps(blend)
    assert lines, (blend, why)
    bad = run_case(lines, blend, seed)
    assert not bad, (blend, bad[:2])


def test_unsupported_shapes_are_refused_with_a_reason():
    lines, why = compile_ps(('add', 'one', 'one', 'add', 'one', 'one'), fmt='rgba8_srgb', mask=9)      # BLENDSRGB is unconditional (GGRETIRE7); a partial write mask on an sRGB target is still refused
    assert lines is None and 'blending needs a render target of' in why and 'srgb' in why
    lines, why = compile_ps(('add', 'one', 'one', 'add', 'one', 'one'), mask=9)
    assert lines, why                                  # a colour write mask on target 0 is compiled (the stale expectation was a refusal)
    lines, why = compile_ps(('add', 'src1_color', 'one', 'add', 'one', 'one'))
    assert lines is None and 'SRC1' in why


def BS():
    return gg_bit('BLENDSRGB')


@pytest.mark.parametrize('fam', sorted(FAMILIES))
def test_srgb_blend_is_the_unorm_program_with_the_srgb_modes(fam):
    """BLENDSRGB (BLENDFMT-DECODE, g13 g13_bl_*_{rgba,bgra}8srgb): the unorm blend program with the tile unpack modes #0x10 (r, g) / #0x11 (b, a) and the sRGB store packs; bgra == rgba"""
    un, why = compile_ps(FAMILIES[fam])
    assert un, why
    sr, why = compile_ps(FAMILIES[fam], fmt='rgba8_srgb', gg=BS())
    assert sr, why
    ids = lambda L: [int(l.split()[0][2:]) for l in L]
    assert 14432 not in ids(sr)                       # no single-unpack capture: b alone takes the pair form
    unp = [l for l in sr if l.startswith(('op14433', 'op14432'))]
    assert unp and all(l.split(',')[2].strip() in ('#0x10', '#0x11') for l in unp)
    pk = [l for l in sr if l.startswith('op10246')]
    assert pk and all(l.split(',')[2].strip() in ('#0x10', '#0x11') for l in pk)
    # everything else is the unorm program (mode operands normalised), except that a b-only single unpack became the pair
    def norm(L):
        out = []
        for l in L:
            if l.startswith(('op14433', 'op14432', 'op10246')):
                p = l.split(',')
                p[2] = ' #M'
                l = ','.join(p)
            out.append(l.split()[0])
        return out
    if 14432 not in ids(un):
        assert [x for x in norm(sr)] == [x for x in norm(un)]
    bg, why = compile_ps(FAMILIES[fam], fmt='bgra8_srgb', gg=BS())
    assert bg == sr


def test_srgb_blend_alpha_is_apples_g13_pair_form():
    """g13_bl_alpha_rgba8srgb: unpackflt R2_R3 #0x10 of R0L, unpackflt R0_R1 #0x11 of R0H (our registers differ), packflt #0x10 / #0x11"""
    sr, why = compile_ps(FAMILIES['alpha'], fmt='rgba8_srgb', gg=BS())
    assert sr, why
    u = [l for l in sr if l.startswith('op14433')]
    assert len(u) == 2 and u[0].split(',')[2].strip() == '#0x10' and u[0].split(',')[3].strip() == 'R0L'
    assert u[1].split(',')[2].strip() == '#0x11' and u[1].split(',')[3].strip() == 'R0H'


def test_srgb_blend_other_shapes_stay_refused():
    lines, why = compile_ps(FAMILIES['alpha'], mask=9, fmt='rgba8_srgb', gg=BS())
    assert lines is None and 'srgb' in why                         # partial write mask: no capture
    lines, why = compile_ps(FAMILIES['alpha'], fmt='rgba8_snorm', gg=BS())
    assert lines is None and 'blending needs a render target of' in why


@pytest.mark.parametrize("seed", range(int(os.environ.get("BLEND_SEEDS", "24"))))
def test_srgb_random_equations(seed):
    rnd = random.Random(5000 + seed)
    op, opa = rnd.choice(OPS), rnd.choice(OPS)
    pool = [f for f in FACT if 'src1' not in f]
    blend = (op, rnd.choice(pool), rnd.choice(pool), opa, rnd.choice(pool), rnd.choice(pool))
    lines, why = compile_ps(blend, fmt='rgba8_srgb', gg=BS())
    assert lines, (blend, why)
    bad = run_case(lines, blend, seed, srgb=True)
    assert not bad, (blend, bad[:2])


@pytest.mark.skipif(not os.path.exists(DUAL_PS), reason='dual_ps.cso not built')
def test_dual_source_family():
    blend = ('add', 'src1_color', 'inv_src1_color', 'add', 'src1_alpha', 'zero')
    lines, why = compile_ps(blend, shader=DUAL_PS)
    assert lines, why
    bad = run_case(lines, blend, 7, shader_out1=lambda s: [0.25, 0.5, 0.75, 0.5])
    assert not bad, bad[:2]


@pytest.mark.skipif(not os.path.exists(CONST_PS), reason='const_ps.cso not built')
@pytest.mark.parametrize('fam', sorted(FAMILIES))
def test_family_with_a_constant_source(fam):
    """a shader that returns a constant colour: the factors and terms of the equation have constant sources (folded 1 - c, materialised constants, immediate pack codes)"""
    lines, why = compile_ps(FAMILIES[fam], shader=CONST_PS)
    assert lines, why
    for seed in range(3):
        bad = run_case(lines, FAMILIES[fam], seed, src_const=[f32(0.5), f32(0.25), f32(0.75), f32(0.5)])
        assert not bad, bad[:2]


@pytest.mark.skipif(not os.path.exists(CONST_PS), reason='const_ps.cso not built')
def test_equation_that_reads_no_destination_has_no_tile_read():
    blend = ('add', 'one', 'zero', 'add', 'one', 'zero')           # src only
    lines, why = compile_ps(blend, shader=CONST_PS)
    assert lines, why
    ids = [int(l.split()[0][2:]) for l in lines]
    assert 12999 not in ids and 14433 not in ids and 14432 not in ids
    assert lines[0].startswith('op12715') or 14764 in ids


def test_bgra8_has_the_program_of_rgba8():
    """the swizzle is in the render-target descriptor (b2_bgra8 PASS, r_fmt_bgra8 = the rgba8 code): the same blend program (UNPROVEN on hardware: no r_bl_* capture with a bgra8 target)"""
    a, _ = compile_ps(FAMILIES['alpha'], fmt='rgba8_unorm')
    b, why = compile_ps(FAMILIES['alpha'], fmt='bgra8_unorm')
    assert b, why
    assert a == b


def corpus_ids(fam):
    ids = []
    for ln in open(os.path.join(HERE, 'data/blend_corpus.tsv')):
        g, sc, i, h, t = ln.rstrip('\n').split('\t')
        if sc == 'r_bl_' + fam:
            ids.append(int(i))
    return sorted(ids)


@pytest.mark.parametrize('fam', sorted(FAMILIES))
def test_family_has_the_instruction_ids_of_the_captured_program(fam):
    """Apple's program of the family and ours (same shader, same equation) are made of the same instructions (ids; registers, order and hint words differ: other allocator and scheduler)"""
    lines, why = compile_ps(FAMILIES[fam])
    assert lines, why
    assert sorted(int(l.split()[0][2:]) for l in lines) == corpus_ids(fam)


# ---------------------------------------------------------------- DWM (D3D11-PATH D.7): blending together with a texture sample
# DWM's composition primitive is a sampled surface times a constant (or the vertex colour), alpha / premultiplied blended into the primary.  Apple's code for it (oracle on the M1,
# tests/data/blend_tex_oracle.tsv, every instruction but the template ones byte-checked in capg/tests/capg_rows_dwm.tsv): the template sample first, then `pixwait #2 #0x8; lldcol`
# WITHOUT the 0x40 flag (the sample has it), the source clamped to [0, 1] in the producer (op3184 / op3128 / op3120) or by op926, the blend, `pixwait #2 #0x4`, lstcol.
TEX_PS = os.path.join(ROOT, 'tests/agxumd_host/data/ps_textured.cso')       # tex.Sample(uv) * col
DWK_PS = os.path.join(ROOT, 'tests/agxumd_host/data/dwk_ps.cso')            # tex.Sample(uv) * (1, 1, 1, 0.5)
DWC_PS = os.path.join(ROOT, 'tests/agxumd_host/data/dwc_ps.cso')            # tex.Sample(uv) * cbuffer k
TXC_PS = os.path.join(ROOT, 'tests/agxumd_host/data/txc_ps.cso')            # computed coordinates: the general texture path (no template)
# the fs_tex template of the native compiler (agx3c_tmpl.c), as text: uv = slots 1, 2 staged into U0 / U1, the sample into R0..R3
TEMPLATE = ['op2550 R0, #0x20, #0x0', 'op3664 R0, #0x20, R0, #0x0, #0x0', 'op2559 R2, #0x20, #0x1', 'op2559 R1, #0x20, #0x2',
            'op3280 U0/4, #0x0, #0x100000, R2, #0x10, R0, #0x20, #0x0, #0x1', 'op3280 U1/4, #0x0, #0x100000, R1, #0x10, R0, #0x10, #0x0, #0x2',
            'op14764 #0x0, #0x1, #0x200', 'op15677 R0_R1_R2_R3, #0x201100040, #0x21e804, #0x0, #0x0, U0/8, #0x0, #0x0, U2/8, #0x0, #0x0, U0/8, #0x100010']
DWM_FAMILIES = {
    'alpha': ('add', 'src_alpha', 'inv_src_alpha', 'add', 'src_alpha', 'inv_src_alpha'),     # Metal's SourceAlpha / OneMinusSourceAlpha on both equations (the oracle runs)
    'premul': ('add', 'one', 'inv_src_alpha', 'add', 'one', 'inv_src_alpha'),                 # DWM's premultiplied composition
    'alpha_d3d': FAMILIES['alpha'],
}


def oracle_rows(case):
    rows = []
    for ln in open(os.path.join(HERE, 'data/blend_tex_oracle.tsv')):
        g, sc, i, h, t = ln.rstrip('\n').split('\t')
        if sc == case:
            rows.append(t)
    return rows


def run_textured(lines, blend, seed, shader):
    """the template + our body in the interpreter; texel values up to 1.5 (a float texture: the clamp of the source matters), D3D12 reference with the source clamped"""
    rnd = random.Random(seed)
    n = 32
    uv = [(rnd.random(), rnd.random()) for _ in range(n)]
    col = [[rnd.choice([0.0, 1.0, rnd.random()]) for _ in range(4)] for _ in range(n)]
    tile = [[rnd.randrange(256) for _ in range(4)] for _ in range(n)]
    texel = lambda u, v: (f32(u * 1.5), f32(v), f32((u + v) * 0.5), f32(0.25 + u * 0.75))
    coef = {1: [fp.f2b(u) for u, v in uv], 2: [fp.f2b(v) for u, v in uv]}
    if shader == TEX_PS:
        for k in range(4):
            coef[3 + k] = [fp.f2b(col[l][k]) for l in range(n)]
    words = [t[0] | t[1] << 8 | t[2] << 16 | t[3] << 24 for t in tile]
    m = frag.run(TEMPLATE + lines, list(range(n)), [0] * n, iw=[fp.f2b(1.0)] * n, coef=coef, uniforms={}, tile=words, strict=True, texfn=texel)
    bad = []
    for l in range(n):
        t = texel(f32(uv[l][0]), f32(uv[l][1]))
        mul = [f32(col[l][k]) for k in range(4)] if shader == TEX_PS else [1.0, 1.0, 1.0, 0.5]
        s = [min(max(f32(t[k] * mul[k]), 0.0), 1.0) for k in range(4)]
        d = [x / 255.0 for x in tile[l]]
        want = reference(blend, s, d, [0.0] * 4, s)
        got = [m.colour[l] >> (8 * k) & 0xff for k in range(4)]
        if any(abs(g - e) > 1 for g, e in zip(got, want)):
            bad.append((l, s, d, got, want))
    return bad


@pytest.mark.skipif(not os.path.exists(DWK_PS), reason='dwk_ps.cso not built')
@pytest.mark.parametrize('shader', ['tex_col', 'tex_const'])
@pytest.mark.parametrize('fam', sorted(DWM_FAMILIES))
def test_textured_blend_matches_reference(shader, fam):
    sh = TEX_PS if shader == 'tex_col' else DWK_PS
    lines, why = compile_ps(DWM_FAMILIES[fam], shader=sh)
    assert lines, why
    for seed in range(3):
        bad = run_textured(lines, DWM_FAMILIES[fam], seed, sh)
        assert not bad, bad[:2]


@pytest.mark.skipif(not os.path.exists(DWK_PS), reason='dwk_ps.cso not built')
@pytest.mark.parametrize('seed', range(int(os.environ.get('BLEND_SEEDS', '24')) // 2))
def test_textured_random_equations(seed):
    rnd = random.Random(7000 + seed)
    blend = (rnd.choice(OPS), rnd.choice(FACT[:13]), rnd.choice(FACT[:13]), rnd.choice(OPS), rnd.choice(FACT[:13]), rnd.choice(FACT[:13]))
    lines, why = compile_ps(blend, shader=TEX_PS)
    assert lines, why
    assert not run_textured(lines, blend, seed, TEX_PS)


@pytest.mark.skipif(not os.path.exists(DWK_PS), reason='dwk_ps.cso not built')
@pytest.mark.parametrize('case', ['texk_alpha', 'texk_premul'])
def test_textured_blend_has_apples_shape(case):
    """dwk_ps = the oracle's texk (t * (1, 1, 1, 0.5)): our body begins with Apple's tile load behind the sample (no 0x40 on lldcol), the source is clamped with Apple's instructions
    (three op926 for r g b, op3128 for a = t.a * 0.5), the store tail is Apple's"""
    apple = oracle_rows(case)
    body = apple[apple.index(next(x for x in apple if x.startswith('op15677'))) + 1:]
    lines, why = compile_ps(DWM_FAMILIES[case.split('_')[1]], shader=DWK_PS)
    assert lines, why
    assert lines[0] == 'op14764 #0x0, #0x2, #0x8' == body[0]
    assert lines[1].startswith('op12999 ') and lines[1].split(', ')[1:] == body[1].split(', ')[1:] and '#0x2000800000' in lines[1]
    sat = lambda ls: sorted(int(x.split()[0][2:]) for x in ls if x.split()[0] in ('op926', 'op3128', 'op3120', 'op3184'))
    assert sat(lines) == sat(body) == [926, 926, 926, 3128]
    reg = lambda ls: [re.sub(r'\bR\d+', 'R', x) for x in ls]
    assert reg(lines[-4:]) == reg(body[-4:])


@pytest.mark.skipif(not os.path.exists(TEX_PS), reason='ps_textured.cso not built')
def test_textured_times_colour_saturates_like_apple():
    """tex * col (d3d12scenes SH_TX, the oracle's texvc): the four multiplies become Apple's saturating op3120, no op926 is left"""
    lines, why = compile_ps(DWM_FAMILIES['alpha'], shader=TEX_PS)
    assert lines, why
    ids = [int(l.split()[0][2:]) for l in lines]
    apple = [int(x.split()[0][2:]) for x in oracle_rows('texvc_alpha')]
    assert ids.count(3120) == apple.count(3120) == 4 and 926 not in ids and 926 not in apple


@pytest.mark.skipif(not os.path.exists(DWC_PS), reason='dwc_ps.cso not built')
def test_textured_times_cbuffer_compiles():
    """tex * cbuffer (DWM's opacity constant): accepted; Apple reads the constant from preloaded uniforms (op3120 with U operands, oracle texcb_alpha), ours loads the CBV (ld128) and
    multiplies; the clamp is op926 after the multiply or the folded op3120"""
    lines, why = compile_ps(DWM_FAMILIES['premul'], shader=DWC_PS)
    assert lines, why
    ids = [int(l.split()[0][2:]) for l in lines]
    assert ids[:2] == [14764, 12999] and 13582 in ids and ids.count(926) + ids.count(3120) == 4


@pytest.mark.skipif(not os.path.exists(TXC_PS), reason='txc_ps.cso not built')
def test_general_texture_path_loads_the_tile_after_the_sample():
    """computed coordinates (no template): one pixwait #1 #0x200 in front of the sample, the tile load behind it, no 0x40 on lldcol"""
    lines, why = compile_ps(FAMILIES['alpha'], shader=TXC_PS)
    assert lines, why
    ids = [int(l.split()[0][2:]) for l in lines]
    assert [l for l in lines if l.startswith('op14764 #0x0, #0x1')] == ['op14764 #0x0, #0x1, #0x200']
    smp, ld = ids.index(15677), ids.index(12999)
    assert ids.index(14764) < smp < ld and lines[ld - 1] == 'op14764 #0x0, #0x2, #0x8' and '#0x2000800000' in lines[ld]


def test_blend_with_discard_is_still_refused():
    da = os.path.join(ROOT, 'tests/agxumd_host/data/da_ps.cso')
    if not os.path.exists(da):
        pytest.skip('da_ps.cso not built')
    lines, why = compile_ps(FAMILIES['alpha'], shader=da)
    assert lines is None and 'discard' in why
