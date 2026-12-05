# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Tests of the capture-session-G compiler work (docs: CAPTURE-G-COMPILER.md).
    AGX3CC=<agx3cc> TEST_CAPG_BYTES=<test_capg_bytes> DXC=<dxc> python3 -m pytest tools/agx3c/capg/tests/test_capg.py
The byte rows (capg_rows.tsv) are instructions of Apple-compiled programs of the M5 captures (scenesG): the encoder must reproduce them. The compile tests check
that the compiler's output decodes with Apple's decoder (tools/agx3c/capg/disbin.py) and contains the ids the capture proved."""
import os, re, subprocess, sys, tempfile, unittest
HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.environ.get('AGX3_OUT', './scratch/agx-capgc-build/native')
AGX3CC = os.environ.get('AGX3CC', OUT + '/agx3cc')
BYTES = os.environ.get('TEST_CAPG_BYTES', OUT + '/test_capg_bytes')
COV = os.environ.get('AGX3COV', OUT + '/agx3cov')
DXC = os.environ.get('DXC', './scratch/agxdxil-build/dl-dxc/bin/dxc')
PY = './scratch/agxmetal-g17x/emu/uv/bin/python'
DIS = os.path.join(HERE, '..', 'disbin.py')

def ids(path, prof, extra_env=None):
    d = tempfile.mkdtemp()
    dx, out = os.path.join(d, 'x.dxbc'), os.path.join(d, 'x.bin')
    subprocess.run([DXC, '-T', prof, '-E', 'main', '-Fo', dx, os.path.join(HERE, path)], check=True, capture_output=True)
    if prof.startswith('cs'):
        r = subprocess.run([AGX3CC, '--compact-slots', '-o', d, dx], capture_output=True, text=True, env=dict(os.environ, **(extra_env or {})))
        assert r.returncode == 0, r.stderr
        out = os.path.join(d, 'x.code.bin')
    else:
        r = subprocess.run([COV, prof[:2], dx], env=dict(os.environ, AGX3COV_OUT=out), capture_output=True, text=True)
        assert r.stdout.startswith('PASS'), r.stdout + r.stderr
    t = subprocess.run([PY, DIS, out], capture_output=True, text=True).stdout
    assert 'undecodable' not in t, t
    return set(int(m) for m in re.findall(r'\bop(\d+)\b', t)), t

def discard_frame(t):
    """the discard frame (rld SR_INSTVAL .. pixrel #0 #1) of a listing: [(op, operands with the register numbers dropped, bytes)]; the data flow is checked by the caller"""
    rows, on = [], False
    for l in t.splitlines():
        m = re.match(r'[0-9a-f]{4} +\d+ op(\d+) (.*?) +; (?:.*; )?([0-9a-f]+)$', l)
        if not m:
            continue
        op, a, b = m.group(1), m.group(2).split(';')[0].strip(), m.group(3)
        on = on or (op == '14981' and 'SR_INSTVAL' in a)
        if on and op in ('14981', '11089', '11095', '10713', '10693', '612', '14764', '14347', '14763'):
            rows.append((op, a, b))
        if on and op == '14763':
            on = False
    return [(o, re.sub(r'\bR\d+', 'R', a), b) for o, a, b in rows]


@unittest.skipUnless(os.path.exists(COV) and os.path.exists(DXC) and os.path.exists(PY), 'tools not available')
class Capg(unittest.TestCase):
    def test_rows_equal_capture_bytes(self):
        r = subprocess.run([BYTES, os.path.join(HERE, 'capg_rows.tsv')], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout)
        self.assertRegex(r.stdout, r'rows (\d+) equal \1')

    def test_rounding_family_and_sqrt(self):                       # E7, E6
        s, t = ids('hlsl_round_ps.hlsl', 'ps_6_0')
        self.assertTrue({3808, 3824, 3840, 3792, 4000} <= s, t)    # floor ceil trunc rint sqrt-step; frac = floor + sub (1020)

    def test_float_compares_in_compute(self):                      # E5
        s, t = ids('hlsl_fcmp_cs.hlsl', 'cs_6_0')
        self.assertIn(10692, s, t)
        self.assertIn(575, s, t)                                   # the high half of the compare result is cleared

    def test_centroid_perspective(self):                           # VARYINGS 6
        s, t = ids('hlsl_centroid_ps.hlsl', 'ps_6_0')
        self.assertTrue({14981, 12622, 2549, 2558} <= s, t)
        self.assertIn('SR_CVGINFO', t)

    def test_flat_mix_uses_ldcfr_triples(self):                    # E8
        s, t = ids('hlsl_flat_mix_ps.hlsl', 'ps_6_0')
        self.assertEqual(len(re.findall(r'op12704 R\d+_R\d+_R\d+, #0x[0-9a-f]+, #0x7, #0x\d+', t)), 2, t)

    def test_vertex_formats(self):                                 # E4: general vertex fetch + unpack of non-float32 attribute formats
        d = tempfile.mkdtemp()
        dx = os.path.join(d, 'x.dxbc')
        subprocess.run([DXC, '-T', 'vs_6_0', '-E', 'main', '-Fo', dx, os.path.join(HERE, 'hlsl_vfmt_vs.hlsl')], check=True, capture_output=True)
        args = [AGX3CC, '--vgen', '64', '--vvary', '0.0', '--vvary', '0.1', '--vvary', '0.2', '--vvary', '0.3', '-o', d]
        # loc,offset,ncomp,fmt: f32x4, bgra8, snorm16x4, half4, snorm16x2, half2, rgb10a2, half
        for a in ('0,0,4,0', '1,16,4,2', '2,20,4,7', '3,28,4,10', '4,36,2,5', '5,40,2,9', '6,44,4,11', '7,48,1,8'):
            args += ['--vattr', a]
        r = subprocess.run(args + [dx], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        t = subprocess.run([PY, DIS, os.path.join(d, 'x.code.bin')], capture_output=True, text=True).stdout
        self.assertNotIn('undecodable', t)
        s = set(int(m) for m in re.findall(r'\bop(\d+)\b', t))
        self.assertTrue({13588, 13534, 13570, 13552, 13525, 14433, 14434, 17758, 1021, 574} <= s, t)

    def test_texture_sample_variants(self):                        # E9: the sample bytes equal the vendor's (reference bytes not supplied in the public tree)
        self.skipTest('vendor reference bytes not supplied (see win/gpu/agxkmd/README.md, held-back vendor data)')

    def test_if_with_store_inside_loop(self):                      # E3: g_k_cfloop shape, if scopes inside a loop carry the immediate 1
        s, t = ids('hlsl_ifloop_cs.hlsl', 'cs_6_0')
        self.assertTrue({602, 597, 599, 478, 17333} <= s, t)
        lines = [l for l in t.splitlines() if re.search(r'\bop602\b', l)]
        self.assertTrue(any('FLAGTRUE' in l for l in lines) and sum('FLAG0, #0x1' in l for l in lines) >= 2, t)

    def test_cstexread_staging_equals_apples(self):                # INTEGRATION.md 015: the compute Load of win/apps/d3d12tri/scenes/cstexread_cs.hlsl = Apple's program (oracle) in window, tokens and forms
        s, t = ids(os.path.join('..', '..', '..', '..', 'win', 'apps', 'd3d12tri', 'scenes', 'cstexread_cs.hlsl'), 'cs_6_0')
        b = [l.split(';')[-1].strip() for l in t.splitlines()]
        self.assertRegex(t, r'op612 U0/4, #0x0, #0x1100000, R\d+, #0x[0-9a-f]+ +; copy \(P\) ; [0-9a-f]{8}\n', t)   # 4-byte form, wait token 1, produce token 1
        self.assertRegex(t, r'op612 U1/4, #0x0, #0x2100000, R\d+, #0x[0-9a-f]+ +; copy \(P\) ; [0-9a-f]{8}\n', t)
        self.assertRegex(t, r'op16445 R\d+_R\d+_R\d+_R\d+, #0x201100000, #0x80000001e904, #0x0, #0x0, U0/8, #0x0, #0x0, U2/8, #0x0, #0x0, U0/8, #0x100010', t)
        self.assertRegex(t, r'op17360 R\d+_R\d+_R\d+_R\d+, #0x1000010, #0x200008f2, U4/8', t)

    def test_csimgwrite_store_equals_apples(self):               # IMGSTORE.md 6: the image store of csimgwrite = Apple's oracle program's store (window U0/32, defaulted alpha 0.0: 7 staged words); old = U24/32
        s, t = ids(os.path.join('..', '..', '..', '..', 'win', 'apps', 'd3d12tri', 'scenes', 'csimgwrite_cs.hlsl'), 'cs_6_0')
        b = [l.split(';')[-1].strip() for l in t.splitlines()]
        for w in (0, 1, 2, 3, 6):
            self.assertRegex(t, r'op612 U%d/4, #0x0, #0x100000, R\d+' % w, t)
        self.assertNotRegex(t, r'U(7|2[4-9]|3[01])/4', t)
        s, t = ids(os.path.join('..', '..', '..', '..', 'win', 'apps', 'd3d12tri', 'scenes', 'csimgwrite_cs.hlsl'), 'cs_6_0', {'AGX3C_IMGST_OLD': '1'})
        self.assertRegex(t, r'op11840 #0x1000000, #0x20405200004, U0/8, #0x0, #0x0, U24/32, #0x100010', t)

    def test_csarrld_window_equals_apples(self):                   # INTEGRATION.md 015 / M2-PREP 55: the array Load stages at U0/16 (U16/16 left the result registers unwritten on the M5)
        s, t = ids(os.path.join('..', '..', '..', '..', 'win', 'apps', 'd3d12tri', 'scenes', 'csarrld_cs.hlsl'), 'cs_6_0', {'AGX3C_ARRAY_CLAMP': '1'})
        self.assertRegex(t, r'op14741 U3/4, #0x0, #0x100000, #0x4, ', t)
        self.assertRegex(t, r'op16445 R2_R3_R4_R5, #0x201100000, #0x80008001e904, #0x0, #0x0, U0/8, #0x0, #0x0, U2/8, #0x0, #0x0, U0/16, #0x100010 +; 2f061a00458060290008', t)   # = capture 2-708d6d41@006e with R2

    def test_discard_alpha_frame_equals_apples(self):              # INTEGRATION.md 015 / 026: oracle da_ps frame (s19_oracle/da_ps.ps.bin = Apple's program for the same HLSL)
        s, t = ids(os.path.join('..', '..', '..', '..', 'win', 'apps', 'd3d12tri', 'scenes', 'da_ps.hlsl'), 'ps_6_0')
        apple = subprocess.run([PY, DIS, os.path.join(HERE, 's19_oracle', 'da_ps.ps.bin')], capture_output=True, text=True).stdout
        ours_f, apple_f = discard_frame(t), discard_frame(apple)
        self.assertEqual(len(ours_f), 9, t)
        self.assertEqual([o for o, _, _ in ours_f], [o for o, _, _ in apple_f], t + apple)
        for (o, a, b), (_, a2, b2) in zip(ours_f, apple_f):
            if o == '10713':                                       # the fourth source: Apple's constant-block half U0/2 (= 0x0100, see below), ours a register half
                self.assertEqual(a.rsplit(',', 2)[0], a2.rsplit(',', 2)[0], (a, a2))
                self.assertRegex(a2, r', U0/2, #0x0$')
                self.assertRegex(a, r', RL, #0x10$')
            else:
                self.assertEqual(a, a2, (o, t, apple))           # operands equal but for register numbers (cc, operand order, halves, cutoff code, tokens, waits)
            if not re.search(r'\bR', a):
                self.assertEqual(b, b2, (o, a))                    # register-free instructions (pixwait, cmsk, pixrel) byte-identical
        z = re.search(r'op10713 R\d+H, .*, R(\d+)L, #0x10 ', t).group(1)
        T = re.search(r'op14981 R(\d+)L, #0x100000, SR_INSTVAL', t).group(1)
        self.assertRegex(t, r'op11089 R%sH, #0x1000020, #0x0, R%sL, ' % (T, T), t)   # T.H = f(T.L)
        M = re.search(r'op11095 R(\d+)L, #0x20, R%sL, #0x10, R%sH, ' % (T, T), t).group(1)
        self.assertRegex(t, r'op10713 R%sH, ' % M, t)              # M.H = the select
        self.assertRegex(t, r'op612 U0/4, #0x0, #0x100000, R%s, #0x10 ' % M, t)   # U0 <- M, read by cmsk
        a = re.search(r'op10713 R\d+H, #0x20, #0x1, R(\d+), ', t).group(1)
        self.assertRegex(t, r'op3248 R%s, #0x20, R\d+, #0x10, R\d+, #0x10, #0x0, #0x4 ' % a, t)   # the compared value is the interpolated alpha (varying component 4 = COLOR0.w)
        self.assertRegex(t, r'op12715 R%s, #0x0, #0x100 ' % z, t)  # Z.L = 0x0100 (0 kills every pixel: M2-PREP 62 / 65)

    def test_discard_keep_half_is_apples_constant(self):           # INTEGRATION.md 026: Apple's driver gives the fourth source from the pipeline constant block (D-heap +0x160)
        cap = './scratch/agxcap-m5-2026-11-24/scenesG'
        if not os.path.isdir(cap):
            self.skipTest('capture G not available')
        sys.path.insert(0, os.path.join(HERE, '..', '..', '..', '..'))
        from tools.agxgen.capture import Scene
        for name, half in (('g_c_discard', 'U7/2'), ('g_c_discard_vary', 'U3/2')):
            sc = Scene(os.path.join(cap, name))
            self.assertEqual(sc.read(0x10000040160, 4), bytes.fromhex('00010000'), name)   # low half 0x0100
            t = subprocess.run([PY, os.path.join(HERE, '..', 'dismetallib.py'), os.path.join(cap, name, 'pipelines.metallib')], capture_output=True, text=True).stdout
            self.assertRegex(t, r'op10693 R\d+H, .*, %s, #0x0 ' % half, name)

    def test_umod_of_a_vector_component(self):                     # INTEGRATION.md 015: gpubench vs_draw refused `nir op umod` (the source was .x of a vec4 load_ubo)
        s, t = ids('hlsl_umod_vs.hlsl', 'vs_6_0')
        self.assertIn(11724, s, t)                                 # umulhi of the magic-number division by 100

    def test_sin_cos_is_apples_sequence_and_matches_the_m5(self):  # INTEGRATION.md 016.1: gpubench ps_alu refused `nir op fsin`
        s, t = ids('hlsl_sincos_cs.hlsl', 'cs_6_0')
        self.assertEqual(len(re.findall(r'\bop3968 ', t)), 2, t)   # the primitive, once for sin and once for cos
        self.assertEqual(len(re.findall(r'op12290 R\d+, #0x0, #0xf, ', t)), 4, t)   # the quadrant bit tests
        self.assertIn('#0x30, R', t)                               # op1028 1 - |r|
        r = subprocess.run([sys.executable, os.path.join(HERE, 'test_trig.py')], capture_output=True, text=True,
                           env=dict(os.environ, AGX3_OUT=os.path.dirname(COV), DXC=DXC))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)

    def test_pixel_loop_pixwait_first_and_terminates(self):       # INTEGRATION.md 020: gpubench alu_1080p hung the M5 (M2-PREP 63)
        r = subprocess.run([PY, os.path.join(HERE, 'test_ps_loop.py')], capture_output=True, text=True,
                           env=dict(os.environ, AGX3_OUT=os.path.dirname(COV), DXC=DXC))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)

    def test_threadgroup_atomics_all_codes_and_with_result(self):  # CAPTURE-G-COMPILER.md 17.2: op12636 codes 4..a, op12668 with a result (oracle rows capg_rows_tga2.tsv)
        r = subprocess.run([BYTES, os.path.join(HERE, 'capg_rows_tga2.tsv')], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout)
        self.assertRegex(r.stdout, r'rows (\d+) equal \1')
        r = subprocess.run([sys.executable, os.path.join(HERE, 'test_tgatom2.py')], capture_output=True, text=True,
                           env=dict(os.environ, AGX3CC=os.path.join(os.path.dirname(COV), 'agx3cc'), AGXORACLE_DXC=DXC))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)

    def test_rw_store_coordinates_clamped_with_the_array_word(self):  # CAPTURE-G-COMPILER.md 17.3 (INTEGRATION 026.6 item 2): Apple's op12489 umin of x / y against one hidden word
        s, t = ids('s17_oracle/csimgwrite_cs.hlsl', 'cs_6_0', {'AGX3C_ARRAY_CLAMP': '1'})
        cl = re.findall(r'op12300 R(\d+), #0x0, #0x9, R(\d+), #0x10, U(\d+)/4, #0x0, R\d+, #0x10, U(\d+)/4, #0x0', t)
        self.assertEqual(len(cl), 2, t)
        self.assertTrue(all(a[2] == a[3] == cl[0][2] for a in cl), t)       # both coordinates against the same word
        s0, t0 = ids('s17_oracle/csimgwrite_cs.hlsl', 'cs_6_0', {'AGX3C_ARRAY_CLAMP': '0'})
        self.assertNotIn(12300, s0, t0)

    def test_nest_amounts_apple(self):                             # CAPTURE-G-COMPILER.md 18: AGX3C_NEST_APPLE (if #1, loop #2, op593 breaks, loop-exit phis), interpreter (counter model) + Apple's forms
        r = subprocess.run([BYTES, os.path.join(HERE, 'capg_rows_nest.tsv')], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout)
        self.assertRegex(r.stdout, r'rows (\d+) equal \1')
        r = subprocess.run([sys.executable, os.path.join(HERE, 'test_nest_apple.py')], capture_output=True, text=True, env=dict(os.environ, AGX3COV=COV, DXC=DXC))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)

if __name__ == '__main__':
    unittest.main()
