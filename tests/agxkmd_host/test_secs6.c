// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* SECS6 (SECS6-DESIGN.md): the UMA pool guard (UmaGuard), the P-SNAP instrumentation (PSnap, agxlog -S) and RFaultAttr.  Safety logic, so the tests go with the code (project rule).
 *
 * The legitimate states are modelled on the package 161 UmaTrace log (UMA slot 0 word 1 = head | tail << 32 moves between render jobs, words 0 and 2..7 never change, tail - head = pages at
 * every logged boundary: ./scratch/h-artifacts/m2/agx-int-161-hw/run/{trace-00,b1-x}.txt, 0x...90 / 0x...160 / 0x...2cc0 with tail = head + 0x8000).
 * Nothing here is a hardware word that the validator accepts: no R10 gate is touched. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "fake_os.h"
#include "agx_gpu.h"
#include "agx_umag.h"
#include "agx_secnext.h"

/* ---- the pure logic, on a small ring so every rule and every wrap is cheap ---- */
#define SP 8u   /* pages */
#define SR 16u  /* ring entries */
#define SB 2u   /* blocks */
#define SQ 64u  /* block-list qwords */
#define SU 0x7200400000ull

static const struct agx_umag_geom G = {SU, SP, SR, SB, 4u * 4096u, SQ};
static uint64_t tab[AGX_UMAG_TABLE_QW], ring[SR], blk[SQ], gold[AGX_UMAG_GOLD_QW];
static uint32_t bm[1024];

static void model_init(void)
{
    memset(tab, 0, sizeof tab);
    memset(ring, 0, sizeof ring);
    memset(blk, 0, sizeof blk);
    for (uint32_t s = 0; s < AGX_UMAG_SLOTS; s++)
        for (uint32_t w = 0; w < AGX_UMAG_SLOT_QW; w++)
            gold[s * AGX_UMAG_SLOT_QW + w] = w == 1 ? 0 : 0x1000ull * (s + 1) + w; /* any constants: the rule only compares */
    for (uint32_t i = 0; i < AGX_UMAG_GOLD_QW; i++)
        tab[i] = gold[i];
    for (uint32_t s = 0; s < AGX_UMAG_SLOTS; s++)
        tab[s * AGX_UMAG_SLOT_QW + 1] = (uint64_t)(SP % SR) << 32; /* head 0, tail P % R (agx_uma_state_ring) */
    for (uint32_t i = 0; i < SP; i++)
        ring[i] = agx_umag_canon(&G, i);
    for (uint32_t n = 0; n < SB; n++)
        blk[n] = (SU + (uint64_t)n * G.block_bytes) & AGX_UMAG_ADDR_MASK;
}

static uint32_t check(struct agx_umag_res *r)
{
    return agx_umag_check(&G, tab, ring, blk, gold, bm, r);
}

static uint32_t head(void) { return agx_umag_head(tab[1]); }

/* one job the way the hardware does it: take n pages at the head, give them back (in any order) at the tail */
static void model_job(uint32_t n, uint32_t shuffle)
{
    uint32_t h = head(), t = agx_umag_tail(tab[1]);
    uint64_t taken[SP];

    for (uint32_t i = 0; i < n; i++) {
        taken[i] = ring[(h + i) % SR];
        ring[(h + i) % SR] = shuffle ? 0 : ring[(h + i) % SR]; /* a stale entry the next lap overwrites */
    }
    for (uint32_t i = 0; i < n; i++) /* returned in the same or in the reverse order */
        ring[(t + i) % SR] = taken[shuffle ? n - 1 - i : i];
    h = (h + n) % SR;
    t = (t + n) % SR;
    tab[1] = (uint64_t)t << 32 | h; /* SECNEXT: slot 1 stays at its init word (head 0, tail P % R) */
}

TEST(legitimate_states_pass_all_rules)
{
    model_init();
    CHECK_EQ(check(NULL), 0); /* the init state: entries outside the window are zero */
    for (uint32_t i = 0; i < 400; i++) {
        uint32_t n = 1 + (i * 5u) % SP; /* 1..8: also the whole pool at once */

        model_job(n, i % 3u);
        if (check(NULL) != 0) {
            struct agx_umag_res r = {0};
            (void)check(&r);
            printf("job %u n %u head %u: rule %u at %d value 0x%llx\n", i, n, head(), r.rule, r.at, (unsigned long long)r.val);
        }
        CHECK_EQ(check(NULL), 0);
    }
}

TEST(the_161_trace_values_hold_for_the_real_geometry)
{
    /* UMA slot 0 word 1 of the package 161 log: head in the low half, tail = head + pages in the high half */
    static const uint64_t w1[] = {0x0000809000000090ull, 0x0000816000000160ull, 0x0000acc000002cc0ull};
    const uint32_t P = AGX_KSM_UMA_PAGES, R = AGX_KSM_UMA_RING_ENTRIES;

    for (unsigned i = 0; i < sizeof w1 / sizeof w1[0]; i++) {
        CHECK(agx_umag_head(w1[i]) < R && agx_umag_tail(w1[i]) < R);
        CHECK_EQ((agx_umag_tail(w1[i]) + R - agx_umag_head(w1[i])) % R, P);
    }
}

TEST(rule1_a_changed_descriptor_word_or_a_nonzero_slot)
{
    struct agx_umag_res r = {0};

    model_init();
    tab[7] ^= 1; /* slot 0 word 7 */
    CHECK_EQ(check(&r), AGX_UMAG_R_TABLE);
    CHECK_EQ(r.at, 7);
    model_init();
    tab[8 + 0] ^= 0x80; /* slot 1 word 0 */
    CHECK_EQ(check(&r), AGX_UMAG_R_TABLE);
    CHECK_EQ(r.at, 8);
    model_init();
    tab[16] = 1; /* slot 2 */
    CHECK_EQ(check(&r), AGX_UMAG_R_TABLE);
    CHECK_EQ(r.at, 16);
    model_init();
    tab[AGX_UMAG_TABLE_QW - 1] = 5; /* the last slot */
    CHECK_EQ(check(&r), AGX_UMAG_R_TABLE);
    CHECK_EQ(r.at, (int)AGX_UMAG_TABLE_QW - 1);
}

TEST(rule2_head_tail)
{
    struct agx_umag_res r = {0};

    model_init();
    tab[1] = (uint64_t)(SP + 1) << 32; /* tail - head = P + 1 */
    CHECK_EQ(check(&r), AGX_UMAG_R_HEADTAIL);
    CHECK_EQ(r.at, 1);
    model_init();
    tab[9] = (uint64_t)SR << 32 | 0; /* slot 1's tail out of the ring: SECNEXT's slot-1 init rule (rule 1) comes first */
    CHECK_EQ(check(&r), AGX_UMAG_R_TABLE);
    CHECK_EQ(r.at, 9);
    model_init();
    tab[1] = (uint64_t)(SP) << 32 | SR; /* head out of the ring */
    CHECK_EQ(check(&r), AGX_UMAG_R_HEADTAIL);
    model_init();
    tab[1] = 3ull << 32 | 11; /* wrapped: 3 - 11 mod 16 = 8 = P: legitimate by rule 2 (rule 5 then looks at the window) */
    for (uint32_t i = 0; i < SR; i++)
        ring[i] = agx_umag_canon(&G, i % SP);
    CHECK_EQ(check(&r), 0);
}

TEST(rule3_block_list)
{
    struct agx_umag_res r = {0};

    model_init();
    blk[1] += 0x1000;
    CHECK_EQ(check(&r), AGX_UMAG_R_BLOCKS);
    CHECK_EQ(r.at, 1);
    model_init();
    blk[SB] = SU; /* an entry after the last block must be zero */
    CHECK_EQ(check(&r), AGX_UMAG_R_BLOCKS);
    CHECK_EQ(r.at, (int)SB);
    model_init();
    blk[SQ - 1] = 0x4000;
    CHECK_EQ(check(&r), AGX_UMAG_R_BLOCKS);
}

TEST(rule4_a_foreign_va_in_the_ring_even_outside_the_window)
{
    struct agx_umag_res r = {0};

    model_init();
    ring[SP + 2] = 0x7300000000ull; /* outside the window [0, P): stale entries are legitimate, a foreign VA is not */
    CHECK_EQ(check(&r), AGX_UMAG_R_ENTRY);
    CHECK_EQ(r.at, (int)SP + 2);
    CHECK_EQ(r.val, 0x7300000000ull);
    model_init();
    ring[SP + 3] = agx_umag_canon(&G, SP); /* one page past the pool */
    CHECK_EQ(check(&r), AGX_UMAG_R_ENTRY);
    model_init();
    ring[SP + 3] = agx_umag_canon(&G, 3) + 8; /* not page aligned */
    CHECK_EQ(check(&r), AGX_UMAG_R_ENTRY);
    model_init();
    ring[SP + 3] = agx_umag_canon(&G, 3); /* a stale pool page outside the window is fine */
    CHECK_EQ(check(&r), 0);
}

TEST(rule5_the_window_holds_every_page_once)
{
    struct agx_umag_res r = {0};

    model_init();
    ring[3] = ring[4]; /* a duplicate inside the window (page 4 twice, page 3 missing) */
    CHECK_EQ(check(&r), AGX_UMAG_R_WINDOW);
    model_init();
    ring[5] = 0; /* a hole inside the window */
    CHECK_EQ(check(&r), AGX_UMAG_R_WINDOW);
    CHECK_EQ(r.at, 5);
    model_init();
    tab[9] = 4ull << 32 | 12; /* slot 1 at another head: SECNEXT rule 1 (it must stay at its init word) */
    CHECK_EQ(check(&r), AGX_UMAG_R_TABLE);
    CHECK_EQ(r.at, 9);
}

TEST(repair_restores_every_rule_and_every_start_is_a_permutation)
{
    static const uint32_t starts[] = {0, 1, SP - 1, SP, SR - 1};

    for (uint32_t kind = 0; kind < 6; kind++) {
        model_init();
        model_job(3, 1);
        model_job(5, 2);
        const uint32_t h = head();

        switch (kind) {
        case 0: tab[3] ^= 0xff; break;
        case 1: tab[1] = 99; break;
        case 2: blk[0] = 0; break;
        case 3: ring[h] = 0x7300000000ull; break;
        case 4: ring[(h + 2) % SR] = ring[(h + 3) % SR]; break;
        case 5: tab[40] = 7; ring[0] = 0xdead000; break;
        }
        CHECK(check(NULL) != 0);
        CHECK(agx_umag_repair(&G, tab, ring, blk, gold) > 0);
        CHECK_EQ(check(NULL), 0);
        for (unsigned k = 0; k < sizeof starts / sizeof starts[0]; k++) { /* the repaired ring is periodic: any P consecutive entries are all the pages */
            uint32_t seen = 0;

            for (uint32_t i = 0; i < SP; i++) {
                const int64_t j = agx_umag_page_of(&G, ring[(starts[k] + i) % SR]);

                CHECK(j >= 0);
                if (j >= 0)
                    seen |= 1u << j;
            }
            CHECK_EQ(seen, (1u << SP) - 1);
        }
        if (kind != 1 && kind != 5)
            CHECK_EQ(head(), h); /* a valid head is kept */
    }
}

TEST(repair_of_a_good_state_writes_nothing_beyond_the_ring_shape)
{
    model_init();
    CHECK_EQ(agx_umag_repair(&G, tab, ring, blk, gold) > 0, 1); /* the init state has zeros outside the window: the repair fills them (canonical form) */
    CHECK_EQ(check(NULL), 0);
    CHECK_EQ(agx_umag_repair(&G, tab, ring, blk, gold), 0);     /* a second repair has nothing to do */
}

TEST(the_checksum_matches_the_standard_vector)
{
    const uint64_t q = 0x3837363534333231ull; /* "12345678" */

    CHECK_EQ(agx_umag_crc(0, &q, 1), 0x9ae0daafu);
    CHECK_EQ(agx_umag_crc(0, &q, 0), 0);
    {
        const uint64_t z[2] = {0, 0};

        CHECK_EQ(agx_umag_crc(agx_umag_crc(0, &z[0], 1), &z[1], 1), agx_umag_crc(0, z, 2)); /* chaining */
    }
}

/* ---- the snapshot file ---- */
TEST(snapshot_layout_and_chunked_fill_equal_the_whole_file)
{
    static uint8_t a[0x4000], b[0x1000], c[0x300];
    static uint8_t whole[0x6000], part[0x6000];
    struct agx_psnap_src src[3] = {
        {7, a, 0x1000, 0x2000, sizeof a, sizeof a}, {8, b, 0x5000, 0x6000, sizeof b, sizeof b}, {9, c, 0x9000, 0xa000, 0x5000, sizeof c},
    };
    struct agx_psnap_hdr h = {0};
    struct agx_psnap_buf d[3];
    uint32_t total;

    for (unsigned i = 0; i < sizeof a; i++) a[i] = (uint8_t)(i * 7 + 1);
    for (unsigned i = 0; i < sizeof b; i++) b[i] = (uint8_t)(i * 3 + 5);
    for (unsigned i = 0; i < sizeof c; i++) c[i] = (uint8_t)(i + 9);
    h.jobs_total = 42;
    total = agx_psnap_layout(&h, d, src, 3);
    CHECK_EQ(h.magic, 0x504E5350u);
    CHECK_EQ(h.nbuf, 3);
    CHECK_EQ(h.hdr_bytes, (128u + 3 * 40u + 15u) & ~15u);
    CHECK_EQ(d[0].file_off, h.hdr_bytes);
    CHECK_EQ(d[1].file_off, h.hdr_bytes + sizeof a);
    CHECK_EQ(d[2].file_off, h.hdr_bytes + sizeof a + sizeof b);
    CHECK_EQ(total, d[2].file_off + ((sizeof c + 15) & ~15u));
    CHECK_EQ(sizeof(struct agx_psnap_hdr), 128);
    CHECK_EQ(sizeof(struct agx_psnap_buf), 40);
    CHECK_EQ(agx_psnap_fill(&h, d, src, 0, whole, sizeof whole), total);
    CHECK_EQ(((struct agx_psnap_hdr *)whole)->jobs_total, 42);
    CHECK_MEM(whole + d[0].file_off, a, sizeof a);
    CHECK_MEM(whole + d[2].file_off, c, sizeof c);
    /* any chunking gives the same bytes */
    for (uint32_t chunk = 1; chunk <= 0x1500; chunk = chunk * 3 + 1) {
        uint32_t off = 0;

        memset(part, 0xee, sizeof part);
        while (off < total) {
            const uint32_t n = agx_psnap_fill(&h, d, src, off, part + off, chunk);

            CHECK(n > 0);
            if (n == 0)
                break;
            off += n;
        }
        CHECK_MEM(part, whole, total);
    }
    CHECK_EQ(agx_psnap_fill(&h, d, src, total, part, 16), 0);
}

/* ---- the glue over a real struct agx_gpu with host memory for the pool structures ---- */
static fake_os f;
static struct agx_gpu g;
static void *pool_mem[6];

static void *amem(size_t bytes)
{
    void *p = aligned_alloc(0x4000, (bytes + 0x3fff) & ~(size_t)0x3fff);

    memset(p, 0, bytes);
    return p;
}

static void gsetup(void)
{
    struct agx_uma_state us;

    for (unsigned i = 0; i < 6; i++)
        free(pool_mem[i]), pool_mem[i] = NULL;
    fake_os_init(&f);
    memset(&g, 0, sizeof g);
    g.dev.os = &f.os;
    g.s6.umag_last = UINT32_MAX;
    pool_mem[0] = amem(AGX_UMA_TABLE_BYTES);
    pool_mem[1] = amem(AGX_KSM_UMAL_LIST_BYTES + AGX_UAT_PAGE);
    pool_mem[2] = amem(0x4000);
    pool_mem[3] = amem(0x4000);
    pool_mem[4] = amem(0x4000);
    g.ksm.b[AGX_KSM_B_UMA] = (struct agx_ksm_buf){pool_mem[0], 0, 0x1000, 0x7200000000ull, AGX_UMA_TABLE_BYTES};
    g.ksm.b[AGX_KSM_B_UMAL] = (struct agx_ksm_buf){pool_mem[1], 0, 0x2000, 0x7200010000ull, AGX_KSM_UMAL_LIST_BYTES + AGX_UAT_PAGE};
    g.ksm.b[AGX_KSM_B_UMAB] = (struct agx_ksm_buf){NULL, 0, 0x3000, 0x7200400000ull, AGX_KSM_UMA_BLOCK_BYTES * AGX_KSM_UMA_BLOCKS};
    g.ksm.b[AGX_KSM_B_PBD] = (struct agx_ksm_buf){pool_mem[2], 0, 0x4000, 0x7200100000ull, 0x4000};
    g.ksm.b[AGX_KSM_B_CTX] = (struct agx_ksm_buf){pool_mem[3], 0, 0x5000, 0x7200110000ull, 0x4000};
    g.ksm.b[AGX_KSM_B_HWM] = (struct agx_ksm_buf){pool_mem[4], 0, 0x6000, 0x7200120000ull, 0x4000};
    /* exactly what agx_ksm_alloc does for the pool (agx_chan.c) */
    CHECK_EQ(agx_uma_fill_lists(pool_mem[1], AGX_KSM_UMAL_LIST_BYTES, (uint8_t *)pool_mem[1] + AGX_KSM_UMAL_LIST_BYTES, AGX_UAT_PAGE, g.ksm.b[AGX_KSM_B_UMAB].gpu, AGX_KSM_UMA_BLOCK_BYTES,
                                AGX_KSM_UMA_BLOCKS), AGX_OK);
    CHECK_EQ(agx_uma_state_filled(&us, g.ksm.b[AGX_KSM_B_UMAL].gpu, g.ksm.b[AGX_KSM_B_UMAL].gpu + AGX_KSM_UMAL_LIST_BYTES, AGX_KSM_UMA_BLOCK_BYTES, AGX_KSM_UMA_BLOCKS), AGX_OK);
    CHECK_EQ(agx_uma_state_ring(&us, AGX_KSM_UMA_RING_ENTRIES), AGX_OK);
    for (uint32_t slot = 0; slot < 2; slot++)
        CHECK_EQ(agx_uma_desc_load(pool_mem[0], slot, &us), AGX_OK);
}

static volatile uint64_t *ringp(void) { return (volatile uint64_t *)pool_mem[1]; }
static volatile uint64_t *tabp(void) { return (volatile uint64_t *)pool_mem[0]; }

TEST(the_real_init_state_passes_the_guard_and_a_rotated_ring_too)
{
    const uint32_t P = AGX_KSM_UMA_PAGES, R = AGX_KSM_UMA_RING_ENTRIES;

    gsetup();
    CHECK_EQ(agx_gpu_s6_guard(&g, 1, 1), 0);
    CHECK_EQ(g.s6.umag_checks, 1);
    CHECK_EQ(g.s6.umag_bad, 0);
    /* the 161 state: head 0x90, tail 0x8090; the 0x90 pages taken from the head came back at the tail (any order) */
    for (uint32_t i = 0; i < 0x90; i++)
        ringp()[(P + i) % R] = ringp()[(0x90 - 1 - i) % R];
    tabp()[1] = (uint64_t)(0x90 + P) << 32 | 0x90; /* slot 0 only: SECNEXT holds slot 1's word 1 at its init value */
    CHECK_EQ(agx_gpu_s6_guard(&g, 2, 1), 0);
    CHECK_EQ(g.s6.umag_bad, 0);
    CHECK_EQ(g.s6.umag_us_max >= g.s6.umag_us_last, 1);
}

TEST(guard_mode1_logs_and_leaves_mode2_repairs)
{
    gsetup();
    ringp()[0x9000] = 0x7300000000ull; /* a foreign VA planted by "process A" */
    f.nlog = 0;
    CHECK_EQ(agx_gpu_s6_guard(&g, 2, 1), AGX_UMAG_R_ENTRY);
    CHECK_EQ(g.s6.umag_bad, 1);
    CHECK_EQ(g.s6.umag_repairs, 0);
    CHECK_EQ(ringp()[0x9000], 0x7300000000ull); /* mode 1 does not write */
    CHECK(strstr(f.log_hist[0], "umaguard: ctx") != NULL && strstr(f.log_hist[0], "rule 4 at 36864") != NULL && strstr(f.log_hist[0], ": logged") != NULL);
    CHECK_EQ(agx_gpu_s6_guard(&g, 2, 2), AGX_UMAG_R_ENTRY);
    CHECK_EQ(g.s6.umag_repairs, 1);
    CHECK_EQ(ringp()[0x9000], agx_umag_canon(&(struct agx_umag_geom){g.ksm.b[AGX_KSM_B_UMAB].gpu, AGX_KSM_UMA_PAGES, AGX_KSM_UMA_RING_ENTRIES, AGX_KSM_UMA_BLOCKS, AGX_KSM_UMA_BLOCK_BYTES, 2048}, 0x9000 % AGX_KSM_UMA_PAGES)); /* ring[(head + i) % R] = canon(i % P) */
    CHECK_EQ(agx_gpu_s6_guard(&g, 2, 1), 0); /* repaired and clean */
    CHECK(strstr(f.log_hist[1], ": repaired") != NULL);
}

TEST(secnext_mode1_prints_at_most_8_lines_then_only_counts_mode2_always_prints)
{
    gsetup();
    ringp()[0x9000] = 0x7300000000ull;
    f.nlog = 0;
    for (unsigned i = 0; i < 20; i++)
        CHECK_EQ(agx_gpu_s6_guard(&g, 2, 1), AGX_UMAG_R_ENTRY);
    CHECK_EQ(g.s6.umag_bad, 20); /* the counter keeps counting */
    CHECK_EQ(g.s6.umag_lines, AGX_UMAG_MODE1_LOG_MAX);
    CHECK_EQ(f.nlog, AGX_UMAG_MODE1_LOG_MAX);
    CHECK(strstr(f.last_log, "only counted") != NULL);
    CHECK_EQ(agx_gpu_s6_guard(&g, 2, 2), AGX_UMAG_R_ENTRY); /* mode 2 is not capped */
    CHECK_EQ(f.nlog, AGX_UMAG_MODE1_LOG_MAX + 1);
}

TEST(secnext_slot1_moved_in_the_real_pool_is_a_logged_rule)
{
    gsetup();
    tabp()[9] = 4ull << 32 | 12;
    CHECK_EQ(agx_gpu_s6_guard(&g, 2, 1), AGX_UMAG_R_TABLE);
    CHECK(strstr(f.last_log, "rule 1 at 9") != NULL);
}

TEST(guard_runs_only_when_the_submitting_context_changes_and_after_a_recovery)
{
    gsetup();
    g.s6.uma_guard = 1;
    agx_gpu_s6_before(&g, 'r', 1, 1);
    agx_gpu_s6_before(&g, 'r', 1, 2);
    CHECK_EQ(g.s6.umag_checks, 1); /* the same context twice: one check */
    agx_gpu_s6_before(&g, 'c', 2, 3);
    agx_gpu_s6_before(&g, 'r', 1, 4);
    CHECK_EQ(g.s6.umag_checks, 3); /* A, B, A: three */
    agx_gpu_s6_before(&g, 'r', 1, 5);
    CHECK_EQ(g.s6.umag_checks, 3);
    agx_gpu_s6_recovered(&g);
    agx_gpu_s6_before(&g, 'r', 1, 6);
    CHECK_EQ(g.s6.umag_checks, 4); /* a recovery forces the next check whatever the context */
    agx_gpu_s6_before(&g, 'k', 0, 7);
    CHECK_EQ(g.s6.umag_checks, 5); /* the kernel's own jobs are context 0 */
    g.s6.uma_guard = 0;
    agx_gpu_s6_before(&g, 'r', 9, 8);
    CHECK_EQ(g.s6.umag_checks, 5); /* knob 0: nothing */
}

TEST(knobs_off_means_no_line_no_read_no_invalidate)
{
    gsetup();
    f.invals = 0;
    f.cleans = 0;
    f.nlog = 0;
    agx_gpu_s6_before(&g, 'r', 3, 1);
    agx_gpu_s6_after(&g, 'r', 3, 1);
    agx_gpu_s6_before(&g, 'c', 4, 2);
    agx_gpu_s6_idle(&g);
    CHECK_EQ(f.invals, 0);
    CHECK_EQ(f.cleans, 0);
    CHECK_EQ(f.nlog, 0);
    CHECK_EQ(g.s6.psnap_lines, 0);
    CHECK_EQ(g.s6.umag_checks, 0);
    {
        struct agx_s6 z;

        memset(&z, 0, sizeof z);
        z.umag_last = UINT32_MAX;
        CHECK_MEM(&g.s6, &z, sizeof z); /* byte-identical state */
    }
}

TEST(psnap_lines_are_two_log_lines_a_job_event_with_the_guard_verdict_and_rate_limit_after_128)
{
    gsetup();
    g.s6.psnap = 1;
    f.nlog = 0;
    agx_gpu_s6_before(&g, 'r', 2, 11);
    CHECK_EQ(f.nlog, 2);
    CHECK(strstr(f.log_hist[0], "psnap: n 1 when before path r ctx 2 job 11") != NULL);
    CHECK(strstr(f.log_hist[0], "g 1 bad 0") != NULL);
    CHECK(strstr(f.last_log, "| u1 ") != NULL && strstr(f.last_log, "h0 0 t0 8000") != NULL && strstr(f.last_log, "ring ") != NULL && strstr(f.last_log, "hwm ") != NULL); /* log_hist cuts at 255 */
    CHECK_EQ(g.s6.psnap_lines, 1);
    for (uint32_t i = 0; i < 200; i++)
        agx_gpu_s6_after(&g, 'r', 2, 12 + i); /* nothing changes: after 128 lines the printing stops */
    CHECK_EQ(g.s6.psnap_lines, 128);
    CHECK_EQ(g.s6.psnap_gbad, 0);
    /* a change prints again, and so does a guard failure */
    for (uint32_t i = 0; i < 0x40; i++)
        ringp()[AGX_KSM_UMA_PAGES + i] = ringp()[i]; /* the first 0x40 pages go out and come back at the tail */
    tabp()[1] = (uint64_t)(0x40 + AGX_KSM_UMA_PAGES) << 32 | 0x40;
    agx_gpu_s6_after(&g, 'r', 2, 500);
    CHECK_EQ(g.s6.psnap_lines, 129);
    ringp()[0x8001] = 0x7300000000ull;
    agx_gpu_s6_after(&g, 'r', 2, 501);
    CHECK_EQ(g.s6.psnap_gbad, 1);
    CHECK(strstr(f.last_log, "ring ") != NULL);
    CHECK_EQ(g.s6.psnap_lines, 130);
    /* the guard predicate is evaluated read only: nothing was repaired */
    CHECK_EQ(ringp()[0x8001], 0x7300000000ull);
    /* idle: only a change (or a guard failure) prints */
    ringp()[0x8001] = ringp()[1];
    {
        const uint32_t before = g.s6.psnap_lines;

        agx_gpu_s6_idle(&g);
        agx_gpu_s6_idle(&g);
        CHECK_EQ(g.s6.psnap_lines, before + 1);
    }
}

TEST(snapshot_read_returns_the_buffers_under_a_header)
{
    static uint8_t buf[0x80000 + 0x20000];
    uint32_t total = 0, n;
    const struct agx_psnap_hdr *h = (const struct agx_psnap_hdr *)buf;
    const struct agx_psnap_buf *d = (const struct agx_psnap_buf *)(buf + 128);

    gsetup();
    n = agx_gpu_s6_snap_read(&g, 77, 0, buf, sizeof buf, &total);
    CHECK(n > 0 && n == total);
    CHECK_EQ(h->magic, AGX_PSNAP_MAGIC);
    CHECK_EQ(h->jobs_total, 77);
    CHECK_EQ(h->pages, AGX_KSM_UMA_PAGES);
    CHECK_EQ(h->ring_entries, AGX_KSM_UMA_RING_ENTRIES);
    CHECK_EQ(h->umab_gpu, 0x7200400000ull);
    CHECK_EQ(h->nbuf, 5);
    CHECK_EQ(d[0].id, AGX_KSM_B_UMA);
    CHECK_EQ(d[1].id, AGX_KSM_B_UMAL);
    CHECK_EQ(d[1].taken, AGX_KSM_UMAL_LIST_BYTES + AGX_UAT_PAGE);
    CHECK_MEM(buf + d[0].file_off, pool_mem[0], AGX_UMA_TABLE_BYTES);
    CHECK_MEM(buf + d[1].file_off, pool_mem[1], AGX_KSM_UMAL_LIST_BYTES + AGX_UAT_PAGE);
    CHECK_EQ(g.s6.snap_seq, 1);
    /* read only: no write to anything */
    {
        size_t nw = 0;

        (void)fake_os_writes(&f, &nw);
        CHECK_EQ(nw, 0);
    }
    /* a second read of a window of it */
    {
        static uint8_t part[512];
        uint32_t tot2 = 0;

        CHECK_EQ(agx_gpu_s6_snap_read(&g, 77, d[0].file_off + 8, part, sizeof part, &tot2), sizeof part);
        CHECK_EQ(tot2, total);
        CHECK_MEM(part, (uint8_t *)pool_mem[0] + 8, sizeof part);
    }
}

/* ---- RFaultAttr: the attribution half (the read of the record is rec_fault_snap's, proven at the compute stop) ---- */
static void fsnap_set(uint32_t ctx, uint64_t va)
{
    g.fsnap.valid = 1;
    g.fsnap.taken++;
    g.fsnap.st = 1u | 1u << 4 /* read */ | 1u << 9 /* requestor 1 */ | ctx << 17;
    g.fsnap.aw = va >> 6;
}

TEST(rfault_attr_sets_user_fault_for_the_jobs_own_context_only)
{
    struct agx_gpu_render_res r;
    uint32_t t0;

    gsetup();
    g.rnd.cfg.set[AGX_RK_CTX] = 1;
    g.rnd.cfg.v[AGX_RK_CTX] = 2;
    /* a P201-like record: context 2 read the removed PMS leaf */
    memset(&r, 0, sizeof r);
    g.s6.rfa_ok = 1; /* SECNEXT: the glue found a named process that is not dwm.exe */
    t0 = g.fsnap.taken;
    fsnap_set(2, 0x7224080000ull);
    agx_gpu_render_fault_attr(&g, &r, t0);
    CHECK_EQ(r.user_fault, 1);
    CHECK_EQ(r.fault_ctx, 2);
    CHECK_EQ(r.fault_va, 0x7224080000ull);
    CHECK_EQ(g.s6.rfsattr_hits, 1);
    CHECK(strstr(f.last_log, "fault-stop attributed 1") != NULL);
    /* another context's fault: today's latch only */
    memset(&r, 0, sizeof r);
    t0 = g.fsnap.taken;
    fsnap_set(5, 0x7224080000ull);
    agx_gpu_render_fault_attr(&g, &r, t0);
    CHECK_EQ(r.user_fault, 0);
    CHECK_EQ(g.s6.rfsattr_hits, 1);
    /* a stale record (taken did not move) */
    memset(&r, 0, sizeof r);
    agx_gpu_render_fault_attr(&g, &r, g.fsnap.taken);
    CHECK_EQ(r.user_fault, 0);
    /* user_fault_off (dwm.exe) and context 0 are never attributed */
    memset(&r, 0, sizeof r);
    g.user_fault_off = 1;
    t0 = g.fsnap.taken;
    fsnap_set(2, 0x1000);
    agx_gpu_render_fault_attr(&g, &r, t0);
    CHECK_EQ(r.user_fault, 0);
    g.user_fault_off = 0;
    /* SECNEXT: rfa_ok 0 (no process, an empty name, dwm.exe: the glue's condition) is never attributed, the fault is only latched */
    memset(&r, 0, sizeof r);
    g.s6.rfa_ok = 0;
    t0 = g.fsnap.taken;
    fsnap_set(2, 0x7224080000ull);
    agx_gpu_render_fault_attr(&g, &r, t0);
    CHECK_EQ(r.user_fault, 0);
    CHECK(strstr(f.last_log, "attributed 0") != NULL && strstr(f.last_log, "rfa_ok 0") != NULL);
    g.s6.rfa_ok = 1;
    g.rnd.cfg.v[AGX_RK_CTX] = 0;
    t0 = g.fsnap.taken;
    fsnap_set(0, 0x1000);
    agx_gpu_render_fault_attr(&g, &r, t0);
    CHECK_EQ(r.user_fault, 0);
}

/* the wiring that no host object can run: the three call sites and the knob rows */
TEST(call_sites_are_wired_and_default_off)
{
    FILE *f1 = fopen(AGX_SHARED_DIR "/agx_gpu_render.c", "r"), *f2 = fopen(AGX_SHARED_DIR "/agx_gpu.c", "r");
    static char r[200000], c[200000];
    size_t nr = f1 ? fread(r, 1, sizeof r - 1, f1) : 0, nc = f2 ? fread(c, 1, sizeof c - 1, f2) : 0;

    if (f1) fclose(f1);
    if (f2) fclose(f2);
    r[nr] = 0;
    c[nc] = 0;
    CHECK(strstr(r, "agx_gpu_s6_before(g, 'r', (uint32_t)g->rnd.cfg.v[AGX_RK_CTX], p->n)") != NULL);
    CHECK(strstr(r, "agx_gpu_s6_after(g, 'r', (uint32_t)g->rnd.cfg.v[AGX_RK_CTX], p->n)") != NULL);
    CHECK(strstr(r, "if (g->s6.rfault_attr)\n                rfault_attr(g, res);") != NULL);
    CHECK(strstr(c, "agx_gpu_s6_before(g, ucs ? 'c' : 'k'") != NULL);
    CHECK(strstr(c, "agx_gpu_s6_after(g, ucs ? 'c' : 'k'") != NULL);
    CHECK(strstr(c, "agx_gpu_s6_recovered(g); /* SECS6") != NULL);
    /* every hook starts with the knob test: nothing runs at the default */
    CHECK(strstr(c, "if (g->s6.psnap != 0)\n        s6_line(g, 1, path, ctx, job);") != NULL);
}

/* ---- the files tools/secsnap/psnap.py reads (check_psnap_py.sh runs it with AGX_SECS6_OUT=<dir>) ---- */
static void write_snap(const char *dir, const char *scen, char tag)
{
    static uint8_t buf[0x80000 + 0x20000];
    uint32_t total = 0, n = agx_gpu_s6_snap_read(&g, 5, 0, buf, sizeof buf, &total);
    char path[512];
    FILE *fp;

    CHECK(n > 0 && n == total);
    snprintf(path, sizeof path, "%s/%s_%c.bin", dir, scen, tag);
    fp = fopen(path, "wb");
    CHECK(fp != NULL);
    if (fp) {
        CHECK_EQ(fwrite(buf, 1, n, fp), n);
        fclose(fp);
    }
}

/* the 161-style traffic: `n` pages leave at the head and come back at the tail (reversed); slot 0 follows */
static void hw_jobs(uint32_t n, uint32_t tail_short)
{
    const uint32_t P = AGX_KSM_UMA_PAGES, R = AGX_KSM_UMA_RING_ENTRIES;
    uint32_t h = agx_umag_head(tabp()[1]), t = agx_umag_tail(tabp()[1]);

    for (uint32_t i = 0; i < n; i++)
        ringp()[(t + i) % R] = ringp()[(h + n - 1 - i) % R];
    h = (h + n) % R;
    t = (t + n) % R;
    (void)P;
    tabp()[1] = (uint64_t)((t + R - tail_short) % R) << 32 | h; /* slot 0 only: slot 1 stays at its init word on hardware (961 events, SECNEXT rule 1) */
}

TEST(write_snapshot_files_for_psnap_py)
{
    const char *dir = getenv("AGX_SECS6_OUT");

    CHECK(1);
    if (dir == NULL)
        return; /* only under check_psnap_py.sh */
    gsetup(); /* STATIC: the canonical initial state three times */
    write_snap(dir, "static", 'A'); write_snap(dir, "static", 'B'); write_snap(dir, "static", 'C');
    gsetup(); /* RING: A canonical, B after 161-style jobs, C the same as B (idle) */
    write_snap(dir, "ring", 'A');
    hw_jobs(0x90, 0);
    hw_jobs(0xd0, 0);
    write_snap(dir, "ring", 'B'); write_snap(dir, "ring", 'C');
    gsetup(); /* NOTDRAINED: 5 pages not returned at the boundary */
    write_snap(dir, "notdrained", 'A');
    hw_jobs(0x90, 5);
    write_snap(dir, "notdrained", 'B'); write_snap(dir, "notdrained", 'C');
    gsetup(); /* IDLE-WRITER: C differs from B with no job in between */
    write_snap(dir, "idle", 'A');
    hw_jobs(0x90, 0);
    write_snap(dir, "idle", 'B');
    hw_jobs(0x10, 0);
    write_snap(dir, "idle", 'C');
    gsetup(); /* PREDICATE-WRONG as seen by a tamper: a foreign VA in the ring */
    write_snap(dir, "wrong", 'A');
    ringp()[0x9000] = 0x7300000000ull;
    write_snap(dir, "wrong", 'B'); write_snap(dir, "wrong", 'C');
    gsetup(); /* a word that must never change changed */
    write_snap(dir, "word", 'A');
    tabp()[3] = 0x55;
    write_snap(dir, "word", 'B'); write_snap(dir, "word", 'C');
}

/* ---- SECS6B: rule 5 only at slot 0's head; slot 1 only when it is in use (P203-SEC: PREDICATE-WRONG). Fixtures: the three snapshots of run-sec (package 203, 2026-11-29, `agxlog -S`):
 * A.bin (no job running), B.bin (after the 19-scene workload + bystander), C.bin (62 s idle after B). Slot 0 word 1 B/C = 0x000095b8000015b8, slot 1 word 1 = 0x0000800000000000 (head 0 / tail P). ---- */
struct snapfile {
    uint8_t *buf;
    struct agx_psnap_hdr *h;
    struct agx_psnap_buf *d;
};

static const uint8_t *snap_buf(const struct snapfile *s, uint32_t id, uint32_t *taken)
{
    for (uint32_t i = 0; i < s->h->nbuf; i++)
        if (s->d[i].id == id) {
            *taken = s->d[i].taken;
            return s->buf + s->d[i].file_off;
        }
    return NULL;
}

static int snap_load(struct snapfile *s, const char *dir, char which)
{
    char path[512];
    FILE *fp;
    long n;

    snprintf(path, sizeof path, "%s/%c.bin", dir, which);
    fp = fopen(path, "rb");
    if (fp == NULL)
        return 0;
    fseek(fp, 0, SEEK_END);
    n = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    s->buf = malloc((size_t)n);
    if (fread(s->buf, 1, (size_t)n, fp) != (size_t)n)
        n = 0;
    fclose(fp);
    s->h = (struct agx_psnap_hdr *)s->buf;
    s->d = (struct agx_psnap_buf *)(s->buf + AGX_PSNAP_HDR_BYTES);
    return n > 0 && s->h->magic == AGX_PSNAP_MAGIC;
}

TEST(secs6b_the_203_snapshots_are_all_legitimate_and_a_tampered_ring_is_not)
{
    static const char which[3] = {'A', 'B', 'C'};
    const char *dir = getenv("AGX_SECS6B_SNAPDIR");
    struct snapfile sf[3];
    uint64_t gold[AGX_UMAG_GOLD_QW];
    static uint32_t bmap[2048];

    if (dir == NULL)
        dir = "./scratch/h-artifacts/m2/agx-int-203-hw/run-sec";
    for (unsigned k = 0; k < 3; k++)
        if (!snap_load(&sf[k], dir, which[k])) {
            agx_skip("the run-sec snapshots (package 203) are not on this host");
            return;
        }
    for (unsigned k = 0; k < 3; k++) {
        uint32_t tn = 0, un = 0;
        const uint64_t *tab = (const uint64_t *)snap_buf(&sf[k], sf[k].h->id_uma, &tn);
        const uint64_t *um = (const uint64_t *)snap_buf(&sf[k], sf[k].h->id_umal, &un);
        const struct agx_umag_geom q = {sf[k].h->umab_gpu, sf[k].h->pages, sf[k].h->ring_entries, sf[k].h->blocks, sf[k].h->pages / sf[k].h->blocks * 4096u, 0x4000u / 8u};
        const uint32_t listq = (un - 0x4000u) / 8u;
        uint64_t *ringc = malloc((size_t)listq * 8u);
        struct agx_umag_res r = {0};
        const uint32_t h0 = agx_umag_head(tab[1]);

        CHECK(tab != NULL && um != NULL);
        if (k == 0)
            memcpy(gold, tab, sizeof gold); /* words 0 and 2..7 never change (P203-SEC), word 1 is not compared */
        CHECK_EQ(listq, q.ring);
        CHECK_EQ(tab[9], (uint64_t)(q.pages % q.ring) << 32); /* slot 1 is the init value in every snapshot */
        CHECK_EQ(agx_umag_check(&q, tab, um, um + listq, gold, bmap, &r), 0); /* the fix: g = 1 */
        if (k > 0) {
            CHECK_EQ(h0, 0x15b8);
            CHECK_EQ(agx_umag_window(&q, um, 0, bmap, &r), AGX_UMAG_R_WINDOW); /* the old rule at slot 1's stale head 0: the false positive (B: 20 duplicate / 20 missing pages) */
        }
        /* tampered: a duplicate page inside slot 0's live window, a hole in it, a foreign VA anywhere */
        memcpy(ringc, um, (size_t)listq * 8u);
        ringc[(h0 + 100u) % q.ring] = ringc[(h0 + 101u) % q.ring];
        CHECK_EQ(agx_umag_check(&q, tab, ringc, um + listq, gold, bmap, &r), AGX_UMAG_R_WINDOW);

        memcpy(ringc, um, (size_t)listq * 8u);
        ringc[(h0 + 7u) % q.ring] = 0;
        CHECK_EQ(agx_umag_check(&q, tab, ringc, um + listq, gold, bmap, &r), AGX_UMAG_R_WINDOW);
        CHECK_EQ(r.at, (int)((h0 + 7u) % q.ring));
        memcpy(ringc, um, (size_t)listq * 8u);
        ringc[(h0 + 9u) % q.ring] = 0x7300000000ull;
        CHECK_EQ(agx_umag_check(&q, tab, ringc, um + listq, gold, bmap, &r), AGX_UMAG_R_ENTRY);
        free(ringc);
    }
}

TEST(secnext_slot1_word1_must_stay_at_its_init_value)
{
    struct agx_umag_res r = {0};

    model_init();
    model_job(3, 1);
    model_job(5, 2);
    tab[9] = (uint64_t)(SP % SR) << 32; /* slot 1 never used: init word, slot 0 head moved: passes (the 203 / 204 snapshots) */
    ring[0] = 0; /* slot 1 has no window of its own */
    CHECK(head() != 0);
    CHECK_EQ(check(&r), 0);
    tab[9] = 4ull << 32 | 12; /* slot 1 moved by something: a logged rule, never a silent pass */
    CHECK_EQ(check(&r), AGX_UMAG_R_TABLE);
    CHECK_EQ(r.at, 9);
    tab[9] = tab[1]; /* slot 1 mirroring slot 0 is a violation too */
    CHECK_EQ(check(&r), AGX_UMAG_R_TABLE);
    /* the repair puts the init word back */
    model_init();
    tab[9] = 3ull << 32 | 11;
    CHECK(agx_umag_repair(&G, tab, ring, blk, gold) > 0);
    CHECK_EQ(tab[9], (uint64_t)(SP % SR) << 32);
    CHECK_EQ(check(NULL), 0);
}
