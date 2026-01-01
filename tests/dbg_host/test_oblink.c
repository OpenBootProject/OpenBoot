// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* oblink_core.c against PROTOCOL.md: framing, the receiver rules, HELLO, monitor bridge, push with resume. */
#include <string.h>
#include "dbg_test.h"
#include "dbg/oblink_core.h"

static struct oblink o;
static u8 rx[OBL_FRAME_MAX], txq[1 << 17];
static char monbuf[8192];
static u8 mem[1 << 20];
#define MEM_BASE 0x80000000ull
static bool have_window = true;
static int mon_calls, mon_polls, poll_until;
static bool other_busy;
static const char *mon_text = "hello\n";
static int mon_rc_final = OBL_M_OK;

static int m_exec(void *c, const char *line, char *out, u32 max, u32 *len, u64 now)
{
    (void)c; (void)now;
    mon_calls++;
    if (!strcmp(line, "pend")) {
        poll_until = 3;
        return OBL_M_PENDING;
    }
    if (!strcmp(line, "bad"))
        return OBL_M_ERR;
    u32 n = strlen(mon_text);
    if (n > max - *len)
        n = max - *len;
    memcpy(out + *len, mon_text, n);
    *len += n;
    return OBL_M_OK;
}
static int m_poll(void *c, char *out, u32 max, u32 *len, u64 now)
{
    (void)c; (void)now; (void)max;
    mon_polls++;
    if (poll_until && --poll_until == 0) {
        memcpy(out + *len, "late\n", 5);
        *len += 5;
        return mon_rc_final;
    }
    return poll_until ? OBL_M_PENDING : OBL_M_OK;
}
static bool m_busy(void *c) { (void)c; return other_busy; }
static bool m_win(void *c, u64 *b, u64 *s) { (void)c; *b = have_window ? MEM_BASE : 0; *s = have_window ? sizeof mem : 0; return have_window; }
static void m_wr(void *c, u64 a, const void *p, u32 n) { (void)c; memcpy(mem + (a - MEM_BASE), p, n); }
static u32 m_crc(void *c, u64 a, u64 n) { (void)c; return obl_crc32(0, mem + (a - MEM_BASE), (u32)n); }

static void setup(void)
{
    struct oblink_ops ops = {NULL, m_exec, m_poll, m_busy, m_win, m_wr, m_crc};

    oblink_init(&o, &ops, "build-xyz", rx, txq, sizeof txq, monbuf, sizeof monbuf);
    have_window = true; mon_calls = mon_polls = poll_until = 0; other_busy = false; mon_text = "hello\n"; mon_rc_final = OBL_M_OK;
    memset(mem, 0, sizeof mem);
}

static void p16(u8 *p, u32 v) { p[0] = v; p[1] = v >> 8; }
static void p32(u8 *p, u32 v) { p16(p, v); p16(p + 2, v >> 16); }
static void p64(u8 *p, u64 v) { p32(p, v); p32(p + 4, v >> 32); }
static u32 g16(const u8 *p) { return p[0] | p[1] << 8; }
static u32 g32(const u8 *p) { return g16(p) | g16(p + 2) << 16; }
static u64 g64(const u8 *p) { return g32(p) | (u64)g32(p + 4) << 32; }

static void send(u8 type, const void *pl, u32 n, u64 now)
{
    static u8 f[OBL_FRAME_MAX];
    u32 len = obl_encode(f, type, pl, n);

    oblink_feed(&o, f, len, now);
}

/* what the device queued: frames parsed back, text collected */
struct got { u8 type; u32 len; u8 pl[OBL_MAX_PAYLOAD]; };
static struct got frames[64];
static int nframes;
static char text[4096];
static u32 ntext;

static void drain(void)
{
    static u8 all[1 << 17];
    u32 n = 0, i = 0;
    const u8 *p;
    u32 k;

    nframes = 0; ntext = 0;
    while ((k = oblink_tx_peek(&o, &p))) {
        memcpy(all + n, p, k);
        n += k;
        oblink_tx_drop(&o, k);
    }
    while (i < n) {
        if (i + 8 <= n && all[i] == 0xff && all[i + 1] == 0xfe && all[i + 2] == 'O' && all[i + 3] == 'B') {
            u32 len = g16(all + i + 6);

            CHECK(i + 12 + len <= n);
            CHECK_EQ(g32(all + i + 8 + len), obl_crc32(0, all + i + 4, 4 + len));
            frames[nframes].type = all[i + 5];
            frames[nframes].len = len;
            memcpy(frames[nframes].pl, all + i + 8, len);
            nframes++;
            i += 12 + len;
        } else {
            if (ntext < sizeof text - 1)
                text[ntext++] = all[i];
            i++;
        }
    }
    text[ntext] = 0;
}

TEST(crc32_check_value) {
    CHECK_EQ(obl_crc32(0, "123456789", 9), 0xCBF43926u);
}

TEST(hello_reply_echoes_nonce_and_describes_the_device) {
    u8 h[12] = {1, 0, 0, 0}, nonce[8] = {1, 2, 3, 4, 5, 6, 7, 8};

    setup();
    memcpy(h + 4, nonce, 8);
    send(OBL_HELLO, h, sizeof h, 10);
    drain();
    CHECK_EQ(nframes, 1);
    CHECK_EQ(frames[0].type, OBL_HELLO_REPLY);
    CHECK_EQ(frames[0].pl[0], 1);
    CHECK_EQ(frames[0].pl[1], OBL_ST_HOLD);
    CHECK_EQ(g16(frames[0].pl + 2), OBL_CAP_MON | OBL_CAP_PUSH | OBL_CAP_REPLAY);
    CHECK_EQ(g32(frames[0].pl + 4), OBL_MAX_CHUNK);
    CHECK(g32(frames[0].pl + 8) >= OBL_MAX_CHUNK);
    CHECK_MEM(frames[0].pl + 12, nonce, 8);
    CHECK_MEM(frames[0].pl + 20, "build-xyz", 9);
    CHECK(o.replay);
    send(OBL_HELLO, h, sizeof h, 11); /* every HELLO is answered */
    drain();
    CHECK_EQ(nframes, 1);
}

TEST(receiver_splits_any_way_and_keeps_text_apart) {
    u8 f[64], pl[4] = {9, 8, 7, 6};
    u32 n;

    setup();
    n = obl_encode(f, OBL_PING, pl, 4);
    for (u32 i = 0; i < n; i++)
        oblink_feed(&o, f + i, 1, 100 + i);
    drain();
    CHECK_EQ(nframes, 1);
    CHECK_EQ(frames[0].type, OBL_PONG);
    CHECK_MEM(frames[0].pl, pl, 4);
    oblink_feed(&o, (const u8 *)"some text", 9, 200); /* text outside frames is ignored */
    drain();
    CHECK_EQ(nframes, 0);
}

TEST(bad_crc_costs_one_frame_and_a_frame_inside_is_found) {
    u8 f[64], g[64], pl[4] = {1, 2, 3, 4}, both[128];
    u32 n = obl_encode(f, OBL_PING, pl, 4), m;

    setup();
    f[10] ^= 0x40; /* corrupt the payload */
    m = obl_encode(g, OBL_PING, pl, 4);
    memcpy(both, f, n);
    memcpy(both + n, g, m);
    oblink_feed(&o, both, n + m, 10);
    drain();
    CHECK_EQ(nframes, 1);
    CHECK_EQ(o.n_bad_crc, 1);
    /* a real frame that starts inside the claimed length of a bad one */
    setup();
    u8 big[300], inner[64];
    u32 il = obl_encode(inner, OBL_PING, pl, 4);
    memcpy(big, f, 8); /* a header that claims 4 bytes (it is f's) */
    big[6] = 100; big[7] = 0; /* claims 100 payload bytes */
    memcpy(big + 8, inner, il);
    oblink_feed(&o, big, 8 + il, 10);
    oblink_feed(&o, (const u8 *)"\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0", 130, 11);
    drain();
    CHECK_EQ(nframes, 1);
}

TEST(bad_version_and_oversize_are_dropped) {
    u8 f[64], pl[4] = {0}, g[64];
    u32 n = obl_encode(f, OBL_PING, pl, 4), m = obl_encode(g, OBL_PING, pl, 4), k = 0;
    u8 both[128];

    setup();
    f[4] = 2;
    memcpy(both, f, n); k = n;
    memcpy(both + k, g, m); k += m;
    oblink_feed(&o, both, k, 5);
    drain();
    CHECK_EQ(nframes, 1);
    CHECK_EQ(o.n_bad_ver, 1);
}

TEST(partial_frame_is_abandoned_after_500ms) {
    u8 f[64], pl[4] = {0};
    u32 n = obl_encode(f, OBL_PING, pl, 4);

    setup();
    oblink_feed(&o, f, 6, 1000);
    oblink_tick(&o, 1499);
    CHECK_EQ(o.n_partial, 0);
    oblink_tick(&o, 1500);
    CHECK_EQ(o.n_partial, 1);
    CHECK_EQ(o.rx_fill, 0); /* the magic is dropped, the two bytes after it are text */
    oblink_feed(&o, f + 0, n, 1600); /* a whole frame now parses */
    drain();
    CHECK_EQ(nframes, 1);
}

TEST(console_text_is_sanitised_and_never_splits_a_frame) {
    char c[8] = {'a', (char)0xff, 0x01, '\t', '\n', 0x7f, 'z', 0};
    u8 pl[4] = {0};

    setup();
    CHECK_EQ(oblink_console(&o, c, 7), 7);
    send(OBL_PING, pl, 4, 1);
    oblink_console(&o, "x", 1);
    drain();
    CHECK_EQ(nframes, 1);
    CHECK_STR(text, "a??\t\n?zx");
}

static u16 mid = 7;
static void req(const char *line)
{
    u8 b[600];

    p16(b, mid);
    p16(b + 2, 0);
    memcpy(b + 4, line, strlen(line));
    send(OBL_MON_REQ, b, 4 + strlen(line), 1);
}

TEST(monitor_command_text_and_end) {
    setup();
    req("info");
    oblink_tick(&o, 2);
    drain();
    CHECK_EQ(nframes, 2);
    CHECK_EQ(frames[0].type, OBL_MON_OUT);
    CHECK_EQ(g16(frames[0].pl), 7);
    CHECK_EQ(frames[0].len, 2 + 6);
    CHECK_MEM(frames[0].pl + 2, "hello\n", 6);
    CHECK_EQ(frames[1].type, OBL_MON_END);
    CHECK_EQ(frames[1].pl[2], OBL_MON_OK);
    mid = 8;
    req("bad");
    oblink_tick(&o, 3);
    drain();
    CHECK_EQ(frames[nframes - 1].type, OBL_MON_END);
    CHECK_EQ(frames[nframes - 1].pl[2], OBL_MON_E01);
}

TEST(monitor_pending_command_is_polled_and_a_second_one_is_busy) {
    setup();
    mid = 1;
    req("pend");
    oblink_tick(&o, 2);
    drain();
    CHECK_EQ(nframes, 0);
    mid = 2;
    req("info");
    drain();
    CHECK_EQ(nframes, 1);
    CHECK_EQ(frames[0].type, OBL_MON_END);
    CHECK_EQ(g16(frames[0].pl), 2);
    CHECK_EQ(frames[0].pl[2], OBL_MON_BUSY);
    for (int t = 3; t < 8; t++)
        oblink_tick(&o, t);
    drain();
    CHECK_EQ(nframes, 2);
    CHECK_EQ(frames[0].type, OBL_MON_OUT);
    CHECK_MEM(frames[0].pl + 2, "late\n", 5);
    CHECK_EQ(frames[1].type, OBL_MON_END);
    CHECK_EQ(frames[1].pl[2], OBL_MON_OK);
}

TEST(monitor_busy_when_another_transport_owns_it_and_long_text_is_chunked) {
    setup();
    other_busy = true;
    mid = 3;
    req("info");
    drain();
    CHECK_EQ(frames[0].pl[2], OBL_MON_BUSY);
    CHECK_EQ(mon_calls, 0);
    other_busy = false;
    static char big[6000];
    memset(big, 'q', sizeof big - 1);
    big[sizeof big - 1] = 0;
    mon_text = big;
    mid = 4;
    req("info");
    oblink_tick(&o, 5);
    drain();
    CHECK_EQ(nframes, 3);
    CHECK_EQ(frames[0].len, 2 + OBL_MON_CHUNK);
    CHECK_EQ(frames[1].len, 2 + 5999 - OBL_MON_CHUNK);
    CHECK_EQ(frames[2].type, OBL_MON_END);
}

TEST(monitor_idle_ticks_still_poll_for_delayed_actions) {
    setup();
    oblink_tick(&o, 1);
    oblink_tick(&o, 2);
    CHECK_EQ(mon_polls, 2);
}

static u8 img[100000];
static void begin(u16 id, u64 addr, u64 total, u32 chunk, u32 crc)
{
    u8 b[28];

    p16(b, id); p16(b + 2, 0); p64(b + 4, addr); p64(b + 12, total); p32(b + 20, chunk); p32(b + 24, crc);
    send(OBL_PUSH_BEGIN, b, sizeof b, 1);
}
static void data(u16 id, u64 off, u32 n)
{
    static u8 b[10 + 8192];

    p16(b, id); p64(b + 2, off);
    memcpy(b + 10, img + off, n);
    send(OBL_PUSH_DATA, b, 10 + n, 1);
}
static void end(u16 id, u64 total, u32 crc)
{
    u8 b[14];

    p16(b, id); p64(b + 2, total); p32(b + 10, crc);
    send(OBL_PUSH_END, b, sizeof b, 1);
}
static void fill_img(void)
{
    for (u32 i = 0; i < sizeof img; i++)
        img[i] = i * 7 + (i >> 8);
}

TEST(push_whole_image_with_window_pick_and_crc) {
    u32 crc;

    setup(); fill_img();
    crc = obl_crc32(0, img, sizeof img);
    begin(1, 0, sizeof img, 8192, crc);
    drain();
    CHECK_EQ(frames[0].type, OBL_PUSH_ACK);
    CHECK_EQ(frames[0].pl[2], OBL_PS_OK);
    CHECK_EQ(g64(frames[0].pl + 3), 0);
    CHECK_EQ(g64(frames[0].pl + 11), MEM_BASE); /* the device picked the window */
    u32 acks = 0;
    for (u64 off = 0; off < sizeof img; off += 8192) {
        u32 n = sizeof img - off < 8192 ? sizeof img - off : 8192;

        data(1, off, n);
    }
    drain();
    for (int i = 0; i < nframes; i++)
        acks += frames[i].type == OBL_PUSH_ACK;
    CHECK(acks >= 3 && acks <= 8);
    CHECK_EQ(frames[nframes - 1].type, OBL_PUSH_ACK);
    CHECK_EQ(g64(frames[nframes - 1].pl + 3), sizeof img); /* last byte acks */
    end(1, sizeof img, crc);
    drain();
    CHECK_EQ(frames[0].type, OBL_PUSH_DONE);
    CHECK_EQ(frames[0].pl[2], OBL_PS_OK);
    CHECK_EQ(g32(frames[0].pl + 3), crc);
    CHECK_MEM(mem, img, sizeof img);
}

TEST(push_out_of_order_is_not_stored_and_resume_keeps_the_prefix) {
    u32 crc;

    setup(); fill_img();
    crc = obl_crc32(0, img, sizeof img);
    begin(1, 0, sizeof img, 8192, crc);
    data(1, 0, 8192);
    data(1, 16384, 8192); /* 8192..16383 lost */
    drain();
    CHECK_EQ(frames[nframes - 1].type, OBL_PUSH_ACK);
    CHECK_EQ(frames[nframes - 1].pl[2], OBL_PS_ORDER);
    CHECK_EQ(g64(frames[nframes - 1].pl + 3), 8192);
    CHECK_EQ(mem[16384], 0); /* not stored */
    /* the cable was replugged: a new session, the same key, resumes where the device is */
    oblink_session_reset(&o);
    begin(2, 0, sizeof img, 8192, crc);
    drain();
    CHECK_EQ(frames[0].pl[2], OBL_PS_OK);
    CHECK_EQ(g64(frames[0].pl + 3), 8192);
    /* a different key starts over */
    begin(3, 0, sizeof img, 8192, crc ^ 1);
    drain();
    CHECK_EQ(g64(frames[0].pl + 3), 0);
}

TEST(push_end_incomplete_and_crc_mismatch) {
    u32 crc;

    setup(); fill_img();
    crc = obl_crc32(0, img, 20000);
    begin(1, 0, 20000, 8192, crc);
    data(1, 0, 8192);
    end(1, 20000, crc);
    drain();
    CHECK_EQ(frames[nframes - 1].type, OBL_PUSH_DONE);
    CHECK_EQ(frames[nframes - 1].pl[2], OBL_PS_ORDER);
    CHECK_EQ(g64(frames[nframes - 1].pl + 7), 8192);
    data(1, 8192, 8192);
    data(1, 16384, 3616);
    drain();
    mem[100] ^= 1; /* memory is not what was sent */
    end(1, 20000, crc);
    drain();
    CHECK_EQ(frames[0].type, OBL_PUSH_DONE);
    CHECK_EQ(frames[0].pl[2], OBL_PS_CRC);
    begin(2, 0, 20000, 8192, crc); /* the prefix was dropped */
    drain();
    CHECK_EQ(g64(frames[0].pl + 3), 0);
}

TEST(push_begin_refusals) {
    setup(); fill_img();
    have_window = false;
    begin(1, 0, 1000, 512, 0);
    drain();
    CHECK_EQ(frames[0].pl[2], OBL_PS_NO_WINDOW);
    have_window = true;
    begin(1, 0, sizeof mem + 1, 512, 0); /* too big */
    drain();
    CHECK_EQ(frames[0].pl[2], OBL_PS_NO_WINDOW);
    begin(1, MEM_BASE - 4096, 1000, 512, 0); /* outside */
    drain();
    CHECK_EQ(frames[0].pl[2], OBL_PS_NO_WINDOW);
    begin(1, 0, 0, 512, 0);
    drain();
    CHECK_EQ(frames[0].pl[2], OBL_PS_BAD_ARGS);
    data(9, 0, 10); /* data without begin */
    drain();
    CHECK_EQ(frames[0].pl[2], OBL_PS_BAD_ARGS);
}

TEST(device_hello_and_unknown_types) {
    u8 pl[4] = {0};

    setup();
    oblink_send_hello(&o);
    send(0x55, pl, 4, 1); /* unknown: ignored */
    drain();
    CHECK_EQ(nframes, 1);
    CHECK_EQ(frames[0].type, OBL_HELLO);
}

/* a flood of PINGs of 4 KiB and 8 KiB cut into the pieces macOS delivers (about 340 bytes, but also 1..64 and odd sizes, so the cuts fall in the magic, the header, the payload and the CRC): every frame is dispatched, every PONG is queued whole, the stream never desyncs */
static u32 rnd_state;
static u32 rnd(void) { rnd_state = rnd_state * 1664525u + 1013904223u; return rnd_state >> 8; }

TEST(ping_flood_in_random_pieces_loses_nothing) {
    static u8 fr[OBL_FRAME_MAX], pl[8192];
    static const u32 sizes[] = {100, 1000, 4000, 8192};

    for (u32 seed = 1; seed <= 6; seed++) {
        u32 sent = 0, want = 0;

        setup();
        rnd_state = seed;
        for (u32 i = 0; i < 400; i++) {
            u32 plen = sizes[(i / 2 + seed) % 4], flen, off = 0;

            for (u32 k = 0; k < plen; k++)
                pl[k] = rnd();
            if (plen > 40) { /* the magic inside a payload must not confuse the parser */
                memcpy(pl + 17, "\xff\xfeOB", 4);
                memcpy(pl + plen - 5, "\xff\xfeO", 3);
            }
            flen = obl_encode(fr, OBL_PING, pl, plen);
            while (off < flen) {
                u32 k, mode = rnd() % 4;

                k = mode == 0 ? 1 + rnd() % 64 : mode == 1 ? 300 + rnd() % 90 : mode == 2 ? 340 : 1 + rnd() % 2000;
                if (k > flen - off)
                    k = flen - off;
                oblink_feed(&o, fr + off, k, 1000 + i);
                off += k;
                if (rnd() % 8 == 0) /* the IN side drains now and then, not after every piece */
                    oblink_tx_drop(&o, 3840);
            }
            sent++;
            want += flen; /* a PONG is the same size as its PING */
            oblink_tx_drop(&o, o.txhead - o.txtail);
        }
        CHECK_EQ(o.n_frames, sent);
        CHECK_EQ(o.n_bad_crc, 0);
        CHECK_EQ(o.n_partial, 0);
        CHECK_EQ(o.txhead, want); /* every PONG whole, none refused */
    }
}

/* the tick's clock is taken at the start of the loop pass, a piece fed later in that pass is stamped later: that is "not stale", not a huge age */
TEST(a_piece_stamped_after_the_tick_clock_is_not_abandoned) {
    static u8 fr[64];
    u32 n = obl_encode(fr, OBL_PING, "0123456789", 10);

    setup();
    oblink_feed(&o, fr, n - 3, 5001); /* all but the CRC's tail, stamped 1 ms after the tick's now */
    oblink_tick(&o, 5000);
    CHECK_EQ(o.n_partial, 0);
    oblink_feed(&o, fr + n - 3, 3, 5002);
    CHECK_EQ(o.n_frames, 1);
    oblink_feed(&o, fr, n - 3, 6000); /* a real stall is still abandoned */
    oblink_tick(&o, 6000 + OBL_PARTIAL_MS);
    CHECK_EQ(o.n_partial, 1);
}
