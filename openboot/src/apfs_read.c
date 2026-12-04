/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "apfs_read.h"

/*
 * Layout (K51): obj_phys o_cksum@0 o_oid@8 o_xid@0x10 o_type@0x18 (the object type is the low 16 bits, the
 * high bits are storage flags). NXSB: magic@0x20 block_size@0x24 xp_desc_blocks@0x68 (u32, top bit set =
 * a tree) xp_desc_base@0x70 omap_oid@0xA0 max_file_systems@0xB4 fs_oid[100]@0xB8. omap_phys: tree_type@0x28
 * tree_oid@0x30. B-tree node: flags@0x20 level@0x22 nkeys@0x24 table_space off@0x28 len@0x2A, data@0x38;
 * FIXED_KV table entries are {u16 k, u16 v}, keys at key_base + k, values at val_base - v, val_base = B
 * (B - 40 in the root, which ends with btree_info_t). omap key {oid@0, xid@8}, omap value {flags@0, size@4,
 * paddr@8}, a non-leaf value is the child's block. APSB: magic@0x20 incompat features@0x38 volname@0x2C0
 * (256) role@0x3C4 volume_group_id@0x3F0 integrity_meta_oid@0x400.
 */

#define NXSB_MAGIC 0x4253584Eu
#define APSB_MAGIC 0x42535041u

#define OT_MASK          0xFFFFu
#define OT_NX_SUPERBLOCK 0x1u
#define OT_BTREE         0x2u
#define OT_BTREE_NODE    0x3u
#define OT_OMAP          0xBu
#define OT_FS            0xDu

#define BTN_ROOT  0x1u
#define BTN_LEAF  0x2u
#define BTN_FIXED 0x4u
#define BTN_HDR   0x38u /* btn_data */
#define BTN_INFO  40u   /* btree_info_t at the end of the root */

#define INCOMPAT_SEALED 0x20u
#define XP_DESC_TREE    0x80000000u
#define NAME_BYTES      256u

static void zero(void *p, size_t n)
{
    uint8_t *b = p;

    while (n--)
        *b++ = 0;
}

static uint16_t le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | p[1] << 8);
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t le64(const uint8_t *p)
{
    return le32(p) | (uint64_t)le32(p + 4) << 32;
}

uint64_t apfs_fletcher64(const uint8_t *p, uint32_t len)
{
    uint64_t s1 = 0, s2 = 0, c1, c2;

    for (uint32_t i = 0; i + 4 <= len; i += 4) {
        s1 = (s1 + le32(p + i)) % 0xFFFFFFFFu;
        s2 = (s2 + s1) % 0xFFFFFFFFu;
    }
    c1 = 0xFFFFFFFFu - (s1 + s2) % 0xFFFFFFFFu;
    c2 = 0xFFFFFFFFu - (s1 + c1) % 0xFFFFFFFFu;
    return c2 << 32 | c1;
}

bool apfs_cksum_ok(const uint8_t *blk)
{
    return le64(blk) == apfs_fletcher64(blk + 8, APFS_BLOCK - 8);
}

const char *apfs_strerror(int err)
{
    switch (err) {
    case APFS_OK: return "ok";
    case APFS_E_IO: return "block read failed";
    case APFS_E_ARG: return "bad arguments";
    case APFS_E_RANGE: return "block outside the container";
    case APFS_E_MAGIC: return "block 0 is not an NXSB";
    case APFS_E_BLOCKSIZE: return "block size is not 4096";
    case APFS_E_DESC_TREE: return "checkpoint descriptor area is a tree, not handled";
    case APFS_E_DESC_RANGE: return "checkpoint descriptor area empty, over 16384 blocks, or outside the container";
    case APFS_E_NO_CSB: return "no NXSB with a valid checksum in the descriptor area";
    case APFS_E_OMAP: return "container omap is not an omap_phys";
    case APFS_E_TREE: return "malformed omap B-tree node";
    case APFS_E_DEPTH: return "omap B-tree too deep";
    case APFS_E_NOTFOUND: return "no omap mapping at or below the checkpoint xid";
    case APFS_E_APSB: return "mapped block is not a volume superblock";
    default: return "unknown error";
    }
}

const char *apfs_role_name(uint16_t role)
{
    switch (role) {
    case 0x0: return "NONE";
    case 0x1: return "SYSTEM";
    case 0x2: return "USER";
    case 0x4: return "RECOVERY";
    case 0x8: return "VM";
    case 0x10: return "PREBOOT";
    case 0x20: return "INSTALLER";
    case 0x40: return "DATA";
    case 0x80: return "BASEBAND";
    case 0xC0: return "UPDATE";
    default: return NULL;
    }
}

bool apfs_vol_sealed(const struct apfs_vol *v)
{
    return v->sealed_bit && v->integrity;
}

const char *apfs_seal_name(const struct apfs_vol *v)
{
    if (v->sealed_bit)
        return v->integrity ? "sealed" : "seal-bit-only";
    return v->integrity ? "integrity-oid-only" : "unsealed";
}

/* One block into s->blk, bounded by the container and the read limit. */
static int rd(struct apfs_scan *s, const struct apfs_io *io, uint64_t blk)
{
    if (blk >= io->nblocks)
        return APFS_E_RANGE;
    if (s->reads >= APFS_READS_MAX)
        return APFS_E_IO;
    s->reads++;
    s->last_blk = blk;
    s->last_type = 0;
    if (io->read(io->ctx, blk, s->blk))
        return APFS_E_IO;
    s->last_type = le32(s->blk + 0x18);
    return 0;
}

static bool is_type(const uint8_t *b, uint32_t type)
{
    return (le32(b + 0x18) & OT_MASK) == type;
}

/* The omap lookup of K51: the leaf entry with ok_oid == oid and the highest ok_xid <= s->xid. In a non-leaf
 * the entry followed is the greatest key not above (oid, xid). Each level is one node in s->blk; a child
 * must sit exactly one level below its parent, so a pointer cycle ends at the first repeat, and the depth
 * is bounded besides. */
static int omap_lookup(struct apfs_scan *s, const struct apfs_io *io, uint64_t oid, uint64_t *paddr,
                       uint32_t *flags)
{
    uint64_t node = s->omap_tree;
    uint32_t want_level = 0;

    for (uint32_t depth = 0; depth < APFS_DEPTH_MAX; depth++) {
        const uint8_t *b = s->blk;
        uint32_t fl, level, nkeys, ts_off, ts_len, toc, key_base, val_base, vsz;
        uint32_t best_vo = 0;
        uint64_t best_oid = 0, best_xid = 0;
        bool root = depth == 0, leaf, have = false;
        int rc = rd(s, io, node);

        if (rc)
            return rc;
        if (!is_type(b, OT_BTREE) && !is_type(b, OT_BTREE_NODE))
            return APFS_E_TREE;
        if (!apfs_cksum_ok(b))
            s->cksum_bad_nodes++;
        fl = le16(b + 0x20);
        level = le16(b + 0x22);
        nkeys = le32(b + 0x24);
        ts_off = le16(b + 0x28);
        ts_len = le16(b + 0x2A);
        leaf = fl & BTN_LEAF;
        if (root && level >= APFS_DEPTH_MAX)
            return APFS_E_DEPTH;
        if (root != !!(fl & BTN_ROOT) || !(fl & BTN_FIXED) || leaf != (level == 0))
            return APFS_E_TREE;
        if (!root && level != want_level)
            return APFS_E_TREE;
        toc = BTN_HDR + ts_off;
        if (toc + ts_len > APFS_BLOCK || nkeys > ts_len / 4)
            return APFS_E_TREE;
        key_base = toc + ts_len;
        val_base = root ? APFS_BLOCK - BTN_INFO : APFS_BLOCK;
        if (key_base > val_base)
            return APFS_E_TREE;
        vsz = leaf ? 16 : 8;
        for (uint32_t i = 0; i < nkeys; i++) {
            uint32_t k = le16(b + toc + 4 * i), v = le16(b + toc + 4 * i + 2);
            uint64_t koid, kxid;
            bool newer;

            if (k == 0xFFFF || v == 0xFFFF) /* an invalid table entry */
                continue;
            if (key_base + k + 16 > val_base || v < vsz || v > val_base - key_base)
                return APFS_E_TREE;
            koid = le64(b + key_base + k);
            kxid = le64(b + key_base + k + 8);
            if (leaf ? koid != oid : koid > oid)
                continue;
            if (kxid > s->xid && (leaf || koid == oid))
                continue;
            newer = koid > best_oid || (koid == best_oid && kxid > best_xid);
            if (!have || (leaf ? kxid > best_xid : newer)) {
                have = true;
                best_oid = koid;
                best_xid = kxid;
                best_vo = val_base - v;
            }
        }
        if (!have)
            return APFS_E_NOTFOUND;
        if (leaf) {
            *flags = le32(b + best_vo);
            *paddr = le64(b + best_vo + 8);
            return 0;
        }
        node = le64(b + best_vo);
        want_level = level - 1;
    }
    return APFS_E_DEPTH;
}

static void read_volume(struct apfs_scan *s, const struct apfs_io *io, struct apfs_vol *v)
{
    const uint8_t *b = s->blk;
    uint64_t incompat;
    uint32_t n = 0;
    int rc = omap_lookup(s, io, v->oid, &v->paddr, &v->ov_flags);

    if (!rc)
        rc = rd(s, io, v->paddr);
    /* a virtual object: o_oid is the oid the omap was asked for, and it cannot be newer than the checkpoint */
    if (!rc && (le32(b + 0x20) != APSB_MAGIC || !is_type(b, OT_FS) || le64(b + 0x08) != v->oid ||
                le64(b + 0x10) > s->xid))
        rc = APFS_E_APSB;
    if (rc) {
        v->err = rc;
        v->err_blk = s->last_blk;
        v->err_type = s->last_type;
        return;
    }
    v->cksum_ok = apfs_cksum_ok(b);
    incompat = le64(b + 0x38);
    v->sealed_bit = !!(incompat & INCOMPAT_SEALED);
    v->integrity = le64(b + 0x400) != 0;
    v->role = le16(b + 0x3C4);
    for (int i = 0; i < 16; i++)
        v->vg[i] = b[0x3F0 + i];
    for (uint32_t i = 0; i < NAME_BYTES && b[0x2C0 + i] && n + 1 < APFS_NAME_MAX; i++) {
        uint8_t c = b[0x2C0 + i];

        v->name[n++] = c >= 0x20 && c < 0x7F ? (char)c : '?';
    }
    v->name[n] = 0;
}

/* Fills s->xid, csb_blk and the NXSB counters from the descriptor area. */
static int pick_csb(struct apfs_scan *s, const struct apfs_io *io)
{
    bool found = false;

    for (uint32_t i = 0; i < s->desc_blocks; i++) {
        const uint8_t *b = s->blk;
        uint64_t xid;
        int rc = rd(s, io, s->desc_base + i);

        if (rc)
            return rc;
        if (le32(b + 0x20) != NXSB_MAGIC || !is_type(b, OT_NX_SUPERBLOCK))
            continue;
        s->nxsb++;
        if (!apfs_cksum_ok(b)) {
            s->torn++;
            continue;
        }
        if (le32(b + 0x24) != s->block_size)
            continue;
        xid = le64(b + 0x10);
        if (!found || xid > s->xid) {
            found = true;
            s->xid = xid;
            s->csb_blk = s->desc_base + i;
        }
    }
    return found ? 0 : APFS_E_NO_CSB;
}

int apfs_scan(struct apfs_scan *s, const struct apfs_io *io)
{
    const uint8_t *b = s->blk;
    uint32_t w, nfs;
    uint64_t base;
    int rc;

    zero(s, sizeof *s);
    if (!io || !io->read || !io->nblocks || io->nblocks > (1ull << 40))
        return APFS_E_ARG;

    /* block 0 only bootstraps: block size and the descriptor area */
    rc = rd(s, io, 0);
    if (rc)
        return rc;
    if (le32(b + 0x20) != NXSB_MAGIC || !is_type(b, OT_NX_SUPERBLOCK))
        return APFS_E_MAGIC;
    s->b0_cksum_ok = apfs_cksum_ok(b);
    s->block_size = le32(b + 0x24);
    if (s->block_size != APFS_BLOCK)
        return APFS_E_BLOCKSIZE;
    w = le32(b + 0x68);
    base = le64(b + 0x70);
    if (w & XP_DESC_TREE)
        return APFS_E_DESC_TREE;
    if (!w || w > APFS_DESC_MAX || !base || base >= io->nblocks || w > io->nblocks - base)
        return APFS_E_DESC_RANGE;
    s->desc_blocks = w;
    s->desc_base = base;

    rc = pick_csb(s, io);
    if (rc)
        return rc;

    /* the chosen checkpoint superblock again, now for its fields */
    rc = rd(s, io, s->csb_blk);
    if (rc)
        return rc;
    if (le32(b + 0x20) != NXSB_MAGIC || !is_type(b, OT_NX_SUPERBLOCK) || !apfs_cksum_ok(b) ||
        le64(b + 0x10) != s->xid)
        return APFS_E_NO_CSB;
    s->omap_oid = le64(b + 0xA0);
    s->max_fs = le32(b + 0xB4);
    nfs = s->max_fs < APFS_FS_MAX ? s->max_fs : APFS_FS_MAX;
    for (uint32_t i = 0; i < nfs; i++)
        s->fs_oid[i] = le64(b + 0xB8 + 8 * i);

    rc = rd(s, io, s->omap_oid);
    if (rc)
        return rc;
    if (!is_type(b, OT_OMAP) || (le32(b + 0x28) & OT_MASK) != OT_BTREE || !le64(b + 0x30))
        return APFS_E_OMAP;
    s->omap_cksum_ok = apfs_cksum_ok(b);
    s->omap_tree = le64(b + 0x30);

    for (uint32_t i = 0; i < nfs; i++) {
        struct apfs_vol *v;

        if (!s->fs_oid[i])
            continue;
        if (s->nvols == APFS_VOL_MAX) {
            s->more++;
            continue;
        }
        v = &s->vol[s->nvols++];
        v->slot = i;
        v->oid = s->fs_oid[i];
        read_volume(s, io, v);
        if (v->err)
            s->err_vols++;
        else if (!v->cksum_ok)
            s->bad_vols++;
    }
    return 0;
}

static bool vg_zero(const uint8_t vg[16])
{
    for (int i = 0; i < 16; i++) {
        if (vg[i])
            return false;
    }
    return true;
}

static bool vg_same(const uint8_t *a, const uint8_t *b)
{
    for (int i = 0; i < 16; i++) {
        if (a[i] != b[i])
            return false;
    }
    return true;
}

void apfs_groups_build(const struct apfs_scan *s, const uint8_t openboot_vg[16], struct apfs_groups *out)
{
    zero(out, sizeof *out);
    out->openboot = -1;
    out->ob_known = openboot_vg != NULL;
    for (uint32_t i = 0; i < s->nvols; i++) {
        const struct apfs_vol *v = &s->vol[i];
        struct apfs_group *g = NULL;

        if (v->err || vg_zero(v->vg)) {
            out->ungrouped++;
            continue;
        }
        for (uint32_t j = 0; j < out->n && !g; j++) {
            if (vg_same(out->g[j].vg, v->vg))
                g = &out->g[j];
        }
        if (!g) {
            g = &out->g[out->n++]; /* at most nvols <= APFS_VOL_MAX groups */
            for (int k = 0; k < 16; k++)
                g->vg[k] = v->vg[k];
            g->system = g->data = -1;
        }
        g->nvols++;
        if (v->role == APFS_ROLE_SYSTEM) {
            if (g->system < 0)
                g->system = (int)i;
            if (apfs_vol_sealed(v))
                g->sealed = true;
        } else if (v->role == APFS_ROLE_DATA && g->data < 0) {
            g->data = (int)i;
        }
    }
    for (uint32_t j = 0; j < out->n; j++) {
        struct apfs_group *g = &out->g[j];

        g->openboot = openboot_vg && vg_same(g->vg, openboot_vg);
        if (g->openboot)
            out->openboot = (int)j;
        g->macos = openboot_vg && !g->openboot && g->system >= 0 && g->data >= 0 && g->sealed;
        if (g->macos)
            out->n_macos++;
    }
}

bool apfs_scan_cksum_ok(const struct apfs_scan *s)
{
    return s->b0_cksum_ok && s->omap_cksum_ok && !s->cksum_bad_nodes && !s->bad_vols;
}

bool apfs_scan_complete(const struct apfs_scan *s)
{
    return !s->more && !s->err_vols && apfs_scan_cksum_ok(s);
}

void apfs_tally_init(struct apfs_tally *t)
{
    zero(t, sizeof *t);
}

void apfs_tally_unread(struct apfs_tally *t)
{
    t->incomplete = true;
}

bool apfs_tally_scan_failed(struct apfs_tally *t, int rc)
{
    if (rc == APFS_E_MAGIC) {
        t->nskipped++;
        return true;
    }
    t->incomplete = true;
    return false;
}

void apfs_tally_partition(struct apfs_tally *t, unsigned idx, const struct apfs_scan *s, const struct apfs_groups *g)
{
    if (!apfs_scan_complete(s))
        t->incomplete = true;
    for (uint32_t j = 0; j < g->n; j++) {
        const struct apfs_group *gr = &g->g[j];
        const struct apfs_vol *nv = gr->system >= 0 ? &s->vol[gr->system] : gr->data >= 0 ? &s->vol[gr->data] : NULL;
        struct apfs_rec *r;

        if (gr->macos)
            t->nmac++;
        if (gr->openboot)
            t->ob_found = true;
        if (t->nrec == APFS_REC_MAX) { /* a candidate nobody could name */
            t->incomplete = true;
            continue;
        }
        r = &t->rec[t->nrec++];
        for (int i = 0; i < 16; i++)
            r->vg[i] = gr->vg[i];
        r->part = (uint8_t)idx;
        r->kind = gr->openboot ? APFS_REC_OPENBOOT : gr->macos ? APFS_REC_MACOS : APFS_REC_OTHER;
        r->mac = gr->macos ? (uint8_t)(t->nmac - 1) : 0;
        r->name[0] = 0;
        for (uint32_t i = 0; nv && i + 1 < APFS_NAME_MAX && nv->name[i]; i++) {
            r->name[i] = nv->name[i];
            r->name[i + 1] = 0;
        }
    }
}

unsigned apfs_verdict(const struct apfs_tally *t, bool ob_known, bool has_bv, bool bv_agrees)
{
    unsigned stop = 0;

    if (!t->nmac)
        stop |= APFS_STOP_NONE;
    if (t->nmac > 1)
        stop |= APFS_STOP_AMBIGUOUS;
    if (t->incomplete)
        stop |= APFS_STOP_UNREAD;
    if (!ob_known)
        stop |= APFS_STOP_OB_UNKNOWN;
    else if (!t->ob_found)
        stop |= APFS_STOP_OB_MISSING;
    if (ob_known && has_bv && !bv_agrees)
        stop |= APFS_STOP_BV_DIFFERS;
    return stop;
}

const char *apfs_stop_name(unsigned bit)
{
    switch (bit) {
    case APFS_STOP_NONE:
        return "none found";
    case APFS_STOP_AMBIGUOUS:
        return "ambiguous";
    case APFS_STOP_UNREAD:
        return "a partition or volume was not read in full or failed its checksum";
    case APFS_STOP_OB_UNKNOWN:
        return "no apfs-preboot-uuid, OpenBoot's group cannot be told apart";
    case APFS_STOP_OB_MISSING:
        return "OpenBoot's group is not on the disk (reader cross-check failed)";
    case APFS_STOP_BV_DIFFERS:
        return "boot-volume VG differs from apfs-preboot-uuid";
    default:
        return NULL;
    }
}
