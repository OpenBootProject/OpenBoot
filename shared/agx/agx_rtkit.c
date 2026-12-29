// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "agx_rtkit.h"
#include "agx_asc_mbox.h"
#include "agx_mm.h"
#include "agx_uat.h"
#include "agx_winram.h"

uint8_t agx_rtkit_msg_ep(uint64_t word1)
{
    return (uint8_t)(word1 & AGX_RTKIT_EP_MASK);
}

uint8_t agx_rtkit_msg_type(uint64_t word0)
{
    return (uint8_t)((word0 >> AGX_RTKIT_TYPE_SHIFT) & AGX_RTKIT_TYPE_MASK);
}

uint64_t agx_rtkit_make(uint8_t ep, uint8_t type, uint64_t payload)
{
    (void)ep; /* the endpoint travels in word1 (agx_rtkit.h) */
    return ((uint64_t)(type & AGX_RTKIT_TYPE_MASK) << AGX_RTKIT_TYPE_SHIFT) | (payload & AGX_RTKIT_PAYLOAD_MASK);
}

unsigned agx_rtkit_boot_start_eps(uint64_t announced, uint8_t out[AGX_RTKIT_BOOT_MAX_START])
{
    unsigned n = 0;

    for (uint8_t ep = AGX_RTKIT_EP_GFX_CMD; ep <= AGX_RTKIT_EP_GFX_NOTES; ep++)
        if (announced & (1ull << ep))
            out[n++] = ep;
    for (uint8_t ep = 1; ep < 0x10; ep++)
        if (announced & (1ull << ep))
            out[n++] = ep;
    return n;
}

uint64_t agx_rtkit_buf_reply_word(unsigned ep, unsigned unit, unsigned count, uint64_t gpu_va)
{
    uint64_t reply = ((uint64_t)unit << AGX_RTKIT_BUF_UNIT_SHIFT) | ((uint64_t)count << AGX_RTKIT_BUF_COUNT_SHIFT) |
                     (gpu_va & AGX_RTKIT_BUF_ADDR_MASK);

    if (ep == AGX_RTKIT_EP_ANALYTICS)
        reply |= AGX_RTKIT_BUF_REPLY_ANALYTICS_FLAG; /* its inbound handler drops the plain echo (S1-C item 5, the analysis e02fb14e) */
    return reply;
}

static void sat_inc(uint32_t *p)
{
    if (*p != UINT32_MAX)
        ++*p;
}

/* Push out queued words, oldest first, until the inbox is full again. The caller holds the tx lock. */
static void tx_flush_locked(agx_dev *dev, struct agx_rtkit *rk)
{
    while (rk->tx_count) {
        const struct agx_rtkit_tx *t = &rk->txq[rk->tx_head];

        if (agx_mbox_try_send_locked(dev, t->w0, t->w1) != AGX_OK)
            return;
        rk->tx_head = (uint8_t)((rk->tx_head + 1) % AGX_RTKIT_TXQ_LEN);
        rk->tx_count--;
    }
}

/* The sender that never waits (DISPATCH_LEVEL): older queued words first, then this one; a full inbox queues it behind them
 * (so it can never overtake) and reports *queued. AGX_EAGAIN only when the ring is full too. One tx-lock critical section:
 * flush, try and enqueue are atomic against every other sender. */
static agx_status tx_try_or_queue(agx_dev *dev, struct agx_rtkit *rk, uint32_t ep, uint64_t word0, _Bool *queued)
{
    agx_status st;

    if (queued)
        *queued = 0;
    agx_tx_lock(dev->os);
    tx_flush_locked(dev, rk);
    st = rk->tx_count ? AGX_EAGAIN : agx_mbox_try_send_locked(dev, word0, ep);
    if (st == AGX_EAGAIN) {
        if (rk->tx_count < AGX_RTKIT_TXQ_LEN) {
            struct agx_rtkit_tx *t = &rk->txq[(rk->tx_head + rk->tx_count) % AGX_RTKIT_TXQ_LEN];

            t->w0 = word0;
            t->w1 = ep;
            rk->tx_count++;
            rk->tx_requeues = 0; /* new work: the retry budget starts over */
            if (queued)
                *queued = 1;
            st = AGX_OK;
        } else {
            sat_inc(&rk->tx_refused);
        }
    }
    agx_tx_unlock(dev->os);
    return st;
}

/* Where agx_rtkit_handle answers: bring-up (PASSIVE_LEVEL) may poll for a free inbox slot; the claimed DPC drain (tx_nowait)
 * may not, a full inbox queues the reply instead. */
static agx_status send(agx_dev *dev, uint32_t ep, uint64_t word0)
{
    struct agx_rtkit *rk = dev->rtkit;

    if (rk != NULL && rk->trace)
        agx_log(dev->os, "agx rtkit role %u tx ep 0x%x word 0x%016llx\n", rk->trace - 1u, ep, (unsigned long long)word0);
    if (rk != NULL && rk->tx_nowait)
        return tx_try_or_queue(dev, rk, ep, word0, NULL);
    return agx_mbox_send(dev, word0, ep, AGX_RTKIT_SEND_TIMEOUT_US);
}

agx_status agx_rtkit_init(struct agx_rtkit *rk, agx_dev *dev)
{
    *rk = (struct agx_rtkit){0};
    dev->rtkit = rk;
    return AGX_OK;
}

static agx_status handle_mgmt(agx_dev *dev, struct agx_rtkit *rk, uint64_t w)
{
    switch (agx_rtkit_msg_type(w)) {
    case AGX_RTKIT_MGMT_HELLO: {
        unsigned min = w & 0xffff, max = (w >> 16) & 0xffff; /* [PROVEN] */

        if (rk->state != AGX_RTKIT_WAIT_HELLO) { /* accepted only in status 4 (or protocol error)  */
            agx_log(dev->os, "agx rtkit: HELLO in state %d\n", rk->state);
            return AGX_EIO;
        }
        if (!(min <= AGX_RTKIT_VERSION && AGX_RTKIT_VERSION <= max)) {
            agx_log(dev->os, "agx rtkit: firmware RTKit versions %u..%u, need %u\n", min, max, AGX_RTKIT_VERSION);
            send(dev, AGX_RTKIT_EP_MGMT, AGX_RTKIT_HELLO_BAD_VERSION);
            return AGX_EIO;
        }
        rk->state = AGX_RTKIT_HELLO_ACKED;
        return send(dev, AGX_RTKIT_EP_MGMT, AGX_RTKIT_HELLO_ACK_WORD);
    }
    case AGX_RTKIT_MGMT_EP_ROLLCALL: {
        unsigned base = (w >> 32) & 0x3f; /* group base, endpoint = 32*base + bit [PROVEN] */
        uint64_t reply;

        if (rk->state != AGX_RTKIT_HELLO_ACKED) { /* handled only in status 5  */
            agx_log(dev->os, "agx rtkit: EP_ROLLCALL in state %d\n", rk->state);
            return AGX_EIO;
        }
        if (base < 2)
            rk->announced |= (uint64_t)(uint32_t)w << (32 * base);
        else
            agx_log(dev->os, "agx rtkit: endpoints 0x%x.. announced, not tracked\n", 32 * base);
        /* macOS reply = request & 0x8003f00000000 | (group base == 0) | bit 55 [PROVEN code]. The
         * GFX firmware announces endpoints 0x20/0x21 as group 1, so its reply has bit 0 clear, the same as
         * m1n1's "more groups" convention gives for the only group. The firmware sends its next roll-call word only when the
         * reply's bit 51 is clear (fw 0x376e4) and drops bitmap bit 0 of a base-0 reply (fw 0x37690-0x376a8) [VR3 Q3, PROVEN]; it always gets one. */
        reply = AGX_RTKIT_ROLLCALL_REPLY | (w & AGX_RTKIT_ROLLCALL_REPLY_KEEP) | (base == 0 ? 1 : 0);
        if (w & AGX_RTKIT_ROLLCALL_DONE_BIT) {
            rk->state = AGX_RTKIT_ROLLCALL_DONE;
            agx_log(dev->os, "agx rtkit: roll-call done, announced endpoints 0x%llx\n", (unsigned long long)rk->announced);
        }
        return send(dev, AGX_RTKIT_EP_MGMT, reply);
    }
    case AGX_RTKIT_MGMT_POWER_ACK:
        rk->iop_power = (uint8_t)w; /* 0x20 = ready  */
        return AGX_OK;
    default:
        /* m1n1 only logs unknown management types; macOS hands them to a base handler  */
        agx_log(dev->os, "agx rtkit: mgmt type %u word 0x%llx ignored\n", agx_rtkit_msg_type(w), (unsigned long long)w);
        return AGX_OK;
    }
}

static uint32_t buf_unit_bytes(unsigned unit)
{
    /* Unit 1 = 4 KiB (size < 0x100000, bit 52) and unit 2 = 1 MiB (size >= 0x100000, bit 53) are the only units the g17s firmware
     * builders emit [PROVEN VR 2 S6, FW 0xfffffc0000038228-0x38244, 0xfffffc000003c2c4-0x3c2e8]. Units 0 and 3 have no firmware basis:
     * 0 is returned and the caller stops with AGX_EUNRESOLVED (the earlier 3 = 2 MiB map of observation README:174 was INFERRED and is gone). */
    switch (unit) {
    case 1: return 0x1000;
    case 2: return 0x100000;
    default: return 0;
    }
}

/* Every system endpoint 1..0xf: the shared-buffer request and the one-word replies that are PROVEN,
 * generalized from the static eps 1/2/4 to every announced endpoint (S1-C item 5: the live firmware is
 * authoritative, it may announce and ask from endpoints outside the static g17s set; the analysis ffa7ac3d
 * answers the common buffer request of an unknown system endpoint). Endpoint-specific formats: the
 * analytics endpoint (0x07) takes bit 54 in the buffer reply and hands records back with bits 55:54 = 11
 * (the analysis e02fb14e). Crash decoding, syslog entry printing and IOReport records are not ported.
 * The S1-B agx_winram bound and the agx_mm registration gate EVERY endpoint's buffer, analytics included;
 * a refusal is a bounded factual stop: nothing is mapped, nothing is sent. */
static agx_status handle_buffer_ep(agx_dev *dev, struct agx_rtkit *rk, uint32_t ep, uint64_t w)
{
    unsigned cmd = (w >> AGX_RTKIT_BUF_CMD_SHIFT) & 3;
    unsigned unit = (w >> AGX_RTKIT_BUF_UNIT_SHIFT) & 3;
    unsigned count = (w >> AGX_RTKIT_BUF_COUNT_SHIFT) & 0xff;
    uint64_t addr = w & AGX_RTKIT_BUF_ADDR_MASK;
    struct agx_rtkit_shmem *s = &rk->shmem[ep];
    uint64_t bytes, map_bytes;
    agx_status st;

    if (cmd != 0) {
        if (ep == AGX_RTKIT_EP_SYSLOG && cmd == 1) /* log entry: ack it [PROVEN] */
            return send(dev, ep, (w & 0xffffffff) | AGX_RTKIT_SYSLOG_ACK);
        if (ep == AGX_RTKIT_EP_IOREPORT && cmd == 2) /* remote reporters [PROVEN] */
            return send(dev, ep, AGX_RTKIT_IOREPORT_REMOTE_REPLY);
        /* analytics record: bits 55:54 = 10 announce {index 47:32}, 11 with the index hands it back
         * (S1-C item 5, the analysis e02fb14e; the record itself is not interpreted here) */
        if (ep == AGX_RTKIT_EP_ANALYTICS && cmd == 2)
            return send(dev, ep, (w & 0x0000ffff00000000ull) | (3ull << AGX_RTKIT_BUF_CMD_SHIFT));
        if (ep == AGX_RTKIT_EP_CRASHLOG) { /* 1 crash-buffer request, 2/3 abort  */
            agx_log(dev->os, "agx rtkit: firmware crash word 0x%llx\n", (unsigned long long)w);
            return AGX_EIO;
        }
        agx_log(dev->os, "agx rtkit: ep %u cmd %u word 0x%llx dropped\n", ep, cmd, (unsigned long long)w);
        return AGX_OK;
    }
    if (addr != 0 && ep == AGX_RTKIT_EP_CRASHLOG) {
        /* g17s offers _gCrashLog itself (is_local = 1, size 0x8000) and waits for no reply [PROVEN firmware side, VR2 Q2]. The host records the
         * offer; no reply and no mapping (Ruling VR2 3 [INFERRED], Asahi rtkit.c:259-330). A later offer replaces the record. */
        rk->crash_offers++;
        rk->crashlog_offer = (struct agx_rtkit_offer){.addr = addr, .unit = (uint8_t)unit, .count = (uint8_t)count, .seen = 1};
        agx_log(dev->os, "agx rtkit: crashlog buffer offered at 0x%llx unit %u count %u, kept by the IOP, no reply\n",
                (unsigned long long)addr, unit, count);
        return AGX_OK;
    }
    if (addr != 0) {
        /* the IOP offers its own buffer: macOS maps it (slaveMemoryFromIOPPhys) and sends no reply. The ASC
         * view of the GFX firmware segments is CPU PA == ASC PA ( [PROVEN registry]), but that
         * table does not cover a buffer the IOP offers, so mapping it stays UNRESOLVED  */
        agx_log(dev->os, "agx rtkit: ep %u buffer at 0x%llx offered by the IOP, mapping UNRESOLVED\n", ep, (unsigned long long)addr);
        return AGX_EUNRESOLVED;
    }
    if (buf_unit_bytes(unit) == 0) {
        agx_log(dev->os, "agx rtkit: ep %u buffer unit %u not produced by the firmware, UNRESOLVED\n", ep, unit);
        return AGX_EUNRESOLVED;
    }
    /* count = ceil(size / granule) & 0xff in the firmware builder: a unit-1 size in (0xff000, 0x100000) wraps to count 0 [PROVEN VR 2 S6] */
    bytes = (uint64_t)buf_unit_bytes(unit) * count;
    if (bytes == 0 || s->va != NULL)
        return AGX_EINVAL;
    agx_log(dev->os, "agx rtkit: ep %u buffer request unit %u count %u (%llu bytes)\n", ep, unit, count,
            (unsigned long long)bytes);
    /* plan AU4-4: the leaf class of an RTKit buffer is UNRESOLVED (flags 0x3 or 0x1, HWQ-A18 add. 6 item 3 (unk-Q3-r4)); without the maintainer's decision
     * nothing is allocated, mapped or sent */
    if (rk->buf_flags != 0x3) { /* 0x3 = agx_uat_slot2_flags(AGX_UAT_CLASS_SHARED_RW); 0x1 has no leaf class here */
        agx_log(dev->os, "agx rtkit: ep %u buffer class UNRESOLVED (0x3 or 0x1, HWQ-A18 add. 6 item 3, unk-Q3-r4), no reply\n", ep);
        return AGX_EUNRESOLVED;
    }
    /* The reply carries a GPU VA, so the buffer goes through the UAT; the
     * UAT must be up (agx_uat_program ran) before the firmware can ask for one. */
    if (dev->uat == NULL) {
        agx_log(dev->os, "agx rtkit: ep %u buffer request before the UAT exists\n", ep);
        return AGX_EINVAL;
    }
    /* 16 KiB-aligned and 16 KiB-contiguous: one coherent block of a whole number of UAT pages, mapped page by page from its PA */
    map_bytes = (bytes + AGX_RTKIT_BUF_PAGE - 1) & ~(AGX_RTKIT_BUF_PAGE - 1);
    if (rk->buf_va_next == 0)
        rk->buf_va_next = rk->buf_va_base ? rk->buf_va_base : AGX_RTKIT_BUF_VA_BASE;
    /* plan AU4-4 reply guard: the firmware CPU reaches the buffer only in its slot 2, at the sign-extended 44-bit reply address */
    if (!agx_fwcpu_va_ok(rk->buf_va_next, map_bytes) || agx_fwcpu_reply_va(rk->buf_va_next & AGX_RTKIT_BUF_ADDR_MASK) != rk->buf_va_next) {
        agx_log(dev->os, "agx rtkit: ep %u buffer VA 0x%llx+0x%llx outside firmware slot 2, no reply\n", ep, (unsigned long long)rk->buf_va_next,
                (unsigned long long)map_bytes);
        return AGX_EINVAL;
    }
    if (map_bytes > AGX_RTKIT_BUF_VA_END - rk->buf_va_next) {
        agx_log(dev->os, "agx rtkit: ep %u buffer of 0x%llx bytes does not fit the VA band\n", ep, (unsigned long long)map_bytes);
        return AGX_ENOMEM;
    }
    s->va = agx_alloc_coherent(dev->os, (size_t)map_bytes, (size_t)AGX_RTKIT_BUF_PAGE, &s->pa);
    if (s->va == NULL)
        return AGX_ENOMEM;
    /* S1-B: the buffer must be Windows-owned RAM below the top of the memory map (0 = not supplied,
     * unchecked). A PA above the top names a carve-out or an otherwise uncovered page: refuse before
     * the UAT map and before the reply word hands the firmware a pointer into it — no map, no reply. */
    st = agx_winram_dev_check(dev, s->pa, map_bytes);
    if (st != AGX_OK) {
        agx_log(dev->os, "agx rtkit: ep %u buffer PA 0x%llx+0x%llx outside Windows-owned RAM (top 0x%llx): no map, no reply (S1-B)\n",
                ep, (unsigned long long)s->pa, (unsigned long long)map_bytes, (unsigned long long)dev->winram_top);
        agx_free_coherent(dev->os, s->va, map_bytes);
        *s = (struct agx_rtkit_shmem){0};
        return st;
    }
    /* FR2-R1 (T14 review M-1): the range is recorded in agx_mm before it is mapped, so a later agx_mm_map in the RTKIT band can never pick
     * this VA. A range agx_mm cannot record (overlap, table full) is refused here, with nothing mapped, nothing consumed and no reply. */
    if (dev->mm != NULL) {
        st = agx_mm_register(dev->mm, AGX_MM_BAND_FW9, rk->buf_va_next, s->pa, map_bytes, AGX_UAT_CLASS_SHARED_RW, AGX_MM_OWNER_RTKIT);
        if (st != AGX_OK) {
            agx_log(dev->os, "agx rtkit: ep %u buffer at 0x%llx not recorded in agx_mm: %d\n", ep, (unsigned long long)rk->buf_va_next, (int)st);
            agx_free_coherent(dev->os, s->va, map_bytes);
            *s = (struct agx_rtkit_shmem){0};
            return st;
        }
    }
    /* plan AU4-4: slot 2 through the shared L2, leaf agx_uat_pte_live(flags 0x3, bank 1) = SHARED_RW, once the maintainer decided the class
     * (rk->buf_flags; class (a) of observation item 4 :787 is not used: it matches no decoded kext firmware path, R-VR3-1) */
    st = agx_uat_map(dev->uat, rk->buf_va_next, s->pa, map_bytes, AGX_UAT_CLASS_SHARED_RW);
    if (st != AGX_OK) {
        agx_log(dev->os, "agx rtkit: ep %u buffer UAT map at 0x%llx: %d\n", ep, (unsigned long long)rk->buf_va_next, (int)st);
        /* a map that failed part way (a later table allocation) leaves the leading leaves set. Before the firmware is live they are cleared
         * and the pages freed. While it is live the unmap is refused (grow-only, Ruling D-11): valid leaves still name the block, so it is
         * kept on purpose (leaked, not freed, slot forgotten) and its VA range is consumed so no later request is mapped over those leaves. */
        if (agx_uat_unmap(dev->uat, rk->buf_va_next, map_bytes) != AGX_OK) {
            agx_log(dev->os, "agx rtkit: ep %u block at PA 0x%llx kept, leaves still mapped, VA range 0x%llx+0x%llx consumed (Ruling D-11)\n",
                    ep, (unsigned long long)s->pa, (unsigned long long)rk->buf_va_next, (unsigned long long)map_bytes);
            if (dev->mm != NULL)
                (void)agx_mm_leak(dev->mm, rk->buf_va_next); /* the range stays taken in agx_mm too */
            rk->buf_va_next += map_bytes;
            if (rk->buf_leaked != UINT32_MAX)
                rk->buf_leaked++; /* remembered: agx_rtkit_release_buffers reports it and keeps the band closed */
            *s = (struct agx_rtkit_shmem){0};
            return st;
        }
        if (dev->mm != NULL)
            (void)agx_mm_forget(dev->mm, rk->buf_va_next); /* the leaves are gone, the VA is free again */
        agx_free_coherent(dev->os, s->va, map_bytes);
        *s = (struct agx_rtkit_shmem){0};
        return st;
    }
    s->gpu_va = rk->buf_va_next;
    s->bytes = (uint32_t)bytes;
    s->map_bytes = (uint32_t)map_bytes;
    rk->buf_va_next += map_bytes;
    agx_log(dev->os, "agx rtkit: ep %u buffer reply: PA 0x%llx len 0x%llx mapped at VA 0x%llx (map class 0x%x)\n", ep,
            (unsigned long long)s->pa, (unsigned long long)bytes, (unsigned long long)s->gpu_va, (unsigned)rk->buf_flags);
    /* reply unit | address | count in the request's positions [PROVEN], the same {command, count[51:44], unit[53:52],
     * address[43:0]} layout for the crashlog endpoint [PROVEN code]. The address is the 44-bit GPU VA, consumed verbatim by
     * the firmware; the direct PA of the earlier fold is gone (20.6). The VA is a
     * slot-2 VA (the reply guard above), so its low 44 bits sign-extend back to it in the firmware (armfw 0x382fc [PROVEN]) and are never 0.
     * Every announced endpoint gets this common layout; the analytics endpoint's reply ORs in bit 54 (S1-C item 5, the analysis e02fb14e). */
    {
        uint64_t reply = agx_rtkit_buf_reply_word(ep, unit, count, s->gpu_va);

        agx_log(dev->os, "agx rtkit: ep %u buffer reply word 0x%llx%s\n", ep, (unsigned long long)reply,
                ep == AGX_RTKIT_EP_ANALYTICS ? " (analytics format: bit 54 set)" : "");
        return send(dev, ep, reply);
    }
}

agx_status agx_rtkit_release_buffers(agx_dev *dev)
{
    struct agx_rtkit *rk = dev->rtkit;

    bool kept;
    agx_status result;

    if (rk == NULL)
        return AGX_OK;
    kept = rk->buf_leaked != 0; /* partial-map blocks kept with live leaves (Ruling D-11) are never freed and never forgotten */
    result = kept ? AGX_EUNRESOLVED : AGX_OK;
    for (unsigned ep = 0; ep < AGX_RTKIT_NSHMEM; ep++) {
        struct agx_rtkit_shmem *s = &rk->shmem[ep];

        if (s->va == NULL)
            continue;
        if (dev->uat != NULL && agx_uat_unmap(dev->uat, s->gpu_va, s->map_bytes) == AGX_EUNRESOLVED) {
            /* grow-only while the firmware is live (Ruling D-11): the page may still be read, so it is neither freed nor forgotten */
            result = AGX_EUNRESOLVED;
            kept = true;
            continue;
        }
        if (dev->mm != NULL)
            (void)agx_mm_forget(dev->mm, s->gpu_va); /* unmapped: the range is free in agx_mm again */
        agx_free_coherent(dev->os, s->va, s->map_bytes);
        *s = (struct agx_rtkit_shmem){0};
    }
    if (!kept)
        rk->buf_va_next = 0; /* a kept buffer still owns its VA range: the band is not reopened over it */
    return result;
}

/* Endpoint 0x20: the firmware's ready word and its event/doorbell words (message word only; the endpoint is
 * word1) [PROVEN]. The host answers ready with the 0x89 ack on 0x21 [PROVEN code]. */
static agx_status handle_gfx_cmd(agx_dev *dev, struct agx_rtkit *rk, uint64_t w)
{
    if (w == AGX_RTKIT_GFX_READY_WORD) {
        rk->ready_seen = 1;
        if (rk->defer_ack)
            return AGX_OK; /* agx_rtkit_gfx_ack sends it once every firmware is ready */
        rk->gfx_ready = 1;
        return send(dev, AGX_RTKIT_EP_GFX_NOTES, AGX_RTKIT_GFX_ACK_WORD);
    }
    if (AGX_RTKIT_GFX_SUB(w) == AGX_RTKIT_GFX_EVENT_SUB) {
        rk->gfx_events++; /* the kext re-signals it as accelerator source idx4 (AIC 450) [PROVEN call shape] */
        return AGX_OK;
    }
    agx_log(dev->os, "agx rtkit: ep 0x20 word 0x%llx not a ready or event word\n", (unsigned long long)w);
    return AGX_OK;
}

agx_status agx_rtkit_handle(agx_dev *dev, uint64_t msg0, uint64_t msg1)
{
    struct agx_rtkit *rk = dev->rtkit;
    uint32_t ep = (uint32_t)(msg1 & AGX_RTKIT_EP_MASK);

    if (rk == NULL)
        return AGX_EINVAL;
    if (rk->trace)
        agx_log(dev->os, "agx rtkit role %u rx ep 0x%x word 0x%016llx\n", rk->trace - 1u, ep, (unsigned long long)msg0);
    switch (ep) {
    case AGX_RTKIT_EP_MGMT:
        return handle_mgmt(dev, rk, msg0);
    case AGX_RTKIT_EP_GFX_CMD:
        return handle_gfx_cmd(dev, rk, msg0);
    default:
        if (ep >= 1 && ep < 0x10)
            return handle_buffer_ep(dev, rk, ep, msg0);
        agx_log(dev->os, "agx rtkit: ep 0x%x word 0x%llx not served here\n", ep, (unsigned long long)msg0);
        return AGX_EINVAL;
    }
}

/* The second half of the boot handshake after the roll-call: the diagnostics, START_EP for every announced system endpoint, AP_PWR_STATE on. The resume path of
 * `agxfw resume` reuses it; flags: AGX_RTKIT_RESUME_NO_START_EP / AGX_RTKIT_RESUME_NO_AP_ON skip the matching send. */
static agx_status boot_tail(agx_dev *dev, struct agx_rtkit *rk, unsigned flags)
{
    uint8_t start_eps[AGX_RTKIT_BOOT_MAX_START];
    agx_status st = AGX_OK;
    unsigned n_start;

    /* Application endpoints outside 0x20/0x21 are never host-started: on g17s 0x22/0x23 are started by
     * the firmware itself (VR3 Q3 [PROVEN]) and no other application endpoint has a host duty. The
     * diagnostic covers every announced application endpoint of the protocol mask, not only 0x22/0x23. */
    for (uint8_t ep = AGX_RTKIT_EP_GFX_IOP_MSGS; ep <= 0x3f; ep++)
        if (rk->announced & (1ull << ep))
            agx_log(dev->os, "agx rtkit: ep 0x%x announced, not started (host duty UNRESOLVED)\n", ep);
    for (uint8_t ep = AGX_RTKIT_EP_GFX_CMD; ep <= AGX_RTKIT_EP_GFX_NOTES; ep++)
        if (!(rk->announced & (1ull << ep)))
            agx_log(dev->os, "agx rtkit: GFX endpoint 0x%x not announced, firmware cannot read the init word\n", ep);
    /* START_EP 0x5<<52 | ep<<32 | 2, word1 = management endpoint [INFERRED 0]  */
    n_start = (flags & AGX_RTKIT_RESUME_NO_START_EP) ? 0 : agx_rtkit_boot_start_eps(rk->announced, start_eps);
    for (unsigned i = 0; i < n_start; i++) {
        uint8_t ep = start_eps[i];

        if (ep < 0x10 && ep != AGX_RTKIT_EP_CRASHLOG && ep != AGX_RTKIT_EP_SYSLOG && ep != AGX_RTKIT_EP_IOREPORT)
            agx_log(dev->os, "agx rtkit: starting unknown system endpoint 0x%x (announced by the live firmware)\n", ep);
        st = send(dev, AGX_RTKIT_EP_MGMT,
                  agx_rtkit_make(AGX_RTKIT_EP_MGMT, AGX_RTKIT_MGMT_START_EP, ((uint64_t)ep << 32) | AGX_RTKIT_START_EP_ENABLE));
        if (st != AGX_OK)
            return st;
    }
    /* AP power on; macOS then waits for the ack, m1n1 does not  -- the ack type is not
     * in the observation pages, so nothing is waited for */
    if (!(flags & AGX_RTKIT_RESUME_NO_AP_ON))
        st = send(dev, AGX_RTKIT_EP_MGMT, agx_rtkit_make(AGX_RTKIT_EP_MGMT, AGX_RTKIT_MGMT_AP_PWR_STATE, AGX_RTKIT_AP_PWR_ON));
    if (st == AGX_OK)
        agx_log(dev->os, "agx rtkit: AP_PWR_STATE on sent, boot handshake complete\n");
    return st;
}

agx_status agx_rtkit_boot(agx_dev *dev)
{
    /* 0x20 and 0x21 first: the firmware reads its init word from 0x20 before anything else, and the
     * standard buffer endpoints are not needed until after it [INFERRED strong
     * for the host duties, PROVEN code for the firmware order]. After them EVERY announced system
     * endpoint 1..0xf is started, in ascending order, known or not (S1-C item 5: the live preloaded
     * firmware is authoritative and its announced set can differ from any payload file's; the analysis
     * d2a4dc92 starts every announced system endpoint). An endpoint is started only if it was announced
     * (START_EP is what starts it; no announced endpoint is echoed in a roll-call reply). The set-0
     * activation bit and a START_EP for ep 0 stay UNRESOLVED (HWQ-A14 addendum 4). */
    struct agx_rtkit *rk = dev->rtkit;
    uint64_t m0, m1;
    agx_status st;

    if (rk == NULL || rk->rx_owner != AGX_RX_BRINGUP) /* this loop must be the only consumer of the outbox */
        return AGX_EINVAL;
    /* No type-6 IOP_PWR_STATE: the 0x0220 word belongs to wake-from-quiesce, a fresh boot of the GFX ASC
     * needs none [PROVEN code]. HELLO -> HELLO_ACK -> EP_ROLLCALL replies until the done bit
     * [PROVEN order]; without the HELLO_ACK the IOP stays in status 4 [PROVEN code] */
    rk->state = AGX_RTKIT_WAIT_HELLO;
    while (rk->state != AGX_RTKIT_ROLLCALL_DONE) {
        if (rk->stash_valid) { /* a word the pre-HELLO hook popped (Task E) */
            m0 = rk->stash_m0;
            m1 = rk->stash_m1;
            rk->stash_valid = 0;
        } else {
            st = agx_mbox_recv(dev, &m0, &m1, AGX_RTKIT_BOOT_TIMEOUT_US);
            if (st != AGX_OK)
                return st;
        }
        st = agx_rtkit_handle(dev, m0, m1);
        if (st != AGX_OK)
            return st;
    }
    return boot_tail(dev, rk, 0);
}

uint64_t agx_rtkit_gfx_init_word(uint64_t block_addr)
{
    return AGX_RTKIT_GFX_INIT_WORD | (block_addr & AGX_RTKIT_GFX_INIT_ADDR_MASK);
}

agx_status agx_rtkit_gfx_init_word_checked(uint64_t block_fwva, uint64_t *word)
{
    if (word == NULL || (block_fwva & (AGX_UAT_PAGE - 1)) != 0 || !agx_fwcpu_va_ok(block_fwva, AGX_UAT_PAGE))
        return AGX_EINVAL; /* the firmware CPU cannot translate it (U-13b); *word untouched */
    *word = agx_rtkit_gfx_init_word(block_fwva); /* the only call outside tests (plan AU4-1 acceptance) */
    return AGX_OK;
}

/* The callbacks below run inside agx_sync_isr: DIRQL, interrupt lock held, so no log, wait or allocation. */
struct rx_ctx {
    agx_dev *dev;
    struct agx_rtkit *rk;
    _Bool result;
    struct agx_rtkit_rx item; /* cb_pop's entry */
};

/* Move every pending outbox item into the receive ring; DIRQL, interrupt lock held (the ISR, or a sync_isr callback). The only place
 * that reads the OUTBOX0 data registers after the hand-off. agx_mbox_recv with a zero timeout looks once and never waits; word1 is read
 * before word0 inside it (macOS order, the pop). At most AGX_RTKIT_RXQ_LEN iterations. Returns the number of words moved. */
static unsigned rx_pull_locked(agx_dev *dev, struct agx_rtkit *rk)
{
    unsigned moved = 0;

    while (rk->rx_count < AGX_RTKIT_RXQ_LEN) {
        struct agx_rtkit_rx *slot = &rk->rxq[(rk->rx_head + rk->rx_count) % AGX_RTKIT_RXQ_LEN];

        if (agx_mbox_recv(dev, &slot->w0, &slot->w1, 0) != AGX_OK)
            return moved; /* FIFO empty: the level line is down */
        rk->rx_count++;
        rk->rx_isr_words++;
        moved++;
    }
    /* Ring full. The FIFO may still hold words and the line would stay up: stop popping and take the line down at the device. The
     * DPC enables it again once it has emptied the ring (cb_release). Nothing is dropped. */
    if (!rk->rx_gated && agx_mbox_rx_ready(dev)) {
        sat_inc(&rk->rx_overflow);
        if (dev->asc_started) {
            agx_asc_outbox_gate(dev, 0);
            rk->rx_gated = 1;
        }
    }
    return moved;
}

static void cb_handoff(void *p)
{
    struct rx_ctx *c = p;

    c->rk->rx_owner = AGX_RX_DPC;
    /* With dev->asc_outbox_late the line was kept off through bring-up and is enabled here, under the interrupt lock, so the
     * ISR that it may raise next already sees the DPC as the owner. In macOS order agx_asc_start already set the bit and
     * nothing is written: macOS writes 0x8114 at start and stop only , and bit 18's W1C-ness is UNRESOLVED. */
    if (c->dev->asc_started && c->dev->asc_outbox_late)
        agx_asc_outbox_gate(c->dev, 1);
    /* a word already pending (a firmware event right behind the ready word) must not wait for an interrupt: pop it into the ring here,
     * as the ISR would, and queue the DPC for it */
    rx_pull_locked(c->dev, c->rk);
    if (c->rk->rx_count)
        agx_queue_dpc(c->dev->os);
}

static void cb_claim(void *p)
{
    struct rx_ctx *c = p;

    c->result = c->rk->rx_owner == AGX_RX_DPC && !c->rk->rx_dpc_active;
    if (c->result) {
        c->rk->rx_dpc_active = 1;
        c->rk->tx_nowait = 1; /* with the claim, so another CPU's claim cannot see it cleared by this drain's exit */
    }
}

/* One entry out of the ring, in order; none if the DPC no longer owns the outbox (a disarm stops the consumption at the next word). */
static void cb_pop(void *p)
{
    struct rx_ctx *c = p;
    struct agx_rtkit *rk = c->rk;

    c->result = 0;
    if (rk->rx_owner != AGX_RX_DPC || rk->rx_count == 0)
        return;
    c->item = rk->rxq[rk->rx_head];
    rk->rx_head = (uint8_t)((rk->rx_head + 1) % AGX_RTKIT_RXQ_LEN);
    rk->rx_count--;
    c->result = 1;
}

/* Let go only when the ring is empty. The ISR cannot run between this check and the store, so a word it pushed after the drain loop's
 * last look is either seen here (stay and drain) or raises an interrupt after rx_dpc_active is clear and queues a DPC that can claim.
 * A line the ISR gated off on a full ring is enabled again here, with the ring empty: words still in the FIFO raise it, and the ISR
 * pops them (RMW under the interrupt lock, like every other write of 0x8114). */
static void cb_release(void *p)
{
    struct rx_ctx *c = p;
    struct agx_rtkit *rk = c->rk;

    if (rk->rx_owner == AGX_RX_DPC && rk->rx_count == 0 && rk->rx_gated) {
        if (c->dev->asc_started)
            agx_asc_outbox_gate(c->dev, 1);
        rk->rx_gated = 0;
    }
    c->result = rk->rx_owner != AGX_RX_DPC || rk->rx_count == 0;
    if (c->result) {
        rk->rx_dpc_active = 0;
        rk->tx_nowait = 0;
    }
}

/* Gate first, then ownership: the device stops asserting the outbox line before the ISR goes quiet, so there is no moment
 * when the ISR answers FALSE to a line that is still up (macOS stop order: _enableOutbox(0) before the AIC source is
 * disabled [PROVEN]). Not at all if the ASC was never started (the window may not be mapped). */
static void cb_disarm(void *p)
{
    struct rx_ctx *c = p;

    if (c->dev->asc_started) {
        agx_asc_outbox_gate(c->dev, 0);
        c->dev->asc_started = 0;
    }
    c->rk->rx_owner = AGX_RX_BRINGUP;
    /* whatever the ISR had queued for a DPC that will not run again is stale: the firmware goes away with the power-off */
    c->rk->rx_head = 0;
    c->rk->rx_count = 0;
    c->rk->rx_gated = 0;
}

static void cb_idle(void *p)
{
    struct rx_ctx *c = p;

    c->result = !c->rk->rx_dpc_active;
}

_Bool agx_rtkit_sync_fn_arms(void (*fn)(void *ctx))
{
    return fn == cb_handoff;
}

_Bool agx_rtkit_rx_armed(const agx_dev *dev)
{
    return dev->rtkit != NULL && dev->rtkit->rx_owner == AGX_RX_DPC;
}

_Bool agx_rtkit_isr_gate(agx_dev *dev)
{
    struct agx_rtkit *rk = dev->rtkit;

    if (rk == NULL)
        return 0;
    if (rk->rx_owner == AGX_RX_DPC)
        return 1;
    sat_inc(&rk->early_isr); /* before ready: nothing to read or ack, only to remember that the line fired (diagnostic, bounded) */
    return 0;
}

uint32_t agx_rtkit_early_isr_count(const agx_dev *dev)
{
    return dev->rtkit ? *(volatile const uint32_t *)&dev->rtkit->early_isr : 0;
}

uint32_t agx_rtkit_rx_overflow_count(const agx_dev *dev)
{
    return dev->rtkit ? *(volatile const uint32_t *)&dev->rtkit->rx_overflow : 0;
}

_Bool agx_rtkit_isr_pull(agx_dev *dev)
{
    struct agx_rtkit *rk = dev->rtkit;
    _Bool was_gated, claimed;

    if (rk == NULL || rk->rx_owner != AGX_RX_DPC)
        return 0;
    was_gated = rk->rx_gated;
    claimed = rx_pull_locked(dev, rk) != 0 || (rk->rx_gated && !was_gated);
    if (claimed)
        agx_queue_dpc(dev->os);
    return claimed;
}

/* End of a drain pass: send what the inbox has room for. True if words are still queued and the budget allows another DPC. */
static _Bool tx_drain_queue(agx_dev *dev, struct agx_rtkit *rk)
{
    _Bool again = 0;

    agx_tx_lock(dev->os);
    tx_flush_locked(dev, rk);
    if (rk->tx_count == 0) {
        rk->tx_requeues = 0;
    } else if (rk->tx_requeues < AGX_RTKIT_TX_REQUEUE_MAX) {
        rk->tx_requeues++;
        again = 1;
    } else {
        sat_inc(&rk->tx_stalls); /* wait for the next outbox word or kick (AIC 2797 is not wired) */
    }
    agx_tx_unlock(dev->os);
    return again;
}

/* After the claim's release: words still queued and budget left -> one more DPC (no flush here: the inbox is written only
 * under the claim or by a kick). */
static _Bool tx_recheck_after_release(agx_dev *dev, struct agx_rtkit *rk)
{
    _Bool again = 0;

    agx_tx_lock(dev->os);
    if (rk->tx_count && rk->tx_requeues < AGX_RTKIT_TX_REQUEUE_MAX) {
        rk->tx_requeues++;
        again = 1;
    }
    agx_tx_unlock(dev->os);
    return again;
}

/* agx_sync_isr can refuse (agx_os.sync_isr returns 0, the callback did not run): the claim is then not taken, or, once taken, cannot
 * be released (the release needs the same lock), so the drain stops at once: no further pop, and no replay of the last entry (c.item is
 * stale after a skipped pop). The entries stay in the ring for the next DPC; a claim left held keeps a later DPC out, which the
 * disarm's idle wait reports. Returns AGX_EIO for that, the first handler error otherwise. */
agx_status agx_rtkit_dpc_drain(agx_dev *dev, uint32_t *gfx_events)
{
    struct agx_rtkit *rk = dev->rtkit;
    struct rx_ctx c = {.dev = dev, .rk = rk};
    agx_status first = AGX_OK, st;
    uint32_t events0;
    _Bool requeue = 0, lost = 0;

    if (gfx_events)
        *gfx_events = 0;
    if (rk == NULL)
        return AGX_EINVAL;
    if (!agx_sync_isr(dev->os, cb_claim, &c))
        return AGX_EIO;
    if (!c.result)
        return AGX_OK;
    events0 = rk->gfx_events; /* written only by the claimed drain (or by bring-up before the hand-off) */
    do {
        /* one ring entry per interrupt-lock round trip, in order; cb_pop checks the owner each time, so a disarm stops the
         * consumption here instead of letting teardown's bounded wait run out while the firmware keeps posting */
        for (;;) {
            lost = !agx_sync_isr(dev->os, cb_pop, &c);
            if (lost || !c.result)
                break;
            st = agx_rtkit_handle(dev, c.item.w0, c.item.w1);
            if (st != AGX_OK && first == AGX_OK)
                first = st;
        }
        if (lost)
            break;
        requeue = tx_drain_queue(dev, rk); /* still under the claim: a disarm waits for this too */
        lost = !agx_sync_isr(dev->os, cb_release, &c);
    } while (!lost && !c.result);
    if (lost) {
        if (first == AGX_OK)
            first = AGX_EIO;
    } else {
        /* A kick that queued its word after tx_drain_queue's flush asked for a DPC that may have failed the claim (this drain
         * still held it): look again after the release, else the word waits for an unrelated event. A kick after this look
         * queues a DPC that claims. */
        if (!requeue)
            requeue = tx_recheck_after_release(dev, rk);
        if (requeue) /* after the release: a DPC queued earlier could run on another CPU, fail the claim and be wasted */
            agx_queue_dpc(dev->os);
    }
    if (gfx_events)
        *gfx_events = rk->gfx_events - events0;
    return first;
}

/* The ISR body of poll mode, inside agx_sync_isr (DIRQL, interrupt lock held): agx_rtkit_isr_pull checks the owner itself, so a disarm
 * that won the lock after the caller's peek leaves the FIFO alone. */
static void cb_poll_pull(void *p)
{
    struct rx_ctx *c = p;

    c->result = agx_rtkit_isr_pull(c->dev);
}

agx_status agx_rtkit_poll(agx_dev *dev, uint32_t *gfx_events)
{
    struct agx_rtkit *rk = dev->rtkit;
    struct rx_ctx c = {.dev = dev, .rk = rk};

    if (gfx_events)
        *gfx_events = 0;
    /* Unlocked peek (written only inside sync_isr callbacks): before the hand-off the timer touches nothing, not even the lock, which
     * the glue may not be able to take yet. A stale AGX_RX_BRINGUP just skips one tick; a stale AGX_RX_DPC is re-checked under the lock
     * by the pull and by the drain's claim. */
    if (rk == NULL || *(volatile const enum agx_rx_owner *)&rk->rx_owner != AGX_RX_DPC)
        return AGX_OK;
    if (!agx_sync_isr(dev->os, cb_poll_pull, &c))
        return AGX_EIO; /* the pull did not run: nothing popped; no drain either, its lock would be refused the same way */
    return agx_rtkit_dpc_drain(dev, gfx_events);
}

/* AGX_EIO: the interrupt lock refused the disarm (agx_os.sync_isr returned 0): the ISR and the DPC may still run, so the caller must
 * not unmap the windows. AGX_ETIMEDOUT: disarmed, but a DPC was still draining after AGX_RTKIT_DISARM_WAIT_US. */
agx_status agx_rtkit_rx_disarm(agx_dev *dev)
{
    struct agx_rtkit *rk = dev->rtkit;
    struct rx_ctx c = {.dev = dev, .rk = rk};

    if (rk == NULL)
        return AGX_OK;
    if (!agx_sync_isr(dev->os, cb_disarm, &c)) {
        agx_log(dev->os, "agx rtkit: disarm skipped, the interrupt lock was refused: the ISR and the DPC may still run\n");
        return AGX_EIO;
    }
    for (uint32_t waited = 0;; waited += AGX_MBOX_POLL_US) {
        if (!agx_sync_isr(dev->os, cb_idle, &c))
            return AGX_EIO;
        if (c.result)
            return AGX_OK;
        if (waited >= AGX_RTKIT_DISARM_WAIT_US) {
            agx_log(dev->os, "agx rtkit: a DPC was still draining after %u us\n", AGX_RTKIT_DISARM_WAIT_US);
            return AGX_ETIMEDOUT;
        }
        agx_udelay(dev->os, AGX_MBOX_POLL_US);
    }
}

agx_status agx_rtkit_gfx_init(agx_dev *dev, uint64_t block_addr)
{
    struct agx_rtkit *rk = dev->rtkit;
    struct rx_ctx c = {.dev = dev, .rk = rk};
    uint64_t m0, m1, init_word;
    agx_status st;

    if (rk == NULL || rk->rx_owner != AGX_RX_BRINGUP) /* this loop must be the only consumer of the outbox */
        return AGX_EINVAL;
    if (rk->state != AGX_RTKIT_ROLLCALL_DONE)
        return AGX_EIO;
    st = agx_rtkit_gfx_init_word_checked(block_addr, &init_word);
    if (st != AGX_OK) {
        agx_log(dev->os, "agx rtkit: init block 0x%llx outside firmware slot 2, not sent\n", (unsigned long long)block_addr);
        return st; /* nothing was sent and nothing was read: the outbox stays with bring-up */
    }
    agx_log(dev->os, "agx rtkit: init word 0x%llx on ep 0x20, waiting for the ready word\n", (unsigned long long)init_word);
    st = send(dev, AGX_RTKIT_EP_GFX_CMD, init_word);
    while (st == AGX_OK && !rk->gfx_ready) {
        st = agx_mbox_recv(dev, &m0, &m1, AGX_RTKIT_BOOT_TIMEOUT_US);
        if (st == AGX_OK)
            st = agx_rtkit_handle(dev, m0, m1);
    }
    if (st == AGX_OK)
        agx_log(dev->os, "agx rtkit: gfx ready word received, 0x89 ack sent on ep 0x21\n");
    /* ready word handled and acked: the DPC takes the outbox from here. A refused lock leaves the owner in AGX_RX_BRINGUP (the callback
     * did not run): report it, the DPC would never consume. */
    if (st == AGX_OK && !agx_sync_isr(dev->os, cb_handoff, &c))
        st = AGX_EIO;
    return st;
}

agx_status agx_rtkit_gfx_init_send(agx_dev *dev, uint64_t block_addr)
{
    struct agx_rtkit *rk = dev->rtkit;
    uint64_t init_word;
    agx_status st;

    if (rk == NULL || rk->rx_owner != AGX_RX_BRINGUP)
        return AGX_EINVAL;
    if (rk->state != AGX_RTKIT_ROLLCALL_DONE)
        return AGX_EIO;
    st = agx_rtkit_gfx_init_word_checked(block_addr, &init_word);
    if (st != AGX_OK) {
        agx_log(dev->os, "agx rtkit: init block 0x%llx outside firmware slot 2, not sent\n", (unsigned long long)block_addr);
        return st;
    }
    agx_log(dev->os, "agx rtkit: init word 0x%llx on ep 0x20, waiting for the ready word\n", (unsigned long long)init_word);
    return send(dev, AGX_RTKIT_EP_GFX_CMD, init_word);
}

agx_status agx_rtkit_gfx_wait_ready(agx_dev *dev, agx_dev *also)
{
    struct agx_rtkit *rk = dev->rtkit;
    uint64_t m0, m1;
    uint32_t waited = 0;
    agx_status st;

    if (rk == NULL || rk->rx_owner != AGX_RX_BRINGUP)
        return AGX_EINVAL;
    while (!rk->ready_seen) {
        if (agx_mbox_rx_ready(dev)) {
            st = agx_mbox_recv(dev, &m0, &m1, 0);
            if (st == AGX_OK)
                st = agx_rtkit_handle(dev, m0, m1);
            if (st != AGX_OK)
                return st;
            waited = 0;
            continue;
        }
        if (also != NULL && also->rtkit != NULL && also->rtkit->rx_owner == AGX_RX_BRINGUP && agx_mbox_rx_ready(also)) {
            if (agx_mbox_recv(also, &m0, &m1, 0) == AGX_OK)
                (void)agx_rtkit_handle(also, m0, m1);
            continue;
        }
        if (waited >= AGX_RTKIT_BOOT_TIMEOUT_US)
            return AGX_ETIMEDOUT;
        agx_udelay(dev->os, AGX_MBOX_POLL_US);
        waited += AGX_MBOX_POLL_US;
    }
    agx_log(dev->os, "agx rtkit: gfx ready word received, 0x89 ack deferred\n");
    return AGX_OK;
}

agx_status agx_rtkit_gfx_ack(agx_dev *dev)
{
    struct agx_rtkit *rk = dev->rtkit;
    struct rx_ctx c = {.dev = dev, .rk = rk};
    agx_status st;

    if (rk == NULL || rk->rx_owner != AGX_RX_BRINGUP)
        return AGX_EINVAL;
    if (!rk->ready_seen || rk->gfx_ready)
        return AGX_EIO;
    st = send(dev, AGX_RTKIT_EP_GFX_NOTES, AGX_RTKIT_GFX_ACK_WORD);
    if (st != AGX_OK)
        return st;
    rk->gfx_ready = 1;
    agx_log(dev->os, "agx rtkit: 0x89 ack sent on ep 0x21\n");
    if (!agx_sync_isr(dev->os, cb_handoff, &c))
        return AGX_EIO;
    return AGX_OK;
}

agx_status agx_rtkit_send_kick(agx_dev *dev, unsigned role, uint64_t word)
{
    struct agx_rtkit *rk = dev->rtkit;
    _Bool queued;
    agx_status st;

    if (rk == NULL || !rk->gfx_ready)
        return AGX_EINVAL;
    if (dev->sapt_fatal) /* a SAPT access violation is fatal and cannot be cleared: no more work goes to a faulted GPU */
        return AGX_EIO;
    if (role != 0) {
        agx_log(dev->os, "agx rtkit: kick for role %u, gfx1-asc has no mailbox in this driver\n", role);
        return AGX_EUNRESOLVED;
    }
    if (rk->trace)
        agx_log(dev->os, "agx rtkit role %u tx ep 0x%x word 0x%016llx (kick)\n", rk->trace - 1u, (unsigned)AGX_RTKIT_EP_GFX_NOTES, (unsigned long long)word);
    st = tx_try_or_queue(dev, rk, AGX_RTKIT_EP_GFX_NOTES, word, &queued);
    if (queued)
        agx_queue_dpc(dev->os); /* DISPATCH_LEVEL here; the DPC retries the full inbox, bounded */
    return st;
}

/* ---- suspend / resume of one GFX firmware inside one boot (`agxfw suspend` / `agxfw resume`, the task notes) ----
 * Nothing of ours is freed or reset: the callers keep every table, ring and pool. The firmware keeps its own state (the wake is a resume in place). */

/* A wait clock: real microseconds when the OS layer has a clock, else the polling steps and words counted so far. */
struct susp_clk {
    uint64_t t0;
    uint32_t steps;
};

static void clk_start(agx_dev *dev, struct susp_clk *c)
{
    c->t0 = dev->os->now_us ? dev->os->now_us(dev->os) : 0;
    c->steps = 0;
}

static uint32_t clk_us(agx_dev *dev, const struct susp_clk *c)
{
    return dev->os->now_us ? (uint32_t)(dev->os->now_us(dev->os) - c->t0) : c->steps * AGX_MBOX_POLL_US;
}

static void clk_wait_step(agx_dev *dev, struct susp_clk *c)
{
    agx_udelay(dev->os, AGX_MBOX_POLL_US);
    c->steps++;
}

#define SUSP_LOG_WORDS 6u /* words of a flood that are logged one by one */

/* One management request (type, state) and the wait for its ack of ack_type with the same low 16 bits. Words of other kinds are logged, counted and
 * (endpoints other than 0) served by the ordinary handler so a syslog entry is still acked. */
static agx_status susp_request(agx_dev *dev, unsigned role, const char *what, unsigned req_type, uint32_t state, unsigned ack_type, uint32_t wait_us,
                               uint64_t *ack_word, uint32_t *ack_us, uint32_t *other)
{
    uint64_t m0, m1;
    struct susp_clk clk;
    uint32_t skipped = 0;
    agx_status st = agx_mbox_send(dev, agx_rtkit_make(AGX_RTKIT_EP_MGMT, (uint8_t)req_type, state), AGX_RTKIT_EP_MGMT, AGX_RTKIT_SEND_TIMEOUT_US);

    if (st != AGX_OK) {
        agx_log(dev->os, "agxfw suspend role %u: %s 0x%x not sent (status %d)\n", role, what, state, (int)st);
        return st;
    }
    agx_log(dev->os, "agxfw suspend role %u: sent %s type %u state 0x%x word 0x%016llx\n", role, what, req_type, state,
            (unsigned long long)agx_rtkit_make(AGX_RTKIT_EP_MGMT, (uint8_t)req_type, state));
    clk_start(dev, &clk);
    *ack_word = 0;
    *ack_us = 0;
    for (;;) {
        if (agx_mbox_rx_ready(dev)) {
            (void)agx_mbox_recv(dev, &m0, &m1, 0);
            if ((m1 & AGX_RTKIT_EP_MASK) == AGX_RTKIT_EP_MGMT && agx_rtkit_msg_type(m0) == ack_type && (m0 & 0xffff) == (state & 0xffff)) {
                *ack_word = m0;
                *ack_us = clk_us(dev, &clk);
                agx_log(dev->os, "agxfw suspend role %u: %s ack word 0x%016llx after %u us (%u other word(s) before it)\n", role, what, (unsigned long long)m0, *ack_us,
                        skipped);
                return AGX_OK;
            }
            (*other)++;
            if (skipped++ < SUSP_LOG_WORDS)
                agx_log(dev->os, "agxfw suspend role %u: word 0x%016llx 0x%llx while waiting for the %s ack (after %u us)\n", role, (unsigned long long)m0,
                        (unsigned long long)m1, what, clk_us(dev, &clk));
            if ((m1 & AGX_RTKIT_EP_MASK) != AGX_RTKIT_EP_MGMT)
                (void)agx_rtkit_handle(dev, m0, m1);
            clk.steps++; /* no clock: a word costs a step, so a flood still ends */
            if (clk_us(dev, &clk) >= wait_us)
                break;
            continue;
        }
        if (clk_us(dev, &clk) >= wait_us)
            break;
        clk_wait_step(dev, &clk);
    }
    agx_log(dev->os, "agxfw suspend role %u: no %s ack within %u us (%u other word(s) seen)\n", role, what, wait_us, skipped);
    return AGX_ETIMEDOUT;
}

agx_status agx_rtkit_suspend(agx_dev *dev, unsigned role, unsigned flags, uint32_t ack_wait_us, struct agx_rtkit_susp *out)
{
    struct agx_rtkit *rk = dev != NULL ? dev->rtkit : NULL;

    if (rk == NULL || out == NULL || rk->rx_owner != AGX_RX_BRINGUP)
        return AGX_EINVAL; /* the outbox must be polled by this call alone: agx_rtkit_rx_disarm first */
    *out = (struct agx_rtkit_susp){0};
    out->ap_st = susp_request(dev, role, "AP_PWR_STATE quiesced", AGX_RTKIT_MGMT_AP_PWR_STATE, AGX_RTKIT_PWR_QUIESCED, AGX_RTKIT_MGMT_AP_PWR_STATE, ack_wait_us,
                              &out->ap_ack, &out->ap_ack_us, &out->other);
    if (out->ap_st != AGX_OK)
        return out->ap_st;
    if (flags & AGX_RTKIT_SUSPEND_AP_ONLY) {
        out->iop_st = AGX_OK;
        return AGX_OK;
    }
    out->iop_st = susp_request(dev, role, "IOP_PWR_STATE sleep", AGX_RTKIT_MGMT_IOP_PWR_STATE, AGX_RTKIT_PWR_SLEEP, AGX_RTKIT_MGMT_POWER_ACK, ack_wait_us,
                               &out->iop_ack, &out->iop_ack_us, &out->other);
    out->cpu_status = agx_rd32(dev->os, dev->asc_base + AGX_ASC_CPU_STATUS);
    out->idle_status = agx_rd32(dev->os, dev->asc_base + AGX_ASC_IDLE_STATUS);
    if (out->iop_st != AGX_OK)
        agx_log(dev->os, "agxfw suspend role %u: no sleep ack: CPU_STATUS 0x%x IDLE_STATUS 0x%x\n", role, out->cpu_status, out->idle_status);
    rk->state = AGX_RTKIT_WAIT_HELLO; /* what the next HELLO needs */
    return AGX_OK;
}

agx_status agx_asc_suspend_halt(agx_dev *dev, unsigned role, uint32_t idle_wait_us, struct agx_asc_susp_halt *out)
{
    uint32_t cc;
    struct susp_clk clk;

    if (dev == NULL || out == NULL)
        return AGX_EINVAL;
    *out = (struct agx_asc_susp_halt){0};
    clk_start(dev, &clk);
    for (;;) {
        out->idle_status = agx_rd32(dev->os, dev->asc_base + AGX_ASC_IDLE_STATUS);
        if ((out->idle_status & AGX_ASC_IDLE_STATUS_IDLE_MASK) != 0)
            break;
        if (clk_us(dev, &clk) >= idle_wait_us)
            break;
        clk_wait_step(dev, &clk);
    }
    out->idle_us = clk_us(dev, &clk);
    out->idle = (out->idle_status & AGX_ASC_IDLE_STATUS_IDLE_MASK) != 0;
    agx_asc_outbox_gate(dev, 0);
    dev->asc_started = 0;
    cc = agx_rd32(dev->os, dev->asc_base + AGX_ASC_CPU_CONTROL);
    out->cc0 = cc;
    cc &= ~AGX_ASC_CPU_CONTROL_RUN;
    agx_wr32(dev->os, dev->asc_base + AGX_ASC_CPU_CONTROL, cc);
    out->cc1 = agx_rd32(dev->os, dev->asc_base + AGX_ASC_CPU_CONTROL);
    cc &= ~AGX_ASC_CPU_CONTROL_BIT5;
    agx_wr32(dev->os, dev->asc_base + AGX_ASC_CPU_CONTROL, cc);
    out->cc2 = agx_rd32(dev->os, dev->asc_base + AGX_ASC_CPU_CONTROL);
    out->cpu_status = agx_rd32(dev->os, dev->asc_base + AGX_ASC_CPU_STATUS);
    agx_log(dev->os, "agxfw suspend role %u: halt: IDLE_STATUS 0x%x (%s after about %u us), CPU_CONTROL 0x%x -> 0x%x -> 0x%x, CPU_STATUS 0x%x, outbox gate off\n", role,
            out->idle_status, out->idle ? "idle" : "not idle", out->idle_us, out->cc0, out->cc1, out->cc2, out->cpu_status);
    return AGX_OK;
}

agx_status agx_rtkit_resume(agx_dev *dev, unsigned role, unsigned flags, uint32_t word_wait_us, struct agx_rtkit_resume *out)
{
    struct agx_rtkit *rk = dev != NULL ? dev->rtkit : NULL;
    struct rx_ctx c = {.dev = dev, .rk = rk};
    uint64_t m0, m1;
    uint32_t cc;
    struct susp_clk clk, since;
    uint32_t flood = 0;
    agx_status st;

    if (rk == NULL || out == NULL || rk->rx_owner != AGX_RX_BRINGUP)
        return AGX_EINVAL;
    *out = (struct agx_rtkit_resume){0};
    /* what agx_asc_start writes: the outbox line as the boot had it (gated in late mode, the hand-off below enables it), then RUN only if it is clear */
    agx_asc_outbox_gate(dev, !dev->asc_outbox_late);
    cc = agx_rd32(dev->os, dev->asc_base + AGX_ASC_CPU_CONTROL);
    out->cc0 = cc;
    if (!(cc & AGX_ASC_CPU_CONTROL_RUN)) {
        agx_wr32(dev->os, dev->asc_base + AGX_ASC_CPU_CONTROL, cc | AGX_ASC_CPU_CONTROL_RUN);
        agx_log(dev->os, "agxfw resume role %u: RUN cpu_control 0x%x -> 0x%x\n", role, cc, cc | AGX_ASC_CPU_CONTROL_RUN);
    } else {
        agx_log(dev->os, "agxfw resume role %u: RUN already set, cpu_control 0x%x\n", role, cc);
    }
    dev->asc_started = 1;
    rk->state = AGX_RTKIT_WAIT_HELLO;
    rk->announced = 0;
    rk->stash_valid = 0;
    if (!(flags & AGX_RTKIT_RESUME_NO_WAKE)) {
        st = agx_mbox_send(dev, agx_rtkit_make(AGX_RTKIT_EP_MGMT, AGX_RTKIT_MGMT_IOP_PWR_STATE, AGX_RTKIT_PWR_WAKE), AGX_RTKIT_EP_MGMT, AGX_RTKIT_SEND_TIMEOUT_US);
        if (st != AGX_OK) {
            agx_log(dev->os, "agxfw resume role %u: wake word not sent (status %d)\n", role, (int)st);
            return st;
        }
        agx_log(dev->os, "agxfw resume role %u: sent IOP_PWR_STATE 0x%x word 0x%016llx\n", role, AGX_RTKIT_PWR_WAKE,
                (unsigned long long)agx_rtkit_make(AGX_RTKIT_EP_MGMT, AGX_RTKIT_MGMT_IOP_PWR_STATE, AGX_RTKIT_PWR_WAKE));
    }
    /* the handshake: HELLO in, HELLO_ACK out, roll-call replies until the done bit; every word is logged, an order other than the boot's is accepted */
    clk_start(dev, &clk);   /* since the wake word */
    clk_start(dev, &since); /* since the last word */
    while (rk->state != AGX_RTKIT_ROLLCALL_DONE) {
        if (clk_us(dev, &clk) >= 4u * word_wait_us) {
            agx_log(dev->os, "agxfw resume role %u: handshake not done after %u us, state %d, %u word(s)\n", role, clk_us(dev, &clk), rk->state, out->words);
            return AGX_ETIMEDOUT;
        }
        if (!agx_mbox_rx_ready(dev)) {
            if (clk_us(dev, &since) >= word_wait_us) {
                agx_log(dev->os, "agxfw resume role %u: no word within %u us, handshake state %d (CPU_STATUS 0x%x IDLE_STATUS 0x%x)\n", role, word_wait_us, rk->state,
                        agx_rd32(dev->os, dev->asc_base + AGX_ASC_CPU_STATUS), agx_rd32(dev->os, dev->asc_base + AGX_ASC_IDLE_STATUS));
                return AGX_ETIMEDOUT;
            }
            clk_wait_step(dev, &since);
            continue;
        }
        (void)agx_mbox_recv(dev, &m0, &m1, 0);
        if (flood++ < SUSP_LOG_WORDS * 4)
            agx_log(dev->os, "agxfw resume role %u: word 0x%016llx 0x%llx after %u us (state %d)\n", role, (unsigned long long)m0, (unsigned long long)m1,
                    clk_us(dev, &clk), rk->state);
        clk_start(dev, &since);
        out->words++;
        st = agx_rtkit_handle(dev, m0, m1);
        if (st != AGX_OK)
            agx_log(dev->os, "agxfw resume role %u: word handled with status %d, kept going\n", role, (int)st);
    }
    out->hello_us = clk_us(dev, &clk);
    st = boot_tail(dev, rk, flags);
    if (st != AGX_OK)
        return st;
    /* the settle window: words behind the handshake (acks, a GFX ready word, syslog) are served and logged, nothing is waited for beyond it */
    clk_start(dev, &since);
    for (flood = 0; clk_us(dev, &since) < AGX_RTKIT_RESUME_SETTLE_US;) {
        if (agx_mbox_rx_ready(dev)) {
            (void)agx_mbox_recv(dev, &m0, &m1, 0);
            out->words++;
            since.steps++; /* no clock: a word costs a step */
            if (flood++ < SUSP_LOG_WORDS * 4)
                agx_log(dev->os, "agxfw resume role %u: late word 0x%016llx 0x%llx\n", role, (unsigned long long)m0, (unsigned long long)m1);
            if (rk->ready_seen && m0 == AGX_RTKIT_GFX_READY_WORD && (m1 & AGX_RTKIT_EP_MASK) == AGX_RTKIT_EP_GFX_CMD)
                out->gfx_ready_word = 1;
            st = agx_rtkit_handle(dev, m0, m1);
            if (st != AGX_OK)
                agx_log(dev->os, "agxfw resume role %u: late word handled with status %d, kept going\n", role, (int)st);
            continue;
        }
        clk_wait_step(dev, &since);
    }
    out->cpu_status = agx_rd32(dev->os, dev->asc_base + AGX_ASC_CPU_STATUS);
    out->idle_status = agx_rd32(dev->os, dev->asc_base + AGX_ASC_IDLE_STATUS);
    if (flags & AGX_RTKIT_RESUME_GFX_INIT) {
        agx_log(dev->os, "agxfw resume role %u: handshake done, outbox kept for the GFX init / ready / ack steps\n", role);
        return AGX_OK;
    }
    /* hand the outbox back to the ISR / DPC consumer exactly as the boot's hand-off did, with every ring index of ours untouched */
    if (!agx_sync_isr(dev->os, cb_handoff, &c))
        return AGX_EIO;
    agx_log(dev->os, "agxfw resume role %u: handshake done, outbox handed back, CPU_STATUS 0x%x IDLE_STATUS 0x%x\n", role, out->cpu_status, out->idle_status);
    return AGX_OK;
}

/* The experiment of `agxfw resume ... 8`: forget the boot's ready word, so that agx_rtkit_gfx_init_send / agx_rtkit_gfx_wait_ready / agx_rtkit_gfx_ack run again. */
void agx_rtkit_gfx_reinit_begin(agx_dev *dev)
{
    struct agx_rtkit *rk = dev->rtkit;

    rk->ready_seen = 0;
    rk->gfx_ready = 0;
    rk->defer_ack = 1;
}

/* Give the outbox back to the ISR / DPC, as the end of agx_rtkit_resume does, for a role whose handshake ran with AGX_RTKIT_RESUME_GFX_INIT but which got no init word. */
agx_status agx_rtkit_rx_handback(agx_dev *dev)
{
    struct agx_rtkit *rk = dev->rtkit;
    struct rx_ctx c = {.dev = dev, .rk = rk};

    return agx_sync_isr(dev->os, cb_handoff, &c) ? AGX_OK : AGX_EIO;
}

agx_status agx_rtkit_ap_on(agx_dev *dev, unsigned role, uint32_t ack_wait_us, uint32_t *ack_us)
{
    uint64_t ack = 0;
    uint32_t other = 0;
    agx_status st;

    if (dev == NULL || dev->rtkit == NULL || dev->rtkit->rx_owner != AGX_RX_BRINGUP)
        return AGX_EINVAL;
    st = susp_request(dev, role, "AP_PWR_STATE on", AGX_RTKIT_MGMT_AP_PWR_STATE, AGX_RTKIT_AP_PWR_ON, AGX_RTKIT_MGMT_AP_PWR_STATE, ack_wait_us, &ack, ack_us, &other);
    if (st != AGX_OK)
        return st;
    dev->rtkit->state = AGX_RTKIT_ROLLCALL_DONE;
    dev->asc_started = 1; /* the disarm before the suspend cleared it */
    return agx_rtkit_rx_handback(dev);
}
