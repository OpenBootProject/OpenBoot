/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* dcp_flip_core.c: see dcp_flip.h. Pure. */
#include "dcp_flip.h"
#include <stdio.h>
#include "utils.h"

void dcpf_init(struct dcpf *f, u64 gop_iova, u32 w, u32 h, u32 stride)
{
    *f = (struct dcpf){0};
    f->scr_w = w;
    f->scr_h = h;
    f->gop = (struct dcpf_layer){gop_iova, w, h, stride, DCPF_FMT_BGRA, {0, 0, w, h}, {0, 0, w, h}};
    f->shown = DCPF_SLOT_GOP;
    f->want_slot = DCPF_SLOT_GOP;
}

u64 dcpf_slot_iova(u32 slot)
{
    return DCPF_IOVA_BASE + (u64)slot * DCPF_SLOT_SPAN;
}

int dcpf_map_check(const struct dcpf *f, u64 slot, u64 pa, u64 size, u64 *iova, u32 *pages)
{
    if (slot >= DCPF_SLOTS || !size || ((pa | size) & (DCPF_PAGE - 1)) || size > (u64)DCPF_MAX_PAGES * DCPF_PAGE || pa + size < pa)
        return DCPF_E_INVALID;
    if (f->slot[slot].mapped)
        return DCPF_E_BUSY;
    *iova = dcpf_slot_iova((u32)slot);
    *pages = (u32)(size / DCPF_PAGE);
    return DCPF_OK;
}

void dcpf_map_done(struct dcpf *f, u32 slot, u64 pa, u64 size)
{
    f->slot[slot] = (struct dcpf_slot){pa, size, true};
}

static bool in_flight(const struct dcpf *f, u32 slot)
{
    return f->st == DCPF_ST_BUSY && f->want_slot == slot;
}

int dcpf_unmap_check(const struct dcpf *f, u64 slot)
{
    if (slot >= DCPF_SLOTS || !f->slot[slot].mapped)
        return DCPF_E_INVALID;
    if (f->shown == slot || in_flight(f, (u32)slot) || (f->latching && f->prev_shown == slot))
        return DCPF_E_BUSY;
    return DCPF_OK;
}

void dcpf_unmap_done(struct dcpf *f, u32 slot)
{
    f->slot[slot] = (struct dcpf_slot){0};
}

static struct dcpf_rect unpack_rect(u64 v)
{
    return (struct dcpf_rect){(u32)(v & 0xffff), (u32)((v >> 16) & 0xffff), (u32)((v >> 32) & 0xffff), (u32)(v >> 48)};
}

static bool full(const struct dcpf *f, struct dcpf_rect r)
{
    return r.x == 0 && r.y == 0 && r.w == f->scr_w && r.h == f->scr_h;
}

int dcpf_swap_decode(const struct dcpf *f, u64 x2, u64 x3, u64 x4, u64 x5, u64 x6, struct dcpf_layer *l, u8 *slot)
{
    u32 w = (u32)(x3 & 0xffff), h = (u32)((x3 >> 16) & 0xffff), fmt = (u32)(x3 >> 32);
    struct dcpf_rect whole = {0, 0, f->scr_w, f->scr_h};
    struct dcpf_rect src = x5 ? unpack_rect(x5) : whole, dst = x6 ? unpack_rect(x6) : whole;

    if (x2 == DCPF_SLOT_GOP) {
        *l = f->gop;
        *slot = DCPF_SLOT_GOP;
        return DCPF_OK; /* the boot framebuffer's own layer; the other arguments are not read */
    }
    if (x2 >= DCPF_SLOTS || !f->slot[x2].mapped)
        return DCPF_E_INVALID;
    /* v1: BGRA, the whole panel, 1:1 */
    if (fmt != DCPF_FMT_BGRA || w != f->scr_w || h != f->scr_h || !full(f, src) || !full(f, dst))
        return DCPF_E_INVALID;
    if (x4 < (u64)w * 4 || (x4 & 63) || x4 > 0xffffffffull || x4 * h > f->slot[x2].size)
        return DCPF_E_INVALID;
    *l = (struct dcpf_layer){dcpf_slot_iova((u32)x2), w, h, (u32)x4, fmt, src, dst};
    *slot = (u8)x2;
    return DCPF_OK;
}

static void set_step(struct dcpf *f, enum dcpf_phase ph, enum dcpf_step st, u64 now_us)
{
    f->phase = ph;
    f->step = st;
    f->t_step = now_us;
}

/* us from the submit to a reply, at least 1 (0 in rep_us means no reply) */
static u32 rep_dt(const struct dcpf *f, u64 now_us)
{
    u64 d = now_us - f->t_sub;

    return d >= 0xffffffffull ? 0xffffffffu : d ? (u32)d : 1u;
}

int dcpf_submit(struct dcpf *f, const struct dcpf_layer *l, u8 slot, u64 now_us, u32 *seq, enum dcpf_act *act)
{
    *act = DCPF_ACT_NONE;
    if (f->st == DCPF_ST_DEAD)
        return DCPF_E_NO_SESSION;
    if (f->st == DCPF_ST_BUSY)
        return DCPF_E_BUSY;
    f->want = *l;
    f->want_slot = slot;
    f->st = DCPF_ST_BUSY;
    f->seq_submitted++;
    set_step(f, DCPF_PH_SWAP, DCPF_STEP_BEGIN, now_us);
    f->piped = f->fast;
    f->p_posted = 0;
    f->p_limit = f->fast ? DCPF_PIPE_N : 0;
    f->p_mask = 0;
    f->p_err = 0;
    f->t_sub = now_us;
    for (u32 i = 0; i < DCPF_PIPE_N; i++)
        f->rep_us[i] = 0;
    *seq = f->seq_submitted;
    *act = DCPF_ACT_BEGIN;
    return DCPF_OK;
}

const struct dcpf_layer *dcpf_act_layer(const struct dcpf *f)
{
    return f->phase == DCPF_PH_SWAP ? &f->want : &f->gop;
}

static void finish_now(struct dcpf *f, u32 ev, u64 now_us)
{
    f->latching = false;
    f->st = DCPF_ST_IDLE;
    f->step = DCPF_STEP_NONE;
    f->seq_done = f->seq_submitted;
    f->t_done = now_us;
    f->events |= ev;
    f->raise = true;
}

/* The DCP replied to the swap's last command (prev: the slot on screen before it). Without a gate the swap finishes now (073);
 * with one it stays busy until t_latch (dcpf_latch_poll), so the next swap cannot reach the DCP before the panel latched this one. */
static void finish(struct dcpf *f, u32 ev, u8 prev, u64 now_us)
{
    f->seq_commit = f->seq_submitted;
    f->t_commit = now_us;
    if (!f->gate_us) {
        finish_now(f, ev, now_us);
        return;
    }
    f->step = DCPF_STEP_NONE;
    f->latching = true;
    f->t_latch = (f->gate_sub ? f->t_sub : now_us) + f->gate_us; /* 079: submit-anchored when the guest paces on its grid */
    f->gone = false;
    f->t_wait_next = now_us;
    if (f->gone_gate)
        f->t_latch = now_us + DCPF_GONE_MAX_US; /* 079: the fallback; the DCP's "gone" ends it */
    f->l_ev = ev;
    f->prev_shown = prev;
    f->n_latch++;
}

int dcpf_set_gate(struct dcpf *f, u32 us)
{
    if (us > DCPF_GATE_MAX_US)
        return DCPF_E_INVALID;
    f->gate_us = us;
    return DCPF_OK;
}

void dcpf_set_gate_sub(struct dcpf *f, bool sub)
{
    f->gate_sub = sub;
}

void dcpf_set_wait(struct dcpf *f, bool wait, bool gone_gate)
{
    f->wait_on = wait || gone_gate;
    f->gone_gate = gone_gate;
}

bool dcpf_wait_due(const struct dcpf *f, u64 now_us)
{
    if (!f->wait_on || !f->latching || f->st != DCPF_ST_BUSY || f->gone || f->wait_posted || now_us < f->t_wait_next)
        return false;
    /* the timer gate: no poll that could still be at the DCP when the gate ends (the guest's next SWAP would find the service busy) */
    return f->gone_gate || now_us + DCPF_WAIT_EVERY_US + DCPF_WAIT_EVERY_US / 2 < f->t_latch;
}

void dcpf_wait_lost(struct dcpf *f)
{
    f->wait_posted = false;
    f->wait_on = f->gone_gate = false; /* the timer alone from here: a gone gate's swap finishes at its fallback */
    f->n_wait_err++;
    f->wait_err_rc = 0xffffu;
}

int dcpf_wait_fmt(char *buf, u32 cap, const struct dcpf *f)
{
    return snprintf(buf, cap,
                    "dcp_flip: dcp queue (079) %s, polls %u, gone %u mean %u max %u us, h <4ms %u <7.3 %u <8.0 %u <8.67 %u <9.33 %u <15.7 %u <17 %u more %u, "
                    "held at gate end %u, gone timeouts %u, errors %u (last 0x%x), swap id %u gaps %u",
                    f->gone_gate ? "gone gate" : f->wait_on ? "measure" : "off", f->n_wait, f->n_gone, f->n_gone ? (u32)(f->gone_sum / f->n_gone) : 0u,
                    f->gone_max, f->gone_hist[0], f->gone_hist[1], f->gone_hist[2], f->gone_hist[3], f->gone_hist[4], f->gone_hist[5], f->gone_hist[6],
                    f->gone_hist[7], f->n_held_end, f->n_gone_to, f->n_wait_err, f->wait_err_rc, f->last_id, f->id_gaps);
}

void dcpf_wait_posted(struct dcpf *f, u64 now_us)
{
    f->wait_posted = true;
    f->t_wait_next = now_us + DCPF_WAIT_EVERY_US;
    f->n_wait++;
}

/* 080: gone-to-gone (a peak near 8.3 ms = one swap per 120 Hz frame, 16.7 ms = 60 Hz frames) */
const u32 dcpf_gg_edges[DCPF_GG_BUCKETS - 1] = {4200, 7300, 9300, 12500, 15700, 17700, 34000};

static void gg_note(struct dcpf *f, u64 now_us)
{
    if (f->t_gone_prev && now_us >= f->t_gone_prev) {
        u64 d = now_us - f->t_gone_prev;

        if (d >= DCPF_GG_IDLE_US) {
            f->gg_idle++;
        } else {
            u32 dt = (u32)d, b = 0;

            while (b < DCPF_GG_BUCKETS - 1 && dt >= dcpf_gg_edges[b])
                b++;
            f->gg_hist[b]++;
            f->gg_sum += dt;
            if (!f->gg_n || dt < f->gg_min)
                f->gg_min = dt;
            if (dt > f->gg_max)
                f->gg_max = dt;
            f->gg_n++;
        }
    }
    f->t_gone_prev = now_us;
}

void dcpf_gg_reset(struct dcpf *f)
{
    for (u32 i = 0; i < DCPF_GG_BUCKETS; i++)
        f->gg_hist[i] = 0;
    f->gg_n = f->gg_min = f->gg_max = f->gg_idle = 0;
    f->gg_sum = 0;
}

void dcpf_ts_reply(struct dcpf *f, u32 rc)
{
    if (rc) {
        f->n_ts_err++;
        f->ts_err_rc = rc;
    } else {
        f->n_ts_ok++;
    }
}

int dcpf_ts_fmt(char *buf, u32 cap, const struct dcpf *f)
{
    return snprintf(buf, cap,
                    "dcp_flip: swap ts (080) %s ts1 %llu, sent %u ok %u refused %u (last 0x%x), untimed commits %u; gone-to-gone (1 s) n %u mean %u "
                    "min %u max %u us, h <4.2ms %u <7.3 %u <9.3 %u <12.5 %u <15.7 %u <17.7 %u <34 %u more %u, idle %u",
                    f->ts_on ? "on" : "off", (unsigned long long)(f->ts_on ? f->ts_val : 0), f->n_ts_sent, f->n_ts_ok, f->n_ts_err,
                    f->ts_err_rc, f->n_untimed, f->gg_n, f->gg_n ? (u32)(f->gg_sum / f->gg_n) : 0u, f->gg_min, f->gg_max, f->gg_hist[0],
                    f->gg_hist[1], f->gg_hist[2], f->gg_hist[3], f->gg_hist[4], f->gg_hist[5], f->gg_hist[6], f->gg_hist[7], f->gg_idle);
}

bool dcpf_wait_reply(struct dcpf *f, u32 rc, u64 now_us)
{
    u64 d;
    u32 dt, b = 0;

    if (!f->wait_posted)
        return false;
    f->wait_posted = false;
    if (rc == DCPF_WAIT_HELD || rc == 0xe00002bcu)
        return false;
    f->gone = true; /* gone, or an answer we do not know: no more polls for this swap */
    if (rc) {
        f->n_wait_err++;
        f->wait_err_rc = rc;
        if (f->gone_gate) /* the gone gate cannot tell: this swap goes back to the timer */
            f->t_latch = (f->gate_sub ? f->t_sub : f->t_commit) + f->gate_us;
        return false;
    }
    d = now_us - f->t_commit;
    dt = d > 0xffffffffull ? 0xffffffffu : (u32)d;
    while (b < DCPF_CLK_BUCKETS - 1 && dt >= dcpf_clk_edges[b])
        b++;
    f->gone_hist[b]++;
    f->gone_sum += dt;
    if (dt > f->gone_max)
        f->gone_max = dt;
    f->n_gone++;
    gg_note(f, now_us);
    if (f->gone_gate && f->latching) {
        finish_now(f, f->l_ev, now_us);
        return true;
    }
    return false;
}

void dcpf_note_id(struct dcpf *f, u32 id)
{
    if (f->last_id && id != f->last_id + 1)
        f->id_gaps++;
    f->last_id = id;
    f->swap_id = id;
}

u32 dcpf_period_us(u32 hz)
{
    u32 h = hz ? hz : 60u;

    return (1000000u + h / 2u) / h;
}

bool dcpf_latch_poll(struct dcpf *f, u64 now_us)
{
    u64 late;

    if (!f->latching || f->st != DCPF_ST_BUSY || now_us < f->t_latch || f->wait_posted) /* 079: never with an op 0x13 at the DCP */
        return false;
    if (f->wait_on && !f->gone)
        f->gone_gate ? f->n_gone_to++ : f->n_held_end++; /* 079: the DCP still held it when the timer ended */
    late = now_us - f->t_latch;
    f->late_sum += late;
    if (late > f->late_max)
        f->late_max = late > 0xffffffffull ? 0xffffffffu : (u32)late;
    finish_now(f, f->l_ev, now_us);
    return true;
}

static void die(struct dcpf *f, u32 err)
{
    f->piped = false;
    f->latching = false;
    f->p_limit = f->p_posted;
    f->st = DCPF_ST_DEAD;
    f->step = DCPF_STEP_NONE;
    f->last_err = err;
    f->events |= DCPF_EV_DEAD;
    f->raise = true;
}

/* A refusal: the swap's own steps go to R1 (re-point layer 0 at the boot framebuffer inside the open swap, then end it), R1's
 * go to R2 (a whole swap to the boot framebuffer), R2's end the service. */
static enum dcpf_act refused(struct dcpf *f, u32 rc, u64 now_us)
{
    f->last_err = DCPF_ERR(f->phase, f->step, rc);
    switch (f->phase) {
        case DCPF_PH_SWAP:
            f->n_fail++;
            set_step(f, DCPF_PH_R1, DCPF_STEP_LAYER, now_us);
            return DCPF_ACT_LAYER;
        case DCPF_PH_R1:
            set_step(f, DCPF_PH_R2, DCPF_STEP_BEGIN, now_us);
            return DCPF_ACT_BEGIN;
        case DCPF_PH_R2:
        default:
            die(f, f->last_err);
            return DCPF_ACT_NONE;
    }
}

enum dcpf_act dcpf_resync(struct dcpf *f, u32 code, u64 now_us)
{
    if (f->st != DCPF_ST_BUSY || f->latching)
        return DCPF_ACT_NONE; /* a latching swap has nothing at the DCP: the ring repair changes nothing for it */
    f->n_resync++;
    f->piped = false;
    f->fast = false;
    f->p_limit = f->p_posted;
    return refused(f, code, now_us);
}

enum dcpf_act dcpf_reply(struct dcpf *f, u32 rc, u32 swap_id, u64 now_us)
{
    if (f->st != DCPF_ST_BUSY || f->piped || f->latching)
        return DCPF_ACT_NONE; /* a reply with nothing posted (the caller matches seq), or one of a pipelined swap: ignored */
    if (f->phase == DCPF_PH_SWAP && f->step >= DCPF_STEP_BEGIN && f->step <= DCPF_STEP_END)
        f->rep_us[f->step - DCPF_STEP_BEGIN] = rep_dt(f, now_us);
    if (rc)
        return refused(f, rc, now_us);
    switch (f->step) {
        case DCPF_STEP_BEGIN:
            dcpf_note_id(f, swap_id);
            set_step(f, f->phase, DCPF_STEP_LAYER, now_us);
            return DCPF_ACT_LAYER;
        case DCPF_STEP_LAYER:
            set_step(f, f->phase, DCPF_STEP_END, now_us);
            return DCPF_ACT_END;
        case DCPF_STEP_END:
            {
                u8 prev = f->shown;

                if (f->phase == DCPF_PH_SWAP) {
                    f->shown = f->want_slot;
                    f->n_ok++;
                    finish(f, DCPF_EV_SWAP_DONE, prev, now_us);
                } else {
                    f->shown = DCPF_SLOT_GOP;
                    f->n_recovered++;
                    finish(f, DCPF_EV_SWAP_FAIL, prev, now_us);
                }
            }
            return DCPF_ACT_NONE;
        case DCPF_STEP_NONE:
        default:
            return DCPF_ACT_NONE;
    }
}

void dcpf_fault(struct dcpf *f, bool crash)
{
    if (f->st != DCPF_ST_DEAD)
        die(f, DCPF_ERR(f->phase, f->step, crash ? DCPF_CODE_CRASH : DCPF_CODE_TRANSPORT));
}

bool dcpf_timeout(struct dcpf *f, u64 now_us)
{
    if (f->st != DCPF_ST_BUSY || f->latching || now_us - f->t_step < DCPF_STEP_TIMEOUT_US)
        return false;
    die(f, DCPF_ERR(f->phase, f->step, DCPF_CODE_TIMEOUT));
    return true;
}

static u64 status_x3(const struct dcpf *f)
{
    return (u64)f->st | ((u64)f->last_err << 8) | ((u64)f->why << DCPF_ST_WHY_SHIFT) | (f->fast ? DCPF_ST_F_PIPE : 0) |
           (f->dcpirq ? DCPF_ST_F_DCPIRQ : 0) | (f->latching ? DCPF_ST_F_LATCH : 0) | (f->gate_sub ? DCPF_ST_F_GATE_SUB : 0) | (f->gone_gate ? DCPF_ST_F_GONE : 0);
}

void dcpf_status(struct dcpf *f, u64 clear, u64 out[6])
{
    out[0] = f->seq_submitted;
    out[1] = f->seq_done;
    out[2] = status_x3(f);
    out[3] = f->t_done;
    out[4] = f->shown | ((u64)f->seq_commit << 32);
    out[5] = f->events;
    f->events &= ~(u32)clear;
}

void dcpf_probe(const struct dcpf *f, bool live, u64 out[6])
{
    out[0] = live && f->st != DCPF_ST_DEAD
                 ? DCPF_CAP_SWAP | DCPF_CAP_IRQ | (f->fast ? DCPF_CAP_PIPE : 0) | (f->dcpirq ? DCPF_CAP_DCPIRQ : 0) |
                       (f->gate_us ? DCPF_CAP_LATCH : 0) | DCPF_CAP_GATE_SUB | DCPF_CAP_TIMES | DCPF_CAP_GONE |
                       (f->bl ? DCPF_CAP_BRIGHTNESS : 0)
                 : 0;
    out[1] = DCPF_SLOTS;
    out[2] = DCPF_INTID;
    out[3] = (u64)f->scr_w | ((u64)f->scr_h << 32);
    out[4] = f->gop.stride;
    out[5] = DCPF_VERSION | ((u64)(f->hz & 0xffffu) << 16);
}

bool dcpf_take_raise(struct dcpf *f)
{
    bool r = f->raise && f->irq_on;

    f->raise = false;
    return r;
}

/* ---- the internal panel's brightness (op 18) ---- */

static bool bl_in_bounds(u64 cnits)
{
    return cnits >= DCPF_BL_MIN_CNITS && cnits <= DCPF_BL_MAX_CNITS;
}

int dcpf_bl_call(struct dcpf_bl *b, u64 x2, u64 x3, u64 out[6])
{
    if (x3 || (x2 != DCPF_BL_QUERY && !bl_in_bounds(x2)))
        return DCPF_E_INVALID;
    if (!b->off) {
        if (x2 != DCPF_BL_QUERY) {
            /* the newest value wins; one the DCP already has, or is getting, needs no command */
            u32 has = b->out == DCPF_BL_SET ? b->sent : b->done;

            b->want = (u32)x2 == has ? 0 : (u32)x2;
        }
        if (!b->read_ok)
            b->read_due = true;
    }
    out[0] = b->done;
    out[1] = b->read;
    out[2] = b->want | ((u64)((b->want || b->out == DCPF_BL_SET ? DCPF_BL_F_PENDING : 0) | (b->read_ok ? DCPF_BL_F_READ : 0) |
                              (b->refused ? DCPF_BL_F_REFUSED : 0) | (b->off ? DCPF_BL_F_OFF : 0))
                        << 32);
    out[3] = b->rc | ((u64)b->n_sent << 32);
    out[4] = DCPF_BL_MIN_CNITS | ((u64)DCPF_BL_MAX_CNITS << 32);
    out[5] = b->n_refused | ((u64)b->n_lost << 32);
    return b->off ? DCPF_E_NO_SESSION : DCPF_OK;
}

enum dcpf_bl_act dcpf_bl_due(const struct dcpf_bl *b, const struct dcpf *f, u64 now_us)
{
    if (b->off || b->out != DCPF_BL_NONE || (!b->want && !b->read_due))
        return DCPF_BL_NONE;
    if (f->st != DCPF_ST_IDLE && !(f->st == DCPF_ST_BUSY && f->latching)) /* a swap is being handed over, or the service is dead */
        return DCPF_BL_NONE;
    if (b->any && now_us - b->t_post < (b->want ? DCPF_BL_GAP_US : DCPF_BL_SETTLE_US))
        return DCPF_BL_NONE;
    return b->want ? DCPF_BL_SET : DCPF_BL_GET;
}

int dcpf_bl_body(const struct dcpf_bl *b, u32 body[2])
{
    if (!bl_in_bounds(b->want))
        return -1;
    body[0] = 1;
    body[1] = (u32)(((u64)b->want * 65536u + 50u) / 100u);
    return 0;
}

void dcpf_bl_posted(struct dcpf_bl *b, enum dcpf_bl_act act, u64 now_us)
{
    b->out = act;
    b->t_post = now_us;
    b->any = true;
    b->n_sent++;
    if (act == DCPF_BL_SET) {
        b->sent = b->want;
        b->want = 0;
    } else {
        b->read_due = false;
    }
}

void dcpf_bl_reply(struct dcpf_bl *b, u32 rc, u32 val, bool have)
{
    enum dcpf_bl_act act = b->out;

    b->out = DCPF_BL_NONE;
    if (act == DCPF_BL_SET) {
        b->rc = rc;
        b->refused = rc != 0;
        if (rc) {
            b->n_refused++; /* not sent again by itself: the next call decides */
        } else {
            b->done = b->sent;
            if (b->want == b->done)
                b->want = 0;
        }
        b->read_due = true;
    } else if (act == DCPF_BL_GET && !rc && have) {
        b->read = (u32)(((u64)val * 100u + 32768u) >> 16);
        b->read_ok = true;
    }
}

void dcpf_bl_forget(struct dcpf_bl *b)
{
    if (b->out == DCPF_BL_SET && !b->want)
        b->want = b->sent;
    else if (b->out == DCPF_BL_GET)
        b->read_due = true;
    b->out = DCPF_BL_NONE;
}

bool dcpf_bl_timeout(struct dcpf_bl *b, u64 now_us)
{
    if (b->out == DCPF_BL_NONE || now_us - b->t_post < DCPF_BL_TIMEOUT_US)
        return false;
    b->out = DCPF_BL_NONE;
    b->want = 0;
    b->read_due = false;
    b->off = true;
    b->n_lost++;
    return true;
}

/* ---- the fast path (OB_DCP_FLIP_FAST) ---- */

void dcpf_set_fast(struct dcpf *f, bool on)
{
    f->fast = on;
}

bool dcpf_piped(const struct dcpf *f)
{
    return f->st == DCPF_ST_BUSY && f->piped && !f->latching;
}

enum dcpf_act dcpf_pipe_next(const struct dcpf *f)
{
    if (!dcpf_piped(f) || f->p_posted >= f->p_limit)
        return DCPF_ACT_NONE;
    return (enum dcpf_act)(DCPF_ACT_BEGIN + f->p_posted);
}

/* the step of the oldest command still without its reply: the one a timeout names */
static enum dcpf_step pipe_oldest(const struct dcpf *f)
{
    for (u32 i = 0; i < f->p_posted; i++)
        if (!(f->p_mask & BIT(i)))
            return (enum dcpf_step)(DCPF_STEP_BEGIN + i);
    return (enum dcpf_step)(DCPF_STEP_BEGIN + (f->p_posted < DCPF_PIPE_N ? f->p_posted : DCPF_PIPE_N - 1));
}

u32 dcpf_pipe_posted(struct dcpf *f)
{
    u32 idx = f->p_posted;

    if (!dcpf_piped(f) || f->p_posted >= f->p_limit)
        return idx;
    f->p_posted++;
    f->step = pipe_oldest(f);
    return idx;
}

enum dcpf_act dcpf_pipe_reply(struct dcpf *f, u32 idx, u32 rc, u64 now_us)
{
    if (!dcpf_piped(f) || idx >= f->p_posted || (f->p_mask & BIT(idx)))
        return DCPF_ACT_NONE;
    f->p_mask |= (u8)BIT(idx);
    f->t_step = now_us;
    f->rep_us[idx] = rep_dt(f, now_us);
    if (rc && !f->p_err) {
        f->p_err = DCPF_ERR(DCPF_PH_SWAP, DCPF_STEP_BEGIN + idx, rc);
        f->p_limit = f->p_posted; /* nothing more of this swap is posted */
    }
    if (f->p_mask != (u8)(BIT(f->p_posted) - 1)) {
        f->step = pipe_oldest(f);
        return DCPF_ACT_NONE; /* a posted command still owes its reply */
    }
    if (f->p_err) {
        /* every posted command answered and one was refused: the chained recovery of section 7.5, and no pipelining after it */
        f->piped = false;
        f->fast = false;
        f->last_err = f->p_err;
        f->n_fail++;
        set_step(f, DCPF_PH_R1, DCPF_STEP_LAYER, now_us);
        return DCPF_ACT_LAYER;
    }
    if (f->p_posted < DCPF_PIPE_N) {
        f->step = pipe_oldest(f);
        return DCPF_ACT_NONE; /* the rest is still to post (a full ring or mailbox) */
    }
    {
        u8 prev = f->shown;

        f->piped = false;
        f->shown = f->want_slot;
        f->n_ok++;
        f->n_piped++;
        finish(f, DCPF_EV_SWAP_DONE, prev, now_us);
    }
    return DCPF_ACT_NONE;
}

u32 dcpf_i2a_vector(const u32 *irqs, u32 n, u32 max_vector)
{
    if (!irqs || n <= DCPF_I2A_IRQ_INDEX || !irqs[DCPF_I2A_IRQ_INDEX] || irqs[DCPF_I2A_IRQ_INDEX] >= max_vector)
        return 0;
    return irqs[DCPF_I2A_IRQ_INDEX];
}

u32 dcpf_aic_event_vector(u32 event, u32 irqs_per_die)
{
    if (((event >> 16) & 0xff) != 1) /* AIC_EVENT_TYPE_HW */
        return ~0u;
    return (event >> 24) * irqs_per_die + (event & 0xffff);
}

bool dcpf_storm_take(struct dcpf_storm *s, u64 now_us)
{
    if (!s->n || now_us - s->t0 >= DCPF_IRQ_STORM_WINDOW_US) {
        s->t0 = now_us;
        s->n = 0;
    }
    return ++s->n > DCPF_IRQ_STORM_MAX;
}

/* ---- probe V1 (OB_DCP_VBLANK_PROBE) ---- */

const u32 dcpv1_vectors[DCPV1_NVEC] = {980, 981, 982, 983, 984, 985, 986, 987, 988, 989, 990, 1000,
                                       1043, 1044, 1045, 1046, 1047, 1048, 1049, 1050};

void dcpv1_init(struct dcpv1 *p)
{
    *p = (struct dcpv1){0};
    for (u32 i = 0; i < DCPV1_NVEC; i++) {
        p->v[i].vector = dcpv1_vectors[i];
        p->v[i].dt_min = ~0u;
    }
}

void dcpv1_feed(struct dcpv1 *p, const u32 w[DCPV1_WORDS], u64 now_us)
{
    if (!p->samples) {
        p->t_start = now_us;
        for (u32 k = 0; k < DCPV1_WORDS; k++)
            p->first[k] = w[k];
    }
    p->t_end = now_us;
    for (u32 i = 0; i < DCPV1_NVEC; i++) {
        struct dcpv1_vec *v = &p->v[i];
        u32 word = v->vector / 32 - DCPV1_FIRST_WORD;
        bool on = (w[word] >> (v->vector % 32)) & 1;

        if (on)
            v->high++;
        if (p->samples && on && !v->was) {
            if (v->rises) {
                u64 dt = now_us - v->t_last;
                u32 d = dt > 0xffffffffull ? 0xffffffffu : (u32)dt;

                if (d < v->dt_min)
                    v->dt_min = d;
                if (d > v->dt_max)
                    v->dt_max = d;
            } else {
                v->t_first = now_us;
            }
            v->rises++;
            v->t_last = now_us;
        } else if (p->samples && !on && v->was) {
            v->falls++;
        }
        v->was = on;
        v->seen = true;
    }
    p->samples++;
}

u32 dcpv1_period_us(const struct dcpv1_vec *v)
{
    if (v->rises < 2)
        return 0;
    return (u32)((v->t_last - v->t_first) / (v->rises - 1));
}

u32 dcpv1_match_hz(const struct dcpv1_vec *v)
{
    static const u32 hz[2] = {120, 60};
    u32 per = dcpv1_period_us(v);

    for (u32 i = 0; per && i < 2; i++) {
        u32 want = 1000000u / hz[i], tol = want / 50; /* 2 % */

        if (per + tol >= want && per <= want + tol)
            return hz[i];
    }
    return 0;
}

/* ---- the per-swap measure (DISPLAY.md 10.12) ---- */

static const char *const src_name[DCPF_SRC_N] = {"hvc", "tick", "irq"};

void dcpf_meas_submit(struct dcpf_meas *m, const struct dcpf *f)
{
    m->cur = (struct dcpf_swap_rec){0};
    m->cur.seq = f->seq_submitted;
    m->cur.piped = f->piped;
    m->ok0 = f->n_ok;
    m->open = true;
}

void dcpf_meas_poll(struct dcpf_meas *m, enum dcpf_src src)
{
    if (m->open && src < DCPF_SRC_N)
        m->cur.polls[src]++;
}

void dcpf_meas_take(struct dcpf_meas *m, u32 ran, u32 parked)
{
    m->takes += ran;
    m->parked += parked;
    if (m->open) {
        m->cur.takes += ran;
        m->cur.parked += parked;
    }
}

u32 dcpf_lat_bucket(u32 us)
{
    return us < 2000u ? 0 : us < 4000u ? 1 : us < 8333u ? 2 : us < 16667u ? 3 : 4;
}

bool dcpf_meas_after(struct dcpf_meas *m, const struct dcpf *f, enum dcpf_src src)
{
    struct dcpf_swap_rec *r = &m->cur;

    if (!m->open || (f->st != DCPF_ST_DEAD && f->seq_done < r->seq))
        return false;
    m->open = false;
    r->src = (u8)(src < DCPF_SRC_N ? src : DCPF_SRC_HVC);
    r->ok = f->st != DCPF_ST_DEAD && f->n_ok > m->ok0;
    r->lat_us = f->st == DCPF_ST_DEAD ? 0 : rep_dt(f, f->t_commit); /* to the DCP's reply, not to the gate's end */
    for (u32 i = 0; i < DCPF_PIPE_N; i++)
        r->rep_us[i] = f->rep_us[i];
    r->x3 = status_x3(f);
    m->n++;
    if (r->ok) {
        m->hist[dcpf_lat_bucket(r->lat_us)]++;
        m->by_src[r->src]++;
        m->lat_sum += r->lat_us;
        if (r->lat_us > m->lat_max)
            m->lat_max = r->lat_us;
    }
    if (m->n <= DCPF_MEAS_LINES) {
        if (m->head - m->tail >= DCPF_MEAS_RING) {
            m->tail++;
            m->dropped++;
        }
        m->ring[m->head++ % DCPF_MEAS_RING] = *r;
    }
    return true;
}

bool dcpf_meas_pop(struct dcpf_meas *m, struct dcpf_swap_rec *r)
{
    if (m->tail == m->head)
        return false;
    *r = m->ring[m->tail++ % DCPF_MEAS_RING];
    return true;
}

int dcpf_meas_fmt(char *buf, u32 cap, const struct dcpf_swap_rec *r)
{
    return snprintf(buf, cap,
                    "dcp_flip: swap %u %s lat %u us by %s, replies %u/%u/%u us, polls hvc %u tick %u irq %u, irq takes %u parked %u, "
                    "x3 0x%llx pipe %u dcpirq %u",
                    r->seq, r->ok ? "ok" : "FAIL", r->lat_us, src_name[r->src < DCPF_SRC_N ? r->src : 0], r->rep_us[0], r->rep_us[1],
                    r->rep_us[2], r->polls[DCPF_SRC_HVC], r->polls[DCPF_SRC_TICK], r->polls[DCPF_SRC_IRQ], r->takes, r->parked,
                    (unsigned long long)r->x3, (u32)!!(r->x3 & DCPF_ST_F_PIPE), (u32)!!(r->x3 & DCPF_ST_F_DCPIRQ));
}

int dcpf_meas_sum_fmt(char *buf, u32 cap, const struct dcpf_meas *m, const struct dcpf *f, bool armed)
{
    u32 ok = m->hist[0] + m->hist[1] + m->hist[2] + m->hist[3] + m->hist[4];

    return snprintf(buf, cap,
                    "dcp_flip: sum swaps %u ok %u mean %u us max %u us, <2ms %u <4ms %u <8.3ms %u <16.7ms %u more %u, by hvc %u tick %u irq %u, "
                    "irq takes %llu parked %llu armed %u pipe %u lines dropped %u, gate %u us latched %u late mean %u max %u us, "
                    "seq sub %u commit %u shown %u, unsolicited report %u reply %u other %u (last cls %u type 0x%x ch %u)",
                    m->n, ok, ok ? (u32)(m->lat_sum / ok) : 0u, m->lat_max, m->hist[0], m->hist[1], m->hist[2], m->hist[3], m->hist[4],
                    m->by_src[DCPF_SRC_HVC], m->by_src[DCPF_SRC_TICK], m->by_src[DCPF_SRC_IRQ], (unsigned long long)m->takes,
                    (unsigned long long)m->parked, (u32)armed, (u32)f->fast, m->dropped, f->gate_us, f->n_latch,
                    f->n_latch ? (u32)(f->late_sum / f->n_latch) : 0u, f->late_max, f->seq_submitted, f->seq_commit, f->seq_done,
                    m->uns_report, m->uns_reply, m->uns_other, (u32)m->uns_cls, (u32)m->uns_type, (u32)m->uns_ch);
}

/* ---- 079: the DCP's clock against ours ---- */
const u32 dcpf_clk_edges[DCPF_CLK_BUCKETS - 1] = {4000, 7333, 8000, 8667, 9333, 15667, 17000};

u64 dcpf_ticks_us(u64 ticks, u64 freq)
{
    if (!freq)
        return 0;
    return ticks / freq * 1000000ull + ticks % freq * 1000000ull / freq;
}

static s64 signed_us(u64 a, u64 b, u64 freq)
{
    return a >= b ? (s64)dcpf_ticks_us(a - b, freq) : -(s64)dcpf_ticks_us(b - a, freq);
}

void dcpf_clk_commit(struct dcpf_clk *c, u64 tag, u64 rx, u64 freq)
{
    s64 off;

    if (!tag || (c->last_tag && tag <= c->last_tag)) {
        c->bad++;
        c->last_tag = 0;
        return;
    }
    off = signed_us(rx, tag, freq);
    if (!c->n) {
        c->off_min = c->off_max = off;
        c->first_tag = tag;
        c->first_rx = rx;
    }
    if (off < c->off_min)
        c->off_min = off;
    if (off > c->off_max)
        c->off_max = off;
    c->off_sum += off;
    c->n++;
    c->last_rx = rx;
    if (c->last_tag) {
        u64 d = dcpf_ticks_us(tag - c->last_tag, freq);
        u32 dt = d > 0xffffffffull ? 0xffffffffu : (u32)d, b = 0;

        while (b < DCPF_CLK_BUCKETS - 1 && dt >= dcpf_clk_edges[b])
            b++;
        c->hist[b]++;
        if (!c->dt_n || dt < c->dt_min)
            c->dt_min = dt;
        if (dt > c->dt_max)
            c->dt_max = dt;
        c->dt_sum += dt;
        c->dt_n++;
    }
    c->last_tag = tag;
}

int dcpf_clk_fmt(char *buf, u32 cap, const struct dcpf_clk *c, u64 freq)
{
    s64 drift_ppb = 0;
    u64 span = c->n > 1 && c->last_rx > c->first_rx ? c->last_rx - c->first_rx : 0;

    if (span && c->n > 1) {
        /* (rx - tag) now minus at the first sample, in ticks, per tick of rx, in parts per billion; the poll's lateness is noise */
        s64 d0 = (s64)(c->first_rx - c->first_tag), d1 = (s64)(c->last_rx - (c->last_tag ? c->last_tag : c->first_tag));

        s64 d = d1 - d0;

        if (d > 9000000000ll || d < -9000000000ll)
            drift_ppb = d > 0 ? 999999999ll : -999999999ll; /* not one clock: saturated */
        else
            drift_ppb = d * 1000000000ll / (s64)span;
    }
    return snprintf(buf, cap,
                    "dcp_flip: clock (079) commits %u bad %u, dcp stamp dt n %u mean %u min %u max %u us, h <4ms %u <7.3 %u <8.0 %u <8.67 %u "
                    "<9.33 %u <15.7 %u <17 %u more %u, take-stamp off mean %lld min %lld max %lld us, drift %lld ppb over %llu ms",
                    c->n, c->bad, c->dt_n, c->dt_n ? (u32)(c->dt_sum / c->dt_n) : 0u, c->dt_min, c->dt_max, c->hist[0], c->hist[1],
                    c->hist[2], c->hist[3], c->hist[4], c->hist[5], c->hist[6], c->hist[7],
                    (long long)(c->n ? c->off_sum / (s64)c->n : 0), (long long)c->off_min, (long long)c->off_max, (long long)drift_ppb,
                    (unsigned long long)(dcpf_ticks_us(span, freq) / 1000u));
}
