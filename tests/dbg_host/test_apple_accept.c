// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* apple_diff, apple_accept_value, apple_accept_ok (openboot/src/apple_accept.c). */
#include "apple_accept.h"
#include "derive_fx.h"

#define RECOVERY 3 /* gfx_m5: ISC 0, APFS 1, OBLLLOG 2 (the log entry), Recovery 3 */

static int diff(struct cx *c, struct apple_diff_line *l, int max)
{
    return apple_diff(&c->s, &c->v, l, max);
}

TEST(apple_diff_same_set_is_empty)
{
    static struct cx c;
    struct apple_diff_line l[4];
    base(&c);
    CHECK_EQ(diff(&c, l, 4), 0);
}

TEST(apple_diff_lines_resized_recovery_is_one_changed_last)
{
    static struct cx c;
    struct apple_diff_line l[4];

    base(&c);
    st64(E(&c, RECOVERY) + 40, 0xE8F5C23 - 0x1000); /* macOS shrank Recovery */
    reread(&c, true);
    CHECK_EQ(diff(&c, l, 4), 1);
    CHECK_EQ(l[0].kind, APPLE_CHANGED);
    CHECK_EQ(l[0].field, APPLE_F_LAST);
    CHECK_EQ(l[0].len, 8);
    CHECK_EQ(l[0].slot_index, 2); /* ISC, APFS, Recovery: the third Apple entry */
    CHECK_EQ(l[0].old_v[0], 0x23);
    CHECK_EQ(l[0].new_v[0], 0x23);
    CHECK_EQ(l[0].new_v[1], 0x5C - 0x10);
}

TEST(apple_diff_added_entry)
{
    static struct cx c;
    struct apple_diff_line l[4];

    base(&c);
    put(&c, 8, "7C3457EF-0000-11AA-AA11-00306543ECAC", "44444444-0000-0000-0000-000000000001", 0xE790000, 0xE79FFFF);
    reread(&c, true);
    CHECK_EQ(diff(&c, l, 4), 1);
    CHECK_EQ(l[0].kind, APPLE_ADDED);
    CHECK_EQ(l[0].slot_index, 8); /* the GPT table index */
    CHECK_EQ(l[0].len, 0);
}

TEST(apple_diff_removed_entry)
{
    static struct cx c;
    struct apple_diff_line l[4];

    base(&c);
    memset(E(&c, 1), 0, 128); /* APFS gone */
    reread(&c, true);
    CHECK_EQ(diff(&c, l, 4), 1);
    CHECK_EQ(l[0].kind, APPLE_REMOVED);
    CHECK_EQ(l[0].slot_index, 1);
}

TEST(apple_diff_name_and_attr_and_type)
{
    static struct cx c;
    struct apple_diff_line l[8];

    base(&c);
    E(&c, 1)[56] ^= 1;   /* name */
    E(&c, 1)[48] = 0x04; /* attr */
    memcpy(E(&c, 0), E(&c, 1), 16); /* ISC entry now has the APFS type */
    reread(&c, true);
    CHECK_EQ(diff(&c, l, 8), 3);
    CHECK(l[0].kind == APPLE_CHANGED && l[0].field == APPLE_F_TYPE && l[0].slot_index == 0 && l[0].len == 16);
    CHECK(l[1].kind == APPLE_CHANGED && l[1].field == APPLE_F_ATTR && l[1].slot_index == 1 && l[1].new_v[0] == 0x04);
    CHECK(l[2].kind == APPLE_CHANGED && l[2].field == APPLE_F_NAME && l[2].slot_index == 1 && l[2].len == 72);
}

TEST(apple_diff_rewritten_unique_guid_is_one_changed_unique)
{
    static struct cx c;
    struct apple_diff_line l[4];

    base(&c);
    E(&c, RECOVERY)[16] ^= 0x55;
    reread(&c, true);
    CHECK_EQ(diff(&c, l, 4), 1);
    CHECK_EQ(l[0].kind, APPLE_CHANGED);
    CHECK_EQ(l[0].field, APPLE_F_UNIQUE);
}

TEST(apple_diff_counts_past_max_and_stores_only_max)
{
    static struct cx c;
    struct apple_diff_line l[1];

    base(&c);
    memset(E(&c, 0), 0, 2 * 128); /* the three Apple entries gone */
    memset(E(&c, RECOVERY), 0, 128);
    reread(&c, true);
    CHECK_EQ(diff(&c, l, 1), 3);
    CHECK_EQ(diff(&c, l, 0), 3);
    CHECK_EQ(l[0].kind, APPLE_REMOVED);
}

TEST(apple_diff_ignores_the_log_entry_and_windows_entries)
{
    static struct cx c;
    struct apple_diff_line l[4];

    base(&c);
    st64(E(&c, 2) + 40, LOG_LAST - 5); /* our log entry may change freely: it is not Apple's */
    put(&c, 5, GFX_MSR, "55555555-0000-0000-0000-000000000001", 0xA020100, 0xA02A0FF); /* nor is anything inside the area */
    reread(&c, true);
    CHECK_EQ(diff(&c, l, 4), 0);
}

TEST(apple_accept_value_roundtrip)
{
    u8 id[16], sha[32], v[APPLE_ACCEPT_LEN];

    for (int i = 0; i < 16; i++)
        id[i] = (u8)(0x10 + i);
    for (int i = 0; i < 32; i++)
        sha[i] = (u8)(0x80 + i);
    apple_accept_value(id, sha, v);
    CHECK_MEM(v, "OBACC1", 6);
    CHECK_MEM(v + 6, id, 16);
    CHECK_MEM(v + 22, sha, 32);
    CHECK(apple_accept_ok(sha, id, v, sizeof(v)));
}

TEST(apple_accept_wrong_install_id_sha_and_tag)
{
    u8 id[16] = {1}, sha[32] = {2}, v[APPLE_ACCEPT_LEN], other[32];

    apple_accept_value(id, sha, v);
    id[0] = 9;
    CHECK(!apple_accept_ok(sha, id, v, sizeof(v)));
    id[0] = 1;
    memcpy(other, sha, 32);
    other[31] ^= 1;
    CHECK(!apple_accept_ok(other, id, v, sizeof(v)));
    v[0] = 'X';
    CHECK(!apple_accept_ok(sha, id, v, sizeof(v)));
    apple_accept_value(id, sha, v);
    v[21] ^= 1; /* last byte of the install id */
    CHECK(!apple_accept_ok(sha, id, v, sizeof(v)));
}

TEST(apple_accept_truncated_and_padded_and_missing)
{
    u8 id[16] = {1}, sha[32] = {2}, v[APPLE_ACCEPT_LEN + 1];

    memset(v, 0, sizeof(v));
    apple_accept_value(id, sha, v);
    CHECK(apple_accept_ok(sha, id, v, APPLE_ACCEPT_LEN));
    CHECK(!apple_accept_ok(sha, id, v, APPLE_ACCEPT_LEN - 1));
    CHECK(!apple_accept_ok(sha, id, v, APPLE_ACCEPT_LEN + 1));
    CHECK(!apple_accept_ok(sha, id, v, 0));
    CHECK(!apple_accept_ok(sha, id, NULL, APPLE_ACCEPT_LEN));
}

/* the whole path: macOS resizes Recovery, derive refuses, the menu takes the live digest, the owner accepts, the accepted value matches only that set */
TEST(apple_accept_path_with_derive)
{
    static struct cx c;
    u8 sha[32], v[APPLE_ACCEPT_LEN], sha2[32];
    u8 id[16] = {7};

    base(&c);
    st64(E(&c, RECOVERY) + 40, 0xE8F5C23 - 0x1000);
    reread(&c, true);
    CHECK_EQ(run(&c), -1);
    CHECK_STR(c.why, "apple-entries");
    CHECK_EQ(derive_window_live_apple(&c.s, &c.v, &c.g, c.vgid, &c.w, &c.w2, c.esp, &c.why, sha), 0);
    CHECK(memcmp(sha, c.s.apple_sha256, 32) != 0);
    apple_accept_value(id, sha, v);
    CHECK(apple_accept_ok(sha, id, v, sizeof(v)));
    CHECK(!apple_accept_ok(c.s.apple_sha256, id, v, sizeof(v))); /* not the installed set */

    st64(E(&c, RECOVERY) + 40, 0xE8F5C23 - 0x2000); /* macOS changes it again: the old acceptance does not cover it */
    reread(&c, true);
    CHECK_EQ(derive_window_live_apple(&c.s, &c.v, &c.g, c.vgid, &c.w, &c.w2, c.esp, &c.why, sha2), 0);
    CHECK(!apple_accept_ok(sha2, id, v, sizeof(v)));
}
