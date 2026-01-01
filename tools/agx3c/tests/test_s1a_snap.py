# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Capture-schedule adoption (frag/snap.py): isomorphism of data-flow graphs, data substitution, and what must NOT match."""
import random

from tools.agx3c.frag import captures as CAP
from tools.agx3c.frag import snap as S

VARY = CAP.snapshot()['programs']['code/e903c53751da5bb3']['listing']
MIN = CAP.snapshot()['programs']['code/691bc61bec028d0a']['listing']
CAPS = CAP.snapshot()['programs']


def strip(ls):
    return [l.split(';')[0].strip() for l in ls]


def graph(ls):
    return S.build_graph(S.parse_listing(strip(ls)))


def test_a_listing_matches_itself():
    for item in ('code/e903c53751da5bb3', 'code/b350b6bfe17f3b02', 'code/4af078dad9100bc9', 'code/691bc61bec028d0a'):
        g = graph(CAPS[item]['listing'])
        assert S.isomorphic(g, g) == list(range(len(g)))


def rename(ls, perm):
    import re
    out = []
    for l in strip(ls):
        out.append(re.sub(r'\bR(\d+)([LH]?)\b', lambda m: 'R%d%s' % (perm[int(m.group(1))], m.group(2)), l))
    return out


def test_register_renaming_and_hint_words_do_not_matter():
    perm = {i: (i * 7 + 3) % 40 for i in range(40)}
    r = rename(VARY, perm)
    r = [l.replace('#0x20, #0x0, #0x1', '#0x0, #0x0, #0x1') if l.startswith('op3248') else l for l in r]
    assert S.isomorphic(graph(r), graph(VARY)) is not None


def test_a_reordering_that_keeps_the_data_flow_matches_and_one_that_breaks_it_does_not():
    ops = strip(VARY)
    # swap two independent coefficient loads (slots 2 and 3): same data flow
    sw = list(ops)
    sw[3], sw[4] = ops[4], ops[3]
    assert S.isomorphic(graph(sw), graph(VARY)) is not None
    # the pixel-order chain is observable: pixwait / lstcol / pixrel swapped
    bad = list(ops)
    bad[-5], bad[-3] = bad[-3], bad[-5]
    assert S.isomorphic(graph(bad), graph(VARY)) is None


def test_other_constants_slots_or_data_flow_do_not_match():
    ops = strip(VARY)
    a = [l.replace('#0x0, #0x2', '#0x0, #0x5') if l.startswith('op3248') and l.endswith('#0x2') else l for l in ops]
    assert a != ops and S.isomorphic(graph(a), graph(VARY)) is None
    b = list(ops)
    b[8] = b[8].replace('R4, #0x10', 'R1, #0x10')            # the pack reads another value
    assert S.isomorphic(graph(b), graph(VARY)) is None
    assert S.isomorphic(graph(ops[:-1] + ['op14404 #0x0', ops[-1]]), graph(VARY)) is None      # an extra instruction


def test_data_operands_are_substituted_and_the_nearest_capture_wins():
    spike = ['op10256 R0L, #0x40, #0x4, #0x0, #0x28', 'op10256 R0H, #0x0, #0x4, #0x30, #0x30', 'op14764 #0x0, #0x1, #0x200', 'op14764 #0x0, #0x2, #0xc',
             'op13971 R0, #0x10, #0xf0, #0x0, #0x1, #0x0, #0x0, #0x0', 'op14763 #0x0, #0x20c', 'op706 #0x0']
    s = S.snap(spike, CAPS)
    assert s is not None and s.listing == spike and s.substituted == 3 or s.substituted > 0
    exact = S.snap(strip(MIN), CAPS)
    assert exact.substituted == 0 and exact.listing == strip(MIN)
    assert S.snap(strip(CAPS['code/6126c706587cdf67']['listing']), CAPS).capture == 'code/6126c706587cdf67'


def test_control_flow_and_unknown_ids_are_never_adopted():
    assert S.snap(['L0:', 'op706 #0x0'], CAPS) is None
    assert S.snap(['op478 #0x0, @L0', 'op706 #0x0'], CAPS) is None
    assert S.snap(['op99999 R0, #0x0', 'op706 #0x0'], CAPS) is None


def test_random_register_permutations_of_every_small_capture_stay_isomorphic():
    rnd = random.Random(3)
    for item, p in CAPS.items():
        ls = strip(p['listing'])
        if len(ls) > 24 or any(l.startswith('<') for l in ls) or S.build_graph(S.parse_listing(ls)) is None:
            continue
        regs = list(range(60))
        rnd.shuffle(regs)
        perm = {i: regs[i] for i in range(60)}
        assert S.isomorphic(graph(rename(p['listing'], perm)), graph(p['listing'])) is not None, item
