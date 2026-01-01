// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* vmsc.c: the read-only Bulk-Only mass-storage model. Descriptors, class requests, the CBW/data/CSW phases, the SCSI commands over two
 * RAM LUNs, refused writes and the stall rules. Every transfer goes through the public entry points as the xHCI glue will call them. */
#include "dbg_test.h"
#include "vmsc.h"
#include <string.h>

#define L0_BLOCKS 4096 /* 2 MiB */
#define L1_BLOCKS 64   /* 32 KiB */

static u8 img0[L0_BLOCKS * 512], img1[L1_BLOCKS * 512];

struct fx {
    struct vmsc m;
    u32 tag;
};

static void fill(void)
{
    u32 i;

    for (i = 0; i < sizeof(img0); i++)
        img0[i] = (u8)(i * 31 + (i >> 8));
    for (i = 0; i < sizeof(img1); i++)
        img1[i] = (u8)(i * 17 + 5 + (i >> 9));
}

static void setup(struct fx *f, u32 n)
{
    struct vmsc_lun l[2] = {{img0, sizeof(img0), 512, "Windows media"}, {img1, sizeof(img1), 512, "Drivers"}};

    fill();
    memset(f, 0, sizeof(*f));
    vmsc_init(&f->m, l, n);
}

static void cbw(u8 *b, u32 tag, u32 dtl, u8 flags, u8 lun, const u8 *cdb, u32 n)
{
    memset(b, 0, 31);
    memcpy(b, "USBC", 4);
    memcpy(b + 4, &tag, 4);
    memcpy(b + 8, &dtl, 4);
    b[12] = flags;
    b[13] = lun;
    b[14] = n;
    memcpy(b + 15, cdb, n);
}

static enum vmsc_rc send(struct fx *f, u32 lun, u32 dtl, bool in, const u8 *cdb, u32 n)
{
    u8 b[31];

    cbw(b, ++f->tag, dtl, in ? 0x80 : 0, lun, cdb, n);
    return vmsc_bulk_out(&f->m, b, 31);
}

struct csw {
    u32 tag, residue;
    u8 status;
};

static void csw(struct fx *f, struct csw *c)
{
    u8 b[16];
    const u8 *src;
    u32 len = 0;

    CHECK_EQ(vmsc_bulk_in(&f->m, 512, &src, &len), VMSC_OK);
    CHECK_EQ(len, 13);
    memcpy(b, src, len);
    CHECK_MEM(b, "USBS", 4);
    memcpy(&c->tag, b + 4, 4);
    memcpy(&c->residue, b + 8, 4);
    c->status = b[12];
}

static enum vmsc_rc ctl(struct fx *f, u8 type, u8 req, u16 v, u16 i, u16 l, u8 *d, u32 *len)
{
    struct vmsc_setup s = {type, req, v, i, l};

    return vmsc_control(&f->m, &s, d, len);
}

/* one whole command with data-in of dtl: the data (all of it, pieces of cap) and the CSW */
static u32 cmd_in(struct fx *f, u32 lun, u32 dtl, const u8 *cdb, u32 n, u32 cap, u8 *out, u32 out_cap, struct csw *c)
{
    u32 total = 0, len;
    const u8 *src;

    CHECK_EQ(send(f, lun, dtl, true, cdb, n), VMSC_OK);
    while (f->m.state == 1 || f->m.state == 3) { /* data-in, or the stall that ends short data */
        if (vmsc_bulk_in(&f->m, cap, &src, &len) == VMSC_STALL) {
            u8 d[2];
            u32 l = 0;

            CHECK_EQ(ctl(f, 0x02, 1, 0, 0x81, 0, d, &l), VMSC_OK);
            continue;
        }
        CHECK(total + len <= out_cap);
        memcpy(out + total, src, len);
        total += len;
    }
    csw(f, c);
    CHECK_EQ(c->tag, f->tag);
    return total;
}

static void sense_of(struct fx *f, u32 lun, u8 *key, u8 *asc, u8 *ascq)
{
    static const u8 rs[6] = {0x03, 0, 0, 0, 18, 0};
    u8 d[32];
    struct csw c;

    CHECK_EQ(cmd_in(f, lun, 18, rs, 6, 512, d, sizeof(d), &c), 18);
    CHECK_EQ(c.status, 0);
    CHECK_EQ(d[0], 0x70);
    CHECK_EQ(d[7], 10);
    *key = d[2], *asc = d[12], *ascq = d[13];
}

static void sense_is(struct fx *f, u32 lun, u8 key, u8 asc, u8 ascq)
{
    u8 k, a, q;

    sense_of(f, lun, &k, &a, &q);
    CHECK_EQ(k, key);
    CHECK_EQ(a, asc);
    CHECK_EQ(q, ascq);
}

static u32 get_desc(struct fx *f, u8 type, u8 idx, u16 wlen, u8 *d)
{
    u32 len = 0;

    CHECK_EQ(ctl(f, 0x80, 6, type << 8 | idx, 0, wlen, d, &len), VMSC_OK);
    return len;
}

TEST(vmsc_descriptors_bytes)
{
    static const u8 dev[18] = {0x12, 0x01, 0x00, 0x02, 0x00, 0x00, 0x00, 0x40, 0x09, 0x12, 0x30, 0x0B, 0x00, 0x01, 0x01, 0x02, 0x03, 0x01};
    static const u8 cfg[32] = {0x09, 0x02, 0x20, 0x00, 0x01, 0x01, 0x00, 0x80, 0x32, 0x09, 0x04, 0x00, 0x00, 0x02, 0x08, 0x06, 0x50, 0x00,
                               0x07, 0x05, 0x81, 0x02, 0x00, 0x02, 0x00, 0x07, 0x05, 0x02, 0x02, 0x00, 0x02, 0x00};
    static const u8 qual[10] = {0x0A, 0x06, 0x00, 0x02, 0x00, 0x00, 0x00, 0x40, 0x01, 0x00};
    static const u8 s1[18] = {18, 3, 'O', 0, 'p', 0, 'e', 0, 'n', 0, 'B', 0, 'o', 0, 'o', 0, 't', 0};
    static const u8 s3[20] = {20, 3, 'O', 0, 'B', 0, 'M', 0, 'S', 0, 'C', 0, '0', 0, '0', 0, '0', 0, '1', 0};
    struct fx f;
    u8 d[VMSC_CTL_MAX];
    u32 len = 0;

    setup(&f, 2);
    CHECK_EQ(get_desc(&f, 1, 0, 255, d), 18);
    CHECK_MEM(d, dev, 18);
    CHECK_EQ(get_desc(&f, 1, 0, 8, d), 8); /* cut to wLength */
    CHECK_EQ(get_desc(&f, 2, 0, 255, d), 32);
    CHECK_MEM(d, cfg, 32);
    CHECK_EQ(get_desc(&f, 6, 0, 255, d), 10);
    CHECK_MEM(d, qual, 10);
    CHECK_EQ(get_desc(&f, 3, 0, 255, d), 4);
    CHECK_EQ(d[2], 0x09);
    CHECK_EQ(d[3], 0x04);
    CHECK_EQ(get_desc(&f, 3, 1, 255, d), 18);
    CHECK_MEM(d, s1, 18);
    CHECK_EQ(get_desc(&f, 3, 2, 255, d), 2 + 2 * 13);
    CHECK_EQ(d[0], 28);
    CHECK_EQ(d[2], 'I');
    CHECK_EQ(d[26], 'a');
    CHECK_EQ(get_desc(&f, 3, 3, 255, d), 20);
    CHECK_MEM(d, s3, 20);
    CHECK_EQ(ctl(&f, 0x80, 6, 3 << 8 | 4, 0, 255, d, &len), VMSC_STALL);
    CHECK_EQ(ctl(&f, 0x80, 6, 7 << 8, 0, 255, d, &len), VMSC_STALL); /* other-speed: not offered */
    CHECK_EQ(VMSC_VID, 0x1209);
    CHECK_EQ(VMSC_PID, 0x0B30);
    /* configuration and halt status */
    CHECK_EQ(ctl(&f, 0x00, 9, 1, 0, 0, d, &len), VMSC_OK);
    CHECK_EQ(ctl(&f, 0x80, 8, 0, 0, 1, d, &len), VMSC_OK);
    CHECK_EQ(d[0], 1);
    CHECK_EQ(ctl(&f, 0x00, 9, 2, 0, 0, d, &len), VMSC_STALL);
    CHECK_EQ(ctl(&f, 0x82, 0, 0, 0x81, 2, d, &len), VMSC_OK);
    CHECK_EQ(d[0], 0);
}

TEST(vmsc_get_max_lun)
{
    struct fx f;
    u8 d[VMSC_CTL_MAX];
    u32 len = 0;

    setup(&f, 2);
    CHECK_EQ(ctl(&f, 0xA1, 0xFE, 0, 0, 1, d, &len), VMSC_OK);
    CHECK_EQ(len, 1);
    CHECK_EQ(d[0], 1);
    setup(&f, 1);
    CHECK_EQ(ctl(&f, 0xA1, 0xFE, 0, 0, 1, d, &len), VMSC_OK);
    CHECK_EQ(d[0], 0);
    CHECK_EQ(ctl(&f, 0xA1, 0xFE, 0, 1, 1, d, &len), VMSC_STALL); /* not interface 0 */
}

TEST(vmsc_inquiry_rmb)
{
    static const u8 inq[6] = {0x12, 0, 0, 0, 36, 0};
    static const u8 vpd00[6] = {0x12, 1, 0x00, 0, 255, 0};
    static const u8 vpd80[6] = {0x12, 1, 0x80, 0, 255, 0};
    static const u8 vpd83[6] = {0x12, 1, 0x83, 0, 255, 0};
    struct fx f;
    struct csw c;
    u8 d[64];

    setup(&f, 2);
    CHECK_EQ(cmd_in(&f, 0, 36, inq, 6, 512, d, sizeof(d), &c), 36);
    CHECK_EQ(c.status, 0);
    CHECK_EQ(c.residue, 0);
    CHECK_EQ(d[0], 0x00); /* PDT 0, qualifier 0 */
    CHECK_EQ(d[1], 0x80); /* RMB */
    CHECK_EQ(d[2], 6);
    CHECK_EQ(d[4], 31);
    CHECK_MEM(d + 8, "OpenBoot", 8);
    CHECK_MEM(d + 16, "Windows media   ", 16);
    CHECK_EQ(cmd_in(&f, 1, 36, inq, 6, 512, d, sizeof(d), &c), 36);
    CHECK_MEM(d + 16, "Drivers         ", 16);
    CHECK_EQ(cmd_in(&f, 0, 255, vpd00, 6, 512, d, sizeof(d), &c), 6);
    CHECK_EQ(d[3], 2);
    CHECK_EQ(d[4], 0x00);
    CHECK_EQ(d[5], 0x80);
    CHECK_EQ(cmd_in(&f, 0, 255, vpd80, 6, 512, d, sizeof(d), &c), 13);
    CHECK_EQ(d[1], 0x80);
    CHECK_EQ(d[3], 9);
    CHECK_MEM(d + 4, "OBMSC0001", 9);
    /* an unsupported page is an invalid field in the CDB */
    CHECK_EQ(cmd_in(&f, 0, 255, vpd83, 6, 512, d, sizeof(d), &c), 0);
    CHECK_EQ(c.status, 1);
    sense_is(&f, 0, 5, 0x24, 0);
}

TEST(vmsc_read_capacity_10_16)
{
    static const u8 rc10[10] = {0x25};
    static const u8 rc16[16] = {0x9E, 0x10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 32};
    static const u8 rc16bad[16] = {0x9E, 0x11, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 32};
    static const u8 rfc[12] = {0x23, 0, 0, 0, 0, 0, 0, 0, 12};
    struct fx f;
    struct csw c;
    u8 d[64];

    setup(&f, 2);
    CHECK_EQ(cmd_in(&f, 0, 8, rc10, 10, 512, d, sizeof(d), &c), 8);
    CHECK_EQ(c.status, 0);
    CHECK_EQ(d[0] << 24 | d[1] << 16 | d[2] << 8 | d[3], L0_BLOCKS - 1);
    CHECK_EQ(d[4] << 24 | d[5] << 16 | d[6] << 8 | d[7], 512);
    CHECK_EQ(cmd_in(&f, 0, 32, rc16, 16, 512, d, sizeof(d), &c), 32);
    CHECK_EQ(c.status, 0);
    CHECK_EQ(d[6] << 8 | d[7], L0_BLOCKS - 1);
    CHECK_EQ(d[8] << 24 | d[9] << 16 | d[10] << 8 | d[11], 512);
    CHECK_EQ(d[12] | d[31], 0);
    CHECK_EQ(cmd_in(&f, 0, 32, rc16bad, 16, 512, d, sizeof(d), &c), 0);
    CHECK_EQ(c.status, 1);
    sense_is(&f, 0, 5, 0x24, 0);
    CHECK_EQ(cmd_in(&f, 1, 12, rfc, 12, 512, d, sizeof(d), &c), 12);
    CHECK_EQ(d[3], 8);
    CHECK_EQ(d[4] << 24 | d[5] << 16 | d[6] << 8 | d[7], L1_BLOCKS);
    CHECK_EQ(d[8], 2); /* formatted media */
    CHECK_EQ(d[9] << 16 | d[10] << 8 | d[11], 512);
}

TEST(vmsc_read10_bytes)
{
    static const u8 r10[10] = {0x28, 0, 0, 0, 0, 3, 0, 0, 8, 0};
    static const u8 r16[16] = {0x88, 0, 0, 0, 0, 0, 0, 0, 0, 3, 0, 0, 0, 8, 0, 0};
    struct fx f;
    struct csw c;
    static u8 d[4096];

    setup(&f, 2);
    CHECK_EQ(cmd_in(&f, 0, 4096, r10, 10, 4096, d, sizeof(d), &c), 4096);
    CHECK_MEM(d, img0 + 3 * 512, 4096);
    CHECK_EQ(c.status, 0);
    CHECK_EQ(c.residue, 0);
    CHECK_EQ(f.m.rd[0], 8);
    CHECK_EQ(cmd_in(&f, 0, 4096, r16, 16, 1000, d, sizeof(d), &c), 4096);
    CHECK_MEM(d, img0 + 3 * 512, 4096);
    CHECK_EQ(c.residue, 0);
    CHECK_EQ(f.m.rd[0], 16);
    CHECK_EQ(f.m.rd[1], 0);
}

TEST(vmsc_read_1mib_in_64k_pieces)
{
    static const u8 r10[10] = {0x28, 0, 0, 0, 0, 0, 0, 0x08, 0, 0}; /* 2048 blocks = 1 MiB */
    struct fx f;
    struct csw c;
    const u8 *src;
    u32 len, total = 0, pieces = 0;

    setup(&f, 2);
    CHECK_EQ(send(&f, 0, 1 << 20, true, r10, 10), VMSC_OK);
    while (f.m.state == 1) {
        CHECK_EQ(vmsc_bulk_in(&f.m, 65536, &src, &len), VMSC_OK);
        CHECK_EQ(len, 65536);
        CHECK(src == img0 + total); /* points into the LUN image, no copy */
        total += len;
        pieces++;
    }
    CHECK_EQ(total, 1 << 20);
    CHECK_EQ(pieces, 16);
    csw(&f, &c);
    CHECK_EQ(c.status, 0);
    CHECK_EQ(c.residue, 0);
    CHECK_EQ(f.m.rd[0], 2048);
}

TEST(vmsc_short_alloc_residue)
{
    static const u8 inq[6] = {0x12, 0, 0, 0, 255, 0};
    static const u8 r10[10] = {0x28, 0, 0, 0, 0, 1, 0, 0, 1, 0};
    struct fx f;
    struct csw c;
    u8 d[512 + 64];
    const u8 *src;
    u32 len;

    setup(&f, 2);
    /* the device has 36 bytes, the host asked for 255: a short packet ends the data, the CSW carries the difference */
    CHECK_EQ(cmd_in(&f, 0, 255, inq, 6, 512, d, sizeof(d), &c), 36);
    CHECK_EQ(c.status, 0);
    CHECK_EQ(c.residue, 219);
    /* a device length that is a whole packet gives no short packet: the device stalls bulk-in, Clear Halt, then the CSW */
    CHECK_EQ(send(&f, 0, 1024, true, r10, 10), VMSC_OK);
    CHECK_EQ(vmsc_bulk_in(&f.m, 512, &src, &len), VMSC_OK);
    CHECK_EQ(len, 512);
    CHECK_MEM(src, img0 + 512, 512);
    CHECK_EQ(vmsc_bulk_in(&f.m, 512, &src, &len), VMSC_STALL);
    CHECK_EQ(ctl(&f, 0x82, 0, 0, 0x81, 2, d, &len), VMSC_OK);
    CHECK_EQ(d[0], 1); /* halted */
    CHECK_EQ(ctl(&f, 0x02, 1, 0, 0x81, 0, d, &len), VMSC_OK);
    csw(&f, &c);
    CHECK_EQ(c.status, 0);
    CHECK_EQ(c.residue, 512);
    /* the host asks for less than the device has: it gets what it asked for and a phase error (BOT case 7) */
    CHECK_EQ(cmd_in(&f, 0, 512, r10, 10, 512, d, sizeof(d), &c), 512);
    CHECK_EQ(cmd_in(&f, 0, 100, r10, 10, 512, d, sizeof(d), &c), 100);
    CHECK_EQ(c.status, 2);
    CHECK_EQ(c.residue, 0);
}

TEST(vmsc_mode_sense_wp)
{
    static const u8 ms6[6] = {0x1A, 0, 0x3F, 0, 192, 0};
    static const u8 ms10[10] = {0x5A, 0, 0x3F, 0, 0, 0, 0, 0, 192, 0};
    struct fx f;
    struct csw c;
    u8 d[64];

    setup(&f, 1);
    CHECK_EQ(cmd_in(&f, 0, 192, ms6, 6, 512, d, sizeof(d), &c), 4);
    CHECK_EQ(c.status, 0);
    CHECK_EQ(c.residue, 188);
    CHECK_EQ(d[0], 3);
    CHECK_EQ(d[2] & 0x80, 0x80);
    CHECK_EQ(d[3], 0);
    CHECK_EQ(cmd_in(&f, 0, 192, ms10, 10, 512, d, sizeof(d), &c), 8);
    CHECK_EQ(d[1], 6);
    CHECK_EQ(d[3] & 0x80, 0x80);
    CHECK_EQ(d[6] | d[7], 0);
}

TEST(vmsc_unit_commands)
{
    static const u8 tur[6] = {0x00};
    static const u8 prevent[6] = {0x1E, 0, 0, 0, 1, 0};
    static const u8 ssu[6] = {0x1B, 0, 0, 0, 2, 0};
    static const u8 bad[6] = {0xFF};
    struct fx f;
    struct csw c;
    u8 d[32];
    const u8 *cmds[3] = {tur, prevent, ssu};
    u32 i;

    setup(&f, 1);
    for (i = 0; i < 3; i++) {
        CHECK_EQ(cmd_in(&f, 0, 0, cmds[i], 6, 512, d, sizeof(d), &c), 0);
        CHECK_EQ(c.status, 0);
        CHECK_EQ(c.residue, 0);
    }
    /* an unknown opcode: check condition 05/20/00; the next command clears it, REQUEST SENSE returns it once */
    CHECK_EQ(cmd_in(&f, 0, 0, bad, 6, 512, d, sizeof(d), &c), 0);
    CHECK_EQ(c.status, 1);
    sense_is(&f, 0, 5, 0x20, 0);
    sense_is(&f, 0, 0, 0, 0);
    CHECK_EQ(cmd_in(&f, 0, 0, bad, 6, 512, d, sizeof(d), &c), 0);
    CHECK_EQ(cmd_in(&f, 0, 0, tur, 6, 512, d, sizeof(d), &c), 0);
    CHECK_EQ(c.status, 0);
    sense_is(&f, 0, 0, 0, 0);
    /* READ (6) is not offered; a TEST UNIT READY that the host gives data-out for is a phase error */
    CHECK_EQ(send(&f, 0, 4, false, tur, 6), VMSC_OK);
    CHECK_EQ(vmsc_bulk_out(&f.m, d, 4), VMSC_OK);
    csw(&f, &c);
    CHECK_EQ(c.status, 2);
    CHECK_EQ(c.residue, 4);
}

TEST(vmsc_write_refused_image_unchanged)
{
    static const u8 w10[10] = {0x2A, 0, 0, 0, 0, 3, 0, 0, 2, 0};
    static const u8 w16[16] = {0x8A, 0, 0, 0, 0, 0, 0, 0, 0, 3, 0, 0, 0, 2, 0, 0};
    static const u8 w6[6] = {0x0A, 0, 0, 3, 2, 0};
    static u8 ref0[sizeof(img0)], ref1[sizeof(img1)], junk[1024];
    const u8 *cdbs[3] = {w10, w16, w6};
    u32 lens[3] = {10, 16, 6}, i;
    struct fx f;
    struct csw c;
    const u8 *src;
    u32 len;

    setup(&f, 2);
    memcpy(ref0, img0, sizeof(img0));
    memcpy(ref1, img1, sizeof(img1));
    memset(junk, 0xEE, sizeof(junk));
    for (i = 0; i < 3; i++) {
        /* 1 KiB of data-out in two bulk transfers is swallowed, then the CSW says failed */
        CHECK_EQ(send(&f, 0, 1024, false, cdbs[i], lens[i]), VMSC_OK);
        CHECK_EQ(vmsc_bulk_out(&f.m, junk, 512), VMSC_OK);
        CHECK_EQ(vmsc_bulk_in(&f.m, 512, &src, &len), VMSC_NAK); /* no CSW before the data */
        CHECK_EQ(vmsc_bulk_out(&f.m, junk, 512), VMSC_OK);
        csw(&f, &c);
        CHECK_EQ(c.status, 1);
        CHECK_EQ(c.residue, 1024);
        sense_is(&f, 0, 7, 0x27, 0);
    }
    /* and with no data stage at all */
    CHECK_EQ(send(&f, 0, 0, false, w10, 10), VMSC_OK);
    csw(&f, &c);
    CHECK_EQ(c.status, 1);
    sense_is(&f, 0, 7, 0x27, 0);
    CHECK_MEM(img0, ref0, sizeof(img0));
    CHECK_MEM(img1, ref1, sizeof(img1));
    CHECK_EQ(f.m.rd[0] | f.m.rd[1], 0);
}

TEST(vmsc_read_past_end_sense)
{
    static const u8 r10_edge[10] = {0x28, 0, 0, 0, 0x0F, 0xFF, 0, 0, 1, 0};    /* the last block */
    static const u8 r10_past[10] = {0x28, 0, 0, 0, 0x0F, 0xFF, 0, 0, 2, 0};    /* one block past */
    static const u8 r10_wrap[10] = {0x28, 0, 0xFF, 0xFF, 0xFF, 0xFF, 0, 0, 2, 0}; /* LBA + n wraps 32 bits */
    static const u8 r16_wrap[16] = {0x88, 0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0, 0, 0, 2, 0, 0};
    static const u8 r16_huge[16] = {0x88, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF, 0xFF, 0xFF, 0, 0};
    struct fx f;
    struct csw c;
    u8 d[1024];
    const u8 *src;
    u32 len;

    setup(&f, 1);
    CHECK_EQ(cmd_in(&f, 0, 512, r10_edge, 10, 512, d, sizeof(d), &c), 512);
    CHECK_EQ(c.status, 0);
    CHECK_MEM(d, img0 + (L0_BLOCKS - 1) * 512, 512);
    /* a refused READ with data-in expected: the device stalls bulk-in, the host clears it and reads the CSW */
    CHECK_EQ(send(&f, 0, 1024, true, r10_past, 10), VMSC_OK);
    CHECK_EQ(vmsc_bulk_in(&f.m, 512, &src, &len), VMSC_STALL);
    CHECK_EQ(ctl(&f, 0x02, 1, 0, 0x81, 0, d, &len), VMSC_OK);
    csw(&f, &c);
    CHECK_EQ(c.status, 1);
    CHECK_EQ(c.residue, 1024);
    sense_is(&f, 0, 5, 0x21, 0);
    CHECK_EQ(send(&f, 0, 1024, true, r10_wrap, 10), VMSC_OK);
    CHECK_EQ(vmsc_bulk_in(&f.m, 512, &src, &len), VMSC_STALL);
    CHECK_EQ(ctl(&f, 0x02, 1, 0, 0x81, 0, d, &len), VMSC_OK);
    csw(&f, &c);
    CHECK_EQ(c.status, 1);
    sense_is(&f, 0, 5, 0x21, 0);
    CHECK_EQ(send(&f, 0, 1024, true, r16_wrap, 16), VMSC_OK);
    CHECK_EQ(vmsc_bulk_in(&f.m, 512, &src, &len), VMSC_STALL);
    CHECK_EQ(ctl(&f, 0x02, 1, 0, 0x81, 0, d, &len), VMSC_OK);
    csw(&f, &c);
    CHECK_EQ(c.status, 1);
    sense_is(&f, 0, 5, 0x21, 0);
    CHECK_EQ(send(&f, 0, 1024, true, r16_huge, 16), VMSC_OK);
    CHECK_EQ(vmsc_bulk_in(&f.m, 512, &src, &len), VMSC_STALL);
    CHECK_EQ(ctl(&f, 0x02, 1, 0, 0x81, 0, d, &len), VMSC_OK);
    csw(&f, &c);
    CHECK_EQ(c.status, 1);
    sense_is(&f, 0, 5, 0x21, 0);
    CHECK_EQ(f.m.rd[0], 1); /* only the accepted READ counts */
}

TEST(vmsc_bad_cbw_stalls_until_reset)
{
    static const u8 tur[6] = {0};
    u8 b[32], d[VMSC_CTL_MAX];
    const u8 *src;
    u32 len = 0, i;
    struct fx f;
    struct csw c;

    setup(&f, 2);
    for (i = 0; i < 4; i++) {
        cbw(b, 9, 0, 0, 0, tur, 6);
        len = 31;
        if (i == 0)
            memcpy(b, "USBD", 4); /* signature */
        if (i == 1)
            len = 30; /* length */
        if (i == 2)
            b[13] = 0x10; /* reserved bits of the LUN field */
        if (i == 3)
            len = 32; /* 32 bytes */
        CHECK_EQ(vmsc_bulk_out(&f.m, b, len), VMSC_STALL);
        CHECK_EQ(f.m.bad_cbw, i + 1);
        CHECK_EQ(vmsc_bulk_out(&f.m, b, 31), VMSC_STALL);
        CHECK_EQ(vmsc_bulk_in(&f.m, 512, &src, &len), VMSC_STALL);
        /* Clear Halt on both endpoints does not lift it (BOT 6.6.1) */
        CHECK_EQ(ctl(&f, 0x02, 1, 0, 0x81, 0, d, &len), VMSC_OK);
        CHECK_EQ(ctl(&f, 0x02, 1, 0, 0x02, 0, d, &len), VMSC_OK);
        CHECK_EQ(vmsc_bulk_out(&f.m, b, 31), VMSC_STALL);
        CHECK_EQ(vmsc_bulk_in(&f.m, 512, &src, &len), VMSC_STALL);
        /* the class reset does */
        if (i & 1)
            CHECK_EQ(ctl(&f, 0x21, 0xFF, 0, 0, 0, d, &len), VMSC_OK);
        else
            vmsc_bot_reset(&f.m);
        CHECK_EQ(send(&f, 0, 0, false, tur, 6), VMSC_OK);
        csw(&f, &c);
        CHECK_EQ(c.status, 0);
    }
    CHECK_EQ(f.m.bad_cbw, 4);
    /* a CBW while the previous command's CSW is still unread is not taken */
    CHECK_EQ(send(&f, 0, 0, false, tur, 6), VMSC_OK);
    cbw(b, 10, 0, 0, 0, tur, 6);
    CHECK_EQ(vmsc_bulk_out(&f.m, b, 31), VMSC_NAK);
}

TEST(vmsc_lun2_absent)
{
    static const u8 inq[6] = {0x12, 0, 0, 0, 36, 0};
    static const u8 rc10[10] = {0x25};
    static const u8 r10[10] = {0x28, 0, 0, 0, 0, 0, 0, 0, 1, 0};
    struct fx f;
    struct csw c;
    u8 d[64];

    setup(&f, 2);
    CHECK_EQ(cmd_in(&f, 2, 36, inq, 6, 512, d, sizeof(d), &c), 36);
    CHECK_EQ(c.status, 0);
    CHECK_EQ(d[0], 0x7F);
    CHECK_EQ(cmd_in(&f, 2, 8, rc10, 10, 512, d, sizeof(d), &c), 0);
    CHECK_EQ(c.status, 1);
    sense_is(&f, 2, 5, 0x25, 0);
    CHECK_EQ(cmd_in(&f, 15, 512, r10, 10, 512, d, sizeof(d), &c), 0); /* data expected, none given: stall, Clear Halt, CSW */
    CHECK_EQ(c.status, 1);
    CHECK_EQ(f.m.rd[0] | f.m.rd[1], 0);
    /* one LUN: LUN 1 is absent */
    setup(&f, 1);
    CHECK_EQ(cmd_in(&f, 1, 36, inq, 6, 512, d, sizeof(d), &c), 36);
    CHECK_EQ(d[0], 0x7F);
    CHECK_EQ(cmd_in(&f, 0, 36, inq, 6, 512, d, sizeof(d), &c), 36);
    CHECK_EQ(d[0], 0x00);
}

TEST(vmsc_two_luns_independent)
{
    static const u8 r10a[10] = {0x28, 0, 0, 0, 0, 5, 0, 0, 2, 0};
    static const u8 r10b[10] = {0x28, 0, 0, 0, 0, 1, 0, 0, 3, 0};
    static const u8 rc10[10] = {0x25};
    static const u8 bad[6] = {0xFF};
    struct fx f;
    struct csw c;
    u8 d[2048];

    setup(&f, 2);
    CHECK_EQ(cmd_in(&f, 0, 1024, r10a, 10, 4096, d, sizeof(d), &c), 1024);
    CHECK_MEM(d, img0 + 5 * 512, 1024);
    CHECK_EQ(cmd_in(&f, 1, 1536, r10b, 10, 4096, d, sizeof(d), &c), 1536);
    CHECK_MEM(d, img1 + 512, 1536);
    CHECK_EQ(f.m.rd[0], 2);
    CHECK_EQ(f.m.rd[1], 3);
    CHECK_EQ(cmd_in(&f, 1, 8, rc10, 10, 512, d, sizeof(d), &c), 8);
    CHECK_EQ(d[3], L1_BLOCKS - 1);
    CHECK_EQ(cmd_in(&f, 0, 8, rc10, 10, 512, d, sizeof(d), &c), 8);
    CHECK_EQ(d[2] << 8 | d[3], L0_BLOCKS - 1);
    /* a check condition on one LUN leaves the other's sense alone */
    CHECK_EQ(cmd_in(&f, 1, 0, bad, 6, 512, d, sizeof(d), &c), 0);
    CHECK_EQ(c.status, 1);
    sense_is(&f, 0, 0, 0, 0);
    sense_is(&f, 1, 5, 0x20, 0);
    /* LUN 1 is 64 blocks: its end is not LUN 0's */
    {
        static const u8 past1[10] = {0x28, 0, 0, 0, 0, 63, 0, 0, 2, 0};
        const u8 *src;
        u32 len;

        CHECK_EQ(send(&f, 1, 1024, true, past1, 10), VMSC_OK);
        CHECK_EQ(vmsc_bulk_in(&f.m, 512, &src, &len), VMSC_STALL);
    }
}
