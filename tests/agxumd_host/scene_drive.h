// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* scene_drive.h - the "application" of the parity tests: records one of the s3 batch scenes (data/s3_scenes.h) through the UMD front layer, entry point by entry point in the
 * order a D3D12 application's calls arrive at the DDI (CreatePipelineState x pipelines, a vertex / index heap written through a lock, OMSetRenderTargets, ClearRenderTargetView,
 * ClearDepthStencilView, RSSetViewports, IASetPrimitiveTopology, IASetVertexBuffers, IASetIndexBuffer, SetPipelineState per draw, Draw / DrawIndexed, Close).
 * Test tooling: lives next to the tests, not in the UMD. */
#ifndef SCENE_DRIVE_H
#define SCENE_DRIVE_H

#include <stddef.h>
#include <stdint.h>
#include "agxumd_front.h"
#include "agxumd_kmt_fake.h"
#include "agxumd_scene_json.h"
#include "data/s3_scenes.h"

typedef struct sd_fixture {
    const s3_scene_def *def;
    agx_kmt *k;
    agx_front *front;
    agx_flist fl;
    agx_front_shader svs, sps;
    agx_kmt_alloc rt, dep, heap, tex, upload;               /* the render target, the depth target, the CPU visible heap holding the vertices (and indices) */
    agx_target tgt, dsv;
    agx_kmt_alloc rtx[7];                      /* CAPTURE-G-GEN 10 (sd_mrt): colour targets 1..7 */
    agx_target tgts[8];                        /* every colour target of the pass (tgts[0] = tgt) */
    uint64_t ib_va;
    agx_scene *sc;                             /* the scene of pass 0 (agx_front_scene) */
    int fl_live, ok;
    char why[400];
} sd_fixture;

/* Target override of the size tests (agx-rtsize): all zero = the 64x64 RGBA8 target of the s3 batch.  Set before sd_open: the colour target and its allocation take the size / format (the
 * allocation size and the depth VA follow the size rules agx_gen1_rt_size / agx_gen1_depth_va), the viewport of the scene is scaled from 64x64 to the new size. */
typedef struct sd_target_override { uint32_t width, height, dxgi_format; } sd_target_override;
extern sd_target_override sd_override;
/* RTVFIX: non-NULL = the colour target is this view of an allocation of view->alloc_bytes (set sd_override to the level's extent); NULL = the plain target */
extern const agx_rtview *sd_rtv;
extern int sd_pitch0;

/* agx-load: 1 = the pass does not clear the colour target (the list has no ClearRenderTargetView before the draws): loadAction = Load */
extern int sd_load;

/* CAPTURE-G-GEN 10: 2..8 = the pass has that many RGBA8 colour targets of the scene's size (target k at sd_mrt_va[k] when non-zero, else rt_va + 0x10000 k: py's layout RT_COLOR0..n-1 for a 64x64
 * target), every one cleared to the scene's clear colour (sd_mrt_vary: + 0.125 k in red, so the clear words of the targets differ), the pipelines with that many RGBA8 formats; 0 / 1 = one target */
extern int sd_mrt, sd_mrt_vary;
extern uint64_t sd_mrt_va[8];

/* Texture override of the texture tests (agx-tex): on = the sampled texture of a textured rung has this format / size / mip chain and the sampler this D3D12 filter / address mode, the upload bytes are the
 * rule pattern (rgba8) or py texstate hash_bytes (the other formats).  All zero = the batch's 16x16 RGBA8, 5 levels, point, clamp. */
typedef struct sd_tex_override { int on; uint32_t dxgi, w, h, levels, filter, addr; } sd_tex_override;
extern sd_tex_override sd_tex;

/* Depth-state override of the depth tests (agx-depth): on = every pipeline object k takes depth_enable / depth_write / depth_func (D3D12DDI_COMPARISON_FUNC 1..8) from [k] (k < 4), and the
 * list differs in the way the fields say: no_clear = no ClearDepthStencilView call (depth load), dsv_dxgi = the DXGI format the depth target / pipelines carry (0 = D32_FLOAT), stencil = stencil
 * test enabled in the depth-stencil state.  All zero = the s3 batch's own states (LESS, write).  The scene's JSON then differs from the batch's file (the parity gate skips that equality). */
typedef struct sd_depth_override {
    int on, no_clear, stencil;
    uint32_t dsv_dxgi;
    uint32_t enable[4], write[4], func[4];
    /* CAPTURE-G-GEN 9: with `stencil`, pipeline k's faces (func, fail, depth fail, pass: D3D12 numbers; 0 = the defaults ALWAYS / KEEP) and masks (0 = 0xff); clear_stencil = the clear flags
     * take AGX_CLEAR_STENCIL with value sclear; sref[i] = OMSetStencilRef before draw i (i < 8) */
    uint32_t face[4][2][4], rmask[4], wmask[4];
    int clear_stencil;
    uint32_t sclear, sref[8];
    int ro_depth;                              /* G4A S3: the DSV is a read-only depth view (agx_target.ro_depth) */
} sd_depth_override;
extern sd_depth_override sd_depth;

/* LINES.md: non-zero = every draw of the list takes this AGX_TOPO_* (and the pipelines the matching D3D12DDI_PRIMITIVE_TOPOLOGY_TYPE: 2 line, 3 triangle); 0 = triangle list */
extern int sd_topology;
/* LINES.md: non-zero = draws 1.. take this AGX_TOPO_* instead (a pass that mixes primitive classes; the pipelines stay of sd_topology's type) */
extern int sd_topology2;
extern int sd_front_ccw;                /* G7IMPLA2: the rasterizer state's FrontCounterClockwise of every pipeline */
/* per-draw index buffers: non-zero = an indexed draw of six indices is two draws of three; 1 = the second draw's index buffer is another view of the heap buffer (+6 bytes), 2 = the same buffer */
extern int sd_idx_split;

/* Opens the fixture: kmt fake, front (cfg may carry a template / cache / pack registry), the target allocations at rt_va / depth_va (0 = no depth), the heap, the pipelines (the
 * shaders are looked up by the hash of their stand-in bytes: the name text of the batch's shader table; when the front has no generator they are made by hand with that key),
 * the recorded and closed list, and the scene struct.  0, or -1 with a reason in fx->why. */
int sd_open(sd_fixture *fx, const s3_scene_def *def, const agx_front_config *cfg, uint64_t rt_va, uint64_t depth_va);
void sd_close(sd_fixture *fx);

/* the writer's context for this fixture (reads the heap, names the shaders) */
void sd_json_ctx(sd_fixture *fx, agx_scene_json_ctx *jc);

#endif
