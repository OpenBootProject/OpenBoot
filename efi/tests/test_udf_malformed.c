// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "openboot_udf.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

struct overlay {
    FILE *file;
    int mode;
};

static int overlay_read(void *context, uint64_t offset, void *buffer, size_t size)
{
    struct overlay *overlay = context;
    if (fseek(overlay->file, (long)offset, SEEK_SET))
        return -1;
    if (fread(buffer, 1, size, overlay->file) != size)
        return -1;
    uint8_t *bytes = buffer;
    if (offset == 258ULL * 2048 && size == 2048) {
        if (overlay->mode == 1)
            memset(bytes + 264, 0, 4);
        if (overlay->mode == 2)
            memset(bytes + 264, 0xff, 4);
        if (overlay->mode == 3) {
            bytes[264] = 1;
            bytes[265] = bytes[266] = bytes[267] = 0;
        }
        if (overlay->mode == 4) {
            bytes[264] = 2;
            bytes[265] = bytes[266] = bytes[267] = 0;
        }
    }
    if (offset == 306ULL * 2048 && size == 2048 && overlay->mode == 5) {
        /* Root short_ad: start in the final partition block but span 4097 bytes. */
        bytes[232] = 0x01;
        bytes[233] = 0x10;
        bytes[234] = bytes[235] = 0;
        bytes[236] = 0xad;
        bytes[237] = 0x89;
        bytes[238] = 0x3f;
        bytes[239] = 0;
    }
    return 0;
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    for (int mode = 1; mode <= 5; mode++) {
        struct overlay overlay = {.file = fopen(argv[1], "rb"), .mode = mode};
        assert(overlay.file);
        struct openboot_udf fs;
        int result = openboot_udf_mount(&fs, &overlay, overlay_read);
        assert(result != 0);
        fclose(overlay.file);
    }
    puts("UDF malformed-map and extent-span tests OK");
    return 0;
}
