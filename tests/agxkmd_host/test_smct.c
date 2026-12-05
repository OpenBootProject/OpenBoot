// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* SMC telemetry for agxkmd (a development stream): _DSM function 3 (the {base, size} of the window EL2 serves), the page reader (core/agx_smct.c) over a fake page, the perf-data fields it feeds
 * (fan, power, caps), and text guards of the glue (wddm/agx_wddm.c: one short read-only mapping per query, registry switch, the registry test temperature wins). No hardware. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "fake_os.h"
#include "agx_dsm.h"
#include "agx_smct.h"
#include "agx_perfdata.h"

#define GLUE "../../win/gpu/agxkmd/wddm/agx_wddm.c"
#define WIN 0x1F001300000ull

static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v) { put16(p, (uint16_t)v); put16(p + 2, (uint16_t)(v >> 16)); }
static void put64(uint8_t *p, uint64_t v) { put32(p, (uint32_t)v); put32(p + 4, (uint32_t)(v >> 32)); }

static void tel_reply(uint8_t *o, uint64_t base, uint64_t size)
{
    memset(o, 0, 64);
    put32(o + 0, 0x426f6541u);
    put32(o + 4, 32);
    put32(o + 8, 1);
    put16(o + 12, 2);
    put16(o + 14, 16);
    put64(o + 16, base);
    put64(o + 24, size);
}

TEST(dsm_fn3_parse_reads_the_window_pair_and_validates_it) {
    struct agx_regions r;
    uint8_t o[64];

    tel_reply(o, WIN, 0x1000);
    memset(&r, 0, sizeof r);
    CHECK_EQ(agx_dsm_parse_telem(o, 32, &r), AGX_OK);
    CHECK(r.telem_present);
    CHECK_EQ(r.telem_base, WIN);
    CHECK_EQ(r.telem_size, 0x1000);
    CHECK_EQ(agx_dsm_parse_telem(o, sizeof o, &r), AGX_OK); /* a larger caller buffer is fine */
    tel_reply(o, 0, 0); /* the image serves no window: not an error, not a region */
    CHECK_EQ(agx_dsm_parse_telem(o, 32, &r), AGX_OK);
    CHECK(!r.telem_present && r.telem_base == 0 && r.telem_size == 0);
    static const struct { uint64_t base, size; } bad[] = {
        {WIN, 0}, {0, 0x1000}, {WIN + 0x100, 0x1000}, {WIN, 0x2000}, {WIN, 0x800}, {0xfffffffffffff000ull, 0x1000ull},
    };
    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        tel_reply(o, bad[i].base, bad[i].size);
        CHECK_EQ(agx_dsm_parse_telem(o, 32, &r), AGX_EINVAL);
        CHECK(!r.telem_present && r.telem_base == 0);
    }
    tel_reply(o, WIN, 0x1000);
    CHECK_EQ(agx_dsm_parse_telem(o, 31, &r), AGX_EINVAL);
    CHECK_EQ(agx_dsm_parse_telem(NULL, 32, &r), AGX_EINVAL);
    CHECK_EQ(agx_dsm_parse_telem(o, 32, NULL), AGX_EINVAL);
    put16(o + 14, 144); /* a function 1 reply is not a function 3 reply */
    CHECK_EQ(agx_dsm_parse_telem(o, 32, &r), AGX_EINVAL);
}

/* a fake evaluator: function 0 answers `mask`, function 1 the good table, function 2 a pair, function 3 as tel_mode says */
static fake_os f;
static struct {
    unsigned calls, fn[8];
    uint8_t mask;
    int tel_mode; /* 0 good window, 1 zero pair, 2 call fails, 3 misaligned base */
} ev;

static void good_table(uint8_t *o)
{
    memset(o, 0, 160);
    put32(o + 0, 0x426f6541u);
    put32(o + 4, 160);
    put32(o + 8, 1);
    put16(o + 12, 2);
    put16(o + 14, 144);
    for (unsigned i = 0; i < 9; i++) {
        put64(o + 16 + 16 * i, 0x10000000000ull + 0x4000ull * i);
        put64(o + 24 + 16 * i, 0x4000ull);
    }
}

static int32_t fake_eval(void *ctx, uint8_t *in, uint32_t insz, uint8_t *o, uint32_t outsz)
{
    unsigned i = ev.calls++;
    uint32_t fn = (uint32_t)(in[48] | in[49] << 8);
    uint8_t buf[256];

    (void)insz;
    CHECK(ctx == &ev);
    if (i < 8)
        ev.fn[i] = fn;
    memset(buf, 0, sizeof buf);
    if (fn == 0) {
        put32(buf, 0x426f6541u);
        put32(buf + 4, 20);
        put32(buf + 8, 1);
        put16(buf + 12, 2);
        put16(buf + 14, 1);
        buf[16] = ev.mask;
        memcpy(o, buf, outsz < 24 ? outsz : 24);
    } else if (fn == 1) {
        good_table(buf);
        memcpy(o, buf, outsz < 160 ? outsz : 160);
    } else if (fn == 2) {
        tel_reply(buf, 0x10002670000ull, 0x8000ull);
        memcpy(o, buf, outsz < 32 ? outsz : 32);
    } else if (fn == 3) {
        if (ev.tel_mode == 2)
            return (int32_t)0xc0000001;
        tel_reply(buf, ev.tel_mode == 1 ? 0 : ev.tel_mode == 3 ? WIN + 0x10 : WIN, ev.tel_mode == 1 ? 0 : 0x1000);
        memcpy(o, buf, outsz < 32 ? outsz : 32);
    }
    return 0;
}

static void setup(uint8_t mask, int tel_mode)
{
    fake_os_init(&f);
    memset(&ev, 0, sizeof ev);
    ev.mask = mask;
    ev.tel_mode = tel_mode;
}

TEST(dsm_fn3_fetch_reads_the_window_when_function_0_advertises_it) {
    struct agx_regions r;

    setup(0x0b, 0); /* functions 0, 1, 3 */
    CHECK_EQ(agx_dsm_fetch(&f.os, fake_eval, &ev, &r), AGX_OK);
    CHECK(r.present && r.telem_present && r.telem_base == WIN && r.telem_size == 0x1000);
    CHECK(!r.gfx1_ro_present);
    CHECK_EQ(ev.calls, 3u);
    CHECK_EQ(ev.fn[2], 3u);
    setup(0x0f, 0); /* all of them: function 2 before function 3, both read */
    CHECK_EQ(agx_dsm_fetch(&f.os, fake_eval, &ev, &r), AGX_OK);
    CHECK(r.gfx1_ro_present && r.telem_present);
    CHECK_EQ(ev.calls, 4u);
    CHECK(ev.fn[2] == 2u && ev.fn[3] == 3u);
}

TEST(dsm_fn3_an_older_fd_takes_exactly_the_old_path) {
    struct agx_regions r;

    setup(0x03, 0);
    CHECK_EQ(agx_dsm_fetch(&f.os, fake_eval, &ev, &r), AGX_OK);
    CHECK(r.present && !r.telem_present);
    CHECK_EQ(ev.calls, 2u); /* function 0 and function 1 only */
    setup(0x07, 0); /* the AGX_GUEST FD without the window: function 2, no function 3 */
    CHECK_EQ(agx_dsm_fetch(&f.os, fake_eval, &ev, &r), AGX_OK);
    CHECK(r.gfx1_ro_present && !r.telem_present);
    CHECK_EQ(ev.calls, 3u);
}

TEST(dsm_fn3_a_bad_function_3_never_changes_the_table) {
    struct agx_regions r;

    for (int m = 1; m <= 3; m++) {
        setup(0x0b, m);
        CHECK_EQ(agx_dsm_fetch(&f.os, fake_eval, &ev, &r), AGX_OK);
        CHECK(r.present && r.base[0] == 0x10000000000ull);
        CHECK(!(m != 1 ? r.telem_present : 0));
        CHECK(!r.telem_present && r.telem_base == 0);
    }
}

/* ---- the reader over a fake page ---- */
struct page {
    uint32_t w[0x400];
    unsigned reads, flip_after; /* a publish starts after this many reads (0: never) */
};

static uint32_t rd(void *ctx, uint32_t off)
{
    struct page *p = ctx;

    CHECK(off % 4 == 0 && off < 0x1000);
    p->reads++;
    if (p->flip_after && p->reads == p->flip_after)
        p->w[2] += 2; /* a publish completed between the two reads of seq */
    return p->w[off / 4];
}

static void mkpage(struct page *p)
{
    memset(p, 0, sizeof *p);
    p->w[0] = AGX_SMCT_MAGIC;
    p->w[1] = AGX_SMCT_VERSION;
    p->w[2] = 6;
    p->w[6] = 1; /* LIVE */
    /* channels: gpu 3197 dK = 46.5 C, cpu 3344 dK, fans 1459/1458 rpm, max 5349/5777, psys 6875 mW, pgpu 12500 mW */
    p->w[(0x40 + 4 * 0) / 4] = 3344;
    p->w[(0x40 + 4 * 1) / 4] = 3197;
    p->w[(0x40 + 4 * 8) / 4] = 1459;
    p->w[(0x40 + 4 * 9) / 4] = 1458;
    p->w[(0x40 + 4 * 10) / 4] = 5349;
    p->w[(0x40 + 4 * 11) / 4] = 5777;
    p->w[(0x40 + 4 * 12) / 4] = 6875;
    p->w[(0x40 + 4 * 14) / 4] = 12500;
    p->w[0xC0 / 4] = (1u << 0) | (1u << 1) | (1u << 8) | (1u << 9) | (1u << 10) | (1u << 11) | (1u << 12) | (1u << 14);
}

TEST(reader_takes_the_channels_and_converts_kelvin_to_celsius) {
    struct page p;
    struct agx_smct_sample s;

    mkpage(&p);
    CHECK_EQ(agx_smct_read(rd, &p, &s), 0);
    CHECK(s.ok);
    CHECK_EQ(s.gpu_temp_dc, 465); /* 3197 - 2732 */
    CHECK_EQ(s.cpu_temp_dc, 612);
    CHECK_EQ(s.fan_rpm, 1459);
    CHECK_EQ(s.fan_max_rpm, 5777);
    CHECK_EQ(s.gpu_power_mw, 12500);
    CHECK_EQ(s.sys_power_mw, 6875);
    CHECK_EQ(s.seq, 6);
    CHECK_EQ(agx_smct_dk_to_dc(2732), 0);
    CHECK_EQ(agx_smct_dk_to_dc(2733), 0);
    CHECK_EQ(agx_smct_dk_to_dc(2734), 2);
    CHECK_EQ(agx_smct_dk_to_dc(4232), 1500);
    CHECK_EQ(agx_smct_dk_to_dc(4233), 0);
}

TEST(a_channel_without_its_mask_bit_reads_as_not_reported) {
    struct page p;
    struct agx_smct_sample s;

    mkpage(&p);
    p.w[0xC0 / 4] = 0; /* the page is stale (EL2 reads the mask as 0), the channel words would still hold numbers if they were read */
    CHECK_EQ(agx_smct_read(rd, &p, &s), 0);
    CHECK(s.ok && s.gpu_temp_dc == 0 && s.fan_rpm == 0 && s.gpu_power_mw == 0 && s.mask == 0);
    mkpage(&p);
    p.w[0xC0 / 4] &= ~(1u << 1); /* GPU temperature not valid, the rest is */
    CHECK_EQ(agx_smct_read(rd, &p, &s), 0);
    CHECK(s.gpu_temp_dc == 0 && s.fan_rpm == 1459);
}

TEST(a_page_of_another_format_or_an_unstable_one_is_refused) {
    struct page p;
    struct agx_smct_sample s;

    mkpage(&p);
    p.w[0] = 0;
    CHECK_EQ(agx_smct_read(rd, &p, &s), -1);
    CHECK(!s.ok);
    mkpage(&p);
    p.w[1] = 2;
    CHECK_EQ(agx_smct_read(rd, &p, &s), -1);
    mkpage(&p);
    p.w[2] = 7; /* odd for ever: the writer never finishes */
    CHECK_EQ(agx_smct_read(rd, &p, &s), -2);
    CHECK(!s.ok && s.gpu_temp_dc == 0);
    CHECK_EQ(agx_smct_read(NULL, &p, &s), -1);
    mkpage(&p);
    p.flip_after = 12; /* a publish lands in the middle of the first attempt: the retry gets the new, even seq */
    CHECK_EQ(agx_smct_read(rd, &p, &s), 0);
    CHECK_EQ(s.seq, 8);
}

TEST(perfdata_takes_fan_power_and_caps_from_the_sample) {
    struct agx_perf_src src;
    struct agx_perf_adapter a;
    struct agx_perf_caps c;

    memset(&src, 0, sizeof src);
    src.fan_rpm = 1459;
    src.fan_max_rpm = 5777;
    agx_perf_adapter_fill(&src, &a);
    CHECK_EQ(a.fan_rpm, 1459);
    CHECK_EQ(a.power, 0); /* no limit known: the power stays 0 */
    src.power_mw = 12500;
    src.power_max_mw = 50000;
    agx_perf_adapter_fill(&src, &a);
    CHECK_EQ(a.power, 250); /* 25.0 % */
    src.power_mw = 80000; /* above the limit: clamped to 100.0 % */
    agx_perf_adapter_fill(&src, &a);
    CHECK_EQ(a.power, 1000);
    src.power_pm = 77; /* an explicit percentage wins */
    agx_perf_adapter_fill(&src, &a);
    CHECK_EQ(a.power, 77);
    agx_perf_caps_fill(&src, &c);
    CHECK_EQ(c.max_fan_rpm, 5777);
    memset(&src, 0, sizeof src);
    agx_perf_caps_fill(&src, &c);
    CHECK_EQ(c.max_fan_rpm, 0);
}

static char *slurp(const char *path)
{
    FILE *fp = fopen(path, "rb");
    char *buf;
    long n;

    if (!fp)
        return NULL;
    fseek(fp, 0, SEEK_END);
    n = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    buf = malloc((size_t)n + 1);
    if (buf && fread(buf, 1, (size_t)n, fp) == (size_t)n)
        buf[n] = 0;
    else {
        free(buf);
        buf = NULL;
    }
    fclose(fp);
    return buf;
}

TEST(glue_text_guards) {
    char *g = slurp(GLUE);

    CHECK(g != NULL);
    if (!g)
        return;
    CHECK(strstr(g, "MmMapIoSpaceEx(pa, AGX_SMCT_PAGE, PAGE_READONLY | PAGE_NOCACHE)") != NULL); /* read-only, uncached, one page */
    CHECK(strstr(g, "MmUnmapIoSpace(p, AGX_SMCT_PAGE)") != NULL);                                   /* unmapped in the same function */
    CHECK(strstr(g, "!a->prm.smc_telem || !a->regions.telem_present") != NULL);                      /* no window, no read */
    CHECK(strstr(g, "a->prm.telem_temp_dc != 0 ? (uint32_t)a->prm.telem_temp_dc : t.gpu_temp_dc") != NULL);
    CHECK(strstr(g, "READ_REGISTER_ULONG") != NULL);
    CHECK(strstr(g, "WRITE_REGISTER_ULONG((volatile ULONG *)((PUCHAR)ctx") == NULL);                  /* the telemetry never stores */
    free(g);
}
