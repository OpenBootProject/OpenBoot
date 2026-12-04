// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* pmp_m5c.c: the pure ApplePMPv2 endpoint-0x20 protocol engine (plan 2026-11-15-pmp-m5c1.md; message table PROVEN
 * in m5c-endpoint-analysis.md §2.2) and dbg_pmp_m5c.c: the six-tag write-set policy of `monitor pmp-m5c`. The engine
 * runs over injected send/recv/map/read/write/alloc/prop/clock seams, so every request/reply word, the buffer access
 * order, the wrong/late/fault/timeout stops and the send-log purity are host-tested with no hardware. The write-set
 * tests pin the macOS-parity sextet: at most six stores, only when different, every other tag untouched. */
#include "dbg_test.h"
#include "dbg/dbg_pmp_m5c.h"
#include "pmp_m5a_span.h"
#include "soc/t6050/pmp_m5c.h"
#include <stdio.h>
#include <string.h>

/* linking pmp_m5c.c pulls pmp_m5b_boot (the M5B preparation chain); the main-core run is exercised in the monitor
 * group, so these symbols only need to exist here */
#include "asc.h"
#include "dart.h"
#include "iova.h"
#include "rtkit.h"
static u64 m5c_stub_dev[4];
asc_dev_t *asc_init(const char *path) { (void)path; return (asc_dev_t *)m5c_stub_dev; }
void asc_free(asc_dev_t *asc) { (void)asc; }
void asc_cpu_stop(asc_dev_t *asc) { (void)asc; }
dart_dev_t *dart_adopt_adt(const char *path, int instance, int device) { (void)path; (void)instance; (void)device; return (dart_dev_t *)m5c_stub_dev; }
u64 dart_vm_base(dart_dev_t *dart) { (void)dart; return 0x100000000ULL; }
iova_domain_t *iovad_init(u64 base, u64 limit) { (void)base; (void)limit; return (iova_domain_t *)m5c_stub_dev; }
rtkit_dev_t *rtkit_init(const char *name, asc_dev_t *asc, dart_dev_t *dart, iova_domain_t *iovad, sart_dev_t *sart, bool sram) { (void)name; (void)asc; (void)dart; (void)iovad; (void)sart; (void)sram; return (rtkit_dev_t *)m5c_stub_dev; }
bool rtkit_boot_bounded(rtkit_dev_t *rtk, u64 timeout_us) { (void)rtk; (void)timeout_us; return true; }
bool rtkit_start_ep(rtkit_dev_t *rtk, u8 ep) { (void)rtk; (void)ep; return true; }

/* ---- a fake firmware: scripted recv, captured send, a small PA space with DVA mappings ---- */
#define FK_BASE 0x100000000ULL
#define FK_SIZE 0x10000
#define FK_NMAP 16
#define FK_NSCRIPT 64
#define FK_NSENT 64

struct fake {
    u64 script[FK_NSCRIPT];
    u32 nscript, at;
    int recv_rc; /* if set, recv returns this instead of the script (0 timeout, <0 fault) */
    u64 sent[FK_NSENT];
    u32 nsent;
    int send_rc;
    u8 mem[FK_SIZE];
    u64 dva[FK_NMAP], pa[FK_NMAP];
    u32 nmap;
    u64 value_buf_dva; /* what the 16-byte registry buffer points at */
    const void *prop_data;
    u32 prop_size;
    char prop_want[64];
    bool prop_found;
    u32 alloc_size;
    u64 alloc_pa, alloc_dva;
    bool alloc_ok;
    u64 clock;
};

static struct fake fk;

static void fk_init(void)
{
    memset(&fk, 0, sizeof fk);
    fk.alloc_ok = true;
    fk.alloc_pa = FK_BASE + 0x8000;
    fk.alloc_dva = 0x20000000;
}

static int fk_recv(void *ctx, u64 *msg, u32 timeout_ms)
{
    struct fake *f = ctx;

    (void)timeout_ms;
    if (f->recv_rc)
        return f->recv_rc;
    if (f->at >= f->nscript)
        return 0;
    *msg = f->script[f->at++];
    return 1;
}

static int fk_send(void *ctx, u64 msg)
{
    struct fake *f = ctx;

    if (f->send_rc)
        return f->send_rc;
    if (f->nsent < FK_NSENT)
        f->sent[f->nsent] = msg;
    f->nsent++;
    return 0;
}

static u64 fk_dva_to_pa(void *ctx, u64 dva)
{
    struct fake *f = ctx;

    for (u32 i = 0; i < f->nmap; i++)
        if (f->dva[i] == dva)
            return f->pa[i];
    return ~0ULL;
}

static int fk_read(void *ctx, u64 pa, void *dst, u32 len)
{
    struct fake *f = ctx;

    if (pa < FK_BASE || pa + len > FK_BASE + FK_SIZE)
        return -1;
    memcpy(dst, f->mem + (pa - FK_BASE), len);
    return 0;
}

static int fk_write(void *ctx, u64 pa, const void *src, u32 len)
{
    struct fake *f = ctx;

    if (pa < FK_BASE || pa + len > FK_BASE + FK_SIZE)
        return -1;
    memcpy(f->mem + (pa - FK_BASE), src, len);
    return 0;
}

static u64 fk_alloc(void *ctx, u32 size, u64 *dva)
{
    struct fake *f = ctx;

    f->alloc_size = size;
    if (!f->alloc_ok)
        return 0;
    *dva = f->alloc_dva;
    return f->alloc_pa;
}

static bool fk_prop(void *ctx, const char *name, u32 nlen, const void **data, u32 *size)
{
    struct fake *f = ctx;

    if (!f->prop_found || strlen(f->prop_want) != nlen || memcmp(f->prop_want, name, nlen))
        return false;
    *data = f->prop_data;
    *size = f->prop_size;
    return true;
}

static u64 fk_now(void *ctx)
{
    return ((struct fake *)ctx)->clock;
}

static struct pmp_m5c_io fk_io(void)
{
    return (struct pmp_m5c_io){.recv = fk_recv,     .send = fk_send,   .dva_to_pa = fk_dva_to_pa,
                               .read = fk_read,     .write = fk_write, .alloc = fk_alloc,
                               .prop = fk_prop,     .now_ms = fk_now,  .ctx = &fk};
}

#define KEY(m) ((m) >> 48)

static void fk_map(u64 dva, u64 pa)
{
    fk.dva[fk.nmap] = dva;
    fk.pa[fk.nmap] = pa;
    fk.nmap++;
}

/* every reply the pump may ever send: the v2 reply family and nothing else (no v1 word, no 0x46, no vote path) */
static bool m5c_allowed_reply(u64 m)
{
    switch (KEY(m)) {
        case 0x11:
        case 0x13:
        case 0x15:
        case 0x21:
        case 0x31:
        case 0x33:
        case 0x35:
        case 0x37:
            return true;
        default:
            return false;
    }
}

/* ---- the protocol steps ---- */

TEST(pmp_m5c_mem_init_replies_zero_table)
{
    fk_init();
    struct pmp_m5c_io io = fk_io();
    struct pmp_m5c_state st = {0};
    char log[256];

    CHECK_EQ(pmp_m5c_step(&io, PMP_M5C_MSG_MEM_INIT, log, sizeof log, &st), 0);
    CHECK_EQ(fk.nsent, 1);
    CHECK_EQ(fk.sent[0], PMP_M5C_MSG_MEM_INIT_OK); /* macOS-identical absent table: low 48 are 0 */
    CHECK_EQ(fk.sent[0] & 0xffffffffffffULL, 0);
    CHECK_EQ(st.phase, 1);
}

TEST(pmp_m5c_registry_init_reads_the_buffer_and_saves_value_ptr)
{
    fk_init();
    struct pmp_m5c_io io = fk_io();
    struct pmp_m5c_state st = {.phase = 1};
    char log[256];

    fk_map(0x3000, FK_BASE + 0x1000); /* the 16-byte buffer */
    fk_map(0x4000, FK_BASE + 0x2000); /* the value buffer it points at */
    fk.value_buf_dva = 0x4000;
    memcpy(fk.mem + 0x1000, &fk.value_buf_dva, 8);
    CHECK_EQ(pmp_m5c_step(&io, PMP_M5C_MSG_REG_INIT | 0x3000, log, sizeof log, &st), 0);
    CHECK_EQ(st.phase, 2);
    CHECK_EQ(st.value_buf, 0x4000);
    CHECK(st.has_value_buf);
    CHECK_EQ(fk.nsent, 1);
    CHECK_EQ(fk.sent[0], PMP_M5C_MSG_REG_INIT_OK);
    CHECK_EQ(fk.sent[0] & 0xffffffffffffULL, 0); /* bare reply */
}

TEST(pmp_m5c_registry_init_unmapped_stops)
{
    fk_init();
    struct pmp_m5c_io io = fk_io();
    struct pmp_m5c_state st = {.phase = 1};
    char log[256];

    CHECK(pmp_m5c_step(&io, PMP_M5C_MSG_REG_INIT | 0xdead, log, sizeof log, &st) < 0);
    CHECK(strstr(log, "unmapped") != NULL);
    CHECK_EQ(fk.nsent, 0); /* no reply, no retry */
}

static void fk_advertise_setup(const char *name, u32 reqsize)
{
    fk_map(0x5000, FK_BASE + 0x3000); /* the 0x50 name buffer */
    memset(fk.mem + 0x3000, 0, 0x50);
    memcpy(fk.mem + 0x3000, name, strlen(name));
    fk.mem[0x3000 + 0x40] = (u8)reqsize;
    fk.mem[0x3000 + 0x41] = (u8)(reqsize >> 8);
    fk.mem[0x3000 + 0x42] = (u8)(reqsize >> 16);
    fk.mem[0x3000 + 0x43] = (u8)(reqsize >> 24);
    fk_map(0x4000, FK_BASE + 0x2000);
}

TEST(pmp_m5c_advertise_unknown_replies_size_zero_and_keeps_the_value_buffer)
{
    fk_init();
    struct pmp_m5c_io io = fk_io();
    struct pmp_m5c_state st = {.phase = 2, .value_buf = 0x4000, .has_value_buf = 1};
    char log[256];
    u8 before[8];

    fk_advertise_setup("scratch-trace-levels", 0); /* a pull (request size 0) of a property the host lacks */
    memcpy(before, fk.mem + 0x2000, 8);
    fk.prop_found = false;
    CHECK_EQ(pmp_m5c_step(&io, PMP_M5C_MSG_ADVERTISE | 0x5000, log, sizeof log, &st), 0);
    CHECK_EQ(fk.nsent, 1);
    CHECK_EQ(fk.sent[0], PMP_M5C_MSG_ADVERTISE_OK | (1ULL << 32)); /* size 0, and the entry still takes index 1 */
    CHECK_EQ(st.index, 1);
    CHECK_MEM(fk.mem + 0x2000, before, 8); /* the saved value buffer is not touched */
}

TEST(pmp_m5c_advertise_known_writes_the_value_and_replies_index_size)
{
    fk_init();
    struct pmp_m5c_io io = fk_io();
    struct pmp_m5c_state st = {.phase = 2, .value_buf = 0x4000, .has_value_buf = 1};
    static const u8 value[8] = {0xde, 0xad, 0xbe, 0xef, 1, 2, 3, 4};
    char log[256];

    fk_advertise_setup("pmptool-pstate", 0);
    fk.prop_found = true;
    snprintf(fk.prop_want, sizeof fk.prop_want, "pmptool-pstate");
    fk.prop_data = value;
    fk.prop_size = sizeof value;
    CHECK_EQ(pmp_m5c_step(&io, PMP_M5C_MSG_ADVERTISE | 0x5000, log, sizeof log, &st), 0);
    CHECK_EQ(fk.sent[0], PMP_M5C_MSG_ADVERTISE_OK | (1ULL << 32) | 8);
    CHECK_MEM(fk.mem + 0x2000, value, 8); /* written through the saved value-buffer DVA */
    CHECK_EQ(st.index, 1);
    /* a second advertise takes the next index */
    CHECK_EQ(pmp_m5c_step(&io, PMP_M5C_MSG_ADVERTISE | 0x5000, log, sizeof log, &st), 0);
    CHECK_EQ(fk.sent[1], PMP_M5C_MSG_ADVERTISE_OK | (2ULL << 32) | 8);
    CHECK_EQ(st.index, 2);
}

/* a non-zero request size is the firmware publishing an entry: the size is echoed, nothing is written */
TEST(pmp_m5c_advertise_publish_echoes_the_size)
{
    fk_init();
    struct pmp_m5c_io io = fk_io();
    struct pmp_m5c_state st = {.phase = 2, .value_buf = 0x4000, .has_value_buf = 1};
    static const u8 value[0x40] = {0};
    char log[256];

    fk_advertise_setup("lts-threshold", 0x10);
    fk.prop_found = true;
    snprintf(fk.prop_want, sizeof fk.prop_want, "lts-threshold");
    fk.prop_data = value;
    fk.prop_size = 0x40;
    CHECK_EQ(pmp_m5c_step(&io, PMP_M5C_MSG_ADVERTISE | 0x5000, log, sizeof log, &st), 0);
    CHECK_EQ(fk.sent[0], PMP_M5C_MSG_ADVERTISE_OK | (1ULL << 32) | 0x10);
}

TEST(pmp_m5c_advertise_without_registry_init_is_refused)
{
    fk_init();
    struct pmp_m5c_io io = fk_io();
    struct pmp_m5c_state st = {.phase = 2}; /* no value buffer saved */
    char log[256];

    fk_advertise_setup("x", 0x40);
    CHECK(pmp_m5c_step(&io, PMP_M5C_MSG_ADVERTISE | 0x5000, log, sizeof log, &st) < 0);
    CHECK(strstr(log, "value buffer") != NULL);
    CHECK_EQ(fk.nsent, 0);
}

TEST(pmp_m5c_advertise_name_without_nul_is_malformed)
{
    fk_init();
    struct pmp_m5c_io io = fk_io();
    struct pmp_m5c_state st = {.phase = 2, .value_buf = 0x4000, .has_value_buf = 1};
    char log[256];

    fk_map(0x5000, FK_BASE + 0x3000);
    memset(fk.mem + 0x3000, 'a', 0x50); /* no NUL in the 0x30 name window */
    CHECK(pmp_m5c_step(&io, PMP_M5C_MSG_ADVERTISE | 0x5000, log, sizeof log, &st) < 0);
    CHECK(strstr(log, "name") != NULL);
    CHECK_EQ(fk.nsent, 0);
}

TEST(pmp_m5c_remove_entry_echoes_the_low_index)
{
    fk_init();
    struct pmp_m5c_io io = fk_io();
    struct pmp_m5c_state st = {.phase = 2, .value_buf = 0x4000, .has_value_buf = 1};
    char log[256];

    CHECK_EQ(pmp_m5c_step(&io, PMP_M5C_MSG_RM_ENTRY | 0x1234, log, sizeof log, &st), 0);
    CHECK_EQ(fk.sent[0], PMP_M5C_MSG_RM_ENTRY_OK | 0x1234);
}

TEST(pmp_m5c_set_entry_replies_count_zero)
{
    fk_init();
    struct pmp_m5c_io io = fk_io();
    struct pmp_m5c_state st = {.phase = 2, .value_buf = 0x4000, .has_value_buf = 1};
    char log[256];

    CHECK_EQ(pmp_m5c_step(&io, PMP_M5C_MSG_SET_ENTRY | 9, log, sizeof log, &st), 0);
    CHECK_EQ(fk.sent[0], PMP_M5C_MSG_SET_ENTRY_OK);
    CHECK_EQ(fk.sent[0] & 0xffffffffffffULL, 0);
}

TEST(pmp_m5c_alloc_replies_dva_and_free_retains_the_mapping)
{
    fk_init();
    struct pmp_m5c_io io = fk_io();
    struct pmp_m5c_state st = {.phase = 2, .value_buf = 0x4000, .has_value_buf = 1};
    char log[256];

    CHECK_EQ(pmp_m5c_step(&io, PMP_M5C_MSG_MEM_ALLOC | 0x1000, log, sizeof log, &st), 0);
    CHECK_EQ(fk.alloc_size, 0x1000);
    CHECK_EQ(fk.sent[0], PMP_M5C_MSG_MEM_ALLOC_OK | 0x20000000); /* the dart-pmp0 DVA */
    CHECK_EQ(pmp_m5c_step(&io, PMP_M5C_MSG_MEM_FREE | 0x20000000, log, sizeof log, &st), 0);
    CHECK_EQ(fk.sent[1], PMP_M5C_MSG_MEM_FREE_OK); /* bare: the mapping is retained, no unmap call exists */
}

TEST(pmp_m5c_alloc_failure_stops)
{
    fk_init();
    struct pmp_m5c_io io = fk_io();
    struct pmp_m5c_state st = {.phase = 2, .value_buf = 0x4000, .has_value_buf = 1};
    char log[256];

    fk.alloc_ok = false;
    CHECK(pmp_m5c_step(&io, PMP_M5C_MSG_MEM_ALLOC | 0x800, log, sizeof log, &st) < 0);
    CHECK(strstr(log, "alloc") != NULL);
    CHECK_EQ(fk.nsent, 0);
}

TEST(pmp_m5c_wrong_and_late_messages_stop_without_a_reply)
{
    fk_init();
    struct pmp_m5c_io io = fk_io();
    struct pmp_m5c_state st = {0};
    char log[256];

    CHECK(pmp_m5c_step(&io, PMP_M5C_MSG_ADVERTISE | 0x5000, log, sizeof log, &st) < 0); /* 0x32 before 0x10 */
    CHECK(strstr(log, "refuse") != NULL);
    CHECK_EQ(fk.nsent, 0);
    CHECK(pmp_m5c_step(&io, 0x99ULL << 48, log, sizeof log, &st) < 0); /* unknown family */
    CHECK_EQ(fk.nsent, 0);
    st.phase = 2;
    CHECK(pmp_m5c_step(&io, PMP_M5C_MSG_MEM_INIT, log, sizeof log, &st) < 0); /* a second MEM_INIT is late */
    CHECK_EQ(fk.nsent, 0);
}

TEST(pmp_m5c_send_fault_stops)
{
    fk_init();
    struct pmp_m5c_io io = fk_io();
    struct pmp_m5c_state st = {0};
    char log[256];

    fk.send_rc = -1;
    CHECK(pmp_m5c_step(&io, PMP_M5C_MSG_MEM_INIT, log, sizeof log, &st) < 0);
    CHECK(strstr(log, "send") != NULL);
}

/* ---- the pump loop: order, idle exit, timeout and bound stops, send-log purity ---- */

static void fk_full_init_script(void)
{
    fk.nscript = 0;
    fk.script[fk.nscript++] = PMP_M5C_MSG_MEM_INIT;
    fk.script[fk.nscript++] = PMP_M5C_MSG_REG_INIT | 0x3000;
    fk.script[fk.nscript++] = PMP_M5C_MSG_ADVERTISE | 0x5000;
    fk.script[fk.nscript++] = PMP_M5C_MSG_ADVERTISE | 0x5000;
    fk.script[fk.nscript++] = PMP_M5C_MSG_RM_ENTRY | 0x7;
    fk.script[fk.nscript++] = PMP_M5C_MSG_SET_ENTRY | 0x3;
    fk.script[fk.nscript++] = PMP_M5C_MSG_MEM_ALLOC | 0x100;
    fk.script[fk.nscript++] = PMP_M5C_MSG_MEM_FREE | 0x20000000;
}

TEST(pmp_m5c_pump_serves_the_full_exchange_and_only_v2_replies)
{
    fk_init();
    struct pmp_m5c_io io = fk_io();
    char log[2048];

    fk_full_init_script();
    fk_map(0x3000, FK_BASE + 0x1000);
    fk_map(0x4000, FK_BASE + 0x2000);
    fk.value_buf_dva = 0x4000;
    memcpy(fk.mem + 0x1000, &fk.value_buf_dva, 8);
    fk_advertise_setup("scratch-trace-levels", 0); /* unknown pulls: size-0 replies, one index each */
    CHECK_EQ(pmp_m5c_pump(&io, log, sizeof log), 0);
    CHECK_EQ(fk.nsent, 8);
    CHECK_EQ(fk.sent[0], PMP_M5C_MSG_MEM_INIT_OK);
    CHECK_EQ(fk.sent[1], PMP_M5C_MSG_REG_INIT_OK);
    CHECK_EQ(fk.sent[2], PMP_M5C_MSG_ADVERTISE_OK | (1ULL << 32));
    CHECK_EQ(fk.sent[3], PMP_M5C_MSG_ADVERTISE_OK | (2ULL << 32));
    CHECK_EQ(fk.sent[4], PMP_M5C_MSG_RM_ENTRY_OK | 7);
    CHECK_EQ(fk.sent[5], PMP_M5C_MSG_SET_ENTRY_OK);
    CHECK_EQ(fk.sent[6], PMP_M5C_MSG_MEM_ALLOC_OK | 0x20000000);
    CHECK_EQ(fk.sent[7], PMP_M5C_MSG_MEM_FREE_OK);
    for (u32 i = 0; i < fk.nsent; i++)
        CHECK(m5c_allowed_reply(fk.sent[i])); /* no v1 word, no 0x46, no vote path, ever */
    /* no 0x20 ping was sent by the pump itself (only main_run liveness pings) */
    for (u32 i = 0; i < fk.nsent; i++)
        CHECK(KEY(fk.sent[i]) != 0x20);
}

TEST(pmp_m5c_pump_stops_when_the_init_never_arrives)
{
    fk_init();
    struct pmp_m5c_io io = fk_io();
    char log[2048];

    fk.recv_rc = 0; /* nothing ever arrives */
    CHECK(pmp_m5c_pump(&io, log, sizeof log) < 0);
    CHECK(strstr(log, "no MEM_INIT") != NULL);
    CHECK_EQ(fk.nsent, 0);
}

TEST(pmp_m5c_pump_stops_when_registry_init_never_arrives)
{
    fk_init();
    struct pmp_m5c_io io = fk_io();
    char log[2048];

    fk.script[fk.nscript++] = PMP_M5C_MSG_MEM_INIT;
    fk.recv_rc = 0; /* MEM_INIT is served from the script, then silence */
    CHECK(pmp_m5c_pump(&io, log, sizeof log) < 0);
    CHECK(strstr(log, "no REGISTRY_INIT") != NULL);
    CHECK_EQ(fk.nsent, 1); /* MEM_INIT was answered, nothing more */
}

TEST(pmp_m5c_pump_recv_fault_stops)
{
    fk_init();
    struct pmp_m5c_io io = fk_io();
    char log[2048];

    fk.recv_rc = -1;
    CHECK(pmp_m5c_pump(&io, log, sizeof log) < 0);
    CHECK(strstr(log, "recv") != NULL);
}

/* the clock-advancing recv lives here so the bound test stays readable: the 0x34 stream never ends */
static int tick_recv(void *ctx, u64 *msg, u32 timeout_ms)
{
    struct fake *f = ctx;

    (void)timeout_ms;
    f->clock += 100;
    if (f->at >= f->nscript)
        f->at = 2; /* loop the 0x34 stream, the init pair at 0..1 is served once */
    *msg = f->script[f->at++];
    return 1;
}

TEST(pmp_m5c_pump_bound_with_advancing_clock)
{
    fk_init();
    struct pmp_m5c_io io = fk_io();
    char log[2048];

    io.recv = tick_recv;
    fk.script[0] = PMP_M5C_MSG_MEM_INIT;
    fk.script[1] = PMP_M5C_MSG_REG_INIT | 0x3000;
    for (u32 i = 2; i < FK_NSCRIPT; i++)
        fk.script[i] = PMP_M5C_MSG_RM_ENTRY | (i & 0xffff);
    fk.nscript = FK_NSCRIPT;
    fk_map(0x3000, FK_BASE + 0x1000);
    fk_map(0x4000, FK_BASE + 0x2000);
    fk.value_buf_dva = 0x4000;
    memcpy(fk.mem + 0x1000, &fk.value_buf_dva, 8);
    CHECK(pmp_m5c_pump(&io, log, sizeof log) < 0);
    CHECK(strstr(log, "bound") != NULL);
}

TEST(pmp_m5c_step_log_tiny_buffers)
{
    fk_init();
    struct pmp_m5c_io io = fk_io();
    struct pmp_m5c_state st = {0};
    char log[8];

    memset(log, 'x', sizeof log);
    CHECK_EQ(pmp_m5c_step(&io, 0x99ULL << 48, log, 0, &st), 0 - 1);
    CHECK_EQ(pmp_m5c_step(&io, 0x99ULL << 48, log, 1, &st), -1);
    CHECK_EQ(log[0], 0);
    memset(log, 'x', sizeof log);
    CHECK(pmp_m5c_step(&io, 0x99ULL << 48, log, 2, &st) < 0);
    CHECK_EQ(log[0], '\n'); /* a cut text still ends in a newline */
    CHECK_EQ(log[1], 0);
}

/* ---- the six-tag write set (dbg_pmp_m5c.c) ---- */

/* the span is the planted M5A structure (pmp_m5a_span.h, the same table the firmware pins); the six macOS-parity
 * targets live at their M5A indices — DIDB 9, DIVD 1, _CMP 14, VCMP 15, BCMP 16, MCMP 17 — at the M5A-observed
 * current 0, so all six need their store. The structural gate pins every payload except GKTS/ECAP, so the
 * no-store branch of the policy (a target already at its goal reports ok) is unreachable through the parse; it
 * stays as policy. */
static const u32 m5c_target_idx[DBG_PMP_M5C_NTAGS] = {PMP_M5A_DIDB_IDX, PMP_M5A_DIVD_IDX, PMP_M5A__CMP_IDX,
                                                      PMP_M5A_VCMP_IDX, PMP_M5A_BCMP_IDX, PMP_M5A_MCMP_IDX};

static void m5c_plant(u8 *span)
{
    pmp_m5a_span_plant_capture(span, 1); /* the pmp-m5a-ro2 KC capture span is the accepted one */
}

TEST(pmp_m5c_write_set_six_tags_only_when_different)
{
    fk_init();
    u8 span[DBG_PMP_M5B_SPAN_SIZE];
    struct pmp_m5c_plan plan;
    static const u32 target[DBG_PMP_M5C_NTAGS] = {DBG_PMP_M5C_DIDB_VALUE, DBG_PMP_M5C_DIVD_VALUE,
                                                  DBG_PMP_M5C__CMP_VALUE,   DBG_PMP_M5C_VCMP_VALUE,
                                                  DBG_PMP_M5C_BCMP_VALUE,   DBG_PMP_M5C_MCMP_VALUE};

    /* everything at the M5A current 0: six stores, in the plan's order, at the M5A offsets, with the target
     * values from the plan constants, never anything read from the span */
    m5c_plant(span);
    CHECK_EQ(pmp_m5c_span_parse(span, sizeof span, &plan), 0);
    CHECK_EQ(plan.ntags, 58);
    for (u32 i = 0; i < DBG_PMP_M5C_NTAGS; i++) {
        CHECK_EQ(plan.tag[i].off, pmp_m5a_payload_off(m5c_target_idx[i]));
        CHECK_EQ(plan.tag[i].store, 1);
        CHECK_EQ(plan.tag[i].cur, 0);
        CHECK(target[i] != 0);
    }
}

TEST(pmp_m5c_write_set_refuses)
{
    fk_init();
    u8 span[DBG_PMP_M5B_SPAN_SIZE];
    struct pmp_m5c_plan plan;
    u32 cmp_off = pmp_m5a_payload_off(PMP_M5A__CMP_IDX) - 8; /* the _CMP header */
    u32 mcmp_off = pmp_m5a_payload_off(PMP_M5A_MCMP_IDX) - 8;
    u32 pad_off = pmp_m5a_payload_off(57) - 8;               /* the ZSOI header */

    m5c_plant(span);
    span[cmp_off] = 'X'; /* _CMP missing */
    CHECK(pmp_m5c_span_parse(span, sizeof span, &plan) != 0);
    m5c_plant(span);
    memcpy(span + pmp_m5a_payload_off(30) - 8, "MCMP", 4); /* duplicated MCMP */
    CHECK_EQ(pmp_m5c_span_parse(span, sizeof span, &plan), 6);
    CHECK_EQ(plan.bad_tag, 30);
    m5c_plant(span);
    span[mcmp_off + 4] = 8; /* MCMP payload not 4 bytes */
    CHECK(pmp_m5c_span_parse(span, sizeof span, &plan) != 0);
    m5c_plant(span);
    span[pmp_m5a_payload_off(3) - 8] = 0x7f; /* a key byte is not printable */
    CHECK_EQ(pmp_m5c_span_parse(span, sizeof span, &plan), 3);
    m5c_plant(span);
    span[pad_off + 4] = 0xff; /* the last tag claims a payload past the span */
    CHECK_EQ(pmp_m5c_span_parse(span, sizeof span, &plan), 2);
    m5c_plant(span);
    span[pmp_m5a_payload_off(20)] ^= 1; /* a pinned neighbour value moved */
    CHECK_EQ(pmp_m5c_span_parse(span, sizeof span, &plan), 6);
    CHECK_EQ(plan.bad_tag, 20);
}

/* the M5C walk shares the M5A structure and the capture-proven table: all three captured boots' spans parse
 * (GKTS/ECAP excepted), tag 10 ECRT is the raw captured 01 00 00 00 (hwprobe payload=0x01000000), and a wrong
 * tag 10 in any dimension — key, size, order, value — refuses, named by its index, with the self-diagnosis
 * quoting both sides; any other non-excluded pinned value (EPMP) refuses just the same */
TEST(pmp_m5c_write_set_capture_layouts_and_tag10)
{
    u8 span[DBG_PMP_M5B_SPAN_SIZE];
    struct pmp_m5c_plan plan;
    char text[512];

    for (u32 cap = 0; cap < PMP_M5A_NCAPTURES; cap++) {
        pmp_m5a_span_plant_capture(span, cap);
        CHECK_EQ(span[pmp_m5a_payload_off(10)], 0x01); /* the captured ECRT first byte */
        CHECK_EQ(pmp_m5c_span_parse(span, sizeof span, &plan), 0);
        CHECK_EQ(plan.ntags, DBG_PMP_M5B_NTAGS);
    }
    /* a wrong tag 10 key refuses, named, with both sides quoted */
    pmp_m5a_span_plant_capture(span, 0);
    span[pmp_m5a_payload_off(10) - 8] ^= 1;
    CHECK_EQ(pmp_m5c_span_parse(span, sizeof span, &plan), 6);
    CHECK_EQ(plan.bad_tag, 10);
    pmp_m5b_tag_diag_format("pmp-m5c", plan.bad_tag, plan.bad_off, span, sizeof span, text, sizeof text);
    CHECK(strstr(text, "pmp-m5c: observed tag[10]") != NULL);
    CHECK(strstr(text, "pmp-m5c: expect   tag[10] key=ECRT") != NULL);
    /* a wrong tag 10 value */
    pmp_m5a_span_plant_capture(span, 0);
    span[pmp_m5a_payload_off(10)] ^= 1;
    CHECK_EQ(pmp_m5c_span_parse(span, sizeof span, &plan), 6);
    CHECK_EQ(plan.bad_tag, 10);
    /* a wrong tag 10 size */
    pmp_m5a_span_plant_capture(span, 0);
    span[pmp_m5a_payload_off(10) - 4] = 2;
    CHECK_EQ(pmp_m5c_span_parse(span, sizeof span, &plan), 6);
    CHECK_EQ(plan.bad_tag, 10);
    /* swapped order: exchange the ECRT and VETR headers */
    pmp_m5a_span_plant_capture(span, 0);
    {
        u8 hdr[8];
        u32 off10 = pmp_m5a_payload_off(10) - 8, off11 = pmp_m5a_payload_off(11) - 8;

        memcpy(hdr, span + off10, sizeof hdr);
        memcpy(span + off10, span + off11, sizeof hdr);
        memcpy(span + off11, hdr, sizeof hdr);
        CHECK_EQ(pmp_m5c_span_parse(span, sizeof span, &plan), 6);
        CHECK_EQ(plan.bad_tag, 10);
    }
    /* another non-excluded pinned value (EPMP) still refuses */
    pmp_m5a_span_plant_capture(span, 0);
    span[pmp_m5a_payload_off(21)] ^= 1;
    CHECK_EQ(pmp_m5c_span_parse(span, sizeof span, &plan), 6);
    CHECK_EQ(plan.bad_tag, 21);
}

/* the write set stays at most the six stores whatever the per-boot values: GKTS/ECAP cycle over arbitrary
 * values, the pinned neighbours and the six M5A target currents stay untouched, all six targets need their store */
TEST(pmp_m5c_write_set_bounds)
{
    u8 span[DBG_PMP_M5B_SPAN_SIZE];
    struct pmp_m5c_plan plan;
    static const u32 target[DBG_PMP_M5C_NTAGS] = {DBG_PMP_M5C_DIDB_VALUE, DBG_PMP_M5C_DIVD_VALUE,
                                                  DBG_PMP_M5C__CMP_VALUE,   DBG_PMP_M5C_VCMP_VALUE,
                                                  DBG_PMP_M5C_BCMP_VALUE,   DBG_PMP_M5C_MCMP_VALUE};

    for (u32 round = 0; round < 100; round++) {
        u64 gkts = (u64)round * 0x2545f4914f6cdd1dULL;

        pmp_m5a_span_plant(span, gkts, ~gkts);
        CHECK_EQ(pmp_m5c_span_parse(span, sizeof span, &plan), 0);
        CHECK_EQ(plan.ntags, 58);
        for (u32 i = 0; i < DBG_PMP_M5C_NTAGS; i++) {
            CHECK_EQ(plan.tag[i].off, pmp_m5a_payload_off(m5c_target_idx[i]));
            CHECK_EQ(plan.tag[i].cur, 0);
            CHECK_EQ(plan.tag[i].store, target[i] != 0);
        }
    }
}

TEST(pmp_m5c_plan_format_and_latch)
{
    fk_init();
    u8 span[DBG_PMP_M5B_SPAN_SIZE];
    struct pmp_m5c_plan plan;
    struct pmp_m5c_attempt st = {0};
    char want[160], buf[512];
    size_t n;

    m5c_plant(span);
    CHECK_EQ(pmp_m5c_span_parse(span, sizeof span, &plan), 0);
    n = pmp_m5c_plan_format(&plan, buf, sizeof buf);
    CHECK_EQ(n, strlen(buf));
    snprintf(want, sizeof want, "pmp-m5c: patch DIDB pa=0x%lx cur=0x00000000 -> 0x0000000c store\n",
             (unsigned long)(DBG_PMP_M5A_SRAM_PA + DBG_PMP_M5B_SPAN_OFF + plan.tag[0].off));
    CHECK(strstr(buf, want) != NULL);
    CHECK(strstr(buf, "pmp-m5c: patch MCMP pa=0x") != NULL);
    CHECK(strstr(buf, "cur=0x00000000 -> 0x000f4240 store\n") != NULL);
    CHECK(strstr(buf, "pmp-m5c: 58 tags, 6 stores\n") != NULL);
    memset(buf, 'x', sizeof buf);
    CHECK_EQ(pmp_m5c_plan_format(&plan, buf, 0), 0);
    CHECK_EQ(pmp_m5c_plan_format(&plan, buf, 1), 0);
    CHECK(buf[0] == 0);

    CHECK(pmp_m5c_attempt_begin(&st));
    CHECK(!pmp_m5c_attempt_begin(&st));
    CHECK(!pmp_m5c_attempt_begin(&st));
    memset(&st, 0, sizeof st);
    CHECK(pmp_m5c_attempt_begin(&st));
}
