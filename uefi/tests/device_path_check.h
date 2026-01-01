// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
// Every device path an OpenBoot driver installs must be well formed: node
// lengths of at least 4 that stay inside the buffer, ending in End-Entire.
// DxeCore's IsDevicePathInstalled walks it with GetDevicePathSize (m2a-t7i).
#ifndef DEVICE_PATH_CHECK_H_
#define DEVICE_PATH_CHECK_H_

#include <assert.h>
#include <stddef.h>

#define DEVICE_PATH_GUID_DATA1  0x09576e91u  // gEfiDevicePathProtocolGuid

static size_t device_path_size(const void *Path, size_t Max)
{
    const unsigned char *p = Path;
    size_t off = 0;

    while (off + 4 <= Max) {
        size_t len = (size_t)p[off + 2] | ((size_t)p[off + 3] << 8);
        if (len < 4 || off + len > Max)
            return 0;
        if (p[off] == 0x7f && p[off + 1] == 0xff)
            return len == 4 ? off + len : 0;
        off += len;
    }
    return 0;
}

// The tests that include this must see the driver install at least one path.
static unsigned device_paths_checked;

static void check_device_path(const void *Path)
{
    assert(device_path_size(Path, 256) != 0);
    device_paths_checked++;
}

__attribute__((destructor)) static void device_paths_were_checked(void)
{
    assert(device_paths_checked != 0);
}

#endif
