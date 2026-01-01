/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

/*
 * Debug-only DCP state probe (make DCP_PROBE=1; the default image does not link this file).
 * Run on the main core with "monitor call <base + dcp_probe> <step> [arg]":
 *   step 0  read-only dump: boot-args video, ADT nodes of dcp/disp0/dart-dcp/dart-disp0, ADT-wide
 *           search for the handoff plane properties, ASC CPU_CONTROL and mailbox control words
 *           (no RECV register is read, so nothing is consumed), DART TCR/TTBR per SID and a
 *           read-only walk of the live tables (the IOVA of the boot framebuffer), a scanout hash
 *   step 1  walk dart-dcp SID 23 (the mapper's base), drain whatever the DCP has queued (logged),
 *           then one RTKit handshake (IOP power INIT, HELLO ack, EPMAP replies, START_EP of the
 *           system endpoints whose bit is set in arg[31:0], e.g. BIT(2) syslog; 0 starts none,
 *           0x11c is probe 1's set; AP power ON after IOP power ON), every message both ways logged
 *           and timestamped. A buffer request with an address is answered with the request word
 *           echoed (observation: the address is a PA, not translated). One with address
 *           0 gets a new zeroed buffer mapped into SID 23 (map_buf) and a reply carrying its DVA:
 *           the full IOVA (experiment A), or with arg bit 32 the IOVA with bit 40 (vm-base)
 *           cleared (experiment B). If the map is refused the step stops (bit 0x200). Bounded.
 *   step 2  re-read ASC/DART state and the scanout hash, then serve the system endpoints for
 *           arg ms (default 3000), logging everything (a crash shows as a crashlog message)
 *   step 3  START_EP of endpoint arg[7:0] (an app endpoint from the EPMAP, or system endpoint 2,
 *           3, 4 or 8), then serve arg[31:16] ms (0: 3 s), logging; app endpoint messages are
 *           logged, not answered
 *   step 4  dartwalk: dart-dcp SID 23 and dart-disp0 SID 0 tables, read only, three levels when
 *           TCR bit 3 is set; the IOVA and leaf PTE of the boot framebuffer in each; with arg
 *           bit 0 also dart-disp0 instance 1 (reg[1]) SID 0 when instance 0 does not map it
 *   step 5  the AFK ring on 0x23 after a completed step 1: START_EP, RBEP_INIT, GETBUF served with
 *           map_buf, INIT_TX/INIT_RX, START; a bounded wait of arg[31:16] ms (0: 3 s) for the
 *           announces (AP-side AFKEPV2 framing); if disp0-service is announced (and arg bit 0 is
 *           clear) OPEN on its channel, then only the read-only ops get_hpd, get_timing_modes,
 *           get_color_modes, with a liveness check after every write (step_afk for arg bits 1-3)
 *   step 6  hardware test 2f, surface: build a 3456 x 2234 BGRA8888 buffer of 8 colour bars (1885 16K pages,
 *           from the OpenBoot heap), clean it to PoC, and map it at one IOVA >= 0x10010000000 that a
 *           walk proves unmapped in dart-dcp SID 23 and in dart-disp0 SID 0 (the first dart-disp0
 *           write)
 *   step 7  hardware test 2f, swap: arg[31:16] ms of countdown (the caller has warned the user), then
 *           swap_begin / swap_set_layer (v13_3 form) / swap_end to the new surface, a hold of
 *           arg[15:8] s (0: 30), the same sequence back to the iBoot surface; arg bit 0 = surface
 *           format code 1 instead of 2, bit 1 = set_power(1) and set_mode first (variant B), bit 2 =
 *           no swap back
 *   steps 8-10  hardware test 2g, the swap split so the display freezes only briefly and with a framing for the
 *           commands that return no reply body (p2f: OOB + OOB response panicked the IOP, ASSERT
 *           AFKEPCommandContext.cpp:215): 8 = set_power(1) with framing arg[3:0] (1 inline B, 2 OOB with
 *           rx size 0 = A, 3 = OOB with a 16-byte rxbuf = C), 9 = swap_begin / swap_set_layer /
 *           swap_end to the bars with that framing (bit 4 = format code 1), 10 = the same back to the
 *           iBoot surface; the hold between 9 and 10 is outside any call
 * Mapping (map_buf): dart.c (two levels, wrong for these tables) is not used. Leaves go into iBoot's
 * own SID 23 tables at IOVAs from MAP_IOVA0 up, each slot proved empty first; an existing entry is
 * never changed or removed; a missing L1/L2 table is allocated only if a slot needs it. Only step 6
 * writes to dart-disp0, the same way.
 * Never sends set_surface, set_power(0), power-off, shutdown or RBEP_SHUTDOWN message; the only disp0
 * commands are step 5's read-only queries and step 7's swap ops (set_power(1) and set_mode only in
 * its variant B). AP_PWR_STATE is sent only once, in the handshake (a repeat was followed by an IOP
 * crash in p2e-a). Never calls display_shutdown, dart_shutdown, pmgr_reset, dcp_init or rtkit_boot.
 */

#include "adt.h"
#include "dcp/parser.h"
#include "asc.h"
#include "heap_holes.h"
#include "malloc.h"
#include "memory.h"
#include "string.h"
#include "types.h"
#include "utils.h"
#include "xnuboot.h"

#define P(...) printf("dcpp: " __VA_ARGS__)

#define DCP_PATH       "/arm-io/dcp"
#define DCP_DART_PATH  "/arm-io/dart-dcp"
#define DISP_DART_PATH "/arm-io/dart-disp0"
#define DISP_PATH      "/arm-io/disp0"

/* asc.c's offsets */
#define ASC_CPU_CONTROL      0x44
#define ASC_MBOX_A2I_CONTROL 0x8110
#define ASC_MBOX_I2A_CONTROL 0x8114
#define ASC_MBOX_FULL        BIT(16)
#define ASC_MBOX_EMPTY       BIT(17)

/* dart.c's T8110 offsets */
#define T8110_TCR     0x1000
#define T8110_TTBR    0x1400
#define T8110_PROTECT 0x200
#define T8110_ENABLE  0xc00
#define T8110_TTBR_V  BIT(0)
#define T8110_TTBR_A  GENMASK(29, 2)
#define T6000_PTE_OFF GENMASK(39, 10)
#define PTE_VALID     BIT(0)
/* [mine] TCR bit 3 read as "three table levels": set (TCR 0x9) on every live M5 table whose top
 * entry points to a table that again holds table pointers (probe 1); dart.c knows two levels */
#define T8110_TCR_3LVL BIT(3)
#define PTE_SP_START   GENMASK(63, 52) /* dart.c's names */
#define PTE_SP_END     GENMASK(51, 40)
#define PTE_BIT1       BIT(1) /* dart.c: T6000 "realtime" */
#define PTE_LOW        GENMASK(9, 2)
#define TBL_N          2048
#define WALK_MAX_TBL   512
/* dart.c's T8110 TLB command (dart_t8110_tlb_invalidate) */
#define T8110_TLB_CMD           0x80
#define T8110_TLB_CMD_BUSY      BIT(31)
#define T8110_TLB_CMD_OP        GENMASK(10, 8)
#define T8110_TLB_CMD_FLUSH_SID 1
#define T8110_TLB_CMD_STREAM    GENMASK(7, 0)
/* [mine] the flags of every iBoot leaf in dart-dcp SID 23 except one run (hardware test 2a: 0x...01,
 * sp_start 0, sp_end 0xfff); map_ready checks the boot FB leaf carries exactly these */
#define DCP_LEAF_FLAGS (FIELD_PREP(PTE_SP_END, 0xfff) | PTE_VALID)
/* [mine] free in hardware test 2a: inside L1[5]'s existing L2 table (0x1000a000000..0x1000c000000),
 * 3.2 MiB above the end of the last iBoot run (0x1000accc000); map_buf re-proves it per boot */
#define MAP_IOVA0    0x1000b000000ul
#define MAP_IOVA_END 0x1000e000000ul
#define MAP_MAX_PG   256 /* 4 MiB: the largest AFK GETBUF size field (16 bits of 64 B) */
#define DVA_VM_BASE  BIT(40) /* ADT dart-dcp vm-base */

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
#define BUF_ADDR        GENMASK(43, 0) /* observation: 44 bits */
#define BUF_ECHO_KEEP   GENMASK(59, 0) /* observation: reply = BIT(52) | (req & 0x0fffffffffffffff) */
#define SYSLOG_INIT     8
#define SYSLOG_LOG      5
#define EP_MGMT         0
#define EP_CRASHLOG     1
#define EP_SYSLOG       2
#define EP_DEBUG        3
#define EP_IOREPORT     4
#define EP_OSLOG        8
#define EP_IBOOT        0x23 /* dcp_iboot.c's DCP_IBOOT_ENDPOINT; observation: EPIC disp0-service route */

struct tr {
    u64 t_us;
    u64 msg;
    u32 ep;
    char dir; /* 'T' to the DCP, 'R' from it */
};

#define TR_MAX 768
static struct tr trace[TR_MAX];
static u32 tr_n, tr_lost;
static u64 t0;

static asc_dev_t *asc;
static uintptr_t asc_cpu;
static u32 dcp_sid = ~0u;
static u32 epmap[8];
static bool hello_seen, epmap_done, ap_sent, crashed;
static bool need_map; /* a buffer request with address 0 came: the current step stops */
static u32 iop_power = ~0u, ap_power = ~0u;
static u32 hello_min, hello_max;
static bool watch_a2i;             /* step 5: every TX is followed by an A2I drain check */
static u32 a2i_stuck;              /* TXs whose A2I mailbox did not drain in 20 ms */
static u64 sys_start; /* BIT(ep) of the system endpoints step 1 starts after the EPMAP */

struct pbuf {
    u64 pa;   /* the address the IOP supplied (a PA, observation), or our buffer's PA */
    u64 xlat; /* the IOP-supplied address read as a SID 23 IOVA: its PA, 0 when not mapped */
    u64 dva;  /* our buffer's IOVA in SID 23, 0 when the IOP supplied the address */
    u64 sz;
    u64 req; /* the request word, 0 = none yet */
};
static struct pbuf buf_crash, buf_syslog, buf_ioreport, buf_oslog;
static u32 syslog_cnt, syslog_size, syslog_lines;

/* the SID 23 mapper */
static u64 dcp_dart_base, dcp_l0, map_flags, map_next = MAP_IOVA0, dcp_fb_iova = ~0ul;
static u32 map_pages, map_tables, map_flushes;
static bool map_ok, map_tried, dva_offset_form;

static u64 now_us(void)
{
    return ticks_to_usecs(get_ticks() - t0);
}

static void tr_add(char dir, u32 ep, u64 msg)
{
    if (tr_n >= TR_MAX) {
        tr_lost++;
        return;
    }
    trace[tr_n++] = (struct tr){.t_us = now_us(), .msg = msg, .ep = ep, .dir = dir};
}

static void tr_flush(void)
{
    for (u32 i = 0; i < tr_n; i++)
        P("t=%lu us %s ep=0x%02x msg=0x%016lx type=0x%lx\n", trace[i].t_us,
          trace[i].dir == 'T' ? "TX" : "RX", trace[i].ep, trace[i].msg,
          trace[i].ep >= 0x20 ? FIELD_GET(GENMASK(63, 48), trace[i].msg)
                              : FIELD_GET(MGMT_TYPE, trace[i].msg));
    if (tr_lost)
        P("trace: %u messages not recorded (buffer full)\n", tr_lost);
    tr_n = tr_lost = 0;
}

/* pa is DRAM (memory.c's identity map of RAM) and the stage-1 MMU maps it for reading (AT S1E2R,
 * PAR_EL1.F clear): never an MMIO read through a garbage table pointer */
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

static bool readable(u64 pa)
{
    return s1_ok(pa, false);
}

static u64 fnv(const volatile u8 *p, size_t n, u64 h)
{
    for (size_t i = 0; i < n; i++)
        h = (h ^ p[i]) * 0x100000001b3ul;
    return h;
}

/* one row of every 64, so a hash costs about 50 rows of the scanout */
static void fb_hash(const char *when)
{
    struct boot_video *v = &cur_boot_args.video;
    u64 h = 0xcbf29ce484222325ul;

    if (!v->base || !readable(v->base)) {
        P("fb %s: scanout 0x%lx not mapped\n", when, v->base);
        return;
    }
    for (u64 y = 0; y < v->height; y += 64)
        h = fnv((const volatile u8 *)(v->base + y * v->stride), v->stride, h);
    P("fb %s: hash 0x%016lx (rows 0,64,..)\n", when, h);
}

static void hexdump_prop(const struct adt_property *p)
{
    const u8 *v = p->value;
    u32 n = p->size;
    bool str = n > 1 && v[n - 1] == 0 && v[0] >= 0x20 && v[0] <= 0x7e;
    char hex[3 * 64 + 1], text[129];
    u32 k = 0;

    for (u32 i = 0; str && i + 1 < n; i++)
        if ((v[i] < 0x20 || v[i] > 0x7e) && v[i] != 0)
            str = false;
    if (str) { /* string lists: NUL shown as | */
        for (k = 0; k + 1 < n && k < sizeof text - 1; k++)
            text[k] = v[k] ? v[k] : '|';
        text[k] = 0;
        P("  %-32s [%u] \"%s\"\n", p->name, n, text);
        return;
    }
    for (u32 i = 0; i < n && i < 64; i++)
        k += snprintf(hex + k, sizeof hex - k, "%02x ", v[i]);
    hex[k] = 0;
    P("  %-32s [%u] %s%s\n", p->name, n, hex, n > 64 ? "..." : "");
}

static void dump_node(const char *path, int node)
{
    int pathv[8];

    if (adt_path_offset_trace(adt, path, pathv) < 0) {
        P("adt: %s not found\n", path);
        return;
    }
    P("adt: %s (%s)\n", path, adt_get_name(adt, node));
    for (int i = 0; i < 6; i++) {
        u64 a, s;
        if (adt_get_reg(adt, pathv, "reg", i, &a, &s) < 0)
            break;
        P("  reg[%d] = 0x%lx size 0x%lx\n", i, a, s);
    }
    ADT_FOREACH_PROPERTY(adt, node, prop)
    {
        hexdump_prop(prop);
    }
}

static void dump_tree(const char *path)
{
    char sub[96];
    int node = adt_path_offset(adt, path);

    if (node < 0) {
        P("adt: %s not found\n", path);
        return;
    }
    dump_node(path, node);
    int n = adt_get_child_count(adt, node), child = adt_first_child_offset(adt, node);
    for (int i = 0; i < n; i++, child = i < n ? adt_next_sibling_offset(adt, child) : child) {
        snprintf(sub, sizeof sub, "%s/%s", path, adt_get_name(adt, child));
        dump_node(sub, child);
    }
}

static const char *const plane_props[] = {"aperture-phys-addr", "plane-count", "plane-stride"};

static void search_node(int node, char *path, size_t len, int depth)
{
    ADT_FOREACH_PROPERTY(adt, node, prop)
    {
        bool hit = strstr(prop->name, "aperture") != NULL;
        for (u32 i = 0; i < sizeof plane_props / sizeof plane_props[0]; i++)
            hit = hit || !strcmp(prop->name, plane_props[i]);
        if (hit) {
            P("adt search: %s\n", path);
            hexdump_prop(prop);
        }
    }
    if (depth >= 12)
        return;
    /* not ADT_FOREACH_CHILD: it asks for the sibling after the last child, and the Rust ADT
     * panics (BadOffset) when that is past the end of the tree, as for the last node of all */
    int n = adt_get_child_count(adt, node), child = adt_first_child_offset(adt, node);
    for (int i = 0; i < n; i++, child = i < n ? adt_next_sibling_offset(adt, child) : child) {
        size_t l = strlen(path);
        snprintf(path + l, len - l, "/%s", adt_get_name(adt, child));
        search_node(child, path, len, depth + 1);
        path[l] = 0;
    }
}

static int reg_of(const char *path, int idx, u64 *base, u64 *size)
{
    int pathv[8];

    if (adt_path_offset_trace(adt, path, pathv) < 0)
        return -1;
    return adt_get_reg(adt, pathv, "reg", idx, base, size);
}

static void dump_asc(const char *when)
{
    u64 base;

    if (reg_of(DCP_PATH, 0, &base, NULL) < 0) {
        P("asc %s: no %s reg\n", when, DCP_PATH);
        return;
    }
    u32 cpu = read32(base + ASC_CPU_CONTROL);
    u32 a2i = read32(base + ASC_MBOX_A2I_CONTROL);
    u32 i2a = read32(base + ASC_MBOX_I2A_CONTROL);
    P("asc %s: base 0x%lx CPU_CONTROL=0x%08x (RUN %u) A2I_CONTROL=0x%08x (full %u empty %u) "
      "I2A_CONTROL=0x%08x (full %u empty %u)\n",
      when, base, cpu, !!(cpu & 0x10), a2i, !!(a2i & ASC_MBOX_FULL), !!(a2i & ASC_MBOX_EMPTY), i2a,
      !!(i2a & ASC_MBOX_FULL), !!(i2a & ASC_MBOX_EMPTY));
}

/* Read-only walk of one T8110 stream's tables, two or three levels of 2048 entries (16K pages):
 * coalesced runs of leaves, and where the boot framebuffer's pages are. */
struct walk {
    const char *name;
    u32 sid, levels;
    u64 fb_lo, fb_hi; /* boot framebuffer PA range, 16K pages */
    u32 tables[3], unreadable, tbl_printed;
    bool truncated;
    u32 sp_in_table; /* table pointers with subpage bits: they would be leaves, the level count is wrong */
    u64 leaves, leaf_no_sp, runs;
    u64 run_iova, run_pa, run_n, run_pte;
    u64 fb_iova, fb_pte, fb_path[3]; /* leaf that maps fb_lo, and the entries leading to it */
    u64 any_iova, any_pa, any_n;     /* first leaf into [fb_lo - 64K, fb_hi), and how many */
    u64 path[3];
};

static u32 lvl_shift(u32 levels, u32 lvl)
{
    return 14 + 11 * (levels - 1 - lvl);
}

static void pte_flags(char *out, size_t n, u64 e)
{
    snprintf(out, n, "sp_start 0x%lx sp_end 0x%lx bit1 %lu bits[9:2] 0x%lx bits[63:52]|[9:0] 0x%lx",
             FIELD_GET(PTE_SP_START, e), FIELD_GET(PTE_SP_END, e), FIELD_GET(PTE_BIT1, e),
             FIELD_GET(PTE_LOW, e), e & (GENMASK(63, 52) | GENMASK(9, 0)));
}

static void run_flush(struct walk *w)
{
    if (!w->run_n)
        return;
    if (w->runs < 48)
        P("dart %s sid %u: run iova 0x%lx -> pa 0x%lx, %lu pages, first pte 0x%016lx\n", w->name,
          w->sid, w->run_iova, w->run_pa, w->run_n, w->run_pte);
    w->runs++;
    w->run_n = 0;
}

static void leaf(struct walk *w, u64 iova, u64 pa, u64 e)
{
    w->leaves++;
    if (!FIELD_GET(PTE_SP_END, e))
        w->leaf_no_sp++;
    if (pa == w->fb_lo && w->fb_iova == ~0ul) {
        w->fb_iova = iova;
        w->fb_pte = e;
        memcpy(w->fb_path, w->path, sizeof w->path);
    }
    if (pa + 0x10000 >= w->fb_lo && pa < w->fb_hi) {
        if (!w->any_n) {
            w->any_iova = iova;
            w->any_pa = pa;
        }
        w->any_n++;
    }
    if (w->run_n && iova == w->run_iova + w->run_n * SZ_16K &&
        pa == w->run_pa + w->run_n * SZ_16K) {
        w->run_n++;
        return;
    }
    run_flush(w);
    w->run_iova = iova;
    w->run_pa = pa;
    w->run_pte = e;
    w->run_n = 1;
}

static void walk_tbl(struct walk *w, u32 lvl, u64 tpa, u64 iova0)
{
    if (w->tables[0] + w->tables[1] + w->tables[2] >= WALK_MAX_TBL) {
        w->truncated = true;
        return;
    }
    if (!readable(tpa)) {
        w->unreadable++;
        P("dart %s sid %u: L%u table 0x%lx (iova 0x%lx) not mapped in stage 1, not walked\n",
          w->name, w->sid, lvl, tpa, iova0);
        return;
    }
    w->tables[lvl]++;
    for (u32 i = 0; i < TBL_N; i++) {
        u64 e = read64(tpa + 8 * i);
        if (!(e & PTE_VALID))
            continue;
        u64 iova = iova0 | ((u64)i << lvl_shift(w->levels, lvl));
        u64 pa = FIELD_GET(T6000_PTE_OFF, e) << 14;
        w->path[lvl] = e;
        if (lvl + 1 == w->levels) {
            leaf(w, iova, pa, e);
            continue;
        }
        if (e & (PTE_SP_START | PTE_SP_END))
            w->sp_in_table++;
        if (w->tbl_printed++ < 24)
            P("dart %s sid %u: L%u[%u]=0x%016lx -> table 0x%lx (iova 0x%lx)\n", w->name, w->sid,
              lvl, i, e, pa, iova);
        walk_tbl(w, lvl + 1, pa, iova);
    }
}

/* the leaf PTE of iova, false when a level is invalid or not readable */
static bool lookup(u64 l1pa, u32 levels, u64 iova, u64 *pte)
{
    u64 tpa = l1pa;

    for (u32 l = 0; l < levels; l++) {
        if (!readable(tpa))
            return false;
        u64 e = read64(tpa + 8 * ((iova >> lvl_shift(levels, l)) & (TBL_N - 1)));
        if (!(e & PTE_VALID))
            return false;
        if (l + 1 == levels) {
            *pte = e;
            return true;
        }
        tpa = FIELD_GET(T6000_PTE_OFF, e) << 14;
    }
    return false;
}

/* The iova of every page of the boot framebuffer must map it in order, with one set of flags. */
static void check_fb_run(const struct walk *w, u64 l1pa)
{
    u64 size = w->fb_hi - w->fb_lo, ok = 0, flags = w->fb_pte & ~T6000_PTE_OFF, same = 0, pte;

    for (u64 off = 0; off < size; off += SZ_16K) {
        if (!lookup(l1pa, w->levels, w->fb_iova + off, &pte) ||
            (FIELD_GET(T6000_PTE_OFF, pte) << 14) != w->fb_lo + off)
            break;
        ok += SZ_16K;
        same += (pte & ~T6000_PTE_OFF) == flags;
    }
    P("dart %s sid %u: fb 0x%lx..0x%lx mapped contiguously from iova 0x%lx for 0x%lx of 0x%lx "
      "bytes, %lu of %lu pages with the first page's flags\n",
      w->name, w->sid, w->fb_lo, w->fb_hi, w->fb_iova, ok, size, same, ok / SZ_16K);
    /* one page either side: is the mapping wider than the boot-args surface? */
    if (w->fb_iova >= SZ_16K && lookup(l1pa, w->levels, w->fb_iova - SZ_16K, &pte))
        P("dart %s sid %u: iova fb-16K -> pte 0x%016lx\n", w->name, w->sid, pte);
    if (lookup(l1pa, w->levels, w->fb_iova + size, &pte))
        P("dart %s sid %u: iova fb+size -> pte 0x%016lx\n", w->name, w->sid, pte);
}

static u64 walk(const char *name, u32 sid, u64 l1pa, u32 tcr)
{
    struct boot_video *v = &cur_boot_args.video;
    struct walk w = {
        .name = name,
        .sid = sid,
        .levels = (tcr & T8110_TCR_3LVL) ? 3 : 2,
        .fb_lo = ALIGN_DOWN(v->base, SZ_16K),
        .fb_hi = ALIGN_UP(v->base + v->stride * v->height, SZ_16K),
        .fb_iova = ~0ul,
    };
    char fl[160];

    P("dart %s sid %u: TCR=0x%08x bit3 %u -> %u-level walk from 0x%lx\n", name, sid, tcr,
      !!(tcr & T8110_TCR_3LVL), w.levels, l1pa);
    walk_tbl(&w, 0, l1pa, 0);
    run_flush(&w);
    P("dart %s sid %u: tables read L0 %u L1 %u L2 %u, unreadable %u%s; %lu leaves in %lu runs; "
      "table entries with subpage bits %u, leaves without sp_end %lu\n",
      name, sid, w.tables[0], w.tables[1], w.tables[2], w.unreadable,
      w.truncated ? " (TRUNCATED at the table bound)" : "", w.leaves, w.runs, w.sp_in_table,
      w.leaf_no_sp);
    if (w.any_n)
        P("dart %s sid %u: %lu leaves point into fb-64K..fb end, first iova 0x%lx -> pa 0x%lx\n",
          name, sid, w.any_n, w.any_iova, w.any_pa);
    if (w.fb_iova == ~0ul) {
        P("dart %s sid %u: pa 0x%lx (boot fb) at iova (none)\n", name, sid, w.fb_lo);
        return ~0ul;
    }
    pte_flags(fl, sizeof fl, w.fb_pte);
    P("dart %s sid %u: pa 0x%lx (boot fb) at iova 0x%lx, leaf pte 0x%016lx (%s)\n", name, sid,
      w.fb_lo, w.fb_iova, w.fb_pte, fl);
    for (u32 l = 0; l + 1 < w.levels; l++)
        P("dart %s sid %u: fb path L%u[%lu]=0x%016lx\n", name, sid, l,
          (w.fb_iova >> lvl_shift(w.levels, l)) & (TBL_N - 1), w.fb_path[l]);
    check_fb_run(&w, l1pa);
    return w.fb_iova;
}

static u64 dump_dart(const char *name, const char *path, int reg_idx, int want_sid, bool walk_all)
{
    u64 base, size, found = ~0ul;
    int node = adt_path_offset(adt, path);

    if (node < 0 || reg_of(path, reg_idx, &base, &size) < 0) {
        P("dart %s: %s reg[%d] not found\n", name, path, reg_idx);
        return found;
    }
    if (!adt_is_compatible(adt, node, "dart,t8110")) {
        P("dart %s: 0x%lx is not dart,t8110, registers not read\n", name, base);
        return found;
    }
    P("dart %s: reg[%d] base 0x%lx size 0x%lx PROTECT=0x%08x\n", name, reg_idx, base, size,
      read32(base + T8110_PROTECT));
    for (u32 i = 0; i < 8; i++)
        if (T8110_ENABLE + 4 * i < size)
            P("dart %s: ENABLE_STREAMS[%u]=0x%08x\n", name, i, read32(base + T8110_ENABLE + 4 * i));
    for (u32 sid = 0; sid < 256; sid++) {
        if (T8110_TTBR + 4 * sid + 4 > size)
            break;
        u32 tcr = read32(base + T8110_TCR + 4 * sid);
        u32 ttbr = read32(base + T8110_TTBR + 4 * sid);
        if (!tcr && !ttbr && (int)sid != want_sid)
            continue;
        if (!walk_all && (int)sid != want_sid)
            continue;
        u64 l1pa = FIELD_GET(T8110_TTBR_A, ttbr) << 14;
        P("dart %s sid %u: TCR=0x%08x TTBR=0x%08x (valid %u, L0 0x%lx)\n", name, sid, tcr, ttbr,
          !!(ttbr & T8110_TTBR_V), l1pa);
        if (!(ttbr & T8110_TTBR_V))
            continue;
        u64 iova = walk(name, sid, l1pa, tcr);
        if ((int)sid == want_sid)
            found = iova;
    }
    return found;
}

static u32 mapper_sid(void)
{
    u32 sid;
    int node = adt_path_offset(adt, DCP_DART_PATH);

    node = node < 0 ? node : adt_first_child_offset(adt, node);
    if (node < 0 || ADT_GETPROP(adt, node, "reg", &sid) < 0)
        return ~0u;
    return sid;
}

/* The SID 23 tables the mapper writes into: walk them (the proof of what is mapped before we
 * write) and take the leaf flags from iBoot's boot FB leaf. Once per boot. */
static bool map_ready(void)
{
    u64 size, pte;

    if (map_tried)
        return map_ok;
    map_tried = true;
    if (dcp_sid == ~0u)
        dcp_sid = mapper_sid();
    int node = adt_path_offset(adt, DCP_DART_PATH);
    if (dcp_sid >= 256 || node < 0 || !adt_is_compatible(adt, node, "dart,t8110") ||
        reg_of(DCP_DART_PATH, 0, &dcp_dart_base, &size) < 0) {
        P("map: no dart-dcp t8110 / SID (%d), mapper off\n", (int)dcp_sid);
        return false;
    }
    u32 tcr = read32(dcp_dart_base + T8110_TCR + 4 * dcp_sid);
    u32 ttbr = read32(dcp_dart_base + T8110_TTBR + 4 * dcp_sid);
    dcp_l0 = FIELD_GET(T8110_TTBR_A, ttbr) << 14;
    if (!(tcr & T8110_TCR_3LVL) || !(ttbr & T8110_TTBR_V)) {
        P("map: sid %u TCR 0x%08x TTBR 0x%08x: not a valid 3-level table, mapper off\n", dcp_sid,
          tcr, ttbr);
        return false;
    }
    u64 fb = walk("dart-dcp", dcp_sid, dcp_l0, tcr);
    dcp_fb_iova = fb;
    if (fb == ~0ul || !lookup(dcp_l0, 3, fb, &pte)) {
        P("map: no boot FB leaf to copy flags from, mapper off\n");
        return false;
    }
    map_flags = pte & ~T6000_PTE_OFF;
    if (map_flags != DCP_LEAF_FLAGS) {
        P("map: boot FB leaf flags 0x%016lx != expected 0x%016lx, mapper off\n", map_flags,
          (u64)DCP_LEAF_FLAGS);
        return false;
    }
    P("map: sid %u L0 0x%lx, leaf flags 0x%016lx (copied from the boot FB leaf 0x%016lx at iova "
      "0x%lx), IOVAs from 0x%lx\n",
      dcp_sid, dcp_l0, map_flags, pte, fb, map_next);
    map_ok = true;
    return true;
}

/* The leaf slot of iova in the 3-level tables under l0 (SID 23's, or dart-disp0 SID 0's in step 6).
 * A missing L1/L2 table is allocated (zeroed,
 * cleaned to PoC, pointer written with iBoot's table-pointer form PA>>14<<10 | 1) when create is
 * set. 0 = *out is the slot, 1 = a table is missing and was not created, < 0 = refused. */
static int leaf_slot_l0(u64 l0, u64 iova, bool create, u64 **out)
{
    u64 tpa = l0;

    for (u32 l = 0; l < 2; l++) {
        u64 *e = (u64 *)(tpa + 8 * ((iova >> lvl_shift(3, l)) & (TBL_N - 1)));
        if (!readable((u64)e))
            return -1;
        if (!*e) {
            if (!create)
                return 1;
            if (!s1_ok((u64)e, true))
                return -2;
            void *t = memalign(SZ_16K, SZ_16K);
            if (!t)
                return -3;
            memset(t, 0, SZ_16K);
            dc_civac_range(t, SZ_16K);
            *e = FIELD_PREP(T6000_PTE_OFF, (u64)t >> 14) | PTE_VALID;
            dc_civac_range(e, sizeof *e);
            map_tables++;
            P("map: new L%u table %p for iova 0x%lx: L%u entry at %p = 0x%016lx\n", l + 1, t, iova, l,
              e, *e);
        } else if (!(*e & PTE_VALID) || (*e & (PTE_SP_START | PTE_SP_END))) {
            return -4; /* not a table pointer of iBoot's form: leave it alone */
        }
        tpa = FIELD_GET(T6000_PTE_OFF, *e) << 14;
    }
    u64 *s = (u64 *)(tpa + 8 * ((iova >> 14) & (TBL_N - 1)));
    if (!readable((u64)s))
        return -1;
    *out = s;
    return 0;
}

static int leaf_slot(u64 iova, bool create, u64 **out)
{
    return leaf_slot_l0(dcp_l0, iova, create, out);
}

/* dart.c's dart_t8110_tlb_invalidate, with every register value logged */
static void tlb_flush_dart(u64 dart_base, u32 sid, const char *name)
{
    u64 reg = dart_base + T8110_TLB_CMD;
    u32 before = read32(reg);
    u32 cmd = FIELD_PREP(T8110_TLB_CMD_OP, T8110_TLB_CMD_FLUSH_SID) |
              FIELD_PREP(T8110_TLB_CMD_STREAM, sid);

    if (before & T8110_TLB_CMD_BUSY)
        poll32(reg, T8110_TLB_CMD_BUSY, 0, 100);
    sysop("dsb sy");
    dma_wmb();
    u64 t = now_us();
    write32(reg, cmd);
    int rc = poll32(reg, T8110_TLB_CMD_BUSY, 0, 100);
    map_flushes++;
    P("map: TLB flush %s sid %u: TLB_CMD 0x%lx before 0x%08x, wrote 0x%08x, after 0x%08x, busy %s "
      "(%lu us)\n",
      name, sid, reg, before, cmd, read32(reg), rc ? "NOT cleared in 100 us" : "cleared",
      now_us() - t);
}

static void tlb_flush(void)
{
    tlb_flush_dart(dcp_dart_base, dcp_sid, "dart-dcp");
}

/* A new zeroed buffer of size bytes (16K pages) mapped at the next free IOVAs of SID 23: every slot
 * is proved empty (entry 0, or its table absent) before anything is written, existing entries are
 * never changed, then SID 23's TLB is flushed. Returns the IOVA, 0 when refused. */
static u64 map_buf(u64 size, u64 *pa_out, const char *what)
{
    u64 n = ALIGN_UP(size, SZ_16K) / SZ_16K, iova = map_next, *s;
    int rc;

    if (!map_ready() || !n || n > MAP_MAX_PG) {
        P("map %s: refused (mapper %u, %lu pages)\n", what, map_ok, n);
        return 0;
    }
    for (u64 i = 0; i < n;) {
        if (iova + n * SZ_16K > MAP_IOVA_END) {
            P("map %s: no %lu free pages below 0x%lx\n", what, n, MAP_IOVA_END);
            return 0;
        }
        rc = leaf_slot(iova + i * SZ_16K, false, &s);
        if (rc < 0) {
            P("map %s: iova 0x%lx: walk refused (%d)\n", what, iova + i * SZ_16K, rc);
            return 0;
        }
        if (rc == 0 && *s) {
            P("map %s: iova 0x%lx already holds 0x%016lx, skipped\n", what, iova + i * SZ_16K, *s);
            iova += (i + 1) * SZ_16K;
            i = 0;
            continue;
        }
        i++;
    }
    u8 *buf = memalign(SZ_16K, n * SZ_16K);
    if (!buf || !s1_ok((u64)buf, true)) {
        P("map %s: no 16K-aligned buffer of %lu pages\n", what, n);
        return 0;
    }
    memset(buf, 0, n * SZ_16K);
    dc_civac_range(buf, n * SZ_16K);
    for (u64 i = 0; i < n; i++) {
        rc = leaf_slot(iova + i * SZ_16K, true, &s);
        if (rc || *s || !s1_ok((u64)s, true)) {
            /* only possible if a table allocation failed: the leaves written so far stay (never
             * unmapped, the IOP has not been told about them) */
            P("map %s: iova 0x%lx: slot refused at write (%d), %lu of %lu pages written\n", what,
              iova + i * SZ_16K, rc, i, n);
            return 0;
        }
        *s = FIELD_PREP(T6000_PTE_OFF, ((u64)buf + i * SZ_16K) >> 14) | map_flags;
        dc_civac_range(s, sizeof *s);
        if (i == 0 || i + 1 == n)
            P("map %s: leaf at %p (iova 0x%lx) = 0x%016lx\n", what, s, iova + i * SZ_16K, *s);
    }
    tlb_flush();
    u64 pte = 0;
    bool back = lookup(dcp_l0, 3, iova, &pte);
    P("map %s: %lu page(s) pa %p at iova 0x%lx; read back %u pte 0x%016lx; total %u pages, %u new "
      "tables\n",
      what, n, buf, iova, back, pte, map_pages += n, map_tables);
    map_next = iova + (n + 1) * SZ_16K; /* one empty guard page between buffers */
    *pa_out = (u64)buf;
    return iova;
}

/* Has the IOP written into our buffer? First bytes and the count of non-zero bytes. */
static void buf_peek(const char *what, const struct pbuf *b)
{
    if (!b->dva)
        return;
    dc_civac_range((void *)b->pa, ALIGN_UP(b->sz, SZ_16K));
    const u8 *p = (const u8 *)b->pa;
    u64 nz = 0;
    for (u64 i = 0; i < b->sz; i++)
        nz += p[i] != 0;
    P("buf %s: dva 0x%lx pa 0x%lx size 0x%lx: %lu non-zero bytes; first 32: %08x %08x %08x %08x "
      "%08x %08x %08x %08x\n",
      what, b->dva, b->pa, b->sz, nz, ((const u32 *)p)[0], ((const u32 *)p)[1], ((const u32 *)p)[2],
      ((const u32 *)p)[3], ((const u32 *)p)[4], ((const u32 *)p)[5], ((const u32 *)p)[6],
      ((const u32 *)p)[7]);
}

static void step_dump(void)
{
    struct boot_video *v = &cur_boot_args.video;
    static char path[256];

    P("step 0: read-only dump\n");
    P("video: base 0x%lx display %lu stride 0x%lx %lux%lu depth 0x%lx\n", v->base, v->display,
      v->stride, v->width, v->height, v->depth);
    dump_asc("before");
    dcp_sid = mapper_sid();
    P("dart-dcp mapper sid %d\n", (int)dcp_sid);
    dump_dart("dart-dcp", DCP_DART_PATH, 0, dcp_sid, true);
    dump_dart("dart-disp0", DISP_DART_PATH, 0, 0, true);
    fb_hash("step0");
    dump_tree(DCP_PATH);
    dump_tree(DCP_DART_PATH);
    dump_tree(DISP_DART_PATH);
    dump_node(DISP_PATH, adt_path_offset(adt, DISP_PATH));
    strcpy(path, "");
    search_node(0, path, sizeof path, 0);
    P("step 0 done\n");
}

/* us until the A2I mailbox reads empty (the IOP took what we sent), -1 if not within max_us */
static s64 a2i_wait(u32 max_us)
{
    u64 t = now_us(), end = timeout_calculate(max_us);

    for (;;) {
        if (read32(asc_cpu + ASC_MBOX_A2I_CONTROL) & ASC_MBOX_EMPTY)
            return now_us() - t;
        if (timeout_expired(end))
            return -1;
    }
}

static bool tx(u32 ep, u64 msg)
{
    struct asc_message m = {.msg0 = msg, .msg1 = ep};

    tr_add('T', ep, msg);
    if (!asc_send(asc, &m)) {
        P("t=%lu us TX ep=0x%02x msg=0x%016lx FAILED (A2I full 200 ms)\n", now_us(), ep, msg);
        return false;
    }
    if (watch_a2i && a2i_wait(20000) < 0) {
        a2i_stuck++;
        P("t=%lu us TX ep=0x%02x msg=0x%016lx: A2I mailbox not drained in 20 ms\n", now_us(), ep,
          msg);
    }
    return true;
}

static bool want_ep(u32 ep)
{
    return ep < 256 && (epmap[ep / 32] & BIT(ep % 32));
}

/*
 * A buffer request (observation): with an address the IOP supplied,
 * reply with the request word echoed, no DART translate (the address is a PA; what it maps to as
 * a SID 23 IOVA is only logged). With address 0 the AP supplies the buffer (observation: 16K
 * aligned, mapped in dart-dcp, reply type 1 | count | DVA): map_buf, then reply with the full IOVA
 * (experiment A) or the IOVA without vm-base bit 40 (experiment B, dva_offset_form). The ADT has
 * no asc-dram-mask, so nothing is OR-ed in. If the map is refused: no reply, the step stops.
 */
static void buffer_request(u32 ep, u64 msg, struct pbuf *b, const char *what)
{
    u64 pages = FIELD_GET(BUF_SIZE, msg), addr = FIELD_GET(BUF_ADDR, msg), pa = 0;

    b->req = msg;
    b->sz = pages << 12;
    if (!addr) {
        u64 dva = map_buf(b->sz, &pa, what);
        if (!dva) {
            need_map = true;
            P("t=%lu us map refused: ep 0x%02x %s buffer request 0x%016lx, %lu 4K pages; not "
              "answered, step stopped\n",
              now_us(), ep, what, msg, pages);
            return;
        }
        b->pa = pa;
        b->dva = dva;
        u64 field = dva_offset_form ? dva & (DVA_VM_BASE - 1) : dva;
        u64 reply = FIELD_PREP(MGMT_TYPE, BUF_REQ) | FIELD_PREP(BUF_SIZE, pages) |
                    FIELD_PREP(BUF_ADDR, field);
        P("t=%lu us %s buffer from the AP: request 0x%016lx, pa 0x%lx iova 0x%lx, reply (%s) "
          "0x%016lx\n",
          now_us(), what, msg, pa, dva, dva_offset_form ? "B: iova - vm-base" : "A: full iova",
          reply);
        tx(ep, reply);
        return;
    }
    b->pa = addr;
    u64 pte = 0;
    if (map_ok && lookup(dcp_l0, 3, addr & ~(u64)(SZ_16K - 1), &pte))
        b->xlat = (FIELD_GET(T6000_PTE_OFF, pte) << 14) | (addr & (SZ_16K - 1));
    u64 reply = FIELD_PREP(MGMT_TYPE, BUF_REQ) | (msg & BUF_ECHO_KEEP);
    P("t=%lu us %s buffer supplied by the IOP: pa 0x%lx size 0x%lx (stage-1 readable %u; as a sid "
      "23 iova -> pa 0x%lx); echo reply 0x%016lx\n",
      now_us(), what, addr, b->sz, readable(addr), b->xlat, reply);
    tx(ep, reply);
}

struct crash_hdr {
    u32 type, ver, total_size, flags;
    u8 pad[16];
};

struct crash_ent {
    u32 type, pad, flags, len;
    u8 payload[];
};

static void hex_line(const char *what, const u8 *p, u32 n);
static bool boot_done(void);

/* every run of >= 6 printable bytes, so the panic text shows whatever the header format is */
static void crash_strings(const u8 *p, u64 n)
{
    u32 shown = 0;

    for (u64 i = 0; i < n && shown < 60;) {
        u64 j = i;
        while (j < n && p[j] >= 0x20 && p[j] < 0x7f)
            j++;
        if (j - i >= 6) {
            P("crashlog: str +0x%lx: %.*s\n", i, (int)min(j - i, 200ul), (const char *)p + i);
            shown++;
        }
        i = j + 1;
    }
}

static void crash_dump(void)
{
    /* [HW p2f-a] the IOP's crashlog address is a SID 23 IOVA: the log is at what it maps to (xlat),
     * while the same number read as a PA is ordinary heap (zeros) */
    u64 base = buf_crash.xlat ? buf_crash.xlat : buf_crash.pa, n = min(buf_crash.sz, 0x20000ul);
    struct crash_hdr *h = (void *)base;

    crashed = true;
    P("t=%lu us CRASHLOG: IOP crashed; buffer at %p (the IOP's address 0x%lx, size 0x%lx)\n",
      now_us(), h, buf_crash.pa, buf_crash.sz);
    if (h && n && readable((u64)h) && readable((u64)h + n - 1)) {
        dc_civac_range(h, n);
        hex_line("crashlog", (const u8 *)h, 256);
        crash_strings((const u8 *)h, n);
    }
    if (!h || !readable((u64)h) || h->type != 'CLHE') {
        P("crashlog: no readable CLHE header at %p\n", h);
        return;
    }
    struct crash_ent *p = (void *)(h + 1);
    for (int n = 0; n < 64 && readable((u64)p) && p->type != 'CLHE' && p->len >= sizeof *p; n++) {
        if (p->type == 'Cstr')
            P("crashlog: Cstr %u: %.200s\n", p->payload[0], (const char *)&p->payload[4]);
        else
            P("crashlog: entry 0x%08x len %u\n", p->type, p->len);
        p = (void *)p + p->len;
    }
}

static void syslog_line(u64 msg)
{
    u64 idx = FIELD_GET(GENMASK(7, 0), msg);

    /* an IOP-supplied syslog address is read through SID 23 when it is mapped there [mine] */
    u64 base = buf_syslog.xlat ? buf_syslog.xlat : buf_syslog.pa;
    if (!base || !syslog_size || syslog_lines >= 200)
        return;
    u8 *e = (u8 *)base + (syslog_size + 32) * idx;
    if (!readable((u64)e) || !readable((u64)e + 32 + syslog_size - 1)) {
        P("syslog[%lu]: entry at %p not readable in stage 1\n", idx, e);
        return;
    }
    dc_civac_range(e, 32 + syslog_size);
    syslog_lines++;
    P("syslog[%lu]: [%.24s] %.*s\n", idx, (const char *)(e + 8), (int)min(syslog_size, 200u),
      (const char *)(e + 32));
}

/*
 * AFK ring endpoint client for 0x23, probe-local and bounded.
 * The RBEP mailbox words and the ring header are afk.c's, confirmed on T605X by HW (hardware test 2c) and
 * the observation (0x180 header, rptr +0x80, wptr +0x100). The message framing inside a ring entry is the
 * AP-side AFKEPV2 layout (AP-side AFK analysis); the disp0-service payloads are dcp_iboot.c's
 * (HW experiment, not verified on T605X).
 * The AP never sends RBEP_SHUTDOWN and never frees or unmaps a buffer it handed to the IOP.
 */
#define RBEP_TYPE       GENMASK(63, 48)
#define RBEP_INIT       0x80
#define RBEP_INIT_ACK   0xa0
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
#define AFK_BLOCK       64 /* afk.c: 1 << BLOCK_SHIFT */
#define AFK_SIZE_SHIFT  6
#define QE_MAGIC        0x20504f49u /* afk.c ' POI', bytes "IOP " */
#define RB_HDR_SZ       0xc0        /* struct afk_rb_hdr: bufsz @0, unk @4, rptr @0x40, wptr @0x80 */
/* [mine, HW p2c-a2] on M5 both rings came with size 0x2000 and bufsz 0x1e80 (header 0x180, word 4
 * 0x70006); read as afk.c's three padded words on 128-byte lines: rptr @0x80, wptr @0x100. Which
 * layout holds is decided on HW by where the IOP writes its pointer (layout_detect) */
#define RB_HDR_SZ_M5    0x180

#define IB_BUF_LEN        0x4000 /* dcp_iboot.c TXBUF_LEN / RXBUF_LEN */
#define IB_GET_HPD        3
#define IB_GET_TIMING     4
#define IB_GET_COLOR      5

/*
 * The ring entry and the message inside it, as AppleFirmwareKit's AP-side writer and reader lay
 * them out (the AP-side AFK analysis, derived from firmware analysis; hardware test 2c/2d used afk.c's
 * {magic, size, channel, type} + 0x28-byte EPIC header, which the M5 firmware does not speak):
 *   ring entry header  'IOP ', length of everything after it, 0, 0 (ring word 4 top16 0x0007)
 *   AFKEPV2 head       u8 counter (the AP reader ignores it), u8 0, u16 channel, u32 length of
 *                      the rest (= ring length - 8)
 *   AFKEP header       u64 tag, u8 type, u8 class (0 report, 1 command, 2 reply), u8 flags, pad 5
 *   command head       u8 flags (bit 0: OOB block follows), u8 seq, u16 0, u32 rx size
 *   reply head         u8 flags (bit 0: OOB block follows), u8 seq (= the command's), u16 -,
 *                      u32 retcode (the AP initialises it to 0xe0000001)
 *   OOB block          u64 rxbuf DVA, u64 txbuf DVA, u32 rx len, u32 tx len
 *   payload            the caller's bytes, inline (also with an OOB txbuf)
 */
struct afk_qe_hdr {
    u32 magic, size, w2, w3; /* afk.c named w2/w3 channel/type; the AP writes 0 to both */
};

struct afkv2_head {
    u8 ctr;
    u8 b1;
    u16 channel;
    u32 len;
} PACKED;

struct afkep_hdr {
    u64 tag;
    u8 type, cls, flags;
    u8 pad[5];
} PACKED;

struct afk_cmd_head {
    u8 flags, seq;
    u16 pad;
    u32 word; /* command: rx size; reply: retcode */
} PACKED;

struct afk_oob {
    u64 rxbuf, txbuf;
    u32 rxlen, txlen;
} PACKED;

#define AFK_CLASS_REPORT  0
#define AFK_CLASS_COMMAND 1
#define AFK_CLASS_REPLY   2
#define AFK_HFLAG_OOB     BIT(0)
#define AFK_T_PUBLISH     0x11 /* the announce */
#define AFK_T_OPEN        0x12 /* AP sendOpenReport: class 0, flags 1, no body */
#define AFK_T_CLOSE       0x13
#define AFK_T_TERMINATE   0x14
#define AFK_T_DESCRIPTOR  0x20
/* HW experiment: AppleFirmwareKit takes the command type byte from its caller, so the value for a
 * disp0-service command is not in the recon; 0xc0 is m1n1's STD_SERVICE type, which the
 * firmware's legacy rx path passes through untranslated (DCP firmware analysis, Q2.3 row 6) */
#define AFK_T_STD_SERVICE 0xc0
#define AFK_RETCODE_INIT  0xe0000001u
#define AFK_INLINE_RX     0x1000 /* rx size of an inline-reply command (step 5 arg bit 2) */

/*
 * Command framings (ib_cmd2). FR_OOB is the one the read-only queries and swap_begin use: OOB
 * command, OOB response, rx size and rx len 0x4000 (HW p2e/p2f: replies with a body work). The
 * other three are hardware test 2g's candidates for commands whose handler returns no reply body (set_power,
 * set_mode, swap_set_layer, swap_end), which panicked the IOP in p2f as OOB + OOB response
 * (ASSERT AFKEPCommandContext.cpp:215). Bytes: the AFKEP command-context analysis, inferred.
 *   FR_B  inline, no OOB: command head flags 0, rx size 0x1000, payload at +0x20
 *   FR_A  OOB with no reply capacity: flags 1, rx size 0, rxbuf/txbuf DVAs, rx len 0, payload at +0x38
 *   FR_C  OOB as FR_OOB but a 16-byte rxbuf: flags 1, rx size 0x1000, rx len 0x10
 */
enum { FR_OOB, FR_B, FR_A, FR_C };
static const char *const fr_name[] = {"OOB + OOB response (get_hpd's, rx 0x4000)",
                                      "candidate B: inline, no OOB, rx size 0x1000",
                                      "candidate A: OOB, rx size 0, rx len 0",
                                      "variant C: OOB, rx size 0x1000, rx len 0x10"};

struct ring {
    bool ready;
    u8 *hdr, *buf;
    u32 bufsz, hsz, roff, woff; /* header size, rptr / wptr offsets in it */
};

struct ann {
    char name[33], ename[48], eclass[48];
    s64 unit;
    u32 channel;
};

static struct {
    bool ep_started, init_sent, init_ack, started, bad, layout_known;
    u32 align;   /* RX entry alignment, 64 (afk.c) until the RX ring shows 128 */
    u32 txalign; /* TX entry alignment: 128 by default, 64 with step 5 arg bit 3 */
    u16 tag;
    struct pbuf shm, txb, rxb;
    struct ring tx, rx;
    u8 ctr;     /* AFKEPV2 head counter */
    u8 cmd_seq; /* command seq, pre-incremented as AFKEPCommandLocal does */
    u32 recv_msgs, entries, reports, iop_cmds, unknown, seq_mismatch;
    u32 n_ann;
    struct ann ann[8];
    int disp0_ch;
    bool open_sent, open_seen, reply_ready, cmd_pending, cmd_oob, lost;
    u32 replies, retcode, body_len;
    const u8 *body;
    const char *body_src;
} e23 = {.disp0_ch = -1, .align = AFK_BLOCK, .txalign = 128};

static u8 inline_body[0x2000]; /* an inline reply body, copied out of the RX ring */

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

static void hex_line(const char *what, const u8 *p, u32 n)
{
    char line[3 * 32 + 1];

    for (u32 o = 0; o < n; o += 32) {
        u32 k = 0;
        for (u32 i = o; i < n && i < o + 32; i++)
            k += snprintf(line + k, sizeof line - k, "%02x ", p[i]);
        line[k] = 0;
        P("  %s +0x%03x: %s\n", what, o, line);
    }
}

/* every non-zero u32 of a ring header (0x180 bytes) */
static void hdr_dump(const char *what, u8 *hdr)
{
    char line[256];
    u32 k = 0;

    cline(hdr, RB_HDR_SZ_M5);
    for (u32 o = 0; o < RB_HDR_SZ_M5; o += 4) {
        u32 v = *(volatile u32 *)(hdr + o);
        if (v && k < sizeof line - 24)
            k += snprintf(line + k, sizeof line - k, " @0x%x=0x%x", o, v);
    }
    line[k] = 0;
    P("afk %s hdr non-zero words:%s\n", what, k ? line : " (none)");
}

/* For a 0x180 header: the IOP writes the RX ring's wptr. Non-zero @0x100 = 128-byte-line layout
 * (rptr 0x80, wptr 0x100); non-zero @0x80 with @0x100 zero = afk.c's offsets (0x40, 0x80). The same
 * layout is then used for the TX ring. [mine, HW experiment] */
static void layout_detect(void)
{
    struct ring *rx = &e23.rx, *tx = &e23.tx;

    if (e23.layout_known || rx->hsz != RB_HDR_SZ_M5)
        return;
    u32 w80 = rd32(rx->hdr + 0x80), w100 = rd32(rx->hdr + 0x100), w40 = rd32(rx->hdr + 0x40);
    hdr_dump("RX@RECV", rx->hdr);
    if (w100) {
        e23.layout_known = true;
    } else if (w80) {
        rx->roff = tx->roff = 0x40;
        rx->woff = tx->woff = 0x80;
        e23.layout_known = true;
    }
    P("afk layout: RX hdr @0x40=0x%x @0x80=0x%x @0x100=0x%x -> rptr @0x%x wptr @0x%x (%s)\n", w40,
      w80, w100, rx->roff, rx->woff, e23.layout_known ? "detected" : "nothing written yet, kept");
}

static void afk_ring_init(struct ring *rb, const char *what, u64 msg)
{
    u64 base = FIELD_GET(INITRB_OFFSET, msg) << AFK_SIZE_SHIFT;
    u64 size = FIELD_GET(INITRB_SIZE, msg) << AFK_SIZE_SHIFT;
    u32 tag = FIELD_GET(INITRB_TAG, msg);

    if (!e23.shm.dva || tag != e23.tag || base + size > e23.shm.sz || size <= RB_HDR_SZ_M5) {
        P("afk %s ring: offset 0x%lx size 0x%lx tag 0x%x (buffer tag 0x%x, size 0x%lx): refused\n",
          what, base, size, tag, e23.tag, e23.shm.sz);
        e23.bad = true;
        return;
    }
    rb->hdr = (u8 *)e23.shm.pa + base;
    cline(rb->hdr, RB_HDR_SZ_M5);
    u32 bufsz = *(volatile u32 *)rb->hdr, hsz = size - bufsz;
    P("afk %s ring: offset 0x%lx size 0x%lx tag 0x%x: hdr bufsz 0x%x word4 0x%x -> header 0x%x "
      "bytes (afk.c: 0xc0)\n",
      what, base, size, tag, bufsz, *(volatile u32 *)(rb->hdr + 4), hsz);
    hdr_dump(what, rb->hdr);
    if (bufsz >= size || (hsz != RB_HDR_SZ && hsz != RB_HDR_SZ_M5)) {
        P("afk %s ring: header size 0x%x is neither 0xc0 nor 0x180, refused\n", what, hsz);
        e23.bad = true;
        return;
    }
    rb->hsz = hsz;
    rb->roff = hsz / 3; /* 0x40/0x80 for 0xc0 (afk.c), 0x80/0x100 for 0x180 until detected */
    rb->woff = 2 * hsz / 3;
    rb->buf = rb->hdr + hsz;
    rb->bufsz = bufsz;
    rb->ready = true;
}

/* pl = {name[32], props}, props_len bytes of props; ch = the AFKEPV2 head's channel */
static void afk_announce(u32 ch, const u8 *pl, u32 props_len)
{
    struct ann *a = e23.n_ann < 8 ? &e23.ann[e23.n_ann] : NULL;
    char name[33];
    char *ename = NULL, *eclass = NULL;
    s64 unit = -1;

    memset(name, 0, sizeof name);
    memcpy(name, pl, 32);
    u32 props = props_len;
    const char *svc = name;
    int prc = -9;
    if (props > 36) { /* afk.c: then the class from the serialized dictionary names the service */
        struct dcp_parse_ctx ctx;
        prc = parse((void *)(pl + 32), props, &ctx);
        if (!prc)
            prc = parse_epic_service_init(&ctx, &ename, &eclass, &unit);
        if (!prc && eclass)
            svc = eclass;
    }
    P("afk ANNOUNCE ch %u: name \"%s\", props %u bytes, parse %d: EPICName \"%s\" "
      "EPICProviderClass \"%s\" EPICUnit %ld -> service \"%s\"\n",
      ch, name, props, prc, ename ? ename : "", eclass ? eclass : "", unit, svc);
    if (props)
        hex_line("props", pl + 32, min(props, 160u));
    if (a) {
        memcpy(a->name, name, sizeof a->name);
        snprintf(a->ename, sizeof a->ename, "%s", ename ? ename : "");
        snprintf(a->eclass, sizeof a->eclass, "%s", eclass ? eclass : "");
        a->unit = unit;
        a->channel = ch;
        e23.n_ann++;
    }
    /* dcp_iboot.c: strncmp("disp0-service", eclass, 32); the bare name is the fallback afk.c uses
     * for short props */
    if (!strncmp(svc, "disp0-service", 32) && e23.disp0_ch < 0) {
        e23.disp0_ch = ch;
        P("afk: disp0-service on channel %u (AFKEPV2 head +2)\n", ch);
    }
    free(ename);
    free(eclass);
}

static const char *afk_tname(u32 t)
{
    switch (t) {
        case AFK_T_PUBLISH:
            return "publish/announce";
        case AFK_T_OPEN:
            return "open";
        case AFK_T_CLOSE:
            return "close";
        case AFK_T_TERMINATE:
            return "terminate";
        case AFK_T_DESCRIPTOR:
            return "descriptor";
    }
    return "?";
}

/* a class-2 entry: reply head at +0x18, optional OOB block at +0x20, body inline or in rxbuf */
static void afk_reply(const struct afkv2_head *h, const u8 *d, u32 size)
{
    const struct afk_cmd_head *rh = (const void *)(d + 0x18);
    bool oob = rh->flags & AFK_HFLAG_OOB;
    u32 off = oob ? 0x38 : 0x20;

    e23.replies++;
    P("  reply head: flags 0x%02x (OOB %u) seq %u (pending %u, seq %u) pad 0x%04x retcode 0x%08x\n",
      rh->flags, oob, rh->seq, e23.cmd_pending, e23.cmd_seq, rh->pad, rh->word);
    if (size < off) {
        P("  reply shorter (0x%x) than its heads (0x%x): raw only\n", size, off);
        e23.unknown++;
        return;
    }
    const u8 *body = d + off;
    u32 blen = size - off;
    const char *src = "inline";
    bool in_rxbuf = false;
    if (oob) {
        const struct afk_oob *o = (const void *)(d + 0x20);
        P("  reply OOB: rxbuf 0x%lx (ours 0x%lx: %s) u64 0x%lx rxlen 0x%x u32 0x%x\n", o->rxbuf,
          e23.rxb.dva, o->rxbuf == e23.rxb.dva ? "match" : "differs", o->txbuf, o->rxlen, o->txlen);
        if (o->rxlen && e23.rxb.pa) {
            cline((void *)e23.rxb.pa, IB_BUF_LEN);
            body = (const u8 *)e23.rxb.pa;
            blen = min(o->rxlen, (u32)IB_BUF_LEN);
            src = "rxbuf";
            in_rxbuf = true;
        }
    }
    if (!in_rxbuf) {
        blen = min(blen, (u32)sizeof inline_body);
        memcpy(inline_body, body, blen);
        body = inline_body;
    }
    P("  reply body: %u bytes (%s)\n", blen, src);
    if (blen)
        hex_line("body", body, min(blen, 512u));
    if (!e23.cmd_pending || rh->seq != e23.cmd_seq || h->channel != (u32)e23.disp0_ch) {
        e23.seq_mismatch++;
        P("  reply does not match the pending command (pending %u, seq %u/%u, ch %u/%d): logged "
          "only\n",
          e23.cmd_pending, rh->seq, e23.cmd_seq, h->channel, e23.disp0_ch);
        return;
    }
    e23.retcode = rh->word;
    e23.body = body;
    e23.body_len = blen;
    e23.body_src = src;
    e23.reply_ready = true;
}

/* one queue entry of the RX ring, already cache-invalidated; decoded by the AP-side reading */
static void afk_entry(const struct afk_qe_hdr *qe)
{
    const u8 *d = (const u8 *)(qe + 1);
    const struct afkv2_head *h = (const void *)d;
    const struct afkep_hdr *e = (const void *)(d + sizeof *h);

    e23.entries++;
    P("t=%lu us afk RX entry: size 0x%x ring words 2/3 0x%x 0x%x\n", now_us(), qe->size, qe->w2,
      qe->w3);
    hex_line("raw", d, min(qe->size, 256u));
    if (qe->size < sizeof *h + sizeof *e) {
        P("  shorter than AFKEPV2 head + AFKEP header: raw only\n");
        e23.unknown++;
        return;
    }
    P("  AFKEPV2 head: ctr 0x%02x b1 0x%02x channel %u len 0x%x (size-8 0x%x: %s); AFKEP tag "
      "0x%016lx type 0x%02x (%s) class %u flags 0x%02x pad %02x %02x %02x %02x %02x\n",
      h->ctr, h->b1, h->channel, h->len, qe->size - 8, h->len == qe->size - 8 ? "match" : "MISMATCH",
      e->tag, e->type, afk_tname(e->type), e->cls, e->flags, e->pad[0], e->pad[1], e->pad[2],
      e->pad[3], e->pad[4]);
    switch (e->cls) {
        case AFK_CLASS_REPORT:
            if (e->type == AFK_T_PUBLISH && qe->size >= 0x18 + 32 && memchr(d + 0x18, 0, 32) &&
                d[0x18] >= 0x20 && d[0x18] < 0x7f) {
                afk_announce(h->channel, d + 0x18, qe->size - 0x18 - 32);
                return;
            }
            e23.reports++;
            if (e->type == AFK_T_OPEN && h->channel == (u32)e23.disp0_ch)
                e23.open_seen = true;
            P("  report %s from the IOP on ch %u, %u body bytes (logged only)\n",
              afk_tname(e->type), h->channel, qe->size - 0x18);
            return;
        case AFK_CLASS_REPLY:
            afk_reply(h, d, qe->size);
            return;
        case AFK_CLASS_COMMAND:
            /* an IOP->AP command; this client serves none, so it is logged, not answered */
            e23.iop_cmds++;
            P("  IOP->AP command on ch %u: not answered\n", h->channel);
            return;
    }
    e23.unknown++;
    P("  class %u unknown: raw only\n", e->cls);
}

/* afk.c afk_epic_rx + afk_epic_rx_ack for every pending entry, at most 32 per call */
static void afk_rx_drain(void)
{
    struct ring *rb = &e23.rx;

    if (!rb->ready)
        return;
    layout_detect();
    for (u32 n = 0; n < 32; n++) {
        u32 rptr = rd32(rb->hdr + rb->roff), wptr = rd32(rb->hdr + rb->woff);
        if (rptr == wptr)
            return;
        if (rptr >= rb->bufsz || wptr >= rb->bufsz) {
            P("afk rx: rptr 0x%x / wptr 0x%x outside the ring (0x%x), stop\n", rptr, wptr,
              rb->bufsz);
            e23.bad = true;
            return;
        }
        struct afk_qe_hdr *qe = (void *)(rb->buf + rptr);
        cline(qe, sizeof *qe);
        if (qe->magic != QE_MAGIC) {
            P("afk rx: bad entry magic 0x%08x at rptr 0x%x (wptr 0x%x), stop\n", qe->magic, rptr,
              wptr);
            e23.bad = true;
            return;
        }
        if (rptr + qe->size > rb->bufsz) { /* afk.c: the entry was written at the ring start */
            rptr = 0;
            qe = (void *)rb->buf;
            cline(qe, sizeof *qe);
            if (qe->magic != QE_MAGIC) {
                P("afk rx: bad entry magic 0x%08x after wrap, stop\n", qe->magic);
                e23.bad = true;
                return;
            }
        }
        if (qe->size > rb->bufsz - rptr - sizeof *qe) {
            P("afk rx: entry size 0x%x at 0x%x does not fit, stop\n", qe->size, rptr);
            e23.bad = true;
            return;
        }
        cline(qe, sizeof *qe + qe->size);
        afk_entry(qe);
        dma_mb();
        /* next entry: afk.c's 64-B alignment, or 128 B if that is where the IOP put it */
        u32 end = rptr + sizeof *qe + qe->size, c64 = ALIGN_UP(end, 64), c128 = ALIGN_UP(end, 128);
        u32 next = c64;
        if (c64 != wptr && !(c64 < rb->bufsz && rd32(rb->buf + c64) == QE_MAGIC) &&
            (c128 == wptr || (c128 < rb->bufsz && rd32(rb->buf + c128) == QE_MAGIC))) {
            next = c128;
            if (e23.align != 128)
                P("afk rx: entries are 128-byte aligned (next 0x%x, wptr 0x%x)\n", c128, wptr);
            e23.align = 128;
        }
        rptr = next >= rb->bufsz ? 0 : next;
        wr32(rb->hdr + rb->roff, rptr);
    }
}

/* One message into the TX ring: ring entry header ['IOP ', size, 0, 0] (AP writer case A), the
 * message (AFKEPV2 head first) after it, the entry advanced to e23.txalign, then RBEP_SEND with
 * the new wptr. afk.c's wrap rule (a message that does not fit goes to the ring start) is kept. */
static bool afk_tx(const void *data, u32 size, const char *what)
{
    struct ring *rb = &e23.tx;

    if (!rb->ready)
        return false;
    u32 rptr = rd32(rb->hdr + rb->roff), wptr = rd32(rb->hdr + rb->woff);
    u32 adv = ALIGN_UP(sizeof(struct afk_qe_hdr) + size, e23.txalign);
    if (wptr >= rb->bufsz || rptr >= rb->bufsz || (wptr < rptr && adv >= rptr - wptr) ||
        (wptr >= rptr && !(adv < rb->bufsz - wptr || (adv == rb->bufsz - wptr && rptr != 0)) &&
         adv >= rptr)) {
        P("afk tx: ring full or pointers bad (rptr 0x%x wptr 0x%x bufsz 0x%x size 0x%x)\n", rptr,
          wptr, rb->bufsz, size);
        return false;
    }
    struct afk_qe_hdr *qe = (void *)(rb->buf + wptr);
    qe->magic = QE_MAGIC;
    qe->size = size;
    qe->w2 = 0;
    qe->w3 = 0;
    cline(qe, sizeof *qe);
    u32 w = wptr + sizeof *qe;
    if (size > rb->bufsz - w) {
        *(struct afk_qe_hdr *)rb->buf = *qe;
        qe = (void *)rb->buf;
        w = sizeof *qe;
    }
    memcpy(qe + 1, data, size);
    cline(qe, sizeof *qe + size);
    w = ALIGN_UP(w + size, e23.txalign);
    if (w >= rb->bufsz)
        w = 0;
    dma_mb();
    wr32(rb->hdr + rb->woff, w);
    dma_wmb();
    P("t=%lu us afk TX %s: entry ['IOP ', 0x%x, 0, 0] at wptr 0x%x -> 0x%x (rptr 0x%x, %u-byte "
      "alignment)\n",
      now_us(), what, size, wptr, w, rptr, e23.txalign);
    hex_line("tx", data, size);
    return tx(EP_IBOOT, FIELD_PREP(RBEP_TYPE, RBEP_SEND) | FIELD_PREP(SEND_WPTR, w));
}

/* OPEN as AFKEPInterfaceV2::sendOpenReport builds it: 24 bytes, AFKEPV2 head len 0x10, tag 0,
 * type 0x12, class 0 (report), flags 0x01, no body */
static bool afk_open(u32 ch)
{
    struct {
        struct afkv2_head h;
        struct afkep_hdr e;
    } PACKED m;

    memset(&m, 0, sizeof m);
    m.h.ctr = e23.ctr++;
    m.h.channel = ch;
    m.h.len = sizeof m.e;
    m.e.type = AFK_T_OPEN;
    m.e.cls = AFK_CLASS_REPORT;
    m.e.flags = 1;
    e23.open_sent = true;
    return afk_tx(&m, sizeof m, "OPEN");
}

static void afk_msg(u64 msg)
{
    u32 type = FIELD_GET(RBEP_TYPE, msg);

    switch (type) {
        case RBEP_INIT_ACK:
            e23.init_ack = true;
            P("t=%lu us afk INIT_ACK 0x%016lx\n", now_us(), msg);
            break;
        case RBEP_GETBUF: {
            u64 size = FIELD_GET(GETBUF_SIZE, msg) << AFK_SIZE_SHIFT, pa = 0;
            e23.tag = FIELD_GET(GETBUF_TAG, msg);
            P("t=%lu us afk GETBUF 0x%016lx: size 0x%lx tag 0x%x\n", now_us(), msg, size, e23.tag);
            if (e23.shm.dva) {
                P("afk GETBUF again: not answered (one buffer per endpoint, as afk.c's state)\n");
                e23.bad = true;
                break;
            }
            u64 dva = map_buf(size, &pa, "afk-shm");
            if (!dva) {
                need_map = true;
                e23.bad = true;
                P("afk GETBUF: map refused, not answered, step stopped\n");
                break;
            }
            e23.shm = (struct pbuf){.pa = pa, .dva = dva, .sz = ALIGN_UP(size, SZ_16K), .req = msg};
            u64 reply = FIELD_PREP(RBEP_TYPE, RBEP_GETBUF_ACK) | FIELD_PREP(GETBUF_ACK_DVA, dva);
            P("afk GETBUF_ACK: pa 0x%lx iova 0x%lx (full iova, 2b's form A) reply 0x%016lx\n", pa, dva,
              reply);
            tx(EP_IBOOT, reply);
            break;
        }
        case RBEP_INIT_TX:
        case RBEP_INIT_RX:
            afk_ring_init(type == RBEP_INIT_RX ? &e23.rx : &e23.tx, type == RBEP_INIT_RX ? "RX" : "TX",
                          msg);
            if (e23.rx.ready && e23.tx.ready && !e23.bad) {
                P("afk: both rings ready, START\n");
                tx(EP_IBOOT, FIELD_PREP(RBEP_TYPE, RBEP_START));
            }
            break;
        case RBEP_START_ACK:
            e23.started = true;
            P("t=%lu us afk START_ACK 0x%016lx\n", now_us(), msg);
            break;
        case RBEP_RECV:
            e23.recv_msgs++;
            afk_rx_drain();
            break;
        default:
            e23.unknown++;
            P("t=%lu us afk unknown message type 0x%x 0x%016lx (logged only)\n", now_us(), type, msg);
            break;
    }
}

/* One message from the DCP: log, then answer the system endpoints as rtkit.c does, except buffer
 * requests (buffer_request). App endpoints are logged only. */
static void handle(u32 ep, u64 msg)
{
    u32 type = FIELD_GET(MGMT_TYPE, msg);

    tr_add('R', ep, msg);
    switch (ep) {
        case EP_MGMT:
            switch (type) {
                case MSG_HELLO: {
                    hello_seen = true;
                    hello_min = FIELD_GET(GENMASK(15, 0), msg);
                    hello_max = FIELD_GET(GENMASK(31, 16), msg);
                    u32 want = min(12u, hello_max);
                    if (hello_min > 12 || hello_max < 11) {
                        P("HELLO versions %u..%u do not overlap 11..12, no ack\n", hello_min,
                          hello_max);
                        break;
                    }
                    tx(EP_MGMT, FIELD_PREP(MGMT_TYPE, MSG_HELLO_ACK) | FIELD_PREP(GENMASK(15, 0), want) |
                                    FIELD_PREP(GENMASK(31, 16), want));
                    break;
                }
                case MSG_EPMAP: {
                    u32 b = FIELD_GET(EPMAP_BASE, msg);
                    epmap[b] |= FIELD_GET(EPMAP_BITMAP, msg);
                    bool done = msg & EPMAP_DONE;
                    tx(EP_MGMT, FIELD_PREP(MGMT_TYPE, MSG_EPMAP) | FIELD_PREP(EPMAP_BASE, b) |
                                    (done ? EPMAP_DONE : BIT(0)));
                    if (done) {
                        epmap_done = true;
                        static const u8 sys[] = {EP_DEBUG, EP_SYSLOG, EP_IOREPORT, EP_OSLOG};
                        for (u32 i = 0; i < sizeof sys; i++)
                            if (want_ep(sys[i]) && (sys_start & BIT(sys[i])))
                                tx(EP_MGMT, FIELD_PREP(MGMT_TYPE, MSG_START_EP) | BIT(1) |
                                                FIELD_PREP(GENMASK(39, 32), sys[i]));
                    }
                    break;
                }
                case MSG_IOP_PWR_ACK:
                    iop_power = FIELD_GET(MGMT_PWR, msg);
                    break;
                case MSG_AP_PWR:
                    ap_power = FIELD_GET(MGMT_PWR, msg);
                    break;
            }
            break;
        case EP_CRASHLOG:
            if (type == BUF_REQ) {
                if (!buf_crash.req) {
                    bool late = boot_done();
                    buffer_request(ep, msg, &buf_crash, "crashlog");
                    /* [HW p2e-a] no handshake since 2b sent one; the first one came 2.9 ms after a
                     * repeated AP_PWR_STATE 0x20, and the IOP stopped draining its inbox at once */
                    if (late) {
                        P("t=%lu us crashlog request after the handshake = IOP crashed\n",
                          now_us());
                        crash_dump();
                    }
                } else {
                    crash_dump();
                }
            }
            break;
        case EP_SYSLOG:
            if (type == BUF_REQ)
                buffer_request(ep, msg, &buf_syslog, "syslog");
            else if (type == SYSLOG_INIT) {
                syslog_cnt = FIELD_GET(GENMASK(15, 0), msg);
                syslog_size = FIELD_GET(GENMASK(39, 24), msg);
                P("syslog init: %u entries of %u bytes\n", syslog_cnt, syslog_size);
            } else if (type == SYSLOG_LOG) {
                syslog_line(msg);
                tx(ep, msg);
            }
            break;
        case EP_IOREPORT:
            if (type == BUF_REQ)
                buffer_request(ep, msg, &buf_ioreport, "ioreport");
            else if (type == 0x8 || type == 0xc)
                tx(ep, msg);
            break;
        case EP_OSLOG:
            if (type == BUF_REQ)
                buffer_request(ep, msg, &buf_oslog, "oslog");
            break; /* other oslog messages: logged only (rtkit.c answers none) */
        case EP_IBOOT:
            if (e23.init_sent)
                afk_msg(msg);
            break;
        default:
            break; /* other app endpoints: logged only */
    }
}

/* Serve the mailbox for ms milliseconds; stop early when stop() holds. */
static u32 pump(u32 ms, bool (*stop)(void))
{
    u64 end = timeout_calculate(ms * 1000);
    u32 n = 0;
    struct asc_message m;

    while (!timeout_expired(end)) {
        if (need_map || (stop && stop()))
            break;
        if (!asc_recv(asc, &m))
            continue;
        n++;
        handle(m.msg1, m.msg0);
        if (hello_seen && epmap_done && iop_power == 0x20 && !ap_sent) {
            ap_sent = true;
            tx(EP_MGMT, FIELD_PREP(MGMT_TYPE, MSG_AP_PWR) | FIELD_PREP(MGMT_PWR, 0x20));
        }
    }
    return n;
}

static bool boot_done(void)
{
    return ap_sent && ap_power == 0x20;
}

static void print_epmap(void)
{
    char line[512];
    u32 k = 0;

    for (u32 ep = 0; ep < 256; ep++)
        if (want_ep(ep))
            k += snprintf(line + k, sizeof line - k, " 0x%02x", ep);
    line[k] = 0;
    P("EPMAP (done %u):%s\n", epmap_done, k ? line : " (none)");
    P("EPMAP check: 0x20 %u, 0x23 %u, 0x24 %u, 0x37 %u, crashlog %u syslog %u ioreport %u oslog "
      "%u\n",
      want_ep(0x20), want_ep(0x23), want_ep(0x24), want_ep(0x37), want_ep(1), want_ep(2), want_ep(4),
      want_ep(8));
}

static void state_line(const char *when)
{
    P("%s: hello %u (versions %u..%u) epmap_done %u iop_power 0x%x ap_power 0x%x ap_sent %u "
      "crashed %u needs-3-level-map %u; buffer requests crashlog 0x%lx syslog 0x%lx ioreport 0x%lx "
      "oslog 0x%lx; syslog init %u x %u bytes, %u lines printed\n",
      when, hello_seen, hello_min, hello_max, epmap_done, iop_power, ap_power, ap_sent, crashed,
      need_map, buf_crash.req, buf_syslog.req, buf_ioreport.req, buf_oslog.req, syslog_cnt,
      syslog_size, syslog_lines);
    buf_peek("ioreport", &buf_ioreport);
    buf_peek("syslog", &buf_syslog);
    buf_peek("oslog", &buf_oslog);
}

static bool asc_ready(void)
{
    if (asc)
        return true;
    asc = asc_init(DCP_PATH);
    if (!asc)
        return false;
    u64 base;
    reg_of(DCP_PATH, 0, &base, NULL);
    asc_cpu = base;
    return true;
}

static u64 step_handshake(u64 start_mask)
{
    struct asc_message m;
    u32 pending = 0;

    sys_start = start_mask & GENMASK(31, 0);
    dva_offset_form = start_mask & BIT(32);
    need_map = false;
    P("step 1: map setup, drain, then one RTKit handshake; system endpoints to start: mask 0x%lx; "
      "AP buffer DVA form %s\n",
      sys_start, dva_offset_form ? "B (iova - vm-base)" : "A (full iova)");
    if (!asc_ready())
        return 1;
    map_ready(); /* the walk before anything is written; address-0 requests are refused if off */
    dump_asc("step1");
    if (!(read32(asc_cpu + ASC_CPU_CONTROL) & 0x10)) {
        P("ASC CPU not running: no handshake (would be a cold boot of the DCP)\n");
        return 2;
    }
    /* whatever iBoot's session left in the outbox, before we say anything */
    u64 end = timeout_calculate(200 * 1000);
    while (!timeout_expired(end) && pending < 64)
        if (asc_recv(asc, &m)) {
            tr_add('R', m.msg1, m.msg0);
            pending++;
        }
    P("drain: %u queued message(s) before the first TX\n", pending);
    tr_flush();

    tx(EP_MGMT, FIELD_PREP(MGMT_TYPE, MSG_IOP_PWR) | FIELD_PREP(MGMT_PWR, 0x220));
    u32 n = pump(3000, boot_done);
    P("handshake: %u message(s) received in the boot phase\n", n);
    tr_flush();
    state_line("after boot phase");
    print_epmap();
    n = pump(2000, NULL);
    P("listen 2 s after the handshake: %u message(s)\n", n);
    tr_flush();
    state_line("step 1 end");
    dump_asc("step1 end");
    return (hello_seen ? 0x10 : 0) | (epmap_done ? 0x20 : 0) | (iop_power == 0x20 ? 0x40 : 0) |
           (ap_power == 0x20 ? 0x80 : 0) | (crashed ? 0x100 : 0) | (need_map ? 0x200 : 0) |
           (map_pages ? 0x400 : 0) | (syslog_lines ? 0x800 : 0);
}

static u64 step_post(u32 ms)
{
    need_map = false;
    P("step 2: state after the handshake, serve %u ms\n", ms);
    dump_asc("step2");
    if (dcp_sid == ~0u)
        dcp_sid = mapper_sid();
    dump_dart("dart-dcp", DCP_DART_PATH, 0, dcp_sid, false);
    dump_dart("dart-disp0", DISP_DART_PATH, 0, 0, false);
    fb_hash("step2");
    if (!asc_ready())
        return 1;
    u32 n = pump(ms, NULL);
    P("step 2: %u message(s)\n", n);
    tr_flush();
    state_line("step 2 end");
    return (crashed ? 0x100 : 0) | (need_map ? 0x200 : 0) | (iop_power == 0x20 ? 0x40 : 0) |
           (ap_power == 0x20 ? 0x80 : 0) | (syslog_lines ? 0x800 : 0);
}

static u64 step_start_ep(u64 arg)
{
    u32 ep = arg & 0xff, ms = FIELD_GET(GENMASK(31, 16), arg);
    bool sys = ep == EP_SYSLOG || ep == EP_DEBUG || ep == EP_IOREPORT || ep == EP_OSLOG;

    ms = ms ? ms : 3000;
    need_map = false;
    P("step 3: START_EP 0x%02x, then serve %u ms\n", ep, ms);
    if (!asc_ready() || !epmap_done || (ep < 0x20 && !sys) || !want_ep(ep)) {
        P("refused: ep 0x%02x not in the EPMAP (or no handshake yet)\n", ep);
        return 1;
    }
    tx(EP_MGMT, FIELD_PREP(MGMT_TYPE, MSG_START_EP) | BIT(1) | FIELD_PREP(GENMASK(39, 32), ep));
    e23.ep_started = e23.ep_started || ep == EP_IBOOT;
    u32 n = pump(ms, NULL);
    P("step 3: %u message(s)\n", n);
    tr_flush();
    state_line("step 3 end");
    dump_asc("step3 end");
    return (crashed ? 0x100 : 0) | (need_map ? 0x200 : 0) | (iop_power == 0x20 ? 0x40 : 0) |
           (ap_power == 0x20 ? 0x80 : 0);
}

static bool afk_started(void)
{
    return e23.started || e23.bad;
}

static bool afk_disp0(void)
{
    return e23.disp0_ch >= 0 || e23.bad;
}

static bool afk_replied(void)
{
    return e23.reply_ready || e23.bad || crashed;
}

static bool tx_consumed(void)
{
    struct ring *rb = &e23.tx;

    return !rb->ready || rd32(rb->hdr + rb->roff) == rd32(rb->hdr + rb->woff);
}

static bool crash_seen(void)
{
    return crashed;
}

/*
 * Liveness after an AP->IOP write, passive only:
 *  - the A2I mailbox empty within 20 ms of the write (a2i_wait): the IOP took the doorbell. [HW
 *    p2e-a] after the IOP crashed, A2I stayed non-empty for the rest of the boot while ASC RUN
 *    stayed 1, so RUN is printed but is no liveness signal on its own
 *  - for a ring write, the TX ring consumed within 500 ms: the IOP's rptr caught up with our
 *    wptr. The firmware stores its rptr before it parses the entry (DCP firmware analysis, Q2.4),
 *    so this alone does not prove the parse returned; the A2I check of the next write does
 *  - no crashlog buffer request within 300 ms (a crashlog request after the handshake = crash)
 * No RTKit echo: in p2e-a the repeated AP_PWR_STATE 0x20 was followed 2.9 ms later by a crashlog
 * request, and the IOP stopped draining its inbox; it is never sent again.
 * On a loss e23.lost is set and the step stops writing.
 */
static bool live(const char *after, bool ring_write)
{
    u32 lines0 = syslog_lines;
    bool run = read32(asc_cpu + ASC_CPU_CONTROL) & 0x10;
    s64 dr = a2i_wait(20000);
    bool cons = true;
    u32 rp = 0, wp = 0;

    if (ring_write && e23.tx.ready) {
        pump(500, tx_consumed);
        cons = tx_consumed();
        rp = rd32(e23.tx.hdr + e23.tx.roff);
        wp = rd32(e23.tx.hdr + e23.tx.woff);
    }
    pump(300, crash_seen);
    bool ok = dr >= 0 && cons && !crashed;
    P("t=%lu us live after %s: RUN %u, A2I drained %s%ld us, TX ring %s (rptr 0x%x wptr 0x%x), "
      "crashed %u, syslog lines +%u -> %s\n",
      now_us(), after, run, dr < 0 ? "NO " : "in ", dr,
      !ring_write ? "n/a" : cons ? "consumed" : "NOT consumed", rp, wp, crashed,
      syslog_lines - lines0, ok ? "ALIVE" : "LOST");
    if (!ok) {
        e23.lost = true;
        if (crashed) /* [HW p2f-a] the crash notification follows the crashlog buffer request */
            pump(1500, NULL);
    }
    return ok;
}

/* One disp0-service command with dcp_iboot.c's payload {op, len = 16, 0, 0} (HW experiment: m1n1's
 * iBoot-protocol opcodes and payload, not verified on T605X), framed as AFKEPInterfaceV2's command:
 * class 1, type AFK_T_STD_SERVICE, command head with seq and rx size, with oob the OOB block naming
 * the tx and rx buffers (the payload is also sent inline, as the AP does). Then liveness, then a
 * bounded wait for the class-2 reply with this seq. Returns 1 reply, 0 none, -1 TX refused,
 * -2 DCP lost. */
#define IB_PAY_MAX 0xe0 /* the largest payload: swap_set_layer's 0xd8 */

static int ib_cmd2(u32 op, const char *what, u32 ms, u32 fr, const void *pay, u32 plen)
{
    u8 *txb = (u8 *)e23.txb.pa, *rxb = (u8 *)e23.rxb.pa;
    u32 txcmd_w[4 + IB_PAY_MAX / 4] = {op, 16 + plen, 0, 0}; /* dcp_iboot.c's struct txcmd */
    u32 tlen = 16 + plen;
    u8 m[0x38 + sizeof txcmd_w];
    struct afkv2_head *h = (void *)m;
    struct afkep_hdr *e = (void *)(m + 0x08);
    struct afk_cmd_head *c = (void *)(m + 0x18);
    struct afk_oob *o = (void *)(m + 0x20);
    bool oob = fr != FR_B;
    u32 off = oob ? 0x38 : 0x20, size = off + tlen;

    if (plen > IB_PAY_MAX) {
        P("ib %s: payload %u bytes too long, not sent\n", what, plen);
        return -1;
    }
    if (plen)
        memcpy((u8 *)txcmd_w + 16, pay, plen);
    memset(rxb, 0, IB_BUF_LEN);
    cline(rxb, IB_BUF_LEN);
    memcpy(txb, txcmd_w, tlen);
    cline(txb, tlen);
    memset(m, 0, sizeof m);
    h->ctr = e23.ctr++;
    h->channel = e23.disp0_ch;
    h->len = size - sizeof *h;
    e->tag = 0;
    e->type = AFK_T_STD_SERVICE;
    e->cls = AFK_CLASS_COMMAND;
    c->flags = oob ? AFK_HFLAG_OOB : 0;
    c->seq = ++e23.cmd_seq;
    c->word = fr == FR_OOB ? IB_BUF_LEN : fr == FR_A ? 0 : AFK_INLINE_RX;
    if (oob) {
        o->rxbuf = e23.rxb.dva;
        o->txbuf = e23.txb.dva;
        o->rxlen = fr == FR_A ? 0 : fr == FR_C ? 0x10 : IB_BUF_LEN;
        o->txlen = tlen;
    }
    memcpy(m + off, txcmd_w, tlen);
    e23.reply_ready = false;
    e23.body = NULL;
    e23.body_len = 0;
    e23.body_src = "";
    e23.retcode = AFK_RETCODE_INIT;
    e23.cmd_oob = oob;
    e23.cmd_pending = true;
    P("t=%lu us ib %s: op %u, ch %d, seq %u, framing %s (txbuf 0x%lx rxbuf 0x%lx)\n", now_us(),
      what, op, e23.disp0_ch, c->seq, fr_name[fr], e23.txb.dva, e23.rxb.dva);
    if (!afk_tx(m, size, what)) {
        e23.cmd_pending = false;
        return -1;
    }
    u64 t = now_us();
    bool alive = live(what, true);
    if (alive)
        pump(ms, afk_replied);
    e23.cmd_pending = false;
    if (!e23.reply_ready) {
        cline(rxb, IB_BUF_LEN);
        hex_line("rx buffer (no reply)", rxb, 64);
        P("ib %s: NO reply in %u ms%s\n", what, ms, alive ? "" : " (DCP lost, wait skipped)");
        return alive ? 0 : -2;
    }
    P("ib %s: reply after %lu us, retcode 0x%08x, body %u bytes (%s)\n", what, now_us() - t,
      e23.retcode, e23.body_len, e23.body_src);
    return alive ? 1 : -2;
}

static int ib_cmd(u32 op, const char *what, u32 ms, bool oob)
{
    return ib_cmd2(op, what, ms, oob ? FR_OOB : FR_B, NULL, 0);
}

static bool modes_have_panel;
/* the replies' entries, verbatim, for step 7's variant B (set_mode copies them) */
static u8 tm_save[8][24], cm_save[24];
static u32 tm_n, cm_n;

/* dcp_iboot.c struct rxcmd {op, len, payload} in the reply body */
static void ib_decode(u32 op)
{
    const u8 *rx = e23.body;
    u32 len = e23.body_len;

    if (!rx || len < 8) {
        P("ib decode: body %u bytes, too short for dcp_iboot.c's rxcmd\n", len);
        return;
    }
    const u32 *w = (const u32 *)rx;
    P("ib rxcmd: op %u len %u\n", w[0], w[1]);
    const u8 *pl = rx + 8;
    u32 pn = len - 8;
    if (op == IB_GET_HPD) {
        if (pn >= 12)
            P("ib get_hpd: hpd %u timing_cnt %u color_cnt %u (payload %u bytes)\n", pl[0],
              *(const u32 *)(pl + 4), *(const u32 *)(pl + 8), pn);
        else
            P("ib get_hpd: payload %u bytes, shorter than get_hpd_resp\n", pn);
        return;
    }
    u32 cnt = pn >= 4 ? *(const u32 *)pl : 0, max = pn > 4 ? (pn - 4) / 24 : 0;
    P("ib %s: count %u (room for %u entries of 24 bytes)\n",
      op == IB_GET_TIMING ? "get_timing_modes" : "get_color_modes", cnt, max);
    for (u32 i = 0; i < cnt && i < max && i < 64; i++) {
        const u32 *e = (const u32 *)(pl + 4 + 24 * i);
        if (op == IB_GET_TIMING) {
            P("  timing[%u]: valid %u %ux%u fps 0x%x (%u.%02u) pad %08x %08x\n", i, e[0], e[1], e[2],
              e[3], e[3] >> 16, ((e[3] & 0xffff) * 100 + 0x7fff) >> 16, e[4], e[5]);
            modes_have_panel = modes_have_panel || (e[1] == 3456 && e[2] == 2234);
            if (i < 8) {
                memcpy(tm_save[i], e, 24);
                tm_n = i + 1;
            }
        } else {
            P("  color[%u]: valid %u colorimetry %u eotf %u encoding %u bpp %u pad %08x\n", i, e[0],
              e[1], e[2], e[3], e[4], e[5]);
            if (!i) {
                memcpy(cm_save, e, 24);
                cm_n = 1;
            }
        }
    }
}

/*
 * step 5: the AFK ring on 0x23: START_EP (unless already sent), RBEP_INIT, GETBUF -> map_buf +
 * GETBUF_ACK, INIT_TX/INIT_RX -> START, START_ACK; a wait of arg[31:16] ms (0: 3 s) for the
 * announces, decoded by the AP-side AFKEPV2 reading; liveness. Then, if disp0-service was announced
 * and arg bit 0 is clear: OPEN on its channel, liveness, get_hpd, liveness; only if get_hpd got a
 * reply, get_timing_modes and get_color_modes the same way. Stops at the first DCP loss or the
 * first command without a reply. arg bit 2: commands without the OOB block (reply inline); bit 3:
 * TX entries 64-byte aligned instead of 128 (bit 1, p2e-a's liveness ping, is gone). Every wait
 * bounded.
 */
static u64 step_afk(u64 arg)
{
    u32 ms = FIELD_GET(GENMASK(31, 16), arg);
    bool queries = !(arg & 1), oob = !(arg & 4);
    u64 pa;

    ms = ms ? ms : 3000;
    need_map = false;
    e23.txalign = (arg & 8) ? 64 : 128;
    P("step 5: AFK ring on 0x%02x, AFKEPV2 framing (AP-side layout), announce wait %u ms, queries "
      "%s, commands %s, TX alignment %u, passive liveness checks\n",
      EP_IBOOT, ms, queries ? "on" : "off", oob ? "with OOB block" : "inline", e23.txalign);
    if (!asc_ready() || !epmap_done || !want_ep(EP_IBOOT) || !boot_done()) {
        P("refused: no completed handshake or 0x23 not in the EPMAP\n");
        return 1u << 31;
    }
    if (e23.init_sent) {
        P("refused: RBEP_INIT already sent in this boot\n");
        return 1u << 31;
    }
    watch_a2i = true;
    if (!e23.ep_started) {
        tx(EP_MGMT, FIELD_PREP(MGMT_TYPE, MSG_START_EP) | BIT(1) |
                        FIELD_PREP(GENMASK(39, 32), EP_IBOOT));
        e23.ep_started = true;
        pump(100, NULL);
    }
    e23.init_sent = true;
    P("t=%lu us afk: RBEP_INIT\n", now_us());
    tx(EP_IBOOT, FIELD_PREP(RBEP_TYPE, RBEP_INIT));
    pump(3000, afk_started);
    P("afk init: init_ack %u getbuf %u rings tx %u rx %u started %u bad %u\n", e23.init_ack,
      !!e23.shm.dva, e23.tx.ready, e23.rx.ready, e23.started, e23.bad);
    tr_flush();
    if (e23.started && !e23.bad) {
        pump(ms, afk_disp0);
        if (e23.disp0_ch >= 0)
            pump(300, NULL); /* other services announced right after it */
        tr_flush();
    }
    if (e23.rx.ready)
        hdr_dump("RX", e23.rx.hdr);
    if (e23.tx.ready)
        hdr_dump("TX", e23.tx.hdr);
    P("afk announces: %u\n", e23.n_ann);
    for (u32 i = 0; i < e23.n_ann; i++)
        P("  ch %u name \"%s\" EPICName \"%s\" EPICProviderClass \"%s\" unit %ld\n",
          e23.ann[i].channel, e23.ann[i].name, e23.ann[i].ename, e23.ann[i].eclass,
          e23.ann[i].unit);
    u64 ok = 0;
    bool alive = live("ring-up (START_EP, RBEP_INIT, GETBUF_ACK, START)", false);
    tr_flush();
    if (alive && e23.disp0_ch >= 0 && queries && !e23.bad) {
        if (e23.disp0_ch != 3)
            P("note: the announce names channel %d, not 3 as in the recon; using the bytes\n",
              e23.disp0_ch);
        u32 entries0 = e23.entries;
        if (afk_open(e23.disp0_ch)) {
            alive = live("OPEN", true);
            if (alive)
                pump(300, NULL); /* whatever the IOP sends for the OPEN */
        } else {
            alive = false;
        }
        tr_flush();
        P("OPEN on ch %d: sent %u, consumed %u, IOP open report %u, RX entries since %u -> %s\n",
          e23.disp0_ch, e23.open_sent, tx_consumed(), e23.open_seen, e23.entries - entries0,
          alive ? "DCP alive" : "DCP lost or TX refused, stop");
        if (alive && !e23.bad) {
            e23.txb.dva = map_buf(IB_BUF_LEN, &pa, "ib-txbuf");
            e23.txb.pa = pa;
            e23.txb.sz = IB_BUF_LEN;
            e23.rxb.dva = e23.txb.dva ? map_buf(IB_BUF_LEN, &pa, "ib-rxbuf") : 0;
            e23.rxb.pa = pa;
            e23.rxb.sz = IB_BUF_LEN;
            if (e23.txb.dva && e23.rxb.dva) {
                static const struct {
                    u32 op, bit;
                    const char *what;
                } q[] = {{IB_GET_HPD, 0x40, "get_hpd"},
                         {IB_GET_TIMING, 0x80, "get_timing_modes"},
                         {IB_GET_COLOR, 0x100, "get_color_modes"}};
                for (u32 i = 0; i < 3 && !e23.bad; i++) {
                    int rc = ib_cmd(q[i].op, q[i].what, 2000, oob);
                    tr_flush();
                    if (rc == 1 && e23.retcode == 0) {
                        ok |= q[i].bit;
                        ib_decode(q[i].op);
                    } else if (rc == 1) {
                        P("ib %s: retcode 0x%08x is not 0: body left raw\n", q[i].what,
                          e23.retcode);
                    }
                    if (rc != 1) {
                        P("ib: stop after %s (%s)\n", q[i].what,
                          rc == 0 ? "no reply" : rc == -1 ? "TX refused" : "DCP lost");
                        break;
                    }
                }
            } else {
                need_map = true;
            }
        }
    }
    pump(500, NULL);
    tr_flush();
    if (e23.rx.ready)
        hdr_dump("RX end", e23.rx.hdr);
    if (e23.tx.ready)
        hdr_dump("TX end", e23.tx.hdr);
    P("afk layout: rptr @0x%x wptr @0x%x (%s), RX entry alignment %u, TX alignment %u\n",
      e23.rx.roff, e23.rx.woff, e23.layout_known ? "detected" : "default", e23.align, e23.txalign);
    P("afk end: recv msgs %u, entries %u, reports %u, IOP commands %u, replies %u (seq mismatch "
      "%u), unknown %u, bad %u, lost %u; A2I not drained %u; 3456x2234 in the timing list %u\n",
      e23.recv_msgs, e23.entries, e23.reports, e23.iop_cmds, e23.replies, e23.seq_mismatch,
      e23.unknown, e23.bad, e23.lost, a2i_stuck, modes_have_panel);
    watch_a2i = false;
    state_line("step 5 end");
    buf_peek("afk-shm", &e23.shm);
    dump_asc("step5 end");
    return (e23.ep_started ? 1 : 0) | (e23.shm.dva ? 2 : 0) | (e23.tx.ready && e23.rx.ready ? 4 : 0) |
           (e23.started ? 8 : 0) | (e23.n_ann ? 0x10 : 0) | (e23.disp0_ch >= 0 ? 0x20 : 0) | ok |
           (need_map ? 0x200 : 0) | (modes_have_panel ? 0x400 : 0) | (crashed ? 0x800 : 0) |
           (e23.bad ? 0x1000 : 0) | (syslog_lines ? 0x2000 : 0) | (e23.open_sent ? 0x4000 : 0) |
           (e23.lost ? 0x8000 : 0) | ((u64)e23.n_ann << 16) | (e23.replies ? BIT(25) : 0) |
           (e23.open_seen ? BIT(26) : 0);
}

/*
 * Probe 2f: a BGRA8888 surface of 8 colour bars, mapped at one IOVA in dart-dcp SID 23 and in
 * dart-disp0 SID 0 (the first dart-disp0 write), then scanned out through the
 * iBoot service's swap ops (the iBoot swap analysis is the authority for the payloads) and swapped back
 * to the iBoot surface. Nothing is ever freed, unmapped or changed in an existing entry.
 */
#define SURF_W        3456
#define SURF_H        2234
#define SURF_STRIDE   (SURF_W * 4)
#define SURF_PAGES    (((u64)SURF_STRIDE * SURF_H + SZ_16K - 1) / SZ_16K) /* 1885 */
#define SURF_IOVA0    0x10010000000ul /* >= m1n1's DCP allocator range start (observation) */
#define SURF_IOVA_END 0x10020000000ul
#define SURF_ALIGN    ((u64)TBL_N * SZ_16K) /* one L2 table: the new range gets a table of its own */

#define IB_SET_POWER       2
#define IB_SET_MODE        6
#define IB_SWAP_BEGIN      0xf
#define IB_SWAP_SET_LAYER  0x10
#define IB_SWAP_END        0x12
#define IB_FMT_BGRA_A      2 /* recon 2.6: 1 and 2 both carry the BGRA tag 0x42475241 */
#define IB_FMT_BGRA_B      1
#define IB_FMT_W30R        9
#define IB_ADDR_PLANAR     1

/* dcp_iboot.h's layouts (the firmware's offsets, recon 2.1 and 2.7), local to the probe */
struct ib_plane {
    u32 unk1;
    u64 addr;
    u32 tile_size, stride, unk2[4], addr_format, unk3;
} PACKED;

struct ib_layer {
    struct ib_plane planes[3];
    u32 unk, plane_cnt, width, height, surface_fmt, colorspace, eotf;
    u8 transform, padding[3];
} PACKED;

struct ib_rect {
    u32 w, h, x, y;
} PACKED;

struct ib_set_layer { /* swap_set_layer_cmd_v13_3: the only form this firmware accepts (recon 11/12) */
    u32 unk, layer_id;
    struct ib_layer layer;
    u32 unk3, unk4;
    struct ib_rect src, dst;
    u32 unk2;
} PACKED;

_Static_assert(sizeof(struct ib_plane) == 0x2c, "plane");
_Static_assert(sizeof(struct ib_layer) == 0xa4, "layer");
_Static_assert(sizeof(struct ib_set_layer) == 0xd8, "swap_set_layer body, total 0xe8 with the header");

static struct {
    bool disp_tried, disp_ok, built, mapped;
    u8 *buf;
    u64 disp_base, disp_l0, disp_flags, boot_iova, iova;
    u32 disp_sid;
} surf;

/* dart-disp0 reg[0] SID 0: 3-level tables, and its boot FB leaf carries dart-dcp's flags plus
 * UNCACHABLE (hardware test 2a: 0x...03); the boot FB sits at the same IOVA in both DARTs */
static bool disp_ready(void)
{
    u64 size, pte;

    if (surf.disp_tried)
        return surf.disp_ok;
    surf.disp_tried = true;
    int node = adt_path_offset(adt, DISP_DART_PATH);
    if (node < 0 || !adt_is_compatible(adt, node, "dart,t8110") ||
        reg_of(DISP_DART_PATH, 0, &surf.disp_base, &size) < 0) {
        P("surf: no dart-disp0 t8110 reg[0], off\n");
        return false;
    }
    u32 tcr = read32(surf.disp_base + T8110_TCR + 4 * surf.disp_sid);
    u32 ttbr = read32(surf.disp_base + T8110_TTBR + 4 * surf.disp_sid);
    surf.disp_l0 = FIELD_GET(T8110_TTBR_A, ttbr) << 14;
    if (!(tcr & T8110_TCR_3LVL) || !(ttbr & T8110_TTBR_V)) {
        P("surf: dart-disp0 sid %u TCR 0x%08x TTBR 0x%08x: not a valid 3-level table, off\n",
          surf.disp_sid, tcr, ttbr);
        return false;
    }
    u64 fb = walk("dart-disp0", surf.disp_sid, surf.disp_l0, tcr);
    if (fb == ~0ul || !lookup(surf.disp_l0, 3, fb, &pte)) {
        P("surf: no boot FB leaf in dart-disp0 to copy flags from, off\n");
        return false;
    }
    surf.disp_flags = pte & ~T6000_PTE_OFF;
    if (surf.disp_flags != (DCP_LEAF_FLAGS | PTE_BIT1)) {
        P("surf: dart-disp0 boot FB leaf flags 0x%016lx != expected 0x%016lx, off\n",
          surf.disp_flags, (u64)(DCP_LEAF_FLAGS | PTE_BIT1));
        return false;
    }
    if (dcp_fb_iova != fb) {
        P("surf: boot FB at iova 0x%lx in dart-disp0 but 0x%lx in dart-dcp, off\n", fb, dcp_fb_iova);
        return false;
    }
    surf.boot_iova = fb;
    P("surf: dart-disp0 sid %u base 0x%lx L0 0x%lx, leaf flags 0x%016lx (copied from the boot FB leaf "
      "0x%016lx); boot FB iova 0x%lx in both DARTs\n",
      surf.disp_sid, surf.disp_base, surf.disp_l0, surf.disp_flags, pte, fb);
    surf.disp_ok = true;
    return true;
}

/* B,G,R,A in memory: white, yellow, cyan, green, magenta, red, blue, black; A = 0xff */
static void surf_fill(u8 *buf)
{
    static const u32 bar[8] = {0xffffffff, 0xffffff00, 0xff00ffff, 0xff00ff00,
                               0xffff00ff, 0xffff0000, 0xff0000ff, 0xff000000};
    u32 *row = (u32 *)buf;

    for (u32 x = 0; x < SURF_W; x++)
        row[x] = bar[x * 8 / SURF_W];
    for (u32 y = 1; y < SURF_H; y++)
        memcpy(buf + (u64)y * SURF_STRIDE, buf, SURF_STRIDE);
}

/* The first 32 MiB-aligned range from SURF_IOVA0 of n pages whose every slot is empty (entry 0, or
 * its table absent) in both DARTs; 0 when none or a walk is refused. Read only. */
static u64 surf_pick(u64 n)
{
    u64 *s;

    for (u64 base = SURF_IOVA0; base + n * SZ_16K <= SURF_IOVA_END; base += SURF_ALIGN) {
        bool free = true;
        for (u32 d = 0; d < 2 && free; d++) {
            u64 l0 = d ? surf.disp_l0 : dcp_l0;
            for (u64 i = 0; i < n; i++) {
                int rc = leaf_slot_l0(l0, base + i * SZ_16K, false, &s);
                if (rc < 0) {
                    P("surf: iova 0x%lx: %s walk refused (%d)\n", base + i * SZ_16K,
                      d ? "dart-disp0" : "dart-dcp", rc);
                    return 0;
                }
                if (rc == 0 && *s) {
                    P("surf: iova 0x%lx already holds 0x%016lx in %s, next range\n",
                      base + i * SZ_16K, *s, d ? "dart-disp0" : "dart-dcp");
                    free = false;
                    break;
                }
            }
        }
        if (free)
            return base;
    }
    return 0;
}

/* n leaves for buf's pages at iova in one DART (missing L1/L2 tables are created), then the SID's TLB
 * flush, then a lookup of every leaf. true when all n read back as written. */
static bool surf_map_in(const char *name, u64 l0, u64 dbase, u32 sid, u64 flags, u64 iova,
                        const u8 *buf, u64 n)
{
    u64 *s, pte = 0, ok = 0, first = 0, last = 0;

    for (u64 i = 0; i < n; i++) {
        int rc = leaf_slot_l0(l0, iova + i * SZ_16K, true, &s);
        if (rc || *s || !s1_ok((u64)s, true)) {
            P("surf %s: iova 0x%lx: slot refused at write (%d), %lu of %lu pages written\n", name,
              iova + i * SZ_16K, rc, i, n);
            return false;
        }
        *s = FIELD_PREP(T6000_PTE_OFF, ((u64)buf + i * SZ_16K) >> 14) | flags;
        dc_civac_range(s, sizeof *s);
        if (i == 0 || i + 1 == n)
            P("surf %s: leaf at %p (iova 0x%lx) = 0x%016lx\n", name, s, iova + i * SZ_16K, *s);
    }
    sysop("dsb sy");
    tlb_flush_dart(dbase, sid, name);
    for (u64 i = 0; i < n; i++) {
        u64 want = FIELD_PREP(T6000_PTE_OFF, ((u64)buf + i * SZ_16K) >> 14) | flags;
        if (lookup(l0, 3, iova + i * SZ_16K, &pte) && pte == want)
            ok++;
        if (i == 0)
            first = pte;
        if (i + 1 == n)
            last = pte;
    }
    P("surf %s: %lu pages at iova 0x%lx..0x%lx, read back %lu of %lu as written; first leaf 0x%016lx, "
      "last leaf 0x%016lx\n",
      name, n, iova, iova + n * SZ_16K, ok, n, first, last);
    return ok == n;
}

static u64 step_surf(void)
{
    u64 n = SURF_PAGES, bytes = n * SZ_16K, ret = 0;

    P("step 6: surface %ux%u BGRA8888, stride %u, %lu pages (%lu bytes); mapped in dart-dcp SID 23 and "
      "dart-disp0 SID 0\n",
      SURF_W, SURF_H, SURF_STRIDE, n, bytes);
    if (surf.mapped || surf.built) {
        P("refused: the surface was built already in this boot\n");
        return 1u << 31;
    }
    if (!map_ready() || !disp_ready()) {
        P("refused: mapper not ready\n");
        return 1u << 31;
    }
    ret |= 1;
    u8 *buf = memalign(SZ_16K, bytes);
    if (!buf || !s1_ok((u64)buf, true) || !s1_ok((u64)buf + bytes - 1, true) ||
        heap_holes_skip((uintptr_t)buf, bytes, SZ_16K) != (uintptr_t)buf) {
        P("surf: buffer %p of %lu bytes unusable (not mapped writable, or inside a debug/lifeline/UEFI "
          "range)\n",
          buf, bytes);
        return ret | 1u << 31;
    }
    memset(buf, 0, bytes);
    surf_fill(buf);
    dc_civac_range(buf, bytes);
    sysop("dsb sy");
    surf.buf = buf;
    surf.built = true;
    ret |= 2;
    const u32 *px = (const u32 *)buf;
    P("surf: buffer pa 0x%lx..0x%lx (identity-mapped, outside the debug region, the lifeline region and "
      "the UEFI window), filled and cleaned to PoC; row 0 at x = 0, 432, .. 3024: %08x %08x %08x %08x "
      "%08x %08x %08x %08x; last row first pixel %08x\n",
      (u64)buf, (u64)buf + bytes, px[0], px[432], px[864], px[1296], px[1728], px[2160], px[2592],
      px[3024], px[(u64)(SURF_H - 1) * SURF_W]);
    u64 iova = surf_pick(n);
    if (!iova) {
        P("surf: no free range of %lu pages in 0x%lx..0x%lx in both DARTs\n", n, (u64)SURF_IOVA0,
          (u64)SURF_IOVA_END);
        return ret | 1u << 31;
    }
    P("surf: iova 0x%lx proved unmapped in both DARTs (every slot empty or its table absent)\n", iova);
    if (!surf_map_in("dart-dcp", dcp_l0, dcp_dart_base, dcp_sid, map_flags, iova, buf, n))
        return ret | 1u << 31;
    ret |= 4;
    if (!surf_map_in("dart-disp0", surf.disp_l0, surf.disp_base, surf.disp_sid, surf.disp_flags,
                     iova, buf, n))
        return ret | 1u << 31;
    ret |= 8;
    surf.iova = iova;
    surf.mapped = true;
    /* the whole tables again: every iBoot run unchanged, our run added */
    walk("dart-dcp", dcp_sid, dcp_l0, read32(dcp_dart_base + T8110_TCR + 4 * dcp_sid));
    walk("dart-disp0", surf.disp_sid, surf.disp_l0,
         read32(surf.disp_base + T8110_TCR + 4 * surf.disp_sid));
    P("step 6 done: surface at iova 0x%lx (pa 0x%lx), boot surface at iova 0x%lx\n", iova, (u64)buf,
      surf.boot_iova);
    return ret;
}

/* the framing of the ops whose handler returns no reply body (hardware test 2g's step 8 sets it); every other
 * op keeps the framing that is proven for replies with a body */
static u32 nb_fr = FR_OOB;

static u32 fr_for(u32 op)
{
    return op == IB_SET_POWER || op == IB_SET_MODE || op == IB_SWAP_SET_LAYER || op == IB_SWAP_END
               ? nb_fr
               : FR_OOB;
}

/* one iBoot-protocol command with a payload: 1 = replied with retcode 0, 0 = replied with a non-zero
 * retcode (e23.retcode), -1 = no reply, TX refused or the DCP lost */
static int ib_do(u32 op, const char *what, const void *pay, u32 plen)
{
    int rc = ib_cmd2(op, what, 3000, fr_for(op), pay, plen);

    tr_flush();
    if (rc != 1)
        return -1;
    return e23.retcode == 0;
}

struct swres {
    int ok[3]; /* begin, set_layer, end: 1 retcode 0, 0 non-zero retcode, -1 no reply, -2 not sent */
    u32 rc[3];
    u32 id;
};

/* swap_begin, swap_set_layer (layer 0: addr, stride 13824, 3456x2234, src = dst = the screen),
 * swap_end. A failed set_layer leaves the swap open on purpose: committing an empty swap is the one
 * thing worse than not committing. */
static bool swap_seq(const char *tag, u64 addr, u32 fmt, struct swres *r)
{
    char w[48];
    struct ib_set_layer sl;
    u8 end_pay[12] = {0};
    u32 cm[6] = {0, 1, 1, 1, 32, 0};
    int k;

    r->ok[0] = r->ok[1] = r->ok[2] = -2;
    r->rc[0] = r->rc[1] = r->rc[2] = 0;
    r->id = 0;
    if (cm_n)
        memcpy(cm, cm_save, 24); /* colorimetry 1, eotf 1, encoding 1, bpp 32 in p2e-b */
    snprintf(w, sizeof w, "swap_begin %s", tag);
    k = ib_do(IB_SWAP_BEGIN, w, NULL, 0);
    r->ok[0] = k;
    r->rc[0] = e23.retcode;
    if (k == 1 && e23.body && e23.body_len >= 0x18) { /* swap id at reply +0x14 (recon 2.8) */
        memcpy(&r->id, e23.body + 0x14, 4);
        P("swap_begin %s: swap id %u\n", tag, r->id);
    }
    if (k != 1)
        return false;
    memset(&sl, 0, sizeof sl);
    sl.layer_id = 0;
    sl.layer.planes[0].addr = addr;
    sl.layer.planes[0].stride = SURF_STRIDE;
    sl.layer.planes[0].addr_format = IB_ADDR_PLANAR;
    sl.layer.plane_cnt = 1;
    sl.layer.width = SURF_W;
    sl.layer.height = SURF_H;
    sl.layer.surface_fmt = fmt;
    sl.layer.colorspace = cm[1];
    sl.layer.eotf = cm[2];
    sl.layer.transform = 0;
    sl.src = (struct ib_rect){SURF_W, SURF_H, 0, 0};
    sl.dst = (struct ib_rect){SURF_W, SURF_H, 0, 0};
    snprintf(w, sizeof w, "swap_set_layer %s", tag);
    P("swap_set_layer %s: layer 0 addr 0x%lx stride %u %ux%u fmt %u colorspace %u eotf %u plane_cnt 1, "
      "src = dst = %ux%u+0+0, total 0x%x\n",
      tag, addr, SURF_STRIDE, SURF_W, SURF_H, fmt, cm[1], cm[2], SURF_W, SURF_H,
      (u32)(16 + sizeof sl));
    k = ib_do(IB_SWAP_SET_LAYER, w, &sl, sizeof sl);
    r->ok[1] = k;
    r->rc[1] = e23.retcode;
    if (k != 1) {
        P("swap %s: set_layer did not succeed, swap_end NOT sent (the swap stays open)\n", tag);
        return false;
    }
    snprintf(w, sizeof w, "swap_end %s", tag);
    k = ib_do(IB_SWAP_END, w, end_pay, sizeof end_pay);
    r->ok[2] = k;
    r->rc[2] = e23.retcode;
    return k == 1;
}

static void swres_line(const char *tag, const struct swres *r)
{
    P("swap %s: swap_begin %d (retcode 0x%08x, id %u), swap_set_layer %d (0x%08x), swap_end %d "
      "(0x%08x); 1 = retcode 0, 0 = non-zero retcode, -1 = no reply, -2 = not sent\n",
      tag, r->ok[0], r->rc[0], r->id, r->ok[1], r->rc[1], r->ok[2], r->rc[2]);
}

/* Read only: the non-zero words of two raw windows of a DART's registers (the T8020-style error block
 * near +0x40 and the block near +0x1100), shown before and after step 7 so a fault the DCP or the
 * display took would be visible. The offsets are not interpreted here. */
static void dart_regs(const char *name, u64 base, const char *when)
{
    static const struct {
        u32 lo, hi;
    } win[] = {{0x40, 0x60}, {0x1100, 0x1180}};
    char line[480];
    u32 k = 0;

    if (!base)
        return;
    for (u32 w = 0; w < 2; w++)
        for (u32 o = win[w].lo; o < win[w].hi; o += 4) {
            u32 v = read32(base + o);
            if (v && k < sizeof line - 24)
                k += snprintf(line + k, sizeof line - k, " @0x%x=0x%08x", o, v);
        }
    line[k] = 0;
    P("dart regs %s %s, non-zero words in +0x40..0x5c and +0x1100..0x117c:%s\n", name, when,
      k ? line : " (none)");
}

/*
 * step 7 (the caller warned the user just before): countdown, then swap to the bars, hold, swap back.
 * arg[31:16] countdown ms (the call itself starts about 20 s after the host decides, host to device is
 * slow), arg[15:8] hold in s (0: 30), bit 0 format code 1 (variant C), bit 1 set_power(1) and
 * set_mode(3456x2234 @60, entries verbatim from the get_* replies) first (variant B), bit 2 no swap
 * back, bit 3 a size probe after set_power: get_hpd padded to a total of 0xe8 bytes, the size of
 * swap_set_layer (p2f-a: the IOP panicked on that command with ASSERT AFKEPCommandContext.cpp:215;
 * set_power has a zero-length reply like set_layer, get_hpd padded has swap_set_layer's size and a
 * reply: the two tell which of them the assert is about). The mailbox is served the whole time
 * (syslog) and liveness is checked after every write.
 */
static u64 step_swap(u64 arg)
{
    u32 cd_ms = FIELD_GET(GENMASK(31, 16), arg), hold_s = FIELD_GET(GENMASK(15, 8), arg);
    u32 fmt = (arg & 1) ? IB_FMT_BGRA_B : IB_FMT_BGRA_A;
    bool varb = arg & 2, noback = arg & 4, sizeprobe = arg & 8;
    struct swres f = {{-2, -2, -2}}, b = {{-2, -2, -2}};
    u64 ret = 0;
    u32 lines0 = syslog_lines;
    int pw = -2, md = -2, sp = -2;

    hold_s = hold_s ? hold_s : 30;
    need_map = false;
    P("step 7: swap to the surface at iova 0x%lx (format code %u%s), countdown %u ms, hold %u s, swap "
      "back %s, variant B pre-ops %s\n",
      surf.iova, fmt, fmt == IB_FMT_BGRA_A ? " = recon's first choice" : " = variant C", cd_ms,
      hold_s, noback ? "off" : "on", varb ? "on" : "off");
    if (!surf.mapped || !e23.started || e23.bad || e23.disp0_ch < 0 || !e23.txb.dva || !e23.rxb.dva ||
        e23.lost || crashed || !boot_done()) {
        P("refused: surface mapped %u, AFK started %u bad %u disp0 ch %d, buffers %u, lost %u, "
          "crashed %u\n",
          surf.mapped, e23.started, e23.bad, e23.disp0_ch, e23.txb.dva && e23.rxb.dva, e23.lost,
          crashed);
        return 1u << 31;
    }
    if (!noback)
        P("swap back target: boot surface iova 0x%lx, format code %u (w30r), stride %u\n",
          surf.boot_iova, IB_FMT_W30R, SURF_STRIDE);
    watch_a2i = true;
    dart_regs("dart-dcp", dcp_dart_base, "before the countdown");
    dart_regs("dart-disp0", surf.disp_base, "before the countdown");
    P("t=%lu us countdown of %u ms starts\n", now_us(), cd_ms);
    pump(cd_ms, crash_seen);
    if (!live("countdown", false)) {
        P("DCP not alive before the swap: nothing sent\n");
        goto out;
    }
    if (varb) {
        u32 pwr = 1;
        pw = ib_do(IB_SET_POWER, "set_power(1)", &pwr, sizeof pwr);
        P("variant B: set_power(1) -> %d (retcode 0x%08x)\n", pw, e23.retcode);
    }
    if (sizeprobe && !e23.lost) {
        u8 pad[IB_PAY_MAX - 8] = {0}; /* 0xd8 bytes: total 0xe8 with the 16-byte header, as set_layer */
        sp = ib_do(IB_GET_HPD, "get_hpd padded to total 0xe8", pad, sizeof pad);
        P("size probe: get_hpd with a 0xe8-byte command -> %d (retcode 0x%08x)\n", sp, e23.retcode);
        if (sp == 1)
            ib_decode(IB_GET_HPD);
    }
    if (e23.lost)
        goto out;
    if (varb) {
        u32 i = 0, t[6];
        for (; i < tm_n; i++) {
            memcpy(t, tm_save[i], sizeof t);
            if (t[1] == SURF_W && t[2] == SURF_H && t[3] == 0x3c0000) /* 60.00 Hz, 16.16 */
                break;
        }
        if (pw != -1 && i < tm_n && cm_n) {
            u8 pay[48];
            memcpy(pay, tm_save[i], 24);
            memcpy(pay + 24, cm_save, 24);
            md = ib_do(IB_SET_MODE, "set_mode(3456x2234 @60)", pay, sizeof pay);
            P("variant B: set_mode(timing %u, colour 0) -> %d (retcode 0x%08x)\n", i, md, e23.retcode);
        } else {
            P("variant B: set_mode not sent (set_power %d, 60 Hz timing entry %s, colour entry %u)\n", pw,
              i < tm_n ? "found" : "missing", cm_n);
        }
        if (e23.lost)
            goto out;
    }
    bool fok = swap_seq("to-bars", surf.iova, fmt, &f);
    swres_line("to-bars", &f);
    ret |= (f.ok[0] == 1 ? 1 : 0) | (f.ok[1] == 1 ? 2 : 0) | (f.ok[2] == 1 ? 4 : 0);
    if (!fok || e23.lost || crashed) {
        P("swap to the bars did not complete: no hold, no swap back\n");
        goto out;
    }
    P("t=%lu us swap_end accepted: the panel should show the 8 colour bars; hold %u s\n", now_us(),
      hold_s);
    pump(hold_s * 1000, crash_seen);
    bool alive = live("hold", false);
    if (alive && !noback) {
        bool bok = swap_seq("to-boot", surf.boot_iova, IB_FMT_W30R, &b);
        swres_line("to-boot", &b);
        ret |= (b.ok[0] == 1 ? 8 : 0) | (b.ok[1] == 1 ? 0x10 : 0) | (b.ok[2] == 1 ? 0x20 : 0);
        if (bok)
            P("t=%lu us swap back accepted: the panel should show OpenBoot's screen again\n", now_us());
    } else if (!alive) {
        P("DCP lost during the hold: no swap back\n");
    }
    pump(1000, crash_seen);
out:
    tr_flush();
    watch_a2i = false;
    dart_regs("dart-dcp", dcp_dart_base, "after step 7");
    dart_regs("dart-disp0", surf.disp_base, "after step 7");
    P("step 7 end: set_power %d size probe %d set_mode %d; to-bars %d/%d/%d id %u; to-boot %d/%d/%d id %u; lost %u "
      "crashed %u; syslog lines +%u\n",
      pw, sp, md, f.ok[0], f.ok[1], f.ok[2], f.id, b.ok[0], b.ok[1], b.ok[2], b.id, e23.lost,
      crashed, syslog_lines - lines0);
    state_line("step 7 end");
    dump_asc("step7 end");
    return ret | (e23.lost ? 0x40 : 0) | (crashed ? 0x80 : 0) | (pw == 1 ? 0x100 : 0) |
           (md == 1 ? 0x200 : 0) | (sp == 1 ? 0x400 : 0);
}

/* the common refusal test of steps 8 to 10: the AFK service is up, its buffers exist, the DCP is alive */
static bool ib_ready(void)
{
    return e23.started && !e23.bad && e23.disp0_ch >= 0 && e23.txb.dva && e23.rxb.dva && !e23.lost &&
           !crashed && boot_done();
}

/*
 * Probe 2g step 8: set_power(1), a command whose handler returns no reply body, with the framing
 * arg[3:0] (1 candidate B, 2 candidate A, 3 variant C; see the FR_ enum). set_power is a no-op when
 * the panel is already on (iBoot swap analysis), so the only thing under test is whether the
 * IOP survives the framing (p2f-b: OOB + OOB response panicked it with
 * ASSERT AFKEPCommandContext.cpp:215, 0.4 ms after the handler ran). Passive liveness after the
 * write and again after a 1 s serve. Returns bit 0 replied with retcode 0, bit 1 replied with a
 * non-zero retcode, bit 2 no reply, bit 3 TX refused, bit 4 DCP lost, bit 5 crashed, bit 6 alive
 * at the end, bit 7 a reply was decoded, bit 31 refused.
 */
static u64 step_power(u64 arg)
{
    u32 fr = arg & 0xf, pwr = 1;

    if (fr < FR_B || fr > FR_C) {
        P("step 8: framing %u is not a candidate (1 B, 2 A, 3 C), refused\n", fr);
        return 1u << 31;
    }
    P("step 8: set_power(1) framed as %s\n", fr_name[fr]);
    if (!ib_ready()) {
        P("refused: AFK started %u bad %u disp0 ch %d, buffers %u, lost %u, crashed %u\n",
          e23.started, e23.bad, e23.disp0_ch, e23.txb.dva && e23.rxb.dva, e23.lost, crashed);
        return 1u << 31;
    }
    nb_fr = fr;
    watch_a2i = true;
    u32 lines0 = syslog_lines;
    int rc = ib_cmd2(IB_SET_POWER, "set_power(1)", 3000, fr, &pwr, sizeof pwr);
    bool replied = e23.reply_ready;
    u32 rcode = e23.retcode;
    tr_flush();
    if (!e23.lost)
        pump(1000, crash_seen);
    bool alive = !e23.lost && !crashed && live("set_power settle", false);
    P("step 8 end: framing %s, set_power %d (reply %u, retcode 0x%08x), lost %u crashed %u, alive "
      "%u, syslog lines +%u\n",
      fr_name[fr], rc, replied, rcode, e23.lost, crashed, alive, syslog_lines - lines0);
    watch_a2i = false;
    tr_flush();
    state_line("step 8 end");
    dump_asc("step8 end");
    return (replied && rcode == 0 ? 1 : 0) | (replied && rcode ? 2 : 0) | (!replied && rc == 0 ? 4 : 0) |
           (rc == -1 ? 8 : 0) | (e23.lost ? 0x10 : 0) | (crashed ? 0x20 : 0) | (alive ? 0x40 : 0) |
           (replied ? 0x80 : 0);
}

/*
 * Probe 2g step 9: swap to the bars at once (the caller has warned the user and waited outside
 * this call, so OpenBoot's UI is frozen only while this runs): swap_begin (FR_OOB), swap_set_layer
 * and swap_end with the framing arg[3:0] (1 B, 2 A, 3 C), arg bit 4 = format code 1 (variant C of
 * 2f). Then a 2 s serve and liveness. No hold, no swap back (step 10). Returns bits 0..2 swap_begin /
 * set_layer / swap_end replied with retcode 0, bit 6 lost, bit 7 crashed, bit 31 refused.
 */
static u64 step_swap_to(u64 arg)
{
    u32 fr = arg & 0xf, fmt = (arg & 0x10) ? IB_FMT_BGRA_B : IB_FMT_BGRA_A;
    struct swres f = {{-2, -2, -2}};
    u32 lines0 = syslog_lines;

    if (fr < FR_B || fr > FR_C) {
        P("step 9: framing %u is not a candidate (1 B, 2 A, 3 C), refused\n", fr);
        return 1u << 31;
    }
    P("step 9: swap to the surface at iova 0x%lx, format code %u, no-body framing %s\n", surf.iova,
      fmt, fr_name[fr]);
    if (!surf.mapped || !ib_ready()) {
        P("refused: surface mapped %u, AFK started %u bad %u disp0 ch %d, buffers %u, lost %u, "
          "crashed %u\n",
          surf.mapped, e23.started, e23.bad, e23.disp0_ch, e23.txb.dva && e23.rxb.dva, e23.lost,
          crashed);
        return 1u << 31;
    }
    nb_fr = fr;
    watch_a2i = true;
    dart_regs("dart-dcp", dcp_dart_base, "before the swap");
    dart_regs("dart-disp0", surf.disp_base, "before the swap");
    bool fok = live("before the swap", false) && swap_seq("to-bars", surf.iova, fmt, &f);
    swres_line("to-bars", &f);
    if (fok) {
        P("t=%lu us swap_end accepted: the panel should show the 8 colour bars\n", now_us());
        pump(2000, crash_seen);
        live("after swap_end", false);
    }
    tr_flush();
    watch_a2i = false;
    dart_regs("dart-dcp", dcp_dart_base, "after the swap");
    dart_regs("dart-disp0", surf.disp_base, "after the swap");
    P("step 9 end: to-bars %d/%d/%d id %u; lost %u crashed %u; syslog lines +%u\n", f.ok[0], f.ok[1],
      f.ok[2], f.id, e23.lost, crashed, syslog_lines - lines0);
    state_line("step 9 end");
    dump_asc("step9 end");
    return (f.ok[0] == 1 ? 1 : 0) | (f.ok[1] == 1 ? 2 : 0) | (f.ok[2] == 1 ? 4 : 0) |
           (e23.lost ? 0x40 : 0) | (crashed ? 0x80 : 0);
}

/*
 * Probe 2g step 10: swap back to the iBoot surface (the same sequence as step 9: swap_begin, then
 * swap_set_layer and swap_end with the framing arg[3:0], the iBoot IOVA with format code w30r = 9).
 * Returns bits 3..5 swap_begin / set_layer / swap_end replied with retcode 0, bit 6 lost, bit 7
 * crashed, bit 31 refused.
 */
static u64 step_swap_back(u64 arg)
{
    u32 fr = arg & 0xf;
    struct swres b = {{-2, -2, -2}};
    u32 lines0 = syslog_lines;

    if (fr < FR_B || fr > FR_C) {
        P("step 10: framing %u is not a candidate (1 B, 2 A, 3 C), refused\n", fr);
        return 1u << 31;
    }
    P("step 10: swap back to the boot surface at iova 0x%lx, format code %u (w30r), stride %u, "
      "no-body framing %s\n",
      surf.boot_iova, IB_FMT_W30R, SURF_STRIDE, fr_name[fr]);
    if (!surf.mapped || !ib_ready()) {
        P("refused: surface mapped %u, AFK started %u bad %u disp0 ch %d, buffers %u, lost %u, "
          "crashed %u\n",
          surf.mapped, e23.started, e23.bad, e23.disp0_ch, e23.txb.dva && e23.rxb.dva, e23.lost,
          crashed);
        return 1u << 31;
    }
    nb_fr = fr;
    watch_a2i = true;
    bool bok = live("before the swap back", false) && swap_seq("to-boot", surf.boot_iova, IB_FMT_W30R, &b);
    swres_line("to-boot", &b);
    if (bok) {
        P("t=%lu us swap back accepted: the panel should show OpenBoot's screen again\n", now_us());
        pump(2000, crash_seen);
        live("after the swap back", false);
    }
    tr_flush();
    watch_a2i = false;
    dart_regs("dart-dcp", dcp_dart_base, "after the swap back");
    dart_regs("dart-disp0", surf.disp_base, "after the swap back");
    P("step 10 end: to-boot %d/%d/%d id %u; lost %u crashed %u; syslog lines +%u\n", b.ok[0], b.ok[1],
      b.ok[2], b.id, e23.lost, crashed, syslog_lines - lines0);
    state_line("step 10 end");
    dump_asc("step10 end");
    return (b.ok[0] == 1 ? 8 : 0) | (b.ok[1] == 1 ? 0x10 : 0) | (b.ok[2] == 1 ? 0x20 : 0) |
           (e23.lost ? 0x40 : 0) | (crashed ? 0x80 : 0);
}

static u64 step_dartwalk(u64 arg)
{
    P("step 4: dartwalk (read only)\n");
    if (dcp_sid == ~0u)
        dcp_sid = mapper_sid();
    P("video: base 0x%lx stride 0x%lx %lux%lu depth 0x%lx\n", cur_boot_args.video.base,
      cur_boot_args.video.stride, cur_boot_args.video.width, cur_boot_args.video.height,
      cur_boot_args.video.depth);
    u64 dcp = dump_dart("dart-dcp", DCP_DART_PATH, 0, dcp_sid, false);
    u64 disp = dump_dart("dart-disp0", DISP_DART_PATH, 0, 0, false);
    if (disp == ~0ul && (arg & 1))
        disp = dump_dart("dart-disp0-inst1", DISP_DART_PATH, 1, 0, false);
    P("step 4: boot fb iova dart-dcp sid %u %s0x%lx, dart-disp0 sid 0 %s0x%lx\n", dcp_sid,
      dcp == ~0ul ? "(none) " : "", dcp == ~0ul ? 0 : dcp, disp == ~0ul ? "(none) " : "",
      disp == ~0ul ? 0 : disp);
    return (dcp != ~0ul ? 1 : 0) | (disp != ~0ul ? 2 : 0) | (dcp != ~0ul && dcp == disp ? 4 : 0);
}

__attribute__((used, retain)) u64 dcp_probe(u64 step, u64 arg)
{
    if (!t0)
        t0 = get_ticks();
    P("t=%lu us call step %lu arg 0x%lx\n", now_us(), step, arg);
    switch (step) {
        case 0:
            step_dump();
            return 0;
        case 1:
            return step_handshake(arg);
        case 2:
            return step_post(arg ? arg : 3000);
        case 3:
            return step_start_ep(arg);
        case 4:
            return step_dartwalk(arg);
        case 5:
            return step_afk(arg);
        case 6:
            return step_surf();
        case 7:
            return step_swap(arg);
        case 8:
            return step_power(arg);
        case 9:
            return step_swap_to(arg);
        case 10:
            return step_swap_back(arg);
    }
    return ~0ul;
}
