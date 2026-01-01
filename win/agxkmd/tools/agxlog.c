// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxlog.exe: console reader for the agxsys driver's P-LOG page and the first-light rerun. Plain C, ARM64 (or any arch), system libraries only (cfgmgr32).
 *
 *   agxlog            print the log lines once and exit
 *   agxlog -f         follow: print what is new, until Ctrl-C; reopens the device after a remove / install-new / scan cycle
 *   agxlog -g [--hang [N]]  the firmware-side GPU state (IOCTL_AGXSYS_GET_GPUSTATE): now, the report taken at the last hang before the reset, or hang report #N
 *                       (1 = the first, before the first reset; the driver keeps #1 and the newest 3)
 *   agxlog -k Name[=V] read (or set) one runtime knob of the running adapter (IOCTL_AGXSYS_KNOB, FULLRESET.md Q5); the registry is not written; repeatable
 *   agxlog -P FILE    the primary the panel scans out (IOCTL_AGXSYS_GET_SCANOUT, DisplayMode 3): FILE = header (struct agxsys_scanout_hdr) + raw bytes; exit 7 when no frame is shown
 *   agxlog -B         SECNEXT, read only: the bank-1 leaf dump (`bank1:` lines: fwva, the 2^42 form, PTE, permission index, class per firmware buffer and the histogram of every bank-1 leaf); exit 7 = no dump found in the log
 *   agxlog -S FILE    SECS6 P-SNAP, read only: a snapshot of the UMA pool structures (IOCTL_AGXSYS_GET_SNAP), taken under the submit gate; FILE = the file tools/secsnap/psnap.py reads ('PSNP' v1); exit 7 when the pool is not mapped
 *   agxlog -r         run the first-light jobs again (IOCTL_AGXSYS_RERUN_FIRST_LIGHT), then print the new log lines and the verdict
 *   agxlog -a         with the default / -r: print every record, not only the ones after the last seq seen (default for a single run is all)
 *   agxlog -n         no sequence numbers in front of the lines
 *   agxlog -x         the extended text log (every agx_log line in full) and exit
 *   agxlog -c         the persistent crumb ring (005): every crumb and adapter log line since the first load, across failed starts, stops and driver reloads. Source: the control device (IOCTL_AGXSYS_GET_CRUMBS,
 *                     works without a running adapter, e.g. after Code 43), else the file \SystemRoot\Temp\agxkmd-crumbs.bin the driver writes at StopDevice / RemoveDevice / failed start / Unload
 *                     (works with the driver unloaded). Lines: "<seq> i<instance> <sec>.<ms> <text>"; "L " in front = an agx_log line, otherwise a crumb.
 *   agxlog -c --after N   only the lines with seq > N (poll: remember the last seq printed)
 *   agxlog -s         state: loaded image build + load time, service state, devnode status / problem code, ring counters and file results, LastStep / LastStartFail, the Parameters that matter
 *
 * Exit codes: 0 ok, 1 usage, 2 neither the agxsys device interface nor the agxkmd control device \\.\AgxKmdCtl is present (driver not started), 3 an IOCTL failed (message has the Win32 error), 4 the page is not a valid P-LOG, 6 a knob was refused (unknown name, out of range, no running adapter), 5 the rerun ran and the compute
 * job or the requested render job did not pass. Needs an elevated shell (the device object allows SYSTEM and Administrators only). Output is flushed per line, so it works over ssh.
 * The page layout is core\agx_logbuf.h (magic, next_seq, count, records of 192 bytes); the IOCTL contract is sys\agxsys_ioctl.h. */
#include <windows.h>
#include <winioctl.h>
#include <winsvc.h>
#include <cfgmgr32.h>
#include <initguid.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#include "agxsys_ioctl.h"
#include "agx_logbuf.h"
#include "agx_pcr.h"

static volatile LONG g_stop;

static BOOL WINAPI on_ctrl(DWORD t)
{
    (void)t;
    InterlockedExchange(&g_stop, 1);
    return TRUE;
}

/* the first present interface instance; opens it read/write */
/* agxsys: the device interface GUID_DEVINTERFACE_AGXSYS (the older driver). */
static HANDLE open_agxsys(DWORD *err)
{
    ULONG cch = 0;
    WCHAR *list, *p;
    HANDLE h = INVALID_HANDLE_VALUE;
    CONFIGRET cr;

    cr = CM_Get_Device_Interface_List_SizeW(&cch, (LPGUID)&GUID_DEVINTERFACE_AGXSYS, NULL, CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
    if (cr != CR_SUCCESS || cch <= 1) {
        *err = ERROR_FILE_NOT_FOUND;
        return h;
    }
    list = (WCHAR *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, (SIZE_T)cch * sizeof(WCHAR));
    if (list == NULL) {
        *err = ERROR_NOT_ENOUGH_MEMORY;
        return h;
    }
    cr = CM_Get_Device_Interface_ListW((LPGUID)&GUID_DEVINTERFACE_AGXSYS, NULL, list, cch, CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
    *err = ERROR_FILE_NOT_FOUND;
    if (cr == CR_SUCCESS) {
        for (p = list; *p != 0; p += wcslen(p) + 1) {
            h = CreateFileW(p, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
            if (h != INVALID_HANDLE_VALUE)
                break;
            *err = GetLastError();
        }
    }
    HeapFree(GetProcessHeap(), 0, list);
    return h;
}

/* The agxkmd control device \\.\AgxKmdCtl first (wddm/agx_wddm_aux.c: same IOCTLs, same DACL, created by DriverEntry; agxkmd has no device interface of its own), then the agxsys interface. */
static HANDLE open_device(DWORD *err)
{
    DWORD e1, e2 = ERROR_FILE_NOT_FOUND;
    HANDLE h = CreateFileW(L"\\\\.\\AgxKmdCtl", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);

    if (h != INVALID_HANDLE_VALUE) {
        *err = 0;
        return h;
    }
    e1 = GetLastError();
    h = open_agxsys(&e2);
    /* report the more informative error: an existing but refused device (access denied) beats "not found" */
    *err = (e1 != ERROR_FILE_NOT_FOUND && e1 != ERROR_PATH_NOT_FOUND) ? e1 : e2;
    return h;
}

/* Prints the records with seq > *last (all of them when *all), returns the count printed; -1 when the page is not valid. */
static int print_page(const uint8_t *page, uint32_t *last, int all, int plain)
{
    uint64_t magic;
    uint32_t count, i, shown = 0;

    memcpy(&magic, page, 8);
    memcpy(&count, page + 16, 4);
    if (magic != AGX_LOGBUF_MAGIC || count > AGX_LOGBUF_MAX)
        return -1;
    for (i = 0; i < count; i++) {
        const uint8_t *r = page + AGX_LOGBUF_DATA_OFF + (size_t)i * AGX_LOGBUF_REC;
        uint32_t seq;
        uint16_t len;
        char text[AGX_LOGBUF_TEXT];

        memcpy(&seq, r, 4);
        memcpy(&len, r + 4, 2);
        if (len >= AGX_LOGBUF_TEXT)
            len = AGX_LOGBUF_TEXT - 1;
        memcpy(text, r + 8, len);
        text[len] = 0;
        if (!all && seq <= *last && *last != 0)
            continue;
        if (plain)
            printf("%s\n", text);
        else
            printf("%5u  %s\n", (unsigned)seq, text);
        fflush(stdout);
        if (seq > *last)
            *last = seq;
        shown++;
    }
    return (int)shown;
}

static int read_log(HANDLE h, uint8_t *page, DWORD *err)
{
    DWORD got = 0;

    if (!DeviceIoControl(h, IOCTL_AGXSYS_GET_LOG, NULL, 0, page, AGXSYS_LOG_BYTES, &got, NULL) || got != AGXSYS_LOG_BYTES) {
        *err = GetLastError();
        return 0;
    }
    return 1;
}

/* -x: the extended text log (IOCTL_AGXSYS_GET_XLOG): every driver log line in full, read in chunks until the whole buffer is out; returns 0, or the Win32 error */
static char *g_xbuf; /* SECNEXT -B: when set, print_xlog collects the log here instead of writing it to stdout */
static size_t g_xlen, g_xcap;

static void xlog_out(const void *p, size_t n)
{
    if (g_xbuf == NULL) {
        fwrite(p, 1, n, stdout);
        return;
    }
    if (g_xlen + n + 1 > g_xcap) {
        size_t nc = (g_xcap + n + 1) * 2;
        char *nb = (char *)realloc(g_xbuf, nc);

        if (nb == NULL)
            return;
        g_xbuf = nb;
        g_xcap = nc;
    }
    memcpy(g_xbuf + g_xlen, p, n);
    g_xlen += n;
    g_xbuf[g_xlen] = 0;
}

static DWORD print_xlog(HANDLE h)
{
    static unsigned char buf[0x10000];
    struct agxsys_xlog_in in;
    struct agxsys_xlog_out *o = (struct agxsys_xlog_out *)buf;
    ULONG off = 0;

    for (;;) {
        DWORD got = 0;

        in.offset = off;
        memcpy(buf, &in, sizeof in);
        if (!DeviceIoControl(h, IOCTL_AGXSYS_GET_XLOG, buf, sizeof in, buf, sizeof buf, &got, NULL))
            return GetLastError();
        if (got < sizeof *o)
            return ERROR_BAD_LENGTH;
        xlog_out(buf + sizeof *o, o->got);
        off += o->got;
        if (o->got == 0 || off >= o->used) {
            if (o->dropped)
                fprintf(stderr, "agxlog: the extended log was full: %lu lines dropped\n", (unsigned long)o->dropped);
            return 0;
        }
    }
}

/* -B (SECNEXT, read only): trigger the bank-1 leaf dump (knob Bank1Dump = 1: the driver prints `bank1:` lines into its log under the job mutex), then print the lines of that dump (the last
 * `bank1: begin` .. `bank1: end` of -x). Exit 3 / 6 as -k, 7 when no dump is in the log. */
static int do_knob(HANDLE h, const char *spec);

static int do_bank1(HANDLE h)
{
    char *p, *begin = NULL, *s;
    DWORD err;
    int rc = do_knob(h, "Bank1Dump=1");

    if (rc != 0)
        return rc;
    g_xcap = 1u << 20;
    g_xbuf = (char *)malloc(g_xcap);
    if (g_xbuf == NULL)
        return 3;
    g_xbuf[0] = 0;
    err = print_xlog(h);
    if (err != 0) {
        fprintf(stderr, "agxlog: GET_XLOG failed, Win32 error %lu\n", (unsigned long)err);
        return 3;
    }
    for (p = g_xbuf; (p = strstr(p, "bank1: begin")) != NULL; p++)
        begin = p;
    if (begin == NULL) {
        fprintf(stderr, "agxlog: no bank1 dump in the log (the extended log may be full)\n");
        return 7;
    }
    while (begin > g_xbuf && begin[-1] != '\n')
        begin--;
    for (s = begin; *s != 0;) {
        char *e = strchr(s, '\n');

        if (e != NULL)
            *e = 0;
        if (strstr(s, "bank1:") != NULL)
            printf("%s\n", s);
        if (e == NULL)
            break;
        s = e + 1;
    }
    fflush(stdout);
    return 0;
}

/* -g: the firmware-side GPU state (IOCTL_AGXSYS_GET_GPUSTATE): which 0 = now, 1 (--hang) = the report the driver took at the last hang before the reset. Returns 0, or the Win32 error */
static DWORD print_gpustate(HANDLE h, ULONG which)
{
    static unsigned char buf[AGXSYS_GPUSTATE_BYTES];
    struct agxsys_gpustate_in in;
    struct agxsys_gpustate_out *o = (struct agxsys_gpustate_out *)buf;
    DWORD got = 0;

    in.which = which;
    memcpy(buf, &in, sizeof in);
    if (!DeviceIoControl(h, IOCTL_AGXSYS_GET_GPUSTATE, buf, sizeof in, buf, sizeof buf, &got, NULL))
        return GetLastError();
    if (got < sizeof *o || o->got > got - sizeof *o)
        return ERROR_BAD_LENGTH;
    fprintf(stderr, "agxlog: gpu state (%s", which == 0 ? "now" : which == 1 ? "saved at the last hang, before the reset" : "hang report #");
    if (which >= AGXSYS_GPUSTATE_HANG_NO)
        fprintf(stderr, "%lu, saved before its reset", (unsigned long)(which - AGXSYS_GPUSTATE_HANG_NO));
    fprintf(stderr, "), %lu bytes; hang reports taken by this driver instance: %lu (fence %lu)\n", (unsigned long)o->got,
            (unsigned long)o->hang_n, (unsigned long)o->hang_fence);
    fwrite(buf + sizeof *o, 1, o->got, stdout);
    return 0;
}

/* ---- -c: the crumb ring ---------------------------------------------------------------------------------------------------------------------- */
static unsigned char g_cbuf[0x20000];
static unsigned char g_file[AGX_PCR_BYTES + 16];

/* from the control device: 0 = done (lines printed), else the Win32 error of the first failure */
static DWORD crumbs_from_device(HANDLE h, uint32_t from, uint32_t *nlines_hint)
{
    struct agxsys_crumb_out *o = (struct agxsys_crumb_out *)g_cbuf;
    struct agxsys_crumb_in in;
    int first = 1;

    for (;;) {
        DWORD got = 0;

        in.from_seq = from;
        memcpy(g_cbuf, &in, sizeof in);
        if (!DeviceIoControl(h, IOCTL_AGXSYS_GET_CRUMBS, g_cbuf, sizeof in, g_cbuf, sizeof g_cbuf, &got, NULL))
            return GetLastError();
        if (got < sizeof *o)
            return ERROR_BAD_LENGTH;
        fwrite(g_cbuf + sizeof *o, 1, o->got, stdout);
        fflush(stdout);
        if (first) {
            fprintf(stderr, "agxlog: crumb ring from the control device: instance %lu, seq %lu..%lu (%lu slots)\n", (unsigned long)o->inst, (unsigned long)o->oldest_seq, (unsigned long)o->next_seq, (unsigned long)o->nslots);
            first = 0;
        }
        *nlines_hint = o->next_seq;
        if (o->got == 0 || o->next_from >= o->next_seq)
            return 0;
        from = o->next_from;
    }
}

/* from the file the driver left: 0 = printed, else a Win32 error */
static DWORD crumbs_from_file(uint32_t from)
{
    char path[MAX_PATH + 40];
    HANDLE f;
    DWORD got = 0, n;
    uint32_t next;
    static char text[0x10000];

    n = GetWindowsDirectoryA(path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH)
        return GetLastError();
    if (strcat_s(path, sizeof path, "\\Temp\\agxkmd-crumbs.bin") != 0)
        return ERROR_BUFFER_OVERFLOW;
    f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE)
        return GetLastError();
    if (!ReadFile(f, g_file, AGX_PCR_BYTES, &got, NULL))
        n = GetLastError();
    else
        n = 0;
    CloseHandle(f);
    if (n != 0)
        return n;
    if (got != AGX_PCR_BYTES || !agx_pcr_valid(g_file, AGX_PCR_BYTES))
        return ERROR_BAD_FORMAT;
    fprintf(stderr, "agxlog: crumb ring from %s: instance %lu, seq %lu..%lu (the state at the driver's last flush)\n", path, (unsigned long)agx_pcr_inst(g_file), (unsigned long)agx_pcr_oldest_seq(g_file, AGX_PCR_BYTES),
            (unsigned long)agx_pcr_next_seq(g_file));
    for (;;) {
        size_t k = agx_pcr_format(g_file, AGX_PCR_BYTES, from, text, sizeof text, &next);

        fwrite(text, 1, k, stdout);
        fflush(stdout);
        if (k == 0 || next >= agx_pcr_next_seq(g_file))
            return 0;
        from = next;
    }
}

static int do_crumbs(long after)
{
    uint32_t from = after < 0 ? 0 : (uint32_t)after + 1, hint = 0;
    DWORD err = 0, ferr;
    HANDLE h = CreateFileW(L"\\\\.\\AgxKmdCtl", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);

    if (h != INVALID_HANDLE_VALUE) {
        err = crumbs_from_device(h, from, &hint);
        CloseHandle(h);
        if (err == 0)
            return 0;
        fprintf(stderr, "agxlog: control device refused GET_CRUMBS (Win32 error %lu), trying the file\n", (unsigned long)err);
    } else {
        err = GetLastError();
        fprintf(stderr, "agxlog: no control device \\\\.\\AgxKmdCtl (error %lu: driver not loaded?), trying the file\n", (unsigned long)err);
    }
    ferr = crumbs_from_file(from);
    if (ferr == 0)
        return 0;
    fprintf(stderr, "agxlog: no crumb ring: the file \\SystemRoot\\Temp\\agxkmd-crumbs.bin is not usable either (Win32 error %lu)\n", (unsigned long)ferr);
    return 2;
}

/* ---- -s: state -------------------------------------------------------------------------------------------------------------------------------- */
static void reg_str(const char *key, const char *name)
{
    char v[256];
    DWORD sz = sizeof v;

    if (RegGetValueA(HKEY_LOCAL_MACHINE, key, name, RRF_RT_REG_SZ, NULL, v, &sz) == ERROR_SUCCESS)
        printf("  %-14s %s\n", name, v);
    else
        printf("  %-14s (not set)\n", name);
}

static void reg_dw(const char *key, const char *name)
{
    DWORD v = 0, sz = sizeof v;

    if (RegGetValueA(HKEY_LOCAL_MACHINE, key, name, RRF_RT_REG_DWORD, NULL, &v, &sz) == ERROR_SUCCESS)
        printf(" %s=%lu", name, (unsigned long)v);
    else
        printf(" %s=-", name);
}

static int do_state(void)
{
    static const char *svc = "SYSTEM\\CurrentControlSet\\Services\\agxkmd";
    static const char *prm = "SYSTEM\\CurrentControlSet\\Services\\agxkmd\\Parameters";
    static const char *dws[] = {"MemModel", "GpuMmuDdis", "StartMode", "ComputeOnly", "HybridDiscrete", "QaiMode", "PagingMode", "MmioMode", "PtUpdateMode", "TlbiMode", "TlbInvAll", "CtlDevice", "HookMode", "WdPoll", "DdiVersion", "RenderJob"};
    static char ids[8192];
    SC_HANDLE scm;
    HANDLE h = CreateFileW(L"\\\\.\\AgxKmdCtl", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    unsigned k;

    scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_CONNECT);
    if (scm != NULL) {
        SC_HANDLE s = OpenServiceA(scm, "agxkmd", SERVICE_QUERY_STATUS);
        SERVICE_STATUS st;

        if (s != NULL && QueryServiceStatus(s, &st)) {
            printf("service agxkmd: %s (state %lu)  => the driver image is %s\n", st.dwCurrentState == SERVICE_RUNNING ? "RUNNING" : st.dwCurrentState == SERVICE_STOPPED ? "STOPPED" : "other",
                   (unsigned long)st.dwCurrentState, st.dwCurrentState == SERVICE_STOPPED ? "NOT loaded" : "loaded");
        } else {
            printf("service agxkmd: not queryable (error %lu)\n", (unsigned long)GetLastError());
        }
        if (s != NULL)
            CloseServiceHandle(s);
        CloseServiceHandle(scm);
    }
    if (CM_Get_Device_ID_ListA("agxkmd", ids, sizeof ids, CM_GETIDLIST_FILTER_SERVICE) == CR_SUCCESS && ids[0] != 0) {
        const char *p;

        for (p = ids; *p != 0; p += strlen(p) + 1) {
            DEVINST di;
            ULONG status = 0, problem = 0;

            if (CM_Locate_DevNodeA(&di, (DEVINSTID_A)p, CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS && CM_Get_DevNode_Status(&status, &problem, di, 0) == CR_SUCCESS)
                printf("devnode %s: status 0x%lx problem %lu%s%s\n", p, (unsigned long)status, (unsigned long)problem, problem == 43 ? " (CM_PROB_FAILED_POST_START = Code 43)" : problem == 0 ? " (started)" : "", (status & DN_STARTED) ? "" : " [not started]");
            else
                printf("devnode %s: status not readable\n", p);
        }
    } else {
        printf("devnode: none bound to the service agxkmd\n");
    }
    if (h != INVALID_HANDLE_VALUE) {
        struct agxsys_state_out o;
        DWORD got = 0;

        memset(&o, 0, sizeof o);
        if (DeviceIoControl(h, IOCTL_AGXSYS_GET_STATE, NULL, 0, &o, sizeof o, &got, NULL) && got >= sizeof o) {
            SYSTEMTIME t;
            FILETIME ft;
            ULONGLONG lt = o.load_time;

            o.build[sizeof o.build - 1] = 0;
            ft.dwLowDateTime = (DWORD)lt;
            ft.dwHighDateTime = (DWORD)(lt >> 32);
            if (lt != 0 && FileTimeToSystemTime(&ft, &t))
                printf("loaded image: %s, loaded %04u-%02u-%02u %02u:%02u:%02u UTC\n", o.build, t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
            else
                printf("loaded image: %s\n", o.build);
            printf("control device: up; adapter %s, log snapshot %s, dispatch hook %s\n", (o.flags & AGXSYS_ST_ADAPTER_BOUND) ? "RUNNING (bound)" : "not bound (stopped / failed / not started)", (o.flags & AGXSYS_ST_SNAP_VALID) ? "valid" : "none",
                   (o.flags & AGXSYS_ST_HOOKED) ? "on" : "off");
            printf("crumb ring: %s, instance %lu, seq %lu..%lu of %lu slots%s; wdpoll %s, dxgkrnl/dxgmms2 line globals %s\n", (o.flags & AGXSYS_ST_RING_ARMED) ? "armed" : "NOT armed", (unsigned long)o.inst, (unsigned long)o.oldest_seq,
                   (unsigned long)o.next_seq, (unsigned long)o.nslots, (o.flags & AGXSYS_ST_RING_FROM_FILE) ? " (adopted from the file at load)" : " (fresh at load)", (o.flags & AGXSYS_ST_WDPOLL) ? "ON" : "off",
                   (o.flags & AGXSYS_ST_WD_MODULES) ? "located" : "NOT located");
            printf("crumb file: %lu flushes this instance, last write bin 0x%08lx txt 0x%08lx (0x103 = none yet), read at load 0x%08lx (0xC0000034 = no file yet); xlog %lu bytes, %lu dropped\n", (unsigned long)o.flushes,
                   (unsigned long)o.bin_status, (unsigned long)o.txt_status, (unsigned long)o.load_status, (unsigned long)o.xlog_used, (unsigned long)o.xlog_dropped);
        } else {
            printf("control device: up but GET_STATE failed (Win32 error %lu): an image from before 005 is loaded\n", (unsigned long)GetLastError());
        }
        CloseHandle(h);
    } else {
        printf("control device \\\\.\\AgxKmdCtl: absent (error %lu): the driver is not loaded; `agxlog -c` reads the file\n", (unsigned long)GetLastError());
    }
    printf("service key:\n");
    reg_str(svc, "LastStep");
    reg_str(svc, "LastStartFail");
    reg_str(svc, "CrumbSlot");
    printf("Parameters:");
    for (k = 0; k < sizeof dws / sizeof dws[0]; k++)
        reg_dw(prm, dws[k]);
    printf("\n");
    return 0;
}

/* -k Name[=V]: one IOCTL_AGXSYS_KNOB; 0 ok, 3 the IOCTL failed, 6 refused */
static int do_knob(HANDLE h, const char *spec)
{
    static const char *const why[] = {"ok", "unknown runtime knob (StartDevice-only parameters are not runtime knobs)", "out of range", "no running adapter", "bad request"};
    struct agxsys_knob_io io;
    const char *eq = strchr(spec, '=');
    size_t n = eq != NULL ? (size_t)(eq - spec) : strlen(spec);
    DWORD got = 0;

    memset(&io, 0, sizeof io);
    io.version = 1;
    if (n == 0 || n >= AGXSYS_KNOB_NAME) {
        fprintf(stderr, "agxlog: -k needs Name or Name=Value (name up to %u characters)\n", AGXSYS_KNOB_NAME - 1);
        return 6;
    }
    memcpy(io.name, spec, n);
    if (eq != NULL) {
        char *end = NULL;

        io.op = 1;
        io.value = strtoul(eq + 1, &end, 0);
        if (end == eq + 1 || *end != 0) {
            fprintf(stderr, "agxlog: -k %s: the value is not a number\n", spec);
            return 6;
        }
    }
    if (!DeviceIoControl(h, IOCTL_AGXSYS_KNOB, &io, sizeof io, &io, sizeof io, &got, NULL) || got < sizeof io) {
        fprintf(stderr, "agxlog: KNOB failed, Win32 error %lu (a driver without IOCTL_AGXSYS_KNOB answers 1 = invalid function)\n", (unsigned long)GetLastError());
        return 3;
    }
    if (io.status != 0) {
        fprintf(stderr, "agxlog: knob %s: %s\n", io.name, io.status < sizeof why / sizeof why[0] ? why[io.status] : "?");
        return 6;
    }
    if (io.op == 1)
        printf("knob %s %lu -> %lu\n", io.name, (unsigned long)io.old, (unsigned long)io.value);
    else
        printf("knob %s = %lu\n", io.name, (unsigned long)io.value);
    fflush(stdout);
    return 0;
}

/* -P FILE: the primary the panel scans out (IOCTL_AGXSYS_GET_SCANOUT): FILE = struct agxsys_scanout_hdr (80 bytes, offset 0, got = total) followed by the raw frame bytes; decode with tools/agxcap/scanout2png.py.
 * The chunks are read from one frame (want_seq = the first chunk's seq); when the frame changed in between the read starts again (3 tries). Returns 0, 3 (IOCTL failed), 7 (no frame: the header says why) */
#define SCAN_CHUNK 0x100000u
#define SCAN_TRIES 3
static const char *scan_status(ULONG s)
{
    switch (s) {
    case AGXSYS_SCANOUT_OK: return "ok";
    case AGXSYS_SCANOUT_NO_FRAME: return "no frame is shown (2B live, nothing on the panel from DWM yet, or the panel left to the boot framebuffer)";
    case AGXSYS_SCANOUT_OFF: return "2B is off (not DisplayMode 3, or it ended): the panel shows the POST buffer, use fbshot";
    case AGXSYS_SCANOUT_GONE: return "the shown frame is not readable (no description / outside segment 1 / unsupported format)";
    case AGXSYS_SCANOUT_CHANGED: return "the frame changed while it was read";
    default: return "unknown status";
    }
}

static int do_scanout(HANDLE h, const char *path)
{
    unsigned char *buf, *frame = NULL;
    struct agxsys_scanout_hdr first, *o;
    struct agxsys_scanout_in in;
    int tries;
    HANDLE f;
    DWORD wr1 = 0, wr2 = 0;

    buf = (unsigned char *)malloc(sizeof *o + SCAN_CHUNK);
    if (buf == NULL)
        return 3;
    o = (struct agxsys_scanout_hdr *)buf;
    for (tries = 0; tries < SCAN_TRIES; tries++) {
        ULONG off = 0;
        int again = 0;

        free(frame);
        frame = NULL;
        memset(&first, 0, sizeof first);
        in.offset = 0;
        in.want_seq = 0;
        for (;;) {
            DWORD got = 0;

            if (!DeviceIoControl(h, IOCTL_AGXSYS_GET_SCANOUT, &in, sizeof in, buf, (DWORD)(sizeof *o + SCAN_CHUNK), &got, NULL)) {
                fprintf(stderr, "agxlog: GET_SCANOUT failed, Win32 error %lu (a driver without IOCTL_AGXSYS_GET_SCANOUT answers 1 = invalid function)\n", (unsigned long)GetLastError());
                free(frame);
                free(buf);
                return 3;
            }
            if (got < sizeof *o || o->magic != AGXSYS_SCANOUT_MAGIC || o->version != 1 || got != sizeof *o + o->got) {
                fprintf(stderr, "agxlog: GET_SCANOUT: bad answer (%lu bytes)\n", (unsigned long)got);
                free(frame);
                free(buf);
                return 3;
            }
            if (o->status == AGXSYS_SCANOUT_CHANGED) {
                again = 1;
                break;
            }
            if (o->status != AGXSYS_SCANOUT_OK) {
                fprintf(stderr, "agxlog: no scan-out frame: %s\n", scan_status(o->status));
                free(frame);
                free(buf);
                return 7;
            }
            if (off == 0) {
                first = *o;
                frame = (unsigned char *)malloc(first.total);
                if (frame == NULL || first.total == 0) {
                    fprintf(stderr, "agxlog: GET_SCANOUT: frame of %lu bytes\n", (unsigned long)first.total);
                    free(frame);
                    free(buf);
                    return 3;
                }
                in.want_seq = first.seq;
            }
            if (o->offset != off || o->total != first.total || off + o->got > first.total) {
                again = 1;
                break;
            }
            memcpy(frame + off, buf + sizeof *o, o->got);
            off += o->got;
            if (off >= first.total)
                break;
            if (o->got == 0) { /* the frame cannot be read further */
                fprintf(stderr, "agxlog: GET_SCANOUT: no bytes at offset %lu of %lu\n", (unsigned long)off, (unsigned long)first.total);
                free(frame);
                free(buf);
                return 3;
            }
            in.offset = off;
        }
        if (!again)
            break;
    }
    free(buf);
    if (frame == NULL || tries == SCAN_TRIES) {
        fprintf(stderr, "agxlog: the scan-out frame kept changing (%d tries)\n", SCAN_TRIES);
        free(frame);
        return 7;
    }
    first.offset = 0;
    first.got = first.total;
    f = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE || !WriteFile(f, &first, sizeof first, &wr1, NULL) || wr1 != sizeof first || !WriteFile(f, frame, first.total, &wr2, NULL) || wr2 != first.total) {
        fprintf(stderr, "agxlog: cannot write %s, Win32 error %lu\n", path, (unsigned long)GetLastError());
        if (f != INVALID_HANDLE_VALUE)
            CloseHandle(f);
        free(frame);
        return 3;
    }
    CloseHandle(f);
    printf("scanout: %lux%lu %s %s seq %lu pid %llu addr 0x%llx route %s, %lu bytes -> %s\n", (unsigned long)first.width, (unsigned long)first.height, first.layout ? "compressed" : "linear",
           first.format ? "RGBA8" : "BGRA8", (unsigned long)first.seq, (unsigned long long)first.pid, (unsigned long long)first.addr, first.route ? "boot (2A copy)" : "slot (EL2 SHOW)",
           (unsigned long)first.total, path);
    fflush(stdout);
    free(frame);
    return 0;
}

/* -S FILE: the SECS6 snapshot file (IOCTL_AGXSYS_GET_SNAP): chunks of one virtual file, taken while the jobs completed so far (hdr.seq) stays the same; when a job ran in between the read starts again (5 tries).
 * Returns 0, 3 (IOCTL failed / gate busy), 7 (the pool structures are not mapped) */
#define SNAP_CHUNK 0x40000u
#define SNAP_TRIES 5
static int do_snap(HANDLE h, const char *path)
{
    unsigned char *buf, *file = NULL;
    struct agxsys_snap_out *o;
    struct agxsys_snap_in in;
    ULONG total = 0, want = 0;
    int tries;
    HANDLE f;
    DWORD wr = 0;

    buf = (unsigned char *)malloc(sizeof *o + SNAP_CHUNK);
    if (buf == NULL)
        return 3;
    o = (struct agxsys_snap_out *)buf;
    for (tries = 0; tries < SNAP_TRIES; tries++) {
        ULONG off = 0;
        int again = 0;

        free(file);
        file = NULL;
        in.offset = 0;
        in.want_seq = 0;
        for (;;) {
            DWORD got = 0;

            if (!DeviceIoControl(h, IOCTL_AGXSYS_GET_SNAP, &in, sizeof in, buf, (DWORD)(sizeof *o + SNAP_CHUNK), &got, NULL)) {
                fprintf(stderr, "agxlog: GET_SNAP failed, Win32 error %lu (a driver without IOCTL_AGXSYS_GET_SNAP answers 1 = invalid function)\n", (unsigned long)GetLastError());
                free(file);
                free(buf);
                return 3;
            }
            if (got < sizeof *o || o->magic != AGXSYS_SNAP_MAGIC || o->version != 1 || got != sizeof *o + o->got) {
                fprintf(stderr, "agxlog: GET_SNAP: bad answer (%lu bytes)\n", (unsigned long)got);
                free(file);
                free(buf);
                return 3;
            }
            if (o->status == AGXSYS_SNAP_CHANGED) {
                again = 1;
                break;
            }
            if (o->status == AGXSYS_SNAP_BUSY) {
                fprintf(stderr, "agxlog: GET_SNAP: the submit gate stayed taken for 3 s\n");
                free(file);
                free(buf);
                return 3;
            }
            if (o->status != AGXSYS_SNAP_OK) {
                fprintf(stderr, "agxlog: no snapshot: the UMA pool structures are not mapped\n");
                free(file);
                free(buf);
                return 7;
            }
            if (off == 0) {
                total = o->total;
                want = o->seq;
                file = (unsigned char *)malloc(total != 0 ? total : 1);
                if (file == NULL || total == 0) {
                    fprintf(stderr, "agxlog: GET_SNAP: file of %lu bytes\n", (unsigned long)total);
                    free(file);
                    free(buf);
                    return 3;
                }
                in.want_seq = want;
            }
            if (o->offset != off || o->total != total || o->seq != want || off + o->got > total) {
                again = 1;
                break;
            }
            memcpy(file + off, buf + sizeof *o, o->got);
            off += o->got;
            if (off >= total)
                break;
            if (o->got == 0) {
                fprintf(stderr, "agxlog: GET_SNAP: no bytes at offset %lu of %lu\n", (unsigned long)off, (unsigned long)total);
                free(file);
                free(buf);
                return 3;
            }
            in.offset = off;
        }
        if (!again)
            break;
    }
    free(buf);
    if (file == NULL || tries == SNAP_TRIES) {
        fprintf(stderr, "agxlog: the snapshot kept changing: jobs ran during all %d tries (pause the other submitters)\n", SNAP_TRIES);
        free(file);
        return 3;
    }
    f = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE || !WriteFile(f, file, total, &wr, NULL) || wr != total) {
        fprintf(stderr, "agxlog: cannot write %s, Win32 error %lu\n", path, (unsigned long)GetLastError());
        if (f != INVALID_HANDLE_VALUE)
            CloseHandle(f);
        free(file);
        return 3;
    }
    CloseHandle(f);
    printf("snap: %lu bytes seq %lu -> %s\n", (unsigned long)total, (unsigned long)want, path);
    fflush(stdout);
    free(file);
    return 0;
}

int main(int argc, char **argv)
{
    int follow = 0, rerun = 0, all = 0, plain = 0, xlog = 0, crumbs = 0, state = 0, gpu = 0, hang = 0, i, rc = 0, nknob = 0, bank1 = 0;
    const char *knob[16];
    const char *scanout = NULL, *snap = NULL;
    unsigned long hang_no = 0;
    long after = -1;
    static uint8_t page[AGXSYS_LOG_BYTES];
    uint32_t last = 0;
    HANDLE h;
    DWORD err = 0;
    int shown;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-f") == 0)
            follow = 1;
        else if (strcmp(argv[i], "-r") == 0)
            rerun = 1;
        else if (strcmp(argv[i], "-a") == 0)
            all = 1;
        else if (strcmp(argv[i], "-n") == 0)
            plain = 1;
        else if (strcmp(argv[i], "-x") == 0)
            xlog = 1;
        else if (strcmp(argv[i], "-c") == 0)
            crumbs = 1;
        else if (strcmp(argv[i], "-s") == 0)
            state = 1;
        else if (strcmp(argv[i], "-g") == 0)
            gpu = 1;
        else if (strcmp(argv[i], "--hang") == 0) {
            hang = 1;
            if (i + 1 < argc && argv[i + 1][0] >= '0' && argv[i + 1][0] <= '9') /* FWREC2.md Q3: --hang N = hang report #N */
                hang_no = strtoul(argv[++i], NULL, 0);
        }
        else if (strcmp(argv[i], "--after") == 0 && i + 1 < argc)
            after = strtol(argv[++i], NULL, 0);
        else if (strcmp(argv[i], "-P") == 0 && i + 1 < argc)
            scanout = argv[++i];
        else if (strcmp(argv[i], "-S") == 0 && i + 1 < argc)
            snap = argv[++i];
        else if (strcmp(argv[i], "-B") == 0)
            bank1 = 1;
        else if (strcmp(argv[i], "-k") == 0 && i + 1 < argc && nknob < (int)(sizeof knob / sizeof knob[0]))
            knob[nknob++] = argv[++i];
        else {
            fprintf(stderr, "usage: agxlog [-k Name[=V]]... [-f] [-r] [-a] [-n] [-x] [-c [--after N]] [-s] [-g [--hang [N]]] [-P FILE] [-S FILE] [-B]\n  -B print the read-only bank-1 leaf dump (SECNEXT, F8 P1): per firmware buffer its leaf, permission index and the 2^42 form, plus the histogram of every bank-1 leaf (sets the knob Bank1Dump, reads the lines back from the log)\n  -S FILE write the SECS6 snapshot of the UMA pool structures (read only, taken under the submit gate; read by tools/secsnap/psnap.py)\n  -P FILE write the primary the panel scans out (DisplayMode 3): the 80-byte header + the raw frame; decode with tools/agxcap/scanout2png.py; exit 7 = no frame (the message says why)\n  -g print the firmware-side GPU state now (crash log of each firmware, last event-ring entries of both roles, recovery words, ASC / MMU fault words, per-queue state); with --hang the report the driver took at the last GPU hang before the reset, with --hang N hang report #N (1 = the first; the driver keeps #1 and the newest 3)\n  -k Name[=V] read or set a runtime knob of the running adapter (no restart, registry unchanged), then exit; e.g. -k UmaReserveFixed=0x200\n  -c print the persistent crumb ring (control device, else the file the driver wrote); --after N only seq > N\n  -s print the state: loaded image build, service, devnode problem code, ring, registry\n  -x print the extended text log (every driver line in full, the paging-buffer log of a memory-model run) and exit\n  (no option) print the log once; -f follow; -r run the first-light jobs again and print the verdict; -a all records; -n no sequence numbers\n");
            return 1;
        }
    }
    SetConsoleCtrlHandler(on_ctrl, TRUE);
    if (state)
        return do_state();
    if (crumbs)
        return do_crumbs(after);
    h = open_device(&err);
    if (h == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "agxlog: neither \\\\.\\AgxKmdCtl (agxkmd) nor an agxsys device interface is present (driver not started?) error %lu\n", (unsigned long)err);
        return 2;
    }
    if (scanout != NULL) {
        rc = do_scanout(h, scanout);
        CloseHandle(h);
        return rc;
    }
    if (bank1) {
        rc = do_bank1(h);
        CloseHandle(h);
        return rc;
    }
    if (snap != NULL) {
        rc = do_snap(h, snap);
        CloseHandle(h);
        return rc;
    }
    if (nknob != 0) {
        for (i = 0; i < nknob && rc == 0; i++)
            rc = do_knob(h, knob[i]);
        CloseHandle(h);
        return rc;
    }
    if (gpu) {
        err = print_gpustate(h, !hang ? 0 : hang_no != 0 ? AGXSYS_GPUSTATE_HANG_NO + (ULONG)hang_no : 1);
        CloseHandle(h);
        if (err != 0) {
            fprintf(stderr, "agxlog: GET_GPUSTATE failed, Win32 error %lu%s\n", (unsigned long)err, hang ? " (with --hang: no hang report was taken in this driver instance)" : "");
            return 3;
        }
        return 0;
    }
    if (xlog) {
        err = print_xlog(h);
        CloseHandle(h);
        if (err != 0) {
            fprintf(stderr, "agxlog: GET_XLOG failed, Win32 error %lu\n", (unsigned long)err);
            return 3;
        }
        return 0;
    }
    if (rerun) {
        struct agxsys_rerun_out out;
        DWORD got = 0;
        uint32_t before = 0;

        /* remember where the log was, so only the new lines are printed unless -a */
        if (read_log(h, page, &err)) {
            uint32_t count;
            memcpy(&count, page + 16, 4);
            if (count != 0 && count <= AGX_LOGBUF_MAX)
                memcpy(&before, page + AGX_LOGBUF_DATA_OFF + (size_t)(count - 1) * AGX_LOGBUF_REC, 4);
        }
        memset(&out, 0, sizeof out);
        if (!DeviceIoControl(h, IOCTL_AGXSYS_RERUN_FIRST_LIGHT, NULL, 0, &out, sizeof out, &got, NULL)) {
            err = GetLastError();
            fprintf(stderr, "agxlog: rerun refused or failed, Win32 error %lu%s\n", (unsigned long)err,
                    err == ERROR_BUSY ? " (a job is in flight or the device is stopping)" : err == ERROR_NOT_READY ? " (device not ready)" : "");
            rc = 3;
        } else {
            printf("agxlog: rerun %lu done in %lu ms: compute %s, render %s\n", (unsigned long)out.run, (unsigned long)out.elapsed_ms, (out.flags & AGXSYS_RERUN_COMPUTE_PASS) ? "PASS" : "FAIL",
                   !(out.flags & AGXSYS_RERUN_RENDER_RAN) ? "not requested" : (out.flags & AGXSYS_RERUN_RENDER_PASS) ? "PASS" : "NO PASS");
            fflush(stdout);
            if (!(out.flags & AGXSYS_RERUN_COMPUTE_PASS) || ((out.flags & AGXSYS_RERUN_RENDER_RAN) && !(out.flags & AGXSYS_RERUN_RENDER_PASS)))
                rc = 5;
        }
        if (!all)
            last = before;
    }
    if (!read_log(h, page, &err)) {
        fprintf(stderr, "agxlog: GET_LOG failed, Win32 error %lu%s\n", (unsigned long)err, err == ERROR_NOT_READY ? " (the log mirror is not armed: device stopped or detached)" : "");
        CloseHandle(h);
        return 3;
    }
    shown = print_page(page, &last, all || !rerun, plain);
    if (shown < 0) {
        fprintf(stderr, "agxlog: the page is not a valid P-LOG (bad magic or count)\n");
        CloseHandle(h);
        return 4;
    }
    while (follow && !g_stop) {
        Sleep(250); /* a polling reader by nature: the driver has no event to wait on */
        if (h == INVALID_HANDLE_VALUE) {
            h = open_device(&err);
            if (h == INVALID_HANDLE_VALUE)
                continue;
            fprintf(stderr, "agxlog: device is back\n");
        }
        if (!read_log(h, page, &err)) {
            if (err != ERROR_NOT_READY) {
                fprintf(stderr, "agxlog: device gone (error %lu), waiting for it to come back\n", (unsigned long)err);
                CloseHandle(h);
                h = INVALID_HANDLE_VALUE;
            }
            continue;
        }
        if (print_page(page, &last, 0, plain) < 0)
            fprintf(stderr, "agxlog: the page is not a valid P-LOG\n");
    }
    if (h != INVALID_HANDLE_VALUE)
        CloseHandle(h);
    return rc;
}
