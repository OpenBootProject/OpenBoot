# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""S6 interpreter: the per-thread stack model (op615 store, op14982 reload), the declared frame, strict-mode checks, raw pointer-table slots, long extra slots.

The hardware-passed spill kernels (c2_spill_*, rp2x_spill_own) are replays of whole captures and are NOT entries of the kernel table (win/gpu/agxkmd/core/agx_ktab_data.h has no op615 /
op14982 at all: test_no_table_kernel_has_stack_ops pins that). The only kernel-table style spill kernels are the two of the ktabx branch (not yet run on hardware): their entries are read
from the ktabx worktree's generated header when it is present (read-only; the bytes are the generator's output) and run here with the extended interpreter.
"""
import os

import pytest

from tools.agx3c.interp import decoder, ktab, runner, textasm
from tools.agx3c.interp.errors import MemFault, Undefined
from tools.agx3c.interp.machine import Machine, StackViolation
from tools.agx3c.asm import blackbox as BB

KX = "<repo>/win/gpu/agxkmd/core/agx_ktab_data.h"


@pytest.fixture(autouse=True)
def _old_programs_put_a_reload_next_to_its_store(monkeypatch):
    """these hand-made programs and the ktabx kernels test the stack MODEL (frame, per-lane words, masks, strictness of words 0 / 4..7) and put a reload right behind its store, which the k25 finding
    (hardware FAIL 2026-11-21) makes a strict-mode report (Machine.stack_gap = 4); that check has its own tests in test_stack_gap.py, so it is off here"""
    monkeypatch.setattr(Machine, "default_stack_gap", 0)


def need_bb():
    ok, why = BB.available()
    if not ok:
        pytest.skip(why)


def kx(name):
    if not os.path.isfile(KX):
        pytest.skip("ktabx header absent")
    return {k.name: k for k in ktab.load(KX)}[name]


def run_text(lines, frame=4, strict=True, grid=(32, 1, 1), local=(32, 1, 1), nout=32, u0_used=True):
    """a text program with the S6 frame; buffer slot 1 = out (sentinel)"""
    prog = textasm.load(lines)
    cfg = ktab.Cfg(grid=grid, local=local, nin=64, nout=nout, frame=frame)
    k = ktab.Kernel(0, "t", 0, 0, b"", list(range(64)), [0] * nout, cfg)
    m, out = runner.run_kernel(k, strict=strict, prog=prog)
    return m, out[:nout]


HEAD = ["rld r1, sr23"]
STORE = ["stdev.10 [u2 + r1], r0"]


def test_no_table_kernel_has_stack_ops():
    """the hardware-passed kernel table has no spill kernel: nothing to reproduce there (the replays are Apple captures); report this, do not claim a verification"""
    n = 0
    for k in ktab.load():
        try:
            prog = decoder.decode(k.code)
        except Exception:                        # noqa: BLE001
            continue
        n += sum(1 for i in prog if i.op in (615, 14982))
    assert n == 0


def test_kx_spill_frame4_reproduces_expected():
    need_bb()
    k = kx("kx_spill_frame4")
    assert k.cfg.frame == 4
    prog = textasm.load(BB.disassemble(k.code))
    m, out = runner.run_kernel(k, strict=True, prog=prog)
    assert runner.compare(k, out) == (0, [], 0) and not m.violations
    assert out[:64] == [0x13572468] * 64            # the clobber 0x0badf00d would mean the reload did not happen


def test_kx_spill_frame4_faults_without_frame_and_with_a_small_one():
    need_bb()
    k = kx("kx_spill_frame4")
    prog = textasm.load(BB.disassemble(k.code))
    for fr in (0, 1):                               # word 1 needs a frame of at least 2 words
        k.cfg.frame = fr
        with pytest.raises(MemFault):
            runner.run_kernel(k, strict=True, prog=prog)
    k.cfg.frame = 2
    m, out = runner.run_kernel(k, strict=True, prog=prog)
    assert out[:64] == [0x13572468] * 64            # frame 2 suffices; the loader's 4 is the roundup, not a need of the interpreter


def test_kx_raw_args_reproduces_expected():
    need_bb()
    k = kx("kx_raw_args")
    assert k.cfg.rawmask == 0xc and k.cfg.raw[2] == 0x5a5a123401234567 and k.cfg.raw[3] == 0xa5a5c3c389abcdef
    prog = textasm.load(BB.disassemble(k.code))
    m, out = runner.run_kernel(k, strict=True, prog=prog)
    assert runner.compare(k, out) == (0, [], 0) and not m.violations
    assert out[0] == 0x8acf1356 and out[64] == 0xc94e4629 and out[128] == 0xffffd5f7      # lo sum, lo product, hi sum of the report
    # u(2k) = low word, u(2k+1) = high word of the raw slot
    mm = runner.setup(k, strict=True, prog=prog)
    assert (mm.U[4], mm.U[5], mm.U[6], mm.U[7]) == (0x01234567, 0x5a5a1234, 0x89abcdef, 0xa5a5c3c3)


def test_round_trip_and_per_lane_stack():
    """every lane has its own stack: lane id in, lane id out; two slots do not alias"""
    m, out = run_text(HEAD + ["ldimm r5, 0x111", "op11082 R0, #0x0, R1, #0x0, R5, #0x0", "op615 #2, #0, #0x80700000, R0, #0x10", "ldimm r6, 0x222", "op11082 R4, #0x0, R1, #0x0, R6, #0x0",
                              "op615 #4, #0, #0x80700000, R4, #0x10", "op14982 R0, #0x800000, #4, #0, #0x800000", "op14982 R4, #0x800000, #2, #0, #0x800000"] +
                      ["stdev.10 [u2 + r1], r0", "end"], frame=4)
    assert out == [0x222 + i for i in range(32)] and not m.violations
    m, out = run_text(HEAD + ["ldimm r5, 0x111", "op11082 R0, #0x0, R1, #0x0, R5, #0x0", "op615 #2, #0, #0x80700000, R0, #0x10", "op14982 R0, #0x800000, #2, #0, #0x800000"] + STORE + ["end"], frame=4)
    assert out == [0x111 + i for i in range(32)]


def test_masked_lanes_do_not_store_and_do_not_reload():
    """lanes with tid > 5 store 0xaa inside an if scope; after the scope every lane reloads: only the lanes that stored read a value, the others read a never-written word (strict flags them)"""
    POP = "op597 #0x22200000000, #1"
    lines = HEAD + ["ldimm r2, 0xaa", "ldimm r0, 0x55", "op11169 FLAG0, #0x0, #0xa, R1, #0x20, #5", "op602 #0x0, FLAG0, #0x1",
                    "op615 #2, #0, #0x80700000, R2, #0x10", POP, "op14982 R0, #0x800000, #2, #0, #0x800000"] + STORE + ["end"]
    m, out = run_text(lines, frame=4, strict=True)
    st = [v for v in m.violations if isinstance(v, StackViolation)]
    assert sorted(v.lane for v in st) == list(range(6)) and all("never wrote" in v.why for v in st)
    assert out == [0 if l <= 5 else 0xaa for l in range(32)]


def test_strict_flags_a_reload_of_a_word_never_written():
    m, out = run_text(HEAD + ["op14982 R0, #0x800000, #2, #0, #0x800000"] + STORE + ["end"], frame=4, strict=True)
    st = [v for v in m.violations if isinstance(v, StackViolation)]
    assert len(st) == 32 and "never wrote" in st[0].why and out == [0] * 32
    m, out = run_text(HEAD + ["op14982 R0, #0x800000, #2, #0, #0x800000"] + STORE + ["end"], frame=4, strict=False)
    assert not m.violations


def test_out_of_frame_access_faults_both_directions():
    for line in ("op615 #8, #0, #0x80700000, R1, #0x0", "op14982 R0, #0x800000, #8, #0, #0x800000"):      # word 4 of a 4-word frame
        with pytest.raises(MemFault):
            run_text(HEAD + [line] + STORE + ["end"], frame=4)
    for fr in (0,):
        with pytest.raises(MemFault):
            run_text(HEAD + ["op615 #2, #0, #0x80700000, R1, #0x0"] + STORE + ["end"], frame=fr)


def test_odd_slot_is_undefined():
    with pytest.raises(Undefined):
        run_text(HEAD + ["op615 #3, #0, #0x80700000, R1, #0x0"] + STORE + ["end"], frame=4)


def test_word_zero_and_words_4_to_7_are_strict_violations_when_u0_to_u3_are_read():
    # the program reads u2 (the out buffer base) = u0..u3 are used: words 4..7 and word 0 are off limits
    body = HEAD + ["op615 #{s}, #0, #0x80700000, R1, #0x0", "op14982 R0, #0x800000, #{s}, #0, #0x800000"] + STORE + ["end"]
    for slot, bad in ((2, False), (6, False), (8, True), (0xa, True), (0xe, True), (0x10, False), (0, True)):
        m, out = run_text([l.replace("{s}", str(slot)) for l in body], frame=16, strict=True)
        st = [v for v in m.violations if isinstance(v, StackViolation)]
        assert bool(st) == bad, (slot, st[:1])
        assert out == list(range(32))                      # the stack itself works at those words: only the convention is violated
    m, out = run_text([l.replace("{s}", "8") for l in body], frame=16, strict=False)
    assert not m.violations


def test_words_4_to_7_are_fine_when_u0_to_u3_are_not_read():
    prog = textasm.load(["op615 #8, #0, #0x80700000, R1, #0x0", "op14982 R0, #0x800000, #8, #0, #0x800000", "end"])
    m = Machine(prog, (32, 1, 1), (32, 1, 1), strict=True, frame=16)
    assert m.u03_used is False
    m.run()
    assert not m.violations


def test_extra_slots_longer_than_64_words_and_init_words():
    """runner.setup used to copy 64 words per extra slot and ignored nothing else: a 200-word slot 2 is read back whole; init words reach the out region"""
    prog = textasm.load(["rld r1, sr23", "lddev.14 r0, [u4 + r1]", "stdev.10 [u2 + r1], r0", "end"])
    xin = {2: [0x1000 + i for i in range(200)]}
    cfg = ktab.Cfg(grid=(32, 1, 1), local=(32, 1, 1), nin=64, nout=32, nbuf=3, slot_off={2: 24576}, xin=xin, ninit=2, init=[7, 8])
    k = ktab.Kernel(0, "t", 0, 0, b"", list(range(64)), [0] * 32, cfg)
    m = runner.setup(k, prog=prog)
    assert runner.out_words(m, 2) == [7, 8]
    addr = m.U[4] | m.U[5] << 32
    assert m.mem.u32(addr + 4 * 150) == 0x1000 + 150 and m.mem.u32(addr + 4 * 199) == 0x1000 + 199


def test_raw_slot_pointer_table_value_is_verbatim_and_bits_split_low_high():
    cfg = ktab.Cfg(nbuf=5, nin=64, nout=4, slot_off={2: 24576}, rawmask=0x18, raw={3: 0x1122334455667788, 4: 0xfedcba9876543210})
    k = ktab.Kernel(0, "t", 0, 0, b"", [0] * 64, [0] * 4, cfg)
    m = runner.setup(k, prog=textasm.load(["end"]))
    assert (m.U[6], m.U[7], m.U[8], m.U[9]) == (0x55667788, 0x11223344, 0x76543210, 0xfedcba98)
    assert m.U[4] == (runner.BASE + 24576) & 0xffffffff        # slot 2 is a normal buffer


def test_cfg_parser_reads_frame_rawmask_raw_from_the_generated_header():
    if not os.path.isfile(KX):
        pytest.skip("ktabx header absent")
    ks = {k.name: k for k in ktab.load(KX)}
    assert (ks["kx_spill_frame4"].cfg.frame, ks["kx_spill_frame4"].cfg.rawmask) == (4, 0)
    assert (ks["kx_raw_args"].cfg.frame, ks["kx_raw_args"].cfg.rawmask, sorted(ks["kx_raw_args"].cfg.raw)) == (0, 0xc, [2, 3])
    assert all(k.cfg is None or (k.cfg.frame == 0 and k.cfg.rawmask == 0) for k in ks.values() if not k.name.startswith("kx_"))
