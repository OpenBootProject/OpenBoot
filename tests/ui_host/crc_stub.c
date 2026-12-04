// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* dbg_crc32 for the UI host libraries: nvme_gpt.c (linked in through ob_menu.c's Apple-entry accept page) asks for it, and dbg_util.c, where it lives, needs
 * the hardware headers. The standard CRC-32 (IEEE, reflected), bit by bit: the UI tests never reach it with a disk. */
#include <stdint.h>

uint32_t dbg_crc32(uint32_t crc, const void *p, uint64_t n)
{
    const uint8_t *b = p;

    crc = ~crc;
    while (n--) {
        crc ^= *b++;
        for (int i = 0; i < 8; i++)
            crc = crc & 1 ? crc >> 1 ^ 0xEDB88320u : crc >> 1;
    }
    return ~crc;
}
