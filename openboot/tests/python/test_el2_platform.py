# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import pathlib


ROOT = pathlib.Path(__file__).resolve().parents[2]
MAIN = (ROOT / "src/main.c").read_text()
SMP = (ROOT / "src/smp.c").read_text()
MTP = (ROOT / "src/ui_mtp_probe.c").read_text()
FALLBACK = (ROOT / "src/ui_fallback.c").read_text()
GFX = (ROOT / "src/ui_gfx.c").read_text()


def test_chainload_stop_requires_handshake_and_pmgr_confirmation():
    assert "smp_stop_secondaries" not in MAIN
    assert "smp_stop_call(index, deep_sleep)" in SMP
    assert "Failed (sleep handshake)!" in SMP
    assert "read64(cpu->impl_reg + 0x100) & 0xff" in SMP
    assert "Failed (still running)!" in SMP
    assert "Presumed stopped" not in SMP
    stop_cpu = SMP.split("static int smp_stop_cpu", 1)[1].split("int smp_init", 1)[0]
    assert stop_cpu.index("printf(\"  Stopped.\\n\");") < stop_cpu.index("memset(&spin_table[index], 0")


def test_raw_proxy_does_not_autostart_secondaries_or_write_rvbar():
    assert "smp_start_secondaries();" not in MAIN
    assert "cpu_features->apple_sysregs_unlocked || !sptm_boot" not in SMP
    assert "cpu_features->apple_sysregs_unlocked || handoff_stopped" not in SMP
    assert "if (cpu_features->apple_sysregs_unlocked)" in SMP
    assert "el2_diag_addr() + 0x800" not in SMP


def test_ui_heartbeat_precedes_bounded_mtp_work_and_failure_is_terminal():
    tick = FALLBACK.split("UI_BX void ui_tick(void)", 1)[1]
    assert tick.index("g_heartbeat++") < tick.index("ui_flush(") < tick.index("ui_mtp_tick(now);")
    mtp_tick = MTP.split("UI_BX void ui_mtp_tick(u32 now_ms)", 1)[1]
    assert mtp_tick.index("if (g_dstate == D_FAIL)") < mtp_tick.index("smc_tick(now_ms);")
    assert "spin++ < 20000" not in MTP and "spin++ < 40000" not in MTP
    assert "spin++ < 64" in MTP
    assert "while (!(rd32(VA_SMC_MBOX + I2A_CTRL) & MBOX_EMPTY))" not in MTP
    flush = GFX.split("UI_BX u32 ui_flush(u64 budget_ticks)", 1)[1].split("UI_BX void ui_gfx_raw_fill", 1)[0]
    assert "tiles >= 8 && now == t0" in flush
    assert "tiles++;" in flush
