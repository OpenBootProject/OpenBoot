/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * Launch the EDK II firmware descriptor from raw EL2 stage 1.
 *
 * The host (or the boot UI) places OPENBOOT.fd in DRAM, then this code builds
 * the versioned handoff with the live ADT and jumps to the SEC entry with the
 * handoff pointer in x0.  There is no way back: the proxy task and the UI are
 * abandoned with interrupts masked.
 */

#include "types.h"
#include "string.h"
#include "stdbool.h"
#include "edk2_handoff.h"
#include "boot_fail.h"
#include "boot_policy.h"
#include "fd_embed.h"
#include "ob_cmdline.h"
#include "ob_menu.h"
#include "obslot_boot.h"
#include "obslot_boot_hw.h"
#include "ob_settings_write.h"
#include "ob_standalone.h"
#include "adt.h"
#include "devlayout.h"
#ifdef AGX_EXT
#include "agx_reserve.h"
#include "el2_agx_map.h"
#include "tz_map.h"
#endif
#include "dbg/dbg_config.h"
#ifdef TB_SVC_PWR
#include "tbsvc/tbsvc_pwr_el2.h"
#include "tbsvc/tbsvc_hpm_el2.h"
#include "tbsvc/tbsvc_irq_el2.h"
#include "tbsvc/tbsvc_dart_el2.h"
#include "tbsvc/tbsvc_rc_el2.h"
#endif
#ifdef TB_DP_VIDEO
#include "dcpx/dcpx.h"
#endif
#ifdef OB_DCPX
#include "dcpx/dcpx_el2.h"
#endif
#include "cpuperf_hooks.h" /* every image: the NVME_MED S1-dead loop calls cpuperf_park_hook (an empty inline without CPUPERF_GUARD) */
#if defined(SMC_INIT_PROBE)
#include "cpuperf_boot.h"
#include "cpuperf_tick.h" /* CPUPERF_TICK_HOSTED: which runtime host the launch precondition asks for (design.md 26.6) */
#endif
#ifdef CPUPERF_EXT
#include "soc/t6050/cpuperf_t6050.h"
_Static_assert(CPUPERF_HANDOFF_CEIL_IDX == CPUPERF_CEIL_IDX, "handoff CeilingIndex must equal the guard ceiling index (D§5.3.3)");
#endif
#ifdef KD_VUART
#include "el2_kdvuart.h"
#include "kdvuart.h"
#endif
#ifdef SMC_TELEM
#include "el2_smctelem.h"
#include "el2_floor_lease.h"
_Static_assert(SMCT_HANDOFF_WIN_BASE == SMCT_WIN_BASE && SMCT_HANDOFF_WIN_SIZE == SMCT_WIN_SIZE, "handoff SMC telemetry window must equal smc_telem.h");
#endif
#ifdef CPUPERF_CPPC
#include "cppc_model.h"
#include "el2_cppc.h"
_Static_assert(CPPC_HANDOFF_WIN_BASE == CPPC_WIN_BASE && CPPC_HANDOFF_WIN_SIZE == CPPC_WIN_SIZE, "handoff CPPC window must equal cppc_model.h");
_Static_assert(CPPC_HANDOFF_MAX_IDX_M == EL2_CPPC_MAX_IDX_M && CPPC_HANDOFF_MAX_IDX_P == EL2_CPPC_MAX_IDX_P, "handoff Highest states must equal el2_cppc.h");
#endif
#include "dbg/dbg_core.h"
#include "bootmac_ui.h"
#include "dbg/dbg_main.h"
#include "dbg/dbg_mode.h"
#include "dbg/dbg_region.h"
#include "native_kis.h"
#include "hpm_arm.h"
#include "el2_guest.h"
#ifdef CPUSPEED_EXT
#include "cpuspeed_hw.h"
#endif
#include "errno.h"
#include "el2_vcpu.h"
#include "el2_stage2.h"
#include "el2_vxhci.h"
#include "input_status.h"
#include "heap_holes.h"
#include "heapblock.h"
#include "input_core.h"
#include "input_ring.h"
#include "el2_obhid.h"
#include "ui_mtp.h"
#include "lifeline.h"
#include "memory.h"
#include "nvme.h"
#include "nvme_s1.h"
#ifdef NVME_HANDOFF_PROBE
#include "nvme_handoff_probe.h"
#endif
#ifdef NVME_BENCH
#include "nvme_bench.h"
#endif
#ifdef OBMEDIA
#include "el2_obmedia.h"
#endif
#include "el2_nvme_reh.h"
#ifdef USBPT_PROBE
#include "usbpt_probe.h"
#endif
#include "usbpt_dart.h"
#ifdef USBPT
#include "el2_usbpt.h"
#endif
#ifdef NVME_MED
#include "el2_nvme_med.h"
#include "vans_regs.h"
#endif
#ifdef ANS_NATIVE
#include "el2_ans_native.h"
#endif
#include "openboot_usb_handover.h"
#include "psci.h"
#ifdef PMU_RTC
#include "pmu_rtc.h"
#endif
#include "psci_plat.h"
#include "smp.h"
#include "el2_lat.h"
#ifdef TICK_CONSOLE
#include "el2_con_relay.h"
#endif
#include "sideload_main.h"
#include "dbg/dbg_park.h"
#include "smp_cfg.h"
#include "ui.h"
#include "uefi_fd_check.h"
#include "uefi_launch.h"
#include "el2_prof.h"
#include "dbg/dbg_config.h" /* MEMDVFS */
#include "memdvfs.h"
#include "vxhci_regs.h"
#ifdef WLAN_BOOT
#include "el2_guest_cfg.h"
#include "wlan_boot.h"
_Static_assert(WLAN_BOOT_MSI_SPI_BASE == OPENBOOT_WLAN_MSI_SPI_BASE &&
#ifdef TB_SVC_PWR
                   WLAN_BOOT_MSI_SPI_COUNT == OPENBOOT_MSI_FRAME_SPI_COUNT(1) &&
#else
                   WLAN_BOOT_MSI_SPI_COUNT == OPENBOOT_MSI_FRAME_SPI_COUNT(0) &&
#endif
                   WLAN_BOOT_MSI_FRAME_IPA == WLAN_BOOT_ECAM_IPA + OPENBOOT_WLAN_ECAM_SIZE, "the MSI frame the firmware publishes is the one EL2 serves");
#include "wlan_msi.h"
/* the frame travels in the record (MsiSpiCount) and comes back in the firmware hand-over's x3 (wlan_boot_fw refuses a different one) */
_Static_assert(WLAN_MSI_FRAME_TAG == OPENBOOT_WLAN_FW_FRAME_TAG && WLAN_BOOT_MSI_SPI_BASE + WLAN_BOOT_MSI_SPI_COUNT <= OPENBOOT_WLAN_MSI_SPI_END,
               "the hand-over's frame report and the record's frame bound are the firmware's");
#endif
#ifdef DCP_ZC
#include "dcp_zc.h"
#endif
#include "utils.h"
#include "xnuboot.h"

/* EFI memory types and attributes (mirror UefiMultiPhase.h). */
#define EFI_RT_CODE   5U
#define EFI_RT_DATA   6U
#define EFI_MMIO      11U
#define EFI_MEM_XP    0x0000000000004000ULL
#define EFI_MEM_UC    0x0000000000000001ULL
#define EFI_MEM_RT    0x8000000000000000ULL

#define UEFI_UEFIMEM_OFF      0x800000ULL
#define UEFI_UEFIMEM_SIZE     0x2000000ULL
#define UEFI_STACK_OFF        0x1800000ULL
/* The MMU table pool below StackBase is reserved so Windows cannot reuse it as an exception stack. */
#define UEFI_STACK_SIZE       0x40000ULL
#define UEFI_HANDOFF_MAX      0x10000ULL

/* Controllers UEFI gets in debug mode: every USB port but the debug one (spec 11.1 item 2), usb-drd1 and usb-drd2.
 * uefi_launch quiesces each before the jump and drops the ones that fail. */
#define UEFI_USB_SIBLINGS     ((1u << 1) | (1u << 2))

/* The layout the handoff in g_handoff was built from (the last successful uefi_prepare_once). The MTP records are added after the input
 * settle by building the handoff again from it (uefi_add_mtp_records), because TP_LOADED and KBD_READY are the settle's verdicts. */
static EDK2_HANDOFF_LAYOUT g_built_layout;
static bool g_built_layout_ok;

static OPENBOOT_RUNTIME_DESCRIPTOR g_rt[4];
static u8 g_handoff[UEFI_HANDOFF_MAX] __attribute__((aligned(0x1000)));
static u32 g_xhci_ports = UEFI_USB_SIBLINGS;
/* The GOP shadow of the last uefi_prepare, 0 for none. uefi_launch hands it to the debug core. */
static u64 g_fb_shadow;
/* The zero-copy GOP of the last uefi_prepare, 0 for none: the BGRA buffer the DCP scans after the swap, and the DCP
 * pool stage 2 must take from the guest. g_zc is the swap's outcome for the whole boot (make DCP_ZC=1). */
static u64 g_zc_fb, g_zc_pool, g_zc_pool_size;
/* The swap's outcome for the whole boot; never Ran in an image without DCP_ZC. */
static EDK2_ZC_CACHE g_zc;
/* The firmware was entered in this boot (set right before the jump): a failure after it is E3..E5, before it E1, E2, E6. */
static bool g_launched;
#ifdef AGX_GUEST
/* the driver's persistent pool (agx guest, detach / attach): the 256 MiB at the top of the system memory, 0 when the window is too small; AGX_PERSIST_MB=0 at build time leaves it out */
#ifndef AGX_PERSIST_MB
#define AGX_PERSIST_MB 256
#endif
#define AGX_PERSIST_BYTES ((u64)(AGX_PERSIST_MB) << 20)
static u64 g_agx_persist_base, g_agx_persist_size;
#endif

bool uefi_firmware_entered(void)
{
    return g_launched;
}

/* The surface the display scans now (boot_fail.h). Before the launch that is iBoot's framebuffer, or the DCP's zero-copy buffer once the swap ran; from
 * the launch on it is the converted shadow when the debug core converts one. The zero-copy and shadow buffers are BGRA/BGRX 8 bit (alpha set for the DCP),
 * iBoot's is x8r8g8b8 or, at depth 30, x2r10g10b10 (fb.c rgb2pixel). */
bool uefi_fail_surface(struct fail_surface *s)
{
    const struct boot_video *video = &cur_boot_args.video;

    s->width = video->width;
    s->height = video->height;
    if (g_zc.Swapped && g_zc.Buffer) {
        s->base = g_zc.Buffer;
        s->stride = video->width;
    } else if (g_launched && g_fb_shadow) {
        s->base = g_fb_shadow;
        s->stride = video->width;
    } else {
        s->base = video->base;
        s->stride = video->stride / 4;
        s->white = (video->depth & 0xff) == 30 ? 0x3fcff3fcU : 0x00ffffffU;
        s->black = 0;
        return s->base != 0;
    }
    s->white = 0xffffffffU;
    s->black = 0xff000000U;
    return true;
}

/* The buffer's bytes, as the GOP: opaque black, cleaned AND invalidated to PoC. The guest maps it non-cacheable, so a
 * dirty line from EL2's own write-back mapping evicted later would land over Windows' pixels, and a line left valid
 * and clean would go stale the same way. */
static void fb_fill_black(u64 fb, u64 size)
{
    volatile u32 *px = (volatile u32 *)(uintptr_t)fb;

    for (u64 i = 0; i < size / 4; i++)
        px[i] = 0xff000000U;
    dc_civac_range((void *)(uintptr_t)fb, size);
    asm volatile("dsb sy" ::: "memory");
}

#ifdef DCP_ZC
/* edk2_zc_swap's Run: 0 when the panel scans fb. One line apart from dcp_zc's own per-phase ones. A failure at or
 * after swap_begin (fail_step) leaves the panel state uncertain: the fallback still writes the iBoot scanout. */
static int zc_run(u64 fb, u32 width, u32 height, u32 stride)
{
    struct dcpzc_result r;
    int rc;

    /* Black before the panel scans it: from the swap to the launch (seconds) it would show leftover DRAM. The launch
     * fills it again, UEFI may write to it in between. Runs once, edk2_zc_swap caches the call. */
    fb_fill_black(fb, ((u64)stride * height + 0xfff) & ~0xfffULL);
    rc = dcp_zc_run(fb, width, height, stride, &r);

    printf("uefi: zc: dcp_zc_run rc=%d swapped=%d fail_step=%d %llu ms\n", rc, r.swapped, r.fail_step,
           (unsigned long long)r.elapsed_ms);
    /* dcp_zc caches its first result: one made for another buffer (the smoke) is no swap of this one. */
    if (rc == 0 && r.swapped && r.fb_pa != fb)
        printf("uefi: zc: the cached swap is for %llx, not %llx: falling back, no second swap\n",
               (unsigned long long)r.fb_pa, (unsigned long long)fb);
    return edk2_zc_run_status(rc, r.swapped, r.fb_pa, fb);
}
#endif

static bool g_give_dbg;
static bool g_give_lost; /* a give parked the debug core and did not finish: nothing on this boot may launch a guest (the core is parked, cpu17 may be neither the monitor nor a guest core) */

void uefi_set_give_dbg_core(bool on)
{
    g_give_dbg = on;
}

/* A debug core exists (reserved, and started or not): the shadow converter and the guest list's upper bound. */
static bool debug_handoff(void)
{
    return dbg_mode == DBG_MODE_ON && smp_dbg_cpu() >= 0;
}

/* The debug layout: EL2 keeps the DBG region and its own ranges out of the guest's sight and the USB ports can be handed over (USBPT, the obhid records).
 * It does not depend on a debug core: a DARK boot gives the core to the guest (smp_release_dbg) and keeps this layout, with DebugCpuIndex -1 and no MPIDR. */
static bool debug_layout(void)
{
    return dbg_mode == DBG_MODE_ON;
}

/* The shadow needs a debug core that converts it after the jump: one that started, and not the
 * inline build, whose runtime ends with the launch. A give that this launch will perform parks
 * the converter core before the jump: decide as if it were already gone, so this prepare and the
 * second one inside uefi_launch (after the give) build the same GOP/RAM layout (review F3). */
static bool debug_core_converts(void)
{
#ifdef DBG_INLINE
    return false;
#else
    return !g_give_dbg && debug_handoff() && dbg_mbox_core_up(dbg_main_mbox());
#endif
}

/* ID_AA64MMFR2_EL1.FWB: stage 2 can force write-back (the M5 Pro reads 1, docs-src/m5/hardware-results.md sysregs). */
static bool s2_fwb(void)
{
    return (mrs(ID_AA64MMFR2_EL1) >> 40 & 0xf) != 0;
}

static u64 cntpct_el0(void)
{
    u64 v;
    asm volatile("mrs %0, CNTPCT_EL0" : "=r"(v));
    return v;
}

static u64 cntfrq_el0(void)
{
    u64 v;
    asm volatile("mrs %0, CNTFRQ_EL0" : "=r"(v));
    return v;
}

/* Producer wants a 24 MHz fixed-frequency counter value. */
static u64 rtc_counter_24mhz(void)
{
    u64 ticks = cntpct_el0();
    u64 freq = cntfrq_el0();
    if (!freq)
        return 0;
    /* (ticks * 24000000) / freq without overflow: divide first. */
    return (ticks / freq) * 24000000ULL + ((ticks % freq) * 24000000ULL) / freq;
}

#ifdef PMU_RTC
/* PMU_RTC=1: the wall clock for the guest, read once from the PMU before the handoff is built (design-rtc.md). Any failure leaves the
 * handoff as it was without this flag: the firmware keeps its placeholder clock. The result of the latest prepare, printed by uefi_launch. */
static struct pmu_rtc_sample g_rtc_sample;
static int g_rtc_rc = -1;

static void rtc_fill(EDK2_HANDOFF_LAYOUT *layout)
{
    g_rtc_rc = pmu_rtc_read(&g_rtc_sample);
    if (g_rtc_rc)
        return;
    layout->Flags |= EDK2_HANDOFF_LAYOUT_PMU_RTC_VALID | EDK2_HANDOFF_LAYOUT_PMU_RTC_UNIX;
    layout->RtcUpcountTicks = g_rtc_sample.upcount;
    layout->RtcOffsetTicks = g_rtc_sample.offset;
    layout->RtcCounterValue = g_rtc_sample.counter;
}

static void rtc_report(const OPENBOOT_UEFI_HANDOFF *built)
{
    const OPENBOOT_RTC_EXTENSION *rtc = edk2_handoff_rtc(built);

    if (g_rtc_rc)
        printf("uefi: rtc: PMU read failed (%d), firmware keeps its 2020-01-01 placeholder clock\n", g_rtc_rc);
    else if (rtc && (rtc->Flags & OPENBOOT_RTC_EPOCH_VALID))
        printf("uefi: rtc: utc=%llu (unix s) upcount rate %llu Hz shift %u offset %lld cnt24=%llu\n",
               (unsigned long long)rtc->EpochSeconds, (unsigned long long)g_rtc_sample.rate_hz, g_rtc_sample.shift,
               (long long)g_rtc_sample.offset, (unsigned long long)rtc->CounterValue);
    else
        printf("uefi: rtc: PMU read ok but the handoff refused the epoch, firmware keeps its 2020-01-01 placeholder clock\n");
}
#endif

static void rt_init(u64 fd_base, u64 aic_base)
{
    memset(g_rt, 0, sizeof(g_rt));
    g_rt[0].Type = EFI_RT_CODE;
    g_rt[0].PhysicalStart = fd_base;
    g_rt[0].VirtualStart = 0xffff800000000000ULL + fd_base;
    g_rt[0].NumberOfPages = 0x400; /* first 4 MiB of the FD */
    g_rt[0].Attribute = EFI_MEM_RT | EFI_MEM_XP;

    g_rt[1].Type = EFI_RT_DATA;
    g_rt[1].PhysicalStart = fd_base + 0x400000;
    g_rt[1].VirtualStart = 0xffff800000000000ULL + fd_base + 0x400000;
    g_rt[1].NumberOfPages = 0x400; /* second 4 MiB: contiguous, no overlap */
    g_rt[1].Attribute = EFI_MEM_RT;

    g_rt[2].Type = EFI_MMIO;
    g_rt[2].PhysicalStart = aic_base; /* AIC, from the ADT (dl_aic_base) */
    g_rt[2].VirtualStart = 0xffff800000000000ULL + aic_base;
    g_rt[2].NumberOfPages = 1;
    g_rt[2].Attribute = EFI_MEM_RT | EFI_MEM_UC;

    /* The stage-1 log region (read bounce below + ring), identity mapped,
     * write-through: pre-MMU and post-MMU writes must both land, and the
     * ring must stay coherent for the next boot.  Without this region the
     * first DEBUG print after the MMU comes up faults and resets the box. */
    g_rt[3].Type = EFI_MMIO;
    g_rt[3].PhysicalStart = LIFELINE_REGION_BASE;
    g_rt[3].VirtualStart = LIFELINE_REGION_BASE;
    g_rt[3].NumberOfPages = LIFELINE_REGION_SIZE / 4096;
    g_rt[3].Attribute = EFI_MEM_RT | EFI_MEM_UC;
}

static u64 g_fd_base, g_fd_size, g_entry;

#define UEFI_CARVEOUT_MAX 512 /* the M5 Pro lists 204 */
/* How many vCPUs the guest gets: EL2_GUEST_CPUS caps the alive prefix below the held cores (1 = one vCPU, the default; 0 = every
 * eligible core; N = at most N). The held cores, the debug core and the EL2 service (input) core, are temporary and stay out of it. */
#ifndef EL2_GUEST_CPUS
#define EL2_GUEST_CPUS 1
#endif
static u32 g_guest_cpus = 1;
static u64 g_debug_mpidr; /* the debug core's measured MPIDR of the last uefi_prepare, 0 without a debug core */
static int g_guest_dbg_cpu = -1, g_guest_svc_cpu = -1;
static u64 g_win;               /* the RAM window of the last uefi_prepare, from its fd_base */

/*
 * The RAM handed to UEFI from fd_base: everything up to the next carveout of iBoot's /chosen/carveout-memory-map
 * or the end of RAM (boot_args phys_base + mem_size), see uefi_window_size. 0 when the ADT has no map, a record of it
 * is not 16 bytes, it lists more than UEFI_CARVEOUT_MAX regions, or fd_base is not in free RAM; uefi_window_policy
 * decides what that means for this base.
 */
static u64 ram_window(u64 fd_base)
{
    static struct uefi_range carve[UEFI_CARVEOUT_MAX];
    u32 n = 0;
    int node = adt_path_offset(adt, "/chosen/carveout-memory-map");

    if (node < 0)
        return 0;
    ADT_FOREACH_PROPERTY(adt, node, prop)
    {
        if (strncmp(prop->name, "region-id-", 10))
            continue;
        if (prop->size != 16 || n == UEFI_CARVEOUT_MAX)
            return 0;
        memcpy(&carve[n], prop->value, 16);
        n++;
    }
    return uefi_window_size(fd_base, carve, n, cur_boot_args.phys_base + cur_boot_args.mem_size);
}

static u64 g_owned_base; /* the window base of the latest uefi_prepare_once: el2_owned_ranges' heap entry needs to know whether the heap holes cover it */

#define OWNED_MAX 16u

/* Everything EL2 runs from or keeps. The one list: el2_clear_of_window checks it against the guest's window, and the USBPT DART table's holes and
 * launch check are built from it (the input cores' stacks and rings, the vANS pages and the mediator's buffers live in the image or the heap). With
 * USBPT=1 OBMEDIA=1 is refused at build, so the RAM media range is not in the list. */
int el2_owned_ranges_named(struct usbpt_range *out, const char **names, u32 max)
{
    u64 heap_start = cur_boot_args.top_of_kernel_data, heap_end = (u64)(uintptr_t)heapblock_alloc(0);
    u64 win_end = g_owned_base + g_win;
    bool cover = heap_holes_cover(g_owned_base);
    u32 n = 0;
    const struct {
        const char *name;
        u64 base, size;
    } own[] = {
        {"el2_state", (u64)(uintptr_t)&el2_state, sizeof(el2_state)},
        {"the image", (u64)(uintptr_t)_base, (u64)(_end - _base)},
        {"the debug region", DBG_REGION_BASE, DBG_REGION_SIZE},
        {"the lifeline region", LIFELINE_REGION_BASE, LIFELINE_REGION_SIZE},
        /* the heap (the DCP pool and DART table pages, the proxy buffers) skips the windows of the two known bases by itself (heap_holes.h): there it
         * is the part below the window and the part above it; a window elsewhere is clear of it only if the heap has not reached it */
        {"the heap", heap_start, cover ? (heap_end < g_owned_base ? heap_end : g_owned_base) - heap_start : heap_end - heap_start},
        {"the heap above the window", win_end, cover && heap_end > win_end ? heap_end - win_end : 0},
    };
    u64 b, sz;

    for (u32 i = 0; i < sizeof(own) / sizeof(own[0]); i++) {
        if (!own[i].size)
            continue;
        if (n == max)
            return -1;
        out[n] = (struct usbpt_range){own[i].base, own[i].size};
        if (names)
            names[n] = own[i].name;
        n++;
    }
    if (el2_guest_s2_pool_range(&b, &sz)) {
        if (n == max)
            return -1;
        out[n] = (struct usbpt_range){b, sz};
        if (names)
            names[n] = "the stage-2 pool";
        n++;
    }
    if (el2_guest_vcpus_range(&b, &sz)) {
        if (n == max)
            return -1;
        out[n] = (struct usbpt_range){b, sz};
        if (names)
            names[n] = "the vCPU block";
        n++;
    }
#ifdef USBPT
    if (el2_usbpt_table_range(&b, &sz)) {
        if (n == max)
            return -1;
        out[n] = (struct usbpt_range){b, sz};
        if (names)
            names[n] = "the USB DART table";
        n++;
    }
#endif
    return (int)n;
}

int el2_owned_ranges(struct usbpt_range *out, u32 max)
{
    return el2_owned_ranges_named(out, NULL, max);
}

/* In EL1 mode OpenBoot's EL2 stays resident, so nothing it runs or keeps may lie in the window UEFI is given. */
static int el2_clear_of_window(u64 win_base, u64 win_size)
{
    struct usbpt_range r[OWNED_MAX];
    const char *names[OWNED_MAX];
    int n;

#ifdef OBMEDIA
    u64 resv_base, resv_size;

    /* the RAM media were cut from the top of the window: they are EL2's, and just as much in its way */
    if (el2_obmedia_range(&resv_base, &resv_size))
        win_size = resv_base + resv_size - win_base;
#endif
#ifdef NVME_REHEARSAL
    {
        u64 rb, rs;

        /* the rehearsal's overlay was cut from the top of the window too (below the RAM media, when both exist) */
        if (el2_nvme_reh_range(&rb, &rs) && rb + rs - win_base > win_size)
            win_size = rb + rs - win_base;
    }
#endif
    n = el2_owned_ranges_named(r, names, OWNED_MAX);
    if (n < 0) {
        printf("uefi: more than %u ranges of EL2's own\n", OWNED_MAX);
        return -EL2_OVERLAP;
    }
    for (int i = 0; i < n; i++) {
        const char *why = uefi_window_overlap(win_base, win_size, r[i].base, r[i].size);
        if (why) {
            printf("uefi: %s [%llx, +%llx) %s [%llx, +%llx)\n", names[i], (unsigned long long)r[i].base,
                   (unsigned long long)r[i].size, why, (unsigned long long)win_base, (unsigned long long)win_size);
            return -EL2_OVERLAP;
        }
    }
    return 0;
}

static int uefi_prepare_once(u64 fd_base, u64 fd_size, u64 entry, u64 fv_base, u64 fv_size, int mode);

#ifdef OB_DCPX
/* What the dcpext hide plan must never hide: the guest's window (first) and everything EL2 runs from or keeps (el2_owned_ranges); the heap itself is not on that list, the pools and the
 * DART table pages lie in it. The count, or -1. */
static int dcpx_forbid(u64 fd_base, struct dcpx_range forbid[OWNED_MAX + 1])
{
    struct usbpt_range own[OWNED_MAX];
    const char *names[OWNED_MAX];
    int nf = 0, n = el2_owned_ranges_named(own, names, OWNED_MAX);

    if (n < 0) {
        printf("dcpx: hide refused: EL2 owned ranges do not fit\n");
        return -1;
    }
    forbid[nf++] = (struct dcpx_range){fd_base, g_win};
    for (int i = 0; i < n; i++)
        if (strncmp(names[i], "the heap", 8))
            forbid[nf++] = (struct dcpx_range){own[i].base, own[i].size};
    return nf;
}
#endif

/* The media load inside a prepare runs the UI tick, which can reach a launch (Enter, a click, the armed timer): a prepare that starts
 * while another runs is refused, so the outer one keeps its reservation and its stack. */
static bool g_preparing;

/* The build can serve a disk window at all (the vANS of NVME_MED, or the native info page of ANS_NATIVE). Whether this boot HAS one, and which ESP is in it, is decided per boot by
 * the install slot (obslot_boot_hw_window: derive_window on the live GPT) once S1 has read the disk; nothing about the disk is compiled in. tests/dbg_host/check_boot_window.sh proves
 * this unit sees the macros, the way the firmware build does. */
#if defined(NVME_MED) || defined(ANS_NATIVE)
#define BOOT_CAN_WINDOW true
#else
#define BOOT_CAN_WINDOW false
#endif

/* INTERNAL is only honoured with a window this boot's slot opened and an ESP found inside it: decided at run time, true only after the window decision of this boot */
static bool boot_have_window(void)
{
    u8 esp[16];

    return BOOT_CAN_WINDOW && obslot_boot_hw_window_esp(esp);
}

/* The boot-policy record of the handoff built last names an INTERNAL target whose ESP was not known when it was built: filled (or downgraded) when the window decision is made */
static bool g_esp_pending;
static bool g_layout_internal; /* the target of the last layout was INTERNAL: the launch needs an ESP in the window */

static void boot_esp_settle(void)
{
    u8 esp[16];
    bool found = boot_have_window() && obslot_boot_hw_window_esp(esp);

    if (g_esp_pending) {
        g_esp_pending = false;
        edk2_handoff_set_boot_esp(g_handoff, found ? esp : NULL);
    }
    if (!g_layout_internal)
        return;
    if (found) {
        char g[37];

        ob_guid_to_text(esp, g);
        /* the line the host tools learn the ESP from (tools/hw-run): the unique GUID of the ESP found inside the slot's window, and its number */
        printf("boot: internal esp=%s part=%u\n", g, obslot_boot_hw_window_esp_part());
    } else {
        printf("boot: internal esp=none (no ESP in this boot's window): auto\n");
    }
}

static bool g_debug_released; /* `boot auto` ended the debug hold of this boot (uefi_boot_auto) */
static u32 g_boot_target;    /* the target of uefi_autoboot or of the menu entry being started: what the next prepare puts into the layout */
static bool g_boot_target_set;
static bool g_boot_chosen;    /* a menu entry or the stored default picked the target: the layout gets a boot-policy record for it */
static u8 g_boot_esp[16];     /* that entry's ESP partition GUID (all zero: none, the layout then names the window's) */
static u8 g_boot_loader[96];  /* the loader path a monitor host named (uefi launch loader=); empty: the stored default's, when it is for the same ESP */

/* This boot reads OpenBoot's NVRAM settings: an installed (OB_STANDALONE) object, not held, and no ob. token on the command line (every token is a test
 * override of the whole boot). The settings are RAM (the ADT copy), never a flash access. */
bool uefi_boot_uses_settings(void)
{
    static int known; /* 0 not yet, 1 no, 2 yes: the hold verdict and the command line do not change after power-on */

    if (!known)
        known = OB_STANDALONE && hold_verdict != HOLD_HELD && !ob_cmdline_any(ob_boot_cmdline()) ? 2 : 1;
    return known == 2;
}

/* The index of the menu entry the stored default names (the entry's kind is its index), -1 when there is none */
static int default_entry(const struct ob_settings *s)
{
    struct ob_entry oe[UI_ENTRIES];

    for (int i = 0; i < UI_ENTRIES; i++) {
        oe[i].kind = (u8)i;
        oe[i].present = ui_m.entries[i].enabled != 0;
        memcpy(oe[i].esp, ui_m.entries[i].esp, 16);
    }
    return ob_menu_default(oe, UI_ENTRIES, s);
}

/* The policy's inputs as the boot has them now: ob.boot / ob.target are read from the command line at each call (a stack copy of the values). */
static void boot_inputs(struct boot_in *in, char *boot, char *target, u32 cap)
{
    memset(in, 0, sizeof(*in));
    in->hold = hold_verdict;
    in->debug_hold = hold_verdict == HOLD_DEBUG && !g_debug_released;
    in->chosen = g_boot_chosen;
    in->key_menu = ui_hold_key_seen();
    in->fd_ok = fd_embed_ok();
    in->macos_write_ok = OB_SETTINGS_WRITE;
    in->cmd_boot = ob_cmdline_get(ob_boot_cmdline(), "ob.boot", boot, cap) ? boot : NULL;
    in->cmd_target = ob_cmdline_get(ob_boot_cmdline(), "ob.target", target, cap) ? target : NULL;
    if (uefi_boot_uses_settings()) {
        int d;

        in->use_settings = true;
        in->set = ob_settings_now();
        in->fails = in->set->fail_count;
        d = default_entry(in->set);
        in->default_found = d >= 0;
        in->default_kind = d >= 0 ? (u8)d : OBE_WIN_ESP;
    }
}

/* The target the firmware is told to boot, and whether it gets a boot-policy record at all: not when nothing asked for one (a development image
 * with no instruction hands over what it always did). INTERNAL needs the vANS window and a configured ESP: without them it is AUTO, said on the console. */
static bool boot_target_for_layout(u32 *target, u8 esp[16], u8 loader[96])
{
    u8 window_esp[16] = {0};
    struct boot_in in;
    char boot[16], tgt[16];
    bool downgraded, decided = obslot_boot_hw_window_decided(), can = BOOT_CAN_WINDOW && (!decided || obslot_boot_hw_window_esp(window_esp));

    g_esp_pending = false;
    g_layout_internal = false;
    boot_inputs(&in, boot, tgt, sizeof boot);
    if (!boot_layout_target(&in, g_boot_target_set, g_boot_target, can, target, &downgraded))
        return false;
    if (downgraded)
        printf("uefi: boot target internal needs a window with an ESP: auto\n");
    /* the chosen entry's partition; a token or a resume flag: the window's ESP, which is unknown (zero) until this boot's window decision and is patched in then */
    boot_layout_esp(*target, g_boot_esp, window_esp, can, esp);
    g_layout_internal = *target == OPENBOOT_BOOT_TARGET_INTERNAL;
    g_esp_pending = g_layout_internal && !decided && !memcmp(esp, (const u8[16]){0}, 16);
    boot_layout_loader(in.use_settings ? in.set : NULL, *target, esp, loader);
    if (g_boot_loader[0])
        memcpy(loader, g_boot_loader, 96);
    return true;
}

static bool g_prepare_attempted;

/* The secure-boot request of this boot's command line (ob.secureboot=1|on / 0|off). A value not understood is answered on the console and the
 * build's default decides (boot_secureboot_wanted): never half-on. */
static u32 secure_boot_cmd(void)
{
    char value[8];
    u32 cmd;

    if (!ob_cmdline_get(ob_boot_cmdline(), "ob.secureboot", value, sizeof value))
        return SB_CMD_NONE;
    cmd = boot_secureboot_cmd(value);
    if (cmd == SB_CMD_BAD)
        printf("uefi: ob.secureboot=%s not understood, the build default applies (%s)\n", value, OB_SECUREBOOT_DEFAULT ? "on for the internal Windows" : "off");
    return cmd;
}

bool uefi_prepare_attempted(void)
{
    return g_prepare_attempted;
}

int uefi_prepare(u64 fd_base, u64 fd_size, u64 entry, u64 fv_base, u64 fv_size, int mode)
{
    int rc;

#ifdef TB_DP_VIDEO
    /* launch latch (plan tb5-dp 2.6): dcpext0 keeps DMA into a heap pool and the framebuffer once `tb dpx attach` mapped them */
    if (dcpx_attached()) {
        printf("uefi: launch refused: dcpext session attached, reset first\n");
        return -1;
    }
#endif
    if (g_preparing)
        return -1;
    g_preparing = true;
    g_prepare_attempted = true; /* any attempt: a refused prepare may already have started the disk window or taken ranges */
    rc = uefi_prepare_once(fd_base, fd_size, entry, fv_base, fv_size, mode);
    g_preparing = false;
    return rc;
}

static int uefi_prepare_once(u64 fd_base, u64 fd_size, u64 entry, u64 fv_base, u64 fv_size, int mode)
{
    EDK2_HANDOFF_LAYOUT layout;
    const void *tree = adt;
    const struct boot_video *video = &cur_boot_args.video;
    u32 tree_size = cur_boot_args.devtree_size;
    u64 buffer = 0, derived;
    bool zc_on = false, swapped = false;
    enum edk2_gop_path path;
    int flags = mode & ~UEFI_MODE_MASK;
    int rc;

    mode &= UEFI_MODE_MASK;

    if (!tree || !tree_size) {
        printf("uefi: no ADT available\n");
        return -1;
    }

    derived = ram_window(fd_base);
    g_win = uefi_window_policy(fd_base, derived);
    g_owned_base = fd_base;
    if (!g_win) {
        printf("uefi: ram: refused, %llx is not in free RAM by the ADT carveout map (window %llx, minimum %llx)\n",
               (unsigned long long)fd_base, (unsigned long long)derived, (unsigned long long)UEFI_WINDOW_MIN);
        return -EL2_OVERLAP;
    }
#ifdef OBMEDIA
    /* The RAM media leave the window UEFI is given, from its top (before anything below is cut from the window). Only under EL2, whose
     * stage 2 keeps the reservation from the guest. */
    if ((mode & UEFI_MODE_MASK) == UEFI_MODE_EL1) {
        rc = el2_obmedia_reserve(fd_base, &g_win);
        if (rc < 0)
            return rc;
    }
#endif
#ifdef NVME_REHEARSAL
    /* The R1 overlay leaves the window from its top, below the RAM media. Under EL2 only: stage 2 keeps the reservation from the guest. */
    if ((mode & UEFI_MODE_MASK) == UEFI_MODE_EL1) {
        rc = el2_nvme_reh_reserve(fd_base, &g_win);
        if (rc < 0)
            return rc;
    }
#endif
    if (!derived)
        printf("uefi: ram: the legacy base, 1 GiB window (run on hardware, not covered by the carveout map)\n");
    printf("uefi: ram: window [%llx, %llx) %llu MiB\n", (unsigned long long)fd_base,
           (unsigned long long)(fd_base + g_win), (unsigned long long)(g_win >> 20));

    {
        u64 aic_base;
        int dl = dl_aic_base(adt, &aic_base);

        if (dl != DL_OK) {
            /* dl_aic_base is stricter than the handoff producer (2/2/2 cells only): the producer's own lookup is the fallback, and the log says which one answered. */
            if (!edk2_handoff_aic_base(adt, cur_boot_args.devtree_size, &aic_base, NULL)) {
                printf("uefi: the AIC base is not readable from the ADT (dl %d, handoff lookup failed), refusing to launch\n", dl);
                return -1;
            }
            printf("uefi: aic: base 0x%llx from the handoff lookup (dl_aic_base failed: %d)\n", (unsigned long long)aic_base, dl);
        } else {
            printf("uefi: aic: base 0x%llx from dl_aic_base\n", (unsigned long long)aic_base);
        }
        rt_init(fd_base, aic_base);
    }

    memset(&layout, 0, sizeof(layout));
    layout.ServiceCpuIndex = -1;
    g_debug_mpidr = 0;
    layout.Version = EDK2_HANDOFF_PRODUCER_VERSION;
    layout.Size = sizeof(layout);
    layout.Core.FirmwareBase = fd_base;
    layout.Core.FirmwareSize = fd_size;
    layout.Core.FvBase = fv_base;
    layout.Core.FvSize = fv_size;
    /* With the debug core running, a 30-bpp surface gets a BGRX8888 shadow at the window top,
     * which the debug core converts: Windows takes no 10-bit GOP. SystemMemory ends below the
     * shadow; the window, and so el2_clear_of_window, stay the same. Only under OpenBoot's EL2
     * with FEAT_S2FWB, whose stage 2 keeps the guest's map of it write-back as the debug core's is.
     *
     * A DCP_ZC build under OpenBoot's EL2 (stage 2 is what takes the DCP pool from the guest) swaps the DCP to that
     * same buffer first, as BGRA: when the swap succeeded the GOP is the buffer and the converter stays idle.
     * The buffer is withheld from UEFI in every path that has one: a swap that failed after the DARTs mapped it
     * must not leave it to UEFI either. zc=0 (UEFI_FLAG_ZC_OFF) keeps the zero-copy path out, unless the swap has
     * already run in this boot (prepare runs twice; the DCP cannot be swapped back). */
    bool converter = mode == UEFI_MODE_EL1 && s2_fwb() && debug_core_converts();
    bool depth30 = (video->depth & 0xff) == 30;
#ifdef DCP_ZC
    zc_on = mode == UEFI_MODE_EL1 && (!(flags & UEFI_FLAG_ZC_OFF) || g_zc.Swapped);
    if (!edk2_zc_mode_ok(&g_zc, mode == UEFI_MODE_EL1)) {
        printf("uefi: zc: the DCP scans %llx, the legacy EL2 jump cannot unmap its pool: reboot to use mode 2\n",
               (unsigned long long)g_zc.Buffer);
        return -EL2_OVERLAP;
    }
    if ((flags & UEFI_FLAG_ZC_OFF) && g_zc.Swapped)
        printf("uefi: zc=0 ignored, the swap already ran; reboot to use the converter path\n");
#endif
    (void)flags;
    /* withheld in every path that wants one, and for the rest of the boot once a swap ran (edk2_gop_buffer) */
    buffer = edk2_gop_buffer(zc_on || (converter && depth30), &g_zc, fd_base, g_win, video->width,
                             video->height);
    layout.Core.SystemMemoryBase = fd_base;
    layout.Core.SystemMemorySize = buffer ? buffer - fd_base : g_win;
    layout.Core.UefiMemoryBase = fd_base + UEFI_UEFIMEM_OFF;
    layout.Core.UefiMemorySize = UEFI_UEFIMEM_SIZE;
    layout.Core.StackBase = fd_base + UEFI_STACK_OFF;
    layout.Core.StackSize = UEFI_STACK_SIZE;
    layout.RuntimeDescriptors = g_rt;
    layout.RuntimeDescriptorCount = 4;
    layout.Core.LogCarveoutBase = LIFELINE_LOG_BASE;
    layout.Core.LogCarveoutSize = LIFELINE_LOG_SIZE;
    layout.RtcCounterValue = rtc_counter_24mhz();
#ifdef PMU_RTC
    rtc_fill(&layout);
#endif
    layout.XhciPorts = 0xff;
    if (mode == UEFI_MODE_EL1) {
        /* The split pool is heap too: reserved before the heap is checked against the window, and range-checked itself
         * (the heap check below sees nothing at the default base, where the heap holes cover the window). */
        rc = el2_guest_s2_pool_reserve(fd_base, g_win);
        if (rc)
            return rc;
#ifdef OB_DCPX
        /* The four dcpext attach pools (4 MiB each) are heap too: reserved here, before the window check and the heap snapshot below, and
         * before the attach (R-D5). */
        rc = dcpx_el2_reserve(fd_base, g_win);
        if (rc)
            return rc;
#endif
#ifdef OB_PROF
        /* the profiler's ring (el2_prof.h), heap below the window like the pool: reserved before the window check */
        rc = el2_prof_reserve(fd_base);
        if (rc)
            return rc;
#endif
        /* The same for the vCPU structs of the guest's other cores (about 80 KiB each, EL2's frame and stack): reserved here,
         * for the most vCPUs the guest can get, so that nothing allocates between this check and the jump. The cores are
         * not started yet; the count below is the alive prefix and can only be shorter. */
        {
            int cores = 0;

            for (int i = 0; i < MAX_CPUS; i++)
                if (i == boot_cpu_idx || smp_cpu_valid(i))
                    cores++;
            rc = el2_guest_vcpus_reserve((u32)smp_guest_cpus_bound(cores, EL2_GUEST_CPUS), (u32)boot_cpu_idx, fd_base);
            if (rc)
                return rc;
        }
#ifdef USBPT
        /* The USB DART table (21 MiB for a 44 GiB window): reserved before the window check like the pool and the vCPU block, so that nothing allocates
         * after it, and reused by the re-prepare of a dropped port. Only where the ports can be handed over (the debug handoff). */
        if (debug_layout()) {
            rc = el2_usbpt_reserve(fd_base, g_win);
            if (rc)
                return rc;
        }
#endif
#ifdef WLAN_BOOT
        /* the N1 module's DMA memory and its dart-apcie0 tables: one heap block, before the window check like the USB table (never refuses a launch) */
        (void)wlan_boot_reserve(fd_base, g_win);
#endif
        rc = el2_clear_of_window(fd_base, g_win);
        if (rc)
            return rc;
        /* No PMU trap: HACR_EL2 bit 56 does not stick on the M5, OpenBootPmuEmuDxe stays the PMU handler at EL1. */
        layout.Flags |= EDK2_HANDOFF_LAYOUT_EL2;
        layout.El2Flags = OPENBOOT_EL2_GUEST_CNTP_FIQ | OPENBOOT_EL2_PC_SAMPLER;
        layout.Flags |= EDK2_HANDOFF_LAYOUT_VXHCI;
        layout.VxhciBase = VXHCI_BASE;
        layout.VxhciIntid = VXHCI_INTID;
#ifdef NVME_MED
        /* EL2 owns the real ANS: the guest is told about the vANS window instead, and the real one is not described (edk2_handoff.c produce_nvme) */
        layout.Flags |= EDK2_HANDOFF_LAYOUT_VANS;
        layout.VansBase = VANS_IPA_BASE;
        layout.VansIntid = VANS_SPI_INTID;
        layout.VansCca = EL2_NVME_CCA;
#endif
#ifdef ANS_NATIVE
        /* the guest drives the real ANS: the EXT_NVME record says so and ACPI describes NVM1 with a line nothing raises yet (the driver polls). A boot whose S1 or release fails keeps
         * the node; the info page then has no magic and the drivers refuse to start. */
        layout.NvmeFlags = OPENBOOT_NVME_F_NATIVE | (EL2_ANS_NATIVE_CCA ? OPENBOOT_NVME_F_CCA : 0) | (EL2_ANS_NATIVE_INTID << OPENBOOT_NVME_F_INTID_SHIFT);
#endif
#ifdef WLAN_BOOT
        {
            u64 hb, hs;

            if (wlan_boot_held_range(&hb, &hs)) {
                layout.Flags |= EDK2_HANDOFF_LAYOUT_WLAN;
                layout.WlanEcamBase = WLAN_BOOT_ECAM_IPA;
                layout.WlanBarBase = WLAN_BOOT_BAR_IPA;
                layout.WlanBarSize = WLAN_BOOT_WIN_SIZE;
                layout.WlanDmaOffset = WLAN_BOOT_DMA_OFFSET;
                layout.WlanHvcFid = EL2_HVC_FID_WLAN_FW;
                layout.WlanMsiSpiCount = WLAN_BOOT_MSI_SPI_COUNT; /* the frame wlan_boot.c serves; the MADT publishes this count */
                layout.WlanHasBdAddr = wlan_boot_bdaddr(layout.WlanBdAddr);
                /* the N1 firmware file is named by the measured slot (installer plan 5.2), whether or not the window opens; EL2 checks the digest of the bytes it gets */
                obslot_boot_hw_init();
                {
                    const struct obslot_view *sv = obslot_boot_n1_view(); /* obslot_boot_get() unless OB_SIDELOAD_OWN_PIN (obslot_boot.h) */

                    if (sv && sv->version >= 2 && sv->n1_size) {
                        layout.WlanN1Size = sv->n1_size;
                        memcpy(layout.WlanN1Pin, sv->n1_sha256, sizeof layout.WlanN1Pin);
                        memcpy(layout.WlanEspGuid, sv->esp_guid, sizeof layout.WlanEspGuid);
                    }
                }
#ifdef OB_RELEASE_PROFILE
                layout.WlanPinRequired = 1;
#endif
            }
        }
#endif
    }
    /* the firmware reports a boot that could not start to EL2: the record is for a guest under EL2 only */
    if ((layout.Flags & EDK2_HANDOFF_LAYOUT_EL2) && boot_target_for_layout(&layout.BootTarget, layout.BootEspGuid, layout.BootLoader)) {
        layout.Flags |= EDK2_HANDOFF_LAYOUT_BOOTPOLICY;
        if (g_esp_pending)
            layout.Flags |= EDK2_HANDOFF_LAYOUT_BOOT_ESP_PENDING;
    } else {
        g_esp_pending = false;
    }
    /* Secure Boot for this boot only (nothing persists it): ON for the boot command line's ob.secureboot=1|on, the monitor's ob.secureboot=on|1
     * flag (UEFI_FLAG_SECBOOT), or the build's OB_SECUREBOOT_DEFAULT for the internal Windows (the boot-policy record's target INTERNAL); the
     * command line's ob.secureboot=0|off turns the default off. An FD without the capability ignores the record it produces. */
    if (boot_secureboot_wanted(secure_boot_cmd(), (flags & UEFI_FLAG_SECBOOT) != 0, OB_SECUREBOOT_DEFAULT, (layout.Flags & EDK2_HANDOFF_LAYOUT_BOOTPOLICY) != 0,
                               layout.BootTarget))
        layout.Flags |= EDK2_HANDOFF_LAYOUT_SECBOOT;
#ifdef KD_VUART
    /* the guest's debug UART (kdvuart.h): the serial record names the stage-2 window; only an EL1 launch has stage 2 to serve it (el2_kdvuart_prepare below) */
    if (mode == UEFI_MODE_EL1) {
        layout.Flags |= EDK2_HANDOFF_LAYOUT_KDVUART;
#ifdef KD_VUART_SUBTYPE
        if (KD_VUART_SUBTYPE == KDV_SUBTYPE_SBSA)
            layout.Flags |= EDK2_HANDOFF_LAYOUT_KDVUART_SBSA;
#endif
    }
#endif
    if (debug_layout()) {
        u64 heap_start = cur_boot_args.top_of_kernel_data;
        u64 heap_end = (u64)heapblock_alloc(0);
        u64 window_end = fd_base + g_win;
        OPENBOOT_DEBUG_RANGE *ranges = layout.DebugRanges;

        layout.Flags |= EDK2_HANDOFF_LAYOUT_DEBUG;
        layout.DebugCpuIndex = smp_dbg_cpu(); /* -1: no debug core this boot, the guest has every core */
        if (layout.DebugCpuIndex >= 0) {
            /* The debug core wrote its own MPIDR at entry and cleaned it to PoC; drop this core's line before the read. The handoff and
             * the guest's list are compared by this value, not by the ADT's index. */
            dc_civac_range(&dbg_core_hw_mpidr, sizeof dbg_core_hw_mpidr);
            sysop("dsb sy");
            /* A core that was never started (hold verdict DARK, DBG_CORE=keep) measured nothing: the record names the ADT's value, which is only compared with
             * the guest's list (the guest's CPUs come from started cores and stop below this one) and keeps the core out of the guest */
            layout.DebugCpuMpidr = g_debug_mpidr = dbg_mbox_core_up(dbg_main_mbox()) ? dbg_core_hw_mpidr : smp_cpu_mpidr(layout.DebugCpuIndex);
            if (!layout.DebugCpuMpidr) {
                printf("uefi: debug core mpidr unknown\n");
                return -1;
            }
        } else {
            layout.DebugCpuMpidr = 0; /* the record says "none" (HandoffValidate.c): no core of the guest's list is compared with it */
        }
        layout.XhciPorts = g_xhci_ports;
#ifdef USBPT
        if (mode == UEFI_MODE_EL1 && el2_usbpt_ports()) {
            el2_usbpt_fill_layout(&layout);
            layout.UsbptPorts &= g_xhci_ports;
        }
#endif
        layout.DebugPort = dbg_cfgpage_default.debug_port;
        ranges[0] = (OPENBOOT_DEBUG_RANGE){DBG_REGION_BASE, DBG_REGION_SIZE};
        ranges[1] = (OPENBOOT_DEBUG_RANGE){(u64)_base, (u64)(_end - _base)};
        /* The heap skips the UEFI window, so what lies above it is a range of its own. */
        ranges[2] = (OPENBOOT_DEBUG_RANGE){heap_start,
            (heap_end < fd_base ? heap_end : fd_base) - heap_start};
        layout.DebugRangeCount = 3;
        if (heap_end > window_end)
            ranges[layout.DebugRangeCount++] = (OPENBOOT_DEBUG_RANGE){window_end, heap_end - window_end};
    }

#ifdef DCP_ZC
    /* After the checks above that can refuse the prepare (the guest CPU set and the handoff build below can still refuse it): the swap is not undone. */
    if (zc_on && buffer) {
        bool ran;
        int sw = edk2_zc_swap(&g_zc, zc_run, buffer, video->width, video->height, &ran);

        if (sw < 0) {
            printf("uefi: zc: the DCP scans %llx already, this window would put the GOP at %llx\n",
                   (unsigned long long)g_zc.Buffer, (unsigned long long)buffer);
            return -EL2_OVERLAP;
        }
        swapped = sw == 1;
    }
#endif
    path = edk2_gop_path(zc_on, swapped, converter, depth30, buffer);
    g_fb_shadow = path == GOP_SHADOW_CONVERTER ? buffer : 0;
    g_zc_fb = path == GOP_ZERO_COPY ? buffer : 0;
#ifdef DCP_ZC
    /* Whenever dcp_zc brought a pool up, swap or no swap: the DCP keeps DMA-ing into it (and the DARTs walk its
     * table pages) on the fallback paths too, so stage 2 takes it from the guest on all of them. */
    if (dcp_zc_state() && dcp_zc_state()->pool_size) {
        g_zc_pool = dcp_zc_state()->pool_pa;
        g_zc_pool_size = dcp_zc_state()->pool_size;
    }
#endif
#ifdef OB_DCPX
    /* The dcpext sessions (dcpx_el2.h): per dcpext a read-only gate, then the attach with the pool reserved above. After the zero-copy swap and
     * before the guest exists; once per boot (a re-prepare finds them attached). Only under OpenBoot's EL2. */
    if (mode == UEFI_MODE_EL1) {
        struct dcpx_range forbid[OWNED_MAX + 1];

        dcpx_el2_attach_all(forbid, dcpx_forbid(fd_base, forbid));
    }
#ifdef OB_DCPX_LAB_GOP
    /* W3 A5 (lab only): the zero-copy GOP is the home of display 1. Its stride is the one edk2_zc_swap gave the swap (width * 4). Only when the panel scans it
     * (path zero-copy: g_zc_fb is set); else the lab path has no geometry and refuses nothing, it never runs. */
    if (mode == UEFI_MODE_EL1 && g_zc_fb)
        dcpx_el2_lab_gop_set(g_zc_fb, video->width, video->height, video->width * 4);
#endif
#endif

    /* Publish the iBoot framebuffer, or the BGRX buffer that replaces it (the shadow, or the DCP's), so SEC/DXE can
     * draw from the first line. */
    edk2_fb_publish(&layout.Core, video->base, video->stride, video->width, video->height,
                    video->depth, path == GOP_NATIVE30 ? 0 : buffer);

    /* Real per-CPU MPIDRs come from the started cores' spin table, which produce_smp now
     * requires (a zero MPIDR fails the build). Start the non-debug secondaries once so every
     * GICC entry carries a value the guest can match its VMPIDR against; the boot CPU's entry
     * is already there. The debug core stays reserved and out of the guest list. */
    static bool secondaries_started;

    if (!secondaries_started) {
        smp_start_secondaries();
        secondaries_started = true;
    }

    /* The guest's CPUs: the alive prefix below the debug core and the service core (input_core_cpu, picked from the started
     * cores, so after the start above). The handoff and the MADT carry the count, PSCI knows exactly these MPIDRs, and CPU_ON is
     * advertised only when a second vCPU exists. */
    {
        bool alive[MAX_CPUS];
        int guest;

        for (int i = 0; i < MAX_CPUS; i++)
            alive[i] = i == boot_cpu_idx || (smp_cpu_valid(i) && smp_is_alive(i));
        g_guest_dbg_cpu = smp_dbg_cpu();
        g_guest_svc_cpu = input_core_cpu();
        guest = smp_guest_cpus(MAX_CPUS, boot_cpu_idx, g_guest_dbg_cpu, g_guest_svc_cpu, alive, EL2_GUEST_CPUS);
        if (guest < 0) {
            printf("uefi: no guest CPU set\n");
            return -1;
        }
        g_guest_cpus = (u32)guest;
        if (mode == UEFI_MODE_EL1 && !el2_guest_vcpus_cover(g_guest_cpus, (u32)boot_cpu_idx)) {
            printf("uefi: %u guest cpus, the reserved vCPU structs do not cover them: launch refused\n", g_guest_cpus);
            return -ENOMEM;
        }
        layout.GuestCpuCount = g_guest_cpus;
        layout.ServiceCpuIndex = g_guest_svc_cpu;
#ifdef CPUSPEED_EXT
        /* The CPUSPEED record (type 19) only in CPUSPEED_EXT images: an older FD's validator refuses an unknown extension type. The
         * PSC words are read now, after secondaries start and before the guest runs, so the speed Windows shows is the one the
         * cores have at launch. A fault or an unknown chip leaves a cluster's valid bit clear (speed 0 = unknown in SMBIOS). */
        layout.Flags |= EDK2_HANDOFF_LAYOUT_CPUSPEED;
        {
            u64 psc[CPUSPEED_HW_CLUSTERS];
            u32 valid;

            cpuspeed_hw_read(psc, &valid);
            for (u32 c = 0; c < EDK2_HANDOFF_CPUSPEED_CLUSTERS; c++)
                layout.CpuSpeedPsc[c] = psc[c];
            layout.CpuSpeedPscValid = valid;
            printf("uefi: cpuspeed psc valid 0x%x: 0x%lx 0x%lx 0x%lx\n", valid, (unsigned long)psc[0], (unsigned long)psc[1],
                   (unsigned long)psc[2]);
        }
#endif
#ifdef CPUPERF_EXT
        /* The CPUPERF record (type 16) only in CPUPERF_EXT images: an older FD's validator refuses an unknown extension type (A8).
         * produce_cpuperf omits it, and the handoff stays valid, when the ADT does not match T6050. */
        layout.Flags |= EDK2_HANDOFF_LAYOUT_CPUPERF;
#ifdef CPUPERF_CPPC
        if (mode == UEFI_MODE_EL1) /* only an EL1 launch has the stage-2 trap that serves the window */
            layout.Flags |= EDK2_HANDOFF_LAYOUT_CPPC; /* the record declares the window; el2_cppc_prepare serves it below */
#endif
#endif
#ifdef SMC_TELEM
        if (mode == UEFI_MODE_EL1) /* only an EL1 launch has the stage-2 trap that serves the window */
            layout.Flags |= EDK2_HANDOFF_LAYOUT_SMCTELEM; /* the record declares the window; el2_smct_prepare serves it below. Needs an FD that knows type 30. */
#endif
        smp_psci_register_guest(guest);
        if (mode == UEFI_MODE_EL1)
            psci_plat_el2_guest();
        psci_set_cpu_on_supported(guest > 1);
    }

#ifdef TB_SVC_PWR
    /* the Thunderbolt INTID blocks (type 23): the TB SSDT is patched from it, tbsvc_irq_el2_init adds the forwarder rows of the same plan. Needs an FD that knows type 23. */
    layout.Flags |= EDK2_HANDOFF_LAYOUT_TB;
#endif
#ifdef AGX_EXT
    /* The GPU device surface (S1-A): the AGX record rides the handoff, so the reservations are planned here, against everything
     * EL2 and UEFI own (the window first). A named overlap/misalignment refuses the launch rather than publishing a record whose
     * _DSM regions collide with the firmware's own memory; the regions ride the record and the DXE publishes those that fall in
     * the system memory as EfiReservedMemoryType. Without an sgx node there is nothing to plan and produce_agx omits the record. */
    layout.Flags |= EDK2_HANDOFF_LAYOUT_AGX;
#ifdef AGX_GUEST
    /* task H: the type 29 record (gfx1 shared-ro pair for `_DSM` function 2; with AGX_GUEST_FW1_IRQ the gfx1-asc INTIDs for `_CRS`). Needs an FD that knows type 29. */
    layout.Flags |= EDK2_HANDOFF_LAYOUT_AGX_GUEST;
#ifdef AGX_GUEST_FW1_IRQ
    layout.Flags |= EDK2_HANDOFF_LAYOUT_AGX_GUEST_FW1;
#endif
    /* detach / attach: one physically contiguous range for the driver's persistent pool, at the top of the system memory so that it never splits the
     * firmware's own ranges. It goes to the driver as pair 6 of the type-18 region table (_DSM function 1; no new record, no FD change); the PEIM publishes it as reserved memory (it
     * lies inside the system memory), so Windows never allocates from it. Zeroed at the launch, right before the jump (g_agx_persist_*). */
    g_agx_persist_base = g_agx_persist_size = 0;
    if (AGX_PERSIST_BYTES != 0 && layout.Core.SystemMemorySize > 4 * AGX_PERSIST_BYTES) {
        const u64 top = layout.Core.SystemMemoryBase + layout.Core.SystemMemorySize;

        g_agx_persist_size = AGX_PERSIST_BYTES;
        g_agx_persist_base = ALIGN_DOWN(top - g_agx_persist_size, 0x4000);
        layout.AgxPersistBase = g_agx_persist_base;
        layout.AgxPersistSize = g_agx_persist_size;
        /* h-r2a2: described as reserved inside the system memory, Windows still listed the range as RAM (its third physical range spans it) and refused every
         * I/O mapping of it. The range leaves the system memory instead: no descriptor covers it, the stage-2 DRAM map still gives the guest Normal write-back
         * memory there, and the driver maps it with MmMapIoSpaceEx as the memory resource it is. The address is unchanged. */
        layout.Core.SystemMemorySize = g_agx_persist_base - layout.Core.SystemMemoryBase;
        printf("uefi: agx: persistent pool %llx+%llx (reserved, zeroed at launch)\n", (unsigned long long)g_agx_persist_base, (unsigned long long)g_agx_persist_size);
    }
#endif
    {
        struct agx_range regions[AGX_RSV_MAX_REGIONS], busy[OWNED_MAX + 1]; /* the region table is el2_agx_map.c's: one list for the allow list, this plan and the launch gate */
        struct usbpt_range owned[OWNED_MAX];
        const char *owned_names[OWNED_MAX];
        struct agx_rsv_plan plan;
        int sgx = adt_path_offset(adt, "/arm-io/sgx");
        int nowned, nbusy = 0;

        memset(regions, 0, sizeof regions);
        if (sgx >= 0) {
            for (u32 i = 0; i < EL2_AGX_NREGIONS; i++) {
                regions[i].name = el2_agx_region_prop(i, false);
                ADT_GETPROP(adt, sgx, el2_agx_region_prop(i, false), &regions[i].base);
                ADT_GETPROP(adt, sgx, el2_agx_region_prop(i, true), &regions[i].size);
            }
            busy[nbusy++] = (struct agx_range){ fd_base, g_win, "uefi window" };
            nowned = el2_owned_ranges_named(owned, owned_names, OWNED_MAX);
            if (nowned < 0) {
                printf("uefi: agx: EL2 owned ranges do not fit, launch refused\n");
                return -1;
            }
            for (int i = 0; i < nowned; i++)
                busy[nbusy++] = (struct agx_range){ owned[i].base, owned[i].size, owned_names[i] };
            if (agx_plan_reserve_n(regions, EL2_AGX_NREGIONS, busy, (u32)nbusy, &plan) != AGX_RSV_OK) {
                char line[96];

                agx_rsv_describe(&plan, line, sizeof line);
                printf("uefi: %s, launch refused\n", line);
                return -1;
            }
#ifdef AGX_GUEST
            /* The persistent pool against everything that is not guest RAM: the ADT gfx regions (the plan above checked them against the whole window the pool lies in; this is the
             * pool's own check), the zero-copy display buffer at the window top and the EL2-owned ranges. One line and the launch is refused (write-path review F-4). */
            if (g_agx_persist_size != 0) {
                static struct agx_range chk[EL2_AGX_NREGIONS + 1 + OWNED_MAX];
                u32 nchk = 0;
                const char *who = "?";
                int prc;

                for (u32 i = 0; i < EL2_AGX_NREGIONS; i++)
                    chk[nchk++] = regions[i];
                if (buffer)
                    chk[nchk++] = (struct agx_range){ buffer, fd_base + g_win - buffer, "zero-copy buffer" };
                for (int i = 1; i < nbusy; i++) /* busy[0] is the window itself: the pool lies in it by design */
                    chk[nchk++] = busy[i];
                prc = agx_pool_check(g_agx_persist_base, g_agx_persist_size, chk, nchk, &who);
                if (prc != AGX_POOL_OK) {
                    printf("uefi: agx: persistent pool %llx+%llx %s %s, launch refused\n", (unsigned long long)g_agx_persist_base, (unsigned long long)g_agx_persist_size,
                           prc == AGX_POOL_WRAP ? "wraps at" : "overlaps", who);
                    return -1;
                }
            }
#endif
            for (u32 i = 0; i < plan.n; i++)
                printf("uefi: agx: reserved %s %llx+%llx\n", plan.out[i].name,
                       (unsigned long long)plan.out[i].base, (unsigned long long)plan.out[i].size);
            /* S1-B: the same allow policy the MMU applied at boot (el2_agx_map.h), re-validated here so a
             * launch whose gfx regions collide with a TZ region, a guard band, or a denied carve-out
             * refuses with a named line instead of publishing a device whose _DSM pages the KMD would
             * fault on or EL2 could not read. Everything below the top of normal RAM is readable by
             * construction; the above-top _DSM carve-outs must have been kept by the gpu allow list. */
            {
                static struct tz_region tz[TZ_MAX];
                static struct tz_deny deny[TZ_DENY_MAX];
                static struct agx_range blockers[TZ_MAX * 2];
                struct el2_agx_map gpu_map = {0};
                u64 dram_end = ram_base + mem_size_actual;
                u64 top = ram_base + ALIGN_DOWN(cur_boot_args.mem_size + cur_boot_args.phys_base - ram_base, get_page_size());
                u32 ntz = tz_collect(adt, ram_base, dram_end, tz, TZ_MAX);
                u32 ndeny, skipped, nb, nreg = 0;
                int rc;

                ndeny = tz_deny_collect(adt, ram_base, dram_end, top, cur_boot_args.video.base, tz, ntz, deny, TZ_DENY_MAX, &skipped);
                nb = el2_agx_blockers(tz, ntz, top, blockers, ARRAY_SIZE(blockers));
                rc = el2_agx_map_fill_adt(&gpu_map, adt, blockers, nb, deny, ndeny, &nreg);
                if (rc != EL2_AGX_MAP_OK) {
                    printf("uefi: agx: gpu region not EL2-readable (%s), launch refused\n", el2_agx_map_err(rc));
                    return -1;
                }
                for (u32 i = 0; i < plan.n; i++)
                    if (!el2_agx_map_covers(&gpu_map, plan.out[i].base, plan.out[i].size)) {
                        printf("uefi: agx: region %s is not registered EL2-readable, launch refused\n", plan.out[i].name);
                        return -1;
                    }
            }
        }
    }
#endif

    rc = edk2_handoff_build(tree, tree_size, &layout, g_handoff, sizeof(g_handoff));
    g_built_layout_ok = rc == 0;
    if (rc == 0)
        g_built_layout = layout;
    if (rc != 0) {
        printf("uefi: edk2_handoff_build failed: %d\n", rc);
        return rc;
    }

    g_fd_base = fd_base;
    g_fd_size = fd_size;
    g_entry = entry;
    /* No print here: prepare runs more than once per launch. uefi_launch reports the handoff. */
    return (int)((OPENBOOT_UEFI_HANDOFF *)g_handoff)->TotalSize;
}

u32 el2_guest_cpus(void)
{
    return g_guest_cpus;
}

u64 uefi_last_handoff(void)
{
    return (u64)(uintptr_t)g_handoff;
}

/* Quiesces the ports the handoff names. A port that fails is dropped from the mask, and the handoff is built again
 * without it. Nothing allocates in between, so the heap top uefi_prepare sampled still holds. The input settle that follows in
 * uefi_launch may allocate, so uefi_launch checks the window against the heap again after it. */
static int hand_over_usb_ports(u64 fd_base, u64 fd_size, u64 entry, u64 fv_base, u64 fv_size, int mode)
{
    u32 named = g_xhci_ports;
#ifdef USBPT
    bool usbpt_on = (mode & UEFI_MODE_MASK) == UEFI_MODE_EL1 && el2_usbpt_ports();

    /* The identity DART table over the window of the handoff just built, once, before the first install. A table that cannot be built passes no port. */
    if (usbpt_on) {
        const OPENBOOT_UEFI_HANDOFF *built = (const void *)g_handoff;
        u32 cand = el2_usbpt_ports();

        if (el2_usbpt_build(built->SystemMemoryBase, built->SystemMemorySize)) {
            /* the handoff already names the ports: take them out so the re-prepare removes the fields */
            usbpt_on = false;
            g_xhci_ports &= ~cand;
        }
    }
#endif

    for (u32 drd = 0; drd < 8; drd++) {
        int rc;
        if (!(named & (1u << drd)))
            continue;
        rc = usb_raw_prepare_for_uefi(drd);
        if (rc) {
            g_xhci_ports &= ~(1u << drd);
            printf("uefi: usb-drd%u not handed to UEFI (rc %d)\n", drd, rc);
#ifdef USBPT
            el2_usbpt_drop(drd);
#endif
            continue;
        }
#ifdef USBPT
        /* a port the DART or the forwarder cannot take is dropped like one the raw host failed on */
        if ((el2_usbpt_ports() & (1u << drd)) && (!usbpt_on || el2_usbpt_install(drd))) {
            g_xhci_ports &= ~(1u << drd);
            printf("uefi: usb-drd%u not passed to the guest (DART install)\n", drd);
        }
#endif
    }

    if (g_xhci_ports == named)
        return 0;
    return uefi_prepare(fd_base, fd_size, entry, fv_base, fv_size, mode);
}

/* P:T13: the two Kind 1 (MTP) passthrough records for obhid, from the input settle's verdicts. The handoff is built again from the layout of
 * the last prepare with the MTP windows added; if that build is refused, it is built once more without them (the same input as before,
 * which was accepted), so a refused pair costs the guest its keyboard driver and nothing else. Returns <0 only if even that fails.
 * No record without a running driver (ui_mtp_windows), nor unless the settle brought the keyboard up (el2_obhid_mtp_records, C8-S1: a
 * guest without the records has no obhid and keeps EL2's virtual keyboard; flags 0 makes the claim refuse), and the claim returns the
 * record's Flags (el2_obhid_set_rec_flags) only once the handoff holding the record exists. INTID 0: no interrupt in the MTP0 node yet
 * (AIC 660 is stage 5). */
static int uefi_add_mtp_records(void)
{
    EDK2_HANDOFF_LAYOUT with;
    struct mtp_snapshot m;
    u64 base[2], size[2];
    u32 flags;
    int rc;

    if (!g_built_layout_ok)
        return 0;
    if (ui_mtp_windows(base, size)) {
        printf("obhid: no mtp records (the driver is not running)\n");
        return 0;
    }
    ui_mtp_snapshot(&m);
    if (!el2_obhid_mtp_records(&m, debug_layout(), &flags)) {
        el2_obhid_set_rec_flags(0);
        printf("obhid: no mtp records (keyboard not up: rtkit %s, keyboard %s), EL2 keeps the keyboard\n",
               m.booted == 2 ? "booted" : "not booted", m.kbd_ready ? "ready" : "not ready");
        return 0;
    }
    with = g_built_layout;
    for (int i = 0; i < 2; i++) {
        with.MtpBase[i] = base[i];
        with.MtpSize[i] = size[i];
    }
    with.MtpIntid = 0;
    with.MtpFlags = flags;
    rc = edk2_handoff_build(adt, cur_boot_args.devtree_size, &with, g_handoff, sizeof(g_handoff));
    if (rc != 0) {
        printf("obhid: mtp records refused by the producer (%d), the handoff goes without them\n", rc);
        rc = edk2_handoff_build(adt, cur_boot_args.devtree_size, &g_built_layout, g_handoff, sizeof(g_handoff));
        if (rc != 0) {
            printf("uefi: edk2_handoff_build failed again without the mtp records: %d\n", rc);
            return rc < 0 ? rc : -1;
        }
        return 0;
    }
    el2_obhid_set_rec_flags(flags);
    printf("obhid: mtp to the guest: windows 0x%lx+0x%lx 0x%lx+0x%lx intid %u flags 0x%x\n", (unsigned long)base[0],
           (unsigned long)size[0], (unsigned long)base[1], (unsigned long)size[1], with.MtpIntid, flags);
    return 0;
}

/* The stage-2 maps of the zero-copy GOP are whole 2 MiB blocks of DRAM: the buffer from its block-aligned base to the
 * window top, and the pool. Checked before anything irreversible, so a launch that stage 2 would refuse never starts. */
static bool zc_s2_ranges_ok(const EDK2_ZC_S2 *r)
{
    /* No buffer (FbSize 0): the fallback after a bring-up, only the pool is unmapped. */
    return edk2_zc_s2_shape_ok(r) &&
           (!r->FbSize || (el2_s2_in_dram(r->FbBase) && el2_s2_in_dram(r->FbBase + r->FbSize - 1))) &&
           el2_s2_in_dram(r->PoolBase) && el2_s2_in_dram(r->PoolBase + r->PoolSize - 1);
}

#ifdef NVME_MED
static bool g_window_done; /* el2_nvme_med_prepare ran (boot_window_once): it allocates the shadow and re-initialises the mediator, so it runs once per boot */
static struct boot_win_ranges g_win_taken; /* the RAM and media ranges that prepare was given: the launch's own handoff must agree */

/* The ranges the guest's DMA is checked against, of the handoff uefi_prepare built last: its RAM, and the RAM media's reservation. */
static void win_ranges_of_handoff(struct boot_win_ranges *r)
{
    const OPENBOOT_UEFI_HANDOFF *built = (const void *)g_handoff;
    u64 rb = 0, rs = 0;

    *r = (struct boot_win_ranges){built->SystemMemoryBase, built->SystemMemorySize, 0, 0};
#ifdef OBMEDIA
    if (el2_obmedia_range(&rb, &rs))
        r->media_base = rb, r->media_size = rs;
#endif
    (void)rb, (void)rs;
}

static void win_ranges_say(void *ctx, const struct boot_win_ranges *taken, const struct boot_win_ranges *now)
{
    (void)ctx;
    printf("uefi: nvme-med: guest RAM %llx+%llx media %llx+%llx now, %llx+%llx media %llx+%llx when the window was prepared: launch refused\n",
           (unsigned long long)now->ram_base, (unsigned long long)now->ram_size, (unsigned long long)now->media_base,
           (unsigned long long)now->media_size, (unsigned long long)taken->ram_base, (unsigned long long)taken->ram_size,
           (unsigned long long)taken->media_base, (unsigned long long)taken->media_size);
}

/* The mediator was prepared with the ranges of the handoff of that time and cannot be prepared again: 0, or -EL2_OVERLAP (and the console line) when the
 * handoff uefi_prepare built last differs. Nothing to compare before a window was prepared. */
static int win_ranges_refuse(void)
{
    struct boot_win_ranges now;

    win_ranges_of_handoff(&now);
    return boot_win_ranges_verdict(g_window_done ? &g_win_taken : NULL, &now, win_ranges_say, NULL);
}

/* The vANS window of the handoff uefi_prepare built last: RAM and the media's reservation are what the guest's DMA must stay inside. */
static void window_prepare_raw(void *ctx)
{
    struct boot_win_ranges r;
    struct med_range ram, resv[1];
    u32 n_resv = 0;

    (void)ctx;
    win_ranges_of_handoff(&r);
    g_win_taken = r;
    ram = (struct med_range){r.ram_base, r.ram_size};
    /* the RAM media lie at the top of the window: a DMA target the guest must never name */
    if (r.media_size)
        resv[n_resv++] = (struct med_range){r.media_base, r.media_size};
    /* both arrays are copied by el2_nvme_med_prepare: the mediator outlives this frame and keeps no pointer into it.
     * false: the vANS answers CSTS.CFS=1 (it printed why); the guest still launches and sees a failed controller */
    el2_nvme_med_prepare(&ram, 1, resv, n_resv);
    boot_esp_settle(); /* the window decision is made: the record's ESP is the one in it */
}

/* S1 is dead: the controller is not usable and the guest would be told about a vANS it cannot get. No launch; the log is cleaned and the core
 * parks, the debug core keeps serving the monitor (`monitor nvme` names the cause). */
static void __attribute__((noreturn)) nvme_s1_dead_park(void)
{
    printf("nvme-med: S1 is dead, the guest is not launched\n");
    dc_civac_range((void *)LIFELINE_REGION_BASE, LIFELINE_REGION_SIZE);
    asm volatile("dsb sy" ::: "memory");
    /* dark: panel, 10 s, restart (a restart power-cycles ANS); a debugger attached: it returns and the core parks as before */
    boot_fail_report(BOOT_E2_NVME_DOWN, "nvme not up");
    for (;;) {
        cpuperf_park_hook(); /* no vCPU ever ticks: drop a cluster raised at launch (empty without CPUPERF_GUARD) */
        asm volatile("wfe");
    }
}

/* The two ops of boot_start for an internal-disk start: the window is brought up (S1, which reads the GPT, then the mediator's check of it) before it is
 * tested. A dead S1 leaves it unprepared, and window_ok says so (the menu refuses with that reason). */
static void start_window_prepare(void *ctx)
{
    (void)ctx;
    if (nvme_s1_bringup())
        boot_window_once(&g_window_done, window_prepare_raw, NULL);
}

/* The unattended start: a dead S1 is what uefi_launch always did with it, the E2 report and the park (restart, counted), not a refused window (E1, the menu). */
static void auto_window_prepare(void *ctx)
{
    if (!nvme_s1_bringup()) {
        dbg_main_set_stage(DBG_STAGE_LAUNCHING); /* as it was in uefi_launch: a mailbox post that arrives from here on is refused */
        nvme_s1_dead_park();
    }
    start_window_prepare(ctx);
}

static bool start_window_ok(void *ctx, const char **reason)
{
    (void)ctx;
    if (!g_window_done) {
        *reason = "nvme not up";
        return false;
    }
    if (!el2_nvme_med_window_ok(reason))
        return false;
    if (g_layout_internal && !boot_have_window()) { /* the internal Windows needs an ESP inside the window: a fresh area (Setup not run) has none */
        *reason = "no ESP in the window";
        return false;
    }
    return true;
}
#endif

#ifdef ANS_NATIVE
/* The same three ops for a native launch: S1 reads the GPT, el2_ans_native_prepare audits it and builds the info page, and the start is allowed only
 * when that audit accepted the layout (a dead S1 or a refused layout is the menu's "window" refusal; nothing parks: there is no mediator to be told
 * about a controller it cannot get). */
static void start_window_prepare(void *ctx)
{
    (void)ctx;
    if (nvme_s1_bringup()) {
        el2_ans_native_prepare();
        boot_esp_settle();
    }
}

static void auto_window_prepare(void *ctx)
{
    start_window_prepare(ctx);
}

static bool start_window_ok(void *ctx, const char **reason)
{
    (void)ctx;
    if (!el2_ans_native_window_ok(reason))
        return false;
    if (g_layout_internal && !boot_have_window()) { /* the internal Windows needs an ESP inside the window: a fresh area (Setup not run) has none */
        *reason = "no ESP in the window";
        return false;
    }
    return true;
}
#endif

/* The boot core's turn at the ANS coprocessor's RTKit mailbox (one nvme_hw_rtkit_drain: it takes nvme_hw_lock, a no-op until the controller is up).
 * The unattended and the menu internal start bring S1 up early, to test the window; the guest's EL2 tick (el2_nvme_med_tick, every vCPU) serves ANS only
 * once the guest runs, so until then the boot core does: in the settle wait, right before the jump and from the main loop. Never concurrent with the
 * tick's drain: the boot core is the guest's first vCPU and calls this only before the jump; a drain from any core is serialised by nvme_hw_lock anyway. */
void uefi_ans_service(void)
{
#ifdef NVME_MED
    nvme_hw_rtkit_drain();
#endif
}

u32 uefi_guest_cpus(void)
{
    return g_guest_cpus;
}

/* dbgcore=give: before the handoff of this launch is built, the running debug core is parked in its slot (the sideload handshake, dbg_park.S), released from the
 * reservation and started again from its slot as a guest core, so the guest has every core. The monitor on this link ends here (the console goes on: the main core's printf, and
 * the tick relay). 0 when nothing was asked or the core was given; -1 with a line when it is refused (no debug core in this boot, the core did not park, it did not start). */
static int give_dbg_core(void)
{
    enum smp_give verdict;
    int cpu, rc;

    if (g_give_lost) {
        printf("dbgcore: an earlier give left cpu17's debug core parked: reboot before the next launch\n");
        return -1;
    }
    if (!g_give_dbg)
        return 0;
    g_give_dbg = false;
    cpu = smp_dbg_cpu();
    /* Checked before the park: an early refusal for already-published or stale-session state (no monitor to bring back is no concern yet, none was asked to halt). A core that the
     * previous image handed over and this image started from its slot (the sideload chain every dev run uses) is not in the slot: it runs this image's monitor, like a cold-started
     * one, and is parked into the slot again below. alive is the spin flag the real debug core raises (a DBG_INLINE core that was never started is core_up without being alive:
     * NOT_UP); serror is the monitor's published record of a pending SError (the restart would take it and reboot: refuse, the monitor runs on). This check is only the early one:
     * sideload_park_debug_core reads the published serror_seen again after the halt, before the slot staging and the GO, and refuses with SL_PARK_SERROR if it set meanwhile (the
     * monitor resumes on the abort there). */
    {
        const volatile struct dbg_mbox *m = dbg_main_mbox();
        bool up = dbg_mbox_core_up(m);

        verdict = smp_dbg_give_check(cpu >= 0, smp_dbg_in_slot(cpu), up, up && smp_is_alive(cpu), up && m->serror_seen);
    }
    if (verdict != SMP_GIVE_OK) {
        if (cpu >= 0)
            printf("dbgcore: give refused, cpu%d: %s (dbg_state %u)\n", cpu, smp_give_reason(verdict), dbg_main_mbox() ? (unsigned)dbg_main_mbox()->dbg_state : 0u);
        else
            printf("dbgcore: give refused, %s\n", smp_give_reason(verdict));
        return -1;
    }
    rc = sideload_park_debug_core(cpu);
    if (rc == SL_PARK_SERROR) {
        printf("dbgcore: give refused, cpu%d: %s\n", cpu, smp_give_reason(SMP_GIVE_SERROR));
        return -1;
    }
    if (rc == SL_PARK_REFUSED) {
        printf("dbgcore: give refused, cpu%d did not park; the debug core and its monitor run on\n", cpu);
        return -1;
    }
    if (rc == SL_PARK_LOST) {
        g_give_lost = true;
#ifdef TICK_CONSOLE
        el2_con_relay_dbg_gone();
#endif
        printf("dbgcore: give failed, cpu%d did not confirm the park and could not be taken back: reboot\n", cpu);
        return -1;
    }
#ifdef TICK_CONSOLE
    el2_con_relay_dbg_gone(); /* the core is parked: no debug core serves the FIFO from here, the tick relay is its only writer */
#endif
    /* the park's quiesce withdrew the native TADFU window (dbg_core.c); with the core halted native_kis_launch_withdraw has nothing to ask and prints nothing, so the line the run's
     * proof wants before the jump is this one */
    native_kis_report();
    printf("native: tadfu withdrawn (launch) by the park of the debug core (dbgcore=give)\n");
    if (smp_release_dbg() != cpu) {
        g_give_lost = true;
        printf("dbgcore: give failed after the park, cpu%d cannot be released: reboot\n", cpu);
        return -1;
    }
    /* The core restarts at the reset vector and _cpu_reset_c sends it to dbg_core_entry while dbg_core_is_me() holds: forget the debug core's MPIDR (the variable lies in
     * .data.smp_shared, Device-mapped, the core reads it with its MMU off; the clean is for the symmetry with dbg_prepare) so it takes the path of a secondary: smp_secondary_entry. */
    dbg_core_mpidr = 0;
    dc_civac_range(&dbg_core_mpidr, sizeof dbg_core_mpidr);
    sysop("dsb sy");
    /* F5: the parked core's monitor cached lifeline ring lines (its console relay read them); restarted, _cpu_reset_c's printf
     * appends to the ring with the MMU off (startup.c: the non-boot printf before init_cpu) and only its stack gets the
     * cache fix of mmu_secondary_init. Clean+invalidate the ring by address from this core, as the sideload handover's
     * sl_flush_spans loop does (sideload_main.c; a set/way op would not reach this core's lines), so no dirty line it still
     * holds can later overwrite the restart's non-cacheable writes. The image spans of the handover are not needed here:
     * the give is not a handover, nothing overwrites the image non-coherently after this park, and cacheable accesses are
     * snooped in the inner-shareable domain (g4-give-parkslot.md). */
    dc_civac_range((void *)LIFELINE_LOG_BASE, LIFELINE_LOG_SIZE);
    sysop("dsb sy");
    smp_set_parked(cpu, dbg_park_slot(cpu)); /* smp_start_cpu then sends the parked core to the entry a cold secondary gets, with the go word */
    if (smp_start_released(cpu)) {
        g_give_lost = true;
        printf("dbgcore: cpu%d did not start from its park slot: reboot\n", cpu);
        return -1;
    }
    printf("dbgcore: given to the guest (cpu%d)\n", cpu);
    return 0;
}

#ifdef OB_DCPX
/* The hide plan of this launch, for the sessions that latched. */
static int dcpx_launch_hide(u64 fd_base, bool verbose)
{
    struct dcpx_range forbid[OWNED_MAX + 1];
    int nf = dcpx_forbid(fd_base, forbid);

    return nf < 0 ? -1 : dcpx_el2_hide_prepare(forbid, (u32)nf, verbose);
}
#endif

int uefi_launch(u64 fd_base, u64 fd_size, u64 entry, u64 fv_base, u64 fv_size, int mode_word)
{
    int mode = mode_word & UEFI_MODE_MASK;
#ifdef TB_DP_VIDEO
    if (dcpx_attached()) { /* launch latch (plan tb5-dp 2.6), before the debug core is given away */
        printf("uefi: launch refused: dcpext session attached, reset first\n");
        return -1;
    }
#endif
    int prepared = give_dbg_core();

    if (prepared < 0)
        return prepared;
    memdvfs_boot(); /* MEMDVFS=1: the PMC voter enables and the CLPC floor, once, before any guest code (memdvfs.h) */
    prepared = uefi_prepare(fd_base, fd_size, entry, fv_base, fv_size, mode_word);
#ifdef OB_DCPX
    /* D1: in this image the latch is the hide. The plan (the pools, every table page of the latched sessions' DARTs, their register pages) is built now, so
     * that a session that cannot be hidden refuses before anything is given away; it is built again right before the launch, after the last prepare. A session
     * latched without a complete plan refuses (R-D4). */
    if (prepared >= 0 && mode != UEFI_MODE_EL1 && dcpx_el2_latched_mask()) { /* no stage 2 on the legacy jump: nothing can be hidden */
        printf("uefi: launch refused: dcpext session latched, the legacy jump has no stage 2 to hide it (mask 0x%x)\n", dcpx_el2_latched_mask());
        return -1;
    }
    if (prepared >= 0 && mode == UEFI_MODE_EL1 && dcpx_launch_hide(fd_base, false) < 0) {
        printf("uefi: launch refused: dcpext session latched, its hide plan is not complete (mask 0x%x)\n", dcpx_el2_latched_mask());
        return -1;
    }
#endif
#ifdef OB_DCPX
    struct el2_guest_hide hide = {0};
#endif
    struct el2_guest_zc zc = {0};
    EDK2_ZC_S2 s2;
    bool zc_s2;
    u64 wb_base, wb_size;

    if (prepared < 0)
        return prepared;
    /* The device's DMA must not reach the window once the guest runs. The map's saved TCR/TTBR are the debug core's, so a withdraw it did not confirm cannot be redone from here:
     * the launch is refused, the guest does not start (a hung debug core is the maintainer's to restart; the safer side of a stale DART table under a running guest). */
    if (!native_kis_launch_withdraw())
        return -EL2_NATIVE_WITHDRAW;
#ifdef NVME_MED
    /* The mediator was prepared (by a start that tested its window, or by an earlier launch) with the ranges of the handoff of that time, and cannot be
     * prepared again. A handoff that differs now (the RAM media staged since, the GOP buffer withheld or not) would leave its DMA bounds stale. */
    if (mode == UEFI_MODE_EL1) {
        int rc = win_ranges_refuse();

        if (rc)
            return rc;
    }
#endif
    /* The zero-copy GOP is only ever chosen under OpenBoot's EL2 (uefi_prepare refuses the legacy jump once the swap
     * ran), where stage 2 can take the DCP pool from the guest. The pool must never be guest-writable while the
     * coprocessor uses it: a launch stage 2 cannot do that for is refused here, before the USB ports are handed
     * over. The pool lies in OpenBoot's heap below the UEFI window, in the DRAM map of the guest's stage 2, so it is
     * unmapped (nothing to treat as "not mapped"). */
    zc_s2 = edk2_zc_s2_plan(g_zc_fb, fd_base + g_win, g_zc_pool, g_zc_pool_size, &s2);
    if (zc_s2 && !zc_s2_ranges_ok(&s2)) {
        printf("uefi: zc: stage 2 cannot map fb [%llx, +%llx) and unmap the DCP pool [%llx, +%llx): launch refused\n",
               (unsigned long long)s2.FbBase, (unsigned long long)s2.FbSize, (unsigned long long)s2.PoolBase,
               (unsigned long long)s2.PoolSize);
        return -EL2_OVERLAP;
    }
#ifdef USBPT_PROBE
    usbpt_probe_run(g_xhci_ports, fd_base, g_win);
#endif
#ifdef USBPT
    if (mode != UEFI_MODE_EL1 || !debug_layout())
        printf("usbpt: off (no debug handoff)\n");
#endif
    if (debug_layout()) {
        int rc = hand_over_usb_ports(fd_base, fd_size, entry, fv_base, fv_size, mode_word);
        if (rc < 0)
            return rc;
    }
#ifdef NVME_MED
    /* The hand-over prepares a third time when a port was dropped: the handoff that is jumped with is that one, so it is compared too. */
    if (mode == UEFI_MODE_EL1) {
        int rc = win_ranges_refuse();

        if (rc)
            return rc;
    }
#endif
    /* The trackpad/keyboard driver gets its bounded settle here, before the FD clean and the last prints. Only an EL1 launch
     * can hand it to an input core (input_handover), so any other launch must not wait for it. */
    if (mode == UEFI_MODE_EL1) {
        int rc;

        input_settle(INPUT_SETTLE_MS, uefi_ans_service);
        /* The settle runs the driver, which may allocate: the heap can have grown into a window the first check found clear. */
        rc = el2_clear_of_window(fd_base, g_win);
        if (rc)
            return rc;
        rc = uefi_add_mtp_records();
        if (rc)
            return rc;
    }
    /* After the re-prepare above, which may have changed what draws the GOP: the stage-2 ranges follow the handoff
     * that is jumped with. (Before the zero-copy work these were read at the el2_guest_launch_uefi call.) */
    wb_base = g_fb_shadow;
    wb_size = g_fb_shadow ? fd_base + g_win - g_fb_shadow : 0;
    /* The pool goes whenever dcp_zc brought one up (fb_size 0 on the fallback: no non-cacheable buffer). */
    zc_s2 = edk2_zc_s2_plan(g_zc_fb, fd_base + g_win, g_zc_pool, g_zc_pool_size, &s2);
    if (zc_s2)
        zc = (struct el2_guest_zc){s2.FbBase, s2.FbSize, s2.PoolBase, s2.PoolSize};
#ifdef ZC_S2_WB
    /* A/B for the freshness gate: the buffer Normal write-back (FWB) instead of non-cacheable. Never both. */
    if (g_zc_fb && s2_fwb()) {
        wb_base = zc.fb_base;
        wb_size = zc.fb_size;
        zc.fb_size = 0;
    }
#endif

    /* The FD may sit dirty in another core's cache (an RSP write from the debug core), so clean
     * and invalidate: an invalidate-only pass would discard those bytes. */
    dc_civac_range((void *)fd_base, fd_size);
    asm volatile("isb" ::: "memory");

    /* Black-screen marker: proves the jump happened even if SEC hangs early. */
    {
        const struct boot_video *video = &cur_boot_args.video;
        volatile u32 *fb = (volatile u32 *)(uintptr_t)video->base;
        u64 npix = video->stride / 4 * video->height;
        for (u64 i = 0; i < npix; i++)
            fb[i] = 0;
    }

    /* The zero-copy buffer starts opaque black (0xff000000: the alpha byte the DCP reads is set), again: prepare filled
     * it before the swap, and UEFI's pre-launch writes may have landed since. Cleaned AND invalidated (fb_fill_black).
     * The mailbox tells the monitor where it is. */
    if (g_zc_fb) {
        volatile struct dbg_mbox *mb = dbg_main_mbox();

        fb_fill_black(g_zc_fb, ((const OPENBOOT_UEFI_HANDOFF *)g_handoff)->FrameBufferSize);
        if (mb) {
            mb->zc_fb = g_zc_fb;
            mb->zc_state = 1;
        }
    }

    /* The shadow starts black and clean: a dirty zero line evicted later would land over UEFI's
     * pixels. Only then does the debug core convert it into the scanout. It refuses a stride below
     * width * 4 or a width that is not 16 pixels a line, and the panel then stays black.
     * Nothing that can fail comes after this. */
    if (g_fb_shadow) {
        volatile struct dbg_mbox *mb = dbg_main_mbox();
        u64 size = ((const OPENBOOT_UEFI_HANDOFF *)g_handoff)->FrameBufferSize;

        memset((void *)(uintptr_t)g_fb_shadow, 0, size);
        dc_civac_range((void *)(uintptr_t)g_fb_shadow, size);
        asm volatile("dsb sy" ::: "memory");
        if (mb)
            mb->fb_shadow = g_fb_shadow;
    }

    {
        const OPENBOOT_UEFI_HANDOFF *built = (const void *)g_handoff;
        printf("uefi: jumping to %llx, handoff ok at %llx total=%u crc=%08x aic=%llx psci=%u\n",
               (unsigned long long)entry, (unsigned long long)(uintptr_t)g_handoff, built->TotalSize,
               built->HandoffCrc32, (unsigned long long)built->AicBase, built->PsciConduit);
#ifdef PMU_RTC
        rtc_report(built);
#endif

        const OPENBOOT_DISPLAY_EXTENSION *display = edk2_handoff_display(built);
        if (display)
            printf("uefi: edid %u.%03u ppi (%s) %ux%u mm\n", display->MilliPpi / 1000, display->MilliPpi % 1000,
                   (display->Flags & OPENBOOT_DISPLAY_PPI_FROM_ADT) ? "adt" : "fallback", display->WidthMm,
                   display->HeightMm);
        else
            printf("uefi: edid none\n");

        if (mode == UEFI_MODE_EL1)
            el2_guest_s2_pool_print();
#ifdef USBPT
        if (mode == UEFI_MODE_EL1)
            el2_usbpt_report();
#endif
        printf("el2: guest cpus %u (debug cpu%d, service cpu%d)\n", g_guest_cpus, g_guest_dbg_cpu, g_guest_svc_cpu);
        if (g_debug_mpidr)
            printf("uefi: debug cpu%d mpidr 0x%06lx\n", g_guest_dbg_cpu, g_debug_mpidr);

        /* The driver is quiet and polled by another core from here: the last input line the console shows. */
        int svc = input_handover(mode == UEFI_MODE_EL1);
        (void)svc; /* used only by the SMC_INIT_PROBE call below */

#ifdef SMC_TELEM
        if (mode == UEFI_MODE_EL1)
            el2_smct_prepare(); /* before cpuperf_boot: it hands the instance to the guard's host */
#endif
#ifdef CPUPERF_CPPC
        /* before cpuperf_boot: the policy takes the CPPC source (el2_cppc_src) when it is built, and the service core may poll at once after it */
        if (mode == UEFI_MODE_EL1)
            el2_cppc_prepare(g_guest_cpus);
#endif
#if defined(SMC_INIT_PROBE)
        /* After input_handover: a service core is present only when this is an EL1 launch and input_handover returned >= 0
         * (the core is started and answered); a picked core (g_guest_svc_cpu >= 0) is not enough (T13 review M1).
         * H1/H2: bounded SMC init and, with SMC_KEY_PROBE, the read-only key walk, on the boot core
         * before the guest is entered. Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2 (ACPI
         * CPPC with EL2-backed registers), later a native Windows driver. In a tick-host image (design.md section 26) the
         * runtime host is every vCPU's tick, present with any EL1 launch (cpuperf_host_running). */
        cpuperf_boot(cpuperf_host_running(CPUPERF_TICK_HOSTED, mode == UEFI_MODE_EL1, svc));
#endif
#ifdef WLAN_BOOT
        /* the N1 module's power and link, while the SMC session is open and no vCPU runs; its firmware comes later from the guest (wlan_boot.h) */
        if (mode == UEFI_MODE_EL1)
            wlan_boot_launch(dbg_main_mbox());
#endif
#if defined(CPUPERF_GUARD)
        /* the status page of `monitor cpuperf`, as el2_vcpus: its fields first, then the address */
        {
            volatile struct dbg_mbox *mb = dbg_main_mbox();
            u64 page = cpuperf_status_addr();

            if (mb && page) {
                __atomic_thread_fence(__ATOMIC_RELEASE);
                mb->cpuperf_status = page;
            }
        }
#endif
#ifdef SMC_TELEM
        /* the telemetry page of `monitor power`: el2_smct_prepare filled its header, then the address */
        {
            volatile struct dbg_mbox *mb = dbg_main_mbox();
            u64 page = el2_smct_page_addr();

            if (mb && page) {
                __atomic_thread_fence(__ATOMIC_RELEASE);
                mb->smc_telem = page;
                mb->floor_lease = el2_floor_lease_addr();
            }
        }
#ifdef AGX_GUEST
        el2_floor_lease_prepare(g_agx_persist_base, g_agx_persist_size); /* the pool of the hand-over; before the guest runs */
#endif
#endif
    }

    if (mode == UEFI_MODE_EL1) {
        volatile struct dbg_mbox *mb = dbg_main_mbox();

        printf("uefi: el1 under el2, el2=%llx pcs=%llx policy=%lx\n", (unsigned long long)(uintptr_t)&el2_state,
               (unsigned long long)(uintptr_t)&el2_state.pcs, EL2_GUEST_POLICY);
        /* the mailbox is write-back memory: written before the clean below */
        if (mb)
            mb->el2_status = (u64)(uintptr_t)&el2_state.status;
        /* the per-vCPU rows of `monitor el2cpus`: static .bss, written from the launch on; the address first, then the count */
        if (mb) {
            mb->el2_vcpus = (u64)(uintptr_t)el2_vcpu_sums;
            mb->el2_vregs = (u64)(uintptr_t)el2_vcpu_regs_rows;
            mb->el2_lat = (u64)(uintptr_t)el2_lat_rows;
            mb->el2_vgic = (u64)(uintptr_t)&el2_vm.vgic;
            __atomic_thread_fence(__ATOMIC_RELEASE);
            mb->el2_vcpu_count = el2_guest_cpus();
        }
        /* Not gated on SERVICED: a core that answered late still turns SERVICED after the jump; a ring that never fills
         * only costs one load per poll. */
        {
            struct input_status *keys = ui_mtp_input();

            const OPENBOOT_UEFI_HANDOFF *built = (const void *)g_handoff;

            el2_vxhci_prepare(built->SystemMemoryBase, built->SystemMemorySize,
                              keys && keys->magic == INPUT_STATUS_MAGIC ? keys : NULL);
#ifdef KD_VUART
            el2_kdvuart_prepare(); /* the guest's debug UART: a stage-2 window, no handoff dependency beyond the DBG2/serial record */
#endif
        }
    }

    /* S1: the banner, the read-only probe and, in a halting or NVME_MED image, the proven nvme_init, Identify NS and the GPT check.
     * An NVME_PROBE_ONLY or NVME_S1_HALT image parks here: EDK2 never runs in that boot. */
#ifdef NVME_MED
    if (!nvme_s1_bringup() && mode == UEFI_MODE_EL1)
        nvme_s1_dead_park();
#else
    nvme_s1_bringup();
#endif
#ifdef ANS_NATIVE
    if (mode == UEFI_MODE_EL1) {
        el2_ans_native_prepare(); /* the info page from S1's Identify and the slot-derived window; a dead S1 leaves it without a magic */
        boot_esp_settle();
    }
#endif
#ifdef NVME_BENCH
    {
        const OPENBOOT_UEFI_HANDOFF *built = (const void *)g_handoff;

        nvme_bench_run(built->SystemMemoryBase, built->SystemMemorySize);
    }
#endif
#ifdef NVME_HANDOFF_PROBE
    nvme_handoff_probe_run();
#endif
    nvme_s1_halt();

#ifdef NVME_MED
    /* once per boot: an unattended or menu start of the internal disk already did it, to test the window before it launched */
    if (mode == UEFI_MODE_EL1)
        boot_window_once(&g_window_done, window_prepare_raw, NULL);
#endif

#ifdef OB_DCPX
    /* The final plan (it prints in verbose mode and writes the plan state), built here: after this point the hand-over has started and nothing may print or
     * refuse any more. The pools and the DART tables do not change after attach_all; the apply re-checks the latched mask (R-D4). */
    if (mode == UEFI_MODE_EL1 && dcpx_launch_hide(fd_base, true) < 0) {
        printf("uefi: launch refused: dcpext session latched, its hide plan is not complete (mask 0x%x)\n", dcpx_el2_latched_mask());
        return -1;
    }
#endif

    /* Snapshot the log onto the SSD before the jump. */
    lifeline_disk_sync(0);
#ifdef ANS_NATIVE
    /* EL2's last access to the ANS in this boot: the guest's drivers start it themselves from the QUIESCE state */
    if (mode == UEFI_MODE_EL1)
        el2_ans_native_release();
#endif

    /* The vANS may have been brought up long ago by an early start, and its coprocessor has had no servicer since the last pass above: one more turn
     * right before the guest, whose EL2 tick serves it from its first exit on. */
    uefi_ans_service();

    hpm_arm_leave_hold(); /* a port configuration the role fix changed for a forced re-attach goes back before the OS owns the port */
#ifdef TB_SVC_PWR
    tbsvc_irq_el2_init(g_handoff); /* the TB forwarder rows of the type-23 plan (masked until the guest enables their SPI) and the HPM event path */
    tbsvc_hpm_el2_init(); /* TB_HPM_GET: pre-launch read of the data-status word of ports 2 and 3 (reads only) */
    tbsvc_dart_el2_init(); /* TB_DART: binds dart-apciec1 / dart-apciec2 to usbpt's identity table; the guest may INSTALL only once the launch isolated the DART (P2c step 4) */
    tbsvc_rc_el2_init(); /* TB_RC (the PCIe gate and the MSI side of apciec1 / apciec2) and the page-0 traps; after TB_DART's init, which supplies the bound SIDs */
    tbsvc_pwr_el2_init(); /* TB_PWR tables after the last pre-launch PMGR change (el2_usbpt_install, usbpt_probe_run); prints, so before the stage below */
#endif

    /* Before the MMU goes off: the mailbox is write-back memory. */
    dbg_main_set_stage(DBG_STAGE_IN_UEFI);

    /* SEC reads the handoff and appends to the ring with the MMU off (uncached). A dirty line left
     * here would later be evicted over SEC's bytes. Nothing may print or write either after this. */
#ifdef AGX_GUEST
    if (g_agx_persist_size != 0) { /* the driver's persistent pool starts empty at every VM start: a stale descriptor can only come from the driver itself */
        memset((void *)(uintptr_t)g_agx_persist_base, 0, (size_t)g_agx_persist_size);
        dc_civac_range((void *)(uintptr_t)g_agx_persist_base, (size_t)g_agx_persist_size);
    }
#endif
    dc_civac_range(g_handoff, sizeof(g_handoff));
    dc_civac_range((void *)LIFELINE_REGION_BASE, LIFELINE_REGION_SIZE);
    asm volatile("dsb sy" ::: "memory");

#ifdef OB_DCPX
    if (mode == UEFI_MODE_EL1)
        hide.plan = dcpx_el2_hide_get(); /* built above, before the hand-over; only the pointer is passed now */
#endif
    g_launched = true;
    /* OpenBoot's EL2 stays resident: the MMU stays on, SEC starts at EL1 with its own off. */
    if (mode == UEFI_MODE_EL1)
        el2_guest_launch_uefi(entry, (u64)(uintptr_t)g_handoff, fd_base + UEFI_STACK_OFF + UEFI_STACK_SIZE,
                              wb_base, wb_size, zc_s2 ? &zc : NULL
#ifdef OB_DCPX
                              , &hide
#endif
                              );

    /*
     * EDK II SEC expects to start with the MMU off (the standard raw
     * platform entry contract).  Our identity map makes VA==PA, so
     * disabling translation is safe and lets ArmConfigureMmu build its
     * own tables from a clean state.
     */
    asm volatile("mrs x9, SCTLR_EL2\n"
                 "bic x9, x9, #1\n"
                 "msr SCTLR_EL2, x9\n"
                 "isb\n"
                 "tlbi alle2\n"
                 "dsb sy\n" ::: "x9", "memory");
    asm volatile("msr DAIFSet, #0xf" ::: "memory");
    ((void (*)(void *))entry)(g_handoff);
    return 0;
}

/* stage-fd.py wrote the window through m1n1 before the chainload: clean and invalidate the two header lines the way
 * uefi_launch does for the whole FD, then read them */
static void read_fd_heads(u8 *fd, u8 *fv, void *ctx)
{
    const u64 *base = ctx;

    dc_civac_range((void *)base[0], UEFI_FD_HEADER_BYTES);
    dc_civac_range((void *)base[1], UEFI_FV_HEADER_BYTES);
    asm volatile("dsb sy\n\tisb" ::: "memory");
    memcpy(fd, (const void *)base[0], UEFI_FD_HEADER_BYTES);
    memcpy(fv, (const void *)base[1], UEFI_FV_HEADER_BYTES);
}

bool uefi_fd_base_is_free_ram(u64 fd_base)
{
    return uefi_window_policy(fd_base, ram_window(fd_base)) != 0;
}

const char *uefi_entry_for(u64 requested, u64 fd_base, u64 fd_size, u64 fv_base, u64 fv_size, u64 *entry)
{
    u64 base[2] = {fd_base, fv_base};

    /* the same RAM test uefi_prepare applies, before anything reads fd_base or fv_base */
    return uefi_launch_entry(requested, !requested && uefi_window_policy(fd_base, ram_window(fd_base)), read_fd_heads,
                             base, fd_base, fd_size, fv_base, fv_size, entry);
}

/* A launch that comes back leaves no choice behind: a later `uefi launch` of a monitor host must not build its record from it. */
static void forget_boot_choice(void)
{
    g_boot_target_set = g_boot_chosen = false;
    memset(g_boot_esp, 0, 16);
    memset(g_boot_loader, 0, sizeof g_boot_loader);
}

/* The policy of one monitor command (`uefi prepare` / `uefi launch` with target=): the layout gets a boot-policy record for it. NULL: none, which also
 * drops whatever an earlier command left. cmd_uefi sets it before the prepare and clears it when the command is over, so it never reaches another boot. */
void uefi_set_monitor_policy(const struct boot_launch_policy *p)
{
    char g[37];

    forget_boot_choice();
    if (!p)
        return;
    g_boot_target = p->target;
    g_boot_target_set = g_boot_chosen = true;
    memcpy(g_boot_esp, p->esp, 16);
    memcpy(g_boot_loader, p->loader, sizeof g_boot_loader);
    if (p->has_esp)
        ob_guid_to_text(p->esp, g);
    else
        g[0] = '0', g[1] = 0;
    printf("uefi: boot policy from the monitor: target=%s esp=%s loader=%s\n",
           p->target == OPENBOOT_BOOT_TARGET_REMOVABLE ? "removable" : p->target == OPENBOOT_BOOT_TARGET_INTERNAL ? "internal" : "auto", g,
           p->loader[0] ? (const char *)p->loader : "0");
}

/* One start from the menu: what the chosen entry names, and the launch the two ways of starting it share. */
struct menu_start {
    u32 target;
    const u8 *esp;
    u64 entry;
};

#if defined(NVME_MED) || defined(ANS_NATIVE)
static int menu_prepare(void *ctx)
{
    const struct menu_start *m = ctx;

    return uefi_prepare(OB_FD_BASE, UEFI_FD_SIZE_DEFAULT, m->entry, OB_FV_BASE, UEFI_FV_SIZE_DEFAULT, UEFI_MODE_EL1);
}
#endif

static int menu_launch(void *ctx, int prepared)
{
    const struct menu_start *m = ctx;
    char msg[96];
    int rc;

    (void)prepared;
    g_boot_target = m->target;
    g_boot_target_set = g_boot_chosen = true;
    memcpy(g_boot_esp, m->esp, 16);
    snprintf(msg, sizeof(msg), "launching UEFI FD at %llx, target %u", (unsigned long long)OB_FD_BASE, m->target);
    ui_log(UIL_INFO, "boot", msg);
    rc = uefi_launch(OB_FD_BASE, UEFI_FD_SIZE_DEFAULT, m->entry, OB_FV_BASE, UEFI_FV_SIZE_DEFAULT, UEFI_MODE_EL1);
    forget_boot_choice(); /* only a refused launch returns */
    if (rc) {
        snprintf(msg, sizeof(msg), "handoff build failed: %d (FD not loaded?)", rc);
        ui_log(UIL_ERROR, "boot", msg);
    }
    return rc;
}

/* Boot-UI integration (the Boot page's entries, ob_menu.h): an entry that boots firmware launches the FD at the default base with the
 * record its kind names (Windows: INTERNAL, USB: REMOVABLE, Firmware menu: MENU); "macOS" writes the one-shot alt-boot-volume and reboots
 * (bootmac_ui.c). The firmware boots only what the record names. */
int ui_boot_hook(int idx)
{
    char msg[96];
    struct ob_entry e = {.kind = (u8)idx, .present = ui_m.entries[idx].enabled != 0};
    u32 target = 0;
    u8 esp[16];
    u64 entry = 0;
    const char *why;
    struct menu_start mc;

    for (int i = 0; i < 16; i++)
        e.esp[i] = ui_m.entries[idx].esp[i];
    switch (ob_menu_start(&e, &target, esp)) {
        case OBS_MACOS:
            return bootmac_ui_restart();
        case OBS_FIRMWARE:
            break;
        default:
            if (e.kind == OBE_USB)
                ui_log(UIL_WARN, "boot", "USB entry not started: the stick's partition GUID is unknown, so it cannot be told from another stick");
            return -1;
    }
    if (g_preparing) {
        ui_log(UIL_WARN, "boot", "launch refused: media load in progress");
        return 0;
    }
    why = uefi_entry_for(0, OB_FD_BASE, UEFI_FD_SIZE_DEFAULT, OB_FV_BASE, UEFI_FV_SIZE_DEFAULT, &entry);
    if (why) {
        snprintf(msg, sizeof(msg), "launch refused: %s", why);
        ui_log(UIL_ERROR, "boot", msg);
        return 0;
    }
    mc.target = target;
    mc.esp = esp;
    mc.entry = entry;
#if defined(NVME_MED) || defined(ANS_NATIVE)
    if (target == OPENBOOT_BOOT_TARGET_INTERNAL) { /* the internal ESP only on a disk whose layout the audit accepted, as an unattended start */
        const char *reason = "";
        int prc = 0;
        struct boot_start_ops ops = {&mc, menu_prepare, start_window_prepare, start_window_ok, menu_launch};

        switch (boot_start(&ops, true, &prc, &reason)) {
            case BOOT_START_PREPARE_FAILED:
                ui_log(UIL_ERROR, "boot", "launch refused: prepare failed");
                break;
            case BOOT_START_WINDOW_REFUSED:
                snprintf(msg, sizeof(msg), "launch refused: window %s", reason && *reason ? reason : "not ok");
                ui_log(UIL_ERROR, "boot", msg);
                ui_boot_show_accept(); /* only when the live GPT differs from the slot in the Apple entries and every other rule passes */
                break;
            default:
                break;
        }
        return 0;
    }
#endif
    menu_launch(&mc, 0);
    return 0;
}

/* The menu's NVRAM settings: the ones of this boot with this boot's writes applied, and the one writer. */
const struct ob_accept *ui_boot_accept(void)
{
    return obslot_boot_hw_accept();
}

const struct ob_settings *ui_boot_settings(void)
{
    return ob_settings_now();
}

bool ui_boot_win_esp(u8 esp[16])
{
    /* the entry exists when the build can serve a window; its ESP is found in this boot's window at the start (nothing is compiled in, so there is none to show here) */
    memset(esp, 0, 16);
    return BOOT_CAN_WINDOW;
}

int ui_settings_write(const struct nvb_var *vars, u32 n, char *why, u32 cap)
{
    static char out[1200]; /* the writer's plan and result lines: they go to the console, the last one to the log */
    const char *line = out, *p;
    int rc = ob_settings_commit(vars, n, 0, true, out, sizeof out);

    for (p = out; *p;) { /* debug_printf cuts a call at 511 bytes: out line by line */
        size_t len = 0;

        while (p[len] && p[len] != '\n')
            len++;
        printf("%.*s\n", (int)len, p);
        if (len)
            line = p;
        p += len + (p[len] == '\n');
    }
    if (rc != OBW_OK && rc != OBW_NOOP) {
        size_t len = 0;

        if (!strncmp(line, "obset: REFUSED: ", 16))
            line += 16;
        while (line[len] && line[len] != '\n' && len + 1 < cap)
            len++;
        memcpy(why, line, len);
        why[len] = 0;
    }
    return rc == OBW_OK ? UIW_OK : rc == OBW_NOOP ? UIW_NOOP : rc == OBW_STOP || rc == OBW_REFUSED ? UIW_REFUSED : UIW_FAILED;
}

#if defined(NVME_MED) || defined(ANS_NATIVE)
#define BOOT_NEEDS_WINDOW_CHECK true
#else
#define BOOT_NEEDS_WINDOW_CHECK false
#endif

static int auto_prepare(void *ctx)
{
    return uefi_prepare(OB_FD_BASE, UEFI_FD_SIZE_DEFAULT, *(const u64 *)ctx, OB_FV_BASE, UEFI_FV_SIZE_DEFAULT, UEFI_MODE_EL1);
}

static int auto_launch(void *ctx, int prepared)
{
    u64 entry = *(const u64 *)ctx;

    printf("boot: autoboot target=%u fd=%llx entry=%llx fv=%llx handoff=%u bytes\n", g_boot_target, (unsigned long long)OB_FD_BASE,
           (unsigned long long)entry, (unsigned long long)OB_FV_BASE, prepared);
    /* as cmd_uefi does: a mailbox post that arrives from here on is refused, not left unanswered */
    dbg_main_set_stage(DBG_STAGE_LAUNCHING);
    return uefi_launch(OB_FD_BASE, UEFI_FD_SIZE_DEFAULT, entry, OB_FV_BASE, UEFI_FV_SIZE_DEFAULT, UEFI_MODE_EL1);
}

/* The monitor's `uefi prepare` + `uefi launch` at the default window, without the host, with the target in the layout. The entry is the one the FD
 * names at FD+4. A refusal says why on the console and returns its code; the main loop stays, which is the menu. */
int uefi_autoboot(u32 target, const u8 esp[16], bool chosen)
{
    const char *why;
    u64 entry = 0;
    int rc;

    /* an unattended start needs the mediated window (its ESP is found in it at the start): without them the guest would get the real ANS and a generic ranking */
    if (!BOOT_CAN_WINDOW) {
        printf("boot: refused -3 window this image has no vANS window\n");
        boot_fail_report(BOOT_E1_NO_TARGET, "no vANS window");
        return -3;
    }
    g_boot_target = target;
    g_boot_target_set = true;
    g_boot_chosen = chosen;
    memcpy(g_boot_esp, esp, 16);
    why = uefi_entry_for(0, OB_FD_BASE, UEFI_FD_SIZE_DEFAULT, OB_FV_BASE, UEFI_FV_SIZE_DEFAULT, &entry);
    if (why) {
        forget_boot_choice();
        printf("boot: refused -1 %s\n", why);
        boot_fail_report(BOOT_E6_FD_BAD, why);
        return -1;
    }
    {
        struct boot_start_ops ops = {&entry, auto_prepare, NULL, NULL, auto_launch};
        const char *reason = "";

#if defined(NVME_MED) || defined(ANS_NATIVE)
        /* the window is prepared, then tested: the disk's GPT is only read by the S1 bring-up that prepares it (uefi_launch would do that too late) */
        ops.window_prepare = auto_window_prepare;
        ops.window_ok = start_window_ok;
#endif
        switch (boot_start(&ops, BOOT_NEEDS_WINDOW_CHECK, &rc, &reason)) {
            case BOOT_START_PREPARE_FAILED:
                forget_boot_choice();
                printf("boot: refused -2 prepare failed (%d)\n", rc);
                boot_fail_report(BOOT_E6_FD_BAD, "prepare failed");
                return -2;
            case BOOT_START_WINDOW_REFUSED:
                forget_boot_choice();
                printf("boot: refused -3 window %s\n", reason && *reason ? reason : "not ok (no reason given)");
                boot_fail_report(BOOT_E1_NO_TARGET, reason && *reason ? reason : "window not ok");
                return -3;
            default:
                break;
        }
    }
    dbg_main_set_stage(DBG_STAGE_MAINLOOP);
    forget_boot_choice();
    printf("boot: refused -4 the launch returned\n");
    boot_fail_report(BOOT_E6_FD_BAD, "the launch returned");
    return -4;
}

/* The one timer. t0 is the first pass of the main loop; the launch is evaluated once, at boot_launch_at_ms() or as soon as Space is seen. */
static bool g_ab_armed, g_ab_done;
static u64 g_ab_t0;

static u32 ab_now_ms(void)
{
    return (u32)ticks_to_msecs(get_ticks() - g_ab_t0);
}

static u32 ab_launch_at_ms(void)
{
    u64 kt = ui_mtp_kbd_ready_ticks();

    return boot_launch_at_ms(kt != 0, kt > g_ab_t0 ? (u32)ticks_to_msecs(kt - g_ab_t0) : 0,
                             uefi_boot_uses_settings() ? ob_settings_now()->timeout_s : 0);
}

/* The Boot page's number: only for an autoboot of the stored default (a held resume starts without a page). The policy is asked at most every 100 ms. */
bool ui_boot_countdown(u32 *left_ms, u32 *total_ms)
{
    static u32 at_ms, shown;
    static bool on;
    struct boot_in in;
    struct boot_out out;
    char boot[16], tgt[16];
    u32 now;

    if (!g_ab_armed || g_ab_done || !uefi_boot_uses_settings())
        return false;
    now = ab_now_ms();
    if (!shown || now / 100 != shown / 100 || ui_hold_key_seen()) {
        shown = now ? now : 1;
        boot_inputs(&in, boot, tgt, sizeof boot);
        boot_policy(&in, &out);
        on = out.action == BOOT_AUTOBOOT;
        at_ms = ab_launch_at_ms();
    }
    if (!on)
        return false;
    *total_ms = at_ms;
    *left_ms = now < at_ms ? at_ms - now : 0;
    return true;
}

/* The one evaluation of the boot policy has happened (the autoboot started, or the menu was decided and said why): the sideload gate's input. */
bool uefi_autoboot_decided(void)
{
    return g_ab_done;
}

bool uefi_boot_auto(void)
{
    if (hold_verdict != HOLD_DEBUG)
        return false;
    g_debug_released = true;
    g_ab_done = false; /* the poll ended once with the hold's menu verdict: it runs again from a fresh t0, the usual delay */
    g_ab_armed = false;
    return true;
}

void uefi_autoboot_poll(void)
{
    struct boot_in in;
    struct boot_out out;
    char boot[16], tgt[16], why[96];

    if (g_ab_done)
        return;
    if (!g_ab_armed) {
        g_ab_armed = true;
        g_ab_t0 = get_ticks();
        return;
    }
    if (!ui_hold_key_seen() && ab_now_ms() < ab_launch_at_ms())
        return;
    g_ab_done = true;
    boot_inputs(&in, boot, tgt, sizeof boot);
    boot_policy(&in, &out);
    if (out.action != BOOT_AUTOBOOT) {
        printf("boot: policy menu code=%u why=%u\n", out.code, out.why);
        if (out.code == BOOT_CODE_NO_FD)
            boot_fail_report(BOOT_E6_FD_BAD, "embedded FD bad");
        else if (boot_why_text(out.why, in.use_settings ? in.set->fail_code : 0, in.fails, why, sizeof why))
            ui_boot_note_why(why);
        return;
    }
    if (in.use_settings && out.entry == OBE_MACOS) {
        /* An unattended NVRAM write (docs-src/boot/menu-and-settings.md; boot_policy only gets here in an OB_SETTINGS_WRITE build). Nothing counts it: OpenBoot cannot
         * observe whether macOS came up, so there is no limit; Space at power-on is the way out. */
        bootmac_ui_restart(); /* the menu entry's own one-shot, nothing more; a refusal is a ui_log line and the menu stays */
        return;
    }
    printf("boot: policy autoboot target=%u\n", out.target);
    uefi_autoboot(out.target, out.esp, in.use_settings);
}
