// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* SHADERCACHE (agxumd_dcache.c, AGX_GG_SHADERCACHE): the on-disk shader cache without the compiler: SHA-256, round trip, bad entries (corrupt / truncated / foreign version / another key) ignored
 * and rewritten, several processes writing and reading the same keys, the size cap, the fallback directory, and the front touching no file while the bit is clear.  The byte identity of compiled
 * programs over the shader corpus is test_shcache_lib.c (`make shcache_lib`, needs the compiler library). */
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "agx_test.h"
#include "agxumd_dcache.h"
#include "agxumd_front.h"
#include "agxumd_gg.h"
#include "agxumd_kmt_fake.h"
#include "agxumd_rtc.h"

static void tmpdir(char *out, size_t cap, const char *tag)
{
    snprintf(out, cap, "%s/agxdc-%s-%ld", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp", tag, (long)getpid());
}

static void rm_rf(const char *dir)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    char p[1024];

    if (!d)
        return;
    while ((e = readdir(d)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
            continue;
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        rm_rf(p);
        unlink(p);
    }
    closedir(d);
    rmdir(dir);
}

static int count_files(const char *dir, const char *suffix)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    int n = 0;

    if (!d)
        return -1;
    while ((e = readdir(d)) != NULL) {
        size_t l = strlen(e->d_name);
        if (l > 4 && !strcmp(e->d_name + l - 4, suffix))
            n++;
    }
    closedir(d);
    return n;
}

static void key_of(int i, uint8_t k[32])
{
    agx_sha256 s;

    agx_sha256_init(&s);
    agx_sha256_update(&s, &i, sizeof i);
    agx_sha256_final(&s, k);
}

static void value_of(int i, uint8_t *v, size_t n)
{
    size_t j;

    for (j = 0; j < n; j++)
        v[j] = (uint8_t)(i * 31 + j * 7);
}

TEST(sha256_known_answers)
{
    static const uint8_t abc[32] = { 0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea, 0x41, 0x41, 0x40, 0xde, 0x5d, 0xae, 0x22, 0x23,
                                     0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17, 0x7a, 0x9c, 0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad };
    static const uint8_t two[32] = { 0x24, 0x8d, 0x6a, 0x61, 0xd2, 0x06, 0x38, 0xb8, 0xe5, 0xc0, 0x26, 0x93, 0x0c, 0x3e, 0x60, 0x39,
                                     0xa3, 0x3c, 0xe4, 0x59, 0x64, 0xff, 0x21, 0x67, 0xf6, 0xec, 0xed, 0xd4, 0x19, 0xdb, 0x06, 0xc1 };
    static const uint8_t empty[32] = { 0xe3, 0xb0, 0xc4, 0x42, 0x98, 0xfc, 0x1c, 0x14, 0x9a, 0xfb, 0xf4, 0xc8, 0x99, 0x6f, 0xb9, 0x24,
                                       0x27, 0xae, 0x41, 0xe4, 0x64, 0x9b, 0x93, 0x4c, 0xa4, 0x95, 0x99, 0x1b, 0x78, 0x52, 0xb8, 0x55 };
    const char *m = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    uint8_t out[32];
    agx_sha256 s;
    size_t i;

    agx_sha256_init(&s); agx_sha256_update(&s, "abc", 3); agx_sha256_final(&s, out);
    CHECK_MEM(out, abc, 32);
    agx_sha256_init(&s); for (i = 0; i < strlen(m); i++) agx_sha256_update(&s, m + i, 1); agx_sha256_final(&s, out);   /* byte by byte, two blocks */
    CHECK_MEM(out, two, 32);
    agx_sha256_init(&s); agx_sha256_final(&s, out);
    CHECK_MEM(out, empty, 32);
}

TEST(round_trip_and_miss)
{
    char dir[256];
    uint8_t k[32], k2[32], v[1000], *got = NULL;
    size_t n = 0;
    agx_dcache *c;
    agx_dcache_stats st;

    tmpdir(dir, sizeof dir, "rt");
    rm_rf(dir);
    strcat(dir, "/a/b");                                  /* parents are made */
    c = agx_dcache_open(dir, NULL, 0, NULL, NULL);
    CHECK(c != NULL);
    key_of(1, k); key_of(2, k2); value_of(1, v, sizeof v);
    CHECK_EQ(agx_dcache_get(c, k, &got, &n), 0);
    CHECK_EQ(agx_dcache_put(c, k, v, sizeof v), 0);
    CHECK_EQ(agx_dcache_get(c, k, &got, &n), 1);
    CHECK_EQ(n, sizeof v);
    if (got)
        CHECK_MEM(got, v, sizeof v);
    free(got);
    CHECK_EQ(agx_dcache_get(c, k2, &got, &n), 0);
    CHECK_EQ(agx_dcache_put(c, k2, v, 0), 0);             /* an empty value is a value */
    CHECK_EQ(agx_dcache_get(c, k2, &got, &n), 1);
    CHECK_EQ(n, 0);
    free(got);
    agx_dcache_get_stats(c, &st);
    CHECK_EQ(st.hits, 2); CHECK_EQ(st.misses, 2); CHECK_EQ(st.bad, 0); CHECK_EQ(st.writes, 2);
    CHECK_EQ(count_files(dir, ".tmp"), 0);
    agx_dcache_close(c);
    tmpdir(dir, sizeof dir, "rt");
    rm_rf(dir);
}

/* rewrite the entry file of key k by fn, then: a miss counted bad, and a put makes it a hit again */
static void bad_entry_case(agx_dcache *c, const uint8_t *k, const uint8_t *v, size_t vn, void (*fn)(const char *path, agx_dcache *c))
{
    char p[1024];
    uint8_t *got = NULL;
    size_t n = 0;
    agx_dcache_stats a, b;

    agx_dcache_put(c, k, v, vn);
    agx_dcache_entry_path(c, k, p, sizeof p);
    fn(p, c);
    agx_dcache_get_stats(c, &a);
    CHECK_EQ(agx_dcache_get(c, k, &got, &n), 0);
    agx_dcache_get_stats(c, &b);
    CHECK_EQ(b.bad, a.bad + 1);
    CHECK_EQ(agx_dcache_put(c, k, v, vn), 0);
    CHECK_EQ(agx_dcache_get(c, k, &got, &n), 1);
    CHECK_EQ(n, vn);
    if (got && n == vn)
        CHECK_MEM(got, v, vn);
    free(got);
}

static void patch(const char *p, long off, uint8_t x)
{
    FILE *f = fopen(p, "r+b");
    int ch;

    if (!f) return;
    fseek(f, off, SEEK_SET); ch = fgetc(f);
    fseek(f, off, SEEK_SET); fputc((ch ^ x) & 0xff, f);
    fclose(f);
}
static void corrupt_payload(const char *p, agx_dcache *c) { (void)c; patch(p, AGX_DCACHE_HDR_BYTES + 100, 0x01); }
static void corrupt_version(const char *p, agx_dcache *c) { (void)c; patch(p, 8, 0x02); }              /* version 1 -> 3 */
static void corrupt_magic(const char *p, agx_dcache *c) { (void)c; patch(p, 0, 0x20); }
static void truncate_it(const char *p, agx_dcache *c) { (void)c; CHECK_EQ(truncate(p, AGX_DCACHE_HDR_BYTES + 10), 0); }
static void truncate_header(const char *p, agx_dcache *c) { (void)c; CHECK_EQ(truncate(p, 20), 0); }
static void extend_it(const char *p, agx_dcache *c) { FILE *f = fopen(p, "ab"); (void)c; if (f) { fputc(0, f); fclose(f); } }
static void other_key(const char *p, agx_dcache *c)                                                    /* a valid entry of another key under this name */
{
    uint8_t k9[32], v9[64];
    char q[1024];

    key_of(9, k9); value_of(9, v9, sizeof v9);
    agx_dcache_put(c, k9, v9, sizeof v9);
    agx_dcache_entry_path(c, k9, q, sizeof q);
    CHECK_EQ(rename(q, p), 0);
}

TEST(bad_entries_are_ignored_and_rewritten)
{
    char dir[256];
    uint8_t k[32], v[500];
    agx_dcache *c;

    tmpdir(dir, sizeof dir, "bad");
    rm_rf(dir);
    c = agx_dcache_open(dir, NULL, 0, NULL, NULL);
    CHECK(c != NULL);
    if (!c) return;
    key_of(5, k); value_of(5, v, sizeof v);
    bad_entry_case(c, k, v, sizeof v, corrupt_payload);
    bad_entry_case(c, k, v, sizeof v, corrupt_version);
    bad_entry_case(c, k, v, sizeof v, corrupt_magic);
    bad_entry_case(c, k, v, sizeof v, truncate_it);
    bad_entry_case(c, k, v, sizeof v, truncate_header);
    bad_entry_case(c, k, v, sizeof v, extend_it);
    bad_entry_case(c, k, v, sizeof v, other_key);
    agx_dcache_close(c);
    rm_rf(dir);
}

/* 4 processes put and get the same 64 keys (each value fixed by its key) at once: every hit is exact, and afterwards every key is there and no temp file is left */
TEST(several_processes_write_and_read_the_same_keys)
{
    char dir[256];
    pid_t pid[4];
    int i, w, ok = 1;

    tmpdir(dir, sizeof dir, "mp");
    rm_rf(dir);
    for (w = 0; w < 4; w++) {
        pid[w] = fork();
        if (pid[w] == 0) {
            agx_dcache *c = agx_dcache_open(dir, NULL, 0, NULL, NULL);
            int round, bad = c ? 0 : 1;

            for (round = 0; c && round < 20; round++)
                for (i = 0; i < 64; i++) {
                    uint8_t k[32], v[3000], *got = NULL;
                    size_t n = 0, vn = 1000 + (size_t)i * 30;

                    key_of(i, k); value_of(i, v, vn);
                    if (agx_dcache_get(c, k, &got, &n) == 1 && (n != vn || memcmp(got, v, vn) != 0))
                        bad++;
                    free(got);
                    if ((i + w + round) % 3 == 0 && agx_dcache_put(c, k, v, vn) != 0)
                        bad++;
                }
            if (c) {
                agx_dcache_stats st;
                agx_dcache_get_stats(c, &st);
                bad += (int)st.bad;              /* a reader never sees a half-written entry */
            }
            agx_dcache_close(c);
            _exit(bad ? 1 : 0);
        }
    }
    for (w = 0; w < 4; w++) {
        int status = 0;
        waitpid(pid[w], &status, 0);
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
            ok = 0;
    }
    CHECK(ok);
    {
        agx_dcache *c = agx_dcache_open(dir, NULL, 0, NULL, NULL);

        for (i = 0; c && i < 64; i++) {
            uint8_t k[32], v[3000], *got = NULL;
            size_t n = 0, vn = 1000 + (size_t)i * 30;

            key_of(i, k); value_of(i, v, vn);
            CHECK_EQ(agx_dcache_get(c, k, &got, &n), 1);
            CHECK(n == vn && got && memcmp(got, v, vn) == 0);
            free(got);
        }
        agx_dcache_close(c);
    }
    CHECK_EQ(count_files(dir, ".bin"), 64);
    CHECK_EQ(count_files(dir, ".tmp"), 0);
    rm_rf(dir);
}

TEST(size_cap_evicts_the_oldest)
{
    char dir[256];
    uint8_t k[32], v[4000], *got = NULL;
    size_t n;
    int i;
    agx_dcache *c;
    agx_dcache_stats st;
    struct stat sb;
    DIR *d;
    struct dirent *e;
    unsigned long long total = 0;
    char p[1024];

    tmpdir(dir, sizeof dir, "cap");
    rm_rf(dir);
    c = agx_dcache_open(dir, NULL, 64u << 10, NULL, NULL);
    CHECK(c != NULL);
    if (!c) return;
    for (i = 0; i < 100; i++) {
        key_of(1000 + i, k); value_of(i, v, sizeof v);
        CHECK_EQ(agx_dcache_put(c, k, v, sizeof v), 0);
    }
    agx_dcache_get_stats(c, &st);
    CHECK(st.evicted > 0);
    d = opendir(dir);
    while (d && (e = readdir(d)) != NULL) {
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        if (e->d_name[0] != '.' && stat(p, &sb) == 0)
            total += (unsigned long long)sb.st_size;
    }
    if (d) closedir(d);
    CHECK(total <= (64u << 10) + (64u << 10) / 16 + sizeof v + AGX_DCACHE_HDR_BYTES);   /* the cap plus at most one scan interval */
    key_of(1099, k);                                       /* the newest stays */
    CHECK_EQ(agx_dcache_get(c, k, &got, &n), 1);
    free(got);
    agx_dcache_close(c);
    rm_rf(dir);
}

TEST(fallback_directory_when_the_first_is_not_writable)
{
    char base[256], file[300], bad[400], fb[300];
    agx_dcache *c;
    FILE *f;

    tmpdir(base, sizeof base, "fb");
    rm_rf(base);
    mkdir(base, 0777);
    snprintf(file, sizeof file, "%s/plainfile", base);
    f = fopen(file, "w"); if (f) fclose(f);
    snprintf(bad, sizeof bad, "%s/sub", file);             /* under a regular file: cannot be made */
    snprintf(fb, sizeof fb, "%s/fallback", base);
    c = agx_dcache_open(bad, fb, 0, NULL, NULL);
    CHECK(c != NULL);
    if (c)
        CHECK_STR(agx_dcache_dir(c), fb);
    agx_dcache_close(c);
    CHECK(agx_dcache_open(bad, NULL, 0, NULL, NULL) == NULL);
    CHECK(agx_dcache_open(bad, bad, 0, NULL, NULL) == NULL);
    rm_rf(base);
}

/* SCACHESEC: the directory a process uses, and the ACL check, with mock identities */
TEST(choose_dir_per_identity)
{
    char out[300];
    int adm = -1;
    agx_dcache_ident u = { 0, "C:\\Users\\a\\AppData\\Local", "C:\\ProgramData", NULL };
    agx_dcache_ident sy = { 1, "C:\\Windows\\system32\\config\\systemprofile\\AppData\\Local", "C:\\ProgramData", NULL };

    CHECK_EQ(agx_dcache_choose_dir(&u, out, sizeof out, &adm), 0);
    CHECK_STR(out, "C:\\Users\\a\\AppData\\Local\\OpenBoot\\agxumd\\shadercache");
    CHECK_EQ(adm, 0);
    CHECK_EQ(agx_dcache_choose_dir(&sy, out, sizeof out, &adm), 0);       /* a system process never uses its profile directory */
    CHECK_STR(out, "C:\\ProgramData\\OpenBoot-agxumd-shadercache");
    CHECK_EQ(adm, 1);
    u.override_dir = "D:\\t";                                             /* the override keeps the class */
    CHECK_EQ(agx_dcache_choose_dir(&u, out, sizeof out, &adm), 0);
    CHECK_STR(out, "D:\\t");
    CHECK_EQ(adm, 0);
    sy.override_dir = "D:\\t";
    CHECK_EQ(agx_dcache_choose_dir(&sy, out, sizeof out, &adm), 0);
    CHECK_EQ(adm, 1);
    /* a missing base means no cache: never a shared fallback */
    u.override_dir = NULL; u.localappdata = NULL;
    CHECK_EQ(agx_dcache_choose_dir(&u, out, sizeof out, &adm), -1);
    sy.override_dir = NULL; sy.programdata = "";
    CHECK_EQ(agx_dcache_choose_dir(&sy, out, sizeof out, &adm), -1);
    u.localappdata = "C:\\Users\\a\\AppData\\Local";
    CHECK_EQ(agx_dcache_choose_dir(&u, out, 20, &adm), -1);               /* too long */
}

TEST(acl_check)
{
    const char *why = NULL;
    agx_dcache_ace ok[] = { { 1, AGX_SID_SYSTEM, 0x1f01ff }, { 1, AGX_SID_ADMINS, 0x1f01ff }, { 1, AGX_SID_OTHER, 0x1200a9 }, { 1, AGX_SID_CREATOR, 0x10000000 } };
    agx_dcache_ace users_w[] = { { 1, AGX_SID_SYSTEM, 0x1f01ff }, { 1, AGX_SID_OTHER, 0x2 } };
    agx_dcache_ace users_gw[] = { { 1, AGX_SID_OTHER, 0x40000000 } };
    agx_dcache_ace users_gall[] = { { 1, AGX_SID_OTHER, 0x10000000 } };
    agx_dcache_ace users_dacl[] = { { 1, AGX_SID_OTHER, 0x40000 } };
    agx_dcache_ace deny[] = { { 0, AGX_SID_OTHER, 0x1f01ff }, { 1, AGX_SID_ADMINS, 0x1f01ff } };
    agx_dcache_ace self[] = { { 1, AGX_SID_SELF, 0x1f01ff }, { 1, AGX_SID_SYSTEM, 0x1f01ff } };

    CHECK(agx_dcache_acl_ok(AGX_SID_SYSTEM, ok, 4, 1, &why) && !why);
    CHECK(agx_dcache_acl_ok(AGX_SID_ADMINS, ok, 4, 1, NULL));
    CHECK(!agx_dcache_acl_ok(AGX_SID_OTHER, ok, 4, 1, &why) && why);              /* planted by a user: owner is wrong */
    CHECK(!agx_dcache_acl_ok(AGX_SID_SELF, ok, 4, 1, NULL));                      /* admin dir owned by a user */
    CHECK(!agx_dcache_acl_ok(AGX_SID_SYSTEM, users_w, 2, 1, &why) && why);
    CHECK(!agx_dcache_acl_ok(AGX_SID_SYSTEM, users_gw, 1, 1, NULL));
    CHECK(!agx_dcache_acl_ok(AGX_SID_SYSTEM, users_gall, 1, 1, NULL));
    CHECK(!agx_dcache_acl_ok(AGX_SID_SYSTEM, users_dacl, 1, 1, NULL));
    CHECK(agx_dcache_acl_ok(AGX_SID_SYSTEM, deny, 2, 1, NULL));                   /* a deny ACE grants nothing: not a failure */
    CHECK(agx_dcache_acl_ok(AGX_SID_SELF, self, 2, 0, NULL));                     /* user dir: self owner and writer */
    CHECK(!agx_dcache_acl_ok(AGX_SID_SELF, self, 2, 1, NULL));
    CHECK(!agx_dcache_acl_ok(AGX_SID_SELF, users_w, 2, 0, NULL));                 /* user dir writable by others */
    CHECK(!agx_dcache_acl_ok(AGX_SID_OTHER, self, 2, 0, NULL));                   /* user dir owned by someone else */
}

/* the front with a cache directory configured: bit clear = the directory is never made; bit set = it is (the rtc opened the cache) */
TEST(front_touches_no_file_while_the_bit_is_clear)
{
    char dir[256];
    struct stat sb;
    agx_front_config cfg;
    agx_kmt *k = agx_kmt_fake_open();
    agx_front *f;
    uint64_t old = agx_gg_bits();

    tmpdir(dir, sizeof dir, "front");
    rm_rf(dir);
    memset(&cfg, 0, sizeof cfg);
    cfg.rtc_mode = AGX_RTC_MODE_AUTO;
    cfg.shader_cache_dir = dir;
    agx_gg_set(old & ~AGX_GG_SHADERCACHE);
    f = agx_front_create(k, &cfg);
    CHECK(f != NULL);
    agx_front_destroy(f);
    CHECK(stat(dir, &sb) != 0);
    agx_gg_set(old | AGX_GG_SHADERCACHE);
    f = agx_front_create(k, &cfg);
    CHECK(f != NULL);
    agx_front_destroy(f);
    CHECK(stat(dir, &sb) == 0 && S_ISDIR(sb.st_mode));
    agx_gg_set(old);
    agx_kmt_close(k);
    rm_rf(dir);
}
