// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Shader container classification and the compile boundary. */
#include <string.h>
#include "agx_test.h"
#include "agxumd_shader.h"

static void w32(uint8_t *p, size_t off, uint32_t v) { for (int i = 0; i < 4; i++) p[off + i] = (uint8_t)(v >> (8 * i)); }

/* Build a DXBC container: header (32 bytes) + part offset table + parts. Returns the size. */
static size_t mk_container(uint8_t *buf, const char *const *fourcc, const uint32_t *psize, unsigned n)
{
    size_t off = 32 + 4 * n;
    size_t i;

    memset(buf, 0, 1024);
    memcpy(buf, "DXBC", 4);
    for (i = 0; i < 16; i++)
        buf[4 + i] = (uint8_t)(0xA0 + i);           /* "hash" */
    w32(buf, 20, 1);                                /* version */
    w32(buf, 28, n);
    for (unsigned p = 0; p < n; p++) {
        w32(buf, 32 + 4 * p, (uint32_t)off);
        memcpy(buf + off, fourcc[p], 4);
        w32(buf, off + 4, psize[p]);
        for (uint32_t b = 0; b < psize[p]; b++)
            buf[off + 8 + b] = (uint8_t)b;
        off += 8 + psize[p];
    }
    w32(buf, 24, (uint32_t)off);                    /* total size */
    return off;
}

TEST(classify_container_with_dxil_part)
{
    uint8_t buf[1024];
    const char *fc[] = { "RDAT", "DXIL", "ISG1" };
    uint32_t sz[] = { 8, 64, 16 };
    size_t n = mk_container(buf, fc, sz, 3);
    agx_shader_info in;

    CHECK_EQ(agx_shader_classify(buf, n, &in), 0);
    CHECK_EQ(in.kind, AGX_SHADER_DXBC_CONTAINER_DXIL);
    CHECK_EQ(in.part_count, 3);
    CHECK_EQ(in.declared_size, n);
    CHECK_EQ(in.dxil_part_size, 64);
    CHECK_EQ(in.dxil_part_off, 32 + 12 + 16 + 8);   /* payload of the second part */
}

TEST(classify_container_with_shdr_part)
{
    uint8_t buf[1024];
    const char *fc[] = { "ISGN", "SHDR" };
    uint32_t sz[] = { 8, 40 };
    size_t n = mk_container(buf, fc, sz, 2);
    agx_shader_info in;

    CHECK_EQ(agx_shader_classify(buf, n, &in), 0);
    CHECK_EQ(in.kind, AGX_SHADER_DXBC_CONTAINER_DXBC);
    fc[1] = "SHEX";
    n = mk_container(buf, fc, sz, 2);
    CHECK_EQ(agx_shader_classify(buf, n, &in), 0);
    CHECK_EQ(in.kind, AGX_SHADER_DXBC_CONTAINER_DXBC);
}

TEST(classify_container_without_code_part_is_unknown_kind)
{
    uint8_t buf[1024];
    const char *fc[] = { "ISGN", "OSGN" };
    uint32_t sz[] = { 8, 8 };
    size_t n = mk_container(buf, fc, sz, 2);
    agx_shader_info in;

    CHECK_EQ(agx_shader_classify(buf, n, &in), 0);
    CHECK_EQ(in.kind, AGX_SHADER_UNKNOWN);
}

TEST(classify_dxil_wins_over_dxbc_when_both_present)
{
    uint8_t buf[1024];
    const char *fc[] = { "SHDR", "DXIL" };
    uint32_t sz[] = { 8, 8 };
    size_t n = mk_container(buf, fc, sz, 2);
    agx_shader_info in;

    CHECK_EQ(agx_shader_classify(buf, n, &in), 0);
    CHECK_EQ(in.kind, AGX_SHADER_DXBC_CONTAINER_DXIL);
}

TEST(classify_truncated_and_inconsistent_containers)
{
    uint8_t buf[1024];
    const char *fc[] = { "DXIL" };
    uint32_t sz[] = { 64 };
    size_t n = mk_container(buf, fc, sz, 1);
    agx_shader_info in;

    CHECK_EQ(agx_shader_classify(buf, 20, &in), -1);          /* shorter than the container header */
    CHECK_EQ(agx_shader_classify(buf, n - 1, &in), -1);        /* declared size exceeds the buffer */
    w32(buf, 28, 1000);                                        /* absurd part count */
    CHECK_EQ(agx_shader_classify(buf, n, &in), -1);
    w32(buf, 28, 1);
    w32(buf, 32, (uint32_t)n + 4);                             /* part offset outside the container */
    CHECK_EQ(agx_shader_classify(buf, n, &in), -1);
    w32(buf, 32, 36);
    w32(buf, 36 + 4, 0x7fffffff);                              /* part size outside the container */
    CHECK_EQ(agx_shader_classify(buf, n, &in), -1);
}

TEST(classify_raw_dxil_bitcode)
{
    uint8_t bc[16] = { 'B', 'C', 0xC0, 0xDE, 0, 0, 0, 0 };
    uint8_t wrap[32];
    agx_shader_info in;

    CHECK_EQ(agx_shader_classify(bc, sizeof bc, &in), 0);
    CHECK_EQ(in.kind, AGX_SHADER_DXIL_RAW);
    memset(wrap, 0, sizeof wrap);
    w32(wrap, 0, 0x0B17C0DEu);                                 /* wrapper magic */
    w32(wrap, 8, 20);                                          /* bitcode offset */
    w32(wrap, 12, 12);                                         /* bitcode size */
    wrap[20] = 'B'; wrap[21] = 'C'; wrap[22] = 0xC0; wrap[23] = 0xDE;
    CHECK_EQ(agx_shader_classify(wrap, sizeof wrap, &in), 0);
    CHECK_EQ(in.kind, AGX_SHADER_DXIL_RAW);
    CHECK_EQ(in.declared_size, 32);
}

TEST(classify_tokenised_sm5_program)
{
    uint8_t tok[64];
    agx_shader_info in;

    memset(tok, 0, sizeof tok);
    w32(tok, 0, (0u << 16) | (5u << 4) | 0u);   /* pixel shader (type 0), version 5.0: major in bits 7:4, minor in 3:0 */
    w32(tok, 4, 16);                            /* length in dwords */
    CHECK_EQ(agx_shader_classify(tok, sizeof tok, &in), 0);
    CHECK_EQ(in.kind, AGX_SHADER_DXBC_TOKENS);
    CHECK_EQ(in.shader_model_major, 5);
    CHECK_EQ(in.shader_model_minor, 0);
    CHECK_EQ(in.program_type, 0);
    CHECK_EQ(in.declared_size, 64);
    w32(tok, 0, (1u << 16) | (5u << 4) | 1u);   /* vertex, 5.1 */
    CHECK_EQ(agx_shader_classify(tok, sizeof tok, &in), 0);
    CHECK_EQ(in.program_type, 1);
    CHECK_EQ(in.shader_model_minor, 1);
    w32(tok, 4, 17);                            /* length larger than the buffer */
    CHECK_EQ(agx_shader_classify(tok, sizeof tok, &in), -1);
}

TEST(classify_garbage_and_empty)
{
    uint8_t g[32];
    agx_shader_info in;

    memset(g, 0xEE, sizeof g);
    CHECK_EQ(agx_shader_classify(g, sizeof g, &in), 0);
    CHECK_EQ(in.kind, AGX_SHADER_UNKNOWN);
    CHECK_EQ(agx_shader_classify(NULL, 0, &in), -1);
    CHECK_EQ(agx_shader_classify(g, 3, &in), -1);
    CHECK_EQ(agx_shader_classify(g, sizeof g, NULL), -1);
}

TEST(declared_size_from_header_only)
{
    uint8_t buf[1024];
    const char *fc[] = { "DXIL" };
    uint32_t sz[] = { 64 };
    size_t n = mk_container(buf, fc, sz, 1), size = 0, need = 0;
    uint8_t tok[8];

    CHECK_EQ(agx_shader_declared_size(buf, 28, &size, &need), 1);
    CHECK_EQ(size, n);
    CHECK_EQ(agx_shader_declared_size(buf, 8, &size, &need), 0);    /* container: need 28 bytes to read the size */
    CHECK_EQ(need, 28);
    w32(tok, 0, (5u << 4)); w32(tok, 4, 100);
    CHECK_EQ(agx_shader_declared_size(tok, 8, &size, &need), 1);
    CHECK_EQ(size, 400);
    CHECK_EQ(agx_shader_declared_size(tok, 4, &size, &need), 0);
    CHECK_EQ(need, 8);
    memset(tok, 0xEE, 8);
    CHECK_EQ(agx_shader_declared_size(tok, 8, &size, &need), -1);
}

TEST(raw_dxil_program_part_from_the_runtime)
{
    /* the first bytes the D3D12 runtime handed to pfnCreateVertexShader on the M5 (umd.log, M2-PREP 28): ProgramVersion 0x10060, 0x10a dwords, "DXIL", 0x100, bitcode at +0x10 of the magic, 0x410 bytes */
    uint8_t buf[0x428];
    size_t size = 0, need = 0;
    agx_shader_info in;

    memset(buf, 0, sizeof buf);
    w32(buf, 0, 0x00010060u); w32(buf, 4, 0x10a); w32(buf, 8, 0x4c495844u); w32(buf, 12, 0x100); w32(buf, 16, 0x10); w32(buf, 20, 0x410); w32(buf, 24, 0xdec04342u);
    CHECK_EQ(agx_shader_declared_size(buf, 4, &size, &need), 0);
    CHECK_EQ(need, 12);
    CHECK_EQ(agx_shader_declared_size(buf, 12, &size, &need), 1);
    CHECK_EQ(size, 0x428);
    CHECK_EQ(agx_shader_classify(buf, sizeof buf, &in), 0);
    CHECK_EQ(in.kind, AGX_SHADER_DXIL_RAW);
    CHECK_EQ(in.declared_size, 0x428);
    CHECK_EQ(in.program_type, 1);
    CHECK_EQ(agx_shader_classify(buf, 0x100, &in), -1);          /* shorter than it declares */
}

TEST(compile_is_the_todo_boundary)
{
    uint8_t buf[1024];
    const char *fc[] = { "DXIL" };
    uint32_t sz[] = { 64 };
    size_t n = mk_container(buf, fc, sz, 1);
    agx_shader_result r;
    uint8_t g[32];

    memset(&r, 0xAA, sizeof r);
    CHECK_EQ(agx_shader_compile(buf, n, AGX_STAGE_VERTEX, &r), AGX_SHADER_E_NOT_COMPILED);
    CHECK_EQ(r.compiled, 0);
    CHECK(r.code == NULL && r.code_size == 0);
    CHECK(r.message && strstr(r.message, "dxil-spirv") && strstr(r.message, "agx3c"));
    CHECK_EQ(agx_shader_compile(buf, n, AGX_STAGE_PIXEL, &r), AGX_SHADER_E_NOT_COMPILED);
    memset(g, 0xEE, sizeof g);
    CHECK_EQ(agx_shader_compile(g, sizeof g, AGX_STAGE_PIXEL, &r), AGX_SHADER_E_UNSUPPORTED);
    CHECK_EQ(agx_shader_compile(NULL, 0, AGX_STAGE_PIXEL, &r), AGX_SHADER_E_BAD_INPUT);
}

TEST(kind_names)
{
    CHECK_STR(agx_shader_kind_str(AGX_SHADER_DXBC_CONTAINER_DXIL), "dxbc-container+dxil");
    CHECK_STR(agx_shader_kind_str(AGX_SHADER_DXBC_CONTAINER_DXBC), "dxbc-container+sm5");
    CHECK_STR(agx_shader_kind_str(AGX_SHADER_DXIL_RAW), "dxil-bitcode");
    CHECK_STR(agx_shader_kind_str(AGX_SHADER_DXBC_TOKENS), "dxbc-tokens");
    CHECK_STR(agx_shader_kind_str(AGX_SHADER_UNKNOWN), "unknown");
}
