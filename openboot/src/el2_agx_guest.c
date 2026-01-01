/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* AGX_GUEST=1 launch gate glue (el2_agx_guest.h). Thin by design: every decision is agx_guest.c's. Compiled only with AGX_GUEST (Makefile). */

#include "dbg/dbg_config.h" /* AGX_FWBOOT, NVME_MED, NVME_NO_WRITE, AGX_GUEST_DISK_OK: defined only via build/dbg_cfg.h */

#ifndef AGX_GUEST
#error "el2_agx_guest.c is the AGX_GUEST glue: build it only with AGX_GUEST=1"
#endif
#ifndef AGX_EXT
#error "AGX_GUEST=1 needs AGX_EXT=1: the GPU node, the forwarder and the gfx allow list are AGX_EXT's"
#endif

#include "el2_agx_guest.h"
#include "guest_reset.h"

#include "adt.h"
#include "agx_ext.h"
#include "agx_reserve.h"
#include "dbg/dbg_agxpwr.h"
#include "edk2_handoff.h"
#include "el2_agx_fwd.h"
#include "el2_agx_map.h"
#include "el2_vgic.h"
#include "exception.h"
#include "memory.h"
#include "string.h"
#include "tz_map.h"
#include "uefi_launch.h"
#include "usbpt_dart.h"
#include "utils.h"
#include "vgic.h"
#include "xnuboot.h"
#ifdef AGX_FWBOOT
#include "agx_fwboot_hw.h"
#endif

#define HIDDEN_MAX 64u
#define CARVE_MAX  TZ_DENY_MAX
#define OWNED_ROOM 16u

static struct agx_range hidden[HIDDEN_MAX];
static bool must_unmap[HIDDEN_MAX];
static u32 nhidden, hidden_overflow;
static bool g_owns_gpu; /* set when el2_agx_guest_check returns 0: the guest is entered with the GPU in its hands */

void el2_agx_guest_begin(void)
{
    nhidden = 0;
    hidden_overflow = 0;
    g_owns_gpu = false;
}

void el2_agx_guest_psci_note(u64 fid)
{
    if (guest_reset_classify(fid) == GUEST_RESET_SYSTEM_RESET2)
        el2_agx_guest_reset_note(AGX_GRESET_REQ_RESET2);
}

bool el2_agx_guest_owns_gpu(void)
{
    return g_owns_gpu;
}

void el2_agx_guest_reset_note(int req)
{
    int act = agx_guest_reset_decide(req, g_owns_gpu);

    if (act != AGX_GRESET_ACT_UNCHANGED)
        printf("%s", agx_guest_reset_line(act));
}

void el2_agx_guest_hide(u64 base, u64 size, const char *name, bool must_be_unmapped)
{
    if (!size)
        return;
    if (nhidden >= HIDDEN_MAX) {
        hidden_overflow++;
        return;
    }
    hidden[nhidden] = (struct agx_range){base, size, name};
    must_unmap[nhidden] = must_be_unmapped;
    nhidden++;
}

/* ---- the power step: dbg_agxpwr_run (the `agxpwr` command's sequence) over the main core's own exception guard ----
 * cmd_agxpwr (dbg_mon.c) runs the same function over the debug core's guard (dbg_mmio_read / dbg_mmio_write), which is only usable on that core; the main
 * core's guarded access is the one dbg_inline.c uses: exc_guard GUARD_SKIP, a fault is counted in exc_count. An SError cannot be told apart here (no latch of
 * its own on this core, as in dbg_inline.c): the step's own checks (every PS word read back, ps_gfx 0xf) decide. */

static int guarded_rd(u64 pa, u32 width, u64 *val)
{
    enum exc_guard_t saved = exc_guard;
    int before = exc_count;
    u64 v;

    exc_guard = GUARD_SKIP | GUARD_SILENT;
    v = width == 4 ? read32(pa) : read64(pa);
    sysop("dsb sy");
    sysop("isb");
    exc_guard = saved;
    if (exc_count != before)
        return 1;
    *val = v;
    return 0;
}

static int agxpwr_rd(void *ctx, u64 pa, u32 width, u64 *val, u64 *esr)
{
    (void)ctx;
    if (guarded_rd(pa, width, val)) {
        *esr = 0;
        return 1;
    }
    return 0;
}

static int agxpwr_wr32(void *ctx, u64 pa, u32 v, u64 *esr)
{
    enum exc_guard_t saved = exc_guard;
    int before = exc_count;

    (void)ctx;
    exc_guard = GUARD_SKIP | GUARD_SILENT;
    write32(pa, v);
    sysop("dsb sy");
    sysop("isb");
    exc_guard = saved;
    if (exc_count != before) {
        *esr = 0;
        return 1;
    }
    return 0;
}

static void agxpwr_udelay(void *ctx, u32 us)
{
    (void)ctx;
    udelay(us);
}

static char power_text[6144]; /* AGXPWR_MIN_CAP is 4096; a full reply is under 3 KiB */

static void print_text(const char *t)
{
    /* one printf is cut at the UART buffer (512 bytes): a line at a time */
    while (*t) {
        const char *e = strchr(t, '\n');
        u32 n = e ? (u32)(e - t) + 1u : (u32)strlen(t);

        printf("%.*s", (int)n, t);
        t += n;
    }
}

static enum agx_gate_power power_step(u32 *end_code)
{
    static const struct agxpwr_io io = {NULL, agxpwr_rd, agxpwr_wr32, agxpwr_udelay};
    int end = AGXPWR_END_BAD_IO;

    (void)dbg_agxpwr_run(&io, power_text, sizeof power_text, &end);
    print_text(power_text);
    *end_code = (u32)end;
    return end == AGXPWR_DONE ? AGX_GATE_PWR_OK : AGX_GATE_PWR_FAILED;
}

/* ---- the inputs ---- */

static u32 node_flags(void)
{
    u32 f = AGX_GATE_NODE_EL1; /* only el2_guest_launch_uefi (the EL1 launch) calls this */
    bool intids = el2_agx_tbl.n != 0;

    if (edk2_handoff_agx((const void *)(uintptr_t)uefi_last_handoff()))
        f |= AGX_GATE_NODE_RECORD;
    /* the vGIC window the node's interrupts live in, at the IPA the MADT build assumes (check_agx_vgic_ipa.sh ties both to 0x1F000000000) */
    if (EL2_VGIC_GICD_BASE == 0x1F000000000ULL)
        f |= AGX_GATE_NODE_VGIC_IPA;
    for (u32 i = 0; i < el2_agx_tbl.n; i++)
        if (el2_agx_tbl.row[i].intid < 32u || el2_agx_tbl.row[i].intid >= 32u + VGIC_MAX_SPIS)
            intids = false;
    if (intids)
        f |= AGX_GATE_NODE_INTIDS;
    return f;
}

/* Can the image write to the disk? Only an image whose NVMe path is mediated and has no write path at all (NVME_MED with NVME_NO_WRITE; the
 * rehearsal build is one) is "no": without the mediator the real ANS is not hidden from the guest, so a NO_WRITE build alone does not protect the disk. */
#if defined(NVME_MED) && defined(NVME_NO_WRITE)
#define IMAGE_CAN_WRITE_DISK false
#else
#define IMAGE_CAN_WRITE_DISK true
#endif
#ifdef AGX_GUEST_DISK_OK
#define OWNER_DISK_OK true
#else
#define OWNER_DISK_OK false
#endif

int el2_agx_guest_check(const void *adt, agx_s2_mapped_fn s2_mapped, void *s2_ctx)
{
    static struct agx_range regions[EL2_AGX_NREGIONS];
    static struct agx_range hid[HIDDEN_MAX + OWNED_ROOM];
    static struct agx_range carve[CARVE_MAX];
    static struct tz_region tz[TZ_MAX];
    static struct tz_deny deny[TZ_DENY_MAX];
    static char text[16384];
    struct usbpt_range owned[OWNED_ROOM];
    const char *owned_names[OWNED_ROOM];
    struct agx_gate_in in;
    struct agx_gate_out out;
    u32 nregion = 0, nh, ncarve = 0;
    u64 dram_end = ram_base + mem_size_actual;
    u64 top = ram_base + ALIGN_DOWN(cur_boot_args.mem_size + cur_boot_args.phys_base - ram_base, get_page_size());
    int rc, nowned;

    memset(&in, 0, sizeof in);
    /* rule 1 */
#ifdef AGX_FWBOOT
    in.fw_boot_attempted = agx_fwboot_attempted();
#endif
    in.node_flags = node_flags();
    in.window = (struct agx_range){AGX_EXT_GPU_BASE, AGX_EXT_GPU_SIZE, "gpu window"};

    /* the gfx regions of the ADT (the table the allow list and the reservation plan read) */
    if (el2_agx_regions_adt(adt, regions, &nregion) != EL2_AGX_MAP_OK) {
        printf("agx guest gate: REFUSED: input: /arm-io/sgx gfx-* region properties are malformed (half a base/size pair)\n");
        return -1;
    }
    in.region = regions;
    in.nregion = nregion;

    /* the ranges stage 2 hides or protects: what the unmap sequence recorded, plus the EL2 image, heap and the like */
    if (hidden_overflow) {
        printf("agx guest gate: REFUSED: input: %u hidden ranges did not fit the list of %u\n", hidden_overflow, HIDDEN_MAX);
        return -1;
    }
    nh = 0;
    for (u32 i = 0; i < nhidden; i++)
        hid[nh++] = hidden[i];
    nowned = el2_owned_ranges_named(owned, owned_names, OWNED_ROOM);
    if (nowned < 0) {
        printf("agx guest gate: REFUSED: input: EL2 owned ranges do not fit\n");
        return -1;
    }
    for (int i = 0; i < nowned; i++)
        hid[nh++] = (struct agx_range){owned[i].base, owned[i].size, owned_names[i]};
    in.hidden = hid;
    in.nhidden = nh;

    /* the deny set's carve-out entries a region may claim whole */
    {
        u32 ntz = tz_collect(adt, ram_base, dram_end, tz, TZ_MAX), skipped;
        u32 nd = tz_deny_collect(adt, ram_base, dram_end, top, cur_boot_args.video.base, tz, ntz, deny, TZ_DENY_MAX, &skipped);

        ncarve = el2_agx_carve_list(deny, nd, carve, CARVE_MAX);
    }
    in.carve = carve;
    in.ncarve = ncarve;

    in.disk_write = IMAGE_CAN_WRITE_DISK;
    in.disk_ok = OWNER_DISK_OK;
    in.power = AGX_GATE_PWR_NOT_RUN;

    /* rules 1-4 without touching the GPU; the power step only when they hold */
    rc = agx_guest_gate(&in, &out);
    if (rc == AGX_GATE_NEED_POWER) {
        in.power = power_step(&in.power_end);
        rc = agx_guest_gate(&in, &out);
    }
    agx_guest_gate_format(&in, &out, text, sizeof text);
    print_text(text);
    if (rc != AGX_GATE_ALLOW)
        return -1;

    /* design 7, check 2: the BUILT tables hide what must stay hidden (the ANS / SART pages, the USB DART pages, the RAM media), not only the plan */
    {
        static struct agx_range chk[HIDDEN_MAX];
        u32 nchk = 0;
        u64 ipa = 0;

        for (u32 i = 0; i < nhidden; i++)
            if (must_unmap[i])
                chk[nchk++] = hidden[i];
        rc = agx_guest_s2_selfcheck(chk, nchk, s2_mapped, s2_ctx, &ipa);
        if (rc) {
            if (rc > 0)
                printf("agx guest gate: REFUSED: stage-2-selfcheck: %s page 0x%llx is mapped in the built guest tables\n", chk[rc - 1].name,
                       (unsigned long long)ipa);
            else
                printf("agx guest gate: REFUSED: stage-2-selfcheck: bad range 0x%llx\n", (unsigned long long)ipa);
            return -1;
        }
        printf("agx guest gate: stage-2 self-check: %u ranges, none mapped in the built tables\n", nchk);
    }
    g_owns_gpu = true;
    return 0;
}

/* AGX_GUEST: the AIC CONFIG word as the forwarder finds it, read only (el2_agx_fwd_install, before the table sets CONFIG.ENABLE once). aic.c's `aic` is
 * the global the USB forwarder uses too (usbpt_aic_enable reads the same word). */
#include "aic.h"
#include "usbpt_irq.h"
void el2_agx_guest_aic_report(void)
{
    u32 cfg;

    if (!aic) {
        printf("agx: aic not initialised, forwarder enable state not read\n");
        return;
    }
    cfg = read32(aic->base + USBPT_AIC_CONFIG_OFF);
    printf("agx: aic CONFIG 0x%08x enable=%u before the forwarder install (read only; the vector mask states are not readable with the accessors in use)\n", cfg,
           cfg & USBPT_AIC_CONFIG_ENABLE);
}
