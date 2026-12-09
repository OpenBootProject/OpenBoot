/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* USBPT=1: see el2_usbpt.h. The forwarder's table, its counters and el2_usbpt_add_level_row are also built by an ANS_NATIVE=1 image without USBPT (the native ANS
 * completion line is a row of the same forwarder); everything that is the USB passthrough's own (the DART table, the holes, the port installs) is USBPT only. */

#include "el2_usbpt.h"
#include "el2_usbpt_kick.h"
#include "adt.h"
#include "dbg/dbg_main.h"
#include "dbg/dbg_mbox.h"
#include "errno.h"
#include "heap_holes.h"
#include "malloc.h"
#include "memory.h"
#include "uefi_launch.h"
#include "usb.h"
#include "utils.h"

struct el2_usbpt_stat el2_usbpt_stat;
struct usbpt_irq_table el2_usbpt_tbl;

static bool g_tbl_init;

/* A level row of the forwarder for a passed device that is no USB port (the native ANS completion line): the table is initialised by whoever adds a row first. */
int el2_usbpt_add_level_row(u32 vector, u32 intid, u8 owner)
{
    const struct usbpt_irq_row *r;

    if (!g_tbl_init) {
        usbpt_irq_init(&el2_usbpt_tbl);
        g_tbl_init = true;
    }
    r = usbpt_irq_by_vector(&el2_usbpt_tbl, vector);
    if (r)
        return r->intid == intid && r->owner == owner ? 0 : -1; /* a second prepare of the same launch */
    return usbpt_irq_add(&el2_usbpt_tbl, vector, intid, USBPT_TRIG_LEVEL, owner, USBPT_PORT_OTHER) < 0 ? -1 : 0;
}

#ifdef USBPT
/* SID 1 of dart-usb<N> reg[1] (apple-dart.c T8110): TCR 0x1000 + 4 * sid, TTBR 0x1400 + 4 * sid, ENABLE_STREAMS 0xc00 (set-only), TLB command 0x80 */
#define USBPT_DART_OFF_TCR 0x1004
#define USBPT_DART_OFF_TTBR 0x1404
#define USBPT_DART_OFF_ENSTREAM 0xc00
#define USBPT_DART_OFF_TLB 0x80
#define DART_ENSTREAM_SID1 BIT(1)
#define DART_TLB_FLUSH_SID1 0x101u /* op FLUSH_SID (1) << 8 | stream 1 */
#define DART_TLB_BUSY BIT(31)
#define USBPT_PORT_MASK 0x6u /* dart-usb1 and dart-usb2 */
#define BLOCK (2ULL << 20)

_Static_assert(USBPT_HOLES_E_OVERLAP == -EL2_OVERLAP, "usbpt_holes.h");

static u8 *g_tbl;
static u64 g_tbl_bytes, g_tbl_used;
static u64 g_win_base, g_win_size;
static u32 g_pass;
static bool g_built;
static u64 g_dart_reg[USBPT_MAX_PORTS][2], g_dart_sz[USBPT_MAX_PORTS][2];

static void dart_w(u64 base, u32 off, u32 val)
{
    write32(base + off, val);
}

static u64 round_up(u64 v, u64 a)
{
    return (v + a - 1) & ~(a - 1);
}

bool el2_usbpt_table_range(u64 *base, u64 *size)
{
    *base = (u64)(uintptr_t)g_tbl;
    *size = g_tbl_bytes;
    return g_tbl != NULL;
}

int el2_usbpt_reserve(u64 win_base, u64 win_size)
{
    struct usbpt_dart_plan p;
    u64 bytes;
    u8 *t;

    if (usbpt_dart_plan(win_base, win_size, NULL, 0, &p))
        return -EL2_OVERLAP;
    bytes = round_up(p.bytes, BLOCK);
    if (g_tbl && g_tbl_bytes >= bytes &&
        el2_s2_pool_fits((u64)(uintptr_t)g_tbl, g_tbl_bytes, win_base, (u64)(uintptr_t)_base, (u64)(_end - _base))) {
        /* g_pass is not touched: a port dropped or a table not built before this re-prepare stays out */
        return 0;
    }
    /* a table a DART TTBR may point to is never freed or replaced */
    if (g_built) {
        printf("usbpt: DART table already installed and does not fit the new window: launch refused\n");
        return -EL2_OVERLAP;
    }
    if (g_tbl) {
        free(g_tbl);
        g_tbl = NULL;
        g_tbl_bytes = 0;
        g_built = false;
    }
    /* dlmalloc panics rather than return NULL and heapblock moves a block past the holes without an error: the address is checked, as the split pool's */
    t = memalign(BLOCK, bytes);
    if (!t || !el2_s2_pool_fits((u64)(uintptr_t)t, bytes, win_base, (u64)(uintptr_t)_base, (u64)(_end - _base)) ||
        heap_holes_skip((uintptr_t)t, bytes, BLOCK) != (uintptr_t)t) {
        printf("usbpt: DART table of %llu bytes at 0x%lx is not usable: launch refused\n", (unsigned long long)bytes,
               (u64)(uintptr_t)t);
        if (t)
            free(t);
        return -ENOMEM;
    }
    g_tbl = t;
    g_tbl_bytes = bytes;
    g_pass = USBPT_PORT_MASK;
    return 0;
}

int el2_usbpt_build(u64 win_base, u64 win_size)
{
    struct usbpt_range owned[USBPT_HOLES_MAX], holes[USBPT_HOLES_MAX];
    struct usbpt_dart_plan p;
    volatile struct dbg_mbox *mb = dbg_main_mbox();
    int n, nh;

    if (g_built)
        return 0;
    n = g_tbl ? el2_owned_ranges(owned, USBPT_HOLES_MAX) : -1;
    nh = n < 0 ? -1 : usbpt_holes_build(owned, (u32)n, win_base, win_size, holes, USBPT_HOLES_MAX);
    if (nh < 0 || usbpt_dart_plan(win_base, win_size, holes, (u32)nh, &p) || p.bytes > g_tbl_bytes ||
        usbpt_dart_build(&p, holes, (u32)nh, g_tbl, g_tbl_bytes, (u64)(uintptr_t)g_tbl)) {
        printf("usbpt: DART table not built (owned %d holes %d)\n", n, nh);
        g_pass = 0;
        return -1;
    }
    g_tbl_used = p.bytes;
    /* the DART walker reads the table from memory: clean and invalidate it to the point of coherency before the first TTBR write */
    dc_civac_range(g_tbl, p.bytes);
    sysop("dsb sy");
    g_win_base = win_base;
    g_win_size = win_size;
    g_built = true;
    el2_usbpt_stat.holes = (u32)nh;
    el2_usbpt_stat.ranges = (u32)n;
    el2_usbpt_stat.l1_pa = (u64)(uintptr_t)g_tbl;
    el2_usbpt_stat.l2_pages = p.l2_count;
    el2_usbpt_stat.hid = USBPT_HID_IDX;
    el2_usbpt_stat.cca = USBPT_CCA_VAL;
    if (mb)
        mb->usbpt_stat = (u64)(uintptr_t)&el2_usbpt_stat; /* write-back memory, the launch cleans it like the other mailbox fields */
    return 0;
}

static bool node_irq(u32 drd, u32 idx, u32 *vec)
{
    char path[24];
    int node;
    u32 len = 0;
    const u8 *p;

    snprintf(path, sizeof(path), FMT_DRD_PATH, drd);
    node = adt_path_offset(adt, path);
    if (node < 0 || !(p = adt_getprop(adt, node, "interrupts", &len)) || len < 4 * (idx + 1))
        return false;
    p += 4 * idx;
    *vec = p[0] | (p[1] << 8) | (p[2] << 16) | ((u32)p[3] << 24);
    return true;
}

static bool node_reg_base(const char *fmt, u32 drd, u32 index, u64 *base, u64 *size)
{
    u64 sz = 0;
    char path[24];
    int trace[8];

    snprintf(path, sizeof(path), fmt, drd);
    return adt_path_offset_trace(adt, path, trace) >= 0 && adt_get_reg(adt, trace, "reg", index, base, &sz) == 0 && (!size || (*size = sz, true));
}

static void dart_restore(u64 d1, u32 tcr, u32 ttbr)
{
    dart_w(d1, USBPT_DART_OFF_TCR, tcr);
    dart_w(d1, USBPT_DART_OFF_TTBR, ttbr);
}

static u32 inst_rd(void *ctx, u32 off)
{
    u64 base = (u64)(uintptr_t)ctx;

    return read32(base + off);
}

/* the offsets reaching here are the four of usbpt_dart_sid_install (TTBR/TCR/ENABLE_STREAMS/TLB command by sid < 16): the pure helper is the only caller */
static void inst_wr(void *ctx, u32 off, u32 val)
{
    u64 base = (u64)(uintptr_t)ctx;

    write32(base + off, val);
}

/* The second instance of the port's DART (reg[0]): the xHCI's DMA is not all on SID 1 of reg[1]. The Gate drd2 HSE (boot r6) left a fault record on
 * reg[0] with the guest IOVA 0x10b661d5000 (a device-context page) while reg[1] had none; reg[0] had no table. Streams 0 (Linux t8103: dart_0 sid 0)
 * and 1 (the ADT mapper) get the same identity table; one that already has a table or is enabled is never modified: the port is refused. */
static bool install_instance0(u64 d0, u64 table)
{
    static const u32 sids[] = {0, 1};
    u32 en;

    /* both streams are looked at before either is written: a refusal leaves reg[0] as it was */
    for (u32 i = 0; i < 2; i++) {
        if (!usbpt_dart_sid_free(inst_rd, (void *)(uintptr_t)d0, sids[i])) {
            printf("usbpt: dart reg[0] %llx sid %u already holds a table or is enabled: port refused\n", (unsigned long long)d0, sids[i]);
            return false;
        }
    }
    for (u32 i = 0; i < 2; i++) {
        if (usbpt_dart_sid_install(inst_rd, inst_wr, (void *)(uintptr_t)d0, sids[i], table)) {
            printf("usbpt: dart reg[0] %llx sid %u already holds a table or is enabled: port refused\n", (unsigned long long)d0, sids[i]);
            return false;
        }
        if (poll32(d0 + USBPT_DART_OFF_TLBCMD, DART_TLB_BUSY, 0, USBPT_DART_FLUSH_US) ||
            !usbpt_dart_sid_ok(inst_rd, (void *)(uintptr_t)d0, sids[i], table)) {
            printf("usbpt: dart reg[0] %llx sid %u did not take the table: port refused\n", (unsigned long long)d0, sids[i]);
            return false;
        }
    }
    en = read32(d0 + USBPT_DART_OFF_ENSTREAM_BASE);
    if ((en & 3u) != 3u)
        printf("usbpt: dart reg[0] %llx ENABLE_STREAMS reads 0x%x, expected bits 0 and 1 set\n", (unsigned long long)d0, en);
    return true;
}

int el2_usbpt_install(u32 drd)
{
    u64 d0, d1, xhci, s0, s1;
    u32 vec, old_tcr, old_ttbr, ttbr, tcr;

    if (drd >= USBPT_MAX_PORTS || !(g_pass & BIT(drd)))
        return -1;
    if (!g_built || !node_irq(drd, USBPT_XHCI_IRQ_IDX, &vec) || !node_reg_base(FMT_DRD_PATH, drd, 0, &xhci, NULL) ||
        !node_reg_base(FMT_DART_PATH, drd, 0, &d0, &s0) || !node_reg_base(FMT_DART_PATH, drd, 1, &d1, &s1) ||
        !el2_s2_usbpt_dart_private(adt, drd))
        goto drop;
    ttbr = usbpt_dart_ttbr((u64)(uintptr_t)g_tbl);
    old_tcr = read32(d1 + USBPT_DART_OFF_TCR);
    old_ttbr = read32(d1 + USBPT_DART_OFF_TTBR);
    dart_w(d1, USBPT_DART_OFF_TTBR, ttbr);
    dart_w(d1, USBPT_DART_OFF_TCR, USBPT_DART_TCR);
    dart_w(d1, USBPT_DART_OFF_ENSTREAM, DART_ENSTREAM_SID1);
    dart_w(d1, USBPT_DART_OFF_TLB, DART_TLB_FLUSH_SID1);
    if (poll32(d1 + USBPT_DART_OFF_TLB, DART_TLB_BUSY, 0, USBPT_DART_FLUSH_US)) {
        dart_restore(d1, old_tcr, old_ttbr);
        goto drop;
    }
    tcr = read32(d1 + USBPT_DART_OFF_TCR);
    if ((tcr & USBPT_DART_TCR) != USBPT_DART_TCR || read32(d1 + USBPT_DART_OFF_TTBR) != ttbr) {
        dart_restore(d1, old_tcr, old_ttbr);
        goto drop;
    }
    if (!install_instance0(d0, (u64)(uintptr_t)g_tbl)) {
        dart_restore(d1, old_tcr, old_ttbr);
        goto drop;
    }
    if (!g_tbl_init) {
        usbpt_irq_init(&el2_usbpt_tbl);
        g_tbl_init = true;
    }
    if (usbpt_irq_add(&el2_usbpt_tbl, vec, USBPT_INTID_XHCI(drd), USBPT_TRIG_LEVEL, USBPT_OWN_XHCI, (u8)drd) < 0) {
        dart_restore(d1, old_tcr, old_ttbr);
        goto drop;
    }
    el2_usbpt_kick_arm(drd, xhci); /* a port that cannot be armed just gets no kick */
    g_dart_reg[drd][0] = d0;
    g_dart_reg[drd][1] = d1;
    g_dart_sz[drd][0] = s0;
    g_dart_sz[drd][1] = s1;
    el2_usbpt_stat.dart[drd][0] = d0;
    el2_usbpt_stat.dart[drd][1] = d1;
    el2_usbpt_stat.base[drd] = xhci;
    el2_usbpt_stat.intid[drd] = USBPT_INTID_XHCI(drd);
    el2_usbpt_stat.vec[drd] = vec;
    return 0;
drop:
    el2_usbpt_drop(drd);
    return -1;
}

u32 el2_usbpt_ports(void)
{
    return g_pass;
}

void el2_usbpt_drop(u32 drd)
{
    g_pass &= ~BIT(drd);
    if (drd < USBPT_MAX_PORTS)
        el2_usbpt_stat.base[drd] = 0; /* `monitor usbpt` lists the passed ports by their base */
}

bool el2_usbpt_table_built(u64 *pa, u64 *used)
{
    if (!g_built || !g_tbl)
        return false;
    *pa = (u64)(uintptr_t)g_tbl;
    *used = g_tbl_used;
    return true;
}

bool el2_usbpt_unmap_table(struct el2_s2 *s)
{
    return g_tbl && el2_s2_unmap(s, (u64)(uintptr_t)g_tbl, g_tbl_bytes);
}

bool el2_usbpt_is_dart_ipa(u64 ipa)
{
    for (u32 i = 0; i < USBPT_MAX_PORTS; i++)
        for (u32 r = 0; r < 2; r++)
            if (g_dart_reg[i][r] && ipa >= (g_dart_reg[i][r] & ~0xfffULL) &&
                ipa < ((g_dart_reg[i][r] + g_dart_sz[i][r] + 0xfff) & ~0xfffULL))
                return true;
    return false;
}

int el2_usbpt_launch_check(struct el2_s2 *s)
{
    struct usbpt_range owned[USBPT_HOLES_MAX], s2h;
    u32 which = 0;
    int n, rc;

    /* every page of the table and of the passed DARTs' register blocks is unmapped from the guest (it has not run: no stage-2 lock) */
    for (u64 a = (u64)(uintptr_t)g_tbl; a < (u64)(uintptr_t)g_tbl + g_tbl_bytes; a += 0x1000)
        if (el2_s2_ipa_mapped(s, a)) {
            printf("usbpt: launch refused: table page %llx is mapped in stage 2\n", (unsigned long long)a);
            return -EL2_OVERLAP;
        }
    for (u32 i = 0; i < USBPT_MAX_PORTS; i++)
        for (u32 r = 0; r < 2; r++)
            for (u64 a = g_dart_reg[i][r] & ~0xfffULL; g_dart_reg[i][r] && a < g_dart_reg[i][r] + g_dart_sz[i][r]; a += 0x1000)
                if (el2_s2_ipa_mapped(s, a)) {
                    printf("usbpt: launch refused: dart-usb%u reg[%u] is mapped in stage 2\n", i, r);
                    return -EL2_OVERLAP;
                }
    /* the list is made again: it sees the heap growth after the input settle */
    n = el2_owned_ranges(owned, USBPT_HOLES_MAX);
    if (n < 0) {
        printf("usbpt: launch refused: more than %u EL2-owned ranges\n", USBPT_HOLES_MAX);
        return -EL2_OVERLAP;
    }
    s2h.base = (u64)(uintptr_t)g_tbl;
    s2h.size = g_tbl_bytes;
    rc = usbpt_holes_check(g_tbl, g_tbl_used, (u64)(uintptr_t)g_tbl, g_win_base, g_win_size, owned, (u32)n, &s2h, 1, &which);
    if (rc) {
        const struct usbpt_range *r = which < (u32)n ? &owned[which] : &s2h;

        printf("usbpt: launch refused: [%llx, +%llx) is DART-mapped\n", (unsigned long long)r->base, (unsigned long long)r->size);
        return -EL2_OVERLAP;
    }
    return 0;
}

void el2_usbpt_fill_layout(EDK2_HANDOFF_LAYOUT *layout)
{
    layout->Flags |= EDK2_HANDOFF_LAYOUT_USBPT;
    layout->UsbptPorts = g_pass;
    for (u32 i = 0; i < USBPT_MAX_PORTS; i++)
        layout->UsbptIntid[i] = (g_pass & BIT(i)) ? USBPT_INTID_XHCI(i) : 0;
    layout->UsbptCca = USBPT_CCA_VAL;
    layout->UsbptHid = USBPT_HID_IDX;
    layout->UsbptUninit = 0;
}

void el2_usbpt_report(void)
{
    for (u32 i = 0; i < USBPT_MAX_PORTS; i++) {
        if (!(g_pass & BIT(i)))
            continue;
        printf("usbpt: drd%u to the guest: xhci %llx intid %u vec %u dart-reg %llx table %llx bytes %llu l2 %u holes %u ranges %u\n", i,
               (unsigned long long)el2_usbpt_stat.base[i], el2_usbpt_stat.intid[i], el2_usbpt_stat.vec[i],
               (unsigned long long)g_dart_reg[i][1], (unsigned long long)el2_usbpt_stat.l1_pa, (unsigned long long)g_tbl_used,
               el2_usbpt_stat.l2_pages, el2_usbpt_stat.holes, el2_usbpt_stat.ranges);
    }
}

#endif /* USBPT */
