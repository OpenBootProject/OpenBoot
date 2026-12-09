// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* kmtflip.exe: the kernel half of a DWM-style flip on agxkmd, from user mode with D3DKMT only (INTEGRATION.md 140, the research notes Q3 option 3).
 *
 * What it proves: a bit-0 Primary allocation (D3DDDI_ALLOCATIONINFO2.Flags.Primary, VidPnSourceId 0, no SwapChainBackBuffer), exclusive ownership of VidPN source 0, D3DKMTSetDisplayMode
 * with that primary (dxgkrnl DxgkSetDisplayMode line 0x198e, DXGDEVICE::SetDisplayMode's DescribeAllocation checks 0x1bd6 / 0x1be2 / 0x1bf7 / 0x1c16), and D3DKMTPresent Flip presents that pass
 * CheckDevicePresentSettings and reach agxkmd's DxgkDdiSetVidPnSourceAddress (KMD log "display: SVSA #n").
 *
 *   kmtflip [options]
 *     --list               print the adapters (LUID, description) and exit
 *     --adapter TEXT       the first adapter whose description contains TEXT (case-insensitive; default "AGX")
 *     --luid HI:LO         the adapter by LUID (hex), instead of --adapter
 *     --seconds N          flip for N seconds (default 10)
 *     --buffers N          2 or 3 primaries (default 3)
 *     --size WxH           primary size (default 3456x2234, the panel mode)
 *     --stop               stop at the first failing step or present (default: count failures and go on presenting)
 *     --source N           VidPnSourceId of the primary / owner / flips (default 0; W3: 1 = the external)
 *     --no-preserve        D3DKMTSetDisplayMode without PreserveVidPn (what DXGI does; the VidPn is committed again)
 *     --no-counter         do not draw the frame number into the back buffer before each flip (Lock2 / Unlock2 of a small block per flip)
 *     --no-setmode         skip D3DKMTSetDisplayMode (expect 0xC01E0005 / 0xC01E0019 on the presents: the A/B for the pin)
 *     --no-owner           skip D3DKMTSetVidPnSourceOwner (expect 0xC01E0000 on the presents: the A/B for ownership)
 *     --shared             take SHARED ownership instead of EXCLUSIVE
 *     --interval N         D3DDDI_FLIPINTERVAL (0 immediate, 1 default)
 *
 * Every D3DKMT call prints one line "kmtflip: <call> ... -> 0x<NTSTATUS>". The run ends with "kmtflip: RESULT ..." and exit code 0 when every step passed and every present returned 0,
 * 2 when a setup step failed, 3 when presents failed, 1 on usage. Ctrl-C ends the flip loop early; the teardown (release ownership, destroy) always runs.
 *
 * Exclusive ownership of a VidPN source is for a process of the session that owns the console (dxgkrnl refuses other sessions); run it from the console user's session (an interactive
 * scheduled task), not from the ssh session. The allocation private data is agx_alloc_priv (win/gpu/agxumd/agx_submit_abi.h) exactly as the KMD builds it for the CDD's shared primary
 * (agx_wdisp_standard_alloc): kind TARGET, layout LINEAR, pitch w x 4, BGRA8, CPU_VISIBLE | PRIMARY. Plain C, ARM64 (and x64 for a compile check), system libraries only. */
#define WIN32_NO_STATUS
#include <windows.h>
#undef WIN32_NO_STATUS
#include <ntstatus.h>
#include <winternl.h>
#define COBJMACROS
#include <dxgi.h>
#include <d3dkmthk.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agx_submit_abi.h"

#define MAXBUF 3u

static volatile LONG g_stop;
static int g_stop_on_fail;
static int g_failed_step;

static BOOL WINAPI on_ctrl(DWORD t)
{
    (void)t;
    InterlockedExchange(&g_stop, 1);
    return TRUE;
}

/* one line per call; returns st */
static NTSTATUS report(const char *what, NTSTATUS st)
{
    printf("kmtflip: %s -> 0x%08lx%s\n", what, (unsigned long)st, st == STATUS_SUCCESS ? "" : st == STATUS_PENDING ? " (pending)" : " FAIL");
    fflush(stdout);
    if (st != STATUS_SUCCESS && st != STATUS_PENDING)
        g_failed_step = 1;
    return st;
}

static int ci_contains(const WCHAR *hay, const char *needle)
{
    size_t n = strlen(needle), i, j;

    for (i = 0; hay[i] != 0; i++) {
        for (j = 0; j < n && hay[i + j] != 0; j++) {
            WCHAR a = hay[i + j], b = (WCHAR)(unsigned char)needle[j];
            if (a >= 'a' && a <= 'z') a = (WCHAR)(a - 32);
            if (b >= 'a' && b <= 'z') b = (WCHAR)(b - 32);
            if (a != b)
                break;
        }
        if (j == n)
            return 1;
    }
    return 0;
}

/* list = 1: print all and return 0; else find by text or LUID */
static int pick_adapter(int list, const char *text, int by_luid, LUID want, LUID *out)
{
    IDXGIFactory1 *f = NULL;
    IDXGIAdapter1 *ad = NULL;
    HRESULT hr = CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&f);
    int found = 0;

    if (FAILED(hr)) {
        printf("kmtflip: CreateDXGIFactory1 -> 0x%08lx FAIL\n", (unsigned long)hr);
        return 0;
    }
    for (UINT i = 0; IDXGIFactory1_EnumAdapters1(f, i, &ad) != DXGI_ERROR_NOT_FOUND; i++) {
        DXGI_ADAPTER_DESC1 d;

        if (SUCCEEDED(IDXGIAdapter1_GetDesc1(ad, &d))) {
            int hit = by_luid ? (d.AdapterLuid.HighPart == want.HighPart && d.AdapterLuid.LowPart == want.LowPart) : ci_contains(d.Description, text);

            if (list || hit)
                printf("kmtflip: adapter %u: luid %08lx:%08lx vendor 0x%04x device 0x%04x flags 0x%x \"%ls\"%s\n", i, (unsigned long)d.AdapterLuid.HighPart, (unsigned long)d.AdapterLuid.LowPart,
                       d.VendorId, d.DeviceId, d.Flags, d.Description, !list && hit && !found ? "  <- this one" : "");
            if (!list && hit && !found) {
                *out = d.AdapterLuid;
                found = 1;
            }
        }
        IDXGIAdapter1_Release(ad);
    }
    IDXGIFactory1_Release(f);
    fflush(stdout);
    return found;
}

/* ---- drawing: a solid colour per buffer, the buffer number as a big digit, and a frame number block ---- */
static const uint8_t g_font[10][7] = { /* 5x7, bit 4 = left column */
    {0x0e, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0e}, {0x04, 0x0c, 0x04, 0x04, 0x04, 0x04, 0x0e}, {0x0e, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1f}, {0x1f, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0e},
    {0x02, 0x06, 0x0a, 0x12, 0x1f, 0x02, 0x02}, {0x1f, 0x10, 0x1e, 0x01, 0x01, 0x11, 0x0e}, {0x06, 0x08, 0x10, 0x1e, 0x11, 0x11, 0x0e}, {0x1f, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08},
    {0x0e, 0x11, 0x11, 0x0e, 0x11, 0x11, 0x0e}, {0x0e, 0x11, 0x11, 0x0f, 0x01, 0x02, 0x0c},
};
static const uint32_t g_colour[MAXBUF] = {0xffd02020u, 0xff20b040u, 0xff2040e0u}; /* B G R A in memory = 0xAARRGGBB as a little-endian word: red, green, blue */

static void fill_rect(uint8_t *base, uint32_t pitch, uint32_t x0, uint32_t y0, uint32_t w, uint32_t h, uint32_t c)
{
    for (uint32_t y = y0; y < y0 + h; y++) {
        uint32_t *row = (uint32_t *)(base + (size_t)y * pitch);
        for (uint32_t x = x0; x < x0 + w; x++)
            row[x] = c;
    }
}

static void draw_digit(uint8_t *base, uint32_t pitch, uint32_t x0, uint32_t y0, uint32_t scale, unsigned dgt, uint32_t fg, uint32_t bg)
{
    for (uint32_t r = 0; r < 7; r++)
        for (uint32_t col = 0; col < 5; col++)
            fill_rect(base, pitch, x0 + col * scale, y0 + r * scale, scale, scale, (g_font[dgt % 10][r] >> (4 - col)) & 1 ? fg : bg);
}

#define CNT_X 64u
#define CNT_Y 64u
#define CNT_SCALE 12u
#define CNT_DIGITS 8u
#define CNT_W (CNT_DIGITS * 6u * CNT_SCALE)
#define CNT_H (7u * CNT_SCALE)

static void draw_counter(uint8_t *base, uint32_t pitch, uint32_t n)
{
    char s[16];

    _snprintf_s(s, sizeof s, _TRUNCATE, "%08u", n);
    for (uint32_t i = 0; i < CNT_DIGITS; i++)
        draw_digit(base, pitch, CNT_X + i * 6u * CNT_SCALE, CNT_Y, CNT_SCALE, (unsigned)(s[i] - '0'), 0xffffffffu, 0xff000000u);
}

static void draw_buffer(uint8_t *base, uint32_t pitch, uint32_t w, uint32_t h, unsigned idx)
{
    const uint32_t scale = h / 10u;

    fill_rect(base, pitch, 0, 0, w, h, g_colour[idx % MAXBUF]);
    if (w > 5u * scale + 64u && h > 7u * scale)
        draw_digit(base, pitch, (w - 5u * scale) / 2u, (h - 7u * scale) / 2u, scale, idx + 1u, 0xffffffffu, g_colour[idx % MAXBUF]);
    if (w > CNT_X + CNT_W && h > CNT_Y + CNT_H)
        draw_counter(base, pitch, 0);
}

static unsigned g_src, g_nopreserve;

int main(int argc, char **argv)
{
    const char *text = "AGX";
    int list = 0, by_luid = 0, counter = 1, setmode = 1, owner = 1, shared = 0, interval = 1;
    unsigned seconds = 10, nbuf = 3, w = 3456, h = 2234;
    LUID luid = {0, 0}, want = {0, 0};
    D3DKMT_OPENADAPTERFROMLUID oa;
    D3DKMT_CREATEDEVICE cd;
    D3DKMT_CREATEPAGINGQUEUE pq;
    D3DKMT_CREATECONTEXTVIRTUAL cc;
    D3DKMT_HANDLE halloc[MAXBUF] = {0};
    int owned = 0, rc;
    unsigned long long flips_ok = 0, flips_fail = 0, vbl_ok = 0, vbl_fail = 0, lock_fail = 0;
    NTSTATUS first_present_fail = STATUS_SUCCESS;
    char what[256];

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--list")) list = 1;
        else if (!strcmp(argv[i], "--adapter") && i + 1 < argc) text = argv[++i];
        else if (!strcmp(argv[i], "--luid") && i + 1 < argc) {
            unsigned long hi, lo;
            if (sscanf_s(argv[++i], "%lx:%lx", &hi, &lo) != 2) { printf("kmtflip: bad --luid (HI:LO hex)\n"); return 1; }
            want.HighPart = (LONG)hi; want.LowPart = (DWORD)lo; by_luid = 1;
        } else if (!strcmp(argv[i], "--seconds") && i + 1 < argc) seconds = (unsigned)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--buffers") && i + 1 < argc) nbuf = (unsigned)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--size") && i + 1 < argc) {
            if (sscanf_s(argv[++i], "%ux%u", &w, &h) != 2) { printf("kmtflip: bad --size (WxH)\n"); return 1; }
        } else if (!strcmp(argv[i], "--stop")) g_stop_on_fail = 1;
        else if (!strcmp(argv[i], "--source") && i + 1 < argc) g_src = (unsigned)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--no-preserve")) g_nopreserve = 1;
        else if (!strcmp(argv[i], "--no-counter")) counter = 0;
        else if (!strcmp(argv[i], "--no-setmode")) setmode = 0;
        else if (!strcmp(argv[i], "--no-owner")) owner = 0;
        else if (!strcmp(argv[i], "--shared")) shared = 1;
        else if (!strcmp(argv[i], "--interval") && i + 1 < argc) interval = (int)strtol(argv[++i], NULL, 0);
        else { printf("usage: kmtflip [--list] [--adapter TEXT | --luid HI:LO] [--seconds N] [--buffers 2|3] [--size WxH] [--stop] [--no-counter] [--no-setmode] [--no-owner] [--shared] [--interval N]\n"); return 1; }
    }
    if (nbuf < 2 || nbuf > MAXBUF || w == 0 || h == 0 || w > AGX_SUBMIT_MAX_DIM || h > AGX_SUBMIT_MAX_DIM) {
        printf("kmtflip: --buffers 2..3, --size within 1..%u\n", (unsigned)AGX_SUBMIT_MAX_DIM);
        return 1;
    }
    setvbuf(stdout, NULL, _IONBF, 0);
    SetConsoleCtrlHandler(on_ctrl, TRUE);
    {
        DWORD sid = 0;
        (void)ProcessIdToSessionId(GetCurrentProcessId(), &sid);
        printf("kmtflip: pid %lu session %lu (console session %lu)%s; %ux%u, %u buffers, %u s, interval %d, counter %d, owner %s, setmode %d\n", GetCurrentProcessId(), sid, WTSGetActiveConsoleSessionId(),
               sid == WTSGetActiveConsoleSessionId() ? "" : " NOT the console session: exclusive ownership will likely be refused", w, h, nbuf, seconds, interval, counter,
               !owner ? "none" : shared ? "SHARED" : "EXCLUSIVE", setmode);
    }
    if (list)
        return pick_adapter(1, "", 0, want, &luid), 0;
    if (!pick_adapter(0, text, by_luid, want, &luid)) {
        printf("kmtflip: no adapter matches; RESULT setup-failed\n");
        return 2;
    }

    memset(&oa, 0, sizeof oa);
    oa.AdapterLuid = luid;
    if (report("D3DKMTOpenAdapterFromLuid", D3DKMTOpenAdapterFromLuid(&oa)) != STATUS_SUCCESS)
        return printf("kmtflip: RESULT setup-failed\n"), 2;
    memset(&cd, 0, sizeof cd);
    cd.hAdapter = oa.hAdapter;
    cd.Flags.RequestVSync = 1; /* CheckDevicePresentSettings: a type-1 device without vsync gets 0xC01E0006 */
    if (report("D3DKMTCreateDevice (RequestVSync 1)", D3DKMTCreateDevice(&cd)) != STATUS_SUCCESS)
        goto close_adapter;
    memset(&pq, 0, sizeof pq);
    pq.hDevice = cd.hDevice;
    pq.Priority = D3DDDI_PAGINGQUEUE_PRIORITY_NORMAL;
    if (report("D3DKMTCreatePagingQueue", D3DKMTCreatePagingQueue(&pq)) != STATUS_SUCCESS)
        goto destroy_device;
    memset(&cc, 0, sizeof cc);
    cc.hDevice = cd.hDevice;
    cc.NodeOrdinal = 0;
    cc.EngineAffinity = 1; /* as agxumd (agxumd_kmt_win.c); no private data: the KMD keeps the layout's shader window base (logged) */
    if (report("D3DKMTCreateContextVirtual (node 0)", D3DKMTCreateContextVirtual(&cc)) != STATUS_SUCCESS)
        goto destroy_pq;
    printf("kmtflip: adapter 0x%x device 0x%x paging queue 0x%x (sync 0x%x) context 0x%x\n", oa.hAdapter, cd.hDevice, pq.hPagingQueue, pq.hSyncObject, cc.hContext);

    /* the primaries: bit-0 Primary (no D3DKMT_CREATEALLOCATION.Flags.SwapChainBackBuffer), source 0, linear BGRA8, CPU-visible */
    for (unsigned i = 0; i < nbuf; i++) {
        agx_alloc_priv p;
        D3DDDI_ALLOCATIONINFO2 ai;
        D3DKMT_CREATEALLOCATION ca;

        memset(&p, 0, sizeof p);
        p.size_bytes = ((uint64_t)w * 4u * h + 0xFFFFu) & ~(uint64_t)0xFFFFu;
        p.magic = AGX_ALLOC_MAGIC;
        p.version = AGX_PRIV_VERSION;
        p.kind = AGX_ALLOC_KIND_TARGET;
        p.flags = AGX_ALLOC_FLAG_CPU_VISIBLE | AGX_ALLOC_FLAG_PRIMARY;
        p.layout = AGX_LAYOUT_LINEAR;
        p.width = w;
        p.height = h;
        p.pitch_bytes = w * 4u;
        p.format = AGX_FMT_BGRA8_UNORM;
        memset(&ai, 0, sizeof ai);
        ai.pPrivateDriverData = &p;
        ai.PrivateDriverDataSize = sizeof p;
        ai.VidPnSourceId = g_src;
        ai.Flags.Primary = 1;
        memset(&ca, 0, sizeof ca);
        ca.hDevice = cd.hDevice;
        ca.NumAllocations = 1;
        ca.pAllocationInfo2 = &ai;
        _snprintf_s(what, sizeof what, _TRUNCATE, "D3DKMTCreateAllocation2 primary %u (%ux%u BGRA8 linear pitch %u size 0x%llx, Primary 1, VidPnSourceId 0, CPU_VISIBLE|PRIMARY)", i, w, h, w * 4u,
                    (unsigned long long)p.size_bytes);
        if (report(what, D3DKMTCreateAllocation2(&ca)) != STATUS_SUCCESS)
            goto destroy_allocs;
        halloc[i] = ai.hAllocation;
        printf("kmtflip:   primary %u = allocation 0x%x\n", i, halloc[i]);
    }
    {
        D3DDDI_MAKERESIDENT mr;
        NTSTATUS st;

        memset(&mr, 0, sizeof mr);
        mr.hPagingQueue = pq.hPagingQueue;
        mr.NumAllocations = nbuf;
        mr.AllocationList = halloc;
        st = report("D3DKMTMakeResident (all primaries)", D3DKMTMakeResident(&mr));
        if (st == STATUS_PENDING) {
            D3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMCPU wf;
            UINT64 fv = mr.PagingFenceValue;

            memset(&wf, 0, sizeof wf);
            wf.hDevice = cd.hDevice;
            wf.ObjectCount = 1;
            wf.ObjectHandleArray = &pq.hSyncObject;
            wf.FenceValueArray = &fv;
            _snprintf_s(what, sizeof what, _TRUNCATE, "D3DKMTWaitForSynchronizationObjectFromCpu (paging fence %llu)", (unsigned long long)fv);
            st = report(what, D3DKMTWaitForSynchronizationObjectFromCpu(&wf));
        }
        if (st != STATUS_SUCCESS && g_stop_on_fail)
            goto destroy_allocs;
    }
    for (unsigned i = 0; i < nbuf; i++) {
        D3DKMT_LOCK2 l;
        D3DKMT_UNLOCK2 u;

        memset(&l, 0, sizeof l);
        l.hDevice = cd.hDevice;
        l.hAllocation = halloc[i];
        _snprintf_s(what, sizeof what, _TRUNCATE, "D3DKMTLock2 primary %u", i);
        if (report(what, D3DKMTLock2(&l)) != STATUS_SUCCESS || l.pData == NULL) {
            if (g_stop_on_fail)
                goto destroy_allocs;
            continue;
        }
        draw_buffer((uint8_t *)l.pData, w * 4u, w, h, i);
        printf("kmtflip:   primary %u drawn at %p: colour 0x%08x, digit %u\n", i, l.pData, g_colour[i], i + 1u);
        memset(&u, 0, sizeof u);
        u.hDevice = cd.hDevice;
        u.hAllocation = halloc[i];
        _snprintf_s(what, sizeof what, _TRUNCATE, "D3DKMTUnlock2 primary %u", i);
        (void)report(what, D3DKMTUnlock2(&u));
    }
    if (g_failed_step && g_stop_on_fail)
        goto destroy_allocs;

    if (owner) {
        D3DKMT_SETVIDPNSOURCEOWNER so;
        D3DKMT_VIDPNSOURCEOWNER_TYPE t = shared ? D3DKMT_VIDPNSOURCEOWNER_SHARED : D3DKMT_VIDPNSOURCEOWNER_EXCLUSIVE;
        D3DDDI_VIDEO_PRESENT_SOURCE_ID src = g_src;

        memset(&so, 0, sizeof so);
        so.hDevice = cd.hDevice;
        so.pType = &t;
        so.pVidPnSourceId = &src;
        so.VidPnSourceCount = 1;
        if (report(shared ? "D3DKMTSetVidPnSourceOwner SHARED source 0" : "D3DKMTSetVidPnSourceOwner EXCLUSIVE source 0", D3DKMTSetVidPnSourceOwner(&so)) == STATUS_SUCCESS)
            owned = 1;
        else if (g_stop_on_fail)
            goto destroy_allocs;
    }
    if (setmode) {
        D3DKMT_SETDISPLAYMODE sm;
        NTSTATUS st;

        memset(&sm, 0, sizeof sm);
        sm.hDevice = cd.hDevice;
        sm.hPrimaryAllocation = halloc[0];
        sm.ScanLineOrdering = D3DDDI_VSSLO_PROGRESSIVE;
        sm.DisplayOrientation = D3DDDI_ROTATION_IDENTITY;
        sm.Flags.PreserveVidPn = g_nopreserve ? 0 : 1; /* the mode stays the committed one: only the primary changes */
        st = report("D3DKMTSetDisplayMode primary 0 (progressive, identity, PreserveVidPn)", D3DKMTSetDisplayMode(&sm));
        if (st != STATUS_SUCCESS) {
            printf("kmtflip:   PrivateDriverFormatAttribute out %u\n", sm.PrivateDriverFormatAttribute);
            if (g_stop_on_fail)
                goto release;
        }
    }

    /* the flip loop: present the next primary, wait for the vblank */
    {
        ULONGLONG t0 = GetTickCount64(), tend = t0 + (ULONGLONG)seconds * 1000u, t1;
        unsigned cur = 0;
        uint32_t frame = 0;

        printf("kmtflip: flipping for %u s\n", seconds);
        while (!g_stop && GetTickCount64() < tend) {
            unsigned next = (cur + 1u) % nbuf;
            D3DKMT_PRESENT pr;
            D3DKMT_WAITFORVERTICALBLANKEVENT vb;
            NTSTATUS st;

            frame++;
            if (counter) {
                D3DKMT_LOCK2 l;

                memset(&l, 0, sizeof l);
                l.hDevice = cd.hDevice;
                l.hAllocation = halloc[next];
                st = D3DKMTLock2(&l);
                if (st == STATUS_SUCCESS && l.pData != NULL) {
                    D3DKMT_UNLOCK2 u;

                    draw_counter((uint8_t *)l.pData, w * 4u, frame);
                    memset(&u, 0, sizeof u);
                    u.hDevice = cd.hDevice;
                    u.hAllocation = halloc[next];
                    (void)D3DKMTUnlock2(&u);
                } else if (lock_fail++ < 4) {
                    printf("kmtflip: frame %u: D3DKMTLock2 primary %u -> 0x%08lx (counter not drawn)\n", frame, next, (unsigned long)st);
                }
            }
            memset(&pr, 0, sizeof pr);
            pr.hContext = cc.hContext;
            pr.VidPnSourceId = g_src;
            pr.hSource = halloc[next];
            pr.FlipInterval = interval == 0 ? D3DDDI_FLIPINTERVAL_IMMEDIATE : (D3DDDI_FLIPINTERVAL_TYPE)interval;
            pr.Flags.Flip = 1;
            st = D3DKMTPresent(&pr);
            if (st == STATUS_SUCCESS) {
                flips_ok++;
                cur = next;
                if (flips_ok <= 4)
                    printf("kmtflip: frame %u: D3DKMTPresent Flip primary %u (0x%x) -> 0x00000000\n", frame, next, halloc[next]);
            } else {
                if (flips_fail++ < 8)
                    printf("kmtflip: frame %u: D3DKMTPresent Flip primary %u (0x%x) -> 0x%08lx FAIL\n", frame, next, halloc[next], (unsigned long)st);
                if (first_present_fail == STATUS_SUCCESS)
                    first_present_fail = st;
                if (g_stop_on_fail)
                    break;
            }
            memset(&vb, 0, sizeof vb);
            vb.hAdapter = oa.hAdapter;
            vb.hDevice = cd.hDevice;
            vb.VidPnSourceId = g_src;
            st = D3DKMTWaitForVerticalBlankEvent(&vb);
            if (st == STATUS_SUCCESS)
                vbl_ok++;
            else {
                if (vbl_fail++ < 4)
                    printf("kmtflip: frame %u: D3DKMTWaitForVerticalBlankEvent -> 0x%08lx FAIL\n", frame, (unsigned long)st);
                if (g_stop_on_fail)
                    break;
                Sleep(8); /* no vblank event: keep the loop from spinning (an error path, not a pacing method) */
            }
            if (flips_ok != 0 && flips_ok % 120 == 0)
                printf("kmtflip: %llu flips, %llu failed, %llu vblanks, %.1f s\n", flips_ok, flips_fail, vbl_ok, (double)(GetTickCount64() - t0) / 1000.0);
        }
        t1 = GetTickCount64();
        printf("kmtflip: flips ok %llu failed %llu (first failure 0x%08lx), vblank waits ok %llu failed %llu, counter lock failures %llu, %.2f s, %.1f flips/s\n", flips_ok, flips_fail,
               (unsigned long)first_present_fail, vbl_ok, vbl_fail, lock_fail, (double)(t1 - t0) / 1000.0, t1 > t0 ? (double)flips_ok * 1000.0 / (double)(t1 - t0) : 0.0);
    }

release:
    if (owned) {
        D3DKMT_SETVIDPNSOURCEOWNER so;

        memset(&so, 0, sizeof so);
        so.hDevice = cd.hDevice;
        so.VidPnSourceCount = 0; /* release every source this device owns */
        (void)report("D3DKMTSetVidPnSourceOwner release", D3DKMTSetVidPnSourceOwner(&so));
    }
destroy_allocs:
    for (unsigned i = 0; i < nbuf; i++)
        if (halloc[i] != 0) {
            D3DKMT_DESTROYALLOCATION2 da;

            memset(&da, 0, sizeof da);
            da.hDevice = cd.hDevice;
            da.phAllocationList = &halloc[i];
            da.AllocationCount = 1;
            _snprintf_s(what, sizeof what, _TRUNCATE, "D3DKMTDestroyAllocation2 primary %u", i);
            (void)report(what, D3DKMTDestroyAllocation2(&da));
        }
    {
        D3DKMT_DESTROYCONTEXT dc;

        memset(&dc, 0, sizeof dc);
        dc.hContext = cc.hContext;
        if (dc.hContext != 0)
            (void)report("D3DKMTDestroyContext", D3DKMTDestroyContext(&dc));
    }
destroy_pq:
    {
        D3DDDI_DESTROYPAGINGQUEUE dq;

        memset(&dq, 0, sizeof dq);
        dq.hPagingQueue = pq.hPagingQueue;
        (void)report("D3DKMTDestroyPagingQueue", D3DKMTDestroyPagingQueue(&dq));
    }
destroy_device:
    {
        D3DKMT_DESTROYDEVICE dd;

        memset(&dd, 0, sizeof dd);
        dd.hDevice = cd.hDevice;
        (void)report("D3DKMTDestroyDevice", D3DKMTDestroyDevice(&dd));
    }
close_adapter:
    {
        D3DKMT_CLOSEADAPTER ca;

        memset(&ca, 0, sizeof ca);
        ca.hAdapter = oa.hAdapter;
        (void)report("D3DKMTCloseAdapter", D3DKMTCloseAdapter(&ca));
    }
    rc = g_failed_step ? 2 : (flips_fail != 0 || flips_ok == 0) ? 3 : 0;
    printf("kmtflip: RESULT %s (flips ok %llu failed %llu)\n", rc == 0 ? "PASS" : rc == 2 ? "setup-failed" : "presents-failed", flips_ok, flips_fail);
    return rc;
}
