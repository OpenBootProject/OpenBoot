/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

/* The pre-launch bench of (design U7, U12, U21). EL2 only, before the jump, NVME_BENCH=1 images: reads through the hardware
 * back end of nvme.c (tags 2..33, PRP lists), the same registers the mediator will use. Nothing here sends anything but READ. */

#include "dbg/dbg_util.h"
#include "malloc.h"
#include "memory.h"
#include "nvme.h"
#include "nvme_bench.h"
#include "nvme_bench_core.h"
#include "nvme_med.h"
#include "nvme_s1.h"
#include "string.h"
#include "utils.h"

#define B_NSID       1
#define B_READ       0x02u
#define B_TAGS       32u
#define B_PAGE       4096u
#define B_BIG        (1u << 20)
#define B_SEQ_BYTES  (256ull << 20)
#define B_RAND_IOS   10000u
#define B_REGION     (64ull << 20)
#define B_STALL_US   10000000ull /* no completion for 10 s: the bench gives up */
#define B_SEED       0x4F42414E53ull
#define B_COH_LBA    2

/* layout of the top 64 MiB: 32 data slots of 1 MiB, 32 PRP list pages, the coherence and SART buffers */
#define B_LISTS      ((u64)B_TAGS * B_BIG)
#define B_COH_A      (B_LISTS + (u64)B_TAGS * B_PAGE)
#define B_COH_B      (B_COH_A + B_PAGE)
#define B_GUEST_BUF  (B_COH_B + B_PAGE)

static u8 *region;

static u64 now_us(void)
{
    return ticks_to_usecs(get_ticks());
}

/* READ of `pages` 4 KiB blocks at lba into buf; PRP2 is the second page or, above two pages, the list page `list`. */
static void submit(u32 slot, u64 lba, u32 pages, u8 *buf, u64 *list)
{
    struct nvme_sqe s;

    memset(&s, 0, sizeof(s));
    s.cdw0 = B_READ | (slot + VANS_HW_TAG_BASE) << 16;
    s.nsid = B_NSID;
    s.prp1 = (u64)buf;
    if (pages == 2) {
        s.prp2 = (u64)buf + B_PAGE;
    } else if (pages > 2) {
        for (u32 i = 1; i < pages; i++)
            list[i - 1] = (u64)buf + (u64)i * B_PAGE;
        dc_civac_range(list, (pages - 1) * 8);
        s.prp2 = (u64)list;
    }
    s.cdw10 = (u32)lba;
    s.cdw11 = (u32)(lba >> 32);
    s.cdw12 = pages - 1;
    nvme_hw_submit(NULL, slot + VANS_HW_TAG_BASE, &s, pages * B_PAGE, false);
}

static void hw_submit(void *ctx, u32 slot, u64 lba, u32 pages)
{
    (void)ctx;
    submit(slot, lba, pages, region + (u64)slot * B_BIG, (u64 *)(region + B_LISTS) + (u64)slot * (B_PAGE / 8));
}

static bool hw_reap(void *ctx, struct nvme_cqe *c)
{
    (void)ctx;
    return nvme_hw_reap(NULL, c);
}

static void hw_drain(void *ctx)
{
    (void)ctx;
    nvme_hw_rtkit_drain();
}

static bool hw_crashed(void *ctx)
{
    (void)ctx;
    return nvme_hw_crashed();
}

static u64 hw_now(void *ctx)
{
    (void)ctx;
    return now_us();
}

static const struct bench_hw hw = {.submit = hw_submit, .reap = hw_reap, .drain = hw_drain, .crashed = hw_crashed, .now_us = hw_now};

/* a run too short for the microsecond clock must not divide by zero */
static u64 us_nz(u64 us)
{
    return us ? us : 1;
}

/* total reads of `pages` blocks at `depth` (bench_run_reads), the random sequence seeded alike for every run. False if the bench gave up. */
static bool run_reads(struct bench_run *r, u32 depth, u32 total, u32 pages, bool seq, u64 nsze)
{
    return bench_run_reads(&hw, r, depth, total, pages, seq, nsze, B_SEED, B_STALL_US);
}

/* A failed run says where it stopped: the next boot reads this line instead of guessing (instrumentation for the G2b duplicate tag 31, cause open). */
static void print_failure(const char *what, const struct bench_run *r)
{
    u32 n = r->trail_n < BENCH_TRAIL ? r->trail_n : BENCH_TRAIL, first = r->trail_n - n;

    printf("nvme-perf: fail %s issued %u done %u inflight %u live 0x%x bad %u spurious %u inval-bad %u crash %u\n", what, r->issued, r->done,
           r->inflight, r->live, r->bad, r->spurious, nvme_hw_inval_failed(), nvme_hw_crashed());
    printf("nvme-perf: trail (oldest first, S submit, R reaped, X reaped but not in flight) tags");
    for (u32 i = 0; i < n; i++) {
        u8 e = r->trail[(first + i) % BENCH_TRAIL];

        printf(" %c%u", e & 0x40 ? 'X' : e & 0x80 ? 'R' : 'S', e & 0x3F);
    }
    printf("\n");
}

/* The line the maintainer's pass is read from (review I2): "verdict pass" only when no run saw a bad or spurious completion, TCB_STAT stayed 0 after
 * every INVAL and both SART probe reads matched; the qd lines above it are not a pass criterion. */
static void print_verdict(const struct bench_verdict *v, bool sart_ok)
{
    printf("nvme-perf: verdict %s runs %u bad %u spurious %u inval-bad %u sart-ok %u\n", bench_verdict_pass(v, nvme_hw_inval_failed(), sart_ok) ? "pass" : "FAIL",
           v->runs, v->bad, v->spurious, nvme_hw_inval_failed(), sart_ok);
}

/* One 4 KiB read through slot 0; true when it completed without an error status. */
static bool read_one(u64 lba, void *buf)
{
    struct nvme_cqe c;
    u64 last = now_us();

    submit(0, lba, 1, buf, NULL);
    for (;;) {
        nvme_hw_rtkit_drain();
        if (nvme_hw_crashed())
            return false;
        if (nvme_hw_reap(NULL, &c))
            return c.cid == VANS_HW_TAG_BASE && !(c.status >> 1);
        if (now_us() - last > B_STALL_US)
            return false;
    }
}

bool nvme_bench_run(u64 ram_base, u64 ram_size)
{
    struct bench_run r;
    struct bench_verdict verdict = {0};
    u64 nsze;
    u32 lbads, ref = 0;
    bool ref_ok, el2_ok, guest_ok, sart_ok = false;

    if (!nvme_s1_geometry(&nsze, &lbads) || lbads != 12 || ram_size < 2 * B_REGION) {
        printf("nvme-perf: not run (needs S1 up, 4096-byte LBAs and a window of 128 MiB)\n");
        return false;
    }
    region = (u8 *)((ram_base + ram_size - B_REGION) & ~(u64)(B_PAGE - 1));
    dc_civac_range(region, B_REGION); /* no dirty line of ours is left over a buffer the controller writes */

    if (!run_reads(&r, B_TAGS, (u32)(B_SEQ_BYTES / B_BIG), B_BIG / B_PAGE, true, nsze)) {
        print_failure("seq-rd", &r);
        goto fail;
    }
    bench_verdict_add(&verdict, &r);
    printf("nvme-perf: seq-rd 256MiB qd32 1MiB %lu ms %lu MB/s\n", r.elapsed_us / 1000, (u64)(B_SEQ_BYTES / us_nz(r.elapsed_us)));
    if (r.bad)
        printf("nvme-perf: seq-rd bad completions %u\n", r.bad);

    if (!run_reads(&r, 1, B_RAND_IOS, 1, false, nsze)) {
        print_failure("rd4k-qd1", &r);
        goto fail;
    }
    bench_verdict_add(&verdict, &r);
    printf("nvme-perf: rd4k qd1 %u ios avg %lu us max %u us\n", B_RAND_IOS, r.sum_lat_us / B_RAND_IOS, r.max_lat_us);
    if (r.bad)
        printf("nvme-perf: rd4k qd1 bad completions %u\n", r.bad);

    /* The two probes run before the deep random reads, so one boot answers them even if those fail again. */
    /* U21: does the controller's DMA snoop the CPU caches? A is read after a clean+invalidate, so its CRC is what memory holds. B holds
     * dirty 0xA5 lines when the DMA lands: a snooping DMA invalidates or updates them, a non-snooping one leaves them in the cache. */
    u8 *a = region + B_COH_A, *b = region + B_COH_B;

    dc_civac_range(a, B_PAGE);
    ref_ok = read_one(B_COH_LBA, a);
    if (ref_ok)
        ref = dbg_crc32(0, a, B_PAGE);
    memset(b, 0xA5, B_PAGE);
    if (ref_ok && read_one(B_COH_LBA, b)) {
        u32 cached = dbg_crc32(0, b, B_PAGE);

        printf("nvme-coh: snoop=%u ref=0x%x cached=0x%x\n", cached == ref, ref, cached);
    } else {
        printf("nvme-coh: read failed\n");
    }
    dc_civac_range(b, B_PAGE);

    /* U7: SART gates the DMA window of the coprocessor. The EL2 heap is the proven target (nvme_read); the guest RAM page is the question. */
    u8 *heap = memalign(B_PAGE, B_PAGE), *g = region + B_GUEST_BUF;

    el2_ok = guest_ok = false;
    if (heap && ref_ok) {
        memset(heap, 0x5A, B_PAGE);
        dc_civac_range(heap, B_PAGE);
        el2_ok = read_one(B_COH_LBA, heap) && dbg_crc32(0, heap, B_PAGE) == ref;
        memset(g, 0x5A, B_PAGE);
        dc_civac_range(g, B_PAGE);
        guest_ok = read_one(B_COH_LBA, g);
        dc_civac_range(g, B_PAGE);
        guest_ok = guest_ok && dbg_crc32(0, g, B_PAGE) == ref;
    }
    free(heap);
    sart_ok = el2_ok && guest_ok;
    printf("nvme-sart: el2-buf ok=%u guest-ram ok=%u\n", el2_ok, guest_ok);

    /* Random 4 KiB reads at rising depth, the deepest last: the first depth that fails is the answer, and the lines above it are already printed.
     * Slots leave the free list in the order they were freed, so below depth 32 a tag is not reused until the others have been. */
    static const u32 depths[] = {4, 16, 31, B_TAGS};

    for (u32 i = 0; i < sizeof(depths) / sizeof(depths[0]); i++) {
        char what[24];

        if (!run_reads(&r, depths[i], B_RAND_IOS, 1, false, nsze)) {
            snprintf(what, sizeof(what), "rd4k-qd%u", depths[i]);
            print_failure(what, &r);
            goto fail;
        }
        bench_verdict_add(&verdict, &r);
        printf("nvme-perf: rd4k qd%u %u ios %lu kIOPS\n", depths[i], B_RAND_IOS, (u64)B_RAND_IOS * 1000 / us_nz(r.elapsed_us));
        if (r.bad)
            printf("nvme-perf: rd4k qd%u bad completions %u\n", depths[i], r.bad);
    }
    print_verdict(&verdict, sart_ok);
    return true;

fail:
    printf("nvme-perf: bench gave up (stall or RTKit crash=%u)\n", nvme_hw_crashed());
    print_verdict(&verdict, sart_ok);
    return false;
}
