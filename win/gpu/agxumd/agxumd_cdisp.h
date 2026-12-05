// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/*
 * agxumd_cdisp.h - the compute binding of a dispatch (COMPUTE.md section 2): the compute root signature's layout, the root arguments set on a command list, and the step that resolves them against
 * the compiled kernel's slot table (agx_rtc_prog.binding[]) into the slots of one agx_dispatch.  Portable C, no Windows headers (the DDI wrappers fill agx_cd_sig / agx_cd_args from the runtime's
 * structures; host test tests/agxumd_host/test_cdisp.c).
 *
 * Contract (compile with compact_slots = 1): the kernel's pointer-table slot k holds
 *   root CBV / root SRV / root UAV            the GPU VA of the root parameter
 *   root 32-bit constants as b<n>             a root-constant buffer: the values are copied into the CS buffer's pool (agx_dispatch.cbv_words / cbv_data)
 *   descriptor table range SRV / UAV / CBV    the VA the descriptor holds (a buffer view: the address of its first element)
 * Texture views and typed buffer views are refused by the DDI before they get here (their descriptors carry kind 0).
 */
#ifndef AGXUMD_CDISP_H
#define AGXUMD_CDISP_H

#include <stddef.h>
#include <stdint.h>
#include "agxumd_bind.h"
#include "agxumd_cmd.h"
#include "agxumd_rtc.h"
#include "agxumd_cs.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AGX_CD_MAX_PARAMS 16u
#define AGX_CD_MAX_RANGES 32u
#define AGX_CD_MAX_TABLE 16u            /* descriptors of one table the dispatch can see */

/* the compute-relevant copy of a root signature (the DDI's agx_bind_param array, deep-copied) */
typedef struct agx_cd_sig {
    uint32_t n;
    struct { uint32_t kind, shader_register, space, num32, first_range, nranges; } p[AGX_CD_MAX_PARAMS];
    uint32_t nrange;
    agx_bind_range range[AGX_CD_MAX_RANGES];
} agx_cd_sig;
/* 0, or -1 (more parameters / ranges than the layout holds) */
int agx_cd_sig_build(agx_cd_sig *s, const agx_bind_param *params, uint32_t n);

#define AGX_CD_D_NONE 0u
#define AGX_CD_D_BUFFER 1u              /* a buffer view of the right class (SRV / UAV / CBV) */
#define AGX_CD_D_TEXTURE 2u             /* E1: a 2-D texture view (SRV) or RW texture view (UAV): state = its 32-byte texture state (texstate.build_state) */
#define AGX_CD_D_SAMPLER 3u             /* E1: a sampler: state[0..7] = its 64-bit sampler word (texstate.sampler_word) */
typedef struct agx_cd_desc {
    uint32_t kind;                      /* AGX_CD_D_* */
    uint32_t cls;                       /* 0 SRV, 1 UAV, 2 CBV, 3 sampler: what the descriptor is */
    uint64_t va, size;                  /* the address of the first element, the bytes the view covers */
    uint64_t ctr_va;                    /* GG5SPEC K.2: a UAV with an append / consume counter: the address of its one-word cell (binding class 8 of the kernel), 0 = none */
    uint8_t state[32];                  /* AGX_CD_D_TEXTURE / AGX_CD_D_SAMPLER */
    /* AGX_CD_D_TEXTURE from the DDI: the view (va = the texture's allocation); tx.w == 0 = state[] holds a prebuilt state (tests, tools) */
    struct { uint32_t w, h, pitch, fmt, layout, levels, layers, nocomp; } tx;     /* layers > 1: a Texture2DArray view (section 16) */
    /* GG5SPEC T.3 (the size table, binding class 9 of agx3c): the dimensions a GetDimensions of this view reports, in the order of the NIR image size {w, h or layers, d or layers, levels}; all zero = derive them
     * (a texture: tx.w / tx.h / tx.layers / tx.levels; a buffer: size bytes).  typed_elem: bytes per element of a typed buffer view (0 = raw / structured: the table holds bytes); a typed view's word 0 is its element count */
    uint32_t dim[4], typed_elem;
    /* GENMIPS (AGX_GG_GENMIPS): a prebuilt texture state (tx.w == 0) of memory the GPU owns (a compressed render-target chain): ext != 0 puts [va, va + size) into the dispatch's extents and, for a UAV,
     * marks the dispatch as an in-place image writer (agx_dispatch.img_inplace); has_rstate: a UAV's read twin (the texture-array element of the same index; state[] is the write state) */
    uint8_t rstate[32];
    uint32_t has_rstate, ext;
} agx_cd_desc;

typedef struct agx_cd_arg {
    uint32_t set;
    uint64_t va, size;                  /* root view: the VA (size 0 = not known: the extent check covers the first byte only) */
    uint32_t nwords, w[AGX_DISP_CONST_WORDS];
    uint32_t ndesc;
    agx_cd_desc d[AGX_CD_MAX_TABLE];
} agx_cd_arg;

typedef struct agx_cd_args { agx_cd_arg a[AGX_CD_MAX_PARAMS]; } agx_cd_args;

/* Root 32-bit constants: values dest_off .. dest_off + n - 1 of parameter param (sig->num32 values at most); 0, or -1 with *why */
int agx_cd_set_consts(const agx_cd_sig *sig, agx_cd_args *args, uint32_t param, uint32_t dest_off, uint32_t n, const uint32_t *data, const char **why);
/* A root view (kind CBV / SRV / UAV parameter) */
int agx_cd_set_view(const agx_cd_sig *sig, agx_cd_args *args, uint32_t param, uint64_t va, uint64_t size, const char **why);
/* A table: the first n descriptors (a descriptor of kind NONE is allowed: it only matters when a binding reads it) */
int agx_cd_set_table(const agx_cd_sig *sig, agx_cd_args *args, uint32_t param, const agx_cd_desc *d, uint32_t n, const char **why);
/* How many descriptors the table parameter spans (the DDI reads that many from the heap), 0 for a parameter that is not a table */
uint32_t agx_cd_table_size(const agx_cd_sig *sig, uint32_t param);
/* the descriptor class of the entry idx of the table (0 SRV, 1 UAV, 2 CBV, 3 sampler), or -1 */
int agx_cd_table_class(const agx_cd_sig *sig, uint32_t param, uint32_t idx);

/* Resolves the slots of *out (pso_id, groups and nothing else are left to the caller): 0, or -1 with the reason in why. */
int agx_cd_resolve(const agx_cd_sig *sig, const agx_cd_args *args, const agx_rtc_prog *prog, agx_dispatch *out, char *why, size_t whycap);

#ifdef __cplusplus
}
#endif
#endif
