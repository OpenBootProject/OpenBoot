// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "agx_irq.h"

enum agx_irq_line_role agx_irq_line_role(uint32_t aic_line)
{
    switch (aic_line) {
    case AGX_IRQ_LINE_SGX_RING_DRAIN_AIC: return AGX_IRQ_LINE_SGX_RING_DRAIN;
    case AGX_IRQ_LINE_SGX_MCW_DSID_AIC: return AGX_IRQ_LINE_SGX_MCW_DSID;
    case AGX_IRQ_LINE_SGX_SAPT_AIC: return AGX_IRQ_LINE_SGX_SAPT;
    case AGX_IRQ_LINE_ASC_INBOX_EMPTY_AIC: return AGX_IRQ_LINE_ASC_INBOX_EMPTY;
    case AGX_IRQ_LINE_ASC_OUTBOX_AIC: return AGX_IRQ_LINE_ASC_OUTBOX;
    case 2448: case 2449: case 2450: case 2451: case 2806: /* */
        return AGX_IRQ_LINE_NOT_CREATED;
    default: return AGX_IRQ_LINE_NONE;
    }
}

enum agx_irq_line_role agx_irq_crs_role(unsigned index)
{
    switch (index) {
    case AGX_IRQ_CRS_INDEX_OUTBOX: return AGX_IRQ_LINE_ASC_OUTBOX;
    case AGX_IRQ_CRS_INDEX_MCW: return AGX_IRQ_LINE_SGX_MCW_DSID;
    case AGX_IRQ_CRS_INDEX_SAPT: return AGX_IRQ_LINE_SGX_SAPT;
    default: return AGX_IRQ_LINE_NONE;
    }
}

enum agx_irq_line_role agx_irq_crs_classify(unsigned index, uint32_t vector)
{
    enum agx_irq_line_role as_aic = agx_irq_line_role(vector);

    if (as_aic == AGX_IRQ_LINE_NOT_CREATED || as_aic == AGX_IRQ_LINE_ASC_INBOX_EMPTY || as_aic == AGX_IRQ_LINE_SGX_RING_DRAIN)
        return as_aic;
    return agx_irq_crs_role(index);
}

_Bool agx_irq_line_wanted(uint32_t aic_line)
{
    enum agx_irq_line_role role = agx_irq_line_role(aic_line);

    return role != AGX_IRQ_LINE_NONE && role != AGX_IRQ_LINE_NOT_CREATED && ((AGX_IRQ_ROLES_WANTED >> role) & 1u);
}

_Bool agx_irq_line_wanted_with(uint32_t aic_line, _Bool fwring_ready)
{
    /* Ruling D-8: 450 (sgx idx 4, the ring drain) is wanted only once agx_fwring drains (agx_fwring_ready); every other line as before */
    if (agx_irq_line_role(aic_line) == AGX_IRQ_LINE_SGX_RING_DRAIN)
        return fwring_ready;
    return agx_irq_line_wanted(aic_line);
}

static uint32_t gfx_rd(agx_dev *dev, uint32_t off) { return agx_rd32(dev->os, dev->gfx_base + off); }
static void gfx_wr(agx_dev *dev, uint32_t off, uint32_t v) { agx_wr32(dev->os, dev->gfx_base + off, v); }

uint32_t agx_irq_read_status(agx_dev *dev)
{
    uint32_t status = 0, sapt;

    /* GPC (0xe01014) is not polled: its lines are not created on this Mac (agx_irq.h) */
    if (gfx_rd(dev, AGX_MMU_MCW_IRQ_PEND))
        status |= AGX_IRQ_BIT(AGX_IRQ_MCW_DSID);
    /* SAPT (2465) is fatal and has no ack: handleSAPTInterrupt only reads 0xd24044/48/50/54 and then panics, nothing in the corpus writes
     * the block. The first violation is latched with the whole fault block and
     * claimed once, so the caller can report it; afterwards the source is not claimed and its registers are not read again (the line
     * cannot be lowered from here, so re-reading it would only spin; the caller has reported the fault, dxgkrnl owns what comes next). */
    if (!dev->sapt_fatal && ((sapt = gfx_rd(dev, AGX_MMU_SAPT_ERR_STATUS_0)) & AGX_MMU_SAPT_ERR_STATUS_0_VIOLATION)) {
        dev->sapt_fault.status = sapt; /* the same read, so the block is the handler's four reads */
        dev->sapt_fault.err_status = gfx_rd(dev, AGX_MMU_SAPT_FIELD_1);
        dev->sapt_fault.axi_req = gfx_rd(dev, AGX_MMU_SAPT_FIELD_2);
        dev->sapt_fault.info = gfx_rd(dev, AGX_MMU_SAPT_FIELD_3);
        dev->sapt_fatal = 1;
        status |= AGX_IRQ_BIT(AGX_IRQ_SAPT);
    }
    return status;
}

/* handleGPCHostInterrupts: read 0xe01014, write the value back when nonzero. The kext
 * does this only when isFenderPowerEnabled; that probe's register is not on the observation pages read here. */
static void ack_gpc(agx_dev *dev)
{
    uint32_t v = gfx_rd(dev, AGX_GFX_GPC_HOST_IRQ_STATUS);

    if (v)
        gfx_wr(dev, AGX_GFX_GPC_HOST_IRQ_STATUS, v);
}

/* handleMCWInterrupt: pend bit 1 is the only supported event ("Only DS ID clear completion event is
 * supported" otherwise); DS ID from 0xd40e14 bits 15:8; ack = write 0x200 to 0xd40400 + 4*dsid and
 * read it back */
static agx_status ack_mcw(agx_dev *dev)
{
    uint32_t pend = gfx_rd(dev, AGX_MMU_MCW_IRQ_PEND);
    uint32_t dsid;

    if (!(pend & AGX_MMU_MCW_IRQ_PEND_DSID_CLEAR)) {
        if (pend)
            agx_log(dev->os, "agx_irq: MCW_IRQ_PEND %#x without DS-ID clear bit\n", pend);
        return pend ? AGX_EIO : AGX_OK;
    }
    dsid = (gfx_rd(dev, AGX_MMU_MCW_DSID_INFO) >> AGX_MMU_MCW_DSID_INFO_SHIFT) & AGX_MMU_MCW_DSID_INFO_MASK;
    gfx_wr(dev, AGX_MMU_MCW_DSID_ACK(dsid), AGX_MMU_MCW_DSID_ACK_VALUE);
    (void)gfx_rd(dev, AGX_MMU_MCW_DSID_ACK(dsid));
    return AGX_OK;
}

agx_status agx_irq_ack(agx_dev *dev, uint32_t bits)
{
    agx_status st = AGX_OK;

    if (!dev || !dev->os || bits >> AGX_IRQ_SOURCES)
        return AGX_EINVAL;
    if (bits & (AGX_IRQ_BIT(AGX_IRQ_GPC_A) | AGX_IRQ_BIT(AGX_IRQ_GPC_B) | AGX_IRQ_BIT(AGX_IRQ_GPC_C)))
        ack_gpc(dev);
    if (bits & AGX_IRQ_BIT(AGX_IRQ_MCW_DSID))
        st = ack_mcw(dev);
    /* 0 and 4: the ack is the ring read-index advance of the ring consumer.
     * 7: fatal, the handler panics and acks nothing. */
    if (bits & AGX_IRQ_BIT(AGX_IRQ_INVALID_5)) {
        /* masked by interrupts-valid = 0xdf, no source is created; whether the line is ever asserted is
         * UNRESOLVED  */
        agx_log(dev->os, "agx_irq: source 5 (IRQ 2806) not created on this Mac, meaning UNRESOLVED, no ack known\n");
        st = AGX_EUNRESOLVED;
    }
    return st;
}

agx_status agx_irq_dispatch(agx_dev *dev, uint32_t status, void (*on_event)(agx_dev *, enum agx_irq_src))
{
    agx_status st;

    if (!dev || !dev->os || !on_event || status >> AGX_IRQ_SOURCES)
        return AGX_EINVAL;
    for (unsigned i = 0; i < AGX_IRQ_SOURCES; i++)
        if (status & AGX_IRQ_BIT(i))
            on_event(dev, (enum agx_irq_src)i);
    st = agx_irq_ack(dev, status);
    if (st == AGX_OK && (status & AGX_IRQ_BIT(AGX_IRQ_SAPT)))
        st = AGX_EIO;
    return st;
}

_Bool agx_irq_log_changed(struct agx_irq_logmemo *m, uint32_t pending, uint32_t overflows, uint32_t *repeats)
{
    if (!m)
        return 0;
    if (m->valid && m->pending == pending && m->overflows == overflows) {
        if (m->silent != ~0u)
            m->silent++;
        return 0;
    }
    /* 154b: a DPC that alternates between two source sets changes the pair on every run and wrote 2542 lines (206 KB of the 512 KiB extended log) in 6 minutes. After AGX_IRQ_LOG_LINES lines
     * only an overflow change, or AGX_IRQ_LOG_EVERY runs without a line, writes the next one (the pair then is whatever the run has). */
    if (m->valid && m->overflows == overflows && m->lines >= AGX_IRQ_LOG_LINES && m->silent < AGX_IRQ_LOG_EVERY) {
        if (m->silent != ~0u)
            m->silent++;
        return 0;
    }
    if (repeats)
        *repeats = m->silent;
    m->valid = 1;
    m->pending = pending;
    m->overflows = overflows;
    m->silent = 0;
    if (m->lines != ~0u)
        m->lines++;
    return 1;
}
