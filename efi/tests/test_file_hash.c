// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#define _POSIX_C_SOURCE 200809L
#include <sys/types.h>

#include "openboot_boot_media.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * usage: test_file_hash DISK BLOCK_SIZE PATH...
 * Finds the boot volume exactly like the loader (openboot_media_find_boot) and prints
 * "PATH SIZE SHA256" for every PATH, read through the UEFI File protocol in 1 MiB requests --
 * the way a PE image streams boot.wim. Compare the digests between different media/filesystems.
 */

static FILE *image;
static unsigned long transfers;
static FILE *read_log; /* READ_LOG=file: append "offset size" of every device transfer (used by
                          the flash tooling to fetch exactly what the loader reads) */

static int device(void *context, uint64_t offset, void *buffer, size_t size)
{
    uint32_t block = *(uint32_t *)context;
    if (offset % block || size % block || !size || size > 16384)
        return -6;
    transfers++;
    if (read_log)
        fprintf(read_log, "%llu %zu\n", (unsigned long long)offset, size);
    if (fseeko(image, (off_t)offset, SEEK_SET))
        return -1;
    return fread(buffer, 1, size, image) == size ? 0 : -1;
}

/* --- SHA-256 (FIPS 180-4), straightforward --- */
struct sha {
    uint32_t h[8];
    uint64_t length;
    uint8_t block[64];
    unsigned used;
};

static uint32_t ror(uint32_t x, unsigned n)
{
    return (x >> n) | (x << (32 - n));
}

static void sha_block(struct sha *s, const uint8_t *p)
{
    static const uint32_t k[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4,
        0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe,
        0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f,
        0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
        0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc,
        0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
        0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116,
        0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7,
        0xc67178f2};
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 |
               p[4 * i + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ror(w[i - 15], 7) ^ ror(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ror(w[i - 2], 17) ^ ror(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3], e = s->h[4], f = s->h[5],
             g = s->h[6], h = s->h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = h + (ror(e, 6) ^ ror(e, 11) ^ ror(e, 25)) + ((e & f) ^ (~e & g)) + k[i] + w[i];
        uint32_t t2 = (ror(a, 2) ^ ror(a, 13) ^ ror(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    s->h[0] += a; s->h[1] += b; s->h[2] += c; s->h[3] += d;
    s->h[4] += e; s->h[5] += f; s->h[6] += g; s->h[7] += h;
}

static void sha_init(struct sha *s)
{
    static const uint32_t init[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                     0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    memcpy(s->h, init, sizeof(init));
    s->length = 0;
    s->used = 0;
}

static void sha_update(struct sha *s, const uint8_t *data, size_t size)
{
    s->length += size;
    while (size) {
        size_t take = 64 - s->used < size ? 64 - s->used : size;
        memcpy(s->block + s->used, data, take);
        s->used += (unsigned)take;
        data += take;
        size -= take;
        if (s->used == 64) {
            sha_block(s, s->block);
            s->used = 0;
        }
    }
}

static void sha_final(struct sha *s, char out[65])
{
    uint64_t bits = s->length * 8;
    uint8_t pad = 0x80;
    sha_update(s, &pad, 1);
    pad = 0;
    while (s->used != 56)
        sha_update(s, &pad, 1);
    uint8_t tail[8];
    for (int i = 0; i < 8; i++)
        tail[i] = (uint8_t)(bits >> (56 - 8 * i));
    sha_update(s, tail, 8);
    for (int i = 0; i < 8; i++)
        snprintf(out + 8 * i, 9, "%08x", s->h[i]);
}

static struct openboot_uefi_volume volume;
static struct openboot_media_reader reader;
static uint8_t chunk[1 << 20];

int main(int argc, char **argv)
{
    if (argc < 4)
        return 2;
    image = fopen(argv[1], "rb");
    if (!image)
        return 2;
    uint32_t block = (uint32_t)atoi(argv[2]);
    const char *log_path = getenv("READ_LOG");
    if (log_path)
        read_log = fopen(log_path, "w");
    fseeko(image, 0, SEEK_END);
    uint64_t blocks = (uint64_t)ftello(image) / block;
    static uint8_t bounce[4096] __attribute__((aligned(64)));
    struct openboot_block_reader aligned = {&block, device, block, 16384, bounce};
    struct openboot_media_boot info;
    int result = openboot_media_find_boot(&volume, &reader, &aligned, openboot_block_reader_read,
                                          block, blocks, "/EFI/BOOT/BOOTAA64.EFI", &info);
    if (result) {
        fprintf(stderr, "no boot volume: %d\n", result);
        if (read_log)
            fclose(read_log);
        return 1;
    }
    printf("volume partition=%u kind=%u\n", info.partition, info.fs_kind);
    EFI_FILE_PROTOCOL *root = NULL;
    if (volume.simple_fs.OpenVolume(&volume.simple_fs, &root) != EFI_SUCCESS)
        return 1;
    for (int i = 3; i < argc; i++) {
        CHAR16 name[256];
        size_t length = strlen(argv[i]);
        if (length >= 255)
            return 2;
        for (size_t j = 0; j <= length; j++)
            name[j] = (CHAR16)(argv[i][j] == '/' ? '\\' : argv[i][j]);
        EFI_FILE_PROTOCOL *file = NULL;
        if (root->Open(root, &file, name, EFI_FILE_MODE_READ, 0) != EFI_SUCCESS) {
            fprintf(stderr, "open %s failed\n", argv[i]);
            return 1;
        }
        struct sha sha;
        sha_init(&sha);
        uint64_t total = 0;
        for (;;) {
            UINTN size = sizeof(chunk);
            if (file->Read(file, &size, chunk) != EFI_SUCCESS) {
                fprintf(stderr, "read %s failed at %llu\n", argv[i], (unsigned long long)total);
                return 1;
            }
            if (!size)
                break;
            sha_update(&sha, chunk, size);
            total += size;
        }
        char hex[65];
        sha_final(&sha, hex);
        printf("%s %llu %s\n", argv[i], (unsigned long long)total, hex);
        file->Close(file);
    }
    root->Close(root);
    if (read_log)
        fclose(read_log);
    fprintf(stderr, "device transfers: %lu\n", transfers);
    return 0;
}
