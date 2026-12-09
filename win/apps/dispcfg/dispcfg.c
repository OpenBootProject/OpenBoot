// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* dispcfg: the machine-side evidence for a second Windows monitor (W3 part B5, WIN-DP-IMPL.md "W3 plan v2"): what the display configuration is, and putting a window on the second display.
 *
 * Usage: dispcfg.exe list [--all]          the paths of QueryDisplayConfig (active ones; --all adds the inactive ones): path index, source id and position / size, target id, refresh,
 *                                         output technology, friendly name, flags; then one summary line
 *        dispcfg.exe activate             every available path active at once (SDC_TOPOLOGY_SUPPLIED)
 *        dispcfg.exe extend               SetDisplayConfig(SDC_TOPOLOGY_EXTEND | SDC_APPLY): the Settings > Display "Extend these displays"
 *        dispcfg.exe movewin <title> <x>  the first visible top-level window whose title contains <title> is moved to x (virtual-screen pixels), y 100; its rectangle and the monitor
 *                                         under it are printed afterwards
 * Exit 0 on success, 1 on a failed call, 2 on bad arguments. Every line starts with "dispcfg:" so a log can be grepped.
 * Runs in the interactive session: over ssh a program is in session 0 and sees no desktop; start it as an interactive scheduled task (schtasks /it) and read its output file.
 * No waiting and no sleeping: every call returns when the OS call returns. */
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <wchar.h>

static const char *tech_name(DISPLAYCONFIG_VIDEO_OUTPUT_TECHNOLOGY t)
{
    switch ((int)t) {
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_HD15: return "HD15";
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_HDMI: return "HDMI";
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DVI: return "DVI";
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_EXTERNAL: return "DisplayPort external";
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_EMBEDDED: return "DisplayPort embedded";
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INTERNAL: return "internal";
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INDIRECT_WIRED: return "indirect wired";
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_OTHER: return "other";
    default: return "unknown";
    }
}

static int cmd_list(int all)
{
    UINT32 np = 0, nm = 0, i, active = 0;
    DISPLAYCONFIG_PATH_INFO *paths;
    DISPLAYCONFIG_MODE_INFO *modes;
    UINT32 flags = all ? QDC_ALL_PATHS : QDC_ONLY_ACTIVE_PATHS;
    LONG rc;

    rc = GetDisplayConfigBufferSizes(flags, &np, &nm);
    if (rc != ERROR_SUCCESS) {
        printf("dispcfg: GetDisplayConfigBufferSizes -> %ld\n", rc);
        return 1;
    }
    paths = (DISPLAYCONFIG_PATH_INFO *)calloc(np ? np : 1u, sizeof *paths);
    modes = (DISPLAYCONFIG_MODE_INFO *)calloc(nm ? nm : 1u, sizeof *modes);
    if (paths == NULL || modes == NULL) {
        printf("dispcfg: out of memory\n");
        free(paths);
        free(modes);
        return 1;
    }
    rc = QueryDisplayConfig(flags, &np, paths, &nm, modes, NULL); /* topologyId only with QDC_DATABASE_CURRENT, else ERROR_INVALID_PARAMETER (87) */
    if (rc != ERROR_SUCCESS) {
        printf("dispcfg: QueryDisplayConfig -> %ld\n", rc);
        free(paths);
        free(modes);
        return 1;
    }
    for (i = 0; i < np; i++) {
        const DISPLAYCONFIG_PATH_INFO *p = &paths[i];
        const BOOL act = (p->flags & DISPLAYCONFIG_PATH_ACTIVE) != 0;
        DISPLAYCONFIG_TARGET_DEVICE_NAME tn;
        char name[128] = "-";
        char src[96] = "no source mode";
        char tgt[64] = "no target mode";

        if (act)
            active++;
        if (p->sourceInfo.modeInfoIdx != DISPLAYCONFIG_PATH_MODE_IDX_INVALID && p->sourceInfo.modeInfoIdx < nm &&
            modes[p->sourceInfo.modeInfoIdx].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE) {
            const DISPLAYCONFIG_SOURCE_MODE *m = &modes[p->sourceInfo.modeInfoIdx].sourceMode;

            _snprintf(src, sizeof src, "at (%ld,%ld) %ux%u fmt %d", (long)m->position.x, (long)m->position.y, (unsigned)m->width, (unsigned)m->height, (int)m->pixelFormat);
        }
        if (p->targetInfo.modeInfoIdx != DISPLAYCONFIG_PATH_MODE_IDX_INVALID && p->targetInfo.modeInfoIdx < nm &&
            modes[p->targetInfo.modeInfoIdx].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_TARGET) {
            const DISPLAYCONFIG_VIDEO_SIGNAL_INFO *v = &modes[p->targetInfo.modeInfoIdx].targetMode.targetVideoSignalInfo;

            _snprintf(tgt, sizeof tgt, "%ux%u %u/%u Hz", (unsigned)v->activeSize.cx, (unsigned)v->activeSize.cy, (unsigned)v->vSyncFreq.Numerator, (unsigned)v->vSyncFreq.Denominator);
        }
        memset(&tn, 0, sizeof tn);
        tn.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
        tn.header.size = sizeof tn;
        tn.header.adapterId = p->targetInfo.adapterId;
        tn.header.id = p->targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&tn.header) == ERROR_SUCCESS && tn.monitorFriendlyDeviceName[0] != 0)
            _snprintf(name, sizeof name, "%ls", tn.monitorFriendlyDeviceName);
        printf("dispcfg: path %u %s adapter %08lx:%08lx source %u %s target %u %s (%s) %s '%s' flags 0x%x targetAvailable %d\n", (unsigned)i, act ? "active" : "inactive",
               (unsigned long)p->sourceInfo.adapterId.HighPart, (unsigned long)p->sourceInfo.adapterId.LowPart, (unsigned)p->sourceInfo.id, src, (unsigned)p->targetInfo.id, tgt,
               tech_name(p->targetInfo.outputTechnology), p->targetInfo.targetAvailable ? "available" : "not available", name, (unsigned)p->flags, (int)p->targetInfo.targetAvailable);
    }
    printf("dispcfg: %u path(s), %u active, %u mode(s)%s\n", (unsigned)np, (unsigned)active, (unsigned)nm, all ? " (all paths)" : "");
    free(paths);
    free(modes);
    return 0;
}

static int cmd_extend(void)
{
    LONG rc = SetDisplayConfig(0, NULL, 0, NULL, SDC_TOPOLOGY_EXTEND | SDC_APPLY);

    printf("dispcfg: SetDisplayConfig(SDC_TOPOLOGY_EXTEND | SDC_APPLY) -> %ld%s\n", rc, rc == ERROR_SUCCESS ? " (ok)" : "");
    return rc == ERROR_SUCCESS ? 0 : 1;
}

/* activate: every path whose target is available becomes active, in one SetDisplayConfig (the topology is supplied, the modes are the system's choice) */
static int cmd_activate(void)
{
    UINT32 np = 0, nm = 0, i, n = 0;
    DISPLAYCONFIG_PATH_INFO *paths, *use;
    DISPLAYCONFIG_MODE_INFO *modes;
    LONG rc;

    rc = GetDisplayConfigBufferSizes(QDC_ALL_PATHS, &np, &nm);
    if (rc != ERROR_SUCCESS) {
        printf("dispcfg: GetDisplayConfigBufferSizes -> %ld\n", rc);
        return 1;
    }
    paths = (DISPLAYCONFIG_PATH_INFO *)calloc(np ? np : 1u, sizeof *paths);
    use = (DISPLAYCONFIG_PATH_INFO *)calloc(np ? np : 1u, sizeof *use);
    modes = (DISPLAYCONFIG_MODE_INFO *)calloc(nm ? nm : 1u, sizeof *modes);
    if (paths == NULL || use == NULL || modes == NULL)
        return 1;
    rc = QueryDisplayConfig(QDC_ALL_PATHS, &np, paths, &nm, modes, NULL);
    if (rc != ERROR_SUCCESS) {
        printf("dispcfg: QueryDisplayConfig -> %ld\n", rc);
        return 1;
    }
    for (i = 0; i < np; i++) {
        if (!paths[i].targetInfo.targetAvailable)
            continue;
        use[n] = paths[i];
        use[n].flags |= DISPLAYCONFIG_PATH_ACTIVE;
        use[n].sourceInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
        use[n].targetInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
        n++;
    }
    rc = SetDisplayConfig(n, use, 0, NULL, SDC_APPLY | SDC_TOPOLOGY_SUPPLIED | SDC_ALLOW_PATH_ORDER_CHANGES);
    printf("dispcfg: SetDisplayConfig(%u paths, SDC_TOPOLOGY_SUPPLIED | SDC_APPLY) -> %ld%s\n", (unsigned)n, rc, rc == ERROR_SUCCESS ? " (ok)" : "");
    free(paths);
    free(use);
    free(modes);
    return rc == ERROR_SUCCESS ? 0 : 1;
}

struct find {
    const wchar_t *title;
    HWND hwnd;
};

static BOOL CALLBACK find_cb(HWND h, LPARAM lp)
{
    struct find *f = (struct find *)lp;
    wchar_t t[256];

    if (!IsWindowVisible(h))
        return TRUE;
    if (GetWindowTextW(h, t, 256) > 0 && wcsstr(t, f->title) != NULL) {
        f->hwnd = h;
        return FALSE;
    }
    return TRUE;
}

static int cmd_movewin(const wchar_t *title, int x)
{
    struct find f = {title, NULL};
    RECT r;
    MONITORINFO mi;
    HMONITOR mon;

    (void)EnumWindows(find_cb, (LPARAM)&f);
    if (f.hwnd == NULL) {
        printf("dispcfg: no visible window with '%ls' in its title\n", title);
        return 1;
    }
    (void)ShowWindow(f.hwnd, SW_SHOWNORMAL); /* a maximised window does not move */
    if (!SetWindowPos(f.hwnd, NULL, x, 100, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE)) {
        printf("dispcfg: SetWindowPos failed: %lu\n", GetLastError());
        return 1;
    }
    if (!GetWindowRect(f.hwnd, &r)) {
        printf("dispcfg: GetWindowRect failed: %lu\n", GetLastError());
        return 1;
    }
    mon = MonitorFromWindow(f.hwnd, MONITOR_DEFAULTTONEAREST);
    memset(&mi, 0, sizeof mi);
    mi.cbSize = sizeof mi;
    if (mon != NULL && GetMonitorInfoW(mon, &mi))
        printf("dispcfg: window '%ls' now at (%ld,%ld)-(%ld,%ld) on monitor (%ld,%ld)-(%ld,%ld)%s\n", title, (long)r.left, (long)r.top, (long)r.right, (long)r.bottom, (long)mi.rcMonitor.left,
               (long)mi.rcMonitor.top, (long)mi.rcMonitor.right, (long)mi.rcMonitor.bottom, (mi.dwFlags & MONITORINFOF_PRIMARY) ? " (primary)" : " (not the primary)");
    else
        printf("dispcfg: window '%ls' now at (%ld,%ld)-(%ld,%ld), monitor unknown\n", title, (long)r.left, (long)r.top, (long)r.right, (long)r.bottom);
    return 0;
}

static int usage(void)
{
    printf("usage: dispcfg list [--all] | extend | activate | movewin <title> <x>\n");
    return 2;
}

int wmain(int argc, wchar_t **argv)
{
    (void)SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2); /* physical pixels */
    if (argc >= 2 && wcscmp(argv[1], L"list") == 0)
        return cmd_list(argc >= 3 && wcscmp(argv[2], L"--all") == 0);
    if (argc == 2 && wcscmp(argv[1], L"extend") == 0)
        return cmd_extend();
    if (argc == 2 && wcscmp(argv[1], L"activate") == 0)
        return cmd_activate();
    if (argc == 4 && wcscmp(argv[1], L"movewin") == 0)
        return cmd_movewin(argv[2], (int)wcstol(argv[3], NULL, 10));
    return usage();
}
