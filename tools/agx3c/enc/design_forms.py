# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The compiler's stage-1 instruction forms (m5-design.md section 5 and 4.2) with typical operands, classified by the encoder.

Each entry: (what, id, operands with `Rd/Ra/Rb/Rc` placeholders as they appear in the design table). `classify()` instantiates the placeholders with two register assignments
(`A`: R4 R5 R6 R7, `B`: R2 R3 R8 R9 = what a register allocator produces for distinct values) and asks the encoder (exact-first) for the confidence.
Used by docs/ENCODER.md (per-id usability) and by `python3 -m tools.agx3c.enc.design_forms` (prints the table and the request list for the analysis).
"""
import sys

from . import table as T
from .encode import Unencodable, default_encoder

# (nir op / purpose, id, operand template). Flags words as in the design table: #f = 0x0 unless the table prescribes one.
FORMS = [
    ('load_const small', 12715, 'Rd,#0x20,#0x7'),
    ('load_const 32 bit', 12715, 'Rd,#0x20,#0x12345678'),
    ('load_const 0', 574, 'Rd,#0x0'),
    ('copy', 606, 'Rd,#0x0,Ra,#0x10'),
    ('iadd', 11082, 'Rd,#0x0,Ra,#0x10,Rb,#0x10'),
    ('iadd const', 11079, 'Rd,#0x0,#0x3,Ra,#0x10'),
    ('isub', 12592, 'Rd,#0x0,Ra,#0x10,Rb,#0x10'),
    ('imul', 11756, 'Rd,#0x0,Ra,#0x10,Rb,#0x10,#0x0'),
    ('imad', 11757, 'Rd,#0x0,Ra,#0x10,Rb,#0x10,Rc,#0x10'),
    ('iand', 443, 'Rd,#0x0,Ra,#0x10,Rb,#0x10'),
    ('ior', 14496, 'Rd,#0x0,Ra,#0x10,Rb,#0x10'),
    ('ixor', 17880, 'Rd,#0x0,Ra,#0x10,Rb,#0x10'),
    ('ishl', 15312, 'Rd,#0x0,#0x0,Ra,#0x10,Rb,#0x10,#0x20'),
    ('ushr', 17166, 'Rd,#0x0,#0x0,Ra,#0x10,Rb,#0x10,#0x20'),
    ('ishr', 16959, 'Rd,#0x0,Ra,#0x18,RbL,#0x10'),
    ('imin/imax', 12300, 'Rd,#0x0,#0xd,Ra,#0x0,Rb,#0x0,Ra,#0x10,Rb,#0x10'),
    ('icmp', 12297, 'Rd,#0x0,#0xc,Ra,#0x10,Rb,#0x10,#0x1,#0x0'),
    ('fcmp', 10602, 'Rd,#0x0,#0x1,Ra,#0x10,Rb,#0x10,#0x1,#0x0'),
    ('bcsel', 12290, 'Rd,#0x0,#0xc,Rc,#0x10,#0x0,Ra,#0x10,Rb,#0x10'),
    ('fadd', 1020, 'Rd,#0x0,Ra,#0x10,Rb,#0x10'),
    ('fsub', 1020, 'Rd,#0x0,Ra,#0x10,Rb,#0x12'),
    ('fmul', 3312, 'Rd,#0x0,Ra,#0x10,Rb,#0x10'),
    ('ffma', 2212, 'Rd,#0x0,Ra,#0x10,Rb,#0x10,Rc,#0x10'),
    ('fmin/fmax', 10605, 'Rd,#0x0,#0x3,Ra,#0x10,Rb,#0x10,Ra,#0x10,Rb,#0x10'),
    ('frcp', 3680, 'Rd,#0x0,Ra,#0x10'),
    ('frsq', 3872, 'Rd,#0x0,Ra,#0x10'),
    ('fexp2', 1294, 'Rd,#0x0,Ra,#0x10'),
    ('flog2', 2592, 'Rd,#0x0,Ra,#0x10'),
    ('i2f', 12104, 'Rd,#0x0,#0x5,#0x0,Ra,#0x10'),
    ('f2i', 10225, 'Rd,#0x0,#0x5,#0x1,Ra,#0x10'),
    ('global_invocation_id', 14980, 'Rd,#0x100000,SR_TP_IN_GRID_X,#0x0'),
    ('workgroup_id', 14980, 'Rd,#0x100000,SR_TG_X,#0x0'),
    ('local_invocation_id (16 bit dest)', 14981, 'RdL,#0x100000,SR_LOCAL_X,#0x0'),
    ('lddev 32 bit, no wait', 13555, 'Rd,#0x800000,#0x20000812,U2/8,#0x0,Ra,#0x0,#0x0,#0x4'),
    ('lddev 32 bit, first consumer waits', 13555, 'Rd,#0x1800000,#0x20000812,U2/8,#0x0,Ra,#0x0,#0x0,#0x4'),
    ('lddev 32 bit, batch of two (first,last)', 13555, 'Rd,#0x2001800000,#0x20000812,U2/8,#0x0,Ra,#0x0,#0x0,#0x4'),
    ('lddev 32 bit with offset', 13555, 'Rd,#0x800000,#0x20000812,U2/8,#0x0,Ra,#0x0,#0x40,#0x4'),
    ('stdev 32 bit', 17333, 'Rd,#0x80000010,#0x20000812,U2/8,#0x0,Ra,#0x10,#0x0,#0x4'),
    ('stdev 32 bit, no wait', 17333, 'Rd,#0x10,#0x20000812,U2/8,#0x0,Ra,#0x10,#0x0,#0x4'),
    ('end', 706, '#0x0'),
    ('nop', 14404, '#0x0'),
    ('if/loop guard: flag compare', 11169, 'FLAG0,#0x0,#0xc,Rc,#0x10,#0x0'),
    ('loop push', 602, '#0x0,FLAGTRUE,#0x1'),
    ('if push', 603, '#0x0,FLAG0,#0x1'),
    ('scope pop', 597, '#0x22200000000,#0x1'),
    ('break', 598, '#0x0,FLAG0,#0x1'),
    ('break out of nest', 599, '#0x0,FLAG0,#0x2'),
    ('return-style remove lanes', 595, '#0x22200000000,FLAGTRUE,#0x1'),
    ('back edge', 478, '#0x0,#-22'),
    ('skip jump', 482, '#0x0,#0x16'),
    ('barrier (S5)', 466, '#0x0,#0x1114,#0x0'),
    ('spill store (S6)', 615, '#0x2,#0x0,#0x80700000,Rs,#0x10'),
    ('spill reload (S6)', 14982, 'Rd,#0x800000,#0x2,#0x0,#0x800000'),
]
ASSIGN = {'A': dict(Rd='R4', Ra='R5', Rb='R6', Rc='R7', Rs='R4', RbL='R6L', RdL='R4L'),
          'B': dict(Rd='R2', Ra='R3', Rb='R8', Rc='R9', Rs='R2', RbL='R8L', RdL='R2L')}


def instantiate(template, names):
    return [names.get(t, t) for t in template.split(',')]


def classify(enc=None):
    """-> [(what, id, register set, operands, gated result, ungated result)]; gated = the default (table-usable ids + forms tuples), ungated = restrict=False (every id from the table,
    class `unverified` where verify.tsv shows failures); a result is (confidence, length) or ('refused: reason', 0)"""
    enc = enc or default_encoder()
    out = []
    for what, op, tmpl in FORMS:
        for a in 'AB':
            ops = instantiate(tmpl, ASSIGN[a])
            res = []
            for gated in (True, False):
                try:
                    r = enc.encode(op, ops, restrict=gated)
                    res.append((r.confidence, r.length))
                except Unencodable as e:
                    res.append(('refused: ' + e.reason[:100], 0))
            out.append((what, op, a, ops, res[0], res[1]))
    return out


def main():
    for what, op, a, ops, strict, extra in classify():
        print('%-38s op%-6d %s %-22s %-22s %s' % (what, op, a, strict[0][:22], extra[0][:22], ','.join(ops)))


if __name__ == '__main__':
    sys.exit(main())
