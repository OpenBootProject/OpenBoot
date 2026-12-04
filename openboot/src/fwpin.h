/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The N1 firmware pin (installer plan 5.2): the measured slot (version 2) names the one file the module may boot from, by length and sha256, and the ESP it lives on.
 * Pure: no I/O, no globals, no allocation. The caller hashes the bytes it will really hand to the module (wlan_boot.c: the EL2-held copy, never the guest's pages).
 *
 * fwpin_check: 0 when the slot pins an N1 file and buf[0..len) is exactly it. Otherwise a nonzero code and *why, in this order:
 *   "no-slot"  s is NULL (no authoritative slot: empty, bad, or a sideloaded image without a parent slot)
 *   "no-pin"   the slot is version 1 or has n1_size 0: nothing says which firmware is allowed
 *   "size"     len != n1_size
 *   "sha256"   the sha256 of the len bytes differs from n1_sha256
 * fwpin_esp: 0 when nothing contradicts the slot's ESP: win_esp is NULL (no window opened: the lookup by the slot's esp_guid stands alone) or equals s->esp_guid;
 *   "esp" when a window opened on another ESP than the slot's. A slot without a pin passes (there is nothing to look up). */
#ifndef FWPIN_H
#define FWPIN_H

#include "types.h"
#include "obslot.h"

enum fwpin_rc { FWPIN_OK, FWPIN_NO_SLOT, FWPIN_NO_PIN, FWPIN_SIZE, FWPIN_SHA256, FWPIN_ESP };

int fwpin_check(const struct obslot_view *s, const u8 *buf, u64 len, const char **why);
int fwpin_esp(const struct obslot_view *s, const u8 *win_esp, const char **why);

/* The file name part of the pin, as the ESP stores it: "n1-" + the first 8 bytes of n1_sha256 as 16 lower-case hex digits + ".bin" (24 bytes with the NUL). false without a pin. */
#define FWPIN_NAME_MAX 24u
bool fwpin_name(const struct obslot_view *s, char out[FWPIN_NAME_MAX]);

#endif
