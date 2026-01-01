// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The `kd` monitor command of KD_VUART images (dbg_mon.c cmd_kd) over test_mon.c's fixture: the real kdv_host_poll runs against a struct kdv_page that the
 * fake memory serves, and the guest side is played with kdv_write / kdv_read on the same page. The reply format is what tools/kdbridge/kdbridge.py parses. */
#include "test_mon.c"
#include "kdvuart.h"
#include <stdlib.h>

#define KD_BASE 0x21000000ULL
static struct kdv_page *kdp;

static void kd_start(void)
{
    static bool mapped;

    start();
    if (!mapped) {
        kdp = aligned_alloc(4096, sizeof *kdp);
        fake_mem_map(KD_BASE, kdp, sizeof *kdp);
        mapped = true;
    }
    kdv_init(kdp, KDV_SUBTYPE_PL011);
    mbox.kd_vuart = KD_BASE;
}

static const char *run(const char *cmd)
{
    struct dbg_mon_out o = {text, 0, sizeof text};
    char line[512];

    strncpy(line, cmd, sizeof line);
    mon_exec(&mon, line, &o, fake_now);
    text[o.len] = 0;
    return text;
}

TEST(kd_not_running_without_page)
{
    kd_start();
    mbox.kd_vuart = 0;
    CHECK(strstr(run("kd"), "kd: not running") != NULL);
}

TEST(kd_poll_round_trip)
{
    kd_start();
    /* first poll: the heartbeat, nothing to take, 3 bytes queued for the guest */
    CHECK(strstr(run("kd poll 64 414243"), "kd: got=0 sent=3 pend=0 free=4093 seq=1\n") != NULL);
    /* the guest notices the heartbeat, reads what the host queued, and answers */
    CHECK(kdv_read(kdp, KDV_FR, 4, 100) != 0);
    CHECK_EQ(kdv_read(kdp, KDV_DR, 4, 100), 'A');
    CHECK_EQ(kdv_read(kdp, KDV_DR, 4, 100), 'B');
    CHECK_EQ(kdv_read(kdp, KDV_DR, 4, 100), 'C');
    const char *answer = "KDOK\x00\xff";
    for (int i = 0; i < 6; i++)
        kdv_write(kdp, KDV_DR, 4, (u8)answer[i], 101);
    const char *t = run("kd poll 64");
    CHECK(strstr(t, "kd: got=6 sent=0 pend=0 free=4096 seq=2\n") != NULL);
    CHECK(strstr(t, "kd-data: 4b444f4b00ff\n") != NULL);
    CHECK(strstr(run("kd poll 64"), "kd: got=0 ") != NULL);
    CHECK(strstr(run("kd poll 64"), "kd-data") == NULL);
}

TEST(kd_poll_bounds_and_bad_args)
{
    kd_start();
    CHECK(strstr(run("kd poll 0"), "bad arguments") != NULL);
    CHECK(strstr(run("kd poll 1025"), "bad arguments") != NULL);
    CHECK(strstr(run("kd poll 8 abc"), "bad arguments") != NULL);  /* odd hex */
    CHECK(strstr(run("kd poll 8 zz"), "bad arguments") != NULL);
    CHECK(strstr(run("kd nonsense"), "bad arguments") != NULL);
    /* a partial take: out_max below what the guest wrote leaves the rest pending */
    run("kd poll 1");
    kdv_read(kdp, KDV_FR, 4, 100);
    for (int i = 0; i < 10; i++)
        kdv_write(kdp, KDV_DR, 4, 'a' + i, 101);
    CHECK(strstr(run("kd poll 4"), "kd: got=4 sent=0 pend=6 ") != NULL);
    CHECK(strstr(run("kd poll 64"), "kd: got=6 ") != NULL);
}

TEST(kd_stat_prints_counters)
{
    kd_start();
    run("kd poll 1");
    const char *t = run("kd");
    CHECK(strstr(t, "kd: base 0x1f002000000 subtype 0x3 polls 1 ") != NULL);
    CHECK(strstr(t, "kd: reads 0 writes 0 ") != NULL);
    CHECK(strstr(run("help"), "virtual debug UART") != NULL);
}
