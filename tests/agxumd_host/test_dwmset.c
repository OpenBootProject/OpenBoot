// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Run 152 (INTEGRATION.md 153): DWM's real shader set in one command list.  dwm's pipelines (the DXIL programs of run 134, ./scratch/h-artifacts/m2/agx-int-134-hw/run/shaderdump-dwm, the bytes the
 * compiler gets) are compiled through the front with the REAL compiler, then ONE list draws with every pipeline that compiled: the generator must place all their code (the USC pool grows
 * past the 64 KiB base) instead of refusing the list with "USC_HEAP: pipeline.code_... does not fit in the pool".
 * Needs the compiler library (make dwmset_lib); without it, or without the dump directory, the test SKIPs visibly.  AGX_DWMSET_DIR overrides the directory. */
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agxumd_front.h"
#include "agxumd_gen1.h"
#include "agxumd_kmt_fake.h"
#include "agxumd_m2.h"
#include "agxumd_rtc.h"

#define USC_BASE AGX_UMD_USC_EXEC_BASE
#define MAXSH 64
#define PACKDIR "./scratch/agxgen/s3/packs/"
#define LOADDIR "./scratch/agx-load-build2/batch/packs/"     /* the Load class template (LOAD.md): the UMD embeds it, the host reads the batch file */

static uint8_t *slurp(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    uint8_t *b;
    long n;

    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    b = malloc(n ? (size_t)n : 1);
    if (!b || fread(b, 1, (size_t)n, f) != (size_t)n) {
        fclose(f);
        free(b);
        return NULL;
    }
    fclose(f);
    *len = (size_t)n;
    return b;
}

static char g_log[1 << 18];
static void cap_log(void *u, const char *line)
{
    size_t n = strlen(g_log);

    (void)u;
    if (n + strlen(line) + 2 < sizeof g_log)
        snprintf(g_log + n, sizeof g_log - n, "%s\n", line);
}
static int g_err;
static void cap_err(void *u, int e) { (void)u; (void)e; g_err++; }

typedef struct { uint8_t *b; size_t n; char name[300]; } blob;

static unsigned load_set(const char *dir, const char *suffix, blob *out, unsigned cap)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    unsigned n = 0;
    size_t sl = strlen(suffix);

    if (!d)
        return 0;
    while ((e = readdir(d)) && n < cap) {
        size_t l = strlen(e->d_name);

        if (l > sl && !strcmp(e->d_name + l - sl, suffix)) {
            snprintf(out[n].name, sizeof out[n].name, "%s/%s", dir, e->d_name);
            out[n].b = slurp(out[n].name, &out[n].n);
            if (out[n].b)
                n++;
        }
    }
    closedir(d);
    return n;
}

TEST(dwm_real_shader_set_builds_as_one_list_without_a_usc_heap_refusal)
{
    const char *dir = getenv("AGX_DWMSET_DIR") ? getenv("AGX_DWMSET_DIR") : "./scratch/h-artifacts/m2/agx-int-134-hw/run/shaderdump-dwm";
    static blob vs[MAXSH], ps[MAXSH];
    static const char *const pn[4] = { "s2_r6_both_own", "s3_tex_own", "s3_depth_a_own", "s2_r6_both_own_load" };
    uint8_t *pk[4] = { 0 };
    size_t pl[4] = { 0 };
    unsigned nvs, nps, i, j, built = 0;
    agx_kmt *k;
    agx_front *f;
    agx_front_config fc;
    agx_front_pack fp[4];
    agx_front_shader svs[MAXSH], sps[MAXSH];
    agx_kmt_alloc rt, tex, up;
    void *cpu = NULL;
    agx_kmt_ctx *ctx = NULL;
    agx_flist fl;
    agx_target tgt;
    agx_viewport vp = { 0, 0, 256.0f, 256.0f, 0.0f, 1.0f };
    agx_gen1_rtsize rsz;
    agx_flist *lists[1];
    uint64_t fence = 0;
    int ids[MAXSH], nids = 0, nfail = 0;
    char path[512];

    if (!agx_rtc_available()) { agx_skip("the compiler library is not linked (make dwmset_lib)"); return; }
    nvs = load_set(dir, ".vs.dxil", vs, MAXSH);
    nps = load_set(dir, ".ps.dxil", ps, MAXSH);
    for (i = 0; i < 4; i++) {
        snprintf(path, sizeof path, "%s%s.pack", i == 3 ? LOADDIR : PACKDIR, pn[i]);
        pk[i] = slurp(path, &pl[i]);
    }
    if (!nvs || !nps || !pk[0] || !pk[1] || !pk[2] || !pk[3]) { agx_skip("DWM shader dump or template packs not readable"); goto out; }
    k = agx_kmt_fake_open();
    memset(&fc, 0, sizeof fc);
    fc.log = cap_log;
    fc.rtc_mode = AGX_RTC_MODE_AUTO;
    fp[0].vs_key = AGX_M2_VS_KEY; fp[0].ps_key = AGX_M2_PS_KEY; fp[0].data = pk[0]; fp[0].len = pl[0];
    fp[1].vs_key = AGX_M2_TEX_VS_KEY; fp[1].ps_key = AGX_M2_TEX_PS_KEY; fp[1].data = pk[1]; fp[1].len = pl[1];
    fp[2].vs_key = AGX_M2_DEPTH_VS_KEY; fp[2].ps_key = AGX_M2_DEPTH_PS_KEY; fp[2].data = pk[2]; fp[2].len = pl[2];
    fp[3].vs_key = AGX_M2_LOAD_VS_KEY; fp[3].ps_key = AGX_M2_LOAD_PS_KEY; fp[3].data = pk[3]; fp[3].len = pl[3];
    fc.packs = fp; fc.npacks = 4;
    fc.rtc_tpl_vs = AGX_M2_VS_KEY; fc.rtc_tpl_ps = AGX_M2_PS_KEY;
    fc.rtc_tpl_tex_vs = AGX_M2_TEX_VS_KEY; fc.rtc_tpl_tex_ps = AGX_M2_TEX_PS_KEY;
    fc.rtc_tpl_depth_vs = AGX_M2_DEPTH_VS_KEY; fc.rtc_tpl_depth_ps = AGX_M2_DEPTH_PS_KEY;
    fc.rtc_tpl_load_vs = AGX_M2_LOAD_VS_KEY; fc.rtc_tpl_load_ps = AGX_M2_LOAD_PS_KEY;
    f = agx_front_create(k, &fc);
    CHECK(f != NULL);
    if (!f)
        goto out;
    CHECK_EQ(agx_gen1_rt_size(agx_gen1_rt_format(AGX_DXGI_R8G8B8A8_UNORM), 256, 256, &rsz), 0);
    CHECK_EQ(agx_kmt_alloc_buffer_at(k, AGX_GEN1_RT_VA, rsz.alloc, AGX_ALLOC_KIND_TARGET, 0, NULL, &rt), 0);
    memset(&tgt, 0, sizeof tgt);
    tgt.gpu_va = rt.gpu_va; tgt.size_bytes = rt.size; tgt.width = 256; tgt.height = 256; tgt.pitch_bytes = 256 * 4;
    tgt.format = AGX_FMT_RGBA8_UNORM; tgt.resource_id = 1; tgt.layout = AGX_LAYOUT_COMPRESSED; tgt.dxgi_format = AGX_DXGI_R8G8B8A8_UNORM;
    agx_kmt_alloc_buffer(k, 0x8000, AGX_ALLOC_KIND_BUFFER, 0, NULL, &tex);
    CHECK_EQ(agx_kmt_alloc_buffer(k, 0x4000, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &up), 0);
    CHECK_EQ(agx_kmt_lock(k, &up, &cpu), 0);
    memset(cpu, 0x80, up.size);
    CHECK_EQ(agx_kmt_unlock(k, &up), 0);
    CHECK_EQ(agx_front_heap_register(f, &up), 0);
    for (i = 0; i < nvs; i++)
        CHECK_EQ(agx_front_shader_create(f, AGX_STAGE_VERTEX, vs[i].b, vs[i].n, &svs[i]), 0);
    for (i = 0; i < nps; i++)
        CHECK_EQ(agx_front_shader_create(f, AGX_STAGE_PIXEL, ps[i].b, ps[i].n, &sps[i]), 0);
    /* every vertex program with every pixel program that registers: the first MAXSH pairs the compiler and the registry take */
    for (i = 0; i < nvs; i++)
        for (j = 0; j < nps && nids < MAXSH; j++) {
            agx_front_pso_desc d;
            agx_pso_state pst;

            if ((i + j) % 3)               /* a spread of pairs, not the whole cross product */
                continue;
            memset(&d, 0, sizeof d);
            d.id = 1 + (uint32_t)nids; d.num_rt = 1; d.rtv_format = AGX_DXGI_R8G8B8A8_UNORM; d.topology_is_triangle = 1; d.topology_type = 3;
            agx_front_default_state(&pst);
            pst.have_raster = 1; pst.cull_mode = 1;
            d.state = &pst;
            if (agx_front_pso_create(f, &d, &svs[i], &sps[j]) == 0)
                ids[nids++] = (int)d.id;
            else if (getenv("AGX_DWMSET_V")) {
                printf("      pair %u/%u refused\n", i, j);
                nfail++;
            }
        }
    printf("      %u vertex + %u pixel programs, %d pipelines registered\n", nvs, nps, nids);
    if (getenv("AGX_DWMSET_V") && nfail)
        printf("%s", g_log);
    CHECK(nids >= 6);
    /* group 0: ONE list with every pipeline (many shader pairs in one pass); then lists of 2, 3 and 4 pipelines each (the passes of dwm's run 152: "pass 0 of 3" with code_e100 0xb00 at +0xfac0) */
    for (unsigned grp = 0; grp < 4; grp++) {
        unsigned per = grp == 0 ? (unsigned)nids : grp + 1;

        for (unsigned w = 0; w < (grp == 0 ? 1u : 4u); w++) {      /* 13 lists in all: the fake kernel keeps 16 submissions */
            unsigned first = grp == 0 ? 0 : (w * 17u) % ((unsigned)nids - per), last = first + per < (unsigned)nids ? first + per : (unsigned)nids;

            agx_flist_init(&fl, f, cap_err, NULL);
            g_err = 0;
            {
                agx_copy_texture ct;

                memset(&ct, 0, sizeof ct);
                ct.dst_resource_id = 3; ct.dst_subresource = 0; ct.dst_width = 4; ct.dst_height = 4; ct.dst_format = AGX_DXGI_R8G8B8A8_UNORM;
                ct.src_va = up.gpu_va; ct.src_format = AGX_DXGI_R8G8B8A8_UNORM; ct.src_width = 4; ct.src_height = 4; ct.src_depth = 1;
                ct.src_row_pitch = 256; ct.src_slice_pitch = 256 * 4;
                agx_flist_copy_texture(&fl, &ct);
            }
            agx_flist_set_render_targets(&fl, 1, &tgt, NULL);
            agx_flist_set_viewports(&fl, 1, &vp);
            agx_flist_set_topology(&fl, AGX_TOPO_TRIANGLELIST);
            {
                agx_srv srv;
                agx_sampler_desc smp;

                memset(&srv, 0, sizeof srv);
                srv.resource_id = 3; srv.gpu_va = tex.gpu_va; srv.size_bytes = tex.size; srv.width = 4; srv.height = 4; srv.pitch_bytes = 16;
                srv.dxgi_format = AGX_DXGI_R8G8B8A8_UNORM; srv.view_format = AGX_DXGI_R8G8B8A8_UNORM; srv.layout = AGX_LAYOUT_LINEAR; srv.mip_levels = 1; srv.swizzle = 0x1688;
                agx_flist_set_srv(&fl, 0, &srv);
                memset(&smp, 0, sizeof smp);
                smp.filter = 0; smp.addr_u = smp.addr_v = smp.addr_w = 3; smp.max_anisotropy = 1; smp.compare_func = 8; smp.max_lod = 3.4028234663852886e+38f;
                agx_flist_set_sampler(&fl, 0, &smp);          /* s0 bound next to programs that sample nothing / only Load: the BIND+0xda2 shape */
            }
            for (i = first; i < last; i++) {
                agx_flist_set_pipeline(&fl, (uint32_t)ids[i]);
                agx_flist_draw(&fl, 3, 1, 0, 0);
                built++;
            }
            agx_flist_barrier(&fl, 0, 0, 0);
            CHECK_EQ(agx_flist_close(&fl), 0);
            if (!ctx)
                CHECK_EQ(agx_kmt_ctx_create(k, NULL, USC_BASE, &ctx), 0);
            lists[0] = &fl;
            g_log[0] = 0;
            CHECK_EQ(agx_front_execute(f, ctx, lists, 1, &fence), 0);
            if (strstr(g_log, "refused") || strstr(g_log, "does not fit") || strstr(g_log, "overwrites"))
                printf("      list %u..%u: execute log:\n%s", first, last, g_log);
            CHECK(strstr(g_log, "USC_HEAP") == NULL);
            CHECK(strstr(g_log, "overwrites a different byte") == NULL);
            CHECK_EQ(agx_front_exec_refusals(f), 0u);
            CHECK_EQ(g_err, 0);
            if (g_err || agx_front_exec_refusals(f))
                goto done;
            agx_flist_free(&fl);
            agx_gen1_release(agx_front_gen1(f));              /* generator v1 hands out one pass at a time */
        }
    }
    CHECK(built >= (unsigned)nids);
    goto cleanup;
done:
    agx_flist_free(&fl);
cleanup:
    for (i = 0; i < nvs; i++)
        agx_front_shader_free(&svs[i]);
    for (i = 0; i < nps; i++)
        agx_front_shader_free(&sps[i]);
    agx_kmt_ctx_destroy(k, ctx);
    agx_front_destroy(f);
    agx_kmt_close(k);
out:
    for (i = 0; i < 4; i++)
        free(pk[i]);
    for (i = 0; i < nvs; i++)
        free(vs[i].b);
    for (i = 0; i < nps; i++)
        free(ps[i].b);
}

typedef struct { uint64_t ib_off; uint32_t ib_size, fmt, count, first; int32_t base; } ibdraw;

/* Run 153b: DWM's lists switch index buffers (and leave other vertex slots bound) between the draws of one pass.  One list, one pass: indexed draws over six index buffers (sub-allocations of one dynamic
 * chunk, as dwm binds them: the same size at other addresses, two of them 64 KiB or more so they are bound in place), a vertex buffer of slot 0 plus stale buffers in slots 1 and 2, a draw
 * with a first-index offset.  The generator must build it (it refused "draw 5: another index buffer than draw 0"). */
static void run_ib_pass(const ibdraw *seq, unsigned nseq)
{
    const char *dir = getenv("AGX_DWMSET_DIR") ? getenv("AGX_DWMSET_DIR") : "./scratch/h-artifacts/m2/agx-int-134-hw/run/shaderdump-dwm";
    static blob vs[MAXSH], ps[MAXSH];
    static const char *const pn[4] = { "s2_r6_both_own", "s3_tex_own", "s3_depth_a_own", "s2_r6_both_own_load" };
    uint8_t *pk[4] = { 0 };
    size_t pl[4] = { 0 };
    unsigned nvs, nps, i, j;
    agx_kmt *k;
    agx_front *f;
    agx_front_config fc;
    agx_front_pack fp[4];
    agx_front_shader svs[MAXSH], sps[MAXSH];
    agx_kmt_alloc rt, chunk, big;
    void *cpu = NULL;
    agx_kmt_ctx *ctx = NULL;
    agx_flist fl;
    agx_target tgt;
    agx_viewport vp = { 0, 0, 256.0f, 256.0f, 0.0f, 1.0f };
    agx_gen1_rtsize rsz;
    agx_flist *lists[1];
    uint64_t fence = 0;
    int pso = 0;
    char path[512];

    if (!agx_rtc_available()) { agx_skip("the compiler library is not linked (make dwmset_lib)"); return; }
    nvs = load_set(dir, ".vs.dxil", vs, MAXSH);
    nps = load_set(dir, ".ps.dxil", ps, MAXSH);
    for (i = 0; i < 4; i++) {
        snprintf(path, sizeof path, "%s%s.pack", i == 3 ? LOADDIR : PACKDIR, pn[i]);
        pk[i] = slurp(path, &pl[i]);
    }
    if (!nvs || !nps || !pk[0] || !pk[1] || !pk[2] || !pk[3]) { agx_skip("DWM shader dump or template packs not readable"); goto out; }
    k = agx_kmt_fake_open();
    memset(&fc, 0, sizeof fc);
    fc.log = cap_log;
    fc.rtc_mode = AGX_RTC_MODE_AUTO;
    fp[0].vs_key = AGX_M2_VS_KEY; fp[0].ps_key = AGX_M2_PS_KEY; fp[0].data = pk[0]; fp[0].len = pl[0];
    fp[1].vs_key = AGX_M2_TEX_VS_KEY; fp[1].ps_key = AGX_M2_TEX_PS_KEY; fp[1].data = pk[1]; fp[1].len = pl[1];
    fp[2].vs_key = AGX_M2_DEPTH_VS_KEY; fp[2].ps_key = AGX_M2_DEPTH_PS_KEY; fp[2].data = pk[2]; fp[2].len = pl[2];
    fp[3].vs_key = AGX_M2_LOAD_VS_KEY; fp[3].ps_key = AGX_M2_LOAD_PS_KEY; fp[3].data = pk[3]; fp[3].len = pl[3];
    fc.packs = fp; fc.npacks = 4;
    fc.rtc_tpl_vs = AGX_M2_VS_KEY; fc.rtc_tpl_ps = AGX_M2_PS_KEY;
    fc.rtc_tpl_tex_vs = AGX_M2_TEX_VS_KEY; fc.rtc_tpl_tex_ps = AGX_M2_TEX_PS_KEY;
    fc.rtc_tpl_depth_vs = AGX_M2_DEPTH_VS_KEY; fc.rtc_tpl_depth_ps = AGX_M2_DEPTH_PS_KEY;
    fc.rtc_tpl_load_vs = AGX_M2_LOAD_VS_KEY; fc.rtc_tpl_load_ps = AGX_M2_LOAD_PS_KEY;
    f = agx_front_create(k, &fc);
    CHECK(f != NULL);
    if (!f)
        goto out;
    CHECK_EQ(agx_gen1_rt_size(agx_gen1_rt_format(AGX_DXGI_R8G8B8A8_UNORM), 256, 256, &rsz), 0);
    CHECK_EQ(agx_kmt_alloc_buffer_at(k, AGX_GEN1_RT_VA, rsz.alloc, AGX_ALLOC_KIND_TARGET, 0, NULL, &rt), 0);
    memset(&tgt, 0, sizeof tgt);
    tgt.gpu_va = rt.gpu_va; tgt.size_bytes = rt.size; tgt.width = 256; tgt.height = 256; tgt.pitch_bytes = 256 * 4;
    tgt.format = AGX_FMT_RGBA8_UNORM; tgt.resource_id = 1; tgt.layout = AGX_LAYOUT_COMPRESSED; tgt.dxgi_format = AGX_DXGI_R8G8B8A8_UNORM;
    CHECK_EQ(agx_kmt_alloc_buffer(k, 0x400000, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &chunk), 0);     /* dwm's 4 MiB dynamic chunk */
    CHECK_EQ(agx_kmt_lock(k, &chunk, &cpu), 0);
    for (i = 0; i < 0x400000 / 2; i++)
        ((uint16_t *)cpu)[i] = (uint16_t)(i % 5);
    CHECK_EQ(agx_kmt_unlock(k, &chunk), 0);
    CHECK_EQ(agx_front_heap_register(f, &chunk), 0);
    CHECK_EQ(agx_kmt_alloc_buffer(k, 0x40000, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &big), 0);
    CHECK_EQ(agx_front_heap_register(f, &big), 0);
    for (i = 0; i < nvs; i++)
        CHECK_EQ(agx_front_shader_create(f, AGX_STAGE_VERTEX, vs[i].b, vs[i].n, &svs[i]), 0);
    for (i = 0; i < nps; i++)
        CHECK_EQ(agx_front_shader_create(f, AGX_STAGE_PIXEL, ps[i].b, ps[i].n, &sps[i]), 0);
    for (i = 0; i < nvs && !pso; i++)
        for (j = 0; j < nps && !pso; j++) {
            agx_front_pso_desc d;
            agx_pso_state pst;

            memset(&d, 0, sizeof d);
            d.id = 1; d.num_rt = 1; d.rtv_format = AGX_DXGI_R8G8B8A8_UNORM; d.topology_is_triangle = 1; d.topology_type = 3;
            agx_front_default_state(&pst);
            pst.have_raster = 1; pst.cull_mode = 1;
            d.state = &pst;
            if (agx_front_pso_create(f, &d, &svs[i], &sps[j]) == 0)
                pso = 1;
        }
    CHECK(pso);
    if (!pso)
        goto cleanup;
    agx_flist_init(&fl, f, cap_err, NULL);
    g_err = 0;
    agx_flist_set_render_targets(&fl, 1, &tgt, NULL);
    agx_flist_set_viewports(&fl, 1, &vp);
    agx_flist_set_topology(&fl, AGX_TOPO_TRIANGLELIST);
    agx_flist_set_pipeline(&fl, 1);
    {
        agx_vertex_buffer vb[3];

        memset(vb, 0, sizeof vb);
        vb[0].slot = 0; vb[0].gpu_va = chunk.gpu_va + 0x200000; vb[0].size_bytes = 0x3000; vb[0].stride_bytes = 48;
        vb[1].slot = 1; vb[1].gpu_va = chunk.gpu_va + 0x210000; vb[1].size_bytes = 0x100; vb[1].stride_bytes = 16;      /* left bound by another pipeline */
        vb[2].slot = 2;                                                                                                   /* a NULL buffer */
        agx_flist_set_vertex_buffers(&fl, 0, 3, vb);
    }
    if (seq) {          /* the draws of a real pass: index buffer (address relative to the chunk, size, format), count, first index, base vertex */
        for (i = 0; i < nseq; i++) {
            agx_flist_set_index_buffer(&fl, chunk.gpu_va + seq[i].ib_off, seq[i].ib_size, seq[i].fmt);
            agx_flist_draw_indexed(&fl, seq[i].count, 1, seq[i].first, seq[i].base, 0);
        }
    } else {
        for (i = 0; i < 8; i++) {
            /* six small views of the chunk (the dwm shape: 0x3f00 bytes at 0x150100, 0x19b500, ...), then two of 64 KiB and more (in place) */
            const uint64_t off = i < 6 ? 0x100u + i * 0x45400u : 0x80000u + (i - 6) * 0x20000u;
            const uint32_t size = i < 6 ? 0x3f00u : 0x10000u + (i - 6) * 0x4000u;

            agx_flist_set_index_buffer(&fl, chunk.gpu_va + off, size, i == 3 ? 42u : 57u);        /* R32_UINT / R16_UINT */
            agx_flist_draw_indexed(&fl, 6, 1, i == 4 ? 12 : 0, 0, 0);
            if (i == 2)                                                        /* the same buffer again: one place */
                agx_flist_draw_indexed(&fl, 3, 1, 0, 0, 0);
        }
    }
    agx_flist_barrier(&fl, 0, 0, 0);
    CHECK_EQ(agx_flist_close(&fl), 0);
    CHECK_EQ(agx_kmt_ctx_create(k, NULL, USC_BASE, &ctx), 0);
    lists[0] = &fl;
    g_log[0] = 0;
    CHECK_EQ(agx_front_execute(f, ctx, lists, 1, &fence), 0);
    if (strstr(g_log, "refused") || strstr(g_log, "another index"))
        printf("      execute log:\n%s", g_log);
    CHECK(strstr(g_log, "another index buffer") == NULL);
    CHECK(strstr(g_log, "slot mask") == NULL);
    CHECK_EQ(agx_front_exec_refusals(f), 0u);
    CHECK_EQ(g_err, 0);
    agx_flist_free(&fl);
    agx_gen1_release(agx_front_gen1(f));
cleanup:
    for (i = 0; i < nvs; i++)
        agx_front_shader_free(&svs[i]);
    for (i = 0; i < nps; i++)
        agx_front_shader_free(&sps[i]);
    agx_kmt_ctx_destroy(k, ctx);
    agx_front_destroy(f);
    agx_kmt_close(k);
out:
    for (i = 0; i < 4; i++)
        free(pk[i]);
    for (i = 0; i < nvs; i++)
        free(vs[i].b);
    for (i = 0; i < nps; i++)
        free(ps[i].b);
}

TEST(dwm_like_pass_with_several_index_buffers_and_stale_vertex_slots_builds)
{
    run_ib_pass(NULL, 0);
}

/* The draw sequence of run 153b's first refused pass (dwm, "pass 3 of 8": 328 draws over five index buffers of one dynamic chunk, formats and first-index offsets as logged) replayed through the
 * front and the generator.  Reads the UMD log of the run; SKIPs when it is not there. */
TEST(replay_of_run_153b_dwm_pass_with_five_index_buffers_builds)
{
    const char *path = getenv("AGX_DWM153B_LOG") ? getenv("AGX_DWM153B_LOG") : "./scratch/h-artifacts/m2/agx-int-153b-hw/run/umdlog/umd-1928.log";
    FILE *fh = fopen(path, "r");
    static ibdraw seq[1024];
    static char line[8192];
    unsigned n = 0;

    if (!fh) { agx_skip("the run 153b dwm UMD log is not readable"); return; }
    while (fgets(line, sizeof line, fh) && n < 1024) {
        unsigned pass, of, draw, pipe, set, indexed, count, first, fmt;
        int base, off = 0;
        unsigned long long ibva, ibsz;

        if (sscanf(line, "%*[^]]] DWMH pre list 0 pass %u of %u draw %u pipe %u set %u indexed %u count %u inst %*u first %u base %d%n", &pass, &of, &draw, &pipe, &set, &indexed, &count, &first, &base, &off) < 9 ||
            pass != 3 || of != 8 || !indexed)
            continue;
        {
            const char *p = strstr(line, " ib 0x");

            if (!p || sscanf(p, " ib 0x%llx+0x%llx u%u", &ibva, &ibsz, &fmt) != 3)
                continue;
        }
        seq[n].ib_off = ibva - 0x6280150000ull; seq[n].ib_size = (uint32_t)ibsz; seq[n].fmt = fmt == 16 ? 57u : 42u; seq[n].count = count; seq[n].first = first; seq[n].base = base;
        if (seq[n].ib_off + seq[n].ib_size <= 0x400000u)
            n++;
    }
    fclose(fh);
    if (n < 100) { agx_skip("pass 3 of 8 draws not found in the log"); return; }
    printf("      replaying %u indexed draws of dwm pass 3 of 8\n", n);
    run_ib_pass(seq, n);
}
