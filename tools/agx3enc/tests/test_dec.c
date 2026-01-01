// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Test of the ported decoder against the oracle: test_dec DYLIB|- CASES.tsv OUT.tsv
   CASES rows as tests/make_cases.py writes them (group source id hex opcode ops oracle_encoding; opcode -1 = the oracle cannot decode the bytes).
   OUT: group source id hex status detail    status OK = same opcode and operands as the oracle, DIFF, NODEC (port refuses; oracle decodes), EXTRA (port decodes; oracle refuses), BOTH-NODEC.
   With the next stage: decoded operands re-encoded with the ported encoder must give the original bytes: status RT-OK / RT-DIFF (counted, appended to detail). */
#include "../src/port/agx3_ref.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int unhex(const char *h, uint8_t *o, int max)
{
    int n = 0;
    while (h[0] && h[1] && n < max) { unsigned v; if (sscanf(h, "%2x", &v) != 1) break; o[n++] = (uint8_t)v; h += 2; }
    return n;
}
static void tohex(const uint8_t *b, int n, char *o) { for (int i = 0; i < n; i++) sprintf(o + 2 * i, "%02x", b[i]); o[2 * n] = 0; }

/* two 8-byte words are equal, or both are pointers into a heap (values that differ between the oracle's and this process's heap) */
static int words_eq(const uint8_t *a, const uint8_t *b, int n)
{
    for (int i = 0; i + 8 <= n; i += 8) {
        uint64_t x, y; memcpy(&x, a + i, 8); memcpy(&y, b + i, 8);
        if (x == y) continue;
        int xi = x >= 0x200000000ULL && x < 0x300000000ULL, yi = y >= 0x200000000ULL && y < 0x300000000ULL;
        if (!xi && !yi && x >= 0x10000000ULL && y >= 0x10000000ULL) continue;
        return 0;
    }
    return 1;
}

int main(int argc, char **argv)
{
    if (argc < 4) { fprintf(stderr, "usage: test_dec DYLIB|- CASES OUT\n"); return 2; }
    if (agx3_ref_init(strcmp(argv[1], "-") ? argv[1] : NULL)) { fprintf(stderr, "image load failed\n"); return 1; }
    FILE *f = fopen(argv[2], "r"), *o = fopen(argv[3], "w");
    if (!f || !o) return 1;
    static char line[1 << 16];
    long n = 0, ok = 0, diff = 0, nodec = 0, extra = 0, both = 0, rtok = 0, rtdiff = 0;
    while (fgets(line, sizeof line, f)) {
        char *fld[7], *p = line;
        for (int i = 0; i < 7; i++) {
            fld[i] = p;
            char *t = strchr(p, '\t');
            if (!t) { char *nl = strchr(p, '\n'); if (nl) *nl = 0; for (int j = i + 1; j < 7; j++) fld[j] = p + strlen(p); break; }
            *t = 0; p = t + 1;
        }
        { char *nl = strchr(fld[6], '\n'); if (nl) *nl = 0; }
        n++;
        long opc = atol(fld[4]);
        uint8_t code[64];
        int len = unhex(fld[3], code, 32);
        agx3_ref_inst in;
        memset(&in, 0, sizeof in);
        int got = agx3_ref_decode(code, (uint32_t)len, &in);
        const char *st = "OK";
        char det[256] = "";
        if (opc < 0) { st = got ? "EXTRA" : "BOTH-NODEC"; if (got) extra++; else both++; }
        else if (!got) { st = "NODEC"; nodec++; }
        else {
            int same = (long)in.opcode == opc;
            /* parse the oracle operand list */
            uint32_t k = 0;
            for (char *s = fld[5]; *s && same;) {
                int kind = (int)strtol(s, &s, 10);
                if (*s != ':') { same = 0; break; }
                s++;
                if (k >= in.nops || in.ops[k].kind != kind) { same = 0; break; }
                if (kind == 5) {
                    char *c1 = strchr(s, ':'), *e = c1 ? strchr(c1 + 1, ':') : NULL;
                    char *c2 = e ? e : NULL;
                    (void)c2;
                    uint8_t ob[0x28], ib[0x28];
                    if (!c1) { same = 0; break; }
                    *c1 = 0;
                    char *c3 = strchr(c1 + 1, ',');
                    if (c3) *c3 = 0;
                    unhex(s, ob, 0x28); unhex(c1 + 1, ib, 0x28);
                    const uint8_t *po = (const uint8_t *)(uintptr_t)in.ops[k].value;
                    uint64_t ip; memcpy(&ip, po + 0x18, 8);
                    const uint8_t *pi = (const uint8_t *)(uintptr_t)ip;
                    if (!words_eq(ob, po, 0x28) || !pi || !words_eq(ib, pi, 0x28)) same = 0;
                    if (c3) { *c3 = ','; s = c3; } else s = c1 + 1 + strlen(c1 + 1);
                } else {
                    uint64_t v = strtoull(s, &s, 10);
                    if (in.ops[k].value != v) same = 0;
                }
                k++;
                if (*s == ',') s++;
            }
            if (same && k != in.nops) same = 0;
            if (in.size != (uint32_t)len) { same = 0; sprintf(det, "size %u != %d", in.size, len); }
            if (same) {
                ok++;
                /* decode -> encode round trip with the ported halves */
                uint8_t re[32];
                int rl = 0;
                if (in.nops <= 24) rl = agx3_ref_encode(in.opcode, in.ops, in.nops, re);
                if (rl == len && !memcmp(re, code, (size_t)len)) rtok++; else { rtdiff++; char hx[80]; tohex(re, rl > 32 ? 32 : rl, hx); snprintf(det, sizeof det, "RT-DIFF got %s", hx); st = "RT-DIFF"; }
            } else { st = "DIFF"; diff++; if (!det[0]) snprintf(det, sizeof det, "opc %u/%ld nops %u", in.opcode, opc, in.nops); }
        }
        fprintf(o, "%s\t%s\t%s\t%s\t%s\t%s\n", fld[0], fld[1], fld[2], fld[3], st, det);
    }
    printf("cases %ld  same-as-oracle %ld  differ %ld  port-refuses %ld  port-extra %ld  both-refuse %ld  roundtrip-ok %ld  roundtrip-diff %ld\n", n, ok, diff, nodec, extra, both, rtok, rtdiff);
    return 0;
}
