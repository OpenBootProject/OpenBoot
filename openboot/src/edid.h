/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#ifndef EDID_H
#define EDID_H

#include <stdbool.h>
#include <stdint.h>

#define EDID_SIZE               128U
#define EDID_PPI_FALLBACK_MILLI 254600U

// Round-half-up of value x 1000 for an IEEE-754 single in [1.0, 65536.0).
// 0 for zero, negative, denormal, Inf/NaN and anything out of range.
uint32_t edid_f32_to_milli(uint32_t bits);

// Physical size in millimetres / centimetres of `pixels` at `milli_ppi`
// (1000 x pixels per inch), rounded to nearest. 0 when milli_ppi is 0.
uint32_t edid_mm(uint32_t pixels, uint32_t milli_ppi);
uint32_t edid_cm(uint32_t pixels, uint32_t milli_ppi);

// Build a 128-byte EDID 1.4 base block (one native DTD, name "OpenBoot", no
// extension). False, with `out` untouched, when the geometry cannot be encoded.
bool edid_build(uint8_t out[EDID_SIZE], uint32_t width, uint32_t height, uint32_t milli_ppi);

#endif
