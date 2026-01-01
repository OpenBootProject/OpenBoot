/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Empty trackpad firmware image, linked only with MTFW_NONE=1 (an image without the trackpad). Length 0 = the trackpad bring-up is
 * skipped. The default build links the generated build/ui_mtfw_blob.c instead and fails when the firmware plist is missing. */
#include "ui_mtfw.h"
__attribute__((visibility("hidden"))) const u32 ui_mtfw_blob_len = 0;
__attribute__((visibility("hidden"))) const u32 ui_mtfw_blob_crc32 = 0;
__attribute__((visibility("hidden"))) const char ui_mtfw_blob_sha256[65] = "none";
__attribute__((visibility("hidden"))) const u8 ui_mtfw_blob[8] = {0};
