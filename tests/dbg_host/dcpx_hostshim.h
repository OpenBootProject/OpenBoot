// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* dcpx_hostshim.h: what the host needs to compile the real dcpx.c and dcpx_el2.c (test_dcpx_replug): the CPU instructions become nothing, MMIO goes to
 * the firmware model through struct dcpx_io, DRAM is host memory. Included before the source file, after its headers. */
#ifndef DCPX_HOSTSHIM_H
#define DCPX_HOSTSHIM_H

#include "adt.h"
#include "aic.h"
#include "dcp/parser.h"
#include "dcp_zc.h"
#include "dcp_zc_dart.h"
#include "dcp_zc_proto.h"
#include "el2_stage2.h"
#include "errno.h"
#include "exception.h"
#include "heap_holes.h"
#include "malloc.h"
#include "memory.h"
#include "string.h"
#include "types.h"
#include "utils.h"
#include "vsprintf.h"
#include "xnuboot.h"
#ifdef DCP_HOST_ZC /* dcp_zc.c has its own struct ring and struct dart */
#include "dcpx/dcpx_proto.h"
#else
#include "dcpx/dcpx_el2.h"
#include "dcpx/dcpx_sess.h"
#endif

extern u64 host_us; /* the fake clock, microseconds */

#undef mrs
#undef msr
#undef sysop
#define mrs(r)     0ull
#define msr(r, v)  ((void)(v))
#define sysop(s)   ((void)0)
u32 host_rd32(u64 a); /* the glue's own reads: the mailbox state of session 0, else 0 */
#define read32(a)  host_rd32((u64)(a))
#define read64(a)  ((void)(a), 0ull)
#define write32(a, v) ((void)(a), (void)(v))
#define write64(a, v) ((void)(a), (void)(v))
#define get_ticks() (host_us * 24)
#ifdef DCP_HOST_ZC
#define poll32(...) 0
#endif
/* `__asm__ volatile("at ...")` of the stage 1 check: nothing on the host */
#define __asm__
#define volatile(...)

#ifndef DCP_HOST_ZC
/* dcpx_host_sess.c: a session as run_attach leaves it, on the model's rings. dcpx_host_el2.c: that session taken over by the tick. */
struct host_ring {
    u8 hdr[0x180];
    u8 buf[0x1e80];
};
struct host_ep {
    struct host_ring tx, rx;
    u8 txb[0x4000], rxb[0x4000];
};
void dcpx_host_open(struct dcpx_sess *s, const struct dcpx_io *io, const struct dcpx_handler *h, struct host_ep *ib, struct host_ep *port, u8 *syslog, u32 sl_len);
/* session 0 as after the maps of the home buffer and of slots 0..2, its mailbox line known: the next visit opens the flip core */
void dcpx_host_flip_ready(u32 stride, u64 len);
void dcpx_host_adopt(const struct dcpx_io *io, struct host_ep *ib, struct host_ep *port, u8 *syslog, u32 sl_len);
#endif

#endif
