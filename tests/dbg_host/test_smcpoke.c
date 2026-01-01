// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* test_smcpoke.c: the read-only SMC diagnostic (openboot/src/smcpoke.c, CPUPERF_SMC_POKE=1): `cpuperf smc read <4cc>`. The key parser and the sequencer
 * over the real SMC engine and a scripted fake SMC. It must never send a write: the fake fails the test on any opcode but INFO (0x13) and READ (0x10),
 * and the engine still refuses the write opcode afterwards. No hardware. */
#include "dbg_test.h"
#include "fake_smc.h"
#include "smcpoke.h"
#include "smc_engine.h"
#include "smc_proto.h"
#include <string.h>

static u32 fcc(const char *s)
{
    return smc_fourcc(s);
}

TEST(key_parse_wants_exactly_four_printable_characters)
{
    u32 k = 0;

    CHECK(smcpoke_key_parse("SMB0", &k) && k == fcc("SMB0"));
    CHECK(smcpoke_key_parse("F0md", &k) && k == fcc("F0md"));
    CHECK(!smcpoke_key_parse("SMB", &k));
    CHECK(!smcpoke_key_parse("SMB00", &k));
    CHECK(!smcpoke_key_parse("SM B", &k));
    CHECK(!smcpoke_key_parse("", &k));
    CHECK(!smcpoke_key_parse(NULL, &k));
    CHECK_EQ(strcmp(smcpoke_err_str(SMCPOKE_E_LEN), "?") != 0, 1);
}

struct key {
    u32 key;
    u8 len, flags;
    char type[4];
    u8 val[128];
};
static struct fake_smc FS;
static struct smc_engine ENG;
static struct smcpoke P;
static struct key K[8];
static u32 NK;
static u8 SHM[128];
static u64 WIN = 0x28de00100ULL;
static u64 NOW;
static u32 NOPS, NINFO, NREAD;

static void get(u64 win, u8 *b, u32 n)
{
    CHECK_EQ(win, WIN);
    memcpy(b, SHM, n);
}

static struct key *find(u32 key)
{
    for (u32 i = 0; i < NK; i++)
        if (K[i].key == key)
            return &K[i];
    return NULL;
}

static void responder(struct fake_smc *f, u64 msg, void *ctx)
{
    (void)ctx;
    u64 id = (msg >> 12) & 0xf;
    u32 op = (u32)(msg & 0xff), key = (u32)(msg >> 32);
    struct key *k = find(key);

    NOPS++;
    CHECK(op == 0x13 || op == 0x10); /* nothing but GET_KEY_INFO and READ_KEY ever reaches the SMC */
    if (!k) {
        fake_smc_inject(f, f->now + 100, id << 12 | 0x84);
        return;
    }
    if (op == 0x13) {
        NINFO++;
        memset(SHM, 0, 8);
        SHM[0] = k->len;
        memcpy(SHM + 1, k->type, 4);
        SHM[5] = k->flags;
        fake_smc_inject(f, f->now + 100, id << 12);
        return;
    }
    NREAD++;
    u32 v = 0;
    if (k->len <= 4)
        memcpy(&v, k->val, k->len);
    else
        memcpy(SHM, k->val, k->len);
    fake_smc_inject(f, f->now + 100, id << 12 | (u64)k->len << 16 | (u64)v << 32);
}

static void addk(const char *name, u8 len, u8 flags, const char *type)
{
    memset(&K[NK], 0, sizeof K[NK]);
    K[NK].key = fcc(name);
    K[NK].len = len;
    K[NK].flags = flags;
    memcpy(K[NK].type, type, 4);
    NK++;
}

static void rig(void)
{
    memset(&FS, 0, sizeof FS);
    memset(K, 0, sizeof K);
    memset(SHM, 0, sizeof SHM);
    NK = NOPS = NINFO = NREAD = 0;
    NOW = 1;
    fake_smc_init(&FS, 0);
    fake_smc_set_time(&FS, 1000);
    FS.on_send = responder;
    smc_eng_init(&ENG, fake_smc_xport(&FS), 0, 1);
    smcpoke_init(&P, get);
    smcpoke_set_window(&P, WIN);
}

static void run_ms(u32 ms)
{
    for (u32 i = 0; i < ms; i++) {
        NOW++;
        fake_smc_set_time(&FS, NOW * 1000);
        smc_eng_pump(&ENG);
        smcpoke_poll(&P, &ENG, true);
    }
}

static bool wait_req(u32 seq)
{
    for (u32 i = 0; i < 200 && !smcpoke_done(&P, seq); i++)
        run_ms(1);
    return smcpoke_done(&P, seq);
}

TEST(read_returns_len_type_flags_and_value_and_sends_no_write)
{
    u32 seq = 0;

    rig();
    addk("F9Xx", 2, 0x54, "ui16");
    addk("SMB0", 32, 0xd4, "hex_");
    find(fcc("F9Xx"))->val[0] = 0x34;
    find(fcc("F9Xx"))->val[1] = 0x12;
    CHECK(smcpoke_post(&P, fcc("F9Xx"), &seq));
    CHECK(!smcpoke_post(&P, fcc("F9Xx"), &seq)); /* one at a time */
    CHECK(wait_req(seq));
    CHECK_EQ(P.res.status, SMCPOKE_OK);
    CHECK_EQ(P.res.len, 2);
    CHECK_EQ(P.res.flags, 0x54);
    CHECK_MEM(P.res.type, "ui16", 4);
    CHECK_EQ(P.res.n, 2);
    CHECK_EQ(P.res.data[0], 0x34);
    CHECK_EQ(P.res.data[1], 0x12);
    CHECK_EQ(NINFO, 1u);
    CHECK_EQ(NREAD, 1u);
    find(fcc("SMB0"))->val[31] = 0xa5; /* a 32-byte key comes through the window */
    CHECK(smcpoke_post(&P, fcc("SMB0"), &seq));
    CHECK(wait_req(seq));
    CHECK_EQ(P.res.n, 32);
    CHECK_EQ(P.res.data[31], 0xa5);
    CHECK_EQ(NOPS, 4u);
    u8 id = 0;
    u64 w = 0x11u | 4ull << 16 | (u64)fcc("F0Tg") << 32;
    CHECK_EQ(smc_eng_submit(&ENG, w, &id), SMC_ENG_EPERM); /* the diagnostic never opted the write opcode in */
}

TEST(a_missing_key_or_a_bad_length_is_an_error_not_a_hang)
{
    u32 seq = 0;

    rig();
    CHECK(smcpoke_post(&P, fcc("Nope"), &seq));
    CHECK(wait_req(seq));
    CHECK_EQ(P.res.status, SMCPOKE_E_ENGINE);
    CHECK_EQ(P.err, 1u);
    addk("Big0", 0, 0x54, "hex_"); /* length zero */
    CHECK(smcpoke_post(&P, fcc("Big0"), &seq));
    CHECK(wait_req(seq));
    CHECK_EQ(P.res.status, SMCPOKE_E_LEN);
    CHECK_EQ(NREAD, 0u);
    addk("Big1", 121, 0x54, "hex_"); /* above 120 bytes */
    CHECK(smcpoke_post(&P, fcc("Big1"), &seq));
    CHECK(wait_req(seq));
    CHECK_EQ(P.res.status, SMCPOKE_E_LEN);
}

TEST(no_engine_or_no_window_answers_the_request)
{
    u32 seq = 0;

    rig();
    smcpoke_set_window(&P, 0);
    CHECK(smcpoke_post(&P, fcc("F0md"), &seq));
    smcpoke_poll(&P, &ENG, true);
    CHECK(smcpoke_done(&P, seq));
    CHECK_EQ(P.res.status, SMCPOKE_E_ENGINE);
    CHECK_EQ(NOPS, 0u);
    smcpoke_set_window(&P, WIN);
    CHECK(smcpoke_post(&P, fcc("F0md"), &seq));
    for (u32 i = 0; i < 5; i++) /* the host is busy with its own key: nothing is sent */
        smcpoke_poll(&P, &ENG, false);
    CHECK_EQ(NOPS, 0u);
    CHECK(!smcpoke_done(&P, seq));
}
