// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Static guards of the dxgkrnl required-DDI fills (S1-H2-INIT4) in win/gpu/agxkmd/wddm/agx_wddm.c.
 * The glue is WDK-only and has no host build (same approach as test_glue.c): these checks pin the
 * text of each callback and each DriverEntry assignment. The contracts they pin, and why:
 *  - dxgkrnl's render-adapter validator vendor function returns 0xC0000059 for any NULL required
 *    slot (static analysis ./scratch/out/dxgkrnl-sites.c:267-757; the INIT3 run failed with it);
 *  - the inbox BasicRender.sys on the same 26100 boot.wim fills the same slots and loads
 *    (/tmp/kernel-basicrender.asm: QueryDependentEngineGroup 0x140003810 -> DependentNodeOrdinalMask =
 *    1 << NodeOrdinal, CalibrateGpuClock 0x140004c00 -> one QPC read as both counters + frequency,
 *    SetStablePowerState 0x140001750 -> bare ret, ControlInterrupt/DispatchIoRequest/NotifyAcpiEvent/
 *    RenderKm -> shared success stub 0x140003560). Mirrored ONLY where that exact behavior is safe;
 *    every other body is a bounded STATUS_NOT_IMPLEMENTED with zero side effects, so no engine
 *    reset, virtualization, stable-power enforcement or submission capability is claimed.
 * The built-binary half (each required slot offset actually stored in DriverEntry, layout-pinned
 * against the 26100 headers) is tests/agxkmd_host/check_init4_ddi.sh. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"

#define GLUE "../../win/gpu/agxkmd/wddm/agx_wddm.c"
#define WDISP_SRC "../../win/gpu/agxkmd/wddm/agx_wdisp.c"
#define DOD_SRC "../../win/gpu/agxkmd/dod/agx_dod.c"
#define WDOD_SRC "../../win/gpu/agxkmd/wddm/agx_wdod.c"

static char *slurp(const char *path)
{
    FILE *fp = fopen(path, "rb");
    char *buf;
    long n;

    if (!fp)
        return NULL;
    fseek(fp, 0, SEEK_END);
    n = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    buf = malloc((size_t)n + 1);
    if (buf && fread(buf, 1, (size_t)n, fp) == (size_t)n)
        buf[n] = 0;
    else {
        free(buf);
        buf = NULL;
    }
    fclose(fp);
    return buf;
}

/* The text of one function: from its signature to the first line that is a lone closing brace. */
static char *body_of(const char *src, const char *sig)
{
    const char *s = strstr(src, sig);
    const char *e;
    char *out;

    if (!s)
        return NULL;
    e = strstr(s, "\n}\n");
    if (!e)
        return NULL;
    out = malloc((size_t)(e - s) + 4);
    memcpy(out, s, (size_t)(e - s) + 3);
    out[(e - s) + 3] = 0;
    return out;
}

/* none of the needle strings occurs in the body */
static int none_of(const char *body, const char *const *needles, size_t n)
{
    size_t i;

    if (!body)
        return 0;
    for (i = 0; i < n; i++)
        if (strstr(body, needles[i]))
            return 0;
    return 1;
}

TEST(ddi_driver_entry_fills_every_dxgkrnl_required_slot) {
    char *src = slurp(GLUE);
    char *entry = src ? body_of(src, "NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject") : NULL;
    static const char *const slots[] = {
        /* the vendor function "is required" list (S1-INIT3-DDI-RECON.md evidence item 4) */
        "init.DxgkDdiCalibrateGpuClock = AgxDdiCalibrateGpuClock;",
        "init.DxgkDdiFormatHistoryBuffer = AgxDdiFormatHistoryBuffer;",
        "init.DxgkDdiGetNodeMetadata = AgxDdiGetNodeMetadata;",
        "init.DxgkDdiQueryDependentEngineGroup = AgxDdiQueryDependentEngineGroup;",
        "init.DxgkDdiQueryEngineStatus = AgxDdiQueryEngineStatus;",
        "init.DxgkDdiResetEngine = AgxDdiResetEngine;",
        "init.DxgkDdiSetStablePowerState = AgxDdiSetStablePowerState;",
        "init.DxgkDdiSetVirtualMachineData = AgxDdiSetVirtualMachineData;",
        "init.DxgkDdiCancelCommand = AgxDdiCancelCommand;",
        /* the init chain's next gates: vendor function required set (ControlInterrupt) and the
         * RenderKm-presence effective-version key (dxgkrnl.asm:0x1400f62d8-0x1400f62fc) */
        "init.DxgkDdiControlInterrupt = AgxDdiControlInterrupt;",
        "init.DxgkDdiDispatchIoRequest = AgxDdiDispatchIoRequest;",
        "init.DxgkDdiNotifyAcpiEvent = AgxDdiNotifyAcpiEvent;",
        "init.DxgkDdiRenderKm = AgxDdiRenderKm;",
    };
    size_t i;

    CHECK(entry != NULL);
    for (i = 0; i < sizeof(slots) / sizeof(slots[0]); i++)
        CHECK(entry && strstr(entry, slots[i]) != NULL);
    /* every fill is decided before DxgkInitialize sees the struct */
    CHECK(entry && strstr(entry, "init.DxgkDdiRenderKm = AgxDdiRenderKm;")
          < strstr(entry, "st = DxgkInitialize(DriverObject, RegistryPath, &init);"));
    free(entry);
    free(src);
}

TEST(ddi_calibrate_gpu_clock_mirrors_basicrender_one_qpc_read) {
    char *src = slurp(GLUE);
    char *b = src ? body_of(src, "static NTSTATUS AgxDdiCalibrateGpuClock(") : NULL;

    CHECK(b != NULL);
    /* exactly one QPC read backs both counters and the frequency (BasicRender 0x140004c00) */
    CHECK(b && strstr(b, "KeQueryPerformanceCounter(&frequency)") != NULL);
    CHECK(b && strstr(b, "pClockCalibration->GpuClockCounter = (ULONGLONG)counter.QuadPart;") != NULL);
    CHECK(b && strstr(b, "pClockCalibration->CpuClockCounter = (ULONGLONG)counter.QuadPart;") != NULL);
    CHECK(b && strstr(b, "pClockCalibration->GpuFrequency = (ULONGLONG)frequency.QuadPart;") != NULL);
    CHECK(b && strstr(b, "return STATUS_SUCCESS;") != NULL);
    {
        static const char *const banned[] = {
            "Flags", /* no GPU-clock capability flags are claimed */
            "WRITE_REGISTER", "WRITE_PORT", "KeStallExecutionProcessor", "KeDelayExecutionThread",
        };
        CHECK(none_of(b, banned, sizeof(banned) / sizeof(banned[0])));
    }
    free(b);
    free(src);
}

TEST(ddi_get_node_metadata_claims_a_3d_engine_and_no_capability_bit) {
    char *src = slurp(GLUE);
    char *b = src ? body_of(src, "static NTSTATUS AgxDdiGetNodeMetadata(") : NULL;

    CHECK(b != NULL);
    /* m1e: a local record is zeroed first (Flags/IoMmuSupported stay 0) and only the 0x4a bytes of dxgkrnl's record are copied out */
    CHECK(b && strstr(b, "RtlZeroMemory(&md, sizeof(md));") != NULL && strstr(b, "RtlCopyMemory(pGetNodeMetadata, &md, AGX_NODEMETADATA_DXGKRNL_BYTES);") != NULL);
    /* Task Manager: the engine type is 3D by default (NodeEngine3D 1), OTHER when the registry value is 0 */
    CHECK(b && strstr(b, "prm.node_engine_3d ? DXGK_ENGINE_TYPE_3D : DXGK_ENGINE_TYPE_OTHER") != NULL);
    CHECK(b && strstr(b, "FriendlyName[i] = name[i];") != NULL);
    CHECK(b && strstr(b, "return STATUS_SUCCESS;") != NULL);
    {
        static const char *const banned[] = {
            /* never set any capability bit (the INIT4 brief); the 3D engine type is now claimed on purpose (Task Manager, M2 renders), a copy engine is not */
            "->Flags", "GPU_VIRTUAL_ADDRESS_BITS", "DXGK_ENGINE_TYPE_COPY",
            "WRITE_REGISTER", "WRITE_PORT",
        };
        CHECK(none_of(b, banned, sizeof(banned) / sizeof(banned[0])));
    }
    free(b);
    free(src);
}

TEST(ddi_query_dependent_engine_group_mirrors_basicrender_self_only) {
    char *src = slurp(GLUE);
    char *b = src ? body_of(src, "static NTSTATUS AgxDdiQueryDependentEngineGroup(") : NULL;

    CHECK(b != NULL);
    /* BasicRender 0x140003810 writes exactly one output field: the self bit */
    CHECK(b && strstr(b, "pQueryDependentEngineGroup->DependentNodeOrdinalMask = 1ull << pQueryDependentEngineGroup->NodeOrdinal;") != NULL);
    CHECK(b && strstr(b, "return STATUS_SUCCESS;") != NULL);
    {
        static const char *const banned[] = { "WRITE_REGISTER", "WRITE_PORT" };
        CHECK(none_of(b, banned, sizeof(banned) / sizeof(banned[0])));
    }
    free(b);
    free(src);
}

TEST(ddi_not_implemented_stubs_have_zero_side_effects) {
    char *src = slurp(GLUE);
    /* every one of these returns STATUS_NOT_IMPLEMENTED and writes nothing: no engine reset, no
     * virtualization, no command cancel/submission processing, no history formatting */
    static const struct {
        const char *sig;
    } stubs[] = {
        { "static NTSTATUS AgxDdiFormatHistoryBuffer(" },
        { "static NTSTATUS AgxDdiSetVirtualMachineData(" },
        { "static NTSTATUS AgxDdiCancelCommand(" },
        { "static NTSTATUS AgxDdiRenderKm(" },
    };
    static const char *const banned[] = {
        "WRITE_REGISTER", "WRITE_PORT", "KeStallExecutionProcessor", "KeDelayExecutionThread",
        "KeSetTimer", "DxgkCb", "->EngineStatus", "->LastAbortedFenceId", "RtlZeroMemory",
    };
    size_t i;

    CHECK(src != NULL);
    for (i = 0; i < sizeof(stubs) / sizeof(stubs[0]); i++) {
        char *b = body_of(src, stubs[i].sig);
        CHECK(b != NULL);
        CHECK(b && strstr(b, "return STATUS_NOT_IMPLEMENTED;") != NULL);
        CHECK(none_of(b, banned, sizeof(banned) / sizeof(banned[0])));
        free(b);
    }
    /* RenderKm is present (effective WDDM version) but does NOT mirror BasicRender's success
     * stub: no submission capability is claimed */
    {
        char *b = body_of(src, "static NTSTATUS AgxDdiRenderKm(");
        CHECK(b && strstr(b, "return STATUS_SUCCESS;") == NULL);
        free(b);
    }
    free(src);
}

TEST(ddi_basicrender_mirrored_success_no_ops_stay_side_effect_free) {
    char *src = slurp(GLUE);
    static const struct {
        const char *sig;
        int is_void; /* SetStablePowerState returns VOID: silence, no return statement at all */
    } stubs[] = {
        { "static VOID AgxDdiSetStablePowerState(", 1 },
        { "static NTSTATUS AgxDdiControlInterrupt(", 0 },
        { "static NTSTATUS AgxDdiDispatchIoRequest(", 0 },
        { "static NTSTATUS AgxDdiNotifyAcpiEvent(", 0 },
    };
    static const char *const banned[] = {
        /* no interrupt is enabled, no packet field or AcpiFlags is written, no power state is
         * touched: the bodies are the BasicRender success no-ops (0x140003560 / bare ret) */
        "WRITE_REGISTER", "WRITE_PORT", "HalEnableInterrupt", "KeSetTimer",
        "KeStallExecutionProcessor", "KeDelayExecutionThread", "->Status", "AcpiFlags =",
        "if (EnableInterrupt", /* no branch on EnableInterrupt: nothing is enabled or disabled */
    };
    size_t i;

    CHECK(src != NULL);
    for (i = 0; i < sizeof(stubs) / sizeof(stubs[0]); i++) {
        char *b = body_of(src, stubs[i].sig);
        CHECK(b != NULL);
        if (stubs[i].is_void) {
            CHECK(b && strstr(b, "return") == NULL); /* VOID DDI: the honest no-op is silence */
        } else {
            CHECK(b && strstr(b, "return STATUS_SUCCESS;") != NULL);
        }
        CHECK(none_of(b, banned, sizeof(banned) / sizeof(banned[0])));
        free(b);
    }
    free(src);
}

/* DISPLAY.md 8 (047): dxgkrnl's DXGMONITOR::_UpdateLinkInfo fails the monitor creation of a WDDM >= 2.4 display driver whose
 * UpdateMonitorLinkInfo slot is NULL (default stub STATUS_NOT_SUPPORTED), which failed DpiFdoCreateRelatedObjects on the M5 (046).
 * The DDI answers success with zero capabilities, and is registered only with the display DDIs (DisplayMode 0 keeps the 043 table). */
TEST(disp_update_monitor_link_info_success_zero_caps_display_only) {
    char *src = slurp(GLUE);
    char *b = src ? body_of(src, "static NTSTATUS AgxDdiUpdateMonitorLinkInfo(") : NULL;
    char *entry = src ? body_of(src, "NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject") : NULL;
    const char *reg = entry ? strstr(entry, "init.DxgkDdiUpdateMonitorLinkInfo = AgxDdiUpdateMonitorLinkInfo;") : NULL;
    const char *gate = entry ? strstr(entry, "if (g_disp_registered) {") : NULL;
    const char *gate_end = gate ? strstr(gate, "\n    }\n") : NULL;

    CHECK(b != NULL);
    CHECK(b && strstr(b, "return STATUS_SUCCESS;") != NULL);
    CHECK(b && strstr(b, "Capabilities.Value = 0;") != NULL);
    CHECK(b && strstr(b, "DitheringSupport") != NULL);
    CHECK(reg != NULL && gate != NULL && gate_end != NULL && reg > gate && reg < gate_end);
    free(entry);
    free(b);
    free(src);
}

/* DISPLAY.md 8 (048): 047 froze the whole M5 after its start passed the monitor arrival. The 2A rules that came out of it, pinned in the text:
 * the vsync thread neither copies nor decodes (only the copy thread does, below normal priority and paced), no DDI writes the POST buffer, CRTC_VSYNC is raised
 * at DIRQL inside DxgkCbSynchronizeExecution with the DPC queued from there, and the DPC does not drain (and log) a mailbox that a StartMode 0 start never set up. */
TEST(disp_048_copy_off_the_vsync_thread_and_no_buffer_writes_in_ddis) {
    char *w = slurp("../../win/gpu/agxkmd/wddm/agx_wdisp.c");
    char *g = slurp(GLUE);
    char *vs = w ? body_of(w, "static VOID agx_wdisp_thread(PVOID ctx)") : NULL;
    char *cp = w ? body_of(w, "static VOID agx_wdisp_copy_thread(PVOID ctx)") : NULL;
    char *th = w ? body_of(w, "static BOOLEAN agx_wdisp_vsync_thunk(PVOID ctx)") : NULL;
    char *vis = w ? body_of(w, "NTSTATUS agx_wdisp_set_visibility(") : NULL;
    char *sa = w ? body_of(w, "NTSTATUS agx_wdisp_set_source_address(") : NULL;
    char *dpc = g ? body_of(g, "static VOID AgxDdiDpcRoutine(") : NULL;

    CHECK(vs && cp && th && vis && sa && dpc);
    CHECK(vs && strstr(vs, "agx_wdisp_copy(") == NULL && strstr(vs, "agx_disp_scanout") == NULL && strstr(vs, "agx_fb_fill") == NULL);
    CHECK(vs && strstr(vs, "DxgkCbSynchronizeExecution(") != NULL && strstr(vs, "DxgkCbQueueDpc") == NULL);
    CHECK(th && strstr(th, "DxgkCbNotifyInterrupt(") != NULL && strstr(th, "DxgkCbQueueDpc(") != NULL);
    CHECK(cp && strstr(cp, "KeSetPriorityThread(KeGetCurrentThread(), AGX_WDISP_COPY_PRIO)") != NULL);
    CHECK(cp && strstr(cp, "agx_disp_pace_due(") != NULL && strstr(cp, "agx_disp_pace_done(") != NULL && strstr(cp, "agx_wdisp_copy(") != NULL);
    CHECK(w && strstr(w, "#define AGX_WDISP_COPY_PRIO 6") != NULL);
    CHECK(vis && strstr(vis, "agx_fb_fill") == NULL && strstr(vis, "agx_log") != NULL);
    CHECK(sa && strstr(sa, "agx_log") == NULL && strstr(sa, "agx_crumb") == NULL); /* any IRQL up to DIRQL: the latch only */
    CHECK(dpc && strstr(dpc, "if (a->g.dev.rtkit != NULL) {") != NULL);
    free(dpc);
    free(sa);
    free(vis);
    free(th);
    free(cp);
    free(vs);
    free(g);
    free(w);
}

/* DISPLAY.md 8 (050): 048 bugchecked 0x113 P1 0x1c in dxgkrnl SetRotationSupport: a path-independent-rotation driver (DDI >= 0x4003) must report Offset0 on its primary
 * path. No host build has a VidPN interface, so the support words the cofunc path passes to pfnUpdatePathSupportInfo are pinned in the text: Identity + Offset0 for
 * rotation, Identity for scaling, nothing else; the call is skipped on a scaling or rotation pivot. */
static void check_path_support(const char *body, const char *fn)
{
    const char *bits[] = {"Rotate90", "Rotate180", "Rotate270", "Offset90", "Offset180", "Offset270", "Centered", "Stretched", "AspectRatioCenteredMax", "Custom"};
    unsigned i;

    CHECK(body != NULL);
    if (!body) {
        fprintf(stderr, "  %s not found\n", fn);
        return;
    }
    CHECK(strstr(body, "RtlZeroMemory(&local.ContentTransformation.RotationSupport") != NULL);
    CHECK(strstr(body, "RtlZeroMemory(&local.ContentTransformation.ScalingSupport") != NULL);
    CHECK(strstr(body, "local.ContentTransformation.RotationSupport.Identity = 1;") != NULL);
    CHECK(strstr(body, "local.ContentTransformation.RotationSupport.Offset0 = 1;") != NULL);
    CHECK(strstr(body, "local.ContentTransformation.ScalingSupport.Identity = 1;") != NULL);
    for (i = 0; i < sizeof(bits) / sizeof(bits[0]); i++) {
        char needle[96];
        snprintf(needle, sizeof(needle), "Support.%s =", bits[i]);
        CHECK(strstr(body, needle) == NULL);
    }
    CHECK(strstr(body, "pfnUpdatePathSupportInfo(top, &local)") != NULL);
}

TEST(disp_050_path_support_reports_identity_and_offset0) {
    char *w = slurp("../../win/gpu/agxkmd/wddm/agx_wdisp.c");
    char *o = slurp("../../win/gpu/agxkmd/dod/agx_dod.c");
    char *ws = w ? body_of(w, "static NTSTATUS agx_wdisp_path_support(") : NULL;
    char *os = o ? body_of(o, "static NTSTATUS agxdod_path_support(") : NULL;
    char *ec = w ? body_of(w, "NTSTATUS agx_wdisp_enum_cofunc(") : NULL;

    check_path_support(ws, "agx_wdisp_path_support");
    check_path_support(os, "agxdod_path_support");
    CHECK(ec && strstr(ec, "if (pt != D3DKMDT_EPT_SCALING && pt != D3DKMDT_EPT_ROTATION)\n        st = agx_wdisp_path_support(h, vif);") != NULL);
    CHECK(w && strstr(w, "MinimumVSyncFreq =") == NULL); /* V1 VidPN interface: dxgkrnl's {-1,-1} must stay (0x113 P1 7) */
    CHECK(w && strstr(w, "VSyncFreqDivider =") == NULL); /* wired panel: the divider stays 0 */
    free(ec);
    free(os);
    free(ws);
    free(o);
    free(w);
}

/* DISPLAY.md 8 (052): 050 bugchecked 0x3B in dxgmms2 AddDmaBufferToPool+0x74c: the CDD's GPU-VA GDI context got a privileged DMA pool with DmaBufferSegmentSet 0 (contiguous memory, no
 * allocation) and dxgmms2 dereferenced the NULL allocation to commit its VA. VidMmInitDmaPool accepts only aperture segments in the set and we have none, so the GDI context is made non-VA
 * (GraphicsDrivers\DisableGdiContextGpuVa, read by DXGADAPTER::ReadConfig at each adapter start), a VA one is refused by name, and its buffers are completed by the physical SubmitCommand. */
TEST(disp_052_gdi_context_is_not_gpu_va_and_its_submissions_complete) {
    char *src = slurp(GLUE);
    char *cc = src ? body_of(src, "static NTSTATUS AgxDdiCreateContext(") : NULL;
    char *sc = src ? body_of(src, "static NTSTATUS AgxDdiSubmitCommand(") : NULL;
    const char *de = src ? strstr(src, "NTSTATUS DriverEntry(") : NULL;
    const char *gv = de ? strstr(de, "L\"DisableGdiContextGpuVa\"") : NULL;
    const char *dxi = de ? strstr(de, "DxgkInitialize(DriverObject") : NULL;
    const char *ref, *alloc;

    CHECK(cc != NULL && sc != NULL && de != NULL);
    if (!cc || !sc || !de) {
        free(sc);
        free(cc);
        free(src);
        return;
    }
    /* the value: 1 with the display DDIs registered, 0 otherwise, written before DxgkInitialize (dxgkrnl reads it per adapter start) */
    CHECK(gv != NULL && dxi != NULL && gv < dxi);
    CHECK(strstr(de, "ULONG disp_gdi = g_disp_registered ? 1u : 0u;") != NULL);
    CHECK(strstr(de, "ZwSetValueKey(h, &gval, 0, REG_DWORD, &disp_gdi, sizeof(disp_gdi))") != NULL);
    /* a VA GDI context is refused before anything is allocated (also before the StartMode 0 stub path) */
    ref = strstr(cc, "if (pCreateContext->Flags.GdiContext && pCreateContext->Flags.VirtualAddressing) {");
    alloc = strstr(cc, "ExAllocatePool2(");
    CHECK(ref != NULL && alloc != NULL && ref < alloc);
    CHECK(ref && strstr(ref, "return STATUS_NOT_SUPPORTED;") != NULL && strstr(ref, "return STATUS_NOT_SUPPORTED;") < alloc);
    /* a GDI context takes no render instance and no UMD private data; its ContextInfo: segment set 0, the 256-entry lists of d3dkmddi.h */
    CHECK(strstr(cc, "if (pCreateContext->Flags.GdiContext && !pCreateContext->Flags.SystemContext) {\n        /*") != NULL);
    CHECK(strstr(cc, "!pCreateContext->Flags.SystemContext && !pCreateContext->Flags.GdiContext && pCreateContext->PrivateDriverDataSize != 0") != NULL);
    CHECK(strstr(cc, "pCreateContext->ContextInfo.AllocationListSize = DXGK_ALLOCATION_LIST_SIZE_GDICONTEXT;") != NULL);
    CHECK(strstr(cc, "pCreateContext->ContextInfo.PatchLocationListSize = DXGK_ALLOCATION_LIST_SIZE_GDICONTEXT;") != NULL);
    {
        const char *g = strstr(cc, "    if (pCreateContext->Flags.GdiContext || (present_ctx && !c->stub)) {\n");
        const char *m = strstr(cc, "if (a->prm.ctx_mode & 4u)");
        CHECK(g != NULL && m != NULL && m < g && strstr(g, "pCreateContext->ContextInfo.DmaBufferSegmentSet = 0;") != NULL); /* after the CtxMode knobs: a knob cannot put a GDI pool in segment 1 */
    }
    /* the physical submit: a context without a render instance is completed at once; everything else stays NOT_IMPLEMENTED; no core call at DISPATCH_LEVEL */
    CHECK(strstr(sc, "((AGX_CONTEXT *)pSubmitCommand->hContext)->rc == NULL") != NULL && strstr(sc, "agx_wddm_complete_empty(a, pSubmitCommand->SubmissionFenceId") != NULL);
    CHECK(strstr(sc, "return STATUS_NOT_IMPLEMENTED;") != NULL && strstr(sc, "agx_gpu_submit") == NULL && strstr(sc, "agx_log(") == NULL);
    free(sc);
    free(cc);
    free(src);
}

/* KFIX.md: the first Blt Present of a GPU-VA application context bugchecked 0x3B in dxgmms2 AddDmaBufferToPool (rva bf5e8, +0x74c): dxgkrnl's AcquireDmaBuffer builds that context's DMA
 * pool lazily, a VA pool (flag 0x10) needs a VIDMM_ALLOC from DmaBufferSegmentSet and VidMmInitDmaPool takes only aperture segments there (none here). The UMD presents Blts on a non-VA
 * context (pfnCreateContextCb): it gets the CDD's privileged contiguous pool, no render instance (no slot of the two), the GDI ContextInfo, and its buffers complete in the physical submit. */
TEST(kfix_non_va_app_context_is_a_blt_present_context) {
    char *src = slurp(GLUE);
    char *cc = src ? body_of(src, "static NTSTATUS AgxDdiCreateContext(") : NULL;
    const char *def, *br, *slot, *info, *knob;

    CHECK(cc != NULL);
    if (!cc) {
        free(src);
        return;
    }
    def = strstr(cc, "const _Bool present_ctx = agx_wddm_gpummu_flag(a) && !pCreateContext->Flags.SystemContext && !pCreateContext->Flags.GdiContext && !pCreateContext->Flags.VirtualAddressing;");
    br = strstr(cc, "} else if (present_ctx) {\n        c->rc = NULL;\n        c->kind = AGX_CTXK_PRESENT;");
    slot = strstr(cc, "agx_wddm_ctx_slot(a, c)");
    info = strstr(cc, "if (pCreateContext->Flags.GdiContext || (present_ctx && !c->stub)) {");
    knob = strstr(cc, "if (a->prm.ctx_mode & 4u)");
    CHECK(def != NULL && br != NULL && slot != NULL && def < br && br < slot); /* decided before the slot is taken */
    CHECK(info != NULL && knob != NULL && knob < info && strstr(info, "pCreateContext->ContextInfo.DmaBufferSegmentSet = 0;") != NULL);
    CHECK(strstr(cc, "if (!present_ctx && !pCreateContext->Flags.SystemContext && !pCreateContext->Flags.GdiContext && pCreateContext->PrivateDriverDataSize != 0)") != NULL); /* no agx_ctx_priv check */
    CHECK(strstr(src, "#define AGX_CTXK_PRESENT 4u") != NULL);
    free(cc);
    free(src);
}

/* DISPLAY.md 8 (055): DMA_COMPLETED stays in fence order (dxgmms2 VidSchiVerifyDriverReportedFenceId: an id below the last completed one is bugcheck 0x119 P1 1), the queued empty request has no
 * blob and every blob free tolerates that, the display-only branch replaces DxgkInitialize only with DisplayMode 1 + DisplayOnly 1, and the GDI present maintains the cache of what it copies */
TEST(disp_055_fence_order_display_only_and_present_cache) {
    char *src = slurp(GLUE);
    char *eo = src ? body_of(src, "static BOOLEAN agx_wddm_empty_in_order(AGX_ADAPTER *a, UINT fence, UINT node, UINT engine, HANDLE ctx, const char *kind)\n{") : NULL;
    char *sc = src ? body_of(src, "static NTSTATUS AgxDdiSubmitCommand(") : NULL;
    char *sv = src ? body_of(src, "static NTSTATUS AgxDdiSubmitCommandVirtual(") : NULL;
    char *th = src ? body_of(src, "static VOID agx_wddm_sq_thread(") : NULL;
    const char *de = src ? strstr(src, "NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)\n{") : NULL;
    char *wd = slurp(WDISP_SRC);
    char *pr = wd ? body_of(wd, "NTSTATUS agx_wdisp_present(") : NULL;

    CHECK(eo != NULL && sc != NULL && sv != NULL && th != NULL && de != NULL && pr != NULL);
    if (eo && sc && sv && th && de && pr) {
        const char *p, *q, *dod, *dxi;
        /* queued only behind something: a queued / running request or one being reported, under the queue lock; blob NULL */
        CHECK(strstr(eo, "if (!a->fence_order)\n        return FALSE;") != NULL);
        CHECK(strstr(eo, "behind = (a->sq.n != 0 || a->sq_rep != 0) ? TRUE : FALSE;") != NULL);
        CHECK(strstr(eo, "agx_subq_push(&a->sq, fence, node, engine, ctx, NULL, 0);") != NULL);
        /* both empty paths ask first, then complete at once only when not queued */
        p = strstr(sc, "agx_wddm_empty_in_order(");
        q = strstr(sc, "agx_wddm_complete_empty(");
        CHECK(p != NULL && q != NULL && p < q);
        p = strstr(sv, "agx_wddm_empty_in_order(");
        q = strstr(sv, "agx_wddm_complete_empty(");
        CHECK(p != NULL && q != NULL && p < q);
        /* the thread: no core call for an empty request, sq_rep set with the release and cleared after the report */
        CHECK(strstr(th, "if (rq.blob == NULL)\n                st = AGX_OK;") != NULL);
        p = strstr(th, "a->sq_rep = 1;");
        q = strstr(th, "a->sq_rep = 0;");
        CHECK(p != NULL && q != NULL && p < q && (strstr(p, "agx_wddm_report(a, rq.fence, rq.node, rq.engine);") != NULL && strstr(p, "agx_wddm_report(a, rq.fence, rq.node, rq.engine);") < q));
        /* no plain free of a queue blob is left */
        CHECK(strstr(src, "ExFreePoolWithTag(rq.blob") == NULL && strstr(src, "ExFreePoolWithTag(a->sq.r[") == NULL);
        /* fence_order per start: the display on, or FenceInOrder */
        CHECK(strstr(src, "a->fence_order = (a->disp.on || a->prm.fence_in_order) ? TRUE : FALSE;") != NULL);
        /* display-only: only inside g_disp_registered && (display_only or StartMode 0, 058), and it returns before DxgkInitialize */
        dod = strstr(de, "if (g_disp_registered && (prm.display_only || prm.start_mode == 0)) {");
        dxi = strstr(de, "st = DxgkInitialize(DriverObject, RegistryPath, &init);");
        CHECK(dod != NULL && dxi != NULL && dod < dxi && strstr(dod, "return st;") < dxi);
        /* the present: source invalidated before the blit, destination cleaned after */
        p = strstr(pr, "KeInvalidateRangeAllCaches(sp + ");
        q = strstr(pr, "agx_fb_blit(");
        CHECK(p != NULL && q != NULL && p < q && strstr(q, "KeInvalidateRangeAllCaches(dp + ") != NULL);
    }
    free(pr);
    free(wd);
    free(th);
    free(sv);
    free(sc);
    free(eo);
    free(src);
}

/* DISPLAY.md 8 (057): the display-only start inside agxkmd reports the same panel as the full path: an INTERNAL child, the GOP's EDID through QueryDeviceDescriptor, and the EDID's
 * 60 Hz signal (line for line agx_wdisp_fill_signal) in every target and monitor mode; 055 on hardware had none of it (Generic Monitor, 1 Hz, 100 % scale) */
TEST(disp_057_display_only_panel_is_the_full_paths_panel) {
    char *src = slurp(DOD_SRC);
    char *wdod = slurp(WDOD_SRC);
    char *wd = slurp(WDISP_SRC);
    char *fs = src ? body_of(src, "static void agxdod_fill_signal(") : NULL;
    char *sd = src ? body_of(src, "static NTSTATUS AgxDodStartDevice(") : NULL;
    char *cr = src ? body_of(src, "static NTSTATUS AgxDodQueryChildRelations(") : NULL;
    char *dd = src ? body_of(src, "static NTSTATUS AgxDodQueryDeviceDescriptor(") : NULL;
    char *rm = src ? body_of(src, "static NTSTATUS AgxDodRecommendMonitorModes(") : NULL;
    char *ot = src ? body_of(src, "static NTSTATUS agxdod_offer_target_mode(") : NULL;
    char *wfs = wd ? body_of(wd, "static void agx_wdisp_fill_signal(") : NULL;

    CHECK(wdod != NULL && fs != NULL && sd != NULL && cr != NULL && dd != NULL && rm != NULL && ot != NULL && wfs != NULL);
    if (wdod && fs && sd && cr && dd && rm && ot && wfs) {
        static const char *const sig[] = {
            "TotalSize.cx = %s->tim.htotal;", "TotalSize.cy = %s->tim.vtotal;", "ActiveSize.cx = %s->tim.w;", "ActiveSize.cy = %s->tim.h;", "VSyncFreq.Numerator = %s->tim.hz;",
            "VSyncFreq.Denominator = 1;", "HSyncFreq.Numerator = %s->tim.hsync_hz;", "HSyncFreq.Denominator = 1;", "PixelRate = (SIZE_T)%s->tim.pixel_hz;",
            "ScanLineOrdering = D3DDDI_VSSLO_PROGRESSIVE;",
        };
        const char *panel = strstr(src, "#define AGXDOD_PANEL 1");
        const char *emb = strstr(src, "#ifdef AGXDOD_EMBEDDED");
        const char *p, *q;
        char line[128];
        size_t i;

        /* the panel branch is the embedded one, and agx_wdod.c builds it */
        CHECK(emb != NULL && panel != NULL && emb < panel && strstr(emb, "#else") > panel);
        CHECK(strstr(wdod, "#define AGXDOD_EMBEDDED 1") != NULL && strstr(wdod, "#define AGXDOD_EMBEDDED 1") < strstr(wdod, "#include \"../dod/agx_dod.c\""));
        /* the signal: the full path's lines, in the panel branch, before its #else */
        p = strstr(fs, "#ifdef AGXDOD_PANEL");
        q = p ? strstr(p, "#else") : NULL;
        CHECK(p != NULL && q != NULL);
        for (i = 0; p && q && i < sizeof(sig) / sizeof(sig[0]); i++) {
            const char *f;
            snprintf(line, sizeof(line), sig[i], "d");
            CHECK(strstr(wfs, line) != NULL);
            snprintf(line, sizeof(line), sig[i], "a");
            f = strstr(p, line);
            CHECK(f != NULL && f < q);
        }
        /* the monitor modes use it; the target modes take the unspecified signal since 062 (disp_062) */
        CHECK(strstr(ot, "agxdod_fill_target_signal(a, &mode->VideoSignalInfo);") != NULL && strstr(rm, "agxdod_fill_signal(a, &m->VideoSignalInfo);") != NULL);
        /* start: the 60 Hz timing (fail-closed) and the GOP EDID before the framebuffer is mapped */
        p = strstr(sd, "agx_disp_timing(&a->tim, m.width, m.height, AGX_DISP_HZ) != AGX_OK");
        q = strstr(sd, "agx_edid_build(a->edid, m.width, m.height, AGX_DISP_PPI_MILLI)");
        CHECK(p != NULL && q != NULL && p < q && q < strstr(sd, "MmMapIoSpaceEx("));
        /* the child: INTERNAL, always connected, in the panel branch */
        p = strstr(cr, "#ifdef AGXDOD_PANEL");
        CHECK(p != NULL && strstr(p, "InterfaceTechnology = D3DKMDT_VOT_INTERNAL;") < strstr(p, "#else") && strstr(cr, "HpdAwareness = HpdAwarenessAlwaysConnected;") != NULL);
        /* the descriptor: the EDID bytes with the offset / length paging of the full path */
        CHECK(strstr(dd, "RtlCopyMemory(DeviceDescriptor->DescriptorBuffer, a->edid + DeviceDescriptor->DescriptorOffset, n);") != NULL);
        CHECK(strstr(dd, "return STATUS_MONITOR_NO_MORE_DESCRIPTOR_DATA;") != NULL && strstr(dd, "n = DeviceDescriptor->DescriptorLength;") != NULL);
    }
    free(wfs);
    free(ot);
    free(rm);
    free(dd);
    free(cr);
    free(sd);
    free(fs);
    free(wd);
    free(wdod);
    free(src);
}

/* DISPLAY.md 8 (058): dwmcore's fail-fast 0x889800b0 is D3D11CreateDevice failing on the adapter that owns the output. StartMode 0 with DisplayMode 1 takes the display-only table (DWM on WARP
 * through dxgkrnl's pairing), and the full path reads its DX11 UMD slot before the display starts, read-only (no registry write, the start goes on) */
TEST(disp_058_dwm_gets_a_d3d11_device) {
    char *src = slurp(GLUE);
    const char *de = src ? strstr(src, "NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)\n{") : NULL;
    char *uc = src ? body_of(src, "static void agx_wddm_disp_umd_check(PDEVICE_OBJECT pdo)\n{") : NULL;
    char *sd = src ? body_of(src, "static NTSTATUS AgxDdiStartDevice(") : NULL;

    CHECK(de != NULL && uc != NULL && sd != NULL);
    if (de && uc && sd) {
        const char *dod = strstr(de, "if (g_disp_registered && (prm.display_only || prm.start_mode == 0)) {");
        const char *dxi = strstr(de, "st = DxgkInitialize(DriverObject, RegistryPath, &init);");
        const char *full = strstr(de, "if (g_disp_registered) {");
        const char *chk = strstr(sd, "agx_wddm_disp_umd_check(info.PhysicalDeviceObject);");
        const char *ws = strstr(sd, "status = agx_wdisp_start(");

        /* the routing: after the full table is filled, before DxgkInitialize, and it returns */
        CHECK(dod != NULL && dxi != NULL && full != NULL && full < dod && dod < dxi && strstr(dod, "st = agx_wdod_driver_entry(DriverObject, RegistryPath);") < dxi);
        CHECK(strstr(dod, "return st;") < dxi);
        /* the check: inside the display branch, before the display starts; it reads the driver key and decides with the pure helper */
        CHECK(chk != NULL && ws != NULL && chk < ws && strstr(sd, "if (g_disp_registered && a->prm.display_mode) {") < chk);
        CHECK(strstr(uc, "IoOpenDeviceRegistryKey(pdo, PLUGPLAY_REGKEY_DRIVER, KEY_READ, &h);") != NULL);
        CHECK(strstr(uc, "agx_disp_dx11_on12((const uint16_t *)v->Data, n)") != NULL);
        CHECK(strstr(uc, "ZwSetValueKey") == NULL && strstr(uc, "return STATUS") == NULL && strstr(uc, "KEY_WRITE") == NULL);
    }
    free(sd);
    free(uc);
    free(src);
}

/* DISPLAY.md 8 (060): with the 057 panel (EDID OBT3456) the DOD never committed: the CCD database holds the OBT3456 mode of the full path (A8R8G8B8, SRGB) and the DOD accepted only the
 * POST record's X8R8G8B8 with its exact stride. The source check takes both 32 bpp layouts, the offer leads with the full path's mode, and every display DDI of the table leaves an exit crumb
 * with a flush (PresentDisplayOnly: first 5, every 300th) */
TEST(disp_060_dod_takes_the_stored_panel_mode_and_logs_every_exit) {
    char *src = slurp(DOD_SRC);
    char *sp = src ? body_of(src, "static BOOLEAN agxdod_source_mode_is_post(") : NULL;
    char *fs = src ? body_of(src, "static void agxdod_fill_source_mode(") : NULL;
    char *os = src ? body_of(src, "static NTSTATUS agxdod_offer_source_mode(") : NULL;
    char *pr = src ? body_of(src, "static NTSTATUS AgxDodDdiPresentDisplayOnly(") : NULL;
    char *de = src ? body_of(src, "NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject") : NULL;
    static const char *const ddis[] = {
        "IsSupportedVidPn", "RecommendFunctionalVidPn", "EnumVidPnCofuncModality", "CommitVidPn", "SetVidPnSourceVisibility",
        "PresentDisplayOnly", "RecommendMonitorModes", "QueryDeviceDescriptor", "QueryChildStatus",
    };
    size_t i;

    CHECK(sp != NULL && fs != NULL && os != NULL && pr != NULL && de != NULL);
    if (sp && fs && os && pr && de) {
        const char *a8, *x8;

        /* the source check: either layout, no stride or exact-format compare */
        CHECK(strstr(sp, "agxdod_fmt_ok(g->PixelFormat)") != NULL);
        CHECK(strstr(sp, "g->Stride ==") == NULL && strstr(sp, "== a->mode.fmt") == NULL);
        CHECK(strstr(src, "return f == D3DDDIFMT_A8R8G8B8 || f == D3DDDIFMT_X8R8G8B8;") != NULL);
        /* the offer: the full path's mode first (A8R8G8B8, SRGB), the POST layout second and optional */
        CHECK(strstr(fs, "g->ColorBasis = D3DKMDT_CB_SRGB;") != NULL && strstr(fs, "g->PixelFormat = fmt;") != NULL);
        a8 = strstr(os, "agxdod_fill_source_mode(a, mode, D3DDDIFMT_A8R8G8B8);");
        x8 = strstr(os, "agxdod_fill_source_mode(a, mode, D3DDDIFMT_X8R8G8B8);");
        CHECK(a8 != NULL && x8 != NULL && a8 < x8 && strstr(x8, "pfnAssignSourceModeSet") != NULL);
        /* every display DDI goes through its exit wrapper, and each wrapper calls the DDI and logs */
        for (i = 0; i < sizeof(ddis) / sizeof(ddis[0]); i++) {
            char needle[160], sig[160], call[96];
            char *w;

            snprintf(needle, sizeof(needle), "init.DxgkDdi%s = AgxDodDdi%s;", ddis[i], ddis[i]);
            CHECK(strstr(de, needle) != NULL);
            snprintf(sig, sizeof(sig), "static NTSTATUS AgxDodDdi%s(", ddis[i]);
            w = body_of(src, sig);
            CHECK(w != NULL);
            if (!w)
                continue;
            snprintf(call, sizeof(call), "= AgxDod%s(", ddis[i]);
            CHECK(strstr(w, call) != NULL);
            CHECK(strstr(w, "AGXDOD_EXIT(\"dod ") != NULL || strstr(w, "agxdod_flush(") != NULL);
            free(w);
        }
        /* the present crumb: first 5 calls, every 300th, failures capped */
        CHECK(strstr(pr, "(n <= 5 || n % 300 == 0)") != NULL && strstr(pr, "InterlockedIncrement(&fails) <= 16") != NULL && strstr(pr, "agxdod_flush(") != NULL);
        /* the exit flush is in the macro the wrappers use */
        CHECK(strstr(src, "agxdod_flush(why);") != NULL);
    }
    free(de);
    free(pr);
    free(os);
    free(fs);
    free(sp);
    free(src);
}

/* DISPLAY.md 8 (062): 060 on hardware: EnumCofunc -> 0xC01E030A (STATUS_GRAPHICS_INVALID_FREQUENCY) from the target offer. dxgkrnl 28000 AddModeImpl (rva 0x35f140) refuses a
 * specified VSync in a target mode on a display-only adapter. The target mode carries every frequency unspecified (as 055 and BDD); the monitor modes keep the EDID's 60 Hz */
TEST(disp_062_dod_target_mode_has_unspecified_frequencies) {
    char *src = slurp(DOD_SRC);
    char *ts = src ? body_of(src, "static void agxdod_fill_target_signal(") : NULL;
    char *ot = src ? body_of(src, "static NTSTATUS agxdod_offer_target_mode(") : NULL;
    char *rm = src ? body_of(src, "static NTSTATUS AgxDodRecommendMonitorModes(") : NULL;
    static const char *const sig[] = {
        "VSyncFreq.Numerator = D3DKMDT_FREQUENCY_NOTSPECIFIED;", "VSyncFreq.Denominator = D3DKMDT_FREQUENCY_NOTSPECIFIED;",
        "HSyncFreq.Numerator = D3DKMDT_FREQUENCY_NOTSPECIFIED;", "HSyncFreq.Denominator = D3DKMDT_FREQUENCY_NOTSPECIFIED;",
        "PixelRate = D3DKMDT_FREQUENCY_NOTSPECIFIED;", "TotalSize.cx = a->mode.width;", "TotalSize.cy = a->mode.height;", "ActiveSize = s->TotalSize;",
        "ScanLineOrdering = D3DDDI_VSSLO_PROGRESSIVE;",
    };
    size_t i;

    CHECK(ts != NULL && ot != NULL && rm != NULL);
    if (ts && ot && rm) {
        for (i = 0; i < sizeof(sig) / sizeof(sig[0]); i++)
            CHECK(strstr(ts, sig[i]) != NULL);
        /* no timing field and no #ifdef: the same in both builds */
        CHECK(strstr(ts, "tim.") == NULL && strstr(ts, "#if") == NULL);
        /* the target offer uses it, never the 60 Hz signal; the monitor modes keep the 60 Hz signal */
        CHECK(strstr(ot, "agxdod_fill_target_signal(a, &mode->VideoSignalInfo);") != NULL && strstr(ot, "agxdod_fill_signal(") == NULL);
        CHECK(strstr(rm, "agxdod_fill_signal(a, &m->VideoSignalInfo);") != NULL);
    }
    free(rm);
    free(ot);
    free(ts);
    free(src);
}

TEST(ddi_no_new_code_waits_or_touches_hardware) {
    char *src = slurp(GLUE);
    /* the whole S1-H2-INIT4 section, between its banner and DriverEntry */
    const char *s = src ? strstr(src, "dxgkrnl required-DDI slots (S1-H2-INIT4") : NULL;
    const char *e = src ? strstr(src, "DRIVER_INITIALIZE DriverEntry;") : NULL;

    CHECK(src != NULL && s != NULL && e != NULL && s < e);
    {
        size_t n = (size_t)(e - s);
        char *sec = malloc(n + 1);

        memcpy(sec, s, n);
        sec[n] = 0;
        {
            static const char *const banned[] = {
                "KeDelayExecutionThread", "KeStallExecutionProcessor",
                "WRITE_REGISTER", "WRITE_PORT", "READ_REGISTER", "READ_PORT",
                "MmIo", "HalWrite", "rtkit", /* the fills never touch the RTKit/ASC path */
            };
            CHECK(none_of(sec, banned, sizeof(banned) / sizeof(banned[0])));
        }
        free(sec);
    }
    free(src);
}

/* ---- H2-INIT6 black-panel fix: the caps shape and the INF class (the built-binary half is
 * tests/agxkmd_host/check_init6_caps.sh; the display-touch guard is check_init6_display_guard.sh) ---- */

TEST(init6_caps_set_hybrid_discrete_and_keep_compute_only_zero) {
    char *src = slurp(GLUE);
    char *b = body_of(src, "static NTSTATUS agx_wddm_query_drivercaps");
    char *p = slurp("../../win/gpu/agxkmd/wddm/agx_wddm_aux.c");

    CHECK(b != NULL);
    CHECK(p != NULL);
    free(src);
    if (!b || !p) {
        free(b);
        free(p);
        return;
    }
    /* M1: the caps are parameter-driven. Defaults (agx_params_read): HybridDiscrete 0 (M1 hang hunt: 1 stopped the adapter after DRIVERCAPS in WinPE), ComputeOnly 0 (no MCDM), DdiVersion = DXGKDDI_INTERFACE_VERSION = WDDM3_0; the WDDMVersion
     * of the caps follows the claimed DdiVersion; no GpuMmu / IoMmu / VidPn / flip caps are set (render-only, physical addressing) */
    CHECK(strstr(b, "c.HybridDiscrete = a->prm.hybrid_discrete ? 1 : 0;") != NULL);
    CHECK(strstr(b, "c.MiscCaps.ComputeOnly = a->prm.compute_only ? 1 : 0;") != NULL);
    CHECK(strstr(b, "c.WDDMVersion = agx_wddm_caps_version(a->prm.ddi_version);") != NULL);
    CHECK(strstr(b, "ComputeOnly = 1") == NULL);
    /* m1b: GpuMmuSupported is set only inside the MemModel 1 / 2 branch (registry MemModel, default 0 = physical addressing, caps zero as before); IoMmu never */
    CHECK(strstr(b, "IoMmuSupported") == NULL && strstr(b, "MemoryManagementCaps") != NULL);
    CHECK(strstr(b, "GpuMmuSupported") != NULL && strstr(b, "if (agx_wddm_gpummu_flag(a)) {") != NULL && strstr(b, "if (agx_wddm_gpummu_flag(a)) {") < strstr(b, "GpuMmuSupported"));
    CHECK(strstr(b, "RtlZeroMemory(&c, sizeof(c));") != NULL);
    CHECK(strstr(p, "p->hybrid_discrete = 0;") != NULL && strstr(p, "p->compute_only = 0;") != NULL && strstr(p, "p->ddi_version = 0xE003;") != NULL);
    free(p);
    free(b);
}

TEST(init6_start_device_keeps_zero_sources_and_children) {
    char *src = slurp(GLUE);

    CHECK(src != NULL);
    if (src) {
        /* both the normal start and the init-probe start stay render-only: no source, no child */
        CHECK(strstr(src, "*NumberOfVideoPresentSources = 0;") != NULL);
        CHECK(strstr(src, "*NumberOfChildren = 0;") != NULL);
    }
    free(src);
}

TEST(init6_inf_stays_display_class_without_umd_keys) {
    char *inf = slurp("../../win/gpu/agxkmd/agxkmd.inf");

    CHECK(inf != NULL);
    if (!inf)
        return;
    CHECK(strstr(inf, "Class") != NULL);
    if (strstr(inf, "Class") != NULL) {
        char *cls = strstr(inf, "Class");

        while (cls && strncmp(cls, "ClassGuid", 9) == 0)
            cls = strstr(cls + 1, "Class");
        CHECK(cls != NULL && strncmp(cls, "Class", 5) == 0 && strstr(cls, "=") != NULL);
        if (cls && strstr(cls, "=") != NULL) {
            const char *v = strchr(cls, '=') + 1;

            while (*v == ' ' || *v == '\t')
                v++;
            CHECK(strncmp(v, "Display", 7) == 0);
        }
    }
    /* a render-only KMD has no user-mode driver and names no installed display drivers */
    CHECK(strstr(inf, "UserModeDriverName") == NULL);
    CHECK(strstr(inf, "InstalledDisplayDrivers") == NULL);
    free(inf);
}

/* DISPLAY.md 10 (068): stage 2B on the display-only path. DisplayMode 1 keeps the 062 table and the synchronous present (DisplayAsyncPresent 0); only DisplayMode 2 registers
 * ControlInterrupt + GetScanLine; the present hands a frame to the worker only with a live worker, and the worker unlocks the MDL and reports the progress; a buffer still
 * mapped by the monitor is never freed; every stop path and the bugcheck screen put the boot framebuffer back first; the present flushes the crumb file only at the first 5
 * presents and on failures (owner, 062 fullscreen video froze). */
#define AUX_SRC "../../win/gpu/agxkmd/wddm/agx_wddm_aux.c"
#define WFLIP_SRC "../../win/gpu/agxkmd/wddm/agx_wflip.c"
TEST(disp_068_dod_flips_only_in_display_mode_2) {
    char *src = slurp(DOD_SRC), *glue = slurp(GLUE), *aux = slurp(AUX_SRC), *wf = slurp(WFLIP_SRC);
    char *de = src ? body_of(src, "NTSTATUS DriverEntry(") : NULL;
    char *pr = src ? body_of(src, "static NTSTATUS AgxDodPresentDisplayOnly(") : NULL;
    char *wk = src ? body_of(src, "static VOID agxdod_worker(") : NULL;
    char *um = src ? body_of(src, "static void agxdod_2b_unmap(") : NULL;
    char *tr = src ? body_of(src, "static void agxdod_target_refresh(") : NULL;
    char *rel = src ? body_of(src, "static NTSTATUS AgxDodStopDeviceAndReleasePostDisplayOwnership(") : NULL;
    char *sde = src ? body_of(src, "static NTSTATUS AgxDodSystemDisplayEnable(") : NULL;
    char *pw = src ? body_of(src, "static NTSTATUS AgxDodDdiPresentDisplayOnly(") : NULL;
    char *st = src ? body_of(src, "static NTSTATUS AgxDodStartDevice(") : NULL;
    char *ft = wf ? body_of(wf, "static VOID ft_thread(") : NULL;

    CHECK(de && pr && wk && um && tr && rel && sde && pw && st && glue && aux && ft);
    if (de && pr && wk && um && tr && rel && sde && pw && st && glue && aux && ft) {
        const char *ci = strstr(de, "init.DxgkDdiControlInterrupt = AgxDodControlInterrupt;");
        const char *gate = strstr(de, "if (g_dodcfg.mode == 2u) {");

        /* the two vsync DDIs only inside the DisplayMode 2 block, after the 062 table */
        CHECK(gate && ci && gate < ci && strstr(de, "init.DxgkDdiGetScanLine = AgxDodGetScanLine;") > gate);
        CHECK(strstr(de, "init.DxgkDdiPresentDisplayOnly = AgxDodDdiPresentDisplayOnly;") < gate);
        /* 071: the target signal is specified exactly when ControlInterrupt is registered (dxgkrnl AddModeImpl: +0x2b8 = DxgkDdiControlInterrupt, 0x5d2 / 0x5f3), and the
         * target offer applies it after the 062 unspecified fill */
        CHECK(strstr(tr, "if (g_dodcfg.mode == 2u)\n        agxdod_fill_signal(a, s);") != NULL);
        CHECK(strstr(src, "g_dodcfg.target_hz") == NULL && strstr(src, "DisplayTargetHz") == NULL);
        {
            char *ot = body_of(src, "static NTSTATUS agxdod_offer_target_mode(");
            const char *f0 = ot ? strstr(ot, "agxdod_fill_target_signal(a, &mode->VideoSignalInfo);") : NULL;
            const char *f1 = ot ? strstr(ot, "agxdod_target_refresh(a, &mode->VideoSignalInfo);") : NULL;

            CHECK(f0 && f1 && f0 < f1 && f1 < strstr(ot, "st = tif->pfnAddMode(set, mode);"));
            free(ot);
        }
        /* the 2B start only with DisplayMode 2 or DisplayAsyncPresent 1; DisplayMode 1 defaults keep the 062 synchronous copy */
        CHECK(strstr(st, "if (g_dodcfg.mode == 2u || g_dodcfg.async)\n        agxdod_2b_start(a);") != NULL);
        CHECK(strstr(src, "} g_dodcfg = {1u, 0u, 0u, 3u, AGX_DFLIP_HOLD_AUTO, 0u, 1u, 6u, 100u, 0u, 1u, AGX_DFLIP_MARGIN_DEFAULT, 0u, 50u, AGXDOD_CP_MAX, 1u, 1u, 1u};") != NULL); /* 075: 3 buffers; 076: latch off, hardware pointer, vsync phase 25 %; 077: hold auto, gate 100 %; 080: flip cache 0; 083: direct 50 %, 3 copy helpers */
        /* the hand-off: a live worker and a free slot, then STATUS_PENDING; the worker frees the MDL and reports the progress */
        CHECK(strstr(pr, "if (a->async && a->wth && InterlockedCompareExchange(&a->job_full, 1, 0) == 0) {") != NULL);
        CHECK(strstr(pr, "return STATUS_PENDING;") != NULL);
        CHECK(strstr(wk, "MmUnlockPages(a->job.mdl);") && strstr(wk, "IoFreeMdl(a->job.mdl);") &&
              strstr(wk, "agxdod_notify(a, DXGK_INTERRUPT_DISPLAYONLY_PRESENT_PROGRESS, ok ? FALSE : TRUE);"));
        CHECK(strstr(src, "a->dxgk.DxgkCbNotifyDpc(a->dxgk.DeviceHandle);") != NULL);
        /* never free what the IOMMU maps */
        CHECK(strstr(um, "if (!a->mapped[i])\n            agx_wflip_buf_free(&a->buf[i]);") != NULL);
        CHECK(strstr(ft, "if (mapped[i])") && strstr(ft, "leaked on purpose"));
        /* stop and bugcheck: the boot framebuffer first */
        CHECK(strstr(rel, "agxdod_2b_stop(a);") && strstr(rel, "agxdod_2b_stop(a);") < strstr(rel, "agx_fb_fill("));
        CHECK(strstr(sde, "AGX_DFLIP_SLOT_BOOT") != NULL);
        /* the crumb flush of the present: first 5 and failures only */
        CHECK(strstr(pw, "if (n <= 5 || !NT_SUCCESS(st))\n            agxdod_flush(") != NULL);
        /* DisplayMode: 0, 1 or 2; DisplayFlipTest only with DisplayMode 0 */
        CHECK(strstr(aux, "p->display_mode = p->display_mode <= 3 ? p->display_mode : 0;") != NULL); /* 084: 3 = the full path with flips */
        CHECK(strstr(glue, "if (a->prm.display_mode == 0 && a->prm.display_flip_test) {") != NULL);
        CHECK(strstr(glue, "agx_wdod_config(prm.display_mode == 3 ? 2u : (unsigned)prm.display_mode,") &&
              strstr(glue, "agx_wdod_config(prm.display_mode == 3 ? 2u : (unsigned)prm.display_mode,") < strstr(glue, "st = agx_wdod_driver_entry(DriverObject, RegistryPath);"));
    }
    free(ft); free(st); free(pw); free(sde); free(rel); free(tr); free(um); free(wk); free(pr); free(de);
    free(wf); free(aux); free(glue); free(src);
}

/* 072 (DISPLAY.md 10.11): the 071 panel froze after flip 3. The present is bounded (frame budget, then LATE into the in-flight buffer), a flip in flight 500 ms ends 2B with a
 * logged reason from the worker's idle wake, a 2B end without the boot framebuffer keeps copying into the buffer the panel scans, seq_done never moves back, and the crumb file is
 * written by the worker / the ticker, never inside ControlInterrupt or under fmx. */
TEST(disp_072_dod_present_bounded_and_stall_watchdog) {
    char *src = slurp(DOD_SRC);
    char *fw = src ? body_of(src, "static void agxdod_post(") : NULL; /* 083: the post judges the flip in flight (no frame wait any more) */
    char *fr = src ? body_of(src, "static BOOLEAN agxdod_frame(") : NULL;
    char *wk = src ? body_of(src, "static VOID agxdod_worker(") : NULL;
    char *hk = src ? body_of(src, "static void agxdod_housekeep(") : NULL;
    char *tk = src ? body_of(src, "static BOOLEAN agxdod_take(") : NULL;
    char *off = src ? body_of(src, "static void agxdod_flip_off(") : NULL;
    char *ci = src ? body_of(src, "static NTSTATUS AgxDodControlInterrupt(") : NULL;
    char *bs = src ? body_of(src, "static void agxdod_2b_start(") : NULL;
    char *bt = src ? body_of(src, "static void agxdod_2b_stop(") : NULL;
    char *on = src ? body_of(src, "static BOOLEAN agxdod_on_ours(") : NULL;
    char *tick = src ? body_of(src, "static VOID agxdod_tick(") : NULL;

    CHECK(fw && fr && wk && hk && tk && off && ci && bs && bt && on && tick);
    if (fw && fr && wk && hk && tk && off && ci && bs && bt && on && tick) {
        /* 083: the post judges the flip in flight with the pure verdict (STALL / DEAD / FAIL end 2B) after a STATUS poll (no SPI needed); the present never waits for it */
        CHECK(strstr(fw, "agx_dflip_wait_judge(a->seq_want, (uint32_t)a->seq_done, (uint32_t)a->ev, now, a->t_show_us, now, 0, FALSE)") != NULL);
        CHECK(strstr(fw, "(void)agxdod_poll(a, FALSE);") != NULL && strstr(fw, "agxdod_flip_off(a, agx_dflip_wait_name(w));") != NULL);
        /* the frame: the ring learns the rectangles from the shadow take (078); the 068 100 ms give-up is gone from the frame path */
        CHECK(strstr(fr, "agxdod_shadow_take(a, j);") != NULL);
        CHECK(strstr(fr, "AGXDOD_FLIP_WAIT_MS") == NULL && strstr(fr, "agxdod_target(a, &dst, &pitch);") != NULL);
        /* the worker: an idle wake only in DisplayMode 2, housekeeping under fmx, the health line and the flush after it is released */
        CHECK(strstr(wk, "a->cfg_mode == 2u ? &hk : NULL") != NULL);
        {
            const char *acq = strstr(wk, "agxdod_housekeep(a);"), *rel = acq ? strstr(acq, "ExReleaseFastMutex(&a->fmx);") : NULL;
            const char *fl = strstr(wk, "agxdod_flush(\"dod 2B event\");");

            CHECK(acq && rel && fl && rel < fl && strstr(wk, "agxdod_health(a, a->flush_req);") > rel);
        }
        /* the watchdog: a stall, DEAD or FAIL with nothing presenting ends 2B with its reason */
        CHECK(strstr(hk, "w == AGX_DFLIP_WAIT_STALL || w == AGX_DFLIP_WAIT_DEAD || w == AGX_DFLIP_WAIT_FAIL") && strstr(hk, "agxdod_flip_off(a, agx_dflip_wait_name(w));"));
        CHECK(strstr(hk, "a->boot_tries < AGXDOD_BOOT_TRIES") != NULL);
        /* seq_done only forward */
        CHECK(strstr(tk, "InterlockedCompareExchange(&a->seq_done, (LONG)st->seq_done, old) == old") && strstr(tk, "agx_dflip_seq_ge((uint32_t)old, st->seq_done)"));
        CHECK(strstr(tk, "InterlockedExchange(&a->seq_done,") == NULL);
        /* 2B off without the boot framebuffer: the copies follow the panel */
        CHECK(strstr(off, "a->copy_slot = boot ? (uint8_t)AGX_DFLIP_SLOT_BOOT : agx_dflip_copy_slot((uint32_t)a->shown);") != NULL);
        CHECK(strstr(on, "a->cfg_mode == 2u && !a->flip && a->copy_slot < AGX_DFLIP_NBUF_MAX && a->mapped[a->copy_slot]") != NULL);
        /* no file write inside ControlInterrupt (dxgkrnl's vsync push lock); the worker writes it */
        CHECK(strstr(ci, "agxdod_flush") == NULL && strstr(ci, "a->flush_req = TRUE;") != NULL);
        /* the ticker only in DisplayMode 2, stopped by every stop path */
        CHECK(strstr(bs, "if (a->cfg_mode == 2u) {\n        agx_crumb_ticker_start();") != NULL);
        CHECK(strstr(bt, "agx_crumb_ticker_stop();") != NULL);
        /* the refresh tick polls only a flip in flight */
        CHECK(strstr(tick, "if (a->flip && agxdod_in_flight(a))\n        (void)agxdod_poll(a, TRUE);") != NULL);
    }
    free(tick); free(on); free(bt); free(bs); free(ci); free(off); free(tk); free(hk); free(wk); free(fr); free(fw); free(src);
}

/* 075 (DISPLAY.md 10.14): the frame never goes into a buffer the panel may still scan (ring pick + scan hold), the flip of a frame is posted after its present completed (and at the
 * next tick with the latch), the vsync timer is a one-shot re-armed on a fixed grid and stops re-arming before it is deleted, the clock runs at 1 ms while DisplayMode 2 runs. */
TEST(disp_075_dod_ring_hold_latch_and_vsync_grid) {
    char *src = slurp(DOD_SRC);
    char *fr = src ? body_of(src, "static BOOLEAN agxdod_frame(") : NULL;
    char *po = src ? body_of(src, "static void agxdod_post(") : NULL;
    char *wk = src ? body_of(src, "static VOID agxdod_worker(") : NULL;
    char *tick = src ? body_of(src, "static VOID agxdod_tick(") : NULL;
    char *tk = src ? body_of(src, "static BOOLEAN agxdod_take(") : NULL;
    char *bs = src ? body_of(src, "static void agxdod_2b_start(") : NULL;
    char *bt = src ? body_of(src, "static void agxdod_2b_stop(") : NULL;
    char *sh = src ? body_of(src, "static int64_t agxdod_show(") : NULL;
    char *fb = src ? body_of(src, "static void agxdod_frame_build(") : NULL;
    char *aux = slurp(AUX_SRC);

    CHECK(fr && po && wk && tick && tk && bs && bt && sh && aux && fb);
    if (fr && po && wk && tick && tk && bs && bt && sh && aux && fb) {
        /* 083: the build picks only a buffer writable now (the scan hold over), never sleeps for one */
        const char *pick = strstr(fb, "s = agx_dflip_ring_pick_now(&a->ring, agxdod_now_us(a), &free_at);");
        const char *blit = strstr(fb, "agx_dcur_build_ex(&a->ring, bv, a->stride, s,"); /* 078: the buffer from the shadow (080: with the written box) */

        CHECK(pick && blit && pick < blit && strstr(src, "agxdod_hold_wait") == NULL);
        CHECK(strstr(fr, "agxdod_show(") == NULL && strstr(fb, "agxdod_show(") == NULL); /* no flip from the frame: agxdod_post does it after the present completed */
        CHECK(strstr(po, "agx_dflip_post_rule(") && strstr(po, "agx_dflip_post_rule(") < strstr(po, "x0 = agxdod_show(a, s);"));
        {
            const char *nt = strstr(wk, "agxdod_notify(a, DXGK_INTERRUPT_DISPLAYONLY_PRESENT_PROGRESS,"), *p = strstr(wk, "agxdod_post(a);");
            const char *hk = strstr(wk, "agxdod_housekeep(a);");

            CHECK(nt && p && hk && nt < p && p < hk);
        }
        CHECK(strstr(tick, "if (a->tick_stop)\n        return;") < strstr(tick, "(void)ExSetTimer(Timer, -(LONGLONG)due, 0, NULL);"));
        CHECK(strstr(tick, "agx_dflip_tick_next(") != NULL);
        CHECK(strstr(bs, "ExAllocateTimer(agxdod_tick, a, EX_TIMER_HIGH_RESOLUTION);") && strstr(bs, "(void)ExSetTimer(a->tmr, -(LONGLONG)agx_dflip_period_100ns(a->hz), 0, NULL);"));
        CHECK(strstr(bs, "ExSetTimerResolution(10000, TRUE)") && strstr(bt, "ExSetTimerResolution(0, FALSE)"));
        CHECK(strstr(bt, "InterlockedExchange(&a->tick_stop, 1);") < strstr(bt, "ExDeleteTimer(a->tmr, TRUE, TRUE, NULL);"));
        CHECK(strstr(tk, "InterlockedExchange64(&a->t_done_qpc, agxdod_qpc());") != NULL);
        CHECK(strstr(sh, "agx_dflip_ring_posted(&a->ring, slot);") != NULL);
        CHECK(strstr(aux, "L\"DisplayFlipBuffers\"") && strstr(aux, "L\"DisplayFlipHold\"") && strstr(aux, "L\"DisplayFlipLatch\""));
        CHECK(strstr(aux, "p->display_flip_bufs = clampu(p->display_flip_bufs, 2, 4);") != NULL);
        CHECK(strstr(src, "agx_dflip_db_") == NULL);
    }
    free(fb); free(aux); free(sh); free(bt); free(bs); free(tk); free(tick); free(wk); free(po); free(fr); free(src);
}

/* 076 (DISPLAY.md 10.15): the hardware pointer of DisplayMode 2 and the vsync tick in phase with dxgkrnl's count. The caps are claimed only with the pointer buffers allocated; the
 * DDIs only store (PASSIVE, under cur_lk / cur_smx) and mark the pointer dirty; the tick (not the DDI) wakes the worker for a pointer frame, so pointer frames leave on the grid; a
 * DWM frame and a pointer frame draw through core/agx_dcur (the ring sees the composite damage); the pointer buffers are freed after the worker and the timer are gone. */
TEST(disp_076_dod_hw_pointer_and_vsync_phase) {
    char *src = slurp(DOD_SRC);
    char *qa = src ? body_of(src, "static NTSTATUS AgxDodQueryAdapterInfo(") : NULL;
    char *sp = src ? body_of(src, "static NTSTATUS AgxDodSetPointerPosition(") : NULL;
    char *ss = src ? body_of(src, "static NTSTATUS AgxDodSetPointerShape(") : NULL;
    char *tick = src ? body_of(src, "static VOID agxdod_tick(") : NULL;
    char *wk = src ? body_of(src, "static VOID agxdod_worker(") : NULL;
    char *fr = src ? body_of(src, "static BOOLEAN agxdod_frame(") : NULL;
    char *pf = src ? body_of(src, "static void agxdod_ptr_frame(") : NULL;
    char *bs = src ? body_of(src, "static void agxdod_2b_start(") : NULL;
    char *bt = src ? body_of(src, "static void agxdod_2b_stop(") : NULL;
    char *aux = slurp(AUX_SRC);
    char *glue = slurp(GLUE);

    CHECK(qa && sp && ss && tick && wk && fr && pf && bs && bt && aux && glue);
    if (qa && sp && ss && tick && wk && fr && pf && bs && bt && aux && glue) {
        CHECK(strstr(qa, "((const AGXDOD_ADAPTER *)hAdapter)->hwcur") && strstr(qa, "caps->MaxPointerWidth = AGX_DCUR_MAX;"));
        CHECK(strstr(bs, "if (a->cfg_mode == 2u && g_dodcfg.hwcur) {") && strstr(bs, "a->hwcur = (a->cur_next && a->cur_live && a->cur_draw && a->cst) ? TRUE : FALSE;"));
        CHECK(strstr(sp, "KeAcquireSpinLock(&a->cur_lk, &irql);") && strstr(sp, "KeSetEvent") == NULL && strstr(sp, "agx_dcur_draw") == NULL);
        CHECK(strstr(ss, "ExAcquireFastMutex(&a->cur_smx);") && strstr(ss, "agx_dcur_convert(") && strstr(ss, "a->cur_have = FALSE;"));
        CHECK(strstr(ss, "agx_dcur_convert(") < strstr(ss, "KeAcquireSpinLock(&a->cur_lk, &irql);")); /* the caller's pixels are read outside the spin lock */
        CHECK(strstr(tick, "if (a->hwcur && a->cur_dirty) {") && strstr(tick, "InterlockedExchange(&a->cur_tick, 1);"));
        CHECK(strstr(pf, "!a->cur_tick") && strstr(pf, "agx_dcur_build_ex(") && strstr(pf, "agx_dcur_move_in_place("));
        CHECK(strstr(pf, "t = agx_dflip_ring_pick_now(") && strstr(pf, "t = agx_dflip_ring_pick_now(") < strstr(pf, "agx_dcur_build_ex(")); /* 083: no hold sleep */
        CHECK(strstr(wk, "agxdod_ptr_frame(a);") && strstr(wk, "agxdod_ptr_frame(a);") < strstr(wk, "agxdod_post(a);"));
        CHECK(strstr(src, "agx_dcur_build_ex(&a->ring, bv, a->stride, s, a->shadow,") && strstr(fr, "agx_dcur_put_over(")); /* 083: the present's buffer in agxdod_frame_build */
        CHECK(strstr(bt, "agxdod_cur_free(a);") && strstr(bt, "ExDeleteTimer(a->tmr, TRUE, TRUE, NULL);") < strstr(bt, "agxdod_cur_free(a);") &&
              strstr(bt, "KeWaitForSingleObject(a->wth,") < strstr(bt, "agxdod_cur_free(a);"));
        CHECK(strstr(bs, "agx_dflip_tick_phase_anchor(") && strstr(bs, "if (a->vsync_phase < 100u) {"));
        CHECK(strstr(aux, "L\"DisplayHwCursor\"") && strstr(aux, "L\"DisplayVsyncPhase\"") && strstr(aux, "p->display_vsync_phase = clampu(p->display_vsync_phase, 0, 100);"));
        CHECK(strstr(aux, "p->display_flip_latch = 0;") && strstr(aux, "p->display_hw_cursor = 1;") && strstr(aux, "p->display_vsync_phase = 6;"));
        CHECK(strstr(glue, "agx_wdod_config2((unsigned)prm.display_hw_cursor, (unsigned)prm.display_vsync_phase);") <
              strstr(glue, "st = agx_wdod_driver_entry(DriverObject, RegistryPath);"));
    }
    free(glue); free(aux); free(bt); free(bs); free(pf); free(fr); free(wk); free(tick); free(ss); free(sp); free(qa); free(src);
}

/* 077 (DISPLAY.md 10.16): one flip at the display at a time. The gate goes to EL2 when the image latches (op 6), else the worker waits it out before the SHOW; the hold
 * follows the latch; a frame over the pending one is counted as coalesced; the pace queue line; DisplayFlipGate in the registry and config3 before the DOD entry. */
TEST(disp_077_dod_one_flip_at_the_display) {
    char *src = slurp(DOD_SRC);
    char *bs = src ? body_of(src, "static void agxdod_2b_start(") : NULL;
    char *po = src ? body_of(src, "static void agxdod_post(") : NULL;
    char *fr = src ? body_of(src, "static BOOLEAN agxdod_frame(") : NULL;
    char *pf = src ? body_of(src, "static void agxdod_ptr_frame(") : NULL;
    char *pc = src ? body_of(src, "static void agxdod_pace(") : NULL;
    char *aux = slurp(AUX_SRC);
    char *glue = slurp(GLUE);

    CHECK(bs && po && fr && pf && pc && aux && glue);
    if (bs && po && fr && pf && pc && aux && glue) {
        CHECK(strstr(bs, "if (a->probe.caps & AGX_DFLIP_CAP_LATCH) {") && strstr(bs, "agx_wflip_call(AGX_DFLIP_OP_GATE, arg, r);"));
        CHECK(strstr(bs, "a->el2_latch = a->gate_us ? TRUE : FALSE;"));
        CHECK(strstr(bs, "agx_wflip_call(AGX_DFLIP_OP_GATE, arg, r);") < strstr(bs, "a->hold_periods = agx_dflip_hold_periods(g_dodcfg.hold, a->el2_latch && !a->grid ? 1 : 0, a->gate_us);"));
        CHECK(strstr(po, "if (!a->el2_latch && a->gate_us && a->t_done_qpc) {") && strstr(po, "agx_dflip_gate_left(") < strstr(po, "x0 = agxdod_show(a, s);"));
        CHECK(strstr(po, "agxdod_in_flight(a) ? 1 : 0)") && strstr(po, "if (pr == AGX_DFLIP_POST_FLIP) {") < strstr(po, "x0 = agxdod_show(a, s);")); /* never a second flip while one is not displayed */
        CHECK(strstr(src, "if (s == a->ring.pending) {\n        a->coalesced++;") != NULL); /* 083: in agxdod_frame_build */
        CHECK(strstr(pf, "if (t == a->ring.pending)\n            a->cur_merged++;") != NULL);
        CHECK(strstr(pc, "pace %lu queue: latch %s, gate %lu us, depth max %lu, dcp held max %ld") != NULL);
        CHECK(strstr(aux, "L\"DisplayFlipGate\"") && strstr(aux, "p->display_flip_gate = 100;") && strstr(aux, "p->display_flip_hold = 4;"));
        CHECK(strstr(glue, "agx_wdod_config3((unsigned)prm.display_flip_gate);") < strstr(glue, "st = agx_wdod_driver_entry(DriverObject, RegistryPath);"));
    }
    free(glue); free(aux); free(pc); free(pf); free(fr); free(po); free(bs); free(src);
}

/* 079 (DISPLAY.md 10.18): the grid cadence. The gate goes to EL2 with the submit anchor (x3 bit 0) only when the image has AGX_DFLIP_CAP_GATE_SUB; the grid turns the latch on (flips
 * only at ticks) and keeps the 1-period hold ("done" is before the latch); TIMES is sampled before each SHOW; the pace grid line; the registry values and config5 before the entry. */
TEST(disp_079_dod_grid_cadence_and_drift) {
    char *src = slurp(DOD_SRC);
    char *bs = src ? body_of(src, "static void agxdod_2b_start(") : NULL;
    char *po = src ? body_of(src, "static void agxdod_post(") : NULL;
    char *pc = src ? body_of(src, "static void agxdod_pace(") : NULL;
    char *aux = slurp(AUX_SRC);
    char *glue = slurp(GLUE);

    CHECK(bs && po && pc && aux && glue);
    if (bs && po && pc && aux && glue) {
        CHECK(strstr(bs, "arg[1] = a->grid && (a->probe.caps & AGX_DFLIP_CAP_GATE_SUB) ? 1u : 0u;") < strstr(bs, "agx_wflip_call(AGX_DFLIP_OP_GATE, arg, r);"));
        CHECK(strstr(bs, "a->latch = TRUE;") && strstr(bs, "a->latch = TRUE;") < strstr(bs, "agx_wflip_call(AGX_DFLIP_OP_GATE, arg, r);"));
        CHECK(strstr(bs, "a->grid_sub = (r[0] >> 32) & 1u ? TRUE : FALSE;") != NULL);
        CHECK(strstr(bs, "a->times = (a->probe.caps & AGX_DFLIP_CAP_TIMES) ? TRUE : FALSE;") != NULL);
        CHECK(strstr(po, "agxdod_times(a);") && strstr(po, "agxdod_times(a);") < strstr(po, "x0 = agxdod_show(a, s);"));
        CHECK(strstr(po, "if (a->latch && a->tmr) {") < strstr(po, "agxdod_times(a);"));
        CHECK(strstr(pc, "pace %lu grid (079): cadence %s") != NULL);
        CHECK(strstr(aux, "L\"DisplayFlipCadence\"") && strstr(aux, "L\"DisplayFlipMargin\"") && strstr(aux, "p->display_flip_cadence = 1;") &&
              strstr(aux, "p->display_flip_margin = 1500;"));
        CHECK(strstr(bs, "if (g_dodcfg.gone && (a->probe.caps & AGX_DFLIP_CAP_GONE))\n                        arg[1] |= 2u;") != NULL);
        CHECK(strstr(aux, "L\"DisplayFlipGone\"") && strstr(aux, "p->display_flip_gone = 0;"));
        CHECK(strstr(glue, "agx_wdod_config5((unsigned)prm.display_flip_cadence, (unsigned)prm.display_flip_margin, (unsigned)prm.display_flip_gone);") <
              strstr(glue, "st = agx_wdod_driver_entry(DriverObject, RegistryPath);"));
    }
    free(glue); free(aux); free(pc); free(po); free(bs); free(src);
}

/* 078 (DISPLAY.md 10.17): one authoritative shadow. A present's rectangles go into the shadow (and every buffer's damage) before a buffer is picked; every flip buffer, a present's
 * or a pointer frame's, is built from the shadow by agx_dcur_build; nothing in the 2B path copies DWM's source into a flip buffer or reads a flip buffer back; presents that miss the
 * shadow make the next one whole; the shadow is allocated with the flip buffers and freed after the worker. */
TEST(disp_078_dod_every_flip_buffer_from_one_shadow) {
    char *src = slurp(DOD_SRC);
    char *fr = src ? body_of(src, "static BOOLEAN agxdod_frame(") : NULL;
    char *pf = src ? body_of(src, "static void agxdod_ptr_frame(") : NULL;
    char *tk = src ? body_of(src, "static void agxdod_shadow_take(") : NULL;
    char *pr = src ? body_of(src, "static NTSTATUS AgxDodPresentDisplayOnly(") : NULL;
    char *bs = src ? body_of(src, "static void agxdod_2b_start(") : NULL;
    char *bt = src ? body_of(src, "static void agxdod_2b_stop(") : NULL;

    CHECK(fr && pf && tk && pr && bs && bt);
    if (fr && pf && tk && pr && bs && bt) {
        CHECK(strstr(fr, "agxdod_shadow_take(a, j);") && strstr(fr, "agx_dflip_ring_pick") == NULL); /* 083: the present only fills the shadow (or goes direct) */
        CHECK(strstr(src, "agx_dcur_build_ex(&a->ring, bv, a->stride, s, a->shadow, a->spitch,") != NULL);
        CHECK(strstr(fr, "agx_fb_blit(a->buf[s].va") == NULL && strstr(fr, "agx_dcur_dwm_frame") == NULL && strstr(fr, "agx_dflip_ring_written(") == NULL);
        CHECK(strstr(pf, "agx_dcur_build_ex(&a->ring, bv, a->stride, t, a->shadow, a->spitch,") && strstr(pf, "if (!a->shadow_ok) {"));
        CHECK(strstr(pf, "agx_dcur_ptr_frame") == NULL && strstr(pf, "a->ring.front") == NULL); /* no flip buffer read back */
        CHECK(strstr(tk, "agx_fb_blit_with(&a->blitter, a->shadow, a->spitch, j->src, j->pitch, a->mode.width, a->mode.height, j->r, j->n);") != NULL);
        CHECK(strstr(tk, "agx_dflip_ring_damage(&a->ring, j->r, j->n, all);") && strstr(tk, "lost != a->shadow_lost_seen"));
        CHECK(strstr(pr, "InterlockedIncrement(&a->shadow_lost); /* 078: these rectangles never reach the shadow") != NULL);
        CHECK(strstr(pr, "a->present_sync++;") != NULL);
        CHECK(strstr(bs, "a->shadow = (uint8_t *)ExAllocatePool2(POOL_FLAG_NON_PAGED,") < strstr(bs, "a->flip = TRUE;"));
        CHECK(strstr(bt, "KeWaitForSingleObject(a->wth,") < strstr(bt, "agxdod_shadow_free(a);"));
        CHECK(strstr(src, "agx_dcur_dwm_frame") == NULL && strstr(src, "agx_dcur_ptr_frame") == NULL);
    }
    free(bt); free(bs); free(pr); free(tk); free(pf); free(fr); free(src);
}

/* 080 (DISPLAY.md 10.19): DisplayFlipCache. Every 2B build (a present's frame, a pointer frame) is followed by agxdod_buf_written before agxdod_post can name the buffer; mode 1
 * allocates the buffers cached and cleans the written rows, 0 cleans every buffer once after its allocation and fences every build, 2 is the 078 path (the hypercall's DSB only);
 * the registry value reaches the DOD before its DriverEntry; the shadow stays pool memory (cached, CPU only). */
TEST(disp_080_dod_flip_buffer_stores_visible_before_the_post) {
    char *src = slurp(DOD_SRC);
    char *fr = src ? body_of(src, "static BOOLEAN agxdod_frame(") : NULL;
    char *pf = src ? body_of(src, "static void agxdod_ptr_frame(") : NULL;
    char *bw = src ? body_of(src, "static void agxdod_buf_written(") : NULL;
    char *bs = src ? body_of(src, "static void agxdod_2b_start(") : NULL;
    char *wf = slurp(WFLIP_SRC);
    char *cl = wf ? body_of(wf, "void agx_wflip_buf_clean(") : NULL;
    char *aux = slurp(AUX_SRC);
    char *glue = slurp(GLUE);

    CHECK(fr && pf && bw && bs && cl && aux && glue);
    if (fr && pf && bw && bs && cl && aux && glue) {
        {
            char *fb = body_of(src, "static void agxdod_frame_build(");
            char *dr = body_of(src, "static BOOLEAN agxdod_direct(");

            CHECK(fb && dr);
            if (fb && dr) {
                CHECK(strstr(fb, "agxdod_buf_written(a, s, &bb);") > strstr(fb, "agx_dcur_build_ex(&a->ring, bv, a->stride, s,"));
                CHECK(strstr(dr, "agxdod_buf_written(a, s, &bb);") > strstr(dr, "agx_dcur_build_direct(&a->ring, bv, a->stride, s,")); /* 083 */
            }
            free(dr); free(fb);
        }
        CHECK(strstr(pf, "agxdod_buf_written(a, t, &bb);") > strstr(pf, "agx_dcur_build_ex(&a->ring, bv, a->stride, t,"));
        CHECK(strstr(fr, "agxdod_buf_written(a, a->copy_slot, NULL);") && strstr(pf, "agxdod_buf_written(a, a->copy_slot, NULL);")); /* 2A into a buffer of ours */
        CHECK(strstr(bw, "a->fcache == AGX_DFLIP_CACHE_OLD)\n        return;") && strstr(bw, "agx_dflip_rows_span(bb, a->stride, a->mode.height, &off, &len);"));
        CHECK(strstr(bw, "agx_wflip_buf_clean(&a->buf[s], off, len);") != NULL);
        CHECK(strstr(cl, "KeInvalidateRangeAllCaches(") && strstr(cl, "KeMemoryBarrier();") < strstr(cl, "__dsb(_ARM64_BARRIER_SY);"));
        CHECK(strstr(bs, "agx_wflip_buf_alloc2(&a->buf[i], bytes, a->fcache == AGX_DFLIP_CACHE_CLEAN ? TRUE : FALSE);") != NULL);
        CHECK(strstr(bs, "agx_wflip_buf_clean(&a->buf[i], 0, bytes);") < strstr(bs, "x0 = agx_wflip_call(AGX_DFLIP_OP_MAP, arg, r);"));
        CHECK(strstr(bs, "a->shadow = (uint8_t *)ExAllocatePool2(POOL_FLAG_NON_PAGED,") != NULL);
        CHECK(strstr(wf, "MmAllocateContiguousMemorySpecifyCache(b->alloc_len, lo, hi, bound, b->ct);") && strstr(wf, "MmFreeContiguousMemorySpecifyCache(b->alloc, b->alloc_len, b->ct);"));
        CHECK(strstr(src, "2B flip cache (080): DisplayFlipCache %u = %s") && strstr(src, "pace %lu flip cache: mode %u, cleans %lu (+%lu), clean max %llu bytes"));
        CHECK(strstr(aux, "L\"DisplayFlipCache\"") && strstr(aux, "p->display_flip_cache = 0;") && strstr(aux, "p->display_flip_cache = p->display_flip_cache <= 2 ? p->display_flip_cache : 0;"));
        CHECK(strstr(glue, "agx_wdod_config4((unsigned)prm.display_flip_cache);") < strstr(glue, "st = agx_wdod_driver_entry(DriverObject, RegistryPath);"));
    }
    free(glue); free(aux); free(cl); free(wf); free(bs); free(bw); free(pf); free(fr); free(src);
}

/* 084 (DISPLAY.md 12): DisplayMode 3, 2B on the full path. The DisplayMode 1 start is untouched (NULL config, the 16 ms vsync thread); the flips leave from the flip thread only
 * (MAP needs PASSIVE): SetVidPnSourceAddress latches, takes the fence mark and queues the wake DPC, nothing else; the stop puts the panel on the boot framebuffer and unmaps before
 * segment 1 can go, and a segment whose primary the monitor still maps is never freed; the fence counters move on every outcome; a 3 without StartMode 1 is the DOD's 2. */
TEST(disp_084_full_path_2b_flips_only_from_the_flip_thread) {
    char *glue = slurp(GLUE), *wd = slurp(WDISP_SRC), *aux = slurp("../../win/gpu/agxkmd/wddm/agx_wddm_aux.c");
    char *ssa = wd ? body_of(wd, "NTSTATUS agx_wdisp_set_source_address(AGX_WDISP *d, const DXGKARG_SETVIDPNSOURCEADDRESS *a)") : NULL;
    char *lat = wd ? body_of(wd, "static void agx_wdisp_latch(AGX_WDISP *d, HANDLE h, UINT seg, LONGLONG addr, UINT flags, UINT64 pid)") : NULL;
    char *mp3 = wd ? body_of(wd, "NTSTATUS agx_wdisp_set_source_address_mpo3(AGX_WDISP *d, DXGKARG_SETVIDPNSOURCEADDRESSWITHMULTIPLANEOVERLAY3 *a)") : NULL;
    char *stp = wd ? body_of(wd, "void agx_wdisp_stop(AGX_WDISP *d, const char *via)") : NULL;
    char *sta = wd ? body_of(wd, "NTSTATUS agx_wdisp_start(AGX_WDISP *d,") : NULL;
    char *thr = wd ? body_of(wd, "static VOID agx_wdisp_ff_thread(PVOID ctx)") : NULL;
    char *sf = glue ? body_of(glue, "static void agx_wddm_seg_free(AGX_ADAPTER *a)") : NULL;

    CHECK(glue && wd && aux && ssa && stp && sta && thr && sf);
    if (glue && wd && aux && ssa && stp && sta && thr && sf) {
        CHECK(strstr(glue, "a->prm.display_mode == 3 ? &cfg2b : NULL);") != NULL);
        CHECK(strstr(sta, "if (cfg2b != NULL) {") && strstr(sta, "ff = agx_wdisp_ff_start(d);"));
        CHECK(strstr(sta, "ff ? agx_wdisp_ff_thread : agx_wdisp_thread") != NULL);
        CHECK(strstr(sta, "ff ? d->ff.hz : AGX_DISP_HZ") != NULL); /* DisplayMode 1 keeps 60 Hz */
        /* MPO3.md: SetVidPnSourceAddress and plane 0 of SetVidPnSourceAddressWithMultiPlaneOverlay3 share one latch */
        CHECK(strstr(ssa, "agx_wdisp_latch(d, a->hAllocation, a->PrimarySegment, a->PrimaryAddress.QuadPart, a->Flags.Value, 0);") != NULL);
        CHECK(lat && strstr(lat, "KeInsertQueueDpc(&d->wake_dpc, NULL, NULL);") && strstr(lat, "d->pend_fence = (LONG64)q;"));
        CHECK(mp3 && strstr(mp3, "agx_disp_mpo3_pick(pp, n, 1u, &k, &why)") && strstr(mp3, "agx_wdisp_latch(d, (HANDLE)k.h, k.seg, k.addr, k.in_flags, k.pid);") &&
              strstr(mp3, "agx_wdisp_latch(d, NULL, 0, 0, k.in_flags, k.pid);"));
        CHECK(strstr(ssa, "agx_fflip_") == NULL && strstr(ssa, "agx_wflip_call") == NULL); /* no hypercall, no MAP in the DDI */
        CHECK(lat && strstr(lat, "agx_fflip_") == NULL && strstr(lat, "agx_wflip_call") == NULL);
        CHECK(mp3 && strstr(mp3, "agx_fflip_") == NULL && strstr(mp3, "agx_wflip_call") == NULL);
        CHECK(strstr(thr, "agx_fflip_run(&d->ff, now,") && strstr(thr, "agx_fflip_reported(&d->ff, now);"));
        CHECK(strstr(thr, "agx_fflip_reported(&d->ff, now);") > strstr(thr, "agx_wdisp_vsync_thunk")); /* reported after the vsync went out */
        CHECK(strstr(stp, "agx_wdisp_ff_stop(d);") && strstr(stp, "agx_wdisp_ff_stop(d);") > strstr(stp, "agx_wdisp_join(&d->thread);") &&
              strstr(stp, "agx_wdisp_ff_stop(d);") < strstr(stp, "agx_wdisp_unmap(d);"));
        CHECK(strstr(sf, "a->disp.seg_keep") && strstr(sf, "a->disp.seg_keep") < strstr(sf, "MmFreeContiguousMemory"));
        /* 140c: the frame fence is the queue's render marks (counted at every slot release), not glue counters that missed the abort paths */
        CHECK(strstr(glue, "agx_wddm_render_marks(a, queued, done);") && strstr(glue, "rq_done") == NULL && strstr(glue, "rq_pushed") == NULL);
        CHECK(strstr(aux, "p->display_full_fence = 1;") && strstr(aux, "p->display_full_clean = 0;") && strstr(aux, "L\"DisplayFullFence\"") && strstr(aux, "L\"DisplayFullClean\""));
    }
    free(sf); free(thr); free(sta); free(stp); free(ssa); free(lat); free(mp3); free(aux); free(wd); free(glue);
}

/* 083 (DISPLAY.md 10.20): the present never waits for the display. The present's step (agxdod_frame) fills the shadow or goes direct and nothing else: no ring pick, no
 * build from the shadow, no sleep, no post; the progress follows it at once and comes before the build, the pointer frame and the post. The build and the pointer frame take
 * only a buffer writable now, refresh a lagging shadow before they read it, and never sleep; the post is a step (post rule, then the one-flip check) with no wait; the worker
 * sleeps on its wake and the flip's done event; the tick wakes it when a frame is pending or due. The grid hold follows the gone gate. The copy helpers stop after the
 * worker and before the buffers and the shadow are freed. The registry values reach the DOD before its DriverEntry. */
TEST(disp_083_dod_present_never_waits_for_the_display) {
    char *src = slurp(DOD_SRC);
    char *fr = src ? body_of(src, "static BOOLEAN agxdod_frame(") : NULL;
    char *fb = src ? body_of(src, "static void agxdod_frame_build(") : NULL;
    char *pf = src ? body_of(src, "static void agxdod_ptr_frame(") : NULL;
    char *po = src ? body_of(src, "static void agxdod_post(") : NULL;
    char *dr = src ? body_of(src, "static BOOLEAN agxdod_direct(") : NULL;
    char *tk = src ? body_of(src, "static void agxdod_shadow_take(") : NULL;
    char *wk = src ? body_of(src, "static VOID agxdod_worker(") : NULL;
    char *tick = src ? body_of(src, "static VOID agxdod_tick(") : NULL;
    char *bs = src ? body_of(src, "static void agxdod_2b_start(") : NULL;
    char *bt = src ? body_of(src, "static void agxdod_2b_stop(") : NULL;
    char *pc = src ? body_of(src, "static void agxdod_pace(") : NULL;
    char *aux = slurp(AUX_SRC);
    char *glue = slurp(GLUE);

    CHECK(fr && fb && pf && po && dr && tk && wk && tick && bs && bt && pc && aux && glue);
    if (fr && fb && pf && po && dr && tk && wk && tick && bs && bt && pc && aux && glue) {
        static const char *const sleeps[] = {"KeDelayExecutionThread", "KeWaitForSingleObject", "KeWaitForMultipleObjects", "agxdod_flip_wait("};
        static const char *const present_only[] = {"agx_dflip_ring_pick(", "agx_dcur_build_ex(", "agxdod_post(", "agxdod_frame_build("};
        const char *nt = strstr(wk, "agxdod_notify(a, DXGK_INTERRUPT_DISPLAYONLY_PRESENT_PROGRESS,");

        CHECK(none_of(fr, sleeps, 4) && none_of(fb, sleeps, 4) && none_of(pf, sleeps, 4) && none_of(po, sleeps, 4) && none_of(dr, sleeps, 4) && none_of(tk, sleeps, 4));
        CHECK(none_of(fr, present_only, 4));
        CHECK(nt && nt < strstr(wk, "agxdod_frame_build(a);") && nt < strstr(wk, "agxdod_ptr_frame(a);") && nt < strstr(wk, "agxdod_post(a);"));
        CHECK(strstr(wk, "agxdod_pace_add(a, &a->pq, agxdod_qpc() - t_ddi);") > nt); /* the present -> progress series */
        CHECK(strstr(wk, "KeWaitForMultipleObjects(2, ob, WaitAny,") && strstr(wk, "ob[1] = &a->done_ev;"));
        CHECK(strstr(tick, "if (a->kick)\n        KeSetEvent(&a->wake, IO_NO_INCREMENT, FALSE);") != NULL);
        CHECK(strstr(fr, "if (agxdod_direct(a, j, all)) {") < strstr(fr, "agxdod_shadow_take(a, j);"));
        CHECK(strstr(dr, "agx_dflip_ring_pick_now(&a->ring, agxdod_now_us(a), NULL);") < strstr(dr, "agx_dcur_build_direct("));
        CHECK(strstr(dr, "agx_dcur_direct_ok(a->lag, j->r, j->n, all,") < strstr(dr, "agx_dflip_ring_pick_now("));
        CHECK(strstr(tk, "agxdod_lag_refresh(a);") < strstr(tk, "agx_fb_blit_with(&a->blitter, a->shadow,"));
        CHECK(strstr(fb, "agxdod_lag_refresh(a);") < strstr(fb, "agx_dcur_build_ex(") && strstr(pf, "agxdod_lag_refresh(a);") < strstr(pf, "agx_dcur_build_ex("));
        CHECK(strstr(fb, "agxdod_wake_by(a, free_at);") && strstr(pf, "agxdod_wake_by(a, free_at);"));
        CHECK(strstr(po, "if (pr == AGX_DFLIP_POST_TICK)\n        return;") < strstr(po, "x0 = agxdod_show(a, s);"));
        CHECK(strstr(po, "agxdod_wake_by(a, now + left);") != NULL); /* the KMD gate (old images) without a sleep */
        CHECK(strstr(bs, "a->hold_us = agx_dflip_hold_grid_us(a->hz, a->gone, a->margin_us);") > strstr(bs, "a->hold_us = g_dodcfg.hold == 0u ? 0u :"));
        CHECK(strstr(bs, "agxdod_cp_thread, c)") > strstr(bs, "agxdod_worker, a);"));
        {
            const char *w = strstr(bt, "KeWaitForSingleObject(a->wth,"), *h = strstr(bt, "KeWaitForSingleObject(a->cp[i].th,");

            CHECK(w && h && w < h && h < strstr(bt, "agxdod_2b_unmap(a);") && h < strstr(bt, "agxdod_shadow_free(a);"));
        }
        CHECK(strstr(pc, "pace %lu copy (083): present %llu observation %llu us (%llu MB/s)") != NULL);
        CHECK(strstr(src, "\"vsync\", \"present\", \"p2prog\", \"p2done\", \"copy\", \"build\", \"hold\", \"latch\", \"gate\"") != NULL);
        CHECK(strstr(aux, "L\"DisplayFlipDirect\"") && strstr(aux, "L\"DisplayCopyThreads\"") && strstr(aux, "p->display_flip_direct = 50;") &&
              strstr(aux, "p->display_copy_threads = 3;") && strstr(aux, "p->display_copy_threads = clampu(p->display_copy_threads, 0, 3);"));
        CHECK(strstr(glue, "agx_wdod_config6((unsigned)prm.display_flip_direct, (unsigned)prm.display_copy_threads);") <
              strstr(glue, "st = agx_wdod_driver_entry(DriverObject, RegistryPath);"));
    }
    free(glue); free(aux); free(pc); free(bt); free(bs); free(tick); free(wk); free(tk); free(dr); free(po); free(pf); free(fb); free(fr); free(src);
}

/* DISPLAY.md 17 (119): the whole-frame levers are registry values passed before the driver entry, and the KMD hooks sit where the analysis needs them */
TEST(disp_119_dod_whole_frame_levers_and_miss_line) {
    char *glue = slurp(GLUE), *aux = slurp(AGX_CORE_DIR "/../wddm/agx_wddm_aux.c"), *src = slurp(AGX_CORE_DIR "/../dod/agx_dod.c");

    CHECK(glue && aux && src);
    if (!glue || !aux || !src) { free(glue); free(aux); free(src); return; }
    CHECK(strstr(aux, "L\"DisplayPresentRows\"") && strstr(aux, "L\"DisplayFlipPostReady\"") && strstr(aux, "L\"DisplayMissLog\""));
    CHECK(strstr(aux, "p->display_present_rows = 1;") && strstr(aux, "p->display_flip_post_ready = 1;") && strstr(aux, "p->display_miss_log = 1;"));
    CHECK(strstr(glue, "agx_wdod_config8((unsigned)prm.display_present_rows, (unsigned)prm.display_flip_post_ready, (unsigned)prm.display_miss_log);") <
          strstr(glue, "st = agx_wdod_driver_entry(DriverObject, RegistryPath);"));
    /* the post-ready override comes after the 079 grid forced the latch on */
    CHECK(strstr(src, "a->latch = TRUE;\n                }\n                if (a->postready)\n                    a->latch = FALSE;") != NULL);
    /* the row band: the DDI asks agx_dmiss_band, the worker never falls back to a whole copy from a band */
    CHECK(strstr(src, "agx_dmiss_band(br, nb, a->mode.width, a->mode.height, &y0, &y1)") != NULL);
    CHECK(strstr(src, "if (ast != AGX_OK && !j->band) {") != NULL);
    CHECK(strstr(src, "if (!(j->band && all) && agxdod_direct(a, j, all))") != NULL);
    CHECK(strstr(src, "a->job.band = band;") != NULL);
    /* the counters: tick, present, progress, coalesce (both sites), post, gone, and the line in the worker */
    CHECK(strstr(src, "agx_dmiss_tick(&a->dm, agx_dflip_vsync_count(") != NULL);
    CHECK(strstr(src, "agx_dmiss_present(&a->dm,") && strstr(src, "agx_dmiss_progress(&a->dm, pu);") && strstr(src, "agx_dmiss_post(&a->dm);") && strstr(src, "agx_dmiss_gone(&a->dm, tns, a->hz);"));
    {
        const char *c1 = strstr(src, "agxdod_dm_coalesce(a, agxdod_in_flight(a));");
        CHECK(c1 && strstr(c1 + 1, "agxdod_dm_coalesce(a, agxdod_in_flight(a));"));
    }
    CHECK(strstr(src, "agxdod_pace(a);\n            agxdod_dm_line(a);") != NULL);
    free(glue); free(aux); free(src);
}

/* PRIMARYLOSS.md: d3d12core keeps D3D12_HEAP_FLAG_ALLOW_DISPLAY of a non-cross-adapter heap (DDI heap flag PRIMARY) only when KMTQAITYPE_DIRECTFLIP_SUPPORT says yes; dxgkrnl answers it from
 * DRIVERCAPS.SupportDirectFlip.  DisplayMode 3 reports the cap (DisplayDirectFlip, default 1, 0 = off); DisplayMode 1 (2A) and render-only keep it 0; the answer is logged */
TEST(disp_136_primary_needs_support_direct_flip) {
    char *wd = slurp(WDISP_SRC), *glue = slurp(GLUE), *aux = slurp(AGX_CORE_DIR "/../wddm/agx_wddm_aux.c"), *hdr = slurp(AGX_CORE_DIR "/../wddm/agx_wdisp.h");
    char *dc = wd ? body_of(wd, "void agx_wdisp_drivercaps(const AGX_WDISP *d, DXGK_DRIVERCAPS *c)") : NULL;

    CHECK(wd && glue && aux && hdr && dc);
    if (dc) {
        const char *on = strstr(dc, "if (!d->on)\n        return;");

        CHECK(on != NULL);
        CHECK(strstr(dc, "if (d->mode3 && d->cfg2b.direct_flip)\n        c->SupportDirectFlip = 1;") > on);   /* display on and DisplayMode 3 only */
        CHECK(strstr(dc, "DRIVERCAPS SupportDirectFlip %u") != NULL);
        CHECK(strstr(dc, "SupportMultiPlaneOverlay") == NULL);   /* DirectFlip alone: no MPO claim */
    }
    if (hdr)
        CHECK(strstr(hdr, "unsigned direct_flip;") != NULL);
    if (glue)
        CHECK(strstr(glue, "(unsigned)a->prm.display_full_clean,\n                                           (unsigned)a->prm.display_direct_flip, g_mpo3_registered, (unsigned)a->prm.display_mpo3_vsync};") != NULL);
    if (aux)
        CHECK(strstr(aux, "L\"DisplayDirectFlip\"") && strstr(aux, "p->display_direct_flip = 1;") && strstr(aux, "p->display_direct_flip = p->display_direct_flip ? 1 : 0;"));
    free(dc); free(hdr); free(aux); free(glue); free(wd);
}

/* 140 (the research notes Q3): DescribeAllocation of a target answers the committed mode's refresh through the core helper, leaves Rotation as passed in and logs once per allocation and query kind */
TEST(disp_140_describe_allocation_answers_set_display_mode)
{
    char *glue = slurp(GLUE);
    char *b = glue ? body_of(glue, "static NTSTATUS AgxDdiDescribeAllocation(IN_CONST_HANDLE hAdapter, INOUT_PDXGKARG_DESCRIBEALLOCATION pDescribeAllocation)") : NULL;

    CHECK(glue && b);
    if (b) {
        CHECK(strstr(b, "agx_disp_describe_target(&o, &al->d, a->disp.on, a->disp.tim.hz);") != NULL);
        CHECK(strstr(b, "pDescribeAllocation->RefreshRate.Denominator = o.rr_den;") != NULL);
        CHECK(strstr(b, "pDescribeAllocation->MultisampleMethod.NumSamples = o.ms_count;") != NULL);
        CHECK(strstr(b, "pDescribeAllocation->PrivateDriverFormatAttribute = o.pdfa;") != NULL);
        CHECK(strstr(b, "pDescribeAllocation->Rotation =") == NULL);   /* line 0x1bd6 accepts the value dxgkrnl passed in */
        CHECK(strstr(b, "InterlockedOr((LONG volatile *)&al->desc_logged") != NULL);
    }
    if (glue)
        CHECK(strstr(glue, "LONG desc_logged;") != NULL);
    free(b); free(glue);
}

/* 140b: the 0x3B of 140's first user Flip. A GPU-VA context's DxgkDdiPresent list is DXGK_PRESENTALLOCATIONINFO (0x20 stride), not DXGK_ALLOCATIONLIST: the present reads every entry
 * through agx_disp_present_entry with the context's layout, never indexes pAllocationList itself, and a Flip is planned (supported, or refused with an error). */
TEST(disp_140b_present_reads_the_list_with_the_context_layout)
{
    char *w = slurp(WDISP_SRC), *glue = slurp(GLUE);
    char *b = w ? body_of(w, "NTSTATUS agx_wdisp_present(AGX_WDISP *d, DXGKARG_PRESENT *p, unsigned ctx_kind, _Bool gpuva, _Bool (*open_desc)(HANDLE h, struct agx_m2_alloc *desc, UINT64 *bytes))") : NULL;
    char *cc = glue ? body_of(glue, "static NTSTATUS AgxDdiCreateContext(IN_CONST_HANDLE hDevice, INOUT_PDXGKARG_CREATECONTEXT pCreateContext)") : NULL;
    char *pr = glue ? body_of(glue, "static NTSTATUS AgxDdiPresent(IN_CONST_HANDLE hContext, INOUT_PDXGKARG_PRESENT pPresent)") : NULL;

    CHECK(w && glue && b && cc && pr);
    if (w) {
        CHECK(strstr(w, "pAllocationList[") == NULL);
        CHECK(strstr(w, "agx_disp_present_entry(p->pAllocationList, gpuva, AGX_PRESENT_INDEX_SOURCE, &r->s);") != NULL);
        CHECK(strstr(w, "C_ASSERT(sizeof(DXGK_PRESENTALLOCATIONINFO) == AGX_PRESENT_INFO_STRIDE") != NULL);
    }
    if (b) {
        CHECK(strstr(b, "agx_disp_present_plan(") != NULL);
        CHECK(strstr(b, "return STATUS_INVALID_PARAMETER;") != NULL);
    }
    if (cc)
        CHECK(strstr(cc, "c->gpuva = pCreateContext->Flags.VirtualAddressing != 0;") != NULL);
    if (pr)
        CHECK(strstr(pr, "agx_wdisp_present(&c->a->disp, pPresent, (unsigned)c->kind, c->gpuva, agx_wddm_disp_open_desc);") != NULL);
    free(b); free(cc); free(pr); free(w); free(glue);
}

/* MPO3.md: the 149 0x3B (dxgkrnl's DisableMPOPlanes calls the MPO3 slot without a NULL check): the slot is filled for DisplayMode 3, the MPO caps / check DDIs stay NULL (dxgkrnl gates
 * them and then offers no overlay), the vsync takes the MPO2 form once a flip came through MPO3, and DestroyAllocation leaves a crumb in DisplayMode 3 */
TEST(disp_mpo3_slot_filled_in_displaymode_3_without_mpo_caps)
{
    char *glue = slurp(GLUE), *wd = slurp(WDISP_SRC), *aux = slurp("../../win/gpu/agxkmd/wddm/agx_wddm_aux.c");
    char *de = glue ? body_of(glue, "NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)") : NULL;
    char *vs = wd ? body_of(wd, "static BOOLEAN agx_wdisp_vsync_thunk(PVOID ctx)") : NULL;
    char *da = glue ? body_of(glue, "static NTSTATUS AgxDdiDestroyAllocation(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_DESTROYALLOCATION pDestroyAllocation)") : NULL;
    char *dc = glue ? body_of(glue, "static void agx_wddm_destroy_crumb(AGX_ADAPTER *a, const DXGKARG_DESTROYALLOCATION *d)") : NULL;

    CHECK(glue && wd && aux && de && vs && da && dc);
    if (glue && wd && aux && de && vs && da && dc) {
        CHECK(strstr(de, "g_mpo3_registered = (prm.display_mode == 3 && prm.ddi_version >= DXGKDDI_INTERFACE_VERSION_WDDM2_2) ? 1u : 0u;") != NULL);
        CHECK(strstr(de, "init.DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay3 = AgxIf_SetVidPnSourceAddressWithMultiPlaneOverlay3;") > strstr(de, "if (g_disp_registered) {"));
        /* MPO3NULL: the slot must not depend on DisplayMpo3 (a NULL slot is called by DisableMPOPlanes at teardown, hazard 85) */
        CHECK(strstr(de, "g_mpo3_registered = (prm.display_mode == 3 && prm.display_mpo3") == NULL);
        CHECK(strstr(de, "if (g_mpo3_registered)\n            init.DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay3") != NULL);
        CHECK(strstr(de, "init.DxgkDdiCheckMultiPlaneOverlaySupport3 =") == NULL && strstr(de, "init.DxgkDdiGetMultiPlaneOverlayCaps =") == NULL &&
              strstr(de, "init.DxgkDdiGetPostCompositionCaps =") == NULL);
        CHECK(strstr(vs, "if (d->mpo3_seen && d->cfg2b.mpo3_vsync) {") && strstr(vs, "DXGK_INTERRUPT_CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY2") &&
              strstr(vs, "vi.PresentId = d->shown_pid;") && strstr(vs, "n.CrtcVsync.PhysicalAddress.QuadPart = d->shown_addr;"));
        CHECK(strstr(da, "agx_wddm_destroy_crumb(a, pDestroyAllocation);") != NULL && strstr(da, "agx_wddm_destroy_crumb(a, pDestroyAllocation);") < strstr(da, "ExFreePoolWithTag"));
        CHECK(strstr(dc, "if (a->prm.display_mode != 3 || !a->disp.on)") && strstr(dc, "AGX_WDDM_DESTROY_CRUMBS && (n & 255) != 0"));
        CHECK(strstr(aux, "L\"DisplayMpo3\"") && strstr(aux, "L\"DisplayMpo3Vsync\"") && strstr(aux, "p->display_mpo3 = 1;") && strstr(aux, "p->display_mpo3_vsync = 1;"));
    }
    free(dc); free(da); free(vs); free(de); free(aux); free(wd); free(glue);
}
