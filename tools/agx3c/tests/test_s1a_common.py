# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Shared fixtures of the s1a tests (the fragment stage, tools/agx3c/frag, docs/FRAGMENT.md).

Needs: the Mesa build + `make be` (the `agx3c` binary: fixture `agx3c_bin` of test_s1_common), glslangValidator, the black box assembler. Each skips with its reason when missing.
Products go to ./scratch/agx3c-scratch-s1a/ (never /tmp).
"""
import os
import shutil
from pathlib import Path

import pytest

from test_s1_common import OUT, ROOT, agx3c_bin, need_mesa  # noqa: F401
from tools.agx3c.asm import blackbox as BB
from tools.agx3c.frag import captures as CAP

GLSL = ROOT / 'frag' / 'glsl'
SCRATCH = Path(os.environ.get('AGX3C_S1A_SCRATCH', './scratch/agx3c-scratch-s1a')) / 'pytest'
SPIKE = Path('./scratch/agxgen/s1')

# source name -> (capture item it re-emits, constants policy)
REEMIT = {
    'fs_min': ('code/691bc61bec028d0a', 'ldimm'),
    'fs_const': ('code/691bc61bec028d0a', 'ldimm'),
    'fs_min2': ('code/6126c706587cdf67', 'ldimm'),
    'fs_vary': ('code/e903c53751da5bb3', 'ldimm'),
    'fs_pos': ('code/b350b6bfe17f3b02', 'ldimm'),
    'fs_front': ('code/4af078dad9100bc9', 'ldimm'),
    'fs_layer': ('code/6a06918f9959eaaf', 'uniform'),
}
OTHERS = {'t0_const': 'ldimm', 'const_other': 'ldimm', 'vary_swizzle': 'ldimm', 'vary_half': 'ldimm', 'float10': 'ldimm', 'branch': 'ldimm', 'loop': 'ldimm'}
ALL = dict({k: v[1] for k, v in REEMIT.items()}, **OTHERS)

needs_bb = pytest.mark.skipif(not BB.available()[0], reason=BB.available()[1] or 'black box present')
needs_glslang = pytest.mark.skipif(shutil.which(os.environ.get('GLSLANG', 'glslangValidator')) is None, reason='glslangValidator absent')

_cache = {}


@pytest.fixture(scope='session')
def frag_bin(agx3c_bin):
    os.environ['AGX3C_BIN'] = str(agx3c_bin)
    return agx3c_bin


def compiled(name, consts=None, fmt='rgba8_unorm'):
    """-> the json dict of compile_fragment for frag/glsl/NAME.frag (cached); files under SCRATCH/NAME"""
    from tools.agx3c.frag import compile as C
    key = (name, consts, fmt)
    if key not in _cache:
        SCRATCH.mkdir(parents=True, exist_ok=True)
        _cache[key] = C.compile_fragment(str(GLSL / (name + '.frag')), fmt, str(SCRATCH / name), name=name, consts=consts or ALL.get(name, 'ldimm'))
    return _cache[key]


def listing_of(meta):
    return [l for l in open(meta['files']['listing']).read().splitlines() if l.split(';')[0].strip()]


def generic_of(meta):
    return [l for l in open(meta['files']['listing'].replace('.fs.s', '.fs.generic.s')).read().splitlines() if l.split(';')[0].strip()]
