/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tbmon_dp.h: the DP video verbs of the `tb` monitor command (TB_DP_VIDEO=1 only): `tb dpx <port> state|attach|link|mode`,
 * `tb tmu <port> read|on`, and the dpx step of `tb off`. See tbmon_dp.c. */
#ifndef TBMON_DP_H
#define TBMON_DP_H

#include <stddef.h>
#include <stdint.h>

struct obcm_enum;

int tbmon_dp_is_cmd(const char *text);
int tbmon_dp_run(const char *text, char *out, size_t cap);
/* `tb off <port>`'s first step: ends the DP video session of the port (nothing when none ran); one summary line into line */
int tbmon_dp_off(unsigned port, char *line, size_t cap);
/* the idle service: called by the monitor's main loop between commands; handles what the attached dcpext0 session has in its mailbox
 * (bounded pass, no wait), prints a progress line at most every 5 s; nothing before `tb dpx 2 attach` PASS or after `tb off 2` */
void tbmon_dp_idle(void);

/* state the verbs read from tbmon_w.c (no MMIO there) */
unsigned tbmon_w_steps(unsigned port);      /* tbmon_w's ST_* bits of the port (bit 0 = tb h3k done this boot) */
int tbmon_w_dpaux_ran(unsigned port);       /* `tb dpaux` ran on the port this boot */
struct obcm_enum *tbmon_w_enum(unsigned port); /* the CM model of `tb enum <port>`, NULL before it */
void tbmon_w_drain(void);                   /* serve the ring-0 notifications pending */
/* 1 when `tb tun <port> 204` left a DP tunnel up in the CM state and the host DP IN adapter's CS_2 says HPD (bit 6); *ha the adapter */
int tbmon_w_dp_tunnel(unsigned port, unsigned *ha, uint32_t *in_cs2);

#endif
