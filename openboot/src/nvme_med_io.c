/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* vANS mediator IO submit: the guest rings VANS_LINEAR_IOSQ_DB with slot t, the SQE in guest SQ slot t is copied into EL2 once,
 * every check runs on the copy, and the hardware SQE is built from the copy with a hardware tag (the least recently freed of the
 * VANS_HW_TAGS tags 2..33, VANS_HW_TAG_BASE + pool slot; the guest sees only VANS_GUEST_TAGS = 28 slots, so a tag rests H - D = 4 completions
 * before it runs again; the completion maps the tag back to the slot). The guest PRP list is copied into the shadow page of the hardware tag
 * slot and checked there. Data DMA goes to guest buffers, so every page is checked against the
 * guest RAM allow-list minus the EL2 reservations (no IOMMU). Pure: only memcpy and memset. The completion walk is . */

#include "string.h"
#include "nvme_med.h"
#include "nvme_med_guard.h"
#include "nvme_med_wlog.h"
#ifndef DBG_HOST
#include "dbg/dbg_config.h" /* NVME_NO_WRITE comes from build/dbg_cfg.h in the firmware: the #if below must see it (same rule as nvme_med.c) */
#endif

/* fail closed: WRITE and FLUSH exist only on the positive marker the Makefile defines in write builds, never on the absence of NVME_NO_WRITE */
#if !defined(NVME_NO_WRITE) && defined(NVME_WRITE_GATE_ID)
#define MED_WRITE_BUILD 1
#else
#define MED_WRITE_BUILD 0
#endif

/* MED_GPT (the GPT validate policy) comes from nvme_med.h */

/* the rehearsal build (NVME_REHEARSAL, itself a NVME_NO_WRITE build): a guest WRITE goes to the RAM overlay, never to the hardware */
#ifdef NVME_REHEARSAL
#define MED_REH 1
/* The guest's WRITE and FLUSH opcodes, named only inside this block: check_nvme_nowrite.sh (rule 4e) refuses them anywhere else. The hardware
 * path still knows READ only (nvme_hw_opcode_ok). */
#define REH_GUEST_OP_WRITE 0x01u
#define REH_GUEST_OP_FLUSH 0x00u
#else
#define MED_REH 0
#endif
#if MED_REH && MED_WRITE_BUILD
#error "NVME_REHEARSAL is a NO_WRITE build"
#endif
#if MED_REH
#include "nvme_med_reh.h"
#define MED_LOG_PREFIX "nvme-reh:"
#else
#define MED_LOG_PREFIX "nvme-wr:"
#endif

#define MED_PAGE 4096u
#define MED_MDTS_BYTES (1024u * 1024u)
#define MED_SQE_BYTES 64u
#define MED_CQE_BYTES 16u

#define IO_READ 0x02u
#if MED_WRITE_BUILD
#define IO_FLUSH 0x00u
#define IO_WRITE 0x01u
#endif

_Static_assert(VANS_GUEST_TAGS < VANS_HW_TAGS, "the guest depth must be below the hardware tag count: that is the slack");
_Static_assert(VANS_HW_TAGS <= 32, "nvme_tagpool holds 32 slots");
_Static_assert(VANS_GUEST_TAGS <= 32, "bitmasks of guest slots are u32");

#define CSTS_RDY 1u
#define CSTS_CFS 2u

/* status as (SCT << 8) | SC, generic command status only */
#define ST_INVALID_OPCODE 0x01u
#define ST_INVALID_FIELD 0x02u
#define ST_DATA_XFER 0x04u
#define ST_INTERNAL 0x06u
#define ST_INVALID_NS 0x0Bu
#define ST_PRP_OFFSET 0x13u
#define ST_LBA_RANGE 0x80u
#define ST_GPT 0x10000u /* internal, never a status: the checked WRITE is one the GPT staging takes */
#define ST_REH 0x20000u /* internal, never a status: the checked WRITE is one the rehearsal overlay takes */
#define ST_CAPACITY 0x81u /* Capacity Exceeded: the overlay is full */
#define MED_GPT_MAX_BLOCKS 6u /* LBA 0-5 is the longest run of GPT LBAs; a longer write cannot lie wholly in them */

bool med_dma_ok(const struct nvme_med_cfg *c, u64 pa, u64 len)
{
    bool in_ram = false;
    if (len == 0 || pa + len < pa)
        return false;
    for (u32 i = 0; i < c->n_ram; i++) {
        const struct med_range *r = &c->ram[i];
        if (pa >= r->base && pa - r->base < r->size && len <= r->size - (pa - r->base))
            in_ram = true;
    }
    for (u32 i = 0; i < c->n_resv; i++) {
        const struct med_range *r = &c->resv[i];
        if (r->size && ((pa >= r->base && pa - r->base < r->size) || (pa < r->base && r->base - pa < len)))
            return false;
    }
    return in_ram;
}

int med_prp_build(const struct nvme_med_cfg *c, const struct nvme_sqe *sqe, u32 bytes, bool (*rd)(void *, u64, void *, u32), void *ctx, u64 *shadow_list, u64 *prp2_out)
{
    u64 off = sqe->prp1 & (MED_PAGE - 1), pages, n, lo;
    *prp2_out = 0;
    if (bytes == 0 || bytes > MED_MDTS_BYTES)
        return ST_INVALID_FIELD;
    if (off & 3)
        return ST_PRP_OFFSET;
    if (!med_dma_ok(c, sqe->prp1, MED_PAGE - off)) /* to the end of its page: the transfer never leaves a page the entry does not name */
        return ST_INVALID_FIELD;
    pages = (off + bytes + MED_PAGE - 1) / MED_PAGE;
    if (pages == 1)
        return 0;
    if (pages == 2) {
        if (sqe->prp2 & (MED_PAGE - 1))
            return ST_PRP_OFFSET;
        if (!med_dma_ok(c, sqe->prp2, MED_PAGE))
            return ST_INVALID_FIELD;
        *prp2_out = sqe->prp2;
        return 0;
    }
    n = pages - 1; /* list entries: at most 256 for 1 MiB without chaining, 8 * n bytes in one page from the list offset */
    lo = sqe->prp2 & (MED_PAGE - 1);
    if ((lo & 3) || lo + 8 * n > MED_PAGE)
        return ST_PRP_OFFSET;
    if (!med_dma_ok(c, sqe->prp2, 8 * n))
        return ST_INVALID_FIELD;
    if (!rd(ctx, sqe->prp2, shadow_list, (u32)(8 * n)))
        return ST_DATA_XFER;
    for (u64 i = 0; i < n; i++) { /* on the copy, never on the guest page */
        if (shadow_list[i] & (MED_PAGE - 1))
            return ST_PRP_OFFSET;
        if (!med_dma_ok(c, shadow_list[i], MED_PAGE))
            return ST_INVALID_FIELD;
    }
    *prp2_out = c->shadow_pa + (u64)((u8 *)shadow_list - c->shadow);
    return 0;
}

/* Copies len bytes at byte position pos of the transfer that guest PRPs prp1/prp2 describe (total bytes; a list was copied to the shadow page of hardware slot h)
 * between buf and the guest. The pages were checked when the command was accepted. */
static bool med_xfer(struct nvme_med *m, u32 h, u64 prp1, u64 prp2, u32 total, u32 pos, u8 *buf, u32 len, bool to_guest)
{
    u64 off = prp1 & (MED_PAGE - 1);
    const u64 *list = (const u64 *)(const void *)(m->cfg.shadow + (u64)h * MED_PAGE);
    u64 pages = (off + total + MED_PAGE - 1) / MED_PAGE;
    for (u32 done = 0; done < len;) {
        u64 at = off + pos + done, pg = at / MED_PAGE, in = at % MED_PAGE;
        u32 n = MED_PAGE - (u32)in < len - done ? MED_PAGE - (u32)in : len - done;
        u64 pa = pg == 0 ? prp1 & ~(u64)(MED_PAGE - 1) : pages == 2 ? prp2 : list[pg - 1];
        if (!(to_guest ? m->g.write(m->g.ctx, pa + in, buf + done, n) : m->g.read(m->g.ctx, pa + in, buf + done, n)))
            return false;
        done += n;
    }
    return true;
}

/* a completed READ: every block the overlay holds replaces what the hardware put in the guest buffer, at its own byte offset */
static void med_overlay_apply(struct nvme_med *m, u32 t, u32 h)
{
    const struct med_overlay_ops *ov = m->cfg.ov;
    if (!ov || m->cfg.lba_bytes != MED_PAGE)
        return;
    for (u32 i = 0; i < m->gbytes[t] / MED_PAGE; i++)
        if (ov->read_blk(ov->ctx, m->gslba[t] + i, m->admbuf))
            med_xfer(m, h, m->gprp1[t], m->gprp2[t], m->gbytes[t], i * MED_PAGE, m->admbuf, MED_PAGE, true);
}

#if MED_WRITE_BUILD || MED_REH
/* one "nvme-wr:" or "nvme-reh:" line to the ring, under the per-window limit */
static void med_log(struct nvme_med *m, const char *line)
{
    if (m->g.log && m->cfg.wagg && wlog_line_allowed(m->cfg.wagg))
        m->g.log(m->g.ctx, line);
}
#endif

#if MED_WRITE_BUILD

#if MED_GPT
static void med_log_gpt(struct nvme_med *m, const char *what, const char *why)
{
    char line[96];
    u32 n = 0, k = 0;
    for (const char *p = "nvme-wr: gpt "; *p && n < sizeof(line) - 1; p++)
        line[n++] = *p;
    for (; what[k] && n < sizeof(line) - 1; k++)
        line[n++] = what[k];
    if (why[0] && n < sizeof(line) - 1)
        line[n++] = ' ';
    for (k = 0; why[k] && n < sizeof(line) - 1; k++)
        line[n++] = why[k];
    line[n] = 0;
    if (m->g.log) /* state changes are few: they do not count against the per-window limit that a decoded diff can use up */
        m->g.log(m->g.ctx, line);
}

static void med_log_diff(void *ctx, const char *line)
{
    med_log(ctx, line);
}
#endif

/* a refused WRITE: one line per run of one class, in LBA order (the first 8 runs) */
static void med_log_refused(struct nvme_med *m, u64 slba, u32 nlb0)
{
    struct wlog_piece p[8];
    char line[128];
    u32 n;
    if (!m->cfg.wmap || !m->cfg.wagg)
        return;
    n = wlog_split(m->cfg.wmap, slba, nlb0 + 1, p, 8);
    for (u32 i = 0; i < n && i < 8; i++) {
        wlog_agg_add(m->cfg.wagg, &p[i]);
        if (wlog_line(line, sizeof(line), "nvme-wr:", &p[i], (u32)m->st.refused) > 0)
            med_log(m, line);
    }
}
#endif

#if MED_REH
static void med_reh_diff(void *ctx, const char *line)
{
    struct nvme_med *m = ctx;
    if (m->g.log) /* the diff of a GPT block is evidence, not a per-write line: only the ring bounds it */
        m->g.log(m->g.ctx, line);
}

/* A taken WRITE: its pieces by class into the 2 s window and the totals; a line for every piece outside WIN; for every GPT block its hex records and the decoded
 * diff against the S1 copy (the gathered data is still in reh_buf). seq is the number of the write. */
static void med_reh_note(struct nvme_med *m, u64 slba, u32 n, u32 seq)
{
    struct wlog_piece p[24];
    char line[160], tag[32];
    u32 np;
    if (!m->cfg.wmap || !m->cfg.wagg)
        return;
    np = wlog_split(m->cfg.wmap, slba, n, p, 24);
    if (np > 24) { /* more runs of one class than this table holds: the aggregate says so */
        np = 24;
        m->cfg.wagg->dropped++;
        if (m->cfg.wtot)
            m->cfg.wtot->dropped++;
    }
    for (u32 i = 0; i < np; i++) {
        wlog_agg_add(m->cfg.wagg, &p[i]);
        if (m->cfg.wtot)
            wlog_agg_add(m->cfg.wtot, &p[i]);
        if (p[i].cls != WLC_WIN && wlog_line(line, sizeof(line), MED_LOG_PREFIX, &p[i], seq) > 0)
            med_log(m, line);
        if (p[i].cls > WLC_BGPT_H || !m->g.log)
            continue;
        for (u32 b = 0; b < p[i].n; b++) {
            u64 lba = p[i].lba + b;
            const u8 *blk = m->cfg.reh_buf + (lba - slba) * MED_PAGE;
            int idx = gpt_raw_index(m->cfg.wmap->raw, lba);
            if (idx < 0 || med_reh_blk_tag(tag, sizeof(tag), seq) < 0)
                continue;
            for (u32 off = 0; off < MED_PAGE; off += 32)
                if (gpt_hex_line(line, sizeof(line), tag, lba, off, blk + off) > 0)
                    m->g.log(m->g.ctx, line);
            wlog_gpt_diff(m->cfg.wmap->raw, (u32)idx, blk, MED_LOG_PREFIX, med_reh_diff, m);
        }
    }
}

/* a checked WRITE (h: the hardware slot whose shadow page holds its PRP list; no hardware tag is taken): gathered, then entered whole or refused whole */
static void med_reh_write_cmd(struct nvme_med *m, u32 t, const struct nvme_sqe *s, u32 h, u32 bytes)
{
    u64 slba = ((u64)s->cdw11 << 32) | s->cdw10;
    u32 n = bytes / MED_PAGE;
    char line[64];
    if (!med_xfer(m, h, s->prp1, s->prp2, bytes, 0, m->cfg.reh_buf, bytes, false)) {
        med_io_post(m, t, s->cdw0 >> 16, ST_DATA_XFER, 0);
        return;
    }
    if (med_reh_write(m->cfg.reh, slba, n, m->cfg.reh_buf) < 0) {
        if (m->g.log && med_reh_full_line(line, sizeof(line), slba, n) > 0)
            m->g.log(m->g.ctx, line);
        med_io_post(m, t, s->cdw0 >> 16, ST_CAPACITY, 0);
        return;
    }
    med_reh_note(m, slba, n, (u32)med_reh_stats(m->cfg.reh)->writes);
    med_io_post(m, t, s->cdw0 >> 16, 0, 0);
}

static void med_reh_flush_cmd(struct nvme_med *m, u32 t, const struct nvme_sqe *s)
{
    char line[64];
    med_reh_flush(m->cfg.reh);
    if (m->g.log && med_reh_flush_line(line, sizeof(line), (u32)med_reh_stats(m->cfg.reh)->flushes) > 0)
        m->g.log(m->g.ctx, line);
    med_io_post(m, t, s->cdw0 >> 16, 0, 0);
}
#endif

/* the guest IO CQ has no free slot: one entry stays empty so that tail == head means empty */
static bool med_iocq_full(const struct nvme_med *m)
{
    return (m->iocq_tail + 1) % m->iocq_depth == m->iocq_head;
}

/* writes the CQE of guest tag t into the guest IO CQ with the guest's phase (sqhd 0, status field sf = SCT << 8 | SC, bits 15:1 of the CQE status word) and
 * frees the tag; with no free slot the completion waits in done_*[t] and the tag stays in flight until the guest moves its head (med_iocq_db). The CQE of
 * 's refusals and of 's walk take this one path, and a slot the guest has not consumed is never overwritten. */
void med_io_post(struct nvme_med *m, u32 t, u32 cid, u32 sf, u32 dw0)
{
    struct nvme_cqe c;
    if (!m->iocq_on) { /* cannot happen: a reset drops every tag before the queue goes */
        m->inflight &= ~(1u << t);
        m->done_mask &= ~(1u << t);
        return;
    }
    m->gcid[t] = (u16)cid;
    if (med_iocq_full(m)) {
        med_ev_add(m, EV_HOLD, t, 0, 0, m->iocq_tail, m->iocq_head, 0, false);
        m->st.held_n++;
        m->done_mask |= 1u << t;
        m->done_dw0[t] = dw0;
        m->done_sf[t] = (u16)sf;
        return;
    }
    m->inflight &= ~(1u << t);
    m->done_mask &= ~(1u << t);
    memset(&c, 0, sizeof(c));
    c.dw0 = dw0;
    c.sqid = 1;
    c.cid = (u16)cid;
    c.status = (u16)((m->iocq_phase ? 1u : 0u) | ((sf & 0x7FFF) << 1));
    if (!m->g.write(m->g.ctx, m->iocq + (u64)MED_CQE_BYTES * m->iocq_tail, &c, sizeof(c))) {
        m->csts |= CSTS_CFS; /* the ring was checked at Create IO CQ: a failing write means the guest map changed under us */
        return;
    }
    if (++m->iocq_tail == m->iocq_depth) {
        m->iocq_tail = 0;
        m->iocq_phase = !m->iocq_phase;
    }
    m->st.cqes++;
    {
        u32 occ = (m->iocq_tail + m->iocq_depth - m->iocq_head) % m->iocq_depth;
        if (occ > m->st.cq_hw)
            m->st.cq_hw = occ;
    }
    med_ev_add(m, EV_POST, t, 0, sf != 0, m->iocq_tail, m->iocq_head, 0, false);
    med_spi_update(m);
}

/* the guest consumed its IO CQ up to head (doorbell 0x100c): held completions that fit are posted, then the line is recomputed */
bool med_iocq_db(struct nvme_med *m, u32 head)
{
    if (!(m->csts & CSTS_RDY) || (m->csts & CSTS_CFS) || !m->iocq_on || head >= m->iocq_depth)
        return false;
    if (head != m->iocq_head && !m->spi_up)
        m->st.head_low++;
    m->iocq_head = head;
    med_ev_add(m, EV_DBCQ, 0, (u32)__builtin_popcount(m->done_mask), 1, head, m->iocq_tail, 0, false);
    for (u32 t = 0; t < VANS_GUEST_TAGS && m->done_mask && !med_iocq_full(m); t++)
        if (m->done_mask >> t & 1)
            med_io_post(m, t, m->gcid[t], m->done_sf[t], m->done_dw0[t]);
    med_spi_update(m);
    return true;
}

static void med_io_drain(struct nvme_med *m);
#if MED_GPT
static void med_gpt_step_done(struct nvme_med *m, u32 sf);
#endif

/* one completion the hardware produced: its CID is the hardware tag. The tag goes to the back of the free list here, when the hardware is done
 * with it, before the guest is told (a completion held for a full guest CQ has already freed its tag). */
void med_io_reap(struct nvme_med *m, const struct nvme_cqe *c)
{
    u32 h = c->cid, s, t, sf = c->status >> 1;
    u64 lat;
    if (h < VANS_HW_TAG_BASE || h >= VANS_HW_TAG_BASE + VANS_HW_TAGS) { /* EL2's own tag 0 is reaped by its own path */
        m->st.late++;
        m->st.late_why[1]++;
        med_ev_add(m, EV_LATE, 0, h, 0, 1, c->status, m->orphan, true);
        return;
    }
    s = h - VANS_HW_TAG_BASE;
    if (!nvme_tagpool_put(&m->pool, s)) { /* no command of ours owns this tag: delivered twice, or never sent */
        m->st.late++;
        m->st.late_why[2]++;
        med_ev_add(m, EV_LATE, 0, h, 0, 2, c->status, m->orphan, true);
        return;
    }
    if (m->orphan >> s & 1) { /* the command of a forgotten queue: consumed, never shown to the guest, and its tag may be used again */
        med_ev_add(m, EV_LATE, 0, h, 0, 3, c->status, m->orphan, true);
        m->orphan &= ~(1u << s);
        m->orphan_wr &= ~(1u << s);
        m->st.late++;
        m->st.late_why[3]++;
        med_io_drain(m);
        return;
    }
#if MED_GPT
    if (m->gpt_run && s == m->gpt_h) { /* a step of the GPT commit, not a guest command */
        med_gpt_step_done(m, sf);
        med_io_drain(m);
        return;
    }
#endif
    t = m->slot_of[s];
    if (!(m->inflight >> t & 1) || ((m->done_mask | m->deferred_mask) >> t & 1)) { /* cannot happen: a live tag has a sent slot */
        med_ev_add(m, EV_LATE, t, h, 0, 4, c->status, m->orphan, true);
        m->st.late++;
        m->st.late_why[4]++;
        med_io_drain(m);
        return;
    }
    med_ev_add(m, EV_REAP, t, s, (u32)__builtin_popcount(m->inflight), sf, c->dw0, 0, sf != 0);
    lat = m->now_us > m->submit_us[t] ? m->now_us - m->submit_us[t] : 0;
    if (lat > 0xFFFFFFFFu)
        lat = 0xFFFFFFFFu;
    if (lat > m->st.maxlat_us)
        m->st.maxlat_us = (u32)lat;
    m->st.lat_n++;
    m->st.lat_sum_us += lat;
    if (sf == 0) { /* rd and bytes (wr) count completed commands that succeeded */
        if (m->gop[t] == IO_READ) {
            m->st.rd++;
            m->st.bytes += m->gbytes[t];
        }
#if MED_WRITE_BUILD
        else if (m->gop[t] == IO_WRITE) {
            m->st.wr++;
            m->st.bytes += m->gbytes[t];
        }
#endif
    }
    if (sf == 0 && m->gop[t] == IO_READ)
        med_overlay_apply(m, t, s);
    med_io_post(m, t, m->gcid[t], sf, c->dw0);
    med_io_drain(m);
}

bool med_io_sent_changes_disk(const struct nvme_med *m, u32 t)
{
#if MED_WRITE_BUILD
    if (m->gpt_run && t == m->gpt_t) /* the commit's current step runs on the slot of the guest's WRITE */
        return !m->gpt_step.verify;
    return m->gop[t] == IO_WRITE || m->gop[t] == IO_FLUSH;
#else
    (void)m, (void)t;
    return false;
#endif
}

static bool med_io_issue(struct nvme_med *m, u32 h, const struct nvme_sqe *hw, u32 bytes)
{
#if MED_WRITE_BUILD
    bool to_device = (hw->cdw0 & 0xFF) == IO_WRITE;
#else
    bool to_device = false;
#endif
    return m->hw.submit(m->hw.ctx, h + VANS_HW_TAG_BASE, hw, bytes, to_device);
}

#if MED_GPT
/* any of the 11 GPT LBAs (0-5, the backup array, the backup header) in [slba, slba + nlb0]; false without a staging */
static bool med_touches_gpt(const struct nvme_med *m, u64 slba, u32 nlb0)
{
    const struct gpt_raw *r;
    u64 last = slba + nlb0;
    if (!m->cfg.gpt || m->cfg.lba_bytes != MED_PAGE)
        return false;
    r = &m->cfg.gpt->ref;
    return slba <= 5 || (slba <= r->bak_arr_lba + 3 && last >= r->bak_arr_lba) || (slba <= r->bak_hdr_lba && last >= r->bak_hdr_lba);
}

static u64 med_gpt_now(const struct nvme_med *m)
{
    return m->g.now_us ? m->g.now_us(m->g.ctx) : m->now_us;
}

/* the commit is over without the hardware's answer or with a bad one: the staging is latched off and the guest holds an Internal Error */
static void med_gpt_fail(struct nvme_med *m)
{
    med_gpt_commit_done(m->cfg.gpt, false);
    m->gpt_run = false;
    med_log_gpt(m, "latched off", "");
    med_io_post(m, m->gpt_t, m->gcid[m->gpt_t], ST_INTERNAL, 0);
}

/* the next step of the commit goes to the hardware on a free tag; no step left: the guest's WRITE is done. The held slot stays a sent command all the way
 * (hwslot/slot_of follow the step), so a vANS reset or a dead controller treats it like any other. */
static void med_gpt_next(struct nvme_med *m)
{
    struct med_gpt_step st;
    struct nvme_sqe hw;
    u8 *buf = m->cfg.gpt_buf;
    u32 h, t = m->gpt_t, bytes = 0;
    if (!med_gpt_commit_next(m->cfg.gpt, &st)) {
        m->gpt_run = false;
        med_log_gpt(m, "commit ok steps=6", "");
        med_io_post(m, t, m->gcid[t], 0, 0);
        return;
    }
    if (nvme_tagpool_peek(&m->pool) < 0) {
        med_gpt_fail(m);
        return;
    }
    h = (u32)nvme_tagpool_get(&m->pool);
    m->hwslot[t] = (u8)h;
    m->slot_of[h] = (u8)t;
    m->gpt_h = (u8)h;
    m->gpt_step = st;
    memset(&hw, 0, sizeof(hw));
    hw.cdw0 = (st.flush ? IO_FLUSH : st.verify ? IO_READ : IO_WRITE) | ((h + VANS_HW_TAG_BASE) << 16);
    hw.nsid = 1;
    if (!st.flush) {
        u64 pa = m->cfg.gpt_buf_pa;
        u64 *list = (u64 *)(void *)(m->cfg.shadow + (u64)h * MED_PAGE);
        bytes = st.n * MED_PAGE;
        if (!st.verify)
            memcpy(buf, st.src, bytes); /* the stage is not page-aligned: the hardware reads the copy */
        if (m->g.sync)
            m->g.sync(m->g.ctx, buf, bytes);
        hw.prp1 = pa;
        hw.prp2 = st.n == 2 ? pa + MED_PAGE : 0;
        for (u32 k = 1; st.n > 2 && k < st.n; k++)
            list[k - 1] = pa + (u64)k * MED_PAGE;
        if (st.n > 2)
            hw.prp2 = m->cfg.shadow_pa + (u64)h * MED_PAGE;
        hw.cdw10 = (u32)st.lba;
        hw.cdw11 = (u32)(st.lba >> 32);
        hw.cdw12 = st.n - 1;
    }
    m->submit_us[t] = med_gpt_now(m);
    if (!med_io_issue(m, h, &hw, bytes)) {
        nvme_tagpool_put(&m->pool, h);
        med_gpt_fail(m);
    }
}

/* the hardware finished the step on hardware slot gpt_h (already back in the pool) with status field sf */
static void med_gpt_step_done(struct nvme_med *m, u32 sf)
{
    bool ok = sf == 0;
    if (ok && m->gpt_step.verify) {
        if (m->g.sync)
            m->g.sync(m->g.ctx, m->cfg.gpt_buf, m->gpt_step.n * MED_PAGE);
        ok = memcmp(m->cfg.gpt_buf, m->gpt_step.src, (size_t)m->gpt_step.n * MED_PAGE) == 0;
        if (!ok)
            med_log_gpt(m, "READBACK MISMATCH", "primary differs from the committed table");
    }
    if (!ok) {
        med_gpt_fail(m);
        return;
    }
    med_gpt_commit_done(m->cfg.gpt, true);
    med_gpt_next(m);
}

/* a guest WRITE wholly or partly on GPT LBAs, PRPs checked: gathered, staged and judged. GOOD without hardware while staging, 0x80 on a refusal, the slot held on a commit. */
static void med_gpt_write_cmd(struct nvme_med *m, u32 t, const struct nvme_sqe *s, u32 h, u32 bytes)
{
    u64 slba = ((u64)s->cdw11 << 32) | s->cdw10;
    u32 nlb0 = s->cdw12 & 0xFFFF, cid = s->cdw0 >> 16;
    char why[32] = "";
    enum med_gpt_wr r;
    if (m->gpt_run) { /* gpt_buf is in use by a running commit step */
        m->st.refused++;
        med_log_gpt(m, "refused", "busy");
        med_io_post(m, t, cid, ST_LBA_RANGE, 0);
        return;
    }
    if (!med_xfer(m, h, s->prp1, s->prp2, bytes, 0, m->cfg.gpt_buf, bytes, false)) {
        med_io_post(m, t, cid, ST_DATA_XFER, 0);
        return;
    }
    for (u32 i = 0; i <= nlb0; i++) { /* what this command changes against the disk's table, whatever the verdict (a refusal only comes with the last block of a table) */
        int idx = gpt_raw_index(&m->cfg.gpt->ref, slba + i);
        if (idx >= 0)
            wlog_gpt_diff(&m->cfg.gpt->ref, (u32)idx, m->cfg.gpt_buf + (u64)i * MED_PAGE, "nvme-wr:", med_log_diff, m);
    }
    r = med_gpt_write(m->cfg.gpt, slba, nlb0 + 1, m->cfg.gpt_buf, med_gpt_now(m), why, sizeof(why));
    if (r == MGW_REFUSED) {
        m->st.refused++;
        med_log_gpt(m, "refused", why);
        med_log_refused(m, slba, nlb0);
        med_io_post(m, t, cid, ST_LBA_RANGE, 0);
        return;
    }
    if (r != MGW_COMMIT) { /* staged, or the table is the one on the disk */
        med_io_post(m, t, cid, 0, 0);
        return;
    }
    m->gpt_run = true;
    m->gpt_t = (u8)t;
    m->gcid[t] = (u16)cid;
    m->gop[t] = IO_WRITE;
    m->gbytes[t] = 0;
    med_gpt_next(m);
}
#endif

/* the status of the checked copy, 0 if it may go to the hardware; *bytes is the transfer size, *prp2 what the hardware gets as PRP2 */
static u32 med_io_check(struct nvme_med *m, u32 h, const struct nvme_sqe *s, u32 *bytes, u64 *prp2)
{
#if MED_GPT
    bool gpt_wr = false;
#endif
#if MED_REH
    bool reh_wr = false;
#endif
    u32 op = s->cdw0 & 0xFF, nlb = s->cdw12 & 0xFFFF;
    u64 slba = ((u64)s->cdw11 << 32) | s->cdw10, len;
    int st;
    bool data = op == IO_READ;
#if MED_WRITE_BUILD
    data = data || op == IO_WRITE;
    if (op != IO_READ && op != IO_WRITE && op != IO_FLUSH) {
#elif MED_REH
    reh_wr = m->cfg.reh && op == REH_GUEST_OP_WRITE;
    data = data || reh_wr;
    if (op != IO_READ && !reh_wr && !(m->cfg.reh && op == REH_GUEST_OP_FLUSH)) {
#else
    if (op != IO_READ) {
#endif
        m->st.bad_op++;
        return ST_INVALID_OPCODE;
    }
    if (s->cdw0 & 0xC300u) /* FUSE (9:8) and PSDT (15:14): no fused pairs, no SGL */
        return ST_INVALID_FIELD;
    *bytes = 0;
    *prp2 = 0;
    if (s->nsid != 1)
        return ST_INVALID_NS;
#if MED_WRITE_BUILD
    /* writes off (the boot window check refused): the info page says so and the driver sends no WRITE; one that arrives anyway is refused here, whatever the window says */
    if (op == IO_WRITE && !(m->info.flags & VANS_INFO_WRITE_ENABLED)) {
        m->st.refused++;
        return ST_LBA_RANGE;
    }
#endif
    if (!data)
        return 0; /* FLUSH */
    len = ((u64)nlb + 1) * m->cfg.lba_bytes;
    if (slba >= m->cfg.nsze || nlb >= m->cfg.nsze - slba) { /* SLBA + NLB < nsze without overflow */
#if MED_WRITE_BUILD
        if (op == IO_WRITE)
            m->st.refused++;
#endif
        return ST_LBA_RANGE;
    }
    if (len > MED_MDTS_BYTES)
        return ST_INVALID_FIELD;
    *bytes = (u32)len;
#if MED_REH
    if (reh_wr && m->cfg.lba_bytes != MED_PAGE) /* the overlay and the GPT classes are 4096-byte blocks */
        return ST_INVALID_FIELD;
#endif
#if MED_GPT
    if (op == IO_WRITE && med_touches_gpt(m, slba, nlb)) {
        if (nlb >= MED_GPT_MAX_BLOCKS) { /* cannot lie wholly in GPT LBAs */
            m->st.refused++;
            return ST_LBA_RANGE;
        }
        gpt_wr = true;
    }
#endif
#if MED_WRITE_BUILD
    if (op == IO_WRITE
#if MED_GPT
        && !gpt_wr
#endif
    ) {
        /* the window is the info page's: a window of zero (the reset state, or a window med_window_check refused) is disabled */
        struct med_window w = {.first = m->info.win_first, .last = m->info.win_last};
        w.enabled = w.last != 0 && w.last >= w.first;
        if (!med_guard_write(&w, s->nsid, slba, nlb, m->cfg.lba_bytes, MED_MDTS_BYTES)) {
            m->st.refused++;
            med_log_refused(m, slba, nlb);
            return ST_LBA_RANGE;
        }
    }
#endif
    st = med_prp_build(&m->cfg, s, *bytes, m->g.read, m->g.ctx, (u64 *)(void *)(m->cfg.shadow + (u64)h * MED_PAGE), prp2);
    if (st)
        m->st.bad_dma++;
#if MED_GPT
    else if (gpt_wr)
        return ST_GPT;
#endif
#if MED_REH
    else if (reh_wr)
        return ST_REH;
#endif
    return (u32)st;
}

/* checks on the copy s, then the hardware submit on the next hardware tag of the free list (the caller saw one: nvme_tagpool_peek >= 0). The shadow
 * page is the one of that hardware tag, so an orphan of another tag never shares it. A refusal takes no hardware tag. Slot t is in flight on a submit. */
static void med_io_run(struct nvme_med *m, u32 t, const struct nvme_sqe *s_in)
{
    struct nvme_sqe s = *s_in, hw;
    u32 bytes, st, h = (u32)nvme_tagpool_peek(&m->pool);
    u64 prp2;
    st = med_io_check(m, h, &s, &bytes, &prp2);
#if MED_WRITE_BUILD
    /* writes off: nothing is dirty and the controller is not touched on the guest's behalf; the guest sees success */
    if (!st && (s.cdw0 & 0xFF) == IO_FLUSH && !(m->info.flags & VANS_INFO_WRITE_ENABLED)) {
        m->st.flush_dropped++;
        med_io_post(m, t, s.cdw0 >> 16, 0, 0);
        return;
    }
#endif
#if MED_GPT
    if (st == ST_GPT) {
        med_gpt_write_cmd(m, t, &s, h, bytes);
        return;
    }
    if (!st && (s.cdw0 & 0xFF) == IO_FLUSH && m->cfg.gpt) { /* a FLUSH ends a staged GPT that was never completed */
        u32 before = med_gpt_stats(m->cfg.gpt)->reverts_flush;
        med_gpt_flush(m->cfg.gpt);
        if (med_gpt_stats(m->cfg.gpt)->reverts_flush != before)
            med_log_gpt(m, "revert flush", "");
    }
#endif
#if MED_REH
    if (st == ST_REH) {
        med_reh_write_cmd(m, t, &s, h, bytes);
        return;
    }
    if (!st && m->cfg.reh && (s.cdw0 & 0xFF) == REH_GUEST_OP_FLUSH) {
        med_reh_flush_cmd(m, t, &s);
        return;
    }
#endif
    if (st) { /* the slot is free once the guest has seen the error: med_io_post */
        med_io_post(m, t, s.cdw0 >> 16, st, 0);
        return;
    }
    memset(&hw, 0, sizeof(hw)); /* only the fields of the plain command; MPTR, PRINFO/FUA bits and the DSM/reference dwords stay 0 */
    h = (u32)nvme_tagpool_get(&m->pool); /* the one peeked above */
    m->hwslot[t] = (u8)h;
    m->slot_of[h] = (u8)t;
    hw.cdw0 = (s.cdw0 & 0xFF) | ((h + VANS_HW_TAG_BASE) << 16);
    hw.nsid = 1;
    hw.prp1 = s.prp1;
    hw.prp2 = prp2;
#if MED_WRITE_BUILD
    if ((s.cdw0 & 0xFF) != IO_FLUSH) /* cdw10/11 are reserved for FLUSH: nothing the guest chose reaches the coprocessor */
#endif
    {
        hw.cdw10 = s.cdw10;
        hw.cdw11 = s.cdw11;
        hw.cdw12 = s.cdw12 & 0xFFFF;
    }
    m->inflight |= 1u << t;
    m->gcid[t] = (u16)(s.cdw0 >> 16);
    m->gop[t] = (u8)(s.cdw0 & 0xFF); /* rd, wr and bytes are counted when the command completes */
    m->gbytes[t] = bytes;
    m->gslba[t] = ((u64)s.cdw11 << 32) | s.cdw10;
    m->gprp1[t] = s.prp1;
    m->gprp2[t] = s.prp2;
    m->submit_us[t] = m->g.now_us ? m->g.now_us(m->g.ctx) : m->now_us; /* the poll only runs while a tag is in flight: m->now_us is stale for the first doorbell after a quiet spell */
    med_ev_add(m, EV_SUB, t, h, (u32)__builtin_popcount(m->inflight), (u32)m->gslba[t], bytes, 0, false);
    if (!med_io_issue(m, h, &hw, bytes)) { /* the hardware op refused the command: the guest gets Internal Error and the tag goes back */
        nvme_tagpool_put(&m->pool, h);
        m->st.refused++;
        med_io_post(m, t, m->gcid[t], ST_INTERNAL, 0);
    }
}

/* one accepted SQ doorbell with n commands in flight (the new one included): the high-water mark, the in-flight histogram and the gap to the previous doorbell */
static void med_io_db_stats(struct nvme_med *m, u32 n)
{
    u64 now = m->g.now_us ? m->g.now_us(m->g.ctx) : m->now_us;
    u32 b = n <= 2 ? n - 1 : n <= 4 ? 2 : n <= 8 ? 3 : n <= 16 ? 4 : 5;
    if (n > m->st.inflight_max)
        m->st.inflight_max = n;
    m->st.db_n++;
    m->st.db_inflight_sum += n;
    m->st.db_hist[b]++;
    if (m->last_db_us && now >= m->last_db_us) {
        u64 gap = now - m->last_db_us;
        u32 g32 = gap > 0xFFFFFFFFu ? 0xFFFFFFFFu : (u32)gap;
        if (!m->st.db_gap_min_us || g32 < m->st.db_gap_min_us)
            m->st.db_gap_min_us = g32 ? g32 : 1; /* 0 means "none seen yet" */
        m->st.db_gap_n++;
        m->st.db_gap_sum_us += gap;
    }
    m->last_db_us = now ? now : 1;
}

bool med_io_db(struct nvme_med *m, u32 t)
{
    struct nvme_sqe s;
    if (!(m->csts & CSTS_RDY) || (m->csts & CSTS_CFS) || !m->iosq_on || !m->iocq_on) {
        med_ev_add(m, EV_SQBAD, t, m->csts & 0xFF, 0, 1, m->inflight, 0, false); /* the guest write is then counted ignored: that one is the anomaly */
        return false;
    }
    if (t >= VANS_GUEST_TAGS || t >= m->iosq_depth || (m->inflight >> t & 1)) {
        med_ev_add(m, EV_SQBAD, t, m->csts & 0xFF, 0, 2, m->inflight, 0, true);
        m->st.bad_tag++;
        return true;
    }
    if (!m->g.read(m->g.ctx, m->iosq + (u64)MED_SQE_BYTES * t, &s, sizeof(s))) { /* the one read of the guest SQE */
        m->csts |= CSTS_CFS;
        return true;
    }
    m->inflight |= 1u << t;
    med_io_db_stats(m, (u32)__builtin_popcount(m->inflight));
    if (nvme_tagpool_peek(&m->pool) < 0) { /* every hardware tag is live (orphans of a forgotten queue hold some): */
        med_ev_add(m, EV_DEFER, t, 0, 0, 0, 0, 0, false);
        m->deferred[t] = s;               /* the raw copy waits, its checks and the shadow list copy run in med_io_drain after a reap frees a tag */
        m->deferred_mask |= 1u << t;
        return true;
    }
    med_io_run(m, t, &s);
    return true;
}

/* a hardware tag came back: the commands that waited for one go out, lowest slot first, while the free list has a tag */
static void med_io_drain(struct nvme_med *m)
{
    for (u32 t = 0; t < VANS_GUEST_TAGS && m->deferred_mask && nvme_tagpool_peek(&m->pool) >= 0; t++) {
        if (m->deferred_mask >> t & 1) {
            m->deferred_mask &= ~(1u << t);
            med_io_run(m, t, &m->deferred[t]);
        }
    }
}

void med_io_tick(struct nvme_med *m, u64 now_us)
{
#if MED_WRITE_BUILD || MED_REH
    char line[160];
    if (m->cfg.wagg && wlog_agg_due(m->cfg.wagg, now_us)) { /* due whether or not any per-write line was asked for */
        if (m->g.log && !wlog_agg_idle(m->cfg.wagg) && wlog_agg_line(line, sizeof(line), MED_LOG_PREFIX, m->cfg.wagg) > 0) /* a window without a write prints nothing */
            m->g.log(m->g.ctx, line);
        wlog_agg_roll(m->cfg.wagg, now_us);
    }
#endif
#if MED_GPT
    if (m->cfg.gpt) {
        u32 before = med_gpt_stats(m->cfg.gpt)->reverts_timeout;
        med_gpt_tick(m->cfg.gpt, now_us);
        if (med_gpt_stats(m->cfg.gpt)->reverts_timeout != before)
            med_log_gpt(m, "revert timeout", "");
    }
#endif
    (void)m;
    (void)now_us;
}

#if MED_GPT
void med_gpt_abort(struct nvme_med *m)
{
    if (!m->gpt_run)
        return;
    med_gpt_commit_done(m->cfg.gpt, false);
    m->gpt_run = false;
    med_log_gpt(m, "latched off", "");
}
#endif
