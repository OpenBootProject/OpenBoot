// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The monitor binding of `pmp-m5c` (dbg_mon.c under PMP_M5C, not RELEASE): the group is built with -DPMP_M5C
 * -DPMP_M5B and includes test_mon.c for its fixture, so the real command runs over fake_mem.c. The main-core half
 * is the real src/soc/t6050/pmp_m5c.c linked into the group with a scripted fake firmware at the rtkit layer: the test serves
 * the posted DBG_CMD_PMP_M5C_START by building the pump IO seams over the fake (scripted EP-0x20 messages, captured
 * replies, DVA mappings, alloc) and running pmp_m5c_main_run exactly like dbg_main.c's dispatcher does. The fake PMP
 * SRAM image carries the KC boot of the M5A-validated layout with the six macOS-parity tags (all at their default
 * 0: six stores) and the KC per-boot GKTS/ECAP payloads; the whole-image CRC is not solved and must not gate. */
#include "test_mon.c"

#include "dbg/dbg_guard.h"
#include "dbg/dbg_pmp_m5c.h"
#include "pmp_m5a_span.h"
#include "asc.h"
#include "dart.h"
#include "iova.h"
#include "soc/t6050/pmp_m5c.h"
#include "rtkit.h"

static u8 mc_sram[0x100000];
static u32 mc_cpu_control, mc_dart_tcr, mc_dart_ttbr, mc_dart_protect, mc_dart_streams;
static u32 mc_ptd_status0[4], mc_ptd_status100[4], mc_ptd_dvfs[4];

static u64 run_calls, stop_calls, start_ep_calls, boot_timeout_us;
static const char *adopt_path;
static int adopt_instance = -1, adopt_device = -1;
static u64 mb_fake_dart[4], mb_fake_iovad[4], mb_fake_asc[4], mb_fake_rtk[4];

/* the scripted firmware at the rtkit boundary */
static u64 fw_script[32];
static u32 fw_nscript, fw_at;
static bool fw_timeout_once; /* the pump's idle window sees a timeout before the ping ack */
static u64 fw_sent[32];
static u32 fw_nsent;
static u64 fw_value_buf_dva;
static u32 fw_meta_step; /* added to the meta words on the second sample */
/* the fake firmware's DMA buffers, outside the CRC'd SRAM image */
static u8 fw_reg_buf[16], fw_value_buf[64], fw_name_buf[0x50], fw_alloc_buf[0x100];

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
    (void)base;
    (void)limit;
    return (iova_domain_t *)mb_fake_iovad;
}

rtkit_dev_t *rtkit_init(const char *name, asc_dev_t *asc, dart_dev_t *dart, iova_domain_t *dart_iovad, sart_dev_t *sart,
                        bool sram)
{
    (void)name;
    (void)asc;
    (void)dart;
    (void)dart_iovad;
    (void)sart;
    (void)sram;
    return (rtkit_dev_t *)mb_fake_rtk;
}

bool rtkit_boot_bounded(rtkit_dev_t *rtk, u64 timeout_us)
{
    (void)rtk;
    run_calls++;
    boot_timeout_us = timeout_us;
    mc_cpu_control = 0x10; /* asc_cpu_start inside the boot: the sole RUN */
    return true;
}

bool rtkit_start_ep(rtkit_dev_t *rtk, u8 ep)
{
    (void)rtk;
    if (ep == 0x20)
        start_ep_calls++;
    return true;
}

/* the pump IO seams over the fake firmware */
static int fw_recv(void *ctx, u64 *msg, u32 timeout_ms)
{
    (void)ctx;
    (void)timeout_ms;
    if (fw_at < fw_nscript) {
        /* the ping ack is not pump traffic: it exists only once the ping went out, so the pump's quiet polls
         * (several in a row end the serving phase) all time out first */
        if (fw_script[fw_at] == PMP_M5C_MSG_PING_ACK) {
            bool pinged = false;

            for (u32 i = 0; i < fw_nsent && i < 32; i++)
                pinged |= (fw_sent[i] >> 48) == 0x20;
            fw_timeout_once = true;
            if (!pinged)
                return 0;
        }
        *msg = fw_script[fw_at++];
        return 1;
    }
    return 0; /* the ping wait times out only in tests that do not script an ack */
}

static int fw_send(void *ctx, u64 msg)
{
    (void)ctx;
    if (fw_nsent < 32)
        fw_sent[fw_nsent] = msg;
    fw_nsent++;
    return 0;
}

static u64 fw_dva_to_pa(void *ctx, u64 dva)
{
    (void)ctx;
    if (dva == 0x3000)
        return (u64)fw_reg_buf; /* the 16-byte registry buffer */
    if (dva == 0x4000)
        return (u64)fw_value_buf; /* the value buffer */
    if (dva == 0x5000)
        return (u64)fw_name_buf; /* the 0x50 advertise name buffer */
    return ~0ULL;
}

static int fw_read(void *ctx, u64 pa, void *dst, u32 len)
{
    (void)ctx;
    memcpy(dst, (void *)pa, len);
    return 0;
}

static int fw_write(void *ctx, u64 pa, const void *src, u32 len)
{
    (void)ctx;
    memcpy((void *)pa, src, len);
    return 0;
}

static u64 fw_alloc(void *ctx, u32 size, u64 *dva)
{
    (void)ctx;
    (void)size;
    *dva = 0x6000;
    return (u64)fw_alloc_buf;
}

static bool fw_prop(void *ctx, const char *name, u32 nlen, const void **data, u32 *size)
{
    (void)ctx;
    (void)name;
    (void)nlen;
    (void)data;
    (void)size;
    return false; /* the M5C1 empty fixture */
}

static u64 fw_now(void *ctx)
{
    (void)ctx;
    return 0;
}

static u32 fw_rd32(void *ctx, u64 pa)
{
    u32 *w;
    u64 step = fw_meta_step;

    (void)ctx;
    if (pa >= 0x284240010ULL && pa < 0x284240010ULL + 16) {
        w = mc_ptd_status0;
        pa -= 0x284240010ULL;
    } else if (pa >= 0x284240100ULL && pa < 0x284240100ULL + 16) {
        w = mc_ptd_status100;
        pa -= 0x284240100ULL;
    } else if (pa >= 0x284240080ULL && pa < 0x284240080ULL + 16) {
        w = mc_ptd_dvfs;
        pa -= 0x284240080ULL;
    } else {
        return 0;
    }
    return w[pa / 4] + (pa >= 8 ? (u32)step : 0); /* the meta words step on the second sample */
}

static void fw_wait(void *ctx, u32 ms)
{
    (void)ctx;
    (void)ms;
    fw_meta_step = 1; /* the second PTD sample sees advancing meta */
}

#define MC_SPAN_PA (DBG_PMP_M5A_SRAM_PA + DBG_PMP_M5B_SPAN_OFF)
#define MC_DIDB_OFF pmp_m5a_payload_off(PMP_M5A_DIDB_IDX)
#define MC_DIVD_OFF pmp_m5a_payload_off(PMP_M5A_DIVD_IDX)
#define MC__CMP_OFF pmp_m5a_payload_off(PMP_M5A__CMP_IDX)
#define MC_VCMP_OFF pmp_m5a_payload_off(PMP_M5A_VCMP_IDX)
#define MC_BCMP_OFF pmp_m5a_payload_off(PMP_M5A_BCMP_IDX)
#define MC_MCMP_OFF pmp_m5a_payload_off(PMP_M5A_MCMP_IDX)

static void plant_image(void)
{
    static bool done;
    u8 span[DBG_PMP_M5B_SPAN_SIZE];

    if (!done) {
        done = true;
        fake_mem_map(DBG_PMP_M5A_SRAM_PA, mc_sram, sizeof mc_sram);
        fake_mem_map(0x284e00044ULL, &mc_cpu_control, 4);
        fake_mem_map(0x2841a1000ULL, &mc_dart_tcr, 4);
        fake_mem_map(0x2841a1400ULL, &mc_dart_ttbr, 4);
        fake_mem_map(0x2841a0200ULL, &mc_dart_protect, 4);
        fake_mem_map(0x2841a0c00ULL, &mc_dart_streams, 4);
        fake_mem_map(0x284240010ULL, mc_ptd_status0, sizeof mc_ptd_status0);
        fake_mem_map(0x284240100ULL, mc_ptd_status100, sizeof mc_ptd_status100);
        fake_mem_map(0x284240080ULL, mc_ptd_dvfs, sizeof mc_ptd_dvfs);
    }
    for (u32 i = 0; i < sizeof mc_sram; i++)
        mc_sram[i] = (u8)(i * 7 + 3);
    mc_sram[0] = 0xa5;
    mc_sram[1] = 0x00;
    mc_sram[2] = 0x00;
    mc_sram[3] = 0x14;
    mc_sram[0x22c] = 0x70;
    mc_sram[0x22d] = 0x96;
    mc_sram[0x22e] = 0x07;
    mc_sram[0x22f] = 0;
    mc_sram[0x230] = 0x11;
    mc_sram[0x231] = 0x03;
    mc_sram[0x232] = 0;
    mc_sram[0x233] = 0;
    /* the planted M5A span exactly as the pmp-m5a-ro2 KC capture showed it (capture 1); the six targets stay at
     * their default 0 (six stores) */
    pmp_m5a_span_plant_capture(span, 1);
    memcpy(mc_sram + DBG_PMP_M5B_SPAN_OFF, span, sizeof span);
    mc_cpu_control = 0;
    mc_dart_tcr = 1;
    mc_dart_ttbr = 0x10bffadd;
    mc_dart_protect = 0xe7;
    mc_dart_streams = 3;
    mc_ptd_status0[0] = 0x55667788;
    mc_ptd_status0[1] = 0x11223344;
    mc_ptd_status0[2] = 0;
    mc_ptd_status0[3] = 0;
    mc_ptd_status100[0] = 0;
    mc_ptd_status100[1] = 0;
    mc_ptd_status100[2] = 0;
    mc_ptd_status100[3] = 0;
    mc_ptd_dvfs[0] = 0x44332211;
    mc_ptd_dvfs[1] = 0x88776655;
    mc_ptd_dvfs[2] = 0;
    mc_ptd_dvfs[3] = 0;
}

/* serves one posted DBG_CMD_PMP_M5C_START the way dbg_main.c's dispatcher does: the real main-core run over the
 * fake firmware, then the answer */
static const char *serve_main_core(void)
{
    static char reply[sizeof ((struct dbg_mbox *)0)->rsp_text];
    struct pmp_m5c_io io = {.recv = fw_recv,   .send = fw_send,   .dva_to_pa = fw_dva_to_pa,
                            .read = fw_read,   .write = fw_write, .alloc = fw_alloc,
                            .prop = fw_prop,   .now_ms = fw_now,  .ctx = NULL};

    CHECK_EQ(mbox.req_cmd, DBG_CMD_PMP_M5C_START);
    pmp_m5c_main_run(reply, sizeof reply, &io, fw_rd32, fw_wait, NULL);
    answer_mbox(0, reply);
    return collect(drain());
}

/* a pre-existing SError refuses before the latch is taken; the fake flag is a plain bool, cleared after */
TEST(pmp_m5c_mon_serror_refusal)
{
    static char text[1024];
    struct dbg_mon_out o = {text, 0, sizeof text};
    u64 w0 = fake_mem_writes;

    start();
    plant_image();
    fake_mem_set_serror(true);
    CHECK_EQ(mon_exec(&mon, "pmp-m5c", &o, fake_now), MON_OK);
    text[o.len] = 0;
    CHECK_STR(text, "pmp-m5c: serror pending, refused\n");
    CHECK_EQ(fake_mem_writes, w0);
    fake_mem_set_serror(false);
}

/* a layout that is not the M5A-validated one refuses before anything is written or started */
TEST(pmp_m5c_mon_layout_refusal)
{
    static char text[4096];
    struct dbg_mon_out o = {text, 0, sizeof text};
    u64 w0 = fake_mem_writes;

    start();
    plant_image();
    mc_sram[0x230] = 0x10; /* the span size word no longer says 0x311 */
    CHECK_EQ(mon_exec(&mon, "pmp-m5c", &o, fake_now), MON_OK);
    text[o.len] = 0;
    CHECK(strstr(text, "pmp-m5c: refuse layout: span size changed\n") != NULL);
    CHECK(strstr(text, "pmp-m5c: patch") == NULL);
    CHECK(strstr(text, "pmp-m5c: layout observed span off=0x00079670 size=0x00000310 crc=0x") != NULL);
    CHECK(strstr(text, "(diagnostic) head=a5000014\npmp-m5c: layout expect span off=0x00079670 size=0x00000311 "
                      "head=a5000014\n") != NULL);
    CHECK_EQ(fake_mem_writes, w0);
    CHECK_EQ(run_calls, 0);
    mc_sram[0x230] = 0x11;
}

/* the span structure is pinned: one moved payload value refuses, named by its tag index, before any write */
TEST(pmp_m5c_mon_span_refusal)
{
    static char text[4096];
    struct dbg_mon_out o = {text, 0, sizeof text};
    u64 w0 = fake_mem_writes;
    u32 body = DBG_PMP_M5B_SPAN_OFF + pmp_m5a_payload_off(20);

    start();
    plant_image();
    mc_sram[body] ^= 1; /* a pinned payload value (DWWB) moved */
    CHECK_EQ(mon_exec(&mon, "pmp-m5c", &o, fake_now), MON_OK);
    text[o.len] = 0;
    CHECK(strstr(text, "pmp-m5c: refuse span: tag layout mismatch (tag 20)\n") != NULL);
    CHECK(strstr(text, "pmp-m5c: observed tag[20] off=0x0f4 key=DWWB (44575742) size=4 payload=0x01000000\n") != NULL);
    CHECK(strstr(text, "pmp-m5c: expect   tag[20] key=DWWB (44575742) size=4 payload=0x00000000\n") != NULL);
    CHECK(strstr(text, "pmp-m5c: patch") == NULL);
    CHECK_EQ(fake_mem_writes, w0);
    CHECK_EQ(run_calls, 0);
    CHECK_EQ(start_ep_calls, 0);
    mc_sram[body] ^= 1;
}

/* a dart-pmp0 word away from the M5A-observed values refuses before the latch, the stores or the RUN */
TEST(pmp_m5c_mon_dart_refusal)
{
    static char text[4096];
    struct dbg_mon_out o = {text, 0, sizeof text};
    u64 w0 = fake_mem_writes;

    start();
    plant_image();
    mc_dart_streams = 2; /* stream 0 not enabled */
    CHECK_EQ(mon_exec(&mon, "pmp-m5c", &o, fake_now), MON_OK);
    text[o.len] = 0;
    CHECK(strstr(text, "pmp-m5c: refuse dart") != NULL);
    CHECK(strstr(text, "protect=0x000000e7") != NULL);
    CHECK(strstr(text, "pmp-m5c: patch readback") == NULL);
    CHECK_EQ(fake_mem_writes, w0);
    CHECK_EQ(run_calls, 0);
    CHECK_EQ(start_ep_calls, 0);
    mc_dart_streams = 3;
    mc_dart_protect = 0xe6; /* the protect register moved */
    o.len = 0;
    CHECK_EQ(mon_exec(&mon, "pmp-m5c", &o, fake_now), MON_OK);
    text[o.len] = 0;
    CHECK(strstr(text, "pmp-m5c: refuse dart") != NULL);
    CHECK(strstr(text, "protect=0x000000e6") != NULL);
    CHECK_EQ(fake_mem_writes, w0);
    CHECK_EQ(run_calls, 0);
    mc_dart_protect = 0xe7;
}

/* the one committed attempt: six stores land, the main core boots, starts EP 0x20, serves the whole v2 exchange
 * against the scripted firmware, pings, and reads the witnesses twice */
TEST(pmp_m5c_mon_full_attempt)
{
    static u8 before[0x311];
    const char *got;
    u64 w0 = fake_mem_writes;
    u32 ndiff = 0;

    start();
    plant_image();
    /* the KC evidence: a body byte outside the span moves the whole-image CRC and changes nothing else; the
     * structural gate (span words, head prefix, the 58-tag table with only GKTS/ECAP per-boot) must accept */
    mc_sram[0x3000] ^= 1;
    memcpy(before, mc_sram + DBG_PMP_M5B_SPAN_OFF, sizeof before);
    /* the firmware script: MEM_INIT, REGISTRY_INIT, two Advertise pulls, then the ping ack after the idle window */
    fw_script[0] = PMP_M5C_MSG_MEM_INIT;
    fw_script[1] = PMP_M5C_MSG_REG_INIT | 0x3000;
    fw_script[2] = PMP_M5C_MSG_ADVERTISE | 0x5000;
    fw_script[3] = PMP_M5C_MSG_ADVERTISE | 0x5000;
    fw_script[4] = PMP_M5C_MSG_PING_ACK;
    fw_nscript = 5;
    fw_at = 0;
    fw_timeout_once = false;
    fw_nsent = 0;
    fw_meta_step = 0;
    memset(fw_name_buf, 0, sizeof fw_name_buf);
    memcpy(fw_name_buf, "scratch-trace-levels", 20);
    fw_value_buf_dva = 0x4000;
    memcpy(fw_reg_buf, &fw_value_buf_dva, 8);

    qrcmd_send("pmp-m5c"); /* MON_PENDING: the plan text is flushed with the final reply */
    CHECK_EQ(mbox.req_cmd, DBG_CMD_PMP_M5C_START);
    /* exactly the changed store bytes differ: five low bytes plus MCMP's three low bytes */
    for (u32 i = 0; i < sizeof before; i++)
        ndiff += mc_sram[DBG_PMP_M5B_SPAN_OFF + i] != before[i];
    CHECK_EQ(ndiff, 8);
    CHECK_EQ(memcmp(mc_sram + DBG_PMP_M5B_SPAN_OFF + MC_DIDB_OFF, "\x0c\x00\x00\x00", 4), 0);
    CHECK_EQ(memcmp(mc_sram + DBG_PMP_M5B_SPAN_OFF + MC_MCMP_OFF, "\x40\x42\x0f\x00", 4), 0);
    CHECK(fake_mem_writes - w0 <= 6); /* at most six guarded stores, nothing else */

    got = serve_main_core();
    CHECK(strstr(got, "pmp-m5c: patch DIDB ") != NULL);
    CHECK(strstr(got, "pmp-m5c: patch MCMP ") != NULL);
    CHECK(strstr(got, "pmp-m5c: 58 tags, 6 stores\n") != NULL);
    CHECK(strstr(got, "pmp-m5c: patch readback DIDB=0x0000000c DIVD=0x00000001 _CMP=0x00000001 VCMP=0x00000001 "
                     "BCMP=0x00000001 MCMP=0x000f4240\n") != NULL);
    CHECK(strstr(got, "pmp-m5c: dart adopted /arm-io/dart-pmp0 sid 0\n") != NULL);
    CHECK_EQ(boot_timeout_us, 10000000);
    CHECK_EQ(run_calls, 1);
    CHECK_EQ(stop_calls, 0); /* no asc_cpu_stop, ever */
    CHECK_EQ(start_ep_calls, 1); /* endpoint 0x20 started exactly once */
    CHECK(strstr(got, "pmp-m5c: rtkit boot ok (HELLO/EPMAP, sole RUN)\n") != NULL);
    CHECK(strstr(got, "pmp-m5c: ep 0x20 started\n") != NULL);
    /* the pump's replies to the scripted firmware: zero table, bare registry init, two size-0 advertises, then
     * the liveness ping */
    CHECK_EQ(fw_nsent, 5);
    CHECK_EQ(fw_sent[0], PMP_M5C_MSG_MEM_INIT_OK);
    CHECK_EQ(fw_sent[1], PMP_M5C_MSG_REG_INIT_OK);
    CHECK_EQ(fw_sent[2], PMP_M5C_MSG_ADVERTISE_OK | (1ULL << 32));
    CHECK_EQ(fw_sent[3], PMP_M5C_MSG_ADVERTISE_OK | (2ULL << 32));
    CHECK_EQ(fw_sent[4] >> 48, 0x20);
    CHECK(strstr(got, "pmp-m5c: ping ok\n") != NULL);
    CHECK(strstr(got, "pmp-m5c: ptd t0 pmp_status@10=0x1122334455667788 meta=0x0000000000000000 "
                     "pmp_status@100=0x0000000000000000 meta=0x0000000000000000 "
                     "dvfs_state=0x8877665544332211 meta=0x0000000000000000\n") != NULL);
    CHECK(strstr(got, "pmp-m5c: ptd t1 ") != NULL);
    CHECK(strstr(got, "pmp-m5c: service meta advanced\n") != NULL); /* the fake meta steps on the second sample */
    CHECK(adopt_path && strcmp(adopt_path, "/arm-io/dart-pmp0") == 0);
    CHECK_EQ(adopt_instance, 0);
    CHECK_EQ(adopt_device, 0);
    CHECK(last_is("OK"));
}

/* the second invocation performs no bootargs write and no RUN, whatever happened the first time */
TEST(pmp_m5c_mon_second_attempt)
{
    const char *got;

    start();
    plant_image();
    qrcmd_send("pmp-m5c");
    got = collect(drain());
    CHECK(strstr(got, "pmp-m5c: already attempted, nothing done") != NULL);
    CHECK_EQ(mbox.req_cmd, 0); /* nothing was posted */
    CHECK_EQ(run_calls, 1);
    CHECK_EQ(start_ep_calls, 1);
}

TEST(pmp_m5c_mon_bad_arg)
{
    static char text[1024];
    struct dbg_mon_out o = {text, 0, sizeof text};
    u64 w0 = fake_mem_writes, r0 = run_calls;

    start();
    plant_image();
    CHECK_EQ(mon_exec(&mon, "pmp-m5c x", &o, fake_now), MON_ERR);
    text[o.len] = 0;
    CHECK_STR(text, "bad arguments (monitor help)\n");
    CHECK_EQ(run_calls, r0);
    CHECK_EQ(fake_mem_writes, w0);
}
