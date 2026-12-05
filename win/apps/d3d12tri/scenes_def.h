// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
// scenes_def.h - the scene table of d3d12scenes.exe (Scene, Draw, the blend families, build_scenes(), the compute scene tables), shared with the host scene gate
// (win/gpu/agxumd/tools/umd_scenes.cpp: every scene through the UMD DDI, front end, compiler and generator before a package goes to hardware).  Include after <d3d12.h>,
// <vector>, <string.h>, <stdint.h>.
#pragma once

enum Shaders { SH_VC, SH_CB, SH_TX, SH_UV, SH_TXO, SH_TXA, SH_PC, SH_V4, SH_AN, SH_FL, SH_NP, SH_DUAL, SH_TX2, SH_TXC, SH_TXL, SH_DA, SH_DK, SH_ZO, SH_FW, SH_DC, SH_TB, SH_TG, SH_SI, SH_MRT, SH_TXFL, SH_TXNP, SH_VM, SH_TAR, SH_SVP, SH_KX8, SH_K16, SH_K8, SH_K4, SH_K5, SH_K6, SH_K7, SH_K20, SH_K24, SH_K32, SH_DWM9, SH_BXVK, SH_BXPK, SH_BXNV, SH_BXNC, SH_DWM9LIT };   // SH_BX* (P9HANG.md round 6): hybrids between p9_dwm's and p9_kx8's program pairs (kv_vs + dwm9_ps, dwm9_vs + kxd_ps, dwm9_vs + dwm9nv_ps / dwm9nc_ps)   // SH_DWM9 (P9DWM.md): dwm's own pass 9 pair (VS 0x140e498a92e773a7 + PS 0xbd73bb9b115dfcce of run 153b, signed containers from the AGXUMD_SHADERDUMP bitcode)   // SH_K4..SH_K7 (P9HANG.md round 2): the sample-count ladder below k8   // SH_SVP (LINES.md): svp_vs (vertex input SV_Position) + vc_ps   // SH_TAR (INTEGRATION.md 100): tx_vs + tar_ps (Texture2DArray, slice 0 of the view)   // SH_TXFL / SH_TXNP / SH_VM (D3D11-PATH D.17): txfl_vs + txfl_ps (texture x flat colour), txnp_vs + txnp_ps (texture x noperspective colour), tx_vs + vm_ps with a layout without COLOR (gate only)   // SH_SI (D3D11-PATH D.14): si_vs, integer vertex formats R16G16_SINT + R8G8B8A8_UINT, pixel vc_ps   // SH_ZO / SH_FW / SH_DC / SH_TB / SH_TG (CAPTURE-G-COMPILER 19): SV_Depth, fwidth / ddx / ddy, discard in control flow, SampleBias, SampleGrad   // SH_DK: dwk_ps (texture * (1,1,1,0.5), the compose scene dwm_compose_alpha)   // SH_DA: data-dependent discard (scene discard_alpha, INTEGRATION.md 015)   // SH_TX2 / SH_TXC / SH_TXL: the general pixel texture path (CAPTURE-G-COMPILER.md section 13): two textures, computed coordinates, Load   // SH_V4 / SH_AN: general vertex mode scenes vary4 / attr_normal (VARYINGS.md)   // SH_DUAL: SV_Target0 + SV_Target1 (the dual-source blend scene)   // SH_PC: a pixel shader that reads root CBV b0 (scene pscbv)
struct Draw { UINT count; UINT first; INT base; bool indexed; UINT cb; int pso = 0; UINT sref = 0; UINT inst = 1; int tb = -1, sb = -1; int topo = 0; };   // LINES.md: topo = D3D_PRIMITIVE_TOPOLOGY of the draw (0 = triangle list; 2 line list, 3 line strip, 5 triangle strip: a line draw uses the scene's base pipeline of type LINE)   // D.25: tb / sb = the heap descriptors of the draw's SRV table (t0..t3) and sampler table (s0..s3), Scene::btex   // D.24: inst = instance count (zero_draws: a zero-count draw is a no-op)
// D.24 (many shader pairs per pass): a pipeline of Scene::pv = a shader set (PV_*) on the scene's root signature and input layout + a blend family; a draw's `pso` indexes pv when pv is set
enum { PV_VC, PV_VC2, PV_TX, PV_UV, PV_TXA, PV_DWK, PV_N, PV_TX2 = 16, PV_T3, PV_MASK };   // vc_vs+vc_ps, vc_vs+vc2_ps, tx_vs+tx_ps, tx_vs+uv_ps (no sample), tx_vs+txa_ps, tx_vs+dwk_ps; D.25 (outside pairs12's k % PV_N): tx_vs+tx2_ps (t0+t1), tx_vs+t3_ps (t3 / s2), tx_vs+mask_ps (content t0 x mask t1)
struct PsoVar { int set; int bl; };   // pso 1: the scene's second pipeline (cull back, see Scene::cull2); sref: OMSetStencilRef before the draw (Scene::stencil)
struct Scene {
    const char *name;
    int w, h;
    Shaders sh;
    int stride;                       // bytes per vertex
    std::vector<float> verts;
    std::vector<uint32_t> idx;        // indices (as uint32 here; 16-bit scenes convert)
    bool idx32;
    std::vector<Draw> draws;
    std::vector<float> cbs;           // 4 floats per slot
    int tex;                          // 0 none, 2 = 2x2, 8 = 8x8 checker
    bool linear;
    bool depth;
    int bl;                            // blending family (BLEND.md, the macOS r_bl_* scenes): 0 none, see BL_*
    int frames, lists;
    bool ps2;                          // a second PSO with the pixel shader g_vc2_ps (red and blue swapped): draws with pso 1 (SH_VC)
    bool cull2;                        // a second PSO: the same shaders with CullMode BACK (draws with pso 1); the first has no culling
    int pstab;                         // SH_PC: the pixel shader is pt_ps (scene pstab, a constant table with a dynamic index; CAPTURE-G-COMPILER.md section 16); 2 = lp_ps (scene psloop, a loop with a CBV trip count; INTEGRATION.md 020)
    bool srvsel;                       // a draw's `cb` field selects the SRV descriptor it samples (CAPTURE-G-GEN item 2: scene tex2launch; the second texture is tex2 = kind 9)
    int rootc;                         // SH_CB: 0 root CBV per draw, 1 root 32-bit constants (4 values, SetGraphicsRoot32BitConstants), 2 as 1 but the odd draws set the values one by one
    bool split_exec;                   // every list goes to its own ExecuteCommandLists call (g_a_load_2cb: two commits); otherwise one call carries all lists (g_a_load_1cb)
    bool clear_each;                   // every list clears (a list that continues the picture needs a colour load the generator class does not build)
    int tol;
    float clear[4];
    DXGI_FORMAT fmt;                  // render target format (0 = R8G8B8A8_UNORM); the picture is converted to RGBA8 before the comparison (fmt_to_rgba8)
    DXGI_FORMAT texfmt;               // sampled texture format (0 = R8G8B8A8_UNORM); tex == 4: the 4x4 test image of tex_image()
    int tex2;                          // a second texture t1 with sampler s1 (same kinds as tex; SH_TX2), 0 none
    bool linear2;                      // s1 linear
    int compose;                       // 1: t0 is an offscreen render target of the scene's size (src_fmt), cleared to src_clear and drawn with src_verts (SH_VC pipeline, no blend) before the main pass, then sampled in place (DWM compose; tex must be non-zero)
    std::vector<float> src_verts; float src_clear[4]; DXGI_FORMAT src_fmt;
    bool linrt;                        // DISPLAY.md 12.9 (LinearRT): the scene runs with AGXUMD_LINRT=2, so every render target it makes (the compose source too) is a LINEAR target (LinrtScope)
    // CAPTURE-G-GEN 9 (stencil): the depth target's format (0 = D32_FLOAT), the stencil family (0 none, see stencil_def), whether ClearDepthStencilView also clears the stencil and to what
    DXGI_FORMAT zfmt;
    int stencil;                       // the second pipeline (draws with pso 1) takes stencil_def(stencil, 1), the first stencil_def(stencil, 0); the cull mode stays
    bool sclr; UINT8 sclear;
    bool keep_stencil;                 // CAPTURE-G-GEN 10 (stencil_load): every list after the first clears the colour and the DEPTH only (ClearDepthStencilView D3D12_CLEAR_FLAG_DEPTH): the stencil of the earlier pass is loaded
    int nrt;                           // CAPTURE-G-GEN 10 (SH_MRT): render targets of the pass (0 / 1 = one); target k (format fmt, cleared to mrt_clear(s, k)) is written by mrt<n>_ps; the picture is the targets side by side (width w * nrt)
    bool gate_only;                    // D3D11-PATH D.17 vmiss: only the scene gate (umd_scenes, DDI level) runs it; d3d12scenes SKIPs it
    int churn;                         // D3D11-PATH D.17: before the scene's own pipeline, `churn` rounds of 40 pipelines (tex_flat's pair, the stride set by an element no shader reads) created live, then all released
    // INTEGRATION.md 100 (sub-range views): tmips > 1 = t0 is 16x16 with tmips levels, tslices > 1 = t0 is 8x8 with tslices slices; every subresource k a solid colour sub_colour(k); the SRV
    // names levels vmip .. vmip + vmips - 1 (vmips -1 = all the rest) or slices vslice .. vslice + vslices - 1.  nulltab: the SRV range starts one descriptor into its table, whose first
    // descriptor is never written (the 099 DWM table base)
    int tmips, tslices, vmip, vmips, vslice, vslices;
    bool nulltab;
    std::vector<PsoVar> pv;            // D.24: the scene's pipelines (empty = pso / pso2 as before)
    int split;                         // D.24: > 0 = draws [0, split) go to list 0, the rest to the last list (instead of draw d to list d % lists)
    bool rttex;                        // D.24: t0 is created as a render target too (ALLOW_RENDER_TARGET: a compressed target) and filled by CopyTextureRegion (DWM's 32x32 / 48x48 BGRA8 surfaces)
    int indirect;                      // INTEGRATION.md 102: every draw goes through ExecuteIndirect (one command of a DRAW / DRAW_INDEXED signature, D3D11On12's DrawInstancedIndirect form; args at 32 * draw)
    UINT vbsize;                       // D3D11-PATH D.27: > 0 = the vertex buffer (and its view) is this many bytes, zeros behind the vertices (DWM's 0x27100-byte vertex buffer of 104); 0 = the vertices' size
    UINT cboff;                        // D3D11-PATH D.27: the constant buffer's slot 0 starts this many bytes into it (a CBV past the 128 KB constants pool of the generator, in a buffer of cboff + slots * 256)
    std::vector<int> btex, bsmp;       // D.25: the SRV heap (texture kinds, one descriptor each) and the sampler heap (0 point, 1 linear; clamp) of a scene whose draws set their own tables (Draw::tb / sb, 4 + 4 registers); tex must be non-zero
    bool src_compressed;               // DWMHANG.md Q3: with linrt, the compose source is made with AGXUMD_LINRT=0 (compressed): the LinearRT 1 shape of DWM (only the PRIMARY is linear, its sources are not)
    int src_vary;                      // D3D11-PATH D.9: compose with a different offscreen clear colour per frame (src_clear_of): the last frame is the reference, so a texture read that still sees an
                                       // earlier frame's offscreen target (a stale GPU texture cache between the jobs) shows as the wrong background under the triangle
    int src_w, src_h;                  // F6FIX.md Q3: the compose source's size (0 = the scene's): DWM's 448x320 blur intermediate sampled into a 256x320 target
    bool cbraw;                        // P9HANG.md: the constant buffer holds cbs contiguously at cboff (a float4 array of one CBV), not one float4 per 256-byte slot
    int scis[4];                       // P9DWM.md: left, top, right, bottom of the last list's scissor (right 0 = the whole target)
    bool pre8;                         // P9DWM.md: list 0 clears the scene's target and draws src_verts into it with the compose source's pipeline (dwm's pass 8); every draw goes to the last list, a colour Load pass (dwm's pass 9)
    bool no8draw;                      // P9HANG.md round 7: with pre8, list 0 only clears the target (a clear-only pass), no pass 8 draw
    int hold_w, hold_h;                // F6FIX.md Q3: > 0 = a render target of this size (src_fmt) made BEFORE the scene's target, so it holds the layout VA (DWM's 3456x2234 surface), and drawn
                                       // with src_verts in list 0 before pass A every frame; the scene's target and the compose source then sit in the swapchain window (agx-int-118 fence 6)
};

// DISPLAY.md 12.9: AGXUMD_LINRT=2 while a linrt scene runs (agxumd reads the switch at every resource it creates; WARP ignores it); the variable's earlier value comes back afterwards
struct LinrtScope {
    bool on = false, had = false;
    char old[32] = {};
    explicit LinrtScope(bool want, const char *val = "2")   // DWMHANG.md Q3: "0" around one resource of a linrt scene keeps that resource compressed
    {
        if (!want) return;
        DWORD n = GetEnvironmentVariableA("AGXUMD_LINRT", old, sizeof old);
        had = n > 0 && n < sizeof old;
        on = SetEnvironmentVariableA("AGXUMD_LINRT", val) != 0;
    }
    ~LinrtScope() { if (on) SetEnvironmentVariableA("AGXUMD_LINRT", had ? old : NULL); }
};

// P9HANG.md / P9DWM.md / round 6: the shader sets whose pixel program reads the root CBV b0 (root parameter 2, the taps / dwm's words)
static inline bool sh_p9cb(int sh) { return sh == SH_KX8 || sh == SH_DWM9 || sh == SH_BXVK || sh == SH_BXPK || sh == SH_BXNV || sh == SH_BXNC || sh == SH_DWM9LIT; }

// D.24: the list a draw goes to
static inline int draw_list(const Scene &s, size_t d) { return s.pre8 ? s.lists - 1 : s.split > 0 ? ((int)d < s.split ? 0 : s.lists - 1) : (int)(d % (size_t)s.lists); }

// the offscreen clear colour of frame f (src_vary: red / green in the earlier frames, src_clear in the last one)
static inline const float *src_clear_of(const Scene &s, int f, int frames)
{
    static const float early[2][4] = { { 0.9f, 0.1f, 0.1f, 0.9f }, { 0.1f, 0.9f, 0.1f, 0.9f } };
    return (s.src_vary && f < frames - 1) ? early[f & 1] : s.src_clear;
}

// blending families = the captured r_bl_* scenes: render target 0 blend state, the write mask and the blend constant (D3D12_BLEND / D3D12_BLEND_OP values)
enum { BL_NONE, BL_ALPHA, BL_PREMUL, BL_ADD, BL_REVSUB, BL_MIN, BL_MAX, BL_MULT, BL_CONST, BL_DUAL, BL_MASK, BL_MASK_RGB, BL_PREMUL_RGB, BL_DUAL_RGB, BL_PREMUL_A, BL_MASK_G };
struct BlendDef { BOOL enable; D3D12_BLEND src, dst; D3D12_BLEND_OP op; D3D12_BLEND srca, dsta; D3D12_BLEND_OP opa; UINT8 mask; };
static const BlendDef g_bl[] = {
    { FALSE, D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD, D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD, 15 },                                                             // none
    { TRUE, D3D12_BLEND_SRC_ALPHA, D3D12_BLEND_INV_SRC_ALPHA, D3D12_BLEND_OP_ADD, D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD, 15 },                                         // r_bl_alpha
    { TRUE, D3D12_BLEND_ONE, D3D12_BLEND_INV_SRC_ALPHA, D3D12_BLEND_OP_ADD, D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD, 15 },                                                // r_bl_premul
    { TRUE, D3D12_BLEND_ONE, D3D12_BLEND_ONE, D3D12_BLEND_OP_ADD, D3D12_BLEND_ONE, D3D12_BLEND_ONE, D3D12_BLEND_OP_ADD, 15 },                                                           // r_bl_add
    { TRUE, D3D12_BLEND_ONE, D3D12_BLEND_ONE, D3D12_BLEND_OP_REV_SUBTRACT, D3D12_BLEND_ONE, D3D12_BLEND_ONE, D3D12_BLEND_OP_REV_SUBTRACT, 15 },                                         // r_bl_revsub
    { TRUE, D3D12_BLEND_ONE, D3D12_BLEND_ONE, D3D12_BLEND_OP_MIN, D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_MIN, 15 },                                                          // r_bl_min
    { TRUE, D3D12_BLEND_ONE, D3D12_BLEND_ONE, D3D12_BLEND_OP_MAX, D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_MAX, 15 },                                                          // r_bl_max
    { TRUE, D3D12_BLEND_DEST_COLOR, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD, D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD, 15 },                                                  // r_bl_mult
    { TRUE, D3D12_BLEND_BLEND_FACTOR, D3D12_BLEND_INV_BLEND_FACTOR, D3D12_BLEND_OP_ADD, D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD, 15 },                                   // r_bl_const
    { TRUE, D3D12_BLEND_SRC1_COLOR, D3D12_BLEND_INV_SRC1_COLOR, D3D12_BLEND_OP_ADD, D3D12_BLEND_SRC1_ALPHA, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD, 15 },                              // r_bl_dual
    { FALSE, D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD, D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD, 9 },                                                        // r_bl_mask: r + a
    // P9HANG round 25 (oracle nb_rgb / bl_premul_rgb / bl_dual_rgb / bl_premul_a / nb_g): the partial masks of D2D's text pipelines, with and without blending
    { FALSE, D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD, D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD, 7 },                                                        // mask r + g + b
    { TRUE, D3D12_BLEND_ONE, D3D12_BLEND_INV_SRC_ALPHA, D3D12_BLEND_OP_ADD, D3D12_BLEND_ONE, D3D12_BLEND_INV_SRC_ALPHA, D3D12_BLEND_OP_ADD, 7 },                                      // premultiplied, r + g + b
    { TRUE, D3D12_BLEND_SRC1_COLOR, D3D12_BLEND_INV_SRC1_COLOR, D3D12_BLEND_OP_ADD, D3D12_BLEND_SRC1_ALPHA, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD, 7 },                              // dual source, r + g + b (ClearType)
    { TRUE, D3D12_BLEND_ONE, D3D12_BLEND_INV_SRC_ALPHA, D3D12_BLEND_OP_ADD, D3D12_BLEND_ONE, D3D12_BLEND_INV_SRC_ALPHA, D3D12_BLEND_OP_ADD, 8 },                                      // premultiplied, alpha only
    { FALSE, D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD, D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD, 2 },                                                        // mask g
};
static const float g_blend_factor[4] = { 0.75f, 0.5f, 0.25f, 1.0f };                        // r_bl_const

static std::vector<Scene> g_scenes;

static void tri(std::vector<float> &v, const float p[3][3], const float c[3][4])
{
    for (int i = 0; i < 3; i++) { v.push_back(p[i][0]); v.push_back(p[i][1]); v.push_back(p[i][2]); v.push_back(1.0f); for (int k = 0; k < 4; k++) v.push_back(c[i][k]); for (int k = 0; k < 4; k++) v.push_back(0.0f); }
}

// CAPTURE-G-GEN 9: the depth-stencil state of pipeline `pso` (0 / 1) of a stencil family, in D3D12 numbers (D3D12_COMPARISON_FUNC / D3D12_STENCIL_OP, equal to the DDI's)
struct StencilDef { BOOL depth_enable; UINT depth_func; BOOL stencil_enable; UINT8 rmask, wmask; UINT func[2], fail[2], dfail[2], pass[2]; };
static inline StencilDef stencil_def(int family, int pso)
{
    StencilDef d = { TRUE, 2 /* LESS */, FALSE, 0xff, 0xff, { 8, 8 }, { 1, 1 }, { 1, 1 }, { 1, 1 } };
    if (family == 1) {                // stencil_mask: pso 0 writes 1 (ALWAYS, REPLACE), pso 1 draws where the stencil is NOT_EQUAL 1; no depth test
        d.depth_enable = FALSE; d.stencil_enable = TRUE;
        for (int k = 0; k < 2; k++) {
            if (pso == 0) { d.func[k] = 8; d.pass[k] = 3; }
            else { d.func[k] = 6; }
        }
    } else if (family == 2) {         // stencil_clear: depth LESS + stencil EQUAL ref, keep (the stencil comes from the clear alone); read mask 0x0f
        d.stencil_enable = TRUE; d.rmask = 0x0f; d.wmask = 0;
        for (int k = 0; k < 2; k++) d.func[k] = 3;
    } else if (family == 3) {         // stencil_twosided: front faces INCR, back faces DECR (wrap) with ALWAYS, then pso 1 draws where the stencil EQUALs the reference
        d.depth_enable = FALSE; d.stencil_enable = TRUE;
        if (pso == 0) { d.pass[0] = 7; d.pass[1] = 8; } else { d.func[0] = d.func[1] = 3; }
    } else if (family == 4) {         // CAPTURE-G-GEN 10 stencil_clear_anyvalue: depth LESS + stencil EQUAL ref under read mask 0xff, keep (the stencil comes from the clear alone)
        d.stencil_enable = TRUE; d.wmask = 0;
        for (int k = 0; k < 2; k++) d.func[k] = 3;
    }
    return d;
}

// CAPTURE-G-GEN 10: the clear colour of render target k of a several-target scene (target 0 = s.clear; the others differ so that a clear word of the wrong target shows)
static inline void mrt_clear(const Scene &s, int k, float out[4])
{
    out[0] = s.clear[0] + 0.1f * (float)k; out[1] = s.clear[1]; out[2] = s.clear[2] - 0.05f * (float)k; out[3] = s.clear[3];
}

// INTEGRATION.md 100: the solid colour of subresource k of a sub-range scene's texture (RGBA8)
static inline void sub_colour(int k, uint8_t *q)
{
    static const uint8_t C[6][4] = { { 255, 0, 0, 255 }, { 0, 255, 0, 255 }, { 0, 0, 255, 255 }, { 255, 255, 0, 255 }, { 0, 255, 255, 255 }, { 255, 0, 255, 255 } };
    memcpy(q, C[k % 6], 4);
}

static Scene base(const char *name, int w, int h)
{
    Scene s = {};
    s.name = name; s.w = w; s.h = h; s.sh = SH_VC; s.stride = 48; s.tol = 2; s.frames = 1; s.lists = 1;
    s.clear[0] = 0.2f; s.clear[1] = 0.4f; s.clear[2] = 0.6f; s.clear[3] = 1.0f;
    return s;
}

// ---- formats beyond RGBA8 (a development stream): encoding of the test image, decoding of the target ------------------------------------------------------------------------------------------
static uint16_t f2h(float f)       // float -> half, round to nearest even (the values used here are in [0, 1])
{
    uint32_t u; memcpy(&u, &f, 4);
    uint32_t sign = (u >> 16) & 0x8000u; int e = (int)((u >> 23) & 0xff) - 127 + 15; uint32_t m = u & 0x7fffffu;
    if (e <= 0) { if (e < -10) return (uint16_t)sign; m |= 0x800000u; uint32_t sh = (uint32_t)(14 - e); uint32_t r = m >> sh; uint32_t rem = m & ((1u << sh) - 1), half = 1u << (sh - 1); if (rem > half || (rem == half && (r & 1))) r++; return (uint16_t)(sign | r); }
    if (e >= 31) return (uint16_t)(sign | 0x7c00u);
    uint32_t r = ((uint32_t)e << 10) | (m >> 13); uint32_t rem = m & 0x1fffu; if (rem > 0x1000u || (rem == 0x1000u && (r & 1))) r++;
    return (uint16_t)(sign | r);
}
static float h2f(uint16_t h)
{
    uint32_t sign = (h & 0x8000u) << 16, e = (h >> 10) & 31, m = h & 0x3ffu, u;
    if (e == 0) { if (!m) u = sign; else { e = 1; while (!(m & 0x400u)) { m <<= 1; e--; } m &= 0x3ffu; u = sign | ((e + 112) << 23) | (m << 13); } }
    else if (e == 31) u = sign | 0x7f800000u | (m << 13);
    else u = sign | ((e + 112) << 23) | (m << 13);
    float f; memcpy(&f, &u, 4); return f;
}
static uint8_t q8(float f) { f = f < 0 ? 0 : f > 1 ? 1 : f; return (uint8_t)(f * 255.0f + 0.5f); }

// bytes per texel of the formats the scenes use (block formats: bytes per 4x4 block)
static int fmt_bytes(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_R16_FLOAT: return 2;
    case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8X8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM: return 4;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_BC1_UNORM: return 8;
    case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_BC3_UNORM: return 16;
    default: return 4;
    }
}
static bool fmt_block(DXGI_FORMAT f) { return f == DXGI_FORMAT_BC1_UNORM || f == DXGI_FORMAT_BC3_UNORM; }
// D3D11-PATH D.14: the extent of a texture of kind k (3 / 4 = 4x4, 9 = 2x2, 1000 = DWM's 3456 x 2234 desktop texture, otherwise k x k)
static inline void tex_dims(int k, int &w, int &h) { w = h = k == 3 || k == 4 ? 4 : k == 9 ? 2 : k; if (k == 1000) { w = 3456; h = 2234; } if (k == 1001) { w = 2048; h = 8; } if (k == 1002) { w = 64; h = 4; } if (k == 1003) { w = h = 8; } }   // D.29: 1001..1003 = the gradient at DWM's 2048x8 and at 64x4 / 8x8 (render-target textures under one 16x16 tile: plain twiddled)
// kinds 1000 / 2048 (in-place sampling): a smooth gradient, so a one-texel difference of the sample position is at most a few LSB; BC1 (2048): one solid block per 4x4, its colour the gradient at the block
static void big_texel(DXGI_FORMAT f, int w, int h, int x, int y, uint8_t *o)
{
    const uint8_t r = (uint8_t)(x * 255 / (w - 1)), g = (uint8_t)(y * 255 / (h - 1)), b = (uint8_t)((x + y) * 255 / (w + h - 2));
    if (f == DXGI_FORMAT_B8G8R8A8_UNORM) { o[0] = b; o[1] = g; o[2] = r; o[3] = 255; }
    else { o[0] = r; o[1] = g; o[2] = b; o[3] = 255; }
}
static void big_bc1_block(int nbx, int nby, int bx, int by, uint8_t *o)
{
    const uint16_t c = (uint16_t)((bx * 31 / (nbx - 1)) << 11 | (by * 63 / (nby - 1)) << 5 | 16);
    o[0] = (uint8_t)c; o[1] = (uint8_t)(c >> 8); o[2] = (uint8_t)c; o[3] = (uint8_t)(c >> 8); o[4] = o[5] = o[6] = o[7] = 0;   // c0 == c1, every index 0: the block is c0
}

// one texel of the test image (tex == 4): r = x / 3, g = y / 3, b = 0.5 (sRGB: stored as given), a = 1; BC1 / BC3: blocks of the 4 x 4 image below
static void tex_image(DXGI_FORMAT f, int x, int y, uint8_t *o)
{
    float r = x / 3.0f, g = y / 3.0f, b = 0.5f, a = 1.0f;
    switch (f) {
    case DXGI_FORMAT_R16G16B16A16_FLOAT: { uint16_t h[4] = { f2h(r), f2h(g), f2h(b), f2h(a) }; memcpy(o, h, 8); break; }
    case DXGI_FORMAT_R32G32B32A32_FLOAT: { float v[4] = { r, g, b, a }; memcpy(o, v, 16); break; }
    case DXGI_FORMAT_R16G16_FLOAT: { uint16_t h[2] = { f2h(r), f2h(g) }; memcpy(o, h, 4); break; }
    case DXGI_FORMAT_R16_FLOAT: { uint16_t h = f2h(r); memcpy(o, &h, 2); break; }
    case DXGI_FORMAT_R32_FLOAT: memcpy(o, &r, 4); break;
    case DXGI_FORMAT_R10G10B10A2_UNORM: { uint32_t v = (uint32_t)(r * 1023.0f + 0.5f) | (uint32_t)(g * 1023.0f + 0.5f) << 10 | (uint32_t)(b * 1023.0f + 0.5f) << 20 | 3u << 30; memcpy(o, &v, 4); break; }
    case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8X8_UNORM: o[0] = q8(b); o[1] = q8(g); o[2] = q8(r); o[3] = 255; break;
    default: o[0] = q8(r); o[1] = q8(g); o[2] = q8(b); o[3] = 255; break;
    }
}
// BC1: 4x4 block, c0 = 0xf800 (red) > c1 = 0x001f (blue): four-colour mode, row y of the block uses index y (0 = c0, 1 = c1, 2 = 2/3 c0 + 1/3 c1, 3 = 1/3 c0 + 2/3 c1)
static void bc1_block(uint8_t *o) { static const uint8_t b[8] = { 0x00, 0xf8, 0x1f, 0x00, 0x00, 0x55, 0xaa, 0xff }; memcpy(o, b, 8); }
static void bc3_block(uint8_t *o) { static const uint8_t b[8] = { 0xff, 0x00, 0, 0, 0, 0, 0, 0 }; memcpy(o, b, 8); bc1_block(o + 8); }   // alpha0 = 255, alpha1 = 0, all indices 0: opaque

// the target's pixel -> RGBA8 (the same decoder for WARP and for the adapter under test: the picture compared is the format's own)
static void fmt_to_rgba8(DXGI_FORMAT f, const uint8_t *p, uint8_t *o)
{
    switch (f) {
    case DXGI_FORMAT_R16G16B16A16_FLOAT: { uint16_t h[4]; memcpy(h, p, 8); for (int i = 0; i < 4; i++) o[i] = q8(h2f(h[i])); break; }
    case DXGI_FORMAT_R32G32B32A32_FLOAT: { float v[4]; memcpy(v, p, 16); for (int i = 0; i < 4; i++) o[i] = q8(v[i]); break; }
    case DXGI_FORMAT_R16G16_FLOAT: { uint16_t h[2]; memcpy(h, p, 4); o[0] = q8(h2f(h[0])); o[1] = q8(h2f(h[1])); o[2] = 0; o[3] = 255; break; }
    case DXGI_FORMAT_R16_FLOAT: { uint16_t h; memcpy(&h, p, 2); o[0] = q8(h2f(h)); o[1] = o[2] = 0; o[3] = 255; break; }
    case DXGI_FORMAT_R32_FLOAT: { float v; memcpy(&v, p, 4); o[0] = q8(v); o[1] = o[2] = 0; o[3] = 255; break; }
    case DXGI_FORMAT_R10G10B10A2_UNORM: { uint32_t v; memcpy(&v, p, 4); o[0] = (uint8_t)(((v & 1023u) * 255u + 511u) / 1023u); o[1] = (uint8_t)((((v >> 10) & 1023u) * 255u + 511u) / 1023u); o[2] = (uint8_t)((((v >> 20) & 1023u) * 255u + 511u) / 1023u); o[3] = (uint8_t)((v >> 30) * 85u); break; }
    case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: o[0] = p[2]; o[1] = p[1]; o[2] = p[0]; o[3] = p[3]; break;
    case DXGI_FORMAT_B8G8R8X8_UNORM: o[0] = p[2]; o[1] = p[1]; o[2] = p[0]; o[3] = 255; break;       // X is undefined: not compared
    default: memcpy(o, p, 4); break;
    }
}

// P9HANG.md round 7: pass 9's setup between p9_kx8 (mask 0: no hang, draws zero) and p9_bx_kx8 (mask 0x7f: hangs on hardware, run 155). kx8's pair (tx_vs + kx8_ps), its vertices and taps in
// every mask; each bit moves one setup element from p9_kx8's to p9_bx_kx8's:
//   0x01 LOAD  the blur is a colour Load pass in its own list (list 0 ends with the target cleared: a clear-only pass unless P8)
//   0x02 P8    list 0 draws dwm's pass-8 triangle into the target (vertices 3..5 of the compose buffer); without LOAD the blur's list clears again
//   0x04 SCIS  the blur's scissor 0,16-30,74
//   0x08 TGT   the target is B8G8R8A8 (else R8G8B8A8)
//   0x10 SRC   the sampled source A is B8G8R8A8 (else R8G8B8A8)
//   0x20 A9    A's content is p9_dwm's edge triangle a9 (else p9_kx8's big triangle)
//   0x40 SPLIT every list its own ExecuteCommandLists (only with LOAD or P8: one list otherwise)
// P9HANG.md round 8: mask bits 8..10 = the program pair, each with its own vertices and constant buffer (round 6's p9_bx_* forms): 0 kx8 (tx_vs + kx8_ps, kx8's taps), 1 dwm (dwm9_vs +
// dwm9_ps, p9_dwm's 256-byte buffer), 2 bx_pk (dwm9_vs + kxd_ps, kx8's taps), 3 bx_vk (kv_vs + dwm9_ps, kx8's vertex form with col.w = 1/512), 4 bx_nc, 5 bx_nv (dwm9_vs + dwm9nc_ps /
// dwm9nv_ps); `p9_mix@100` = dwm's pair in p9_kx8's setup
// P9SWAP (INTEGRATION 160): bits 8..11 = the pair (0..11); 6 = pk's programs (dwm9_vs + kxd_ps) with dwm's 256-byte buffer (dwm's tap data), 7 = dwm's pair (dwm9_vs + dwm9_ps)
// with kx8's tap data (cb[0].yz = (2, 1), cb[1] dwm's words, cb[2..9] kx8's taps), 8 / 9 / 10 = p9_kx8's vertices + tx_vs + the k16 / k8 / k4 PS (literal taps, no CBV)
// UMABIND (INTEGRATION 161): 11 = dwm9_vs + dwm9lit_ps (dwm9_ps with every CB read a literal of p9_dwm's buffer: no device load; the buffer is still bound, never read), dwm's vertices
static const unsigned P9MIX_LOAD = 0x01, P9MIX_P8 = 0x02, P9MIX_SCIS = 0x04, P9MIX_TGT = 0x08, P9MIX_SRC = 0x10, P9MIX_A9 = 0x20, P9MIX_SPLIT = 0x40, P9MIX_ALL = 0x7f;

static Scene p9_mix(const char *name, unsigned m)
{
    static const float qp[6][2] = { { -1.0f, -1.0f }, { 1.0f, -1.0f }, { 1.0f, 1.0f }, { -1.0f, -1.0f }, { 1.0f, 1.0f }, { -1.0f, 1.0f } };
    static const float big[3][3] = { { -0.9f, -0.9f, 0.5f }, { 0.9f, -0.6f, 0.5f }, { -0.2f, 0.9f, 0.5f } };
    static const float a9[3][3] = { { -0.94f, 1.0f, 0.5f }, { 1.0f, 1.0f, 0.5f }, { -0.94f, -1.0f, 0.5f } };
    static const float b8[3][3] = { { -1.0f, 1.0f, 0.5f }, { 0.6f, 1.0f, 0.5f }, { -1.0f, -0.8f, 0.5f } };
    static const float CRGB[3][4] = { { 1, 0, 0, 1 }, { 0, 1, 0, 1 }, { 0, 0, 1, 1 } };     // build_scenes' colours
    static const uint32_t w0 = 8u;
    float t0x; memcpy(&t0x, &w0, 4);
    const float taps[8][4] = { { t0x, 2.0f, 1.0f, 0.0f }, { 0.0f, 0.0f, 0.0f, 0.0f }, { 0.663811f, 0.0f, 0.0962724f, 0.0f }, { 2.5f, 0.0f, 0.06f, 0.0f },
                               { 4.5f, 0.0f, 0.04f, 0.0f }, { 6.5f, 0.0f, 0.02f, 0.0f }, { 8.5f, 0.0f, 0.01f, 0.0f }, { 10.5f, 0.0f, 0.005f, 0.0f } };
    Scene s = base(name, 512, 512);
    s.tex = 1; s.compose = 1; s.tol = 3; s.linear = true;
    if (m & P9MIX_TGT) s.fmt = DXGI_FORMAT_B8G8R8A8_UNORM;
    s.src_fmt = (m & P9MIX_SRC) ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
    s.src_clear[0] = 0.1f; s.src_clear[1] = 0.2f; s.src_clear[2] = 0.3f; s.src_clear[3] = 1.0f;
    tri(s.src_verts, (m & P9MIX_A9) ? a9 : big, CRGB);
    if (m & (P9MIX_LOAD | P9MIX_P8)) {
        if (m & P9MIX_P8) { std::vector<float> v8; tri(v8, b8, CRGB); s.src_verts.insert(s.src_verts.end(), v8.begin(), v8.end()); }
        s.pre8 = true; s.lists = 2; s.split_exec = (m & P9MIX_SPLIT) != 0;
        s.no8draw = !(m & P9MIX_P8);
        s.clear_each = !(m & P9MIX_LOAD);
    }
    if (m & P9MIX_SCIS) { s.scis[0] = 0; s.scis[1] = 16; s.scis[2] = 30; s.scis[3] = 74; }
    // pair: shader, vertex form (0 dwm's: in1 = (u, v, 0, 0), in2 = (u, v, 1/512, 1/512); 1 kx8's: col = (1, 1, 1/512, 0), uv; 2 kx8's with col.w = 1/512), kx8's taps or dwm's buffer
    // tap: 0 dwm's 256-byte buffer, 1 kx8's taps, 2 dwm's buffer with kx8's taps in cb[0].yz / cb[2..9], 3 no CBV
    static const struct { Shaders sh; int vf; int tap; } pr[12] = { { SH_KX8, 1, 1 }, { SH_DWM9, 0, 0 }, { SH_BXPK, 0, 1 }, { SH_BXVK, 2, 0 }, { SH_BXNC, 0, 0 }, { SH_BXNV, 0, 0 },
                                                                    { SH_BXPK, 0, 0 }, { SH_DWM9, 0, 2 }, { SH_K16, 1, 3 }, { SH_K8, 1, 3 }, { SH_K4, 1, 3 }, { SH_DWM9LIT, 0, 0 } };
    const unsigned pi = m >> 8;
    s.sh = pr[pi].sh;
    for (int i = 0; i < 6; i++) {
        const float u = (qp[i][0] + 1.0f) * 0.5f, v = (1.0f - qp[i][1]) * 0.5f;
        s.verts.push_back(qp[i][0]); s.verts.push_back(qp[i][1]); s.verts.push_back(0.5f); s.verts.push_back(1.0f);
        if (pr[pi].vf == 0) {
            s.verts.push_back(u); s.verts.push_back(v); s.verts.push_back(0.0f); s.verts.push_back(0.0f);
            s.verts.push_back(u); s.verts.push_back(v); s.verts.push_back(1.0f / 512.0f); s.verts.push_back(1.0f / 512.0f);
        } else {
            s.verts.push_back(1.0f); s.verts.push_back(1.0f); s.verts.push_back(1.0f / 512.0f); s.verts.push_back(pr[pi].vf == 2 ? 1.0f / 512.0f : 0.0f);
            s.verts.push_back(u); s.verts.push_back(v); s.verts.push_back(0.0f); s.verts.push_back(0.0f);
        }
    }
    if (pr[pi].tap == 3) { s.draws.push_back({ 6, 0, 0, false, 0 }); return s; }
    s.cbraw = true;
    if (pr[pi].tap != 1) {     // p9_dwm's 256-byte buffer: the 12 logged words, taps cb[3..9], the rest 0
        static const uint32_t cbw[12] = { 8u, 0x40000000u, 0x3f800000u, 0u, 0xe474c927u, 0xcau, 0xe474d285u, 0xcau, 0x3f29ef85u, 0u, 0x3dc52a77u, 0u };
        static const float tap[7][2] = { { 2.49f, 0.085f }, { 4.48f, 0.072f }, { 6.47f, 0.058f }, { 8.46f, 0.044f }, { 10.45f, 0.031f }, { 12.44f, 0.020f }, { 14.43f, 0.012f } };
        for (int k = 0; k < 64; k++) {
            uint32_t w = k < 12 ? cbw[k] : 0u; float f;
            if (k >= 12 && k < 40 && (k & 3) == 0) memcpy(&w, &tap[(k - 12) / 4][0], 4);
            if (k >= 12 && k < 40 && (k & 3) == 2) memcpy(&w, &tap[(k - 12) / 4][1], 4);
            memcpy(&f, &w, 4); s.cbs.push_back(f);
        }
        if (pr[pi].tap == 2) {   // kx8's taps in dwm's buffer: cb[0].yz and cb[2..9] from kx8 (kx8's cb[8..9] do not exist = 0), cb[1] stays dwm's
            for (int k = 0; k < 4; k++) { s.cbs[k] = taps[0][k]; s.cbs[8 + k] = taps[2][k]; }
            for (int c = 3; c < 10; c++) for (int k = 0; k < 4; k++) s.cbs[c * 4 + k] = c < 8 ? taps[c][k] : 0.0f;
            for (int k = 40; k < 64; k++) s.cbs[k] = 0.0f;
        }
    } else
        for (auto &t : taps) for (int k = 0; k < 4; k++) s.cbs.push_back(t[k]);
    s.draws.push_back({ 6, 0, 0, false, 0 });
    return s;
}

// "p9_mix@<hex>" -> the mask (any mask runs: d3d12scenes adds an unlisted one on demand)
static bool p9_mix_mask(const char *n, unsigned *m)
{
    if (strncmp(n, "p9_mix@", 7) != 0 || !n[7]) return false;
    char *e = nullptr; unsigned long v = strtoul(n + 7, &e, 16);
    if (*e || (v & 0xff & ~P9MIX_ALL) || v >> 8 > 11) return false;
    *m = (unsigned)v;
    return true;
}

static void build_scenes()
{
    static const float P0[3][3] = { { -0.8f, -0.8f, 0.5f }, { 0.8f, -0.8f, 0.5f }, { 0.0f, 0.8f, 0.5f } };
    static const float CRGB[3][4] = { { 1, 0, 0, 1 }, { 0, 1, 0, 1 }, { 0, 0, 1, 1 } };
    static const float CWHITE[3][4] = { { 1, 1, 1, 1 }, { 1, 1, 1, 1 }, { 1, 1, 1, 1 } };
    // (a) sizes (vertex colours: also (c))
    const int sizes[][2] = { { 64, 64 }, { 256, 256 }, { 1920, 1080 }, { 4096, 4096 } };
    const char *snames[] = { "vbcolor", "size256", "size1920x1080", "size4096" };
    for (int i = 0; i < 4; i++) {
        Scene s = base(snames[i], sizes[i][0], sizes[i][1]);
        tri(s.verts, P0, CRGB);
        s.draws.push_back({ 3, 0, 0, false, 0 });
        g_scenes.push_back(s);
    }
    // (a2) data-dependent discard (INTEGRATION.md 015): da_ps discards where the interpolated alpha is below 0.5 (vertex 0 has alpha 0): Apple's alpha-test frame with the zero word U8
    {
        static const float CDA[3][4] = { { 1.0f, 0.2f, 0.1f, 0.0f }, { 0.1f, 1.0f, 0.2f, 1.0f }, { 0.2f, 0.1f, 1.0f, 1.0f } };
        Scene s = base("discard_alpha", 64, 64);
        s.sh = SH_DA;
        tri(s.verts, P0, CDA);
        s.draws.push_back({ 3, 0, 0, false, 0 });
        g_scenes.push_back(s);
    }
    // (b) constant buffer colour: the tint of a root CBV
    {
        Scene s = base("cbv", 64, 64);
        s.sh = SH_CB;
        tri(s.verts, P0, CWHITE);
        s.cbs = { 1.0f, 0.5f, 0.0f, 1.0f };
        s.draws.push_back({ 3, 0, 0, false, 0 });
        g_scenes.push_back(s);
    }
    // (b2) constant buffer read by the PIXEL shader (b0 visible to the pixel stage only): vertex colour (white) times the tint.  Same picture as "cbv"; the reference image is the WARP one (ref\pscbv.rgba,
    // identical in content to ref\cbv.rgba).  No macOS capture of a pixel program reading a buffer exists yet (g_c_fsbuf): this scene is the hardware test of the design (PS-CBV.md).
    {
        Scene s = base("pscbv", 64, 64);
        s.sh = SH_PC;
        tri(s.verts, P0, CWHITE);
        s.cbs = { 1.0f, 0.5f, 0.0f, 1.0f };
        s.draws.push_back({ 3, 0, 0, false, 0 });
        g_scenes.push_back(s);
    }
    // (b2') pstab: the pscbv set-up with pt_ps (a 16 x float4 local table indexed by SV_Position.x / 4, times the tint): the table goes through the pixel constant-data buffer (CBV slot b1)
    {
        Scene s = base("pstab", 64, 64);
        s.sh = SH_PC;
        s.pstab = 1;
        tri(s.verts, P0, CWHITE);
        s.cbs = { 1.0f, 0.5f, 1.0f, 1.0f };
        s.draws.push_back({ 3, 0, 0, false, 0 });
        g_scenes.push_back(s);
    }
    // (b2'') psloop (INTEGRATION.md 020): the pscbv set-up with lp_ps, a loop of tint.x = 8 trips in the pixel shader (gpubench ps_alu's control flow at 64x64, no sin / cos)
    {
        static const float C[3][4] = { { 1.0f, 0.2f, 0.1f, 1.0f }, { 0.1f, 1.0f, 0.2f, 1.0f }, { 0.2f, 0.1f, 1.0f, 1.0f } };
        Scene s = base("psloop", 64, 64);
        s.sh = SH_PC;
        s.pstab = 2;
        tri(s.verts, P0, C);
        s.cbs = { 8.0f, 0.0f, 0.0f, 1.0f };
        s.draws.push_back({ 3, 0, 0, false, 0 });
        g_scenes.push_back(s);
    }
    // (b3) general vertex mode (VARYINGS.md): vary4 = five attributes (POSITION float3 @0, COLOR float4 @12, TEXCOORD0 float2 @28, NORMAL float3 @36, TEXCOORD1 float @48, stride 52), four varyings
    // (colour, uv, normal, a scalar) combined in the pixel shader; attr_normal = POSITION float3 @0, NORMAL float3 @12, COLOR float4 @24 (stride 40), the normal lights the colour in the vertex shader.
    // WARP is the reference; no texture, no constant buffer: only the fetch and the varying link are under test.
    {
        static const float P[3][3] = { { -0.8f, -0.8f, 0.5f }, { 0.8f, -0.8f, 0.5f }, { 0.0f, 0.8f, 0.5f } };
        static const float C[3][4] = { { 1.0f, 0.2f, 0.1f, 1.0f }, { 0.1f, 1.0f, 0.2f, 1.0f }, { 0.2f, 0.1f, 1.0f, 1.0f } };
        static const float UV[3][2] = { { 0.0f, 0.0f }, { 1.0f, 0.0f }, { 0.5f, 1.0f } };
        static const float N[3][3] = { { 0.0f, 0.0f, 1.0f }, { 0.6f, 0.0f, 0.8f }, { 0.0f, 0.6f, 0.8f } };
        static const float K[3] = { 1.0f, 0.5f, 0.25f };
        Scene s = base("vary4", 64, 64);
        s.sh = SH_V4; s.stride = 52; s.tol = 3;
        for (int i = 0; i < 3; i++) {
            for (int k = 0; k < 3; k++) s.verts.push_back(P[i][k]);
            for (int k = 0; k < 4; k++) s.verts.push_back(C[i][k]);
            for (int k = 0; k < 2; k++) s.verts.push_back(UV[i][k]);
            for (int k = 0; k < 3; k++) s.verts.push_back(N[i][k]);
            s.verts.push_back(K[i]);
        }
        s.draws.push_back({ 3, 0, 0, false, 0 });
        g_scenes.push_back(s);
        Scene a = base("attr_normal", 64, 64);
        a.sh = SH_AN; a.stride = 40; a.tol = 3;
        for (int i = 0; i < 3; i++) {
            for (int k = 0; k < 3; k++) a.verts.push_back(P[i][k]);
            for (int k = 0; k < 3; k++) a.verts.push_back(N[i][k]);
            for (int k = 0; k < 4; k++) a.verts.push_back(C[i][k]);
        }
        a.draws.push_back({ 3, 0, 0, false, 0 });
        g_scenes.push_back(a);
    }
    // (b4) flat / noperspective interpolation (VARYINGS.md 2.3, 2.4): flat = POSITION float3 @0, COLOR float4 @12 (smooth), TEXCOORD0 float4 @28 (flat tint), TEXCOORD1 float @44 (flat), stride 48;
    // the tint is the same on all three vertices (no dependence on the provoking vertex), flat_pv has a different tint per vertex (D3D: the first vertex of the triangle provokes; WARP reference).
    // nopersp = POSITION float4 @0 (w 1, 2, 1), COLOR float4 @16 (smooth), TEXCOORD0 float2 @32 (noperspective), stride 40.
    {
        static const float P[3][3] = { { -0.8f, -0.8f, 0.5f }, { 0.8f, -0.8f, 0.5f }, { 0.0f, 0.8f, 0.5f } };
        static const float C[3][4] = { { 1.0f, 0.2f, 0.1f, 1.0f }, { 0.1f, 1.0f, 0.2f, 1.0f }, { 0.2f, 0.1f, 1.0f, 1.0f } };
        static const float T1[3][4] = { { 0.9f, 0.6f, 0.4f, 1.0f }, { 0.9f, 0.6f, 0.4f, 1.0f }, { 0.9f, 0.6f, 0.4f, 1.0f } };
        static const float T2[3][4] = { { 0.9f, 0.6f, 0.4f, 1.0f }, { 0.3f, 0.9f, 0.7f, 1.0f }, { 0.5f, 0.2f, 1.0f, 1.0f } };
        static const float K[3][1] = { { 0.75f }, { 0.75f }, { 0.75f } };
        static const float K2[3][1] = { { 0.75f }, { 0.25f }, { 0.5f } };
        for (int v = 0; v < 2; v++) {
            Scene f = base(v ? "flat_pv" : "flat", 64, 64);
            f.sh = SH_FL; f.stride = 48; f.tol = 3;
            for (int i = 0; i < 3; i++) {
                for (int k = 0; k < 3; k++) f.verts.push_back(P[i][k]);
                for (int k = 0; k < 4; k++) f.verts.push_back(C[i][k]);
                for (int k = 0; k < 4; k++) f.verts.push_back(v ? T2[i][k] : T1[i][k]);
                f.verts.push_back(v ? K2[i][0] : K[i][0]);
            }
            f.draws.push_back({ 3, 0, 0, false, 0 });
            g_scenes.push_back(f);
        }
        static const float W[3] = { 1.0f, 2.0f, 1.0f };
        static const float UV[3][2] = { { 0.0f, 0.0f }, { 1.0f, 0.0f }, { 0.5f, 1.0f } };
        Scene n = base("nopersp", 64, 64);
        n.sh = SH_NP; n.stride = 40; n.tol = 3;
        for (int i = 0; i < 3; i++) {
            for (int k = 0; k < 3; k++) n.verts.push_back(P[i][k] * W[i]);
            n.verts.push_back(W[i]);
            for (int k = 0; k < 4; k++) n.verts.push_back(C[i][k]);
            for (int k = 0; k < 2; k++) n.verts.push_back(UV[i][k]);
        }
        n.draws.push_back({ 3, 0, 0, false, 0 });
        g_scenes.push_back(n);
    }
    // (d) depth: near green first, far red second, D32_FLOAT, LESS
    {
        Scene s = base("depth", 64, 64);
        s.depth = true;
        static const float PN[3][3] = { { -0.4f, -0.5f, 0.4f }, { 0.9f, -0.5f, 0.4f }, { 0.25f, 0.6f, 0.4f } };
        static const float PF[3][3] = { { -0.8f, -0.7f, 0.8f }, { 0.8f, -0.7f, 0.8f }, { 0.0f, 0.8f, 0.8f } };
        static const float CG[3][4] = { { 0, 1, 0, 1 }, { 0, 1, 0, 1 }, { 0, 1, 0, 1 } };
        static const float CR[3][4] = { { 1, 0, 0, 1 }, { 1, 0, 0, 1 }, { 1, 0, 0, 1 } };
        tri(s.verts, PN, CG);
        tri(s.verts, PF, CR);
        s.draws.push_back({ 6, 0, 0, false, 0 });
        g_scenes.push_back(s);
        Scene s2 = s;                                                                      // the same, drawn far first (draw order must not matter)
        s2.name = "depth_far_first";
        s2.verts.clear();
        tri(s2.verts, PF, CR);
        tri(s2.verts, PN, CG);
        g_scenes.push_back(s2);
    }
    // (e0) D3D11-PATH D.17: the DWM pipeline shapes 098 refused.  tex_flat = the 8x8 checker (point) times a FLAT colour (the first vertex of each triangle provokes: the two triangles of the quad differ),
    // tex_nopersp = the checker times a NOPERSPECTIVE colour with w = 1 / 2 per vertex (the colour is screen-linear, the uv perspective-correct), pso_churn = tex_flat after 3 rounds of 40 live
    // pipelines created and released (the 098 pack registry: 64 entries, never freed), vmiss = the checker times (0.5 + colour) drawn through a layout WITHOUT the COLOR element the vertex shader
    // declares (D3D: the input reads 0, 0, 0, w; the picture is the checker at half brightness)
    {
        static const float qp[6][2] = { { -0.75f, -0.75f }, { 0.75f, -0.75f }, { 0.75f, 0.75f }, { -0.75f, -0.75f }, { 0.75f, 0.75f }, { -0.75f, 0.75f } };
        static const float qc[6][4] = { { 1.0f, 0.3f, 0.2f, 1.0f }, { 0.2f, 1.0f, 0.3f, 1.0f }, { 0.3f, 0.2f, 1.0f, 1.0f }, { 0.9f, 0.9f, 0.2f, 1.0f }, { 0.2f, 0.9f, 0.9f, 1.0f }, { 0.9f, 0.2f, 0.9f, 1.0f } };
        static const float qw[6] = { 1.0f, 2.0f, 1.0f, 1.0f, 1.0f, 2.0f };
        struct { const char *n; Shaders sh; int persp; int churn; } dv[] = { { "tex_flat", SH_TXFL, 0, 0 }, { "tex_nopersp", SH_TXNP, 1, 0 }, { "pso_churn", SH_TXFL, 0, 3 }, { "vmiss", SH_VM, 0, 0 } };
        for (auto &e : dv) {
            Scene s = base(e.n, 64, 64);
            s.sh = e.sh; s.tex = 8; s.tol = 3; s.churn = e.churn; s.gate_only = e.sh == SH_VM;
            s.clear[0] = s.clear[1] = s.clear[2] = 0.0f;
            for (int i = 0; i < 6; i++) {
                float w = e.persp ? qw[i] : 1.0f;
                s.verts.push_back(qp[i][0] * w); s.verts.push_back(qp[i][1] * w); s.verts.push_back(0.5f * w); s.verts.push_back(w);
                for (int k = 0; k < 4; k++) s.verts.push_back(qc[i][k]);
                s.verts.push_back((qp[i][0] + 0.75f) / 1.5f); s.verts.push_back((0.75f - qp[i][1]) / 1.5f); s.verts.push_back(0.0f); s.verts.push_back(0.0f);
            }
            s.draws.push_back({ 6, 0, 0, false, 0 });
            g_scenes.push_back(s);
        }
    }
    // (e) textures: 2x2 and 8x8 checker, point and linear; quad of two triangles, uv v = 0 at the top
    {
        static const float qp[6][2] = { { -0.75f, -0.75f }, { 0.75f, -0.75f }, { 0.75f, 0.75f }, { -0.75f, -0.75f }, { 0.75f, 0.75f }, { -0.75f, 0.75f } };
        struct { const char *n; int t; bool lin; } tv[] = { { "tex2x2_point", 2, false }, { "tex2x2_linear", 2, true }, { "texchk_point", 8, false }, { "texchk_linear", 8, true } };
        for (auto &e : tv) {
            Scene s = base(e.n, 64, 64);
            s.sh = SH_TX; s.tex = e.t; s.linear = e.lin; s.tol = e.lin ? 8 : 2;
            s.clear[0] = s.clear[1] = s.clear[2] = 0.0f;
            for (int i = 0; i < 6; i++) {
                s.verts.push_back(qp[i][0]); s.verts.push_back(qp[i][1]); s.verts.push_back(0.5f); s.verts.push_back(1.0f);
                s.verts.push_back(1.0f); s.verts.push_back(1.0f); s.verts.push_back(1.0f); s.verts.push_back(1.0f);
                s.verts.push_back((qp[i][0] + 0.75f) / 1.5f); s.verts.push_back((0.75f - qp[i][1]) / 1.5f); s.verts.push_back(0.0f); s.verts.push_back(0.0f);
            }
            s.draws.push_back({ 6, 0, 0, false, 0 });
            g_scenes.push_back(s);
            if (!strcmp(e.n, "tex2x2_point")) { Scene a = s; a.name = "texa"; a.sh = SH_TXA; a.tex = 3; g_scenes.push_back(a); }
            if (!strcmp(e.n, "texchk_point")) {      // INTEGRATION.md 100: SRVs of a level range / a slice range, a table whose first descriptor is unwritten
                Scene a = s; a.name = "srv_mip1"; a.tmips = 5; a.vmip = 1; a.vmips = 1; g_scenes.push_back(a);
                a.name = "srv_miprange"; a.vmip = 2; a.vmips = -1; g_scenes.push_back(a);
                Scene b = s; b.name = "srv_slice"; b.sh = SH_TAR; b.tslices = 4; b.vslice = 2; b.vslices = 2; g_scenes.push_back(b);
                Scene c = s; c.name = "null_descriptor"; c.nulltab = true; g_scenes.push_back(c);
            }
            if (!strcmp(e.n, "tex2x2_point")) { Scene g = s; g.name = "texsolid"; g.tex = 3; g_scenes.push_back(g); }
            if (!strcmp(e.n, "tex2x2_point")) { Scene d = s; d.name = "uvdbg"; d.sh = SH_UV; d.tex = 0; d.tol = 3; g_scenes.push_back(d); }
            // the general pixel texture path (section 13): ps2tex = t0 (2x2, point) and t1 (8x8 checker, linear) both sampled at uv, averaged; pscomputedcoord = t1 sampled at a coordinate the
            // shader computes (uv.yx mirrored and scaled: not the plain varying); psload = Load of the 4x4 test image at SV_Position / 16 (the Load sampler, element samplers + 1)
            if (!strcmp(e.n, "tex2x2_point")) {
                Scene a = s; a.name = "ps2tex"; a.sh = SH_TX2; a.tex = 2; a.tex2 = 8; a.linear2 = true; a.tol = 8; g_scenes.push_back(a);
                Scene b = s; b.name = "pscomputedcoord"; b.sh = SH_TXC; b.tex = 8; b.linear = false; b.tol = 3; g_scenes.push_back(b);
                Scene c = s; c.name = "psload"; c.sh = SH_TXL; c.tex = 4; c.tol = 2; g_scenes.push_back(c);
            }
        }
    }
    // (e2) formats beyond RGBA8 (a development stream): the vertex-colour triangle into a target of each format, the 4x4 test image (tex_image) sampled from a texture of each format.  The picture is converted to
    // RGBA8 by fmt_to_rgba8 on both sides, so the reference is what WARP stores in that format.  sRGB: the shader's linear output is encoded by the target, WARP and the adapter must agree (tolerance 3).
    {
        struct { const char *n; DXGI_FORMAT f; int tol; } rtf[] = {
            { "fmt_bgra_srgb", DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, 3 }, { "fmt_bgrx", DXGI_FORMAT_B8G8R8X8_UNORM, 2 }, { "fmt_fp16", DXGI_FORMAT_R16G16B16A16_FLOAT, 2 },
            { "fmt_rgb10a2", DXGI_FORMAT_R10G10B10A2_UNORM, 2 }, { "fmt_r16f", DXGI_FORMAT_R16_FLOAT, 2 }, { "fmt_r32f", DXGI_FORMAT_R32_FLOAT, 2 }, { "fmt_rg16f", DXGI_FORMAT_R16G16_FLOAT, 2 },
            { "fmt_fp32", DXGI_FORMAT_R32G32B32A32_FLOAT, 2 } };
        for (auto &e : rtf) {
            Scene s = base(e.n, 64, 64);
            tri(s.verts, P0, CRGB);
            s.draws.push_back({ 3, 0, 0, false, 0 });
            s.fmt = e.f; s.tol = e.tol;
            g_scenes.push_back(s);
        }
        static const float qp[6][2] = { { -0.75f, -0.75f }, { 0.75f, -0.75f }, { 0.75f, 0.75f }, { -0.75f, -0.75f }, { 0.75f, 0.75f }, { -0.75f, 0.75f } };
        struct { const char *n; DXGI_FORMAT f; int tol; } txf[] = {
            { "fmt_tex_fp16", DXGI_FORMAT_R16G16B16A16_FLOAT, 3 }, { "fmt_tex_fp32", DXGI_FORMAT_R32G32B32A32_FLOAT, 3 }, { "fmt_tex_rgb10a2", DXGI_FORMAT_R10G10B10A2_UNORM, 3 },
            { "fmt_tex_bgra_srgb", DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, 4 }, { "fmt_tex_bgrx", DXGI_FORMAT_B8G8R8X8_UNORM, 3 }, { "fmt_tex_r16f", DXGI_FORMAT_R16_FLOAT, 3 }, { "fmt_tex_r32f", DXGI_FORMAT_R32_FLOAT, 3 },
            { "fmt_tex_rg16f", DXGI_FORMAT_R16G16_FLOAT, 3 }, { "fmt_tex_bc1", DXGI_FORMAT_BC1_UNORM, 4 }, { "fmt_tex_bc3", DXGI_FORMAT_BC3_UNORM, 4 } };
        for (auto &e : txf) {
            Scene s = base(e.n, 64, 64);
            s.sh = SH_TX; s.tex = 4; s.texfmt = e.f; s.tol = e.tol;
            s.clear[0] = s.clear[1] = s.clear[2] = 0.0f;
            for (int i = 0; i < 6; i++) {
                s.verts.push_back(qp[i][0]); s.verts.push_back(qp[i][1]); s.verts.push_back(0.5f); s.verts.push_back(1.0f);
                s.verts.push_back(1.0f); s.verts.push_back(1.0f); s.verts.push_back(1.0f); s.verts.push_back(1.0f);
                s.verts.push_back((qp[i][0] + 0.75f) / 1.5f); s.verts.push_back((0.75f - qp[i][1]) / 1.5f); s.verts.push_back(0.0f); s.verts.push_back(0.0f);
            }
            s.draws.push_back({ 6, 0, 0, false, 0 });
            g_scenes.push_back(s);
        }
    }
    // (f) several draws in a list (same state, same first vertex: the generator's class has one vertex uniform table per pass), several lists (each clears and draws its own triangle: the last one is the
    // picture), 100 frames
    {
        Scene s = base("multidraw", 64, 64);
        // draw 0: triangle A, draw 1: A and B, draw 2: A again; the vertex buffer holds A (0..2) and B (3..5)
        float pa[3][3] = { { -0.8f, -0.8f, 0.5f }, { 0.1f, -0.8f, 0.5f }, { -0.35f, 0.1f, 0.5f } };
        float pb[3][3] = { { -0.1f, -0.1f, 0.5f }, { 0.8f, -0.1f, 0.5f }, { 0.35f, 0.8f, 0.5f } };
        static const float cg[3][4] = { { 0, 1, 0, 1 }, { 0, 1, 0, 1 }, { 1, 1, 0, 1 } };
        tri(s.verts, pa, CRGB);
        tri(s.verts, pb, cg);
        s.draws.push_back({ 3, 0, 0, false, 0 });
        s.draws.push_back({ 6, 0, 0, false, 0 });
        s.draws.push_back({ 3, 0, 0, false, 0 });
        g_scenes.push_back(s);
        Scene s2 = s;
        s2.name = "multilist";
        s2.lists = 3;
        s2.clear_each = true;
        s2.draws.clear();
        s2.draws.push_back({ 3, 0, 0, false, 0 });
        s2.draws.push_back({ 6, 0, 0, false, 0 });
        s2.draws.push_back({ 6, 0, 0, false, 0 });
        g_scenes.push_back(s2);
        Scene s3 = base("frames100", 64, 64);
        tri(s3.verts, P0, CRGB);
        s3.draws.push_back({ 3, 0, 0, false, 0 });
        s3.frames = 100;
        g_scenes.push_back(s3);
        Scene s4 = base("frames100_big", 1920, 1080);
        tri(s4.verts, P0, CRGB);
        s4.draws.push_back({ 3, 0, 0, false, 0 });
        s4.frames = 100;
        g_scenes.push_back(s4);
        Scene s5 = base("frames4096", 4096, 4096);   // 028: a longer GPU load (tile memory of 16M pixels per frame) for the SMC power-key discovery
        tri(s5.verts, P0, CRGB);
        s5.draws.push_back({ 3, 0, 0, false, 0 });
        s5.frames = 150;
        g_scenes.push_back(s5);
    }
    // (f2) draws that differ per draw: another first vertex AND another root CBV (tint) each, in one list.  Three white triangles side by side in one vertex buffer (first 0 / 3 / 6),
    // tints red, green, blue: the generator needs one vertex launch per draw (its own uniform table).  The expected picture is WARP's: left red, middle green, right blue triangle on the clear colour.
    {
        Scene s = base("drawvary", 64, 64);
        s.sh = SH_CB;
        float pt[3][3][3] = { { { -0.95f, -0.8f, 0.5f }, { -0.35f, -0.8f, 0.5f }, { -0.65f, 0.6f, 0.5f } },
                              { { -0.30f, -0.8f, 0.5f }, { 0.30f, -0.8f, 0.5f }, { 0.0f, 0.6f, 0.5f } },
                              { { 0.35f, -0.8f, 0.5f }, { 0.95f, -0.8f, 0.5f }, { 0.65f, 0.6f, 0.5f } } };
        for (int i = 0; i < 3; i++) tri(s.verts, pt[i], CWHITE);
        s.cbs = { 1.0f, 0.0f, 0.0f, 1.0f,  0.0f, 1.0f, 0.0f, 1.0f,  0.0f, 0.0f, 1.0f, 1.0f };
        s.draws.push_back({ 3, 0, 0, false, 0 });
        s.draws.push_back({ 3, 3, 0, false, 1 });
        s.draws.push_back({ 3, 6, 0, false, 2 });
        g_scenes.push_back(s);
        Scene r1 = s;                                  // the same picture with root 32-bit constants per draw
        r1.name = "rootconst"; r1.rootc = 1;
        g_scenes.push_back(r1);
        Scene r2 = s;                                  // draw 1 sets its tint with four single-value calls
        r2.name = "rootconst_single"; r2.rootc = 2;
        g_scenes.push_back(r2);
    }
    // (f3) state-only PSO change between draws: draw 0 and 2 use the culling pipeline (BACK, clockwise = front), draw 1 the non-culling one.  A (counter-clockwise: culled by pso 1) is drawn with
    // pso 1 -> absent; B (counter-clockwise) with pso 0 -> shown; C (clockwise) with pso 1 -> shown.  Expected: no left triangle, middle and right triangles.
    {
        Scene s = base("cullvary", 64, 64);
        s.cull2 = true;
        static const float A[3][3] = { { -0.95f, -0.8f, 0.5f }, { -0.35f, -0.8f, 0.5f }, { -0.65f, 0.6f, 0.5f } };      // A: counter-clockwise on screen
        static const float B[3][3] = { { -0.30f, -0.8f, 0.5f }, { 0.30f, -0.8f, 0.5f }, { 0.0f, 0.6f, 0.5f } };
        static const float C[3][3] = { { 0.35f, -0.8f, 0.5f }, { 0.65f, 0.6f, 0.5f }, { 0.95f, -0.8f, 0.5f } };         // C: clockwise
        tri(s.verts, A, CRGB); tri(s.verts, B, CRGB); tri(s.verts, C, CRGB);
        Draw d0 = { 3, 0, 0, false, 0 }, d1 = { 3, 3, 0, false, 0 }, d2 = { 3, 6, 0, false, 0 };
        d0.pso = 1; d1.pso = 0; d2.pso = 1;
        s.draws.push_back(d0); s.draws.push_back(d1); s.draws.push_back(d2);
        g_scenes.push_back(s);
    }
    // (d2) CAPTURE-G-GEN 9: stencil (depth32_float + stencil8; D24S8 is stored at float precision, the GPU has no 24-bit depth).
    //   stencil_mask (D24S8): a small red triangle writes stencil 1 (ALWAYS / REPLACE, no depth test), then a large green triangle draws where the stencil is NOT_EQUAL 1: red inside green.
    //   stencil_clear (D32_FLOAT_S8X24): depth and stencil cleared (1.0, stencil 1); green (ref 1, EQUAL under read mask 0x0f) passes, the larger red triangle with ref 0 fails everywhere (a stencil
    //   reference change between two draws of one pipeline); without the stencil clear the red one would show.
    //   stencil_twosided (D24S8): two triangles of opposite winding over one area (PF is the back face under D3D's default winding, PB the front: the WARP reference), front INCR / back DECR wrap
    //   from 0: the overlap is 0, the rest 1 or 0xff; then green with ref 1 EQUAL, blue with ref 0xff EQUAL: green where only the front triangle was (right), blue where only the back one was (left),
    //   red (the first two draws' colour) in the overlap.
    //   depth_d24 (D24S8, depth cleared only): the `depth` scene on a D24S8 target whose stencil is never cleared or used (the stencil plane stays as it is).
    {
        static const float PS_[3][3] = { { -0.3f, -0.3f, 0.5f }, { 0.3f, -0.3f, 0.5f }, { 0.0f, 0.4f, 0.5f } };
        static const float PL[3][3] = { { -0.9f, -0.9f, 0.5f }, { 0.9f, -0.9f, 0.5f }, { 0.0f, 0.9f, 0.5f } };
        static const float CG[3][4] = { { 0, 1, 0, 1 }, { 0, 1, 0, 1 }, { 0, 1, 0, 1 } };
        static const float CR[3][4] = { { 1, 0, 0, 1 }, { 1, 0, 0, 1 }, { 1, 0, 0, 1 } };
        static const float CB[3][4] = { { 0, 0, 1, 1 }, { 0, 0, 1, 1 }, { 0, 0, 1, 1 } };
        Scene m = base("stencil_mask", 64, 64);
        m.depth = true; m.zfmt = DXGI_FORMAT_D24_UNORM_S8_UINT; m.stencil = 1; m.sclr = true; m.sclear = 0;
        tri(m.verts, PS_, CR); tri(m.verts, PL, CG);
        Draw a = { 3, 0, 0, false, 0 }, b = { 3, 3, 0, false, 0 };
        a.pso = 0; a.sref = 1; b.pso = 1; b.sref = 1;
        m.draws.push_back(a); m.draws.push_back(b);
        g_scenes.push_back(m);
        Scene c = base("stencil_clear", 64, 64);
        c.depth = true; c.zfmt = DXGI_FORMAT_D32_FLOAT_S8X24_UINT; c.stencil = 2; c.sclr = true; c.sclear = 1;
        tri(c.verts, PS_, CG); tri(c.verts, PL, CR);
        Draw g = { 3, 0, 0, false, 0 }, r = { 3, 3, 0, false, 0 };
        g.sref = 1; r.sref = 0;
        c.draws.push_back(g); c.draws.push_back(r);
        g_scenes.push_back(c);
        static const float PF[3][3] = { { -0.8f, -0.6f, 0.5f }, { 0.4f, -0.6f, 0.5f }, { -0.2f, 0.6f, 0.5f } };   // the two orders of the vertices (PF back, PB front)
        static const float PB[3][3] = { { -0.4f, -0.6f, 0.5f }, { 0.2f, 0.6f, 0.5f }, { 0.8f, -0.6f, 0.5f } };
        Scene t = base("stencil_twosided", 64, 64);
        t.depth = true; t.zfmt = DXGI_FORMAT_D24_UNORM_S8_UINT; t.stencil = 3; t.sclr = true; t.sclear = 0;
        tri(t.verts, PF, CR); tri(t.verts, PB, CR); tri(t.verts, PL, CG); tri(t.verts, PL, CB);
        Draw t0 = { 3, 0, 0, false, 0 }, t1 = { 3, 3, 0, false, 0 }, t2 = { 3, 6, 0, false, 0 }, t3 = { 3, 9, 0, false, 0 };
        t2.pso = 1; t2.sref = 1; t3.pso = 1; t3.sref = 0xff;
        t.draws.push_back(t0); t.draws.push_back(t1); t.draws.push_back(t2); t.draws.push_back(t3);
        g_scenes.push_back(t);
        static const float PN[3][3] = { { -0.4f, -0.5f, 0.4f }, { 0.9f, -0.5f, 0.4f }, { 0.25f, 0.6f, 0.4f } };
        static const float PFR[3][3] = { { -0.8f, -0.7f, 0.8f }, { 0.8f, -0.7f, 0.8f }, { 0.0f, 0.8f, 0.8f } };
        Scene z = base("depth_d24", 64, 64);
        z.depth = true; z.zfmt = DXGI_FORMAT_D24_UNORM_S8_UINT;
        tri(z.verts, PN, CG); tri(z.verts, PFR, CR);
        z.draws.push_back({ 6, 0, 0, false, 0 });
        g_scenes.push_back(z);
        Scene z16 = z;                 // CAPTURE-G-GEN 10 d16: the same scene on a D16_UNORM target (Metal's Depth16Unorm): the picture of `depth`
        z16.name = "d16"; z16.zfmt = DXGI_FORMAT_D16_UNORM;
        g_scenes.push_back(z16);
        // CAPTURE-G-GEN 10:
        //   stencil_load (D24S8, two lists = two passes): list 0 clears depth + stencil (1.0, 0) and draws the small red triangle writing stencil 1 (ALWAYS / REPLACE); list 1 clears the colour and the
        //   depth only, then the large green triangle draws where the stencil is NOT_EQUAL 1: the second pass LOADS the stencil.  Picture: the green triangle with a hole of the clear colour where the
        //   red one was (a stencil read as 0 would leave no hole; the red colour itself is gone with the second colour clear).
        //   stencil_clear_anyvalue (D32_FLOAT_S8X24): the stencil cleared to 0x37 (a value outside the submit validator's old captured list); green (ref 0x37, EQUAL, read mask 0xff) passes, the larger
        //   red triangle drawn after it (ref 0x36) fails everywhere: green only.
        Scene ld = base("stencil_load", 64, 64);
        ld.depth = true; ld.zfmt = DXGI_FORMAT_D24_UNORM_S8_UINT; ld.stencil = 1; ld.sclr = true; ld.sclear = 0; ld.lists = 2; ld.keep_stencil = true;
        tri(ld.verts, PS_, CR); tri(ld.verts, PL, CG);
        Draw la = { 3, 0, 0, false, 0 }, lb = { 3, 3, 0, false, 0 };
        la.pso = 0; la.sref = 1; lb.pso = 1; lb.sref = 1;
        ld.draws.push_back(la); ld.draws.push_back(lb);
        g_scenes.push_back(ld);
        Scene av = base("stencil_clear_anyvalue", 64, 64);
        av.depth = true; av.zfmt = DXGI_FORMAT_D32_FLOAT_S8X24_UINT; av.stencil = 4; av.sclr = true; av.sclear = 0x37;
        tri(av.verts, PS_, CG); tri(av.verts, PL, CR);
        Draw ag = { 3, 0, 0, false, 0 }, ar = { 3, 3, 0, false, 0 };
        ag.sref = 0x37; ar.sref = 0x36;
        av.draws.push_back(ag); av.draws.push_back(ar);
        g_scenes.push_back(av);
    }
    // (d3) CAPTURE-G-GEN 10: several render targets (rule mrt_attachments): 2 / 3 / 4 RGBA8 targets cleared and stored, one pixel shader writing each a different function of the vertex colour
    //   (mrt<n>_ps: col, col.bgra, 1 - col, col / 2); the picture is the targets side by side.  mrt8 is refused by the generator (AGX UNRESOLVED(mrt-over-4), gate-known-refusals.txt).
    {
        static const int nrts[4] = { 2, 3, 4, 8 };
        static const char *const names[4] = { "mrt2", "mrt3", "mrt4", "mrt8" };
        for (int k = 0; k < 4; k++) {
            Scene s = base(names[k], 64, 64);
            s.sh = SH_MRT; s.nrt = nrts[k];
            s.verts = { -0.8f, -0.8f, 0.5f, 1, 1, 0, 0, 1, 0, 0, 0, 0,   0.8f, -0.8f, 0.5f, 1, 0, 1, 0, 1, 0, 0, 0, 0,   0.0f, 0.8f, 0.5f, 1, 0, 0, 1, 1, 0, 0, 0, 0 };
            s.draws.push_back({ 3, 0, 0, false, 0 });
            g_scenes.push_back(s);
        }
    }
    // (f4) two shader pairs in one pass: PSO A (vertex colour) / PSO B (red and blue swapped), draws A, B, A (r2_t_2pso_aba): left triangle as it is, middle swapped, right as it is
    {
        Scene s = base("twopso", 64, 64);
        s.ps2 = true;
        static const float PA[3][3] = { { -0.95f, -0.8f, 0.5f }, { -0.35f, -0.8f, 0.5f }, { -0.65f, 0.6f, 0.5f } };
        static const float PB[3][3] = { { -0.30f, -0.8f, 0.5f }, { 0.30f, -0.8f, 0.5f }, { 0.0f, 0.6f, 0.5f } };
        static const float PC[3][3] = { { 0.35f, -0.8f, 0.5f }, { 0.95f, -0.8f, 0.5f }, { 0.65f, 0.6f, 0.5f } };
        tri(s.verts, PA, CRGB); tri(s.verts, PB, CRGB); tri(s.verts, PC, CRGB);
        Draw d0 = { 3, 0, 0, false, 0 }, d1 = { 3, 3, 0, false, 0 }, d2 = { 3, 6, 0, false, 0 };
        d1.pso = 1;
        s.draws.push_back(d0); s.draws.push_back(d1); s.draws.push_back(d2);
        g_scenes.push_back(s);
    }
    // (f5) different textures per launch (CAPTURE-G-GEN item 2, g_e_2pso_tex): one PSO, three triangles A B A, each its own SRV (A = the 2x2 red / green / blue / white image, B = the same image
    // with the colours reversed): the generator relaunches only the fragment group with a D5 slot of its own per draw.  WARP is the reference.
    {
        Scene s = base("tex2launch", 64, 64);
        s.sh = SH_TX; s.tex = 2; s.tex2 = 9; s.srvsel = true;
        s.clear[0] = s.clear[1] = s.clear[2] = 0.0f;
        static const float tp[3][3][3] = { { { -0.95f, -0.8f, 0.5f }, { -0.35f, -0.8f, 0.5f }, { -0.65f, 0.6f, 0.5f } },
                                           { { -0.30f, -0.8f, 0.5f }, { 0.30f, -0.8f, 0.5f }, { 0.0f, 0.6f, 0.5f } },
                                           { { 0.35f, -0.8f, 0.5f }, { 0.95f, -0.8f, 0.5f }, { 0.65f, 0.6f, 0.5f } } };
        static const float tuv[3][2] = { { 0.0f, 1.0f }, { 1.0f, 1.0f }, { 0.5f, 0.0f } };
        for (int k = 0; k < 3; k++)
            for (int i = 0; i < 3; i++) {
                s.verts.push_back(tp[k][i][0]); s.verts.push_back(tp[k][i][1]); s.verts.push_back(tp[k][i][2]); s.verts.push_back(1.0f);
                s.verts.push_back(1.0f); s.verts.push_back(1.0f); s.verts.push_back(1.0f); s.verts.push_back(1.0f);
                s.verts.push_back(tuv[i][0]); s.verts.push_back(tuv[i][1]); s.verts.push_back(0.0f); s.verts.push_back(0.0f);
            }
        s.draws.push_back({ 3, 0, 0, false, 0 });          // A
        s.draws.push_back({ 3, 3, 0, false, 1 });          // B
        s.draws.push_back({ 3, 6, 0, false, 0 });          // A
        g_scenes.push_back(s);
    }
    // (f6) per-draw pixel constants (CAPTURE-G-GEN item 3, g_e_fsbuf_offs): the pixel shader reads root CBV b0 (tint), three white triangles, tints red / green / blue at CBV offsets 0 / 256 / 512; the
    // generator relaunches only the fragment group per draw.  The picture is the one of drawvary (WARP reference).
    {
        Scene s = base("pscbv_vary", 64, 64);
        s.sh = SH_PC;
        float pt[3][3][3] = { { { -0.95f, -0.8f, 0.5f }, { -0.35f, -0.8f, 0.5f }, { -0.65f, 0.6f, 0.5f } },
                              { { -0.30f, -0.8f, 0.5f }, { 0.30f, -0.8f, 0.5f }, { 0.0f, 0.6f, 0.5f } },
                              { { 0.35f, -0.8f, 0.5f }, { 0.95f, -0.8f, 0.5f }, { 0.65f, 0.6f, 0.5f } } };
        for (int i = 0; i < 3; i++) tri(s.verts, pt[i], CWHITE);
        s.cbs = { 1.0f, 0.0f, 0.0f, 1.0f,  0.0f, 1.0f, 0.0f, 1.0f,  0.0f, 0.0f, 1.0f, 1.0f };
        s.draws.push_back({ 3, 0, 0, false, 0 });
        s.draws.push_back({ 3, 3, 0, false, 1 });
        s.draws.push_back({ 3, 6, 0, false, 2 });
        g_scenes.push_back(s);
    }
    // (f6') D3D11-PATH D.14 (e): a pixel CBV on a Load pass: list 0 clears and draws the left triangle, list 1 draws the right one without a clear, both through the pixel shader that reads root CBV b0
    // (tint).  The second pass is a Load pass, whose pixel ESL block is Apple's 384-byte Load form (head, end, tail program): the CBV window goes into its head.  WARP is the reference.
    {
        Scene s = base("pscbv_load", 64, 64);
        s.sh = SH_PC; s.lists = 2;
        static const float LA[3][3] = { { -0.95f, -0.8f, 0.5f }, { 0.05f, -0.8f, 0.5f }, { -0.45f, 0.6f, 0.5f } };
        static const float LB[3][3] = { { -0.05f, -0.8f, 0.5f }, { 0.95f, -0.8f, 0.5f }, { 0.45f, 0.6f, 0.5f } };
        tri(s.verts, LA, CWHITE); tri(s.verts, LB, CWHITE);
        s.cbs = { 1.0f, 0.5f, 0.0f, 1.0f };
        s.draws.push_back({ 3, 0, 0, false, 0 });
        s.draws.push_back({ 3, 3, 0, false, 0 });
        g_scenes.push_back(s);
    }
    // (f8) D3D11-PATH D.14 (b): large CPU-uploaded textures sampled in place.  tex_big_lin: DWM's 3456 x 2234 BGRA8 SHADER_RESOURCE texture (one level: the linear state over its own rows);
    // tex_big_bc1: a 2048 x 2048 BC1 texture (twiddled storage behind its rows in its own allocation).  A triangle with the full uv range, linear filter, WARP is the reference.
    for (int k = 0; k < 2; k++) {
        Scene s = base(k ? "tex_big_bc1" : "tex_big_lin", 128, 128);
        s.sh = SH_TX; s.tex = k ? 2048 : 1000; s.texfmt = k ? DXGI_FORMAT_BC1_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM; s.linear = true; s.tol = 10;
        s.clear[0] = s.clear[1] = s.clear[2] = 0.0f;
        static const float tp[3][3] = { { -0.95f, -0.95f, 0.5f }, { 0.95f, -0.95f, 0.5f }, { -0.95f, 0.95f, 0.5f } };
        static const float tuv[3][2] = { { 0.0f, 1.0f }, { 1.0f, 1.0f }, { 0.0f, 0.0f } };
        for (int i = 0; i < 3; i++) {
            s.verts.push_back(tp[i][0]); s.verts.push_back(tp[i][1]); s.verts.push_back(tp[i][2]); s.verts.push_back(1.0f);
            s.verts.push_back(1.0f); s.verts.push_back(1.0f); s.verts.push_back(1.0f); s.verts.push_back(1.0f);
            s.verts.push_back(tuv[i][0]); s.verts.push_back(tuv[i][1]); s.verts.push_back(0.0f); s.verts.push_back(0.0f);
        }
        s.draws.push_back({ 3, 0, 0, false, 0 });
        g_scenes.push_back(s);
    }
    // (f9) D3D11-PATH D.14 (d): integer vertex formats: POSITION R16G16_SINT, COLOR R8G8B8A8_UINT (8-byte vertices, raw words in the float vector); red / green / blue corners
    {
        Scene s = base("vfmt_sint16", 64, 64);
        s.sh = SH_SI; s.stride = 8;
        static const int16_t P[3][2] = { { -800, -800 }, { 800, -800 }, { 0, 800 } };
        static const uint32_t C[3] = { 0xff0000ffu, 0xff00ff00u, 0xffff0000u };
        for (int i = 0; i < 3; i++) {
            uint32_t w0 = (uint32_t)(uint16_t)P[i][0] | (uint32_t)(uint16_t)P[i][1] << 16;
            float f0, f1;
            memcpy(&f0, &w0, 4); memcpy(&f1, &C[i], 4);
            s.verts.push_back(f0); s.verts.push_back(f1);
        }
        s.draws.push_back({ 3, 0, 0, false, 0 });
        g_scenes.push_back(s);
    }
    // (f7) colour load (CAPTURE-G-GEN item 1, g_a_load_1cb / g_a_load_2cb): list 0 clears the target and draws triangle A, list 1 draws triangle B ON TOP without a clear (OMSetRenderTargets only: the old
    // contents are kept = loadAction Load).  load1: both lists in one ExecuteCommandLists call, load2: one call per list.  Expected (WARP): both triangles on the clear colour.
    for (int split = 0; split < 2; split++) {
        Scene s = base(split ? "load2" : "load1", 64, 64);
        s.lists = 2; s.split_exec = split != 0;
        static const float LA[3][3] = { { -0.95f, -0.8f, 0.5f }, { 0.05f, -0.8f, 0.5f }, { -0.45f, 0.6f, 0.5f } };
        static const float LB[3][3] = { { -0.05f, -0.8f, 0.5f }, { 0.95f, -0.8f, 0.5f }, { 0.45f, 0.6f, 0.5f } };
        tri(s.verts, LA, CRGB); tri(s.verts, LB, CRGB);
        s.draws.push_back({ 3, 0, 0, false, 0 });
        s.draws.push_back({ 3, 3, 0, false, 0 });
        g_scenes.push_back(s);
    }
    // (g) indexed draw: two quads of 4 vertices each (second one at base vertex 4), 6 indices
    {
        Scene s = base("indexed", 64, 64);
        static const float qc[4][4] = { { 1, 0, 0, 1 }, { 0, 1, 0, 1 }, { 0, 0, 1, 1 }, { 1, 1, 0, 1 } };
        static const float qx[4][2] = { { -0.8f, -0.8f }, { -0.1f, -0.8f }, { -0.1f, -0.1f }, { -0.8f, -0.1f } };
        for (int i = 0; i < 4; i++) { s.verts.push_back(qx[i][0]); s.verts.push_back(qx[i][1]); s.verts.push_back(0.5f); s.verts.push_back(1.0f); for (int k = 0; k < 4; k++) s.verts.push_back(qc[i][k]); for (int k = 0; k < 4; k++) s.verts.push_back(0.0f); }
        for (int i = 0; i < 4; i++) { s.verts.push_back(qx[i][0] + 0.9f); s.verts.push_back(qx[i][1] + 0.9f); s.verts.push_back(0.5f); s.verts.push_back(1.0f); for (int k = 0; k < 4; k++) s.verts.push_back(qc[(i + 1) & 3][k]); for (int k = 0; k < 4; k++) s.verts.push_back(0.0f); }
        s.idx = { 0, 1, 2, 0, 2, 3 };
        s.draws.push_back({ 6, 0, 0, true, 0 });
        g_scenes.push_back(s);
        Scene s1 = s;
        s1.name = "indexed_base";
        s1.draws.clear();
        s1.draws.push_back({ 6, 0, 4, true, 0 });           // base vertex 4: the second quad
        g_scenes.push_back(s1);
        Scene s2 = s;
        s2.name = "indexed32";
        s2.idx32 = true;
        g_scenes.push_back(s2);
    }
    // (g2) CAPTURE-G-COMPILER 19, the Edge / ANGLE shader features:
    //   zout: SV_Depth = the vertex alpha. Green first at geometric z 0.8 with shader depth 0.3, red second at geometric z 0.2 with shader depth 0.6 over it: with the depth output the red one
    //         fails LESS and the green stays; a program that ignored SV_Depth would show red (0.2 < 0.8).  D32_FLOAT, LESS.
    //   deriv_fwidth: fwidth / ddx / ddy of the quad's uv (0..1 over 48 pixels): constant colours; discard_cf: discard in an if and in an else arm (vertex colours vary over the triangle);
    //   samp_bias / samp_grad: the 8x8 checker (one level: the bias and the gradients pick level 0, the picture equals the plain sample) through SampleBias (constant + register) / SampleGrad
    {
        Scene s = base("zout", 64, 64);
        s.sh = SH_ZO; s.depth = true;
        static const float PG[3][3] = { { -0.8f, -0.7f, 0.8f }, { 0.8f, -0.7f, 0.8f }, { 0.0f, 0.8f, 0.8f } };
        static const float PR[3][3] = { { -0.5f, -0.5f, 0.2f }, { 0.9f, -0.5f, 0.2f }, { 0.25f, 0.6f, 0.2f } };
        static const float CG[3][4] = { { 0, 1, 0, 0.3f }, { 0, 1, 0, 0.3f }, { 0, 1, 0, 0.3f } };
        static const float CR[3][4] = { { 1, 0, 0, 0.6f }, { 1, 0, 0, 0.6f }, { 1, 0, 0, 0.6f } };
        tri(s.verts, PG, CG);
        tri(s.verts, PR, CR);
        s.draws.push_back({ 6, 0, 0, false, 0 });
        g_scenes.push_back(s);
        Scene dc = base("discard_cf", 64, 64);
        dc.sh = SH_DC;
        static const float PD[3][3] = { { -0.9f, -0.9f, 0.5f }, { 0.9f, -0.9f, 0.5f }, { 0.0f, 0.9f, 0.5f } };
        static const float CD[3][4] = { { 1.0f, 0.0f, 0.2f, 1.0f }, { 0.0f, 1.0f, 0.9f, 1.0f }, { 0.2f, 0.9f, 0.0f, 1.0f } };
        tri(dc.verts, PD, CD);
        dc.draws.push_back({ 3, 0, 0, false, 0 });
        g_scenes.push_back(dc);
        static const float qp[6][2] = { { -0.75f, -0.75f }, { 0.75f, -0.75f }, { 0.75f, 0.75f }, { -0.75f, -0.75f }, { 0.75f, 0.75f }, { -0.75f, 0.75f } };
        struct { const char *n; Shaders sh; int tex; int tol; } tq[] = { { "deriv_fwidth", SH_FW, 0, 3 }, { "samp_bias", SH_TB, 8, 3 }, { "samp_grad", SH_TG, 8, 3 } };
        for (auto &e : tq) {
            Scene q = base(e.n, 64, 64);
            q.sh = e.sh; q.tex = e.tex; q.tol = e.tol;
            q.clear[0] = q.clear[1] = q.clear[2] = 0.0f;
            for (int i = 0; i < 6; i++) {
                q.verts.push_back(qp[i][0]); q.verts.push_back(qp[i][1]); q.verts.push_back(0.5f); q.verts.push_back(1.0f);
                q.verts.push_back(1.0f); q.verts.push_back(1.0f); q.verts.push_back(1.0f); q.verts.push_back(0.25f);     // alpha 0.25 = the register bias of samp_bias
                q.verts.push_back((qp[i][0] + 0.75f) / 1.5f); q.verts.push_back((0.75f - qp[i][1]) / 1.5f); q.verts.push_back(0.0f); q.verts.push_back(0.0f);
            }
            q.draws.push_back({ 6, 0, 0, false, 0 });
            g_scenes.push_back(q);
        }
    }
    // (h) blending: an opaque triangle, two half transparent ones over it, in each family of the macOS r_bl_* corpus ("blend" = SRC_ALPHA, INV_SRC_ALPHA)
    static const char *const blnames[] = { "blend", "blend_premul", "blend_add", "blend_revsub", "blend_min", "blend_max", "blend_mult", "blend_const", "blend_dual", "blend_mask",
                                           "blend_mask_rgb", "blend_premul_rgb", "blend_dual_rgb", "blend_premul_a", "blend_mask_g" };
    for (int bi = 0; bi < 15; bi++) {
        Scene s = base(blnames[bi], 64, 64);
        s.bl = bi + 1;
        if (s.bl == BL_DUAL || s.bl == BL_DUAL_RGB) s.sh = SH_DUAL;
        if (s.bl == BL_PREMUL_RGB || s.bl == BL_DUAL_RGB) s.fmt = DXGI_FORMAT_B8G8R8A8_UNORM;     // D2D's text targets are BGRA8
        static const float PA[3][3] = { { -0.9f, -0.9f, 0.5f }, { 0.9f, -0.9f, 0.5f }, { 0.0f, 0.9f, 0.5f } };
        static const float PB[3][3] = { { -0.6f, -0.5f, 0.5f }, { 0.7f, -0.2f, 0.5f }, { -0.2f, 0.7f, 0.5f } };
        static const float PC[3][3] = { { -0.7f, 0.3f, 0.5f }, { 0.6f, 0.2f, 0.5f }, { 0.5f, -0.8f, 0.5f } };
        // mid-tone colours (no saturated primaries: min / max / multiply / add give different pictures); the clear colour is (0.2, 0.4, 0.6, 1)
        static const float CA[3][4] = { { 0.9f, 0.3f, 0.1f, 0.9f }, { 0.9f, 0.3f, 0.1f, 0.9f }, { 0.9f, 0.3f, 0.1f, 0.9f } };
        static const float CB[3][4] = { { 0.2f, 0.7f, 0.4f, 0.5f }, { 0.2f, 0.7f, 0.4f, 0.5f }, { 0.2f, 0.7f, 0.4f, 0.5f } };
        static const float CC[3][4] = { { 0.3f, 0.2f, 0.8f, 0.25f }, { 0.3f, 0.2f, 0.8f, 0.25f }, { 0.3f, 0.2f, 0.8f, 0.25f } };
        tri(s.verts, PA, CA); tri(s.verts, PB, CB); tri(s.verts, PC, CC);
        s.draws.push_back({ 3, 0, 0, false, 0 });
        s.draws.push_back({ 3, 3, 0, false, 0 });
        s.draws.push_back({ 3, 6, 0, false, 0 });
        g_scenes.push_back(s);
        if (bi < 2) {      // CAPTURE-G-COMPILER 19: alpha / premultiplied blending into r8, rg8 and rgba16f targets (oracle bl_R8Unorm / bl_RG8Unorm / bl_RGBA16Float)
            static const char *const fn[2][3] = { { "blend_r8", "blend_rg8", "blend_fp16" }, { "blend_premul_r8", "blend_premul_rg8", "blend_premul_fp16" } };
            static const DXGI_FORMAT ff[3] = { DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R8G8_UNORM, DXGI_FORMAT_R16G16B16A16_FLOAT };
            for (int k = 0; k < 3; k++) { Scene f = s; f.name = fn[bi][k]; f.fmt = ff[k]; f.tol = 3; g_scenes.push_back(f); }
        }
    }

    // (i) DWM compose (INTEGRATION 065): t0 is a render target another "process" drew into; the main pass blends a quad sampling it (premultiplied / alpha) into a BGRA8 primary
    {
        struct { const char *n; int dim; Shaders sh; int bl; DXGI_FORMAT sf; } cv[] = {
            { "dwm_compose_premul", 64, SH_TX, BL_PREMUL, DXGI_FORMAT_R8G8B8A8_UNORM },
            { "dwm_compose_alpha", 64, SH_DK, BL_ALPHA, DXGI_FORMAT_B8G8R8A8_UNORM },
            { "dwm_compose_128", 128, SH_TX, BL_PREMUL, DXGI_FORMAT_R8G8B8A8_UNORM },
            { "dwm_compose_frames", 64, SH_TX, BL_PREMUL, DXGI_FORMAT_R8G8B8A8_UNORM },     // D3D11-PATH D.9: 4 frames, the offscreen target re-rendered in another colour each frame
            { "dwm_compose_const", 64, SH_TX, BL_CONST, DXGI_FORMAT_R8G8B8A8_UNORM } };     // P9HANG round 28: a sampling pipeline with the blend constant (ClearType's PSO shape, oracle bc_tex): the window block U4..U7
        static const float qp[6][2] = { { -0.75f, -0.75f }, { 0.75f, -0.75f }, { 0.75f, 0.75f }, { -0.75f, -0.75f }, { 0.75f, 0.75f }, { -0.75f, 0.75f } };
        for (auto &e : cv) {
            Scene s = base(e.n, e.dim, e.dim);
            s.sh = e.sh; s.bl = e.bl; s.tex = 1; s.compose = 1; s.tol = 3; s.fmt = DXGI_FORMAT_B8G8R8A8_UNORM;
            s.src_fmt = e.sf; s.src_clear[0] = s.src_clear[1] = s.src_clear[2] = 0.1f; s.src_clear[3] = 0.9f;
            if (!strcmp(e.n, "dwm_compose_frames")) { s.frames = 4; s.src_vary = 1; }
            tri(s.src_verts, P0, CRGB);
            for (int i = 0; i < 6; i++) {
                s.verts.push_back(qp[i][0]); s.verts.push_back(qp[i][1]); s.verts.push_back(0.5f); s.verts.push_back(1.0f);
                for (int k = 0; k < 4; k++) s.verts.push_back(0.8f);
                s.verts.push_back((qp[i][0] + 0.75f) / 1.5f); s.verts.push_back((0.75f - qp[i][1]) / 1.5f); s.verts.push_back(0.0f); s.verts.push_back(0.0f);
            }
            s.draws.push_back({ 6, 0, 0, false, 0 });
            g_scenes.push_back(s);
        }
    }

    // P9HANG.md: dwm's pass 9 (agx-int-130, KMD fences 19 / 30, GPU hang without stamps): one 6-vertex draw into a 512x512 compressed target sampling another 512x512 compressed
    // target with SymmetricKernelX8 (16 samples, taps in the pixel CBV b0). p9_kx8 = that shape with pass 9's first 12 CB words; p9_k16 / p9_k8 = 16 / 8 samples without a CBV (the ladder
    // between the 4-sample program of passes 6/7, which ran, and pass 9). The step (col.zw) is one source texel in x.
    {
        // P9HANG.md round 2: the ladder p9_k4 (control: at most 4 samples = the code that ran) .. p9_k7, and p9_k8_lin (k8 with LINEAR source and target: AGXUMD_LINRT=2, no compression)
        struct { const char *n; Shaders sh; bool lin; int sz; } kv[] = { { "p9_kx8", SH_KX8, false, 512 }, { "p9_k16", SH_K16, false, 512 }, { "p9_k8", SH_K8, false, 512 }, { "p9_k16_t32", SH_K16, false, 32 },
                                                                 { "p9_k4", SH_K4, false, 512 }, { "p9_k5", SH_K5, false, 512 }, { "p9_k6", SH_K6, false, 512 }, { "p9_k7", SH_K7, false, 512 }, { "p9_k8_lin", SH_K8, true, 512 },
                                                                 { "p9_k20", SH_K20, false, 512 }, { "p9_k24", SH_K24, false, 512 }, { "p9_k32", SH_K32, false, 512 } };   // round 3: more samples than 16 windows
        static const float qp[6][2] = { { -1.0f, -1.0f }, { 1.0f, -1.0f }, { 1.0f, 1.0f }, { -1.0f, -1.0f }, { 1.0f, 1.0f }, { -1.0f, 1.0f } };
        static const float big[3][3] = { { -0.9f, -0.9f, 0.5f }, { 0.9f, -0.6f, 0.5f }, { -0.2f, 0.9f, 0.5f } };
        static const uint32_t w0 = 8u;      // pass 9's ps_cb0 word 0 (1.12104e-44 as a float = the integer 8)
        float t0x; memcpy(&t0x, &w0, 4);
        const float taps[8][4] = { { t0x, 2.0f, 1.0f, 0.0f }, { 0.0f, 0.0f, 0.0f, 0.0f }, { 0.663811f, 0.0f, 0.0962724f, 0.0f }, { 2.5f, 0.0f, 0.06f, 0.0f },
                                   { 4.5f, 0.0f, 0.04f, 0.0f }, { 6.5f, 0.0f, 0.02f, 0.0f }, { 8.5f, 0.0f, 0.01f, 0.0f }, { 10.5f, 0.0f, 0.005f, 0.0f } };
        for (auto &e : kv) {
            Scene s = base(e.n, e.sz, e.sz); /* p9_k16_t32: UMA T4, one 32x32 tile */
            s.sh = e.sh; s.tex = 1; s.compose = 1; s.tol = 3; s.linear = true; s.linrt = e.lin;
            s.src_fmt = DXGI_FORMAT_R8G8B8A8_UNORM; s.src_clear[0] = 0.1f; s.src_clear[1] = 0.2f; s.src_clear[2] = 0.3f; s.src_clear[3] = 1.0f;
            tri(s.src_verts, big, CRGB);
            for (int i = 0; i < 6; i++) {
                s.verts.push_back(qp[i][0]); s.verts.push_back(qp[i][1]); s.verts.push_back(0.5f); s.verts.push_back(1.0f);
                s.verts.push_back(1.0f); s.verts.push_back(1.0f); s.verts.push_back(1.0f / (float)e.sz); s.verts.push_back(0.0f);     // col: zw = the texel step
                s.verts.push_back((qp[i][0] + 1.0f) * 0.5f); s.verts.push_back((1.0f - qp[i][1]) * 0.5f); s.verts.push_back(0.0f); s.verts.push_back(0.0f);
            }
            if (e.sh == SH_KX8) { s.cbraw = true; for (auto &t : taps) for (int k = 0; k < 4; k++) s.cbs.push_back(t[k]); }
            s.draws.push_back({ 6, 0, 0, false, 0 });
            g_scenes.push_back(s);
        }
    }

    // P9DWM.md: dwm's real pass 9 of run 153b (DisplayMode 3, the 19-pass logon frame, GPU hang at its first execution), replayed with dwm's own DXIL (dwm9_vs / dwm9_ps: the
    // AGXUMD_SHADERDUMP bitcode, validator-clean container, same agx3c code: 1466 bytes, 72 GPRs, 208 instructions). From umd-1888.log 43845-43976:
    //   A = 0x10009480000 512x512 BGRA8 compressed, drawn by passes 5-7 (own submissions); B = 0x100095a0000 512x512 BGRA8 compressed, drawn by pass 8 (own submission);
    //   pass 9: Load pass on B, one 6-vertex draw (stride 48, 3 x float4), viewport 512x512, scissor 0,16-30,74, t0 = A, s0, pixel CBV b0 in place (a 256-byte constant buffer, offset 0).
    // The PS reads cb[0].yz (2, 1: the coordinate scale), cb[2..9] (8 taps: offset xy, weight z; 16 samples), not cb[1] (dwm's 0x000000ca_e474c927 heap words, kept bit for bit).
    // Words 0..11 are the logged ones; cb[3..9] are not in the log (only 12 words are printed): plausible taps.  Vertices: in1 = (u, v) of the quad corner, in2 = (u, v, 1/512, 1/512).
    // Variants (one factor each): _clr (Clear pass, no pass 8), _full (no scissor), _rgba (R8G8B8A8 source and target), _1x (both lists in one ExecuteCommandLists).
    {
        struct { const char *n; bool pre8, sc, bgra, split; } dv[] = { { "p9_dwm", true, true, true, true }, { "p9_dwm_clr", false, true, true, true }, { "p9_dwm_full", true, false, true, true },
                                                                    { "p9_dwm_rgba", true, true, false, true }, { "p9_dwm_1x", true, true, true, false } };
        static const float qp[6][2] = { { -1.0f, -1.0f }, { 1.0f, -1.0f }, { 1.0f, 1.0f }, { -1.0f, -1.0f }, { 1.0f, 1.0f }, { -1.0f, 1.0f } };
        static const float a9[3][3] = { { -0.94f, 1.0f, 0.5f }, { 1.0f, 1.0f, 0.5f }, { -0.94f, -1.0f, 0.5f } };   // A: a vertical edge at x ~ 15 inside pass 9's scissor (the horizontal blur crosses it)
        static const float b8[3][3] = { { -1.0f, 1.0f, 0.5f }, { 0.6f, 1.0f, 0.5f }, { -1.0f, -0.8f, 0.5f } };     // pass 8: another triangle into B (what the Load pass keeps)
        static const uint32_t cbw[64] = {
            8u, 0x40000000u, 0x3f800000u, 0u,                       // cb[0]: asint 8, 2.0, 1.0, 0 (logged)
            0xe474c927u, 0xcau, 0xe474d285u, 0xcau,                 // cb[1]: dwm's heap words (logged; not read)
            0x3f29ef85u, 0u, 0x3dc52a77u, 0u };                     // cb[2]: 0.663811, 0, 0.0962724, 0 (logged); cb[3..9] below, the rest of the 256 bytes 0
        static const float tap[7][2] = { { 2.49f, 0.085f }, { 4.48f, 0.072f }, { 6.47f, 0.058f }, { 8.46f, 0.044f }, { 10.45f, 0.031f }, { 12.44f, 0.020f }, { 14.43f, 0.012f } };
        for (auto &e : dv) {
            Scene s = base(e.n, 512, 512);
            s.sh = SH_DWM9; s.tex = 1; s.compose = 1; s.tol = 3; s.linear = true;
            s.fmt = s.src_fmt = e.bgra ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
            s.src_clear[0] = 0.1f; s.src_clear[1] = 0.2f; s.src_clear[2] = 0.3f; s.src_clear[3] = 1.0f;
            tri(s.src_verts, a9, CRGB);
            if (e.pre8) {
                std::vector<float> v8; tri(v8, b8, CRGB);
                s.src_verts.insert(s.src_verts.end(), v8.begin(), v8.end());   // vertices 3..5: pass 8 (the compose pass draws 0..2)
                s.pre8 = true; s.lists = 2; s.split_exec = e.split;
            }
            if (e.sc) { s.scis[0] = 0; s.scis[1] = 16; s.scis[2] = 30; s.scis[3] = 74; }
            for (int i = 0; i < 6; i++) {
                const float u = (qp[i][0] + 1.0f) * 0.5f, v = (1.0f - qp[i][1]) * 0.5f;
                s.verts.push_back(qp[i][0]); s.verts.push_back(qp[i][1]); s.verts.push_back(0.5f); s.verts.push_back(1.0f);
                s.verts.push_back(u); s.verts.push_back(v); s.verts.push_back(0.0f); s.verts.push_back(0.0f);
                s.verts.push_back(u); s.verts.push_back(v); s.verts.push_back(1.0f / 512.0f); s.verts.push_back(1.0f / 512.0f);
            }
            s.cbraw = true;
            for (int k = 0; k < 64; k++) { float f; uint32_t w = cbw[k]; if (k >= 12 && k < 40 && (k & 3) == 0) { float t = tap[(k - 12) / 4][0]; memcpy(&w, &t, 4); }
                                             if (k >= 12 && k < 40 && (k & 3) == 2) { float t = tap[(k - 12) / 4][1]; memcpy(&w, &t, 4); }
                                             memcpy(&f, &w, 4); s.cbs.push_back(f); }
            s.draws.push_back({ 6, 0, 0, false, 0 });
            g_scenes.push_back(s);
        }
    }

    // P9HANG.md round 6: bisection of the pass-9 program pair. Every scene below has p9_dwm's pass setup (A and B 512x512 BGRA8 compressed, list 0 = A + dwm's pass 8 into B, list 1 = the
    // Load pass on B with scissor 0,16-30,74, own ExecuteCommandLists each) and changes ONE program element against p9_dwm (hangs) towards p9_kx8 (no hang, zero picture):
    //   p9_bx_kx8  p9_kx8's whole pair (tx_vs + kx8_ps, its layout, vertices and taps): does the pair alone decide the hang in dwm's setup?
    //   p9_bx_vk   kx8's vertex side (POSITION f4 / COLOR f4 / TEXCOORD0 f2 layout, 10 fetched components; kv_vs) feeding dwm's PS the same varying values; dwm's words
    //   p9_bx_pk   dwm's VS + kx8's PS body on dwm's interface (kxd_ps: uv = TEXCOORD1.xy, step = TEXCOORD2.zw, 8 loads, 4 varying components); kx8's taps
    //   p9_bx_nv   dwm's pair, the PS without its TEXCOORD1 read (4 varying components, the VS exports 4 instead of 6; 9 loads)
    //   p9_bx_nc   dwm's pair, the PS without the cb[0] load (scale literals 2 / 1.0000001: 8 loads, 6 varying components)
    // Draw parameters (6 vertices, triangle list, not indexed, 1 instance), interpolation (perspective), stride (48) are the same in p9_dwm and p9_kx8: no scene for them.
    {
        static const float qp[6][2] = { { -1.0f, -1.0f }, { 1.0f, -1.0f }, { 1.0f, 1.0f }, { -1.0f, -1.0f }, { 1.0f, 1.0f }, { -1.0f, 1.0f } };
        static const float a9[3][3] = { { -0.94f, 1.0f, 0.5f }, { 1.0f, 1.0f, 0.5f }, { -0.94f, -1.0f, 0.5f } };
        static const float b8[3][3] = { { -1.0f, 1.0f, 0.5f }, { 0.6f, 1.0f, 0.5f }, { -1.0f, -0.8f, 0.5f } };
        static const uint32_t cbw[12] = { 8u, 0x40000000u, 0x3f800000u, 0u, 0xe474c927u, 0xcau, 0xe474d285u, 0xcau, 0x3f29ef85u, 0u, 0x3dc52a77u, 0u };   // p9_dwm's logged words
        static const float tap[7][2] = { { 2.49f, 0.085f }, { 4.48f, 0.072f }, { 6.47f, 0.058f }, { 8.46f, 0.044f }, { 10.45f, 0.031f }, { 12.44f, 0.020f }, { 14.43f, 0.012f } };
        static const uint32_t w0 = 8u;
        float t0x; memcpy(&t0x, &w0, 4);
        const float ktaps[8][4] = { { t0x, 2.0f, 1.0f, 0.0f }, { 0.0f, 0.0f, 0.0f, 0.0f }, { 0.663811f, 0.0f, 0.0962724f, 0.0f }, { 2.5f, 0.0f, 0.06f, 0.0f },   // p9_kx8's taps
                                    { 4.5f, 0.0f, 0.04f, 0.0f }, { 6.5f, 0.0f, 0.02f, 0.0f }, { 8.5f, 0.0f, 0.01f, 0.0f }, { 10.5f, 0.0f, 0.005f, 0.0f } };
        // vf: 0 = dwm's vertex (pos, in1 = (u, v, 0, 0), in2 = (u, v, 1/512, 1/512)); 1 = kx8's (pos, col = (1, 1, 1/512, 0), uv); 2 = kx8's form with col.w = 1/512 (dwm's step values)
        struct { const char *n; Shaders sh; int vf; bool ktap; } bv[] = { { "p9_bx_kx8", SH_KX8, 1, true }, { "p9_bx_vk", SH_BXVK, 2, false }, { "p9_bx_pk", SH_BXPK, 0, true },
                                                                       { "p9_bx_nv", SH_BXNV, 0, false }, { "p9_bx_nc", SH_BXNC, 0, false } };
        for (auto &e : bv) {
            Scene s = base(e.n, 512, 512);
            s.sh = e.sh; s.tex = 1; s.compose = 1; s.tol = 3; s.linear = true;
            s.fmt = s.src_fmt = DXGI_FORMAT_B8G8R8A8_UNORM;
            s.src_clear[0] = 0.1f; s.src_clear[1] = 0.2f; s.src_clear[2] = 0.3f; s.src_clear[3] = 1.0f;
            tri(s.src_verts, a9, CRGB);
            std::vector<float> v8; tri(v8, b8, CRGB);
            s.src_verts.insert(s.src_verts.end(), v8.begin(), v8.end());
            s.pre8 = true; s.lists = 2; s.split_exec = true;
            s.scis[0] = 0; s.scis[1] = 16; s.scis[2] = 30; s.scis[3] = 74;
            for (int i = 0; i < 6; i++) {
                const float u = (qp[i][0] + 1.0f) * 0.5f, v = (1.0f - qp[i][1]) * 0.5f;
                s.verts.push_back(qp[i][0]); s.verts.push_back(qp[i][1]); s.verts.push_back(0.5f); s.verts.push_back(1.0f);
                if (e.vf == 0) {
                    s.verts.push_back(u); s.verts.push_back(v); s.verts.push_back(0.0f); s.verts.push_back(0.0f);
                    s.verts.push_back(u); s.verts.push_back(v); s.verts.push_back(1.0f / 512.0f); s.verts.push_back(1.0f / 512.0f);
                } else {
                    s.verts.push_back(1.0f); s.verts.push_back(1.0f); s.verts.push_back(1.0f / 512.0f); s.verts.push_back(e.vf == 2 ? 1.0f / 512.0f : 0.0f);
                    s.verts.push_back(u); s.verts.push_back(v); s.verts.push_back(0.0f); s.verts.push_back(0.0f);
                }
            }
            s.cbraw = true;
            if (e.ktap) { for (auto &t : ktaps) for (int k = 0; k < 4; k++) s.cbs.push_back(t[k]); }
            else
                for (int k = 0; k < 64; k++) {
                    uint32_t w = k < 12 ? cbw[k] : 0u; float f;
                    if (k >= 12 && k < 40 && (k & 3) == 0) memcpy(&w, &tap[(k - 12) / 4][0], 4);
                    if (k >= 12 && k < 40 && (k & 3) == 2) memcpy(&w, &tap[(k - 12) / 4][1], 4);
                    memcpy(&f, &w, 4); s.cbs.push_back(f);
                }
            s.draws.push_back({ 6, 0, 0, false, 0 });
            g_scenes.push_back(s);
        }
    }

    // P9HANG.md round 7: the endpoints, every single bit and every complement (all-ones minus one bit) of the setup ladder
    {
        static const char *const mix[] = { "p9_mix@00", "p9_mix@7f", "p9_mix@01", "p9_mix@02", "p9_mix@04", "p9_mix@08", "p9_mix@10", "p9_mix@20", "p9_mix@40",
                                           "p9_mix@7e", "p9_mix@7d", "p9_mix@7b", "p9_mix@77", "p9_mix@6f", "p9_mix@5f", "p9_mix@3f",
                                           "p9_mix@100", "p9_mix@101", "p9_mix@17c", "p9_mix@600", "p9_mix@700", "p9_mix@801", "p9_mix@901", "p9_mix@a01", "p9_mix@b00" };
        for (const char *n : mix) { unsigned m = 0; p9_mix_mask(n, &m); g_scenes.push_back(p9_mix(n, m)); }
    }

    // (k) D.24: DWM's composition passes (101 DisplayMode 3: 53 of 63 device removals were passes with more shader pairs than generator v1 took, or a pass class it had no pack for).
    //   pairs12: one pass, 60 small triangles, 12 shader pairs (6 shader sets x no blend / alpha blend; draw d uses pair d % 12): the pipeline changes at every draw, one launch group each
    //   mixtex: textured and untextured programs in one pass, the first draw's program does not sample
    //   dwm_quads: a BGRA8 back buffer, list 0 clears and draws the textured background, list 1 (a Load pass: no clear) composes 16 indexed quads with 6 pipelines (premultiplied / alpha / add /
    //     none, sampling and not sampling): the textured Load class of D.24
    //   upload_rt: t0 is a 48x48 BGRA8 render-target texture (compressed) filled by CopyTextureRegion and sampled (101: "upload: a linear texture of a sampled format ... layout 1")
    //   zero_draws: draws with a zero vertex count, a zero index count and zero instances between two real ones (a D3D12 no-op; generator v1 refused the list)
    {
        Scene s = base("pairs12", 64, 64);
        s.sh = SH_TX; s.tex = 2; s.tol = 3;
        for (int k = 0; k < 12; k++) s.pv.push_back({ k % PV_N, k < PV_N ? BL_NONE : BL_ALPHA });
        for (int d = 0; d < 60; d++) {
            const float x0 = -0.95f + 0.19f * (float)(d % 10), y0 = -0.95f + 0.32f * (float)(d / 10);
            const float P[3][3] = { { x0, y0, 0.5f }, { x0 + 0.17f, y0, 0.5f }, { x0 + 0.085f, y0 + 0.28f, 0.5f } };
            const float a = 0.35f + 0.1f * (float)(d % 5);
            const float C[3][4] = { { 1.0f, 0.2f, 0.1f, a }, { 0.1f, 1.0f, 0.3f, a }, { 0.2f, 0.3f, 1.0f, a } };
            tri(s.verts, P, C);
            const size_t vi = s.verts.size() - 36;
            s.verts[vi + 8] = 0.0f; s.verts[vi + 9] = 0.0f; s.verts[vi + 20] = 1.0f; s.verts[vi + 21] = 0.0f; s.verts[vi + 32] = 0.5f; s.verts[vi + 33] = 1.0f;   // uv per corner
            Draw dr = { 3, (UINT)(3 * d), 0, false, 0 };
            dr.pso = d % 12;
            s.draws.push_back(dr);
        }
        g_scenes.push_back(s);
    }
    {
        Scene s = base("mixtex", 64, 64);
        s.sh = SH_TX; s.tex = 2; s.tol = 3;
        s.pv = { { PV_VC, BL_NONE }, { PV_TX, BL_NONE }, { PV_UV, BL_NONE } };
        static const float M[4][3][3] = { { { -0.95f, -0.9f, 0.5f }, { -0.5f, -0.9f, 0.5f }, { -0.72f, 0.8f, 0.5f } }, { { -0.45f, -0.9f, 0.5f }, { 0.0f, -0.9f, 0.5f }, { -0.22f, 0.8f, 0.5f } },
                                          { { 0.05f, -0.9f, 0.5f }, { 0.5f, -0.9f, 0.5f }, { 0.28f, 0.8f, 0.5f } }, { { 0.55f, -0.9f, 0.5f }, { 0.95f, -0.9f, 0.5f }, { 0.75f, 0.8f, 0.5f } } };
        static const int mp[4] = { 0, 1, 2, 1 };
        for (int d = 0; d < 4; d++) {
            tri(s.verts, M[d], CRGB);
            const size_t vi = s.verts.size() - 36;
            s.verts[vi + 8] = 0.0f; s.verts[vi + 9] = 1.0f; s.verts[vi + 20] = 1.0f; s.verts[vi + 21] = 1.0f; s.verts[vi + 32] = 0.5f; s.verts[vi + 33] = 0.0f;
            Draw dr = { 3, (UINT)(3 * d), 0, false, 0 };
            dr.pso = mp[d];
            s.draws.push_back(dr);
        }
        g_scenes.push_back(s);
    }
    {
        Scene s = base("dwm_quads", 128, 128);
        s.sh = SH_TX; s.tex = 8; s.tol = 3; s.lists = 2; s.split = 1; s.fmt = DXGI_FORMAT_B8G8R8A8_UNORM;
        s.clear[0] = 0.05f; s.clear[1] = 0.1f; s.clear[2] = 0.2f; s.clear[3] = 1.0f;
        s.pv = { { PV_TX, BL_NONE }, { PV_DWK, BL_PREMUL }, { PV_TX, BL_ALPHA }, { PV_UV, BL_ADD }, { PV_TXA, BL_NONE }, { PV_VC, BL_PREMUL } };
        auto quad = [&](float x0, float y0, float x1, float y1, float a) {
            const float q[4][2] = { { x0, y0 }, { x1, y0 }, { x0, y1 }, { x1, y1 } }, uv[4][2] = { { 0, 1 }, { 1, 1 }, { 0, 0 }, { 1, 0 } };
            for (int i = 0; i < 4; i++) {
                s.verts.push_back(q[i][0]); s.verts.push_back(q[i][1]); s.verts.push_back(0.5f); s.verts.push_back(1.0f);
                s.verts.push_back(0.9f * a); s.verts.push_back(0.7f * a); s.verts.push_back(0.5f * a); s.verts.push_back(a);
                s.verts.push_back(uv[i][0]); s.verts.push_back(uv[i][1]); s.verts.push_back(0.0f); s.verts.push_back(0.0f);
            }
        };
        s.idx = { 0, 1, 2, 2, 1, 3 };
        quad(-0.9f, -0.9f, 0.9f, 0.9f, 1.0f);                               // list 0: the background
        Draw bg = { 6, 0, 0, true, 0 };
        s.draws.push_back(bg);
        for (int q = 0; q < 16; q++) {                                      // list 1 (Load pass): 16 windows, 6 pipelines
            const float x0 = -0.85f + 0.42f * (float)(q % 4), y0 = -0.85f + 0.42f * (float)(q / 4);
            quad(x0, y0, x0 + 0.36f, y0 + 0.30f, 0.5f + 0.03f * (float)q);
            Draw dr = { 6, 0, 4 * (q + 1), true, 0 };
            dr.pso = 1 + q % 5;
            s.draws.push_back(dr);
        }
        g_scenes.push_back(s);
    }
    // (k2) D3D11-PATH D.27: buffers bound in place.  big_cb: pscbv with its 256-byte CBV 0x27000 bytes into a 0x27100-byte (160 000 bytes) buffer; big_vb_load: DWM's pass of 104, a Load pass
    // (list 1, no clear) of two textured quads whose vertex buffer view is 0x27100 bytes (the generator refused: "buffer vertex at +0x4d00 (0x27100 bytes) leaves its pool of 0x20000 bytes");
    // big_vb: the same vertex buffer on a plain clear pass with vertex colours
    {
        Scene s = base("big_cb", 64, 64);
        s.sh = SH_PC; s.cboff = 0x27000;
        tri(s.verts, P0, CWHITE);
        s.cbs = { 0.25f, 1.0f, 0.5f, 1.0f };
        s.draws.push_back({ 3, 0, 0, false, 0 });
        g_scenes.push_back(s);
    }
    {
        Scene s = base("big_vb", 64, 64);
        s.vbsize = 0x27100;
        tri(s.verts, P0, CRGB);
        s.draws.push_back({ 3, 0, 0, false, 0 });
        g_scenes.push_back(s);
    }
    {
        Scene s = base("big_vb_load", 64, 64);
        s.sh = SH_TX; s.tex = 8; s.tol = 3; s.lists = 2; s.split = 1; s.fmt = DXGI_FORMAT_B8G8R8A8_UNORM; s.vbsize = 0x27100;
        s.clear[0] = 0.05f; s.clear[1] = 0.1f; s.clear[2] = 0.2f; s.clear[3] = 1.0f;
        s.pv = { { PV_VC, BL_NONE }, { PV_TX, BL_PREMUL } };
        auto quad = [&](float x0, float y0, float x1, float y1, float a) {
            const float q[4][2] = { { x0, y0 }, { x1, y0 }, { x0, y1 }, { x1, y1 } }, uv[4][2] = { { 0, 1 }, { 1, 1 }, { 0, 0 }, { 1, 0 } };
            for (int i = 0; i < 4; i++) {
                s.verts.push_back(q[i][0]); s.verts.push_back(q[i][1]); s.verts.push_back(0.5f); s.verts.push_back(1.0f);
                s.verts.push_back(0.9f * a); s.verts.push_back(0.7f * a); s.verts.push_back(0.5f * a); s.verts.push_back(a);
                s.verts.push_back(uv[i][0]); s.verts.push_back(uv[i][1]); s.verts.push_back(0.0f); s.verts.push_back(0.0f);
            }
        };
        s.idx = { 0, 1, 2, 2, 1, 3 };
        quad(-0.9f, -0.9f, 0.9f, 0.9f, 1.0f);                               // list 0: the background (vertex colours)
        s.draws.push_back({ 6, 0, 0, true, 0 });
        quad(-0.7f, -0.7f, 0.1f, 0.3f, 0.8f);                               // list 1 (Load pass): two textured windows, premultiplied
        quad(-0.2f, -0.3f, 0.7f, 0.7f, 0.6f);
        for (int q = 0; q < 2; q++) {
            Draw dr = { 6, 0, 4 * (q + 1), true, 0 };
            dr.pso = 1;
            s.draws.push_back(dr);
        }
        g_scenes.push_back(s);
    }
    {
        Scene s = base("upload_rt", 64, 64);
        s.sh = SH_TX; s.tex = 48; s.texfmt = DXGI_FORMAT_B8G8R8A8_UNORM; s.rttex = true; s.tol = 3;   // 48x48 BGRA8 like DWM's surfaces (the CPU encoder writes whole 16x16 tiles)
        static const float qp[6][2] = { { -0.75f, -0.75f }, { 0.75f, -0.75f }, { 0.75f, 0.75f }, { -0.75f, -0.75f }, { 0.75f, 0.75f }, { -0.75f, 0.75f } };
        for (int i = 0; i < 6; i++) {
            s.verts.push_back(qp[i][0]); s.verts.push_back(qp[i][1]); s.verts.push_back(0.5f); s.verts.push_back(1.0f);
            for (int k = 0; k < 4; k++) s.verts.push_back(1.0f);
            s.verts.push_back((qp[i][0] + 0.75f) / 1.5f); s.verts.push_back((0.75f - qp[i][1]) / 1.5f); s.verts.push_back(0.0f); s.verts.push_back(0.0f);
        }
        s.draws.push_back({ 6, 0, 0, false, 0 });
        g_scenes.push_back(s);
    }
    // D3D11-PATH D.29 (107: DWM's 3 removals in DisplayMode 3 were uploads into a 2048x8 BGRA8 render-target texture): upload_rt_2048x8 / _64x4 / _8x8: a render-target texture with a side under
    // 16 px (stored plain twiddled, as Metal stores it) filled by CopyTextureRegion with the gradient and sampled (linear, full uv range) on a 64x64 quad; WARP is the reference
    for (int k = 1001; k <= 1003; k++) {
        Scene s = base(k == 1001 ? "upload_rt_2048x8" : k == 1002 ? "upload_rt_64x4" : "upload_rt_8x8", 64, 64);
        s.sh = SH_TX; s.tex = k; s.texfmt = DXGI_FORMAT_B8G8R8A8_UNORM; s.rttex = true; s.linear = true; s.tol = 10;
        static const float qp[6][2] = { { -0.75f, -0.75f }, { 0.75f, -0.75f }, { 0.75f, 0.75f }, { -0.75f, -0.75f }, { 0.75f, 0.75f }, { -0.75f, 0.75f } };
        for (int i = 0; i < 6; i++) {
            s.verts.push_back(qp[i][0]); s.verts.push_back(qp[i][1]); s.verts.push_back(0.5f); s.verts.push_back(1.0f);
            for (int c = 0; c < 4; c++) s.verts.push_back(1.0f);
            s.verts.push_back((qp[i][0] + 0.75f) / 1.5f); s.verts.push_back((0.75f - qp[i][1]) / 1.5f); s.verts.push_back(0.0f); s.verts.push_back(0.0f);
        }
        s.draws.push_back({ 6, 0, 0, false, 0 });
        g_scenes.push_back(s);
    }
    {
        Scene s = base("zero_draws", 64, 64);
        s.idx = { 0, 1, 2, 3, 4, 5 };
        tri(s.verts, P0, CRGB);
        static const float PZ[3][3] = { { 0.1f, -0.9f, 0.5f }, { 0.9f, -0.9f, 0.5f }, { 0.5f, -0.1f, 0.5f } };
        tri(s.verts, PZ, CWHITE);
        s.draws.push_back({ 0, 0, 0, false, 0 });                          // zero vertices
        s.draws.push_back({ 3, 0, 0, false, 0 });
        Draw z = { 3, 3, 0, false, 0 };
        z.inst = 0;                                                         // zero instances
        s.draws.push_back(z);
        s.draws.push_back({ 0, 0, 0, true, 0 });                           // zero indices
        s.draws.push_back({ 3, 3, 0, true, 0 });
        g_scenes.push_back(s);
    }
    // (l) D.25: per-draw texture / sampler tables in one pass (DWM: about 25 % of its pipelines index textures by register through descriptor tables).  Every draw sets an SRV table of t0..t3 at heap
    //   descriptor tb and a sampler table of s0..s3 at sb.
    //   bind_mix: one pass mixes draws of t0 only (template path), t0 + t1 (general path) and t3 / s2 (template path naming another register), and the same pipelines again on other tables
    //   bind_smp: the same views, the samplers change between draws (point / linear on an 8x8 checker magnified), template and general path
    //   dwm_mask: DWM-like composition: a BGRA8 back buffer, list 0 clears and draws the background, list 1 (Load) composes quads of content t0 x mask t1 (premultiplied) and plain textured quads,
    //     the content texture and the samplers change between the quads
    {
        auto quad6 = [](Scene &q, float x0, float y0, float x1, float y1, float a) {      // two triangles, uv (0,1)..(1,0), colour (1,1,1,a)
            const float P[6][2] = { { x0, y0 }, { x1, y0 }, { x0, y1 }, { x0, y1 }, { x1, y0 }, { x1, y1 } }, U[6][2] = { { 0, 1 }, { 1, 1 }, { 0, 0 }, { 0, 0 }, { 1, 1 }, { 1, 0 } };
            for (int i = 0; i < 6; i++) {
                q.verts.push_back(P[i][0]); q.verts.push_back(P[i][1]); q.verts.push_back(0.5f); q.verts.push_back(1.0f);
                for (int k = 0; k < 3; k++) q.verts.push_back(1.0f);
                q.verts.push_back(a);
                q.verts.push_back(U[i][0]); q.verts.push_back(U[i][1]); q.verts.push_back(0.0f); q.verts.push_back(0.0f);
            }
        };
        {
            Scene s = base("bind_mix", 64, 64);
            s.sh = SH_TX; s.tex = 2; s.tol = 8;
            s.btex = { 2, 8, 9, 4, 2, 8, 9, 4 };
            s.bsmp = { 0, 1, 0, 1, 0, 1, 0, 1 };
            s.pv = { { PV_TX, BL_NONE }, { PV_TX2, BL_NONE }, { PV_T3, BL_NONE } };
            static const int mp[6] = { 0, 1, 2, 1, 2, 0 }, tbs[6] = { 0, 0, 0, 1, 1, 2 }, sbs[6] = { 0, 0, 0, 1, 1, 1 };
            for (int d = 0; d < 6; d++) {
                const float x0 = -0.95f + 0.32f * (float)d;
                quad6(s, x0, -0.9f, x0 + 0.28f, 0.9f, 1.0f);
                Draw dr = { 6, (UINT)(6 * d), 0, false, 0 };
                dr.pso = mp[d]; dr.tb = tbs[d]; dr.sb = sbs[d];
                s.draws.push_back(dr);
            }
            g_scenes.push_back(s);
        }
        {
            Scene s = base("bind_smp", 64, 64);
            s.sh = SH_TX; s.tex = 2; s.tol = 8;
            s.btex = { 8, 4, 8, 4 };
            s.bsmp = { 0, 1, 0, 1, 0 };
            s.pv = { { PV_TX, BL_NONE }, { PV_TX2, BL_NONE } };
            static const int mp[4] = { 0, 0, 1, 1 };
            for (int d = 0; d < 4; d++) {
                const float x0 = d & 1 ? 0.02f : -0.98f, y0 = d & 2 ? 0.02f : -0.98f;
                quad6(s, x0, y0, x0 + 0.96f, y0 + 0.96f, 1.0f);
                Draw dr = { 6, (UINT)(6 * d), 0, false, 0 };
                dr.pso = mp[d]; dr.tb = 0; dr.sb = d & 1;
                s.draws.push_back(dr);
            }
            g_scenes.push_back(s);
        }
        {
            Scene s = base("dwm_mask", 128, 128);
            s.sh = SH_TX; s.tex = 2; s.tol = 8; s.lists = 2; s.split = 1; s.fmt = DXGI_FORMAT_B8G8R8A8_UNORM;
            s.clear[0] = 0.05f; s.clear[1] = 0.1f; s.clear[2] = 0.2f; s.clear[3] = 1.0f;
            s.btex = { 8, 4, 2, 4, 9, 4, 3, 4 };             // content / mask pairs at 0, 2, 4 (the mask is the 4x4 test image); 6 = a solid green content
            s.bsmp = { 1, 0, 0, 1, 1, 0, 0, 1 };
            s.pv = { { PV_TX, BL_NONE }, { PV_MASK, BL_PREMUL }, { PV_TX, BL_ALPHA } };
            quad6(s, -0.9f, -0.9f, 0.9f, 0.9f, 1.0f);                 // list 0: the background (t0 = the checker)
            Draw bg = { 6, 0, 0, false, 0 };
            bg.tb = 0; bg.sb = 0;
            s.draws.push_back(bg);
            for (int q = 0; q < 9; q++) {                               // list 1 (Load pass): 9 windows
                const float x0 = -0.85f + 0.57f * (float)(q % 3), y0 = -0.85f + 0.57f * (float)(q / 3);
                quad6(s, x0, y0, x0 + 0.5f, y0 + 0.45f, 0.6f + 0.04f * (float)q);
                Draw dr = { 6, (UINT)(6 * (q + 1)), 0, false, 0 };
                dr.pso = q % 3 == 2 ? 2 : 1;
                dr.tb = 2 * (q % 3); dr.sb = q & 1 ? 2 : (q & 2 ? 4 : 0);       // tables inside the heaps: tb + 4 <= 8, sb + 4 <= 8
                s.draws.push_back(dr);
            }
            g_scenes.push_back(s);
        }
    }
    // (j) DISPLAY.md 12.9 (LinearRT): scenes of the list above again with every render target LINEAR (the layout the DCP scans: DWM's primaries with LinearRT 1).  The same pictures as the
    // originals (WARP makes its own reference of each), so a linear target that the GPU stores or loads wrong shows as a mismatch.  linrt_panel: the panel's 3456x2234 BGRA8 (pitch 13824).
    {
        static const char *const lin[][2] = {
            { "vbcolor", "linrt_vbcolor" }, { "size256", "linrt_size256" }, { "size1920x1080", "linrt_size1920x1080" }, { "load1", "linrt_load1" }, { "load2", "linrt_load2" },
            { "blend", "linrt_blend" }, { "blend_premul", "linrt_blend_premul" }, { "fmt_bgrx", "linrt_fmt_bgrx" }, { "fmt_bgra_srgb", "linrt_fmt_bgra_srgb" }, { "fmt_fp16", "linrt_fmt_fp16" },
            { "fmt_rgb10a2", "linrt_fmt_rgb10a2" }, { "indexed", "linrt_indexed" }, { "texa", "linrt_texa" }, { "dwm_compose_premul", "linrt_dwm_compose_premul" },
            { "dwm_compose_alpha", "linrt_dwm_compose_alpha" }, { "dwm_compose_128", "linrt_dwm_compose_128" } };
        const size_t n0 = g_scenes.size();
        for (auto &e : lin)
            for (size_t i = 0; i < n0; i++)
                if (!strcmp(g_scenes[i].name, e[0])) { Scene s = g_scenes[i]; s.name = e[1]; s.linrt = true; g_scenes.push_back(s); break; }
        // (k) INTEGRATION.md 102: draws through ExecuteIndirect (the arguments are read by the CPU when the list is executed), the same pictures as the originals
        static const char *const ind[][2] = { { "vbcolor", "ind_vbcolor" }, { "indexed", "ind_indexed" }, { "indexed_base", "ind_indexed_base" }, { "multidraw", "ind_multidraw" } };
        for (auto &e : ind)
            for (size_t i = 0; i < n0; i++)
                if (!strcmp(g_scenes[i].name, e[0])) { Scene s = g_scenes[i]; s.name = e[1]; s.indirect = 1; g_scenes.push_back(s); break; }
        // DWMHANG.md Q3: DWM's DisplayMode 3 shape at the panel's size (fence 6 of agx-int-110 / 112: a 3D-stage MMU fault, kind 3): a 3456x2234 BGRA8 source sampled in place by a quad
        // blended into the 3456x2234 BGRA8 primary.  _mixed = LinearRT 1 (the primary linear, the source compressed), _c = both compressed, _l = both linear (LinearRT 2); _odd = 1727x1117 (half the
        // panel, odd sides: a blur / thumbnail intermediate), both compressed.  Not in a hardware list until they pass there (render-only repro first: DWMHANG.md hardware steps)
        {
            static const struct { const char *n; int w, h; bool lin, srcc; } dh[] = {
                { "dwmh_panel_compose_mixed", 3456, 2234, true, true }, { "dwmh_panel_compose_c", 3456, 2234, false, false },
                { "dwmh_panel_compose_l", 3456, 2234, true, false }, { "dwmh_compose_odd", 1727, 1117, false, false } };
            for (size_t i = 0; i < n0; i++)
                if (!strcmp(g_scenes[i].name, "dwm_compose_premul"))
                    for (auto &e : dh) {
                        Scene c = g_scenes[i];
                        c.name = e.n; c.w = e.w; c.h = e.h; c.linrt = e.lin; c.src_compressed = e.srcc;
                        c.src_fmt = DXGI_FORMAT_B8G8R8A8_UNORM;
                        g_scenes.push_back(c);
                    }
        }
        // F6FIX.md Q3: agx-int-118 DisplayMode 3 fence 6 (dwm's list 0, passes 2 and 3): a 3456x2234 BGRA8 surface holds the layout VA and is drawn first (pass 0); a 448x320 BGRA8 intermediate
        // is drawn (pass A); the 256x320 BGRA8 target samples it with ONE indexed draw (6 indices from index 90, u16), blended ONE + ONE (pso 33's key: blend src 2 dst 2).  Every target compressed
        // (the 118 records: layout 1, linrt 0).  On b154dd5c the passes' pools lay inside the 3456x2234 surface (POOLFIX); f6_blur_chain_l = the same with every target linear (LinearRT 2).
        {
            static const float qp[6][2] = { { -1.0f, -1.0f }, { 1.0f, -1.0f }, { 1.0f, 1.0f }, { -1.0f, -1.0f }, { 1.0f, 1.0f }, { -1.0f, 1.0f } };
            Scene c = base("f6_blur_chain", 256, 320);
            c.sh = SH_TX; c.bl = BL_ADD; c.tex = 1; c.compose = 1; c.tol = 3; c.fmt = DXGI_FORMAT_B8G8R8A8_UNORM; c.linear = false;    // point: u = (x + 0.5) * 1.75 / 448 never lands on a texel edge
            c.src_fmt = DXGI_FORMAT_B8G8R8A8_UNORM; c.src_clear[0] = 0.1f; c.src_clear[1] = 0.2f; c.src_clear[2] = 0.3f; c.src_clear[3] = 1.0f;
            c.src_w = 448; c.src_h = 320; c.hold_w = 3456; c.hold_h = 2234;
            c.clear[0] = 0.05f; c.clear[1] = 0.05f; c.clear[2] = 0.05f; c.clear[3] = 0.0f;
            tri(c.src_verts, P0, CRGB);
            for (int i = 0; i < 6; i++) {
                c.verts.push_back(qp[i][0]); c.verts.push_back(qp[i][1]); c.verts.push_back(0.5f); c.verts.push_back(1.0f);
                for (int k = 0; k < 4; k++) c.verts.push_back(0.5f);
                c.verts.push_back((qp[i][0] + 1.0f) / 2.0f); c.verts.push_back((1.0f - qp[i][1]) / 2.0f); c.verts.push_back(0.0f); c.verts.push_back(0.0f);
            }
            for (int i = 0; i < 90; i++) c.idx.push_back(0);
            for (int i = 0; i < 6; i++) c.idx.push_back((uint32_t)i);
            c.draws.push_back({ 6, 90, 0, true, 0 });
            g_scenes.push_back(c);
            Scene cl = c; cl.name = "f6_blur_chain_l"; cl.linrt = true;
            g_scenes.push_back(cl);
        }
        Scene p = base("linrt_panel", 3456, 2234);
        tri(p.verts, P0, CRGB);
        p.draws.push_back({ 3, 0, 0, false, 0 });
        p.fmt = DXGI_FORMAT_B8G8R8A8_UNORM;
        p.linrt = true;
        g_scenes.push_back(p);
    }
    {   // LINES.md: line list / line strip / triangle strip / triangles + lines in one pass / a vertex input named SV_Position (the agx-int-122 DWM walls).  The lines are axis-aligned
        // through pixel centres of the 64x64 target and run off both edges (every end is clipped: no end-point rule difference between WARP's diamond rule and the AGX one), one colour each.
        auto vtx = [](std::vector<float> &v, float x, float y, const float c[4]) { v.push_back(x); v.push_back(y); v.push_back(0.5f); v.push_back(1.0f); for (int k = 0; k < 4; k++) v.push_back(c[k]); for (int k = 0; k < 4; k++) v.push_back(0.0f); };
        auto ndc = [](int px) { return 1.0f - (2.0f * (float)px + 1.0f) / 64.0f; };      // pixel row / column px (centre) in NDC (y; x = -ndc)
        static const float LC[4][4] = { { 1, 0, 0, 1 }, { 0, 1, 0, 1 }, { 0, 0, 1, 1 }, { 1, 1, 0, 1 } };
        Scene l = base("lines_list", 64, 64);
        for (int i = 0; i < 4; i++) { vtx(l.verts, -1.5f, ndc(8 + 14 * i), LC[i]); vtx(l.verts, 1.5f, ndc(8 + 14 * i), LC[i]); }          // horizontal
        for (int i = 0; i < 4; i++) { vtx(l.verts, -ndc(5 + 15 * i), -1.5f, LC[3 - i]); vtx(l.verts, -ndc(5 + 15 * i), 1.5f, LC[3 - i]); }   // vertical
        { Draw d = { 16, 0, 0, false, 0 }; d.topo = 2; l.draws.push_back(d); }
        g_scenes.push_back(l);
        Scene ls = base("lines_strip", 64, 64);           // a zig-zag whose corners lie outside the target: rows 10, 30, 50
        { const int rows[3] = { 10, 30, 50 }; float x = -1.5f;
          for (int i = 0; i < 3; i++) { vtx(ls.verts, x, ndc(rows[i]), LC[0]); x = -x; vtx(ls.verts, x, ndc(rows[i]), LC[0]); } }
        { Draw d = { 6, 0, 0, false, 0 }; d.topo = 3; ls.draws.push_back(d); }
        g_scenes.push_back(ls);
        Scene ts = base("tri_strip", 64, 64);             // two quads as 4-vertex strips (D3D11 / DWM draws its quads this way), the second indexed (u16)
        { static const float Q[2][4] = { { -0.8f, -0.8f, 0.1f, 0.1f }, { -0.1f, -0.1f, 0.8f, 0.8f } };     // x0, y0, x1, y1
          for (int q = 0; q < 2; q++) { vtx(ts.verts, Q[q][0], Q[q][1], LC[2 * q]); vtx(ts.verts, Q[q][0], Q[q][3], LC[2 * q + 1]); vtx(ts.verts, Q[q][2], Q[q][1], LC[2 * q]); vtx(ts.verts, Q[q][2], Q[q][3], LC[2 * q + 1]); } }
        for (int i = 4; i < 8; i++) ts.idx.push_back((uint32_t)i);
        { Draw d = { 4, 0, 0, false, 0 }; d.topo = 5; ts.draws.push_back(d); }
        { Draw d = { 4, 0, 0, true, 0 }; d.topo = 5; ts.draws.push_back(d); }
        g_scenes.push_back(ts);
        Scene lm = base("lines_mixed", 64, 64);           // a triangle list draw, then line list draws over it, then a triangle strip: three primitive changes in one pass
        tri(lm.verts, P0, CRGB);
        for (int i = 0; i < 2; i++) { vtx(lm.verts, -1.5f, ndc(20 + 20 * i), LC[3]); vtx(lm.verts, 1.5f, ndc(20 + 20 * i), LC[3]); }
        vtx(lm.verts, 0.5f, 0.5f, LC[1]); vtx(lm.verts, 0.5f, 0.9f, LC[1]); vtx(lm.verts, 0.9f, 0.5f, LC[1]); vtx(lm.verts, 0.9f, 0.9f, LC[1]);
        lm.draws.push_back({ 3, 0, 0, false, 0 });
        { Draw d = { 4, 3, 0, false, 0 }; d.topo = 2; lm.draws.push_back(d); }
        { Draw d = { 4, 7, 0, false, 0 }; d.topo = 5; lm.draws.push_back(d); }
        g_scenes.push_back(lm);
        Scene sv = base("vs_svposition_input", 64, 64);   // the vertex-colour triangle through a vertex input named SV_Position
        sv.sh = SH_SVP;
        tri(sv.verts, P0, CRGB);
        sv.draws.push_back({ 3, 0, 0, false, 0 });
        g_scenes.push_back(sv);
    }
}

// csdiv / cstgatom (CAPTURE-G-COMPILER.md section 14): the csadd bindings with other programs: constant division (multiply-high), threadgroup atomics (op12636 + the threadgroup base word).
// csconsttab (section 15): a 16-entry constant table with a dynamic index (the compiler's constant-data buffer) + a 3-entry one (select chain).
// csnest_if4 / csnest_loop2 / csnest_mix (section 18, the hardware gate of the control-flow nest amounts AGX3C_NEST_APPLE): four nested if / else, a loop in a loop with breaks at both levels,
// a loop with an if / else and a break inside an if of the then arm; csadd bindings, a 5 x 256-word buffer (each level / arm its own slot of 256 words), CPU reference cs_nest_ref.
enum CsForm { CS_CONST_UAV, CS_CBV_UAV, CS_CONST_TABLE, CS_PASS2, CS_PASS2_UAVB, CS_PASS2_NOB, CS_DIV, CS_TGATOM, CS_CONSTTAB, CS_NEST_IF4, CS_NEST_LOOP2, CS_NEST_MIX,
                CS_SECPROBE /* SECS0: not in g_cs (the scene gate and the default run do not see it); d3d12scenes.cpp g_sec, run only by name */ };
struct CsScene { const char *name; CsForm form; };
static const CsScene g_cs[] = { { "csadd", CS_CONST_UAV }, { "csaddcbv", CS_CBV_UAV }, { "csaddtbl", CS_CONST_TABLE }, { "cspass2", CS_PASS2 }, { "cspass2uav", CS_PASS2_UAVB }, { "cspass2nb", CS_PASS2_NOB },
                                { "csdiv", CS_DIV }, { "cstgatom", CS_TGATOM }, { "csconsttab", CS_CONSTTAB },
                                { "csnest_if4", CS_NEST_IF4 }, { "csnest_loop2", CS_NEST_LOOP2 }, { "csnest_mix", CS_NEST_MIX } };
static const UINT CS_WORDS = 256, CS_PAD = 16, CS_SENT = 0xdeadbeefu;     // 4 groups of 64 threads; 16 sentinel words behind the buffer's data
static const UINT CS_NEST_WORDS = 1280;                                    // csnest_*: 5 slots of 256 words
static inline bool cs_is_nest(CsForm f) { return f == CS_NEST_IF4 || f == CS_NEST_LOOP2 || f == CS_NEST_MIX; }
static inline UINT cs_buf_words(CsForm f) { return (cs_is_nest(f) ? CS_NEST_WORDS : CS_WORDS) + CS_PAD; }

enum CsTexForm { CST_TEXREAD, CST_IMGWRITE, CST_ARRLD };
struct CsTexScene { const char *name; CsTexForm form; UINT n; };
static const CsTexScene g_cstex[] = { { "cstexread", CST_TEXREAD, 4 }, { "csimgwrite", CST_IMGWRITE, 4 }, { "csimgwrite16", CST_IMGWRITE, 16 }, { "csarrld", CST_ARRLD, 4 } };
static const UINT CST_N = 4, CST_PITCH = 256;                       // 4x4 texels; the copy footprint row pitch (D3D12_TEXTURE_DATA_PITCH_ALIGNMENT)

// csarrld (CAPTURE-G-COMPILER.md sections 15 gate e / 16): a CS Loads (3, 5, L[k]) of a 4-layer 8x8 R32G32B32A32_FLOAT Texture2DArray (texel (x, y, layer) = (x, y, layer, 1)) for ten probe layers
// L = 0, 1, 3, 4, 2047, 2048, 65535, 70000, 0x7fffffff, 0xffffffff (a raw buffer t1); D3D12 returns 0 outside 0..3.  The CPU check is the verdict.  The M5 run needs the compiler's
// AGX3C_ARRAY_CLAMP=1 (without it the array Load is refused at pipeline creation: the run then fails at CreateComputePipelineState, by design).
static const UINT ARL_N = 8, ARL_LAYERS = 4, ARL_PITCH = 256, ARL_NPROBE = 10;
static const uint32_t g_arl_probe[ARL_NPROBE] = { 0, 1, 3, 4, 2047, 2048, 65535, 70000, 0x7fffffffu, 0xffffffffu };

// INTEGRATION.md 102 (D3D11-PATH D.23): the D3D12 DDIs that were fatal stubs, CPU verdict (WARP and the adapter alike; the scene gate checks the CPU-made ones in the fake memory too).
//   dd_uavclr_uint   ClearUnorderedAccessViewUint of an R32_UINT buffer view (elements 16..47 of 64) = 0x12345678, the rest keeps the sentinel
//   dd_uavclr_float  ClearUnorderedAccessViewFloat of an R8G8B8A8_UNORM buffer view (elements 8..23 of 32) = (1, 0, 0.2, 0.6) -> 0x99'33'00'ff
//   dd_uavclr_tex    an 8x8 R8G8B8A8_UNORM UAV texture: Float clear (1, 0, 0, 1) of all, then (0, 1, 0, 1) of the rectangle (2, 2)-(6, 5)
//   dd_wbi           WriteBufferImmediate of three words (1, 5, 9) after a copy that filled the buffer with the sentinel
//   dd_atomic        AtomicCopyBufferUINT of word 0 of an upload buffer (0xabcd0123) into word 3
//   dd_resolve       ResolveSubresource of a one-sample 16x16 render target cleared to (0, 0, 1, 1) into a plain texture (= a copy)
//   dd_indirect_cs   csadd with ExecuteIndirect of a DISPATCH signature (arguments (4, 1, 1) in an upload buffer)
//   dd_bundle_cs     csadd recorded in a bundle (pipeline, root signature, constants, root UAV, Dispatch) and run with ExecuteBundle
enum DdForm { DD_UAVCLR_UINT, DD_UAVCLR_FLOAT, DD_UAVCLR_TEX, DD_WBI, DD_ATOMIC, DD_RESOLVE, DD_INDIRECT_CS, DD_BUNDLE_CS };
struct DdScene { const char *name; DdForm form; };
static const DdScene g_dd[] = { { "dd_uavclr_uint", DD_UAVCLR_UINT }, { "dd_uavclr_float", DD_UAVCLR_FLOAT }, { "dd_uavclr_tex", DD_UAVCLR_TEX }, { "dd_wbi", DD_WBI },
                                { "dd_atomic", DD_ATOMIC }, { "dd_resolve", DD_RESOLVE }, { "dd_indirect_cs", DD_INDIRECT_CS }, { "dd_bundle_cs", DD_BUNDLE_CS } };
static const UINT DD_WORDS = 64, DD_SENT = 0xdeadbeefu;
// the expected word i of the readback (buffer forms) / texel (x, y) as RGBA8 (texture forms, 8x8)
static inline uint32_t dd_want(DdForm f, UINT i)
{
    switch (f) {
    case DD_UAVCLR_UINT: return i >= 16 && i < 48 ? 0x12345678u : DD_SENT;
    case DD_UAVCLR_FLOAT: return i >= 8 && i < 24 ? 0x993300ffu : DD_SENT;
    case DD_WBI: return i == 1 ? 0x11111111u : i == 5 ? 0x55555555u : i == 9 ? 0x99999999u : DD_SENT;
    case DD_ATOMIC: return i == 3 || i == 0 ? 0xabcd0123u : DD_SENT;    // word 0 is the source word the sentinel copy also brought
    case DD_UAVCLR_TEX: { const UINT x = i % 8, y = i / 8; return (x >= 2 && x < 6 && y >= 2 && y < 5) ? 0xff00ff00u : 0xff0000ffu; }
    case DD_RESOLVE: return 0xffff0000u;
    default: return i < 256 ? i * 3 + 0x1000 : DD_SENT;    // the csadd forms (256 words)
    }
}
static inline UINT dd_tex_w(DdForm f) { return f == DD_RESOLVE ? 16 : 8; }   // dd_resolve: 16x16 (an 8x8 compressed target's pre-fill does not decode, D3D11-PATH D.23)
static inline UINT dd_words(DdForm f) { return f == DD_INDIRECT_CS || f == DD_BUNDLE_CS ? 256 + 16 : (f == DD_UAVCLR_TEX || f == DD_RESOLVE) ? dd_tex_w(f) * dd_tex_w(f) : DD_WORDS; }

// DWMCOPY.md (agx-int-127 DisplayMode 3: CopyTextureRegion of BGRA8 into a COMPRESSED destination was refused): texture copies with NON-ZERO offsets at DWM sizes into linear, small (plain
// twiddled, under 16 px) and compressed destinations, CPU verdict (WARP and the adapter alike).  B8G8R8A8_UNORM everywhere (DWM's format 87).  The source holds cp_texel(x, y); the destination
// is first made cp_bg everywhere (a render target by ClearRenderTargetView, a plain texture by a copy from an upload buffer), then the copy of the source box [bx0, bx1) x [by0, by1) lands at
// (dx, dy); the whole destination is read back.  src: CPS_TEX = a plain texture filled from an upload footprint, CPS_RT = a render target filled the same way (the compressed target
// written by the CPU, D.24), CPS_BUF = the upload footprint itself (CopyTextureRegion footprint -> texture).  dst: CPD_TEX = a plain texture (linear), CPD_RT = a render target (compressed
// from 16 px, plain twiddled below).  whole = CopyResource (same extent, no box, no offset).
enum CpSrc { CPS_TEX, CPS_RT, CPS_BUF };
enum CpDst { CPD_TEX, CPD_RT };
struct CpScene { const char *name; UINT sw, sh, dw, dh; int src, dst; UINT bx0, by0, bx1, by1, dx, dy; bool whole; };
static const CpScene g_cp[] = {
    { "cp_tex_tex_448",        448,  320,  448,  320, CPS_TEX, CPD_TEX,  16,   8,  200,  150,  100,   60, false },
    { "cp_tex_rt_448",         448,  320,  448,  320, CPS_TEX, CPD_RT,   16,   8,  200,  150,  100,   60, false },
    { "cp_tex_rt_256x320",     448,  320,  256,  320, CPS_TEX, CPD_RT,  200,   0,  448,  320,    8,    0, false },
    { "cp_tex_rt_3456x96",    3456,   96, 3456,   96, CPS_TEX, CPD_RT,    0,   0, 1728,   48, 1728,   48, false },
    { "cp_tex_rt_3456x2234",  3456, 2234, 3456, 2234, CPS_TEX, CPD_RT,  100,  50, 1828, 1167, 1728, 1117, false },
    { "cp_tex_rt_small",         8,    8,    8,    8, CPS_TEX, CPD_RT,    0,   0,    4,    4,    3,    2, false },
    { "cp_tex_rt_whole_448",   448,  320,  448,  320, CPS_TEX, CPD_RT,    0,   0,  448,  320,    0,    0, true  },
    { "cp_rt_rt_448",          448,  320,  448,  320, CPS_RT,  CPD_RT,   16,   8,  200,  150,  100,   60, false },
    { "cp_rt_tex_448",         448,  320,  448,  320, CPS_RT,  CPD_TEX,  16,   8,  200,  150,  100,   60, false },
    { "cp_tex_tex_3456x2234", 3456, 2234, 3456, 2234, CPS_TEX, CPD_TEX, 100,  50, 1828, 1167, 1728, 1117, false },
    { "cp_buf_rt_448",         448,  320,  448,  320, CPS_BUF, CPD_RT,   16,   8,  200,  150,  100,   60, false },
    { "cp_buf_tex_3456x96",   3456,   96, 3456,   96, CPS_BUF, CPD_TEX,  32,   8, 1000,   90, 2000,    4, false },
    { "cp_buf_tex_3456x2234", 3456, 2234, 3456, 2234, CPS_BUF, CPD_TEX,   0,   0, 1728, 1117, 1728, 1117, false },   // DWM's dirty-rect upload into its 3456x2234 linear surface
};
static const uint32_t CP_BG = 0xff00ff00u;      // BGRA8 bytes (0, 255, 0, 255) = the clear colour (0, 1, 0, 1)
static inline uint32_t cp_texel(UINT x, UINT y) { return ((x * 7u + y * 3u) & 0xffu) | (((y * 5u + x) & 0xffu) << 8) | (((x ^ y) & 0xffu) << 16) | 0xff000000u; }
static inline UINT cp_pitch(UINT w) { return (w * 4u + 255u) & ~255u; }     // D3D12_TEXTURE_DATA_PITCH_ALIGNMENT
// the expected destination texel (x, y)
static inline uint32_t cp_want(const CpScene &c, UINT x, UINT y)
{
    const UINT w = c.whole ? c.sw : c.bx1 - c.bx0, h = c.whole ? c.sh : c.by1 - c.by0, dx = c.whole ? 0 : c.dx, dy = c.whole ? 0 : c.dy;
    if (x >= dx && x < dx + w && y >= dy && y < dy + h)
        return cp_texel(x - dx + (c.whole ? 0 : c.bx0), y - dy + (c.whole ? 0 : c.by0));
    return CP_BG;
}
