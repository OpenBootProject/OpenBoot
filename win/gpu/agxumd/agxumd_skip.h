// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_skip.h - the per-process skip / refusal ledger (TOOLSKIP.md).  Logging only: every place that skips a draw / dispatch / copy / clear / resolve, refuses a pass or keeps a resource memory-only adds one to a
 * counter of a stable short reason code.  The table is written as ONE machine-readable line (agxumd_log.c: at device destroy, at a device error and at process detach):
 *     agxumd: [ms] AGXSKIP v1 pid=<n> <reason>=<count> <reason>=<count> ...
 * `<reason>` is a code of AGX_SKIP_CODES (lower case, dot-separated group) or a code with a detail slug (`draw.memonly:no_front_byte_size`).  A line with no reason is a process that skipped nothing.  The last line of a
 * pid is its total (the counts are cumulative); tools/agxpkg/skipledger.py parses it.  Portable: the host tests link agxumd_skip.c unchanged. */
#pragma once
#include <stddef.h>
#include <stdint.h>

/* X(ENUM, "text").  The text is the ledger key and never changes once shipped; new codes are appended. */
#define AGX_SKIP_CODES(X) \
    X(DRAW_NOVS, "draw.novs") \
    X(DRAW_NOPS, "draw.nops") \
    X(DRAW_ADJ_NOGS, "draw.adj_nogs") \
    X(DRAW_PSUAV_NOATT, "draw.psuav_noatt") \
    X(DRAW_PSUAV_BAD, "draw.psuav_bad") \
    X(DRAW_PSUAV_STORE, "draw.psuav_store") \
    X(DRAW_CB_HIGH, "draw.cb_high") \
    X(DRAW_VS_SRV, "draw.vs_srv") \
    X(DRAW_RT_UNRES, "draw.rt_unres") \
    X(DRAW_DS_UNRES, "draw.ds_unres") \
    X(DRAW_H5, "draw.srv_is_output") \
    X(DRAW_MEMONLY, "draw.memonly") \
    X(DRAW_TILED, "draw.tiled_use") \
    X(DRAW_DEPTHSRV, "draw.depthsrv") \
    X(DRAW_PSO_REFUSED, "draw.pso_refused") \
    X(DRAW_EMU_STAGE, "draw.emu_stage") \
    X(DRAW_NO_TARGET, "draw.no_target") \
    X(LIST_DRAW_UNDRAWABLE, "list.draw_undrawable") \
    X(LIST_DRAW_ZERO, "list.draw_zero_count") \
    X(DRAW_SRV_HIGH, "draw.srv_high") \
    X(DISP_NOCS, "disp.nocs") \
    X(DISP_TYPED_SETS, "disp.typed_sets") \
    X(DISP_CS_REFUSED, "disp.cs_refused") \
    X(GENMIPS_MEMONLY, "genmips.memonly") \
    X(GENMIPS_ARRAY, "genmips.array_msaa") \
    X(GENMIPS_RTV, "genmips.rtview_chain") \
    X(GENMIPS_LEVEL, "genmips.level_refused") \
    X(CLEAR_GPUONLY, "clear.gpu_only") \
    X(CLEAR_MEMONLY, "clear.memonly") \
    X(CLEARVIEW_UNRES, "clearview.unres") \
    X(CLEARVIEW_GPUCLEAR, "clearview.needs_gpuclear") \
    X(CLEARVIEW_RECTS, "clearview.rects_nogpu") \
    X(CLEARVIEW_RECTFMT, "clearview.rect_format") \
    X(CLEARVIEW_UAV, "clearview.uav_format") \
    X(CLEARUAV_FMT, "clearuav.format") \
    X(CLEARRTV_UNRES, "clearrtv.unres") \
    X(CLEARRTV_GPUCLEAR, "clearrtv.needs_gpuclear") \
    X(CLEARDSV_UNRES, "cleardsv.unres") \
    X(COPY_SUBRES, "copy.subresource") \
    X(COPY_MEMONLY, "copy.memonly") \
    X(MAP_MEMONLY, "map.memonly") \
    X(RESOLVE_NOFORM, "resolve.no_form") \
    X(INITDATA_ARRAY, "res.initdata_array") \
    X(RES_MEMONLY, "res.memonly") \
    X(RES_STAGING, "res.staging_mem") \
    X(RES_ALLOC_REFUSED, "res.alloc_refused") \
    X(SHADER_REFUSED, "shader.refused") \
    X(PSO_REFUSED, "pso.refused") \
    X(FLUSH_LIST_ERR, "flush.list_error") \
    X(FLUSH_REC_REFUSED, "flush.list_refused_recording") \
    X(FLUSH_FRONT_REFUSED, "flush.list_refused_front") \
    X(LIST_DRAW_DROPPED, "list.draw_dropped") \
    X(LIST_PASS_SPLIT, "list.pass_split") \
    X(LIST_PASS_DROPPED, "list.pass_dropped") \
    X(LIST_REFUSED, "list.refused") \
    X(LIST_V1_REFUSED, "list.v1_refused") \
    X(EXEC_KERNEL_REFUSED, "exec.kernel_refused") \
    X(EXEC_NOT_SUBMITTED, "exec.not_submitted") \
    X(CLEAR_PASS_NOCOLOUR, "list.clear_only_nocolour") \
    X(DEVICE_ERROR, "device.error") \
    X(DEVICE_UNSUPPORTED, "device.unsupported") \
    X(STUB_HIT, "stub.hit") \
    X(UPDATE_RTVIEW, "update.rtview_nocodec")

enum agx_skip_code {
    AGX_SK_NONE = 0,
#define X(e, s) AGX_SK_##e,
    AGX_SKIP_CODES(X)
#undef X
    AGX_SK_COUNT
};

#define AGX_SKIP_VERSION 1
#define AGX_SKIP_DYN_MAX 64u        /* distinct `code:slug` details per process; the rest count as `other.dyn` */

void agx_skip_note(int code);                           /* +1 on a code (any thread) */
void agx_skip_note_n(int code, unsigned n);
void agx_skip_note_why(int code, const char *why);      /* +1 on `<code>:<slug of why>` (the reason string of the call site) and on nothing else */
const char *agx_skip_name(int code);
unsigned long long agx_skip_total(void);                /* sum of everything counted */
unsigned long agx_skip_generation(void);                /* bumps on every note: the emitter writes a line only when it moved */
size_t agx_skip_format(char *buf, size_t cap, unsigned long pid);   /* "AGXSKIP v1 pid=N a=1 b=2"; returns the length, 0 when buf is too small */
void agx_skip_reset(void);                              /* host tests only */
void agx_skip_slug(const char *why, char *out, size_t cap);          /* lower case, [a-z0-9_], at most 28 characters */
