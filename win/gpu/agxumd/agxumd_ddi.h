// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_ddi.h - driver objects behind the D3D12 DDI handles, and the helpers the generated stubs call.
 * Every D3D12DDI_H* handle is a pointer to driver memory the runtime allocated with the size the matching
 * pfnCalcPrivate*Size returned; we construct the object in place (pDrvPrivate) and destroy it in place. */
#ifndef AGXUMD_DDI_H
#define AGXUMD_DDI_H

#include "agxumd_win.h"
#include "agxumd_cmd.h"
#include "agxumd_kmt.h"
#include "agxumd_shader.h"
#include "agxumd_front.h"
#include "agxumd_bind.h"
#include "agxumd_d3d11.h"

/* The one DDI version this driver reports (see UMD-REPORT.md): 0052 = interface R5, build 2. */
#define AGX_DDI_SUPPORTED   D3D12DDI_SUPPORTED_0052
#define AGX_DDI_INTERFACE   D3D12DDI_INTERFACE_VERSION_R5

/* AGX_UMD_USC_EXEC_BASE (shader window base requested at context creation) = 2^40 now lives in agx_submit_abi.h.
 * OPEN(chosen by the KMD? must be 4 GiB aligned). */

#define AGX_MAGIC(a, b, c, d) ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define AGX_MAGIC_ADAPTER   AGX_MAGIC('A', 'D', 'P', '1')
#define AGX_MAGIC_DEVICE    AGX_MAGIC('D', 'E', 'V', '1')
#define AGX_MAGIC_HEAP      AGX_MAGIC('H', 'E', 'P', '1')
#define AGX_MAGIC_RESOURCE  AGX_MAGIC('R', 'E', 'S', '1')
#define AGX_MAGIC_QUEUE     AGX_MAGIC('Q', 'U', 'E', '1')
#define AGX_MAGIC_POOL      AGX_MAGIC('P', 'O', 'L', '1')
#define AGX_MAGIC_RECORDER  AGX_MAGIC('R', 'E', 'C', '1')
#define AGX_MAGIC_LIST      AGX_MAGIC('L', 'S', 'T', '1')
#define AGX_MAGIC_PSO       AGX_MAGIC('P', 'S', 'O', '1')
#define AGX_MAGIC_SHADER    AGX_MAGIC('S', 'H', 'D', '1')
#define AGX_MAGIC_ROOTSIG   AGX_MAGIC('R', 'S', 'G', '1')
#define AGX_MAGIC_DESCHEAP  AGX_MAGIC('D', 'H', 'P', '1')
#define AGX_MAGIC_FENCE     AGX_MAGIC('F', 'N', 'C', '1')
#define AGX_MAGIC_STATE     AGX_MAGIC('S', 'T', 'A', '1')
#define AGX_MAGIC_DESC      0x31435344u /* "DSC1": first dword of a descriptor slot that was written */

typedef struct agx_stub_obj { uint32_t magic; uint32_t pad[3]; } agx_stub_obj;   /* what CalcPrivate*Size of a stub returns */

typedef struct agx_adapter {
    uint32_t magic;
    D3D12DDI_HRTADAPTER hRTAdapter;
    const D3DDDI_ADAPTERCALLBACKS *cb;
} agx_adapter;

typedef struct agx_device {
    uint32_t magic;
    agx_adapter *adapter;
    D3D12DDI_HRTDEVICE hRTDevice;
    const D3DDDI_DEVICECALLBACKS *kt;                          /* callbacks that enter the kernel */
    const D3D12DDI_CORELAYER_DEVICECALLBACKS_0050 *um;         /* callbacks that stay in user mode */
    UINT interface_version;
    uint64_t swap_va_next;                                       /* agx-p1: next free VA of the swapchain window (AGX_GEN1_SWAP_VA_BASE..END), bump, 0 = not started */
    agx_kmt *kmt;
    agx_front *front;                                          /* the portable layer behind the DDI (agxumd_front.h) */
    volatile LONG next_id;                                     /* identities for root signatures / PSOs / resources (nonzero) */
    volatile LONG dropped_submits;                             /* ExecuteCommandLists lists not submitted (refused or not generated) */
} agx_device;

typedef struct agx_heap {
    uint32_t magic;
    agx_device *dev;
    agx_kmt_alloc alloc;
    int has_alloc;
    D3D12DDI_HRTRESOURCE rt;
    UINT64 byte_size;
    D3D12DDI_CPU_PAGE_PROPERTY cpu_page;
    int mapped;
    int opened;                    /* OpenHeapAndResource: the allocation is another device's, mapped here; the runtime owns its handle */
    unsigned heap_flags;           /* DISPLAY.md 19 (132): D3D12DDI_HEAP_FLAGS of the heap as the runtime created it (0x10 PRIMARY = a scan-out surface), for the Present log */
    int gpu_only;                  /* swap2: no CPU view (a shared swapchain target VidMm refused as CpuVisible): never locked, no readback decode, the KMD pre-fills it */
} agx_heap;

typedef struct agx_resource {
    uint32_t magic;
    agx_device *dev;
    agx_heap *heap;
    UINT64 offset;                 /* inside the heap */
    UINT64 gpu_va;
    D3D12DDI_RESOURCE_TYPE type;
    DXGI_FORMAT format;
    UINT64 width;
    UINT height;
    UINT pitch_bytes;              /* textures: row pitch; buffers: 0 */
    UINT64 size_bytes;
    uint32_t layout;               /* AGX_LAYOUT_*: a 64x64 render target is the template's compressed target */
    UINT mip_levels;               /* sampled one-slice textures: levels of the linear chain of the allocation (agx_gen1_mip_offset); 0 / 1 = level 0 only */
    UINT array_size;               /* section 16: slices of a 2-D array texture (linear, slice s at s * pitch * height); 0 / 1 = a plain 2-D texture */
    D3D12DDI_RESOURCE_FLAGS_0003 flags;
    UINT32 id;
    uint32_t linrt;                /* DISPLAY.md 12.9 (LinearRT): a render target made LINEAR (pitch_bytes rows, no tag plane) for scan-out; layout is AGX_LAYOUT_LINEAR */
} agx_resource;

typedef struct agx_queue {
    uint32_t magic;
    agx_device *dev;
    D3D12DDI_HRTCOMMANDQUEUE rt;
    agx_kmt_ctx *ctx;
    D3D12DDI_COMMAND_QUEUE_FLAGS flags;
    UINT64 submitted;
    /* AVD-WDDM.md B2: a VIDEO_DECODE queue with VideoDecode on is a context on node 1 (AVD); the jobs ride in the private data of a dummy DMA buffer */
    int avd;                       /* 1: ctx is a node-1 context */
    agx_kmt_alloc vdma;            /* the dummy DMA buffer (4 KiB) of its submissions */
    uint8_t *vjob;                 /* AGXUMD_AVD_JOB_PRIV_MAX bytes: the job being built */
    struct agx_vdec_frame *vframe; /* scratch of agx_vdec_h264_frame */
    UINT64 vjobs, vrefused;
} agx_queue;

typedef struct agx_pool { uint32_t magic; agx_device *dev; } agx_pool;
typedef struct agx_recorder { uint32_t magic; agx_device *dev; agx_pool *target; } agx_recorder;

typedef struct agx_cmdlist {
    uint32_t magic;
    agx_device *dev;
    D3D12DDI_HRTCOMMANDLIST rt;
    D3D12DDI_COMMAND_LIST_TYPE type;
    agx_recorder *recorder;
    agx_flist fl;                  /* the IR, the state capture and the refusals (portable) */
    int error_reported;
    const struct agx_rootsig *cur_root;   /* the graphics root signature in force (root CBVs are resolved to b registers through its layout) */
    const struct agx_rootsig *cur_croot;  /* the compute root signature in force (COMPUTE.md: arguments are resolved to kernel slots at Dispatch) */
    int video;                     /* VIDEO.md step 2: 0 = a 3D list, 1 = a video-decode list, 2 = a video-process list (agxumd_ddi_video.c) */
    agx_video_blit *vops;          /* the ProcessFrames of a video-process list, executed on the CPU by its queue */
    uint32_t nvops, capvops;
    struct agx_vdec_rec *vrecs;    /* AVD-WDDM.md B2: the DecodeFrame calls of a video-decode list, turned into node-1 jobs by its queue at ExecuteCommandLists */
    uint32_t nvrecs, capvrecs;
    /* INTEGRATION.md 102: a bundle (D3D12DDI_COMMAND_LIST_TYPE_BUNDLE) records its DDI calls (agx_bcall, agxumd_ddi_list.c); ExecuteBundle replays them into the direct list */
    int bundle;
    struct agx_bcall *bcalls;
    uint32_t nbcalls, capbcalls;
} agx_cmdlist;

/* INTEGRATION.md 102: CreateCommandSignature: one argument (DRAW, DRAW_INDEXED or DISPATCH) and the record stride */
#define AGX_MAGIC_CMDSIG AGX_MAGIC('C', 'S', 'G', '1')
typedef struct agx_cmdsig { uint32_t magic; uint32_t type; uint32_t stride; } agx_cmdsig;
void agx_bundle_free(agx_cmdlist *l);

typedef struct agx_shader {
    uint32_t magic;
    agx_device *dev;
    agx_front_shader fs;           /* stage, copy of the runtime's bytes, hash */
} agx_shader;

#define AGX_ROOTSIG_MAX_STATIC 8u
/* nstat / stat_reg / stat_smp: the static samplers of space 0 and register 0..15 (the pixel sampler arrays are indexed by the s register); they are set at SetGraphicsRootSignature */
typedef struct agx_rootsig { uint32_t magic; uint32_t id; UINT num_params; UINT num_static_samplers; UINT flags; agx_bind_layout bind; agx_cd_sig cd; int cd_ok; uint32_t nstat; uint32_t stat_reg[AGX_ROOTSIG_MAX_STATIC]; agx_sampler_desc stat_smp[AGX_ROOTSIG_MAX_STATIC]; } agx_rootsig;

typedef struct agx_pso {
    uint32_t magic;
    agx_device *dev;
    uint32_t id;
    agx_shader *vs, *ps;
    agx_rootsig *root;
    D3D12DDI_PRIMITIVE_TOPOLOGY_TYPE topology_type;
    UINT num_rt;
    DXGI_FORMAT rtv_format[8];
    int is_compute;                /* a compute pipeline; cs_id = its id in the front's compute registry (0: the compiler refused it or none is built in: a dispatch with it is refused) */
    uint32_t cs_id;
} agx_pso;

/* maps the portable layer's error classes to HRESULTs; list error callback of the runtime */
HRESULT agx_front_err_to_hr(int agx_front_err);

typedef struct agx_descriptor {    /* 128 bytes, the same for every heap type */
    uint32_t magic;                /* AGX_MAGIC_DESC when written */
    uint32_t kind;                 /* AGX_DESC_* */
    agx_resource *res;             /* RTV / DSV / SRV: the resource; sampler: NULL */
    uint32_t format;               /* the view's DXGI format (0 = the resource's) */
    uint32_t mip;
    union {
        struct { uint32_t mip_levels, most_detailed_mip, swizzle, array_size, first_slice, null_view, is_array; } srv;   /* swizzle = Shader4ComponentMapping; array_size > 1 = a Texture2DArray view of that many slices from first_slice (section 16, INTEGRATION.md 100); null_view: a view the texture path cannot build, sampled as zeros */
        agx_sampler_desc smp;                                              /* CreateSampler's description, as given */
        struct { uint64_t gpu_va; uint32_t size_bytes; } cbv;              /* CreateConstantBufferView: BufferLocation, SizeInBytes */
        agx_uav uav;                                                       /* CreateUnorderedAccessView (agxumd_d3d11.h) */
        struct { uint64_t gpu_va, size_bytes; uint32_t stride, raw; } bsrv;   /* AGX_DESC_BSRV: a buffer SRV (structured / raw), the address of its first element and the bytes it covers */
        uint8_t raw[104];                                                  /* pads the descriptor to 128 bytes */
    } u;
} agx_descriptor;
typedef char agx_descriptor_size_is_128[sizeof(agx_descriptor) == 128 ? 1 : -1];
#define AGX_DESC_RTV 1u
#define AGX_DESC_DSV 2u
#define AGX_DESC_SRV 3u
#define AGX_DESC_SAMPLER 4u
#define AGX_DESC_CBV 5u
#define AGX_DESC_UAV 6u
#define AGX_DESC_BSRV 7u

typedef struct agx_descheap {
    uint32_t magic;
    D3D12DDI_DESCRIPTOR_HEAP_TYPE type;
    UINT num;
    UINT flags;
    /* descriptors follow at a 16 byte aligned offset */
} agx_descheap;
#define AGX_DESCHEAP_HDR 16u
typedef char agx_descheap_hdr_fits[sizeof(agx_descheap) <= AGX_DESCHEAP_HDR ? 1 : -1];

#define AGX_MAGIC_QUERYHEAP AGX_MAGIC('Q', 'H', 'P', '1')
typedef struct agx_queryheap { uint32_t magic; uint32_t type; uint32_t count; uint32_t pad; uint64_t ts[1]; } agx_queryheap;   /* ts[count]: the timestamp cells EndQuery(TIMESTAMP) writes at execution (the private size is sized for count) */   /* D3D12DDI_QUERY_HEAP_TYPE, element count: the results are made when ResolveQueryData runs */

typedef struct agx_state_obj { uint32_t magic; uint32_t size; } agx_state_obj;   /* blend/raster/depth/layout: header + copy of the desc */

/* ---- helpers (agxumd_log.c) ---- */
void agx_log(const char *fmt, ...);
void agx_log_open_registry(void);                     /* LOGREG: the HKLM agxumd LogFile value names the log file when AGXUMD_LOGFILE is absent */
BOOL agx_log_enabled(void);                                       /* INTEGRATION.md 028: a line is only formatted when AGXUMD_LOGFILE / AGXUMD_DEBUGSTR / a debugger wants it */
void agx_skip_emit(void);                                         /* TOOLSKIP: the AGXSKIP ledger line (when it moved since the last one), then a flush: device destroy, device error, process detach */
void agx_log_flush(void);                                         /* the buffered file lines are written (ExecuteCommandLists, destroy, process detach) */
void agx_ul_emit(void);                                           /* NATIVE-PERF S0 (agxumd_ledger.h): the AGXPERF ledger line to the LAT3 file, then a flush (no-op with the ledger off, or when nothing moved since the last line) */
void agx_lat3_line(const char *line);                             /* PERF.md section 7: a LAT3 line to its own buffered file (AGXUMD_LATFILE, else %TEMP%\\agxumd-lat3-<pid>.txt) */
void agx_stub_log(const char *name);                              /* logs once per name */
void agx_stub_cmdlist(D3D12DDI_HCOMMANDLIST h, const char *name); /* logs once, sets the list error E_NOTIMPL */
void agx_stub_device(D3D12DDI_HDEVICE h, const char *name);       /* logs once, sets the device error E_NOTIMPL */
void agx_set_device_error(agx_device *d, HRESULT hr);
void agx_set_list_error(agx_cmdlist *l, HRESULT hr);
void agx_list_error_cb(void *user, int agx_front_err);          /* user = agx_cmdlist*; the error callback handed to agx_flist_init */
void agx_front_log_cb(void *user, const char *line);            /* the log callback handed to agx_front_create */
uint32_t agx_next_id(agx_device *d);

/* ---- blob files (agxumd_blob_win.c) ---- */
#define AGX_BLOBS_MAX_PACKS 16u
typedef struct agx_blob_pack { uint64_t vs_key, ps_key; uint8_t *data; size_t len; } agx_blob_pack;
typedef struct agx_blobs { uint8_t *tpl, *shc; size_t tpl_len, shc_len; agx_blob_pack packs[AGX_BLOBS_MAX_PACKS]; uint32_t npacks; } agx_blobs;
void agx_blobs_load(agx_blobs *b);       /* template .rpl, shader cache and the program packs of generator v1 (manifest agxumd_packs.txt): registry value, else next to the DLL; absent = NULL / 0, logged */
void agx_blobs_free(agx_blobs *b);
int agx_shader_mode(void);         /* AGX_RTC_MODE_*: env AGXUMD_SHADER_MODE, else registry ShaderMode (pack | compile | compile-only), default compile; pack when the build has no compiler */
const char *agx_shader_override_dir(void);   /* INTEGRATION.md 013: env AGXUMD_SHADER_OVERRIDE, else registry ShaderOverridePath; "" = off (a static buffer) */
/* SHADERCACHE (AGX_GG_SHADERCACHE): the on-disk cache directory (env AGXUMD_SHADER_DISKCACHE, else registry REG_SZ ShaderDiskCachePath, else %ProgramData%\OpenBoot\agxumd\shadercache), the fallback
 * (%TEMP%\OpenBoot\agxumd\shadercache) and the cap (REG_DWORD ShaderDiskCacheMB, 0 / absent = default).  Strings only: no file is touched here.  Static buffers. */
void agx_shader_disk_cache(const char **dir, const char **fallback, uint64_t *cap_bytes);

/* ---- video (agxumd_ddi_video.c, VIDEO.md step 2) ---- */
int agx_video_enabled(void);                                      /* switch AGXUMD_VIDEO / HKLM\\SOFTWARE\\AgxUmd Video (default 1); 0 = no extended feature VIDEO, the tables of before */
int agx_video_queue_flags(D3D12DDI_COMMAND_QUEUE_FLAGS f);        /* 1 = exactly VIDEO_DECODE, 2 = exactly VIDEO_PROCESS (and video on), else 0 */
int agx_video_decode_enabled(void);                               /* AVD-WDDM.md B2: switch AGXUMD_VIDEODECODE / HKLM\\SOFTWARE\\AgxUmd VideoDecode (default 0 until the node-1 KMD job path exists): 0 = zero profiles (089) */
HRESULT agx_video_queue_open(agx_device *d, agx_queue *q);          /* B2: a VIDEO_DECODE queue's node-1 context (or node 0 with decode off); S_OK / E_FAIL */
void agx_video_queue_close(agx_device *d, agx_queue *q);
void agx_video_list_free(agx_cmdlist *l);                          /* B2: the recorded DecodeFrame calls */
HRESULT agx_video_create_list(agx_device *d, CONST D3D12DDIARG_CREATE_COMMAND_LIST_0040 *a, agx_cmdlist *l, D3D12DDI_HRTCOMMANDLIST rt);
HRESULT agx_video_fill_table(D3D12DDI_TABLE_TYPE t, VOID *pTable, SIZE_T tableSize, D3D12DDI_HRTTABLE hTable);   /* S_FALSE: not a video table */

/* ---- adapter (agxumd_adapter.c) ---- */
extern const DXGI1_4_DDI_BASE_FUNCTIONS g_agx_dxgi_ddi;

/* ---- hand written DDI pieces used across files ---- */
agx_cmdlist *agx_list_from_handle(D3D12DDI_HCOMMANDLIST h);
agx_device *agx_device_from_handle(D3D12DDI_HDEVICE h);
int agx_target_from_cpu_descriptor(D3D12DDI_CPU_DESCRIPTOR_HANDLE h, agx_target *out);       /* a render target view */
int agx_depth_from_cpu_descriptor(D3D12DDI_CPU_DESCRIPTOR_HANDLE h, agx_target *out);        /* a depth stencil view */
int agx_target_from_resource(const agx_resource *r, agx_target *out);

#endif
