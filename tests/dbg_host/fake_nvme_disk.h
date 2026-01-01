// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* A sparse RAM disk behind nvme_read, nvme_write, nvme_flush and nvme_is_initialized, for the lifeline disk-log tests. Blocks are 4 KiB LBAs,
 * a block nobody put or wrote reads as zeros. Every written LBA and every FLUSH is recorded. */
#ifndef FAKE_NVME_DISK_H
#define FAKE_NVME_DISK_H

#include "types.h"

#define FAKE_DISK_BLOCKS 128
#define FAKE_DISK_WRITES 256

struct fake_nvme_disk {
    u64 lba[FAKE_DISK_BLOCKS];
    u8 data[FAKE_DISK_BLOCKS][4096];
    u32 nblocks;
    u64 written[FAKE_DISK_WRITES]; /* LBAs in the order nvme_write was called */
    u32 nwrites, nflush;
};

extern struct fake_nvme_disk fake_disk;

void fake_disk_reset(void);
/* the 4 KiB block at lba, created zeroed on first use */
u8 *fake_disk_block(u64 lba);

#endif
