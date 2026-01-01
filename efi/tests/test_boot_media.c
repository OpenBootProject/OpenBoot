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

/*
 * usage: test_boot_media IMAGE BLOCK_SIZE EXPECT [PATH]
 *   EXPECT = none                        -> the scan must report NOT_FOUND
 *   EXPECT = PARTITION:KIND:MARKER       -> e.g. 2:exfat:LOADER-A ; PARTITION 0 = whole device,
 *                                           KIND fat32|exfat|ntfs|udf, MARKER = the boot file's
 *                                           leading bytes, read back through UEFI SimpleFileSystem
 * The device behind the scan is an aligned-only fake that refuses unaligned or oversized
 * transfers, like the real USB mass-storage layer, reached through openboot_block_reader.
 */

static FILE *image;
static unsigned long transfers, largest;

static int fake_device_read(void *context, uint64_t offset, void *buffer, size_t size)
{
    uint32_t block = *(uint32_t *)context;
    if (offset % block || size % block || !size || size > 16384) {
        fprintf(stderr, "device saw an illegal transfer: offset %llu size %zu\n",
                (unsigned long long)offset, size);
        return -6;
    }
    transfers++;
    if (size > largest)
        largest = size;
    if (fseeko(image, (off_t)offset, SEEK_SET))
        return -1;
    return fread(buffer, 1, size, image) == size ? 0 : -1;
}

static struct openboot_uefi_volume volume; /* large: static like on the target */
static struct openboot_media_reader reader;

int main(int argc, char **argv)
{
    CHECK(argc >= 4);
    image = fopen(argv[1], "rb");
    CHECK(image);
    uint32_t block = (uint32_t)atoi(argv[2]);
    CHECK(fseeko(image, 0, SEEK_END) == 0);
    uint64_t blocks = (uint64_t)ftello(image) / block;
    const char *path = argc > 4 ? argv[4] : "/EFI/BOOT/BOOTAA64.EFI";

    static uint8_t bounce[4096] __attribute__((aligned(64)));
    struct openboot_block_reader aligned = {&block, fake_device_read, block, 16384, bounce};

    struct openboot_media_boot info;
    int result = openboot_media_find_boot(&volume, &reader, &aligned, openboot_block_reader_read,
                                          block, blocks, path, &info);
    if (!strcmp(argv[3], "none")) {
        if (result != OPENBOOT_MEDIA_ERR_NOT_FOUND) {
            fprintf(stderr, "expected NOT_FOUND, got %d (partition %u)\n", result, info.partition);
            return 1;
        }
        puts("boot media scan OK (nothing found, as expected)");
        return 0;
    }
    if (result) {
        fprintf(stderr, "scan failed with %d, expected %s\n", result, argv[3]);
        return 1;
    }

    char expect[256];
    snprintf(expect, sizeof(expect), "%s", argv[3]);
    char *kind = strchr(expect, ':');
    CHECK(kind);
    *kind++ = 0;
    char *marker = strchr(kind, ':');
    CHECK(marker);
    *marker++ = 0;
    static const struct {
        const char *name;
        uint32_t kind;
    } kinds[] = {{"udf", OPENBOOT_UEFI_FS_UDF}, {"fat32", OPENBOOT_UEFI_FS_FAT32},
                 {"exfat", OPENBOOT_UEFI_FS_EXFAT}, {"ntfs", OPENBOOT_UEFI_FS_NTFS}};
    uint32_t want_kind = 0;
    for (unsigned i = 0; i < sizeof(kinds) / sizeof(kinds[0]); i++) {
        if (!strcmp(kinds[i].name, kind))
            want_kind = kinds[i].kind;
    }
    CHECK(want_kind);
    if (info.partition != (uint32_t)atoi(expect) || info.fs_kind != want_kind) {
        fprintf(stderr, "found partition %u kind %u, expected partition %s kind %s\n",
                info.partition, info.fs_kind, expect, kind);
        return 1;
    }

    struct openboot_media_description description;
    CHECK(openboot_media_describe(&volume, &info, &description) == 0);
    printf("volume=%s fs=%s layout=%s payload=%s\n",
           description.volume, description.fs, description.layout, description.payload);
    /* the partition's GUID, as the menu names the medium by it (zero: no GPT entry) */
    printf("esp=");
    for (int i = 0; i < 16; i++)
        printf("%02x", description.esp[i]);
    printf(" info=");
    for (int i = 0; i < 16; i++)
        printf("%02x", info.esp[i]);
    printf("\n");

    /* The mounted volume must serve the file through the UEFI protocols the PE image will use. */
    EFI_FILE_PROTOCOL *root = NULL, *boot = NULL;
    CHECK(volume.simple_fs.OpenVolume(&volume.simple_fs, &root) == EFI_SUCCESS);
    CHECK(root->Open(root, &boot, (CHAR16 *)u"EFI\\BOOT\\BOOTAA64.EFI", EFI_FILE_MODE_READ, 0) ==
              EFI_SUCCESS ||
          root->Open(root, &boot, (CHAR16 *)u"efi\\boot\\bootaa64.efi", EFI_FILE_MODE_READ, 0) ==
              EFI_SUCCESS);
    char text[64] = {0};
    UINTN size = strlen(marker);
    CHECK(size < sizeof(text));
    CHECK(boot->Read(boot, &size, text) == EFI_SUCCESS);
    if (size != strlen(marker) || memcmp(text, marker, size)) {
        fprintf(stderr, "boot file starts with \"%.*s\", expected \"%s\"\n", (int)size, text, marker);
        return 1;
    }
    CHECK(boot->Close(boot) == EFI_SUCCESS && root->Close(root) == EFI_SUCCESS);
    printf("boot media scan OK: partition %u, kind %s (%lu transfers, largest %lu bytes)\n",
           info.partition, kind, transfers, largest);
    return 0;
}
