/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* `monitor cpuperf` (CPUPERF_GUARD=1 builds): the text of the cpuperf status page (cpuperf_status.h; design D§5.6; ).
 * Pure over a copy of the page; the only access is dbg_mem_read of the page itself (guarded, read-only). No globals, no MMIO of its own.
 *
 * Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2 (ACPI CPPC with EL2-backed registers), later a native
 * Windows driver. */

#ifndef DBG_CPUPERF_H
#define DBG_CPUPERF_H

#include "cpuperf_status.h"
#include "types.h"

#define DBG_CPUPERF_RETRY 4 /* attempts of the seqlocked copy before `busy` (EL2CPUS_RETRY of dbg_mon.c) */

enum { DBG_CPUPERF_OK = 0, DBG_CPUPERF_BUSY = 1, DBG_CPUPERF_UNREADABLE = -1 };

/* The lines, in this order (n = the T6050 cluster count, 3):
 *   cpuperf: build flags=0x<2 hex> owner=<boot|svc|?> smc=<off|init-ok|init-fail:<step>|dead>
 *   guard mode=<DISARMED|NORMAL|CTRL|EMERG|?> t_eff=<mC|bad> bad=0x<mask> hard=<n> latched=<0|1> bias=<mC> trip=<none|CTRL|EMERG round=<n> t=<mC|bad>>
 *   c<i> cap=<idx|none> target=<idx|?> psc=0x<16 hex> idx=<idx|?> mhz=<MHz|?> writes=<n> busy=<n> reassert=<n> fault=<n>      (one per cluster)
 *   c<i> cppc req=<idx(MHz)|-> want=<idx|-> applied=<idx(MHz)|?> cap=<idx|-> taken=<n> refused=<n> stores=<n>(up .. down .. park .. noop ..)
 *        state=<idle|verify|resync|dead> status=0x<DVFS status word>        (version 5, CPUPERF_BF_CPPC builds: one per cluster, after its line)
 *   would_write=<n> convention=<none|ok|busy|index|freq|clock> <MHz> deadman=<0|1> hb=<ms>
 *   launch=<cpuperf_why_str> shmem=0x<16 hex>
 *   smc sent=.. done=.. err=.. timeouts=.. late=.. stray=.. notif=.. full=.. crashed=.. perm=.. other_ep=..
 *   sensors s<i>=<mC>/<age>ms ...   (only the sensors with a value; `sensors none` without one)
 *   fans f0=<milli-rpm|-> f1=<milli-rpm|->
 * Writes at most cap bytes with a NUL (cap 0: nothing); returns the length. */
size_t dbg_cpuperf_format(const struct cpuperf_status *s, u32 gts_host, char *buf, size_t cap);
/* The name of the mailbox word gts_host (DBG_GTS_HOST_*): `svc`, `main`, or `none-yet` while no round ran. The gts line of dbg_cpuperf_format ends in ` host=<name>`,
 * from the mailbox word (not part of the status page); `cpuperf gts on|off` prints the same name. */
const char *dbg_cpuperf_gts_host_name(u32 gts_host);

/* The seqlocked copy of the page at addr into *out, as cmd_el2cpus reads its rows: seq, barrier, copy, barrier, seq, at most
 * DBG_CPUPERF_RETRY times. DBG_CPUPERF_OK when both seq reads are equal and even and match the copy; DBG_CPUPERF_BUSY when no attempt
 * was stable; DBG_CPUPERF_UNREADABLE when a guarded read faulted. */
int dbg_cpuperf_read(u64 addr, struct cpuperf_status *out);

/* `cpuperf: not resident` (addr 0), `cpuperf: busy`, `cpuperf: unreadable`, or the lines of dbg_cpuperf_format. scratch holds the copy
 * (the debug core's stack is small). Same buffer rules. */
size_t dbg_cpuperf_show(u64 addr, struct cpuperf_status *scratch, u32 gts_host, char *buf, size_t cap);

/* `cpuperf cppc` (version 5 pages, CPUPERF_BF_CPPC builds; native CPU frequency control): the trap counters, GUARANTEED per cluster and one row per
 * guest CPU: `cpu<i> c<k> en=<0|1> desired=<MHz> min=<MHz> max=<MHz> pl=<0..3>`, then per cluster the request (max over the enabled CPUs, as an idx and
 * MHz) and the idx the DVFS status shows. An older page or a build without the applier prints `cppc: not served ...`. The same buffer rules. */
size_t dbg_cpuperf_format_cppc(const struct cpuperf_status *s, char *buf, size_t cap);
size_t dbg_cpuperf_show_cppc(u64 addr, struct cpuperf_status *scratch, char *buf, size_t cap);

#endif
