// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Static guards of the WDDM glue (win/gpu/agxkmd/wddm/agx_wddm.c). The glue is WDK-only and has no host build, so these check its text, the
 * way test_uat.c does for the attach hooks; the compile against the real WDK headers is check_wdk_syntax.sh and the build-vm build. They pin
 * the invariants and the review carries (T7 F4, T13 L1-L3/N1, T15 I-6, T16 M-1/L-5) put on the glue. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agx_bringup.h" /* A8-SWITCH: the registry names of the owner switches (AGX_SWITCH_*_NAME) */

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

#define GLUE "../../win/gpu/agxkmd/wddm/agx_wddm.c"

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

/* a before b, both present */
static int before(const char *t, const char *a, const char *b)
{
    const char *pa = t ? strstr(t, a) : NULL, *pb = t ? strstr(t, b) : NULL;

    return pa && pb && pa < pb;
}

TEST(glue_poll_dpc_polls_the_outbox_then_drains_the_fwrings_then_completes_devctl) {
    char *src = slurp(GLUE);
    char *dpc = src ? body_of(src, "static VOID agx_wddm_poll_dpc(") : NULL;

    CHECK(dpc != NULL);
    CHECK(before(dpc, "agx_gpu_poll_rtkit(&a->g", "agx_gpu_drain_both(&a->g"));
    CHECK(before(dpc, "agx_gpu_drain_both(&a->g", "agx_submit_poll(&a->g.dev, &a->g.sub"));
    /* T7 F4: the drain is not gated on the poll's own gfx_events count */
    CHECK(dpc && strstr(dpc, "if (events)\n        InterlockedAdd(&a->poll_events") != NULL);
    /* T18 review L-1: the drain's gate is the busy flag alone, as an exact line, and no `events` token sits between the poll and the drain */
    CHECK(dpc && strstr(dpc, "    if (InterlockedCompareExchange(&a->drain_busy, 1, 0) == 0) {\n") != NULL);
    {
        const char *pp = dpc ? strstr(dpc, "agx_gpu_poll_rtkit(&a->g") : NULL;
        const char *pd = dpc ? strstr(dpc, "agx_gpu_drain_both(&a->g") : NULL;
        const char *ev = pp ? strstr(pp, "if (events &&") : NULL;
        const char *ev2 = pp ? strstr(pp, "&& events") : NULL;
        CHECK(pp && pd && (!ev || ev > pd) && (!ev2 || ev2 > pd));
    }
    /* T15 I-6: ready is read in the DPC right after the drain; a stopped ring is logged once */
    CHECK(before(dpc, "agx_gpu_drain_both(", "agx_fwring_ready(&a->g.fwr)"));
    CHECK(dpc && strstr(dpc, "fwr_stop_logged") != NULL);
    free(dpc);
    free(src);
}

TEST(glue_fwring_drain_has_one_consumer_at_a_time) {
    char *src = slurp(GLUE);
    char *dpc = src ? body_of(src, "static VOID agx_wddm_poll_dpc(") : NULL;

    /* agx_fwring.h: single consumer; the timer DPC can run on two CPUs when a tick overruns, so a busy flag guards drain and submit poll */
    CHECK(dpc != NULL);
    CHECK(before(dpc, "InterlockedCompareExchange(&a->drain_busy, 1, 0)", "agx_gpu_drain_both("));
    CHECK(before(dpc, "agx_submit_poll(", "InterlockedExchange(&a->drain_busy, 0)"));
    free(dpc);
    free(src);
}

TEST(glue_binds_the_fwrings_after_bring_up_and_before_the_timer_starts) {
    char *src = slurp(GLUE);
    char *start = src ? body_of(src, "static NTSTATUS AgxDdiStartDevice(") : NULL;
    char *light = src ? body_of(src, "static _Bool agx_wddm_first_light(") : NULL;
    char *jobs = src ? body_of(src, "static ULONG agx_wddm_run_jobs(") : NULL;

    /* S13a: the start is the shared core start (setup + ladder + after_ready: the rings of BOTH roles are bound inside it), then the first-light jobs, then the timer.
     * M1: the boot / attach choice sits in front (agx_life_decide), the first-light switch is the StartMode parameter (1 = jobs) instead of the registry value AgxFirstLight, the jobs are split out so the rerun IOCTL shares them */
    CHECK(start != NULL);
    CHECK(before(start, "agx_gpu_light_start(&a->g, &a->os.os, &cfg)", "agx_wddm_first_light(a)"));
    CHECK(before(start, "agx_life_attach(&a->g", "agx_wddm_first_light(a)"));
    CHECK(before(start, "agx_wddm_first_light(a)", "agx_wddm_poll_start(a)")); /* the poll DPC is a second ring consumer: first light runs before it */
    CHECK(start && strstr(start, "agx_bringup_run(") == NULL && strstr(start, "agx_fwring_bind(") == NULL && strstr(start, "agx_mm_start(") == NULL);
    CHECK(start && strstr(start, "a->prm.start_mode == 1") != NULL && strstr(start, "L\"AgxFirstLight\"") == NULL);
    CHECK(light != NULL);
    CHECK(before(light, "agx_gpu_light_queue_setup(&a->g", "agx_wddm_run_jobs(a)"));
    CHECK(jobs != NULL);
    CHECK(before(jobs, "agx_gpu_light_compute(&a->g", "agx_gpu_light_render(&a->g"));
    CHECK(jobs && strstr(jobs, "AGX UNRESOLVED(replay-source)") != NULL);
    free(jobs);
    free(light);
    free(start);
    free(src);
}

TEST(glue_devctl_probe_is_gone_from_the_m1_start) {
    char *src = slurp(GLUE);
    char *start = src ? body_of(src, "static NTSTATUS AgxDdiStartDevice(") : NULL;

    /* M1 removed the opt-in devctl 0x1b probe (registry AgxDevctlProbe, step 4 of the first design) from the WDDM start: it is not part of the render-only M1 and was never run; the poll DPC stays the single
     * agx_submit_poll caller (glue_poll_dpc_polls_the_outbox_then_drains_the_fwrings_then_completes_devctl). Nothing may bring it back by accident. */
    CHECK(start != NULL);
    CHECK(src && strstr(src, "agx_wddm_devctl_probe") == NULL && strstr(src, "AgxDevctlProbe") == NULL);
    CHECK(src && strstr(src, "agx_submit_devctl(") == NULL);
    free(start);
    free(src);
}

/* A8-L6 (final-review L-6): QueryCurrentFence reports the last completed DMA-buffer fence (agx_dmafence), never the devctl counter. */
TEST(glue_query_current_fence_is_the_dma_buffer_fence) {
    char *src = slurp(GLUE);
    char *q = src ? body_of(src, "static NTSTATUS AgxDdiQueryCurrentFence(") : NULL;
    char *start = src ? body_of(src, "static NTSTATUS AgxDdiStartDevice(") : NULL;

    CHECK(q != NULL);
    CHECK(q && strstr(q, "pCurrentFence->CurrentFence = (ULONG)agx_dmafence_current(&a->dmafence)") != NULL);
    CHECK(q && strstr(q, "agx_submit_fence") == NULL);
    CHECK(q && strstr(q, "STATUS_NOT_IMPLEMENTED") == NULL);
    CHECK(src && strstr(src, "struct agx_dmafence dmafence;") != NULL);
    CHECK(start && strstr(start, "RtlZeroMemory(&a->dmafence, sizeof(a->dmafence));") != NULL);
    free(q);
    free(src);
}

TEST(glue_stop_cancels_the_poll_first_and_flushes_dpcs_before_the_windows_go) {
    char *src = slurp(GLUE);
    char *stop = src ? body_of(src, "static NTSTATUS AgxDdiStopDevice(") : NULL;
    char *rm = src ? body_of(src, "static NTSTATUS AgxDdiRemoveDevice(") : NULL;
    char *down = src ? body_of(src, "static void agx_wddm_tear_down(") : NULL;
    char *hw = src ? body_of(src, "static void agx_wddm_stop_hw_locked(") : NULL;
    char *unl = src ? body_of(src, "static VOID AgxDdiUnload(") : NULL;

    /* M1 (replaces the S13a "refuse StopDevice"): StopDevice / RemoveDevice / Unload are the detach of the shared life cycle (wddm/agx_life.c). The stop cancels the poll first, then detaches (which disarms the
     * outboxes before it quiesces anything: the ISR of a stopped adapter is a no-op), and only a device without a usable range or a stub start falls back to the old teardown that keeps every block.
     * F2 of the review stays: the AGX_INIT_PROBE build keeps its own cleanup, poll stop then reverse ladder. */
    const char *els = stop ? strstr(stop, "\n#else\n") : NULL;
    char *probe_part = NULL, *normal_part = NULL;

    CHECK(stop != NULL);
    CHECK(stop && strstr(stop, "#ifdef AGX_INIT_PROBE\n") != NULL && els != NULL);
    if (stop && els) {
        probe_part = strndup(stop, (size_t)(els - stop));
        normal_part = strdup(els);
    }
    CHECK(probe_part && before(probe_part, "agx_wddm_poll_stop(a)", "agx_wddm_tear_down(a)") && strstr(probe_part, "STATUS_SUCCESS") != NULL);
    CHECK(probe_part && strstr(probe_part, "agx_life_detach(") == NULL && strstr(probe_part, "agx_power_off(") == NULL);
    CHECK(normal_part && strstr(normal_part, "agx_wddm_stop_hw(a, \"stop\")") != NULL);
    CHECK(normal_part && strstr(normal_part, "agx_gpu_light_stop(") == NULL && strstr(normal_part, "STATUS_UNSUCCESSFUL") == NULL && strstr(normal_part, "agx_power_off(") == NULL);
    CHECK(before(stop, "agx_ctl_unbind(a)", "agx_wddm_stop_hw(a")); /* the control device stops serving the adapter before it goes */
    CHECK(hw != NULL);
    CHECK(before(hw, "agx_wddm_poll_stop(a)", "agx_life_detach(&a->g"));
    CHECK(before(hw, "agx_life_detach(&a->g", "agx_wddm_tear_down(a)")); /* the old teardown is the fallback */
    CHECK(before(hw, "agx_wddm_snapshot(a)", "agx_wddm_tear_down(a)")); /* the log page is saved before free_all disarms the mirror */
    CHECK(src && strstr(src, "agx_gpu_light_stop(") == NULL);
    /* the adapter block goes in RemoveDevice, after the stop and the DPC flush; Unload stops an adapter whose RemoveDevice never came and then deletes the control device */
    CHECK(rm != NULL);
    CHECK(before(rm, "agx_wddm_stop_hw(a, \"remove\")", "KeFlushQueuedDpcs()"));
    CHECK(before(rm, "KeFlushQueuedDpcs()", "ExFreePoolWithTag("));
    CHECK(unl != NULL);
    CHECK(before(unl, "agx_wddm_stop_hw(a, \"unload\")", "agx_ctl_delete()"));
    free(unl);
    free(hw);
    free(probe_part);
    free(normal_part);
    CHECK(down != NULL);
    /* T13 L3: the interrupt DPC may still be inside the drain when the disarm gave up; flush after the disarm, before the unmap */
    CHECK(before(down, "agx_bringup_teardown(&a->g.bu)", "KeFlushQueuedDpcs()"));
    CHECK(before(down, "KeFlushQueuedDpcs()", "agx_os_wdm_unmap_all(&a->os)"));
    free(down);
    free(rm);
    free(stop);
    free(src);
}

TEST(glue_take_resources_resets_the_interrupt_index_and_roles_before_the_descriptor_loop) {
    char *src = slurp(GLUE);
    char *res = src ? body_of(src, "static NTSTATUS agx_wddm_take_resources(") : NULL;

    /* FR2-R1 fix1 M-1: nirqs is the R-1 role index; a second StartDevice on the same adapter must not classify with a stale 3, 4, 5 */
    CHECK(res != NULL);
    CHECK(before(res, "a->nirqs = 0;", "for (ULONG i = 0; i < prl->Count; i++)"));
    CHECK(before(res, "a->irq_roles = 0;", "for (ULONG i = 0; i < prl->Count; i++)"));
    free(res);
    free(src);
}

TEST(glue_stub_mode_touches_no_gpu_and_cross_checks_the_gfx_asc_window) {
    char *src = slurp(GLUE);
    char *res = src ? body_of(src, "static NTSTATUS agx_wddm_take_resources(") : NULL;
    char *start = src ? body_of(src, "static NTSTATUS AgxDdiStartDevice(") : NULL;

    CHECK(res != NULL);
    CHECK(start != NULL);
    /* M1 replaces the T13 L2 gate AgxArmed (absent = fail by design) with StartMode: 0 = stub start (success, GPU untouched: nothing of the decision, the _DSM, the range or the core start runs), 1 = the full start (default),
     * 2 = the full start without the jobs; the read-only probe (cfg.read_only) is no longer reachable from the normal start */
    CHECK(start && strstr(start, "L\"AgxArmed\"") == NULL && strstr(start, "armed == 1") == NULL);
    CHECK(start && strstr(start, "a->prm.start_mode == 0") != NULL);
    CHECK(before(start, "a->prm.start_mode == 0", "agx_wddm_fetch_regions(a)"));
    CHECK(before(start, "a->prm.start_mode == 0", "agx_life_decide(") && before(start, "a->prm.start_mode == 0", "agx_gpu_light_start("));
    CHECK(start && strstr(start, "cfg.read_only = 0;") != NULL);
    /* T13 L1 */
    CHECK(res && strstr(res, "a->g.dev.asc_base != a->g.dev.gfx_base + AGX_OFF_ASC_GFX") != NULL);
    free(start);
    free(res);
    free(src);
}

TEST(glue_adds_no_power_off_no_datamaster_submit_no_450_and_no_mm_map) {
    char *src = slurp(GLUE);

    CHECK(src != NULL);
    CHECK(src && strstr(src, "agx_power_off(") == NULL);       /* Ruling D-6 */
    CHECK(src && strstr(src, "agx_submit_dm(") == NULL);       /* DataMaster stays UNRESOLVED */
    CHECK(src && strstr(src, "agx_irq_line_wanted_with(") == NULL); /* 450 stays out of the wanted set (step 5 is hardware-gated) */
    CHECK(src && strstr(src, "agx_mm_map(") == NULL);          /* T14 M-1: the glue maps nothing through agx_mm; bring-up and rtkit register their own ranges (FR2-R1) */
    CHECK(src && strstr(src, "AGX_WDDM_IRQ_ROLES_WANTED AGX_IRQ_ROLES_WANTED") != NULL);
    free(src);
}

TEST(glue_evaluates_the_dsm_on_the_adapter_node_before_the_ladder_and_never_stops_on_it) {
    char *src = slurp(GLUE);
    char *start = src ? body_of(src, "static NTSTATUS AgxDdiStartDevice(") : NULL;
    char *eval = src ? body_of(src, "static int32_t agx_wddm_dsm_eval(") : NULL;
    char *fetch = src ? body_of(src, "static void agx_wddm_fetch_regions(") : NULL;

    CHECK(start != NULL);
    CHECK(eval != NULL);
    CHECK(fetch != NULL);
    /* plan T19: after the resources and the mm init, before the ladder; the call is the adapter's own node, at PASSIVE_LEVEL */
    CHECK(before(start, "agx_wddm_take_resources(a, info.TranslatedResourceList)", "agx_wddm_fetch_regions(a)"));
    CHECK(before(start, "agx_wddm_fetch_regions(a)", "agx_gpu_light_start(&a->g, &a->os.os, &cfg)"));
    CHECK(eval && strstr(eval, "DxgkCbEvalAcpiMethod(a->dxgk.DeviceHandle, DISPLAY_ADAPTER_HW_ID") != NULL);
    CHECK(fetch && strstr(fetch, "NT_ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL)") != NULL);
    /* D-10: the handoff is cleared first, filled only from a present table, and the function returns void (no stop) */
    CHECK(before(fetch, "a->g.handoff.pa = 0;", "agx_dsm_fetch("));
    CHECK(before(fetch, "if (st != AGX_OK || !a->regions.present)", "a->g.handoff.pa = a->regions.base[AGX_RG_HANDOFF]"));
    CHECK(fetch && strstr(fetch, "return;") != NULL);
    CHECK(src && strstr(src, "static void agx_wddm_fetch_regions(") != NULL);
    free(fetch);
    free(eval);
    free(start);
    free(src);
}

/* FR2-R1: R-1 (roles by _CRS interrupt index, SsdtAgx lists 140/141/142 and not the AIC numbers), the agx_mm hook that lets bring-up and
 * agx_rtkit record the VAs they map, and L-2 (agx_mm_start failure tears down). */
TEST(glue_maps_crs_interrupt_roles_by_index_and_logs_the_index) {
    char *src = slurp(GLUE);
    char *res = src ? body_of(src, "static NTSTATUS agx_wddm_take_resources(") : NULL;

    CHECK(res != NULL);
    CHECK(res && strstr(res, "agx_irq_crs_classify(a->nirqs, (uint32_t)d->u.Interrupt.Vector)") != NULL);
    /* the old role-by-AIC-number lookup is gone from the resource walk */
    CHECK(res && strstr(res, "= agx_irq_line_role(") == NULL);
    /* the index is read before the counter moves, and the log line names it next to the vector */
    CHECK(before(res, "agx_irq_crs_classify(a->nirqs,", "a->nirqs++"));
    CHECK(before(res, "a->nirqs++", "\"interrupt index %lu vector %lu level %lu role %d\\n\""));
    free(res);
    free(src);
}

TEST(glue_hands_agx_mm_to_the_core_after_its_init_and_before_the_ladder) {
    char *core = slurp("../../win/gpu/agxkmd/core/agx_gpu.c");
    char *setup = core ? body_of(core, "int agx_gpu_setup(") : NULL;

    /* S13a: agx_mm_start moved into the core's agx_gpu_setup (the same function the monitor calls): the table is initialised, handed to the device as dev.mm, and only then the ladder runs */
    CHECK(setup != NULL);
    CHECK(before(setup, "agx_mm_start(&g->mm, os, &g->uat)", "g->dev.mm = &g->mm"));
    CHECK(setup && strstr(setup, "agx_bringup_run(") == NULL); /* the ladder is agx_gpu_bringup, after setup */
    free(setup);
    free(core);
}

TEST(glue_start_device_tears_down_when_agx_mm_start_fails) {
    char *src = slurp(GLUE);
    char *start = src ? body_of(src, "static NTSTATUS AgxDdiStartDevice(") : NULL;
    char *fail = src ? body_of(src, "static NTSTATUS agx_wddm_start_fail(") : NULL;
    const char *p = start ? strstr(start, "st = agx_gpu_light_start(&a->g, &a->os.os, &cfg);") : NULL;
    const char *chk = p ? strstr(p, "if (st != AGX_OK) {") : NULL;
    const char *ret = chk ? strstr(chk, "return agx_wddm_start_fail(") : NULL;
    const char *map = ret ? strstr(ret, "st == AGX_ENOMEM ? STATUS_NO_MEMORY : st == AGX_EINVAL ? STATUS_INSUFFICIENT_RESOURCES") : NULL;

    /* L-2: a refused setup (agx_mm_start failure is AGX_EINVAL out of agx_gpu_light_start) tears down before the failing return: M1 routes every failing return through agx_wddm_start_fail, which traces the step,
     * saves the log page and runs the reverse ladder */
    CHECK(p != NULL);
    CHECK(ret != NULL && map != NULL);
    CHECK(fail != NULL);
    CHECK(fail && before(fail, "agx_trace(step, status, 1)", "agx_wddm_tear_down(a)"));
    free(fail);
    free(start);
    free(src);
}

/* FR3-LOWS L-A: StartDevice must reach the table only through agx_mm_start, which keeps the extents of a live firmware; a direct
 * agx_mm_init there would wipe them on the second start of an adapter whose firmware went live (D-11). */
TEST(glue_start_device_never_clears_agx_mm_directly) {
    char *src = slurp(GLUE);
    char *start = src ? body_of(src, "static NTSTATUS AgxDdiStartDevice(") : NULL;
    char *core = slurp("../../win/gpu/agxkmd/core/agx_gpu.c");

    CHECK(start != NULL);
    CHECK(start != NULL && strstr(start, "agx_mm_init(") == NULL);
    CHECK(core != NULL && strstr(core, "agx_mm_start(") != NULL && strstr(core, "agx_mm_init(") == NULL); /* the one caller keeps the live firmware's extents (D-11) */
    if (src)
        CHECK(strstr(src, "agx_mm_init(") == NULL); /* the glue has no other caller either */
    free(core);
    free(start);
    free(src);
}

/* FR3-LOWS L-5: the "irq sources" line of the interrupt DPC is the consequence of agx_irq_log_changed (a change of the source set or of the
 * overflow count), not of every DPC; the memo is a member of the adapter and is cleared in StartDevice. */
TEST(glue_dpc_logs_irq_sources_only_through_the_change_gate) {
    char *src = slurp(GLUE);
    char *dpc = src ? body_of(src, "static VOID AgxDdiDpcRoutine(") : NULL;
    char *start = src ? body_of(src, "static NTSTATUS AgxDdiStartDevice(") : NULL;
    const char *gate, *line, *ifp;

    CHECK(dpc != NULL);
    CHECK(start != NULL);
    gate = dpc ? strstr(dpc, "if (agx_irq_log_changed(&a->irq_log,") : NULL;
    line = dpc ? strstr(dpc, "\"irq sources") : NULL;
    CHECK(gate != NULL);
    CHECK(line != NULL);
    CHECK(gate != NULL && line != NULL && gate < line && line - gate < 300); /* the gate is the condition of that very line */
    ifp = line ? strstr(dpc, "irq sources") : NULL;
    CHECK(ifp != NULL && strstr(ifp + 1, "irq sources") == NULL); /* the text occurs once in the DPC */
    CHECK(src != NULL && strstr(src, "struct agx_irq_logmemo irq_log;") != NULL);
    CHECK(start != NULL && strstr(start, "RtlZeroMemory(&a->irq_log, sizeof(a->irq_log));") != NULL);
    free(dpc);
    free(start);
    free(src);
}

/* A8-L6: the devctl fence of agx_submit stays an internal counter (StartDevice's 0x1b probe waits on it). No DDI body that reports or
 * produces a fence for dxgkrnl reads it, and no FenceId/CurrentFence line of the glue (the DxgkCbNotifyInterrupt path: DmaFaulted
 * FaultedFenceId, DmaCompleted SubmissionFenceId) takes its value from it. Replaces the FR3-LOWS tripwire, which allowed the devctl fence only while SubmitCommand was a stub. */
TEST(glue_no_ddi_reports_the_devctl_fence) {
    static const char *const ddi[] = { "static NTSTATUS AgxDdiQueryCurrentFence(", "static NTSTATUS AgxDdiSubmitCommand(",
        "static NTSTATUS AgxDdiPreemptCommand(", "static NTSTATUS AgxDdiResetFromTimeout(" };
    char *src = slurp(GLUE);
    unsigned i;

    CHECK(src != NULL);
    for (i = 0; i < sizeof ddi / sizeof ddi[0]; i++) {
        char *b = src ? body_of(src, ddi[i]) : NULL;

        CHECK(b != NULL);
        CHECK(b == NULL || strstr(b, "agx_submit_fence") == NULL);
        free(b);
    }
    /* DxgkCbNotifyInterrupt path (report_sapt_fatal, AgxDdiInterruptRoutine, agx_wddm_poll_dpc): no line that names a fence id handed to
     * dxgkrnl (FenceId, CurrentFence) may take it from agx_submit_fence. The probe log of the 0x1b wait names neither and stays allowed. */
    for (const char *ln = src; ln && *ln;) {
        const char *e = strchr(ln, '\n');
        size_t n = e ? (size_t)(e - ln) : strlen(ln);
        char *l = malloc(n + 1);

        memcpy(l, ln, n);
        l[n] = 0;
        CHECK(!((strstr(l, "FenceId") || strstr(l, "CurrentFence")) && strstr(l, "agx_submit_fence")));
        free(l);
        ln = e ? e + 1 : NULL;
    }
    free(src);
}

/* A8-SWITCH (final-review-4 L-3, design note A8-SWITCH (a)): the two owner switches past AgxArmed are REG_DWORD values read in StartDevice
 * after AgxArmed and before the ladder, and turned into switches only by the core decoders (host-tested in test_bringup). No other glue line
 * writes either switch, and neither INF names a switch, so both are absent by default. */
static unsigned count_of(const char *t, const char *needle)
{
    unsigned n = 0;

    for (const char *p = t ? strstr(t, needle) : NULL; p; p = strstr(p + 1, needle))
        n++;
    return n;
}

TEST(glue_reads_both_owner_switches_after_agx_armed_and_only_through_the_core_decoders) {
    char *src = slurp(GLUE);
    char *start = src ? body_of(src, "static NTSTATUS AgxDdiStartDevice(") : NULL;
    char *inf = slurp("../../win/gpu/agxkmd/agxkmd.inf");
    char *dinf = slurp("../../win/gpu/agxkmd/dod/agxdod.inf");
    char *light = slurp("../../win/gpu/agxkmd/core/agx_gpu_light.c");
    char *inputs = light ? body_of(light, "void agx_gpu_light_inputs(") : NULL;

    /* S13a: the two owner switches past AgxArmed (A8-SWITCH) are gone from the normal start: their hw-queue questions are answered, the ladder boots with the shared-L2 write allowed and
     * RTKit buffer class 0x3, so those are inputs of the shared start (agx_gpu_light_inputs), not registry values. AgxArmed stays the arming gate; AgxFirstLight is a new opt-in. */
    CHECK(start != NULL);
    CHECK(inf != NULL);
    CHECK(dinf != NULL);
    CHECK(start && strstr(start, "L\"AgxArmed\"") == NULL && strstr(start, "L\"AgxFirstLight\"") == NULL); /* M1: both registry values are gone (StartMode / RenderJob parameters, wddm/agx_wddm_aux.h) */
    CHECK(start && strstr(start, "L\"" AGX_SWITCH_SHL2_WRITE_NAME "\"") == NULL && strstr(start, "L\"" AGX_SWITCH_RTKIT_BUF_FLAGS_NAME "\"") == NULL);
    CHECK(start && strstr(start, "agx_switch_") == NULL && strstr(start, "shl2_write_ok") == NULL && strstr(start, "rtkit_buf_flags") == NULL);
    CHECK(inputs != NULL);
    CHECK(inputs && strstr(inputs, "in->shl2_write_ok = 1;") != NULL && strstr(inputs, "in->rtkit_buf_flags = 0x3;") != NULL);
    /* the one remaining writer in the glue is the compiled-in consent of the AGX_INIT_PROBE variant (S1-B2: the dedicated H2-INIT binary; guarded by check_init_probe_gated.sh) */
    CHECK_EQ(count_of(src, "shl2_write_ok ="), 1);
    {
        const char *ifdef_pos = strstr(src, "#ifdef AGX_INIT_PROBE");
        const char *consent = strstr(src, "a->g.fw.params.shl2_write_ok = 1;");

        CHECK(ifdef_pos != NULL && consent != NULL && ifdef_pos < consent);
    }
    CHECK_EQ(count_of(src, "agx_switch_"), 0);
    /* the old guard `count_of(src, "buf_flags =") == 1` (the decoder was the one writer in the glue) in its new shape: no glue assigns the RTKit buffer class at all, the shared start's
     * inputs have exactly one writer (0x3) and agx_gpu_setup exactly one reader into the ladder */
    {
        char *sys = slurp("../../win/gpu/agxkmd/sys/agx_sys.c");
        char *gpu = slurp("../../win/gpu/agxkmd/core/agx_gpu.c");

        CHECK(sys != NULL && gpu != NULL);
        CHECK_EQ(count_of(src, "buf_flags ="), 0);
        CHECK_EQ(count_of(sys, "buf_flags ="), 0);
        CHECK_EQ(count_of(light, "rtkit_buf_flags ="), 1);
        CHECK_EQ(count_of(gpu, "rtkit_buf_flags ="), 1);
        free(gpu);
        free(sys);
    }
    /* neither INF sets a switch (nor AgxArmed nor AgxFirstLight): every switch is absent until the maintainer adds it */
    CHECK(inf && strstr(inf, "AgxHwq") == NULL && strstr(inf, "AgxArmed") == NULL && strstr(inf, "AgxFirstLight") == NULL);
    CHECK(dinf && strstr(dinf, "AgxHwq") == NULL && strstr(dinf, "AgxArmed") == NULL);
    free(inputs);
    free(light);
    free(dinf);
    free(inf);
    free(start);
    free(src);
}

/* AU4-4 review L-2: the _DSM row size of the shared L2 reaches the pre-check next to its base, and both are cleared before the evaluation. */
TEST(glue_passes_the_dsm_size_of_the_shared_l2_and_clears_it_first) {
    char *src = slurp(GLUE);
    char *fetch = src ? body_of(src, "static void agx_wddm_fetch_regions(") : NULL;

    CHECK(fetch != NULL);
    CHECK(before(fetch, "a->g.fw.params.shl2_size = 0;", "agx_dsm_fetch("));
    CHECK(before(fetch, "if (st != AGX_OK || !a->regions.present)", "a->g.fw.params.shl2_size = a->regions.size[AGX_RG_SHARED_L2];"));
    free(fetch);
    free(src);
}

/* final-review-4 L-1: the map_phys comment and log line name the shared L2 page too (it is the third user of the hook since AU4-4). */
TEST(glue_map_phys_names_the_shared_l2_page) {
    char *src = slurp("../../win/gpu/agxkmd/wddm/agx_os_wdm.c");
    char *mp = src ? body_of(src, "void *agx_os_wdm_map_phys(") : NULL;

    CHECK(mp != NULL);
    CHECK(mp && strstr(mp, "the shared L2 page") != NULL);
    free(mp);
    free(src);
}

/* A9-L1 (final-review-5 L-1): the glue keeps the L3 page the core marks. agx_os_wdm.c is WDK-only, so its text is checked; the core side
 * (the mark, the free-all of the unmarked blocks) is test_uat's slot2_map_overwritten_after_store_*. */
TEST(glue_free_all_skips_a_block_the_core_marked_with_keep_coherent) {
    char *src = slurp("../../win/gpu/agxkmd/wddm/agx_os_wdm.c");
    char *init = src ? body_of(src, "void agx_os_wdm_init(") : NULL;
    char *keep = src ? body_of(src, "static void agx_os_wdm_keep_coherent(") : NULL;
    char *all = src ? body_of(src, "void agx_os_wdm_free_all(") : NULL;
    char *alloc = src ? body_of(src, "static void *agx_os_wdm_mm_alloc(") : NULL;

    CHECK(init && strstr(init, "w->os.keep_coherent = agx_os_wdm_keep_coherent;") != NULL);
    /* the mark is set under the table lock, on the block whose start is va */
    CHECK(keep != NULL);
    CHECK(before(keep, "KeAcquireSpinLock(", "a->kept = 1;"));
    CHECK(before(keep, "a->kept = 1;", "KeReleaseSpinLock("));
    /* a new block starts unmarked (the struct n is not zeroed) before it enters the table */
    CHECK(alloc != NULL);
    CHECK(before(alloc, "a->kept = kept;", "w->allocs[w->nallocs++] = n;")); /* pool-001: 0 for a plain Mm block, 1 for a pool overflow block */
    /* free_all tests the mark before it releases, and never calls release on a marked entry */
    CHECK(all != NULL);
    CHECK(before(all, "if (w->allocs[i].kept)", "agx_os_wdm_release(&w->allocs[i]);"));
    CHECK(all && strstr(all, "agx_os_wdm_release(&w->allocs[--w->nallocs])") == NULL);
    free(init);
    free(keep);
    free(all);
    free(alloc);
    free(src);
}

/* the teardown comment names the exception, so the promise reads the same in the core, the header, the glue and the design */
TEST(glue_teardown_comment_names_the_keep_coherent_exception) {
    char *src = slurp(GLUE);
    const char *t = src ? strstr(src, "static void agx_wddm_tear_down(") : NULL;
    const char *c = (src && t) ? strstr(src, "agx_os.keep_coherent") : NULL;

    CHECK(t != NULL);
    CHECK(c != NULL && c < t);
    free(src);
}

/* S13a: the plain WDM host (sys/agx_sys.c) starts through the same shared core as the WDDM glue and the EL2 monitor, runs the first-light jobs before its poll timer, and refuses a stop. */
TEST(agxsys_starts_through_the_shared_core_runs_first_light_before_the_timer_and_refuses_the_stop) {
    char *src = slurp("../../win/gpu/agxkmd/sys/agx_sys.c");
    char *start = src ? body_of(src, "static NTSTATUS agxsys_start_hw(") : NULL;
    char *light = src ? body_of(src, "static void agxsys_first_light(") : NULL;
    char *jobs = src ? body_of(src, "static ULONG agxsys_run_jobs(") : NULL; /* the jobs were split out of first_light so the rerun IOCTL shares them */
    char *dpc = src ? body_of(src, "static VOID agxsys_poll_dpc(") : NULL;
    const char *q = src ? strstr(src, "case IRP_MN_QUERY_STOP_DEVICE:") : NULL;

    CHECK(start != NULL);
    CHECK(before(start, "agx_gpu_light_start(&a->g, &a->os.os, &cfg)", "agxsys_first_light(a)"));
    CHECK(before(start, "agxsys_first_light(a)", "agxsys_poll_start(a)")); /* the poll DPC must not be a second ring consumer while agx_gpu_wait runs */
    CHECK(start && strstr(start, "agx_bringup_run(") == NULL && strstr(start, "agx_fwring_bind(") == NULL && strstr(start, "agx_mm_start(") == NULL);
    CHECK(light != NULL);
    CHECK(before(light, "agx_gpu_light_queue_setup(&a->g", "agxsys_run_jobs(a)")); /* queue setup, then the jobs ... */
    CHECK(jobs != NULL);
    CHECK(before(jobs, "agx_gpu_light_compute(&a->g", "agx_gpu_light_render(&a->g")); /* ... which run compute 240 and then the render job */
    CHECK(jobs && strstr(jobs, "AGX UNRESOLVED(replay-source)") != NULL);
    CHECK(dpc != NULL);
    CHECK(before(dpc, "agx_gpu_poll_rtkit(&a->g", "agxsys_service(a)")); /* both roles' mailboxes, then the ring service (agx_gpu_drain_both inside it, shared with the interrupt DPC) */
    CHECK(q != NULL && before(q, "agx_gpu_light_stop(&a->g)", "STATUS_UNSUCCESSFUL"));
    CHECK(src && strstr(src, "agx_ksm_kernel_send(") == NULL && strstr(src, "agx_ksm_compute_send(") == NULL); /* the older partial copy of the sequence is gone */
    free(dpc);
    free(jobs);
    free(light);
    free(start);
    free(src);
}


/* Task H run B5: the text order that makes interrupt mode safe. The driver glue is built only by the Windows build (cl /W4 /WX); what a host test can pin is the order of the statements. */
TEST(agxsys_interrupt_mode_orders_arm_params_resources_connect_first_light_service_and_defaults_to_poll) {
    char *src = slurp("../../win/gpu/agxkmd/sys/agx_sys.c");
    char *start = src ? body_of(src, "static NTSTATUS agxsys_start_hw(") : NULL;
    char *isr = src ? body_of(src, "static BOOLEAN agxsys_isr(") : NULL;
    char *svc = src ? body_of(src, "static void agxsys_service(") : NULL;
    char *dis = src ? body_of(src, "static void agxsys_irq_disconnect_one(") : NULL;
    char *con = src ? body_of(src, "static void agxsys_irq_connect(") : NULL;
    char *sw = src ? body_of(src, "static VOID agxsys_storm_work(") : NULL;
    char *sync = src ? body_of(src, "static _Bool agxsys_sync_isr(") : NULL;
    char *dpc = src ? body_of(src, "static VOID agxsys_queue_dpc_routine(") : NULL;

    CHECK(start && isr && svc && dis && con && sw && sync && dpc);
    /* Q-H4: the mirror is armed before the parameters and the resource list are logged, the list before the windows are taken (the earlier runs lost the _CRS lines because the walk came first) */
    CHECK(before(start, "agx_os_wdm_logbuf_arm(", "agxsys_read_params(a)"));
    CHECK(before(start, "agxsys_read_params(a)", "agx_crs_log(&a->os.os, \"start\""));
    CHECK(before(start, "agx_crs_log(&a->os.os, \"start\"", "agxsys_take_resources(a, translated)"));
    /* the lines are connected after the shared start (the firmware's ready word) and before the first-light jobs; the ring service of the interrupt DPC starts after them, the poll timer after that */
    CHECK(before(start, "agx_gpu_light_start(&a->g, &a->os.os, &cfg)", "agxsys_irq_connect(a)"));
    CHECK(before(start, "agxsys_irq_connect(a)", "agxsys_first_light(a)"));
    CHECK(before(start, "agxsys_first_light(a)", "InterlockedExchange(&a->svc_on, 1)"));
    CHECK(before(start, "InterlockedExchange(&a->svc_on, 1)", "agxsys_poll_start(a)"));
    CHECK(before(start, "agx_crs_log(&a->os.os, \"summary\"", "agxsys_summary_start(a)"));
    /* connection only when the mask asks for it, and the default mask is 0 */
    CHECK(strstr(start, "if (a->prm.irq_mask != 0)") != NULL);
    CHECK(strstr(src, "#define AGXSYS_DEF_IRQ_MASK 0u") != NULL);
    CHECK(strstr(src, "#define AGXSYS_DEF_RENDER_JOB 0u") != NULL);
    /* the ISR: default-deny first, the same body as the WDDM glue, the guard judges what it found, the gfx1 vectors are not wired unless named */
    CHECK(before(isr, "if (!v->active)", "agx_rtkit_isr_gate(&a->g.dev)"));
    CHECK(before(isr, "agx_rtkit_isr_gate(&a->g.dev)", "agx_rtkit_isr_pull(&a->g.dev)"));
    CHECK(before(isr, "agx_rtkit_isr_pull(&a->g.dev)", "agx_irq_read_status(&a->g.dev)"));
    CHECK(before(isr, "agx_irq_dispatch(&a->g.dev, status", "agx_irqg_isr(&a->irqg"));
    CHECK(before(isr, "agx_irqg_isr(&a->irqg", "KeInsertQueueDpc(&a->queue_dpc"));
    CHECK(strstr(isr, "IoDisconnectInterruptEx") == NULL && strstr(isr, "ExAllocate") == NULL && strstr(isr, "agx_log(") == NULL); /* nothing a DIRQL routine must not do */
    CHECK(before(con, "a->vec[i].wanted = (a->prm.irq_mask & (1u << i)) != 0;", "IoConnectInterruptEx(&p)"));
    CHECK(strstr(con, "p.FullySpecified.SpinLock = &a->isr_lock;") != NULL);
    /* the sync form: gate, then KeSynchronizeExecution on the connected object, or the gate alone */
    CHECK(before(sync, "KeAcquireSpinLock(&d->sync_lock", "KeSynchronizeExecution(d->sync_intr"));
    /* a vector goes off the sync object under the gate BEFORE its object is disconnected, and the ISR is switched off before both */
    CHECK(before(dis, "InterlockedExchange(&v->active, 0)", "a->sync_intr = other;"));
    CHECK(before(dis, "a->sync_intr = other;", "IoDisconnectInterruptEx(&p)"));
    CHECK(before(dis, "IoDisconnectInterruptEx(&p)", "v->obj = NULL;"));
    /* the storm work item (PASSIVE_LEVEL) disconnects and puts the poll back to 1 ms */
    CHECK(before(sw, "agxsys_irq_disconnect_one(a, &a->vec[i])", "agxsys_poll_set_period(a, AGXSYS_POLL_PERIOD_MS)"));
    CHECK(strstr(sw, "STORM GUARD") != NULL);
    /* the interrupt DPC: accounting, mailbox, then the ring service only once the first-light jobs are done */
    CHECK(before(dpc, "agxsys_sync_isr(&d->os.os, agxsys_acct_fn", "agx_rtkit_dpc_drain(&d->g.dev"));
    CHECK(before(dpc, "agx_rtkit_dpc_drain(&d->g.dev", "if (d->svc_on)"));
    CHECK(before(dpc, "if (d->svc_on)", "agxsys_service(d)"));
    CHECK(strstr(svc, "agx_gpu_drain_both(&a->g)") != NULL && strstr(svc, "agx_submit_poll(") != NULL);
    free(dpc); free(sync); free(sw); free(con); free(dis); free(svc); free(isr); free(start); free(src);
}

TEST(agxsys_stop_paths_disconnect_the_interrupts_after_the_poll_stops_and_before_the_teardown) {
    char *src = slurp("../../win/gpu/agxkmd/sys/agx_sys.c");
    const char *stop = src ? strstr(src, "case IRP_MN_STOP_DEVICE:") : NULL;
    const char *rem = src ? strstr(src, "case IRP_MN_REMOVE_DEVICE:") : NULL;
    const char *hw = src ? strstr(src, "static void agxsys_stop_hw_locked(") : NULL; /* agxsys_stop_hw only wraps it in the job mutex */
    const char *det = src ? strstr(src, "static _Bool agxsys_detach(") : NULL;

    CHECK(stop && rem && hw && det);
    /* both paths go through agxsys_stop_hw; it stops the poll first, then detaches, and the old teardown disconnects the interrupts before it frees anything */
    CHECK(before(stop, "agxsys_stop_hw(a", "agxsys_pass_down"));
    CHECK(before(rem, "agxsys_stop_hw(a", "IoCallDriver(lower, Irp)"));
    CHECK(before(hw, "agxsys_poll_stop(a);", "agxsys_detach(a, via)"));
    CHECK(before(hw, "agxsys_detach(a, via)", "agxsys_irq_disconnect_all(a);"));
    CHECK(before(hw, "agxsys_irq_disconnect_all(a);", "agxsys_tear_down(a);"));
    /* the detach quiesces the roles, then disconnects the interrupts, then captures the descriptor; the windows are unmapped last */
    CHECK(before(det, "agx_rtkit_suspend(", "agxsys_irq_disconnect_all(a);"));
    CHECK(before(det, "agxsys_irq_disconnect_all(a);", "agx_desc_capture(desc, &c)"));
    CHECK(before(det, "agx_desc_seal(desc);", "agx_os_wdm_unmap_all(&a->os);"));
    free(src);
}

TEST(agxsys_inf_carries_the_parameter_defaults_with_poll_mode_and_no_render_job) {
    char *inf = slurp("../../win/gpu/agxkmd/sys/agxsys.inf");

    CHECK(inf != NULL);
    CHECK(strstr(inf, "HKR,Parameters,IrqMask,0x00010003,0") != NULL);
    CHECK(strstr(inf, "HKR,Parameters,RenderJob,0x00010003,0") != NULL);
    CHECK(strstr(inf, "AddReg        = agxsys_Params") != NULL);
    free(inf);
}

/* F1 of the review: both glues hand the armed log mirror to the shared start through the cfg (the start used to publish the mirror PA at handoff+0x10 in every build;
 * without it `hwprobe agxlog` has nothing to read). */
TEST(both_glues_pass_the_armed_log_mirror_to_the_shared_start_after_arming_it) {
    char *w = slurp(GLUE);
    char *ws = w ? body_of(w, "static NTSTATUS AgxDdiStartDevice(") : NULL;
    char *y = slurp("../../win/gpu/agxkmd/sys/agx_sys.c");
    char *ys = y ? body_of(y, "static NTSTATUS agxsys_start_hw(") : NULL;
    const char *asg = "cfg.logbuf = agx_logbuf_armed(&a->os.logbuf) ? &a->os.logbuf : NULL;";

    CHECK(ws != NULL && ys != NULL);
    CHECK(before(ws, "agx_os_wdm_logbuf_arm(", asg));
    CHECK(before(ws, asg, "agx_gpu_light_start(&a->g, &a->os.os, &cfg)"));
    CHECK(before(ys, "agx_os_wdm_logbuf_arm(", asg));
    CHECK(before(ys, asg, "agx_gpu_light_start(&a->g, &a->os.os, &cfg)"));
    free(ys);
    free(y);
    free(ws);
    free(w);
}

TEST(agxsys_and_wddm_place_their_ksm_buffers_with_the_va_allocator) {
    char *w = slurp(GLUE);
    char *ws = w ? body_of(w, "static NTSTATUS AgxDdiStartDevice(") : NULL;
    char *y = slurp("../../win/gpu/agxkmd/sys/agx_sys.c");
    char *ys = y ? body_of(y, "static NTSTATUS agxsys_start_hw(") : NULL;

    /* M1: the WDDM glue takes the hardware-proven agxsys inputs (VA allocator in the bit-40 window, the M5 Pro constant power set, read_only 0); it used the fixed layout before, which no hardware run ever covered.
     * A descriptor written by either driver says the same (AGX_DESC_F_GEN_LAYOUT) and either can attach to the other's firmware. */
    CHECK(ws != NULL && ys != NULL);
    CHECK(before(ys, "cfg.ksm_gen_valloc = 1;", "agx_gpu_light_start(&a->g, &a->os.os, &cfg)"));
    CHECK(before(ws, "cfg.ksm_gen_valloc = 1;", "agx_gpu_light_start(&a->g, &a->os.os, &cfg)"));
    CHECK(before(ws, "agx_gpu_light_adt_m5pro(&cfg.adt)", "agx_gpu_light_start(&a->g, &a->os.os, &cfg)"));
    free(ys);
    free(y);
    free(ws);
    free(w);
}

/* F5 of the review: the core's read-back sites (agx_gpu_rec_sync, agx_gpu_regs_ok, the fwring read pointer, the job output buffers) were written for the monitor's `dc civac`, a clean
 * AND invalidate, and read the line again right after the call. Under WDM the dcache_clean hook therefore does both, in that order (write back, then drop the CPU's copy), so those
 * sites see the coprocessor's stores; the EL2 monitor's own hook is unchanged. */
TEST(wdm_dcache_clean_writes_back_then_invalidates_like_the_monitors_civac) {
    char *src = slurp("../../win/gpu/agxkmd/wddm/agx_os_wdm.c");
    char *fl = src ? body_of(src, "static void agx_os_wdm_flush(") : NULL;
    char *cl = src ? body_of(src, "static void agx_os_wdm_dcache_clean(") : NULL;

    CHECK(fl != NULL && cl != NULL);
    /* the one lookup of the block, then the clean (ReadOperation FALSE) and the invalidate (TRUE) on its MDL */
    CHECK(fl && before(fl, "KeFlushIoBuffers((PMDL)mdl, FALSE, TRUE)", "KeFlushIoBuffers((PMDL)mdl, TRUE, TRUE)"));
    CHECK(cl && strstr(cl, "AGX_OS_WDM_FLUSH_CLEAN | AGX_OS_WDM_FLUSH_INVAL") != NULL);
    CHECK(src && strstr(src, "w->os.dcache_inval = agx_os_wdm_dcache_inval;") != NULL); /* the inval-only hook stays (job output buffers) */
    free(cl);
    free(fl);
    free(src);
}

/* S6 of the second driver-night list, rewritten for M2 (asynchronous submission): the submit DDI of the WDDM glue copies the UMD's private data into the queue, a system thread hands it to
 * agx_gpu_submit_render_proc. The physical DxgkDdiSubmitCommand is _IRQL_requires_(DISPATCH_LEVEL) (d3dkmddi.h) and cannot run the core's PASSIVE_LEVEL waits, so the core call sits behind
 * DxgkDdiSubmitCommandVirtual (PASSIVE_LEVEL). */
TEST(glue_submit_virtual_queues_the_umd_private_data_and_the_thread_runs_the_core_with_the_process_extents_while_the_poll_dpc_stands_still) {
    char *src = slurp(GLUE);
    char *b = src ? body_of(src, "static NTSTATUS AgxDdiSubmitCommandVirtual(") : NULL;
    char *run = src ? body_of(src, "static agx_status agx_wddm_run_req(") : NULL;
    char *dpc = src ? body_of(src, "static VOID agx_wddm_poll_dpc(") : NULL;
    char *phys = src ? body_of(src, "static NTSTATUS AgxDdiSubmitCommand(") : NULL;

    CHECK(src != NULL && b != NULL && run != NULL && dpc != NULL && phys != NULL);
    /* the request: a copy of the private data (dxgkrnl's is valid for the call only), pushed under the lock, the thread woken; no core code runs in the DDI itself */
    CHECK(b && strstr(b, "RtlCopyMemory(rq->blob, pSubmitCommand->pDmaBufferPrivateData, rq->len)") != NULL && strstr(b, "agx_subq_push(&a->sq, pSubmitCommand->SubmissionFenceId") != NULL);
    CHECK(b && before(b, "RtlCopyMemory(rq->blob", "agx_subq_push(") && before(b, "agx_subq_push(", "KeSetEvent(&a->sq_event"));
    CHECK(b && strstr(b, "agx_gpu_submit_render") == NULL && strstr(b, "KeFlushQueuedDpcs") == NULL);
    CHECK(b && before(b, "pSubmitCommand->pDmaBufferPrivateData != NULL", "agx_subq_push(")); /* a missing buffer is refused before anything is queued (agx_scv_check, D3D11-PATH D.13) */
    CHECK(b && strstr(b, "agx_scv_check(pSubmitCommand->hContext != NULL") != NULL && strstr(b, "pSubmitCommand->DmaBufferPrivateDataSize, AGX_SUBMIT_PRIV_MAX)") != NULL);
    /* D.13: a failing return is a device removal by dxgkrnl: every one goes through agx_wddm_scv_fail (logged, crumbed, counted), none is bare */
    CHECK(b && strstr(b, "return STATUS_INVALID_PARAMETER") == NULL && strstr(b, "return STATUS_NO_MEMORY") == NULL && strstr(b, "return STATUS_DEVICE_BUSY") == NULL && strstr(b, "return st;") == NULL);
    CHECK(b && strstr(b, "agx_wddm_scv_fail(a, pSubmitCommand, 101,") != NULL && strstr(b, "agx_wddm_scv_fail(a, pSubmitCommand, 102,") != NULL && strstr(b, "agx_wddm_scv_fail(a, pSubmitCommand, 103,") != NULL);
    /* the thread's call: the DXGK context's own instance, the process's extents (a snapshot taken under the paging lock), the limits of the context's own shader base, the cache hook */
    CHECK(run && strstr(run, "agx_gpu_submit_render_proc(&a->g, c->rc, &a->sq_snap, agx_wddm_cache_cb, a, rq->blob, rq->len, &lim, AGX_WDDM_SUBMIT_MS, &res)") != NULL);
    CHECK(run && strstr(run, "lim.usc_exec_base = c->usc_exec_base;") != NULL && strstr(run, "lim.max_passes = AGX_SUBMIT_MAX_PASSES;") != NULL);
    CHECK(run && before(run, "agx_wddm_mm_lock(a);", "agx_vmap_copy(&a->sq_snap, &c->proc->vm)") && before(run, "agx_vmap_copy(&a->sq_snap, &c->proc->vm)", "agx_wddm_mm_unlock(a);"));
    /* one submission at a time, the poll DPC out of the way (single consumer of the outboxes and rings) before the core runs, released after it */
    CHECK(run && before(run, "agx_wddm_gate_enter(a)", "agx_gpu_submit_render_proc(") && before(run, "agx_gpu_submit_render_proc(", "agx_wddm_gate_leave(a)"));
    CHECK(src && strstr(src, "static BOOLEAN agx_wddm_gate_enter(AGX_ADAPTER *a)\n{\n    if (InterlockedCompareExchange(&a->submit_busy, 1, 0) != 0)") != NULL);
    CHECK(dpc && before(dpc, "if (a->submit_busy)", "agx_gpu_poll_rtkit(&a->g"));
    /* what stays open is named, nothing is guessed */
    CHECK(src && strstr(src, "AGX UNRESOLVED(residency)") != NULL && strstr(src, "AGX UNRESOLVED(submit-ddi)") != NULL && strstr(src, "AGX UNRESOLVED(umd-private-data-size)") != NULL);
    /* the physical entry (DISPATCH_LEVEL) does not run the core */
    CHECK(phys && strstr(phys, "agx_gpu_submit_render") == NULL && strstr(phys, "STATUS_NOT_IMPLEMENTED") != NULL);
    CHECK(src && strstr(src, "init.DxgkDdiSubmitCommandVirtual = AgxDdiSubmitCommandVirtual;") != NULL);
    free(phys);
    free(dpc);
    free(run);
    free(b);
    free(src);
}

/* D3D11-PATH D.30: every queue entry carries its push time; the 100 ms watchdog tick names an entry older than 2 s (why, on what) and unblocks only the one nothing but the thread holds, by
 * signalling the thread: it never reports a fence itself (fence order, 0x119). The health tick and GPUDIAG print the queue per context. */
TEST(glue_queue_state_line_and_the_stuck_watchdog_name_the_wait_and_only_kick_the_thread) {
    char *src = slurp(GLUE);
    char *scv = src ? body_of(src, "static NTSTATUS AgxDdiSubmitCommandVirtual(") : NULL;
    char *eo = src ? body_of(src, "static BOOLEAN agx_wddm_empty_in_order(AGX_ADAPTER *a, UINT fence, UINT node, UINT engine, HANDLE ctx, const char *kind)\n{") : NULL;
    char *wd = src ? body_of(src, "static VOID agx_wddm_sq_watchdog(") : NULL;
    char *sc = src ? body_of(src, "static void agx_wddm_sq_stuck_check(AGX_ADAPTER *a)\n{") : NULL;
    char *ht = src ? body_of(src, "static void agx_wddm_health_tick(AGX_ADAPTER *a)\n{") : NULL;
    char *ql = src ? body_of(src, "static void agx_wddm_queue_log(AGX_ADAPTER *a)\n{") : NULL;

    CHECK(src != NULL && scv != NULL && eo != NULL && wd != NULL && sc != NULL && ht != NULL && ql != NULL);
    CHECK(scv && before(scv, "agx_subq_push(", "agx_subq_stamp(&a->sq, idx, agx_wddm_now_ms());") && before(scv, "agx_subq_stamp(", "KeReleaseSpinLock(&a->sq_lock, irql);"));
    CHECK(eo && before(eo, "agx_subq_push(", "agx_subq_stamp(&a->sq, idx, agx_wddm_now_ms());") && before(eo, "agx_subq_stamp(", "KeReleaseSpinLock(&a->sq_lock, irql);"));
    CHECK(src && strstr(src, "#define AGX_WDDM_STUCK_MS 2000\n") != NULL);
    CHECK(wd && before(wd, "agx_subq_watchdog(", "agx_wddm_sq_stuck_check(a);"));
    CHECK(sc && strstr(sc, "agx_subq_stuck(&a->sq, agx_wddm_now_ms(), AGX_WDDM_STUCK_MS, a->tdr_hold != 0,") != NULL);
    CHECK(sc && before(sc, "if (act == AGX_SQU_KICK) {", "KeSetEvent(&a->sq_event") && strstr(sc, "agx_wddm_report(") == NULL && strstr(sc, "agx_subq_finish(") == NULL);
    CHECK(sc && strstr(sc, "agx_wddm_ev(a, AGX_EV_STUCK,") != NULL && strstr(sc, "agx_log(&a->os.os, \"agxkmd: queue STUCK:") != NULL);
    CHECK(ht && strstr(ht, "agx_wddm_queue_log(a);") != NULL);
    CHECK(ql && strstr(ql, "agx_log(&a->os.os, \"agxkmd: queue ctx %p: queued %u running %u empty %u, oldest fence %u age %llu ms, waits on %s (fence %u)") != NULL);
    CHECK(src && strstr(src, "\"GPUDIAG queue: entries \"") != NULL && strstr(src, "\"GPUDIAG qctx \"") != NULL);
    free(ql);
    free(ht);
    free(sc);
    free(wd);
    free(eo);
    free(scv);
    free(src);
}

/* M2: completion. Exactly one report per request (agx_subq_finish decides), COMPLETED through the same thunk as the empty submissions, a FAULTED result too (REFUSE-FENCE-0x119.md: the thunk has
 * no DMA_FAULTED form), the watchdog is a timer DPC that reports and does not touch the core, and the thread / timer are stopped first thing in the stop path. */
TEST(glue_completion_reports_each_fence_once_completed_or_faulted_and_the_watchdog_and_stop_exist) {
    char *src = slurp(GLUE);
    char *th = src ? body_of(src, "static VOID agx_wddm_sq_thread(") : NULL;
    char *wd = src ? body_of(src, "static VOID agx_wddm_sq_watchdog(") : NULL;
    char *thunk = src ? body_of(src, "static BOOLEAN agx_wddm_fence_thunk(") : NULL;
    char *stop = src ? body_of(src, "static void agx_wddm_stop_hw(AGX_ADAPTER *a, const char *via)") : NULL;
    char *sq = src ? body_of(src, "static void agx_wddm_sq_stop(AGX_ADAPTER *a)\n{") : NULL;
    char *rst = src ? body_of(src, "static NTSTATUS AgxDdiResetFromTimeout(") : NULL;

    CHECK(src != NULL && th != NULL && wd != NULL && thunk != NULL && stop != NULL);
    CHECK(th && before(th, "agx_subq_take(", "agx_wddm_run_req(") && before(th, "agx_wddm_run_req(", "agx_subq_finish(") && before(th, "agx_subq_finish(", "agx_wddm_report("));
    CHECK(th && strstr(th, "if (agx_subq_report_completes(rep)) {") != NULL && strstr(th, "agx_dmafence_complete(&a->dmafence, rq.fence)") != NULL && strstr(th, "rep == AGX_SQR_FAULTED") != NULL);
    CHECK(th && strstr(th, "STATUS_GRAPHICS_GPU_EXCEPTION_ON_DEVICE") == NULL);
    CHECK(thunk && strstr(thunk, "notify.InterruptType = DXGK_INTERRUPT_DMA_COMPLETED;") != NULL && strstr(thunk, "notify.InterruptType = DXGK_INTERRUPT_DMA_FAULTED;") == NULL &&
          before(thunk, "DxgkCbNotifyInterrupt", "DxgkCbQueueDpc"));
    CHECK(src && strstr(src, "a->dxgk.DxgkCbSynchronizeExecution(a->dxgk.DeviceHandle, agx_wddm_fence_thunk, &f, 0, &ret)") != NULL);
    CHECK(wd && strstr(wd, "agx_subq_watchdog(&a->sq") != NULL && strstr(wd, "agx_gpu_") == NULL && strstr(wd, "agx_wddm_report(") != NULL);
    CHECK(stop && before(stop, "agx_wddm_sq_stop(a);", "KeWaitForSingleObject(&a->job_mutex"));
    CHECK(sq && before(sq, "KeCancelTimer(&a->sq_timer)", "KeSetEvent(&a->sq_event") && before(sq, "KeSetEvent(&a->sq_event", "KeWaitForSingleObject(a->sq_thread"));
    /* M2R: ResetFromTimeout is no longer a failing stub: the shared recovery (forced), then the adapter-wide fence rule; it fails only when the recovery failed (dxgkrnl then bug checks [doc]) */
    CHECK(rst && strstr(rst, "return STATUS_NOT_IMPLEMENTED;") == NULL && strstr(rst, "agx_wddm_engine_recover(a, \"ResetFromTimeout\", TRUE, &ab)") != NULL && strstr(rst, "if (!NT_SUCCESS(st))") != NULL);
    CHECK(rst && before(rst, "agx_wddm_engine_recover(", "agx_dmafence_complete(&a->dmafence, sub)") && strstr(rst, "return STATUS_SUCCESS;") != NULL);
    free(rst);
    free(sq);
    free(stop);
    free(thunk);
    free(wd);
    free(th);
    free(src);
}

/* M2R: TDR (text over the glue; the Windows code is compiled by check_wdk_syntax.sh and cl on build-vm, never run here): the preemption DDI succeeds and reports DMA_PREEMPTED (an error = bugcheck 0x119 [doc]),
 * a hung core call is not reported by the thread, QueryEngineStatus is truthful, ResetEngine runs the shared recovery and returns the aborted fence, the caps follow the registry value, the watchdog is a backstop. */
TEST(glue_tdr_preempt_succeeds_hung_is_not_reported_engine_reset_recovers_and_caps_follow_the_registry) {
    char *src = slurp(GLUE);
    char *pre = src ? body_of(src, "static NTSTATUS AgxDdiPreemptCommand(") : NULL;
    char *th = src ? body_of(src, "static VOID agx_wddm_sq_thread(") : NULL;
    char *qes = src ? body_of(src, "static NTSTATUS AgxDdiQueryEngineStatus(") : NULL;
    char *re = src ? body_of(src, "static NTSTATUS AgxDdiResetEngine(") : NULL;
    char *rec = src ? body_of(src, "static NTSTATUS agx_wddm_engine_recover(") : NULL;
    char *rs = src ? body_of(src, "static NTSTATUS AgxDdiRestartFromTimeout(") : NULL;
    char *thunk = src ? body_of(src, "static BOOLEAN agx_wddm_fence_thunk(") : NULL;

    CHECK(pre && strstr(pre, "NOT_IMPLEMENTED") == NULL && strstr(pre, "return STATUS_SUCCESS;") != NULL && strstr(pre, "agx_wddm_preempt_try(a)") != NULL);
    CHECK(thunk && strstr(thunk, "DXGK_INTERRUPT_DMA_PREEMPTED") != NULL && strstr(thunk, "LastCompletedFenceId") != NULL);
    /* the thread: a hung core call marks the slot and reports nothing, before the finish / report */
    CHECK(th && before(th, "agx_wddm_run_req(", "agx_subq_mark_hung(") && before(th, "agx_subq_mark_hung(", "agx_subq_finish(") && strstr(th, "a->tdr_hold ? -1 : agx_subq_take(") != NULL);
    CHECK(qes && strstr(qes, "Responsive") != NULL && strstr(qes, "eng_hung") != NULL && strstr(qes, "STATUS_NOT_IMPLEMENTED") == NULL && strstr(qes, "return STATUS_SUCCESS;") != NULL);
    CHECK(re && strstr(re, "agx_wddm_engine_recover(a, \"ResetEngine\", FALSE, &ab)") != NULL && strstr(re, "LastAbortedFenceId = ab") != NULL && strstr(re, "NOT_IMPLEMENTED") == NULL);
    /* the recovery: hold, gate, core recovery, abort silently (no report call in it), release the hold */
    CHECK(rec && before(rec, "a->tdr_hold = 1;", "agx_wddm_gate_enter(a)") && before(rec, "agx_wddm_gate_enter(a)", "agx_gpu_hang_recover(") && before(rec, "agx_gpu_hang_recover(", "    if (started)\n        n = agx_wddm_abort_queue(a, last_aborted);") &&
          before(rec, "    if (started)\n        n = agx_wddm_abort_queue(a, last_aborted);", "agx_wddm_gate_leave(a);\n    InterlockedExchange(&a->tdr_hold, 0);") && strstr(rec, "agx_wddm_report(") == NULL && strstr(rec, "DxgkCbNotifyInterrupt") == NULL);
    CHECK(rec && strstr(rec, "hr.recovered") != NULL && strstr(rec, "STATUS_DEVICE_HARDWARE_ERROR") != NULL);
    CHECK(rs && strstr(rs, "return STATUS_SUCCESS;") != NULL && strstr(rs, "NOT_IMPLEMENTED") == NULL);
    CHECK(src && strstr(src, "c.SupportPerEngineTDR = a->prm.per_engine_tdr ? 1 : 0;") != NULL);
    CHECK(src && strstr(src, "#define AGX_WDDM_WATCHDOG_MS 60000") != NULL);
    free(thunk);
    free(rs);
    free(rec);
    free(re);
    free(qes);
    free(th);
    free(pre);
    free(src);
}

/* TDRCTX.md: CreateContext no longer fails with a bare STATUS_DEVICE_BUSY when the submit gate is taken by a core call (dxgkrnl turns it into E_FAIL from pfnCreateContextVirtualCb): it waits
 * for the gate, bounded and in 1 ms steps, and a refusal after the wait is logged and counted. */
TEST(tdrctx_create_context_waits_for_the_submit_gate_and_never_refuses_it_silently) {
    char *src = slurp(GLUE);
    char *slot = src ? body_of(src, "static NTSTATUS agx_wddm_ctx_slot(") : NULL;
    const char *p;

    CHECK(src != NULL && slot != NULL);
    CHECK(slot && strstr(slot, "if (!agx_wddm_gate_enter(a))\n        return STATUS_DEVICE_BUSY;") == NULL); /* the old immediate refusal */
    CHECK(slot && before(slot, "for (tries = 0; !agx_wddm_gate_enter(a); tries++) {", "agx_gpu_rctx_pool_next_heap_bytes("));
    CHECK(slot && before(slot, "if (tries > AGX_WDDM_CTX_GATE_MS) {", "KeDelayExecutionThread(KernelMode, FALSE, &d);"));
    CHECK(slot && strstr(slot, "d.QuadPart = -10000; /* 1 ms */") != NULL);
    /* every STATUS_DEVICE_BUSY of the slot path comes after the refusal line and the counter */
    for (p = slot ? strstr(slot, "return STATUS_DEVICE_BUSY;") : NULL; p != NULL; p = strstr(p + 1, "return STATUS_DEVICE_BUSY;")) {
        const char *log = strstr(slot, "CreateContext refused: the device gate was not free");
        const char *cnt = strstr(slot, "InterlockedIncrement(&a->ctx_gate_refused)");

        CHECK(log != NULL && cnt != NULL && cnt < log && log < p);
    }
    /* the wait covers a core call in flight */
    CHECK(src && strstr(src, "#define AGX_WDDM_CTX_GATE_MS (AGX_WDDM_SUBMIT_MS + 500)") != NULL);
    /* the counters reach the GPUDIAG line */
    CHECK(src && before(src, "agx_dsink_str(&s, \" ctx_gate_waited \");", "agx_dsink_str(&s, \" ctx_gate_refused \");"));
    free(slot);
    free(src);
}

/* F8 / F9 of review 2 (text matches over the glue, the Windows code is not built here): the submit DDI asserts PASSIVE_LEVEL before it touches anything; the thread says what is not safe about the
 * open ISR gate; the README states the M2 behaviour; the OS layer provides pool memory for the blob copy */
TEST(glue_submit_virtual_asserts_passive_level_says_the_isr_gate_caveat_and_the_readme_describes_the_asynchronous_completion) {
    char *src = slurp(GLUE);
    char *b = src ? body_of(src, "static NTSTATUS AgxDdiSubmitCommandVirtual(") : NULL;
    char *rd = slurp("../../win/gpu/agxkmd/README.md");
    char *os = slurp("../../win/gpu/agxkmd/wddm/agx_os_wdm.c");

    CHECK(b != NULL && rd != NULL && os != NULL);
    CHECK(b && strstr(b, "NT_ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);") != NULL);
    CHECK(b && before(b, "NT_ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);", "agx_subq_push("));
    CHECK(rd && strstr(rd, "AGX UNRESOLVED(fence-completion)") != NULL && strstr(rd, "DXGK_INTERRUPT_DMA_FAULTED") != NULL && strstr(rd, "watchdog") != NULL && strstr(rd, "SubmissionFenceId") != NULL &&
          strstr(rd, "open-ISR-gate caveat") != NULL);
    CHECK(os && strstr(os, "w->os.alloc_pool = agx_os_wdm_alloc_pool;") != NULL && strstr(os, "ExAllocatePool2(POOL_FLAG_NON_PAGED, bytes, AGX_OS_WDM_POOL_TAG)") != NULL &&
          strstr(os, "w->os.free_pool = agx_os_wdm_free_pool;") != NULL);
    free(os);
    free(rd);
    free(b);
    free(src);
}

TEST(agxsys_has_no_job_entry_and_does_not_call_the_submit_function) {
    char *y = slurp("../../win/gpu/agxkmd/sys/agx_sys.c");

    CHECK(y != NULL);
    CHECK(y && strstr(y, "agx_gpu_submit_render") == NULL); /* no IOCTL interface: its jobs are the first-light sequence only */
    free(y);
}

/* ---- M1: the render-only adapter's life cycle, breadcrumbs and control channel (source-text contracts; the Windows code is built on the VM, not run) ---- */

TEST(m1_detach_orders_disarm_quiesce_capture_seal_unmap_like_agxsys) {
    char *src = slurp("../../win/gpu/agxkmd/wddm/agx_life.c");
    char *det = src ? body_of(src, "_Bool agx_life_detach(") : NULL;
    char *ref = slurp("../../win/gpu/agxkmd/sys/agx_sys.c");
    char *rd = ref ? body_of(ref, "static _Bool agxsys_detach(") : NULL;

    CHECK(det != NULL && rd != NULL);
    /* the same order as the hardware-proven agxsys_detach: both outboxes disarmed (the ISR / DPC leave the device), both roles quiesced role 1 then 0, the descriptor captured, sealed and written through, the log
     * page copied and the mirror disarmed, and only then the windows and the range are unmapped; the interrupt disconnect of agxsys has no counterpart (dxgkrnl owns the object), the disarm is what makes the ISR a no-op */
    CHECK(before(det, "agx_rtkit_rx_disarm(", "agx_rtkit_suspend("));
    CHECK(before(det, "agx_rtkit_suspend(", "agx_desc_capture(desc, &c)"));
    CHECK(before(det, "agx_desc_capture(desc, &c)", "agx_desc_seal(desc);"));
    CHECK(before(det, "agx_desc_seal(desc);", "/* written through to memory"));
    CHECK(before(det, "agx_os_wdm_logbuf_copy(w, l->snap", "agx_os_wdm_logbuf_disarm(w)"));
    CHECK(before(det, "agx_os_wdm_logbuf_disarm(w)", "agx_os_wdm_unmap_all(w)"));
    CHECK(before(det, "agx_os_wdm_unmap_all(w)", "agx_os_wdm_persist_unmap(w)"));
    CHECK(det && strstr(det, "agxkmd: stop: DETACHED (%s) cycle %u") != NULL);
    CHECK(rd && strstr(rd, "AP_PWR_STATE") != NULL && before(rd, "agx_rtkit_rx_disarm(", "agx_rtkit_suspend("));
    free(rd);
    free(ref);
    free(det);
    free(src);
}

TEST(m1_start_logs_boot_and_attach_done_and_decides_before_the_core_start) {
    char *src = slurp(GLUE);
    char *life = slurp("../../win/gpu/agxkmd/wddm/agx_life.c");
    char *start = src ? body_of(src, "static NTSTATUS AgxDdiStartDevice(") : NULL;

    CHECK(start != NULL && life != NULL);
    CHECK(before(start, "agx_life_decide(&a->g", "agx_life_attach(&a->g"));
    CHECK(before(start, "agx_life_decide(&a->g", "agx_gpu_light_start(&a->g"));
    CHECK(start && strstr(start, "agxkmd: start: ATTACH done, cycle %u") != NULL && strstr(start, "agxkmd: start: BOOT done") != NULL);
    CHECK(life && strstr(life, "agxkmd: start: BOOT (") != NULL && strstr(life, "agxkmd: start: REFUSED") != NULL);
    CHECK(start && strstr(start, "a->os.logbuf.keep_prefix = \"agxkmd:\";") != NULL);
    free(start);
    free(life);
    free(src);
}

TEST(m1_every_driver_entry_add_device_and_start_step_leaves_a_breadcrumb) {
    char *src = slurp(GLUE);
    char *de = src ? body_of(src, "NTSTATUS DriverEntry(") : NULL;
    char *ad = src ? body_of(src, "static NTSTATUS AgxDdiAddDevice(") : NULL;
    char *st = src ? body_of(src, "static NTSTATUS AgxDdiStartDevice(") : NULL;
    char *aux = slurp("../../win/gpu/agxkmd/wddm/agx_wddm_aux.c");
    char *tr = aux ? body_of(aux, "void agx_trace(") : NULL;
    static const char *const de_steps[] = {"DriverEntry enter", "DriverEntry DDI table filled", "DriverEntry DxgkInitialize", "DriverEntry done"};
    static const char *const st_steps[] = {"StartDevice enter", "StartDevice DxgkCbGetDeviceInformation", "StartDevice resources", "StartDevice dsm regions", "StartDevice stub done", "StartDevice done"};
    size_t i;

    CHECK(de != NULL && ad != NULL && st != NULL && tr != NULL);
    for (i = 0; i < sizeof de_steps / sizeof de_steps[0]; i++)
        CHECK(de && strstr(de, de_steps[i]) != NULL);
    for (i = 0; i < sizeof st_steps / sizeof st_steps[0]; i++)
        CHECK(st && strstr(st, st_steps[i]) != NULL);
    CHECK(ad && strstr(ad, "AddDevice enter") != NULL && strstr(ad, "AddDevice done") != NULL && strstr(ad, "AddDevice alloc") != NULL);
    /* a failing StartDevice step goes through agx_trace with fail = 1 (LastStartFail); the status is printed as the NTSTATUS */
    CHECK(tr && strstr(tr, "L\"LastStep\"") != NULL && strstr(tr, "L\"LastStartFail\"") != NULL && strstr(tr, "status 0x%08lx") != NULL);
    CHECK(src && strstr(src, "agx_trace(step, status, 1)") != NULL);
    free(tr);
    free(aux);
    free(st);
    free(ad);
    free(de);
    free(src);
}

TEST(m1_control_device_is_created_in_adddevice_and_deleted_after_the_last_removedevice_not_pinning_the_image) {
    char *src = slurp(GLUE);
    char *de = src ? body_of(src, "NTSTATUS DriverEntry(") : NULL;
    char *aux = slurp("../../win/gpu/agxkmd/wddm/agx_wddm_aux.c");
    char *cr = aux ? body_of(aux, "long agx_ctl_create(") : NULL;
    char *io = aux ? body_of(aux, "static NTSTATUS agx_ctl_dispatch_ioctl(") : NULL;

    CHECK(de != NULL && cr != NULL && io != NULL);
    /* 006: nothing in DriverEntry may own a device object (it pins the image); AddDevice creates, the RemoveDevice wrapper deletes after the crumb file flush */
    {
        char *ad = src ? body_of(src, "static NTSTATUS AgxDdiAddDevice(") : NULL;
        char *rm = src ? body_of(src, "static NTSTATUS AgxCk_RemoveDevice(") : NULL;

        CHECK(strstr(de, "agx_ctl_create") == NULL && strstr(de, "agx_ctl_hook") == NULL);
        CHECK(ad && before(ad, "agx_ctl_create(g_drv)", "agx_ctl_snapshot_buffer()") && before(ad, "agx_ctl_create(g_drv)", "agx_ctl_hook(g_drv"));
        CHECK(rm && before(rm, "agx_crumb_pcr_flush(\"RemoveDevice\")", "agx_ctl_delete()"));
        free(ad);
        free(rm);
    }
    /* the control channel never fails the driver: the create result is traced, not returned; the device is admin-only and named (an unnamed one is what IoCreateDeviceSecure refused in inst-001) */
    CHECK(de && strstr(de, "return agx_ctl_create") == NULL);
    CHECK(cr && strstr(cr, "IoCreateDeviceSecure(") != NULL && strstr(cr, "(A;;GA;;;SY)(A;;GA;;;BA)") != NULL && strstr(cr, "FILE_DEVICE_SECURE_OPEN") != NULL && strstr(cr, "&name") != NULL);
    /* foreign device objects go to dxgkrnl's routine */
    CHECK(io && before(io, "DeviceObject != g_ctl", "IOCTL_AGXSYS_GET_LOG") && strstr(io, "agx_ctl_forward(DeviceObject, Irp, IRP_MJ_DEVICE_CONTROL)") != NULL);
    free(io);
    free(cr);
    free(aux);
    free(de);
    free(src);
}

TEST(m1_inf_is_display_class_demand_start_with_no_umd_no_coinstaller_and_version_1_1_0_0) {
    char *inf = slurp("../../win/gpu/agxkmd/agxkmd.inf");
    char *bs = slurp("../../win/gpu/agxkmd/build-agxkmd-m1.cmd");

    CHECK(inf != NULL && bs != NULL);
    CHECK(inf && strstr(inf, "ACPI\\OBG0001") != NULL && strstr(inf, "StartType     = 3") != NULL);
    CHECK(inf && strstr(inf, "CoInstallers") == NULL && strstr(inf, "UserModeDriverName") == NULL && strstr(inf, "OpenGLDriverName") == NULL && strstr(inf, "InstalledDisplayDrivers") == NULL);
    CHECK(inf && strstr(inf, "FeatureScore = F9") != NULL);
    CHECK(bs && strstr(bs, "AGXKMD_INFVER=1.1.0.0") != NULL && strstr(bs, "signtool") != NULL && strstr(bs, "sign.ps1") != NULL); /* the words appear only in the "no signing" comment */
    CHECK(bs && strstr(bs, "Inf2Cat /driver:obj\\pkg") != NULL && strstr(bs, "wdmsec.lib") != NULL);
    free(bs);
    free(inf);
}

/* M2 text guards (the glue is compiled only against the WDK, check_wdk_syntax.sh; behaviour is host-tested in test_m2.c over the core functions the glue calls) */
TEST(glue_m2_validates_the_private_data_reserves_the_fixed_ranges_and_opens_allocations) {
    char *src = slurp(GLUE);
    char *ca = src ? body_of(src, "static NTSTATUS AgxDdiCreateAllocation(") : NULL;
    char *cc = src ? body_of(src, "static NTSTATUS AgxDdiCreateContext(") : NULL;
    char *cp = src ? body_of(src, "static NTSTATUS AgxDdiCreateProcess(") : NULL;
    char *rr = src ? body_of(src, "static void agx_wddm_reserve_ranges(") : NULL;
    char *oa = src ? body_of(src, "static NTSTATUS AgxDdiOpenAllocation(") : NULL;
    char *cl = src ? body_of(src, "static NTSTATUS AgxDdiCloseAllocation(") : NULL;

    CHECK(ca && cc && cp && rr && oa && cl);
    /* CreateAllocation: a present private block is checked in full before anything is allocated; a refusal frees what earlier entries made and returns INVALID_PARAMETER */
    CHECK(ca && before(ca, "agx_m2_alloc_priv_check(ai->pPrivateDriverData, ai->PrivateDriverDataSize, &ad, &why)", "ExAllocatePool2(") && strstr(ca, "return STATUS_INVALID_PARAMETER;") != NULL);
    CHECK(ca && strstr(ca, "agx_m2_priv_why_str(why)") != NULL && strstr(ca, "al->d = ad;") != NULL);
    /* D3D11-PATH D.9: the GPU-only answer comes from agx_m2_alloc_answer and no longer reads the SharedGpuOnly switch */
    CHECK(ca && strstr(ca, "agx_m2_alloc_answer(&ad, &ans);") != NULL && strstr(ca, "ai->FlagsWddm2.CpuVisible = ans.cpu_visible ? 1 : 0;") != NULL && strstr(ca, "shared_gpu_only") == NULL);
    /* CreateContext: the UMD's agx_ctx_priv is read and checked (not for the system context), the base is stored */
    CHECK(cc && strstr(cc, "agx_m2_ctx_priv_check(pCreateContext->pPrivateDriverData, pCreateContext->PrivateDriverDataSize, &cp, &why)") != NULL && strstr(cc, "c->usc_exec_base = cp.usc_exec_base;") != NULL);
    CHECK(cc && before(cc, "agx_m2_ctx_priv_check(", "agx_wddm_ctx_slot(a, c)") && strstr(cc, "agx_vmap_replay(&c->proc->vm, c->proc->xl.uat, c->proc->xl.cls, &gres)") != NULL);
    /* CreateProcess: user processes record their mappings, mirror the alias window and make the reservations; the system process does not */
    CHECK(cp && strstr(cp, "p->xl.vm = &p->vm;") != NULL && strstr(cp, "p->xl.alias = 1;") != NULL && strstr(cp, "agx_wddm_reserve_ranges(a, pArgs->hDxgkProcess);") != NULL && before(cp, "if (!p->system) {", "if (p->system) {"));
    CHECK(rr && strstr(rr, "agx_m2_reservations(rv)") != NULL && strstr(rr, "DxgkCbReserveGpuVirtualAddressRange(a->dxgk.DeviceHandle, &ra)") != NULL && strstr(rr, "ra.AllowUserModeMapping = rv[i].user_map ? 1 : 0;") != NULL);
    CHECK(rr && strstr(rr, "return STATUS") == NULL); /* a refusal is logged, never fails the process */
    /* Open / Close: a per-device record from the (re-checked) private data, freed by Close */
    CHECK(oa && strstr(oa, "oi->hDeviceSpecificAllocation = o;") != NULL && strstr(oa, "agx_m2_alloc_priv_check(oi->pPrivateDriverData") != NULL && strstr(oa, "return STATUS_NOT_IMPLEMENTED;") != NULL);
    CHECK(cl && strstr(cl, "ExFreePoolWithTag((PVOID)pCloseAllocation->pOpenHandleList[i], AGX_WDDM_POOL_TAG)") != NULL);
    free(cl); free(oa); free(rr); free(cp); free(cc); free(ca); free(src);
}

/* M2-PREP 43: the cache hook maintains EVERY extent, not only those inside the segment window: the outside ones go page by page through a cached alias */
TEST(glue_cache_cb_cleans_extents_outside_the_segment_window_through_a_pa_alias) {
    char *src = slurp(GLUE);
    char *cb = src ? body_of(src, "static void agx_wddm_cache_cb(") : NULL;

    CHECK(src != NULL && cb != NULL);
    CHECK(cb && strstr(cb, "agx_wddm_pa_ptr(a, pa, (size_t)cn, &pm)") != NULL && strstr(cb, "agx_wddm_pa_unmap(&pm)") != NULL);
    CHECK(cb && before(cb, "agx_wddm_pa_ptr(", "KeInvalidateRangeAllCaches(p, (ULONG)cn)") && before(cb, "KeInvalidateRangeAllCaches(p, (ULONG)cn)", "agx_wddm_pa_unmap(&pm)"));
    CHECK(cb && strstr(cb, "(UCHAR *)a->seg_va + (e[i].pa - a->seg_pa)") != NULL); /* the in-window path stays */
    free(cb); free(src);
}

/* M2-PREP 45: the 0xd08030 register invalidate at unpark was tried in 44 (no effect, gate7b: a no-op at raw EL2) and is reverted: the unpark uses the CPU TLBI only */
TEST(core_ctx_unpark_uses_the_cpu_tlb_invalidate_only) {
    char *src = slurp("../../win/gpu/agxkmd/core/agx_gpu.c");
    char *b = src ? body_of(src, "agx_status agx_gpu_ctx_unpark(") : NULL;

    CHECK(src != NULL && b != NULL);
    CHECK(b && strstr(b, "AGX_UAT_INV_CPU | AGX_UAT_INV_REPLACE") != NULL && strstr(b, "AGX_UAT_INV_REG") == NULL);
    free(b); free(src);
}

/* ICACHE.md section 3: a failed recovery in ResetFromTimeout degrades to GPU LOST (success, no 0x116); ResetEngine still fails (dxgkrnl escalates); a lost GPU runs nothing, refuses user contexts and stays Responsive */
/* SECRF F1: a firmware crash in the recovery ack (crash-log offer, agx_gpu_recover rc 2) marks the GPU LOST at once from the three places that run a recovery or a job: the submit (right after the core
 * call returns), the worker's fault recovery and the TDR path, each right after the call and before the code that decides on hr.recovered */
TEST(glue_marks_the_gpu_lost_at_once_when_the_firmware_crashed_in_the_ack) {
    char *src = slurp(GLUE);
    char *h = src ? body_of(src, "static void agx_wddm_fw_crash_lost(") : NULL;
    char *run = src ? body_of(src, "static agx_status agx_wddm_run_req(") : NULL;
    char *fr = src ? body_of(src, "static void agx_wddm_fault_recover(") : NULL;
    char *rec = src ? body_of(src, "static NTSTATUS agx_wddm_engine_recover(") : NULL;

    CHECK(h && run && fr && rec);
    CHECK(h && strstr(h, "a->g.fw_crashed") != NULL && before(h, "a->g.fw_crashed", "InterlockedExchange(&a->gpu_lost, 1)"));
    CHECK(run && before(run, "agx_gpu_submit_render_proc(", "agx_wddm_fw_crash_lost(a, \"submit\")") && before(run, "agx_wddm_fw_crash_lost(a, \"submit\")", "/* SECS2 F3 */"));
    CHECK(fr && before(fr, "agx_gpu_hang_recover(", "agx_wddm_fw_crash_lost(a, \"fault recovery\")"));
    CHECK(rec && before(rec, "agx_gpu_hang_recover(&a->g, &a->rpool, &hr);", "agx_wddm_fw_crash_lost(a, who)") && before(rec, "agx_wddm_fw_crash_lost(a, who)", "if (!hr.recovered) {"));
    CHECK(src && strstr(src, "a->g.pool_log = &a->rpool;") != NULL);
    free(src);
}

TEST(glue_failed_adapter_reset_marks_the_gpu_lost_instead_of_failing_and_lost_requests_complete_without_the_core) {
    char *src = slurp(GLUE);
    char *rec = src ? body_of(src, "static NTSTATUS agx_wddm_engine_recover(") : NULL;
    char *run = src ? body_of(src, "static agx_status agx_wddm_run_req(") : NULL;
    char *cc = src ? body_of(src, "static NTSTATUS AgxDdiCreateContext(") : NULL;
    char *qes = src ? body_of(src, "static NTSTATUS AgxDdiQueryEngineStatus(") : NULL;
    char *ab = src ? body_of(src, "static unsigned agx_wddm_abort_queue(") : NULL;

    CHECK(rec && run && cc && qes && ab);
    /* the failed recovery: ResetEngine (!force) returns the failure, ResetFromTimeout (force) marks LOST and goes on to the abort and STATUS_SUCCESS */
    CHECK(rec && before(rec, "if (!hr.recovered) {", "if (!force) {") && before(rec, "if (!force) {", "return hr.why == AGX_HANG_SAPT ? STATUS_UNSUCCESSFUL : STATUS_DEVICE_HARDWARE_ERROR;") &&
          before(rec, "return hr.why == AGX_HANG_SAPT", "the GPU is marked LOST (no further GPU work"));
    CHECK(rec && strstr(rec, "if (a->gpu_lost) {") != NULL && before(rec, "if (a->gpu_lost) {", "agx_gpu_hang_recover("));
    /* the gate timeout of the adapter reset does not fail either */
    CHECK(rec && before(rec, "if (tries > AGX_WDDM_RECOVER_GATE_MS) {", "if (force) {") && before(rec, "if (force) {", "return STATUS_SUCCESS;") && before(rec, "return STATUS_SUCCESS;", "return STATUS_TIMEOUT;"));
    CHECK(ab && strstr(ab, "agx_subq_reset(") != NULL && strstr(ab, "agx_wddm_report(") == NULL);
    /* lost: the request never reaches the core, its completion word advances, it is reported as refused (COMPLETED) */
    CHECK(run && before(run, "if (a->gpu_lost) {", "agx_gpu_submit_render_proc(") && before(run, "if (a->gpu_lost) {", "agx_wddm_gate_enter(a)"));
    CHECK(run && before(run, "if (a->gpu_lost) {", "agx_wddm_compl_refused(a, c, fence, \"GPU lost\");") && before(run, "agx_wddm_compl_refused(a, c, fence, \"GPU lost\");", "GPU LOST: a request is completed without running"));
    /* D3D11-PATH D.13: every refusal before the core advances the completion word (dxgkrnl is told COMPLETED; without it the UMD waits 10 s and removes the device) */
    CHECK(run && before(run, "RefuseSubmit: submission", "agx_wddm_compl_refused(a, c, fence, \"RefuseSubmit\");"));
    CHECK(run && before(run, "the context has no process / render instance", "agx_wddm_compl_refused(a, c, fence, \"no render instance\");"));
    CHECK(run && before(run, "one render context per process in M2", "agx_wddm_compl_refused(a, c, fence, \"not the bound context\");"));
    CHECK(run && before(run, "the device gate was not free", "agx_wddm_compl_refused(a, c, fence, \"gate busy\");"));
    CHECK(cc && strstr(cc, "a->gpu_lost && !pCreateContext->Flags.SystemContext") != NULL && strstr(cc, "STATUS_GRAPHICS_GPU_EXCEPTION_ON_DEVICE") != NULL);
    CHECK(qes && strstr(qes, "a->gpu_lost ||") != NULL);
    free(ab); free(qes); free(cc); free(run); free(rec); free(src);
}

/* ICACHE.md: the two registry knobs reach the core after the first-light jobs and before the poll starts */
TEST(glue_icache_and_cookie_knobs_reach_the_core) {
    char *src = slurp(GLUE);
    char *aux = slurp("../../win/gpu/agxkmd/wddm/agx_wddm_aux.c");

    CHECK(src && aux);
    CHECK(src && strstr(src, "a->g.icache_inv_off = a->prm.icache_inv ? 0 : 1;") != NULL && strstr(src, "a->g.devctl_no_pwr_cookie = a->prm.devctl_pwr_cookie ? 0 : 1;") != NULL);
    CHECK(src && before(src, "if (!agx_wddm_first_light(a)) {", "a->g.icache_inv_off =") && before(src, "a->g.icache_inv_off =", "agx_wddm_poll_start(a);"));
    CHECK(aux && strstr(aux, "{L\"IcacheInv\", offsetof(struct agx_params, icache_inv)}") != NULL && strstr(aux, "p->icache_inv = 2;") != NULL); /* INTEGRATION.md 066 */
    CHECK(aux && strstr(aux, "{L\"DevctlPwrCookie\", offsetof(struct agx_params, devctl_pwr_cookie)}") != NULL && strstr(aux, "p->devctl_pwr_cookie = 1;") != NULL);
    free(aux); free(src);
}

/* INTEGRATION.md 066: every switch kept on hardware is a built-in default (the registry only overrides); BusyCache bit 1 (display deferral) and the diagnostics stay off */
TEST(glue_kept_switches_are_built_in_defaults) {
    char *aux = slurp("../../win/gpu/agxkmd/wddm/agx_wddm_aux.c");

    CHECK(aux && strstr(aux, "p->icache_inv = 2;") && strstr(aux, "p->icache_skip = 1;") && strstr(aux, "p->kick_spin_us = 400;") && strstr(aux, "p->perf_temp_c = 95;") &&
          strstr(aux, "p->perf_afr = 4;") && strstr(aux, "p->busy_cache = 1;") && strstr(aux, "p->cache_scope = 7;") && strstr(aux, "p->rtm_zero_need = 1;") && strstr(aux, "p->completion_mode = 1;"));
    CHECK(aux && strstr(aux, "p->job_stamps = 0;") && strstr(aux, "p->kick_lat = 0;") && strstr(aux, "p->lat_log = 0;") && strstr(aux, "p->display_mode = 0;") && strstr(aux, "p->perf_trace = 0;"));
    CHECK(aux && before(aux, "p->perf_log = p->perf_cap = p->perf_temp_c", "p->perf_temp_c = 95;") && before(aux, "p->perf_afr = 4;", "dw, AGX_REGQ_COUNT(dw), p, L\"RenderBase\", &base);")); /* the defaults come before the registry read */
    free(aux);
}

/* TLB.md section 7 + REFUSE-FENCE-0x119.md: a fresh instance whose first light fails starts LOST; a failed request is never DMA_FAULTED (dxgmms2 28000 bugchecks 0x119 0xD on every one): logged, then COMPLETED; the watchdog never faults */
TEST(glue_first_light_failure_starts_lost_and_a_failed_request_is_logged_and_reported_completed) {
    char *src = slurp(GLUE);
    char *start = src ? body_of(src, "static NTSTATUS AgxDdiStartDevice(") : NULL;
    char *light = src ? body_of(src, "static _Bool agx_wddm_first_light(") : NULL;
    char *thr = src ? body_of(src, "static VOID agx_wddm_sq_thread(") : NULL;
    char *wd = src ? body_of(src, "static VOID agx_wddm_sq_watchdog(") : NULL;
    char *run = src ? body_of(src, "static agx_status agx_wddm_run_req(") : NULL;

    CHECK(start && light && thr && wd && run);
    CHECK(light && strstr(light, "return (agx_wddm_run_jobs(a) & AGXSYS_RERUN_COMPUTE_PASS) != 0;") != NULL && before(light, "if (st != AGX_OK)", "return 0;"));
    CHECK(start && before(start, "if (!agx_wddm_first_light(a)) {", "InterlockedExchange(&a->gpu_lost, 1);") && before(start, "InterlockedExchange(&a->gpu_lost, 1);", "agx_wddm_poll_start(a)"));
    /* the sq thread (REFUSE-FENCE-0x119.md): a FAULTED result is named in an agxkmd: line (kept in the P-LOG tail), then completed and reported like a success, before the next request */
    CHECK(thr && before(thr, "if (agx_subq_report_completes(rep)) {", "agxkmd: FAILED fence %u") && before(thr, "agxkmd: FAILED fence %u", "agx_dmafence_complete(&a->dmafence, rq.fence);") &&
          before(thr, "agx_dmafence_complete(&a->dmafence, rq.fence);", "agx_wddm_report(a, rq.fence, rq.node, rq.engine);"));
    CHECK(thr && strstr(thr, "agx_submit_report_faulted") == NULL);
    /* the run records what the rule looks at, cleared at entry (an early return leaves NONE) */
    CHECK(run && before(run, "a->last_why = AGX_SUBMIT_WHY_NONE;", "if (a->gpu_lost) {") && before(run, "agx_gpu_submit_render_proc(", "a->last_why = res.why;") && strstr(run, "a->last_new_faults = res.job.new_faults;") != NULL);
    /* the watchdog: LOST + COMPLETED, no DMA_FAULTED status passed */
    CHECK(wd && strstr(wd, "STATUS_GRAPHICS_GPU_EXCEPTION_ON_DEVICE") == NULL && before(wd, "InterlockedExchange(&a->gpu_lost, 1);", "agx_wddm_report(a, rq.fence, rq.node, rq.engine);"));
    free(run); free(wd); free(thr); free(light); free(start); free(src);
}

/* TLB.md: TlbInvAll invalidates the job's context before the core call; TlbiMode 2 / 3 go through the monitor's HVC with the EL1 fallback; the HVC routine is built and linked only by the m1/m2 script */
TEST(glue_tlb_invalidate_knobs_modes_and_the_hvc_routine) {
    char *src = slurp(GLUE);
    char *run = src ? body_of(src, "static agx_status agx_wddm_run_req(") : NULL;
    char *o = slurp("../../win/gpu/agxkmd/wddm/agx_os_wdm.c");
    char *h = slurp("../../win/gpu/agxkmd/wddm/agx_os_wdm.h");
    char *asmf = slurp("../../win/gpu/agxkmd/wddm/agx_hvc_msvc.asm");
    char *cmd = slurp("../../win/gpu/agxkmd/build-agxkmd-m1.cmd");
    char *aux = slurp("../../win/gpu/agxkmd/wddm/agx_wddm_aux.c");
    char *cfg = slurp("../../openboot/src/el2_guest_cfg.h");

    CHECK(run && o && h && asmf && cmd && aux && cfg);
    CHECK(run && before(run, "if (a->prm.tlb_inv_all && a->os.os.tlbi_asid != NULL) {", "agx_gpu_submit_render_proc(") && before(run, "agx_wddm_gate_enter(a)", "if (a->prm.tlb_inv_all") &&
          strstr(run, "agx_tlbi_asid(&a->os.os, agx_uat_tlbi_asid_operand(c->rc->ctx));") != NULL);
    CHECK(aux && strstr(aux, "{L\"TlbInvAll\", offsetof(struct agx_params, tlb_inv_all)}") != NULL && strstr(aux, "p->tlbi_mode = clampu(p->tlbi_mode, 0, 3);") != NULL && strstr(aux, "p->tlb_inv_all = 0;") != NULL &&
          strstr(aux, "p->tlb_inv_all = clampu(p->tlb_inv_all, 0, 2);") != NULL);
    /* TlbInvAll 2: the record cycle; a failed cycle is a refusal (COMPLETED, completion word written, the gate left) */
    CHECK(run && before(run, "if (a->prm.tlb_inv_all == 2)", "cst = agx_gpu_ctx_cycle(&a->g, c->rc->ctx);") && before(run, "if (cst != AGX_OK) {", "res.why = AGX_SUBMIT_WHY_NOT_READY;") && before(run, "res.why = AGX_SUBMIT_WHY_NOT_READY;", "agx_gpu_submit_render_proc("));
    /* the fid is the monitor's */
    CHECK(h && strstr(h, "#define AGX_EL2_GPU_TLBI_FID 0xC6000006u") != NULL && cfg && strstr(cfg, "#define EL2_HVC_FID_GPU_TLBI 0xC6000006U") != NULL);
    CHECK(h && strstr(h, "#define AGX_EL2_GPU_TLBI_OP_ASID  1u") != NULL && cfg && strstr(cfg, "#define EL2_GPU_TLBI_OP_ASID  1") != NULL);
    /* the modes: a failed probe falls back to the EL1 form, the EL1 form uses the OS-scope barriers */
    /* SECFIX1 F4: a failed probe leaves the mode 0 and the hook NULL (fail closed), the EL1 form is an extra step of mode 3 only (test_secfix1.c f4_*) */
    CHECK(o && before(o, "v = agx_os_wdm_gpu_tlbi_hvc(AGX_EL2_GPU_TLBI_OP_PROBE, 0);", "w->tlbi_eff = mode;") && strstr(o, "w->os.tlbi_asid = w->tlbi_eff ? agx_os_wdm_tlbi_asid_hook : NULL;") != NULL);
    CHECK(o && before(o, "__dsb(_ARM64_BARRIER_OSHST);\n    __sys(AGX_ARM64_TLBI_ASIDE1OS, (__int64)operand);", "__dsb(_ARM64_BARRIER_OSH);"));
    CHECK(o && before(o, "#ifdef AGX_HVC_ASM", "AgxHvcRegs(r);") && strstr(o, "return (uint64_t)-1;") != NULL);
    /* the routine keeps the pointer in x19 across the hvc (SMCCC clobbers x4-x17) and the script defines AGX_HVC_ASM and assembles it */
    CHECK(asmf && before(asmf, "mov     x19, x0", "hvc     #0") && before(asmf, "hvc     #0", "stp     x0, x1, [x19]"));
    CHECK(cmd && strstr(cmd, "/DAGX_HVC_ASM") != NULL && before(cmd, "armasm64 -nologo -machine ARM64 obj\\agx_hvc_msvc.i -o obj\\agx_hvc_msvc.obj", "link /nologo /driver"));
    free(cfg); free(aux); free(cmd); free(asmf); free(h); free(o); free(run); free(src);
}

/* TLB.md (b2): agx_gpu_ctx_cycle = park's remove + unpark's install on a ready context, both with the CPU TLBI; a failure takes the context out of service */
TEST(core_ctx_cycle_removes_and_writes_the_record_with_the_tlbi_and_refuses_a_parked_context) {
    char *src = slurp("../../win/gpu/agxkmd/core/agx_gpu.c");
    char *b = src ? body_of(src, "agx_status agx_gpu_ctx_cycle(") : NULL;

    CHECK(b != NULL);
    CHECK(b && strstr(b, "if (!u->ready || u->parked || g->dev.os->tlbi_asid == NULL)") != NULL);
    CHECK(b && before(b, "agx_uat_ctx_remove(&g->dev, &u->uat, id, AGX_UAT_INV_CPU, 0, g->dev.os->tlbi_asid);", "agx_uat_ctx_install(&g->dev, &u->uat, id, AGX_UAT_INV_CPU, 0, g->dev.os->tlbi_asid);"));
    CHECK(b && before(b, "if (st != AGX_OK) {", "u->ready = 0;"));
    free(b); free(src);
}

/* D3D11-PATH D.15: the completion word is per context (agx_ctx_priv.compl_va, counted through agx_compl_next), written only into a page that holds the UMD's cookie (cache line invalidated before the
 * read, cleaned after the write), the PA logged next to the VA, every outcome in the event ring GPUDIAG prints; the UMD makes the buffer before the context and frees it after it */
TEST(glue_completion_word_is_per_context_cookie_checked_and_logged_with_its_pa) {
    char *src = slurp(GLUE);
    char *cw = src ? body_of(src, "static void agx_wddm_compl_write(") : NULL;
    char *cm = src ? body_of(src, "static volatile ULONGLONG *agx_wddm_compl_map(") : NULL;
    char *cc = src ? body_of(src, "static NTSTATUS AgxDdiCreateContext(") : NULL;
    char *scv = src ? body_of(src, "static NTSTATUS AgxDdiSubmitCommandVirtual(") : NULL;
    char *umd = slurp("../../win/gpu/agxumd/agxumd_kmt_win.c");
    char *uc = umd ? body_of(umd, "int agx_kmt_ctx_create_node(")   /* AVD-WDDM.md B2: agx_kmt_ctx_create is a node-0 wrapper of it */ : NULL;
    char *ud = umd ? body_of(umd, "void agx_kmt_ctx_destroy(") : NULL;

    CHECK(cw && cm && cc && scv && uc && ud);
    CHECK(cw && strstr(cw, "agx_compl_next(c->compl_va, &c->compl_n, &p->compl_n, &va)") != NULL && strstr(cw, "agx_compl_locate(vm, AGX_COMPL_VA") == NULL);
    CHECK(cw && before(cw, "agx_compl_cookie_ok(c->compl_va, ck)", "w[0] = v;") && before(cw, "w[0] = v;", "KeInvalidateRangeAllCaches((PVOID)w, 8);"));
    CHECK(cw && strstr(cw, "agx_wddm_ev(a, AGX_EV_COMPL, fence, c, va, pa, v,") != NULL && strstr(cw, "AGX_EV_COMPL_COOKIE") != NULL && strstr(cw, "AGX_EV_COMPL_MISS") != NULL);
    CHECK(cm && before(cm, "agx_wddm_pa_ptr(a, pa, 16, pm)", "KeInvalidateRangeAllCaches((PVOID)w, 16);"));
    CHECK(cc && before(cc, "c->compl_va = cp.compl_va;", "agx_wddm_compl_probe(a, c);"));
    CHECK(scv && strstr(scv, "agx_wddm_ev(a, cc != NULL && cc->rc != NULL ? AGX_EV_SCV : AGX_EV_SCV_EMPTY") != NULL);
    CHECK(src && strstr(src, "GPUDIAG ev ") != NULL && strstr(src, "agx_evring_newest(&a->evr, last, k)") != NULL);
    CHECK(uc && before(uc, "alloc_win(k, &rq, &c->compl_alloc)", "pfnCreateContextVirtualCb") && strstr(uc, "rq.fixed") == NULL && strstr(uc, "priv.compl_va = c->compl_va;") != NULL &&
          before(uc, "AGX_COMPL_COOKIE(c->compl_va)", "pfnCreateContextVirtualCb"));
    CHECK(ud && before(ud, "pfnDestroyContextCb", "agx_kmt_free(k, &c->compl_alloc)"));
    CHECK(umd && strstr(umd, "rq.gpu_va = AGX_COMPL_VA") == NULL);
    free(ud); free(uc); free(umd); free(scv); free(cc); free(cm); free(cw); free(src);
}

/* R29(b): the GPU-busy hint of the monitor's memory floor. Opt-in (GpuBusyHint, default 0, clamped 0..1): with it 0 the submission thread never makes the call; the BUSY goes out just before a job that has a blob
 * runs, the IDLE when the queue runs empty and when the thread ends; the HVC id is the monitor's (el2_guest_cfg.h) and the probe is made once before anything is sent. */
TEST(glue_gpu_busy_hint_is_opt_in_and_wired_at_the_job_boundaries_only)
{
    char *src = slurp(GLUE);
    char *o = slurp("../../win/gpu/agxkmd/wddm/agx_os_wdm.c");
    char *aux = slurp("../../win/gpu/agxkmd/wddm/agx_wddm_aux.c");
    char *gbh = slurp("../../win/gpu/agxkmd/core/agx_gbh.h");
    char *fn = src ? strstr(src, "static void agx_wddm_gbh(AGX_ADAPTER *a, BOOLEAN start)") : NULL;

    CHECK(src && o && aux && gbh && fn);
    CHECK(aux && strstr(aux, "p->gpu_busy_hint = 0;") != NULL && strstr(aux, "p->gpu_busy_hint = clampu(p->gpu_busy_hint, 0, 1);") != NULL && strstr(aux, "{L\"GpuBusyHint\", offsetof(struct agx_params, gpu_busy_hint)}") != NULL);
    /* off: the first test of the helper is the knob, and nothing is sent before the probe answered */
    CHECK(fn && before(fn, "if (!a->g.gpu_busy_hint) {", "agx_os_wdm_gpu_busy_hvc(AGX_EL2_GPU_BUSY_OP_PROBE)") && before(fn, "agx_os_wdm_gpu_busy_hvc(AGX_EL2_GPU_BUSY_OP_PROBE)", "if (a->gbh_probe != 1)") &&
          before(fn, "if (a->gbh_probe != 1)", "agx_gbh_job_start(&a->gbh, agx_wddm_now_ms())"));
    /* the call sites: BUSY just before the core's blocking submit of a request with a blob, IDLE when nothing is queued and at the thread's end */
    CHECK(src && before(src, "agx_wddm_gbh(a, TRUE);", "st = agx_wddm_run_req(a, (AGX_CONTEXT *)rq.ctx") && before(src, "if (rq.blob == NULL)\n                st = AGX_OK;", "agx_wddm_gbh(a, TRUE);"));
    CHECK(src && before(src, "agx_wddm_gbh(a, FALSE); /* R29(b): nothing queued", "if (agx_gpu_latch_worker_owned(&a->g)) /* KMDLATCH K2") && strstr(src, "agx_wddm_gbh(a, FALSE); /* R29(b): the thread ends") != NULL);
    CHECK(src && strstr(src, "a->g.gpu_busy_hint = (uint32_t)a->prm.gpu_busy_hint;") != NULL && strstr(src, "t.gpu_busy_hint = &a->g.gpu_busy_hint;") != NULL);
    /* the id is the monitor's (the EL2 branch pins EL2_HVC_FID_GPU_BUSY = 0xC6000008, ABI-NUMBERS.md), spelled the same here and in the HVC routine */
    CHECK(gbh && strstr(gbh, "#define AGX_EL2_GPU_BUSY_FID 0xC6000008u") != NULL && strstr(o, "0xC6000008u /* AGX_EL2_GPU_BUSY_FID") != NULL);
    free(gbh);
    free(aux);
    free(o);
    free(src);
}
