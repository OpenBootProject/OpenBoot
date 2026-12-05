// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_log.c - logging (OutputDebugString), once-only stub notices, error reporting helpers. */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "agxumd_ddi.h"
#include "agxumd_skip.h"
#include "agxumd_ledger.h"

/* INTEGRATION.md 028: logging costs nothing unless somebody listens.  A line is formatted only when AGXUMD_LOGFILE names a file, AGXUMD_DEBUGSTR is set (OutputDebugString for DebugView), or a debugger is
 * attached; otherwise agx_log returns at once (M2-PREP 70: the log file cost 1.6 ms per frame, an open / write / close per line).  The file is opened once (append) and written through a 32 KiB buffer:
 * one WriteFile per 32 KiB, at every ExecuteCommandLists (before and after), at device / adapter destroy, at process detach, and at once for a line that reports a failure, a timeout or a device error (a hung run keeps its
 * last lines). */
#include "agxumd_logbuf.h"

#define AGX_LOG_BUF_BYTES 32768u
static SRWLOCK g_log_lock = SRWLOCK_INIT;
static char g_log_mem[AGX_LOG_BUF_BYTES];
static agx_logbuf g_log_lb;
static HANDLE g_log_file = INVALID_HANDLE_VALUE;
static BOOL g_log_dbgstr;
static volatile LONG g_log_state = -1;      /* -1: environment not read yet, 0: read */

static int log_write(void *user, const char *p, size_t n)
{
    DWORD w;

    (void)user;
    return WriteFile(g_log_file, p, (DWORD)n, &w, NULL) ? 0 : -1;
}

/* DWMHANG.md Q4: "{pid}" in the name becomes the process id, so a machine-wide AGXUMD_LOGFILE (Session Manager environment) gives dwm.exe and every other process a file of its own from boot */
static HANDLE log_open_named(char *path)
{
    char *tok = strstr(path, "{pid}");

    if (tok) {
        char named[300];

        *tok = 0;
        _snprintf_s(named, sizeof named, _TRUNCATE, "%s%lu%s", path, (unsigned long)GetCurrentProcessId(), tok + 5);
        return CreateFileA(named, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    }
    return CreateFileA(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
}

static void log_init(void)
{
    if (g_log_state >= 0)
        return;
    AcquireSRWLockExclusive(&g_log_lock);
    if (g_log_state < 0) {
        char path[260];

        g_log_dbgstr = GetEnvironmentVariableA("AGXUMD_DEBUGSTR", path, sizeof path) > 0 && path[0] && path[0] != '0';
        if (GetEnvironmentVariableA("AGXUMD_LOGFILE", path, sizeof path) > 0 && path[0])
            g_log_file = log_open_named(path);
        g_log_lb.buf = g_log_mem;
        g_log_lb.cap = sizeof g_log_mem;
        g_log_lb.write = log_write;
        g_log_state = 0;
    }
    ReleaseSRWLockExclusive(&g_log_lock);
}

BOOL agx_log_enabled(void)
{
    log_init();
    return g_log_file != INVALID_HANDLE_VALUE || g_log_dbgstr || IsDebuggerPresent();
}

void agx_log_flush(void)
{
    if (g_log_state < 0 || g_log_file == INVALID_HANDLE_VALUE)
        return;
    AcquireSRWLockExclusive(&g_log_lock);
    agx_logbuf_flush(&g_log_lb);
    ReleaseSRWLockExclusive(&g_log_lock);
}

/* PERF.md section 7: the LAT3 sink. Its own file and buffer (64 KiB, one WriteFile when full and at process detach), so that measuring needs no UMD log; with AGXUMD_DEBUGSTR also OutputDebugString */
static SRWLOCK g_lat_lock = SRWLOCK_INIT;
static char g_lat_mem[65536];
static agx_logbuf g_lat_lb;
static HANDLE g_lat_file = INVALID_HANDLE_VALUE;
static int g_lat_state;                     /* 0 not opened yet, 1 opened (or failed: the file handle says) */

static int lat_write(void *user, const char *p, size_t n)
{
    DWORD w;

    (void)user;
    return g_lat_file != INVALID_HANDLE_VALUE && WriteFile(g_lat_file, p, (DWORD)n, &w, NULL) ? 0 : -1;
}

void agx_lat3_line(const char *line)
{
    char ln[2048];   /* NATIVE-PERF S0: the AGXPERF line is about 700 characters (480 cut the LAT3 lines, 600+, as well) */

    AcquireSRWLockExclusive(&g_lat_lock);
    if (!g_lat_state) {
        char path[300];
        DWORD n = GetEnvironmentVariableA("AGXUMD_LATFILE", path, sizeof path);

        if (n == 0 || n >= sizeof path) {
            DWORD t = GetTempPathA(sizeof path, path);

            if (t == 0 || t > sizeof path - 40)
                strcpy_s(path, sizeof path, "C:\\");
            _snprintf_s(path + strlen(path), sizeof path - strlen(path), _TRUNCATE, "agxumd-lat3-%lu.txt", GetCurrentProcessId());
        }
        g_lat_file = CreateFileA(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        g_lat_lb.buf = g_lat_mem;
        g_lat_lb.cap = sizeof g_lat_mem;
        g_lat_lb.write = lat_write;
        g_lat_state = 1;
    }
    _snprintf_s(ln, sizeof ln, _TRUNCATE, "agxumd: %s\n", line);
    if (g_lat_file != INVALID_HANDLE_VALUE)
        agx_logbuf_put(&g_lat_lb, ln, strlen(ln));
    ReleaseSRWLockExclusive(&g_lat_lock);
    if (g_log_dbgstr)
        OutputDebugStringA(ln);
}

static void lat_flush(void);

/* NATIVE-PERF S0: the AGXPERF ledger line (agxumd_ledger.h) to the LAT3 file, flushed at once; written when the ledger moved since the last line */
void agx_ul_emit(void)
{
    static unsigned long long last = (unsigned long long)-1;
    static volatile LONG busy;
    char body[1900];
    unsigned long long gen;
    size_t n;

    if (!AGX_UL_ON() || (gen = agx_ul_generation()) == last || InterlockedExchange(&busy, 1))
        return;
    last = gen;
    n = agx_ul_format(body, sizeof body, (unsigned long)GetCurrentProcessId(), agx_query_ticks_per_sec());
    if (n != 0) {
        agx_lat3_line(body);
        lat_flush();
    }
    InterlockedExchange(&busy, 0);
}

static void lat_flush(void)
{
    AcquireSRWLockExclusive(&g_lat_lock);
    if (g_lat_state && g_lat_file != INVALID_HANDLE_VALUE)
        agx_logbuf_flush(&g_lat_lb);
    ReleaseSRWLockExclusive(&g_lat_lock);
}

#if defined(_M_ARM64EC)
/* G0-ARM64X: a diagnostic of the EC half only (an x64 process under Prism): with AGXUMD_VEH=<file, {pid} allowed> a vectored handler writes every access violation / stack overflow / illegal
 * instruction of the process (code, address as module+rva, the faulting access, a backtrace of module+rva) to that file, then lets the exception go on.  First proof run on the M5 (ht1202T085819):
 * every x64 d3d11scenes run ended 0xc0000005 at agxumd.dll+0x4e33ea (tssTlsCallback of the vcruntime) after CloseAdapter, with an older build clean. */
static char g_veh_path[260];
static volatile LONG g_veh_busy;

static void veh_put(HANDLE f, const char *fmt, ...)
{
    char b[400];
    DWORD w;
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = _vsnprintf_s(b, sizeof b, _TRUNCATE, fmt, ap);
    va_end(ap);
    if (n > 0)
        WriteFile(f, b, (DWORD)n, &w, NULL);
}

static void veh_where(char *out, size_t cap, void *addr)
{
    HMODULE m = NULL;
    char name[MAX_PATH] = "?";

    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)addr, &m) && m) {
        GetModuleFileNameA(m, name, sizeof name);
        _snprintf_s(out, cap, _TRUNCATE, "%s+0x%llx", strrchr(name, '\\') ? strrchr(name, '\\') + 1 : name, (unsigned long long)((char *)addr - (char *)m));
    } else {
        _snprintf_s(out, cap, _TRUNCATE, "%p", addr);
    }
}

static LONG CALLBACK agx_veh(PEXCEPTION_POINTERS ep)
{
    const DWORD c = ep->ExceptionRecord->ExceptionCode;
    HANDLE f;
    void *bt[24];
    USHORT n, i;
    char w[300];
    char path[300];
    char *pp;

    if (c != 0xc0000005u && c != 0xc00000fdu && c != 0xc000001du && c != 0xc0000409u)
        return EXCEPTION_CONTINUE_SEARCH;
    if (InterlockedExchange(&g_veh_busy, 1))
        return EXCEPTION_CONTINUE_SEARCH;
    strcpy_s(path, sizeof path, g_veh_path);
    pp = strstr(path, "{pid}");
    if (pp) {
        char tail[260];
        strcpy_s(tail, sizeof tail, pp + 5);
        _snprintf_s(pp, sizeof path - (size_t)(pp - path), _TRUNCATE, "%lu%s", GetCurrentProcessId(), tail);
    }
    f = CreateFileA(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f != INVALID_HANDLE_VALUE) {
        veh_where(w, sizeof w, ep->ExceptionRecord->ExceptionAddress);
        veh_put(f, "VEH: code 0x%08lx at %s tid %lu, access %s of %p\n", c, w, GetCurrentThreadId(),
                ep->ExceptionRecord->NumberParameters >= 2 ? (ep->ExceptionRecord->ExceptionInformation[0] == 0 ? "read" : ep->ExceptionRecord->ExceptionInformation[0] == 1 ? "write" : "exec") : "?",
                ep->ExceptionRecord->NumberParameters >= 2 ? (void *)ep->ExceptionRecord->ExceptionInformation[1] : NULL);
        n = RtlCaptureStackBackTrace(0, 24, bt, NULL);
        for (i = 0; i < n; i++) {
            veh_where(w, sizeof w, bt[i]);
            veh_put(f, "  #%u %s\n", (unsigned)i, w);
        }
        CloseHandle(f);
    }
    InterlockedExchange(&g_veh_busy, 0);
    return EXCEPTION_CONTINUE_SEARCH;
}
#endif

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved)
{
    (void)inst;
    (void)reserved;
#if defined(_M_ARM64EC)
    if (reason == DLL_PROCESS_ATTACH && GetEnvironmentVariableA("AGXUMD_VEH", g_veh_path, sizeof g_veh_path) > 0)
        AddVectoredExceptionHandler(1, agx_veh);
#endif
    if (reason == DLL_PROCESS_DETACH) {
        agx_skip_emit();
        agx_ul_emit();
        agx_log_flush();
        lat_flush();
    }
    return TRUE;
}

/* LOGREG (DESK3, from DESKRENDER f3b7cb22): with the bit set in the UmdGG mask and no AGXUMD_LOGFILE in this process (dwm.exe and explorer.exe of a running boot have none), the admin-only
 * HKLM\\SOFTWARE\\OpenBoot\\agxumd value LogFile (REG_SZ, "{pid}" allowed) names the log file.  Called by the mask loader (agxumd_gg_init) after the mask is known.  Bit clear: never called. */
void agx_log_open_registry(void)
{
    char path[260];
    DWORD sz = (DWORD)sizeof path;

    log_init();
    AcquireSRWLockExclusive(&g_log_lock);
    if (g_log_file == INVALID_HANDLE_VALUE && RegGetValueA(HKEY_LOCAL_MACHINE, "SOFTWARE\\OpenBoot\\agxumd", "LogFile", RRF_RT_REG_SZ, NULL, path, &sz) == ERROR_SUCCESS && path[0])
        g_log_file = log_open_named(path);
    ReleaseSRWLockExclusive(&g_log_lock);
}

void agx_log(const char *fmt, ...)
{
    char buf[512];
    int n;
    va_list ap;
    BOOL dbg;

    if (!agx_log_enabled())
        return;
    n = _snprintf_s(buf, sizeof buf, _TRUNCATE, "agxumd: [%llu] ", (unsigned long long)GetTickCount64() % 100000ull);   /* ms ticks (mod 100 s): where a call spends its time */
    if (n < 0)
        return;
    va_start(ap, fmt);
    _vsnprintf_s(buf + n, sizeof buf - (size_t)n - 2, _TRUNCATE, fmt, ap);
    va_end(ap);
    strcat_s(buf, sizeof buf, "\n");
    dbg = g_log_dbgstr || IsDebuggerPresent();
    if (dbg)
        OutputDebugStringA(buf);
    if (g_log_file != INVALID_HANDLE_VALUE) {
        const size_t len = strlen(buf);

        AcquireSRWLockExclusive(&g_log_lock);
        agx_logbuf_put(&g_log_lb, buf, len);
        if (strstr(buf, "refused") || strstr(buf, "failed") || strstr(buf, "timed out") || strstr(buf, "did not reach") ||
            strstr(buf, "device error"))   /* KREJ / the hazard list 57: a test that crashes right after a removal kept none of its device error lines */
            agx_logbuf_flush(&g_log_lb);
        ReleaseSRWLockExclusive(&g_log_lock);
    }
}

/* TOOLSKIP.md: the skip ledger line.  Written when the ledger moved since the last line (the first call always writes one: a process that skipped nothing says so), flushed at once. */
void agx_skip_emit(void)
{
    static unsigned long last = (unsigned long)-1;
    static volatile LONG busy;
    char ln[1900];
    char body[1700];
    unsigned long gen = agx_skip_generation();
    size_t n;

    if (!agx_log_enabled() || gen == last || InterlockedExchange(&busy, 1))
        return;
    last = gen;
    n = agx_skip_format(body, sizeof body, (unsigned long)GetCurrentProcessId());
    if (n == 0)
        strcpy_s(body, sizeof body, "AGXSKIP v1 overflow");
    _snprintf_s(ln, sizeof ln, _TRUNCATE, "agxumd: [%llu] %s\n", (unsigned long long)GetTickCount64() % 100000ull, body);
    if (g_log_dbgstr || IsDebuggerPresent())
        OutputDebugStringA(ln);
    if (g_log_file != INVALID_HANDLE_VALUE) {
        AcquireSRWLockExclusive(&g_log_lock);
        agx_logbuf_put(&g_log_lb, ln, strlen(ln));
        agx_logbuf_flush(&g_log_lb);
        ReleaseSRWLockExclusive(&g_log_lock);
    }
    InterlockedExchange(&busy, 0);
}

#define MAX_SEEN 512
static const char *g_seen[MAX_SEEN];   /* names are string literals: compare by pointer first, then by content */
static LONG g_nseen;
static SRWLOCK g_seen_lock = SRWLOCK_INIT;

/* returns 1 the first time a name is seen */
static int first_time(const char *name)
{
    int first = 1;
    LONG i;

    AcquireSRWLockExclusive(&g_seen_lock);
    for (i = 0; i < g_nseen; i++)
        if (g_seen[i] == name || strcmp(g_seen[i], name) == 0) {
            first = 0;
            break;
        }
    if (first && g_nseen < MAX_SEEN)
        g_seen[g_nseen++] = name;
    ReleaseSRWLockExclusive(&g_seen_lock);
    return first;
}

void agx_stub_log(const char *name)
{
    if (first_time(name))
        agx_log("DDI %s is not implemented (stub)", name);
}

void agx_set_device_error(agx_device *d, HRESULT hr)
{
    D3D10DDI_HRTDEVICE rt;

    if (!d || !d->um || !d->um->pfnSetErrorCb)
        return;
    {
        static volatile LONG n;
        if (InterlockedIncrement(&n) <= 64)
            agx_log("SetErrorCb 0x%08x: the UMD removes the device (failed)", (unsigned)hr);
    }   /* B2 fix 2: every UMD-made device removal leaves a line */
    rt.handle = d->hRTDevice.handle;
    d->um->pfnSetErrorCb(rt, hr);
}

void agx_set_list_error(agx_cmdlist *l, HRESULT hr)
{
    if (!l || !l->dev || !l->dev->um || !l->dev->um->pfnSetCommandListErrorCb)
        return;
    {
        static volatile LONG n;
        if (InterlockedIncrement(&n) <= 64)
            agx_log("SetCommandListErrorCb 0x%08x: the list fails at Close (failed)", (unsigned)hr);
    }
    l->dev->um->pfnSetCommandListErrorCb(l->rt, hr);
}

HRESULT agx_front_err_to_hr(int err)
{
    switch (err & 0xff) {
    case AGX_FRONT_ERR_NOTIMPL:
        return E_NOTIMPL;
    case AGX_FRONT_ERR_INVALIDARG:
        return E_INVALIDARG;
    default:
        return E_FAIL;
    }
}

#ifndef D3DDDIERR_DEVICEREMOVED
#define D3DDDIERR_DEVICEREMOVED ((HRESULT)0x88760870L)   /* MAKE_D3DHRESULT(2160), d3dumddi.h */
#endif

void agx_list_error_cb(void *user, int err)
{
    agx_cmdlist *l = (agx_cmdlist *)user;

    /* LINES.md: a list that fails inside ExecuteCommandLists was closed with S_OK and accepted by the runtime; a list error now leaves D3D11On12 with a list it cannot Reset (agx-int-122:
     * dwm AV d3d11on12+0x384a0, twice).  Report device removal through the device callback (the TDR path D3D11On12 / DXGI handle: DXGI_ERROR_DEVICE_REMOVED to the app); the front has
     * logged and counted the refusal */
    if (err & AGX_FRONT_ERR_EXEC) {
        if (l && l->dev)
            agx_set_device_error(l->dev, D3DDDIERR_DEVICEREMOVED);
        return;
    }
    agx_set_list_error(l, agx_front_err_to_hr(err));
}

void agx_front_log_cb(void *user, const char *line)
{
    (void)user;
    agx_log("%s", line);
}

void agx_stub_cmdlist(D3D12DDI_HCOMMANDLIST h, const char *name)
{
    agx_cmdlist *l = (agx_cmdlist *)h.pDrvPrivate;

    agx_stub_log(name);
    if (l && l->magic == AGX_MAGIC_LIST)
        agx_set_list_error(l, E_NOTIMPL);
}

void agx_stub_device(D3D12DDI_HDEVICE h, const char *name)
{
    agx_device *d = (agx_device *)h.pDrvPrivate;

    agx_stub_log(name);
    if (d && d->magic == AGX_MAGIC_DEVICE)
        agx_set_device_error(d, E_NOTIMPL);
}

uint32_t agx_next_id(agx_device *d)
{
    LONG v = InterlockedIncrement(&d->next_id);

    return (uint32_t)v;
}
