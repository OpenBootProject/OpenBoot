// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_vdec11.c - see agxumd_vdec11.h.  Portable C (no Windows headers). */
#include <stdlib.h>
#include <string.h>
#include "agxumd_vdec11.h"
#include "agxumd_vdec.h"
#include "agxumd_avd_hevc.h"
#include "agxumd_avd_job.h"
#include "agx_submit_abi.h"

#if defined(_MSC_VER)
#include <intrin.h>
#if defined(_M_ARM64)
#define VD_ACQ() __dmb(0xB)
#else
#define VD_ACQ() _ReadWriteBarrier()
#endif
#else
#define VD_ACQ() __atomic_thread_fence(__ATOMIC_ACQUIRE)
#endif

#define VD_HEAP_BUDGET (384ull << 20)
#define VD_WAIT_MS 30000u               /* a cold AVD power-on takes ~8 s the first time and again after the 2.5 s idle power-off */
#define VD_RING 2u
#define VD_SLICES_MAX 1024u
#define VD_REFS 128u
#define VD_ST_STRIDE 64u

static agx_vd11_env g_env;
void agx_vd11_set_env(const agx_vd11_env *e)
{
    if (e)
        g_env = *e;
    else
        memset(&g_env, 0, sizeof g_env);
}
#define VLOG(...) do { if (g_env.log) g_env.log(__VA_ARGS__); } while (0)

static uint64_t al(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }

typedef struct vd_pend { int active; uint64_t cookie; uint32_t id, slice; } vd_pend;
typedef struct vd_surf { uint8_t used, irap, slot_ok; uint32_t id, slice, slot; uint64_t stamp; } vd_surf;

/* the HEVC session layout: the five session buffers and the per-slot sets, sized for the worst CTB size of the decode size */
typedef struct vd_hlayout {
    avd_hevc_sizes z;                       /* the per-field maximum over CTB 16 / 32 / 64 */
    uint32_t nslots;
    uint64_t off_w[5], slot_base, slot_bytes, off_mv, off_hl, off_hc, off_ref, total;
} vd_hlayout;

struct agx_vd11_dec {
    agx_vd11_reg *reg;
    agx_vd11_dec *next;
    agx_kmt *k;
    agx_kmt_ctx *ctx;
    uint32_t codec, W, H;
    agx_kmt_alloc heap, dma, status, ring[VD_RING];
    uint8_t *ring_cpu[VD_RING], *status_cpu;
    uint64_t jobs;                          /* jobs queued */
    uint8_t *job;                           /* AGXUMD_AVD_JOB_PRIV_MAX */
    uint32_t job_len;
    /* the open frame */
    int open, failed;
    agx_vd11_surf out;
    uint32_t ring_cur;
    uint8_t pp[AGX_VD11_PP_BYTES];
    uint32_t npp;
    agx_dxva_qm_h264 qm;
    int has_qm;
    agx_dxva_slice_h264_short sl[VD_SLICES_MAX];     /* DXVA_Slice_HEVC_Short has the same 10 bytes */
    uint32_t nsl, nsl_bound, last_base, bs_len;
    uint32_t ref_res[VD_REFS], ref_sub[VD_REFS];
    /* H.264 */
    agx_vdec_heap h264;
    agx_vdec_frame *fr;
    /* HEVC */
    vd_hlayout hl;
    avd_hevc_fp *hfp;
    avd_hevc_slice hsl[AVD_HEVC_MAX_SLICES];
    uint64_t hslice_off[AVD_HEVC_MAX_SLICES];
    avd_hevc_sizes hz;                      /* the facts of the picture being built */
    vd_pend pend[VD_RING];
    vd_surf surf[AGX_VD11_SURF_MAX];
    uint64_t stamp;
    agx_vd11_stats st;
};

/* ------------------------------------------------------------------ completion */
static uint64_t now_ms(void) { return g_env.now_ms ? g_env.now_ms() : 0; }

static volatile const struct agx_avd_status *status_of(const agx_vd11_dec *d, uint32_t r) { return (volatile const struct agx_avd_status *)(d->status_cpu + (size_t)r * VD_ST_STRIDE); }

/* waits for the job of ring entry r; 0 = finished (counted), -1 = not finished (timeout, or no clock: one look) */
static int wait_pend(agx_vd11_dec *d, uint32_t r)
{
    vd_pend *p = &d->pend[r];
    volatile const struct agx_avd_status *s = status_of(d, r);
    const uint64_t t0 = now_ms();

    if (!p->active)
        return 0;
    for (;;) {
        if (s->magic == AGX_AVD_STATUS_MAGIC && s->cookie == p->cookie) {
            struct agx_avd_status c;

            VD_ACQ();
            memcpy(&c, (const void *)s, sizeof c);
            p->active = 0;
            d->st.done++;
            d->st.last_ack = c.ack;
            if (c.status != AGX_AVD_ST_OK && c.status != AGX_AVD_ST_OK_INFO) {
                uint32_t i;

                d->st.failed++;
                VLOG("vdec11: job %llu (array %u slice %u) finished with status %u why %u ack 0x%x err 0x%x", (unsigned long long)c.cookie, (unsigned)p->id, (unsigned)p->slice, (unsigned)c.status,
                     (unsigned)c.why, (unsigned)c.ack, (unsigned)c.err_status);
                for (i = 0; i < AGX_VD11_SURF_MAX; i++)
                    if (d->surf[i].used && d->surf[i].id == p->id && d->surf[i].slice == p->slice) {
                        d->surf[i].slot_ok = 0;            /* a failed picture is no reference (concealed next time) */
                        break;
                    }
            }
            return 0;
        }
        if (!g_env.now_ms || !g_env.sleep_ms)
            return -1;
        if (now_ms() - t0 >= VD_WAIT_MS) {
            VLOG("vdec11: job %llu (array %u slice %u) did not finish in %u ms", (unsigned long long)p->cookie, (unsigned)p->id, (unsigned)p->slice, (unsigned)VD_WAIT_MS);
            p->active = 0;                                 /* do not wait for it twice; the surface keeps what it has */
            d->st.timeouts++;
            return -1;
        }
        g_env.sleep_ms(1);
    }
}

int agx_vd11_reg_wait(void *reg, uint32_t array_id, uint32_t slice)
{
    const agx_vd11_reg *g = (const agx_vd11_reg *)reg;
    int rc = 0;

    if (!g)
        return 0;
    for (agx_vd11_dec *d = g->head; d; d = d->next)
        for (uint32_t r = 0; r < VD_RING; r++)
            if (d->pend[r].active && d->pend[r].id == array_id && (slice == AGX_VD11_WAIT_ALL || d->pend[r].slice == slice))
                if (wait_pend(d, r) != 0)
                    rc = -1;
    return rc;
}

/* ------------------------------------------------------------------ create / destroy */
int agx_vd11_probe(agx_kmt *k)
{
    agx_kmt_ctx *c = NULL;

    if (!k || agx_kmt_ctx_create_node(k, NULL, 1, AGX_UMD_USC_EXEC_BASE, &c) != AGX_KMT_OK || !c)
        return 0;
    agx_kmt_ctx_destroy(k, c);
    return 1;
}

/* the session heap of HEVC: the maximum of every field over the three CTB sizes (the buffers sized by CTB-dependent formulas); slots by the budget (at most AVD_HEVC_SLOTS) */
static int hevc_layout_of(uint32_t w, uint32_t h, vd_hlayout *l, const char **why)
{
    static const uint8_t ctbs[3] = {16, 32, 64};
    uint64_t o = 0;
    unsigned i;
    avd_hevc_sizes mx;

    memset(l, 0, sizeof *l);
    memset(&mx, 0, sizeof mx);
    if (w < AGX_VDEC_MIN_DIM || h < AGX_VDEC_MIN_DIM || w > AGX_VDEC_MAX_W || h > AGX_VDEC_MAX_H) {
        *why = "decode size outside 16..4096 x 16..2304";
        return -1;
    }
    for (i = 0; i < 3; i++) {
        avd_hevc_facts f;
        avd_hevc_sizes z;
        const uint32_t ctb = ctbs[i];

        memset(&f, 0, sizeof f);
        f.width = (uint32_t)al(w, 8);
        f.height = (uint32_t)al(h, 8);
        f.ctb = ctb;
        f.wc = (f.width + ctb - 1) / ctb;
        f.hc = (f.height + ctb - 1) / ctb;
        avd_hevc_sizes_of(&f, &z);
#define MX(fld) if (z.fld > mx.fld) mx.fld = z.fld;
        MX(w124) MX(w128) MX(w12c) MX(w13c) MX(w144) MX(mv) MX(hdr_luma) MX(hdr_chroma) MX(ref_stride) MX(ref_chroma_off) MX(ref_total)
#undef MX
    }
    l->z = mx;
    l->off_w[0] = o; o = al(o + mx.w124, AGX_VDEC_ALIGN);
    l->off_w[1] = o; o = al(o + mx.w128, AGX_VDEC_ALIGN);
    l->off_w[2] = o; o = al(o + mx.w12c, AGX_VDEC_ALIGN);
    l->off_w[3] = o; o = al(o + mx.w13c, AGX_VDEC_ALIGN);
    l->off_w[4] = o; o = al(o + mx.w144, AGX_VDEC_ALIGN);
    l->slot_base = o;
    l->off_mv = 0;
    l->off_hl = al(mx.mv, AGX_VDEC_ALIGN);
    l->off_hc = al(l->off_hl + mx.hdr_luma, AGX_VDEC_ALIGN);
    l->off_ref = al(l->off_hc + mx.hdr_chroma, AGX_VDEC_ALIGN);
    l->slot_bytes = al(l->off_ref + mx.ref_total, AGX_VDEC_ALIGN);
    for (l->nslots = AVD_HEVC_SLOTS; l->nslots > 6 && l->slot_base + l->slot_bytes * l->nslots > VD_HEAP_BUDGET; l->nslots--)
        ;
    l->total = l->slot_base + l->slot_bytes * l->nslots;
    if (l->total > VD_HEAP_BUDGET) {
        *why = "the HEVC session heap of this size is above 384 MiB";
        return -1;
    }
    return 0;
}

static int alloc_held(agx_kmt *k, uint64_t bytes, agx_kmt_alloc *a, uint8_t **cpu)
{
    void *p = NULL;

    if (agx_kmt_alloc_buffer(k, bytes, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, a) != AGX_KMT_OK)
        return -1;
    if (agx_kmt_lock_held(k, a, &p) != AGX_KMT_OK || !p) {
        (void)agx_kmt_free(k, a);
        memset(a, 0, sizeof *a);
        return -1;
    }
    *cpu = (uint8_t *)p;
    return 0;
}

agx_vd11_dec *agx_vd11_create(agx_vd11_reg *reg, agx_kmt *k, uint32_t codec, uint32_t width, uint32_t height, const char **why)
{
    agx_vd11_dec *d;
    uint64_t heap_bytes = 0;
    void *cpu = NULL;
    uint32_t i;

    if (!k || !why || (codec != AGX_VD11_H264 && codec != AGX_VD11_HEVC)) {
        if (why)
            *why = "bad arguments";
        return NULL;
    }
    d = (agx_vd11_dec *)calloc(1, sizeof *d);
    if (!d) { *why = "out of memory"; return NULL; }
    d->k = k;
    d->reg = reg;
    d->codec = codec;
    d->W = width;
    d->H = height;
    d->job = (uint8_t *)malloc(AGXUMD_AVD_JOB_PRIV_MAX);
    *why = NULL;
    if (codec == AGX_VD11_H264) {
        d->fr = (agx_vdec_frame *)calloc(1, sizeof *d->fr);
        for (i = 16;; i--) {                         /* the DPB size by the heap budget (17 slots of ~5 MB at 1080p) */
            if (agx_vdec_layout_of(width, height, i, &d->h264.l, why) != 0)
                break;
            if (d->h264.l.total <= VD_HEAP_BUDGET)
                break;
            if (i == 4) { *why = "the H.264 session heap of this size is above 384 MiB"; d->h264.l.total = 0; break; }
        }
        if (d->h264.l.total == 0) {
            if (!*why)
                *why = "the H.264 session heap layout failed";
            goto fail;
        }
        heap_bytes = d->h264.l.total;
    } else {
        d->hfp = (avd_hevc_fp *)calloc(1, sizeof *d->hfp);
        if (hevc_layout_of(width, height, &d->hl, why) != 0)
            goto fail;
        heap_bytes = d->hl.total;
    }
    if (!d->job || (codec == AGX_VD11_H264 ? !d->fr : !d->hfp)) { *why = "out of memory"; goto fail; }
    if (agx_kmt_ctx_create_node(k, NULL, 1, AGX_UMD_USC_EXEC_BASE, &d->ctx) != AGX_KMT_OK || !d->ctx) {
        *why = "no node-1 (AVD) context: the KMD reports no video-decode node (AvdNode 0, or no AVD resources / firmware)";
        goto fail;
    }
    /* the session heap: the hardware expects zeroed work / MV / header buffers (the plugin's vm_allocate); written once here */
    if (agx_kmt_alloc_buffer(k, heap_bytes, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &d->heap) != AGX_KMT_OK) { *why = "the session heap could not be allocated"; goto fail; }
    if (agx_kmt_lock(k, &d->heap, &cpu) == AGX_KMT_OK) {
        memset(cpu, 0, (size_t)heap_bytes);
        (void)agx_kmt_unlock(k, &d->heap);
    }
    if (agx_kmt_alloc_buffer(k, 0x4000, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &d->dma) != AGX_KMT_OK) { *why = "the node-1 DMA buffer could not be allocated"; goto fail; }
    if (alloc_held(k, 0x4000, &d->status, &d->status_cpu) != 0) { *why = "the status buffer could not be allocated"; goto fail; }
    memset(d->status_cpu, 0, 0x4000);
    for (i = 0; i < VD_RING; i++)
        if (alloc_held(k, AGX_VD11_BS_BYTES, &d->ring[i], &d->ring_cpu[i]) != 0) { *why = "the bitstream ring could not be allocated"; goto fail; }
    if (codec == AGX_VD11_H264)
        d->h264.va = d->heap.gpu_va;
    if (reg) {
        d->next = reg->head;
        reg->head = d;
    }
    d->st.heap_va = d->heap.gpu_va;
    VLOG("vdec11: %s decoder %ux%u: heap %llu bytes at va 0x%llx (%u slots)", codec == AGX_VD11_H264 ? "H.264" : "HEVC", (unsigned)width, (unsigned)height, (unsigned long long)heap_bytes,
         (unsigned long long)d->heap.gpu_va, codec == AGX_VD11_H264 ? (unsigned)d->h264.l.nslots : (unsigned)d->hl.nslots);
    return d;
fail:
    agx_vd11_destroy(d);
    return NULL;
}

void agx_vd11_destroy(agx_vd11_dec *d)
{
    uint32_t i;

    if (!d)
        return;
    for (i = 0; i < VD_RING; i++)
        (void)wait_pend(d, i);                       /* nothing may write the buffers below after they are gone */
    if (d->reg) {
        agx_vd11_dec **pp = &d->reg->head;

        while (*pp && *pp != d)
            pp = &(*pp)->next;
        if (*pp)
            *pp = d->next;
    }
    if (d->ctx)
        agx_kmt_ctx_destroy(d->k, d->ctx);
    for (i = 0; i < VD_RING; i++)
        if (d->ring[i].handle)
            (void)agx_kmt_free(d->k, &d->ring[i]);
    if (d->status.handle)
        (void)agx_kmt_free(d->k, &d->status);
    if (d->dma.handle)
        (void)agx_kmt_free(d->k, &d->dma);
    if (d->heap.handle)
        (void)agx_kmt_free(d->k, &d->heap);
    VLOG("vdec11: decoder destroyed: %llu jobs, %u done, %u refused, %u failed, %u timeouts", (unsigned long long)d->jobs, (unsigned)d->st.done, (unsigned)d->st.refused, (unsigned)d->st.failed,
         (unsigned)d->st.timeouts);
    free(d->job);
    free(d->fr);
    free(d->hfp);
    free(d);
}

/* ------------------------------------------------------------------ surfaces */
static vd_surf *surf_find(agx_vd11_dec *d, uint32_t id, uint32_t slice)
{
    for (uint32_t i = 0; i < AGX_VD11_SURF_MAX; i++)
        if (d->surf[i].used && d->surf[i].id == id && d->surf[i].slice == slice)
            return &d->surf[i];
    return NULL;
}

static vd_surf *surf_get(agx_vd11_dec *d, uint32_t id, uint32_t slice)
{
    vd_surf *s = surf_find(d, id, slice), *old = NULL;

    if (s)
        return s;
    for (uint32_t i = 0; i < AGX_VD11_SURF_MAX; i++) {
        if (!d->surf[i].used) { old = &d->surf[i]; break; }
        if (!old || d->surf[i].stamp < old->stamp)
            old = &d->surf[i];
    }
    memset(old, 0, sizeof *old);
    old->used = 1;
    old->id = id;
    old->slice = slice;
    return old;
}

int agx_vd11_surf_info(const agx_vd11_dec *d, uint32_t array_id, uint32_t slice, uint32_t *slot, uint8_t *irap)
{
    const vd_surf *s = surf_find((agx_vd11_dec *)d, array_id, slice);

    if (!s || !s->slot_ok)
        return -1;
    if (slot) *slot = s->slot;
    if (irap) *irap = s->irap;
    return 0;
}

/* ------------------------------------------------------------------ frame in */
int agx_vd11_begin(agx_vd11_dec *d, const agx_vd11_surf *out, const char **why)
{
    uint32_t r;

    if (!d || !out || !why)
        return -1;
    if (d->open) { *why = "DecoderBeginFrame while a frame is open"; return -1; }
    if (out->width == 0 || out->height == 0 || out->width > AGX_VDEC_MAX_W || out->height > AGX_VDEC_MAX_H) { *why = "the output surface is outside 16..4096 x 16..2304"; return -1; }
    r = (uint32_t)(d->jobs % VD_RING);
    (void)wait_pend(d, r);                           /* the bitstream ring entry of the frame two jobs ago must be free */
    d->open = 1;
    d->failed = 0;
    d->out = *out;
    d->ring_cur = r;
    d->npp = 0;
    d->has_qm = 0;
    d->nsl = d->nsl_bound = d->last_base = d->bs_len = 0;
    d->job_len = 0;
    return 0;
}

int agx_vd11_buffer(agx_vd11_dec *d, uint32_t type, const uint8_t *data, uint32_t size, const char **why)
{
    if (!d || !why || !d->open) { if (why) *why = "a decoder buffer outside BeginFrame / EndFrame"; return -1; }
    if (!data || size == 0)
        return 0;
    switch (type) {
    case AGX_VD11_BUF_PICTURE_PARAMETERS: {
        const uint32_t need = d->codec == AGX_VD11_H264 ? (uint32_t)sizeof(agx_dxva_pp_h264) : (uint32_t)sizeof(agx_dxva_pp_hevc);

        if (size < need) { *why = "picture parameters smaller than DXVA_PicParams"; return -1; }
        memcpy(d->pp, data, need);
        d->npp = need;
        return 0;
    }
    case AGX_VD11_BUF_INVERSE_QUANTIZATION_MATRIX:
        if (d->codec == AGX_VD11_H264) {
            if (size < sizeof d->qm) { *why = "quantization matrix smaller than DXVA_Qmatrix_H264"; return -1; }
            memcpy(&d->qm, data, sizeof d->qm);
            d->has_qm = 1;
        }                                            /* HEVC scaling lists: refused through the SPS flag in the facts */
        return 0;
    case AGX_VD11_BUF_SLICE_CONTROL: {
        const uint32_t n = size / (uint32_t)sizeof(agx_dxva_slice_h264_short);

        if (n == 0 || size % sizeof(agx_dxva_slice_h264_short)) { *why = "slice control is not a DXVA_Slice_*_Short array (the long format is not reported)"; return -1; }
        if (d->nsl + n > VD_SLICES_MAX) { *why = "more than 1024 slice entries in one picture"; return -1; }
        memcpy(&d->sl[d->nsl], data, (size_t)n * sizeof(agx_dxva_slice_h264_short));
        d->nsl += n;
        return 0;
    }
    case AGX_VD11_BUF_BITSTREAM: {
        if (d->bs_len + (uint64_t)size > AGX_VD11_BS_BYTES) { *why = "the bitstream is larger than 16 MiB"; return -1; }
        memcpy(d->ring_cpu[d->ring_cur] + d->bs_len, data, size);
        d->last_base = d->bs_len;
        for (uint32_t i = d->nsl_bound; i < d->nsl; i++)         /* the slices that came before this chunk address it */
            d->sl[i].BSNALunitDataLocation += d->bs_len;
        d->nsl_bound = d->nsl;
        d->bs_len += size;
        return 0;
    }
    default:
        return 0;
    }
}

/* ------------------------------------------------------------------ the frame build */
typedef struct hev_ctx {
    const agx_vd11_dec *d;
    const agx_vd11_surf *out;
    uint64_t bs_va;
    uint64_t slice_off[AVD_HEVC_MAX_SLICES];
    uint32_t ref_chroma_off, out_uv_off;
    /* surface index -> slot / irap for the current picture */
    uint8_t known[VD_REFS];
    uint8_t slot[VD_REFS], irap[VD_REFS];
} hev_ctx;

uint64_t agx_vd11_hevc_buf_va(const agx_vd11_dec *d, const agx_vd11_surf *out, uint64_t bs_va, unsigned buf, unsigned idx)
{
    const vd_hlayout *l = &d->hl;
    const uint64_t slot = d->heap.gpu_va + l->slot_base + (uint64_t)idx * l->slot_bytes;

    switch (buf) {
    case AVD_HEVC_BUF_VP_FIFO: return 0;                                   /* kernel-owned */
    case AVD_HEVC_BUF_W124: return d->heap.gpu_va + l->off_w[0];
    case AVD_HEVC_BUF_W128: return d->heap.gpu_va + l->off_w[1];
    case AVD_HEVC_BUF_W12C: return d->heap.gpu_va + l->off_w[2];
    case AVD_HEVC_BUF_W13C: return d->heap.gpu_va + l->off_w[3];
    case AVD_HEVC_BUF_W144: return d->heap.gpu_va + l->off_w[4];
    case AVD_HEVC_BUF_MV: return idx < l->nslots ? slot + l->off_mv : 0;
    case AVD_HEVC_BUF_HDR_LUMA: return idx < l->nslots ? slot + l->off_hl : 0;
    case AVD_HEVC_BUF_HDR_CHROMA: return idx < l->nslots ? slot + l->off_hc : 0;
    case AVD_HEVC_BUF_REF_PIC: return idx < l->nslots ? slot + l->off_ref : 0;
    case AVD_HEVC_BUF_OUT: return out->va;
    case AVD_HEVC_BUF_BITSTREAM: return bs_va;
    default: return 0;
    }
}

static uint64_t hev_buf(void *u, unsigned buf, unsigned idx)
{
    const hev_ctx *c = (const hev_ctx *)u;

    return agx_vd11_hevc_buf_va(c->d, c->out, c->bs_va, buf, idx);
}

static uint64_t hev_add(void *u, unsigned add, unsigned idx)
{
    const hev_ctx *c = (const hev_ctx *)u;

    switch (add) {
    case AVD_HEVC_ADD_REF_CHROMA: return c->ref_chroma_off;
    case AVD_HEVC_ADD_OUT_CHROMA: return c->out_uv_off;
    case AVD_HEVC_ADD_SLICE: return idx < AVD_HEVC_MAX_SLICES ? c->slice_off[idx] : 0;
    default: return 0;
    }
}

static int hev_map(void *u, unsigned idx, avd_hevc_surf *o)
{
    const hev_ctx *c = (const hev_ctx *)u;

    if (idx >= VD_REFS || !c->known[idx])
        return -1;
    o->slot = c->slot[idx];
    o->irap = c->irap[idx];
    return 0;
}

/* one HEVC picture: facts, the DPB with the decoder's slots, slices, fp, VAs, job.  commit = 0 builds on a scratch view (nothing recorded) */
static int build_hevc(agx_vd11_dec *d, int commit, const char **why)
{
    const agx_dxva_pp_hevc *pp = (const agx_dxva_pp_hevc *)d->pp;
    avd_hevc_facts f;
    avd_hevc_pic pic;
    hev_ctx c;
    uint32_t busy = 0, cur, i, k, nconceal = 0;
    const avd_hevc_slice *prev = NULL;
    const uint64_t bs_va = d->ring[d->ring_cur].gpu_va;
    struct agx_avd_job j;
    struct agx_avd_hevc b;
    struct agx_avd_range rg;
    uint32_t o = 0, n;

    if (avd_hevc_facts_from_dxva(pp, &f, why) != 0)
        return -1;
    avd_hevc_sizes_of(&f, &d->hz);
    {
        const avd_hevc_sizes *z = &d->hz, *m = &d->hl.z;

        if (z->w124 > m->w124 || z->w128 > m->w128 || z->w12c > m->w12c || z->w13c > m->w13c || z->w144 > m->w144 || z->mv > m->mv || z->hdr_luma > m->hdr_luma ||
            z->hdr_chroma > m->hdr_chroma || z->ref_total > m->ref_total) {
            *why = "the picture is larger than the decoder's session heap (a bigger picture than the decoder was created for)";
            return -1;
        }
    }
    if (d->out.pitch < al(f.width, 64) || f.height > al(d->out.height, 32) || (d->out.pitch & 63) || (d->out.uv_off & 63) || (d->out.va & 63) || d->out.pitch > 0x3ffc0) {
        *why = "the output texture is smaller than the coded picture, or its pitch / planes are not 64-byte aligned";
        return -1;
    }
    if (d->nsl == 0 || d->nsl > AVD_HEVC_MAX_SLICES) { *why = "no slices, or more than 64 slice segments in one picture"; return -1; }
    memset(&c, 0, sizeof c);
    c.d = d;
    c.out = &d->out;
    c.bs_va = bs_va;
    c.ref_chroma_off = d->hz.ref_chroma_off;
    c.out_uv_off = (uint32_t)d->out.uv_off;
    /* the DPB -> slots: the pictures this decoder decoded keep their slots (and IRAP flags); a reference it never decoded (a stream that starts at a CRA, a failed picture) gets a free slot that stands in */
    for (i = 0; i < AVD_HEVC_DPB; i++) {
        const uint8_t e = pp->RefPicList[i];
        const vd_surf *s;
        uint32_t idx;

        if (e == 0xff)
            continue;
        idx = e & 0x7fu;
        if (idx >= VD_REFS) { *why = "a RefPicList index above 127"; return -1; }
        if (idx == d->out.slice) { *why = "a reference picture is the output surface"; return -1; }
        s = surf_find(d, d->out.id, idx);
        if (s && s->slot_ok && s->slot < d->hl.nslots) {
            c.known[idx] = 1; c.slot[idx] = (uint8_t)s->slot; c.irap[idx] = s->irap;
            busy |= 1u << s->slot;
        }
    }
    for (i = 0; i < AVD_HEVC_DPB; i++) {
        const uint8_t e = pp->RefPicList[i];
        uint32_t idx, s;

        if (e == 0xff || c.known[e & 0x7fu])
            continue;
        idx = e & 0x7fu;
        for (s = 0; s < d->hl.nslots && ((busy >> s) & 1u); s++)
            ;
        if (s == d->hl.nslots) { *why = "no free decoder slot for a reference that was never decoded here"; return -1; }
        busy |= 1u << s;
        c.known[idx] = 1; c.slot[idx] = (uint8_t)s; c.irap[idx] = 1;
        nconceal++;
    }
    for (cur = 0; cur < d->hl.nslots && ((busy >> cur) & 1u); cur++)
        ;
    if (cur == d->hl.nslots) { *why = "no free decoder slot (the DPB fills every slot)"; return -1; }
    {   /* DXVA's CurrPic index and the output view's slice are the same surface */
        const uint32_t cidx = pp->CurrPic & 0x7fu;

        if (pp->CurrPic == 0xff || cidx != d->out.slice) { *why = "CurrPic names another surface than the output view"; return -1; }
        c.known[cidx] = 1; c.slot[cidx] = (uint8_t)cur; c.irap[cidx] = 0;
    }
    if (avd_hevc_pic_from_dxva(pp, hev_map, &c, &pic, why) != 0)
        return -1;
    for (k = 0; k < d->nsl; k++) {
        size_t noff, nlen;
        agx_dxva_slice_hevc_short s;

        memcpy(&s, &d->sl[k], sizeof s);
        if (avd_hevc_find_nal(d->ring_cpu[d->ring_cur], d->bs_len, &s, &noff, &nlen, why) != 0 ||
            avd_hevc_parse_slice(&f, &pic, d->ring_cpu[d->ring_cur] + noff, nlen, prev, &d->hsl[k], why) != 0)
            return -1;
        if (!d->hsl[k].dependent)
            prev = &d->hsl[k];
        c.slice_off[k] = noff + d->hsl[k].data_start;
    }
    if (avd_hevc_build_fp(&f, d->hsl, d->nsl, &pic, d->hfp, why) != 0)
        return -1;
    {
        avd_hevc_va_ops ops;

        ops.user = &c; ops.buf_va = hev_buf; ops.addend = hev_add;
        avd_hevc_resolve(d->hfp, &ops);
        {   /* the output strides are the texture's pitch (the C port writes a64(coded width): the same unless the texture is wider) */
            uint8_t *p208 = d->hfp->head + 0x208;
            const uint32_t ys = (d->out.pitch >> 6 & 0xfffu) << 6, cs = (d->out.pitch >> 6 & 0x1fffu) << 6;

            p208[0] = (uint8_t)ys; p208[1] = (uint8_t)(ys >> 8); p208[2] = (uint8_t)(ys >> 16); p208[3] = (uint8_t)(ys >> 24);
            p208[4] = (uint8_t)cs; p208[5] = (uint8_t)(cs >> 8); p208[6] = (uint8_t)(cs >> 16); p208[7] = (uint8_t)(cs >> 24);
        }
    }
    /* the job: header, HEVC header, one AFTER range on the output (the readback of the decode output reads through the CPU caches), fp head, work units */
    n = d->hfp->nslices;
    {
        const uint32_t nr = 1, head = AVD_HEVC_SLICE_BASE + n * AVD_HEVC_SLICE_STRIDE, total = AGX_AVD_HEVC_BYTES(nr, n);

        if (total > AGXUMD_AVD_JOB_PRIV_MAX) { *why = "the job is larger than the node-1 private data (64 KiB)"; return -1; }
        if (d->bs_len == 0 || d->bs_len > AGX_AVD_BS_MAX) { *why = "bitstream size outside 1 byte .. 64 MiB"; return -1; }
        memset(&j, 0, sizeof j); memset(&b, 0, sizeof b);
        j.magic = AGX_AVD_JOB_MAGIC; j.version = AGX_AVD_JOB_VERSION; j.size = total; j.codec = AGX_AVD_CODEC_HEVC; j.flags = d->jobs == 0 ? 1u : 0u;
        b.head_bytes = head; b.n_slices = n; b.n_wu = n; b.n_ranges = nr;
        b.bs_va = bs_va; b.bs_bytes = d->bs_len;
        b.status_va = d->status.gpu_va + (uint64_t)d->ring_cur * VD_ST_STRIDE;
        b.cookie = d->jobs + 1;
        rg.va = d->out.va; rg.bytes = (uint32_t)d->out.bytes; rg.flags = AGX_AVD_RANGE_AFTER;
        memcpy(d->job + o, &j, sizeof j); o += sizeof j;
        memcpy(d->job + o, &b, sizeof b); o += sizeof b;
        memcpy(d->job + o, &rg, sizeof rg); o += sizeof rg;
        memcpy(d->job + o, d->hfp->head, head); o += head;
        memcpy(d->job + o, d->hfp->wu, n * AVD_HEVC_WORK_STRIDE); o += n * AVD_HEVC_WORK_STRIDE;
        d->job_len = o;
    }
    d->st.last_slot = cur;
    if (commit) {
        vd_surf *s;

        for (i = 0; i < AGX_VD11_SURF_MAX; i++)          /* the slot's previous picture is gone */
            if (d->surf[i].used && d->surf[i].slot_ok && d->surf[i].slot == cur)
                d->surf[i].slot_ok = 0;
        for (i = 0; i < AVD_HEVC_DPB; i++) {             /* references recorded as stand-ins keep their slot */
            const uint8_t e = pp->RefPicList[i];

            if (e == 0xff)
                continue;
            s = surf_get(d, d->out.id, e & 0x7fu);
            if (!s->slot_ok) {
                s->slot_ok = 1; s->slot = c.slot[e & 0x7fu]; s->irap = c.irap[e & 0x7fu];
                d->st.concealed++;
            }
            s->stamp = ++d->stamp;
        }
        s = surf_get(d, d->out.id, d->out.slice);
        s->slot_ok = 1; s->slot = cur; s->irap = pic.irap; s->stamp = ++d->stamp;
    }
    (void)nconceal;
    return 0;
}

static int build_h264(agx_vd11_dec *d, int commit, const char **why)
{
    agx_vdec_frame_in in;
    agx_vdec_heap tmp;
    agx_vdec_heap *h = commit ? &d->h264 : &tmp;
    uint32_t i;

    if (!commit)
        tmp = d->h264;
    for (i = 0; i < VD_REFS; i++) {                  /* DXVA's Index7Bits = the array slice of the same texture array */
        d->ref_res[i] = d->out.id;
        d->ref_sub[i] = i;
    }
    memset(&in, 0, sizeof in);
    in.pp = (const agx_dxva_pp_h264 *)d->pp;
    in.qm = d->has_qm ? &d->qm : NULL;
    in.sl = d->sl;
    in.nsl = d->nsl;
    in.bs = d->ring_cpu[d->ring_cur];
    in.bs_len = d->bs_len;
    in.bs_va = d->ring[d->ring_cur].gpu_va;
    in.nref_tex = VD_REFS;
    in.ref_res_id = d->ref_res;
    in.ref_subres = d->ref_sub;
    in.out_res_id = d->out.id;
    in.out_subres = d->out.slice;
    in.out_va = d->out.va;
    in.out_pitch = d->out.pitch;
    in.out_chroma_off = d->out.uv_off;
    in.out_len = d->out.bytes;
    in.out_width = d->out.width;
    in.out_height = d->out.height;
    h->va = d->heap.gpu_va;
    if (agx_vdec_h264_frame(h, &in, d->fr, why) != 0)
        return -1;
    if (agx_vdec_h264_job(d->fr, &in, d->jobs == 0 ? 1u : 0u, d->status.gpu_va + (uint64_t)d->ring_cur * VD_ST_STRIDE, d->jobs + 1, d->job, AGXUMD_AVD_JOB_PRIV_MAX, &d->job_len, why) != 0)
        return -1;
    d->st.last_slot = d->fr->pic.cur_slot;
    if (commit && d->fr->concealed)
        d->st.concealed++;
    return 0;
}

static int build(agx_vd11_dec *d, int commit, const char **why)
{
    /* slices that arrived after the last bitstream chunk address it */
    for (uint32_t i = d->nsl_bound; i < d->nsl; i++)
        d->sl[i].BSNALunitDataLocation += d->last_base;
    d->nsl_bound = d->nsl;
    return d->codec == AGX_VD11_H264 ? build_h264(d, commit, why) : build_hevc(d, commit, why);
}

int agx_vd11_translate(agx_vd11_dec *d, const char **why)
{
    if (!d || !why || !d->open) { if (why) *why = "no open frame"; return -1; }
    if (d->npp == 0 || d->nsl == 0 || d->bs_len == 0)
        return 0;                                    /* not complete: more buffers may follow */
    if (build(d, 0, why) != 0) {
        d->failed = 1;
        d->st.refused++;
        return -1;
    }
    return 0;
}

int agx_vd11_end(agx_vd11_dec *d, const char **why)
{
    agx_kmt_submit_args sa;
    vd_pend *p;
    volatile struct agx_avd_status *s;

    if (!d || !why || !d->open) { if (why) *why = "DecoderEndFrame without BeginFrame"; return -1; }
    d->open = 0;
    if (d->failed)
        return 1;                                    /* the refusal was reported at the buffer call */
    if (d->npp == 0 || d->nsl == 0 || d->bs_len == 0) {
        VLOG("vdec11: EndFrame of an incomplete frame (pp %u, %u slices, %u bitstream bytes): dropped", (unsigned)d->npp, (unsigned)d->nsl, (unsigned)d->bs_len);
        d->st.refused++;
        return 1;
    }
    if (build(d, 1, why) != 0) {
        d->st.refused++;
        VLOG("vdec11: frame refused at EndFrame: %s", *why);
        return 1;
    }
    p = &d->pend[d->ring_cur];
    s = (volatile struct agx_avd_status *)(d->status_cpu + (size_t)d->ring_cur * VD_ST_STRIDE);
    s->magic = 0;
    s->cookie = 0;
    memset(&sa, 0, sizeof sa);
    sa.dma_va = d->dma.gpu_va;
    sa.dma_length = 0x100;
    sa.priv = d->job;
    sa.priv_size = d->job_len;
    if (agx_kmt_submit_raw(d->k, d->ctx, &sa) != AGX_KMT_OK) {
        *why = "the node-1 submission failed";
        d->st.failed++;
        return -1;
    }
    d->jobs++;
    p->active = 1;
    p->cookie = d->jobs;
    p->id = d->out.id;
    p->slice = d->out.slice;
    d->st.jobs++;
    d->st.bs_va = d->ring[d->ring_cur].gpu_va;
    d->st.status_va = d->status.gpu_va + (uint64_t)d->ring_cur * VD_ST_STRIDE;
    if (d->jobs <= 3 || d->jobs % 300 == 0)
        VLOG("vdec11: job %llu: array %u slice %u, %u slices, %u bitstream bytes, slot %u, %u job bytes", (unsigned long long)d->jobs, (unsigned)d->out.id, (unsigned)d->out.slice, (unsigned)d->nsl,
             (unsigned)d->bs_len, (unsigned)d->st.last_slot, (unsigned)d->job_len);
    return 0;
}

void agx_vd11_stats_get(const agx_vd11_dec *d, agx_vd11_stats *s)
{
    if (d && s)
        *s = d->st;
}

const void *agx_vd11_h264_heap(const agx_vd11_dec *d) { return d ? &d->h264 : NULL; }
