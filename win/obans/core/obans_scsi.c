/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obans SCSI (design 6.2): the commands the driver answers itself, and READ/WRITE/SYNCHRONIZE CACHE translated to NVMe over the guest IO queue.
 * WRITE never reaches an NVMe command in a default build: it is answered 07/27/00 (write protected) before any doorbell. */
#include "obans.h"

enum { SK_ILLEGAL = 5, SK_PROTECT = 7 };

#ifdef OBANS_NATIVE
#define OBANS_GUARD(a, lba, blocks) obans_guard_write2(&(a)->inf, (a)->ninf.win2_first, (a)->ninf.win2_last, lba, blocks)
#else
#define OBANS_GUARD(a, lba, blocks) obans_guard_write(&(a)->inf, lba, blocks)
#endif

static bool write_enabled(const struct obans *a)
{
#if OBANS_WRITE_BUILD
    return (a->inf.flags & VANS_INFO_WRITE_ENABLED) != 0;
#else
    (void)a;
    return false;
#endif
}

static enum obans_rc check(struct obans_req *r, u8 *st, u8 key, u8 asc, u8 ascq)
{
    obans_sense(r->sense, r->sense_cap, key, asc, ascq);
    *st = OBANS_SC_CHECK;
    r->bytes = 0;
    return OBANS_DONE;
}

static u32 be16(const u8 *p) { return (u32)(p[0] << 8 | p[1]); }
static u32 be32(const u8 *p) { return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3]; }
static u64 be64(const u8 *p) { return (u64)be32(p) << 32 | be32(p + 4); }
static void wbe16(u8 *p, u32 v) { p[0] = (u8)(v >> 8), p[1] = (u8)v; }
static void wbe32(u8 *p, u32 v) { wbe16(p, v >> 16), wbe16(p + 2, v & 0xFFFF); }
static void wbe64(u8 *p, u64 v) { wbe32(p, (u32)(v >> 32)), wbe32(p + 4, (u32)v); }

/* a driver-answered command: min(n, the allocation length, the buffer) bytes of data */
static enum obans_rc answer(struct obans_req *r, u8 *st, const u8 *data, u32 n, u32 alloc)
{
    if (n > alloc)
        n = alloc;
    if (n > r->bytes)
        n = r->bytes;
    if (n && !r->buf_va)
        return OBANS_ERR;
    if (n)
        memcpy(r->buf_va, data, n);
    r->bytes = n;
    *st = OBANS_SC_GOOD;
    return OBANS_DONE;
}

static void put_ascii(u8 *dst, u32 n, const char *s)
{
    memset(dst, ' ', n);
    for (u32 i = 0; i < n && s[i]; i++)
        dst[i] = (u8)s[i];
}

static bool all_zero(const u8 *p, u32 n)
{
    for (u32 i = 0; i < n; i++)
        if (p[i])
            return false;
    return true;
}

static u32 hex(u8 *dst, const u8 *src, u32 n) /* n bytes as 2n ASCII hex digits */
{
    for (u32 i = 0; i < n; i++) {
        dst[2 * i] = (u8)"0123456789ABCDEF"[src[i] >> 4];
        dst[2 * i + 1] = (u8)"0123456789ABCDEF"[src[i] & 15];
    }
    return 2 * n;
}

static u32 serial(const struct obans *a, u8 *dst) /* NGUID, else EUI-64, else the mediator's own serial */
{
    if (!all_zero(a->inf.nguid, 16))
        return hex(dst, a->inf.nguid, 16);
    if (!all_zero(a->inf.eui64, 8))
        return hex(dst, a->inf.eui64, 8);
    memcpy(dst, "OBVANS0001", 10);
    return 10;
}

static enum obans_rc inquiry(struct obans *a, struct obans_req *r, u8 *st)
{
    const u8 *c = r->cdb;
    u32 alloc = be16(c + 3), n = 0;
    u8 b[128];
    memset(b, 0, sizeof(b));
    if (!(c[1] & 1)) {
        if (c[2])
            return check(r, st, SK_ILLEGAL, 0x24, 0);
        b[2] = 0x06; /* SPC-4 */
        b[3] = 0x02; /* response data format */
        b[4] = 31;
        b[7] = 0x02; /* CmdQue: without it disk.sys sends untagged requests and only one is ever outstanding (SRB_FLAGS_QUEUE_ACTION_ENABLE needs it) */
        put_ascii(b + 8, 8, "OpenBoot");
        put_ascii(b + 16, 16, "vANS NVMe disk");
        put_ascii(b + 32, 4, "0001");
        return answer(r, st, b, 36, alloc);
    }
    b[1] = c[2];
    switch (c[2]) {
    case 0x00: /* supported pages */
        b[4] = 0x00, b[5] = 0x80, b[6] = 0x83, b[7] = 0xB0, b[8] = 0xB1;
        n = 5;
        break;
    case 0x80: /* unit serial number */
        n = serial(a, b + 4);
        break;
    case 0x83: { /* device identification: T10 vendor id (always), NGUID and EUI-64 when the namespace has them */
        u8 *p = b + 4, sn[32];
        u32 sl = serial(a, sn);
        p[0] = 0x02, p[1] = 0x01, p[3] = (u8)(8 + 16 + sl); /* ASCII, T10 vendor id based; vendor, product, serial */
        put_ascii(p + 4, 8, "OpenBoot");
        put_ascii(p + 12, 16, "vANS NVMe disk");
        memcpy(p + 28, sn, sl);
        p += 4 + p[3];
        if (!all_zero(a->inf.nguid, 16)) {
            p[0] = 0x01, p[1] = 0x02, p[3] = 16; /* binary, EUI-64 based */
            memcpy(p + 4, a->inf.nguid, 16);
            p += 20;
        }
        if (!all_zero(a->inf.eui64, 8)) {
            p[0] = 0x01, p[1] = 0x02, p[3] = 8;
            memcpy(p + 4, a->inf.eui64, 8);
            p += 12;
        }
        n = (u32)(p - (b + 4));
        break;
    }
    case 0xB0: /* block limits: the mediator's MDTS, no UNMAP, no WRITE SAME */
        n = 0x3C;
        wbe32(b + 8, a->inf.mdts_bytes / a->inf.lba_bytes);  /* maximum transfer length */
        wbe32(b + 12, a->inf.mdts_bytes / a->inf.lba_bytes); /* optimal transfer length */
        break;
    case 0xB1: /* block device characteristics: non-rotational */
        n = 0x3C;
        wbe16(b + 4, 1);
        break;
    default:
        return check(r, st, SK_ILLEGAL, 0x24, 0);
    }
    wbe16(b + 2, n);
    return answer(r, st, b, 4 + n, alloc);
}

static enum obans_rc read_capacity(struct obans *a, struct obans_req *r, u8 *st, bool sixteen)
{
    u8 b[32];
    u64 last = a->inf.nsze - 1;
    memset(b, 0, sizeof(b));
    if (sixteen) {
        wbe64(b, last);
        wbe32(b + 8, a->inf.lba_bytes);
        return answer(r, st, b, 32, be32(r->cdb + 10));
    }
    wbe32(b, last > 0xFFFFFFFFull ? 0xFFFFFFFFu : (u32)last);
    wbe32(b + 4, a->inf.lba_bytes);
    return answer(r, st, b, 8, 8);
}

static enum obans_rc mode_sense(struct obans *a, struct obans_req *r, u8 *st, bool ten)
{
    const u8 *c = r->cdb;
    u8 b[32], *p = b + (ten ? 8 : 4);
    u32 page = c[2] & 0x3F, alloc = ten ? be16(c + 7) : c[4], n;
    memset(b, 0, sizeof(b));
    if (page != 0x3F && page != 0x08 && page != 0x00)
        return check(r, st, SK_ILLEGAL, 0x24, 0);
    if (page != 0x00) { /* caching page: read cache on, write cache (WCE) on only when writes are enabled */
        p[0] = 0x08, p[1] = 0x12;
        if (write_enabled(a))
            p[2] = 0x04;
        p += 20;
    }
    n = (u32)(p - b);
    if (write_enabled(a) == false)
        b[ten ? 3 : 2] = 0x80; /* device-specific parameter: WP */
    if (ten)
        wbe16(b, n - 2);
    else
        b[0] = (u8)(n - 1);
    return answer(r, st, b, n, alloc);
}

static enum obans_rc report_luns(struct obans_req *r, u8 *st)
{
    u8 b[16] = {0};
    wbe32(b, 8); /* one LUN, number 0 */
    return answer(r, st, b, 16, be32(r->cdb + 6));
}

/* READ and WRITE (10 and 16); a WRITE is refused before anything is built or rung */
static enum obans_rc rw(struct obans *a, struct obans_req *r, u32 *tag, u8 *st, bool wr, u64 lba, u32 blocks, bool kick)
{
    u64 bytes64 = (u64)blocks * a->inf.lba_bytes;
    u32 bytes, t;
    int got;
    bool bounce, direct;
    u64 prp1, prp2;
    if (wr) {
        if (!write_enabled(a))
            return check(r, st, SK_PROTECT, 0x27, 0);
    }
    if (blocks == 0) {
        r->bytes = 0;
        *st = OBANS_SC_GOOD;
        return OBANS_DONE;
    }
    if (wr && !OBANS_GUARD(a, lba, blocks) && !obans_gpt_forward(&a->inf, lba, blocks)) {
        OBANS_INC32(&a->n_oow);
        return check(r, st, SK_PROTECT, 0x27, 0);
    }
    if (lba >= a->inf.nsze || blocks > a->inf.nsze - lba)
        return check(r, st, SK_ILLEGAL, 0x21, 0);
    if (bytes64 > a->inf.mdts_bytes)
        return check(r, st, SK_ILLEGAL, 0x24, 0);
    bytes = (u32)bytes64;
    if (!r->sg || r->bytes != bytes || r->data_in == wr)
        return OBANS_ERR;
    direct = obans_prp_direct_ok(r->sg, r->n_sg, bytes);
    bounce = !direct;
    if (bounce) {
        if (!r->buf_va)
            return OBANS_ERR;
        if (!kick)
            return OBANS_LOCKED; /* the one bounce buffer is shared state: this request goes through obans_scsi */
        if (a->bounce_tag >= 0 || a->bounce_quar)
            return OBANS_BUSY; /* one bounce buffer: the next bounced request waits for it (or for the quarantine after a reset) */
    }
    /* above OBANS_WRITE_SPLIT_TAGS tags a WRITE takes only the lower half of the tag space, so at most half of the commands in flight are WRITEs (macOS caps them
     * at half; no counter, no lock: the split is in the allocation). Reads take the lowest free tag, so under a deep read load a WRITE can be answered BUSY. */
    got = obans_tag_get_below(a, wr && a->tags > OBANS_WRITE_SPLIT_TAGS ? a->tags / 2u : a->tags);
    if (got < 0)
        return OBANS_BUSY;
    t = (u32)got;
    if (bounce) {
        struct obans_sg one = {a->mem.bounce.pa, bytes};
        a->bounce_tag = (int)t;
        obans_stat_bounce(a);
#if OBANS_WRITE_BUILD
        if (wr)
            memcpy(a->mem.bounce.va, r->buf_va, bytes);
#endif
        obans_prp_fill(&one, 1, bytes, a->mem.prp[t].pa, a->mem.prp[t].va, &prp1, &prp2);
    } else {
        obans_prp_fill(r->sg, r->n_sg, bytes, a->mem.prp[t].pa, a->mem.prp[t].va, &prp1, &prp2);
    }
    a->t[t].state = kick ? OBANS_T_SUBMITTED : OBANS_T_PREPARED;
    a->t[t].bounced = bounce;
    a->t[t].data_in = !wr;
    a->t[t].wr = wr;
    a->t[t].bytes = bytes;
    a->t[t].buf_va = r->buf_va;
#if OBANS_WRITE_BUILD
    if (wr)
        obans_io_write(a, t, lba, blocks, prp1, prp2);
    else
#endif
        obans_io_read(a, t, lba, blocks, prp1, prp2);
    if (kick)
        obans_io_kick(a, t);
    *tag = t;
    return OBANS_SUBMITTED;
}

static enum obans_rc sync_cache(struct obans *a, struct obans_req *r, u32 *tag, u8 *st, bool kick)
{
#if OBANS_WRITE_BUILD
    if (write_enabled(a)) {
        int t = obans_tag_get(a);
        if (t < 0)
            return OBANS_BUSY;
        a->t[t].state = kick ? OBANS_T_SUBMITTED : OBANS_T_PREPARED;
        a->t[t].bounced = 0;
        a->t[t].data_in = 0;
        a->t[t].wr = 0;
        a->t[t].bytes = 0;
        obans_io_flush(a, (u32)t);
        if (kick)
            obans_io_kick(a, (u32)t);
        *tag = (u32)t;
        return OBANS_SUBMITTED;
    }
#endif
    (void)a, (void)tag, (void)kick;
    r->bytes = 0;
    *st = OBANS_SC_GOOD; /* write disabled: nothing is dirty, no command */
    return OBANS_DONE;
}

static enum obans_rc scsi(struct obans *a, struct obans_req *r, u32 *tag, u8 *scsi_status, bool kick)
{
    const u8 *c = r->cdb;
    static const u8 need[8] = {6, 10, 10, 0, 16, 12, 0, 0}; /* CDB length by group (opcode >> 5): 6, 10, 10, reserved, 16, 12, vendor */
    u32 grp;
    if (!a->up || !c || !r->cdb_len)
        return OBANS_ERR;
    grp = c[0] >> 5;
    if (need[grp] && r->cdb_len < need[grp])
        return OBANS_ERR;
    switch (c[0]) {
    case 0x00: /* TEST UNIT READY */
    case 0x1B: /* START STOP UNIT: no-op */
        r->bytes = 0;
        *scsi_status = OBANS_SC_GOOD;
        return OBANS_DONE;
    case 0x12: return inquiry(a, r, scsi_status);
    case 0x1A: return mode_sense(a, r, scsi_status, false);
    case 0x5A: return mode_sense(a, r, scsi_status, true);
    case 0x25: return read_capacity(a, r, scsi_status, false);
    case 0x9E:
        if ((c[1] & 0x1F) == 0x10)
            return read_capacity(a, r, scsi_status, true);
        return check(r, scsi_status, SK_ILLEGAL, 0x20, 0);
    case 0xA0: return report_luns(r, scsi_status);
    case 0x28: return rw(a, r, tag, scsi_status, false, be32(c + 2), be16(c + 7), kick);
    case 0x2A: return rw(a, r, tag, scsi_status, true, be32(c + 2), be16(c + 7), kick);
    case 0x88: return rw(a, r, tag, scsi_status, false, be64(c + 2), be32(c + 10), kick);
    case 0x8A: return rw(a, r, tag, scsi_status, true, be64(c + 2), be32(c + 10), kick);
    case 0x35:
    case 0x91: return sync_cache(a, r, tag, scsi_status, kick);
    default: /* includes UNMAP, WRITE SAME 10/16 and ATA PASS-THROUGH 12/16 */
        return check(r, scsi_status, SK_ILLEGAL, 0x20, 0);
    }
}

enum obans_rc obans_scsi(struct obans *a, struct obans_req *r, u32 *tag, u8 *scsi_status)
{
    return scsi(a, r, tag, scsi_status, true);
}

#ifdef OBANS_NATIVE
enum obans_rc obans_scsi_prepare(struct obans *a, struct obans_req *r, u32 *tag, u8 *scsi_status)
{
    return scsi(a, r, tag, scsi_status, false);
}

void obans_kick(struct obans *a, u32 tag)
{
    if (tag >= a->tags || a->t[tag].state != OBANS_T_PREPARED)
        return;
    a->t[tag].state = OBANS_T_SUBMITTED;
    obans_io_kick(a, tag);
}
#endif
