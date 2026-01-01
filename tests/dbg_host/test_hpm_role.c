// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* hpm_role_core.c: the debug port's role fix. The role decode against the hpm0 readings of 2026-11-19 (USB2 and Thunderbolt cable, good and bad attach), the
 * partner evidence (reg 0x48, a Discover Identity ACK, an Apple VDM; a non-host identity wins over a VDM), the replay of the photographed bad attaches that
 * db08afc slept through, the command outcomes (accepted, wait, refused, !CMD, timeout), the bounds, the attach line and the console text; and the two halves of
 * the 4CC (hpm_cc_begin / hpm_cc_check / hpm_cc_abort) against a fake mailbox. */
#include <stdio.h>
#include <string.h>
#include "dbg_test.h"
#include "hpm_role_core.h"

static void hexport(struct hpm_port *p, const char *status, const char *data)
{
    memset(p, 0, sizeof *p);
    for (int i = 0; i < 5; i++) {
        sscanf(status + 2 * i, "%2hhx", &p->status[i]);
        sscanf(data + 2 * i, "%2hhx", &p->data[i]);
    }
    memcpy(p->mode, "APP ", 4);
}

/* the readings of the logs (status, data) */
#define GOOD_S "1db60c1000" /* USB2 cable */
#define GOOD_D "9300009000"
#define BAD_S "fd82821000"
#define BAD_D "1300009000"
#define USB3_S "fd80821000"
#define USB3_D "7300008000"
#define TB_GOOD_S "0db20c1000" /* Thunderbolt cable, 2026-11-19 00:42.302 */
#define TB_GOOD_D "9100809800"
#define TB_BAD_S "ef82821000"  /* 01:42.552 and 02:40.807 */
#define TB_BAD_D "1100809600"
#define CCONLY_S "0900005000"  /* 01:40.557: the M1 reset its controller; the plug bit stays */
#define NOPLUG_S "0200005000"
#define ZERO_D "0000000000"

static const u8 ID_ACK[9] = {0x27, 0x41, 0xa0, 0x00, 0xff, 0xac, 0x05, 0x00, 0xd5};  /* 0x4f: seq=1 n=7 w0=0xff00a041 w1=0xd50005ac */
static const u8 UVDM_D2[9] = {0x22, 0xd2, 0x01, 0xac, 0x05, 0x2e, 0x00, 0x03, 0x00}; /* 0x4f: w0=0x05ac01d2 w1=0x0003002e */
static const u8 ID48_MAC[13] = {0x06, 0xac, 0x05, 0x00, 0xd5, 0, 0, 0, 0, 0x15, 0x31, 0x14, 0x73}; /* 0x48: 6 VDOs, ID Header 0xd50005ac, pid 0x7314 */
static const u8 ID48_EMPTY[13] = {0};

TEST(role_bits_of_the_logged_readings) {
    struct hpm_port p;
    struct hpm_role_bits b;

    hexport(&p, GOOD_S, GOOD_D);
    hpm_role_bits(&p, &b);
    CHECK(b.plug && b.conn && !b.source && !b.dfp && b.consistent);
    hexport(&p, TB_GOOD_S, TB_GOOD_D);
    hpm_role_bits(&p, &b);
    CHECK(b.plug && b.conn && !b.source && !b.dfp && b.consistent);
    hexport(&p, BAD_S, BAD_D);
    hpm_role_bits(&p, &b);
    CHECK(b.plug && b.conn && b.source && b.dfp && b.consistent);
    hexport(&p, USB3_S, USB3_D);
    hpm_role_bits(&p, &b);
    CHECK(b.plug && b.conn && b.source && b.dfp && b.consistent);
    hexport(&p, TB_BAD_S, TB_BAD_D); /* the reading db08afc did nothing on */
    hpm_role_bits(&p, &b);
    CHECK(b.plug && b.conn && b.source && b.dfp && b.consistent);
    hexport(&p, CCONLY_S, ZERO_D);
    hpm_role_bits(&p, &b);
    CHECK(b.plug && !b.conn && !b.source && !b.dfp);
    hexport(&p, NOPLUG_S, ZERO_D);
    hpm_role_bits(&p, &b);
    CHECK(!b.plug);
    hexport(&p, "5d00001000", "9300000000"); /* STATUS says DFP, DATA_STATUS says UFP */
    hpm_role_bits(&p, &b);
    CHECK(!b.consistent);
    CHECK_STR(hpm_role_text(&p), "role bits disagree");
}

TEST(partner_evidence) {
    struct hpm_role s;
    u8 r[13];

    CHECK(hpm_role_id_apple_host(0xd50005ac));  /* the M1's answer in the photographed log */
    CHECK(hpm_role_id_apple_host(0xd54005ac));  /* the M5's own header as the M1 shows it */
    CHECK(!hpm_role_id_apple_host(0x450005ac)); /* Apple, not a USB host: a display or a keyboard */
    CHECK(!hpm_role_id_apple_host(0xd5002188)); /* a host of another vendor */

    hpm_role_init(&s);
    CHECK_EQ(hpm_role_partner(&s), HPM_PARTNER_UNKNOWN);
    hpm_role_identity(&s, 0, ID48_EMPTY, 13); /* no VDO yet */
    CHECK_EQ(hpm_role_partner(&s), HPM_PARTNER_UNKNOWN);
    CHECK_EQ(s.id_reads, 1);
    hpm_role_identity(&s, -2, NULL, 0); /* a failed read is counted and changes nothing */
    CHECK_EQ(hpm_role_partner(&s), HPM_PARTNER_UNKNOWN);
    CHECK_EQ(s.id_rc, -2);
    hpm_role_rx(&s, UVDM_D2, 9); /* the M1's macOS talks Apple VDM to its "host" */
    CHECK_EQ(hpm_role_partner(&s), HPM_PARTNER_APPLE_VDM);
    CHECK_EQ(s.vdm_w0, 0x05ac01d2);
    hpm_role_identity(&s, 0, ID48_MAC, 13);
    CHECK_EQ(hpm_role_partner(&s), HPM_PARTNER_APPLE_HOST);
    CHECK_EQ(s.id_header, 0xd50005ac);
    CHECK_EQ(s.pid, 0x7314);

    hpm_role_init(&s);
    hpm_role_rx(&s, ID_ACK, 9);
    CHECK_EQ(hpm_role_partner(&s), HPM_PARTNER_APPLE_HOST);

    hpm_role_init(&s); /* an Apple display: Apple VDMs, but its identity says it is no host: never swapped */
    hpm_role_rx(&s, UVDM_D2, 9);
    memcpy(r, ID48_MAC, 13);
    r[4] = 0x45;
    hpm_role_identity(&s, 0, r, 13);
    CHECK_EQ(hpm_role_partner(&s), HPM_PARTNER_OTHER);

    hpm_role_init(&s);
    memcpy(r, ID_ACK, 9);
    r[1] = 0x01; /* a Discover Identity REQ with a stale w1 is no identity, and its SVID is not Apple's */
    hpm_role_rx(&s, r, 9);
    CHECK_EQ(hpm_role_partner(&s), HPM_PARTNER_UNKNOWN);
    memcpy(r, UVDM_D2, 9);
    r[0] = 0x2a; /* SOP': the cable */
    hpm_role_rx(&s, r, 9);
    CHECK_EQ(hpm_role_partner(&s), HPM_PARTNER_UNKNOWN);
    r[0] = 0x20; /* no word */
    hpm_role_rx(&s, r, 9);
    hpm_role_rx(&s, NULL, 0);
    CHECK_EQ(hpm_role_partner(&s), HPM_PARTNER_UNKNOWN);
}

/* The photographed boot of db08afc, replayed at the hold's 250 ms poll: good attach, the M1's controller reset (CC-only, plug still set), then the M5 as DFP +
 * source with only Apple UVDMs in 0x4f and (worst case) nothing in 0x48. The new logic sends SWUF 1.5 s after the bad attach; db08afc sent nothing. */
TEST(replay_of_the_bad_attaches_of_2026_11_19) {
    struct hpm_role s;
    struct hpm_port good, cc, bad;
    char line[400];
    bool act = false, lined = false;
    u32 t = 42302, sent_at = 0;

    hpm_role_init(&s);
    hexport(&good, TB_GOOD_S, TB_GOOD_D);
    hexport(&cc, CCONLY_S, ZERO_D);
    hexport(&bad, TB_BAD_S, TB_BAD_D);
    for (; t < 100557; t += 250) {
        CHECK(!hpm_role_want_identity(&s, &good)); /* a good port's registers are left alone */
        CHECK_EQ(hpm_role_step(&s, &good, t), HPM_ROLE_NONE);
        if (hpm_role_attach_line(&s, &good, t, line, sizeof line, &act)) {
            CHECK(!lined && !act);
            lined = true;
            CHECK_STR(line, "hpm: role: attach #1: M5 is UFP+sink: roles are right for the debug link, nothing to do (status=0db20c1000 data=9100809800 mode=APP)");
        }
    }
    CHECK(lined);
    for (; t < 102552; t += 250)
        CHECK_EQ(hpm_role_step(&s, &cc, t), HPM_ROLE_NONE);
    CHECK(!s.in_attach);
    lined = false;
    for (u32 t0 = t; t < t0 + 3000 && !sent_at; t += 250) {
        if (t == t0 + 250)
            hpm_role_rx(&s, UVDM_D2, 9);
        if (hpm_role_want_identity(&s, &bad))
            hpm_role_identity(&s, 0, ID48_EMPTY, 13);
        enum hpm_role_act a = hpm_role_step(&s, &bad, t);
        if (hpm_role_attach_line(&s, &bad, t, line, sizeof line, &act)) {
            lined = true;
            CHECK(act);
            CHECK(strstr(line, "hpm: role: attach #2: M5 is DFP+source, partner Apple (VDM 0x05ac01d2; 0x48 reads=6 rc=0 n=0): will send SWUF") == line);
        }
        if (a != HPM_ROLE_NONE) {
            CHECK_EQ(a, HPM_ROLE_SWUF);
            CHECK(lined); /* the attach line comes before the command */
            sent_at = t - t0;
        }
    }
    CHECK_EQ(sent_at, HPM_ROLE_SETTLE_MS);
    CHECK_EQ(s.attaches, 2);
}

TEST(swuf_then_swsk_then_fixed) {
    struct hpm_role s;
    struct hpm_port bad, good, ufp_src;
    u32 t = 100000;

    hpm_role_init(&s);
    hexport(&bad, BAD_S, BAD_D);
    hexport(&good, GOOD_S, GOOD_D);
    ufp_src = good;
    ufp_src.status[0] = 0x3d; /* plug, source, UFP */

    CHECK(hpm_role_want_identity(&s, &bad));
    hpm_role_identity(&s, 0, ID48_MAC, 13);
    CHECK(!hpm_role_want_identity(&s, &bad)); /* once it holds an identity it is not read again */
    CHECK_EQ(hpm_role_step(&s, &bad, t), HPM_ROLE_NONE);
    CHECK_EQ(hpm_role_step(&s, &bad, t + HPM_ROLE_SETTLE_MS - 1), HPM_ROLE_NONE);
    CHECK_EQ(hpm_role_step(&s, &bad, t + HPM_ROLE_SETTLE_MS), HPM_ROLE_SWUF);
    t += HPM_ROLE_SETTLE_MS;
    hpm_role_issued(&s, HPM_ROLE_SWUF, HPM_OK, t);
    CHECK_EQ(s.pending, HPM_ROLE_SWUF);
    CHECK(!hpm_role_want_identity(&s, &bad)); /* nothing but reg 0x08 is read while a command runs */
    CHECK(!hpm_role_cmd_expired(&s, t + HPM_ROLE_CMD_MS - 1));
    CHECK(hpm_role_cmd_expired(&s, t + HPM_ROLE_CMD_MS));
    CHECK_EQ(hpm_role_done(&s, HPM_OK, 0, t + 40), HPM_ROLE_SWUF);
    CHECK_EQ(s.pending, HPM_ROLE_NONE);
    CHECK_EQ(s.swuf_ok, 1);
    CHECK_EQ(hpm_role_step(&s, &ufp_src, t + 300), HPM_ROLE_NONE); /* the gap */
    CHECK(!hpm_role_fixed_now(&s, &ufp_src));
    CHECK_EQ(hpm_role_step(&s, &ufp_src, t + 40 + HPM_ROLE_NEXT_MS), HPM_ROLE_SWSK);
    hpm_role_issued(&s, HPM_ROLE_SWSK, HPM_OK, t + 1040);
    hpm_role_done(&s, HPM_OK, 0, t + 1500);
    CHECK_EQ(s.swsk_ok, 1);
    CHECK_EQ(hpm_role_step(&s, &good, t + 3000), HPM_ROLE_NONE);
    CHECK(hpm_role_fixed_now(&s, &good));
    CHECK(!hpm_role_fixed_now(&s, &good));
    CHECK_EQ(s.cmds, 2);
    CHECK_EQ(s.fixed, 1);
    for (u32 u = t + 3000; u < t + 120000; u += 250)
        CHECK_EQ(hpm_role_step(&s, &good, u), HPM_ROLE_NONE); /* a good port is left alone */
}

/* runs one attach to its end with a fixed outcome for every command; returns the commands sent */
static u32 run_attach(struct hpm_role *s, const struct hpm_port *p, u32 *t, int rc, u8 result, u32 *gave_up)
{
    u32 sent = 0;

    for (int i = 0; i < 200; i++, *t += 250) {
        if (hpm_role_want_identity(s, p))
            hpm_role_identity(s, 0, ID48_MAC, 13);
        enum hpm_role_act a = hpm_role_step(s, p, *t);
        if (a == HPM_ROLE_SWUF || a == HPM_ROLE_SWSK) {
            hpm_role_issued(s, a, HPM_OK, *t);
            hpm_role_done(s, rc, result, *t + 20);
            sent++;
        } else if (a == HPM_ROLE_GAVE_UP) {
            (*gave_up)++;
        }
    }
    return sent;
}

TEST(command_outcomes) {
    struct hpm_role s;
    struct hpm_port bad, cc;
    char line[400];
    bool act;
    u32 t = 1000, gave_up = 0;

    hexport(&bad, TB_BAD_S, TB_BAD_D);
    hexport(&cc, CCONLY_S, ZERO_D);

    hpm_role_init(&s); /* reply 1: the kext retries; here until the attach's tries are used up */
    CHECK_EQ(run_attach(&s, &bad, &t, HPM_OK, 1, &gave_up), HPM_ROLE_TRIES);
    CHECK_EQ(s.waited, HPM_ROLE_TRIES);
    CHECK_EQ(gave_up, 1);

    hpm_role_init(&s); /* reply 3: the partner rejected the swap: once, then the port is left alone */
    gave_up = 0;
    CHECK_EQ(run_attach(&s, &bad, &t, HPM_OK, 3, &gave_up), 2); /* SWUF, then SWSk (the M5 is the source), both refused */
    CHECK_EQ(s.refused, 2);
    CHECK(s.stop_swuf && s.stop_swsk);
    CHECK_EQ(gave_up, 1); /* no port configuration was read: no step b */
    hpm_role_step(&s, &cc, t);
    CHECK_EQ(hpm_role_partner(&s), HPM_PARTNER_UNKNOWN); /* the attach ended: the partner is forgotten */
    t += 250;
    CHECK_EQ(run_attach(&s, &bad, &t, HPM_OK, 3, &gave_up), 2); /* a new attach may ask once more */

    hpm_role_init(&s); /* !CMD: the controller does not take SWUF: never again in this boot, and the next attach's line says so */
    gave_up = 0;
    CHECK_EQ(run_attach(&s, &bad, &t, HPM_E_REJECTED, 0xff, &gave_up), 2);
    CHECK(s.no_swuf && s.no_swsk);
    CHECK_EQ(s.unknown_cmd, 2);
    CHECK_EQ(gave_up, 1);
    hpm_role_step(&s, &cc, t);
    t += 250;
    hpm_role_identity(&s, 0, ID48_MAC, 13);
    hpm_role_step(&s, &bad, t);
    CHECK(hpm_role_attach_line(&s, &bad, t + HPM_ROLE_SETTLE_MS, line, sizeof line, &act));
    CHECK(!act);
    CHECK(strstr(line, "attach #2: M5 is DFP+source, partner Apple host (id 0xd50005ac pid 0x7314): nothing sent, the swaps got !CMD and step b is off or used up") != NULL);
    CHECK_EQ(run_attach(&s, &bad, &t, HPM_E_REJECTED, 0xff, &gave_up), 0);
    CHECK_EQ(gave_up, 1); /* no second line for an attach in which nothing was sent */

    hpm_role_init(&s); /* no answer: retried HPM_ROLE_GAP_MS apart */
    gave_up = 0;
    CHECK_EQ(run_attach(&s, &bad, &t, HPM_E_TIMEOUT, 0xff, &gave_up), HPM_ROLE_TRIES);
    CHECK_EQ(s.failed, HPM_ROLE_TRIES);

    hpm_role_init(&s); /* the opcode could not be written: a failed command, nothing pending */
    hpm_role_identity(&s, 0, ID48_MAC, 13);
    hpm_role_step(&s, &bad, t);
    hpm_role_issued(&s, HPM_ROLE_SWUF, HPM_E_WRITE, t);
    CHECK_EQ(s.pending, HPM_ROLE_NONE);
    CHECK_EQ(s.failed, 1);
    CHECK_EQ(s.tries, 1);
}

TEST(nothing_is_sent_to_other_partners_or_on_a_good_port) {
    struct hpm_role s;
    struct hpm_port bad, good;
    char line[400];
    bool act, lined = false;
    u8 dock[13];

    hexport(&bad, TB_BAD_S, TB_BAD_D);
    hexport(&good, GOOD_S, GOOD_D);
    memcpy(dock, ID48_MAC, 13);
    dock[1] = 0x88;
    dock[2] = 0x21; /* VID 0x2188, a host-capable dock */

    hpm_role_init(&s); /* nothing identifies the partner: a USB stick, a hub */
    for (u32 t = 0; t < 120000; t += 250) {
        if (hpm_role_want_identity(&s, &bad))
            hpm_role_identity(&s, 0, ID48_EMPTY, 13);
        CHECK_EQ(hpm_role_step(&s, &bad, t), HPM_ROLE_NONE);
        if (hpm_role_attach_line(&s, &bad, t, line, sizeof line, &act)) {
            CHECK(!lined && !act);
            lined = true;
            CHECK_EQ(t, HPM_ROLE_ID_WAIT_MS);
            CHECK(strstr(line, "attach #1: M5 is DFP+source, partner not identified (0x48 reads=40 rc=0 n=0, no Apple VDM): nothing sent (status=ef82821000") != NULL);
        }
    }
    CHECK(lined);
    CHECK_EQ(s.id_reads, HPM_ROLE_ID_READS); /* the reads of 0x48 stop */
    CHECK_EQ(s.cmds, 0);

    hpm_role_init(&s); /* a dock of another vendor, even one that sends Apple VDMs */
    lined = false;
    for (u32 t = 0; t < 60000; t += 250) {
        if (t == 500)
            hpm_role_rx(&s, UVDM_D2, 9);
        if (hpm_role_want_identity(&s, &bad))
            hpm_role_identity(&s, 0, dock, 13);
        CHECK_EQ(hpm_role_step(&s, &bad, t), HPM_ROLE_NONE);
        if (hpm_role_attach_line(&s, &bad, t, line, sizeof line, &act)) {
            lined = true;
            CHECK(!act);
            CHECK(strstr(line, "partner not an Apple host (id 0xd5002188 pid 0x7314): nothing sent") != NULL);
        }
    }
    CHECK(lined);
    CHECK_EQ(s.cmds, 0);

    hpm_role_init(&s); /* the Mac on a good port */
    hpm_role_rx(&s, ID_ACK, 9);
    for (u32 t = 0; t < 120000; t += 250)
        CHECK_EQ(hpm_role_step(&s, &good, t), HPM_ROLE_NONE);
    CHECK(!hpm_role_fixed_now(&s, &good)); /* nothing was sent: no "fixed" line */
}

TEST(the_boot_cap_holds_over_many_attaches) {
    struct hpm_role s;
    struct hpm_port bad, cc;
    u32 t = 5000, sent = 0, gave_up = 0;

    hpm_role_init(&s);
    hexport(&bad, BAD_S, BAD_D);
    hexport(&cc, CCONLY_S, ZERO_D);
    for (int attach = 0; attach < 20; attach++) {
        sent += run_attach(&s, &bad, &t, HPM_E_TIMEOUT, 0xff, &gave_up);
        CHECK_EQ(hpm_role_step(&s, &cc, t), HPM_ROLE_NONE);
        t += 250;
    }
    CHECK_EQ(sent, HPM_ROLE_BOOT_MAX);
    CHECK_EQ(s.failed, HPM_ROLE_BOOT_MAX);
    CHECK_EQ(gave_up, HPM_ROLE_BOOT_MAX / HPM_ROLE_TRIES); /* one line per attach that sent something */
    CHECK_EQ(s.attaches, 20);
}

TEST(console_text) {
    struct hpm_role s;
    struct hpm_port bad, good;
    char b[400];

    hpm_role_init(&s);
    hexport(&bad, TB_BAD_S, TB_BAD_D);
    hexport(&good, TB_GOOD_S, TB_GOOD_D);
    hpm_role_identity(&s, 0, ID48_MAC, 13);
    hpm_role_step(&s, &bad, 0);
    hpm_role_fmt(b, sizeof b, 0, HPM_ROLE_SWUF, &s, &bad, 0, 0, 0, 0);
    CHECK_STR(b, "hpm: role: step a: SWUF #1 sent (M5 is DFP+source, partner Apple host (id 0xd50005ac pid 0x7314); status=ef82821000 data=1100809600 mode=APP)");
    hpm_role_issued(&s, HPM_ROLE_SWUF, HPM_OK, 1500);
    hpm_role_done(&s, HPM_OK, 0, 1535);
    hpm_role_fmt(b, sizeof b, 1, HPM_ROLE_SWUF, &s, &bad, HPM_OK, 0, 35, 0);
    CHECK_STR(b, "hpm: role: step a: SWUF #1 rc=0 ok result=0x00 ok after 35 ms claim=0x00000000: accepted, waiting for the role to change");
    hpm_role_fmt(b, sizeof b, 1, HPM_ROLE_SWSK, &s, &bad, HPM_E_REJECTED, 0xff, 5, 0x444d4321);
    CHECK_STR(b, "hpm: role: step a: SWSk #1 rc=-100 rejected result=0xff - after 5 ms claim=0x444d4321: the controller does not take this command (!CMD), not sent again in this boot");
    hpm_role_fmt(b, sizeof b, 1, HPM_ROLE_SWUF, &s, &bad, HPM_E_TIMEOUT, 0xff, 1700, 0x46555753);
    CHECK(strstr(b, "rc=-101 timeout result=0xff - after 1700 ms claim=0x46555753: no answer by the deadline, ABRT sent") != NULL);
    hpm_role_fmt(b, sizeof b, 1, HPM_ROLE_SWUF, &s, &bad, HPM_OK, 3, 30, 0);
    CHECK(strstr(b, "result=0x03 rejected after 30 ms claim=0x00000000: refused, not sent again in this attach") != NULL);
    hpm_role_fmt(b, sizeof b, 3, HPM_ROLE_NONE, &s, &good, 0, 0, 0, 0);
    CHECK_STR(b, "hpm: role: fixed, M5 is UFP+sink after 1 commands in this attach (status=0db20c1000 data=9100809800 mode=APP)");
    hpm_role_fmt(b, sizeof b, 2, HPM_ROLE_GAVE_UP, &s, &bad, 0, 0, 0, 0);
    CHECK(strstr(b, "hpm: role: M5 is DFP+source, partner Apple host (id 0xd50005ac pid 0x7314): gave up after 1 swaps in this attach (1 in the boot) and 0 forced re-attaches, port left as it is") == b);
    CHECK_STR(hpm_role_op(HPM_ROLE_SWSK), "SWSk");
    CHECK(hpm_role_op(HPM_ROLE_NONE) == NULL);
    CHECK_STR(hpm_role_result_name(3), "rejected");
    CHECK_STR(hpm_rc_name(HPM_E_PENDING), "pending");
}

/* reg 0x28 bytes 0x2e..0x37 in the shape disablePort uses: four words, bits 1:0 = 2 (dual role) */
static const u8 CFG[10] = {0x0a, 0x11, 0x0a, 0x22, 0x55, 0x66, 0x8a, 0x33, 0x0a, 0x44};

TEST(scfg_payloads) {
    u8 o[HPM_SCFG_LEN];
    static const u8 off[11] = {0xee, 0x0b, 0x11, 0x0b, 0x22, 0xf4, 0x0b, 0x33, 0x0b, 0x44, 0xff};  /* disablePort(true): (b & 0x7c) | 3 */
    static const u8 sink[11] = {0xee, 0x08, 0x11, 0x08, 0x22, 0xf4, 0x88, 0x33, 0x08, 0x44, 0xff}; /* bits 1:0 = 0, nothing else */
    static const u8 orig[11] = {0xee, 0x0a, 0x11, 0x0a, 0x22, 0xf4, 0x8a, 0x33, 0x0a, 0x44, 0xff};
    struct hpm_role s;
    u8 c[10];

    hpm_role_scfg(o, CFG, HPM_ROLE_SCFG_OFF);
    CHECK_MEM(o, off, 11);
    hpm_role_scfg(o, CFG, HPM_ROLE_SCFG_SINK);
    CHECK_MEM(o, sink, 11);
    hpm_role_scfg(o, CFG, HPM_ROLE_SCFG_RESTORE);
    CHECK_MEM(o, orig, 11);
    hpm_role_init(&s);
    hpm_role_cfg(&s, 0, CFG);
    CHECK(s.cfg_ok && !s.no_force);
    memcpy(c, CFG, 10);
    c[0] = 0x09; /* not "dual role": the field is not where step b expects it */
    hpm_role_init(&s);
    hpm_role_cfg(&s, 0, c);
    CHECK(!s.cfg_ok && s.no_force);
    hpm_role_init(&s);
    hpm_role_cfg(&s, -11, NULL);
    CHECK(s.have_cfg && s.no_force);
}

/* The hardware run of e15dc60: SWUF answered 3 in 2 ms. The ladder: SWUF, SWSk, then step b: SCfg off, detach, SCfg sink-only, the M1 attaches as source,
 * SCfg restore after 2 s of a good port. scfg_rc/scfg_result = what the chip answers to "SCfg sink-only". Returns the order of the commands as letters. */
static void run_ladder(struct hpm_role *s, int sink_rc, u8 sink_result, bool reattach_good, char *order, u32 *gave_up)
{
    struct hpm_port bad, cc, good;
    u32 t = 1000;
    size_t n = 0;

    hexport(&bad, TB_BAD_S, TB_BAD_D);
    hexport(&cc, CCONLY_S, ZERO_D);
    hexport(&good, TB_GOOD_S, TB_GOOD_D);
    hpm_role_cfg(s, 0, CFG);
    for (int i = 0; i < 400 && n < 30; i++, t += 250) {
        const struct hpm_port *p = s->phase == HPM_FORCE_WAIT_DETACH ? &cc : s->phase == HPM_FORCE_WAIT_ATTACH && reattach_good ? &good :
                                   s->phase == HPM_FORCE_WAIT_ATTACH ? &cc : s->forced && reattach_good ? &good : &bad;
        if (hpm_role_want_identity(s, p))
            hpm_role_identity(s, 0, ID48_MAC, 13);
        enum hpm_role_act a = hpm_role_step(s, p, t);
        if (a == HPM_ROLE_NONE)
            continue;
        if (a == HPM_ROLE_GAVE_UP) {
            (*gave_up)++;
            order[n++] = 'G';
            continue;
        }
        order[n++] = a == HPM_ROLE_SWUF ? 'U' : a == HPM_ROLE_SWSK ? 'K' : a == HPM_ROLE_SCFG_OFF ? 'o' : a == HPM_ROLE_SCFG_SINK ? 's' : 'r';
        hpm_role_issued(s, a, HPM_OK, t);
        if (a == HPM_ROLE_SCFG_SINK)
            hpm_role_done(s, sink_rc, sink_result, t + 2);
        else
            hpm_role_done(s, HPM_OK, a == HPM_ROLE_SWUF || a == HPM_ROLE_SWSK ? 3 : 0, t + 2);
    }
    order[n] = 0;
}

TEST(ladder_forces_a_sink_only_reattach_and_restores) {
    struct hpm_role s;
    char order[32];
    u32 gave_up = 0;

    hpm_role_init(&s);
    run_ladder(&s, HPM_OK, 0, true, order, &gave_up);
    CHECK_STR(order, "UKosr"); /* swaps refused, one forced re-attach, the restore; the good port is then left alone */
    CHECK_EQ(s.forced, 1);
    CHECK(!s.cfg_dirty);
    CHECK_EQ(s.phase, HPM_FORCE_IDLE);
    CHECK_EQ(gave_up, 0);
    CHECK_EQ(s.scfg_cmds, 3);
}

TEST(ladder_is_bounded_when_the_partner_never_comes_back_right) {
    struct hpm_role s;
    char order[32];
    u32 gave_up = 0;

    hpm_role_init(&s);
    run_ladder(&s, HPM_OK, 0, false, order, &gave_up);
    /* two forced re-attaches (each restored at its deadline), swaps again in each new attach, then the port is left alone for the boot */
    CHECK_STR(order, "UKosrUKosrUKG");
    CHECK_EQ(s.forced, HPM_ROLE_FORCE_MAX);
    CHECK(!s.cfg_dirty);
    CHECK_EQ(gave_up, 1);
}

TEST(ladder_restores_at_once_when_sink_only_is_not_taken_and_on_leaving_the_hold) {
    struct hpm_role s;
    struct hpm_port bad;
    char order[32];
    u32 gave_up = 0;

    hpm_role_init(&s);
    run_ladder(&s, HPM_OK, 3, false, order, &gave_up);
    CHECK(strstr(order, "UKosr") == order); /* the disabled port gets its original words back right after the refusal */
    CHECK(!s.cfg_dirty);

    hpm_role_init(&s); /* an OS start in the middle of step b: the caller has to restore, and step b never runs again */
    hexport(&bad, TB_BAD_S, TB_BAD_D);
    hpm_role_cfg(&s, 0, CFG);
    hpm_role_issued(&s, HPM_ROLE_SCFG_OFF, HPM_OK, 100);
    hpm_role_done(&s, HPM_OK, 0, 110);
    CHECK(s.cfg_dirty);
    CHECK_EQ(s.phase, HPM_FORCE_WAIT_DETACH);
    CHECK(hpm_role_leave_hold(&s));
    hpm_role_restored(&s, true);
    CHECK(!s.cfg_dirty);
    CHECK_EQ(s.phase, HPM_FORCE_IDLE);
    CHECK(!hpm_role_leave_hold(&s)); /* nothing to restore: nothing is sent */
    gave_up = 0;
    {
        u32 t = 5000, sent = 0;
        for (int i = 0; i < 200; i++, t += 250) {
            if (hpm_role_want_identity(&s, &bad))
                hpm_role_identity(&s, 0, ID48_MAC, 13);
            enum hpm_role_act a = hpm_role_step(&s, &bad, t);
            CHECK(a != HPM_ROLE_SCFG_OFF && a != HPM_ROLE_SCFG_SINK);
            if (a == HPM_ROLE_SWUF || a == HPM_ROLE_SWSK) {
                hpm_role_issued(&s, a, HPM_OK, t);
                hpm_role_done(&s, HPM_OK, 3, t + 2);
                sent++;
            }
        }
        CHECK_EQ(sent, 2);
    }

    hpm_role_init(&s); /* a restore that fails three times is given up loudly and step b is off */
    hpm_role_cfg(&s, 0, CFG);
    hpm_role_issued(&s, HPM_ROLE_SCFG_OFF, HPM_OK, 100);
    hpm_role_done(&s, HPM_E_TIMEOUT, 0xff, 1800);
    CHECK_EQ(s.phase, HPM_FORCE_NEED_RESTORE);
    for (int i = 0; i < HPM_ROLE_RESTORE_TRIES; i++) {
        CHECK_EQ(hpm_role_step(&s, &bad, 10000 + 1000 * i), HPM_ROLE_SCFG_RESTORE);
        hpm_role_issued(&s, HPM_ROLE_SCFG_RESTORE, HPM_OK, 10000 + 1000 * i);
        hpm_role_done(&s, HPM_E_TIMEOUT, 0xff, 10000 + 1000 * i + 10);
    }
    CHECK_EQ(s.phase, HPM_FORCE_IDLE);
    CHECK(s.no_force && s.cfg_dirty);
    CHECK_EQ(s.restore_fail, 1);
}

TEST(step_a_swsk_then_swuf_again) {
    struct hpm_role s;
    struct hpm_port bad, dfp_sink;
    u32 t = 0;

    hpm_role_init(&s);
    hexport(&bad, TB_BAD_S, TB_BAD_D);
    dfp_sink = bad;
    dfp_sink.status[0] &= (u8)~0x20; /* DFP, sink */
    hpm_role_identity(&s, 0, ID48_MAC, 13);
    hpm_role_step(&s, &bad, t);
    t += HPM_ROLE_SETTLE_MS;
    CHECK_EQ(hpm_role_step(&s, &bad, t), HPM_ROLE_SWUF);
    hpm_role_issued(&s, HPM_ROLE_SWUF, HPM_OK, t);
    hpm_role_done(&s, HPM_OK, 3, t + 2); /* the hardware's answer */
    t += HPM_ROLE_NEXT_MS + 2;
    CHECK_EQ(hpm_role_step(&s, &bad, t), HPM_ROLE_SWSK);
    hpm_role_issued(&s, HPM_ROLE_SWSK, HPM_OK, t);
    hpm_role_done(&s, HPM_OK, 0, t + 400); /* the power swap went through */
    t += HPM_ROLE_NEXT_MS + 400;
    CHECK_EQ(hpm_role_step(&s, &dfp_sink, t), HPM_ROLE_SWUF); /* as the sink, once more */
    hpm_role_issued(&s, HPM_ROLE_SWUF, HPM_OK, t);
    hpm_role_done(&s, HPM_OK, 3, t + 2);
    t += HPM_ROLE_NEXT_MS + 2;
    CHECK_EQ(hpm_role_step(&s, &dfp_sink, t), HPM_ROLE_GAVE_UP); /* no port configuration here: no step b */
    CHECK_EQ(s.cmds, 3);
}

TEST(step_b_text) {
    struct hpm_role s;
    struct hpm_port bad;
    char b[400];

    hpm_role_init(&s);
    hexport(&bad, TB_BAD_S, TB_BAD_D);
    hpm_role_cfg(&s, 0, CFG);
    hpm_role_fmt(b, sizeof b, 0, HPM_ROLE_SCFG_OFF, &s, &bad, 0, 0, 0, 0);
    CHECK_STR(b, "hpm: role: step b: SCfg off sent, forced re-attach 1 of 2 (M5 is DFP+source; status=ef82821000 data=1100809600 mode=APP)");
    hpm_role_issued(&s, HPM_ROLE_SCFG_OFF, HPM_OK, 0);
    hpm_role_done(&s, HPM_OK, 0, 4);
    hpm_role_fmt(b, sizeof b, 1, HPM_ROLE_SCFG_OFF, &s, &bad, HPM_OK, 0, 4, 0);
    CHECK_STR(b, "hpm: role: step b: SCfg off rc=0 ok result=0x00 after 4 ms claim=0x00000000: port disabled, waiting for the detach");
    hpm_role_issued(&s, HPM_ROLE_SCFG_SINK, HPM_OK, 300);
    hpm_role_done(&s, HPM_OK, 3, 304);
    hpm_role_fmt(b, sizeof b, 1, HPM_ROLE_SCFG_SINK, &s, &bad, HPM_OK, 3, 4, 0);
    CHECK(strstr(b, "step b: SCfg sink-only rc=0 ok result=0x03 after 4 ms claim=0x00000000: failed, the original configuration is sent next") != NULL);
    hpm_role_issued(&s, HPM_ROLE_SCFG_RESTORE, HPM_OK, 310);
    hpm_role_done(&s, HPM_OK, 0, 314);
    hpm_role_fmt(b, sizeof b, 1, HPM_ROLE_SCFG_RESTORE, &s, &bad, HPM_OK, 0, 4, 0);
    CHECK(strstr(b, "step b: SCfg restore rc=0 ok result=0x00 after 4 ms claim=0x00000000: original port configuration is back") != NULL);
}

/* ---- the two halves of the 4CC against a fake mailbox ---- */
struct fake {
    u8 cmd[4], data[4];
    u32 writes, polls_left; /* reads of 0x08 that still show the opcode */
    u8 answer[4];           /* what 0x08 reads once polls_left is 0 */
    u8 log[16][6];          /* reg, len, the first four bytes */
};

static int f_read(void *ctx, u8 reg, u8 *buf, size_t len)
{
    struct fake *f = ctx;

    if (reg == HPM_REG_CMD) {
        if (f->polls_left)
            f->polls_left--;
        else if (f->writes && memcmp(f->cmd, "ABRT", 4))
            memcpy(f->cmd, f->answer, 4);
        memcpy(buf, f->cmd, len < 4 ? len : 4);
        return 0;
    }
    if (reg == HPM_REG_DATA) {
        memcpy(buf, f->data, len < 4 ? len : 4);
        return 0;
    }
    return -1;
}

static int f_write(void *ctx, u8 reg, const u8 *buf, size_t len)
{
    struct fake *f = ctx;

    if (f->writes < 16) {
        f->log[f->writes][0] = reg;
        f->log[f->writes][1] = (u8)len;
        memcpy(f->log[f->writes] + 2, buf, len < 4 ? len : 4);
    }
    f->writes++;
    memcpy(reg == HPM_REG_CMD ? f->cmd : f->data, buf, len < 4 ? len : 4);
    return 0;
}

static void f_pause(void *ctx) {}

TEST(cc_halves_send_the_kexts_frame) {
    struct fake f = {.polls_left = 3};
    struct hpm_io io = {f_read, f_write, f_pause, &f};
    static const u8 zero[1] = {0};
    u32 claim = 0xffffffff;

    /* roleSwap: one payload byte 0x00 to 0x09, then "SWUF" to 0x08, first character first */
    f.polls_left = 0;
    CHECK_EQ(hpm_cc_begin(&io, "SWUF", zero, 1, &claim), HPM_OK);
    CHECK_EQ(f.writes, 2);
    CHECK_EQ(f.log[0][0], HPM_REG_DATA);
    CHECK_EQ(f.log[0][1], 1);
    CHECK_EQ(f.log[0][2], 0);
    CHECK_EQ(f.log[1][0], HPM_REG_CMD);
    CHECK_MEM(f.log[1] + 2, "SWUF", 4);
    f.polls_left = 2; /* the chip is at it */
    CHECK_EQ(hpm_cc_check(&io, &claim), HPM_E_PENDING);
    CHECK_EQ(claim, 0x46555753);
    CHECK_EQ(hpm_cc_check(&io, &claim), HPM_E_PENDING);
    CHECK_EQ(hpm_cc_check(&io, &claim), HPM_OK); /* cleared: done */
    CHECK_EQ(claim, 0);
    CHECK_EQ(f.writes, 2);
}

TEST(cc_check_clears_a_refusal_and_abort_frees_the_mailbox) {
    struct fake f = {0};
    struct hpm_io io = {f_read, f_write, f_pause, &f};
    u32 claim = 0;

    memcpy(f.answer, "!CMD", 4);
    CHECK_EQ(hpm_cc_begin(&io, "SWSk", NULL, 0, &claim), HPM_OK);
    CHECK_EQ(hpm_cc_check(&io, &claim), HPM_E_REJECTED);
    CHECK_EQ(claim, HPM_CLAIM_REJECT);
    CHECK_EQ(f.writes, 2); /* the opcode, then the 0 that clears the "!CMD" as atomic4CC does */
    CHECK_EQ(f.log[1][0], HPM_REG_CMD);
    CHECK_MEM(f.log[1] + 2, "\0\0\0\0", 4);

    memset(&f, 0, sizeof f); /* a command the chip never answers: ABRT, and 0 over an ABRT the chip left */
    CHECK_EQ(hpm_cc_begin(&io, "SWUF", NULL, 0, &claim), HPM_OK);
    f.polls_left = 1000000;
    CHECK_EQ(hpm_cc_check(&io, &claim), HPM_E_PENDING);
    CHECK_EQ(hpm_cc_abort(&io, &claim), HPM_OK);
    CHECK_EQ(f.writes, 3);
    CHECK_MEM(f.log[1] + 2, "ABRT", 4);
    CHECK_MEM(f.log[2] + 2, "\0\0\0\0", 4);

    memset(&f, 0, sizeof f); /* a foreign claim is aborted before our command, as before */
    memcpy(f.cmd, "SSPS", 4);
    f.writes = 0;
    CHECK_EQ(hpm_cc_begin(&io, "SWUF", NULL, 0, &claim), HPM_E_BUSY); /* this fake never frees it */
}
