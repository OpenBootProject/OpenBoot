/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#ifndef EL2_DIAG_H
#define EL2_DIAG_H

#include "types.h"

#define EL2_DIAG_MAGIC 0x454c324449414731ULL

enum el2_diag_stage {
    EL2_DIAG_MAIN = 1,
    EL2_DIAG_MMU,
    EL2_DIAG_SMP_BEGIN,
    EL2_DIAG_CPU_START,
    EL2_DIAG_CPU_STARTED,
    EL2_DIAG_CPU_START_FAILED,
    EL2_DIAG_SMP_DONE,
    EL2_DIAG_UI_BEGIN,
    EL2_DIAG_UI_DONE,
    EL2_DIAG_PROXY,
    EL2_DIAG_HEARTBEAT,
    EL2_DIAG_STOP_BEGIN,
    EL2_DIAG_STOP_ACK,
    EL2_DIAG_STOPPED,
    EL2_DIAG_STOP_FAILED,
    EL2_DIAG_NEXT_BEGIN,
    EL2_DIAG_NEXT_STOPPED,
    EL2_DIAG_NEXT_SHUTDOWN,
    EL2_DIAG_NEXT_VECTOR,
};

void el2_diag_init(void);
void el2_diag_mark(u32 stage, u64 arg, u64 aux);
void *el2_diag_addr(void);

#endif
