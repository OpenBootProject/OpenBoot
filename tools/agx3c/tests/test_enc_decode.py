# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""S3: decoder (inverse of the table), randomized round trips, and the cross-check against the interpreter's learned decoder."""
import random

import pytest

from tools.agx3c.enc import decode as D
from tools.agx3c.enc import encode as E
from tools.agx3c.enc import randops, report
from tools.agx3c.enc import table as T

enc = E.default_encoder()
tab = T.default_table()
DEC_TABLE = D.Decoder(mode='table')          # table only: no help from the forms file
DEC_FORMS = D.Decoder(mode='exact-first')


def modulo_unencoded(op, tokens, variant):
    """canonical operand tuple with the immediate bits cleared that the variant does not encode (the bytes cannot carry them)"""
    v = next(x for x in tab.ids[op] if x.index == variant)
    po = [T.parse_token(t) for t in tokens]
    dr = E.dropped_bits(v, po)
    return tuple((T.canon(o) & ~dr.get(i, 0)) if isinstance(T.canon(o), int) else T.canon(o) for i, o in enumerate(po))


def test_decode_of_forms_bytes_returns_the_forms_tuple_in_exact_first_mode():
    for (op, key), b in enc.forms.items():
        cands = DEC_FORMS.decode_at(b, 0, len(b))
        assert any(c.op == op and tuple(T.canon(T.parse_token(t)) for t in c.operands) == key for c in cands), (op, key)


def test_table_only_decode_inverts_encode_for_every_forms_tuple_the_table_encodes():
    """x is among the candidates (aliases: operand tuples with the same bytes; bits no variant encodes are not recoverable). 37 forms tuples are not encodable by the table at their length (need rows ask for more bytes), 54 are the table's own errors."""
    equal = unencodable = 0
    for (op, key), b in enc.forms.items():
        toks = [T.fmt(k) for k in key]
        cands = [c for c in DEC_TABLE.decode_at(b, 0, len(b)) if c.op == op]
        try:
            g, vi = enc.generic(op, [T.parse_token(t) for t in toks], length=len(b), strict=False)
        except E.Unencodable:
            unencodable += 1
            continue
        if g != b:
            continue                                            # the table's own error (README: flag interplay): the decoder has nothing to invert
        assert any(modulo_unencoded(op, c.operands, c.variant) == modulo_unencoded(op, toks, vi) for c in cands), (op, toks, b.hex())
        equal += 1
    assert unencodable == 37 and equal == 395


ZERO_FAIL = sorted(i for i, r in enc.verify.items() if r.random_fail == 0 and r.corpus_pass == r.corpus_total)


def test_zero_random_failure_ids_are_46():
    assert len(ZERO_FAIL) == 46
    for design in (478, 482, 606, 11079, 11082, 11757, 12592, 12715, 14982, 15312, 16959, 17166):
        assert design in ZERO_FAIL


def test_random_operands_inside_the_domains_round_trip_for_ids_with_zero_random_failures():
    rng = random.Random(20261121)
    encoded = 0
    for op in ZERO_FAIL:
        for v in tab.ids[op]:
            for _ in range(40):
                ops = randops.random_operands(v, rng)
                if ops is None:
                    continue
                try:
                    r = enc.encode(op, ops, 'generic', strict=False)
                except E.Unencodable:
                    continue
                encoded += 1
                cands = [c for c in DEC_TABLE.decode_at(r.data, 0, r.length) if c.op == op]
                assert any(modulo_unencoded(op, c.operands, c.variant) == modulo_unencoded(op, ops, r.variant) for c in cands), (op, v.index, ops, r.data.hex())
    assert encoded > 1000


def test_decode_reencodes_to_the_same_bytes_through_its_variant():
    for (op, key), b in enc.forms.items():
        for c in DEC_TABLE.decode_at(b, 0, len(b)):
            v = next(x for x in tab.ids[c.op] if x.index == c.variant)
            assert E.encode_variant(v, [T.parse_token(t) for t in c.operands])[0] == b


def test_decode_stream_of_a_listing():
    text = ['op12715 R2, #0x0, #0x3', 'op11082 R0, #0x0, R1, #0x0, R2, #0x0', 'op706 #0x0']
    b = E.encode_listing(text)
    out = D.decode(b)
    assert [o for o, _, _ in out] == [12715, 11082, 706]
    assert sum(l for _, _, l in out) == len(b)
    assert out[0][1] == ['R2', '#0x0', '#0x3']


def test_decode_error_on_garbage():
    with pytest.raises(D.DecodeError):
        D.decode(bytes.fromhex('ffffffffffffffff'))


def test_negative_displacement_decodes_signed():
    b = E.encode(478, ['#0x0', '#-34']).data
    (op, ops, ln), = D.decode(b)
    assert op == 478 and ln == 10 and ops[1] == '#%#x' % ((-34) & T.M64)


def test_design_ids_of_the_ktab_stream_decode_with_the_right_boundaries():
    """whole kernels, no lengths given: boundaries (and ids in exact-first mode) equal the interpreter's decoder on 219 of 223 kernels (the 4 others: op14209 vs the 14203 layout)"""
    from tools.agx3c.interp import decoder, ktab
    same_ids = same_bounds = 0
    for k in ktab.load():
        ref = [(i.op, i.length) for i in decoder.decode(k.code)]
        got = [(o, l) for o, _, l in DEC_FORMS.decode(k.code)]
        same_ids += got == ref
        same_bounds += [l for _, l in got] == [l for _, l in ref]
    assert same_bounds == 223
    assert same_ids == 219


# ---------------------------------------------------------------- cross-check with the interpreter's learned decoder

def test_crosscheck_against_the_interpreters_decoder_exact_first():
    c, ex = report.decoder_crosscheck('exact-first')
    assert sum(c.values()) == 2459
    assert c['mine_wrong'] == 0 and c['mine_undecodable'] == 0
    assert c['same'] == 2420
    # the interpreter's operand text holds `?` for operands it could not fit
    assert c['interp_unknown'] == 20
    # same id, other operands, and the interpreter's own operands encode to the same bytes: an alias (cc #0xb vs #0x8 of op12297: both give the same byte)
    assert c['ops_differ_interp_reencodes'] == 2
    # the interpreter's operands do NOT encode to the bytes: the bytes decide for this decoder (11082 / 11758 `mulk`: the bytes carry flag bit 24, the exemplar text says #0x0; 17333, 12299: a modifier)
    assert c['ops_differ_interp_does_not_reencode'] == 9
    # op14209 / op13237 exemplars: the table has no variant for the interpreter's tuple; the same bytes decode as the sibling ids 14203 / 13231
    assert c['id_differs_interp_does_not_reencode'] == 8


def test_crosscheck_table_only_never_contradicts_the_bytes():
    c, ex = report.decoder_crosscheck('table')
    assert c['mine_wrong'] == 0
    assert c['mine_undecodable'] == 128          # version 2: the bytes of ids with failures (lddev 8-byte forms, flag compares, ...) that no variant reproduces
    assert c['same'] == 2245
    # without the forms file ids that share a layout are told apart by ranking only (13519 / 13555 / 13564 / 13573 / 13582 and the 17297..17360 family)
    assert c['id_differs_interp_reencodes'] == 9 and c['ops_differ_interp_does_not_reencode'] == 46
