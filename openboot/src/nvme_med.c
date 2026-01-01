/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* vANS mediator, register file, info page and admin emulation. See nvme_med.h. Pure: only memcpy and memset. Every guest admin
 * command is answered here and never reaches the hardware ops. The IO submit path is nvme_med_io.c; the completion walk
 * is (the IOCQ doorbell stays an ignored write until then). */

#include "string.h"
#include "nvme_med.h"
#ifndef DBG_HOST
#include "dbg/dbg_config.h" /* NVME_NO_WRITE comes from build/dbg_cfg.h in the firmware: a bare #ifdef below must see it */
#endif

#define CC_EN 1u
#define CC_SHN_SHIFT 14
#define CC_SHN_MASK 3u
#define CSTS_RDY 1u
#define CSTS_CFS 2u
#define CSTS_SHST_SHIFT 2
#define SHST_OCCURRING 1u
#define SHST_COMPLETE 2u

#define MED_PAGE 4096u
#define MED_MDTS_BYTES (1024u * 1024u)
#define NVME_ASQE_BYTES 64u
#define NVME_ACQE_BYTES 16u
#define NVME_SQE_BYTES 64u

#define ADM_DELETE_SQ 0x00u
#define ADM_CREATE_SQ 0x01u
#define ADM_DELETE_CQ 0x04u
#define ADM_CREATE_CQ 0x05u
#define ADM_IDENTIFY 0x06u

/* status as (SCT << 8) | SC */
#define MED_ST(sct, sc) (((sct) << 8) | (sc))
#define ST_OK MED_ST(0, 0x00)
#define ST_INVALID_OPCODE MED_ST(0, 0x01)
#define ST_INVALID_FIELD MED_ST(0, 0x02)
#define ST_DATA_XFER MED_ST(0, 0x04)
#define ST_INTERNAL MED_ST(0, 0x06)
#define ST_INVALID_NS MED_ST(0, 0x0B)
#define ST_CQ_INVALID MED_ST(1, 0x00)
#define ST_QID_INVALID MED_ST(1, 0x01)
#define ST_QSIZE_INVALID MED_ST(1, 0x02)
#define ST_Q_DELETE_INVALID MED_ST(1, 0x0C)

#define ST_RESET 0xFFFFu /* internal, never a status: the command was a vANS reset and has no completion */

#define MED_IOQ_MAX_SIZE (VANS_GUEST_TAGS - 1) /* 0-based: the guest depth D = 28 entries */
#define MED_IDENT_VID 0x106Bu

/* CAP: MQES = tags - 1, CQR, TO = 0x28 (20 s in 500 ms units), DSTRD 0, CSS bit 0 (NVM), MPSMIN = MPSMAX = 0 */
#define MED_CAP_TO 0x28u
#define MED_CAP ((u64)(VANS_GUEST_TAGS - 1) | (1ull << 16) | ((u64)MED_CAP_TO << 24) | (1ull << 37))

/* Real-side bounds. An orphan the real controller has not answered after CAP.TO (the time the guest was promised, and the quiet point of the obans reset) means the
 * controller is unhealthy. A reset that orphaned a WRITE or FLUSH waits for its real completion at most MED_DRAIN_US, below the 200 ms the obans reset gives RDY to
 * fall: a device that takes longer than that for one command is not answering. */
#define MED_ORPHAN_US (MED_CAP_TO * 500000u)
#define MED_DRAIN_US 100000u
#define DEAD_DRAIN 5u  /* dead_why: a write or flush orphaned by a guest reset got no completion within MED_DRAIN_US */
#define DEAD_ORPHAN 6u /* dead_why: an orphan stayed unanswered for MED_ORPHAN_US */
#define MED_VS 0x00010400u

/* fail closed: a write build exists only on the positive marker the Makefile defines (NVME_WRITE_GATE_ID), never on the mere absence of
 * NVME_NO_WRITE. Even there the info page starts without VANS_INFO_WRITE_ENABLED: nvme_med_set_window sets it for a window the boot check accepted. */
#if !defined(NVME_NO_WRITE) && defined(NVME_WRITE_GATE_ID)
#define MED_INFO_FLAGS VANS_INFO_WRITE_ENABLED
#else
#define MED_INFO_FLAGS 0u
#endif

void nvme_med_init(struct nvme_med *m, const struct nvme_med_cfg *c, const struct nvme_med_hw *hw, const struct nvme_med_guest *g)
{
    memset(m, 0, sizeof(*m));
    m->cfg = *c;
    m->hw = *hw;
    m->g = *g;
    m->info.magic = VANS_INFO_MAGIC;
    m->info.version = VANS_INFO_VERSION;
    m->info.flags = 0;
    m->info.tags = VANS_GUEST_TAGS;
    m->info.lba_bytes = c->lba_bytes;
    m->info.mdts_bytes = MED_MDTS_BYTES;
    m->info.admin_depth = VANS_ADMIN_DEPTH;
    nvme_tagpool_init(&m->pool, VANS_HW_TAGS);
    m->info.nsze = c->nsze;
    m->info.gpt_bak_first = c->gpt_bak_first;
    m->info.gpt_bak_last = c->gpt_bak_last;
#ifdef NVME_REHEARSAL
    if (c->reh) { /* the whole disk is the window: every write is taken by the overlay and classified */
        m->info.flags |= VANS_INFO_WRITE_ENABLED | VANS_INFO_REHEARSAL;
        m->info.win_first = 0;
        m->info.win_last = c->nsze - 1;
    }
#endif
    if (c->idns) {
        memcpy(m->info.nguid, c->idns + 104, sizeof(m->info.nguid));
        memcpy(m->info.eui64, c->idns + 120, sizeof(m->info.eui64));
    }
}

/* The one place the write flags and the window reach the info page (a no-op in a NO_WRITE build, where the window stays 0). A refused window leaves the page
 * without the write flag and the GPT-forward flag: the driver then exposes the disk read-only, and the mediator refuses a WRITE and swallows a FLUSH. */
void nvme_med_set_window(struct nvme_med *m, bool valid, u64 first, u64 last)
{
    if (!MED_INFO_FLAGS)
        return;
    m->info.flags &= ~(VANS_INFO_WRITE_ENABLED | VANS_INFO_GPT_FORWARD);
    m->info.win_first = 0;
    m->info.win_last = 0;
    if (!valid)
        return;
    m->info.flags |= MED_INFO_FLAGS | (MED_GPT && m->cfg.gpt ? VANS_INFO_GPT_FORWARD : 0u);
    m->info.win_first = first;
    m->info.win_last = last;
}

/* [pa, pa + len) starts on a page and passes med_dma_ok (queue bases, Identify buffer) */
static bool med_dma_pg(const struct nvme_med *m, u64 pa, u64 len)
{
    return !(pa & (MED_PAGE - 1)) && med_dma_ok(&m->cfg, pa, len);
}

void med_ev_add(struct nvme_med *m, u32 kind, u32 t, u32 hw, u32 n, u32 a, u32 b, u32 c, bool anomaly)
{
    struct med_ev *e;
    if (m->ev_stop && m->ev_i >= m->ev_stop) /* frozen: the window around the first anomaly is kept */
        return;
    e = &m->ev[m->ev_i % MED_EV_N];
    e->us = (u32)(m->g.now_us ? m->g.now_us(m->g.ctx) : m->now_us);
    e->kind = (u8)kind, e->t = (u8)t, e->hw = (u8)hw, e->n = (u8)n;
    e->a = a, e->b = b;
    e->c = c ? c : (u32)m->poll_src | (u32)m->poll_cpu << 8;
    m->ev_i++;
    if (anomaly && !m->ev_stop)
        m->ev_stop = m->ev_i + MED_EV_AFTER;
}

static u64 med_now(const struct nvme_med *m)
{
    return m->g.now_us ? m->g.now_us(m->g.ctx) : m->now_us;
}

/* a failure on the real side, one line in a write build (the lifeline ring): the disk is dead for this boot and refuses everything */
static void med_real_dead(struct nvme_med *m, u32 why, const char *line)
{
    m->st.dead_why = why;
    if (MED_INFO_FLAGS && m->g.log)
        m->g.log(m->g.ctx, line);
    nvme_med_dead(m);
}

/* A guest reset must not be acknowledged while a write it orphaned may still land: the guest retries the command and the retry has to come after the old write, never
 * before it (same data, same LBAs: the order of two copies is then harmless). Reaps until the orphaned writes are answered; without a clock, one pass. */
static void med_drain_writes(struct nvme_med *m)
{
    u64 end = med_now(m) + MED_DRAIN_US;
    struct nvme_cqe c;
    bool more;
    while (m->orphan_wr && !m->dead) {
        more = m->hw.reap(m->hw.ctx, &c);
        if (more)
            med_io_reap(m, &c);
        else if (!m->g.now_us || med_now(m) >= end)
            break;
    }
    if (m->orphan_wr && !m->dead)
        med_real_dead(m, DEAD_DRAIN, "nvme-wr: a write orphaned by a guest reset was not answered in 100 ms, disk failed for this boot");
}

static void med_spi(struct nvme_med *m, bool up)
{
    if (m->spi_up != up) {
        m->spi_up = up;
        med_ev_add(m, EV_SPI, 0, 0, 0, up, m->iocq_tail << 16 | (m->iocq_head & 0xFFFF), 0, false);
        if (up)
            m->st.irq_up++;
        else
            m->st.irq_down++;
        m->g.spi(m->g.ctx, up);
    }
}

/* SPI level = not masked && (the IO CQ was created with IEN and has entries the guest has not consumed || the admin CQ has: it always interrupts) */
void med_spi_update(struct nvme_med *m)
{
    bool io = m->iocq_ien && m->iocq_tail != m->iocq_head;
    med_spi(m, !m->intr_masked && (io || m->acq_tail != m->acq_head));
}

static void med_enable(struct nvme_med *m)
{
    if (m->dead) { /* a crashed RTKit does not come back for a guest reset */
        m->csts |= CSTS_CFS;
        return;
    }
    u32 sqd = (m->aqa & 0xFFF) + 1;
    u32 cqd = ((m->aqa >> 16) & 0xFFF) + 1;
    if (!med_dma_pg(m, m->asq, (u64)NVME_ASQE_BYTES * sqd) || !med_dma_pg(m, m->acq, (u64)NVME_ACQE_BYTES * cqd)) {
        m->st.bad_dma++;
        m->csts |= CSTS_CFS;
        return;
    }
    m->asq_depth = sqd;
    m->acq_depth = cqd;
    m->acq_tail = 0;
    m->acq_head = 0;
    m->acq_phase = true;
    m->csts |= CSTS_RDY;
}

/* CC.EN 1->0: the guest forgets its admin and IO queues, and the interrupt line drops */
static void med_forget_queues(struct nvme_med *m)
{
    med_spi(m, false);
    m->intr_masked = false;
    m->asq_depth = m->acq_depth = m->acq_tail = m->acq_head = 0;
    m->acq_phase = false;
    m->iosq_on = m->iocq_on = m->iocq_ien = false;
    m->iosq_depth = m->iocq_depth = m->iocq_iv = 0;
    m->iosq = m->iocq = 0;
    m->iocq_tail = m->iocq_head = 0;
    m->iocq_phase = false;
    m->qline[0] = 0;
}

/* vANS reset (CC.EN 1 -> 0, AQA/ASQ/ACQ written while EN = 1, Delete IO SQ with tags in flight): guest slots whose commands reached the hardware and are not reaped
 * become orphans (the hardware keeps them until reaped; their hardware tag stays live in the pool until then, Review Focus 4); parked and held commands are dropped
 * (the former never reached the hardware, the latter already left it); queues are forgotten, RDY 0 (CFS stays if dead), SPI down. */
static void med_vans_reset(struct nvme_med *m)
{
    u32 sent = m->inflight & ~(m->deferred_mask | m->done_mask); /* a held completion's hardware tag was freed at its reap */
    u32 now = (u32)med_now(m);
    for (u32 t = 0; t < VANS_GUEST_TAGS; t++) {
        if (sent >> t & 1) {
            m->orphan |= 1u << m->hwslot[t];
            m->orphan_us[m->hwslot[t]] = now;
            if (med_io_sent_changes_disk(m, t))
                m->orphan_wr |= 1u << m->hwslot[t];
        }
    }
    m->inflight = m->deferred_mask = m->done_mask = 0;
    med_gpt_abort(m); /* its hardware step is an orphan now */
    m->cc &= ~CC_EN;
    med_drain_writes(m);
    m->csts = m->dead ? CSTS_CFS : 0;
    m->st.resets++;
    med_ev_add(m, EV_RESET, 0, 0, 0, sent, m->inflight, 0, m->st.resets >= 2); /* inflight is already cleared above: sent is the mask that matters */
    med_forget_queues(m);
}

/* a completion for the admin command in sqe, in the guest ACQ with the guest's phase, then SPI 97 up */
static void med_post(struct nvme_med *m, const struct nvme_sqe *sqe, u32 tag, u32 st)
{
    struct nvme_cqe c;
    memset(&c, 0, sizeof(c));
    c.sqhd = (u16)((tag + 1) % m->asq_depth);
    c.cid = (u16)(sqe->cdw0 >> 16);
    c.status = (u16)((m->acq_phase ? 1u : 0u) | ((st & 0xFF) << 1) | (((st >> 8) & 7) << 9));
    if (!m->g.write(m->g.ctx, m->acq + (u64)NVME_ACQE_BYTES * m->acq_tail, &c, sizeof(c))) {
        m->csts |= CSTS_CFS; /* the ring was checked at CC.EN: a failing write means the guest map changed under us */
        return;
    }
    if (++m->acq_tail == m->acq_depth) {
        m->acq_tail = 0;
        m->acq_phase = !m->acq_phase;
    }
    if (!m->intr_masked) /* a CQE was just posted: the line is up even when a guest that never moved its head wrapped the ring onto it */
        med_spi(m, true);
}

static void put_ascii(u8 *dst, u32 n, const char *s)
{
    memset(dst, ' ', n);
    for (u32 i = 0; i < n && s && s[i]; i++)
        dst[i] = (u8)s[i];
}

static void med_ident_ctrl(struct nvme_med *m)
{
    u8 *p = m->admbuf;
    memset(p, 0, sizeof(m->admbuf));
    p[0] = MED_IDENT_VID & 0xFF; /* VID */
    p[1] = MED_IDENT_VID >> 8;
    put_ascii(p + 4, 20, "OBVANS0001");     /* SN */
    put_ascii(p + 24, 40, "OpenBoot vANS"); /* MN */
    put_ascii(p + 64, 8, m->cfg.build_id);  /* FR */
    p[77] = 8;                              /* MDTS: 2^8 x 4 KiB = MED_MDTS_BYTES */
    memcpy(p + 80, &(u32){MED_VS}, 4);      /* VER */
    p[512] = 0x66;                          /* SQES: 64 bytes */
    p[513] = 0x44;                          /* CQES: 16 bytes */
    p[516] = 1;                             /* NN */
    p[525] = 1;                             /* VWC; OACS, ONCS and SGLS stay 0 */
}

static u32 med_identify(struct nvme_med *m, const struct nvme_sqe *sqe)
{
    const u8 *src;
    switch (sqe->cdw10 & 0xFF) { /* CNS */
    case 0:
        if (sqe->nsid != 1 || !m->cfg.idns)
            return ST_INVALID_NS;
        src = m->cfg.idns;
        break;
    case 1:
        med_ident_ctrl(m);
        src = m->admbuf;
        break;
    case 2: /* active namespace IDs above NSID */
        memset(m->admbuf, 0, sizeof(m->admbuf));
        if (sqe->nsid < 1)
            m->admbuf[0] = 1;
        src = m->admbuf;
        break;
    default:
        return ST_INVALID_FIELD;
    }
    if (!med_dma_pg(m, sqe->prp1, MED_PAGE)) { /* one page, checked like a data PRP */
        m->st.bad_dma++;
        return ST_DATA_XFER;
    }
    return m->g.write(m->g.ctx, sqe->prp1, src, MED_PAGE) ? ST_OK : ST_INTERNAL;
}

/* "nvme-med: guest qcreate sq=<0|1> cq=<0|1> depth=<n>", once per reset, for monitor nvme */
static void med_qline(struct nvme_med *m)
{
    static const char pre[] = "nvme-med: guest qcreate sq=";
    char *q = m->qline;
    memcpy(q, pre, sizeof(pre) - 1);
    q += sizeof(pre) - 1;
    *q++ = m->iosq_on ? '1' : '0';
    memcpy(q, " cq=", 4);
    q += 4;
    *q++ = m->iocq_on ? '1' : '0';
    memcpy(q, " depth=", 7);
    q += 7;
    char d[10];
    int n = 0;
    for (u32 v = m->iosq_depth; v; v /= 10)
        d[n++] = (char)('0' + v % 10);
    while (n)
        *q++ = d[--n];
    *q = 0;
}

static u32 med_create_q(struct nvme_med *m, const struct nvme_sqe *sqe, bool sq)
{
    u32 qid = sqe->cdw10 & 0xFFFF, size = sqe->cdw10 >> 16;
    if (qid != 1 || (sq ? m->iosq_on : m->iocq_on))
        return ST_QID_INVALID;
    if (sq && ((sqe->cdw11 >> 16) != 1 || !m->iocq_on))
        return ST_CQ_INVALID;
    if (size > MED_IOQ_MAX_SIZE)
        return ST_QSIZE_INVALID;
    if (!(sqe->cdw11 & 1)) /* PC: physically contiguous only */
        return ST_INVALID_FIELD;
    if (!med_dma_pg(m, sqe->prp1, (u64)(sq ? NVME_SQE_BYTES : NVME_ACQE_BYTES) * (size + 1))) {
        m->st.bad_dma++;
        return ST_INVALID_FIELD;
    }
    if (sq) {
        m->iosq_on = true;
        m->iosq = sqe->prp1;
        m->iosq_depth = size + 1;
        if (!m->qline[0])
            med_qline(m);
    } else {
        m->iocq_on = true;
        m->iocq_tail = m->iocq_head = 0;
        m->iocq_phase = true;
        m->iocq = sqe->prp1;
        m->iocq_depth = size + 1;
        m->iocq_ien = (sqe->cdw11 >> 1) & 1; /* the line of this CQ: honoured by med_spi_update; the real ANS CQ is EL2's and polled whatever this says */
        m->iocq_iv = sqe->cdw11 >> 16;
    }
    return ST_OK;
}

static u32 med_delete_q(struct nvme_med *m, const struct nvme_sqe *sqe, bool sq)
{
    if ((sqe->cdw10 & 0xFFFF) != 1 || !(sq ? m->iosq_on : m->iocq_on))
        return ST_QID_INVALID;
    if (!sq && m->iosq_on)
        return ST_Q_DELETE_INVALID;
    if (sq && m->inflight)
        return ST_RESET; /* the hardware still works for this queue: the guest gets a controller reset, not an answer */
    if (sq) {
        m->iosq_on = false;
    } else { /* the entries the guest never consumed go with the queue, and so does their share of the line */
        m->iocq_on = m->iocq_ien = false;
        m->iocq_tail = m->iocq_head = 0;
        med_spi_update(m);
    }
    return ST_OK;
}

/* the guest rang the admin doorbell for tag: the SQE in ASQ slot tag is the command. Nothing here reaches m->hw. */
static bool med_admin_db(struct nvme_med *m, u32 tag)
{
    struct nvme_sqe sqe;
    u32 st;
    if (!(m->csts & CSTS_RDY) || (m->csts & CSTS_CFS))
        return false;
    if (tag >= VANS_ADMIN_DEPTH || tag >= m->asq_depth) { /* the real depth, not AQA: slot tag was checked against RAM only if tag < asq_depth */
        m->st.bad_tag++;
        return true;
    }
    if (!m->g.read(m->g.ctx, m->asq + (u64)NVME_ASQE_BYTES * tag, &sqe, sizeof(sqe))) {
        m->csts |= CSTS_CFS;
        return true;
    }
    m->st.adm++;
    switch (sqe.cdw0 & 0xFF) {
    case ADM_DELETE_SQ: st = med_delete_q(m, &sqe, true); break;
    case ADM_CREATE_SQ: st = med_create_q(m, &sqe, true); break;
    case ADM_DELETE_CQ: st = med_delete_q(m, &sqe, false); break;
    case ADM_CREATE_CQ: st = med_create_q(m, &sqe, false); break;
    case ADM_IDENTIFY: st = med_identify(m, &sqe); break;
    default: st = ST_INVALID_OPCODE; break;
    }
    if (st == ST_RESET)
        med_vans_reset(m);
    else
        med_post(m, &sqe, tag, st);
    return true;
}

/* the guest consumed the admin CQ up to head: everything posted is read when head reaches the tail */
static bool med_acq_db(struct nvme_med *m, u32 head)
{
    if (!(m->csts & CSTS_RDY) || (m->csts & CSTS_CFS) || head >= m->acq_depth)
        return false;
    m->acq_head = head;
    med_spi_update(m);
    return true;
}

static void med_cc_write(struct nvme_med *m, u32 v)
{
    u32 old = m->cc;
    m->cc = v;
    if (!(old & CC_EN) && (v & CC_EN)) {
        med_enable(m);
    } else if ((old & CC_EN) && !(v & CC_EN)) {
        med_vans_reset(m); /* CC.EN 0 resets the controller, SHST included */
    } else if ((v & CC_EN) && ((v >> CC_SHN_SHIFT) & CC_SHN_MASK) && (m->csts & CSTS_RDY)) {
        /* shutdown notification: complete at once with nothing in flight, else occurring ('s poll completes it) */
        u32 shst = nvme_med_busy(m) ? SHST_OCCURRING : SHST_COMPLETE;
        m->csts = (m->csts & ~(3u << CSTS_SHST_SHIFT)) | (shst << CSTS_SHST_SHIFT);
    }
}

static u32 med_rd32(const struct nvme_med *m, u32 off)
{
    switch (off) {
    case VANS_CAP: return (u32)MED_CAP;
    case VANS_CAP + 4: return (u32)(MED_CAP >> 32);
    case VANS_VS: return MED_VS;
    case VANS_INTMS:
    case VANS_INTMC: return m->intr_masked;
    case VANS_CC: return m->cc;
    case VANS_CSTS: return m->csts;
    case VANS_AQA: return m->aqa;
    case VANS_ASQ: return (u32)m->asq;
    case VANS_ASQ + 4: return (u32)(m->asq >> 32);
    case VANS_ACQ: return (u32)m->acq;
    case VANS_ACQ + 4: return (u32)(m->acq >> 32);
    case VANS_BOOT_STATUS: return VANS_BOOT_STATUS_OK;
    case VANS_GSTAT_BOUNCE: return m->st.bounce;
    case VANS_GSTAT_DXE_WREF: return m->st.dxe_wref;
    case VANS_GSTAT_PAUSE: return m->st.pause;
    case VANS_GSTAT_RESUME: return m->st.resume;
    case VANS_GSTAT_WDOG: return m->st.wdog;
    case VANS_ORPHAN_MASK: return m->orphan;
    default: break;
    }
    if (off >= VANS_INFO && off - VANS_INFO + 4 <= sizeof(m->info)) {
        u32 v;
        memcpy(&v, (const u8 *)&m->info + (off - VANS_INFO), 4);
        return v;
    }
    return 0; /* the rest of the info page and every register the guest does not have */
}

/* false: nothing took the value (read-only register, the info page, a doorbell not served yet, an offset the guest does not have) */
static bool med_wr32(struct nvme_med *m, u32 off, u32 v)
{
    bool en = m->cc & CC_EN; /* the admin queue registers are latched at CC.EN 0->1; a write while enabled is a controller reset, then it is latched */
    if (en && (off == VANS_AQA || off == VANS_ASQ || off == VANS_ASQ + 4 || off == VANS_ACQ || off == VANS_ACQ + 4)) {
        med_vans_reset(m);
        en = false;
    }
    switch (off) {
    case VANS_INTMS: m->intr_masked |= v & 1; med_spi_update(m); return true;
    case VANS_INTMC: m->intr_masked &= !(v & 1); med_spi_update(m); return true;
    case VANS_CC: med_cc_write(m, v); return true;
    case VANS_AQA: if (!en) { m->aqa = v; return true; } break;
    case VANS_ASQ: if (!en) { m->asq = (m->asq & ~0xFFFFFFFFull) | v; return true; } break;
    case VANS_ASQ + 4: if (!en) { m->asq = (m->asq & 0xFFFFFFFFull) | ((u64)v << 32); return true; } break;
    case VANS_ACQ: if (!en) { m->acq = (m->acq & ~0xFFFFFFFFull) | v; return true; } break;
    case VANS_ACQ + 4: if (!en) { m->acq = (m->acq & 0xFFFFFFFFull) | ((u64)v << 32); return true; } break;
    case VANS_LINEAR_ASQ_DB: return med_admin_db(m, v);
    case VANS_DB_ACQ: return med_acq_db(m, v);
    case VANS_DB_IOCQ: return med_iocq_db(m, v);
    case VANS_LINEAR_IOSQ_DB: return med_io_db(m, v);
    case VANS_GSTAT_BOUNCE: m->st.bounce = v; return true;
    case VANS_GSTAT_DXE_WREF: m->st.dxe_wref = v; return true;
    case VANS_GSTAT_PAUSE: m->st.pause = v; return true;
    case VANS_GSTAT_RESUME: m->st.resume = v; return true;
    case VANS_GSTAT_WDOG: m->st.wdog = v; return true;
    default: break;
    }
    return false;
}

u64 nvme_med_mmio_read(struct nvme_med *m, u32 off, u32 size)
{
    if ((size != 4 && size != 8) || (off & 3)) {
        m->st.ignored++;
        return 0;
    }
    u64 v = med_rd32(m, off);
    if (size == 8)
        v |= (u64)med_rd32(m, off + 4) << 32;
    m->st.mmio_rd++;
    if (off >= VANS_INFO)
        m->st.info_rd++;
    m->st.last_rd_off = off, m->st.last_rd_val = (u32)v;
    return v;
}

void nvme_med_mmio_write(struct nvme_med *m, u32 off, u32 size, u64 val)
{
    if ((size != 4 && size != 8) || (off & 3)) {
        m->st.ignored++;
        med_ev_add(m, EV_IGN, 1, m->csts & 0xFF, (m->iosq_on ? 1u : 0u) | (m->iocq_on ? 2u : 0u), off, (u32)val, 0, true);
        return;
    }
    m->st.mmio_wr++;
    bool took = med_wr32(m, off, (u32)val);
    if (size == 8)
        took = med_wr32(m, off + 4, (u32)(val >> 32)) && took;
    if (!took) {
        m->st.ignored++; /* one count per guest access */
        med_ev_add(m, EV_IGN, 2, m->csts & 0xFF, (m->iosq_on ? 1u : 0u) | (m->iocq_on ? 2u : 0u), off, (u32)val, 0, true);
    }
}

/* the completion walk: every hardware completion becomes a guest CQE (or is consumed as late); now_us stamps the commands accepted until the next poll
 * (polls at the start of every trap, so a doorbell is stamped with its own trap's time). Returns the number of hardware completions reaped. */
u32 nvme_med_poll(struct nvme_med *m, u64 now_us)
{
    struct nvme_cqe c;
    u32 n = 0;
    m->now_us = now_us;
    while (m->hw.reap(m->hw.ctx, &c)) {
        n++;
        med_io_reap(m, &c);
    }
    for (u32 h = 0; m->orphan && !m->dead && h < VANS_HW_TAGS; h++) /* the real controller has not answered an orphan in CAP.TO: it is not healthy */
        if ((m->orphan >> h & 1) && (u32)now_us - m->orphan_us[h] > MED_ORPHAN_US)
            med_real_dead(m, DEAD_ORPHAN, "nvme-wr: an orphaned command was not answered in CAP.TO, disk failed for this boot");
    if (((m->csts >> CSTS_SHST_SHIFT) & 3) == SHST_OCCURRING && !nvme_med_busy(m)) /* the shutdown the guest asked for with tags in flight is done */
        m->csts = (m->csts & ~(3u << CSTS_SHST_SHIFT)) | (SHST_COMPLETE << CSTS_SHST_SHIFT);
    return n;
}

/* a hardware tag is in flight: a command the hardware has not completed, a command parked behind an orphan, or an orphan itself. A held completion is not. */
bool nvme_med_busy(const struct nvme_med *m)
{
    return ((m->inflight & ~m->done_mask) | m->orphan) != 0;
}

bool nvme_med_serr(struct nvme_med *m, u32 ec, u32 hw_crumb)
{
    if (ec != 0x2f || !hw_crumb) /* ESR_EC_SERROR; an SError with no hardware access of ours just before it is the guest's or the machine's */
        return false;
    m->st.serr++;
    m->st.serr_hw = hw_crumb;
    m->st.dead_why = 3;
    nvme_med_dead(m); /* CFS = 1, every guest tag completes with Internal Error, the sent ones stay orphans: no further hardware call is made (the polls, the tick drain and the shutdown test the glue flag under the lock) */
    return true;
}

bool nvme_med_is_dead(const struct nvme_med *m)
{
    return m->dead;
}

bool nvme_med_serr_late(struct nvme_med *m, u32 ec, u32 hw_crumb, bool in_grace)
{
    if (ec != 0x2f || m->st.serr == 0 || (!hw_crumb && !in_grace))
        return false;
    m->st.serr_late++;
    return true;
}

void nvme_med_dead(struct nvme_med *m)
{
    if (m->dead)
        return;
    m->dead = true;
    m->csts |= CSTS_CFS;
    med_ev_add(m, EV_DEAD, 0, 0, 0, m->st.dead_why, m->inflight, 0, true);
    for (u32 t = 0; t < VANS_GUEST_TAGS; t++) {
        u32 cid = m->gcid[t];
        if (!(m->inflight >> t & 1) || (m->done_mask >> t & 1)) /* a completion the hardware already gave keeps its status */
            continue;
        if (m->deferred_mask >> t & 1) { /* never sent: it owns no hardware tag */
            m->deferred_mask &= ~(1u << t);
            cid = m->deferred[t].cdw0 >> 16;
        } else {
            m->orphan |= 1u << m->hwslot[t]; /* sent, may never complete: the hardware tag stays live and is not handed out again */
        }
        med_io_post(m, t, cid, ST_INTERNAL, 0);
    }
    med_gpt_abort(m);
}

const struct nvme_med_stats *nvme_med_stats(const struct nvme_med *m)
{
    return &m->st;
}

const char *nvme_med_qcreate_line(const struct nvme_med *m)
{
    return m->qline;
}
