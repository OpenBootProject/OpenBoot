// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* test_notesring.c: the console lines of the guard's notes drain (cpuperf_notes_drain on the tick of a guest vCPU).
 * TICK_NOTES_RING=1 sends them to the log ring only: the serial port is polled at 115200 baud, so one line of 160 characters holds the vCPU for 14 ms.
 * Built twice: notesring (no switch: every line reaches every console device, as before) and notesring_on (-DTICK_NOTES_RING). The real iodev.c over fake devices,
 * a fake lock and a fake ring. No hardware. */
#include "dbg_test.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "iodev.h"
#include "lifeline.h"
#include "memory.h"

static bool g_mmu = true;
#define mmu_active()  (g_mmu)
#define is_boot_cpu() (true)
#include "../../openboot/src/iodev.c"

static char g_ring[4096], g_port[3][4096];
static size_t g_ring_n, g_port_n[3];
static int g_me = 1, g_owner, g_depth; /* the core that runs, the core that holds the console lock, how often */

void lifeline_log_write(const void *buf, size_t len)
{
    memcpy(g_ring + g_ring_n, buf, len);
    g_ring_n += len;
}

bool spin_trylock(spinlock_t *l)
{
    if (l != &console_lock)
        return true;
    if (g_owner && g_owner != g_me)
        return false;
    g_owner = g_me;
    g_depth++;
    return true;
}

void spin_lock(spinlock_t *l)
{
    CHECK(spin_trylock(l)); /* a core that would spin here for ever fails the test */
}

void spin_unlock(spinlock_t *l)
{
    if (l != &console_lock)
        return;
    CHECK_EQ(g_owner, g_me);
    CHECK(g_depth > 0);
    if (!--g_depth)
        g_owner = 0;
}

static bool can(void *o) { return true; }
static ssize_t wr(void *o, const void *buf, size_t len)
{
    size_t i = (size_t)o;
    memcpy(g_port[i] + g_port_n[i], buf, len);
    g_port_n[i] += len;
    return (ssize_t)len;
}
static const struct iodev_ops ops = {.can_write = can, .write = wr};
struct iodev iodev_uart = {.ops = &ops, .usage = USAGE_CONSOLE, .opaque = (void *)0};
struct iodev iodev_dockchannel_uart = {.ops = &ops, .usage = USAGE_CONSOLE, .opaque = (void *)1};
struct iodev iodev_fb = {.ops = &ops, .usage = USAGE_CONSOLE, .opaque = (void *)2};
struct iodev iodev_log = {.ops = &ops, .usage = 0, .opaque = (void *)0};

static void fresh(void)
{
    g_ring_n = g_port_n[0] = g_port_n[1] = g_port_n[2] = 0;
    memset(g_ring, 0, sizeof g_ring);
    memset(g_port, 0, sizeof g_port);
    g_me = 1;
    CHECK_EQ(g_owner, 0);
}
static void say(const char *s) { iodev_console_write(s, strlen(s)); }

/* what cpuperf_boot.c does; its text is compared below */
static bool admit(void)
{
    if (!iodev_console_trylock())
        return false;
#ifdef TICK_NOTES_RING
    iodev_console_ring_only(true);
#endif
    return true;
}
static void release(void)
{
#ifdef TICK_NOTES_RING
    iodev_console_ring_only(false);
#endif
    iodev_console_unlock();
}

TEST(a_line_outside_the_drain_reaches_ring_and_devices)
{
    fresh();
    say("boot line\n");
    CHECK_STR(g_ring, "boot line\n");
    for (int i = 0; i < 3; i++)
        CHECK_STR(g_port[i], "boot line\n");
    CHECK_EQ(g_owner, 0);
}

TEST(a_line_of_the_drain)
{
    fresh();
    CHECK(admit());
    say("smctelem: ok 1\n");
    say("x"); /* a single character takes the same way */
    CHECK_EQ(g_owner, 1);
    CHECK_EQ(g_depth, 1);
    release();
    CHECK_STR(g_ring, "smctelem: ok 1\nx");
#ifdef TICK_NOTES_RING
    for (int i = 0; i < 3; i++)
        CHECK_EQ(g_port_n[i], 0);
#else
    for (int i = 0; i < 3; i++)
        CHECK_STR(g_port[i], "smctelem: ok 1\nx");
#endif
    CHECK_EQ(g_owner, 0);
}

TEST(no_device_gets_a_drained_line_later)
{
    fresh();
    CHECK(admit());
    say("from the tick\n");
    release();
    size_t before = g_port_n[0];
    say("after it\n"); /* a device catches up on con_buf here: the drained line must not be in it */
    CHECK_STR(g_port[0] + before, "after it\n");
    CHECK_STR(g_port[2] + before, "after it\n");
    CHECK_STR(g_ring, "from the tick\nafter it\n");
}

TEST(a_busy_console_refuses_the_drain_and_changes_nothing)
{
    fresh();
    g_owner = 2, g_depth = 1; /* another core is printing */
    CHECK(!admit());
    g_owner = 0, g_depth = 0;
    say("normal\n");
    CHECK_STR(g_port[0], "normal\n");
}

TEST(with_the_mmu_off_the_drain_is_refused)
{
    fresh();
    g_mmu = false;
    CHECK(!admit());
    say("early\n");
    g_mmu = true;
    CHECK_STR(g_port[0], "early\n");
}

/* cpuperf_boot.c is not linked here (it needs the whole guard): its two functions must be the ones above */
TEST(the_guard_uses_the_same_order)
{
    static char t[65536];
    FILE *f = fopen("../../openboot/src/cpuperf_boot.c", "r");
    CHECK(f != NULL);
    size_t n = fread(t, 1, sizeof t - 1, f);
    fclose(f);
    CHECK(n < sizeof t - 1);
    char *a = strstr(t, "bool cpuperf_notes_admit(void)"), *r = strstr(t, "void cpuperf_notes_release(void)"), *d = strstr(t, "void cpuperf_notes_drain(void)");
    CHECK(a && r && d && a < r && r < d);
    if (!a || !r || !d)
        return;
    char *lock = strstr(a, "if (!iodev_console_trylock())"), *on = strstr(a, "iodev_console_ring_only(true)");
    CHECK(lock && on && lock < on && on < r);
    char *off = strstr(r, "iodev_console_ring_only(false)"), *un = strstr(r, "iodev_console_unlock()");
    CHECK(off && un && off < un && un < d);
}
