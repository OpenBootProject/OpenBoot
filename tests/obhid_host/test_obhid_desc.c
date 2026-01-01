// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <string.h>
#include "dbg_test.h"
#include "obhid.h"

static uint32_t crc32_zlib(const uint8_t *p, uint32_t n)
{
    uint32_t c = 0xFFFFFFFFu;
    while (n--) {
        c ^= *p++;
        for (int i = 0; i < 8; i++)
            c = (c >> 1) ^ (0xEDB88320u & -(c & 1));
    }
    return ~c;
}

/* HID short-item walker: collection depth, long items, bits per (type, report id), local usages seen */
struct walk {
    int ok, depth, balanced, long_items;
    uint32_t bits[3][16];                /* 0 input, 1 output, 2 feature, by report id */
    uint32_t usage[64];                  /* page << 16 | usage */
    int nusage;
};

static int walk_desc(const uint8_t *d, uint32_t len, struct walk *w)
{
    uint32_t page = 0, size = 0, count = 0, id = 0;

    memset(w, 0, sizeof *w);
    w->balanced = 1;
    for (uint32_t i = 0; i < len;) {
        uint8_t pfx = d[i];
        uint32_t n = (pfx & 3) == 3 ? 4 : (pfx & 3), val = 0;
        int type = (pfx >> 2) & 3, tag = pfx >> 4;

        if (pfx == 0xFE) {
            w->long_items++;
            return 0;
        }
        if (i + 1 + n > len)
            return 0;
        for (uint32_t k = 0; k < n; k++)
            val |= (uint32_t)d[i + 1 + k] << (8 * k);
        i += 1 + n;

        if (type == 1) {
            if (tag == 0) page = val;
            else if (tag == 7) size = val;
            else if (tag == 8) id = val;
            else if (tag == 9) count = val;
        } else if (type == 2 && tag == 0 && w->nusage < 64) {
            w->usage[w->nusage++] = page << 16 | val;
        } else if (type == 0) {
            if (tag == 0xA) w->depth++;
            else if (tag == 0xC && --w->depth < 0) w->balanced = 0;
            else if (tag == 8 || tag == 9 || tag == 0xB) {
                if (id >= 16) return 0;
                w->bits[tag == 8 ? 0 : tag == 9 ? 1 : 2][id] += size * count;
            }
        }
    }
    w->ok = 1;
    return 1;
}

static int has_usage(const struct walk *w, uint32_t page, uint32_t usage)
{
    for (int i = 0; i < w->nusage; i++)
        if (w->usage[i] == (page << 16 | usage))
            return 1;
    return 0;
}

static uint8_t desc[4096];

static uint32_t build(uint32_t mask, struct walk *w)
{
    uint32_t n = obhid_desc_build(mask, desc, sizeof desc);
    CHECK(n > 0 && n < 65535);
    CHECK(walk_desc(desc, n, w));
    return n;
}

TEST(test_desc_blob_crc)
{
    CHECK_EQ(crc32_zlib(obhid_ptphqa_blob, 256), 0x0f4e5a27);
}

TEST(test_desc_hqa_reply_full)
{
    struct obhid_ptp p;
    uint8_t out[300];
    static const uint8_t poison[2] = { 0xAA, 0x00 };

    obhid_ptp_init(&p);
    for (int i = 0; i < 2; i++) {
        memset(out, poison[i], sizeof out);
        CHECK_EQ(obhid_feature_get(&p, OBHID_RID_PTPHQA, out, sizeof out), 257);
        CHECK_EQ(out[0], OBHID_RID_PTPHQA);
        CHECK_EQ(crc32_zlib(out + 1, 256), 0x0f4e5a27);
        CHECK_EQ(out[1], 0xFC);
        CHECK_EQ(out[256], 0xC2);
        CHECK_EQ(out[257], poison[i]);          /* nothing written past the reply */
    }
}

TEST(test_desc_balanced)
{
    static const uint32_t masks[] = { 0x1, 0x3, 0x7 };
    struct walk w;

    for (int i = 0; i < 3; i++) {
        build(masks[i], &w);
        CHECK_EQ(w.depth, 0);
        CHECK(w.balanced);
        CHECK_EQ(w.long_items, 0);
    }
}

TEST(test_desc_report_sizes)
{
    struct walk w;

    build(0x7, &w);
    CHECK_EQ(w.bits[0][1], 9 * 8);
    CHECK_EQ(w.bits[1][1], 1 * 8);
    CHECK_EQ(w.bits[0][3], 34 * 8);
    CHECK_EQ(w.bits[2][4], 1 * 8);
    CHECK_EQ(w.bits[2][5], 256 * 8);
    CHECK_EQ(w.bits[2][6], 1 * 8);
    CHECK_EQ(w.bits[2][8], 1 * 8);
    CHECK_EQ(w.bits[0][2], 5 * 8);
    CHECK_EQ(w.bits[0][7], 1 * 8);
}

TEST(test_desc_ptp_mandatory_usages)
{
    static const uint32_t u[][2] = { {0x0D, 0x51}, {0x01, 0x30}, {0x01, 0x31}, {0x0D, 0x42}, {0x0D, 0x47},
                                     {0x0D, 0x56}, {0x0D, 0x54}, {0x0D, 0x55}, {0xFF00, 0xC5}, {0x0D, 0x52} };
    struct walk w;

    build(0x3, &w);
    for (int i = 0; i < 10; i++)
        CHECK(has_usage(&w, u[i][0], u[i][1]));
}

TEST(test_desc_kbd_only_has_no_ptp)
{
    struct walk w;

    build(0x1, &w);
    for (int id = 3; id <= 8; id++)
        CHECK_EQ(w.bits[0][id] + w.bits[1][id] + w.bits[2][id], 0);
    CHECK(w.bits[0][1] > 0);
}

TEST(test_desc_cap_too_small)
{
    uint8_t small[10];

    CHECK_EQ(obhid_desc_build(0x7, small, sizeof small), 0);
}

/* ---- C4: the three HID string ids (D§14 A3), t3 = Type3InputBuffer value ---- */

static void check_str(uint32_t t3, const char *want)
{
    uint16_t u[64];
    uint32_t len = 0;

    while (want[len])
        len++;
    memset(u, 0xee, sizeof u);
    CHECK_EQ(obhid_string_utf16(t3, u, sizeof u), (len + 1) * 2);
    for (uint32_t i = 0; i < len; i++)
        CHECK_EQ(u[i], (uint16_t)want[i]);
    CHECK_EQ(u[len], 0);                 /* terminating unit */
}

TEST(test_string_ids)
{
    uint16_t u[64];

    CHECK_EQ(OBHID_STR_MANUFACTURER, 14);
    CHECK_EQ(OBHID_STR_PRODUCT, 15);
    CHECK_EQ(OBHID_STR_SERIAL, 16);
    check_str(0x0409000e, "OpenBoot");
    check_str(0x0409000f, "OpenBoot built-in keyboard and trackpad");
    check_str(0x00000010, "OBHD0001");
    check_str(0x0000000e, "OpenBoot");                 /* LANGID ignored */
    check_str(0xffff000f, "OpenBoot built-in keyboard and trackpad");
    CHECK_EQ(obhid_string_utf16(0x0409000e, u, sizeof u), 18);   /* 8 chars + terminator */
    CHECK_EQ(obhid_string_utf16(0x04090011, u, sizeof u), 0);    /* unknown id */
    CHECK_EQ(obhid_string_utf16(0x0409000d, u, sizeof u), 0);
    CHECK_EQ(obhid_string_utf16(0x00000000, u, sizeof u), 0);
    CHECK_EQ(obhid_string_utf16(0x0409010e, u, sizeof u), 0);    /* id is the low 16 bits only */
}

TEST(test_string_cap)
{
    uint16_t u[64];

    memset(u, 0xee, sizeof u);
    CHECK_EQ(obhid_string_utf16(0x0409000e, u, 4), 0);           /* cap 4 */
    CHECK_EQ(obhid_string_utf16(0x0409000e, u, 17), 0);          /* one byte short of 18 */
    CHECK_EQ(u[0], 0xeeee);                                      /* nothing written on failure */
    CHECK_EQ(obhid_string_utf16(0x0409000e, u, 18), 18);         /* exact */
    CHECK_EQ(obhid_string_utf16(0x0409000e, u, 0), 0);
}
