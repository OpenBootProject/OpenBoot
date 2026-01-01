/* SPDX-License-Identifier: MIT */
/* SPDX-FileCopyrightText: The Asahi Linux Contributors */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#ifndef DART_H
#define DART_H

#include "types.h"

#define DART_PTR_ERR     BIT(63)
#define DART_IS_ERR(val) FIELD_GET(DART_PTR_ERR, val)

typedef struct dart_dev dart_dev_t;

enum dart_type_t {
    DART_T8020,
    DART_T8110,
    DART_T6000,
};

dart_dev_t *dart_init(uintptr_t base, u8 device, bool keep_pts, enum dart_type_t type);
dart_dev_t *dart_init_adt(const char *path, int instance, int device, bool keep_pts);
/* Resolve an iBoot-configured DART without any register/TLB write (plan 2026-11-15-pmp-m5b.md): NULL unless
 * translation is enabled for the sid and its TTBR is valid. The returned device is locked+kept. */
dart_dev_t *dart_adopt_adt(const char *path, int instance, int device);
void dart_enable_translation(dart_dev_t *dart);
void dart_lock_adt(const char *path, int instance);
dart_dev_t *dart_init_fdt(void *dt, u32 phandle, int device, bool keep_pts);
int dart_setup_pt_region(dart_dev_t *dart, const char *path, int device, u64 vm_base);
int dart_map(dart_dev_t *dart, uintptr_t iova, void *bfr, size_t len);
int dart_map_flags(dart_dev_t *dart, uintptr_t iova, void *bfr, size_t len, u32 flags);
void dart_unmap(dart_dev_t *dart, uintptr_t iova, size_t len);
void dart_free_l2(dart_dev_t *dart, uintptr_t iova);
void *dart_translate(dart_dev_t *dart, uintptr_t iova);
void *dart_translate_silent(dart_dev_t *dart, uintptr_t iova);
u64 dart_search(dart_dev_t *dart, void *paddr);
u64 dart_find_iova(dart_dev_t *dart, s64 start, size_t len);
void dart_shutdown(dart_dev_t *dart);
/* The 16 KiB translation tables of every DART initialised or mapped from now on come from [base, base + size) while an arena is set (NULL, 0 clears it), in order; an exhausted arena
 * falls back to the heap, and dart_table_fallbacks says how many tables did since it was set. */
void dart_table_arena(void *base, size_t size);
int dart_table_fallbacks(void);
u64 dart_vm_base(dart_dev_t *dart);

#endif
