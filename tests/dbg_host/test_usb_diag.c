// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* usb_diag_core.c: when the debug link's vital-signs line is due and how it reads; the producer/consumer of the snapshot (dbg_usb_evlog.h); the pure decision of the
 * stuck-OUT kick (dbg_dwc3.h). Glue (usb_diag.c) is proven on the hardware. */
#include <string.h>
#include "dbg_test.h"
#include "dbg/dbg_dwc3.h"
#include "dbg/dbg_usb_evlog.h"
#include "usb_diag_core.h"

static struct usb_diag_snap snap(u64 hb)
{
    struct usb_diag_snap s;

    memset(&s, 0, sizeof s);
    s.hb = hb;
    s.started = 1;
    s.hwo = 0xff;
    s.dsts = 0xc350;
    return s;
}

TEST(obl_line_is_one_compact_record) {
    struct usb_diag_snap s = snap(100);
    char b[400];

    s.obl_txq = 36922;
    s.obl_rx = 1234;
    s.obl_tx = 161089;
    s.obl_busy = 7;
    s.in[0] = (struct usb_diag_in){.started = 1, .used = 4, .cmpl = 128, .nrdy = 193, .hwo = 0xc3, .depcmd = 0x30007, .last_status = 0, .idle_ms = 28090};
    s.cmpl = 7;
    s.out_idle_ms = 28086;
    s.configured = 1;
    CHECK(usb_diag_format_obl(b, sizeof b, &s, true) < (int)sizeof b);
    CHECK(strstr(b, "obl: in txq=36922 sent=161089 busy=7 q=4 cmpl=128 nrdy=193 hwo=0xc3 depcmd=0x30007 st0 idle=28090ms"));
    CHECK(strstr(b, " | out cmpl=7 nrdy=0 hwo=0xff idle=28086ms rx=1234 | dsts=0xc350 cfg=1 hb=100"));
    CHECK(!strstr(b, "HB-FROZEN"));
    usb_diag_format_obl(b, sizeof b, &s, false);
    CHECK(strstr(b, " HB-FROZEN"));
    CHECK(USB_DIAG_OBL_MS == 5000);
}

TEST(obl_second_line_lists_the_last_control_requests_newest_first) {
    struct usb_diag_snap s = snap(1);
    char b[400];

    s.setup_n = 5;
    s.setup_w[0] = 0x00000921; /* slot 0 = request #5 (the 5th, index 4): 21 09 00 00 */
    s.setup_w[1] = 0x00070000;
    s.setup_w[2 * 3] = 0x00000020 << 0 | 0x00 << 8 | 0x00 << 16 | 0x00 << 24; /* slot 3 = request #4 */
    s.setup_w[2 * 3 + 1] = 0x00000007;
    s.d_resets = 2;
    s.d_link = 0;
    CHECK(usb_diag_format_obl2(b, sizeof b, &s) < (int)sizeof b);
    CHECK(strstr(b, "obl: ctl n=5 last4=2109000000000700:00"));
    s.setup_ph = 0x1f; /* slot 0 completed every phase */
    s.ep0_state = 2;
    s.ep0_n[0] = 5;
    s.ep0_n[1] = 4;
    s.ep0_last_nrdy = 0x0001;
    s.unhandled = 1;
    s.last_unhandled = 0x1234;
    usb_diag_format_obl2(b, sizeof b, &s);
    CHECK(strstr(b, "last4=2109000000000700:1f"));
    CHECK(strstr(b, " | rst=2 disc=0 ulst=0 lnk=0 erratic=0 halt=0 gev=0x0"));
    s.out_short = 3;
    s.out_last = 8204;
    s.out_max = 16384;
    s.obl_frames = 7;
    s.obl_pdata = 5;
    s.obl_porder = 1;
    usb_diag_format_obl4(b, sizeof b, &s);
    CHECK(strstr(b, "obl: rx cmpl=0 short=3 last=8204 max=16384 frames=7 badcrc=0 partial=0 pdata=5 porder=1 acks=0 txmax=0 xcfb=0/0 rafail=0 cerr=0 obytes=0 fed=0 zero=0 xci=0"));
    CHECK(usb_diag_format_obl3(b, sizeof b, &s) < (int)sizeof b);
    CHECK(strstr(b, "obl: ep0 st=DATA_OUT setup=5 dnrdy=4 ddone=0 snrdy=0 sdone=0 lastn=ep0/st1 ev=0x00000000 unh=1/0x00001234"));
}

TEST(kick_due_needs_everything) {
    CHECK(dwc3_out_kick_due(true, true, 0xff, DWC3_OUT_KICK_MS, false));
    CHECK(!dwc3_out_kick_due(false, true, 0xff, DWC3_OUT_KICK_MS, false));  /* not started: the watchdog re-arms the ring instead */
    CHECK(!dwc3_out_kick_due(true, false, 0xff, DWC3_OUT_KICK_MS, false));  /* no host has sent: nothing to wait for */
    CHECK(!dwc3_out_kick_due(true, true, 0, DWC3_OUT_KICK_MS, false));      /* the hardware owns no TRB */
    CHECK(!dwc3_out_kick_due(true, true, 0xff, DWC3_OUT_KICK_MS - 1, false)); /* not quiet long enough */
    CHECK(!dwc3_out_kick_due(true, true, 0xff, 60000, true));               /* once per quiet spell */
}

TEST(first_look_prints_then_only_changes_and_every_ten_seconds) {
    struct usb_diag s;
    struct usb_diag_snap c = snap(100);

    memset(&s, 0, sizeof s);
    CHECK(usb_diag_step(&s, &c, 5000));      /* first */
    c.hb = 200;
    CHECK(!usb_diag_step(&s, &c, 5500));     /* not a second yet */
    CHECK(!usb_diag_step(&s, &c, 6000));     /* hb moves, nothing else changed: quiet */
    c.hb = 300;
    c.cmpl = 1;
    CHECK(usb_diag_step(&s, &c, 7000));      /* a counter changed */
    c.hb = 400;
    CHECK(!usb_diag_step(&s, &c, 8000));
    c.hb = 500;
    CHECK(!usb_diag_step(&s, &c, 16999));    /* 9.999 s since the last line */
    c.hb = 600;
    CHECK(usb_diag_step(&s, &c, 18000));     /* every 10 s (the look at 16999 counted as the last look) */
}

TEST(frozen_heartbeat_is_a_change_and_is_marked) {
    struct usb_diag s;
    struct usb_diag_snap c = snap(100);
    char line[240];

    memset(&s, 0, sizeof s);
    CHECK(usb_diag_step(&s, &c, 1000));
    c.hb = 150;
    CHECK(!usb_diag_step(&s, &c, 2000));
    CHECK(usb_diag_step(&s, &c, 3000)); /* hb did not move since the look at 2000: frozen */
    usb_diag_format(line, sizeof line, &s, &c);
    CHECK_STR(line + strlen(line) - 10, " HB-FROZEN");
    CHECK(!usb_diag_step(&s, &c, 4000)); /* still frozen, nothing else changed */
    c.hb = 160;
    CHECK(usb_diag_step(&s, &c, 5000));  /* alive again */
    usb_diag_format(line, sizeof line, &s, &c);
    CHECK(!strstr(line, "HB-FROZEN"));
}

TEST(line_format) {
    struct usb_diag s;
    struct usb_diag_snap c = snap(18234);
    char line[240];

    memset(&s, 0, sizeof s);
    c.cmpl = 412;
    c.nrdy = 3;
    c.gevntcount = 0x40;
    c.dsts = 0xc350 | 1u << 22;
    c.paws = 291;
    c.echo_n = 2;
    c.echo_max = 5;
    c.deferred = 7;
    c.kicks = 1;
    CHECK(usb_diag_step(&s, &c, 1000));
    usb_diag_format(line, sizeof line, &s, &c);
    CHECK_STR(line, "dbg: hb=18234 ep2 st=1 cmpl=412 nrdy=3 hwo=0xff depcmd=0x0 gevntcount=0x40 dsts=0x40c350 halt=1 tadfu paws=291 echo=2/5 defer=7 kick=1");
}

TEST(diag_snapshot_round_trip_and_torn_read) {
    static struct dwc3_evlog l;
    struct dwc3_diag in, out;

    memset(&l, 0, sizeof l);
    memset(&in, 0, sizeof in);
    CHECK(!dwc3_diag_read(&l, &out)); /* nothing published */
    in.ep2_started = 1;
    in.n_complete = 9;
    in.hwo = 0x0f;
    in.paws = 4;
    dwc3_diag_publish(&l, &in);
    CHECK(dwc3_diag_read(&l, &out));
    CHECK_EQ(out.n_complete, 9);
    CHECK_EQ(out.hwo, 0x0f);
    CHECK_EQ(out.paws, 4);
    l.diag.seq |= 1; /* the producer is mid-write */
    CHECK(!dwc3_diag_read(&l, &out));
    dwc3_diag_publish(NULL, &in); /* no log kept: harmless */
}

TEST(in_and_kis_lines) {
    struct usb_diag_snap c = snap(7);
    char line[400];

    c.in[0] = (struct usb_diag_in){1, 0, 2, 1234, 5, 0x3, 0x20007, 0x6, 0, 0, 1200, 1, 0, 0};
    c.in[1] = (struct usb_diag_in){1, 0, 0, 12, 3, 0, 0, 0x6, 0, 0, 0xffffffffu, 0, 0, 0};
    c.out_idle_ms = 210;
    c.configured = 1;
    c.pending = 2;
    c.ch_tx[0] = 120;
    c.ch_flags[0] = 3;
    c.ch_flags[1] = 1;
    c.push_busy = 1;
    c.push_writes = 4;
    c.push_mask = 3;
    c.unhandled = 1;
    usb_diag_format_in(line, sizeof line, &c);
    CHECK_STR(line,
              "dbg: in ep3 st=1 fl=0 q=2 cmpl=1234 nrdy=5 hwo=0x3 depcmd=0x20007 cmd=0x6/st0 err=0 idle=1200ms kick=1 rst=0 rec=0 | "
              "ep5 st=1 fl=0 q=0 cmpl=12 nrdy=3 hwo=0x0 depcmd=0x0 cmd=0x6/st0 err=0 idle=- kick=0 rst=0 rec=0 | outidle=210ms cfg=1");
    usb_diag_format_kis(line, sizeof line, &c);
    CHECK_STR(line, "dbg: kis defer=0 sq=0 pend=2 ch0 tx=120 fl=3 ch1 tx=0 fl=1 con=ok pushbusy=1 pushw=4 mask=0x3 rearm=0 ebusy=0 drop=0 err=0 pushfr=0 unh=1/0x00000000");
}

TEST(a_stuck_in_endpoint_prints_a_line_each_second_a_quiet_one_does_not) {
    struct usb_diag s;
    struct usb_diag_snap c = snap(1);

    memset(&s, 0, sizeof s);
    CHECK(usb_diag_step(&s, &c, 1000));
    c.hb = 2;
    c.in[0].idle_ms = 5000; /* nothing queued: the idle clock alone is no news */
    CHECK(!usb_diag_step(&s, &c, 2000));
    c.hb = 3;
    c.in[0].used = 1;
    c.in[0].hwo = 1;
    c.in[0].idle_ms = 5100;
    CHECK(usb_diag_step(&s, &c, 3000));     /* data queued: news */
    c.hb = 4;
    c.in[0].idle_ms = 5600;
    CHECK(!usb_diag_step(&s, &c, 4000));    /* same second */
    c.hb = 5;
    c.in[0].idle_ms = 6200;
    CHECK(usb_diag_step(&s, &c, 5000));     /* a second more of waiting */
}
