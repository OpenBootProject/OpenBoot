// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* SMC telemetry page reader (SMC_TELEM images, a development stream): the page the OpenBoot EL2 hypervisor serves at the window GPU0 `_DSM` function 3 names (core/agx_dsm.h). Pure logic, no OS: the glue maps the window and
 * supplies a 32-bit read. Page format: openboot/src/smc_telem.h (magic "OBTM", version 1, seqlock at +0x08, derived channels at +0x40 + 4 * channel: temperatures in tenths of Kelvin, fans in RPM, power in mW, 0 when the channel is
 * not valid; validity mask at +0xC0, which EL2 reads as 0 when the page has not been refreshed for 3 s). Every load of the window is a trap into EL2 (about 7 us), so the reader takes the few words it needs, not the page.
 * Nothing here is made up: a channel whose mask bit is clear reads 0 = "not reported". */
#ifndef AGX_SMCT_H
#define AGX_SMCT_H

#include <stdint.h>

#define AGX_SMCT_MAGIC 0x4D54424Fu /* the bytes 'O' 'B' 'T' 'M' */
#define AGX_SMCT_VERSION 1u
#define AGX_SMCT_PAGE 0x1000u
#define AGX_SMCT_OFF_MAGIC 0x00u
#define AGX_SMCT_OFF_VERSION 0x04u
#define AGX_SMCT_OFF_SEQ 0x08u
#define AGX_SMCT_OFF_FLAGS 0x18u
#define AGX_SMCT_OFF_CH 0x40u
#define AGX_SMCT_OFF_MASK 0xC0u
/* channel indices (smc_telem.h enum smct_ch) */
enum { AGX_SMCT_CH_CPU = 0, AGX_SMCT_CH_GPU = 1, AGX_SMCT_CH_FAN0 = 8, AGX_SMCT_CH_FAN1 = 9, AGX_SMCT_CH_FAN0_MAX = 10, AGX_SMCT_CH_FAN1_MAX = 11, AGX_SMCT_CH_PSYS = 12, AGX_SMCT_CH_PDC = 13, AGX_SMCT_CH_PGPU = 14 };
#define AGX_SMCT_RETRIES 4u

typedef uint32_t (*agx_smct_rd32_fn)(void *ctx, uint32_t off);

struct agx_smct_sample {
    uint32_t ok;           /* 1: a consistent page of a known format was read (the channels below may still be 0 = not reported) */
    uint32_t seq, flags, mask;
    uint32_t gpu_temp_dc;  /* GPU die in deci-Celsius (the maximum of the GPU sensors), 0 = not reported or implausible (1..150 C) */
    uint32_t cpu_temp_dc;
    uint32_t fan_rpm;      /* the faster of the two fans; 0 = not reported (a stopped fan reads 0 as well) */
    uint32_t fan_max_rpm;
    uint32_t gpu_power_mw; /* the build's GPU power key; 0 = the build names none or the channel is not valid */
    uint32_t sys_power_mw;
};

/* One consistent read: magic, version, seq (even), the channels, seq again; retried up to AGX_SMCT_RETRIES times when the writer was inside a publish. 0 on success (o->ok 1), -1 for a page that is not ours (magic or
 * version), -2 for a page that never became stable. o is zeroed first. */
int agx_smct_read(agx_smct_rd32_fn rd, void *ctx, struct agx_smct_sample *o);

/* tenths of Kelvin -> deci-Celsius; 0 below 0.1 C or above 150 C (a reading outside is not a reading) */
uint32_t agx_smct_dk_to_dc(uint32_t dk);

#endif
