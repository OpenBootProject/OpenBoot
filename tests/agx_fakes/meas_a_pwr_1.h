// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Host-test fixtures 'measured 2026-11-12 a-pwr-1' (plan run 10, task A10-MEAS): the words the EL2 step `agxpwr` (AGX_PWRPROBE=1, ref 1b49aee)
 * read and wrote on the M5 Pro (T6050) in hardware run a-pwr-1, copied from its raw reply
 * (sha256 a9f1b3b74bbb5b89... identical to hw-run-a-pwr-1.md section 3, lines 52-97;
 * hw-queue.md section 'Answers 2026-11-12 (stream A, run a-pwr-1)'). Every value is one reading of one boot: PROVEN as a reading (the
 * probe-1.txt line is named), not a constant of the driver and not a promise for another boot. No file of openboot-windows-drivers/drivers/gpu/agxkmd or openboot includes
 * this header; openboot-windows-drivers/tests/agxkmd_host/test_meas.c and tests/agx_el2_host/test_agxpwr_meas.c do.
 *
 * What the run did NOT print, and the fixtures therefore do not claim: the value of the read right after each PS write (only that its bits 7:4
 * were not 0xf, since the step printed "on after 10 us", i.e. the first poll missed and the second, after one 10 us delay, hit), any word
 * outside the 22 rows and the 8 power words (FENDER_DYN_GATE 0xd06030 among them), and any DRAM content (iBoot's GPTBAT page included). */
#ifndef MEAS_A_PWR_1_H
#define MEAS_A_PWR_1_H

#include <stdint.h>

#define MEAS_LABEL "measured 2026-11-12 a-pwr-1"

/* ---- the power words (probe-1.txt lines 3-10 'before', 17-24 'after'; PAs are the agxpwr_words[] ones) ---- */
#define MEAS_PA_PS_GFX 0x2300e80110ULL
#define MEAS_PA_PS_GPX 0x2300e80000ULL
#define MEAS_PA_PS_AFR 0x2300e80100ULL
#define MEAS_PA_PS_CS  0x2300e80108ULL

#define MEAS_BEFORE_PS_GFX 0x0f040300u /* line 3: target 0, actual 0 (off), bits 9:8 = 3, auto-min 4, bit 28 clear */
#define MEAS_BEFORE_PS_GPX 0x1f0003ffu /* line 4: target 0xf, actual 0xf, bit 28 set, busy bits 30/10 clear: on */
#define MEAS_BEFORE_PS_AFR 0x0f040300u /* line 5: off, like GFX */
#define MEAS_BEFORE_PS_CS  0x0f000300u /* line 6: never written */

/* the two writes and the first word that read on (lines 11-12 AFR, 14-15 GFX); GPX line 13 "on, not written" */
#define MEAS_WRITE_AFR 0x0f04000fu
#define MEAS_ON_AFR    0x0f0403ffu
#define MEAS_WRITE_GFX 0x0f04000fu
#define MEAS_ON_GFX    0x0f0403ffu
#define MEAS_ON_AFTER_US 10u /* "on after 10 us": the poll right after the write missed, the one after a 10 us delay hit */

#define MEAS_AFTER_PS_GFX 0x0f0403ffu /* line 17 */
#define MEAS_AFTER_PS_GPX 0x1f0003ffu /* line 18, unchanged */
#define MEAS_AFTER_PS_AFR 0x0f0403ffu /* line 19 */
#define MEAS_AFTER_PS_CS  0x0f000300u /* line 20, unchanged */

/* the four GFX-die group words (lines 7-10 and 21-24): 0 before and after, never written */
#define MEAS_NDIE 4u
static const uint64_t meas_die_pa[MEAS_NDIE] = {0x2380700000ULL, 0x2380708000ULL, 0x2380710000ULL, 0x2300f04000ULL};
#define MEAS_DIE_WORD 0u

/* ---- the GPU-window rows (lines 25-46, in the order agxpwr_rows[] reads them; rows 0..17 = agx_probe_reads[]) ---- */
#define MEAS_GPU_WIN 0x2300000000ULL

#define MEAS_PS_GFX          0x0f0403ffu /* line 25 (the row, = the 'after' word) */
#define MEAS_CHIP_INFO_0     0x0b031100u /* line 26: bits 31:24 0x0b, 23:16 0x03, 15:12 1, 11:8 1 */
#define MEAS_UAT_ENABLE      0x00000001u /* line 32 */
#define MEAS_UAT_CFG_J       0x000003ffu /* line 33 */
#define MEAS_UAT_CFG_I       0x00000001u /* line 34 */
#define MEAS_UAT_CFG_A       0x003680d8u /* line 35 */
#define MEAS_UAT_CFG_B       0x003680d8u /* line 36 */
#define MEAS_UAT_TTBA        0x042fffeau /* line 37 */
#define MEAS_ASC_CPU_CONTROL 0x00000000u /* line 38: bit 4 (RUN) clear */
#define MEAS_ASC_IDLE        0x0000006au /* line 39 */
#define MEAS_ASC_OUTBOX_CTRL 0x00020001u /* line 40: bit 17 set, bit 16 clear, bit 0 set, bits 23:20 zero */
#define MEAS_RVBAR           0x0000010001028001ULL /* line 41: bit 0 set */
#define MEAS_FAULT           0x0000000000000000ULL /* line 42 */
#define MEAS_FAULT_ADDR      0x0000000000000000ULL /* line 43 */

struct meas_row {
    const char *name;
    uint32_t gpu_off;
    uint8_t width; /* 32 or 64 */
    uint64_t value;
};
#define MEAS_NROWS 22u
static const struct meas_row meas_rows[MEAS_NROWS] = {
    {"ps_gfx", 0xe80110, 32, MEAS_PS_GFX},
    {"chip_info_0", 0xd04000, 32, MEAS_CHIP_INFO_0},
    {"chip_info_1", 0xd04008, 32, 0x000b0a00u},
    {"chip_info_2", 0xd04010, 32, 0x0011020au},
    {"chip_info_3", 0xd04014, 32, 0x00040404u},
    {"chip_info_4", 0xd04018, 32, 0x01320311u},
    {"chip_info_5", 0xd0401c, 32, 0x400c1809u},
    {"uat_enable", 0xd08000, 32, MEAS_UAT_ENABLE},
    {"uat_cfg_j", 0xd08004, 32, MEAS_UAT_CFG_J},
    {"uat_cfg_i", 0xd08008, 32, MEAS_UAT_CFG_I},
    {"uat_cfg_a", 0xd08014, 32, MEAS_UAT_CFG_A},
    {"uat_cfg_b", 0xd08018, 32, MEAS_UAT_CFG_B},
    {"uat_ttba", 0xd0802c, 32, MEAS_UAT_TTBA},
    {"asc_cpu_control", 0x2600044, 32, MEAS_ASC_CPU_CONTROL},
    {"asc_idle", 0x2608000, 32, MEAS_ASC_IDLE},
    {"asc_outbox_ctrl", 0x2608114, 32, MEAS_ASC_OUTBOX_CTRL},
    {"rvbar", 0x2050000, 64, MEAS_RVBAR},
    {"fault", 0xd8c0, 64, MEAS_FAULT},
    {"fault_addr", 0xd8c8, 64, MEAS_FAULT_ADDR},
    {"chip_info_04", 0xd04004, 32, 0x00000000u},
    {"chip_info_0c", 0xd0400c, 32, 0x00070d00u},
    {"sgx_d14000", 0xd14000, 32, 0x00000000u},
};

/* ---- the ADT (macOS dump ~/macos-m5-dump/m5dump/meta/ioreg-devicetree.txt, /arm-io/sgx; another boot than a-pwr-1) ---- */
#define MEAS_ADT_TTBAT_PHYS_ADDR_BASE 0x042fffeau     /* "ttbat-phys-addr-base" = <eaff2f04>, ioreg :12288 [PROVEN] */
#define MEAS_ADT_GPU_REGION_BASE      0x10bfffa8000ULL /* "gpu-region-base" = <0080faff0b010000>, ioreg :12307 [PROVEN] */
#define MEAS_ADT_GPU_REGION_SIZE      0x4000ULL        /* "gpu-region-size" = <0040000000000000>, ioreg :12308 [PROVEN] */
#define MEAS_ADT_SHARED_L2_BASE       0x10bfff24000ULL /* "gfx-shared-l2-region-base" = <0040f2ff0b010000>, ioreg :12271 [PROVEN] */

#endif
