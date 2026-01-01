/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

/*
 * Filesystem-independent checks for the read-only readers (exFAT, NTFS, ...).
 * The fixture is built by efi/tests/fsimg.py:write_standard_tree(); every byte
 * pattern here is recomputed, never stored, so a reader cannot pass by echoing.
 */
#ifndef FS_CONFORMANCE_H
#define FS_CONFORMANCE_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FS_ERR_NOT_FOUND (-3)
#define FS_ERR_ARGUMENT (-5)

#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);   \
            exit(1);                                                                   \
        }                                                                              \
    } while (0)

union fs_file {
    uint64_t align[16];
    uint8_t bytes[128];
};

struct fs_ops {
    void *fs;
    int (*lookup)(void *fs, const char *path, void *file);
    int (*read)(void *fs, const void *file, uint64_t offset, void *buffer, size_t size);
    uint64_t (*size)(const void *file);
    int (*is_directory)(const void *file);
};

struct fs_expect {
    uint64_t size;
    int fill; /* >= 0: every byte equals fill; < 0: pattern(i, mul, add) */
    unsigned mul, add;
};

static uint8_t fs_expected_byte(const struct fs_expect *e, uint64_t index)
{
    return e->fill >= 0 ? (uint8_t)e->fill : (uint8_t)(index * e->mul + e->add);
}

static void fs_check_window(const struct fs_ops *ops, const union fs_file *file,
                            const struct fs_expect *e, uint64_t offset, size_t length)
{
    static uint8_t buffer[1 << 17];
    CHECK(length <= sizeof(buffer));
    uint64_t available = offset >= e->size ? 0 : e->size - offset;
    uint64_t expected = length < available ? length : available;
    int got = ops->read(ops->fs, file, offset, buffer, length);
    CHECK(got == (int)expected);
    for (int i = 0; i < got; i++)
        CHECK(buffer[i] == fs_expected_byte(e, offset + (uint64_t)i));
}

static void fs_check_file(const struct fs_ops *ops, const char *path, const struct fs_expect *e)
{
    union fs_file file;
    memset(&file, 0xA5, sizeof(file));
    int result = ops->lookup(ops->fs, path, &file);
    if (result) {
        fprintf(stderr, "lookup %s -> %d\n", path, result);
        exit(1);
    }
    CHECK(!ops->is_directory(&file));
    CHECK(ops->size(&file) == e->size);

    static const size_t chunks[] = {1, 7, 511, 512, 513, 997, 4095, 4096, 4097, 65549};
    for (size_t c = 0; c < sizeof(chunks) / sizeof(chunks[0]); c++) {
        uint64_t offset = 0;
        for (unsigned step = 0; offset < e->size && step < 4000; step++) {
            fs_check_window(ops, &file, e, offset, chunks[c]);
            offset += chunks[c];
        }
    }
    /* whole file in one call, then reads that start exactly at / beyond the end */
    if (e->size <= (1 << 17))
        fs_check_window(ops, &file, e, 0, (size_t)e->size);
    fs_check_window(ops, &file, e, e->size, 16);
    fs_check_window(ops, &file, e, e->size + 4096, 16);
    uint8_t byte;
    CHECK(ops->read(ops->fs, &file, e->size, &byte, 0) == 0);
    /* pseudo-random windows straddling every boundary size we might meet */
    uint64_t state = 0x9E3779B97F4A7C15ull ^ e->size;
    for (int i = 0; i < 200 && e->size; i++) {
        state = state * 6364136223846793005ull + 1442695040888963407ull;
        uint64_t offset = (state >> 20) % (e->size + 1);
        size_t length = (size_t)((state >> 8) % 9000) + 1;
        fs_check_window(ops, &file, e, offset, length);
    }
}

static void fs_expect_missing(const struct fs_ops *ops, const char *path, int code)
{
    union fs_file file;
    int result = ops->lookup(ops->fs, path, &file);
    if (result != code) {
        fprintf(stderr, "lookup %s -> %d, expected %d\n", path, result, code);
        exit(1);
    }
}

static void fs_expect_directory(const struct fs_ops *ops, const char *path)
{
    union fs_file file;
    CHECK(ops->lookup(ops->fs, path, &file) == 0);
    CHECK(ops->is_directory(&file));
    uint8_t byte;
    CHECK(ops->read(ops->fs, &file, 0, &byte, 1) < 0); /* reading a directory is refused */
}

/* The shared fixture: see fsimg.write_standard_tree(). */
static void fs_conformance_run(const struct fs_ops *ops)
{
    static const char boot[] = "OpenBoot fake bootmgfw\n";
    struct fs_expect e;

    e = (struct fs_expect){sizeof(boot) - 1, -1, 0, 0};
    union fs_file file;
    CHECK(ops->lookup(ops->fs, "/EFI/BOOT/BOOTAA64.EFI", &file) == 0);
    char text[sizeof(boot)] = {0};
    CHECK(ops->read(ops->fs, &file, 0, text, sizeof(boot) - 1) == (int)sizeof(boot) - 1);
    CHECK(!memcmp(text, boot, sizeof(boot)));
    CHECK(ops->size(&file) == sizeof(boot) - 1);
    /* the same file through different spellings: case-insensitive, extra/trailing '/' */
    static const char *const spellings[] = {"/efi/boot/bootaa64.efi", "EFI/BOOT/BOOTAA64.EFI",
                                            "//Efi//Boot//BootAA64.Efi", "/./EFI/./BOOT/BOOTAA64.EFI"};
    for (size_t i = 0; i < sizeof(spellings) / sizeof(spellings[0]); i++) {
        CHECK(ops->lookup(ops->fs, spellings[i], &file) == 0);
        CHECK(ops->size(&file) == sizeof(boot) - 1);
    }

    e = (struct fs_expect){70001, -1, 37, 11};
    fs_check_file(ops, "/SOURCES/BOOT.WIM", &e);
    fs_check_file(ops, "sources/boot.wim", &e);

    static const unsigned indices[] = {0, 1, 2, 37, 99, 128, 149};
    for (size_t i = 0; i < sizeof(indices) / sizeof(indices[0]); i++) {
        char path[64];
        snprintf(path, sizeof(path), "/LONGNAME%03u.TXT", indices[i]);
        e = (struct fs_expect){512, (int)(indices[i] & 0xff), 0, 0};
        fs_check_file(ops, path, &e);
    }

    e = (struct fs_expect){17, -1, 0, 0};
    CHECK(ops->lookup(ops->fs, "/Very Long Boot File Name With Mixed Case.txt", &file) == 0);
    CHECK(ops->size(&file) == 17);
    CHECK(ops->lookup(ops->fs, "/VERY LONG BOOT FILE NAME WITH MIXED CASE.TXT", &file) == 0);
    CHECK(ops->lookup(ops->fs, "/very long boot file name with mixed case.txt", &file) == 0);
    char name[32] = {0};
    CHECK(ops->read(ops->fs, &file, 0, name, 17) == 17 && !memcmp(name, "long-name-content", 17));

    e = (struct fs_expect){3, -1, 0, 0};
    CHECK(ops->lookup(ops->fs, "/small.txt", &file) == 0);
    CHECK(ops->size(&file) == 3);
    char abc[4] = {0};
    CHECK(ops->read(ops->fs, &file, 0, abc, 3) == 3 && !memcmp(abc, "abc", 3));
    CHECK(ops->read(ops->fs, &file, 1, abc, 3) == 2 && !memcmp(abc, "bc", 2));

    CHECK(ops->lookup(ops->fs, "/EMPTY.TXT", &file) == 0);
    CHECK(ops->size(&file) == 0 && !ops->is_directory(&file));
    CHECK(ops->read(ops->fs, &file, 0, abc, 3) == 0);

    e = (struct fs_expect){3000, -1, 7, 3};
    fs_check_file(ops, "/dir/deeper/than/usual/file.bin", &e);
    fs_expect_directory(ops, "/dir");
    fs_expect_directory(ops, "/dir/deeper/than");
    fs_expect_directory(ops, "/EFI/BOOT/");

    e = (struct fs_expect){40000, -1, 13, 5};
    fs_check_file(ops, "/FRAG_A.BIN", &e);
    e = (struct fs_expect){40000, -1, 29, 17};
    fs_check_file(ops, "/FRAG_B.BIN", &e);

    CHECK(ops->lookup(ops->fs, "/", &file) == 0 && ops->is_directory(&file));
    CHECK(ops->lookup(ops->fs, "", &file) == 0 && ops->is_directory(&file));
    fs_expect_missing(ops, "/nope.txt", FS_ERR_NOT_FOUND);
    fs_expect_missing(ops, "/EFI/BOOT/BOOTAA64.EFI/x", FS_ERR_NOT_FOUND);
    fs_expect_missing(ops, "/EFI/BOOT/BOOTAA64", FS_ERR_NOT_FOUND);
    fs_expect_missing(ops, "/EFI/BOOT/BOOTAA64.EFIX", FS_ERR_NOT_FOUND);
    fs_expect_missing(ops, "/EFI/BOOT/BOOTAA64.EF", FS_ERR_NOT_FOUND);
    fs_expect_missing(ops, "/LONGNAME150.TXT", FS_ERR_NOT_FOUND);
    fs_expect_missing(ops, "/EFI/../small.txt", FS_ERR_ARGUMENT);
    fs_expect_missing(ops, "/\xd0\x9f\xd0\xa0.txt", FS_ERR_NOT_FOUND); /* non-ASCII never matches */
    fs_expect_missing(ops, "/\xff\xfe", FS_ERR_NOT_FOUND);
}

#endif
