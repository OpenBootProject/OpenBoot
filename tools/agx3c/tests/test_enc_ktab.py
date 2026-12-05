# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""S3: the hardware kernel table (win/gpu/agxkmd/core/agx_ktab_data.h, 223 kernels, 2459 instructions, all hardware-run) against the encoder.

(a) re-encode every instruction from the interpreter's operand text (exemplars), per id, generic and exact-first;
(d) whole kernels: encode_listing(listing) == the kernel's bytes;
(e) the interpreter runs the text path and the bytes path (encoder -> our decoder) to the same result.
The numbers are pinned: a change in the table, the encoder or the decoder moves them and the test says so."""
import pytest

from tools.agx3c.enc import report
from tools.agx3c.interp import ktab


@pytest.fixture(scope='module')
def kernels():
    return ktab.load()


def test_kernel_table_size(kernels):
    assert len(kernels) == 223


# ---------------------------------------------------------------- (a) re-encode per instruction

@pytest.fixture(scope='module')
def generic_lenient():
    return report.reencode('generic', strict=False, restrict=False)


@pytest.fixture(scope='module')
def generic_strict():
    return report.reencode('generic', strict=True, restrict=False)


@pytest.fixture(scope='module')
def exact_first():
    return report.reencode('exact-first', strict=True, restrict=False)


@pytest.fixture(scope='module')
def gated_generic():
    return report.reencode('generic', strict=True, restrict=True)


@pytest.fixture(scope='module')
def gated_exact_first():
    return report.reencode('exact-first', strict=True, restrict=True)


def test_reencode_generic_lenient_numbers(generic_lenient):
    """the delivery's own check (generic table, the emitter's silent dropping allowed, no gate; version 2): the delivery says 2215 byte-exact + 59 with the length given + 185 fail with operands
    from Apple's decoder; here the operands come from the interpreter's exemplar text (`?` and flag noise in about 30 instructions): 2192 exact, the 59 non-canonical ldimm with the length
    given (the delivery's 59; the version-1 table needed 152 more length hints for lddev, version 2 does not), 29 refused and 179 differ. See test_black_box_numbers for the same
    check with the black box's dis operands, which reproduces 2215 / 59 / 185 exactly."""
    t = report.totals(generic_lenient)
    assert (t['total'], t['exact'], t['with_length'], t['refused'], t['bad']) == (2459, 2192, 59, 29, 179)
    assert (t['with_length_noncanonical'], t['with_length_selection_gap']) == (59, 0)


def test_reencode_generic_strict_numbers(generic_strict):
    """strict: operands whose bits the selected variant drops are refused instead of encoded wrongly"""
    t = report.totals(generic_strict)
    assert (t['total'], t['exact'], t['with_length'], t['refused'], t['bad']) == (2459, 2192, 59, 32, 176)
    assert t['with_length_selection_gap'] == 0


def test_reencode_exact_first_numbers(exact_first):
    t = report.totals(exact_first)
    assert (t['total'], t['exact'], t['with_length'], t['refused'], t['bad']) == (2459, 2363, 59, 29, 8)
    assert t['with_length_noncanonical'] == 59
    failing = {i: (c['refused'], c['bad']) for i, c in exact_first.items() if c['refused'] or c['bad']}
    assert failing == {10915: (3, 0), 10919: (5, 0), 11080: (1, 0), 11082: (0, 2), 11758: (0, 1), 12299: (0, 1), 12634: (0, 3), 12667: (2, 0),
                       13237: (4, 0), 14206: (9, 0), 14209: (4, 0), 17333: (0, 1), 17339: (1, 0)}


def test_gated_table_only_numbers(gated_generic):
    """THE RULE of version 2: an id is table-usable only with random_fail = 0 and corpus_pass = corpus_total in verify.tsv. Table only (no forms file), exemplar operands:
    1776 byte-exact + 59 with the length given, 618 refused (id not usable, or a source register outside the need rows), and 6 'bad' that are exemplar-text noise
    (the `mulk` flag word of 11082 / 11758, the cc of 12634): never a wrong silent encoding of a usable id from correct operands (see test_black_box_numbers: 0 bad with clean operands)."""
    t = report.totals(gated_generic)
    assert (t['total'], t['exact'], t['with_length'], t['refused'], t['bad']) == (2459, 1776, 59, 618, 6)


def test_gated_exact_first_numbers(gated_exact_first):
    t = report.totals(gated_exact_first)
    assert (t['total'], t['exact'], t['with_length'], t['refused'], t['bad']) == (2459, 2361, 59, 32, 7)


def test_reencode_per_id_covers_79_ids_of_the_table(exact_first):
    from tools.agx3c.enc import table as T
    assert set(exact_first) <= set(T.default_table().ids)
    assert len(exact_first) == 77              # the interpreter's decoder names 77 ids in the 223 kernels (the README counts 79 incl. ids that only its disassembler sees)


# ---------------------------------------------------------------- (d) whole kernels

def test_whole_kernels_exact_first_listing_from_the_interpreter_text():
    n, rest = report.kernels('interp', length_hints=False, restrict=False)
    assert n == 161
    assert len(rest) == 62
    n2, rest2 = report.kernels('interp', length_hints=False, restrict=True)            # with the gate: the exemplar text of two more kernels is refused
    assert n2 == 159


def test_whole_kernels_with_length_hints_listing_from_the_interpreter_text():
    n, rest = report.kernels('interp', length_hints=True, restrict=False)
    assert n == 199
    # the 24 others: `?` operands the interpreter could not fit (22 refused) and 2 exemplar operand errors (11082 / 11758 flags): not encoder errors, see the decoder cross-check
    assert sum(1 for _, why in rest if why.startswith('refused')) == 22
    assert report.kernels('interp', length_hints=True, restrict=True)[0] == 197          # gated: two more exemplar texts refused
    assert all(why.startswith('refused') or 'op11082' in why or 'op11758' in why for _, why in rest)


def test_whole_kernels_listing_from_our_own_decoder():
    n, rest = report.kernels('own', length_hints=False)
    assert n == 173 and len(rest) == 50
    # the 50 differ in one instruction only: op12715 ldimm of a small value, which the corpus holds in its 8-byte form (Apple's emitter would give 2 bytes)
    assert all('op12715' in why for _, why in rest)


def test_whole_kernels_223_of_223_with_length_hints_from_our_own_decoder():
    n, rest = report.kernels('own', length_hints=True)
    assert (n, rest) == (223, [])


# ---------------------------------------------------------------- (e) interpreter: text path vs bytes path

def test_interpreter_text_path_and_bytes_path_agree():
    """both paths work on 185 kernels (fix pass 1: +3, the g3_tg_rev_i kernels run through the interpreter's op13231 / op14203 handlers) and give identical output words; on 170 of them the output also equals the hardware-checked expectation; the other 38 raise the same exception
    on both paths (Unsupported ids of docs/INTERP-GAPS.md, and 7 that exhaust the 3000-step budget used here: cf_spin0-2 and perf_fma_20..26)"""
    r = report.interp_two_paths(restrict=False)
    both_ok = [n for n, (t, b) in r.items() if t[0] == 'ok' and b[0] == 'ok']
    assert all(r[n][0] == r[n][1] for n in both_ok)
    assert len(both_ok) == 185
    assert sum(1 for n in both_ok if r[n][0][2] == 0) == 170
    rest = [n for n in r if n not in both_ok]
    assert len(rest) == 38 and all(r[n][0][0] == 'exc' and r[n][0][1:] == r[n][1][1:] for n in rest)


def test_whole_kernels_table_only_both_ways():
    """the stronger check: no forms file on either side. bytes -> table decoder (lightest alias) -> listing with length hints -> generic encoder. 212 of 223 are byte-exact; the others are
    lddev 8-byte forms the table cannot decode (g3_buf8*), and flag-word aliases (op11169 / 11170: the alias the decoder picks encodes, through the first variant of that length whose
    domain holds it, to other group bits than the original: the README's flag-interplay gap)."""
    from tools.agx3c.enc import decode as D
    n, rest = report.kernels('own', True, 'generic', True, D.Decoder(mode='table'), restrict=False)
    assert n == 154, rest                       # version 1 gave 212; version 2: 61 kernels with bytes the table decoder cannot read (lddev / stdev layouts), 8 with flag-word aliases
    assert all(why.startswith('undecodable') or any('op%d' % i in why for i in (13555, 12297, 10605, 11169)) for _, why in rest), rest
    n, rest = report.kernels('own', True, 'generic', True, D.Decoder(mode='table'), restrict=True)
    assert n == 0                               # gated: every kernel of the table has an lddev / stdev, ids that are not table-usable
