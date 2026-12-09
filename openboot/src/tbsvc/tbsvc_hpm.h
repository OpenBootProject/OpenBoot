/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tbsvc_hpm.h: TB_HPM_GET (0xC6000101), the EL2 snapshot of the HPM data-status word (register 0x5f, 5 bytes) of ports 2 and 3.
 * P2c plan section 3. The word is read once, pre-launch, over SPMI (tbsvc_hpm_el2.c). The HVC handler only copies registers: no bus
 * access, no lock, no print. Port 1 never reaches it (the dispatcher refuses it first).
 *   x1 port. Return x0 = TBSVC_OK or TBSVC_E_NODATA (the read failed or never ran); x1 = flags; x2 = seq (0);
 *   x3 = bytes 0..3 little-endian; x4 is not returned by the dispatcher (3 result words), so byte 4 is in x1 bits 8..15.
 */
#ifndef TBSVC_HPM_H
#define TBSVC_HPM_H

#include <stdint.h>
#include "tbsvc.h"
#include "../tbcore/hpm_mediator.h"

#ifdef __cplusplus
extern "C" {
#endif

#define TBSVC_HPM_F_SNAPSHOT (1u << 0)       /* the word is a pre-launch snapshot */
#define TBSVC_HPM_F_STALE_POSSIBLE (1u << 1) /* a replug after the launch is not seen (P3: live events) */
#define TBSVC_HPM_BYTE4_SHIFT 8
#define TBSVC_HPM_F_LIVE (1u << 2)           /* a live event from the queue (EVENTS-PORTS A.4): x2 = its seq, x1 bits 16..39 = reg 0x14 bytes 0..2,
                                              * bits 48..63 = the plug count; the snapshot flags are clear */
#define TBSVC_HPM_INT_SHIFT 16
#define TBSVC_HPM_PLUG_SHIFT 48

/* TB_HPM_ACK (0xC6000102): x1 port, x2 op, x3 arg. Live HPM events (EVENTS-PORTS plan A.4): the SPMI controller line of the port's HPM is taken at
 * EL2 (MMIO only) and raises the port's HPM INTID (record HpmIntid); the guest's ISR lowers it (LOWER, no bus access, any IRQL), its worker runs
 * SERVICE at PASSIVE level (the SPMI transactions: hpm_med_irq, the controller ack, the AIC unmask) and then drains GET / ACK.
 *
 * ENABLE / DISABLE / SERVICE are START ops of a job (HP-polish item d): the SPMI transfers take about a hundred microseconds each and never run inside
 * the hypercall. The call checks, records the job and returns TBSVC_PENDING at once; the EL2 tick (tbsvc_hpm_el2_work, a few register accesses per
 * visit, see tbsvc_hpm_job.h) runs it, and when it is finished raises the port's HPM INTID. The guest's ISR LOWERs the line (its answer says whether
 * the line was a completion, bit 0, and/or a chip event, bit 1), the DPC wakes the waiter, which asks COLLECT for the result. An op that has
 * nothing to do on the bus (SERVICE without an event, ENABLE refused, DISABLE of a disabled port) answers its result directly, never PENDING. An image
 * without the tick work (no CPUPERF_GUARD, no tick-hosted input service) runs the job inside the call, to its end, and answers the result directly.
 *   ACK     x3 = seq: release every event up to seq (hpm_med_ack)
 *   ENABLE  x3 = 0: the chip's interrupt mask (hpm_med_enable), the controller enable bit, the AIC line; refused (PRECOND) when another slave's enable
 *           bit is set on the same controller (the line would carry its events: port 1's hpm0 shares nub-spmi-a0) or the port has no HPM path
 *   DISABLE x3 = 0: the reverse (mask written back, enable bit clear, AIC masked); the queue is kept
 *   SERVICE x3 = 0 (or 1 = a lab force: read the chip's event register even without a controller event; a bit it finds is cleared and queued as usual):
 *           x1 = events queued by this call (0 or 1), x2 = the controller status word before the ack, x3 = after it
 *   COLLECT x3 = 0: the result of the job the last START began: TBSVC_PENDING while it runs (nothing else is returned), else the START op's own answer
 *           (status and x1..x3) and the job slot is free again; TBSVC_E_PRECOND when no job is held
 *   LOWER   x3 = 0: the HPM INTID's line goes low (the ISR's ack; the AIC line stays masked until SERVICE); x1 = bit 0 a job is finished (COLLECT it),
 *           bit 1 a chip event is pending (SERVICE it)
 *   STAT    x3 = 0: x1 = enabled | pending << 1 | live << 2, x2 = controller events taken, x3 = queued events;
 *           x3 = 1: x1..x3 = the longest ENABLE / DISABLE / SERVICE call so far in ns; x3 = 2: x1 = busy answers, x2 = spurious controller events,
 *           x3 = spurious windows past the limit; x3 = 3: x1..x3 = the longest ENABLE / DISABLE / SERVICE job from START to done, ns (tick waits included);
 *           x3 = 4: x1 = tick visits that ran SPMI work, x2 = the longest visit in ns, x3 = SPMI wake-ups sent; x3 = 5: x1 = the last failing step (see
 *           tbsvc_hpm_el2.h), x2 = select polls / us it took, x3 = failures
 * ENABLE / DISABLE / SERVICE wait for the SPMI bus lock up to a bound and answer TBSVC_E_BUSY past it (nothing done; SERVICE keeps the event
 * pending and the line masked: the guest calls again). */
enum {
	TBHPM_OP_ACK = 0,
	TBHPM_OP_ENABLE = 1,
	TBHPM_OP_DISABLE = 2,
	TBHPM_OP_SERVICE = 3,
	TBHPM_OP_LOWER = 4,
	TBHPM_OP_STAT = 5,
	TBHPM_OP_COLLECT = 6,
	TBHPM_NOPS
};

/* the EL2 side of the live path (tbsvc_hpm_el2.c); NULL in a build or test without it: GET answers the snapshot, ACK answers NOSYS */
struct tbsvc_hpm_live {
	void *ctx;
	struct hpm_med *med;
	int (*op)(void *ctx, unsigned port, unsigned op, uint64_t arg, struct tbsvc_res *res); /* ENABLE .. STAT; ACK is done here */
};

struct tbsvc_hpm_snap {
	uint8_t valid;
	uint8_t w[5];
};

struct tbsvc_hpm {
	struct tbsvc_hpm_snap p[2]; /* port 2, port 3 */
	const struct tbsvc_hpm_live *live;
};

/* record the result of the pre-launch read of `port` (2..3); ok = 0 clears the entry */
void tbsvc_hpm_set(struct tbsvc_hpm *h, unsigned port, int ok, const uint8_t w[5]);
/* handler for TBSVC_CALL_HPM_GET; hctx = struct tbsvc_hpm: the oldest queued live event when there is one, else the snapshot */
int tbsvc_hpm_handler(struct tbsvc *s, void *hctx, const struct tbsvc_req *req, struct tbsvc_res *res);
/* handler for TBSVC_CALL_HPM_ACK; hctx = struct tbsvc_hpm */
int tbsvc_hpm_ack_handler(struct tbsvc *s, void *hctx, const struct tbsvc_req *req, struct tbsvc_res *res);
/* the GET answer of a live event */
void tbsvc_hpm_pack(const struct hpm_med_event *e, struct tbsvc_res *res);

#ifdef __cplusplus
}
#endif
#endif
