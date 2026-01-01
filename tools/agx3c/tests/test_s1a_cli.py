# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The interface for the generator: `python3 -m tools.agx3c.frag fragment SRC.glsl --rt-format F -o DIR` and the products in ./scratch/agx3c-build/s1 (docs/FRAGMENT.md section 5)."""
import hashlib
import json
import os
import subprocess
import sys

import pytest

from test_s1a_common import GLSL, ROOT, SCRATCH, agx3c_bin, frag_bin, needs_bb, needs_glslang  # noqa: F401
from tools.agx3c.frag import products as PR

pytestmark = [needs_bb, needs_glslang]
KEYS = {'name', 'stage', 'rt_format', 'source', 'source_sha256', 'consts', 'record_size', 'record_sha256', 'main_size', 'main_sha256', 'end_offset', 'ninstr', 'registers', 'uvst', 'outputs',
        'varyings', 'uniforms', 'pack_codes', 'schedule', 'precedent', 'unproven', 'bytes', 'own_encoder', 'legalized_hint_words'}


def run_cli(*args):
    env = dict(os.environ, PYTHONDONTWRITEBYTECODE='1')
    return subprocess.run([sys.executable, '-m', 'tools.agx3c.frag', *map(str, args)], capture_output=True, text=True, cwd=str(ROOT.parent.parent), env=env)


def test_cli_writes_the_four_files_and_the_json_interface(frag_bin, tmp_path):
    r = run_cli('fragment', GLSL / 'fs_vary.frag', '--rt-format', 'rgba8_unorm', '-o', tmp_path)
    assert r.returncode == 0, r.stderr
    for ext in ('.fs.s', '.fs.generic.s', '.fs.rec.bin', '.fs.json'):
        assert (tmp_path / ('fs_vary' + ext)).exists(), ext
    m = json.loads((tmp_path / 'fs_vary.fs.json').read_text())
    assert KEYS <= set(m), KEYS - set(m)
    assert m['stage'] == 'fragment' and m['uvst'] == 0 and m['outputs'] == 1 and m['record_size'] == 0x140
    assert [v['slot'] for v in m['varyings']] == [1, 2, 3, 4] and all(v['location'] == 0 for v in m['varyings']) and [v['component'] for v in m['varyings']] == [0, 1, 2, 3]
    assert m['uniforms'] == [] and m['registers'] == 5 or m['registers'] >= 1
    rec = (tmp_path / 'fs_vary.fs.rec.bin').read_bytes()
    assert hashlib.sha256(rec).hexdigest() == m['record_sha256'] and len(rec) == m['record_size']
    assert hashlib.sha256(open(GLSL / 'fs_vary.frag', 'rb').read()).hexdigest() == m['source_sha256']
    assert not (tmp_path / 'fs_vary.fs.own.rec.bin').exists(), 'no twin unless the own encoder emits a long form'
    assert 'no long form' in m['own_encoder']


def test_uniform_constants_are_listed_for_the_generator(frag_bin, tmp_path):
    r = run_cli('fragment', GLSL / 'fs_layer.frag', '--rt-format', 'rgba8_unorm', '--consts', 'uniform', '-o', tmp_path)
    assert r.returncode == 0, r.stderr
    m = json.loads((tmp_path / 'fs_layer.fs.json').read_text())
    import struct
    vals = [struct.unpack('<f', struct.pack('<I', int(u['bits'], 16)))[0] for u in m['uniforms']]
    assert [u['u'] for u in m['uniforms']] == [0, 1, 2] and [round(v, 3) for v in vals] == [0.2, 0.4, 0.9]
    assert m['schedule']['adopted_from_capture'] == 'code/6a06918f9959eaaf'


def test_no_snap_gives_the_back_end_listing(frag_bin, tmp_path):
    r = run_cli('fragment', GLSL / 'fs_vary.frag', '--rt-format', 'rgba8_unorm', '--no-snap', '-o', tmp_path)
    assert r.returncode == 0, r.stderr
    m = json.loads((tmp_path / 'fs_vary.fs.json').read_text())
    assert m['schedule']['adopted_from_capture'] is None and m['main_size'] == 152
    ref = json.loads((SCRATCH / 'fs_vary' / 'fs_vary.fs.json').read_text()) if (SCRATCH / 'fs_vary' / 'fs_vary.fs.json').exists() else None
    if ref:
        assert ref['main_sha256'] != m['main_sha256'] or ref['schedule']['adopted_from_capture'] is None


def test_compiles_are_deterministic(frag_bin, tmp_path):
    shas = []
    for i in range(2):
        r = run_cli('fragment', GLSL / 'float10.frag', '--rt-format', 'rgba8_unorm', '-o', tmp_path / str(i))
        assert r.returncode == 0, r.stderr
        shas.append(json.loads((tmp_path / str(i) / 'float10.fs.json').read_text())['record_sha256'])
    assert shas[0] == shas[1]


def test_the_products_for_the_generator(frag_bin, tmp_path):
    rows = PR.build(str(tmp_path))
    names = [r[0] for r in rows]
    assert names[:2] == ['t0_const', 'const_ctl'] and {'vary', 'vary_swizzle', 'float10', 'branch', 'loop'} <= set(names)
    for n in names:
        for ext in ('.fs.s', '.fs.rec.bin', '.fs.json'):
            assert (tmp_path / (n + ext)).exists()
    # the control is the captured fs_min record (byte for byte), the t0 product is the spike's
    from tools.agx3c.frag import captures as CAP
    from tools.agx3c.frag import record as REC
    ctl = CAP.snapshot()['programs']['code/691bc61bec028d0a']
    assert (tmp_path / 'const_ctl.fs.rec.bin').read_bytes() == REC.code_record(bytes.fromhex(ctl['main']), bytes.fromhex(ctl['pre']))
