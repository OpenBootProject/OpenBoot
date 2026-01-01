// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <string.h>
#include "fake_fw.h"
#include "agx_chan.h"
#include "agx_fwinit.h"
#include "agx_fwring.h"
#include "agx_regs.h"
#include "agx_rtkit.h"
#include "fake_uat_walk.h"

#define PENDING_ONE 0x100000u /* OUTBOX0_CTRL bits[23:20] = 1 */

static struct fake_fw *actives[2]; /* [0] fake_fw_attach, [1] fake_fw_attach2 */
static void (*chained)(fake_os *f, uint64_t addr);
static unsigned seq;
static uint64_t *handoff_q8;

void fake_fw_set_handoff(uint64_t *q8)
{
    handoff_q8 = q8;
}

static void fw_push(struct fake_fw *fw, uint64_t w0, uint64_t w1)
{
    if (fw->qn == FAKE_FW_QUEUE) { /* cannot happen in this script; a full queue is a script bug, not a test input */
        fw->protocol_errors++;
        return;
    }
    fw->q[fw->qn][0] = w0;
    fw->q[fw->qn][1] = w1;
    fw->qn++;
}

/* The firmware's view of a GPU VA: through the UAT tables the host programmed (ctx AGX_UAT_CTX_FW), then the fake PA back to host memory.
 * The range may cross a 16 KiB page (a 0x48-byte ring entry can) as long as it stays inside the one coherent block the resource lives in,
 * which is how the host maps it (one allocation, mapped back to back). NULL when any step fails. */
static void *gpu_ptr(struct fake_fw *fw, uint64_t va, size_t bytes)
{
    uint64_t page = va & ~(uint64_t)(AGX_FWINIT_PAGE - 1), pa;

    if (!fake_uat_walk(fw->uat, AGX_UAT_CTX_FW, page, &pa, NULL))
        return NULL;
    return fake_os_pa_to_va(fw->f, pa + (va - page), bytes);
}

static uint64_t rd_qw(const void *p, size_t off)
{
    uint64_t v;

    memcpy(&v, (const uint8_t *)p + off, sizeof v);
    return v;
}

/* the state block the init block names, NULL (counted) when it cannot be followed */
static const uint8_t *state_block(struct fake_fw *fw)
{
    const uint8_t *init = gpu_ptr(fw, agx_fwcpu_init_va(fw->init_va), AGX_INIT_QWORDS * 8);
    const uint8_t *sb = init ? gpu_ptr(fw, rd_qw(init, AGX_INIT_Q_SHARED_STATE * 8), AGX_CHAN_STATE_BLOCK_BYTES) : NULL;

    if (!sb)
        fw->ring_errors++;
    return sb;
}

/* one type-1 entry on the event ring (+0x1c0/+0x1c8), bit `bit` of the 128-bit mask set (bit < 0: zero mask) */
static void post_event(struct fake_fw *fw, const uint8_t *sb, int bit)
{
    volatile uint32_t *ehdr = gpu_ptr(fw, rd_qw(sb, AGX_CHAN_RINGTAB_EVENT_HDR), 0x30);
    uint8_t *eent = gpu_ptr(fw, rd_qw(sb, AGX_CHAN_RINGTAB_EVENT_BASE), AGX_CHAN_SLOTS * AGX_FWRING_ENTRY);
    uint32_t w;

    if (!ehdr || !eent || (w = ehdr[8]) >= AGX_CHAN_SLOTS) {
        fw->ring_errors++;
        return;
    }
    memset(eent + (size_t)w * AGX_FWRING_ENTRY, 0, AGX_FWRING_ENTRY);
    eent[(size_t)w * AGX_FWRING_ENTRY] = AGX_FWR_TYPE_STAMPS; /* dword 0 = 1; mask dwords +4..+0x10, item count +0x14 = 0 */
    if (bit >= 0)
        eent[(size_t)w * AGX_FWRING_ENTRY + 4 + bit / 8] = (uint8_t)(1u << (bit % 8));
    __sync_synchronize();
    ehdr[8] = (w + 1) & (AGX_CHAN_SLOTS - 1);
    fw->events_posted++;
}

static uint32_t rd_dw(const void *p, size_t off)
{
    uint32_t v;

    memcpy(&v, (const uint8_t *)p + off, sizeof v);
    return v;
}

/* Stage A: a CL DataMaster kick (see fake_fw.h) */
static void dm_kick(struct fake_fw *fw)
{
    const uint8_t *sb, *d, *ents;
    volatile uint32_t *rd, *cfi, *wr;
    uint32_t n;

    fw->dm_kicks++;
    if (!fw->uat || !(sb = state_block(fw)))
        return;
    d = sb + AGX_CHAN_DM_DESC_BASE + AGX_CHAN_DM_DESC_STRIDE * (AGX_DM_TYPES * 0 + AGX_DM_CL); /* i = 3k + j, k = 0 */
    rd = gpu_ptr(fw, rd_qw(d, 0), 4);
    cfi = gpu_ptr(fw, rd_qw(d, 8), 4);
    wr = gpu_ptr(fw, rd_qw(d, 0x10), 4);
    ents = gpu_ptr(fw, rd_qw(d, 0x18), AGX_CHAN_SLOTS * sizeof(agx_dm_entry));
    if (!rd || !cfi || !wr || !ents || *wr >= AGX_CHAN_SLOTS || *rd >= AGX_CHAN_SLOTS) {
        fw->ring_errors++;
        return;
    }
    for (n = *rd; n != *wr; n = (n + 1) & (AGX_CHAN_SLOTS - 1)) {
        const uint8_t *e = ents + (size_t)n * sizeof(agx_dm_entry);
        uint8_t *p = gpu_ptr(fw, rd_qw(e, 8), AGX_CHAN_STATE_BYTES);
        uint8_t *h = p ? gpu_ptr(fw, rd_qw(p, 0), 0x70) : NULL;
        uint32_t end = (uint32_t)e[0x14] | (uint32_t)e[0x15] << 8, nn = h ? rd_dw(h, AGX_CHAN_HDR_N) : 0;
        const uint8_t *arr = h ? gpu_ptr(fw, rd_qw(p, 8), (size_t)nn * 8) : NULL;

        if (!arr || rd_dw(e, 0x10) != AGX_DM_CL || nn == 0 || end >= nn || rd_dw(h, 0) >= nn) {
            fw->ring_errors++;
            continue;
        }
        for (uint32_t i = rd_dw(h, 0); i != end; i = (i + 1) % nn) {
            const uint8_t *r = gpu_ptr(fw, rd_qw(arr, 8 * i), 0x88);

            if (!r || rd_qw(r, 0) != AGX_KSM_REC_CFG) {
                fw->ring_errors++;
                continue;
            }
            fw->cfg_records++;
            fw->ksm_q = r[0x18];
            fw->ksm_qfwva = rd_qw(r, 0x10);
        }
        memcpy(p + 0x1c, &end, 4);
        memcpy(h + 0x30, &end, 4);
        __sync_synchronize();
        memcpy(h, &end, 4);
        fw->dm_entries++;
    }
    *cfi = *wr;
    __sync_synchronize();
    *rd = *wr;
}

/* Stage B: count kick entries of queue q behind an addKicks pair (see fake_fw.h) */
static void add_kicks(struct fake_fw *fw, uint32_t q, uint64_t count)
{
    const uint8_t *sb;

    if (!fw->uat || !(sb = state_block(fw)))
        return;
    if (!fw->ksm_ts)
        fw->ksm_ts = 1;
    for (; count; count--, fw->ksm_ts++) {
        const uint8_t *k = fw->ksm_qfwva && q == fw->ksm_q ?
                           gpu_ptr(fw, fw->ksm_qfwva + (fw->ksm_ts & 0xff) * AGX_KSM_ENTRY_BYTES, AGX_KSM_ENTRY_BYTES) : NULL;
        const uint8_t *r = k ? gpu_ptr(fw, rd_qw(k, 0x10), AGX_KSM_NOP_BYTES) : NULL;
        _Bool cl = r && rd_dw(r, 0) == AGX_KSM_REC_CL;
        uint8_t *stamp;

        /* a type-3 record: the stamp block sits at +0xf40 (A), +0xf50 (value), +0xf54 (index); the record must name a notifier whose
         * threshold word is reachable, and the channel state a time-stamp queue that points at itself (section E of the CL tables) */
        if (cl) {
            const uint8_t *p = gpu_ptr(fw, rd_qw(k, 0x18), 0x80);
            const uint8_t *tsq = p ? gpu_ptr(fw, rd_qw(p, 0x10), 0x18) : NULL;
            const uint8_t *nt;

            r = gpu_ptr(fw, rd_qw(k, 0x10), AGX_KSM_CL_BYTES);
            nt = r ? gpu_ptr(fw, rd_qw(r, 0x10), 0x100) : NULL;
            if (!r || !nt || !tsq || rd_qw(tsq, 8) != rd_qw(p, 0x10) || !gpu_ptr(fw, rd_qw(nt, 0), 4) || rd_dw(r, 0xc) >= 64) {
                fw->ring_errors++;
                return;
            }
        }
        stamp = r ? gpu_ptr(fw, rd_qw(r, cl ? 0xf40 : 4), 4) : NULL;
        if (!stamp || (rd_qw(k, 0) & 3) != 2 || (!cl && rd_dw(r, 0) != AGX_KSM_REC_NOP) || ((rd_qw(k, 0) >> 2) & 0xffffffffffULL) != fw->ksm_ts ||
            rd_dw(r, cl ? 0xf54 : 0x18) >= AGX_KSM_NQ) {
            fw->ring_errors++;
            return;
        }
        if (cl) {
            memcpy(stamp, r + 0xf50, 4);
            __sync_synchronize();
            post_event(fw, sb, (int)rd_dw(r, 0xf54));
            fw_push(fw, 0x42ULL << 48, AGX_RTKIT_EP_GFX_CMD);
            fw->cl_skips++;
            continue;
        }
        memcpy(stamp, r + 0x14, 4);
        __sync_synchronize();
        post_event(fw, sb, (int)rd_dw(r, 0x18));
        fw_push(fw, 0x42ULL << 48, AGX_RTKIT_EP_GFX_CMD);
        fw->nops++;
    }
}

/* A devctl kick (0x84000000000011 on ep 0x21) after the ready word. What the firmware does with it, from the state block alone (G-2 3.5
 * [PROVEN]: the slots +0x1a0/+0x1a8/+0x1b0 hold the GPU VAs of the ring's read, cfi and write words; vendor function:50 and
 * vendor function:1691 order): read the tail, consume read..tail, store cfi := tail, then read := tail; then post one type-1 event
 * entry with a zero bitmap through +0x1c0/+0x1c8 (G-3 sec 2 [PROVEN] layout). What the entry would answer is not modelled: the scripted
 * firmware only proves that the host's ring slots are the ones a firmware can follow. */
static void devctl_kick(struct fake_fw *fw)
{
    const uint8_t *sb;
    volatile uint32_t *rd, *cfi, *wr;
    const uint8_t *recs;
    uint32_t tail, n;

    fw->devctl_kicks++;
    if (!fw->uat || !(sb = state_block(fw)))
        return;
    rd = gpu_ptr(fw, rd_qw(sb, AGX_CHAN_RINGTAB_CONSUMER_PTR), 4);
    cfi = gpu_ptr(fw, rd_qw(sb, AGX_CHAN_RINGTAB_CFI_PTR), 4);
    wr = gpu_ptr(fw, rd_qw(sb, AGX_CHAN_RINGTAB_TAIL_PTR), 4);
    recs = gpu_ptr(fw, rd_qw(sb, AGX_CHAN_RINGTAB_CMD_BASE), AGX_CHAN_SLOTS * sizeof(agx_devctl_entry));
    if (!rd || !cfi || !wr || !recs) {
        fw->ring_errors++;
        return;
    }
    tail = *wr;
    if (tail >= AGX_CHAN_SLOTS || *rd >= AGX_CHAN_SLOTS) { /* indices are u8 values: anything else is not a ring we can follow */
        fw->ring_errors++;
        return;
    }
    for (n = *rd; n != tail; n = (n + 1) & (AGX_CHAN_SLOTS - 1)) {
        memcpy(&fw->last_opcode, recs + (size_t)n * sizeof(agx_devctl_entry), sizeof fw->last_opcode);
        fw->devctl_entries++;
    }
    *cfi = tail;
    __sync_synchronize();
    *rd = tail;
    post_event(fw, sb, -1);
}

/* One complete host item. */
static void host_word(struct fake_fw *fw, uint64_t w0, uint64_t w1)
{

    uint32_t ep = (uint32_t)(w1 & AGX_RTKIT_EP_MASK);

    if (fw->nsent < sizeof fw->sent / sizeof fw->sent[0]) {
        fw->sent[fw->nsent][0] = w0;
        fw->sent[fw->nsent][1] = w1;
    }
    fw->nsent++;
    if (ep == AGX_RTKIT_EP_MGMT) {
        switch (agx_rtkit_msg_type(w0)) {
        case AGX_RTKIT_MGMT_HELLO_ACK:
            if (fw->stage != 1 || w0 != AGX_RTKIT_HELLO_ACK_WORD) {
                fw->protocol_errors++;
                return;
            }
            /* group 1, bits 0 and 1 = eps 0x20 and 0x21, done bit ( [PROVEN]) */
            fw_push(fw, (8ULL << 52) | (1ULL << 32) | 3 | AGX_RTKIT_ROLLCALL_DONE_BIT, AGX_RTKIT_EP_MGMT);
            fw->stage = 2;
            return;
        case AGX_RTKIT_MGMT_EP_ROLLCALL:
            if (fw->stage != 2)
                fw->protocol_errors++;
            return;
        case AGX_RTKIT_MGMT_START_EP: {
            uint32_t sep = (uint32_t)((w0 >> 32) & 0xff);

            if (fw->stage != 2 || (sep != AGX_RTKIT_EP_GFX_CMD && sep != AGX_RTKIT_EP_GFX_NOTES))
                fw->protocol_errors++;
            else
                fw->started_eps |= 1u << (sep - AGX_RTKIT_EP_GFX_CMD);
            return;
        }
        case AGX_RTKIT_MGMT_AP_PWR_STATE:
            if (fw->pwr_ack && fw->stage == 3 && (w0 & 0xffff) == 0x10) { /* Task E: the quiesce after the ready word */
                fw_push(fw, (0xbULL << 52) | (w0 & 0xffff), AGX_RTKIT_EP_MGMT);
                fw->ap_quiesced++;
                return;
            }
            if (fw->stage != 2)
                fw->protocol_errors++;
            return;
        case AGX_RTKIT_MGMT_IOP_PWR_STATE:
            if ((w0 & 0xffff) == 0x220) { /* the wake word */
                fw->wakes++;
                fw->wake_stage = fw->stage;
                if (fw->stage == 5) {
                    fw_push(fw, (7ULL << 52) | 0x220, AGX_RTKIT_EP_MGMT);
                    fw_push(fw, (1ULL << 52) | (12ULL << 16) | 11, AGX_RTKIT_EP_MGMT);
                    fw->stage = 1;
                }
                return;
            }
            if (fw->pwr_ack && fw->stage == 3 && fw->ap_quiesced) {
                fw_push(fw, (7ULL << 52) | (w0 & 0xffff), AGX_RTKIT_EP_MGMT);
                fw->iop_quiesced++;
                return;
            }
            fw->protocol_errors++;
            return;
        default:
            fw->protocol_errors++;
            return;
        }
    }
    if (ep == AGX_RTKIT_EP_GFX_CMD) {
        if ((w0 & ~AGX_RTKIT_GFX_INIT_ADDR_MASK) == AGX_RTKIT_GFX_INIT_WORD && fw->stage == 2 && fw->started_eps == 3 &&
            fw->init_words == 0) {
            fw->init_va = w0 & AGX_RTKIT_GFX_INIT_ADDR_MASK;
            fw->init_words++;
            if (!fw->no_ready)
                fw_push(fw, AGX_RTKIT_GFX_READY_WORD, AGX_RTKIT_EP_GFX_CMD);
            fw->stage = 3;
        } else {
            fw->protocol_errors++;
        }
        return;
    }
    if (ep == AGX_RTKIT_EP_GFX_NOTES && w0 == AGX_RTKIT_GFX_ACK_WORD && fw->stage == 3) {
        if (fw->acks++ == 0) {
            fw->ack_seq = ++seq;
            if (handoff_q8 != NULL && fw == actives[0])
                *handoff_q8 = (*handoff_q8 & ~0xffffull) | (((*handoff_q8 & 0xffffull) + 1) & 0xffffull);
        }
        return;
    }
    if (ep == AGX_RTKIT_EP_GFX_NOTES && w0 == AGX_KICK_DEVCTL && fw->stage == 3) {
        devctl_kick(fw);
        return;
    }
    if (ep == AGX_RTKIT_EP_GFX_NOTES && w0 == AGX_KICK_DM(0, AGX_DM_CL) && fw->stage == 3) {
        dm_kick(fw);
        return;
    }
    if (ep == AGX_RTKIT_EP_GFX_NOTES && w0 == AGX_KICK_KSM_WAKE && fw->stage == 3) {
        fw->wake_kicks++;
        return;
    }
    fw->protocol_errors++;
}

/* Look at the host writes since the last look. */
static void scan_writes(struct fake_fw *fw)
{
    size_t n;
    const struct fake_os_write *w = fake_os_writes(fw->f, &n);

    for (; fw->scanned < n; fw->scanned++) {
        const struct fake_os_write *e = &w[fw->scanned];

        if (e->addr == fw->asc + AGX_ASC_CPU_CONTROL && (e->value & AGX_ASC_CPU_CONTROL_RUN) && fw->stage == 0) {
            if (fw->halted && fw->run_dead) {
                fw->ignored_runs++; /* RUN does nothing: the core is still halted */
                continue;
            }
            if (fw->wake_pending) {
                fw->wake_pending = 0;
                fw->stage = 5; /* quiesced: waits for the wake word */
            } else {
                fw_push(fw, (1ULL << 52) | (12ULL << 16) | 11, AGX_RTKIT_EP_MGMT); /* HELLO min 11 max 12 */
                fw->stage = 1;
            }
            fw->halted = 0;
            fw->runs++;
        } else if (e->addr == fw->asc + AGX_ASC_CPU_CONTROL && !(e->value & AGX_ASC_CPU_CONTROL_RUN) && fw->halt_mode == 1 && fw->stage != 0) {
            fw->wake_pending = fw->wake_mode == 1 && fw->iop_quiesced;
            fw->halts++; /* the halt candidate: the script stops, nothing the firmware had queued is left, the endpoints forget their start */
            fw->halted = 1;
            fw->cpu_status = 0x6d;
            fw->stage = 0;
            fw->qn = 0;
            fw->init_words = 0;
            fw->started_eps = 0;
            fw->ap_quiesced = fw->iop_quiesced = 0;
            fw->pend_w0 = 0;
        } else if (e->addr == fw->asc + AGX_ASC_INBOX0_DATA0) {
            fw->pend_w0 = e->value;
        } else if (e->addr == fw->asc + AGX_ASC_INBOX0_DATA1) {
            host_word(fw, fw->pend_w0, e->value);
        } else if (fw->gfx && e->addr == fw->gfx + AGX_KSM_DOORBELL_A_OFF) {
            fw->pend_4090 = e->value;
        } else if (fw->gfx && e->addr == fw->gfx + AGX_KSM_DOORBELL_B_OFF &&
                   (fw->pend_4090 & ~(0x7fULL << 44)) == 0x20080000021018ULL) {
            add_kicks(fw, (uint32_t)(fw->pend_4090 >> 44) & 0x7f, e->value);
        }
    }
}

static void fw_one(struct fake_fw *fw, fake_os *f, uint64_t addr)
{
    if (fw == NULL || fw->f != f)
        return;
    if (fw->halt_mode == 1 && (addr == fw->asc + AGX_ASC_IDLE_STATUS || addr == fw->asc + AGX_ASC_CPU_STATUS))
        scan_writes(fw);
    if (fw->halt_mode == 1 && fw->cpu_status && addr == fw->asc + AGX_ASC_CPU_STATUS)
        fake_os_set32(f, addr, fw->cpu_status); /* the halt write is seen before the status read that follows it (a host without a udelay hook never runs the scan elsewhere) */
    if (fw->halt_mode == 2 && addr == fw->asc + AGX_ASC_CPU_CONTROL) {
        fake_os_set32(f, addr, fake_os_get32(f, addr) | AGX_ASC_CPU_CONTROL_RUN); /* an ASC that does not halt */
        return;
    }
    if (fw->halt_mode == 1 && addr == fw->asc + AGX_ASC_IDLE_STATUS) {
        fake_os_set32(f, addr, fw->halted && !fw->idle_never ? 1u : 0u);
        return;
    }
    if (addr == fw->asc + AGX_ASC_OUTBOX0_CTRL) {
        scan_writes(fw);
        if (fw->qn) {
            fake_os_set64(f, fw->asc + AGX_ASC_OUTBOX0_DATA0, fw->q[0][0]);
            fake_os_set64(f, fw->asc + AGX_ASC_OUTBOX0_DATA1, fw->q[0][1]);
            fake_os_set32(f, fw->asc + AGX_ASC_OUTBOX0_CTRL, (fake_os_get32(f, fw->asc + AGX_ASC_OUTBOX0_CTRL) & 1u) | PENDING_ONE);
        } else {
            fake_os_set32(f, fw->asc + AGX_ASC_OUTBOX0_CTRL, fake_os_get32(f, fw->asc + AGX_ASC_OUTBOX0_CTRL) & 1u);
        }
    } else if (addr == fw->asc + AGX_ASC_OUTBOX0_DATA0 && fw->qn) {
        if (fw->q[0][0] == AGX_RTKIT_GFX_READY_WORD && fw->q[0][1] == AGX_RTKIT_EP_GFX_CMD && !fw->ready_pop_seq)
            fw->ready_pop_seq = ++seq;
        memmove(fw->q[0], fw->q[1], sizeof fw->q[0] * (fw->qn - 1)); /* the read pops the word */
        fw->qn--;
    }
}

static void fw_hook(fake_os *f, uint64_t addr)
{
    if (chained)
        chained(f, addr);
    fw_one(actives[0], f, addr);
    fw_one(actives[1], f, addr);
}

/* Time passes while the host waits in udelay: the firmware looks at the host's words then too (a poll loop of host memory reads has no
 * outbox read in it). The same scan the outbox read does, so no word is handled twice or out of order. */
static void udelay_hook(fake_os *f)
{
    for (unsigned i = 0; i < 2; i++)
        if (actives[i] != NULL && actives[i]->f == f)
            scan_writes(actives[i]);
}

void fake_fw_attach(struct fake_fw *fw, fake_os *f, uint64_t asc_base)
{
    memset(fw, 0, sizeof *fw);
    fw->f = f;
    fw->asc = asc_base;
    fw->scanned = f->nwrites;
    chained = f->on_read == fw_hook ? chained : f->on_read;
    actives[0] = fw;
    actives[1] = NULL;
    seq = 0;
    f->on_read = fw_hook;
    f->on_udelay = udelay_hook;
}

void fake_fw_attach2(struct fake_fw *fw, fake_os *f, uint64_t asc_base)
{
    memset(fw, 0, sizeof *fw);
    fw->f = f;
    fw->asc = asc_base;
    fw->scanned = f->nwrites;
    actives[1] = fw;
}

void fake_fw_reset(struct fake_fw *fw)
{
    fw->run_dead = 0;
    fw->cpu_status = 0x6a;
}

void fake_fw_log_reset(struct fake_fw *fw)
{
    for (unsigned i = 0; i < 2; i++) /* both instances see every write before the log is dropped, and both start again from its beginning */
        if (actives[i] != NULL && actives[i]->f == fw->f)
            scan_writes(actives[i]);
    fw->f->nwrites = 0;
    for (unsigned i = 0; i < 2; i++)
        if (actives[i] != NULL && actives[i]->f == fw->f)
            actives[i]->scanned = 0;
    fw->scanned = 0;
}

void fake_fw_detach(struct fake_fw *fw)
{
    if (fw == actives[1]) {
        actives[1] = NULL;
        return;
    }
    if (fw->f != NULL) {
        fw->f->on_read = NULL;
        fw->f->on_udelay = NULL;
    }
    actives[0] = actives[1] = NULL;
    chained = NULL;
    handoff_q8 = NULL;
}

static uint64_t bar_rd(const uint8_t *b, size_t o, unsigned n)
{
    uint64_t v = 0;
    for (unsigned i = n; i-- > 0;)
        v = v << 8 | b[o + i];
    return v;
}

int fake_fw_barrier_eval(const void *rec, uint32_t stamp_word, uint8_t q_state, uint64_t q_last_key, uint64_t default_time,
                         int32_t *c_slot, int have_waiter, uint32_t waiter_34, uint64_t *dm_word, int *dm_emitted)
{
    const uint8_t *b = rec;
    *dm_emitted = 0;
    uint32_t value = (uint32_t)bar_rd(b, 0x18, 4);
    uint64_t ts = bar_rd(b, 0x0c, 8);
    if ((int32_t)(value - stamp_word) < 1)
        return 1;
    uint64_t last = q_state == 1 ? q_last_key : default_time + 0xffffffffffull;
    if (((last - ts) >> 39 & 1) == 0) {
        int32_t old = *c_slot;
        *c_slot = -2;
        if (old != -2) {
            *dm_word = ((uint64_t)(uint32_t)old << 32) | 0x40000d0000ull;
            *dm_emitted = 1;
        }
        return 1;
    }
    return have_waiter ? waiter_34 != 0 : 0;
}
