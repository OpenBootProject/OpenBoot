// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "agx_submit.h"

/* M-1: `pending` is the publication flag of struct agx_submit. Store side: every other field first, then a release; load side: acquire,
 * then the other fields. dmb ish both ways (same barrier as agx_chan.c); the flag itself is accessed through a volatile lvalue. */
#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
static void agx_submit_dmb(void) { __dmb(_ARM64_BARRIER_ISH); }
#else
#ifdef AGX_HOST_TEST
void (*agx_submit_host_dmb_hook)(void); /* host tests only (final-review-5 L-4): observes where each barrier sits relative to the fence stores */
#endif
static void agx_submit_dmb(void)
{
    __sync_synchronize();
#ifdef AGX_HOST_TEST
    if (agx_submit_host_dmb_hook)
        agx_submit_host_dmb_hook();
#endif
}
#endif
static void agx_submit_store_pending(struct agx_submit *s, _Bool v)
{
    agx_submit_dmb(); /* release: all earlier stores are visible before the flag */
    *(volatile _Bool *)&s->pending = v;
}
static _Bool agx_submit_load_pending(struct agx_submit *s)
{
    _Bool v = *(volatile _Bool *)&s->pending;
    agx_submit_dmb(); /* acquire: later loads do not move above the flag load */
    return v;
}

_Bool agx_devctl_counted(uint32_t opcode)
{
    if (opcode >= 0x40)
        return 1;
    return !((AGX_DEVCTL_UNCOUNTED_MASK >> opcode) & 1);
}

_Bool agx_devctl_pwr_asserted(uint32_t opcode)
{
    return opcode < 0x40 && ((AGX_DEVCTL_PWR_ASSERT_MASK >> opcode) & 1);
}

uint32_t agx_devctl_pwr_cookie_bump(void *cfg)
{
    volatile uint8_t *c = (volatile uint8_t *)cfg + AGX_FWCFG_PWR_COOKIE;
    uint32_t v = (uint32_t)c[0] | (uint32_t)c[1] << 8 | (uint32_t)c[2] << 16 | (uint32_t)c[3] << 24;

    v++;
    for (unsigned i = 0; i < 4; i++)
        c[i] = (uint8_t)(v >> (8 * i));
    agx_submit_dmb();
    return v;
}

/* design D-16: {0x1b} only, and (AU1-7) only an opcode the firmware does not count into e718, so the power-assert cookie is never needed. */
_Bool agx_submit_devctl_allowed(uint32_t opcode)
{
    return opcode == AGX_DC_QUERY_SFE_THM_COUNT && !agx_devctl_counted(opcode);
}

agx_status agx_submit_devctl(agx_dev *dev, struct agx_submit *s, uint32_t opcode, const uint8_t payload[60], uint64_t *fence)
{
    struct agx_chans *chans;
    struct agx_chan_ring *r;
    agx_devctl_entry e;
    agx_status st;
    uint32_t slot;

    if (!dev || !dev->os || !s)
        return AGX_EINVAL;
    if (!agx_submit_devctl_allowed(opcode))
        return AGX_EINVAL; /* ring untouched */
    chans = dev->chans;
    if (!chans || !chans->ring[AGX_CHAN_RING_DEVCTL(0)].hdr || !chans->ring[AGX_CHAN_RING_DEVCTL(0)].entries)
        return AGX_EINVAL;
    if (agx_submit_load_pending(s))
        return AGX_EAGAIN;
    /* the same gates agx_chan_kick applies, checked before the push: a refused kick after the push cannot be undone */
    if (!chans->submission_enabled)
        return AGX_EINVAL; /* [PROVEN]: kickFirmware panics when submission is disabled */
    if (!chans->send_kick) {
        agx_log(dev->os, "agx_submit: no kick sender installed (role slot +0x8a8, endpoint 0x21)\n");
        return AGX_EUNRESOLVED;
    }

    e.opcode = opcode;
    for (unsigned i = 0; i < sizeof(e.payload); i++)
        e.payload[i] = payload ? payload[i] : 0;
    r = &chans->ring[AGX_CHAN_RING_DEVCTL(0)]; /* every allowlisted opcode is role 0 (0x1b is not in the role-1 list) */
    slot = r->hdr->write & 0xff;
    st = agx_chan_push_devctl(chans, &e);
    if (st != AGX_OK)
        return st; /* AGX_EIO: ring full, nothing written */
    /* T15 review carry: ring_push stores with dmb only. Clean the entry, then the write index (Ruling D-3; coherence UNRESOLVED, X-05),
     * both before the kick that makes the firmware read them. */
    agx_dcache_clean(dev->os, r->entries + (size_t)slot * r->entry_size, r->entry_size);
    agx_dcache_clean(dev->os, (const void *)&r->hdr->write, sizeof(r->hdr->write));
    /* M-1: target, fence_submitted and *fence first, `pending` last with release order (a concurrent poll that sees pending == 1 sees the new target) */
    s->target = (uint8_t)(r->hdr->write & 0xff);
    s->fence_submitted++;
    if (fence)
        *fence = s->fence_submitted;
    agx_submit_store_pending(s, 1);
    return agx_chan_kick(dev, AGX_CHAN_RING_DEVCTL(0));
}

agx_status agx_submit_poll(agx_dev *dev, struct agx_submit *s)
{
    struct agx_chans *chans;
    uint32_t rd;

    if (!dev || !s)
        return AGX_EINVAL;
    if (!agx_submit_load_pending(s)) /* acquire, before target and the read index */
        return AGX_OK;
    chans = dev->chans;
    if (!chans || !chans->ring[AGX_CHAN_RING_DEVCTL(0)].hdr)
        return AGX_EINVAL;
    /* D 18.5 [PROVEN loop condition]: done when the ring's read index equals the submitted index. The whole dword is compared: a value
     * that is not a u8 index (a half-written or corrupt word) never completes a request. A firmware resync (consumer := tail, G-2 3.5)
     * gives the same value for a single request. The read assumes CPU-visible firmware stores (header comment, X-05). */
    rd = *(volatile uint32_t *)&chans->ring[AGX_CHAN_RING_DEVCTL(0)].hdr->read;
    if (rd != s->target)
        return AGX_EAGAIN;
    s->fence_completed = s->fence_submitted; /* before pending is cleared, release order */
    agx_submit_store_pending(s, 0);
    return AGX_OK;
}

agx_status agx_submit_wait(agx_dev *dev, struct agx_submit *s, uint32_t timeout_us)
{
    uint64_t waited = 0; /* 64-bit: a 32-bit sum wrapped for timeout_us >= 0xfffffffb and never gave up (T16 review L-1) */
    agx_status st;

    if (!dev || !dev->os || !s)
        return AGX_EINVAL;
    for (;;) {
        st = agx_submit_poll(dev, s);
        if (st != AGX_EAGAIN)
            return st;
        if (waited >= timeout_us)
            break;
        agx_udelay(dev->os, AGX_SUBMIT_POLL_STEP_US);
        waited += AGX_SUBMIT_POLL_STEP_US;
    }
    s->timeouts++;
    agx_log(dev->os, "agx_submit: devctl fence %llu not complete after %u us (read index != %u)\n",
            (unsigned long long)s->fence_submitted, (unsigned)timeout_us, (unsigned)s->target);
    return AGX_ETIMEDOUT;
}

uint64_t agx_submit_fence(const struct agx_submit *s)
{
    return s ? s->fence_completed : 0;
}

static _Bool agx_fence_after(uint32_t a, uint32_t b) { return (int32_t)(a - b) > 0; } /* serial-number order */

agx_status agx_dmafence_submit(struct agx_dmafence *f, uint32_t id)
{
    if (!f || id == 0 || !agx_fence_after(id, f->submitted))
        return AGX_EINVAL;
    agx_submit_dmb(); /* the work is queued before the id is visible to the completion path */
    *(volatile uint32_t *)&f->submitted = id;
    return AGX_OK;
}

agx_status agx_dmafence_complete(struct agx_dmafence *f, uint32_t id)
{
    uint32_t sub;

    if (!f || id == 0) /* A10-COMPL: 0 is never a submitted id (agx_dmafence_submit refuses it), also not at the wrap */
        return AGX_EINVAL;
    sub = *(volatile uint32_t *)&f->submitted;
    if (!agx_fence_after(id, f->completed) || agx_fence_after(id, sub))
        return AGX_EINVAL;
    agx_submit_dmb(); /* release: the work's effects are visible before the fence reads complete */
    *(volatile uint32_t *)&f->completed = id;
    return AGX_OK;
}

uint32_t agx_dmafence_current(const struct agx_dmafence *f)
{
    uint32_t v = f ? *(const volatile uint32_t *)&f->completed : 0;

    agx_submit_dmb(); /* acquire */
    return v;
}

/* ---- Completion source (A10-COMPL, header agx_submit.h) ---- */

/* testStamp kext code [PROVEN]: (int)requested - (int)completed < 1, computed without signed overflow */
_Bool agx_stamp_reached(uint32_t requested, uint32_t completed) { return (int32_t)(requested - completed) <= 0; }

_Bool agx_stamp_step_ok(uint32_t prev, uint32_t next) { return next == prev + AGX_STAMP_STEP; } /* writeStamp :29 [PROVEN] */

static uint32_t rd_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

void agx_stamp_desc_read(const void *rec1, struct agx_stamp_desc *out)
{
    const uint8_t *d = (const uint8_t *)rec1 + AGX_DM_REC1_STAMP_DESC;

    out->ptr = (uint64_t)rd_u32(d + AGX_STAMP_DESC_PTR) | (uint64_t)rd_u32(d + AGX_STAMP_DESC_PTR + 4) << 32;
    out->value = rd_u32(d + AGX_STAMP_DESC_VALUE);
    out->index = rd_u32(d + AGX_STAMP_DESC_INDEX);
    out->slot = rd_u32(d + AGX_STAMP_DESC_SLOT);
    out->mask = rd_u32(d + AGX_STAMP_DESC_MASK);
}

agx_status agx_stamp_desc_write(agx_os *os, void *rec1, uint64_t word_ptr, uint32_t value, uint32_t index)
{
    (void)rec1;
    (void)word_ptr;
    (void)value;
    (void)index;
    /* UNRESOLVED stamp-desc (G-3 U1): no firmware store to R+0x2140..+0x215c exists, the host writer (INFERRED AGXEventMachine::writeStamp,
     * rec = R+0x2150) has no located caller, and the host values of D+0x18 (list slot) and D+0x1c (mask) are unknown. Nothing is written. */
    if (os)
        agx_log(os, "agx_compl: stamp descriptor write is UNRESOLVED (stamp-desc, G-3 U1); record untouched\n");
    return AGX_EUNRESOLVED;
}

agx_status agx_compl_stamp_index(agx_os *os, unsigned dm_ring, uint32_t *index)
{
    (void)index;
    /* UNRESOLVED stamp-index (G-3 U2): s = kick queue q = channel+0x18 is INFERRED (reserveStampIndex kext code), not confirmed. */
    if (os)
        agx_log(os, "agx_compl: stamp index of DataMaster ring %u is UNRESOLVED (stamp-index, G-3 U2); none assigned\n", dm_ring);
    return AGX_EUNRESOLVED;
}

void agx_compl_init(struct agx_compl *c, const volatile uint32_t *words)
{
    if (!c)
        return;
    for (size_t i = 0; i < sizeof(*c); i++)
        ((uint8_t *)c)[i] = 0;
    c->words = words;
}

agx_status agx_compl_record(struct agx_compl *c, struct agx_dmafence *f, agx_os *os, uint32_t fence_id, uint32_t index, uint32_t *value)
{
    uint32_t head, tail, v;
    agx_status st;

    if (!c || !f || !value || index >= AGX_STAMP_COUNT)
        return AGX_EINVAL;
    if (!c->words) {
        if (os)
            agx_log(os, "agx_compl: no completed-stamp words (stamp-word, G-3 U1); fence %u not submitted\n", (unsigned)fence_id);
        return AGX_EUNRESOLVED;
    }
    if (*(volatile _Bool *)&c->stopped) {
        /* final-review-7 L-2: a stopped source completes nothing until agx_compl_init, so new work is refused before anything changes. A
         * stop that lands after this check leaves the entry queued and never completed: fail closed, the same as every entry after a stop. */
        if (os)
            agx_log(os, "agx_compl: completion source stopped (protocol error); fence %u not submitted\n", (unsigned)fence_id);
        return AGX_EIO;
    }
    head = *(volatile uint32_t *)&c->head;
    tail = c->tail; /* this function is its only writer */
    if (tail - head >= AGX_COMPL_DEPTH)
        return AGX_EAGAIN;
    v = ((c->req_valid[index / 32] >> (index % 32)) & 1u) ? c->requested[index] : c->words[index];
    v += AGX_STAMP_STEP; /* writeStamp :29 [PROVEN] */
    st = agx_dmafence_submit(f, fence_id);
    if (st != AGX_OK)
        return st; /* nothing changed */
    c->requested[index] = v;
    c->req_valid[index / 32] |= 1u << (index % 32);
    c->q[tail % AGX_COMPL_DEPTH] = (struct agx_compl_entry){ .fence_id = fence_id, .index = index, .value = v };
    agx_submit_dmb(); /* release: the entry before the tail */
    *(volatile uint32_t *)&c->tail = tail + 1;
    *value = v;
    return AGX_OK;
}

/* the newest value queued for `index` in [from, tail) */
static uint32_t compl_newest(const struct agx_compl *c, uint32_t from, uint32_t tail, uint32_t index, uint32_t v)
{
    for (uint32_t j = from; j != tail; j++)
        if (c->q[j % AGX_COMPL_DEPTH].index == index)
            v = c->q[j % AGX_COMPL_DEPTH].value;
    return v;
}

agx_status agx_compl_poll(struct agx_compl *c, struct agx_dmafence *f, agx_os *os, uint32_t *done)
{
    uint32_t head, tail, n = 0, last = 0;
    agx_status st = AGX_OK;

    if (done)
        *done = 0;
    if (!c || !f)
        return AGX_EINVAL;
    if (c->stopped)
        return AGX_EIO;
    head = c->head; /* this function is its only writer */
    tail = *(volatile uint32_t *)&c->tail;
    agx_submit_dmb(); /* acquire: the entries after the tail */
    if (head == tail)
        return AGX_OK;
    if (!c->words)
        return AGX_EUNRESOLVED; /* entries cannot exist without words (agx_compl_record refuses); kept for a corrupted struct */
    while (head != tail) {
        const struct agx_compl_entry *e = &c->q[head % AGX_COMPL_DEPTH];
        uint32_t w = c->words[e->index];

        if ((int32_t)(w - compl_newest(c, head, tail, e->index, e->value)) > 0) {
            /* final-review-7 M-1: agx_compl_record may have published a newer value for this index after the tail snapshot, and the
             * firmware may already have stored it (its store follows the kick, which follows that tail publish). Re-read tail after the
             * word (barrier, load, acquire barrier) and judge the word against every value handed out before it was read. The prefix
             * walk stays on the snapshot `tail`; entries past it are completed by the next poll. */
            uint32_t tail2;

            agx_submit_dmb(); /* the word read before the tail re-read */
            tail2 = *(volatile uint32_t *)&c->tail;
            agx_submit_dmb(); /* acquire: the entries before tail2 */
            if ((int32_t)(w - compl_newest(c, head, tail2, e->index, e->value)) > 0) {
                /* the firmware stores exactly a value the host handed out (FUN_18a14:228), so this word is not a completion */
                c->stopped = 1;
                c->proto_err++;
                if (os)
                    agx_log(os, "agx_compl: stamp word %u = 0x%x is after every requested value; completion source stopped\n",
                            (unsigned)e->index, (unsigned)w);
                return AGX_EIO;
            }
        }
        if (!agx_stamp_reached(e->value, w))
            break;
        last = e->fence_id;
        head++;
        n++;
    }
    if (!n)
        return AGX_OK;
    st = agx_dmafence_complete(f, last);
    if (st != AGX_OK) {
        /* the fence and the FIFO disagree (a fence reset without agx_compl_init): stop rather than drop or replay entries */
        c->stopped = 1;
        c->proto_err++;
        if (os)
            agx_log(os, "agx_compl: fence %u refused by the DMA-buffer fence; completion source stopped\n", (unsigned)last);
        return AGX_EIO;
    }
    agx_submit_dmb(); /* the entries were read before the slots are released */
    *(volatile uint32_t *)&c->head = head;
    if (done)
        *done = n;
    return AGX_OK;
}

agx_status agx_submit_dm(agx_dev *dev, unsigned ring, const agx_dm_entry *e)
{
    (void)e; /* no entry is built: cl /W4 /WX flags the unreferenced parameter (first cl compile of this file, T18) */
    /* UNRESOLVED dm-record (design U-4): the work records a DataMaster entry points at are firmware-dependent and undocumented for G17X
     * (FW0 11a sizes only). Question that resolves it: the record layout the M5 firmware's walker (vendor function) consumes. */
    if (dev && dev->os)
        agx_log(dev->os, "agx_submit: DataMaster submit is UNRESOLVED (dm-record, U-4); ring %u untouched, nothing kicked\n", ring);
    return AGX_EUNRESOLVED;
}
