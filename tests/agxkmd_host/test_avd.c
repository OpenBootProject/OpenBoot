// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxkmd node 1 = AVD (AVD-WDDM.md B1): the pure half (win/gpu/agxkmd/avd/agx_avd.c): platform record (_DSM 4, _CRS), firmware gate, power state machine,
 * node-1 queue / fences / preemption / reset, job ABI, escape envelope, digests. The moved avdkmd core has its own suite (win/gpu/agxkmd/avd/test, `make avdcore`). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "../../win/gpu/agxkmd/avd/agx_avd.h"

static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static void put64(uint8_t *p, uint64_t v) { put32(p, (uint32_t)v); put32(p + 4, (uint32_t)(v >> 32)); }

static void hex(const uint8_t *d, unsigned n, char *out)
{
    unsigned i;
    for (i = 0; i < n; i++)
        sprintf(out + 2 * i, "%02x", d[i]);
}

/* a payload as AvdFwCore.c AvdFwPayload writes it for the M5 Pro */
static void payload(uint8_t p[120], uint64_t fw_base, uint64_t fw_size, const uint8_t *dg, uint32_t flags)
{
    memset(p, 0, 120);
    put64(p + 0, AGX_AVD_BASE); put64(p + 8, AGX_AVD_SIZE);
    put64(p + 16, AGX_AVD_DART_BASE); put64(p + 24, AGX_AVD_DART_SIZE);
    put64(p + 32, AGX_AVD_DKEY_BASE); put64(p + 40, AGX_AVD_DKEY_SIZE);
    put64(p + 48, fw_base); put64(p + 56, fw_size);
    put32(p + 64, fw_size ? AGX_AVD_FW_VERSION : 0);
    if (dg) memcpy(p + 68, dg, 32);
    put32(p + 100, 150); put32(p + 104, 151); put32(p + 108, 152);
    put32(p + 112, flags);
}

TEST(digests_known_vectors)
{
    uint8_t d[32], m[16];
    char s[65];
    agx_avd_sha256((const uint8_t *)"abc", 3, d); hex(d, 32, s);
    CHECK_STR(s, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    agx_avd_sha256((const uint8_t *)"", 0, d); hex(d, 32, s);
    CHECK_STR(s, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    agx_avd_md5((const uint8_t *)"", 0, m); hex(m, 16, s);
    CHECK_STR(s, "d41d8cd98f00b204e9800998ecf8427e");
    agx_avd_md5((const uint8_t *)"abc", 3, m); hex(m, 16, s);
    CHECK_STR(s, "900150983cd24fb0d6963f7d28e17f72");
    {
        const char *q = "12345678901234567890123456789012345678901234567890123456789012345678901234567890"; /* RFC 1321 A.5, 80 bytes: two-block tail */
        agx_avd_md5((const uint8_t *)q, strlen(q), m); hex(m, 16, s);
        CHECK_STR(s, "57edf4a22be3c955ac49da2e2107b67a");
    }
}

TEST(payload_and_dsm_reply)
{
    uint8_t p[120], out[AGX_AVD_DSM_OUT_BYTES + 8], dg[32] = {1};
    struct agx_avd_plat pl;
    payload(p, 0x8f0000000ull, AGX_AVD_FW_SIZE, dg, 0);
    CHECK(agx_avd_payload_parse(p, 120, &pl) == NULL);
    CHECK_EQ(pl.fw_base, 0x8f0000000ull);
    CHECK_EQ(pl.intid[0], 150); CHECK_EQ(pl.intid[2], 152);
    CHECK(agx_avd_payload_parse(p, 119, &pl) != NULL);
    payload(p, 0, 0, NULL, AGX_AVD_F_SPLIT_WINDOW); /* no firmware this boot: still a valid record */
    CHECK(agx_avd_payload_parse(p, 120, &pl) == NULL && pl.fw_size == 0 && pl.flags == 1);
    payload(p, 0x8f0002000ull, AGX_AVD_FW_SIZE, dg, 0); /* not 16 KiB aligned */
    CHECK(agx_avd_payload_parse(p, 120, &pl) != NULL);
    payload(p, 0x8f0000000ull, AGX_AVD_FW_SIZE, dg, 4); /* unknown flag */
    CHECK(agx_avd_payload_parse(p, 120, &pl) != NULL);
    payload(p, 0x8f0000000ull, AGX_AVD_FW_SIZE, dg, 0); put64(p, 0x6308000000ull); /* another die: the core's fixed PAs would be wrong */
    CHECK(agx_avd_payload_parse(p, 120, &pl) != NULL);
    payload(p, 0x8f0000000ull, AGX_AVD_FW_SIZE, dg, 0); put32(p + 104, 150); /* INTIDs not distinct */
    CHECK(agx_avd_payload_parse(p, 120, &pl) != NULL);
    /* the evaluator envelope */
    payload(p, 0x8f0000000ull, AGX_AVD_FW_SIZE, dg, 0);
    memset(out, 0, sizeof(out));
    put32(out, 0x426f6541u); put32(out + 4, AGX_AVD_DSM_OUT_BYTES); put32(out + 8, 1);
    out[12] = 2; out[14] = 120;
    memcpy(out + 16, p, 120);
    CHECK(agx_avd_dsm_reply(out, sizeof(out), &pl) == NULL && pl.fw_size == AGX_AVD_FW_SIZE);
    out[12] = 0; CHECK(agx_avd_dsm_reply(out, sizeof(out), &pl) != NULL); out[12] = 2;
    out[14] = 16; CHECK(agx_avd_dsm_reply(out, sizeof(out), &pl) != NULL); out[14] = 120;
    put32(out + 4, 4000); CHECK(agx_avd_dsm_reply(out, sizeof(out), &pl) != NULL);
}

static unsigned crs_b0(struct agx_avd_crs_item *it, int split, int nflip)
{
    unsigned n = 0, i;
    it[n++] = (struct agx_avd_crs_item){AGX_AVD_CRS_MEMORY, 0x2300000000ull, 0x3fdc000ull, 0};
    for (i = 0; i < 3; i++) it[n++] = (struct agx_avd_crs_item){AGX_AVD_CRS_INTERRUPT, 0, 0, 140 + i};
    for (i = 0; i < (unsigned)nflip; i++) it[n++] = (struct agx_avd_crs_item){AGX_AVD_CRS_INTERRUPT, 0, 0, 148 + i};
    for (i = 0; i < 3; i++) it[n++] = (struct agx_avd_crs_item){AGX_AVD_CRS_INTERRUPT, 0, 0, 150 + i};
    if (split) {
        it[n++] = (struct agx_avd_crs_item){AGX_AVD_CRS_MEMORY, AGX_AVD_BASE, AGX_AVD_DART_BASE - AGX_AVD_BASE, 0};
        it[n++] = (struct agx_avd_crs_item){AGX_AVD_CRS_MEMORY, AGX_AVD_DART_BASE, AGX_AVD_DART_SIZE, 0};
        it[n++] = (struct agx_avd_crs_item){AGX_AVD_CRS_MEMORY, AGX_AVD_DART_BASE + AGX_AVD_DART_SIZE, AGX_AVD_BASE + AGX_AVD_SIZE - AGX_AVD_DART_BASE - AGX_AVD_DART_SIZE, 0};
    } else {
        it[n++] = (struct agx_avd_crs_item){AGX_AVD_CRS_MEMORY, AGX_AVD_BASE, AGX_AVD_SIZE, 0};
        it[n++] = (struct agx_avd_crs_item){AGX_AVD_CRS_MEMORY, AGX_AVD_DART_BASE, AGX_AVD_DART_SIZE, 0};
    }
    it[n++] = (struct agx_avd_crs_item){AGX_AVD_CRS_MEMORY, AGX_AVD_DKEY_BASE, AGX_AVD_DKEY_SIZE, 0};
    return n;
}

TEST(crs_pick_b0_forms)
{
    struct agx_avd_crs_item it[16];
    struct agx_avd_plat pl;
    struct agx_avd_crs c;
    uint8_t p[120];
    unsigned n;
    payload(p, 0, 0, NULL, 0);
    CHECK(agx_avd_payload_parse(p, 120, &pl) == NULL);
    n = crs_b0(it, 0, 1); /* GPU window, 140-142, 148 (DCP flip), 150-152, AVD, dart, DKEY */
    CHECK(agx_avd_crs_pick(it, n, &pl, &c) == NULL);
    CHECK(c.nirq == 7 && c.irq_index[0] == 4 && c.irq_index[2] == 6 && c.vectors_match && !c.split);
    n = crs_b0(it, 1, 0); /* split form, no flip line */
    CHECK(agx_avd_crs_pick(it, n, &pl, &c) == NULL);
    CHECK(c.nirq == 6 && c.irq_index[0] == 3 && c.split);
    it[4].vector = 182; /* translated vectors other than the INTIDs: the role is by position, only the cross-check flag drops */
    CHECK(agx_avd_crs_pick(it, n, &pl, &c) == NULL && !c.vectors_match);
    n = crs_b0(it, 0, 0);
    n--; /* DKEY missing */
    CHECK(agx_avd_crs_pick(it, n, &pl, &c) != NULL);
    n = crs_b0(it, 0, 0);
    it[7].len = 0x1000; /* AVD window of the wrong size */
    CHECK(agx_avd_crs_pick(it, n, &pl, &c) != NULL);
    /* an older image: only the GPU lines */
    n = 0;
    it[n++] = (struct agx_avd_crs_item){AGX_AVD_CRS_MEMORY, 0x2300000000ull, 0x3fdc000ull, 0};
    for (unsigned i = 0; i < 3; i++) it[n++] = (struct agx_avd_crs_item){AGX_AVD_CRS_INTERRUPT, 0, 0, 140 + i};
    CHECK(agx_avd_crs_pick(it, n, &pl, &c) != NULL);
}

TEST(fw_gate)
{
    uint8_t *b = calloc(1, AGX_AVD_FW_SIZE), dg[32], p[120];
    struct agx_avd_plat pl;
    put32(b, 0x10012000u); put32(b + 4, 0x275u);
    agx_avd_sha256(b, AGX_AVD_FW_SIZE, dg);
    payload(p, 0x8f0000000ull, AGX_AVD_FW_SIZE, dg, 0);
    CHECK(agx_avd_payload_parse(p, 120, &pl) == NULL);
    CHECK(agx_avd_fw_check(b, AGX_AVD_FW_SIZE, &pl, NULL) != NULL); /* right digest but not Apple's blob: not on the allowlist */
    CHECK(agx_avd_fw_check(b, AGX_AVD_FW_SIZE, &pl, dg) == NULL);   /* AgxAvdFwAllow names it */
    CHECK(agx_avd_fw_check(b, AGX_AVD_FW_SIZE - 4, &pl, dg) != NULL);
    b[100] ^= 1; /* the region changed after the FD hashed it */
    CHECK(agx_avd_fw_check(b, AGX_AVD_FW_SIZE, &pl, dg) != NULL);
    b[100] ^= 1;
    put32(b + 4, 0x277u);
    CHECK(agx_avd_fw_check(b, AGX_AVD_FW_SIZE, &pl, dg) != NULL);
    pl.fw_size = 0;
    CHECK(agx_avd_fw_check(b, AGX_AVD_FW_SIZE, &pl, dg) != NULL);
    free(b);
    {   /* the real blob when the dump is on this host: on the allowlist */
        FILE *f = fopen("./scratch/avd-re/fw/avdM3-hibiscus.bin", "rb");
        if (f) {
            uint8_t *r = malloc(AGX_AVD_FW_SIZE + 1);
            size_t got = fread(r, 1, AGX_AVD_FW_SIZE + 1, f);
            fclose(f);
            if (got == AGX_AVD_FW_SIZE) {
                agx_avd_sha256(r, got, dg);
                payload(p, 0x8f0000000ull, AGX_AVD_FW_SIZE, dg, 0);
                CHECK(agx_avd_payload_parse(p, 120, &pl) == NULL);
                CHECK(agx_avd_fw_check(r, got, &pl, NULL) == NULL);
            }
            free(r);
        }
    }
}

/* ---- B1 start path (2026-11-26): agx_avd_probe replays the hardware boot of agx-int-125 (B0 image) through a fake evaluator / mapper ---- */
struct fk {
    int dsm_mode;      /* 0 ok, 1 call fails (no _DSM record), 2 short success (all zero), 3 4-arg fails / 3-arg ok, 4 Length lies */
    int fw_mode;       /* 0 ok (real blob or the fake), 1 unmappable, 2 returns NULL buffer without a reason, 3 wrong bytes */
    uint8_t *blob;
    uint8_t digest[32];
    unsigned steps, fetches, frees, dsm_calls;
    char last[16];
    int order_ok;
};
static void fk_step(void *c, const char *n) { struct fk *f = c; f->steps++; strncpy(f->last, n, 15); }
static int32_t fk_dsm(void *c, unsigned nargs, uint8_t *out, uint32_t cap)
{
    struct fk *f = c;
    uint8_t p[120];
    f->dsm_calls++;
    if (cap < AGX_AVD_DSM_OUT_BYTES) return -1;
    if (f->dsm_mode == 1) return (int32_t)0xC0000001;
    if (f->dsm_mode == 3 && nargs == 4) return (int32_t)0xC0000002;
    if (f->dsm_mode == 2) return 0;
    payload(p, 0x8f0000000ull, AGX_AVD_FW_SIZE, f->digest, 0);
    put32(out, 0x426f6541u); put32(out + 4, f->dsm_mode == 4 ? 4000 : AGX_AVD_DSM_OUT_BYTES); put32(out + 8, 1);
    out[12] = 2; out[14] = 120;
    memcpy(out + 16, p, 120);
    return 0;
}
static const char *fk_fetch(void *c, uint64_t pa, uint32_t size, void **buf)
{
    struct fk *f = c;
    f->fetches++;
    if (pa != 0x8f0000000ull || size != AGX_AVD_FW_SIZE) return "wrong region";
    if (f->fw_mode == 1) return "MmMapIoSpaceEx refused the firmware region";
    if (f->fw_mode == 2) { *buf = NULL; return NULL; }
    *buf = malloc(size);
    memcpy(*buf, f->blob, size);
    if (f->fw_mode == 3) ((uint8_t *)*buf)[77] ^= 1;
    return NULL;
}
static void fk_free(void *c, void *b) { struct fk *f = c; f->frees++; free(b); }

TEST(probe_b0_resource_list)
{
    struct fk f;
    struct agx_avd_probe_ops ops = {&f, fk_step, fk_dsm, fk_fetch, fk_free};
    struct agx_avd_probe r;
    struct agx_avd_crs_item it[16];
    unsigned n;
    uint8_t *real = malloc(AGX_AVD_FW_SIZE + 1);
    size_t got = 0;
    FILE *fp = fopen("./scratch/avd-re/fw/avdM3-hibiscus.bin", "rb");
    if (fp) { got = fread(real, 1, AGX_AVD_FW_SIZE + 1, fp); fclose(fp); }
    /* the hardware list of agx-int-125 / B0: GPU window, IRQ 140-142, 148, 150-152, AVD whole, dart (inside it), DKEY */
    n = crs_b0(it, 0, 1);
    memset(&f, 0, sizeof(f));
    f.blob = got == AGX_AVD_FW_SIZE ? real : calloc(1, AGX_AVD_FW_SIZE);
    if (got != AGX_AVD_FW_SIZE) { put32(f.blob, 0x10012000u); put32(f.blob + 4, 0x275u); }
    agx_avd_sha256(f.blob, AGX_AVD_FW_SIZE, f.digest);
    if (got == AGX_AVD_FW_SIZE) {
        CHECK(agx_avd_probe(&ops, it, n, &r) == 1); /* the real blob: node 1 reported */
        CHECK(r.step == NULL && r.fw != NULL && r.crs.nirq == 7 && r.crs.vectors_match && !r.crs.split);
        fk_free(&f, r.fw);
    }
    /* a blob that is not on the allowlist: "fw-check", the copy is freed */
    memset(f.last, 0, sizeof(f.last)); f.frees = 0;
    { uint8_t *odd = calloc(1, AGX_AVD_FW_SIZE); uint8_t *keep = f.blob;
      put32(odd, 0x10012000u); put32(odd + 4, 0x275u); odd[9] = 1;
      f.blob = odd; agx_avd_sha256(odd, AGX_AVD_FW_SIZE, f.digest);
      CHECK(agx_avd_probe(&ops, it, n, &r) == 0 && r.step && !strcmp(r.step, "fw-check") && r.fw == NULL && f.frees == 1);
      f.blob = keep; free(odd); agx_avd_sha256(f.blob, AGX_AVD_FW_SIZE, f.digest); }
    /* no _DSM(4) record on the image: both argument forms tried, step "dsm", the mapper never called */
    f.dsm_mode = 1; f.dsm_calls = 0; f.fetches = 0;
    CHECK(agx_avd_probe(&ops, it, n, &r) == 0 && !strcmp(r.step, "dsm") && f.dsm_calls == 2 && f.fetches == 0 && (uint32_t)r.status == 0xC0000001u);
    /* a success status with an empty buffer (short / zero reply) */
    f.dsm_mode = 2;
    CHECK(agx_avd_probe(&ops, it, n, &r) == 0 && !strcmp(r.step, "dsm") && r.why && f.fetches == 0);
    /* a Length that lies */
    f.dsm_mode = 4;
    CHECK(agx_avd_probe(&ops, it, n, &r) == 0 && !strcmp(r.step, "dsm") && f.fetches == 0);
    /* the 4-argument form fails, the 3-argument form answers */
    f.dsm_mode = 3; f.dsm_calls = 0; f.fw_mode = 1;
    CHECK(agx_avd_probe(&ops, it, n, &r) == 0 && f.dsm_calls == 2 && !strcmp(r.step, "fw-map")); /* ... and the firmware region is then unmappable */
    f.dsm_mode = 0;
    /* unmappable firmware pages / a mapper that returns no buffer / wrong bytes */
    f.fw_mode = 1;
    CHECK(agx_avd_probe(&ops, it, n, &r) == 0 && !strcmp(r.step, "fw-map") && r.fw == NULL);
    f.fw_mode = 2;
    CHECK(agx_avd_probe(&ops, it, n, &r) == 0 && !strcmp(r.step, "fw-map") && r.fw == NULL);
    f.fw_mode = 3; f.frees = 0;
    CHECK(agx_avd_probe(&ops, it, n, &r) == 0 && !strcmp(r.step, "fw-check") && f.frees == 1);
    f.fw_mode = 0;
    /* missing IRQs: only the GPU lines, then 5 lines; step "crs", the mapper never called */
    f.fetches = 0;
    n = 0;
    it[n++] = (struct agx_avd_crs_item){AGX_AVD_CRS_MEMORY, 0x2300000000ull, 0x3fdc000ull, 0};
    for (unsigned i = 0; i < 3; i++) it[n++] = (struct agx_avd_crs_item){AGX_AVD_CRS_INTERRUPT, 0, 0, 140 + i};
    CHECK(agx_avd_probe(&ops, it, n, &r) == 0 && !strcmp(r.step, "crs") && f.fetches == 0);
    n = crs_b0(it, 0, 0); n -= 2; /* AVD windows gone */
    CHECK(agx_avd_probe(&ops, it, n, &r) == 0 && !strcmp(r.step, "crs"));
    CHECK(agx_avd_probe(&ops, it, 0, &r) == 0 && !strcmp(r.step, "crs")); /* an empty list */
    /* no firmware this boot: the record has fw_size 0 */
    { uint8_t p[120]; (void)p; }
    /* every step is announced before it runs */
    n = crs_b0(it, 0, 1); f.steps = 0;
    (void)agx_avd_probe(&ops, it, n, &r);
    CHECK(f.steps >= 4 && !strcmp(f.last, "fw-check"));
    /* a missing ops table and a NULL result never dereference */
    CHECK(agx_avd_probe(NULL, it, n, &r) == 0 && r.step != NULL);
    CHECK(agx_avd_probe(&ops, it, n, NULL) == 0);
    if (f.blob != real) free(f.blob);
    free(real);
}

TEST(power_state_machine)
{
    struct agx_avd_pm pm;
    agx_avd_pm_init(&pm, 0);
    CHECK_EQ(pm.idle_ms, AGX_AVD_IDLE_MS);
    CHECK_EQ(agx_avd_pm_sleep_ms(&pm, 0, 1), 0xffffffffu);           /* off and idle: sleep until work */
    CHECK_EQ(agx_avd_pm_work(&pm), AGX_AVD_ACT_POWER_ON);             /* the first job powers on */
    agx_avd_pm_powered(&pm, 1, 1000);
    CHECK_EQ(pm.st, AGX_AVD_PW_ON);
    CHECK_EQ(agx_avd_pm_work(&pm), AGX_AVD_ACT_NONE);
    agx_avd_pm_done(&pm, 1100, 0);
    CHECK_EQ(agx_avd_pm_tick(&pm, 1100 + 2499, 1), AGX_AVD_ACT_NONE);
    CHECK_EQ(agx_avd_pm_tick(&pm, 1100 + 2500, 0), AGX_AVD_ACT_NONE); /* work queued: never off */
    CHECK_EQ(agx_avd_pm_tick(&pm, 1100 + 2500, 1), AGX_AVD_ACT_POWER_OFF);
    CHECK_EQ(agx_avd_pm_sleep_ms(&pm, 1200, 1), 2400);
    CHECK_EQ(agx_avd_pm_sleep_ms(&pm, 1200, 0), 0);
    agx_avd_pm_off(&pm);
    CHECK(pm.st == AGX_AVD_PW_OFF && pm.on_n == 1 && pm.off_n == 1);
    /* a hard failure inside a job: the core restored power itself */
    agx_avd_pm_powered(&pm, 1, 5000);
    agx_avd_pm_done(&pm, 5100, 1);
    CHECK(pm.st == AGX_AVD_PW_OFF && pm.off_n == 2);
    /* three failed power-ons latch FAILED: jobs are refused without hardware access; a success in between resets the streak */
    agx_avd_pm_powered(&pm, 0, 0);
    agx_avd_pm_powered(&pm, 0, 0);
    CHECK_EQ(agx_avd_pm_work(&pm), AGX_AVD_ACT_POWER_ON);
    agx_avd_pm_powered(&pm, 1, 0);
    CHECK_EQ(pm.fail_streak, 0);
    agx_avd_pm_off(&pm);
    agx_avd_pm_powered(&pm, 0, 0); agx_avd_pm_powered(&pm, 0, 0); agx_avd_pm_powered(&pm, 0, 0);
    CHECK(pm.st == AGX_AVD_PW_FAILED && agx_avd_pm_work(&pm) == AGX_AVD_ACT_REFUSE);
    agx_avd_pm_off(&pm);
    CHECK_EQ(pm.st, AGX_AVD_PW_FAILED);
}

TEST(queue_fences_preempt_reset)
{
    struct agx_avd_q q;
    struct agx_avd_req r, out[8];
    _Bool wait;
    unsigned n;
    uint32_t ab;
    agx_avd_q_init(&q);
    CHECK_EQ(agx_avd_q_push(&q, 5, AGX_AVD_K_NOP, NULL, 0), 0);
    CHECK_EQ(agx_avd_q_push(&q, 5, AGX_AVD_K_NOP, NULL, 0), -2); /* not above the last submitted */
    CHECK_EQ(agx_avd_q_push(&q, 6, AGX_AVD_K_NOP, NULL, 0), 0);
    CHECK_EQ(agx_avd_q_push(&q, 7, AGX_AVD_K_SELFTEST, NULL, 0), 0);
    CHECK(agx_avd_q_take(&q, &r) && r.fence == 5);
    CHECK(!agx_avd_q_take(&q, &r)); /* one job in the engine at a time (B1: one in the M3) */
    /* preempt while 5 runs: 6 and 7 are dropped, submitted falls back to 5, the report waits for 5 */
    n = agx_avd_q_preempt(&q, out, 8, &wait);
    CHECK(n == 2 && out[0].fence == 6 && out[1].fence == 7 && wait && q.submitted == 5);
    agx_avd_q_done(&q);
    CHECK_EQ(q.completed, 5);
    /* dxgkrnl resubmits 6 and 7: in order again */
    CHECK_EQ(agx_avd_q_push(&q, 6, AGX_AVD_K_NOP, NULL, 0), 0);
    CHECK_EQ(agx_avd_q_push(&q, 7, AGX_AVD_K_NOP, NULL, 0), 0);
    n = agx_avd_q_preempt(&q, out, 8, &wait);
    CHECK(n == 2 && !wait && q.submitted == 5);
    /* reset with one running and two queued: all aborted, LastAbortedFenceId = last submitted */
    agx_avd_q_push(&q, 6, AGX_AVD_K_NOP, NULL, 0);
    agx_avd_q_push(&q, 7, AGX_AVD_K_NOP, NULL, 0);
    agx_avd_q_push(&q, 8, AGX_AVD_K_NOP, NULL, 0);
    CHECK(agx_avd_q_take(&q, &r) && r.fence == 6);
    ab = agx_avd_q_reset(&q, out, 8, &n);
    CHECK(ab == 8 && n == 3 && out[0].fence == 6 && out[0].kind == 0xffffffffu && out[1].fence == 7 && q.completed == 8 && !q.run_valid && q.n == 0);
    agx_avd_q_done(&q); /* the worker's late done of the aborted job changes nothing */
    CHECK_EQ(q.completed, 8);
    /* nothing pending: LastAbortedFenceId = last completed */
    ab = agx_avd_q_reset(&q, out, 8, &n);
    CHECK(ab == 8 && n == 0);
    /* full */
    for (n = 0; n < AGX_AVD_Q_MAX; n++) CHECK_EQ(agx_avd_q_push(&q, 100 + n, 0, NULL, 0), 0);
    CHECK_EQ(agx_avd_q_push(&q, 1000, 0, NULL, 0), -1);
    /* 32-bit wrap of the fence id */
    agx_avd_q_init(&q);
    CHECK_EQ(agx_avd_q_push(&q, 0xfffffffeu, 0, NULL, 0), 0);
    CHECK_EQ(agx_avd_q_push(&q, 1, 0, NULL, 0), 0);
}

/* AVD.md "B2 fix 2" (agx-int-131 HW: one node-1 job, PreemptCommand at once, the worker in the cold power-on, TDR + ResetEngine 7 s later) */
TEST(queue_preempt_before_hardware_drops_running)
{
    struct agx_avd_q q;
    struct agx_avd_req r, out[8];
    _Bool wait;
    unsigned n;
    agx_avd_q_init(&q);
    CHECK_EQ(agx_avd_q_push(&q, 2, AGX_AVD_K_DECODE, NULL, 0), 0);
    CHECK(agx_avd_q_take(&q, &r) && r.fence == 2);
    n = agx_avd_q_preempt(&q, out, 8, &wait);
    CHECK(n == 0 && wait);
    CHECK(agx_avd_q_drop_running(&q));          /* still before the M3: dropped, the preemption completes now */
    CHECK(!q.run_valid && q.submitted == 0 && q.completed == 0);
    CHECK(!agx_avd_q_drop_running(&q));
    agx_avd_q_done(&q);                         /* the worker's late done is a no-op */
    CHECK_EQ(q.completed, 0);
    CHECK_EQ(agx_avd_q_push(&q, 2, AGX_AVD_K_DECODE, NULL, 0), 0); /* dxgkrnl resubmits fence 2 */
    CHECK(agx_avd_q_take(&q, &r) && r.fence == 2);
    agx_avd_q_done(&q);
    CHECK_EQ(q.completed, 2);
    /* with history: 3 running, 4 queued, preempt: 4 dropped, 3 dropped, resubmission 3 and 4 accepted */
    agx_avd_q_push(&q, 3, AGX_AVD_K_DECODE, NULL, 0);
    agx_avd_q_push(&q, 4, AGX_AVD_K_DECODE, NULL, 0);
    CHECK(agx_avd_q_take(&q, &r) && r.fence == 3);
    n = agx_avd_q_preempt(&q, out, 8, &wait);
    CHECK(n == 1 && out[0].fence == 4 && wait && q.submitted == 3);
    CHECK(agx_avd_q_drop_running(&q) && q.submitted == 2);
    CHECK_EQ(agx_avd_q_push(&q, 3, AGX_AVD_K_DECODE, NULL, 0), 0);
    CHECK_EQ(agx_avd_q_push(&q, 4, AGX_AVD_K_DECODE, NULL, 0), 0);
}

TEST(job_abi)
{
    struct agx_avd_job j;
    uint32_t why;
    CHECK_EQ(agx_avd_job_kind(NULL, 0, &why), AGX_AVD_K_NOP);
    memset(&j, 0, sizeof(j));
    j.magic = AGX_AVD_JOB_MAGIC; j.version = 1; j.size = sizeof(j); j.codec = AGX_AVD_CODEC_NOP;
    CHECK_EQ(agx_avd_job_kind(&j, sizeof(j), &why), AGX_AVD_K_NOP);
    j.codec = AGX_AVD_CODEC_H264;
    CHECK_EQ(agx_avd_job_kind(&j, sizeof(j), &why), AGX_AVD_K_DECODE); /* B1 part 2: the H.264 job goes to the worker (layout + fp checks there) */
    j.codec = AGX_AVD_CODEC_VP9;
    CHECK(agx_avd_job_kind(&j, sizeof(j), &why) < 0 && why == AGX_AVD_JOB_E_CODEC_LATER);
    j.codec = 9;
    CHECK(agx_avd_job_kind(&j, sizeof(j), &why) < 0 && why == AGX_AVD_JOB_E_CODEC);
    j.codec = 0; j.size = 64;
    CHECK(agx_avd_job_kind(&j, sizeof(j), &why) < 0 && why == AGX_AVD_JOB_E_SIZE);
    j.size = sizeof(j); j.magic = 0x4a445641u; /* avdkmd's 'AVDJ' A3 input is not a job */
    CHECK(agx_avd_job_kind(&j, sizeof(j), &why) < 0 && why == AGX_AVD_JOB_E_MAGIC);
    CHECK(agx_avd_job_kind(&j, 8, &why) < 0 && why == AGX_AVD_JOB_E_SHORT);
    CHECK(strcmp(agx_avd_job_why_str(AGX_AVD_JOB_E_NO_MIRROR), "?") != 0);
}

static void setpath(uint16_t *d, const char *s) { while (*s) *d++ = (uint16_t)*s++; *d = 0; }

TEST(escape_envelope)
{
    static struct agx_avd_esc e;
    struct { uint32_t magic, version, flags, timeout_ms; uint64_t dva_base; uint32_t nframes, nslots, out_size, ref_dump; } seq_in = {0};
    memset(&e, 0, sizeof(e));
    e.magic = AGX_AVD_ESC_MAGIC; e.version = 1; e.op = AGX_AVD_ESC_OP_STATUS;
    CHECK(agx_avd_esc_check(&e, sizeof(e)) == NULL);
    CHECK(agx_avd_esc_check(&e, sizeof(e) - 1) != NULL);
    e.op = AGX_AVD_ESC_OP_IOCTL; e.ioctl = 0x220000u + (0x809u << 2) + 2u; /* IOCTL_AVD_DECODE_SEQ */
    CHECK(agx_avd_esc_check(&e, sizeof(e)) != NULL); /* paths missing */
    setpath(e.in_path, "C:\\avd\\job.bin"); setpath(e.out_path, "C:\\avd\\out.bin"); e.in_bytes = 4096;
    CHECK(agx_avd_esc_check(&e, sizeof(e)) == NULL);
    e.in_path[AGX_AVD_ESC_PATH - 1] = 'x'; memset(e.in_path, 'a', sizeof(e.in_path)); /* no NUL */
    CHECK(agx_avd_esc_check(&e, sizeof(e)) != NULL);
    setpath(e.in_path, "C:\\avd\\job.bin");
    e.in_bytes = 0; CHECK(agx_avd_esc_check(&e, sizeof(e)) != NULL); e.in_bytes = 4096;
    e.ioctl = 0x220000u + (0x800u << 2); /* POWER_READ: a step, no input file */
    e.in_path[0] = 0;
    CHECK(agx_avd_esc_check(&e, sizeof(e)) == NULL);
    e.ioctl = 0x12345; CHECK(agx_avd_esc_check(&e, sizeof(e)) != NULL);
    e.op = 99; CHECK(agx_avd_esc_check(&e, sizeof(e)) != NULL);
    e.op = AGX_AVD_ESC_OP_POWER_ON; e.magic = 0; CHECK(agx_avd_esc_check(&e, sizeof(e)) != NULL);
    /* output size from the decode-seq header */
    seq_in.nframes = 5; seq_in.out_size = 41472; seq_in.ref_dump = 46080;
    CHECK(agx_avd_esc_out_bytes(0x220000u + (0x809u << 2) + 2u, &seq_in, 4096) > 5ull * (41472 + 46080));
    seq_in.nframes = 65;
    CHECK_EQ(agx_avd_esc_out_bytes(0x220000u + (0x809u << 2) + 2u, &seq_in, 4096), 0);
    CHECK(agx_avd_esc_out_bytes(0x220000u + (0x800u << 2), NULL, 0) > 0);
    CHECK_EQ(agx_avd_esc_out_bytes(0x12345, &seq_in, 4096), 0);
}

/* text guard: the WDDM glue routes node 1 and keeps node 0 untouched (agx_wddm.c is too OS-bound to link here) */
static char *slurp(const char *p)
{
    FILE *f = fopen(p, "rb");
    long n;
    char *b;
    if (!f) return NULL;
    fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET);
    b = calloc(1, (size_t)n + 1);
    if (fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); b = NULL; }
    fclose(f);
    return b;
}

TEST(wddm_node1_routing_text)
{
    char *w = slurp(AGX_CORE_DIR "/../wddm/agx_wddm.c"), *g = slurp(AGX_CORE_DIR "/../wddm/agx_wavd.c");
    CHECK(w != NULL && g != NULL);
    if (!w || !g) return;
    CHECK(strstr(w, "NbAsymetricProcessingNodes = agx_wavd_node_count(") != NULL);
    CHECK(strstr(w, "agx_wavd_node_metadata(") != NULL);                     /* GetNodeMetadata node 1 = VIDEO_DECODE */
    CHECK(strstr(w, "pCreateContext->NodeOrdinal == AGX_AVD_NODE") != NULL); /* node-1 contexts take no render slot */
    CHECK(strstr(w, "agx_wavd_submit(") != NULL);
    CHECK(strstr(w, "agx_wavd_preempt(") != NULL);
    CHECK(strstr(w, "agx_wavd_reset_engine(") != NULL);
    CHECK(strstr(w, "agx_wavd_engine_status(") != NULL);
    CHECK(strstr(w, "agx_wavd_current_fence(") != NULL);
    CHECK(strstr(w, "agx_wavd_isr(") != NULL && strstr(w, "agx_wavd_dpc(") != NULL);
    CHECK(strstr(w, "agx_wavd_escape(") != NULL);
    CHECK(strstr(g, "DXGK_ENGINE_TYPE_VIDEO_DECODE") != NULL);
    CHECK(strstr(g, "DependentNodeOrdinalMask") == NULL); /* the dependent group stays 1 << node in agx_wddm.c: AVD and 3D reset independently */
    free(w); free(g);
}

TEST(wavd_preempt_power_on_text)
{
    char *g = slurp(AGX_CORE_DIR "/../wddm/agx_wavd.c");
    CHECK(g != NULL);
    if (!g) return;
    CHECK(strstr(g, "if (wait && !w->run_on_hw && agx_avd_q_drop_running(&w->q))") != NULL); /* preempt before the M3 answers at once */
    CHECK(strstr(g, "dropped = gen != w->gen;") != NULL);                                   /* the worker does not run a dropped job */
    CHECK(strstr(g, "w->running && w->run_on_hw && wavd_now_ms()") != NULL);                /* a cold power-on is not a hang */
    CHECK(strstr(g, "InterlockedExchange(&w->warm_req, 1)") != NULL);                       /* power-on at the first user context */
    free(g);
}

/* AVDDDI-REVIEW: a queue drop under w->lock (preempt / reset / stop) must not take w->lock again when it drops the process mirror's last reference
 * (spin-lock recursion at DISPATCH). Every wavd_free_req between KeAcquireSpinLock(&w->lock and the next KeReleaseSpinLock(&w->lock passes TRUE. */
TEST(wavd_free_req_under_lock_text)
{
    char *g = slurp(AGX_CORE_DIR "/../wddm/agx_wavd.c"), *p;
    int locked = 0, n_locked = 0, bad = 0;
    CHECK(g != NULL);
    if (!g) return;
    for (p = g; *p; p++) {
        if (!strncmp(p, "KeAcquireSpinLock(&w->lock", 26))
            locked = 1;
        else if (!strncmp(p, "KeReleaseSpinLock(&w->lock", 26))
            locked = 0;
        else if (locked && !strncmp(p, "wavd_free_req(", 14)) {
            const char *e = strchr(p, ')');
            n_locked++;
            if (!e || e - p < 6 || strncmp(e - 4, "TRUE", 4))
                bad++;
        } else if (locked && !strncmp(p, "wavd_proc_put(", 14))
            bad++;
    }
    CHECK(n_locked == 3); /* stop, preempt, abort_all */
    CHECK(bad == 0);
    CHECK(strstr(g, "static void wavd_proc_put_locked(struct agx_wavd *w, struct wavd_proc *pr)\n{\n    if (InterlockedDecrement(&pr->ref) != 0)\n        return;\n    wavd_proc_zombie_locked(w, pr);") != NULL);
    free(g);
}

/* ---- B1 part 2: the dart-avd0 mirror (win/gpu/agxkmd/avd/agx_avd_mirror.c, agx_avd_vmfind.c) ---- */
#include "../../win/gpu/agxkmd/avd/agx_avd_mirror.h"
#include "agx_m2.h"

struct mt_mem { uint64_t next_pa; unsigned live, allocs, fail_after; };
static uint64_t *mt_tbl_alloc(void *c, uint64_t *pa)
{
    struct mt_mem *m = c;
    uint64_t *p;
    if (m->fail_after && m->allocs >= m->fail_after)
        return NULL;
    m->allocs++;
    p = aligned_alloc(0x4000, 0x4000);
    memset(p, 0, 0x4000);
    *pa = m->next_pa ? m->next_pa : 0x800000000ull;
    m->next_pa = *pa + 0x4000;
    m->live++;
    return p;
}
static void mt_tbl_free(void *c, uint64_t *va, uint64_t pa) { (void)pa; ((struct mt_mem *)c)->live--; free(va); }
static void *mt_mem_alloc(void *c, size_t n) { (void)c; return calloc(1, n); }
static void mt_mem_free(void *c, void *p, size_t n) { (void)c; (void)n; free(p); }

static void *vm_alloc(void *c, size_t n) { (void)c; return malloc(n); }
static void vm_free(void *c, void *p, size_t n) { (void)c; (void)n; free(p); }

TEST(mirror_tree_set_get_unmap)
{
    struct mt_mem mm = {0};
    struct agx_avd_mops ops = {&mm, mt_tbl_alloc, mt_tbl_free, mt_mem_alloc, mt_mem_free};
    struct agx_avd_mtree t;
    uint64_t pa;
    int ch = 0;
    CHECK_EQ(agx_avd_mt_init(&t, &ops), 0);
    CHECK_EQ(t.ntables, 1u);
    CHECK((agx_avd_mt_ttbr(&t) & 1u) && (((uint64_t)agx_avd_mt_ttbr(&t) >> 2) << 14) == 0x800000000ull);
    CHECK_EQ(agx_avd_mt_set(&t, 0x1000004000ull, 0x2000000000ull, &ch), 0);
    CHECK(ch == 0 && t.npages == 1 && t.ntables == 3);                         /* root + level 1 + leaf */
    CHECK(agx_avd_mt_get(&t, 0x1000004abcull, &pa) == 0 && pa == 0x2000000abcull);
    CHECK(agx_avd_mt_get(&t, 0x1000008000ull, &pa) != 0);
    CHECK_EQ(agx_avd_mt_set(&t, 0x1000004000ull, 0x2000000000ull, &ch), 0);     /* same mapping again: nothing changes */
    CHECK(ch == 0 && t.n_replace == 0);
    CHECK_EQ(agx_avd_mt_set(&t, 0x1000004000ull, 0x2000008000ull, &ch), 0);     /* replaced: flush needed */
    CHECK(ch == 1 && t.n_replace == 1 && t.npages == 1);
    ch = 0;
    CHECK_EQ(agx_avd_mt_set(&t, 0x1000004000ull, AGX_AVD_MT_NONE, &ch), 0);
    CHECK(ch == 1 && t.npages == 0 && agx_avd_mt_get(&t, 0x1000004000ull, &pa) != 0);
    ch = 0;
    CHECK_EQ(agx_avd_mt_set(&t, 0x3000000000ull, AGX_AVD_MT_NONE, &ch), 0);     /* unmap where no table exists: no table made */
    CHECK(ch == 0 && t.ntables == 3);
    CHECK_EQ(agx_avd_mt_set(&t, 0x1000002000ull, 0x2000000000ull, &ch), -1);   /* not 16 KiB aligned */
    CHECK_EQ(agx_avd_mt_set(&t, 1ull << 42, 0x2000000000ull, &ch), -1);        /* beyond 42 bits */
    CHECK_EQ(agx_avd_mt_set(&t, 0x3ffffffc000ull, 0x2000000000ull, &ch), 0);   /* the top page of the 42-bit space: root entry 63 */
    CHECK(agx_avd_mt_get(&t, 0x3ffffffc010ull, &pa) == 0 && pa == 0x2000000010ull);
    /* the leaf entry format the DART walks: PA[41:14] in bits 37:10, subpage end 0xfff, valid; table pointer PA[41:14] in 37:10 */
    {
        const uint64_t *root = t.root.va, *l1 = t.l1[63].t.va, *lf = t.l1[63].leaf[2047].va;
        CHECK(root[63] == ((t.l1[63].t.pa >> 14) << 10 | 1) && l1[2047] == ((t.l1[63].leaf[2047].pa >> 14) << 10 | 1));
        CHECK(lf[2047] == ((0xfffull << 40) | ((0x2000000000ull >> 14) << 10) | 1));
    }
    /* out of table memory: refused, nothing half-mapped */
    mm.fail_after = mm.allocs;
    CHECK_EQ(agx_avd_mt_set(&t, 0x2000000000ull, 0x2000000000ull, &ch), -2);
    CHECK(agx_avd_mt_get(&t, 0x2000000000ull, &pa) != 0 && t.n_nomem == 1);
    mm.fail_after = 0;
    agx_avd_mt_fini(&t);
    CHECK_EQ(mm.live, 0u);
}

/* brute force: what the mirror must hold for page p given the extents */
static int mt_expect(const struct agx_vmap *vm, uint64_t p, uint64_t *pa)
{
    for (unsigned i = 0; i < vm->n; i++) {
        const struct agx_vmap_ext *e = &vm->e[i];
        if (p >= e->va && p + 0x4000 <= e->va + e->bytes && !((e->pa + (p - e->va)) & 0x3fff)) {
            *pa = e->pa + (p - e->va);
            return !(p >= AGX_AVD_KVA_BASE && p < AGX_AVD_KVA_BASE + AGX_AVD_KVA_SIZE);
        }
    }
    return 0;
}

TEST(mirror_sync_follows_update_page_table)
{
    struct mt_mem mm = {0};
    struct agx_avd_mops ops = {&mm, mt_tbl_alloc, mt_tbl_free, mt_mem_alloc, mt_mem_free};
    struct agx_vmap_alloc al = {vm_alloc, vm_free, NULL};
    struct agx_vmap vm;
    struct agx_avd_mtree t;
    uint64_t pa, seed = 12345;
    unsigned bad = 0, steps, flushes = 0, removes = 0;
    int ch;
    const uint64_t base = 0x1000000000ull, win = 0x4000000ull; /* 64 MiB window: two leaf tables */
    agx_vmap_init_grow(&vm, &al);
    CHECK_EQ(agx_avd_mt_init(&t, &ops), 0);
    /* partial / misaligned cases first */
    CHECK_EQ(agx_vmap_add(&vm, base, 0x4000000000ull, 0x3000), AGX_OK);        /* 12 KiB: the 16 KiB page is only partly backed */
    ch = 0;
    CHECK_EQ(agx_avd_mt_sync(&t, base, 0x3000, agx_avd_vmap_find, &vm, &ch), 0);
    CHECK(agx_avd_mt_get(&t, base, &pa) != 0 && t.n_part == 1);
    CHECK_EQ(agx_vmap_add(&vm, base + 0x3000, 0x4000003000ull, 0x1000), AGX_OK); /* now continuous in va and pa: merged into one 16 KiB extent */
    CHECK_EQ(agx_avd_mt_sync(&t, base + 0x3000, 0x1000, agx_avd_vmap_find, &vm, &ch), 0);
    CHECK(agx_avd_mt_get(&t, base + 0x10, &pa) == 0 && pa == 0x4000000010ull);
    CHECK_EQ(agx_vmap_add(&vm, base + 0x4000, 0x4000101000ull, 0x8000), AGX_OK); /* PA not 16 KiB aligned: not mirrored (the UAT refuses it too) */
    CHECK_EQ(agx_avd_mt_sync(&t, base + 0x4000, 0x8000, agx_avd_vmap_find, &vm, &ch), 0);
    CHECK(agx_avd_mt_get(&t, base + 0x4000, &pa) != 0 && agx_avd_mt_get(&t, base + 0x8000, &pa) != 0);
    /* an extent over the kernel range is never mirrored there */
    CHECK_EQ(agx_vmap_add(&vm, AGX_AVD_KVA_BASE - 0x4000, 0x5000000000ull, 0x10000), AGX_OK);
    CHECK_EQ(agx_avd_mt_sync(&t, AGX_AVD_KVA_BASE - 0x4000, 0x10000, agx_avd_vmap_find, &vm, &ch), 0);
    CHECK(agx_avd_mt_get(&t, AGX_AVD_KVA_BASE - 0x4000, &pa) == 0 && agx_avd_mt_get(&t, AGX_AVD_KVA_BASE, &pa) != 0);
    CHECK_EQ(agx_vmap_remove(&vm, AGX_AVD_KVA_BASE - 0x4000, 0x10000), AGX_OK);
    CHECK_EQ(agx_avd_mt_sync(&t, AGX_AVD_KVA_BASE - 0x4000, 0x10000, agx_avd_vmap_find, &vm, &ch), 0);
    agx_vmap_remove(&vm, base, win);
    ch = 0;
    CHECK_EQ(agx_avd_mt_sync(&t, base, win, agx_avd_vmap_find, &vm, &ch), 0);
    CHECK(ch == 1 && t.npages == 0);
    /* random map / unmap / remap sequence (64 KiB-page style and 4 KiB runs), sync of exactly the touched range each time, then compare every page */
    for (steps = 0; steps < 600; steps++) {
        uint64_t va, bytes, p;
        seed = seed * 6364136223846793005ull + 1442695040888963407ull;
        va = base + ((seed >> 20) % (win / 0x1000)) * 0x1000;
        bytes = (((seed >> 44) % 48) + 1) * 0x1000;
        if (va + bytes > base + win)
            bytes = base + win - va;
        ch = 0;
        if ((seed >> 10) % 3 == 0) {
            (void)agx_vmap_remove(&vm, va, bytes);
            removes++;
        } else {
            uint64_t ppa = 0x6000000000ull + ((seed >> 30) % 4096) * 0x1000;
            (void)agx_vmap_remove(&vm, va, bytes); /* a replace, as agx_xl_apply does */
            (void)agx_vmap_add(&vm, va, ppa, bytes);
        }
        CHECK_EQ(agx_avd_mt_sync(&t, va, bytes, agx_avd_vmap_find, &vm, &ch), 0);
        flushes += ch ? 1u : 0u;
        for (p = base; p < base + win; p += 0x4000) {
            uint64_t want = 0, got = 0;
            int w = mt_expect(&vm, p, &want), g = agx_avd_mt_get(&t, p, &got) == 0;
            if (w != g || (w && want != got))
                bad++;
        }
    }
    CHECK_EQ(bad, 0u);
    CHECK(flushes > 0 && removes > 0 && t.npages > 0);
    agx_avd_mt_fini(&t);
    agx_vmap_fini(&vm);
    CHECK_EQ(mm.live, 0u);
}

TEST(mirror_job_layout_and_status)
{
    uint8_t b[AGX_AVD_H264_BYTES(2, 1, 1)];
    struct agx_avd_h264_view v;
    struct agx_avd_status st;
    uint32_t reply[20] = {0};
    const uint32_t len = sizeof(b);
    memset(b, 0, sizeof(b));
    put32(b, AGX_AVD_JOB_MAGIC); put32(b + 4, 1); put32(b + 8, len); put32(b + 12, AGX_AVD_CODEC_H264);
    put32(b + 32, AGX_AVD_H264_HEAD); put32(b + 36, 1); put32(b + 40, 1); put32(b + 44, 2);
    put64(b + 48, 0x1000000000ull); put32(b + 56, 0x1000); put64(b + 64, 0x1000000ff0ull - 0x30);
    put64(b + 96, 0x2000000000ull); put32(b + 104, 0x4000); put32(b + 108, AGX_AVD_RANGE_BEFORE);
    put64(b + 112, 0x2000004000ull); put32(b + 120, 0x4000); put32(b + 124, AGX_AVD_RANGE_AFTER);
    CHECK_EQ(agx_avd_h264_parse(b, len, &v), (uint32_t)AGX_AVD_JOB_OK);
    CHECK(v.h.n_ranges == 2 && v.r[1].flags == AGX_AVD_RANGE_AFTER && v.head == b + 96 + 32 && v.slices == v.head + 0x918 && v.wu == v.slices + 0x3bc);
    CHECK_EQ(agx_avd_h264_parse(b, len - 1, &v), (uint32_t)AGX_AVD_JOB_E_SIZE);
    put32(b + 32, 0x900); CHECK_EQ(agx_avd_h264_parse(b, len, &v), (uint32_t)AGX_AVD_JOB_E_LAYOUT); put32(b + 32, AGX_AVD_H264_HEAD);
    put32(b + 36, 2); CHECK_EQ(agx_avd_h264_parse(b, len, &v), (uint32_t)AGX_AVD_JOB_E_LAYOUT); put32(b + 36, 1);   /* counts do not add up to size */
    put32(b + 60, 1); CHECK_EQ(agx_avd_h264_parse(b, len, &v), (uint32_t)AGX_AVD_JOB_E_LAYOUT); put32(b + 60, 0);   /* reserved0 */
    put32(b + 108, 4); CHECK_EQ(agx_avd_h264_parse(b, len, &v), (uint32_t)AGX_AVD_JOB_E_RANGE); put32(b + 108, 1); /* unknown range flag */
    put32(b + 56, 0); CHECK_EQ(agx_avd_h264_parse(b, len, &v), (uint32_t)AGX_AVD_JOB_E_BITSTREAM); put32(b + 56, 0x1000);
    put64(b + 64, 0x1000000ffcull); CHECK_EQ(agx_avd_h264_parse(b, len, &v), (uint32_t)AGX_AVD_JOB_E_STATUS_VA);   /* misaligned */
    put64(b + 64, 0x1000000fe0ull); CHECK_EQ(agx_avd_h264_parse(b, len, &v), (uint32_t)AGX_AVD_JOB_E_STATUS_VA);   /* crosses the page */
    put64(b + 64, AGX_AVD_KVA_FP); CHECK_EQ(agx_avd_h264_parse(b, len, &v), (uint32_t)AGX_AVD_JOB_E_STATUS_VA);    /* kernel range */
    put64(b + 64, 0);
    put32(b + 12, AGX_AVD_CODEC_VP9); CHECK_EQ(agx_avd_h264_parse(b, len, &v), (uint32_t)AGX_AVD_JOB_E_CODEC);
    CHECK(sizeof(struct agx_avd_status) == 64 && sizeof(struct agx_avd_h264) == AGX_AVD_H264_HDR_BYTES && sizeof(struct agx_avd_job) == AGX_AVD_JOB_HDR_BYTES);
    reply[6] = 0x8030000a;
    agx_avd_status_fill(&st, 3, 42, 0, 0, 0, reply, 5, 900);     CHECK(st.status == AGX_AVD_ST_OK && st.seq == 5 && st.cookie == 42 && st.decode_us == 900);
    agx_avd_status_fill(&st, 3, 42, 0, 0, 1, reply, 5, 900);     CHECK(st.status == AGX_AVD_ST_OK_INFO);
    agx_avd_status_fill(&st, 3, 42, 0, 7, 2, reply, 5, 900);     CHECK(st.status == AGX_AVD_ST_FAILED && st.err_status == 0x8030000a);
    agx_avd_status_fill(&st, 3, 42, 0, 7, 3, reply, 5, 900);     CHECK(st.status == AGX_AVD_ST_FATAL);
    agx_avd_status_fill(&st, 3, 42, 0, 7, 5, reply, 5, 900);     CHECK(st.status == AGX_AVD_ST_FATAL);
    agx_avd_status_fill(&st, 3, 42, 0, 7, 4, reply, 5, 900);     CHECK(st.status == AGX_AVD_ST_DISCARDED);
    agx_avd_status_fill(&st, 3, 42, 0, 3, 0, NULL, 5, 0);        CHECK(st.status == AGX_AVD_ST_TIMEOUT && st.ack == 0xffffffffu);
    agx_avd_status_fill(&st, 3, 42, AGX_AVD_JOB_E_VA, 0, 0, NULL, 0, 0); CHECK(st.status == AGX_AVD_ST_REFUSED && st.why == AGX_AVD_JOB_E_VA);
    agx_avd_status_fill(&st, 3, 42, 0, 12, 0, NULL, 0, 0);       CHECK(st.status == AGX_AVD_ST_HWERR && st.why == 12);
}

TEST(mirror_vmap_find)
{
    struct agx_vmap vm;
    struct agx_avd_ext e;
    uint64_t next = 0;
    agx_vmap_init(&vm);
    CHECK(agx_avd_vmap_find(&vm, 0x1000, &e, &next) == 0 && next == AGX_AVD_MT_NONE);
    CHECK_EQ(agx_vmap_add(&vm, 0x100000, 0x7000000, 0x8000), AGX_OK);
    CHECK_EQ(agx_vmap_add(&vm, 0x200000, 0x9000000, 0x4000), AGX_OK);
    CHECK(agx_avd_vmap_find(&vm, 0x1000, &e, &next) == 0 && next == 0x100000);
    CHECK(agx_avd_vmap_find(&vm, 0x107fff, &e, &next) == 1 && e.va == 0x100000 && e.pa == 0x7000000 && e.bytes == 0x8000);
    CHECK(agx_avd_vmap_find(&vm, 0x108000, &e, &next) == 0 && next == 0x200000);
    CHECK(agx_avd_vmap_find(&vm, 0x204000, &e, &next) == 0 && next == AGX_AVD_MT_NONE);
    CHECK(agx_avd_covered(agx_avd_vmap_find, &vm, 0x100000, 0x8000) && !agx_avd_covered(agx_avd_vmap_find, &vm, 0x100000, 0x8001));
    CHECK_EQ(agx_vmap_add(&vm, 0x108000, 0x1000000, 0x4000), AGX_OK); /* touches in va, not in pa: two extents, the union counts as covered */
    CHECK(agx_avd_covered(agx_avd_vmap_find, &vm, 0x104000, 0x8000));
    agx_vmap_fini(&vm);
}
