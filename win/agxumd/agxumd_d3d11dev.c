// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_d3d11dev.c - see agxumd_d3d11dev.h */
#include <stdlib.h>
#include <string.h>
#include "agxumd_skip.h"
#include "agxumd_d3d11dev.h"
#include "agxumd_front.h"
#include "agxumd_gen1.h"
#include "agxumd_gg.h"
#include "agxumd_msaa.h"

int agx_d3d11_adapter_kind(uint32_t interface_field)
{
    return (interface_field >> 16) == 10u ? AGX_D3D11_KIND_D3D10 : AGX_D3D11_KIND_D3D11;
}

int agx_d3d11_versions(uint32_t *n, uint64_t *list)
{
    if (!n)
        return -1;
    if (!list) {
        *n = AGX_D3D11_NVERSIONS;
        return 0;
    }
    if (*n < AGX_D3D11_NVERSIONS)
        return -1;
    list[0] = AGX_D3D11_DDI_2_7;
    list[1] = AGX_D3D11_DDI_2_6;
    list[2] = AGX_D3D11_DDI_2_0;
    *n = AGX_D3D11_NVERSIONS;
    return 0;
}

int agx_d3d11_caps(uint32_t type, void *data, uint32_t size, int *known)
{
    uint32_t *u = (uint32_t *)data;
    uint32_t need = 0;

    if (known)
        *known = 1;
    if (data && size)
        memset(data, 0, size);
    switch (type) {
    case AGX_D3D11_CAPS_THREADING: case AGX_D3D11_CAPS_SHADER: case AGX_D3D11_CAPS_OPTIONS1: case AGX_D3D11_CAPS_GPUVA: case AGX_D3D11_CAPS_MARKER:
        need = 4; break;
    case AGX_D3D11_CAPS_3DPIPELINE:
        need = 4; break;
    case AGX_D3D11_CAPS_OPTIONS: case AGX_D3D11_CAPS_MIN_PRECISION: case AGX_D3D11_CAPS_MEMORY_ARCHITECTURE:
        need = 8; break;
    case AGX_D3D11_CAPS_ARCHITECTURE_INFO:
        need = 4; break;
    case AGX_D3D11_CAPS_OPTIONS2: case AGX_D3D11_CAPS_OPTIONS3:
        need = 4; break;
    default:
        if (known)
            *known = 0;
        return 0;
    }
    if (!data || size < need)
        return -1;
    if (type == AGX_D3D11_CAPS_3DPIPELINE)
        u[0] = AGX_D3D11_PIPELINE_CAPS;
    else if (type == AGX_D3D11_CAPS_ARCHITECTURE_INFO)
        u[0] = 1;                       /* TileBasedDeferredRenderer: true, and it makes D2D / DWM issue Discard */
    else if (type == AGX_D3D11_CAPS_MEMORY_ARCHITECTURE)
        u[0] = 1;                       /* UMA, CacheCoherent 0 */
    else if (type == AGX_D3D11_CAPS_SHADER)
        u[0] = AGX_D3D11_SHADER_CAPS;   /* FL 11_0 needs it (d3d11 LLOCompleteLayerConstruction, D3D11-U0FIX.md); no doubles, no ROV, no typed-UAV extra formats */
    else if (type == AGX_D3D11_CAPS_GPUVA)
        u[0] = AGX_D3D11_GPUVA_BITS;    /* 0 = "Driver set MaxGPUVirtualAddressBitsPerResource to 0" -> DRIVER_INTERNAL_ERROR */
    return 0;
}

/* GG3M: a colour render-target format within the captured MSAA envelope (0 without AGX_GG_MSAA) */
static int msaa_own(uint32_t dxgi)
{
    const agx_gen1_rtfmt *rf = agx_rt_format_real(dxgi) ? agx_gen1_rt_format(dxgi) : NULL;   /* colour render-target formats only (the MSAA depth plane is not built, but for MSDEPTH) */

    if ((agx_gg_bits() & AGX_GG_MSDEPTH) && (agx_gg_bits() & AGX_GG_MSAA) && dxgi == AGX_DXGI_D32_FLOAT)
        return 1;       /* MSDEPTH: the 4x D32_FLOAT depth plane (stretched, agx_front_depth_layout; gen1 msdepth, g4_ms4_d32).  The bit's family answer needs every R32 member (msaa_format) */
    return agx_msaa_format_bits(rf != NULL, rf ? rf->bpp : 0) != 0;
}

/* MSFIX2: d3d11.dll's cast-set rule (agxumd_msaa.h agx_msaa_cast_family): a family is MSAA only when every member it allows is; the typeless format takes the family's answer */
static int msaa_format(uint32_t dxgi)
{
    const uint8_t *fam;
    unsigned n;

    if (!agx_msaa_cast_family(dxgi, &fam, &n))
        return msaa_own(dxgi);
    for (unsigned i = 1; i < n; i++)
        if (!msaa_own(fam[i]))
            return 0;
    return 1;
}

/* CheckFormatSupport of the D3D11 DDI: agx_format_support plus, with AGX_GG_MSAA, MULTISAMPLE_RENDERTARGET | _LOAD for a typed format of an MSAA family (GG3M, MSFIX2) */
uint32_t agx_d3d11_format_support(uint32_t dxgi)
{
    const uint8_t *fam;
    unsigned n;
    int typeless = agx_msaa_cast_family(dxgi, &fam, &n) && fam[0] == dxgi;

    return (agx_format_support(dxgi) & ~(uint32_t)AGX_FSUP_DECODER_OUTPUT) | (!typeless && msaa_format(dxgi) ? AGX_FSUP_MS_RENDERTARGET | AGX_FSUP_MS_LOAD : 0u);
}

uint32_t agx_d3d11_msaa_levels(uint32_t dxgi, uint32_t samples)
{
    if (samples != 1)
        return agx_msaa_count_ok(samples) && msaa_format(dxgi) ? 1u : 0u;
    return (agx_format_support(dxgi) & (AGX_FSUP_RENDERTARGET | AGX_FSUP_SHADER_SAMPLE)) ? 1u : 0u;
}

struct agx_d3d11_dev {
    agx_d3d11_dev_config cfg;
    agx_kmt_ctx *ctx;
    uint64_t last_fence;
    uint32_t nunimpl;
    uint32_t nerrors;                /* device errors reported through the runtime's pfnSetErrorCb */
    const char *err_tag;             /* the stub that reports the next one (agx_d3d11_dev_unimpl), else NULL */
};

#define DLOG(d, ...) do { if ((d)->cfg.log) (d)->cfg.log(__VA_ARGS__); } while (0)

agx_d3d11_dev *agx_d3d11_dev_create(const agx_d3d11_dev_config *cfg, uint32_t runtime_version)
{
    agx_d3d11_dev *d;

    if (!cfg || !cfg->kmt)
        return NULL;
    d = (agx_d3d11_dev *)calloc(1, sizeof *d);
    if (!d)
        return NULL;
    d->cfg = *cfg;
    DLOG(d, "d3d11 native: CreateDevice interface 0x%08x version 0x%08x flags 0x%08x", (unsigned)cfg->interface_version, (unsigned)runtime_version, (unsigned)cfg->create_flags);
    /* one 3D context per device (D3D11-UMD.md 1 reason 4): the immediate context's submissions all go through it */
    if (agx_kmt_ctx_create(cfg->kmt, NULL, AGX_UMD_USC_EXEC_BASE, &d->ctx) != AGX_KMT_OK) {
        DLOG(d, "d3d11 native: CreateDevice: the 3D context could not be made");
        free(d);
        return NULL;
    }
    return d;
}

void agx_d3d11_dev_destroy(agx_d3d11_dev *d)
{
    if (!d)
        return;
    if (d->nunimpl)
        DLOG(d, "d3d11 native: device destroyed; %u distinct unimplemented entries were called", (unsigned)d->nunimpl);
    if (d->ctx)
        agx_kmt_ctx_destroy(d->cfg.kmt, d->ctx);
    if (d->cfg.own_kmt)
        agx_kmt_close(d->cfg.kmt);
    free(d);
}

agx_kmt *agx_d3d11_dev_kmt(agx_d3d11_dev *d) { return d ? d->cfg.kmt : NULL; }
agx_kmt_ctx *agx_d3d11_dev_ctx(agx_d3d11_dev *d) { return d ? d->ctx : NULL; }
uint32_t agx_d3d11_dev_unimpl_count(const agx_d3d11_dev *d) { return d ? d->nunimpl : 0; }

/* D3D11-SUBMIT-PRESENT.md: every error is logged (the first 32 of a device, then every 256th) with the stub that set it.  d3d11.dll removes the device for any code the DDI in progress does not
 * permit (UMSetError_: "Removing device due to bad UMD error" -> DXGI_ERROR_DRIVER_INTERNAL_ERROR), and a stub's own "not implemented" line is logged once per process only, so a removal in a
 * later device of the same process (DWM recreates its device) was silent in agx-int-150 */
void agx_d3d11_dev_error(agx_d3d11_dev *d, int32_t hr)
{
    if (!d)
        return;
    d->nerrors++;
    agx_skip_note(AGX_SK_DEVICE_ERROR);
    if (d->nerrors <= 32 || d->nerrors % 256 == 0)
        DLOG(d, "d3d11 device error 0x%08x reported to the runtime (#%u of this device%s%s): d3d11.dll removes the device unless the DDI in progress permits this code", (unsigned)hr,
             (unsigned)d->nerrors, d->err_tag ? ", from " : "", d->err_tag ? d->err_tag : "");
    if (d->cfg.on_error)
        d->cfg.on_error(d->cfg.error_user, hr);
}

uint32_t agx_d3d11_dev_error_count(const agx_d3d11_dev *d) { return d ? d->nerrors : 0; }

void agx_d3d11_dev_unimpl(agx_d3d11_dev *d, const char *name, int *once, int mode)
{
    if (once && !*once) {
        *once = 1;
        if (d && mode == AGX_D3D11_STUB_NOOP)
            DLOG(d, "%s: accepted as a no-op (a stage / feature we do not support; the runtime's default state)", name);
        else if (d) {
            d->nunimpl++;
            DLOG(d, "%s: not implemented (d3d11 native U0)%s", name,
                 mode == AGX_D3D11_STUB_OOM ? ": create refused, device error E_OUTOFMEMORY set" : (mode == AGX_D3D11_STUB_NOTIMPL ? ": device error E_NOTIMPL set" : ""));
        }
    }
    if (d)
        d->err_tag = name;
    if (mode == AGX_D3D11_STUB_NOTIMPL)
        agx_d3d11_dev_error(d, (int32_t)0x80004001);   /* E_NOTIMPL */
    else if (mode == AGX_D3D11_STUB_OOM)
        agx_d3d11_dev_error(d, (int32_t)0x8007000E);   /* E_OUTOFMEMORY: the runtime hands it to the application, the device stays alive */
    if (d)
        d->err_tag = NULL;
}

int agx_d3d11_dev_submit(agx_d3d11_dev *d, const agx_kmt_submit_args *args)
{
    uint64_t f = 0;
    int rc;

    if (!d || !args)
        return AGX_KMT_E_ARG;
    rc = agx_kmt_submit(d->cfg.kmt, d->ctx, args, &f);
    if (rc == AGX_KMT_OK)
        d->last_fence = f;
    return rc;
}

uint64_t agx_d3d11_dev_fence_mark(const agx_d3d11_dev *d) { return d ? d->last_fence : 0; }

void agx_d3d11_dev_set_fence_mark(agx_d3d11_dev *d, uint64_t mark)
{
    if (d && mark > d->last_fence)
        d->last_fence = mark;
}

int agx_d3d11_dev_fence_done(agx_d3d11_dev *d, uint64_t mark)
{
    return !d || mark == 0 || agx_kmt_completed_fence(d->cfg.kmt) >= mark;
}

int agx_d3d11_dev_flush(agx_d3d11_dev *d)
{
    (void)d;
    return 1;
}

int agx_d3d11_dev_wait(agx_d3d11_dev *d, uint64_t mark)
{
    if (!d || mark == 0 || agx_d3d11_dev_fence_done(d, mark))
        return 0;
    return agx_kmt_wait_fence(d->cfg.kmt, mark);
}

int agx_d3d11_query_supported(uint32_t type)
{
    return type <= 15u;                                      /* GG1: every D3D11 query type is created (D3D11_QUERY_EVENT .. SO_OVERFLOW_PREDICATE_STREAM3) */
}

int agx_d3d11_query_inert(uint32_t type)
{
    if (agx_d3d11_query_is_pstats(type))
        return 0;                                            /* GG4SPEC Q.3: counted on the CPU */
    if (agx_d3d11_so_query_stream(type, NULL) >= 0)
        return 0;                                            /* GG6SPEC 4.3: SO statistics / overflow counted on the CPU */
    return !(type == AGX_D3D11_Q_EVENT || type == AGX_D3D11_Q_OCCLUSION || type == AGX_D3D11_Q_TIMESTAMP || type == AGX_D3D11_Q_TIMESTAMPDISJOINT || type == AGX_D3D11_Q_OCCLUSIONPREDICATE);
}

int agx_d3d11_query_is_pstats(uint32_t type)
{
    if (type == AGX_D3D11_Q_PIPELINESTATS11)
        return 1;
    return type == AGX_D3D11_Q_PIPELINESTATS;
}

int agx_d3d11_so_query_stream(uint32_t type, int *pred)
{
    int p = type == 7u || (type >= 13u && type <= 16u), s = type == 6u ? 0 : type == 7u ? 4 : type >= 9u && type <= 12u ? (int)type - 9 : type >= 13u && type <= 16u ? (int)type - 13 : -1;

    if (pred)
        *pred = s >= 0 && p;
    return s;
}

uint32_t agx_d3d11_query_data_size(uint32_t type)
{
    int pred = 0;

    if (type == AGX_D3D11_Q_PIPELINESTATS11)
        return 88u;                                          /* D3D11_QUERY_DATA_PIPELINE_STATISTICS: 11 x UINT64 */
    if (agx_d3d11_so_query_stream(type, &pred) >= 0)
        return pred ? 4u : 16u;                              /* GG6FIX: the DDI numbering: BOOL / D3D11_QUERY_DATA_SO_STATISTICS */
    switch (type) {
    case AGX_D3D11_Q_EVENT: case AGX_D3D11_Q_OCCLUSIONPREDICATE: return 4;
    case AGX_D3D11_Q_OCCLUSION: case AGX_D3D11_Q_TIMESTAMP: return 8;
    case AGX_D3D11_Q_TIMESTAMPDISJOINT: return 16;
    case AGX_D3D11_Q_PIPELINESTATS: return 88;               /* D3D11_QUERY_DATA_PIPELINE_STATISTICS: 11 x UINT64 */
    case 6: case 8: case 10: case 12: case 14: return 16;    /* D3D11_QUERY_DATA_SO_STATISTICS: 2 x UINT64 */
    case 7: case 9: case 11: case 13: case 15: return 4;     /* the overflow predicates: BOOL */
    default: return 8;                                       /* a type the API does not define: zeros, no error */
    }
}

void agx_d3d11_query_init(agx_d3d11_query *q, uint32_t type)
{
    memset(q, 0, sizeof *q);
    q->type = type;
}

void agx_d3d11_query_begin(agx_d3d11_dev *d, agx_d3d11_query *q)
{
    (void)d;
    q->ended = 0;
}

void agx_d3d11_query_end(agx_d3d11_dev *d, agx_d3d11_query *q)
{
    q->mark = agx_d3d11_dev_fence_mark(d);
    q->ticks = agx_query_now_ticks();
    q->ended = 1;
}

int agx_d3d11_query_get(agx_d3d11_dev *d, agx_d3d11_query *q, void *data, uint32_t size)
{
    uint32_t need = agx_d3d11_query_data_size(q->type);

    if (!q->ended || !need)
        return -1;
    if (data && size < need) {
        if (!agx_d3d11_query_inert(q->type))
            return -1;
        need = size;                                         /* an inert query writes zeros into what fits */
    }
    if (!agx_d3d11_dev_fence_done(d, q->mark))
        return 1;
    if (!data)
        return 0;
    memset(data, 0, need);
    switch (q->type) {
    case AGX_D3D11_Q_EVENT: case AGX_D3D11_Q_OCCLUSIONPREDICATE: { uint32_t t = 1; memcpy(data, &t, 4); break; }
    case AGX_D3D11_Q_OCCLUSION: { uint64_t v = 1; memcpy(data, &v, 8); break; }
    case AGX_D3D11_Q_TIMESTAMP: memcpy(data, &q->ticks, 8); break;
    case AGX_D3D11_Q_TIMESTAMPDISJOINT: { uint64_t f = agx_query_ticks_per_sec(); memcpy(data, &f, 8); break; }   /* Frequency, Disjoint = FALSE */
    default: break;
    }
    return 0;
}
