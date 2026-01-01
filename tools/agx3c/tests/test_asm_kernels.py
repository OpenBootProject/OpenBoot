# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Bytes of the compiler's kernels (asm/kernelbytes.py, asm/verify.py): the files next to the hand-over listings, the alignment, (a) roundtrip, (b) the interpreter check.
Skips when the tool or the hand-over directory (outside the repository) is absent. The tool is called through the cache."""
import hashlib
import json
import os

import pytest

from tools.agx3c.asm import blackbox as B
from tools.agx3c.asm import kernelbytes as observation

ok, why = B.available()
pytestmark = [pytest.mark.skipif(not ok, reason=why or 'black box present'),
              pytest.mark.skipif(not os.path.isdir(observation.HANDOVER), reason='hand-over directory %s absent' % observation.HANDOVER)]

NO_NOP = {'k1/k01', 'k1/k03', 'k1-ra/k01', 'k1-ra/k03', 'k1-ra/k05', 'k1-ra/k07', 'k2/k08', 'k2/k10', 'k2/k11', 'k2/probes/e6_depth4_if',
          'k2-ra/k08', 'k2-ra/k10', 'k2-ra/k11'}


def names():
    return [p[len(observation.HANDOVER) + 1:-len('.agx3s')] for p in observation.listings()]


def test_all_27_hand_over_listings_are_found():
    assert len(names()) == 27
    assert {'k1/k01', 'k2/unproven/k12', 'k2/probes/e4_break_in_if', 'k1-ra/k07', 'k2-ra/unproven/k12'} <= set(names())


@pytest.mark.parametrize('name', names())
def test_files_next_to_the_listing_are_the_black_box_bytes_with_the_alignment(name):
    path = os.path.join(observation.HANDOVER, name + '.agx3s')
    base = path[:-len('.agx3s')]
    for ext in ('.bin', '.hex', '.bytes.json'):
        assert os.path.exists(base + ext), base + ext
    data = open(base + '.bin', 'rb').read()
    js = json.load(open(base + '.bytes.json'))
    assert open(base + '.hex').read().strip() == data.hex()
    assert js['source'] == 'black box agx3mcasm.py asm' and js['date']
    assert js['bytes_sha256'] == hashlib.sha256(data).hexdigest() and js['bytes_length'] == len(data)
    assert js['listing_sha256'] == hashlib.sha256(open(path, 'rb').read()).hexdigest()       # the listing has not changed since the bytes were made
    assert set(js['tool']) == {'path', 'mtime', 'mtime_utc', 'size'}
    # alignment: the end starts at a multiple of 4; a nop was inserted exactly when the end would have started at 2 mod 4
    al = js['alignment']
    assert al['end_offset'] % 4 == 0 and al['nop_inserted'] == (al['end_offset_before'] % 4 == 2)
    assert al['nop_inserted'] == (name not in NO_NOP)
    ins = js['instructions']
    assert ins[-1]['op'] == 706 and ins[-1]['offset'] == al['end_offset'] and sum(i['length'] for i in ins) == len(data)
    assert sum(1 for i in ins if i['inserted']) == (1 if al['nop_inserted'] else 0)
    # the bytes are what the tool gives for the listing + the nop (cache hit)
    rec = observation.bytes_record(path)
    assert rec['data'] == data


@pytest.mark.parametrize('name', names())
def test_roundtrip_dis_of_asm_gives_the_listing_back(name):
    """(a) ids and operands of dis(asm(listing)) equal the listing's (label operands as the displacement that was given): 27 of 27"""
    rec = observation.bytes_record(os.path.join(observation.HANDOVER, name + '.agx3s'))
    assert B.roundtrip(rec['listing_aligned']) == []


@pytest.fixture(scope='module')
def verified():
    from tools.agx3c.asm import verify as V
    return {n: V.verify_listing(os.path.join(observation.HANDOVER, n + '.agx3s')) for n in names()}


def test_interpreter_runs_the_tools_own_reading_of_the_bytes_to_the_listings_words(verified):
    """(b) with the black box's dis as the decoder (byte offsets, jumps in bytes): every kernel, every seed, equal to the text path and to the json's expected words: 27 of 27.
    The text path itself equals the json (the compiler's own check)."""
    for n, r in verified.items():
        assert r['cases'], n
        assert all(c['text_equals_expected'] and c['dis_equals_text'] and c['dis_equals_expected'] for c in r['cases']), n


def test_interpreter_runs_the_bytes_through_our_own_decoders_where_they_can_read_them(verified):
    """(b) with OUR decoders (enc/decode.py voting with the interpreter's learned decoder): only the kernels whose instructions all decode to the intended operands give the words of the
    text path; the others hit what the table cannot tell apart (source registers outside the need rows, flag-word aliases): that is the E17 list, not a black-box error."""
    good = sorted(n for n, r in verified.items() if all(c['bytes_equals_text'] for c in r['cases']))
    assert good == GOOD


def test_roundtrip_has_no_mismatch_and_reading_report_counts(verified):
    from tools.agx3c.asm import verify as V
    assert sum(len(r['roundtrip_bad']) for r in verified.values()) == 0
    tot = {'same': 0, 'alias': 0, 'wrong': 0, 'undecoded': 0}
    for n in names():
        rec = observation.bytes_record(os.path.join(observation.HANDOVER, n + '.agx3s'))
        a = B.assemble_ex(rec['listing_aligned'])
        for it in V.reading_report(rec['data'], a.offsets, a.lengths):
            tot[it['class']] += 1
    assert sum(tot.values()) == 496
    assert tot == READING


GOOD = ['k1-ra/k01', 'k1-ra/k02', 'k1-ra/k03', 'k1/k01', 'k1/k02', 'k1/k03']
READING = {'same': 411, 'alias': 0, 'wrong': 77, 'undecoded': 8}        # of 496 instructions: our decoders' reading checked by re-assembling it through the tool
