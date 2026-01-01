// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* What the core refuses and what it never touches. */
#include "obusbc_rig.h"

static struct obusbc_tunable tun48[OBUSBC_MAX_TUNABLES];

TEST(no_operation_reaches_the_xhci_region)
{
    struct rig r;
    rig_init(&r);
    struct obusbc_os os = rig_os(&r);
    for (u32 i = 0; i < OBUSBC_MAX_TUNABLES; i++)
        tun48[i] = (struct obusbc_tunable){.win = OBUSBC_W_DWC3, .off = OBUSBC_DWC3_GLOBAL_BASE + 4 * i, .mask = 0xff, .val = i};
    struct obusbc_cfg cfg = {tun48, OBUSBC_MAX_TUNABLES};
    struct obusbc_state st = {0};
    CHECK_EQ(obusbc_bringup(&os, &cfg, &st), OBUSBC_OK);
    CHECK_EQ(obusbc_teardown(&os, &cfg, &st), OBUSBC_OK);
    CHECK_EQ(obusbc_replug(&os, &cfg, &st), OBUSBC_OK);
    CHECK_EQ(r.xhci_hits, 0);
    tun48[7].off = 0x80; /* a tunable below 0xc100 is refused before anything runs */
    r.nwr = 0;
    CHECK_EQ(obusbc_bringup(&os, &cfg, &st), OBUSBC_ERR_ARG);
    CHECK_EQ(r.nwr, 0);
    CHECK_EQ(r.xhci_hits, 0);
}

TEST(bad_arguments_are_refused_with_no_write)
{
    struct rig r;
    rig_init(&r);
    struct obusbc_os good = rig_os(&r), bad = good;
    struct obusbc_tunable ok = {.win = OBUSBC_W_PIPE, .off = 0x40, .mask = 1, .val = 1};
    struct obusbc_tunable t[1];
    struct obusbc_cfg cfg = {&ok, 1};
    struct obusbc_state st = {0};
    int (*calls[])(const struct obusbc_os *, const struct obusbc_cfg *, struct obusbc_state *) = {obusbc_bringup, obusbc_teardown, obusbc_replug};
    for (u32 c = 0; c < 3; c++) {
        CHECK_EQ(calls[c](NULL, &cfg, &st), OBUSBC_ERR_ARG);
        bad = good; bad.rd32 = NULL;
        CHECK_EQ(calls[c](&bad, &cfg, &st), OBUSBC_ERR_ARG);
        bad = good; bad.wr32 = NULL;
        CHECK_EQ(calls[c](&bad, &cfg, &st), OBUSBC_ERR_ARG);
        bad = good; bad.delay_us = NULL;
        CHECK_EQ(calls[c](&bad, &cfg, &st), OBUSBC_ERR_ARG);
        CHECK_EQ(calls[c](&good, NULL, &st), OBUSBC_ERR_ARG);
        CHECK_EQ(calls[c](&good, &cfg, NULL), OBUSBC_ERR_ARG);
        struct obusbc_cfg too_many = {tun48, OBUSBC_MAX_TUNABLES + 1};
        CHECK_EQ(calls[c](&good, &too_many, &st), OBUSBC_ERR_ARG);
        struct obusbc_cfg no_array = {NULL, 1};
        CHECK_EQ(calls[c](&good, &no_array, &st), OBUSBC_ERR_ARG);
        t[0] = ok; t[0].win = OBUSBC_W_COUNT;
        struct obusbc_cfg bad_win = {t, 1};
        CHECK_EQ(calls[c](&good, &bad_win, &st), OBUSBC_ERR_ARG);
        t[0] = ok; t[0].off = OBUSBC_WIN_LIMIT;
        struct obusbc_cfg bad_off = {t, 1};
        CHECK_EQ(calls[c](&good, &bad_off, &st), OBUSBC_ERR_ARG);
        t[0] = ok; t[0].off = 0x42;
        struct obusbc_cfg unaligned = {t, 1};
        CHECK_EQ(calls[c](&good, &unaligned, &st), OBUSBC_ERR_ARG);
    }
    CHECK_EQ(r.nwr, 0);
    CHECK_EQ(st.up, 0);
}
