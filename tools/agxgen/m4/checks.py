#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""generator-side checks of a combination (before anything is packed)

 (a) footprint:  re-decode the built pass (`shifted.built_roundtrip`: encode the built image, decode it again) for the combination AND for its base captured scene, and list the typed
     fields that differ.  Allowed: only those of the properties the combination changes (`footprint.json`, measured on captured pairs; `Combo.props`).  Result: observed / allowed / unexplained.
 (b) shifted:    the shifted-address round trip of the combination alone (the redecoded pass equals the built one, blob site bytes masked)
"""
import json
import os
import sys

from tools.agxgen import blobstore, build as B, decode as DEC, scenedesc, shifted as SH, scoreboard as SB
from tools.agxgen.m4 import footprint, make, probe


def exclude_nongenerated():
    allsc = set(f[:-5] for f in os.listdir(probe.SCENES) if f.endswith('.json'))
    return tuple(sorted(allsc - set(probe.generated_scenes())))


EXCLUDE = None


def build_dict(d, name=None):
    """Built of a description dict; donors are restricted to scenes the builder reproduces (GENERATED snapshot).  Builder bug worked around here (recorded in M4.md): with the default
    submission context a pass with several trailer entries (MSAA: surface + resolve; MRT) gets trailer_header.count = n but ONE entry (build._submit zips the entries with the default
    slot ids (slot,)), so its encoded image cannot be decoded; the caller's context then names one slot id per entry, as the capture-derived contexts do."""
    global EXCLUDE
    if EXCLUDE is None:
        EXCLUDE = exclude_nongenerated()
    b = probe.build_dict(d, exclude=EXCLUDE)
    n = b.pass_.submit.trailer_header.count
    if len(b.pass_.submit.entries) != n:
        ctx = B.Ctx(pass_id=B.DEFAULT_CTX.pass_id, slot_id=B.DEFAULT_CTX.slot_id, slot_ids=tuple(B.DEFAULT_CTX.slot_id + i for i in range(n)))
        b = probe.build_dict(d, exclude=EXCLUDE, ctx=ctx)
        b.ctx_workaround = True
    return b


def build_combo(name, desc=None):
    d = desc if desc is not None else make.description(name)
    return d, build_dict(d, name)


def build_base(name):
    global EXCLUDE
    if EXCLUDE is None:
        EXCLUDE = exclude_nongenerated()
    c = make.COMBOS[name]
    return build_dict(probe.scene_dict(c.nearest or c.base))


def redecoded(built):
    img, p2, amap = SH.built_roundtrip(built)
    return p2


PRIMITIVE_COUNT_PROPS = {'draw.counts', 'vertex_data', 'draw.number', 'draw.primitive'}
FLAG_GROUP = 'submit.user.tile_bg_program_flag'


def check_a(name, built=None, base_built=None):
    """dict(observed [groups], allowed [groups], unexplained [groups], weak [props with a builder-derived footprint], n_fields)"""
    c = make.COMBOS[name]
    fp = footprint.load()
    desc = make.description(name)
    built = built or build_combo(name, desc)[1]
    base_built = base_built or build_base(name)
    pc, pb = redecoded(built), redecoded(base_built)
    diffs = B.leaf_diff(pc, pb)
    observed = sorted({SB.group_of(p, f) for p, f, a, b in diffs})
    props = sorted(footprint.props_diff(desc, probe.scene_dict(c.nearest or c.base)))
    allowed_c, allowed_all, weak = set(), set(), []
    for p in props:
        e = fp.get(p)
        if p == 'vertex_data':                 # the inline buffer size moves the constants-pool offsets and the vertex counts of the stream parts: the footprint of the draw counts
            e = fp.get('draw.counts')
        if e is None:
            weak.append(p + ' (no footprint)')
            continue
        allowed_c.update(e['captured_groups'])
        allowed_all.update(e['groups'])
        if not e['captured_npairs']:
            weak.append(p)
    allowed_all.update(c.allow)                  # per-combination allowance with a stated reason (make.py, Combo.allow)
    if set(props) & PRIMITIVE_COUNT_PROPS:
        allowed_all.add(FLAG_GROUP)             # rule tile_bg_program_flag (hardware fact): the flag follows the pass's primitive count, a builder-derived field of these properties
    unexplained = sorted(g for g in observed if g not in allowed_all)
    by_builder = sorted(g for g in observed if g not in allowed_c and g in allowed_all)
    return dict(props=props, observed=observed, allowed=sorted(allowed_all), unexplained=unexplained, builder_only=by_builder, weak=weak, n_fields=len(diffs))


def check_b(name, built=None):
    """True when the shifted round trip of the combination decodes to the same pass (blob site bytes masked)"""
    built = built or build_combo(name)[1]
    img, p2, amap = SH.built_roundtrip(built)
    d = DEC.diff_pass(SH.masked(built.pass_), SH.masked(p2), ignore=())
    return not d, [str(x)[:100] for x in d[:5]]
