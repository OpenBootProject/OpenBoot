// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The monitor of an installed object (OB_MON_WRITES=0, dbg_mon.c mon_write_refused): no raw write, no call into RAM, no test knob of the guard or the fans reaches the main core or
 * memory, by the monitor or by the gdb stub's M / X; what brings the machine back still does. The group includes test_mon.c for its fixture only: its own tests are of the full monitor and are not registered here. */
#include "dbg_test.h"
#undef TEST
#define TEST(name) static void __attribute__((unused)) name(void)
#include "test_mon.c"
#undef TEST
#define TEST(name)                                                                            \
    static void name(void);                                                                   \
    __attribute__((constructor)) static void register_##name(void) { dbg_test_register(#name, name); } \
    static void name(void)

TEST(readonly_monitor_refuses_every_write_and_test)
{
    static const char *const no[] = {"wr8 0x1000 1", "wr16 0x1000 1", "wr32 0x1000 1", "wr64 0x1000 1", "wr32", "call 0x1000", "call 0x1000 1 2", "payload run 0x1000", "test hang-main",
                                     "test fault-main", "cpuperf raise 1 4", "cpuperf apsc off 1", "cpuperf apsc on 1", "cpuperf unlatch", "cpuperf bias -30000", "cpuperf gts off",
                                     "cpuperf fans curve", "cpuperf fans hybrid", "cpuperf fans max", "el1probe reset", "dcpx latch off", "dcpx latch done", "dcpx irq off", "dcpx irq on", "dcpx panel off"};

    start();
    for (unsigned i = 0; i < sizeof no / sizeof no[0]; i++) {
        CHECK(strstr(qrcmd_out(no[i]), "refused: this image's monitor has no raw writes"));
        CHECK_EQ(mbox.req_seq, 0);
    }
    /* under a running guest the guard's knobs go another way (guard_req): refused there too */
    mbox.main_stage = DBG_STAGE_IN_UEFI;
    CHECK(strstr(qrcmd_out("cpuperf bias -30000"), "refused"));
    CHECK(strstr(qrcmd_out("cpuperf unlatch"), "refused"));
    CHECK_EQ(mbox.guard_req, 0);
    CHECK_EQ(mbox.cpuperf_bias_seq, 0);
}

TEST(readonly_monitor_keeps_the_way_back)
{
    static const struct {
        const char *line;
        u32 cmd;
    } yes[] = {{"boot auto", DBG_CMD_BOOT_AUTO}, {"altboot", DBG_CMD_ALTBOOT}, {"cpuperf fans auto", DBG_CMD_CPUPERF_FANS_AUTO}, {"uefi launch", DBG_CMD_UEFI_LAUNCH}};

    for (unsigned i = 0; i < sizeof yes / sizeof yes[0]; i++) {
        start();
        qrcmd_send(yes[i].line);
        CHECK_EQ(mbox.req_cmd, yes[i].cmd);
    }
    start();
    CHECK(!strstr(qrcmd_out("ms"), "refused"));
    CHECK(!strstr(qrcmd_out("sideload window"), "no raw writes"));
}

TEST(readonly_stub_takes_no_memory_write)
{
    start();
    CHECK_STR(lastpay(req("M10023501200,2:beef")), "E01"); /* an address the full stub writes (test_rsp.c) */
    CHECK_STR(lastpay(req("X10023501200,0:")), "E01");
}
