// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* DISPLAY.md 10 (068): display stage 2B, the WDM glue of the flip service (agx_wflip.h). */
#include "agx_wflip.h"
#include "agx_crumb.h"
#include "agx_disp.h"

#ifdef AGX_HVC_ASM
void AgxHvc7(ULONG64 Regs[7]); /* agx_hvc_msvc.asm */
#endif

int64_t agx_wflip_call(uint32_t op, const uint64_t a[5], uint64_t r[6])
{
#ifdef AGX_HVC_ASM
    ULONG64 x[7] = {AGX_DFLIP_FID, op, 0, 0, 0, 0, 0};
    unsigned i;

    for (i = 0; a && i < 5; i++)
        x[2 + i] = a[i];
    __dsb(_ARM64_BARRIER_SY); /* every pixel store into a named buffer is complete before the monitor posts it */
    AgxHvc7(x);
    for (i = 0; i < 6; i++)
        r[i] = x[1 + i];
    return (int64_t)x[0];
#else
    unsigned i;

    UNREFERENCED_PARAMETER(op);
    UNREFERENCED_PARAMETER(a);
    for (i = 0; i < 6; i++)
        r[i] = 0;
    return AGX_DFLIP_E_NOT_SUPPORTED;
#endif
}

agx_status agx_wflip_probe(uint32_t w, uint32_t h, struct agx_dflip_probe *p, int64_t *x0, const char **why)
{
    uint64_t r[6];
    int64_t rc = agx_wflip_call(AGX_DFLIP_OP_PROBE, NULL, r);

    if (x0)
        *x0 = rc;
    if (w == 0) {
        w = (uint32_t)r[3];
        h = (uint32_t)(r[3] >> 32);
    }
    return agx_dflip_probe_parse(rc, r, w, h, p, why);
}

int64_t agx_wflip_status(struct agx_dflip_status *s)
{
    uint64_t a[5] = {AGX_DFLIP_EV_ALL, 0, 0, 0, 0}, r[6];
    int64_t rc = agx_wflip_call(AGX_DFLIP_OP_STATUS, a, r);

    agx_dflip_status_decode(r, s);
    return rc;
}

void agx_wflip_stores_done(void)
{
    __dsb(_ARM64_BARRIER_SY);
}

/* ntoskrnl export (not in wdm.h, as in agx_os_wdm.c): dc civac over [BaseAddress, +Length) by VA, then dsb sy */
NTKERNELAPI VOID KeInvalidateRangeAllCaches(_In_ PVOID BaseAddress, _In_ ULONG Length);

NTSTATUS agx_wflip_buf_alloc(struct agx_wflip_buf *b, uint64_t bytes)
{
    return agx_wflip_buf_alloc2(b, bytes, FALSE);
}

NTSTATUS agx_wflip_buf_alloc2(struct agx_wflip_buf *b, uint64_t bytes, BOOLEAN cached)
{
    PHYSICAL_ADDRESS lo, hi, bound;
    uint64_t pa, off;

    RtlZeroMemory(b, sizeof(*b));
    b->ct = cached ? MmCached : MmWriteCombined; /* 080 (DISPLAY.md 10.19): DisplayFlipCache 1 = cached; the free call names the same type */
    if (bytes == 0 || bytes > AGX_DFLIP_MAX_BYTES || (bytes & (AGX_DFLIP_PAGE - 1)))
        return STATUS_INVALID_PARAMETER;
    lo.QuadPart = 0;
    hi.QuadPart = -1;
    bound.QuadPart = 0;
    b->alloc_len = (SIZE_T)(bytes + AGX_DFLIP_PAGE); /* page aligned; the slack moves the start to a 16 KiB boundary */
    b->alloc = MmAllocateContiguousMemorySpecifyCache(b->alloc_len, lo, hi, bound, b->ct);
    if (!b->alloc)
        return STATUS_INSUFFICIENT_RESOURCES;
    pa = (uint64_t)MmGetPhysicalAddress(b->alloc).QuadPart;
    off = ((pa + AGX_DFLIP_PAGE - 1) & ~(AGX_DFLIP_PAGE - 1)) - pa;
    b->va = (uint8_t *)b->alloc + off;
    b->pa = pa + off; /* contiguous: the same offset in both spaces */
    b->bytes = bytes;
    return STATUS_SUCCESS;
}

void agx_wflip_buf_free(struct agx_wflip_buf *b)
{
    if (b->alloc)
        MmFreeContiguousMemorySpecifyCache(b->alloc, b->alloc_len, b->ct);
    RtlZeroMemory(b, sizeof(*b));
}

void agx_wflip_buf_clean(struct agx_wflip_buf *b, uint64_t off, uint64_t len)
{
    if (b->va && len && off < b->bytes) {
        if (len > b->bytes - off)
            len = b->bytes - off;
        KeInvalidateRangeAllCaches(b->va + off, (ULONG)len); /* bytes <= AGX_DFLIP_MAX_BYTES, far below 4 GiB */
    }
    KeMemoryBarrier();
    __dsb(_ARM64_BARRIER_SY);
}

/* ---- G1 self-test ---- */

#define FT_LOG(...) (agx_crumb_dbgf("agxkmd: flip test: " __VA_ARGS__), agx_crumb("flip test: " __VA_ARGS__)) /* 090: DbgPrintEx through the LogLevel filter and rate limit */
#define FT_HOLD_MS 5000
#define FT_DONE_MS 1000

static PKTHREAD g_ft_thread;

static uint64_t ft_now_us(void)
{
    LARGE_INTEGER f, t = KeQueryPerformanceCounter(&f);

    return (uint64_t)t.QuadPart * 1000000ull / (uint64_t)f.QuadPart;
}

static void ft_sleep_ms(LONG ms)
{
    LARGE_INTEGER d;

    d.QuadPart = -(LONGLONG)ms * 10000;
    KeDelayExecutionThread(KernelMode, FALSE, &d);
}

static void ft_log_regs(const char *what, int64_t x0, const uint64_t r[6])
{
    FT_LOG("%s -> x0 %lld (%s) x1 0x%llx x2 0x%llx x3 0x%llx x4 0x%llx x5 0x%llx x6 0x%llx\n", what, (long long)x0, agx_dflip_err_name(x0), (unsigned long long)r[0],
           (unsigned long long)r[1], (unsigned long long)r[2], (unsigned long long)r[3], (unsigned long long)r[4], (unsigned long long)r[5]);
}

/* SHOW slot and poll STATUS (1 ms) until that seq is done; TRUE when it was committed (SWAP done and the slot on screen) */
static BOOLEAN ft_show(uint8_t slot, uint32_t w, uint32_t h, uint32_t stride, unsigned *done_n)
{
    uint64_t a[5], r[6];
    struct agx_dflip_status s;
    uint64_t t0, t;
    uint32_t seq;
    int64_t x0;
    uint32_t ev = 0;

    RtlZeroMemory(&s, sizeof s);
    agx_dflip_show_args(slot, w, h, stride, a);
    t0 = ft_now_us();
    x0 = agx_wflip_call(AGX_DFLIP_OP_SHOW, a, r);
    ft_log_regs(slot == AGX_DFLIP_SLOT_BOOT ? "SHOW boot framebuffer" : (slot ? "SHOW 1 (checkerboard)" : "SHOW 0 (colour bars)"), x0, r);
    if (x0 != 0)
        return FALSE;
    seq = (uint32_t)r[0];
    for (;;) {
        x0 = agx_wflip_status(&s);
        ev |= s.events;
        t = ft_now_us();
        if (x0 != 0 || s.seq_done >= seq || s.state == AGX_DFLIP_ST_DEAD || t - t0 > FT_DONE_MS * 1000ull)
            break;
        ft_sleep_ms(1);
    }
    FT_LOG("seq %u: done %u after %llu us, state %u err 0x%x shown 0x%x events 0x%x (x0 %lld)\n", seq, s.seq_done, (unsigned long long)(t - t0), s.state, s.err, s.shown, ev,
           (long long)x0);
    if (x0 == 0 && s.seq_done >= seq && (ev & AGX_DFLIP_EV_DONE) && !(ev & (AGX_DFLIP_EV_FAIL | AGX_DFLIP_EV_DEAD)) && s.shown == slot) {
        (*done_n)++;
        return TRUE;
    }
    return FALSE;
}

static VOID ft_thread(PVOID ctx)
{
    struct agx_dflip_probe p;
    struct agx_wflip_buf b[2];
    BOOLEAN mapped[2] = {FALSE, FALSE}, ok = FALSE, off_boot = FALSE;
    uint64_t a[5], r[6];
    uint32_t stride;
    uint64_t bytes;
    const char *why = "-";
    int64_t x0;
    unsigned i, done = 0;
    struct agx_dflip_status s;

    UNREFERENCED_PARAMETER(ctx);
    RtlZeroMemory(b, sizeof b);
    if (agx_wflip_probe(0, 0, &p, &x0, &why) != AGX_OK) {
        FT_LOG("no service: PROBE x0 %lld caps 0x%x version %u (%s)\n", (long long)x0, p.caps, p.version, why);
        goto out;
    }
    FT_LOG("PROBE: caps 0x%x slots %u INTID %u panel %ux%u boot stride %u version %u refresh %u Hz (0 = boot mode)\n", p.caps, p.slots, p.intid, p.w, p.h, p.stride, p.version, p.hz);
    stride = agx_dflip_stride(p.w);
    bytes = agx_dflip_surface_bytes(p.w, p.h, stride);
    if (bytes == 0) {
        FT_LOG("panel %ux%u does not fit one slot\n", p.w, p.h);
        goto out;
    }
    for (i = 0; i < 2; i++) {
        NTSTATUS st = agx_wflip_buf_alloc(&b[i], bytes);

        if (!NT_SUCCESS(st)) {
            FT_LOG("buffer %u: contiguous %llu bytes failed 0x%08x\n", i, (unsigned long long)bytes, (unsigned)st);
            goto unmap;
        }
    }
    (void)agx_disp_bars(b[0].va, stride, p.w, p.h);
    (void)agx_dflip_checker(b[1].va, stride, p.w, p.h, 64);
    agx_wflip_stores_done();
    for (i = 0; i < 2; i++) {
        agx_dflip_map_args((uint8_t)i, b[i].pa, b[i].bytes, a);
        x0 = agx_wflip_call(AGX_DFLIP_OP_MAP, a, r);
        FT_LOG("MAP %u pa 0x%llx bytes 0x%llx -> x0 %lld (%s) IOVA 0x%llx\n", i, (unsigned long long)b[i].pa, (unsigned long long)b[i].bytes, (long long)x0, agx_dflip_err_name(x0),
               (unsigned long long)r[0]);
        if (x0 != 0)
            goto unmap;
        mapped[i] = TRUE;
    }
    agx_crumb_pcr_flush("flip test mapped");
    off_boot = TRUE;
    if (!ft_show(0, p.w, p.h, stride, &done))
        goto back;
    ft_sleep_ms(FT_HOLD_MS);
    if (!ft_show(1, p.w, p.h, stride, &done))
        goto back;
    ft_sleep_ms(FT_HOLD_MS);
back:
    ok = ft_show(AGX_DFLIP_SLOT_BOOT, p.w, p.h, stride, &done);
    if (ok)
        off_boot = FALSE;
unmap:
    for (i = 2; i-- > 0;) {
        if (!mapped[i])
            continue;
        a[0] = i;
        a[1] = a[2] = a[3] = a[4] = 0;
        x0 = agx_wflip_call(AGX_DFLIP_OP_UNMAP, a, r);
        FT_LOG("UNMAP %u -> x0 %lld (%s)\n", i, (long long)x0, agx_dflip_err_name(x0));
        if (x0 == 0)
            mapped[i] = FALSE;
    }
    for (i = 0; i < 2; i++) {
        if (mapped[i])
            FT_LOG("buffer %u is still mapped: leaked on purpose (a freed page the panel may scan)\n", i);
        else
            agx_wflip_buf_free(&b[i]);
    }
    (void)agx_wflip_status(&s);
    FT_LOG("%s: %u of 3 flips committed, state %u err 0x%x shown 0x%x seq %u/%u%s\n", (done == 3 && s.state == AGX_DFLIP_ST_IDLE && s.shown == AGX_DFLIP_SLOT_BOOT) ? "PASS" : "FAIL", done,
           s.state, s.err, s.shown, s.seq_done, s.seq_sub, off_boot ? "; the panel may not be on the boot framebuffer: reboot" : "");
out:
    agx_crumb_pcr_flush("flip test end");
    PsTerminateSystemThread(STATUS_SUCCESS);
}

void agx_wflip_selftest_start(void)
{
    HANDLE th;
    NTSTATUS st;

    if (g_ft_thread)
        return;
    st = PsCreateSystemThread(&th, THREAD_ALL_ACCESS, NULL, NULL, NULL, ft_thread, NULL);
    if (!NT_SUCCESS(st)) {
        FT_LOG("thread failed 0x%08x\n", (unsigned)st);
        return;
    }
    (void)ObReferenceObjectByHandle(th, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, (PVOID *)&g_ft_thread, NULL);
    ZwClose(th);
}

void agx_wflip_selftest_stop(void)
{
    if (!g_ft_thread)
        return;
    (void)KeWaitForSingleObject(g_ft_thread, Executive, KernelMode, FALSE, NULL);
    ObDereferenceObject(g_ft_thread);
    g_ft_thread = NULL;
}
