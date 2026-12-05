// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_ddi_queue.c - command queue (one GPU context each), command pool / recorder / list objects, fence
 * operations, ExecuteCommandLists, extended-feature table. */
#include <stdlib.h>
#include <string.h>
#include "agxumd_ddi.h"
#include "agxumd_ddi_gen.h"
#include "agxumd_lat3.h"

extern D3D12DDI_HRTTABLE g_agx_rt_tables[];
extern int g_agx_rt_table_valid[];
extern const int g_agx_rt_table_count;

agx_cmdlist *agx_list_from_handle(D3D12DDI_HCOMMANDLIST h)
{
    agx_cmdlist *l = (agx_cmdlist *)h.pDrvPrivate;

    return (l && l->magic == AGX_MAGIC_LIST) ? l : NULL;
}

/* ---------------- command queue ---------------- */

SIZE_T APIENTRY agx_device_pfnCalcPrivateCommandQueueSize(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_CREATECOMMANDQUEUE_0050 *a)
{
    (void)h;
    (void)a;
    return sizeof(agx_queue);
}

HRESULT APIENTRY agx_device_pfnCreateCommandQueue(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_CREATECOMMANDQUEUE_0050 *a,
                                                  D3D12DDI_HCOMMANDQUEUE o, D3D12DDI_HRTCOMMANDQUEUE rt)
{
    agx_device *d = agx_device_from_handle(h);
    agx_queue *q = (agx_queue *)o.pDrvPrivate;

    if (!d || !a || !q)
        return E_INVALIDARG;
    /* a DIRECT queue is 3D | COMPUTE | COPY (0x7); the 3D engine runs all of it (compute and copy work are refused when the list executes).
     * VIDEO.md step 2: a VIDEO_DECODE or VIDEO_PROCESS queue is a context on the 3D node too; its lists hold no GPU work (no decoder, the processor runs on the CPU), the runtime's fences
     * are signalled on that context as on any other */
    const int video = agx_video_queue_flags(a->QueueFlags);

    if (video) {
        agx_log("CreateCommandQueue: video %s queue (flags 0x%x) as a context on the 3D node", video == 1 ? "decode" : "process", (UINT)a->QueueFlags);
    } else if (!(a->QueueFlags & D3D12DDI_COMMAND_QUEUE_FLAG_3D) || (a->QueueFlags & ~(UINT)(D3D12DDI_COMMAND_QUEUE_FLAG_3D | D3D12DDI_COMMAND_QUEUE_FLAG_COMPUTE | D3D12DDI_COMMAND_QUEUE_FLAG_COPY))) {
        agx_log("CreateCommandQueue: only a queue with the 3D engine exists (flags 0x%x)", (UINT)a->QueueFlags);
        return E_NOTIMPL;                    /* OPEN(copy and compute queues: compute node later) */
    }
    memset(q, 0, sizeof *q);
    q->dev = d;
    q->rt = rt;
    q->flags = a->QueueFlags;
    if (video == 1) {                        /* AVD-WDDM.md B2: node 1 when VideoDecode is on and the KMD reports it, else node 0 as in VIDEO.md step 2 */
        if (agx_video_queue_open(d, q) != S_OK)
            return E_FAIL;
        q->magic = AGX_MAGIC_QUEUE;
        return S_OK;
    }
    if (agx_kmt_ctx_create(d->kmt, rt.handle, AGX_UMD_USC_EXEC_BASE, &q->ctx) != AGX_KMT_OK)
        return E_FAIL;
    q->magic = AGX_MAGIC_QUEUE;
    return S_OK;
}

VOID APIENTRY agx_device_pfnDestroyCommandQueue(D3D12DDI_HDEVICE h, D3D12DDI_HCOMMANDQUEUE o)
{
    agx_device *d = agx_device_from_handle(h);
    agx_queue *q = (agx_queue *)o.pDrvPrivate;

    if (!q || q->magic != AGX_MAGIC_QUEUE)
        return;
    if (d)
        agx_video_queue_close(d, q);         /* B2: the node-1 job buffers (nothing for other queues) */
    if (d && q->ctx)
        agx_kmt_ctx_destroy(d->kmt, q->ctx);
    q->ctx = NULL;
    q->magic = 0;
}

/* Fence signal / wait on the queue DDI exist only for linked multi-adapter (the sample says the same):
 * the runtime signals its monitored fences itself after our submission. Nothing to do on one adapter. */
void APIENTRY agx_queue_pfnSignalFence(D3D12DDI_HCOMMANDQUEUE q, D3D12DDIARG_FENCE_OPERATION *op)
{
    (void)q;
    (void)op;
}

void APIENTRY agx_queue_pfnWaitForFence(D3D12DDI_HCOMMANDQUEUE q, D3D12DDIARG_FENCE_OPERATION *op)
{
    (void)q;
    (void)op;
}

VOID APIENTRY agx_queue_pfnExecuteCommandLists(D3D12DDI_HCOMMANDQUEUE hq, UINT Count, CONST D3D12DDI_HCOMMANDLIST *pLists)
{
    agx_queue *q = (agx_queue *)hq.pDrvPrivate;
    agx_flist *lists[16];
    UINT i, n = 0;
    uint64_t fence = 0;
    uint32_t dropped;

    if (!q || q->magic != AGX_MAGIC_QUEUE || !pLists)
        return;
    if (!g_agx_lat3.emit)
        g_agx_lat3.emit = agx_lat3_line;       /* PERF.md section 7: LAT3 lines to their own file (agxumd_log.c) */
    agx_lat3_enter();
    agx_log_flush();                           /* INTEGRATION.md 028: the lines of the frame before reach the file before a submission can hang */
    for (i = 0; i < Count; i++) {
        agx_cmdlist *l = agx_list_from_handle(pLists[i]);

        if (!l)
            continue;
        if (n == 16) {                         /* flush a full batch; the lists keep their order */
            dropped = agx_front_execute(q->dev->front, q->ctx, lists, n, &fence);
            if (dropped)
                InterlockedExchangeAdd(&q->dev->dropped_submits, (LONG)dropped);
            n = 0;
        }
        lists[n++] = &l->fl;
    }
    if (n == 0) {
        agx_log_flush();
        agx_lat3_exit(agx_front_log_cb, NULL);
        return;
    }
    dropped = agx_front_execute(q->dev->front, q->ctx, lists, n, &fence);
    if (dropped)
        InterlockedExchangeAdd(&q->dev->dropped_submits, (LONG)dropped);
    if (fence)
        q->submitted = fence;
    agx_log_flush();                           /* one write per frame */
    agx_lat3_exit(agx_front_log_cb, NULL);
}

/* ---------------- command pool (= allocator), recorder, list ---------------- */

SIZE_T APIENTRY agx_device_pfnCalcPrivateCommandPoolSize(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_CREATE_COMMAND_POOL_0040 *a)
{
    (void)h;
    (void)a;
    return sizeof(agx_pool);
}

HRESULT APIENTRY agx_device_pfnCreateCommandPool(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_CREATE_COMMAND_POOL_0040 *a, D3D12DDI_HCOMMANDPOOL_0040 o)
{
    agx_device *d = agx_device_from_handle(h);
    agx_pool *p = (agx_pool *)o.pDrvPrivate;

    (void)a;
    if (!d || !p)
        return E_INVALIDARG;
    p->magic = AGX_MAGIC_POOL;
    p->dev = d;
    return S_OK;
}

VOID APIENTRY agx_device_pfnDestroyCommandPool(D3D12DDI_HDEVICE h, D3D12DDI_HCOMMANDPOOL_0040 o)
{
    agx_pool *p = (agx_pool *)o.pDrvPrivate;

    (void)h;
    if (p)
        p->magic = 0;
}

VOID APIENTRY agx_device_pfnResetCommandPool(D3D12DDI_HDEVICE h, D3D12DDI_HCOMMANDPOOL_0040 o)
{
    (void)h;
    (void)o;                                 /* the IR lives in the list, not in the pool: nothing to recycle */
}

SIZE_T APIENTRY agx_device_pfnCalcPrivateCommandRecorderSize(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_CREATE_COMMAND_RECORDER_0040 *a)
{
    (void)h;
    (void)a;
    return sizeof(agx_recorder);
}

HRESULT APIENTRY agx_device_pfnCreateCommandRecorder(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_CREATE_COMMAND_RECORDER_0040 *a, D3D12DDI_HCOMMANDRECORDER_0040 o)
{
    agx_device *d = agx_device_from_handle(h);
    agx_recorder *r = (agx_recorder *)o.pDrvPrivate;

    (void)a;
    if (!d || !r)
        return E_INVALIDARG;
    r->magic = AGX_MAGIC_RECORDER;
    r->dev = d;
    r->target = NULL;
    return S_OK;
}

VOID APIENTRY agx_device_pfnDestroyCommandRecorder(D3D12DDI_HDEVICE h, D3D12DDI_HCOMMANDRECORDER_0040 o)
{
    agx_recorder *r = (agx_recorder *)o.pDrvPrivate;

    (void)h;
    if (r)
        r->magic = 0;
}

VOID APIENTRY agx_device_pfnCommandRecorderSetCommandPoolAsTarget(D3D12DDI_HDEVICE h, D3D12DDI_HCOMMANDRECORDER_0040 hr, D3D12DDI_HCOMMANDPOOL_0040 hp)
{
    agx_recorder *r = (agx_recorder *)hr.pDrvPrivate;
    agx_pool *p = (agx_pool *)hp.pDrvPrivate;

    (void)h;
    if (r && r->magic == AGX_MAGIC_RECORDER)
        r->target = (p && p->magic == AGX_MAGIC_POOL) ? p : NULL;
}

SIZE_T APIENTRY agx_device_pfnCalcPrivateCommandListSize(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_CREATE_COMMAND_LIST_0040 *a)
{
    (void)h;
    (void)a;
    return sizeof(agx_cmdlist);
}

HRESULT APIENTRY agx_device_pfnCreateCommandList(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_CREATE_COMMAND_LIST_0040 *a,
                                                 D3D12DDI_HCOMMANDLIST o, D3D12DDI_HRTCOMMANDLIST rt)
{
    agx_device *d = agx_device_from_handle(h);
    agx_cmdlist *l = (agx_cmdlist *)o.pDrvPrivate;
    int idx = -1, i;

    if (!d || !a || !l)
        return E_INVALIDARG;
    if (a->Type == D3D12DDI_COMMAND_LIST_TYPE_DIRECT && agx_video_queue_flags(a->QueueFlags))
        return agx_video_create_list(d, a, l, rt);       /* VIDEO.md step 2 (agxumd_ddi_video.c) */
    if (a->Type == D3D12DDI_COMMAND_LIST_TYPE_BUNDLE && agx_video_queue_flags(a->QueueFlags)) {
        agx_log("CreateCommandList: a bundle on a video queue (flags 0x%x) is not served", (UINT)a->QueueFlags);
        return E_NOTIMPL;
    }
    if ((a->Type != D3D12DDI_COMMAND_LIST_TYPE_DIRECT && a->Type != D3D12DDI_COMMAND_LIST_TYPE_BUNDLE) ||
        (a->Type == D3D12DDI_COMMAND_LIST_TYPE_DIRECT && !(a->QueueFlags & D3D12DDI_COMMAND_QUEUE_FLAG_3D))) {   /* INTEGRATION.md 102: bundles record calls, replayed by ExecuteBundle */
        agx_log("CreateCommandList: only direct lists on the 3D queue (type %d, flags 0x%x)", (int)a->Type, (UINT)a->QueueFlags);
        return E_NOTIMPL;                    /* OPEN(bundles, compute and copy lists) */
    }
    memset(l, 0, sizeof *l);
    l->dev = d;
    l->rt = rt;
    l->type = a->Type;
    l->bundle = a->Type == D3D12DDI_COMMAND_LIST_TYPE_BUNDLE;
    agx_flist_init(&l->fl, d->front, agx_list_error_cb, l);

    /* The runtime handed one table handle per FillDDITable(COMMAND_LIST_3D, tableNum) call. The compute sample
     * selects index 1 for render lists and index 0 for compute lists; we have only the render flavour and use
     * the same rule. OPEN(meaning of tableNum is taken from that sample, not from documentation). */
    if (g_agx_rt_table_valid[1])
        idx = 1;
    for (i = 0; idx < 0 && i < g_agx_rt_table_count; i++)
        if (g_agx_rt_table_valid[i])
            idx = i;
    if (idx < 0 || !d->um->pfnSetCommandListDDITableCb) {
        agx_flist_free(&l->fl);
        return E_FAIL;
    }
    d->um->pfnSetCommandListDDITableCb(rt, g_agx_rt_tables[idx]);
    l->magic = AGX_MAGIC_LIST;
    return S_OK;
}

VOID APIENTRY agx_device_pfnDestroyCommandList(D3D12DDI_HDEVICE h, D3D12DDI_HCOMMANDLIST o)
{
    agx_cmdlist *l = agx_list_from_handle(o);

    (void)h;
    if (!l)
        return;
    agx_flist_free(&l->fl);
    agx_bundle_free(l);                              /* INTEGRATION.md 102 */
    free(l->vops);                                   /* VIDEO.md step 2: the recorded ProcessFrames of a video-process list */
    l->vops = NULL;
    agx_video_list_free(l);                          /* AVD-WDDM.md B2: the recorded DecodeFrame calls */
    l->magic = 0;
}

/* ---------------- extended features: VIDEO (VIDEO.md step 2, agxumd_ddi_video.c), unless the switch Video is 0 ---------------- */

HRESULT APIENTRY agx_extfeat_pfnGetSupportedExtendedFeatures(D3D12DDI_HDEVICE h, UINT32 *puFeatures, D3D12DDI_FEATURE_0020 *pFeatures)
{
    const UINT32 n = agx_video_enabled() ? 1u : 0u;

    (void)h;
    if (!puFeatures)
        return E_INVALIDARG;
    if (pFeatures && *puFeatures < n)
        return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    if (pFeatures && n)
        pFeatures[0] = D3D12DDI_FEATURE_0020_VIDEO;
    *puFeatures = n;
    return S_OK;
}

HRESULT APIENTRY agx_extfeat_pfnGetSupportedExtendedFeatureVersions(D3D12DDI_HDEVICE h, D3D12DDI_FEATURE_0020 f, UINT32 *puVersions, UINT32 *pVersions)
{
    const UINT32 n = (f == D3D12DDI_FEATURE_0020_VIDEO && agx_video_enabled()) ? 1u : 0u;

    (void)h;
    if (!puVersions)
        return E_INVALIDARG;
    if (pVersions && *puVersions < n)
        return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    if (pVersions && n)
        pVersions[0] = AGX_VID_FEATURE_VERSION;
    *puVersions = n;
    agx_log("extended features: versions of feature %d asked: %u reported (video version %u)", (int)f, (unsigned)n, AGX_VID_FEATURE_VERSION);
    return S_OK;
}

HRESULT APIENTRY agx_extfeat_pfnSetExtendedFeatureCallbacks(D3D12DDI_HDEVICE h, D3D12DDI_TABLE_TYPE t, const void *tbl, SIZE_T size)
{
    (void)h;
    (void)t;
    (void)tbl;
    (void)size;
    return S_OK;                             /* no extended feature is enabled, so no callbacks are needed */
}
