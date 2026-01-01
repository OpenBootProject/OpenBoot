# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""S3: encoder unit tests (table version 2): exact forms, selection by need, refusals, the table-usable gate, listings with labels."""
import pytest

from tools.agx3c.enc import encode as E
from tools.agx3c.enc import table as T
from tools.agx3c.enc.encode import Unencodable

enc = E.default_encoder()
REFUSED_AT_APPLES_LENGTH = 37      # forms tuples of non-usable ids whose need rows ask for more bytes than Apple emitted (the max rule does not hold there)
USABLE_IDS = [443, 466, 478, 482, 574, 575, 595, 597, 598, 599, 602, 603, 606, 706, 3320, 3680, 10602, 11079, 11080, 11082, 11084, 11756, 11757, 11758, 12592, 12634, 12715, 13237,
              13573, 14404, 14496, 14980, 14981, 14982, 15311, 15312, 16957, 16959, 16982, 17026, 17034, 17058, 17066, 17074, 17166, 17880]


# ---------------------------------------------------------------- exact bytes (from the forms file / the corpus)

def test_forms_tuples_are_exact_in_exact_first_mode():
    n = 0
    for (op, key), b in enc.forms.items():
        r = enc.encode(op, [T.fmt(k) for k in key], 'exact-first')
        assert r.data == b and r.confidence == E.EXACT and r.source == 'forms', (op, key)
        n += 1
    assert n == 486


def test_known_bytes_of_the_reference_worked_examples():
    assert E.encode(478, ['#0x0', '#0x16']).data.hex() == 'de50110e000000000000'          # jump +22
    assert E.encode(443, ['R0', '#0x80000000', 'R2', '#0x10', 'R0', '#0x10']).data.hex() == '2b0007803070a4020480'
    assert E.encode(466, ['#0x0', '#0x1114', '#0x0']).data.hex() == '275100060000'          # barrier


def test_negative_displacement_is_sign_extended_inside_the_48_bit_field():
    assert E.encode(478, ['#0x0', '#-34']).data.hex() == 'de7ff91e1f00ffc7ff7f'
    assert E.encode(478, ['#0x0', '#-48']).data.hex() == '5e4ff91e1f00ffc7ff7f'
    assert E.encode(478, ['#0x0', '#%d' % ((-34) & T.M64)]).data.hex() == 'de7ff91e1f00ffc7ff7f'


def test_ldimm_length_follows_the_need_rows():
    r = E.encode(12715, ['R0', '#0x0', '#5'], 'generic')
    assert r.length == 2 and r.data.hex() == '0405'
    assert E.encode(12715, ['R0', '#0x0', '#0x1234'], 'generic').length == 8
    assert E.encode(12715, ['R70', '#0x0', '#1'], 'generic').length == 8              # register above 63 needs the long form
    assert E.encode(12715, ['R0', '#0x20', '#1'], 'generic').length == 8              # flag bit 5 too
    assert E.encode(12715, ['R125', '#0x20', '#0xdeadbeef'], 'generic').length == 8


def test_length_can_be_forced_for_non_canonical_corpus_forms():
    short = E.encode(12715, ['R2', '#0x0', '#0x3'])
    assert short.length == 2
    long = E.encode(12715, ['R2', '#0x0', '#0x3'], length=8)
    assert long.data.hex() == '2c83020000000000' and long.source == 'table'
    with pytest.raises(Unencodable):
        E.encode(12715, ['R2', '#0x0', '#0x3'], length=6)


def test_table_only_reproduces_the_forms_tuples_of_the_usable_ids_and_most_of_the_others():
    """the delivery's table, my port: every forms tuple of a table-usable id is reproduced (that is what usable means); the research mode (restrict=False) answers all 486 and
    reproduces 395 of them (the others are the failures verify.tsv lists)"""
    usable = agree = every = every_agree = refused = 0
    for (op, key), b in enc.forms.items():
        ops = [T.fmt(k) for k in key]
        try:
            r = enc.encode(op, ops, 'generic', length=len(b), strict=False, restrict=False)
        except Unencodable:
            assert not enc.table_usable(op)
            refused += 1
            continue
        every += 1
        every_agree += r.data == b
        if enc.table_usable(op):
            usable += 1
            agree += r.data == b
    assert usable == agree and usable > 250
    assert (every + refused, every_agree) == (486, 395)
    assert refused == REFUSED_AT_APPLES_LENGTH


# ---------------------------------------------------------------- the table-usable gate

def test_table_usable_ids_are_the_zero_mismatch_ids_of_verify_tsv():
    got = sorted(i for i in enc.tab.ids if enc.table_usable(i))
    assert got == USABLE_IDS and len(got) == 46
    for i in got:
        vr = enc.verify[i]
        assert vr.random_fail == 0 and vr.corpus_pass == vr.corpus_total
    for i in set(enc.tab.ids) - set(got):
        vr = enc.verify[i]
        assert vr.random_fail > 0 or vr.corpus_pass < vr.corpus_total


def test_other_ids_answer_only_exact_forms_tuples():
    # 2212 (ffma) has random failures: its forms tuple is exact, anything else raises
    base = ['R0', '#0x80000000', 'R0', '#0x10', 'R2', '#0x10', 'R4', '#0x10']
    assert enc.encode(2212, base).confidence == E.EXACT
    assert enc.encode(2212, base, 'generic', restrict=False).confidence in (E.EXACT, E.UNVERIFIED)
    moved = list(base)
    moved[0] = 'R5'
    with pytest.raises(Unencodable, match='id not table-usable'):
        E.encode(2212, moved)
    with pytest.raises(Unencodable, match='id not table-usable'):
        E.encode(2212, base, 'generic')                      # table only: no forms file, no usable table
    assert enc.encode(2212, moved, restrict=False).confidence == E.UNVERIFIED


def test_usable_ids_are_class_table_usable_and_forms_tuples_exact():
    assert E.encode(12715, ['R9', '#0x0', '#77']).confidence == E.USABLE
    ops = ['R0', '#0x80000000', 'R2', '#0x10', 'R0', '#0x10']
    assert E.encode(443, ops).confidence == E.EXACT
    assert E.encode(443, ops, 'generic').confidence == E.EXACT         # the table reproduces Apple's bytes for this tuple


def test_a_non_usable_id_is_never_answered_with_the_table_by_default_even_for_corpus_flag_words():
    ops = ['R3', '#0x800000', '#0x20000812', 'U4/8', '#0x0', 'R1', '#0x0', '#0x0', '#0x4']
    assert enc.encode(13555, ops).confidence == E.EXACT              # forms tuple
    ops[0] = 'R9'
    with pytest.raises(Unencodable, match='id not table-usable'):
        E.encode(13555, ops)


# ---------------------------------------------------------------- refusals

def test_refuses_immediate_bits_outside_every_variant():
    with pytest.raises(Unencodable, match='outside the domain|refused instead of truncating|refused by Apple|no variant accepts'):
        E.encode(11079, ['R0', '#0x0', '#1000', 'R1', '#0x0'])                  # imm8: 1000 would become 232
    assert E.encode(11079, ['R0', '#0x0', '#255', 'R1', '#0x0']).length == 12
    with pytest.raises(Unencodable):
        E.encode(12715, ['R0', '#0x0', '#0x100000000'])                         # 33 bits in a 32-bit immediate


def test_refuses_flag_bits_that_apples_emitter_refuses_or_the_variant_does_not_encode():
    with pytest.raises(Unencodable, match='refused by Apple'):
        E.encode(12715, ['R0', '#0x100000', '#5'])                                  # flag bit 20: Apple's emitter refuses it
    with pytest.raises(Unencodable, match='refused instead of truncating'):
        E.encode(11079, ['R0', '#0x1', '#3', 'R1', '#0x0'])                         # flag bit 0: the 12-byte variant does not encode it


def test_strict_false_lets_the_emitters_truncation_through():
    r = E.encode(11079, ['R0', '#0x1', '#3', 'R1', '#0x0'], strict=False)
    assert r.data == E.encode(11079, ['R0', '#0x0', '#3', 'R1', '#0x0']).data


@pytest.mark.parametrize('reg', ['R126', 'R127', 'R128', 'R143', 'R126L', 'R130H'])
def test_refuses_registers_above_r125_even_though_the_table_accepts_them(reg):
    with pytest.raises(Unencodable, match='R125'):
        E.encode(12715, [reg, '#0x0', '#1'])
    assert E.encode(12715, ['R125', '#0x0', '#1']).length == 8


def test_refuses_register_tuples_that_reach_past_r125_or_are_not_consecutive():
    with pytest.raises(Unencodable, match='R125'):
        E.encode(17360, ['R124_R125_R126_R127', '#0x10', '#0x200008f2', 'U2/8', '#0x0', 'R1', '#0x10', '#0x0', '#0x10'])
    with pytest.raises(Unencodable, match='consecutive'):
        E.encode(17342, ['R4_R6', '#0x10', '#0x20000832', 'U2/8', '#0x0', 'R1', '#0x10', '#0x0', '#0x8'])


def test_refuses_operand_outside_every_form():
    with pytest.raises(Unencodable, match='no form|no variant accepts'):
        E.encode(12715, ['U1/4', '#0x0', '#1'])                  # uniform where a register is expected
    with pytest.raises(Unencodable):
        E.encode(14980, ['R0', '#0x0', 'SR_NOT_A_REGISTER', '#0x0'])
    with pytest.raises(Unencodable):
        E.encode(12715, ['R0', '#0x0', 'R1'])                    # register where an immediate is expected


def test_source_register_outside_the_need_domain_is_refused():
    """finding: the need rows of a source field list only the registers the probing saw (op443 Ra: R0, R2; Rb: R0): `iand R4, R5, R6` is outside the table"""
    ops = ['R4', '#0x0', 'R5', '#0x10', 'R6', '#0x10']
    with pytest.raises(Unencodable, match='outside the source/destination domain'):
        E.encode(443, ops)
    assert E.encode(443, ['R4', '#0x0', 'R5L', '#0x10', 'R6L', '#0x10']).confidence == E.USABLE      # half registers have broad domains


def test_refuses_wrong_operand_count_and_unknown_id():
    with pytest.raises(Unencodable, match='expects 3 operands'):
        E.encode(12715, ['R0', '#0x0'])
    with pytest.raises(Unencodable, match='expects 3 operands'):
        E.encode(12715, ['R0', '#0x0', '#1', '#2'])
    with pytest.raises(Unencodable, match='not in the table'):
        E.encode(99999, ['R0'])


def test_refusal_carries_the_reason_and_the_id():
    with pytest.raises(Unencodable) as ei:
        E.encode(12715, ['R200', '#0x0', '#1'])
    assert ei.value.op == 12715 and 'R200' in ei.value.reason


def test_bad_mode():
    with pytest.raises(ValueError):
        E.encode(706, ['#0x0'], mode='fast')


def test_require_confidence_in_listings():
    ok = ['op12715 R9, #0x0, #77', 'op706 #0x0']
    assert E.encode_listing(ok, require=E.USABLE)
    assert E.encode_listing(['op443 R0, #0x80000000, R2, #0x10, R0, #0x10'], require=E.EXACT)
    with pytest.raises(Unencodable, match='below the required'):
        E.encode_listing(['op12715 R9, #0x0, #77'], require=E.EXACT)


# ---------------------------------------------------------------- listings

def test_listing_backward_jump_displacement_is_bytes_from_the_start_of_the_jump():
    text = '''
    ; a loop that adds 1 until the flag drops
    Ltop:
    op11079 R0, #0x0, #1, R0, #0x10
    op478 #0x0, @Ltop
    op706 #0x0
    '''
    b, items = E.encode_listing_ex(text)
    assert [i.offset for i in items] == [0, 12, 22]
    assert items[1].data == E.encode(478, ['#0x0', '#-12']).data
    assert b == items[0].data + items[1].data + items[2].data


def test_listing_forward_jump_to_a_label_before_the_end():
    text = '''
    op482 #0x0, @End
    op14404 #0x0
    op14404 #0x0
    End:
    op706 #0x0
    '''
    b, items = E.encode_listing_ex(text)
    assert items[0].data == E.encode(482, ['#0x0', '#14']).data              # 10-byte jump + two 2-byte nops
    assert len(b) == 10 + 2 + 2 + 4


def test_listing_label_at_the_very_end():
    b, items = E.encode_listing_ex('op478 #0x0, @Done\nop14404 #0x0\nDone:\n')
    assert items[0].data == E.encode(478, ['#0x0', '#12']).data


def test_listing_undefined_label_and_bad_line_are_refused():
    with pytest.raises(Unencodable, match='undefined label'):
        E.encode_listing('op478 #0x0, @Nowhere')
    with pytest.raises(Unencodable, match='cannot parse'):
        E.encode_listing('frobnicate r1, r2')


def test_listing_length_suffix_forces_a_non_canonical_form():
    assert E.encode_listing('op12715.8 R2, #0x0, #0x3') == bytes.fromhex('2c83020000000000')
    assert E.encode_listing('op12715 R2, #0x0, #0x3') == bytes.fromhex('2403')


def test_listing_friendly_lines_of_the_interpreter_front_end():
    b = E.encode_listing(['ldimm r2, 3', 'end'])
    assert b == E.encode(12715, ['R2', '#0x0', '#3']).data + E.encode(706, ['#0x0']).data


def _mini_table(tmp_path):
    """a hand-made version-2 table with a jump whose length depends on its displacement (2 bytes for 0..7, 4 bytes up to 0xffff): the fixed point of the listing encoder"""
    hdr = 'id\tmnemonic\tvariant\tlength\tfield\tbits\twidth\tencoding\tselect\tvalue\tmap\tkind\tnote\n'
    rows = []

    def add(v, L, fld, bits, sel, val, mp, kind, note=''):
        rows.append('\t'.join(['9001', 'jmp', str(v), str(L), fld, bits, '', '', sel, val, mp, kind, note]))
    add(0, 2, '#base', '', 'keys=2', '0100', '', 'base', 'form=I;fi=0;L0=2;rows=0;contradicting=0')
    add(0, 2, 'opcode', '0-7,11-15', '', '1', '', 'opcode')
    add(0, 2, 'o0.need', '', 'base=0;sext=0;bits=' + ','.join('%d:4' % j for j in range(3, 16)) + ',' + ','.join('%d:x' % j for j in range(16, 20)), '', '', 'need')
    add(0, 2, 'o0.imm.0_2', '8-10', '', '', '0:8,1:9,2:10', 'imm')
    add(1, 4, '#base', '', 'keys=4', '01000000', '', 'base', 'form=I;fi=0;L0=2;rows=0;contradicting=0')
    add(1, 4, 'opcode', '0-7,24-31', '', '1', '', 'opcode')
    add(1, 4, 'o0.imm.0_15', '8-23', '', '', ','.join('%d:%d' % (j, 8 + j) for j in range(16)), 'imm')
    p = tmp_path / 'mini.tsv'
    p.write_text(hdr + '\n'.join(rows) + '\n')
    return T.Table(str(p))


def test_listing_fixed_point_when_a_displacement_changes_the_length(tmp_path):
    e = E.Encoder(_mini_table(tmp_path), forms={}, verify={9001: T.VerifyRow(9001, 2, 10, 0, 0, 1, 1)})

    def prog(n):
        return ['op9001 @End'] + ['op9001 #0'] * n + ['End:']
    short, items = E.encode_listing_ex(prog(2), enc=e)             # two 2-byte jumps-to-0 as filler: 2 + 2 + 2 = disp 6
    assert len(items[0].data) == 2 and int.from_bytes(items[0].data, 'little') >> 8 == 6
    long_, items = E.encode_listing_ex(prog(3), enc=e)             # 2 + 6 = 8 does not fit 3 bits: the jump grows to 4 bytes, displacement 4 + 6 = 10
    assert len(items[0].data) == 4 and (int.from_bytes(items[0].data, 'little') >> 8) & 0xffff == 10
    assert long_ == items[0].data + b''.join(i.data for i in items[1:])


# ---------------------------------------------------------------- design forms, request list

def test_design_forms_classification_is_pinned():
    from tools.agx3c.enc import design_forms as DF
    res = DF.classify()
    gated_ok = {w for w, op, a, ops, s, x in res if a == 'A' and s[0] in (E.EXACT, E.USABLE)}
    assert gated_ok == {'load_const small', 'load_const 32 bit', 'load_const 0', 'iadd const', 'global_invocation_id', 'workgroup_id', 'local_invocation_id (16 bit dest)',
                        'end', 'nop', 'loop push', 'if push', 'scope pop', 'break', 'break out of nest', 'return-style remove lanes', 'back edge', 'skip jump', 'barrier (S5)',
                        'spill reload (S6)'}
    ungated_extra = {w for w, op, a, ops, s, x in res if a == 'A' and x[0] in (E.EXACT, E.USABLE, E.UNVERIFIED)} - gated_ok
    assert ungated_extra == {'ffma'}


def test_request_list_is_wellformed_and_matches_the_committed_copy(tmp_path):
    from tools.agx3c.enc import request
    rows = request.tuples()
    assert len(rows) > 400
    for op, ops, why in rows:
        assert len(ops) == enc.tab.arity(op)
    out = tmp_path / 'r.tsv'
    request.write(str(out))
    assert out.read_text() == open(request.OUT).read()
