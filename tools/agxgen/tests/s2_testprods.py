# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""synthetic compiler products for the s2b tests: records the tests make themselves from captured listings through the black box (NOT products of tools/agx3c; labelled in their json)"""
import hashlib
import json
import os
import re
import shutil
import sys

sys.path.insert(0, os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', '..')))
from tools.agxgen import blobstore, s1, s2  # noqa: E402
from tools.agx3c.asm import blackbox as BB  # noqa: E402


def put(d, name, stage, rec, glsl, listing, extra=None):
    st = {'fragment': 'fs', 'vertex': 'vs'}[stage]
    open(os.path.join(d, '%s.%s.rec.bin' % (name, st)), 'wb').write(rec)
    ext = 'frag' if stage == 'fragment' else 'vert'
    src = os.path.join(d, '%s.%s' % (name, ext))
    open(src, 'w').write(glsl)
    open(os.path.join(d, '%s.%s.s' % (name, st)), 'w').write(listing)
    meta = dict(stage=stage, name=name, source=src, source_sha256=hashlib.sha256(glsl.encode()).hexdigest(), note='TEST product made by tests/s2_testprods.py (hand-assembled), not compiler output')
    meta.update(extra or {})
    json.dump(meta, open(os.path.join(d, '%s.%s.json' % (name, st)), 'w'))


def captured(scene, stage):
    base = blobstore.Store().load()
    m = base.scenes[scene]
    p = m['pipelines'][0]
    nm = m['items'][p['fs_code' if stage == 'fragment' else 'vs_code']]['name']
    return base.payload(nm)


MRTSWAP_GLSL = ('#version 450\nlayout(location = 0) in vec4 col;\nlayout(location = 1) in vec2 uv;\nlayout(location = 0) out vec4 c0;\nlayout(location = 1) out vec4 c1;\n'
                'layout(location = 2) out vec4 c2;\nlayout(location = 3) out vec4 c3;\n'
                'void main() { c0 = col.gbra; c1 = col; c2 = vec4(uv, 0.25, 1.0); c3 = vec4(0.1, 0.2, 0.3, 0.4); }\n')


def make_mrtswap(d):
    """fs_mrt with the registers of the target-0 and target-1 stores exchanged (c0 = col.gbra, c1 = col)"""
    rec = captured('r_mrt4', 'fragment')
    pre, main = s1.split_record(rec)
    items = s2.program_items(main)
    lines = []
    for (k, off, ln, t, b) in items:
        if t.startswith('op13971 R1,'):
            t = t.replace('op13971 R1,', 'op13971 R0,', 1)
        elif t.startswith('op13971 R0,'):
            t = t.replace('op13971 R0,', 'op13971 R1,', 1)
        lines.append(t)
    main2 = BB.tool_asm('\n'.join(lines) + '\n')
    assert len(main2) == len(main)
    put(d, 'mrtswap', 'fragment', s1.code_record(main2, pre), MRTSWAP_GLSL, '; TEST hand-written: fs_mrt with the target 0 / 1 stores exchanged\n' + '\n'.join(lines) + '\n')


SPIKE_VERT = '#version 450\nlayout(location=0) in vec4 pos;\nvoid main() { gl_Position = vec4(pos.xy * pos.z, pos.z, pos.w); }\n'


def make_spike(d, scratch):
    s2.vs_spike(scratch)
    put(d, 'spike', 'vertex', open(os.path.join(scratch, 's2_vs_spike_own.vs.rec.bin'), 'rb').read(), SPIKE_VERT, open(os.path.join(scratch, 's2_vs_spike_own.vs.s')).read())
