#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxgen VDM control-stream walker.

Walks the stream that user-block word 0 points at, block by block, to the terminator 0xc0000000.

Block types (bits 31:29 of the first word; reference section 5.2/5.3):
  0 PPP state pair   2 words {size in words << 8 | VA hi, VA lo}; points at a PPP record of `size` words
  1 barrier          1 word (only 0x20000182 seen)
  2 VDM state        header + presence-bit words
  3 index list / draw / mesh launch   header + presence-bit words
  5 tessellate       header + 8 words (only 0xb2f00c00 seen)
  6 end              0xc0000000
Word-count rules (FITTED on 476 render scenes of the three corpora, see tests/test_walk.py::test_rule_*):
  The corpus holds only a few distinct headers, so the per-bit weights are not all separately identifiable. What the data fixes:
    type 2, bit 0 = 1 word (0x40000001: restart index; 2 words total)
    type 2, bits 1+2+3+5 together = 6 words (0x4000002e, 576 blocks, 7 words total)
    type 2, bits 4+7 together = 2 words (0x40000090, 8 blocks, 3 words total; followed by the tessellate block)
    type 2, bits 2+3+5+8+10+11 together = 13 words (0x40000d2c, 3 blocks, 14 words total)
    type 3 (index list), bits 22+23+24+27 together = 4 words (0x69c4....: 5 words total)
    type 3, bits 22+23+24+27+21+20 = 7 words (0x69f2/3/4/5....: 8 words total)
    type 3, bits 26+27 = 3 words (0x6c04....: 4 words total); bits 26+27+21+20 = 6 words (0x6c32....: 7 words total)
  From these (and the per-bit meanings of reference 5.3) the table below assigns a weight to every bit. A weight marked ASSIGNED is
  an assignment chosen inside the identifiable sum (not proven bit by bit); the walker applies a group only when ALL bits of the group
  are set, and raises UnknownBlock for any header whose set bits fall outside the fitted groups (bits never seen in the corpus).
"""
import struct, collections

TERMINATOR = 0xc0000000
MAXWORDS = 0x4000

# type 2 / type 3: presence bit -> words (EXACT = fixed by the data alone, ASSIGNED = split of an identified sum)
VDM_BITS = {0: 1, 1: 1, 2: 2, 3: 1, 4: 1, 5: 2, 7: 1}      # sums fixed by data: see module docstring (bits 1,2,3,5 sum 6; 4,7 sum 2)
VDM_GROUP_MESH = ((8, 10, 11), 8)                          # bits 8, 10, 11: only their sum (8 words) is fixed (0x40000d2c)
IDX_BITS = {22: 1, 23: 1, 24: 1, 27: 1, 26: 2}              # 22+23+24+27 = 4 (data); 26 = 2 (6c04: 3 total with bit 27)
IDX_GROUP_BUF = ((20, 21), 3)                              # index buffer: bits 20, 21 together 3 words (split 2+1 ASSIGNED)
MESH_LAUNCH_WORDS = 7                                      # 0x70000000 class: header + 6 (0x70000600, 3 scenes)
BARRIER_WORDS = 1
TESS_WORDS = 9                                             # 0xb2f00c00: header + 8 (8 blocks)


class UnknownBlock(Exception):
    def __init__(self, msg, walk=None):
        Exception.__init__(self, msg)
        self.walk = walk


Block = collections.namedtuple('Block', 'offset va type header words key')
PppRecord = collections.namedtuple('PppRecord', 'va size words header sym readable')


def block_type(h):
    return h >> 29


def header_key(h):
    """header masked to type + presence bits (the part that decides the block length)"""
    t = block_type(h)
    if t == 0: return 0
    if t == 3: return h & 0xffff0000          # drops primitive (15:8) and index-buffer VA hi (7:0)
    return h


def block_words(h):
    """total word count of the block whose first word is h (type != 0), or raise UnknownBlock"""
    t = block_type(h)
    if t == 1:
        return BARRIER_WORDS
    if t == 6:
        if h != TERMINATOR: raise UnknownBlock('end block %08x' % h)
        return 1
    if t == 5:
        if h == 0xb2f00c00: return TESS_WORDS
        raise UnknownBlock('tessellate header %08x not in corpus' % h)
    if t == 2:
        bits = {i for i in range(32) if h >> i & 1 and i < 29 and i != 28}
        n = 1
        mesh, mw = VDM_GROUP_MESH
        if any(b in bits for b in mesh):
            if not all(b in bits for b in mesh): raise UnknownBlock('VDM state %08x: partial group 8/10/11' % h)
            n += mw; bits -= set(mesh)
        for b in sorted(bits):
            if b not in VDM_BITS: raise UnknownBlock('VDM state %08x: bit %d never seen' % (h, b))
            n += VDM_BITS[b]
        return n
    if t == 3:
        if h >> 28 & 1:                      # 0x7....: mesh launch
            if h & 0xffff0000 == 0x70000000: return MESH_LAUNCH_WORDS
            raise UnknownBlock('mesh-type header %08x' % h)
        n = 1
        buf, bw = IDX_GROUP_BUF
        if any(h >> b & 1 for b in buf):
            if not all(h >> b & 1 for b in buf): raise UnknownBlock('index list %08x: partial buffer group' % h)
            n += bw
        for b in (22, 23, 24, 26, 27):
            if h >> b & 1: n += IDX_BITS[b]
        # bits 25, 28 (and 29..31 = type), 16..19 (index size and flags) are fields, not presence bits
        return n
    raise UnknownBlock('block type %d header %08x' % (t, h))


class Walk:
    def __init__(s, scene, stream_va):
        s.scene = scene
        s.stream_va = stream_va
        s.blocks = []         # Block
        s.pairs = []          # (Block, PppRecord)
        s.terminated = False
        s.words = ()

    def count_by_type(s):
        c = collections.Counter(b.type for b in s.blocks)
        return c

    @property
    def length_words(s):
        """words from the stream start to the end of the terminator"""
        return sum(len(b.words) for b in s.blocks)


def _read_words(scene, va):
    a = scene.alloc_at(va)
    if a is None: raise UnknownBlock('stream VA %x not in any allocation' % va)
    b = scene.read(va, min(a.gpu + a.size - va, MAXWORDS * 4))
    if not b: raise UnknownBlock('stream at %x not in the dump' % va)
    return struct.unpack('<%dI' % (len(b) // 4), b[:len(b) // 4 * 4])


def read_ppp_record(scene, va, size):
    b = scene.read(va, size * 4)
    ok = b is not None and len(b) == size * 4
    words = struct.unpack('<%dI' % (len(b) // 4), b[:len(b) // 4 * 4]) if b else ()
    return PppRecord(va, size, words, words[0] if words else None, scene.sym(va), ok)


def walk_stream(scene, stream_va):
    """walk from stream_va to the terminator; raises UnknownBlock (with .walk = the partial Walk) otherwise"""
    w = Walk(scene, stream_va)
    words = _read_words(scene, stream_va)
    w.words = words
    i = 0
    try:
        while True:
            if i >= len(words): raise UnknownBlock('stream runs off the allocation at word %d without terminator' % i)
            h = words[i]
            t = block_type(h)
            if t == 0:
                n = 2
                if i + 2 > len(words): raise UnknownBlock('truncated PPP pair')
                size = h >> 8 & 0x1fffff
                va = (h & 0xff) << 32 | words[i + 1]
                if not 0 < size <= 0x100: raise UnknownBlock('PPP pair %08x %08x: size %d' % (h, words[i + 1], size))
                blk = Block(i * 4, stream_va + i * 4, 0, h, tuple(words[i:i + 2]), 0)
                w.blocks.append(blk)
                w.pairs.append((blk, read_ppp_record(scene, va, size)))
                i += n
                continue
            n = block_words(h)
            if i + n > len(words): raise UnknownBlock('block %08x at word %d runs past the allocation' % (h, i))
            w.blocks.append(Block(i * 4, stream_va + i * 4, t, h, tuple(words[i:i + n]), header_key(h)))
            i += n
            if h == TERMINATOR:
                w.terminated = True
                return w
            # a following block header must be plausible: types 0,1,2,3,5,6 only
            if block_type(words[i]) in (4, 7):
                raise UnknownBlock('after %08x at word %d: implausible header %08x' % (h, i, words[i]))
    except UnknownBlock as e:
        e.walk = w
        raise


def walk_record(scene, record):
    """walk the control stream of one pass record (user-block word 0 = stream VA)"""
    va = struct.unpack_from('<Q', record.user, 0)[0]
    return walk_stream(scene, va)
