// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#define _POSIX_C_SOURCE 200809L
#include <sys/types.h>
#include "openboot_exfat.h"
#include "fs_conformance.h"

#include <stdio.h>
#include <string.h>

static unsigned long device_reads;

static int file_read(void *context, uint64_t offset, void *buffer, size_t size)
{
    FILE *file = context;
    device_reads++;
    if (fseeko(file, (off_t)offset, SEEK_SET))
        return -1;
    return fread(buffer, 1, size, file) == size ? 0 : -1;
}

static int op_lookup(void *fs, const char *path, void *file)
{
    return openboot_exfat_lookup(fs, path, file);
}

static int op_read(void *fs, const void *file, uint64_t offset, void *buffer, size_t size)
{
    return openboot_exfat_read(fs, file, offset, buffer, size);
}

static uint64_t op_size(const void *file)
{
    return ((const struct openboot_exfat_file *)file)->data_size;
}

static int op_is_directory(const void *file)
{
    return ((const struct openboot_exfat_file *)file)->directory;
}

static uint8_t pat(uint64_t index, unsigned mul, unsigned add)
{
    return (uint8_t)(index * mul + add);
}

/* ValidDataLength < DataLength: bytes past the valid length must read as zero even though
 * the clusters hold other data. */
static void check_valid_length(struct openboot_exfat *fs)
{
    struct openboot_exfat_file file;
    CHECK(openboot_exfat_lookup(fs, "/VALID.BIN", &file) == 0);
    CHECK(file.data_size == 10000 && file.valid_size == 3000);
    static uint8_t buffer[10000];
    CHECK(openboot_exfat_read(fs, &file, 0, buffer, sizeof(buffer)) == 10000);
    for (unsigned i = 0; i < 10000; i++)
        CHECK(buffer[i] == (i < 3000 ? pat(i, 3, 1) : 0));
    CHECK(openboot_exfat_read(fs, &file, 2990, buffer, 20) == 20);
    for (unsigned i = 0; i < 20; i++)
        CHECK(buffer[i] == (2990 + i < 3000 ? pat(2990 + i, 3, 1) : 0));
}

/* Position-dependent bytes that do NOT repeat every 256 (or 2^32) bytes, so a reader that
 * truncates offsets to 32 bits reads different data instead of an accidental match. */
static uint8_t big_byte(uint64_t index)
{
    return (uint8_t)((index * 0x9E3779B97F4A7C15ull) >> 56);
}

/* Offsets beyond 4 GiB (sparse image: only a few windows were ever written). */
static void check_big_file(struct openboot_exfat *fs)
{
    static const uint64_t four_gib = 1ull << 32;
    struct openboot_exfat_file file;
    CHECK(openboot_exfat_lookup(fs, "/BIG.BIN", &file) == 0);
    CHECK(file.data_size == four_gib + 100000 && !file.directory);
    static uint8_t buffer[8192];
    /* straddles 4 GiB: [4 GiB - 512, 4 GiB + 512) was written as big_byte(i) */
    CHECK(openboot_exfat_read(fs, &file, four_gib - 512, buffer, 1024) == 1024);
    for (unsigned i = 0; i < 1024; i++)
        CHECK(buffer[i] == big_byte(four_gib - 512 + i));
    CHECK(openboot_exfat_read(fs, &file, 0, buffer, 4096) == 4096);
    for (unsigned i = 0; i < 4096; i++)
        CHECK(buffer[i] == big_byte(i));
    /* a window written past 4 GiB: a 32-bit-truncating reader would fetch offset 4096 instead */
    CHECK(openboot_exfat_read(fs, &file, four_gib + 4096, buffer, 4096) == 4096);
    for (unsigned i = 0; i < 4096; i++)
        CHECK(buffer[i] == big_byte(four_gib + 4096 + i));
    /* never written: reads as zero, including 4 GiB + 50000 and at the very end */
    CHECK(openboot_exfat_read(fs, &file, four_gib + 50000, buffer, 4096) == 4096);
    for (unsigned i = 0; i < 4096; i++)
        CHECK(buffer[i] == 0);
    CHECK(openboot_exfat_read(fs, &file, file.data_size - 100, buffer, 4096) == 100);
    CHECK(openboot_exfat_read(fs, &file, file.data_size, buffer, 4096) == 0);
    /* a single large request is capped at 0x7fffffff instead of overflowing int */
    static uint8_t huge[1];
    CHECK(openboot_exfat_read(fs, &file, 0, huge, 0) == 0);
}

/* Fragmented chains must be walked linearly, not from the head for every read. */
static void check_linear_chain(struct openboot_exfat *fs, FILE *image)
{
    (void)image;
    static const char *const names[2] = {"/LIN_A.BIN", "/LIN_B.BIN"};
    static const unsigned mul[2] = {11, 23}, add[2] = {3, 7};
    for (int which = 0; which < 2; which++) {
        struct openboot_exfat_file file;
        CHECK(openboot_exfat_lookup(fs, names[which], &file) == 0);
        uint8_t buffer[512];
        unsigned long clusters = (unsigned long)((file.data_size + 511) / 512);
        device_reads = 0;
        for (uint64_t offset = 0; offset < file.data_size; offset += sizeof(buffer)) {
            unsigned expected = file.data_size - offset < 512 ? (unsigned)(file.data_size - offset)
                                                              : 512;
            CHECK(openboot_exfat_read(fs, &file, offset, buffer, sizeof(buffer)) ==
                  (int)expected);
            for (unsigned i = 0; i < expected; i++)
                CHECK(buffer[i] == pat(offset + i, mul[which], add[which]));
        }
        printf("%s: %lu clusters, %lu device reads\n", names[which], clusters, device_reads);
        CHECK(device_reads <= 2 * clusters + 64); /* a head-restarting walk needs ~10x this */
    }
}

/* A chained (growable) directory that outgrew its first cluster, and a contiguous one. */
static void check_directories(struct openboot_exfat *fs)
{
    struct openboot_exfat_file file;
    static const unsigned picks[] = {0, 1, 17, 63, 64, 100, 199};
    for (unsigned i = 0; i < sizeof(picks) / sizeof(picks[0]); i++) {
        char path[64];
        snprintf(path, sizeof(path), "/many/entry-%04u.dat", picks[i]);
        CHECK(openboot_exfat_lookup(fs, path, &file) == 0);
        CHECK(file.data_size == 4);
        uint8_t four[4];
        CHECK(openboot_exfat_read(fs, &file, 0, four, 4) == 4);
        CHECK(four[0] == (picks[i] & 0xff) && four[3] == ((picks[i] >> 8) & 0xff));
    }
    CHECK(openboot_exfat_lookup(fs, "/many/entry-0200.dat", &file) ==
          OPENBOOT_EXFAT_ERR_NOT_FOUND);
    CHECK(openboot_exfat_lookup(fs, "/cdir/inside.txt", &file) == 0 && file.data_size == 6);
    CHECK(openboot_exfat_lookup(fs, "/cdir/missing.txt", &file) ==
          OPENBOOT_EXFAT_ERR_NOT_FOUND);
}

int main(int argc, char **argv)
{
    CHECK(argc >= 2);
    FILE *file = fopen(argv[1], "rb");
    CHECK(file);
    static struct openboot_exfat fs;
    CHECK(openboot_exfat_mount(&fs, file, file_read) == 0);

    struct fs_ops ops = {&fs, op_lookup, op_read, op_size, op_is_directory};
    if (argc >= 3 && !strcmp(argv[2], "big")) {
        check_valid_length(&fs);
        check_big_file(&fs);
        fclose(file);
        puts("exFAT big-file and ValidDataLength tests OK");
        return 0;
    }
    if (argc >= 3 && !strcmp(argv[2], "chains")) {
        check_linear_chain(&fs, file);
        check_directories(&fs);
        fclose(file);
        puts("exFAT chain and directory-growth tests OK");
        return 0;
    }
    fs_conformance_run(&ops);

    /* Sequential reads of a fragmented file must not re-walk the FAT chain each time:
     * 40000 bytes in 512-byte reads is at most ~80 clusters, so a linear reader stays
     * far below the ~3000 device reads of a restart-from-the-head walker. */
    struct openboot_exfat_file frag;
    CHECK(openboot_exfat_lookup(&fs, "/FRAG_A.BIN", &frag) == 0);
    uint8_t buffer[512];
    device_reads = 0;
    for (uint64_t offset = 0; offset < frag.data_size; offset += sizeof(buffer))
        CHECK(openboot_exfat_read(&fs, &frag, offset, buffer, sizeof(buffer)) > 0);
    printf("sequential 512-byte reads of FRAG_A.BIN: %lu device reads\n", device_reads);
    CHECK(device_reads < 400);

    fclose(file);
    puts("exFAT conformance tests OK");
    return 0;
}
