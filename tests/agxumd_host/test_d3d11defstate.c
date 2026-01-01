// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The d3d11 runtime's default-state sequence right after CreateDevice (INTEGRATION 144 -> 145): it calls the setters of all six stages with NULL / zero, the geometry / hull / domain / stream-output
 * setters and the predicate included, and the device must stay alive: the stub policy of tools/gen_ddi.py (NOOP for the setters of unsupported stages, E_OUTOFMEMORY for creates of unsupported objects,
 * everything else E_NOTIMPL).  The policy table is the generated agxumd_ddi11_policy.h (the same modes the Windows stubs of agxumd_ddi11_gen.c pass to agx_d3d11_stub_hit); the portable half
 * agx_d3d11_dev_unimpl() is what the Windows wrapper calls.  Then a texture, a shader resource view and a draw: still no device error. */
#define AGX_D3D11_POLICY_TABLE 1
#include "agxumd_ddi11_policy.h"
#include "d11_t3_fx.h"

static const agx_d3d11_policy_row *policy_row(const char *name)
{
    size_t i;

    for (i = 0; i < sizeof agx_d3d11_policy / sizeof agx_d3d11_policy[0]; i++)
        if (strcmp(agx_d3d11_policy[i].name, name) == 0)
            return &agx_d3d11_policy[i];
    return NULL;
}

static void hit(agx_d3d11_dev *d, const char *name, int expect_mode)
{
    const agx_d3d11_policy_row *r = policy_row(name);
    /* GG6S: GS / HS / DS setters, SoSetTargets and DrawAuto are real entries; with their bit clear they log and set errors exactly as the stub mode the caller names */
    static agx_d3d11_policy_row gg6s;
    int once = 0;

    if (!r && (strstr(name, "pfnSoSetTargets") || strstr(name, "pfnDrawAuto") || strstr(name, "SetShader") || strstr(name, "SetConstantBuffers") || strstr(name, "SetSamplers"))) {
        gg6s.name = name;
        gg6s.mode = expect_mode;
        r = &gg6s;
    }
    CHECK(r != NULL);
    if (!r)
        return;
    CHECK_EQ(r->mode, expect_mode);
    agx_d3d11_dev_unimpl(d, name, &once, r->mode);
    agx_d3d11_dev_unimpl(d, name, &once, r->mode);       /* the second call: same effect, no second log line */
}

TEST(setters_of_unsupported_stages_are_accepted_without_a_device_error)
{
    static const char *const stages[] = { "Hs", "Ds", "Gs" };
    static const char *const what[] = { "SetShader", "SetShaderResources", "SetSamplers", "SetConstantBuffers", "SetShaderWithIfaces" };
    fx x;
    unsigned s, w;
    char name[96];

    fx_open(&x);
    for (s = 0; s < 3; s++)
        for (w = 0; w < 5; w++) {
            snprintf(name, sizeof name, "d3d11.pfn%s%s", stages[s], what[w]);
            hit(x.dev, name, AGX_D3D11_STUB_NOOP);
        }
    hit(x.dev, "d3d11.pfnSoSetTargets", AGX_D3D11_STUB_NOOP);
    hit(x.dev, "d3d11.pfnSetPredication", AGX_D3D11_STUB_NOOP);
    CHECK_EQ(g_fx_nerr, 0);
    CHECK_EQ(agx_d3d11_dev_unimpl_count(x.dev), 0);                    /* accepted, not "unimplemented" */
    CHECK_EQ(count_lines("d3d11.pfnHsSetSamplers: accepted as a no-op"), 1);
    CHECK_EQ(count_lines("d3d11.pfnDsSetSamplers: accepted as a no-op"), 1);
    CHECK_EQ(count_lines("d3d11.pfnGsSetSamplers: accepted as a no-op"), 1);
    fx_close(&x);
}

TEST(hull_domain_geometry_creates_are_real_entries_not_failing_stubs)
{
    /* BSOD176 (P9HANG round 29): an E_OUTOFMEMORY create handed Wine's tests a NULL shader and they crashed on it; the creates now answer an inert object
     * (agxumd_ddi_d3d11_draw.c, Windows-only), so they are no stub of the policy table any more */
    static const char *const names[] = { "d3d11.pfnCreateGeometryShader", "d3d11.pfnCreateGeometryShaderWithStreamOutput", "d3d11.pfnCreateHullShader", "d3d11.pfnCreateDomainShader",
                                         "d3d11.pfnCalcPrivateGeometryShaderWithStreamOutput", "d3d11.pfnCalcPrivateTessellationShaderSize" };
    unsigned i;

    for (i = 0; i < sizeof names / sizeof names[0]; i++)
        CHECK(policy_row(names[i]) == NULL);
}

TEST(everything_else_keeps_the_device_error)
{
    fx x;

    fx_open(&x);
    hit(x.dev, "d3d11.pfnDrawAuto", AGX_D3D11_STUB_NOTIMPL);
    hit(x.dev, "d3d11.pfnResourceResolveSubresource", AGX_D3D11_STUB_NOTIMPL);
    hit(x.dev, "d3d11.pfnCopyStructureCount", AGX_D3D11_STUB_NOTIMPL);
    CHECK_EQ(g_fx_nerr, 6);
    CHECK_EQ((uint32_t)g_fx_lasterr, 0x80004001u);
    CHECK(policy_row("d3d11.pfnClearRenderTargetView") == NULL);       /* wired for real (agxumd_ddi_d3d11_draw.c), no longer a stub */
    CHECK(policy_row("d3d11.pfnClearDepthStencilView") == NULL);
    CHECK(policy_row("d3d11.pfnClearView") == NULL);                    /* 152: run 151's device-removal loop (DWM's second instance); real, rectangles on the CPU */
    CHECK(policy_row("d3d11.pfnClearUnorderedAccessViewUint") == NULL);
    CHECK(policy_row("d3d11.pfnClearUnorderedAccessViewFloat") == NULL);
    fx_close(&x);
}

/* D3D11-SUBMIT-PRESENT.md (agx-int-150): DXGI asks QueryScanoutCaps before it flips DWM's primary; the stub's E_NOTIMPL removed DWM's device before its first frame.  Both scan-out entries
 * are real now (agxumd_ddi_d3d11.c), so no stub row may set an error for them */
TEST(scanout_caps_entries_are_real_not_stubs)
{
    CHECK(policy_row("d3d11.pfnQueryScanoutCaps") == NULL);
    CHECK(policy_row("d3d11.pfnPrepareScanoutTransformation") == NULL);
}

TEST(policy_table_covers_every_stage_setter_exactly_once)
{
    size_t i;
    unsigned noop = 0, oom = 0;

    for (i = 0; i < sizeof agx_d3d11_policy / sizeof agx_d3d11_policy[0]; i++) {
        const char *n = agx_d3d11_policy[i].name;
        size_t j;

        for (j = 0; j < i; j++)
            CHECK(strcmp(agx_d3d11_policy[j].name, n) != 0);
        if (agx_d3d11_policy[i].mode == AGX_D3D11_STUB_NOOP) {
            noop++;
            CHECK(strstr(n, "pfnHsSet") || strstr(n, "pfnDsSet") || strstr(n, "pfnGsSet") || strstr(n, "pfnSoSetTargets") || strstr(n, "pfnSetPredication"));
        }
        if (agx_d3d11_policy[i].mode == AGX_D3D11_STUB_OOM) {
            oom++;
            CHECK(strstr(n, "pfnCreate") != NULL);
        }
        /* no setter of a stage we never support stays a device error */
        if (strstr(n, "pfnHsSet") || strstr(n, "pfnDsSet") || strstr(n, "pfnGsSet"))
            CHECK_EQ(agx_d3d11_policy[i].mode, AGX_D3D11_STUB_NOOP);
        CHECK(!(strstr(n, "pfnCreateGeometryShader") || strstr(n, "pfnCreateHullShader") || strstr(n, "pfnCreateDomainShader")));   /* BSOD176: real entries */
    }
    CHECK_EQ(noop, 4);                                                 /* the 3 Set*ShaderWithIfaces + SetPredication (GG6S: the other 13 setters are real, NOOP while their bit is clear) */
    CHECK_EQ(oom, 3);                                                  /* deferred context, command list, shader cache session (GS / HS / DS are real since BSOD176) */
}

TEST(default_state_then_texture_srv_and_draw_leave_the_device_alive)
{
    fx x;
    static const char *const stage_names[6] = { "Vs", "Hs", "Ds", "Gs", "Ps", "Cs" };
    agx_d11_view *srv, *vv[1];
    agx_d11_res *tex, *vb, *rs[1];
    agx_d11_sobj il;
    agx_front_elem el[1];
    unsigned st, draws0;
    uint32_t stride = 16, off = 0;
    agx_d11_res *nullres[16] = { 0 };
    agx_d11_view *nullview[16] = { 0 };
    agx_d11_sobj *nullsmp[16] = { 0 };
    char name[96];

    fx_open(&x);
    /* what d3d11 does after CreateDevice: every stage's shader, shader resources, samplers and constant buffers set to NULL */
    for (st = 0; st < 6; st++) {
        static const char *const what[] = { "SetShader", "SetShaderResources", "SetSamplers", "SetConstantBuffers" };
        unsigned w;

        for (w = 0; w < 4; w++) {
            snprintf(name, sizeof name, "d3d11.pfn%s%s", stage_names[st], what[w]);
            if (policy_row(name))
                hit(x.dev, name, AGX_D3D11_STUB_NOOP);                 /* HS, DS, GS: the stub policy */
        }
    }
    agx_d11_set_shader(x.c, AGX_D11_S_VS, NULL);
    agx_d11_set_shader(x.c, AGX_D11_S_PS, NULL);
    agx_d11_set_shader(x.c, AGX_D11_S_CS, NULL);
    for (st = 0; st < 3; st++) {                                       /* VS, PS, CS slots of the real implementation */
        uint32_t stage = st == 0 ? AGX_D11_S_VS : (st == 1 ? AGX_D11_S_PS : AGX_D11_S_CS);

        agx_d11_set_cbs(x.c, stage, 0, 14, nullres, NULL, NULL);
        agx_d11_set_srvs(x.c, stage, 0, 16, nullview);
        agx_d11_set_samplers(x.c, stage, 0, 16, nullsmp);
    }
    hit(x.dev, "d3d11.pfnSoSetTargets", AGX_D3D11_STUB_NOOP);
    hit(x.dev, "d3d11.pfnSetPredication", AGX_D3D11_STUB_NOOP);
    agx_d11_set_il(x.c, NULL);
    agx_d11_set_rts(x.c, 0, NULL, NULL);
    CHECK_EQ(g_fx_nerr, 0);
    /* then the application: a texture, a view, a draw */
    (void)fx_bind_basic(&x, 64, 64);
    memset(el, 0, sizeof el);
    el[0].format = DXGI_R32G32F;
    CHECK_EQ(agx_d11_il_create(x.s, el, 1, &il), 0);
    agx_d11_set_il(x.c, &il);
    vb = mkres(&x, 1, 1, 0, 4096);
    rs[0] = vb;
    agx_d11_set_vbs(x.c, 0, 1, rs, &stride, &off);
    tex = mkres(&x, 32, 32, DXGI_RGBA8, 32 * 32 * 4);
    srv = mkview(tex, AGX_D11_VK_SRV);
    vv[0] = srv;
    agx_d11_set_srvs(x.c, AGX_D11_S_PS, 0, 1, vv);
    draws0 = count_ops(&x.c->list, AGX_OP_DRAW);
    agx_d11_draw(x.c, 3, 1, 0, 0);
    CHECK_EQ(count_ops(&x.c->list, AGX_OP_DRAW) - draws0, 1);
    agx_d11_flush(x.c, AGX_D11_FR_PRESENT);
    CHECK_EQ(g_fx_nerr, 0);                                            /* the device was never removed */
    CHECK_EQ(agx_d3d11_dev_unimpl_count(x.dev), 0);
    fx_close(&x);
}

/* 146: a stale pixel SRV must not make a non-sampling pipeline's pass textured (the depth scene of d3d11scenes after texquad: class texture + depth has no program pack) */
static unsigned srv_ops(const agx_flist *l) { return count_ops(l, AGX_OP_SET_SRV); }

TEST(stale_srv_is_not_recorded_for_a_pipeline_that_does_not_sample_and_is_sent_when_one_does)
{
    fx x;
    agx_d11_view *vv[1];
    agx_d11_res *tex;
    agx_d11_sobj il;
    agx_front_elem el[1];
    uint32_t stride = 16, off = 0;
    agx_d11_res *vb, *rs[1];
    unsigned s0;

    fx_open(&x);
    (void)fx_bind_basic(&x, 64, 64);
    memset(el, 0, sizeof el);
    el[0].format = DXGI_R32G32F;
    CHECK_EQ(agx_d11_il_create(x.s, el, 1, &il), 0);
    agx_d11_set_il(x.c, &il);
    vb = mkres(&x, 1, 1, 0, 4096);
    rs[0] = vb;
    agx_d11_set_vbs(x.c, 0, 1, rs, &stride, &off);
    tex = mkres(&x, 32, 32, DXGI_RGBA8, 32 * 32 * 4);
    vv[0] = mkview(tex, AGX_D11_VK_SRV);
    agx_d11_set_srvs(x.c, AGX_D11_S_PS, 0, 1, vv);              /* the leftover of an earlier scene */
    agx_d11_draw(x.c, 3, 1, 0, 0);                              /* creates the pipeline; the host fake cannot tell it does not sample, so it is sent once */
    CHECK_EQ(srv_ops(&x.c->list), 1);
    /* a new pipeline whose pixel program provably samples nothing */
    agx_d11_set_srvs(x.c, AGX_D11_S_PS, 1, 1, vv);              /* t1: a fresh dirty slot */
    agx_front_pso_force_ps_samples(x.f, 0, 0);
    s0 = srv_ops(&x.c->list);
    agx_d11_draw(x.c, 3, 1, 0, 0);
    CHECK_EQ(srv_ops(&x.c->list), s0);                          /* not recorded: the pass stays untextured */
    agx_front_pso_force_ps_samples(x.f, 0, 1);       /* the next pipeline samples */
    agx_d11_draw(x.c, 3, 1, 0, 0);
    CHECK_EQ(srv_ops(&x.c->list), s0 + 1);                      /* the kept dirty slot is sent now */
    CHECK_EQ(g_fx_nerr, 0);
    fx_close(&x);
}
