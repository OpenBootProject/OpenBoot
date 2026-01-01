/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

/*
 * Hostile-image driver for openboot_ntfs.c (built with ASan+UBSan by test_ntfs.py):
 *
 *   test_ntfs_malformed IMAGE exercise PATH...
 *       mount, then look up every PATH and read windows of the files found; prints one
 *       line per outcome ("mount RC", "lookup PATH RC SIZE", "read PATH RC") and exits 0
 *       however the calls end, as long as they return.
 *   test_ntfs_malformed IMAGE fuzz RANGES SEED COUNT PATH...
 *       COUNT deterministic mutations of the in-memory image: each iteration flips / sets /
 *       overwrites 1..4 values at offsets drawn from RANGES (lines "OFFSET LENGTH" of
 *       metadata areas), remounts and runs the exercise. A SIGALRM watchdog turns a hang
 *       into a failure that names the iteration.
 *
 * Every call must return normally with an error or valid data; the sanitizers turn an
 * out-of-bounds access or integer UB into an abort.
 */
#define _POSIX_C_SOURCE 200809L
#include "openboot_ntfs.h"

#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>

static uint8_t *image;
static size_t image_size;
static struct openboot_ntfs fs;
static int verbose;
static unsigned long current_iteration;
static unsigned long reads;

static int memory_read(void *context, uint64_t offset, void *buffer, size_t size)
{
    (void)context;
    reads++;
    if (offset > image_size || size > image_size - offset)
        return -1;
    memcpy(buffer, image + offset, size);
    return 0;
}

static void on_alarm(int sig)
{
    (void)sig;
    static const char message[] = "WATCHDOG: reader did not return (hang)\n";
    if (write(2, message, sizeof(message) - 1)) {
    }
    char number[48];
    int length = snprintf(number, sizeof(number), "iteration %lu\n", current_iteration);
    if (write(2, number, (size_t)length)) {
    }
    _exit(3);
}

static unsigned counts[8]; /* index: 0 ok, 1..5 -err, 6 other */

static void tally(int rc)
{
    counts[rc >= 0 ? 0 : (-rc <= 5 ? -rc : 6)]++;
}

static void exercise(char **paths, int count)
{
    int rc = openboot_ntfs_mount(&fs, NULL, memory_read);
    if (verbose)
        printf("mount %d\n", rc);
    tally(rc);
    if (rc)
        return;
    static uint8_t buffer[8192];
    for (int i = 0; i < count; i++) {
        struct openboot_ntfs_file file;
        memset(&file, 0, sizeof(file));
        rc = openboot_ntfs_lookup(&fs, paths[i], &file);
        if (verbose)
            printf("lookup %s %d %" PRIu64 "\n", paths[i], rc, rc ? 0 : file.data_size);
        tally(rc);
        if (rc || file.directory)
            continue;
        uint64_t size = file.data_size;
        uint64_t offsets[16] = {0, 4096, size / 2, size > 100 ? size - 100 : 0,
                                size / 3 + 17, size + 5};
        for (int w = 6; w < 16; w++)
            offsets[w] = size / 10 * (uint64_t)(w - 5) + 1; /* 10 evenly spread points */
        for (int w = 0; w < 16; w++) {
            rc = openboot_ntfs_read(&fs, &file, offsets[w], buffer, sizeof(buffer));
            if (verbose)
                printf("read %s @%" PRIu64 " %d\n", paths[i], offsets[w], rc);
            tally(rc);
            if (rc > (int)sizeof(buffer))
                abort(); /* more bytes than asked for */
        }
        /* a short sequential pass: the cursor path */
        for (uint64_t offset = 0; offset < 40000 && offset < size; offset += 4096) {
            rc = openboot_ntfs_read(&fs, &file, offset, buffer, 4096);
            tally(rc);
            if (rc < 0)
                break;
        }
    }
}

/* xorshift64*: deterministic, no libc state */
static uint64_t rng_state;

static uint64_t rng(void)
{
    rng_state ^= rng_state >> 12;
    rng_state ^= rng_state << 25;
    rng_state ^= rng_state >> 27;
    return rng_state * 0x2545F4914F6CDD1Dull;
}

struct range {
    uint64_t offset, length;
};

struct undo {
    uint64_t offset;
    uint8_t byte;
};

static void mutate(const struct range *ranges, unsigned range_count, struct undo *undo,
                   unsigned *undo_count)
{
    const struct range *r = &ranges[rng() % range_count];
    uint64_t offset = r->offset + rng() % r->length;
    static const uint64_t specials[] = {0, 1, 2, 0x7f, 0x80, 0xff, 0x100, 0x7fff, 0x8000,
                                        0xffff, 0x10000, 0x7fffffffull, 0x80000000ull,
                                        0xffffffffull, 0x100000000ull, 0x7fffffffffffffffull,
                                        0x8000000000000000ull, 0xffffffffffffffffull};
    unsigned kind = (unsigned)(rng() % 5);
    unsigned width = 1;
    uint64_t value = 0;
    switch (kind) {
    case 0: /* bit flip */
        value = (uint64_t)image[offset] ^ (1u << (rng() % 8));
        break;
    case 1: /* random byte */
        value = rng() & 0xff;
        break;
    case 2: /* boundary value of width 2/4/8 */
        width = 1u << (1 + rng() % 3);
        value = specials[rng() % (sizeof(specials) / sizeof(specials[0]))];
        break;
    case 3: /* +-1 on a byte */
        value = (uint64_t)image[offset] + ((rng() & 1) ? 1 : 0xff);
        break;
    default: /* zero / ff a byte */
        value = (rng() & 1) ? 0 : 0xff;
        break;
    }
    for (unsigned i = 0; i < width && offset + i < image_size; i++) {
        undo[*undo_count].offset = offset + i;
        undo[*undo_count].byte = image[offset + i];
        (*undo_count)++;
        image[offset + i] = (uint8_t)(value >> (8 * i));
    }
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: see file header\n");
        return 2;
    }
    FILE *file = fopen(argv[1], "rb");
    if (!file) {
        perror(argv[1]);
        return 2;
    }
    fseek(file, 0, SEEK_END);
    long length = ftell(file);
    fseek(file, 0, SEEK_SET);
    image = malloc((size_t)length);
    if (!image || fread(image, 1, (size_t)length, file) != (size_t)length) {
        fprintf(stderr, "cannot load %s\n", argv[1]);
        return 2;
    }
    image_size = (size_t)length;
    fclose(file);

    signal(SIGALRM, on_alarm);
    if (!strcmp(argv[2], "exercise")) {
        verbose = 1;
        alarm(20);
        exercise(argv + 3, argc - 3);
        puts("exercise returned");
        return 0;
    }
    if (strcmp(argv[2], "fuzz") || argc < 7) {
        fprintf(stderr, "bad mode\n");
        return 2;
    }
    FILE *list = fopen(argv[3], "r");
    if (!list) {
        perror(argv[3]);
        return 2;
    }
    static struct range ranges[65536];
    unsigned range_count = 0;
    unsigned long long offset, span;
    while (range_count < 65536 && fscanf(list, "%llu %llu", &offset, &span) == 2) {
        if (span && offset < image_size && offset + span <= image_size) {
            ranges[range_count].offset = offset;
            ranges[range_count].length = span;
            range_count++;
        }
    }
    fclose(list);
    if (!range_count) {
        fprintf(stderr, "no mutation ranges\n");
        return 2;
    }
    rng_state = strtoull(argv[4], NULL, 10) * 0x9E3779B97F4A7C15ull + 0x1234567;
    unsigned long iterations = strtoul(argv[5], NULL, 10);
    for (current_iteration = 0; current_iteration < iterations; current_iteration++) {
        struct undo undo[4 * 8];
        unsigned undo_count = 0;
        unsigned mutations = 1 + (unsigned)(rng() % 4);
        for (unsigned m = 0; m < mutations; m++)
            mutate(ranges, range_count, undo, &undo_count);
        alarm(10);
        exercise(argv + 6, argc - 6);
        alarm(0);
        while (undo_count--)
            image[undo[undo_count].offset] = undo[undo_count].byte;
    }
    printf("fuzz: %lu iterations, %lu device reads; outcomes ok=%u io=%u format=%u notfound=%u "
           "unsupported=%u argument=%u other=%u\n",
           iterations, reads, counts[0], counts[1], counts[2], counts[3], counts[4], counts[5],
           counts[6]);
    puts("NTFS fuzz tests OK");
    return 0;
}
