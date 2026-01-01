// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The program-pack reader / placer (S3): agxumd_progpack.[ch] against the Python reference (blobpack.place) for every pack on hand, and the refusals of a pack that comes from disk.
 * The packs contain captured bytes and stay under ./scratch/agxgen/s3/packs (AGXUMD_BATCH_DIR); the tests SKIP visibly when they are absent. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agxumd_progpack.h"

#define BATCH_DEFAULT "./scratch/agxgen/s3"

static const char *const packs[] = { "s2_r5_mrt_own", "s2_r6_both_own", "s3_depth_a_ctl", "s3_depth_a_own", "s3_depth_b_ctl", "s3_depth_b_own", "s3_idx16_ctl", "s3_idx16_own",
                                     "s3_tex_ctl", "s3_tex_own", "s3_two_tris_ctl", "s3_two_tris_own" };
#define NPACKS (sizeof packs / sizeof packs[0])

static uint8_t *slurp(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    uint8_t *b;
    long n;

    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    b = malloc(n ? (size_t)n : 1);
    if (!b || fread(b, 1, (size_t)n, f) != (size_t)n) {
        fclose(f);
        free(b);
        return NULL;
    }
    fclose(f);
    *len = (size_t)n;
    return b;
}

static const char *batch_dir(void)
{
    const char *v = getenv("AGXUMD_BATCH_DIR");

    return v && *v ? v : BATCH_DEFAULT;
}

/* the address plan of tools/pack_place_ref.py */
static int plan_role_va(void *u, const char *role, uint64_t *va)
{
    (void)u;
    if (strcmp(role, "VA0") == 0)
        *va = 0;
    else if (strcmp(role, "USC") == 0)
        *va = 1ull << 40;
    else
        *va = (1ull << 40) + 0x1000000ull * (1 + agx_pp_crc32(role, strlen(role)) % 200);
    return 0;
}

static int plan_record_va(void *u, const char *name, uint64_t *va)
{
    const agx_progpack *pp = (const agx_progpack *)u;
    int i = agx_pp_find_name(pp, name);
    uint64_t base;

    if (i < 0)
        return -1;
    plan_role_va(NULL, pp->items[i].role, &base);
    *va = base + pp->items[i].offset;
    return 0;
}

static int run_ref(const char *pack, char *out, size_t cap)
{
    char cmd[2048];
    FILE *p;
    size_t n = 0;
    const char *root = getenv("AGXGEN_DIR");

    snprintf(cmd, sizeof cmd, "python3 tools/pack_place_ref.py '%s' --agxgen '%s' 2>&1", pack, root && *root ? root : "~/the generator tree");
    p = popen(cmd, "r");
    if (!p)
        return -1;
    while (n + 1 < cap) {
        size_t r = fread(out + n, 1, cap - 1 - n, p);

        if (r == 0)
            break;
        n += r;
    }
    out[n] = 0;
    return pclose(p) == 0 ? 0 : -1;
}

TEST(c_placement_equals_python_place_for_every_pack_on_hand)
{
    unsigned i, done = 0, total_items = 0, total_sites = 0;
    char *ref = malloc(1 << 16);

    if (system("python3 -c 'import sys' >/dev/null 2>&1") != 0) {
        agx_skip("python3 is not runnable");
        free(ref);
        return;
    }
    for (i = 0; i < NPACKS; i++) {
        char path[1024], why[300];
        size_t len = 0;
        uint8_t *img;
        agx_progpack pp;
        agx_pp_resolver rs;
        const char *line;
        uint32_t k;

        snprintf(path, sizeof path, "%s/packs/%s.pack", batch_dir(), packs[i]);
        img = slurp(path, &len);
        if (!img)
            continue;
        CHECK_EQ(agx_pp_open(&pp, img, len, why, sizeof why), 0);
        if (strlen(why))
            printf("      %s: %s\n", packs[i], why);
        if (run_ref(path, ref, 1 << 16) != 0) {
            agx_skip("the agxgen worktree (python reference) is not usable");
            agx_pp_close(&pp);
            free(img);
            break;
        }
        memset(&rs, 0, sizeof rs);
        rs.user = &pp; rs.role_va = plan_role_va; rs.record_va = plan_record_va;
        line = ref;
        for (k = 0; k < pp.nitems; k++) {
            const agx_pp_item *it = &pp.items[k];
            uint8_t *buf = malloc(it->length ? it->length : 1);
            char want[400];
            unsigned long long wlen;
            unsigned wcrc;
            char name[200];

            CHECK_EQ(agx_pp_place(&pp, k, &rs, buf, it->length, why, sizeof why), 0);
            if (sscanf(line, "%199s %llu %x", name, &wlen, &wcrc) != 3) {
                CHECK(0);
                free(buf);
                break;
            }
            snprintf(want, sizeof want, "%s", name);
            CHECK_STR(it->local, want);
            CHECK_EQ(it->length, wlen);
            if (agx_pp_crc32(buf, it->length) != wcrc)
                printf("      %s: item %s differs from Python's placement\n", packs[i], it->local);
            CHECK_EQ(agx_pp_crc32(buf, it->length), wcrc);
            total_sites += it->n_sites;
            line = strchr(line, '\n');
            line = line ? line + 1 : "";
            free(buf);
        }
        total_items += pp.nitems;
        done++;
        agx_pp_close(&pp);
        free(img);
    }
    if (done == 0) {
        agx_skip("no pack under the batch directory (AGXUMD_BATCH_DIR)");
    } else {
        printf("      %u packs, %u items, %u sites placed, all equal to Python's\n", done, total_items, total_sites);
        CHECK(total_sites > 100);
    }
    free(ref);
}

TEST(pack_exposes_holes_pipeline_words_roles_and_properties)
{
    char path[1024], why[300];
    size_t len = 0;
    uint8_t *img;
    agx_progpack pp;
    int i;
    uint32_t n;
    uint64_t v;

    snprintf(path, sizeof path, "%s/packs/s2_r6_both_own.pack", batch_dir());
    img = slurp(path, &len);
    if (!img) {
        agx_skip("pack s2_r6_both_own not readable");
        return;
    }
    CHECK_EQ(agx_pp_open(&pp, img, len, why, sizeof why), 0);
    CHECK_EQ(pp.nitems, 20);
    CHECK_EQ(pp.npipes, 1);
    CHECK_EQ(pp.inline_end, 0x100);
    CHECK_STR(pp.donor, "s2_r6_both_own");
    CHECK(agx_pp_key_has_records(&pp, "d5ce74c80b793030", "bf79cb99b00c3fbf"));
    CHECK(!agx_pp_key_has_records(&pp, "0000000000000000", "bf79cb99b00c3fbf"));
    i = agx_pp_find_local(&pp, "template.va0");
    CHECK(i >= 0);
    if (i >= 0) {
        const agx_pp_hole *h = agx_pp_item_holes(&pp, &pp.items[i], &n);

        CHECK_EQ(n, 7);
        CHECK_STR(h[0].kind, "va0.varying_word");
        CHECK_EQ(pp.items[i].length, 832);
    }
    CHECK(pp.pipes[0].flags & 1);
    CHECK(pp.pipes[0].vs_esl >= 0 && pp.pipes[0].fs_esl >= 0);
    CHECK_STR(pp.items[pp.pipes[0].vs_esl].local, "pipeline0.vs_esl");
    CHECK(agx_pp_role_find(&pp, "USC") != NULL && agx_pp_role_find(&pp, "USC")->gpu == (1ull << 40));
    CHECK(pp.nprops > 0);
    CHECK_EQ(agx_pp_prop_get(&pp, "uma3d", "no_such_field", &v), -1);
    agx_pp_close(&pp);
    free(img);
}

/* ---- a pack from disk is untrusted: every refusal names its check; the CRC is recomputed after each tamper so that the deeper checks are reached ---- */
static void recrc(uint8_t *b, size_t len) { uint32_t c = agx_pp_crc32(b + 0x18, len - 0x18); memcpy(b + 0x14, &c, 4); }

static uint32_t sec_off(const uint8_t *b, unsigned id)
{
    uint32_t tab, off = 0;
    unsigned i;

    memcpy(&tab, b + 0x1c, 4);
    for (i = 0; i < 8; i++) {
        uint32_t sid;

        memcpy(&sid, b + tab + 16 * i, 4);
        if (sid == id)
            memcpy(&off, b + tab + 16 * i + 4, 4);
    }
    return off;
}

static int open_why(uint8_t *b, size_t len, char *why, size_t cap)
{
    agx_progpack pp;
    int rc = agx_pp_open(&pp, b, len, why, cap);

    if (rc == 0)
        agx_pp_close(&pp);
    return rc;
}

TEST(pack_reader_refuses_a_damaged_or_hostile_pack_with_the_name_of_the_check)
{
    char path[1024], why[300];
    size_t len = 0;
    uint8_t *img, *b;
    uint32_t items, sites, v;

    snprintf(path, sizeof path, "%s/packs/s2_r6_both_own.pack", batch_dir());
    img = slurp(path, &len);
    if (!img) {
        agx_skip("pack s2_r6_both_own not readable");
        return;
    }
    b = malloc(len);
    items = sec_off(img, 2);
    sites = sec_off(img, 3);
    CHECK_EQ(open_why(img, len, why, sizeof why), 0);
    /* shorter than the header / any prefix */
    CHECK_EQ(open_why(img, 0x20, why, sizeof why), -1);
    CHECK_EQ(open_why(img, len - 1, why, sizeof why), -1);
    CHECK(strstr(why, "size") != NULL);
    memcpy(b, img, len); b[0] = 'X';
    CHECK_EQ(open_why(b, len, why, sizeof why), -1);
    CHECK(strstr(why, "AGXBPACK") != NULL);
    memcpy(b, img, len); b[len - 20] ^= 1;                         /* a payload byte, CRC left alone */
    CHECK_EQ(open_why(b, len, why, sizeof why), -1);
    CHECK(strstr(why, "CRC") != NULL);
    memcpy(b, img, len); b[8] = 2; recrc(b, len);
    CHECK_EQ(open_why(b, len, why, sizeof why), -1);
    CHECK(strstr(why, "version") != NULL);
    memcpy(b, img, len); v = (uint32_t)len; memcpy(b + 0x10, &v, 4); recrc(b, len);
    {
        uint32_t tab, big = 0x7fffff00u;

        memcpy(&tab, b + 0x1c, 4);
        memcpy(b + tab + 4, &big, 4);                                   /* section 1 offset */
        recrc(b, len);
        CHECK_EQ(open_why(b, len, why, sizeof why), -1);
        CHECK(strstr(why, "outside the file") != NULL);
    }
    memcpy(b, img, len); v = 0x7ffffff0u; memcpy(b + items + 0x24, &v, 4); recrc(b, len);        /* item 0 payload offset */
    CHECK_EQ(open_why(b, len, why, sizeof why), -1);
    CHECK(strstr(why, "payload") != NULL);
    memcpy(b, img, len); v = 0x7ffffff0u; memcpy(b + items + 0x00, &v, 4); recrc(b, len);        /* item 0 local name offset */
    CHECK_EQ(open_why(b, len, why, sizeof why), -1);
    CHECK(strstr(why, "string offset") != NULL);
    memcpy(b, img, len); v = 0x1000000u; memcpy(b + items + 0x28, &v, 4); recrc(b, len);          /* item 0 first site */
    CHECK_EQ(open_why(b, len, why, sizeof why), -1);
    CHECK(strstr(why, "range") != NULL || strstr(why, "CRC") != NULL);
    {   /* sites: the first site of the first item that has sites */
        agx_progpack pp;
        uint32_t k, first = 0, at;

        CHECK_EQ(agx_pp_open(&pp, img, len, why, sizeof why), 0);
        for (k = 0; k < pp.nitems; k++)
            if (pp.items[k].n_sites) {
                first = pp.items[k].first_site;
                break;
            }
        at = sites + 32 * first;
        agx_pp_close(&pp);
        memcpy(b, img, len); v = 0x7fff0000u; memcpy(b + at, &v, 4); recrc(b, len);               /* site offset past its item */
        CHECK_EQ(open_why(b, len, why, sizeof why), -1);
        CHECK(strstr(why, "leaves the item") != NULL);
        memcpy(b, img, len); v = 9; memcpy(b + at + 4, &v, 4); recrc(b, len);                       /* unknown form */
        CHECK_EQ(open_why(b, len, why, sizeof why), -1);
        CHECK(strstr(why, "form") != NULL);
        memcpy(b, img, len); v = 4 | 1; memcpy(b + at + 12, &v, 4); recrc(b, len);                  /* record reference without a record name (string offset 0xffffffff) */
        v = 0xffffffffu; memcpy(b + at + 20, &v, 4); recrc(b, len);
        CHECK_EQ(open_why(b, len, why, sizeof why), -1);
        CHECK(strstr(why, "record") != NULL);
        memcpy(b, img, len); v = 4 | 1; memcpy(b + at + 12, &v, 4); v = 1; memcpy(b + at + 20, &v, 4); recrc(b, len);   /* a record name that no item has */
        CHECK_EQ(open_why(b, len, why, sizeof why), -1);
        CHECK(strstr(why, "not in the pack") != NULL);
        memcpy(b, img, len); v = 0xf0; memcpy(b + at + 12, &v, 4); recrc(b, len);                   /* unknown flag bits */
        CHECK_EQ(open_why(b, len, why, sizeof why), -1);
    }
    {   /* a placement that the layout cannot satisfy is refused, not wrapped: sh4 needs 16 byte alignment */
        agx_progpack pp;
        agx_pp_resolver rs;
        uint32_t k;
        int refused = 0;
        uint8_t *buf = malloc(0x10000);

        CHECK_EQ(agx_pp_open(&pp, img, len, why, sizeof why), 0);
        memset(&rs, 0, sizeof rs);
        rs.user = &pp; rs.role_va = plan_role_va; rs.record_va = plan_record_va;
        for (k = 0; k < pp.nitems; k++)
            if (pp.items[k].length <= 0x10000 && pp.items[k].n_sites)
                CHECK_EQ(agx_pp_place(&pp, k, &rs, buf, 0x10000, why, sizeof why), 0);
        CHECK_EQ(agx_pp_place(&pp, 0, &rs, buf, 4, why, sizeof why) == 0, pp.items[0].length <= 4);     /* a buffer that is too small */
        rs.role_va = NULL;                                                                               /* no layout: refused with the role named */
        for (k = 0; k < pp.nitems; k++)
            if (pp.items[k].n_sites && agx_pp_place(&pp, k, &rs, buf, 0x10000, why, sizeof why) != 0) {
                refused = 1;
                CHECK(strstr(why, "no VA for") != NULL);
                break;
            }
        CHECK(refused);
        agx_pp_close(&pp);
        free(buf);
    }
    free(b);
    free(img);
}
