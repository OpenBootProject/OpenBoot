# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The black-box wrapper (asm/blackbox.py): listing in, bytes out, labels resolved by the wrapper, cache. Needs the permitted tool and its python (skips cleanly otherwise)."""
import hashlib

import pytest

from tools.agx3c.asm import blackbox as B

ok, why = B.available()
needs_tool = pytest.mark.skipif(not ok, reason=why or 'black box present')

K01 = '''; agx3c S1 k01: out[i] = in[i]
op14980 R0, #0x100000, SR_TP_IN_GRID_X, #0x0
op13555 R1, #0x2001800000, #0x20000812, U0/8, #0x0, R0, #0x0, #0x0, #0x4   ; trailing comment
op17333 R1, #0x80000010, #0x20000812, U2/8, #0x0, R0, #0x10, #0x0, #0x4

op706 #0x0
'''
K01_SHA256 = '368b139202acb73fc3840a169883d6ce2b7dacd71e205faddf7bce9e1d6859e3'   # of the 32 assembled bytes; the bytes themselves are not kept in the tree
LOOP = '''op574 R2, #0x0
op602 #0x0, FLAGTRUE, #0x1
L0:
op11079 R2, #0x0, #0x1, R2, #0x10
op11169 FLAG0, #0x0, #0xa, R2, #0x0, #0x8
op599 #0x0, FLAG0, #0x1
op478 #0x0, @L0
op597 #0x22200000000, #0x1
op706 #0x0
'''


# ---------------------------------------------------------------- normalize (no tool)

def test_normalize_drops_comments_blanks_and_labels_and_keeps_operands():
    t = B.normalize(K01)
    assert t.splitlines()[0] == 'op14980 R0, #0x100000, SR_TP_IN_GRID_X, #0x0'
    assert len(t.splitlines()) == 4 and ';' not in t


def test_normalize_resolves_label_operands_to_byte_displacements():
    t = B.normalize(LOOP, offsets=[0, 4, 8, 20, 30, 34, 44, 48], end=52)
    assert t.splitlines()[5] == 'op478 #0x0, #%d' % (8 - 34)
    assert '@' not in t


def test_normalize_label_at_the_end_points_past_the_last_instruction():
    t = B.normalize('op482 #0x0, @End\nop14404 #0x0\nEnd:\n', offsets=[0, 10], end=12)
    assert t.splitlines()[0] == 'op482 #0x0, #12'


def test_unknown_label_directive_and_length_suffix_are_refused():
    with pytest.raises(B.BlackBoxError, match='undefined label'):
        B.normalize('op478 #0x0, @Nope')
    with pytest.raises(B.BlackBoxError, match='cannot parse'):
        B.normalize('.align 4\nop706 #0x0')
    with pytest.raises(B.BlackBoxError, match='length extension'):
        B.normalize('op12715.8 R2, #0x0, #0x3')


def test_canon_operands_equates_signed_and_unsigned_spellings():
    assert B.canon_operands(['#-38', 'r5', 'U2/8']) == B.canon_operands(['#0xffffffffffffffda', 'R5', 'U2/8'])


# ---------------------------------------------------------------- the tool

@needs_tool
def test_k01_assembles_to_32_bytes_and_comments_blank_lines_are_accepted():
    a = B.assemble_ex(K01)
    assert hashlib.sha256(a.data).hexdigest() == K01_SHA256 and len(a.data) == 32
    assert a.offsets == [0, 4, 18, 28] and a.lengths == [4, 14, 10, 4]


@needs_tool
def test_disassemble_gives_the_instructions_back():
    d = B.tool_dis(B.assemble(K01))
    assert [x.op for x in d] == [14980, 13555, 17333, 706]
    assert B.roundtrip(K01) == []
    assert 'op14980 R0, #0x100000, SR_TP_IN_GRID_X, #0x0' in B.disassemble(B.assemble(K01))


@needs_tool
def test_loop_label_becomes_the_displacement_from_the_start_of_the_jump():
    a = B.assemble_ex(LOOP)
    jump = a.offsets[5]
    target = a.offsets[2]                                        # the first instruction after the push
    assert a.lengths[5] == 10
    assert '#%d' % (target - jump) in a.tool_text
    # the same bytes as a hand-written listing with the literal displacement
    assert B.assemble(B.normalize(LOOP, a.offsets, len(a.data))) == a.data
    assert B.roundtrip(LOOP) == []
    d = B.tool_dis(a.data)
    assert d[5].op == 478 and B.canon_operands(d[5].operands)[1] == (target - jump) & B.M64


@needs_tool
def test_tool_refusal_is_reported_with_command_and_output():
    with pytest.raises(B.BlackBoxError) as ei:
        B.tool_asm('op14980 R0, #0x100000, NOT_A_REGISTER, #0x0\n')
    assert ei.value.cmd and 'agx3mcasm.py' in ei.value.cmd and ei.value.output


@needs_tool
def test_cache_serves_a_second_call_without_the_tool_and_a_changed_tool_invalidates(tmp_path, monkeypatch):
    monkeypatch.setattr(B, 'CACHE', str(tmp_path))
    first = B.assemble(K01)
    assert hashlib.sha256(first).hexdigest() == K01_SHA256
    assert any(p.name.startswith('listing-') for p in tmp_path.iterdir())

    def boom(*a, **k):
        raise AssertionError('the tool must not be started: the result is cached')
    monkeypatch.setattr(B, '_run', boom)
    assert B.assemble(K01) == first
    assert B.tool_dis(first)                                    # cached too (it was made by the layout step)
    stamp = B.tool_stamp()
    monkeypatch.setattr(B, 'tool_stamp', lambda: dict(stamp, mtime=stamp['mtime'] + 1))
    with pytest.raises(AssertionError, match='must not be started'):
        B.assemble(K01)                                         # tool changed: the cache entry no longer counts


@needs_tool
def test_cache_entries_record_the_tool_path_mtime_and_size(tmp_path, monkeypatch):
    import json
    monkeypatch.setattr(B, 'CACHE', str(tmp_path))
    B.assemble(K01)
    e = json.load(next(p for p in tmp_path.iterdir() if p.name.startswith('listing-')).open())
    assert e['tool'] == {'path': B.TOOL, 'mtime': B.tool_stamp()['mtime'], 'size': B.tool_stamp()['size']}
