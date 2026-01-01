// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#define _POSIX_C_SOURCE 200809L
#include <sys/types.h>

#include "openboot_exfat.h"

#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Hostile-image harness. Modes:
 *   IMAGE expect TOKEN...   targeted checks, tokens:
 *        mount:CODE | lookup:PATH:CODE | read:PATH:OK|ERR|ANY      (CODE = OK IO FORMAT NOT_FOUND
 *        UNSUPPORTED ARGUMENT); read walks the whole file and must terminate; read:PATH:CODE
 *        expects that exact error; readat:PATH:OFFSET:CODE reads 16 bytes at OFFSET (CODE OK = >=0)
 *   IMAGE fuzz [N]          N deterministic byte-level mutations of the metadata area
 * The process is killed (abort) if any single operation runs longer than a few seconds. */

#define META_BYTES (1u << 20)

static FILE *image;
static uint8_t pristine[META_BYTES], meta[META_BYTES];
static size_t meta_len;

static int device_read(void *context, uint64_t offset, void *buffer, size_t size)
{
    (void)context;
    if (offset + size <= meta_len) {
        memcpy(buffer, meta + offset, size);
        return 0;
    }
    if (offset < meta_len) { /* straddles the cached window */
        size_t head = meta_len - (size_t)offset;
        memcpy(buffer, meta + offset, head);
        buffer = (uint8_t *)buffer + head;
        offset += head;
        size -= head;
    }
    if (fseeko(image, (off_t)offset, SEEK_SET))
        return -1;
    return fread(buffer, 1, size, image) == size ? 0 : -1;
}

static void on_alarm(int signal_number)
{
    (void)signal_number;
    static const char message[] = "TIMEOUT: reader did not terminate\n";
    if (write(2, message, sizeof(message) - 1) < 0)
        _exit(2);
    abort();
}

static int code_of(const char *name)
{
    static const struct {
        const char *name;
        int code;
    } codes[] = {{"OK", 0}, {"IO", -1}, {"FORMAT", -2}, {"NOT_FOUND", -3},
                 {"UNSUPPORTED", -4}, {"ARGUMENT", -5}};
    for (unsigned i = 0; i < sizeof(codes) / sizeof(codes[0]); i++) {
        if (!strcmp(codes[i].name, name))
            return codes[i].code;
    }
    fprintf(stderr, "unknown code %s\n", name);
    exit(2);
}

/* Read the whole file in awkward chunks; returns 0 if every read succeeded, else the error. */
static int read_all(struct openboot_exfat *fs, const struct openboot_exfat_file *file)
{
    static uint8_t buffer[4096 + 13];
    uint64_t offset = 0;
    for (unsigned step = 0; step < 4000; step++) {
        int got = openboot_exfat_read(fs, file, offset, buffer, sizeof(buffer));
        if (got < 0)
            return got;
        if (got == 0)
            return 0;
        offset += (uint64_t)got;
    }
    return 0;
}

static struct openboot_exfat fs_state;

static int run_expect(int argc, char **argv)
{
    int mounted = 0;
    for (int i = 0; i < argc; i++) {
        char token[512];
        snprintf(token, sizeof(token), "%s", argv[i]);
        alarm(10);
        if (!strncmp(token, "mount:", 6)) {
            int result = openboot_exfat_mount(&fs_state, NULL, device_read);
            if (result != code_of(token + 6)) {
                fprintf(stderr, "mount -> %d, expected %s\n", result, token + 6);
                return 1;
            }
            mounted = result == 0;
            if (!mounted)
                return 0;
            continue;
        }
        if (!mounted) {
            fprintf(stderr, "token %s before a successful mount\n", token);
            return 1;
        }
        char *last = strrchr(token, ':');
        if (!last) {
            fprintf(stderr, "bad token %s\n", token);
            return 2;
        }
        *last++ = 0;
        char *path = strchr(token, ':') + 1;
        struct openboot_exfat_file file;
        if (!strncmp(token, "lookup:", 7)) {
            int result = openboot_exfat_lookup(&fs_state, path, &file);
            if (result != code_of(last)) {
                fprintf(stderr, "lookup %s -> %d, expected %s\n", path, result, last);
                return 1;
            }
        } else if (!strncmp(token, "read:", 5)) {
            int result = openboot_exfat_lookup(&fs_state, path, &file);
            if (result) {
                fprintf(stderr, "read: lookup %s -> %d\n", path, result);
                return 1;
            }
            result = read_all(&fs_state, &file);
            int wrong = !strcmp(last, "ANY") ? 0
                        : !strcmp(last, "OK") ? result != 0
                        : !strcmp(last, "ERR") ? result == 0
                                               : result != code_of(last);
            if (wrong) {
                fprintf(stderr, "read %s -> %d, expected %s\n", path, result, last);
                return 1;
            }
        } else if (!strncmp(token, "readat:", 7)) {
            char *colon = strrchr(path, ':');
            if (!colon) {
                fprintf(stderr, "bad token %s\n", argv[i]);
                return 2;
            }
            *colon++ = 0;
            uint64_t offset = strtoull(colon, NULL, 10);
            int result = openboot_exfat_lookup(&fs_state, path, &file);
            if (result) {
                fprintf(stderr, "readat: lookup %s -> %d\n", path, result);
                return 1;
            }
            uint8_t buffer[16];
            result = openboot_exfat_read(&fs_state, &file, offset, buffer, sizeof(buffer));
            int ok = !strcmp(last, "OK");
            if (ok ? result < 0 : result != code_of(last)) {
                fprintf(stderr, "readat %s@%llu -> %d, expected %s\n", path,
                        (unsigned long long)offset, result, last);
                return 1;
            }
        } else {
            fprintf(stderr, "bad token %s\n", token);
            return 2;
        }
    }
    return 0;
}

static uint64_t rng_state = 0x243F6A8885A308D3ull;

static uint64_t rng(void)
{
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return rng_state;
}

static unsigned stat_mounted, stat_found;

static void exercise(void)
{
    static const char *const paths[] = {"/", "/EFI/BOOT/BOOTAA64.EFI", "/SOURCES/BOOT.WIM",
                                        "/LONGNAME149.TXT", "/dir/deeper/than/usual/file.bin",
                                        "/FRAG_A.BIN", "/small.txt", "/nope.txt"};
    if (openboot_exfat_mount(&fs_state, NULL, device_read))
        return;
    stat_mounted++;
    for (unsigned i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
        struct openboot_exfat_file file;
        if (openboot_exfat_lookup(&fs_state, paths[i], &file) == 0) {
            stat_found++;
            if (!file.directory)
                (void)read_all(&fs_state, &file);
        }
    }
}

static int run_fuzz(unsigned iterations)
{
    for (unsigned iteration = 0; iteration < iterations; iteration++) {
        memcpy(meta, pristine, meta_len);
        unsigned mutations = 1 + (unsigned)(rng() % 4);
        for (unsigned m = 0; m < mutations; m++) {
            /* bias towards the boot sector and the first 128 KiB where all metadata lives */
            size_t span = (rng() % 4 == 0) ? meta_len : (meta_len < 131072 ? meta_len : 131072);
            size_t position = (size_t)(rng() % span);
            if (rng() % 3 == 0)
                position = (size_t)(rng() % 512);
            switch (rng() % 4) {
            case 0:
                meta[position] ^= (uint8_t)(1u << (rng() % 8));
                break;
            case 1:
                meta[position] = (uint8_t)rng();
                break;
            case 2:
                if (position + 4 <= meta_len) {
                    static const uint32_t magic[] = {0, 1, 0x7fffffffu, 0x80000000u,
                                                     0xfffffff7u, 0xfffffff8u, 0xffffffffu};
                    uint32_t value = magic[rng() % 7];
                    memcpy(meta + position, &value, 4);
                }
                break;
            default:
                meta[position] = 0;
                break;
            }
        }
        alarm(20);
        exercise();
    }
    alarm(0);
    printf("exFAT fuzz survived %u mutated images (%u still mounted, %u lookups succeeded)\n",
           iterations, stat_mounted, stat_found);
    if (stat_mounted < iterations / 4 || stat_mounted == iterations) {
        fprintf(stderr, "fuzz is not exercising both valid and invalid metadata\n");
        return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 3)
        return 2;
    image = fopen(argv[1], "rb");
    if (!image)
        return 2;
    meta_len = fread(pristine, 1, sizeof(pristine), image);
    memcpy(meta, pristine, meta_len);
    signal(SIGALRM, on_alarm);
    if (!strcmp(argv[2], "expect")) {
        int result = run_expect(argc - 3, argv + 3);
        if (!result)
            puts("exFAT hostile-image expectations OK");
        return result;
    }
    if (!strcmp(argv[2], "fuzz"))
        return run_fuzz(argc > 3 ? (unsigned)atoi(argv[3]) : 3000);
    return 2;
}
