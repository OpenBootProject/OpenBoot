/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

/*
 * Host test driver for openboot_ntfs.c. One executable, several modes; the Python side
 * (test_ntfs.py) builds the images with independent tools and passes the expectations:
 *
 *   test_ntfs IMAGE conformance
 *   test_ntfs IMAGE bigdir COUNT STEP none|range:LO:HI|keep:MOD:K  (deleted names; STEP samples)
 *   test_ntfs IMAGE frag PATH SIZE MUL ADD MAX_READS
 *   test_ntfs IMAGE windows PATH SIZE START,LEN,MUL,ADD...    (everything else reads as zero)
 *   test_ntfs IMAGE unsupported PATH [PATH...]                (lookup must say UNSUPPORTED)
 *   test_ntfs IMAGE names ok:SIZE:PATH|miss:PATH...          (name matching rules)
 *   test_ntfs IMAGE mount-fails CODE
 *
 * Expectations are recomputed here (fs_conformance.h style), never read back from the image.
 */
#define _POSIX_C_SOURCE 200809L
#include "openboot_ntfs.h"
#include "fs_conformance.h"

#include <sys/types.h>

#include <inttypes.h>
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
    return openboot_ntfs_lookup(fs, path, file);
}

static int op_read(void *fs, const void *file, uint64_t offset, void *buffer, size_t size)
{
    return openboot_ntfs_read(fs, file, offset, buffer, size);
}

static uint64_t op_size(const void *file)
{
    return ((const struct openboot_ntfs_file *)file)->data_size;
}

static int op_is_directory(const void *file)
{
    return ((const struct openboot_ntfs_file *)file)->directory;
}

static struct openboot_ntfs fs;
static struct fs_ops ops = {&fs, op_lookup, op_read, op_size, op_is_directory};

static void fail(const char *what, long got)
{
    fprintf(stderr, "FAIL: %s (%ld)\n", what, got);
    exit(1);
}

/* ---- conformance --------------------------------------------------------------------- */

static void mode_conformance(void)
{
    fs_conformance_run(&ops);

    CHECK(fs.cluster_size >= 512 && (fs.cluster_size & (fs.cluster_size - 1)) == 0);
    CHECK(fs.record_size == 1024 || fs.record_size == 4096);

    /* Sequential reads of a fragmented file must not re-walk the data runs / re-read MFT
     * records each time: 40000 bytes in 512-byte reads is 79 calls. */
    struct openboot_ntfs_file frag;
    CHECK(openboot_ntfs_lookup(&fs, "/FRAG_A.BIN", &frag) == 0);
    uint8_t buffer[512];
    device_reads = 0;
    for (uint64_t offset = 0; offset < frag.data_size; offset += sizeof(buffer))
        CHECK(openboot_ntfs_read(&fs, &frag, offset, buffer, sizeof(buffer)) > 0);
    printf("sequential 512-byte reads of FRAG_A.BIN: %lu device reads\n", device_reads);
    CHECK(device_reads < 200);

    /* Two files read alternately (and a lookup in between) must both stay correct. */
    struct openboot_ntfs_file wim, other;
    CHECK(openboot_ntfs_lookup(&fs, "/SOURCES/BOOT.WIM", &wim) == 0);
    CHECK(openboot_ntfs_lookup(&fs, "/FRAG_B.BIN", &other) == 0);
    static uint8_t a[3001], b[3001];
    for (uint64_t offset = 0; offset < 40000; offset += 3000) {
        CHECK(openboot_ntfs_read(&fs, &wim, offset, a, 3000) == 3000);
        for (unsigned i = 0; i < 3000; i++)
            CHECK(a[i] == (uint8_t)((offset + i) * 37 + 11));
        struct openboot_ntfs_file probe;
        CHECK(openboot_ntfs_lookup(&fs, "/dir/deeper/than/usual/file.bin", &probe) == 0);
        CHECK(openboot_ntfs_read(&fs, &other, offset, b, 3000) == 3000 ||
              offset + 3000 > 40000);
        for (unsigned i = 0; i < 3000 && offset + i < 40000; i++)
            CHECK(b[i] == (uint8_t)((offset + i) * 29 + 17));
    }

    /* The public read contract */
    uint8_t one;
    CHECK(openboot_ntfs_read(&fs, &wim, 0, &one, 1) == 1);
    CHECK(openboot_ntfs_read(NULL, &wim, 0, &one, 1) == OPENBOOT_NTFS_ERR_ARGUMENT);
    CHECK(openboot_ntfs_read(&fs, NULL, 0, &one, 1) == OPENBOOT_NTFS_ERR_ARGUMENT);
    CHECK(openboot_ntfs_read(&fs, &wim, 0, NULL, 1) == OPENBOOT_NTFS_ERR_ARGUMENT);
    CHECK(openboot_ntfs_read(&fs, &wim, 0, NULL, 0) == 0);
    CHECK(openboot_ntfs_lookup(&fs, NULL, &wim) == OPENBOOT_NTFS_ERR_ARGUMENT);
    CHECK(openboot_ntfs_lookup(&fs, "/", NULL) == OPENBOOT_NTFS_ERR_ARGUMENT);
    CHECK(openboot_ntfs_lookup(NULL, "/", &wim) == OPENBOOT_NTFS_ERR_ARGUMENT);
    CHECK(openboot_ntfs_mount(NULL, NULL, file_read) == OPENBOOT_NTFS_ERR_ARGUMENT);
    CHECK(openboot_ntfs_mount(&fs, NULL, NULL) == OPENBOOT_NTFS_ERR_ARGUMENT);
    struct openboot_ntfs_file root;
    CHECK(openboot_ntfs_lookup(&fs, "/", &root) == 0 && root.directory && root.data_size == 0);
    /* a file used as a directory component, '..' anywhere, over-long names */
    CHECK(openboot_ntfs_lookup(&fs, "/small.txt/x/y", &root) == OPENBOOT_NTFS_ERR_NOT_FOUND);
    CHECK(openboot_ntfs_lookup(&fs, "/EFI/..", &root) == OPENBOOT_NTFS_ERR_ARGUMENT);
    char longname[400];
    memset(longname, 'a', sizeof(longname));
    longname[0] = '/';
    longname[sizeof(longname) - 1] = 0;
    CHECK(openboot_ntfs_lookup(&fs, longname, &root) == OPENBOOT_NTFS_ERR_NOT_FOUND);
    /* a request larger than the file is clipped to the file, not an error */
    static uint8_t big[1 << 17];
    CHECK(openboot_ntfs_read(&fs, &wim, 0, big, sizeof(big)) == 70001);
    CHECK(openboot_ntfs_read(&fs, &wim, 70000, big, sizeof(big)) == 1);
}

/* ---- big directory ------------------------------------------------------------------- */

static void bigdir_name(char *out, size_t size, unsigned i)
{
    snprintf(out, size, "/bigdir/entry_%05u_abcdefghijklmnopqrs.dat", i);
}

/* Which bigdir names the Python side removed: none, range:LO:HI (LO <= i < HI), or
 * keep:MOD:K (everything except i % MOD == K). */
static int bigdir_deleted(const char *spec, unsigned i)
{
    unsigned a, b;
    if (!strcmp(spec, "none"))
        return 0;
    if (sscanf(spec, "range:%u:%u", &a, &b) == 2)
        return i >= a && i < b;
    if (sscanf(spec, "keep:%u:%u", &a, &b) == 2)
        return i % a != b;
    fail("bad deletion spec", 0);
    return 0;
}

static void mode_bigdir(unsigned count, unsigned step, const char *deleted)
{
    CHECK(step >= 1);
    for (unsigned i = 0; i < count; i++) {
        if (i % step && i >= 3 && i + 3 < count)
            continue;
        char path[96];
        bigdir_name(path, sizeof(path), i);
        struct openboot_ntfs_file file;
        int result = openboot_ntfs_lookup(&fs, path, &file);
        if (bigdir_deleted(deleted, i)) {
            if (result != OPENBOOT_NTFS_ERR_NOT_FOUND) {
                fprintf(stderr, "deleted %s -> %d\n", path, result);
                exit(1);
            }
            continue;
        }
        if (result) {
            fprintf(stderr, "lookup %s -> %d\n", path, result);
            exit(1);
        }
        CHECK(!file.directory);
        uint64_t expected_size = i % 101 == 0 ? 5000 : (i % 37) + 6;
        CHECK(file.data_size == expected_size);
        static uint8_t data[5008];
        CHECK(openboot_ntfs_read(&fs, &file, 0, data, sizeof(data)) == (int)expected_size);
        if (i % 101 == 0) {
            for (unsigned k = 0; k < 5000; k++)
                CHECK(data[k] == (uint8_t)(k * 7 + i));
        } else {
            char head[16];
            snprintf(head, sizeof(head), "%05u:", i);
            CHECK(!memcmp(data, head, 6));
            for (unsigned k = 6; k < expected_size; k++)
                CHECK(data[k] == 'x');
        }
        /* case-insensitive spelling of the same name finds the same file */
        for (char *c = path; *c; c++)
            if (*c >= 'a' && *c <= 'z')
                *c -= 'a' - 'A';
        struct openboot_ntfs_file again;
        CHECK(openboot_ntfs_lookup(&fs, path, &again) == 0 && again.mft_number == file.mft_number);
    }
    struct openboot_ntfs_file file;
    CHECK(openboot_ntfs_lookup(&fs, "/bigdir/entry_99999_abcdefghijklmnopqrs.dat", &file) ==
          OPENBOOT_NTFS_ERR_NOT_FOUND);
    CHECK(openboot_ntfs_lookup(&fs, "/bigdir/entry_00001_abcdefghijklmnopqrs.da", &file) ==
          OPENBOOT_NTFS_ERR_NOT_FOUND);
    CHECK(openboot_ntfs_lookup(&fs, "/bigdir/entry_00001_abcdefghijklmnopqrs.datx", &file) ==
          OPENBOOT_NTFS_ERR_NOT_FOUND);
    CHECK(openboot_ntfs_lookup(&fs, "/bigdir/entry_00001_abcdefghijklmnopqrs", &file) ==
          OPENBOOT_NTFS_ERR_NOT_FOUND);
    CHECK(openboot_ntfs_lookup(&fs, "/bigdir/", &file) == 0 && file.directory);
    CHECK(openboot_ntfs_lookup(&fs, "/rootfile.txt", &file) == 0);
}

/* ---- big/sparse files ------------------------------------------------------------------ */

struct window {
    uint64_t start, length;
    unsigned mul, add;
};

static struct window windows[64];
static unsigned window_count;

static void windows_expected(uint8_t *out, uint64_t offset, size_t length)
{
    memset(out, 0, length);
    for (unsigned w = 0; w < window_count; w++) {
        uint64_t lo = offset > windows[w].start ? offset : windows[w].start;
        uint64_t end = windows[w].start + windows[w].length;
        uint64_t hi = offset + length < end ? offset + length : end;
        for (uint64_t p = lo; p < hi; p++)
            out[p - offset] = (uint8_t)(p * windows[w].mul + windows[w].add);
    }
}

static void windows_check_read(const struct openboot_ntfs_file *file, uint64_t size,
                               uint64_t offset, size_t length)
{
    static uint8_t buffer[1 << 20], expected_bytes[1 << 20];
    CHECK(length <= sizeof(buffer));
    uint64_t available = offset >= size ? 0 : size - offset;
    uint64_t expected = length < available ? length : available;
    int got = openboot_ntfs_read(&fs, file, offset, buffer, length);
    if (got != (int)expected) {
        fprintf(stderr, "read at %" PRIu64 " len %zu: got %d expected %" PRIu64 "\n", offset,
                length, got, expected);
        exit(1);
    }
    windows_expected(expected_bytes, offset, (size_t)got);
    if (memcmp(buffer, expected_bytes, (size_t)got)) {
        size_t i = 0;
        while (buffer[i] == expected_bytes[i])
            i++;
        fprintf(stderr, "byte mismatch at %" PRIu64 "\n", offset + i);
        exit(1);
    }
}

static void mode_windows(const char *path, uint64_t size, char **specs, int count)
{
    CHECK(count >= 0 && count < 64);
    for (int i = 0; i < count; i++) {
        struct window *w = &windows[window_count++];
        CHECK(sscanf(specs[i], "%" SCNu64 ",%" SCNu64 ",%u,%u", &w->start, &w->length, &w->mul,
                     &w->add) == 4);
    }
    struct openboot_ntfs_file file;
    int result = openboot_ntfs_lookup(&fs, path, &file);
    if (result)
        fail("lookup", result);
    CHECK(!file.directory);
    CHECK(file.data_size == size);

    /* around every window edge and across it, in many sizes */
    static const size_t lengths[] = {1, 2, 511, 4096, 65536, 1u << 20};
    for (unsigned w = 0; w < window_count; w++) {
        uint64_t edges[2] = {windows[w].start, windows[w].start + windows[w].length};
        for (int e = 0; e < 2; e++) {
            for (size_t l = 0; l < sizeof(lengths) / sizeof(lengths[0]); l++) {
                uint64_t before = edges[e] >= lengths[l] / 2 ? edges[e] - lengths[l] / 2 : 0;
                windows_check_read(&file, size, before, lengths[l]);
                windows_check_read(&file, size, edges[e], lengths[l]);
                if (edges[e] >= lengths[l])
                    windows_check_read(&file, size, edges[e] - lengths[l], lengths[l]);
            }
        }
    }
    /* straddling the 4 GiB boundary and the end */
    windows_check_read(&file, size, 0xFFFFFFFFull - 5, 11);
    windows_check_read(&file, size, 0x100000000ull - 4096, 8192);
    windows_check_read(&file, size, size > 100 ? size - 100 : 0, 1000);
    windows_check_read(&file, size, size, 100);
    windows_check_read(&file, size, size + (1ull << 33), 100);
    /* full sequential scan in 1 MiB steps (holes are cheap: no device I/O) */
    uint64_t scan_reads_before = device_reads;
    for (uint64_t offset = 0; offset < size; offset += 1u << 20)
        windows_check_read(&file, size, offset, 1u << 20);
    printf("full scan of %" PRIu64 " bytes: %lu device reads\n", size,
           device_reads - scan_reads_before);
    /* pseudo-random windows */
    uint64_t state = 0x9E3779B97F4A7C15ull ^ size;
    for (int i = 0; i < 300; i++) {
        state = state * 6364136223846793005ull + 1442695040888963407ull;
        uint64_t offset = (state >> 11) % (size + 1);
        windows_check_read(&file, size, offset, (size_t)((state >> 5) % 70000) + 1);
    }
    /* the same windows again, reading backwards through the file (cursor restarts) */
    for (unsigned w = window_count; w-- > 0;)
        windows_check_read(&file, size, windows[w].start, (size_t)(windows[w].length < (1u << 20)
                                                                       ? windows[w].length
                                                                       : (1u << 20)));
}

/* ---- unsupported / mount failure ---------------------------------------------------------- */

/* Each argument is PATH@MFT_NUMBER: lookup(PATH) must answer UNSUPPORTED, and a handle made
 * by hand for that MFT record must not be readable either. */
static void mode_unsupported(char **specs, int count)
{
    for (int i = 0; i < count; i++) {
        char path[128];
        unsigned long long number = 0;
        const char *at = strchr(specs[i], '@');
        CHECK(at && (size_t)(at - specs[i]) < sizeof(path));
        memcpy(path, specs[i], (size_t)(at - specs[i]));
        path[at - specs[i]] = 0;
        number = strtoull(at + 1, NULL, 10);
        struct openboot_ntfs_file file;
        int result = openboot_ntfs_lookup(&fs, path, &file);
        if (result != OPENBOOT_NTFS_ERR_UNSUPPORTED) {
            fprintf(stderr, "lookup %s -> %d, expected UNSUPPORTED\n", path, result);
            exit(1);
        }
        file.data_size = 20000;
        file.directory = 0;
        file.mft_number = number;
        uint8_t buffer[64];
        result = openboot_ntfs_read(&fs, &file, 0, buffer, sizeof(buffer));
        if (result != OPENBOOT_NTFS_ERR_UNSUPPORTED) {
            fprintf(stderr, "read of %s -> %d, expected UNSUPPORTED\n", path, result);
            exit(1);
        }
    }
    /* the rest of the volume still works */
    struct openboot_ntfs_file file;
    CHECK(openboot_ntfs_lookup(&fs, "/small.txt", &file) == 0);
    char abc[4] = {0};
    CHECK(openboot_ntfs_read(&fs, &file, 0, abc, 3) == 3 && !memcmp(abc, "abc", 3));
    struct fs_expect e = {20000, -1, 37, 11};
    fs_check_file(&ops, "/fine.bin", &e);
}

/* ok:SIZE:PATH must be found with that size; miss:PATH must be NOT_FOUND. */
static void mode_names(char **specs, int count)
{
    for (int i = 0; i < count; i++) {
        struct openboot_ntfs_file file;
        if (!strncmp(specs[i], "ok:", 3)) {
            char *colon = strchr(specs[i] + 3, ':');
            CHECK(colon);
            uint64_t size = strtoull(specs[i] + 3, NULL, 10);
            int result = openboot_ntfs_lookup(&fs, colon + 1, &file);
            if (result || file.data_size != size) {
                fprintf(stderr, "lookup \"%s\" -> %d size %" PRIu64 ", expected %" PRIu64 "\n",
                        colon + 1, result, file.data_size, size);
                exit(1);
            }
        } else {
            CHECK(!strncmp(specs[i], "miss:", 5));
            int result = openboot_ntfs_lookup(&fs, specs[i] + 5, &file);
            if (result != OPENBOOT_NTFS_ERR_NOT_FOUND) {
                fprintf(stderr, "lookup \"%s\" -> %d, expected NOT_FOUND\n", specs[i] + 5, result);
                exit(1);
            }
        }
    }
}

int main(int argc, char **argv)
{
    CHECK(argc >= 3);
    FILE *file = fopen(argv[1], "rb");
    CHECK(file);
    const char *mode = argv[2];

    if (!strcmp(mode, "mount-fails")) {
        CHECK(argc == 4);
        int result = openboot_ntfs_mount(&fs, file, file_read);
        if (result != atoi(argv[3])) {
            fprintf(stderr, "mount -> %d, expected %s\n", result, argv[3]);
            return 1;
        }
        puts("mount failure OK");
        return 0;
    }

    int result = openboot_ntfs_mount(&fs, file, file_read);
    if (result)
        fail("mount", result);

    if (!strcmp(mode, "conformance")) {
        mode_conformance();
    } else if (!strcmp(mode, "bigdir")) {
        CHECK(argc == 6);
        mode_bigdir((unsigned)atoi(argv[3]), (unsigned)atoi(argv[4]), argv[5]);
    } else if (!strcmp(mode, "frag")) {
        CHECK(argc == 8);
        struct fs_expect e = {strtoull(argv[4], NULL, 10), -1, (unsigned)atoi(argv[5]),
                              (unsigned)atoi(argv[6])};
        fs_check_file(&ops, argv[3], &e);
        struct openboot_ntfs_file frag;
        CHECK(openboot_ntfs_lookup(&fs, argv[3], &frag) == 0);
        static uint8_t buffer[4096];
        device_reads = 0;
        unsigned long calls = 0;
        for (uint64_t offset = 0; offset < frag.data_size; offset += sizeof(buffer), calls++)
            CHECK(openboot_ntfs_read(&fs, &frag, offset, buffer, sizeof(buffer)) > 0);
        printf("sequential 4 KiB reads of %s: %lu calls, %lu device reads\n", argv[3], calls,
               device_reads);
        CHECK(device_reads <= strtoul(argv[7], NULL, 10));
    } else if (!strcmp(mode, "windows")) {
        CHECK(argc >= 5);
        mode_windows(argv[3], strtoull(argv[4], NULL, 10), argv + 5, argc - 5);
    } else if (!strcmp(mode, "unsupported")) {
        mode_unsupported(argv + 3, argc - 3);
    } else if (!strcmp(mode, "names")) {
        mode_names(argv + 3, argc - 3);
    } else {
        fail("unknown mode", 0);
    }
    fclose(file);
    printf("NTFS %s tests OK\n", mode);
    return 0;
}
