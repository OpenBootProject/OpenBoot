/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Pure SMC session source and iop-smc-nub window check (design.md section 21, D 21.2 and D 21.4). Pure: types.h,
 * smc_proto.h, smc_xport_mbox.h and this header only; no clock of its own (the mailbox io table's now_us), no MMIO, no
 * printf, no store helper, no floating point.
 *
 * Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2 (ACPI CPPC with EL2-backed registers), later a
 * native Windows driver.
 *
 * Source decision (rulings SS-1..SS-3): the trackpad AFE path's session is adopted when the AFE reached DONE (window and
 * next ID from its snapshot, nothing sent); AFE FAIL or any intermediate state is refused with nothing sent; only when the AFE
 * never started (OFF) and the caller allows it (SMC_SESSION_OWN=1 glue) does the session run the AFE's own recipe:
 * AP_PWR_STATE ON on endpoint 0, START_EP 0x20 on endpoint 0 at >= 20 ms, INITIALIZE (ID 0) on endpoint 0x20 at >= 80 ms
 * (both gaps measured from the AP_PWR_STATE ON post), the first endpoint-0x20 message is the window, 3 s bound from the ON
 * post. Each word is posted at most once; the mailbox is not read before INITIALIZE is posted (as the AFE path, which reads
 * I2A only from AF_WIN). The step machine never waits: one smc_sess_step does at most one post or one bounded pop run.
 * INITIALIZE is not formed here: the smc.c glue passes it in as init_word (the only file that defines it). The session never
 * boots, resets, powers down or shuts down the SMC and never answers a management message. */
#ifndef SMC_SESSION_H
#define SMC_SESSION_H

#include "smc_proto.h"
#include "smc_xport_mbox.h"
#include "types.h"

#define SMC_SESS_REGION_PA_T6050 0x28de00000ULL /* PROVEN: iop-smc-nub region-base, runtime ADT text line 6087; ui_mtp_probe.c@22d7368:39 */
#define SMC_SESS_REGION_SZ_T6050 0x140000ULL    /* PROVEN: iop-smc-nub region-size, ADT line 6090; ui_mtp_probe.c@22d7368:40 */
#define SMC_SESS_WIN_CHECK_LEN 64u               /* PROVEN: the AFE path's check length, ui_mtp_probe.c@22d7368:1285 */
#define SMC_SESS_PAGE 0x4000u                    /* PROVEN: one 16 KiB page, ui_mtp_probe.c@22d7368:1285; macOS maps one page */
/* PROVEN ui_mtp_probe.c@22d7368:1338 af_start */
#define SMC_SESS_W_AP_PWR_ON ((0xBULL << 52) | 0x20)
/* PROVEN ui_mtp_probe.c@22d7368:1266 */
#define SMC_SESS_W_START_EP20 ((5ULL << 52) | (0x20ULL << 32) | 2)
/* PROVEN ui_mtp_probe.c@22d7368:1265 */
#define SMC_SESS_T_STARTEP_US 20000u
/* PROVEN ui_mtp_probe.c@22d7368:1273; owner >= 50 ms after START_EP, p5-touch-bringup-plan.md:135 */
#define SMC_SESS_T_INIT_US 80000u
/* PROVEN ui_mtp_probe.c@22d7368:1262 */
#define SMC_SESS_T_WINDOW_US 3000000u

enum smc_afe_state { SMC_AFE_OFF = 0, SMC_AFE_DONE = 1, SMC_AFE_FAIL = 2, SMC_AFE_BUSY = 3 };
struct smc_afe_snap { u8 state; u8 next_id; u64 win; };   /* filled by ui_mtp_smc_peek (BS-3) */
enum smc_sess_src { SMC_SESS_SRC_NONE = 0, SMC_SESS_SRC_AFE = 1, SMC_SESS_SRC_OWN = 2 };
enum smc_sess_why { SMC_SESS_OK = 0, SMC_SESS_TAKEN = 1, SMC_SESS_AFE_OFF = 2, SMC_SESS_AFE_FAIL = 3, SMC_SESS_AFE_BUSY = 4,
                    SMC_SESS_REGION = 5, SMC_SESS_MBOX = 6, SMC_SESS_SEND = 7, SMC_SESS_TIMEOUT = 8, SMC_SESS_WINDOW = 9 };
enum smc_sess_st { SMC_SESS_ST_PENDING = 0, SMC_SESS_ST_OK = 1, SMC_SESS_ST_FAIL = 2 };
/* Own-recipe phases (s->phase); 0 for an adopted or refused session. */
enum smc_sess_phase { SMC_SESS_PH_NONE = 0, SMC_SESS_PH_ON = 1, SMC_SESS_PH_STARTEP = 2, SMC_SESS_PH_INIT = 3, SMC_SESS_PH_WIN = 4 };
struct smc_session {
    struct smc_mbox_xport *mx;
    u64 init_word;              /* INITIALIZE without ID, supplied by the smc.c glue (the only file that defines it) */
    u64 rg_base, rg_size;
    u8 src, why, st, phase, first_id;
    u8 posted;                  /* bit 0 AP_PWR_STATE ON, bit 1 START_EP, bit 2 INITIALIZE: each word at most once */
    u64 t_begin_us, t_on_us, win;
    u32 dropped;                /* other-endpoint messages popped while waiting for the window */
};
const char *smc_sess_why_str(u8 why); /* "ok" "taken" "afe-off" "afe-fail" "afe-busy" "region" "mbox" "send" "timeout" "window"; else "?" */
/* The AFE window predicate (ui_mtp_probe.c@22d7368:1285) with explicit wrap and empty-range refusals: pa != 0, len != 0, rsize != 0,
 * no wrap of pa + len or rbase + rsize, rbase <= pa, pa + len <= rbase + rsize, and [pa, pa + len) inside one 16 KiB page. */
bool smc_window_ok(u64 pa, u32 len, u64 rbase, u64 rsize);
/* Decides the source; posts nothing and pops nothing (an own-recipe begin reads the clock once). Returns s->st: OK (adopted),
 * FAIL (s->why says why) or PENDING (own recipe: drive it with smc_sess_step). */
enum smc_sess_st smc_sess_begin(struct smc_session *s, struct smc_mbox_xport *mx, const struct smc_afe_snap *afe,
                                u64 rg_base, u64 rg_size, bool allow_own, u64 init_word);
/* One non-blocking step of the own recipe. A session that is not PENDING is returned as it is and nothing is touched. */
enum smc_sess_st smc_sess_step(struct smc_session *s);

#endif
