// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* SHADERCACHE with the real compiler (`make -C tests/agxumd_host shcache_lib`, not in `make test`: the compiler library is a build input outside this repository).
 * The shader corpus of the byte-identity checks (PSUAV.md / TEXOPS.md ident.sh: gg5spec + texops dxilconv outputs, the host .cso, the 320 coverage-corpus containers) goes through agx_rtc_get
 * three times per mask: no disk cache (the bit-clear path), disk cache cold (empty directory), disk cache warm (a fresh agx_rtc = a new process).  Every result, refusals included, must be the same
 * in all three, byte for byte; the warm pass must take every compiled program from the disk.  Then a changed mask and a changed build id must miss.  Prints the times of the passes. */
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "agx_test.h"
#include "agxumd_gg.h"
#include "agxumd_rtc.h"

#define MAXF 1024
typedef struct shader { char path[512]; uint8_t *b; size_t n; int stage; } shader;
typedef struct result { int rc; char why[512]; agx_rtc_prog p; uint8_t *code, *record; } result;

static shader g_sh[MAXF];
static int g_n;

static uint8_t *slurp(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    uint8_t *b;
    long n;

    if (!f) return NULL;
    fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET);
    b = malloc(n ? (size_t)n : 1);
    if (!b || fread(b, 1, (size_t)n, f) != (size_t)n) { fclose(f); free(b); return NULL; }
    fclose(f);
    *len = (size_t)n;
    return b;
}

/* the stage from the file name, as ident.sh */
static int stage_of(const char *name)
{
    int st = AGX_RTC_PS;

    if (strstr(name, ".cs.")) st = AGX_RTC_CS;
    else if (strstr(name, ".vs.")) st = AGX_RTC_VS;
    else if (strstr(name, ".ps.")) st = AGX_RTC_PS;
    if (strstr(name, "cs5") || strstr(name, "_cs.") || strstr(name, "cs_")) st = AGX_RTC_CS;
    else if (strstr(name, "vs4") || strstr(name, "vs5") || strstr(name, "_vs.") || strstr(name, "vs_")) st = AGX_RTC_VS;
    return st;
}

/* the stage from the program version of a bare DXIL program or of a DXBC container (SHEX / SHDR / DXIL part: type in bits 16..31: 0 pixel, 1 vertex, 5 compute); -1 = another stage, 0 = no container (use the name) */
static int stage_of_container(const uint8_t *b, size_t n)
{
    uint32_t parts, i;

    if (n >= 12 && memcmp(b + 8, "DXIL", 4) == 0) {        /* the bare program of ConvertInDriver: program version first */
        uint32_t v;

        memcpy(&v, b, 4);
        v >>= 16;
        return v == 0 ? AGX_RTC_PS : v == 1 ? AGX_RTC_VS : v == 5 ? AGX_RTC_CS : -1;
    }
    if (n < 32 || memcmp(b, "DXBC", 4) != 0)
        return 0;
    memcpy(&parts, b + 28, 4);
    for (i = 0; i < parts && 32 + 4 * (size_t)i + 4 <= n; i++) {
        uint32_t off, type;

        memcpy(&off, b + 32 + 4 * i, 4);
        if ((size_t)off + 12 > n)
            break;
        if (memcmp(b + off, "SHEX", 4) && memcmp(b + off, "SHDR", 4) && memcmp(b + off, "DXIL", 4))
            continue;
        memcpy(&type, b + off + 8, 4);
        type >>= 16;
        return type == 0 ? AGX_RTC_PS : type == 1 ? AGX_RTC_VS : type == 5 ? AGX_RTC_CS : -1;
    }
    return 0;
}

static int name_cmp(const void *a, const void *b) { return strcmp(((const shader *)a)->path, ((const shader *)b)->path); }

static void add_dir(const char *dir, const char *suffix)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    int first = g_n;

    if (!d) return;
    while ((e = readdir(d)) != NULL && g_n < MAXF) {
        size_t l = strlen(e->d_name), sl = strlen(suffix);
        shader *s = &g_sh[g_n];

        if (e->d_name[0] == '.' || l < sl || strcmp(e->d_name + l - sl, suffix) != 0)
            continue;
        snprintf(s->path, sizeof s->path, "%s/%s", dir, e->d_name);
        s->b = slurp(s->path, &s->n);
        if (!s->b || !s->n) { free(s->b); continue; }
        s->stage = stage_of_container(s->b, s->n);
        if (s->stage < 0) { free(s->b); continue; }      /* geometry / hull / domain: not a stage of this test */
        if (s->stage == 0)
            s->stage = stage_of(e->d_name);
        g_n++;
    }
    closedir(d);
    qsort(g_sh + first, (size_t)(g_n - first), sizeof *g_sh, name_cmp);
}

static void load_corpus(void)
{
    const char *cov = getenv("SHC_COV_DIR");

    if (g_n) return;
    add_dir("./scratch/gg5spec/dx", ".drv.bin");
    add_dir("./scratch/texops/dx", ".drv.bin");
    add_dir("data", ".cso");
    add_dir(cov ? cov : "./scratch/agx-cov-corpus/dxil", "");
}

static int key_of(const shader *s, agx_rtc_key *k, char *why, size_t cap)
{
    agx_rtc_pso pso;

    memset(k, 0, sizeof *k);
    if (s->stage == AGX_RTC_CS) { agx_rtc_cs_key(k); return 0; }
    if (s->stage == AGX_RTC_VS) return agx_rtc_vs_key_ex(s->b, s->n, NULL, 0, NULL, k, why, cap);
    memset(&pso, 0, sizeof pso);
    pso.num_rt = 1;
    pso.rtv_format[0] = 28;                               /* R8G8B8A8_UNORM */
    return agx_rtc_ps_key(&pso, k, why, cap);
}

static double now_ms(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

/* one pass over the corpus with a fresh agx_rtc (= one process); dir NULL = no disk cache.  Returns ms; *nprog = programs compiled or loaded */
static double pass(result *out, const char *dir, const char *build_id, uint32_t *disk_hits, uint32_t *compiles)
{
    agx_rtc *r = agx_rtc_create(NULL, NULL);
    double t0;
    int i;

    if (dir)
        CHECK_EQ(agx_rtc_set_disk_cache(r, dir, NULL, 0, build_id), 0);
    t0 = now_ms();
    for (i = 0; i < g_n; i++) {
        agx_rtc_key k;
        const agx_rtc_prog *p = NULL;
        result *o = &out[i];

        memset(o, 0, sizeof *o);
        o->rc = key_of(&g_sh[i], &k, o->why, sizeof o->why);
        if (o->rc == 0)
            o->rc = agx_rtc_get(r, g_sh[i].b, g_sh[i].n, 0x5c00 + (uint64_t)i, &k, &p, o->why, sizeof o->why);
        if (o->rc == 0 && p) {
            o->p = *p;
            o->p.code = o->p.record = NULL;
            o->code = malloc(p->code_size ? p->code_size : 1);
            o->record = malloc(p->record_size ? p->record_size : 1);
            memcpy(o->code, p->code, p->code_size);
            memcpy(o->record, p->record, p->record_size);
        }
    }
    t0 = now_ms() - t0;
    *disk_hits = agx_rtc_disk_hits(r);
    *compiles = agx_rtc_compiles(r);
    agx_rtc_destroy(r);
    return t0;
}

static void free_results(result *r)
{
    int i;

    for (i = 0; i < g_n; i++) { free(r[i].code); free(r[i].record); }
}

/* the number of shaders whose result differs (rc, refusal text, program struct, code, record) */
static int differ(const result *a, const result *b, const char *what)
{
    int i, d = 0;

    for (i = 0; i < g_n; i++) {
        int same = a[i].rc == b[i].rc && strcmp(a[i].why, b[i].why) == 0;

        if (same && a[i].rc == 0)
            same = memcmp(&a[i].p, &b[i].p, sizeof a[i].p) == 0 && memcmp(a[i].code, b[i].code, a[i].p.code_size) == 0 && memcmp(a[i].record, b[i].record, a[i].p.record_size) == 0;
        if (!same) {
            if (d < 5) printf("  %s differs: %s\n", what, g_sh[i].path);
            d++;
        }
    }
    return d;
}

static void rm_dir(const char *dir)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    char p[1024];

    if (!d) return;
    while ((e = readdir(d)) != NULL)
        if (e->d_name[0] != '.') { snprintf(p, sizeof p, "%s/%s", dir, e->d_name); unlink(p); }
    closedir(d);
    rmdir(dir);
}

static uint32_t count_bin(const char *dir)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    uint32_t n = 0;

    if (!d) return 0;
    while ((e = readdir(d)) != NULL)
        n += strlen(e->d_name) > 4 && strcmp(e->d_name + strlen(e->d_name) - 4, ".bin") == 0;
    closedir(d);
    return n;
}

static void one_mask(uint64_t mask)
{
    static result plain[MAXF], cold[MAXF], warm[MAXF], other[MAXF];
    char dir[256];
    uint32_t dh, cc, dh_c, cc_c, dh_w, cc_w, ok = 0;
    double t_plain, t_cold, t_warm;
    int i;

    snprintf(dir, sizeof dir, "%s/agxshc-lib-%ld-%llx", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp", (long)getpid(), (unsigned long long)mask);
    rm_dir(dir);
    agx_gg_set(mask & ~AGX_GG_SHADERCACHE);
    t_plain = pass(plain, NULL, NULL, &dh, &cc);
    agx_gg_set(mask | AGX_GG_SHADERCACHE);
    t_cold = pass(cold, dir, "test build A", &dh_c, &cc_c);
    t_warm = pass(warm, dir, "test build A", &dh_w, &cc_w);
    for (i = 0; i < g_n; i++)
        ok += plain[i].rc == 0;
    printf("mask 0x%llx: %d shaders, %u compiled (the rest refused by key or compiler); no cache %.0f ms, cold %.0f ms (%u compiles, %u disk hits), warm %.0f ms (%u compiles, %u disk hits)\n",
           (unsigned long long)mask, g_n, ok, t_plain, t_cold, cc_c, dh_c, t_warm, cc_w, dh_w);
    CHECK(ok > 100);
    CHECK_EQ(differ(plain, cold, "cold vs no cache"), 0);
    CHECK_EQ(differ(plain, warm, "warm vs no cache"), 0);
    CHECK_EQ(cc_c + dh_c, ok);                             /* cold: the corpus repeats some containers; a repeat is a disk hit of the same pass */
    CHECK_EQ(cc, ok);                                      /* the no-cache pass compiled every one (the hash argument differs per file, so no repeat is a memory hit) */
    CHECK_EQ(count_bin(dir), cc_c);
    CHECK_EQ(dh_w, ok);                                    /* warm: every compiled program came from the disk */
    CHECK_EQ(cc_w, 0);
    /* another build id: nothing is reused (every unique program is compiled and stored again), the results stay the same */
    (void)pass(other, dir, "test build B", &dh, &cc);
    CHECK_EQ(cc, cc_c);
    CHECK_EQ(count_bin(dir), 2 * cc_c);
    CHECK_EQ(differ(plain, other, "other build vs no cache"), 0);
    free_results(other);
    /* another mask (one bit that no compile path tests: 1 << 47) misses too */
    agx_gg_set(mask | AGX_GG_SHADERCACHE | (1ull << 47));
    (void)pass(other, dir, "test build A", &dh, &cc);
    CHECK_EQ(cc, cc_c);
    CHECK_EQ(count_bin(dir), 3 * cc_c);
    free_results(other);
    free_results(plain); free_results(cold); free_results(warm);
    rm_dir(dir);
}

/* GG6T2 (GG6T open 3): the tessellation programs through the disk cache.  The HS / DS properties (agx_rtc_prog.ts: domain, partitioning, output topology, control points, the HS output
 * stride the planner sizes the heap by) and the GS static counts are part of the stored program; a warm hit must give them back, else agx_d11_prerast_draw refuses ("the hull shader's
 * output layout is not known").  Shaders: Wine test_quad_tessellation's HS / DS containers, read from the Wine source (SKIP without it); the tessellator kernels (bodiless keys) */
static uint8_t *wine_array(const char *src, const char *name, size_t *n)
{
    char pat[128];
    const char *p = strstr(src, "static void test_quad_tessellation(void)"), *e;
    uint32_t *w;
    size_t cap = 4096, k = 0;

    snprintf(pat, sizeof pat, "static const DWORD %s[] =", name);
    if (!p || !(p = strstr(p, pat)) || !(p = strchr(p, '{')) || !(e = strchr(p, '}')))
        return NULL;
    w = malloc(cap * 4);
    for (; p < e && k < cap; p++)
        if (p[0] == '0' && p[1] == 'x') {
            w[k++] = (uint32_t)strtoul(p, (char **)&p, 16);
            p--;
        }
    *n = k * 4;
    return (uint8_t *)w;
}

TEST(tessellation_properties_survive_a_disk_hit)
{
    const char *wp = getenv("WINE_D3D11_TESTS") ? getenv("WINE_D3D11_TESTS") : "./scratch/winetests/src/wine-11.0/dlls/d3d11/tests/d3d11.c";
    size_t wn = 0, hn = 0, dn = 0;
    uint8_t *src, *hs, *ds;
    char dir[256], why[512];
    agx_rtc_key k[10];
    agx_rtc_prog plain[10];
    unsigned nk = 0, i, pass_no;
    uint64_t old = agx_gg_bits();

    if (!agx_rtc_available()) { agx_skip("the compiler library is not linked (make shcache_lib)"); return; }
    if (!(src = slurp(wp, &wn))) { agx_skip("no Wine source (WINE_D3D11_TESTS)"); return; }
    src = realloc(src, wn + 1);
    src[wn] = 0;
    hs = wine_array((const char *)src, "hs_quad_ccw_code", &hn);
    ds = wine_array((const char *)src, "ds_quad_code", &dn);
    CHECK(hs && ds && hn > 64 && dn > 64);
    memset(k, 0, sizeof k);
    k[nk].stage = AGX_RTC_HSCS; AGX_RTC_KX(&k[nk], AGX_RTC_X_TS_VS_NOUT) = 2; AGX_RTC_KX(&k[nk], AGX_RTC_X_TS_NCP_IN) = 4; nk++;
    for (i = 0; i < 2; i++) {                           /* the DS alone and before a GS (one thread per index) */
        k[nk].stage = AGX_RTC_DSCS; AGX_RTC_KX(&k[nk], AGX_RTC_X_TS_CP_NOUT) = 2; AGX_RTC_KX(&k[nk], AGX_RTC_X_TS_NCP_OUT) = 4; AGX_RTC_KX(&k[nk], AGX_RTC_X_TS_NOUT) = 2;
        AGX_RTC_KX(&k[nk], AGX_RTC_X_TS_DS_IB) = i; nk++;
    }
    for (i = 0; i < 6; i++) { k[nk].stage = AGX_RTC_TSK; AGX_RTC_KX(&k[nk], AGX_RTC_X_GSK) = i; nk++; }
    snprintf(dir, sizeof dir, "%s/agxshc-tess-%ld", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp", (long)getpid());
    rm_dir(dir);
    for (pass_no = 0; pass_no < 3; pass_no++) {         /* no cache, cold, warm (a fresh agx_rtc each: a new process) */
        agx_rtc *r = agx_rtc_create(NULL, NULL);

        agx_gg_set(AGX_GG_DEFAULT | (pass_no ? AGX_GG_SHADERCACHE : 0));
        if (pass_no)
            CHECK_EQ(agx_rtc_set_disk_cache(r, dir, NULL, 0, "tess build"), 0);
        for (i = 0; i < nk; i++) {
            const agx_rtc_prog *p = NULL;
            const uint8_t *b = k[i].stage == AGX_RTC_HSCS ? hs : k[i].stage == AGX_RTC_DSCS ? ds : agx_rtc_gsk_bytes;
            size_t n = k[i].stage == AGX_RTC_HSCS ? hn : k[i].stage == AGX_RTC_DSCS ? dn : sizeof agx_rtc_gsk_bytes;
            agx_rtc_prog q;

            why[0] = 0;
            CHECK_EQ(agx_rtc_get(r, b, n, 0x7e5500 + i, &k[i], &p, why, sizeof why), 0);
            if (!p) { printf("  key %u refused: %s\n", i, why); continue; }
            q = *p;
            q.code = q.record = NULL;
            if (pass_no == 0)
                plain[i] = q;
            else
                CHECK_EQ(memcmp(&q, &plain[i], sizeof q), 0);   /* the whole program struct, ts[] included */
        }
        CHECK_EQ(plain[0].ts[0], 1);                    /* quad */
        CHECK_EQ(plain[0].ts[4], 4);                    /* output control points */
        CHECK_EQ(plain[0].ts[7], 32 + 16 * 4 * plain[0].ts[5] + 16 * plain[0].ts[6]);   /* the HS output stride */
        if (pass_no == 2) {
            CHECK_EQ(agx_rtc_compiles(r), 0);
            CHECK_EQ(agx_rtc_disk_hits(r), nk);
        }
        agx_rtc_destroy(r);
    }
    CHECK(memcmp(&plain[1], &plain[2], sizeof plain[1]) != 0 || plain[1].code_size != plain[2].code_size);   /* the DS before a GS is another program */
    rm_dir(dir);
    free(hs); free(ds); free(src);
    agx_gg_set(old);
}

TEST(disk_hits_are_byte_identical_over_the_corpus_at_both_masks)
{
    uint64_t old = agx_gg_bits();

    if (!agx_rtc_available()) { agx_skip("the compiler library is not linked (make shcache_lib)"); return; }
    load_corpus();
    if (g_n < 100) { agx_skip("the shader corpus is not readable"); return; }
    one_mask(AGX_GG_DEFAULT);
    one_mask(0xfffffffffffull);                            /* every support bit 0..43 */
    agx_gg_set(old);
}
