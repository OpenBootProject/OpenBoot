// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* HCI framing, BthX buffer rules and the ACL router of win/network/obbt-n1/core. */
#include <string.h>
#include "dbg_test.h"
#include "obbt_core.h"

static u32 rd32(const u8 *p) { return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; }

TEST(command_element_matches_run_i8)
{
    u8 e[16 + 260], p[16];

    memset(p, 0xff, sizeof p);
    memset(e, 0xcc, sizeof e);
    CHECK_EQ(obbt_cmd_elem(e, 260, 1, 0xff0b, p, 16), 19);
    CHECK_EQ(rd32(e), 0x00001302);
    CHECK_EQ(rd32(e + 12), 1);
    CHECK_EQ(e[16], 0x0b);
    CHECK_EQ(e[17], 0xff);
    CHECK_EQ(e[18], 16);
    CHECK_EQ(e[19], 0xff);
    CHECK_EQ(e[34], 0xff);
    CHECK_EQ(e[35], 0); /* the rest of the footer cleared */
    CHECK_EQ(obbt_cmd_elem(e, 260, 0, 0x0c03, NULL, 0), 3);
    CHECK_EQ(rd32(e), 0x00000302);
    CHECK_EQ(obbt_cmd_elem(e, 10, 0, 0xfe44, p, 8), 0);
}

TEST(packet_element_bounds)
{
    u8 e[16 + 256], pkt[260];

    memset(pkt, 1, sizeof pkt);
    CHECK_EQ(obbt_pkt_elem(e, 256, 3, pkt, 256), 256);
    CHECK_EQ(rd32(e), 0x00010002);
    CHECK_EQ(obbt_pkt_elem(e, 256, 3, pkt, 257), 0);
}

TEST(command_complete_match)
{
    static const u8 cc[] = {0x0e, 0x04, 0x01, 0x03, 0x0c, 0x00};
    static const u8 cs[] = {0x0f, 0x04, 0x00, 0x01, 0x06, 0xfc};
    static const u8 bad[] = {0x0e, 0x09, 0x01, 0x03, 0x0c, 0x00};
    u8 st = 0xaa;

    CHECK_EQ(obbt_cmd_done(cc, sizeof cc, 0x0c03, &st), 1);
    CHECK_EQ(st, 0);
    CHECK_EQ(obbt_cmd_done(cc, sizeof cc, 0x1001, &st), 0);
    CHECK_EQ(obbt_cmd_done(cs, sizeof cs, 0xfc06, &st), 2);
    CHECK_EQ(st, 0);
    CHECK_EQ(obbt_cmd_done(bad, sizeof bad, 0x0c03, &st), 0);
    CHECK_EQ(obbt_cmd_done(cc, 5, 0x0c03, &st), 0);
}

TEST(bthx_write_rules)
{
    u8 b[5 + 16];
    u8 type = 0;
    const u8 *d = NULL;
    u32 len = 0;

    memset(b, 0, sizeof b);
    b[0] = 3; b[4] = OBBT_PKT_CMD; b[5] = 0x03; b[6] = 0x0c; b[7] = 0;
    CHECK_EQ(obbt_bthx_write(b, 8, 4, 2592, &type, &d, &len), 0);
    CHECK_EQ(type, 1);
    CHECK_EQ(len, 3);
    CHECK(d == b + 5);
    CHECK_EQ(obbt_bthx_write(b, 8, 8, 2592, &type, &d, &len), -1); /* output must be 4 */
    CHECK_EQ(obbt_bthx_write(b, 7, 4, 2592, &type, &d, &len), -1); /* DataLen past the buffer */
    b[7] = 1;                                                       /* plen 1 but DataLen 3 */
    CHECK_EQ(obbt_bthx_write(b, 8, 4, 2592, &type, &d, &len), -1);
    /* ACL: handle 0x0040, length 2 */
    memset(b, 0, sizeof b);
    b[0] = 6; b[4] = OBBT_PKT_ACL; b[5] = 0x40; b[6] = 0x20; b[7] = 2; b[8] = 0; b[9] = 0xaa; b[10] = 0xbb;
    CHECK_EQ(obbt_bthx_write(b, 11, 4, 2592, &type, &d, &len), 0);
    CHECK_EQ(type, 2);
    CHECK_EQ(len, 6);
    CHECK_EQ(obbt_bthx_write(b, 11, 4, 5, &type, &d, &len), -1); /* over max ACL */
    b[4] = OBBT_PKT_EVT;
    CHECK_EQ(obbt_bthx_write(b, 11, 4, 2592, &type, &d, &len), -1);
    b[4] = OBBT_PKT_ACL; b[0] = 0xff; b[1] = 0xff; b[2] = 0xff; b[3] = 0xff; /* overflow */
    CHECK_EQ(obbt_bthx_write(b, 11, 4, 2592, &type, &d, &len), -1);
}

TEST(bthx_read_rules_and_fill)
{
    u32 t = OBBT_PKT_EVT, w = 0;
    u8 type = 0, out[5 + 6];
    static const u8 evt[6] = {0x0e, 0x04, 0x01, 0x03, 0x0c, 0x00};

    CHECK_EQ(obbt_bthx_read(&t, 4, 5, &type), 0);
    CHECK_EQ(type, 4);
    t = OBBT_PKT_ACL;
    CHECK_EQ(obbt_bthx_read(&t, 4, 5, &type), 0);
    CHECK_EQ(type, 2);
    t = OBBT_PKT_CMD;
    CHECK_EQ(obbt_bthx_read(&t, 4, 5, &type), -1);
    t = 0x104;
    CHECK_EQ(obbt_bthx_read(&t, 4, 5, &type), -1);
    t = OBBT_PKT_EVT;
    CHECK_EQ(obbt_bthx_read(&t, 4, 4, &type), -1);
    CHECK_EQ(obbt_bthx_read(&t, 8, 5, &type), -1);
    CHECK_EQ(obbt_bthx_fill(out, sizeof out, 4, evt, 6, &w), 0);
    CHECK_EQ(w, 11);
    CHECK_EQ(rd32(out), 6);
    CHECK_EQ(out[4], 4);
    CHECK_MEM(out + 5, evt, 6);
    CHECK_EQ(obbt_bthx_fill(out, 10, 4, evt, 6, &w), -1);
}

TEST(event_and_acl_consistency)
{
    static const u8 evt[6] = {0x0e, 0x04, 0x01, 0x03, 0x0c, 0x00};
    static const u8 acl[6] = {0x40, 0x20, 0x02, 0x00, 1, 2};

    CHECK(obbt_evt_ok(evt, 6));
    CHECK(!obbt_evt_ok(evt, 5));
    CHECK(!obbt_evt_ok(evt, 1));
    CHECK(obbt_acl_ok(acl, 6));
    CHECK(!obbt_acl_ok(acl, 7));
    CHECK(!obbt_acl_ok(acl, 3));
}

TEST(router_follows_connections)
{
    struct obbt_router r;
    /* LE Connection Complete: 3e 13 01 status handle(2) ... */
    u8 le[21] = {0x3e, 0x13, 0x01, 0x00, 0x41, 0x00};
    u8 le_enh[33] = {0x3e, 0x1f, 0x0a, 0x00, 0x42, 0x00};
    u8 cc[13] = {0x03, 0x0b, 0x00, 0x43, 0x00};
    u8 dc[6] = {0x05, 0x04, 0x00, 0x41, 0x00, 0x13};
    u8 le_fail[21] = {0x3e, 0x13, 0x01, 0x3e, 0x44, 0x00};
    u8 a41[4] = {0x41, 0x20, 0, 0}, a42[4] = {0x42, 0x20, 0, 0}, a43[4] = {0x43, 0x20, 0, 0}, a44[4] = {0x44, 0x20, 0, 0};

    memset(&r, 0, sizeof r);
    CHECK_EQ(obbt_router_acl(&r, a41, 4), OBBT_ACL_TX);
    obbt_router_event(&r, le, sizeof le);
    obbt_router_event(&r, le_enh, sizeof le_enh);
    obbt_router_event(&r, cc, sizeof cc);
    obbt_router_event(&r, le_fail, sizeof le_fail);
    CHECK_EQ(obbt_router_acl(&r, a41, 4), OBBT_LE_TX);
    CHECK_EQ(obbt_router_acl(&r, a42, 4), OBBT_LE_TX);
    CHECK_EQ(obbt_router_acl(&r, a43, 4), OBBT_ACL_TX);
    CHECK_EQ(obbt_router_acl(&r, a44, 4), OBBT_ACL_TX);
    obbt_router_event(&r, dc, sizeof dc);
    CHECK_EQ(obbt_router_acl(&r, a41, 4), OBBT_ACL_TX);
    obbt_router_event(&r, le, 5); /* short: ignored */
    CHECK_EQ(obbt_router_acl(&r, a41, 4), OBBT_ACL_TX);
}

TEST(reset_follow_up_and_notable_events)
{
    static const u8 reset[] = {0x03, 0x0c, 0x00}, mode[] = {0x77, 0xff, 0x01, 0x00};
    static const u8 mode_cc[] = {0x0e, 0x04, 0x01, 0x77, 0xff, 0x00};
    static const u8 disallowed[] = {0x0f, 0x04, 0x0c, 0x01, 0x05, 0x04}; /* bt11: the module's answer to HCI_Create_Connection */
    static const u8 pending[] = {0x0f, 0x04, 0x00, 0x01, 0x05, 0x04};
    u8 key[25] = {0x18, 0x17, 1, 2, 3, 4, 5, 6};
    u8 ltk[15] = {0x3e, 0x0d, 0x05, 0x41, 0x00};
    u8 adv[12] = {0x3e, 0x0a, 0x02};
    u8 st = 0xaa;
    u32 show = 0;

    CHECK_EQ(obbt_cmd_opcode(reset, sizeof reset), OBBT_OP_RESET);
    CHECK_EQ(obbt_cmd_opcode(mode, sizeof mode), OBBT_OP_CONN_MODE);
    CHECK_EQ(obbt_cmd_opcode(reset, 2), 0);
    CHECK_EQ(obbt_cmd_done(mode_cc, sizeof mode_cc, OBBT_OP_CONN_MODE, &st), 1);
    CHECK_EQ(st, 0);
    CHECK_EQ(obbt_evt_notable(disallowed, sizeof disallowed, &show), 1);
    CHECK_EQ(show, sizeof disallowed);
    CHECK_EQ(obbt_evt_notable(pending, sizeof pending, &show), 0);
    CHECK_EQ(obbt_evt_notable(mode_cc, sizeof mode_cc, &show), 0);
    CHECK_EQ(obbt_evt_notable(key, sizeof key, &show), 1); /* never the key bytes */
    CHECK_EQ(show, 8);
    CHECK_EQ(obbt_evt_notable(ltk, sizeof ltk, &show), 1);
    CHECK_EQ(show, 5);
    CHECK_EQ(obbt_evt_notable(adv, sizeof adv, &show), 0);
    CHECK_EQ(obbt_evt_notable(key, 5, &show), 0); /* inconsistent length */
}
