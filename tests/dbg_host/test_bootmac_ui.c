// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The boot-menu entry "Restart into macOS" (bootmac_ui.c) with the UI, the NVRAM call, the WDT and the delay
 * replaced by fakes that write down what the glue did and in which order. The latch that a failed NVRAM access sets
 * lasts until the SoC is reset; bootmac_ui_forget_latch() stands for that reset between the tests. */
#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "dbg_test.h"
#include "bootmac.h"
#include "bootmac_ui.h"
#include "ui.h"

void bootmac_ui_forget_latch(void);

#define EV_MAX 16

static const char *ev[EV_MAX];     /* "flush", "restart", "reboot", or the text of a ui_log line */
static int ev_level[EV_MAX];       /* the ui_log level of a log line, -1 for the others */
static u32 ev_waited[EV_MAX];      /* the microseconds waited when the event happened */
static char ev_text[EV_MAX][160];
static int nev, restart_calls;

static int fake_rc;                /* what bootmac_restart_macos() answers */
static struct bootmac_restart fake_r;
static const char *fake_lines = ""; /* the lines of altboot that bootmac_restart_macos() hands over */

static char console[4096];         /* what reached the console: debug_printf cuts every call at 511 bytes */
static u32 waited_us;
static bool soc_resets = true;     /* a wdt_reboot() resets the SoC; false: the reset does not come */
static bool rebooting;
static jmp_buf soc_reset;

static void note(const char *what, int level)
{
    ev[nev] = what;
    ev_level[nev] = level;
    ev_waited[nev] = waited_us;
    nev++;
}

void ui_log(enum ui_level lv, const char *src, const char *msg)
{
    strncpy(ev_text[nev], msg, sizeof ev_text[0] - 1);
    note(ev_text[nev], lv);
}

int debug_printf(const char *fmt, ...)
{
    char buffer[512]; /* as in utils.c */
    va_list ap;
    int i;

    va_start(ap, fmt);
    i = vsnprintf(buffer, sizeof buffer, fmt, ap);
    va_end(ap);
    if (i > (int)sizeof buffer - 1)
        i = (int)sizeof buffer - 1;
    strncat(console, buffer, (size_t)i);
    return i;
}

void ui_flush_all(void) { note("flush", -1); }

void wdt_reboot(void)
{
    note("reboot", -1);
    rebooting = true;
}

void udelay(u32 d)
{
    waited_us += d;
    if (rebooting && soc_resets)
        longjmp(soc_reset, 1); /* the reset comes within the wait and ends the code */
}

int bootmac_restart_macos(char *out, size_t max, struct bootmac_restart *r)
{
    snprintf(out, max, "%s", fake_lines);
    restart_calls++;
    *r = fake_r;
    note("restart", -1);
    return fake_rc;
}

static void press(int rc_expected)
{
    nev = 0;
    waited_us = 0;
    rebooting = false;
    console[0] = 0;
    if (setjmp(soc_reset) == 0)
        CHECK_EQ(bootmac_ui_restart(), rc_expected);
}

static void fresh_boot(void) /* what a reset of the SoC gives: no latch, the usual fakes */
{
    bootmac_ui_forget_latch();
    restart_calls = 0;
    soc_resets = true;
    fake_lines = "";
}

static bool has(int i, const char *part)
{
    return i < nev && strstr(ev[i], part) != NULL;
}

TEST(a_written_alt_boot_volume_is_followed_by_one_reboot_after_the_notice_reached_the_screen)
{
    fresh_boot();
    fake_rc = 0;
    fake_r = (struct bootmac_restart){.bank = 8, .gen = 189};
    press(0);
    CHECK_EQ(nev, 6);
    CHECK_EQ(ev_level[0], UIL_INFO);
    CHECK(has(0, "do not power off"));
    CHECK_STR(ev[1], "flush");  /* the notice is painted before the blocking write starts */
    CHECK_STR(ev[2], "restart");
    CHECK_EQ(ev_level[3], UIL_INFO);
    CHECK(has(3, "bank8") && has(3, "189"));
    CHECK_STR(ev[4], "flush");
    CHECK_STR(ev[5], "reboot");
}

TEST(an_alt_boot_volume_that_is_already_set_reboots_and_says_nothing_was_written)
{
    fresh_boot();
    fake_rc = 0;
    fake_r = (struct bootmac_restart){.bank = -1};
    press(0);
    CHECK_EQ(nev, 6);
    CHECK_STR(ev[5], "reboot");
    CHECK_EQ(ev_level[3], UIL_INFO);
    CHECK(has(3, "already set"));
}

TEST(a_stop_logs_the_reason_as_an_error_and_neither_reboots_nor_writes)
{
    fresh_boot();
    fake_rc = BOOTMAC_RM_STOP;
    fake_r = (struct bootmac_restart){.bank = -1, .why = "no macOS candidate"};
    press(0);
    CHECK_EQ(nev, 4);
    CHECK_STR(ev[2], "restart");
    CHECK_EQ(ev_level[3], UIL_ERROR);
    CHECK(has(3, "no macOS candidate") && has(3, "nothing written"));
}

TEST(a_failed_write_logs_an_error_and_does_not_reboot)
{
    fresh_boot();
    fake_rc = BOOTMAC_RM_FAILED;
    fake_r = (struct bootmac_restart){.bank = 8, .why = "bank reads blank"};
    press(0);
    CHECK_EQ(nev, 4);
    CHECK_EQ(ev_level[3], UIL_ERROR);
    CHECK(has(3, "bank reads blank"));
    CHECK(!has(3, "restart the machine"));
}

TEST(after_a_failed_write_a_second_press_runs_no_nor_command_and_says_why)
{
    fresh_boot();
    fake_rc = BOOTMAC_RM_FAILED;
    fake_r = (struct bootmac_restart){.bank = 8, .why = "verify failed"};
    press(0);
    CHECK_EQ(restart_calls, 1);

    fake_rc = 0; /* even if the call would work now, it is not made */
    fake_r = (struct bootmac_restart){.bank = 8, .gen = 190};
    press(0);
    CHECK_EQ(restart_calls, 1);
    CHECK_EQ(nev, 1);
    CHECK_EQ(ev_level[0], UIL_ERROR);
    CHECK(has(0, "write failed") && has(0, "restart the machine"));
}

TEST(a_stop_is_not_latched_a_second_press_plans_again)
{
    fresh_boot();
    fake_rc = BOOTMAC_RM_STOP;
    fake_r = (struct bootmac_restart){.bank = -1, .why = "no macOS candidate"};
    press(0);
    fake_rc = 0;
    fake_r = (struct bootmac_restart){.bank = 8, .gen = 189};
    press(0);
    CHECK_EQ(restart_calls, 2);
    CHECK_STR(ev[5], "reboot");
}

TEST(an_unknown_controller_state_tells_to_restart_and_a_second_press_runs_no_nor_command)
{
    fresh_boot();
    fake_rc = BOOTMAC_RM_WEDGED;
    fake_r = (struct bootmac_restart){.bank = 8, .why = "controller state unknown"};
    press(0);
    CHECK_EQ(restart_calls, 1);
    CHECK_EQ(nev, 4);
    CHECK_EQ(ev_level[3], UIL_ERROR);
    CHECK(has(3, "restart the machine"));

    fake_rc = 0; /* even if the call would work now, it is not made */
    press(0);
    CHECK_EQ(restart_calls, 1);
    CHECK_EQ(nev, 1);
    CHECK_EQ(ev_level[0], UIL_ERROR);
    CHECK(has(0, "restart the machine"));
}

TEST(a_reboot_that_does_not_happen_is_reported_after_a_second_and_says_alt_boot_volume_is_set)
{
    fresh_boot();
    fake_rc = 0;
    fake_r = (struct bootmac_restart){.bank = 8, .gen = 189};
    soc_resets = false;
    press(0);
    CHECK_EQ(nev, 8);
    CHECK_STR(ev[5], "reboot");
    CHECK_EQ(ev_waited[5], 0);   /* the notice "restarting" is not delayed */
    CHECK_EQ(ev_level[6], UIL_ERROR);
    CHECK(has(6, "did not") && has(6, "alt-boot-volume") && has(6, "macOS"));
    CHECK(ev_waited[6] >= 900000 && ev_waited[6] <= 3000000);
    CHECK_STR(ev[7], "flush");   /* the line is painted */
}

TEST(a_long_altboot_output_reaches_the_console_whole)
{
    static const char tail[] = "altboot: written and verified: bank8 gen=189 holds alt-boot-volume\n";
    char lines[1900] = "";
    int i;

    fresh_boot();
    fake_rc = 0;
    fake_r = (struct bootmac_restart){.bank = 8, .gen = 189};
    for (i = 0; i < 6; i++)
        snprintf(lines + strlen(lines), sizeof lines - strlen(lines), "altboot: boot-volume=%0*d\n", 110, i);
    memset(lines + strlen(lines), 'x', 700); /* one line without the end of line, longer than debug_printf takes */
    strcat(lines, "\n");
    strcat(lines, tail);
    CHECK(strlen(lines) > 1400);
    fake_lines = lines;
    press(0);
    CHECK_STR(console, lines);
}
