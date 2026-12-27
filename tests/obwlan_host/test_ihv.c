// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* obwlan's IHV extension, pure parts (win/network/obwlan-n1/core/obwlan_ihv.h): the messages between the DLL and the driver round-trip and refuse what is malformed, the
 * typed key is classified, the profile fragment carries its blob and an untrusted fragment is refused, the BSS list walk finds the AKMs in both entry layouts. */
#include "../../win/network/obwlan-n1/core/obwlan_ihv.h"
#include <assert.h>
#include <stdio.h>

static u32 bss(u8 *b, const u8 *ies, u32 n, int beacon_head, u32 align)
{
    u32 bl = n + (beacon_head ? 12u : 0u), len;

    memset(b, 0, OBW_IHV_BSS_HDR + 12);
    obw_p32(b + 60, bl);
    if (beacon_head)
        b[OBW_IHV_BSS_HDR + 8] = 100; /* a beacon interval: no element list starts like this body */
    memcpy(b + OBW_IHV_BSS_HDR + (beacon_head ? 12 : 0), ies, n);
    len = OBW_IHV_BSS_HDR + bl;
    return (len + align - 1) / align * align;
}

int main(void)
{
    static const u8 psk[] = {0, 3, 'a', 'b', 'c', 0x30, 20, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 2, 0, 0};
    static const u8 trans[] = {0, 3, 'a', 'b', 'c', 0x30, 24, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4, 2, 0, 0, 0x0f, 0xac, 2, 0, 0x0f, 0xac, 8, 0x80, 0};
    static const u8 open[] = {0, 3, 'a', 'b', 'c', 1, 1, 0x82};
    struct obw_ihv_secret s, t;
    struct obw_ihv_event e, g;
    u8 m[256], blob[OBW_IHV_BLOB_MAX], back[OBW_IHV_BLOB_MAX], list[1024], pmk[32];
    static obw_wc frag[OBW_IHV_FRAG_MAX], conn[sizeof OBW_IHV_CONN_FRAG];
    u32 i, n, end, len;

    /* SECRET */
    memset(&s, 0, sizeof s);
    s.id = 7;
    s.kind = OBW_IHV_KIND_PASS;
    s.ssidLen = 6;
    memcpy(s.ssid, "obtest", 6);
    s.passLen = 9;
    memcpy(s.pass, "not-a-key", 9);
    for (i = 0; i < 32; i++)
        s.pmk[i] = (u8)(i + 1);
    assert(obw_ihv_put_secret(m, &s) == OBW_IHV_SECRET_LEN);
    assert(obw_ihv_code(m, OBW_IHV_SECRET_LEN) == OBW_IHV_SECRET);
    assert(obw_ihv_get_secret(m, OBW_IHV_SECRET_LEN, &t) && t.id == 7 && t.kind == OBW_IHV_KIND_PASS && t.ssidLen == 6 && t.passLen == 9);
    assert(!memcmp(t.ssid, s.ssid, 32) && !memcmp(t.pmk, s.pmk, 32) && !memcmp(t.pass, s.pass, 64));
    assert(!obw_ihv_get_secret(m, OBW_IHV_SECRET_LEN - 1, &t)); /* short */
    m[13] = 33;
    assert(!obw_ihv_get_secret(m, OBW_IHV_SECRET_LEN, &t)); /* an SSID length that would overrun */
    m[13] = 6;
    m[14] = 7;
    assert(!obw_ihv_get_secret(m, OBW_IHV_SECRET_LEN, &t)); /* a passphrase shorter than 8 */
    m[14] = 64;
    assert(!obw_ihv_get_secret(m, OBW_IHV_SECRET_LEN, &t));
    m[14] = 9;
    m[12] = OBW_IHV_KIND_PMK;
    assert(!obw_ihv_get_secret(m, OBW_IHV_SECRET_LEN, &t)); /* a raw key carries no passphrase */
    m[12] = 3;
    assert(!obw_ihv_get_secret(m, OBW_IHV_SECRET_LEN, &t));
    m[12] = OBW_IHV_KIND_PASS;
    m[4] = 2;
    assert(!obw_ihv_get_secret(m, OBW_IHV_SECRET_LEN, &t) && obw_ihv_code(m, OBW_IHV_SECRET_LEN) == 0); /* another version */
    m[4] = 1;
    m[0] ^= 1;
    assert(obw_ihv_code(m, OBW_IHV_SECRET_LEN) == 0);

    /* replies */
    assert(obw_ihv_put_reply(m, OBW_IHV_SECRET, OBW_IHV_ST_STALE) == 12);
    assert(obw_ihv_reply_status(m, 12, OBW_IHV_SECRET) == OBW_IHV_ST_STALE);
    assert(obw_ihv_reply_status(m, 12, OBW_IHV_STATE) == 0xffffffffu && obw_ihv_reply_status(m, 11, OBW_IHV_SECRET) == 0xffffffffu);

    /* events */
    memset(&e, 0, sizeof e);
    e.code = OBW_IHV_EV_NEED_KEY;
    e.id = 0x1234;
    e.flags = OBW_IHV_NEED_PASS;
    e.ssidLen = 32;
    memset(e.ssid, 'x', 32);
    memcpy(e.bssid, "\x02\x11\x22\x33\x44\x55", 6);
    assert(obw_ihv_put_event(m, &e) == OBW_IHV_NEED_LEN);
    assert(obw_ihv_get_event(m, OBW_IHV_NEED_LEN, &g) && g.code == e.code && g.id == 0x1234 && g.flags == OBW_IHV_NEED_PASS && g.ssidLen == 32);
    assert(!memcmp(g.ssid, e.ssid, 32) && !memcmp(g.bssid, e.bssid, 6));
    assert(!obw_ihv_get_event(m, OBW_IHV_NEED_LEN - 1, &g));
    e.code = OBW_IHV_EV_RESULT;
    e.status = 365;
    e.stage = OBW_IHV_STAGE_4WAY;
    e.flags = OBW_IHV_F_IHV | OBW_IHV_R_KEY;
    e.akm = 8;
    e.chan = 37;
    e.band = 2;
    assert(obw_ihv_put_event(m, &e) == OBW_IHV_RESULT_LEN);
    assert(obw_ihv_get_event(m, OBW_IHV_RESULT_LEN, &g) && g.status == 365 && g.stage == OBW_IHV_STAGE_4WAY && g.flags == e.flags && g.akm == 8 && g.chan == 37 && g.band == 2);
    assert(!memcmp(g.ssid, e.ssid, 32) && !memcmp(g.bssid, e.bssid, 6));
    m[20] = 33;
    assert(!obw_ihv_get_event(m, OBW_IHV_RESULT_LEN, &g));
    assert(obw_ihv_put_simple(m, OBW_IHV_STATE) == OBW_IHV_REQ_MIN && OBW_IHV_REQ_MIN >= OBW_IHV_STATE_LEN + 4 && obw_ihv_code(m, OBW_IHV_REQ_MIN) == OBW_IHV_STATE);
    assert(!obw_ihv_get_event(m, OBW_IHV_REQ_MIN, &g)); /* a request is no event */

    memset(&e, 0, sizeof e);
    e.code = OBW_IHV_EV_RECONNECT;
    e.id = 5;
    assert(obw_ihv_put_event(m, &e) == OBW_IHV_RECON_LEN && obw_ihv_get_event(m, OBW_IHV_RECON_LEN, &g) && g.code == OBW_IHV_EV_RECONNECT && g.id == 5 && g.ssidLen == 0 && g.flags == 0);
    e.flags = OBW_IHV_R_LEFT;
    assert(obw_ihv_put_event(m, &e) == OBW_IHV_RECON_LEN && obw_ihv_get_event(m, OBW_IHV_RECON_LEN, &g) && g.flags == OBW_IHV_R_LEFT);
    e.flags = 0;
    assert(!obw_ihv_get_event(m, OBW_IHV_RECON_LEN - 1, &g));

    { /* when the user is asked for another key */
        struct obw_ihv_key t[OBW_IHV_KEYS];
        const u8 *a = (const u8 *)"net-a", *b = (const u8 *)"net-b";
        u32 k;

        memset(t, 0, sizeof t);
        assert(!obw_ihv_key_ask(t, a, 5)); /* nothing known: the stored key */
        for (k = 0; k < 3; k++) {
            assert(!obw_ihv_key_ask(t, a, 5));
            obw_ihv_key_result(t, a, 5, 0);
        }
        assert(obw_ihv_key_ask(t, a, 5) && !obw_ihv_key_ask(t, b, 5) && !obw_ihv_key_ask(t, a, 4));
        obw_ihv_key_unanswered(t, a, 5); /* nobody there: the stored key goes on */
        assert(!obw_ihv_key_ask(t, a, 5));
        obw_ihv_key_typed(t, a, 5); /* a typing mistake shows at once */
        assert(!obw_ihv_key_ask(t, a, 5));
        obw_ihv_key_result(t, a, 5, 0);
        assert(obw_ihv_key_ask(t, a, 5));
        obw_ihv_key_typed(t, a, 5);
        obw_ihv_key_result(t, a, 5, 1);
        for (k = 0; k < 8; k++) { /* it has worked: eight failures in a row */
            assert(!obw_ihv_key_ask(t, a, 5));
            obw_ihv_key_result(t, a, 5, 0);
        }
        assert(obw_ihv_key_ask(t, a, 5));
        obw_ihv_key_result(t, a, 5, 1);
        assert(!obw_ihv_key_ask(t, a, 5));
        for (k = 0; k < OBW_IHV_KEYS; k++) { /* a full table forgets the oldest network */
            u8 c[2] = {'x', (u8)k};

            obw_ihv_key_result(t, c, 2, 0);
        }
        assert(!obw_ihv_key_find(t, a, 5, 0) && obw_ihv_key_find(t, (const u8 *)"x\0", 2, 0) && !obw_ihv_key_find(t, a, 0, 1) && !obw_ihv_key_find(t, a, 33, 1));
        obw_ihv_key_unanswered(t, a, 5);
        assert(!obw_ihv_key_find(t, a, 5, 0));
    }

    /* the typed key */
    assert(obw_ihv_key_kind((const u8 *)"1234567", 7, pmk) == 0);
    assert(obw_ihv_key_kind((const u8 *)"12345678", 8, pmk) == 2);
    memset(m, 'a', 64);
    assert(obw_ihv_key_kind(m, 63, pmk) == 2 && obw_ihv_key_kind(m, 64, pmk) == 1 && pmk[0] == 0xaa && pmk[31] == 0xaa && obw_ihv_key_kind(m, 65, pmk) == 0);
    m[10] = 'g';
    assert(obw_ihv_key_kind(m, 64, pmk) == 0); /* 64 characters that are not hex are no key */

    /* fragments */
    assert(obw_ihv_conn_frag(conn) == sizeof OBW_IHV_CONN_FRAG - 1 && conn[0] == '<');
    n = obw_ihv_sec_frag(frag, NULL, 0);
    assert(n && frag[n] == 0 && obw_ihv_sec_parse(frag, back, sizeof back) == 0);
    for (i = 0; i < sizeof blob; i++)
        blob[i] = (u8)(i * 7 + 3);
    n = obw_ihv_sec_frag(frag, blob, 300);
    assert(n && n < OBW_IHV_FRAG_MAX && obw_ihv_sec_parse(frag, back, sizeof back) == 300 && !memcmp(back, blob, 300));
    assert(obw_ihv_sec_parse(frag, back, 299) == -1); /* does not fit */
    n = obw_ihv_sec_frag(frag, blob, OBW_IHV_BLOB_MAX);
    assert(n && n < OBW_IHV_FRAG_MAX && obw_ihv_sec_parse(frag, back, sizeof back) == (int)OBW_IHV_BLOB_MAX);
    assert(obw_ihv_sec_frag(frag, blob, OBW_IHV_BLOB_MAX + 1) == 0);
    n = obw_ihv_sec_frag(frag, blob, 4);
    frag[n - 20] = 'z'; /* inside "</key>" or the hex: broken either way */
    assert(obw_ihv_sec_parse(frag, back, sizeof back) == -1);
    n = obw_ihv_sec_frag(frag, blob, 4);
    for (i = 0; frag[i] != 'k' || frag[i + 1] != 'e'; i++)
        ;
    frag[i + 5] = 0; /* cut after one hex digit */
    assert(obw_ihv_sec_parse(frag, back, sizeof back) == -1);
    assert(obw_ihv_sec_parse(NULL, back, sizeof back) == -1);
    assert(obw_ihv_sec_parse(conn, back, sizeof back) == -1); /* somebody else's fragment */

    /* BSS lists: packed and 8-byte aligned entries, element list with and without the 12 fixed beacon bytes */
    for (i = 0; i < 4; i++) {
        u32 align = i & 1 ? 8u : 1u, got;
        int head = (i & 2) != 0;

        len = bss(list, open, sizeof open, head, align);
        len += bss(list + len, psk, sizeof psk, head, align);
        got = obw_ihv_bss_scan(list, len, align, &n, &end);
        assert(got == OBW_IHV_NET_PSK && n == 2 && end == len);
        len += bss(list + len, trans, sizeof trans, head, align);
        got = obw_ihv_bss_scan(list, len, align, &n, &end);
        assert(got == (OBW_IHV_NET_PSK | OBW_IHV_NET_SAE) && n == 3 && end == len);
        assert(obw_ihv_bss_scan(list, len - 9, align, &n, &end) == OBW_IHV_NET_PSK && n == 2 && end != len - 9); /* a cut list stops at the cut entry (9: more than the padding) */
    }
    obw_p32(list + 60, 0xfffffff0u); /* a length that would overrun (and wrap) */
    assert(obw_ihv_bss_scan(list, 200, 1, &n, &end) == 0 && n == 0 && end == 0);
    assert(obw_ihv_bss_scan(list, 10, 1, &n, &end) == 0 && n == 0);

    assert(obw_ihv_ui_payload(m) == 16 && obw_g32(m + 4) == 0 && obw_g32(m + 8) == 4 && obw_g32(m + 12) == 0);
    printf("test_ihv: ok\n");
    return 0;
}
