/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tbmon.h: bring-up monitor, READ-ONLY commands.
 *
 * Commands: `pmgr` (check H1), `hpm <port>` (check H2), `fwpeek <port>` (check H4a).
 * Writes are not part of this: there is no write command and the ops table is used for read32 only.
 *
 * PERFORMANCE: a command runs once when the operator asks for it. No timer, no poll, no wait, no loop that re-reads a
 * register until it changes, no state kept between commands; an idle monitor costs nothing. Switch TB_MON; to be removed
 * once the Windows drivers pass the same checks.
 *
 * Output is returned in a caller buffer (EL2 prints it, the host test compares it). Lines are `TBV <check> PASS|FAIL ...`
 * (the verdict) and `TBMON ...` (operator detail, never a verdict). No libc formatting is used.
 *
 * Port 1 (debug link) is refused before any read. An ACIO-side window is read only after the PS word of its real PMGR
 * record shows the domain on (the `fwpeek` precondition). No globals.
 */
#ifndef TBSVC_TBMON_H
#define TBSVC_TBMON_H

#include <stddef.h>
#include <stdint.h>
#include "../tbcore/tbcore_ops.h"
#include "../tbcore/hpm_mediator.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Return codes of tbmon_*: 0 = a PASS line was written, 1 = a FAIL line was written, negative = nothing was read. */
#define TBMON_PASS 0
#define TBMON_FAIL 1
#define TBMON_E_ARG (-1)   /* unknown command / malformed argument */
#define TBMON_E_PORT1 (-2) /* port 1 (debug link) refused; a FAIL line is still written for the script */
#define TBMON_E_BUF (-3)   /* output buffer too small */

struct tbmon_plat {
	const struct tb_ops *ops; /* read32 only; required */
	/* Fault-safe read: returns 0 and *val, or non-zero when the access faulted (EL2: a guarded load that catches the
	 * abort). NULL = use ops->read32 and assume no fault (host tests of the happy path only). */
	int (*read32_safe)(void *ctx, uint64_t addr, uint32_t *val);
	void *ctx; /* handed to read32_safe and link_alive */
	/* HPM register reads over SPMI ; NULL = not available (`hpm` refuses, `pmgr` prints hpm_data=na). */
	const struct hpm_med_bus *hpm;
	/* Plug-event count kept by the mediator ; NULL prints plugcnt=na. */
	const struct hpm_med *med;
	/* 1 when the debug (KIS) link answers, 0 when not; NULL prints link=na. */
	int (*link_alive)(void *ctx);
	/* One guarded read of ATC PHY register row `row` (tb_phy_cio_seq.h numbering) of `port` at byte offset `off`; 0 = ok, non-zero = row unknown / fault.
	 * NULL = the `dpalt` command prints the PHY fields as na. Only rows 2 and 39 are asked for. */
	int (*phy_rd)(void *ctx, unsigned port, unsigned row, uint32_t off, uint32_t *val);
};

/* H1: PS words of the ATC1 / ATC2 groups, the CIO reconfig register and the Data Status word of hpm1 / hpm2.
 *   TBV H1 PASS ps_cio=0x%03x reconfig=0x%08x hpm_data=0x%08x faults=0 link=alive
 *   TBV H1 FAIL fault=0x<addr> | TBV H1 FAIL bus=hpm<port> | TBV H1 FAIL link=lost */
int tbmon_pmgr(const struct tbmon_plat *p, char *out, size_t cap);

/* H2: Status (0x1a), Data Status (0x5f), cable identity (0x49) and two probe reads (0x24, 0x59) of port 2 or 3.
 *   TBV H2 PASS port=2 data=0x%08x status=0x%08x cio=1 gen=<n> spd=<n> plugcnt=<n> id49=0x%08x r24=<ok|absent> r59=<ok|absent>
 *   TBV H2 FAIL cio=0 data=0x%08x | TBV H2 FAIL bus=0x<reg> | TBV H2 FAIL refused=port1 */
int tbmon_hpm(const struct tbmon_plat *p, unsigned port, char *out, size_t cap);

/* H4a: ACIO PS word, CIO reconfig state and the first word of the preloaded firmware segments of port 2 or 3.
 *   TBV H4a PASS ps=0x%03x reconfig=<idle|busy> fw_present=<0|1> txt0=0x%08x
 *   TBV H4a FAIL stage=ps ps=0x%03x (nothing beyond the PS word and the reconfig register was read) |
 *   TBV H4a FAIL fault=0x<addr> | TBV H4a FAIL refused=port1 */
int tbmon_fwpeek(const struct tbmon_plat *p, unsigned port, char *out, size_t cap);

/* Raw HPM register read of port 2 or 3, register from the fixed allow-list (0x03 0x14 0x1a 0x24 0x28 0x48 0x49 0x59 0x5e 0x5f), len 1..64 (0 = the
 * register's default). One line: `tb hpm: port=N reg=0xRR len=L data=<hex bytes, register order>` or `tb hpm: port=N reg=0xRR len=L error=<why>`;
 * port 1: `tb hpm: refused port=1 ...` and TBMON_E_PORT1, before anything is read. */
int tbmon_hpm_raw(const struct tbmon_plat *p, unsigned port, uint32_t reg, uint32_t len, char *out, size_t cap);

/* PS words of the ATC1 / ATC2 domains and the CIO reconfig register, one line each (`tb ps: <name> <addr>=<word>`), read only. */
int tbmon_ps(const struct tbmon_plat *p, char *out, size_t cap);

/* DP alt mode status of port 2 or 3 (read only, nothing is entered or changed): HPM Status / Data Status decoded for DP (N8 DP, N9 sink, N11:10 pin
 * assignment, N15 HPD level, N13 HPD irq, transports), the raw DP SID status (0x58, 9 bytes, layout UNKNOWN on Apple HPM), the COMMON_DP_0..3 PS words of the
 * ATC and the PHY: R39 state, and row 2 lane mode (+0x6c) and protocol (+0x78) only when R39 says the PHY is up.
 *   TBV DPALT PASS port=N status=0x.. data=0x.. dp=<0|1> sink=<0|1> pin=<n> hpd=<0|1> irq=<0|1> cio=<0|1> usb3=<0|1> flip=<0|1> dpsid=<hex> ps_dp=<4 words> phy=<off|up|partial|na> lane=<0x..|na> proto=<0x..|na>
 *   TBV DPALT FAIL ... | TBV DPALT FAIL refused=port1.   A port argument of 0 means both ports 2 and 3. */
int tbmon_dpalt(const struct tbmon_plat *p, unsigned port, char *out, size_t cap);

/* Parse "pmgr", "ps", "dpalt [<port>]", "hpm <port>", "hpm <port> <reg> [len]" or "fwpeek <port>" (single spaces / tabs, port decimal) and run it. TBMON_E_ARG otherwise. */
int tbmon_run(const struct tbmon_plat *p, const char *cmd, char *out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* TBSVC_TBMON_H */
