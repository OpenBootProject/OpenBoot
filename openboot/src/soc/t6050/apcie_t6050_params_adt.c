// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Firmware-side property source of apcie_t6050_params (plan WU5-13): the callback over the live ADT. Not part of the host test (the
 * pure reader is); compiled only where the bring-up (WU5-2/WU5-6) links it. */
#include "apcie_t6050_params.h"
#include "adt.h"

static const void *adt_getprop_cb(void *ctx, const char *node_path, const char *name, u32 *len)
{
    const void *adt = ctx;
    int off = adt_path_offset(adt, node_path);
    if (off < 0)
        return NULL;
    return adt_getprop(adt, off, name, len);
}

void apcie_t6050_params_ops_adt(struct apcie_prop_ops *ops, const void *adt)
{
    ops->getprop = adt_getprop_cb;
    ops->ctx = (void *)adt;
}
