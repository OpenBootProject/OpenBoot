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
#include "dart_range.h"
#ifdef OB_DCP_FLIP
#include "dcp_flip.h"
#ifdef OB_DCPX
#include "dcpx/dcpx_svc_core.h"
#endif
#endif
#if defined(DCPF_IRQ_PATH) || defined(OB_DCP_VBLANK_PROBE)
#include "aic.h"
#endif
#ifdef OB_DCP_FLIP
#include "iodev.h"    /* iodev_console_trylock: the cause and measure lines never wait for the console */
#include "lifeline.h" /* lifeline_log_write: the ring the tick relay ships to ch-0 */
#endif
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
#define ASC_MBOX_I2A_CONTROL 0x8114 /* bit 0: the outbox-not-empty line to the AP's AIC */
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

/* why z.bad was set (DISPLAY.md 10.12): STATUS x3 bits 40..47 and the console's DEAD line name it. BAD_RX_* are ring states the
 * flip service recovers from; the rest end it. */
enum {
    BAD_NONE,
    BAD_TX,      /* an A2I message could not be sent (mailbox full for 200 ms) */
    BAD_BUFREQ,  /* a buffer request the pool could not serve, or served late */
    BAD_RING,    /* GETBUF twice, or a ring header that does not fit */
    BAD_PROTO,   /* HELLO without an overlap (boot only) */
    BAD_RX_PTR,  /* the RX ring's rptr or wptr is past its size */
    BAD_RX_MAGIC,/* no 'IOP ' magic at rptr */
    BAD_RX_WRAP, /* no magic at the ring start after a wrap marker */
    BAD_RX_SIZE, /* an entry larger than the ring */
};
#define BAD_RX_FIRST BAD_RX_PTR
#define BAD(code, a, b) bad_set((code), (a), (b), __LINE__)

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
    u8 why;           /* the first BAD_* of the current z.bad (0 none) */
    u16 why_line;     /* its source line */
    u32 why_a, why_b; /* its context (pointers, the word read) */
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
    u8 pend_seq; /* the seq of the command cmd_pending stands for: a brightness command may take the next one (cmd_seq) while it is out */
    bool cmd_pending, reply_ready, fail_is_rc; /* the failure code is the coprocessor's retcode */
    u32 retcode, rx_blen;
    u64 rep_tag; /* 079: the DCP's stamp (AFKEP tag) of the reply just taken */
#ifdef DCP_ZC_MODE120
    u8 tm[MODE_LIST_MAX], cm[MODE_LIST_MAX]; /* the replies of get_timing_modes / get_color_modes, verbatim */
    u32 tm_len, cm_len;
#endif
#ifdef OB_DCP_FLIP
    u32 width, height, stride; /* the run's framebuffer: the flip service's boot surface */
#endif
#ifdef OB_PANEL_BRIGHTNESS
    /* the brightness command that is out (dcp_flip.h struct dcpf_bl): its own reply slot, matched by seq, beside cmd_pending and pq */
    struct {
        bool out, ready;
        u8 seq;
        u32 rc, blen;
        u64 tx_pa, tx_dva, rx_pa, rx_dva; /* the buffers of the read back, taken from the pool at the guest's first op 18 */
    } bl;
#endif
#ifdef OB_DCP_FLIP_FAST
#define FLIP_PQ_MAX (DCPF_PIPE_N + 1) /* 080: the machine's commands and one op 0x11 */
    /* the commands of a pipelined swap (dcp_flip.h DCPF_PIPE_N), matched by seq; pq_n != 0 only while one is in flight */
    struct {
        u8 seq;
        bool ready;
        u32 rc;
        u64 tag; /* 079: the DCP's stamp of the reply */
        bool aux; /* 080: an op 0x11 of the swap (DCP_SWAP_TS), not one of the machine's DCPF_PIPE_N commands */
        bool aux_done;
    } pq[FLIP_PQ_MAX];
    u32 pq_n;
#endif
} z;

static void bad_set(u8 code, u32 a, u32 b, u32 line)
{
    if (!z.bad) {
        z.why = code;
        z.why_a = a;
        z.why_b = b;
        z.why_line = (u16)line;
    }
    z.bad = true;
}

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

static void rf_wr(void *ctx, u32 off, u32 v)
{
    write32(((const struct dart *)ctx)->base + off, v);
}

static void rf_barrier(void *ctx)
{
    (void)ctx;
    sysop("dsb sy");
    dma_wmb();
}

static bool dart_flush_range(const struct dart *d, u64 iova, u32 pages)
{
    static bool idlog;
    const struct dart_range_io io = {rf_wr, rf_barrier, (void *)d};
    u64 reg = d->base + T8110_TLB_CMD;

    if (!idlog) { /* the version gate is unproven: the id words are logged once, the range path is used whatever they read */
        idlog = true;
        printf("dcp_zc: range flush: dart-disp id %08x %08x %08x %08x\n", read32(d->base), read32(d->base + 4), read32(d->base + 8), read32(d->base + 0xc));
    }
    if ((read32(reg) & T8110_TLB_CMD_BUSY) && poll32(reg, T8110_TLB_CMD_BUSY, 0, DART_FLUSH_US))
        return false;
    if (dart_range_post(&io, d->sid, iova, pages))
        return false;
    return poll32(reg, T8110_TLB_CMD_BUSY, 0, DART_FLUSH_US) == 0;
}

/* the flush after leaves for pages 16 KiB pages at iova were written or removed: the display DART takes the T8110 range invalidate of exactly those pages (a whole-stream flush during scan-out killed the external DCPs; range flush confirmed on hardware), dart-dcp keeps the whole-stream flush */
static bool dart_flush_pages(const struct dart *d, u64 iova, u32 pages)
{
    if (d == &z.disp)
        return dart_flush_range(d, iova, pages);
    return dart_flush(d);
}

/* leaves for pages 16 KiB pages at iova -> pa, flush, read every leaf back */
static bool dart_map(const struct dart *d, u64 iova, u64 pa, u32 pages, bool uncachable)
{
    u64 pte;

    z.pt_err = false;
    if (dcpzc_map_range(&ops, d->l0, iova, pa, pages, uncachable, NULL) || z.pt_err)
        return false;
    sysop("dsb sy");
    if (!dart_flush_pages(d, iova, pages))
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
            BAD(BAD_BUFREQ, 0, 0);
        return;
    }
    pa = buf_alloc(pages << 12, &dva);
    if (!pa || !tx(ep, FIELD_PREP(MGMT_TYPE, BUF_REQ) | FIELD_PREP(BUF_SIZE, pages) | FIELD_PREP(BUF_ADDR, dva))) {
        BAD(BAD_BUFREQ, 0, 0);
        return;
    }
    if (ticks_to_usecs(get_ticks() - t) > T_BUFREQ * 1000ull)
        BAD(BAD_BUFREQ, 0, 0);
}

static void afk_ring_init(struct ring *rb, u64 msg)
{
    u64 base = FIELD_GET(INITRB_OFFSET, msg) << AFK_SIZE_SHIFT, size = FIELD_GET(INITRB_SIZE, msg) << AFK_SIZE_SHIFT;
    u32 bufsz;

    if (!z.shm_dva || FIELD_GET(INITRB_TAG, msg) != z.tag || base + size > z.shm_sz || size <= DCPZC_RB_HDR) {
        BAD(BAD_RING, 0, 0);
        return;
    }
    rb->hdr = (u8 *)z.shm_pa + base;
    cline(rb->hdr, DCPZC_RB_HDR);
    bufsz = *(volatile u32 *)rb->hdr;
    if (bufsz >= size || size - bufsz != DCPZC_RB_HDR) { /* header 0x180 on this firmware */
        BAD(BAD_RING, 0, 0);
        return;
    }
    rb->buf = rb->hdr + DCPZC_RB_HDR;
    rb->bufsz = bufsz;
    rb->ready = true;
}

#if defined(OB_DCP_FLIP) && defined(OB_DCP_FLIP_FAST)
static void flip_uns(u32 kind, const struct dcpzc_entry *e);
#define FLIP_UNS(kind, e) flip_uns(kind, e)
#else
#define FLIP_UNS(kind, e) ((void)0)
#endif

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
            else
                FLIP_UNS(0, &e); /* 077: any other report is counted (a swap-complete or vsync message would land here) */
            return;
        case 2: /* a reply: only the pending command's, from the service's channel */
#ifdef OB_PANEL_BRIGHTNESS
            if (z.bl.out && !z.bl.ready && e.seq == z.bl.seq && e.channel == (u32)z.disp0_ch) {
                z.bl.rc = e.retcode;
                z.bl.blen = e.body ? 0 : e.blen;
                z.bl.ready = true;
                return;
            }
#endif
#ifdef OB_DCP_FLIP_FAST
            if (z.pq_n) { /* a pipelined swap: any of its commands */
                bool hit = false;

                for (u32 i = 0; i < z.pq_n && e.channel == (u32)z.disp0_ch; i++)
                    if (!z.pq[i].ready && z.pq[i].seq == e.seq) {
                        z.pq[i].rc = e.retcode;
                        z.pq[i].tag = e.tag;
                        z.pq[i].ready = true;
                        hit = true;
                    }
                if (!hit)
                    FLIP_UNS(1, &e);
                return;
            }
#endif
            if (!z.cmd_pending || e.seq != z.pend_seq || e.channel != (u32)z.disp0_ch) {
                FLIP_UNS(1, &e);
                return;
            }
            z.retcode = e.retcode;
            z.rep_tag = e.tag;
            z.rx_blen = e.body ? 0 : e.blen; /* OOB: the reply is in our rx buffer; inline: no body is used */
            z.reply_ready = true;
            return;
        default:
            FLIP_UNS(2, &e);
            return;
    }
}

/* afk.c's afk_epic_rx + afk_epic_rx_ack for every pending entry, at most 32 per call. A bad ring state is BAD_RX_*: at run time the
 * flip service drops the pending entries and recovers (flip_resync), the DCP itself being alive. */
static void afk_rx_drain(void)
{
    struct ring *rb = &z.rx;

    if (!rb->ready)
        return;
    for (u32 n = 0; n < 32; n++) {
        u32 rptr = rd32(rb->hdr + DCPZC_RPTR), wptr = rd32(rb->hdr + DCPZC_WPTR);
        u32 hdr[4], end, c64, c128;
        const u8 *qe;

        if (rptr == wptr)
            return;
        if (rptr >= rb->bufsz || wptr >= rb->bufsz) {
            BAD(BAD_RX_PTR, rptr, wptr);
            return;
        }
        qe = rb->buf + rptr;
        cline(qe, sizeof hdr);
        memcpy(hdr, qe, sizeof hdr);
        if (hdr[0] != QE_MAGIC) {
            BAD(BAD_RX_MAGIC, rptr, hdr[0]);
            return;
        }
        if (dcpzc_rx_wraps(rptr, hdr[1], rb->bufsz)) { /* the IOP's wrap marker: the entry was written at the ring start */
            rptr = 0;
            qe = rb->buf;
            cline(qe, sizeof hdr);
            memcpy(hdr, qe, sizeof hdr);
            if (hdr[0] != QE_MAGIC) {
                BAD(BAD_RX_WRAP, wptr, hdr[0]);
                return;
            }
        }
        if (dcpzc_rx_wraps(rptr, hdr[1], rb->bufsz)) {
            BAD(BAD_RX_SIZE, rptr, hdr[1]);
            return;
        }
        cline(qe, sizeof hdr + hdr[1]);
        afk_entry(qe + sizeof hdr, hdr[1]);
        dma_mb();
        /* next entry: afk.c's 64-byte alignment, or 128 bytes if that is where the IOP put it */
        end = rptr + sizeof hdr + hdr[1];
        c64 = ALIGN_UP(end, RB_ALIGN_RX);
        c128 = ALIGN_UP(end, 128);
        rptr = dcpzc_rx_next(end, wptr, rb->bufsz, c64 < rb->bufsz && rd32(rb->buf + c64) == QE_MAGIC,
                             c128 < rb->bufsz && rd32(rb->buf + c128) == QE_MAGIC);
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
                BAD(BAD_RING, 0, 0);
                break;
            }
            pa = buf_alloc(size, &dva);
            if (!pa) {
                BAD(BAD_RING, 0, 0);
                break;
            }
            z.shm_pa = pa;
            z.shm_dva = dva;
            z.shm_sz = ALIGN_UP(size, PG);
            if (!tx(EP_IBOOT, FIELD_PREP(RBEP_TYPE, RBEP_GETBUF_ACK) | FIELD_PREP(GETBUF_ACK_DVA, dva)))
                BAD(BAD_TX, 0, 0);
            break;
        }
        case RBEP_INIT_TX:
        case RBEP_INIT_RX:
            afk_ring_init(type == RBEP_INIT_RX ? &z.rx : &z.tx, msg);
            if (z.rx.ready && z.tx.ready && !z.bad && !tx(EP_IBOOT, FIELD_PREP(RBEP_TYPE, RBEP_START)))
                BAD(BAD_TX, 0, 0);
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
                        BAD(BAD_PROTO, 0, 0);
                        break;
                    }
                    if (tx(EP_MGMT, FIELD_PREP(MGMT_TYPE, MSG_HELLO_ACK) | FIELD_PREP(GENMASK(15, 0), want) |
                                        FIELD_PREP(GENMASK(31, 16), want)))
                        z.hello_acked = true;
                    else
                        BAD(BAD_TX, 0, 0);
                    break;
                }
                case MSG_EPMAP: {
                    u32 b = FIELD_GET(EPMAP_BASE, msg);
                    bool done = msg & EPMAP_DONE;

                    z.epmap[b] |= FIELD_GET(EPMAP_BITMAP, msg);
                    if (!tx(EP_MGMT, FIELD_PREP(MGMT_TYPE, MSG_EPMAP) | FIELD_PREP(EPMAP_BASE, b) | (done ? EPMAP_DONE : BIT(0)))) {
                        BAD(BAD_TX, 0, 0);
                        break;
                    }
                    if (done) {
                        static const u8 sys[] = {EP_DEBUG, EP_SYSLOG, EP_IOREPORT, EP_OSLOG};

                        z.epmap_done = true;
                        for (u32 i = 0; i < sizeof sys; i++)
                            if (want_ep(sys[i]) &&
                                !tx(EP_MGMT, FIELD_PREP(MGMT_TYPE, MSG_START_EP) | BIT(1) | FIELD_PREP(GENMASK(39, 32), sys[i])))
                                BAD(BAD_TX, 0, 0);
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
                BAD(BAD_TX, 0, 0);
            break;
        case EP_IOREPORT:
            if (type == BUF_REQ)
                buffer_request(ep, msg);
            else if ((type == 0x8 || type == 0xc) && !tx(ep, msg))
                BAD(BAD_TX, 0, 0);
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
                BAD(BAD_TX, 0, 0);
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
    u8 seq = z.pend_seq = ++z.cmd_seq;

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

static u32 z_mode_hz __attribute__((unused)); /* the refresh this boot's set_mode made the panel run (0 = no set_mode: the boot mode) */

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
    z_mode_hz = 120; /* the flip service's PROBE reports it (dcp_flip.h, x6 bits 16..31) */
    return 0;
}
#else
#define keep_list(to, len) ((void)0)
#define set_mode120(w, h) 0u
#endif

#ifdef DCP_ZC_FIXED_RR
/*
 * 079 (DISPLAY.md 10.18): the panel is ProMotion; in its 120 Hz mode the DCP may refresh anywhere between
 * min 2 and max 24 (or 10) subframes of 1/240 s. setPropertyRequest (op 0x0b: key at body+4, value at body+8) reaches the IOMFB
 * RuntimeProperty manager; APTFixedRR (0x6b) = 2 runs the force path (UPPipeDCP "forcing refresh rate: 2 subframes", min = max =
 * 2 = 120 Hz). getPropertyRequest (op 0x0c, key at body+4, OOB reply: key at rx+0xc, value at rx+0x10) reads it back: 2 if the DCP
 * took it, 0 if it refused. getProperty is sent only for this key (keys >= 0x14e panic the DCP). In the 60 Hz mode min = max = 4
 * already, so nothing is sent. Whatever happens, the caller goes on to the swap.
 */
#define RTP_APT_FIXED_RR 0x6bu
static u32 z_fixed_rr; /* the read-back value (0 = refused or not sent) */

static void fixed_rr(void)
{
    u32 set[4] = {0, RTP_APT_FIXED_RR, 2, 0}, get[3] = {0, RTP_APT_FIXED_RR, 0}, key = 0, val = ~0u, rc;

    if (z_mode_hz != 120) {
        printf("dcp_zc: fixed_rr skipped: not the 120 Hz mode (min = max already)\n");
        return;
    }
    z.fail_is_rc = false;
    rc = ib_cmd(DCPZC_OP_SET_PROPERTY, set, sizeof set, false);
    printf("dcp_zc: fixed_rr set APTFixedRR 0x6b = 2 -> %s 0x%x\n", z.fail_is_rc ? "retcode" : rc ? "fail" : "ok", rc);
    z.fail_is_rc = false;
    if (z.crashed || z.bad)
        return;
    rc = ib_cmd(DCPZC_OP_GET_PROPERTY, get, sizeof get, true);
    if (!rc && z.rx_blen >= 0x14) {
        cline((void *)z.rxb_pa, DCPZC_IB_BUF);
        memcpy(&key, (const u8 *)z.rxb_pa + 0xc, 4);
        memcpy(&val, (const u8 *)z.rxb_pa + 0x10, 4);
        if (key == RTP_APT_FIXED_RR)
            z_fixed_rr = val;
    }
    z.fail_is_rc = false;
    printf("dcp_zc: fixed_rr read back rc 0x%x len %u key 0x%x value %u: %s\n", rc, z.rx_blen, key, val,
           z_fixed_rr == 2 ? "panel pinned at 120 Hz" : "NOT pinned (the DCP refused or the reply is unknown)");
}
#else
#define fixed_rr() ((void)0)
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
#ifdef OB_DCP_FLIP
    z.width = width;
    z.height = height;
    z.stride = stride;
#endif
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
    fixed_rr();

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

#ifdef DCPF_IRQ_PATH
static u32 fl_i2a_vec; /* the DCP's outbox-not-empty AIC vector, read from the ADT at the boot (0 = none: the tick polls) */

static void i2a_vector_read(void)
{
    int node = adt_path_offset(adt, DCP_PATH);
    u32 len = 0;
    const u32 *irqs = node >= 0 ? adt_getprop(adt, node, "interrupts", &len) : NULL;

    fl_i2a_vec = aic ? dcpf_i2a_vector(irqs, len / 4, aic->max_irq * aic->nr_die) : 0;
    printf("dcp_zc: flip fast path: mailbox interrupt AIC %u (ADT %s interrupts[%u]), I2A ctrl 0x%08x\n", fl_i2a_vec, DCP_PATH,
           DCPF_I2A_IRQ_INDEX, read32(z.asc_cpu + ASC_MBOX_I2A_CONTROL));
}
#endif

#ifdef OB_DCP_VBLANK_PROBE
/*
 * Probe V1 (dcp_flip.h, DISPLAY.md 10.8): read-only. Right after the boot swap (the panel scans our framebuffer at
 * the mode set_mode chose), 250 ms of back-to-back reads of the AIC HW_STATE words 30..32 (vectors 960..1055: disp0 980..990 and 1000,
 * the DCP ASC 1043..1050), then one line per vector. Before it, the static state: every vector's IRQ_CFG, the MASK_SET and HW_STATE
 * words, the DCP's I2A control. Nothing is written; the mailbox is not served during the window (as while Windows runs).
 */
#define V1_MS 250

static void vblank_probe(void)
{
    static struct dcpv1 p;
    u64 base, hw, ms, end;
    u32 w[DCPV1_WORDS], n_match = 0;

    if (!aic || aic->version < 2 || aic->regs.mask_clr <= aic->regs.mask_set) {
        printf("dcp_v1: no AIC2/3 register map, no probe\n");
        return;
    }
    base = aic->base;
    ms = base + aic->regs.mask_set;
    hw = base + aic->regs.mask_clr + (aic->regs.mask_clr - aic->regs.mask_set); /* HW_STATE follows MASK_CLR, the same size (aic.c) */
    printf("dcp_v1: mode %u Hz, AIC HW_STATE at 0x%lx; MASK_SET words 30..32 %08x %08x %08x; HW_STATE %08x %08x %08x; I2A ctrl %08x\n",
           z_mode_hz, hw, read32(ms + 4 * 30), read32(ms + 4 * 31), read32(ms + 4 * 32), read32(hw + 4 * 30), read32(hw + 4 * 31),
           read32(hw + 4 * 32), read32(z.asc_cpu + ASC_MBOX_I2A_CONTROL));
    printf("dcp_v1: IRQ_CFG");
    for (u32 i = 0; i < DCPV1_NVEC; i++)
        printf(" %u=%x", dcpv1_vectors[i], read32(base + aic->regs.config + 4 * dcpv1_vectors[i]));
    printf("\n");
    dcpv1_init(&p);
    end = timeout_calculate(V1_MS * 1000);
    while (!timeout_expired(end)) {
        for (u32 k = 0; k < DCPV1_WORDS; k++)
            w[k] = read32(hw + 4 * (DCPV1_FIRST_WORD + k));
        dcpv1_feed(&p, w, ticks_to_usecs(get_ticks()));
    }
    printf("dcp_v1: %lu samples in %lu us (%lu ns each)\n", p.samples, p.t_end - p.t_start,
           p.samples ? (p.t_end - p.t_start) * 1000 / p.samples : 0);
    for (u32 i = 0; i < DCPV1_NVEC; i++) {
        const struct dcpv1_vec *v = &p.v[i];
        u32 hz = dcpv1_match_hz(v);

        n_match += hz != 0;
        printf("dcp_v1: vec %u rises %u falls %u high %lu/%lu period %u us (min %u max %u)%s\n", v->vector, v->rises, v->falls,
               v->high, p.samples, dcpv1_period_us(v), v->rises > 1 ? v->dt_min : 0, v->dt_max, hz == 120 ? " = 120 Hz" : hz == 60 ? " = 60 Hz" : "");
    }
    printf("dcp_v1: %u vector(s) at a refresh rate\n", n_match);
}
#endif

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
#ifdef DCPF_IRQ_PATH
        if (res.swapped)
            i2a_vector_read();
#endif
#ifdef OB_DCP_VBLANK_PROBE
        if (res.swapped)
            vblank_probe();
#endif
    }
    if (r)
        *r = res;
    return res.swapped ? 0 : -res.fail_step;
}

const struct dcpzc_result *dcp_zc_state(void)
{
    return res_valid ? &res : NULL;
}

#ifdef OB_DCP_FLIP
/*
 * Display stage 2B (dcp_flip.h): the flip service on this file's endpoint-0x23 session, after the launch. Every entry takes
 * flip_lock (the hypercall waits for it, the tick only tries it), so one vCPU at a time drives the session. Nothing here waits for
 * the DCP: a command is posted (frame into the TX ring, one mailbox word) and its reply is taken by a later poll. Nothing prints.
 * The service starts at the guest's first hypercall; before it, the session is left exactly as the launch left it.
 */
static spinlock_t flip_lock = SPINLOCK_INIT;
#ifdef OB_DCPX
/* OB_DCPX (R-D7): the longest time any vCPU held flip_lock, in counter ticks; the monitor's `dcpx` prints it. Written only under the lock
 * (t0 is the holder's), read without it. */
static u64 flip_hold_t0, flip_hold_max;
#define FLIP_HOLD_BEGIN() (flip_hold_t0 = get_ticks())
#define FLIP_HOLD_END()                          \
    do {                                         \
        u64 d_ = get_ticks() - flip_hold_t0;     \
        if (d_ > flip_hold_max)                  \
            flip_hold_max = d_;                  \
    } while (0)
u64 dcp_flip_lock_hold_max_ns(void)
{
    return ticks_to_usecs(__atomic_load_n(&flip_hold_max, __ATOMIC_RELAXED) * 1000);
}
#else
#define FLIP_HOLD_BEGIN() ((void)0)
#define FLIP_HOLD_END()   ((void)0)
#endif
static struct dcpf fl;
#ifdef DCP_FLIP_WAIT
#define DCPF_WAIT_DEFAULT true /* 079: op 0x13 polls measure the DCP's queue */
#else
#define DCPF_WAIT_DEFAULT false
#endif
/* 079: the DCP's clock against ours (dcp_flip.h dcpf_clk), and op 7's values: the stamp and take of the last commit, the submit */
static struct dcpf_clk fl_clk;
static u64 fl_tag_seen;                    /* the largest DCP stamp among the replies this poll took */
static u64 fl_commit_tag, fl_commit_rx;    /* CNTPCT ticks */
static u64 fl_sub_ticks, fl_sub_ticks_cur; /* the submit of the last committed swap, and of the swap in flight */
static bool fl_open;               /* the guest called the FID once with a live session: polling is on */
static enum dcpf_act fl_pend;      /* a command the machine wants that could not be posted yet (mailbox or ring full) */
#ifdef OB_DCP_FLIP_FAST
/* the per-swap measure (dcp_flip.h, DISPLAY.md 10.12), under flip_lock; fl_parked_n: IRQ takes that found flip_lock held (atomic,
 * folded in by the next poll). The tick prints it: the one exception to "nothing prints", a try-locked write into the ring. */
static struct dcpf_meas fl_meas;
static u32 fl_parked_n;
static u64 fl_sum_ms;  /* next summary line due */
static u32 fl_sum_n;   /* swaps the last summary counted */
/* 080: the swap in flight got its op 0x11 posted / refused; the next per-second "swap ts" line */
static bool fl_ts_posted, fl_ts_refused;
static u64 fl_ts_ms;
static u32 fl_ts_sent_seen;
#endif

#ifdef OB_DCP_FLIP_FAST
/* 077: an endpoint-0x23 entry that was not the reply of a posted command (afk_entry), counted for the sum line. Under flip_lock at
 * run time (afk_entry runs from flip_poll); before the launch the counts only start. */
static void flip_uns(u32 kind, const struct dcpzc_entry *e)
{
    if (kind == 0)
        fl_meas.uns_report++;
    else if (kind == 1)
        fl_meas.uns_reply++;
    else
        fl_meas.uns_other++;
    fl_meas.uns_cls = (u8)e->class;
    fl_meas.uns_type = (u8)e->type;
    fl_meas.uns_ch = (u8)e->channel;
}
#endif

/* the launch's session is whole: dcp_zc_runtime_query's test (feature/m5-pro-display), plus nothing pending from the run */
static bool flip_session_live(void)
{
    return res_valid && res.swapped && z.asc && z.started && z.ap_sent && z.ap_power == 0x20 && z.disp0_ch >= 0 &&
           z.tx.ready && z.rx.ready && z.txb_pa && z.rxb_pa && !z.crashed && !z.bad && z.width && z.height;
}

static u64 flip_now_us(void)
{
    return ticks_to_usecs(get_ticks());
}

/* ib_send without the waits: 0 posted, 1 not now (A2I full or TX ring full; nothing was written), R_ARGS */
static u32 ib_post(const u8 *pay, u32 plen, bool oob)
{
    u8 m[CMD_MAX];
    u32 size;
    u8 seq;

    if (z.cmd_pending || !asc_can_send(z.asc))
        return 1;
    seq = z.cmd_seq + 1;
    size = oob ? dcpzc_frame_cmd_oob(m, sizeof m, z.ctr, z.disp0_ch, seq, z.txb_dva, z.rxb_dva, plen, pay, plen)
               : dcpzc_frame_cmd_inline(m, sizeof m, z.ctr, z.disp0_ch, seq, pay, plen);
    if (!size)
        return R_ARGS;
    if (oob) {
        memset((void *)z.rxb_pa, 0, DCPZC_IB_BUF);
        cline((void *)z.rxb_pa, DCPZC_IB_BUF);
    }
    memcpy((void *)z.txb_pa, pay, plen);
    cline((void *)z.txb_pa, plen);
    z.reply_ready = false;
    z.retcode = RETCODE_INIT;
    z.rx_blen = 0;
    z.cmd_seq = z.pend_seq = seq;
    z.cmd_pending = true;
    if (!afk_tx(m, size)) { /* ring full or pointers bad: nothing was sent, the counters go back */
        z.cmd_pending = false;
        z.cmd_seq = seq - 1;
        return 1;
    }
    z.ctr++;
    return 0;
}

#ifdef OB_PANEL_BRIGHTNESS
/* The brightness of the internal panel (dcp_flip.h struct dcpf_bl), all of it under flip_lock. Before the guest's first op 18 nothing here sends, reads or
 * takes a buffer. */
static struct dcpf_bl fl_bl;

static bool bl_buffers(void)
{
    if (!z.bl.tx_pa)
        z.bl.tx_pa = buf_alloc(DCPZC_IB_BUF, &z.bl.tx_dva);
    if (z.bl.tx_pa && !z.bl.rx_pa)
        z.bl.rx_pa = buf_alloc(DCPZC_IB_BUF, &z.bl.rx_dva);
    return z.bl.tx_pa && z.bl.rx_pa;
}

/* one command if dcpf_bl_due says so; a full mailbox or ring sends nothing and a later tick tries again. The set is inline (its body is in the frame),
 * the read back is OOB with buffers of its own, so neither touches those of a swap. */
static void bl_post(u64 now)
{
    enum dcpf_bl_act act = dcpf_bl_due(&fl_bl, &fl, now);
    u8 pay[PAY_MAX], m[CMD_MAX];
    u8 seq = z.cmd_seq + 1;
    u32 n, size;

    /* an op 0x13 poll of a latching swap may be out (cmd_pending): it has another seq and no buffer in common, the DCP answers it first */
    if (act == DCPF_BL_NONE || fl_pend != DCPF_ACT_NONE || !asc_can_send(z.asc))
        return;
#ifdef OB_DCP_FLIP_FAST
    if (z.pq_n)
        return;
#endif
    if (act == DCPF_BL_SET) {
        u32 body[2];

        if (dcpf_bl_body(&fl_bl, body))
            return; /* outside the bounds: never sent */
        n = dcpzc_ib_payload(pay, sizeof pay, DCPZC_OP_BRIGHTNESS, body, sizeof body);
        size = n ? dcpzc_frame_cmd_inline(m, sizeof m, z.ctr, z.disp0_ch, seq, pay, n) : 0;
    } else {
        u32 body[3] = {0, DCPZC_PROP_BRIGHTNESS, 0};

        if (!bl_buffers())
            return;
        n = dcpzc_ib_payload(pay, sizeof pay, DCPZC_OP_GET_PROPERTY, body, sizeof body);
        size = n ? dcpzc_frame_cmd_oob(m, sizeof m, z.ctr, z.disp0_ch, seq, z.bl.tx_dva, z.bl.rx_dva, n, pay, n) : 0;
        if (size) {
            memset((void *)z.bl.rx_pa, 0, DCPZC_IB_BUF);
            cline((void *)z.bl.rx_pa, DCPZC_IB_BUF);
            memcpy((void *)z.bl.tx_pa, pay, n);
            cline((void *)z.bl.tx_pa, n);
        }
    }
    if (!size)
        return;
    z.bl.seq = seq;
    z.bl.ready = false;
    z.bl.out = true;
    if (!afk_tx(m, size)) {
        z.bl.out = false;
        return;
    }
    z.cmd_seq = seq;
    z.ctr++;
    dcpf_bl_posted(&fl_bl, act, now);
}

/* after the mailbox was read: the reply that came, or the end of the wait for it */
static void bl_replies(u64 now)
{
    if (z.bl.out && z.bl.ready) {
        u32 key = 0, val = 0;
        bool have = fl_bl.out == DCPF_BL_GET && !z.bl.rc && z.bl.blen >= 0x14;

        if (have) {
            cline((void *)z.bl.rx_pa, DCPZC_IB_BUF);
            memcpy(&key, (const u8 *)z.bl.rx_pa + 0xc, 4);
            memcpy(&val, (const u8 *)z.bl.rx_pa + 0x10, 4);
            have = key == DCPZC_PROP_BRIGHTNESS;
        }
        z.bl.out = false;
        dcpf_bl_reply(&fl_bl, z.bl.rc, val, have);
    }
    if (dcpf_bl_timeout(&fl_bl, now))
        z.bl.out = false; /* a late reply carries a seq nobody waits for */
}

static void bl_forget(void)
{
    z.bl.out = false;
    dcpf_bl_forget(&fl_bl);
}
#else
#define bl_replies(now) ((void)0)
#define bl_forget() ((void)0)
#endif

#ifdef OB_DCP_FLIP_FAST
/* One command of a pipelined swap (dcp_flip.h DCPF_PIPE_N), posted behind the ones before it: no wait for their replies, the reply
 * is matched by seq into z.pq (afk_entry). Only begin (index 0) is OOB; the inline set_layer and end carry their payload in the
 * frame and never touch the tx buffer, which holds begin's request until the DCP has read it. 0 posted, 1 not now, R_ARGS. */
static u32 ib_post_pipe_k(const u8 *pay, u32 plen, bool oob, bool aux)
{
    u8 m[CMD_MAX];
    u32 size;
    u8 seq;

    if (z.cmd_pending || z.pq_n >= FLIP_PQ_MAX || (oob && z.pq_n) || !asc_can_send(z.asc))
        return 1;
    seq = z.cmd_seq + 1;
    size = oob ? dcpzc_frame_cmd_oob(m, sizeof m, z.ctr, z.disp0_ch, seq, z.txb_dva, z.rxb_dva, plen, pay, plen)
               : dcpzc_frame_cmd_inline(m, sizeof m, z.ctr, z.disp0_ch, seq, pay, plen);
    if (!size)
        return R_ARGS;
    if (oob) {
        memset((void *)z.rxb_pa, 0, DCPZC_IB_BUF);
        cline((void *)z.rxb_pa, DCPZC_IB_BUF);
        memcpy((void *)z.txb_pa, pay, plen);
        cline((void *)z.txb_pa, plen);
    }
    z.pq[z.pq_n].seq = seq;
    z.pq[z.pq_n].ready = false;
    z.pq[z.pq_n].rc = RETCODE_INIT;
    z.pq[z.pq_n].aux = aux;
    z.pq[z.pq_n].aux_done = false;
    z.pq_n++; /* before the doorbell: its reply is taken only by a later poll under flip_lock, but the slot must exist then */
    if (!afk_tx(m, size)) {
        z.pq_n--;
        return 1;
    }
    z.cmd_seq = seq;
    z.ctr++;
    return 0;
}
#define ib_post_pipe(pay, n, oob) ib_post_pipe_k(pay, n, oob, false)
#else
#define ib_post_pipe(pay, n, oob) ib_post(pay, n, oob)
#endif

/* the command of act, built as run() builds it: 0 posted, 1 not now, else the machine is dead. pipe: a command of a pipelined swap */
static u32 flip_post(enum dcpf_act act, bool pipe)
{
    u8 pay[PAY_MAX];
    u32 n;

    switch (act) {
        case DCPF_ACT_BEGIN:
#ifdef OB_DCP_FLIP_FAST
            fl_ts_posted = false; /* 080: a new swap record (swap_begin zeroes it) */
#endif
            n = dcpzc_ib_payload(pay, sizeof pay, DCPZC_OP_SWAP_BEGIN, NULL, 0);
            return !n ? R_ARGS : pipe ? ib_post_pipe(pay, n, true) : ib_post(pay, n, true);
        case DCPF_ACT_LAYER: {
            const struct dcpf_layer *l = dcpf_act_layer(&fl);

#ifdef OB_DCP_FLIP_FAST
            if (pipe && fl.ts_on && !fl_ts_posted) { /* 080: ts1 into the open swap's record, before its layer (DISPLAY.md 16) */
                u64 ts = fl.ts_val;
                u32 rc;

                n = dcpzc_ib_payload(pay, sizeof pay, DCPZC_OP_SWAP_TS, &ts, sizeof ts);
                rc = !n ? R_ARGS : ib_post_pipe_k(pay, n, false, true);
                if (rc)
                    return rc; /* not now: the layer waits with it, so the order stays begin, ts, layer, end */
                fl_ts_posted = true;
                fl.n_ts_sent++;
            }
#endif
            n = dcpzc_layer_v13_3(pay, sizeof pay, l->iova, l->width, l->height, l->stride, l->fmt);
            return !n ? R_ARGS : pipe ? ib_post_pipe(pay, n, false) : ib_post(pay, n, false);
        }
        case DCPF_ACT_END: {
            static const u8 zero[12];

            n = dcpzc_ib_payload(pay, sizeof pay, DCPZC_OP_SWAP_END, zero, sizeof zero);
            return !n ? R_ARGS : pipe ? ib_post_pipe(pay, n, false) : ib_post(pay, n, false);
        }
        case DCPF_ACT_NONE:
        default:
            return 0;
    }
}

/* 079: op 0x13 dcp_swap_wait_set in its poll form for the latching swap: {0, swap id, DCPF_WAIT_FLAGS, timeout 0}, inline, the retcode is the answer.
 * Never the blocking form (bit 31 clear): it can sleep at the DCP forever. */
static u64 fl_wait_t;

static void flip_wait_post(u64 now)
{
    u32 body[4] = {0, fl.swap_id, DCPF_WAIT_FLAGS, 0};
    u8 pay[PAY_MAX];
    u32 n;

    if (fl_pend != DCPF_ACT_NONE || z.cmd_pending || !dcpf_wait_due(&fl, now))
        return;
    n = dcpzc_ib_payload(pay, sizeof pay, DCPZC_OP_SWAP_WAIT, body, sizeof body);
    if (n && ib_post(pay, n, false) == 0) {
        dcpf_wait_posted(&fl, now);
        fl_wait_t = now;
    }
}

static void flip_try_post(void)
{
    u32 rc;

    if (fl_pend == DCPF_ACT_NONE)
        return;
    rc = flip_post(fl_pend, false);
    if (rc == 0)
        fl_pend = DCPF_ACT_NONE;
    else if (rc != 1)
        dcpf_fault(&fl, false);
}

#ifdef OB_DCP_FLIP_FAST
/* a pipelined swap: every command it may still post, as far as the mailbox and the ring take them */
static void flip_pipe_post(void)
{
    enum dcpf_act act;

    while ((act = dcpf_pipe_next(&fl)) != DCPF_ACT_NONE) {
        u32 rc = flip_post(act, true);

        if (rc == 1)
            return; /* not now: the next poll goes on */
        if (rc) {
            dcpf_fault(&fl, false);
            return;
        }
        dcpf_pipe_posted(&fl);
    }
}

/* the replies of a pipelined swap into the machine; when it is over (committed, or every reply in after a refusal), the reply slots
 * go and a refusal's chained recovery R1 is what fl_pend posts */
static void flip_pipe_replies(u64 now)
{
    for (u32 i = 0, mi = 0; i < z.pq_n; i++) {
        if (z.pq[i].aux) { /* 080: the op 0x11 reply: counted, never the swap's fate */
            if (z.pq[i].ready && !z.pq[i].aux_done) {
                z.pq[i].aux_done = true;
                dcpf_ts_reply(&fl, z.pq[i].rc);
                if (z.pq[i].rc)
                    fl_ts_refused = true;
            }
            continue;
        }
        if (z.pq[i].ready) {
            enum dcpf_act a;

            if (i == 0 && !z.pq[i].rc && dcpf_piped(&fl) && !(fl.p_mask & 1u)) { /* 079: the swap id of a pipelined begin (rx buffer + 0x14) */
                u32 id;

                cline((void *)z.rxb_pa, DCPZC_IB_BUF);
                memcpy(&id, (const u8 *)z.rxb_pa + 0x14, 4);
                dcpf_note_id(&fl, id);
            }
            a = dcpf_pipe_reply(&fl, mi, z.pq[i].rc, now);

            if (z.pq[i].tag > fl_tag_seen)
                fl_tag_seen = z.pq[i].tag;
            if (a != DCPF_ACT_NONE)
                fl_pend = a;
        }
        mi++;
    }
    if (!dcpf_piped(&fl)) {
        if (fl.st != DCPF_ST_DEAD)
            z.pq_n = 0; /* a dead service keeps them: no later reply may be taken for a new command */
        return;
    }
    flip_pipe_post();
}
#endif

/*
 * A transport loss the DCP survives (DISPLAY.md 10.12): a bad RX ring state (BAD_RX_*) or a step without its reply. The RX entries
 * not yet read are dropped (rptr = wptr; a reply among them is lost, and a late reply carries an old seq that matches nothing),
 * the commands in flight are forgotten, and the swap in flight goes to R1 / R2 like a refusal (dcpf_resync), so a live DCP takes
 * the boot framebuffer back. At most FLIP_RESYNC_MAX per boot; then, or with the ring pointers themselves out of range, the old
 * rule holds: the service is dead. True when it resynced.
 */
#define FLIP_RESYNC_MAX 8u
static u32 fl_resyncs;
static struct {
    u8 why;
    u16 line;
    u32 a, b, err;
    u32 seq;
    u64 t_us;
} fl_rs_last; /* the last resync, for the tick's console line */
static u32 fl_rs_noted;

static bool flip_resync(u64 now, u32 code)
{
    u32 wptr;

    if (fl_resyncs >= FLIP_RESYNC_MAX || !z.rx.ready)
        return false;
    wptr = rd32(z.rx.hdr + DCPZC_WPTR);
    if (wptr >= z.rx.bufsz)
        return false;
    fl_resyncs++;
    fl_rs_last.why = z.bad ? z.why : 0;
    fl_rs_last.line = z.bad ? z.why_line : 0;
    fl_rs_last.a = z.why_a;
    fl_rs_last.b = z.why_b;
    fl_rs_last.seq = fl.seq_submitted;
    fl_rs_last.t_us = now;
    fl.why = fl_rs_last.why;
    wr32(z.rx.hdr + DCPZC_RPTR, wptr);
    dma_mb();
    z.bad = false;
    z.why = BAD_NONE;
    z.cmd_pending = false;
    z.reply_ready = false;
#ifdef OB_DCP_FLIP_FAST
    z.pq_n = 0;
#endif
    bl_forget();
    fl_pend = dcpf_resync(&fl, code, now);
    fl_rs_last.err = fl.last_err;
    return true;
}

/* One non-blocking round: up to 32 mailbox messages answered as during the run (handle(): syslog and ioreport echoes, the
 * endpoint-0x23 ring), then the reply of the posted command into the machine and its next command posted, then the timeout. */
static void flip_poll(void)
{
    struct asc_message m;
    u64 now;
    u32 commit0 = fl.seq_commit;

    for (u32 n = 0; n < 32 && asc_recv(z.asc, &m); n++)
        handle(m.msg1, m.msg0);
    now = flip_now_us();
    fl_tag_seen = 0;
    if (fl.st == DCPF_ST_DEAD)
        return;
    if (!z.crashed && z.bad && z.why >= BAD_RX_FIRST && flip_resync(now, DCPF_CODE_TRANSPORT))
        ; /* the ring is whole again; the swap in flight (if any) recovers through R1 */
    else if (z.crashed || z.bad) {
        fl.why = z.why;
        dcpf_fault(&fl, z.crashed);
        return;
    }
    bl_replies(now);
#ifdef OB_DCP_FLIP_FAST
    if (z.pq_n || dcpf_piped(&fl))
        flip_pipe_replies(now);
    else
#endif
    if (z.cmd_pending && z.reply_ready && fl.wait_posted) { /* 079: the reply of an op 0x13 poll */
        z.cmd_pending = false;
        (void)dcpf_wait_reply(&fl, z.retcode, now);
#ifdef OB_DCP_FLIP_IRQ
        if (dcp_flip_irq_get() && !fl.gone) /* held: asked again in this very poll, so the DCP's own answer time paces the questions */
            fl.t_wait_next = now;
#endif
    } else if (z.cmd_pending && z.reply_ready) {
        u32 id = 0;

        z.cmd_pending = false;
        if (fl.step == DCPF_STEP_BEGIN && !z.retcode && z.rx_blen >= 0x18) {
            cline((void *)z.rxb_pa, DCPZC_IB_BUF);
            memcpy(&id, (const u8 *)z.rxb_pa + 0x14, 4);
        }
        fl_pend = dcpf_reply(&fl, z.retcode, id, now);
        if (z.rep_tag > fl_tag_seen)
            fl_tag_seen = z.rep_tag;
    }
#ifdef OB_DCP_FLIP_FAST
    if (fl.seq_commit != commit0 && fl.ts_on && (!fl_ts_posted || fl_ts_refused)) /* 080: a commit without ts1 (chained, recovery) */
        fl.n_untimed++;
    if (fl.seq_commit != commit0) {
        fl_ts_posted = false;
        fl_ts_refused = false;
    }
#endif
    if (fl.seq_commit != commit0) { /* 079: a commit in this poll: the DCP's stamp of its reply against our counter */
        fl_commit_tag = fl_tag_seen;
        fl_commit_rx = get_ticks();
        fl_sub_ticks = fl_sub_ticks_cur;
        dcpf_clk_commit(&fl_clk, fl_tag_seen, fl_commit_rx, mrs(CNTFRQ_EL0));
    }
    if (fl.wait_posted && now - fl_wait_t >= DCPF_STEP_TIMEOUT_US) { /* 079: an op 0x13 without its reply: no more polls */
        z.cmd_pending = false;
        dcpf_wait_lost(&fl);
    }
    (void)dcpf_latch_poll(&fl, now); /* 077: a committed swap is finished (displayed) once its gate ended; the raise follows */
    flip_try_post();
    flip_wait_post(now);
    if (fl.st == DCPF_ST_BUSY && now - fl.t_step >= DCPF_STEP_TIMEOUT_US && !z.crashed && flip_resync(now, DCPF_CODE_TIMEOUT)) {
        flip_try_post(); /* a lost reply: the DCP gets R1 (or R2) to take the boot framebuffer back */
        return;
    }
    if (dcpf_timeout(&fl, now))
        fl_pend = DCPF_ACT_NONE; /* the command stays pending in z: nothing more is ever posted */
}

#ifdef OB_DCP_FLIP_FAST
/* flip_poll with the measure: the poll's source counted for the swap in flight, and the swap's record closed if this poll ended it */
static void flip_poll_src(enum dcpf_src src)
{
    u32 parked = __atomic_exchange_n(&fl_parked_n, 0, __ATOMIC_RELAXED);

    if (parked)
        dcpf_meas_take(&fl_meas, 0, parked);
    dcpf_meas_poll(&fl_meas, src);
    flip_poll();
    (void)dcpf_meas_after(&fl_meas, &fl, src);
}
#else
#define flip_poll_src(src) flip_poll()
#endif

/* the 16 KiB pages of a slot out of both DARTs again (only leaves this service wrote), then both TLB flushes */
static bool flip_dart_unmap(u64 iova, u64 pa, u32 pages)
{
    bool a = dcpzc_unmap_range(&ops, z.dcp.l0, iova, pa, pages, false) == 0;
    bool b = dcpzc_unmap_range(&ops, z.disp.l0, iova, pa, pages, true) == 0;

    sysop("dsb sy");
    return dart_flush_pages(&z.dcp, iova, pages) && dart_flush_pages(&z.disp, iova, pages) && a && b;
}

static s64 flip_map(u64 slot, u64 pa, u64 size, bool (*guest_ram)(u64 pa, u64 size), u64 out[6])
{
    u64 iova;
    u32 pages;
    int rc = dcpf_map_check(&fl, slot, pa, size, &iova, &pages);

    if (rc)
        return rc;
    if (fl.st == DCPF_ST_DEAD)
        return DCPF_E_NO_SESSION;
    if (!guest_ram || !guest_ram(pa, size))
        return DCPF_E_DENIED;
    if (!dcpzc_range_free(&ops, z.dcp.l0, iova, pages) || !dcpzc_range_free(&ops, z.disp.l0, iova, pages))
        return DCPF_E_DART;
    /* the same leaves as the boot framebuffer's: dart-dcp cacheable, dart-disp0 UNCACHABLE (run() step 13) */
    if (!dart_map(&z.dcp, iova, pa, pages, false)) {
        (void)flip_dart_unmap(iova, pa, pages);
        return DCPF_E_DART;
    }
    if (!dart_map(&z.disp, iova, pa, pages, true)) {
        (void)flip_dart_unmap(iova, pa, pages);
        return DCPF_E_DART;
    }
    dcpf_map_done(&fl, (u32)slot, pa, size);
    out[0] = iova;
    return DCPF_OK;
}

static s64 flip_unmap(u64 slot)
{
    int rc = dcpf_unmap_check(&fl, slot);

    if (rc)
        return rc;
    if (fl.gate_sub && slot == fl.prev_shown && fl.seq_commit) {
        /* 079: a submit-anchored gate can end before the panel latched the commit (at most one period after the DCP's reply), so
         * the slot that was on screen before it is unmapped only after that bound. Only a stop does this (at most ~10 ms here). */
        u64 until = fl.t_commit + dcpf_period_us(fl.hz) + 1000u;

        while (flip_now_us() < until)
            ;
    }
    if (!flip_dart_unmap(dcpf_slot_iova((u32)slot), fl.slot[slot].pa, (u32)(fl.slot[slot].size / DCPF_PAGE)))
        return DCPF_E_DART;
    dcpf_unmap_done(&fl, (u32)slot);
    return DCPF_OK;
}

#ifdef DCPF_IRQ_PATH
/*
 * 2B.3: the DCP's outbox-not-empty line (fl_i2a_vec) runs the reply poll the moment a reply lands. EL2 consumes it, it is never a
 * guest line. The AIC IACK read masked it; it is unmasked again only by a poll under flip_lock that found the mailbox empty
 * (flip_irq_rearm), so a level line that stays high is taken at most once per poll. A take that finds the service busy on another
 * vCPU leaves the vector masked (parked) for that vCPU's poll, or the next tick's. More than DCPF_IRQ_STORM_MAX takes in one window
 * disarm it for the boot: the tick then polls alone, as in 2B.1.
 */
static bool fl_irq_armed, fl_irq_parked;
static bool fl_irq_off;                      /* the monitor's switch: a parked line is not unmasked */
static u32 fl_irq_takes, fl_irq_busy;        /* events taken; of those with flip_lock held by another vCPU */
static struct dcpf_storm fl_storm;

bool dcp_flip_irq_get(void)
{
    return dcp_flip_irq_armed() && !__atomic_load_n(&fl_irq_off, __ATOMIC_RELAXED);
}

void dcp_flip_irq_set(bool on)
{
    __atomic_store_n(&fl_irq_off, !on, __ATOMIC_RELAXED);
}

void dcp_flip_irq_stat(struct dcp_flip_irq_stat *st)
{
    *st = (struct dcp_flip_irq_stat){.vec = fl_i2a_vec, .takes = fl_irq_takes, .busy = fl_irq_busy, .armed = dcp_flip_irq_armed(), .parked = fl_irq_parked, .on = !fl_irq_off,
                                     .swaps = fl.n_ok, .asked = fl.n_wait, .gone = fl.n_gone, .lost = fl.n_wait_err};
}

bool dcp_flip_irq_armed(void)
{
    return __atomic_load_n(&fl_irq_armed, __ATOMIC_ACQUIRE);
}

/* under flip_lock, once at the guest's first call: the outbox line enabled toward the AIC (macOS _enableOutbox: a read-modify-write
 * of bit 0 only), then the vector unmasked. AIC CONFIG.ENABLE is already set: DCPF_IRQ_PATH builds have AGX_GUEST, whose forwarder
 * table install sets it before the launch (el2_vgic_set_agx_table). */
static void flip_irq_arm(void)
{
    u32 ctrl;

    if (!fl_i2a_vec || !aic)
        return;
    ctrl = read32(z.asc_cpu + ASC_MBOX_I2A_CONTROL);
    if (!(ctrl & 1))
        write32(z.asc_cpu + ASC_MBOX_I2A_CONTROL, ctrl | 1);
    fl.dcpirq = true;
    __atomic_store_n(&fl_irq_armed, true, __ATOMIC_RELEASE);
    aic_unmask_irq(fl_i2a_vec);
}

/* under flip_lock, after a poll: a parked vector is unmasked once the mailbox reads empty (a message landing after the read raises
 * the level line again at the unmask, so none is lost) */
static void flip_irq_rearm(void)
{
    if (!dcp_flip_irq_get() || !__atomic_load_n(&fl_irq_parked, __ATOMIC_ACQUIRE) || asc_can_recv(z.asc))
        return;
    __atomic_store_n(&fl_irq_parked, false, __ATOMIC_RELEASE);
    aic_unmask_irq(fl_i2a_vec);
}

bool dcp_flip_irq_event(u32 event, bool *raise)
{
    *raise = false;
    if (!dcp_flip_irq_armed() || !aic || dcpf_aic_event_vector(event, aic->max_irq) != fl_i2a_vec)
        return false;
    __atomic_store_n(&fl_irq_parked, true, __ATOMIC_RELEASE); /* the IACK read masked it */
    __atomic_fetch_add(&fl_irq_takes, 1, __ATOMIC_RELAXED);
    if (!spin_trylock(&flip_lock)) {
        __atomic_fetch_add(&fl_irq_busy, 1, __ATOMIC_RELAXED);
#ifdef OB_DCP_FLIP_FAST
        __atomic_fetch_add(&fl_parked_n, 1, __ATOMIC_RELAXED);
#endif
        return true; /* the vCPU inside the service polls and rearms */
    }
    FLIP_HOLD_BEGIN();
    if (dcpf_storm_take(&fl_storm, flip_now_us())) {
        __atomic_store_n(&fl_irq_armed, false, __ATOMIC_RELEASE); /* stays masked for the boot */
        fl.dcpirq = false;
    } else {
#ifdef OB_DCP_FLIP_FAST
        dcpf_meas_take(&fl_meas, 1, 0);
        for (u32 n = 0; n < 4 && (n == 0 || asc_can_recv(z.asc)); n++)
            flip_poll_src(DCPF_SRC_IRQ);
#else
        flip_poll_src(DCPF_SRC_IRQ); /* one round, as a tick's: at most one command leaves per hold of flip_lock (R-D7) */
#endif
        flip_irq_rearm();
    }
    *raise = dcpf_take_raise(&fl);
    FLIP_HOLD_END();
    spin_unlock(&flip_lock);
    return true;
}
#else
#define flip_irq_arm() ((void)0)
#define flip_irq_rearm() ((void)0)
#endif

static s64 flip_swap(const u64 a[5], u64 out[6])
{
    struct dcpf_layer l;
    enum dcpf_act act;
    u32 seq;
    u8 slot;
    int rc = dcpf_swap_decode(&fl, a[0], a[1], a[2], a[3], a[4], &l, &slot);

    if (rc)
        return rc;
    rc = dcpf_submit(&fl, &l, slot, flip_now_us(), &seq, &act);
    if (rc)
        return rc;
    fl_sub_ticks_cur = get_ticks();
#ifdef OB_DCP_FLIP_FAST
    dcpf_meas_submit(&fl_meas, &fl);
#endif
#ifdef OB_DCP_FLIP_FAST
    if (dcpf_piped(&fl)) {
        flip_pipe_post(); /* begin, set_layer and end now, back to back (2B.2) */
        out[0] = seq;
        return DCPF_OK;
    }
#endif
    fl_pend = act;
    flip_try_post();
    out[0] = seq;
    return DCPF_OK;
}

s64 dcp_flip_hvc(u64 op, const u64 a[5], u64 out[6], bool (*guest_ram)(u64 pa, u64 size), bool *raise)
{
    bool live;
    s64 rc;

    for (u32 i = 0; i < 6; i++)
        out[i] = 0;
    *raise = false;
#ifdef OB_PANEL_BRIGHTNESS
    if (op > DCPF_OP_TIMES && op != DCPF_OP_BRIGHTNESS)
#else
    if (op > DCPF_OP_TIMES)
#endif
        return DCPF_E_INVALID;
    spin_lock(&flip_lock);
    FLIP_HOLD_BEGIN();
    live = flip_session_live();
    if (live && !fl_open) {
        dcpf_init(&fl, res.fb_iova, z.width, z.height, z.stride);
        fl.hz = z_mode_hz;
#ifdef OB_PANEL_BRIGHTNESS
        fl.bl = true;
#endif
        (void)dcpf_set_gate(&fl, dcpf_period_us(z_mode_hz)); /* 077: one refresh period from each commit (DISPLAY.md 10.16) */
        dcpf_set_wait(&fl, DCPF_WAIT_DEFAULT, false);         /* 079: the op 0x13 measure (DCP_FLIP_WAIT=1) */
#ifdef OB_DCP_FLIP_FAST
        dcpf_set_fast(&fl, true);
#ifdef DCP_SWAP_TS
        fl.ts_on = true; /* 080: op 0x11 ts1 in every pipelined swap (DISPLAY.md 16) */
        fl.ts_val = DCPF_TS1_VALUE;
#endif
#endif
        flip_irq_arm();
        fl_open = true;
    }
    if (op == DCPF_OP_PROBE) {
        if (fl_open)
            dcpf_probe(&fl, live, out);
        else
            out[1] = DCPF_SLOTS, out[2] = DCPF_INTID, out[5] = DCPF_VERSION; /* caps 0: no session */
#ifdef OB_DCPX
        out[0] |= DCPF_CAP_DISPLAYS; /* the display index in x1 is understood (dcpx_svc_core.h), live or not; the v1 answer is otherwise untouched */
#endif
        FLIP_HOLD_END();
        spin_unlock(&flip_lock);
        return DCPF_OK;
    }
    if (!fl_open) {
        FLIP_HOLD_END();
        spin_unlock(&flip_lock);
        return DCPF_E_NO_SESSION;
    }
    flip_poll_src(DCPF_SRC_HVC);
    switch (op) {
        case DCPF_OP_MAP:
            rc = flip_map(a[0], a[1], a[2], guest_ram, out);
            break;
        case DCPF_OP_UNMAP:
            rc = flip_unmap(a[0]);
            break;
        case DCPF_OP_SWAP:
            rc = flip_swap(a, out);
            break;
        case DCPF_OP_STATUS:
            dcpf_status(&fl, a[0], out);
            rc = DCPF_OK;
            break;
        case DCPF_OP_IRQ:
            if (a[0] > 1) {
                rc = DCPF_E_INVALID;
                break;
            }
            fl.irq_on = a[0];
            rc = DCPF_OK;
            break;
        case DCPF_OP_GATE:
            rc = dcpf_set_gate(&fl, a[0] == DCPF_GATE_DEFAULT ? dcpf_period_us(z_mode_hz) : a[0] > DCPF_GATE_MAX_US ? DCPF_GATE_MAX_US + 1u : (u32)a[0]);
            if (rc == DCPF_OK) {
                dcpf_set_gate_sub(&fl, (a[1] & 1u) != 0); /* 079: x3 bit 0, the anchor */
                dcpf_set_wait(&fl, DCPF_WAIT_DEFAULT, (a[1] & 2u) != 0); /* 079: x3 bit 1, the gone gate */
            }
            out[0] = fl.gate_us | ((u64)fl.gate_sub << 32) | ((u64)fl.gone_gate << 33);
            break;
        case DCPF_OP_TIMES: /* 079 */
            out[0] = get_ticks();
            out[1] = mrs(CNTVOFF_EL2);
            out[2] = fl_commit_tag;
            out[3] = fl_commit_rx;
            out[4] = fl_sub_ticks;
            out[5] = (mrs(CNTFRQ_EL0) & 0xffffffffull) | ((u64)fl.seq_commit << 32);
            rc = DCPF_OK;
            break;
#ifdef OB_PANEL_BRIGHTNESS
        case DCPF_OP_BRIGHTNESS: /* noted here, sent by the tick */
            rc = fl.st == DCPF_ST_DEAD ? DCPF_E_NO_SESSION : dcpf_bl_call(&fl_bl, a[0], a[1], out);
            break;
#endif
        default:
            rc = DCPF_E_INVALID;
            break;
    }
    flip_irq_rearm();
    *raise = dcpf_take_raise(&fl);
    FLIP_HOLD_END();
    spin_unlock(&flip_lock);
    return rc;
}

/* the console's names of BAD_* */
static const char *bad_name(u8 why)
{
    static const char *const n[] = {"none", "tx", "bufreq", "ring", "proto", "rx-ptr", "rx-magic", "rx-wrap", "rx-size"};

    return why < sizeof n / sizeof n[0] ? n[why] : "?";
}

/* The cause lines (DISPLAY.md 10.12), built under flip_lock by the tick and written after it: the service's death, each resync and
 * each refused swap, every one with its step and code. They never wait for the console (a busy console drops the line; the cause
 * stays in STATUS x3: last_err in bits 8..39, the BAD_* reason in 40..47). */
static bool fl_dead_noted;
static u32 fl_fail_noted;

static int flip_note_dead(char *b, u32 cap)
{
    u32 e = fl.last_err;

    return snprintf(b, cap,
                    "dcp_flip: DEAD err 0x%08x (phase %u step %u code 0x%04x) why %s line %u a 0x%x b 0x%x crashed %u, seq sub %u done %u, "
                    "ok %u fail %u recovered %u resyncs %u",
                    e, e >> 28, (e >> 24) & 0xf, e & 0xffff, bad_name(z.why), z.why_line, z.why_a, z.why_b, (u32)z.crashed,
                    fl.seq_submitted, fl.seq_done, fl.n_ok, fl.n_fail, fl.n_recovered, fl_resyncs);
}

static int flip_note_resync(char *b, u32 cap)
{
    u32 e = fl_rs_last.err;

    return snprintf(b, cap,
                    "dcp_flip: resync %u at %llu us: %s (line %u a 0x%x b 0x%x), RX entries dropped, swap %u -> phase %u step %u (err 0x%08x)",
                    fl_resyncs, (unsigned long long)fl_rs_last.t_us, fl_rs_last.why ? bad_name(fl_rs_last.why) : "reply timeout",
                    fl_rs_last.line, fl_rs_last.a, fl_rs_last.b, fl_rs_last.seq, (u32)fl.phase, (u32)fl.step, e);
}

static int flip_note_fail(char *b, u32 cap)
{
    u32 e = fl.last_err;

    return snprintf(b, cap, "dcp_flip: refused swap %u: err 0x%08x (phase %u step %u retcode low 0x%04x), fail %u recovered %u",
                    fl.seq_submitted, e, e >> 28, (e >> 24) & 0xf, e & 0xffff, fl.n_fail, fl.n_recovered);
}

/* under flip_lock: the cause lines due now, into lines[] (each NUL terminated); returns how many */
static u32 flip_notes(char lines[3][256])
{
    u32 k = 0;

    if (fl_resyncs != fl_rs_noted) {
        fl_rs_noted = fl_resyncs;
        if (flip_note_resync(lines[k], 256) > 0)
            k++;
    }
    if (fl.n_fail != fl_fail_noted) {
        fl_fail_noted = fl.n_fail;
        if (flip_note_fail(lines[k], 256) > 0)
            k++;
    }
    if (fl.st == DCPF_ST_DEAD && !fl_dead_noted) {
        fl_dead_noted = true;
        if (flip_note_dead(lines[k], 256) > 0)
            k++;
    }
    return k;
}

#ifdef OB_PANEL_BRIGHTNESS
/* under flip_lock: one console line per settled value (a read back, a refusal or the end), so a drag of the slider prints once per read back */
static bool bl_note(char *b, u32 cap)
{
    static u32 seen_read, seen_ref, seen_lost, seen_done;

    if (fl_bl.read == seen_read && fl_bl.n_refused == seen_ref && fl_bl.n_lost == seen_lost && (fl_bl.done == seen_done || fl_bl.want || fl_bl.out))
        return false;
    seen_read = fl_bl.read;
    seen_ref = fl_bl.n_refused;
    seen_lost = fl_bl.n_lost;
    seen_done = fl_bl.done;
    return snprintf(b, cap, "dcp_flip: brightness accepted %u, dcp property %u (1/100 nit), retcode 0x%x, sent %u refused %u lost %u", fl_bl.done, fl_bl.read,
                    fl_bl.rc, fl_bl.n_sent, fl_bl.n_refused, fl_bl.n_lost) > 0;
}
#endif

static void flip_line_out(char *line, u32 cap)
{
    u32 n = (u32)strlen(line);

    if (!n || cap < 2)
        return;
    if (n + 1 >= cap)
        n = cap - 2; /* snprintf cut it: the cut line still goes out */
    line[n] = '\n';
    if (iodev_console_trylock()) {
        lifeline_log_write(line, (size_t)n + 1);
        iodev_console_unlock();
    }
}

#ifdef OB_DCP_FLIP_FAST
/* one measure line per tick at most, written outside flip_lock: a swap's record (the first DCPF_MEAS_LINES swaps) or, every 5 s
 * while swaps go on, the summary. A busy console drops the line (the record is gone; the summary comes again). */
static void flip_meas_line(const struct dcpf_swap_rec *r, bool have_rec, bool sum, const struct dcpf_meas *m, const struct dcpf *f, bool armed)
{
    char line[512];
    int n = have_rec ? dcpf_meas_fmt(line, sizeof line - 1, r) : sum ? dcpf_meas_sum_fmt(line, sizeof line - 1, m, f, armed) : -1;

    if (n <= 0 || n >= (int)sizeof line - 1)
        return;
    line[n] = '\n';
    if (iodev_console_trylock()) {
        lifeline_log_write(line, (size_t)n + 1);
        iodev_console_unlock();
    }
}
#endif

bool dcp_flip_tick(void)
{
    bool raise = false;
    char notes[3][256];
    u32 nn;
#ifdef OB_PANEL_BRIGHTNESS
    char bll[200];
    bool blm;
#endif
#ifdef OB_DCP_FLIP_FAST
    static struct dcpf_meas m_copy;
    static struct dcpf f_copy;
    static struct dcpf_clk c_copy;
    static struct dcpf t_copy;
    struct dcpf_swap_rec r;
    bool have_rec, sum = false, armed = false, tsl = false;
    u64 now_ms;
#endif

    if (!__atomic_load_n(&fl_open, __ATOMIC_RELAXED) || !spin_trylock(&flip_lock))
        return false;
    FLIP_HOLD_BEGIN();
    if (fl.st != DCPF_ST_DEAD || asc_can_recv(z.asc))
        flip_poll_src(DCPF_SRC_TICK);
#ifdef OB_PANEL_BRIGHTNESS
    if (!z.bad && !z.crashed)
        bl_post(flip_now_us());
    blm = bl_note(bll, sizeof bll);
#endif
    flip_irq_rearm();
    raise = dcpf_take_raise(&fl);
    nn = flip_notes(notes);
#ifdef OB_DCP_FLIP_FAST
    have_rec = dcpf_meas_pop(&fl_meas, &r);
    now_ms = flip_now_us() / 1000;
    if (!have_rec && fl_meas.n != fl_sum_n && now_ms >= fl_sum_ms) {
        sum = true; /* the copies are static: only the flip_lock holder writes them */
        m_copy = fl_meas;
        f_copy = fl;
        c_copy = fl_clk;
        fl_sum_n = fl_meas.n;
        fl_sum_ms = now_ms + 5000;
#ifdef DCPF_IRQ_PATH
        armed = dcp_flip_irq_armed();
#endif
    }
    /* 080: once per second while swaps go on: the swap timestamps sent and the gone-to-gone window (then cleared) */
    if ((fl.ts_on || fl.wait_on) && now_ms >= fl_ts_ms && (fl.gg_n || fl.gg_idle || fl.n_ts_sent != fl_ts_sent_seen)) {
        tsl = true;
        t_copy = fl;
        dcpf_gg_reset(&fl);
        fl_ts_sent_seen = fl.n_ts_sent;
        fl_ts_ms = now_ms + 1000;
    }
#endif
    FLIP_HOLD_END();
    spin_unlock(&flip_lock);
    for (u32 i = 0; i < nn; i++)
        flip_line_out(notes[i], sizeof notes[i]);
#ifdef OB_PANEL_BRIGHTNESS
    if (blm)
        flip_line_out(bll, sizeof bll);
#endif
#ifdef OB_DCP_FLIP_FAST
    if (have_rec || sum)
        flip_meas_line(&r, have_rec, sum, &m_copy, &f_copy, armed);
    if (sum) { /* 079: the DCP's stamps of the commits against our counter, and its queue (op 0x13), with the summary */
        char line[384];
        int n = dcpf_wait_fmt(line, sizeof line - 1, &f_copy);

        if (n > 0 && n < (int)sizeof line - 1) {
            line[n] = '\n';
            if (iodev_console_trylock()) {
                lifeline_log_write(line, (size_t)n + 1);
                iodev_console_unlock();
            }
        }
        n = dcpf_clk_fmt(line, sizeof line - 1, &c_copy, mrs(CNTFRQ_EL0));

        if (n > 0 && n < (int)sizeof line - 1) {
            line[n] = '\n';
            if (iodev_console_trylock()) {
                lifeline_log_write(line, (size_t)n + 1);
                iodev_console_unlock();
            }
        }
    }
    if (tsl) {
        char line[384];
        int n = dcpf_ts_fmt(line, sizeof line - 1, &t_copy);

        if (n > 0 && n < (int)sizeof line - 1) {
            line[n] = '\n';
            if (iodev_console_trylock()) {
                lifeline_log_write(line, (size_t)n + 1);
                iodev_console_unlock();
            }
        }
    }
#endif
    return raise;
}
#endif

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
