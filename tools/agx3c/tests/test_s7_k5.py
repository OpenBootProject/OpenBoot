# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""S7 item 7: the hand-over set ./scratch/agxgen/k5 (asm/k5.py): the bytes are the black box's for the listing, the checks recorded next to them hold, and the README names exactly the shapes without precedent."""
import json
from pathlib import Path

import pytest

from tools.agx3c.asm import blackbox as B
from tools.agx3c.asm import kernelbytes as observation

K5 = Path('./scratch/agxgen/k5')
ok, why = B.available()
pytestmark = [pytest.mark.skipif(not ok, reason=why or ''), pytest.mark.skipif(not (K5 / 'README.md').exists(), reason='k5 not generated: python3 -m tools.agx3c.asm.k5')]
LISTINGS = sorted(K5.glob('*/*.agx3s'))


def test_inventory():
    assert len(LISTINGS) == 15 + 1
    for p in LISTINGS:
        for ext in ('.json', '.bin', '.hex', '.bytes.json', '.pipeline.json'):
            assert p.with_suffix(ext).exists() or Path(str(p)[:-6] + ext).exists(), (p, ext)


@pytest.mark.parametrize('p', LISTINGS, ids=lambda p: '%s/%s' % (p.parent.name, p.stem))
def test_bytes_are_the_black_boxs_and_checks_hold(p):
    base = str(p)[:-6]
    rec = observation.bytes_record(str(p), root=str(K5))
    assert Path(base + '.bin').read_bytes() == rec['data']
    assert ''.join(Path(base + '.hex').read_text().split()) == rec['data'].hex()
    bj = json.loads(Path(base + '.bytes.json').read_text())
    assert bj['source'] == 'black box agx3mcasm.py asm'
    s = json.loads(Path(base + '.pipeline.json').read_text())
    assert s['roundtrip_mismatches'] == 0 and s['text_equals_expected'] == s['dis_equals_text'] == s['seeds'] == 4


def test_precedent_database_names_exactly_the_ids_without_precedent():
    """replaces the circular README test (review F6): the README used to be checked against the census that wrote it. Now the BYTES of every k5 kernel go through the strict precedent
    database (black box dis of the passed table kernels): the ids with no precedent of id and kinds are exactly op606 (h10, kernel arguments) and op17165 (unproven/k03)."""
    from tools.agx3c.asm import precedent as P
    none = {}
    for p in LISTINGS:
        for x, v in P.classify_bytes(Path(str(p)[:-6] + '.bin').read_bytes()):
            if v.verdict == 'no precedent':
                none.setdefault(p.parent.name, set()).add(x.op)
    assert none == {'glsl': {606}, 'unproven': {17165}}, none
