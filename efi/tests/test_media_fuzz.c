// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#define _POSIX_C_SOURCE 200809L
#include <sys/types.h>

#include "openboot_boot_media.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* usage: test_media_fuzz DISK BLOCK_SIZE ITERATIONS PART_OFFSET...
 * Mutates the partition table and the first 192 KiB of each partition (where every filesystem
 * keeps its metadata) and runs the complete discovery + UEFI read path on the damaged device.
 * The only acceptable outcomes are "found something plausible" or an error code; never a
 * crash, an out-of-bounds access or a hang. */

/* Only the regions that hold metadata are damaged: the partition-table area and the head of each
 * partition. Everything else is served straight from the image. */
struct region {
    uint64_t start, length;
    uint8_t *pristine, *live;
};
static struct region regions[10];
static unsigned region_count;
static FILE *image;
static uint32_t block;

static int device(void *context, uint64_t offset, void *buffer, size_t size)
{
    (void)context;
    if (offset % block || size % block || !size || size > 16384)
        return -6;
    if (fseeko(image, (off_t)offset, SEEK_SET))
        return -1;
    if (fread(buffer, 1, size, image) != size)
        return -1;
    for (unsigned i = 0; i < region_count; i++) {
        uint64_t lo = offset > regions[i].start ? offset : regions[i].start;
        uint64_t hi = offset + size < regions[i].start + regions[i].length
                          ? offset + size
                          : regions[i].start + regions[i].length;
        if (lo < hi)
            memcpy((uint8_t *)buffer + (lo - offset), regions[i].live + (lo - regions[i].start),
                   (size_t)(hi - lo));
    }
    return 0;
}

static void on_alarm(int s)
{
    (void)s;
    static const char m[] = "TIMEOUT: media discovery did not terminate\n";
    if (write(2, m, sizeof(m) - 1) < 0)
        _exit(2);
    abort();
}

static uint64_t rng_state = 0x9E3779B97F4A7C15ull;
static uint64_t rng(void)
{
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return rng_state;
}

static struct openboot_uefi_volume volume;
static struct openboot_media_reader reader;

int main(int argc, char **argv)
{
    if (argc < 5)
        return 2;
    image = fopen(argv[1], "rb");
    if (!image)
        return 2;
    block = (uint32_t)atoi(argv[2]);
    unsigned iterations = (unsigned)atoi(argv[3]);
    fseeko(image, 0, SEEK_END);
    uint64_t disk_bytes = (uint64_t)ftello(image);
    uint64_t blocks = disk_bytes / block;
    /* region 0: the first MiB (tables); then the first 192 KiB of every partition */
    regions[region_count++] = (struct region){0, 1u << 20, NULL, NULL};
    for (int i = 4; i < argc && region_count < 9; i++)
        regions[region_count++] = (struct region){strtoull(argv[i], NULL, 10), 192 * 1024, NULL, NULL};
    for (unsigned i = 0; i < region_count; i++) {
        if (regions[i].start + regions[i].length > disk_bytes)
            regions[i].length = disk_bytes > regions[i].start ? disk_bytes - regions[i].start : 0;
        regions[i].pristine = malloc(regions[i].length + 1);
        regions[i].live = malloc(regions[i].length + 1);
        if (!regions[i].pristine || !regions[i].live || fseeko(image, (off_t)regions[i].start, SEEK_SET) ||
            fread(regions[i].pristine, 1, regions[i].length, image) != regions[i].length)
            return 2;
    }
    signal(SIGALRM, on_alarm);

    static uint8_t bounce[4096] __attribute__((aligned(64)));
    struct openboot_block_reader aligned = {NULL, device, block, 16384, bounce};
    unsigned found = 0, failed = 0;
    for (unsigned it = 0; it < iterations; it++) {
        for (unsigned i = 0; i < region_count; i++)
            memcpy(regions[i].live, regions[i].pristine, regions[i].length);
        unsigned count = 1 + (unsigned)(rng() % 5);
        for (unsigned m = 0; m < count; m++) {
            /* 20%: the partition tables; 70%: the first 64 KiB of a partition, where every filesystem
             * keeps the metadata this path touches (boot sector, MFT head, FAT, root directory);
             * 10%: anywhere in the damaged regions. Wide hits alone almost never break a volume. */
            uint64_t pick = rng() % 10;
            struct region *r;
            uint64_t span;
            if (pick < 2) {
                r = &regions[0];
                span = 3ull * block + 512; /* MBR, GPT header, first GPT entries */
            } else if (pick < 9 && region_count > 1) {
                r = &regions[1 + rng() % (region_count - 1)];
                span = 64 * 1024;
            } else {
                r = &regions[rng() % region_count];
                span = r->length;
            }
            if (span > r->length)
                span = r->length;
            if (!span)
                continue;
            size_t position = (size_t)(rng() % span);
            uint8_t *live = r->live;
            switch (rng() % 4) {
            case 0:
                live[position] ^= (uint8_t)(1u << (rng() % 8));
                break;
            case 1:
                live[position] = (uint8_t)rng();
                break;
            case 2:
                if (position + 8 <= r->length) {
                    static const uint64_t magic[] = {0, 1, 0x7fffffffull, 0x80000000ull,
                                                     0xffffffffull, 0xffffffffffffffffull,
                                                     0x00000000fffffff8ull, 0x8000000000000000ull};
                    uint64_t v = magic[rng() % 8];
                    memcpy(live + position, &v, 8);
                }
                break;
            default:
                live[position] = 0;
            }
        }
        alarm(30);
        struct openboot_media_boot info;
        int result = openboot_media_find_boot(&volume, &reader, &aligned, openboot_block_reader_read,
                                              block, blocks, "/EFI/BOOT/BOOTAA64.EFI", &info);
        if (result == 0) {
            found++;
            uint8_t head[64];
            (void)openboot_uefi_volume_read_file(&volume, "/EFI/BOOT/BOOTAA64.EFI", 0, head,
                                                 sizeof(head));
            EFI_FILE_PROTOCOL *root = NULL;
            if (volume.simple_fs.OpenVolume(&volume.simple_fs, &root) == EFI_SUCCESS)
                root->Close(root);
        } else {
            failed++;
        }
    }
    alarm(0);
    printf("media fuzz survived %u damaged devices (%u still booted, %u did not)\n", iterations,
           found, failed);
    if (!found || !failed) {
        fprintf(stderr, "fuzz did not cover both outcomes\n");
        return 1;
    }
    return 0;
}
