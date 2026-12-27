/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obwlan: what the driver and its IHV extension DLL (obwlanihv.dll, loaded by wlanext.exe) say to each other, and the DLL's pure logic. IHV-EXT-RECON.md has the
 * mechanism. The N1 firmware runs WPA2 / SAE itself and needs the PMK or the passphrase; Windows gives a driver neither. A profile with an <IHV><security>
 * section makes Windows call the DLL in place of its own security: the DLL gets the key (from the profile's protected blob, or once from the network list's own
 * key box), and hands it to the driver.
 *   DLL -> driver   Dot11ExtNicSpecificExtension -> WDI_IHV_REQUEST (93), bytes in WDI_TLV_IHV_DATA; the reply comes back the same way
 *   driver -> DLL   WDI_INDICATION_IHV_EVENT (94) -> Dot11ExtIhvReceiveIndication(IndicationTypeNicSpecificNotification)
 * All integers little-endian. Every message starts {u32 magic, u8 version, u8 code, u16 0}. Pure C: the driver, the DLL and the host test share it. */
#ifndef OBWLAN_IHV_H
#define OBWLAN_IHV_H
#include "obwlan_core.h"

#define OBW_IHV_MAGIC 0x4849424fu /* "OBIH" */
#define OBW_IHV_VER 1u
#define OBW_IHV_HDR 8u
#define OBW_IHV_REQ_MIN 96u /* a request is never shorter than the longest reply: the driver answers in the request's own buffer */
#define OBW_IHV_TLV 0xbdu /* WDI_TLV_IHV_DATA */
#define OBW_IHV_OUI 0x4f4257u /* AdapterOUI of the INF = <OUIHeader><OUI> of the profiles */

/* requests */
#define OBW_IHV_STATE 1u  /* -> OBW_IHV_STATE_LEN bytes */
#define OBW_IHV_SECRET 2u /* the key of one network -> status */
#define OBW_IHV_CLEAR 3u  /* the key given ahead of a connect is wiped -> status */
#define OBW_IHV_ELSEWHERE 4u /* the answer to RECONNECT when Windows has its network over a cable and leaves Wi-Fi alone on purpose: nothing was asked -> status (an older driver: ST_BAD) */
#define OBW_IHV_REPLY 0x40u /* a reply's code = the request's | this; then u32 status (0 = done, OBW_IHV_ST_*) */
/* events */
#define OBW_IHV_EV_NEED_KEY 0x81u /* a connect without a key from the DLL (a profile with Microsoft's security): the DLL looks Windows' profile up and answers with SECRET */
#define OBW_IHV_EV_RESULT 0x82u   /* a connect ended */
#define OBW_IHV_EV_RECONNECT 0x83u /* no link, and Windows gives the driver no connect task: the DLL asks Windows to connect with a saved profile (obwlan_sup.h, ASK).
                                    * {hdr, u32 id, u32 flags}; an older DLL ignores the event */
#define OBW_IHV_R_LEFT 8u         /* flags of RECONNECT: Windows ended the link itself. The DLL only says whether a cable is the reason (ELSEWHERE) and asks Windows for nothing */

#define OBW_IHV_ST_STALE 1u /* (0.6.0 only) an answer to a question that is over */
#define OBW_IHV_ST_BAD 2u   /* a request that does not parse */

/* SECRET: {hdr, u32 id, u8 kind, u8 ssidLen, u8 passLen, u8 0, ssid[32], pmk[32], pass[64]}. id 0 = given ahead of the connect of an IHV profile (the driver
 * then joins without its local handshake); otherwise the key of one of Windows' own profiles, which the driver keeps for that network's connects: the id of
 * the NEED_KEY event it answers, or OBW_IHV_ID_PUSH when the DLL hands the saved profiles over unasked (at the adapter's start). Windows delivers no request
 * to the driver while a connection attempt runs, so an answer never reaches the attempt that asked. */
#define OBW_IHV_ID_PUSH 0xffffffffu
#define OBW_IHV_SECRET_LEN 144u
#define OBW_IHV_KIND_NONE 0u /* no key for this network */
#define OBW_IHV_KIND_PMK 1u  /* the PMK only (a profile with a raw key): WPA2 */
#define OBW_IHV_KIND_PASS 2u /* the PMK and the passphrase: WPA2 or SAE */
struct obw_ihv_secret { u32 id, kind, ssidLen, passLen; u8 ssid[32], pmk[32], pass[64]; };

/* STATE reply: {hdr, u32 status, u32 driver version, u32 connection state, u32 flags, u32 last status, u32 last stage, bssid[6], u8 ssidLen, u8 0, ssid[32],
 * u32 akm, u32 channel, u32 band} */
#define OBW_IHV_STATE_LEN 84u
#define OBW_IHV_F_LINK 1u   /* the link is up */
#define OBW_IHV_F_IHV 2u    /* the connection uses a key given ahead (an IHV profile) */
#define OBW_IHV_F_WAIT 4u   /* waiting for the answer to NEED_KEY */
#define OBW_IHV_F_SECRET 8u /* a key given ahead is held */
/* NEED_KEY: {hdr, u32 id, u32 flags, u8 ssidLen, u8[3] 0, ssid[32], bssid[6], u16 0} */
#define OBW_IHV_NEED_LEN 60u
#define OBW_IHV_NEED_PASS 1u /* the access point offers SAE only: the PMK alone is no use */
/* RESULT: {hdr, u32 status, u32 stage, u32 flags, u8 ssidLen, u8[3] 0, ssid[32], bssid[6], u16 0, u32 akm, u32 channel, u32 band}. status 0 = the link is up;
 * otherwise the firmware's code (ConnectComplete status, 4-way status 362 / 365 / 38x) */
#define OBW_IHV_RESULT_LEN 76u
#define OBW_IHV_STAGE_UP 0u
#define OBW_IHV_STAGE_REFUSED 1u /* AciConnect itself */
#define OBW_IHV_STAGE_ASSOC 2u   /* ConnectComplete with an error */
#define OBW_IHV_STAGE_4WAY 3u    /* the firmware's handshake */
#define OBW_IHV_STAGE_OTHER 4u   /* timeout, abort, link loss while joining */
#define OBW_IHV_R_KEY 4u /* flags: the key is the likely cause (handshake failed or timed out) */
#define OBW_IHV_RECON_LEN 16u
struct obw_ihv_event { u32 code, id, flags, status, stage, ssidLen, akm, chan, band; u8 ssid[32], bssid[6]; };

OBW_INLINE void obw_ihv_hdr(u8 *m, u32 code)
{
    obw_p32(m, OBW_IHV_MAGIC);
    m[4] = (u8)OBW_IHV_VER;
    m[5] = (u8)code;
    m[6] = m[7] = 0;
}
/* the code of a message of ours, 0 for anything else */
OBW_INLINE u32 obw_ihv_code(const u8 *m, u32 len)
{
    return len >= OBW_IHV_HDR && obw_g32(m) == OBW_IHV_MAGIC && m[4] == OBW_IHV_VER ? m[5] : 0u;
}

/* a request without a body; `m` needs OBW_IHV_REQ_MIN bytes */
OBW_INLINE u32 obw_ihv_put_simple(u8 *m, u32 code)
{
    memset(m, 0, OBW_IHV_REQ_MIN);
    obw_ihv_hdr(m, code);
    return OBW_IHV_REQ_MIN;
}
OBW_INLINE u32 obw_ihv_put_secret(u8 *m, const struct obw_ihv_secret *s)
{
    memset(m, 0, OBW_IHV_SECRET_LEN);
    obw_ihv_hdr(m, OBW_IHV_SECRET);
    obw_p32(m + 8, s->id);
    m[12] = (u8)s->kind;
    m[13] = (u8)s->ssidLen;
    m[14] = (u8)s->passLen;
    memcpy(m + 16, s->ssid, 32);
    memcpy(m + 48, s->pmk, 32);
    memcpy(m + 80, s->pass, 64);
    return OBW_IHV_SECRET_LEN;
}
/* 1 = a well-formed SECRET */
OBW_INLINE int obw_ihv_get_secret(const u8 *m, u32 len, struct obw_ihv_secret *s)
{
    if (obw_ihv_code(m, len) != OBW_IHV_SECRET || len < OBW_IHV_SECRET_LEN)
        return 0;
    s->id = obw_g32(m + 8);
    s->kind = m[12];
    s->ssidLen = m[13];
    s->passLen = m[14];
    if (s->kind > OBW_IHV_KIND_PASS || s->ssidLen > 32 || s->passLen > 63 || (s->kind == OBW_IHV_KIND_PASS && s->passLen < 8) ||
        (s->kind != OBW_IHV_KIND_PASS && s->passLen))
        return 0;
    memcpy(s->ssid, m + 16, 32);
    memcpy(s->pmk, m + 48, 32);
    memcpy(s->pass, m + 80, 64);
    return 1;
}
OBW_INLINE u32 obw_ihv_put_reply(u8 *m, u32 code, u32 status)
{
    obw_ihv_hdr(m, code | OBW_IHV_REPLY);
    obw_p32(m + 8, status);
    return 12;
}
/* the status of the reply to `code`, 0xffffffff when it is not one */
OBW_INLINE u32 obw_ihv_reply_status(const u8 *m, u32 len, u32 code)
{
    return len >= 12 && obw_ihv_code(m, len) == (code | OBW_IHV_REPLY) ? obw_g32(m + 8) : 0xffffffffu;
}
OBW_INLINE u32 obw_ihv_put_event(u8 *m, const struct obw_ihv_event *e)
{
    u32 n = e->code == OBW_IHV_EV_NEED_KEY ? OBW_IHV_NEED_LEN : OBW_IHV_RESULT_LEN, o = e->code == OBW_IHV_EV_NEED_KEY ? 16u : 20u;

    if (e->code == OBW_IHV_EV_RECONNECT) {
        memset(m, 0, OBW_IHV_RECON_LEN);
        obw_ihv_hdr(m, e->code);
        obw_p32(m + 8, e->id);
        obw_p32(m + 12, e->flags);
        return OBW_IHV_RECON_LEN;
    }
    memset(m, 0, n);
    obw_ihv_hdr(m, e->code);
    if (e->code == OBW_IHV_EV_NEED_KEY) {
        obw_p32(m + 8, e->id);
        obw_p32(m + 12, e->flags);
    } else {
        obw_p32(m + 8, e->status);
        obw_p32(m + 12, e->stage);
        obw_p32(m + 16, e->flags);
        obw_p32(m + 64, e->akm);
        obw_p32(m + 68, e->chan);
        obw_p32(m + 72, e->band);
    }
    m[o] = (u8)e->ssidLen;
    memcpy(m + o + 4, e->ssid, 32);
    memcpy(m + o + 36, e->bssid, 6);
    return n;
}
OBW_INLINE int obw_ihv_get_event(const u8 *m, u32 len, struct obw_ihv_event *e)
{
    u32 code = obw_ihv_code(m, len), o;

    memset(e, 0, sizeof *e);
    if (code == OBW_IHV_EV_RECONNECT && len >= OBW_IHV_RECON_LEN) {
        e->code = code;
        e->id = obw_g32(m + 8);
        e->flags = obw_g32(m + 12);
        return 1;
    }
    if (code == OBW_IHV_EV_NEED_KEY && len >= OBW_IHV_NEED_LEN) {
        e->id = obw_g32(m + 8);
        e->flags = obw_g32(m + 12);
        o = 16;
    } else if (code == OBW_IHV_EV_RESULT && len >= OBW_IHV_RESULT_LEN) {
        e->status = obw_g32(m + 8);
        e->stage = obw_g32(m + 12);
        e->flags = obw_g32(m + 16);
        e->akm = obw_g32(m + 64);
        e->chan = obw_g32(m + 68);
        e->band = obw_g32(m + 72);
        o = 20;
    } else
        return 0;
    e->code = code;
    e->ssidLen = m[o];
    if (e->ssidLen > 32)
        return 0;
    memcpy(e->ssid, m + o + 4, 32);
    memcpy(e->bssid, m + o + 36, 6);
    return 1;
}

/* ---- the DLL's pure logic ---- */

/* What the user typed (UTF-8): 2 = a passphrase (8..63 bytes), 1 = a raw key (64 hex digits; *pmk gets it), 0 = neither */
OBW_INLINE int obw_ihv_hexval(u32 c) { return c >= '0' && c <= '9' ? (int)(c - '0') : c >= 'a' && c <= 'f' ? (int)(c - 'a' + 10) : c >= 'A' && c <= 'F' ? (int)(c - 'A' + 10) : -1; }
OBW_INLINE int obw_ihv_key_kind(const u8 *key, u32 len, u8 *pmk)
{
    u32 i;

    if (len >= 8 && len <= 63)
        return 2;
    if (len != 64)
        return 0;
    for (i = 0; i < 32; i++) {
        int a = obw_ihv_hexval(key[2 * i]), b = obw_ihv_hexval(key[2 * i + 1]);

        if (a < 0 || b < 0)
            return 0;
        pmk[i] = (u8)(a << 4 | b);
    }
    return 1;
}

/* When is the key of a saved profile not used, and the user asked for another one? A handshake can fail or time out with the right key (a weak signal, a busy access
 * point), and the question waits two minutes for somebody at the machine: asked after every single failure it leaves a machine nobody sits at without a network for
 * good. So: a key the user has just typed is asked for again after its first failure; a stored one after 3 failures in a row, one that has worked since the DLL was
 * loaded after 8; and a question nobody answered gives the stored key its tries again. */
#define OBW_IHV_KEYS 4u
struct obw_ihv_key { u8 ssid[32]; u32 len, fails; u8 typed, good; };
OBW_INLINE struct obw_ihv_key *obw_ihv_key_find(struct obw_ihv_key *t, const u8 *ssid, u32 len, int add)
{
    u32 i, at = OBW_IHV_KEYS;

    if (!len || len > 32)
        return 0;
    for (i = 0; i < OBW_IHV_KEYS; i++) {
        if (t[i].len == len && !memcmp(t[i].ssid, ssid, len))
            return &t[i];
        if (!t[i].len && at == OBW_IHV_KEYS)
            at = i;
    }
    if (!add)
        return 0;
    if (at == OBW_IHV_KEYS) { /* full: the oldest one goes */
        memmove(t, t + 1, (OBW_IHV_KEYS - 1) * sizeof *t);
        at = OBW_IHV_KEYS - 1;
    }
    memset(&t[at], 0, sizeof t[at]);
    memcpy(t[at].ssid, ssid, len);
    t[at].len = len;
    return &t[at];
}
OBW_INLINE void obw_ihv_key_typed(struct obw_ihv_key *t, const u8 *ssid, u32 len)
{
    struct obw_ihv_key *k = obw_ihv_key_find(t, ssid, len, 1);

    if (k) {
        k->typed = 1;
        k->good = 0;
        k->fails = 0;
    }
}
/* a connect with this network's key ended: ok, or a sign that the key is wrong (any other failure says nothing about it and does not come here) */
OBW_INLINE void obw_ihv_key_result(struct obw_ihv_key *t, const u8 *ssid, u32 len, int ok)
{
    struct obw_ihv_key *k = obw_ihv_key_find(t, ssid, len, 1);

    if (!k)
        return;
    if (ok) {
        k->good = 1;
        k->typed = 0;
        k->fails = 0;
    } else
        k->fails++;
}
OBW_INLINE void obw_ihv_key_unanswered(struct obw_ihv_key *t, const u8 *ssid, u32 len)
{
    struct obw_ihv_key *k = obw_ihv_key_find(t, ssid, len, 0);

    if (k) {
        k->fails = 0;
        k->typed = 0;
    }
}
OBW_INLINE int obw_ihv_key_ask(struct obw_ihv_key *t, const u8 *ssid, u32 len) /* 1: ask the user, 0: use the stored key */
{
    const struct obw_ihv_key *k = obw_ihv_key_find(t, ssid, len, 0);

    return k && k->fails >= (k->typed ? 1u : k->good ? 8u : 3u);
}

/* The profile fragments. Windows keeps them as text inside <IHV><connectivity> and <IHV><security> and hands them back unread; their elements have to live in a
 * namespace of their own. The security fragment carries the protected key blob (DPAPI, made by the DLL) as hex, or no <key> at all before the first connect.
 * 16-bit characters as Windows passes them (WCHAR). */
typedef unsigned short obw_wc;
#define OBW_IHV_NS "urn:openboot:obwlan:ihv:1"
#define OBW_IHV_CONN_FRAG "<obwConnectivity xmlns=\"" OBW_IHV_NS "\"><v>1</v></obwConnectivity>"
#define OBW_IHV_SEC_HEAD "<obwSecurity xmlns=\"" OBW_IHV_NS "\"><v>1</v>"
#define OBW_IHV_SEC_TAIL "</obwSecurity>"
#define OBW_IHV_BLOB_MAX 1024u /* a DPAPI blob of a 64-byte secret is about 300 bytes */
#define OBW_IHV_FRAG_MAX (sizeof OBW_IHV_SEC_HEAD + sizeof OBW_IHV_SEC_TAIL + 11 + 2 * OBW_IHV_BLOB_MAX)

OBW_INLINE u32 obw_ihv_wput(obw_wc *out, u32 o, const char *s)
{
    while (*s)
        out[o++] = (obw_wc)(u8)*s++;
    return o;
}
/* the connectivity fragment; `out` needs sizeof OBW_IHV_CONN_FRAG characters. Returns the length without the terminator. */
OBW_INLINE u32 obw_ihv_conn_frag(obw_wc *out)
{
    u32 n = obw_ihv_wput(out, 0, OBW_IHV_CONN_FRAG);

    out[n] = 0;
    return n;
}
/* the security fragment with `blob` (blob_len 0: without a key); `out` needs OBW_IHV_FRAG_MAX characters. Returns the length, 0 when the blob is too long. */
OBW_INLINE u32 obw_ihv_sec_frag(obw_wc *out, const u8 *blob, u32 blob_len)
{
    static const char hex[] = "0123456789abcdef";
    u32 n, i;

    if (blob_len > OBW_IHV_BLOB_MAX)
        return 0;
    n = obw_ihv_wput(out, 0, OBW_IHV_SEC_HEAD);
    if (blob_len) {
        n = obw_ihv_wput(out, n, "<key>");
        for (i = 0; i < blob_len; i++) {
            out[n++] = (obw_wc)hex[blob[i] >> 4];
            out[n++] = (obw_wc)hex[blob[i] & 15];
        }
        n = obw_ihv_wput(out, n, "</key>");
    }
    n = obw_ihv_wput(out, n, OBW_IHV_SEC_TAIL);
    out[n] = 0;
    return n;
}
OBW_INLINE const obw_wc *obw_ihv_wfind(const obw_wc *x, const char *s)
{
    u32 i;

    for (; *x; x++) {
        for (i = 0; s[i] && x[i] == (obw_wc)(u8)s[i]; i++)
            ;
        if (!s[i])
            return x;
    }
    return 0;
}
/* Is `frag` (0-terminated; the profile is not trusted) a security fragment of ours, and its blob? Returns -1 = not ours or broken, otherwise the blob's length
 * (0 = no key yet). */
OBW_INLINE int obw_ihv_sec_parse(const obw_wc *frag, u8 *blob, u32 cap)
{
    const obw_wc *p, *k;
    u32 n = 0;

    if (!frag || !(p = obw_ihv_wfind(frag, "<obwSecurity")) || !obw_ihv_wfind(p, OBW_IHV_NS) || !obw_ihv_wfind(p, OBW_IHV_SEC_TAIL))
        return -1;
    k = obw_ihv_wfind(p, "<key>");
    if (!k)
        return 0;
    for (k += 5; *k && *k != '<'; k += 2) {
        int a = obw_ihv_hexval(k[0]), b = k[1] ? obw_ihv_hexval(k[1]) : -1;

        if (a < 0 || b < 0 || n >= cap)
            return -1;
        blob[n++] = (u8)(a << 4 | b);
    }
    return *k == '<' && n ? (int)n : -1;
}

/* What the access points of a DOT11_BSS_LIST buffer (DOT11_BSS_ENTRY after DOT11_BSS_ENTRY; the frame body at +64 is the element list, or starts with the 12
 * fixed bytes of a beacon) offer: bit 0 a PSK AKM with CCMP, bit 1 SAE with CCMP and management frame protection, bit 2 the group cipher of the first such
 * element is TKIP. `align` = 8 when every entry starts on an 8-byte boundary, 1 when they follow each other directly. *n = entries walked, *end = where the
 * walk stopped (len when the buffer is well formed). */
#define OBW_IHV_BSS_HDR 64u
#define OBW_IHV_NET_PSK 1u
#define OBW_IHV_NET_SAE 2u
#define OBW_IHV_NET_TKIP_GROUP 4u
OBW_INLINE int obw_ihv_ies_whole(const u8 *b, u32 len)
{
    u32 o = 0;

    while (o + 2 <= len && o + 2 + b[o + 1] <= len)
        o += 2 + b[o + 1];
    return o == len;
}
OBW_INLINE u32 obw_ihv_bss_scan(const u8 *b, u32 len, u32 align, u32 *n, u32 *end)
{
    u32 o = 0, got = 0;

    *n = 0;
    while (o + OBW_IHV_BSS_HDR <= len) {
        u32 bl = obw_g32(b + o + 60), skip;
        const u8 *rb;
        struct obw_rsn r;
        int k;

        if (bl > len - o - OBW_IHV_BSS_HDR)
            break;
        (*n)++;
        skip = bl > 12 && !obw_ihv_ies_whole(b + o + OBW_IHV_BSS_HDR, bl) && obw_ihv_ies_whole(b + o + OBW_IHV_BSS_HDR + 12, bl - 12) ? 12u : 0u;
        k = obw_ie(b + o + OBW_IHV_BSS_HDR + skip, bl - skip, 0x30, &rb);
        if (k > 0 && obw_rsn_parse(rb, (u32)k, &r) && r.ccmp) {
            u32 f = (r.psk || r.psk256 ? OBW_IHV_NET_PSK : 0u) | (r.sae && (r.caps & 0x80) ? OBW_IHV_NET_SAE : 0u);

            if (f && !got && r.group[3] == 2)
                f |= OBW_IHV_NET_TKIP_GROUP;
            got |= f;
        }
        o += OBW_IHV_BSS_HDR + bl;
        if (align > 1 && o < len)
            o = (o + align - 1) / align * align;
    }
    *end = o;
    return got;
}

/* the payload of the UI request that makes the network list show its own key box (WlanMediaManager's check: DWORD[1] 0, DWORD[2] 4, DWORD[3] 0) */
OBW_INLINE u32 obw_ihv_ui_payload(u8 *p)
{
    obw_p32(p, 0);
    obw_p32(p + 4, 0);
    obw_p32(p + 8, 4);
    obw_p32(p + 12, 0);
    return 16;
}

#endif
