/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "el2_diag.h"
#include "memory.h"
#include "utils.h"
#include "xnuboot.h"

struct el2_diag_record {
    u64 magic;
    u64 stage;
    u64 arg;
    u64 aux;
    u64 pad[4];
};

static struct el2_diag_record *record;

void el2_diag_init(void)
{
    if (sptm_boot || record)
        return;
    record = (void *)top_of_memory_alloc(SZ_16K);
    memset64(record, 0, 0x100);
    record->magic = EL2_DIAG_MAGIC;
    dc_civac_range(record, sizeof(*record));
    sysop("dsb sy");
    printf("EL2 diagnostic record: %p\n", record);
}

void el2_diag_mark(u32 stage, u64 arg, u64 aux)
{
    if (!record)
        return;
    record->stage = stage;
    record->arg = arg;
    record->aux = aux;
    dc_civac_range(record, sizeof(*record));
    sysop("dsb sy");
}

void *el2_diag_addr(void)
{
    return record;
}
