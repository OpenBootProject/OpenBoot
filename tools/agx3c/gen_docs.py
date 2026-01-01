#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""gen_docs: writes docs/SUBSET.md (the table of supported instructions) from subset.py, interp/ops.py (which ids have semantics), interp/layout.py, the learned forms and the
read-only DB snapshots tests/data/opcodes.json / hw_verdicts.json.   python3 tools/agx3c/gen_docs.py"""
import collections
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', '..'))
from tools.agx3c import subset  # noqa: E402
from tools.agx3c.interp import decoder, ktab, ops  # noqa: E402,F401
from tools.agx3c.interp.layout import LAYOUT  # noqa: E402
from tools.agx3c.interp.machine import OPS  # noqa: E402

SEM = {
    12715: 'rd = imm32', 574: 'rd = 0', 575: 'rd.H = 0', 14980: 'rd = special register (names: SR_TP_IN_GRID_X/Y/Z, SR_TG_X/Y/Z, SR_LOCAL_X/Y/Z, SR_TG_X/Y/Z_SIZE, SR_LIN_ID, SR_SIMD_ELEM, SR_SIMD_GRP, SR_PVSIMD, SR_TVSIMD)',
    14981: 'rd.L / rd.H = special register, same names', 606: 'rd = rs (whole register, a half or a quad)', 610: 'half move',
    11082: 'rd = a + (b << N), N = modifier >> 8 (0..4)', 11079: 'rd = imm8 + (a << N); imm8 = imm & 0xff', 12592: 'rd = a - b', 12591: 'rd = a - imm8', 11756: 'rd = a * b (low 32)',
    11757: 'rd = a * b + c', 11758: 'rd = a * b + c16 (only addends < 0x8000)', 11084: 'rd = sext16(src.L) + imm (signed flavour #0x8 only)',
    1020: 'f32 add; src modifier #0x2 negates, #0x4 abs; denormal inputs flushed', 3312: 'f32 mul; denormal inputs flushed', 2212: 'f32 fma (one rounding); denormal inputs flushed',
    3680: 'rcp (correctly rounded here; hardware 1 ulp; denormal -> +-inf)', 3872: 'rsqrt (same)', 1294: 'exp2 (same)', 2592: 'log2 (same)',
    12104: 'int -> float, mode 5 = s32, 4 = u32', 10225: 'float -> int, mode 5 = s32 saturating NaN -> 0, 4 = u32',
    12297: 'rd = (a cc b) ? imm1 : imm2, cc 9 ltu, a gtu, c eq, d lts, e gts', 12290: 'rd = (cond cc imm) ? x : y', 10605: 'rd = (a fcc b) ? x : y; cc 3 = min, 7 = max selector, 0 eq 1 lt 2 gt 5 ge 6 le',
    11169: 'FLAGn = (a cc imm) per active lane (cc 9 a c d e)', 11170: 'FLAGn = (a cc b)', 11172: 'FLAGn = (a.L cc imm) on 16-bit values', 5659: 'FLAGn = (a fcc b), float codes 0 1 2 5 6',
    443: 'and', 14496: 'or', 17880: 'xor', 15312: 'rd = a << b; b >= 32 gives 0 (not masked)', 17166: 'rd = (a >> b) & width mask (#0x20 = full); b >= 32 gives 0',
    16959: 'rd = (int)a >> b (b a half), b >= 32 sign-fills', 15311: 'rd = a << imm', 16957: 'rd = (int)a >> imm', 17165: 'rd = (a >> sh) & mask(width): bitfield extract',
    602: 'push scope n: only lanes with FLAG true stay active', 603: 'push scope n: lanes with FLAG false stay', 597: 'pop scope n (and the scopes above it); a nest number not on the stack: no-op (GAP)',
    595: 'retire the lanes of scope n for good and leave the scope (GAP: inferred from cf_ret / cf_br_f_lt)', 599: 'lanes with FLAG true leave loop scope n', 598: 'lanes with FLAG false leave loop scope n',
    478: 'jump if any lane active, disp from the jump start', 482: 'jump if no lane active', 706: 'end of program', 14404: 'nop', 466: 'barrier (scope #0x1114 threadgroup / #0x109a device); all simdgroups of the group meet',
    13555: '32-bit load: addr = U base + idx * size + off', 13519: '8/16-bit load into a half (the other half unchanged)', 13564: '64-bit load into a register pair', 13582: '128-bit load into a quad', 13573: '96-bit load (stride = size operand)',
    17333: '32-bit store', 17297: '8/16-bit store of a half', 17342: '64-bit store', 17360: '128-bit store', 17351: '96-bit store; data register >= R126 stores nothing',
    13237: 'threadgroup load (U/2 base + half index * size + off)', 14209: 'threadgroup store', 10914: 'device atomic (no return) at U base + R idx * size + off, op = ctrl & 0xf, lanes in ascending order',
    10918: 'device atomic (no return) at the uniform base address', 17026: 'simd reduce add over the active lanes (result in every active lane)', 17066: 'simd reduce umin', 17058: 'simd reduce umax',
    615: 'S6: store a register into the lane\'s stack word slot/2 (slot = #2w, w >= 1) of the declared frame; out of frame = fault, odd slot undefined; strict: word 0 and words 4..7 (with u0..u3 read) flagged',
    14982: 'S6: reload that word (`Rd, #0x800000, #slot, #0, #0x800000`, the stack form only); strict: a never-written word is flagged; the preamble\'s driver-word read is Unsupported',
    17050: 'simd reduce smin', 17042: 'simd reduce smax', 16982: 'simd reduce and', 17034: 'simd reduce or', 17074: 'simd reduce xor',
}


# ids that interp/ops.py implements but subset.NAMES (the decoder-learning set) does not list: id -> (mnemonic, operand layout, note on the hardware evidence)
EXTRA = {14982: ('ld_stack', 'd####', 'ldptr', 'edge-s1 #1252 replay')}
EVIDENCE = {615: 'ktabx kernel 223 / replay rp2x_spill_own'}


def main():
    nm = json.load(open(os.path.join(HERE, 'tests', 'data', 'opcodes.json')))
    v = json.load(open(os.path.join(HERE, 'tests', 'data', 'hw_verdicts.json')))
    forms = json.load(open(os.path.join(HERE, 'interp', 'forms_data.json')))
    nsamp = collections.Counter()
    for f in forms['forms']:
        nsamp[f['op']] += f['n']
    nex = collections.Counter(e[0] for e in forms['exemplars'].values())
    use = collections.defaultdict(set)
    for k in ktab.load():
        d = v.get(k.name, {})
        if d.get('PASS') or d.get('RETRY_PASS'):
            try:
                for i in decoder.decode(k.code):
                    use[i.op].add(k.name)
            except decoder.DecodeError:
                pass
    L = ['# Supported subset', '',
         'Generated by `python3 tools/agx3c/gen_docs.py`. Ids are the MC opcode ids of the ISA reference (appendix A); names are the reference\'s. "Semantics" is what `interp/ops.py` implements. '
         '"Encoding" = learned from N distinct DB instructions + kernel exemplars (docs/INTERP-GAPS.md section 1: the reference has no bit layout). "Reference status" = the DB `opcodes` row '
         '(confidence P proven / S strong / H hypothesis; hw_proven = a hardware run checked the semantics). "table kernels" = hardware-passed kernels of the kernel table that contain it.', '',
         '| id | mnemonic here | reference name | semantics as implemented | operand layout | encoding (learned samples / exemplars) | reference status | table kernels |',
         '|---|---|---|---|---|---|---|---|']
    for op_id in sorted(set(subset.NAMES) | set(EXTRA)):
        o = nm.get(str(op_id), {})
        mnem = subset.NAMES.get(op_id) or EXTRA[op_id][0]
        layout = LAYOUT.get(op_id) or (EXTRA[op_id][1] if op_id in EXTRA else '-')
        learned = '%d / %d' % (nsamp[op_id], nex[op_id]) if (nsamp[op_id] or nex[op_id] or op_id not in EXTRA) else 'not learned by the stream decoder (the table decoder and the black box read it)'
        ev = EVIDENCE.get(op_id) or (EXTRA[op_id][2] if op_id in EXTRA else None)
        ref = '%s, hw_proven %s%s' % ('conf ' + str(o.get('confidence', '-')), o.get('hw_proven', '-'), ' (%s)' % ev if ev else '')
        impl = op_id in OPS
        sem = SEM.get(op_id) if impl else 'NOT IMPLEMENTED (decoded only): ' + ('not in the ISA reference' if not o.get('name') else 'operand meaning not documented')
        L.append('| %d | %s | %s | %s | `%s` | %s | %s | %d |' % (op_id, mnem, o.get('name') or '-', sem or '(see ops.py)', layout, learned, ref, len(use[op_id])))
    L += ['', 'Operand layout letters: d destination register, s source register (modifier follows), S store data (last-use bit in the flags word), B 64-bit base, F / f flag read / written, # immediate, r special register name.', '',
         '## S6 additions', '',
         'op615 and op14982 have semantics since S6 (interp/ops.py `st_stack`, `ld_stack`; model and strict checks in docs/INTERP-GAPS.md section 6). Both are token-8 style scoreboard instructions on the hardware; the '
         'interpreter completes them at once. op606 `Rd, #, U<n>/4, #` reads the uniform word (it already did). Nothing in the kernel table uses op615 / op14982 (`tests/test_s6_interp.py`), so the "table kernels" column is 0 for both and '
         'no previously blocked table kernel became runnable (tests/test_oracle.py is unchanged).', '']
    open(os.path.join(HERE, 'docs', 'SUBSET.md'), 'w').write('\n'.join(L))
    print(len(L), 'lines')


if __name__ == '__main__':
    main()
