// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* obwlanihv.dll against a fake of what wlanext.exe gives it (the DOT11EXT_APIS) and a fake driver behind Dot11ExtNicSpecificExtension. Windows only: built for
 * the build VM's own architecture and run there by tools/win/test-obwlanihv.sh. Checks the flows of ihv/obwlanihv.c's head comment: discovery profile, the key
 * box request and its answer, PBKDF2 (the IEEE 802.11 test vector: "password" / "IEEE"), the algorithms, the protected blob in the profile fragment and its
 * reuse without a prompt, post-association, the re-prompt after a failed handshake, the stored key after failures and after an unanswered prompt, the answer to
 * NEED_KEY, the reconnect event, a refused fragment. No real key is involved. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wlanapi.h>
#include <wlanihv.h>
#include <stdio.h>
#include "obwlan_ihv.h" /* -I win/network/obwlan-n1/core */

static DOT11EXT_IHV_HANDLERS H;
static HANDLE evPre, evPost, evUi, evSecret, evElse, nicSvc; /* nicSvc: the service handle the driver was last asked through */
static GUID uiGuid;
static DWORD uiCount, preReason, preError, postReason, postError, auth, uni, multi, clears, profSets, uiBytes, uiClsidZero;
static struct obw_ihv_secret lastSecret;
static WCHAR savedSec[OBW_IHV_FRAG_MAX], savedConn[256];
static ULONG drvFlags = OBW_IHV_F_LINK | OBW_IHV_F_IHV;
static int fails;

#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

static DWORD WINAPI fAlloc(DWORD n, LPVOID *p) { *p = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, n); return *p ? 0 : ERROR_NOT_ENOUGH_MEMORY; }
static VOID WINAPI fFree(LPVOID p) { if (p) HeapFree(GetProcessHeap(), 0, p); }
static DWORD WINAPI fSetProfile(HANDLE h, HANDLE c, PDOT11EXT_IHV_CONNECTIVITY_PROFILE cp, PDOT11EXT_IHV_SECURITY_PROFILE sp)
{
    (void)h; (void)c;
    profSets++;
    if (cp && cp->pszXmlFragmentIhvConnectivity) lstrcpynW(savedConn, cp->pszXmlFragmentIhvConnectivity, ARRAYSIZE(savedConn));
    if (sp && sp->pszXmlFragmentIhvSecurity) lstrcpynW(savedSec, sp->pszXmlFragmentIhvSecurity, ARRAYSIZE(savedSec));
    return 0;
}
static DWORD WINAPI fSendUi(HANDLE h, PDOT11EXT_IHV_UI_REQUEST r)
{
    static const GUID zero;
    (void)h;
    uiGuid = r->guidUIRequest;
    uiBytes = r->dwByteCount;
    uiClsidZero = !memcmp(&r->UIPageClsid, &zero, sizeof zero) && r->dwByteCount == 16 && ((DWORD *)r->pvUIRequest)[1] == 0 && ((DWORD *)r->pvUIRequest)[2] == 4 && ((DWORD *)r->pvUIRequest)[3] == 0;
    uiCount++;
    SetEvent(evUi);
    return 0;
}
static DWORD WINAPI fPre(HANDLE h, HANDLE c, DWORD reason, DWORD err) { (void)h; (void)c; preReason = reason; preError = err; SetEvent(evPre); return 0; }
static DWORD WINAPI fPost(HANDLE h, HANDLE s, PDOT11_MAC_ADDRESS p, DWORD reason, DWORD err) { (void)h; (void)s; (void)p; postReason = reason; postError = err; SetEvent(evPost); return 0; }
static DWORD WINAPI fAuth(HANDLE h, DWORD a) { (void)h; auth = a; return 0; }
static DWORD WINAPI fUni(HANDLE h, DWORD a) { (void)h; uni = a; return 0; }
static DWORD WINAPI fMulti(HANDLE h, DWORD a) { (void)h; multi = a; return 0; }
static DWORD WINAPI fNic(HANDLE h, DWORD inLen, LPVOID in, DWORD *outLen, LPVOID out)
{
    const u8 *m = (const u8 *)in;
    u8 *o = (u8 *)out;
    u32 code = obw_ihv_code(m, inLen);

    nicSvc = h;
    if (inLen < OBW_IHV_REQ_MIN) { printf("FAIL: a request of %lu bytes is shorter than OBW_IHV_REQ_MIN\n", inLen); fails++; }
    if (code == OBW_IHV_STATE && *outLen >= OBW_IHV_STATE_LEN) {
        memset(o, 0, OBW_IHV_STATE_LEN);
        obw_ihv_put_reply(o, code, 0);
        obw_p32(o + 12, 0x600);
        obw_p32(o + 20, drvFlags);
        *outLen = OBW_IHV_STATE_LEN;
    } else if (code == OBW_IHV_SECRET) {
        *outLen = obw_ihv_put_reply(o, code, obw_ihv_get_secret(m, inLen, &lastSecret) ? 0 : OBW_IHV_ST_BAD);
        SetEvent(evSecret);
    } else if (code == OBW_IHV_CLEAR) {
        clears++;
        *outLen = obw_ihv_put_reply(o, code, 0);
    } else if (code == OBW_IHV_ELSEWHERE) {
        *outLen = obw_ihv_put_reply(o, code, 0);
        SetEvent(evElse);
    } else
        return ERROR_INVALID_PARAMETER;
    return 0;
}

static ULONG bss_list(UCHAR *b, const UCHAR *ies, ULONG n)
{
    memset(b, 0, OBW_IHV_BSS_HDR);
    obw_p32(b + 60, n);
    memcpy(b + OBW_IHV_BSS_HDR, ies, n);
    return OBW_IHV_BSS_HDR + n;
}
static int waitev(HANDLE e, DWORD ms) { return WaitForSingleObject(e, ms) == WAIT_OBJECT_0; }
/* the old instance goes from another thread, at the moment the new one comes */
static struct { VOID (WINAPI *deinit)(HANDLE); HANDLE h; volatile LONG go, done, stop; } g_race;
static DWORD WINAPI race(LPVOID arg)
{
    (void)arg;
    for (;;) {
        while (!g_race.go)
            if (g_race.stop)
                return 0;
        g_race.deinit(g_race.h);
        g_race.go = 0;
        InterlockedExchange(&g_race.done, 1);
    }
}
/* the driver's RESULT for the network "IEEE" */
static void result(HANDLE ad, u32 status)
{
    struct obw_ihv_event ev;
    UCHAR b[128];

    ZeroMemory(&ev, sizeof ev);
    ev.code = OBW_IHV_EV_RESULT;
    ev.status = status;
    ev.stage = status ? OBW_IHV_STAGE_4WAY : OBW_IHV_STAGE_UP;
    ev.flags = OBW_IHV_F_IHV | (status ? OBW_IHV_R_KEY : 0u);
    ev.ssidLen = 4;
    memcpy(ev.ssid, "IEEE", 4);
    CHECK(H.Dot11ExtIhvReceiveIndication(ad, IndicationTypeNicSpecificNotification, obw_ihv_put_event(b, &ev), b) == 0);
}

int main(void)
{
    static const UCHAR trans[] = {0, 4, 'I', 'E', 'E', 'E', 0x30, 24, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4, 2, 0, 0, 0x0f, 0xac, 2, 0, 0x0f, 0xac, 8, 0x80, 0};
    static const UCHAR pskonly[] = {0, 4, 'I', 'E', 'E', 'E', 0x30, 20, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 2, 0, 0};
    static const UCHAR openies[] = {0, 4, 'I', 'E', 'E', 'E', 1, 1, 0x82};
    static const UCHAR vec[32] = {0xf4, 0x2c, 0x6f, 0xc5, 0x2d, 0xf0, 0xeb, 0xef, 0x9e, 0xbb, 0x4b, 0x90, 0xb3, 0x8a, 0x5f, 0x90,
                                  0x2e, 0x83, 0xfe, 0x1b, 0x13, 0x5a, 0x70, 0xe2, 0x3a, 0xed, 0x76, 0x2e, 0x97, 0x10, 0xa1, 0x2e};
    DOT11EXT_APIS api;
    DOT11_IHV_VERSION_INFO vi = {9, 9};
    DOT11_ADAPTER ad;
    DOT11EXT_IHV_PROFILE_PARAMS pp;
    DOT11EXT_IHV_SSID_LIST sl;
    DOT11EXT_IHV_DISCOVERY_PROFILE_LIST dl;
    DOT11EXT_IHV_CONNECTIVITY_PROFILE cp;
    DOT11EXT_IHV_SECURITY_PROFILE sp;
    DOT11_BSS_LIST bl;
    DOT11_PORT_STATE ps;
    DOT11_ASSOCIATION_COMPLETION_PARAMETERS acp;
    DOT11_MAC_ADDRESS peer = {2, 1, 2, 3, 4, 5};
    PDOT11EXT_IHV_UI_REQUEST q = NULL;
    struct obw_ihv_event ev;
    UCHAR list[512], evb[128];
    HANDLE hAd = NULL;
    HMODULE dll = LoadLibraryW(L"obwlanihv.dll");
    DOT11EXTIHV_GET_VERSION_INFO getver;
    DOT11EXTIHV_INIT_SERVICE init;
    DWORD reason = 99, e;
    BOOL pend = FALSE;
    WCHAR other[] = L"<x xmlns=\"urn:other\"/>";

    if (!dll) { printf("FAIL: LoadLibrary %lu\n", GetLastError()); return 1; }
    getver = (DOT11EXTIHV_GET_VERSION_INFO)GetProcAddress(dll, IHV_VERSION_FUNCTION_NAME);
    init = (DOT11EXTIHV_INIT_SERVICE)GetProcAddress(dll, IHV_INIT_FUNCTION_NAME);
    if (!getver || !init) { printf("FAIL: exports\n"); return 1; }
    evPre = CreateEventW(NULL, FALSE, FALSE, NULL);
    evPost = CreateEventW(NULL, FALSE, FALSE, NULL);
    evUi = CreateEventW(NULL, FALSE, FALSE, NULL);
    evSecret = CreateEventW(NULL, FALSE, FALSE, NULL);
    evElse = CreateEventW(NULL, FALSE, FALSE, NULL);
    CHECK(getver(&vi) == 0 && vi.dwVerMin == 0);
    ZeroMemory(&api, sizeof api);
    api.Dot11ExtAllocateBuffer = fAlloc;
    api.Dot11ExtFreeBuffer = fFree;
    api.Dot11ExtSetCurrentProfile = fSetProfile;
    api.Dot11ExtSendUIRequest = fSendUi;
    api.Dot11ExtPreAssociateCompletion = fPre;
    api.Dot11ExtPostAssociateCompletion = fPost;
    api.Dot11ExtSetAuthAlgorithm = fAuth;
    api.Dot11ExtSetUnicastCipherAlgorithm = fUni;
    api.Dot11ExtSetMulticastCipherAlgorithm = fMulti;
    api.Dot11ExtNicSpecificExtension = fNic;
    CHECK(init(0, &api, NULL, &H) == 0 && H.Dot11ExtIhvInitAdapter && H.Dot11ExtIhvControl);
    ZeroMemory(&ad, sizeof ad);
    ad.pszDescription = L"harness";
    CHECK(H.Dot11ExtIhvInitAdapter(&ad, (HANDLE)0x1234, &hAd) == 0 && hAd);

    ZeroMemory(&pp, sizeof pp);
    ZeroMemory(&sl, sizeof sl);
    sl.ulCount = 1;
    sl.SSIDs[0].uSSIDLength = 4;
    memcpy(sl.SSIDs[0].ucSSID, "IEEE", 4);
    pp.pSsidList = &sl;
    pp.BssType = dot11_BSS_type_infrastructure;

    /* discovery: nothing for an open network, one profile for a personal one */
    bl.pucBuffer = list;
    bl.uNumOfBytes = bss_list(list, openies, sizeof openies);
    CHECK(H.Dot11ExtIhvCreateDiscoveryProfiles(hAd, FALSE, &pp, &bl, &dl, &reason) == 0 && dl.dwCount == 0);
    CHECK(H.Dot11ExtIhvPerformCapabilityMatch(hAd, &pp, NULL, NULL, &bl, &reason) != 0);
    bl.uNumOfBytes = bss_list(list, trans, sizeof trans);
    CHECK(H.Dot11ExtIhvCreateDiscoveryProfiles(hAd, TRUE, &pp, &bl, &dl, &reason) == 0 && dl.dwCount == 0);
    CHECK(H.Dot11ExtIhvCreateDiscoveryProfiles(hAd, FALSE, &pp, &bl, &dl, &reason) == 0 && dl.dwCount == 1 && reason == 0);
    if (dl.dwCount != 1) { printf("FAIL: no discovery profile, stopping\n"); return 1; }
    cp = dl.pIhvDiscoveryProfiles[0].IhvConnectivityProfile;
    sp = dl.pIhvDiscoveryProfiles[0].IhvSecurityProfile;
    CHECK(cp.pszXmlFragmentIhvConnectivity && sp.pszXmlFragmentIhvSecurity && !sp.bUseMSOnex);
    CHECK(H.Dot11ExtIhvValidateProfile(hAd, &pp, &cp, &sp, &reason) == 0 && reason == 0);
    CHECK(H.Dot11ExtIhvPerformCapabilityMatch(hAd, &pp, &cp, &sp, &bl, &reason) == 0);

    /* first connect: the key box, then the key at the driver */
    CHECK(H.Dot11ExtIhvQueryUIRequest(hAd, connection_phase_any, &q) != 0 && q == NULL);
    CHECK(H.Dot11ExtIhvPerformPreAssociate(hAd, (HANDLE)0x77, &pp, &cp, &sp, &bl, &reason) == 0);
    CHECK(waitev(evUi, 5000) && uiCount == 1 && uiClsidZero);
    CHECK(H.Dot11ExtIhvIsUIRequestPending(uiGuid, &pend) == 0 && pend);
    CHECK(H.Dot11ExtIhvQueryUIRequest(hAd, connection_phase_any, &q) == 0 && q && q->dwByteCount == 16 && IsEqualGUID(&q->guidUIRequest, &uiGuid));
    CHECK(H.Dot11ExtIhvProcessUIResponse(uiGuid, 16, L"password") == 0);
    CHECK(waitev(evPre, 20000) && preReason == 0 && preError == 0);
    CHECK(lastSecret.id == 0 && lastSecret.kind == OBW_IHV_KIND_PASS && lastSecret.ssidLen == 4 && lastSecret.passLen == 8 && !memcmp(lastSecret.pass, "password", 8));
    CHECK(!memcmp(lastSecret.pmk, vec, 32));
    CHECK(auth == DOT11_AUTH_ALGO_WPA3_SAE && uni == DOT11_CIPHER_ALGO_CCMP && multi == DOT11_CIPHER_ALGO_CCMP);
    CHECK(profSets == 1 && wcsstr(savedSec, L"<key>") && !wcsstr(savedSec, L"password") && wcsstr(savedConn, L"obwConnectivity"));
    CHECK(H.Dot11ExtIhvIsUIRequestPending(uiGuid, &pend) == 0 && !pend);
    CHECK(H.Dot11ExtIhvProcessUIResponse(uiGuid, 16, L"password") != 0); /* a second answer to the same request */
    printf("fragment: %u chars\n", (unsigned)wcslen(savedSec));

    /* post-association */
    ZeroMemory(&ps, sizeof ps);
    memcpy(ps.PeerMacAddress, peer, 6);
    ZeroMemory(&acp, sizeof acp);
    CHECK(H.Dot11ExtIhvPerformPostAssociate(hAd, (HANDLE)0x88, &ps, sizeof acp, &acp) == 0);
    CHECK(waitev(evPost, 5000) && postReason == 0 && postError == 0);
    drvFlags = 0;
    CHECK(H.Dot11ExtIhvPerformPostAssociate(hAd, (HANDLE)0x88, &ps, sizeof acp, &acp) == 0);
    CHECK(waitev(evPost, 5000) && postError != 0);
    drvFlags = OBW_IHV_F_LINK | OBW_IHV_F_IHV;

    /* reconnect with the saved profile: no key box; a WPA2-only access point gets WPA2-PSK */
    sp.pszXmlFragmentIhvSecurity = savedSec;
    sp.bUseMSOnex = FALSE;
    ZeroMemory(&lastSecret, sizeof lastSecret);
    bl.uNumOfBytes = bss_list(list, pskonly, sizeof pskonly);
    CHECK(H.Dot11ExtIhvValidateProfile(hAd, &pp, &cp, &sp, &reason) == 0);
    CHECK(H.Dot11ExtIhvPerformPreAssociate(hAd, (HANDLE)0x78, &pp, &cp, &sp, &bl, &reason) == 0);
    CHECK(waitev(evPre, 20000) && preReason == 0 && preError == 0 && uiCount == 1 && profSets == 1);
    CHECK(!memcmp(lastSecret.pmk, vec, 32) && lastSecret.passLen == 8 && auth == DOT11_AUTH_ALGO_RSNA_PSK);

    /* the blob belongs to its SSID: under another one it does not open, and the key box comes */
    memcpy(sl.SSIDs[0].ucSSID, "IEEF", 4);
    CHECK(H.Dot11ExtIhvPerformPreAssociate(hAd, (HANDLE)0x79, &pp, &cp, &sp, &bl, &reason) == 0);
    CHECK(waitev(evUi, 5000) && uiCount == 2);
    CHECK(H.Dot11ExtIhvProcessUIResponse(uiGuid, 0, NULL) == 0); /* cancelled */
    CHECK(waitev(evPre, 5000) && preError == ERROR_CANCELLED);
    memcpy(sl.SSIDs[0].ucSSID, "IEEE", 4);

    /* the driver reports a failed handshake for this network: the next connect asks again although the profile has a key, and the new key is saved */
    ZeroMemory(&ev, sizeof ev);
    ev.code = OBW_IHV_EV_RESULT;
    ev.status = 365;
    ev.stage = OBW_IHV_STAGE_4WAY;
    ev.flags = OBW_IHV_F_IHV | OBW_IHV_R_KEY;
    ev.ssidLen = 4;
    memcpy(ev.ssid, "IEEE", 4);
    CHECK(H.Dot11ExtIhvReceiveIndication(hAd, IndicationTypeNicSpecificNotification, obw_ihv_put_event(evb, &ev), evb) == 0);
    CHECK(H.Dot11ExtIhvReceiveIndication(hAd, IndicationTypeNicSpecificNotification, 5, evb) == 0); /* garbage is survived */
    CHECK(H.Dot11ExtIhvPerformPreAssociate(hAd, (HANDLE)0x7a, &pp, &cp, &sp, &bl, &reason) == 0);
    CHECK(waitev(evUi, 5000) && uiCount == 3);
    CHECK(H.Dot11ExtIhvProcessUIResponse(uiGuid, 14, L"short12") == 0); /* 7 characters: no passphrase */
    CHECK(waitev(evPre, 5000) && preError == ERROR_INVALID_PASSWORD);
    CHECK(H.Dot11ExtIhvPerformPreAssociate(hAd, (HANDLE)0x7b, &pp, &cp, &sp, &bl, &reason) == 0);
    CHECK(waitev(evUi, 5000) && uiCount == 4);
    CHECK(H.Dot11ExtIhvProcessUIResponse(uiGuid, 18, L"password\0") == 0);
    CHECK(waitev(evPre, 20000) && preReason == 0 && profSets == 2 && !memcmp(lastSecret.pmk, vec, 32));

    /* the key has worked: seven failures in a row do not bring the key box, the eighth does; nobody answers it, and the stored key is used again */
    sp.pszXmlFragmentIhvSecurity = savedSec;
    result(hAd, 0);
    for (e = 0; e < 8; e++) {
        CHECK(H.Dot11ExtIhvPerformPreAssociate(hAd, (HANDLE)0x80, &pp, &cp, &sp, &bl, &reason) == 0);
        CHECK(waitev(evPre, 20000) && preReason == 0 && uiCount == 4);
        result(hAd, 365);
    }
    {
        HKEY k = NULL;
        DWORD ms = 1500;

        CHECK(RegCreateKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\OpenBoot\\obwlanihv", 0, NULL, REG_OPTION_VOLATILE, KEY_SET_VALUE, NULL, &k, NULL) == ERROR_SUCCESS);
        CHECK(RegSetValueExW(k, L"UiTimeoutMs", 0, REG_DWORD, (const BYTE *)&ms, sizeof ms) == ERROR_SUCCESS);
        CHECK(H.Dot11ExtIhvPerformPreAssociate(hAd, (HANDLE)0x81, &pp, &cp, &sp, &bl, &reason) == 0);
        CHECK(waitev(evUi, 5000) && uiCount == 5);
        CHECK(waitev(evPre, 10000) && preError == ERROR_TIMEOUT);
        CHECK(H.Dot11ExtIhvPerformPreAssociate(hAd, (HANDLE)0x82, &pp, &cp, &sp, &bl, &reason) == 0);
        CHECK(waitev(evPre, 20000) && preReason == 0 && preError == 0 && uiCount == 5);
        RegDeleteValueW(k, L"UiTimeoutMs");
        RegCloseKey(k);
    }

    /* the driver has no link. This machine has its network over a cable: the driver is told so and Windows is asked nothing. With AskWired the DLL asks Windows all the same
     * (there is no WLAN interface here: a line in the log, nothing else). It goes on working after both */
    {
        HKEY k = NULL;
        DWORD one = 1;

        ZeroMemory(&ev, sizeof ev);
        ev.code = OBW_IHV_EV_RECONNECT;
        ResetEvent(evElse);
        CHECK(H.Dot11ExtIhvReceiveIndication(hAd, IndicationTypeNicSpecificNotification, obw_ihv_put_event(evb, &ev), evb) == 0);
        CHECK(waitev(evElse, 20000));
        CHECK(RegCreateKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\OpenBoot\\obwlanihv", 0, NULL, REG_OPTION_VOLATILE, KEY_SET_VALUE, NULL, &k, NULL) == ERROR_SUCCESS);
        CHECK(RegSetValueExW(k, L"AskWired", 0, REG_DWORD, (const BYTE *)&one, sizeof one) == ERROR_SUCCESS);
        CHECK(H.Dot11ExtIhvReceiveIndication(hAd, IndicationTypeNicSpecificNotification, obw_ihv_put_event(evb, &ev), evb) == 0);
        CHECK(!waitev(evElse, 3000));
        CHECK(RegDeleteValueW(k, L"AskWired") == ERROR_SUCCESS);
        ev.flags = OBW_IHV_R_LEFT; /* Windows ended the link: a cable is the reason, and the driver hears it */
        CHECK(H.Dot11ExtIhvReceiveIndication(hAd, IndicationTypeNicSpecificNotification, obw_ihv_put_event(evb, &ev), evb) == 0);
        CHECK(waitev(evElse, 20000));
        RegCloseKey(k);
    }

    /* NEED_KEY: answered with the same id (this machine has no profile for the name: kind NONE) */
    ZeroMemory(&ev, sizeof ev);
    ev.code = OBW_IHV_EV_NEED_KEY;
    ev.id = 41;
    ev.ssidLen = 21;
    memcpy(ev.ssid, "obwlanihv-harness-net", 21);
    ResetEvent(evSecret);
    CHECK(H.Dot11ExtIhvReceiveIndication(hAd, IndicationTypeNicSpecificNotification, obw_ihv_put_event(evb, &ev), evb) == 0);
    CHECK(waitev(evSecret, 20000) && lastSecret.id == 41 && lastSecret.kind == OBW_IHV_KIND_NONE && lastSecret.ssidLen == 21);

    /* Windows restarts the device (2026-12-23 05:06:48Z, its self-repair, event 4003): it announces the new instance while the old one is still there, then takes the old one away. The
     * new one has to work, and what still comes for the old one must not touch it */
    {
        HANDLE hNew = NULL, hOld = hAd;

        sp.pszXmlFragmentIhvSecurity = savedSec;
        CHECK(H.Dot11ExtIhvAdapterReset(hOld) == 0);
        CHECK(H.Dot11ExtIhvInitAdapter(&ad, (HANDLE)0x5678, &hNew) == 0 && hNew && hNew != hOld);
        if (hNew) {
            H.Dot11ExtIhvDeinitAdapter(hOld);
            CHECK(H.Dot11ExtIhvPerformPreAssociate(hNew, (HANDLE)0x90, &pp, &cp, &sp, &bl, &reason) == 0);
            CHECK(waitev(evPre, 20000) && preReason == 0 && preError == 0 && nicSvc == (HANDLE)0x5678);
            CHECK(H.Dot11ExtIhvPerformPreAssociate(hOld, (HANDLE)0x91, &pp, &cp, &sp, &bl, &reason) != 0);
            CHECK(!waitev(evPre, 1000));
            CHECK(H.Dot11ExtIhvStopPostAssociate(hOld, &peer, 0) == 0 && H.Dot11ExtIhvAdapterReset(hOld) == 0);
            H.Dot11ExtIhvDeinitAdapter(hOld);
            CHECK(H.Dot11ExtIhvPerformPreAssociate(hNew, (HANDLE)0x92, &pp, &cp, &sp, &bl, &reason) == 0);
            CHECK(waitev(evPre, 20000) && preReason == 0 && preError == 0 && nicSvc == (HANDLE)0x5678);
            hAd = hNew;
        }
    }
    {
        HANDLE t, hNew;
        int i, lost = 0;

        g_race.deinit = H.Dot11ExtIhvDeinitAdapter;
        t = CreateThread(NULL, 0, race, NULL, 0, NULL);
        for (i = 0; i < 1500; i++) {
            volatile int spin = (i % 60) * 40; /* the two calls meet at every distance */

            g_race.h = hAd;
            g_race.done = 0;
            hNew = NULL;
            InterlockedExchange(&g_race.go, 1);
            while (spin-- > 0)
                ;
            if (H.Dot11ExtIhvInitAdapter(&ad, (HANDLE)0x5678, &hNew) != 0 || !hNew)
                lost++;
            while (!g_race.done)
                ;
            if (H.Dot11ExtIhvPerformPostAssociate(hNew, (HANDLE)0x88, &ps, sizeof acp, &acp) != 0) /* refused: the old one took the new one with it */
                lost++;
            hAd = hNew;
        }
        g_race.stop = 1;
        waitev(t, 5000);
        printf("the new instance comes while the old one goes, %d times: lost %d\n", i, lost);
        CHECK(lost == 0);
        waitev(evPost, 1000);
    }
    /* and the other order, as with a device that is disabled and enabled: the old one goes first */
    H.Dot11ExtIhvDeinitAdapter(hAd);
    CHECK(H.Dot11ExtIhvInitAdapter(&ad, (HANDLE)0x9abc, &hAd) == 0 && hAd);
    CHECK(H.Dot11ExtIhvPerformPreAssociate(hAd, (HANDLE)0x93, &pp, &cp, &sp, &bl, &reason) == 0);
    CHECK(waitev(evPre, 20000) && preReason == 0 && preError == 0 && nicSvc == (HANDLE)0x9abc);

    /* a fragment that is not ours */
    sp.pszXmlFragmentIhvSecurity = other;
    CHECK(H.Dot11ExtIhvValidateProfile(hAd, &pp, &cp, &sp, &reason) != 0 && reason != 0);
    CHECK(H.Dot11ExtIhvPerformPreAssociate(hAd, (HANDLE)0x7c, &pp, &cp, &sp, &bl, &reason) != 0);

    e = H.Dot11ExtIhvAdapterReset(hAd);
    CHECK(e == 0);
    CHECK(H.Dot11ExtIhvStopPostAssociate(hAd, &peer, 0) == 0);
    H.Dot11ExtIhvDeinitAdapter(hAd);
    H.Dot11ExtIhvDeinitService();
    printf(fails ? "ihv_harness: %d FAILED\n" : "ihv_harness: ALL PASS\n", fails);
    return fails != 0;
}
