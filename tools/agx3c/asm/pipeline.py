# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The reusable pipeline: kernel + policy -> listing + json (the compiler) -> bin + hex + bytes.json (the black box) -> interpreter check of the bytes -> comparison row.
`make -C tools/agx3c bytes KERNEL=k03 POLICY=trivial|compact|corpus` runs `python3 -m tools.agx3c.asm pipeline k03 --policy trivial` (docs/BYTES.md)."""
import json
import os
import subprocess
import sys

from . import blackbox as B
from . import compare as C
from . import kernelbytes as observation
from . import verify as V

OUT = os.environ.get('OUT', './scratch/agx3c-build/agx3c')
POLICIES = ('trivial', 'compact', 'corpus')


def compile_kernel(kernel: str, policy: str, outdir: str, binary: str = None, seeds: int = 4, unproven: bool = False, flags=()) -> str:
    """run the compiler -> path of the listing"""
    binary = binary or os.path.join(OUT, 'agx3c')
    if not os.path.exists(binary):
        raise SystemExit('compiler binary %s absent: run `make -C tools/agx3c be`' % binary)
    os.makedirs(outdir, exist_ok=True)
    cmd = [binary, 'compile', kernel, '--ra-policy=' + policy, '--out', outdir, '--seeds', str(seeds)] + (['--unproven'] if unproven else []) + list(flags)
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        raise SystemExit('compile failed (%s):\n%s%s' % (' '.join(cmd), r.stdout, r.stderr))
    return os.path.join(outdir, kernel + '.agx3s')


def run(kernel: str, policy: str, outdir: str, binary: str = None, listing: str = None, quiet: bool = False, flags=()) -> dict:
    path = listing or compile_kernel(kernel, policy, outdir, binary, flags=flags)
    rec = observation.write_files(path, root=os.path.dirname(path))
    res = V.verify_listing(path)
    rows = C.handover_rows_for(path)
    cl = C.counts(rows)
    cases = res['cases']
    summary = {
        'kernel': kernel, 'policy': policy, 'listing': path, 'bytes': res['bytes'], 'nop_inserted': rec['json']['alignment']['nop_inserted'],
        'roundtrip_mismatches': len(res['roundtrip_bad']), 'decode_sources': res.get('decode_sources'),
        'seeds': len(cases), 'text_equals_expected': sum(c['text_equals_expected'] for c in cases),
        'dis_equals_text': sum(c['dis_equals_text'] for c in cases), 'bytes_equals_text': sum(c['bytes_equals_text'] for c in cases), 'bytes_equals_expected': sum(c['bytes_equals_expected'] for c in cases),
        'own_encoder': cl,
    }
    with open(os.path.join(os.path.dirname(path), kernel + '.pipeline.json'), 'w') as fh:
        json.dump(summary, fh, indent=1)
        fh.write('\n')
    if not quiet:
        print(json.dumps(summary, indent=1))
    return summary
