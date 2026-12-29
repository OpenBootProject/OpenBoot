// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* SECS6 (SECS6-DESIGN.md, 2026-11-29): the pure logic of the UMA page-pool guard (UmaGuard) and of the P-SNAP read-only instrumentation (PSnap, agxlog -S).
 *
 * Header only (static inline), no OS call, no allocation, no log: agx_gpu.c / agx_gpu_render.c include it, so no object has to be added to the Windows `sources` file or to the EL2 monitor's list.
 * The host tests (openboot-windows-drivers/tests/agxkmd_host/test_secs6.c) include it directly.
 *
 * What the hardware does with the pool (SECS6-DESIGN section 0, from the package 161 UmaTrace log): UMA slot 0 word 1 is the ring's head (low half) and tail (high half) of the page list UMAL;
 * they move between render jobs, tail - head = the pool size (pages) at every job boundary that was logged; words 0 and 2..7 never change. So UMA / UMAL are a RING that is fully returned at a job
 * boundary, not static memory: a blind copy of an initial state under a writer that holds the old head would be wrong. The guard therefore checks invariants every legitimate state satisfies and
 * repairs a violation by rewriting the ring as the CANONICAL CYCLIC sequence relative to the current head: ring[(h + i) mod R] = canon(i mod P). P divides R, so any P consecutive entries from any
 * start are a permutation of all pages: the repaired state is valid whatever head the hardware has cached (no level-2 recovery, no write of PIO 0x14008).
 *
 * Notation: P = pages (AGX_KSM_UMA_PAGES, 0x8000), R = ring entries (AGX_KSM_UMA_RING_ENTRIES, 0x10000), U = the pool base (AGX_KSM_B_UMAB gpu), canon(j) = (U + 4 KiB * j) & 0xfffffffff000. */
#ifndef AGX_UMAG_H
#define AGX_UMAG_H

#include <stddef.h>
#include <stdint.h>

#define AGX_UMAG_ADDR_MASK 0xfffffffff000ull
#define AGX_UMAG_SLOTS 2u        /* the descriptor slots the driver loads (agx_ksm_alloc: slots 0 and 1) */
#define AGX_UMAG_SLOT_QW 8u      /* qwords per descriptor entry (AGX_UMA_DESC_BYTES 0x40) */
#define AGX_UMAG_TABLE_QW 2048u  /* the whole table: 256 entries of 8 qwords (AGX_UMA_TABLE_BYTES 0x4000) */
#define AGX_UMAG_GOLD_QW (AGX_UMAG_SLOTS * AGX_UMAG_SLOT_QW)

struct agx_umag_geom {
    uint64_t umab;        /* U: the pool's GPU base */
    uint32_t pages;       /* P */
    uint32_t ring;        /* R: entries of the page list (a multiple of P) */
    uint32_t blocks;      /* entries of the block list that are used */
    uint32_t block_bytes; /* bytes of one pool block */
    uint32_t blk_qw;      /* qwords of the block-list page (the entries after `blocks` are zero) */
};

/* the rule that failed (0 = none) */
enum agx_umag_rule {
    AGX_UMAG_OK = 0,
    AGX_UMAG_R_TABLE = 1,    /* a descriptor word that is not constant changed, or a slot >= 2 is not zero */
    AGX_UMAG_R_HEADTAIL = 2, /* head or tail out of the ring, or (tail - head) mod R != P */
    AGX_UMAG_R_BLOCKS = 3,   /* the block list is not U + block_bytes * n (zero after the last block) */
    AGX_UMAG_R_ENTRY = 4,    /* a ring entry is neither zero nor a page inside the pool */
    AGX_UMAG_R_WINDOW = 5    /* the live window [head, head + P) does not hold every page exactly once */
};

struct agx_umag_res {
    uint32_t rule;
    int32_t at;    /* the qword index in the structure the rule looks at (table, block list, ring) */
    uint64_t val;  /* the value that broke the rule */
};

static inline uint64_t agx_umag_canon(const struct agx_umag_geom *q, uint32_t j)
{
    return (q->umab + ((uint64_t)j << 12)) & AGX_UMAG_ADDR_MASK;
}

/* the page index j of a pool-page address v, or -1 when v is not a page of the pool */
static inline int64_t agx_umag_page_of(const struct agx_umag_geom *q, uint64_t v)
{
    const uint64_t base = q->umab & AGX_UMAG_ADDR_MASK;

    if ((v & 0xfffull) != 0 || v < base || ((v - base) >> 12) >= q->pages)
        return -1;
    return (int64_t)((v - base) >> 12);
}

static inline uint32_t agx_umag_bitmap_words(const struct agx_umag_geom *q)
{
    return (q->pages + 31u) / 32u;
}

/* head / tail halves of a descriptor's word 1 (agx_uma_desc_load: v24 << 32 | v20) */
static inline uint32_t agx_umag_head(uint64_t w1)
{
    return (uint32_t)w1;
}
static inline uint32_t agx_umag_tail(uint64_t w1)
{
    return (uint32_t)(w1 >> 32);
}

/* slot 1's word 1 as agx_ksm_alloc loads it and as it stays on hardware: head 0, tail P % R (SECNEXT) */
static inline uint64_t agx_umag_slot1_init(const struct agx_umag_geom *q)
{
    return (uint64_t)(q->pages % q->ring) << 32;
}

static inline uint32_t agx_umag_fail(struct agx_umag_res *r, uint32_t rule, int32_t at, uint64_t val)
{
    if (r != NULL) {
        r->rule = rule;
        r->at = at;
        r->val = val;
    }
    return rule;
}

/* The window rule for one head: every page of the pool exactly once among ring[(h + i) mod R], i < P. bm = P bits of scratch (at least agx_umag_bitmap_words). Returns 0 or fills r (rule 5). */
static inline uint32_t agx_umag_window(const struct agx_umag_geom *q, const volatile uint64_t *ring, uint32_t h, uint32_t *bm, struct agx_umag_res *r)
{
    const uint32_t nw = agx_umag_bitmap_words(q);

    for (uint32_t i = 0; i < nw; i++)
        bm[i] = 0;
    for (uint32_t i = 0; i < q->pages; i++) {
        const uint32_t at = (uint32_t)(((uint64_t)h + i) % q->ring);
        const uint64_t v = ring[at];
        const int64_t j = agx_umag_page_of(q, v);

        if (j < 0 || (bm[j >> 5] & (1u << (j & 31))) != 0)
            return agx_umag_fail(r, AGX_UMAG_R_WINDOW, (int32_t)at, v);
        bm[j >> 5] |= 1u << (j & 31);
    }
    return 0;
}

/* The guard predicate (SECS6-DESIGN 2.2), read only. gold = the 16 qwords of slots 0 and 1 as agx_uma_desc_load built them (word 1 is not compared: it is the head / tail). Returns the first rule
 * that fails (agx_umag_rule), 0 when all hold. A legitimate state at a job boundary satisfies all five: the package 161 trace, and the initial state (entries outside the window are zero). */
static inline uint32_t agx_umag_check(const struct agx_umag_geom *q, const volatile uint64_t *tab, const volatile uint64_t *ring, const volatile uint64_t *blk, const uint64_t gold[AGX_UMAG_GOLD_QW],
                                      uint32_t *bm, struct agx_umag_res *r)
{
    uint32_t h[AGX_UMAG_SLOTS];

    for (uint32_t s = 0; s < AGX_UMAG_SLOTS; s++)
        for (uint32_t w = 0; w < AGX_UMAG_SLOT_QW; w++) {
            const uint32_t i = s * AGX_UMAG_SLOT_QW + w;

            if (w != 1 && tab[i] != gold[i])
                return agx_umag_fail(r, AGX_UMAG_R_TABLE, (int32_t)i, tab[i]);
        }
    for (uint32_t i = AGX_UMAG_GOLD_QW; i < AGX_UMAG_TABLE_QW; i++)
        if (tab[i] != 0)
            return agx_umag_fail(r, AGX_UMAG_R_TABLE, (int32_t)i, tab[i]);
    /* SECNEXT (R10; captures P203-SEC run-sec A/B/C.bin + 405 psnap events, P204-SEC S1 + 556 psnap events: `h1 0 t1 8000` on all 961 events, SECNEXT-DESIGN 1.2): slot 1's word 1 must stay at its
     * init value (head 0, tail P % R). Rule 1 (a descriptor word that is not constant), a logged line, never a silent pass: if a later RE shows that a command stream can select slot 1, this fires. */
    if (tab[AGX_UMAG_SLOT_QW + 1] != agx_umag_slot1_init(q))
        return agx_umag_fail(r, AGX_UMAG_R_TABLE, (int32_t)(AGX_UMAG_SLOT_QW + 1), tab[AGX_UMAG_SLOT_QW + 1]);
    for (uint32_t s = 0; s < AGX_UMAG_SLOTS; s++) {
        const uint32_t i = s * AGX_UMAG_SLOT_QW + 1;
        const uint64_t w1 = tab[i];
        const uint32_t hd = agx_umag_head(w1), tl = agx_umag_tail(w1);

        if (hd >= q->ring || tl >= q->ring || (uint32_t)(((uint64_t)tl + q->ring - hd) % q->ring) != q->pages % q->ring)
            return agx_umag_fail(r, AGX_UMAG_R_HEADTAIL, (int32_t)i, w1);
        h[s] = hd;
    }
    for (uint32_t n = 0; n < q->blk_qw; n++) {
        const uint64_t want = n < q->blocks ? (q->umab + (uint64_t)n * q->block_bytes) & AGX_UMAG_ADDR_MASK : 0;

        if (blk[n] != want)
            return agx_umag_fail(r, AGX_UMAG_R_BLOCKS, (int32_t)n, blk[n]);
    }
    for (uint32_t i = 0; i < q->ring; i++) {
        const uint64_t v = ring[i];

        if (v != 0 && agx_umag_page_of(q, v) < 0)
            return agx_umag_fail(r, AGX_UMAG_R_ENTRY, (int32_t)i, v);
    }
    if (agx_umag_window(q, ring, h[0], bm, r) != 0)
        return AGX_UMAG_R_WINDOW;
    /* SECS6B / SECNEXT: slot 1 is never used on legitimate traffic and its word 1 is held at the init value above, so only slot 0's window exists (h[1] is then 0, slot 1 has no window of its own). */
    return 0;
}

/* The repair: every structure goes back to a legitimate state that is valid whatever head the hardware holds (SECS6-DESIGN 2.3). Only words that differ are written (the caller cleans the caches
 * over the structures afterwards). A head that is out of the ring becomes 0, the tail the head + P. Returns the number of qwords written. */
static inline uint32_t agx_umag_repair(const struct agx_umag_geom *q, volatile uint64_t *tab, volatile uint64_t *ring, volatile uint64_t *blk, const uint64_t gold[AGX_UMAG_GOLD_QW])
{
    uint32_t n = 0, h0 = 0;

    for (uint32_t s = 0; s < AGX_UMAG_SLOTS; s++) {
        for (uint32_t w = 0; w < AGX_UMAG_SLOT_QW; w++) {
            const uint32_t i = s * AGX_UMAG_SLOT_QW + w;
            uint64_t v = gold[i];

            if (w == 1) {
                const uint64_t w1 = tab[i];
                const uint32_t hd = agx_umag_head(w1) < q->ring ? agx_umag_head(w1) : 0;
                const uint32_t tl = (uint32_t)(((uint64_t)hd + q->pages) % q->ring);

                v = (uint64_t)tl << 32 | hd;
                if (s == 0)
                    h0 = hd;
                else
                    v = agx_umag_slot1_init(q); /* SECNEXT: slot 1 goes back to its init word */
            }
            if (tab[i] != v) {
                tab[i] = v;
                n++;
            }
        }
    }
    for (uint32_t i = AGX_UMAG_GOLD_QW; i < AGX_UMAG_TABLE_QW; i++)
        if (tab[i] != 0) {
            tab[i] = 0;
            n++;
        }
    for (uint32_t b = 0; b < q->blk_qw; b++) {
        const uint64_t want = b < q->blocks ? (q->umab + (uint64_t)b * q->block_bytes) & AGX_UMAG_ADDR_MASK : 0;

        if (blk[b] != want) {
            blk[b] = want;
            n++;
        }
    }
    for (uint32_t i = 0; i < q->ring; i++) {
        const uint32_t at = (uint32_t)(((uint64_t)h0 + i) % q->ring);
        const uint64_t want = agx_umag_canon(q, i % q->pages);

        if (ring[at] != want) {
            ring[at] = want;
            n++;
        }
    }
    return n;
}

/* ---- the IEEE checksum (polynomial 0xedb88320, reflected; the zlib one) over qwords: the per-buffer digests of a PSnap line. Software table: a diagnostic path, no intrinsic needed. ---- */
static inline uint32_t agx_umag_crc(uint32_t crc, const volatile uint64_t *p, size_t nq)
{
    static uint32_t tab[256];
    static volatile uint32_t ready;

    if (!ready) { /* the same values from every caller: a racing second fill writes identical words */
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;

            for (int k = 0; k < 8; k++)
                c = (c & 1u) ? 0xedb88320u ^ (c >> 1) : c >> 1;
            tab[i] = c;
        }
        ready = 1;
    }
    crc = ~crc;
    for (size_t i = 0; i < nq; i++) {
        uint64_t v = p[i];

        for (int k = 0; k < 8; k++) {
            crc = tab[(crc ^ (uint32_t)v) & 0xffu] ^ (crc >> 8);
            v >>= 8;
        }
    }
    return ~crc;
}

/* ---- the snapshot file of `agxlog -S` (IOCTL_AGXSYS_GET_SNAP): header, one descriptor per buffer, then the raw bytes. Little endian. ---- */
#define AGX_PSNAP_MAGIC 0x504E5350u /* 'P' 'S' 'N' 'P' in file order */
#define AGX_PSNAP_VER 1u
#define AGX_PSNAP_HDR_BYTES 128u
#define AGX_PSNAP_MAX_BUF 8u

struct agx_psnap_hdr {
    uint32_t magic, ver, hdr_bytes /* start of the raw bytes (header + descriptors, rounded to 16) */, total_bytes;
    uint64_t ticks, tick_hz;
    uint32_t snap_seq, jobs_total, fw_faults, last_ctx;
    uint32_t pages, ring_entries, blocks, nbuf;
    uint64_t umab_gpu, reg_14000, reg_14010;
    uint32_t id_uma, id_umal, id_pbd, id_ctx, id_hwm; /* the AGX_KSM_B_x numbers of those buffers (0xffffffff = not in the file): the host tool needs no enum */
    uint8_t reserved[20];
};
struct agx_psnap_buf {
    uint32_t id;    /* AGX_KSM_B_x */
    uint32_t taken; /* bytes of the buffer in the file (the buffer may be larger) */
    uint64_t gpu, fwva, bytes, file_off;
};

/* the buffers the glue offers: va is the CPU mapping (already invalidated by the caller), taken <= bytes */
struct agx_psnap_src {
    uint32_t id;
    const void *va;
    uint64_t gpu, fwva, bytes;
    uint32_t taken;
};

/* Fill the descriptors and the layout fields of h (the other fields of h are the caller's). Returns total_bytes. */
static inline uint32_t agx_psnap_layout(struct agx_psnap_hdr *h, struct agx_psnap_buf *d, const struct agx_psnap_src *s, uint32_t n)
{
    uint32_t off;

    if (n > AGX_PSNAP_MAX_BUF)
        n = AGX_PSNAP_MAX_BUF;
    h->magic = AGX_PSNAP_MAGIC;
    h->ver = AGX_PSNAP_VER;
    h->nbuf = n;
    h->hdr_bytes = (AGX_PSNAP_HDR_BYTES + n * (uint32_t)sizeof(struct agx_psnap_buf) + 15u) & ~15u;
    off = h->hdr_bytes;
    for (uint32_t i = 0; i < n; i++) {
        d[i].id = s[i].id;
        d[i].taken = s[i].taken;
        d[i].gpu = s[i].gpu;
        d[i].fwva = s[i].fwva;
        d[i].bytes = s[i].bytes;
        d[i].file_off = off;
        off += (s[i].taken + 15u) & ~15u;
    }
    h->total_bytes = off;
    return off;
}

/* copy the part of [at, at + len) of the file that lies in [off, off + cap) from src into dst (dst[0] = file byte off) */
static inline void agx_psnap_put(uint8_t *dst, uint32_t off, uint32_t cap, uint64_t at, uint64_t len, const uint8_t *src)
{
    const uint64_t lo = at > off ? at : off, end = at + len, hi = end < (uint64_t)off + cap ? end : (uint64_t)off + cap;

    for (uint64_t i = lo; i < hi; i++)
        dst[i - off] = src[i - at];
}

/* The bytes [off, off + cap) of the file (zero for padding), copied into dst; returns how many (0 past the end). */
static inline uint32_t agx_psnap_fill(const struct agx_psnap_hdr *h, const struct agx_psnap_buf *d, const struct agx_psnap_src *s, uint32_t off, uint8_t *dst, uint32_t cap)
{
    if (off >= h->total_bytes)
        return 0;
    if (cap > h->total_bytes - off)
        cap = h->total_bytes - off;
    for (uint32_t i = 0; i < cap; i++)
        dst[i] = 0;
    agx_psnap_put(dst, off, cap, 0, AGX_PSNAP_HDR_BYTES, (const uint8_t *)h);
    for (uint32_t b = 0; b < h->nbuf; b++) {
        agx_psnap_put(dst, off, cap, AGX_PSNAP_HDR_BYTES + (uint64_t)b * sizeof d[b], sizeof d[b], (const uint8_t *)&d[b]);
        agx_psnap_put(dst, off, cap, d[b].file_off, d[b].taken, (const uint8_t *)s[b].va);
    }
    return cap;
}

#endif
