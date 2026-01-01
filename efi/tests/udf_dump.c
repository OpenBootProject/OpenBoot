// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "openboot_udf.h"

#include <stdint.h>
#include <stdio.h>

static int file_read(void *context, uint64_t offset, void *buffer, size_t size)
{
    FILE *file = context;
    if (fseek(file, (long)offset, SEEK_SET))
        return -1;
    return fread(buffer, 1, size, file) == size ? 0 : -1;
}

int main(int argc, char **argv)
{
    if (argc != 3)
        return 2;
    FILE *file = fopen(argv[1], "rb");
    if (!file)
        return 3;
    struct openboot_udf fs;
    if (openboot_udf_mount(&fs, file, file_read))
        return 4;
    struct openboot_udf_file input;
    if (openboot_udf_lookup(&fs, argv[2], &input))
        return 5;

    uint8_t buffer[1024 * 1024];
    uint64_t offset = 0;
    while (offset < input.information_length) {
        uint64_t remaining = input.information_length - offset;
        size_t chunk = remaining > sizeof(buffer) ? sizeof(buffer) : (size_t)remaining;
        int got = openboot_udf_read(&fs, &input, offset, buffer, chunk);
        if (got <= 0)
            return 6;
        if (fwrite(buffer, 1, (size_t)got, stdout) != (size_t)got)
            return 7;
        offset += (uint64_t)got;
    }
    fclose(file);
    return 0;
}
