// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_d3d11dev.h - the portable half of the native D3D11 UMD (D3D11-UMD.md U0): interface dispatch, supported versions, GetCaps answers, the device object (one kernel device, one 3D context,
 * the context fence, event / timestamp queries) and the "unimplemented entry" log-once + device-error rule.  No Windows header: host-tested (tests/agxumd_host/test_d3d11native.c); the DDI wrappers
 * that map D3D10DDI / DXGI DDI types onto it are agxumd_ddi_d3d11.c. */
#ifndef AGXUMD_D3D11DEV_H
#define AGXUMD_D3D11DEV_H

#include <stdint.h>
#include <stddef.h>
#include "agxumd_kmt.h"
#include "agxumd_ddi11_policy.h"
#include "agxumd_d3d11.h"

/* ---- OpenAdapter10_2 dispatch ---- */
#define AGX_D3D11_KIND_D3D10 10   /* the d3d10 / d3d10_1 runtimes: the FL 10_1 probe adapter (agxumd_d3d10probe.c), unchanged */
#define AGX_D3D11_KIND_D3D11 11   /* d3d11.dll: the real adapter */
/* the interface field of D3D10DDIARG_OPENADAPTER: (major << 16) | minor.  Major 10 = the probe adapter; 11 and anything unknown (0, a future major) = the real adapter (the first host log shows what d3d11 passes) */
int agx_d3d11_adapter_kind(uint32_t interface_field);

/* ---- versions: D3DWDDM2_7_DDI_SUPPORTED, D3DWDDM2_6_DDI_SUPPORTED, D3DWDDM2_0_DDI_SUPPORTED (the wrapper asserts the values against d3d10umddi.h) ---- */
#define AGX_D3D11_DDI_2_7 ((((uint64_t)((11u << 16) | 40u)) << 32) | ((uint64_t)1u << 16))
#define AGX_D3D11_DDI_2_6 ((((uint64_t)((11u << 16) | 39u)) << 32) | ((uint64_t)4u << 16))
#define AGX_D3D11_DDI_2_0 ((((uint64_t)((11u << 16) | 32u)) << 32) | ((uint64_t)9u << 16))
#define AGX_D3D11_IFACE_2_7 ((11u << 16) | 40u)
#define AGX_D3D11_IFACE_2_6 ((11u << 16) | 39u)
#define AGX_D3D11_IFACE_2_0 ((11u << 16) | 32u)
#define AGX_D3D11_NVERSIONS 3u
/* *n in = room (list NULL asks for the count), out = entries; 0, or -1 when the room is too small */
int agx_d3d11_versions(uint32_t *n, uint64_t *list);

/* ---- GetCaps (D3D10_2DDICAPS_TYPE values) ----
 * Zero-fills data, then answers the types of D3D11-UMD.md 2.1:
 *   130 3DPIPELINESUPPORT 10_0 | 10_1 | 11_0 (0x7); 132 ARCHITECTURE_INFO TBDR 1; 145 MEMORY_ARCHITECTURE UMA 1, CacheCoherent 0 (as the D3D12 adapter);
 *   128 THREADING 0 (no concurrent creates, no command lists), 129 SHADER COMPUTE_PLUS_RAW_AND_STRUCTURED_BUFFERS_IN_SHADER_4_X (0x2: d3d11 LLOCompleteLayerConstruction throws
 *   DXGI_ERROR_DRIVER_INTERNAL_ERROR "Driver doesn't support compute on FL11" without it, D3D11-U0FIX.md), 153 GPUVA_CAPS MaxGPUVirtualAddressBitsPerResource 36 (0 is the same error after
 *   CreateDevice; 36 = the D3D12 adapter's answer), 131 OPTIONS 0, 134 MIN_PRECISION 0, 136 OPTIONS1 (tiled tier 0), 143 / 152 OPTIONS2 / 3 0, 137 MARKER 0, 149 / 154 / 156 layouts 0, 155 SHADERCACHE 0.
 * Returns 0 answered, -1 data too small for a type with a fixed size.  *known = 0 for a type this table does not list (zero-filled, answered 0 as the probe adapter does). */
#define AGX_D3D11_CAPS_THREADING 128u
#define AGX_D3D11_CAPS_SHADER 129u
#define AGX_D3D11_CAPS_3DPIPELINE 130u
#define AGX_D3D11_CAPS_OPTIONS 131u
#define AGX_D3D11_CAPS_ARCHITECTURE_INFO 132u
#define AGX_D3D11_CAPS_MIN_PRECISION 134u
#define AGX_D3D11_CAPS_OPTIONS1 136u
#define AGX_D3D11_CAPS_MARKER 137u
#define AGX_D3D11_CAPS_OPTIONS2 143u
#define AGX_D3D11_CAPS_MEMORY_ARCHITECTURE 145u
#define AGX_D3D11_CAPS_OPTIONS3 152u
#define AGX_D3D11_CAPS_GPUVA 153u
#define AGX_D3D11_SHADER_CAPS 0x2u     /* D3D11DDICAPS_SHADER_COMPUTE_PLUS_RAW_AND_STRUCTURED_BUFFERS_IN_SHADER_4_X: required by d3d11 at FL >= 11_0 */
#define AGX_D3D11_GPUVA_BITS 36u      /* D3DWDDM2_0DDI_GPUVA_CAPS_DATA.MaxGPUVirtualAddressBitsPerResource, as the D3D12 adapter (agxumd_adapter.c) */
#define AGX_D3D11_PIPELINE_CAPS 0x7u    /* levels 10_0, 10_1, 11_0 contiguous from bit 0 (D3D11-PATH D.4) */
int agx_d3d11_caps(uint32_t type, void *data, uint32_t size, int *known);

/* ---- CheckMultisampleQualityLevels: 1 level at count 1 for a format with a render target or sample capability, 0 above (no MSAA until phase 2) ---- */
uint32_t agx_d3d11_msaa_levels(uint32_t dxgi, uint32_t samples);   /* GG3M / MSFIX2: with AGX_GG_MSAA 1 level at 2 / 4 / 8 for a format of an MSAA family (agx_msaa_cast_family: every member a colour target within 8 bytes per sample), else 0 above 1 */
uint32_t agx_d3d11_format_support(uint32_t dxgi);   /* agx_format_support + the multisample bits (AGX_GG_MSAA) */

/* ---- the device ---- */
typedef struct agx_d3d11_dev agx_d3d11_dev;
/* the runtime's error channel (pfnSetErrorCb(hRTCoreLayer, hr)); NULL in a test that does not look */
typedef void (*agx_d3d11_error_fn)(void *user, int32_t hr);
typedef void (*agx_d3d11_log_fn)(const char *fmt, ...);
typedef struct agx_d3d11_dev_config {
    agx_kmt *kmt;                    /* the device's kernel interface (owned by the device from here: closed by agx_d3d11_dev_destroy when own_kmt) */
    int own_kmt;
    agx_d3d11_error_fn on_error; void *error_user;
    agx_d3d11_log_fn log;            /* the same printf-style line logger the UMD uses (NULL: no logging) */
    uint32_t interface_version, create_flags;
} agx_d3d11_dev_config;
/* Creates the device and its one 3D context.  NULL on out of memory / context failure.  Logs "d3d11 native: CreateDevice interface 0x... version 0x...". */
agx_d3d11_dev *agx_d3d11_dev_create(const agx_d3d11_dev_config *cfg, uint32_t runtime_version);
void agx_d3d11_dev_destroy(agx_d3d11_dev *d);
agx_kmt *agx_d3d11_dev_kmt(agx_d3d11_dev *d);
agx_kmt_ctx *agx_d3d11_dev_ctx(agx_d3d11_dev *d);
/* an entry the table has no implementation for: logs "d3d11.<name>" once per `once` flag and acts by mode (AGX_D3D11_STUB_*, agxumd_ddi11_policy.h): LOG nothing more, NOTIMPL the device error E_NOTIMPL,
 * OOM the device error E_OUTOFMEMORY (a failed create; the runtime does not remove the device for it), NOOP accepted (logged once, not counted as unimplemented); never anything else.  d may be NULL. */
void agx_d3d11_dev_unimpl(agx_d3d11_dev *d, const char *name, int *once, int mode);
/* reports hr through the runtime's error channel and logs it ("d3d11 device error 0x... reported to the runtime (#n ...)", the first 32 per device, then every 256th) */
void agx_d3d11_dev_error(agx_d3d11_dev *d, int32_t hr);
uint32_t agx_d3d11_dev_error_count(const agx_d3d11_dev *d);
uint32_t agx_d3d11_dev_unimpl_count(const agx_d3d11_dev *d);

/* ---- context fence ---- */
/* submits one job on the device's context (the closing step of a recorded list: U1 calls it from Flush); records its fence */
int agx_d3d11_dev_submit(agx_d3d11_dev *d, const agx_kmt_submit_args *args);
/* the fence of the newest submission (0 = none yet) and whether it has completed */
uint64_t agx_d3d11_dev_fence_mark(const agx_d3d11_dev *d);
/* D3D11-UMD-NOTES N2.3 step 2: the flush records the fence of the list it executed (agx_front_execute submits through the front, not through agx_d3d11_dev_submit); only ever raises the mark */
void agx_d3d11_dev_set_fence_mark(agx_d3d11_dev *d, uint64_t mark);
int agx_d3d11_dev_fence_done(agx_d3d11_dev *d, uint64_t mark);
/* pfnFlush: nothing recorded in U0 (no immediate-context list yet), so nothing is submitted; returns 1 (the flush succeeded) */
int agx_d3d11_dev_flush(agx_d3d11_dev *d);
int agx_d3d11_dev_wait(agx_d3d11_dev *d, uint64_t mark);

/* ---- queries (D3D10DDI_QUERY values): EVENT = the context fence has passed the mark of QueryEnd; TIMESTAMP = the clock at QueryEnd; TIMESTAMPDISJOINT = the clock frequency, never disjoint; OCCLUSION / PREDICATE = 1 (as the D3D12 path) ---- */
#define AGX_D3D11_Q_EVENT 0u
#define AGX_D3D11_Q_OCCLUSION 1u
#define AGX_D3D11_Q_TIMESTAMP 2u
#define AGX_D3D11_Q_TIMESTAMPDISJOINT 3u
#define AGX_D3D11_Q_PIPELINESTATS 4u
#define AGX_D3D11_Q_OCCLUSIONPREDICATE 5u
#define AGX_D3D11_Q_PIPELINESTATS11 8u   /* QUERYSTAT: D3D11DDI_QUERY_PIPELINESTATS, the one D3D11_QUERY_PIPELINE_STATISTICS maps to (the D3D10 number 4 is the 8-field one) */
/* GG1 (GLOBALGEN 4.6): every type 0..15 is created.  PIPELINESTATS (88 bytes: 11 UINT64), the stream-output statistics (6, 8, 10, 12, 14: 16 bytes) and the stream-output overflow predicates (7, 9, 11, 13, 15: 4 bytes)
 * have no counter on the G17 render path yet: they are inert (S_OK, zeros, predicates FALSE).  Never E_NOTIMPL. */
typedef struct agx_d3d11_query {
    uint32_t type; uint32_t ended; uint64_t mark; uint64_t ticks;
    uint32_t list_id;      /* N2.5: the immediate-context list the query ends in (agx_d11_query_end, agxumd_d11ctx.c); 0 = ended over nothing open, done at once */
    uint32_t stamp_open;   /* TIMESTAMP: a stamp op of list_id points at `ticks` (the core fills it at execute), so DestroyQuery flushes first */
    uint64_t stats[11];    /* GG4SPEC Q.3 (AGX_GG_OCCL): PIPELINESTATS counted on the CPU at record time (D3D11_QUERY_DATA_PIPELINE_STATISTICS order: IAVertices, IAPrimitives, VS, GS, GSPrimitives, C, CPrimitives, PS, HS, DS, CS) */
    uint32_t occl_slot1;   /* G7IMPLA2 (QUERYSTAT, G7DECA 6): the slot (+ 1) of the context's visibility buffer this occlusion query counts into (8 bytes per slot, Begin gives the next free one); 0 = none (CPU estimate) */
} agx_d3d11_query;
int agx_d3d11_query_supported(uint32_t type);
/* 1 for the types that answer zeros (and accept a smaller output buffer than the nominal size: only what fits is zeroed) */
int agx_d3d11_query_inert(uint32_t type);                  /* 1 for the types above */
/* GG6FIX: a stream-output query type of the DDI (D3D10DDI_QUERY): the stream 0..3, 4 = any stream (7), -1 = not an SO query; *pred = 1 for an overflow predicate */
int agx_d3d11_so_query_stream(uint32_t type, int *pred);
int agx_d3d11_query_is_pstats(uint32_t type);   /* QUERYSTAT: 1 = a pipeline-statistics query we count (type 4 with OCCL, type 8 with QUERYSTAT) */
uint32_t agx_d3d11_query_data_size(uint32_t type);             /* the bytes GetData writes (BOOL 4 / UINT64 8 / disjoint 16 / occlusion 8), 0 unknown */
void agx_d3d11_query_init(agx_d3d11_query *q, uint32_t type);
void agx_d3d11_query_begin(agx_d3d11_dev *d, agx_d3d11_query *q);
void agx_d3d11_query_end(agx_d3d11_dev *d, agx_d3d11_query *q);
/* GetData: 0 = data written (size bytes), 1 = still drawing (DXGI_DDI_ERR_WASSTILLDRAWING for the runtime), -1 = bad size / not ended */
int agx_d3d11_query_get(agx_d3d11_dev *d, agx_d3d11_query *q, void *data, uint32_t size);

#endif
