// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* dbg_pmp_m5a.c: the text of `monitor hwprobe pmp` (HWPROBE=1 builds), the M5A read-only resolver of the preloaded PMP image: the CPU_STATUS
 * word, the first header bytes and the CRC32 of the whole 1 MiB SRAM image, the candidate bootargs span and its tags, and the dart-pmp0
 * register witnesses. No DART init, no PMP start, no write call of any kind: the only accesses are the rd (guarded MMIO word) and coh
 * (guarded coherent chunk) callbacks. The reads go through dbg_mmio_read/dbg_mem_read of fake_mem.c, the same calls the monitor binding
 * makes. The fake has no unmap, so every fault test comes last, each on its own address. */
#include "dbg_test.h"
#include "dbg/dbg_guard.h"
#include "dbg/dbg_hwprobe.h"
#include "dbg/dbg_pmp_m5a.h"
#include "dbg/dbg_util.h"
#include "fake_mem.h"
#include <stdio.h>
#include <string.h>

/* the fixed experiment addresses and limits (plan 2026-11-15-pmp-m5a.md, Global Constraints) */
static void fixed_addresses(void)
{
    CHECK_EQ(DBG_PMP_M5A_SRAM_PA, 0x284500000ULL);
    CHECK_EQ(DBG_PMP_M5A_SRAM_SIZE, 0x100000u);
    CHECK_EQ(DBG_PMP_M5A_CPU_STATUS_PA, 0x284e00048ULL);
    CHECK_EQ(DBG_PMP_M5A_SPAN_OFF_PA, 0x28450022cULL);
    CHECK_EQ(DBG_PMP_M5A_SPAN_SIZE_PA, 0x284500230ULL);
    CHECK_EQ(DBG_PMP_M5A_DART_TCR_PA, 0x2841a1000ULL);
    CHECK_EQ(DBG_PMP_M5A_DART_TTBR_PA, 0x2841a1400ULL);
    CHECK_EQ(DBG_PMP_M5A_DART_PROTECT_PA, 0x2841a0200ULL);
    CHECK_EQ(DBG_PMP_M5A_DART_ENABLE_STREAMS_PA, 0x2841a0c00ULL);
    CHECK_EQ(DBG_PMP_M5A_HEAD_BYTES, 64u);
    CHECK_EQ(DBG_PMP_M5A_CRC_CHUNK, 1024u);
    CHECK_EQ(DBG_PMP_M5A_TAG_CHUNK, 512u);
    CHECK_EQ(DBG_PMP_M5A_MAX_TAGS, 64u);
    CHECK_EQ(DBG_PMP_M5A_TAG_PRINT, 16u);
}

static u32 cpu_status;
static u32 dart_tcr, dart_ttbr, dart_protect, dart_enable_streams;
static u8 sram[DBG_PMP_M5A_SRAM_SIZE];
static bool mapped;

/* a valid candidate span at SRAM +0x4000: BDID(8) DVID(4) DCAP(0), 36 bytes */
#define SPAN_OFF 0x4000u
#define SPAN_SIZE 36u

static void put_tag(u32 off, const char key[4], u32 size, const u8 *payload)
{
    u8 *p = sram + SPAN_OFF + off;

    memcpy(p, key, 4);
    p[4] = (u8)size;
    p[5] = (u8)(size >> 8);
    p[6] = (u8)(size >> 16);
    p[7] = (u8)(size >> 24);
    if (payload)
        memcpy(p + 8, payload, size);
}

static void plant(u32 span_off, u32 span_size)
{
    if (!mapped) {
        mapped = true;
        fake_mem_map(DBG_PMP_M5A_SRAM_PA, sram, sizeof sram);
        fake_mem_map(DBG_PMP_M5A_CPU_STATUS_PA, &cpu_status, 4);
        fake_mem_map(DBG_PMP_M5A_DART_TCR_PA, &dart_tcr, 4);
        fake_mem_map(DBG_PMP_M5A_DART_TTBR_PA, &dart_ttbr, 4);
        fake_mem_map(DBG_PMP_M5A_DART_PROTECT_PA, &dart_protect, 4);
        fake_mem_map(DBG_PMP_M5A_DART_ENABLE_STREAMS_PA, &dart_enable_streams, 4);
    }
    cpu_status = 0; /* the M4 witness: PMP not running */
    dart_tcr = 0x30000422;
    dart_ttbr = 0x8f000000;
    dart_protect = 0x8b000003;
    dart_enable_streams = 0x1ff;
    for (u32 i = 0; i < sizeof sram; i++)
        sram[i] = (u8)(i * 7 + 3);
    /* the span words: LE u32 at +0x22c/+0x230 */
    sram[0x22c] = (u8)span_off;
    sram[0x22d] = (u8)(span_off >> 8);
    sram[0x22e] = (u8)(span_off >> 16);
    sram[0x22f] = (u8)(span_off >> 24);
    sram[0x230] = (u8)span_size;
    sram[0x231] = (u8)(span_size >> 8);
    sram[0x232] = (u8)(span_size >> 16);
    sram[0x233] = (u8)(span_size >> 24);
}

static void plant_span(void)
{
    static const u8 bdid[8] = {0, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77};
    static const u8 dvid[4] = {0x89, 0xaa, 0xbb, 0xcc};

    plant(SPAN_OFF, SPAN_SIZE);
    put_tag(0, "BDID", 8, bdid);
    put_tag(16, "DVID", 4, dvid);
    put_tag(28, "DCAP", 0, NULL);
}

/* the same shape as the monitor binding: one guarded access of exactly width, the sticky SError flag turns a clean read into a 2 */
static int rd_mmio(void *ctx, u64 addr, u32 width, u64 *val, u64 *esr)
{
    (void)ctx;
    if (dbg_mmio_read(addr, width, val)) {
        *esr = dbg_guard_last_esr();
        return 1;
    }
    return dbg_serror_pending() ? 2 : 0;
}

/* the coherent-read side of the monitor binding: a guarded chunk read, the sticky SError flag turns a clean read into a 2 */
static int coh_mmio(void *ctx, u64 pa, void *dst, u32 len)
{
    (void)ctx;
    if (dbg_mem_read(pa, dst, len))
        return 1;
    return dbg_serror_pending() ? 2 : 0;
}

static size_t run(char *buf, size_t cap)
{
    return dbg_pmp_m5a_format(rd_mmio, coh_mmio, NULL, buf, cap);
}

TEST(pmp_m5a_fixed_addresses) { fixed_addresses(); }

static u32 want_crc(void)
{
    u32 crc = 0;

    for (u32 i = 0; i < sizeof sram; i += DBG_PMP_M5A_CRC_CHUNK)
        crc = dbg_crc32(crc, sram + i, DBG_PMP_M5A_CRC_CHUNK);
    return crc;
}

TEST(pmp_m5a_lines)
{
    static char buf[8192];
    char want[256];
    size_t n;

    plant_span();
    n = run(buf, sizeof buf);
    CHECK_EQ(n, strlen(buf));
    CHECK(strncmp(buf, "hwprobe pmp: read-only resolver, no start, no writes\n", 53) == 0);
    CHECK(strstr(buf, "hwprobe pmp cpustatus 0x284e00048 = 0x00000000\n") != NULL);
    {
        char head[2 * DBG_PMP_M5A_HEAD_BYTES + 1];

        for (u32 i = 0; i < DBG_PMP_M5A_HEAD_BYTES; i++)
            snprintf(head + 2 * i, 3, "%02x", sram[i]);
        snprintf(want, sizeof want, "hwprobe pmp head 0x284500000 = %s\n", head);
        CHECK(strstr(buf, want) != NULL);
    }
    snprintf(want, sizeof want, "hwprobe pmp crc32 = 0x%08x\n", want_crc());
    CHECK(strstr(buf, want) != NULL);
    CHECK(strstr(buf, "hwprobe pmp span off=0x00004000 size=0x00000024 ok\n") != NULL);
    CHECK(strstr(buf, "hwprobe pmp tag[0] key=BDID size=8 payload=0x0011223344556677\n") != NULL);
    CHECK(strstr(buf, "hwprobe pmp tag[1] key=DVID size=4 payload=0x89aabbcc\n") != NULL);
    CHECK(strstr(buf, "hwprobe pmp tag[2] key=DCAP size=0\n") != NULL);
    CHECK(strstr(buf, "hwprobe pmp dart tcr 0x2841a1000 = 0x30000422\n") != NULL);
    CHECK(strstr(buf, "hwprobe pmp dart ttbr 0x2841a1400 = 0x8f000000\n") != NULL);
    CHECK(strstr(buf, "hwprobe pmp dart protect 0x2841a0200 = 0x8b000003\n") != NULL);
    CHECK(strstr(buf, "hwprobe pmp dart enable_streams 0x2841a0c00 = 0x000001ff\n") != NULL);
    CHECK(strstr(buf, "refuse") == NULL && strstr(buf, "fault") == NULL && strstr(buf, "serror") == NULL);
    /* the dart lines are the four last lines */
    CHECK(strstr(buf, "enable_streams 0x2841a0c00") > strstr(buf, "protect 0x2841a0200"));
    CHECK(strlen(buf) > 0 && buf[strlen(buf) - 1] == '\n');
}

/* every access is one of the two read callbacks, in phase order, and nothing is written */
/* the walk is 1 cpustatus word, 1 head chunk, 1024 CRC chunks, 1 span read, the tag chunks and 4 dart words:
 * at most 1032 reads, so 1100 entries record them all */
struct log {
    u32 n;
    u64 addr[1100];
    u64 len[1100];
};

static void log_read(u64 addr, u64 len, void *ctx)
{
    struct log *l = ctx;

    if (l->n < 1100) {
        l->addr[l->n] = addr;
        l->len[l->n] = len;
    }
    l->n++;
}

TEST(pmp_m5a_reads_only_and_order)
{
    static char buf[8192];
    u64 w0 = fake_mem_writes;
    struct log l;
    u8 sram_before[0x300], cpu_before[4];
    u32 i;

    memset(&l, 0, sizeof l);
    plant_span();
    memcpy(sram_before, sram, sizeof sram_before);
    memcpy(cpu_before, &cpu_status, 4);
    fake_mem_read_hook(log_read, &l);
    run(buf, sizeof buf);
    fake_mem_read_hook(NULL, NULL);

    CHECK_EQ(fake_mem_writes, w0); /* the resolver has no write callback at all */
    CHECK_MEM(sram, sram_before, sizeof sram_before);
    CHECK_MEM(&cpu_status, cpu_before, 4);
    /* 1 cpustatus word, 1 head chunk, the 1 MiB image in CRC chunks, 1 span read, 1 tag chunk, 4 dart words */
    CHECK_EQ(l.n, 1 + 1 + DBG_PMP_M5A_SRAM_SIZE / DBG_PMP_M5A_CRC_CHUNK + 1 + 1 + 4);
    if (l.n == 1 + 1 + DBG_PMP_M5A_SRAM_SIZE / DBG_PMP_M5A_CRC_CHUNK + 1 + 1 + 4) {
        CHECK_EQ(l.addr[0], DBG_PMP_M5A_CPU_STATUS_PA);
        CHECK_EQ(l.len[0], 4);
        CHECK_EQ(l.addr[1], DBG_PMP_M5A_SRAM_PA);
        CHECK_EQ(l.len[1], DBG_PMP_M5A_HEAD_BYTES);
        /* the CRC chunks step the whole region; the log records only the first 700 reads, so the ends are
         * checked instead of every chunk (the hook count above is the exact total) */
        CHECK_EQ(l.addr[2], DBG_PMP_M5A_SRAM_PA);
        CHECK_EQ(l.len[2], DBG_PMP_M5A_CRC_CHUNK);
        CHECK_EQ(l.addr[258], DBG_PMP_M5A_SRAM_PA + 256ULL * DBG_PMP_M5A_CRC_CHUNK);
        CHECK_EQ(l.len[258], DBG_PMP_M5A_CRC_CHUNK);
        i = 2 + DBG_PMP_M5A_SRAM_SIZE / DBG_PMP_M5A_CRC_CHUNK;
        CHECK_EQ(l.addr[i], DBG_PMP_M5A_SPAN_OFF_PA);
        CHECK_EQ(l.len[i], 8);
        i++;
        CHECK_EQ(l.addr[i], DBG_PMP_M5A_SRAM_PA + SPAN_OFF);
        CHECK_EQ(l.len[i], SPAN_SIZE); /* the chunk is the span remainder, never read past the span */
        i++;
        CHECK_EQ(l.addr[i], DBG_PMP_M5A_DART_TCR_PA);
        CHECK_EQ(l.len[i], 4);
        i++;
        CHECK_EQ(l.addr[i], DBG_PMP_M5A_DART_TTBR_PA);
        CHECK_EQ(l.len[i], 4);
        i++;
        CHECK_EQ(l.addr[i], DBG_PMP_M5A_DART_PROTECT_PA);
        CHECK_EQ(l.len[i], 4);
        i++;
        CHECK_EQ(l.addr[i], DBG_PMP_M5A_DART_ENABLE_STREAMS_PA);
        CHECK_EQ(l.len[i], 4);
    }
}

/* a reader that reports an SError pending at one address: the word is not used, the walk ends */
static int rd_serror_at(void *ctx, u64 addr, u32 width, u64 *val, u64 *esr)
{
    int rc = rd_mmio(NULL, addr, width, val, esr);

    return !rc && addr == *(u64 *)ctx ? 2 : rc;
}

static int coh_serror_at(void *ctx, u64 pa, void *dst, u32 len)
{
    int rc = coh_mmio(NULL, pa, dst, len);

    return !rc && pa == *(u64 *)ctx ? 2 : rc;
}

TEST(pmp_m5a_serror_stops)
{
    static char buf[8192];
    u64 at = DBG_PMP_M5A_SRAM_PA + 64 * DBG_PMP_M5A_CRC_CHUNK; /* the 64th CRC chunk */

    plant_span();
    dbg_pmp_m5a_format(rd_mmio, coh_serror_at, &at, buf, sizeof buf);
    CHECK(strstr(buf, "hwprobe pmp cpustatus 0x284e00048 = 0x00000000\n") != NULL);
    CHECK(strstr(buf, "hwprobe pmp crc32 0x284510000 serror\n") != NULL);
    CHECK(strstr(buf, "crc32 = ") == NULL);
    CHECK(strstr(buf, "hwprobe pmp span ") == NULL);
    CHECK(strstr(buf, "hwprobe pmp dart ") == NULL);
    CHECK(strlen(buf) > 0 && buf[strlen(buf) - 1] == '\n');
}

TEST(pmp_m5a_serror_at_first_read)
{
    static char buf[1024];
    u64 at = DBG_PMP_M5A_CPU_STATUS_PA;

    plant_span();
    dbg_pmp_m5a_format(rd_serror_at, coh_mmio, &at, buf, sizeof buf);
    CHECK_STR(buf,
              "hwprobe pmp: read-only resolver, no start, no writes\n"
              "hwprobe pmp cpustatus 0x284e00048 serror\n");
}

TEST(pmp_m5a_no_reader)
{
    static char buf[1024];
    struct log l;
    u64 w0 = fake_mem_writes;

    memset(&l, 0, sizeof l);
    plant_span();
    fake_mem_read_hook(log_read, &l);
    CHECK_EQ(dbg_pmp_m5a_format(NULL, coh_mmio, NULL, buf, sizeof buf), strlen(buf));
    CHECK_STR(buf,
              "hwprobe pmp: read-only resolver, no start, no writes\n"
              "hwprobe pmp: no reader\n");
    CHECK_EQ(dbg_pmp_m5a_format(rd_mmio, NULL, NULL, buf, sizeof buf), strlen(buf));
    CHECK_EQ(dbg_pmp_m5a_format(rd_mmio, coh_mmio, NULL, buf, 0), 0);
    fake_mem_read_hook(NULL, NULL);
    CHECK_EQ(l.n, 0);
    CHECK_EQ(fake_mem_writes, w0);
}

TEST(pmp_m5a_small_buffer)
{
    char buf[64];
    size_t n;

    plant_span();
    memset(buf, 'x', sizeof buf);
    CHECK_EQ(run(buf, 0), 0);
    CHECK(buf[0] == 'x'); /* cap 0 touches nothing */
    CHECK_EQ(run(buf, 1), 0);
    CHECK(buf[0] == 0);
    memset(buf, 'x', sizeof buf);
    n = run(buf, 2);
    CHECK(n < 2);
    CHECK_EQ(n, strlen(buf));
    CHECK(buf[n] == 0 && n > 0 && buf[n - 1] == '\n');
    memset(buf, 'x', sizeof buf);
    n = run(buf, sizeof buf);
    CHECK(n < sizeof buf);
    CHECK_EQ(n, strlen(buf));
    CHECK(buf[n] == 0 && n > 0 && buf[n - 1] == '\n'); /* a cut text still ends in a newline */
    CHECK(strncmp(buf, "hwprobe pmp: read-only resolver, no start, no w", 47) == 0);
}

/* a reader that reports a fault at one address (the contract's 1), like the monitor binding's guarded access */
static int coh_fault_at(void *ctx, u64 pa, void *dst, u32 len)
{
    int rc = coh_mmio(NULL, pa, dst, len);

    return !rc && pa == *(u64 *)ctx ? 1 : rc;
}

static int rd_fault_at(void *ctx, u64 addr, u32 width, u64 *val, u64 *esr)
{
    int rc = rd_mmio(NULL, addr, width, val, esr);

    if (!rc && addr == *(u64 *)ctx) {
        *esr = FAKE_MEM_FAULT_ESR;
        return 1;
    }
    return rc;
}

/* a tag payload longer than the print bound: size is reported whole, the payload is capped at 16 bytes */
TEST(pmp_m5a_tag_payload_capped)
{
    static char buf[8192];
    u8 payload[32];

    for (u32 i = 0; i < sizeof payload; i++)
        payload[i] = (u8)(0xa0 + i);
    plant(SPAN_OFF, 8 + 32);
    put_tag(0, "PMCV", 32, payload);
    run(buf, sizeof buf);
    CHECK(strstr(buf, "hwprobe pmp tag[0] key=PMCV size=32 payload=0xa0a1a2a3a4a5a6a7a8a9aaabacadaeaf\n") != NULL);
    CHECK(strstr(buf, "b0b1") == NULL); /* nothing past the 16th payload byte */
}

/* at most 64 tags: the walk stops after the 64th and the rest of the span is not read */
TEST(pmp_m5a_max_tags)
{
    static char buf[16384];
    struct log l;

    memset(&l, 0, sizeof l);
    plant(SPAN_OFF, 70 * 8); /* 70 empty tags */
    for (u32 i = 0; i < 70; i++) {
        char key[4] = {'K', (char)('0' + (i / 10) % 10), (char)('0' + i % 10), 'X'};

        put_tag(i * 8, key, 0, NULL);
    }
    fake_mem_read_hook(log_read, &l);
    run(buf, sizeof buf);
    fake_mem_read_hook(NULL, NULL);
    CHECK(strstr(buf, "hwprobe pmp tag[63] key=K63X size=0\n") != NULL);
    CHECK(strstr(buf, "tag[64]") == NULL);
    CHECK(strstr(buf, "hwprobe pmp tags stop: max 64\n") != NULL);
    CHECK(strstr(buf, "hwprobe pmp dart tcr ") != NULL); /* the dart phase still runs */
    /* the span is 560 bytes: two 512-byte chunks cover it, but the second is never read */
    CHECK_EQ(l.n, 1 + 1 + DBG_PMP_M5A_SRAM_SIZE / DBG_PMP_M5A_CRC_CHUNK + 1 + 1 + 4);
}

/* a 70-tag span whose 64th tag needs the second chunk: the walk reads it, prints the tag, then stops */
TEST(pmp_m5a_max_tags_across_chunks)
{
    static char buf[16384];
    struct log l;

    memset(&l, 0, sizeof l);
    plant(SPAN_OFF, 63 * 8 + 8 + 16); /* 63 empty tags, then a 16-byte payload tag */
    for (u32 i = 0; i < 63; i++) {
        char key[4] = {'K', (char)('0' + (i / 10) % 10), (char)('0' + i % 10), 'X'};

        put_tag(i * 8, key, 0, NULL);
    }
    put_tag(63 * 8, "BDID", 16, NULL);
    fake_mem_read_hook(log_read, &l);
    run(buf, sizeof buf);
    fake_mem_read_hook(NULL, NULL);
    CHECK(strstr(buf, "hwprobe pmp tag[62] key=K62X size=0\n") != NULL);
    CHECK(strstr(buf, "hwprobe pmp tag[63] key=BDID size=16 ") != NULL);
    CHECK(strstr(buf, "tag[64]") == NULL);
    CHECK(strstr(buf, "hwprobe pmp tags stop: max 64\n") != NULL);
    CHECK_EQ(l.n, 1 + 1 + DBG_PMP_M5A_SRAM_SIZE / DBG_PMP_M5A_CRC_CHUNK + 1 + 2 + 4);
}

/* every malformed span: refuse, read no blob byte, still read the dart witnesses */
static void span_refuse_case(u32 off, u32 size, const char *want)
{
    static char buf[8192];
    struct log l;

    memset(&l, 0, sizeof l);
    plant(off, size);
    fake_mem_read_hook(log_read, &l);
    run(buf, sizeof buf);
    fake_mem_read_hook(NULL, NULL);
    CHECK(strstr(buf, want) != NULL);
    CHECK(strstr(buf, "hwprobe pmp tag") == NULL);
    CHECK(strstr(buf, "hwprobe pmp dart tcr ") != NULL);
    /* reads: cpustatus, head, the CRC chunks, the span words, the dart words; no tag-chunk read at the blob */
    CHECK_EQ(l.n, 1 + 1 + DBG_PMP_M5A_SRAM_SIZE / DBG_PMP_M5A_CRC_CHUNK + 1 + 4);
}

TEST(pmp_m5a_span_refuses)
{
    span_refuse_case(0x4001, 36, "hwprobe pmp span off=0x00004001 size=0x00000024 refuse"); /* not 4-aligned */
    span_refuse_case(0x100000, 36, "hwprobe pmp span off=0x00100000 size=0x00000024 refuse"); /* past the region */
    span_refuse_case(0xfffe0, 0x40, "hwprobe pmp span off=0x000fffe0 size=0x00000040 refuse"); /* off+size past the region */
    span_refuse_case(0x4000, 4, "hwprobe pmp span off=0x00004000 size=0x00000004 refuse"); /* smaller than one tag */
    span_refuse_case(0x4000, 0x100001, "hwprobe pmp span off=0x00004000 size=0x00100001 refuse"); /* larger than the region */
    span_refuse_case(0xfffffffc, 8, "hwprobe pmp span off=0xfffffffc size=0x00000008 refuse"); /* wraps */
}

/* malformed tags: the valid prefix is printed, the refusal names the span-relative offset, the walk stops, dart still runs */
TEST(pmp_m5a_tag_trunc)
{
    static char buf[8192];

    plant_span();
    sram[0x230] = 20; /* 8 + 8 + 4: one valid tag, then 4 bytes, less than a header */
    run(buf, sizeof buf);
    CHECK(strstr(buf, "hwprobe pmp tag[0] key=BDID size=8 payload=0x0011223344556677\n") != NULL);
    CHECK(strstr(buf, "hwprobe pmp tags refuse off=0x00000010 reason=trunc\n") != NULL);
    CHECK(strstr(buf, "hwprobe pmp dart tcr ") != NULL);
}

TEST(pmp_m5a_tag_overflow)
{
    static char buf[8192];

    plant(SPAN_OFF, 16);
    put_tag(0, "DVID", 0x100, NULL); /* the payload runs past the span */
    run(buf, sizeof buf);
    CHECK(strstr(buf, "hwprobe pmp tags refuse off=0x00000000 reason=overflow\n") != NULL);
    CHECK(strstr(buf, "hwprobe pmp tag[0]") == NULL);
    CHECK(strstr(buf, "hwprobe pmp dart tcr ") != NULL);
}

TEST(pmp_m5a_tag_bad_key)
{
    static char buf[8192];
    u8 key[4] = {'B', 0x01, 'I', 'D'};

    plant(SPAN_OFF, 8);
    put_tag(0, (const char *)key, 0, NULL);
    run(buf, sizeof buf);
    CHECK(strstr(buf, "hwprobe pmp tags refuse off=0x00000000 reason=key\n") != NULL);
    CHECK(strstr(buf, "hwprobe pmp dart tcr ") != NULL);
}

/* a payload straddling the chunk boundary: the walk reads the second chunk and prints the tags */
TEST(pmp_m5a_tag_across_chunks)
{
    static char buf[8192];
    u8 payload[24];

    for (u32 i = 0; i < sizeof payload; i++)
        payload[i] = (u8)i;
    plant(SPAN_OFF, 62 * 8 + 24 + 16); /* 62 empty tags, a 16-byte tag at 496, an 8-byte tag at 520 */
    for (u32 i = 0; i < 62; i++) {
        char key[4] = {'K', (char)('0' + (i / 10) % 10), (char)('0' + i % 10), 'X'};

        put_tag(i * 8, key, 0, NULL);
    }
    put_tag(496, "BDID", 16, payload);
    put_tag(520, "DVID", 8, payload);
    run(buf, sizeof buf);
    CHECK(strstr(buf, "hwprobe pmp tag[62] key=BDID size=16 payload=0x000102030405060708090a0b0c0d0e0f\n") != NULL);
    CHECK(strstr(buf, "hwprobe pmp tag[63] key=DVID size=8 payload=0x0001020304050607\n") != NULL);
    CHECK(strstr(buf, "refuse") == NULL);
}

/* a fault at the head read stops the walk: the phase and address are named, nothing later is read */
TEST(pmp_m5a_fault_head)
{
    static char buf[8192];
    struct log l;
    u64 at = DBG_PMP_M5A_SRAM_PA;

    memset(&l, 0, sizeof l);
    plant_span();
    fake_mem_read_hook(log_read, &l);
    dbg_pmp_m5a_format(rd_mmio, coh_fault_at, &at, buf, sizeof buf);
    fake_mem_read_hook(NULL, NULL);
    CHECK_EQ(l.n, 2); /* cpustatus, then the head chunk once */
    CHECK(strstr(buf, "hwprobe pmp cpustatus 0x284e00048 = 0x00000000\n") != NULL);
    CHECK(strstr(buf, "hwprobe pmp head 0x284500000 fault\n") != NULL);
    CHECK(strstr(buf, "crc32") == NULL && strstr(buf, "dart ") == NULL);
}

/* a fault on the span words stops everything later, the dart witnesses included: no blob byte, no tag, no dart */
TEST(pmp_m5a_fault_span)
{
    static char buf[8192];
    struct log l;
    u64 at = DBG_PMP_M5A_SPAN_OFF_PA;

    memset(&l, 0, sizeof l);
    plant_span();
    fake_mem_read_hook(log_read, &l);
    dbg_pmp_m5a_format(rd_mmio, coh_fault_at, &at, buf, sizeof buf);
    fake_mem_read_hook(NULL, NULL);
    CHECK_EQ(l.n, 1 + 1 + DBG_PMP_M5A_SRAM_SIZE / DBG_PMP_M5A_CRC_CHUNK + 1);
    CHECK(strstr(buf, "hwprobe pmp crc32 = 0x") != NULL);
    CHECK(strstr(buf, "hwprobe pmp span 0x28450022c fault\n") != NULL);
    CHECK(strstr(buf, "hwprobe pmp tag") == NULL);
    CHECK(strstr(buf, "hwprobe pmp dart ") == NULL);
}

/* a fault in the tag phase: the refusal is not printed, the walk stops, no dart reads */
TEST(pmp_m5a_fault_tag)
{
    static char buf[8192];
    struct log l;
    u64 at = DBG_PMP_M5A_SRAM_PA + SPAN_OFF + DBG_PMP_M5A_TAG_CHUNK; /* the second chunk of the span */

    memset(&l, 0, sizeof l);
    plant(SPAN_OFF, 62 * 8 + 24); /* 62 empty tags, then a tag whose payload needs the second chunk */
    for (u32 i = 0; i < 62; i++) {
        char key[4] = {'K', (char)('0' + (i / 10) % 10), (char)('0' + i % 10), 'X'};

        put_tag(i * 8, key, 0, NULL);
    }
    put_tag(496, "BDID", 16, NULL);
    fake_mem_read_hook(log_read, &l);
    dbg_pmp_m5a_format(rd_mmio, coh_fault_at, &at, buf, sizeof buf);
    fake_mem_read_hook(NULL, NULL);
    CHECK_EQ(l.n, 1 + 1 + DBG_PMP_M5A_SRAM_SIZE / DBG_PMP_M5A_CRC_CHUNK + 1 + 2);
    CHECK(strstr(buf, "hwprobe pmp tag 0x284504200 fault\n") != NULL);
    CHECK(strstr(buf, "hwprobe pmp dart ") == NULL);
}

/* a fault in the dart phase: the words already read stay, the walk ends at the faulting word */
TEST(pmp_m5a_fault_dart)
{
    static char buf[8192];
    struct log l;
    u64 at = DBG_PMP_M5A_DART_PROTECT_PA;

    memset(&l, 0, sizeof l);
    plant_span();
    fake_mem_read_hook(log_read, &l);
    dbg_pmp_m5a_format(rd_fault_at, coh_mmio, &at, buf, sizeof buf);
    fake_mem_read_hook(NULL, NULL);
    CHECK_EQ(l.n, 1 + 1 + DBG_PMP_M5A_SRAM_SIZE / DBG_PMP_M5A_CRC_CHUNK + 1 + 1 + 3); /* tcr, ttbr, then the protect attempt */
    CHECK(strstr(buf, "hwprobe pmp dart tcr 0x2841a1000 = 0x30000422\n") != NULL);
    CHECK(strstr(buf, "hwprobe pmp dart ttbr 0x2841a1400 = 0x8f000000\n") != NULL);
    CHECK(strstr(buf, "hwprobe pmp dart 0x2841a0200 fault esr=0x96000005\n") != NULL);
    CHECK(strstr(buf, "enable_streams") == NULL);
}

/* last: the fake has no unmap, so the permanent-fault test stays at the very end; its window would
 * stop the CRC phase of every later test, so it is the only one of its kind */

/* a real guarded fault in the CRC phase names the chunk address and stops the walk */
TEST(zz_pmp_m5a_fault_crc)
{
    static char buf[8192];
    struct log l;

    memset(&l, 0, sizeof l);
    plant_span();
    fake_mem_fault(DBG_PMP_M5A_SRAM_PA + 64 * DBG_PMP_M5A_CRC_CHUNK, 1);
    fake_mem_read_hook(log_read, &l);
    run(buf, sizeof buf);
    fake_mem_read_hook(NULL, NULL);
    CHECK_EQ(l.n, 2 + 65); /* cpustatus, head, chunks 0..63, then the chunk-64 attempt once */
    CHECK(strstr(buf, "hwprobe pmp head 0x284500000 = ") != NULL);
    CHECK(strstr(buf, "hwprobe pmp crc32 0x284510000 fault\n") != NULL);
    CHECK(strstr(buf, "crc32 = ") == NULL);
    CHECK(strstr(buf, "hwprobe pmp span ") == NULL && strstr(buf, "hwprobe pmp dart ") == NULL);
}
