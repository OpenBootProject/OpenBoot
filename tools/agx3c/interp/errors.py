# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
class InterpError(Exception):
    """base of everything the interpreter raises on purpose"""


class Unsupported(InterpError):
    """the instruction (or this form of it) is not defined precisely enough by the ISA reference: nothing is implemented for it (docs/INTERP-GAPS.md)"""
    def __init__(self, op, why=''):
        InterpError.__init__(self, 'Unsupported(op%s)%s' % (op, ': ' + why if why else ''))
        self.op, self.why = op, why


class Undefined(InterpError):
    """the program did something the reference leaves undefined (documented in INTERP-GAPS.md); execution stops instead of guessing"""


class MemFault(InterpError):
    """a device or threadgroup access outside the mapped memory (the hardware would fault or hang)"""


class Hang(InterpError):
    """instruction budget exhausted or a barrier that cannot be released"""


class StrictViolation(InterpError):
    """a register was read after its last-use read (strict mode)"""
