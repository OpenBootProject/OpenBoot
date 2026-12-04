/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * Read-only APFS container walker, pure C over a block-read callback (no hardware, no libc). It follows
 * observation answer K51 (docs/boot-macos.md) from block 0 to the volume superblocks:
 *   block 0 (NXSB: block size, checkpoint descriptor area)
 *   -> the descriptor area (contiguous case): the NXSB with a valid Fletcher-64 and the highest o_xid
 *   -> nx_omap_oid -> omap_phys -> the omap B-tree root
 *   -> each nonzero nx_fs_oid[] through the omap (the leaf entry with ok_oid == oid and the highest
 *      ok_xid <= the checkpoint xid) -> the volume superblock (APSB): role, name, seal, volume group id.
 * Every value on the disk is untrusted: block numbers are bounded by the container size, offsets inside a
 * node by the block, the tree depth by APFS_DEPTH_MAX, the loops by constants. The Fletcher-64 of the NXSB
 * is mandatory (a torn checkpoint is skipped); on the other objects a bad checksum is counted and reported.
 * Nothing here writes: the only I/O is the read callback.
 */

#ifndef APFS_READ_H
#define APFS_READ_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define APFS_BLOCK      4096u  /* the only block size handled; anything else is refused */
#define APFS_DEPTH_MAX  8u     /* omap B-tree levels followed */
#define APFS_DESC_MAX   16384u /* checkpoint descriptor blocks scanned */
#define APFS_FS_MAX     100u   /* nx_fs_oid[] entries */
#define APFS_VOL_MAX    16u    /* volumes kept; the rest are counted in .more */
#define APFS_NAME_MAX   33u    /* volume name kept: 32 printable characters and the NUL */
#define APFS_READS_MAX  20000u /* block reads of one scan; a safety net over the loop bounds */

/* Role values of apfs_role (K51). */
#define APFS_ROLE_SYSTEM 0x1
#define APFS_ROLE_DATA   0x40

enum {
    APFS_OK = 0,
    APFS_E_IO = -1,        /* the read callback failed, or the read limit was reached */
    APFS_E_ARG = -2,       /* no callback, or a container size of 0 or absurd */
    APFS_E_RANGE = -3,     /* a block number at or above the container size */
    APFS_E_MAGIC = -4,     /* block 0 is not an NXSB */
    APFS_E_BLOCKSIZE = -5, /* nx_block_size is not 4096 */
    APFS_E_DESC_TREE = -6, /* the checkpoint descriptor area is a tree (not handled) */
    APFS_E_DESC_RANGE = -7,
    APFS_E_NO_CSB = -8,    /* no NXSB with a valid checksum in the descriptor area */
    APFS_E_OMAP = -9,      /* omap_phys is not one */
    APFS_E_TREE = -10,     /* a B-tree node is malformed */
    APFS_E_DEPTH = -11,    /* the tree is deeper than APFS_DEPTH_MAX */
    APFS_E_NOTFOUND = -12, /* the oid has no mapping at or below the checkpoint xid */
    APFS_E_APSB = -13,     /* the mapped block is not a volume superblock */
};

struct apfs_io {
    /* Reads block `block` of the container (APFS_BLOCK bytes) into buf. 0 on success. */
    int (*read)(void *ctx, uint64_t block, void *buf);
    void *ctx;
    uint64_t nblocks; /* container size in blocks; no read at or above it is issued */
};

struct apfs_vol {
    uint32_t slot;        /* index in nx_fs_oid[] */
    uint64_t oid;         /* the virtual oid there */
    int err;              /* 0, or the APFS_E_* that stopped this volume */
    uint64_t err_blk;     /* the last block read for it */
    uint32_t err_type;    /* its o_type */
    uint64_t paddr;       /* where the omap put the APSB */
    uint32_t ov_flags;    /* omap_val flags of that mapping, reported as read */
    uint16_t role;
    bool sealed_bit;      /* apfs_incompatible_features & 0x20 */
    bool integrity;       /* apfs_integrity_meta_oid != 0 */
    bool cksum_ok;        /* the APSB Fletcher-64 */
    uint8_t vg[16];       /* apfs_volume_group_id, as on the disk */
    char name[APFS_NAME_MAX]; /* printable ASCII only, cut at 32 */
};

struct apfs_scan {
    uint8_t blk[APFS_BLOCK]; /* the one work block */
    uint64_t fs_oid[APFS_FS_MAX];
    uint64_t omap_tree;      /* the omap B-tree root block */
    /* what the scan found; valid as far as it got */
    uint32_t block_size;
    bool b0_cksum_ok;        /* block 0, informational */
    uint64_t desc_base;
    uint32_t desc_blocks;
    uint32_t nxsb, torn;     /* NXSB blocks seen in the descriptor area, those with a bad checksum */
    uint64_t csb_blk, xid, omap_oid;
    uint32_t max_fs;         /* nx_max_file_systems as read (the scan uses at most APFS_FS_MAX) */
    bool omap_cksum_ok;
    uint32_t cksum_bad_nodes; /* B-tree nodes read with a bad checksum */
    uint32_t nvols;          /* entries in vol[] */
    uint32_t more;           /* nonzero nx_fs_oid[] entries past APFS_VOL_MAX */
    uint32_t err_vols;       /* vol[] entries with err != 0 */
    uint32_t bad_vols;       /* vol[] entries read without error whose APSB failed its Fletcher-64 */
    uint32_t reads;
    uint64_t last_blk;       /* the last block read and its o_type, for a failure report */
    uint32_t last_type;
    struct apfs_vol vol[APFS_VOL_MAX];
};

/* 0, or a negative APFS_E_*; the fields above are filled as far as the scan got. A volume that cannot be
 * resolved or read does not fail the scan: its vol[].err says why. */
int apfs_scan(struct apfs_scan *s, const struct apfs_io *io);

const char *apfs_strerror(int err);
/* The role name (K51: NONE SYSTEM USER RECOVERY VM PREBOOT INSTALLER DATA BASEBAND UPDATE), NULL if unknown. */
const char *apfs_role_name(uint16_t role);
/* "sealed" (bit and integrity oid), "unsealed", "seal-bit-only" or "integrity-oid-only". */
const char *apfs_seal_name(const struct apfs_vol *v);
bool apfs_vol_sealed(const struct apfs_vol *v);
/* Every checksum met on the way held: block 0, the omap, the B-tree nodes read, the volume superblocks. */
bool apfs_scan_cksum_ok(const struct apfs_scan *s);
/* The scan saw every volume and verified it: no volume past APFS_VOL_MAX (.more), no volume with an err, and
 * apfs_scan_cksum_ok. Anything less cannot support a statement about which groups the container holds. */
bool apfs_scan_complete(const struct apfs_scan *s);

/* Fletcher-64 of len bytes (a multiple of 4), the check value apfs_cksum_ok compares with o_cksum. */
uint64_t apfs_fletcher64(const uint8_t *p, uint32_t len);
/* o_cksum of an APFS_BLOCK byte object against the Fletcher-64 of bytes [8, APFS_BLOCK). */
bool apfs_cksum_ok(const uint8_t *blk);

/* ---- volume groups ---- */

struct apfs_group {
    uint8_t vg[16];
    uint32_t nvols;
    int system, data; /* index in vol[] of the first SYSTEM and DATA volume, -1 if none */
    bool sealed;      /* a SYSTEM volume of the group is sealed */
    bool openboot;    /* vg is OpenBoot's */
    bool macos;       /* SYSTEM + DATA, the System volume sealed, not OpenBoot's */
};

struct apfs_groups {
    struct apfs_group g[APFS_VOL_MAX];
    uint32_t n, n_macos;
    uint32_t ungrouped; /* volumes with a zero group id or that could not be read */
    bool ob_known;      /* an OpenBoot vg was given */
    int openboot;       /* index of OpenBoot's group, -1 if the disk has none */
};

/* Groups the volumes of s by volume_group_id. openboot_vg is OpenBoot's group id (/chosen
 * apfs-preboot-uuid) or NULL when it is not known. */
void apfs_groups_build(const struct apfs_scan *s, const uint8_t openboot_vg[16], struct apfs_groups *out);

/* ---- the bootvol verdict ---- */

#define APFS_REC_MAX 128u /* groups recorded over all partitions: 8 partitions of bootmac.c times APFS_VOL_MAX */

enum { APFS_REC_OTHER, APFS_REC_OPENBOOT, APFS_REC_MACOS };

struct apfs_rec {
    uint8_t vg[16];
    uint8_t part; /* the caller's partition index */
    uint8_t kind; /* APFS_REC_* */
    uint8_t mac;  /* APFS_REC_MACOS: its number among the candidates */
    char name[APFS_NAME_MAX]; /* of the System volume, else of the Data volume */
};

/* The groups of every partition scanned, and whether the reading was complete. */
struct apfs_tally {
    struct apfs_rec rec[APFS_REC_MAX];
    uint32_t nrec;
    uint32_t nmac;     /* macOS candidates counted, also those past APFS_REC_MAX */
    bool ob_found;     /* a group with OpenBoot's vg was met */
    bool incomplete;   /* a partition, a volume or a record was not read in full or verified */
    uint32_t nskipped; /* APFS-typed partitions whose block 0 is not an NXSB: not containers, left out of the count */
};

void apfs_tally_init(struct apfs_tally *t);
/* A partition that could not be scanned, or APFS partitions that were not listed. */
void apfs_tally_unread(struct apfs_tally *t);
/* A partition whose apfs_scan failed with rc. APFS_E_MAGIC (block 0 is not an NXSB: an APFS-typed partition that is not a
 * container, e.g. a half-created stub) is skipped and counted, true; any other failure is apfs_tally_unread, false. */
bool apfs_tally_scan_failed(struct apfs_tally *t, int rc);
/* Adds the groups of one scanned partition. Marks the tally incomplete unless apfs_scan_complete(s), and when a
 * group has no room left in rec[]. */
void apfs_tally_partition(struct apfs_tally *t, unsigned idx, const struct apfs_scan *s, const struct apfs_groups *g);

/* Why "exactly one macOS candidate" cannot be said. 0 means it can. */
enum {
    APFS_STOP_NONE = 1,      /* no candidate */
    APFS_STOP_AMBIGUOUS = 2, /* more than one */
    APFS_STOP_UNREAD = 4,    /* something was not read in full or failed its checksum */
    APFS_STOP_OB_UNKNOWN = 8, /* no usable apfs-preboot-uuid: OpenBoot's group cannot be told apart */
    APFS_STOP_OB_MISSING = 16, /* OpenBoot's group is not on the disk: the reader failed its cross-check (K51 3) */
    APFS_STOP_BV_DIFFERS = 32, /* boot-volume names another volume group than apfs-preboot-uuid */
};

/* ob_known: apfs-preboot-uuid parsed. has_bv: boot-volume is set. bv_agrees: its VG equals apfs-preboot-uuid
 * (only looked at when ob_known and has_bv). */
unsigned apfs_verdict(const struct apfs_tally *t, bool ob_known, bool has_bv, bool bv_agrees);
/* The text of one APFS_STOP_* bit, NULL for anything else. */
const char *apfs_stop_name(unsigned bit);

#endif
