# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""fix pass 1, review B5 / B6: user-block flag rules checked against every capture of corpus 3"""
import os

import pytest

import rules
import scenecache
import scenedesc
import decode as DEC
import scoreboard as SB
from corpus import needs_data


def _scenes():
    for name in SB.scene_names():
        d = scenedesc.load(os.path.join(SB.SCENES, name + '.json'))
        try:
            s = scenecache.load(os.path.join(scenecache.ROOTS['3'], name))
        except Exception:
            continue
        yield name, d, DEC.decode_pass(s, canonical=True).submit.user


_CACHE = []


def corpus():
    if not _CACHE:
        _CACHE.extend(_scenes())
    return _CACHE


@needs_data
def test_flag_645_census():
    """hardware fact: byte +0x645 bit 0 is 1 exactly when EVERY attachment is Load + Store (r2_clrds_CL / r2_clrds_LC have one Load + Store attachment and read 0)"""
    bad = [(n, rules.flag_645(d), u.load_store_flag_645) for n, d, u in corpus() if rules.flag_645(d) != u.load_store_flag_645]
    assert bad == []


def test_flag_645_all_not_any():
    class A(object):
        def __init__(self, load, store):
            self.load, self.store = load, store

    class T(object):
        pass

    class D(object):
        pass
    d = D()
    d.targets = T()
    d.targets.color = [A('load', 'store')]
    d.targets.depth = A('clear', 'store')
    d.targets.stencil = None
    assert rules.flag_645(d) == 0
    d.targets.depth = A('load', 'store')
    assert rules.flag_645(d) == 1
    d.targets.color = []
    d.targets.depth = None
    assert rules.flag_645(d) == 0                       # no attachment at all: nothing is loaded and stored


@needs_data
def test_f247_one_rule_for_draw_and_clear_passes():
    """review B6: the no-draw branch of rules.f247_flag said '>= 255x255' while buildclear used sum(clear launches) < 63; one rule now, taking the launch counts of the TA clear"""
    import buildclear
    n = 0
    for name, d, u in corpus():
        if d.draws:
            assert rules.f247_flag(d) == u.f247_flag, name
            continue
        try:
            pl = buildclear.ClearPlan(d)
        except Exception:
            continue
        n += 1
        assert rules.f247_flag(d, launches=pl.launches) == u.f247_flag, name
    assert n > 30
    nodraw = [d for name, d, u in corpus() if not d.draws][0]
    with pytest.raises(rules.NotSupported):
        rules.f247_flag(nodraw)                         # a pass without draws has no rule without the clear launch counts: no silent value
