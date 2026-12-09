// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <PiDxe.h>
#include <Library/OpenBootHandoffLib.h>
#include "../../openboot/src/edk2_handoff.h"
#include "../../openboot/src/psci.h"

int boot_cpu_idx;
static UINT32 aic_mmio[0x4000];
#define AIC_TEST_BASE 0x280400000ULL

UINT32 read32(UINT64 address)
{
    UINT64 offset = address - AIC_TEST_BASE;
    assert(address >= AIC_TEST_BASE && offset < 0x1cc000);
    if ((offset == 4) || (offset == 0xc))
        return 0x800;
    return aic_mmio[offset / 4];
}

u64 smp_get_release_addr(int cpu)
{
    return 0x80010000ULL + (UINTN)cpu * 0x40;
}

/* The real architectural MPIDRs the started cores write into the spin table, MPIDR_EL1 & 0xFFFFFF as
 * smp.c stores them, so psci_register_cpu takes the same value (the ADT `reg`
 * values 0/1/2 are not MPIDRs and must never be published): the boot core first, then the
 * cluster cores with distinct Aff0, cpu17 the debug core. */
static UINT64 test_mpidr(int cpu)
{
    static const UINT64 mpidr[18] = {
        0x040000ULL, 0x040001ULL, 0x040002ULL, 0x040003ULL, 0x040004ULL, 0x040005ULL,
        0x000100ULL, 0x000101ULL, 0x000102ULL, 0x000103ULL, 0x000104ULL, 0x000105ULL, /* cluster 1: Aff2 not measured */
        0x010200ULL, 0x010201ULL, 0x010202ULL, 0x010203ULL, 0x010204ULL, 0x010205ULL,
    };

    return cpu >= 0 && cpu < 18 ? mpidr[cpu] : 0;
}

static int test_mpidr_missing_cpu = -1;

u64 smp_get_mpidr(int cpu)
{
    if (cpu == test_mpidr_missing_cpu)
        return 0; /* a core that never started has no real MPIDR */
    return test_mpidr(cpu);
}

static void *read_adt(size_t *size)
{
    const char *path = getenv("OPENBOOT_RUNTIME_ADT");
    FILE *file;
    void *data;
    if (!path)
        path = "<repo>/out/adt.runtime.bin";
    file = fopen(path, "rb");
    if (!file) {
        /* The runtime ADT dump is an maintainer-host fixture; without it (other
         * hosts, fresh clones) nothing below can run. Skip, do not fail. */
        printf("test_handoff_producer: SKIP (no runtime ADT at %s)\n", path);
        exit(0);
    }
    assert(fseek(file, 0, SEEK_END) == 0);
    long length = ftell(file);
    assert(length > 0);
    assert(fseek(file, 0, SEEK_SET) == 0);
    data = malloc((size_t)length);
    assert(data != NULL);
    assert(fread(data, 1, (size_t)length, file) == (size_t)length);
    fclose(file);
    *size = (size_t)length;
    return data;
}

static void layout_init(EDK2_HANDOFF_LAYOUT *layout,
                        CONST OPENBOOT_RUNTIME_DESCRIPTOR *runtime,
                        CONST OPENBOOT_NVME_FIRMWARE_PAIR *pairs)
{
    memset(layout, 0, sizeof(*layout));
    layout->Version = EDK2_HANDOFF_PRODUCER_VERSION;
    layout->Size = sizeof(*layout);
    layout->Core.FirmwareBase = 0x100000000ULL;
    layout->Core.FirmwareSize = 0x800000;
    layout->Core.FvBase = layout->Core.FirmwareBase + 0x20000;
    layout->Core.FvSize = 0x7e0000;
    layout->Core.SystemMemoryBase = layout->Core.FirmwareBase;
    layout->Core.SystemMemorySize = 0x4000000;
    layout->Core.UefiMemoryBase = layout->Core.FirmwareBase + 0x800000;
    layout->Core.UefiMemorySize = 0x2000000;
    layout->Core.StackBase = layout->Core.UefiMemoryBase + 0x1000000;
    layout->Core.StackSize = 0x40000;
    layout->RuntimeDescriptors = runtime;
    layout->RuntimeDescriptorCount = 3;
    layout->FirmwarePairs = pairs;
    layout->FirmwarePairCount = 1;
    layout->RtcCounterValue = 0x123456;
    layout->XhciPorts = 0x7;
    layout->GuestCpuCount = 18;
    layout->ServiceCpuIndex = -1;
}

/* Fills the debug fields the way uefi_prepare does: usb-drd0 and cpus/cpu17 are stage-1's. */
static void debug_layout(EDK2_HANDOFF_LAYOUT *l)
{
    l->Flags |= EDK2_HANDOFF_LAYOUT_DEBUG;
    l->DebugCpuIndex = 17;
    l->DebugCpuMpidr = 0x010205; /* what the debug core measured (dbg_core_hw_mpidr) */
    l->GuestCpuCount = 17;
    l->DebugPort = 0;
    l->XhciPorts = 0x7 & ~1u;
    l->DebugRangeCount = 3;
    l->DebugRanges[0] = (OPENBOOT_DEBUG_RANGE){0x10023000000ULL, 0x400000};   /* DBG region */
    l->DebugRanges[1] = (OPENBOOT_DEBUG_RANGE){0x10004000000ULL, 0x200000};   /* image */
    l->DebugRanges[2] = (OPENBOOT_DEBUG_RANGE){0x100055cc000ULL, 0x1000000};  /* heap */
}

static UINTN xhci_records(CONST OPENBOOT_UEFI_HANDOFF *handoff, OPENBOOT_XHCI_EXTENSION *x[8])
{
    UINTN n = 0;
    for (CONST OPENBOOT_EXTENSION_HEADER *h = NULL;
         (h = OpenBootHandoffFindNextExtension(handoff, OPENBOOT_EXT_XHCI, h)) != NULL;)
        x[n++] = (VOID *)h;
    return n;
}

/* The validator CRCs through TotalSize: reseal after editing a record in place. */
static UINT32 crc_update(UINT32 crc, CONST UINT8 *data, UINTN size)
{
    for (UINTN i = 0; i < size; i++) {
        crc ^= data[i];
        for (UINTN bit = 0; bit < 8; bit++)
            crc = (crc >> 1) ^ (0xedb88320U & (0U - (crc & 1U)));
    }
    return ~crc;
}

static void reseal(OPENBOOT_UEFI_HANDOFF *h)
{
    UINT32 crc = crc_update(~0U, (CONST UINT8 *)h, OFFSET_OF(OPENBOOT_UEFI_HANDOFF, HandoffCrc32));
    h->HandoffCrc32 = crc_update(crc, (CONST UINT8 *)(h + 1), h->TotalSize - sizeof(*h));
}

static OPENBOOT_DEBUG_EXTENSION *debug_rec(OPENBOOT_UEFI_HANDOFF *h)
{
    return (VOID *)OpenBootHandoffFindExtension(h, OPENBOOT_EXT_DEBUG);
}

static OPENBOOT_XHCI_EXTENSION *xhci_rec(OPENBOOT_UEFI_HANDOFF *h, UINTN index)
{
    OPENBOOT_XHCI_EXTENSION *x[8];
    xhci_records(h, x);
    return x[index];
}

static void range_in_system_memory(OPENBOOT_UEFI_HANDOFF *h)
{
    debug_rec(h)->Ranges[0].Base = h->SystemMemoryBase;
}

static void range_empty(OPENBOOT_UEFI_HANDOFF *h)
{
    debug_rec(h)->Ranges[1].Size = 0;
}

static void range_wraps(OPENBOOT_UEFI_HANDOFF *h)
{
    debug_rec(h)->Ranges[1].Base = ~0ULL - 0xfff;
}

static void mpidr_still_listed(OPENBOOT_UEFI_HANDOFF *h)
{
    OPENBOOT_SMP_EXTENSION *smp = (VOID *)OpenBootHandoffFindExtension(h, OPENBOOT_EXT_SMP);
    smp->Cpus[3].Mpidr = debug_rec(h)->CpuMpidr;
}

static void xhci_names_debug_controller(OPENBOOT_UEFI_HANDOFF *h)
{
    xhci_rec(h, 0)->ControllerBase = debug_rec(h)->ControllerBase;
}

static void xhci_names_debug_dart(OPENBOOT_UEFI_HANDOFF *h)
{
    xhci_rec(h, 0)->DartBase = debug_rec(h)->DartBase;
}

static void xhci_shares_controller(OPENBOOT_UEFI_HANDOFF *h)
{
    xhci_rec(h, 1)->ControllerBase = xhci_rec(h, 0)->ControllerBase;
}

static void xhci_shares_dart(OPENBOOT_UEFI_HANDOFF *h)
{
    xhci_rec(h, 1)->DartBase = xhci_rec(h, 0)->DartBase;
}

static void debug_wrong_size(OPENBOOT_UEFI_HANDOFF *h)
{
    debug_rec(h)->Header.Size = 104;
}

static void debug_unknown_flag(OPENBOOT_UEFI_HANDOFF *h)
{
    debug_rec(h)->Flags = 1;
}

static void debug_no_ranges(OPENBOOT_UEFI_HANDOFF *h)
{
    debug_rec(h)->RangeCount = 0;
}

static void debug_too_many_ranges(OPENBOOT_UEFI_HANDOFF *h)
{
    debug_rec(h)->RangeCount = OPENBOOT_DEBUG_MAX_RANGES + 1;
}

static void debug_no_controller(OPENBOOT_UEFI_HANDOFF *h)
{
    debug_rec(h)->ControllerBase = 0;
}

static void debug_no_dart(OPENBOOT_UEFI_HANDOFF *h)
{
    debug_rec(h)->DartBase = 0;
}

static void debug_twice(OPENBOOT_UEFI_HANDOFF *h)
{
    memcpy((UINT8 *)h + h->TotalSize, debug_rec(h), sizeof(OPENBOOT_DEBUG_EXTENSION));
    h->TotalSize += sizeof(OPENBOOT_DEBUG_EXTENSION);
}

static const struct {
    const char *name;
    void (*mutate)(OPENBOOT_UEFI_HANDOFF *);
} invalid_debug_handoffs[] = {
    {"range in SystemMemory", range_in_system_memory},
    {"empty range", range_empty},
    {"range wraps", range_wraps},
    {"MPIDR still listed", mpidr_still_listed},
    {"XHCI names the debug controller", xhci_names_debug_controller},
    {"XHCI names the debug DART", xhci_names_debug_dart},
    {"two XHCI with one base", xhci_shares_controller},
    {"two XHCI with one DART", xhci_shares_dart},
    {"wrong size", debug_wrong_size},
    {"unknown flag", debug_unknown_flag},
    {"no range", debug_no_ranges},
    {"too many ranges", debug_too_many_ranges},
    {"no controller base", debug_no_controller},
    {"no DART base", debug_no_dart},
    {"two debug records", debug_twice},
};

/* The zero-copy GOP's decision: the buffer edk2_fb_shadow_base gave, whether the DCP swap to it was
 * accepted, and what else could draw the GOP. */
static void gop_path_zero_copy_when_swapped(void)
{
    const UINT64 buf = 0x1005E200000ULL;

    /* the swap wins over the converter, with or without one and whatever the depth */
    assert(edk2_gop_path(true, true, true, true, buf) == GOP_ZERO_COPY);
    assert(edk2_gop_path(true, true, false, false, buf) == GOP_ZERO_COPY);
    /* a build or a boot flag that has zero-copy off never selects it, even with a swap on record */
    assert(edk2_gop_path(false, true, true, true, buf) == GOP_SHADOW_CONVERTER);
    assert(edk2_gop_path(false, true, false, true, buf) == GOP_NATIVE30);
}

static void gop_path_shadow_when_swap_failed_and_converter_up(void)
{
    const UINT64 buf = 0x1005E200000ULL;

    assert(edk2_gop_path(true, false, true, true, buf) == GOP_SHADOW_CONVERTER);
    assert(edk2_gop_path(false, false, true, true, buf) == GOP_SHADOW_CONVERTER);
    /* the converter needs a 30-bit surface and a debug core; without either the iBoot surface stays */
    assert(edk2_gop_path(true, false, true, false, buf) == GOP_NATIVE30);
    assert(edk2_gop_path(true, false, false, true, buf) == GOP_NATIVE30);
}

/* The refusal cases of edk2_fb_shadow_base give buffer 0: nothing to swap to or to convert from. */
static void gop_path_native_when_no_buffer(void)
{
    assert(edk2_gop_path(true, true, true, true, 0) == GOP_NATIVE30);
    assert(edk2_gop_path(false, false, true, true, 0) == GOP_NATIVE30);
}

static void gop_path_refuses_without_buffer(void)
{
    /* a window top that is not 2 MiB aligned, and a width that is not a multiple of 16 */
    UINT64 unaligned = edk2_fb_shadow_base(0x10020100000ULL, 0x40000000ULL, 3456, 2234);
    UINT64 odd_width = edk2_fb_shadow_base(0x10020000000ULL, 0x40000000ULL, 3464, 2234);

    assert(unaligned == 0 && odd_width == 0);
    assert(edk2_gop_path(true, true, true, true, unaligned) == GOP_NATIVE30);
    assert(edk2_gop_path(true, true, true, true, odd_width) == GOP_NATIVE30);
}

/* Once the swap ran the DCP scans the buffer and both DARTs map it: no later prepare of the boot, with whatever flags
 * or mode, may hand it to UEFI as RAM. */
static void gop_buffer_stays_withheld_after_a_successful_swap(void)
{
    const UINT64 base = 0x10020000000ULL, win = 0x40000000ULL;
    EDK2_ZC_CACHE cache = {.Ran = true, .Swapped = true, .Buffer = 0x1005E200000ULL};

    /* uefi launch ... 2 (legacy EL2) or zc=0 with no converter: nothing wants a buffer any more */
    assert(edk2_gop_buffer(false, &cache, base, win, 3456, 2234) == 0x1005E200000ULL);
    assert(edk2_gop_buffer(true, &cache, base, win, 3456, 2234) == 0x1005E200000ULL);
    /* the legacy jump has no stage 2 to unmap the pool with: that prepare is refused */
    assert(!edk2_zc_mode_ok(&cache, false));
    assert(edk2_zc_mode_ok(&cache, true));
}

static void gop_buffer_stays_withheld_after_a_failed_swap_without_converter(void)
{
    const UINT64 base = 0x10020000000ULL, win = 0x40000000ULL;
    EDK2_ZC_CACHE cache = {.Ran = true, .Swapped = false, .Buffer = 0x1005E200000ULL};

    /* zc=0 at launch, no FWB or no debug core: no zero-copy and no shadow, yet the DARTs may map the buffer */
    assert(edk2_gop_buffer(false, &cache, base, win, 3456, 2234) == 0x1005E200000ULL);
    assert(edk2_zc_mode_ok(&cache, false)); /* nothing scans it: the legacy jump may go on */
}

static void gop_buffer_is_zero_when_nothing_wants_one_and_no_swap_ran(void)
{
    const UINT64 base = 0x10020000000ULL, win = 0x40000000ULL;
    EDK2_ZC_CACHE cache = {0};

    assert(edk2_gop_buffer(false, &cache, base, win, 3456, 2234) == 0);
    assert(edk2_gop_buffer(true, &cache, base, win, 3456, 2234) == 0x1005E200000ULL);
    /* the geometry refusals stay refusals, swap or not */
    cache.Ran = true;
    assert(edk2_gop_buffer(true, &cache, 0x10020100000ULL, win, 3456, 2234) == 0);
}

static UINT32 g_zc_runs;
static UINT64 g_zc_fb;
static int g_zc_result;

static int fake_zc_run(UINT64 Fb, UINT32 Width, UINT32 Height, UINT32 Stride)
{
    g_zc_runs++;
    g_zc_fb = Fb;
    assert(Width == 3456 && Height == 2234 && Stride == 13824);
    return g_zc_result;
}

/* uefi_prepare runs twice per launch (and once more per dropped USB port): the DCP sequence runs once. */
static void zc_prepare_runs_once(void)
{
    const UINT64 buf = 0x1005E200000ULL;
    EDK2_ZC_CACHE cache = {0};
    bool ran = false;

    g_zc_runs = 0;
    g_zc_result = 0;
    assert(edk2_zc_swap(&cache, fake_zc_run, buf, 3456, 2234, &ran) == 1 && ran);
    assert(g_zc_runs == 1 && g_zc_fb == buf);
    assert(edk2_zc_swap(&cache, fake_zc_run, buf, 3456, 2234, &ran) == 1 && !ran);
    assert(edk2_zc_swap(&cache, fake_zc_run, buf, 3456, 2234, &ran) == 1 && !ran);
    assert(g_zc_runs == 1);
    /* the DCP now scans buf: a prepare for another window cannot move the GOP there */
    assert(edk2_zc_swap(&cache, fake_zc_run, buf - 0x200000, 3456, 2234, &ran) < 0 && !ran);
    assert(g_zc_runs == 1);

    /* a failed run is cached too, and never retried */
    memset(&cache, 0, sizeof(cache));
    g_zc_runs = 0;
    g_zc_result = -13;
    assert(edk2_zc_swap(&cache, fake_zc_run, buf, 3456, 2234, &ran) == 0 && ran);
    assert(edk2_zc_swap(&cache, fake_zc_run, buf, 3456, 2234, &ran) == 0 && !ran);
    assert(g_zc_runs == 1);
}

/* dcp_zc caches its first result (even one made by the smoke for another buffer); zc_run only accepts it for the
 * buffer it was asked about, and a rejected cache is "not swapped": the fallback, never a second swap. */
static UINT32 g_dcp_runs;
static UINT64 g_dcp_fb;

static int fake_dcp_zc_run(UINT64 Fb, UINT32 Width, UINT32 Height, UINT32 Stride)
{
    (void)Width;
    (void)Height;
    (void)Stride;
    g_dcp_runs++; /* a call into dcp_zc_run: the first one set g_dcp_fb, later ones return that cache */
    return edk2_zc_run_status(0, true, g_dcp_fb, Fb);
}

static void zc_result_for_another_buffer_is_not_a_swap(void)
{
    const UINT64 buf = 0x1005E200000ULL, smoke = 0x1005C000000ULL;
    EDK2_ZC_CACHE cache = {0};
    bool ran = false;

    assert(edk2_zc_run_status(0, true, buf, buf) == 0);
    assert(edk2_zc_run_status(0, true, smoke, buf) < 0);
    assert(edk2_zc_run_status(0, true, 0, buf) < 0);
    assert(edk2_zc_run_status(-15, false, buf, buf) < 0);
    assert(edk2_zc_run_status(-15, true, buf, buf) < 0);
    assert(edk2_zc_run_status(0, false, buf, buf) < 0);

    /* the smoke swapped to `smoke` already: prepare for buf falls back and the cache is never re-run */
    g_dcp_runs = 0;
    g_dcp_fb = smoke;
    assert(edk2_zc_swap(&cache, fake_dcp_zc_run, buf, 3456, 2234, &ran) == 0 && ran);
    assert(!cache.Swapped);
    assert(edk2_gop_path(true, cache.Swapped, true, true, buf) == GOP_SHADOW_CONVERTER);
    assert(edk2_zc_swap(&cache, fake_dcp_zc_run, buf, 3456, 2234, &ran) == 0 && !ran);
    assert(g_dcp_runs == 1);
}

/* A bring-up that got a pool (swapped or not) takes it from the guest; the buffer only when it is the GOP. */
static void zc_s2_plan_unmaps_the_pool_on_every_path_with_a_bring_up(void)
{
    const UINT64 buf = 0x1005E200000ULL, top = 0x10080000000ULL, pool = 0x1000a000000ULL, psz = 0x400000;
    EDK2_ZC_S2 r;
    EDK2_ZC_S2 bad;

    /* zero-copy */
    assert(edk2_zc_s2_plan(buf, top, pool, psz, &r));
    assert(r.FbBase == buf && r.FbSize == top - buf && r.PoolBase == pool && r.PoolSize == psz);
    assert(edk2_zc_s2_shape_ok(&r));
    /* fallback after a bring-up: converter or native, no buffer, the pool still goes */
    assert(edk2_zc_s2_plan(0, top, pool, psz, &r));
    assert(r.FbBase == 0 && r.FbSize == 0 && r.PoolBase == pool && r.PoolSize == psz);
    assert(edk2_zc_s2_shape_ok(&r));
    /* dcp_zc never ran: today's stage 2, nothing to plan */
    assert(!edk2_zc_s2_plan(0, top, 0, 0, &r));
    /* shape: the pool 2 MiB aligned and non-empty, the buffer too when there is one */
    bad = (EDK2_ZC_S2){buf, top - buf, pool + 0x1000, psz};
    assert(!edk2_zc_s2_shape_ok(&bad));
    bad = (EDK2_ZC_S2){0, 0, pool, 0};
    assert(!edk2_zc_s2_shape_ok(&bad));
    bad = (EDK2_ZC_S2){buf + 0x1000, top - buf, pool, psz};
    assert(!edk2_zc_s2_shape_ok(&bad));
    bad = (EDK2_ZC_S2){buf, 0, pool, psz}; /* a buffer base without a size */
    assert(!edk2_zc_s2_shape_ok(&bad));
    bad = (EDK2_ZC_S2){0, 0x200000, pool, psz}; /* a size without a base */
    assert(!edk2_zc_s2_shape_ok(&bad));
}

/* The EDID edid_build gives 3456x2234 at 254.6 ppi (the same bytes as uefi/tests/test_edid.c). */
static const UINT8 golden_edid[128] = {
  0x00,0xff,0xff,0xff,0xff,0xff,0xff,0x00, 0x3c,0x54,0x56,0x34,0x00,0x00,0x00,0x00,
  0x00,0x24,0x01,0x04,0xa5,0x22,0x16,0x78, 0x06,0xee,0x91,0xa3,0x54,0x4c,0x99,0x26,
  0x0f,0x50,0x54,0x00,0x00,0x00,0x01,0x01, 0x01,0x01,0x01,0x01,0x01,0x01,0x01,0x01,
  0x01,0x01,0x01,0x01,0x01,0x01,0x48,0xc9, 0x80,0xa0,0xd0,0xba,0x8d,0x80,0x30,0x20,
  0x3a,0x00,0x59,0xdf,0x10,0x00,0x00,0x1a, 0x00,0x00,0x00,0xfc,0x00,0x4f,0x70,0x65,
  0x6e,0x42,0x6f,0x6f,0x74,0x0a,0x20,0x20, 0x20,0x20,0x00,0x00,0x00,0x10,0x00,0x00,
  0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00, 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x10,
  0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00, 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xa4 };

static void display_record_from_the_runtime_adt(OPENBOOT_UEFI_HANDOFF *handoff, void *adt, size_t adt_size)
{
    CONST OPENBOOT_DISPLAY_EXTENSION *d = edk2_handoff_display(handoff);
    (void)adt;
    (void)adt_size;
    assert(d != NULL);
    assert(d->Header.Size == 160 && d->Version == 1);
    assert(d->Flags == OPENBOOT_DISPLAY_PPI_FROM_ADT);
    assert(d->MilliPpi == 254600 && d->WidthMm == 345 && d->HeightMm == 223);
    assert(memcmp(d->Edid, golden_edid, 128) == 0);
    assert(OpenBootHandoffValidate(handoff) == EFI_SUCCESS);
    assert(OpenBootHandoffFindNextExtension(handoff, OPENBOOT_EXT_DISPLAY, &d->Header) == NULL);
}

static void display_ppi_falls_back_without_disp0(void *adt, size_t adt_size)
{
    UINT8 empty[8] = {0};
    bool from = true;
    assert(edk2_display_ppi(empty, sizeof(empty), &from) == 254600 && !from);
    from = false;
    assert(edk2_display_ppi(adt, adt_size, &from) == 254600 && from);
}

static void no_display_record_without_frame_buffer(EDK2_HANDOFF_LAYOUT *layout, void *adt, size_t adt_size)
{
    EDK2_HANDOFF_LAYOUT l = *layout;
    OPENBOOT_UEFI_HANDOFF *h = malloc(0x10000);
    assert(h != NULL);
    l.Core.Flags &= ~OPENBOOT_HANDOFF_HAS_FRAME_BUFFER;
    assert(edk2_handoff_build(adt, adt_size, &l, h, 0x10000) == 0);
    assert(edk2_handoff_display(h) == NULL);
    assert(OpenBootHandoffValidate(h) == EFI_SUCCESS);
    free(h);
}

/* A property name in a copy of the ADT (strict C11 has no memmem). */
static char *find_name(void *adt, size_t size, const char *name)
{
    size_t n = strlen(name) + 1;
    for (size_t i = 0; i + n <= size; i++)
        if (memcmp((char *)adt + i, name, n) == 0)
            return (char *)adt + i;
    return NULL;
}

/* CPUSPEED record (type 19): the guest as the M5 Pro runs it: 16 vCPUs, debug core cpu17, service core cpu16. */
static void cpuspeed_layout(EDK2_HANDOFF_LAYOUT *l, CONST OPENBOOT_RUNTIME_DESCRIPTOR *runtime,
                            CONST OPENBOOT_NVME_FIRMWARE_PAIR *pair)
{
    layout_init(l, runtime, pair);
    debug_layout(l);
    l->GuestCpuCount = 16;
    l->ServiceCpuIndex = 16;
    l->Flags |= EDK2_HANDOFF_LAYOUT_CPUSPEED;
    /* the PSC words read on the hardware at boot */
    l->CpuSpeedPsc[0] = 0x400106;
    l->CpuSpeedPsc[1] = 0x400102;
    l->CpuSpeedPsc[2] = 0x400102;
    l->CpuSpeedPscValid = 0x7;
}

static OPENBOOT_CPUSPEED_EXTENSION *speed_rec(OPENBOOT_UEFI_HANDOFF *h)
{
    return (void *)OpenBootHandoffFindExtension(h, OPENBOOT_EXT_CPUSPEED);
}

static void cpuspeed_assigns_the_16_vcpus_and_reports_the_boot_speeds(void *adt, size_t adt_size,
                                                                      EDK2_HANDOFF_LAYOUT *l, OPENBOOT_UEFI_HANDOFF *h)
{
    OPENBOOT_CPUSPEED_EXTENSION *r;
    static const unsigned want_cpus[3] = {6, 6, 4};

    assert(edk2_handoff_build(adt, adt_size, l, h, 0x10000) == 0);
    assert(OpenBootHandoffValidate(h) == EFI_SUCCESS);
    r = speed_rec(h);
    assert(r != NULL && r->Header.Size == sizeof(*r) && r->ClusterCount == 3 && r->CpuCount == 16);
    for (unsigned cpu = 0; cpu < 16; cpu++)
        assert(r->CpuCluster[cpu] == (cpu < 6 ? 0 : cpu < 12 ? 1 : 2)); /* vCPU index == ADT cpu index */
    assert(strcmp((char *)r->Name, "Apple M5 Pro") == 0);
    for (unsigned c = 0; c < 3; c++) {
        assert(r->Clusters[c].ClusterId == c && r->Clusters[c].CpuCount == want_cpus[c]);
        assert(r->Clusters[c].Flags & OPENBOOT_CPUSPEED_CL_BOOT);
        assert(r->Clusters[c].Flags & OPENBOOT_CPUSPEED_CL_TABLE);
    }
    assert(r->Version == 2);
    /* boot = the PSC reading at launch; max = the ADT table's top state, not the boot speed */
    assert(r->Clusters[0].BootMhz == 2652 && r->Clusters[0].PstateIndex == 4);
    assert(r->Clusters[1].BootMhz == 1344 && r->Clusters[1].PstateIndex == 0);
    assert(r->Clusters[2].BootMhz == 1308 && r->Clusters[2].PstateIndex == 0);
    assert(r->Clusters[0].MaxMhz == 4380 && r->Clusters[1].MaxMhz == 4380 && r->Clusters[2].MaxMhz == 4608);
    assert(r->Clusters[0].L2CacheSize == 0x800000 && r->Clusters[1].L2CacheSize == 0x800000 &&
           r->Clusters[2].L2CacheSize == 0x1000000);
    assert(!(r->Clusters[0].Flags & OPENBOOT_CPUSPEED_CL_P) && (r->Clusters[2].Flags & OPENBOOT_CPUSPEED_CL_P));
    assert(r->Clusters[0].PscRaw == 0x400106 && r->Clusters[2].PscRaw == 0x400102);
}

static void cpuspeed_reports_unknown_not_a_guess(void *adt, size_t adt_size, EDK2_HANDOFF_LAYOUT *l, OPENBOOT_UEFI_HANDOFF *h)
{
    OPENBOOT_CPUSPEED_EXTENSION *r;

    l->CpuSpeedPscValid = 0x5; /* cluster 1's read faulted */
    assert(edk2_handoff_build(adt, adt_size, l, h, 0x10000) == 0);
    assert(OpenBootHandoffValidate(h) == EFI_SUCCESS);
    r = speed_rec(h);
    assert(r->Clusters[0].BootMhz == 2652 && r->Clusters[2].BootMhz == 1308);
    assert(r->Clusters[1].BootMhz == 0 && r->Clusters[1].MaxMhz == 4380 && r->Clusters[1].PstateIndex == OPENBOOT_CPUSPEED_NO_INDEX);
    assert(!(r->Clusters[1].Flags & OPENBOOT_CPUSPEED_CL_BOOT) && r->Clusters[1].PscRaw == 0);
    l->CpuSpeedPscValid = 0;   /* nothing read at all (unknown chip, no cpm match) */
    assert(edk2_handoff_build(adt, adt_size, l, h, 0x10000) == 0);
    assert(OpenBootHandoffValidate(h) == EFI_SUCCESS);
    r = speed_rec(h);
    for (unsigned c = 0; c < 3; c++)
        assert(r->Clusters[c].BootMhz == 0 && r->Clusters[c].MaxMhz != 0);
    l->CpuSpeedPscValid = 0x7;
    l->CpuSpeedPsc[2] = 0x400102 | (1ULL << 31); /* BUSY: a change in flight */
    assert(edk2_handoff_build(adt, adt_size, l, h, 0x10000) == 0);
    assert(speed_rec(h)->Clusters[2].BootMhz == 0 && speed_rec(h)->Clusters[0].BootMhz == 2652);
    l->CpuSpeedPsc[2] = 0x400102;
}

static void cpuspeed_follows_the_psc_word(void *adt, size_t adt_size, EDK2_HANDOFF_LAYOUT *l, OPENBOOT_UEFI_HANDOFF *h)
{
    l->CpuSpeedPsc[1] = 0x400106; /* a later stage moved cluster 1 to index 4 */
    assert(edk2_handoff_build(adt, adt_size, l, h, 0x10000) == 0);
    assert(OpenBootHandoffValidate(h) == EFI_SUCCESS);
    assert(speed_rec(h)->Clusters[1].BootMhz == 2652 && speed_rec(h)->Clusters[1].MaxMhz == 4380);
    assert(speed_rec(h)->Clusters[0].BootMhz == 2652 && speed_rec(h)->Clusters[0].MaxMhz == 4380);
    l->CpuSpeedPsc[1] = 0x400102;
}

static void cpuspeed_without_a_table_or_a_name(void *adt, size_t adt_size, EDK2_HANDOFF_LAYOUT *l, OPENBOOT_UEFI_HANDOFF *h)
{
    void *copy = malloc(adt_size);
    char *at;
    OPENBOOT_CPUSPEED_EXTENSION *r;

    assert(copy != NULL);
    memcpy(copy, adt, adt_size);
    at = find_name(copy, adt_size, "acc-clusters");
    assert(at != NULL);
    at[0] = 'x'; /* pmgr no longer pairs a cluster with a perf domain */
    assert(edk2_handoff_build(copy, adt_size, l, h, 0x10000) == 0);
    assert(OpenBootHandoffValidate(h) == EFI_SUCCESS);
    r = speed_rec(h);
    assert(r != NULL && strcmp((char *)r->Name, "Apple M5 Pro") == 0);
    for (unsigned c = 0; c < 3; c++)
        assert(r->Clusters[c].Flags == (c == 2 ? OPENBOOT_CPUSPEED_CL_P : 0) && r->Clusters[c].BootMhz == 0 &&
               r->Clusters[c].MaxMhz == 0 && r->Clusters[c].CpuCount != 0);
    memcpy(copy, adt, adt_size);
    at = find_name(copy, adt_size, "platform-name");
    assert(at != NULL);
    at[0] = 'x';
    assert(edk2_handoff_build(copy, adt_size, l, h, 0x10000) == 0);
    assert(OpenBootHandoffValidate(h) == EFI_SUCCESS);
    assert(strcmp((char *)speed_rec(h)->Name, "Apple Silicon") == 0);
    free(copy);
}

static void cpuspeed_record_is_opt_in(void *adt, size_t adt_size, EDK2_HANDOFF_LAYOUT *l, OPENBOOT_UEFI_HANDOFF *h)
{
    l->Flags &= ~EDK2_HANDOFF_LAYOUT_CPUSPEED;
    assert(edk2_handoff_build(adt, adt_size, l, h, 0x10000) == 0);
    assert(speed_rec(h) == NULL);
    l->Flags |= EDK2_HANDOFF_LAYOUT_CPUSPEED;
    l->GuestCpuCount = 16;
}

/* ---- AGX producer (S1-A): the type-18 record from the runtime ADT's /arm-io/sgx gfx-* properties (HWQ-A9 values). ---- */

static OPENBOOT_AGX_EXTENSION *agx_rec(OPENBOOT_UEFI_HANDOFF *h)
{
    return (VOID *)OpenBootHandoffFindExtension(h, OPENBOOT_EXT_AGX);
}

static void producer_agx_record_from_the_runtime_adt(void *adt, size_t adt_size, EDK2_HANDOFF_LAYOUT *l, OPENBOOT_UEFI_HANDOFF *h)
{
    static const UINT64 want[OPENBOOT_AGX_REGIONS][2] = {
        [0] = { 0x10bfff20000ULL, 0x4000 },              /* gfx-handoff */
        [1] = { 0x10bfff28000ULL, 0x80000 },             /* gfx-shared */
        [2] = { 0x10bfff24000ULL, 0x4000 },              /* gfx-shared-l2 */
        [3] = { 0x10bfffa8000ULL, 0x4000 },              /* gpu-region */
        [4] = { 0x10002520000ULL, 0xc0000 },             /* gfx-data */
        [8] = { 0xfffffc0000000000ULL, 0x2000000000ULL }, /* rtkit-private-vm, a VA */
    };
    OPENBOOT_AGX_EXTENSION *r;

    l->Flags |= EDK2_HANDOFF_LAYOUT_AGX;
    assert(edk2_handoff_build(adt, adt_size, l, h, 0x10000) == 0);
    assert(OpenBootHandoffValidate(h) == EFI_SUCCESS);
    r = agx_rec(h);
    assert(r != NULL && r->Header.Size == sizeof(*r) && r->Version == OPENBOOT_AGX_VERSION);
    assert(r->Flags == OPENBOOT_AGX_FLAG_REGIONS_FROM_ADT);
    assert(r->GpuBase == 0x2300000000ULL && r->GpuSize == 0x3fdc000ULL);
    assert(r->IntidOutbox == 140 && r->IntidMcw == 141 && r->IntidSapt == 142 && r->IntidDrain == 0);
    for (UINTN i = 0; i < OPENBOOT_AGX_REGIONS; i++) {
        if (want[i][0] == 0 && want[i][1] == 0)
            continue; /* 5..7: not pinned by HWQ-A9, asserted nowhere */
        assert(r->Region[i][0] == want[i][0]);
        assert(r->Region[i][1] == want[i][1]);
    }
    /* the drain row stays disabled: the record refuses IntidDrain until a KMD ring-ready event is proven */
    assert(r->IntidDrain == 0);
}

/* task H: the type 29 record (AGX_GUEST images) from the ADT. The pair is what /arm-io/sgx says (0x10002670000 + 0x8000 on adt-t6050.bin); only its shape is asserted for other ADTs. */
static OPENBOOT_AGX_GUEST_EXTENSION *agx_guest_rec(OPENBOOT_UEFI_HANDOFF *h)
{
    return (VOID *)OpenBootHandoffFindExtension(h, OPENBOOT_EXT_AGX_GUEST);
}

static void producer_agx_guest_record(void *adt, size_t adt_size, EDK2_HANDOFF_LAYOUT *l, OPENBOOT_UEFI_HANDOFF *h)
{
    OPENBOOT_AGX_GUEST_EXTENSION *g;
    const char *path = getenv("OPENBOOT_RUNTIME_ADT");

    /* AGX only: no type 29 record, and the type-18 record is the one of today */
    l->Flags |= EDK2_HANDOFF_LAYOUT_AGX;
    l->Flags &= ~(EDK2_HANDOFF_LAYOUT_AGX_GUEST | EDK2_HANDOFF_LAYOUT_AGX_GUEST_FW1);
    assert(edk2_handoff_build(adt, adt_size, l, h, 0x10000) == 0);
    assert(agx_guest_rec(h) == NULL && agx_rec(h) != NULL);
    /* AGX_GUEST: the gfx1 shared-ro pair, no INTIDs */
    l->Flags |= EDK2_HANDOFF_LAYOUT_AGX_GUEST;
    assert(edk2_handoff_build(adt, adt_size, l, h, 0x10000) == 0);
    assert(OpenBootHandoffValidate(h) == EFI_SUCCESS);
    g = agx_guest_rec(h);
    assert(g != NULL && g->Header.Size == sizeof(*g) && g->Version == OPENBOOT_AGX_GUEST_VERSION);
    assert(g->Flags == OPENBOOT_AGX_GUEST_F_GFX1_RO && g->Fw1IntidCount == 0);
    assert(g->Gfx1SharedRoSize != 0 && (g->Gfx1SharedRoBase & 0x3fff) == 0 && (g->Gfx1SharedRoSize & 0x3fff) == 0);
    if (path && strstr(path, "t6050")) {
        assert(g->Gfx1SharedRoBase == 0x10002670000ULL && g->Gfx1SharedRoSize == 0x8000);
    }
    assert(agx_rec(h) != NULL); /* the type-18 record stays, with its nine pairs */
    /* AGX_GUEST_FW1_IRQ: both */
    l->Flags |= EDK2_HANDOFF_LAYOUT_AGX_GUEST_FW1;
    assert(edk2_handoff_build(adt, adt_size, l, h, 0x10000) == 0);
    assert(OpenBootHandoffValidate(h) == EFI_SUCCESS);
    g = agx_guest_rec(h);
    assert(g != NULL && g->Flags == (OPENBOOT_AGX_GUEST_F_GFX1_RO | OPENBOOT_AGX_GUEST_F_FW1_IRQ) && g->Fw1IntidCount == 4);
    for (unsigned i = 0; i < 4; i++)
        assert(g->Fw1Intid[i] == 144 + i);
    /* the guest bit without the AGX bit has no node to add to: a build error, not a silent omission */
    l->Flags &= ~EDK2_HANDOFF_LAYOUT_AGX;
    assert(edk2_handoff_build(adt, adt_size, l, h, 0x10000) != 0);
    /* neither bit: nothing */
    l->Flags &= ~(EDK2_HANDOFF_LAYOUT_AGX_GUEST | EDK2_HANDOFF_LAYOUT_AGX_GUEST_FW1);
    assert(edk2_handoff_build(adt, adt_size, l, h, 0x10000) == 0);
    assert(agx_guest_rec(h) == NULL && agx_rec(h) == NULL);
}

static void producer_agx_record_is_opt_in(void *adt, size_t adt_size, EDK2_HANDOFF_LAYOUT *l, OPENBOOT_UEFI_HANDOFF *h)
{
    l->Flags &= ~EDK2_HANDOFF_LAYOUT_AGX;
    assert(edk2_handoff_build(adt, adt_size, l, h, 0x10000) == 0);
    assert(agx_rec(h) == NULL);
    l->Flags |= EDK2_HANDOFF_LAYOUT_AGX;
}


/* ---- CPUPERF producer: tests read the ADT with a walker of their own, never the producer's. ---- */

static UINT8 *adt_walk_node(UINT8 *adt, size_t size, UINT8 *node, const char *path, const char *prop, UINT32 *len)
{
    UINT32 nprops, nchildren;
    UINT8 *p = node + 8;
    UINT8 *found = NULL;
    UINT32 found_len = 0;
    char name[33] = {0};

    assert(node + 8 <= adt + size);
    memcpy(&nprops, node, 4);
    memcpy(&nchildren, node + 4, 4);
    for (UINT32 i = 0; i < nprops; i++) {
        UINT32 l;
        memcpy(name, p, 32);
        memcpy(&l, p + 32, 4);
        l &= 0x7fffffff;
        p += 36;
        assert(p + ((l + 3) & ~3U) <= adt + size);
        if (prop && !strcmp(name, prop)) {
            found = p;
            found_len = l;
        }
        p += (l + 3) & ~3U;
    }
    /* *path names the child to descend into; "" means this node is the target. */
    if (*path == 0) {
        if (len)
            *len = found_len;
        return found;
    }
    {
        char comp[32];
        size_t n = 0;
        const char *rest;
        while (path[n] && path[n] != '/')
            n++;
        memcpy(comp, path, n);
        comp[n] = 0;
        rest = path + n + (path[n] == '/');
        for (UINT32 c = 0; c < nchildren; c++) {
            /* the child's own name decides; skip it with a recursive walk that matches nothing */
            UINT8 *child = p;
            UINT32 cp, cc;
            UINT8 *q = child + 8;
            char cname[33] = {0};
            memcpy(&cp, child, 4);
            memcpy(&cc, child + 4, 4);
            for (UINT32 i = 0; i < cp; i++) {
                UINT32 l;
                char pn[33] = {0};
                memcpy(pn, q, 32);
                memcpy(&l, q + 32, 4);
                l &= 0x7fffffff;
                q += 36;
                if (!strcmp(pn, "name") && l < 33)
                    memcpy(cname, q, l);
                q += (l + 3) & ~3U;
            }
            if (!strcmp(cname, comp))
                return adt_walk_node(adt, size, child, rest, prop, len);
            /* skip the whole subtree */
            {
                UINT32 pending = cc;
                UINT8 *r = q;
                while (pending--) {
                    UINT32 gp, gc;
                    memcpy(&gp, r, 4);
                    memcpy(&gc, r + 4, 4);
                    r += 8;
                    for (UINT32 i = 0; i < gp; i++) {
                        UINT32 l;
                        memcpy(&l, r + 32, 4);
                        l &= 0x7fffffff;
                        r += 36 + ((l + 3) & ~3U);
                    }
                    pending += gc;
                }
                p = r;
            }
        }
    }
    return NULL;
}

/* The value of property <prop> of the node at <path> (no leading slash, under the root), or NULL. */
static UINT8 *adt_prop(void *adt, size_t size, const char *path, const char *prop, UINT32 *len)
{
    return adt_walk_node(adt, size, adt, path, prop, len);
}

static OPENBOOT_CPUPERF_EXTENSION *perf_rec(OPENBOOT_UEFI_HANDOFF *h)
{
    return (VOID *)OpenBootHandoffFindExtension(h, OPENBOOT_EXT_CPUPERF);
}

static UINT32 rd32(CONST UINT8 *p)
{
    UINT32 v;
    memcpy(&v, p, 4);
    return v;
}

/* The expected record for the first <cpus> guest CPUs of the runtime ADT, read through the test's own walker. */
static void expect_perf_record(void *adt, size_t adt_size, OPENBOOT_UEFI_HANDOFF *handoff, UINT32 cpus)
{
    static const char *const table[3] = {"voltage-states22-sram", "voltage-states23-sram", "voltage-states5-sram"};
    static const UINT32 count[3] = {15, 15, 20};
    OPENBOOT_CPUPERF_EXTENSION *perf = perf_rec(handoff);
    OPENBOOT_SMP_EXTENSION *smp = (VOID *)OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_SMP);
    UINT32 clusters = 0;

    assert(perf != NULL && smp != NULL);
    assert(perf->Header.Type == OPENBOOT_EXT_CPUPERF && perf->Header.Size == 552 && perf->Header.Reserved == 0);
    assert(perf->Version == 1 && perf->Flags == 0 && perf->CppcBase == 0 && perf->CppcSize == 0);
    assert(perf->CpuCount == cpus && smp->CpuCount == cpus);
    for (UINT32 i = 0; i < cpus; i++) {
        char path[32];
        UINT32 len;
        UINT8 *id;
        snprintf(path, sizeof(path), "cpus/cpu%u", (unsigned)i);
        id = adt_prop(adt, adt_size, path, "cluster-id", &len);
        assert(id != NULL && len == 4);
        assert(perf->CpuCluster[i] == rd32(id));
        if (rd32(id) + 1 > clusters)
            clusters = rd32(id) + 1;
    }
    for (UINT32 i = cpus; i < 18; i++)
        assert(perf->CpuCluster[i] == 0);
    for (UINT32 i = 0; i < sizeof(perf->Reserved8); i++)
        assert(perf->Reserved8[i] == 0);
    assert(perf->ClusterCount == clusters);
    for (UINT32 c = 0; c < 4; c++) {
        CONST OPENBOOT_CPUPERF_CLUSTER *cl = &perf->Clusters[c];
        if (c >= clusters) {
            for (UINT32 b = 0; b < sizeof(*cl); b++)
                assert(((CONST UINT8 *)cl)[b] == 0);
            continue;
        }
        UINT32 len;
        UINT8 *tab = adt_prop(adt, adt_size, "arm-io/pmgr", table[c], &len);
        assert(tab != NULL && len == count[c] * 8);
        assert(cl->ClusterId == c && cl->StateCount == count[c] && cl->CeilingIndex == 4 && cl->Reserved == 0);
        assert(cl->Flags == (c == 2 ? OPENBOOT_CPUPERF_CL_P : 0));
        assert(cl->L2CacheSize == (c == 2 ? 16777216U : 8388608U));
        for (UINT32 s = 0; s < 24; s++)
            assert(cl->StateKhz[s] == (s < count[c] ? rd32(tab + s * 8) : 0));
    }
}

static void producer_cpuperf_record(void *adt, size_t adt_size, EDK2_HANDOFF_LAYOUT *layout, OPENBOOT_UEFI_HANDOFF *handoff)
{
    OPENBOOT_CPUPERF_EXTENSION *perf;
    UINTN size_without;

    /* the launch layout of an image with a service core: debug core cpu17, service core cpu16, guest cpu0-15 */
    debug_layout(layout);
    layout->ServiceCpuIndex = 16;
    layout->GuestCpuCount = 16;
    assert(edk2_handoff_build(adt, adt_size, layout, handoff, 0x10000) == 0);
    assert(perf_rec(handoff) == NULL);
    size_without = handoff->TotalSize;
    layout->Flags |= EDK2_HANDOFF_LAYOUT_CPUPERF;
    assert(edk2_handoff_build(adt, adt_size, layout, handoff, 0x10000) == 0);
    assert(OpenBootHandoffValidate(handoff) == EFI_SUCCESS);
    assert(handoff->TotalSize == size_without + sizeof(OPENBOOT_CPUPERF_EXTENSION));
    perf = perf_rec(handoff);
    assert(perf != NULL);
    assert(perf->ClusterCount == 3 && perf->CpuCount == 16);
    for (UINT32 i = 0; i < 16; i++)
        assert(perf->CpuCluster[i] == (i < 6 ? 0 : i < 12 ? 1 : 2));
    assert(perf->Clusters[0].L2CacheSize == 8388608 && perf->Clusters[1].L2CacheSize == 8388608 &&
           perf->Clusters[2].L2CacheSize == 16777216);
    assert(perf->Clusters[0].StateCount == 15 && perf->Clusters[1].StateCount == 15 && perf->Clusters[2].StateCount == 20);
    assert(perf->Clusters[0].Flags == 0 && perf->Clusters[1].Flags == 0 && perf->Clusters[2].Flags == OPENBOOT_CPUPERF_CL_P);
    assert(perf->Clusters[0].StateKhz[0] == 1344000 && perf->Clusters[1].StateKhz[0] == 1344000 &&
           perf->Clusters[2].StateKhz[0] == 1308000);
    assert(perf->Clusters[2].StateKhz[19] > perf->Clusters[2].StateKhz[18] && perf->Clusters[2].StateKhz[19] == 4608000);
    assert(perf->Clusters[0].StateKhz[14] == 4380000);
    expect_perf_record(adt, adt_size, handoff, 16);

    /* EDK2_HANDOFF_LAYOUT_CPPC (native CPU frequency control): the window is declared and the ceiling is each cluster's Highest (M 14, P 18) */
    layout->Flags |= EDK2_HANDOFF_LAYOUT_CPPC;
    assert(edk2_handoff_build(adt, adt_size, layout, handoff, 0x10000) == 0);
    assert(OpenBootHandoffValidate(handoff) == EFI_SUCCESS);
    perf = perf_rec(handoff);
    assert(perf != NULL && perf->Flags == OPENBOOT_CPUPERF_CPPC_VALID);
    assert(perf->CppcBase == 0x1F001200000ULL && perf->CppcSize == 0x1000);
    assert(perf->Clusters[0].CeilingIndex == 14 && perf->Clusters[1].CeilingIndex == 14 && perf->Clusters[2].CeilingIndex == 18);
    layout->Flags &= ~EDK2_HANDOFF_LAYOUT_CPPC;
    assert(edk2_handoff_build(adt, adt_size, layout, handoff, 0x10000) == 0);
    perf = perf_rec(handoff);
    assert(perf != NULL && perf->Flags == 0 && perf->CppcBase == 0 && perf->Clusters[0].CeilingIndex == 4);

    /* producer_guest_count_17: the debug layout keeps the map consistent with SMP (17 CPUs, cpu16 in cluster 2) */
    layout->ServiceCpuIndex = -1;
    layout->GuestCpuCount = 17;
    assert(edk2_handoff_build(adt, adt_size, layout, handoff, 0x10000) == 0);
    assert(OpenBootHandoffValidate(handoff) == EFI_SUCCESS);
    assert(perf_rec(handoff) != NULL && perf_rec(handoff)->CpuCount == 17 && perf_rec(handoff)->CpuCluster[16] == 2);
    expect_perf_record(adt, adt_size, handoff, 17);

    /* two guest CPUs: only cluster 0 is used, the other clusters stay zero */
    layout->GuestCpuCount = 2;
    assert(edk2_handoff_build(adt, adt_size, layout, handoff, 0x10000) == 0);
    assert(OpenBootHandoffValidate(handoff) == EFI_SUCCESS);
    assert(perf_rec(handoff) != NULL && perf_rec(handoff)->ClusterCount == 1);
    expect_perf_record(adt, adt_size, handoff, 2);

    /* no debug core: all 18 CPUs */
    layout_init(layout, (CONST OPENBOOT_RUNTIME_DESCRIPTOR *)layout->RuntimeDescriptors, layout->FirmwarePairs);
    layout->Flags |= EDK2_HANDOFF_LAYOUT_CPUPERF;
    assert(edk2_handoff_build(adt, adt_size, layout, handoff, 0x10000) == 0);
    assert(OpenBootHandoffValidate(handoff) == EFI_SUCCESS);
    expect_perf_record(adt, adt_size, handoff, 18);
    assert(perf_rec(handoff)->CpuCluster[16] == 2 && perf_rec(handoff)->CpuCluster[17] == 2);
    /* with the CPPC window the 18-CPU record is still describable: CPPC_VALID, the P cluster is cpu12..17 */
    layout->Flags |= EDK2_HANDOFF_LAYOUT_CPPC;
    assert(edk2_handoff_build(adt, adt_size, layout, handoff, 0x10000) == 0);
    assert(OpenBootHandoffValidate(handoff) == EFI_SUCCESS);
    assert(perf_rec(handoff) != NULL && perf_rec(handoff)->CpuCount == 18 && perf_rec(handoff)->Flags == OPENBOOT_CPUPERF_CPPC_VALID);
    assert(perf_rec(handoff)->CpuCluster[12] == 2 && perf_rec(handoff)->CpuCluster[17] == 2 && perf_rec(handoff)->CppcSize >= 18 * 0x40);
    layout->Flags &= ~EDK2_HANDOFF_LAYOUT_CPPC;
}

static void producer_no_bit_no_record(void *adt, size_t adt_size, EDK2_HANDOFF_LAYOUT *layout, OPENBOOT_UEFI_HANDOFF *handoff)
{
    layout->Flags &= ~EDK2_HANDOFF_LAYOUT_CPUPERF;
    assert(edk2_handoff_build(adt, adt_size, layout, handoff, 0x10000) == 0);
    assert(OpenBootHandoffValidate(handoff) == EFI_SUCCESS);
    assert(perf_rec(handoff) == NULL);
}

/* Builds with the bit set from a mutated ADT copy: the handoff is still produced and valid, and carries no CPUPERF record. */
static void expect_no_record(void *adt, size_t adt_size, EDK2_HANDOFF_LAYOUT *layout, OPENBOOT_UEFI_HANDOFF *handoff,
                             const char *what)
{
    layout->Flags |= EDK2_HANDOFF_LAYOUT_CPUPERF;
    if (edk2_handoff_build(adt, adt_size, layout, handoff, 0x10000) != 0 || OpenBootHandoffValidate(handoff) != EFI_SUCCESS ||
        perf_rec(handoff) != NULL ||
        OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_SMP) == NULL) {
        fprintf(stderr, "cpuperf producer: record not omitted cleanly: %s\n", what);
        abort();
    }
}

static void producer_bad_table_omits_record(void *adt, size_t adt_size, EDK2_HANDOFF_LAYOUT *layout, OPENBOOT_UEFI_HANDOFF *handoff)
{
    UINT8 *copy = malloc(adt_size);
    UINT32 len;
    UINT8 *v;
    char path[32];

    assert(copy != NULL);
    layout_init(layout, (CONST OPENBOOT_RUNTIME_DESCRIPTOR *)layout->RuntimeDescriptors, layout->FirmwarePairs);
    debug_layout(layout);
    layout->ServiceCpuIndex = 16;
    layout->GuestCpuCount = 16;

    /* the unchanged copy still yields the record (the walker and the copy are sound) */
    memcpy(copy, adt, adt_size);
    layout->Flags |= EDK2_HANDOFF_LAYOUT_CPUPERF;
    assert(edk2_handoff_build(copy, adt_size, layout, handoff, 0x10000) == 0 && perf_rec(handoff) != NULL);

    /* first byte of voltage-states5-sram row 0 changed: first row != 1308000 */
    memcpy(copy, adt, adt_size);
    v = adt_prop(copy, adt_size, "arm-io/pmgr", "voltage-states5-sram", &len);
    assert(v != NULL && len == 160);
    v[0] ^= 0xff;
    expect_no_record(copy, adt_size, layout, handoff, "states5 row 0 byte 0");
    /* the other two tables, each on its own */
    memcpy(copy, adt, adt_size);
    v = adt_prop(copy, adt_size, "arm-io/pmgr", "voltage-states22-sram", &len);
    assert(v != NULL && len == 120);
    v[3] ^= 0x01;
    expect_no_record(copy, adt_size, layout, handoff, "states22 row 0");
    memcpy(copy, adt, adt_size);
    v = adt_prop(copy, adt_size, "arm-io/pmgr", "voltage-states23-sram", &len);
    assert(v != NULL && len == 120);
    v[0] ^= 0x01;
    expect_no_record(copy, adt_size, layout, handoff, "states23 row 0");
    /* a row in the middle changes: the table is no longer the T6050 one (and not increasing) */
    memcpy(copy, adt, adt_size);
    v = adt_prop(copy, adt_size, "arm-io/pmgr", "voltage-states23-sram", &len);
    memcpy(v + 8 * 5, v + 8 * 4, 4); /* row 5 == row 4: not strictly increasing */
    expect_no_record(copy, adt_size, layout, handoff, "states23 row 5 == row 4");
    /* a table of another length: the length field says 157 bytes (the padded size stays 160, the tree keeps its shape) */
    memcpy(copy, adt, adt_size);
    v = adt_prop(copy, adt_size, "arm-io/pmgr", "voltage-states5-sram", &len);
    memcpy(v - 4, (UINT32[]){157}, 4);
    expect_no_record(copy, adt_size, layout, handoff, "states5-sram length 157");
    memcpy(copy, adt, adt_size);
    v = adt_prop(copy, adt_size, "arm-io/pmgr", "voltage-states22-sram", &len);
    memcpy(v - 4, (UINT32[]){117}, 4);
    expect_no_record(copy, adt_size, layout, handoff, "states22-sram length 117");
    /* a table missing (property renamed) */
    memcpy(copy, adt, adt_size);
    v = adt_prop(copy, adt_size, "arm-io/pmgr", "voltage-states5-sram", &len);
    memcpy(v - 36 + 19, "X", 1); /* the 32-byte name field sits 36 bytes before the value: "voltage-states5-sraX" */
    expect_no_record(copy, adt_size, layout, handoff, "states5-sram renamed");

    /* a CPU property missing or a cluster inconsistent */
    memcpy(copy, adt, adt_size);
    v = adt_prop(copy, adt_size, "cpus/cpu3", "l2-cache-size", &len);
    assert(v != NULL && len == 4);
    memcpy(v - 36 + 12, "X", 1); /* "l2-cache-sizX" */
    expect_no_record(copy, adt_size, layout, handoff, "cpu3 l2-cache-size missing");
    memcpy(copy, adt, adt_size);
    v = adt_prop(copy, adt_size, "cpus/cpu9", "cluster-type", &len);
    memcpy(v - 36 + 12, "X", 1); /* "cluster-typX": cpu9 has no cluster-type */
    expect_no_record(copy, adt_size, layout, handoff, "cpu9 cluster-type missing");
    memcpy(copy, adt, adt_size);
    v = adt_prop(copy, adt_size, "cpus/cpu0", "cluster-id", &len);
    memcpy(v - 36 + 9, "X", 1); /* "cluster-iX": cpu0 has no cluster-id */
    expect_no_record(copy, adt_size, layout, handoff, "cpu0 cluster-id missing");
    memcpy(copy, adt, adt_size);
    v = adt_prop(copy, adt_size, "cpus/cpu7", "l2-cache-size", &len);
    v[3] ^= 0x01; /* cpu7 L2 differs from cpu6 in the same cluster */
    expect_no_record(copy, adt_size, layout, handoff, "cpu7 L2 size differs");
    memcpy(copy, adt, adt_size);
    v = adt_prop(copy, adt_size, "cpus/cpu13", "cluster-type", &len);
    assert(v != NULL && len == 2 && v[0] == 'P');
    v[0] = 'M'; /* one cpu of cluster 2 says M */
    expect_no_record(copy, adt_size, layout, handoff, "cpu13 cluster-type differs");
    memcpy(copy, adt, adt_size);
    v = adt_prop(copy, adt_size, "cpus/cpu14", "cluster-id", &len);
    assert(v != NULL && len == 4);
    v[0] = 4; /* cluster id >= 4 */
    expect_no_record(copy, adt_size, layout, handoff, "cpu14 cluster-id 4");
    memcpy(copy, adt, adt_size);
    v = adt_prop(copy, adt_size, "cpus/cpu14", "cluster-id", &len);
    v[0] = 3; /* cluster id 3 has no table */
    expect_no_record(copy, adt_size, layout, handoff, "cpu14 cluster-id 3");
    /* T16 review S1: the type of a cluster must fit the table it is paired with (voltage-states5-sram is the P table, 22/23 are not).
     * cpu0-5 (cluster 0, table states22) all say P: consistent inside the cluster, but the 15-row M table would be described as P. */
    memcpy(copy, adt, adt_size);
    for (UINT32 i = 0; i < 6; i++) {
        snprintf(path, sizeof(path), "cpus/cpu%u", (unsigned)i);
        v = adt_prop(copy, adt_size, path, "cluster-type", &len);
        assert(v != NULL && len == 2 && v[0] == 'M');
        v[0] = 'P';
    }
    expect_no_record(copy, adt_size, layout, handoff, "cluster 0 (states22) typed P");
    /* cpu6-11 (cluster 1, table states23) typed P */
    memcpy(copy, adt, adt_size);
    for (UINT32 i = 6; i < 12; i++) {
        snprintf(path, sizeof(path), "cpus/cpu%u", (unsigned)i);
        v = adt_prop(copy, adt_size, path, "cluster-type", &len);
        assert(v != NULL && len == 2 && v[0] == 'M');
        v[0] = 'P';
    }
    expect_no_record(copy, adt_size, layout, handoff, "cluster 1 (states23) typed P");
    /* cpu12-15 (cluster 2, table states5) all say M: the 20-row P table would be given to a cluster typed M */
    memcpy(copy, adt, adt_size);
    for (UINT32 i = 12; i < 16; i++) {
        snprintf(path, sizeof(path), "cpus/cpu%u", (unsigned)i);
        v = adt_prop(copy, adt_size, path, "cluster-type", &len);
        assert(v != NULL && len == 2 && v[0] == 'P');
        v[0] = 'M';
    }
    expect_no_record(copy, adt_size, layout, handoff, "cluster 2 (states5) typed M");
    /* IDs not dense from 0: cpu0-5 move to cluster 1 and cluster 0 vanishes */
    memcpy(copy, adt, adt_size);
    for (UINT32 i = 0; i < 6; i++) {
        snprintf(path, sizeof(path), "cpus/cpu%u", (unsigned)i);
        v = adt_prop(copy, adt_size, path, "cluster-id", &len);
        v[0] = 1;
    }
    expect_no_record(copy, adt_size, layout, handoff, "cluster ids {1,2} not dense from 0");
    free(copy);
}

int main(void)
{
    static OPENBOOT_RUNTIME_DESCRIPTOR runtime[3];
    static UINT8 firmware[16] __attribute__((aligned(16384)));
    OPENBOOT_NVME_FIRMWARE_PAIR pair = {(UINT64)(UINTN)firmware, sizeof(firmware)};
    EDK2_HANDOFF_LAYOUT layout;
    OPENBOOT_UEFI_HANDOFF *handoff;
    OPENBOOT_XHCI_EXTENSION *x[8];
    OPENBOOT_NVME_EXTENSION *nvme;
    OPENBOOT_RTC_EXTENSION *rtc;
    OPENBOOT_NVSTORE_EXTENSION *nvstore;
    OPENBOOT_SMP_EXTENSION *smp;
    OPENBOOT_AIC_EXTENSION *aic;
    OPENBOOT_SERIAL_EXTENSION *serial;
    OPENBOOT_RUNTIME_EXTENSION *runtime_ext;
    OPENBOOT_DEBUG_EXTENSION *d;
    OPENBOOT_EL2_EXTENSION *el2;
    OPENBOOT_VXHCI_EXTENSION *vx;
    UINTN others;
    void *adt;
    size_t adt_size;

    boot_cpu_idx = 0;
    memset(aic_mmio, 0, sizeof(aic_mmio));
    aic_mmio[1] = 0x800;
    aic_mmio[3] = 0x800;
    runtime[0].Type = EfiRuntimeServicesCode;
    runtime[0].PhysicalStart = 0x80000000;
    runtime[0].VirtualStart = 0xffff800080000000ULL;
    runtime[0].NumberOfPages = 4;
    runtime[0].Attribute = EFI_MEMORY_RUNTIME | EFI_MEMORY_XP;
    runtime[1].Type = EfiRuntimeServicesData;
    runtime[1].PhysicalStart = 0x80010000;
    runtime[1].VirtualStart = 0xffff800080010000ULL;
    runtime[1].NumberOfPages = 2;
    runtime[1].Attribute = EFI_MEMORY_RUNTIME;
    runtime[2].Type = EfiMemoryMappedIO;
    runtime[2].PhysicalStart = 0x280400000ULL;
    runtime[2].VirtualStart = 0xffff800028040000ULL;
    runtime[2].NumberOfPages = 1;
    runtime[2].Attribute = EFI_MEMORY_RUNTIME | EFI_MEMORY_UC;

    adt = read_adt(&adt_size);
    layout_init(&layout, runtime, &pair);
    handoff = calloc(1, 0x10000);
    assert(handoff != NULL);
    assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);
    assert(OpenBootHandoffValidate(handoff) == EFI_SUCCESS);

    /* OFF: one record per controller, drd0 included, DART = reg[1] (K22: the proven instance). */
    assert(xhci_records(handoff, x) == 3);
    assert(x[0]->ControllerBase == 0x2a2280000ULL && x[0]->DartBase == 0x2a2f80000ULL);
    assert(x[0]->DartVmBase == 0x10000004000ULL && x[0]->DartSid == 1);
    assert(x[1]->ControllerBase == 0x2aa280000ULL && x[1]->DartBase == 0x2aaf80000ULL);
    assert(x[1]->DartVmBase == 0x10000004000ULL && x[1]->DartSid == 1);
    assert(x[2]->ControllerBase == 0x382280000ULL && x[2]->DartBase == 0x382f80000ULL);
    assert(x[2]->DartVmBase == 0x10000004000ULL && x[2]->DartSid == 1);
    assert(OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_DEBUG) == NULL);
    assert(OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_EL2) == NULL);
    nvme = (VOID *)OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_NVME);
    assert(nvme != NULL && nvme->NvmeBase == 0x45dcc0000ULL);
    assert(nvme->AscBase == 0x419600000ULL && nvme->SartBase == 0x41dc50000ULL);
    assert(nvme->QueueEntries == 64 && nvme->FirmwarePairCount == 1);
    assert(nvme->FirmwarePairs[0].Address == pair.Address);
    rtc = (VOID *)OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_RTC);
    assert(rtc != NULL && rtc->CounterFrequency == 24000000);
    assert(rtc->CounterValue == layout.RtcCounterValue && rtc->Flags == 0);
    /*
     * A caller-supplied PMU reading is not enough: the runtime ADT carries no
     * proven calendar-zero source (observation: zero point UNRESOLVED), so the epoch
     * flag must stay clear and EpochSeconds must stay zero.
     */
    layout.Flags = EDK2_HANDOFF_LAYOUT_PMU_RTC_VALID;
    layout.RtcUpcountTicks = 32768;
    layout.RtcOffsetTicks = 0;
    assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);
    assert(OpenBootHandoffValidate(handoff) == EFI_SUCCESS);
    rtc = (VOID *)OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_RTC);
    assert(rtc != NULL && rtc->Flags == 0 && rtc->EpochSeconds == 0);
    /*
     * The EL2 reader (PMU_RTC=1) asserts the Unix epoch with PMU_RTC_UNIX: the live sample of rtc-epoch.md section 9, upcount scaled
     * to 32768 Hz, gives 2026-11-05T03:49:45Z, paired with the reader's counter value.
     */
    /* the project's layout-flag registry: PMU_RTC_UNIX is BIT8 (BIT6 CPUPERF, BIT7 BOOTPOLICY, BIT9 CPU speed belong to other branches) */
    assert(EDK2_HANDOFF_LAYOUT_PMU_RTC_UNIX == (1U << 8));
    layout.Flags = EDK2_HANDOFF_LAYOUT_PMU_RTC_VALID | EDK2_HANDOFF_LAYOUT_PMU_RTC_UNIX;
    layout.RtcUpcountTicks = 913371323716ULL >> 1;
    layout.RtcOffsetTicks = 58324210322098LL;
    assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);
    assert(OpenBootHandoffValidate(handoff) == EFI_SUCCESS);
    rtc = (VOID *)OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_RTC);
    assert(rtc != NULL && rtc->Flags == OPENBOOT_RTC_EPOCH_VALID && rtc->EpochSeconds == 1793850585ULL);
    assert(rtc->CounterFrequency == 24000000 && rtc->CounterValue == layout.RtcCounterValue);
    assert(edk2_handoff_rtc(handoff) == rtc);
    /* the assertion alone, without a reading, or a reading that lands outside the plausibility band, produces no epoch */
    layout.Flags = EDK2_HANDOFF_LAYOUT_PMU_RTC_UNIX;
    assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);
    rtc = (VOID *)OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_RTC);
    assert(rtc != NULL && rtc->Flags == 0 && rtc->EpochSeconds == 0);
    layout.Flags = EDK2_HANDOFF_LAYOUT_PMU_RTC_VALID | EDK2_HANDOFF_LAYOUT_PMU_RTC_UNIX;
    layout.RtcUpcountTicks = 32768;
    layout.RtcOffsetTicks = 0;
    assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);
    rtc = (VOID *)OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_RTC);
    assert(rtc != NULL && rtc->Flags == 0 && rtc->EpochSeconds == 0);
    layout.Flags = 0;
    layout.RtcUpcountTicks = 0;
    layout.RtcOffsetTicks = 0;
    nvstore = (VOID *)OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_NVSTORE);
    assert(nvstore != NULL && nvstore->VariableBase == 0x700000);
    assert(nvstore->VariableSize == 0x10000);
    assert((nvstore->Flags & ~(OPENBOOT_NVSTORE_WRITE_ENABLE |
                               OPENBOOT_NVSTORE_CLOCK_CONFIGURED)) == 0);
    assert((nvstore->Flags & OPENBOOT_NVSTORE_CLOCK_CONFIGURED) != 0);
    assert(nvstore->NclkHz == 405000000 && nvstore->SpiClockPeriodNs == 25);
    assert(nvstore->SpiClockHz == 40000000 && nvstore->ClockReserved == 0);
    assert(nvstore->JedecId == 0xC88317 && nvstore->SectorCount == 2048);
    smp = (VOID *)OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_SMP);
    assert(smp != NULL && smp->CpuCount == 18 && smp->BootCpuIndex == 0);
    for (UINTN cpu = 0; cpu < 18; cpu++) {
        assert(smp->Cpus[cpu].Mpidr == test_mpidr(cpu)); /* real MPIDRs, not ADT reg */
        assert(smp->Cpus[cpu].Mpidr != 0);
        assert(smp->Cpus[cpu].ReleaseAddress == 0x80010000ULL + cpu * 0x40);
        assert(smp->Cpus[cpu].ImplReg != 0);
        /* the MADT's value is the one PSCI registers: affinity bits only, accepted by psci_register_cpu */
        assert(psci_register_cpu((u32)cpu, smp->Cpus[cpu].Mpidr) == 0);
    }
    psci_clear_cpus();
    /* the boot core is the guest's VMPIDR source: it must be first and read 0x040000 (affinity bits of 0x80040000) */
    assert(smp->BootCpuIndex == 0 && smp->Cpus[0].Mpidr == 0x040000ULL);
    /* a core without a started spin-table entry fails the build rather than publishing reg */
    test_mpidr_missing_cpu = 7;
    assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) != 0);
    test_mpidr_missing_cpu = -1;
    assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);
    smp = (VOID *)OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_SMP);
    aic = (VOID *)OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_AIC);
    assert(aic != NULL && aic->Cap0 == 0x800 && aic->MaxNumIrq == 0x800);
    assert(aic->IrqCount == 0x800 && aic->TimerVector == 0 && aic->TimerFlags == 0);
    for (UINTN cpu = 0; cpu < 18; cpu++)
        assert(aic->Vectors[cpu] == 69 + 32 * (cpu / 6) + 3 * (cpu % 6));
    serial = (VOID *)OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_SERIAL);
    assert(serial != NULL && serial->Flags == OPENBOOT_SERIAL_SAMSUNG);
    assert(serial->UartBase == 0x505200000ULL && serial->UartIrq == 1359);
    {
        /* KD_VUART: the same record, same size, names the guest's virtual PL011 (kdvuart.h) and validates; with the SBSA bit the SBSA flavour */
        UINT32 saved = layout.Flags;
        layout.Flags |= EDK2_HANDOFF_LAYOUT_KDVUART;
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);
        serial = (VOID *)OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_SERIAL);
        assert(serial != NULL && serial->Flags == OPENBOOT_SERIAL_VUART_PL011);
        assert(serial->UartBase == 0x1F002000000ULL && serial->UartIrq == 0);
        assert(serial->Header.Size == sizeof(*serial));
        layout.Flags |= EDK2_HANDOFF_LAYOUT_KDVUART_SBSA;
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);
        serial = (VOID *)OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_SERIAL);
        assert(serial != NULL && serial->Flags == OPENBOOT_SERIAL_VUART_SBSA);
        layout.Flags = saved;
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);
        serial = (VOID *)OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_SERIAL);
        assert(serial != NULL && serial->Flags == OPENBOOT_SERIAL_SAMSUNG);
    }
    assert(handoff->PsciConduit == OPENBOOT_PSCI_CONDUIT_HVC);
    assert(handoff->PsciVersion == 0x00010001U);
    assert((handoff->Flags & OPENBOOT_HANDOFF_HAS_PSCI) != 0);
    runtime_ext = (VOID *)OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_RUNTIME);
    assert(runtime_ext != NULL && runtime_ext->DescriptorCount == 3);
    others = sizeof(*handoff) + sizeof(*nvme) + sizeof(*rtc) + sizeof(*nvstore) +
             sizeof(*smp) + sizeof(*aic) + sizeof(*serial) + sizeof(*runtime_ext) +
             3 * sizeof(OPENBOOT_RUNTIME_DESCRIPTOR);
    assert(handoff->TotalSize == others + 3 * sizeof(OPENBOOT_XHCI_EXTENSION));

    /* The AIC record's vector and cluster count come from the ADT (device-config C2), they are no longer required to be 18 and 3. */
    {
        void *copy = malloc(adt_size);
        UINT32 len;
        UINT8 *main_cpus;
        UINT32 value;

        assert(copy != NULL);
        memcpy(copy, adt, adt_size);
        main_cpus = adt_prop(copy, adt_size, "arm-io/aic", "#main-cpus", &len);
        assert(main_cpus != NULL && len == 4);
        layout.GuestCpuCount = 12;
        value = 12;                           /* cpu0..cpu11: clusters 0 and 1 of the M5 Pro's 6-core clusters */
        memcpy(main_cpus, &value, 4);
        assert(edk2_handoff_build(copy, adt_size, &layout, handoff, 0x10000) == 0);
        aic = (VOID *)OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_AIC);
        assert(aic != NULL && aic->VectorCount == 12 && aic->ClusterCount == 2);
        for (UINTN cpu = 0; cpu < 12; cpu++)
            assert(aic->Vectors[cpu] == 69 + 32 * (cpu / 6) + 3 * (cpu % 6));
        value = 19;                           /* more than the record holds: refused */
        memcpy(main_cpus, &value, 4);
        assert(edk2_handoff_build(copy, adt_size, &layout, handoff, 0x10000) != 0);
        value = 0;
        memcpy(main_cpus, &value, 4);
        assert(edk2_handoff_build(copy, adt_size, &layout, handoff, 0x10000) != 0);
        free(copy);
        layout.GuestCpuCount = 18;
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);
        aic = (VOID *)OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_AIC);
        assert(aic->VectorCount == 18 && aic->ClusterCount == 3); /* the M5 Pro values, unchanged */
    }

    /* Debug mode: the last node is hidden from SMP, AIC keeps 18 vectors (DC-3, M2a step 1). */
    debug_layout(&layout);
    layout.DebugCpuIndex = 16;            /* not the last node: refused (DC-3) */
    assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) != 0);
    layout.DebugCpuIndex = 17;
    layout.GuestCpuCount = 17;
    assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);
    assert(OpenBootHandoffValidate(handoff) == EFI_SUCCESS);
    smp = (VOID *)OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_SMP);
    assert(smp->CpuCount == 17);
    for (UINTN cpu = 0; cpu < 17; cpu++)
        assert(smp->Cpus[cpu].Mpidr != 0x010205ULL); /* the debug core stays out of the guest */
    assert(smp->Cpus[0].Mpidr == 0x040000ULL);
    aic = (VOID *)OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_AIC);
    assert(aic->VectorCount == 18);

    /* The guest CPU count is the caller's (the alive prefix below the held cores): fewer than the non-debug count
     * is published as is, none or more than the non-debug count is refused. */
    layout.GuestCpuCount = 2;
    assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);
    assert(OpenBootHandoffValidate(handoff) == EFI_SUCCESS);
    smp = (VOID *)OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_SMP);
    assert(smp->CpuCount == 2 && smp->BootCpuIndex == 0);
    assert(smp->Cpus[0].Mpidr == 0x040000ULL && smp->Cpus[1].Mpidr == test_mpidr(1));
    layout.GuestCpuCount = 0;
    assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) != 0);
    layout.GuestCpuCount = 18;           /* more than the 17 non-debug cores */
    assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) != 0);
    layout.GuestCpuCount = 17;
    assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);

    /* debug_mpidr_is_the_measured_one: the record carries the debug core's own MPIDR, never the ADT reg; none is refused. */
    layout.GuestCpuCount = 17;
    layout.DebugCpuMpidr = 0x010205;
    assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);
    assert(debug_rec(handoff)->CpuMpidr == 0x010205);
    layout.DebugCpuMpidr = 0x010206;
    assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);
    assert(debug_rec(handoff)->CpuMpidr == 0x010206);
    layout.DebugCpuMpidr = 0;
    assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) != 0);
    layout.DebugCpuMpidr = 0x010205;

    /* service_cpu_is_never_listed: the guest's prefix stops below the service core. */
    layout.ServiceCpuIndex = 16;
    layout.GuestCpuCount = 17;
    assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) != 0);
    layout.GuestCpuCount = 16;
    assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);
    assert(OpenBootHandoffValidate(handoff) == EFI_SUCCESS);
    smp = (VOID *)OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_SMP);
    assert(smp->CpuCount == 16);
    for (UINTN cpu = 0; cpu < 16; cpu++)
        assert(smp->Cpus[cpu].Mpidr != test_mpidr(16) && smp->Cpus[cpu].Mpidr != 0x010205ULL);
    layout.ServiceCpuIndex = 0;          /* the boot core can never be the service core */
    assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) != 0);
    layout.ServiceCpuIndex = -1;
    layout.GuestCpuCount = 17;
    assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);

    /* ON: no record names drd0 or its DART; EXT_DEBUG carries them. */
    assert(xhci_records(handoff, x) == 2);
    assert(x[0]->ControllerBase == 0x2aa280000ULL && x[1]->ControllerBase == 0x382280000ULL);
    d = debug_rec(handoff);
    assert(d && d->ControllerBase == 0x2a2280000ULL && d->DartBase == 0x2a2f80000ULL);
    assert(d->CpuMpidr == 0x010205 && d->RangeCount == 3 && d->Flags == 0);
    assert(d->Ranges[0].Base == 0x10023000000ULL && d->Ranges[0].Size == 0x400000);
    assert(handoff->TotalSize == others + 2 * sizeof(OPENBOOT_XHCI_EXTENSION) +
           sizeof(OPENBOOT_DEBUG_EXTENSION));

    /* Each row edits the valid debug handoff in place and must be refused. */
    for (UINTN row = 0; row < sizeof(invalid_debug_handoffs) / sizeof(invalid_debug_handoffs[0]); row++) {
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);
        invalid_debug_handoffs[row].mutate(handoff);
        reseal(handoff);
        if (OpenBootHandoffValidate(handoff) != EFI_INVALID_PARAMETER) {
            fprintf(stderr, "accepted: %s\n", invalid_debug_handoffs[row].name);
            abort();
        }
    }

    /* The debug port is skipped even when its bit is set; usb-drd1 and usb-drd2 are what stage-1 hands over. */
    layout.XhciPorts = 0x7;
    assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);
    assert(xhci_records(handoff, x) == 2 && x[0]->ControllerBase == 0x2aa280000ULL &&
           x[1]->ControllerBase == 0x382280000ULL);

    /* A single port bit describes exactly that controller. */
    layout.XhciPorts = 0x2;
    assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);
    assert(xhci_records(handoff, x) == 1 && x[0]->ControllerBase == 0x2aa280000ULL);

    /* No controller described at all is not an error. */
    layout.XhciPorts = 0;
    assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);
    assert(OpenBootHandoffValidate(handoff) == EFI_SUCCESS);
    assert(OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_XHCI) == NULL);

    /* The producer refuses a reserved range inside SystemMemory (Review Focus 2), the AIC or the frame buffer. */
    layout.XhciPorts = 0x6;
    layout.DebugRanges[2] = (OPENBOOT_DEBUG_RANGE){layout.Core.SystemMemoryBase + 0x1000, 0x1000};
    assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) != 0);
    layout.DebugRanges[2] = (OPENBOOT_DEBUG_RANGE){0x280400000ULL, 0x1000};
    assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) != 0);
    layout.DebugRanges[2] = (OPENBOOT_DEBUG_RANGE){0x200000000ULL, 0x1000};
    layout.Core.Flags |= OPENBOOT_HANDOFF_HAS_FRAME_BUFFER;
    layout.Core.FrameBufferBase = 0x200000000ULL;
    layout.Core.FrameBufferSize = 0x10000;
    assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) != 0);

    /* produce_smp_18_without_debug_cpu and dark_layout_keeps_ranges_and_usbpt: a DARK boot gave cpu17 to the guest (smp_release_dbg). The layout keeps the
     * debug flag, EL2's ranges and the USB ports; DebugCpuIndex is -1, the DEBUG record carries CpuMpidr 0 (none), and no CPU is dropped from the SMP list. */
    layout_init(&layout, runtime, &pair);
    debug_layout(&layout);
    layout.DebugCpuIndex = -1;
    layout.DebugCpuMpidr = 0;
    layout.GuestCpuCount = 18;
    assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);
    assert(OpenBootHandoffValidate(handoff) == EFI_SUCCESS);
    smp = (VOID *)OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_SMP);
    assert(smp->CpuCount == 18 && smp->Cpus[17].Mpidr == test_mpidr(17));
    aic = (VOID *)OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_AIC);
    assert(aic->VectorCount == 18);
    d = debug_rec(handoff);
    assert(d && d->CpuMpidr == 0 && d->RangeCount == 3);
    assert(d->Ranges[0].Base == 0x10023000000ULL && d->Ranges[0].Size == 0x400000);
    assert(d->ControllerBase == 0x2a2280000ULL && d->DartBase == 0x2a2f80000ULL);
    assert(xhci_records(handoff, x) == 2); /* the passed ports (drd1, drd2) are described exactly as with a debug core */
    layout.GuestCpuCount = 17; /* fewer than all 18 is still the caller's choice */
    assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);
    smp = (VOID *)OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_SMP);
    assert(smp->CpuCount == 17);
    layout.GuestCpuCount = 19; /* never more than the ADT's CPUs */
    assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) != 0);
    layout.GuestCpuCount = 18;
    layout.DebugCpuMpidr = 0x010205; /* a measured MPIDR with no debug core */
    assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) != 0);
    layout.DebugCpuMpidr = 0;
    layout.DebugCpuIndex = 17; /* a debug core with no MPIDR (and then 17 CPUs, not 18) */
    assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) != 0);

    /* EL1 under OpenBoot's EL2: the record names the flags and the FIQ_DONE function ID, and needs the HVC conduit. */
    layout_init(&layout, runtime, &pair);
    layout.Flags = EDK2_HANDOFF_LAYOUT_EL2;
    layout.El2Flags = OPENBOOT_EL2_GUEST_CNTP_FIQ | OPENBOOT_EL2_PC_SAMPLER;
    assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);
    assert(OpenBootHandoffValidate(handoff) == EFI_SUCCESS);
    el2 = (VOID *)OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_EL2);
    assert(el2 != NULL && el2->Version == 1 && el2->Reserved == 0);
    assert(el2->Flags == (OPENBOOT_EL2_GUEST_CNTP_FIQ | OPENBOOT_EL2_PC_SAMPLER));
    assert(el2->FiqDoneFid == 0xC6000001U);
    psci_init(PSCI_CONDUIT_NONE, NULL);
    assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) != 0);
    psci_init(PSCI_CONDUIT_HVC, NULL);

    /* vxhci_record_produced_with_el2_only */
    layout_init(&layout, runtime, &pair);
    layout.Flags = EDK2_HANDOFF_LAYOUT_EL2 | EDK2_HANDOFF_LAYOUT_VXHCI;
    layout.El2Flags = OPENBOOT_EL2_GUEST_CNTP_FIQ;
    layout.VxhciBase = 0x1F001000000ULL;
    layout.VxhciIntid = 96;
    assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);
    assert(OpenBootHandoffValidate(handoff) == EFI_SUCCESS);
    vx = (VOID *)OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_VXHCI);
    assert(vx != NULL && vx->Header.Size == 40 && vx->Header.Reserved == 0);
    assert(vx->Version == 1 && vx->Intid == 96 && vx->Base == 0x1F001000000ULL && vx->Size == 0x10000);
    assert(OpenBootHandoffFindNextExtension(handoff, OPENBOOT_EXT_VXHCI, &vx->Header) == NULL);
    layout_init(&layout, runtime, &pair);
    layout.Flags = EDK2_HANDOFF_LAYOUT_VXHCI;
    layout.VxhciBase = 0x1F001000000ULL;
    layout.VxhciIntid = 96;
    assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);
    assert(OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_VXHCI) == NULL);
    layout_init(&layout, runtime, &pair);
    layout.Flags = EDK2_HANDOFF_LAYOUT_EL2;
    layout.El2Flags = OPENBOOT_EL2_GUEST_CNTP_FIQ;
    layout.VxhciBase = 0x1F001000000ULL;
    layout.VxhciIntid = 96;
    assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);
    assert(OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_VXHCI) == NULL);
    layout_init(&layout, runtime, &pair);
    layout.Flags = EDK2_HANDOFF_LAYOUT_EL2 | EDK2_HANDOFF_LAYOUT_VXHCI;
    layout.El2Flags = OPENBOOT_EL2_GUEST_CNTP_FIQ;
    layout.VxhciBase = 0x1F001000000ULL;
    layout.VxhciIntid = 20;
    assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) != 0);

    /* vans_record_replaces_nvme_and_ans_start: EL2 + VANS writes EXT_VANS and neither the real-ANS record nor EXT_ANS_START; without the flag the
     * record is the real one; the flag without EL2 or with a bad window is refused */
    {
        OPENBOOT_VANS_EXTENSION *vans;
        EDK2_HANDOFF_LAYOUT saved = layout;

        layout_init(&layout, runtime, &pair);
        layout.Flags = EDK2_HANDOFF_LAYOUT_EL2 | EDK2_HANDOFF_LAYOUT_VANS;
        layout.El2Flags = OPENBOOT_EL2_GUEST_CNTP_FIQ;
        layout.VansBase = 0x1F001100000ULL;
        layout.VansIntid = 97;
        layout.VansCca = 1;
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);
        assert(OpenBootHandoffValidate(handoff) == EFI_SUCCESS);
        vans = (VOID *)OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_VANS);
        assert(vans != NULL && vans->Header.Size == 40 && vans->Header.Reserved == 0 && vans->Reserved == 0);
        assert(vans->Base == 0x1F001100000ULL && vans->Size == 0x40000 && vans->Intid == 97 && vans->Cca == 1);
        assert(OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_NVME) == NULL);
        assert(OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_ANS_START) == NULL);
        layout.VansCca = 0;
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);
        assert(((OPENBOOT_VANS_EXTENSION *)(VOID *)OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_VANS))->Cca == 0);
        layout.VansCca = 2;
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) != 0);
        layout.VansCca = 1;
        layout.VansIntid = 20;
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) != 0);
        layout.VansIntid = 97;
        layout.VansBase = layout.Core.SystemMemoryBase + 0x1000;
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) != 0);
        layout.VansBase = 0x1F001100000ULL;
        layout.Flags = EDK2_HANDOFF_LAYOUT_VANS;
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) != 0);
        layout_init(&layout, runtime, &pair);
        layout.Flags = EDK2_HANDOFF_LAYOUT_EL2;
        layout.El2Flags = OPENBOOT_EL2_GUEST_CNTP_FIQ;
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);
        assert(OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_VANS) == NULL);
        assert(OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_NVME) != NULL);
        layout = saved;
    }
    /* wlan_record_v2_size_matches_validator (EDK2_HANDOFF_WLAN images): the EL2 sender and the FD's validator must agree on the record size and
     * version. An FD built before the v2 record (72 bytes, version 1) refuses the whole handoff of an EL2 that sends 104 bytes (2026-12-05 G4b review F1):
     * the numbers are written out here on purpose, so changing the record forces a deliberate edit of this test AND a rebuild of the FD. */
    {
        OPENBOOT_WLAN_EXTENSION *wlan;
        static const UINT8 esp[16] = {0x22, 0xE8, 0xFB, 0xA7, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
        static const UINT8 pin[8] = {1, 2, 3, 4, 5, 6, 7, 8};
        EDK2_HANDOFF_LAYOUT saved = layout;

        assert(sizeof(OPENBOOT_WLAN_EXTENSION) == 104 && OPENBOOT_WLAN_VERSION == 2U);
        layout_init(&layout, runtime, &pair);
        layout.Flags = EDK2_HANDOFF_LAYOUT_EL2 | EDK2_HANDOFF_LAYOUT_WLAN;
        layout.El2Flags = OPENBOOT_EL2_GUEST_CNTP_FIQ;
        layout.WlanEcamBase = 0x1F002000000ULL;
        layout.WlanBarBase = 0x1F002100000ULL;
        layout.WlanBarSize = 0x100000ULL;
        layout.WlanHvcFid = 0xC6000005U;
        layout.WlanN1Size = 31139056U;
        memcpy(layout.WlanN1Pin, pin, sizeof(pin));
        memcpy(layout.WlanEspGuid, esp, sizeof(esp));
        layout.WlanPinRequired = 1;
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);
        assert(OpenBootHandoffValidate(handoff) == EFI_SUCCESS);
        wlan = (VOID *)OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_WLAN);
        assert(wlan != NULL && wlan->Header.Size == 104 && wlan->Version == 2 && (wlan->Flags & OPENBOOT_WLAN_PIN_REQUIRED));
        assert(wlan->N1Size == 31139056U && memcmp(wlan->N1Pin, pin, sizeof(pin)) == 0);
        layout.WlanN1Size = 0; /* no pin: the record is still the 104-byte v2 one */
        layout.WlanPinRequired = 0;
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);
        assert(OpenBootHandoffValidate(handoff) == EFI_SUCCESS);
        wlan = (VOID *)OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_WLAN);
        assert(wlan != NULL && wlan->Header.Size == 104 && wlan->Version == 2 && wlan->N1Size == 0);
        /* MsiSpiCount (was Reserved2): the frame EL2 serves; the 32-SPI frame is written as 0 (the record an FD before the field takes), the TB frame as its
         * count, and a frame that would end above SPI 255 (OPENBOOT_WLAN_MSI_SPI_END) is a build failure */
        assert(wlan->MsiSpiCount == 0);
        layout.WlanMsiSpiCount = OPENBOOT_WLAN_MSI_SPI_COUNT;
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);
        wlan = (VOID *)OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_WLAN);
        assert(wlan != NULL && wlan->MsiSpiCount == 0);
        layout.WlanMsiSpiCount = OPENBOOT_TB_MSI_SPI_COUNT;
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);
        assert(OpenBootHandoffValidate(handoff) == EFI_SUCCESS);
        wlan = (VOID *)OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_WLAN);
        assert(wlan != NULL && wlan->MsiSpiCount == 96U && OPENBOOT_WLAN_MSI_SPI_BASE + wlan->MsiSpiCount == OPENBOOT_WLAN_MSI_SPI_END);
        layout.WlanMsiSpiCount = OPENBOOT_TB_MSI_SPI_COUNT + 1;
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) != 0);
        layout.WlanMsiSpiCount = 0;
        layout.WlanN1Size = 31139056U; /* a pin without its ESP is refused by the sender */
        memset(layout.WlanEspGuid, 0, sizeof(layout.WlanEspGuid));
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) != 0);
        layout = saved;
    }
    /* bootpolicy: an EL2 layout with the BOOTPOLICY flag, the vANS window and target INTERNAL writes one type-17 record, the size of the extension, with the ESP GUID of the
     * layout (the chosen entry's); the validator accepts the handoff; without the flag there is no record */
    {
        static const UINT8 esp[16] = {0x02, 0xeb, 0x4d, 0x18, 0x9c, 0x55, 0xf4, 0x4f, 0x94, 0x51, 0xdc, 0x8e, 0x64, 0x5c, 0xad, 0x76}; /* a synthetic ESP GUID */
        static const UINT8 stick[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
        OPENBOOT_BOOTPOLICY_EXTENSION *policy;
        EDK2_HANDOFF_LAYOUT saved = layout;

        layout_init(&layout, runtime, &pair);
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);
        assert(OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_BOOTPOLICY) == NULL);
        layout.Flags = EDK2_HANDOFF_LAYOUT_EL2 | EDK2_HANDOFF_LAYOUT_VANS | EDK2_HANDOFF_LAYOUT_BOOTPOLICY;
        layout.El2Flags = OPENBOOT_EL2_GUEST_CNTP_FIQ;
        layout.VansBase = 0x1F001100000ULL;
        layout.VansIntid = 97;
        layout.VansCca = 1;
        layout.BootTarget = OPENBOOT_BOOT_TARGET_INTERNAL;
        memcpy(layout.BootEspGuid, esp, 16); /* the chosen entry's GUID is E */
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);
        assert(OpenBootHandoffValidate(handoff) == EFI_SUCCESS);
        policy = (VOID *)OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_BOOTPOLICY);
        assert(policy != NULL && policy->Header.Size == sizeof(OPENBOOT_BOOTPOLICY_EXTENSION));
        /* the numbers of the ABI registry: a record type, a layout bit and an HVC id that no other stream holds */
        assert(policy->Header.Type == 17 && OPENBOOT_EXT_BOOTPOLICY == 17);
        assert(EDK2_HANDOFF_LAYOUT_BOOTPOLICY == BIT7 && OPENBOOT_HVC_FID_BOOT_FAIL == 0xC6000004U);
        assert(policy->Version == OPENBOOT_BOOTPOLICY_VERSION && policy->Target == OPENBOOT_BOOT_TARGET_INTERNAL);
        assert(memcmp(&policy->EspGuid, esp, 16) == 0);
        assert(OpenBootHandoffFindNextExtension(handoff, OPENBOOT_EXT_BOOTPOLICY, &policy->Header) == NULL);
        layout.BootTarget = OPENBOOT_BOOT_TARGET_REMOVABLE;
        memcpy(layout.BootEspGuid, stick, 16); /* a removable default: the record names that stick's partition, not the window's */
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);
        assert(OpenBootHandoffValidate(handoff) == EFI_SUCCESS);
        policy = (VOID *)OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_BOOTPOLICY);
        assert(policy != NULL && policy->Target == OPENBOOT_BOOT_TARGET_REMOVABLE && memcmp(&policy->EspGuid, stick, 16) == 0);
        /* the loader path travels to the record; an invalid one, one with a MENU target or one with no ESP is a build failure */
        strcpy((char *)layout.BootLoader, "\\EFI\\debian\\grubaa64.efi");
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);
        assert(OpenBootHandoffValidate(handoff) == EFI_SUCCESS);
        policy = (VOID *)OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_BOOTPOLICY);
        assert(policy != NULL && policy->Flags == OPENBOOT_BOOTPOLICY_F_LOADER && strcmp((const char *)policy->LoaderPath, "\\EFI\\debian\\grubaa64.efi") == 0);
        strcpy((char *)layout.BootLoader, "\\EFI\\..\\x.efi");
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) != 0);
        strcpy((char *)layout.BootLoader, "\\EFI\\x.efi");
        layout.BootTarget = OPENBOOT_BOOT_TARGET_MENU;
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) != 0);
        memset(layout.BootLoader, 0, sizeof(layout.BootLoader));
        layout.BootTarget = OPENBOOT_BOOT_TARGET_INTERNAL; /* INTERNAL names an ESP: a zero GUID is a build failure, never a guess */
        memset(layout.BootEspGuid, 0, 16);
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) != 0);
        /* ESP pending: the ESP of the internal Windows is found in the window decided after the handoff is built. The record is written with a zero GUID (the validator
         * refuses it as it stands) and edk2_handoff_set_boot_esp fills it and seals the CRC again, or downgrades the target to AUTO when the window holds no ESP */
        layout.Flags |= EDK2_HANDOFF_LAYOUT_BOOT_ESP_PENDING;
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);
        assert(OpenBootHandoffValidate(handoff) != EFI_SUCCESS);
        assert(edk2_handoff_set_boot_esp(handoff, esp));
        assert(OpenBootHandoffValidate(handoff) == EFI_SUCCESS);
        policy = (VOID *)OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_BOOTPOLICY);
        assert(policy != NULL && policy->Target == OPENBOOT_BOOT_TARGET_INTERNAL && memcmp(&policy->EspGuid, esp, 16) == 0);
        assert(!edk2_handoff_set_boot_esp(handoff, stick)); /* not pending any more: nothing changes */
        assert(memcmp(&policy->EspGuid, esp, 16) == 0);
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);
        assert(edk2_handoff_set_boot_esp(handoff, NULL)); /* no ESP in the window: AUTO, still a valid handoff */
        assert(OpenBootHandoffValidate(handoff) == EFI_SUCCESS);
        policy = (VOID *)OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_BOOTPOLICY);
        assert(policy != NULL && policy->Target == OPENBOOT_BOOT_TARGET_AUTO && policy->Flags == 0);
        strcpy((char *)layout.BootLoader, "\\EFI\\debian\\grubaa64.efi"); /* a loader path pending with the ESP is dropped when the ESP is not found */
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);
        assert(edk2_handoff_set_boot_esp(handoff, (const UINT8[16]){0}));
        assert(OpenBootHandoffValidate(handoff) == EFI_SUCCESS);
        policy = (VOID *)OpenBootHandoffFindExtension(handoff, OPENBOOT_EXT_BOOTPOLICY);
        assert(policy != NULL && policy->Target == OPENBOOT_BOOT_TARGET_AUTO && policy->Flags == 0 && policy->LoaderPath[0] == 0);
        memset(layout.BootLoader, 0, sizeof(layout.BootLoader));
        layout.Flags &= ~EDK2_HANDOFF_LAYOUT_BOOT_ESP_PENDING;
        memcpy(layout.BootEspGuid, esp, 16);
        layout.BootTarget = 4;
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) != 0);
        /* INTERNAL needs the vANS window, and any record needs EL2 */
        layout.BootTarget = OPENBOOT_BOOT_TARGET_INTERNAL;
        layout.Flags &= ~EDK2_HANDOFF_LAYOUT_VANS;
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) != 0);
        layout.Flags = EDK2_HANDOFF_LAYOUT_BOOTPOLICY;
        layout.BootTarget = OPENBOOT_BOOT_TARGET_REMOVABLE;
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) != 0);
        layout = saved;
    }
    /* usbpt: with EL2 + USBPT every passed port gets an EXT_USBPT record and its XHCI record the EL2_DART flag; the validator accepts the
     * result; with the flag clear the fields are ignored (the handoff is byte-identical); a port the XHCI records do not describe, an
     * INTID the guest cannot use, Cca/Hid out of range, a port above 7 or the flag without EL2 is refused; UsbptUninit marks one record */
    {
        OPENBOOT_USBPT_EXTENSION *pt[2];
        OPENBOOT_XHCI_EXTENSION *xr[8];
        OPENBOOT_UEFI_HANDOFF *plain = malloc(0x10000);
        EDK2_HANDOFF_LAYOUT saved = layout;
        UINT32 bad_intid[] = {31, 1020, 96, 97};

        assert(plain != NULL);
        layout_init(&layout, runtime, &pair);
        layout.Flags = EDK2_HANDOFF_LAYOUT_EL2;
        layout.El2Flags = OPENBOOT_EL2_GUEST_CNTP_FIQ;
        layout.XhciPorts = 0x6;
        assert(edk2_handoff_build(adt, adt_size, &layout, plain, 0x10000) == 0);
        layout.UsbptPorts = 0x6;
        layout.UsbptIntid[1] = 101;
        layout.UsbptIntid[2] = 102;
        layout.UsbptCca = 1;
        layout.UsbptUninit = 0x2;
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);
        assert(memcmp(handoff, plain, 0x10000) == 0);

        layout.Flags |= EDK2_HANDOFF_LAYOUT_USBPT;
        layout.UsbptCca = 0;
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);
        assert(OpenBootHandoffValidate(handoff) == EFI_SUCCESS);
        assert(xhci_records(handoff, xr) == 2);
        assert(xr[0]->Flags == OPENBOOT_XHCI_EL2_DART && xr[1]->Flags == OPENBOOT_XHCI_EL2_DART);
        pt[0] = (VOID *)OpenBootHandoffFindNextExtension(handoff, OPENBOOT_EXT_USBPT, NULL);
        assert(pt[0] != NULL);
        pt[1] = (VOID *)OpenBootHandoffFindNextExtension(handoff, OPENBOOT_EXT_USBPT, &pt[0]->Header);
        assert(pt[1] != NULL && OpenBootHandoffFindNextExtension(handoff, OPENBOOT_EXT_USBPT, &pt[1]->Header) == NULL);
        for (UINTN i = 0; i < 2; i++) {
            assert(pt[i]->Header.Size == 64 && pt[i]->Header.Reserved == 0 && pt[i]->Reserved == 0);
            assert(pt[i]->Version == 1 && pt[i]->Kind == 0 && pt[i]->Cca == 0 && pt[i]->Hid == 0);
            assert(pt[i]->Port == i + 1 && pt[i]->Intid == 101 + i);
            assert(pt[i]->Base == xr[i]->ControllerBase && pt[i]->Size == xr[i]->ControllerSize);
            assert(pt[i]->Flags == (i == 0 ? OPENBOOT_USBPT_F_UNINIT : 0));
        }

        layout.XhciPorts = 0x2;
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) != 0);
        debug_layout(&layout);
        layout.XhciPorts = 0x6;
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);
        layout.DebugPort = 2;
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) != 0);
        layout.Flags &= ~EDK2_HANDOFF_LAYOUT_DEBUG;
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);
        for (UINTN i = 0; i < sizeof(bad_intid) / sizeof(bad_intid[0]); i++) {
            layout.UsbptIntid[2] = bad_intid[i];
            assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) != 0);
        }
        layout.UsbptIntid[2] = 102;
        layout.UsbptCca = 2;
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) != 0);
        layout.UsbptCca = 0;
        layout.UsbptHid = 2;
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) != 0);
        layout.UsbptHid = 0;
        layout.UsbptPorts = 0x106;
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) != 0);
        layout.UsbptPorts = 0x6;
        layout.Flags &= ~EDK2_HANDOFF_LAYOUT_EL2;
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) != 0);
        free(plain);
        layout = saved;
    }
    /* mtp (P:T13): with EL2 and the MtpBase/MtpSize fields the producer writes exactly the two Kind 1 records (Port 0 the mailbox with
     * Intid and Flags, Port 1 the DockChannel window with neither), the validator accepts the result with its pair rule, they sit next
     * to Kind 0 records, and the same layout without MtpSize is the handoff as before; a lone window, no EL2, a window the guest cannot
     * map (unaligned, above 2^40), an INTID or a flag bit the validator refuses is a build failure */
    {
        OPENBOOT_USBPT_EXTENSION *pt[2];
        OPENBOOT_UEFI_HANDOFF *plain = malloc(0x10000);
        EDK2_HANDOFF_LAYOUT saved = layout;
        UINTN seen = 0;
        UINT32 xhci_ports;

        assert(plain != NULL);
        layout_init(&layout, runtime, &pair);
        layout.Flags = EDK2_HANDOFF_LAYOUT_EL2;
        layout.El2Flags = OPENBOOT_EL2_GUEST_CNTP_FIQ;
        xhci_ports = layout.XhciPorts;
        assert(edk2_handoff_build(adt, adt_size, &layout, plain, 0x10000) == 0);
        layout.MtpBase[0] = 0x294608000ULL;
        layout.MtpSize[0] = 0x4000;
        layout.MtpBase[1] = 0x294b34000ULL;
        layout.MtpSize[1] = 0x1000;
        layout.MtpFlags = OPENBOOT_USBPT_MTP_KBD_READY | OPENBOOT_USBPT_MTP_TP_LOADED;
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);
        assert(OpenBootHandoffValidate(handoff) == EFI_SUCCESS);
        assert(handoff->TotalSize == plain->TotalSize + 2 * sizeof(OPENBOOT_USBPT_EXTENSION));
        for (const OPENBOOT_EXTENSION_HEADER *e = NULL; (e = OpenBootHandoffFindNextExtension(handoff, OPENBOOT_EXT_USBPT, e)) != NULL;) {
            assert(seen < 2);
            pt[seen++] = (VOID *)e;
        }
        assert(seen == 2);
        for (UINTN i = 0; i < 2; i++) {
            assert(pt[i]->Header.Size == 64 && pt[i]->Header.Reserved == 0 && pt[i]->Reserved == 0);
            assert(pt[i]->Version == 1 && pt[i]->Kind == OPENBOOT_USBPT_KIND_MTP && pt[i]->Cca == 0);
            assert(pt[i]->Hid == OPENBOOT_USBPT_HID_OBHD0001 && pt[i]->Port == i);
        }
        assert(pt[0]->Base == 0x294608000ULL && pt[0]->Size == 0x4000 && pt[0]->Intid == 0 && pt[0]->Flags == 3);
        assert(pt[1]->Base == 0x294b34000ULL && pt[1]->Size == 0x1000 && pt[1]->Intid == 0 && pt[1]->Flags == 0);

        /* the same layout beside Kind 0 records (USBPT ports 1 and 2): four records, all valid */
        layout.Flags |= EDK2_HANDOFF_LAYOUT_USBPT;
        layout.XhciPorts = 0x6;
        layout.UsbptPorts = 0x6;
        layout.UsbptIntid[1] = 101;
        layout.UsbptIntid[2] = 102;
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);
        assert(OpenBootHandoffValidate(handoff) == EFI_SUCCESS);
        seen = 0;
        for (const OPENBOOT_EXTENSION_HEADER *e = NULL; (e = OpenBootHandoffFindNextExtension(handoff, OPENBOOT_EXT_USBPT, e)) != NULL;)
            seen++;
        assert(seen == 4);
        layout.Flags &= ~EDK2_HANDOFF_LAYOUT_USBPT;
        layout.XhciPorts = xhci_ports;
        layout.UsbptPorts = 0;

        /* an interrupt for Port 0 (stage 5), still valid */
        layout.MtpIntid = 98;
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);
        assert(OpenBootHandoffValidate(handoff) == EFI_SUCCESS);
        pt[0] = (VOID *)OpenBootHandoffFindNextExtension(handoff, OPENBOOT_EXT_USBPT, NULL);
        assert(pt[0] != NULL && pt[0]->Port == 0 && pt[0]->Intid == 98);
        for (UINT32 bad = 0; bad < 5; bad++) {
            static const UINT32 bad_intid[] = {1, 31, 1020, 96, 97};
            layout.MtpIntid = bad_intid[bad];
            assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) != 0);
        }
        layout.MtpIntid = 0;

        /* no MtpSize: the handoff is the one without the fields, byte for byte */
        {
            EDK2_HANDOFF_LAYOUT none = layout;

            none.MtpSize[0] = 0;
            none.MtpSize[1] = 0;
            assert(edk2_handoff_build(adt, adt_size, &none, handoff, 0x10000) == 0);
            assert(memcmp(handoff, plain, 0x10000) == 0);
        }

        /* refused: a lone window either way, flags the validator knows nothing of, unaligned or too high a window, no EL2 */
        layout.MtpSize[1] = 0;
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) != 0);
        layout.MtpSize[1] = 0x1000;
        layout.MtpSize[0] = 0;
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) != 0);
        layout.MtpSize[0] = 0x4000;
        layout.MtpFlags = 8;
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) != 0);
        layout.MtpFlags = 7;
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);
        layout.MtpBase[0] = 0x294608800ULL;
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) != 0);
        layout.MtpBase[0] = 0x294608000ULL;
        layout.MtpBase[1] = 0xFFFFFFFF000ULL;
        layout.MtpSize[1] = 0x2000;
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) != 0);
        layout.MtpBase[1] = 0x1000;
        layout.MtpSize[1] = 0x20000000000ULL; /* a window longer than 2^40 (base + size would not be the check) */
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) != 0);
        layout.MtpBase[1] = 0x294b34000ULL;
        layout.MtpSize[1] = 0x1000;
        layout.MtpBase[1] = 0;
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) != 0);
        layout.MtpBase[1] = 0x294b34000ULL;
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);
        layout.Flags &= ~EDK2_HANDOFF_LAYOUT_EL2;
        assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) != 0);
        free(plain);
        layout = saved;
    }
    layout.VxhciIntid = 96;
    layout.VxhciBase = layout.Core.SystemMemoryBase;
    assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) != 0);
    layout.VxhciBase = 0x1F001008000ULL;
    assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) != 0);

    /* The GOP shadow: the 2 MiB-aligned top of the window, none without a geometry, above a quarter of the window,
     * for a window top that is not 2 MiB-aligned (stage 2 could not force the shadow write-back) or for a width the
     * debug core's converter refuses (not 16 pixels a line). */
    assert(edk2_fb_shadow_base(0x10020000000ULL, 0x40000000ULL, 3456, 2234) == 0x1005E200000ULL);
    assert(edk2_fb_shadow_base(0x10020000000ULL, 0x40000000ULL, 0, 2234) == 0);
    assert(edk2_fb_shadow_base(0x10020000000ULL, 0x4000000ULL, 3456, 2234) == 0);
    assert(edk2_fb_shadow_base(0x10020100000ULL, 0x40000000ULL, 3456, 2234) == 0);
    assert(edk2_fb_shadow_base(0x10020000000ULL, 0x40000000ULL, 3464, 2234) == 0);

    /* With a shadow the GOP is BGRX8888 over it, stride width * 4, whatever the iBoot stride (14336 here). */
    memset(&layout.Core, 0, sizeof(layout.Core));
    edk2_fb_publish(&layout.Core, 0x10bd15f4000ULL, 14336, 3456, 2234, 0x1001e, 0x1005E200000ULL);
    assert(layout.Core.FrameBufferBase == 0x1005E200000ULL && layout.Core.FrameBufferStride == 13824);
    assert(layout.Core.FrameBufferSize == 0x1D74000);
    assert(layout.Core.FrameBufferWidth == 3456 && layout.Core.FrameBufferHeight == 2234);
    assert(layout.Core.PixelFormat == 1);
    assert(!layout.Core.RedMask && !layout.Core.GreenMask && !layout.Core.BlueMask);
    assert(layout.Core.Flags == OPENBOOT_HANDOFF_HAS_FRAME_BUFFER);

    /* Without one, the iBoot surface as today: 30 bpp is PixelBitMask x2r10g10b10, 32 bpp is BGRX8888. */
    memset(&layout.Core, 0, sizeof(layout.Core));
    edk2_fb_publish(&layout.Core, 0x10bd15f4000ULL, 13824, 3456, 2234, 0x1001e, 0);
    assert(layout.Core.FrameBufferBase == 0x10bd15f4000ULL && layout.Core.FrameBufferStride == 13824);
    assert(layout.Core.FrameBufferSize == 0x1D74000);
    assert(layout.Core.FrameBufferWidth == 3456 && layout.Core.FrameBufferHeight == 2234);
    assert(layout.Core.PixelFormat == 2 && layout.Core.RedMask == 0x3ff00000);
    assert(layout.Core.GreenMask == 0x000ffc00 && layout.Core.BlueMask == 0x000003ff);
    assert(layout.Core.Flags == OPENBOOT_HANDOFF_HAS_FRAME_BUFFER);
    memset(&layout.Core, 0, sizeof(layout.Core));
    edk2_fb_publish(&layout.Core, 0x10bd15f4000ULL, 14336, 3456, 2234, 32, 0);
    assert(layout.Core.FrameBufferStride == 14336 && layout.Core.FrameBufferSize == 0x1E8B000);
    assert(layout.Core.PixelFormat == 1 && !layout.Core.RedMask);

    gop_path_zero_copy_when_swapped();
    gop_path_shadow_when_swap_failed_and_converter_up();
    gop_path_native_when_no_buffer();
    gop_path_refuses_without_buffer();
    zc_prepare_runs_once();
    zc_result_for_another_buffer_is_not_a_swap();
    zc_s2_plan_unmaps_the_pool_on_every_path_with_a_bring_up();
    gop_buffer_stays_withheld_after_a_successful_swap();
    gop_buffer_stays_withheld_after_a_failed_swap_without_converter();
    gop_buffer_is_zero_when_nothing_wants_one_and_no_swap_ran();

    /* The zero-copy GOP is published as the shadow is: BGRX8888 over the buffer, stride width * 4. */
    memset(&layout.Core, 0, sizeof(layout.Core));
    edk2_fb_publish(&layout.Core, 0x10bd15f4000ULL, 14336, 3456, 2234, 0x1001e, 0x1005E200000ULL);
    assert(layout.Core.FrameBufferBase == 0x1005E200000ULL && layout.Core.FrameBufferStride == 13824);

    /* The launch layout: SystemMemory ends where the shadow starts, the handoff validates, and a
     * debug range on the shadow is refused as one on the frame buffer. */
    layout_init(&layout, runtime, &pair);
    debug_layout(&layout);
    layout.Core.FirmwareBase = 0x10020000000ULL;
    layout.DebugRanges[0].Base = 0x10010000000ULL; /* the legacy window now holds the fixed regions: any range clear of it */
    layout.Core.FvBase = layout.Core.FirmwareBase + 0x20000;
    layout.Core.SystemMemoryBase = layout.Core.FirmwareBase;
    layout.Core.SystemMemorySize = 0x1005E200000ULL - layout.Core.FirmwareBase;
    layout.Core.UefiMemoryBase = layout.Core.FirmwareBase + 0x800000;
    layout.Core.StackBase = layout.Core.FirmwareBase + 0x1800000;
    edk2_fb_publish(&layout.Core, 0x10bd15f4000ULL, 13824, 3456, 2234, 0x1001e, 0x1005E200000ULL);
    assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);
    assert(OpenBootHandoffValidate(handoff) == EFI_SUCCESS);
    display_record_from_the_runtime_adt(handoff, adt, adt_size);
    display_ppi_falls_back_without_disp0(adt, adt_size);
    no_display_record_without_frame_buffer(&layout, adt, adt_size);
    layout.DebugRanges[2] = (OPENBOOT_DEBUG_RANGE){0x1005E200000ULL + 0x1D73000, 0x1000};
    assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) != 0);

    cpuspeed_layout(&layout, runtime, &pair);
    cpuspeed_assigns_the_16_vcpus_and_reports_the_boot_speeds(adt, adt_size, &layout, handoff);
    cpuspeed_reports_unknown_not_a_guess(adt, adt_size, &layout, handoff);
    cpuspeed_follows_the_psc_word(adt, adt_size, &layout, handoff);
    cpuspeed_without_a_table_or_a_name(adt, adt_size, &layout, handoff);
    cpuspeed_record_is_opt_in(adt, adt_size, &layout, handoff);

    layout_init(&layout, runtime, &pair);
    producer_agx_guest_record(adt, adt_size, &layout, handoff); /* before the runtime-ADT pins below: those assert values of an ADT this machine lacks */
    layout_init(&layout, runtime, &pair);
    producer_agx_record_from_the_runtime_adt(adt, adt_size, &layout, handoff);
    producer_agx_record_is_opt_in(adt, adt_size, &layout, handoff);

    layout_init(&layout, runtime, &pair);
    producer_cpuperf_record(adt, adt_size, &layout, handoff);
    producer_no_bit_no_record(adt, adt_size, &layout, handoff);
    producer_bad_table_omits_record(adt, adt_size, &layout, handoff);

    layout_init(&layout, runtime, &pair);
    assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) == 0);

    handoff->HandoffCrc32 ^= 1;
    assert(OpenBootHandoffValidate(handoff) == EFI_CRC_ERROR);
    assert(edk2_handoff_build(adt, 100, &layout, handoff, 0x10000) != 0);
    layout.Version++;
    assert(edk2_handoff_build(adt, adt_size, &layout, handoff, 0x10000) != 0);
    free(handoff);
    free(adt);
    puts("OpenBoot stage-1 handoff producer tests OK");
    return 0;
}
