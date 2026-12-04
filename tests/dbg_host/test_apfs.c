// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The APFS reader (apfs_read.c) and the GUID parser of bootmac_value.c on synthetic containers built from the
 * K51 layout: block 0, a checkpoint descriptor area, the container omap (root + leaves, FIXED_KV, root val_base
 * B-0x28), volume superblocks. Pure C, no firmware. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dbg_test.h"
#include "apfs_read.h"
#include "bootmac_value.h"

#define B      4096
#define NBLK   200
#define DESC0  1  /* first descriptor block */
#define DESCN  8
#define OMAP   20 /* omap_phys */
#define ROOT   21
#define LEAF0  22
#define LEAF1  23
#define VOL0   30 /* APSB of volume i at VOL0 + i */
#define STALE  150 /* APSBs for the xid tests */
#define FUTURE 151

static uint8_t img[NBLK][B];
static unsigned reads, calls_out_of_range;
static int fail_at = -1; /* the callback fails on this block */

static int rd_cb(void *ctx, uint64_t blk, void *buf)
{
    reads++;
    if (blk >= NBLK) {
        calls_out_of_range++;
        return -1;
    }
    if ((int)blk == fail_at || reads > 3000)
        return -1;
    memcpy(buf, img[blk], B);
    return 0;
}

static void p16(uint8_t *p, uint32_t v)
{
    p[0] = v, p[1] = v >> 8;
}

static void p32(uint8_t *p, uint32_t v)
{
    p16(p, v), p16(p + 2, v >> 16);
}

static void p64(uint8_t *p, uint64_t v)
{
    p32(p, v), p32(p + 4, v >> 32);
}

static void seal(int blk)
{
    p64(img[blk], apfs_fletcher64(img[blk] + 8, B - 8));
}

static void obj(int blk, uint64_t oid, uint64_t xid, uint32_t type)
{
    p64(img[blk] + 8, oid);
    p64(img[blk] + 0x10, xid);
    p32(img[blk] + 0x18, type);
}

struct ent {
    uint64_t oid, xid, v; /* leaf: v is the paddr; non-leaf: the child block */
    uint32_t flags;
};

/* A FIXED_KV omap node; the root ends with the 40 byte btree_info_t, so its values count back from B-40. */
static void node(int blk, int level, bool root, const struct ent *e, int n)
{
    uint8_t *b = img[blk];
    bool leaf = level == 0;
    uint32_t key_base = 0x38 + 4 * n, val_base = root ? B - 40 : B, vsz = leaf ? 16 : 8;

    memset(b, 0, B);
    obj(blk, blk, 1, root ? 0x40000002 : 0x40000003);
    p16(b + 0x20, (root ? 1 : 0) | (leaf ? 2 : 0) | 4);
    p16(b + 0x22, level);
    p32(b + 0x24, n);
    p16(b + 0x28, 0);
    p16(b + 0x2A, 4 * n);
    for (int i = 0; i < n; i++) {
        uint32_t k = 16 * i, v = vsz * (i + 1);

        p16(b + 0x38 + 4 * i, k);
        p16(b + 0x38 + 4 * i + 2, v);
        p64(b + key_base + k, e[i].oid);
        p64(b + key_base + k + 8, e[i].xid);
        if (leaf) {
            p32(b + val_base - v, e[i].flags);
            p32(b + val_base - v + 4, B);
            p64(b + val_base - v + 8, e[i].v);
        } else {
            p64(b + val_base - v, e[i].v);
        }
    }
    seal(blk);
}

static const uint8_t VG_A[16] = {0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6, 0x4A, 0xA7, 0x9A, 0xA8, 0xA9, 0xAA, 0xAB, 0xAC, 0xAD, 0xAE};
static const uint8_t VG_B[16] = {0xB1, 0xB2, 0xB3, 0xB4, 0xB5, 0xB6, 0x4B, 0xB7, 0x9B, 0xB8, 0xB9, 0xBA, 0xBB, 0xBC, 0xBD, 0xBE};
static const uint8_t VG_C[16] = {0xC1, 0xC2, 0xC3, 0xC4, 0xC5, 0xC6, 0x4C, 0xC7, 0x9C, 0xC8, 0xC9, 0xCA, 0xCB, 0xCC, 0xCD, 0xCE};
static const uint8_t VG_0[16];

static void apsb(int blk, uint64_t oid, const char *name, unsigned role, const uint8_t *vg, bool sealed)
{
    uint8_t *b = img[blk];

    memset(b, 0, B);
    obj(blk, oid, 1, 0x0D);
    p32(b + 0x20, 0x42535041);
    p64(b + 0x38, sealed ? 0x20 : 0);
    memcpy(b + 0x2C0, name, strlen(name) + 1);
    p16(b + 0x3C4, role);
    memcpy(b + 0x3F0, vg, 16);
    p64(b + 0x400, sealed ? 0x1234 : 0);
    seal(blk);
}

static uint64_t fs_list[100];
static int nfs;

static void nxsb(int blk, uint64_t xid, uint64_t omap_oid, bool torn)
{
    uint8_t *b = img[blk];

    memset(b, 0, B);
    obj(blk, 1, xid, 1);
    p32(b + 0x20, 0x4253584E);
    p32(b + 0x24, B);
    p64(b + 0x28, NBLK);
    p32(b + 0x68, DESCN);
    p64(b + 0x70, DESC0);
    p64(b + 0xA0, omap_oid);
    p32(b + 0xB4, 100);
    for (int i = 0; i < nfs; i++)
        p64(b + 0xB8 + 8 * i, fs_list[i]);
    seal(blk);
    if (torn)
        b[0x100] ^= 1;
}

/* Descriptor blocks 1..8: a checkpoint map, then one NXSB per xid, torn[i] for a bad checksum. */
static void desc(const uint64_t *xid, const bool *torn, int n)
{
    for (int i = 0; i < DESCN; i++)
        memset(img[DESC0 + i], 0, B);
    obj(DESC0, DESC0, 1, 0x0C);
    seal(DESC0);
    for (int i = 0; i < n; i++)
        nxsb(DESC0 + 1 + i, xid[i], OMAP, torn[i]);
}

static void desc_default(void)
{
    static const uint64_t xid[] = {5, 7, 9};
    static const bool torn[] = {false, false, true};

    desc(xid, torn, 3);
}

struct vspec {
    uint64_t oid; /* 0: an empty nx_fs_oid slot */
    const char *name;
    unsigned role;
    const uint8_t *vg;
    bool sealed;
};

static int cmp_ent(const void *a, const void *b)
{
    const struct ent *x = a, *y = b;

    return x->oid != y->oid ? (x->oid < y->oid ? -1 : 1) : x->xid != y->xid ? (x->xid < y->xid ? -1 : 1) : 0;
}

static struct ent leafs[160];
static int nleaf;

/* The whole container: block 0, the default descriptor area, the omap (a root over two leaves) and the
 * volumes. Slot i of nx_fs_oid is v[i]; its mapping is (oid, xid 4) -> VOL0 + i. Two more mappings for the
 * first volume's oid make an old one (xid 3 -> STALE, "OLD") and a future one (xid 9 -> FUTURE). */
static void build(const struct vspec *v, int n)
{
    struct ent root[2];
    int half;

    memset(img, 0, sizeof img);
    nleaf = 0;
    nfs = n;
    for (int i = 0; i < n; i++) {
        fs_list[i] = v[i].oid;
        if (!v[i].oid)
            continue;
        apsb(VOL0 + i, v[i].oid, v[i].name, v[i].role, v[i].vg, v[i].sealed);
        leafs[nleaf++] = (struct ent){v[i].oid, 4, VOL0 + i, 0};
    }
    apsb(STALE, v[0].oid, "OLD", 1, VG_C, true);
    apsb(FUTURE, v[0].oid, "FUTURE", 1, VG_C, true);
    leafs[nleaf++] = (struct ent){v[0].oid, 3, STALE, 0};
    leafs[nleaf++] = (struct ent){v[0].oid, 9, FUTURE, 0};
    qsort(leafs, nleaf, sizeof leafs[0], cmp_ent);
    half = nleaf / 2;
    node(LEAF0, 0, false, leafs, half);
    node(LEAF1, 0, false, leafs + half, nleaf - half);
    root[0] = (struct ent){leafs[0].oid, leafs[0].xid, LEAF0, 0};
    root[1] = (struct ent){leafs[half].oid, leafs[half].xid, LEAF1, 0};
    node(ROOT, 1, true, root, 2);

    obj(OMAP, OMAP, 1, 0x4000000B);
    p32(img[OMAP] + 0x28, 0x40000002);
    p64(img[OMAP] + 0x30, ROOT);
    seal(OMAP);

    nxsb(0, 1, 99, false); /* block 0: the format-time copy, its omap is stale */
    desc_default();
}

#define MAC_SYS  0x402
#define MAC_DATA 0x403
#define OB_SYS   0x406
#define OB_DATA  0x407

static const struct vspec base[] = {
    {MAC_SYS, "Macintosh HD", 0x1, VG_A, true},
    {MAC_DATA, "Macintosh HD - Data", 0x40, VG_A, false},
    {0, 0, 0, 0, false},
    {0x404, "Preboot", 0x10, VG_0, false},
    {0x405, "Recovery", 0x4, VG_0, false},
    {OB_SYS, "OpenBoot", 0x1, VG_B, false},
    {OB_DATA, "OpenBoot - Data", 0x40, VG_B, false},
};
#define NBASE (int)(sizeof base / sizeof base[0])

static struct apfs_scan sc;
static struct apfs_groups gr;

static int scan(void)
{
    struct apfs_io io = {rd_cb, NULL, NBLK};

    reads = calls_out_of_range = 0;
    fail_at = -1;
    return apfs_scan(&sc, &io);
}

static void fresh(void)
{
    build(base, NBASE);
}

/* ---- Fletcher-64 ---- */

TEST(fletcher64_matches_the_k51_rule_on_python_vectors) {
    uint8_t v1[16], ff[32], blk[B];

    for (int i = 0; i < 16; i++)
        v1[i] = i + 1;
    memset(ff, 0xFF, sizeof ff);
    CHECK_EQ(apfs_fletcher64(v1, 16), 0x50463c328795a3b1ull);
    CHECK_EQ(apfs_fletcher64(ff, 32), 0xffffffffffffffffull); /* every word is 0 mod 2^32-1 */
    CHECK_EQ(apfs_fletcher64(v1, 0), 0xffffffffffffffffull);

    memset(blk, 0, sizeof blk);
    for (int i = 8; i < B; i++)
        blk[i] = (uint8_t)(i * 7 + 3);
    CHECK_EQ(apfs_fletcher64(blk + 8, B - 8), 0x5693ee3ff7a83be8ull);
    p64(blk, 0x5693ee3ff7a83be8ull);
    CHECK(apfs_cksum_ok(blk));
    blk[2000] ^= 0x10;
    CHECK(!apfs_cksum_ok(blk));
    blk[2000] ^= 0x10;
    blk[3] ^= 1; /* a flipped bit of o_cksum itself */
    CHECK(!apfs_cksum_ok(blk));
}

/* ---- the happy path ---- */

TEST(scan_walks_nxsb_omap_and_volumes) {
    fresh();
    CHECK_EQ(scan(), 0);
    CHECK_EQ(sc.block_size, B);
    CHECK(sc.b0_cksum_ok);
    CHECK_EQ(sc.desc_base, DESC0);
    CHECK_EQ(sc.desc_blocks, DESCN);
    CHECK_EQ(sc.nxsb, 3);
    CHECK_EQ(sc.torn, 1); /* the xid 9 superblock is torn */
    CHECK_EQ(sc.xid, 7);
    CHECK_EQ(sc.csb_blk, DESC0 + 2);
    CHECK_EQ(sc.omap_oid, OMAP);
    CHECK_EQ(sc.omap_tree, ROOT);
    CHECK(sc.omap_cksum_ok);
    CHECK_EQ(sc.cksum_bad_nodes, 0);
    CHECK_EQ(sc.nvols, 6); /* the empty slot 2 is not a volume */
    CHECK_EQ(sc.more, 0);

    CHECK_EQ(sc.vol[0].slot, 0);
    CHECK_EQ(sc.vol[0].err, 0);
    CHECK_STR(sc.vol[0].name, "Macintosh HD");
    CHECK_EQ(sc.vol[0].role, 1);
    CHECK(apfs_vol_sealed(&sc.vol[0]));
    CHECK_STR(apfs_seal_name(&sc.vol[0]), "sealed");
    CHECK_MEM(sc.vol[0].vg, VG_A, 16);
    CHECK_EQ(sc.vol[0].paddr, VOL0); /* of three mappings (xid 3, 4, 9) the xid 4 one is the newest at or below 7 */
    CHECK(sc.vol[0].cksum_ok);
    CHECK_STR(sc.vol[1].name, "Macintosh HD - Data");
    CHECK_EQ(sc.vol[1].role, 0x40);
    CHECK_STR(apfs_seal_name(&sc.vol[1]), "unsealed");
    CHECK_EQ(sc.vol[2].slot, 3); /* Preboot, past the empty slot */
    CHECK_EQ(sc.vol[2].role, 0x10);
    CHECK_STR(apfs_role_name(0x10), "PREBOOT");
    CHECK_STR(apfs_role_name(0xC0), "UPDATE");
    CHECK(apfs_role_name(0x3) == NULL);
    CHECK_EQ(sc.vol[5].oid, OB_DATA);
    CHECK_MEM(sc.vol[5].vg, VG_B, 16);
    CHECK(sc.reads < 60);
    CHECK_EQ(calls_out_of_range, 0);
}

TEST(omap_takes_the_highest_xid_not_above_the_checkpoint) {
    static const uint64_t x5[] = {5}, x7[] = {7}, x9[] = {9}, x2[] = {2}, x3[] = {3};
    static const bool ok[] = {false};

    fresh();
    /* entries for the first volume: xid 3 "OLD", xid 4 "Macintosh HD", xid 9 "FUTURE" */
    desc(x7, ok, 1);
    CHECK_EQ(scan(), 0);
    CHECK_EQ(sc.xid, 7);
    CHECK_STR(sc.vol[0].name, "Macintosh HD");
    desc(x9, ok, 1);
    CHECK_EQ(scan(), 0);
    CHECK_EQ(sc.xid, 9);
    CHECK_STR(sc.vol[0].name, "FUTURE");
    desc(x5, ok, 1);
    CHECK_EQ(scan(), 0);
    CHECK_STR(sc.vol[0].name, "Macintosh HD");
    desc(x3, ok, 1);
    CHECK_EQ(scan(), 0);
    CHECK_STR(sc.vol[0].name, "OLD"); /* only the xid 3 mapping is at or below 3 */
    CHECK_EQ(sc.vol[1].err, APFS_E_NOTFOUND); /* every other mapping starts at xid 4 */
    desc(x2, ok, 1);
    CHECK_EQ(scan(), 0);
    CHECK_EQ(sc.vol[0].err, APFS_E_NOTFOUND);
    CHECK_EQ(sc.nvols, 6);
}

TEST(omap_search_follows_the_non_leaf_key_when_one_oid_spans_two_leaves) {
    struct ent root[2], a[2], b[2];

    fresh();
    /* the same oid in both leaves: (0x402,3) -> STALE | (0x402,6) -> VOL0 */
    a[0] = (struct ent){MAC_SYS, 3, STALE, 0};
    a[1] = (struct ent){MAC_SYS, 4, STALE, 0};
    b[0] = (struct ent){MAC_SYS, 6, VOL0, 0};
    b[1] = (struct ent){MAC_SYS, 9, FUTURE, 0};
    node(LEAF0, 0, false, a, 2);
    node(LEAF1, 0, false, b, 2);
    root[0] = (struct ent){MAC_SYS, 3, LEAF0, 0};
    root[1] = (struct ent){MAC_SYS, 6, LEAF1, 0};
    node(ROOT, 1, true, root, 2);
    CHECK_EQ(scan(), 0);
    CHECK_STR(sc.vol[0].name, "Macintosh HD"); /* xid 7: (0x402,6) in the second leaf */
    CHECK_EQ(sc.vol[1].err, APFS_E_NOTFOUND);  /* the other oids are not in these leaves */
    {
        static const uint64_t x5[] = {5};
        static const bool ok[] = {false};

        desc(x5, ok, 1);
        CHECK_EQ(scan(), 0);
        CHECK_STR(sc.vol[0].name, "OLD"); /* xid 5: the second leaf's first key (xid 6) is above, so leaf one, xid 4 */
        CHECK_EQ(sc.vol[0].paddr, STALE);
    }
}

TEST(a_torn_checkpoint_is_skipped_and_all_torn_is_refused) {
    static const uint64_t xid[] = {5, 9, 7};
    static const bool torn_hi[] = {false, true, false}, torn_all[] = {true, true, true}, none[] = {false, false, false};

    fresh();
    desc(xid, torn_hi, 3);
    CHECK_EQ(scan(), 0);
    CHECK_EQ(sc.xid, 7); /* the xid 9 block has the highest xid and a bad checksum */
    CHECK_EQ(sc.torn, 1);
    CHECK_EQ(sc.csb_blk, DESC0 + 3);
    desc(xid, none, 3);
    CHECK_EQ(scan(), 0);
    CHECK_EQ(sc.xid, 9);
    CHECK_EQ(sc.torn, 0);
    desc(xid, torn_all, 3);
    CHECK_EQ(scan(), APFS_E_NO_CSB);
    CHECK_EQ(sc.torn, 3);
    CHECK_EQ(sc.nvols, 0);
    /* block 0 is not mandatory: a bad checksum there is only reported */
    desc_default();
    img[0][0x100] ^= 1;
    CHECK_EQ(scan(), 0);
    CHECK(!sc.b0_cksum_ok);
    CHECK_EQ(sc.xid, 7);
}

TEST(the_chosen_superblock_supplies_the_omap_not_block_zero) {
    fresh();
    CHECK_EQ(scan(), 0); /* block 0 names omap 99, which is empty; the checkpoint names OMAP */
    CHECK_EQ(sc.omap_oid, OMAP);
    CHECK_EQ(sc.nvols, 6);
}

/* ---- refused containers ---- */

TEST(block_zero_and_descriptor_area_refusals) {
    struct apfs_io io = {rd_cb, NULL, NBLK};

    fresh();
    p32(img[0] + 0x68, 0x80000000u | DESCN);
    CHECK_EQ(scan(), APFS_E_DESC_TREE);
    CHECK(strstr(apfs_strerror(APFS_E_DESC_TREE), "tree"));
    fresh();
    p32(img[0] + 0x24, 8192);
    CHECK_EQ(scan(), APFS_E_BLOCKSIZE);
    fresh();
    p32(img[0] + 0x20, 0x12345678);
    CHECK_EQ(scan(), APFS_E_MAGIC);
    fresh();
    p32(img[0] + 0x68, 0x7FFFFFFF); /* absurdly many blocks */
    CHECK_EQ(scan(), APFS_E_DESC_RANGE);
    CHECK_EQ(reads, 1);
    fresh();
    p32(img[0] + 0x68, 0);
    CHECK_EQ(scan(), APFS_E_DESC_RANGE);
    fresh();
    p64(img[0] + 0x70, NBLK - 2); /* base + blocks runs past the container */
    CHECK_EQ(scan(), APFS_E_DESC_RANGE);
    fresh();
    p64(img[0] + 0x70, 0xFFFFFFFFFFFFFFF0ull);
    CHECK_EQ(scan(), APFS_E_DESC_RANGE);
    fresh();
    p64(img[0] + 0x70, 0);
    CHECK_EQ(scan(), APFS_E_DESC_RANGE);
    CHECK_EQ(calls_out_of_range, 0);
    /* arguments */
    io.nblocks = 0;
    CHECK_EQ(apfs_scan(&sc, &io), APFS_E_ARG);
    io.nblocks = NBLK;
    io.read = NULL;
    CHECK_EQ(apfs_scan(&sc, &io), APFS_E_ARG);
    CHECK_EQ(apfs_scan(&sc, NULL), APFS_E_ARG);
}

TEST(read_failures_end_the_scan) {
    struct apfs_io io = {rd_cb, NULL, NBLK};

    fresh();
    fail_at = 0;
    CHECK_EQ(apfs_scan(&sc, &io), APFS_E_IO);
    fail_at = DESC0 + 4;
    CHECK_EQ(apfs_scan(&sc, &io), APFS_E_IO);
    fail_at = OMAP;
    CHECK_EQ(apfs_scan(&sc, &io), APFS_E_IO);
    fail_at = VOL0 + 1; /* one volume's superblock only */
    CHECK_EQ(apfs_scan(&sc, &io), 0);
    CHECK_EQ(sc.vol[1].err, APFS_E_IO);
    CHECK_EQ(sc.vol[0].err, 0);
    CHECK_EQ(sc.vol[2].err, 0);
    CHECK_EQ(sc.vol[1].err_blk, VOL0 + 1);
    fail_at = -1;
}

TEST(a_bad_omap_phys_is_refused) {
    fresh();
    p64(img[OMAP] + 0x30, 0); /* tree oid 0 */
    CHECK_EQ(scan(), APFS_E_OMAP);
    fresh();
    p32(img[OMAP] + 0x18, 0x4000000C); /* not an omap object */
    CHECK_EQ(scan(), APFS_E_OMAP);
    fresh();
    p32(img[OMAP] + 0x28, 0x40000003); /* tree type is not a B-tree */
    CHECK_EQ(scan(), APFS_E_OMAP);
    fresh();
    p64(img[OMAP] + 0x30, NBLK + 5); /* the tree root is outside the container */
    seal(OMAP);
    CHECK_EQ(scan(), 0);
    CHECK_EQ(sc.vol[0].err, APFS_E_RANGE);
    CHECK_EQ(calls_out_of_range, 0); /* the reader never asked for it */
    fresh();
    p64(img[DESC0 + 2] + 0xA0, NBLK + 1);
    seal(DESC0 + 2);
    CHECK_EQ(scan(), APFS_E_RANGE);
}

/* ---- malformed B-trees: refused, no crash, no hang ---- */

static void all_vol_err(int err)
{
    CHECK_EQ(scan(), 0);
    CHECK_EQ(sc.nvols, 6);
    for (uint32_t i = 0; i < sc.nvols; i++)
        CHECK_EQ(sc.vol[i].err, err);
    CHECK(sc.reads < 200);
    CHECK_EQ(calls_out_of_range, 0);
}

TEST(nkeys_too_large_is_refused) {
    fresh();
    p32(img[ROOT] + 0x24, 0xFFFFFF);
    seal(ROOT);
    all_vol_err(APFS_E_TREE);
    fresh();
    p32(img[ROOT] + 0x24, 3); /* three entries, a table of two */
    seal(ROOT);
    all_vol_err(APFS_E_TREE);
    fresh();
    p32(img[LEAF0] + 0x24, 0x40000000);
    seal(LEAF0);
    CHECK_EQ(scan(), 0);
    CHECK_EQ(sc.vol[0].err, APFS_E_TREE);
}

TEST(bad_table_space_and_entry_offsets_are_refused) {
    fresh();
    p16(img[ROOT] + 0x28, 0xFFFF); /* table off */
    seal(ROOT);
    all_vol_err(APFS_E_TREE);
    fresh();
    p16(img[ROOT] + 0x2A, 0xFFFF); /* table length */
    seal(ROOT);
    all_vol_err(APFS_E_TREE);
    fresh();
    p16(img[ROOT] + 0x38, 0x0FF0); /* key offset of entry 0 past the key area */
    seal(ROOT);
    all_vol_err(APFS_E_TREE);
    fresh();
    p16(img[ROOT] + 0x3A, 0); /* value offset 0 */
    seal(ROOT);
    all_vol_err(APFS_E_TREE);
    fresh();
    p16(img[ROOT] + 0x3A, 0x0FF0); /* value offset below the keys */
    seal(ROOT);
    all_vol_err(APFS_E_TREE);
    fresh();
    p16(img[LEAF0] + 0x3A + 4, 0x0FFE); /* a leaf value offset out of range */
    seal(LEAF0);
    CHECK_EQ(scan(), 0);
    CHECK_EQ(sc.vol[0].err, APFS_E_TREE);
    fresh();
    p16(img[ROOT] + 0x20, 0x01 | 0x02); /* FIXED_KV missing */
    seal(ROOT);
    all_vol_err(APFS_E_TREE);
}

TEST(a_cycle_in_the_child_pointers_ends_at_once) {
    struct ent root[1], mid[1];

    fresh();
    /* the root's only child is the root itself */
    root[0] = (struct ent){0, 0, ROOT, 0};
    node(ROOT, 1, true, root, 1);
    all_vol_err(APFS_E_TREE);

    fresh();
    /* root (level 2) -> A (level 1) -> A */
    root[0] = (struct ent){0, 0, LEAF0, 0};
    node(ROOT, 2, true, root, 1);
    mid[0] = (struct ent){0, 0, LEAF0, 0};
    node(LEAF0, 1, false, mid, 1);
    all_vol_err(APFS_E_TREE);

    fresh();
    /* root (level 2) -> A (level 1) -> B (level 1... a lie) -> A: levels must fall by one each step */
    root[0] = (struct ent){0, 0, LEAF0, 0};
    node(ROOT, 2, true, root, 1);
    mid[0] = (struct ent){0, 0, LEAF1, 0};
    node(LEAF0, 1, false, mid, 1);
    mid[0] = (struct ent){0, 0, LEAF0, 0};
    node(LEAF1, 1, false, mid, 1);
    all_vol_err(APFS_E_TREE);
}

TEST(tree_depth_and_level_flag_mismatches_are_refused) {
    struct ent root[1];

    fresh();
    root[0] = (struct ent){0, 0, LEAF0, 0};
    node(ROOT, 100, true, root, 1);
    all_vol_err(APFS_E_DEPTH);
    fresh();
    node(ROOT, 8, true, root, 1);
    all_vol_err(APFS_E_DEPTH);
    fresh();
    node(ROOT, 7, true, root, 1); /* allowed depth, but the child is a leaf at level 0, not 6 */
    all_vol_err(APFS_E_TREE);
    fresh();
    p16(img[ROOT] + 0x22, 0); /* LEAF flag clear at level 0 */
    seal(ROOT);
    all_vol_err(APFS_E_TREE);
    fresh();
    p16(img[ROOT] + 0x20, 0x04 | 0x02); /* the root without the ROOT flag */
    seal(ROOT);
    all_vol_err(APFS_E_TREE);
    fresh();
    p32(img[ROOT] + 0x18, 0x40000005); /* a space manager, not a B-tree node */
    seal(ROOT);
    all_vol_err(APFS_E_TREE);
}

TEST(a_child_pointer_outside_the_container_is_never_read) {
    struct ent root[1];

    fresh();
    root[0] = (struct ent){0, 0, NBLK + 1000, 0};
    node(ROOT, 1, true, root, 1);
    all_vol_err(APFS_E_RANGE);
    fresh();
    root[0] = (struct ent){0, 0, 0xFFFFFFFFFFFFFFFFull, 0};
    node(ROOT, 1, true, root, 1);
    all_vol_err(APFS_E_RANGE);
}

TEST(an_unmapped_oid_and_a_bad_apsb_fail_only_that_volume) {
    fresh();
    memcpy(img[VOL0 + 3] + 0x20, "XXXX", 4); /* Preboot's magic */
    seal(VOL0 + 3);
    p32(img[VOL0 + 4] + 0x18, 0x0C); /* Recovery's object type */
    seal(VOL0 + 4);
    p64(img[DESC0 + 2] + 0xB8 + 8 * 2, 0x999); /* empty slot 2 now names an oid the omap lacks */
    seal(DESC0 + 2);
    CHECK_EQ(scan(), 0);
    CHECK_EQ(sc.nvols, 7);
    CHECK_EQ(sc.vol[0].err, 0);
    CHECK_EQ(sc.vol[2].slot, 2);
    CHECK_EQ(sc.vol[2].err, APFS_E_NOTFOUND);
    CHECK_EQ(sc.vol[3].err, APFS_E_APSB);
    CHECK_EQ(sc.vol[3].err_blk, VOL0 + 3);
    CHECK_EQ(sc.vol[4].err, APFS_E_APSB);
    CHECK_EQ(sc.vol[4].err_type, 0x0C);
    CHECK_EQ(sc.vol[5].err, 0);
    CHECK_EQ(sc.vol[6].err, 0);
    apfs_groups_build(&sc, VG_B, &gr);
    CHECK_EQ(gr.ungrouped, 3); /* the volumes that failed are in no group */
    CHECK_EQ(gr.n, 2);
}

TEST(bad_checksums_beyond_the_nxsb_are_reported_not_fatal) {
    fresh();
    img[LEAF1][0x500] ^= 1;
    img[VOL0 + 5][0x600] ^= 1;
    img[OMAP][0x40] ^= 1;
    CHECK_EQ(scan(), 0);
    CHECK(!sc.omap_cksum_ok);
    CHECK_EQ(sc.cksum_bad_nodes, 4); /* the leaf, read once per lookup that reaches it: 4 volumes */
    CHECK(!sc.vol[4].cksum_ok);      /* slot 5 is the fifth stored volume */
    CHECK_STR(sc.vol[4].name, "OpenBoot");
    CHECK(sc.vol[0].cksum_ok);
}

TEST(a_volume_name_is_cut_and_printable) {
    fresh();
    memset(img[VOL0] + 0x2C0, 'A', 256); /* no NUL in the 256 bytes */
    seal(VOL0);
    memcpy(img[VOL0 + 1] + 0x2C0, "a\tb\xC3\xA9", 6); /* a tab and a UTF-8 e-acute */
    seal(VOL0 + 1);
    CHECK_EQ(scan(), 0);
    CHECK_EQ(strlen(sc.vol[0].name), APFS_NAME_MAX - 1);
    CHECK_EQ(sc.vol[0].name[APFS_NAME_MAX - 1], 0);
    CHECK_STR(sc.vol[1].name, "a?b??");
}

TEST(more_volumes_than_fit_are_counted_and_max_fs_is_clamped) {
    struct vspec many[100];

    for (int i = 0; i < 100; i++)
        many[i] = (struct vspec){0x1000 + i, "V", 0x2, VG_C, false};
    build(many, 100);
    CHECK_EQ(scan(), 0);
    CHECK_EQ(sc.nvols, APFS_VOL_MAX);
    CHECK_EQ(sc.more, 100 - APFS_VOL_MAX);
    CHECK(sc.reads < 400);
    /* nx_max_file_systems far above the 100 entries of nx_fs_oid[] */
    build(many, 100);
    p32(img[DESC0 + 2] + 0xB4, 0xFFFFFFFFu);
    seal(DESC0 + 2);
    CHECK_EQ(scan(), 0);
    CHECK_EQ(sc.max_fs, 0xFFFFFFFFu);
    CHECK_EQ(sc.nvols + sc.more, 100);
    /* and below it: only the first slots */
    build(many, 100);
    p32(img[DESC0 + 2] + 0xB4, 3);
    seal(DESC0 + 2);
    CHECK_EQ(scan(), 0);
    CHECK_EQ(sc.nvols, 3);
}

/* ---- volume groups ---- */

TEST(groups_pair_system_and_data_and_name_the_macos_candidate) {
    fresh();
    CHECK_EQ(scan(), 0);
    apfs_groups_build(&sc, VG_B, &gr);
    CHECK(gr.ob_known);
    CHECK_EQ(gr.n, 2);
    CHECK_EQ(gr.ungrouped, 2); /* Preboot and Recovery carry a zero group id */
    CHECK_EQ(gr.n_macos, 1);
    CHECK_MEM(gr.g[0].vg, VG_A, 16);
    CHECK_EQ(gr.g[0].nvols, 2);
    CHECK_EQ(gr.g[0].system, 0);
    CHECK_EQ(gr.g[0].data, 1);
    CHECK(gr.g[0].sealed);
    CHECK(gr.g[0].macos);
    CHECK(!gr.g[0].openboot);
    CHECK_MEM(gr.g[1].vg, VG_B, 16);
    CHECK(gr.g[1].openboot);
    CHECK(!gr.g[1].macos); /* OpenBoot's own group, whatever it holds */
    CHECK_EQ(gr.openboot, 1);
    CHECK_EQ(gr.g[1].system, 4);
}

TEST(groups_without_a_known_openboot_vg_name_no_candidate) {
    fresh();
    CHECK_EQ(scan(), 0);
    apfs_groups_build(&sc, NULL, &gr);
    CHECK(!gr.ob_known);
    CHECK_EQ(gr.openboot, -1);
    CHECK_EQ(gr.n_macos, 0);
    CHECK_EQ(gr.n, 2);
    /* an OpenBoot vg that is not on the disk: nothing is OpenBoot's, both pairs look like macOS but only the
     * sealed one is a candidate */
    apfs_groups_build(&sc, VG_C, &gr);
    CHECK_EQ(gr.openboot, -1);
    CHECK_EQ(gr.n_macos, 1);
    CHECK(gr.g[0].macos);
    CHECK(!gr.g[1].macos);
    /* OpenBoot is the sealed pair: then nothing is left */
    apfs_groups_build(&sc, VG_A, &gr);
    CHECK_EQ(gr.openboot, 0);
    CHECK_EQ(gr.n_macos, 0);
}

TEST(groups_need_a_sealed_system_and_a_data_volume_by_exact_role) {
    struct vspec v[] = {
        {0x402, "Macintosh HD", 0x1, VG_A, false}, /* unsealed System */
        {0x403, "Macintosh HD - Data", 0x40, VG_A, false},
        {0x406, "OpenBoot", 0x1, VG_B, false},
        {0x407, "OpenBoot - Data", 0x40, VG_B, false},
    };

    build(v, 4);
    CHECK_EQ(scan(), 0);
    apfs_groups_build(&sc, VG_B, &gr);
    CHECK_EQ(gr.n_macos, 0);
    v[0].sealed = true;
    v[1].role = 0x41; /* SYSTEM|DATA bits are not the DATA role */
    build(v, 4);
    CHECK_EQ(scan(), 0);
    apfs_groups_build(&sc, VG_B, &gr);
    CHECK_EQ(gr.n_macos, 0);
    v[1].role = 0x40;
    v[0].role = 0x2; /* USER, not SYSTEM */
    build(v, 4);
    CHECK_EQ(scan(), 0);
    apfs_groups_build(&sc, VG_B, &gr);
    CHECK_EQ(gr.n_macos, 0);
    v[0].role = 0x1;
    v[1].oid = 0; /* no Data volume at all */
    build(v, 4);
    CHECK_EQ(scan(), 0);
    apfs_groups_build(&sc, VG_B, &gr);
    CHECK_EQ(gr.n_macos, 0);
    v[1].oid = 0x403;
    build(v, 4);
    CHECK_EQ(scan(), 0);
    apfs_groups_build(&sc, VG_B, &gr);
    CHECK_EQ(gr.n_macos, 1); /* the same layout, now complete */
}

TEST(two_macos_pairs_are_two_candidates) {
    struct vspec v[] = {
        {0x402, "Macintosh HD", 0x1, VG_A, true},
        {0x403, "Macintosh HD - Data", 0x40, VG_A, false},
        {0x404, "Macintosh HD 2", 0x1, VG_C, true},
        {0x405, "Macintosh HD 2 - Data", 0x40, VG_C, false},
        {0x406, "OpenBoot", 0x1, VG_B, false},
        {0x407, "OpenBoot - Data", 0x40, VG_B, false},
    };

    build(v, 6);
    CHECK_EQ(scan(), 0);
    apfs_groups_build(&sc, VG_B, &gr);
    CHECK_EQ(gr.n, 3);
    CHECK_EQ(gr.n_macos, 2);
    CHECK(gr.g[0].macos && gr.g[1].macos && !gr.g[2].macos);
}

/* ---- the bootvol verdict ---- */

static struct apfs_tally ty;

/* One partition as bootmac.c does it: scan, group by OpenBoot's vg, tally. */
static void tally_one(unsigned idx, const uint8_t *ob_vg)
{
    CHECK_EQ(scan(), 0);
    apfs_groups_build(&sc, ob_vg, &gr);
    apfs_tally_partition(&ty, idx, &sc, &gr);
}

TEST(a_clean_container_with_one_macos_group_and_openboot_agreeing_is_one_candidate) {
    fresh();
    apfs_tally_init(&ty);
    tally_one(0, VG_B);
    CHECK(apfs_scan_complete(&sc));
    CHECK(apfs_scan_cksum_ok(&sc));
    CHECK_EQ(ty.nmac, 1);
    CHECK_EQ(ty.nrec, 2);
    CHECK(ty.ob_found);
    CHECK(!ty.incomplete);
    CHECK_EQ(ty.rec[0].kind, APFS_REC_MACOS);
    CHECK_EQ(ty.rec[0].mac, 0);
    CHECK_MEM(ty.rec[0].vg, VG_A, 16);
    CHECK_STR(ty.rec[0].name, "Macintosh HD");
    CHECK_EQ(ty.rec[1].kind, APFS_REC_OPENBOOT);
    CHECK_STR(ty.rec[1].name, "OpenBoot");
    CHECK_EQ(apfs_verdict(&ty, true, true, true), 0);
    CHECK_EQ(apfs_verdict(&ty, true, false, false), 0); /* boot-volume unset: nothing to compare */
}

/* Two macOS installs; the second one's System APSB gives ERR, so that group is only a Data volume. The first
 * is then the only group that qualifies, and the answer would name it although the truth is not known. */
TEST(an_err_volume_stops_the_verdict_though_one_group_qualifies) {
    struct vspec v[] = {
        {0x402, "Macintosh HD", 0x1, VG_A, true},
        {0x403, "Macintosh HD - Data", 0x40, VG_A, false},
        {0x404, "Macintosh HD 2", 0x1, VG_C, true},
        {0x405, "Macintosh HD 2 - Data", 0x40, VG_C, false},
        {0x406, "OpenBoot", 0x1, VG_B, false},
        {0x407, "OpenBoot - Data", 0x40, VG_B, false},
    };

    build(v, 6);
    memcpy(img[VOL0 + 2] + 0x20, "XXXX", 4);
    seal(VOL0 + 2);
    apfs_tally_init(&ty);
    tally_one(0, VG_B);
    CHECK_EQ(sc.err_vols, 1);
    CHECK(!apfs_scan_complete(&sc));
    CHECK(apfs_scan_cksum_ok(&sc)); /* the checksums are fine, the volume is not read */
    CHECK_EQ(ty.nmac, 1);
    CHECK(ty.incomplete);
    CHECK_EQ(apfs_verdict(&ty, true, true, true), APFS_STOP_UNREAD);
}

TEST(volumes_past_the_sixteenth_stop_the_verdict) {
    struct vspec v[20];

    for (int i = 0; i < 16; i++)
        v[i] = (struct vspec){0x1000 + i, "Filler", 0x2, VG_0, false};
    v[0] = (struct vspec){0x402, "Macintosh HD", 0x1, VG_A, true};
    v[1] = (struct vspec){0x403, "Macintosh HD - Data", 0x40, VG_A, false};
    v[2] = (struct vspec){0x406, "OpenBoot", 0x1, VG_B, false};
    v[3] = (struct vspec){0x407, "OpenBoot - Data", 0x40, VG_B, false};
    /* the second install is volumes 17 and 18 */
    v[16] = (struct vspec){0x404, "Macintosh HD 2", 0x1, VG_C, true};
    v[17] = (struct vspec){0x405, "Macintosh HD 2 - Data", 0x40, VG_C, false};
    v[18] = (struct vspec){0x2000, "Filler", 0x2, VG_0, false};
    v[19] = (struct vspec){0x2001, "Filler", 0x2, VG_0, false};
    build(v, 20);
    apfs_tally_init(&ty);
    tally_one(0, VG_B);
    CHECK_EQ(sc.more, 4);
    CHECK(!apfs_scan_complete(&sc));
    CHECK_EQ(ty.nmac, 1);
    CHECK_EQ(apfs_verdict(&ty, true, true, true), APFS_STOP_UNREAD);
}

TEST(any_failed_checksum_stops_the_verdict) {
    for (int what = 0; what < 4; what++) {
        fresh();
        if (what == 0)
            img[0][0x300] ^= 1; /* block 0 */
        if (what == 1)
            img[OMAP][0x40] ^= 1;
        if (what == 2)
            img[LEAF1][0x500] ^= 1; /* a B-tree node */
        if (what == 3)
            img[VOL0 + 5][0x600] ^= 1; /* an APSB */
        apfs_tally_init(&ty);
        tally_one(0, VG_B);
        CHECK(!apfs_scan_cksum_ok(&sc));
        CHECK(!apfs_scan_complete(&sc));
        CHECK(ty.incomplete);
        CHECK_EQ(apfs_verdict(&ty, true, true, true) & APFS_STOP_UNREAD, APFS_STOP_UNREAD);
    }
    fresh();
    img[VOL0 + 5][0x600] ^= 1;
    CHECK_EQ(scan(), 0);
    CHECK_EQ(sc.bad_vols, 1);
    CHECK_EQ(sc.err_vols, 0);
}

TEST(a_partition_that_failed_or_was_not_listed_stops_the_verdict) {
    fresh();
    apfs_tally_init(&ty);
    tally_one(0, VG_B);
    CHECK_EQ(apfs_verdict(&ty, true, true, true), 0);
    apfs_tally_unread(&ty);
    CHECK(ty.incomplete);
    CHECK_EQ(apfs_verdict(&ty, true, true, true), APFS_STOP_UNREAD);
}

/* The reader cross-check: with a known apfs-preboot-uuid, OpenBoot's own group has to be on the disk. A wrong VG
 * offset or byte order would miss it and then the "candidate" carries a wrong VG. */
TEST(openboot_group_not_on_the_disk_stops_the_verdict) {
    fresh();
    apfs_tally_init(&ty);
    tally_one(0, VG_C); /* apfs-preboot-uuid names a group the disk does not hold */
    CHECK_EQ(ty.nmac, 1);
    CHECK(!ty.ob_found);
    CHECK(!ty.incomplete);
    CHECK_EQ(apfs_verdict(&ty, true, true, true), APFS_STOP_OB_MISSING);
    CHECK_EQ(apfs_verdict(&ty, true, false, false), APFS_STOP_OB_MISSING);
    /* no apfs-preboot-uuid at all: nothing is told apart, no candidate either */
    apfs_tally_init(&ty);
    tally_one(0, NULL);
    CHECK_EQ(ty.nmac, 0);
    CHECK_EQ(apfs_verdict(&ty, false, false, false), APFS_STOP_NONE | APFS_STOP_OB_UNKNOWN);
}

TEST(boot_volume_naming_another_vg_stops_the_verdict) {
    fresh();
    apfs_tally_init(&ty);
    tally_one(0, VG_B);
    CHECK_EQ(apfs_verdict(&ty, true, true, false), APFS_STOP_BV_DIFFERS);
    CHECK_EQ(apfs_verdict(&ty, true, true, true), 0);
    CHECK_EQ(apfs_verdict(&ty, true, false, false), 0);
}

TEST(no_candidate_and_two_candidates_are_stops) {
    struct vspec v[] = {
        {0x402, "Macintosh HD", 0x1, VG_A, true},
        {0x403, "Macintosh HD - Data", 0x40, VG_A, false},
        {0x404, "Macintosh HD 2", 0x1, VG_C, true},
        {0x405, "Macintosh HD 2 - Data", 0x40, VG_C, false},
        {0x406, "OpenBoot", 0x1, VG_B, false},
        {0x407, "OpenBoot - Data", 0x40, VG_B, false},
    };

    build(v, 6);
    apfs_tally_init(&ty);
    tally_one(0, VG_B);
    CHECK_EQ(ty.nmac, 2);
    CHECK_EQ(ty.rec[0].mac, 0);
    CHECK_EQ(ty.rec[1].mac, 1);
    CHECK_EQ(apfs_verdict(&ty, true, true, true), APFS_STOP_AMBIGUOUS);
    fresh();
    apfs_tally_init(&ty);
    tally_one(0, VG_A); /* the sealed pair is OpenBoot's: no candidate is left */
    CHECK_EQ(ty.nmac, 0);
    CHECK(ty.ob_found);
    CHECK_EQ(apfs_verdict(&ty, true, true, true), APFS_STOP_NONE);
}

TEST(several_partitions_number_their_candidates_in_order) {
    fresh();
    apfs_tally_init(&ty);
    tally_one(0, VG_B);
    tally_one(3, VG_B);
    CHECK_EQ(ty.nmac, 2);
    CHECK_EQ(ty.nrec, 4);
    CHECK_EQ(ty.rec[0].part, 0);
    CHECK_EQ(ty.rec[2].part, 3);
    CHECK_EQ(ty.rec[2].mac, 1);
    CHECK_EQ(apfs_verdict(&ty, true, true, true), APFS_STOP_AMBIGUOUS);
}

/* The groups of a partition are at most APFS_VOL_MAX; the records are sized for eight partitions of them. A
 * candidate that has no record could not be named in the answer, so it must stop the verdict. */
TEST(a_group_without_a_record_stops_the_verdict) {
    fresh();
    apfs_tally_init(&ty);
    CHECK_EQ(scan(), 0);
    apfs_groups_build(&sc, VG_B, &gr);
    for (unsigned i = 0; i < APFS_REC_MAX / 2; i++)
        apfs_tally_partition(&ty, 0, &sc, &gr);
    CHECK_EQ(ty.nrec, APFS_REC_MAX);
    CHECK(!ty.incomplete); /* full, not over */
    apfs_tally_partition(&ty, 0, &sc, &gr);
    CHECK_EQ(ty.nrec, APFS_REC_MAX);
    CHECK_EQ(ty.nmac, APFS_REC_MAX / 2 + 1);
    CHECK(ty.incomplete);
    CHECK_EQ(apfs_verdict(&ty, true, true, true) & APFS_STOP_UNREAD, APFS_STOP_UNREAD);
    CHECK(APFS_REC_MAX >= 8 * APFS_VOL_MAX);
}

TEST(every_stop_bit_has_a_text_and_nothing_else_does) {
    for (unsigned b = 1; b < 256; b <<= 1) {
        bool known = b <= APFS_STOP_BV_DIFFERS;

        CHECK((apfs_stop_name(b) != NULL) == known);
    }
    CHECK(apfs_stop_name(0) == NULL);
    CHECK(apfs_stop_name(3) == NULL); /* two bits are not one reason */
}

/* ---- the APSB reached through the omap is the one asked for ---- */

TEST(an_apsb_with_another_oid_or_a_newer_xid_than_the_checkpoint_is_refused) {
    fresh();
    p64(img[VOL0 + 1] + 0x08, MAC_SYS); /* the Data volume's mapping lands on the System volume's oid */
    seal(VOL0 + 1);
    p64(img[VOL0 + 3] + 0x10, 8); /* Preboot (slot 3, vol[2]) written after the checkpoint (xid 7) */
    seal(VOL0 + 3);
    p64(img[VOL0 + 4] + 0x10, 7); /* Recovery (slot 4, vol[3]) at the checkpoint: fine */
    seal(VOL0 + 4);
    CHECK_EQ(scan(), 0);
    CHECK_EQ(sc.vol[0].err, 0);
    CHECK_EQ(sc.vol[1].err, APFS_E_APSB);
    CHECK_EQ(sc.vol[1].err_blk, VOL0 + 1);
    CHECK_EQ(sc.vol[2].err, APFS_E_APSB);
    CHECK_EQ(sc.vol[3].err, 0);
    CHECK_EQ(sc.err_vols, 2);
    apfs_groups_build(&sc, VG_B, &gr);
    CHECK_EQ(gr.ungrouped, 3); /* Data and Preboot now, Recovery has no group id */
}

/* ---- the VG text ---- */

TEST(guid_text_parses_back_to_the_bytes_and_nothing_else) {
    uint8_t out[16];
    char text[BOOTMAC_GUID_TEXT];

    CHECK(bootmac_guid_parse("2F000001-0000-4000-8000-AF000000001C", out));
    CHECK_EQ(out[0], 0x2F);
    CHECK_EQ(out[15], 0x1C);
    bootmac_fmt_guid(out, text);
    CHECK_STR(text, "2F000001-0000-4000-8000-AF000000001C");
    CHECK(bootmac_guid_parse("2f000001-0000-4000-8000-af000000001c", out)); /* lower case */
    CHECK_EQ(out[10], 0xAF);

    memset(out, 0x55, sizeof out);
    CHECK(!bootmac_guid_parse("", out));
    CHECK(!bootmac_guid_parse("2F000001-3E0B-43BA-9252-AF000000001", out));    /* one short */
    CHECK(!bootmac_guid_parse("2F000001-0000-4000-8000-AF000000001CC", out));   /* one long */
    CHECK(!bootmac_guid_parse("2F000001+3E0B-43BA-9252-AF000000001C", out));    /* a dash is not a dash */
    CHECK(!bootmac_guid_parse("2F000001-3E0B-43BA-9252-AF000000001G", out));    /* not hex */
    CHECK(!bootmac_guid_parse("2F0000013E0B-43BA-9252-AF000000001C0", out));
    CHECK_EQ(out[0], 0x55); /* untouched by every refusal */
}

/* An APFS-typed partition whose block 0 is not an NXSB (a half-created stub, all zero) is skipped and counted: it neither
 * makes the reading incomplete nor adds a candidate. A real container next to it stays exactly one candidate, and with the
 * real container damaged (checksum) the verdict is still a stop. */
TEST(a_partition_that_is_not_an_nxsb_is_skipped_not_unread) {
    fresh();
    apfs_tally_init(&ty);
    tally_one(0, VG_B);
    CHECK_EQ(apfs_verdict(&ty, true, true, true), 0);
    memset(img[0], 0, B); /* the stub: block 0 all zero */
    CHECK_EQ(scan(), APFS_E_MAGIC);
    CHECK(apfs_tally_scan_failed(&ty, APFS_E_MAGIC));
    CHECK_EQ(ty.nskipped, 1);
    CHECK(!ty.incomplete);
    CHECK_EQ(ty.nmac, 1);
    CHECK_EQ(apfs_verdict(&ty, true, true, true), 0);
    /* any other failure is still unread */
    CHECK(!apfs_tally_scan_failed(&ty, APFS_E_DESC_RANGE));
    CHECK(ty.incomplete);
    CHECK_EQ(apfs_verdict(&ty, true, true, true), APFS_STOP_UNREAD);
    /* only skipped partitions: no candidate, still a stop */
    apfs_tally_init(&ty);
    CHECK(apfs_tally_scan_failed(&ty, APFS_E_MAGIC));
    CHECK_EQ(apfs_verdict(&ty, true, true, true) & APFS_STOP_NONE, APFS_STOP_NONE);
}
