// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Host tests of agx3enc over the corpora (TSV files made by export_corpus.py).
 *
 *   test_corpus rt  FILE...   round trip: every instruction  bytes -> decode -> encode  must give the same bytes.
 *                             "raw": layout variant of the decoder (the inverse of decode); "canon": the encoder chooses length + variant from the operands only.
 *   test_corpus cmp FILE...   compiler output: operand text -> encode must give the bytes the black box produced for the same text.
 * Output: summary numbers, per-id table (-t FILE), mismatch list (-m FILE).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx3enc.h"

#define MAXID 65536
typedef struct { unsigned n, dec_ok, raw_ok, canon_ok, canon_len_ok, canon_refused, canon_other, text_same; } idstat;
static idstat st[MAXID];
static unsigned long long tot, dec_fail, raw_bad, raw_ok_n, canon_ok_n, canon_len_ok_n, canon_ref_n, canon_other_n, noid_n;

static int unhex(const char *s, uint8_t *b, int max)
{
    int n = 0;
    while (s[0] && s[1] && n < max) {
        unsigned v;
        if (sscanf(s, "%2x", &v) != 1) break;
        b[n++] = (uint8_t)v; s += 2;
    }
    return n;
}
static void hexs(const uint8_t *b, int n, char *o) { int i; for (i = 0; i < n; i++) sprintf(o + 2 * i, "%02x", b[i]); o[2 * n] = 0; }

static int split(char *line, char **f, int max)
{
    int n = 0; char *p = line;
    while (n < max) { f[n++] = p; p = strchr(p, '\t'); if (!p) break; *p++ = 0; }
    return n;
}

static FILE *mf;
static void report_mm(const char *kind, const char *grp, const char *src, int id, const char *hx, const char *got, const char *txt)
{
    if (mf) fprintf(mf, "%s\t%s\t%s\t%d\t%s\t%s\t%s\n", kind, grp, src, id, hx, got, txt);
}

typedef struct { char grp[48]; unsigned n, dec_ok, raw_ok, canon_ok, canon_len_ok, refused, differ; } grpstat;
static grpstat gs[512]; static int ngs;
static grpstat *gfind(const char *g)
{
    int i;
    for (i = 0; i < ngs; i++) if (strcmp(gs[i].grp, g) == 0) return &gs[i];
    memset(&gs[ngs], 0, sizeof gs[ngs]); snprintf(gs[ngs].grp, sizeof gs[ngs].grp, "%s", g);
    return &gs[ngs++];
}

static void do_rt(char **f, int nf)
{
    uint8_t b[64], o[64], o2[64];
    agx3_insn in, in2;
    int len, id, r;
    char hx[200], got[200];
    grpstat *g;
    (void)nf;
    id = atoi(f[2]);
    len = unhex(f[3], b, 64);
    g = gfind(f[0]);
    tot++; g->n++;
    if (id >= 0 && id < MAXID) st[id].n++;
    if (len <= 0 || len > AGX3_MAXLEN) { dec_fail++; report_mm("DEC-LEN", f[0], f[1], id, f[3], "", f[4]); return; }
    memset(&in, 0, sizeof in);
    r = agx3_decode(b, (size_t)len, len, &in);
    if (r != len) {
        dec_fail++;
        if (!agx3_have_id((unsigned)id)) noid_n++;
        report_mm(agx3_have_id((unsigned)id) ? "DEC-FAIL" : "NO-ID", f[0], f[1], id, f[3], "", f[4]);
        return;
    }
    if (id >= 0 && id < MAXID) st[id].dec_ok++;
    g->dec_ok++;
    r = agx3_encode_variant(&in, o);
    if (r == len && memcmp(o, b, (size_t)len) == 0) { raw_ok_n++; g->raw_ok++; if (id >= 0 && id < MAXID) st[id].raw_ok++; }
    else { raw_bad++; hexs(b, len, hx); if (r > 0) hexs(o, r, got); else snprintf(got, sizeof got, "err%d", r); report_mm("RAW-MISMATCH", f[0], f[1], id, hx, got, f[4]); }
    /* canonical: the encoder alone, no variant, no length */
    in2 = in; in2.length = 0; in2.variant = 0;
    r = agx3_encode_ex(&in2, o2, 0);
    if (r == len && memcmp(o2, b, (size_t)len) == 0) { canon_ok_n++; g->canon_ok++; if (id >= 0 && id < MAXID) st[id].canon_ok++; return; }
    in2 = in; in2.length = (uint8_t)len; in2.variant = 0;
    r = agx3_encode_ex(&in2, o2, 0);
    if (r == len && memcmp(o2, b, (size_t)len) == 0) { canon_len_ok_n++; g->canon_len_ok++; if (id >= 0 && id < MAXID) st[id].canon_len_ok++; return; }
    if (r < 0) { canon_ref_n++; g->refused++; if (id >= 0 && id < MAXID) st[id].canon_refused++; }
    else { canon_other_n++; g->differ++; if (id >= 0 && id < MAXID) st[id].canon_other++; hexs(b, len, hx); hexs(o2, r, got); report_mm("CANON-DIFF", f[0], f[1], id, hx, got, f[4]); }
}

static unsigned long long c_same, c_diff, c_ref, c_forced, c_rt_bad, c_noid, c_parse;
static void do_cmp(char **f, int nf)
{
    uint8_t b[64], o[64];
    agx3_insn in;
    int len, r, id;
    char hx[200], got[200];
    grpstat *g = gfind(f[0]);
    uint8_t dd[64]; agx3_insn d2; int rr;
    (void)nf;
    len = unhex(f[3], b, 64);
    id = atoi(f[2]);
    g->n++; tot++;
    if (id >= 0 && id < MAXID) st[id].n++;
    r = agx3_parse(f[4], &in);
    if (r) { c_parse++; g->refused++; report_mm("PARSE", f[0], f[1], id, f[3], agx3_strerror(r), f[4]); return; }
    in.length = 0;
    r = agx3_encode_ex(&in, o, 0);
    if (r == len && memcmp(o, b, (size_t)len) == 0) { c_same++; g->canon_ok++; if (id >= 0 && id < MAXID) st[id].text_same++; goto rtcheck; }
    in.length = (uint8_t)len; in.variant = 0;
    r = agx3_encode_ex(&in, o, 0);
    if (r == len && memcmp(o, b, (size_t)len) == 0) { c_forced++; g->canon_len_ok++; if (id >= 0 && id < MAXID) st[id].text_same++; goto rtcheck; }
    if (r < 0) { c_ref++; g->refused++; report_mm("REFUSED", f[0], f[1], id, f[3], agx3_strerror(r), f[4]); if (!agx3_have_id((unsigned)id)) c_noid++; return; }
    c_diff++; g->differ++; hexs(b, len, hx); hexs(o, r, got); report_mm("DIFFERENT", f[0], f[1], id, hx, got, f[4]);
    return;
rtcheck:
    rr = agx3_decode(b, (size_t)len, len, &d2);
    if (rr == len) {
        int r2 = agx3_encode_variant(&d2, dd);
        if (r2 != len || memcmp(dd, b, (size_t)len)) { c_rt_bad++; }
    } else c_rt_bad++;
}

int main(int argc, char **argv)
{
    int mode = 0, i;
    const char *tf = NULL, *mfn = NULL;
    FILE *fp; static char line[8192]; char *f[8];
    if (argc < 3) { fprintf(stderr, "usage: test_corpus rt|cmp [-t table.tsv] [-m mismatches.tsv] FILE...\n"); return 2; }
    mode = strcmp(argv[1], "cmp") == 0;
    for (i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "-t")) { tf = argv[++i]; continue; }
        if (!strcmp(argv[i], "-m")) { mfn = argv[++i]; mf = fopen(mfn, "w"); continue; }
        fp = fopen(argv[i], "r");
        if (!fp) { perror(argv[i]); return 2; }
        while (fgets(line, sizeof line, fp)) {
            size_t n = strlen(line);
            while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
            if (split(line, f, 8) < 5) continue;
            if (mode) do_cmp(f, 5); else do_rt(f, 5);
        }
        fclose(fp);
    }
    if (!mode) {
        unsigned kinds = 0, kinds_dec = 0, kinds_all_raw = 0, kinds_all_canon = 0;
        printf("instructions %llu; decode failed %llu (of which id not in the table %llu); raw round trip ok %llu, mismatch %llu; "
               "canonical encode ok %llu (+%llu only with the length given), refused %llu, differ %llu\n",
               tot, dec_fail, noid_n, raw_ok_n, raw_bad, canon_ok_n, canon_len_ok_n, canon_ref_n, canon_other_n);
        for (i = 0; i < ngs; i++)
            printf("  group %-16s n %7u dec_ok %7u raw_ok %7u canon_ok %7u +len %5u refused %5u differ %5u\n", gs[i].grp, gs[i].n, gs[i].dec_ok, gs[i].raw_ok, gs[i].canon_ok, gs[i].canon_len_ok, gs[i].refused, gs[i].differ);
        for (i = 0; i < MAXID; i++) if (st[i].n) {
            kinds++; if (st[i].dec_ok) kinds_dec++;
            if (st[i].raw_ok == st[i].n) kinds_all_raw++;
            if (st[i].canon_ok + st[i].canon_len_ok == st[i].n) kinds_all_canon++;
        }
        printf("distinct ids in corpus %u; with a table entry (decoded at least once) %u; every instance raw-ok %u; every instance canonical-ok %u\n", kinds, kinds_dec, kinds_all_raw, kinds_all_canon);
    } else {
        printf("instructions %llu: same bytes %llu (+%llu with the length forced), DIFFERENT %llu, refused %llu (id not in table %llu), parse failures %llu; decode->encode failures among the same %llu\n",
               tot, c_same, c_forced, c_diff, c_ref, c_noid, c_parse, c_rt_bad);
        for (i = 0; i < ngs; i++)
            printf("  group %-20s n %6u same %6u +len %5u refused %5u differ %5u\n", gs[i].grp, gs[i].n, gs[i].canon_ok, gs[i].canon_len_ok, gs[i].refused, gs[i].differ);
    }
    if (tf) {
        FILE *t = fopen(tf, "w");
        if (t) {
            fprintf(t, "id\tname\tn\tdec_ok\traw_ok\tcanon_ok\tcanon_len_ok\tcanon_refused\tcanon_differ\ttext_same\n");
            for (i = 0; i < MAXID; i++) if (st[i].n)
                fprintf(t, "%d\t%s\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\n", i, agx3_id_name((unsigned)i), st[i].n, st[i].dec_ok, st[i].raw_ok, st[i].canon_ok, st[i].canon_len_ok, st[i].canon_refused, st[i].canon_other, st[i].text_same);
            fclose(t);
        }
    }
    if (mf) fclose(mf);
    return 0;
}
