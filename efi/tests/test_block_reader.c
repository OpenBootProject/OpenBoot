// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#define _POSIX_C_SOURCE 200809L
#include <sys/types.h>

#include "openboot_boot_media.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);   \
            exit(1);                                                                   \
        }                                                                              \
    } while (0)

/* Random byte reads through openboot_block_reader must equal the plain bytes, while the device
 * only ever sees aligned, bounded transfers (as the USB mass-storage layer demands). */

#define MAX_TRANSFER 65536 /* what the xHCI bounce takes in one READ(10) */

static uint8_t truth[1 << 20];
static uint32_t block;
static unsigned long transfers, bytes_moved;

static int device(void *context, uint64_t offset, void *buffer, size_t size)
{
    (void)context;
    if (offset % block || size % block || !size || size > MAX_TRANSFER || offset + size > sizeof(truth))
        return -6;
    memcpy(buffer, truth + offset, size);
    transfers++;
    bytes_moved += size;
    return 0;
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    block = (uint32_t)atoi(argv[1]);
    for (size_t i = 0; i < sizeof(truth); i++)
        truth[i] = (uint8_t)(i * 2654435761u >> 13);
    static uint8_t bounce[4096] __attribute__((aligned(64)));
    struct openboot_block_reader reader = {NULL, device, block, MAX_TRANSFER, bounce};
    uint64_t state = 88172645463325252ull;
    static uint8_t out[200000];
    for (int round = 0; round < 3000; round++) {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        uint64_t offset = state % (sizeof(truth) - 1);
        size_t size = (size_t)((state >> 24) % sizeof(out)) + 1;
        if (offset + size > sizeof(truth))
            size = sizeof(truth) - (size_t)offset;
        if (round % 5 == 0)
            offset &= ~((uint64_t)block - 1); /* aligned start, ragged end */
        memset(out, 0xEE, sizeof(out));
        CHECK(openboot_block_reader_read(&reader, offset, out, size) == 0);
        CHECK(!memcmp(out, truth + offset, size));
        CHECK(out[size] == 0xEE); /* never writes past the request */
    }
    /* a big aligned request moves in large transfers, not one block at a time */
    transfers = bytes_moved = 0;
    CHECK(openboot_block_reader_read(&reader, 0, out, 32768) == 0);
    CHECK(transfers == 1 && bytes_moved == 32768);
    /* more than one transfer, the last one short */
    transfers = bytes_moved = 0;
    CHECK(openboot_block_reader_read(&reader, 0, out, 100000 / block * block) == 0);
    CHECK(transfers == 2 && bytes_moved == 100000 / block * block);
    CHECK(!memcmp(out, truth, 100000 / block * block));
    transfers = bytes_moved = 0;
    CHECK(openboot_block_reader_read(&reader, 0, out, 2 * MAX_TRANSFER) == 0);
    CHECK(transfers == 2 && bytes_moved == 2 * MAX_TRANSFER);
    CHECK(openboot_block_reader_read(&reader, sizeof(truth) - 100, out, 200) < 0); /* off the end */
    printf("block reader OK (block %u)\n", block);
    return 0;
}
