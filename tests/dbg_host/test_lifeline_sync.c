// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* lifeline.c's disk-log sync (lifeline_exfat.c) against a RAM disk laid out like the G2a OBLLLOG partition (exFAT, 4 KiB clusters): the
 * call-site wiring of the partition lookup, the exFAT bounds checks and the obll.log entry checks. A write build with OBLLLOG_GUID for
 * group lifeline_sync, without it for lifeline_sync_noguid. */
#include <string.h>
#include <sys/mman.h>
#include "dbg_test.h"
#include "dbg/dbg_util.h"
#include "fake_nvme_disk.h"
#include "lifeline.h"
#include "lifeline_gpt.h"

#define PF 0xe779900ULL
#define PL 0xe788bffULL
#define HEAP_LBAS 8                        /* cluster 2 is the 9th LBA of the partition */
#define CLUSTERS 62200                     /* PL - PF + 1 - HEAP_LBAS */
#define BITMAP_LEN 7775                    /* CLUSTERS / 8: clusters 2 and 3 */
#define ROOT_CLUSTER 4
#define FILE_CLUSTER 5
#define CLUSTER_LBA(c) (PF + HEAP_LBAS + ((c) - 2))
#define GUID_TEXT "11111111-2222-3333-4444-555555555555"

/* the ring the firmware keeps at a fixed address, with something in it */
static void ring_up(void)
{
    void *p = mmap((void *)(uintptr_t)LIFELINE_LOG_BASE, LIFELINE_LOG_SIZE, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    lifeline_log_t *h = (lifeline_log_t *)(uintptr_t)LIFELINE_LOG_BASE;
    if (p == MAP_FAILED && h->magic != LIFELINE_LOG_MAGIC)
        CHECK(!"ring mapped");
    h->magic = LIFELINE_LOG_MAGIC;
    h->size = LIFELINE_LOG_SIZE;
    h->write_off = 5;
    memcpy(h->data, "boot\n", 5);
}

int debug_printf(const char *fmt, ...) { return 0; }
void lifeline_time_calibrate(u64 host_epoch_seconds) {}
void iodev_console_write(const void *buf, size_t len) {}

static void st32(u8 *p, u32 v) { memcpy(p, &v, 4); }
static void st64(u8 *p, u64 v) { memcpy(p, &v, 8); }

/* GPT with the OBLLLOG entry, the exFAT boot sector, the bitmap (clusters 2..4 used, plus the log file's run when file_run) and a root
 * directory that starts with the bitmap entry */
static u8 *volume(bool file_run)
{
    fake_disk_reset();
    ring_up();
    u8 *h = fake_disk_block(1);
    memcpy(h, "EFI PART", 8);
    st32(h + 12, 92);
    st64(h + 40, 6);
    st64(h + 48, PL + 0x400);
    st64(h + 72, 2);
    st32(h + 80, 4);
    st32(h + 84, 128);
    st32(h + 16, dbg_crc32(0, h, 92));
    u8 *e = fake_disk_block(2);
    e[0] = 0xEE;
    CHECK(ll_gpt_parse_guid(GUID_TEXT, e + 16));
    st64(e + 32, PF);
    st64(e + 40, PL);

    u8 *vbr = fake_disk_block(PF);
    memcpy(vbr + 3, "EXFAT   ", 8);
    st32(vbr + 88, HEAP_LBAS);
    st32(vbr + 92, CLUSTERS);
    st32(vbr + 96, ROOT_CLUSTER);
    vbr[105] = 1;
    vbr[108] = 12;

    u8 *bm = fake_disk_block(CLUSTER_LBA(2));
    bm[0] = 0x07;
    if (file_run) {
        bm[0] |= 0xf8;
        bm[1] = bm[2] = 0xff;
        bm[3] = 0x07;
    }
    u8 *root = fake_disk_block(CLUSTER_LBA(ROOT_CLUSTER));
    root[0] = 0x81;
    st32(root + 20, 2);
    st64(root + 24, BITMAP_LEN);
    return root;
}

/* the entry set of a file named obll.log at root + off: type 0x85 live or 0x05 deleted, flags of the stream extension */
static void file_set(u8 *root, size_t off, u8 type, u8 sc, u8 flags)
{
    u8 *s = root + off;
    s[0] = type;
    s[1] = sc;
    s[32] = 0xC0 & (type | 0x40);
    s[33] = flags;
    st32(s + 32 + 20, FILE_CLUSTER);
    st64(s + 32 + 8, 65536);
    st64(s + 32 + 24, 65536);
    s[32 + 4] = 8; /* NameLength, where ll_root_scan reads it */
    s[64] = 0xC1 & (type | 0x40);
    for (int c = 0; "obll.log"[c]; c++)
        s[64 + 4 + 2 * c] = "obll.log"[c];
}

static void check_only_the_log_run_written(void)
{
    CHECK_EQ(fake_disk.nwrites, 16);
    CHECK_EQ(fake_disk.nflush, 1);
    for (u32 i = 0; i < fake_disk.nwrites; i++)
        CHECK_EQ(fake_disk.written[i], CLUSTER_LBA(FILE_CLUSTER) + i);
}

#ifdef OBLLLOG_GUID
TEST(lifeline_sync_writes_only_inside_obllog)
{
    file_set(volume(true), 32, 0x85, 2, 0x03);
    CHECK(lifeline_disk_sync(0));
    for (u32 i = 0; i < fake_disk.nwrites; i++)
        CHECK(fake_disk.written[i] >= PF && fake_disk.written[i] <= PL && fake_disk.written[i] >= 6);
    check_only_the_log_run_written();
}

TEST(ll_root_scan_skips_deleted_entry)
{
    u8 *root = volume(true);
    file_set(root, 32, 0x05, 2, 0x03); /* a deleted file, then the live one */
    file_set(root, 128, 0x85, 2, 0x03);
    CHECK(lifeline_disk_sync(0));
    check_only_the_log_run_written();
}

TEST(ll_root_scan_deleted_entry_is_the_create_slot)
{
    u8 *root = volume(false);
    file_set(root, 32, 0x05, 2, 0x03);
    CHECK(lifeline_disk_sync(0));
    CHECK_EQ(root[32], 0x85);
    CHECK_EQ(root[32 + 32 + 20], FILE_CLUSTER);
}

/* a deleted set shorter than the 96 bytes a new one needs would eat the live entry behind it: the slot is the end of the directory */
TEST(ll_root_scan_short_deleted_set_is_not_a_slot)
{
    u8 *root = volume(false);
    file_set(root, 32, 0x05, 1, 0x03); /* two entries: 0x05 and 0x40 */
    root[96] = 0x85;                   /* a live file behind it */
    root[128] = 0xC0;
    root[160] = 0xC1;
    CHECK(lifeline_disk_sync(0));
    CHECK_EQ(root[96], 0x85);
    CHECK_EQ(root[128], 0xC0);
    CHECK_EQ(root[192], 0x85); /* the new set went to the end of the directory */
}

TEST(lifeline_sync_refuses_fat_chained_obll)
{
    file_set(volume(true), 32, 0x85, 2, 0x01);
    CHECK(!lifeline_disk_sync(0));
    CHECK_EQ(fake_disk.nwrites, 0);
    CHECK_EQ(fake_disk.nflush, 0);
}
#else
TEST(lifeline_sync_no_guid_no_io)
{
    file_set(volume(true), 32, 0x85, 2, 0x03);
    CHECK(!lifeline_disk_sync(0));
    CHECK_EQ(fake_disk.nwrites, 0);
    CHECK_EQ(fake_disk.nflush, 0);
}
#endif
