# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import sys, os, json
sys.path.insert(0, './scratch/mscolor4/tool')
import agxoracle as A
A.DISMETALLIB = './scratch/agx-mscolor4-wt/tools/agx3c/capg/dismetallib.py'
msl = open('./scratch/mscolor4/cases.metal').read()
M = {
 'alpha':[0,4,5,0,1,5], 'add':[0,1,1,0,1,1], 'pre':[0,1,5,0,1,5], 'sub':[1,4,1,1,1,1], 'rsub':[2,4,1,2,1,1],
 'min':[3,1,1,3,1,1], 'max':[4,1,1,4,1,1], 'mul':[0,6,0,0,8,0], 'bc':[0,11,12,0,4,5], 'sat':[0,10,1,0,1,1],
 'inv':[0,5,4,0,5,4], 'dstc':[0,0,2,0,0,4], 'oneonly':[0,1,0,0,1,0], 'zero':[0,0,1,0,0,1],
}
R = 'RGBA8Unorm'
cases = []
for n in (1, 4):
    S = '_s%d' % n
    def add(name, fn, colors, blends=None, wm=None):
        p = {'kind': 'render', 'vertex': 'vs', 'fragment': fn, 'colors': colors, 'samples': n}
        if blends: p['blends'] = blends
        if wm: p['wmasks'] = wm
        cases.append(A.make_job(name + S, msl, [p]))
    pass
    p8 = {'kind':'render','vertex':'vs8','fragment':'fm8','colors':[R],'samples':n,'blends':[M['alpha']]}
    cases.append(A.make_job('x_m8'+S, msl, [p8]))
    p8 = {'kind':'render','vertex':'vs8','fragment':'fm8b','colors':[R],'samples':n,'blends':[M['alpha']]}
    cases.append(A.make_job('x_m8b'+S, msl, [p8]))
    p8 = {'kind':'render','vertex':'vs8','fragment':'fm8','colors':[R],'samples':n,'blends':[M['add']]}
    cases.append(A.make_job('x_m8add'+S, msl, [p8]))
    add('x_m2a', 'm2v', [R,R], blends=[M['alpha'], M['add']])
    add('x_m2b', 'm2v', [R,R], blends=[M['pre'], M['alpha']])
    add('x_m4', 'm4v', [R,R,R,R], blends=[M['alpha'], M['add'], M['pre'], M['alpha']])
    add('x_alpha_f16_p', 'fv', ['RGBA16Float'], blends=[M['pre']])
    add('x_srcz', 'fv', [R], blends=[[0,4,0,0,4,0]])
    add('x_oneonly_f16', 'fv', ['RGBA16Float'], blends=[M['oneonly']])
    add('x_srcz_wm', 'fv', [R], blends=[[0,4,0,0,4,0]], wm=[7])
    add('w_alpha', 'fv2', [R], blends=[M['alpha']])
out = sys.argv[1]
res = A.run_jobs(cases, {j['name'] + '.msl': msl for j in cases}, out)
for j in cases: print(j['name'], str(res[j['name']])[:80])
A.post(out, [j['name'] for j in cases])
