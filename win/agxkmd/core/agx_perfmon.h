/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* PERF.md section 10: the GPU performance-state read-out per job and the KMD's perf switches (all default off).
 *
 * Read-out (registry PerfLog 1): after every job the power block words GFX1 writes (PB+0x38 state it set, PB+0x50 target * 100, PB+0x4c the
 * requester that won, PB+0x121cc utilisation input, PB+0xb9c / +0xbcc filtered utilisation / controller output (f32), PB+0x78 AFR state,
 * PB+0x22cc floor demand) and the config cap cfg+0x9c, plus, only while PB+0x38 != 0 (GPU powered), the two hardware state registers
 * G+0xd4c004 (core perf state, the gpuon register) and G+0xd06160 (AGX_CR_FNDR_AFR_GLB_PERF_STATE_CONTROL, the AFR/CS domain). A per-state job
 * histogram; a line on every state change and every 256th job, at most AGX_PERFMON_LINES lines per instance.
 *
 * Switches (wddm/agx_wddm.c, registry):
 *   PerfCap c (1..13): cfg+0x9c = c * 100 at StartDevice. The kext's run-time path (updatePerfStateCap); GFX1 reads it every tick (live write proven:
 *                      dvfs-auto3-report.md, E0). It only lowers: target = min(demand, cap) (F1:0x13ebc).
 *   PerfTempC t (60..110): thermal back-off on the same cap word: at or above t C (SMC GPU temperature) one state down per 500 ms (never below
 *                      AGX_PERFMON_TCAP_MIN), one state up per 500 ms at or below t - AGX_PERFMON_HYST_C. The cap also bounds PerfFloor.
 *   PerfFloor f (1..13): request-9 floor PB+0x22cc = PB+0x22d0 = f * 100 written into the init image (fresh firmware start = a Windows boot only;
 *                      an ATTACH logs that it needs a reboot). F1:0x14748:438-468 / F1:0x2bb74:1718; with the quantum on it is UNPROVEN on hardware.
 *   PerfAfr p (1..13): one write G+0xd06160 = p | 0x10 at StartDevice, polled (& 0x1f) == p for 6 ms, as GFX1's F1:0x28510 / F1:0x28670 do. GFX1
 *                      clamps its own AFR request to blk0+0x1cb0 = 0 (Table D8 not filled), so the AFR/CS domain sits at state 0 otherwise (H: the
 *                      domain the PMP votes through the dashboard, F1:0xe540:32-55). GFX1 rewrites it only when its own AFR value changes (never, with 0).
 *   PerfPin p (1..13): one write G+0xd4c004 = p | 0x10 at StartDevice (the `agxfw gpuon p` write, 0.985 of macOS at 13): bench only, the firmware's
 *                      controller does not know it and overrides it at its next own state change.
 * Pure helpers here; the reads and writes are in agx_gpu.c (agx_gpu_perf_*). */
#ifndef AGX_PERFMON_H
#define AGX_PERFMON_H

#include <stdint.h>

#define AGX_PERFMON_LINES 400u
#define AGX_PERFMON_EVERY 256u
#define AGX_PERFMON_NA 0xffffffffu
#define AGX_PERFMON_HYST_C 3u
#define AGX_PERFMON_TCAP_MIN 4u    /* the thermal back-off never caps below state 4 (796 MHz) */
#define AGX_PERFMON_TCAP_MS 500u
#define AGX_PERFMON_G_PSTATE 0xd4c004u
#define AGX_PERFMON_G_AFR 0xd06160u

struct agx_perf_sample {
    uint32_t cur, target, limiter, util_in, util_filt_c, util_out_c, afr, floor, cap;
    uint32_t hw_state, hw_afr; /* & 0x1f of the two registers; AGX_PERFMON_NA = not read (GPU off or no window) */
};

struct agx_perfmon {
    uint64_t n;            /* jobs sampled */
    uint32_t jobs[16];     /* jobs per PB+0x38 state */
    uint32_t last_cur;
    uint32_t lines;
    uint32_t max_cur;
    /* thermal back-off */
    uint32_t tcap;         /* the cap state the back-off wrote, 0 = none yet */
    uint64_t t_next_ms;
};

/* the words of one sample from the power block and the config block (byte views; caller made them current) */
void agx_perfmon_read(const uint8_t *pb, const uint8_t *cfg, struct agx_perf_sample *s);
/* account one job; 1 = print a line for it */
int agx_perfmon_add(struct agx_perfmon *m, const struct agx_perf_sample *s);
/* non-negative f32 bits -> hundredths (0 for negative / NaN / huge) */
uint32_t agx_perfmon_f32_c(uint32_t f);
/* the next thermal cap: cap (current, 1..top), temperature in deci-C (0 = unknown: no change), limit in C */
uint32_t agx_perfmon_tcap_step(uint32_t cap, uint32_t top, uint32_t temp_dc, uint32_t limit_c);

/* PERF.md section 10.10 (054): PerfTrace, a periodic sampler (system thread, PASSIVE_LEVEL, registry PerfTrace = period ms, 0 = off, PerfTraceN = samples).
 * Each sample reads the AGX_PTR_PB_N power-block words, the AGX_PTR_CFG_N config words and, while PB+0x38 != 0, the AGX_PTR_HW_N GPU registers.
 * Offsets in the tables below (agx_perfmon.c); the PTRA / PTRB lines print them in this order, raw hex (f32 words decoded on the host). */
#define AGX_PTR_PB_N 32u
#define AGX_PTR_RES_N 14u   /* PB+0x228 + 4 i, i = 0..13: per-state residency (24 MHz ticks, F1:0xe540:71-74), printed in PTRB */
#define AGX_PTR_CFG_N 5u
#define AGX_PTR_HW_N 4u
#define AGX_PTR_X_N 3u    /* PTRB: PB+0x224 residency stamp, PB+0x6ac VCM change stamp (low word), PB+0x938 VCM last state (F1:0x235a4) */
extern const uint32_t agx_ptr_pb_off[AGX_PTR_PB_N];
extern const uint32_t agx_ptr_cfg_off[AGX_PTR_CFG_N];
extern const uint32_t agx_ptr_hw_off[AGX_PTR_HW_N];
extern const uint32_t agx_ptr_x_off[AGX_PTR_X_N];
struct agx_ptr_sample {
    uint32_t pb[AGX_PTR_PB_N], res[AGX_PTR_RES_N], cfg[AGX_PTR_CFG_N], hw[AGX_PTR_HW_N], x[AGX_PTR_X_N]; /* hw[i] = AGX_PERFMON_NA when not read */
};

#endif
