// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_d11res.h - the resource identity model of the native D3D11 UMD (D3D11-UMD-NOTES.md N1.2-N1.10).  Portable: no Windows header.
 * T1 owns the bodies (agxumd_d11res.c).  Types and constants are exactly those of the notes; the function prototypes are the ones the notes name,
 * with the argument lists the notes leave open fixed here so T2-T4 can build against them. */
#ifndef AGXUMD_D11RES_H
#define AGXUMD_D11RES_H

#include <stdint.h>
#include <stddef.h>
#include "agxumd_kmt.h"
#include "agxumd_front.h"
#include "agxumd_d3d11dev.h"
#include "agxumd_layout.h"
#include "agxumd_gg.h"

#define AGX_D11_ID_OWN      1u   /* its own agx_kmt allocation (agx_kmt_alloc_ex / agx_heap_alloc) */
#define AGX_D11_ID_SUB      2u   /* a suballocation of an upload chunk (dynamic / staging-upload buffers <= AGX_D11_SUB_MAX) */
#define AGX_D11_ID_OPENED   3u   /* an allocation another device / process created (agx_shared_open); never freed by us, only unmapped */

/* use bits, valid only while ident->use_list == the open list id (N2) */
#define AGX_D11_U_GR        0x01u  /* GPU read: VB, IB, CB, SRV, indirect args, blit-pass source */
#define AGX_D11_U_GW        0x02u  /* GPU write: RT, DS, UAV, clear, blit-pass destination */
#define AGX_D11_U_PRE       0x04u  /* a CPU op that runs before the list's passes (F2) reads or writes it */
#define AGX_D11_U_POST_R    0x08u  /* a post CPU op (runs after all passes) reads it */
#define AGX_D11_U_POST_W    0x10u  /* a post CPU op writes it */

#define AGX_D11_GPU_FULL    0u
#define AGX_D11_GPU_MEMORY  1u   /* GG1: a resource shape without a GPU path: created CPU-visible with agx_layout's LINEAR form; draws that touch it are skipped */

#define AGX_D11_MAGIC_RES   0x31315241u   /* "AR11" */
#define AGX_D11_SUB_MAX     (64u << 10)   /* N1.3: largest dynamic buffer taken from the chunk allocator */
#define AGX_D11_RING        8u            /* spare identities kept per renamed resource */
#define AGX_D11_CHUNK_BYTES (4u << 20)    /* N1.5: 4 MiB, a multiple of 64 KiB */
#define AGX_D11_CHUNK_MAX   32u           /* 128 MiB; past it: flush + wait for the oldest chunk */

/* binding classes (N1.2): how many slots of each class hold a resource.  N2 owns the state shadow and calls agx_d11_bind_note on every slot change. */
enum {
    AGX_D11_BC_VB = 0, AGX_D11_BC_IB, AGX_D11_BC_CB_VS, AGX_D11_BC_CB_PS, AGX_D11_BC_CB_CS,
    AGX_D11_BC_SRV_VS, AGX_D11_BC_SRV_PS, AGX_D11_BC_SRV_CS, AGX_D11_BC_RT, AGX_D11_BC_DS,
    AGX_D11_BC_UAV_PS, AGX_D11_BC_UAV_CS,
    AGX_D11_BC_CB_GS, AGX_D11_BC_CB_HS, AGX_D11_BC_CB_DS, AGX_D11_BC_SRV_GS, AGX_D11_BC_SRV_HS, AGX_D11_BC_SRV_DS, AGX_D11_BC_SO,   /* GG6F: stages 3..5 and the SO targets */
    AGX_D11_BC_COUNT
};

typedef struct agx_d11_chunk agx_d11_chunk;
struct agx_d11_ctx;

struct agx_d11_res;
typedef struct agx_d11_ident {
    uint32_t id;                   /* device counter, starts at 1, never reused (wraps after 2^32: log and keep going) */
    uint8_t  kind;                 /* AGX_D11_ID_* */
    uint8_t  linrt, gpu_only, primary;
    uint8_t  gpu_class;            /* GG1: AGX_D11_GPU_FULL (the generators can use it) or AGX_D11_GPU_MEMORY (a CPU-visible linear layout, never drawn with) */
    uint8_t  msaa;                 /* GG3M (AGX_GG_MSAA): the sample count of a multisample colour texture (2 / 4 / 8): the allocation IS the private multisample surface (agx_gen1_ms_size: stretched data + tag plane), compressed, not at the layout VA, no pre-fill; 0 = not MSAA */
    uint8_t  rtview;               /* GG3V (AGX_GG_RTVIEW): a compressed render-target allocation of a shape with levels / layers / depth (agx_rtview_make): the allocation holds the whole chain and the tag plane; RTVs of any subresource are views of it */
    uint8_t  l3d;                  /* LAYOUT3D (AGX_GG_LAYOUT3D; RTVFIX3: AGX_GG_RTVIEW too): an rtview allocation whose CPU paths (initial data, UpdateSubresource, copies, clears, readback) go through the per-subresource codec (agx_fbc) at Apple's packed layout */
    uint8_t  uavtex;               /* GG5SPEC T.4 (AGX_GG_UAVTEX): a UAV texture of a shape / format that was memory-only: a GPU allocation in agx_layout's LINEAR form (id->lay), CPU visible (only the plain single-level 2-D shape so far) */
    uint8_t  zshape;               /* GG3B (AGX_GG_ZSHAPE): a compressed depth(-stencil) allocation of a shape with levels / layers (agx_zview_make): the whole chains + tag plane (+ the stencil allocation); DSVs of any subresource are views of it */
    uint8_t  nocomp;               /* TYPELESS2 (AGX_GG_TYPELESS2): a typeless colour render-target texture with Apple's PixelFormatView usage: plain twiddled data (the compressed allocation size, no tag plane written or read), registered with the front by resource id (agx_front_nocomp_set) for the CPU codecs; set by ident_create */
    uint8_t  tiled;                /* GG2C3 (AGX_GG_TEXGPU): a GPU-tiled texture for sampling: gpu_class FULL, `lay` is its AGX_TILING_GPU layout in this identity's own CPU-visible allocation; the CPU writes it through agx_tile_store */
    const char *gpu_why;           /* GG1: why a MEMORY identity has no GPU path (a static string) */
    agx_layout lay;                /* GG1: the layout of a MEMORY identity (D3D11 subresource order: s = level + layer * mips) */
    agx_kmt_alloc alloc;           /* OWN / OPENED: the allocation (alloc.handle = D3DKMT handle, alloc.cpu NULL unless locked) */
    agx_d11_chunk *chunk;          /* SUB: the chunk, and the byte offset in it */
    uint64_t off;
    uint64_t va, size;             /* GPU VA of byte 0 of this identity, bytes */
    uint8_t *cpu;                  /* SUB: chunk CPU base + off (held view); OWN: NULL (locked on demand) */
    uint32_t layout, pitch, width, height, dxgi_format, mips, array;   /* what agx_target / agx_srv / copies need */
    /* use tracking (N2) */
    uint8_t  gpu_touched;          /* LOADZERO (AGX_GG_LOADZERO): any use since creation (a list access, a CPU update / map); a render target bind (rtbind_nomark) does not count: the first pass on a never-touched target loads zeros */
    uint32_t use_list;             /* id of the open list that last touched it */
    uint32_t use_bits;             /* AGX_D11_U_* for that list */
    uint64_t busy_fence;           /* context fence after which no GPU work and no CPU op of an executed list uses it (0 = never used) */
    uint64_t wfence;               /* the same, counting GPU WRITES only (copy-forward of N1.5 needs it) */
    struct agx_d11_ident *next;    /* free / retire list link */
    struct agx_d11_res *owner;     /* 147: the resource an OWN identity was made for (the pass-placement move finds the holder of a layout VA through it) */
} agx_d11_ident;

typedef struct agx_d11_res {
    uint32_t magic;                /* AGX_D11_MAGIC_RES */
    agx_d11_ident *cur;
    agx_d11_ident *spare[AGX_D11_RING]; uint32_t nspare;   /* retired OWN identities of this resource, reusable once fence_done(busy_fence) */
    void *rt_resource;             /* hRTResource.handle: pfnAllocateCb's hResource for every OWN identity of this resource */
    /* API description */
    uint32_t dim;                  /* D3D10DDIRESOURCE_* */
    uint32_t usage, bind, cpu_access, misc, dxgi_format, byte_stride;
    uint32_t width, height, depth, mips, array, samples;
    uint32_t is_primary, vidpn_source, driver_flags;   /* N1.8 */
    uint32_t shared, opened, rotated;
    uint32_t typeless2;            /* TYPELESS2: the create was a typeless colour (not block) format stored as its member under AGX_GG_TYPELESS2: the OWN render-target allocation is plain (ident nocomp) */
    uint32_t priority;             /* pfnSetResourcePriority, stored only */
    /* binding back-references (N1.4): how many slots of each class hold this resource */
    uint8_t  nbind[AGX_D11_BC_COUNT];
    /* Map state */
    uint32_t mapped, map_type, map_sub; uint8_t *map_ptr; agx_d11_ident *map_stage;   /* map_stage: N1.6 dynamic texture */
    uint32_t so_filled;            /* GG6S (AGX_GG_SO): the stream-output filled size in bytes (static counts: exact at record time; SoSetTargets offset != -1 sets it, emulated draws advance it) */
    /* NV12 (AGX_GG_NV12PLANES): a planar parent owns no identity (cur NULL).  planar 1 = DEFAULT / IMMUTABLE: plane[0] = R8_UINT w x h, plane[1] = R8G8_UINT w/2 x h/2 (resources of their own, views and passes work on
     * them); planar 2 = STAGING: one flat CPU block nv12blk of nv12_pitch * h * 3 / 2 bytes (chroma rows at nv12_pitch * h), pstg[] = hidden linear staging children (of a DEFAULT parent) a GPU readback lands in */
    struct agx_d11_res *plane[2];
    struct agx_d11_res *pstg[2];
    uint8_t *nv12blk;
    uint32_t nv12_pitch;
    uint8_t  planar;               /* 1 DEFAULT planes, 2 STAGING block, 3 AVDDDI decoder array (below) */
    uint8_t  no_layout_va;         /* VIDGPU (agx_d11_create.no_layout_va) */
    uint8_t  nv12lin;              /* NV12LIN, on a PLANE child: 1 = created plain linear (no render-target bind yet), 2 = has content (an upload / init data) */
    uint32_t nv12_rtbind;          /* NV12LIN, on a PLANE child: the bind bits the runtime asked for, applied at the first RTV / UAV (agx_d11_nv12_plane_rt) */
    /* AVDDDI (planar 3, a BIND_DECODER NV12 array, AGX_GG_AVDDEC): ONE linear CPU-visible allocation, slice k at dec.gpu_va + k * dec_slice_bytes: Y rows (dec_pitch bytes, 64-aligned) at +0, the CbCr rows at
     * +dec_uv_off = dec_pitch * align32(height): the layout the AVD writes (agx_vdec_nv12_*, AVD-WDDM.md 2.4).  No plane resources, no shader views (follow-up: the linear VIDGPU source).  dec_id names the
     * array for the decoder's per-surface records (never reused) */
    agx_kmt_alloc dec;
    uint32_t dec_id, dec_pitch;
    uint64_t dec_uv_off, dec_slice_bytes;
} agx_d11_res;

/* A chunk of the dynamic allocator (N1.5). */
struct agx_d11_chunk {
    agx_kmt_alloc a;          /* CPU_VISIBLE, kind BUFFER, rt_resource NULL (so the kmt makes it resident itself, agxumd_kmt_win.c 670) */
    uint8_t *cpu;             /* agx_kmt_lock_held once at creation (F6) */
    uint64_t used;
    uint32_t use_list;        /* the open list that took a suballocation from it last */
    uint64_t busy_fence;      /* stamped at flush (N2.3) */
    agx_d11_chunk *next;
    uint32_t live;            /* T1: SUB identities of this chunk that are not given back yet; a chunk is recycled only at 0 (a long-lived dynamic buffer pins its chunk, N1.5 gap, see the report) */
};

/* The per-device identity state: the notes name `dev` for agx_d11_ident_create / agx_d11_sub_alloc / agx_d11_dev_retire without declaring it.  Fields here are the ones every task needs
 * to name; T1 may append fields at the end (never reorder: T2-T4 read ident_counter, kmt, front and kctx). */
typedef struct agx_d11_dev {
    agx_d3d11_dev *dev;       /* the U0 device (fence mark / done / wait, error callback) */
    agx_front *front;
    agx_kmt *k;
    agx_kmt_ctx *kctx;
    uint32_t ident_counter;   /* next agx_d11_ident.id (starts at 1) */
    agx_d11_chunk *cur_chunk, *busy_head, *busy_tail;   /* N1.5: the chunk being filled, the busy FIFO */
    uint32_t nchunks;
    agx_d11_ident *free_idents;                         /* SUB identities and recycled structs */
    agx_d11_ident *retire_head, *retire_tail;           /* N1.10 retire FIFO */
    uint32_t open_list;       /* mirror of agx_d11_ctx.list_id, set by agx_d11_flush: the open list id the fence rules compare against */
    /* T1 additions (appended, never reordered) */
    struct agx_d11_ctx *ctx;  /* the immediate context (T2) this device state serves: flush / touch calls of N1.5 / N1.6 go through it */
    agx_d3d11_log_fn log;     /* the line logger (NULL = none) */
    uint64_t swap_va_next;    /* agx_heap_alloc's swapchain-window cursor */
    uint32_t nres_logged;     /* N1.3 step 6 rate limit */
    void *dec_u;              /* AVDDDI: the video decoder registry (agxumd_vdec11.c); NULL = none.  dec_wait blocks until the decode jobs that write array dec_id slice `slice` (0xffffffff = all) are done */
    int (*dec_wait)(void *u, uint32_t dec_id, uint32_t slice);
    uint32_t nfree_idents, nlive_idents;   /* diagnostics */
#define AGX_D11_PLACED_MAX 64u
    agx_d11_ident *placed[AGX_D11_PLACED_MAX];   /* 147: the live OWN compressed-target identities (render / depth planes): the holders a pass-placement move looks through */
    uint32_t nplaced_moves;    /* diagnostics: identities moved by agx_d11_place_pass */
    /* GG1 (appended) */
#define AGX_D11_MEMLOG_MAX 32u
    struct { uint32_t fmt; const char *why; } mem_logged[AGX_D11_MEMLOG_MAX];   /* the (format, reason) pairs of memory-only creates already logged */
    uint32_t nmem_logged, nmem_creates;
} agx_d11_dev;

/* ---- identities (N1.3) ---- */
/* creates ident `initial` (a freshly zeroed struct filled by the caller from res) in res: OWN / SUB / OPENED as N1.3 decides, makes it resident (F9), registers it with the core.  0 = ok, negative = refused (logged) */
int  agx_d11_ident_create(agx_d11_dev *dev, agx_d11_res *res, agx_d11_ident *initial);
/* N1.4: a slot of class `bc` took (+1) or dropped (-1) a binding of res */
void agx_d11_bind_note(agx_d11_res *res, uint32_t bc, int delta);
/* every rename / rotate of res (N1.4): re-dirties the bindings that follow the identity.  Defined by T2/T3 (it needs the state shadow); declared here because T1 / T4 call it. */
struct agx_d11_ctx;
void agx_d11_res_ident_changed(struct agx_d11_ctx *ctx, agx_d11_res *res);

/* ---- the dynamic chunk allocator (N1.5): 256-byte aligned suballocation of `size` bytes into *ident (a SUB identity from the free list).  0 = ok */
int  agx_d11_sub_alloc(agx_d11_dev *dev, uint64_t size, agx_d11_ident **ident);

/* 147: D3D11 render / depth identities keep their VA for life, but generator v1 builds a pass with a depth plane only for a target at the layout VA (AGX_GEN1_RT_VA, the plane right behind it:
 * AGX UNRESOLVED(rt-placement)).  Called when a render target and a depth view are bound together: moves the identity (CPU copy of the raw bytes, a rename with data) of whatever holds
 * the layout VA away, then the pair's own identities onto it.  Only plain OWN CPU-visible idle targets move; anything else (shared, opened, primary, GPU-only, mapped) stays where it is
 * and the generator's refusal stands as before.  Returns the number of identities moved. */
int  agx_d11_place_pass(agx_d11_dev *dev, agx_d11_res *rt, agx_d11_res *ds);
/* 149: 1 when agx_d11_place_pass would move rt or ds (the caller takes the pending clears of the pair out of the open list first and records them again on the moved identities) */
int  agx_d11_place_wanted(agx_d11_dev *dev, agx_d11_res *rt, agx_d11_res *ds);

/* ---- retirement (N1.10): queue an identity for freeing once use_list != open && fence_done(busy_fence); drained at every flush and wait */
void agx_d11_dev_retire(agx_d11_dev *dev, agx_d11_ident *ident);
/* VIDGPU: `n` bytes of `data` in a stage identity at an `align`-aligned address (stage->va + *off); retire it after recording.  0, or -1 */
int  agx_d11_stage_bytes(agx_d11_dev *dev, const void *data, uint32_t n, uint32_t align, agx_d11_ident **stage, uint32_t *off);
/* P9HANG round 20: the clear of rectangles (none = the whole level) of a GPU-only texture by the copy pass from one staging texel; 0 = recorded, -1 = no copy-pass form */
int agx_d11_gpu_only_fill(agx_d11_dev *d, agx_d11_ident *id, uint64_t va, uint32_t w, uint32_t h, uint32_t dxgi, const uint8_t pat[16], uint32_t elem, const agx_rect *rects, uint32_t nrects);
void agx_d11_dev_retire_drain(agx_d11_dev *dev);


/* =====================================================================================================
 * T1 additions: the portable resource API the DDI wrappers (agxumd_ddi_d3d11.c) call.  HRESULT values are returned as int32 (0 = S_OK).
 * ===================================================================================================== */
#define AGX_D11_E_INVALIDARG      ((int32_t)0x80070057)
#define AGX_D11_E_OUTOFMEMORY     ((int32_t)0x8007000E)
#define AGX_D11_E_FAIL            ((int32_t)0x80004005)
#define AGX_D11_ERR_WASSTILLDRAWING ((int32_t)0x887B0001)

/* D3D10DDIRESOURCE_TYPE / D3D10_DDI_USAGE / D3D10_DDI_BIND_* / D3D10_DDI_CPU_ACCESS / MISC / MAP values (d3d10umddi.h; the wrapper asserts them) */
#define AGX_D11_USAGE_DEFAULT 0u
#define AGX_D11_USAGE_IMMUTABLE 1u
#define AGX_D11_USAGE_DYNAMIC 2u
#define AGX_D11_USAGE_STAGING 3u
#define AGX_D11_BIND_VB 0x1u
#define AGX_D11_BIND_IB 0x2u
#define AGX_D11_BIND_CB 0x4u
#define AGX_D11_BIND_SRV 0x8u
#define AGX_D11_BIND_SO 0x10u
#define AGX_D11_BIND_RT 0x20u
#define AGX_D11_BIND_DS 0x40u
#define AGX_D11_BIND_PRESENT 0x80u
#define AGX_D11_BIND_UAV 0x100u
#define AGX_D11_BIND_DECODER 0x200u   /* D3D11_DDI_BIND_DECODER (d3d10umddi.h): AVDDDI, an NV12 decoder output array (planar 3) */
#define AGX_D11_MISC_SHARED 0x2u
/* DDI MiscFlags (d3d10umddi.h D3D10_DDI_RESOURCE_MISC_FLAG), NOT the API D3D11_RESOURCE_MISC_* values; tiled / tile pool / protected are refused (N1.3) */
#define AGX_D11_MISC_TILED 0x4000u           /* D3DWDDM1_3DDI_RESOURCE_MISC_TILED */
#define AGX_D11_MISC_TILE_POOL 0x8000u       /* D3DWDDM1_3DDI_RESOURCE_MISC_TILE_POOL */
#define AGX_D11_MISC_HW_PROTECTED 0x10000u   /* D3DWDDM2_0DDI_RESOURCE_MISC_HW_PROTECTED */
#define AGX_D11_MISC_DISPLAYABLE_SURFACE 0x20000u   /* D3DWDDM2_0DDI_RESOURCE_MISC_DISPLAYABLE_SURFACE: what DWM sets on its swap-chain buffers; accepted */
#define AGX_D11_MAP_READ 1u
#define AGX_D11_MAP_WRITE 2u
#define AGX_D11_MAP_READWRITE 3u
#define AGX_D11_MAP_WRITE_DISCARD 4u
#define AGX_D11_MAP_WRITE_NOOVERWRITE 5u
#define AGX_D11_MAP_FLAG_DONOTWAIT 0x00100000u
#define AGX_D11_COPY_NO_OVERWRITE 1u
#define AGX_D11_COPY_DISCARD 2u

/* what CreateResource hands over, in portable form (the wrapper reads pMipInfoList[0] for width / height / depth; a buffer's byte width is width) */
struct agx_d11_primary_in;
/* the layout of D3D10DDI_SUBRESOURCE_UP (pSysMem, SysMemPitch, SysMemSlicePitch); the wrapper asserts it */
typedef struct agx_d11_init { const void *data; uint32_t row_pitch, slice_pitch; } agx_d11_init;
typedef struct agx_d11_create {
    uint32_t dim, usage, bind, cpu_access, misc, dxgi_format, byte_stride;
    uint32_t width, height, depth, mips, array, samples;
    void *rt_resource;                         /* hRTResource.handle */
    const void *init_data; uint32_t init_row_pitch, init_slice_pitch;   /* pInitialDataUP[0] (NULL = none) */
    uint32_t is_primary;                       /* T4: the eligible scan-out branch of N1.8 (LinearRT, PRIMARY, layout VA); 0 for every resource T1 creates by itself */
    uint32_t vidpn_source, driver_flags, mode_refresh;   /* T4 bookkeeping, stored in res */
    const struct agx_d11_primary_in *primary;  /* non-NULL: CreateResource carried a pPrimaryDesc; agx_d11_primary_create decides scan-out vs NO_SCANOUT and creates the identity */
    uint32_t *driver_flags_out;                /* with primary: DriverFlags for pPrimaryDesc */
    const struct agx_d11_init *init_all;       /* GG1: pInitialDataUP as the DDI gives it (all subresources, s = level + layer * mips; a 3-D texture has one per level); NULL = none.  Only a MEMORY identity consumes it here */
    uint32_t ninit;
    uint32_t no_layout_va;                     /* VIDGPU: a compressed render-target allocation takes a VA VidMm chooses, not the layout VA every render target of the process starts at (NV12 plane children: no rt_resource, so the layout VA is never "taken" and a plane would alias the next render target) */
} agx_d11_create;

typedef struct agx_d11_box { int32_t left, top, front, right, bottom, back; } agx_d11_box;
typedef struct agx_d11_mapped { void *data; uint32_t row_pitch, depth_pitch; } agx_d11_mapped;

/* device */
void agx_d11_dev_init(agx_d11_dev *d, agx_d3d11_dev *dev, agx_front *front, agx_kmt *k, agx_kmt_ctx *kctx, agx_d3d11_log_fn log);
/* N1.10 DestroyDevice: flush, wait for the last fence, drain every retired identity, free the chunks and the cached structs.  Needs d->ctx. */
void agx_d11_dev_fini(agx_d11_dev *d);
/* idle (N1.6): not touched by the open list and its busy fence has passed */
int  agx_d11_ident_idle(agx_d11_dev *d, const agx_d11_ident *id);
int  agx_d11_fence_done(agx_d11_dev *d, uint64_t fence);
/* the rows / pitch / size rules of N1.3 (exported for the host tests and T4): 0 = ok, else *why */
/* GG1: *mem_only = 1 when the shape has no GPU path and the result is the LINEAR memory-only layout of agx_layout (*why then names the reason).  Every valid description gets rc 0; only an unknown dimension, a
 * tiled / protected resource, an extent outside 1..16384, a format agx_fmt has no record of (planar video / UNKNOWN), a primary without a LinearRT size and a zero buffer are refused */
int  agx_d11_resource_sizes(const agx_d11_res *r, uint32_t *layout, uint32_t *pitch, uint64_t *size, uint32_t *linrt, int *fixed, uint64_t *fixed_va, const char **why, int *mem_only);

/* resources */
#define AGX_D11_RES_BYTES ((uint32_t)sizeof(agx_d11_res))      /* CalcPrivateResourceSize / CalcPrivateOpenedResourceSize */
/* CreateResource (N1.3): fills *res (zeroed by the callee) and creates its first identity, then writes pInitialDataUP.  0, or an HRESULT; every refusal is logged with its reason */
int32_t agx_d11_res_create(agx_d11_dev *d, agx_d11_res *res, const agx_d11_create *c);
/* OpenResource (N1.9): `priv` = the creator's agx_alloc_priv bytes (allocation level, else resource level), kmt_handle = pOpenAllocationInfo2[0].hAllocation */
int32_t agx_d11_res_open(agx_d11_dev *d, agx_d11_res *res, void *rt_resource, const void *priv, uint32_t priv_size, uint64_t kmt_handle);
void agx_d11_res_opened_format(agx_d11_res *res, uint32_t fmt);   /* round 22: an opened R8_UNORM named A8_UNORM by a view / copy partner is A8 */
/* DestroyResource (N1.10): the identities go to the retire FIFO */
void agx_d11_res_destroy(agx_d11_dev *d, agx_d11_res *res);
/* GG6G2: copy n bytes at byte off of an identity to dst through its CPU view (the prerast heap's result blocks); 0, or -1 without a CPU view / out of range */
int agx_d11_ident_read(agx_d11_dev *d, agx_d11_ident *id, uint64_t off, void *dst, uint32_t n);
/* Map family (N1.6): one body for ResourceMap / Dynamic*Map* / StagingResourceMap; flags = AGX_D11_MAP_FLAG_*.  0, AGX_D11_ERR_WASSTILLDRAWING (DONOTWAIT, after the flush) or AGX_D11_E_INVALIDARG */
int32_t agx_d11_map(agx_d11_dev *d, agx_d11_res *res, uint32_t sub, uint32_t type, uint32_t flags, agx_d11_mapped *out);
int32_t agx_d11_unmap(agx_d11_dev *d, agx_d11_res *res, uint32_t sub);
/* UpdateSubresourceUP / UpdateSubresource1 / DefaultConstantBufferUpdateSubresourceUP (N1.6 paths A / B / C); box NULL = the whole subresource */
int32_t agx_d11_update(agx_d11_dev *d, agx_d11_res *res, uint32_t sub, const agx_d11_box *box, const void *src, uint32_t row_pitch, uint32_t depth_pitch, uint32_t copy_flags);
/* RotateResourceIdentities (N1.7), the portable body: r[i] takes the identity of r[i + 1], the last takes r[0]'s old one; no flush.  Refuses a mismatched description or a mapped resource */
int32_t agx_d11_rotate_idents(agx_d11_dev *d, agx_d11_res *const *r, uint32_t n);
/* GG1: 1 when the resource's current identity is a MEMORY identity (a texture with no GPU path) */
/* GG5SPEC U1: the element size of a buffer view: raw -> 4; a view format wins (a typed view of a structured buffer counts the format's elements); else the structure stride; else 4 */
uint32_t agx_d11_buf_elem_bytes(const agx_d11_res *r, uint32_t dxgi_format, int raw);
uint32_t agx_d11_typeless_store(uint32_t dxgi);                  /* TYPELESS: the typed member a typeless colour / block texture is stored as; 0 = none */
int agx_d11_typeless_view_ok(uint32_t store, uint32_t view);     /* TYPELESS: a view of `view` reads / writes the storage of `store` in place */
static inline int agx_d11_res_memonly(const agx_d11_res *r) { return r && r->cur && r->cur->gpu_class == AGX_D11_GPU_MEMORY; }
/* GG2C3: 1 when the current identity is a GPU-tiled texture (AGX_GG_TEXGPU); "cpuside" = a texture whose bytes the CPU paths (copy / update / initial data) write through its own layout: memory-only or tiled */
static inline int agx_d11_res_tiled(const agx_d11_res *r) { return r && r->cur && r->cur->tiled; }
/* UAVFIX: a UAVTEX identity (GG5T T.4) is CPU-side too: it was a memory-only texture before the bit, its formats (R32_UINT / SINT, R16G16_UINT, R8G8B8A8_UINT ...) have no regular texture path, and its
 * LINEAR layout (`lay`) is what the CPU paths write.  Without this its initial data went through agx_d11_update's regular texture branch (E_INVALIDARG for R32_SINT: test_uav_load's "hang" was that device
 * removal) and its readback copies were skipped (test_clear_image_unordered_access_view) */
static inline int agx_d11_res_uavtex(const agx_d11_res *r) { return r && r->cur && r->cur->uavtex; }
static inline int agx_d11_res_cpuside(const agx_d11_res *r) { return r && r->cur && (r->cur->gpu_class == AGX_D11_GPU_MEMORY || r->cur->tiled || r->cur->uavtex || r->cur->l3d); }
/* LAYOUT3D: the current identity is a codec-side rtview allocation (agx_d11_ident.l3d) */
static inline int agx_d11_res_l3d(const agx_d11_res *r) { return r && r->cur && r->cur->l3d; }
/* RTVFIX3: the 3-D views of a codec allocation keep their range (LAYOUT3D) */
static inline int agx_d11_res_l3d_views(const agx_d11_res *r) { return agx_d11_res_l3d(r); }
/* GG1: ResourceCopy / ResourceCopyRegion / ResourceConvert* when a side is a MEMORY identity: a CPU copy through both layouts.  `whole` = every subresource.  Returns 1 = handled (copied, or skipped and logged
 * because the other side has no CPU form), 0 = neither side is a MEMORY identity (the caller takes the GPU path).  Never a device error. */
void agx_d11_rtview_raw_log(agx_d11_dev *d, agx_d11_res *r, const char *when);   /* GENMIPS3: one log line per level of an rtview chain (raw data / tag summary); only with AGX_GG_GENMIPS and a log */
int  agx_d11_copy_mem(agx_d11_dev *d, agx_d11_res *dst, uint32_t dsub, uint32_t dx, uint32_t dy, uint32_t dz, agx_d11_res *src, uint32_t ssub, const agx_d11_box *box, int whole);
/* GG1: CPU fill of one level / layer / 3-D slice of a MEMORY resource with the packed element `pat` (elem bytes = the resource format's element size); rects (NULL / 0 = the whole level) in texels.  0 = filled, -1 = not possible */
int  agx_d11_mem_genmips3d(agx_d11_dev *d, agx_d11_res *res, uint32_t first, uint32_t last);   /* GENMIPS3D: CPU 2x2x2 box filter of a 4 x u8 Texture3D chain, levels first+1 .. last; 0 = done, -1 = refused */
int  agx_d11_mem_fill(agx_d11_dev *d, agx_d11_res *res, uint32_t level, uint32_t layer, uint32_t z, const uint8_t *pat, uint32_t elem, const agx_rect *rects, uint32_t nrects);
/* NV12 (AGX_GG_NV12PLANES): the planar parent.  create: 1 = not an NV12 case (the caller takes the regular path), 0 / negative = done.  plane: the child of a planar DEFAULT parent (NULL otherwise).  The ops are
 * the DDI's ResourceUpdateSubresourceUP / CopyResource / CopyRegion / StagingResourceMap of a planar parent; copy takes the front's immediate context for the plane copies */
int32_t agx_d11_nv12_create(agx_d11_dev *d, agx_d11_res *res, const agx_d11_create *c);
agx_d11_res *agx_d11_nv12_plane(agx_d11_res *r, uint32_t plane_slice);
/* NV12LIN: a plane view of kind RTV / UAV is about to be made: a plane that was created plain linear takes its render-target class now (new identity, the rows carried over).  0 = ready / nothing to do, negative = failed */
int32_t agx_d11_nv12_plane_rt(agx_d11_dev *d, agx_d11_res *plane);
/* AVDDDI: one slice of a decoder array (planar 3): where the AVD writes it.  0 = filled, -1 = not a decoder array / slice out of range */
typedef struct agx_d11_decsurf {
    uint32_t id, slice, width, height, pitch;   /* id = the array's dec_id */
    uint64_t va, uv_off, bytes;                 /* luma at va, CbCr at va + uv_off, bytes = pitch * align32(h) * 3 / 2 */
} agx_d11_decsurf;
int agx_d11_decsurf_get(const agx_d11_res *r, uint32_t slice, agx_d11_decsurf *out);
/* the CPU pointer of the whole array allocation (locked until agx_d11_decsurf_unlock), after the decode jobs that write `slice` finished (0xffffffff = every slice) */
int32_t agx_d11_decsurf_lock(agx_d11_dev *d, agx_d11_res *r, uint32_t slice, const uint8_t **base);
void agx_d11_decsurf_unlock(agx_d11_dev *d, agx_d11_res *r);
/* AVDDDI: the CPU bytes of the current identity of a buffer resource (a decoder buffer the app wrote through Map), valid until agx_d11_buf_cpu_end.  0 = *p set */
int32_t agx_d11_buf_cpu(agx_d11_dev *d, agx_d11_res *r, const uint8_t **p, uint32_t *bytes);
void agx_d11_buf_cpu_end(agx_d11_dev *d, agx_d11_res *r);
int32_t agx_d11_nv12_copy_dec(agx_d11_dev *d, agx_d11_res *dst, uint32_t dx, uint32_t dy, agx_d11_res *src, uint32_t sslice, const agx_d11_box *box);
int32_t agx_d11_nv12_update(agx_d11_dev *d, agx_d11_res *res, const agx_d11_box *box, const void *src, uint32_t row_pitch);
int32_t agx_d11_nv12_map(agx_d11_dev *d, agx_d11_res *res, uint32_t type, agx_d11_mapped *out);
int32_t agx_d11_nv12_copy(agx_d11_dev *d, struct agx_d11_ctx *ctx, agx_d11_res *dst, uint32_t dx, uint32_t dy, agx_d11_res *src, const agx_d11_box *box);
/* ResourceIsStagingBusy */
int  agx_d11_is_staging_busy(agx_d11_dev *d, agx_d11_res *res);

#endif /* AGXUMD_D11RES_H */
