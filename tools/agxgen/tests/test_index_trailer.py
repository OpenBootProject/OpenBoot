# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""rule indexed_draw, the index-list trailer word (a14-report.md): IndexTrailer.buffer_words_m1 = index buffer size from the index buffer address, in words - 1.
An indirect indexed draw fetches indices [first_index, first_index + count) from the buffer START (the first index comes from the arguments), so the extent must be the buffer bytes after the
offset, never the argument count (set 302 drew only the indices inside a count-sized extent: one triangle).  Captures: first index 0 and buffer = count x size everywhere (both readings equal)."""
import copy

import pytest

from tools.agxgen.m4 import checks, make
from tools.agxgen import scenedesc

A14 = 'a14_indirect_idx_first_base_inst'


def trailer_and_ib(built):
    for blk in built.pass_.stream.blocks:
        if blk.kind == 'index_list':
            d = {type(p).__name__: p for p in blk.parts}
            return d['IndexTrailer'].buffer_words_m1, d.get('IndexBuffer'), d['IndexListHeader']
    raise AssertionError('no index list')


def build(d):
    return checks.build_combo(A14, d)[1]


def test_a14_trailer_covers_every_index_the_arguments_fetch():
    d = make.description(A14)
    words_m1, ib, h = trailer_and_ib(build(d))
    a = d['draws'][0]['indirect']['arguments']
    assert h.has_indirect and ib.lo.offset % 0x100 == 0                              # index buffer address = buffer start (offset 0)
    need = (a['first_index'] + a['index_count']) * 2                                 # bytes the device reads from the buffer start: 16
    assert (words_m1 + 1) * 4 >= need
    assert words_m1 == 16 // 4 - 1                                                    # the whole 16-byte buffer, not 6 x 2 = 12 bytes (words_m1 2: the defect of set 302)


@pytest.mark.parametrize('first,count,size,want', [(0, 6, 12, 2), (2, 3, 16, 3), (0, 3, 16, 3), (2, 6, 20, 4)])
def test_indirect_trailer_is_buffer_bytes_not_argument_count(first, count, size, want):
    d = copy.deepcopy(make.description(A14))
    a = d['draws'][0]['indirect']['arguments']
    a.update(first_index=first, index_count=count)
    for b in d['resources']['buffers']:
        if b['name'] == 'index':
            vals = [0, 1, 2, 0, 2, 3, 0, 1, 2, 3][:size // 2]
            b['size'], b['contents'] = size, [{'u16': vals}]
        if b['name'] == 'indirect-args':
            b['contents'] = [{'u32': [count, 2, first, 0, 0]}]
    d['draws'][0]['indirect']['arguments']['base_vertex'] = 0
    words_m1, _ib, _h = trailer_and_ib(build(d))
    assert words_m1 == want


def test_direct_draw_keeps_count_times_size():
    # a13: direct, offset 4 (first index 2), count 6, 16-byte buffer: the IB address carries the offset, the trailer the 12 bytes the draw fetches (equal to 16 - 4)
    d = make.description('a13_idx_first_base')
    built = checks.build_combo('a13_idx_first_base', d)[1]
    words_m1, ib, h = trailer_and_ib(built)
    assert not h.has_indirect and words_m1 == 12 // 4 - 1
