#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Generate win/gpu/agxumd/agx_user_seen.h: what the captured render passes put in the user block, as a BRING-UP RESTRICTION of the submit path.

Inputs: tools/agxgen/agx3_user.xml of the agxgen worktree (struct UserBlock, via gen_user_block_table.classify) and every .rpl replay set under a
directory (default ./scratch/agxgen; the rec section of each set is one user block).  Nothing else.  The header holds small integers and register
values only, no captured memory contents.

  ADDR words   (29, win/gpu/agxumd/agx_user_block.h): per word a flag "zero is allowed" = the word is zero in at least one captured set (the field is
               optional in the captured scenes: depth / stencil / visibility, no vertex buffer ...).  A word that is non-zero in every captured set
               must be non-zero (AGX_SUBMIT_E_USER_ADDR_ZERO).  Non-zero values are checked against the memory the context has staged (core).
  ZERO words   (220): re-checked here: the generator fails if any set has a non-zero value there.
  every other word of the block (KNOWN / MIXED / UNKNOWN, 8 bytes each): the set of whole-word values seen over all sets, sorted.  The submit path
               refuses any other value (AGX_SUBMIT_E_USER_VALUE).  A word with more than 64 distinct values is NOT listed: the generator stops and
               names it (it would have to become a range with a marker, AGX UNRESOLVED(user-block-wide-word)); none does today.

This is a restriction, not a statement that other values are wrong: AGX UNRESOLVED(user-block-unknown-words).  The values seen are the only ones known
to work (a render target size that no captured set has is refused, for example).

Usage:  gen_user_block_seen.py <agx3_user.xml> <rpl dir> [out.h]      (out.h default: stdout)
        gen_user_block_seen.py --check <agx3_user.xml> <rpl dir> <existing.h>   exit 1 when the header differs from a fresh run
"""
import glob
import importlib.util
import os
import struct
import re
import sys

MAX_VALUES = 64
# render-target-size task: the three words that carry the target size (zls_width_m1: (width - 1) | (height - 1) << 16 or 0 without a depth target; render_width / target_width: width | height << 32) are NOT a list of the sizes the captured sets
# happen to have; the validator (agx_submit_abi.c check_user_block) requires them to equal the record's target descriptor (any size 1..AGX_SUBMIT_MAX_DIM), the core compares the knobs again
SIZE_WORD_OFFS = (0x3e0, 0x498, 0x840)
REF_SET = 's2_r6_both_own.rpl'   # the first-triangle scene the bridge container is built from: 64 x 64, one layer, one sample


def load_classify():
    here = os.path.dirname(os.path.abspath(__file__))
    spec = importlib.util.spec_from_file_location('gen_user_block_table', os.path.join(here, 'gen_user_block_table.py'))
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


def user_blocks(rpl_dir, size):
    """yield (path, rec bytes) of every set whose rec section holds a full user block"""
    for p in sorted(glob.glob(os.path.join(rpl_dir, '**', '*.rpl'), recursive=True)):
        d = open(p, 'rb').read()
        if len(d) < 0x40 or d[:8] != b'AGXRPL01':
            continue
        rec_off, rec_len = struct.unpack_from('<II', d, 0x18)
        if rec_len < size or rec_off + size > len(d):
            continue
        yield p, d[rec_off:rec_off + size]


def collect(xml_path, rpl_dir):
    T = load_classify()
    size, cls, addr, zero = T.classify(xml_path)
    nw = size // 8
    sets = 0
    zero_in_some = {off: False for off, _, _ in addr}
    nonzero_in_some = {off: False for off, _, _ in addr}
    seen_words = [w for w in range(nw) if cls[w] not in ('ADDR', 'ZERO') and w * 8 not in SIZE_WORD_OFFS]
    vals = {w * 8: set() for w in seen_words}
    for p, rec in user_blocks(rpl_dir, size):
        sets += 1
        for off, _, _ in addr:
            if struct.unpack_from('<Q', rec, off)[0] == 0:
                zero_in_some[off] = True
            else:
                nonzero_in_some[off] = True
        for off in zero:
            if struct.unpack_from('<Q', rec, off)[0] != 0:
                raise SystemExit('%s: ZERO word 0x%x is not zero' % (p, off))
        for off in vals:
            vals[off].add(struct.unpack_from('<Q', rec, off)[0])
    if sets == 0:
        raise SystemExit('no .rpl set with a user block under %s' % rpl_dir)
    wide = [(hex(o), len(v)) for o, v in sorted(vals.items()) if len(v) > MAX_VALUES]
    if wide:
        raise SystemExit('words with more than %d distinct values (need a range with a marker, AGX UNRESOLVED(user-block-wide-word)): %s' % (MAX_VALUES, wide))
    ref = None
    for p, rec in user_blocks(os.path.join(rpl_dir, 's2'), size):
        if os.path.basename(p) == REF_SET:
            ref = rec
    if ref is None:
        raise SystemExit('reference set %s not found under %s/s2' % (REF_SET, rpl_dir))
    refv = [struct.unpack_from('<Q', ref, w * 8)[0] for w in seen_words]
    for w, v in zip(seen_words, refv):
        assert v in vals[w * 8]
    return size, addr, sets, zero_in_some, nonzero_in_some, seen_words, vals, refv


def emit(xml_path, rpl_dir):
    import xml.etree.ElementTree as ET
    size, addr, sets, zero_in_some, nonzero_in_some, seen_words, vals, refv = collect(xml_path, rpl_dir)
    nw = size // 8
    root = ET.parse(xml_path).getroot()
    st = [s for s in root.iter('struct') if s.get('name') == 'UserBlock'][0]
    fl = [(int(f.get('start')), int(f.get('size')) * int(f.get('count') or 1), f.get('name')) for f in st.iter('field')]

    def name(off):
        ov = [f for f in fl if f[0] < (off + 8) * 8 and f[0] + f[1] > off * 8]
        return ov[0][2] if ov else '(no field)'

    nvals = sum(len(v) for v in vals.values())
    o = []
    o.append('/* agx_user_seen.h - GENERATED by tests/agxumd_host/tools/gen_user_block_seen.py.  Do not edit.')
    o.append(' *')
    o.append(' * HOW: the script reads the user block (the rec section) of every .rpl replay set under ./scratch/agxgen at generation time (%d sets) and the field table' % sets)
    o.append(' * agx3_user.xml (struct UserBlock).  For the %d address words it records whether the word is zero in at least one set; for the %d words that are neither address' % (len(addr), len(seen_words)))
    o.append(' * words nor zero-only words (agx_user_block.h) it records the sorted set of whole-word values seen over all sets.  Small integers and register values only.')
    o.append(' *')
    o.append(' * THIS IS A BRING-UP RESTRICTION, not knowledge: the submit validator (agx_submit_abi.c) refuses any value of these words that no captured set has')
    o.append(' * (AGX_SUBMIT_E_USER_VALUE) and a zero in an address word that is non-zero in every captured set (AGX_SUBMIT_E_USER_ADDR_ZERO); non-zero address words are')
    o.append(' * checked against staged memory by the core (agx_gpu_submit_render).  Words that feed the knobs of the core (agx_rpl_knobs_keep: sizes, flags, register')
    o.append(' * values; agx_rpl_mirror: the 3D record words) are covered by these checks: every one of the %d words of the block is an address word, a must-be-zero word, or' % nw)
    o.append(' * one of the words below.  AGX UNRESOLVED(user-block-unknown-words): what the unknown words mean is not understood; a value outside the captured set may be')
    o.append(' * harmless, but nobody has shown it.  Regenerate: python3 tests/agxumd_host/tools/gen_user_block_seen.py <agx3_user.xml> ./scratch/agxgen win/gpu/agxumd/agx_user_seen.h')
    o.append(' * Two words are NOT here: render_width / target_width (0x3e0 / 0x498 / 0x840) must equal the record target descriptor (agx_submit_abi.c), any size 1..AGX_SUBMIT_MAX_DIM.')
    o.append(' */')
    o.append('#ifndef AGX_USER_SEEN_H')
    o.append('#define AGX_USER_SEEN_H')
    o.append('')
    o.append('#define AGX_USER_SEEN_SETS        %du' % sets)
    o.append('#define AGX_USER_SEEN_WORD_COUNT  %du' % len(seen_words))
    o.append('#define AGX_USER_SEEN_VALUE_COUNT %du' % nvals)
    o.append('')
    o.append('/* parallel to AGX_USER_ADDR_WORD_TABLE: 1 = zero is allowed (zero in at least one captured set: optional in the captured scenes), 0 = must be non-zero.')
    o.append(' * Zero in EVERY captured set (a feature no captured scene exercises, so a non-zero value there is new): %s */' % ', '.join(
        '0x%04x %s' % (off, nm) for (off, nm, _) in addr if not nonzero_in_some[off]))
    o.append('#define AGX_USER_ADDR_ZERO_OK_TABLE \\')
    for i, (off, nm, _) in enumerate(addr):
        last = i == len(addr) - 1
        o.append('    %d%s /* 0x%04x %s */%s' % (1 if zero_in_some[off] else 0, '' if last else ',', off, nm, '' if last else ' \\'))
    o.append('')
    o.append('/* the other words of the block, ascending byte offsets; AGX_USER_SEEN_CNT_TABLE = how many values each has, AGX_USER_SEEN_VAL_TABLE = those values, word after word, ascending */')
    o.append('#define AGX_USER_SEEN_OFF_TABLE \\')
    for i, w in enumerate(seen_words):
        last = i == len(seen_words) - 1
        o.append('    0x%04x%s /* %s */%s' % (w * 8, '' if last else ',', name(w * 8), '' if last else ' \\'))
    o.append('')
    o.append('#define AGX_USER_SEEN_CNT_TABLE \\')
    for i in range(0, len(seen_words), 16):
        row = seen_words[i:i + 16]
        last = i + 16 >= len(seen_words)
        o.append('    ' + ', '.join('%d' % len(vals[w * 8]) for w in row) + ('' if last else ', \\'))
    o.append('')
    o.append('#define AGX_USER_SEEN_VAL_TABLE \\')
    flat = []
    for w in seen_words:
        flat.extend(sorted(vals[w * 8]))
    for i in range(0, len(flat), 4):
        row = flat[i:i + 4]
        last = i + 4 >= len(flat)
        o.append('    ' + ', '.join('0x%xull' % v for v in row) + ('' if last else ', \\'))
    o.append('')
    o.append('/* one consistent example: the values of the same words in ONE captured scene (%s, the first-triangle scene the bridge container is built from: 64 x 64 target,' % REF_SET)
    o.append(' * one layer, one sample), one per word of AGX_USER_SEEN_OFF_TABLE. For tests that need a block the validator accepts; every value is also in the list above. */')
    o.append('#define AGX_USER_SEEN_REF_TABLE \\')
    for i in range(0, len(refv), 4):
        row = refv[i:i + 4]
        last = i + 4 >= len(refv)
        o.append('    ' + ', '.join('0x%xull' % v for v in row) + ('' if last else ', \\'))
    o.append('')
    o.append('#endif /* AGX_USER_SEEN_H */')
    return '\n'.join(o) + '\n'


def main(argv):
    check = argv[1:2] == ['--check']
    if check:
        argv = argv[1:]
    if len(argv) < 3:
        print(__doc__)
        return 2
    text = emit(argv[1], argv[2])
    if check:
        # the number of sets grows with the corpus (./scratch/agxgen): it is not a value of the table, so a corpus that grew without changing any seen value is not stale
        norm = lambda t: re.sub(r'\(\d+ sets\)|(AGX_USER_SEEN_SETS\s+)\d+u', lambda m: '(N sets)' if m.group(0).startswith('(') else m.group(1) + 'Nu', t)
        return 0 if norm(open(argv[3]).read()) == norm(text) else 1
    if len(argv) > 3:
        open(argv[3], 'w').write(text)
    else:
        sys.stdout.write(text)
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
