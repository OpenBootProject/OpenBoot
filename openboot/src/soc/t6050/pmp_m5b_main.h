/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* `pmp-m5b` main-core half (plan 2026-11-15-pmp-m5b.md, design stage M5B): the DART adoption, the RTKit boot and the
 * post-RUN witnesses run on the main core through the debug mailbox (DBG_CMD_PMP_M5B_START), because the debug core
 * may reference no ASC/RTKit/DART/IOVA code (check_boundary.sh). The debug core has already validated the M5A layout,
 * stored at most the two bootargs tags and taken the one-attempt latch when it posts the request; this function only
 * ever runs once per boot and never re-drives RUN: rtkit_boot_bounded is the sole RUN writer, a timeout or crash
 * leaves the factual partial text and nothing retries, stops or chainloads. The IO seams are injected (rd32/wait) so
 * the unit is host-testable; the firmware binding passes raw read32 and mdelay. */

#ifndef PMP_M5B_MAIN_H
#define PMP_M5B_MAIN_H

#include <stddef.h>

#include "types.h"

#include "asc.h"
#include "dart.h"
#include "iova.h"
#include "rtkit.h"

/* The 10 s outer bound of the design on the whole rtkit_boot_bounded handshake. */
#define PMP_M5B_BOOT_TIMEOUT_US 10000000ULL
/* The post-RUN witnesses: CPU_CONTROL RUN bit4, PMP-STATUS and DVFS-STATE value/meta, twice this many ms apart. */
#define PMP_M5B_CPU_CONTROL_PA 0x284e00044ULL
#define PMP_M5B_PTD_PMP_STATUS_PA 0x284240010ULL
#define PMP_M5B_PTD_DVFS_STATE_PA 0x284240080ULL
#define PMP_M5B_PTD_SAMPLE_MS 2000u
/* read-only diagnosis: ASC CPU_STATUS and the dart-pmp0 (t8110) ERROR register; the fault address is at +0x70/+0x74 */
#define PMP_M5B_CPU_STATUS_PA 0x284e00048ULL
#define PMP_M5B_DART_ERROR_PA 0x2841a0100ULL

typedef u32 (*pmp_m5b_rd32)(void *ctx, u64 pa);
typedef void (*pmp_m5b_wait)(void *ctx, u32 ms);

/* The devices a successful boot hands to its caller (M5C1 starts endpoint 0x20 over them). */
struct pmp_m5b_devs {
    rtkit_dev_t *rtk;
    dart_dev_t *dart;
    iova_domain_t *iovad;
    asc_dev_t *asc;
};

/* The shared preparation: no-write dart-pmp0 adoption, the IOVA domain, the ASC and the RTKit session with
 * rtkit_boot_bounded as the sole RUN. The reply lines carry the `name` prefix ("pmp-m5b" or "pmp-m5c"). false when
 * a phase failed, with the factual partial line already in text. */
bool pmp_m5b_boot(char *text, size_t cap, struct pmp_m5b_devs *devs, const char *name, size_t *used);

/* Formats the whole main-core reply into text (at most cap bytes, NUL-terminated, newline-bounded). rd may be NULL
 * (the witness reads are skipped); wait may be NULL (no delay between the two PTD samples). Always returns 0: every
 * failure is a factual partial line in the text, not an error status. */
int pmp_m5b_main_run(char *text, size_t cap, pmp_m5b_rd32 rd, pmp_m5b_wait wait, void *ctx);

#endif
