// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_devlane.h - the dev lane's forward decision (DEVLANE.md): portable, no Windows types, so the host test (tests/agxumd_host/test_devlane.c) runs the exact code the DLL runs.
 * Used only when the DLL is built with AGX_UMD_DEVLANE (the test-box packages); the release build does not include it.
 * A process may be handed to a dev UMD build only when ALL hold: the admin-only HKLM value DevUmdPath names an absolute path, the process carries the opt-in (env AGXUMD_DEVUMD_RUN equals the admin-only HKLM value DevUmdRun, the run id), UmdAllowExe exists and lists the exe (an absent list means
 * "every process" for the adapter gate, but never opens the lane), the exe is not on the deny list (dwm and the other system processes, even when UmdAllowExe lists it), the process is not in
 * session 0 (services), and this DLL is not itself a forwarded dev DLL. */
#ifndef AGXUMD_DEVLANE_H
#define AGXUMD_DEVLANE_H

#include <stddef.h>
#include <string.h>

typedef enum {
    AGX_DEVLANE_FORWARD = 0,
    AGX_DEVLANE_NO_VALUE,       /* DevUmdPath absent or empty: the lane is off, nothing is logged */
    AGX_DEVLANE_BAD_PATH,       /* not an absolute path (drive letter or UNC) */
    AGX_DEVLANE_NO_ALLOWLIST,   /* UmdAllowExe absent: "every process" never opens the lane */
    AGX_DEVLANE_NOT_LISTED,     /* the exe is not in UmdAllowExe */
    AGX_DEVLANE_DENIED_EXE,     /* dwm and other system processes */
    AGX_DEVLANE_NO_OPTIN,       /* no per-process opt-in: env AGXUMD_DEVUMD_RUN absent, HKLM DevUmdRun absent, or they differ (silent: other processes stay untouched) */
    AGX_DEVLANE_SESSION0,       /* session 0 (services), or the session is unknown */
    AGX_DEVLANE_TWICE           /* this module is the dev DLL, or a forward is already under way in this process */
} agx_devlane_verdict;

typedef struct {
    const char *dev_path;       /* HKLM DevUmdPath, NULL when absent */
    const char *allow_multisz;  /* HKLM UmdAllowExe (double-NUL list), NULL when absent */
    const char *exe_name;       /* the process image name without directory */
    int session_id;             /* -1 = unknown */
    int is_dev_dll;             /* this module's path equals dev_path */
    const char *run_reg;        /* HKLM DevUmdRun (the run id hwtry wrote), NULL when absent */
    const char *run_env;        /* the process environment AGXUMD_DEVUMD_RUN, NULL when absent */
    int forward_marker;         /* the process environment marker set by an earlier forward */
} agx_devlane_in;

/* DEVLANEFIX: the forward marker's lifecycle.  Set while the forwarded call is under way (it stops a re-entry), cleared when the call returns (so the next OpenAdapter of the process forwards too). */
static inline int agx_devlane_marker_during_call(void) { return 1; }
static inline int agx_devlane_marker_after_call(void) { return 0; }

static inline char agx_devlane_lc(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c; }

/* ASCII case-insensitive compare of the first n chars of a and b (n = strlen of the pattern); 1 = equal */
static inline int agx_devlane_ieq(const char *a, const char *b, size_t n)
{
    size_t i;

    for (i = 0; i < n; i++) {
        if (agx_devlane_lc(a[i]) != agx_devlane_lc(b[i]) || a[i] == 0)
            return 0;
    }
    return 1;
}

static inline size_t agx_devlane_len(const char *s) { size_t n = 0; while (s[n]) n++; return n; }

/* the list syntax of UmdAllowExe: "name.exe" or "prefix*" */
static inline int agx_devlane_listed(const char *name, const char *multisz)
{
    const char *e;

    for (e = multisz; *e; e += agx_devlane_len(e) + 1) {
        const size_t len = agx_devlane_len(e);

        if (e[len - 1] == '*') {
            if (agx_devlane_ieq(name, e, len - 1))
                return 1;
        } else if (agx_devlane_len(name) == len && agx_devlane_ieq(name, e, len)) {
            return 1;
        }
    }
    return 0;
}

static inline int agx_devlane_denied(const char *name)
{
    static const char *const deny[] = { "csrss.exe", "winlogon.exe", "wininit.exe", "services.exe", "svchost.exe", "lsass.exe", "smss.exe", "fontdrvhost.exe", "logonui.exe",
                                        "explorer.exe", "sihost.exe", "taskhostw.exe", "searchhost.exe", "startmenuexperiencehost.exe", "shellexperiencehost.exe", "textinputhost.exe" };
    size_t i;

    if (agx_devlane_ieq(name, "dwm", 3))      /* dwm.exe and anything named dwm* */
        return 1;
    for (i = 0; i < sizeof deny / sizeof deny[0]; i++) {
        if (agx_devlane_len(name) == agx_devlane_len(deny[i]) && agx_devlane_ieq(name, deny[i], agx_devlane_len(deny[i])))
            return 1;
    }
    return 0;
}

static inline int agx_devlane_abs_path(const char *p)
{
    const unsigned char c = (unsigned char)p[0];

    if (((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) && p[1] == ':' && (p[2] == '\\' || p[2] == '/'))
        return p[3] != 0;
    return p[0] == '\\' && p[1] == '\\' && p[2] != 0;
}

static inline agx_devlane_verdict agx_devlane_decide(const agx_devlane_in *in)
{
    if (!in->dev_path || !in->dev_path[0])
        return AGX_DEVLANE_NO_VALUE;
    if (in->is_dev_dll || in->forward_marker)
        return AGX_DEVLANE_TWICE;
    if (!agx_devlane_abs_path(in->dev_path))
        return AGX_DEVLANE_BAD_PATH;
    if (!in->exe_name || !in->exe_name[0] || agx_devlane_denied(in->exe_name))
        return AGX_DEVLANE_DENIED_EXE;
    if (in->session_id <= 0)
        return AGX_DEVLANE_SESSION0;
    if (!in->run_reg || !in->run_reg[0] || !in->run_env || strcmp(in->run_reg, in->run_env) != 0)
        return AGX_DEVLANE_NO_OPTIN;
    if (!in->allow_multisz)
        return AGX_DEVLANE_NO_ALLOWLIST;
    if (!agx_devlane_listed(in->exe_name, in->allow_multisz))
        return AGX_DEVLANE_NOT_LISTED;
    return AGX_DEVLANE_FORWARD;
}

static inline const char *agx_devlane_why(agx_devlane_verdict v)
{
    switch (v) {
    case AGX_DEVLANE_FORWARD: return "forward";
    case AGX_DEVLANE_NO_VALUE: return "DevUmdPath absent";
    case AGX_DEVLANE_BAD_PATH: return "DevUmdPath is not an absolute path";
    case AGX_DEVLANE_NO_ALLOWLIST: return "UmdAllowExe absent (an open list never opens the lane)";
    case AGX_DEVLANE_NOT_LISTED: return "exe not in UmdAllowExe";
    case AGX_DEVLANE_DENIED_EXE: return "exe is on the deny list (dwm / system processes)";
    case AGX_DEVLANE_NO_OPTIN: return "no matching AGXUMD_DEVUMD_RUN opt-in";
    case AGX_DEVLANE_SESSION0: return "session 0 or unknown session";
    case AGX_DEVLANE_TWICE: return "already the dev DLL or a forward is under way";
    }
    return "?";
}

#endif
