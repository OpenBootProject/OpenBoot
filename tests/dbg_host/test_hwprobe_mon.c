// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The monitor binding of `hwprobe` (dbg_mon.c under HWPROBE): the group is built with -DHWPROBE and includes test_mon.c for its fixture, so
 * the real hwprobe_rd and cmd_hwprobe run over fake_mem.c. The fake has no unmap and the SError flag is sticky, so the order is fixed: the
 * walk with an SError raised during it, then the pending-before-the-walk case last. */
#include "test_mon.c"
#include <stdio.h>

#include "dbg/dbg_hwprobe.h" /* AGXLOG_MIN_CAP for the agxlog answer buffers */

extern u32 adt_shim_size; /* adt_shim.c, linked into this group for `hwprobe agxmem`'s ADT walk */

static u64 h_psc[2] = {0x6, 0x2};

static void raise_serror_on_psc1(u64 addr, u64 len, void *ctx)
{
    if (addr == 0x211e20020ULL)
        fake_mem_set_serror(true);
}

static void count_reads(u64 addr, u64 len, void *ctx)
{
    (*(u64 *)ctx)++;
}

static u64 hm_ptd_a[0x540 / 8], hm_ptd_b[0xf20 / 8 + 16];

/* M5A: `hwprobe pmp` over the real monitor binding; the 1 MiB PMP SRAM window, the CPU_STATUS word and the four
 * dart-pmp0 witnesses mapped onto host buffers */
static u8 hm_pmp_sram[0x100000];
static u32 hm_pmp_cpu_status, hm_pmp_tcr, hm_pmp_ttbr, hm_pmp_protect, hm_pmp_streams;

static void map_pmp_window(void)
{
    static bool done;

    if (done)
        return;
    done = true;
    fake_mem_map(0x284500000ULL, hm_pmp_sram, sizeof hm_pmp_sram);
    fake_mem_map(0x284e00048ULL, &hm_pmp_cpu_status, 4);
    fake_mem_map(0x2841a1000ULL, &hm_pmp_tcr, 4);
    fake_mem_map(0x2841a1400ULL, &hm_pmp_ttbr, 4);
    fake_mem_map(0x2841a0200ULL, &hm_pmp_protect, 4);
    fake_mem_map(0x2841a0c00ULL, &hm_pmp_streams, 4);
}

static void plant_pmp_window(void)
{
    map_pmp_window();
    hm_pmp_cpu_status = 0;
    hm_pmp_tcr = 0x30000422;
    hm_pmp_ttbr = 0x8f000000;
    hm_pmp_protect = 0x8b000003;
    hm_pmp_streams = 0x1ff;
    for (u32 i = 0; i < sizeof hm_pmp_sram; i++)
        hm_pmp_sram[i] = (u8)(i * 7 + 3);
    hm_pmp_sram[0x22c] = 0x00;
    hm_pmp_sram[0x22d] = 0x40;
    hm_pmp_sram[0x22e] = 0;
    hm_pmp_sram[0x22f] = 0;
    hm_pmp_sram[0x230] = 20; /* one tag, then 4 bytes: a valid prefix and a trunc refusal */
    hm_pmp_sram[0x231] = 0;
    hm_pmp_sram[0x232] = 0;
    hm_pmp_sram[0x233] = 0;
    memcpy(hm_pmp_sram + 0x4000, "BDID", 4);
    hm_pmp_sram[0x4004] = 8;
    hm_pmp_sram[0x4005] = 0;
    hm_pmp_sram[0x4006] = 0;
    hm_pmp_sram[0x4007] = 0;
    memcpy(hm_pmp_sram + 0x4008, "\0\x11\x22\x33\x44\x55\x66\x77", 8);
}

TEST(hwprobe_mon_pmp_dispatch)
{
    static char text[8192];
    struct dbg_mon_out o = {text, 0, sizeof text};

    start();
    plant_pmp_window();
    CHECK_EQ(mon_exec(&mon, "hwprobe pmp", &o, fake_now), MON_OK);
    text[o.len] = 0;
    CHECK(strncmp(text, "hwprobe pmp: read-only resolver, no start, no writes\n", 53) == 0);
    CHECK(strstr(text, "hwprobe pmp cpustatus 0x284e00048 = 0x00000000\n") != NULL);
    CHECK(strstr(text, "hwprobe pmp head 0x284500000 = 030a11181f262d343b424950575e656c737a81888f969da4abb2b9c0c7ced5dce3eaf1f8ff060d141b222930373e454c535a61686f767d848b9299a0a7aeb5bc\n") != NULL);
    CHECK(strstr(text, "hwprobe pmp crc32 = 0x") != NULL);
    CHECK(strstr(text, "hwprobe pmp span off=0x00004000 size=0x00000014 ok\n") != NULL);
    CHECK(strstr(text, "hwprobe pmp tag[0] key=BDID size=8 payload=0x0011223344556677\n") != NULL);
    CHECK(strstr(text, "hwprobe pmp tags refuse off=0x00000010 reason=trunc\n") != NULL);
    CHECK(strstr(text, "hwprobe pmp dart tcr 0x2841a1000 = 0x30000422\n") != NULL);
    CHECK(strstr(text, "hwprobe pmp dart enable_streams 0x2841a0c00 = 0x000001ff\n") != NULL);
}

TEST(hwprobe_mon_pmp_bad_arg_reads_nothing)
{
    static char text[1024];
    struct dbg_mon_out o = {text, 0, sizeof text};
    u64 n = 0;

    start();
    plant_pmp_window();
    fake_mem_read_hook(count_reads, &n);
    CHECK_EQ(mon_exec(&mon, "hwprobe pmp x", &o, fake_now), MON_ERR);
    fake_mem_read_hook(NULL, NULL);
    text[o.len] = 0;
    CHECK_STR(text, "bad arguments (monitor help)\n");
    CHECK_EQ(n, 0);
}

TEST(hwprobe_mon_pmp_help_listed)
{
    static char text[8192];
    struct dbg_mon_out o = {text, 0, sizeof text};

    start();
    CHECK_EQ(mon_exec(&mon, "help", &o, fake_now), MON_OK);
    text[o.len] = 0;
    CHECK(strstr(text, "hwprobe pmp") != NULL);
}


static void map_ptd_windows(void)
{
    static bool done;

    if (done)
        return;
    done = true;
    fake_mem_map(0x284242580ULL, hm_ptd_a, sizeof hm_ptd_a);
    fake_mem_map(0x28cde0160ULL, hm_ptd_b, sizeof hm_ptd_b);
}

TEST(hwprobe_mon_ptd_dispatch)
{
    static char text[16384];
    struct dbg_mon_out o = {text, 0, sizeof text};

    start();
    map_ptd_windows();
    CHECK_EQ(mon_exec(&mon, "hwprobe ptd", &o, fake_now), MON_OK);
    text[o.len] = 0;
    CHECK(strncmp(text, "hwprobe: rows 6 read-only\n", 26) == 0);
    CHECK(strstr(text, "hwprobe PTD27 0x2842429a0 = ") != NULL);
    CHECK(strstr(text, "hwprobe dec RCD2 ") != NULL);
}

static u32 hm_ts[12];

static void map_tsens_words(void)
{
    static const u64 pa[12] = {0x212ee4000ULL, 0x210ee4000ULL, 0x211ee4000ULL, 0x212eec600ULL, 0x212ef4000ULL, 0x210eec600ULL,
                               0x210ef4000ULL, 0x211eec600ULL, 0x211ef4000ULL, 0x212ee1008ULL, 0x210ee1008ULL, 0x211ee1008ULL};
    static bool done;

    if (done)
        return;
    done = true;
    for (u32 i = 0; i < 12; i++) {
        hm_ts[i] = i < 9 ? 0x80000a00u : 0x01000000u;
        fake_mem_map(pa[i], &hm_ts[i], 4);
    }
}

TEST(hwprobe_mon_tsens_dispatch)
{
    static char text[4096];
    struct dbg_mon_out o = {text, 0, sizeof text};

    start();
    map_tsens_words();
    CHECK_EQ(mon_exec(&mon, "hwprobe tsens", &o, fake_now), MON_OK);
    text[o.len] = 0;
    CHECK(strncmp(text, "hwprobe: rows 12 read-only\n", 27) == 0);
    CHECK(strstr(text, "hwprobe TSP0 0x212ee4000 = 0x80000a00\n") != NULL);
    CHECK(strstr(text, "hwprobe dec TSP0 id=7 valid=1 t64=2560 mC=40000 calmC=53625\n") != NULL);
    CHECK(strstr(text, "hwprobe dec ALM1 al0=1 al1=0\n") != NULL);
    CHECK(strstr(text, "hwprobe dec ALM1 ") != NULL);
}

TEST(hwprobe_mon_ptd_unchanged)
{
    static char text[16384];
    struct dbg_mon_out o = {text, 0, sizeof text};

    start();
    map_ptd_windows();
    CHECK_EQ(mon_exec(&mon, "hwprobe ptd", &o, fake_now), MON_OK);
    text[o.len] = 0;
    CHECK(strncmp(text, "hwprobe: rows 6 read-only\n", 26) == 0);
}

TEST(hwprobe_mon_bad_arg)
{
    static char text[4096];
    struct dbg_mon_out o = {text, 0, sizeof text};
    u64 n = 0;

    start();
    fake_mem_read_hook(count_reads, &n);
    CHECK_EQ(mon_exec(&mon, "hwprobe x", &o, fake_now), MON_ERR);
    text[o.len] = 0;
    CHECK_STR(text, "bad arguments (monitor help)\n");
    o.len = 0;
    CHECK_EQ(mon_exec(&mon, "hwprobe ptd x", &o, fake_now), MON_ERR);
    o.len = 0;
    CHECK_EQ(mon_exec(&mon, "hwprobe tsens x", &o, fake_now), MON_ERR);
    fake_mem_read_hook(NULL, NULL);
    CHECK_EQ(n, 0);
}

/* `hwprobe tsens site <cluster> <sub> <idx>`: one guarded read of one site, for the 54 sites no run has read */
TEST(hwprobe_mon_tsens_site_reads_one_word)
{
    static char text[1024];
    struct dbg_mon_out o = {text, 0, sizeof text};
    u64 n = 0;

    start();
    map_tsens_words();
    fake_mem_read_hook(count_reads, &n);
    CHECK_EQ(mon_exec(&mon, "hwprobe tsens site 2 0 0", &o, fake_now), MON_OK); /* PACC sub 0 idx 0: 0x212ee4000, proven */
    text[o.len] = 0;
    CHECK_STR(text, "hwprobe tsens site c2 sub0 idx0 pa=0x212ee4000 val=0x80000a00 proven=1\n");
    CHECK_EQ(n, 1);
    o.len = 0;
    CHECK_EQ(mon_exec(&mon, "hwprobe tsens site 0 1 3", &o, fake_now), MON_OK); /* MACC0 sub 1 idx 3: 0x210eec600 */
    text[o.len] = 0;
    CHECK(strstr(text, "pa=0x210eec600 val=0x80000a00 proven=1") != NULL);
    CHECK_EQ(n, 2);
    fake_mem_read_hook(NULL, NULL);
}

TEST(hwprobe_mon_tsens_site_bad_arguments_read_nothing)
{
    static char text[1024];
    struct dbg_mon_out o = {text, 0, sizeof text};
    static const char *const bad[] = {"hwprobe tsens site", "hwprobe tsens site 0 0", "hwprobe tsens site 3 0 0", "hwprobe tsens site 0 3 0",
                                      "hwprobe tsens site 0 0 12", "hwprobe tsens site 0 0 x", "hwprobe tsens site 0 0 0 0"};
    u64 n = 0;

    start();
    fake_mem_read_hook(count_reads, &n);
    for (u32 i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        o.len = 0;
        CHECK_EQ(mon_exec(&mon, bad[i], &o, fake_now), MON_ERR);
    }
    fake_mem_read_hook(NULL, NULL);
    CHECK_EQ(n, 0);
}

TEST(hwprobe_mon_tsens_site_unmapped_is_a_fault_line)
{
    static char text[1024];
    struct dbg_mon_out o = {text, 0, sizeof text};

    start();
    CHECK_EQ(mon_exec(&mon, "hwprobe tsens site 1 2 11", &o, fake_now), MON_OK); /* 0x211ef5600 is not mapped by the fake */
    text[o.len] = 0;
    CHECK(strstr(text, "hwprobe tsens site c1 sub2 idx11 pa=0x211ef5600 fault") != NULL);
}

/* ---- `hwprobe agxmem` (T-MEM, HWQ-A25/Q-A3): the monitor binding of the resolver, over the real cmd_hwprobe
 * dispatch, the real agxmem_readable gate (with mmu_el2_readable stubbed below) and fake_mem as the DRAM.
 * The ADT is a small blob in the raw layout (adt_shim walks it); the PA values are the PROVEN M5 Pro ones. */

/* the mmu_el2_readable the binding's gate calls on this host: pages are readable unless a test denies one */
static u64 mm_denied_page = ~0ULL;

bool mmu_el2_readable(u64 addr)
{
    return !(addr >= mm_denied_page && addr < mm_denied_page + 0x1000);
}

#define AM_GPU  0x10bfffa8000ULL /* the PROVEN /arm-io/sgx pairs (region ids 8/217/52/56) */
#define AM_SHL2 0x10bfff24000ULL
#define AM_FWRT 0x10bfff28000ULL
#define AM_HOFF 0x10bfff20000ULL

static u64 am_gpu_pg[8], am_shl2_pg[0x4000 / 8], am_fwroot_pg[64], am_hoff_pg[0x640 / 8];
static u8 am_adt[1024];

void *adt; /* adt_shim's blob; cmd_hwprobe reads the global */

static u32 am_prop(u32 off, const char *name, u64 val)
{
    u32 len = 8;

    memset(am_adt + off, 0, 36 + 8);
    strncpy((char *)am_adt + off, name, 32);
    memcpy(am_adt + off + 32, &len, 4);
    memcpy(am_adt + off + 36, &val, 8);
    return off + 36 + 8;
}

/* the /arm-io/sgx node with the four pairs, in the raw layout adt_shim.c walks */
static void am_build_adt(bool with_sgx)
{
    static const struct {
        const char *stem;
        u64 base, size;
    } r[] = {
        { "gpu-region", AM_GPU, 0x4000 },
        { "gfx-shared-l2-region", AM_SHL2, 0x4000 },
        { "gfx-shared-region", AM_FWRT, 0x80000 },
        { "gfx-handoff", AM_HOFF, 0x4000 },
    };
    u32 off = 0;

    memset(am_adt, 0, sizeof am_adt);
    *(u32 *)(am_adt + 4) = 1; /* root: one child */
    off = 8;
    *(u32 *)(am_adt + off) = 1; /* arm-io: the name property */
    *(u32 *)(am_adt + off + 4) = with_sgx ? 1 : 0; /* and the sgx child, when asked */
    off += 8;
    off = am_prop(off, "name", 0);
    memcpy(am_adt + off - 8, "arm-io", 7);
    if (with_sgx) {
        char name[64];

        *(u32 *)(am_adt + off) = 1 + 8; /* sgx: name + the 8 properties, no children */
        off += 8;
        off = am_prop(off, "name", 0);
        memcpy(am_adt + off - 8, "sgx", 4);
        for (u32 i = 0; i < 4; i++)
            for (u32 half = 0; half < 2; half++) {
                snprintf(name, sizeof name, "%s-%s", r[i].stem, half ? "size" : "base");
                off = am_prop(off, name, half ? r[i].size : r[i].base);
            }
    }
    adt = am_adt;
    adt_shim_size = sizeof am_adt;
}

static void am_map(bool on)
{
    static bool mapped;

    if (on && !mapped) {
        mapped = true;
        fake_mem_map(AM_GPU, am_gpu_pg, sizeof am_gpu_pg);
        fake_mem_map(AM_SHL2, am_shl2_pg, sizeof am_shl2_pg);
        fake_mem_map(AM_FWRT, am_fwroot_pg, sizeof am_fwroot_pg);
        fake_mem_map(AM_HOFF, am_hoff_pg, sizeof am_hoff_pg);
    }
    memset(am_gpu_pg, 0, sizeof am_gpu_pg);
    memset(am_shl2_pg, 0, sizeof am_shl2_pg);
    memset(am_fwroot_pg, 0, sizeof am_fwroot_pg);
    memset(am_hoff_pg, 0, sizeof am_hoff_pg);
    am_gpu_pg[0] = 0x042fffea00000000ULL;
    am_gpu_pg[1] = 0x0000000000000001ULL;
    am_fwroot_pg[0] = 0x10bfff2c403ULL;
    am_fwroot_pg[2] = 0x0020010bfff244cbULL;
    am_hoff_pg[0xc0] = 0x600dc0deULL; /* handoff[0x600] */
    mm_denied_page = ~0ULL;
}

TEST(hwprobe_mon_agxmem_dispatch_answers_every_row)
{
    static char text[16384];
    struct dbg_mon_out o = {text, 0, sizeof text};
    u64 n = 0, wr0 = fake_mem_writes;

    start();
    am_map(true);
    am_build_adt(true);
    fake_mem_read_hook(count_reads, &n);
    CHECK_EQ(mon_exec(&mon, "hwprobe agxmem", &o, fake_now), MON_OK);
    fake_mem_read_hook(NULL, NULL);
    text[o.len] = 0;
    CHECK(strstr(text, "hwprobe agxmem gpu-region 0x10bfffa8000+0x4000\n") != NULL);
    CHECK(strstr(text, "hwprobe agxmem gfx-shared-l2-region 0x10bfff24000+0x4000\n") != NULL);
    CHECK(strstr(text, "hwprobe agxmem gfx-shared-region 0x10bfff28000+0x80000\n") != NULL);
    CHECK(strstr(text, "hwprobe agxmem gfx-handoff 0x10bfff20000+0x4000\n") != NULL);
    CHECK(strstr(text, "hwprobe agxmem ttbat ctx0: 0x042fffea00000000 0x0000000000000001\n") != NULL);
    CHECK(strstr(text, "hwprobe agxmem shl2: all zero\n") != NULL);
    CHECK(strstr(text, "hwprobe agxmem fwroot[0x0] = 0x0000010bfff2c403\n") != NULL);
    CHECK(strstr(text, "hwprobe agxmem handoff[0x600] = 0x00000000600dc0de\n") != NULL);
    CHECK(strstr(text, "hwprobe agxmem: done\n") != NULL);
    CHECK_EQ(n, 8 + 2048 + 64 + 24); /* exactly the task's reads, nothing else */
    CHECK_EQ(fake_mem_writes, wr0);  /* read-only through the whole binding */
}

TEST(hwprobe_mon_agxmem_gate_refusal_skips_the_walk_only)
{
    static char text[16384];
    struct dbg_mon_out o = {text, 0, sizeof text};
    u64 n = 0;

    start();
    am_map(true);
    am_build_adt(true);
    mm_denied_page = AM_SHL2 + 0x1000; /* the second 4 KiB page of the 16 KiB span */
    fake_mem_read_hook(count_reads, &n);
    CHECK_EQ(mon_exec(&mon, "hwprobe agxmem", &o, fake_now), MON_OK);
    fake_mem_read_hook(NULL, NULL);
    text[o.len] = 0;
    CHECK(strstr(text, "hwprobe agxmem: gfx-shared-l2-region not EL2-readable at EL2, shl2 skipped\n") != NULL);
    CHECK(strstr(text, "hwprobe agxmem ttbat ctx0:") != NULL);
    CHECK(strstr(text, "hwprobe agxmem fwroot[0x0]") != NULL);
    CHECK(strstr(text, "hwprobe agxmem: done\n") != NULL);
}

TEST(hwprobe_mon_agxmem_without_sgx_node_reads_nothing)
{
    static char text[8192];
    struct dbg_mon_out o = {text, 0, sizeof text};
    u64 n = 0;

    start();
    am_map(true);
    am_build_adt(false);
    fake_mem_read_hook(count_reads, &n);
    CHECK_EQ(mon_exec(&mon, "hwprobe agxmem", &o, fake_now), MON_OK);
    fake_mem_read_hook(NULL, NULL);
    text[o.len] = 0;
    CHECK_STR(text, "hwprobe agxmem: /arm-io/sgx not in the ADT, nothing read\n");
    CHECK_EQ(n, 0);
}

TEST(hwprobe_mon_agxmem_takes_no_argument)
{
    static char text[8192];
    struct dbg_mon_out o = {text, 0, sizeof text};
    u64 n = 0;

    start();
    am_map(true);
    am_build_adt(true);
    fake_mem_read_hook(count_reads, &n);
    CHECK_EQ(mon_exec(&mon, "hwprobe agxmem 1", &o, fake_now), MON_ERR);
    fake_mem_read_hook(NULL, NULL);
    text[o.len] = 0;
    CHECK_STR(text, "bad arguments (monitor help)\n");
    CHECK_EQ(n, 0);
}

/* ---- `hwprobe agxstat` (the S1-H2-INIT gate): the monitor binding of the resolver over the real cmd_hwprobe dispatch
 * and fake_mem. The PROVEN M5 words: ps_gfx on/off, CPU_CONTROL 0, UAT enabled, the H1 RVBAR value. ---- */

static u32 as_psgfx, as_cpuctl, as_uaten;
static u64 as_rvbar;

/* the words are mapped once and persist (fake_mem has no unmap): the fault test runs FIRST with with_uaten false, so
 * 0x2300d08000 stays unmapped and its read faults; every later test maps and reads it. The test order is fixed. */
static void as_map(bool with_uaten)
{
    static bool done;

    if (!done) {
        done = true;
        fake_mem_map(0x2300e80110ULL, &as_psgfx, 4);
        fake_mem_map(0x2302600044ULL, &as_cpuctl, 4);
        fake_mem_map(0x2302050000ULL, &as_rvbar, 8);
    }
    if (with_uaten) {
        static bool uaten_done;

        if (!uaten_done) {
            uaten_done = true;
            fake_mem_map(0x2300d08000ULL, &as_uaten, 4);
        }
    }
    as_psgfx = 0x0f0403ffu;            /* GFX on (the measured after word) */
    as_cpuctl = 0x0u;                  /* H1: ASC CPU_CONTROL = 0 */
    as_rvbar = 0x0000010001028001ULL;  /* the H1 RVBAR value */
    as_uaten = 1u;                     /* H1: iBoot enabled the UAT */
}

TEST(hwprobe_mon_agxstat_fault_stops_with_no_later_reads)
{
    static char text[4096];
    struct dbg_mon_out o = {text, 0, sizeof text};
    u64 n = 0;

    start();
    as_map(false); /* uat_enable 0x2300d08000 stays unmapped: the read faults */
    fake_mem_read_hook(count_reads, &n);
    CHECK_EQ(mon_exec(&mon, "hwprobe agxstat", &o, fake_now), MON_OK);
    fake_mem_read_hook(NULL, NULL);
    text[o.len] = 0;
    CHECK(strstr(text, "hwprobe agxstat ps_gfx 0x2300e80110 = 0x0f0403ff\n") != NULL);
    CHECK(strstr(text, "hwprobe agxstat asc_cpu_control 0x2302600044 = 0x00000000\n") != NULL);
    CHECK(strstr(text, "hwprobe agxstat uat_enable 0x2300d08000 fault") != NULL);
    CHECK(strstr(text, "hwprobe agxstat: stop at uat_enable 0x2300d08000, no later reads\n") != NULL);
    CHECK(strstr(text, "hwprobe agxstat: done") == NULL);
    CHECK_EQ(n, 3); /* ps_gfx, asc_cpu_control, uat_enable: rvbar was not read */
}

TEST(hwprobe_mon_agxstat_dispatch_answers_the_rows)
{
    static char text[4096];
    struct dbg_mon_out o = {text, 0, sizeof text};
    u64 n = 0, wr0 = fake_mem_writes;

    start();
    as_map(true);
    fake_mem_read_hook(count_reads, &n);
    CHECK_EQ(mon_exec(&mon, "hwprobe agxstat", &o, fake_now), MON_OK);
    fake_mem_read_hook(NULL, NULL);
    text[o.len] = 0;
    CHECK(strstr(text, "hwprobe agxstat ps_gfx 0x2300e80110 = 0x0f0403ff\n") != NULL);
    CHECK(strstr(text, "hwprobe agxstat asc_cpu_control 0x2302600044 = 0x00000000\n") != NULL);
    CHECK(strstr(text, "hwprobe agxstat uat_enable 0x2300d08000 = 0x00000001\n") != NULL);
    CHECK(strstr(text, "hwprobe agxstat rvbar 0x2302050000 = 0x0000010001028001\n") != NULL);
    CHECK(strstr(text, "hwprobe agxstat: done, GFX on\n") != NULL);
    CHECK_EQ(n, 4);                   /* exactly ps_gfx + the three rows */
    CHECK_EQ(fake_mem_writes, wr0);   /* read-only through the whole binding */
}

TEST(hwprobe_mon_agxstat_gfx_off_stops_after_ps_gfx)
{
    static char text[4096];
    struct dbg_mon_out o = {text, 0, sizeof text};
    u64 n = 0;

    start();
    as_map(true);
    as_psgfx = 0x0f040300u; /* the measured before word: GFX off */
    fake_mem_read_hook(count_reads, &n);
    CHECK_EQ(mon_exec(&mon, "hwprobe agxstat", &o, fake_now), MON_OK);
    fake_mem_read_hook(NULL, NULL);
    text[o.len] = 0;
    CHECK(strstr(text, "hwprobe agxstat ps_gfx 0x2300e80110 = 0x0f040300\n") != NULL);
    CHECK(strstr(text, "hwprobe agxstat: stop, ps_gfx 0x0f040300 bits 7:4 are not 0xf (GFX off); no GPU window read\n") != NULL);
    CHECK(strstr(text, "hwprobe agxstat: done") == NULL);
    CHECK_EQ(n, 1); /* no GPU window read after an off ps_gfx */
}

TEST(hwprobe_mon_agxstat_takes_no_argument)
{
    static char text[4096];
    struct dbg_mon_out o = {text, 0, sizeof text};
    u64 n = 0;

    start();
    as_map(true);
    fake_mem_read_hook(count_reads, &n);
    CHECK_EQ(mon_exec(&mon, "hwprobe agxstat 1", &o, fake_now), MON_ERR);
    fake_mem_read_hook(NULL, NULL);
    text[o.len] = 0;
    CHECK_STR(text, "bad arguments (monitor help)\n");
    CHECK_EQ(n, 0);
}

/* after the sticky-SError test below the flag stays set: this test runs before it */
TEST(hwprobe_mon_agxstat_unchanged)
{
    static char text[4096];
    struct dbg_mon_out o = {text, 0, sizeof text};

    start();
    as_map(true);
    CHECK_EQ(mon_exec(&mon, "hwprobe agxstat", &o, fake_now), MON_OK);
    text[o.len] = 0;
    CHECK(strstr(text, "hwprobe agxstat: done, GFX on\n") != NULL);
}


/* ---- `hwprobe agxlog` (H2-INIT6 P-LOG): the monitor binding of the bounded guest-RAM log-mirror reader over
 * the real cmd_hwprobe dispatch and fake_mem as the guest RAM. The handoff page and the /arm-io/sgx ADT blob
 * are the agxmem fixture above (am_map/am_build_adt); the log page is a separate fake_mem window. Runs before
 * the sticky-SError tests below. ---- */

#define ALOG_PA 0x80000000ULL /* below the UAT 2^42 top: a Windows-owned-RAM PA */

static u8 al_pg[0x4000];

static void al_map(void)
{
    static bool done;

    if (!done) {
        done = true;
        fake_mem_map(ALOG_PA, al_pg, sizeof al_pg);
    }
}

static void al_hdr(u64 next_seq, u32 count)
{
    u32 rsv = 0;

    memset(al_pg, 0, sizeof al_pg);
    memcpy(al_pg + 0x00, &(u64){0x4147584c4f470001ULL}, 8);
    memcpy(al_pg + 0x08, &next_seq, 8);
    memcpy(al_pg + 0x10, &count, 4);
    memcpy(al_pg + 0x14, &rsv, 4);
}

static void al_rec(u32 i, u32 seq, const char *text)
{
    u8 *r = al_pg + 24 + (size_t)i * 192;
    uint16_t len = (uint16_t)strlen(text);

    memset(r, 0, 192);
    memcpy(r, &seq, 4);
    memcpy(r + 4, &len, 2);
    memcpy(r + 8, text, len);
}

TEST(hwprobe_mon_agxlog_dispatch_answers_the_records)
{
    static char text[AGXLOG_MIN_CAP];
    struct dbg_mon_out o = {text, 0, sizeof text};
    u64 n = 0, wr0 = fake_mem_writes;

    start();
    al_map();
    am_map(true);
    am_build_adt(true);
    am_hoff_pg[0x10 / 8] = ALOG_PA; /* the KMD published the log PA at handoff+0x10 */
    al_hdr(2, 2);
    al_rec(0, 0, "bring-up stopped at agx_chan_auxtab: 14");
    al_rec(1, 1, "agx: teardown: rtkit disarm did not complete");
    fake_mem_read_hook(count_reads, &n);
    CHECK_EQ(mon_exec(&mon, "hwprobe agxlog", &o, fake_now), MON_OK);
    fake_mem_read_hook(NULL, NULL);
    text[o.len] = 0;
    CHECK(strstr(text, "hwprobe agxlog handoff+0x10 0x10bfff20010 = 0x0000000080000000\n") != NULL);
    CHECK(strstr(text, "hwprobe agxlog log 0x80000000 magic 0x4147584c4f470001\n") != NULL);
    CHECK(strstr(text, "hwprobe agxlog log 0x80000000 count 2\n") != NULL);
    CHECK(strstr(text, "hwprobe agxlog rec0 seq=0 bring-up stopped at agx_chan_auxtab: 14\n") != NULL);
    CHECK(strstr(text, "hwprobe agxlog rec1 seq=1 agx: teardown: rtkit disarm did not complete\n") != NULL);
    CHECK(strstr(text, "hwprobe agxlog: done, 2 records\n") != NULL);
    CHECK_EQ(n, 17);                /* +0x10, 3 header qwords, 2 record headers, 5 + 6 text qwords */
    CHECK_EQ(fake_mem_writes, wr0); /* read-only through the whole binding */
}

TEST(hwprobe_mon_agxlog_not_published_is_a_factual_stop)
{
    static char text[AGXLOG_MIN_CAP];
    struct dbg_mon_out o = {text, 0, sizeof text};
    u64 n = 0;

    start();
    al_map();
    am_map(true); /* +0x10 reads 0: the KMD ran without the mirror or never got there */
    am_build_adt(true);
    fake_mem_read_hook(count_reads, &n);
    CHECK_EQ(mon_exec(&mon, "hwprobe agxlog", &o, fake_now), MON_OK);
    fake_mem_read_hook(NULL, NULL);
    text[o.len] = 0;
    CHECK(strstr(text, "hwprobe agxlog handoff+0x10 0x10bfff20010 = 0x0000000000000000\n") != NULL);
    /* M1 hang hunt (30847176): with no published PA the reader tries the reserved range's crumb page; the fake map has nothing there, so the page read faults (counted as read 3) */
    CHECK(strstr(text, "hwprobe agxlog: handoff+0x10 = 0, trying the reserved-range crumb page 0x10b56c04000\n") != NULL);
    CHECK(strstr(text, "hwprobe agxlog log 0x10b56c04000 fault esr=0x96000005\n") != NULL);
    CHECK_EQ(n, 3); /* +0x10, then the tail slot +0x3ff8 a firmware-starting ladder publishes at; both 0, then the faulting crumb-page magic */
}

TEST(hwprobe_mon_agxlog_bad_magic_stops_with_no_later_reads)
{
    static char text[AGXLOG_MIN_CAP];
    struct dbg_mon_out o = {text, 0, sizeof text};
    u64 n = 0;

    start();
    al_map();
    am_map(true);
    am_build_adt(true);
    am_hoff_pg[0x10 / 8] = ALOG_PA;
    al_hdr(0, 0);
    memcpy(al_pg + 0x00, &(u64){0x4147584c4f4700eeULL}, 8);
    fake_mem_read_hook(count_reads, &n);
    CHECK_EQ(mon_exec(&mon, "hwprobe agxlog", &o, fake_now), MON_OK);
    fake_mem_read_hook(NULL, NULL);
    text[o.len] = 0;
    CHECK(strstr(text, "hwprobe agxlog log 0x80000000 magic 0x4147584c4f4700ee\n") != NULL);
    CHECK(strstr(text, "hwprobe agxlog: stop, bad magic 0x4147584c4f4700ee, no later reads\n") != NULL);
    CHECK_EQ(n, 2);
}

TEST(hwprobe_mon_agxlog_fault_at_the_log_page_stops)
{
    static char text[AGXLOG_MIN_CAP];
    struct dbg_mon_out o = {text, 0, sizeof text};
    u64 n = 0;

    start();
    am_map(true);
    am_build_adt(true);
    am_hoff_pg[0x10 / 8] = ALOG_PA + 0x8000; /* a PA fake_mem has no window for: the magic read faults */
    fake_mem_read_hook(count_reads, &n);
    CHECK_EQ(mon_exec(&mon, "hwprobe agxlog", &o, fake_now), MON_OK);
    fake_mem_read_hook(NULL, NULL);
    text[o.len] = 0;
    CHECK(strstr(text, "hwprobe agxlog handoff+0x10 0x10bfff20010 = 0x0000000080008000\n") != NULL);
    CHECK(strstr(text, "hwprobe agxlog log 0x80008000 fault esr=") != NULL);
    CHECK(strstr(text, "hwprobe agxlog: stop at log 0x80008000, no later reads\n") != NULL);
    CHECK_EQ(n, 2);
}

TEST(hwprobe_mon_agxlog_takes_no_argument)
{
    static char text[4096];
    struct dbg_mon_out o = {text, 0, sizeof text};
    u64 n = 0;

    start();
    al_map();
    am_map(true);
    am_build_adt(true);
    fake_mem_read_hook(count_reads, &n);
    CHECK_EQ(mon_exec(&mon, "hwprobe agxlog 1", &o, fake_now), MON_ERR);
    fake_mem_read_hook(NULL, NULL);
    text[o.len] = 0;
    CHECK_STR(text, "bad arguments (monitor help)\n");
    CHECK_EQ(n, 0);
}

TEST(hwprobe_mon_agxlog_unchanged)
{
    static char text[AGXLOG_MIN_CAP];
    struct dbg_mon_out o = {text, 0, sizeof text};

    start();
    al_map();
    am_map(true);
    am_build_adt(true);
    am_hoff_pg[0x10 / 8] = ALOG_PA;
    al_hdr(0, 0);
    CHECK_EQ(mon_exec(&mon, "hwprobe agxlog", &o, fake_now), MON_OK);
    text[o.len] = 0;
    CHECK(strstr(text, "hwprobe agxlog: done, 0 records\n") != NULL);
}


/* ---- `info` under AGX_LOG_IN_INFO (H2-INIT6 info-at-stop): the validated hwprobe agxlog answer is appended
 * to the `info` reply, so the run's info-at-stop.txt capture carries the KMD log when the Code43 black panel
 * stops hw-run before --health-extra. Read-only (the same reader, the same rd/gate callbacks as the command).
 * The flag-off build (the plain hwprobe_mon group) pins the byte-identical default: no agxlog text at all. ---- */

#ifdef AGX_LOG_IN_INFO
TEST(hwprobe_mon_info_appends_the_agxlog_records)
{
    static char text[20480];
    struct dbg_mon_out o = {text, 0, sizeof text};

    start();
    al_map();
    am_map(true);
    am_build_adt(true);
    am_hoff_pg[0x10 / 8] = ALOG_PA;
    al_hdr(2, 2);
    al_rec(0, 0, "post-start stop step line");
    al_rec(1, 1, "agx: the irq sources line");
    CHECK_EQ(mon_exec(&mon, "info", &o, fake_now), MON_OK);
    text[o.len] = 0;
    CHECK(strstr(text, "serror: clear\n") != NULL); /* the info body ends where it always ended */
    CHECK(strstr(text, "hwprobe agxlog handoff+0x10 0x10bfff20010 = 0x0000000080000000\n") != NULL);
    CHECK(strstr(text, "hwprobe agxlog rec0 seq=0 post-start stop step line\n") != NULL);
    CHECK(strstr(text, "hwprobe agxlog rec1 seq=1 agx: the irq sources line\n") != NULL);
    CHECK(strstr(text, "hwprobe agxlog: done, 2 records\n") != NULL);
    CHECK(strstr(text, "build:") < strstr(text, "hwprobe agxlog")); /* the info prefix is unchanged and first */
}

TEST(hwprobe_mon_info_bad_log_appends_the_refusal_shape)
{
    static char text[20480];
    struct dbg_mon_out o = {text, 0, sizeof text};

    start();
    al_map();
    am_map(true); /* +0x10 = 0: the KMD never published */
    am_build_adt(true);
    CHECK_EQ(mon_exec(&mon, "info", &o, fake_now), MON_OK);
    text[o.len] = 0;
    CHECK(strstr(text, "serror: clear\n") != NULL);
    CHECK(strstr(text, "hwprobe agxlog handoff+0x10 0x10bfff20010 = 0x0000000000000000\n") != NULL);
    CHECK(strstr(text, "hwprobe agxlog: handoff+0x10 = 0, trying the reserved-range crumb page 0x10b56c04000\n") != NULL); /* 30847176: the crumb-page fallback */

    start();
    al_map();
    am_map(true);
    am_build_adt(true);
    am_hoff_pg[0x10 / 8] = ALOG_PA;
    al_hdr(0, 0);
    memcpy(al_pg + 0x00, &(u64){0x4147584c4f4700eeULL}, 8); /* a bad magic: the same refusal as the command */
    o.len = 0;
    CHECK_EQ(mon_exec(&mon, "info", &o, fake_now), MON_OK);
    text[o.len] = 0;
    CHECK(strstr(text, "hwprobe agxlog log 0x80000000 magic 0x4147584c4f4700ee\n") != NULL);
    CHECK(strstr(text, "hwprobe agxlog: stop, bad magic 0x4147584c4f4700ee, no later reads\n") != NULL);
}
#else
TEST(hwprobe_mon_info_has_no_agxlog_without_the_flag)
{
    static char text[4096];
    struct dbg_mon_out o = {text, 0, sizeof text};

    start();
    al_map();
    am_map(true);
    am_build_adt(true);
    am_hoff_pg[0x10 / 8] = ALOG_PA; /* even with a published log PA, the default reply must not change */
    al_hdr(1, 1);
    al_rec(0, 0, "must not leak into info");
    CHECK_EQ(mon_exec(&mon, "info", &o, fake_now), MON_OK);
    text[o.len] = 0;
    CHECK(strstr(text, "build:") != NULL);
    CHECK(strstr(text, "serror: clear\n") != NULL);
    CHECK(strstr(text, "hwprobe agxlog") == NULL); /* the default `info` reply is byte-identical: no append */
}
#endif

TEST(hwprobe_mon_plain_unchanged)
{
    static char text[4096];
    struct dbg_mon_out o = {text, 0, sizeof text};

    start();
    CHECK_EQ(mon_exec(&mon, "hwprobe", &o, fake_now), MON_OK);
    text[o.len] = 0;
    CHECK(strncmp(text, "hwprobe: rows 7 read-only\n", 26) == 0);
}

/* ---- `hwprobe gpu` / `gpu` (the hazard list 13): the read-only GPU / ASC dump of a hung guest, over the real dispatch, the real readability gate and fake_mem as the DRAM. The crash buffer,
 * the ring and the recovery block are host buffers mapped at fixed PAs; the text of the crash log and the ring tail is core/agx_diag_fmt.c (the same code the KMD runs). ---- */

#define GP_CRASH 0x10a1c000ULL
#define GP_RING_H 0x10a20000ULL
#define GP_RING_D 0x10a30000ULL
#define GP_REC 0x10a50000ULL
#define GP_SLOTS 16u

static u32 gp_asc_status, gp_asc_idle;
static u64 gp_mmu_stat, gp_mmu_addr;
static u8 gp_crash[0x2000] __attribute__((aligned(8)));
static u32 gp_hdr[12];
static u8 gp_ring[GP_SLOTS * 0x48] __attribute__((aligned(8)));
static u8 gp_rec[0x5000] __attribute__((aligned(8)));

static void gp_put32(u8 *p, u32 v) { memcpy(p, &v, 4); }

static void gp_map(void)
{
    static bool done;

    as_map(true);
    if (!done) {
        done = true;
        fake_mem_map(0x2302600048ULL, &gp_asc_status, 4);
        fake_mem_map(0x2302608000ULL, &gp_asc_idle, 4);
        fake_mem_map(0x230000d8c0ULL, &gp_mmu_stat, 8);
        fake_mem_map(0x230000d8c8ULL, &gp_mmu_addr, 8);
        fake_mem_map(GP_CRASH, gp_crash, sizeof gp_crash);
        fake_mem_map(GP_RING_H, gp_hdr, sizeof gp_hdr);
        fake_mem_map(GP_RING_D, gp_ring, sizeof gp_ring);
        fake_mem_map(GP_REC, gp_rec, sizeof gp_rec);
    }
    gp_asc_status = 0x2;
    gp_asc_idle = 0x3;
    gp_mmu_stat = 0x11;
    gp_mmu_addr = 0x1234;
    memset(gp_crash, 0xef, sizeof gp_crash);
    memset(gp_ring, 0, sizeof gp_ring);
    memset(gp_hdr, 0, sizeof gp_hdr);
    memset(gp_rec, 0, sizeof gp_rec);
}

static void gp_crash_present(void)
{
    gp_put32(gp_crash, 0x434c4845); gp_put32(gp_crash + 4, 0x303); gp_put32(gp_crash + 8, 0x9c0); gp_put32(gp_crash + 12, 0x804);
    memcpy(gp_crash + 0x40, "RTKit_OS-3514.60.8", 18);
    gp_put32(gp_crash + 0xc0, 0x43726738);
    gp_put32(gp_crash + 0x1d8, 0x0001a9c8); gp_put32(gp_crash + 0x1dc, 0xfffffc00);
    gp_put32(gp_crash + 0x400, 0x001030e8); gp_put32(gp_crash + 0x404, 0xfffffc04); gp_put32(gp_crash + 0x410, 0x96000006);
}

TEST(hwprobe_gpu_dumps_the_words_the_crash_log_the_ring_and_the_recovery_block_read_only)
{
    static char text[16384];
    struct dbg_mon_out o = {text, 0, sizeof text};
    u64 wr0;

    start();
    gp_map();
    gp_crash_present();
    gp_put32(gp_ring, 4);               /* slot 0: a type-4 fault entry */
    gp_put32(gp_ring + 4, 0xabcd);
    gp_put32(gp_ring + 0x48, 1);        /* slot 1: a stamp entry */
    gp_hdr[0] = 1;                      /* the host consumed slot 0 */
    gp_hdr[8] = 2;                      /* the firmware wrote slots 0 and 1 */
    gp_put32(gp_rec + 0x4ad0, 7);
    gp_put32(gp_rec + 0x4ae0, 2);
    gp_put32(gp_rec + 0x4af0, 1);
    gp_put32(gp_rec + 0x4b00, 0x55);
    wr0 = fake_mem_writes;
    CHECK_EQ(mon_exec(&mon, "hwprobe gpu crash 0x10a1c000 ring 0x10a20000 0x10a30000 16 2 rec 0x10a50000", &o, fake_now), MON_OK);
    text[o.len] = 0;
    CHECK(strstr(text, "hwprobe gpu: read-only\n") != NULL);
    CHECK(strstr(text, "hwprobe gpu ps_gfx 0x2300e80110 = 0x0f0403ff\n") != NULL);
    CHECK(strstr(text, "hwprobe gpu asc_cpu_control 0x2302600044 = 0x00000000\n") != NULL);
    CHECK(strstr(text, "hwprobe gpu asc_cpu_status 0x2302600048 = 0x00000002\n") != NULL);
    CHECK(strstr(text, "hwprobe gpu asc_idle_status 0x2302608000 = 0x00000003\n") != NULL);
    CHECK(strstr(text, "hwprobe gpu mmu_fault_stat 0x230000d8c0 = 0x0000000000000011\n") != NULL);
    CHECK(strstr(text, "hwprobe gpu mmu_fault_addr 0x230000d8c8 = 0x0000000000001234\n") != NULL);
    CHECK(strstr(text, "hwprobe gpu rvbar 0x2302050000 = 0x0000010001028001\n") != NULL);
    CHECK(strstr(text, "GPUDIAG crash fw0: CLHE at 0x10a1c000 version=771 size=0x9c0 flags=0x804\n") != NULL);
    CHECK(strstr(text, "GPUDIAG crash fw0: FIRMWARE CRASHED pc=0xfffffc000001a9c8") != NULL);
    CHECK(strstr(text, "GPUDIAG crash fw0 text: RTKit_OS-3514.60.8\n") != NULL);
    CHECK(strstr(text, "GPUDIAG ev0 ring: slots=16 read=1 write=2 consumed=0 proto_err=0 unconsumed=1\n") != NULL);
    CHECK(strstr(text, "GPUDIAG ev0[1]* t=1 ") != NULL);
    CHECK(strstr(text, "GPUDIAG ev0[0]  t=4 0x0000abcd") != NULL);
    CHECK(strstr(text, "hwprobe gpu rec 0x10a50000 count=0x7 state=0x2 host=0x1 prog=0x55\n") != NULL);
    CHECK(strstr(text, "hwprobe gpu: done\n") != NULL);
    CHECK_EQ(fake_mem_writes, wr0); /* read only through the whole command */
}

TEST(hwprobe_gpu_alias_without_parts_is_just_the_words)
{
    static char text[8192];
    struct dbg_mon_out o = {text, 0, sizeof text};
    u64 n = 0;

    start();
    gp_map();
    fake_mem_read_hook(count_reads, &n);
    CHECK_EQ(mon_exec(&mon, "gpu", &o, fake_now), MON_OK);
    fake_mem_read_hook(NULL, NULL);
    text[o.len] = 0;
    CHECK(strstr(text, "hwprobe gpu ps_gfx 0x2300e80110 = 0x0f0403ff\n") != NULL);
    CHECK(strstr(text, "hwprobe gpu: done\n") != NULL);
    CHECK(strstr(text, "GPUDIAG") == NULL);
    CHECK_EQ(n, 8); /* ps_gfx + the seven rows */
}

TEST(hwprobe_gpu_gfx_off_skips_the_window_but_still_reads_the_dram_parts)
{
    static char text[16384];
    struct dbg_mon_out o = {text, 0, sizeof text};

    start();
    gp_map();
    as_psgfx = 0x0f040300u;
    gp_crash_present();
    CHECK_EQ(mon_exec(&mon, "hwprobe gpu crash 0x10a1c000", &o, fake_now), MON_OK);
    text[o.len] = 0;
    CHECK(strstr(text, "hwprobe gpu: GFX off (ps_gfx bits 7:4 are not 0xf), no GPU window read\n") != NULL);
    CHECK(strstr(text, "asc_cpu_control") == NULL);
    CHECK(strstr(text, "FIRMWARE CRASHED") != NULL);
}

TEST(hwprobe_gpu_the_fill_without_a_header_and_a_denied_page)
{
    static char text[8192];
    struct dbg_mon_out o = {text, 0, sizeof text};

    start();
    gp_map();
    CHECK_EQ(mon_exec(&mon, "hwprobe gpu crash 0x10a1c000", &o, fake_now), MON_OK);
    text[o.len] = 0;
    CHECK(strstr(text, "GPUDIAG crash fw0: no CLHE header at 0x10a1c000, first words 0xefefefef 0xefefefef") != NULL);
    mm_denied_page = GP_RING_D;
    o.len = 0;
    CHECK_EQ(mon_exec(&mon, "hwprobe gpu ring 0x10a20000 0x10a30000 16", &o, fake_now), MON_OK);
    mm_denied_page = ~0ULL;
    text[o.len] = 0;
    CHECK(strstr(text, "hwprobe gpu ring: hdr 0x10a20000 data 0x10a30000 slots 16: bad arguments or not EL2-readable, skipped\n") != NULL);
    CHECK(strstr(text, "hwprobe gpu: done\n") != NULL);
}

TEST(hwprobe_gpu_bad_arguments_read_nothing)
{
    static char text[1024];
    struct dbg_mon_out o = {text, 0, sizeof text};
    u64 n = 0;
    static const char *const bad[] = {"hwprobe gpu crash", "hwprobe gpu crash zz", "hwprobe gpu crash 0", "hwprobe gpu ring 1 2", "hwprobe gpu ring 0x10 0x20 0",
                                      "hwprobe gpu ring 0x10 0x20 100000", "hwprobe gpu rec", "hwprobe gpu frob 1", "hwprobe gpu crash 0x10 crash 0x20"};

    start();
    gp_map();
    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        o.len = 0;
        n = 0;
        fake_mem_read_hook(count_reads, &n);
        CHECK_EQ(mon_exec(&mon, bad[i], &o, fake_now), MON_ERR);
        fake_mem_read_hook(NULL, NULL);
        CHECK_EQ(n, 0);
    }
}

static void gp_fault_ring(u64 addr, u64 len, void *ctx)
{
    (void)len;
    (void)ctx;
    if (addr == GP_RING_D + 0x48)
        fake_mem_fault(GP_RING_D + 0x48, 8);
}

TEST(hwprobe_gpu_a_fault_in_the_ring_ends_the_command_with_no_later_reads)
{
    static char text[16384];
    struct dbg_mon_out o = {text, 0, sizeof text};

    start();
    gp_map();
    gp_hdr[8] = 2;
    gp_put32(gp_ring, 4);
    fake_mem_read_hook(gp_fault_ring, NULL);
    CHECK_EQ(mon_exec(&mon, "hwprobe gpu ring 0x10a20000 0x10a30000 16 2 rec 0x10a50000", &o, fake_now), MON_OK);
    fake_mem_read_hook(NULL, NULL);
    text[o.len] = 0;
    CHECK(strstr(text, "hwprobe gpu ring_data 0x10a30048 fault") != NULL);
    CHECK(strstr(text, "hwprobe gpu: stop at ring_data 0x10a30048, no later reads\n") != NULL);
    CHECK(strstr(text, "hwprobe gpu rec") == NULL);
    CHECK(strstr(text, "hwprobe gpu: done") == NULL);
}

TEST(zz_hwprobe_mon_serror_during_walk)
{
    static char text[4096];
    struct dbg_mon_out o = {text, 0, sizeof text};

    start();
    fake_mem_map(0x210e20020ULL, &h_psc[0], 8);
    fake_mem_map(0x211e20020ULL, &h_psc[1], 8);
    fake_mem_read_hook(raise_serror_on_psc1, NULL);
    CHECK_EQ(mon_exec(&mon, "hwprobe", &o, fake_now), MON_OK);
    fake_mem_read_hook(NULL, NULL);
    text[o.len] = 0;
    CHECK_STR(text,
              "hwprobe: rows 7 read-only\n"
              "hwprobe PSC0 0x210e20020 = 0x0000000000000006\n"
              "hwprobe PSC1 0x211e20020 serror\n");
}

TEST(zz_hwprobe_mon_serror_pending_before_walk)
{
    static char text[4096];
    struct dbg_mon_out o = {text, 0, sizeof text};
    u64 n = 0;

    start();
    fake_mem_set_serror(true); /* sticky: nothing after this test may expect a clean flag */
    fake_mem_read_hook(count_reads, &n);
    CHECK_EQ(mon_exec(&mon, "hwprobe", &o, fake_now), MON_OK);
    fake_mem_read_hook(NULL, NULL);
    text[o.len] = 0;
    CHECK_STR(text, "hwprobe: serror pending before the walk, nothing read\n");
    CHECK_EQ(n, 0);
}

/* after the sticky-SError test above: the pending check applies to the ptd form as well */
TEST(zz_hwprobe_mon_ptd_serror_pending_before_walk)
{
    static char text[4096];
    struct dbg_mon_out o = {text, 0, sizeof text};
    u64 n = 0;

    start();
    fake_mem_set_serror(true);
    fake_mem_read_hook(count_reads, &n);
    CHECK_EQ(mon_exec(&mon, "hwprobe ptd", &o, fake_now), MON_OK);
    fake_mem_read_hook(NULL, NULL);
    text[o.len] = 0;
    CHECK_STR(text, "hwprobe: serror pending before the walk, nothing read\n");
    CHECK_EQ(n, 0);
}

/* after the sticky-SError test above: the pending check applies to the tsens form as well */
TEST(zz_hwprobe_mon_tsens_serror_pending_before_walk)
{
    static char text[4096];
    struct dbg_mon_out o = {text, 0, sizeof text};
    u64 n = 0;

    start();
    fake_mem_set_serror(true);
    fake_mem_read_hook(count_reads, &n);
    CHECK_EQ(mon_exec(&mon, "hwprobe tsens", &o, fake_now), MON_OK);
    fake_mem_read_hook(NULL, NULL);
    text[o.len] = 0;
    CHECK_STR(text, "hwprobe: serror pending before the walk, nothing read\n");
    CHECK_EQ(n, 0);
}
