# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import sys, os, json
sys.path.insert(0, './scratch/mscolor2/tool')
import agxoracle as A
A.DISMETALLIB = './scratch/agx-mscolor2-wt/tools/agx3c/capg/dismetallib.py'
msl = open('./scratch/mscolor2/cases.metal').read()
ALPHA = [0,4,5,0,1,5]   # add, srcA, 1-srcA ; alpha: add one, 1-srcA
ADD = [0,1,1,0,1,1]
PRE = [0,1,5,0,1,5]
SUB = [1,4,1,1,1,1]     # reverse? (1 = subtract)
R = 'RGBA8Unorm'
cases = []   # (name, fn, colors, depth, blends, wmasks, a2c)
for n in (1, 4):
    S = '_s%d' % n
    def add(name, fn, colors, depth=None, blends=None, wm=None, a2c=False):
        p = {'kind': 'render', 'vertex': 'vs', 'fragment': fn, 'colors': colors, 'samples': n}
        if depth: p['depth'] = depth
        if blends: p['blends'] = blends
        if wm: p['wmasks'] = wm
        if a2c: p['a2c'] = True
        cases.append(A.make_job(name + S, msl, [p]))
    add('plain', 'f4', [R])
    add('bl_alpha', 'f4', [R], blends=[ALPHA])
    add('bl_add', 'f4', [R], blends=[ADD])
    add('bl_pre', 'f4', [R], blends=[PRE])
    add('bl_alpha_v', 'fv', [R], blends=[ALPHA])
    add('bl_alpha_f16', 'f4', ['RGBA16Float'], blends=[ALPHA])
    add('wm_rgb', 'f4', [R], wm=[7])
    add('wm_r', 'f4', [R], wm=[8])
    add('wm_rb', 'f4', [R], wm=[8|2])
    add('wm_a', 'f4', [R], wm=[1])
    add('wm_rgb_blend', 'f4', [R], blends=[ALPHA], wm=[14])
    add('m2', 'm2', [R, R])
    add('m4', 'm4', [R, R, R, R])
    add('m2_bl1', 'm2', [R, R], blends=[ALPHA, []])
    add('m2_bl2', 'm2', [R, R], blends=[ALPHA, ADD])
    add('m2_wm', 'm2', [R, R], wm=[14, 15])
    add('dep_out', 'fdep', [R], depth='Depth32Float')
    add('dep_outv', 'fdepv', [R], depth='Depth32Float')
    add('dep_only', 'fdonly', [], depth='Depth32Float')
    add('dep_f4', 'f4', [R], depth='Depth32Float')
    add('dep_bl', 'f4', [R], depth='Depth32Float', blends=[ALPHA])
    add('disc', 'fdisc', [R])
    add('discv', 'fdiscv', [R])
    add('disc_dep', 'fdisc', [R], depth='Depth32Float')
    add('disc_m2', 'm2disc', [R, R])
    add('disc_bl', 'fdisc', [R], blends=[ALPHA])
    add('depdisc', 'fdepdisc', [R], depth='Depth32Float')
    add('clip', 'fclip', [R])
    add('a2c', 'f4', [R], a2c=True)
    add('a2c_v', 'fv', [R], a2c=True)
    add('a2c_bl', 'f4', [R], a2c=True, blends=[ALPHA])
    add('a2c_dep', 'f4', [R], a2c=True, depth='Depth32Float')
    add('a2c_m2', 'm2', [R, R], a2c=True)
out = sys.argv[1]
res = A.run_jobs(cases, {j['name'] + '.msl': msl for j in cases}, out)
for j in cases: print(j['name'], str(res[j['name']])[:100])
A.post(out, [j['name'] for j in cases])
