// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <string.h>
#include "dbg_test.h"
#include "obhid.h"
#include "ui_mtp.h"

static struct mtp_rtkit rt;

static void booted(void)
{
    struct mtp_msg o[MTP_MAX_OUT];
    mtp_rtkit_init(&rt, 0x100000, 64);
    mtp_rtkit_handle(&rt, 0, (1ULL << 52) | (12ULL << 16) | 12, o);               /* HELLO */
    mtp_rtkit_handle(&rt, 0, (8ULL << 52) | (1ULL << 51) | 0x11F, o);              /* EPMAP done */
    mtp_rtkit_handle(&rt, 0, (7ULL << 52) | 0x20, o);                              /* power ack */
    mtp_rtkit_handle(&rt, 0, 0xBULL << 52, o);                                     /* booted */
}

/* what the EL2 side answers: 1 and the message, or 0 */
static int el2_reply(uint32_t ep, uint64_t msg, uint64_t *reply)
{
    struct mtp_msg o[MTP_MAX_OUT];
    uint32_t n = mtp_rtkit_handle(&rt, ep, msg, o);
    if (n != 1 || o[0].ep != ep)
        return 0;
    *reply = o[0].msg;
    return 1;
}

TEST(test_mbox_echo_matches_el2)
{
    static const struct { uint32_t ep; uint64_t type; } cases[] = { {2, 5}, {4, 8}, {4, 0xC} };
    static const uint64_t payload[] = { 0, 0x123456789abcULL, 0xFFFFFFFFFFFFFULL };

    booted();
    for (int c = 0; c < 3; c++)
        for (int p = 0; p < 3; p++) {
            uint64_t m = cases[c].type << 52 | payload[p], mine = 0, theirs = 0;
            CHECK_EQ(obhid_mbox_reply(cases[c].ep, m, &mine), 1);
            CHECK_EQ(el2_reply(cases[c].ep, m, &theirs), 1);
            CHECK_EQ(mine, theirs);
        }
}

TEST(test_mbox_ignores_rest)
{
    uint64_t r = 0;

    CHECK_EQ(obhid_mbox_reply(2, 1ULL << 52 | 4ULL << 44, &r), 0);       /* buffer request */
    CHECK_EQ(obhid_mbox_reply(0, 1ULL << 52 | 12ULL << 16 | 12, &r), 0);  /* management HELLO */
    CHECK_EQ(obhid_mbox_reply(1, 5ULL << 52, &r), 0);                     /* crashlog */
    CHECK_EQ(obhid_mbox_reply(8, 1ULL << 56, &r), 0);                     /* oslog */
}

TEST(test_mbox_never_sends_new)
{
    uint32_t s = 12345;

    booted();
    for (int i = 0; i < 10000; i++) {
        uint64_t m = 0, mine = 0, theirs = 0;
        for (int k = 0; k < 2; k++) {
            s = s * 1664525u + 1013904223u;
            m = m << 32 | s;
        }
        m = (m & ~(0xFFFULL << 52)) | (uint64_t)(i % 16) << 52;
        uint32_t ep = (uint32_t)(i / 16) % 10;
        if (obhid_mbox_reply(ep, m, &mine)) {
            CHECK_EQ(el2_reply(ep, m, &theirs), 1);
            CHECK_EQ(mine, theirs);
        }
    }
}
