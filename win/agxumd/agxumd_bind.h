// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/*
 * agxumd_bind.h - the binding contract of the shader back end (third_party/agx3c/agx3_binding.h) in the UMD: which root-signature parameters the M2 path can serve, and the uniform
 * words of a draw.  Portable C, no Windows headers (the DDI wrapper turns the runtime's root signature into the neutral parameter list below).
 *
 * What the contract fixes and this file applies:
 *   vertex stage uniforms (32-bit words, U<n>/8 = the pair U<n>, U<n+1> = a 64-bit GPU VA, low word first):
 *     U0/8   vertex buffer 0 base VA            U2/8, U4/8, U6/8   CBV b0, b1, b2 (space 0): the GPU VA of the constant buffer (root CBV: the VA of the root parameter;
 *     U8     first vertex (StartVertexLocation / BaseVertexLocation)                   descriptor-table CBV: the VA the descriptor holds at draw time)
 *     U9     base instance (StartInstanceLocation)
 *   fragment stage: SRVs t0..t15 and samplers s0..s15 of descriptor tables = element <register> of the texture-state and sampler arrays (one of each, t0 / s0, for the captured template program).
 * Everything else is reported as unsupported (a log line per item, counted, never silently dropped): CBV registers >= 3, a register space other than 0, arrays of CBVs, UAVs, SRV / sampler
 * registers >= 16, root UAVs, root SRVs of another space or t16+ (a root SRV t<n> is served to the vertex stage as its pulled buffer: srv_root).  Root 32-bit constants (up to 16 values) are served as the constant buffer b<register> of their parameter: the generator places the values in its constants pool and the CBV pair carries that address.
 */
#ifndef AGXUMD_BIND_H
#define AGXUMD_BIND_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* the numbers of agx3_binding.h (AGX3_VS_UNI_*); the build checks them against the header when the compiler header is on the include path */
#define AGX_BIND_CBV_SLOTS 3u
#define AGX_BIND_UNI_VBUF0 0u
#define AGX_BIND_UNI_CBV(n) (2u + 2u * (n))
#define AGX_BIND_UNI_FIRST_VERTEX 8u
#define AGX_BIND_UNI_BASE_INSTANCE 9u
#define AGX_BIND_UNI_WORDS 10u
/* pixel stage (agx3_binding.h AGX3_PS_*): the window U0..U7; U4/8 = CBV b0, U6/8 = CBV b1 (U0..U3 are loaded from the D5 table by the pixel ESL block, not by the draw) */
#define AGX_BIND_PS_CBV_SLOTS 2u
#define AGX_BIND_PS_UNI_CBV(n) (4u + 2u * (n))
#define AGX_BIND_PS_UNI_WORDS 8u
#define AGX_BIND_TEX_SLOTS 64u            /* capacity of the pixel t0.. / s0.. arrays (agxumd_cmd.h AGX_CL_MAX_TEX); G7IMPLB3: 64, of which 16 are served without AGX_GG_HIRES (agx_bind_tex_limit) */
uint32_t agx_bind_tex_limit(void);   /* 16, or AGX_BIND_TEX_SLOTS with AGX_GG_HIRES (agxumd_bind.c) */

enum { AGX_BIND_PARAM_TABLE = 0, AGX_BIND_PARAM_CONSTANTS = 1, AGX_BIND_PARAM_CBV = 2, AGX_BIND_PARAM_SRV = 3, AGX_BIND_PARAM_UAV = 4 };
enum { AGX_BIND_RANGE_SRV = 0, AGX_BIND_RANGE_UAV = 1, AGX_BIND_RANGE_CBV = 2, AGX_BIND_RANGE_SAMPLER = 3 };

/* has_offset / offset (INTEGRATION.md 101): D3D12 OffsetInDescriptorsFromTableStart.  has_offset 0 = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND (the range follows the previous one);
 * 1 = the range starts at descriptor `offset` of its table (null_descriptor on the M5 in 100: an SRV range at offset 1 was read at offset 0, t0 sampled zeros) */
typedef struct agx_bind_range { uint32_t type, num, base_register, space, has_offset, offset; } agx_bind_range;
/* the table index of a range's first descriptor: its explicit offset, else `appended` (the end of the previous range) */
static inline uint32_t agx_bind_range_start(const agx_bind_range *g, uint32_t appended) { return g->has_offset ? g->offset : appended; }
typedef struct agx_bind_param {
    uint32_t kind;                         /* AGX_BIND_PARAM_* */
    uint32_t shader_register, space;       /* root descriptors / root constants */
    const agx_bind_range *ranges;          /* tables */
    uint32_t nranges;
    uint32_t num32;                        /* root constants: number of 32-bit values */
    uint32_t vis;                          /* descriptor tables: D3D12_SHADER_VISIBILITY (AGX_BIND_VIS_*, 0 = ALL); root CBVs / constants / SRVs are served to both stages whatever they name */
} agx_bind_param;
enum { AGX_BIND_VIS_ALL = 0, AGX_BIND_VIS_VERTEX = 1, AGX_BIND_VIS_HULL = 2, AGX_BIND_VIS_DOMAIN = 3, AGX_BIND_VIS_GEOMETRY = 4, AGX_BIND_VIS_PIXEL = 5 };

#define AGX_BIND_NONE 0xffffffffu
typedef struct agx_bind_layout {
    uint32_t cbv_param[AGX_BIND_CBV_SLOTS];       /* root parameter index serving CBV b<n>, AGX_BIND_NONE = none */
    uint32_t cbv_in_table[AGX_BIND_CBV_SLOTS];    /* 1: the CBV is a descriptor of a table (the VA is resolved at draw time), 0: a root CBV */
    uint32_t cbv_offset[AGX_BIND_CBV_SLOTS];      /* table: descriptor index inside the table (range offset + register - base register) */
    uint32_t cbv_const[AGX_BIND_CBV_SLOTS];       /* root 32-bit constants as b<n>: their number of values (<= 16), 0 = not constants (the parameter is a root CBV / table) */
    /* pixel-stage constant buffers of descriptor tables (D3D11On12 gives every stage its own CBV table with its own b0..): b<n> of the PIXEL / ALL tables.  cbv_* above is the VERTEX / ALL view
     * (and the root CBVs / constants, which both stages see: they are entered in both); pcbv_param[n] = AGX_BIND_NONE = no pixel table serves b<n> */
    uint32_t pcbv_param[AGX_BIND_PS_CBV_SLOTS], pcbv_in_table[AGX_BIND_PS_CBV_SLOTS], pcbv_offset[AGX_BIND_PS_CBV_SLOTS];
    uint32_t ignored_param[32];                   /* 1 = a table of a stage / class the draw path does not use (VERTEX t / s, GS / HS / DS, UAV): SetGraphicsRootDescriptorTable accepts it and records nothing */
    uint32_t srv0_param, smp0_param;              /* root parameter holding t0 / s0 (a table), AGX_BIND_NONE = none (= srv_param[0] / smp_param[0]) */
    /* every pixel t / s register a table serves (the general pixel texture path, agx3c_result.ps_gentex, indexes the state arrays by register): its table and the descriptor index inside it
     * (ranges appended in order, as agxumd_cdisp.c reads compute tables) */
    uint32_t srv_param[AGX_BIND_TEX_SLOTS], srv_offset[AGX_BIND_TEX_SLOTS];
    uint32_t smp_param[AGX_BIND_TEX_SLOTS], smp_offset[AGX_BIND_TEX_SLOTS];
    uint32_t srv_root[AGX_BIND_TEX_SLOTS];        /* root parameter holding the root SRV (a buffer view) of register t<n>, space 0; AGX_BIND_NONE = none.  The vertex stage pulls from it (vertex-stage SRV of agx3_binding.h) */
    uint32_t unsupported;                         /* number of items the M2 path cannot serve (each one was logged) */
    uint32_t uav_ranges;                          /* INTEGRATION.md 029: UAV ranges of descriptor tables: the compute path serves them (agx_cd_resolve), a draw does not read them; not counted as unsupported */
} agx_bind_layout;

typedef void (*agx_bind_log_fn)(void *user, const char *line);

/* Fills *out; returns the number of unsupported items (also in out->unsupported). */
uint32_t agx_bind_analyze(const agx_bind_param *params, uint32_t n, agx_bind_layout *out, agx_bind_log_fn log, void *user);

/* The constant buffers a descriptor-table parameter serves: for each, the b register, which stages read it (bit 0 vertex, bit 1 pixel; both only when one table descriptor feeds both) and the descriptor
 * index inside the table.  Returns the number of entries (at most AGX_BIND_CBV_SLOTS + AGX_BIND_PS_CBV_SLOTS). */
typedef struct agx_bind_cbv_use { uint32_t reg, stages, offset; } agx_bind_cbv_use;
uint32_t agx_bind_table_cbvs(const agx_bind_layout *lay, uint32_t param, agx_bind_cbv_use out[AGX_BIND_CBV_SLOTS + AGX_BIND_PS_CBV_SLOTS]);

/* The vertex-stage uniform window of one draw.  cbv_va[n]: the GPU VA bound to b<n> (0 = nothing bound).  first_vertex: StartVertexLocation (non-indexed) or BaseVertexLocation (indexed, as
 * the u32 bit pattern); words[0..AGX_BIND_UNI_WORDS) are written, the CBV pairs of slots the layout does not serve are 0. */
void agx_bind_vs_uniforms(const agx_bind_layout *lay, uint64_t vb0_va, const uint64_t cbv_va[AGX_BIND_CBV_SLOTS], uint32_t first_vertex, uint32_t base_instance, uint32_t words[AGX_BIND_UNI_WORDS]);

/* The pixel-stage uniform window of one draw: words[AGX_BIND_PS_UNI_CBV(n)] = the VA pair of CBV b<n> (n < AGX_BIND_PS_CBV_SLOTS) when the layout serves it, 0 elsewhere. */
void agx_bind_ps_uniforms(const agx_bind_layout *lay, const uint64_t cbv_va[AGX_BIND_CBV_SLOTS], uint32_t words[AGX_BIND_PS_UNI_WORDS]);

#ifdef __cplusplus
}
#endif
#endif
