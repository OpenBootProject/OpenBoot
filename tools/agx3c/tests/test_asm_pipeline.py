# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The reusable pipeline (asm/pipeline.py, `make bytes KERNEL=k03 POLICY=...`): compiler -> listing + json -> bin / hex / bytes.json -> checks -> comparison.
Skips when the black box or the compiler binary (Mesa build, tools/agx3c/build-mesa.sh) is absent."""
import json
import os
from pathlib import Path

import pytest

from tools.agx3c.asm import blackbox as B

OUT = Path(os.environ.get('OUT', './scratch/agx3c-build/agx3c'))
ok, why = B.available()
pytestmark = [pytest.mark.skipif(not ok, reason=why or 'black box present'),
              pytest.mark.skipif(not (OUT / 'agx3c').exists(), reason='compiler binary %s absent: make -C tools/agx3c be' % (OUT / 'agx3c'))]


@pytest.mark.parametrize('kernel,policy', [('k03', 'trivial'), ('k03', 'compact'), ('k08', 'corpus')])
def test_pipeline_makes_every_file_and_the_checks_hold(tmp_path, kernel, policy):
    from tools.agx3c.asm import pipeline as P
    s = P.run(kernel, policy, str(tmp_path), quiet=True)
    for ext in ('.agx3s', '.json', '.bin', '.hex', '.bytes.json', '.pipeline.json'):
        assert (tmp_path / (kernel + ext)).exists(), ext
    assert json.loads((tmp_path / (kernel + '.bytes.json')).read_text())['source'] == 'black box agx3mcasm.py asm'
    assert s['roundtrip_mismatches'] == 0
    assert s['text_equals_expected'] == s['dis_equals_text'] == s['seeds'] == 4        # the compiler's text, and the interpreter on the tool's reading of the bytes
    assert sum(s['own_encoder'].values()) > 0 and 'DIFFERENT' not in s['own_encoder']


def test_pipeline_from_an_existing_listing(tmp_path):
    from tools.agx3c.asm import pipeline as P
    k1 = Path('./scratch/agxgen/k1')
    if not (k1 / 'k01.agx3s').exists():
        pytest.skip('hand-over directory absent')
    for ext in ('.agx3s', '.json'):
        (tmp_path / ('k01' + ext)).write_bytes((k1 / ('k01' + ext)).read_bytes())
    s = P.run('k01', 'trivial', str(tmp_path), listing=str(tmp_path / 'k01.agx3s'), quiet=True)
    assert s['bytes'] == 32 and s['bytes_equals_text'] == 4
