/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * Gadget descriptors: const data, high speed. Two sets: the OBLink CDC-ACM set (1209:316d, tools/oblink/PROTOCOL.md; used when OBLINK is set) and the legacy Apple-KIS set (05ac:1881).
 */

#ifndef DBG_DESC_H
#define DBG_DESC_H

#include "types.h"

extern const u8 dbg_desc_device[18];
extern const u8 dbg_desc_config[39];

/* Device (1), configuration (2), string (3) and device qualifier (6) for GET_DESCRIPTOR, with its
 * length in *len. The language ID is ignored. NULL for anything else (the caller stalls); *len is
 * then untouched. */
const u8 *dbg_desc_get(u8 type, u8 index, u16 *len);

#endif
