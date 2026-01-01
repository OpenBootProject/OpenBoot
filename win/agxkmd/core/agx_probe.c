// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "agx_probe.h"
#include "agx_regs.h"

/* The fault word the firmware reports at (GPU window) 0xd8c0: FW0 11c [PROVEN firmware side]; its meaning on the AP side is UNRESOLVED
 * (design Q-A3), the probe only reports the raw qword. */
#define AGX_PROBE_OFF_FAULT 0xd8c0u

#define R32(n, o, p) {(n), (o), 32, (p)}
const struct agx_probe_read agx_probe_reads[AGX_PROBE_NREADS] = {
    /* 0: the gate for the rest (design 6.1 A3) */
    R32("ps_gfx", AGX_GFX_FENDER_PG_STATUS, AGX_PROBE_ALWAYS),
    /* 1-6: CHIP_INFO_0..5 (A1, Q-A3) */
    R32("chip_info_0", AGX_GFX_CHIP_INFO_0, AGX_PROBE_IF_GFX_ON),
    R32("chip_info_1", AGX_GFX_CHIP_INFO_1, AGX_PROBE_IF_GFX_ON),
    R32("chip_info_2", AGX_GFX_CHIP_INFO_2, AGX_PROBE_IF_GFX_ON),
    R32("chip_info_3", AGX_GFX_CHIP_INFO_3, AGX_PROBE_IF_GFX_ON),
    R32("chip_info_4", AGX_GFX_CHIP_INFO_4, AGX_PROBE_IF_GFX_ON),
    R32("chip_info_5", AGX_GFX_CHIP_INFO_5, AGX_PROBE_IF_GFX_ON),
    /* 7-12: UAT control block (A4, Q-A3) */
    R32("uat_enable", AGX_MMU_UAT_MMU_ENABLE, AGX_PROBE_IF_GFX_ON),
    R32("uat_cfg_j", AGX_MMU_UAT_CFG_J, AGX_PROBE_IF_GFX_ON),
    R32("uat_cfg_i", AGX_MMU_UAT_CFG_I, AGX_PROBE_IF_GFX_ON),
    R32("uat_cfg_a", AGX_MMU_UAT_CFG_A, AGX_PROBE_IF_GFX_ON),
    R32("uat_cfg_b", AGX_MMU_UAT_CFG_B, AGX_PROBE_IF_GFX_ON),
    R32("uat_ttba", AGX_MMU_UAT_TTBA_ROOT, AGX_PROBE_IF_GFX_ON),
    /* 13-15: gfx-asc CPU_CONTROL, IDLE_STATUS, OUTBOX0_CTRL (A5, Q-A1); status words only, no mailbox data word */
    R32("asc_cpu_control", AGX_OFF_ASC_GFX + AGX_ASC_CPU_CONTROL, AGX_PROBE_IF_GFX_ON),
    R32("asc_idle", AGX_OFF_ASC_GFX + AGX_ASC_IDLE_STATUS, AGX_PROBE_IF_GFX_ON),
    R32("asc_outbox_ctrl", AGX_OFF_ASC_GFX + AGX_ASC_OUTBOX0_CTRL, AGX_PROBE_IF_GFX_ON),
    /* 16: RVBAR qword (A6); offset 0 INFERRED-strong (U18-a) */
    {"rvbar", AGX_OFF_ASC_GFX_RVBAR, 64, AGX_PROBE_IF_GFX_ON},
    /* 17: fault qword (Q-A3) */
    {"fault", AGX_PROBE_OFF_FAULT, 64, AGX_PROBE_IF_GFX_ON},
};

agx_status agx_probe_run(agx_dev *dev, struct agx_probe_result *r)
{
    unsigned i;

    if (!dev || !dev->os || !r)
        return AGX_EINVAL;
    *r = (struct agx_probe_result){0};
    for (i = 0; i < AGX_PROBE_NREADS; i++) {
        const struct agx_probe_read *e = &agx_probe_reads[i];
        uint64_t a = dev->gfx_base + e->gpu_off;

        if (e->pre == AGX_PROBE_IF_GFX_ON && !r->gfx_on) {
            r->skipped |= 1u << i;
            continue;
        }
        r->value[i] = e->width == 64 ? agx_rd64(dev->os, a) : agx_rd32(dev->os, a);
        if (i == 0)
            r->gfx_on = (r->value[0] & AGX_GFX_FENDER_PG_STATUS_ACTUAL_MASK) == AGX_GFX_FENDER_PG_STATUS_ACTUAL_MASK;
    }
    return AGX_OK;
}

void agx_probe_log(agx_dev *dev, const struct agx_probe_result *r)
{
    if (!dev || !dev->os || !r)
        return;
    if (!r->gfx_on) {
        agx_log(dev->os, "agx: probe done armed=0 ps=0x%x gfx off, GPU window reads skipped\n", (unsigned)r->value[0]);
        return;
    }
    agx_log(dev->os, "agx: probe done armed=0 ps=0x%x chip=0x%x uat=0x%x/0x%x asc=0x%x/0x%x rvbar=0x%llx\n",
            (unsigned)r->value[0], (unsigned)r->value[1], (unsigned)r->value[7], (unsigned)r->value[8],
            (unsigned)r->value[13], (unsigned)r->value[14], (unsigned long long)r->value[16]);
}

agx_status agx_chip_decode(uint32_t v, uint32_t *chip_id, uint32_t *subvariant)
{
    uint32_t v2 = (v >> 16) & 0xff, v1 = (v >> 12) & 0xf, v0 = (v >> 8) & 0xf;
    uint32_t chip, sub;

    if (!chip_id || !subvariant)
        return AGX_EINVAL;
    if (((v >> AGX_GFX_CHIP_INFO_0_FAMILY_SHIFT) & AGX_GFX_CHIP_INFO_0_FAMILY_MASK) != AGX_GFX_CHIP_FAMILY_G17X)
        return AGX_EIO;
    switch (v2) {
    case 2: chip = AGX_FW_CHIP_G17G; break;
    case 3: chip = AGX_FW_CHIP_G17S; break;
    case 4: chip = AGX_FW_CHIP_G17C; break;
    case 6: chip = AGX_FW_CHIP_G17D; break;
    default: return AGX_EIO;
    }
    if (chip == AGX_FW_CHIP_G17D) {
        if (v1 == 1 && v0 == 0) sub = AGX_FW_SUB_A0;
        else if (v1 == 1 && v0 == 1) sub = AGX_FW_SUB_A1;
        else return AGX_EIO;
    } else {
        if (v1 == 0 && v0 == 0) sub = AGX_FW_SUB_A0;
        else if (v1 == 1 && v0 == 0) sub = AGX_FW_SUB_B0;
        else if (v1 == 1 && v0 == 1) sub = AGX_FW_SUB_B1;
        else if (v1 == 2 && v0 == 0) sub = AGX_FW_SUB_C0;
        else return AGX_EIO;
    }
    *chip_id = chip;
    *subvariant = sub;
    return AGX_OK;
}
