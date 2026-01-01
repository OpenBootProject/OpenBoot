/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "dbg/dbg_prepare.h"
#include "adt.h"
#include "dbg/dbg_config.h"
#include "dbg/dbg_core.h"
#include "dbg/dbg_dart.h"
#ifdef MON_DOCKCHANNEL
#include "dockchannel_uart.h"
#endif
#include "dbg/dbg_hw.h"
#include "dbg/dbg_mode.h"
#include "dbg/dbg_park.h"
#include "dbg/dbg_region.h"
#include "dbg/dbg_rsp.h"
#include "dbg/dbg_util.h"
#include "dbg_hold.h"
#include "el2_diag.h"
#include "heap_holes.h"
#include "heapblock.h"
#include "lifeline.h"
#include "log_verbose.h"
#include "memory.h"
#include "sideload_main.h"
#include "ui.h"
#include "smp.h"
#include "string.h"
#include "usb.h"
#include "utils.h"
#include "wdt.h"
#include "xnuboot.h"

extern const char *const openboot_version;
extern u8 _vectors_start[];

bool dbg_region_accepted;

/* Why dbg_prepare failed, for the screen (dbg_prepare_show_failure): the reason, the status of the debug core's PMGR word before the start and after it, and what the start returned */
char dbg_prepare_why[160];
static u64 g_st_before, g_st_after, g_rvbar;
static int g_start1 = -9; /* -9 not tried; 1 the core came up, 0 it did not */
#define WHY(...) dbg_snprintf(dbg_prepare_why, sizeof dbg_prepare_why, __VA_ARGS__)

struct range {
    const char *name;
    u64 base, size;
};

/* DC-6: the region must not overlap anything that is live at boot. */
static bool region_free(const struct range *used, int n, const char *outcome)
{
    for (int i = 0; i < n; i++) {
        if (dbg_ranges_overlap(DBG_REGION_BASE, DBG_REGION_SIZE, used[i].base, used[i].size)) {
            printf("dbgcore: region 0x%llx+0x%llx overlaps the %s (0x%lx+0x%lx), %s\n",
                   DBG_REGION_BASE, DBG_REGION_SIZE, used[i].name, used[i].base, used[i].size,
                   outcome);
            WHY("the DBG region 0x%lx+0x%lx overlaps the %s 0x%lx+0x%lx", (u64)DBG_REGION_BASE, (u64)DBG_REGION_SIZE, used[i].name, used[i].base, used[i].size);
            return false;
        }
    }
    return true;
}

static void fill_cfg(struct dbg_cfg *c, int cpu, u64 mpidr, u64 heap_base, u64 heap_size)
{
    const struct boot_video *v = &cur_boot_args.video;
    u32 id_len = dbg_strlen(openboot_version);

    c->dbg_cpu = cpu;
    c->debug_port = dbg_cfgpage_default.debug_port;
    c->iova_base = dbg_cfgpage_default.iova_base;
    c->dbg_mpidr = mpidr;
    /* the DRAM span mmu_add_default_mappings maps, less our own carveout */
    dbg_dram_set(c, ram_base, cur_boot_args.mem_size + cur_boot_args.phys_base);
    c->chip_id = chip_id;
    c->fb_base = v->base;
    c->fb_stride = v->stride;
    c->fb_width = v->width;
    c->fb_height = v->height;
    c->fb_depth = v->depth;
    c->image_base = (u64)_base;
    c->image_size = _end - _base;
    c->heap_base = heap_base;
    c->heap_size = heap_size;
    c->lifeline_base = LIFELINE_LOG_BASE;
    c->el2diag_base = (u64)el2_diag_addr();
    c->boot_cpu = boot_cpu_idx;
    c->dark = hold_verdict == HOLD_DARK; /* no host at power-on: the debug core never lights the port */
#if !DBG_GADGET
    c->native_only = true; /* DBG_GADGET=0: no gadget in this image, whatever the previous one left (dbg_core.c runtime_init) */
#elif defined(NATIVE_KIS)
    c->native_only = sideload_native_inherited(); /* the previous image left the port native: no usb-drd0 PHY, gadget DART or dwc3 access (dbg_core.c runtime_init) */
#endif
    for (u32 i = 0; i < ARRAY_SIZE(c->cpu_mpidr); i++) {
        if (smp_cpu_valid(i)) {
            c->cpu_mpidr[i] = smp_cpu_mpidr(i);
            c->ncpus = i + 1;
        }
    }
    struct wdt_banks w;
    u32 wdt_version, wdt_irq;
    /* all or nothing: the debug core checks the WDT only with every bank set (DC-17) */
    if (!wdt_get_banks(&w, &wdt_version, &wdt_irq)) {
        c->wdt_bank0 = w.bank0;
        c->wdt_bank2 = w.bank2;
        c->wdt_bank3 = w.bank3;
        c->wdt_version = wdt_version;
        c->wdt_irq = wdt_irq;
    }
    memcpy(c->build_id, openboot_version, min(id_len, sizeof c->build_id - 1));
    c->boot_args_len = min(sizeof(struct boot_args), sizeof c->boot_args);
    memcpy(c->boot_args, (void *)boot_args_addr, c->boot_args_len);
}

#if DBG_GADGET
int dbg_usb_prepare(struct dbg_cfg *cfg)
{
    struct usb_drd_regs regs;

    /* K10: the generic sequence of usb.c, as it is */
    if (usb_phy_bringup(cfg->debug_port) < 0 || usb_drd_get_regs(cfg->debug_port, &regs) < 0) {
        printf("dbg: USB%u power/PHY failed\n", cfg->debug_port);
        return -1;
    }
    cfg->drd_base = regs.drd_regs;
    cfg->pipehandler_base = regs.drd_regs_unk3;
    cfg->atc_base = regs.atc;
    return 0;
}

/* The DART instance usb.c has always programmed for the USB DART: reg[1] of dart-usbN
 * (7a8613b:usb.c:84-104, as m1n1's usb_dart_init). K11 */
#define USB_DART_REG 1
#define DART_PAGE    SZ_16K

/* dart.c's dart_params, the register half: t6000 shares t8020's */
struct dart_regs {
    u32 sid_count, ttbr_count;
    u64 tcr_off, tcr_on, ttbr_off, ttbr_valid, ttbr_addr, ttbr_shift;
};

static const struct dart_regs regs_t8020 = {
    .sid_count = 32,
    .tcr_off = 0x100,
    .tcr_on = BIT(7),
    .ttbr_off = 0x200,
    .ttbr_valid = BIT(31),
    .ttbr_addr = GENMASK(30, 0),
    .ttbr_shift = 12,
    .ttbr_count = 4,
};

static const struct dart_regs regs_t8110 = {
    .sid_count = 256,
    .tcr_off = 0x1000,
    .tcr_on = BIT(0),
    .ttbr_off = 0x1400,
    .ttbr_valid = BIT(0),
    .ttbr_addr = GENMASK(29, 2),
    .ttbr_shift = 14,
    .ttbr_count = 1,
};

#define T8020_CONFIG          0x60
#define T8020_CONFIG_LOCK     BIT(15)
#define T8020_STREAM_COMMAND  0x20
#define T8020_STREAM_SELECT   0x34
#define T8020_ENABLED_STREAMS 0xfc
#define T8020_INVALIDATE      BIT(20)
#define T8020_CMD_BUSY        BIT(2)
#define T8110_PROTECT         0x200
#define T8110_PROTECT_LOCK    BIT(0)
#define T8110_TLB_CMD         0x80
#define T8110_TLB_CMD_BUSY    BIT(31)
#define T8110_TLB_FLUSH_SID   (1UL << 8)
#define T8110_ENABLE_STREAMS  0xc00

static bool dart_locked(u64 base, bool t8110)
{
    return t8110 ? read32(base + T8110_PROTECT) & T8110_PROTECT_LOCK
                 : read32(base + T8020_CONFIG) & T8020_CONFIG_LOCK;
}

/* dart_t8020_tlb_invalidate and dart_t8110_tlb_invalidate, for one stream. 0 or -1 on a timeout. */
static int dart_flush_sid(u64 base, u32 sid, bool t8110)
{
    if (t8110) {
        write32(base + T8110_TLB_CMD, T8110_TLB_FLUSH_SID | sid);
        return poll32(base + T8110_TLB_CMD, T8110_TLB_CMD_BUSY, 0, 100) ? -1 : 0;
    }
    write32(base + T8020_STREAM_SELECT, BIT(sid));
    dma_wmb();
    write32(base + T8020_STREAM_COMMAND, T8020_INVALIDATE);
    return poll32(base + T8020_STREAM_COMMAND, T8020_CMD_BUSY, 0, 100) ? -1 : 0;
}

/* K11: a DART EL2 cannot program ignores the write, which would only show as silent no-DMA */
static bool dart_reg_holds(const char *name, u64 addr, u32 wrote)
{
    u32 got = read32(addr);

    if (got == wrote)
        return true;
    printf("dbg: DART %s at 0x%lx wrote 0x%x read 0x%x (K11)\n", name, addr, wrote, got);
    return false;
}

/* dart_init without the heap: stream enable, TTBR 0 at the static L1 (the other TTBRs invalid), TCR
 * translating, TTBR 0 and TCR read back, TLB flushed. */
static int dart_program(u64 base, u32 sid, enum dart_type_t type, u64 l1_pa)
{
    bool t8110 = type == DART_T8110;
    const struct dart_regs *r = t8110 ? &regs_t8110 : &regs_t8020;
    u64 ttbr_reg = base + r->ttbr_off + 4 * r->ttbr_count * sid;
    u64 tcr_reg = base + r->tcr_off + 4 * sid;
    u32 ttbr = r->ttbr_valid | FIELD_PREP(r->ttbr_addr, l1_pa >> r->ttbr_shift);

    if (sid >= r->sid_count) {
        printf("dbg: DART stream %u out of range\n", sid);
        return -1;
    }
    /* K11: whether EL2 may program TTBR/TCR is open. Assumed so unless the DART says it is locked */
    if (dart_locked(base, t8110)) {
        printf("dbg: DART at 0x%lx is locked (K11)\n", base);
        return -1;
    }
    if (t8110)
        write32(base + T8110_ENABLE_STREAMS + 4 * (sid >> 5), BIT(sid & 0x1f));
    else
        set32(base + T8020_ENABLED_STREAMS, BIT(sid & 0x1f));
    for (u32 i = 0; i < r->ttbr_count; i++)
        write32(ttbr_reg + 4 * i, i ? 0 : ttbr);
    write32(tcr_reg, r->tcr_on);
    if (!dart_reg_holds("TTBR", ttbr_reg, ttbr) || !dart_reg_holds("TCR", tcr_reg, r->tcr_on))
        return -1;
    if (dart_flush_sid(base, sid, t8110)) {
        printf("dbg: DART TLB flush timed out\n");
        return -1;
    }
    return 0;
}

/* The types dart_init_adt knows, by the same ADT tests. */
static int dart_adt_type(int node, enum dart_type_t *type)
{
    if (adt_is_compatible(adt, node, "dart,t8020"))
        *type = DART_T8020;
    else if (adt_is_compatible(adt, node, "dart,t6000"))
        *type = DART_T6000;
    else if (adt_is_compatible(adt, node, "dart,t8110"))
        *type = DART_T8110;
    else
        return -1;
    return 0;
}

int dbg_dart_setup(struct dbg_cfg *cfg)
{
    u32 port = cfg->debug_port, sid;
    char path[sizeof(FMT_DART_MAPPER_PATH)];
    int dart_path[8], node, mapper;
    enum dart_type_t type;
    u64 base;

    dbg_snprintf(path, sizeof path, FMT_DART_MAPPER_PATH, port, port);
    mapper = adt_path_offset(adt, path);
    if (mapper < 0 || ADT_GETPROP(adt, mapper, "reg", &sid) < 0) {
        printf("dbg: no DART stream in %s\n", path);
        return -1;
    }
    dbg_snprintf(path, sizeof path, FMT_DART_PATH, port);
    node = adt_path_offset_trace(adt, path, dart_path);
    if (node < 0 || adt_get_reg(adt, dart_path, "reg", USB_DART_REG, &base, NULL) < 0) {
        printf("dbg: no DART registers in %s\n", path);
        return -1;
    }
    if (dart_adt_type(node, &type)) {
        printf("dbg: unsupported DART (K11)\n");
        return -1;
    }

    u64 l1_pa = DBG_REGION_BASE + DBG_DART_OFF, l2_pa = l1_pa + DART_PAGE;
    u64 pa = DBG_REGION_BASE + DBG_DMA_OFF, last = DBG_DMA_SIZE - DART_PAGE;

    /* one L2 table maps 32 MiB */
    if ((cfg->iova_base & (DART_PAGE - 1)) ||
        cfg->iova_base >> 25 != (cfg->iova_base + DBG_DMA_SIZE - 1) >> 25) {
        printf("dbg: DMA window at IOVA 0x%lx is not 16 KiB aligned or crosses a 32 MiB span\n",
               cfg->iova_base);
        return -1;
    }
    dbg_dart_build((u64 *)l1_pa, (u64 *)l2_pa, l2_pa, cfg->iova_base, pa, DBG_DMA_SIZE, type);
    /* a DART whose PTE cannot hold the region's address would map something else */
    if (dbg_dart_translate((u64 *)l1_pa, (u64 *)l2_pa, l2_pa, cfg->iova_base + last, type) !=
        pa + last) {
        printf("dbg: this DART type cannot address the DBG region\n");
        return -1;
    }
    dc_civac_range((void *)l1_pa, 2 * DART_PAGE);
    sysop("dsb sy");
    if (dart_program(base, sid, type, l1_pa))
        return -1;
    cfg->dart_base = base;
    cfg->dart_sid = sid;
    cfg->dart_type = type;
    printf("dbg: usb%u DART 0x%lx stream %u type %d, window 0x%lx\n", port, base, sid, type,
           cfg->iova_base);
    return 0;
}
#endif

static bool wait_started(volatile struct dbg_mbox *mb)
{
    u64 timeout = timeout_calculate(500 * 1000); /* a cold core of a large cluster, powered from a chainloaded environment, was seen to need more than 100 ms to be judged */

    while (!timeout_expired(timeout)) {
        sysop("dmb ld");
        if (mb->dbg_state == DBG_STATE_STARTED || mb->dbg_state == DBG_STATE_RUNNING)
            return true;
    }
    return false;
}

static int dbg_start_core(volatile struct dbg_mbox *mb, int cpu, u64 mpidr);

int dbg_prepare(void)
{
    if (dbg_mode == DBG_MODE_OFF)
        return 0;

    int cpu = smp_dbg_cpu();
    /* A DARK boot gave the core back to the guest (smp_release_dbg): the verdict is the answer, nothing is wrong. The region and the mailbox are
     * still set up below (the handoff keeps EL2's ranges), with no core to name: dbg_cpu -1, no MPIDR. */
    bool released = cpu < 0 && smp_released_dbg() >= 0 && hold_debug_core_action(hold_verdict) == DBG_CORE_NOT_STARTED;

    if (cpu < 0 && !released) {
        printf("dbgcore: no CPU reserved, not started\n");
        WHY("no CPU is reserved for the debug core (smp_dbg_cpu < 0)");
        return -1;
    }

    u64 heap_base = cur_boot_args.top_of_kernel_data;
    u64 heap_size = (u64)heapblock_alloc(0) - heap_base;
    const struct range used[] = {
        {"image", (u64)_base, _end - _base},
        {"ADT", (u64)adt, cur_boot_args.devtree_size},
        {"boot_args", boot_args_addr, sizeof(struct boot_args)},
        {"framebuffer", cur_boot_args.video.base,
         cur_boot_args.video.stride * cur_boot_args.video.height},
    };
    if (!region_free(used, ARRAY_SIZE(used), "not started"))
        return -1;
    /* the heap skips the DBG region (heap_holes.h), so only the part of [base, end) outside the holes is live heap */
    if (heap_holes_overlaps(heap_base, heap_base + heap_size, DBG_REGION_BASE, DBG_REGION_SIZE)) {
        printf("dbgcore: region 0x%llx+0x%llx overlaps the heap (0x%lx+0x%lx), not started\n", DBG_REGION_BASE, DBG_REGION_SIZE, heap_base, heap_size);
        WHY("the DBG region overlaps the heap 0x%lx+0x%lx", heap_base, heap_size);
        return -1;
    }

    void *region = (void *)DBG_REGION_BASE;
    volatile struct dbg_mbox *mb = dbg_mbox();
    struct dbg_ring *trace = dbg_trace_ring();
    u64 mpidr = cpu >= 0 ? smp_cpu_mpidr(cpu) : 0;

    /* Not the park page (dbg_park.h): a core the previous image parked is still executing there */
    memset(region, 0, DBG_REGION_CLEAR_SIZE);
    dbg_region_accepted = true;
    memcpy(region + DBG_CFG_OFF, &dbg_cfgpage_default, sizeof dbg_cfgpage_default);
    trace->size = DBG_TRACE_SIZE;
    trace->data = region + DBG_TRACE_OFF;
    mb->magic = DBG_MBOX_MAGIC;
    mb->version = DBG_MBOX_VERSION;
#ifdef CPUPERF_GTS_AUTO
    mb->gts_enable = 1; /* the G-TS sweep (cpuperf_gts_host.c, the EL2 service core) starts at boot; without it `cpuperf gts on` starts it */
#endif
    fill_cfg((struct dbg_cfg *)&mb->cfg, cpu, mpidr, heap_base, heap_size);
    sideload_window_get((u64 *)&mb->sl_base, (u64 *)&mb->sl_size); /* the debug core's TADFU target reads them in dbg_runtime_init */
    mb->sl_vstate = mb->sl_size ? DBG_SLV_ASK : DBG_SLV_NONE;       /* and proves every page of the block writable before it advertises it (sideload_window_verify waits for that) */
    { /* `info` shows the hold's verdict record */
        const char *hl = dbg_hold_summary();
        size_t hn = 0;

        while (hl[hn] && hn < sizeof mb->hold_line - 1)
            hn++;
        memcpy((char *)mb->hold_line, hl, hn);
        mb->hold_line[hn] = 0;
        hl = dbg_hold_log();
        hn = 0;
        while (hl[hn] && hn < sizeof mb->hold_log - 1)
            hn++;
        memcpy((char *)mb->hold_log, hl, hn);
        mb->hold_log[hn] = 0;
    }
    mb->log_verbose = (u64)(uintptr_t)&log_verbose_mask; /* `log verbose` switches the console traces through it */
#ifdef MON_DOCKCHANNEL
    /* the monitor on the dockchannel FIFO: the node's base (0: none) for the debug core, the console's lock from here on. Before the DARK return below: a boot with no debug core still has the
     * FIFO (the tick console relay of the all-cores plan writes it after a late debugusb, TX only), so the base and the lock are set for it too. */
    mb->dockch_base = dockchannel_uart_debug_base();
    dockchannel_uart_set_lock(&mb->dockch_lock);
#endif
#ifndef DBG_INLINE
    /* Nobody listens (hold verdict DARK): the core is left in its reset state. A started core never returns to the park loop, so this is the
     * only point where the choice is free. No USB, no DART, no start flag, no wait; the mailbox stays as the main core filled it, dbg_state NONE. */
    if (hold_debug_core_action(hold_verdict) == DBG_CORE_NOT_STARTED) {
        dc_civac_range(region, DBG_REGION_SIZE);
        sysop("dsb sy");
        if (released)
            printf("dbgcore: no debug core this boot (hold verdict dark), cpu%d goes to the guest\n", smp_released_dbg());
        else
            printf("dbgcore: hold verdict dark, cpu%d not started\n", cpu);
        return DBG_PREPARE_DARK;
    }
#endif
    return dbg_start_core(mb, cpu, mpidr);
}

/* The start of the debug core, after the mailbox, the config page and the DARK decision: shared by dbg_prepare (the boot-time hold) and dbg_prepare_late (a dark boot's
 * core, started on demand). Everything in it was the tail of dbg_prepare; the order is unchanged. */
static int dbg_start_core(volatile struct dbg_mbox *mb, int cpu, u64 mpidr)
{
    void *region = (void *)DBG_REGION_BASE;

    mmu_exec_pool((u64 *)&mb->exec_pool, (u64 *)&mb->exec_pool_size);
#if DBG_GADGET
    bool gadget = true;
#ifdef NATIVE_KIS
    gadget = !mb->cfg.native_only;
    if (!gadget)
        printf("dbgcore: native KIS inherited, the usb-drd0 PHY, the gadget DART and dwc3 are left alone\n");
#endif
    int usb_rc = gadget ? dbg_usb_prepare((struct dbg_cfg *)&mb->cfg) : 0, dart_rc = !gadget ? 0 : usb_rc ? -99 : dbg_dart_setup((struct dbg_cfg *)&mb->cfg);
#else
    int usb_rc = 0, dart_rc = 0; /* DBG_GADGET=0: the native port needs no usb-drd0 PHY, gadget DART or dwc3 */
#endif

    if (usb_rc || dart_rc) {
        printf("dbgcore: USB%u not prepared, not started\n", mb->cfg.debug_port);
        WHY("USB%u not prepared: dbg_usb_prepare %d, dbg_dart_setup %d (-99: not run)", mb->cfg.debug_port, usb_rc, dart_rc);
        return -1;
    }
#ifdef DBG_INLINE
    /* DC-2: no core start and no hand-over, main_loop polls the runtime */
    dbg_runtime_init(dbg_now());
    mb->dbg_state = DBG_STATE_STARTED;
    printf("dbg: inline mode (no lifeline)\n");
    return 0;
#endif
    dbg_spin_flag = smp_spin_flag_ptr(cpu);
    dbg_mmu_ready = smp_mmu_ready_ptr(cpu);
    /* the debug core reads the cfg and runs on its stack with the MMU off at first */
    dc_civac_range(region, DBG_REGION_SIZE);
    dbg_core_mpidr = mpidr;
    dc_civac_range(&dbg_core_mpidr, sizeof dbg_core_mpidr);
    dc_civac_range(&dbg_spin_flag, sizeof dbg_spin_flag);
    dc_civac_range(&dbg_mmu_ready, sizeof dbg_mmu_ready);
    sysop("dsb sy");

    /* After a sideload (sideload_rec.h) the core is the previous image's debug core, parked in its slot (dbg_park.h): it starts from there, the same core, no PMGR
     * start. A core the previous image stopped (a record that predates parking) does not start by any means but a power cycle: say so, do not try. The status
     * is for the console and the screen only. */
    char reason[160];
    int how = sideload_debug_core_start(cpu, reason, sizeof reason);

    g_st_before = smp_reserved_status(cpu);
    g_rvbar = smp_reserved_rvbar(cpu);
    printf("dbgcore: cpu%d PMGR status 0x%lx before the start\n", cpu, g_st_before);
    /* iBoot's reset vector for the core, locked (bit 0): a cold start enters there, not at this image's vectors. A kernel-collection install points it at the KC's
     * __TEXT_EXEC page; a different value is the first thing to read when the core powers on and never reaches the vector (probe 0). */
    printf("dbgcore: cpu%d RVBAR 0x%lx (lock %lu), this image's vectors 0x%lx%s\n", cpu, g_rvbar & 0x0000fffffffff000UL, g_rvbar & 1, (u64)_vectors_start,
           (g_rvbar & 0x0000fffffffff000UL) == (u64)_vectors_start ? "" : how > 0 ? " (differs; the park start does not use it)" : " (DIFFERS: a cold start does not enter this image)");
    if (how < 0) {
        printf("dbgcore: not started: %s\n", reason);
        WHY("%s", reason);
        return -1;
    }
    if (how > 0)
        printf("dbgcore: cpu%d parked by the previous image: starting it from slot 0x%lx (go word to 0x%lx)\n", cpu, dbg_park_slot(cpu) + DBG_PARK_GO_OFF,
               (u64)_vectors_start);
    smp_start_reserved(cpu);
    g_start1 = wait_started(mb);
    g_st_after = smp_reserved_status(cpu);
    if (g_start1) {
        printf("dbgcore: started (cpu%d mpidr 0x%lx)\n", cpu, mpidr);
        return 0;
    }
    /* R1: 0 = the core never reached the reset vector (index as start.S computes it). Our cached copy of the probe table is dropped first (smp_image_to_poc did it before the
     * start, and the other core wrote the word since); the spin flag, the mailbox state and the status a quarter of a second later say how far it got. */
    dc_civac_range((void *)smp_probe_mbox, sizeof smp_probe_mbox);
    sysop("dsb sy");
    u64 probe = smp_probe_mbox[(mpidr & 0xf) | (((mpidr >> 8) & 3) << 4)];
    printf("dbgcore: start failed (cpu%d, probe 0x%lx)\n", cpu, probe);
    udelay(250 * 1000);
    dc_civac_range((void *)smp_probe_mbox, sizeof smp_probe_mbox);
    sysop("dsb sy");
    printf("dbgcore: start failed: 250 ms later probe 0x%lx, spin flag %u, dbg_state %u, PMGR status 0x%lx\n", smp_probe_mbox[(mpidr & 0xf) | (((mpidr >> 8) & 3) << 4)],
           dbg_spin_flag ? *dbg_spin_flag : 0xffffffffu, mb->dbg_state, smp_reserved_status(cpu));
    WHY("cpu%d did not start (reset-vector probe 0x%lx: 0 = it never reached the vector; RVBAR 0x%lx, vectors 0x%lx)", cpu, probe, g_rvbar, (u64)_vectors_start);
    return -1;
}

int dbg_prepare_late(void)
{
    volatile struct dbg_mbox *mb = dbg_mbox();
    struct dbg_cfg *c;
    u64 mpidr, heap_base, heap_size;
    int cpu;

    if (!dbg_region_accepted) {
        printf("dbgcore: late start refused: no DBG region\n");
        WHY("late start: no DBG region (dbg_prepare did not accept it)");
        return -1;
    }
    if (dbg_mbox_core_up(mb))
        return 0; /* a core is running: nothing to start (the on-demand glue does not get here) */
    cpu = smp_reclaim_dbg();
    if (cpu < 0) {
        printf("dbgcore: late start refused: no debug core is in its reset state (started, parked or none)\n");
        WHY("late start: no debug core in its reset state (started, parked or none)");
        return -1;
    }
    /* The verdict first: sideload_window_init takes the window only for a debug hold, and the boot policy, the launch and the failure path read it from here on. */
    hold_verdict = HOLD_DEBUG;
    sideload_window_init();
    mpidr = smp_cpu_mpidr(cpu);
    heap_base = cur_boot_args.top_of_kernel_data;
    heap_size = (u64)heapblock_alloc(0) - heap_base;
    if (heap_holes_overlaps(heap_base, heap_base + heap_size, DBG_REGION_BASE, DBG_REGION_SIZE)) {
        printf("dbgcore: region 0x%llx+0x%llx overlaps the heap (0x%lx+0x%lx), late start refused\n", DBG_REGION_BASE, DBG_REGION_SIZE, heap_base, heap_size);
        WHY("late start: the DBG region overlaps the heap 0x%lx+0x%lx", heap_base, heap_size);
        return -1;
    }
    /* What dbg_prepare's fill_cfg wrote for a boot with no core, and the mailbox's window fields; nothing else of the page changes (the core starts from it as it is). */
    c = (struct dbg_cfg *)&mb->cfg;
    c->dbg_cpu = cpu;
    c->dbg_mpidr = mpidr;
    c->dark = false;
    c->heap_base = heap_base;
    c->heap_size = heap_size;
    sideload_window_get((u64 *)&mb->sl_base, (u64 *)&mb->sl_size);
    mb->sl_vstate = mb->sl_size ? DBG_SLV_ASK : DBG_SLV_NONE;
    printf("dbgcore: late start, cpu%d (a debugusb record in a dark boot)\n", cpu);
    return dbg_start_core(mb, cpu, mpidr);
}

/* The failure on the screen and the console (main.c, once the UI is up): the reason, the core's PMGR status before and after the start, what the start returned and what the handover record says. */
void dbg_prepare_show_failure(int rc)
{
    char t[UI_DIAG_LEN], r[UI_DIAG_LEN];
    int cpu = smp_dbg_cpu();

    dbg_snprintf(t, sizeof t, "DEBUG CORE FAILED (dbg_prepare rc %d): %s", rc, dbg_prepare_why[0] ? dbg_prepare_why : "no reason recorded");
    ui_diag_set(0, t);
    printf("%s\n", t);
    dbg_snprintf(t, sizeof t, "cpu%d PMGR status before the start 0x%lx, after it 0x%lx now 0x%lx | start %s | hold verdict %s", cpu, g_st_before,
             g_st_after, cpu >= 0 ? smp_reserved_status(cpu) : 0UL, g_start1 == -9 ? "not tried" : g_start1 ? "ok" : "no start",
             hold_verdict == HOLD_DEBUG ? "debug" : hold_verdict == HOLD_DARK ? "dark" : "held");
    ui_diag_set(1, t);
    printf("%s\n", t);
    sideload_summary(r, sizeof r);
    dbg_snprintf(t, sizeof t, "handover: %s", r);
    ui_diag_set(2, t);
    printf("%s\n", t);
}

void dbg_republish_fb(void)
{
    const struct boot_video *v = &cur_boot_args.video;
    const struct range fb = {"framebuffer", v->base, v->stride * v->height};
    volatile struct dbg_cfg *c = &dbg_mbox()->cfg;

    if (!dbg_region_accepted)
        return;
    /* the debug core skips the blink while fb_base is 0 */
    c->fb_base = 0;
    sysop("dmb sy");
    if (!region_free(&fb, 1, "no FB blink"))
        return;
    c->fb_stride = v->stride;
    c->fb_width = v->width;
    c->fb_height = v->height;
    c->fb_depth = v->depth;
    sysop("dmb sy");
    c->fb_base = v->base;
}
