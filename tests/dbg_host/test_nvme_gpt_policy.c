// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* nvme_gpt_policy.c: a staged entry array is judged against the reference. Apple slots must be byte-identical; every other slot is
 * zero or a typed, unique, non-overlapping entry wholly inside the window. The first failing slot is named. gpt_policy_check judges
 * the whole staged set of 11 blocks: PMBR, headers, CRCs, pair, then the array. */
#include <string.h>
#include "dbg_test.h"
#include "dbg/dbg_util.h"
#include "gpt_fixture.h"
#include "nvme_gpt_policy.h"

#define ARR (4 * 4096)

static const struct gpt_win W = {GFX_WIN_FIRST, GFX_WIN_LAST};

static struct gpt_raw ref;
static u8 st[ARR];
static char why[64];

static u8 *slot(u8 *arr, u32 n) { return arr + n * 128; }
static void st64(u8 *p, u64 v) { memcpy(p, &v, 8); }

/* the reference with the windows, and an unmodified copy of its array as the staged array */
static void setup(void)
{
    static struct gpt_view v;
    gfx_m5(&ref, &v, true);
    memcpy(st, ref.blk[2], ARR);
    why[0] = 0;
}

static int policy(void)
{
    return gpt_policy_array(&ref, st, W, why, sizeof(why));
}

TEST(gpt_policy_unchanged_ok)
{
    setup();
    CHECK_EQ(policy(), 0);
}

/* case 1 */
TEST(gpt_policy_apple_byte_changed)
{
    for (u32 s = 0; s < 4; s++) {
        for (u32 off = 0; off < 128; off++) {
            char want[16] = "apple-slot ";
            want[11] = (char)('0' + s);
            want[12] = 0;
            setup();
            slot(st, s)[off] ^= 1u << (off & 7);
            CHECK_EQ(policy(), -1);
            CHECK_STR(why, want);
        }
    }
}

/* case 2 */
TEST(gpt_policy_win_moved_into_apple)
{
    setup();
    st64(slot(st, 6) + 32, 0xA0000FF);
    CHECK_EQ(policy(), -1);
    CHECK_STR(why, "win-range 6");
    setup();
    st64(slot(st, 7) + 40, 0xE779900);
    CHECK_EQ(policy(), -1);
    CHECK_STR(why, "win-range 7");
}

/* case 3 */
TEST(gpt_policy_new_entry_in_window_allowed)
{
    setup();
    st64(slot(st, 6) + 40, 0xE7398FF - 0x40000);
    gfx_entry(slot(st, 8), GFX_WINRE, "00000000-0000-0000-0000-0000000000b8", 0xE7398FF - 0x3FFFF, 0xE7398FF);
    CHECK_EQ(policy(), 0);
}

/* case 3 */
TEST(gpt_policy_new_entry_overlaps)
{
    setup();
    gfx_entry(slot(st, 8), GFX_WINRE, "00000000-0000-0000-0000-0000000000b8", 0xA021100, 0xA021200);
    CHECK_EQ(policy(), -1);
    CHECK_STR(why, "overlap 8");
    setup();
    gfx_entry(slot(st, 8), GFX_WINRE, "00000000-0000-0000-0000-0000000000b8", 0x22606, 0x22700);
    CHECK_EQ(policy(), -1);
    CHECK_STR(why, "win-range 8");
}

/* an Apple entry that straddles the window edge and sits in a later slot than the new entry that overlaps it */
TEST(gpt_policy_new_entry_overlaps_later_apple_slot)
{
    setup();
    gfx_entry(slot(ref.blk[2], 100), GFX_BASIC, "00000000-0000-0000-0000-0000000000c0", GFX_WIN_FIRST - 0x100, GFX_WIN_FIRST + 0xFF);
    memcpy(slot(st, 100), slot(ref.blk[2], 100), 128);
    CHECK_EQ(policy(), -1);
    CHECK_STR(why, "overlap 4"); /* the ESP in slot 4 starts inside the straddling entry */
}

/* exact edges: one shared LBA is an overlap, the neighbouring LBA is not */
TEST(gpt_policy_overlap_boundary)
{
    setup();
    st64(slot(st, 6) + 40, 0xE7398FF - 0x40000);
    gfx_entry(slot(st, 8), GFX_WINRE, "00000000-0000-0000-0000-0000000000b8", 0xE7398FF - 0x40000, 0xE7398FF);
    CHECK_EQ(policy(), -1);
    CHECK_STR(why, "overlap 8");
    setup();
    gfx_entry(slot(ref.blk[2], 100), GFX_BASIC, "00000000-0000-0000-0000-0000000000c0", GFX_WIN_FIRST - 0x100, GFX_WIN_FIRST);
    memcpy(slot(st, 100), slot(ref.blk[2], 100), 128);
    CHECK_EQ(policy(), -1);
    CHECK_STR(why, "overlap 4");
    setup();
    gfx_entry(slot(ref.blk[2], 100), GFX_BASIC, "00000000-0000-0000-0000-0000000000c0", GFX_WIN_FIRST - 0x100, GFX_WIN_FIRST - 1);
    memcpy(slot(st, 100), slot(ref.blk[2], 100), 128);
    CHECK_EQ(policy(), 0);
}

/* out-of-range slot numbers fail closed */
TEST(gpt_slot_apple_out_of_range)
{
    setup();
    CHECK(gpt_slot_apple(&ref, GPT_MAX_ENTRIES, W));
    CHECK(gpt_slot_apple(&ref, 0xFFFFFFFFu, W));
}

/* case 9 */
TEST(gpt_policy_slot_reorder)
{
    setup();
    memcpy(slot(st, 2), slot(st, 4), 128);
    memset(slot(st, 4), 0, 128);
    CHECK_EQ(policy(), -1);
    CHECK_STR(why, "apple-slot 2");
    setup();
    memcpy(slot(st, 9), slot(st, 1), 128);
    memset(slot(st, 1), 0, 128);
    CHECK_EQ(policy(), -1);
    CHECK_STR(why, "apple-slot 1");
}

TEST(gpt_policy_dup_guid)
{
    setup();
    gfx_entry(slot(st, 8), GFX_WINRE, "00000000-0000-0000-0000-0000000000b6", 0xE7398FF - 0x3FFFF, 0xE7398FF);
    st64(slot(st, 6) + 40, 0xE7398FF - 0x40000);
    CHECK_EQ(policy(), -1);
    CHECK_STR(why, "dup-guid 8");
}

TEST(gpt_policy_type_outside_allowlist)
{
    setup();
    gfx_entry(slot(st, 6), GFX_LINUX, "00000000-0000-0000-0000-0000000000b6", 0xA021100, 0xE7398FF);
    CHECK_EQ(policy(), -1);
    CHECK_STR(why, "win-type 6");
}

TEST(gpt_policy_apple_slot_zeroed_refused)
{
    setup();
    memset(slot(st, 3), 0, 128);
    CHECK_EQ(policy(), -1);
    CHECK_STR(why, "apple-slot 3");
}

TEST(gpt_policy_win_slot_zeroed_allowed)
{
    setup();
    memset(slot(st, 5), 0, 128);
    CHECK_EQ(policy(), 0);
}

/* case 10 */
TEST(gpt_policy_first_gt_last)
{
    setup();
    st64(slot(st, 6) + 32, 0xE7398FF + 1);
    CHECK_EQ(policy(), -1);
    CHECK_STR(why, "win-range 6");
}

static struct gpt_raw stg;

/* the reference with the windows and an untouched copy of it as the staged set */
static void setup_raw(void)
{
    static struct gpt_view v;
    gfx_m5(&ref, &v, true);
    memcpy(&stg, &ref, sizeof(stg));
    why[0] = 0;
}

static enum gpt_verdict check(void)
{
    return gpt_policy_check(&ref, &stg, W, why, sizeof(why));
}

/* an edit to the staged set with all four CRCs made right again */
static void edit_hdr(u32 blk, u32 off, u8 val)
{
    stg.blk[blk][off] = val;
    gfx_recrc(&stg);
}

static void st32(u8 *p, u32 v) { memcpy(p, &v, 4); }

static void reseal_hdr(u32 blk)
{
    st32(stg.blk[blk] + 16, 0);
    st32(stg.blk[blk] + 16, dbg_crc32(0, stg.blk[blk], 92));
}

TEST(gpt_policy_identical_is_noop)
{
    setup_raw();
    CHECK_EQ(check(), GPV_NOOP);
    CHECK_STR(why, "");
}

/* S6: Setup sets attributes on the Windows partitions */
TEST(gpt_policy_win_attr_change_allowed)
{
    setup_raw();
    st64(slot(stg.blk[2], 7) + 48, 0x8000000000000001ull);
    st64(slot(stg.blk[6], 7) + 48, 0x8000000000000001ull);
    gfx_recrc(&stg);
    CHECK_EQ(check(), GPV_ALLOW);
    CHECK_STR(why, "");
}

/* each header field, in the backup header as in the primary; the array is untouched so only the field can be the reason */
TEST(gpt_policy_hdr_field_changed)
{
    static const struct {
        u32 off;
        const char *name;
    } f[] = {{0, "sig"},  {8, "rev"},    {12, "size"},   {24, "my"},      {32, "alt"},    {40, "first"},
             {48, "last"}, {56, "disk"}, {72, "entries"}, {80, "count"}, {84, "esize"}};
    static const struct {
        u32 blk;
        const char *copy;
    } c[] = {{1, "pri"}, {10, "bak"}};
    for (u32 k = 0; k < 2; k++) {
        for (u32 i = 0; i < sizeof(f) / sizeof(f[0]); i++) {
            char want[32] = "hdr ";
            strcat(want, c[k].copy);
            strcat(want, " ");
            strcat(want, f[i].name);
            setup_raw();
            edit_hdr(c[k].blk, f[i].off, stg.blk[c[k].blk][f[i].off] ^ 0x10);
            CHECK_EQ(check(), GPV_REFUSE);
            CHECK_STR(why, want);
        }
    }
}

/* case 4 */
TEST(gpt_policy_hdr_my_alt_swapped)
{
    setup_raw();
    u8 t[8];
    memcpy(t, stg.blk[1] + 24, 8);
    memcpy(stg.blk[1] + 24, stg.blk[1] + 32, 8);
    memcpy(stg.blk[1] + 32, t, 8);
    gfx_recrc(&stg);
    CHECK_EQ(check(), GPV_REFUSE);
    CHECK_STR(why, "hdr pri my");
}

/* case 6: a CRC field changed alone makes that CRC wrong */
TEST(gpt_policy_hdr_crc_only_changed)
{
    setup_raw();
    stg.blk[1][16] ^= 1;
    CHECK_EQ(check(), GPV_REFUSE);
    CHECK_STR(why, "hdr-crc pri");
    setup_raw();
    stg.blk[10][17] ^= 1;
    CHECK_EQ(check(), GPV_REFUSE);
    CHECK_STR(why, "hdr-crc bak");
}

TEST(gpt_policy_arr_crc_field_changed)
{
    setup_raw();
    stg.blk[1][88] ^= 1;
    reseal_hdr(1);
    CHECK_EQ(check(), GPV_REFUSE);
    CHECK_STR(why, "arr-crc pri");
    setup_raw();
    stg.blk[10][89] ^= 1;
    reseal_hdr(10);
    CHECK_EQ(check(), GPV_REFUSE);
    CHECK_STR(why, "arr-crc bak");
}

/* case 7 */
TEST(gpt_policy_pair_mismatch)
{
    setup_raw();
    st64(slot(stg.blk[6], 7) + 48, 1); /* backup array differs from the primary, both CRCs right */
    gfx_recrc(&stg);
    CHECK_EQ(check(), GPV_REFUSE);
    CHECK_STR(why, "pair");
}

/* case 13 */
TEST(gpt_policy_pmbr)
{
    setup_raw();
    stg.blk[0][510] = 0;
    CHECK_EQ(check(), GPV_REFUSE);
    CHECK_STR(why, "pmbr");
    setup_raw();
    stg.blk[0][4095] ^= 1; /* even a byte beyond the MBR */
    st64(slot(stg.blk[2], 7) + 48, 1);
    st64(slot(stg.blk[6], 7) + 48, 1);
    gfx_recrc(&stg);
    CHECK_EQ(check(), GPV_REFUSE);
    CHECK_STR(why, "pmbr");
    setup_raw();
    st64(slot(stg.blk[2], 7) + 48, 1);
    st64(slot(stg.blk[6], 7) + 48, 1);
    gfx_recrc(&stg);
    CHECK_EQ(check(), GPV_ALLOW);
}

/* a well-formed pair that fails the array rules is refused with the array's reason */
TEST(gpt_policy_array_reason_passes_through)
{
    setup_raw();
    stg.blk[2][3] ^= 1; /* slot 0, Apple */
    memcpy(stg.blk[6], stg.blk[2], 4 * 4096);
    gfx_recrc(&stg);
    CHECK_EQ(check(), GPV_REFUSE);
    CHECK_STR(why, "apple-slot 0");
}

/* Review Focus 5: the header tail is not part of the verdict */
TEST(gpt_policy_hdr_tail_not_compared)
{
    setup_raw();
    memset(ref.blk[1] + 512, 0xA5, 4096 - 512);
    memset(ref.blk[10] + 512, 0xA5, 4096 - 512);
    memcpy(&stg, &ref, sizeof(stg));
    memset(stg.blk[1] + 512, 0, 4096 - 512);
    memset(stg.blk[10] + 512, 0, 4096 - 512);
    CHECK_EQ(check(), GPV_ALLOW); /* the blocks differ, so not NOOP */
    st64(slot(stg.blk[2], 7) + 48, 1);
    st64(slot(stg.blk[6], 7) + 48, 1);
    gfx_recrc(&stg);
    CHECK_EQ(check(), GPV_ALLOW);
}
