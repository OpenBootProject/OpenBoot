/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Firmware-side hang diagnostics (the hazard list item 13: collect the firmware side of a GPU hang BEFORE any reset or reboot).
 *
 * One read-only report of what the GPU firmware and the host's view of it look like right now, as text lines "GPUDIAG ...":
 *   - the RTKit crash log of each firmware (the buffer it offered on endpoint 1; core/agx_crash.c decodes it),
 *   - the last N entries of the firmware->host event ring of each role (the entries the drain already acked stay in the ring memory until they are overwritten),
 *   - the firmware's own recovery handshake words (e730 + 0x4ad0 .. 0x4b00), the ASC CPU registers and the GPU MMU fault status/address words (read only, NO select write),
 *   - the host's fault / chan-error / restart bookkeeping of the ring drain and the submit latch,
 *   - the per-queue state of the render instances (channel state P and header H of the TA and 3D channels, the stamp / threshold words, the PM indicator words S1+0x70 and S2+0x54).
 * Nothing is written to the hardware or to a firmware buffer: no ack, no select, no devctl. The only side effects are cache invalidates of the ring and queue memory and
 * a transient uncached mapping of the crash buffer.
 *
 * The text is built by a tiny bounded sink (no printf: the core builds into the kernel without a C library formatter); a full sink sets `trunc` and the report ends with a
 * marker line. agx_gpudiag_* are freestanding. */
#ifndef AGX_GPUDIAG_H
#define AGX_GPUDIAG_H

#include <stddef.h>
#include <stdint.h>
#include "agx_gpu.h"
#include "agx_diag_fmt.h"

#define AGX_DIAG_KEEP 4u               /* FWREC2.md Q3: hang reports the driver keeps: #1 (before the first reset) and the newest 3 */
#define AGX_DIAG_BYTES 0x6000u        /* the report buffer the driver keeps for the last hang, and the size agxlog -g asks for */
#define AGX_DIAG_SLOTS 4u             /* render instances in the report (the hung one first) */

/* the last n entries of `r` (ring slots written by the firmware, newest first): "GPUDIAG <who> ring: slots S read R write W (unconsumed U)" then one line per entry
 * "GPUDIAG <who>[idx]<mark> t=<type> <18 dwords>"; mark '*' = not yet consumed by the host. Entries that are all zero are printed as "(empty)". */
void agx_diag_ring_tail(struct agx_dsink *s, const char *who, const struct agx_fwring *r, unsigned n);
/* the counters of a ring set: faults, chan errors, the newest type-4 / type-7 entries, per-type counts, the restart latch */
void agx_diag_ring_stats(struct agx_dsink *s, const char *who, const struct agx_fwring_set *set);
/* one render instance's queue state; label names it ("g->rnd", "slot 2 ctx 3") */
void agx_diag_queue(struct agx_dsink *s, const char *label, const struct agx_rnd *r);

struct agx_diag_opts {
    const char *reason;   /* printed on the first line ("hang", "reset", "agxlog -g") */
    uint32_t fence;       /* the hung request's fence, 0 = unknown */
    int hung_slot;        /* pool slot of the hung job's instance, -1 = unknown */
    unsigned ring_n;      /* 0 = AGX_DIAG_RING_N */
};
/* The whole report into buf (NUL-terminated, at most cap - 1 characters); returns the length. g and pool may be NULL (then only what is left is printed). Safe at PASSIVE_LEVEL
 * with a core call in flight on another CPU as far as it only reads; the caller holds nothing. */
size_t agx_gpudiag_report(struct agx_gpu *g, const struct agx_gpu_rctx_pool *pool, const struct agx_diag_opts *o, char *buf, size_t cap);

#endif
