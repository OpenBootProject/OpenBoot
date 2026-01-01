// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* rpl2bridge: existing replay sets -> bridge containers (rpl2bridge.[ch]).  The inputs are the agxgen / capture sets under ./scratch/src (read only); a test whose set is absent SKIPs, visibly.
 * Env: AGXUMD_SET_RB (default ./scratch/agxgen/rb), AGXUMD_SET_M3A (./scratch/agxgen/m3a), AGXUMD_SET_B3 (./scratch/agxcap-m5-2026-11-21/replay14). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "rpl2bridge.h"
#include "agx_render_replay.h"
#include "agx_submit_abi.h"
#include "agx_user_block.h"

static const char *envp(const char *name, const char *dflt)
{
    const char *v = getenv(name);

    return v && *v ? v : dflt;
}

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

static uint8_t *load_set(const char *direnv, const char *dflt, const char *name, size_t *len)
{
    char p[1024];

    snprintf(p, sizeof p, "%s/%s.rpl", envp(direnv, dflt), name);
    return slurp(p, len);
}

static uint32_t ld32(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

/* staged images of a set and of its container: the container must stage to the same bytes, user block and segment table */
static void check_same_stage(const uint8_t *set, size_t sl, const uint8_t *cont, size_t cl)
{
    struct agx_rpl a, b;
    uint64_t da[AGX_RPL_MAXSEG], db[AGX_RPL_MAXSEG];
    uint32_t oa[AGX_RPL_MAXSEG], ob[AGX_RPL_MAXSEG], ta, tb;
    uint8_t *sa = calloc(1, AGX_RPL_ARENA_BYTES), *sb = calloc(1, AGX_RPL_ARENA_BYTES), reca[AGX_USER_BLOCK_BYTES], recb[AGX_USER_BLOCK_BYTES];
    unsigned ndiff = 0;

    CHECK_EQ(agx_rpl_open(&a, set, sl), AGX_OK);
    CHECK_EQ(agx_rpl_open(&b, cont, cl), AGX_OK);
    CHECK_EQ(a.nseg, b.nseg);
    CHECK_EQ(agx_rpl_plan_arena(&a, da, oa, &ta), AGX_OK);
    CHECK_EQ(agx_rpl_plan_arena(&b, db, ob, &tb), AGX_OK);
    CHECK_EQ(agx_rpl_apply(&a, da, oa, sa, reca, NULL), AGX_OK);
    CHECK_EQ(agx_rpl_apply(&b, db, ob, sb, recb, NULL), AGX_OK);
    for (uint32_t i = 0; i < a.nseg && i < b.nseg; i++) {
        struct agx_rpl_seg x, y;

        agx_rpl_seg_get(&a, i, &x);
        agx_rpl_seg_get(&b, i, &y);
        CHECK_EQ(x.gpu, y.gpu);
        CHECK_EQ(x.size, y.size);
        CHECK_EQ(x.kind, y.kind);
        CHECK_EQ(da[i], db[i]);
    }
    for (uint32_t i = 0; i < AGX_RPL_ARENA_BYTES; i++)
        ndiff += sa[i] != sb[i];
    CHECK_EQ(ndiff, 0);
    CHECK_MEM(reca, recb, AGX_USER_BLOCK_BYTES);
    {   /* not vacuous */
        unsigned nz = 0;

        for (uint32_t i = 0; i < AGX_RPL_ARENA_BYTES; i++)
            nz += sa[i] != 0;
        CHECK(nz > 100000);
    }
    free(sa);
    free(sb);
}

static void convert_and_check(const char *direnv, const char *dflt, const char *name, uint32_t want_w, uint32_t want_h)
{
    size_t sl = 0, cl = 0;
    uint8_t *set = load_set(direnv, dflt, name, &sl), *c1 = NULL, *c2 = NULL;
    struct r2b_info in;
    char err[800] = "";
    size_t c2l = 0;

    if (!set) {
        agx_skip("replay set not readable (see the file header for the directories)");
        return;
    }
    CHECK_EQ(r2b_convert(set, sl, &c1, &cl, &in, err, sizeof err), 0);
    if (!c1) {
        printf("      %s: %s\n", name, err);
        free(set);
        return;
    }
    CHECK_EQ(r2b_check(c1, cl, err, sizeof err), 0);
    CHECK(cl <= R2B_FILE_MAX);
    CHECK_EQ(in.out_len, cl);
    CHECK_EQ(in.width, want_w);
    CHECK_EQ(in.height, want_h);
    CHECK(in.nseg <= AGX_RPL_MAXSEG);
    CHECK_EQ(in.unresolved, 0);
    CHECK_EQ(in.bad_sites, 0);
    CHECK(strstr(in.notes, "AGX UNRESOLVED(load-action)") != NULL);   /* what the set does not say is reported, not guessed */
    {
        struct agx_rpl r;

        CHECK_EQ(agx_rpl_open(&r, c1, cl), AGX_OK);
        CHECK_EQ(r.nrel, 0);
        CHECK_EQ(r.rec_len, AGX_USER_BLOCK_BYTES);
        CHECK_EQ(ld32(c1 + 0x0c) & 1, 1);
        CHECK_EQ(ld32(c1 + 0x2c), in.abi_off);
        CHECK_EQ(ld32(c1 + 0x30), in.abi_len);
        CHECK_EQ((uint64_t)in.abi_off + in.abi_len, cl);                 /* the blob is the tail */
        CHECK_EQ(in.abi_len, AGX_SUBMIT_SIZE(1));
        CHECK_EQ(ld32(c1 + 0x28), cl);
    }
    {   /* the blob is built from the set's own user block: the inline copy equals the set's relocated record, the stream address is its word 0 */
        agx_cmd_render head;
        const uint8_t *user = c1 + in.abi_off + sizeof(agx_submit_hdr) + sizeof head;
        struct agx_rpl r;

        agx_abi_copy(&head, c1 + in.abi_off + sizeof(agx_submit_hdr), sizeof head);
        CHECK_EQ(agx_rpl_open(&r, c1, cl), AGX_OK);
        CHECK_MEM(user, agx_rpl_rec(&r), AGX_USER_BLOCK_BYTES);
        CHECK_EQ(head.vdm_stream.va, (uint64_t)ld32(user) | (uint64_t)ld32(user + 4) << 32);
        CHECK_EQ(head.color.va, in.rt_va);
        CHECK_EQ(head.color.layout, AGX_LAYOUT_COMPRESSED);
    }
    check_same_stage(set, sl, c1, cl);
    CHECK_EQ(r2b_convert(set, sl, &c2, &c2l, NULL, err, sizeof err), 0);  /* deterministic */
    CHECK_EQ(c2l, cl);
    if (c2 && c2l == cl)
        CHECK_MEM(c1, c2, cl);
    {
        char crc[10];

        r2b_crc_sidecar(c1, cl, crc);
        CHECK_EQ(strlen(crc), 9);
        CHECK_EQ(crc[8], '\n');
    }
    printf("      %s: %zu bytes (set %zu), %u segments, blob at 0x%x, stream 0x%llx+0x%llx, shaders 0x%llx+0x%llx\n", name, cl, sl, in.nseg, in.abi_off, (unsigned long long)in.stream_va,
           (unsigned long long)in.stream_size, (unsigned long long)in.shaders_va, (unsigned long long)in.shaders_size);
    free(c1);
    free(c2);
    free(set);
}

TEST(rpl2bridge_set_343_rb_geo_1m_256_becomes_a_container_that_stages_like_the_set_and_passes_every_check)
{
    convert_and_check("AGXUMD_SET_RB", "./scratch/agxgen/rb", "rb_geo_1m_256", 256, 256);
}

TEST(rpl2bridge_gen_geo100k_the_twin_of_set_78_and_the_other_own_sets_of_the_two_target_family_convert)
{
    convert_and_check("AGXUMD_SET_M3A", "./scratch/agxgen/m3a", "gen_geo100k", 256, 256);
    convert_and_check("AGXUMD_SET_M3A", "./scratch/agxgen/m3a", "gen_geo1m", 256, 256);
    convert_and_check("AGXUMD_SET_RB", "./scratch/agxgen/rb", "gen_rb_geo_1m_256", 256, 256);
}

TEST(rpl2bridge_refuses_set_78_at_the_user_block_word_the_allow_list_does_not_have_and_names_it)
{
    size_t sl = 0;
    uint8_t *set = load_set("AGXUMD_SET_B3", "./scratch/agxcap-m5-2026-11-21/replay14", "b3_geo100k", &sl), *c = NULL;
    char err[800] = "";
    size_t cl = 0;

    if (!set) {
        agx_skip("b3_geo100k.rpl (replay14) not readable");
        return;
    }
    CHECK_EQ(r2b_convert(set, sl, &c, &cl, NULL, err, sizeof err), -1);
    CHECK(c == NULL);
    CHECK(strstr(err, "agx_submit_validate: status 24") != NULL);
    CHECK(strstr(err, "word +0x810 = 0x2805503e is not one of the 12 value(s)") != NULL);
    free(set);
    set = load_set("AGXUMD_SET_B3", "./scratch/agxcap-m5-2026-11-21/replay14", "b3_geo1m", &sl);
    if (set) {
        CHECK_EQ(r2b_convert(set, sl, &c, &cl, NULL, err, sizeof err), -1);
        CHECK(strstr(err, "word +0x810 = 0x29055124") != NULL);
        free(set);
    }
}

TEST(rpl2bridge_refuses_the_1080p_sets_with_the_arena_window_and_the_overshoot)
{
    size_t sl = 0;
    uint8_t *set = load_set("AGXUMD_SET_RB", "./scratch/agxgen/rb", "rb_geo_1m_1080p", &sl), *c = NULL;
    char err[800] = "";
    size_t cl = 0;

    if (!set) {
        agx_skip("rb_geo_1m_1080p.rpl not readable");
        return;
    }
    CHECK_EQ(r2b_convert(set, sl, &c, &cl, NULL, err, sizeof err), -1);
    CHECK(c == NULL);
    CHECK(strstr(err, "segment 10 (VA 0x10000080000, 0x818000 bytes, kind 2) starts in arena window 2") != NULL);
    CHECK(strstr(err, "3244032 bytes (0x318000) past the window") != NULL);
    free(set);
}

TEST(rpl2bridge_check_names_the_word_and_the_limit_of_a_tampered_container)
{
    size_t sl = 0, cl = 0;
    uint8_t *set = load_set("AGXUMD_SET_RB", "./scratch/agxgen/rb", "rb_geo_1m_256", &sl), *c = NULL;
    struct r2b_info in;
    char err[800] = "";

    if (!set) {
        agx_skip("rb_geo_1m_256.rpl not readable");
        return;
    }
    CHECK_EQ(r2b_convert(set, sl, &c, &cl, &in, err, sizeof err), 0);
    if (!c) {
        free(set);
        return;
    }
    {   /* a value outside the allow-list in the blob's user block */
        uint8_t *t = malloc(cl);
        uint8_t *u;

        memcpy(t, c, cl);
        u = t + in.abi_off + sizeof(agx_submit_hdr) + sizeof(agx_cmd_render);
        u[0x810] ^= 0x5a;
        CHECK_EQ(r2b_check(t, cl, err, sizeof err), -1);
        CHECK(strstr(err, "word +0x810") != NULL);
        memcpy(t, c, cl);
        u = t + in.abi_off + sizeof(agx_submit_hdr) + sizeof(agx_cmd_render);
        u[0x3b0 + 5] = 0x20;                 /* scissor array address word: inside the user half (limit 2^41) but in no staged segment */
        u[0x3b0 + 4] = 0x00;
        CHECK_EQ(r2b_check(t, cl, err, sizeof err), -1);
        CHECK(strstr(err, "user block address word +0x3b0") != NULL || strstr(err, "word +0x3b0") != NULL);
        memcpy(t, c, cl);
        CHECK_EQ(r2b_check(t, cl, err, sizeof err), 0);
        CHECK_EQ(r2b_check(t, R2B_FILE_MAX + 1, err, sizeof err), -1);        /* the monitor's load buffer */
        CHECK(strstr(err, "over the monitor's load buffer") != NULL);
        t[0x0c] = 0;                                                          /* flag bit 0 clear */
        CHECK_EQ(r2b_check(t, cl, err, sizeof err), -1);
        free(t);
    }
    free(c);
    free(set);
}
