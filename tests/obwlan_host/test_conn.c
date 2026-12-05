// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* obwlan stage 3, pure parts: the AciConnect body against the byte example of WIFI-PROTOCOL-SPEC.md 2.7, the 802.11 <-> Ethernet II conversion, the RSN element,
 * SHA-1 / HMAC / PRF / AES / key wrap against published vectors. `test_conn hs` is the authenticator end of a 4-way handshake on stdin/stdout (hex lines) for
 * test_handshake.py, an independent supplicant. */
#include "../../win/network/obwlan-n1/core/obwlan_wpa.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

static u32 unhex(const char *s, u8 *out, u32 cap)
{
    u32 n = 0;
    unsigned v;

    while (n < cap && sscanf(s, "%2x", &v) == 1) {
        out[n++] = (u8)v;
        s += 2;
    }
    return n;
}
static void hex(const u8 *p, u32 n)
{
    while (n--)
        printf("%02x", *p++);
    printf("\n");
    fflush(stdout);
}

static int handshake(void)
{
    static char line[2048];
    struct obw_auth a;
    u8 f[OBW_EK_MAX], ies[64];
    u32 n, il;
    int r;

    memset(&a, 0, sizeof a);
    if (!fgets(line, sizeof line, stdin) || unhex(line, a.pmk, 32) != 32 || !fgets(line, sizeof line, stdin) || unhex(line, a.aa, 6) != 6 ||
        !fgets(line, sizeof line, stdin) || unhex(line, a.spa, 6) != 6 || !fgets(line, sizeof line, stdin))
        return 2;
    il = unhex(line, ies, sizeof ies);
    for (n = 0; n < 32; n++)
        a.anonce[n] = (u8)(0xa0 + n);
    for (n = 0; n < 16; n++)
        a.gtk[n] = (u8)(0x70 + n);
    n = obw_eapol_m1(f, &a);
    hex(f, n);
    if (!fgets(line, sizeof line, stdin))
        return 2;
    r = obw_eapol_rx(f, unhex(line, f, sizeof f), &a);
    if (r != 2) {
        printf("m2 %d\n", r);
        return 1;
    }
    n = obw_eapol_m3(f, &a, ies, il);
    hex(f, n);
    if (!fgets(line, sizeof line, stdin))
        return 2;
    r = obw_eapol_rx(f, unhex(line, f, sizeof f), &a);
    printf("m4 %d\n", r);
    return r == 4 ? 0 : 1;
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "hs"))
        return handshake();
    { /* the operating channel from the operation elements, and its AciChannel width byte */
        static const u8 ht40[] = {61, 22, 36, 0x01, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};          /* 5 GHz ch 36, secondary above */
        static const u8 vht80[] = {61, 22, 112, 0x03, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 192, 5, 1, 106, 0, 0, 0}; /* ch 112 in 100..112..: center 106 */
        static const u8 vht160[] = {192, 5, 1, 42, 50, 0, 0};                                                           /* 36..64: center 50 */
        static const u8 he6_160[] = {255, 12, 36, 0, 0, 0x02, 0, 0xfc, 0xff, 69, 3, 71, 79, 0};                        /* 6 GHz ch 69, 160 MHz: center 79 */
        static const u8 eht320[] = {255, 12, 36, 0, 0, 0x02, 0, 0xfc, 0xff, 69, 3, 71, 79, 0, 255, 9, 106, 1, 0, 0, 0, 0, 4, 79, 95}; /* 320 MHz: center 95 */
        static const u8 badeht[] = {255, 9, 106, 1, 0, 0, 0, 0, 4, 79, 31};                                            /* a center that cannot hold channel 69 */
        static const u8 cut[] = {255, 12, 36, 0, 0, 0x02, 0, 0xfc, 0xff, 69, 3};                                       /* an element longer than the list */
        u32 w, c;

        obw_bss_width(ht40, sizeof ht40, 36, 1, 320, &w, &c);
        assert(w == 40 && c == 38 && obw_aci_width(36, c, w) == 2);
        obw_bss_width(vht80, sizeof vht80, 112, 1, 320, &w, &c);
        assert(w == 80 && c == 106 && obw_aci_width(112, c, w) == 3); /* primary = center + 6 */
        obw_bss_width(vht160, sizeof vht160, 36, 1, 320, &w, &c);
        assert(w == 160 && c == 50 && obw_aci_width(36, c, w) == 14); /* primary = center - 14 */
        obw_bss_width(he6_160, sizeof he6_160, 69, 2, 320, &w, &c);
        assert(w == 160 && c == 79 && obw_aci_width(69, c, w) == 7 + (79 + 14 - 69) / 4);
        obw_bss_width(eht320, sizeof eht320, 69, 2, 320, &w, &c);
        assert(w == 320 && c == 95 && obw_aci_width(69, c, w) == 15 + (95 + 30 - 69) / 4 && obw_aci_mhz(obw_aci_width(69, c, w)) == 320);
        obw_bss_width(eht320, sizeof eht320, 69, 2, 160, &w, &c); /* capped: the primary 160 MHz of the 320 MHz BSS */
        assert(w == 160 && c == 79 && obw_aci_width(69, c, w) == 13); /* 4f 02 0d: what the firmware's status showed for this BSS (run ihv-c1) */
        obw_bss_width(badeht, sizeof badeht, 69, 2, 320, &w, &c);
        assert(w == 20 && c == 69 && obw_aci_width(69, c, w) == 0);
        obw_bss_width(cut, sizeof cut, 69, 2, 320, &w, &c);
        assert(w == 20 && c == 69);
        obw_bss_width(ht40, 0, 6, 0, 320, &w, &c);
        assert(w == 20 && c == 6);
        assert(obw_aci_width(38, 36, 40) == 1 && obw_aci_width(100, 106, 80) == 6 && obw_aci_width(64, 50, 160) == 7 && obw_aci_mhz(0) == 20 && obw_aci_mhz(2) == 40 &&
               obw_aci_mhz(6) == 80 && obw_aci_mhz(14) == 160 && obw_aci_mhz(15) == 320);
        assert(obw_top_rate(320, 1, 1) == 5764700 && obw_top_rate(160, 0, 1) == 2402000 && obw_top_rate(80, 0, 0) == 866700 && obw_top_rate(20, 0, 1) == 286800);
    }
    { /* spec 2.7: WPA2-PSK, CCMP, SSID "net", aa:bb:cc:dd:ee:ff on 2.4 GHz channel 6: 0xee bytes there, 0xf0 here (TLV 0x0178 is 14 bytes for aciw 27.0.1) */
        static const u8 bssid[6] = {0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};
        static const u8 tail[0xf0 - 0x9a] = {0x30, 0x01, 0x01, 0x00, 0x00, 0x13, 0xf9, 0x14, 0x00, 0xe8, 0x03, 0x00, 0x00, 0x70, 0x17, 0x00, 0x00, 0x70, 0x17, 0x00, 0x00,
                                             0x60, 0xea, 0x00, 0x00, 0x2c, 0x01, 0x00, 0x00, 0x56, 0x01, 0x06, 0x00, 0x01, 0x00, 0x03, 0x6e, 0x65, 0x74,
                                             0x30, 0x00, 0x14, 0x00, 0x01, 0x00, 0x00, 0x0f, 0xac, 0x04, 0x01, 0x00, 0x00, 0x0f, 0xac, 0x04, 0x01, 0x00, 0x00, 0x0f, 0xac, 0x02, 0x0c, 0x00,
                                             0x3c, 0x01, 0x01, 0x00, 0x00, 0x78, 0x01, 0x0e, 0x00, 0x01, 0x00, 0x01, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x03, 0x00, 0x00};
        static const u8 ap[] = {1, 0, 0x00, 0x0f, 0xac, 4, 2, 0, 0x00, 0x0f, 0xac, 4, 0x00, 0x0f, 0xac, 2, 2, 0, 0x00, 0x0f, 0xac, 2, 0x00, 0x0f, 0xac, 8, 0x80, 0x00};
        u8 pmk[32], body[0x200], m[0x800], rsn[20];
        struct obw_rsn r;
        u32 akm = 0, i, n, bl;

        for (i = 0; i < 32; i++)
            pmk[i] = (u8)(i + 1);
        assert(obw_rsn_parse(ap, sizeof ap, &r) && r.ccmp && r.psk && r.sae && !r.psk256 && r.caps == 0x80 && r.group[3] == 4);
        assert(obw_rsn_build(&r, 0, rsn, &akm) == 20 && akm == 4 && obw_g16(rsn + 18) == 0x000c && rsn[17] == 2);
        bl = obw_connect_body(body, bssid, 6, 0, akm, pmk, (const u8 *)"net", 3, rsn, 20, NULL, 0);
        n = obw_aci_req(m, 0x20000, 7, body, bl);
        assert(n == 0xf0 && m[0x18] == 1 && !memcmp(m + 0x19, bssid, 6) && obw_g32(m + 0x1f) == 6 && m[0x5e] == 0 && m[0x5f] == 4 && obw_g16(m + 0x60) == 4 &&
               obw_g16(m + 0x62) == 32 && !memcmp(m + 0x64, pmk, 32) && obw_g16(m + 0x98) == 45000 && !memcmp(m + 0x9a, tail, sizeof tail));
        for (i = 0x25; i < 0x5e; i++)
            assert(m[i] == 0);
        assert(obw_rsn_build(&r, 1, rsn, &akm) == 20 && obw_g16(rsn + 18) == 0x008c);
        /* open: 0xd1 bytes */
        bl = obw_connect_body(body, bssid, 36, 1, 0, NULL, (const u8 *)"net", 3, NULL, 0, NULL, 0);
        assert(obw_aci_req(m, 0x20000, 8, body, bl) == 0xd3 && m[0x1f] == 36 && m[0x20] == 1 && m[0x5f] == 0 && obw_g16(m + 0x62) == 0 && obw_g16(m + 0xc1) == 0x0178);
        /* a transition network is not a plain WPA2-PSK one; SAE (spec 2.7: 5e: 03 08 04 00 00 00, then the RSN body with AKM 8, then 39 01 LL 00 PL 00 password) */
        assert(r.nakm == 2 && r.npair == 2 && !obw_rsn_plain_psk(&r));
        assert(obw_rsn_build_sae(&r, rsn, &akm) == 20 && akm == 8 && rsn[17] == 8 && obw_g16(rsn + 18) == 0x008c);
        bl = obw_connect_body(body, bssid, 6, 0, 8, NULL, (const u8 *)"net", 3, rsn, 20, (const u8 *)"secret12", 8);
        n = obw_aci_req(m, 0x20000, 9, body, bl);
        assert(n == 0xf0 + 14 && m[0x5e] == 3 && m[0x5f] == 8 && obw_g16(m + 0x60) == 4 && obw_g16(m + 0x62) == 0 && obw_g16(m + 0xc1) == 0x30 && m[0xc1 + 4 + 17] == 8 &&
               obw_g16(m + 0xd9) == 0x0139 && obw_g16(m + 0xdb) == 10 && obw_g16(m + 0xdd) == 8 && !memcmp(m + 0xdf, "secret12", 8) && obw_g16(m + 0xe7) == 0x013c &&
               obw_g16(m + 0xec) == 0x0178);
        for (i = 0x64; i < 0x94; i++)
            assert(m[i] == 0);
        {
            static const u8 plain[] = {1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 2, 0x80, 0x00};
            struct obw_rsn q;
            u8 fr[36 + 5 + sizeof ap + 2 + 3 + 3], out[128];
            u32 fl = 0, ol;
            const u8 *e;

            assert(obw_rsn_parse(plain, sizeof plain, &q) && obw_rsn_plain_psk(&q));
            memset(fr, 0, 36);
            fr[0] = 0x80;
            fl = 36;
            memcpy(fr + fl, "\x00\x03net", 5);
            fl += 5;
            fr[fl] = 0x30;
            fr[fl + 1] = sizeof ap;
            memcpy(fr + fl + 2, ap, sizeof ap);
            fl += 2 + sizeof ap;
            memcpy(fr + fl, "\xf4\x01\x20", 3); /* RSNXE */
            fl += 3;
            memcpy(fr + fl, "\x03\x01\x06", 3);
            fl += 3;
            ol = obw_frame_as_wpa2(fr, fl, out, sizeof out);
            assert(ol == 36 + 5 + 22 + 3 && obw_ie(out + 36, ol - 36, 0x30, &e) == 20 && obw_rsn_parse(e, 20, &q) && obw_rsn_plain_psk(&q) && q.caps == 0 &&
                   obw_ie(out + 36, ol - 36, 244, &e) == -1 && obw_ie(out + 36, ol - 36, 3, &e) == 1 && e[0] == 6 && obw_ie(out + 36, ol - 36, 0, &e) == 3);
            assert(obw_frame_as_wpa2(fr, fl, out, 60) == 0);
        }
        r.psk = 0;
        r.psk256 = 1;
        r.caps = 0xc0;
        assert(obw_rsn_build(&r, 0, rsn, &akm) == 20 && akm == 6 && rsn[17] == 6 && obw_g16(rsn + 18) == 0x00cc);
        r.caps = 0;
        assert(obw_rsn_build(&r, 0, rsn, &akm) == 0); /* SHA-256 AKM without protection: not a network to join */
        assert(obw_disconnect_body(body, 3) == 0x10 && obw_g16(body) == 3 && obw_g16(body + 8) == 0x0148 && obw_g16(body + 10) == 4);
    }
    { /* 802.11 <-> Ethernet II */
        static const u8 eth[] = {1, 2, 3, 4, 5, 6, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 0x08, 0x00, 0x45, 0, 0, 20, 9, 9};
        static const u8 bssid[6] = {0x10, 0x20, 0x30, 0x40, 0x50, 0x60};
        u8 d[64], e[64], q[64];
        u32 n = obw_eth_to_dot11(eth, sizeof eth, bssid, 1, d, sizeof d), tid = 9, m;

        assert(n == 24 + 8 + 6 && d[0] == 0x08 && d[1] == 0x42 && !memcmp(d + 4, eth, 6) && !memcmp(d + 10, bssid, 6) && !memcmp(d + 16, eth + 6, 6) &&
               d[24] == 0xaa && d[26] == 3 && d[29] == 0 && d[30] == 8 && d[31] == 0 && d[32] == 0x45);
        m = obw_dot11_to_eth(d, n, e, sizeof e, &tid);
        assert(m == sizeof eth && !memcmp(e, eth, m) && tid == 0);
        /* to the DS, QoS TID 5: what the adapter gets from Windows */
        memset(q, 0, sizeof q);
        q[0] = 0x88;
        q[1] = 0x01;
        memcpy(q + 4, bssid, 6);
        memcpy(q + 10, eth + 6, 6);
        memcpy(q + 16, eth, 6);
        q[24] = 5;
        memcpy(q + 26, d + 24, n - 24);
        m = obw_dot11_to_eth(q, n + 2, e, sizeof e, &tid);
        assert(m == sizeof eth && !memcmp(e, eth, m) && tid == 5);
        q[0] = 0x48; /* a null frame */
        assert(obw_dot11_to_eth(q, 24, e, sizeof e, &tid) == 0 && obw_dot11_to_eth(d, 20, e, sizeof e, &tid) == 0 && obw_dot11_to_eth(d, n, e, 10, &tid) == 0);
        /* an 802.3 length frame (LLC, no SNAP) both ways */
        memcpy(e, eth, 12);
        e[12] = 0;
        e[13] = 3;
        e[14] = 0x42;
        e[15] = 0x42;
        e[16] = 3;
        n = obw_eth_to_dot11(e, 17, bssid, 0, d, sizeof d);
        assert(n == 27 && d[1] == 0x02 && d[24] == 0x42);
        assert(obw_dot11_to_eth(d, n, q, sizeof q, &tid) == 17 && !memcmp(q, e, 17));
        assert(obw_eth_to_dot11(eth, 10, bssid, 0, d, sizeof d) == 0 && obw_eth_to_dot11(eth, sizeof eth, bssid, 0, d, 30) == 0);
    }
    { /* SHA-1 "abc"; HMAC-SHA1 RFC 2202 case 1; the PRF of IEEE 802.11i H.3 case 1; AES-128 FIPS-197 C.1; RFC 3394 4.1 */
        static const u8 sha[20] = {0xa9, 0x99, 0x3e, 0x36, 0x47, 0x06, 0x81, 0x6a, 0xba, 0x3e, 0x25, 0x71, 0x78, 0x50, 0xc2, 0x6c, 0x9c, 0xd0, 0xd8, 0x9d};
        static const u8 hm[20] = {0xb6, 0x17, 0x31, 0x86, 0x55, 0x05, 0x72, 0x64, 0xe2, 0x8b, 0xc0, 0xb6, 0xfb, 0x37, 0x8c, 0x8e, 0xf1, 0x46, 0xbe, 0x00};
        static const u8 prf[16] = {0xbc, 0xd4, 0xc6, 0x50, 0xb3, 0x0b, 0x96, 0x84, 0x95, 0x18, 0x29, 0xe0, 0xd7, 0x5f, 0x9d, 0x54};
        static const u8 ct[16] = {0x69, 0xc4, 0xe0, 0xd8, 0x6a, 0x7b, 0x04, 0x30, 0xd8, 0xcd, 0xb7, 0x80, 0x70, 0xb4, 0xc5, 0x5a};
        static const u8 wr[24] = {0x1f, 0xa6, 0x8b, 0x0a, 0x81, 0x12, 0xb4, 0x47, 0xae, 0xf3, 0x4b, 0xd8, 0xfb, 0x5a, 0x7b, 0x82, 0x9d, 0x3e, 0x86, 0x23, 0x71, 0xd2, 0xcf, 0xe5};
        struct obw_sha1 s;
        struct obw_aes a;
        u8 h[64], key[20], k16[16], pt[16], w[24];
        const u8 *piece[1] = {(const u8 *)"Hi There"};
        u32 plen[1] = {8}, i;

        obw_sha1_init(&s);
        obw_sha1_update(&s, (const u8 *)"abc", 3);
        obw_sha1_final(&s, h);
        assert(!memcmp(h, sha, 20));
        memset(key, 0x0b, 20);
        obw_hmac_sha1(key, 20, piece, plen, 1, h);
        assert(!memcmp(h, hm, 20));
        obw_prf(key, 20, "prefix", (const u8 *)"Hi There", 8, h, 64);
        assert(!memcmp(h, prf, 16));
        for (i = 0; i < 16; i++) {
            k16[i] = (u8)i;
            pt[i] = (u8)(i * 0x11);
        }
        obw_aes_key(&a, k16);
        assert(a.sb[0x53] == 0xed && a.sb[0xff] == 0x16);
        memcpy(h, pt, 16);
        obw_aes_enc(&a, h);
        assert(!memcmp(h, ct, 16));
        obw_aes_wrap(k16, pt, 2, w);
        assert(!memcmp(w, wr, 24));
    }
    puts("obwlan_host conn: ALL PASS");
    return 0;
}
