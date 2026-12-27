/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * dcpx.c: the dcpext0 session of the TB_DP_VIDEO monitor (see dcpx.h). Ported from dcp_zc.c (HW-proven on the internal panel) with:
 *  - the instance: /arm-io/dcpext0, /arm-io/dart-dcpext0 (SID of the child named mapper-dcpext0), /arm-io/dart-dispext0 SID 0;
 *  - every MMIO access through struct dcpx_io (the allow-list accessors of tbmon_dp.c); the mailbox is driven here, not by asc.c;
 *  - several AFK endpoints (0x23 disp0-service, the port service's endpoint, optional 0x24), each with its own buffer and rings;
 *  - the responder of the DCP -> AP port calls (decode, the caller's handler, the reply), and the AP -> DCP port service calls;
 *  - the DCP syslog decoded (bounded, "[DCPEXT0]" lines) and handed to the caller (the link stage waits for its training line);
 *  - the map bound: a leaf only inside the pool's buffer area or the framebuffer the mode stage names (plan 2.5);
 *  - the DARTs are iBoot's, locked (amendment 2026-12-06): registers read, tables walked and filled in empty slots only, TLB flushed.
 */

#include <stdarg.h>
#include "dcpx/dcpx_sess.h"
#include "dcpx/dcpx_leaf.h"
#include "adt.h"
#include "dcp/parser.h"
#include "dcp_zc_dart.h"
#include "dcp_zc_proto.h"
#include "heap_holes.h"
#include "malloc.h"
#include "memory.h"
#include "string.h"
#include "types.h"
#include "utils.h"
#include "vsprintf.h"
#include "xnuboot.h"

#define DCPX_PATH      (s->p_asc)
#define DCP_DART_PATH  (s->p_dcp_dart)
#define DISP_DART_PATH (s->p_disp_dart)
#define MAPPER_NAME    (s->p_mapper)
/* the instance's ADT reg[0] values and the DART compatible come from the SoC caller (struct dcpx_io); a different ADT value refuses */
#define ASC_REG0       (s->z.io->asc_reg0)
#define DART_DCP_BASE  (s->z.io->dart_dcp)
#define DART_DISP_BASE (s->z.io->dart_disp)

#define BUDGET_MS  15000
#define T_HELLO    2000
#define T_BOOT     3000
#define T_BUFREQ   500
#define T_RING     2000
#define T_ANNOUNCE 3000
#define T_CMD      2000
#define T_TXCONS   500
#define T_SETTLE   1000
#define T_START_EP 100
#define US_A2I     20000

enum { R_TIMEOUT = 1, R_BUDGET, R_TX, R_BAD, R_CRASH, R_POOL, R_ARGS, R_DART, R_IO, R_STOP, R_ECHO, R_BUSY };
_Static_assert(R_BUSY == DCPX_R_BUSY, "DCPX_R_BUSY of dcpx.h");

/* asc.c's offsets, from reg[0] */
#define ASC_CPU_CONTROL 0x44
#define ASC_CPU_RUN     0x10
#define MB_A2I_CTL      0x8110
#define MB_I2A_CTL      0x8114
#define MB_A2I_SEND0    0x8800
#define MB_A2I_SEND1    0x8808
#define MB_I2A_RECV0    0x8830
#define MB_I2A_RECV1    0x8838
#define MB_FULL         BIT(16)
#define MB_EMPTY        BIT(17)

/* dart.c's offsets of this DART model */
#define DT_PROTECT   0x200
#define DT_ENABLE    0xc00
#define DT_TCR       0x1000
#define DT_TTBR      0x1400
#define DT_TTBR_V    BIT(0)
#define DT_TTBR_A    GENMASK(29, 2)
#define DT_TCR_3LVL  BIT(3)
#define DT_TLB_CMD   0x80
#define DT_TLB_BUSY  BIT(31)
#define DT_TLB_START 0x98 /* T8110 v2.2+ range invalidate: first page << 2 */
#define DT_TLB_END   0xa0 /* last page (inclusive) << 2 */
#define DART_FLUSH_US   1000
#define ERR_DCP         0x85c0 /* plan row 30 */
#define ERR_DISP        0x8000 /* plan row 37 */
#define ERR_WORDS       16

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
#define SYSLOG_INIT     8
#define SYSLOG_INIT_ESZ GENMASK(39, 24)
#define SYSLOG_INIT_CNT GENMASK(15, 0)
#define SYSLOG_IDX      GENMASK(7, 0)
#define EP_MGMT         0
#define EP_CRASHLOG     1
#define EP_SYSLOG       2
#define EP_DEBUG        3
#define EP_IOREPORT     4
#define EP_OSLOG        8
#define EP_IBOOT        0x23
#define EP_CTRL         0x24
#define EP_PORT         0x2c /* INFERRED (plan U3); the port service is found by its announce */
#ifdef OB_DCPX_EDID
#define EP_EDID         0x2a /* DCPEXT0Endpoint11 = 0x1f + 11, INFERRED (EDID-FROM-DCP.md 1) */
#endif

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
#define QE_MAGIC        0x20504f49u
#define RB_ALIGN_RX     64

#define PG            SZ_16K
#define POOL_SIZE     DCPX_POOL_SIZE
#define POOL_ALIGN    DCPX_POOL_ALIGN
#define POOL_PAGES    (POOL_SIZE / PG)
#define BUF_PAGES     192
#define POOL_IOVA_LO  0x1000b000000ull /* dcp_zc's window; a walk proves it free in dart-dcpext0 */
#define POOL_IOVA_HI  0x1000e000000ull
#define FB_IOVA_LO    0x10010000000ull
#define FB_IOVA_HI    0x10020000000ull
#define FB_IOVA_ALIGN (2048ull * PG)
#define FB_MAX_PAGES  4096 /* 64 MiB: 5120x2880x4 = 56.25 MiB; our own limit, dcp_zc's is not ours to raise */
#define CMD_MAX       0x140
#define PAY_MAX       0x100
#define RETCODE_INIT  0xe0000001u
#define PTE_PA(e)     (((e) & 0xfffffffc00ull) << 4)
#define SYSLOG_PRINT_MAX 400


/* the loud sink: the caller's line function, else the console. Reached only through z.log. */
static void log_console(struct dcpx_sess *s, const char *line)
{
    if (s->z.io && s->z.io->line)
        s->z.io->line(line);
    else
        printf("%s\n", line);
}

static void __attribute__((format(printf, 2, 3))) L(struct dcpx_sess *s, const char *fmt, ...)
{
    char b[200];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (s->z.nowait || !s->z.log)
        dcpx_lring_put(&s->z.lring, b); /* quiet: the ring and its counter */
    else
        s->z.log(s, b);
}

static bool tx_wait(struct dcpx_sess *s, u32 ep, u64 msg);
static void announce_parse(struct dcpx_sess *s, const u8 *d, u32 size, char *en, u32 enl, char *ec, u32 ecl, s64 *unit);

/* z starts from zero for a probe or an attach; the loud sink is bound here, the only place that names log_console */
static void z_reset(struct dcpx_sess *s, const struct dcpx_io *io)
{
    memset(&s->z, 0, sizeof s->z);
    s->z.io = io;
    s->z.log = log_console;
    s->z.tx_wait = tx_wait;
    s->z.announce_parse = announce_parse;
}

static u64 ms_now(struct dcpx_sess *s)
{
    return ticks_to_usecs(get_ticks() - s->z.t0) / 1000;
}

static void budget(struct dcpx_sess *s, u32 ms)
{
    s->z.t0 = get_ticks();
    s->z.budget_end = timeout_calculate((u64)ms * 1000);
}

static bool over_budget(struct dcpx_sess *s)
{
    return timeout_expired(s->z.budget_end);
}

static void set_bad(struct dcpx_sess *s, const char *why)
{
    if (!s->z.bad) {
        s->z.bad_why = why;
        L(s, "TBMON dpx: session error: %s", why);
    }
    s->z.bad = true;
}

/* ---- MMIO through the caller's accessors ---- */

static u32 r32(struct dcpx_sess *s, u64 pa)
{
    u32 v = ~0u;

    if (s->z.ioerr || s->z.io->rd32(pa, &v)) {
        s->z.ioerr = true;
        set_bad(s, "mmio");
        return ~0u;
    }
    return v;
}

static void w32(struct dcpx_sess *s, u64 pa, u32 v)
{
    if (s->z.ioerr || s->z.io->wr32(pa, v)) {
        s->z.ioerr = true;
        set_bad(s, "mmio");
    }
}

static u64 r64(struct dcpx_sess *s, u64 pa)
{
    u64 v = ~0ull;

    if (s->z.ioerr || s->z.io->rd64(pa, &v)) {
        s->z.ioerr = true;
        set_bad(s, "mmio");
        return ~0ull;
    }
    return v;
}

static void w64(struct dcpx_sess *s, u64 pa, u64 v)
{
    if (s->z.ioerr || s->z.io->wr64(pa, v)) {
        s->z.ioerr = true;
        set_bad(s, "mmio");
    }
}

/* ---- DRAM (dcp_zc.c) ---- */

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

/* read-only diagnostic of s1_ok: why a PA is refused (range / the AT result) */
static u64 s1_why(u64 pa, u64 *par_out)
{
    u64 ram = ALIGN_DOWN(cur_boot_args.phys_base, BIT(32)), saved;

    if (pa < ram || pa >= ram + mem_size_actual) {
        *par_out = ram;
        return 1; /* outside [ram, ram + mem_size_actual): par_out = ram base */
    }
    saved = mrs(PAR_EL1);
    __asm__ volatile("at s1e2r, %0" ::"r"(pa));
    sysop("isb");
    *par_out = mrs(PAR_EL1);
    msr(PAR_EL1, saved);
    return 2; /* the AT result */
}

static void cline(const void *p, size_t n)
{
    u64 a = ALIGN_DOWN((u64)p, 64), e = ALIGN_UP((u64)p + n, 64);

    dc_civac_range((void *)a, e - a);
}

static u32 m32(const u8 *p)
{
    cline(p, 4);
    return *(volatile const u32 *)p;
}

static void mw32(u8 *p, u32 v)
{
    *(volatile u32 *)p = v;
    cline(p, 4);
}

/* ---- the DART tables (dcp_zc.c), with the map bound ---- */

static u64 pt_rd(void *ctx, u64 pa)
{
    (void)ctx;
    if (!s1_ok(pa, false))
        return ~0ull;
    return *(volatile u64 *)pa;
}

static void pt_wr(void *ctx, u64 pa, u64 v)
{
    struct dcpx_sess *s = ctx;

    if (!s1_ok(pa, true)) {
        s->z.pt_err = true;
        return;
    }
    *(volatile u64 *)pa = v;
    cline((void *)pa, 8);
}

static u64 pt_alloc(void *ctx)
{
    struct dcpx_sess *s = ctx;
    u64 pa;

    if (BUF_PAGES + s->z.tbl_used >= POOL_PAGES)
        return 0;
    pa = s->z.pool + (BUF_PAGES + s->z.tbl_used++) * PG;
    memset((void *)pa, 0, PG);
    dc_civac_range((void *)pa, PG);
    s->info.tables = (u32)s->z.tbl_used;
    return pa;
}

/* the DART table accessors work on the session that is passed as ctx */
#define OPS(s) (&(const struct dcpzc_pt_ops){pt_rd, pt_wr, pt_alloc, (s)})

static bool dart_flush(struct dcpx_sess *s, const struct dart *d)
{
    u64 reg = d->base + DT_TLB_CMD, end;

    end = timeout_calculate(DART_FLUSH_US);
    while (r32(s, reg) & DT_TLB_BUSY)
        if (s->z.ioerr || timeout_expired(end))
            return false;
    sysop("dsb sy");
    dma_wmb();
    dcpx_e1_note(s, 1, d == &s->z.disp, dcpx_dart_flush_word(d->sid));
    w32(s, reg, dcpx_dart_flush_word(d->sid));
    end = timeout_calculate(DART_FLUSH_US);
    while (r32(s, reg) & DT_TLB_BUSY)
        if (s->z.ioerr || timeout_expired(end))
            return false;
    return !s->z.ioerr;
}

static void err_words(struct dcpx_sess *s, u64 a, u32 *w)
{
    for (u32 i = 0; i < ERR_WORDS; i++)
        w[i] = r32(s, a + 4 * i);
}

static u32 err_diff(const u32 *a, const u32 *b)
{
    u32 n = 0;

    for (u32 i = 0; i < ERR_WORDS; i++)
        n += a[i] != b[i];
    return n;
}

/* leaves for pages at iova -> pa (inside the pool's buffer area, the framebuffer or an admitted slot range only), flush, every leaf read back, the error
 * words of the DART unchanged */
static bool dart_map(struct dcpx_sess *s, const struct dart *d, u64 iova, u64 pa, u32 pages, bool uncachable, u64 errreg, const char **why)
{
    u32 e0[ERR_WORDS], e1[ERR_WORDS];
    u64 pte;

    *why = "bound";
    if (!dcpx_map_allowed_slots(pa, (u64)pages * PG, s->z.pool, (u64)BUF_PAGES * PG, s->z.fb, s->z.fb_len, s->z.slot_rng, s->z.slot_n))
        return false;
    err_words(s, errreg, e0);
    s->z.latched = true; /* from the first leaf on, no guest may launch in this boot */
    s->z.pt_err = false;
    *why = "walk";
    if (dcpzc_map_range(OPS(s), d->l0, iova, pa, pages, uncachable, NULL))
        return false;
    *why = "s1-write";
    if (s->z.pt_err)
        return false;
    sysop("dsb sy");
    *why = "flush";
    if (!dart_flush(s, d))
        return false;
    *why = "readback";
    for (u32 i = 0; i < pages; i++)
        if (dcpzc_lookup(OPS(s), d->l0, iova + (u64)i * PG, &pte) || pte != dcpzc_leaf(pa + (u64)i * PG, uncachable))
            return false;
    err_words(s, errreg, e1);
    *why = "dart-error";
    if (err_diff(e0, e1)) {
        L(s, "TBMON dpx: dart 0x%lx error words changed after the map: [0]=0x%08x->0x%08x [1]=0x%08x->0x%08x", d->base, e0[0], e1[0],
          e0[1], e1[1]);
        return false;
    }
    *why = "";
    return !s->z.ioerr;
}

static u64 pick_iova(struct dcpx_sess *s, const struct dart *const *darts, u32 nd, u64 lo, u64 hi, u64 step, u32 pages)
{
    for (u64 base = lo; base + (u64)pages * PG <= hi;) {
        u64 next = base + step;
        bool free = true;

        for (u32 k = 0; k < nd && free; k++)
            for (u32 i = 0; i < pages && free; i++) {
                u64 pte;
                int rc = dcpzc_lookup(OPS(s), darts[k]->l0, base + (u64)i * PG, &pte);

                if (rc < 0)
                    return 0;
                if (rc == 0) {
                    free = false;
                    if (step == PG)
                        next = base + (u64)(i + 1) * PG;
                }
            }
        if (free)
            return base;
        base = next;
    }
    return 0;
}

/* a DCP address through dart-dcpext0 (read-only walk of iBoot's table): its PA, 0 if unmapped or not readable DRAM */
static u64 dva_pa(struct dcpx_sess *s, u64 dva, bool write)
{
    u64 pte, pa;

    if (!s->z.dcp.l0 || dcpzc_lookup(OPS(s), s->z.dcp.l0, dva & ~(u64)(PG - 1), &pte))
        return 0;
    pa = PTE_PA(pte) + (dva & (PG - 1));
    return s1_ok(pa, write) ? pa : 0;
}

static bool dva_copy(struct dcpx_sess *s, u64 dva, u8 *buf, u32 n, bool to_dcp)
{
    while (n) {
        u32 chunk = PG - (u32)(dva & (PG - 1));
        u64 pa;

        if (chunk > n)
            chunk = n;
        pa = dva_pa(s, dva, to_dcp);
        if (!pa || !s1_ok(pa + chunk - 1, to_dcp))
            return false;
        cline((void *)pa, chunk);
        if (to_dcp) {
            memcpy((void *)pa, buf, chunk);
            cline((void *)pa, chunk);
        } else {
            memcpy(buf, (const void *)pa, chunk);
        }
        dva += chunk;
        buf += chunk;
        n -= chunk;
    }
    return true;
}

/* ---- ADT ---- */

static int reg_of(const char *path, int idx, u64 *base, u64 *size)
{
    int pathv[8];

    if (adt_path_offset_trace(adt, path, pathv) < 0)
        return -1;
    return adt_get_reg(adt, pathv, "reg", idx, base, size);
}

/* the SID of the child of dart-dcpext0 named mapper-dcpext0 (not the first child: mapper-dcpext0-exclave@18 exists too) */
static u32 mapper_sid(struct dcpx_sess *s)
{
    int node = adt_path_offset(adt, DCP_DART_PATH);
    u32 sid;

    if (node < 0)
        return ~0u;
    ADT_FOREACH_CHILD(adt, node)
    {
        const char *name = adt_get_name(adt, node);

        if (name && !strcmp(name, MAPPER_NAME) && ADT_GETPROP(adt, node, "reg", &sid) >= 0)
            return sid;
    }
    return ~0u;
}

static bool dart_setup(struct dcpx_sess *s, struct dart *d, const char *path, u64 want_base, u32 sid, bool print)
{
    u64 size;
    int node = adt_path_offset(adt, path);
    u32 tcr, ttbr, en, prot;

    if (sid >= 256 || node < 0 || !s->z.io->dart_compat || !adt_is_compatible(adt, node, s->z.io->dart_compat) ||
        reg_of(path, 0, &d->base, &size) < 0) {
        L(s, "TBMON dpx: %s: no ADT node / reg / sid %u", path, sid);
        return false;
    }
    if (d->base != want_base) {
        L(s, "TBMON dpx: %s reg[0] 0x%lx != table row 0x%lx: refused", path, d->base, want_base);
        return false;
    }
    tcr = r32(s, d->base + DT_TCR + 4 * sid);
    ttbr = r32(s, d->base + DT_TTBR + 4 * sid);
    en = r32(s, d->base + DT_ENABLE);
    prot = r32(s, d->base + DT_PROTECT);
    if (print)
        L(s, "TBMON dpx: %s sid %u tcr 0x%08x ttbr 0x%08x en 0x%08x protect 0x%08x (%s)", path, sid, tcr, ttbr, en, prot,
          prot & 1 ? "locked by iBoot: tables only" : "not locked");
    if (s->z.ioerr || !(tcr & DT_TCR_3LVL) || !(ttbr & DT_TTBR_V))
        return false;
    d->sid = sid;
    d->l0 = FIELD_GET(DT_TTBR_A, ttbr) << 14;
    if (d == &s->z.dcp)
        s->info.protect_dcp = prot;
    else
        s->info.protect_disp = prot;
    return true;
}

static bool darts_setup(struct dcpx_sess *s, bool print)
{
    u32 sid = mapper_sid(s);

    if (sid == ~0u) {
        L(s, "TBMON dpx: no child %s under %s", MAPPER_NAME, DCP_DART_PATH);
        return false;
    }
    if (!dart_setup(s, &s->z.dcp, DCP_DART_PATH, DART_DCP_BASE, sid, print) || !dart_setup(s, &s->z.disp, DISP_DART_PATH, DART_DISP_BASE, 0, print))
        return false;
    s->info.dcp_sid = s->z.dcp.sid;
    s->info.disp_sid = s->z.disp.sid;
    s->info.dcp_l0 = s->z.dcp.l0;
    s->info.disp_l0 = s->z.disp.l0;
    return true;
}

int dcpx_probe(struct dcpx_sess *s, const struct dcpx_io *io)
{
    const struct dart *both[2] = {&s->z.dcp, &s->z.disp};
    u64 pool_iova, fb_iova;

    if (s->info.attach_rc != 1) { /* the session owns z now */
        L(s, "TBMON dpx: walk skipped (session ran: rc %d)", s->info.attach_rc);
        return 0;
    }
    z_reset(s, io);
    if (!darts_setup(s, true))
        return -1;
    pool_iova = pick_iova(s, both, 1, POOL_IOVA_LO, POOL_IOVA_HI, PG, BUF_PAGES);
    fb_iova = pick_iova(s, both, 2, FB_IOVA_LO, FB_IOVA_HI, FB_IOVA_ALIGN, 512);
    L(s, "TBMON dpx: walk dcp_l0=0x%lx disp_l0=0x%lx l0_readable=%u/%u pool_iova=0x%lx fb_iova=0x%lx", s->z.dcp.l0, s->z.disp.l0,
      s1_ok(s->z.dcp.l0, false), s1_ok(s->z.disp.l0, false), pool_iova, fb_iova);
    return s->z.ioerr ? -1 : 0;
}

/* ---- the mailbox ---- */

static bool mb_put(struct dcpx_sess *s, u32 ep, u64 msg)
{
    w64(s, s->z.asc + MB_A2I_SEND0, msg);
    w64(s, s->z.asc + MB_A2I_SEND1, ep);
    return !s->z.ioerr;
}

static bool a2i_full(struct dcpx_sess *s)
{
    return r32(s, s->z.asc + MB_A2I_CTL) & MB_FULL;
}

/* the waiting send of the loud modes: the A2I mailbox has room within 200 ms or the send fails */
static bool mb_send(struct dcpx_sess *s, u32 ep, u64 msg)
{
    u64 end = timeout_calculate(200000);

    while (a2i_full(s))
        if (s->z.ioerr || timeout_expired(end))
            return false;
    return mb_put(s, ep, msg);
}

static u64 now_us(void)
{
    return ticks_to_usecs(get_ticks());
}

/* the drain callback of the out slot: send one frame if the mailbox has room, never wait */
static bool txq_try(void *ctx, u32 ep, u64 msg)
{
    struct dcpx_sess *s = ctx;

    return !s->z.ioerr && !a2i_full(s) && mb_put(s, ep, msg);
}

static bool mb_recv(struct dcpx_sess *s, u32 *ep, u64 *msg)
{
    if (r32(s, s->z.asc + MB_I2A_CTL) & MB_EMPTY) /* a refused read returns ~0: "empty" */
        return false;
    *msg = r64(s, s->z.asc + MB_I2A_RECV0);
    *ep = (u32)r64(s, s->z.asc + MB_I2A_RECV1);
    return !s->z.ioerr;
}

static s64 a2i_wait(struct dcpx_sess *s, u32 max_us)
{
    u64 t = get_ticks(), end = timeout_calculate(max_us);

    for (;;) {
        if (r32(s, s->z.asc + MB_A2I_CTL) & MB_EMPTY)
            return s->z.ioerr ? -1 : (s64)ticks_to_usecs(get_ticks() - t);
        if (s->z.ioerr || timeout_expired(end))
            return -1;
    }
}

/* The waiting send of the loud modes: the queue is flushed first with the waiting send, then the frame. Reached only through z.tx_wait. */
static bool tx_wait(struct dcpx_sess *s, u32 ep, u64 msg)
{
    while (dcpx_txq_pending(&s->z.txq)) {
        const struct dcpx_txq_ent *e = &s->z.txq.q[s->z.txq.head];

        if (!mb_send(s, e->ep, e->msg))
            return false;
        s->z.txq.head = (s->z.txq.head + 1) % DCPX_TXQ_DEPTH;
        s->z.txq.n--;
    }
    return mb_send(s, ep, msg);
}

/* One frame to the DCP. No-wait mode: sent at once when nothing is queued ahead of it and the mailbox has room, else queued behind the
 * older frames (false only when the queue is full). Loud modes: tx_wait, through the pointer. */
static bool tx(struct dcpx_sess *s, u32 ep, u64 msg)
{
    if (s->z.nowait) {
        if (!dcpx_txq_pending(&s->z.txq) && txq_try(s, ep, msg))
            return true;
        return dcpx_txq_put(&s->z.txq, ep, msg, now_us());
    }
    return s->z.tx_wait(s, ep, msg);
}

/* the doorbell of endpoint ep's ring, write pointer w. No-wait mode: one that waits already takes the new pointer (dcpx_txq_bell) */
static bool tx_bell(struct dcpx_sess *s, u32 ep, u32 w)
{
    u64 msg = FIELD_PREP(RBEP_TYPE, RBEP_SEND) | FIELD_PREP(SEND_WPTR, w);

    if (s->z.nowait && dcpx_txq_pending(&s->z.txq))
        return dcpx_txq_bell(&s->z.txq, ep, msg, now_us());
    return tx(s, ep, msg);
}

static bool want_ep(struct dcpx_sess *s, u32 ep)
{
    return ep < 256 && (s->z.epmap[ep / 32] & BIT(ep % 32));
}

static bool boot_done(struct dcpx_sess *s)
{
    return s->z.ap_sent && s->z.ap_power == 0x20;
}

static struct afkep *ep_of(struct dcpx_sess *s, u32 ep)
{
    for (u32 i = 0; i < NEP; i++)
        if (s->z.e[i].used && s->z.e[i].ep == ep)
            return &s->z.e[i];
    return NULL;
}

/* ---- the pool ---- */

static u64 buf_alloc(struct dcpx_sess *s, u64 size, u64 *dva)
{
    u64 n = ALIGN_UP(size, PG), pa;

    if (!size || n > BUF_PAGES * PG - s->z.buf_used)
        return 0;
    pa = s->z.pool + s->z.buf_used;
    s->z.buf_used += n;
    *dva = s->z.pool_iova + (pa - s->z.pool);
    return pa;
}

/* ---- RTKit ---- */

/* returns the PA of a buffer of ours (0 for an IOP-supplied one); *dva = its DCP address, *len = its size */
static u64 buffer_request(struct dcpx_sess *s, u32 ep, u64 msg, u64 *dva_out, u64 *len_out)
{
    u64 t = get_ticks(), pages = FIELD_GET(BUF_SIZE, msg), addr = FIELD_GET(BUF_ADDR, msg), dva, pa;

    *dva_out = addr;
    *len_out = pages << 12;
    if (addr) {
        if (!tx(s, ep, FIELD_PREP(MGMT_TYPE, BUF_REQ) | (msg & BUF_ECHO_KEEP)))
            set_bad(s, "bufreq-tx");
        return 0;
    }
    pa = buf_alloc(s, pages << 12, &dva);
    if (!pa || !tx(s, ep, FIELD_PREP(MGMT_TYPE, BUF_REQ) | FIELD_PREP(BUF_SIZE, pages) | FIELD_PREP(BUF_ADDR, dva))) {
        set_bad(s, "bufreq");
        return 0;
    }
    if (ticks_to_usecs(get_ticks() - t) > T_BUFREQ * 1000ull)
        set_bad(s, "bufreq-slow");
    *dva_out = dva;
    return pa;
}

/* W3: n bytes of the DCP's crashlog buffer (the IOVA it named at boot) into out; false when none or not mapped */
bool dcpx_crashlog_read(struct dcpx_sess *s, u8 *out, u32 n, u32 off)
{
    if (!s->z.cr_dva || !s->z.cr_len || off >= s->z.cr_len)
        return false;
    if (n > s->z.cr_len - off)
        n = (u32)(s->z.cr_len - off);
    return dva_copy(s, s->z.cr_dva + off, out, n, false);
}

#ifdef OB_DCPX_LAB_E1
/* ---- OB_DCPX_LAB_E1 (LAB ONLY, read only): timestamps and the dart-dispext registers of experiment E1 (MYTHOS-DISPLAY-ALL.md section 9) ---- */
#define E1_NMI_TAG 0xe9cf83fbu /* the '<NMI' marker tag of the crashlog's marker table (report 2.5; the pairing of tag and value is INFERRED there) */

void dcpx_e1_note(struct dcpx_sess *s, u32 kind, u32 a, u32 b)
{
    struct dcpx_e1rec *r = &s->z.e1r[s->z.e1n++ & (DCPX_E1_N - 1)];

    r->t = get_ticks();
    r->kind = kind;
    r->a = a;
    r->b = b;
}

/* the dart-dispext words of U1 .. U5: +0x0..+0xc, TLB_CMD, the exception bitmap (0x40 bytes), the SID 0 and SID 16 error blocks (16 words each); reads only */
static void e1_regs(struct dcpx_sess *s, const char *why)
{
    static const u32 blk[3] = {0x4000, 0x8000, 0x8400};
    u64 b = s->z.disp.base;

    L(s, "TBMON dpx: E1 %s dart-disp id %08x %08x %08x %08x tlb_cmd %08x", why, r32(s, b), r32(s, b + 4), r32(s, b + 8), r32(s, b + 0xc), r32(s, b + DT_TLB_CMD));
    for (u32 k = 0; k < 3; k++)
        for (u32 h = 0; h < 2; h++) {
            u32 w[8], o = blk[k] + 32 * h;

            for (u32 i = 0; i < 8; i++)
                w[i] = r32(s, b + o + 4 * i);
            L(s, "TBMON dpx: E1 %s dart-disp +%04x %08x %08x %08x %08x %08x %08x %08x %08x", why, o, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
        }
}

/* ~1 s after the flip core opens: the same registers on a healthy boot (U4) */
void dcpx_e1_healthy_poll(struct dcpx_sess *s, bool core_open)
{
    u64 t = get_ticks();

    if (!core_open) {
        s->z.e1_open_t = 0;
        return;
    }
    if (!s->z.e1_open_t) {
        s->z.e1_open_t = t ? t : 1;
        s->z.e1_done = false;
        dcpx_e1_note(s, 5, 0, 0);
        return;
    }
    if (!s->z.e1_done && ticks_to_usecs(t - s->z.e1_open_t) >= 1000000) {
        s->z.e1_done = true;
        e1_regs(s, "healthy");
    }
}

/* the time of the '<NMI' marker in the crashlog's marker table (24-byte entries: pointer, tag, 64-bit value; offset 4608 in the f8 dump), as counter ticks. Which word
 * of the entry holds the value is INFERRED, so both candidates (the 8 bytes after the tag, and the 8 bytes aligned at +8 from it) are taken and a value is accepted only
 * when it lies within 60 s of the counter now (the crashlog time base is the 24 MHz system counter, report 2.5); else false and the caller prints the counter instead. */
static bool e1_nmi_time(struct dcpx_sess *s, u64 now, u64 *out)
{
    static u8 b[0x400]; /* only the crash path of one session at a time uses it */
    const u64 win = 60ull * 24000000ull;

    if (s->z.cr_pa) {
        if (4608 + sizeof b > s->z.cr_len)
            return false;
        cline((void *)((s->z.cr_pa + 4608) & ~63ull), sizeof b + 64);
        memcpy(b, (const void *)(s->z.cr_pa + 4608), sizeof b);
    } else if (!dcpx_crashlog_read(s, b, sizeof b, 4608)) {
        return false;
    }
    for (u32 i = 0; i + 20 <= sizeof b; i += 4) {
        u32 tag;

        memcpy(&tag, b + i, 4);
        if (tag != E1_NMI_TAG)
            continue;
        for (u32 c = 0; c < 2; c++) {
            u64 v;

            memcpy(&v, b + i + 4 + 4 * c, 8);
            if (v && (v > now ? v - now : now - v) < win) {
                *out = v;
                return true;
            }
        }
    }
    return false;
}

/* at the DCP crash: the last 32 records with the delta to the NMI time in us, then the registers */
static void e1_crash(struct dcpx_sess *s)
{
    static const char *const kn[] = {"?", "TLB", "JOB", "SWP", "SWD", "OPN"};
    u64 now = get_ticks(), base = now, nmi = 0;
    u32 n = s->z.e1n, first = n > 32 ? n - 32 : 0;
    bool have = e1_nmi_time(s, now, &nmi);

    if (have)
        base = nmi;
    L(s, "TBMON dpx: E1 crash ref %s %lu ticks (24 MHz); %u records, last %u, delta us to the ref", have ? "NMI" : "now (the crashlog time was not found)", (unsigned long)base, n, n - first);
    for (u32 i = first; i < n;) {
        char line[DCPX_LRING_LEN];
        u32 k = 0;

        for (u32 j = 0; j < 4 && i < n && k + 40 < sizeof line; j++, i++) {
            const struct dcpx_e1rec *r = &s->z.e1r[i & (DCPX_E1_N - 1)];
            u64 us = ticks_to_usecs(r->t >= base ? r->t - base : base - r->t);

            k += (u32)snprintf(line + k, sizeof line - k, " %s(%x,%x)%c%lu", r->kind < 6 ? kn[r->kind] : "?", r->a, r->b, r->t >= base ? '+' : '-', (unsigned long)us);
        }
        L(s, "TBMON dpx: E1%s", line);
    }
    e1_regs(s, "crash");
}
#endif

/* one DCP syslog line: entry idx of the buffer ({u32 hdr, u32 unk, char context[24], char msg[size]}) */
static void syslog_line(struct dcpx_sess *s, u64 msg)
{
    u32 idx = FIELD_GET(SYSLOG_IDX, msg), stride = s->z.sl_size + 32, k = 0;
    u8 ent[32 + 160];
    char line[176];
    u32 n = stride < sizeof ent ? stride : sizeof ent;

    if (!s->z.sl_size || !s->z.sl_dva || (u64)(idx + 1) * stride > s->z.sl_len)
        return;
    if (s->z.sl_pa) {
        u64 p = s->z.sl_pa + (u64)stride * idx;

        cline((void *)p, n);
        memcpy(ent, (const void *)p, n);
    } else if (!dva_copy(s, s->z.sl_dva + (u64)stride * idx, ent, n, false)) {
        return;
    }
    for (u32 i = 8; i < 32 && ent[i] && k < 24; i++)
        line[k++] = ent[i] >= 0x20 && ent[i] < 0x7f ? (char)ent[i] : '.';
    line[k++] = ':';
    line[k++] = ' ';
    for (u32 i = 32; i < n && ent[i] && k < sizeof line - 1; i++)
        if (ent[i] != '\n')
            line[k++] = ent[i] >= 0x20 && ent[i] < 0x7f ? (char)ent[i] : '.';
    line[k] = 0;
    s->info.syslog_lines++;
    if (s->z.h && s->z.h->syslog)
        s->z.h->syslog(s->z.h->ctx, line);
    if (s->z.nowait || !s->z.log) {
        /* quiet: a line equal to the newest ring line is a repeat and does not use up the cap (the per-frame SDP error would end the ring in seconds) */
        if (s->z.sl_printed < SYSLOG_PRINT_MAX) {
            char b[200];

            snprintf(b, sizeof b, "[DCPEXT0] %s", line);
            if (!dcpx_lring_put(&s->z.lring, b))
                s->z.sl_printed++;
        }
    } else if (s->z.sl_printed++ < SYSLOG_PRINT_MAX) {
        L(s, "[DCPEXT0] %s", line);
    }
}

static void afk_ring_init(struct dcpx_sess *s, struct afkep *E, struct ring *rb, u64 msg)
{
    u64 base = FIELD_GET(INITRB_OFFSET, msg) << AFK_SIZE_SHIFT, size = FIELD_GET(INITRB_SIZE, msg) << AFK_SIZE_SHIFT;
    u32 bufsz;

    if (!E->shm_dva || FIELD_GET(INITRB_TAG, msg) != E->tag || base + size > E->shm_sz || size <= DCPZC_RB_HDR) {
        set_bad(s, "ring-init");
        return;
    }
    rb->hdr = (u8 *)E->shm_pa + base;
    cline(rb->hdr, DCPZC_RB_HDR);
    bufsz = *(volatile u32 *)rb->hdr;
    if (bufsz >= size || size - bufsz != DCPZC_RB_HDR) {
        set_bad(s, "ring-hdr");
        return;
    }
    rb->buf = rb->hdr + DCPZC_RB_HDR;
    rb->bufsz = bufsz;
    rb->ready = true;
}

/* room for an entry of size bytes in the ring the AP writes */
static bool afk_room(const struct ring *rb, u32 size)
{
    u32 rptr, wptr, adv = dcpzc_tx_advance(size);

    if (!rb->ready)
        return false;
    rptr = m32(rb->hdr + DCPZC_RPTR);
    wptr = m32(rb->hdr + DCPZC_WPTR);
    return !(wptr >= rb->bufsz || rptr >= rb->bufsz || (wptr < rptr && adv >= rptr - wptr) ||
             (wptr >= rptr && !(adv < rb->bufsz - wptr || (adv == rb->bufsz - wptr && rptr != 0)) && adv >= rptr));
}

static bool afk_tx(struct dcpx_sess *s, struct afkep *E, const void *data, u32 size)
{
    struct ring *rb = &E->tx;
    u32 wptr, w, hdr[4] = {QE_MAGIC, size, 0, 0};
    u8 *qe;

    if (!afk_room(rb, size))
        return false;
    wptr = m32(rb->hdr + DCPZC_WPTR);
    qe = rb->buf + wptr;
    w = wptr + sizeof hdr;
    if (size > rb->bufsz - w) {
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
    mw32(rb->hdr + DCPZC_WPTR, w);
    dma_wmb();
    return tx_bell(s, E->ep, w);
}

static void hexline(struct dcpx_sess *s, const char *tag, const u8 *p, u32 n)
{
    char b[3 * 32 + 1];

    for (u32 off = 0; off < n; off += 32) {
        u32 k = 0;

        for (u32 i = off; i < n && i < off + 32; i++)
            k += (u32)snprintf(b + k, sizeof b - k, "%02x ", p[i]);
        L(s, "TBMON dpx: %s +%02x: %s", tag, off, b);
    }
}

/* The epic service name and class of an announce, copied into the caller's buffers. The parser allocates (calloc / free), so this runs only
 * in the loud modes (before the launch), through z.announce_parse: the no-wait service never touches the heap. */
static void announce_parse(struct dcpx_sess *s, const u8 *d, u32 size, char *en, u32 enl, char *ec, u32 ecl, s64 *unit)
{
    struct dcp_parse_ctx ctx;
    char *ename = NULL, *eclass = NULL;

    if (size <= 0x38 + 36 || size - 0x38 > CALL_MAX)
        return;
    memcpy(s->z.call_buf, d + 0x38, size - 0x38);
    if (parse(s->z.call_buf, size - 0x38, &ctx))
        return;
    parse_epic_service_init(&ctx, &ename, &eclass, unit);
    if (ename) {
        snprintf(en, enl, "%s", ename);
        free(ename);
    }
    if (eclass) {
        snprintf(ec, ecl, "%s", eclass);
        free(eclass);
    }
}

#ifdef OB_DCPX_EDID
/* The OPEN report of the dcpav service, as S9 does for disp0-service and the port service. Sent once, and only after the attach (the end of run_attach calls it for an
 * announce that came earlier). No wait: afk_tx, a frame the mailbox refuses is not sent and the next call tries again. */
static void edid_open(struct dcpx_sess *s)
{
    struct afkep *E = &s->z.e[3];
    u8 m[32];
    u32 size;

    if (!E->used || E->svc_ch < 0 || s->z.edid_open_sent || s->info.attach_rc != 0 || s->z.crashed || s->z.bad)
        return; /* during the attach (attach_rc 1) the end of run_attach sends it */
    size = dcpzc_frame_open(m, sizeof m, E->ctr, (u16)E->svc_ch);
    if (size && afk_tx(s, E, m, size)) {
        E->ctr++;
        s->z.edid_open_sent = true;
        L(s, "dcpx: edid open sent on ch %d", E->svc_ch);
    } else {
        L(s, "dcpx: edid open not sent (ch %d)", E->svc_ch);
    }
}
#endif

static void announce(struct dcpx_sess *s, struct afkep *E, const u8 *d, u32 size)
{
    char name[40], enb[48] = "", ecb[48] = "";
    const char *ename = NULL, *eclass = NULL;
    s64 unit = -1;
    int ch = dcpx_announce(d, size, name, sizeof name);
    bool port;

    if (ch < 0)
        return;
    E->announces++;
    /* no-wait (the tick, guest running): a late announce is matched by name and string only, nothing is parsed or allocated */
    if (!s->z.nowait && s->z.announce_parse) {
        s->z.announce_parse(s, d, size, enb, sizeof enb, ecb, sizeof ecb, &unit);
        ename = enb[0] ? enb : NULL;
        eclass = ecb[0] ? ecb : NULL;
    }
    L(s, "TBMON dpx: announce ep 0x%x ch %d name %s epic %s class %s unit %ld len %u", E->ep, ch, name, ename ? ename : "-",
      eclass ? eclass : "-", (long)unit, size);
    if (E->announces <= 4)
        hexline(s, "announce", d, size < 0x60 ? size : 0x60);
#ifdef OB_DCPX_EDID
    if (E->ep == EP_EDID) {
        bool av = strstr(name, "dcpav-service-epic") || (ename && strstr(ename, "dcpav-service-epic")) || dcpx_has_str(d, size, "dcpav-service-epic");

        L(s, "dcpx: edid ep 0x2a announce name %s ch %d len %u%s", name, ch, size, av ? " (dcpav service)" : "");
        if (av && E->svc_ch < 0) {
            E->svc_ch = ch;
            edid_open(s);
        }
        return;
    }
#endif
    port = !strcmp(name, "dcpdptx-port-epic") || (ename && !strcmp(ename, "dcpdptx-port-epic")) ||
           (eclass && !strcmp(eclass, "AppleDCPDPTXRemotePort")) || dcpx_has_str(d, size, "AppleDCPDPTXRemotePort");
    if (port && (unit == 0 || unit == -1) && !s->z.port) {
        s->z.port = E;
        s->z.port_ch = ch;
        E->svc_ch = ch;
        s->info.port_ep = E->ep;
        s->info.port_ch = ch;
    } else if (!strcmp(name, "disp0-service") && E->ep == EP_IBOOT && E->svc_ch < 0) {
        E->svc_ch = ch;
        s->info.disp_ep = E->ep;
        s->info.disp_ch = ch;
    }
}

/* the reply frame of a port call: into the DCP's rx buffer (OOB) or inline, from s->z.rep_buf; shared by the immediate reply and the deferred one */
static void port_reply_send(struct dcpx_sess *s, struct afkep *E, const struct dcpx_entry *e, u32 rlen)
{
    u32 flen;
    bool ok;

    if (e->oob && e->rxbuf && e->rxlen) {
        u32 n = rlen < e->rxlen ? rlen : e->rxlen;

        ok = dva_copy(s, e->rxbuf, s->z.rep_buf, n, true);
        flen = ok ? dcpx_frame_reply(s->z.frame, sizeof s->z.frame, E->ctr++, e, NULL, 0, e->rxbuf, n) : 0;
    } else {
        flen = dcpx_frame_reply(s->z.frame, sizeof s->z.frame, E->ctr++, e, s->z.rep_buf, rlen, 0, 0);
    }
    if (!flen || !afk_tx(s, E, s->z.frame, flen)) {
        L(s, "TBMON dpx: reply to port call not sent (flen %u)", flen);
        s->info.unanswered++;
        if (!s->z.nowait)
            set_bad(s, "port-reply"); /* no-wait: one call without an answer is the DCP's to give up, not the end of the session */
    }
}

/* a DCP -> AP port call: decode, the handler, the reply (always sent, also on a refusal; a deferred call of the no-wait mode is answered later) */
static void port_cmd(struct dcpx_sess *s, struct afkep *E, const struct dcpx_entry *e, const u8 *d, u32 size)
{
    struct dcpx_call c;
    struct dcpx_answer a;
    u32 plen = 0, rlen;
    int hrc = 0;

    if (e->blen >= 0x40 && e->blen <= CALL_MAX) {
        memcpy(s->z.call_buf, e->body, e->blen);
        plen = e->blen;
    } else if (e->oob && e->txlen >= 0x40 && e->txlen <= CALL_MAX && dva_copy(s, e->txbuf, s->z.call_buf, e->txlen, false)) {
        plen = e->txlen;
    }
    if (!s->z.raw_dumped) { /* U2: the header form of this firmware */
        s->z.raw_dumped = true;
        L(s, "TBMON dpx: first port call raw: len %u oob %d hflags 0x%x seq %u word 0x%x rxbuf 0x%lx rxlen 0x%x txbuf 0x%lx txlen 0x%x", size,
          e->oob, e->hflags, e->seq, e->word, e->rxbuf, e->rxlen, e->txbuf, e->txlen);
        hexline(s, "raw", d, size < 0x60 ? size : 0x60);
        if (plen)
            hexline(s, "call", s->z.call_buf, plen < 0x60 ? plen : 0x60);
    }
    s->info.calls++;
    memset(&a, 0, sizeof a);
    if (!plen || dcpx_call_decode(s->z.call_buf, plen, &c)) {
        L(s, "TBMON dpx: port call undecodable (len %u plen %u): echoed, stage stops", size, plen);
        memcpy(s->z.rep_buf, s->z.call_buf, plen);
        rlen = plen;
        s->z.stop_req = true;
    } else {
        hrc = s->z.h && s->z.h->call ? s->z.h->call(s->z.h->ctx, &c, &a) : -1;
        if (hrc == DCPX_CALL_DEFER) {
            if (s->z.nowait && !s->z.dfr.active) { /* the answer comes later: dcpx_call_finish sends this call's reply */
                s->z.dfr.active = true;
                s->z.dfr.e = *e;
                s->z.dfr.e.body = NULL;
                s->z.dfr.plen = plen;
                memcpy(s->z.dfr.call, s->z.call_buf, plen);
                return;
            }
            if (s->z.nowait)
                s->info.defer_busy++; /* one call is already deferred */
            memset(&a, 0, sizeof a);
            a.retcode = 1; /* loud mode, or a second deferred call: refused at once */
            hrc = 0;
        }
        rlen = dcpx_call_reply(s->z.rep_buf, sizeof s->z.rep_buf, &c, &a);
        if (!rlen) {
            L(s, "TBMON dpx: call %x %s: reply fields do not fit (len %u hdr 0x%x): echoed, stage stops", c.id, dcpx_call_name(c.id),
              c.len, c.hdr);
            memcpy(s->z.rep_buf, s->z.call_buf, plen);
            rlen = plen;
            hrc = -1;
        }
        if (hrc < 0)
            s->z.stop_req = true;
    }
    port_reply_send(s, E, e, rlen);
}

static void afk_entry(struct dcpx_sess *s, struct afkep *E, const u8 *d, u32 size)
{
    struct dcpx_entry e;

    if (dcpx_entry_parse(d, size, &e))
        return;
#ifdef OB_DCPX_EDID
    if (E->ep == EP_EDID && s->z.edid_msgs++ < 24)
        L(s, "dcpx: edid ep 0x2a msg cls=%u type=0x%x ch=%u len=%u", e.cls, e.type, e.channel, size);
#endif
    switch (e.cls) {
        case DCPX_CLASS_REPORT:
            if (e.type == DCPX_T_PUBLISH)
                announce(s, E, d, size);
            return;
        case DCPX_CLASS_REPLY:
            if (!E->cmd_pending || e.seq != E->pend_seq || e.channel != (u32)E->pend_ch)
                return;
            E->retcode = e.word;
            E->rx_blen = e.oob ? (e.rxlen < DCPZC_IB_BUF ? e.rxlen : DCPZC_IB_BUF) : 0;
            E->reply_ready = true;
            return;
        case DCPX_CLASS_COMMAND:
            if (E == s->z.port && e.channel == (u32)s->z.port_ch) {
                port_cmd(s, E, &e, d, size);
                return;
            }
            L(s, "TBMON dpx: command from ep 0x%x ch %u type 0x%x: not served", E->ep, e.channel, e.type);
            return;
    }
}

#define ENT_CLASS 0x11 /* the class byte of an entry (dcpx_entry_parse) */

static void afk_rx_drain(struct dcpx_sess *s, struct afkep *E)
{
    struct ring *rb = &E->rx;

    E->rx_more = false;
    if (!rb->ready)
        return;
    for (u32 n = 0; n < 32; n++) {
        u32 rptr = m32(rb->hdr + DCPZC_RPTR), wptr = m32(rb->hdr + DCPZC_WPTR);
        u32 hdr[4], end, c64, c128;
        const u8 *qe;

        if (rptr == wptr)
            return;
        if (rptr >= rb->bufsz || wptr >= rb->bufsz) {
            set_bad(s, "rx-ptr");
            return;
        }
        qe = rb->buf + rptr;
        cline(qe, sizeof hdr);
        memcpy(hdr, qe, sizeof hdr);
        if (hdr[0] != QE_MAGIC && wptr < rptr) {
            /* HW (W3 g2x, 2560x1440 after ~20 s of DCP log traffic): the writer wrapped (wptr 0) and left no header in the tail (rptr 0x1e40 of 0x1e80, all
             * zero). The writer is behind us in the ring, so the next entry is at the start; the magic is checked there as for any entry. With the write
             * pointer at 0 there is no next entry: what stands at the start is the last lap, read already (2026-12-26: a replug, its port calls were
             * answered a second time and the replies filled the mailbox). */
            L(s, "TBMON dpx: rx tail empty at rptr=0x%x wptr=0x%x bufsz=0x%x, continue at the ring start", rptr, wptr, rb->bufsz);
            rptr = 0;
            mw32(rb->hdr + DCPZC_RPTR, rptr);
            if (rptr == wptr)
                return;
            qe = rb->buf;
            cline(qe, sizeof hdr);
            memcpy(hdr, qe, sizeof hdr);
        }
        if (hdr[0] != QE_MAGIC) {
            L(s, "TBMON dpx: rx-magic at rptr=0x%x wptr=0x%x bufsz=0x%x hdr=%x,%x,%x,%x", rptr, wptr, rb->bufsz, hdr[0], hdr[1], hdr[2], hdr[3]);
            set_bad(s, "rx-magic");
            return;
        }
        if (hdr[1] > rb->bufsz - rptr - sizeof hdr) { /* header + entry do not fit before the end: the writer put the entry at the ring start
                                                        * (afk_tx's rule; afk.c / dcp_zc test only rptr + size, which met rx-len on HW
                                                        * tb5dp-h5h6-b / tb5dp-h6-c after ~30 port calls) */
            rptr = 0;
            qe = rb->buf;
            cline(qe, sizeof hdr);
            memcpy(hdr, qe, sizeof hdr);
            if (hdr[0] != QE_MAGIC) {
                L(s, "TBMON dpx: rx-magic after wrap, rptr was 0x%x wptr=0x%x bufsz=0x%x hdr=%x,%x,%x,%x", m32(rb->hdr + DCPZC_RPTR), wptr, rb->bufsz, hdr[0], hdr[1], hdr[2], hdr[3]);
                set_bad(s, "rx-magic");
                return;
            }
        }
        if (hdr[1] > rb->bufsz - rptr - sizeof hdr) {
            set_bad(s, "rx-len");
            return;
        }
        cline(qe, sizeof hdr + hdr[1]);
        /* a port call is taken only when its reply has room: it waits in the ring, the DCP's own queue, until the DCP has read some of ours */
        if (s->z.nowait && E == s->z.port && hdr[1] > ENT_CLASS && qe[sizeof hdr + ENT_CLASS] == DCPX_CLASS_COMMAND && !afk_room(&E->tx, sizeof s->z.frame)) {
            s->info.rx_held++;
            E->rx_more = true;
            return;
        }
        afk_entry(s, E, qe + sizeof hdr, hdr[1]);
        dma_mb();
        end = rptr + sizeof hdr + hdr[1];
        c64 = ALIGN_UP(end, RB_ALIGN_RX);
        c128 = ALIGN_UP(end, 128);
        /* dcp_zc's rule: a tail too short for a 128-byte step belongs to the entry before it, the reader goes to 0 with the writer */
        rptr = dcpzc_rx_next(end, wptr, rb->bufsz, c64 < rb->bufsz && m32(rb->buf + c64) == QE_MAGIC, c128 < rb->bufsz && m32(rb->buf + c128) == QE_MAGIC);
        mw32(rb->hdr + DCPZC_RPTR, rptr);
    }
    E->rx_more = s->z.nowait && m32(rb->hdr + DCPZC_RPTR) != m32(rb->hdr + DCPZC_WPTR); /* the rest has no doorbell of its own */
}

static void afk_msg(struct dcpx_sess *s, struct afkep *E, u64 msg)
{
    u32 type = FIELD_GET(RBEP_TYPE, msg);

    switch (type) {
        case RBEP_GETBUF: {
            u64 size = FIELD_GET(GETBUF_SIZE, msg) << AFK_SIZE_SHIFT, dva, pa;

            E->tag = FIELD_GET(GETBUF_TAG, msg);
            if (E->shm_dva) {
                set_bad(s, "getbuf-twice");
                break;
            }
            pa = buf_alloc(s, size, &dva);
            if (!pa) {
                set_bad(s, "getbuf-pool");
                break;
            }
            E->shm_pa = pa;
            E->shm_dva = dva;
            E->shm_sz = ALIGN_UP(size, PG);
            if (!tx(s, E->ep, FIELD_PREP(RBEP_TYPE, RBEP_GETBUF_ACK) | FIELD_PREP(GETBUF_ACK_DVA, dva)))
                set_bad(s, "getbuf-tx");
            break;
        }
        case RBEP_INIT_TX:
        case RBEP_INIT_RX:
            afk_ring_init(s, E, type == RBEP_INIT_RX ? &E->rx : &E->tx, msg);
            if (E->rx.ready && E->tx.ready && !s->z.bad && !tx(s, E->ep, FIELD_PREP(RBEP_TYPE, RBEP_START)))
                set_bad(s, "start-tx");
            break;
        case RBEP_START_ACK:
            E->started = true;
            break;
        case RBEP_RECV:
            afk_rx_drain(s, E);
            break;
        default:
            break;
    }
}

static void handle(struct dcpx_sess *s, u32 ep, u64 msg)
{
    u32 type = FIELD_GET(MGMT_TYPE, msg);
    struct afkep *E;
    u64 dva, len;

    s->info.msgs++;
    switch (ep) {
        case EP_MGMT:
            switch (type) {
                case MSG_HELLO: {
                    u32 lo = FIELD_GET(GENMASK(15, 0), msg), hi = FIELD_GET(GENMASK(31, 16), msg), want = hi < 12 ? hi : 12;

                    s->z.hello_seen = true;
                    if (lo > 12 || hi < 11) {
                        set_bad(s, "hello-version");
                        break;
                    }
                    if (tx(s, EP_MGMT, FIELD_PREP(MGMT_TYPE, MSG_HELLO_ACK) | FIELD_PREP(GENMASK(15, 0), want) |
                                        FIELD_PREP(GENMASK(31, 16), want)))
                        s->z.hello_acked = true;
                    else
                        set_bad(s, "hello-tx");
                    break;
                }
                case MSG_EPMAP: {
                    u32 b = FIELD_GET(EPMAP_BASE, msg);
                    bool done = msg & EPMAP_DONE;

                    s->z.epmap[b] |= FIELD_GET(EPMAP_BITMAP, msg);
                    s->info.epmap[b] = s->z.epmap[b];
                    if (!tx(s, EP_MGMT, FIELD_PREP(MGMT_TYPE, MSG_EPMAP) | FIELD_PREP(EPMAP_BASE, b) | (done ? EPMAP_DONE : BIT(0)))) {
                        set_bad(s, "epmap-tx");
                        break;
                    }
                    if (done) {
                        static const u8 sys[] = {EP_DEBUG, EP_SYSLOG, EP_IOREPORT, EP_OSLOG};

                        s->z.epmap_done = true;
                        for (u32 i = 0; i < sizeof sys; i++)
                            if (want_ep(s, sys[i]) &&
                                !tx(s, EP_MGMT, FIELD_PREP(MGMT_TYPE, MSG_START_EP) | BIT(1) | FIELD_PREP(GENMASK(39, 32), sys[i])))
                                set_bad(s, "start-sys-tx");
                    }
                    break;
                }
                case MSG_IOP_PWR_ACK:
                    s->z.iop_power = FIELD_GET(MGMT_PWR, msg);
                    break;
                case MSG_AP_PWR:
                    s->z.ap_power = FIELD_GET(MGMT_PWR, msg);
                    break;
            }
            break;
        case EP_CRASHLOG:
            if (type == BUF_REQ) {
                if (!s->z.crash_req_seen && !boot_done(s)) {
                    s->z.crash_req_seen = true;
                    s->z.cr_pa = buffer_request(s, ep, msg, &dva, &len); /* W3: the DCP writes its crash text here when it crashes (the later request only names this buffer again) */
                    s->z.cr_len = len;
                    s->z.cr_dva = dva; /* the DCP names its own buffer (addr != 0): reached by dva_copy */
                } else {
                    s->z.crashed = true;
                    if (!s->z.cr_dva) { /* the DCP never registered a crashlog buffer at boot (endpoint 1 is not started): the crash word itself names it (addr in 43:0, size in 4 KiB pages in 51:44); read-only note, no reply, no access here */
                        s->z.cr_dva = FIELD_GET(BUF_ADDR, msg);
                        s->z.cr_len = FIELD_GET(BUF_SIZE, msg) << 12;
                        { /* read-only diagnostic: is that address in iBoot's table of dart-dcpext, and does the stage 1 read check take its page? */
                            u64 pte = 0, pa = 0;
                            int lrc = s->z.dcp.l0 ? dcpzc_lookup(OPS(s), s->z.dcp.l0, s->z.cr_dva & ~(u64)(PG - 1), &pte) : -99;

                            if (!lrc)
                                pa = PTE_PA(pte);
                            L(s, "TBMON dpx: crashlog dva 0x%lx len 0x%lx: table lookup rc=%d pte=0x%lx pa=0x%lx s1_ok=%d", (unsigned long)s->z.cr_dva,
                              (unsigned long)s->z.cr_len, lrc, (unsigned long)pte, (unsigned long)pa, !lrc && s1_ok(pa, false));
                            if (!lrc) {
                                u64 par, w = s1_why(pa, &par);

                                L(s, "TBMON dpx: crashlog pa 0x%lx refused by %s: %s=0x%lx (ram size 0x%lx)", (unsigned long)pa, w == 1 ? "the range" : "the stage 1 AT",
                                  w == 1 ? "ram base" : "PAR_EL1", (unsigned long)par, (unsigned long)mem_size_actual);
                            }
                        }
                    }
                    L(s, "TBMON dpx: crashlog request after the handshake: the DCP crashed (msg 0x%lx)", msg);
                    { /* read-only: the error windows of both DARTs at the crash (the words dart_map watches); in dart-disp [2] [3] read as lo / hi of the failing IOVA */
                        u32 ed[ERR_WORDS], es[ERR_WORDS];

                        err_words(s, DART_DCP_BASE + ERR_DCP, ed);
                        err_words(s, DART_DISP_BASE + ERR_DISP, es);
                        L(s, "TBMON dpx: dart-disp err %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x", es[0], es[1], es[2], es[3], es[4], es[5], es[6], es[7], es[8], es[9], es[10], es[11]);
                        { /* the dart8110 error registers themselves (read-only allow rows 2026-12-08): ERROR 0x100, MASK 0x104, ERROR_ADDR 0x170 / 0x174, stream words 0x1c0..0x1dc; two reads to show they are stable */
                            const u64 eb[2] = {s->z.disp.base, s->z.dcp.base};

                            for (u32 k = 0; k < 2; k++)
                                for (u32 pass = 0; pass < 2; pass++) {
                                    u32 sw[8];

                                    for (u32 i = 0; i < 8; i++)
                                        sw[i] = r32(s, eb[k] + 0x1c0 + 4 * i);
                                    L(s, "TBMON dpx: %s ERR#%u error %08x mask %08x addr %08x:%08x strm %08x %08x %08x %08x %08x %08x %08x %08x", k ? "dart-dcp" : "dart-disp", pass,
                                      r32(s, eb[k] + 0x100), r32(s, eb[k] + 0x104), r32(s, eb[k] + 0x174), r32(s, eb[k] + 0x170), sw[0], sw[1], sw[2], sw[3], sw[4], sw[5], sw[6], sw[7]);
                                }
                        }
                        { /* the failing IOVA of dart-disp ([3]:[2]) and its two neighbours, walked in the tables as they are now */
                            u64 fa = ((u64)es[3] << 32) | es[2];

                            for (int dpg = -1; dpg <= 1; dpg++) {
                                u64 iv = (fa & ~(u64)(PG - 1)) + (u64)(dpg + 1) * PG - PG, pte = 0, pte2 = 0;
                                int r1 = dcpzc_lookup(OPS(s), s->z.disp.l0, iv, &pte), r2 = dcpzc_lookup(OPS(s), s->z.dcp.l0, iv, &pte2);

                                L(s, "TBMON dpx: fault iova 0x%lx: disp rc=%d pte=0x%lx, dcp rc=%d pte=0x%lx", (unsigned long)iv, r1, (unsigned long)pte, r2, (unsigned long)pte2);
                            }
                        }
                        { /* the enable words name streams 0 and 16 of dart-disp (en 0x00010001) and 23 / 24 of dart-dcp: their tables */
                            static const u32 ds[] = {0, 16}, cs[] = {23, 24};

                            for (u32 k = 0; k < 2; k++)
                                L(s, "TBMON dpx: dart-disp sid %u tcr 0x%08x ttbr 0x%08x | dart-dcp sid %u tcr 0x%08x ttbr 0x%08x", ds[k], r32(s, s->z.disp.base + DT_TCR + 4 * ds[k]),
                                  r32(s, s->z.disp.base + DT_TTBR + 4 * ds[k]), cs[k], r32(s, s->z.dcp.base + DT_TCR + 4 * cs[k]), r32(s, s->z.dcp.base + DT_TTBR + 4 * cs[k]));
                        }
                        { /* the same failing IOVA in the tables of the second enabled stream of each DART (dart-disp 16, dart-dcp 24) */
                            u64 fa = (((u64)es[3] << 32) | es[2]) & ~(u64)(PG - 1), p16 = 0, p24 = 0;
                            u64 l16 = (u64)FIELD_GET(DT_TTBR_A, r32(s, s->z.disp.base + DT_TTBR + 4 * 16)) << 14;
                            u64 l24 = (u64)FIELD_GET(DT_TTBR_A, r32(s, s->z.dcp.base + DT_TTBR + 4 * 24)) << 14;
                            int r16 = dcpzc_lookup(OPS(s), l16, fa, &p16), r24 = dcpzc_lookup(OPS(s), l24, fa, &p24);

                            L(s, "TBMON dpx: fault iova 0x%lx in the second streams: disp sid16 (l0 0x%lx) rc=%d pte=0x%lx, dcp sid24 (l0 0x%lx) rc=%d pte=0x%lx", (unsigned long)fa,
                              (unsigned long)l16, r16, (unsigned long)p16, (unsigned long)l24, r24, (unsigned long)p24);
                        }
                        L(s, "TBMON dpx: dart-dcp  err %08x %08x %08x %08x %08x %08x %08x %08x", ed[0], ed[1], ed[2], ed[3], ed[4], ed[5], ed[6], ed[7]);
#ifdef OB_DCPX_LAB_E1
                        e1_crash(s);
#endif
                    }
                }
            }
            break;
        case EP_SYSLOG:
            if (type == BUF_REQ) {
                s->z.sl_pa = buffer_request(s, ep, msg, &dva, &len);
                s->z.sl_dva = dva;
                s->z.sl_len = len;
            } else if (type == SYSLOG_INIT) {
                s->z.sl_cnt = FIELD_GET(SYSLOG_INIT_CNT, msg);
                s->z.sl_size = FIELD_GET(SYSLOG_INIT_ESZ, msg);
            } else if (type == SYSLOG_LOG) {
                syslog_line(s, msg);
                if (!tx(s, ep, msg))
                    set_bad(s, "syslog-ack");
            }
            break;
        case EP_IOREPORT:
            if (type == BUF_REQ)
                buffer_request(s, ep, msg, &dva, &len);
            else if ((type == 0x8 || type == 0xc) && !tx(s, ep, msg))
                set_bad(s, "ioreport-ack");
            break;
        case EP_OSLOG:
            if (type == BUF_REQ)
                buffer_request(s, ep, msg, &dva, &len);
            break;
        default:
            E = ep_of(s, ep);
            if (E && E->init_sent)
                afk_msg(s, E, msg);
            break;
    }
}

static bool pump(struct dcpx_sess *s, u32 ms, bool (*stop)(struct dcpx_sess *, void *), void *ctx)
{
    u64 end = timeout_calculate((u64)ms * 1000);
    u64 msg;
    u32 ep;

    while (!timeout_expired(end) && !over_budget(s)) {
        if (s->z.crashed || s->z.bad || s->z.stop_req)
            return false;
        if (stop && stop(s, ctx))
            return true;
        if (!mb_recv(s, &ep, &msg))
            continue;
        handle(s, ep, msg);
        if (s->z.hello_seen && s->z.epmap_done && s->z.iop_power == 0x20 && !s->z.ap_sent) {
            s->z.ap_sent = true; /* the one AP_PWR_STATE, never re-sent (p2e-a) */
            if (!tx(s, EP_MGMT, FIELD_PREP(MGMT_TYPE, MSG_AP_PWR) | FIELD_PREP(MGMT_PWR, 0x20)))
                set_bad(s, "ap-pwr-tx");
        }
    }
    return !s->z.crashed && !s->z.bad && !s->z.stop_req && stop && stop(s, ctx);
}

static u32 reason(struct dcpx_sess *s)
{
    return s->z.ioerr ? R_IO : s->z.crashed ? R_CRASH : s->z.stop_req ? R_STOP : s->z.bad ? R_BAD : over_budget(s) ? R_BUDGET : R_TIMEOUT;
}

const char *dcpx_why(struct dcpx_sess *s)
{
    static const char *const n[] = {"ok", "timeout", "budget", "tx", "bad", "crash", "pool", "args", "dart", "mmio", "stop", "echo", "busy"};
    u32 r = reason(s);

    if (s->z.bad && s->z.bad_why && r == R_BAD)
        return s->z.bad_why;
    return r < sizeof n / sizeof n[0] ? n[r] : "?";
}

static bool st_hello(struct dcpx_sess *s, void *c)
{
    (void)c;
    return s->z.hello_acked;
}

static bool st_boot(struct dcpx_sess *s, void *c)
{
    (void)c;
    return boot_done(s);
}

static bool st_started(struct dcpx_sess *s, void *c)
{
    (void)s;
    struct afkep *E = c;

    return E->started;
}

static bool st_announced(struct dcpx_sess *s, void *c)
{
    (void)c;
    return s->z.e[0].svc_ch >= 0 && s->z.port;
}

static bool st_reply(struct dcpx_sess *s, void *c)
{
    (void)s;
    struct afkep *E = c;

    return E->reply_ready;
}

static bool st_consumed(struct dcpx_sess *s, void *c)
{
    (void)s;
    struct afkep *E = c;

    return m32(E->tx.hdr + DCPZC_RPTR) == m32(E->tx.hdr + DCPZC_WPTR);
}

static u32 afk_send(struct dcpx_sess *s, struct afkep *E, const void *data, u32 size)
{
    if (over_budget(s))
        return R_BUDGET;
    if (!afk_tx(s, E, data, size))
        return R_TX;
    if (a2i_wait(s, US_A2I) < 0)
        return R_TX;
    if (!pump(s, T_TXCONS, st_consumed, E))
        return reason(s);
    return s->z.crashed ? R_CRASH : 0;
}

/* The frame of one command on channel ch of endpoint E (dcp_zc's ib_send): the buffers, the frame, and the pending state of its reply (not yet
 * marked pending). The shared builder of cmd_send and dcpx_port_post. Returns the frame size, 0 when it does not fit (nothing changed then). */
static u32 cmd_frame(struct dcpx_sess *s, struct afkep *E, int ch, const u8 *pay, u32 plen, bool oob, u8 *m, u32 cap)
{
    u32 size;
    u8 seq = ++E->cmd_seq;

    (void)s;
    memset((void *)E->rxb_pa, 0, DCPZC_IB_BUF);
    cline((void *)E->rxb_pa, DCPZC_IB_BUF);
    memcpy((void *)E->txb_pa, pay, plen);
    cline((void *)E->txb_pa, plen);
    size = oob ? dcpzc_frame_cmd_oob(m, cap, E->ctr++, (u16)ch, seq, E->txb_dva, E->rxb_dva, plen, pay, plen)
               : dcpzc_frame_cmd_inline(m, cap, E->ctr++, (u16)ch, seq, pay, plen);
    if (!size)
        return 0;
    E->reply_ready = false;
    E->retcode = RETCODE_INIT;
    E->rx_blen = 0;
    E->pend_seq = seq;
    E->pend_ch = ch;
    return size;
}

/* one command on channel ch of endpoint E (dcp_zc's ib_send): OOB (rx 0x4000) or inline, then the reply with its seq. 0 when it came
 * with AFK retcode 0, else a reason or the retcode (*is_rc set). */
static u32 cmd_send(struct dcpx_sess *s, struct afkep *E, int ch, const u8 *pay, u32 plen, bool oob, bool *is_rc)
{
    u8 m[CMD_MAX];
    u32 size, rc;

    *is_rc = false;
    size = cmd_frame(s, E, ch, pay, plen, oob, m, sizeof m);
    if (!size)
        return R_ARGS;
    E->cmd_pending = true;
    rc = afk_send(s, E, m, size);
    if (!rc && !E->reply_ready && !pump(s, T_CMD, st_reply, E))
        rc = reason(s);
    E->cmd_pending = false;
    if (rc)
        return rc;
    *is_rc = E->retcode != 0;
    return E->retcode;
}

/* ---- attach ---- */

static int fail(struct dcpx_sess *s, int step, const char *name, u32 code)
{
    L(s, "TBV DPX ATTACH FAIL stage=%s step=%d why=%s code=%u at %lu ms", name, step, dcpx_why(s), code, ms_now(s));
    s->info.attach_rc = -step;
    return -step;
}

static int ep_start(struct dcpx_sess *s, struct afkep *E)
{
    if (!tx(s, EP_MGMT, FIELD_PREP(MGMT_TYPE, MSG_START_EP) | BIT(1) | FIELD_PREP(GENMASK(39, 32), E->ep)))
        return R_TX;
    pump(s, T_START_EP, NULL, NULL);
    if (s->z.crashed || s->z.bad)
        return reason(s);
    E->init_sent = true;
    if (!tx(s, E->ep, FIELD_PREP(RBEP_TYPE, RBEP_INIT)))
        return R_TX;
    if (!pump(s, T_RING, st_started, E))
        return reason(s);
    E->txb_pa = buf_alloc(s, DCPZC_IB_BUF, &E->txb_dva);
    E->rxb_pa = buf_alloc(s, DCPZC_IB_BUF, &E->rxb_dva);
    if (!E->txb_pa || !E->rxb_pa)
        return R_POOL;
    L(s, "TBMON dpx: ring ok ep 0x%x shm 0x%lx tx %u rx %u at %lu ms", E->ep, E->shm_dva, E->tx.bufsz, E->rx.bufsz, ms_now(s));
    return 0;
}

static int run_attach(struct dcpx_sess *s)
{
    const struct dart *d1[1] = {&s->z.dcp};
    u64 asc_size, pool_iova;
    u32 rc;
    u8 *pool;
    const char *why;

    for (u32 i = 0; i < NEP; i++)
        s->z.e[i].svc_ch = -1;
    s->z.port_ch = -1;
    s->info.port_ch = s->info.disp_ch = -1;
    s->z.iop_power = s->z.ap_power = ~0u;

    /* S2: the pool */
    pool = s->rsv_pool ? s->rsv_pool : memalign(POOL_ALIGN, POOL_SIZE);
    if (!pool || ((u64)pool & (POOL_ALIGN - 1)) || !s1_ok((u64)pool, true) || !s1_ok((u64)pool + POOL_SIZE - 1, true) ||
        heap_holes_skip((uintptr_t)pool, POOL_SIZE, POOL_ALIGN) != (uintptr_t)pool || (u64)pool + POOL_SIZE > (1ull << 44))
        return fail(s, DCPX_STEP_POOL, "pool", R_POOL);
    memset(pool, 0, POOL_SIZE);
    dc_civac_range(pool, POOL_SIZE);
    s->z.pool = (u64)pool;
    s->info.pool = s->z.pool;
    L(s, "TBMON dpx: pool ok pa=0x%lx size 0x%llx", s->z.pool, POOL_SIZE);

    /* S3: ADT, both DARTs (locked by iBoot: read only), the ASC running */
    if (reg_of(DCPX_PATH, 0, &s->z.asc, &asc_size) < 0 || s->z.asc != ASC_REG0) {
        L(s, "TBMON dpx: %s reg[0] 0x%lx != 0x%lx", DCPX_PATH, s->z.asc, (unsigned long)ASC_REG0);
        return fail(s, DCPX_STEP_SETUP, "setup", R_ARGS);
    }
    s->info.asc = s->z.asc;
    if (!darts_setup(s, true))
        return fail(s, DCPX_STEP_SETUP, "setup", R_DART);
    if (!(r32(s, s->z.asc + ASC_CPU_CONTROL) & ASC_CPU_RUN) || s->z.ioerr)
        return fail(s, DCPX_STEP_SETUP, "setup", R_BAD);
    L(s, "TBMON dpx: setup ok asc 0x%lx dcp sid %u l0 0x%lx disp sid %u l0 0x%lx", s->z.asc, s->z.dcp.sid, s->z.dcp.l0, s->z.disp.sid, s->z.disp.l0);

    /* S4: the pool's buffer area into dart-dcpext0 at an IOVA a walk proves free; leaves in iBoot's tables only */
    pool_iova = pick_iova(s, d1, 1, POOL_IOVA_LO, POOL_IOVA_HI, PG, BUF_PAGES);
    if (!pool_iova)
        return fail(s, DCPX_STEP_PMAP, "pmap", R_DART);
    s->z.pool_iova = pool_iova;
    s->info.pool_iova = pool_iova;
    if (!dart_map(s, &s->z.dcp, pool_iova, s->z.pool, BUF_PAGES, false, DART_DCP_BASE + ERR_DCP, &why)) {
        L(s, "TBMON dpx: pmap refused why=%s iova 0x%lx", why, pool_iova);
        return fail(s, DCPX_STEP_PMAP, "pmap", R_DART);
    }
    L(s, "TBMON dpx: pmap ok iova 0x%lx pages %u new tables %lu", pool_iova, BUF_PAGES, s->z.tbl_used);

    /* S5: the outbox of iBoot's session discarded, IOP power on, HELLO */
    {
        u64 end = timeout_calculate(200 * 1000), msg;
        u32 ep, n = 0;

        while (n < 64 && !timeout_expired(end) && !s->z.ioerr)
            n += mb_recv(s, &ep, &msg);
        L(s, "TBMON dpx: outbox drained %u", n);
    }
    if (!tx(s, EP_MGMT, FIELD_PREP(MGMT_TYPE, MSG_IOP_PWR) | FIELD_PREP(MGMT_PWR, 0x220)))
        return fail(s, DCPX_STEP_HELLO, "hello", R_TX);
    if (!pump(s, T_HELLO, st_hello, NULL))
        return fail(s, DCPX_STEP_HELLO, "hello", reason(s));
    L(s, "TBMON dpx: hello ok at %lu ms", ms_now(s));

    /* S6: EPMAP, buffers, the single AP_PWR_STATE */
    if (!pump(s, T_BOOT, st_boot, NULL))
        return fail(s, DCPX_STEP_BOOT, "boot", reason(s));
    L(s, "TBMON dpx: epmap %08x %08x iop_pwr 0x%x ap_pwr 0x%x syslog dva 0x%lx size %u cnt %u", s->z.epmap[0], s->z.epmap[1], s->z.iop_power,
      s->z.ap_power, s->z.sl_dva, s->z.sl_size, s->z.sl_cnt);
    if (!want_ep(s, EP_IBOOT) || !want_ep(s, EP_PORT)) {
        L(s, "TBMON dpx: epmap lacks 0x%x or 0x%x", EP_IBOOT, EP_PORT);
        return fail(s, DCPX_STEP_BOOT, "boot", R_BAD);
    }

    /* S7: the rings of 0x23 and of the port endpoint (and 0x24 with flag 0x10) */
    s->z.e[0].ep = EP_IBOOT;
    s->z.e[1].ep = EP_PORT;
    s->z.e[2].ep = EP_CTRL;
#ifdef OB_DCPX_EDID
    s->z.e[3].ep = EP_EDID;
    if (!want_ep(s, EP_EDID))
        L(s, "dcpx: edid ep 0x%x is not in the epmap (%08x %08x): not started", EP_EDID, s->z.epmap[0], s->z.epmap[1]);
#endif
    for (u32 i = 0; i < NEP; i++) {
        if (i == 2 && (!(s->z.flags & DCPX_F_EP24) || !want_ep(s, EP_CTRL)))
            continue;
#ifdef OB_DCPX_EDID
        if (i == 3 && !want_ep(s, EP_EDID))
            continue;
#endif
        s->z.e[i].used = true;
        rc = ep_start(s, &s->z.e[i]);
        if (rc)
            return fail(s, DCPX_STEP_RING, "ring", rc);
    }

    /* S8: disp0-service on 0x23 and the port service, by announce */
    if (!pump(s, T_ANNOUNCE, st_announced, NULL)) {
        L(s, "TBMON dpx: announces: disp0 ch %d port %s ep 0x%x ch %d", s->z.e[0].svc_ch, s->z.port ? "found" : "missing",
          s->z.port ? s->z.port->ep : 0, s->z.port_ch);
        return fail(s, DCPX_STEP_ANNOUNCE, "announce", reason(s));
    }
    L(s, "TBMON dpx: announce ok disp0 ep 0x23 ch %d port ep 0x%x ch %d", s->z.e[0].svc_ch, s->z.port->ep, s->z.port_ch);

    /* S9: OPEN of both services */
    {
        u8 m[32];
        u32 size = dcpzc_frame_open(m, sizeof m, s->z.e[0].ctr++, (u16)s->z.e[0].svc_ch);

        rc = size ? afk_send(s, &s->z.e[0], m, size) : R_ARGS;
        if (!rc) {
            size = dcpzc_frame_open(m, sizeof m, s->z.port->ctr++, (u16)s->z.port_ch);
            rc = size ? afk_send(s, s->z.port, m, size) : R_ARGS;
        }
        if (rc)
            return fail(s, DCPX_STEP_OPEN, "open", rc);
    }
    L(s, "TBMON dpx: open ok at %lu ms", ms_now(s));
    s->info.attach_rc = 0;
#ifdef OB_DCPX_EDID
    edid_open(s); /* an announce on 0x2a that came while the attach was still pumping */
#endif
    return 0;
}

void dcpx_pool_give(struct dcpx_sess *s, void *pool)
{
    if (s->info.attach_rc == 1)
        s->rsv_pool = pool;
}

u64 dcpx_pool_given(const struct dcpx_sess *s)
{
    return (u64)(uintptr_t)s->rsv_pool;
}

int dcpx_attach(struct dcpx_sess *s, const struct dcpx_io *io, const struct dcpx_handler *h, u32 flags)
{
    return dcpx_attach_within(s, io, h, flags, BUDGET_MS);
}

int dcpx_attach_within(struct dcpx_sess *s, const struct dcpx_io *io, const struct dcpx_handler *h, u32 flags, u32 budget_ms)
{
    if (s->info.attach_rc != 1) {
        s->z.io = io;
        s->z.h = h;
        return s->info.attach_rc;
    }
    z_reset(s, io);
    s->z.h = h;
    s->z.flags = flags;
    budget(s, budget_ms < BUDGET_MS ? budget_ms : BUDGET_MS);
    return run_attach(s);
}

/* ---- the port service, AP -> DCP ---- */

int dcpx_port_send(struct dcpx_sess *s, unsigned op, u64 word, int hpd, u64 *echo)
{
    u8 pay[0x80];
    u32 plen = dcpx_ap_call(pay, sizeof pay, op, word, hpd), rc;
    u16 group = op == DCPX_AP_HPD ? 8 : 0;
    bool is_rc;
    const u8 *rx;

    if (s->info.attach_rc != 0 || !s->z.port)
        return R_ARGS;
    if (!plen)
        return R_ARGS;
    budget(s, 3000);
    s->z.stop_req = false;
    rc = cmd_send(s, s->z.port, s->z.port_ch, pay, plen, true, &is_rc);
    rx = (const u8 *)s->z.port->rxb_pa;
    cline(rx, 0x80);
    L(s, "TBMON dpx: port send op 0x%x rc 0x%x%s rx_blen %u", op, rc, is_rc ? " (afk retcode)" : "", s->z.port->rx_blen);
    if (rc)
        return (int)rc;
    if (s->z.port->rx_blen >= 0x40) {
        if (dcpx_svc_reply_check(rx, s->z.port->rx_blen, group, op)) { /* the reply layout is INFERRED: logged, the AFK retcode decides */
            L(s, "TBMON dpx: port send op 0x%x: reply header not echoed (layout differs), AFK retcode 0 taken", op);
            hexline(s, "reply", rx, 0x60);
        }
        if (echo && s->z.port->rx_blen >= 0x48)
            memcpy(echo, rx + 0x40, 8);
    }
    return 0;
}

/* The no-wait post of a port call (DCPX_F_NOWAIT sessions only; run by the EL2 tick). Same frame as dcpx_port_send (cmd_frame), sent through
 * tx(): at once, or queued behind older frames; no budget, no wait, no pump. The reply is matched by afk_entry inside dcpx_service and read with
 * dcpx_port_result. 0 posted, else a reason: R_ARGS (not attached / no port service / bad op), R_BUSY (not in no-wait mode, or a command pending),
 * R_TX (the frame was not taken), the session's reason when it is dead. */
int dcpx_port_post(struct dcpx_sess *s, unsigned op, u64 word, int hpd)
{
    u8 pay[0x80], m[CMD_MAX];
    u32 plen, size;
    struct afkep *E = s->z.port;
    bool was = s->z.nowait, ok;

    if (s->info.attach_rc != 0 || !E)
        return R_ARGS;
    if (!(s->z.flags & DCPX_F_NOWAIT) || E->cmd_pending)
        return R_BUSY;
    if (s->z.crashed || s->z.bad)
        return (int)reason(s);
    plen = dcpx_ap_call(pay, sizeof pay, op, word, hpd);
    if (!plen)
        return R_ARGS;
    size = cmd_frame(s, E, s->z.port_ch, pay, plen, true, m, sizeof m);
    if (!size)
        return R_ARGS;
    E->pend_group = op == DCPX_AP_HPD ? 8 : 0;
    E->pend_op = op;
    E->cmd_pending = true;
    s->z.nowait = true;
    ok = afk_tx(s, E, m, size);
    s->z.nowait = was;
    if (!ok) {
        E->cmd_pending = false;
        return R_TX;
    }
    return 0;
}

void dcpx_port_abandon(struct dcpx_sess *s)
{
    struct afkep *E = s->z.port;

    if (E)
        E->cmd_pending = false;
}

#ifdef OB_DCPX_EDID
bool dcpx_edid_ready(const struct dcpx_sess *s)
{
    const struct afkep *E = &s->z.e[3];

    return s->info.attach_rc == 0 && E->used && E->svc_ch >= 0 && s->z.edid_open_sent;
}

/* ONE CopyEDID request on the dcpav service: the frame of dcpx_edid_call (cap 0x1000), an OOB command like the GETs of the iBoot interface, through the no-wait tx path
 * (the twin of dcpx_port_post). The reply is matched by afk_entry and read with dcpx_edid_result. */
int dcpx_edid_post(struct dcpx_sess *s)
{
    struct afkep *E = &s->z.e[3];
    u32 plen, size;
    bool was = s->z.nowait, ok;

    if (!dcpx_edid_ready(s))
        return R_ARGS;
    if (!(s->z.flags & DCPX_F_NOWAIT) || E->cmd_pending)
        return R_BUSY;
    if (s->z.crashed || s->z.bad)
        return (int)reason(s);
    plen = dcpx_edid_call(s->z.edid_pay, sizeof s->z.edid_pay, DCPX_EDID_CAP);
    if (!plen)
        return R_ARGS;
    size = cmd_frame(s, E, E->svc_ch, s->z.edid_pay, plen, true, s->z.edid_frm, sizeof s->z.edid_frm);
    if (!size)
        return R_ARGS;
    E->pend_group = 1;
    E->pend_op = DCPX_EDID_CMD;
    E->cmd_pending = true;
    s->z.nowait = true;
    ok = afk_tx(s, E, s->z.edid_frm, size);
    s->z.nowait = was;
    if (!ok) {
        E->cmd_pending = false;
        return R_TX;
    }
    return 0;
}

int dcpx_edid_result(struct dcpx_sess *s, u32 *reason_out, const u8 **rx, u32 *len)
{
    struct afkep *E = &s->z.e[3];

    *rx = NULL;
    *len = 0;
    if (!E->cmd_pending) {
        *reason_out = R_ARGS;
        return 0;
    }
    if (!E->reply_ready) {
        if (!s->z.crashed && !s->z.bad && !s->z.ioerr)
            return 1;
        E->cmd_pending = false;
        *reason_out = reason(s);
        return 0;
    }
    E->cmd_pending = false;
    *reason_out = E->retcode;
    if (!E->retcode && E->rx_blen) {
        cline((const u8 *)E->rxb_pa, E->rx_blen);
        *rx = (const u8 *)E->rxb_pa;
        *len = E->rx_blen;
    }
    return 0;
}

void dcpx_edid_abandon(struct dcpx_sess *s)
{
    s->z.e[3].cmd_pending = false;
}
#endif

/* The result of the posted call: 1 = reply not in yet; 0 = done, *reason 0 when the reply came with AFK retcode 0 (the header check of
 * dcpx_port_send runs, its mismatch is logged and the retcode decides), else the AFK retcode or the session's reason; nothing posted: R_ARGS. */
int dcpx_port_result(struct dcpx_sess *s, u32 *reason_out)
{
    struct afkep *E = s->z.port;
    bool was = s->z.nowait;
    u32 rc = 0;

    if (!E || !E->cmd_pending) {
        *reason_out = R_ARGS;
        return 0;
    }
    if (!E->reply_ready) {
        if (!s->z.crashed && !s->z.bad && !s->z.ioerr)
            return 1;
        E->cmd_pending = false;
        *reason_out = reason(s);
        return 0;
    }
    E->cmd_pending = false;
    rc = E->retcode;
    if (!rc && E->rx_blen >= 0x40) {
        const u8 *rx = (const u8 *)E->rxb_pa;

        cline(rx, 0x80);
        s->z.nowait = true;
        if (dcpx_svc_reply_check(rx, E->rx_blen, E->pend_group, E->pend_op))
            L(s, "TBMON dpx: port post op 0x%x: reply header not echoed (layout differs), AFK retcode 0 taken", E->pend_op);
        s->z.nowait = was;
    }
    *reason_out = rc;
    return 0;
}

/* The reply of the call a handler deferred (DCPX_CALL_DEFER in the no-wait mode): built with the answer, sent through the same reply builder as the
 * immediate reply, never waits. 0 sent, -R_ARGS nothing deferred, -R_BUSY no room for it yet (nothing changed: ask again at the next visit),
 * -R_BAD when the session is dead. */
int dcpx_call_finish(struct dcpx_sess *s, const struct dcpx_answer *a)
{
    struct dcpx_call c;
    u32 rlen;
    bool was = s->z.nowait;
    int rc = 0;

    if (!s->z.dfr.active || !s->z.port)
        return -(int)R_ARGS;
    if (s->z.crashed || s->z.bad)
        return -(int)reason(s);
    if (!afk_room(&s->z.port->tx, sizeof s->z.frame))
        return -(int)R_BUSY;
    s->z.dfr.active = false;
    s->z.nowait = true;
    if (dcpx_call_decode(s->z.dfr.call, s->z.dfr.plen, &c) ||
        !(rlen = dcpx_call_reply(s->z.rep_buf, sizeof s->z.rep_buf, &c, a))) {
        L(s, "TBMON dpx: deferred call: reply fields do not fit: echoed");
        memcpy(s->z.rep_buf, s->z.dfr.call, s->z.dfr.plen);
        rlen = s->z.dfr.plen;
    }
    port_reply_send(s, s->z.port, &s->z.dfr.e, rlen);
    if (s->z.bad)
        rc = -(int)R_BAD;
    s->z.nowait = was;
    return rc;
}

/* the caller's stop test runs through the session (the internal stop tests take the session) */
static bool st_user(struct dcpx_sess *s, void *c)
{
    (void)c;
    return s->z.ustop && s->z.ustop(s->z.uctx);
}

int dcpx_pump(struct dcpx_sess *s, u32 ms, bool (*stop)(void *), void *ctx)
{
    if (s->info.attach_rc != 0)
        return -R_ARGS;
    budget(s, ms + 100);
    s->z.stop_req = false;
    s->z.ustop = stop;
    s->z.uctx = ctx;
    if (pump(s, ms, stop ? st_user : NULL, NULL))
        return 1;
    if (s->z.crashed || s->z.bad || s->z.stop_req)
        return -(int)reason(s);
    return 0;
}

/* no wait here: an empty mailbox ends the call. Loud mode: the budget bounds the sends of the handlers (mb_send's own 200 ms ceiling each).
 * DCPX_F_NOWAIT: no budget loop and no send wait: the deferred frames go out first, then the ring entries an earlier call left, a frame the
 * mailbox does not take is queued, no message is taken while the queue is nearly full, and the log lines go to the ring. */
#define SERVICE_BUDGET_MS 100u

int dcpx_service(struct dcpx_sess *s, u32 max)
{
    u64 msg;
    u32 ep, n = 0;

    if (s->info.attach_rc != 0)
        return -R_ARGS;
    if (s->z.crashed || s->z.bad)
        return -(int)reason(s);
    s->z.nowait = !!(s->z.flags & DCPX_F_NOWAIT);
    if (s->z.nowait) {
        u32 st = s->z.txq.stalls;

        dcpx_txq_drain(&s->z.txq, now_us(), txq_try, s);
        if (s->z.txq.stalls != st)
            L(s, "TBMON dpx: the DCP leaves its mailbox alone: %u frames wait", s->z.txq.n);
        for (u32 i = 0; i < NEP && !s->z.bad; i++)
            if (s->z.e[i].used && s->z.e[i].rx_more)
                afk_rx_drain(s, &s->z.e[i]);
    } else {
        budget(s, SERVICE_BUDGET_MS);
    }
    s->z.stop_req = false;
    while (n < max && !s->z.crashed && !s->z.bad && !s->z.stop_req && !(s->z.nowait && dcpx_txq_room(&s->z.txq) < DCPX_TXQ_RESERVE) && mb_recv(s, &ep, &msg)) {
        handle(s, ep, msg);
        n++;
    }
    s->z.stop_req = false; /* a handler's stop: its reply (retcode set) went out, the session is intact; the caller sees it in its own state */
    s->z.nowait = false;
    if (s->z.crashed || s->z.bad)
        return -(int)reason(s);
    return (int)n;
}

/* ---- a session that was given up ---- */

bool dcpx_revivable(const struct dcpx_sess *s)
{
    return s->info.attach_rc == 0 && (s->z.flags & DCPX_F_NOWAIT) && s->z.bad && !s->z.crashed && !s->z.ioerr;
}

/* The DCP's side of a session cannot be opened again from here: the endpoint's shutdown message (0xc0) leaves its messenger in a state in which every
 * further message is only noted; the way out of it is the firmware's own open(), called when its start / stop votes are all back to "start" after a
 * stop of its own, and no message on the endpoint casts that vote. An INIT on an endpoint that runs is an assertion, that is a crash (read in
 * firmware 1317.60.10: the state table of afk_messenger and its one caller of open()). But the rings, the mailbox and the services live on
 * when only this side has lost its place in a ring, so the reader is set to the writer's position and both sides go on. The entries in between are
 * given up: a port call among them stays without a reply. No wait, no message but the doorbells. */
int dcpx_revive(struct dcpx_sess *s)
{
    u32 drop = 0;

    if (!dcpx_revivable(s))
        return -(int)R_ARGS;
    for (u32 i = 0; i < NEP; i++) { /* judged before anything is changed */
        const struct ring *rx = &s->z.e[i].rx, *tx = &s->z.e[i].tx;

        if (s->z.e[i].used && (!rx->ready || !tx->ready || m32(rx->hdr + DCPZC_WPTR) >= rx->bufsz || m32(rx->hdr + DCPZC_WPTR) % RB_ALIGN_RX ||
                               m32(tx->hdr + DCPZC_WPTR) >= tx->bufsz || m32(tx->hdr + DCPZC_RPTR) >= tx->bufsz))
            return -(int)R_BAD;
    }
    s->z.nowait = true;
    s->z.bad = false;
    s->z.bad_why = NULL;
    s->z.stop_req = false;
    for (u32 i = 0; i < NEP; i++) {
        struct afkep *E = &s->z.e[i];
        u32 r, w;

        if (!E->used)
            continue;
        r = m32(E->rx.hdr + DCPZC_RPTR);
        w = m32(E->rx.hdr + DCPZC_WPTR);
        drop += r >= E->rx.bufsz ? E->rx.bufsz : w >= r ? w - r : E->rx.bufsz - r + w;
        mw32(E->rx.hdr + DCPZC_RPTR, w);
        E->rx_more = E->cmd_pending = E->reply_ready = false;
        if (m32(E->tx.hdr + DCPZC_RPTR) != m32(E->tx.hdr + DCPZC_WPTR))
            tx_bell(s, E->ep, m32(E->tx.hdr + DCPZC_WPTR)); /* a doorbell may have been lost */
    }
    s->info.revived++;
    s->info.rx_dropped += drop;
    L(s, "TBMON dpx: session taken up again, %u bytes of ring given up", drop);
    s->z.nowait = false;
    return 0;
}

const struct dcpx_txq *dcpx_txq(const struct dcpx_sess *s)
{
    return &s->z.txq;
}

const struct dcpx_lring *dcpx_lring(const struct dcpx_sess *s)
{
    return &s->z.lring;
}

/* ---- W3 no-wait DART primitives (guard items G-1, G-2; run by the EL2 tick through the map job, dcpx_svc_core.h section 6b) ----
 * Leaves only through dcpx_leaf.c (the slot window, the PA range admitted for that slot, exact-leaf clearing) and the one TLB-command register
 * the allow table already holds for dart-dcpextN / dart-dispextN. Nothing waits: the flush is one write and one read per call. Refused unless
 * the session is attached and in DCPX_F_NOWAIT mode. which: 0 = dart-dcpext (cacheable leaves), 1 = dart-dispext (uncachable). */

static const struct dart *dart_nw(struct dcpx_sess *s, unsigned which)
{
    if (!(s->z.flags & DCPX_F_NOWAIT) || s->info.attach_rc != 0 || s->z.ioerr || which > 1)
        return NULL;
    return which ? &s->z.disp : &s->z.dcp;
}

void dcpx_slots_set(struct dcpx_sess *s, const struct dcpx_range *rng, unsigned n)
{
    s->z.slot_rng = rng;
    s->z.slot_n = rng && n <= DCPX_SLOT_COUNT ? n : 0;
}

/* 0 done, DCPX_LEAF_E_BOUND, or -1 (refused / a leaf was there / no table / the table write was refused) */
int dcpx_dart_map_nw(struct dcpx_sess *s, unsigned which, u64 iova, u64 pa, u32 n)
{
    const struct dart *d = dart_nw(s, which);
    int rc;

    if (!d)
        return -1;
    s->z.latched = true;
    s->z.pt_err = false;
    rc = dcpx_leaf_map(OPS(s), d->l0, s->z.slot_rng, s->z.slot_n, iova, pa, n, which == 1);
    if (!rc && s->z.pt_err)
        rc = -1;
    sysop("dsb sy");
    return rc;
}

/* 0 done (every leaf was exactly ours), DCPX_LEAF_E_BOUND, or -1 with nothing cleared */
int dcpx_dart_unmap_nw(struct dcpx_sess *s, unsigned which, u64 iova, u64 pa, u32 n)
{
    const struct dart *d = dart_nw(s, which);
    int rc;

    if (!d)
        return -1;
    s->z.pt_err = false;
    rc = dcpx_leaf_unmap(OPS(s), d->l0, s->z.slot_rng, s->z.slot_n, iova, pa, n, which == 1);
    if (!rc && s->z.pt_err)
        rc = -1;
    sysop("dsb sy");
    return rc;
}

void dcpx_dart_flush_range(struct dcpx_sess *s, u64 iova, u32 pages)
{
    struct dart *d = (struct dart *)dart_nw(s, 1);

    if (d) {
        d->rg_iova = iova;
        d->rg_pages = pages;
    }
}

/* one write of the TLB command (flush of this SID); false = refused */
bool dcpx_dart_flush_post(struct dcpx_sess *s, unsigned which)
{
    const struct dart *d = dart_nw(s, which);

    if (!d)
        return false;
    /* dart-dispext gets the T8110 range invalidate of the job's pages (START, END, then CMD; the caller saw the DART idle) */
    if (which == 1 && d->rg_pages) {
        struct dart *m = (struct dart *)d;
        struct dcpx_range_words w;
        bool ok = dcpx_dart_range_words(d->sid, d->rg_iova, d->rg_pages, &w) == 0;

        if (!m->rg_idlog) { /* the version gate is unproven: the id words are logged once, the range path is used whatever they read */
            m->rg_idlog = 1;
            L(s, "TBMON dpx: range flush: dart-dispext%u id %08x %08x %08x %08x", s->idx, r32(s, d->base), r32(s, d->base + 4), r32(s, d->base + 8), r32(s, d->base + 0xc));
        }
        m->rg_pages = 0;
        if (!ok)
            return false;
        sysop("dsb sy");
        dma_wmb();
        dcpx_e1_note(s, 1, w.start, w.cmd); /* kind TLB: a = the range's first-page word (not 0 / 1 as a whole-stream entry's `which`), b = the command */
        w32(s, d->base + DT_TLB_START, w.start);
        w32(s, d->base + DT_TLB_END, w.end);
        dma_wmb();
        w32(s, d->base + DT_TLB_CMD, w.cmd);
        return !s->z.ioerr;
    }
    sysop("dsb sy");
    dma_wmb();
    dcpx_e1_note(s, 1, which, dcpx_dart_flush_word(d->sid));
    w32(s, d->base + DT_TLB_CMD, dcpx_dart_flush_word(d->sid));
    return !s->z.ioerr;
}

/* one read of the TLB command: true = busy (also when the read was refused, so a stuck DART meets the job's ceiling) */
bool dcpx_dart_flush_busy(struct dcpx_sess *s, unsigned which)
{
    const struct dart *d = dart_nw(s, which);

    if (!d)
        return true;
    return !!(r32(s, d->base + DT_TLB_CMD) & DT_TLB_BUSY);
}

/* 1 = exactly our leaf for pa at iova, 0 = empty, < 0 = anything else (or outside the slot window) */
int dcpx_dart_probe(struct dcpx_sess *s, unsigned which, u64 iova, u64 pa)
{
    const struct dart *d = dart_nw(s, which);

    return d ? dcpx_leaf_probe(OPS(s), d->l0, iova, pa, which == 1) : -1;
}

void dcpx_slot_window_probe(struct dcpx_sess *s)
{
    const struct dart *dd[2] = {&s->z.dcp, &s->z.disp};
    u8 ok = 0;

    s->info.slot_win = 0;
    if (s->info.attach_rc != 0)
        return;
    for (unsigned k = 0; k < 2; k++)
        if (dd[k]->l0 && dcpzc_range_free(OPS(s), dd[k]->l0, DCPX_SLOT_IOVA_BASE, DCPX_SLOT_COUNT * (u32)(DCPX_SLOT_SPAN / PG)))
            ok |= (u8)(1u << k);
    s->info.slot_win = ok;
}

/* ---- mode (S12-S16) on disp0-service ---- */

static u32 ib_cmd(struct dcpx_sess *s, u32 op, const void *body, u32 blen, bool oob, bool *is_rc)
{
    u8 pay[PAY_MAX];
    u32 plen = dcpzc_ib_payload(pay, sizeof pay, op, body, blen);

    return plen ? cmd_send(s, &s->z.e[0], s->z.e[0].svc_ch, pay, plen, oob, is_rc) : R_ARGS;
}

static void keep_list(struct dcpx_sess *s, u8 *to, u32 *len)
{
    u32 n = s->z.e[0].rx_blen < LIST_MAX ? s->z.e[0].rx_blen : LIST_MAX;

    cline((void *)s->z.e[0].rxb_pa, DCPZC_IB_BUF);
    memcpy(to, (const u8 *)s->z.e[0].rxb_pa, n);
    *len = n;
}

/* ---- no-wait iBoot-interface posts (disp0-service, e[0]); run by the EL2 tick, like dcpx_port_post ---- */

/* 0 posted, else a reason; see dcpx.h. Same frame as ib_cmd (dcpzc_ib_payload + cmd_frame), sent through the no-wait tx path; no budget, wait or pump. */
/* the tail of both posts: the frame of pay (op's OOB / inline form), pending, sent through the no-wait tx path */
static int ib_send(struct dcpx_sess *s, struct afkep *E, u32 op, const u8 *pay, u32 plen)
{
    u8 m[CMD_MAX];
    u32 size;
    bool was = s->z.nowait, ok;

    size = cmd_frame(s, E, E->svc_ch, pay, plen, dcpx_ib_op_oob(op), m, sizeof m);
    if (!size)
        return R_ARGS;
    E->pend_group = 0;
    E->pend_op = op;
    E->cmd_pending = true;
    s->z.nowait = true;
    ok = afk_tx(s, E, m, size);
    s->z.nowait = was;
    if (!ok) {
        E->cmd_pending = false;
        return R_TX;
    }
    return 0;
}

int dcpx_ib_post(struct dcpx_sess *s, unsigned op, const void *body, unsigned blen)
{
    u8 pay[PAY_MAX];
    u32 plen;
    struct afkep *E = &s->z.e[0];

    if (s->info.attach_rc != 0 || E->svc_ch < 0)
        return R_ARGS;
    if (!dcpx_ib_op_ok(op) || !dcpx_ib_body_ok(op, body, blen))
        return R_ARGS;
    if (!(s->z.flags & DCPX_F_NOWAIT) || E->cmd_pending)
        return R_BUSY;
    if (s->z.crashed || s->z.bad)
        return (int)reason(s);
    plen = dcpzc_ib_payload(pay, sizeof pay, op, body, blen);
    if (!plen)
        return R_ARGS;
    return ib_send(s, E, op, pay, plen);
}

/* The set_layer of a swap (guard item G-3): the v13_3 payload built here from checked numbers (dcpx_layer_ok: iova inside one slot's span, BGRA8 only),
 * never from a caller's bytes. Posted like dcpx_ib_post (inline). */
int dcpx_ib_post_layer(struct dcpx_sess *s, u64 iova, u32 w, u32 h, u32 stride, u32 fmt)
{
    u8 pay[PAY_MAX];
    u32 plen;
    struct afkep *E = &s->z.e[0];

    if (s->info.attach_rc != 0 || E->svc_ch < 0)
        return R_ARGS;
    if (fmt != DCPZC_FMT_BGRA || !dcpx_layer_ok(iova, w, h, stride))
        return R_ARGS;
    if (!(s->z.flags & DCPX_F_NOWAIT) || E->cmd_pending)
        return R_BUSY;
    if (s->z.crashed || s->z.bad)
        return (int)reason(s);
    plen = dcpzc_layer_v13_3(pay, sizeof pay, iova, w, h, stride, fmt);
    if (!plen)
        return R_ARGS;
    return ib_send(s, E, DCPX_IB_SET_LAYER, pay, plen);
}

#ifdef OB_DCPX_LATCH
/* The question of the latch poll: the body is built here from the id alone (dcpx_ib_wait_body). Posted like dcpx_ib_post (inline). */
int dcpx_ib_post_wait(struct dcpx_sess *s, u32 swap_id)
{
    u8 pay[PAY_MAX];
    u32 body[4], plen;
    struct afkep *E = &s->z.e[0];

    if (s->info.attach_rc != 0 || E->svc_ch < 0 || dcpx_ib_wait_body(swap_id, body))
        return R_ARGS;
    if (!(s->z.flags & DCPX_F_NOWAIT) || E->cmd_pending)
        return R_BUSY;
    if (s->z.crashed || s->z.bad)
        return (int)reason(s);
    plen = dcpzc_ib_payload(pay, sizeof pay, DCPZC_OP_SWAP_WAIT, body, sizeof body);
    if (!plen)
        return R_ARGS;
    return ib_send(s, E, DCPZC_OP_SWAP_WAIT, pay, plen);
}
#endif

void dcpx_ib_abandon(struct dcpx_sess *s)
{
    s->z.e[0].cmd_pending = false;
}

int dcpx_ib_result(struct dcpx_sess *s, u32 *reason_out, u32 *rx_blen)
{
    struct afkep *E = &s->z.e[0];

    *rx_blen = 0;
    if (!E->cmd_pending) {
        *reason_out = R_ARGS;
        return 0;
    }
    if (!E->reply_ready) {
        if (!s->z.crashed && !s->z.bad && !s->z.ioerr)
            return 1;
        E->cmd_pending = false;
        *reason_out = reason(s);
        return 0;
    }
    E->cmd_pending = false;
    *reason_out = E->retcode;
    *rx_blen = E->rx_blen;
    return 0;
}

const u8 *dcpx_ib_rx(struct dcpx_sess *s, u32 *len)
{
    struct afkep *E = &s->z.e[0];

    *len = 0;
    if (E->cmd_pending || !E->reply_ready || !E->rx_blen)
        return NULL;
    cline((void *)E->rxb_pa, DCPZC_IB_BUF);
    *len = E->rx_blen;
    return (const u8 *)E->rxb_pa;
}

int dcpx_ib_lists(struct dcpx_sess *s)
{
    struct afkep *E = &s->z.e[0];

    if (E->cmd_pending || !E->reply_ready)
        return R_ARGS;
    if (E->pend_op == DCPZC_OP_GET_TIMING)
        keep_list(s, s->z.tm, &s->z.tm_len);
    else if (E->pend_op == DCPZC_OP_GET_COLOR)
        keep_list(s, s->z.cm, &s->z.cm_len);
    else
        return R_ARGS;
    return 0;
}

static void log_list(struct dcpx_sess *s, const char *tag, const u8 *l, u32 len, u32 max)
{
    u32 n = dcpx_mode_count(l, len);

    L(s, "TBMON dpx: %s list len %u entries %u", tag, len, n);
    for (u32 i = 0; i < n && i < max; i++) {
        const u8 *e = dcpx_mode_entry(l, len, i);
        u32 w[6];

        memcpy(w, e, sizeof w);
        L(s, "TBMON dpx: %s[%u] %08x %08x %08x %08x %08x %08x", tag, i, w[0], w[1], w[2], w[3], w[4], w[5]);
    }
}

static int mode_fail(struct dcpx_sess *s, int step, const char *name, u32 rc, bool is_rc)
{
    L(s, "TBV DPX MODE FAIL stage=%s step=%d %s=0x%x why=%s at %lu ms", name, step, is_rc ? "retcode" : "reason", rc, is_rc ? "dcp" : dcpx_why(s),
      ms_now(s));
    return step;
}

int dcpx_mode(struct dcpx_sess *s, u64 fb_pa, u64 fb_len, u32 w, u32 h, u32 hz, u32 stride)
{
    const struct dart *both[2] = {&s->z.dcp, &s->z.disp};
    u32 rc, fb_pages, picked = 0;
    bool is_rc = false;
    u8 body[DCPX_MODE_BODY];
    u64 fb_iova;
    const char *why;

    if (s->info.attach_rc != 0 || s->z.e[0].svc_ch < 0)
        return mode_fail(s, 12, "attach", R_ARGS, false);
    if (!fb_pa || (fb_pa & (POOL_ALIGN - 1)) || (u64)stride * h > fb_len || fb_len > (u64)FB_MAX_PAGES * PG || (u64)stride < (u64)w * 4)
        return mode_fail(s, 12, "args", R_ARGS, false);
    budget(s, BUDGET_MS);
    s->z.stop_req = false;
    s->z.fb = fb_pa;
    s->z.fb_len = fb_len;
    s->info.fb = fb_pa;
    s->info.fb_len = fb_len;

    /* S12: get_hpd == 1 */
    rc = ib_cmd(s, DCPZC_OP_GET_HPD, NULL, 0, true, &is_rc);
    if (rc)
        return mode_fail(s, 12, "hpd", rc, is_rc);
    {
        const u8 *rx = (const u8 *)s->z.e[0].rxb_pa;
        u32 op;

        cline(rx, 0x40);
        memcpy(&op, rx, 4);
        L(s, "TBMON dpx: get_hpd op %u blen %u hpd %u", op, s->z.e[0].rx_blen, rx[8]);
        if (s->z.e[0].rx_blen < 20 || op != DCPZC_OP_GET_HPD)
            return mode_fail(s, 12, "hpd", R_BAD, false);
        if (rx[8] != 1) /* the external pipe said "AP not ready yet, mark hot-plug pending" (HW tb5dp-h2h5-a): the lists decide */
            L(s, "TBMON dpx: get_hpd says %u: going on to the mode lists", rx[8]);
    }
    /* S13: the lists, the pick */
    rc = ib_cmd(s, DCPZC_OP_GET_TIMING, NULL, 0, true, &is_rc);
    if (rc)
        return mode_fail(s, 13, "timing", rc, is_rc);
    keep_list(s, s->z.tm, &s->z.tm_len);
    rc = ib_cmd(s, DCPZC_OP_GET_COLOR, NULL, 0, true, &is_rc);
    if (rc)
        return mode_fail(s, 13, "color", rc, is_rc);
    keep_list(s, s->z.cm, &s->z.cm_len);
    log_list(s, "timing", s->z.tm, s->z.tm_len, 24);
    log_list(s, "color", s->z.cm, s->z.cm_len, 8);
    rc = (u32)dcpx_pick_mode(s->z.tm, s->z.tm_len, s->z.cm, s->z.cm_len, w, h, hz, body, &picked);
    if (rc)
        return mode_fail(s, 13, "pick", rc, false);
    L(s, "TBMON dpx: picked timing[%u] %ux%u@%u", picked, w, h, hz);

    /* S14: the framebuffer in both DARTs at one free IOVA */
    fb_pages = (u32)(ALIGN_UP((u64)stride * h, PG) / PG);
    fb_iova = pick_iova(s, both, 2, FB_IOVA_LO, FB_IOVA_HI, FB_IOVA_ALIGN, fb_pages);
    if (!fb_iova)
        return mode_fail(s, 14, "fbmap-iova", R_DART, false);
    if (!dart_map(s, &s->z.dcp, fb_iova, fb_pa, fb_pages, false, DART_DCP_BASE + ERR_DCP, &why) ||
        !dart_map(s, &s->z.disp, fb_iova, fb_pa, fb_pages, true, DART_DISP_BASE + ERR_DISP, &why)) {
        L(s, "TBMON dpx: fbmap refused why=%s iova 0x%lx", why, fb_iova);
        return mode_fail(s, 14, "fbmap", R_DART, false);
    }
    s->info.fb_iova = fb_iova;
    L(s, "TBMON dpx: fbmap ok iova 0x%lx pages %u", fb_iova, fb_pages);

    /* S15: set_power(1), settle, set_mode */
    {
        u32 on = 1;

        rc = ib_cmd(s, DCPZC_OP_SET_POWER, &on, sizeof on, false, &is_rc);
        if (rc)
            return mode_fail(s, 15, "power", rc, is_rc);
        pump(s, T_SETTLE, NULL, NULL);
        if (s->z.crashed || s->z.bad || s->z.stop_req)
            return mode_fail(s, 15, "power-settle", reason(s), false);
    }
    rc = ib_cmd(s, DCPZC_OP_SET_MODE, body, sizeof body, false, &is_rc);
    L(s, "TBMON dpx: set_mode rc 0x%x%s", rc, is_rc ? " (retcode)" : "");
    if (rc)
        return mode_fail(s, 15, "set_mode", rc, is_rc);
    pump(s, T_SETTLE, NULL, NULL);
    if (s->z.crashed || s->z.bad || s->z.stop_req)
        return mode_fail(s, 15, "mode-settle", reason(s), false);

    /* S16: swap_begin, set_layer (v13_3), swap_end */
    rc = ib_cmd(s, DCPZC_OP_SWAP_BEGIN, NULL, 0, true, &is_rc);
    if (rc)
        return mode_fail(s, 16, "swap_begin", rc, is_rc);
    if (s->z.e[0].rx_blen < 0x18)
        return mode_fail(s, 16, "swap_begin", R_BAD, false);
    {
        u8 lay[PAY_MAX];
        u32 n = dcpzc_layer_v13_3(lay, sizeof lay, fb_iova, w, h, stride, DCPZC_FMT_BGRA), swap_id;

        cline((void *)s->z.e[0].rxb_pa, 0x40);
        memcpy(&swap_id, (const u8 *)s->z.e[0].rxb_pa + 0x14, 4);
        L(s, "TBMON dpx: swap_begin id %u", swap_id);
        if (!n)
            return mode_fail(s, 16, "set_layer", R_ARGS, false);
        rc = cmd_send(s, &s->z.e[0], s->z.e[0].svc_ch, lay, n, false, &is_rc);
        if (rc)
            return mode_fail(s, 16, "set_layer", rc, is_rc);
    }
    {
        static const u8 zero[12];

        rc = ib_cmd(s, DCPZC_OP_SWAP_END, zero, sizeof zero, false, &is_rc);
        if (rc)
            return mode_fail(s, 16, "swap_end", rc, is_rc);
    }
    L(s, "TBMON dpx: swap_end ok at %lu ms", ms_now(s));
    return 0;
}
