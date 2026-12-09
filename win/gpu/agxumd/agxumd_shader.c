// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_shader.c - container classification and the compile boundary (see agxumd_shader.h). Portable C. */
#include <string.h>
#include "agxumd_shader.h"

#define CONTAINER_HDR 32u          /* fourcc + 16 byte hash + version + size + part count */
#define MAX_PARTS 64u              /* sane ceiling; real shaders have well under 16 */
#define DXIL_WRAP_MAGIC 0x0B17C0DEu
#define DXIL_PROGRAM_MAGIC 0x4C495844u   /* "DXIL" at +8 of a bare DxilProgramHeader: ProgramVersion, SizeInUint32, magic, DxilVersion, BitcodeOffset, BitcodeSize (the form the D3D12 runtime hands to pfnCreate*Shader, M2-PREP 28) */

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

const char *agx_shader_kind_str(agx_shader_kind k)
{
    switch (k) {
    case AGX_SHADER_DXBC_CONTAINER_DXIL: return "dxbc-container+dxil";
    case AGX_SHADER_DXBC_CONTAINER_DXBC: return "dxbc-container+sm5";
    case AGX_SHADER_DXIL_RAW: return "dxil-bitcode";
    case AGX_SHADER_DXBC_TOKENS: return "dxbc-tokens";
    default: return "unknown";
    }
}

/* version token of a tokenised program: [31:16] program type, [7:4] major, [3:0] minor. Plausible = SM 4.0..5.1
 * and a known program type (0 pixel .. 5 compute). */
static int tokens_plausible(uint32_t ver, uint32_t *type, uint32_t *major, uint32_t *minor)
{
    *type = ver >> 16;
    *major = (ver >> 4) & 0xF;
    *minor = ver & 0xF;
    if ((ver & 0xFF00u) != 0)       /* bits 15:8 are reserved */
        return 0;
    return *type <= 5 && *major >= 4 && *major <= 5 && *minor <= 1;
}

int agx_shader_declared_size(const void *head, size_t avail, size_t *size, size_t *need)
{
    const uint8_t *p = (const uint8_t *)head;
    uint32_t t, ma, mi;

    if (!head || !size || !need || avail < 4)
        return -1;
    if (memcmp(p, "DXBC", 4) == 0) {
        if (avail < 28) {
            *need = 28;
            return 0;
        }
        *size = rd32(p + 24);
        return 1;
    }
    if (rd32(p) == DXIL_WRAP_MAGIC) {
        if (avail < 16) {
            *need = 16;
            return 0;
        }
        *size = (size_t)rd32(p + 8) + rd32(p + 12);
        return 1;
    }
    if (avail >= 12 && rd32(p + 8) == DXIL_PROGRAM_MAGIC && ((rd32(p) >> 4) & 0xF) >= 6) {
        *size = (size_t)rd32(p + 4) * 4;       /* SizeInUint32 covers the whole program part, header included */
        return 1;
    }
    if (avail < 12 && avail >= 4 && ((rd32(p) >> 4) & 0xF) >= 6 && (rd32(p) & 0xFF00u) == 0 && (rd32(p) >> 16) <= 15) {
        *need = 12;                            /* a DXIL program version token (SM 6.x): read the magic before deciding */
        return 0;
    }
    if (tokens_plausible(rd32(p), &t, &ma, &mi)) {
        if (avail < 8) {
            *need = 8;
            return 0;
        }
        *size = (size_t)rd32(p + 4) * 4;
        return 1;
    }
    if (p[0] == 'B' && p[1] == 'C' && p[2] == 0xC0 && p[3] == 0xDE)
        return -1;                  /* bare bitcode carries no size in its first words */
    return -1;
}

int agx_shader_classify(const void *bytes, size_t len, agx_shader_info *info)
{
    const uint8_t *p = (const uint8_t *)bytes;
    uint32_t t, ma, mi;

    if (!bytes || !info || len < 4)
        return -1;
    memset(info, 0, sizeof *info);
    info->program_type = 0xFFFFFFFFu;
    info->kind = AGX_SHADER_UNKNOWN;

    if (memcmp(p, "DXBC", 4) == 0) {
        uint32_t total, parts, i;
        int has_dxil = 0, has_dxbc = 0;

        if (len < CONTAINER_HDR)
            return -1;
        total = rd32(p + 24);
        parts = rd32(p + 28);
        if (total < CONTAINER_HDR || total > len || parts > MAX_PARTS ||
            (uint64_t)CONTAINER_HDR + 4ull * parts > total)
            return -1;
        info->declared_size = total;
        info->part_count = parts;
        for (i = 0; i < parts; i++) {
            uint32_t off = rd32(p + CONTAINER_HDR + 4 * i), psz;

            if (off < CONTAINER_HDR + 4 * parts || (uint64_t)off + 8 > total)
                return -1;
            psz = rd32(p + off + 4);
            if ((uint64_t)off + 8 + psz > total)
                return -1;
            if (memcmp(p + off, "DXIL", 4) == 0 && !has_dxil) {
                has_dxil = 1;
                info->dxil_part_off = off + 8;
                info->dxil_part_size = psz;
            } else if (memcmp(p + off, "SHDR", 4) == 0 || memcmp(p + off, "SHEX", 4) == 0) {
                has_dxbc = 1;
            }
        }
        info->kind = has_dxil ? AGX_SHADER_DXBC_CONTAINER_DXIL : has_dxbc ? AGX_SHADER_DXBC_CONTAINER_DXBC : AGX_SHADER_UNKNOWN;
        return 0;
    }
    if (rd32(p) == DXIL_WRAP_MAGIC) {
        uint32_t off, sz;

        if (len < 16)
            return -1;
        off = rd32(p + 8);
        sz = rd32(p + 12);
        if ((uint64_t)off + sz > len || sz < 4 || memcmp(p + off, "BC\xC0\xDE", 4) != 0)
            return -1;
        info->kind = AGX_SHADER_DXIL_RAW;
        info->declared_size = off + sz;
        return 0;
    }
    if (p[0] == 'B' && p[1] == 'C' && p[2] == 0xC0 && p[3] == 0xDE) {
        info->kind = AGX_SHADER_DXIL_RAW;
        return 0;
    }
    if (len >= 24 && rd32(p + 8) == DXIL_PROGRAM_MAGIC && ((rd32(p) >> 4) & 0xF) >= 6) {
        uint32_t total = rd32(p + 4) * 4, off = rd32(p + 16), sz = rd32(p + 20);

        /* sz >= 4: the magic compared below is 4 bytes at the start of the bitcode part */
        if (total < 24 || total > len || sz < 4 || (uint64_t)off + sz + 8 > total || memcmp(p + 8 + off, "BC\xC0\xDE", 4) != 0)
            return -1;
        info->kind = AGX_SHADER_DXIL_RAW;
        info->declared_size = total;
        info->program_type = rd32(p) >> 16;    /* DXIL program kind: 0 pixel, 1 vertex ... */
        info->shader_model_major = (rd32(p) >> 4) & 0xF;
        info->shader_model_minor = rd32(p) & 0xF;
        return 0;
    }
    if (tokens_plausible(rd32(p), &t, &ma, &mi)) {
        uint64_t bytes_declared;

        if (len < 8)
            return -1;
        bytes_declared = (uint64_t)rd32(p + 4) * 4;
        if (bytes_declared < 8 || bytes_declared > len)
            return -1;
        info->kind = AGX_SHADER_DXBC_TOKENS;
        info->declared_size = (uint32_t)bytes_declared;
        info->shader_model_major = ma;
        info->shader_model_minor = mi;
        info->program_type = t;
        return 0;
    }
    return 0;                       /* kind stays UNKNOWN */
}

int agx_shader_compile(const void *bytes, size_t len, agx_shader_stage stage, agx_shader_result *res)
{
    agx_shader_info info;

    (void)stage;
    if (!res)
        return AGX_SHADER_E_BAD_INPUT;
    memset(res, 0, sizeof *res);
    if (agx_shader_classify(bytes, len, &info) != 0) {
        res->message = "malformed shader container";
        return AGX_SHADER_E_BAD_INPUT;
    }
    if (info.kind == AGX_SHADER_UNKNOWN) {
        res->message = "unrecognised shader bytes (neither DXBC container, DXIL bitcode nor SM5 tokens)";
        return AGX_SHADER_E_UNSUPPORTED;
    }
    /* TODO boundary: DXIL/DXBC -> dxil-spirv -> SPIR-V -> spirv_to_nir -> NIR -> agx3c. None of it is wired. */
    res->message = "not compiled: " AGX_SHADER_PIPELINE " is not wired (dxil-spirv, spirv_to_nir and agx3c are not vendored)";
    return AGX_SHADER_E_NOT_COMPILED;
}
