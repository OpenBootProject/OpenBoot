/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obwlanihv.dll: the IHV extension of the obwlan driver (IHV-EXT-RECON.md; core/obwlan_ihv.h has the driver interface). wlansvc starts wlanext.exe for an
 * adapter whose software key names this file under Ndi\IHVExtensions; wlanext loads it and calls Dot11ExtIhvGetVersionInfo and Dot11ExtIhvInitService.
 * The N1 firmware runs WPA2 and SAE itself and needs the PMK or the passphrase, which Windows hands to no driver. So:
 *   A network without a profile   Windows asks for discovery profiles: a network with a PSK or SAE AKM gets one with <IHV><security>. For such a profile
 *                                 Windows runs no security of its own and calls Dot11ExtIhvPerformPreAssociate.
 *   Pre-association               the key comes from the profile's fragment (a DPAPI blob only this account can open), or, when there is none, from the
 *                                 network list's own key box (Dot11ExtSendUIRequest with no page CLSID; the typed key arrives in Dot11ExtIhvProcessUIResponse).
 *                                 The PMK (PBKDF2-HMAC-SHA1, 4096 rounds, the SSID as salt) and the passphrase go to the driver (SECRET), the standard
 *                                 algorithms are set (WPA2-PSK or WPA3-SAE, CCMP), a typed key is put into the profile (Dot11ExtSetCurrentProfile), and the
 *                                 pre-association completes. The driver joins; the firmware runs the handshake.
 *   Post-association              the driver indicates the association only when the firmware's handshake is done, so the port is opened at once.
 *   A wrong key                   the driver's RESULT event names the firmware's failure. A key the user has just typed is asked for again at the next connect; a stored
 *                                 one only after several failures in a row, and it is used again when nobody answers (core/obwlan_ihv.h, obw_ihv_key_ask).
 *   No link and no connect task   the driver's RECONNECT event: Windows is asked to connect with a saved profile that connects by itself (reconnect), unless it has its
 *                                 network over a cable: then it leaves Wi-Fi alone on purpose, and the driver is told so.
 *   Profiles with Microsoft's security (netsh, Settings "Add network", policy) never reach the calls above. For those the driver sends NEED_KEY and plays its
 *   local handshake toward Windows; this DLL reads Windows' saved profile (it runs as the WLAN service's own host) and answers with the PMK.
 * Nothing here logs, stores or sends a key anywhere but to the driver and into the protected blob; every buffer that held one is wiped. The log
 * (%SystemRoot%\Temp\obwlanihv.log) has calls, lengths and results only.
 * Registry, HKLM\SOFTWARE\OpenBoot\obwlanihv (REG_DWORD, read at every pre-association): Mode 1 = log only (discovery and the key box run, the key is dropped and
 * the pre-association fails: gate G0); UiTimeoutMs (default 120000); NoUi 1 = never ask; SaeOff 1 = WPA2-PSK toward Windows even when the network offers SAE;
 * DummyKeys 1 = random keys are plumbed before the port is opened; NoLog 1; AskWired 1 = Windows is asked for a connection also while it has its network over a cable. */
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#include <iphlpapi.h>
#include <wlanapi.h>
#include <wlanihv.h>
#include <bcrypt.h>
#include <wincrypt.h>
#include <strsafe.h>
#include "obwlan_ihv.h"

#define OBWI_VERSION "0.6.6"
C_ASSERT(FIELD_OFFSET(DOT11_BSS_ENTRY, ucBuffer) == OBW_IHV_BSS_HDR);
C_ASSERT(FIELD_OFFSET(DOT11_BSS_ENTRY, uBufferLength) == 60);
C_ASSERT(sizeof(WCHAR) == sizeof(obw_wc));

enum { J_HELLO = 1, J_PRE, J_KEY, J_UI_FAIL, J_POST, J_NEED, J_RESULT, J_CLEAR, J_RECON };
typedef struct { int type; HANDLE h; struct obw_ihv_event ev; DWORD reason, error; } JOB; /* h: the adapter instance it belongs to */
typedef struct {
    BOOL used;
    HANDLE h; /* what Windows calls this instance; never given twice */
    HANDLE hSvc;
    GUID id;
    /* the connect session (under g_cs) */
    HANDLE hConn, hSec;
    BOOL prePending, uiPending, keyFromUi;
    GUID uiGuid;
    ULONGLONG uiDeadline;
    UCHAR ssid[32], key[64], blob[OBW_IHV_BLOB_MAX];
    ULONG ssidLen, keyLen, blobLen, net;
    DOT11_MAC_ADDRESS peer;
} ADP;

static DOT11EXT_APIS g_api;
static CRITICAL_SECTION g_cs, g_logCs;
static HANDLE g_evt, g_thread, g_log = INVALID_HANDLE_VALUE;
static volatile LONG g_stop;
static ADP g_adp; /* the machine has one adapter. When Windows restarts the device it announces the new instance before it takes the old one away: the newest one is served, and what
                   * still comes for the old one, by its handle, is ignored */
static ULONG_PTR g_instances;
static __declspec(thread) HANDLE t_h; /* a worker's own: the instance the job it is at belongs to. Windows may replace that one meanwhile (compared with ADP.h under g_cs) */
static volatile LONG g_workers;       /* the number of the worker that counts: one that was still in a call when the service stopped ends as soon as it is back */
static JOB g_job[16];
static ULONG g_jobHead, g_jobTail;
static struct obw_ihv_key g_keys[OBW_IHV_KEYS]; /* how the networks' keys have done (under g_cs) */
static DWORD g_mode, g_uiTimeout = 120000, g_noUi, g_saeOff, g_dummyKeys, g_noLog, g_askWired;

/* ---- log ---- */
static void olog(const char *fmt, ...)
{
    char line[600];
    size_t n = 0;
    DWORD w;
    va_list ap;
    SYSTEMTIME t;

    if (g_noLog)
        return;
    GetLocalTime(&t);
    (void)StringCchPrintfA(line, sizeof line, "%02u:%02u:%02u.%03u %5lu ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, GetCurrentThreadId());
    (void)StringCchLengthA(line, sizeof line, &n);
    va_start(ap, fmt);
    (void)StringCchVPrintfA(line + n, sizeof line - n - 2, fmt, ap);
    va_end(ap);
    (void)StringCchCatA(line, sizeof line, "\r\n");
    (void)StringCchLengthA(line, sizeof line, &n);
    EnterCriticalSection(&g_logCs);
    if (g_log == INVALID_HANDLE_VALUE) {
        WCHAR path[MAX_PATH];
        LARGE_INTEGER sz;

        if (GetWindowsDirectoryW(path, MAX_PATH - 24) && SUCCEEDED(StringCchCatW(path, MAX_PATH, L"\\Temp\\obwlanihv.log"))) {
            g_log = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
            if (g_log != INVALID_HANDLE_VALUE && GetFileSizeEx(g_log, &sz) && sz.QuadPart > 4 * 1024 * 1024) { /* start over */
                CloseHandle(g_log);
                g_log = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
            }
        }
    }
    if (g_log != INVALID_HANDLE_VALUE)
        (void)WriteFile(g_log, line, (DWORD)n, &w, NULL);
    LeaveCriticalSection(&g_logCs);
}
static void hexline(char *out, size_t cap, const UCHAR *p, ULONG n)
{
    static const char hex[] = "0123456789abcdef";
    size_t o = 0;

    while (n-- && o + 3 < cap) {
        out[o++] = hex[*p >> 4];
        out[o++] = hex[*p++ & 15];
    }
    out[o] = 0;
}
/* an SSID as text for the log: printable ASCII as it is, anything else as '?' */
static const char *ssidtext(const UCHAR *ssid, ULONG len, char *out)
{
    ULONG i;

    for (i = 0; i < len && i < 32; i++)
        out[i] = ssid[i] >= 0x20 && ssid[i] < 0x7f ? (char)ssid[i] : '?';
    out[i] = 0;
    return out;
}

static void knobs(void)
{
    static const struct { const WCHAR *name; DWORD *v; DWORD def; } k[] = {{L"Mode", &g_mode, 0}, {L"UiTimeoutMs", &g_uiTimeout, 120000}, {L"NoUi", &g_noUi, 0},
                                                                          {L"SaeOff", &g_saeOff, 0}, {L"DummyKeys", &g_dummyKeys, 0}, {L"NoLog", &g_noLog, 0},
                                                                          {L"AskWired", &g_askWired, 0}};
    ULONG i;

    for (i = 0; i < ARRAYSIZE(k); i++) {
        DWORD v = 0, sz = sizeof v;

        *k[i].v = RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\OpenBoot\\obwlanihv", k[i].name, RRF_RT_REG_DWORD, NULL, &v, &sz) == ERROR_SUCCESS ? v : k[i].def;
    }
}

/* ---- jobs ---- */
static void job(int type, HANDLE h, const struct obw_ihv_event *ev, DWORD reason, DWORD error)
{
    EnterCriticalSection(&g_cs);
    if (g_jobHead - g_jobTail < ARRAYSIZE(g_job)) {
        JOB *j = &g_job[g_jobHead++ % ARRAYSIZE(g_job)];

        ZeroMemory(j, sizeof *j);
        j->type = type;
        j->h = h;
        j->reason = reason;
        j->error = error;
        if (ev)
            j->ev = *ev;
    } else
        olog("job %d dropped: the queue is full", type);
    LeaveCriticalSection(&g_cs);
    SetEvent(g_evt);
}

/* ---- the driver ---- */
static DWORD drv(HANDLE hSvc, const UCHAR *in, DWORD inLen, UCHAR *out, DWORD *outLen)
{
    return g_api.Dot11ExtNicSpecificExtension(hSvc, inLen, (LPVOID)in, outLen, out);
}
static DWORD drv_simple(HANDLE hSvc, ULONG code)
{
    UCHAR in[OBW_IHV_REQ_MIN], out[64];
    DWORD ol = sizeof out, e;

    ZeroMemory(out, sizeof out);
    e = drv(hSvc, in, obw_ihv_put_simple(in, code), out, &ol);
    olog("driver request %lu: error %lu, %lu bytes back, status 0x%x", code, e, ol, e ? 0 : obw_ihv_reply_status(out, ol, code));
    return e ? e : obw_ihv_reply_status(out, ol, code) ? ERROR_GEN_FAILURE : ERROR_SUCCESS;
}
/* the driver's state: 0 = it answered; *flags, *status as core/obwlan_ihv.h names them */
static DWORD drv_state(HANDLE hSvc, ULONG *flags, ULONG *status, const char *why)
{
    UCHAR in[OBW_IHV_REQ_MIN], out[128];
    DWORD ol = sizeof out, e;
    char s[40];

    ZeroMemory(out, sizeof out);
    *flags = *status = 0;
    e = drv(hSvc, in, obw_ihv_put_simple(in, OBW_IHV_STATE), out, &ol);
    if (e || ol < OBW_IHV_STATE_LEN || obw_ihv_reply_status(out, ol, OBW_IHV_STATE)) {
        olog("driver state (%s): error %lu, %lu bytes back: no answer of ours", why, e, ol);
        return e ? e : ERROR_GEN_FAILURE;
    }
    *flags = obw_g32(out + 20);
    *status = obw_g32(out + 24);
    olog("driver state (%s): driver 0x%06x connection state %u flags 0x%x last status %u stage %u ssid \"%s\" akm %u channel %u band %u", why, obw_g32(out + 12),
         obw_g32(out + 16), *flags, *status, obw_g32(out + 28), ssidtext(out + 40, out[38], s), obw_g32(out + 72), obw_g32(out + 76), obw_g32(out + 80));
    return ERROR_SUCCESS;
}
static DWORD drv_secret(HANDLE hSvc, struct obw_ihv_secret *s)
{
    UCHAR in[OBW_IHV_SECRET_LEN], out[64];
    DWORD ol = sizeof out, e, st;

    ZeroMemory(out, sizeof out);
    e = drv(hSvc, in, obw_ihv_put_secret(in, s), out, &ol);
    SecureZeroMemory(in, sizeof in);
    st = e ? 0xffffffffu : obw_ihv_reply_status(out, ol, OBW_IHV_SECRET);
    olog("driver secret: id %u kind %u: error %lu, %lu bytes back, status 0x%x", s->id, s->kind, e, ol, st);
    return e ? e : st ? ERROR_GEN_FAILURE : ERROR_SUCCESS;
}

/* ---- keys ---- */
static BOOL pbkdf2(const UCHAR *pass, ULONG passLen, const UCHAR *ssid, ULONG ssidLen, UCHAR *pmk)
{
    return BCRYPT_SUCCESS(BCryptDeriveKeyPBKDF2(BCRYPT_HMAC_SHA1_ALG_HANDLE, (PUCHAR)pass, passLen, (PUCHAR)ssid, ssidLen, 4096, pmk, 32, 0));
}
/* the protected form of a key for the profile fragment: DPAPI under this account (LocalSystem: the WLAN service's host), bound to the SSID. Returns its length. */
static ULONG protect(const UCHAR *key, ULONG keyLen, const UCHAR *ssid, ULONG ssidLen, UCHAR *blob, ULONG cap)
{
    DATA_BLOB in = {keyLen, (BYTE *)key}, ent = {ssidLen, (BYTE *)ssid}, out = {0, NULL};
    ULONG n = 0;

    if (!CryptProtectData(&in, L"obwlan", &ent, NULL, NULL, CRYPTPROTECT_UI_FORBIDDEN, &out)) {
        olog("CryptProtectData: error %lu", GetLastError());
        return 0;
    }
    if (out.cbData <= cap) {
        memcpy(blob, out.pbData, out.cbData);
        n = out.cbData;
    } else
        olog("CryptProtectData: a blob of %lu bytes does not fit", out.cbData);
    LocalFree(out.pbData);
    return n;
}
static ULONG unprotect(const UCHAR *blob, ULONG blobLen, const UCHAR *ssid, ULONG ssidLen, UCHAR *key, ULONG cap)
{
    DATA_BLOB in = {blobLen, (BYTE *)blob}, ent = {ssidLen, (BYTE *)ssid}, out = {0, NULL};
    ULONG n = 0;

    if (!CryptUnprotectData(&in, NULL, &ent, NULL, NULL, CRYPTPROTECT_UI_FORBIDDEN, &out)) {
        olog("CryptUnprotectData: error %lu (a profile from another machine or account?)", GetLastError());
        return 0;
    }
    if (out.cbData <= cap) {
        memcpy(key, out.pbData, out.cbData);
        n = out.cbData;
    }
    SecureZeroMemory(out.pbData, out.cbData);
    LocalFree(out.pbData);
    return n;
}
enum { K_TYPED, K_OK, K_FAILED, K_USELESS, K_UNANSWERED };
/* something has happened to a network's key (obw_ihv_key_*) */
static void key_note(const UCHAR *ssid, ULONG len, int what)
{
    EnterCriticalSection(&g_cs);
    if (what == K_TYPED || what == K_USELESS)
        obw_ihv_key_typed(g_keys, ssid, len);
    if (what == K_UNANSWERED)
        obw_ihv_key_unanswered(g_keys, ssid, len);
    if (what == K_OK || what == K_FAILED || what == K_USELESS) /* useless: the stored key is none at all, so the next connect asks */
        obw_ihv_key_result(g_keys, ssid, len, what == K_OK);
    LeaveCriticalSection(&g_cs);
}
static BOOL key_ask(const UCHAR *ssid, ULONG len)
{
    BOOL r;

    EnterCriticalSection(&g_cs);
    r = obw_ihv_key_ask(g_keys, ssid, len);
    LeaveCriticalSection(&g_cs);
    return r;
}

/* ---- Windows' own profiles (the key of a profile with Microsoft's security) ---- */
/* the text of the first <tag>...</tag> inside [x, end): its start and length, or NULL */
static const WCHAR *element(const WCHAR *x, const WCHAR *end, const WCHAR *tag, size_t *len)
{
    size_t tl = wcslen(tag);
    const WCHAR *p, *q;

    for (p = x; p + tl + 2 < end; p++)
        if (p[0] == L'<' && !wcsncmp(p + 1, tag, tl) && p[tl + 1] == L'>') {
            p += tl + 2;
            for (q = p; q + 1 < end; q++)
                if (q[0] == L'<' && q[1] == L'/') {
                    *len = (size_t)(q - p);
                    return p;
                }
            return NULL;
        }
    return NULL;
}
/* XML text -> UTF-8 bytes with the five predefined entities resolved; returns the length, 0 when it does not fit */
static ULONG xmltext(const WCHAR *t, size_t n, UCHAR *out, ULONG cap)
{
    static const struct { const WCHAR *e; WCHAR c; } ent[] = {{L"&amp;", L'&'}, {L"&lt;", L'<'}, {L"&gt;", L'>'}, {L"&quot;", L'"'}, {L"&apos;", L'\''}};
    WCHAR w[130];
    size_t i, k, o = 0;
    int r;

    for (i = 0; i < n && o < 128; i++) {
        w[o] = t[i];
        if (t[i] == L'&')
            for (k = 0; k < 5; k++) {
                size_t el = wcslen(ent[k].e);

                if (i + el <= n && !wcsncmp(t + i, ent[k].e, el)) {
                    w[o] = ent[k].c;
                    i += el - 1;
                    break;
                }
            }
        o++;
    }
    r = i == n ? WideCharToMultiByte(CP_UTF8, 0, w, (int)o, (char *)out, (int)cap, NULL, NULL) : 0;
    SecureZeroMemory(w, sizeof w);
    return r > 0 ? (ULONG)r : 0;
}
/* does this profile belong to the SSID (any = 0), and if so its key: s->kind PMK or PASS. any = 1: whatever SSID it has, which goes to s. 1 = found. */
static int profile_key(const WCHAR *xml, struct obw_ihv_secret *s, int any)
{
    const WCHAR *end = xml + wcslen(xml), *t, *kt;
    UCHAR id[33], key[200], blobin[1024];
    size_t n, kl = 0, i;
    ULONG sl = 0, klen = 0;
    BOOL prot = FALSE;
    int ok = 0;

    t = element(xml, end, L"hex", &n); /* the first <hex> of a profile is SSIDConfig/SSID/hex */
    if (t && n <= 64 && !(n & 1)) {
        for (i = 0; i < n / 2; i++)
            id[i] = (UCHAR)(obw_ihv_hexval(t[2 * i]) << 4 | obw_ihv_hexval(t[2 * i + 1]));
        sl = (ULONG)(n / 2);
    } else {
        t = element(xml, end, L"SSID", &n);
        t = t ? element(t, t + n, L"name", &n) : NULL;
        if (t)
            sl = xmltext(t, n, id, 32);
    }
    if (any && sl && sl <= 32) {
        ZeroMemory(s->ssid, sizeof s->ssid);
        memcpy(s->ssid, id, sl);
        s->ssidLen = sl;
    }
    if (!sl || sl != s->ssidLen || memcmp(id, s->ssid, sl))
        return 0;
    kt = element(xml, end, L"keyType", &kl);
    t = element(xml, end, L"protected", &n);
    if (t && n == 4 && !wcsncmp(t, L"true", 4))
        prot = TRUE;
    t = element(xml, end, L"keyMaterial", &n);
    if (!kt || !t)
        return 0;
    if (prot) { /* the profile came back still protected: the WLAN service's blob opens for LocalSystem */
        DATA_BLOB in, out = {0, NULL};

        if (n > 2 * sizeof blobin || (n & 1))
            return 0;
        for (i = 0; i < n / 2; i++)
            blobin[i] = (UCHAR)(obw_ihv_hexval(t[2 * i]) << 4 | obw_ihv_hexval(t[2 * i + 1]));
        in.pbData = blobin;
        in.cbData = (DWORD)(n / 2);
        if (!CryptUnprotectData(&in, NULL, NULL, NULL, NULL, CRYPTPROTECT_UI_FORBIDDEN, &out))
            return 0;
        while (out.cbData && out.pbData[out.cbData - 1] == 0)
            out.cbData--;
        if (out.cbData <= sizeof key) {
            memcpy(key, out.pbData, out.cbData);
            klen = out.cbData;
        }
        SecureZeroMemory(out.pbData, out.cbData);
        LocalFree(out.pbData);
    } else
        klen = xmltext(t, n, key, sizeof key);
    if (kl == 10 && !wcsncmp(kt, L"passPhrase", 10) && klen >= 8 && klen <= 63) {
        ok = pbkdf2(key, klen, s->ssid, s->ssidLen, s->pmk);
        memcpy(s->pass, key, klen);
        s->passLen = klen;
        s->kind = OBW_IHV_KIND_PASS;
    } else if (kl == 10 && !wcsncmp(kt, L"networkKey", 10) && klen == 64) {
        ok = obw_ihv_key_kind(key, klen, s->pmk) == 1;
        s->kind = OBW_IHV_KIND_PMK;
    }
    SecureZeroMemory(key, sizeof key);
    SecureZeroMemory(blobin, sizeof blobin);
    return ok;
}
/* the key of Windows' saved profile for s->ssid on any WLAN interface; 1 = found. With hPush: every saved profile that has a key goes to the driver (at most
 * 8, what the driver keeps), and the count is returned. */
static int lookup(struct obw_ihv_secret *s, HANDLE hPush)
{
    HANDLE h = NULL;
    DWORD ver = 0, i, k, e;
    WLAN_INTERFACE_INFO_LIST *il = NULL;
    int found = 0;

    e = WlanOpenHandle(2, NULL, &ver, &h);
    if (e != ERROR_SUCCESS) {
        olog("lookup: WlanOpenHandle error %lu", e);
        return 0;
    }
    if (WlanEnumInterfaces(h, NULL, &il) == ERROR_SUCCESS && il) {
        for (i = 0; i < il->dwNumberOfItems && (hPush || !found); i++) {
            WLAN_PROFILE_INFO_LIST *pl = NULL;

            if (WlanGetProfileList(h, &il->InterfaceInfo[i].InterfaceGuid, NULL, &pl) != ERROR_SUCCESS || !pl)
                continue;
            for (k = 0; k < pl->dwNumberOfItems && (hPush || !found); k++) {
                DWORD flags = WLAN_PROFILE_GET_PLAINTEXT_KEY, access = 0;
                WCHAR *xml = NULL;

                if (WlanGetProfile(h, &il->InterfaceInfo[i].InterfaceGuid, pl->ProfileInfo[k].strProfileName, NULL, &xml, &flags, &access) != ERROR_SUCCESS || !xml)
                    continue;
                if (hPush) {
                    s->passLen = 0;
                    SecureZeroMemory(s->pass, sizeof s->pass);
                    if (found < 8 && profile_key(xml, s, 1)) {
                        s->id = OBW_IHV_ID_PUSH;
                        if (drv_secret(hPush, s) == ERROR_SUCCESS)
                            found++;
                    }
                } else
                    found = profile_key(xml, s, 0);
                SecureZeroMemory(xml, wcslen(xml) * sizeof(WCHAR));
                WlanFreeMemory(xml);
            }
            olog("lookup: interface %lu, %lu profiles, found %d", i, pl->dwNumberOfItems, found);
            WlanFreeMemory(pl);
        }
        WlanFreeMemory(il);
    }
    WlanCloseHandle(h, NULL);
    return found;
}

/* does the profile connect by itself? A profile that does not say does */
static BOOL connects_itself(HANDLE h, const GUID *id, const WCHAR *name)
{
    DWORD flags = 0, access = 0;
    WCHAR *xml = NULL;
    const WCHAR *t;
    size_t n = 0;
    BOOL r;

    if (WlanGetProfile(h, id, name, NULL, &xml, &flags, &access) != ERROR_SUCCESS || !xml)
        return FALSE;
    t = element(xml, xml + wcslen(xml), L"connectionMode", &n);
    r = !t || (n == 4 && !wcsncmp(t, L"auto", 4));
    WlanFreeMemory(xml);
    return r;
}
/* Does Windows have its network over a cable? With its usual policy (fMinimizeConnections 1) it then starts no Wi-Fi connection by itself and lets an existing one go. TRUE: an adapter
 * of the Ethernet type is up and has a gateway. */
static BOOL wired(void)
{
    IP_ADAPTER_ADDRESSES *a = NULL, *p;
    ULONG n = 32 * 1024, e = ERROR_BUFFER_OVERFLOW;
    BOOL r = FALSE;
    int k;

    for (k = 0; k < 3 && e == ERROR_BUFFER_OVERFLOW; k++) {
        if (a)
            HeapFree(GetProcessHeap(), 0, a);
        a = (IP_ADAPTER_ADDRESSES *)HeapAlloc(GetProcessHeap(), 0, n);
        if (!a)
            return FALSE;
        e = GetAdaptersAddresses(AF_UNSPEC, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_SKIP_FRIENDLY_NAME | GAA_FLAG_INCLUDE_GATEWAYS, NULL, a, &n);
    }
    for (p = e == NO_ERROR ? a : NULL; p; p = p->Next)
        if (p->IfType == IF_TYPE_ETHERNET_CSMACD && p->OperStatus == IfOperStatusUp && p->FirstGatewayAddress)
            r = TRUE;
    HeapFree(GetProcessHeap(), 0, a);
    return r;
}
/* The driver has no link and Windows gives it no connect task (core/obwlan_sup.h, ASK). Windows is asked to connect with a saved profile: the first one in Windows' own
 * order that connects by itself and whose network is there. Without one Windows gets a scan, after which it looks for itself. Nothing is asked while Windows is at it. */
static void reconnect(ADP *a, BOOL left)
{
    HANDLE h = NULL;
    DWORD ver = 0, i, k, e;
    WLAN_INTERFACE_INFO_LIST *il = NULL;
    WLAN_PROFILE_INFO_LIST *pl = NULL;
    WLAN_AVAILABLE_NETWORK_LIST *nl = NULL;
    WLAN_INTERFACE_INFO *wi = NULL;
    GUID id;
    HANDLE hSvc;
    BOOL busy, cable;

    EnterCriticalSection(&g_cs);
    busy = a->prePending || a->uiPending;
    id = a->id;
    hSvc = a->used ? a->hSvc : NULL;
    LeaveCriticalSection(&g_cs);
    if (busy) {
        olog("reconnect: a connection is being prepared: nothing asked");
        return;
    }
    knobs();
    cable = wired();
    if (cable && !g_askWired) {
        olog("reconnect: Windows has its network over a cable and leaves Wi-Fi alone: nothing asked");
        if (hSvc)
            (void)drv_simple(hSvc, OBW_IHV_ELSEWHERE);
        return;
    }
    if (left && !cable) {
        olog("reconnect: Windows ended the connection and no cable is there: the user's decision, nothing asked");
        return;
    }
    e = WlanOpenHandle(2, NULL, &ver, &h);
    if (e != ERROR_SUCCESS) {
        olog("reconnect: WlanOpenHandle error %lu", e);
        return;
    }
    e = WlanEnumInterfaces(h, NULL, &il);
    for (i = 0; e == ERROR_SUCCESS && il && i < il->dwNumberOfItems; i++)
        if (IsEqualGUID(&il->InterfaceInfo[i].InterfaceGuid, &id) || il->dwNumberOfItems == 1)
            wi = &il->InterfaceInfo[i];
    if (!wi || wi->isState != wlan_interface_state_disconnected)
        olog("reconnect: interface state %d (error %lu): nothing asked", wi ? (int)wi->isState : -1, e);
    else if ((e = WlanGetProfileList(h, &wi->InterfaceGuid, NULL, &pl)) != ERROR_SUCCESS || !pl)
        olog("reconnect: WlanGetProfileList error %lu", e);
    else {
        (void)WlanGetAvailableNetworkList(h, &wi->InterfaceGuid, 0, NULL, &nl);
        e = ERROR_NOT_FOUND;
        for (i = 0; i < pl->dwNumberOfItems && e == ERROR_NOT_FOUND; i++) {
            WLAN_CONNECTION_PARAMETERS cp;

            for (k = 0; nl && k < nl->dwNumberOfItems; k++)
                if ((nl->Network[k].dwFlags & WLAN_AVAILABLE_NETWORK_HAS_PROFILE) && !wcscmp(nl->Network[k].strProfileName, pl->ProfileInfo[i].strProfileName))
                    break;
            if (!nl || k >= nl->dwNumberOfItems || !connects_itself(h, &wi->InterfaceGuid, pl->ProfileInfo[i].strProfileName))
                continue;
            ZeroMemory(&cp, sizeof cp);
            cp.wlanConnectionMode = wlan_connection_mode_profile;
            cp.strProfile = pl->ProfileInfo[i].strProfileName;
            cp.dot11BssType = dot11_BSS_type_infrastructure;
            e = WlanConnect(h, &wi->InterfaceGuid, &cp, NULL);
            olog("reconnect: Windows is asked to connect with profile %lu of %lu: %lu", i + 1, pl->dwNumberOfItems, e);
        }
        if (e == ERROR_NOT_FOUND) {
            e = WlanScan(h, &wi->InterfaceGuid, NULL, NULL, NULL);
            olog("reconnect: no network of the %lu profile(s) is there (%lu networks seen): a scan: %lu", pl->dwNumberOfItems, nl ? nl->dwNumberOfItems : 0, e);
        }
    }
    if (nl)
        WlanFreeMemory(nl);
    if (pl)
        WlanFreeMemory(pl);
    if (il)
        WlanFreeMemory(il);
    WlanCloseHandle(h, NULL);
}

/* ---- pre-association (the worker thread) ---- */
static void session_wipe(ADP *a)
{
    SecureZeroMemory(a->key, sizeof a->key);
    a->keyLen = 0;
    a->uiPending = FALSE;
}
static void pre_complete(ADP *a, DWORD reason, DWORD error, const char *why)
{
    HANDLE hSvc, hConn;
    BOOL pending;
    DWORD e;

    EnterCriticalSection(&g_cs);
    pending = a->prePending && a->h == t_h; /* never the new instance's session with the old one's result */
    hSvc = a->hSvc;
    hConn = a->hConn;
    if (a->h == t_h) {
        a->prePending = FALSE;
        session_wipe(a);
    }
    LeaveCriticalSection(&g_cs);
    if (!pending)
        return;
    e = g_api.Dot11ExtPreAssociateCompletion(hSvc, hConn, reason, error);
    olog("PreAssociateCompletion(reason 0x%lx, error %lu): %lu (%s)", reason, error, e, why);
}
/* nobody gave another key: a stored one gets its tries again */
static void ui_unanswered(ADP *a)
{
    UCHAR ssid[32];
    ULONG len;

    EnterCriticalSection(&g_cs);
    len = a->ssidLen;
    memcpy(ssid, a->ssid, 32);
    LeaveCriticalSection(&g_cs);
    key_note(ssid, len, K_UNANSWERED);
}
static void ui_ask(ADP *a)
{
    DOT11EXT_IHV_UI_REQUEST r;
    UCHAR payload[16];
    HANDLE hSvc;
    DWORD e;

    ZeroMemory(&r, sizeof r);
    r.dwSessionId = WTSGetActiveConsoleSessionId();
    if (r.dwSessionId == 0xffffffff) {
        ui_unanswered(a);
        pre_complete(a, WLAN_REASON_CODE_MSMSEC_UI_REQUEST_FAILURE, ERROR_NOT_LOGGED_ON, "no key to use and no session to ask in");
        return;
    }
    (void)BCryptGenRandom(NULL, (PUCHAR)&r.guidUIRequest, sizeof r.guidUIRequest, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    r.dwByteCount = obw_ihv_ui_payload(payload);
    r.pvUIRequest = payload;
    EnterCriticalSection(&g_cs);
    a->uiGuid = r.guidUIRequest;
    a->uiPending = TRUE;
    a->uiDeadline = GetTickCount64() + g_uiTimeout;
    hSvc = a->hSvc;
    LeaveCriticalSection(&g_cs);
    e = g_api.Dot11ExtSendUIRequest(hSvc, &r);
    olog("SendUIRequest(session %lu, no page CLSID, %lu bytes): %lu; waiting up to %lu ms for the key box", r.dwSessionId, r.dwByteCount, e, g_uiTimeout);
    if (e != ERROR_SUCCESS) {
        ui_unanswered(a);
        pre_complete(a, WLAN_REASON_CODE_MSMSEC_UI_REQUEST_FAILURE, e, "the UI request was refused");
    }
}
/* the session has a key (a->key): to the driver, the algorithms, the profile, done */
static void pre_finish(ADP *a)
{
    struct obw_ihv_secret s;
    UCHAR key[64], ssid[32], blob[OBW_IHV_BLOB_MAX];
    ULONG keyLen, net, bl;
    BOOL fromUi, sae;
    HANDLE hSvc, hConn;
    DWORD e1, e2, e3;
    int kind;

    ZeroMemory(&s, sizeof s);
    EnterCriticalSection(&g_cs);
    keyLen = a->keyLen;
    memcpy(key, a->key, sizeof key);
    s.ssidLen = a->ssidLen;
    memcpy(s.ssid, a->ssid, 32);
    memcpy(ssid, a->ssid, 32);
    net = a->net;
    fromUi = a->keyFromUi;
    hSvc = a->hSvc;
    hConn = a->hConn;
    LeaveCriticalSection(&g_cs);
    kind = obw_ihv_key_kind(key, keyLen, s.pmk);
    if (kind == 2 && !pbkdf2(key, keyLen, s.ssid, s.ssidLen, s.pmk))
        kind = 0;
    if (kind == 2) {
        memcpy(s.pass, key, keyLen);
        s.passLen = keyLen;
    }
    s.kind = kind == 2 ? OBW_IHV_KIND_PASS : OBW_IHV_KIND_PMK;
    sae = (net & OBW_IHV_NET_SAE) && kind == 2 && !g_saeOff;
    olog("pre-association: a key of %lu bytes (%s), %s; network offers 0x%lx -> %s", keyLen, kind == 2 ? "a passphrase" : kind == 1 ? "a raw key" : "unusable",
         fromUi ? "typed" : "from the profile", net, sae ? "WPA3-SAE" : "WPA2-PSK");
    if (!kind || (kind == 1 && net && !(net & OBW_IHV_NET_PSK))) {
        if (!fromUi)
            key_note(ssid, s.ssidLen, K_USELESS);
        pre_complete(a, WLAN_REASON_CODE_MSMSEC_PSK_MISMATCH_SUSPECTED, ERROR_INVALID_PASSWORD, "the key is no passphrase of 8..63 bytes and no raw key this network takes");
    } else if (g_mode == 1)
        pre_complete(a, WLAN_REASON_CODE_IHV_SECURITY_NOT_SUPPORTED, ERROR_NOT_SUPPORTED, "Mode 1: log only, the key is dropped");
    else if (drv_secret(hSvc, &s) != ERROR_SUCCESS)
        pre_complete(a, WLAN_REASON_CODE_IHV_NOT_RESPONDING, ERROR_GEN_FAILURE, "the driver did not take the key");
    else {
        e1 = g_api.Dot11ExtSetAuthAlgorithm(hSvc, sae ? DOT11_AUTH_ALGO_WPA3_SAE : DOT11_AUTH_ALGO_RSNA_PSK);
        e2 = g_api.Dot11ExtSetUnicastCipherAlgorithm(hSvc, DOT11_CIPHER_ALGO_CCMP);
        e3 = g_api.Dot11ExtSetMulticastCipherAlgorithm(hSvc, net & OBW_IHV_NET_TKIP_GROUP ? DOT11_CIPHER_ALGO_TKIP : DOT11_CIPHER_ALGO_CCMP);
        olog("SetAuthAlgorithm %lu, SetUnicastCipherAlgorithm %lu, SetMulticastCipherAlgorithm %lu", e1, e2, e3);
        if (fromUi)
            key_note(ssid, s.ssidLen, K_TYPED);
        if (fromUi && (bl = protect(key, keyLen, ssid, s.ssidLen, blob, sizeof blob)) != 0) {
            static WCHAR conn[sizeof OBW_IHV_CONN_FRAG], sec[OBW_IHV_FRAG_MAX]; /* the worker thread only */
            DOT11EXT_IHV_CONNECTIVITY_PROFILE cp = {conn};
            DOT11EXT_IHV_SECURITY_PROFILE sp = {sec, FALSE};

            (void)obw_ihv_conn_frag(conn);
            if (obw_ihv_sec_frag(sec, blob, bl)) {
                e1 = g_api.Dot11ExtSetCurrentProfile(hSvc, hConn, &cp, &sp);
                olog("SetCurrentProfile(a protected blob of %lu bytes): %lu", bl, e1);
            }
        }
        if (e1 || e2 || e3)
            (void)drv_simple(hSvc, OBW_IHV_CLEAR);
        pre_complete(a, e1 || e2 || e3 ? WLAN_REASON_CODE_IHV_SECURITY_NOT_SUPPORTED : WLAN_REASON_CODE_SUCCESS, e1 ? e1 : e2 ? e2 : e3,
                     e1 || e2 || e3 ? "an algorithm or the profile was refused" : "the driver has the key");
    }
    SecureZeroMemory(&s, sizeof s);
    SecureZeroMemory(key, sizeof key);
}
static void pre_start(ADP *a)
{
    UCHAR blob[OBW_IHV_BLOB_MAX], ssid[32], key[64];
    ULONG bl, sl, kl = 0;
    BOOL pending;
    char st[40];

    knobs();
    EnterCriticalSection(&g_cs);
    pending = a->prePending;
    bl = a->blobLen;
    memcpy(blob, a->blob, sizeof blob);
    sl = a->ssidLen;
    memcpy(ssid, a->ssid, 32);
    LeaveCriticalSection(&g_cs);
    if (!pending)
        return;
    if (bl && key_ask(ssid, sl)) {
        olog("pre-association \"%s\": the firmware's handshake keeps refusing this profile's key: asking for another one", ssidtext(ssid, sl, st));
        bl = 0;
    }
    if (bl)
        kl = unprotect(blob, bl, ssid, sl, key, sizeof key);
    if (kl) {
        EnterCriticalSection(&g_cs);
        memcpy(a->key, key, kl);
        a->keyLen = kl;
        a->keyFromUi = FALSE;
        LeaveCriticalSection(&g_cs);
        SecureZeroMemory(key, sizeof key);
        pre_finish(a);
    } else if (g_noUi)
        pre_complete(a, WLAN_REASON_CODE_MSMSEC_UI_REQUEST_FAILURE, ERROR_NOT_FOUND, "no key in the profile, and NoUi is set");
    else
        ui_ask(a);
}

/* random keys nobody uses (the firmware holds the real ones), for a Windows that wants keys before it opens the port: DummyKeys 1 */
static void dummy_keys(HANDLE hSvc, const DOT11_MAC_ADDRESS *peer)
{
    UCHAR pb[sizeof(DOT11_CIPHER_KEY_MAPPING_KEY_VALUE) + sizeof(DOT11_KEY_ALGO_CCMP) + 16], gb[sizeof(DOT11_CIPHER_DEFAULT_KEY_VALUE) + sizeof(DOT11_KEY_ALGO_CCMP) + 16];
    DOT11_CIPHER_KEY_MAPPING_KEY_VALUE *p = (DOT11_CIPHER_KEY_MAPPING_KEY_VALUE *)pb;
    DOT11_CIPHER_DEFAULT_KEY_VALUE *g = (DOT11_CIPHER_DEFAULT_KEY_VALUE *)gb;
    DOT11_KEY_ALGO_CCMP *c;
    DWORD e1, e2, e3;

    ZeroMemory(pb, sizeof pb);
    ZeroMemory(gb, sizeof gb);
    memcpy(p->PeerMacAddr, peer, 6);
    p->AlgorithmId = DOT11_CIPHER_ALGO_CCMP;
    p->Direction = DOT11_DIR_BOTH;
    p->usKeyLength = (USHORT)(FIELD_OFFSET(DOT11_KEY_ALGO_CCMP, ucCCMPKey) + 16);
    c = (DOT11_KEY_ALGO_CCMP *)p->ucKey;
    c->ulCCMPKeyLength = 16;
    (void)BCryptGenRandom(NULL, c->ucCCMPKey, 16, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    e1 = g_api.Dot11ExtSetKeyMappingKey(hSvc, p);
    g->Header.Type = NDIS_OBJECT_TYPE_DEFAULT;
    g->Header.Revision = DOT11_CIPHER_DEFAULT_KEY_VALUE_REVISION_1;
    g->Header.Size = sizeof(DOT11_CIPHER_DEFAULT_KEY_VALUE);
    g->uKeyIndex = 1;
    g->AlgorithmId = DOT11_CIPHER_ALGO_CCMP;
    g->usKeyLength = (USHORT)(FIELD_OFFSET(DOT11_KEY_ALGO_CCMP, ucCCMPKey) + 16);
    c = (DOT11_KEY_ALGO_CCMP *)g->ucKey;
    c->ulCCMPKeyLength = 16;
    (void)BCryptGenRandom(NULL, c->ucCCMPKey, 16, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    e2 = g_api.Dot11ExtSetDefaultKey(hSvc, g, DOT11_DIR_BOTH);
    e3 = g_api.Dot11ExtSetDefaultKeyId(hSvc, 1);
    olog("dummy keys: SetKeyMappingKey %lu, SetDefaultKey %lu, SetDefaultKeyId %lu", e1, e2, e3);
    SecureZeroMemory(pb, sizeof pb);
    SecureZeroMemory(gb, sizeof gb);
}
static void post_run(ADP *a)
{
    HANDLE hSvc, hSec;
    DOT11_MAC_ADDRESS peer;
    ULONG flags, status;
    DWORD e;
    BOOL ok;

    EnterCriticalSection(&g_cs);
    hSvc = a->h == t_h ? a->hSvc : NULL;
    hSec = a->hSec;
    memcpy(peer, a->peer, 6);
    LeaveCriticalSection(&g_cs);
    if (!hSvc)
        return;
    ok = drv_state(hSvc, &flags, &status, "post-association") == ERROR_SUCCESS && (flags & OBW_IHV_F_LINK) && (flags & OBW_IHV_F_IHV);
    if (ok && g_dummyKeys)
        dummy_keys(hSvc, &peer);
    e = g_api.Dot11ExtPostAssociateCompletion(hSvc, hSec, &peer, ok ? WLAN_REASON_CODE_SUCCESS : WLAN_REASON_CODE_MSMSEC_PSK_MISMATCH_SUSPECTED, ok ? ERROR_SUCCESS : ERROR_GEN_FAILURE);
    olog("PostAssociateCompletion(%s): %lu", ok ? "the firmware holds the keys: success" : "the driver has no link of ours", e);
}
static void need_key(ADP *a, const struct obw_ihv_event *ev)
{
    struct obw_ihv_secret s;
    HANDLE hSvc;
    char st[40];
    int found;

    ZeroMemory(&s, sizeof s);
    s.id = ev->id;
    s.ssidLen = ev->ssidLen;
    memcpy(s.ssid, ev->ssid, 32);
    found = lookup(&s, NULL);
    if (!found) {
        SecureZeroMemory(s.pmk, sizeof s.pmk);
        SecureZeroMemory(s.pass, sizeof s.pass);
        s.passLen = 0;
        s.kind = OBW_IHV_KIND_NONE;
    }
    olog("key request %u for \"%s\" (flags 0x%x): Windows' profile %s", ev->id, ssidtext(ev->ssid, ev->ssidLen, st), ev->flags,
         !found ? "has no key (none saved, or not a WPA2 / WPA3 personal one)" : s.kind == OBW_IHV_KIND_PASS ? "has a passphrase" : "has a raw key");
    EnterCriticalSection(&g_cs);
    hSvc = a->hSvc;
    LeaveCriticalSection(&g_cs);
    (void)drv_secret(hSvc, &s);
    SecureZeroMemory(&s, sizeof s);
}

static DWORD WINAPI worker(void *arg)
{
    ADP *a = &g_adp;
    LONG me = (LONG)(LONG_PTR)arg;

    while (me == g_workers) {
        JOB j;
        BOOL have = FALSE, late = FALSE;
        DWORD wait = INFINITE;
        ULONGLONG now;
        ULONG flags, status;
        char st[40];

        ZeroMemory(&j, sizeof j);
        EnterCriticalSection(&g_cs);
        if (g_jobTail != g_jobHead) {
            j = g_job[g_jobTail++ % ARRAYSIZE(g_job)];
            have = TRUE;
        }
        now = GetTickCount64();
        if (a->used && a->uiPending) {
            if (now >= a->uiDeadline) {
                late = TRUE;
                t_h = a->h;
            }
            else
                wait = (DWORD)(a->uiDeadline - now);
        }
        LeaveCriticalSection(&g_cs);
        if (g_stop)
            break;
        if (late) {
            ui_unanswered(a);
            pre_complete(a, WLAN_REASON_CODE_MSMSEC_UI_REQUEST_FAILURE, ERROR_TIMEOUT, "no answer from the key box in time");
        }
        if (!have) {
            if (!late)
                WaitForSingleObject(g_evt, wait);
            continue;
        }
        if (!a->used || j.h != a->h) /* nobody there any more, or a job of the instance before this one */
            continue;
        t_h = j.h;
        switch (j.type) {
        case J_HELLO:
            if (drv_state(a->hSvc, &flags, &status, "adapter start") == ERROR_SUCCESS) {
                struct obw_ihv_secret s;

                ZeroMemory(&s, sizeof s);
                olog("adapter start: %d key(s) of Windows' own profiles handed to the driver", lookup(&s, a->hSvc));
                SecureZeroMemory(&s, sizeof s);
            }
            break;
        case J_PRE:
            pre_start(a);
            break;
        case J_KEY:
            pre_finish(a);
            break;
        case J_UI_FAIL:
            ui_unanswered(a);
            pre_complete(a, j.reason, j.error, "the key box gave no key");
            break;
        case J_POST:
            post_run(a);
            break;
        case J_NEED:
            need_key(a, &j.ev);
            break;
        case J_RESULT:
            olog("driver result: \"%s\" %02x:%02x:%02x:%02x:%02x:%02x status %u stage %u flags 0x%x akm %u channel %u band %u", ssidtext(j.ev.ssid, j.ev.ssidLen, st),
                 j.ev.bssid[0], j.ev.bssid[1], j.ev.bssid[2], j.ev.bssid[3], j.ev.bssid[4], j.ev.bssid[5], j.ev.status, j.ev.stage, j.ev.flags, j.ev.akm, j.ev.chan, j.ev.band);
            if (j.ev.flags & OBW_IHV_F_IHV) {
                if (j.ev.status == 0)
                    key_note(j.ev.ssid, j.ev.ssidLen, K_OK);
                else if (j.ev.flags & OBW_IHV_R_KEY)
                    key_note(j.ev.ssid, j.ev.ssidLen, K_FAILED);
            }
            break;
        case J_RECON:
            reconnect(a, (j.ev.flags & OBW_IHV_R_LEFT) != 0);
            break;
        case J_CLEAR: {
            HANDLE hSvc;

            EnterCriticalSection(&g_cs);
            hSvc = a->used ? a->hSvc : NULL;
            LeaveCriticalSection(&g_cs);
            if (hSvc)
                (void)drv_simple(hSvc, OBW_IHV_CLEAR);
            break;
        }
        }
    }
    return 0;
}

/* ---- the handlers ---- */
/* the instance behind Windows' handle, NULL for one that is no longer served. Under g_cs, together with what is done to it: InitAdapter may replace it from another thread */
static ADP *adp(HANDLE h) { return g_adp.used && h == g_adp.h ? &g_adp : NULL; }
static BOOL served(HANDLE h)
{
    BOOL r;

    EnterCriticalSection(&g_cs);
    r = adp(h) != NULL;
    LeaveCriticalSection(&g_cs);
    return r;
}
static void ssid_of(const DOT11EXT_IHV_PROFILE_PARAMS *pp, UCHAR *ssid, ULONG *len)
{
    *len = 0;
    if (pp && pp->pSsidList && pp->pSsidList->ulCount && pp->pSsidList->SSIDs[0].uSSIDLength <= 32) {
        *len = pp->pSsidList->SSIDs[0].uSSIDLength;
        memcpy(ssid, pp->pSsidList->SSIDs[0].ucSSID, *len);
    }
}
/* what the list's access points offer, and a log line about the list's shape (which of the two entry layouts walked it to its end) */
static ULONG bss_scan(const DOT11_BSS_LIST *l, const char *who)
{
    ULONG net = 0, len = l ? l->uNumOfBytes : 0;
    u32 n = 0, end = 0;
    char hex[2 * 80 + 4];

    if (!l || !l->pucBuffer || !len) {
        olog("%s: no BSS list", who);
        return 0;
    }
    net = obw_ihv_bss_scan(l->pucBuffer, len, 1, &n, &end);
    if (end != len) {
        u32 n8 = 0, end8 = 0;
        ULONG net8 = obw_ihv_bss_scan(l->pucBuffer, len, 8, &n8, &end8);

        olog("%s: BSS list of %lu bytes: packed walk ends at %u after %u entries, aligned walk at %u after %u", who, len, end, n, end8, n8);
        if (end8 == len) {
            net = net8;
            n = n8;
        }
    }
    hexline(hex, sizeof hex, l->pucBuffer, len < 80 ? len : 80);
    olog("%s: BSS list %lu bytes, %u entries, offers 0x%lx; head %s", who, len, n, net, hex);
    return net;
}
static void frag_log(const char *who, const DOT11EXT_IHV_CONNECTIVITY_PROFILE *c, const DOT11EXT_IHV_SECURITY_PROFILE *s)
{
    size_t cl = 0, sl = 0;
    UCHAR blob[OBW_IHV_BLOB_MAX];
    int k = s && s->pszXmlFragmentIhvSecurity ? obw_ihv_sec_parse(s->pszXmlFragmentIhvSecurity, blob, sizeof blob) : -2;

    if (c && c->pszXmlFragmentIhvConnectivity)
        (void)StringCchLengthW(c->pszXmlFragmentIhvConnectivity, 8192, &cl);
    if (s && s->pszXmlFragmentIhvSecurity)
        (void)StringCchLengthW(s->pszXmlFragmentIhvSecurity, 8192, &sl);
    olog("%s: connectivity fragment %Iu chars, security fragment %Iu chars (%s, blob %d bytes), useMSOneX %d", who, cl, sl,
         k == -2 ? "none" : k == -1 ? "not ours" : "ours", k > 0 ? k : 0, s ? s->bUseMSOnex : -1);
}

static VOID WINAPI IhvDeinitService(VOID)
{
    olog("DeinitService");
    InterlockedExchange(&g_stop, 1);
    SetEvent(g_evt);
    if (g_thread) {
        if (WaitForSingleObject(g_thread, 3000) != WAIT_OBJECT_0) { /* it is in a call of the WLAN service or the driver. Windows may unload this DLL now: the thread must not come back into nothing */
            HMODULE m = NULL;

            (void)GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, (LPCWSTR)worker, &m);
            olog("DeinitService: the worker is still in a call: the module stays loaded (%p)", m);
        }
        CloseHandle(g_thread);
        g_thread = NULL;
    }
    EnterCriticalSection(&g_cs);
    session_wipe(&g_adp);
    SecureZeroMemory(&g_adp, sizeof g_adp);
    LeaveCriticalSection(&g_cs);
}
static DWORD WINAPI IhvInitAdapter(PDOT11_ADAPTER ad, HANDLE hSvc, PHANDLE ph)
{
    ADP *a = &g_adp;
    HANDLE h;

    olog("InitAdapter: {%08lx-%04x-%04x-%02x%02x-...} \"%ls\" op mode 0x%lx, service handle %p%s", ad->gAdapterId.Data1, ad->gAdapterId.Data2, ad->gAdapterId.Data3,
         ad->gAdapterId.Data4[0], ad->gAdapterId.Data4[1], ad->pszDescription ? ad->pszDescription : L"", ad->Dot11CurrentOpMode.uCurrentOpMode, hSvc,
         a->used ? " (the device restarts: this instance takes over from the one before)" : "");
    EnterCriticalSection(&g_cs);
    session_wipe(a);
    SecureZeroMemory(a, sizeof *a);
    a->h = (HANDLE)(0x0b0000 + 16 * ++g_instances);
    a->hSvc = hSvc;
    a->id = ad->gAdapterId;
    a->used = TRUE;
    h = a->h;
    LeaveCriticalSection(&g_cs);
    *ph = h;
    job(J_HELLO, h, NULL, 0, 0);
    return ERROR_SUCCESS;
}
static VOID WINAPI IhvDeinitAdapter(HANDLE h)
{
    ADP *a;

    EnterCriticalSection(&g_cs);
    a = adp(h);
    if (a) {
        session_wipe(a);
        SecureZeroMemory(a, sizeof *a);
    }
    LeaveCriticalSection(&g_cs);
    olog("DeinitAdapter %p%s", h, a ? "" : " (not the one that is served: nothing to do)");
}
static DWORD WINAPI IhvPerformPreAssociate(HANDLE h, HANDLE hConn, PDOT11EXT_IHV_PROFILE_PARAMS pp, PDOT11EXT_IHV_CONNECTIVITY_PROFILE c, PDOT11EXT_IHV_SECURITY_PROFILE s,
                                           PDOT11_BSS_LIST bl, PDWORD reason)
{
    ADP *a;
    UCHAR ssid[32], blob[OBW_IHV_BLOB_MAX];
    ULONG sl, net;
    char st[40];
    int k;

    *reason = WLAN_REASON_CODE_SUCCESS;
    ssid_of(pp, ssid, &sl);
    olog("PerformPreAssociate: adapter %p session %p ssid \"%s\" bss type %d, Microsoft settings %s", h, hConn, ssidtext(ssid, sl, st), pp ? (int)pp->BssType : -1,
         pp && pp->pMSSecuritySettings ? "present" : "none");
    if (pp && pp->pMSSecuritySettings)
        olog("PerformPreAssociate: Microsoft auth %d cipher %d 802.1X %d", pp->pMSSecuritySettings->dot11AuthAlgorithm, pp->pMSSecuritySettings->dot11CipherAlgorithm,
             pp->pMSSecuritySettings->fOneXEnabled);
    frag_log("PerformPreAssociate", c, s);
    net = bss_scan(bl, "PerformPreAssociate");
    k = s && s->pszXmlFragmentIhvSecurity ? obw_ihv_sec_parse(s->pszXmlFragmentIhvSecurity, blob, sizeof blob) : -1;
    EnterCriticalSection(&g_cs);
    a = adp(h);
    if (!a || !sl || k < 0) {
        LeaveCriticalSection(&g_cs);
        *reason = WLAN_REASON_CODE_IHV_SECURITY_NOT_SUPPORTED;
        olog("PerformPreAssociate: refused (%s)", !a ? "not the adapter that is served" : !sl ? "no SSID" : "no security fragment of ours");
        SecureZeroMemory(blob, sizeof blob);
        return ERROR_NOT_SUPPORTED;
    }
    if (a->prePending)
        olog("PerformPreAssociate: the session %p before this one never completed: dropped", a->hConn);
    session_wipe(a);
    a->hConn = hConn;
    a->prePending = TRUE;
    a->ssidLen = sl;
    memcpy(a->ssid, ssid, 32);
    a->net = net;
    a->blobLen = (ULONG)k;
    memcpy(a->blob, blob, sizeof blob);
    LeaveCriticalSection(&g_cs);
    job(J_PRE, h, NULL, 0, 0);
    return ERROR_SUCCESS; /* Dot11ExtPreAssociateCompletion follows from the worker */
}
static DWORD WINAPI IhvAdapterReset(HANDLE h)
{
    ADP *a;

    olog("AdapterReset %p", h);
    EnterCriticalSection(&g_cs);
    a = adp(h);
    if (a) {
        a->prePending = FALSE;
        session_wipe(a);
    }
    LeaveCriticalSection(&g_cs);
    if (a)
        job(J_CLEAR, h, NULL, 0, 0);
    return ERROR_SUCCESS;
}
static DWORD WINAPI IhvPerformPostAssociate(HANDLE h, HANDLE hSec, PDOT11_PORT_STATE ps, ULONG n, PDOT11_ASSOCIATION_COMPLETION_PARAMETERS ap)
{
    ADP *a;

    olog("PerformPostAssociate: adapter %p security session %p peer %02x:%02x:%02x:%02x:%02x:%02x port session %lu controlled %d authorized %d; association: %lu bytes, "
         "status %lu, auth %d unicast %d multicast %d",
         h, hSec, ps->PeerMacAddress[0], ps->PeerMacAddress[1], ps->PeerMacAddress[2], ps->PeerMacAddress[3], ps->PeerMacAddress[4], ps->PeerMacAddress[5],
         ps->uSessionId, ps->bPortControlled, ps->bPortAuthorized, n, ap && n >= sizeof *ap ? ap->uStatus : 0xffffffff, ap && n >= sizeof *ap ? (int)ap->AuthAlgo : -1,
         ap && n >= sizeof *ap ? (int)ap->UnicastCipher : -1, ap && n >= sizeof *ap ? (int)ap->MulticastCipher : -1);
    EnterCriticalSection(&g_cs);
    a = adp(h);
    if (a) {
        a->hSec = hSec;
        memcpy(a->peer, ps->PeerMacAddress, 6);
    }
    LeaveCriticalSection(&g_cs);
    if (!a)
        return ERROR_NOT_SUPPORTED;
    job(J_POST, h, NULL, 0, 0);
    return ERROR_SUCCESS; /* Dot11ExtPostAssociateCompletion follows from the worker */
}
static DWORD WINAPI IhvStopPostAssociate(HANDLE h, PDOT11_MAC_ADDRESS peer, DOT11_ASSOC_STATUS status)
{
    olog("StopPostAssociate: adapter %p peer %02x:%02x:%02x:%02x:%02x:%02x status 0x%lx", h, (*peer)[0], (*peer)[1], (*peer)[2], (*peer)[3], (*peer)[4], (*peer)[5], status);
    if (served(h))
        job(J_CLEAR, h, NULL, 0, 0);
    return ERROR_SUCCESS;
}
static DWORD WINAPI IhvValidateProfile(HANDLE h, PDOT11EXT_IHV_PROFILE_PARAMS pp, PDOT11EXT_IHV_CONNECTIVITY_PROFILE c, PDOT11EXT_IHV_SECURITY_PROFILE s, PDWORD reason)
{
    UCHAR ssid[32], blob[OBW_IHV_BLOB_MAX];
    ULONG sl;
    char st[40];
    int k = s && s->pszXmlFragmentIhvSecurity ? obw_ihv_sec_parse(s->pszXmlFragmentIhvSecurity, blob, sizeof blob) : 0;

    ssid_of(pp, ssid, &sl);
    olog("ValidateProfile: adapter %p ssid \"%s\"", h, ssidtext(ssid, sl, st));
    frag_log("ValidateProfile", c, s);
    SecureZeroMemory(blob, sizeof blob);
    *reason = k < 0 ? WLAN_REASON_CODE_IHV_SECURITY_NOT_SUPPORTED : WLAN_REASON_CODE_SUCCESS;
    return k < 0 ? ERROR_INVALID_PARAMETER : ERROR_SUCCESS; /* the shape only: the blob is opened when it is used */
}
static DWORD WINAPI IhvPerformCapabilityMatch(HANDLE h, PDOT11EXT_IHV_PROFILE_PARAMS pp, PDOT11EXT_IHV_CONNECTIVITY_PROFILE c, PDOT11EXT_IHV_SECURITY_PROFILE s,
                                              PDOT11_BSS_LIST bl, PDWORD reason)
{
    UCHAR ssid[32];
    ULONG sl, net;
    char st[40];
    BOOL ok;

    ssid_of(pp, ssid, &sl);
    olog("PerformCapabilityMatch: adapter %p ssid \"%s\"", h, ssidtext(ssid, sl, st));
    frag_log("PerformCapabilityMatch", c, s);
    net = bss_scan(bl, "PerformCapabilityMatch");
    ok = !bl || !bl->uNumOfBytes || (net & (OBW_IHV_NET_PSK | OBW_IHV_NET_SAE));
    *reason = ok ? WLAN_REASON_CODE_SUCCESS : WLAN_REASON_CODE_NETWORK_NOT_COMPATIBLE;
    olog("PerformCapabilityMatch: %s", ok ? "match" : "no access point with a PSK or SAE AKM");
    return ok ? ERROR_SUCCESS : ERROR_NOT_SUPPORTED;
}
static DWORD WINAPI IhvCreateDiscoveryProfiles(HANDLE h, BOOL insecure, PDOT11EXT_IHV_PROFILE_PARAMS pp, PDOT11_BSS_LIST bl, PDOT11EXT_IHV_DISCOVERY_PROFILE_LIST out,
                                               PDWORD reason)
{
    static WCHAR sec[OBW_IHV_FRAG_MAX];
    WCHAR conn[sizeof OBW_IHV_CONN_FRAG];
    DOT11EXT_IHV_DISCOVERY_PROFILE *p = NULL;
    WCHAR *pc = NULL, *ps = NULL;
    UCHAR ssid[32];
    ULONG sl, net, cl, sn;
    char st[40];

    ssid_of(pp, ssid, &sl);
    olog("CreateDiscoveryProfiles: adapter %p insecure %d ssid \"%s\", Microsoft settings %s", h, insecure, ssidtext(ssid, sl, st),
         pp && pp->pMSSecuritySettings ? "present" : "none");
    net = bss_scan(bl, "CreateDiscoveryProfiles");
    *reason = WLAN_REASON_CODE_SUCCESS;
    out->dwCount = 0;
    out->pIhvDiscoveryProfiles = NULL;
    knobs();
    if (insecure || !(net & (OBW_IHV_NET_PSK | OBW_IHV_NET_SAE))) {
        olog("CreateDiscoveryProfiles: none (an open network, or no PSK / SAE AKM)");
        return ERROR_SUCCESS;
    }
    cl = obw_ihv_conn_frag(conn);
    EnterCriticalSection(&g_cs); /* the static buffer */
    sn = obw_ihv_sec_frag(sec, NULL, 0);
    if (g_api.Dot11ExtAllocateBuffer(sizeof *p, (LPVOID *)&p) == ERROR_SUCCESS && p && g_api.Dot11ExtAllocateBuffer((cl + 1) * sizeof(WCHAR), (LPVOID *)&pc) == ERROR_SUCCESS &&
        pc && g_api.Dot11ExtAllocateBuffer((sn + 1) * sizeof(WCHAR), (LPVOID *)&ps) == ERROR_SUCCESS && ps) {
        memcpy(pc, conn, (cl + 1) * sizeof(WCHAR));
        memcpy(ps, sec, (sn + 1) * sizeof(WCHAR));
        p->IhvConnectivityProfile.pszXmlFragmentIhvConnectivity = pc;
        p->IhvSecurityProfile.pszXmlFragmentIhvSecurity = ps;
        p->IhvSecurityProfile.bUseMSOnex = FALSE;
        out->dwCount = 1;
        out->pIhvDiscoveryProfiles = p;
    } else {
        g_api.Dot11ExtFreeBuffer(ps);
        g_api.Dot11ExtFreeBuffer(pc);
        g_api.Dot11ExtFreeBuffer(p);
    }
    LeaveCriticalSection(&g_cs);
    olog("CreateDiscoveryProfiles: %lu profile(s) with our security", out->dwCount);
    return out->dwCount ? ERROR_SUCCESS : ERROR_NOT_ENOUGH_MEMORY;
}
static DWORD WINAPI IhvProcessSessionChange(ULONG type, PWTSSESSION_NOTIFICATION n)
{
    olog("ProcessSessionChange: event %lu session %lu", type, n ? n->dwSessionId : 0xffffffff);
    return ERROR_SUCCESS;
}
static DWORD WINAPI IhvReceiveIndication(HANDLE h, DOT11EXT_IHV_INDICATION_TYPE type, ULONG len, LPVOID buf)
{
    struct obw_ihv_event ev;

    if (type != IndicationTypeNicSpecificNotification) {
        if (type != IndicationTypeLinkQuality)
            olog("ReceiveIndication: adapter %p type %d, %lu bytes", h, type, len);
        return ERROR_SUCCESS;
    }
    if (!served(h) || !buf || !obw_ihv_get_event((const UCHAR *)buf, len, &ev)) {
        char hex[2 * 24 + 4];

        hexline(hex, sizeof hex, (const UCHAR *)buf, buf ? (len < 24 ? len : 24) : 0);
        olog("ReceiveIndication: adapter %p, a driver notification of %lu bytes that is not ours: %s", h, len, hex);
        return ERROR_SUCCESS;
    }
    olog("ReceiveIndication: driver event 0x%x, %lu bytes", ev.code, len);
    job(ev.code == OBW_IHV_EV_NEED_KEY ? J_NEED : ev.code == OBW_IHV_EV_RECONNECT ? J_RECON : J_RESULT, h, &ev, 0, 0);
    return ERROR_SUCCESS;
}
static DWORD WINAPI IhvReceivePacket(HANDLE h, DWORD len, LPVOID buf)
{
    UNREFERENCED_PARAMETER(buf);
    olog("ReceivePacket: adapter %p, %lu bytes (not used)", h, len);
    return ERROR_SUCCESS;
}
static DWORD WINAPI IhvSendPacketCompletion(HANDLE h)
{
    olog("SendPacketCompletion %p (not used)", h);
    return ERROR_SUCCESS;
}
static DWORD WINAPI IhvIsUIRequestPending(GUID g, PBOOL pending)
{
    EnterCriticalSection(&g_cs);
    *pending = g_adp.used && g_adp.uiPending && IsEqualGUID(&g, &g_adp.uiGuid);
    LeaveCriticalSection(&g_cs);
    olog("IsUIRequestPending {%08lx-...}: %d", g.Data1, *pending);
    return ERROR_SUCCESS;
}
static DWORD WINAPI IhvProcessUIResponse(GUID g, DWORD n, LPVOID buf)
{
    ADP *a = &g_adp;
    HANDLE h;
    UCHAR key[64];
    int kl = 0;
    BOOL ours;

    EnterCriticalSection(&g_cs);
    ours = a->used && a->uiPending && IsEqualGUID(&g, &a->uiGuid);
    h = a->h;
    if (ours)
        a->uiPending = FALSE;
    LeaveCriticalSection(&g_cs);
    olog("ProcessUIResponse {%08lx-...}: %lu bytes, %s", g.Data1, n, ours ? "the answer to our request" : "no request of ours is open");
    if (!ours)
        return ERROR_INVALID_STATE;
    if (buf && n >= 2 && n <= 1024) {
        const WCHAR *w = (const WCHAR *)buf;
        int cch = (int)(n / sizeof(WCHAR));

        while (cch && w[cch - 1] == 0)
            cch--;
        kl = cch ? WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w, cch, (char *)key, sizeof key, NULL, NULL) : 0;
    }
    if (kl <= 0) {
        job(J_UI_FAIL, h, NULL, n ? WLAN_REASON_CODE_MSMSEC_PSK_MISMATCH_SUSPECTED : WLAN_REASON_CODE_USER_CANCELLED, n ? ERROR_INVALID_PASSWORD : ERROR_CANCELLED);
        return ERROR_SUCCESS;
    }
    EnterCriticalSection(&g_cs);
    if (a->h == h) {
        memcpy(a->key, key, (size_t)kl);
        a->keyLen = (ULONG)kl;
        a->keyFromUi = TRUE;
    }
    LeaveCriticalSection(&g_cs);
    SecureZeroMemory(key, sizeof key);
    job(J_KEY, h, NULL, 0, 0);
    return ERROR_SUCCESS;
}
static DWORD WINAPI IhvQueryUIRequest(HANDLE h, DOT11EXT_IHV_CONNECTION_PHASE phase, PDOT11EXT_IHV_UI_REQUEST *pp)
{
    ADP *a;
    DOT11EXT_IHV_UI_REQUEST *r = NULL;
    BYTE *payload = NULL;
    BOOL pending;
    GUID g;

    *pp = NULL;
    ZeroMemory(&g, sizeof g);
    EnterCriticalSection(&g_cs);
    a = adp(h);
    pending = a && a->uiPending;
    if (pending)
        g = a->uiGuid;
    LeaveCriticalSection(&g_cs);
    olog("QueryUIRequest: adapter %p phase %d: %s", h, phase, pending ? "our key request is open" : "nothing open");
    if (!pending)
        return ERROR_NOT_FOUND;
    if (g_api.Dot11ExtAllocateBuffer(sizeof *r, (LPVOID *)&r) != ERROR_SUCCESS || !r || g_api.Dot11ExtAllocateBuffer(16, (LPVOID *)&payload) != ERROR_SUCCESS || !payload) {
        g_api.Dot11ExtFreeBuffer(r);
        return ERROR_NOT_ENOUGH_MEMORY;
    }
    ZeroMemory(r, sizeof *r);
    r->dwSessionId = WTSGetActiveConsoleSessionId();
    r->guidUIRequest = g;
    r->dwByteCount = obw_ihv_ui_payload(payload);
    r->pvUIRequest = payload;
    *pp = r;
    return ERROR_SUCCESS;
}
static DWORD WINAPI IhvOnexIndicateResult(HANDLE h, DOT11_MSONEX_RESULT res, PDOT11_MSONEX_RESULT_PARAMS p)
{
    olog("OnexIndicateResult: adapter %p result %d, keys %lu / %lu bytes (802.1X is not done here)", h, res, p ? p->dwMPPESendKeyLen : 0, p ? p->dwMPPERecvKeyLen : 0);
    return ERROR_SUCCESS;
}
static DWORD WINAPI IhvControl(HANDLE h, DWORD inLen, PBYTE in, DWORD outLen, PBYTE out, PDWORD ret)
{
    UNREFERENCED_PARAMETER(in);
    UNREFERENCED_PARAMETER(out);
    olog("Control: adapter %p in %lu out %lu (not supported)", h, inLen, outLen);
    *ret = 0;
    return ERROR_NOT_SUPPORTED;
}

DWORD WINAPI Dot11ExtIhvGetVersionInfo(PDOT11_IHV_VERSION_INFO v)
{
    v->dwVerMin = 0;
    v->dwVerMax = 0;
    return ERROR_SUCCESS;
}
DWORD WINAPI Dot11ExtIhvInitService(DWORD ver, PDOT11EXT_APIS api, LPVOID reserved, PDOT11EXT_IHV_HANDLERS hd)
{
    static LONG once;
    WCHAR user[64] = L"?";
    DWORD ul = ARRAYSIZE(user);

    UNREFERENCED_PARAMETER(reserved);
    if (InterlockedCompareExchange(&once, 1, 0) == 0) {
        InitializeCriticalSection(&g_cs);
        InitializeCriticalSection(&g_logCs);
        g_evt = CreateEventW(NULL, FALSE, FALSE, NULL);
    }
    knobs();
    (void)GetUserNameW(user, &ul);
    olog("obwlanihv " OBWI_VERSION ": InitService version %lu, process %lu, account \"%ls\", Mode %lu", ver, GetCurrentProcessId(), user, g_mode);
    if (!g_evt)
        return ERROR_NOT_ENOUGH_MEMORY;
    g_api = *api;
    ZeroMemory(hd, sizeof *hd);
    hd->Dot11ExtIhvDeinitService = IhvDeinitService;
    hd->Dot11ExtIhvInitAdapter = IhvInitAdapter;
    hd->Dot11ExtIhvDeinitAdapter = IhvDeinitAdapter;
    hd->Dot11ExtIhvPerformPreAssociate = IhvPerformPreAssociate;
    hd->Dot11ExtIhvAdapterReset = IhvAdapterReset;
    hd->Dot11ExtIhvPerformPostAssociate = IhvPerformPostAssociate;
    hd->Dot11ExtIhvStopPostAssociate = IhvStopPostAssociate;
    hd->Dot11ExtIhvValidateProfile = IhvValidateProfile;
    hd->Dot11ExtIhvPerformCapabilityMatch = IhvPerformCapabilityMatch;
    hd->Dot11ExtIhvCreateDiscoveryProfiles = IhvCreateDiscoveryProfiles;
    hd->Dot11ExtIhvProcessSessionChange = IhvProcessSessionChange;
    hd->Dot11ExtIhvReceiveIndication = IhvReceiveIndication;
    hd->Dot11ExtIhvReceivePacket = IhvReceivePacket;
    hd->Dot11ExtIhvSendPacketCompletion = IhvSendPacketCompletion;
    hd->Dot11ExtIhvIsUIRequestPending = IhvIsUIRequestPending;
    hd->Dot11ExtIhvProcessUIResponse = IhvProcessUIResponse;
    hd->Dot11ExtIhvQueryUIRequest = IhvQueryUIRequest;
    hd->Dot11ExtIhvOnexIndicateResult = IhvOnexIndicateResult;
    hd->Dot11ExtIhvControl = IhvControl;
    InterlockedExchange(&g_stop, 0);
    if (!g_thread)
        g_thread = CreateThread(NULL, 0, worker, (LPVOID)(LONG_PTR)InterlockedIncrement(&g_workers), 0, NULL);
    return g_thread ? ERROR_SUCCESS : ERROR_NOT_ENOUGH_MEMORY;
}
