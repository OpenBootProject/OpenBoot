// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "agx_fwring.h"

/* DataMemoryBarrier(2,3) = dmb ish: after the write-index read (acquire side: the entry bytes are read only after the firmware's
 * publish is seen) and between the entry copy and the read-index store (the firmware may reuse the slot once it sees the read
 * index; the ack of fetchNextEntry is "copy, DMB, store" [PROVEN at byte level]).
 * clang/gcc __sync_synchronize on AArch64 is dmb ish, MSVC spells it __dmb(ISH) (same as agx_chan.c). */
#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
static void agx_fwring_dmb(void) { __dmb(_ARM64_BARRIER_ISH); }
#else
static void agx_fwring_dmb(void) { __sync_synchronize(); }
#endif

/* D 27.3 [PROVEN]: slot counts and accepted-type masks per ring kind, and the table-2 entries of each (headers e16..e19, records
 * e20, e21, e23, e24). Header-to-kind assignment of e18/e19 and the packing of the nine logs: INFERRED from the table order. */
#define T2_EVENT_HDR 16
#define T2_LOG_HDR 17
#define T2_TRACE_HDR 18
#define T2_STATS_HDR 19
#define T2_EVENT_REC 20
#define T2_LOG_REC 21
#define T2_TRACE_REC 23
#define T2_STATS_REC 24

#define EVENT_SLOTS 256u
#define EVENT_MASK 0x2a000ffd3ULL /* D 27.3 [PROVEN] */
#define LOG_SLOTS 256u
#define LOG_MASK 0x4ULL           /* type 2 only */
#define TRACE_SLOTS 512u
#define TRACE_MASK 0x20ULL        /* type 5 only */
#define STATS_SLOTS 256u
#define STATS_MASK 0x15fff0000ULL

#define HDR_BYTES 0x30u /* agx_chan_record: read @+0x00, cfi @+0x10, write @+0x20 */
#define HDR_READ 0u     /* dword index */
#define HDR_WRITE 8u    /* dword index of +0x20 */

static agx_status check_entry_size(unsigned e, uint32_t want)
{
    return agx_fwinit_t2[e].size == want ? AGX_OK : AGX_EIO;
}

static void ring_set(struct agx_fwring *r, const struct agx_fwinit *fw, unsigned hdr_e, uint32_t hdr_off, unsigned rec_e,
                     uint32_t rec_off, uint32_t slots, uint64_t mask)
{
    const uint8_t *base = (const uint8_t *)fw->res[AGX_FWRES_T2].va;

    r->hdr = (volatile uint32_t *)(base + fw->t2_off[hdr_e] + hdr_off);
    r->data = base + fw->t2_off[rec_e] + rec_off;
    r->slots = slots;
    r->mask = mask;
    r->stopped = 0;
    r->consumed = 0;
    r->proto_err = 0;
}

agx_status agx_fwring_bind(struct agx_fwring_set *s, const struct agx_fwinit *fw)
{
    return agx_fwring_bind_role(s, fw, 0);
}

agx_status agx_fwring_bind_role(struct agx_fwring_set *s, const struct agx_fwinit *fw, unsigned role)
{
    const unsigned o = role * 10u; /* table-2 entries 26..34 mirror 16..24 (same sizes, agx_fwinit_t2) */

    if (!s || !fw || !fw->res[AGX_FWRES_T2].va || role > 1)
        return AGX_EINVAL;
    for (size_t i = 0; i < sizeof(*s); i++)
        ((uint8_t *)s)[i] = 0;
    if (fw->role != 0 || (role == 1 && !fw->params.fw1_present))
        return AGX_EUNRESOLVED;
    if (check_entry_size(T2_EVENT_HDR + o, HDR_BYTES) != AGX_OK ||
        check_entry_size(T2_LOG_HDR + o, AGX_FWRING_LOGS * HDR_BYTES) != AGX_OK ||
        check_entry_size(T2_TRACE_HDR + o, HDR_BYTES) != AGX_OK ||
        check_entry_size(T2_STATS_HDR + o, HDR_BYTES) != AGX_OK ||
        check_entry_size(T2_EVENT_REC + o, EVENT_SLOTS * AGX_FWRING_ENTRY) != AGX_OK ||
        check_entry_size(T2_LOG_REC + o, AGX_FWRING_LOGS * LOG_SLOTS * AGX_FWRING_ENTRY) != AGX_OK ||
        check_entry_size(T2_TRACE_REC + o, TRACE_SLOTS * AGX_FWRING_ENTRY) != AGX_OK ||
        check_entry_size(T2_STATS_REC + o, STATS_SLOTS * AGX_FWRING_ENTRY) != AGX_OK)
        return AGX_EIO;
    ring_set(&s->ring[AGX_FWR_EVENT], fw, T2_EVENT_HDR + o, 0, T2_EVENT_REC + o, 0, EVENT_SLOTS, EVENT_MASK);
    ring_set(&s->ring[AGX_FWR_TRACE], fw, T2_TRACE_HDR + o, 0, T2_TRACE_REC + o, 0, TRACE_SLOTS, TRACE_MASK);
    ring_set(&s->ring[AGX_FWR_STATS], fw, T2_STATS_HDR + o, 0, T2_STATS_REC + o, 0, STATS_SLOTS, STATS_MASK);
    for (unsigned i = 0; i < AGX_FWRING_LOGS; i++)
        ring_set(&s->ring[AGX_FWR_LOG0 + i], fw, T2_LOG_HDR + o, i * HDR_BYTES, T2_LOG_REC + o, i * LOG_SLOTS * AGX_FWRING_ENTRY,
                 LOG_SLOTS, LOG_MASK);
    s->role = (uint8_t)role;
    s->bound = 1;
    return AGX_OK;
}

static void log_entry(agx_os *os, unsigned kind, const char *why, const uint32_t e[AGX_FWRING_DWORDS])
{
    agx_log(os, "agx_fwring: ring %u stopped (%s): %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x\n",
            kind, why, e[0], e[1], e[2], e[3], e[4], e[5], e[6], e[7], e[8], e[9], e[10], e[11], e[12], e[13], e[14], e[15], e[16],
            e[17]);
}

/* an accepted entry this driver only counts: the first AGX_FWR_OTHER_LOGGED of a bind are logged as dwords (bring-up evidence) */
static void note_other(struct agx_fwring_set *s, agx_os *os, unsigned kind, const uint32_t e[AGX_FWRING_DWORDS])
{
    const _Bool loggable = s->other++ < AGX_FWR_OTHER_LOGGED;

    if (loggable && s->quiet)
        s->muted++;
    else if (loggable)
        agx_log(os, "agx_fwring: role %u ring %u entry: %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x\n",
                (unsigned)s->role, kind, e[0], e[1], e[2], e[3], e[4], e[5], e[6], e[7], e[8], e[9], e[10], e[11], e[12], e[13], e[14],
                e[15], e[16], e[17]);
}

/* protocol error on an entry that was read: the ring stops, the entry stays unacked in the ring as evidence */
static void stop_entry(struct agx_fwring_set *s, struct agx_fwring *r, agx_os *os, unsigned kind, const char *why, const uint32_t e[AGX_FWRING_DWORDS])
{
    r->stopped = 1;
    r->proto_err++;
    if (s->quiet) {
        s->muted++;
        s->muted_stop_kind = kind;
        s->muted_stop_why = why;
        for (unsigned i = 0; i < AGX_FWRING_DWORDS; i++)
            s->muted_stop[i] = e[i];
        return;
    }
    log_entry(os, kind, why, e);
}

/* types whose reply the kext sends as a devctl this driver does not send (VR2 Q4, AGX_FWR_TYPE_*) */
static _Bool reply_owed_type(uint32_t t)
{
    return t == AGX_FWR_TYPE_MEM_REQ || t == AGX_FWR_TYPE_CHAN_ERR || t == AGX_FWR_TYPE_UMA_REQ || t == AGX_FWR_TYPE_RT_DONE;
}

static void note_reply_owed(struct agx_fwring_set *s, agx_os *os, uint32_t type)
{
    s->replies_owed++;
    if (s->quiet) {
        s->muted++;
        return;
    }
    if (!(s->owed_logged & (1u << type))) {
        s->owed_logged |= 1u << type;
        agx_log(os, "agx_fwring: event type %u owes a devctl reply that is not sent (UNRESOLVED)\n", (unsigned)type);
    }
}

/* the dispatch of one accepted event-ring entry, after the ack */
static void dispatch_event(struct agx_fwring_set *s, agx_os *os, const uint32_t e[AGX_FWRING_DWORDS])
{
    if (e[0] < 64)
        s->ev_type_n[e[0]]++;
    if (s->restart_latched && (e[0] == AGX_FWR_TYPE_MEM_REQ || e[0] == AGX_FWR_TYPE_UMA_REQ)) {
        s->dropped_after_restart++; /* the kext drops them after a type 4, so no reply is owed either */
        return;
    }
    if (reply_owed_type(e[0]))
        note_reply_owed(s, os, e[0]);
    switch (e[0]) {
    case AGX_FWR_TYPE_STAMPS: /* n was checked before the ack; the packed items (indices 0..63) are never read, G-3 sec 2 */
        for (unsigned k = 0; k < AGX_FWR_STAMP_DWORDS; k++)
            s->stamps[k] |= e[1 + k];
        break;
    case AGX_FWR_TYPE_FAULT:
        s->faults++;
        s->t4_ticks = agx_now_ticks(os);
        for (unsigned i = 0; i < AGX_FWRING_DWORDS; i++)
            s->last_fault[i] = e[i];
        s->last_restart.fw_qword = (uint64_t)e[1] | ((uint64_t)e[2] << 32);
        s->last_restart.stamp_idx = e[3];
        s->restart_latched = 1;
        break;
    case AGX_FWR_TYPE_MEM_REQ:
        for (unsigned i = 0; i < AGX_FWRING_DWORDS; i++)
            s->memreq_q[s->memreqs % AGX_FWR_MEMREQ_Q][i] = e[i];
        s->memreqs++;
        for (unsigned i = 0; i < AGX_FWRING_DWORDS; i++)
            s->memreq[i] = e[i];
        note_other(s, os, AGX_FWR_EVENT, e); /* still counted in `other` as before */
        break;
    case AGX_FWR_TYPE_CHAN_ERR: /* K and arg2 were bounds-checked before the ack */
        s->chan_errors++;
        s->last_chan_err.kind = e[1];
        s->last_chan_err.arg2 = e[2];
        s->last_chan_err.stamp_idx = e[3];
        s->last_chan_err.stamp_val = e[4];
        break;
    default:
        note_other(s, os, AGX_FWR_EVENT, e);
        break;
    }
}

static unsigned drain_ring(struct agx_fwring_set *s, unsigned kind, agx_os *os)
{
    struct agx_fwring *r = &s->ring[kind];
    unsigned done = 0;

    if (r->stopped || !r->hdr || !r->data)
        return 0;
    for (uint32_t n = 0; n < r->slots; n++) {
        uint32_t rd = r->hdr[HDR_READ], wr = r->hdr[HDR_WRITE], e[AGX_FWRING_DWORDS];
        const volatile uint32_t *src;

        if (rd >= r->slots || wr >= r->slots) {
            r->stopped = 1;
            r->proto_err++;
            if (s->quiet)
                s->muted++;
            else
            agx_log(os, "agx_fwring: ring %u stopped (index beyond slots): read %u write %u slots %u\n", kind, (unsigned)rd,
                    (unsigned)wr, r->slots);
            break;
        }
        if (rd == wr)
            break;
        agx_fwring_dmb(); /* the firmware published the entry before the write index */
        src = (const volatile uint32_t *)(r->data + (size_t)rd * AGX_FWRING_ENTRY);
        for (unsigned i = 0; i < AGX_FWRING_DWORDS; i++)
            e[i] = src[i];
        if (e[0] >= 64 || !((r->mask >> e[0]) & 1u)) {
            stop_entry(s, r, os, kind, "type outside mask", e);
            break;
        }
        if (kind == AGX_FWR_EVENT && e[0] == AGX_FWR_TYPE_STAMPS && (e[5] & 0xffffu) > AGX_FWR_STAMP_MAX_ITEMS) {
            stop_entry(s, r, os, kind, "type 1 with more than 5 items", e);
            break;
        }
        if (kind == AGX_FWR_EVENT && e[0] == AGX_FWR_TYPE_CHAN_ERR &&
            (e[1] >= AGX_FWR_CHAN_ERR_KINDS || e[2] >= AGX_FWR_CHAN_ERR_ARG2)) {
            stop_entry(s, r, os, kind, "type 7 with K or arg2 out of range", e); /* the kext panics here: VR2 Q4 drain:292 [PROVEN] */
            break;
        }
        /* ack: the copy is done, dmb ish, then the u32 store of the new read index */
        agx_fwring_dmb();
        r->hdr[HDR_READ] = (rd + 1u) % r->slots;
        /* Ruling D-3: coherence is UNRESOLVED (X-05); every CPU store into firmware-read memory is cleaned */
        agx_dcache_clean(os, (const void *)&r->hdr[HDR_READ], sizeof(uint32_t));
        r->consumed++;
        done++;
        if (kind == AGX_FWR_EVENT)
            dispatch_event(s, os, e);
        else if (kind == AGX_FWR_STATS && e[0] == AGX_FWR_STAT_PERF)
            agx_fwr_gpuph_add(&s->gpuph, e);
        else
            note_other(s, os, kind, e);
    }
    return done;
}

unsigned agx_fwring_drain(struct agx_fwring_set *s, agx_os *os)
{
    unsigned total = 0;

    if (!s || !os || !s->bound)
        return 0;
    for (unsigned k = 0; k < AGX_FWR_COUNT; k++)
        total += drain_ring(s, k, os);
    return total;
}

unsigned agx_fwring_drain_quiet(struct agx_fwring_set *s, agx_os *os)
{
    unsigned n;

    if (!s)
        return 0;
    s->quiet = 1;
    n = agx_fwring_drain(s, os);
    s->quiet = 0;
    return n;
}

unsigned agx_fwring_peek_type(const struct agx_fwring_set *s, unsigned kind, uint32_t from, uint32_t to, uint32_t type, _Bool *bad)
{
    const struct agx_fwring *r;
    unsigned n = 0;

    if (bad)
        *bad = 0;
    if (!s || kind >= AGX_FWR_COUNT || !s->ring[kind].data) {
        if (bad)
            *bad = 1;
        return 0;
    }
    r = &s->ring[kind];
    if (from >= r->slots || to >= r->slots) {
        if (bad)
            *bad = 1;
        return 0;
    }
    for (uint32_t i = from; i != to; i = (i + 1u) % r->slots)
        n += ((const volatile uint32_t *)(r->data + (size_t)i * AGX_FWRING_ENTRY))[0] == type;
    return n;
}

const volatile uint32_t *agx_fwring_write_word(const struct agx_fwring_set *s, unsigned kind)
{
    return s && s->bound && kind < AGX_FWR_COUNT && s->ring[kind].hdr ? &s->ring[kind].hdr[HDR_WRITE] : NULL;
}

const volatile uint32_t *agx_fwring_read_word(const struct agx_fwring_set *s, unsigned kind)
{
    return s && s->bound && kind < AGX_FWR_COUNT && s->ring[kind].hdr ? &s->ring[kind].hdr[HDR_READ] : NULL;
}

void agx_fwring_take_stamps(struct agx_fwring_set *s, uint32_t out[4])
{
    for (unsigned k = 0; k < AGX_FWR_STAMP_DWORDS; k++) {
        out[k] = s ? s->stamps[k] : 0;
        if (s)
            s->stamps[k] = 0;
    }
}

_Bool agx_fwring_ready(const struct agx_fwring_set *s)
{
    if (!s || !s->bound)
        return 0;
    for (unsigned k = 0; k < AGX_FWR_COUNT; k++)
        if (s->ring[k].stopped)
            return 0;
    return 1;
}

/* ---- AU3-4: recovery packet and GPU MMU fault record (VR3 Q6, see agx_fwring.h) ---- */

static uint32_t e730_u32(const uint8_t *b, uint32_t off)
{
    return (uint32_t)b[off] | (uint32_t)b[off + 1] << 8 | (uint32_t)b[off + 2] << 16 | (uint32_t)b[off + 3] << 24; /* little endian */
}

static uint64_t e730_u64(const uint8_t *b, uint32_t off)
{
    return (uint64_t)e730_u32(b, off) | (uint64_t)e730_u32(b, off + 4) << 32;
}

void agx_fwr_recovery_decode(const void *e730, struct agx_fwr_recovery *out)
{
    const uint8_t *b = e730;
    /* event 4 kind -> restart class (K drain case 4 + restartWorkQueue, rt-fw-prep-report.md): kind 1 leaves the class unwritten, so it stays 1 (timestamp timeout);
     * 2 -> 4, 3 -> 5, 4 -> 6, 5 -> 7 (DSF pause timeout, restart_reason 12), 6 -> 8 (sleep forced idle timeout, restart_reason 13), others -> 2  [analysis_proven] */
    static const uint8_t cls[7] = { 2, 1, 4, 5, 6, 7, 8 };

    if (!e730 || !out)
        return;
    out->flag = e730_u32(b, AGX_E730_RCV_FLAG);
    out->a8 = e730_u32(b, AGX_E730_RCV_A8);
    out->kind = e730_u32(b, AGX_E730_RCV_KIND);
    out->kind_class = out->kind <= 6 ? cls[out->kind] : 2;
    out->select_src = e730_u64(b, AGX_E730_RCV_SELECT);
    out->b8 = e730_u64(b, AGX_E730_RCV_B8);
}

uint64_t agx_fwr_fault_select(uint64_t v)
{
    return ((v >> 2) & 0xfu) | ((v & 3u) << 18);
}

bool agx_mmu_fault_decode(uint64_t status, uint64_t addr_word, struct agx_mmu_fault *out)
{
    /* faultStringList <kext address>, index clamped to 5  [PROVEN] */
    static const char *const reasons[6] = { "Page Invalid", "AF fault", "Write Only", "Read Only", "No Access", "<invalid>" };
    uint32_t s = (uint32_t)status;
    unsigned reason = (s >> 1) & 7u;

    if (!(s & 1u))
        return false;
    if (!out)
        return true;
    out->valid = true;
    out->reason = (uint8_t)reason;
    out->reason_str = reasons[reason < 5 ? reason : 5];
    out->is_read = (uint8_t)((s >> 4) & 1u);
    out->level = (uint8_t)((s >> 7) & 3u);
    out->requestor = (uint8_t)((s >> 9) & 0xffu);
    out->f22_17 = (uint8_t)((s >> 17) & 0x3fu);
    out->sideband = (uint8_t)((s >> 23) & 0x7fu);
    out->addr = (addr_word & 0x3ffffffffffULL) << 6; /* ubfiz x8,x8,#6,#42 */
    return true;
}

agx_status agx_mmu_fault_read(agx_dev *dev, uint64_t select_src, uint64_t *status, uint64_t *addr_word)
{
    if (!dev || !dev->os || !status || !addr_word)
        return AGX_EINVAL;
    agx_wr64(dev->os, dev->gfx_base + AGX_GFX_OFF_MMU_FAULT_SEL, agx_fwr_fault_select(select_src));
    *addr_word = agx_rd64(dev->os, dev->gfx_base + AGX_GFX_OFF_MMU_FAULT_ADDR);
    *status = agx_rd64(dev->os, dev->gfx_base + AGX_GFX_OFF_MMU_FAULT_STAT);
    return AGX_OK;
}

/* ---- gate 23 (rt-fw-prep-report.md): replies and the GPUPH residency of statistics type 0x19 ---- */

static void put32(uint8_t *b, unsigned o, uint32_t v)
{
    for (unsigned i = 0; i < 4; i++)
        b[o + i] = (uint8_t)(v >> (8 * i));
}

void agx_fwr_chan_err_reply(const uint32_t e[AGX_FWRING_DWORDS], uint64_t chan_fw_va, uint8_t payload[60])
{
    for (unsigned i = 0; i < 60; i++)
        payload[i] = 0;
    put32(payload, 0, e[2]);
    put32(payload, 4, (uint32_t)chan_fw_va);
    put32(payload, 8, (uint32_t)(chan_fw_va >> 32));
    put32(payload, 12, e[4]);
}

void agx_fwr_rt_done_reply(const uint32_t e[AGX_FWRING_DWORDS], uint8_t payload[60])
{
    for (unsigned i = 0; i < 60; i++)
        payload[i] = 0;
    put32(payload, 0, e[1]);
}

void agx_fwr_gpuph_add(struct agx_fwr_gpuph *g, const uint32_t e[AGX_FWRING_DWORDS])
{
    const uint64_t ts = (uint64_t)e[1] | (uint64_t)e[2] << 32;
    const uint32_t st = e[8], pct = e[16] > 100u ? 100u : e[16];

    if (!g || e[0] != AGX_FWR_STAT_PERF)
        return;
    if (st >= AGX_FWR_GPUPH_STATES) {
        g->bad++;
        return;
    }
    if (g->n && ts >= g->prev_ts) { /* the kext books pct % of the interval to map_c0[prev] (OFF by default) and the rest to map_80[prev] (identity) */
        const uint64_t d = ts - g->prev_ts, off = d * pct / 100u;

        g->ticks[0] += off;
        g->ticks[g->prev] += d - off;
    }
    if (!g->n || st != g->prev)
        g->enter[st]++;
    g->prev = (uint8_t)st;
    g->prev_ts = ts;
    g->n++;
}

const uint32_t *agx_fwring_memreq_nth(const struct agx_fwring_set *s, uint32_t n)
{
    if (!s || n == 0 || n > s->memreqs || s->memreqs - n >= AGX_FWR_MEMREQ_Q)
        return NULL;
    return s->memreq_q[(n - 1) % AGX_FWR_MEMREQ_Q];
}
