/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obwlan: the local WPA2 4-way handshake (security design (b), WIFI-PROTOCOL-SPEC.md 6.4.6). The N1 firmware runs the real handshake with the access point and
 * holds the real keys; Windows' own supplicant still expects a 4-way handshake before it authorises the port. The driver therefore plays the authenticator
 * toward Windows with the same PMK. Nothing built here is ever transmitted, and the keys Windows derives from it are accepted and never used.
 * Pure: SHA-1, HMAC-SHA1, the 802.11 PRF, AES-128 encryption, RFC 3394 key wrap, EAPOL-Key frames (descriptor version 2: HMAC-SHA1-128 MIC, AES key wrap).
 * Frames are Ethernet II (destination, source, 0x888e, EAPOL). */
#ifndef OBWLAN_WPA_H
#define OBWLAN_WPA_H
#include "obwlan_core.h"

struct obw_sha1 { u32 h[5]; u64 n; u8 buf[64]; };
OBW_INLINE u32 obw_rol(u32 v, u32 s) { return v << s | v >> (32 - s); }
OBW_INLINE void obw_sha1_block(u32 *h, const u8 *p)
{
    u32 w[80], a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f, k, t, i;

    for (i = 0; i < 16; i++)
        w[i] = (u32)p[4 * i] << 24 | (u32)p[4 * i + 1] << 16 | (u32)p[4 * i + 2] << 8 | p[4 * i + 3];
    for (; i < 80; i++)
        w[i] = obw_rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    for (i = 0; i < 80; i++) {
        if (i < 20) {
            f = (b & c) | (~b & d);
            k = 0x5a827999u;
        } else if (i < 40) {
            f = b ^ c ^ d;
            k = 0x6ed9eba1u;
        } else if (i < 60) {
            f = (b & c) | (b & d) | (c & d);
            k = 0x8f1bbcdcu;
        } else {
            f = b ^ c ^ d;
            k = 0xca62c1d6u;
        }
        t = obw_rol(a, 5) + f + e + k + w[i];
        e = d;
        d = c;
        c = obw_rol(b, 30);
        b = a;
        a = t;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
}
OBW_INLINE void obw_sha1_init(struct obw_sha1 *s)
{
    s->h[0] = 0x67452301u;
    s->h[1] = 0xefcdab89u;
    s->h[2] = 0x98badcfeu;
    s->h[3] = 0x10325476u;
    s->h[4] = 0xc3d2e1f0u;
    s->n = 0;
}
OBW_INLINE void obw_sha1_update(struct obw_sha1 *s, const u8 *p, u32 len)
{
    u32 k = (u32)(s->n & 63), i;

    s->n += len;
    for (i = 0; i < len; i++) {
        s->buf[k++] = p[i];
        if (k == 64) {
            obw_sha1_block(s->h, s->buf);
            k = 0;
        }
    }
}
OBW_INLINE void obw_sha1_final(struct obw_sha1 *s, u8 *out)
{
    u64 bits = s->n * 8;
    u8 pad = 0x80, z = 0, lenb[8];
    u32 i;

    obw_sha1_update(s, &pad, 1);
    while ((s->n & 63) != 56)
        obw_sha1_update(s, &z, 1);
    for (i = 0; i < 8; i++)
        lenb[i] = (u8)(bits >> (56 - 8 * i));
    obw_sha1_update(s, lenb, 8);
    for (i = 0; i < 5; i++) {
        out[4 * i] = (u8)(s->h[i] >> 24);
        out[4 * i + 1] = (u8)(s->h[i] >> 16);
        out[4 * i + 2] = (u8)(s->h[i] >> 8);
        out[4 * i + 3] = (u8)s->h[i];
    }
}

/* HMAC-SHA1 over up to four pieces (a piece with length 0 is skipped) */
OBW_INLINE void obw_hmac_sha1(const u8 *key, u32 klen, const u8 *const *piece, const u32 *plen, u32 n, u8 *out)
{
    struct obw_sha1 s;
    u8 k[64], pad[64], kh[20];
    u32 i;

    memset(k, 0, sizeof k);
    if (klen > 64) {
        obw_sha1_init(&s);
        obw_sha1_update(&s, key, klen);
        obw_sha1_final(&s, kh);
        memcpy(k, kh, 20);
    } else
        memcpy(k, key, klen);
    for (i = 0; i < 64; i++)
        pad[i] = k[i] ^ 0x36;
    obw_sha1_init(&s);
    obw_sha1_update(&s, pad, 64);
    for (i = 0; i < n; i++)
        obw_sha1_update(&s, piece[i], plen[i]);
    obw_sha1_final(&s, kh);
    for (i = 0; i < 64; i++)
        pad[i] = k[i] ^ 0x5c;
    obw_sha1_init(&s);
    obw_sha1_update(&s, pad, 64);
    obw_sha1_update(&s, kh, 20);
    obw_sha1_final(&s, out);
    memset(k, 0, sizeof k);
    memset(pad, 0, sizeof pad);
}

/* the 802.11 PRF: HMAC-SHA1(key, label || 0 || data || counter), concatenated */
OBW_INLINE void obw_prf(const u8 *key, u32 klen, const char *label, const u8 *data, u32 dlen, u8 *out, u32 olen)
{
    u8 zero = 0, ctr = 0, h[20];
    const u8 *piece[4];
    u32 plen[4], o;

    piece[0] = (const u8 *)label;
    plen[0] = (u32)strlen(label);
    piece[1] = &zero;
    plen[1] = 1;
    piece[2] = data;
    plen[2] = dlen;
    piece[3] = &ctr;
    plen[3] = 1;
    for (o = 0; o < olen; o += 20, ctr++) {
        obw_hmac_sha1(key, klen, piece, plen, 4, h);
        memcpy(out + o, h, olen - o < 20 ? olen - o : 20);
    }
    memset(h, 0, sizeof h);
}

/* ---- AES-128, encryption only (the key wrap needs nothing else) ---- */
OBW_INLINE u8 obw_xt(u8 v) { return (u8)(v << 1 ^ (v & 0x80 ? 0x1b : 0)); }
OBW_INLINE void obw_aes_sbox(u8 *sb)
{
    u8 p = 1, q = 1, x;

    do { /* p runs through the field by 3, q by its inverse: sb[p] = affine(q) */
        p = (u8)(p ^ obw_xt(p));
        q ^= (u8)(q << 1);
        q ^= (u8)(q << 2);
        q ^= (u8)(q << 4);
        if (q & 0x80)
            q ^= 0x09;
        x = (u8)(q ^ (u8)(q << 1 | q >> 7) ^ (u8)(q << 2 | q >> 6) ^ (u8)(q << 3 | q >> 5) ^ (u8)(q << 4 | q >> 4));
        sb[p] = (u8)(x ^ 0x63);
    } while (p != 1);
    sb[0] = 0x63;
}
struct obw_aes { u8 sb[256]; u8 rk[176]; };
OBW_INLINE void obw_aes_key(struct obw_aes *a, const u8 *key)
{
    u8 rc = 1, t[4], x;
    u32 i;

    obw_aes_sbox(a->sb);
    memcpy(a->rk, key, 16);
    for (i = 16; i < 176; i += 4) {
        memcpy(t, a->rk + i - 4, 4);
        if (i % 16 == 0) {
            x = t[0];
            t[0] = (u8)(a->sb[t[1]] ^ rc);
            t[1] = a->sb[t[2]];
            t[2] = a->sb[t[3]];
            t[3] = a->sb[x];
            rc = obw_xt(rc);
        }
        a->rk[i] = a->rk[i - 16] ^ t[0];
        a->rk[i + 1] = a->rk[i - 15] ^ t[1];
        a->rk[i + 2] = a->rk[i - 14] ^ t[2];
        a->rk[i + 3] = a->rk[i - 13] ^ t[3];
    }
}
OBW_INLINE void obw_aes_enc(const struct obw_aes *a, u8 *s)
{
    u8 t[16];
    u32 r, i, c;

    for (i = 0; i < 16; i++)
        s[i] ^= a->rk[i];
    for (r = 1; r <= 10; r++) {
        for (i = 0; i < 16; i++) /* SubBytes + ShiftRows: byte (row i % 4, column i / 4) comes from column + row */
            t[i] = a->sb[s[(i + 4 * (i % 4)) % 16]];
        if (r < 10)
            for (c = 0; c < 16; c += 4) {
                u8 a0 = t[c], a1 = t[c + 1], a2 = t[c + 2], a3 = t[c + 3], x = (u8)(a0 ^ a1 ^ a2 ^ a3);

                t[c] = (u8)(a0 ^ x ^ obw_xt((u8)(a0 ^ a1)));
                t[c + 1] = (u8)(a1 ^ x ^ obw_xt((u8)(a1 ^ a2)));
                t[c + 2] = (u8)(a2 ^ x ^ obw_xt((u8)(a2 ^ a3)));
                t[c + 3] = (u8)(a3 ^ x ^ obw_xt((u8)(a3 ^ a0)));
            }
        for (i = 0; i < 16; i++)
            s[i] = t[i] ^ a->rk[16 * r + i];
    }
}
/* RFC 3394 key wrap of n 8-byte blocks with a 16-byte key: out gets 8 * (n + 1) bytes */
OBW_INLINE void obw_aes_wrap(const u8 *kek, const u8 *in, u32 n, u8 *out)
{
    struct obw_aes a;
    u8 b[16];
    u32 i, j, t;

    obw_aes_key(&a, kek);
    memset(out, 0xa6, 8);
    memcpy(out + 8, in, 8 * n);
    for (j = 0; j < 6; j++)
        for (i = 1; i <= n; i++) {
            memcpy(b, out, 8);
            memcpy(b + 8, out + 8 * i, 8);
            obw_aes_enc(&a, b);
            t = n * j + i;
            b[7] ^= (u8)t;
            b[6] ^= (u8)(t >> 8);
            memcpy(out, b, 8);
            memcpy(out + 8 * i, b + 8, 8);
        }
    memset(&a, 0, sizeof a);
    memset(b, 0, sizeof b);
}

/* ---- EAPOL-Key ---- */
#define OBW_EK_HDR (14u + 4u)       /* Ethernet + EAPOL header */
#define OBW_EK_FIXED (OBW_EK_HDR + 95u) /* up to the key data */
#define OBW_EK_MAX 400u
#define OBW_KI_M1 0x008au /* version 2, pairwise, ack */
#define OBW_KI_M3 0x13cau /* + install, mic, secure, encrypted key data */

struct obw_auth {
    u8 pmk[32], aa[6], spa[6], anonce[32], ptk[48], gtk[16];
    u32 rc; /* replay counter of the last frame sent */
};

OBW_INLINE void obw_ek_head(u8 *e, const struct obw_auth *a, u32 info, u32 rc, u32 kdlen)
{
    memset(e, 0, OBW_EK_FIXED);
    memcpy(e, a->spa, 6);
    memcpy(e + 6, a->aa, 6);
    e[12] = 0x88;
    e[13] = 0x8e;
    e[14] = 2; /* 802.1X-2004 */
    e[15] = 3; /* EAPOL-Key */
    e[16] = (u8)((95 + kdlen) >> 8);
    e[17] = (u8)(95 + kdlen);
    e[18] = 2; /* RSN key descriptor */
    e[19] = (u8)(info >> 8);
    e[20] = (u8)info;
    e[22] = 16; /* CCMP key length */
    e[27] = (u8)(rc >> 24);
    e[28] = (u8)(rc >> 16);
    e[29] = (u8)(rc >> 8);
    e[30] = (u8)rc;
    memcpy(e + 31, a->anonce, 32);
    e[OBW_EK_HDR + 93] = (u8)(kdlen >> 8);
    e[OBW_EK_HDR + 94] = (u8)kdlen;
}
/* the MIC of a frame whose MIC field is zero: HMAC-SHA1 over the EAPOL part with the KCK, first 16 bytes */
OBW_INLINE void obw_ek_mic(const u8 *kck, const u8 *e, u32 len, u8 *mic)
{
    const u8 *piece[1];
    u32 plen[1];
    u8 h[20];

    piece[0] = e + 14;
    plen[0] = len - 14;
    obw_hmac_sha1(kck, 16, piece, plen, 1, h);
    memcpy(mic, h, 16);
}

/* message 1: the authenticator's nonce. Returns the frame length. */
OBW_INLINE u32 obw_eapol_m1(u8 *e, struct obw_auth *a)
{
    a->rc++;
    obw_ek_head(e, a, OBW_KI_M1, a->rc, 0);
    return OBW_EK_FIXED;
}

/* a frame from the supplicant: 2 = a valid message 2 (the PTK is derived from its nonce), 4 = a valid message 4, 0 = not one of ours, -1 = a bad MIC
 * (a different PMK), -2 = a key descriptor this handshake does not do */
OBW_INLINE int obw_eapol_rx(const u8 *e, u32 len, struct obw_auth *a)
{
    u8 d[76], f[OBW_EK_MAX], mic[16], ptk[48];
    u32 info, blen, rc;
    int lo;

    if (len < OBW_EK_FIXED || len > OBW_EK_MAX || e[12] != 0x88 || e[13] != 0x8e || e[15] != 3)
        return 0;
    blen = (u32)e[16] << 8 | e[17];
    if (blen < 95 || 18 + blen > len)
        return 0;
    len = 18 + blen;
    info = (u32)e[19] << 8 | e[20];
    rc = (u32)e[27] << 24 | (u32)e[28] << 16 | (u32)e[29] << 8 | e[30];
    if (e[18] != 2 || (info & 7) != 2)
        return -2;
    if ((info & 0x0188) != 0x0108 || rc != a->rc) /* pairwise, MIC, no ack; the counter of our last frame */
        return 0;
    if (!(info & 0x0200)) { /* message 2 (secure clear): derive the PTK */
        lo = memcmp(a->aa, a->spa, 6) < 0;
        memcpy(d, lo ? a->aa : a->spa, 6);
        memcpy(d + 6, lo ? a->spa : a->aa, 6);
        lo = memcmp(a->anonce, e + 31, 32) < 0;
        memcpy(d + 12, lo ? a->anonce : e + 31, 32);
        memcpy(d + 44, lo ? e + 31 : a->anonce, 32);
        obw_prf(a->pmk, 32, "Pairwise key expansion", d, 76, ptk, 48);
    } else
        memcpy(ptk, a->ptk, 48);
    memcpy(f, e, len);
    memset(f + OBW_EK_HDR + 77, 0, 16);
    obw_ek_mic(ptk, f, len, mic);
    if (memcmp(mic, e + OBW_EK_HDR + 77, 16)) {
        memset(ptk, 0, sizeof ptk);
        return -1;
    }
    memcpy(a->ptk, ptk, 48);
    memset(ptk, 0, sizeof ptk);
    return info & 0x0200 ? 4 : 2;
}

/* message 3: `ies` = the RSN element (and RSNXE when the beacon has one) exactly as Windows saw them in the beacon / probe response, then the group key in a
 * KDE, wrapped with the KEK. Returns the frame length, 0 when it does not fit. */
OBW_INLINE u32 obw_eapol_m3(u8 *e, struct obw_auth *a, const u8 *ies, u32 ies_len)
{
    static const u8 kde[8] = {0xdd, 0x16, 0x00, 0x0f, 0xac, 0x01, 0x01, 0x00}; /* GTK KDE: key id 1 */
    u8 kd[OBW_EK_MAX];
    u32 n = ies_len + 24;

    if (OBW_EK_FIXED + n + 16 > OBW_EK_MAX)
        return 0;
    memcpy(kd, ies, ies_len);
    memcpy(kd + ies_len, kde, 8);
    memcpy(kd + ies_len + 8, a->gtk, 16);
    if (n % 8) {
        kd[n++] = 0xdd;
        while (n % 8)
            kd[n++] = 0;
    }
    a->rc++;
    obw_ek_head(e, a, OBW_KI_M3, a->rc, n + 8);
    obw_aes_wrap(a->ptk + 16, kd, n / 8, e + OBW_EK_FIXED);
    obw_ek_mic(a->ptk, e, OBW_EK_FIXED + n + 8, e + OBW_EK_HDR + 77);
    memset(kd, 0, sizeof kd);
    return OBW_EK_FIXED + n + 8;
}

#endif
