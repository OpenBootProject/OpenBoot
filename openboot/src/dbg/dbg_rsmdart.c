/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#include "dbg/dbg_rsmdart.h"
#include "dbg/dbg_util.h"
#include <stdarg.h>

#define TLB_POLLS 100000u

u32 dbg_rsmdart_tbl_pages(u64 iova, u64 len)
{
    if (!len || len > RSMDART_MAX_LEN || iova >> USBPT_DART_VA_BITS || (iova + len - 1) >> USBPT_DART_VA_BITS || (iova >> USBPT_DART_L0_SHIFT) != ((iova + len - 1) >> USBPT_DART_L0_SHIFT))
        return 0;
    return 2 + (u32)(((iova + len - 1) >> USBPT_DART_L1_SHIFT) - (iova >> USBPT_DART_L1_SHIFT) + 1);
}

int dbg_rsmdart_build(void *tbl, u64 tbl_pa, u64 iova, u64 pa, u64 len)
{
    u64 *l0 = (u64 *)tbl, *l1 = l0 + RSMDART_PAGE / 8, *l2 = l1 + RSMDART_PAGE / 8;

    if ((iova | pa | len | tbl_pa) & (RSMDART_PAGE - 1) || !len)
        return RSMDART_E_ARG;
    if (!dbg_rsmdart_tbl_pages(iova, len) || iova + len < iova)
        return RSMDART_E_RANGE;
    for (u64 i = 0; i < RSMDART_TBL_PAGES * RSMDART_PAGE / 8; i++)
        l0[i] = 0;
    l0[(iova >> USBPT_DART_L0_SHIFT) & 0x7ff] = usbpt_dart_tbl(tbl_pa + RSMDART_PAGE);
    /* one L2 page per 32 MiB span, in IOVA order after L1 */
    for (u64 span = iova >> USBPT_DART_L1_SHIFT; span <= (iova + len - 1) >> USBPT_DART_L1_SHIFT; span++)
        l1[span & 0x7ff] = usbpt_dart_tbl(tbl_pa + (2 + (span - (iova >> USBPT_DART_L1_SHIFT))) * RSMDART_PAGE);
    for (u64 off = 0; off < len; off += RSMDART_PAGE) {
        u64 span = ((iova + off) >> USBPT_DART_L1_SHIFT) - (iova >> USBPT_DART_L1_SHIFT);

        l2[span * (RSMDART_PAGE / 8) + (((iova + off) >> USBPT_DART_L2_SHIFT) & 0x7ff)] = usbpt_dart_pte(pa + off);
    }
    return 0;
}

int dbg_rsmdart_publish(dbg_rsmdart_wr wr, void *ctx, u64 iova, u32 capacity, u32 transfer)
{
    if ((iova & (RSMDART_PAGE - 1)) || iova >> USBPT_DART_VA_BITS || !capacity || !transfer)
        return RSMDART_E_ARG;
    if (wr(ctx, RSMDART_HDR_DOORBELL, RSMDART_HDR_RING) || wr(ctx, RSMDART_HDR_VERSION, RSMDART_HDR_VERSION_VAL) || wr(ctx, RSMDART_HDR_CAPACITY, capacity) ||
        wr(ctx, RSMDART_HDR_TRANSFER, transfer) || wr(ctx, RSMDART_HDR_BASE_LO, (u32)iova) || wr(ctx, RSMDART_HDR_BASE_HI, (u32)(iova >> 32)) ||
        wr(ctx, RSMDART_HDR_MAGIC, RSMDART_HDR_MAGIC_VAL) || wr(ctx, RSMDART_HDR_DOORBELL, RSMDART_HDR_ARM))
        return RSMDART_E_FAULT;
    return 0;
}

bool dbg_rsmdart_in_window(u64 base, u64 size, u64 addr, u64 len)
{
    return len && addr >= base && addr - base < size && len <= size - (addr - base);
}

static int tlb_flush(dbg_rsmdart_rd rd, dbg_rsmdart_wr wr, void *ctx, u32 sid)
{
    u32 v = 0;

    if (wr(ctx, RSMDART_OFF_TLB_CMD, USBPT_DART_TLB_FLUSH_SID(sid)))
        return RSMDART_E_FAULT;
    for (u32 i = 0; i < TLB_POLLS; i++) {
        if (rd(ctx, RSMDART_OFF_TLB_CMD, &v))
            return RSMDART_E_FAULT;
        if (!(v & RSMDART_TLB_BUSY))
            return 0;
    }
    return RSMDART_E_TLB;
}

int dbg_rsmdart_program(dbg_rsmdart_rd rd, dbg_rsmdart_wr wr, void *ctx, struct dbg_rsmdart_saved *st, u32 sid, u32 tcr, u32 ttbr_val, bool set_ttbr)
{
    u32 en = RSMDART_OFF_ENABLE + 4 * (sid / 32), t, b, rtcr, rttbr;
    int rc;

    if (sid >= RSMDART_MAX_SID)
        return RSMDART_E_ARG;
    if (!st->valid) {
        u32 e;

        if (rd(ctx, RSMDART_OFF_TCR + 4 * sid, &t) || rd(ctx, RSMDART_OFF_TTBR + 4 * sid, &b) || rd(ctx, en, &e))
            return RSMDART_E_FAULT;
        st->sid = sid;
        st->tcr = t;
        st->ttbr = b;
        st->enable_bit = (e >> (sid % 32)) & 1;
        st->valid = 1;
    }
    if (set_ttbr && wr(ctx, RSMDART_OFF_TTBR + 4 * sid, ttbr_val))
        return RSMDART_E_FAULT;
    if (wr(ctx, RSMDART_OFF_TCR + 4 * sid, tcr) || wr(ctx, en, 1u << (sid % 32)))
        return RSMDART_E_FAULT;
    if ((rc = tlb_flush(rd, wr, ctx, sid)))
        return rc;
    if (rd(ctx, RSMDART_OFF_TCR + 4 * sid, &rtcr) || rd(ctx, RSMDART_OFF_TTBR + 4 * sid, &rttbr))
        return RSMDART_E_FAULT;
    return rtcr == tcr && (!set_ttbr || rttbr == ttbr_val) ? 0 : RSMDART_E_READBACK;
}

int dbg_rsmdart_restore(dbg_rsmdart_rd rd, dbg_rsmdart_wr wr, void *ctx, struct dbg_rsmdart_saved *st)
{
    u32 sid = st->sid;
    int rc;

    if (!st->valid)
        return RSMDART_E_ARG;
    if (wr(ctx, RSMDART_OFF_TTBR + 4 * sid, st->ttbr) || wr(ctx, RSMDART_OFF_TCR + 4 * sid, st->tcr))
        return RSMDART_E_FAULT;
    if (!st->enable_bit && wr(ctx, RSMDART_OFF_DISABLE + 4 * (sid / 32), 1u << (sid % 32)))
        return RSMDART_E_FAULT;
    if ((rc = tlb_flush(rd, wr, ctx, sid)))
        return rc;
    st->valid = 0;
    return 0;
}

struct out {
    char *buf;
    size_t cap, len;
};

static void __attribute__((format(printf, 2, 3))) add(struct out *o, const char *fmt, ...)
{
    va_list ap;
    size_t left = o->cap - o->len;
    int n;

    if (left <= 1)
        return;
    va_start(ap, fmt);
    n = dbg_vsnprintf(o->buf + o->len, (u32)left, fmt, ap);
    va_end(ap);
    o->len += (size_t)n < left ? (size_t)n : left - 1;
}

static void word(struct out *o, dbg_rsmdart_rd rd, void *ctx, const char *name, u32 off)
{
    u32 v;

    if (rd(ctx, off, &v))
        add(o, " %s=<fault>", name);
    else
        add(o, " %s=0x%08x", name, v);
}

/* the words the error handlers of m1n1 (dart8110.py: 0x160, 0x164, 0x178, 0x180.., 0x1a0.., ERR_SECONDARY 0x1c0..) and Linux (ERROR_STREAMS 0x1c0..) read or write */
static const u16 err_regs[] = {0x160, 0x164, 0x178, 0x180, 0x184, 0x188, 0x18c, 0x1a0, 0x1a4, 0x1a8, 0x1ac, 0x1b0, 0x1b4, 0x1b8, 0x1bc,
                               0x1c0, 0x1c4, 0x1c8, 0x1cc, 0x1d0, 0x1d4, 0x1d8, 0x1dc};

size_t dbg_rsmdart_format_diag(dbg_rsmdart_rd rd, void *ctx, const struct dbg_rsmdart_saved *st, char *buf, size_t cap)
{
    struct out o = {buf, cap, 0};

    if (cap == 0)
        return 0;
    u32 p3;

    add(&o, "rsmdart: base=0x%lx", (unsigned long)RSMDART_BASE);
    word(&o, rd, ctx, "params3", RSMDART_OFF_PARAMS3);
    if (!rd(ctx, RSMDART_OFF_PARAMS3, &p3))
        add(&o, " (va_width=%u pa_width=%u)", (p3 >> 16) & 0x3f, (p3 >> 24) & 0x3f);
    word(&o, rd, ctx, "params4", RSMDART_OFF_PARAMS4);
    word(&o, rd, ctx, "protect", RSMDART_OFF_PROTECT);
    word(&o, rd, ctx, "diag_lock", RSMDART_OFF_DIAG_LOCK);
    word(&o, rd, ctx, "enable", RSMDART_OFF_ENABLE);
    add(&o, "\nrsmdart:");
    word(&o, rd, ctx, "error", RSMDART_OFF_ERROR);
    word(&o, rd, ctx, "error_disable", RSMDART_OFF_ERROR_MASK);
    word(&o, rd, ctx, "addr_hi", RSMDART_OFF_ERROR_ADDR_HI);
    word(&o, rd, ctx, "addr_lo", RSMDART_OFF_ERROR_ADDR_LO);
    add(&o, "\nrsmdart: err-regs");
    for (u32 i = 0; i < sizeof err_regs / sizeof err_regs[0]; i++) {
        u32 v;

        if (rd(ctx, err_regs[i], &v))
            add(&o, " %x=<fault>", err_regs[i]);
        else
            add(&o, " %x=%08x", err_regs[i], v);
    }
    add(&o, "\n");
    /* the fault record the USB DARTs of this SoC show at 0x8004..0x8014 (usbpt dart: flags, IOVA lo/hi at 0x8008/0x800c); noise where no fault happened */
    add(&o, "rsmdart: rec");
    u32 rec[5] = {0};
    bool rec_ok = true;

    for (u32 i = 0; i < 5; i++) {
        if (rd(ctx, RSMDART_OFF_REC + 4 * i, &rec[i])) {
            rec_ok = false;
            add(&o, " <fault>");
        } else
            add(&o, " %08x", rec[i]);
    }
    add(&o, "\n");
    if (rec_ok) {
        u64 iova = dbg_rsmdart_rec_iova(rec[1], rec[2]);

        add(&o, "rsmdart: rec flags=0x%x iova=0x%lx in_aperture=%u (flag bits unverified: not in m1n1 or Linux)\n", rec[0], (unsigned long)iova, dbg_rsmdart_rec_in_aperture(iova) ? 1u : 0u);
    }
    for (u32 sid = 0; sid < RSMDART_MAX_SID; sid++) {
        add(&o, "rsmdart: sid%u", sid);
        word(&o, rd, ctx, "tcr", RSMDART_OFF_TCR + 4 * sid);
        word(&o, rd, ctx, "ttbr", RSMDART_OFF_TTBR + 4 * sid);
        add(&o, "\n");
    }
    for (u32 sid = 0; st && sid < RSMDART_MAX_SID; sid++)
        if (st[sid].valid)
            add(&o, "rsmdart: saved sid%u tcr=0x%08x ttbr=0x%08x enabled=%u\n", sid, st[sid].tcr, st[sid].ttbr, st[sid].enable_bit);
    if (o.len == 0 || o.buf[o.len - 1] != '\n') {
        if (o.len == o.cap - 1)
            o.len--;
        o.buf[o.len++] = '\n';
    }
    o.buf[o.len] = 0;
    return o.len;
}
