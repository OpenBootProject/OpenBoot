/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#ifndef OPENBOOT_GPT_H
#define OPENBOOT_GPT_H

#include <stddef.h>
#include <stdint.h>

#define OPENBOOT_GPT_ERR_IO (-1)
#define OPENBOOT_GPT_ERR_FORMAT (-2)
#define OPENBOOT_GPT_ERR_NOT_FOUND (-3)
#define OPENBOOT_GPT_ERR_UNSUPPORTED (-4)
#define OPENBOOT_GPT_ERR_ARGUMENT (-5)

typedef int (*openboot_gpt_read_fn)(void *context, uint64_t offset, void *buffer, size_t size);

struct openboot_gpt {
    void *context;
    openboot_gpt_read_fn read;
    uint32_t bytes_per_sector;
    uint64_t last_lba;
    uint64_t entries_lba;
    uint32_t entry_count;
    uint32_t entry_size;
};

struct openboot_gpt_partition {
    uint8_t type_guid[16];
    uint8_t unique_guid[16];
    uint64_t first_lba;
    uint64_t last_lba;
    uint64_t attributes;
};

int openboot_gpt_mount(struct openboot_gpt *gpt, void *context, openboot_gpt_read_fn read,
                       uint32_t bytes_per_sector, uint64_t last_lba)
    __attribute__((visibility("hidden")));
/* Enumerate used entries in table order. *cursor starts at 0. Returns 0 with *partition filled,
 * NOT_FOUND when there are no more, FORMAT for a damaged entry (cursor advanced: call again). */
int openboot_gpt_next(struct openboot_gpt *gpt, uint32_t *cursor,
                      struct openboot_gpt_partition *partition)
    __attribute__((visibility("hidden")));
int openboot_gpt_find_type(struct openboot_gpt *gpt, const uint8_t type_guid[16],
                           struct openboot_gpt_partition *partition)
    __attribute__((visibility("hidden")));

#endif
