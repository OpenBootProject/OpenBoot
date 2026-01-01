/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* SHA-256 (FIPS 180-4), pure: no I/O, no globals, no allocation. Used by the slot parser (obslot.c). */

#ifndef SHA256_H
#define SHA256_H

#include "types.h"

#define SHA256_LEN 32u

struct sha256_ctx {
    u32 h[8];
    u64 total;
    u8 buf[64];
    u32 fill;
};

void sha256_init(struct sha256_ctx *c);
void sha256_update(struct sha256_ctx *c, const void *p, u64 n);
void sha256_final(struct sha256_ctx *c, u8 out[SHA256_LEN]);
void sha256(const void *p, u64 n, u8 out[SHA256_LEN]);

#endif
