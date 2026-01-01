# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Validator of render programs: the existing checks plus the render-specific ones.

Existing checks, run on the FINAL listing (physical registers): the independent listing checker `asm/lcheck.py` (waits, tokens, read after last use, stack slots) with the operand patterns of the
render ids added for the duration of the call, and the C validators through `agx3c validate FILE --waits` (last use, waits) and `agx3c spill-validate FILE` (the stack discipline incl. the
reload gap rule k25: a reload at most `st_ld_gap` instructions after the store of the same word is rejected). Render programs from this stage never spill (the compiler runs with --no-spill: no
capture of a fragment program with a stack exists), so a stack instruction in a listing is itself a finding.

Render-specific rules (each: name, message):
  end        the program ends with exactly one `end` (4 bytes, 0e000000) and the bytes are even; there is NO compute nop-before-end rule: an `end` at 2 mod 4 is fine (s1-design.md F3: 32 of 89 captured
             pipeline programs have it); a nop directly in front of the final end is not wanted either (none of the 65 captured fragment programs has one that the program did not already need)
  epilogue   pack(s), then pixwait #1 #0x200, pixwait #2 #0xc, lstcol, pixrel #0x20c, end: in this order, once, nothing else in between (template of every captured fragment program);
             four targets (s2): the epilogue of r_mrt4, targets 3, 2, 1, 0
  outputs    number of lstcol = number of render targets written (1 here), mask = the format's (rgba8: #0xf0), the stored register is the destination of the packs
  first      the flags word of the first instruction carries 0x40 (census over the captured fragment programs, tests/test_s1a_census.py)
  noU        no instruction writes a uniform register and none of the ids whose uniform-destination form the black box cannot encode (E21.1: 612 12717 12477 12513 12518 3280 10786, uvst 17766)
  nostack    no stack instruction (615, 14982)
  regs       highest register < 126
"""
import contextlib
import os
import re
import subprocess
import sys
from typing import List, NamedTuple

from tools.agx3c.asm import lcheck
from tools.agx3c.frag import roles as R
from tools.agx3c.interp import layout as L

E21_1_IDS = {612, 12717, 12477, 12513, 12518, 3280, 10786, 17766}
STACK_IDS = {615, 14982}


class Finding(NamedTuple):
    rule: str
    index: int
    message: str

    def __str__(self):
        return '%s at instruction %d: %s' % (self.rule, self.index, self.message)


@contextlib.contextmanager
def render_layout():
    """lcheck reads the operand roles from interp/layout.LAYOUT (compute ids): add the render ids that it does not have, restore afterwards"""
    saved = dict(L.LAYOUT)
    for k, v in R.RENDER.items():
        if k not in saved or k in (3320,):
            L.LAYOUT[k] = v
    try:
        yield
    finally:
        L.LAYOUT.clear()
        L.LAYOUT.update(saved)


def _lines(listing: str):
    out = []
    for raw in listing.splitlines():
        ln = raw.split(';')[0].strip()
        m = re.match(r'^op(\d+)\s*(.*)$', ln)
        if m:
            rest = m.group(2).strip()
            out.append((int(m.group(1)), [t.strip() for t in rest.split(',')] if rest else []))
    return out


def check(listing: str, main_bytes: bytes = None, rt_mask: int = 0xf0, nrt: int = 1) -> List[Finding]:
    F: List[Finding] = []
    prog = _lines(listing)
    if not prog:
        return [Finding('end', 0, 'empty program')]
    ops = [p[0] for p in prog]
    # end
    if ops.count(706) != 1 or ops[-1] != 706:
        F.append(Finding('end', len(prog) - 1, 'the program must end with exactly one end'))
    if main_bytes is not None:
        if main_bytes[-4:] != b'\x0e\x00\x00\x00' or len(main_bytes) % 2:
            F.append(Finding('end', len(prog) - 1, 'bytes do not end with `0e000000` on an even length'))
        if len(ops) >= 2 and ops[-2] == 14404 and not any(o == 14404 for o in ops[:-2]) and False:
            pass
    # epilogue
    if nrt != 4:
        want = [(14764, ['#0x0', '#0x1', '#0x200']), (14764, ['#0x0', '#0x2', '#0xc']), (13971, None), (14763, ['#0x0', '#0x20c']), (706, ['#0x0'])]
    else:      # four targets: the epilogue words of r_mrt4 (code/1bc338a786cde5ef, E23.5); the selector operand of lstcol is 4 x target, target 3 first
        want = [(14764, ['#0x0', '#0x1', '#0x200']), (14764, ['#0x0', '#0x2', '#0xc']), (13971, 3), (14764, ['#0x0', '#0x2', '#0xc0']), (13971, 2), (14763, ['#0x0', '#0xc0']),
                (14764, ['#0x0', '#0x2', '#0x30']), (13971, 1), (14763, ['#0x0', '#0x30']), (13971, 0), (14763, ['#0x0', '#0x20c']), (706, ['#0x0'])]
    tail = prog[-len(want):]
    bad = len(prog) < len(want)
    for (o, a), (wo, wa) in zip(tail, want):
        if o != wo or (isinstance(wa, list) and a != wa) or (isinstance(wa, int) and (len(a) < 4 or int(a[3][1:], 0) != 4 * wa)):
            bad = True
    if bad:
        F.append(Finding('epilogue', max(len(prog) - len(want), 0), 'the last %d instructions must be the epilogue of %d render target(s): %s' %
                         (len(want), nrt, 'pixwait #1 #0x200, pixwait #2 #0xc, lstcol, pixrel #0x20c, end' if nrt != 4 else 'r_mrt4 order (targets 3, 2, 1, 0 with the pixwait / pixrel masks of the capture)')))
    for o in (14764, 13971, 14763):
        extra = [i for i, p in enumerate(prog[:-len(want)]) if p[0] == o]
        if extra:
            F.append(Finding('epilogue', extra[0], 'op%d outside the epilogue' % o))
    # outputs
    n_st = ops.count(13971)
    if n_st != nrt:
        F.append(Finding('outputs', 0, '%d lstcol for %d render target(s)' % (n_st, nrt)))
    for i, (o, a) in enumerate(prog):
        if o == 13971:
            if len(a) != 8 or int(a[2][1:], 0) != rt_mask:
                F.append(Finding('outputs', i, 'lstcol write mask %s, expected #%#x' % (a[2] if len(a) > 2 else '?', rt_mask)))
            dst = [p for p in prog[:i] if p[0] in (10246, 10256, 10248, 10251) and re.match(r'^R%s[LH]$' % re.sub(r'^R(\d+).*', r'\1', a[0]), p[1][0])]
            if not dst:
                F.append(Finding('outputs', i, 'the stored register %s is not the destination of a pack' % a[0]))
    # first
    o0, a0 = prog[0]
    pat = R.PATTERN.get(o0)
    fi = 1 if pat and pat[0] in 'dSf' else 0
    if len(a0) <= fi or not (int(a0[fi][1:], 0) & 0x40):
        F.append(Finding('first', 0, 'the first instruction (op%d) has no 0x40 in its flags word' % o0))
    # noU / nostack / regs
    for i, (o, a) in enumerate(prog):
        if o in E21_1_IDS:
            F.append(Finding('noU', i, 'op%d writes a uniform register / is a vertex-output form: its destination token is lost by the black box (E21.1)' % o))
        pt = R.PATTERN.get(o)
        if pt and pt[0] == 'd' and a and a[0].startswith('U'):
            F.append(Finding('noU', i, 'op%d writes %s (E21.1)' % (o, a[0])))
        if o in STACK_IDS:
            F.append(Finding('nostack', i, 'stack instruction op%d in a render program (no captured fragment program spills)' % o))
        for t in a:
            m = re.match(r'^R(\d+)', t)
            if m and int(m.group(1)) >= 126:
                F.append(Finding('regs', i, 'register %s' % t))
    return F


def existing_checks(listing: str, agx3c_bin: str = None) -> List[Finding]:
    """lcheck on the listing + the C validators when the binary is given"""
    F: List[Finding] = []
    with render_layout():
        for f in lcheck.check(listing):
            F.append(Finding('lcheck:' + f.rule, f.index, f.message))
    if agx3c_bin and os.path.exists(agx3c_bin):
        import tempfile
        d = os.environ.get('AGX3C_FRAG_SCRATCH', './scratch/agx3c-scratch-frag/tmp')
        os.makedirs(d, exist_ok=True)
        with tempfile.NamedTemporaryFile('w', suffix='.s', dir=d, delete=False) as fh:
            fh.write(listing)
            p = fh.name
        try:
            for mode, extra in (('validate', ['--waits']), ('spill-validate', [])):
                r = subprocess.run([agx3c_bin, mode, p] + extra, capture_output=True, text=True)
                if r.returncode != 0:
                    F.append(Finding('agx3c ' + mode, 0, (r.stderr.strip() or r.stdout.strip())[:300]))
        finally:
            os.unlink(p)
    return F
