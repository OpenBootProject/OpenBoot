/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* See agx_rtqfile.h. */
#include "agx_rtqfile.h"

static uint32_t ld32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t ld64(const uint8_t *p) { return (uint64_t)ld32(p) | (uint64_t)ld32(p + 4) << 32; }

uint32_t agx_rtq_crc32(uint32_t crc, const void *p, size_t n)
{
    const uint8_t *b = p;
    static uint32_t tab[256];
    static _Bool have;

    if (!have) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;

            for (int k = 0; k < 8; k++)
                c = c >> 1 ^ (0xedb88320u & (0u - (c & 1)));
            tab[i] = c;
        }
        have = 1;
    }
    crc = ~crc;
    while (n--)
        crc = tab[(crc ^ *b++) & 0xff] ^ crc >> 8;
    return ~crc;
}

int agx_rtq_parse_crc(const char *txt, size_t n, uint32_t *crc)
{
    uint32_t v = 0;

    if (!txt || n < 8)
        return -1;
    for (unsigned i = 0; i < 8; i++) {
        char c = txt[i];
        unsigned d = c >= '0' && c <= '9' ? (unsigned)(c - '0') : c >= 'a' && c <= 'f' ? (unsigned)(c - 'a' + 10) : c >= 'A' && c <= 'F' ? (unsigned)(c - 'A' + 10) : 16u;

        if (d > 15)
            return -1;
        v = v << 4 | d;
    }
    *crc = v;
    return 0;
}

int agx_rtq_path(const char *stem, const char *ext, char *out, size_t cap)
{
    const char *d = "/agxreplay/";
    size_t o = 0;

    if (!stem || !ext || !out)
        return -1;
    for (int k = 0; k < 3; k++)
        for (const char *p = k == 0 ? d : k == 1 ? stem : ext; *p; p++, o++) {
            if (o + 1 >= cap)
                return -1;
            out[o] = *p;
        }
    out[o] = 0;
    return 0;
}

enum { S_ST, S_PRE, S_CODE, S_CHNK, S_MAP, S_REL, S_LOW, S_LCHK, S_UW, S_EXP, S_DATA, S_N };
static const char *const tag[S_N] = {"ST  ", "PRE ", "CODE", "CHNK", "MAP ", "REL ", "LOW ", "LCHK", "UW  ", "EXP ", "DATA"};
static const uint32_t esz[S_N] = {1, 1, 1, 12, 16, 24, 16, 12, 16, 4, 1}; /* bytes per element of each section */

/* a bump allocator over the work area */
struct arena {
    uint8_t *p;
    size_t left;
};
static void *take(struct arena *a, size_t n)
{
    void *r = a->p;

    n = (n + 7) & ~(size_t)7;
    if (n > a->left)
        return NULL;
    a->p += n;
    a->left -= n;
    return r;
}

/* [off, off + n) inside the replay image: the area (span bytes from 0) or the big region (AGX_KSM_BIG_OFF .. + big) */
static _Bool in_img(uint32_t off, uint32_t n, uint32_t span, uint32_t big)
{
    if (off < span)
        return n <= span - off;
    if (off >= AGX_KSM_BIG_OFF && off - AGX_KSM_BIG_OFF < big)
        return n <= big - (off - AGX_KSM_BIG_OFF);
    return 0;
}

#define FAIL(w) do { *why = (w); return NULL; } while (0)

struct agx_rtq *agx_rtq_open(const void *buf, size_t len, void *work, size_t worklen, const char *name, const char **why)
{
    const uint8_t *b = buf;
    struct arena ar = {work, worklen};
    uint32_t sec_off[S_N], sec_len[S_N], sec_cnt[S_N];
    uint32_t nsec, total, st_len, code_len, nexp, span, low_bytes, nlow, nuw, big;
    struct agx_rtq *q;
    const char *dummy;
    uint32_t m[0x100 / 4];

    if (!why)
        why = &dummy;
    if (!b || !work || ((uintptr_t)work & 7))
        FAIL("size");
    if (len < 0x140 || len > 0xffffffffu)
        FAIL("size");
    if (b[0] != 'A' || b[1] != 'G' || b[2] != 'X' || b[3] != 'R' || b[4] != 'T' || b[5] != 'Q' || b[6] != '0' || b[7] != '1')
        FAIL("magic");
    if (ld32(b + 8) != 1)
        FAIL("version");
    total = ld32(b + 0xc);
    if (total != len)
        FAIL("length");
    if (agx_rtq_crc32(0, b + AGX_RTQ_HDR, len - AGX_RTQ_HDR) != ld32(b + 0x10))
        FAIL("crc");
    nsec = ld32(b + 0x1c);
    if (nsec != S_N || 0x140u + 16u * nsec > len)
        FAIL("sections");
    for (unsigned i = 0; i < S_N; i++) {
        sec_off[i] = sec_len[i] = sec_cnt[i] = 0;
    }
    for (unsigned i = 0; i < nsec; i++) {
        const uint8_t *e = b + 0x140 + 16 * i;
        unsigned k;

        for (k = 0; k < S_N; k++)
            if (e[0] == (uint8_t)tag[k][0] && e[1] == (uint8_t)tag[k][1] && e[2] == (uint8_t)tag[k][2] && e[3] == (uint8_t)tag[k][3])
                break;
        if (k == S_N || sec_off[k] != 0)
            FAIL("sections"); /* unknown or duplicate tag */
        sec_off[k] = ld32(e + 4);
        sec_len[k] = ld32(e + 8);
        sec_cnt[k] = ld32(e + 12);
        if (sec_off[k] < 0x140u + 16u * nsec || sec_off[k] > len || sec_len[k] > len - sec_off[k])
            FAIL("sections");
        if ((uint64_t)sec_cnt[k] * esz[k] != sec_len[k] && k != S_ST && k != S_PRE && k != S_CODE && k != S_DATA)
            FAIL("sections");
        if ((k == S_ST || k == S_PRE || k == S_CODE || k == S_DATA) && sec_cnt[k] != sec_len[k])
            FAIL("sections");
    }
    for (unsigned i = 0; i < S_N; i++)
        if (sec_off[i] == 0)
            FAIL("sections");
    for (unsigned i = 0; i < 0x100 / 4; i++)
        m[i] = ld32(b + AGX_RTQ_HDR + 4 * i);
    st_len = m[0x54 / 4];
    code_len = m[0x58 / 4];
    nexp = m[0x5c / 4];
    span = m[0x64 / 4];
    low_bytes = m[0x7c / 4];
    big = m[0x80 / 4];
    nlow = sec_cnt[S_LOW];
    nuw = sec_cnt[S_UW];
    if (st_len != sec_len[S_ST] || st_len < 16 || st_len > AGX_RP2_ST_MAX || sec_len[S_PRE] != 0x40 || code_len != sec_len[S_CODE] || code_len < 24 || code_len > 0xffff)
        FAIL("meta");
    if (nexp != sec_cnt[S_EXP] || nexp == 0 || nexp > 4096 || span == 0 || span > 0x20000u || (span & (AGX_RP2_PAGE - 1)) || m[0x60 / 4] > span || 4u * nexp > span - m[0x60 / 4])
        FAIL("meta");
    if (m[0x48 / 4] > 0xffff || m[0x70 / 4] > 0xffff || m[0x74 / 4] > 0xffff || m[0x78 / 4] > 0xffff || m[0x70 / 4] > m[0x74 / 4] || m[0x74 / 4] > st_len)
        FAIL("meta");
    if (big > AGX_KSM_BIG_BYTES || (big & (AGX_RP2_PAGE - 1)))
        FAIL("meta");
    if (nlow == 0 || nlow > 16 || nuw > 32 || sec_cnt[S_MAP] == 0 || sec_cnt[S_MAP] > (span + big) / AGX_RP2_PAGE || sec_cnt[S_REL] > 512 || sec_cnt[S_CHNK] > 256 || sec_cnt[S_LCHK] > 1024)
        FAIL("meta");
    if (ld32(b + 0x20) == 0 || !in_img(ld32(b + 0x24), ld32(b + 0x20), span, big))
        FAIL("bounds");
    q = take(&ar, sizeof *q);
    if (!q)
        FAIL("work");
    {
        struct agx_rp2_chunk *ch = take(&ar, sizeof *ch * (sec_cnt[S_CHNK] + 1)), *lc = take(&ar, sizeof *lc * (sec_cnt[S_LCHK] + 1));
        struct agx_rp2_map *mp = take(&ar, sizeof *mp * sec_cnt[S_MAP]);
        struct agx_rp2_rel *rl = take(&ar, sizeof *rl * (sec_cnt[S_REL] + 1));
        struct agx_rp2_low *lw = take(&ar, sizeof *lw * nlow);
        uint64_t *uw = take(&ar, 16u * (nuw + 1));
        uint32_t *ex = take(&ar, 4u * nexp);

        if (!ch || !lc || !mp || !rl || !lw || !uw || !ex)
            FAIL("work");
        for (unsigned k = 0; k < 2; k++) {
            const unsigned s = k ? S_LCHK : S_CHNK;
            struct agx_rp2_chunk *o = k ? lc : ch;

            for (uint32_t i = 0; i < sec_cnt[s]; i++) {
                const uint8_t *e = b + sec_off[s] + 12 * i;
                const uint32_t d = ld32(e), n = ld32(e + 4), off = ld32(e + 8);

                if ((k ? (d > low_bytes || n > low_bytes - d) : !in_img(d, n, span, big)) || off < sec_off[S_DATA] || off > sec_off[S_DATA] + sec_len[S_DATA] || n > sec_off[S_DATA] + sec_len[S_DATA] - off)
                    FAIL("bounds");
                o[i].dst = d;
                o[i].len = n;
                o[i].data = b + off;
            }
        }
        for (uint32_t i = 0; i < sec_cnt[S_MAP]; i++) {
            const uint8_t *e = b + sec_off[S_MAP] + 16 * i;

            mp[i].src = ld64(e);
            mp[i].dst = ld32(e + 8);
            if (!in_img(mp[i].dst, AGX_RP2_PAGE, span, big) || (mp[i].dst & (AGX_RP2_PAGE - 1)))
                FAIL("bounds");
        }
        for (uint32_t i = 0; i < sec_cnt[S_REL]; i++) {
            const uint8_t *e = b + sec_off[S_REL] + 24 * i;
            const uint32_t kind = ld32(e), site = ld32(e + 4), site2 = ld32(e + 8);

            if (kind < AGX_RP2_PAIR || kind > AGX_RP2_JMP)
                FAIL("bounds");
            if (kind == AGX_RP2_Q64) {
                if (!in_img(site, 8, span, big))
                    FAIL("bounds");
            } else if (kind == AGX_RP2_JMP) {
                if (site > st_len - 10 || site2 > code_len)
                    FAIL("bounds");
            } else if (kind == AGX_RP2_SHADER) {
                if (site > st_len - 8 || site2 > code_len)
                    FAIL("bounds");
            } else if (kind == AGX_RP2_PAIR || kind == AGX_RP2_PAIRB || kind == AGX_RP2_HELPER) {
                if (site > st_len - 8 || site2 > st_len - 8)
                    FAIL("bounds");
            } else {
                FAIL("bounds"); /* texture / reciprocal / indirect relocations are not in a Q4 container */
            }
            rl[i].kind = kind;
            rl[i].site = site;
            rl[i].site2 = site2;
            rl[i].src = ld64(e + 16);
        }
        for (uint32_t i = 0; i < nlow; i++) {
            const uint8_t *e = b + sec_off[S_LOW] + 16 * i;

            lw[i].gpu = ld64(e);
            lw[i].bytes = ld32(e + 8);
            lw[i].off = ld32(e + 12);
            if (lw[i].bytes == 0 || lw[i].off > low_bytes || lw[i].bytes > low_bytes - lw[i].off)
                FAIL("bounds");
        }
        for (uint32_t i = 0; i < nuw; i++) {
            uw[2 * i] = ld64(b + sec_off[S_UW] + 16 * i);
            uw[2 * i + 1] = ld64(b + sec_off[S_UW] + 16 * i + 8);
        }
        for (uint32_t i = 0; i < nexp; i++)
            ex[i] = ld32(b + sec_off[S_EXP] + 4 * i);
        q->scene = ld32(b + 0x14);
        q->variant = ld32(b + 0x18);
        q->api_size = ld32(b + 0x20);
        q->as_off = ld32(b + 0x24);
        q->rp2 = (struct agx_rp2){0};
        q->rp2.st = b + sec_off[S_ST];
        q->rp2.st_len = (uint16_t)st_len;
        q->rp2.pre = b + sec_off[S_PRE];
        q->rp2.code = b + sec_off[S_CODE];
        q->rp2.code_len = (uint16_t)code_len;
        q->rp2.chunks = ch;
        q->rp2.nchunks = sec_cnt[S_CHNK];
        q->rp2.map = mp;
        q->rp2.nmap = sec_cnt[S_MAP];
        q->rp2.rel = rl;
        q->rp2.nrel = sec_cnt[S_REL];
        q->rp2.exp = ex;
        q->rp2.nexp = nexp;
        q->rp2.out_off = m[0x60 / 4];
        q->rp2.span = span;
        q->rp2.tab_va = ld64(b + AGX_RTQ_HDR + 0x68);
        q->rp2.tail_lo = (uint16_t)m[0x70 / 4];
        q->rp2.tail_hi = (uint16_t)m[0x74 / 4];
        q->rp2.tpr_off = (uint16_t)m[0x78 / 4];
        q->rp2.low = lw;
        q->rp2.nlow = nlow;
        q->rp2.lchunks = lc;
        q->rp2.nlchunks = sec_cnt[S_LCHK];
        q->rp2.low_bytes = low_bytes;
        q->rp2.uw = uw;
        q->rp2.nuw = nuw;
        q->cfg = (struct agx_ktab_cfg){0};
        for (unsigned i = 0; i < 3; i++) {
            q->cfg.grid[i] = m[0x30 / 4 + i];
            q->cfg.local[i] = m[0x3c / 4 + i];
        }
        q->cfg.w0bits = (uint16_t)m[0x48 / 4];
        q->cfg.nbuf = 4;
        q->cfg.nout = (uint16_t)nexp;
        q->cfg.rp2 = &q->rp2;
        q->cfg.w1t = m[0x4c / 4];
        q->cfg.w10x = m[0x50 / 4];
        q->cfg.big_bytes = big;
        q->ent = (struct agx_ktab_ent){0};
        q->ent.name = name;
        q->ent.len = (uint16_t)code_len;
        q->ent.code = q->rp2.code;
        q->ent.cfg = &q->cfg;
    }
    return q;
}
