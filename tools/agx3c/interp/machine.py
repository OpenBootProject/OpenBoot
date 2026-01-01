# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Host interpreter of one compute dispatch of the AGX3 subset.

Model:
  * the unit of execution is a SIMDGROUP of 32 lanes with ONE program counter, one execution-mask stack and per-lane registers (ISA reference 1.1, 1.2);
  * a threadgroup is ceil(threads / 32) simdgroups; they run one after the other, each until it reaches a barrier (op466) or `end`; when all have arrived the barrier
    releases (deterministic schedule: lowest simdgroup first); threadgroups run one after the other, in linear group order;
  * registers: R0..R125 per lane, 32 bit, two 16-bit halves; R126 / R127 are write-sinks, a data read of them suppresses the store (ISA reference 1.3);
  * uniform file: 32-bit words, shared by the whole dispatch, filled from the kernel table's pointer table instead of by running the ESL state block (see README);
  * last-use modifier #0x10 on a source register: the register reads 0 afterwards (until written again); strict mode flags any later read.
"""
import os
from . import decoder, fp
from .errors import *      # noqa: F401,F403
from .errors import Hang, MemFault, StrictViolation, Undefined, Unsupported
from .insn import Insn

LANES = 32
NREG = 128
M32 = 0xffffffff
FLAG_TRUE, FLAG_FALSE = 'FLAGTRUE', 'FLAGFALSE'
MAX_STEPS = 200000            # instructions per simdgroup before Hang (the longest hardware-passed kernel of the table runs 540)

OPS = {}


def op(*ids):
    def deco(fn):
        for i in ids:
            OPS[i] = fn
        return fn
    return deco


class Memory(object):
    """flat device memory: a list of (base, bytearray) regions"""
    def __init__(self):
        self.regions = []

    def map(self, base, size, fill=b'\0'):
        ba = bytearray(fill * (size // len(fill)))
        self.regions.append((base, ba))
        return ba

    def _find(self, addr, n):
        for base, ba in self.regions:
            if base <= addr and addr + n <= base + len(ba):
                return ba, addr - base
        raise MemFault('device access %#x+%d is outside the mapped memory' % (addr, n))

    def read(self, addr, n):
        ba, o = self._find(addr, n)
        return bytes(ba[o:o + n])

    def write(self, addr, data):
        ba, o = self._find(addr, len(data))
        ba[o:o + len(data)] = data

    def u32(self, addr):
        return int.from_bytes(self.read(addr, 4), 'little')


class Violation(object):
    def __init__(self, pc, reg, lane, drop_pc):
        self.pc, self.reg, self.lane, self.drop_pc = pc, reg, lane, drop_pc

    def __repr__(self):
        return 'read of %s (lane %d) at pc %d after its last-use read at pc %d' % (self.reg, self.lane, self.pc, self.drop_pc)


class TokenViolation(object):
    """fix pass 1: finding of the token model (Machine.tokens; see SimGroup._token_model)"""
    def __init__(self, pc, why):
        self.pc, self.why = pc, why

    def __repr__(self):
        return 'token model at pc %d: %s' % (self.pc, self.why)


class StackViolation(object):
    """strict-mode finding about the per-thread stack (S6): a read of a never-written word, word 0, or words 4..7 while u0..u3 are used (the state-block convention)"""
    def __init__(self, pc, word, lane, why):
        self.pc, self.word, self.lane, self.why = pc, word, lane, why

    def __repr__(self):
        return 'stack word %d (lane %d) at pc %d: %s' % (self.word, self.lane, self.pc, self.why)


class Frame(object):
    def __init__(self, nest, saved):
        self.nest, self.saved = nest, saved


class Group(object):
    """one threadgroup of a dispatch"""
    def __init__(self, mach, gid):
        self.mach, self.gid = mach, gid
        self.tg = bytearray(mach.tgmem)
        n = mach.local[0] * mach.local[1] * mach.local[2]
        self.nthreads = n
        self.simds = [SimdGroup(self, i) for i in range((n + LANES - 1) // LANES)]


class SimdGroup(object):
    def __init__(self, group, idx):
        self.group, self.mach, self.idx = group, group.mach, idx
        self.regs = [[0] * NREG for _ in range(LANES)]
        self.flags = [0] * 16
        n = group.nthreads - idx * LANES
        self.valid = (1 << min(LANES, n)) - 1
        self.mask = self.valid
        self.alive = self.valid
        self.stack = []
        self.scope_lanes = {}
        self.pc = 0
        self.done = False
        self.at_barrier = False
        self.dropped = {}              # (lane, half) -> pc of the dropping read (strict mode)
        self._drops = []
        self._written = set()
        self.wlog = []
        self.steps = 0
        self.cur = None
        self.stk = {}                  # S6 per-thread stack: (lane, word) -> 32-bit value, only words that were written
        self.stk_hist = {}             # k25: (lane, word) -> (step of the latest store, the word before it); see Machine.stack_lag and ops.ld_stack
        self.produced = set()                         # fix pass 1: tokens some producer has set in this simdgroup (a wait for a token already retired is a redundant wait, not an error)
        self.pend = {t: [] for t in range(1, 9)}      # fix pass 1, token model (Machine.tokens): token -> [(pc, halves written, flags word, is stack reload)]

    # ------------------------------------------------------------ thread ids
    def lin(self, lane):
        return self.idx * LANES + lane

    def local_xyz(self, lane):
        lx, ly, lz = self.mach.local
        i = self.lin(lane)
        return (i % lx, (i // lx) % ly, i // (lx * ly))

    def sr(self, name, lane):
        m = self.mach
        lx, ly, lz = m.local
        gx, gy, gz = self.group.gid
        L = self.local_xyz(lane)
        T = {'X': 0, 'Y': 1, 'Z': 2}
        if name.startswith('SR_TP_IN_GRID_'):
            k = T[name[-1]]
            return (self.group.gid[k] * m.local[k] + L[k]) & M32
        if name in ('SR_TG_X', 'SR_TG_Y', 'SR_TG_Z'):
            return self.group.gid[T[name[-1]]]
        if name in ('SR_LOCAL_X', 'SR_LOCAL_Y', 'SR_LOCAL_Z'):
            return L[T[name[-1]]]
        if name in ('SR_TG_X_SIZE', 'SR_TG_Y_SIZE', 'SR_TG_Z_SIZE'):
            return m.local[T[name[-6]]]
        if name in ('SR_TG_DISP_X_SIZE', 'SR_TG_DISP_Y_SIZE', 'SR_TG_DISP_Z_SIZE'):
            raise Unsupported(14981, '%s: the reference says threadgroups_per_grid, but hardware kernel g5_sr_tgdisp_x read 64 for a grid of one 64-thread group' % name)
        if name == 'SR_LIN_ID':
            return self.lin(lane)
        if name == 'SR_SIMD_ELEM':
            return lane
        if name == 'SR_SIMD_GRP':
            return self.idx
        if name == 'SR_PVSIMD':
            # INFERRED (INTERP-GAPS): the reference only says "active-lane mask"; the one use is `== 0` to elect one lane: number of active lanes below this one
            return bin(self.mask & ((1 << lane) - 1)).count('1')
        if name == 'SR_TVSIMD':
            # INFERRED (INTERP-GAPS): the number of active lanes of the simdgroup (hardware: 32 for a full simdgroup, g5_sr_tvsimd / g5_d40)
            return bin(self.mask).count('1')
        raise Unsupported(14980, 'special register %s' % name)

    # ------------------------------------------------------------ registers
    def _chk(self, n, what):
        if n >= 126:
            raise Undefined('%s of R%d: R126/R127 are not usable (ISA reference 1.3)' % (what, n))

    def _half_idx(self, kind, n):
        return [2 * n, 2 * n + 1] if kind == 'R' else [2 * n] if kind == 'RL' else [2 * n + 1]

    def _read_reg(self, kind, n, lane, lastuse):
        self._chk(n, 'read')
        if self.mach.strict:
            for h in self._half_idx(kind, n):
                d = self.dropped.get((lane, h))
                if d is not None:
                    self.mach.violations.append(Violation(self.pc_insn, 'R%d%s' % (n, kind[1:]), lane, d))
        v = self.regs[lane][n]
        if kind == 'RL':
            v &= 0xffff
        elif kind == 'RH':
            v >>= 16
        return v

    def rs(self, ins, i, modpos=True):
        """per-lane list of the source operand i (modifier at i+1). Returns (values, modifier)"""
        k, n = ins.ops[i]
        mod = 0
        if k in ('R', 'RL', 'RH', 'U/2', 'U/4', 'U/8') and modpos and i + 1 < len(ins.ops):
            mod = ins.ops[i + 1][1] if ins.ops[i + 1][0] == '#' else 0
        if k == '#':
            return [n & M32] * LANES, 0
        if k == '?':
            raise Unsupported(ins.op, 'operand %d of this encoding was not decodable (value not in the training data)' % i)
        if k in ('R', 'RL', 'RH'):
            vals = [0] * LANES
            for lane in range(LANES):
                if self.mask >> lane & 1:
                    vals[lane] = self._read_reg(k, n, lane, mod & 0x10)
            if mod & 0x10:
                self._drops.append((k, n))
            return vals, mod
        if k.startswith('U/'):
            w = int(k[2:])
            v = self.mach.uniform(n, w)
            return [v & M32] * LANES, mod
        raise Unsupported(ins.op, 'source operand kind %s' % k)

    def src_pair(self, ins, i):
        """a 64-bit value in a register pair or uniform window: per-lane list of ints (64 bit)"""
        k, n = ins.ops[i]
        if k.startswith('U/'):
            return [self.mach.uniform64(n)] * LANES, 0
        if k == 'Rx2':
            mod = ins.ops[i + 1][1]
            vals = [0] * LANES
            for lane in range(LANES):
                if self.mask >> lane & 1:
                    vals[lane] = self._read_reg('R', n, lane, 0) | self._read_reg('R', n + 1, lane, 0) << 32
            if mod & 0x10:
                self._drops += [('R', n), ('R', n + 1)]
            return vals, mod
        raise Unsupported(ins.op, '64-bit address operand kind %s' % k)

    def wr(self, ins, i, vals):
        """write per-lane values to destination operand i (active lanes only)"""
        k, n = ins.ops[i]
        if k in ('R', 'RL', 'RH'):
            if n >= 126:
                return                      # write sink (ISA reference 1.3: writing R126 is harmless)
            for lane in range(LANES):
                if not self.mask >> lane & 1:
                    continue
                v = vals[lane] & M32
                r = self.regs[lane]
                if k == 'R':
                    r[n] = v
                elif k == 'RL':
                    r[n] = (r[n] & 0xffff0000) | (v & 0xffff)
                else:
                    r[n] = (r[n] & 0xffff) | ((v & 0xffff) << 16)
                for h in self._half_idx(k, n):
                    self.dropped.pop((lane, h), None)
            self._written.update(self._half_idx(k, n))
            if self.mach.trace is not None:
                self.wlog.append('%s%d%s=%s' % ('R', n, k[1:], ' '.join('%x' % (vals[l] & M32) for l in range(LANES) if self.mask >> l & 1)[:96]))
            return
        raise Unsupported(ins.op, 'destination operand kind %s' % k)

    def wr_words(self, ins, i, words_per_lane):
        """destination Rx2/3/4 or R: words_per_lane = list (per lane) of word lists"""
        k, n = ins.ops[i]
        nw = int(k[2:]) if k.startswith('Rx') else 1
        for w in range(nw):
            if k in ('R', 'RL', 'RH'):
                kk = k
            else:
                kk = 'R'
            self.wr(Insn(ins.op, [(kk, n + w)]), 0, [(words_per_lane[l][w] if words_per_lane[l] else 0) for l in range(LANES)])

    def flagvec(self, o):
        k, n = o
        if k == FLAG_TRUE:
            return M32
        if k == FLAG_FALSE:
            return 0
        if k == 'FLAG':
            return self.flags[n]
        raise Unsupported(0, 'flag operand %s' % k)

    # ------------------------------------------------------------ stack (S6)
    def stack_word(self, ins, slot):
        """slot operand `#2w` -> word w; faults outside the declared frame, odd slot indices are undefined"""
        if slot & 1:
            raise Undefined('op%d: stack slot #%d is an odd half index (slots are even: word w = #2w)' % (ins.op, slot))
        w = slot >> 1
        f = self.mach.frame
        if w >= f:
            raise MemFault('stack word %d is outside the declared frame of %d words (%s)' % (w, f, 'no frame declared: specTPR A = B = 0' if not f else 'op%d slot #%d' % (ins.op, slot)))
        return w

    def stack_strict(self, w, lane):
        if not self.mach.strict:
            return
        if w == 0:
            self.mach.violations.append(StackViolation(self.pc_insn, w, lane, 'word 0 is unknown (ANSWER E8): a kernel must not use it'))
        elif 4 <= w <= 7 and self.mach.u03_used:
            self.mach.violations.append(StackViolation(self.pc_insn, w, lane, 'words 4..7 hold the state block\'s save of u0..u3 (ANSWER E8) and this kernel reads u0..u3'))

    # ------------------------------------------------------------ execution
    def finish_insn(self):
        for k, n in self._drops:
            if n >= 126:
                continue
            hs = [h for h in self._half_idx(k, n) if h not in self._written]     # the destination overwrite ends the value
            for lane in range(LANES):
                if self.mask >> lane & 1:
                    for h in hs:
                        if h & 1:
                            self.regs[lane][n] &= 0xffff
                        else:
                            self.regs[lane][n] &= 0xffff0000
                        self.dropped[(lane, 2 * n + (h & 1))] = self.pc_insn
        self._drops = []
        self._written = set()

    def _token_model(self, ins):
        """fix pass 1: the wait / token discipline of the compiler on the instructions that really execute (strict mode of the oracle for compiler output; OFF by default, 42 table kernels
        read results without a wait). Findings are TokenViolation entries of machine.violations:
          read of a pending load result without its wait bit (review b01), overwrite of a pending destination (b04), a second pending producer of the same rld token 1..7 or a wait for a token
          with nothing pending (b05 / b10), bit 37 on a token-8 producer that is not the last of its waited batch or missing on the last (b05), something pending at a pop / jump / break.
        NOT modelled, so NOT caught: latency itself (a missing wait has no effect on the data here: the interpreter completes every load at once), divergence (the state is per simdgroup),
        waits a hand-written listing puts on instructions the model does not know the layout of."""
        from .layout import roles
        from .lastuse import reads_writes
        m = self.mach
        pat = roles(ins.op, ins.ops)
        if pat is None:
            return
        viol = m.violations
        fi = 2 if ins.op == 615 else 1 if pat[0] in 'dSf' else 0
        fl = ins.ops[fi][1] if fi < len(ins.ops) and ins.ops[fi][0] == '#' and ins.ops[fi][1] is not None else 0
        waits = [t for t in range(1, 9) if fl >> (23 + t) & 1]
        rd, wr = reads_writes(ins)
        rhalves = set().union(*[h for (_i, h, _m) in rd]) if rd else set()
        if ins.op == 615:                          # its flags word 0x80700000 always carries the token-8 wait bit: a wait only when it reads a pending token-8 result
            waits = [t for t in waits if t != 8 or any(rhalves & dh for (_p, dh, _f, _r) in self.pend[8])]
        base_wait = {15312: {1}, 17166: {1}, 16959: {1}}.get(ins.op, set())          # the shifts carry the token-1 wait bit as part of their form (hardware kernels shl / lshr / ashr)
        tag = lambda why: TokenViolation(self.pc_insn, why)
        for t in waits:
            if not self.pend[t] and t not in base_wait and t not in self.produced:
                viol.append(tag('waits token %d (bit %d) that nothing produced' % (t, 23 + t)))
        if ins.op in (597, 598, 599, 593, 603, 478, 482, 595):
            for t in range(1, 9):
                if self.pend[t]:
                    viol.append(tag('op%d with token %d still pending (instruction at pc %d)' % (ins.op, t, self.pend[t][0][0])))
        if ins.op == 602:
            for t in range(1, 9):
                if self.pend[t] and t not in waits:
                    viol.append(tag('push with token %d pending that it does not wait for' % t))
        wset = set(wr)
        for t in range(1, 9):
            if t in waits:
                continue
            for (pp, dh, _f, _r) in self.pend[t]:
                if rhalves & dh:
                    viol.append(tag('reads a result of the load at pc %d (token %d) without waiting for it' % (pp, t)))
                if wset & dh:
                    viol.append(tag('overwrites the destination of the pending load at pc %d (token %d)' % (pp, t)))
        for t in waits:
            if t == 8 and self.pend[8] and ins.op != 615:
                nonrl = [p for p in self.pend[8] if not p[3]]
                for p in self.pend[8]:
                    has = bool(p[2] >> 37 & 1)
                    if has and not (nonrl and p is nonrl[-1]):
                        viol.append(tag('bit 37 on the load at pc %d, which is not the last of its waited batch' % p[0]))
                    if nonrl and p is nonrl[-1] and not has:
                        viol.append(tag('the last load of the waited batch (pc %d) lacks bit 37' % p[0]))
            self.pend[t] = []
        if ins.op not in (602, 603, 597, 598, 599, 593, 595, 478, 482, 706, 14404, 466, 615):
            tok = fl >> 20 & 0xf
            if tok:
                if tok > 8:
                    viol.append(tag('token field %d is not 1..8' % tok))
                else:
                    if tok != 8 and self.pend[tok]:
                        viol.append(tag('rld token %d produced again while the result of pc %d is pending' % (tok, self.pend[tok][0][0])))
                    self.pend[tok].append((self.pc_insn, wset, fl, ins.op == 14982))
                    self.produced.add(tok)

    def step(self):
        m = self.mach
        ins = m.at[self.pc]
        self.pc_insn = self.pc
        self.cur = ins
        self.pc += ins.length
        self.steps += 1
        if self.steps > m.max_steps:
            raise Hang('instruction budget of %d exhausted in simdgroup %d (pc %d)' % (m.max_steps, self.idx, self.pc_insn))
        fn = OPS.get(ins.op)
        if fn is None:
            raise Unsupported(ins.op, 'no semantics (not in the subset)')
        self.wlog = []
        mask0 = self.mask
        if m.tokens:
            self._token_model(ins)
        fn(self, ins)
        self.finish_insn()
        if m.trace is not None:
            m.trace({'group': self.group.gid, 'simd': self.idx, 'pc': self.pc_insn, 'insn': ins.text(), 'name': m.name_of(ins.op), 'mask_before': mask0, 'mask': self.mask,
                     'stack': [(f.nest, f.saved) for f in self.stack], 'writes': list(self.wlog), 'violations': len(m.violations)})

    def run(self):
        """run until `end` or a barrier"""
        while not self.done and not self.at_barrier:
            self.step()


class Machine(object):
    default_stack_gap = 4          # see Machine.stack_gap (tests of older hand-made programs that put a reload next to its store set it to 0)
    def __init__(self, code, grid=(64, 1, 1), local=(64, 1, 1), tgmem=0, strict=False, trace=None, frame=0):
        self.frame = frame            # S6: stack frame in 32-bit words per thread (specTPR A = B); 0 = none declared: every stack access faults (hardware: #1252)
        self.prog = code if isinstance(code, list) else decoder.decode(code)
        self.at = {i.offset: i for i in self.prog}
        self.grid, self.local, self.tgmem = tuple(grid), tuple(local), tgmem
        self.ngroups = tuple(-(-g // l) for g, l in zip(self.grid, self.local))
        self.strict, self.trace = strict, trace
        self.cf_counter = os.environ.get('AGX3_INTERP_CF') != 'stack'     # section 18: the counter model of the execution mask (ops.counter_*), the default since GG6G2 (the compiler's AGX3C_NEST_APPLE amounts, hardware-proven); AGX3_INTERP_CF=stack = the old stack model
        self.tokens = False           # fix pass 1: the wait / token model of the compiler (SimGroup._token_model), set by the caller after setup
        self.violations = []
        self.max_steps = MAX_STEPS
        self.mem = Memory()
        self.U = {}
        self.warnings = []
        # k25 (hardware FAIL 2026-11-21, k25-debug-report.md): a reload 1 instruction after the store of the same word returned the word's previous content. stack_gap = the
        # distance (executed instructions of the simdgroup) at or below which strict mode reports a reload after a store of the same word (hardware: 1 fails, 5 passes (k23), 2..4
        # unknown); stack_lag = device model: such a reload returns the previous content (0 = off, the default; 1 reproduces k25 seed 0 exactly).
        self.stack_gap = Machine.default_stack_gap
        self.stack_lag = 0
        self.stack_min = 1 << 60       # the smallest store -> reload distance (executed instructions of one simdgroup, same word and lane) seen in this run; 1 << 60 = no reload followed a store
        self.u03_used = any(o[0].startswith('U/') and o[1] is not None and o[1] < 4 for i in self.prog for o in i.ops)   # S6: the kernel reads u0..u3 (state-block words 4..7 convention)
        self.simds_done = []          # every simdgroup after its group finished (tests and debugging inspect registers / flags)

    def name_of(self, op):
        from . import names
        return names.NAMES.get(op, 'op%d' % op)

    def uniform(self, n, w):
        if w == 8:
            return self.uniform64(n)
        v = self.U.get(n, 0)
        return v & 0xffff if w == 2 else v

    def uniform64(self, n):
        return self.U.get(n, 0) | self.U.get(n + 1, 0) << 32

    def run(self):
        gx, gy, gz = self.ngroups
        for z in range(gz):
            for y in range(gy):
                for x in range(gx):
                    self.run_group((x, y, z))

    def run_group(self, gid):
        g = Group(self, gid)
        while True:
            for s in g.simds:
                if not s.done and not s.at_barrier:
                    s.run()
            live = [s for s in g.simds if not s.done]
            if not live:
                self.simds_done.extend(g.simds)
                return
            if all(s.at_barrier for s in live):
                if len(live) != len(g.simds):
                    raise Hang('barrier with simdgroups already finished (the hardware behaviour is undefined)')
                for s in live:
                    s.at_barrier = False
                continue
            raise Hang('barrier cannot be released')
