/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The built-in trackpad's firmware image: generated into build/ui_mtfw_blob.c from MTFW_PLIST (tools/ui/gen_mtfw_blob.py), or the
 * zero-length stub ui_mtfw_stub.c with MTFW_NONE=1. crc32 and sha256 cover the first ui_mtfw_blob_len bytes; the array is padded to 8. */
#ifndef UI_MTFW_H
#define UI_MTFW_H
#include "types.h"
extern const u32 ui_mtfw_blob_len __attribute__((visibility("hidden")));
extern const u32 ui_mtfw_blob_crc32 __attribute__((visibility("hidden")));
extern const char ui_mtfw_blob_sha256[65] __attribute__((visibility("hidden")));
extern const u8 ui_mtfw_blob[] __attribute__((visibility("hidden")));
#endif
