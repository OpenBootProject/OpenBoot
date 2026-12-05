// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/*
 * agxumd_dxbc.h - DXBC (SM4/SM5) to DXIL through Microsoft's dxilconv.dll (the OS copy in System32).  Portable C; the Windows part is in agxumd_dxbc.c.
 *
 * Why: D3D11On12 (hence DWM) hands a D3D12 driver its shaders as SM5 DXBC: the tokenised program plus separate D3D12DDIARG_SIGNATURE_ENTRY_0012 arrays
 * (the D3D12 DDI names "drivers that use a DXBC->DXIL converter" as the expected consumer).  The rest of the chain
 * (dxil-spirv -> NIR -> agx3c) takes DXIL, so DXBC is converted first:
 *
 *     tokens + signatures --IDxbcConverter::ConvertInDriver--> bare DXIL program (DxilProgramHeader + LLVM 3.7 bitcode, the form agx_shader_classify calls DXIL_RAW)
 *     DXBC container      --IDxbcConverter::Convert---------> DXIL container (ISG1/OSG1/PSV0/... parts + DXIL part)
 *
 * dxilconv.dll is loaded lazily with LoadLibraryExW(L"dxilconv.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32): nothing else on the search path is ever considered.
 * On a non-Windows host, or when the DLL is missing, agx_dxbc_available() is 0 and every conversion is refused with a reason.
 */
#ifndef AGXUMD_DXBC_H
#define AGXUMD_DXBC_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* binary twin of D3D12DDIARG_SIGNATURE_ENTRY_0012 (d3d12umddi.h, 20 bytes): the UMD passes the runtime's arrays straight through */
typedef struct agx_dxbc_sig_entry {
    uint32_t system_value;             /* D3D10_SB_NAME, 0 = undefined */
    uint32_t reg;                      /* register index */
    uint8_t mask;                      /* xyzw in the 4 low bits */
    uint8_t stream;                    /* GS output stream */
    uint8_t pad[2];
    uint32_t component_type;           /* D3D10_SB_REGISTER_COMPONENT_TYPE */
    uint32_t min_precision;            /* D3D11_SB_OPERAND_MIN_PRECISION */
} agx_dxbc_sig_entry;

typedef struct agx_dxbc_sigs {
    const agx_dxbc_sig_entry *in;   uint32_t nin;
    const agx_dxbc_sig_entry *out;  uint32_t nout;
    const agx_dxbc_sig_entry *pc;   uint32_t npc;        /* patch constants (HS output / DS input), else 0 */
} agx_dxbc_sigs;

/* 1 when dxilconv.dll is loadable and exports DxcCreateInstance (loads it on the first call; the answer is cached) */
int agx_dxbc_available(void);

/* Convert DXBC to DXIL.
 *   bytes/len: a DXBC container with an SHDR/SHEX part (Convert), or, when sigs != NULL, a bare tokenised program (len is then at least 4 * token[1]; ConvertInDriver).
 *   A bare tokenised program without sigs is refused (dxilconv needs the signatures).
 * On success returns 0 and sets *out (malloc'ed, release with agx_dxbc_free) and *out_len.  Otherwise returns a negative AGX_DXBC_E_* and writes a reason to err. */
#define AGX_DXBC_E_ARG          -1
#define AGX_DXBC_E_UNAVAILABLE  -2   /* no dxilconv.dll (not Windows, or not found in System32) */
#define AGX_DXBC_E_CONVERT      -3   /* dxilconv refused the shader (HRESULT and its diagnostic text in err) */
#define AGX_DXBC_E_NOMEM        -4
int agx_dxbc_convert(const void *bytes, size_t len, const agx_dxbc_sigs *sigs, void **out, size_t *out_len, char *err, size_t errcap);
void agx_dxbc_free(void *p);

/* GG6FIX: the output signature of a bare GS token stream (program type 2) read from its own declarations: dcl_output / dcl_output_siv / dcl_output_sgv
 * (register, mask, system value; component type uint for the integer system values, float otherwise), the stream of the last dcl_stream before them (0 without one).
 * The D3D11 runtime hands CreateGeometryShaderWithStreamOutput no output signature (P191: the M5's DXIL had none), and dxilconv's ConvertInDriver then
 * dereferences a missing output element of an SM4 GS (c0000005).  Returns the entry count (<= cap), 0 for anything that is not a GS token stream, -1 malformed. */
/* PSINARR: a pixel program with a dcl_indexrange on its inputs and plain signatures -> a DXBC container (SHEX + ISGN + OSGN) that IDxbcConverter::Convert turns into ONE multi-row element per range
 * (ConvertInDriver cannot: its entries have no row count).  Returns 1 (*out malloc'ed, agx_dxbc_free), or 0 when the shape does not apply. */
void agx_dxbc_hash(const uint8_t *data, size_t size, uint8_t out[16]);   /* DXBC container checksum: data = the container from byte 20 on (host-testable) */
int agx_dxbc_dxil_part(const void *bytes, size_t n, size_t *off, size_t *len);   /* the DXIL part payload of a DXBC container (the bare program form) */
int agx_dxbc_wrap_ps_arrays(const void *bytes, size_t len, const agx_dxbc_sigs *sigs, void **out, size_t *out_len);

int agx_dxbc_gs_out_sig(const uint32_t *tok, size_t nwords, agx_dxbc_sig_entry *out, uint32_t cap);

#ifdef __cplusplus
}
#endif
#endif /* AGXUMD_DXBC_H */
