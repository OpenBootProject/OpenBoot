/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* openboot/src/mtfw_load.h: pure steps of the trackpad firmware load (no MMIO, no print). Callers: tp_commit, tp_tick, later P:T13.
 * Owner binding 1: the load is host-tested (tests/dbg_host/test_mtfw_load.c) and pinned by tests/dbg_host/check_mtfw.sh, which also
 * pins the console gate line "mtfw: load ok src=<slot|embedded>" printed by tp_finish (ui_mtp_probe.c). */
#ifndef MTFW_LOAD_H
#define MTFW_LOAD_H
#include "ui.h"
/* PROVEN: openboot/src/ui_mtp_probe.c tp_commit (five bodies) and the TP_WATCH branch of tp_tick (5000 ms, two re-pulses, > 3 reports)
 * as they were before this extraction, unchanged on hardware. */
#define MTFW_BODIES        5
#define MTFW_WATCH_MS      5000
#define MTFW_REPULSES      2
#define MTFW_READY_REPORTS 3
enum { MTFW_W_WAIT, MTFW_W_OK, MTFW_W_REPULSE, MTFW_W_GIVEUP };
/* Fills the five DockChannel bodies of the commit in send order; returns MTFW_BODIES. */
u32 mtfw_commit_bodies(u64 iova, u32 len, u8 body[MTFW_BODIES][16], u32 blen[MTFW_BODIES]);
/* TP_WATCH verdict: OK if touch_ready || touch_reports > MTFW_READY_REPORTS; else (elapsed_ms > MTFW_WATCH_MS ?
 * (tries < MTFW_REPULSES ? REPULSE : GIVEUP) : WAIT). */
u32 mtfw_watch(u32 touch_ready, u32 touch_reports, u32 elapsed_ms, u32 tries);
/* 1 only for INPUT_LOAD_OK: the value of the passthrough record's TP_LOADED flag (P:T13 must use this). */
u32 mtfw_tp_loaded_flag(u32 load);
#endif
