// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The bring-up ladder, steps 1-2 (design section 3); order and invariants in agx_bringup.h. Every call below is an existing core
 * entry point; this file adds the order, the stop bookkeeping and the teardown rules, and no hardware fact of its own. */
#include "agx_bringup.h"
#include "agx_asc_mbox.h"
#include "agx_power.h"
#include "agx_regs.h"
#include "agx_winram.h"

static agx_status stopped(struct agx_bringup *b, const char *step, agx_status st)
{
    b->stop = step;
    b->stop_st = st;
    if (b->dev && b->dev->os)
        agx_log(b->dev->os, "bring-up stopped at %s: %d%s\n", step, (int)st,
                st == AGX_EUNRESOLVED ? " (AGX_EUNRESOLVED: observation fact missing, expected)" : "");
    return st;
}

#define STEP(name, call)                          \
    do {                                          \
        agx_status st_ = (call);                  \
        if (st_ != AGX_OK)                        \
            return stopped(b, (name), st_);       \
    } while (0)

/* H2-INIT6 P-LOG: publish the log-mirror page PA at handoff+0x10 right after the two magic qwords (both ladders).
 * Non-fatal on every outcome: the mirror is a diagnostic and must never change init/power/RTKit behavior; a
 * failure is logged factually and the run continues (the reader then stops at handoff+0x10 or the bad page). */
static void publish_logbuf(struct agx_bringup *b, struct agx_handoff *h, uint32_t off)
{
    agx_status st;

    if (!agx_logbuf_armed(b->logbuf))
        return;
    st = agx_handoff_publish_logbuf_at(b->dev, h, b->logbuf->pa, off);
    if (st != AGX_OK)
        agx_log(b->dev->os, "agx handoff: log PA publish failed (%d): the log mirror stays unpublished; hwprobe agxlog "
                             "will stop at handoff+0x10\n",
                (int)st);
}

/* AGXAccelerator::readChipInfo (D:581-586 [PROVEN], decode in agx_chip_decode). The probe already read CHIP_INFO_0 when the GFX domain
 * was on; otherwise the register is read once here, after agx_power_on. */
static agx_status chip_from_probe_or_read(struct agx_bringup *b)
{
    agx_dev *dev = b->dev;
    uint32_t v = b->probe.gfx_on ? (uint32_t)b->probe.value[1] : agx_rd32(dev->os, dev->gfx_base + AGX_GFX_CHIP_INFO_0);
    uint32_t chip, sub;
    agx_status st = agx_chip_decode(v, &chip, &sub);

    if (st != AGX_OK) {
        agx_log(dev->os, "agx: CHIP_INFO_0 0x%08x: not a known G17X chip/revision\n", v);
        return st;
    }
    dev->chip_id = chip;
    dev->chip_subvariant = sub;
    agx_log(dev->os, "agx: CHIP_INFO_0 0x%08x: chip 0x%x sub-variant %u\n", v, chip, sub);
    return AGX_OK;
}

/* prepareFirmwareData (boot order step 2): each buffer maps with its own kext class from agx_fwinit_res_kext (AU4-3, U-15a,
 * R-VR3-1: T1/E4 0x3, T2 0xb, CFG/RECORD/BLOCK 0x9, all PROVEN); class (a) is no longer used here. Since AU4-4 every fwva is a slot-2 VA, so
 * agx_uat_map links the driver's L3 pages into the shared L2 (zero entries only) and records the range in the agx_mm band of its gart range (8 or
 * 9); b->fw_mapped counts the buffers mapped so far, so teardown unmaps exactly those. */
static agx_status map_fw(struct agx_bringup *b)
{
    for (unsigned i = 0; i < AGX_FWRES_COUNT; i++) {
        const agx_fwinit_buf *r = &b->fw->res[i];
        struct agx_fwres_kext k;
        agx_status st = agx_fwinit_res_kext((enum agx_fwinit_res)i, &k);
        bool recorded = false;

        if (st != AGX_OK)
            return st;
        /* FR2-R1 (T14 review M-1): the range is recorded in agx_mm (band FW) before it is mapped, so no later agx_mm_map picks this VA; a range
         * agx_mm cannot record (overlap, table full, outside the band) stops the ladder here with this buffer not mapped. */
        if (b->dev->mm != NULL) {
            st = agx_mm_register(b->dev->mm, k.gart_range == 8 ? AGX_MM_BAND_FW8 : AGX_MM_BAND_FW9, r->fwva, r->pa, r->bytes, k.cls,
                                 AGX_MM_OWNER_BRINGUP);
            recorded = st == AGX_OK;
        }
        if (st == AGX_OK)
            st = agx_uat_map(b->uat, r->fwva, r->pa, r->bytes, k.cls);
        if (st != AGX_OK) {
            if (recorded)
                (void)agx_mm_forget(b->dev->mm, r->fwva); /* not mapped (the firmware is not live yet): the range is free again */
            agx_log(b->dev->os, "agx: map fw buffer %u (gpu va 0x%llx): %d\n", i, (unsigned long long)r->fwva, (int)st);
            return st;
        }
        b->fw_mapped = i + 1;
    }
    return AGX_OK;
}

/* The firmware register window (region 17, U-13): validate the caller's fwva and fill the region-table input. Pure (params only). */
static agx_status regwin_supply(struct agx_bringup *b)
{
    agx_fwinit_region *r = &b->fw->params.regions[AGX_FWINIT_BLK0_REGWIN];
    uint64_t va = b->regwin_fwva;

    if (va == 0)
        return AGX_OK; /* not supplied: the old stop follows unless the caller filled region 17 itself (then nothing is mapped here) */
    if (r->present && r->fwva != va) {
        agx_log(b->dev->os, "agx: register window fwva 0x%llx differs from the caller's region 17 (0x%llx)\n", (unsigned long long)va,
                (unsigned long long)r->fwva);
        return AGX_EINVAL;
    }
    if ((va & (AGX_UAT_PAGE - 1)) != 0 || va < AGX_MM_REGWIN_BASE || va - AGX_MM_REGWIN_BASE > AGX_MM_REGWIN_SIZE - AGX_BRINGUP_REGWIN_MAP_BYTES) {
        agx_log(b->dev->os, "agx: register window fwva 0x%llx is not a 16 KiB-aligned VA of gart record 10\n", (unsigned long long)va);
        return AGX_EINVAL;
    }
    return agx_fwinit_region17(b->dev->gfx_base, va, r);
}

/* Map the register window where region 17 says the firmware finds it: [regwin_fwva, +0x24000) -> the GPU window base, class FW_MMIO
 * (kext flags 0x7, configureDevice:433 [PROVEN]), through the shared L2 like every slot-2 mapping; recorded in agx_mm band REGWIN first. */
static agx_status map_regwin(struct agx_bringup *b)
{
    agx_dev *dev = b->dev;
    uint64_t va = b->regwin_fwva;
    bool recorded = false;
    agx_status st = AGX_OK;

    if (va == 0)
        return AGX_OK;
    if (dev->mm != NULL) {
        st = agx_mm_register(dev->mm, AGX_MM_BAND_REGWIN, va, dev->gfx_base, AGX_BRINGUP_REGWIN_MAP_BYTES, AGX_UAT_CLASS_FW_MMIO,
                             AGX_MM_OWNER_BRINGUP);
        recorded = st == AGX_OK;
    }
    if (st == AGX_OK)
        st = agx_uat_map(b->uat, va, dev->gfx_base, AGX_BRINGUP_REGWIN_MAP_BYTES, AGX_UAT_CLASS_FW_MMIO);
    if (st != AGX_OK) {
        if (recorded)
            (void)agx_mm_forget(dev->mm, va);
        agx_log(dev->os, "agx: map fw register window (va 0x%llx): %d\n", (unsigned long long)va, (int)st);
        return st;
    }
    b->regwin_mapped = 1;
    agx_log(dev->os, "agx: fw register window va 0x%llx -> pa 0x%llx len 0x%llx class FW_MMIO (fwva is a bring-up input, U-13)\n",
            (unsigned long long)va, (unsigned long long)dev->gfx_base, (unsigned long long)AGX_BRINGUP_REGWIN_MAP_BYTES);
    return AGX_OK;
}

static uint64_t pio_round(uint64_t n) { return (n + AGX_UAT_PAGE - 1) & ~(uint64_t)(AGX_UAT_PAGE - 1); }

/* The other PIO regions (b->pio_regions): fill region-table entry [type] and map it. Runs after map_regwin, before the init data. */
static agx_status map_pio_regions(struct agx_bringup *b)
{
    agx_dev *dev = b->dev;
    uint64_t va;

    if (!b->pio_regions || b->regwin_fwva == 0)
        return AGX_OK;
    va = b->regwin_fwva + AGX_BRINGUP_PIO_VA_OFF;
    for (unsigned i = 0; i < AGX_FW_PIO_REGIONS; i++) {
        const agx_fw_pio_region *p = &agx_fw_pio_regions[i];
        agx_fwinit_region *r;
        uint64_t bytes, pa, pa_page;
        agx_status st;

        if (p->size == 0 || p->base == 0xffffffffu || p->type == AGX_FWINIT_REGWIN_TYPE || p->type >= AGX_FWINIT_BLK0_REGIONS)
            continue;
        r = &b->fw->params.regions[p->type];
        if (r->present)
            continue; /* the caller's entry stays */
        pa = dev->gfx_base + p->base;
        pa_page = pa & ~(uint64_t)(AGX_UAT_PAGE - 1);
        bytes = pio_round((pa - pa_page) + p->size);
        if (va - AGX_MM_REGWIN_BASE > AGX_MM_REGWIN_SIZE - bytes)
            return AGX_ENOMEM;
        st = agx_uat_map(b->uat, va, pa_page, bytes, AGX_UAT_CLASS_FW_MMIO);
        if (st != AGX_OK) {
            agx_log(dev->os, "agx: map PIO region type 0x%x (va 0x%llx): %d\n", (unsigned)p->type, (unsigned long long)va, (int)st);
            return st;
        }
        b->pio_mapped_bytes = va + bytes - (b->regwin_fwva + AGX_BRINGUP_PIO_VA_OFF);
        *r = (agx_fwinit_region){.present = 1, .flags = AGX_FWINIT_REGWIN_FLAGS, .count = 1, .length = p->size, .base = pa,
                                 .fwva = va + (pa - pa_page), .aux = 0};
        agx_log(dev->os, "agx: PIO region type 0x%x: pa 0x%llx len 0x%x -> fw va 0x%llx (FW_MMIO; entry shape INFERRED)\n", (unsigned)p->type,
                (unsigned long long)pa, (unsigned)p->size, (unsigned long long)r->fwva);
        va += bytes;
    }
    if (b->fw1 == NULL)
        return AGX_OK;
    /* the role-1 firmware's extra entries (agx_fwinit.h agx_fw1_regions): n instances back to back from the entry's fwva */
    for (unsigned i = 0; i < AGX_FW1_REGIONS; i++) {
        const agx_fw1_region *p = &agx_fw1_regions[i];
        agx_fwinit_region *r = &b->fw->params.regions[p->type];
        /* a base inside a page (types 46 and 58, +0x3800): map the pages the instance touches, the entry's fwva keeps the in-page offset */
        uint64_t base0 = (p->gpu_rel ? dev->gfx_base : 0) + p->base[0], poff = base0 & (AGX_UAT_PAGE - 1);
        uint64_t span = (poff + p->length + AGX_UAT_PAGE - 1) & ~(uint64_t)(AGX_UAT_PAGE - 1), bytes = (uint64_t)p->n * span;

        if (r->present)
            continue;
        if (va - AGX_MM_REGWIN_BASE > AGX_MM_REGWIN_SIZE - bytes)
            return AGX_ENOMEM;
        for (unsigned j = 0; j < p->n; j++) {
            agx_status st = agx_uat_map(b->uat, va + (uint64_t)j * span, ((p->gpu_rel ? dev->gfx_base : 0) + p->base[j]) - poff, span,
                                        AGX_UAT_CLASS_FW_MMIO);

            if (st != AGX_OK) {
                agx_log(dev->os, "agx: map gfx1 region %u instance %u: %d\n", (unsigned)p->type, j, (int)st);
                return st;
            }
            b->pio_mapped_bytes = va + (uint64_t)(j + 1) * span - (b->regwin_fwva + AGX_BRINGUP_PIO_VA_OFF);
        }
        *r = (agx_fwinit_region){.present = 1, .flags = AGX_FWINIT_REGWIN_FLAGS, .count = p->n, .length = p->length, .base = base0,
                                 .fwva = va + poff, .aux = 0};
        agx_log(dev->os, "agx: gfx1 region %u: pa 0x%llx %ux0x%x -> fw va 0x%llx\n", (unsigned)p->type, (unsigned long long)base0, (unsigned)p->n,
                (unsigned)p->length, (unsigned long long)(va + poff));
        va += bytes;
    }
    return AGX_OK;
}

/* the role-1 init block (b->fw1): mapped like the role-0 block, with its kext class (AGX_FWRES_BLOCK), recorded in agx_mm first */
static agx_status map_fw1_block(struct agx_bringup *b)
{
    const agx_fwinit_buf *r = &b->fw->block1;
    struct agx_fwres_kext k;
    bool recorded = false;
    agx_status st;

    if (b->fw1 == NULL)
        return AGX_OK;
    st = agx_fwinit_res_kext(AGX_FWRES_BLOCK, &k);
    if (st == AGX_OK && b->dev->mm != NULL) {
        st = agx_mm_register(b->dev->mm, AGX_MM_BAND_FW8, r->fwva, r->pa, r->bytes, k.cls, AGX_MM_OWNER_BRINGUP);
        recorded = st == AGX_OK;
    }
    if (st == AGX_OK)
        st = agx_uat_map(b->uat, r->fwva, r->pa, r->bytes, k.cls);
    if (st != AGX_OK) {
        if (recorded)
            (void)agx_mm_forget(b->dev->mm, r->fwva);
        return st;
    }
    b->fw1->mapped = 1;
    return AGX_OK;
}

/* initFirmwareData's ring part (gap G-2 [PROVEN]): bind the rings to the fwinit tables, write the six ring-table slots into the role-0
 * state block (table 1 entry 21), reset both devctl rings for a fresh boot, write the 12 DataMaster descriptors and reset the DataMaster
 * headers (U-12), write the log/trace/statistics slots (+0x1d0..+0x1f8), then clean what was written so the firmware sees it.
 * *step names the call that failed. */
static agx_status rings(struct agx_bringup *b, const char **step)
{
    struct agx_fwinit *fw = b->fw;
    struct agx_chan_ringtab t;
    struct agx_chan_dm_desc dm[AGX_CHAN_DM_DESC_COUNT];
    struct agx_chan_auxtab aux;
    void *sb = (uint8_t *)fw->res[AGX_FWRES_T1].va + fw->t1_off[AGX_FWINIT_T1_STATE_ROLE0];
    agx_status st;

    *step = "agx_chan_init_fw";
    if ((st = agx_chan_init_fw(b->dev, b->chans, fw)) != AGX_OK)
        return st;
    *step = "agx_chan_ringtab_from_fw";
    if ((st = agx_chan_ringtab_from_fw(fw, &t)) != AGX_OK)
        return st;
    *step = "agx_chan_ringtab_write";
    if ((st = agx_chan_ringtab_write(sb, &t)) != AGX_OK)
        return st;
    agx_chan_devctl_reset(b->chans, 1);
    /* U-12 (VR 2 T-2 [PROVEN]): the 12 DataMaster descriptors at state +0x20..+0x19f and read := cfi := write on the DataMaster headers; the
     * firmware dereferences all twelve read and write pointers in its scheduler pre-loop right after the ready word */
    agx_chan_dm_reset(b->chans);
    *step = "agx_chan_dm_desc";
    if ((st = agx_chan_dm_desc_from_chans(b->chans, dm)) != AGX_OK)
        return st;
    if ((st = agx_chan_dm_desc_write(sb, dm)) != AGX_OK)
        return st;
    /* T4 I-2 (VR 2 T-3 [PROVEN]): log, trace and statistics ring slots at state +0x1d0..+0x1f8 */
    *step = "agx_chan_auxtab";
    if ((st = agx_chan_auxtab_from_fw(fw, &aux)) != AGX_OK)
        return st;
    if ((st = agx_chan_auxtab_write(sb, &aux)) != AGX_OK)
        return st;
    agx_dcache_clean(b->dev->os, sb, AGX_CHAN_STATE_BLOCK_BYTES);
    if (b->fw1 != NULL) { /* the role-1 state block's ring and log slots (agx_chan.h agx_chan_ringtab_from_fw1) */
        void *sb1 = (uint8_t *)fw->res[AGX_FWRES_T1].va + fw->t1_off[AGX_FWINIT_T1_STATE_ROLE1];

        *step = "gfx1 ring slots";
        if ((st = agx_chan_ringtab_from_fw1(fw, &t)) != AGX_OK || (st = agx_chan_ringtab_write(sb1, &t)) != AGX_OK ||
            (st = agx_chan_auxtab_from_fw1(fw, &aux)) != AGX_OK || (st = agx_chan_auxtab_write(sb1, &aux)) != AGX_OK)
            return st;
        agx_dcache_clean(b->dev->os, sb1, AGX_CHAN_STATE_BLOCK_BYTES);
    }
    for (unsigned r = 0; r < AGX_CHAN_DM_RINGS; r++) {
        const struct agx_chan_ring *rr = &b->chans->ring[r];

        if (rr->hdr)
            agx_dcache_clean(b->dev->os, rr->hdr, sizeof(*rr->hdr));
    }
    for (unsigned role = 0; role < 2; role++) {
        const struct agx_chan_ring *r = &b->chans->ring[AGX_CHAN_RING_DEVCTL(role)];

        if (r->hdr)
            agx_dcache_clean(b->dev->os, r->hdr, sizeof(*r->hdr));
    }
    return AGX_OK;
}

/* The role-1 stage (struct agx_fw1): role 0's ready word is in, no ack has gone out. gfx1-asc shares the GPU window, the UAT, agx_mm and
 * the Windows-RAM bound with gfx-asc; its RVBAR is read first and logged (bit 0 = image loaded is agx_asc_start's own precondition).
 * *step names the call that failed. */
static agx_status fw1_stage(struct agx_bringup *b, const char **step)
{
    struct agx_fw1 *g = b->fw1;
    agx_dev *d1 = &g->dev;
    agx_status st;

    g->stage = 1;
    *d1 = *b->dev;
    d1->asc_base = b->dev->gfx_base + AGX_OFF_ASC_GFX1;
    d1->asc_rvbar_off = AGX_OFF_ASC_GFX1_REG1;
    d1->asc_started = 0;
    g->rvbar = agx_rd64(d1->os, d1->gfx_base + AGX_OFF_ASC_GFX1_REG1);
    agx_log(d1->os, "agx gfx1: rvbar 0x%llx cpu_control 0x%x\n", (unsigned long long)g->rvbar,
            (unsigned)agx_rd32(d1->os, d1->asc_base + AGX_ASC_CPU_CONTROL));
    *step = "gfx1 agx_rtkit_init";
    if ((st = agx_rtkit_init(&g->rtkit, d1)) != AGX_OK)
        return st;
    g->rtkit.buf_flags = b->rtkit_buf_flags;
    g->rtkit.buf_va_base = AGX_RTKIT_BUF_VA_FW1;
    g->rtkit.defer_ack = 1;
    *step = "gfx1 agx_asc_start";
    if ((st = agx_asc_start(d1)) != AGX_OK)
        return st;
    if (b->pre_hello != NULL)
        b->pre_hello(b->pre_hello_ctx, d1, 1);
    *step = "gfx1 agx_rtkit_boot";
    if ((st = agx_rtkit_boot(d1)) != AGX_OK)
        return st;
    *step = "gfx1 agx_rtkit_gfx_init_send";
    if ((st = agx_rtkit_gfx_init_send(d1, agx_fwinit_block1_gpu_va(b->fw))) != AGX_OK)
        return st;
    *step = "gfx1 agx_rtkit_gfx_wait_ready";
    return agx_rtkit_gfx_wait_ready(d1, b->dev);
}

agx_status agx_bringup_run(struct agx_bringup *b)
{
    struct agx_handoff not_described = {0}; /* pa/size 0: the platform did not describe the region */
    struct agx_handoff *h;
    const char *step;
    agx_dev *dev;
    agx_status st;

    if (b == NULL)
        return AGX_EINVAL;
    /* D-11: a ladder that went live never runs again on the same structs (agx_uat_init would clear fw_live and re-root the tables under
     * a firmware that may be running). Only stop/stop_st change; no register access, no allocation. */
    if (b->uat != NULL && b->uat->fw_live) {
        b->stop = NULL;
        return stopped(b, "fw_live", AGX_EPOLICY);
    }
    b->reached = AGX_BS_NONE;
    b->stop = NULL;
    b->stop_st = AGX_OK;
    b->row = NULL;
    b->fw_mapped = 0;
    b->regwin_mapped = 0;
    b->pio_mapped_bytes = 0;
    dev = b->dev;
    if (dev == NULL || dev->os == NULL ||
        (b->armed && (b->uat == NULL || b->rtkit == NULL || b->fw == NULL || b->chans == NULL)))
        return stopped(b, "agx_bringup_run", AGX_EINVAL);

    /* step 1: the read-only probe; unarmed it is all there is */
    STEP("agx_probe_run", agx_probe_run(dev, &b->probe));
    b->reached = AGX_BS_PROBE;
    if (!b->armed) {
        agx_probe_log(dev, &b->probe);
        return stopped(b, "armed=0", AGX_EPOLICY);
    }

    /* fw-regwin, first line (final-review-2 N-2 option a): the region-17 rule of the late gate below, evaluated on the params alone before
     * the first write. Without a nonzero firmware register window the firmware cannot be started, so the armed run stops here and writes
     * nothing at all: no PMGR write, no UAT ctx-0 record, no 0xd08030 write, no allocation, no delay. reached stays AGX_BS_PROBE, so
     * teardown touches nothing either. */
    STEP("fw-regwin input", regwin_supply(b)); /* params only: a supplied fwva becomes region 17 before the rule is evaluated */
    st = agx_fwinit_regwin_precheck(&b->fw->params);
    if (st == AGX_EUNRESOLVED)
        agx_log(dev->os, AGX_FWINIT_REGWIN_UNRESOLVED_LOG);
    STEP("fw-regwin", st);

    /* shared-l2 (plan AU4-4, U-13c), on the params alone, still before the first write: the firmware-visible buffers live in slot 2, whose tables
     * hang off the shared L2 page; that page is not written until HWQ-A25 (2) shows its contents and the maintainer allows it (registry
     * AgxHwqA25Shl2Write, A8-SWITCH), and only when the _DSM row has the 0x4000 bytes the SPTM requires (AU4-4 review L-2). */
    st = agx_bringup_shl2_precheck(&b->fw->params);
    if (st == AGX_EUNRESOLVED)
        agx_log(dev->os, "agx_bringup: stopped at shared-l2 (AGX_EUNRESOLVED: shl2_pa 0x%llx, shl2_size 0x%llx, shl2_write_ok %u; the shared L2 page "
                "is not written before HWQ-A25 (2) and the maintainer's decision, U-13c)\n", (unsigned long long)b->fw->params.shl2_pa,
                (unsigned long long)b->fw->params.shl2_size, (unsigned)b->fw->params.shl2_write_ok);
    STEP("shared-l2", st);

    /* step 2. Power first: PMGR AFR -> GPX -> GFX (VR2 Q5), the sgx toggle and its one 10 us delay; no write when iBoot left the
     * domains on. Never the off path (Ruling D-6). */
    STEP("agx_power_on", agx_power_on(dev));
    b->reached = AGX_BS_POWER;
    STEP("agx_chip_decode", chip_from_probe_or_read(b));
    b->reached = AGX_BS_CHIP;

    dev->uat = b->uat;
    dev->fw = b->fw;
    b->uat->winram_top = dev->winram_top; /* S1-B: before agx_uat_init, so every table page is checked (agx_uat_init keeps it) */
    STEP("agx_uat_init", agx_uat_init(b->uat, dev->os));
    b->uat->map_phys = b->map_phys; /* iBoot-owned MMU path (agx_uat_attach) */
    b->uat->unmap_phys = b->unmap_phys;
    /* plan AU4-4: the CPU view of the shared L2 page (past the shared-l2 pre-check, so params.shl2_pa is a 16 KiB-aligned PA); agx_uat_map
     * links the driver's L3 pages into its zero entries */
    b->uat->shl2 = b->map_phys ? b->map_phys(dev->os, b->fw->params.shl2_pa, AGX_UAT_PAGE) : NULL;
    if (b->uat->shl2 == NULL) {
        agx_log(dev->os, "agx_bringup: no CPU view of the shared L2 page at 0x%llx\n", (unsigned long long)b->fw->params.shl2_pa);
        return stopped(b, "shared-l2 view", AGX_ENOMEM);
    }
    b->uat->shl2_pa = b->fw->params.shl2_pa;
    STEP("agx_uat_program", agx_uat_program(dev));
    b->reached = AGX_BS_UAT;

    STEP("agx_fwinit_select_row", agx_fwinit_select_row(dev->chip_id, dev->chip_subvariant, &b->row));
    b->reached = AGX_BS_ROW;

    /* firmware boot order (22.5): role 0 only (role 1 is not booted, :1870-1878) */
    b->fw->role = 0; /* the VA bases are fw->params.va8_base / va9_base (0 = the gart record bases, plan AU4-4) */
    b->fw->params.fw1_present = b->fw1 != NULL; /* GFX1: the role-1 objects and the 363.3.1 layout (struct agx_fw1) */
    if (b->fw1 != NULL) {
        b->fw1->stage = 0;
        b->fw1->mapped = 0;
        b->fw1->rvbar = 0;
    }
    STEP("agx_fwinit_gart_build", agx_fwinit_gart_build(AGX_FWINIT_PAGE_SHIFT, b->fw->gart));
    STEP("agx_fwinit_alloc", agx_fwinit_alloc(dev, b->fw));
    b->reached = AGX_BS_FW_ALLOC;
    STEP("map fw buffers", map_fw(b));
    STEP("map gfx1 init block", map_fw1_block(b));
    b->reached = AGX_BS_FW_MAPPED;
    STEP("map fw regwin", map_regwin(b));
    STEP("map fw pio regions", map_pio_regions(b));
    if (b->ksm != NULL) {
        STEP("agx_ksm_alloc", agx_ksm_alloc(dev, dev->mm, b->ksm));
        agx_ksm_fwinit_in(b->ksm, &b->fw->params.ksm);
    }
    STEP("agx_fwinit_init_data", agx_fwinit_init_data(dev, b->fw));
    st = rings(b, &step);
    if (st != AGX_OK)
        return stopped(b, step, st);
    STEP("agx_fwinit_prepare_boot", agx_fwinit_prepare_boot(dev, b->fw));
    b->reached = AGX_BS_FW_DATA;

    /* S1-B2 (owner direction 2026-11-16): the KMD owns the handoff init on this zero-state boot family (H1B-MEM2; the ownership note is
     * core/agx_handoff.h). The builder requires the two target qwords zero (or its documented idempotent same-value case), writes exactly
     * the two proven magic qwords at +0x00/+0x08, reads them back and touches nothing else; an undescribed region is a stop here (a
     * non-Apple boot must describe it, RTB-FW:811, and the shared-l2 pre-check above already proved the _DSM table). agx_handoff_verify
     * is then the pre-ASC gate. Both run after every pre-write gate (fw-regwin/shared-l2 pre-checks) and before fw_live. */
    h = b->handoff ? b->handoff : &not_described;
    h->map_phys = b->map_phys;
    h->unmap_phys = b->unmap_phys;
    STEP("agx_handoff_init", agx_handoff_init(dev, h, NULL, NULL));
    STEP("agx_handoff_verify", agx_handoff_verify(dev, h, NULL));
    publish_logbuf(b, h, AGX_HANDOFF_OFF_LOGBUF_LIVE); /* P-LOG: non-fatal; the tail slot, this ladder starts the firmware */
    b->reached = AGX_BS_HANDOFF;

    /* fw-regwin, second line (plan AU1-3, U-13; kept fail-closed after the pre-check above): the firmware takes 0x2850 +0x8f0 (region 17)
     * as its register-window base and writes through it in its first scheduler pass, right after the ready word (VR V-1 [PROVEN]). Without
     * a nonzero window the ASC is not started: AGX_EUNRESOLVED before agx_rtkit_init and fw_live, so nothing is live, no ASC register is
     * written and teardown frees the fw buffers. The glue supplies no region today (Ruling unk-verify-r1: no override), so on hardware the
     * armed ladder already ends at the pre-check until the window is mapped (U-15); this line only fires if region 17 changed in between. */
    st = agx_fwinit_regwin_check(b->fw);
    if (st == AGX_EUNRESOLVED)
        agx_log(dev->os, AGX_FWINIT_REGWIN_UNRESOLVED_LOG);
    STEP("fw-regwin", st);

    /* steps 5-6 of the boot order: the ASC and RTKit. fw_live goes up before the ASC can run (Ruling D-11): from here the firmware may
     * read every buffer it was given, so the UAT is grow-only and teardown keeps everything. */
    STEP("agx_rtkit_init", agx_rtkit_init(b->rtkit, dev));
    b->rtkit->buf_flags = b->rtkit_buf_flags; /* A8-SWITCH: agx_rtkit_init zeroed it; 0 (the default) keeps the RTKit class UNRESOLVED */
    b->uat->fw_live = 1;
    b->reached = AGX_BS_LIVE;
    STEP("agx_asc_start", agx_asc_start(dev));
    if (b->pre_hello != NULL)
        b->pre_hello(b->pre_hello_ctx, dev, 0);
    STEP("agx_rtkit_boot", agx_rtkit_boot(dev));
    b->reached = AGX_BS_RTKIT;

    /* step 7: the init word 0x81<<48 | A on ep 0x20 (A = GPU VA of the role-0 block), then the ready word and the
     * 0x89 ack on ep 0x21. Blocking: PASSIVE_LEVEL only. */
    if (b->fw1 == NULL) {
        STEP("agx_rtkit_gfx_init", agx_rtkit_gfx_init(dev, agx_fwinit_block_gpu_va(b->fw)));
        b->chans->submission_enabled = 1; /* accel+0x662 bit 0 (D 18.4) */
        b->reached = AGX_BS_READY;
        agx_log(dev->os, "agx: gfx ready role 0 ack sent\n");
        return AGX_OK;
    }
    b->rtkit->defer_ack = 1; /* macOS: no 0x89 before the second ready word (kext) */
    STEP("agx_rtkit_gfx_init_send", agx_rtkit_gfx_init_send(dev, agx_fwinit_block_gpu_va(b->fw)));
    STEP("agx_rtkit_gfx_wait_ready", agx_rtkit_gfx_wait_ready(dev, NULL));
    st = fw1_stage(b, &step);
    if (st != AGX_OK)
        return stopped(b, step, st);
    STEP("agx_rtkit_gfx_ack", agx_rtkit_gfx_ack(dev));
    STEP("gfx1 agx_rtkit_gfx_ack", agx_rtkit_gfx_ack(&b->fw1->dev));
    b->chans->submission_enabled = 1;
    b->reached = AGX_BS_READY;
    agx_log(dev->os, "agx: gfx ready roles 0 and 1, ack sent to both\n");
    return AGX_OK;
}

void agx_bringup_teardown(struct agx_bringup *b)
{
    agx_dev *dev;

    if (b == NULL || b->dev == NULL || b->dev->os == NULL)
        return;
    dev = b->dev;
    /* the ISR and the DPC go quiet first (gate off only if the ASC started, owner back to bring-up). From HANDOFF on agx_rtkit_init may have
     * run; a stop at the late fw-regwin line also leaves HANDOFF, and the disarm then writes no register (no rtkit, or asc_started 0); a
     * stop at the fw-regwin pre-check leaves PROBE, so nothing below runs */
    if (b->reached >= AGX_BS_HANDOFF && agx_rtkit_rx_disarm(dev) != AGX_OK)
        agx_log(dev->os, "agx: teardown: rtkit disarm did not complete\n");
    if (b->fw1 != NULL && b->fw1->stage && agx_rtkit_rx_disarm(&b->fw1->dev) != AGX_OK)
        agx_log(dev->os, "agx: teardown: gfx1 rtkit disarm did not complete\n");
    if (b->reached >= AGX_BS_FW_MAPPED && b->chans)
        agx_chan_fini(dev, b->chans); /* rings bound into the tables own no memory; this only closes them */
    if (b->uat == NULL)
        return;
    if (b->uat->fw_live) {
        /* Ruling D-11: no TLB invalidate is known to reach the GPU (K-02/K-03), so nothing the firmware may still read is unmapped, freed or
         * unlinked from the shared L2 */
        if (b->reached >= AGX_BS_FW_ALLOC && b->fw != NULL)
            agx_log(dev->os, "agx: firmware live, buffers kept (Ruling D-11)\n");
        return;
    }
    if (b->pio_mapped_bytes != 0) {
        (void)agx_uat_unmap(b->uat, b->regwin_fwva + AGX_BRINGUP_PIO_VA_OFF, b->pio_mapped_bytes);
        b->pio_mapped_bytes = 0;
    }
    if (b->regwin_mapped) {
        (void)agx_uat_unmap(b->uat, b->regwin_fwva, AGX_BRINGUP_REGWIN_MAP_BYTES);
        if (dev->mm != NULL)
            (void)agx_mm_forget(dev->mm, b->regwin_fwva);
        b->regwin_mapped = 0;
    }
    if (b->ksm != NULL)
        agx_ksm_free(dev, dev->mm, b->ksm);
    if (b->fw1 != NULL && b->fw1->mapped) {
        (void)agx_uat_unmap(b->uat, b->fw->block1.fwva, b->fw->block1.bytes);
        if (dev->mm != NULL)
            (void)agx_mm_forget(dev->mm, b->fw->block1.fwva);
        b->fw1->mapped = 0;
    }
    if (b->reached >= AGX_BS_FW_ALLOC && b->fw != NULL) {
        for (unsigned i = b->fw_mapped; i > 0; i--) {
            agx_uat_unmap(b->uat, b->fw->res[i - 1].fwva, b->fw->res[i - 1].bytes);
            if (dev->mm != NULL)
                (void)agx_mm_forget(dev->mm, b->fw->res[i - 1].fwva); /* unmapped before live: the range is free in agx_mm again */
        }
        b->fw_mapped = 0;
        agx_fwinit_free(dev, b->fw);
        b->reached = AGX_BS_NONE;
    }
    /* plan AU4-4: before live the driver's shared-L2 links go back to zero (the glue frees the L3 pages later), then the CPU view goes.
     * The H2-INIT probe leaf first: agx_uat_shl2_unlink_all forgets the driver's L3 pages, so the leaf of the held (or
     * failed-after-link) probe mapping must be cleared while s2_slot still finds it; then unlink, then, for a held run,
     * the zero read-back as the StopDevice/unload cleanup witness. */
    if (b->init_probe_va != 0) {
        agx_status st = agx_uat_unmap(b->uat, b->init_probe_va, AGX_UAT_PAGE);

        if (st != AGX_OK)
            agx_log(dev->os, "agx init-probe: teardown: probe leaf clear of va 0x%llx refused (%d); the descriptor unlink still runs\n",
                    (unsigned long long)b->init_probe_va, (int)st);
        b->init_probe_va = 0;
    }
    if (b->uat->shl2 != NULL) {
        (void)agx_uat_shl2_unlink_all(b->uat);
        if (b->init_probe_held) {
            bool zero = true;

            for (unsigned i = 0; i < AGX_UAT_SHL2_ENTRIES; i++)
                if (((volatile uint64_t *)b->uat->shl2)[i] != 0) {
                    agx_log(dev->os, "agx init-probe: teardown: shared-L2 entry 0x%x reads back 0x%llx: not zero, left as it is\n", i,
                            (unsigned long long)((volatile uint64_t *)b->uat->shl2)[i]);
                    zero = false;
                }
            if (zero)
                agx_log(dev->os, "agx init-probe: teardown: shared-L2 page all zero after the restore\n");
            b->init_probe_held = 0;
        }
        if (b->unmap_phys != NULL)
            b->unmap_phys(dev->os, b->uat->shl2, AGX_UAT_PAGE);
        b->uat->shl2 = NULL;
        b->uat->shl2_pa = 0;
    } else if (b->init_probe_held) {
        /* the view is gone but the hold flag is still set (an already-partial teardown): nothing to verify here */
        b->init_probe_held = 0;
    }
}

agx_status agx_bringup_shl2_precheck(const agx_fwinit_params *p)
{
    if (p == NULL)
        return AGX_EINVAL;
    if (p->shl2_pa == 0 || (p->shl2_pa & (AGX_UAT_PAGE - 1)) != 0 || p->shl2_size != AGX_UAT_PAGE || !p->shl2_write_ok)
        return AGX_EUNRESOLVED;
    return AGX_OK;
}

/* A8-SWITCH: one value, read cleanly, turns a switch on; absent, unreadable, not a REG_DWORD or any other value leaves it off */
_Bool agx_switch_shl2_write_ok(agx_status read_st, uint32_t value)
{
    return read_st == AGX_OK && value == 1;
}

uint32_t agx_switch_rtkit_buf_flags(agx_status read_st, uint32_t value)
{
    return (read_st == AGX_OK && value == 0x3) ? 0x3u : 0; /* 0x3 = agx_uat_slot2_flags(AGX_UAT_CLASS_SHARED_RW) */
}

/* ---- The H2-INIT dedicated init sequence (owner init-test consent 2026-11-16, S1-B2; declared in agx_bringup.h) ---- */

/* The shared-L2 entry the init probe links its one probe page at: an arbitrary all-zero entry of this boot (H1B-MEM2 proved the whole
 * page zero); the real firmware-buffer links of the armed path pick their own entries and are unaffected, because this sequence returns
 * every entry to zero before it stops. */
#define AGX_PROBE_SHL2_INDEX 0x100u

agx_status agx_bringup_init_probe(struct agx_bringup *b)
{
    struct agx_handoff not_described = {0}; /* pa/size 0: the platform did not describe the region */
    struct agx_handoff *h;
    const uint64_t va = AGX_FWCPU_SLOT2_BASE + ((uint64_t)AGX_PROBE_SHL2_INDEX << 25);
    agx_dev *dev;
    agx_status st;
    uint64_t pa = 0, cpu_control;
    void *page;

    if (b == NULL || (dev = b->dev) == NULL || dev->os == NULL || b->uat == NULL || b->fw == NULL || b->map_phys == NULL ||
        b->unmap_phys == NULL)
        return stopped(b, "agx_bringup_init_probe", AGX_EINVAL);
    if (b->uat->fw_live) /* D-11: the ladder that went live is not re-run on the same structs */
        return stopped(b, "fw_live", AGX_EPOLICY);
    b->reached = AGX_BS_NONE;
    b->stop = NULL;
    b->stop_st = AGX_OK;
    b->fw_mapped = 0;
    b->init_probe_va = 0;
    b->init_probe_held = 0;
    /* the ASC must be resident-not-running (H1) before anything is written; any other state is a stop, never written by this
     * sequence, which never calls agx_asc_start */
    cpu_control = agx_rd32(dev->os, dev->asc_base + AGX_ASC_CPU_CONTROL);
    agx_log(dev->os, "agx init-probe: CPU_CONTROL before 0x%x\n", (unsigned)cpu_control);
    if (cpu_control != 0)
        return stopped(b, "cpu-control-before", AGX_EPOLICY);

    /* read-only probe, then the same pre-write gate as the armed ladder: the shared-L2 params and the maintainer's write consent
     * (in the dedicated AGX_INIT_PROBE binary the glue sets fw.params.shl2_write_ok from the compile-time consent; the normal and
     * armed binaries still take it only from the registry value AgxHwqA25Shl2Write) */
    STEP("agx_probe_run", agx_probe_run(dev, &b->probe));
    b->reached = AGX_BS_PROBE;
    st = agx_bringup_shl2_precheck(&b->fw->params);
    if (st == AGX_EUNRESOLVED)
        agx_log(dev->os, "agx init-probe: stopped at shared-l2 (AGX_EUNRESOLVED: shl2_pa 0x%llx, shl2_size 0x%llx, shl2_write_ok %u)\n",
                (unsigned long long)b->fw->params.shl2_pa, (unsigned long long)b->fw->params.shl2_size,
                (unsigned)b->fw->params.shl2_write_ok);
    STEP("shared-l2", st);

    /* power first, exactly like the armed ladder (writes nothing when iBoot left the domains on, H1) */
    STEP("agx_power_on", agx_power_on(dev));
    b->reached = AGX_BS_POWER;
    STEP("agx_chip_decode", chip_from_probe_or_read(b));
    b->reached = AGX_BS_CHIP;

    dev->uat = b->uat;
    dev->fw = b->fw;
    b->uat->winram_top = dev->winram_top;
    STEP("agx_uat_init", agx_uat_init(b->uat, dev->os));
    b->uat->map_phys = b->map_phys;
    b->uat->unmap_phys = b->unmap_phys;
    b->uat->shl2 = b->map_phys(dev->os, b->fw->params.shl2_pa, AGX_UAT_PAGE);
    if (b->uat->shl2 == NULL) {
        agx_log(dev->os, "agx init-probe: no CPU view of the shared L2 page at 0x%llx\n", (unsigned long long)b->fw->params.shl2_pa);
        return stopped(b, "shared-l2 view", AGX_ENOMEM);
    }
    b->uat->shl2_pa = b->fw->params.shl2_pa;
    /* the existing TTBAT ctx-0 builder: on this hardware (iBoot enabled the MMU, H1) agx_uat_program dispatches to agx_uat_attach,
     * which writes only the 16-byte ctx-0 record into iBoot's zero GPTBAT page and issues the one proven invalidate */
    STEP("agx_uat_program", agx_uat_program(dev));
    b->reached = AGX_BS_UAT;

    /* one bounded shared-L2 link through the existing slot-2 builder (agx_uat_map -> slot2_map -> agx_uat_shl2_link): the entry must
     * be zero, the L3 page is driver-owned RAM, the leaf and the descriptor are the only writes; nothing here is firmware data */
    page = agx_alloc_coherent(dev->os, AGX_UAT_PAGE, AGX_UAT_PAGE, &pa);
    if (page == NULL)
        return stopped(b, "init-probe page", AGX_ENOMEM);
    st = agx_winram_dev_check(dev, pa, AGX_UAT_PAGE);
    if (st != AGX_OK) {
        agx_log(dev->os, "agx init-probe: probe page PA 0x%llx outside Windows-owned RAM (top 0x%llx): %d\n", (unsigned long long)pa,
                (unsigned long long)dev->winram_top, (int)st);
        return stopped(b, "init-probe page", st); /* the caller's pre-live free-all releases the page */
    }
    st = agx_uat_map(b->uat, va, pa, AGX_UAT_PAGE, AGX_UAT_CLASS_SHARED_RW);
    if (st != AGX_OK)
        return stopped(b, "init-probe map", st);
    b->init_probe_va = va; /* the link is live: teardown (StopDevice/unload, or the caller's failure path) clears the leaf, unlinks and zero-verifies */
    agx_log(dev->os, "agx init-probe: shared-L2 entry 0x%x = 0x%llx, leaf[0] = 0x%llx (probe page PA 0x%llx at va 0x%llx)\n",
            AGX_PROBE_SHL2_INDEX, (unsigned long long)((volatile uint64_t *)b->uat->shl2)[AGX_PROBE_SHL2_INDEX],
            (unsigned long long)(b->uat->shl2_l3[AGX_PROBE_SHL2_INDEX] ? b->uat->shl2_l3[AGX_PROBE_SHL2_INDEX][0] : 0),
            (unsigned long long)pa, (unsigned long long)va);

    /* the KMD-owned handoff init and the pre-ASC verify, exactly as the armed ladder runs them */
    h = b->handoff ? b->handoff : &not_described;
    h->map_phys = b->map_phys;
    h->unmap_phys = b->unmap_phys;
    STEP("agx_handoff_init", agx_handoff_init(dev, h, NULL, NULL));
    STEP("agx_handoff_verify", agx_handoff_verify(dev, h, NULL));
    publish_logbuf(b, h, AGX_HANDOFF_OFF_LOGBUF); /* H2-INIT6 P-LOG: non-fatal, after the magic pair (held with them) */

    /* H2-INIT hold (owner direction 2026-11-16): a successful run keeps the TTBAT ctx-0 record, the bounded shared-L2
     * link and the two handoff magic qwords in place after StartDevice, so the run's external EL2 readback (monitor
     * `hwprobe agxstat`, then `hwprobe agxmem`) witnesses them byte-for-byte. Nothing here is unlinked or unmapped;
     * the cleanup is StopDevice/unload: agx_bringup_teardown clears the probe leaf, unlinks the descriptor, reads the
     * page back to zero and unmaps the view. A cpu-control-after stop below leaves init_probe_held clear, so the
     * caller's failure teardown performs the same cleanup. */
    b->init_probe_held = 1;
    agx_log(dev->os, "agx init-probe: state held for external EL2 readback: TTBAT ctx-0 record, shared-L2 entry 0x%x = 0x%llx, "
                     "handoff magic qwords (monitor: hwprobe agxmem)\n",
            AGX_PROBE_SHL2_INDEX, (unsigned long long)((volatile uint64_t *)b->uat->shl2)[AGX_PROBE_SHL2_INDEX]);

    cpu_control = agx_rd32(dev->os, dev->asc_base + AGX_ASC_CPU_CONTROL);
    agx_log(dev->os, "agx init-probe: CPU_CONTROL after 0x%x\n", (unsigned)cpu_control);
    if (cpu_control != 0)
        return stopped(b, "cpu-control-after", AGX_EPOLICY);
    agx_log(dev->os, "agx init-probe: done (TTBAT ctx-0 record + invalidate, one shared-L2 link, two handoff magic qwords; "
                     "no RTKit, ASC CPU_CONTROL untouched; state held, teardown returns shared-L2 to zero)\n");
    return AGX_OK;
}

