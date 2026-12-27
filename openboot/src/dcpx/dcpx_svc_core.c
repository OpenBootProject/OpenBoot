// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* dcpx_svc_core.c: see dcpx_svc_core.h. Pure: the caller's callbacks do every read. */
#include <string.h>
#include "dcpx/dcpx_svc_core.h"
#include "dcpx/dcpx_leaf.h"
#include "tbcore/dp_seq.h"

#define PG        0x4000ull /* the DART page */
#define PG4K      0x1000ull
#define BLK       0x200000ull /* the stage 2 block of EL2 */
#define TBL_N     2048
#define PTE_VALID 1ull
#define PTE_OFF   (((1ull << 40) - 1) & ~((1ull << 10) - 1)) /* bits 39:10: table pointer (PA >> 14) and leaf (PA >> 4) */
#define PTE_SP    (0xffffffffffful << 40)                    /* sub-page bits: not iBoot's table-pointer form */
#define PA_LIM    (1ull << 44)

static u32 ld32(const u8 *p)
{
    return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24;
}

/* ---- 1. decode ---- */

enum dcpx_route dcpx_svc_decode(u64 x1, struct dcpx_req *r)
{
    r->op = (u32)(x1 & 0xffff);
    r->display = (u32)((x1 >> 16) & 0xff);
    r->sess = 0;
    r->route = DCPX_ROUTE_INVALID;
    if (x1 >> 24) /* reserved: a later version may give them a meaning */
        return r->route;
    if (r->display == 0)
        r->route = r->op == DCPX_OP_DPX_TUNNEL || r->op == DCPX_OP_DPX_EV_ACK || r->op == DCPX_OP_DISPLAY_EV ? DCPX_ROUTE_SVC : DCPX_ROUTE_FLIP;
    else if (r->display <= DCPX_NSESS) {
        r->sess = DCPX_SESS_OF_DISP(r->display);
        r->route = DCPX_ROUTE_EXT;
    }
    return r->route;
}

/* ---- 2. answers ---- */

u32 dcpx_svc_state(const struct dcpx_svc_view *v)
{
    if (!v->present)
        return DCPX_ST_ABSENT;
    if (v->dead || v->attach_rc < 0)
        return DCPX_ST_DEAD;
    if (v->attaching)
        return DCPX_ST_ATTACHING;
    if (v->attach_rc != 0) /* never run */
        return DCPX_ST_ABSENT;
    if (v->modeset)
        return DCPX_ST_MODESET;
    return v->linked ? DCPX_ST_LINKED : DCPX_ST_ATTACHED;
}

void dcpx_svc_probe0(const struct dcpf *f, bool live, u64 out[6])
{
    dcpf_probe(f, live, out);
    out[0] |= DCPF_CAP_DISPLAYS;
}

s32 dcpx_svc_status(const struct dcpx_svc_view *v, u64 clear, u64 out[6])
{
    memset(out, 0, 6 * sizeof out[0]);
    if (v->flip) {
        dcpf_status(v->flip, clear, out);
        return DCPF_OK;
    }
    /* no flip core yet: zeros, with the state in x3 as the display-0 layout has it (DCPF_ST_DEAD for a dead session, else idle) */
    out[2] = dcpx_svc_state(v) == DCPX_ST_DEAD ? (u64)DCPF_ST_DEAD : (u64)DCPF_ST_IDLE;
    return DCPF_OK;
}

s32 dcpx_svc_modes(const struct dcpx_svc_view *v, u64 idx, u64 out[6])
{
    const u8 *e;

    memset(out, 0, 6 * sizeof out[0]);
    if (!v->tm || dcpx_svc_state(v) == DCPX_ST_ABSENT)
        return DCPF_E_NO_PIPE;
    if (idx >= dcpx_mode_count(v->tm, v->tm_len))
        return DCPF_E_INVALID;
    e = dcpx_mode_entry(v->tm, v->tm_len, (u32)idx);
    out[0] = (u64)ld32(e + 4) | ((u64)ld32(e + 8) << 32);
    out[1] = (u64)ld32(e + 12) | ((u64)ld32(e) << 32);
    out[2] = (u64)ld32(e + 16) | ((u64)ld32(e + 20) << 32);
    out[3] = dcpx_mode_count(v->tm, v->tm_len);
    return DCPF_OK;
}

s32 dcpx_svc_edid_chunk(const struct dcpx_svc_view *v, u64 idx, u64 out[6])
{
    u32 i, n, off;

    memset(out, 0, 6 * sizeof out[0]);
    if (!v->edid || !v->edid_ok || !v->edid_len || v->edid_len % 128u || v->edid_len > 1024u)
        return DCPF_OK; /* none */
    if (idx >= (v->edid_len + DCPX_EDID_CHUNK_BYTES - 1) / DCPX_EDID_CHUNK_BYTES)
        return DCPF_E_INVALID;
    off = (u32)idx * DCPX_EDID_CHUNK_BYTES;
    n = v->edid_len - off < DCPX_EDID_CHUNK_BYTES ? v->edid_len - off : DCPX_EDID_CHUNK_BYTES;
    out[0] = 1ull | ((u64)v->edid_len << 16);
    for (i = 0; i < n; i++)
        out[1 + i / 8] |= (u64)v->edid[off + i] << (8 * (i % 8));
    return DCPF_OK;
}

s32 dcpx_svc_set_mode_decide(const struct dcpx_svc_view *v, u64 x2, u32 *act, u32 *w, u32 *h, u32 *hz)
{
    u32 st = dcpx_svc_state(v);

    *act = 0;
    *w = (u32)(x2 & 0xffff);
    *h = (u32)((x2 >> 16) & 0xffff);
    *hz = (u32)((x2 >> 32) & 0xffff);
    if (!*hz || (x2 >> 48) || (!*w != !*h)) /* w = h = 0 is the native request (hz is the refresh cap); one of them alone is not a request */
        return DCPF_E_INVALID;
    if (st != DCPX_ST_LINKED && st != DCPX_ST_MODESET)
        return DCPF_E_NO_PIPE;
    if (v->req_pending)
        return DCPF_E_BUSY;
    if (st == DCPX_ST_MODESET && v->mm_stage == DCPX_MM_SET && ((v->width == *w && v->height == *h && v->hz == *hz) || (!*w && v->hz <= *hz)))
        return DCPF_OK; /* already set (a native request: any set mode within the cap is the native one the machine picked) */
    if ((v->mm_stage >= DCPX_MM_HPD && v->mm_stage <= DCPX_MM_MODE) || v->swap_busy)
        return DCPF_E_BUSY;
    *act = 1;
    return DCPF_OK;
}

s32 dcpx_svc_ext(const struct dcpx_req *r, const struct dcpx_svc_view *v, u64 out[6])
{
    u32 st;
    u64 caps;

    memset(out, 0, 6 * sizeof out[0]);
    if (r->route != DCPX_ROUTE_EXT || r->sess >= DCPX_NSESS || r->op > DCPF_OP_TIMES)
        return DCPF_E_INVALID;
    if (r->op == DCPF_OP_PROBE) {
        st = dcpx_svc_state(v);
        caps = st == DCPX_ST_DEAD ? BIT(3)
               : st == DCPX_ST_MODESET ? BIT(0) | BIT(1) | BIT(2)
               : st == DCPX_ST_LINKED ? BIT(0) | BIT(1)
               : st == DCPX_ST_ATTACHED ? BIT(0)
                                        : 0;
        if (st == DCPX_ST_MODESET && v->flip_ok)
            caps |= DCPX_PROBE_FLIP;
        if (st == DCPX_ST_MODESET && v->home)
            caps |= DCPX_PROBE_HOME;
        out[0] = caps;
        out[1] = (u64)st | ((u64)v->step << 8) | ((u64)r->sess << 16) | ((u64)v->pipes << 24) | ((u64)v->hz << 32);
        out[2] = (u64)v->width | ((u64)v->height << 32);
        out[3] = (u64)(v->mm_stage & 0xff) | ((u64)(v->mm_why & 0xff) << 8) | ((u64)(u8)v->mm_rc << 16) | ((u64)(v->mm_picked & 0xff) << 24) |
                 ((u64)(v->n_timings & 0xffff) << 32) | ((u64)(v->n_colors & 0xffff) << 48);
        out[4] = (u64)DCPF_SLOTS | ((u64)DCPX_HOME_SLOT << 8) | ((u64)v->mode_gen << 32);
        return DCPF_OK;
    }
    if (r->op == DCPF_OP_STATUS)
        return dcpx_svc_status(v, 0, out);
    if (r->op == DCPF_OP_IRQ || r->op == DCPF_OP_TIMES)
        return DCPF_E_INVALID; /* events of d >= 1 come through DISPLAY_EV + STATUS; no TIMES on a dcpext */
    return DCPF_E_NO_SESSION; /* MAP / UNMAP / SHOW / GATE need the session's flip state: dcpx_svc_map / unmap / show / gate (the glue calls those) */
}

/* ---- 2d. W3: DISPLAY_EV ---- */

u32 dcpx_dev_note(u32 *mask, unsigned d)
{
    if (d >= 1 && d <= DCPX_NSESS)
        return __atomic_fetch_or(mask, 1u << d, __ATOMIC_ACQ_REL);
    return ~0u;
}

u32 dcpx_dev_take(u32 *mask)
{
    return __atomic_exchange_n(mask, 0, __ATOMIC_ACQ_REL);
}

s32 dcpx_svc_display_ev(u32 *mask, u32 *armed, u64 x2, u64 out[6])
{
    memset(out, 0, 6 * sizeof out[0]);
    if (x2 >> 1)
        return DCPF_E_INVALID;
    __atomic_store_n(armed, (u32)x2, __ATOMIC_RELEASE);
    out[0] = dcpx_dev_take(mask);
    out[1] = x2;
    return DCPF_OK;
}

/* ---- 3. tick scheduler ---- */

int dcpx_sched_pick(struct dcpx_sched *s, u32 usable_mask, u32 hot, bool (*trylock)(void *ctx, unsigned i), void *ctx)
{
    /* two passes round robin from `next`: the first covers the hot sessions, the second the others (a session of the first pass is not tried again).
     * After DCPX_HOT_RUN hot visits in a row the order is reversed once, so a display that swaps all the time cannot starve the others. */
    bool hot_first = s->hot_run < DCPX_HOT_RUN;

    s->visits++;
    hot &= usable_mask;
    for (u32 pass = 0; pass < 2; pass++) {
        bool want_hot = (pass == 0) == hot_first;

        for (u32 k = 0; k < DCPX_NSESS; k++) {
            u32 i = (s->next + k) % DCPX_NSESS;
            u32 b = 1u << i;

            if (!(usable_mask & b) || !!(hot & b) != want_hot)
                continue;
            if (trylock(ctx, i)) {
                s->next = (i + 1) % DCPX_NSESS;
                s->served[i]++;
                s->hot_run = (hot & b) ? s->hot_run + 1 : 0;
                return (int)i;
            }
            s->skipped_busy++;
        }
    }
    s->idle_visits++;
    s->next = (s->next + 1) % DCPX_NSESS; /* a rotation that found everybody busy does not pin its first session */
    return -1;
}

void dcpx_sched_done(struct dcpx_sched *s, u64 ns)
{
    if (ns > s->ns_max)
        s->ns_max = ns;
    s->ns_sum += ns;
    s->timed++;
}

u32 dcpx_sched_cap(u32 want)
{
    return want < DCPX_SVC_MSGS_PER_VISIT ? want : DCPX_SVC_MSGS_PER_VISIT;
}

/* ---- 4. port calls ---- */

int dcpx_svc_on_call(void *ctx, const struct dcpx_call *c, struct dcpx_answer *a)
{
    struct dcpx_svc_cnt *n = ctx;

    n->calls++;
    memset(a, 0, sizeof *a);
    switch (c->id) {
        /* queries: answers that need no state (the values the monitor answers with) */
        case DCPX_PC_GET_MAX_RATE:
            a->value = 0x1e;
            break;
        case DCPX_PC_GET_MAX_LANES:
            a->value = 4;
            break;
        case DCPX_PC_GET_SUPPORTS_HPD:
            a->value = 1;
            break;
        case DCPX_PC_GET_SUPPORTS_DS:
            a->value = 0;
            break;
        case DCPX_PC_GET_MAX_DRIVE:
            a->value = 3;
            break;
        case DCPX_PC_GET_RATE: /* no link exists in W1: rate, lanes, spread, drive, lane map, VDM are all 0 */
        case DCPX_PC_GET_LANES:
        case DCPX_PC_GET_DS:
        case DCPX_PC_GET_DRIVE:
        case DCPX_PC_GET_LANE_MAP:
        case DCPX_PC_GET_VDM:
            break;
        case DCPX_PC_SET_HINTS: /* echoed, with an all-zero allocation and status */
            break;
        /* notices: nothing to do, acknowledged */
        case DCPX_PC_INACTIVE_SINK:
        case DCPX_PC_NOT_RESPONDING:
        case DCPX_PC_BUSY_TIMEOUT:
        case DCPX_PC_NOT_STARTED:
            n->noted++;
            break;
        /* actions: no tunnel exists, none is expected: refused and counted. The session goes on. */
        case DCPX_PC_ACTIVATE:
        case DCPX_PC_DEACTIVATE:
        case DCPX_PC_WILL_CHANGE:
        case DCPX_PC_DID_CHANGE:
        case DCPX_PC_SET_RATE:
        case DCPX_PC_SET_LANES:
        case DCPX_PC_SET_DS:
        case DCPX_PC_SET_DRIVE:
        case DCPX_PC_SET_LANE_MAP:
        case DCPX_PC_FORCE_HPD:
        case DCPX_PC_SET_RESOURCE:
            n->refused++;
            a->retcode = 1;
            break;
        default:
            n->unknown++;
            n->refused++;
            a->retcode = 1;
            break;
    }
    return 0;
}

/* ---- 4b. W2: the DPX link ---- */

static const char *const stage_names[] = {"idle", "validate", "connect", "request", "linking", "linked", "releasing", "failed"};

const char *dcpx_link_stage_name(u32 stage)
{
    return stage < sizeof stage_names / sizeof stage_names[0] ? stage_names[stage] : "?";
}

const char *dcpx_link_fail_name(u32 fail)
{
    switch (fail) {
        case DCPX_LF_VALIDATE: return "validate";
        case DCPX_LF_CONNECT: return "connect";
        case DCPX_LF_REQUEST: return "request";
        case DCPX_LF_FIRST_CALL: return "first-call";
        case DCPX_LF_HPD: return "hpd";
        case DCPX_LF_TRAIN: return "training";
        default: return "none";
    }
}

/* a session a tunnel can be bound to: its attach finished and it runs */
static bool link_eligible(const struct dcpx_svc_view *v)
{
    return v->present && v->attach_rc == 0 && !v->attaching && !v->dead;
}

s32 dcpx_link_pick(const struct dcpx_svc_view v[DCPX_NSESS], const struct dcpx_link l[DCPX_NSESS])
{
    for (u32 i = 0; i < DCPX_NSESS; i++)
        if (link_eligible(&v[i]) && !l[i].bound)
            return (s32)i;
    return DCPF_E_NO_PIPE;
}

/* index of an AP -> DCP op in link.rc, -1 for another op */
static int rc_index(u32 op, bool release_hpd)
{
    switch (op) {
        case DCPX_AP_VALIDATE: return 0;
        case DCPX_AP_CONNECT_TO: return 1;
        case DCPX_AP_DISPLAY_REQUEST: return 2;
        case DCPX_AP_DISPLAY_RELEASE: return 3;
        case DCPX_AP_HPD: return release_hpd ? 3 : 4;
        default: return -1;
    }
}

s32 dcpx_link_bind(struct dcpx_link *l, u32 port, u32 k, u32 flags, u64 now_us)
{
    u64 word;

    (void)now_us;
    if ((port != 2 && port != 3) || k > 1 || (flags & ~DCPX_TUN_FLAG_FWD)) /* port 1 never; W5: DP-IN 0 and 1 (two XDRs) */
        return DCPF_E_INVALID;
    if (l->bound)
        return DCPF_E_BUSY;
    if (tb_dp_connect_to_word(port - 1, k, 0, &word))
        return DCPF_E_INVALID;
    memset(l, 0, sizeof *l);
    for (u32 i = 0; i < sizeof l->rc / sizeof l->rc[0]; i++)
        l->rc[i] = -1;
    l->bound = true;
    l->port = port;
    l->k = k;
    l->word = word;
    l->fwd = (flags & DCPX_TUN_FLAG_FWD) != 0;
    l->stage = DCPX_LK_VALIDATE;
    return DCPF_OK;
}

static void link_idle(struct dcpx_link *l)
{
    l->bound = false;
    l->stage = DCPX_LK_IDLE;
    l->posted_op = 0;
    l->hpd_pending = false;
}

static void link_fail(struct dcpx_link *l, u32 why)
{
    l->stage = DCPX_LK_FAILED;
    l->fail = why;
    l->posted_op = 0;
    l->hpd_pending = false;
}

static void release_advance(struct dcpx_link *l, u64 now_us)
{
    if (++l->release_step < 2)
        return;
    if (l->fwd && !l->deact_done) { /* the guest still runs the DCP's Deactivate: hold the link, with a ceiling */
        l->deact_deadline_us = now_us + DCPX_LINK_DEACT_US;
        return;
    }
    link_idle(l);
}

s32 dcpx_link_unbind(struct dcpx_link *l, u64 now_us)
{
    (void)now_us;
    if (!l->bound || l->stage == DCPX_LK_RELEASING)
        return DCPF_OK;
    l->hpd_pending = false;
    if (!l->posted_any && !l->posted_op) { /* nothing ever reached the DCP: nothing to release */
        link_idle(l);
        return DCPF_OK;
    }
    l->stage = DCPX_LK_RELEASING;
    l->release_step = 0;
    return DCPF_OK;
}

static u32 link_post(struct dcpx_link *l, u64 now_us, u32 op, int hpd, u32 *o, u64 *word, int *h)
{
    l->posted_op = op;
    l->posted_any = true;
    l->post_at_us = now_us;
    l->post_deadline_us = now_us + DCPX_LINK_POST_US;
    if (op == DCPX_AP_DISPLAY_REQUEST) {
        l->req_posted = true;
        l->t_request_us = now_us;
    }
    *o = op;
    *word = op == DCPX_AP_VALIDATE || op == DCPX_AP_CONNECT_TO ? l->word : 0;
    *h = hpd;
    return op;
}

static u32 fail_of_op(u32 op)
{
    return op == DCPX_AP_VALIDATE ? DCPX_LF_VALIDATE
           : op == DCPX_AP_CONNECT_TO ? DCPX_LF_CONNECT
           : op == DCPX_AP_DISPLAY_REQUEST ? DCPX_LF_REQUEST
           : DCPX_LF_HPD;
}

/* the op a release waits for at its current step */
static u32 release_op(const struct dcpx_link *l)
{
    return l->release_step == 0 ? DCPX_AP_DISPLAY_RELEASE : DCPX_AP_HPD;
}

u32 dcpx_link_next(struct dcpx_link *l, u64 now_us, u32 *op, u64 *word, int *hpd)
{
    if (!l->bound)
        return 0;
    if (l->posted_op) {
        u32 p = l->posted_op;

        if (now_us < l->post_deadline_us) /* one outstanding post at a time */
            return 0;
        /* no reply within the ceiling: a failure bound, not a wait. The port endpoint still holds the command: the caller abandons it. */
        l->abandon = true;
        if (l->stage == DCPX_LK_RELEASING) {
            l->posted_op = 0;
            if (p == release_op(l)) {
                l->rc[3] = -1;
                release_advance(l, now_us);
            }
        } else {
            int i = rc_index(p, false);

            if (i >= 0)
                l->rc[i] = -1;
            link_fail(l, fail_of_op(p));
        }
        return 0;
    }
    switch (l->stage) {
        case DCPX_LK_VALIDATE:
            return link_post(l, now_us, DCPX_AP_VALIDATE, 0, op, word, hpd);
        case DCPX_LK_CONNECT:
            return link_post(l, now_us, DCPX_AP_CONNECT_TO, 0, op, word, hpd);
        case DCPX_LK_REQUEST:
            if (!l->req_done)
                return link_post(l, now_us, DCPX_AP_DISPLAY_REQUEST, 0, op, word, hpd);
            if (now_us >= l->first_call_deadline_us)
                link_fail(l, DCPX_LF_FIRST_CALL);
            return 0;
        case DCPX_LK_LINKING:
            if (l->activated && now_us - l->t_act_us > DCPX_LINK_TRAIN_US) {
                link_fail(l, DCPX_LF_TRAIN); /* no verdict: tbmon T_TRAIN_US */
                return 0;
            }
            /* fall through */
        case DCPX_LK_LINKED:
            if (l->hpd_pending) {
                l->hpd_pending = false;
                return link_post(l, now_us, DCPX_AP_HPD, l->hpd_val, op, word, hpd);
            }
            return 0;
        case DCPX_LK_RELEASING:
            if (l->release_step >= 2) { /* fwd only: both posts are done, the Deactivate is awaited */
                if (l->deact_done || now_us >= l->deact_deadline_us)
                    link_idle(l);
                return 0;
            }
            return link_post(l, now_us, release_op(l), 0, op, word, hpd);
        default:
            return 0;
    }
}

bool dcpx_link_live(const struct dcpx_link *l, bool dead)
{
    return l->bound && l->stage != DCPX_LK_FAILED && !dead;
}

bool dcpx_link_take_abandon(struct dcpx_link *l)
{
    bool a = l->abandon;

    l->abandon = false;
    return a;
}

void dcpx_link_on_result(struct dcpx_link *l, u32 op, int reason, u64 now_us)
{
    int i;

    if (!l->bound || !l->posted_op || l->posted_op != op)
        return;
    l->posted_op = 0;
    if (l->stage == DCPX_LK_RELEASING) {
        if (op == release_op(l)) {
            l->rc[3] = reason;
            release_advance(l, now_us); /* a failed release step does not hold the unbind */
        }
        return;
    }
    i = rc_index(op, false);
    if (i >= 0)
        l->rc[i] = reason;
    if (reason != 0) {
        link_fail(l, fail_of_op(op));
        return;
    }
    switch (op) {
        case DCPX_AP_VALIDATE:
            if (l->stage == DCPX_LK_VALIDATE)
                l->stage = DCPX_LK_CONNECT;
            break;
        case DCPX_AP_CONNECT_TO:
            if (l->stage == DCPX_LK_CONNECT)
                l->stage = DCPX_LK_REQUEST;
            break;
        case DCPX_AP_DISPLAY_REQUEST:
            l->req_done = true;
            l->first_call_deadline_us = now_us + DCPX_LINK_FIRST_CALL_US;
            break;
        default:
            break;
    }
}

void dcpx_link_on_call(struct dcpx_link *l, u32 id, u64 now_us)
{
    if (!l->bound)
        return;
    l->calls_since_bind++;
    if (l->norder < DCPX_LINK_ORDER)
        l->order[l->norder++] = (u8)id;
    if (l->stage == DCPX_LK_REQUEST && l->req_posted) { /* any call shows that displayRequest reached the port */
        l->stage = DCPX_LK_LINKING;
        l->first_call_us = now_us - l->t_request_us;
    }
}

/* ---- 4c. W2: the forward queue ---- */

void dcpx_fwd_init(struct dcpx_fwd *f, dcpx_fwd_answer_fn answer, void *actx)
{
    memset(f, 0, sizeof *f);
    f->answer = answer;
    f->actx = actx;
}

int dcpx_fwd_push(struct dcpx_fwd *f, const struct dcpx_call *c, u64 now_us)
{
    struct dcpx_fwd_ent *e;

    if (f->n >= DCPX_FWD_DEPTH) {
        f->full++;
        return -1;
    }
    e = &f->q[(f->head + f->n) % DCPX_FWD_DEPTH];
    memset(e, 0, sizeof *e);
    e->tag = f->next_tag;
    f->next_tag = (f->next_tag + 1) % DCPX_FWD_TAGS;
    e->id = c->id;
    e->value = (u64)dcpx_call_u32(c, 0x10, 0) | ((u64)dcpx_call_u32(c, 0x14, 0) << 32);
    if (c->id == DCPX_PC_SET_DRIVE)
        e->drive = (u64)dcpx_call_u32(c, 0x20, 0) | ((u64)dcpx_call_u32(c, 0x24, 0) << 32);
    e->t_us = now_us;
    f->n++;
    f->pushed++;
    return (int)e->tag;
}

bool dcpx_fwd_get(const struct dcpx_fwd *f, struct dcpx_fwd_ent *out)
{
    if (!f->n)
        return false;
    *out = f->q[f->head];
    return true;
}

static void fwd_pop(struct dcpx_fwd *f, u32 retcode, u64 value, u32 *id)
{
    const struct dcpx_fwd_ent *e = &f->q[f->head];

    if (id)
        *id = e->id;
    if (f->answer)
        f->answer(f->actx, e->id, retcode, value);
    f->head = (f->head + 1) % DCPX_FWD_DEPTH;
    f->n--;
}

s32 dcpx_fwd_reply(struct dcpx_fwd *f, u32 tag, u32 rc, u64 value, u64 now_us, u32 *id)
{
    u64 rt;

    if (!f->n || f->q[f->head].tag != tag) {
        f->stale++;
        return DCPF_E_INVALID;
    }
    rt = now_us > f->q[f->head].t_us ? now_us - f->q[f->head].t_us : 0;
    f->rt_last_us = rt;
    if (rt > f->rt_max_us)
        f->rt_max_us = rt;
    fwd_pop(f, rc, value, id);
    f->replied++;
    return DCPF_OK;
}

bool dcpx_fwd_drop_tail(struct dcpx_fwd *f)
{
    if (!f->n)
        return false;
    f->n--;
    f->next_tag = (f->next_tag + DCPX_FWD_TAGS - 1) % DCPX_FWD_TAGS; /* the dropped tag is handed out again */
    f->dropped++;
    return true;
}

u32 dcpx_fwd_expire(struct dcpx_fwd *f, u64 now_us)
{
    u32 n = 0;

    while (f->n && now_us - f->q[f->head].t_us >= DCPX_FWD_EXPIRE_US) {
        fwd_pop(f, 1, 0, NULL);
        f->timeout++;
        n++;
    }
    return n;
}

u32 dcpx_fwd_flush(struct dcpx_fwd *f)
{
    u32 n = 0;

    while (f->n) {
        fwd_pop(f, 1, 0, NULL);
        f->flushed++;
        n++;
    }
    return n;
}

/* ---- 4d. W2: the session handler and the DPX ops ---- */

void dcpx_svc_sess_init(struct dcpx_svc_sess *s, dcpx_fwd_answer_fn answer, void *actx)
{
    memset(s, 0, sizeof *s);
    dcpx_fwd_init(&s->fwd, answer, actx);
}

static bool is_action(u32 id)
{
    switch (id) {
        case DCPX_PC_ACTIVATE:
        case DCPX_PC_DEACTIVATE:
        case DCPX_PC_WILL_CHANGE:
        case DCPX_PC_DID_CHANGE:
        case DCPX_PC_SET_RATE:
        case DCPX_PC_SET_LANES:
        case DCPX_PC_SET_DS:
        case DCPX_PC_SET_DRIVE:
        case DCPX_PC_SET_LANE_MAP:
        case DCPX_PC_FORCE_HPD:
        case DCPX_PC_SET_RESOURCE:
            return true;
        default:
            return false;
    }
}

/* the actions the guest runs on the hardware (W2b); every other call is answered here */
static bool is_forwarded(u32 id)
{
    switch (id) {
        case DCPX_PC_ACTIVATE:
        case DCPX_PC_DEACTIVATE:
        case DCPX_PC_WILL_CHANGE:
        case DCPX_PC_DID_CHANGE:
        case DCPX_PC_SET_RATE:
            return true;
        default:
            return false;
    }
}

/* fwd on: the monitor's answers (tbmon_dp.c on_call) from the session's state. false = not one of those: dcpx_svc_on_call decides. */
static bool answer_from_state(struct dcpx_svc_sess *s, const struct dcpx_call *c, struct dcpx_answer *a)
{
    struct dcpx_lstate *ls = &s->ls;

    switch (c->id) {
        case DCPX_PC_SET_DRIVE:
            for (u32 i = 0; i < 4; i++)
                ls->drive[i] = dcpx_call_u32(c, 0x20 + 4 * i, 0);
            break;
        case DCPX_PC_SET_LANES:
            ls->lanes = dcpx_call_u32(c, 0x10, 0);
            a->value = ls->lanes;
            break;
        case DCPX_PC_SET_DS:
            ls->ds = dcpx_call_u32(c, 0x10, 0);
            break;
        case DCPX_PC_GET_RATE:
            a->value = ls->rate;
            break;
        case DCPX_PC_GET_LANES:
            a->value = ls->lanes;
            break;
        case DCPX_PC_GET_DS:
            a->value = ls->ds;
            break;
        case DCPX_PC_GET_DRIVE:
            a->value = (u64)ls->drive[0] | ((u64)ls->drive[1] << 32);
            break;
        case DCPX_PC_FORCE_HPD:
            if (s->link.bound) {
                s->link.hpd_pending = true;
                s->link.hpd_val = 1;
            }
            break;
        case DCPX_PC_SET_LANE_MAP: /* GetLaneMap / GetVDM answer 0 in dcpx_svc_on_call */
        case DCPX_PC_SET_RESOURCE:
            break;
        default:
            return false;
    }
    return true;
}

int dcpx_svc_sess_on_call(void *ctx, const struct dcpx_call *c, struct dcpx_answer *a)
{
    struct dcpx_svc_sess *s = ctx;

    dcpx_link_on_call(&s->link, c->id, s->now_us);
    if (s->fwd.on) {
        if (is_forwarded(c->id)) {
            s->cnt.calls++;
            memset(a, 0, sizeof *a);
            if (dcpx_fwd_push(&s->fwd, c, s->now_us) < 0) { /* full: the DCP is told no, the session goes on */
                s->cnt.refused++;
                a->retcode = 1;
                return 0;
            }
            return DCPX_CALL_DEFER;
        }
        memset(a, 0, sizeof *a);
        if (answer_from_state(s, c, a)) {
            s->cnt.calls++;
            return 0;
        }
    }
    return dcpx_svc_on_call(&s->cnt, c, a);
}

/* first occurrence of needle in the NUL-terminated line, at most 256 bytes of it are looked at; NULL when absent */
#define SYSLOG_SCAN 256
static const char *sl_find(const char *line, const char *needle)
{
    for (u32 i = 0; i < SYSLOG_SCAN && line[i]; i++) {
        u32 j = 0;

        while (needle[j] && i + j < SYSLOG_SCAN && line[i + j] == needle[j])
            j++;
        if (!needle[j])
            return line + i;
    }
    return NULL;
}

void dcpx_svc_sess_on_syslog(void *ctx, const char *line)
{
    struct dcpx_svc_sess *s = ctx;
    struct dcpx_link *l;
    const char *p;

    if (!s || !line)
        return;
    l = &s->link;
    if (!l->bound)
        return;
    if (sl_find(line, "Invalid SDP base channel index")) {
        if (!s->ls.sdp_err++)
            s->ls.sdp_first_us = s->now_us ? s->now_us : 1;
        return;
    }
    if (l->stage != DCPX_LK_LINKING)
        return;
    p = sl_find(line, "Link training ret=0x");
    if (p) {
        u32 v = 0, n = 0;

        p += 20;
        for (; n < 8; n++, p++) {
            char ch = *p;
            u32 d;

            if (ch >= '0' && ch <= '9')
                d = (u32)(ch - '0');
            else if (ch >= 'a' && ch <= 'f')
                d = (u32)(ch - 'a') + 10;
            else if (ch >= 'A' && ch <= 'F')
                d = (u32)(ch - 'A') + 10;
            else
                break;
            v = (v << 4) | d;
        }
        if (!n) /* no digits: not a verdict */
            return;
        s->ls.train_ret = v;
        s->ls.train_seen = true;
        s->ls.t_linked_us = s->now_us;
        if (v == 0) {
            l->stage = DCPX_LK_LINKED;
        } else {
            if (l->posted_op) /* its reply is no longer awaited: the glue drops the port's pending command */
                l->abandon = true;
            link_fail(l, DCPX_LF_TRAIN);
        }
        return;
    }
    if (s->ls.up && s->ls.rate && sl_find(line, "display HPD asserted")) {
        s->ls.train_by_hpd = true;
        s->ls.t_linked_us = s->now_us;
        l->stage = DCPX_LK_LINKED;
    }
}

u32 dcpx_svc_sess_take_events(struct dcpx_svc_sess *s)
{
    u32 ev = 0;

    if (s->fwd.pushed != s->ev_pushed_seen) {
        ev |= DCPX_EV_PUSHED;
        s->ev_pushed_seen = s->fwd.pushed;
    }
    if (s->link.stage != s->ev_stage_seen) {
        ev |= DCPX_EV_STAGE;
        s->ev_stage_seen = s->link.stage;
    }
    return ev;
}

bool dcpx_svc_sess_settle(struct dcpx_svc_sess *s)
{
    if (s->link.bound || !s->fwd.on)
        return false;
    dcpx_fwd_flush(&s->fwd);
    s->fwd.on = false;
    return true;
}

/* a successful bind: the state of the link starts empty, the queue follows the FWD flag */
static void sess_bound(struct dcpx_svc_sess *s)
{
    dcpx_fwd_flush(&s->fwd); /* nothing of an earlier link is left to answer later */
    memset(&s->ls, 0, sizeof s->ls);
    s->fwd.on = s->link.fwd;
    s->ev_pushed_seen = s->fwd.pushed;
    s->ev_stage_seen = s->link.stage;
}

struct tun_args {
    u32 port, k, dir, flags;
};

static s32 tun_decode(u64 x2, struct tun_args *t)
{
    t->port = (u32)(x2 >> DCPX_TUN_PORT_SHIFT) & 0xff;
    t->k = (u32)(x2 >> DCPX_TUN_K_SHIFT) & 0xff;
    t->dir = (u32)(x2 >> DCPX_TUN_DIR_SHIFT) & 0xff;
    t->flags = (u32)(x2 >> DCPX_TUN_FLAGS_SHIFT) & 0xff;
    if ((x2 >> 32) || t->dir > 1)
        return DCPF_E_INVALID;
    return DCPF_OK;
}

static void tun_answer(const struct dcpx_svc_sess *s, unsigned display, u64 out[6])
{
    out[0] = display;
    out[1] = s->link.stage;
    out[2] = s->link.word;
}

s32 dcpx_svc_svc(const struct dcpx_req *r, const struct dcpx_svc_view v[DCPX_NSESS], struct dcpx_svc_sess *const s[DCPX_NSESS], u64 x2, u64 x3,
                 u64 now_us, u64 out[6])
{
    struct tun_args t;
    s32 rc, pick;

    (void)x3; /* the cookie is the caller's to log */
    memset(out, 0, 6 * sizeof out[0]);
    if (r->route != DCPX_ROUTE_SVC || r->op != DCPX_OP_DPX_TUNNEL || tun_decode(x2, &t) || t.dir != 1) /* display 0: up only */
        return DCPF_E_INVALID;
    /* the arguments are judged before a session is picked: a bad port is DCPF_E_INVALID whatever the pipes are */
    if ((t.port != 2 && t.port != 3) || t.k > 1 || (t.flags & ~DCPX_TUN_FLAG_FWD))
        return DCPF_E_INVALID;
    pick = -1;
    if (t.k == 1) {
        /* W5: XDR B is the main pipe dcpext2 (mux_select 4, ufp 2; dcpext3 is its peer), as macOS binds atc1-dpin1 (H0 capture); no other pipe */
        if (link_eligible(&v[2]) && !s[2]->link.bound)
            pick = 2;
    } else {
        for (rc = 0; rc < DCPX_NSESS; rc++)
            if (link_eligible(&v[rc]) && !s[rc]->link.bound) {
                pick = rc;
                break;
            }
    }
    if (pick < 0)
        return DCPF_E_NO_PIPE;
    rc = dcpx_link_bind(&s[pick]->link, t.port, t.k, t.flags, now_us);
    if (rc)
        return rc;
    sess_bound(s[pick]);
    tun_answer(s[pick], DCPX_DISP_OF_SESS(pick), out);
    return DCPF_OK;
}

/* what a replied forwarded call changes in EL2's picture of the link (the monitor's order and state) */
static void sess_replied(struct dcpx_svc_sess *s, u32 id, bool ok, u64 value, u64 now_us)
{
    struct dcpx_link *l = &s->link;

    if (id == DCPX_PC_DEACTIVATE && l->bound && l->fwd && l->stage == DCPX_LK_RELEASING)
        l->deact_done = true;
    if (!ok)
        return;
    switch (id) {
        case DCPX_PC_ACTIVATE:
            if (l->bound) { /* the monitor's order: Activate done, hpd(1) next */
                l->hpd_pending = true;
                l->hpd_val = 1;
                l->activated = true;
                l->t_act_us = now_us;
            }
            break;
        case DCPX_PC_SET_RATE:
            s->ls.rate = (u32)value & 0xff;
            break;
        case DCPX_PC_DID_CHANGE:
            if (s->ls.rate)
                s->ls.up = true;
            break;
        case DCPX_PC_WILL_CHANGE:
        case DCPX_PC_DEACTIVATE:
            s->ls.up = false;
            break;
        default:
            break;
    }
}

s32 dcpx_svc_ext2(const struct dcpx_req *r, const struct dcpx_svc_view *v, struct dcpx_svc_sess *s, u64 x2, u64 x3, u64 now_us, u64 out[6])
{
    struct tun_args t;
    struct dcpx_fwd_ent e;
    s32 rc;
    u32 id, tag;

    if (r->route != DCPX_ROUTE_EXT || r->sess >= DCPX_NSESS) {
        memset(out, 0, 6 * sizeof out[0]);
        return DCPF_E_INVALID;
    }
    if (r->op <= DCPF_OP_TIMES) {
        rc = r->op == DCPF_OP_STATUS ? dcpx_svc_status(v, x2, out) : dcpx_svc_ext(r, v, out);
        if (rc == DCPF_OK && r->op == DCPF_OP_PROBE) {
            if (s->link.bound)
                out[0] |= DCPX_PROBE_BOUND;
            out[0] |= (u64)s->link.stage << DCPX_PROBE_STAGE_SHIFT;
        }
        return rc;
    }
    memset(out, 0, 6 * sizeof out[0]);
    switch (r->op) {
        case DCPX_OP_DPX_TUNNEL:
            if (tun_decode(x2, &t))
                return DCPF_E_INVALID;
            if (t.dir == 0) { /* down: the session need not be alive, the port is not looked at */
                if (t.flags != 0)
                    return DCPF_E_INVALID;
                rc = dcpx_link_unbind(&s->link, now_us);
                /* a FWD link keeps its queue and fwd.on while it releases: the guest runs the DCP's Deactivate (settle ends it) */
                if (rc == DCPF_OK && !(s->link.fwd && s->link.bound && s->link.stage == DCPX_LK_RELEASING))
                    dcpx_fwd_flush(&s->fwd);
            } else {
                if ((t.port != 2 && t.port != 3) || t.k > 1 || (t.flags & ~DCPX_TUN_FLAG_FWD))
                    return DCPF_E_INVALID;
                if (!link_eligible(v))
                    return DCPF_E_NO_SESSION;
                rc = dcpx_link_bind(&s->link, t.port, t.k, t.flags, now_us);
                if (rc == DCPF_OK)
                    sess_bound(s);
            }
            if (rc)
                return rc;
            tun_answer(s, r->display, out);
            return DCPF_OK;
        case DCPX_OP_DPX_CALL_GET:
            if (dcpx_fwd_get(&s->fwd, &e)) {
                out[0] = (u64)e.tag | ((u64)e.id << 16) | (1ull << 31);
                out[1] = e.value;
                out[2] = e.drive;
            }
            return DCPF_OK;
        case DCPX_OP_DPX_REPLY:
            tag = (u32)x2 & 0xffff;
            if ((x2 >> 32) || tag >= DCPX_FWD_TAGS)
                return DCPF_E_INVALID;
            {
                struct dcpx_fwd_ent head;

                /* SetLinkRate: the rate is the DCP's argument (the u8 at +0x10 of the call) and that is also what the DCP is answered, as the monitor's
                 * on_call does (tbmon_dp.c: r = dcpx_call_u8(c, 0x10); a->value = r; LK.rate = r); the value the guest sends back is not trusted for it.
                 * Activate / Deactivate / WillChange / DidChange: the monitor answers retcode 0 or 1 and value 0, so the DCP gets exactly that whatever
                 * retcode or value the guest sent (review W2b). */
                if (dcpx_fwd_get(&s->fwd, &head) && head.tag == tag) {
                    if (head.id == DCPX_PC_SET_RATE) {
                        x3 = head.value & 0xff;
                    } else if (head.id == DCPX_PC_ACTIVATE || head.id == DCPX_PC_DEACTIVATE || head.id == DCPX_PC_WILL_CHANGE ||
                               head.id == DCPX_PC_DID_CHANGE) {
                        x2 = (x2 & ~(0xffffull << 16)) | ((u64)(((x2 >> 16) & 0xffff) ? 1 : 0) << 16);
                        x3 = 0;
                    }
                }
            }
            rc = dcpx_fwd_reply(&s->fwd, tag, (u32)(x2 >> 16) & 0xffff, x3, now_us, &id);
            if (rc)
                return rc;
            sess_replied(s, id, ((x2 >> 16) & 0xffff) == 0, x3, now_us);
            return DCPF_OK;
        case DCPX_OP_MODES:
            return dcpx_svc_modes(v, x2, out);
        case DCPX_OP_EDID_CHUNK:
            return dcpx_svc_edid_chunk(v, x2, out);
        case DCPX_OP_SET_MODE:
            {
                u32 act, w, h, hz;

                rc = dcpx_svc_set_mode_decide(v, x2, &act, &w, &h, &hz);
                if (rc)
                    return rc;
                out[0] = act; /* 1: the glue starts the machine with the same decode */
                return DCPF_OK;
            }
        default:
            return DCPF_E_INVALID; /* 14 is display 0's, the rest is not an op (11 is EV_ACK, display 0) */
    }
}

/* ---- 2c. W2c mode machine ---- */

const char *dcpx_mm_stage_name(u32 stage)
{
    static const char *const n[] = {"idle", "hpd", "timing", "color", "power", "mode", "set", "failed"};

    return stage < sizeof n / sizeof n[0] ? n[stage] : "?";
}

int dcpx_color_is_rgb8_sdr(const uint8_t *e)
{
    return e && ld32(e) == 1 && ld32(e + 12) == DCPX_COLOR_ENC_RGB && ld32(e + 16) == DCPX_COLOR_BITS_8BPC && ld32(e + 8) == DCPX_COLOR_W2_SDR;
}

/* The RGB entry is an HW candidate (word 3 == 1, 8 bpc, SDR) inferred from the XDR A list (no enc-0 entry) and the DCP's YCbCr444 label for enc 3; to be
 * confirmed by the DCP `is_rgb` line after SET_MODE. */
#ifndef DCPX_NATIVE_MAX_PX
#define DCPX_NATIVE_MAX_PX 14745600u
#endif

#define DCPX_PICK_TIE(want) ((want) / 1667u) /* 600 ppm: the 120.041 and 120.000 entries are 342 apart and one refresh; 48.000 and 47.952 are 1000 apart and two */

int dcpx_pick_mode_rgb(const uint8_t *tm, uint32_t tmlen, const uint8_t *cm, uint32_t cmlen, uint32_t w, uint32_t h, uint32_t hz, uint8_t *body,
                       uint32_t *picked)
{
    uint32_t nt = dcpx_mode_count(tm, tmlen), nc = dcpx_mode_count(cm, cmlen), i, best = ~0u, bestd = ~0u, want = hz << 16;
    uint64_t besta = 0;
    const uint8_t *col = NULL;
    const bool native = !w && !h; /* the monitor's own best: the biggest valid entry whose refresh is within the cap, then the closest to it */

    if (!nt)
        return 1;
    for (i = 0; i < nc && !col; i++)
        if (dcpx_color_is_rgb8_sdr(dcpx_mode_entry(cm, cmlen, i)))
            col = dcpx_mode_entry(cm, cmlen, i);
    if (!col)
        return 2;
    for (i = 0; i < nt; i++) {
        const uint8_t *e = dcpx_mode_entry(tm, tmlen, i);
        uint32_t f = ld32(e + 12), d = f > want ? f - want : want - f;

        if (ld32(e) != 1)
            continue;
        if (native) {
            uint64_t a = (uint64_t)ld32(e + 4) * ld32(e + 8);

            if (!a || f > want + 0x8000u)
                continue;
            if (a > DCPX_NATIVE_MAX_PX) /* EXPERIMENT (G2w): 4K at 60 Hz makes the DCP take DSC and crash after two swaps; find the biggest mode that stays up */
                continue;
            if ((((uint64_t)ld32(e + 4) * 4u + 63u) & ~63ull) * ld32(e + 8) > (uint64_t)DCPF_MAX_PAGES * DCPF_PAGE) /* a slot maps at most DCPF_MAX_PAGES pages: 5120x2880 does not fit (EL2 follow-up) */
                continue;
            if (a > besta || (a == besta && d < bestd)) {
                best = i;
                besta = a;
                bestd = d;
            }
        } else if (ld32(e + 4) == w && ld32(e + 8) == h && d <= 0x8000u && (best == ~0u || d + DCPX_PICK_TIE(want) < bestd)) {
            /* the closest entry within 0.5 Hz; entries within DCPX_PICK_TIE of each other are one refresh (60.000 / 59.999, 120.041 / 120.000): the DCP lists the sink's
             * preferred timing first, and the earlier entry stays */
            best = i;
            bestd = d;
        }
    }
    if (best == ~0u)
        return 3;
    memcpy(body, dcpx_mode_entry(tm, tmlen, best), DCPX_MODE_BODY / 2);
    memcpy(body + DCPX_MODE_BODY / 2, col, DCPX_MODE_BODY / 2);
    if (picked)
        *picked = best;
    return 0;
}

bool dcpx_mode_turn(const struct dcpx_mode_peer p[DCPX_NSESS], u32 n)
{
    for (u32 j = 0; j < DCPX_NSESS; j++)
        if (j != n && p[j].linked && (p[j].auto_due || (p[j].mm_stage >= DCPX_MM_HPD && p[j].mm_stage <= DCPX_MM_MODE) || (p[j].req && j < n)))
            return false;
    return true;
}

u32 dcpx_attach_budget_ms(u32 spent_ms)
{
    u32 left = spent_ms < DCPX_ATTACH_ALL_MS ? DCPX_ATTACH_ALL_MS - spent_ms : 0;

    if (left < DCPX_ATTACH_MIN_MS)
        return 0;
    return left < DCPX_ATTACH_ONE_MS ? left : DCPX_ATTACH_ONE_MS;
}

const char *dcpx_mm_why_name(u32 why)
{
    static const char *const n[] = {"none", "rc", "timeout", "bad-reply", "hpd0", "no-mode", "no-rgb"};

    return why < sizeof n / sizeof n[0] ? n[why] : "?";
}

s32 dcpx_mm_start(struct dcpx_mode_m *m, const struct dcpx_link *l, u32 w, u32 h, u32 hz, u32 flags, u64 now_us)
{
    if (!hz || (!w != !h) || (flags & ~DCPX_MM_F_NEED_HPD)) /* w = h = 0: the native request, hz = the refresh cap (dcpx_pick_mode_rgb) */
        return DCPF_E_INVALID;
    if (m->stage != DCPX_MM_IDLE && m->stage != DCPX_MM_SET && m->stage != DCPX_MM_FAILED)
        return DCPF_E_BUSY;
    if (!l->bound || l->stage != DCPX_LK_LINKED)
        return DCPF_E_NO_PIPE;
    memset(m, 0, sizeof *m);
    m->stage = DCPX_MM_HPD;
    m->flags = flags;
    m->w = w;
    m->h = h;
    m->hz = hz;
    m->hpd = -1;
    m->t_start_us = now_us;
    return DCPF_OK;
}

static void mm_fail(struct dcpx_mode_m *m, u32 why, int rc)
{
    m->fail_stage = m->stage;
    m->why = why;
    m->rc = rc;
    m->posted_op = 0;
    m->stage = DCPX_MM_FAILED;
}

u32 dcpx_mm_next(struct dcpx_mode_m *m, u64 now_us, u8 *body, u32 *blen)
{
    u32 op;

    *blen = 0;
    if (m->stage < DCPX_MM_HPD || m->stage > DCPX_MM_MODE)
        return 0;
    if (m->posted_op) {
        if (now_us < m->post_deadline_us) /* one outstanding post at a time */
            return 0;
        /* no reply within the ceiling: a failure bound, not a wait. The endpoint still holds the command: the caller abandons it. */
        m->abandon = true;
        mm_fail(m, DCPX_MW_TIMEOUT, 0);
        return 0;
    }
    switch (m->stage) {
        case DCPX_MM_HPD: op = DCPZC_OP_GET_HPD; break;
        case DCPX_MM_TIMING: op = DCPZC_OP_GET_TIMING; break;
        case DCPX_MM_COLOR: op = DCPZC_OP_GET_COLOR; break;
        case DCPX_MM_POWER:
            op = DCPZC_OP_SET_POWER;
            memset(body, 0, 4);
            body[0] = 1; /* on = 1, little endian u32 */
            *blen = 4;
            break;
        default:
            op = DCPZC_OP_SET_MODE;
            memcpy(body, m->body, DCPX_MODE_BODY);
            *blen = DCPX_MODE_BODY;
            break;
    }
    m->posted_op = op;
    m->post_deadline_us = now_us + DCPX_MM_POST_US;
    m->nposts++;
    return op;
}

void dcpx_mm_on_result(struct dcpx_mode_m *m, u32 op, int reason, u64 now_us, const struct dcpx_mm_in *in)
{
    if (!m->posted_op || m->posted_op != op)
        return;
    m->posted_op = 0;
    if (reason) {
        mm_fail(m, DCPX_MW_RC, reason);
        return;
    }
    switch (op) {
        case DCPZC_OP_GET_HPD:
            /* the reply: op echo at +0, the value at +8, at least 20 bytes (as the monitor checks) */
            if (!in || !in->rx || in->rx_len < 20 || (u32)in->rx[0] != DCPZC_OP_GET_HPD || in->rx[1] || in->rx[2] || in->rx[3]) {
                mm_fail(m, DCPX_MW_BAD_REPLY, 0);
                return;
            }
            m->hpd = in->rx[8];
            if ((m->flags & DCPX_MM_F_NEED_HPD) && m->hpd != 1) {
                mm_fail(m, DCPX_MW_HPD0, 0);
                return;
            }
            m->stage = DCPX_MM_TIMING;
            break;
        case DCPZC_OP_GET_TIMING:
            m->stage = DCPX_MM_COLOR;
            break;
        case DCPZC_OP_GET_COLOR:
            {
                int prc = in ? dcpx_pick_mode_rgb(in->tm, in->tm_len, in->cm, in->cm_len, m->w, m->h, m->hz, m->body, &m->picked) : 1;

                if (prc) {
                    mm_fail(m, prc == 2 ? DCPX_MW_NO_RGB : DCPX_MW_NO_MODE, 0); /* never a mode or colour the list does not hold */
                    return;
                }
                if (!m->w && !m->h) { /* a native request: the machine now holds what the monitor's list said */
                    m->w = ld32(m->body + 4);
                    m->h = ld32(m->body + 8);
                    m->hz = (ld32(m->body + 12) + 0x8000u) >> 16;
                }
            }
            m->stage = DCPX_MM_POWER;
            break;
        case DCPZC_OP_SET_POWER:
            m->stage = DCPX_MM_MODE; /* due now: the reply is the readiness signal */
            break;
        case DCPZC_OP_SET_MODE:
            m->stage = DCPX_MM_SET;
            m->t_set_us = now_us;
            break;
        default:
            break;
    }
}

bool dcpx_mm_take_abandon(struct dcpx_mode_m *m)
{
    bool a = m->abandon;

    m->abandon = false;
    return a;
}

void dcpx_mm_sync(struct dcpx_mode_m *m, const struct dcpx_link *l, bool dead)
{
    if (m->stage == DCPX_MM_IDLE || m->stage == DCPX_MM_FAILED)
        return;
    if (!dead && l->bound && l->stage == DCPX_LK_LINKED)
        return;
    if (m->posted_op)
        m->abandon = true;
    m->posted_op = 0;
    m->stage = DCPX_MM_IDLE;
}

bool dcpx_mm_busy(const struct dcpx_mode_m *m)
{
    return m->posted_op != 0;
}

/* ---- 5. hide plan ---- */

static bool ovl(u64 a, u64 al, u64 b, u64 bl)
{
    return al && bl && a < b + bl && b < a + al;
}

static bool ovl_any(const struct dcpx_range *r, u32 n, u64 pa, u64 len)
{
    for (u32 i = 0; i < n; i++)
        if (ovl(r[i].pa, r[i].len, pa, len))
            return true;
    return false;
}

static int fail(struct dcpx_hide_plan *p, u32 why, u32 sess, u64 pa)
{
    p->ok = false;
    p->why = why;
    p->why_sess = sess;
    p->why_pa = pa;
    return -1;
}

static bool ptr_ok(u64 e)
{
    return (e & PTE_VALID) && !(e & PTE_SP);
}

static u64 tgt_pa(u64 e)
{
    return (e & PTE_OFF) << 4; /* a table pointer holds PA >> 14 << 10, a leaf PA >> 4: the same bits */
}

/* [pa, pa + len) is covered by the plan's DRAM ranges, its table pages and, when env is given, the reserved ranges (marched, so a
 * range may be covered by several neighbours) */
static bool covered(const struct dcpx_hide_plan *p, const struct dcpx_hide_env *env, bool use_tbl, u64 pa, u64 len)
{
    u64 cur = pa, end = pa + len;

    if (!len || end < pa)
        return false;
    while (cur < end) {
        bool adv = false;

        for (u32 i = 0; i < p->nrng && !adv; i++)
            if (p->rng[i].kind != DCPX_HR_MMIO_PAGE && p->rng[i].pa <= cur && cur - p->rng[i].pa < p->rng[i].len) {
                cur = p->rng[i].pa + p->rng[i].len;
                adv = true;
            }
        for (u32 i = 0; use_tbl && i < p->ntbl && !adv; i++)
            if (p->tbl[i].pa <= cur && cur - p->tbl[i].pa < PG) {
                cur = p->tbl[i].pa + PG;
                adv = true;
            }
        for (u32 i = 0; env && i < env->nreserved && !adv; i++)
            if (env->reserved[i].pa <= cur && cur - env->reserved[i].pa < env->reserved[i].len) {
                cur = env->reserved[i].pa + env->reserved[i].len;
                adv = true;
            }
        if (!adv)
            return false;
    }
    return true;
}

static bool rng_touch(const struct dcpx_hide_rng *r, u64 lo, u64 hi)
{
    return r->kind == DCPX_HR_DRAM_PAGE && r->pa <= hi && lo <= r->pa + r->len;
}

/* DRAM page ranges that overlap or touch are merged into one. A range past the cap is counted (nrng_over), not stored; the build
 * refuses at its end, with the counts. */
static void add_rng(struct dcpx_hide_plan *p, u64 pa, u64 len, u8 kind, u32 sess)
{
    if (kind == DCPX_HR_DRAM_PAGE) {
        u64 lo = pa, hi = pa + len;
        int idx = -1;

        for (u32 i = 0; i < p->nrng && idx < 0; i++)
            if (rng_touch(&p->rng[i], lo, hi))
                idx = (int)i;
        if (idx >= 0) {
            bool again = true;
            struct dcpx_hide_rng *r = &p->rng[idx];

            if (lo < r->pa) {
                r->len += r->pa - lo;
                r->pa = lo;
            }
            if (hi > r->pa + r->len)
                r->len = hi - r->pa;
            while (again) { /* the grown range may now touch others: fold them in, order kept */
                again = false;
                for (u32 j = 0; j < p->nrng; j++) {
                    if ((int)j == idx || !rng_touch(&p->rng[j], r->pa, r->pa + r->len))
                        continue;
                    if (p->rng[j].pa < r->pa) {
                        r->len += r->pa - p->rng[j].pa;
                        r->pa = p->rng[j].pa;
                    }
                    if (p->rng[j].pa + p->rng[j].len > r->pa + r->len)
                        r->len = p->rng[j].pa + p->rng[j].len - r->pa;
                    for (u32 k = j; k + 1 < p->nrng; k++)
                        p->rng[k] = p->rng[k + 1];
                    p->nrng--;
                    if ((int)j < idx)
                        idx--;
                    r = &p->rng[idx];
                    again = true;
                    break;
                }
            }
            return;
        }
    }
    if (p->nrng >= DCPX_HIDE_MAX_RNG) {
        if (!p->nrng_over && !p->ntbl_over) {
            p->over_sess = sess;
            p->over_pa = pa;
        }
        p->nrng_over++;
        return;
    }
    p->rng[p->nrng++] = (struct dcpx_hide_rng){pa, len, kind, (u8)sess};
}

/* a table page: 0, *seen set when it is already in the plan at that level (its entries are not walked twice) */
static int add_tbl(struct dcpx_hide_plan *p, const struct dcpx_hide_env *env, u64 pa, u8 level, u32 sess, bool *seen)
{
    *seen = false;
    for (u32 i = 0; i < p->ntbl; i++)
        if (p->tbl[i].pa == pa) {
            if (p->tbl[i].level != level)
                return fail(p, DCPX_HW_ALIAS, sess, pa);
            *seen = true;
            return 0;
        }
    if (ovl_any(env->forbid, env->nforbid, pa, PG))
        return fail(p, DCPX_HW_FORBIDDEN, sess, pa);
    if (sess < DCPX_NSESS)
        p->sess_tbl[sess]++;
    if (p->ntbl >= DCPX_HIDE_MAX_TABLES) { /* counted, not stored: its entries are still read, the plan is refused at the end */
        if (!p->nrng_over && !p->ntbl_over) {
            p->over_sess = sess;
            p->over_pa = pa;
        }
        p->ntbl_over++;
        return 0;
    }
    p->tbl[p->ntbl++] = (struct dcpx_hide_tbl){pa, level, (u8)sess};
    return 0;
}

static int rd_entry(struct dcpx_hide_plan *p, const struct dcpx_hide_env *env, u32 sess, u64 pa, u64 *e)
{
    if (env->rd64(env->ctx, pa, e) < 0)
        return fail(p, DCPX_HW_READ, sess, pa);
    return 0;
}

/* Pass 1 of one SID: L0 -> every valid L1 entry -> every valid L2 entry, every table page listed. Nothing is skipped because the attach
 * did not touch it. */
static int walk_l0(struct dcpx_hide_plan *p, const struct dcpx_hide_env *env, u32 sess, u64 l0)
{
    bool seen;
    u64 e0, e1;

    if (add_tbl(p, env, l0, 0, sess, &seen) < 0)
        return -1;
    if (seen)
        return 0;
    for (u32 i0 = 0; i0 < TBL_N; i0++) {
        u64 t1;

        if (rd_entry(p, env, sess, l0 + 8ull * i0, &e0) < 0)
            return -1;
        if (!e0)
            continue;
        if (!ptr_ok(e0))
            return fail(p, DCPX_HW_BAD_ENTRY, sess, l0 + 8ull * i0);
        t1 = tgt_pa(e0);
        if (add_tbl(p, env, t1, 1, sess, &seen) < 0)
            return -1;
        if (seen)
            continue;
        for (u32 i1 = 0; i1 < TBL_N; i1++) {
            bool s2;

            if (rd_entry(p, env, sess, t1 + 8ull * i1, &e1) < 0)
                return -1;
            if (!e1)
                continue;
            if (!ptr_ok(e1))
                return fail(p, DCPX_HW_BAD_ENTRY, sess, t1 + 8ull * i1);
            if (add_tbl(p, env, tgt_pa(e1), 2, sess, &s2) < 0)
                return -1;
        }
    }
    return 0;
}

/* Pass 2: every valid leaf of every L2 page is classified against the complete hidden set */
static int check_leaves(struct dcpx_hide_plan *p, const struct dcpx_hide_env *env)
{
    for (u32 t = 0; t < p->ntbl; t++) {
        if (p->tbl[t].level != 2)
            continue;
        for (u32 i = 0; i < TBL_N; i++) {
            u64 e, pa;

            if (rd_entry(p, env, p->tbl[t].sess, p->tbl[t].pa + 8ull * i, &e) < 0)
                return -1;
            if (!e)
                continue;
            if (!(e & PTE_VALID)) { /* maps nothing */
                p->n_leaf_invalid++;
                continue;
            }
            pa = tgt_pa(e);
            p->n_leaf++;
            if (!env->guest_ram(env->ctx, pa, PG))
                p->n_leaf_outside++;
            else if (covered(p, NULL, true, pa, PG))
                p->n_leaf_hidden++;
            else if (covered(p, env, false, pa, PG) && !(pa & (PG - 1))) {
                /* an iBoot reserved range is not out of the guest's stage 2 by itself: the leaf page joins the plan, so the apply
                 * unmaps it and asks again (a page the guest no longer maps is a no-op there) */
                add_rng(p, pa, PG, DCPX_HR_DRAM_PAGE, p->tbl[t].sess);
                p->n_leaf_hidden++;
                p->n_leaf_rsv++;
                p->sess_rsv[p->tbl[t].sess % DCPX_NSESS]++;
            } else
                return fail(p, DCPX_HW_LEAF_GUEST, p->tbl[t].sess, pa);
        }
    }
    return 0;
}

static bool l0_ok(u64 l0)
{
    return l0 && !(l0 & (PG - 1)) && l0 < PA_LIM;
}

static bool dart_ok(const struct dcpx_hide_dart *d)
{
    if (!d->nsid || d->nsid > DCPX_HIDE_MAX_SID)
        return false;
    for (u32 i = 0; i < d->nsid; i++)
        if (!l0_ok(d->sid[i].l0))
            return false;
    return true;
}

static bool aligned(u64 pa, u64 len, u64 al)
{
    return len && !(pa & (al - 1)) && !(len & (al - 1)) && pa + len > pa;
}

int dcpx_hide_build(struct dcpx_hide_plan *p, const struct dcpx_hide_sess s[DCPX_NSESS], const struct dcpx_hide_env *env)
{
    memset(p, 0, sizeof *p);
    /* the pools and the register pages of every session in the plan */
    for (u32 i = 0; i < DCPX_NSESS; i++) {
        const struct dcpx_hide_sess *q = &s[i];

        if (q->latched)
            p->latched |= 1u << i;
        if (!q->latched && !q->pool_len)
            continue;
        if (q->latched && (!q->pool_len || !dart_ok(&q->dcp) || !dart_ok(&q->disp) || !q->nmmio || q->nmmio > DCPX_HIDE_MAX_MMIO))
            return fail(p, DCPX_HW_INCOMPLETE, i, q->pool);
        if (!aligned(q->pool, q->pool_len, PG4K))
            return fail(p, DCPX_HW_BAD_RANGE, i, q->pool);
        if (ovl_any(env->forbid, env->nforbid, q->pool, q->pool_len))
            return fail(p, DCPX_HW_FORBIDDEN, i, q->pool);
        for (u32 k = 0; k < p->nrng; k++)
            if (p->rng[k].kind != DCPX_HR_MMIO_PAGE && ovl(p->rng[k].pa, p->rng[k].len, q->pool, q->pool_len))
                return fail(p, DCPX_HW_POOL_OVERLAP, i, q->pool);
        add_rng(p, q->pool, q->pool_len, aligned(q->pool, q->pool_len, BLK) ? DCPX_HR_DRAM_BLOCK : DCPX_HR_DRAM_PAGE, i);
        if (q->latched)
            for (u32 k = 0; k < q->nmmio; k++) {
                if (!aligned(q->mmio[k].pa, q->mmio[k].len, PG4K))
                    return fail(p, DCPX_HW_BAD_RANGE, i, q->mmio[k].pa);
                if (ovl_any(env->guest_mmio, env->nguest_mmio, q->mmio[k].pa, q->mmio[k].len))
                    return fail(p, DCPX_HW_MMIO_SHARED, i, q->mmio[k].pa);
                add_rng(p, q->mmio[k].pa, q->mmio[k].len, DCPX_HR_MMIO_PAGE, i);
            }
        p->planned |= 1u << i;
    }
    /* pass 1: every enabled SID of both DARTs of every latched session, in full */
    for (u32 i = 0; i < DCPX_NSESS; i++) {
        if (!s[i].latched)
            continue;
        for (u32 k = 0; k < s[i].dcp.nsid; k++)
            if (walk_l0(p, env, i, s[i].dcp.sid[k].l0) < 0)
                return -1;
        for (u32 k = 0; k < s[i].disp.nsid; k++)
            if (walk_l0(p, env, i, s[i].disp.sid[k].l0) < 0)
                return -1;
    }
    /* the table pages join the ranges (those inside a pool are covered already) */
    for (u32 t = 0; t < p->ntbl; t++) {
        /* coverage by the ranges alone */
        if (!covered(p, NULL, false, p->tbl[t].pa, PG))
            add_rng(p, p->tbl[t].pa, PG, DCPX_HR_DRAM_PAGE, p->tbl[t].sess);
    }
    /* pass 2 */
    if (check_leaves(p, env) < 0)
        return -1;
    if (p->nrng_over || p->ntbl_over) /* everything was walked and counted; one refusal, the caller prints the counts */
        return fail(p, DCPX_HW_TOO_MANY, p->over_sess, p->over_pa);
    p->ok = true;
    p->why = DCPX_HW_OK;
    return 0;
}

bool dcpx_hide_launch_ok(const struct dcpx_hide_plan *p, u32 latched_mask)
{
    return p && p->ok && !(latched_mask & ~p->latched);
}

bool dcpx_hide_covers(const struct dcpx_hide_plan *p, u64 pa, u64 len)
{
    return covered(p, NULL, true, pa, len);
}

/* ---- 6. MAP check ---- */

/* the leaf rules of dcpx_leaf.c repeat the flip core's slot window numbers (that file links without dcp_flip_core): they must not drift apart */
_Static_assert(DCPX_SLOT_IOVA_BASE == DCPF_IOVA_BASE, "slot window base");
_Static_assert(DCPX_SLOT_SPAN == DCPF_SLOT_SPAN, "slot span");
_Static_assert(DCPX_SLOT_PAGE == DCPF_PAGE, "page");
_Static_assert(DCPX_SLOT_COUNT == DCPF_SLOTS, "slot count");
_Static_assert(DCPX_SLOT_MAX_PAGES == DCPF_MAX_PAGES, "slot pages");

s32 dcpx_map_check(const struct dcpx_map_rule *m, u64 pa, u64 len)
{
    u64 end = pa + len;

    if (!len || len > DCPX_MAP_MAX_LEN || ((pa | len) & (DCPF_PAGE - 1)) || end < pa)
        return DCPF_E_INVALID;
    if (!m->win_len || m->win_base + m->win_len < m->win_base || pa < m->win_base || end > m->win_base + m->win_len)
        return DCPF_E_DENIED;
    if (ovl_any(m->el2, m->nel2, pa, len))
        return DCPF_E_DENIED;
    if (m->hide) {
        for (u32 i = 0; i < m->hide->nrng; i++)
            if (m->hide->rng[i].kind != DCPX_HR_MMIO_PAGE && ovl(m->hide->rng[i].pa, m->hide->rng[i].len, pa, len))
                return DCPF_E_DENIED;
        for (u32 i = 0; i < m->hide->ntbl; i++)
            if (ovl(m->hide->tbl[i].pa, PG, pa, len))
                return DCPF_E_DENIED;
    }
    return DCPF_OK;
}

/* ---- 6b. W3 (A2): slots and the map job ---- */

s32 dcpx_home_stride(u32 w, u64 arg, u32 *stride)
{
    u64 min = (u64)w * 4;

    if (!w || min > 0xffffffffull)
        return DCPF_E_INVALID;
    if (!arg)
        arg = (min + DCPX_HOME_STRIDE_ALIGN - 1) & ~(u64)(DCPX_HOME_STRIDE_ALIGN - 1);
    else if (arg < min || (arg & (DCPX_HOME_STRIDE_ALIGN - 1)))
        return DCPF_E_INVALID;
    if (arg > 0xffffffffull)
        return DCPF_E_INVALID;
    *stride = (u32)arg;
    return DCPF_OK;
}

bool dcpx_home_fits(u32 w, u32 h, u32 stride, u64 len)
{
    return w && h && stride >= w * 4ull && (u64)stride * h <= len;
}

s32 dcpx_slot_admit(const struct dcpx_map_rule *m, const struct dcpx_slots *s, const struct dcpf *f, u32 slot, u64 pa, u64 len,
                    bool (*guest_ram)(u64 pa, u64 len), u64 *iova, u32 *pages)
{
    u64 io;
    u32 pg;
    s32 rc;

    if (slot >= DCPF_SLOTS || !len || ((pa | len) & (DCPF_PAGE - 1)) || len > (u64)DCPF_MAX_PAGES * DCPF_PAGE || pa + len < pa)
        return DCPF_E_INVALID;
    if (s->admitted[slot].len)
        return DCPF_E_BUSY;
    if (f && (rc = dcpf_map_check(f, slot, pa, len, &io, &pg)) != DCPF_OK)
        return rc;
    if ((rc = dcpx_map_check(m, pa, len)) != DCPF_OK)
        return rc;
    if (!guest_ram || !guest_ram(pa, len))
        return DCPF_E_DENIED;
    *iova = dcpf_slot_iova(slot);
    *pages = (u32)(len / DCPF_PAGE);
    return DCPF_OK;
}

void dcpx_slot_commit(struct dcpx_slots *s, u32 slot, u64 pa, u64 len)
{
    if (slot < DCPF_SLOTS)
        s->admitted[slot] = (struct dcpx_range){pa, len};
}

void dcpx_slot_release(struct dcpx_slots *s, u32 slot)
{
    if (slot < DCPF_SLOTS)
        s->admitted[slot] = (struct dcpx_range){0, 0};
}

bool dcpx_slot_bound(const struct dcpx_slots *s, u64 pa, u64 len)
{
    if (!len || pa + len < pa)
        return false;
    for (u32 i = 0; i < DCPF_SLOTS; i++) {
        const struct dcpx_range *r = &s->admitted[i];

        if (r->len && pa >= r->pa && pa - r->pa <= r->len && len <= r->len - (pa - r->pa))
            return true;
    }
    return false;
}

s32 dcpx_slot_unmap_check(const struct dcpx_slots *s, u32 slot, bool link_idle, bool dead)
{
    if (slot >= DCPF_SLOTS || !s->admitted[slot].len)
        return DCPF_E_INVALID;
    if (slot == DCPX_HOME_SLOT && !link_idle && !dead)
        return DCPF_E_BUSY;
    return DCPF_OK;
}

s32 dcpx_slot_show_check(const struct dcpx_slots *s, u64 slot)
{
    if (slot != DCPF_SLOT_GOP && slot >= DCPF_SLOTS)
        return DCPF_E_INVALID;
    if (!s->home)
        return DCPF_E_NO_SESSION;
    if (slot != DCPF_SLOT_GOP && !s->admitted[slot].len)
        return DCPF_E_INVALID;
    return DCPF_OK;
}

static bool mj_running_stage(u32 st)
{
    return st >= DCPX_MJS_DCP && st <= DCPX_MJS_VERIFY;
}

bool dcpx_mapjob_running(const struct dcpx_mapjob *j)
{
    return mj_running_stage(j->stage);
}

bool dcpx_mapjob_same(const struct dcpx_mapjob *j, u32 kind, u32 slot, u64 pa, u32 pages)
{
    return mj_running_stage(j->stage) && j->kind == kind && j->slot == slot && j->pa == pa && j->pages == pages;
}

int dcpx_mapjob_start(struct dcpx_mapjob *j, u32 kind, u32 slot, u64 pa, u64 iova, u32 pages, u64 now_us)
{
    if (mj_running_stage(j->stage))
        return -1;
    if ((kind != DCPX_MJ_MAP && kind != DCPX_MJ_UNMAP) || slot >= DCPF_SLOTS || !pages || pages > DCPF_MAX_PAGES ||
        ((pa | iova) & (DCPF_PAGE - 1)) || pa + (u64)pages * DCPF_PAGE < pa || iova + (u64)pages * DCPF_PAGE < iova)
        return -1;
    memset(j, 0, sizeof *j);
    j->kind = j->op = kind;
    j->slot = slot;
    j->pa = pa;
    j->iova = iova;
    j->pages = pages;
    j->lim[0] = j->lim[1] = pages;
    j->t_start_us = now_us;
    j->stage = DCPX_MJS_DCP;
    return 0;
}

static void mj_enter_flush(struct dcpx_mapjob *j, u64 now)
{
    j->stage = DCPX_MJS_FLUSH_POST;
    j->deadline_us = now + DCPX_MJ_FLUSH_US;
}

static void mj_finish(struct dcpx_mapjob *j, u64 now, u32 stage)
{
    j->stage = stage;
    j->t_end_us = now;
}

/* move on from an apply stage whose DART has nothing (more) to do */
static void mj_advance(struct dcpx_mapjob *j, u64 now)
{
    while (j->stage == DCPX_MJS_DCP || j->stage == DCPX_MJS_DISP) {
        u32 d = j->stage == DCPX_MJS_DCP ? 0 : 1;

        if (j->at[d] < j->lim[d])
            return;
        if (d == 0)
            j->stage = DCPX_MJS_DISP;
        else
            mj_enter_flush(j, now);
    }
}

/* a failure: the first one rolls back (a MAP removes what it wrote, an UNMAP only flushes what it removed), then flushes; a failure
 * while rolling back ends the job with rb_ok false */
static void mj_fail(struct dcpx_mapjob *j, u64 now, u32 why)
{
    if (j->rb) {
        j->rb_ok = false;
        mj_finish(j, now, DCPX_MJS_FAIL);
        return;
    }
    j->why = why;
    j->rb = true;
    if (!j->at[0] && !j->at[1] && j->op == DCPX_MJ_MAP) {
        j->rb_ok = true; /* nothing was written */
        mj_finish(j, now, DCPX_MJS_FAIL);
        return;
    }
    if (j->op == DCPX_MJ_UNMAP) {
        /* what was removed gets its flush; nothing more is removed */
        if (!j->at[0] && !j->at[1]) {
            j->rb_ok = true;
            mj_finish(j, now, DCPX_MJS_FAIL);
            return;
        }
        j->lim[0] = j->at[0];
        j->lim[1] = j->at[1];
        mj_enter_flush(j, now);
        return;
    }
    /* MAP: remove what was written, page by page, own leaves only */
    j->op = DCPX_MJ_UNMAP;
    j->lim[0] = j->at[0];
    j->lim[1] = j->at[1];
    j->at[0] = j->at[1] = 0;
    j->vat = 0; /* leaves left behind */
    j->stage = DCPX_MJS_DCP;
    mj_advance(j, now);
}

static void mj_apply(struct dcpx_mapjob *j, u64 now, u32 budget, const struct dcpx_mapjob_ops *ops)
{
    u32 d = j->stage == DCPX_MJS_DCP ? 0 : 1, n = j->lim[d] - j->at[d];
    u64 off;
    bool unc = d == DCPX_MJ_DISP;

    if (n > budget)
        n = budget;
    off = (u64)j->at[d] * DCPF_PAGE;
    if (j->rb && j->kind == DCPX_MJ_MAP) {
        /* rolling a MAP back: one page at a time, so a leaf that is not ours does not keep the others */
        for (u32 i = 0; i < n; i++)
            if (ops->unmap_range(ops->ctx, d, j->iova + off + (u64)i * DCPF_PAGE, j->pa + off + (u64)i * DCPF_PAGE, 1, unc))
                j->vat++;
        j->at[d] += n;
    } else {
        int rc = j->op == DCPX_MJ_MAP ? ops->map_range(ops->ctx, d, j->iova + off, j->pa + off, n, unc)
                                      : ops->unmap_range(ops->ctx, d, j->iova + off, j->pa + off, n, unc);

        if (rc) {
            mj_fail(j, now, j->op == DCPX_MJ_MAP ? (d ? DCPX_MJW_MAP_DISP : DCPX_MJW_MAP_DCP)
                                                 : (d ? DCPX_MJW_UNMAP_DISP : DCPX_MJW_UNMAP_DCP));
            return;
        }
        j->at[d] += n;
    }
    mj_advance(j, now);
}

u32 dcpx_mapjob_step(struct dcpx_mapjob *j, u64 now_us, u32 budget_pages, const struct dcpx_mapjob_ops *ops)
{
    if (!mj_running_stage(j->stage))
        return j->stage;
    if (!budget_pages)
        budget_pages = 1;
    j->visits++;
    switch (j->stage) {
    case DCPX_MJS_DCP:
    case DCPX_MJS_DISP:
        mj_apply(j, now_us, budget_pages, ops);
        break;
    case DCPX_MJS_FLUSH_POST:
        if (ops->flush_busy(ops->ctx, DCPX_MJ_DCP) || ops->flush_busy(ops->ctx, DCPX_MJ_DISP)) {
            if (now_us >= j->deadline_us)
                mj_fail(j, now_us, DCPX_MJW_FLUSH_CEIL);
            break;
        }
        /* the job's pages, for the range flush of dart-dispext */
        if (ops->flush_range)
            ops->flush_range(ops->ctx, j->iova, j->pages);
        if (!ops->flush_post(ops->ctx, DCPX_MJ_DCP) || !ops->flush_post(ops->ctx, DCPX_MJ_DISP)) {
            mj_fail(j, now_us, DCPX_MJW_FLUSH_POST);
            break;
        }
        j->stage = DCPX_MJS_FLUSH_POLL;
        j->deadline_us = now_us + DCPX_MJ_FLUSH_US;
        break;
    case DCPX_MJS_FLUSH_POLL:
        if (ops->flush_busy(ops->ctx, DCPX_MJ_DCP) || ops->flush_busy(ops->ctx, DCPX_MJ_DISP)) {
            if (now_us >= j->deadline_us)
                mj_fail(j, now_us, DCPX_MJW_FLUSH_CEIL);
            break;
        }
        if (j->rb) {
            j->rb_ok = j->kind == DCPX_MJ_UNMAP || !j->vat;
            mj_finish(j, now_us, DCPX_MJS_FAIL);
        } else {
            j->vat = 0;
            j->stage = DCPX_MJS_VERIFY;
        }
        break;
    case DCPX_MJS_VERIFY: {
        u32 n = j->pages - j->vat;

        if (n > budget_pages)
            n = budget_pages;
        for (u32 i = 0; i < n; i++) {
            u64 off = (u64)(j->vat + i) * DCPF_PAGE;

            for (u32 d = 0; d < 2; d++) {
                int r = ops->probe(ops->ctx, d, j->iova + off, j->pa + off, d == DCPX_MJ_DISP);

                if (r != (j->kind == DCPX_MJ_MAP ? 1 : 0)) {
                    mj_fail(j, now_us, DCPX_MJW_VERIFY);
                    return j->stage;
                }
            }
        }
        j->vat += n;
        if (j->vat >= j->pages)
            mj_finish(j, now_us, DCPX_MJS_DONE);
        break;
    }
    default:
        break;
    }
    return j->stage;
}

const char *dcpx_mapjob_why_name(u32 why)
{
    switch (why) {
    case DCPX_MJW_NONE:
        return "none";
    case DCPX_MJW_ARGS:
        return "args";
    case DCPX_MJW_MAP_DCP:
        return "map-dcp";
    case DCPX_MJW_MAP_DISP:
        return "map-disp";
    case DCPX_MJW_UNMAP_DCP:
        return "unmap-dcp";
    case DCPX_MJW_UNMAP_DISP:
        return "unmap-disp";
    case DCPX_MJW_FLUSH_POST:
        return "flush-post";
    case DCPX_MJW_FLUSH_CEIL:
        return "flush-ceiling";
    case DCPX_MJW_VERIFY:
        return "verify";
    default:
        return "?";
    }
}

/* ---- 6c. W3 (A4): the per-display flip state ---- */

static bool xf_ready(const struct dcpx_svc_view *v)
{
    u32 st = dcpx_svc_state(v);

    return st == DCPX_ST_MODESET && v->flip_ok;
}

static bool xf_alive(const struct dcpx_svc_view *v)
{
    u32 st = dcpx_svc_state(v);

    return st != DCPX_ST_ABSENT && st != DCPX_ST_DEAD && st != DCPX_ST_ATTACHING;
}

void dcpx_xf_request_mode(struct dcpx_xf *x, u32 w, u32 h, u32 hz)
{
    x->req_valid = true;
    x->req_w = w;
    x->req_h = h;
    x->req_hz = hz;
}

s32 dcpx_svc_map(struct dcpx_xf *x, const struct dcpx_svc_view *v, const struct dcpx_map_rule *m, bool (*guest_ram)(u64 pa, u64 len), u64 now_us,
                 const u64 a[5], u64 out[6])
{
    struct dcpx_mapjob *j = &x->job;
    u64 slot = a[0], pa = a[1], len = a[2], iova;
    u32 pages, stride = 0;
    s32 rc;

    memset(out, 0, 6 * sizeof out[0]);
    if (!xf_ready(v))
        return DCPF_E_NO_PIPE;
    if (slot >= DCPF_SLOTS)
        return DCPF_E_INVALID;
    /* the guest's repeated call: the job for exactly these arguments answers (BUSY while it runs, the IOVA when done, DART when it failed) */
    if (j->kind == DCPX_MJ_MAP && j->slot == slot && j->pa == pa && (u64)j->pages * DCPF_PAGE == len) {
        if (dcpx_mapjob_running(j))
            return DCPF_E_BUSY;
        if (j->stage == DCPX_MJS_DONE) {
            out[0] = j->iova;
            return DCPF_OK;
        }
        if (j->stage == DCPX_MJS_FAIL) {
            j->stage = DCPX_MJS_IDLE; /* consumed: the next call is a new MAP */
            j->kind = 0;
            return DCPF_E_DART;
        }
    }
    if (dcpx_mapjob_running(j))
        return DCPF_E_BUSY; /* one job at a time */
    if (slot != DCPX_HOME_SLOT && !x->open)
        return DCPF_E_NO_SESSION; /* home first: the flip core exists only with it */
    if (slot == DCPX_HOME_SLOT) {
        rc = dcpx_home_stride(v->width, a[3], &stride);
        if (rc)
            return rc;
        if (!dcpx_home_fits(v->width, v->height, stride, len))
            return DCPF_E_INVALID;
    }
    rc = dcpx_slot_admit(m, &x->slots, x->open ? &x->f : NULL, (u32)slot, pa, len, guest_ram, &iova, &pages);
    if (rc)
        return rc;
    if (dcpx_mapjob_start(j, DCPX_MJ_MAP, (u32)slot, pa, iova, pages, now_us))
        return DCPF_E_INVALID;
    dcpx_slot_commit(&x->slots, (u32)slot, pa, len);
    if (slot == DCPX_HOME_SLOT)
        x->slots.home_stride = stride;
    x->job_noted = false;
    x->n_maps++;
    return DCPF_E_BUSY;
}

s32 dcpx_svc_unmap(struct dcpx_xf *x, const struct dcpx_svc_view *v, bool link_idle, u64 now_us, const u64 a[5], u64 out[6])
{
    struct dcpx_mapjob *j = &x->job;
    u64 slot = a[0];
    s32 rc;

    memset(out, 0, 6 * sizeof out[0]);
    if (!xf_alive(v))
        return DCPF_E_NO_PIPE;
    if (slot >= DCPF_SLOTS)
        return DCPF_E_INVALID;
    if (j->kind == DCPX_MJ_UNMAP && j->slot == slot) {
        if (dcpx_mapjob_running(j))
            return DCPF_E_BUSY;
        if (j->stage == DCPX_MJS_DONE)
            return DCPF_OK;
        if (j->stage == DCPX_MJS_FAIL) {
            j->stage = DCPX_MJS_IDLE;
            j->kind = 0;
            return DCPF_E_DART;
        }
    }
    if (dcpx_mapjob_running(j))
        return DCPF_E_BUSY;
    rc = dcpx_slot_unmap_check(&x->slots, (u32)slot, link_idle, false);
    if (rc)
        return rc;
    if (x->open && (rc = dcpf_unmap_check(&x->f, slot)) != DCPF_OK)
        return rc;
    if (dcpx_mapjob_start(j, DCPX_MJ_UNMAP, (u32)slot, x->slots.admitted[slot].pa, dcpf_slot_iova((u32)slot),
                          (u32)(x->slots.admitted[slot].len / DCPF_PAGE), now_us))
        return DCPF_E_INVALID;
    x->job_noted = false;
    x->n_unmaps++;
    return DCPF_E_BUSY;
}

s32 dcpx_svc_show(struct dcpx_xf *x, const struct dcpx_svc_view *v, u64 now_us, const u64 a[5], u64 out[6])
{
    struct dcpf_layer l;
    enum dcpf_act act;
    u8 slot;
    u32 seq;
    s32 rc;

    memset(out, 0, 6 * sizeof out[0]);
    if (!xf_ready(v))
        return DCPF_E_NO_PIPE;
    if ((rc = dcpx_slot_show_check(&x->slots, a[0])) != DCPF_OK)
        return rc;
    if (!x->open)
        return DCPF_E_NO_SESSION;
    /* the endpoint belongs to the mode machine (or to a SET_MODE that is about to start it), and a slot being unmapped is not shown */
    if (v->mm_stage != DCPX_MM_SET || x->req_valid)
        return DCPF_E_BUSY;
    if (dcpx_mapjob_running(&x->job) && x->job.kind == DCPX_MJ_UNMAP && x->job.slot == a[0])
        return DCPF_E_BUSY;
    if ((rc = dcpf_swap_decode(&x->f, a[0], a[1], a[2], a[3], a[4], &l, &slot)) != DCPF_OK)
        return rc;
    if ((rc = dcpf_submit(&x->f, &l, slot, now_us, &seq, &act)) != DCPF_OK)
        return rc;
    x->pend = act;
    out[0] = seq;
    return DCPF_OK;
}

s32 dcpx_svc_gate(struct dcpx_xf *x, const struct dcpx_svc_view *v, const u64 a[5], u64 out[6])
{
    s32 rc;

    memset(out, 0, 6 * sizeof out[0]);
    if (!xf_ready(v))
        return DCPF_E_NO_PIPE;
    if (!x->open)
        return DCPF_E_NO_SESSION;
    rc = dcpf_set_gate(&x->f, a[0] == DCPF_GATE_DEFAULT ? dcpf_period_us(v->hz) : a[0] > DCPF_GATE_MAX_US ? DCPF_GATE_MAX_US + 1u : (u32)a[0]);
    out[0] = x->f.gate_us;
    return rc;
}

u32 dcpx_xf_job_finish(struct dcpx_xf *x)
{
    struct dcpx_mapjob *j = &x->job;
    u32 slot = j->slot;

    if (x->job_noted || (j->stage != DCPX_MJS_DONE && j->stage != DCPX_MJS_FAIL))
        return DCPX_XJ_NONE;
    x->job_noted = true;
    if (j->kind == DCPX_MJ_MAP && j->stage == DCPX_MJS_DONE) {
        if (slot == DCPX_HOME_SLOT)
            x->slots.home = true; /* the core opens with the next sync */
        if (x->open)
            dcpf_map_done(&x->f, slot, x->slots.admitted[slot].pa, x->slots.admitted[slot].len);
        return DCPX_XJ_MAP_OK;
    }
    if (j->kind == DCPX_MJ_MAP) {
        x->n_job_fail++;
        if (j->rb_ok) {
            dcpx_slot_release(&x->slots, slot);
            if (slot == DCPX_HOME_SLOT)
                x->slots.home_stride = 0;
        }
        return DCPX_XJ_MAP_FAIL;
    }
    if (j->stage == DCPX_MJS_DONE) {
        dcpx_slot_release(&x->slots, slot);
        if (x->open) {
            if (slot == DCPX_HOME_SLOT) {
                x->t_ok += x->f.n_ok;
                x->t_fail += x->f.n_fail;
                x->t_rec += x->f.n_recovered;
                x->c_ok = x->c_fail = x->c_rec = 0;
                x->open = false;
                x->pend = DCPF_ACT_NONE;
            } else
                dcpf_unmap_done(&x->f, slot);
        }
        if (slot == DCPX_HOME_SLOT) {
            x->slots.home = false;
            x->slots.home_stride = 0;
        }
        return DCPX_XJ_UNMAP_OK;
    }
    x->n_job_fail++;
    return DCPX_XJ_UNMAP_FAIL;
}

static void xf_close(struct dcpx_xf *x)
{
    x->t_ok += x->f.n_ok;
    x->t_fail += x->f.n_fail;
    x->t_rec += x->f.n_recovered;
    x->c_ok = x->c_fail = x->c_rec = 0;
    x->open = false;
    x->pend = DCPF_ACT_NONE;
}

int dcpx_xf_sync(struct dcpx_xf *x, const struct dcpx_svc_view *v, bool *abandon)
{
    *abandon = false;
    if (x->open) {
        if (v->modeset && v->mode_gen == x->gen)
            return 0;
        *abandon = x->sw_posted;
        x->sw_posted = false;
        xf_close(x);
        return -1;
    }
    if (!x->slots.home || !v->modeset || !v->flip_ok || !x->slots.admitted[DCPX_HOME_SLOT].len ||
        (dcpx_mapjob_running(&x->job) && x->job.kind == DCPX_MJ_MAP && x->job.slot == DCPX_HOME_SLOT) ||
        !dcpx_home_fits(v->width, v->height, x->slots.home_stride, x->slots.admitted[DCPX_HOME_SLOT].len))
        return 0;
    dcpf_init(&x->f, dcpf_slot_iova(DCPX_HOME_SLOT), v->width, v->height, x->slots.home_stride);
    for (u32 i = 0; i < DCPF_SLOTS; i++) {
        /* every slot that is admitted and not being mapped now is mapped for the core (home included: SHOW 0xff is it, and UNMAP 7 goes through the core's rules) */
        bool mapping = dcpx_mapjob_running(&x->job) && x->job.kind == DCPX_MJ_MAP && x->job.slot == i;

        if (x->slots.admitted[i].len && !mapping)
            dcpf_map_done(&x->f, i, x->slots.admitted[i].pa, x->slots.admitted[i].len);
    }
    (void)dcpf_set_gate(&x->f, dcpf_period_us(v->hz));
    x->gen = v->mode_gen;
    x->pend = DCPF_ACT_NONE;
    x->sw_posted = false;
    x->c_ok = x->c_fail = x->c_rec = 0;
    dcpx_latch_open(&x->latch);
    x->open = true;
    return 1;
}

/* ---- 6d. the latch poll ---- */

const u32 dcpx_latch_edges[DCPX_LATCH_BUCKETS - 1] = {4000, 8000, 12000, 17000, 25000, 34000};

static void latch_proof(struct dcpx_latch *l)
{
    l->st = DCPX_LS_PROVING;
    l->why = DCPX_LW_NONE;
    l->run_ok = l->run_miss = 0;
}

void dcpx_latch_open(struct dcpx_latch *l)
{
    latch_proof(l);
    l->lost = false;
    l->held = false;
    l->seq = 0;
}

void dcpx_latch_arm(struct dcpx_latch *l, struct dcpf *f, u32 mode)
{
    if (f->latching || f->wait_posted)
        return;
    if (mode != l->mode) {
        l->mode = mode;
        latch_proof(l);
    }
    dcpf_set_wait(f, mode != DCPX_LM_OFF && !l->lost, mode == DCPX_LM_DONE && !l->lost && l->st != DCPX_LS_FAILED);
}

/* the old rule from here on, for the swap that latches now too */
static void latch_fail(struct dcpx_latch *l, struct dcpf *f, u32 why)
{
    l->st = DCPX_LS_FAILED;
    l->why = why;
    if (f->latching && f->gone_gate)
        f->t_latch = (f->gate_sub ? f->t_sub : f->t_commit) + f->gate_us;
    f->gone_gate = false;
}

bool dcpx_latch_due(struct dcpx_latch *l, struct dcpf *f, u64 now_us)
{
    if (!dcpf_wait_due(f, now_us))
        return false;
    if (f->swap_id)
        return true;
    latch_fail(l, f, DCPX_LW_NOID);
    f->gone = true; /* nothing to ask about for this swap */
    return false;
}

void dcpx_latch_posted(struct dcpx_latch *l, struct dcpf *f, u64 now_us)
{
    if (l->seq != f->seq_commit) {
        l->seq = f->seq_commit;
        l->held = false;
    }
    l->t_post = now_us;
    l->asked++;
    dcpf_wait_posted(f, now_us);
}

void dcpx_latch_post_failed(struct dcpx_latch *l, struct dcpf *f)
{
    latch_fail(l, f, DCPX_LW_POST);
    f->gone = true;
}

void dcpx_latch_reply(struct dcpx_latch *l, struct dcpf *f, u32 rc, u64 now_us)
{
    u64 d = now_us - f->t_commit;
    u32 dt = d > 0xffffffffull ? 0xffffffffu : (u32)d, b = 0;

    if (!f->wait_posted)
        return;
    l->answered++;
    if (rc == DCPF_WAIT_HELD || rc == 0xe00002bcu) {
        l->n_held++;
        l->held = true;
        (void)dcpf_wait_reply(f, rc, now_us);
        if (l->irq)
            f->t_wait_next = now_us;
        return;
    }
    if (rc) {
        l->n_unknown++;
        l->unknown_rc = rc;
        (void)dcpf_wait_reply(f, rc, now_us);
        latch_fail(l, f, DCPX_LW_UNKNOWN);
        return;
    }
    while (b < DCPX_LATCH_BUCKETS - 1 && dt >= dcpx_latch_edges[b])
        b++;
    l->hist[b]++;
    l->lat_sum += dt;
    if (!l->n_gone || dt < l->lat_min)
        l->lat_min = dt;
    if (dt > l->lat_max)
        l->lat_max = dt;
    l->n_gone++;
    l->run_miss = 0;
    if (f->gone_gate && l->st == DCPX_LS_PROVING) {
        /* counted, but the swap ends no earlier than by the old rule (dcpx_latch_poll) */
        f->gone_gate = false;
        (void)dcpf_wait_reply(f, 0, now_us);
        f->gone_gate = true;
        f->t_latch = (f->gate_sub ? f->t_sub : f->t_commit) + f->gate_us;
    } else if (dcpf_wait_reply(f, 0, now_us) && dt < f->gate_us)
        l->n_early++;
    if (!l->held)
        l->n_first++;
    else if (l->st == DCPX_LS_PROVING && ++l->run_ok >= DCPX_LATCH_PROOF)
        l->st = DCPX_LS_PROVEN;
}

bool dcpx_latch_lost(struct dcpx_latch *l, struct dcpf *f, u64 now_us)
{
    if (!f->wait_posted || now_us - l->t_post < DCPF_STEP_TIMEOUT_US)
        return false;
    l->lost = true;
    l->n_lost++;
    latch_fail(l, f, DCPX_LW_LOST);
    dcpf_wait_lost(f);
    return true;
}

void dcpx_latch_poll(struct dcpx_latch *l, struct dcpf *f, u64 now_us)
{
    u32 to = f->n_gone_to;

    (void)dcpf_latch_poll(f, now_us);
    if (f->n_gone_to == to)
        return;
    l->n_miss++;
    if (++l->run_miss >= DCPX_LATCH_MISS)
        latch_fail(l, f, DCPX_LW_MISS);
}

const char *dcpx_latch_mode_name(u32 mode)
{
    static const char *const n[] = {"off", "ask", "done"};

    return mode < sizeof n / sizeof n[0] ? n[mode] : "?";
}

const char *dcpx_latch_state_name(u32 st)
{
    static const char *const n[] = {"proving", "proven", "failed"};

    return st < sizeof n / sizeof n[0] ? n[st] : "?";
}

const char *dcpx_latch_why_name(u32 why)
{
    static const char *const n[] = {"none", "unknown-answer", "lost-reply", "no-swap-id", "never-gone", "post-refused"};

    return why < sizeof n / sizeof n[0] ? n[why] : "?";
}

u32 dcpx_svc_ev_word(const struct dcpx_svc_view *v)
{
    return dcpx_svc_state(v) | (v->mm_stage & 0xff) << 8 | (u32)v->dead << 16 | (u32)v->flip_ok << 17 | (u32)v->home << 18 | (u32)v->linked << 19;
}

/* ---- 7. read-only gate ---- */

#define PS_ACTUAL_OK(w) ((((w) >> 4) & 0xfu) == 0xfu)
#define ASC_RUN         0x10u
#define DART_SID23_EN   (1u << 23)
#define TTBR_VALID      1u

u32 dcpx_gate_check(const struct dcpx_gate_in *g)
{
    if (!g->read_ok || (g->ps_sys == ~0u && g->ps_fe == ~0u && g->cpu_control == ~0u))
        return DCPX_GATE_READ;
    if (!PS_ACTUAL_OK(g->ps_sys) || !PS_ACTUAL_OK(g->ps_fe))
        return DCPX_GATE_PS;
    if (!(g->cpu_control & ASC_RUN))
        return DCPX_GATE_RUN;
    if ((g->protect_dcp & 0xffu) != 0xffu)
        return DCPX_GATE_PROTECT;
    if (!(g->en_dcp & DART_SID23_EN) || !(g->ttbr_dcp23 & TTBR_VALID) || !(g->ttbr_disp0 & TTBR_VALID))
        return DCPX_GATE_TTBR;
    return DCPX_GATE_OK;
}

const char *dcpx_gate_name(u32 why)
{
    static const char *const n[] = {"ok", "read", "ps", "run", "protect", "ttbr"};

    return why < sizeof n / sizeof n[0] ? n[why] : "?";
}
