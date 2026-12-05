// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_blob_win.c - loads the two files the generator needs at CreateDevice: the render-pass template (AGXRPL01) and the shader cache (AGXSHC01).
 *
 * AGX UNRESOLVED(blob-source): captured bytes are not shipped in the repository, and no document of ours says where a release would get them.  The path comes from
 *   HKLM\SOFTWARE\OpenBoot\agxumd  REG_SZ "TemplatePath" / "ShaderCachePath"
 * and, when a value is absent, from a file next to the DLL:  agxumd_template.rpl / agxumd_shcache.bin.
 * Built into the one Windows translation unit (agxumd_win_unity.c); needs advapi32 for the registry. */
#include <string.h>
#include <stdlib.h>
#include "agxumd_ddi.h"
#include "agxumd_gg.h"
#include "agxumd_dcache.h"
#include "agxumd_dcache_sec_win.h"

#define AGX_BLOB_MAX (8u << 20)
#define AGX_REG_KEY "SOFTWARE\\OpenBoot\\agxumd"

static int read_file(const char *path, uint8_t **data, size_t *len)
{
    HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    LARGE_INTEGER sz;
    uint8_t *buf;
    DWORD got = 0;

    if (h == INVALID_HANDLE_VALUE)
        return -1;
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || sz.QuadPart > AGX_BLOB_MAX) {
        CloseHandle(h);
        return -1;
    }
    buf = (uint8_t *)malloc((size_t)sz.QuadPart);
    if (!buf || !ReadFile(h, buf, (DWORD)sz.QuadPart, &got, NULL) || got != (DWORD)sz.QuadPart) {
        free(buf);
        CloseHandle(h);
        return -1;
    }
    CloseHandle(h);
    *data = buf;
    *len = (size_t)sz.QuadPart;
    return 0;
}

static int dll_dir(char *out, size_t cap)
{
    HMODULE hm = NULL;
    DWORD n;
    char *slash;

    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)(void *)&read_file, &hm))
        return -1;
    n = GetModuleFileNameA(hm, out, (DWORD)cap);
    if (n == 0 || n >= cap)
        return -1;
    slash = strrchr(out, '\\');
    if (!slash)
        return -1;
    slash[1] = 0;
    return 0;
}

static void load_one(const char *what, const char *reg_value, const char *file_name, uint8_t **data, size_t *len)
{
    char path[MAX_PATH + 64];
    DWORD sz = (DWORD)sizeof path;

    *data = NULL;
    *len = 0;
    if (RegGetValueA(HKEY_LOCAL_MACHINE, AGX_REG_KEY, reg_value, RRF_RT_REG_SZ, NULL, path, &sz) == ERROR_SUCCESS) {
        if (read_file(path, data, len) == 0) {
            agx_log("%s: %s (registry %s), %zu bytes", what, path, reg_value, *len);
            return;
        }
        agx_log("%s: registry value %s names %s, which cannot be read", what, reg_value, path);
        return;
    }
    if (dll_dir(path, sizeof path) == 0 && strlen(path) + strlen(file_name) < sizeof path) {
        strcat_s(path, sizeof path, file_name);
        if (read_file(path, data, len) == 0) {
            agx_log("%s: %s (next to the DLL), %zu bytes", what, path, *len);
            return;
        }
        agx_log("%s: not found: no registry value HKLM\\%s\\%s and no file %s", what, AGX_REG_KEY, reg_value, path);
        return;
    }
    agx_log("%s: not found (no registry value, DLL directory unknown)", what);
}

/* FULLRESET Q5.3: REG_MULTI_SZ UmdAllowExe under AGX_REG_KEY lists the process image names that may open this adapter ("name.exe", or "prefix*"); absent = every process.
 * A refused OpenAdapter returns E_FAIL and the runtime reports the adapter as unusable, so shell apps that pick this render-only adapter fall back to another one or WARP and stop
 * holding render slots during test runs (hazards 9, 42). Returns 1 (and the reason) when this process is not on the list. */
static int agxumd_exe_refused(char *why, size_t cap)
{
    char list[2048], exe[MAX_PATH];
    DWORD sz = (DWORD)sizeof list;
    const char *name, *e;
    DWORD n;

    if (RegGetValueA(HKEY_LOCAL_MACHINE, AGX_REG_KEY, "UmdAllowExe", RRF_RT_REG_MULTI_SZ, NULL, list, &sz) != ERROR_SUCCESS)
        return 0;
    n = GetModuleFileNameA(NULL, exe, (DWORD)sizeof exe);
    if (n == 0 || n >= sizeof exe)
        return 0;
    name = strrchr(exe, '\\') ? strrchr(exe, '\\') + 1 : exe;
    for (e = list; *e && e < list + sizeof list; e += strlen(e) + 1) {
        const size_t len = strlen(e);

        if ((len != 0 && e[len - 1] == '*') ? _strnicmp(name, e, len - 1) == 0 : _stricmp(name, e) == 0)
            return 0;
    }
    _snprintf_s(why, cap, _TRUNCATE, "%s is not in HKLM\\%s\\UmdAllowExe", name, AGX_REG_KEY);
    return 1;
}

#ifdef AGX_UMD_DEVLANE
/* DEVLANE.md (SPEEDUP 3 A): the dev lane.  Only in builds with AGX_UMD_DEVLANE (the test-box packages).  When the admin-only HKLM value DevUmdPath names a dev UMD build and the process passes
 * agx_devlane_decide (allow-listed test exe, not dwm / a system process, not session 0, not already forwarded), the entry point loads that DLL and calls its same-named export; the dev DLL
 * is never unloaded (the adapter's function tables point into it).  Value absent = nothing happens and nothing is logged.  Returns 1 and the dev DLL's HRESULT when forwarded; a named but
 * unloadable dev DLL fails the open (E_FAIL) so a test never silently runs the installed UMD. */
#include "agxumd_devlane.h"

#define AGX_DEVLANE_ENV "AGXUMD_DEVLANE_FWD"

static int agxumd_devlane_forward(const char *entry, void *pArgs, HRESULT *hr)
{
    static HMODULE dev;
    static int logged;
    char path[MAX_PATH], runreg[64], runenv[64], list[2048], exe[MAX_PATH], self[MAX_PATH], full[MAX_PATH], envv[8];
    DWORD sz = (DWORD)sizeof path, lsz = (DWORD)sizeof list, n, sid = 0;
    HMODULE me = NULL;
    agx_devlane_in in;
    agx_devlane_verdict v;
    FARPROC fn;

    if (RegGetValueA(HKEY_LOCAL_MACHINE, AGX_REG_KEY, "DevUmdPath", RRF_RT_REG_SZ, NULL, path, &sz) != ERROR_SUCCESS)
        return 0;
    memset(&in, 0, sizeof in);
    in.dev_path = path;
    n = GetModuleFileNameA(NULL, exe, (DWORD)sizeof exe);
    in.exe_name = (n != 0 && n < sizeof exe) ? (strrchr(exe, '\\') ? strrchr(exe, '\\') + 1 : exe) : NULL;
    in.session_id = ProcessIdToSessionId(GetCurrentProcessId(), &sid) ? (int)sid : -1;
    in.allow_multisz = RegGetValueA(HKEY_LOCAL_MACHINE, AGX_REG_KEY, "UmdAllowExe", RRF_RT_REG_MULTI_SZ, NULL, list, &lsz) == ERROR_SUCCESS ? list : NULL;
    in.run_reg = RegGetValueA(HKEY_LOCAL_MACHINE, AGX_REG_KEY, "DevUmdRun", RRF_RT_REG_SZ, NULL, runreg, &(DWORD){ (DWORD)sizeof runreg }) == ERROR_SUCCESS ? runreg : NULL;
    n = GetEnvironmentVariableA("AGXUMD_DEVUMD_RUN", runenv, (DWORD)sizeof runenv);
    in.run_env = (n > 0 && n < sizeof runenv) ? runenv : NULL;
    in.forward_marker = GetEnvironmentVariableA(AGX_DEVLANE_ENV, envv, (DWORD)sizeof envv) != 0;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)(void *)&agxumd_devlane_forward, &me) &&
        GetModuleFileNameA(me, self, (DWORD)sizeof self) != 0) {
        n = GetFullPathNameA(path, (DWORD)sizeof full, full, NULL);
        in.is_dev_dll = n != 0 && n < sizeof full && _stricmp(full, self) == 0;
    }
    if (in.is_dev_dll && in.forward_marker) /* OCCL: the marker only guards the call that is under way (the installed UMD set it before calling this DLL).  Left set, every later OpenAdapter of the process (the second device
                                             * of d3d11_test.exe: the test's own) and every child process saw "forwarded already" and ran the INSTALLED UMD: P200's dev-lane runs tested the installed UMD for the test body */
        SetEnvironmentVariableA(AGX_DEVLANE_ENV, NULL);
    v = agx_devlane_decide(&in);
    if (v == AGX_DEVLANE_NO_VALUE || v == AGX_DEVLANE_TWICE || v == AGX_DEVLANE_NO_OPTIN)
        return 0;
    if (v != AGX_DEVLANE_FORWARD) {
        if (!logged)
            agx_log("devlane: DevUmdPath %s is set but this process (%s, session %d) does not forward: %s", path, in.exe_name ? in.exe_name : "?", in.session_id, agx_devlane_why(v));
        logged = 1;
        return 0;
    }
    if (!dev) {
        WIN32_FILE_ATTRIBUTE_DATA fa;
        SYSTEMTIME st;

        SetEnvironmentVariableA(AGX_DEVLANE_ENV, "1");
        dev = LoadLibraryExA(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!dev) {
            SetEnvironmentVariableA(AGX_DEVLANE_ENV, NULL);
            agx_log("devlane: LoadLibrary(%s) failed, error %lu: the open fails (no silent fallback to the installed UMD)", path, GetLastError());
            *hr = E_FAIL;
            return 1;
        }
        if (GetFileAttributesExA(path, GetFileExInfoStandard, &fa) && FileTimeToSystemTime(&fa.ftLastWriteTime, &st))
            agx_log("devlane: forwarding %s (%s, session %lu, run %s) to %s, %llu bytes, written %04u-%02u-%02u %02u:%02u:%02uZ", entry, in.exe_name, (unsigned long)sid, runenv, path,
                    ((unsigned long long)fa.nFileSizeHigh << 32) | fa.nFileSizeLow, st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        else
            agx_log("devlane: forwarding %s (%s, session %lu, run %s) to %s (size / stamp unreadable)", entry, in.exe_name, (unsigned long)sid, runenv, path);
    }
    fn = GetProcAddress(dev, entry);
    if (!fn) {
        SetEnvironmentVariableA(AGX_DEVLANE_ENV, NULL);
        agx_log("devlane: %s has no export %s: the open fails", path, entry);
        *hr = E_FAIL;
        return 1;
    }
    /* DEVLANEFIX: the marker guards only the call that is under way (a re-entry from the dev DLL); set it for every forwarded call and clear it when the call returns, so every OpenAdapter of a process is
     * forwarded (d3d11_test.exe opens the adapter twice; the second used to run the installed UMD because the marker stayed set), whether or not the dev DLL clears it itself */
    SetEnvironmentVariableA(AGX_DEVLANE_ENV, agx_devlane_marker_during_call() ? "1" : NULL);
    *hr = ((HRESULT(APIENTRY *)(void *))fn)(pArgs);
    SetEnvironmentVariableA(AGX_DEVLANE_ENV, agx_devlane_marker_after_call() ? "1" : NULL);
    return 1;
}
#endif

/* GLOBALGEN support bits (agxumd_gg.h): REG_QWORD (or REG_DWORD) UmdGG under AGX_REG_KEY (every process, dwm included), then the AGXUMD_GG environment variable of this process
 * (decimal or 0x hex) over it; neither = AGX_GG_DEFAULT. Read at every OpenAdapter (cheap), logged when the mask is not the default. */
static void agxumd_gg_init(void)
{
    uint64_t bits = AGX_GG_DEFAULT;
    uint64_t v = 0;
    DWORD sz = (DWORD)sizeof v, type = 0;
    char env[32];
    DWORD n;

    /* REG_QWORD first; a REG_DWORD value (the old rollback form, e.g. 0xd3d) fills the low half of the zeroed buffer */
    if (RegGetValueA(HKEY_LOCAL_MACHINE, AGX_REG_KEY, "UmdGG", RRF_RT_REG_QWORD | RRF_RT_REG_DWORD, &type, &v, &sz) == ERROR_SUCCESS)
        bits = (type == REG_DWORD) ? (uint64_t)(uint32_t)v : v;
    n = GetEnvironmentVariableA("AGXUMD_GG", env, (DWORD)sizeof env);
    if (n > 0 && n < sizeof env)
        bits = agx_gg_parse(env, bits);
    agx_gg_set(bits);
    if (bits & AGX_GG_LOGREG)
        agx_log_open_registry(); /* LOGREG (DESK3): dwm / explorer log without an environment */
    if (bits != AGX_GG_DEFAULT)
        agx_log("GLOBALGEN support bits 0x%llx (default 0x%llx; HKLM\\%s\\UmdGG REG_QWORD or REG_DWORD, AGXUMD_GG)", (unsigned long long)bits, (unsigned long long)AGX_GG_DEFAULT, AGX_REG_KEY);
}

/* the program packs of generator v1: a manifest of lines "<vs key, 16 hex digits> <ps key, 16 hex digits> <path of the pack>" (the keys are the FNV-1a hashes CreateVertexShader /
 * CreatePixelShader log), '#' starts a comment line; a relative path is taken from the manifest's directory.  AGX UNRESOLVED(pack-lookup): nothing maps an arbitrary pipeline to a pack,
 * the manifest is the hand-registered table the rungs use. */
static int hex16(const char *s, uint64_t *v)
{
    uint64_t r = 0;
    int i;

    for (i = 0; i < 16; i++) {
        char c = s[i];
        uint32_t d;

        if (c >= '0' && c <= '9')
            d = (uint32_t)(c - '0');
        else if (c >= 'a' && c <= 'f')
            d = (uint32_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F')
            d = (uint32_t)(c - 'A' + 10);
        else
            return -1;
        r = r << 4 | d;
    }
    *v = r;
    return 0;
}

static void load_packs(agx_blobs *b)
{
    uint8_t *mf = NULL;
    size_t mlen = 0, pos = 0;
    char mpath[MAX_PATH + 64], dir[MAX_PATH + 64];
    DWORD sz = (DWORD)sizeof mpath;
    int have = 0;

    if (RegGetValueA(HKEY_LOCAL_MACHINE, AGX_REG_KEY, "PackManifestPath", RRF_RT_REG_SZ, NULL, mpath, &sz) == ERROR_SUCCESS)
        have = read_file(mpath, &mf, &mlen) == 0;
    if (!have && dll_dir(dir, sizeof dir) == 0 && strlen(dir) + 20 < sizeof mpath) {
        strcpy_s(mpath, sizeof mpath, dir);
        strcat_s(mpath, sizeof mpath, "agxumd_packs.txt");
        have = read_file(mpath, &mf, &mlen) == 0;
    }
    if (!have) {
        agx_log("program packs: no manifest (registry value PackManifestPath or agxumd_packs.txt next to the DLL): generator v1 has no pack");
        return;
    }
    strcpy_s(dir, sizeof dir, mpath);
    {
        char *sl = strrchr(dir, '\\');

        if (sl)
            sl[1] = 0;
        else
            dir[0] = 0;
    }
    while (pos < mlen && b->npacks < AGX_BLOBS_MAX_PACKS) {
        size_t e = pos, n;
        char line[MAX_PATH + 64], path[MAX_PATH + 128];
        uint64_t vk, pk;
        const char *p;
        agx_blob_pack *bp = &b->packs[b->npacks];

        while (e < mlen && mf[e] != '\n')
            e++;
        n = e - pos;
        if (n > 0 && mf[pos + n - 1] == '\r')
            n--;
        if (n >= sizeof line)
            n = sizeof line - 1;
        memcpy(line, mf + pos, n);
        line[n] = 0;
        pos = e + 1;
        if (n < 34 || line[0] == '#')
            continue;
        if (hex16(line, &vk) != 0 || line[16] != ' ' || hex16(line + 17, &pk) != 0 || line[33] != ' ') {
            agx_log("program packs: manifest line not understood: %s", line);
            continue;
        }
        p = line + 34;
        if ((p[0] && p[1] == ':') || p[0] == '\\')
            strcpy_s(path, sizeof path, p);
        else {
            strcpy_s(path, sizeof path, dir);
            strcat_s(path, sizeof path, p);
        }
        if (read_file(path, &bp->data, &bp->len) != 0) {
            agx_log("program packs: %s cannot be read", path);
            continue;
        }
        bp->vs_key = vk;
        bp->ps_key = pk;
        agx_log("program packs: %s for vs 0x%016llx ps 0x%016llx, %zu bytes", path, (unsigned long long)vk, (unsigned long long)pk, bp->len);
        b->npacks++;
    }
    free(mf);
}

void agx_blobs_load(agx_blobs *b)
{
    memset(b, 0, sizeof *b);
    load_one("render-pass template", "TemplatePath", "agxumd_template.rpl", &b->tpl, &b->tpl_len);
    load_one("shader cache", "ShaderCachePath", "agxumd_shcache.bin", &b->shc, &b->shc_len);
    load_packs(b);
}

void agx_blobs_free(agx_blobs *b)
{
    free(b->tpl);
    free(b->shc);
    for (uint32_t i = 0; i < b->npacks; i++)
        free(b->packs[i].data);
    memset(b, 0, sizeof *b);
}

/* Shader mode: how the shaders of a pipeline become programs (agxumd_front.h AGX_RTC_MODE_*).  The environment variable AGXUMD_SHADER_MODE wins over
 * HKLM\SOFTWARE\OpenBoot\agxumd REG_SZ "ShaderMode"; the values are
 *   pack          the program packs only, the M2 pack ALIASES the proven vertex-buffer program pair (the comparison mode of M2-PREP.md section 2)
 *   compile       the shaders are compiled at run time (libagx3c); a pipeline the compiler refuses uses the pack of its shader pair when there is one   (default)
 *   compile-only  compile or fail the pipeline creation
 * A build without the compiler library behaves as `pack` whatever is asked, with one log line. */
/* INTEGRATION.md 013: the shader override directory (agx_rtc_set_override_dir); the environment variable AGXUMD_SHADER_OVERRIDE wins over HKLM\SOFTWARE\OpenBoot\agxumd REG_SZ "ShaderOverridePath" */
const char *agx_shader_override_dir(void)
{
    static char v[260];
    DWORD sz = (DWORD)sizeof v;

    v[0] = 0;
    if (GetEnvironmentVariableA("AGXUMD_SHADER_OVERRIDE", v, (DWORD)sizeof v) == 0 || v[0] == 0) {
        v[0] = 0;
        if (RegGetValueA(HKEY_LOCAL_MACHINE, AGX_REG_KEY, "ShaderOverridePath", RRF_RT_REG_SZ, NULL, v, &sz) != ERROR_SUCCESS)
            v[0] = 0;
    }
    if (v[0])
        agx_log("ShaderOverride: %s", v);
    return v;
}

/* SCACHESEC.md: the shader disk cache directory.  A user process uses its own %LOCALAPPDATA%; a system process (LocalSystem / LocalService / NetworkService / a DWM-n user / session 0) uses an
 * admin-only directory under ProgramData that an elevated process creates with its ACL and that every user verifies (owner, DACL).  A directory that fails the check, or no directory, means the
 * cache stays off (an empty *dir): there is no shared or %TEMP% fallback.  The path choice and the ACL rule are agx_dcache_choose_dir / agx_dcache_acl_ok (host-tested). */
void agx_shader_disk_cache(const char **dir, const char **fallback, uint64_t *cap_bytes)
{
    static char d[260], fb[260];
    char la[200], pd[200], ov[260];
    DWORD sz = (DWORD)sizeof ov, mb = 0, msz = (DWORD)sizeof mb, n;
    TOKEN_USER *tu = sec_token_user();
    agx_dcache_ident id;
    int admin_only = 0, unsafe = 0;
    char flag[8];

    d[0] = fb[0] = 0;
    *dir = d;
    *fallback = fb;                                 /* never filled: no shared fallback */
    *cap_bytes = 0;
    ov[0] = la[0] = pd[0] = 0;
    /* the override (tests / an administrator's policy): the environment, then HKLM; it is verified like any other directory unless AGXUMD_SHADER_DISKCACHE_UNSAFE=1 (tests only) */
    if (GetEnvironmentVariableA("AGXUMD_SHADER_DISKCACHE", ov, (DWORD)sizeof ov) == 0 || ov[0] == 0) {
        ov[0] = 0;
        if (RegGetValueA(HKEY_LOCAL_MACHINE, AGX_REG_KEY, "ShaderDiskCachePath", RRF_RT_REG_SZ, NULL, ov, &sz) != ERROR_SUCCESS)
            ov[0] = 0;
    }
    unsafe = GetEnvironmentVariableA("AGXUMD_SHADER_DISKCACHE_UNSAFE", flag, (DWORD)sizeof flag) > 0 && flag[0] == '1';
    if ((n = GetEnvironmentVariableA("LOCALAPPDATA", la, (DWORD)sizeof la)) == 0 || n >= sizeof la)
        la[0] = 0;
    if ((n = GetEnvironmentVariableA("ProgramData", pd, (DWORD)sizeof pd)) == 0 || n >= sizeof pd)
        pd[0] = 0;
    id.is_system = sec_is_system(tu);
    id.localappdata = la;
    id.programdata = pd;
    id.override_dir = ov;
    if (agx_dcache_choose_dir(&id, d, sizeof d, &admin_only) != 0) {
        agx_log("dcache: no directory for this identity (system %d): the shader disk cache stays off", id.is_system);
        d[0] = 0;
        goto done;
    }
    if (unsafe)
        sec_mkdirs(d, NULL);
    else if (!sec_prepare(d, admin_only, tu ? tu->User.Sid : NULL)) {
        d[0] = 0;
        goto done;
    }
    if (unsafe)
        agx_log("dcache: %s used WITHOUT the ACL check (AGXUMD_SHADER_DISKCACHE_UNSAFE=1)", d);
done:
    if (RegGetValueA(HKEY_LOCAL_MACHINE, AGX_REG_KEY, "ShaderDiskCacheMB", RRF_RT_REG_DWORD, NULL, &mb, &msz) != ERROR_SUCCESS)
        mb = 0;
    *cap_bytes = (uint64_t)mb << 20;
    free(tu);
}

int agx_shader_mode(void)
{
    char v[32];
    int mode = AGX_RTC_MODE_AUTO;
    DWORD sz = (DWORD)sizeof v;

    v[0] = 0;
    if (GetEnvironmentVariableA("AGXUMD_SHADER_MODE", v, (DWORD)sizeof v) == 0 || v[0] == 0) {
        v[0] = 0;
        if (RegGetValueA(HKEY_LOCAL_MACHINE, AGX_REG_KEY, "ShaderMode", RRF_RT_REG_SZ, NULL, v, &sz) != ERROR_SUCCESS)
            v[0] = 0;
    }
    if (v[0]) {
        if (_stricmp(v, "pack") == 0)
            mode = AGX_RTC_MODE_OFF;
        else if (_stricmp(v, "compile") == 0)
            mode = AGX_RTC_MODE_AUTO;
        else if (_stricmp(v, "compile-only") == 0)
            mode = AGX_RTC_MODE_ONLY;
        else
            agx_log("ShaderMode \"%s\" is not one of pack, compile, compile-only: using compile", v);
    }
    if (mode != AGX_RTC_MODE_OFF && !agx_rtc_available()) {
        agx_log("ShaderMode: this build has no compiler library: using pack");
        mode = AGX_RTC_MODE_OFF;
    }
    agx_log("ShaderMode: %s%s", mode == AGX_RTC_MODE_OFF ? "pack" : mode == AGX_RTC_MODE_AUTO ? "compile" : "compile-only", v[0] ? " (set)" : " (default)");
    return mode;
}
