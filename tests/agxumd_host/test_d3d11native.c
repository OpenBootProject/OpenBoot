// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Host test of the native D3D11 UMD skeleton (D3D11-UMD.md U0): a fake D3D11 runtime drives the portable half of the DDI in the order d3d11.dll does:
 * OpenAdapter10_2 (interface dispatch) -> GetSupportedVersions -> GetCaps -> CheckFormatSupport -> CheckMultisampleQualityLevels -> CreateDevice -> a fence round trip (submit, event query,
 * Flush, wait) -> unimplemented entry (logs once, sets a device error) -> DestroyDevice, over agxumd_kmt_fake.  The Windows wrapper (agxumd_ddi_d3d11.c) maps the D3D10DDI types onto these
 * calls and is compiled only on the Windows build VM. */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "agx_test.h"
#include "agxumd_gg.h"
#include "agxumd_d3d11dev.h"
#include "agxumd_kmt_fake.h"

static char g_log[8192];
static int g_nerr;
static int32_t g_lasterr;

static void cap_log(const char *fmt, ...)
{
    va_list ap;
    size_t n = strlen(g_log);

    va_start(ap, fmt);
    vsnprintf(g_log + n, sizeof g_log - n - 2, fmt, ap);
    va_end(ap);
    strcat(g_log, "\n");
}

static void cap_err(void *user, int32_t hr)
{
    (void)user;
    g_nerr++;
    g_lasterr = hr;
}

TEST(adapter_dispatch_on_the_interface_major)
{
    CHECK_EQ(agx_d3d11_adapter_kind((10u << 16) | 2u), AGX_D3D11_KIND_D3D10);     /* the d3d10 / d3d10_1 runtimes: the probe adapter */
    CHECK_EQ(agx_d3d11_adapter_kind(AGX_D3D11_IFACE_2_7), AGX_D3D11_KIND_D3D11);
    CHECK_EQ(agx_d3d11_adapter_kind((11u << 16) | 1u), AGX_D3D11_KIND_D3D11);
    CHECK_EQ(agx_d3d11_adapter_kind(0), AGX_D3D11_KIND_D3D11);                    /* unknown: the real adapter (the interface may arrive only at CreateDevice) */
}

TEST(supported_versions_are_2_7_then_2_6_then_2_0)
{
    uint32_t n = 0;
    uint64_t v[4] = {0};

    CHECK_EQ(agx_d3d11_versions(&n, NULL), 0);
    CHECK_EQ(n, 3);
    n = 2;
    CHECK(agx_d3d11_versions(&n, v) != 0);                                        /* too little room */
    n = 3;
    CHECK_EQ(agx_d3d11_versions(&n, v), 0);
    CHECK_EQ(v[0], AGX_D3D11_DDI_2_7);
    CHECK_EQ(v[1], AGX_D3D11_DDI_2_6);
    CHECK_EQ(v[2], AGX_D3D11_DDI_2_0);
    CHECK_EQ(v[0] >> 32, ((11ull << 16) | 40u));
    CHECK_EQ((v[0] >> 16) & 0xffff, 1);
}

TEST(caps_answers_follow_the_table_of_2_1)
{
    uint32_t c[4];
    int known = 0;

    CHECK_EQ(agx_d3d11_caps(AGX_D3D11_CAPS_3DPIPELINE, c, 4, &known), 0);
    CHECK(known);
    CHECK_EQ(c[0], 0x7);                                                          /* 10_0 | 10_1 | 11_0, contiguous from bit 0 */
    CHECK_EQ(agx_d3d11_caps(AGX_D3D11_CAPS_ARCHITECTURE_INFO, c, 4, &known), 0);
    CHECK_EQ(c[0], 1);                                                            /* TBDR */
    CHECK_EQ(agx_d3d11_caps(AGX_D3D11_CAPS_THREADING, c, 4, &known), 0);
    CHECK_EQ(c[0], 0);                                                            /* no concurrent creates, no command lists */
    CHECK_EQ(agx_d3d11_caps(AGX_D3D11_CAPS_SHADER, c, 4, &known), 0);
    CHECK_EQ(c[0], 0x2);                                                          /* CS 4_x raw/structured (required at FL 11_0), no doubles */
    CHECK_EQ(agx_d3d11_caps(AGX_D3D11_CAPS_GPUVA, c, 4, &known), 0);
    CHECK_EQ(c[0], 36);                                                           /* MaxGPUVirtualAddressBitsPerResource, never 0 */
    CHECK_EQ(agx_d3d11_caps(AGX_D3D11_CAPS_OPTIONS, c, 8, &known), 0);
    CHECK_EQ(c[0] | c[1], 0);                                                     /* no logic op, no debug binary */
    CHECK_EQ(agx_d3d11_caps(AGX_D3D11_CAPS_MEMORY_ARCHITECTURE, c, 8, &known), 0);
    CHECK_EQ(c[0], 1);
    CHECK_EQ(c[1], 0);
    CHECK(agx_d3d11_caps(AGX_D3D11_CAPS_3DPIPELINE, c, 2, &known) != 0);          /* too small */
    c[0] = 0xdead;
    CHECK_EQ(agx_d3d11_caps(9999, c, 4, &known), 0);
    CHECK(!known);
    CHECK_EQ(c[0], 0);                                                            /* unknown types are zero-filled, never garbage */
}

/* d3d11.dll (10.0.28000, arm64, D3D11-U0FIX.md) replayed: CUMDAdapterCache::Load @ 18000bb78 (GetCaps 0x82 size 4, the pipeline-caps shape check, GetSupportedVersions count then
 * fill), then CDevice::LLOCompleteLayerConstruction @ 18004d4a8 with the adapter's checks in their order and sizes.  Every check there that throws a vendor constant = 0x887a0020
 * (DXGI_ERROR_DRIVER_INTERNAL_ERROR) is mirrored; the returned string names the first one that fails (NULL = the runtime would go on).  fl is D3D_FEATURE_LEVEL (0xb000 = 11_0). */
static const char *d3d11_runtime_replay(uint32_t *fl_out)
{
    uint32_t pipe = 0, u[4], n = 0, fl, sh;
    uint64_t v[8];
    int known;

    if (agx_d3d11_caps(130, &pipe, 4, &known) != 0)
        return "Get3DPipelineSupportCaps";
    {
        uint32_t lo = (pipe & 0xf) | (((pipe >> 7) & 3) << 4), mid = (pipe >> 4) & 7;

        if ((lo & (lo + 1)) != 0 || ((mid + 1) & mid) != 0)
            return "Driver returned invalid pipeline caps";
        fl = (pipe & 8) ? 0xb100 : (pipe & 4) ? 0xb000 : (pipe & 2) ? 0xa100 : (pipe & 1) ? 0xa000 : 0;  /* the highest level the caps list (bits 0..3 = 10_0 .. 11_1) */
    }
    if (agx_d3d11_versions(&n, NULL) != 0 || n == 0 || n > 8)
        return "Driver failed to return number of available versions.";
    if (agx_d3d11_versions(&n, v) != 0)
        return "Driver failed to fill DDI version info.";
    *fl_out = fl;
    /* LLOCompleteLayerConstruction, before pfnCreateDevice */
    if (agx_d3d11_caps(128, u, 4, &known) != 0)
        u[0] = 0;
    if (agx_d3d11_caps(129, u, 4, &known) != 0)
        u[0] = 0;
    sh = u[0];
    if (fl >= 0xc000 && !(sh & 0x20))
        return "FL 12+ driver incorrectly does not report support for typed UAV load additional formats.";
    if (fl >= 0xc100 && !(sh & 0x40))
        return "FL 12.1+ driver incorrectly does not report support for Raster Order Views (ROVs).";
    if (fl >= 0xb000 && !(sh & 0x2))
        return "Driver doesn't support compute on FL11";
    if (agx_d3d11_caps(131, u, 8, &known) == 0 && fl == 0xb100 && u[0] == 0)
        return "FL11.1 driver doesn't support logic ops";
    (void)agx_d3d11_caps(132, u, 4, &known);
    if (agx_d3d11_caps(134, u, 8, &known) == 0) {
        if ((u[0] & ~3u) || (u[1] & ~3u))
            return "Min precision bad values";
        if (fl > 0x9300 && u[0] != u[1])
            return "Min precision mismatch";
    }
    if (agx_d3d11_caps(136, u, 4, &known) == 0 && fl >= 0xc000 && !(u[0] & 2))
        return "FL12+ driver incorrectly did not report support for tiled resources tier 2+.";
    (void)agx_d3d11_caps(152, u, 4, &known);
    (void)agx_d3d11_caps(145, u, 8, &known);
    (void)agx_d3d11_caps(151, u, 4, &known);
    if (agx_d3d11_caps(156, u, 16, &known) != 0)
        return "Driver failed GetCaps with D3DWDDM2_2DDICAPS_TEXTURE_LAYOUT and NULL pInfo.";
    (void)agx_d3d11_caps(155, u, 4, &known);
    /* pfnCreateDevice runs here; after it (DDI 2.x): MARKER, then GPUVA_CAPS */
    (void)agx_d3d11_caps(137, u, 4, &known);
    if (agx_d3d11_caps(153, u, 4, &known) == 0 && u[0] == 0)
        return "Driver set MaxGPUVirtualAddressBitsPerResource to 0.";
    return NULL;
}

TEST(d3d11_runtime_sequence_accepts_the_adapter_at_fl_11_0)
{
    uint32_t fl = 0;
    const char *why = d3d11_runtime_replay(&fl);

    if (why)
        printf("    d3d11 would throw 0x887a0020: %s\n", why);
    CHECK(why == NULL);
    CHECK_EQ(fl, 0xb000);
}

TEST(format_support_three_dwm_formats_and_msaa_levels)
{
    static const uint32_t fmts[3] = { 28u /* R8G8B8A8_UNORM */, 87u /* B8G8R8A8_UNORM */, 88u /* B8G8R8X8_UNORM */ };

    for (int i = 0; i < 3; i++) {
        uint32_t s = agx_format_support(fmts[i]);

        CHECK(s & AGX_FSUP_SHADER_SAMPLE);
        CHECK(s & AGX_FSUP_RENDERTARGET);
        CHECK(s & AGX_FSUP_BLENDABLE);
        CHECK(s & AGX_FSUP_DISPLAY);
        CHECK_EQ(agx_d3d11_msaa_levels(fmts[i], 1), 1);
        CHECK_EQ(agx_d3d11_msaa_levels(fmts[i], 2), fmts[i] == 88u ? 0 : 1);   /* DEF217: MSAA is in the default (R11 met); the X8 format has no MSAA plane */
        CHECK_EQ(agx_d3d11_msaa_levels(fmts[i], 4), fmts[i] == 88u ? 0 : 1);
        CHECK_EQ(agx_d3d11_msaa_levels(fmts[i], 8), fmts[i] == 88u ? 0 : 1);
    }
    CHECK_EQ(agx_format_support(10u /* R16G16B16A16_FLOAT */) & AGX_FSUP_DISPLAY, 0);   /* never DISPLAY until 2B scans them */
    CHECK_EQ(agx_format_support(24u /* R10G10B10A2_UNORM */) & AGX_FSUP_DISPLAY, 0);
    CHECK_EQ(agx_d3d11_msaa_levels(0 /* UNKNOWN */, 1), 0);
}

/* D3D11-SUBMIT-PRESENT.md (agx-int-150): a stub's "not implemented" line is logged once per process, but DWM recreates its device and the stub removed every new one silently.  Every device error
 * is now logged with its source, per device, so the removal of a later device is visible */
TEST(every_device_error_is_logged_with_the_stub_that_set_it)
{
    agx_d3d11_dev_config cfg;
    agx_d3d11_dev *d1, *d2;
    static int once;

    memset(&cfg, 0, sizeof cfg);
    g_log[0] = 0;
    g_nerr = 0;
    cfg.own_kmt = 1;
    cfg.on_error = cap_err;
    cfg.log = cap_log;
    cfg.interface_version = AGX_D3D11_IFACE_2_7;
    cfg.kmt = agx_kmt_fake_open();
    d1 = agx_d3d11_dev_create(&cfg, 1);
    CHECK(d1 != NULL);
    agx_d3d11_dev_unimpl(d1, "d3d11.pfnSetMarker", &once, AGX_D3D11_STUB_NOTIMPL);
    agx_d3d11_dev_destroy(d1);
    cfg.kmt = agx_kmt_fake_open();
    d2 = agx_d3d11_dev_create(&cfg, 1);                                           /* the next device of the same process: the once flag is already set */
    CHECK(d2 != NULL);
    g_log[0] = 0;
    agx_d3d11_dev_unimpl(d2, "d3d11.pfnSetMarker", &once, AGX_D3D11_STUB_NOTIMPL);
    CHECK_EQ(g_nerr, 2);
    CHECK(strstr(g_log, "not implemented") == NULL);                              /* still once per process */
    CHECK(strstr(g_log, "d3d11 device error 0x80004001 reported to the runtime (#1 of this device, from d3d11.pfnSetMarker)") != NULL);
    agx_d3d11_dev_error(d2, (int32_t)0x80070057);                                 /* a wrapper's own error: logged without a stub name */
    CHECK(strstr(g_log, "d3d11 device error 0x80070057 reported to the runtime (#2 of this device)") != NULL);
    CHECK_EQ(agx_d3d11_dev_error_count(d2), 2);
    agx_d3d11_dev_destroy(d2);
}
