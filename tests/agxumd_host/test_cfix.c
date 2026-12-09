// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Regression tests for bounds and initialisation defects of the UMD C code that a second implementation of the same code made visible.
 * Each test fails on the code before its fix. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agxumd_gg.h"
#include "agxumd_rtc.h"

static void le32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }

/* a DXBC container with an empty ISG1 and an OSG1 of nout elements, each COLOR index 0 (undefined system value, register i) */
static size_t synth_vs_outputs(uint8_t *b, uint32_t nout)
{
    static const char name[] = "COLOR";
    uint32_t osg = 8 + 32 * nout + (uint32_t)sizeof name, i;
    uint32_t o_isg = 40, o_osg = 40 + 8 + 8;
    uint8_t *p;

    memset(b, 0, 4096);
    memcpy(b, "DXBC", 4);
    le32(b + 28, 2);
    le32(b + 32, o_isg); le32(b + 36, o_osg);
    memcpy(b + o_isg, "ISG1", 4); le32(b + o_isg + 4, 8);
    le32(b + o_isg + 8, 0); le32(b + o_isg + 12, 8);
    memcpy(b + o_osg, "OSG1", 4); le32(b + o_osg + 4, osg);
    p = b + o_osg + 8;
    le32(p, nout); le32(p + 4, 8);
    for (i = 0; i < nout; i++) {
        uint8_t *e = p + 8 + 32 * i;

        le32(e + 4, 8 + 32 * nout);       /* name offset (from the payload start) */
        le32(e + 20, i);                  /* register */
    }
    memcpy(p + 8 + 32 * nout, name, sizeof name);
    return o_osg + 8 + osg;
}

TEST(a_vertex_shader_with_more_outputs_than_the_key_holds_is_refused)
{
    uint8_t b[4096];
    agx_rtc_key k;
    char why[200] = "";
    size_t n;

    n = synth_vs_outputs(b, AGX_RTC_MAX_MAP);
    CHECK_EQ(agx_rtc_vs_key_ex(b, n, NULL, 0, NULL, &k, why, sizeof why), 0);
    CHECK_EQ(k.nvout, AGX_RTC_MAX_MAP);
    n = synth_vs_outputs(b, AGX_RTC_MAX_MAP + 1);
    CHECK(agx_rtc_vs_key_ex(b, n, NULL, 0, NULL, &k, why, sizeof why) != 0);
    CHECK(strstr(why, "vertex outputs") != NULL);
    CHECK(k.nvout <= AGX_RTC_MAX_MAP);
}

/* text guards (the Windows glue does not build on the host) */
static char *slurp(const char *path)
{
    FILE *f = fopen(path, "rb");
    char *b;
    long n;

    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    b = (char *)calloc(1, (size_t)n + 1);
    if (b && fread(b, 1, (size_t)n, f) != (size_t)n) {
        free(b);
        b = NULL;
    }
    fclose(f);
    return b;
}

TEST(destroying_the_context_of_the_in_flight_record_clears_the_context_pointer)
{
    char *w = slurp("../../win/gpu/agxumd/agxumd_kmt_win.c");
    const char *d;

    CHECK(w != NULL);
    if (!w)
        return;
    d = strstr(w, "kwait_fence_destroy(k, c);");
    CHECK(d != NULL);
    if (d) {
        const char *e = strstr(d, "free(c);");

        CHECK(e != NULL);
        CHECK(e != NULL && strstr(d, "k->pend_ctx = NULL;") != NULL && strstr(d, "k->pend_ctx = NULL;") < e);
        CHECK(e != NULL && strstr(d, "if (k->pend_ctx == c) {") != NULL && strstr(d, "if (k->pend_ctx == c) {") < e);
    }
    free(w);
}

/* the list DDI's viewport / scissor entry points hand the recorder `count` entries, so each must convert `count` (up to the recorder's 16) of them, not the first one only */
TEST(the_list_ddi_converts_every_viewport_and_scissor_it_hands_on)
{
    char *w = slurp("../../win/gpu/agxumd/agxumd_ddi_list.c");
    const char *v, *s, *end;

    CHECK(w != NULL);
    if (!w)
        return;
    v = strstr(w, "agx_list3d_pfnRsSetViewports(");
    s = strstr(w, "agx_list3d_pfnRsSetScissorRects(");
    end = strstr(w, "agx_list3d_pfnSetPipelineState(");
    CHECK(v != NULL && s != NULL && end != NULL && v < s && s < end);
    if (v && s && end) {
        CHECK(strstr(v, "agx_viewport vp[16];") != NULL && strstr(v, "agx_viewport vp[16];") < s);
        CHECK(strstr(v, "vp[i].x = v[i].TopLeftX;") != NULL && strstr(v, "vp[i].x = v[i].TopLeftX;") < s);
        CHECK(strstr(v, "agx_flist_set_viewports(&l->fl, n, vp);") != NULL && strstr(v, "agx_flist_set_viewports(&l->fl, n, vp);") < s);
        CHECK(strstr(s, "agx_rect sc[16];") != NULL && strstr(s, "agx_rect sc[16];") < end);
        CHECK(strstr(s, "sc[i].left = r[i].left;") != NULL && strstr(s, "sc[i].left = r[i].left;") < end);
        CHECK(strstr(s, "agx_flist_set_scissors(&l->fl, n, sc);") != NULL && strstr(s, "agx_flist_set_scissors(&l->fl, n, sc);") < end);
    }
    free(w);
}

#include "agxumd_prerast.h"

/* A12: a declaration whose operand words lie past the end of the token buffer is not read (the buffer is exactly nbytes long: the sanitizer reports a read past it) */
TEST(a_truncated_geometry_shader_token_stream_is_not_read_past_its_end)
{
    static const struct { uint32_t op; uint32_t words; } cut[] = { { 0x5eu, 2u }, { 0xceu, 2u }, { 0x8fu, 3u } };
    unsigned k;

    for (k = 0; k < sizeof cut / sizeof cut[0]; k++) {
        uint32_t *t = (uint32_t *)malloc(4 * sizeof(uint32_t));
        agx_prerast_gs_info gi;

        CHECK(t != NULL);
        if (!t)
            return;
        t[0] = 2u << 16;                               /* geometry shader */
        t[1] = 4u;                                     /* the length token: 4 words in all */
        t[2] = 0x5du | (3u << 11) | (1u << 24);        /* dcl_inputprimitive triangle (1 word) */
        t[3] = cut[k].op | (cut[k].words << 24);       /* the last word: a declaration that wants words behind it */
        CHECK(agx_prerast_gs_parse(t, 4u * sizeof(uint32_t), &gi) != 0);   /* incomplete: refused, and no read past t[3] */
        free(t);
    }
}

#include "agxumd_shader.h"

/* A13: a bare DXIL program whose bitcode part is shorter than the 4-byte magic compared at its start is refused (the buffer is exactly the declared size: the sanitizer reports a read past it) */
TEST(a_bare_dxil_program_with_a_bitcode_part_shorter_than_the_magic_is_refused)
{
    uint8_t *b = (uint8_t *)calloc(1, 24);
    agx_shader_info info;

    CHECK(b != NULL);
    if (!b)
        return;
    le32(b + 0, 0x60u);              /* SM 6.0 pixel program */
    le32(b + 4, 6u);                 /* SizeInUint32: 24 bytes */
    le32(b + 8, 0x4C495844u);        /* "DXIL" */
    le32(b + 12, 0x100u);
    le32(b + 16, 16u);               /* BitcodeOffset: the part starts at byte 24 = the end of the buffer */
    le32(b + 20, 0u);                /* BitcodeSize */
    CHECK(agx_shader_classify(b, 24, &info) != 0);
    free(b);
    b = (uint8_t *)calloc(1, 28);                /* the same with 3 bytes of "bitcode" inside the buffer: still shorter than the magic */
    CHECK(b != NULL);
    if (!b)
        return;
    le32(b + 0, 0x60u); le32(b + 4, 7u); le32(b + 8, 0x4C495844u); le32(b + 12, 0x100u); le32(b + 16, 16u); le32(b + 20, 3u);
    CHECK(agx_shader_classify(b, 28, &info) != 0);
    free(b);
}

/* A14 / A15 live in code the host groups cannot drive with a hand-made record (the recorder never leaves a hole in the viewport slots; the H.264 build needs a decoder heap and a stream): text guards */
TEST(the_scene_builder_zeroes_its_viewport_and_scissor_state)
{
    char *s = slurp("../../win/gpu/agxumd/agxumd_scene.c");

    CHECK(s != NULL);
    if (!s)
        return;
    CHECK(strstr(s, "agx_scene_viewport vp = {0};") != NULL);
    CHECK(strstr(s, "agx_scene_rect sc = {0};") != NULL);
    CHECK(strstr(s, "agx_scene_viewport vpa[16] = {{0}};") != NULL);
    CHECK(strstr(s, "agx_scene_rect sca[16] = {{0}};") != NULL);
    free(s);
}

TEST(the_h264_frame_build_resets_the_concealed_flag_that_sits_behind_fp)
{
    char *s = slurp("../../win/gpu/agxumd/agxumd_vdec.c");
    const char *m, *c;

    CHECK(s != NULL);
    if (!s)
        return;
    m = strstr(s, "memset(fr, 0, offsetof(agx_vdec_frame, fp));");
    c = strstr(s, "fr->concealed = 0;");
    CHECK(m != NULL && c != NULL && m < c && c < m + 200);
    free(s);
}
