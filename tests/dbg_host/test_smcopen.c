// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* smc.c smc_session_open (SMC_INIT_PROBE; plan task BS-4, design.md section 21.3-21.6): the cpuperf SMC session glue against a
 * fake ADT, fake mailbox registers at their physical addresses and stub peek/claim of the trackpad AFE path.
 * Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2 (ACPI CPPC with EL2-backed registers), later a
 * native Windows driver.
 *
 * Built twice: group smcopen (-DSMC_INIT_PROBE, the H1/H2 images) and group smcopen_own (also -DSMC_SESSION_OWN, the own
 * recipe; never an image, U-B25). Rules under test: the ADT checks (mailbox base, iop-smc-nub region) come first and refuse
 * with nothing claimed or touched; peek, then claim only when the session will use the SMC, and no register access before the
 * claim; the register io touches only the six mailbox words at 0x28c608000 + 0x110/0x114/0x830/0x838 (read) and 0x800/0x808
 * (write); one attempt per boot; a bounded step loop; nothing of the base smc_init path (no RTKit, no ASC device). utils.h is
 * replaced by the stubs below because it reaches for CNTPCT_EL0 and inline asm. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dbg_test.h"

#define UTILS_H
u64 get_ticks(void);
u64 ticks_to_usecs(u64 ticks);
void udelay(u32 d);
u32 read32(u64 addr);
u64 read64(u64 addr);
void write64(u64 addr, u64 data);
void fake_wmb(void);
void fake_rmb(void);
#define dma_wmb() fake_wmb()
#define dma_rmb() fake_rmb()

#include "../../openboot/src/smc.c"

/* ---- event log: peek, claim, every register access, barriers, base-path calls ---- */
enum ev_kind { EV_PEEK = 1, EV_CLAIM, EV_RD32, EV_RD64, EV_WR64, EV_WMB, EV_RMB, EV_BASE };
struct ev {
    u8 kind;
    u64 addr, val;
};
#define EV_MAX 4096
static struct ev evs[EV_MAX];
static u32 nev;
static void ev(u8 kind, u64 addr, u64 val)
{
    if (nev < EV_MAX)
        evs[nev] = (struct ev){kind, addr, val};
    nev++;
}
static u32 count(u8 kind)
{
    u32 n = 0;
    for (u32 i = 0; i < nev && i < EV_MAX; i++)
        n += evs[i].kind == kind;
    return n;
}
static u32 mmio_count(void)
{
    return count(EV_RD32) + count(EV_RD64) + count(EV_WR64);
}
static int first_of(u8 kind)
{
    for (u32 i = 0; i < nev && i < EV_MAX; i++)
        if (evs[i].kind == kind)
            return (int)i;
    return -1;
}
static int first_mmio(void)
{
    for (u32 i = 0; i < nev && i < EV_MAX; i++)
        if (evs[i].kind == EV_RD32 || evs[i].kind == EV_RD64 || evs[i].kind == EV_WR64)
            return (int)i;
    return -1;
}

/* ---- clock: 1 tick = 1 us; udelay advances it unless frozen ---- */
static u64 clk;
static bool clk_frozen;
static u32 udelay_calls;
u64 get_ticks(void)
{
    return clk;
}
u64 ticks_to_usecs(u64 ticks)
{
    return ticks;
}
void udelay(u32 d)
{
    udelay_calls++;
    if (!clk_frozen)
        clk += d;
}
void fake_wmb(void)
{
    ev(EV_WMB, 0, 0);
}
void fake_rmb(void)
{
    ev(EV_RMB, 0, 0);
}

/* ---- mailbox registers at their PA (0x28c608000 + offset) ---- */
#define MB 0x28c608000ULL
#define CTRL_FULL (1u << 16)
#define CTRL_EMPTY (1u << 17)
struct msg {
    u8 ep;
    u64 m;
};
static struct msg i2a[64];
static u32 i2a_head, i2a_n;
static struct msg sent[64];
static u32 nsent;
static u64 send0;
static bool a2i_full, auto_reply, win_reply;
static u64 win_reply_val;
static u32 bad_access;

static void i2a_push(u8 ep, u64 m)
{
    i2a[(i2a_head + i2a_n) % 64] = (struct msg){ep, m};
    i2a_n++;
}
u32 read32(u64 addr)
{
    ev(EV_RD32, addr, 0);
    if (addr == MB + 0x110)
        return a2i_full ? CTRL_FULL : 0;
    if (addr == MB + 0x114)
        return i2a_n ? 0 : CTRL_EMPTY;
    bad_access++;
    return 0;
}
u64 read64(u64 addr)
{
    ev(EV_RD64, addr, 0);
    if (addr == MB + 0x830)
        return i2a_n ? i2a[i2a_head].m : 0;
    if (addr == MB + 0x838) {
        u64 e = i2a_n ? (0x100000000ULL | i2a[i2a_head].ep) : 0;
        if (i2a_n) {
            i2a_head = (i2a_head + 1) % 64;
            i2a_n--;
        }
        return e;
    }
    bad_access++;
    return 0;
}
void write64(u64 addr, u64 data)
{
    ev(EV_WR64, addr, data);
    if (addr == MB + 0x800) {
        send0 = data;
        return;
    }
    if (addr == MB + 0x808) {
        if (nsent < 64)
            sent[nsent] = (struct msg){(u8)data, send0};
        nsent++;
        /* READ_KEY on 0x20: answer result 0, size 4, value 0x1e000000 with the request's ID */
        if (auto_reply && (u8)data == 0x20 && (send0 & 0xff) == 0x10)
            i2a_push(0x20, (0x1e000000ULL << 32) | (4ULL << 16) | (send0 & 0xf000));
        /* INITIALIZE on 0x20: the window PA */
        if (win_reply && (u8)data == 0x20 && (send0 & 0xff) == 0x17)
            i2a_push(0x20, win_reply_val);
        return;
    }
    bad_access++;
}

/* ---- base smc_init path stubs (asc.c, rtkit.c): the glue must call none of them ---- */
static u8 token;
asc_dev_t *asc_init(const char *path)
{
    (void)path;
    ev(EV_BASE, 1, 0);
    return (asc_dev_t *)&token;
}
void asc_free(asc_dev_t *asc)
{
    (void)asc;
    ev(EV_BASE, 2, 0);
}
rtkit_dev_t *rtkit_init(const char *name, asc_dev_t *asc, dart_dev_t *dart, iova_domain_t *iovad, sart_dev_t *sart, bool sram)
{
    (void)name; (void)asc; (void)dart; (void)iovad; (void)sart; (void)sram;
    ev(EV_BASE, 3, 0);
    return (rtkit_dev_t *)&token;
}
void rtkit_free(rtkit_dev_t *rtk)
{
    (void)rtk;
    ev(EV_BASE, 4, 0);
}
bool rtkit_boot(rtkit_dev_t *rtk)
{
    (void)rtk;
    ev(EV_BASE, 5, 0);
    return false;
}
bool rtkit_start_ep(rtkit_dev_t *rtk, u8 ep)
{
    (void)rtk; (void)ep;
    ev(EV_BASE, 6, 0);
    return false;
}
bool rtkit_quiesce(rtkit_dev_t *rtk)
{
    (void)rtk;
    ev(EV_BASE, 7, 0);
    return false;
}
int rtkit_recv(rtkit_dev_t *rtk, struct rtkit_message *msg)
{
    (void)rtk; (void)msg;
    ev(EV_BASE, 8, 0);
    return -1;
}
bool rtkit_send(rtkit_dev_t *rtk, const struct rtkit_message *msg)
{
    (void)rtk; (void)msg;
    ev(EV_BASE, 9, 0);
    return false;
}

/* ---- trackpad AFE path (ui_mtp_probe.c) stubs ---- */
static struct smc_afe_snap afe;
static bool claim_ok, claimed;
static u32 peek_calls, claim_calls;
bool ui_mtp_smc_peek(struct smc_afe_snap *out)
{
    peek_calls++;
    ev(EV_PEEK, 0, 0);
    if (!out)
        return false;
    *out = afe;
    return true;
}
bool ui_mtp_smc_claim(void)
{
    claim_calls++;
    ev(EV_CLAIM, 0, 0);
    if (!claim_ok || claimed)
        return false;
    claimed = true;
    return true;
}

/* ---- ADT: /arm-io/smc reg[0] (already translated, as adt_get_reg returns it) and /arm-io/smc/iop-smc-nub ---- */
void *adt;
static u8 adt_token;
static bool smc_node, nub_node;
static u64 smc_reg0;
static u8 rbase[16], rsize[16];
static u32 rbase_len, rsize_len;
#define OFF_SMC 10
#define OFF_NUB 20

int adt_path_offset_trace(const void *a, const char *path, int *offsets)
{
    (void)a;
    if (strcmp(path, "/arm-io/smc") || !smc_node)
        return -1;
    if (offsets) {
        offsets[0] = 5;
        offsets[1] = OFF_SMC;
        offsets[2] = 0;
    }
    return OFF_SMC;
}
int adt_get_reg(const void *a, int *path, const char *prop, int idx, u64 *addr, u64 *size)
{
    (void)a;
    if (!path || path[1] != OFF_SMC || strcmp(prop, "reg") || idx != 0)
        return -1;
    if (addr)
        *addr = smc_reg0;
    if (size)
        *size = 0x88000;
    return 0;
}
int adt_path_offset(const void *a, const char *path)
{
    (void)a;
    if (!strcmp(path, "/arm-io/smc"))
        return smc_node ? OFF_SMC : -1;
    if (!strcmp(path, "/arm-io/smc/iop-smc-nub"))
        return nub_node ? OFF_NUB : -1;
    return -1;
}
const void *adt_getprop(const void *a, int node, const char *name, u32 *lenp)
{
    (void)a;
    if (node != OFF_NUB || !nub_node)
        return NULL;
    if (!strcmp(name, "region-base") && rbase_len) {
        *lenp = rbase_len;
        return rbase;
    }
    if (!strcmp(name, "region-size") && rsize_len) {
        *lenp = rsize_len;
        return rsize;
    }
    return NULL;
}

static void le64(u8 *p, u64 v)
{
    for (int i = 0; i < 8; i++)
        p[i] = (u8)(v >> (8 * i));
}

#define WIN 0x28de8c000ULL

/* the M5 as the ADT text shows it (ADT 6073, 6087, 6090): reg[0] 0x28c600000 after /arm-io ranges, region 0x28de00000/0x140000 */
static void reset(u8 afe_state)
{
    memset(evs, 0, sizeof evs);
    nev = 0;
    clk = 1000000;
    clk_frozen = false;
    udelay_calls = 0;
    i2a_head = i2a_n = 0;
    nsent = 0;
    send0 = 0;
    a2i_full = auto_reply = win_reply = false;
    win_reply_val = WIN;
    bad_access = 0;
    afe = (struct smc_afe_snap){.state = afe_state, .next_id = 3, .win = afe_state == SMC_AFE_DONE ? WIN : 0};
    claim_ok = true;
    claimed = false;
    peek_calls = claim_calls = 0;
    adt = &adt_token;
    smc_node = nub_node = true;
    smc_reg0 = 0x28c600000ULL;
    le64(rbase, 0x28de00000ULL);
    le64(rsize, 0x140000ULL);
    rbase_len = rsize_len = 8;
    /* the glue's once-per-boot statics (smc.c is part of this file) */
    g_opened = false;
    memset(&g_mx, 0, sizeof g_mx);
    memset(&g_ss, 0, sizeof g_ss);
    g_mbox_refused = 0;
}

/* a refusal: NULL, the why, nothing claimed, no register access, no base-path call, no other_ep */
static void check_refused(const struct smc_xport *x, const struct smc_sess_result *r, u8 why)
{
    CHECK(x == NULL);
    CHECK_EQ(r->why, why);
    CHECK_EQ(claim_calls, 0);
    CHECK_EQ(mmio_count(), 0);
    CHECK_EQ(count(EV_BASE), 0);
    CHECK(smc_session_other_ep() == NULL);
}

TEST(open_adopts_afe_session_sends_nothing)
{
    struct smc_sess_result r;
    reset(SMC_AFE_DONE);
    CHECK(smc_session_other_ep() == NULL); /* before any open */
    const struct smc_xport *x = smc_session_open(&r);
    CHECK(x != NULL);
    CHECK(x == &g_mx.x);
    CHECK_EQ(r.src, SMC_SESS_SRC_AFE);
    CHECK_EQ(r.why, SMC_SESS_OK);
    CHECK_EQ(r.first_id, 3);
    CHECK_EQ(r.win, WIN);
    CHECK_EQ(r.dropped, 0);
    CHECK_EQ(peek_calls, 1);
    CHECK_EQ(claim_calls, 1);
    CHECK(first_of(EV_PEEK) < first_of(EV_CLAIM));
    CHECK_EQ(mmio_count(), 0); /* adoption sends nothing and reads nothing */
    CHECK_EQ(count(EV_BASE), 0);
    CHECK_EQ(udelay_calls, 0);
    CHECK(smc_session_other_ep() == &g_mx.other_ep);
}

TEST(open_adopted_id_wraps)
{
    struct smc_sess_result r;
    reset(SMC_AFE_DONE);
    afe.next_id = 0x13;
    CHECK(smc_session_open(&r) != NULL);
    CHECK_EQ(r.first_id, 3);
}

TEST(open_once_per_boot)
{
    struct smc_sess_result r;
    reset(SMC_AFE_DONE);
    const struct smc_xport *x = smc_session_open(&r);
    CHECK(x != NULL);
    u32 n = nev;
    /* a live session is handed out again (menu `cpuperf start`, then the launch's cpuperf_boot) */
    memset(&r, 0xa5, sizeof r);
    CHECK(smc_session_open(&r) == x);
    CHECK_EQ(r.why, SMC_SESS_OK);
    CHECK_EQ(r.src, SMC_SESS_SRC_AFE);
    CHECK_EQ(r.win, WIN);
    CHECK_EQ(nev, n); /* no peek, no claim, no register access */
    CHECK(smc_session_other_ep() == &g_mx.other_ep); /* the first session stays */
    /* a failed first attempt is not retried either */
    reset(SMC_AFE_FAIL);
    CHECK(smc_session_open(&r) == NULL);
    CHECK_EQ(r.why, SMC_SESS_AFE_FAIL);
    afe.state = SMC_AFE_DONE;
    afe.win = WIN;
    CHECK(smc_session_open(&r) == NULL);
    CHECK_EQ(r.why, SMC_SESS_TAKEN);
    CHECK_EQ(peek_calls, 1);
    CHECK_EQ(claim_calls, 0);
}

TEST(open_null_result_is_allowed)
{
    reset(SMC_AFE_DONE);
    const struct smc_xport *x = smc_session_open(NULL);
    CHECK(x != NULL);
    CHECK(smc_session_open(NULL) == x);
}

TEST(open_mbox_base_from_adt)
{
    struct smc_sess_result r;
    reset(SMC_AFE_DONE);
    smc_node = false;
    check_refused(smc_session_open(&r), &r, SMC_SESS_MBOX);
    CHECK_EQ(peek_calls, 0);
    reset(SMC_AFE_DONE);
    smc_reg0 = 0x8c600000ULL; /* untranslated: + 0x8000 is not the mailbox */
    check_refused(smc_session_open(&r), &r, SMC_SESS_MBOX);
    reset(SMC_AFE_DONE);
    smc_reg0 = 0x28c604000ULL;
    check_refused(smc_session_open(&r), &r, SMC_SESS_MBOX);
    reset(SMC_AFE_DONE);
    adt = NULL;
    check_refused(smc_session_open(&r), &r, SMC_SESS_MBOX);
}

TEST(open_region_from_adt)
{
    struct smc_sess_result r;
    reset(SMC_AFE_DONE);
    nub_node = false;
    check_refused(smc_session_open(&r), &r, SMC_SESS_REGION);
    reset(SMC_AFE_DONE);
    rbase_len = 0;
    check_refused(smc_session_open(&r), &r, SMC_SESS_REGION);
    reset(SMC_AFE_DONE);
    rsize_len = 0;
    check_refused(smc_session_open(&r), &r, SMC_SESS_REGION);
    reset(SMC_AFE_DONE);
    rbase_len = 4; /* a u32 property is not the 8-byte region-base */
    check_refused(smc_session_open(&r), &r, SMC_SESS_REGION);
    reset(SMC_AFE_DONE);
    rsize_len = 16;
    check_refused(smc_session_open(&r), &r, SMC_SESS_REGION);
    reset(SMC_AFE_DONE);
    le64(rbase, 0x28de04000ULL); /* readable but not the AFE constant */
    check_refused(smc_session_open(&r), &r, SMC_SESS_REGION);
    reset(SMC_AFE_DONE);
    le64(rsize, 0x100000ULL);
    check_refused(smc_session_open(&r), &r, SMC_SESS_REGION);
}

TEST(open_refuses_afe_states_without_touching)
{
    struct smc_sess_result r;
    reset(SMC_AFE_FAIL);
    check_refused(smc_session_open(&r), &r, SMC_SESS_AFE_FAIL);
    reset(SMC_AFE_BUSY);
    check_refused(smc_session_open(&r), &r, SMC_SESS_AFE_BUSY);
    reset(7);
    check_refused(smc_session_open(&r), &r, SMC_SESS_AFE_BUSY);
    CHECK_EQ(peek_calls, 1);
}

TEST(open_window_outside_region)
{
    struct smc_sess_result r;
    reset(SMC_AFE_DONE);
    afe.win = 0x28c050000ULL; /* the old /arm-io/smc reg[1] answer */
    check_refused(smc_session_open(&r), &r, SMC_SESS_WINDOW);
    CHECK_EQ(r.win, 0x28c050000ULL); /* printed on the fail line */
    reset(SMC_AFE_DONE);
    afe.win = 0x28de8bfc1ULL; /* crosses a 16 KiB page */
    check_refused(smc_session_open(&r), &r, SMC_SESS_WINDOW);
}

TEST(open_claim_refused_is_taken)
{
    struct smc_sess_result r;
    reset(SMC_AFE_DONE);
    claim_ok = false;
    const struct smc_xport *x = smc_session_open(&r);
    CHECK(x == NULL);
    CHECK_EQ(r.why, SMC_SESS_TAKEN);
    CHECK_EQ(claim_calls, 1);
    CHECK_EQ(mmio_count(), 0);
    CHECK(smc_session_other_ep() == NULL);
}

TEST(io_allowlist)
{
    reset(SMC_AFE_DONE);
    /* allowed: the six words, at 0x28c608000 + offset */
    (void)g_mbox_io.rd32(NULL, 0x110);
    (void)g_mbox_io.rd32(NULL, 0x114);
    (void)g_mbox_io.rd64(NULL, 0x830);
    (void)g_mbox_io.rd64(NULL, 0x838);
    g_mbox_io.wr64(NULL, 0x800, 1);
    g_mbox_io.wr64(NULL, 0x808, 0x20);
    CHECK_EQ(mmio_count(), 6);
    CHECK_EQ(evs[0].addr, MB + 0x110);
    CHECK_EQ(evs[1].addr, MB + 0x114);
    CHECK_EQ(evs[2].addr, MB + 0x830);
    CHECK_EQ(evs[3].addr, MB + 0x838);
    CHECK_EQ(evs[4].addr, MB + 0x800);
    CHECK_EQ(evs[5].addr, MB + 0x808);
    CHECK_EQ(g_mbox_refused, 0);
    CHECK_EQ(bad_access, 0);
    /* refused: every other offset, and an allowed offset through the wrong accessor; nothing is accessed */
    nev = 0;
    static const u32 bad32[] = {0x0, 0x44, 0x100, 0x800, 0x808, 0x830, 0x838, 0x8000, 0xffffffff};
    static const u32 bad64[] = {0x0, 0x44, 0x110, 0x114, 0x800, 0x808, 0x810, 0x8000};
    static const u32 badw[] = {0x0, 0x44, 0x110, 0x114, 0x830, 0x838, 0x810, 0x8000};
    for (u32 i = 0; i < sizeof bad32 / sizeof bad32[0]; i++)
        CHECK_EQ(g_mbox_io.rd32(NULL, bad32[i]), CTRL_FULL | CTRL_EMPTY); /* the transport reads it as dead */
    for (u32 i = 0; i < sizeof bad64 / sizeof bad64[0]; i++)
        CHECK_EQ(g_mbox_io.rd64(NULL, bad64[i]), CTRL_FULL | CTRL_EMPTY);
    for (u32 i = 0; i < sizeof badw / sizeof badw[0]; i++)
        g_mbox_io.wr64(NULL, badw[i], 0x17);
    CHECK_EQ(mmio_count(), 0);
    CHECK_EQ(g_mbox_refused, 9 + 8 + 8);
    /* barriers and clock */
    g_mbox_io.wmb(NULL);
    g_mbox_io.rmb(NULL);
    CHECK_EQ(count(EV_WMB), 1);
    CHECK_EQ(count(EV_RMB), 1);
    clk = 123456;
    CHECK_EQ(g_mbox_io.now_us(NULL), 123456);
}

TEST(engine_runs_over_the_adopted_session)
{
    struct smc_sess_result r;
    struct smc_engine e;
    u64 cmd = 0, reply = 0;
    reset(SMC_AFE_DONE);
    auto_reply = true;
    const struct smc_xport *x = smc_session_open(&r);
    CHECK(x != NULL);
    smc_eng_init(&e, x, 0, r.first_id);
    CHECK_EQ(smc_enc_read_key(smc_fourcc("mTPL"), 4, &cmd), 0);
    CHECK_EQ(smc_eng_run(&e, cmd, &reply), 0);
    CHECK_EQ(nsent, 1);
    CHECK_EQ(sent[0].ep, 0x20);
    CHECK_EQ(sent[0].m, cmd | (3ULL << 12)); /* the first ID after the AFE's */
    CHECK_EQ(reply >> 32, 0x1e000000ULL);
    int w = first_of(EV_WMB);
    CHECK(w >= 0);
    CHECK(evs[w + 1].kind == EV_WR64 && evs[w + 1].addr == MB + 0x800);
    CHECK_EQ(bad_access, 0);
    CHECK_EQ(count(EV_BASE), 0);
    /* another endpoint's message is counted on the page's counter and dropped */
    i2a_push(0x00, 0x1234);
    CHECK_EQ(smc_eng_run(&e, cmd, &reply), 0);
    CHECK_EQ(*smc_session_other_ep(), 1);
}

#ifndef SMC_SESSION_OWN
TEST(open_afe_off_without_own_refuses)
{
    struct smc_sess_result r;
    reset(SMC_AFE_OFF);
    check_refused(smc_session_open(&r), &r, SMC_SESS_AFE_OFF);
    CHECK_EQ(nsent, 0);
    CHECK_EQ(udelay_calls, 0);
}
#else
#define W_AP_PWR_ON 0x00b0000000000020ULL
#define W_START_EP20 0x0050002000000002ULL

TEST(own_recipe_through_the_glue)
{
    struct smc_sess_result r;
    reset(SMC_AFE_OFF);
    win_reply = true;
    const struct smc_xport *x = smc_session_open(&r);
    CHECK(x == &g_mx.x);
    CHECK_EQ(r.src, SMC_SESS_SRC_OWN);
    CHECK_EQ(r.why, SMC_SESS_OK);
    CHECK_EQ(r.first_id, 1);
    CHECK_EQ(r.win, WIN);
    CHECK_EQ(nsent, 3);
    CHECK_EQ(sent[0].ep, 0x00);
    CHECK_EQ(sent[0].m, W_AP_PWR_ON);
    CHECK_EQ(sent[1].ep, 0x00);
    CHECK_EQ(sent[1].m, W_START_EP20);
    CHECK_EQ(sent[2].ep, 0x20);
    CHECK_EQ(sent[2].m, 0x17); /* INITIALIZE, ID 0, formed from smc.c's SMC_INITIALIZE */
    CHECK(r.elapsed_us >= 80000);
    /* claimed before the first register access */
    CHECK(first_of(EV_PEEK) < first_of(EV_CLAIM));
    CHECK(first_of(EV_CLAIM) < first_mmio());
    CHECK_EQ(bad_access, 0);
    CHECK_EQ(count(EV_BASE), 0);
    CHECK(smc_session_other_ep() == &g_mx.other_ep);
}

TEST(own_recipe_timeout)
{
    struct smc_sess_result r;
    reset(SMC_AFE_OFF);
    CHECK(smc_session_open(&r) == NULL);
    CHECK_EQ(r.why, SMC_SESS_TIMEOUT);
    CHECK_EQ(nsent, 3); /* each word once, never again */
    CHECK(udelay_calls <= SMC_SESS_T_WINDOW_US / 100 + 1000);
    CHECK(r.elapsed_us > SMC_SESS_T_WINDOW_US);
    CHECK(smc_session_other_ep() == NULL);
}

TEST(own_recipe_frozen_clock_hits_the_loop_cap)
{
    struct smc_sess_result r;
    reset(SMC_AFE_OFF);
    clk_frozen = true; /* the step machine alone would never time out */
    CHECK(smc_session_open(&r) == NULL);
    CHECK_EQ(r.why, SMC_SESS_TIMEOUT);
    CHECK_EQ(udelay_calls, SMC_SESS_T_WINDOW_US / 100 + 1000);
    CHECK_EQ(nsent, 1); /* AP_PWR_STATE ON only: the 20 ms gap never passed */
}

TEST(own_recipe_claim_refused_posts_nothing)
{
    struct smc_sess_result r;
    reset(SMC_AFE_OFF);
    claim_ok = false;
    CHECK(smc_session_open(&r) == NULL);
    CHECK_EQ(r.why, SMC_SESS_TAKEN);
    CHECK_EQ(mmio_count(), 0);
    CHECK_EQ(udelay_calls, 0);
}

TEST(own_build_still_adopts)
{
    struct smc_sess_result r;
    reset(SMC_AFE_DONE);
    CHECK(smc_session_open(&r) != NULL);
    CHECK_EQ(r.src, SMC_SESS_SRC_AFE);
    CHECK_EQ(mmio_count(), 0);
}
#endif
