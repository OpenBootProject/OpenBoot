// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/*
 * agxumd_shader.h - the shader path, tonight only its boundary.  Portable C, no Windows headers.
 *
 * Input: the bytes the D3D12 runtime hands to pfnCreateVertexShader / pfnCreatePixelShader
 * (D3D12DDIARG_CREATE_SHADER_0026::pShaderCode).  Whether that is a DXBC container (with or without a DXIL
 * part), a bare DXIL bitcode stream or a tokenised SM5 program is Q8 of the design note; agx_shader_classify()
 * recognises all four and says which, so the first run on a real machine can log it.
 *
 * Output: "not compiled".  The real pipeline, none of which is vendored here:
 *
 *     DXIL/DXBC  --dxil-spirv-->  SPIR-V  --spirv_to_nir-->  NIR  --agx3c-->  AGX machine code
 *
 * AGX_SHADER_PIPELINE lists the stages for logging; agx_shader_compile() is the single function that will
 * call them.  The caller stores the original bytes with the shader object (so the PSO can compile VS+PS
 * together later, since vertex outputs must match fragment inputs).
 */
#ifndef AGXUMD_SHADER_H
#define AGXUMD_SHADER_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum agx_shader_kind {
    AGX_SHADER_UNKNOWN = 0,
    AGX_SHADER_DXBC_CONTAINER_DXIL,   /* 'DXBC' container that has a 'DXIL' part (SM 6.x) */
    AGX_SHADER_DXBC_CONTAINER_DXBC,   /* 'DXBC' container with an 'SHDR' / 'SHEX' part (SM <= 5.1) */
    AGX_SHADER_DXIL_RAW,              /* bare LLVM bitcode ('BC' C0DE) or the DXIL bitcode wrapper (0x0B17C0DE) */
    AGX_SHADER_DXBC_TOKENS            /* tokenised program: version token, length token, instruction tokens */
} agx_shader_kind;

typedef struct agx_shader_info {
    agx_shader_kind kind;
    uint32_t declared_size;           /* container total size / tokenised length in bytes / bitcode size when known, else 0 */
    uint32_t part_count;              /* container only */
    uint32_t dxil_part_off, dxil_part_size;   /* container with DXIL part: offset/size of the part payload */
    uint32_t shader_model_major, shader_model_minor;   /* tokenised: from the version token; else 0 */
    uint32_t program_type;            /* tokenised: D3D10_SB program type (0 pixel, 1 vertex ...); else 0xFFFFFFFF */
} agx_shader_info;

/* Classify len bytes. Returns 0 and fills *info (kind may be AGX_SHADER_UNKNOWN), or -1 if the buffer is
 * malformed for the kind it claims (a 'DXBC' container whose sizes do not fit, a truncated header). */
int agx_shader_classify(const void *bytes, size_t len, agx_shader_info *info);

/* The runtime gives a pointer but no length. Given the first `avail` (>= 4) readable bytes, returns the
 * number of bytes the object declares, 0 if it cannot tell yet (need more bytes: *need set), or -1 if not
 * recognisable. Used by the DDI to know how much to copy. */
int agx_shader_declared_size(const void *head, size_t avail, size_t *size, size_t *need);

const char *agx_shader_kind_str(agx_shader_kind k);

#define AGX_SHADER_PIPELINE "DXIL/DXBC -> dxil-spirv -> SPIR-V -> spirv_to_nir -> NIR -> agx3c -> AGX code"

typedef enum agx_shader_stage { AGX_STAGE_VERTEX = 1, AGX_STAGE_PIXEL = 2 } agx_shader_stage;

typedef struct agx_shader_result {
    int compiled;                     /* always 0 tonight */
    const void *code;                 /* machine code when compiled */
    size_t code_size;
    const char *message;              /* human readable reason, static string */
} agx_shader_result;

#define AGX_SHADER_E_NOT_COMPILED  1  /* the TODO boundary: the compiler chain is not wired */
#define AGX_SHADER_E_BAD_INPUT    -1
#define AGX_SHADER_E_UNSUPPORTED  -2  /* kind not accepted for this stage */

/* TODO boundary. Today: classifies, then returns AGX_SHADER_E_NOT_COMPILED with res->message naming the
 * pipeline. */
int agx_shader_compile(const void *bytes, size_t len, agx_shader_stage stage, agx_shader_result *res);

#ifdef __cplusplus
}
#endif
#endif /* AGXUMD_SHADER_H */
