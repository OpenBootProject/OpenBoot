/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Interrupt bookkeeping of agxsys (task H, run B5 / sheet C1..C4): per-vector counters, the storm guard, and the lines for the P-LOG. Pure: no OS include, no register access, no allocation; the glue
 * (sys/agx_sys.c) owns the connection and calls these from its ISR, its DPC and its summary. Host-tested in tests/agxkmd_host (group irqg).
 *
 * What the vectors are (agx_irq.h:78-93, openboot/src/agx_irqfwd.h): the three translated _CRS interrupts of the GPU0 node, in _CRS order, are INTID 140 = gfx-asc mailbox outbox (AIC 2800, level),
 * 141 = sgx idx 6 MCW DS-ID (AIC 2463, level), 142 = sgx idx 7 SAPT (AIC 2465, latched in the EL2 forwarder: its EOI lowers the line and no device-side ack exists). The forwarder acks an event at the
 * AIC (the IACK read automasks the vector), raises the SPI, and on the guest's EOI lowers it and, for a LEVEL row, clears the AIC mask again: a level source the ISR did not lower fires again at once.
 * That is what the storm guard is for.
 *
 * Accounting per vector (all counts are of ISR calls, the ISR runs under the interrupt spin lock the connection shares, so ISRs of different vectors never overlap and the DPC side takes the same lock
 * through agx_os.sync_isr):
 *   intr       ISR calls that reached the guard
 *   work       calls in which the ISR found something to do (a mailbox word popped, a status bit acked)
 *   spurious   calls that found nothing (intr = work + spurious)
 *   dpc_runs   DPC runs that served a pending interrupt of this vector
 *   max_lat    the longest time from an ISR call to the DPC run that served it, in the glue's time unit (100 ns on Windows: KeQueryInterruptTime)
 * Storm guard: a window of `window` time units. Within one window more than `limit` interrupts with NO work found since the window began = a storm: the vector is marked disabled and
 * agx_irqg_isr says so (AGX_IRQG_STORM, once); the glue then disconnects that vector at PASSIVE_LEVEL (IoDisconnectInterruptEx needs it) and the poll path serves the device. Interrupts that
 * find work never count toward a storm: a busy firmware is not a stuck line. A disabled vector is never counted again. */
#ifndef AGX_IRQG_H
#define AGX_IRQG_H

#include <stddef.h>
#include <stdint.h>
#include "agx_os.h"

#define AGX_IRQG_MAXV 8u

enum agx_irqg_ret {
    AGX_IRQG_OK = 0,
    AGX_IRQG_STORM = 1,    /* THIS call tripped the guard: the vector is now disabled; the glue must stop it */
    AGX_IRQG_DISABLED = 2  /* the vector was disabled before: nothing counted */
};

struct agx_irqg_vec {
    uint32_t vector;       /* translated vector, for the log only */
    uint32_t raw;          /* raw (GSIV) vector, for the log only */
    uint8_t role;          /* enum agx_irq_line_role, for the log only */
    uint8_t connected;     /* the glue connected it */
    uint8_t disabled;      /* the storm guard stopped it */
    uint8_t pending;       /* an interrupt waits for a DPC */
    uint32_t intr, work, spurious, dpc_runs;
    uint64_t t_pending;    /* time of the oldest interrupt no DPC has served (valid when pending) */
    uint64_t max_lat;
    uint64_t win_start;
    uint32_t win_n, win_work;
    uint64_t storm_t;      /* time of the trip (valid when disabled by the guard) */
};

struct agx_irqg {
    struct agx_irqg_vec v[AGX_IRQG_MAXV];
    unsigned n;
    uint32_t limit;        /* interrupts without work per window that count as a storm */
    uint64_t window;       /* window length, time units */
    uint32_t storms;       /* vectors tripped */
    uint32_t dpc_total;    /* DPC runs of the interrupt path, served or not */
};

/* limit 0 or window 0 = the defaults (AGX_IRQG_DEF_LIMIT per AGX_IRQG_DEF_WINDOW time units; 100-ns units: 100 ms). n > AGX_IRQG_MAXV is clamped. */
#define AGX_IRQG_DEF_LIMIT 256u
#define AGX_IRQG_DEF_WINDOW 1000000ull
void agx_irqg_init(struct agx_irqg *g, unsigned n, uint32_t limit, uint64_t window);

/* One ISR call of vector i at time `now`; found_work = the ISR did something. Returns AGX_IRQG_*; i out of range = DISABLED. */
enum agx_irqg_ret agx_irqg_isr(struct agx_irqg *g, unsigned i, uint64_t now, int found_work);

/* One DPC run at time `now` (call it under the interrupt lock): every vector with a pending interrupt gets dpc_runs++ and the latency now - t_pending into max_lat; returns how many were served. */
unsigned agx_irqg_dpc(struct agx_irqg *g, uint64_t now);

/* Sums over the vectors */
uint32_t agx_irqg_total_intr(const struct agx_irqg *g);
uint32_t agx_irqg_total_work(const struct agx_irqg *g);

/* The P-LOG lines, written with agx_log (the core's one output, no libc formatter). Each fits one record (AGX_LOGBUF_TEXT - 1 = 183 characters) and starts with "agxsys:" so the log mirror keeps it in
 * its tail window. `unit_ns` = the nanoseconds of one time unit (100 for Windows interrupt time); latencies print in microseconds. */
void agx_irqg_log_vec(const struct agx_irqg *g, unsigned i, uint32_t unit_ns, agx_os *os);
void agx_irqg_log_total(const struct agx_irqg *g, uint32_t unit_ns, agx_os *os);

#endif
