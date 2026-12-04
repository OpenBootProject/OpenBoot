// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* atlasshared: cross-process atlas / mask probe (RIBBON9).  copysizes_ribw.exe = copysizes_ribr.exe (same binary, the name picks the role).
 *   writer = the SHELL explorer: shares a 1024x1024 BGRA atlas and a 704x704 mask (A8 like explorer, or R8 with --mfmt 61) as NT handles, and every frame uploads a 34x34 sprite (UpdateSubresource, unaligned
 *            boxes), draws a 34x34 solid into the atlas RT, draws a 22x22 (every 4th 50x50) mask piece with a scissor into the mask RT, flushes, signals.  The same operations run on WARP; its images are the reference.
 *   reader = the window host: a second process, opens both on the hardware device (OpenSharedResource1), samples (Load 1:1 and, with --bil, bilinear at a quarter texel) the whole atlas and mask into its own
 *            RGBA8 targets and compares with the WARP reference.  After the last frame two "late" passes.
 * Usage: copysizes_ribw.exe [--frames N] [--mfmt 65|61] [--wsamp 0|1] [--bil 0|1] [--late MS] [--sc 0|1] [--selftest] [--verbose]
 * Exit 0 only if everything MATCHes. */
#define main hoverpass_main
#include "hoverpass.c"
#undef main
#include <stdint.h>

static const char g_h3[] =
    "cbuffer C : register(b0) { float4 rect; float4 tgt; float4 col; float4 par; };\n"
    "Texture2D<float4> t0 : register(t0);\n"
    "Texture2D<float4> t1 : register(t1);\n"
    "SamplerState sl : register(s0);\n"
    "struct VO { float4 pos : SV_Position; float2 loc : TEXCOORD0; };\n"
    "float4 ps_ldr(VO i) : SV_Target { float a = t1.Load(int3((int2)(par.zw + i.loc), 0)).r; return float4(a, a, a, 1); }\n"
    "float4 ps_bila(VO i) : SV_Target { return t0.Sample(sl, (i.loc + par.xy) / tgt.xy); }\n"
    "float4 ps_bilm(VO i) : SV_Target { float a = t1.Sample(sl, (i.loc + par.xy) / tgt.xy).a; return float4(a, a, a, 1); }\n"
    "float4 ps_bilr(VO i) : SV_Target { float a = t1.Sample(sl, (i.loc + par.xy) / tgt.xy).r; return float4(a, a, a, 1); }\n"
    "float4 ps_grad(VO i) : SV_Target { float2 p = i.loc + par.xy; return float4(frac(p.x * 0.0123), frac(p.y * 0.0371), frac((p.x + p.y) * 0.0079), 1); }\n"
    "float4 ps_c8(VO i) : SV_Target { float d = length(i.loc - float2(11, 11)); float c = saturate(1.0 - abs(d - 6.0) * 0.4 + par.x * 0.02); c = max(c, saturate(1.5 - length(i.loc - float2(15, 8)) * 0.5)); return float4(c, c, c, c); }\n";

struct opt { int frames, mfmt, wsamp, bil, late, sc, selftest, verbose, pre, clr, ops, copy, inproc, teardown, box, mbox, grad, samedev, wait, sync, heavy, evict, csflush, clrv, tiny; };   /* SHAREDFLUSH T2 --evict 1, T3 --csflush 1, cause 2 --clrv 1 (clear to 0.25/0.5/0.75/1) */   /* RIBBON-SYNC --sync 1 (firstonly) / 2 (all) with --heavy N */
struct ps3 { ID3D11PixelShader *ldr, *bila, *bilm, *bilr, *c8, *grad; };
struct plr { ID3D11Texture2D *tex, *stg; ID3D11RenderTargetView *rtv; };

static uint64_t hv(HANDLE h) { return (uint64_t)(uintptr_t)h; }
static HANDLE hp(uint64_t x) { return (HANDLE)(uintptr_t)x; }
static int waitsem(HANDLE sem, HANDLE proc, DWORD ms)
{
    HANDLE hs[2]; DWORD r;
    hs[0] = sem; hs[1] = proc;
    r = WaitForMultipleObjects(proc ? 2 : 1, hs, FALSE, ms);
    return r == WAIT_OBJECT_0;
}

static int mk3(struct dev *v, struct ps3 *p)
{
    const char *en[6] = { "ps_ldr", "ps_bila", "ps_bilm", "ps_bilr", "ps_c8", "ps_grad" };
    ID3D11PixelShader **o[6];
    int i;

    o[0] = &p->ldr; o[1] = &p->bila; o[2] = &p->bilm; o[3] = &p->bilr; o[4] = &p->c8; o[5] = &p->grad;
    for (i = 0; i < 6; i++) {
        ID3DBlob *b = NULL, *e = NULL;
        if (FAILED(D3DCompile(g_h3, sizeof g_h3 - 1, "atl.hlsl", NULL, NULL, en[i], "ps_5_0", 0, 0, &b, &e)) && FAILED(D3DCompile(g_h3, sizeof g_h3 - 1, "atl.hlsl", NULL, NULL, en[i], "ps_4_0", 0, 0, &b, &e))) return 0;
        if (FAILED(ID3D11Device_CreatePixelShader(v->d, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, o[i]))) return 0;
    }
    return 1;
}

static int mkplr(struct dev *v, struct plr *p, int w, int h)
{
    memset(p, 0, sizeof *p);
    p->tex = mktex(v, w, h, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 1);
    return p->tex && SUCCEEDED(ID3D11Device_CreateRenderTargetView(v->d, (ID3D11Resource *)p->tex, NULL, &p->rtv));
}

/* sample the atlas (mask = 0) or the mask (mask = 1; viewr: the .r channel, else .a) into the plr and read it back; bil: bilinear at a quarter texel */
static unsigned *load_img(struct dev *v, struct plr *p, int mask, int viewr, int bil, int W, int H, const struct ps3 *s)
{
    float col[4] = { 1, 1, 1, 1 }, par[4] = { 0, 0, 0, 0 }, z4[4] = { 0, 0, 0, 0 };
    ID3D11PixelShader *ps;
    ID3D11Texture2D *sp = v->plain, *ss = v->stg; ID3D11RenderTargetView *sr = v->plainrtv;
    unsigned *img;

    if (bil) { par[0] = 0.75f; par[1] = 0.25f; }
    ps = mask ? (bil ? (viewr ? s->bilr : s->bilm) : (viewr ? s->ldr : v->ldmask)) : (bil ? s->bila : v->ldatlas);
    ID3D11DeviceContext_ClearRenderTargetView(v->c, p->rtv, z4);
    bind_rt(v, p->rtv, W, H);
    if (mask && !bil) { par[2] = par[0]; par[3] = par[1]; }
    /* the cbuffer's tgt is the target size, which the bilinear shaders divide by: it is the texture size here (W x H of the source = of the target) */
    draw(v, ps, 0, 0, (float)W, (float)H, W, H, col, par, 0, 0);
    ID3D11DeviceContext_Flush(v->c);
    v->plain = p->tex; v->plainrtv = p->rtv; v->stg = p->stg;
    img = readback(v, p->tex, W, H, 4);
    p->stg = v->stg; v->plain = sp; v->plainrtv = sr; v->stg = ss;
    return img;
}


/* RIBBON9 --copy 1: the reader reads the opened texture by CopyResource into its own staging texture (no sampling), converted to the compare form (RGBA words; mask: a a a 1) */
static unsigned *copy_img(struct dev *v, ID3D11Texture2D *t, int mask, int W)
{
    ID3D11Texture2D *ss = v->stg;
    unsigned *raw, *out;
    int i;

    v->stg = NULL;
    raw = readback(v, t, W, W, mask ? 1 : 4);
    REL(v->stg);
    v->stg = ss;
    if (!raw) return NULL;
    out = (unsigned *)malloc((size_t)W * W * 4);
    for (i = 0; i < W * W; i++) {
        if (mask) { unsigned a = ((unsigned char *)raw)[i]; out[i] = a | a << 8 | a << 16 | 0xff000000u; }
        else { unsigned p = raw[i]; out[i] = (p & 0xff00ff00u) | ((p >> 16) & 0xffu) | ((p & 0xffu) << 16); }
    }
    free(raw);
    return out;
}

/* one frame of writer operations on a device (hardware or WARP): the same sequence on both */
static ID3D11Query *g_q1;   /* RIBBON-SYNC: the event after the atlas submission */
static void step(struct dev *v, const struct ps3 *s3, const struct opt *o, int f)
{
    unsigned px[64 * 64];
    float col[4] = { 1, 1, 1, 1 }, par[4];
    const int bx = o->box ? o->box : SPW, mw = o->mbox ? o->mbox : 22, cols = AT / bx - 1;
    int x, y, sx = bx * (f % cols), sy = (bx == SPW ? 19 : 16) + bx * ((f / cols) % 4), mx = mw * (f % (MK / mw)), my = mw * ((f / (MK / mw)) % (MK / mw)), big = !o->mbox && (f % 4) == 3;
    unsigned x1 = 0x01020304u * (unsigned)(f + 1);

    for (y = 0; y < bx; y++) for (x = 0; x < bx; x++) px[y * bx + x] = sprite_px(x % SPW, y % SPW, 1) ^ (x1 & 0x00ffffffu);
    if (o->ops & 1) upd(v, v->atlas, sx, sy, bx, bx, px, bx * 4);
    bind_rt(v, v->atlasrtv, AT, AT);
    col[0] = 0.2f + 0.02f * (f % 30); col[1] = 0.5f; col[2] = 0.9f - 0.02f * (f % 30); col[3] = 1.f;
    par[0] = par[1] = par[2] = par[3] = 0;
    if (o->ops & 2) draw(v, v->solid, (float)sx, (float)(sy + bx * 4), (float)(sx + bx), (float)(sy + bx * 5), AT, AT, col, par, 0, o->sc);
    if (o->sync && !strcmp(v->name, "hw")) {   /* RIBBON-SYNC: the atlas write is submission S1 (flushed), a marker query after it, then the mask: --heavy N clobber draws over the sprite, then the real sprite (S2) */
        D3D11_QUERY_DESC qd;
        ID3D11DeviceContext_Flush(v->c);
        REL(g_q1);
        qd.Query = D3D11_QUERY_EVENT; qd.MiscFlags = 0;
        if (SUCCEEDED(ID3D11Device_CreateQuery(v->d, &qd, &g_q1))) { ID3D11DeviceContext_End(v->c, (ID3D11Asynchronous *)g_q1); ID3D11DeviceContext_Flush(v->c); }
    }
    bind_rt(v, v->maskrtv, MK, MK);
    col[0] = col[1] = col[2] = col[3] = 1.f; par[0] = (float)f;
    {
        int w = big ? 50 : mw;
        if (mx + w > MK) mx = MK - w;
        if (my + w > MK) my = MK - w;
        if (o->sync && !strcmp(v->name, "hw") && (o->ops & 4)) {
            int k; float gc[4] = { 0.5f, 0.5f, 0.5f, 0.25f }; float gp[4] = { 0, 0, 0, 0 };
            for (k = 0; k < o->heavy; k++) { gc[3] = 0.25f + 0.002f * (float)(k % 100); draw(v, v->solid, (float)mx, (float)my, (float)(mx + w), (float)(my + w), MK, MK, gc, gp, 0, o->sc); }
        }
        if (o->ops & 4) draw(v, s3->c8, (float)mx, (float)my, (float)(mx + w), (float)(my + w), MK, MK, col, par, 0, o->sc);
    }
    ID3D11DeviceContext_Flush(v->c);
}

static int write_init(struct dev *v, const struct ps3 *s3, const struct opt *o)
{
    static const float z[4] = { 0, 0, 0, 0 }, zc[4] = { 0.25f, 0.5f, 0.75f, 1.f };
    float par[4] = { 0, 0, 0, 0 };
    if (o->clr == 0) { ID3D11DeviceContext_ClearRenderTargetView(v->c, v->atlasrtv, o->clrv ? zc : z); ID3D11DeviceContext_ClearRenderTargetView(v->c, v->maskrtv, o->clrv ? zc : z); }
    else if (o->clr == 1) { bind_rt(v, v->atlasrtv, AT, AT); draw(v, v->solid, 0, 0, AT, AT, AT, AT, z, par, 0, 0); bind_rt(v, v->maskrtv, MK, MK); draw(v, v->solid, 0, 0, MK, MK, MK, MK, z, par, 0, 0); }
    if (o->grad) { bind_rt(v, v->atlasrtv, AT, AT); draw(v, s3->grad, 0, 0, AT, AT, AT, AT, z, par, 0, 0); bind_rt(v, v->maskrtv, MK, MK); draw(v, s3->grad, 0, 0, MK, MK, MK, MK, z, par, 0, 0); }
    (void)s3;
    ID3D11DeviceContext_Flush(v->c);
    return 1;
}

static int share_tex(struct dev *v, ID3D11Texture2D **t, ID3D11RenderTargetView **rtv, ID3D11ShaderResourceView **srv, int w, int h, DXGI_FORMAT f, SECURITY_ATTRIBUTES *sa, HANDLE *hh)
{
    D3D11_TEXTURE2D_DESC d;
    IDXGIResource1 *r1 = NULL;
    HRESULT hr;

    REL(*rtv); REL(*srv); REL(*t);
    memset(&d, 0, sizeof d);
    d.Width = w; d.Height = h; d.MipLevels = 1; d.ArraySize = 1; d.Format = f; d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    d.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
    if (FAILED(hr = ID3D11Device_CreateTexture2D(v->d, &d, NULL, t))) { printf("atlw: shared CreateTexture2D %dx%d fmt %d hr 0x%08lx\n", w, h, (int)f, (unsigned long)hr); return 0; }
    if (FAILED(ID3D11Texture2D_QueryInterface(*t, &IID_IDXGIResource1, (void **)&r1)) || FAILED(hr = IDXGIResource1_CreateSharedHandle(r1, sa, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, NULL, hh))) { printf("atlw: CreateSharedHandle hr 0x%08lx\n", (unsigned long)hr); return 0; }
    IDXGIResource1_Release(r1);
    return SUCCEEDED(ID3D11Device_CreateRenderTargetView(v->d, (ID3D11Resource *)*t, NULL, rtv)) && SUCCEEDED(ID3D11Device_CreateShaderResourceView(v->d, (ID3D11Resource *)*t, NULL, srv));
}

static int plain_tex(struct dev *v, ID3D11Texture2D **t, ID3D11RenderTargetView **rtv, ID3D11ShaderResourceView **srv, int w, int h, DXGI_FORMAT f)
{
    *t = mktex(v, w, h, f, 0, 1);
    return *t && SUCCEEDED(ID3D11Device_CreateRenderTargetView(v->d, (ID3D11Resource *)*t, NULL, rtv)) && SUCCEEDED(ID3D11Device_CreateShaderResourceView(v->d, (ID3D11Resource *)*t, NULL, srv));
}

/* ---------------- reader ---------------- */
static int reader_main(const struct opt *o, uint64_t hat, uint64_t hmk, HANDLE go, HANDLE refs, HANDLE done, HANDLE map, HANDLE parent)
{
    IDXGIFactory1 *fac = NULL; IDXGIAdapter1 *ad;
    struct dev hw; struct ps3 p3; struct plr pa, pm;
    ID3D11Device1 *d1 = NULL;
    ID3D11Texture2D *ta = NULL, *tm = NULL;
    D3D11_TEXTURE2D_DESC d;
    unsigned char *ref;
    size_t asz = (size_t)AT * AT * 4, msz = (size_t)MK * MK * 4;
    int f, bad = 0, nbad_a = 0, nbad_m = 0, total = 0, viewr = o->mfmt == 61;
    long first_a = -1, first_m = -1;

    setvbuf(stdout, NULL, _IONBF, 0);
    if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&fac))) return 3;
    ad = o->selftest ? NULL : pick_hw_adapter(fac);
    if (!ad && !o->selftest) { printf("ribr: no hardware adapter\n"); return 3; }
    if (!dev_init(&hw, o->selftest ? "warp1" : "hw", ad, o->selftest) || !mk3(&hw, &p3)) { printf("ribr: device init failed\n"); return 3; }
    ref = (unsigned char *)MapViewOfFile(map, FILE_MAP_READ, 0, 0, asz * 2 + msz * 2 + 64);
    if (!ref) { printf("ribr: MapViewOfFile failed %lu\n", GetLastError()); return 3; }
    ID3D11Device_QueryInterface(hw.d, &IID_ID3D11Device1, (void **)&d1);
    if (!d1 || FAILED(ID3D11Device1_OpenSharedResource1(d1, hp(hat), &IID_ID3D11Texture2D, (void **)&ta)) || FAILED(ID3D11Device1_OpenSharedResource1(d1, hp(hmk), &IID_ID3D11Texture2D, (void **)&tm))) { printf("ribr: open shared failed\n"); return 3; }
    ID3D11Texture2D_GetDesc(ta, &d); printf("ribr: opened atlas %ux%u fmt %d misc 0x%x bind 0x%x\n", d.Width, d.Height, (int)d.Format, d.MiscFlags, d.BindFlags);
    ID3D11Texture2D_GetDesc(tm, &d); printf("ribr: opened mask  %ux%u fmt %d misc 0x%x bind 0x%x\n", d.Width, d.Height, (int)d.Format, d.MiscFlags, d.BindFlags);
    if (FAILED(ID3D11Device_CreateShaderResourceView(hw.d, (ID3D11Resource *)ta, NULL, &hw.atlassrv)) || FAILED(ID3D11Device_CreateShaderResourceView(hw.d, (ID3D11Resource *)tm, NULL, &hw.masksrv))) { printf("ribr: SRV failed\n"); return 3; }
    if (!mkplr(&hw, &pa, AT, AT) || !mkplr(&hw, &pm, MK, MK)) { printf("ribr: RT failed\n"); return 3; }
    for (f = -o->pre; f < o->frames + 2; f++) {
        int late = f >= o->frames, pass;
        char m1[320], m2[320], m3[320], m4[320]; long a, b;
        int ok_a, ok_m, ok_ab = 1, ok_mb = 1;
        unsigned *ia, *im, *ia2, *iba = NULL, *ibm = NULL;
        const unsigned char *ra, *rm, *rba, *rbm;

        if (!waitsem(go, parent, 120000)) { printf("ribr: timeout / writer gone, frame %d\n", f); return 4; }
        if (!late && !waitsem(refs, parent, 120000)) { printf("ribr: timeout waiting for the reference of frame %d\n", f); return 4; }
        ra = ref; rm = ref + asz; rba = ref + asz + msz; rbm = ref + asz + msz + asz;
        for (pass = 0; pass < 1; pass++) {
            ia = load_img(&hw, &pa, 0, 0, 0, AT, AT, &p3);
            im = load_img(&hw, &pm, 1, viewr, 0, MK, MK, &p3);
            ia2 = load_img(&hw, &pa, 0, 0, 0, AT, AT, &p3);
            if (o->bil) { iba = load_img(&hw, &pa, 0, 0, 1, AT, AT, &p3); ibm = load_img(&hw, &pm, 1, viewr, 1, MK, MK, &p3); }
            if (!ia || !im || !ia2 || (o->bil && (!iba || !ibm))) { printf("ribr: readback failed frame %d\n", f); return 3; }
            ok_a = cmp(ia, (const unsigned *)ra, AT, AT, m1, sizeof m1, &a, &b);
            ok_m = cmp(im, (const unsigned *)rm, MK, MK, m2, sizeof m2, &a, &b);
            { int ok3 = cmp(ia2, (const unsigned *)ra, AT, AT, m3, sizeof m3, &a, &b); ok_a = ok_a && ok3; }
            if (o->bil) { ok_ab = cmp(iba, (const unsigned *)rba, AT, AT, m3, sizeof m3, &a, &b); ok_mb = cmp(ibm, (const unsigned *)rbm, MK, MK, m4, sizeof m4, &a, &b); }
            if (o->copy) {
                unsigned *ca = copy_img(&hw, ta, 0, AT), *cm = copy_img(&hw, tm, 1, MK);
                char c1[320], c2[320]; long q, r2;
                if (ca && cm) {
                    int oka = cmp(ca, (const unsigned *)ra, AT, AT, c1, sizeof c1, &q, &r2), okm = cmp(cm, (const unsigned *)rm, MK, MK, c2, sizeof c2, &q, &r2);
                    printf("  copy %s %d: atlas copy %s | mask copy %s\n", late ? "late" : "frame", late ? f - o->frames : f, oka ? "ok" : c1, okm ? "ok" : c2);
                } else printf("  copy readback failed\n");
                free(ca); free(cm);
            }
            total += o->bil ? 4 : 3;
            if (!ok_a) nbad_a++;
            if (!ok_m) nbad_m++;
            if (!ok_a && first_a < 0) first_a = f;
            if (!ok_m && first_m < 0) first_m = f;
            if (!ok_a || !ok_m || !ok_ab || !ok_mb) bad++;
            if (!ok_a || !ok_m || !ok_ab || !ok_mb || o->verbose)
                printf("  %s %d: atlas load %s | mask load %s | atlas load-again %s | bilinear atlas %s mask %s\n", late ? (f == o->frames ? "late" : "late2") : f < 0 ? "init" : "frame", late ? f - o->frames : f, ok_a ? "ok" : m1, ok_m ? "ok" : m2, "(in atlas)", ok_ab ? "ok" : m3, ok_mb ? "ok" : m4);
            if (!(ok_a && ok_m) && getenv("ATL_DUMPBAD")) {
                static int nd; char fn[300]; FILE *fp;
                if (nd++ < 4) {
                    snprintf(fn, sizeof fn, "%s\\f%d_atlas_hw.raw", getenv("ATL_DUMPBAD"), f); fp = fopen(fn, "wb"); if (fp) { fwrite(ia, 4, (size_t)AT * AT, fp); fclose(fp); }
                    snprintf(fn, sizeof fn, "%s\\f%d_atlas_ref.raw", getenv("ATL_DUMPBAD"), f); fp = fopen(fn, "wb"); if (fp) { fwrite(ra, 4, (size_t)AT * AT, fp); fclose(fp); }
                    snprintf(fn, sizeof fn, "%s\\f%d_mask_hw.raw", getenv("ATL_DUMPBAD"), f); fp = fopen(fn, "wb"); if (fp) { fwrite(im, 4, (size_t)MK * MK, fp); fclose(fp); }
                    snprintf(fn, sizeof fn, "%s\\f%d_mask_ref.raw", getenv("ATL_DUMPBAD"), f); fp = fopen(fn, "wb"); if (fp) { fwrite(rm, 4, (size_t)MK * MK, fp); fclose(fp); }
                }
            }
            free(ia); free(im); free(ia2); free(iba); free(ibm);
        }
        ReleaseSemaphore(done, 1, NULL);
    }
    printf("ribr: %s: %d frames of %d (+2 late) had a mismatch; atlas bad %d (first %ld), mask bad %d (first %ld)\n", bad ? "MISMATCH" : "MATCH", bad, o->frames, nbad_a, first_a, nbad_m, first_m);
    return bad ? 1 : 0;
}


struct targs { const struct opt *o; uint64_t hat, hmk; HANDLE go, refs, done, map; };
static int reader_main(const struct opt *o, uint64_t hat, uint64_t hmk, HANDLE go, HANDLE refs, HANDLE done, HANDLE map, HANDLE parent);
static DWORD WINAPI reader_thread(LPVOID p)
{
    struct targs *a = (struct targs *)p;
    return (DWORD)reader_main(a->o, a->hat, a->hmk, a->go, a->refs, a->done, a->map, NULL);
}


/* RIBBON9 --teardown 1: the writer destroys its hardware device (every object) after the last frame; the shared textures live on in the reader.  Prints the device's last reference count. */
static void teardown_dev(struct dev *v, struct ps3 *p, struct plr *a, struct plr *m)
{
    int i; ULONG rc;
#define R2(x) do { if (x) { IUnknown_Release((IUnknown *)(x)); (x) = NULL; } } while (0)
    ID3D11DeviceContext_ClearState(v->c);
    ID3D11DeviceContext_Flush(v->c);
    R2(p->ldr); R2(p->bila); R2(p->bilm); R2(p->bilr); R2(p->c8);
    R2(a->tex); R2(a->rtv); R2(a->stg); R2(m->tex); R2(m->rtv); R2(m->stg);
    R2(v->vs); R2(v->solid); if (v->nine16 && v->nine16 != v->nine) R2(v->nine16); v->nine16 = NULL; R2(v->nine); R2(v->glyph); R2(v->ldatlas); R2(v->ldmask); R2(v->cov); R2(v->math);
    R2(v->bopaque); R2(v->bpm); R2(v->rs[0]); R2(v->rs[1]); R2(v->sl); R2(v->sp); R2(v->cb);
    for (i = 0; i < NB; i++) { R2(v->rtv[i]); R2(v->buf[i]); }
    R2(v->atlasrtv); R2(v->maskrtv); R2(v->plainrtv); R2(v->atlassrv); R2(v->masksrv); R2(v->atlas); R2(v->mask); R2(v->plain); R2(v->stg);
    R2(v->c1);
    ID3D11DeviceContext_Flush(v->c);
    R2(v->c);
    rc = ID3D11Device_Release(v->d); v->d = NULL;
    printf("atlw: teardown: hardware device released, %lu references left\n", (unsigned long)rc);
#undef R2
}

/* SHAREDFLUSH T2 --evict 1: displace the compression cache: clear and draw a full-surface non-uniform gradient into a private 4096x4096 BGRA target, flush, wait on an event query */
static void waitq(struct dev *v)
{
    D3D11_QUERY_DESC qd; ID3D11Query *q = NULL; BOOL dn = FALSE;
    qd.Query = D3D11_QUERY_EVENT; qd.MiscFlags = 0;
    if (SUCCEEDED(ID3D11Device_CreateQuery(v->d, &qd, &q))) {
        ID3D11DeviceContext_End(v->c, (ID3D11Asynchronous *)q); ID3D11DeviceContext_Flush(v->c);
        while (ID3D11DeviceContext_GetData(v->c, (ID3D11Asynchronous *)q, &dn, sizeof dn, 0) != S_OK || !dn) Sleep(0);
        ID3D11Query_Release(q);
    }
}
static void evict(struct dev *v, const struct ps3 *s3)
{
    static ID3D11Texture2D *t; static ID3D11RenderTargetView *rtv;
    static const float z[4] = { 0, 0, 0, 0 };
    float col[4] = { 1, 1, 1, 1 }, par[4] = { 0, 0, 0, 0 };
    if (!t) {
        t = mktex(v, 4096, 4096, DXGI_FORMAT_B8G8R8A8_UNORM, 0, 1);
        if (!t || FAILED(ID3D11Device_CreateRenderTargetView(v->d, (ID3D11Resource *)t, NULL, &rtv))) { printf("atlw: evict target failed\n"); t = NULL; return; }
    }
    ID3D11DeviceContext_ClearRenderTargetView(v->c, rtv, z);
    bind_rt(v, rtv, 4096, 4096);
    draw(v, s3->grad, 0, 0, 4096, 4096, 4096, 4096, col, par, 0, 0);
    ID3D11DeviceContext_Flush(v->c);
    waitq(v);
}

/* SHAREDFLUSH T3 --csflush 1: a 1x1x1 compute dispatch that writes one texel of a private 1x1 RWTexture2D (an image-writing kernel: the UMD emits the CDM image-write barrier behind it), flush, wait */
static void csflush(struct dev *v)
{
    static const char src[] = "RWTexture2D<float4> u : register(u0);\n[numthreads(1,1,1)] void cs_w(uint3 id : SV_DispatchThreadID) { u[uint2(0,0)] = float4(0.25, 0.5, 0.75, 1.0); }\n";
    static ID3D11ComputeShader *cs; static ID3D11UnorderedAccessView *uav; static ID3D11Texture2D *t;
    if (!cs) {
        ID3DBlob *b = NULL, *e = NULL; D3D11_TEXTURE2D_DESC d;
        if (FAILED(D3DCompile(src, sizeof src - 1, "csf.hlsl", NULL, NULL, "cs_w", "cs_5_0", 0, 0, &b, &e)) || FAILED(ID3D11Device_CreateComputeShader(v->d, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &cs))) { printf("atlw: csflush shader failed\n"); return; }
        memset(&d, 0, sizeof d);
        d.Width = d.Height = 1; d.MipLevels = d.ArraySize = 1; d.Format = DXGI_FORMAT_R32G32B32A32_FLOAT; d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        if (FAILED(ID3D11Device_CreateTexture2D(v->d, &d, NULL, &t)) || FAILED(ID3D11Device_CreateUnorderedAccessView(v->d, (ID3D11Resource *)t, NULL, &uav))) { printf("atlw: csflush uav failed\n"); cs = NULL; return; }
    }
    ID3D11DeviceContext_CSSetShader(v->c, cs, NULL, 0);
    ID3D11DeviceContext_CSSetUnorderedAccessViews(v->c, 0, 1, &uav, NULL);
    ID3D11DeviceContext_Dispatch(v->c, 1, 1, 1);
    { ID3D11UnorderedAccessView *nu = NULL; ID3D11DeviceContext_CSSetUnorderedAccessViews(v->c, 0, 1, &nu, NULL); }
    ID3D11DeviceContext_Flush(v->c);
    waitq(v);
}

/* SHAREDFLUSH T4 --tiny 1|2|3: the writer's own (creator identity) sample of a rectangle only: 1 = a 16x16 corner nobody wrote, 2 = the sprite rectangle of this frame, 3 = the whole atlas; flush + wait */
static void tinysample(struct dev *v, struct plr *pa, int mode, int f, const struct opt *o)
{
    float col[4] = { 1, 1, 1, 1 }, par[4] = { 0, 0, 0, 0 }, z4[4] = { 0, 0, 0, 0 };
    const int bx = o->box ? o->box : SPW, cols = AT / bx - 1;
    int x0 = AT - 16, y0 = AT - 16, x1 = AT, y1 = AT;
    ID3D11Texture2D *sp = v->plain, *ss = v->stg; ID3D11RenderTargetView *sr = v->plainrtv;
    if (mode == 3) { x0 = y0 = 0; x1 = y1 = AT; }
    if (mode == 2) { x0 = bx * (f % cols); y0 = (bx == SPW ? 19 : 16) + bx * ((f / cols) % 4); x1 = x0 + bx; y1 = y0 + bx; }
    (void)sp; (void)ss; (void)sr;
    ID3D11DeviceContext_ClearRenderTargetView(v->c, pa->rtv, z4);
    bind_rt(v, pa->rtv, AT, AT);
    draw(v, v->ldatlas, (float)x0, (float)y0, (float)x1, (float)y1, AT, AT, col, par, 0, 0);
    ID3D11DeviceContext_Flush(v->c);
    waitq(v);
}

/* ---------------- writer ---------------- */
static int writer_main(const struct opt *o, const char *self)
{
    IDXGIFactory1 *fac = NULL; IDXGIAdapter1 *ad;
    struct dev hw, wp; struct ps3 p3h, p3w; struct plr wpa, wpm, hwa, hwm;
    SECURITY_ATTRIBUTES sa;
    HANDLE hat = NULL, hmk = NULL, go, refs, done, map;
    unsigned char *refmem;
    char cmd[1024], rname[MAX_PATH], *p;
    STARTUPINFOA si; PROCESS_INFORMATION pi;
    size_t asz = (size_t)AT * AT * 4, msz = (size_t)MK * MK * 4;
    int f, wsbad = 0, rc, viewr = o->mfmt == 61;
    DWORD ec = 99;
    ID3D11ShaderResourceView *osa = NULL, *osm = NULL;
    DXGI_FORMAT mf = viewr ? DXGI_FORMAT_R8_UNORM : DXGI_FORMAT_A8_UNORM;

    setvbuf(stdout, NULL, _IONBF, 0);
    if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&fac))) return 1;
    ad = o->selftest ? NULL : pick_hw_adapter(fac);
    if (!ad && !o->selftest) { printf("atlw: no hardware adapter\n"); return 1; }
    if (ad) { DXGI_ADAPTER_DESC1 d; IDXGIAdapter1_GetDesc1(ad, &d); printf("atlasshared: adapter %ls, atlas %dx%d BGRA + mask %dx%d fmt %d, frames %d wsamp %d bil %d\n", d.Description, AT, AT, MK, MK, (int)mf, o->frames, o->wsamp, o->bil); }
    else printf("atlasshared: selftest WARP vs WARP\n");
    if (!dev_init(&hw, o->selftest ? "warp1" : "hw", ad, o->selftest) || !dev_init(&wp, "warp", NULL, 1) || !mk3(&hw, &p3h) || !mk3(&wp, &p3w)) { printf("atlw: device init failed\n"); return 1; }
    memset(&sa, 0, sizeof sa); sa.nLength = sizeof sa; sa.bInheritHandle = TRUE;
    if (!share_tex(&hw, &hw.atlas, &hw.atlasrtv, &hw.atlassrv, AT, AT, DXGI_FORMAT_B8G8R8A8_UNORM, &sa, &hat) || !share_tex(&hw, &hw.mask, &hw.maskrtv, &hw.masksrv, MK, MK, mf, &sa, &hmk)) return 1;
    if (!plain_tex(&wp, &wp.atlas, &wp.atlasrtv, &wp.atlassrv, AT, AT, DXGI_FORMAT_B8G8R8A8_UNORM) || !plain_tex(&wp, &wp.mask, &wp.maskrtv, &wp.masksrv, MK, MK, mf)) { printf("atlw: warp textures failed\n"); return 1; }
    if (!mkplr(&wp, &wpa, AT, AT) || !mkplr(&wp, &wpm, MK, MK) || !mkplr(&hw, &hwa, AT, AT) || !mkplr(&hw, &hwm, MK, MK)) { printf("atlw: plr failed\n"); return 1; }
    go = CreateSemaphoreA(&sa, 0, 1000, NULL); refs = CreateSemaphoreA(&sa, 0, 1000, NULL); done = CreateSemaphoreA(&sa, 0, 1000, NULL);
    map = CreateFileMappingA(INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE, (DWORD)((asz * 2 + msz * 2 + 64) >> 32), (DWORD)(asz * 2 + msz * 2 + 64), NULL);
    refmem = map ? (unsigned char *)MapViewOfFile(map, FILE_MAP_WRITE, 0, 0, asz * 2 + msz * 2 + 64) : NULL;
    if (!go || !refs || !done || !refmem) { printf("atlw: sync objects failed\n"); return 1; }
    write_init(&hw, &p3h, o); write_init(&wp, &p3w, o);
    if (o->samedev) {      /* RIBBON9 --samedev 1: the writer opens its own handles on its own device (the opened identity, no second device / process) and samples through that */
        ID3D11Device1 *d1 = NULL; ID3D11Texture2D *oa = NULL, *om = NULL;
        ID3D11Device_QueryInterface(hw.d, &IID_ID3D11Device1, (void **)&d1);
        if (!d1 || FAILED(ID3D11Device1_OpenSharedResource1(d1, hat, &IID_ID3D11Texture2D, (void **)&oa)) || FAILED(ID3D11Device1_OpenSharedResource1(d1, hmk, &IID_ID3D11Texture2D, (void **)&om)) ||
            FAILED(ID3D11Device_CreateShaderResourceView(hw.d, (ID3D11Resource *)oa, NULL, &osa)) || FAILED(ID3D11Device_CreateShaderResourceView(hw.d, (ID3D11Resource *)om, NULL, &osm))) { printf("atlw: samedev open failed\n"); return 1; }
    }
    strncpy(rname, self, sizeof rname - 1); rname[sizeof rname - 1] = 0;
    p = strstr(rname, "ribw");
    if (p) memcpy(p, "ribr", 4);
    snprintf(cmd, sizeof cmd, "\"%s\" --role r --frames %d --wait %d --box %d --mbox %d --grad %d --teardown %d --copy %d --pre %d --clr %d --ops %d --mfmt %d --bil %d --ha %llx --hm %llx --go %llx --ref %llx --done %llx --map %llx --parent %llx%s%s", rname, o->frames, o->wait, o->box, o->mbox, o->grad, o->teardown, o->copy, o->pre, o->clr, o->ops, o->mfmt, o->bil,
             (unsigned long long)hv(hat), (unsigned long long)hv(hmk), (unsigned long long)hv(go), (unsigned long long)hv(refs), (unsigned long long)hv(done), (unsigned long long)hv(map), (unsigned long long)GetCurrentProcessId(),
             o->selftest ? " --selftest" : "", o->verbose ? " --verbose" : "");
    memset(&si, 0, sizeof si); si.cb = sizeof si; si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE); si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE); si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    if (si.hStdOutput) SetHandleInformation(si.hStdOutput, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    if (si.hStdError) SetHandleInformation(si.hStdError, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    memset(&pi, 0, sizeof pi);
    if (o->inproc) {      /* RIBBON9 --inproc 1: the reader is a thread of this process with its own device (the open path without the process boundary) */
        static struct targs ta;
        ta.o = o; ta.hat = hv(hat); ta.hmk = hv(hmk); ta.go = go; ta.refs = refs; ta.done = done; ta.map = map;
        pi.hProcess = CreateThread(NULL, 0, reader_thread, &ta, 0, NULL);
        if (!pi.hProcess) { printf("atlw: CreateThread failed\n"); return 1; }
    } else if (!CreateProcessA(NULL, cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) { printf("atlw: CreateProcess(%s) failed %lu\n", rname, GetLastError()); return 1; }
    for (f = -o->pre; f < o->frames; f++) {
        unsigned *wa = NULL, *wm = NULL;

        if (f >= 0) step(&hw, &p3h, o, f); else ID3D11DeviceContext_Flush(hw.c);
        if (o->wsamp) { int rr; for (rr = 0; rr < (o->wsamp == 4 ? 3 : 1); rr++) { free(wa); free(wm); wa = load_img(&hw, &hwa, 0, 0, 0, AT, AT, &p3h); wm = load_img(&hw, &hwm, 1, viewr, 0, MK, MK, &p3h); } }
        if (o->samedev == 1) {
            ID3D11ShaderResourceView *sa = hw.atlassrv, *sm = hw.masksrv;
            hw.atlassrv = osa; hw.masksrv = osm;
            wa = load_img(&hw, &hwa, 0, 0, 0, AT, AT, &p3h); wm = load_img(&hw, &hwm, 1, viewr, 0, MK, MK, &p3h);
            hw.atlassrv = sa; hw.masksrv = sm;
        }
        if (o->sync && f >= 0) {   /* RIBBON-SYNC --sync firstonly: wait only for the atlas submission (S1) as a first-surface-only present wait does; --sync all: also for the mask's (S2) */
            D3D11_QUERY_DESC qd; ID3D11Query *q2 = NULL; BOOL dn = FALSE; ID3D11Query *q = g_q1;
            qd.Query = D3D11_QUERY_EVENT; qd.MiscFlags = 0;
            if (o->sync == 2 && SUCCEEDED(ID3D11Device_CreateQuery(hw.d, &qd, &q2))) { ID3D11DeviceContext_End(hw.c, (ID3D11Asynchronous *)q2); ID3D11DeviceContext_Flush(hw.c); q = q2; }
            if (q) while (ID3D11DeviceContext_GetData(hw.c, (ID3D11Asynchronous *)q, &dn, sizeof dn, 0) != S_OK || !dn) Sleep(0);
            REL(q2);
        }
        if (f >= 0 && o->evict) evict(&hw, &p3h);
        if (f >= 0 && o->csflush) csflush(&hw);
        if (f >= 0 && o->tiny) tinysample(&hw, &hwa, o->tiny, f, o);
        if (o->wait) {      /* RIBBON9 --wait 1: the writer's GPU is idle before the reader starts (an event query), as a fence / keyed mutex would make it */
            D3D11_QUERY_DESC qd; ID3D11Query *q = NULL; BOOL dn = FALSE; qd.Query = D3D11_QUERY_EVENT; qd.MiscFlags = 0;
            if (SUCCEEDED(ID3D11Device_CreateQuery(hw.d, &qd, &q))) {
                ID3D11DeviceContext_End(hw.c, (ID3D11Asynchronous *)q); ID3D11DeviceContext_Flush(hw.c);
                while (ID3D11DeviceContext_GetData(hw.c, (ID3D11Asynchronous *)q, &dn, sizeof dn, 0) != S_OK || !dn) Sleep(0);
                ID3D11Query_Release(q);
            }
        }
        if (o->late) Sleep(o->late);
        ReleaseSemaphore(go, 1, NULL);
        if (f >= 0) step(&wp, &p3w, o, f);
        {
            unsigned *ra = load_img(&wp, &wpa, 0, 0, 0, AT, AT, &p3w), *rm = load_img(&wp, &wpm, 1, viewr, 0, MK, MK, &p3w), *rba = NULL, *rbm = NULL;
            if (o->bil) { rba = load_img(&wp, &wpa, 0, 0, 1, AT, AT, &p3w); rbm = load_img(&wp, &wpm, 1, viewr, 1, MK, MK, &p3w); }
            if (!ra || !rm || (o->bil && (!rba || !rbm))) { printf("atlw: WARP readback failed\n"); break; }
            memcpy(refmem, ra, asz); memcpy(refmem + asz, rm, msz);
            if (o->bil) { memcpy(refmem + asz + msz, rba, asz); memcpy(refmem + asz + msz + asz, rbm, msz); }
            ReleaseSemaphore(refs, 1, NULL);
            if (wa) {
                char msg[320]; long ma, mb;
                if (!cmp(wa, ra, AT, AT, msg, sizeof msg, &ma, &mb)) { wsbad++; printf("  writer own atlas sample%s frame %d: %s\n", o->samedev ? " (opened, same device)" : "", f, msg); }
                if (!cmp(wm, rm, MK, MK, msg, sizeof msg, &ma, &mb)) { wsbad++; printf("  writer own mask sample%s frame %d: %s\n", o->samedev ? " (opened, same device)" : "", f, msg); }
                free(wa); free(wm);
            }
            free(ra); free(rm); free(rba); free(rbm);
        }
        if (!waitsem(done, pi.hProcess, 120000)) { printf("atlw: reader gone / stuck after frame %d\n", f); break; }
    }
    if (f == o->frames && o->teardown) { teardown_dev(&hw, &p3h, &hwa, &hwm); Sleep(o->teardown); }
    if (f == o->frames) {
        ReleaseSemaphore(go, 1, NULL);
        if (waitsem(done, pi.hProcess, 120000)) ReleaseSemaphore(go, 1, NULL);
    }
    WaitForSingleObject(pi.hProcess, 180000);
    if (o->inproc) GetExitCodeThread(pi.hProcess, &ec); else GetExitCodeProcess(pi.hProcess, &ec);
    rc = (ec == 0 && !wsbad && f == o->frames) ? 0 : 1;
    printf("atlasshared: summary reader exit %lu, writer own-sample mismatches %d, frames done %d/%d: %s\n", (unsigned long)ec, wsbad, f, o->frames, rc ? "MISMATCH" : "ALL MATCH");
    return rc;
}

int main(int argc, char **argv)
{
    struct opt o;
    int i, reader = 0;
    uint64_t hat = 0, hmk = 0, ho[5] = { 0 };
    char self[MAX_PATH];

    memset(&o, 0, sizeof o); o.heavy = 300;
    o.frames = 24; o.mfmt = 65; o.sc = 1; o.ops = 7;
    GetModuleFileNameA(NULL, self, sizeof self);
    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--role") && i + 1 < argc) reader = argv[++i][0] == 'r';
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc) o.frames = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--copy") && i + 1 < argc) o.copy = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--inproc") && i + 1 < argc) o.inproc = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--teardown") && i + 1 < argc) o.teardown = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--box") && i + 1 < argc) o.box = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--mbox") && i + 1 < argc) o.mbox = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--grad") && i + 1 < argc) o.grad = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--samedev") && i + 1 < argc) o.samedev = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--wait") && i + 1 < argc) o.wait = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--pre") && i + 1 < argc) o.pre = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--clr") && i + 1 < argc) o.clr = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--ops") && i + 1 < argc) o.ops = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--mfmt") && i + 1 < argc) o.mfmt = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--wsamp") && i + 1 < argc) o.wsamp = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--bil") && i + 1 < argc) o.bil = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--sync") && i + 1 < argc) { i++; o.sync = !strcmp(argv[i], "firstonly") ? 1 : !strcmp(argv[i], "all") ? 2 : 0; }
        else if (!strcmp(argv[i], "--evict") && i + 1 < argc) o.evict = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--tiny") && i + 1 < argc) o.tiny = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--csflush") && i + 1 < argc) o.csflush = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--clrv") && i + 1 < argc) o.clrv = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--heavy") && i + 1 < argc) o.heavy = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--late") && i + 1 < argc) o.late = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--sc") && i + 1 < argc) o.sc = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--selftest")) o.selftest = 1;
        else if (!strcmp(argv[i], "--verbose")) o.verbose = 1;
        else if (!strcmp(argv[i], "--ha") && i + 1 < argc) hat = strtoull(argv[++i], NULL, 16);
        else if (!strcmp(argv[i], "--hm") && i + 1 < argc) hmk = strtoull(argv[++i], NULL, 16);
        else if (!strcmp(argv[i], "--go") && i + 1 < argc) ho[0] = strtoull(argv[++i], NULL, 16);
        else if (!strcmp(argv[i], "--ref") && i + 1 < argc) ho[1] = strtoull(argv[++i], NULL, 16);
        else if (!strcmp(argv[i], "--done") && i + 1 < argc) ho[2] = strtoull(argv[++i], NULL, 16);
        else if (!strcmp(argv[i], "--map") && i + 1 < argc) ho[3] = strtoull(argv[++i], NULL, 16);
        else if (!strcmp(argv[i], "--parent") && i + 1 < argc) ho[4] = strtoull(argv[++i], NULL, 16);
        else { fprintf(stderr, "usage: copysizes_ribw [--frames N] [--mfmt 65|61] [--wsamp 0|1] [--bil 0|1] [--late MS] [--sc 0|1] [--selftest] [--verbose]\n"); return 2; }
    }
    if (o.frames < 1 || o.frames > 400) { fprintf(stderr, "atlasshared: --frames 1..400\n"); return 2; }
    if (reader) {
        HANDLE par = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)ho[4]);
        return reader_main(&o, hat, hmk, hp(ho[0]), hp(ho[1]), hp(ho[2]), hp(ho[3]), par);
    }
    return writer_main(&o, self);
}
