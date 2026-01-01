# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Shared helpers of the s2a tests (the s2 design: float compares, several targets, vertex / texture / discard templates, docs/FRAGMENT.md, docs/VERTEX.md).

Products go to ./scratch/agx3c-scratch-s2a/pytest (never /tmp). Same skips as the s1a tests (binary, glslang, black box)."""
import os
from pathlib import Path

import pytest

from test_s1a_common import CAP, GLSL, agx3c_bin, frag_bin, needs_bb, needs_glslang  # noqa: F401
from test_s1_common import OUT, ROOT  # noqa: F401

SCRATCH = Path(os.environ.get('AGX3C_S2A_SCRATCH', './scratch/agx3c-scratch-s2a')) / 'pytest'
_cache = {}


def compiled(name, consts='ldimm', fmt='rgba8_unorm'):
    from tools.agx3c.frag import compile as C
    key = (name, consts, fmt)
    if key not in _cache:
        SCRATCH.mkdir(parents=True, exist_ok=True)
        _cache[key] = C.compile_fragment(str(GLSL / (name + '.frag')), fmt, str(SCRATCH / name), name=name, consts=consts)
    return _cache[key]


def listing_lines(meta):
    return [l for l in open(meta['files']['listing']).read().splitlines() if l.split(';')[0].strip()]


def host_check(name, meta, **kw):
    from tools.agx3c.frag import check as CH
    info = {'varyings': meta['varyings'], 'uniforms': meta['uniforms']}
    return CH.check(open(str(GLSL / (name + '.frag'))).read(), listing_lines(meta), info, **kw)
