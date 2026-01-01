// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* PSINARR (LINKAGE2): agx_dxbc_wrap_ps_arrays builds the container that IDxbcConverter::Convert turns into one multi-row element per dcl_indexrange of the pixel inputs (ConvertInDriver cannot: its
 * entries have no row count).  Oracle: vkd3d shader-interstage-interface.shader_test :221 (`mov o0, v[r0.x + 1]`, `dcl_indexrange v1.xyzw 3`, ps_4_0).  The container below was run through dxilconv on build-vm
 * (tools/dxbcfe dxbc2dxil_probe, 2026-12-01): Convert gives `!{i32 1, !"_in1", i8 9, i8 0, !{i32 0, i32 1, i32 2}, i8 2, i32 3 (rows), i8 4, i32 1 (start row), i8 0, null}`; the in-driver form of the same tokens
 * gives three one-row elements _in0 .. _in2.  The DXBC hash is checked by dxilconv (a zero hash is E_FAIL): agx_dxbc_hash must equal fxc's for the same bytes (the vkd3d hex container, 0x57a328e3 ...). */
#include <string.h>
#include <stdlib.h>
#include "agx_test.h"
#include "agxumd_dxbc.h"

static const uint32_t tok_sif221[38] = {
    0x00000040u, 0x00000026u, 0x04000059u, 0x00208e46u, 0x00000000u, 0x00000001u,
    0x03001062u, 0x001010f2u, 0x00000001u, 0x03001062u, 0x001010f2u, 0x00000002u,
    0x03001062u, 0x001010f2u, 0x00000003u, 0x03000065u, 0x001020f2u, 0x00000000u,
    0x02000068u, 0x00000001u, 0x0400005bu, 0x001010f2u, 0x00000001u, 0x00000003u,
    0x06000036u, 0x00100012u, 0x00000000u, 0x0020803au, 0x00000000u, 0x00000000u,
    0x07000036u, 0x001020f2u, 0x00000000u, 0x00d01e46u, 0x00000001u, 0x0010000au,
    0x00000000u, 0x0100003eu,
};

static const uint32_t want_container[99] = {
    0x43425844u, 0x00aed6d6u, 0xc86293ceu, 0xe251dba9u, 0xd589e2a8u, 0x00000001u,
    0x0000018cu, 0x00000003u, 0x0000002cu, 0x000000ccu, 0x00000158u, 0x52444853u,
    0x00000098u, 0x00000040u, 0x00000026u, 0x04000059u, 0x00208e46u, 0x00000000u,
    0x00000001u, 0x03001062u, 0x001010f2u, 0x00000001u, 0x03001062u, 0x001010f2u,
    0x00000002u, 0x03001062u, 0x001010f2u, 0x00000003u, 0x03000065u, 0x001020f2u,
    0x00000000u, 0x02000068u, 0x00000001u, 0x0400005bu, 0x001010f2u, 0x00000001u,
    0x00000003u, 0x06000036u, 0x00100012u, 0x00000000u, 0x0020803au, 0x00000000u,
    0x00000000u, 0x07000036u, 0x001020f2u, 0x00000000u, 0x00d01e46u, 0x00000001u,
    0x0010000au, 0x00000000u, 0x0100003eu, 0x4e475349u, 0x00000084u, 0x00000004u,
    0x00000008u, 0x00000068u, 0x00000000u, 0x00000001u, 0x00000003u, 0x00000000u,
    0x0000000fu, 0x00000074u, 0x00000000u, 0x00000000u, 0x00000003u, 0x00000001u,
    0x00000f0fu, 0x00000079u, 0x00000001u, 0x00000000u, 0x00000003u, 0x00000002u,
    0x00000f0fu, 0x0000007eu, 0x00000002u, 0x00000000u, 0x00000003u, 0x00000003u,
    0x00000f0fu, 0x505f5653u, 0x7469736fu, 0x006e6f69u, 0x316e695fu, 0x6e695f00u,
    0x695f0031u, 0xab00316eu, 0x4e47534fu, 0x0000002cu, 0x00000001u, 0x00000008u,
    0x00000020u, 0x00000000u, 0x00000000u, 0x00000003u, 0x00000000u, 0x0000000fu,
    0x545f5653u, 0x65677261u, 0xabab0074u,
};

/* the vkd3d hex container of :221 as fxc / d3dcompiler wrote it (hash 57a328e3 0a426638 3b5bc606 238b6ccf) */
static const uint32_t fxc_container[97] = {
    0x43425844u, 0x57a328e3u, 0x0a426638u, 0x3b5bc606u, 0x238b6ccfu, 0x00000001u,
    0x00000184u, 0x00000003u, 0x0000002cu, 0x000000b0u, 0x000000e4u, 0x4e475349u,
    0x0000007cu, 0x00000004u, 0x00000008u, 0x00000068u, 0x00000000u, 0x00000001u,
    0x00000003u, 0x00000000u, 0x0000000fu, 0x00000074u, 0x00000000u, 0x00000000u,
    0x00000003u, 0x00000001u, 0x00000f0fu, 0x00000074u, 0x00000001u, 0x00000000u,
    0x00000003u, 0x00000002u, 0x00000f0fu, 0x00000074u, 0x00000002u, 0x00000000u,
    0x00000003u, 0x00000003u, 0x00000f0fu, 0x505f5653u, 0x7469736fu, 0x006e6f69u,
    0x4f4c4f43u, 0xabab0052u, 0x4e47534fu, 0x0000002cu, 0x00000001u, 0x00000008u,
    0x00000020u, 0x00000000u, 0x00000000u, 0x00000003u, 0x00000000u, 0x0000000fu,
    0x545f5653u, 0x65677261u, 0xabab0074u, 0x52444853u, 0x00000098u, 0x00000040u,
    0x00000026u, 0x04000059u, 0x00208e46u, 0x00000000u, 0x00000001u, 0x03001062u,
    0x001010f2u, 0x00000001u, 0x03001062u, 0x001010f2u, 0x00000002u, 0x03001062u,
    0x001010f2u, 0x00000003u, 0x03000065u, 0x001020f2u, 0x00000000u, 0x02000068u,
    0x00000001u, 0x0400005bu, 0x001010f2u, 0x00000001u, 0x00000003u, 0x06000036u,
    0x00100012u, 0x00000000u, 0x0020803au, 0x00000000u, 0x00000000u, 0x07000036u,
    0x001020f2u, 0x00000000u, 0x00d01e46u, 0x00000001u, 0x0010000au, 0x00000000u,
    0x0100003eu,
};

static void sigs_sif221(agx_dxbc_sig_entry in[4], agx_dxbc_sig_entry *ou, agx_dxbc_sigs *s)
{
    uint32_t k;

    memset(in, 0, 4 * sizeof *in); memset(ou, 0, sizeof *ou);
    for (k = 0; k < 4; k++) { in[k].reg = k; in[k].mask = 15; in[k].component_type = 3; }
    in[0].system_value = 1;                                     /* SV_Position */
    ou->reg = 0; ou->mask = 15; ou->component_type = 3;
    memset(s, 0, sizeof *s);
    s->in = in; s->nin = 4; s->out = ou; s->nout = 1;
}

TEST(wrap_builds_the_dxilconv_verified_container)
{
    agx_dxbc_sig_entry in[4], ou;
    agx_dxbc_sigs s;
    void *c = NULL;
    size_t n = 0;

    sigs_sif221(in, &ou, &s);
    CHECK_EQ(agx_dxbc_wrap_ps_arrays(tok_sif221, sizeof tok_sif221, &s, &c, &n), 1);
    CHECK_EQ(n, sizeof want_container);
    CHECK(c && memcmp(c, want_container, n) == 0);
    agx_dxbc_free(c);
}

TEST(hash_equals_fxc_container_hash)
{
    uint8_t h[16];

    agx_dxbc_hash((const uint8_t *)fxc_container + 20, sizeof fxc_container - 20, h);
    CHECK(memcmp(h, (const uint8_t *)fxc_container + 4, 16) == 0);
}

TEST(not_applicable_shapes_are_left_alone)
{
    agx_dxbc_sig_entry in[4], ou;
    agx_dxbc_sigs s;
    uint32_t tk[sizeof tok_sif221 / 4];
    void *c = NULL;
    size_t n = 0;

    sigs_sif221(in, &ou, &s);
    memcpy(tk, tok_sif221, sizeof tk);
    tk[0] = (1u << 16) | (4u << 4);                             /* a vertex program: no */
    CHECK_EQ(agx_dxbc_wrap_ps_arrays(tk, sizeof tk, &s, &c, &n), 0);
    sigs_sif221(in, &ou, &s);
    ou.system_value = 65;                                       /* a depth output: ConvertInDriver keeps it */
    CHECK_EQ(agx_dxbc_wrap_ps_arrays(tok_sif221, sizeof tok_sif221, &s, &c, &n), 0);
    sigs_sif221(in, &ou, &s);
    s.nin = 3;                                                  /* register 3 of the range has no entry */
    CHECK_EQ(agx_dxbc_wrap_ps_arrays(tok_sif221, sizeof tok_sif221, &s, &c, &n), 0);
    sigs_sif221(in, &ou, &s);
    in[2].mask = 3;                                             /* the rows of one array differ in mask */
    CHECK_EQ(agx_dxbc_wrap_ps_arrays(tok_sif221, sizeof tok_sif221, &s, &c, &n), 0);
    CHECK(c == NULL);
}

TEST(dxil_part_is_the_bare_program)
{
    uint8_t c[64 + 16];
    size_t off = 0, len = 0;

    memset(c, 0, sizeof c);
    memcpy(c, "DXBC", 4); c[28] = 2;
    c[32] = 40; c[36] = 56;                                      /* two parts: PSV0 (4 bytes), DXIL (8 bytes) */
    memcpy(c + 40, "PSV0", 4); c[44] = 4;
    memcpy(c + 56, "DXIL", 4); c[60] = 8;
    CHECK_EQ(agx_dxbc_dxil_part(c, sizeof c, &off, &len), 1);
    CHECK_EQ(off, 64u); CHECK_EQ(len, 8u);
    c[60] = 100;                                                 /* a part that runs past the container */
    CHECK_EQ(agx_dxbc_dxil_part(c, sizeof c, &off, &len), 0);
}
