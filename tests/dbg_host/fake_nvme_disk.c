// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <string.h>
#include "fake_nvme_disk.h"
#include "nvme.h"

struct fake_nvme_disk fake_disk;

void fake_disk_reset(void)
{
    memset(&fake_disk, 0, sizeof(fake_disk));
}

u8 *fake_disk_block(u64 lba)
{
    for (u32 i = 0; i < fake_disk.nblocks; i++)
        if (fake_disk.lba[i] == lba)
            return fake_disk.data[i];
    if (fake_disk.nblocks == FAKE_DISK_BLOCKS)
        return NULL;
    fake_disk.lba[fake_disk.nblocks] = lba;
    return fake_disk.data[fake_disk.nblocks++];
}

bool nvme_is_initialized(void)
{
    return true;
}

bool nvme_read(u32 nsid, u64 lba, void *buffer)
{
    u8 *b = fake_disk_block(lba);
    if (!b)
        return false;
    memcpy(buffer, b, 4096);
    return true;
}

bool nvme_write(u32 nsid, u64 lba, void *buffer)
{
    u8 *b = fake_disk_block(lba);
    if (!b || fake_disk.nwrites == FAKE_DISK_WRITES)
        return false;
    memcpy(b, buffer, 4096);
    fake_disk.written[fake_disk.nwrites++] = lba;
    return true;
}

bool nvme_flush(u32 nsid)
{
    fake_disk.nflush++;
    return true;
}
