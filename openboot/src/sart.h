/* SPDX-License-Identifier: MIT */
/* SPDX-FileCopyrightText: The Asahi Linux Contributors */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#ifndef SART_H
#define SART_H

#include "types.h"

typedef struct sart_dev sart_dev_t;

sart_dev_t *sart_init(const char *adt_path);
void sart_free(sart_dev_t *asc);

/* Reads only: entry index 0..15 as the version-specific decode of its registers (flags, physical address, size in bytes). */
void sart_read_entry(sart_dev_t *sart, int index, u8 *flags, void **paddr, size_t *size);

bool sart_add_allowed_region(sart_dev_t *sart, void *paddr, size_t sz);
bool sart_remove_allowed_region(sart_dev_t *sart, void *paddr, size_t sz);

#endif
