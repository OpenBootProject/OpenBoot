// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/*
 * agxumd_cfront.h - the compute side of the front (COMPUTE.md section 2): the registry of compute pipelines (compiled kernels by pipeline id) and the execution of one recorded dispatch (the 64 KiB
 * CS buffer in the process's address space, the compute blob, the submission).  Portable C; the front (agxumd_front.c) owns one and hands it the kmt and the compiler.
 */
#ifndef AGXUMD_CFRONT_H
#define AGXUMD_CFRONT_H

#include <stddef.h>
#include <stdint.h>
#include "agxumd_cmd.h"
#include "agxumd_cs.h"
#include "agxumd_kmt.h"
#include "agxumd_rtc.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct agx_cfront agx_cfront;
typedef void (*agx_cfront_log_fn)(void *user, const char *line);

agx_cfront *agx_cfront_create(agx_kmt *kmt, agx_rtc *rtc, agx_cfront_log_fn log, void *log_user);   /* rtc may be NULL (kernels then come from agx_cfront_pso_add only) */
void agx_cfront_destroy(agx_cfront *c);
/* Compiles the DXIL compute shader (agx_rtc_get, compact slots) and registers it under id (nonzero).  0, or -1 with the reason in why. */
int agx_cfront_pso_create(agx_cfront *c, uint32_t id, const void *dxil, size_t len, uint64_t hash, char *why, size_t whycap);
/* GG5SPEC T.1: the same with the typed buffer formats of the bound views (agx_rtc_key.typed_fmt, 24 entries; NULL = none) */
int agx_cfront_pso_create_t(agx_cfront *c, uint32_t id, const void *dxil, size_t len, uint64_t hash, const uint32_t *typed_fmt, char *why, size_t whycap);
/* Registers a compiled kernel (the bytes are copied); for callers and tests that have one without the compiler */
/* GG6S: the same with a caller-built key (AGX_RTC_VSCS: the prerast vertex kernel of a vertex shader) */
int agx_cfront_pso_create_key(agx_cfront *c, uint32_t id, const void *dxil, size_t len, uint64_t hash, const agx_rtc_key *key, char *why, size_t whycap);
int agx_cfront_pso_add(agx_cfront *c, uint32_t id, const agx_rtc_prog *prog, char *why, size_t whycap);
void agx_cfront_pso_destroy(agx_cfront *c, uint32_t id);
const agx_rtc_prog *agx_cfront_pso_find(const agx_cfront *c, uint32_t id);

/* Runs one dispatch on ctx: waits for the ring entry's last submission, builds the CS buffer, submits the compute blob.  0 and *fence, or -1 with the reason in why. */
int agx_cfront_run(agx_cfront *c, agx_kmt_ctx *ctx, const agx_dispatch *d, uint64_t *fence, char *why, size_t whycap);
/* the reader of the CPU contents of application allocations (agx_gen1_read over the registered buffers): SRV textures of a dispatch (agx_dispatch.tex_src_mask) are read through it and swizzled
 * into the GPU layout in a texture shadow of the CS ring slot (AGX_CS_TEX_VA_BASE + slot * AGX_CS_TEX_STRIDE, AGX_CS_TEX_BYTES); without a reader such a dispatch is refused */
void agx_cfront_set_reader(agx_cfront *c, int (*rd)(void *u, uint64_t va, size_t len, void *out), void *rd_user);
/* INTEGRATION.md 026: the writer of the same allocations (agx_gen1_write): RW textures of a dispatch (agx_dispatch.img_src_mask) are written back through it when the dispatch is complete */
void agx_cfront_set_writer(agx_cfront *c, int (*wr)(void *u, uint64_t va, size_t len, const void *in), void *wr_user);
uint32_t agx_cfront_writebacks(const agx_cfront *c);      /* RW textures written back so far */
#define AGX_CS_TEX_VA_BASE (AGX_CS_VA_BASE + 0x800000ull)
#define AGX_CS_TEX_STRIDE  0x100000ull
#define AGX_CS_TEX_BYTES   0xf0000u     /* the shadow of one slot; the rest of the stride stays an unmapped guard */
uint32_t agx_cfront_runs(const agx_cfront *c);
/* PERF.md section 6 (compute batching, UMD switch ComputeBatch): n (2..AGX_CS_CHAIN_MAX) dispatches as ONE submission: n ring slots in a row (each must be free), one CS buffer each (agx_cs_build),
 * the first one's control stream launches all n (agx_cs_chain_stream with `barrier` between them), one AGX_SUBMIT_FLAGS_CHAIN blob.  Dispatches with a texture or a RW texture are refused (they run
 * alone: the CPU writes their shadow, and a RW texture is written back after its fence).  0 and *fence, or -1 with the reason in why (nothing submitted). */
int agx_cfront_run_chain(agx_cfront *c, agx_kmt_ctx *ctx, const agx_dispatch *const *d, uint32_t n, uint32_t barrier, uint64_t *fence, char *why, size_t whycap);
uint32_t agx_cfront_chains(const agx_cfront *c);          /* chain submissions so far */
/* PERF.md item 2: AGX_SUBMIT_FLAGS_CACHE_HINTS for the NEXT agx_cfront_run only (it clears them). CPU_CLEAN_EXCEPT_CS is dropped by the run when it writes a texture shadow (CPU-written memory
 * besides the CS buffer). The caller sets them only for dispatches of one command list with no CPU access in between (agxumd_front.c), and only with the UMD switch CacheHint on. */
void agx_cfront_set_hints(agx_cfront *c, uint32_t hints);
/* PERF.md section 7 (compute cache scope, UMD switch ComputeScope): the range table (AGX_SUBMIT_FLAGS_RANGES) for the NEXT agx_cfront_run / agx_cfront_run_chain only: clean[] = the CPU-written ranges
 * (the kmt's dirty take), inval[] = the UAV allocations the job (and the earlier jobs whose invalidate was skipped) wrote; agx_cfront_clear_ranges drops it. agx_cfront_ranges_sent: the last submission
 * carried the table. */
void agx_cfront_set_ranges(agx_cfront *c, const agx_va_range *clean, uint32_t nclean, const agx_va_range *inval, uint32_t ninval);
void agx_cfront_clear_ranges(agx_cfront *c);
int agx_cfront_ranges_sent(const agx_cfront *c);

#ifdef __cplusplus
}
#endif
#endif
