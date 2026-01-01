/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

/*
 * The zero-copy GOP's hardware sequence (make DCP_ZC=1), see dcp_zc.h. It is dcp_probe.c's proven path
 * (probes 2e-2g on the M5 Pro) with the experiments, the dumps and the swap back left out; the frames
 * come from dcp_zc_proto.c and the DART table math from dcp_zc_dart.c. Ported from the probe:
 *   step_handshake / handle / buffer_request  RTKit bring-up and the system endpoints' answers
 *   afk_msg / afk_ring_init / afk_rx_drain    the AFK ring on 0x23 (header 0x180, rptr 0x80, wptr 0x100)
 *   afk_tx / afk_open / ib_cmd2 / live        the TX ring write, OPEN, a command with its liveness checks
 *   map_ready / leaf_slot_l0 / tlb_flush_dart / surf_pick / surf_map_in   the DART maps and the flush
 *   step 8 / step 9 (set_power alone, then swap_begin / swap_set_layer / swap_end)
 * (make DCP_ZC_MODE120=1 adds one set_mode for the 120 Hz timing after set_power(1).)
 * Never sends set_surface, set_power(0), a power-off or shutdown message, never sends AP_PWR_STATE a
 * second time (p2e-a: the IOP crashed), never changes or unmaps an existing DART entry, never swaps
 * back. Console: one line per phase, "dcp_zc: <phase> ok at <ms> ms" or "dcp_zc: <phase> fail <reason> at
 * <ms> ms" with a reason below 16 (R_*), or "fail rc=0x<hex>" when the DCP answered with a non-zero retcode.
 */

#include "dbg/dbg_config.h"
#include "adt.h"
#include "asc.h"
#include "dcp_zc.h"
#include "dcp_zc_dart.h"
#include "dcp_zc_proto.h"
#include "heap_holes.h"
#include "malloc.h"
#include "memory.h"
#include "string.h"
#include "types.h"
#include "utils.h"
#include "xnuboot.h"

#define DCP_PATH       "/arm-io/dcp"
#define DCP_DART_PATH  "/arm-io/dart-dcp"
#define DISP_DART_PATH "/arm-io/dart-disp0"

/* the timeouts, in ms */
#define BUDGET_MS   15000 /* the whole run */
#define T_HELLO     2000
#define T_BOOT      3000  /* EPMAP, buffer requests, the power handshake after HELLO */
#define T_BUFREQ    500   /* answering one buffer request */
#define T_RING      2000  /* RBEP_INIT to START_ACK */
#define T_ANNOUNCE  3000
#define T_CMD       2000
#define T_TXCONS    500   /* the IOP's TX ring rptr catching up with our wptr */
#define T_SETTLE    1000  /* after set_power: serve the mailbox, watch for a crash */
#define T_START_EP  100   /* after START_EP 0x23, as the probe */
#define US_A2I      20000 /* the A2I mailbox draining after a ring write */

/* the failure reasons printed as the fail code */
enum { R_TIMEOUT = 1, R_BUDGET, R_TX, R_BAD, R_CRASH, R_POOL, R_ARGS, R_DART };

#define MODE120_FPS  0x00780001u /* 120.00 fps, 16.16 */
#define MODE_LIST_MAX 0x200      /* the first 20 entries of a mode list are kept */

/* asc.c's offsets */
#define ASC_CPU_CONTROL      0x44
#define ASC_CPU_RUN          0x10
#define ASC_MBOX_A2I_CONTROL 0x8110
#define ASC_MBOX_EMPTY       BIT(17)

/* dart.c's T8110 offsets */
#define T8110_TCR               0x1000
#define T8110_TTBR              0x1400
#define T8110_TTBR_V            BIT(0)
#define T8110_TTBR_A            GENMASK(29, 2)
#define T8110_TCR_3LVL          BIT(3)
#define T8110_TLB_CMD           0x80
#define T8110_TLB_CMD_BUSY      BIT(31)
#define T8110_TLB_CMD_OP        GENMASK(10, 8)
#define T8110_TLB_CMD_FLUSH_SID 1
#define T8110_TLB_CMD_STREAM    GENMASK(7, 0)
#define DART_FLUSH_US           1000

/* rtkit.c's wire constants */
#define MGMT_TYPE       GENMASK(59, 52)
#define MGMT_PWR        GENMASK(15, 0)
#define MSG_HELLO       1
#define MSG_HELLO_ACK   2
#define MSG_START_EP    5
#define MSG_IOP_PWR     6
#define MSG_IOP_PWR_ACK 7
#define MSG_EPMAP       8
#define MSG_AP_PWR      0xb
#define EPMAP_DONE      BIT(51)
#define EPMAP_BASE      GENMASK(34, 32)
#define EPMAP_BITMAP    GENMASK(31, 0)
#define BUF_REQ         1
#define BUF_SIZE        GENMASK(51, 44)
#define BUF_ADDR        GENMASK(43, 0)
#define BUF_ECHO_KEEP   GENMASK(59, 0)
#define SYSLOG_LOG      5
#define EP_MGMT         0
#define EP_CRASHLOG     1
#define EP_SYSLOG       2
#define EP_DEBUG        3
#define EP_IOREPORT     4
#define EP_OSLOG        8
#define EP_IBOOT        0x23

/* the AFK endpoint's mailbox words (afk.c) */
#define RBEP_TYPE       GENMASK(63, 48)
#define RBEP_INIT       0x80
#define RBEP_GETBUF     0x89
#define RBEP_GETBUF_ACK 0xa1
#define RBEP_INIT_TX    0x8a
#define RBEP_INIT_RX    0x8b
#define RBEP_START      0xa3
#define RBEP_START_ACK  0x86
#define RBEP_SEND       0xa2
#define RBEP_RECV       0x85
#define GETBUF_SIZE     GENMASK(31, 16)
#define GETBUF_TAG      GENMASK(15, 0)
#define GETBUF_ACK_DVA  GENMASK(47, 0)
#define INITRB_OFFSET   GENMASK(47, 32)
#define INITRB_SIZE     GENMASK(31, 16)
#define INITRB_TAG      GENMASK(15, 0)
#define SEND_WPTR       GENMASK(31, 0)
#define AFK_SIZE_SHIFT  6
#define QE_MAGIC        0x20504f49u /* "IOP " */
#define RB_ALIGN_RX     64

#define PG        SZ_16K
#define POOL_SIZE (4ull << 20)
#define POOL_ALIGN (2ull << 20)
#define POOL_PAGES (POOL_SIZE / PG)
#define BUF_PAGES 192 /* the pool's first 3 MiB: buffers the DCP is told about, mapped in dart-dcp */
/* the last 1 MiB holds the new DART table pages and is never mapped for the DCP */
#define POOL_IOVA_LO  0x1000b000000ull /* probe 2a: free, inside iBoot's L2 table of 0x1000a000000.. */
#define POOL_IOVA_HI  0x1000e000000ull
#define FB_IOVA_LO    0x10010000000ull /* above m1n1's DCP allocator range (observation) */
#define FB_IOVA_HI    0x10020000000ull
#define FB_IOVA_ALIGN (2048ull * PG) /* one L2 table: the range gets a table of its own */
#define FB_MAX_PAGES  2048
#define CMD_MAX       0x140 /* the largest frame: OOB head 0x38 + the 0xe8 swap_set_layer payload */
#define PAY_MAX       0x100

#define RETCODE_INIT 0xe0000001u

struct dart {
    u64 base, l0;
    u32 sid;
};

struct ring {
    bool ready;
    u8 *hdr, *buf;
    u32 bufsz;
};

static struct dcpzc_result res;
static bool res_valid;

static struct {
    u64 t0, budget_end;
    asc_dev_t *asc;
    u64 asc_cpu;
    struct dart dcp, disp;
    /* the pool */
    u64 pool, pool_iova, buf_used, tbl_used;
    bool pt_err;
    /* RTKit */
    u32 epmap[8];
    bool hello_seen, hello_acked, epmap_done, ap_sent, crashed, bad;
    u32 iop_power, ap_power;
    bool crash_req_seen;
    /* AFK */
    bool init_sent, started;
    u16 tag;
    u64 shm_pa, shm_dva, shm_sz;
    struct ring tx, rx;
    u8 ctr, cmd_seq;
    int disp0_ch;
    u64 txb_pa, txb_dva, rxb_pa, rxb_dva;
    bool cmd_pending, reply_ready, fail_is_rc; /* the failure code is the coprocessor's retcode */
    u32 retcode, rx_blen;
#ifdef DCP_ZC_MODE120
    u8 tm[MODE_LIST_MAX], cm[MODE_LIST_MAX]; /* the replies of get_timing_modes / get_color_modes, verbatim */
    u32 tm_len, cm_len;
#endif
} z;

static u64 ms_now(void)
{
    return ticks_to_usecs(get_ticks() - z.t0) / 1000;
}

static bool over_budget(void)
{
    return timeout_expired(z.budget_end);
}

/* ---- memory access ---- */

/* pa is DRAM (memory.c's identity map of RAM) and the stage-1 MMU maps it for reading or writing (AT
 * S1E2R/W, PAR_EL1.F clear): a garbage table pointer never turns into an MMIO access */
static bool s1_ok(u64 pa, bool write)
{
    u64 ram = ALIGN_DOWN(cur_boot_args.phys_base, BIT(32)), saved, par;

    if (pa < ram || pa >= ram + mem_size_actual)
        return false;
    saved = mrs(PAR_EL1);
    if (write)
        __asm__ volatile("at s1e2w, %0" ::"r"(pa));
    else
        __asm__ volatile("at s1e2r, %0" ::"r"(pa));
    sysop("isb");
    par = mrs(PAR_EL1);
    msr(PAR_EL1, saved);
    return !(par & 1);
}

/* cache maintenance on whole lines (memory.c's range op does not align the start) */
static void cline(const void *p, size_t n)
{
    u64 a = ALIGN_DOWN((u64)p, 64), e = ALIGN_UP((u64)p + n, 64);

    dc_civac_range((void *)a, e - a);
}

static u32 rd32(const u8 *p)
{
    cline(p, 4);
    return *(volatile const u32 *)p;
}

static void wr32(u8 *p, u32 v)
{
    *(volatile u32 *)p = v;
    cline(p, 4);
}

/* ---- the DART tables ---- */

/* an unreadable address reads as an entry that is neither zero nor a table pointer of iBoot's form,
 * so the walk refuses instead of treating it as empty */
static u64 pt_rd(void *ctx, u64 pa)
{
    (void)ctx;
    if (!s1_ok(pa, false))
        return ~0ull;
    return *(volatile u64 *)pa;
}

static void pt_wr(void *ctx, u64 pa, u64 v)
{
    (void)ctx;
    if (!s1_ok(pa, true)) {
        z.pt_err = true; /* the caller checks it after the map; the walk proved the slot readable */
        return;
    }
    *(volatile u64 *)pa = v;
    cline((void *)pa, 8);
}

/* a zeroed, cleaned table page from the pool's last 1 MiB */
static u64 pt_alloc(void *ctx)
{
    u64 pa;

    (void)ctx;
    if (BUF_PAGES + z.tbl_used >= POOL_PAGES)
        return 0;
    pa = z.pool + (BUF_PAGES + z.tbl_used++) * PG;
    memset((void *)pa, 0, PG);
    dc_civac_range((void *)pa, PG);
    return pa;
}

static const struct dcpzc_pt_ops ops = {pt_rd, pt_wr, pt_alloc, NULL};

/* dart.c's dart_t8110_tlb_invalidate (FLUSH_SID), with bounded busy polls */
static bool dart_flush(const struct dart *d)
{
    u64 reg = d->base + T8110_TLB_CMD;
    u32 cmd = FIELD_PREP(T8110_TLB_CMD_OP, T8110_TLB_CMD_FLUSH_SID) | FIELD_PREP(T8110_TLB_CMD_STREAM, d->sid);

    if ((read32(reg) & T8110_TLB_CMD_BUSY) && poll32(reg, T8110_TLB_CMD_BUSY, 0, DART_FLUSH_US))
        return false;
    sysop("dsb sy");
    dma_wmb();
    write32(reg, cmd);
    return poll32(reg, T8110_TLB_CMD_BUSY, 0, DART_FLUSH_US) == 0;
}

/* leaves for pages 16 KiB pages at iova -> pa, flush, read every leaf back */
static bool dart_map(const struct dart *d, u64 iova, u64 pa, u32 pages, bool uncachable)
{
    u64 pte;

    z.pt_err = false;
    if (dcpzc_map_range(&ops, d->l0, iova, pa, pages, uncachable, NULL) || z.pt_err)
        return false;
    sysop("dsb sy");
    if (!dart_flush(d))
        return false;
    for (u32 i = 0; i < pages; i++)
        if (dcpzc_lookup(&ops, d->l0, iova + (u64)i * PG, &pte) || pte != dcpzc_leaf(pa + (u64)i * PG, uncachable))
            return false;
    return true;
}

/* the first range from lo, step bytes apart, below hi whose every page is unmapped in every DART
 * given (a walk; read only), 0 if none. A walk refused by a bad table entry is "none". */
static u64 pick_iova(const struct dart *const *darts, u32 nd, u64 lo, u64 hi, u64 step, u32 pages)
{
    for (u64 base = lo; base + (u64)pages * PG <= hi;) {
        u64 next = base + step;
        bool free = true;

        for (u32 k = 0; k < nd && free; k++)
            for (u32 i = 0; i < pages && free; i++) {
                u64 pte;
                int rc = dcpzc_lookup(&ops, darts[k]->l0, base + (u64)i * PG, &pte);

                if (rc < 0)
                    return 0;
                if (rc == 0) {
                    free = false;
                    if (step == PG) /* a page-stepping search resumes past the mapped page */
                        next = base + (u64)(i + 1) * PG;
                }
            }
        if (free)
            return base;
        base = next;
    }
    return 0;
}

/* ---- ADT, ASC ---- */

static int reg_of(const char *path, int idx, u64 *base, u64 *size)
{
    int pathv[8];

    if (adt_path_offset_trace(adt, path, pathv) < 0)
        return -1;
    return adt_get_reg(adt, pathv, "reg", idx, base, size);
}

/* the SID of dart-dcp's mapper: the "reg" of its first child */
static u32 mapper_sid(void)
{
    u32 sid;
    int node = adt_path_offset(adt, DCP_DART_PATH);

    node = node < 0 ? node : adt_first_child_offset(adt, node);
    if (node < 0 || ADT_GETPROP(adt, node, "reg", &sid) < 0)
        return ~0u;
    return sid;
}

static bool dart_setup(struct dart *d, const char *path, u32 sid)
{
    u64 size;
    int node = adt_path_offset(adt, path);
    u32 tcr, ttbr;

    if (sid >= 256 || node < 0 || !adt_is_compatible(adt, node, "dart,t8110") || reg_of(path, 0, &d->base, &size) < 0)
        return false;
    tcr = read32(d->base + T8110_TCR + 4 * sid);
    ttbr = read32(d->base + T8110_TTBR + 4 * sid);
    if (!(tcr & T8110_TCR_3LVL) || !(ttbr & T8110_TTBR_V))
        return false;
    d->sid = sid;
    d->l0 = FIELD_GET(T8110_TTBR_A, ttbr) << 14;
    return true;
}

/* us until the A2I mailbox reads empty (the IOP took what we sent), -1 if not within max_us */
static s64 a2i_wait(u32 max_us)
{
    u64 t = get_ticks(), end = timeout_calculate(max_us);

    for (;;) {
        if (read32(z.asc_cpu + ASC_MBOX_A2I_CONTROL) & ASC_MBOX_EMPTY)
            return ticks_to_usecs(get_ticks() - t);
        if (timeout_expired(end))
            return -1;
    }
}

static bool tx(u32 ep, u64 msg)
{
    struct asc_message m = {.msg0 = msg, .msg1 = ep};

    return asc_send(z.asc, &m);
}

static bool want_ep(u32 ep)
{
    return ep < 256 && (z.epmap[ep / 32] & BIT(ep % 32));
}

static bool boot_done(void)
{
    return z.ap_sent && z.ap_power == 0x20;
}

/* ---- the pool ---- */

/* n bytes (16 KiB pages) of the pool's buffer area: its PA, and the IOVA the DCP sees it at; 0 when the
 * area is exhausted */
static u64 buf_alloc(u64 size, u64 *dva)
{
    u64 n = ALIGN_UP(size, PG), pa;

    if (!size || n > BUF_PAGES * PG - z.buf_used)
        return 0;
    pa = z.pool + z.buf_used;
    z.buf_used += n;
    *dva = z.pool_iova + (pa - z.pool);
    return pa;
}

/* ---- RTKit and the AFK endpoint ---- */

/*
 * A buffer request: with an address the IOP supplied, the request word echoed; with address 0 a buffer
 * of the pool (already mapped in dart-dcp) and the reply carries its full IOVA (probe 2b's form A).
 */
static void buffer_request(u32 ep, u64 msg)
{
    u64 t = get_ticks(), pages = FIELD_GET(BUF_SIZE, msg), addr = FIELD_GET(BUF_ADDR, msg), dva, pa;

    if (addr) {
        if (!tx(ep, FIELD_PREP(MGMT_TYPE, BUF_REQ) | (msg & BUF_ECHO_KEEP)))
            z.bad = true;
        return;
    }
    pa = buf_alloc(pages << 12, &dva);
    if (!pa || !tx(ep, FIELD_PREP(MGMT_TYPE, BUF_REQ) | FIELD_PREP(BUF_SIZE, pages) | FIELD_PREP(BUF_ADDR, dva))) {
        z.bad = true;
        return;
    }
    if (ticks_to_usecs(get_ticks() - t) > T_BUFREQ * 1000ull)
        z.bad = true;
}

static void afk_ring_init(struct ring *rb, u64 msg)
{
    u64 base = FIELD_GET(INITRB_OFFSET, msg) << AFK_SIZE_SHIFT, size = FIELD_GET(INITRB_SIZE, msg) << AFK_SIZE_SHIFT;
    u32 bufsz;

    if (!z.shm_dva || FIELD_GET(INITRB_TAG, msg) != z.tag || base + size > z.shm_sz || size <= DCPZC_RB_HDR) {
        z.bad = true;
        return;
    }
    rb->hdr = (u8 *)z.shm_pa + base;
    cline(rb->hdr, DCPZC_RB_HDR);
    bufsz = *(volatile u32 *)rb->hdr;
    if (bufsz >= size || size - bufsz != DCPZC_RB_HDR) { /* header 0x180 on this firmware */
        z.bad = true;
        return;
    }
    rb->buf = rb->hdr + DCPZC_RB_HDR;
    rb->bufsz = bufsz;
    rb->ready = true;
}

static void afk_entry(const u8 *d, u32 size)
{
    struct dcpzc_entry e;
    int ch;

    if (dcpzc_parse_entry(d, size, &e))
        return;
    switch (e.class) {
        case 0: /* a report: the announce names the service; the IOP's other reports are ignored */
            ch = dcpzc_announce_channel(d, size, "disp0-service");
            if (ch >= 0 && z.disp0_ch < 0)
                z.disp0_ch = ch;
            return;
        case 2: /* a reply: only the pending command's, from the service's channel */
            if (!z.cmd_pending || e.seq != z.cmd_seq || e.channel != (u32)z.disp0_ch)
                return;
            z.retcode = e.retcode;
            z.rx_blen = e.body ? 0 : e.blen; /* OOB: the reply is in our rx buffer; inline: no body is used */
            z.reply_ready = true;
            return;
    }
}

/* afk.c's afk_epic_rx + afk_epic_rx_ack for every pending entry, at most 32 per call */
static void afk_rx_drain(void)
{
    struct ring *rb = &z.rx;

    if (!rb->ready)
        return;
    for (u32 n = 0; n < 32; n++) {
        u32 rptr = rd32(rb->hdr + DCPZC_RPTR), wptr = rd32(rb->hdr + DCPZC_WPTR);
        u32 hdr[4], end, c64, c128, next;
        const u8 *qe;

        if (rptr == wptr)
            return;
        if (rptr >= rb->bufsz || wptr >= rb->bufsz) {
            z.bad = true;
            return;
        }
        qe = rb->buf + rptr;
        cline(qe, sizeof hdr);
        memcpy(hdr, qe, sizeof hdr);
        if (hdr[0] != QE_MAGIC) {
            z.bad = true;
            return;
        }
        if (rptr + hdr[1] > rb->bufsz) { /* afk.c: the entry was written at the ring start */
            rptr = 0;
            qe = rb->buf;
            cline(qe, sizeof hdr);
            memcpy(hdr, qe, sizeof hdr);
            if (hdr[0] != QE_MAGIC) {
                z.bad = true;
                return;
            }
        }
        if (hdr[1] > rb->bufsz - rptr - sizeof hdr) {
            z.bad = true;
            return;
        }
        cline(qe, sizeof hdr + hdr[1]);
        afk_entry(qe + sizeof hdr, hdr[1]);
        dma_mb();
        /* next entry: afk.c's 64-byte alignment, or 128 bytes if that is where the IOP put it */
        end = rptr + sizeof hdr + hdr[1];
        c64 = ALIGN_UP(end, RB_ALIGN_RX);
        c128 = ALIGN_UP(end, 128);
        next = c64;
        if (c64 != wptr && !(c64 < rb->bufsz && rd32(rb->buf + c64) == QE_MAGIC) &&
            (c128 == wptr || (c128 < rb->bufsz && rd32(rb->buf + c128) == QE_MAGIC)))
            next = c128;
        rptr = next >= rb->bufsz ? 0 : next;
        wr32(rb->hdr + DCPZC_RPTR, rptr);
    }
}

static void afk_msg(u64 msg)
{
    u32 type = FIELD_GET(RBEP_TYPE, msg);

    switch (type) {
        case RBEP_GETBUF: {
            u64 size = FIELD_GET(GETBUF_SIZE, msg) << AFK_SIZE_SHIFT, dva, pa;

            z.tag = FIELD_GET(GETBUF_TAG, msg);
            if (z.shm_dva) { /* one buffer per endpoint */
                z.bad = true;
                break;
            }
            pa = buf_alloc(size, &dva);
            if (!pa) {
                z.bad = true;
                break;
            }
            z.shm_pa = pa;
            z.shm_dva = dva;
            z.shm_sz = ALIGN_UP(size, PG);
            if (!tx(EP_IBOOT, FIELD_PREP(RBEP_TYPE, RBEP_GETBUF_ACK) | FIELD_PREP(GETBUF_ACK_DVA, dva)))
                z.bad = true;
            break;
        }
        case RBEP_INIT_TX:
        case RBEP_INIT_RX:
            afk_ring_init(type == RBEP_INIT_RX ? &z.rx : &z.tx, msg);
            if (z.rx.ready && z.tx.ready && !z.bad && !tx(EP_IBOOT, FIELD_PREP(RBEP_TYPE, RBEP_START)))
                z.bad = true;
            break;
        case RBEP_START_ACK:
            z.started = true;
            break;
        case RBEP_RECV:
            afk_rx_drain();
            break;
        default: /* RBEP_INIT_ACK and anything else: nothing to do */
            break;
    }
}

/* One message from the DCP, answered as rtkit.c does. App endpoints other than 0x23 are ignored. */
static void handle(u32 ep, u64 msg)
{
    u32 type = FIELD_GET(MGMT_TYPE, msg);

    switch (ep) {
        case EP_MGMT:
            switch (type) {
                case MSG_HELLO: {
                    u32 lo = FIELD_GET(GENMASK(15, 0), msg), hi = FIELD_GET(GENMASK(31, 16), msg), want = hi < 12 ? hi : 12;

                    z.hello_seen = true;
                    if (lo > 12 || hi < 11) { /* no overlap with 11..12: no ack */
                        z.bad = true;
                        break;
                    }
                    if (tx(EP_MGMT, FIELD_PREP(MGMT_TYPE, MSG_HELLO_ACK) | FIELD_PREP(GENMASK(15, 0), want) |
                                        FIELD_PREP(GENMASK(31, 16), want)))
                        z.hello_acked = true;
                    else
                        z.bad = true;
                    break;
                }
                case MSG_EPMAP: {
                    u32 b = FIELD_GET(EPMAP_BASE, msg);
                    bool done = msg & EPMAP_DONE;

                    z.epmap[b] |= FIELD_GET(EPMAP_BITMAP, msg);
                    if (!tx(EP_MGMT, FIELD_PREP(MGMT_TYPE, MSG_EPMAP) | FIELD_PREP(EPMAP_BASE, b) | (done ? EPMAP_DONE : BIT(0)))) {
                        z.bad = true;
                        break;
                    }
                    if (done) {
                        static const u8 sys[] = {EP_DEBUG, EP_SYSLOG, EP_IOREPORT, EP_OSLOG};

                        z.epmap_done = true;
                        for (u32 i = 0; i < sizeof sys; i++)
                            if (want_ep(sys[i]) &&
                                !tx(EP_MGMT, FIELD_PREP(MGMT_TYPE, MSG_START_EP) | BIT(1) | FIELD_PREP(GENMASK(39, 32), sys[i])))
                                z.bad = true;
                    }
                    break;
                }
                case MSG_IOP_PWR_ACK:
                    z.iop_power = FIELD_GET(MGMT_PWR, msg);
                    break;
                case MSG_AP_PWR:
                    z.ap_power = FIELD_GET(MGMT_PWR, msg);
                    break;
            }
            break;
        case EP_CRASHLOG:
            /* p2e-a: a crashlog request after the handshake (or a second one) is the IOP crashing; the
             * first one before it is served like the others. Its other messages are ignored. */
            if (type == BUF_REQ) {
                if (!z.crash_req_seen && !boot_done()) {
                    z.crash_req_seen = true;
                    buffer_request(ep, msg);
                } else {
                    z.crashed = true;
                }
            }
            break;
        case EP_SYSLOG:
            if (type == BUF_REQ)
                buffer_request(ep, msg);
            else if (type == SYSLOG_LOG && !tx(ep, msg))
                z.bad = true;
            break;
        case EP_IOREPORT:
            if (type == BUF_REQ)
                buffer_request(ep, msg);
            else if ((type == 0x8 || type == 0xc) && !tx(ep, msg))
                z.bad = true;
            break;
        case EP_OSLOG:
            if (type == BUF_REQ)
                buffer_request(ep, msg);
            break;
        case EP_IBOOT:
            if (z.init_sent)
                afk_msg(msg);
            break;
        default:
            break;
    }
}

/* Serve the mailbox for up to ms milliseconds (and never past the run's budget); stop early when stop()
 * holds. true only if stop() held; a crash or a protocol error ends the wait at once. */
static bool pump(u32 ms, bool (*stop)(void))
{
    u64 end = timeout_calculate(ms * 1000);
    struct asc_message m;

    while (!timeout_expired(end) && !over_budget()) {
        if (z.crashed || z.bad)
            return false;
        if (stop && stop())
            return true;
        if (!asc_recv(z.asc, &m))
            continue;
        handle(m.msg1, m.msg0);
        if (z.hello_seen && z.epmap_done && z.iop_power == 0x20 && !z.ap_sent) {
            z.ap_sent = true; /* the one AP_PWR_STATE of the run, never re-sent (p2e-a) */
            if (!tx(EP_MGMT, FIELD_PREP(MGMT_TYPE, MSG_AP_PWR) | FIELD_PREP(MGMT_PWR, 0x20)))
                z.bad = true;
        }
    }
    return !z.crashed && !z.bad && stop && stop();
}

static bool st_hello(void)
{
    return z.hello_acked;
}

static bool st_boot(void)
{
    return boot_done();
}

static bool st_started(void)
{
    return z.started;
}

static bool st_disp0(void)
{
    return z.disp0_ch >= 0;
}

static bool st_reply(void)
{
    return z.reply_ready;
}

static bool st_never(void)
{
    return false;
}

static bool tx_consumed(void)
{
    return rd32(z.tx.hdr + DCPZC_RPTR) == rd32(z.tx.hdr + DCPZC_WPTR);
}

/* why a wait ended without its condition */
static u32 reason(void)
{
    return z.crashed ? R_CRASH : z.bad ? R_BAD : over_budget() ? R_BUDGET : R_TIMEOUT;
}

/* One message into the TX ring: 'IOP ' entry header (afk.c's queue entry, the AP writes 0 to the last two
 * words), the message after it, the entry advanced to 128 bytes, then RBEP_SEND with the new wptr. afk.c's
 * wrap rule (a message that does not fit goes to the ring start) is kept. */
static bool afk_tx(const void *data, u32 size)
{
    struct ring *rb = &z.tx;
    u32 rptr, wptr, adv, w, hdr[4] = {QE_MAGIC, size, 0, 0};
    u8 *qe;

    if (!rb->ready)
        return false;
    rptr = rd32(rb->hdr + DCPZC_RPTR);
    wptr = rd32(rb->hdr + DCPZC_WPTR);
    adv = dcpzc_tx_advance(size);
    if (wptr >= rb->bufsz || rptr >= rb->bufsz || (wptr < rptr && adv >= rptr - wptr) ||
        (wptr >= rptr && !(adv < rb->bufsz - wptr || (adv == rb->bufsz - wptr && rptr != 0)) && adv >= rptr))
        return false; /* ring full or pointers bad */
    qe = rb->buf + wptr;
    w = wptr + sizeof hdr;
    if (size > rb->bufsz - w) { /* wrap: the entry goes to the ring start */
        memcpy(qe, hdr, sizeof hdr);
        cline(qe, sizeof hdr);
        qe = rb->buf;
        w = sizeof hdr;
    }
    memcpy(qe, hdr, sizeof hdr);
    memcpy(qe + sizeof hdr, data, size);
    cline(qe, sizeof hdr + size);
    w = ALIGN_UP(w + size, 128);
    if (w >= rb->bufsz)
        w = 0;
    dma_mb();
    wr32(rb->hdr + DCPZC_WPTR, w);
    dma_wmb();
    return tx(EP_IBOOT, FIELD_PREP(RBEP_TYPE, RBEP_SEND) | FIELD_PREP(SEND_WPTR, w));
}

/* afk_tx, then the liveness checks the probe made after every write: the A2I mailbox drains within
 * 20 ms, the IOP's TX rptr reaches our wptr within 500 ms, no crash. 0 or a reason. */
static u32 afk_send(const void *data, u32 size)
{
    if (over_budget())
        return R_BUDGET;
    if (!afk_tx(data, size))
        return R_TX;
    if (a2i_wait(US_A2I) < 0)
        return R_TX;
    if (!pump(T_TXCONS, tx_consumed))
        return reason();
    return z.crashed ? R_CRASH : 0;
}

/* One disp0-service command whose payload (the iBoot-interface message {op, 16 + body length, 0, 0} + body)
 * is built, framed OOB (rx 0x4000, for ops with a reply body) or inline (rx 0x1000, for ops without),
 * then a bounded wait for the reply with this seq. 0 when it came with retcode 0; else a reason, or the
 * non-zero retcode. */
static u32 ib_send(const u8 *pay, u32 plen, bool oob)
{
    u8 m[CMD_MAX];
    u32 size, rc;
    u8 seq = ++z.cmd_seq;

    z.fail_is_rc = false;
    memset((void *)z.rxb_pa, 0, DCPZC_IB_BUF);
    cline((void *)z.rxb_pa, DCPZC_IB_BUF);
    memcpy((void *)z.txb_pa, pay, plen);
    cline((void *)z.txb_pa, plen);
    size = oob ? dcpzc_frame_cmd_oob(m, sizeof m, z.ctr++, z.disp0_ch, seq, z.txb_dva, z.rxb_dva, plen, pay, plen)
               : dcpzc_frame_cmd_inline(m, sizeof m, z.ctr++, z.disp0_ch, seq, pay, plen);
    if (!size)
        return R_ARGS;
    z.reply_ready = false;
    z.retcode = RETCODE_INIT;
    z.rx_blen = 0;
    z.cmd_pending = true;
    rc = afk_send(m, size);
    if (!rc && !z.reply_ready && !pump(T_CMD, st_reply))
        rc = reason();
    z.cmd_pending = false;
    if (rc)
        return rc;
    z.fail_is_rc = z.retcode != 0;
    return z.retcode;
}

static u32 ib_cmd(u32 op, const void *body, u32 blen, bool oob)
{
    u8 pay[PAY_MAX];
    u32 plen = dcpzc_ib_payload(pay, sizeof pay, op, body, blen);

    return plen ? ib_send(pay, plen, oob) : R_ARGS;
}

/* ---- the run ---- */

static int finish(int step, const char *name, u32 code)
{
    if (z.fail_is_rc)
        printf("dcp_zc: %s fail rc=0x%x at %lu ms\n", name, code, ms_now());
    else
        printf("dcp_zc: %s fail %u at %lu ms\n", name, code, ms_now());
    res.fail_step = step;
    res.swapped = false;
    res.elapsed_ms = ms_now();
    return -step;
}

static void phase_ok(const char *name)
{
    printf("dcp_zc: %s ok at %lu ms\n", name, ms_now());
}

#define FAIL(step, name, code) return finish(step, name, code)

/* get_hpd's reply in the rx buffer: dcp_iboot.c's rxcmd {op, len, payload}, payload = get_hpd_resp {hpd...} */
static bool hpd_is_1(void)
{
    const u8 *rx = (const u8 *)z.rxb_pa;
    u32 op;

    if (z.rx_blen < 20)
        return false;
    cline(rx, DCPZC_IB_BUF);
    memcpy(&op, rx, 4);
    return op == DCPZC_OP_GET_HPD && rx[8] == 1;
}

#ifdef DCP_ZC_MODE120
/* the reply of the OOB command just done, copied out of the rx buffer before the next command clears it */
static void keep_list(u8 *to, u32 *len)
{
    u32 n = z.rx_blen < MODE_LIST_MAX ? z.rx_blen : MODE_LIST_MAX;

    cline((void *)z.rxb_pa, DCPZC_IB_BUF);
    memcpy(to, (const u8 *)z.rxb_pa, n);
    *len = n;
}

/* one set_mode for the panel's 120 Hz timing and colour[0], both as this boot's lists gave them (the pad words
 * differ per boot); inline, no reply body, like set_power. Whatever happens, the caller goes on to the swap. */
static u32 set_mode120(u32 width, u32 height)
{
    u8 body[DCPZC_MODE_BODY];
    static const char *const why[] = {"", "no timing list", "no colour list", "no 120 Hz entry of the panel size"};
    u32 rc = dcpzc_pick_mode(z.tm, z.tm_len, z.cm, z.cm_len, width, height, MODE120_FPS, body);

    if (rc) {
        printf("dcp_zc: set_mode skipped: %s\n", why[rc]);
        return 0;
    }
    rc = ib_cmd(DCPZC_OP_SET_MODE, body, sizeof body, false);
    if (z.fail_is_rc || !rc)
        printf("dcp_zc: set_mode fps 0x%08x retcode 0x%08x\n", MODE120_FPS, rc);
    else
        printf("dcp_zc: set_mode skipped: no reply (%u)\n", rc);
    if (rc)
        return 0; /* non-zero retcode or no reply: no settle, the swap goes on */
    pump(T_SETTLE, st_never);
    if (z.crashed || z.bad || over_budget()) {
        rc = reason();
        printf("dcp_zc: set_mode settle failed: %u\n", rc);
        return rc;
    }
    printf("dcp_zc: set_mode settle ok\n");
    return 0;
}
#else
#define keep_list(to, len) ((void)0)
#define set_mode120(w, h) 0u
#endif

static int run(u64 fb_pa, u32 width, u32 height, u32 stride)
{
    const struct dart *darts[2] = {&z.dcp, &z.disp};
    u64 fb_bytes = (u64)stride * height, pool_iova, fb_iova;
    u32 fb_pages, rc;
    u8 *pool;

    res.fb_pa = fb_pa;
    z.disp0_ch = -1;
    z.iop_power = z.ap_power = ~0u;

    /* 1: the arguments */
    if (!width || !height || stride < width * 4ull || fb_bytes > (u64)FB_MAX_PAGES * PG || (fb_pa & (PG - 1)) || !fb_pa)
        FAIL(DCPZC_STEP_ARGS, "args", R_ARGS);
    fb_pages = ALIGN_UP(fb_bytes, PG) / PG;
    phase_ok("args");

    /* 2: the pool, 4 MiB aligned to 2 MiB from the heap. heapblock_alloc_aligned (under dlmalloc's sbrk)
     * already skips the debug region, the lifeline region and the UEFI window; the check below is the
     * explicit proof for this block. */
    pool = memalign(POOL_ALIGN, POOL_SIZE);
    if (!pool || ((u64)pool & (POOL_ALIGN - 1)) || !s1_ok((u64)pool, true) || !s1_ok((u64)pool + POOL_SIZE - 1, true) ||
        heap_holes_skip((uintptr_t)pool, POOL_SIZE, POOL_ALIGN) != (uintptr_t)pool || (u64)pool + POOL_SIZE > (1ull << 44))
        FAIL(DCPZC_STEP_POOL, "pool", R_POOL);
    memset(pool, 0, POOL_SIZE);
    dc_civac_range(pool, POOL_SIZE);
    z.pool = (u64)pool;
    res.pool_pa = z.pool;
    res.pool_size = POOL_SIZE;
    phase_ok("pool");

    /* 3: the ADT, both DARTs' registers (3-level, valid), the ASC (running) */
    z.asc = asc_init(DCP_PATH);
    if (!z.asc || reg_of(DCP_PATH, 0, &z.asc_cpu, NULL) < 0 || !dart_setup(&z.dcp, DCP_DART_PATH, mapper_sid()) ||
        !dart_setup(&z.disp, DISP_DART_PATH, 0) || !(read32(z.asc_cpu + ASC_CPU_CONTROL) & ASC_CPU_RUN))
        FAIL(DCPZC_STEP_SETUP, "setup", R_DART);
    phase_ok("setup");

    /* 4: the pool's buffer area into dart-dcp at an IOVA a walk proves free */
    pool_iova = pick_iova(darts, 1, POOL_IOVA_LO, POOL_IOVA_HI, PG, BUF_PAGES);
    if (!pool_iova)
        FAIL(DCPZC_STEP_PMAP, "pmap", R_DART);
    z.pool_iova = pool_iova;
    if (!dart_map(&z.dcp, pool_iova, z.pool, BUF_PAGES, false))
        FAIL(DCPZC_STEP_PMAP, "pmap", R_DART);
    z.txb_pa = buf_alloc(DCPZC_IB_BUF, &z.txb_dva);
    z.rxb_pa = buf_alloc(DCPZC_IB_BUF, &z.rxb_dva);
    phase_ok("pmap");

    /* 5: whatever iBoot's session left in the outbox is discarded (as the probe), then IOP power ON and
     * the HELLO */
    {
        struct asc_message m;
        u64 end = timeout_calculate(200 * 1000);

        for (u32 n = 0; n < 64 && !timeout_expired(end);)
            n += asc_recv(z.asc, &m);
    }
    if (!tx(EP_MGMT, FIELD_PREP(MGMT_TYPE, MSG_IOP_PWR) | FIELD_PREP(MGMT_PWR, 0x220)))
        FAIL(DCPZC_STEP_HELLO, "hello", R_TX);
    if (!pump(T_HELLO, st_hello))
        FAIL(DCPZC_STEP_HELLO, "hello", reason());
    phase_ok("hello");

    /* 6: EPMAP, the system endpoints' buffers, IOP power, the single AP_PWR_STATE */
    if (!pump(T_BOOT, st_boot))
        FAIL(DCPZC_STEP_BOOT, "boot", reason());
    if (!want_ep(EP_IBOOT))
        FAIL(DCPZC_STEP_BOOT, "boot", R_BAD);
    phase_ok("boot");

    /* 7: START_EP 0x23, RBEP_INIT, GETBUF, the two rings, START */
    if (!tx(EP_MGMT, FIELD_PREP(MGMT_TYPE, MSG_START_EP) | BIT(1) | FIELD_PREP(GENMASK(39, 32), EP_IBOOT)))
        FAIL(DCPZC_STEP_RING, "ring", R_TX);
    pump(T_START_EP, st_never);
    if (z.crashed || z.bad)
        FAIL(DCPZC_STEP_RING, "ring", reason());
    z.init_sent = true;
    if (!tx(EP_IBOOT, FIELD_PREP(RBEP_TYPE, RBEP_INIT)))
        FAIL(DCPZC_STEP_RING, "ring", R_TX);
    if (!pump(T_RING, st_started))
        FAIL(DCPZC_STEP_RING, "ring", reason());
    phase_ok("ring");

    /* 8: the announce of disp0-service names the channel */
    if (!pump(T_ANNOUNCE, st_disp0))
        FAIL(DCPZC_STEP_ANNOUNCE, "announce", reason());
    phase_ok("announce");

    /* 9: OPEN, once, before any command */
    {
        u8 m[32];
        u32 size = dcpzc_frame_open(m, sizeof m, z.ctr++, z.disp0_ch);

        rc = size ? afk_send(m, size) : R_ARGS;
        if (rc)
            FAIL(DCPZC_STEP_OPEN, "open", rc);
    }
    phase_ok("open");

    /* 10: get_hpd, OOB; the panel must be there */
    rc = ib_cmd(DCPZC_OP_GET_HPD, NULL, 0, true);
    if (rc)
        FAIL(DCPZC_STEP_HPD, "hpd", rc);
    if (!hpd_is_1())
        FAIL(DCPZC_STEP_HPD, "hpd", R_BAD);
    phase_ok("hpd");

    /* 11, 12: get_timing_modes and get_color_modes, OOB like get_hpd, retcode 0 and nothing more: every boot
     * that swapped on HW (2f, 2g) sent them first, so the message sequence equals the proven one */
    rc = ib_cmd(DCPZC_OP_GET_TIMING, NULL, 0, true);
    if (rc)
        FAIL(DCPZC_STEP_TIMING, "timing", rc);
    keep_list(z.tm, &z.tm_len);
    phase_ok("timing");
    rc = ib_cmd(DCPZC_OP_GET_COLOR, NULL, 0, true);
    if (rc)
        FAIL(DCPZC_STEP_COLOR, "color", rc);
    keep_list(z.cm, &z.cm_len);
    phase_ok("color");

    /* 13: the framebuffer in both DARTs, at one IOVA a walk proves free in both (dart-dcp ...01, dart-disp0
     * ...03, UNCACHABLE); an existing entry is never touched */
    fb_iova = pick_iova(darts, 2, FB_IOVA_LO, FB_IOVA_HI, FB_IOVA_ALIGN, fb_pages);
    if (!fb_iova || !dart_map(&z.dcp, fb_iova, fb_pa, fb_pages, false) || !dart_map(&z.disp, fb_iova, fb_pa, fb_pages, true))
        FAIL(DCPZC_STEP_FBMAP, "fbmap", R_DART);
    res.fb_iova = fb_iova;
    phase_ok("fbmap");

    /* 14: set_power(1) alone (inline, no reply body), then a settle with the mailbox served */
    {
        u32 on = 1;

        rc = ib_cmd(DCPZC_OP_SET_POWER, &on, sizeof on, false);
        if (rc)
            FAIL(DCPZC_STEP_POWER, "power", rc);
        pump(T_SETTLE, st_never);
        if (z.crashed || z.bad || over_budget())
            FAIL(DCPZC_STEP_POWER, "power", reason());
    }
    phase_ok("power");
    rc = set_mode120(width, height);
    if (rc)
        FAIL(DCPZC_STEP_POWER, "power", rc);

    /* 15: swap_begin, OOB; the swap id is the u32 at the rx buffer + 0x14 */
    rc = ib_cmd(DCPZC_OP_SWAP_BEGIN, NULL, 0, true);
    if (rc)
        FAIL(DCPZC_STEP_SWAP_BEGIN, "swap_begin", rc);
    if (z.rx_blen < 0x18)
        FAIL(DCPZC_STEP_SWAP_BEGIN, "swap_begin", R_BAD);
    cline((void *)z.rxb_pa, DCPZC_IB_BUF);
    memcpy(&res.swap_id, (const u8 *)z.rxb_pa + 0x14, 4);
    phase_ok("swap_begin");

    /* 16: swap_set_layer, inline, the v13_3 form; a failure leaves the swap open and swap_end unsent */
    {
        u8 lay[PAY_MAX];
        u32 n = dcpzc_layer_v13_3(lay, sizeof lay, fb_iova, width, height, stride, DCPZC_FMT_BGRA);

        if (!n)
            FAIL(DCPZC_STEP_SET_LAYER, "set_layer", R_ARGS);
        rc = ib_send(lay, n, false);
        if (rc)
            FAIL(DCPZC_STEP_SET_LAYER, "set_layer", rc);
    }
    phase_ok("set_layer");

    /* 17: swap_end, inline, a 12-byte zero body: the only message that commits the swap */
    {
        static const u8 zero[12];

        rc = ib_cmd(DCPZC_OP_SWAP_END, zero, sizeof zero, false);
        if (rc)
            FAIL(DCPZC_STEP_SWAP_END, "swap_end", rc);
    }
    res.swapped = true;
    res.fail_step = 0;
    res.elapsed_ms = ms_now();
    phase_ok("swap_end");
    return 0;
}

int dcp_zc_run(u64 fb_pa, u32 width, u32 height, u32 stride, struct dcpzc_result *r)
{
    int rc;

    if (!res_valid) {
        res_valid = true; /* every outcome is cached: a second run never touches the DCP */
        memset(&res, 0, sizeof res);
        memset(&z, 0, sizeof z);
        z.t0 = get_ticks();
        z.budget_end = timeout_calculate(BUDGET_MS * 1000);
        rc = run(fb_pa, width, height, stride);
        res.elapsed_ms = ms_now();
        (void)rc;
    }
    if (r)
        *r = res;
    return res.swapped ? 0 : -res.fail_step;
}

const struct dcpzc_result *dcp_zc_state(void)
{
    return res_valid ? &res : NULL;
}

/* ---- the hardware smoke, reached with "monitor call <base + dcp_zc_smoke>" on the main core ---- */

#define SM_W      3456
#define SM_H      2234
#define SM_STRIDE (SM_W * 4)

/* B,G,R,A in memory: white, yellow, cyan, green, magenta, red, blue, black; A = 0xff (the probe's bars) */
static void smoke_fill(u8 *buf)
{
    static const u32 bar[8] = {0xffffffff, 0xffffff00, 0xff00ffff, 0xff00ff00, 0xffff00ff, 0xffff0000, 0xff0000ff, 0xff000000};
    u32 *row = (u32 *)buf;

    for (u32 x = 0; x < SM_W; x++)
        row[x] = bar[x * 8 / SM_W];
    for (u32 y = 1; y < SM_H; y++)
        memcpy(buf + (u64)y * SM_STRIDE, buf, SM_STRIDE);
}

/* Takes a 2 MiB-aligned test buffer from the heap (once), fills it with the 8 colour bars, runs dcp_zc_run
 * on it and prints the result. Returns dcp_zc_run's value (0, or -step). */
__attribute__((used, retain)) u64 dcp_zc_smoke(u64 arg)
{
    static u8 *buf;
    u64 bytes = ALIGN_UP((u64)SM_STRIDE * SM_H, POOL_ALIGN);
    struct dcpzc_result r;
    int rc;

    (void)arg;
    if (!dcp_zc_state() && !buf) {
        buf = memalign(POOL_ALIGN, bytes);
        if (!buf || ((u64)buf & (POOL_ALIGN - 1)) || !s1_ok((u64)buf, true) || !s1_ok((u64)buf + bytes - 1, true) ||
            heap_holes_skip((uintptr_t)buf, bytes, POOL_ALIGN) != (uintptr_t)buf) {
            printf("dcp_zc: smoke: no usable 2 MiB-aligned buffer of 0x%lx bytes (%p)\n", bytes, buf);
            buf = NULL;
            return ~0ul;
        }
        memset(buf, 0, bytes);
        smoke_fill(buf);
        dc_civac_range(buf, bytes);
        sysop("dsb sy");
        printf("dcp_zc: smoke: bars in 0x%lx..0x%lx\n", (u64)buf, (u64)buf + bytes);
    }
    rc = dcp_zc_run(dcp_zc_state() ? dcp_zc_state()->fb_pa : (u64)buf, SM_W, SM_H, SM_STRIDE, &r);
    printf("dcp_zc: smoke: rc %d swapped %u fb_pa 0x%lx fb_iova 0x%lx pool_pa 0x%lx pool_size 0x%lx swap_id %u fail_step %d elapsed_ms %lu\n",
           rc, r.swapped, r.fb_pa, r.fb_iova, r.pool_pa, r.pool_size, r.swap_id, r.fail_step, r.elapsed_ms);
    return (u64)(s64)rc;
}
