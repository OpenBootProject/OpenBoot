# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Optional (task S1.3): encode the emitted listings with tools/agx3c/enc (the byte encoder, written in parallel) and report each
instruction's confidence class: exact / single-operand-proven / unverified-combination, or REFUSED with the encoder's reason.
Skips with a note when the encoder is not importable. The test asserts only that the encoder answers every instruction with a
class or a documented refusal (Unencodable); the report is printed with -s and written to $AGX3C_S1_SCRATCH/pytest/enc-report.txt.
What is reported is information for the compiler (operand choices that land in the first two classes) and for the encoder."""
from collections import Counter

import pytest

from test_s1_common import S1_KERNELS, SCRATCH, agx3c_bin, compile_kernel  # noqa: F401

try:
    from tools.agx3c.enc import encode as E
    HAVE = hasattr(E, "parse_listing") and hasattr(E, "encode") and hasattr(E, "Unencodable")
except Exception as e:                       # noqa: BLE001
    E, HAVE, WHY = None, False, repr(e)

CLASSES = {"exact", "single-operand-proven", "unverified-combination"}


def classify(op, toks):
    """-> (class or 'REFUSED', bytes length or 0, detail). Tries the encoder's own length choice first, then forced lengths
    (the corpus holds non-canonical longer forms: lddev is 14 bytes in Apple's emitter)."""
    first = None
    for L in (None, 8, 10, 12, 14, 16):
        try:
            r = E.encode(op, toks, length=L)
            return r.confidence, len(r.data), "" if L is None else "only with a forced length of %d" % L
        except E.Unencodable as e:
            first = first or e.reason
    return "REFUSED", 0, first


@pytest.mark.skipif(not HAVE, reason="tools/agx3c/enc is not importable yet (the byte encoder is written in parallel)")
def test_encoder_confidence_report(agx3c_bin):
    lines, per_kernel, total = [], {}, Counter()
    for k in S1_KERNELS:
        text, _d, _r = compile_kernel(agx3c_bin, k)
        prog, _labels = E.parse_listing(text)
        c = Counter()
        for op, toks, ln, _forced in prog:
            cls, n, detail = classify(op, toks)
            assert cls in CLASSES | {"REFUSED"}
            c[cls] += 1
            total[cls] += 1
            if cls != "exact":
                lines.append("%s  %-24s %2d B  %s%s" % (k, cls, n, ln, ("   [%s]" % detail[:160]) if detail else ""))
        per_kernel[k] = dict(c)
    report = ["per kernel: %s" % per_kernel, "total: %s" % dict(total)] + lines
    SCRATCH.mkdir(parents=True, exist_ok=True)
    (SCRATCH / "enc-report.txt").write_text("\n".join(report) + "\n")
    print("\n".join(report))
    assert sum(total.values()) == sum(1 for k in S1_KERNELS for _ in E.parse_listing(compile_kernel(agx3c_bin, k)[0])[0])
