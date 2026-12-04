// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The monitor binding of `pmp-m5b` (dbg_mon.c under PMP_M5B, not RELEASE): the group is built with -DPMP_M5B and
 * includes test_mon.c for its fixture, so the real command runs over fake_mem.c. The main-core half is the real
 * src/soc/t6050/pmp_m5b_main.c linked into the group; its ASC/RTKit/DART/IOVA calls are the stubs below (they record the
 * calls and never touch memory), so the test drives the exact production split: the debug core validates, stores
 * and posts DBG_CMD_PMP_M5B_START, the test then runs pmp_m5b_main_run as the main core would and answers the
 * mailbox. rtkit_boot_bounded is the sole RUN and its result is a compile-time choice (the pmp_m5b_mon_fail group
 * builds this file with -DPMP_M5B_MON_FAIL for the HELLO/EPMAP-timeout partial path). The fake PMP SRAM image
 * carries the KC boot of the M5A-validated layout: head prefix a5 00 00 14, patch span at 0x79670/0x311 with the
 * 58 tags of pmp_m5b_m5a_tags and the KC per-boot GKTS/ECAP payloads; the whole-image CRC is whatever the body
 * bytes give and must not gate (the KC observation changed it with only those two tags). */
#include "test_mon.c"

#include "dbg/dbg_guard.h"
#include "dbg/dbg_pmp_m5b.h"
#include "pmp_m5a_span.h"
#include "asc.h"
#include "dart.h"
#include "iova.h"
#include "soc/t6050/pmp_m5b_main.h"
#include "rtkit.h"

static u8 mb_sram[0x100000];
static u32 mb_cpu_control, mb_dart_tcr, mb_dart_ttbr, mb_dart_protect, mb_dart_streams;
static u32 mb_ptd_status[4], mb_ptd_dvfs[4];

static u64 run_calls, stop_calls, adopt_calls;
static u64 rtkit_inits;
static u64 iovad_inits;
static u64 boot_timeout_us;
static const char *adopt_path;
static int adopt_instance = -1, adopt_device = -1;
static char rtkit_name[8];
static int rtkit_sram_mode = -1;

static u64 mb_fake_dart[4], mb_fake_iovad[4], mb_fake_asc[4], mb_fake_rtk[4];

asc_dev_t *asc_init(const char *path)
{
    (void)path;
    return (asc_dev_t *)mb_fake_asc;
}

void asc_free(asc_dev_t *asc)
{
    (void)asc;
}

void asc_cpu_stop(asc_dev_t *asc)
{
    (void)asc;
    stop_calls++;
}

dart_dev_t *dart_adopt_adt(const char *path, int instance, int device)
{
    adopt_calls++;
    adopt_path = path;
    adopt_instance = instance;
    adopt_device = device;
    return (dart_dev_t *)mb_fake_dart;
}

u64 dart_vm_base(dart_dev_t *dart)
{
    (void)dart;
    return 0x100000000ULL;
}

iova_domain_t *iovad_init(u64 base, u64 limit)
{
    if (base != 0x100000000ULL + 0x10000000ULL || limit != 0x100000000ULL + 0x20000000ULL)
        return NULL;
    iovad_inits++;
    return (iova_domain_t *)mb_fake_iovad;
}

rtkit_dev_t *rtkit_init(const char *name, asc_dev_t *asc, dart_dev_t *dart, iova_domain_t *dart_iovad, sart_dev_t *sart,
                        bool sram)
{
    (void)asc;
    (void)sart;
    if (!dart || !dart_iovad)
        return NULL;
    rtkit_inits++;
    snprintf(rtkit_name, sizeof rtkit_name, "%s", name);
    rtkit_sram_mode = sram;
    return (rtkit_dev_t *)mb_fake_rtk;
}

bool rtkit_boot_bounded(rtkit_dev_t *rtk, u64 timeout_us)
{
    (void)rtk;
    run_calls++;
    boot_timeout_us = timeout_us;
    mb_cpu_control = 0x10; /* asc_cpu_start inside the boot: the sole RUN */
#ifdef PMP_M5B_MON_FAIL
    return false;          /* HELLO/EPMAP never completes */
#else
    return true;
#endif
}

/* the main-core IO seams of pmp_m5b_main_run over the fake */
static u32 fake_rd32(void *ctx, u64 pa)
{
    u64 v = 0;

    (void)ctx;
    if (dbg_mmio_read(pa, 4, &v))
        return 0;
    return (u32)v;
}

static void fake_wait(void *ctx, u32 ms)
{
    (void)ctx;
    fake_now += (u64)ms * MS;
}

/* serves one posted DBG_CMD_PMP_M5B_START the way dbg_main.c's dispatcher does: the real main-core runner, then
 * the answer */
static const char *serve_main_core(void)
{
    static char reply[sizeof ((struct dbg_mbox *)0)->rsp_text];

    CHECK_EQ(mbox.req_cmd, DBG_CMD_PMP_M5B_START);
    pmp_m5b_main_run(reply, sizeof reply, fake_rd32, fake_wait, NULL);
    answer_mbox(0, reply);
    return collect(drain());
}

#define MB_SPAN_PA (DBG_PMP_M5A_SRAM_PA + DBG_PMP_M5B_SPAN_OFF)
#define MB_DIDB_OFF pmp_m5a_payload_off(PMP_M5A_DIDB_IDX) /* tag 9 payload */
#define MB_DIVD_OFF pmp_m5a_payload_off(PMP_M5A_DIVD_IDX) /* tag 1 payload */

static void plant_image(void)
{
    static bool done;
    u8 span[DBG_PMP_M5B_SPAN_SIZE];

    if (!done) {
        done = true;
        fake_mem_map(DBG_PMP_M5A_SRAM_PA, mb_sram, sizeof mb_sram);
        fake_mem_map(0x284e00044ULL, &mb_cpu_control, 4);
        fake_mem_map(0x2841a1000ULL, &mb_dart_tcr, 4);
        fake_mem_map(0x2841a1400ULL, &mb_dart_ttbr, 4);
        fake_mem_map(0x2841a0200ULL, &mb_dart_protect, 4);
        fake_mem_map(0x2841a0c00ULL, &mb_dart_streams, 4);
        fake_mem_map(0x284240010ULL, mb_ptd_status, sizeof mb_ptd_status);
        fake_mem_map(0x284240080ULL, mb_ptd_dvfs, sizeof mb_ptd_dvfs);
    }
    for (u32 i = 0; i < sizeof mb_sram; i++)
        mb_sram[i] = (u8)(i * 7 + 3);
    mb_sram[0] = 0xa5;
    mb_sram[1] = 0x00;
    mb_sram[2] = 0x00;
    mb_sram[3] = 0x14;
    /* the span words: the M5A-validated off/size, LE */
    mb_sram[0x22c] = 0x70;
    mb_sram[0x22d] = 0x96;
    mb_sram[0x22e] = 0x07;
    mb_sram[0x22f] = 0;
    mb_sram[0x230] = 0x11;
    mb_sram[0x231] = 0x03;
    mb_sram[0x232] = 0;
    mb_sram[0x233] = 0;
    /* the patch span exactly as the pmp-m5a-ro2 KC capture showed it (capture 1): every payload except GKTS/ECAP
     * is pinned by the structural gate; the M5A-observed currents (DIDB=0, DIVD=0) give the two stores */
    pmp_m5a_span_plant_capture(span, 1);
    memcpy(mb_sram + DBG_PMP_M5B_SPAN_OFF, span, sizeof span);
    mb_cpu_control = 0;
    mb_dart_tcr = 1;
    mb_dart_ttbr = 0x10bffadd;
    mb_dart_protect = 0xe7;
    mb_dart_streams = 3;
    mb_ptd_status[0] = 0x55667788; /* the 64-bit value prints high word first: 0x1122334455667788 */
    mb_ptd_status[1] = 0x11223344;
    mb_ptd_status[2] = 0x00000001; /* meta 0x0000000200000001 */
    mb_ptd_status[3] = 0x00000002;
    mb_ptd_dvfs[0] = 0x44332211; /* 0x8877665544332211 */
    mb_ptd_dvfs[1] = 0x88776655;
    mb_ptd_dvfs[2] = 0x00000003; /* 0x0000000400000003 */
    mb_ptd_dvfs[3] = 0x00000004;
}

/* a pre-existing SError refuses before the latch is taken; the fake flag is a plain bool, cleared after */
TEST(pmp_m5b_mon_serror_refusal)
{
    static char text[1024];
    struct dbg_mon_out o = {text, 0, sizeof text};
    u64 w0 = fake_mem_writes;

    start();
    plant_image();
    fake_mem_set_serror(true);
    CHECK_EQ(mon_exec(&mon, "pmp-m5b", &o, fake_now), MON_OK);
    text[o.len] = 0;
    CHECK_STR(text, "pmp-m5b: serror pending, refused\n");
    CHECK_EQ(fake_mem_writes, w0);
    fake_mem_set_serror(false);
}

/* a layout that is not the M5A-validated one refuses before anything is written or started */
TEST(pmp_m5b_mon_layout_refusal)
{
    static char text[4096];
    struct dbg_mon_out o = {text, 0, sizeof text};
    u64 w0 = fake_mem_writes;

    start();
    plant_image();
    mb_sram[0x230] = 0x10; /* the span size word no longer says 0x311 */
    CHECK_EQ(mon_exec(&mon, "pmp-m5b", &o, fake_now), MON_OK);
    text[o.len] = 0;
    CHECK(strstr(text, "pmp-m5b: refuse layout: span size changed\n") != NULL);
    CHECK(strstr(text, "pmp-m5b: patch") == NULL);
    /* the refusal is diagnosable: the observed layout is printed next to the expected constants; the CRC is a
     * diagnostic on the observed line only, never a requirement on the expect line */
    CHECK(strstr(text, "pmp-m5b: layout observed span off=0x00079670 size=0x00000310 crc=0x") != NULL);
    CHECK(strstr(text, "(diagnostic) head=a5000014\npmp-m5b: layout expect span off=0x00079670 size=0x00000311 "
                      "head=a5000014\n") != NULL);
    mb_sram[0x230] = 0x11; /* restore */
    mb_sram[0] = 0xa4;     /* the head prefix no longer matches */
    o.len = 0;
    CHECK_EQ(mon_exec(&mon, "pmp-m5b", &o, fake_now), MON_OK);
    text[o.len] = 0;
    CHECK(strstr(text, "pmp-m5b: refuse layout: image head changed\n") != NULL);
    CHECK_EQ(fake_mem_writes, w0);
    CHECK_EQ(run_calls, 0);
    CHECK_EQ(adopt_calls, 0);
    mb_sram[0] = 0xa5;
}

/* the span structure is pinned: one moved payload value refuses, named by its tag index, before any write */
TEST(pmp_m5b_mon_span_refusal)
{
    static char text[4096];
    struct dbg_mon_out o = {text, 0, sizeof text};
    u64 w0 = fake_mem_writes;
    u32 body = DBG_PMP_M5B_SPAN_OFF + pmp_m5a_payload_off(20);

    start();
    plant_image();
    mb_sram[body] ^= 1; /* a pinned payload value (DWWB) moved */
    CHECK_EQ(mon_exec(&mon, "pmp-m5b", &o, fake_now), MON_OK);
    text[o.len] = 0;
    CHECK(strstr(text, "pmp-m5b: refuse span: tag layout mismatch (tag 20)\n") != NULL);
    CHECK(strstr(text, "pmp-m5b: observed tag[20] off=0x0f4 key=DWWB (44575742) size=4 payload=0x01000000\n") != NULL);
    CHECK(strstr(text, "pmp-m5b: expect   tag[20] key=DWWB (44575742) size=4 payload=0x00000000\n") != NULL);
    CHECK(strstr(text, "pmp-m5b: patch") == NULL);
    CHECK_EQ(fake_mem_writes, w0);
    CHECK_EQ(run_calls, 0);
    CHECK_EQ(adopt_calls, 0);
    mb_sram[body] ^= 1;
}

/* a dart-pmp0 word away from the M5A-observed values refuses before the latch, the stores or the RUN */
TEST(pmp_m5b_mon_dart_refusal)
{
    static char text[4096];
    struct dbg_mon_out o = {text, 0, sizeof text};
    u64 w0 = fake_mem_writes;

    start();
    plant_image();
    mb_dart_streams = 2; /* stream 0 not enabled */
    CHECK_EQ(mon_exec(&mon, "pmp-m5b", &o, fake_now), MON_OK);
    text[o.len] = 0;
    CHECK(strstr(text, "pmp-m5b: refuse dart") != NULL);
    CHECK(strstr(text, "protect=0x000000e7") != NULL);
    CHECK(strstr(text, "pmp-m5b: patch readback") == NULL); /* the plan is printed, no store follows */
    CHECK_EQ(fake_mem_writes, w0);
    CHECK_EQ(run_calls, 0);
    CHECK_EQ(adopt_calls, 0);
    mb_dart_streams = 3;
    mb_dart_protect = 0xe6; /* the protect register moved */
    o.len = 0;
    CHECK_EQ(mon_exec(&mon, "pmp-m5b", &o, fake_now), MON_OK);
    text[o.len] = 0;
    CHECK(strstr(text, "pmp-m5b: refuse dart") != NULL);
    CHECK(strstr(text, "protect=0x000000e6") != NULL);
    CHECK_EQ(fake_mem_writes, w0);
    CHECK_EQ(run_calls, 0);
    mb_dart_protect = 0xe7;
}

/* the one committed attempt: the debug core prints the plan and posts DBG_CMD_PMP_M5B_START, at most the two
 * stores land, and the main-core reply carries the adoption, the sole RUN and the witnesses */
TEST(pmp_m5b_mon_full_attempt)
{
    static u8 before[0x311];
    const char *got;
    u64 w0 = fake_mem_writes;
    u32 ndiff = 0;

    start();
    fake_now_step = 1000; /* 1000 ticks per ms: the witness wait ends */
    plant_image();
    /* the KC evidence: a body byte outside the span moves the whole-image CRC and changes nothing else; the
     * structural gate (span words, head prefix, the 58-tag table with only GKTS/ECAP per-boot) must accept */
    mb_sram[0x3000] ^= 1;
    memcpy(before, mb_sram + DBG_PMP_M5B_SPAN_OFF, sizeof before);
    qrcmd_send("pmp-m5b"); /* MON_PENDING: the plan text is flushed with the final reply */
    CHECK_EQ(mbox.req_cmd, DBG_CMD_PMP_M5B_START);
    /* exactly the two changed low bytes (0x00 -> 0x0c, 0x00 -> 0x01) differ; nothing else was written */
    for (u32 i = 0; i < sizeof before; i++)
        ndiff += mb_sram[DBG_PMP_M5B_SPAN_OFF + i] != before[i];
    CHECK_EQ(ndiff, 2);
    CHECK_EQ(memcmp(mb_sram + DBG_PMP_M5B_SPAN_OFF + MB_DIDB_OFF, "\x0c\x00\x00\x00", 4), 0);
    CHECK_EQ(memcmp(mb_sram + DBG_PMP_M5B_SPAN_OFF + MB_DIVD_OFF, "\x01\x00\x00\x00", 4), 0);
    CHECK(fake_mem_writes - w0 <= 2); /* at most two guarded stores, nothing else */

    got = serve_main_core();
    CHECK(strstr(got, "pmp-m5b: patch DIDB ") != NULL);
    CHECK(strstr(got, "pmp-m5b: patch DIVD ") != NULL);
    CHECK(strstr(got, "pmp-m5b: 58 tags, 2 stores\n") != NULL);
    CHECK(strstr(got, "pmp-m5b: patch readback DIDB=0x0000000c DIVD=0x00000001\n") != NULL);
    CHECK_EQ(adopt_calls, 1);
    CHECK(adopt_path && strcmp(adopt_path, "/arm-io/dart-pmp0") == 0);
    CHECK_EQ(adopt_instance, 0);
    CHECK_EQ(adopt_device, 0);
    CHECK_EQ(rtkit_inits, 1);
    CHECK_EQ(rtkit_sram_mode, 0); /* DART mode, not SRAM */
    CHECK_EQ(boot_timeout_us, 10000000); /* the 10 s bound */
#ifdef PMP_M5B_MON_FAIL
    CHECK(strstr(got, "pmp-m5b: rtkit boot incomplete") != NULL);
    CHECK(strstr(got, "no retry") != NULL);
#else
    CHECK(strstr(got, "pmp-m5b: rtkit boot ok") != NULL);
#endif
    CHECK_EQ(run_calls, 1);
    CHECK_EQ(stop_calls, 0); /* no asc_cpu_stop, ever */
    CHECK(strstr(got, "pmp-m5b: dart adopted /arm-io/dart-pmp0 sid 0\n") != NULL);
    CHECK(strstr(got, "pmp-m5b: run cpu_control=0x00000010\n") != NULL);
    CHECK(strstr(got, "pmp-m5b: ptd t0 pmp_status=0x1122334455667788 meta=0x0000000200000001 "
                     "dvfs_state=0x8877665544332211 meta=0x0000000400000003\n") != NULL);
    CHECK(strstr(got, "pmp-m5b: ptd t1 ") != NULL);
    CHECK(last_is("OK"));
}

/* the second invocation performs no bootargs write and no RUN, whatever happened the first time */
TEST(pmp_m5b_mon_second_attempt)
{
    const char *got;

    start();
    plant_image();
    qrcmd_send("pmp-m5b");
    got = collect(drain());
    CHECK(strstr(got, "pmp-m5b: already attempted, nothing done") != NULL);
    CHECK_EQ(mbox.req_cmd, 0); /* nothing was posted */
    CHECK_EQ(run_calls, 1);    /* the first attempt's RUN is still the only one */
}

TEST(pmp_m5b_mon_bad_arg)
{
    static char text[1024];
    struct dbg_mon_out o = {text, 0, sizeof text};
    u64 w0 = fake_mem_writes, r0 = run_calls;

    start();
    plant_image();
    CHECK_EQ(mon_exec(&mon, "pmp-m5b x", &o, fake_now), MON_ERR);
    text[o.len] = 0;
    CHECK_STR(text, "bad arguments (monitor help)\n");
    CHECK_EQ(run_calls, r0);
    CHECK_EQ(fake_mem_writes, w0);
}
