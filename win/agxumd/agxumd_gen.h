// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/*
 * agxumd_gen.h - pass generator v0 of the D3D12 user-mode driver: a TEMPLATE INSTANTIATOR.  Portable C (libc + the core's pure replay code), no Windows headers.
 *
 * HONESTY FIRST.  This is NOT the ported generator.  It takes a render-pass template (an agxgen AGXRPL01 container: segments of GPU memory, relocation
 * sites, the 0x9d0-byte user block) and places it at GPU VAs through the kmt interface, then writes a short, listed set of D3D12-side inputs over it:
 *   - the vertex data (3 vertices x 48 bytes) into the template's inline buffer,
 *   - the vertex- and fragment-shader code records, looked up in a shader cache by the hash of the shader bytes the runtime handed over,
 *   - the clear colour (both attachment sets), the viewport record (region clip + transform),
 *   - the render target: the template's target segment moves to the application's allocation (every address site follows, by the core's agx_rpl_apply).
 * Everything else (ESL programs, pass programs, constants, the VDM stream, state records, the user block) is the template's bytes.  Whatever the D3D12 side
 * asks for that the template cannot express is REFUSED with a reason, never approximated.  The template is the oracle the real generator (agxgen's Python
 * rules, ported to C step by step) is checked against: a ported field must give byte-identical memory for the same inputs.
 *
 * The one template this file knows is s2_r6_both_own (agxgen s2 batch, id 397: 64x64 rgba8 compressed target, clear, one triangle, vertex stride 48, two
 * shaders of our own compiler).  Its slot positions are constants below, found by agxgen's layout.py / build.py rules; the instantiator checks that the template
 * it is given has exactly that segment table and the expected framing words, and refuses anything else.
 * AGX UNRESOLVED(template-roles): other templates need their slot tables; there is no manifest in the container.
 *
 * Captured bytes (the template and the shader records contain Apple user-driver code and driver tables) are never part of this repository: the caller hands
 * them in at run time.
 */
#ifndef AGXUMD_GEN_H
#define AGXUMD_GEN_H

#include <stddef.h>
#include <stdint.h>
#include "agxumd_cmd.h"
#include "agxumd_kmt.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------------------------------------------------------------------------------------ */
/* shader cache: code records of our own compiler, keyed by the hash of the shader bytes the runtime handed over                                      */
/* ------------------------------------------------------------------------------------------------------------------------------------------------ */

/* key = 64-bit FNV-1a over the exact bytes the runtime gave (offset basis 0xcbf29ce484222325, prime 0x100000001b3, no normalisation, no length mixing).
 * It is a lookup key of a trusted local file, not a security hash.  For the bridge test the "shader bytes" are the HLSL source text of the shader
 * (tests/agxumd_host/data/bridge_tri.vs.hlsl / .ps.hlsl), standing in for the DXBC / DXIL the runtime will hand over (which compiler turns THOSE into
 * records is AGX UNRESOLVED(windows-shader-path), see agxumd_shader.h). */
uint64_t agx_shader_key(const void *bytes, size_t len);

#define AGX_SHC_STAGE_VERTEX   0u
#define AGX_SHC_STAGE_FRAGMENT 1u
#define AGX_SHC_HDR            32u
#define AGX_SHC_MAX_REC        0x4000u

/* File "AGXSHC01" (little endian):
 *   0x00 "AGXSHC01"  0x08 u32 version = 1  0x0c u32 count  0x10 u32 total_len  0x14 u32 crc32 of bytes [0x20, total_len)  0x18..0x1f reserved, zero
 *   then count entries, each 8-byte aligned: u64 key; u32 stage (AGX_SHC_STAGE_*); u32 rec_len (multiple of 0x40, <= AGX_SHC_MAX_REC); rec_len bytes (the
 *   code record exactly as the compiler wrote it: its first u16 is its own size, which must equal rec_len); zero padding to 8 bytes.
 * Written by tests/agxumd_host/tools/agxumd_shcache.py. */
typedef struct agx_shader_cache {
    const uint8_t *img;
    size_t len;
    uint32_t count;
} agx_shader_cache;

/* 0, or -1 for a bad magic / version / size / crc / entry (every entry is bounds-checked here, find relies on it) */
int agx_shc_open(agx_shader_cache *c, const void *img, size_t len);
/* 0 and the record, or -1 when no entry has this key AND stage */
int agx_shc_find(const agx_shader_cache *c, uint64_t key, uint32_t stage, const uint8_t **rec, uint32_t *rec_len);
uint32_t agx_shc_crc32(const void *p, size_t n);   /* zlib CRC-32 */

/* ------------------------------------------------------------------------------------------------------------------------------------------------ */
/* the generator                                                                                                                                      */
/* ------------------------------------------------------------------------------------------------------------------------------------------------ */

#define AGX_GEN_OK 0
/* returned by agx_gen_pass (and the setup calls) in addition to AGX_GEN_NOT_IMPLEMENTED (= 1) of agxumd_cmd.h */
#define AGX_GEN_E_ARG            16
#define AGX_GEN_E_TEMPLATE       17   /* the template is not the one this instantiator knows */
#define AGX_GEN_E_UNSUPPORTED    18   /* the pass asks for something the template cannot express: reason says what */
#define AGX_GEN_E_PSO            19   /* pipeline not registered */
#define AGX_GEN_E_SHADER_UNKNOWN 20   /* hash of the shader bytes is not in the cache */
#define AGX_GEN_E_SHADER_SIZE    21   /* cached record size differs from the template's slot */
#define AGX_GEN_E_BUFFER         22   /* vertex buffer not registered / not readable */
#define AGX_GEN_E_KMT            23   /* an allocation, lock or unlock failed (state rolled back) */
#define AGX_GEN_E_BUSY           24   /* a pass is still placed: one pass per submit in v0, agx_gen_release() first */
#define AGX_GEN_E_NOMEM          25

#define AGX_GEN_MAX_SEGS      40u     /* = AGX_RPL_MAXSEG of the core */
#define AGX_GEN_MAX_OVERWRITES 16u
#define AGX_GEN_MAX_BUFS      4096u   /* CPU visible allocations (heaps, D3D11 chunks / textures / staging) known to the generator at once: a sanity bound, the table grows on demand */

typedef struct agx_gen_overwrite {    /* one range of staged memory the instantiator wrote over the template */
    uint64_t va;                      /* GPU VA (after placement) */
    uint32_t len;
    const char *what;
} agx_gen_overwrite;

typedef struct agx_gen_seg {          /* one segment of the placed pass */
    uint64_t va;
    uint32_t size;                    /* mapped bytes (multiple of 16 KiB) */
    uint32_t kind;                    /* AGX_RPL_SEG_* of the template */
    agx_kmt_alloc alloc;              /* handle == 0 for the render target segment: that memory is the application's */
} agx_gen_seg;

typedef struct agx_gen_result {       /* what the last successful agx_gen_pass placed and wrote */
    uint32_t nseg;
    agx_gen_seg seg[AGX_GEN_MAX_SEGS];
    uint32_t nover;
    agx_gen_overwrite over[AGX_GEN_MAX_OVERWRITES];
    uint32_t reloc_sites, reloc_unresolved;
    uint64_t vs_key, ps_key;
    int code_same;                    /* PERF.md section 8 (CodeSame): every program pool of the pass holds what the previous pass left there, in the same kept view (AGX_SUBMIT_FLAGS_CODE_SAME) */
} agx_gen_result;

typedef struct agx_gen agx_gen;

/* template: the bytes of an AGXRPL01 container (must stay valid for the life of the generator; not copied), cache: must outlive it as well.
 * NULL and sets *err (AGX_GEN_E_*) when the container is invalid or is not the known template. */
agx_gen *agx_gen_create(agx_kmt *kmt, const void *template_rpl, size_t len, const agx_shader_cache *cache, int *err);
void agx_gen_destroy(agx_gen *g);                 /* also releases a placed pass */

/* What CreatePipelineState does for the shader path in v0: hash the bytes, check the cache.  0, AGX_GEN_E_SHADER_UNKNOWN (nothing registered) or AGX_GEN_E_ARG. */
int agx_gen_register_pso(agx_gen *g, uint32_t pso_id, const void *vs, size_t vs_len, const void *ps, size_t ps_len);
/* Makes a vertex buffer allocation (CPU visible) known: the generator reads vertex bytes through lock / unlock. */
int agx_gen_register_buffer(agx_gen *g, const agx_kmt_alloc *a);   /* the same handle again replaces the entry */
void agx_gen_unregister_buffer(agx_gen *g, uint64_t handle);     /* the allocation is about to be freed */
int agx_gen_placed(const agx_gen *g);                              /* 1 while a pass is placed (release it when the GPU is done) */

/* agx_pass_gen_fn (agxumd_cmd.h): user = the agx_gen.  Fills *out for the ABI v2 record.  Returns 0 or an AGX_GEN_E_* above; the reason text is in agx_gen_reason(). */
int agx_gen_pass(void *g, const agx_ir_pass *p, agx_pass_gpu *out);
const char *agx_gen_reason(const agx_gen *g);     /* text of the last refusal, "" after a success */
const agx_gen_result *agx_gen_last(const agx_gen *g);
/* Frees the memory of the placed pass (allocations made by agx_gen_pass, not the render target).  The caller does this when the GPU is done with the pass:
 * AGX UNRESOLVED(pass-memory-lifetime): v0 has no fence tracking. */
void agx_gen_release(agx_gen *g);

/* the template constants, exported for the tests */
#define AGX_GEN_TPL_NSEG        23u
#define AGX_GEN_TPL_STREAM_SEG  1u          /* segment index of the VDM control stream: the submission's "DMA buffer" */
#define AGX_GEN_TPL_STREAM_BYTES 0x8000u
#define AGX_GEN_DMA_NOMINAL_MAX  0x10000u   /* = AGX_WDDM_DMA_BUFFER_BYTES of the KMD (DmaBufferSize of the context) */
#define AGX_GEN_TPL_RT_VA       0x10000080000ull
#define AGX_GEN_TPL_RT_SIZE     0x8000u
#define AGX_GEN_TPL_REC_BYTES   0x140u
#define AGX_GEN_TPL_VTX_BYTES   144u        /* 3 x 48 */
#define AGX_GEN_TPL_VTX_STRIDE  48u

#ifdef __cplusplus
}
#endif
#endif /* AGXUMD_GEN_H */
