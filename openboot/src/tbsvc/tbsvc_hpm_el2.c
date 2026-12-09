/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tbsvc_hpm_el2.c: EL2 glue of TB_HPM_GET / TB_HPM_ACK (TB_SVC_PWR=1 only). tbsvc_hpm_el2_init() runs pre-launch on the main core (prints allowed):
 * it reads register 0x5f (5 bytes) of the HPM of ports 2 and 3 over SPMI, once (the snapshot), finds each HPM's live-event path in the ADT (the
 * chip's event cell on its SPMI controller, the controller's reg[0] and its AIC line) and registers the handlers. Port 1 / hpm0 is never opened.
 *
 * Live events (EVENTS-PORTS plan A.4), all volatile:
 *   - IRQ path (tbsvc_hpm_irq_event, from el2_usbpt_irq_take, quiet): the controller's AIC line; one MMIO read of the controller's status word, the
 *     port's HPM INTID goes high; the AIC line stays masked (the event read masked it) until SERVICE. No SPMI transaction, no print.
 *   - TB_HPM_ACK ENABLE / DISABLE / SERVICE (the guest's worker, PASSIVE level): the SPMI transactions under the bus lock: the chip's interrupt
 *     mask 0x16 (hpm_med_enable, Apple's Type10 value; the found value is written back at DISABLE / park), the event read / clear 0x14 / 0x18 and
 *     the state reads 0x1a / 0x5f (hpm_med_irq, the macOS AP order), the controller's enable bit (set / clear, only after checking that no other
 *     slave's enable bit is set on that controller: the debug link's hpm0 shares nub-spmi-a0) and its status bit (write 1 to clear, INFERRED).
 * Writes of the chip: only registers 0x16 and 0x18 of hpm1 / hpm2 (chip_write refuses anything else). Writes of the controller: the enable and status
 * words of the port's own bit. Nothing persistent.
 * The bus lock (one per nub-spmi-a<n>) is a try-lock shared with the other post-launch SPMI user, the hpm0 watch of el2_con_relay.c; the guest's
 * ops wait for it up to LOCK_WAIT_US (CNTPCT), E_BUSY only past that bound.
 * Jobs (HP-polish item d, tbsvc_hpm_job.h): ENABLE / DISABLE / SERVICE are START ops. The hypercall does the checks and the MMIO-only parts (a few register
 * accesses), records the job and answers TBSVC_PENDING; no SPMI transfer runs inside it. tbsvc_hpm_el2_work (called from el2_work_tick, every vCPU's
 * tick) runs the job in visits of one or two non-blocking SPMI actions each, under the bus lock it takes at the first visit (a try-lock: the hpm0 watch
 * of el2_con_relay.c holds it for one read at a time, a visit that finds it taken tries again at the next tick). When the job is finished the tail of
 * its op runs (the controller's enable / status bits, the AIC line), the result is kept and the port's HPM INTID goes high; the guest's ISR LOWERs it
 * and COLLECTs the result. The ceiling of a job is JOB_US (failure bound). An image without the tick work runs the same job inside the call, to its end.
 * The calls of an op are measured twice: the hypercall itself (ns_max, STAT page 1: the START, no SPMI in it) and the job from START to done
 * (job_ns_max, page 3).
 * Spurious controller events (no status bit of ours) re-arm the line up to SPURIOUS_MAX per window; past that the line stays masked and the
 * port's HPM INTID is raised, so the guest's SERVICE re-arms it: a storm costs one SERVICE per SPURIOUS_MAX events, never a dead line. */
#include <string.h>
#include "tbsvc_hpm_el2.h"
#include "tbsvc_el2.h"
#include "tbsvc_irq.h"
#include "tbsvc_irq_el2.h"
#include "tbsvc_hpm_job.h"
#include "../el2_work.h"
#include "../spmi.h"
#include "../adt.h"
#include "../aic.h"
#include "../el2_vgic.h"
#include "../hpm_debug.h"
#include "../utils.h"

#if defined(CPUPERF_GUARD) || EL2_WORK_TICK_HOSTED
#define TBHPM_ASYNC 1 /* el2_work_tick runs (el2_work.c is not empty): tbsvc_hpm_el2_work drives the jobs; else a job runs inside the call */
#endif

#define SPMI_BUSES 4u
#define SEL_US 100000u    /* a busy select register (a chip that is working on something else) is polled this long: no vCPU time, the poll is the tick's */
#define CMD_US 10000u     /* one SPMI command's reply must be in within this (the old blocking bound: 1000 x 10 us) */
#define SEL_RESELECT 3u   /* an echo that names another register: select again this often */
#define JOB_US 500000u    /* the whole job: failure bound */
#define SYNC_US 600000u   /* the job run inside the call (an image without the tick work): the same failure bound plus the lock wait */
#define SPURIOUS_MAX 64u          /* controller events without our status bit per window that re-arm the line at once */
#define SPURIOUS_WIN_US 100000u   /* the window (100 ms, CNTPCT, tbirq_rate); past SPURIOUS_MAX the line stays masked and the guest is asked */
#define LOCK_WAIT_US 5000u        /* ceiling of the wait for the bus lock: the other holder (el2_con_relay.c's hpm0 watch, one hpm_reg_read every
                                   * 500 ms, its select polls bounded by SEL_POLLS x 10 us) runs on another core; E_BUSY only past this bound */

enum { JOB_IDLE = 0, JOB_STARTING, JOB_QUEUED, JOB_RUN, JOB_DONE };

struct hpm_job {
	uint32_t state; /* JOB_*; the owner of the fields below is the side that moved the state last (release / acquire) */
	unsigned op;
	int force;
	int first, woke; /* the next transfer is the job's first; the one SPMI wake-up of the job is used */
	int st;          /* the START op's answer when done */
	struct tbsvc_res res;
	uint32_t before; /* SERVICE: the controller status word at START */
	uint64_t t_start;
};

struct hpm_live {
	unsigned port, bus;
	struct hpm_job job;
	struct hpm_chip chip;
	int chip_ok, path_ok;
	uint64_t ctl;
	struct tbirq_spmi_bit bit;
	uint32_t cell, aic, intid;
	uint32_t enabled, pending;
	struct tbirq_rate sp_rate; /* spurious controller events per window (the IRQ path only; reset by SERVICE) */
	struct tbsvc_hpm_live_stats st;
};

static struct tbsvc_hpm g_hpm;
static struct hpm_live g_live[2];
static struct hpm_med g_med;
static uint32_t g_bus_lock[SPMI_BUSES];
static int g_ready;
static uint64_t g_tpus; /* CNTPCT ticks per microsecond */

int tbsvc_hpm_el2_bus_trylock(unsigned bus)
{
	uint32_t f = 0;

	return bus < SPMI_BUSES && __atomic_compare_exchange_n(&g_bus_lock[bus], &f, 1u, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

void tbsvc_hpm_el2_bus_unlock(unsigned bus)
{
	if (bus < SPMI_BUSES)
		__atomic_store_n(&g_bus_lock[bus], 0u, __ATOMIC_RELEASE);
}

#ifndef TBHPM_ASYNC
/* the job run inside the call (an image without the tick work): the bus lock, waited for on CNTPCT up to LOCK_WAIT_US (the holder is on another core and its
 * transaction is bounded); 0 = not taken (the ceiling passed) */
static int bus_lock_wait(unsigned bus)
{
	uint64_t t0 = mrs(CNTPCT_EL0);

	while (!tbsvc_hpm_el2_bus_trylock(bus))
		if (mrs(CNTPCT_EL0) - t0 > (uint64_t)LOCK_WAIT_US * g_tpus)
			return 0;
	return 1;
}
#endif

static struct hpm_live *live_of(unsigned port)
{
	return port >= 2 && port <= 3 ? &g_live[port - 2] : NULL;
}

/* ---- the register transfers: one transfer split into non-blocking actions (the hpmj_xfer of tbsvc_hpm_job.h) ----
 * Read: select the register (ZERO_WRITE reg to the select register, then read the select register until it echoes the register: the chip says busy with
 * bit 7 while it selects), read the 0x20 window. Write (AppleHPMARMSPMI::writeRegs order, hpm_debug.c hpm_reg_write): select, write the 0xa0 window,
 * select again to commit, read the select register until the busy bit is clear. Each action is ONE register access sequence of the SPMI controller (issue a
 * command, or look once at the reply FIFO); nothing waits and nothing prints. Two failures of the bus get their own recovery, both observed codes of
 * note_err: a command nobody acknowledges (the slave may be asleep) is answered by one SPMI WAKEUP per job and the select is asked again; an echo that
 * names another register (the chip disagrees) selects again, up to SEL_RESELECT times. A busy chip is polled up to a time bound that costs no vCPU time. */
enum {
	PH_SEL_ISSUE, PH_SEL_REPLY, PH_ECHO_ISSUE, PH_ECHO_REPLY, PH_RD_ISSUE, PH_RD_REPLY, PH_WR_ISSUE, PH_WR_REPLY, PH_DONE_ISSUE, PH_DONE_REPLY,
	PH_WAKE_ISSUE, PH_WAKE_REPLY
};
enum { K_SEL = 0, K_RD = 1, K_WR = 2, K_WAKE = 3 }; /* spmi_async_begin kinds */

struct xf {
	unsigned phase, sel_no, reselects;
	int write;
	uint8_t reg, len;
	uint8_t data[16];
	uint64_t t_cmd, t_sel, t_xfer; /* CNTPCT: the command in flight, the select in progress, the transfer begun */
	uint32_t polls;
	uint8_t last_v;
	int first, woke; /* the first transfer of the job; the job's one wake-up used */
};
static struct xf g_xf[2];

static void note_err(struct hpm_live *L, struct xf *x, int code)
{
	L->st.err = (uint32_t)x->reg | (uint32_t)x->phase << 8 | (uint32_t)(code < 0 ? -code : code) << 16 | (uint32_t)x->last_v << 24;
	L->st.err_polls = x->polls;
	L->st.err_us = g_tpus ? (uint32_t)((mrs(CNTPCT_EL0) - x->t_xfer) / g_tpus) : 0;
	L->st.err_n++;
}

static uint64_t us_ticks(uint32_t us)
{
	return (uint64_t)us * g_tpus;
}

static int x_begin(void *ctx, unsigned port, int write, uint8_t reg, const uint8_t *buf, unsigned len)
{
	struct hpm_live *L = live_of(port);
	struct xf *x;

	(void)ctx;
	if (!L || !L->chip_ok || !len || len > 16 || (write && reg != 0x16 && reg != 0x18))
		return TB_ERR_INVAL; /* writes: only the interrupt mask 0x16 and the interrupt clear 0x18 of hpm1 / hpm2 */
	x = &g_xf[port - 2];
	x->write = write;
	x->reg = reg;
	x->len = (uint8_t)len;
	if (write)
		memcpy(x->data, buf, len);
	x->phase = PH_SEL_ISSUE;
	x->sel_no = 1;
	x->reselects = 0;
	x->polls = 0;
	x->last_v = 0;
	x->t_xfer = x->t_sel = mrs(CNTPCT_EL0);
	x->first = L->job.first;
	L->job.first = 0;
	return TB_OK;
}

/* a command was not acknowledged or the reply was wrong: the first transfer of a job wakes the slave once and selects again, anything else fails */
static int x_nack(struct hpm_live *L, struct xf *x, int code)
{
	if (x->first && !L->job.woke && x->sel_no == 1 && x->phase <= PH_ECHO_REPLY) {
		L->job.woke = 1;
		L->st.wakes++;
		x->phase = PH_WAKE_ISSUE;
		return 1;
	}
	note_err(L, x, code);
	return -1;
}

static int x_step(void *ctx, unsigned port, uint8_t *rd)
{
	struct hpm_live *L = live_of(port);
	struct xf *x = &g_xf[port - 2];
	const struct hpm_chip *c = &L->chip;
	uint8_t v = 0;
	uint64_t now;
	int r;

	(void)ctx;
	switch (x->phase) {
	case PH_WAKE_ISSUE:
		r = spmi_async_begin(c->bus, c->addr, K_WAKE, 0, NULL, 0);
		if (r) {
			note_err(L, x, r);
			return -1;
		}
		x->t_cmd = mrs(CNTPCT_EL0);
		x->phase = PH_WAKE_REPLY;
		return 1;
	case PH_WAKE_REPLY:
		r = spmi_async_poll(c->bus, c->addr, K_WAKE, 0, NULL, 0);
		if (r > 0) {
			if (mrs(CNTPCT_EL0) - x->t_cmd > us_ticks(CMD_US)) {
				note_err(L, x, -SPMI_ERR_UNKNOWN);
				return -1;
			}
			return 1;
		}
		x->phase = PH_SEL_ISSUE; /* whatever the wake-up answered, the select is asked again (a failure there ends the transfer) */
		return 1;
	case PH_SEL_ISSUE:
	case PH_DONE_ISSUE:
	case PH_ECHO_ISSUE:
	case PH_RD_ISSUE:
	case PH_WR_ISSUE:
		if (x->phase == PH_SEL_ISSUE)
			r = spmi_async_begin(c->bus, c->addr, K_SEL, x->reg, NULL, 0);
		else if (x->phase == PH_RD_ISSUE)
			r = spmi_async_begin(c->bus, c->addr, K_RD, 0x20, NULL, x->len);
		else if (x->phase == PH_WR_ISSUE)
			r = spmi_async_begin(c->bus, c->addr, K_WR, 0xa0, x->data, x->len);
		else /* the select register: the echo of a select, the busy bit of the commit */
			r = spmi_async_begin(c->bus, c->addr, K_RD, 0x00, NULL, 1);
		if (r) {
			note_err(L, x, r);
			return -1;
		}
		x->t_cmd = mrs(CNTPCT_EL0);
		x->phase++; /* ISSUE -> REPLY of the same command */
		return 1;
	case PH_SEL_REPLY:
	case PH_ECHO_REPLY:
	case PH_RD_REPLY:
	case PH_WR_REPLY:
	case PH_DONE_REPLY: {
		unsigned kind = x->phase == PH_SEL_REPLY ? K_SEL : x->phase == PH_WR_REPLY ? K_WR : K_RD;
		uint8_t reg = x->phase == PH_SEL_REPLY ? x->reg : x->phase == PH_WR_REPLY ? 0xa0 : x->phase == PH_RD_REPLY ? 0x20 : 0x00;
		unsigned len = x->phase == PH_WR_REPLY ? x->len : x->phase == PH_RD_REPLY ? x->len : x->phase == PH_SEL_REPLY ? 0 : 1;

		r = spmi_async_poll(c->bus, c->addr, kind, reg, x->phase == PH_RD_REPLY ? rd : &v, len);
		now = mrs(CNTPCT_EL0);
		if (r > 0) { /* not in yet */
			if (now - x->t_cmd > us_ticks(CMD_US)) {
				note_err(L, x, -SPMI_ERR_UNKNOWN);
				return -1;
			}
			return 1;
		}
		if (r < 0) {
			if (x->phase == PH_SEL_REPLY || x->phase == PH_ECHO_REPLY)
				return x_nack(L, x, r);
			note_err(L, x, r);
			return -1;
		}
		break;
	}
	default:
		note_err(L, x, -SPMI_ERR_INVALID_PARAM);
		return -1;
	}
	/* a reply is in and good: the next action */
	switch (x->phase) {
	case PH_SEL_REPLY:
		x->phase = PH_ECHO_ISSUE;
		return 1;
	case PH_ECHO_REPLY:
		x->polls++;
		x->last_v = v;
		if (v == x->reg) {
			x->phase = x->sel_no == 2 ? PH_DONE_ISSUE : x->write ? PH_WR_ISSUE : PH_RD_ISSUE;
			return 1;
		}
		if (!(v & 0x80)) { /* not busy and not our register: the chip disagrees; select again, a few times */
			if (x->reselects++ < SEL_RESELECT) {
				L->st.reselects++;
				x->phase = PH_SEL_ISSUE;
				return 1;
			}
			note_err(L, x, -3);
			return -1;
		}
		if (now - x->t_sel > us_ticks(SEL_US)) { /* busy for the whole bound */
			note_err(L, x, -4);
			return -1;
		}
		x->phase = PH_ECHO_ISSUE;
		return 1;
	case PH_RD_REPLY:
		return 0;
	case PH_WR_REPLY:
		x->sel_no = 2;
		x->t_sel = mrs(CNTPCT_EL0);
		x->reselects = 0;
		x->phase = PH_SEL_ISSUE;
		return 1;
	case PH_DONE_REPLY:
		x->last_v = v;
		if (!(v & 0x80))
			return 0;
		if (now - x->t_xfer > us_ticks(SEL_US)) {
			note_err(L, x, -5);
			return -1;
		}
		x->phase = PH_DONE_ISSUE;
		return 1;
	}
	return -1;
}

static struct hpmj g_job;
static const struct hpmj_xfer g_xfer = {NULL, x_begin, x_step};

/* the mediator's transfers read through the same register protocol from the monitor's sync reader too (chip_read of hpm_debug.c is not used here) */

/* ---- ADT: the live path of one HPM ---- */
static uint32_t le32p(const u8 *p)
{
	return p[0] | (p[1] << 8) | (p[2] << 16) | ((u32)p[3] << 24);
}

static int find_path(struct hpm_live *L, const char *name)
{
	char path[48];
	int trace[8], node = -1, bus_node, aic_node;
	unsigned b;
	const u8 *irq, *par, *ph;
	u32 len = 0, plen = 0, alen = 0, aicph;
	u64 base = 0;

	for (b = 0; b < SPMI_BUSES && node < 0; b++) {
		snprintf(path, sizeof path, "/arm-io/nub-spmi-a%u/%s", b, name);
		node = adt_path_offset(adt, path);
		L->bus = b;
	}
	if (node < 0 || !(irq = adt_getprop(adt, node, "interrupts", &len)) || len < 4)
		return -1;
	L->cell = le32p(irq);
	if (tbirq_spmi_bit(L->cell, &L->bit))
		return -2;
	snprintf(path, sizeof path, "/arm-io/nub-spmi-a%u", L->bus);
	bus_node = adt_path_offset_trace(adt, path, trace);
	if (bus_node < 0 || adt_get_reg(adt, trace, "reg", 0, &base, NULL) < 0 || !base)
		return -3;
	L->ctl = base;
	aic_node = adt_path_offset(adt, "/arm-io/aic");
	ph = aic_node < 0 ? NULL : adt_getprop(adt, aic_node, "AAPL,phandle", &alen);
	irq = adt_getprop(adt, bus_node, "interrupts", &len);
	par = adt_getprop(adt, bus_node, "interrupt-parent", &plen);
	if (!ph || alen < 4 || !irq || !par || len < 4 || plen < 4)
		return -4;
	aicph = le32p(ph);
	for (b = 0; b < plen / 4 && b < len / 4; b++)
		if (le32p(par + 4 * b) == aicph) {
			L->aic = le32p(irq + 4 * b);
			return 0;
		}
	return -5;
}

/* ---- the live ops (the guest's HVC, PASSIVE level) ---- */
static void ctl_words(const struct hpm_live *L, uint32_t en[TBIRQ_SPMI_BANKS])
{
	for (unsigned b = 0; b < TBIRQ_SPMI_BANKS; b++)
		en[b] = read32(L->ctl + TBIRQ_SPMI_ENABLE + 4u * b);
}

/* ---- the ops: START (the hypercall), the job's visits, the tail of each op ---- */
static uint32_t g_work_busy; /* one vCPU's tick drives the jobs at a time (a try-lock: a visit never waits) */
static struct {
	uint32_t visits, ns_max;
} g_wk;

static int fn_run(struct hpm_live *L)
{
	return hpmj_visit(&g_job, &g_med, L->port, L->job.op == TBHPM_OP_ENABLE ? hpm_med_enable : L->job.op == TBHPM_OP_DISABLE ? hpm_med_disable : hpm_med_irq);
}

/* the tail of a finished job (bus lock still held by the caller): the controller side of ENABLE / SERVICE, the answer of the START op */
static void job_tail(struct hpm_live *L, int r)
{
	struct hpm_job *J = &L->job;
	uint32_t after;

	J->res.r[0] = J->res.r[1] = J->res.r[2] = 0;
	switch (J->op) {
	case TBHPM_OP_ENABLE:
		if (r != TB_OK) {
			L->st.bus_err++;
			J->st = TBSVC_E_HW;
			break;
		}
		write32(L->ctl + L->bit.status_off, L->bit.mask);                                     /* a stale latch from before (W1C, INFERRED) */
		write32(L->ctl + L->bit.enable_off, read32(L->ctl + L->bit.enable_off) | L->bit.mask); /* only our bit: the foreign check at START */
		__atomic_store_n(&L->enabled, 1u, __ATOMIC_RELEASE);
		aic_unmask_irq(L->aic);
		J->st = TBSVC_OK;
		break;
	case TBHPM_OP_DISABLE:
		if (r != TB_OK)
			L->st.bus_err++;
		J->st = r == TB_OK ? TBSVC_OK : TBSVC_E_HW;
		break;
	default: /* SERVICE */
		write32(L->ctl + L->bit.status_off, L->bit.mask);
		after = read32(L->ctl + L->bit.status_off);
		__atomic_store_n(&L->pending, 0u, __ATOMIC_RELEASE);
		tbirq_rate_reset(&L->sp_rate); /* the line is re-armed below: a new spurious window */
		if (r < 0)
			L->st.bus_err++;
		else
			L->st.queued += (uint32_t)r;
		L->st.st_before = J->before;
		L->st.st_after = after;
		aic_unmask_irq(L->aic); /* a chip event after the clear re-latches the status: the line fires again */
		J->res.r[0] = r < 0 ? 0 : (uint64_t)r;
		J->res.r[1] = J->before;
		J->res.r[2] = after;
		J->st = r < 0 ? TBSVC_E_HW : TBSVC_OK;
	}
}

/* one visit of the running job (state RUN, bus lock held); 1 = finished (state DONE, lock released, answer kept) */
static int job_step(struct hpm_live *L, int raise)
{
	struct hpm_job *J = &L->job;
	uint64_t now;
	uint32_t ns;
	int r = fn_run(L);

	if (r == HPM_MED_PENDING) {
		if (mrs(CNTPCT_EL0) - J->t_start <= us_ticks(JOB_US))
			return 0;
		hpmj_abort(&g_job, L->port); /* failure bound: the job is given up, the chip is left as it is */
		r = HPM_MED_ERR_BUS;
		L->st.err = 0xffu | (uint32_t)J->op << 8; /* reg 0xff = the job as a whole */
		L->st.err_n++;
	}
	job_tail(L, r);
	tbsvc_hpm_el2_bus_unlock(L->bus);
	now = mrs(CNTPCT_EL0);
	ns = g_tpus ? (uint32_t)(((now - J->t_start) * 1000u / g_tpus) > 0xffffffffull ? 0xffffffffu : ((now - J->t_start) * 1000u / g_tpus)) : 0;
	if (J->op >= TBHPM_OP_ENABLE && J->op <= TBHPM_OP_SERVICE && ns > L->st.job_ns_max[J->op - TBHPM_OP_ENABLE])
		L->st.job_ns_max[J->op - TBHPM_OP_ENABLE] = ns;
	__atomic_store_n(&J->state, JOB_DONE, __ATOMIC_RELEASE);
	if (raise)
		el2_vgic_spi_line_now(L->intid, true); /* the guest's ISR LOWERs it and COLLECTs */
	return 1;
}

/* START: the job is recorded (state STARTING held by the caller). Tick image: PENDING at once, the tick runs it. Otherwise it runs here, to its end. */
static int job_start(struct hpm_live *L, unsigned op, int force, uint32_t before, struct tbsvc_res *res)
{
	struct hpm_job *J = &L->job;
	uint32_t z = JOB_IDLE;

	if (!__atomic_compare_exchange_n(&J->state, &z, JOB_STARTING, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
		L->st.busy++;
		return TBSVC_E_BUSY; /* a job of this port is held (not collected yet): the guest serialises its ops, so this is a caller error */
	}
	J->op = op;
	J->force = force;
	J->first = 1;
	J->woke = 0;
	J->before = before;
	J->st = TBSVC_E_HW;
	J->t_start = mrs(CNTPCT_EL0);
#ifdef TBHPM_ASYNC
	(void)res;
	__atomic_store_n(&J->state, JOB_QUEUED, __ATOMIC_RELEASE);
	return TBSVC_PENDING;
#else
	if (!bus_lock_wait(L->bus)) {
		L->st.busy++;
		__atomic_store_n(&J->state, JOB_IDLE, __ATOMIC_RELEASE);
		return TBSVC_E_BUSY; /* SERVICE: pending stays set and the AIC line masked; the guest asks again */
	}
	__atomic_store_n(&J->state, JOB_RUN, __ATOMIC_RELEASE);
	while (!job_step(L, 0))
		;
	*res = J->res;
	__atomic_store_n(&J->state, JOB_IDLE, __ATOMIC_RELEASE);
	return J->st;
#endif
}

static int op_enable(struct hpm_live *L, struct tbsvc_res *res)
{
	uint32_t en[TBIRQ_SPMI_BANKS];
	int f;

	if (L->enabled)
		return TBSVC_OK;
	ctl_words(L, en);
	f = tbirq_spmi_foreign(en, &L->bit);
	if (f) { /* another slave's events would ride the same AIC line: never enabled by us (port 1's hpm0 is one of them on a0) */
		L->st.foreign_bank = (uint32_t)f;
		L->st.foreign_word = en[f - 1];
		L->st.refused++;
		return TBSVC_E_PRECOND;
	}
	return job_start(L, TBHPM_OP_ENABLE, 0, 0, res);
}

static int op_disable(struct hpm_live *L, struct tbsvc_res *res)
{
	if (!L->enabled)
		return TBSVC_OK;
	__atomic_store_n(&L->enabled, 0u, __ATOMIC_RELEASE);
	aic_mask_irq(L->aic);
	write32(L->ctl + L->bit.enable_off, read32(L->ctl + L->bit.enable_off) & ~L->bit.mask);
	write32(L->ctl + L->bit.status_off, L->bit.mask);
	__atomic_store_n(&L->pending, 0u, __ATOMIC_RELEASE);
	el2_vgic_spi_line_now(L->intid, false);
	return job_start(L, TBHPM_OP_DISABLE, 0, 0, res); /* the chip's mask goes back as a job */
}

static int op_service(struct hpm_live *L, uint64_t arg, struct tbsvc_res *res)
{
	uint32_t before;

	if (!L->enabled)
		return TBSVC_E_PRECOND;
	before = read32(L->ctl + L->bit.status_off);
	L->st.svc++;
	if (arg || (before & L->bit.mask) || __atomic_load_n(&L->pending, __ATOMIC_ACQUIRE))
		return job_start(L, TBHPM_OP_SERVICE, arg != 0, before, res); /* read 0x14, clear 0x18 with the same bytes, read 0x1a and 0x5f, queue */
	/* nothing at the chip: the tail alone, here (no bus) */
	L->job.before = before;
	L->job.op = TBHPM_OP_SERVICE;
	job_tail(L, 0);
	res->r[0] = L->job.res.r[0];
	res->r[1] = L->job.res.r[1];
	res->r[2] = L->job.res.r[2];
	return L->job.st;
}

static int live_op(void *ctx, unsigned port, unsigned op, uint64_t arg, struct tbsvc_res *res)
{
	struct hpm_live *L = live_of(port);
	uint64_t t0, dt;
	int st;

	(void)ctx;
	if (!L || !L->path_ok || !L->chip_ok || !L->intid)
		return TBSVC_E_PRECOND;
	if (op == TBHPM_OP_LOWER) { /* the guest ISR: the line only; no bus, no lock. x1 says what the line was */
		__atomic_fetch_add(&L->st.lower, 1, __ATOMIC_RELAXED);
		el2_vgic_spi_line_now(L->intid, false);
		res->r[0] = (__atomic_load_n(&L->job.state, __ATOMIC_ACQUIRE) == JOB_DONE ? 1u : 0u) | (__atomic_load_n(&L->pending, __ATOMIC_ACQUIRE) ? 2u : 0u);
		return TBSVC_OK;
	}
	if (op == TBHPM_OP_COLLECT) { /* the result of the job the last START began */
		uint32_t s = __atomic_load_n(&L->job.state, __ATOMIC_ACQUIRE);

		if (s == JOB_DONE) {
			*res = L->job.res;
			st = L->job.st;
			__atomic_store_n(&L->job.state, JOB_IDLE, __ATOMIC_RELEASE);
			return st;
		}
		return s == JOB_IDLE ? TBSVC_E_PRECOND : TBSVC_PENDING;
	}
	if (op == TBHPM_OP_STAT) {
		if (arg == 1) { /* page 1: the longest ENABLE / DISABLE / SERVICE hypercall so far, ns */
			for (unsigned k = 0; k < 3; k++)
				res->r[k] = L->st.ns_max[k];
			return TBSVC_OK;
		}
		if (arg == 2) { /* page 2: busy answers, spurious events, spurious trips */
			res->r[0] = L->st.busy;
			res->r[1] = L->st.spurious;
			res->r[2] = L->st.sp_trips;
			return TBSVC_OK;
		}
		if (arg == 3) { /* page 3: the longest job of each op, START to done, ns */
			for (unsigned k = 0; k < 3; k++)
				res->r[k] = L->st.job_ns_max[k];
			return TBSVC_OK;
		}
		if (arg == 4) { /* page 4: tick visits with SPMI work, the longest one (ns), SPMI wake-ups */
			res->r[0] = __atomic_load_n(&g_wk.visits, __ATOMIC_RELAXED);
			res->r[1] = __atomic_load_n(&g_wk.ns_max, __ATOMIC_RELAXED);
			res->r[2] = L->st.wakes;
			return TBSVC_OK;
		}
		if (arg == 5) { /* page 5: the last failing step, its polls / time, the failures */
			res->r[0] = L->st.err;
			res->r[1] = (uint64_t)L->st.err_polls << 32 | L->st.err_us;
			res->r[2] = L->st.err_n;
			return TBSVC_OK;
		}
		if (arg)
			return TBSVC_E_INVAL;
		res->r[0] = L->enabled | (L->pending << 1) | (1u << 2) | (__atomic_load_n(&L->job.state, __ATOMIC_RELAXED) << 8);
		res->r[1] = L->st.irq;
		res->r[2] = L->st.queued;
		return TBSVC_OK;
	}
	if (arg > 1 || (arg && op != TBHPM_OP_SERVICE))
		return TBSVC_E_INVAL;
	t0 = mrs(CNTPCT_EL0);
	switch (op) {
	case TBHPM_OP_ENABLE:
		st = op_enable(L, res);
		break;
	case TBHPM_OP_DISABLE:
		st = op_disable(L, res);
		break;
	case TBHPM_OP_SERVICE:
		st = op_service(L, arg, res);
		break;
	default:
		st = TBSVC_E_INVAL;
	}
	dt = g_tpus ? (mrs(CNTPCT_EL0) - t0) * 1000u / g_tpus : 0;
	if (op >= TBHPM_OP_ENABLE && op <= TBHPM_OP_SERVICE && dt > L->st.ns_max[op - TBHPM_OP_ENABLE])
		L->st.ns_max[op - TBHPM_OP_ENABLE] = (uint32_t)(dt > 0xffffffffull ? 0xffffffffull : dt);
	return st;
}

/* The tick's part (el2_work.c, every vCPU's tick): one visit per port with a job, a few register accesses, never a wait, never a print. One vCPU at a time. */
void tbsvc_hpm_el2_work(void)
{
#ifdef TBHPM_ASYNC
	uint64_t t0;
	int ran = 0;

	if (!__atomic_load_n(&g_ready, __ATOMIC_ACQUIRE))
		return;
	if (__atomic_load_n(&g_work_busy, __ATOMIC_RELAXED) || __atomic_exchange_n(&g_work_busy, 1u, __ATOMIC_ACQUIRE))
		return;
	t0 = mrs(CNTPCT_EL0);
	for (unsigned i = 0; i < 2; i++) {
		struct hpm_live *L = &g_live[i];
		uint32_t s = __atomic_load_n(&L->job.state, __ATOMIC_ACQUIRE);

		if (s == JOB_QUEUED) {
			if (!tbsvc_hpm_el2_bus_trylock(L->bus))
				continue; /* the hpm0 watch holds the bus for one read: the next tick */
			__atomic_store_n(&L->job.state, JOB_RUN, __ATOMIC_RELAXED);
			s = JOB_RUN;
		}
		if (s == JOB_RUN) {
			ran = 1;
			(void)job_step(L, 1);
		}
	}
	if (ran) {
		uint64_t dt = g_tpus ? (mrs(CNTPCT_EL0) - t0) * 1000u / g_tpus : 0;

		__atomic_fetch_add(&g_wk.visits, 1, __ATOMIC_RELAXED);
		if (dt > __atomic_load_n(&g_wk.ns_max, __ATOMIC_RELAXED))
			__atomic_store_n(&g_wk.ns_max, (uint32_t)(dt > 0xffffffffull ? 0xffffffffull : dt), __ATOMIC_RELAXED);
	}
	__atomic_store_n(&g_work_busy, 0u, __ATOMIC_RELEASE);
#endif
}

static const struct tbsvc_hpm_live g_live_ops = {NULL, &g_med, live_op};

/* ---- the IRQ path (guest vCPU, physical IRQ; quiet) ---- */
bool tbsvc_hpm_irq_event(uint32_t ev)
{
	uint32_t die = ev >> 24, type = (ev >> 16) & 0xffu, num = ev & 0xffffu, vec;

	if (!__atomic_load_n(&g_ready, __ATOMIC_ACQUIRE) || !aic || type != 1u || num >= aic->max_irq)
		return false;
	vec = die * aic->max_irq + num;
	for (unsigned i = 0; i < 2; i++) {
		struct hpm_live *L = &g_live[i];

		if (!L->path_ok || !L->intid || L->aic != vec)
			continue;
		if (!__atomic_load_n(&L->enabled, __ATOMIC_ACQUIRE)) {
			__atomic_fetch_add(&L->st.late, 1, __ATOMIC_RELAXED); /* stays masked */
			return true;
		}
		if (read32(L->ctl + L->bit.status_off) & L->bit.mask) {
			__atomic_fetch_add(&L->st.irq, 1, __ATOMIC_RELAXED);
			__atomic_store_n(&L->pending, 1u, __ATOMIC_RELEASE);
			el2_vgic_spi_line_now(L->intid, true); /* the AIC line stays masked until SERVICE */
			return true;
		}
		__atomic_fetch_add(&L->st.spurious, 1, __ATOMIC_RELAXED);
		if (!tbirq_rate_note(&L->sp_rate, mrs(CNTPCT_EL0), (uint64_t)SPURIOUS_WIN_US * g_tpus, SPURIOUS_MAX))
			aic_unmask_irq(L->aic);
		else { /* too many in this window: the line stays masked and the guest is asked; its SERVICE re-arms the line (and restarts the window) */
			__atomic_fetch_add(&L->st.sp_trips, 1, __ATOMIC_RELAXED);
			el2_vgic_spi_line_now(L->intid, true);
		}
		return true;
	}
	return false;
}

void tbsvc_hpm_el2_init(void)
{
	static const char *const name[2] = {"hpm1", "hpm2"};
	unsigned i;

	g_tpus = mrs(CNTFRQ_EL0) / 1000000u;
	hpmj_init(&g_job, &g_xfer);
	hpm_med_init(&g_med, hpmj_bus(&g_job));
	for (i = 0; i < 2; i++) {
		struct hpm_live *L = &g_live[i];
		uint8_t w[5];
		u64 t0 = mrs(CNTPCT_EL0), t1;
		int rc, ok = 0, pr;

		memset(L, 0, sizeof *L);
		L->port = 2 + i;
		rc = hpm_chip_open(name[i], &L->chip);
		L->chip_ok = !rc;
		if (!rc)
			ok = hpm_reg_read(&L->chip, 0x5f, w, 5) == 0;
		t1 = mrs(CNTPCT_EL0);
		tbsvc_hpm_set(&g_hpm, 2 + i, ok, w);
		if (ok)
			printf("tbsvc: hpm snap port%u=0x%02x%02x%02x%02x%02x ok ticks=%lu\n", 2 + i, w[4], w[3], w[2], w[1], w[0], (unsigned long)(t1 - t0));
		else
			printf("tbsvc: hpm snap port%u failed open=%d ticks=%lu\n", 2 + i, rc, (unsigned long)(t1 - t0));
		pr = find_path(L, name[i]);
		L->path_ok = !pr;
		L->intid = tbsvc_irq_el2_hpm_intid(2 + i);
		if (L->path_ok) {
			uint32_t en[TBIRQ_SPMI_BANKS];

			ctl_words(L, en);
			printf("tbsvc: hpm live port%u %s nub-spmi-a%u cell 0x%x bank %u mask 0x%x ctl 0x%lx aic %u intid %u status 0x%x foreign %d; enable words %x %x %x %x %x %x %x %x %x\n",
			       2 + i, name[i], L->bus, L->cell, L->bit.bank, L->bit.mask, (unsigned long)L->ctl, L->aic, L->intid, read32(L->ctl + L->bit.status_off),
			       tbirq_spmi_foreign(en, &L->bit), en[0], en[1], en[2], en[3], en[4], en[5], en[6], en[7], en[8]);
		} else
			printf("tbsvc: hpm live port%u: no path (%d): snapshot only\n", 2 + i, pr);
	}
	g_hpm.live = &g_live_ops;
	tbsvc_register(tbsvc_el2_instance(), TBSVC_CALL_HPM_GET, tbsvc_hpm_handler, &g_hpm);
	tbsvc_register(tbsvc_el2_instance(), TBSVC_CALL_HPM_ACK, tbsvc_hpm_ack_handler, &g_hpm);
	__atomic_store_n(&g_ready, 1, __ATOMIC_RELEASE);
}

void tbsvc_hpm_el2_park(void)
{
	for (unsigned i = 0; i < 2; i++) {
		struct hpm_live *L = &g_live[i];
		struct tbsvc_res res;
		uint32_t js = __atomic_load_n(&L->job.state, __ATOMIC_ACQUIRE);
		int st;

		if (js == JOB_RUN) { /* a job of the guest that is gone: given up, the bus lock it held is released */
			hpmj_abort(&g_job, L->port);
			tbsvc_hpm_el2_bus_unlock(L->bus);
		}
		__atomic_store_n(&L->job.state, JOB_IDLE, __ATOMIC_RELEASE);
		if (!L->enabled)
			continue;
#ifdef TBHPM_ASYNC
		if (!tbsvc_hpm_el2_bus_trylock(L->bus)) {
			printf("tbsvc: hpm park port%u: bus busy, the chip mask stays (volatile)\n", L->port);
			aic_mask_irq(L->aic);
			continue;
		}
		st = op_disable(L, &res);
		if (st == TBSVC_PENDING) { /* the park runs the job itself, to its end (the guest is gone: it may wait) */
			__atomic_store_n(&L->job.state, JOB_RUN, __ATOMIC_RELAXED);
			while (!job_step(L, 0))
				;
			st = L->job.st;
			__atomic_store_n(&L->job.state, JOB_IDLE, __ATOMIC_RELEASE);
		} else
			tbsvc_hpm_el2_bus_unlock(L->bus);
#else
		st = op_disable(L, &res);
#endif
		printf("tbsvc: hpm park port%u: disable %d irq=%u svc=%u queued=%u\n", L->port, st, L->st.irq, L->st.svc, L->st.queued);
	}
}

void tbsvc_hpm_el2_stats(unsigned port, struct tbsvc_hpm_live_stats *out, uint32_t *enabled, uint32_t *intid, uint32_t *aic_line)
{
	struct hpm_live *L = live_of(port);

	memset(out, 0, sizeof *out);
	*enabled = *intid = *aic_line = 0;
	if (!L)
		return;
	*out = L->st;
	out->visits = __atomic_load_n(&g_wk.visits, __ATOMIC_RELAXED);
	out->work_ns_max = __atomic_load_n(&g_wk.ns_max, __ATOMIC_RELAXED);
	*enabled = L->path_ok ? (L->enabled | (L->pending << 1) | (1u << 2)) : 0;
	*intid = L->intid;
	*aic_line = L->aic;
}
