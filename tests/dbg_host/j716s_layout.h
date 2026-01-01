// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The M5 Pro values of the early fixed regions, as they were literals in the firmware before device-config phase 0 moved them to
 * devlayout.c (rule A) and the package header. The firmware no longer holds them: they are the REFERENCE the derived values are compared
 * against (test_devlayout.c, test_fdpkg.c), the initial layout of every host test (dbg_test_main.c) and the numbers
 * check_image_layout.sh checks the installed object against. Test data only. */
#ifndef M5_LAYOUT_H
#define M5_LAYOUT_H

#define M5_LIFELINE_LOG_BASE 0x10023500000ULL /* was lifeline.h LIFELINE_LOG_BASE */
#define M5_DBG_REGION_BASE   0x10023000000ULL /* was dbg_region.h DBG_REGION_BASE */
#define M5_ISLAND_ANCHOR     0x10024000000ULL /* the end of the load island region-id-45; was the ob_layout fallback anchor */
#define M5_FD_BASE_DEFAULT   0x10110000000ULL /* uefi_launch.h UEFI_FD_BASE_DEFAULT, the fallback when no package header exists; was fd_embed.h FD_EMBED_BASE */

#define M5_DRAM_BASE         0x10000000000ULL /* was el2_stage2.h EL2_S2_DRAM_BASE; the same number as /chosen dram-base */
#define M5_DRAM_END          0x10C00000000ULL /* was el2_stage2.h EL2_S2_DRAM_END and heap_holes.h UEFI_RAM_END; /chosen dram-base + dram-size */
#define M5_L2_TABLES         (M5_DRAM_END >> 30) /* was EL2_S2_L2_TABLES: the old static table count, now a lower bound of EL2_S2_L2_TABLES */

#endif
