// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <string.h>
#include "input_ring.h"
#include "dbg/dbg_util.h"

#ifdef DBG_HOST
#define PUBLISH_BARRIER() __atomic_thread_fence(__ATOMIC_RELEASE)
#define FULL_BARRIER() __atomic_thread_fence(__ATOMIC_SEQ_CST)
#else
#define PUBLISH_BARRIER() __asm__ volatile("dmb ishst" ::: "memory")
#define FULL_BARRIER() __asm__ volatile("dmb ish" ::: "memory")
#endif

void input_status_init(struct input_status *s, u32 mtfw, u32 mtfw_len, u32 mtfw_crc32)
{
    struct input_touch_stats *t = &s->ext.touch;

    memset(s, 0, sizeof(*s));
    s->magic = INPUT_STATUS_MAGIC;
    s->version = INPUT_STATUS_VERSION;
    s->cpu = -1;
    s->state = INPUT_STATE_OFF;
    s->load = INPUT_LOAD_PENDING;
    s->mtfw = (u8)mtfw;
    s->mtfw_len = mtfw_len;
    s->mtfw_crc32 = mtfw_crc32;
    t->x_min = t->y_min = 0x7fff;
    t->x_max = t->y_max = -0x8000;
    memset(t->hdr_min, 0xff, sizeof(t->hdr_min));
    memset(t->fin_min, 0xff, sizeof(t->fin_min));
}

static u16 rd16(const u8 *p)
{
    return p[0] | (u16)p[1] << 8;
}

/* One report into a ring slot, under the seqlock: seq 0, the bytes, then seq (the caller bumps the head). aux goes to the
 * first four bytes of the header's reserved area (0 for the report rings). */
static void slot_put(struct input_rec_hdr *h, u8 *data, u32 cap, u32 seq, u32 iface, const u8 *body, u32 len, u32 t_ms,
                     u32 aux)
{
    u32 n = len < cap ? len : cap;

    /* seqlock: the slot reads seq 0 before any of its bytes change */
    __atomic_store_n(&h->seq, 0, __ATOMIC_RELAXED);
    PUBLISH_BARRIER();
    memset(&h->t_ms, 0, sizeof(*h) - sizeof(h->seq));
    h->t_ms = t_ms;
    h->iface = (u8)iface;
    h->flags = len > cap ? INPUT_REC_TRUNC : 0;
    h->len = (u16)n;
    h->report_len = (u16)len;
    memcpy(h->rsvd, &aux, sizeof(aux));
    memcpy(data, body, n);
    memset(data + n, 0, cap - n);
    PUBLISH_BARRIER();
    h->seq = seq;
}

/* A whole touch record copied into another slot (transition log, snapshot), same seqlock. */
static void trec_copy(struct input_touch_rec *dst, const struct input_touch_rec *src, u32 seq)
{
    __atomic_store_n(&dst->h.seq, 0, __ATOMIC_RELAXED);
    PUBLISH_BARRIER();
    memcpy(&dst->h.t_ms, &src->h.t_ms, sizeof(src->h) - sizeof(src->h.seq));
    memcpy(dst->data, src->data, sizeof(dst->data));
    PUBLISH_BARRIER();
    dst->h.seq = seq;
}

static bool bytes_eq(const u8 *a, const u8 *b, u32 n)
{
    for (u32 i = 0; i < n; i++)
        if (a[i] != b[i])
            return false;
    return true;
}

/* A frame no ring stores: new ones are appended, a repeat of a live entry only counts. */
static void other_log(struct input_ext *e, u32 iface, const u8 *p, u32 size, u32 t_ms)
{
    u64 head = e->other_head;
    u8 key[INPUT_OTHER_DATA];
    u32 n = size < INPUT_OTHER_DATA ? size : INPUT_OTHER_DATA;
    struct input_other_rec *r;

    memset(key, 0, sizeof(key));
    memcpy(key, p, n);
    for (u64 idx = head > INPUT_OTHER_SLOTS ? head - INPUT_OTHER_SLOTS : 0; idx < head; idx++) {
        r = &e->other[idx % INPUT_OTHER_SLOTS];
        if (r->iface == iface && r->size == (u16)size && bytes_eq(r->data, key, sizeof(key))) {
            u32 seq = r->seq;

            __atomic_store_n(&r->seq, 0, __ATOMIC_RELAXED);
            PUBLISH_BARRIER();
            r->count++;
            r->t_last = t_ms;
            PUBLISH_BARRIER();
            r->seq = seq;
            return;
        }
    }
    r = &e->other[head % INPUT_OTHER_SLOTS];
    __atomic_store_n(&r->seq, 0, __ATOMIC_RELAXED);
    PUBLISH_BARRIER();
    r->t_first = r->t_last = t_ms;
    r->count = 1;
    r->iface = (u8)iface;
    r->rsvd0 = 0;
    r->flags = size >= 4 ? rd16(p) : 0;
    r->len = size >= 4 ? rd16(p + 2) : 0;
    r->size = (u16)size;
    memcpy(r->data, key, sizeof(key));
    PUBLISH_BARRIER();
    r->seq = (u32)(head + 1);
    FULL_BARRIER();
    e->other_head = head + 1;
}

/* Distinct keyboard, STM and actuator reports, in the order they first appeared. A report longer than the slot is
 * compared by length and the crc32 of the whole report (kept in the header's reserved bytes), not by the stored prefix. */
static void keylog_put(struct input_ext *e, u32 iface, const u8 *body, u32 len, u32 t_ms)
{
    u64 head = e->keylog_head;
    u32 n = len < INPUT_KEY_DATA ? len : INPUT_KEY_DATA;
    u32 crc = len > INPUT_KEY_DATA ? dbg_crc32(0, body, len) : 0;
    struct input_key_rec *r;

    for (u64 idx = head > INPUT_KEYLOG_SLOTS ? head - INPUT_KEYLOG_SLOTS : 0; idx < head; idx++) {
        r = &e->keylog[idx % INPUT_KEYLOG_SLOTS];
        if (r->h.iface == iface && r->h.report_len == len && bytes_eq(r->data, body, n) &&
            bytes_eq(r->h.rsvd, (const u8 *)&crc, sizeof(crc)))
            return;
    }
    r = &e->keylog[head % INPUT_KEYLOG_SLOTS];
    slot_put(&r->h, r->data, INPUT_KEY_DATA, (u32)(head + 1), iface, body, len, t_ms, crc);
    FULL_BARRIER();
    e->keylog_head = head + 1;
}

static void key_stats(struct input_key_stats *k, const u8 *d, u32 len)
{
    if (len < 9 || d[0] != 1)
        return;
    for (u32 i = 3; i < 9; i++)
        if (d[i])
            k->usage_seen[d[i] >> 3] |= (u8)(1u << (d[i] & 7));
    k->mods_or |= d[1];
    if (len >= 10)
        k->vendor_or |= d[9];
}

/* Ranges, histogram, byte ranges, extreme snapshots and transitions of one touch report; rec is its ring slot. */
static void touch_evidence(struct input_ext *e, const struct input_touch_rec *rec, const u8 *d, u32 len)
{
    struct input_touch_stats *t = &e->touch;
    u32 fc, nf, snaps = 0;

    if (len < INPUT_TOUCH_HDR || d[0] != 0x75) {
        t->frames_other++;
        return;
    }
    t->frames75++;
    fc = d[22];
    t->n_hist[fc < INPUT_N_HIST - 1 ? fc : INPUT_N_HIST - 1]++;
    if (fc > t->n_max) {
        t->n_max = (u8)fc;
        snaps |= 1u << INPUT_SNAP_NMAX;
    }
    for (u32 i = 0; i < INPUT_TOUCH_HDR; i++) {
        if (d[i] < t->hdr_min[i])
            t->hdr_min[i] = d[i];
        if (d[i] > t->hdr_max[i])
            t->hdr_max[i] = d[i];
    }
    nf = (len - INPUT_TOUCH_HDR) / INPUT_TOUCH_FINGER; /* from the whole report, not the stored prefix */
    if (fc < nf)
        nf = fc;
    for (u32 i = 0; i < nf; i++) {
        const u8 *f = d + INPUT_TOUCH_HDR + INPUT_TOUCH_FINGER * i;
        s16 x = (s16)rd16(f + 4), y = (s16)rd16(f + 6);
        u16 m = rd16(f + 18), pr = rd16(f + 26);

        for (u32 j = 0; j < INPUT_TOUCH_FINGER; j++) {
            if (f[j] < t->fin_min[j])
                t->fin_min[j] = f[j];
            if (f[j] > t->fin_max[j])
                t->fin_max[j] = f[j];
        }
        if (x < t->x_min) {
            t->x_min = x;
            snaps |= 1u << INPUT_SNAP_XMIN;
        }
        if (x > t->x_max) {
            t->x_max = x;
            snaps |= 1u << INPUT_SNAP_XMAX;
        }
        if (y < t->y_min) {
            t->y_min = y;
            snaps |= 1u << INPUT_SNAP_YMIN;
        }
        if (y > t->y_max) {
            t->y_max = y;
            snaps |= 1u << INPUT_SNAP_YMAX;
        }
        if (m > t->m_max)
            t->m_max = m;
        if (pr > t->p_max) {
            t->p_max = pr;
            snaps |= 1u << INPUT_SNAP_PMAX;
        }
    }
    for (u32 k = 0; k < INPUT_SNAPS; k++)
        if (snaps & 1u << k)
            trec_copy(&e->snap[k], rec, e->snap[k].h.seq + 1);
    if (fc != t->prev_n || d[23] != t->prev_b23) {
        u64 head = e->trans_head;

        trec_copy(&e->trans[head % INPUT_TRANS_SLOTS], rec, (u32)(head + 1));
        FULL_BARRIER();
        e->trans_head = head + 1;
    }
    t->prev_n = (u8)fc;
    t->prev_b23 = d[23];
}

static u32 capture(struct input_status *s, u32 iface, const u8 *p, u32 size, u32 t_ms)
{
    struct input_ext *e = &s->ext;
    struct input_ifc *ifc = &e->ifc[iface < INPUT_IFACES ? iface : INPUT_IFACES - 1];
    u32 flags = 0, len = 0;
    bool whole = false;

    if (size >= 8) {
        flags = p[0] | (u32)p[1] << 8;
        len = p[2] | (u32)p[3] << 8;
        whole = flags == 0 && 8 + len <= size;
    }
    if (!whole) {
        s->uncaptured++;
        ifc->other++;
        other_log(e, iface, p, size, t_ms);
        return INPUT_RING_NONE;
    }
    ifc->reports++;
    if (iface < 1 || iface > 4) {
        s->ignored++;
        other_log(e, iface, p, size, t_ms);
        return INPUT_RING_NONE;
    }
    if (iface == 1) {
        struct input_touch_rec *tr = &s->touch[s->touch_head % INPUT_TOUCH_SLOTS];

        slot_put(&tr->h, tr->data, INPUT_TOUCH_DATA, (u32)(s->touch_head + 1), iface, p + 8, len, t_ms, 0);
        FULL_BARRIER();
        s->touch_head++;
        touch_evidence(e, tr, p + 8, len);
        return INPUT_RING_TOUCH;
    } else {
        struct input_key_rec *kr = &s->key[s->key_head % INPUT_KEY_SLOTS];

        slot_put(&kr->h, kr->data, INPUT_KEY_DATA, (u32)(s->key_head + 1), iface, p + 8, len, t_ms, 0);
        FULL_BARRIER();
        s->key_head++;
        keylog_put(e, iface, p + 8, len, t_ms);
        if (iface == 2)
            key_stats(&e->keys, p + 8, len);
        return INPUT_RING_KEY;
    }
}

/* The counters of input_ext are plain words; stats_seq is odd around the update so the reader can tell a block it
 * copied mid-update (input_stats_stable). */
u32 input_capture(struct input_status *s, u32 iface, const u8 *p, u32 size, u32 t_ms)
{
    u32 seq = s->ext.stats_seq, ring;

    __atomic_store_n(&s->ext.stats_seq, seq + 1, __ATOMIC_RELAXED);
    PUBLISH_BARRIER();
    ring = capture(s, iface, p, size, t_ms);
    PUBLISH_BARRIER();
    __atomic_store_n(&s->ext.stats_seq, seq + 2, __ATOMIC_RELAXED);
    return ring;
}

u32 mtfw_verdict(const u8 *blob, u32 len, u32 want_crc32)
{
    if (len == 0)
        return MTFW_NONE;
    return dbg_crc32(0, blob, len) == want_crc32 ? MTFW_OK : MTFW_CORRUPT;
}

u32 input_settle_verdict(const struct mtp_snapshot *m, u32 elapsed_ms, u32 limit_ms)
{
    bool up = input_mtp_up(m);

    if (m->dstate == MTP_D_FAIL || m->dstate == MTP_D_HOLD)
        return INPUT_SETTLE_FAIL;
    if (up && (m->tp == MTP_TP_DONE || m->tp == MTP_TP_GIVEUP))
        return INPUT_SETTLE_DONE;
    if (elapsed_ms >= limit_ms)
        return m->dstate == MTP_D_RUN ? INPUT_SETTLE_DONE : INPUT_SETTLE_FAIL;
    return INPUT_SETTLE_WAIT;
}

u32 input_settle_loop(const struct input_settle_ops *ops, u32 t0, u32 limit_ms)
{
    struct mtp_snapshot m;

    for (;;) {
        u32 now = ops->poll(ops->ctx, &m);

        if (ops->service)
            ops->service(ops->ctx);
        if (input_settle_verdict(&m, now - t0, limit_ms) != INPUT_SETTLE_WAIT)
            return now - t0;
        ops->pause(ops->ctx);
    }
}

enum helper_act helper_next(u64 posted_func, u64 vcpu_boot_func)
{
    return posted_func && posted_func == vcpu_boot_func ? HELPER_BECOME_VCPU : HELPER_WORK;
}

int input_pick_cpu(int ncpus, int boot_idx, int dbg_idx, const bool *alive)
{
    int top = dbg_idx >= 0 && dbg_idx < ncpus ? dbg_idx : ncpus;

    for (int i = top - 1; i >= 0; i--)
        if (i != boot_idx && alive[i])
            return i;
    return -1;
}

u32 input_cmd_poll(struct input_status *s)
{
    u32 n = 0;

    while (s->cmd_tail < s->cmd_head) {
        struct input_cmd *c = &s->cmd[s->cmd_tail % INPUT_CMD_SLOTS];

        if (c->seq != (u32)(s->cmd_tail + 1))
            break;
        c->status = INPUT_CMD_UNSUPPORTED;
        s->cmd_unsupported++;
        PUBLISH_BARRIER();
        s->cmd_tail++;
        n++;
    }
    return n;
}

u32 input_key_copy(const struct input_key_rec *slot, u64 idx, struct input_key_rec *out)
{
    u32 before = __atomic_load_n(&slot->h.seq, __ATOMIC_RELAXED), after;

    if (before == 0)
        return INPUT_COPY_BUSY;
    if (before != (u32)(idx + 1))
        return INPUT_COPY_GONE;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    memcpy(out, slot, sizeof(*out));
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    after = __atomic_load_n(&slot->h.seq, __ATOMIC_RELAXED);
    if (input_rec_stable(before, after, idx))
        return INPUT_COPY_OK;
    return after == 0 ? INPUT_COPY_BUSY : INPUT_COPY_GONE;
}

u32 input_idle_verdict(u64 max_gap_ticks, u64 cntfrq)
{
    return max_gap_ticks <= cntfrq * INPUT_IDLE_LATE_US / 1000000 ? INPUT_IDLE_WFI : INPUT_IDLE_SPIN;
}

void input_svc_account(struct input_core_stats *c, u64 svc_ticks, u64 gap_ticks, u32 wakes)
{
    c->svc_calls++;
    c->svc_ticks_sum += svc_ticks;
    if (svc_ticks > c->svc_ticks_max)
        c->svc_ticks_max = svc_ticks;
    if (gap_ticks > c->gap_ticks_max)
        c->gap_ticks_max = gap_ticks;
    if (wakes > c->wake_max)
        c->wake_max = wakes;
}

void input_fault_record(struct input_status *s, u64 esr, u64 elr, u64 far)
{
    struct input_core_stats *c = &s->ext.core;

    c->fault_esr = esr;
    c->fault_elr = elr;
    c->fault_far = far;
    FULL_BARRIER(); /* the detail is visible before the count that announces it */
    c->fault_count++;
    s->state = INPUT_STATE_FAULTED;
    FULL_BARRIER();
}
