/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* cable_word.h: builder of the Apple VSE+1 "cable word" of the host router, plus the write decision.
 * Source: observed behaviour of the reference system (macOS) when it updates the cable parameters.
 * Labels: bit conditions PROVEN; bit NAMES INFERRED; cfg is the switch delegate's configuration word (origin UNKNOWN),
 * its origin is UNKNOWN; whether M5 link discovery needs the word at all is UNKNOWN, so the
 * caller treats the write as a branch, never a default. Nothing here writes VSE+0x15.
 * Pure C99, no globals, no MMIO, no waits: event driven (call after an HPM / cable-state change only).
 */
#ifndef TBCORE_CABLE_WORD_H
#define TBCORE_CABLE_WORD_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Word bits. Names INFERRED, conditions PROVEN. */
#define CW_PRESENT      (1u << 0)   /* isConnected */
#define CW_REVERSE      (1u << 1)   /* getPlugOrientation == 2 */
#define CW_ACTIVE       (1u << 2)   /* isCableActive */
#define CW_LSRX         (1u << 3)   /* active and getLinkTrainingMode == 1 (with bit 2: 0xc) */
#define CW_SPEED3       (1u << 4)   /* getCableSpeed == 3 (20 Gb/s) */
#define CW_LEGACY       (1u << 9)   /* isLegacyAdapter */
#define CW_CIOGEN12     (1u << 10)  /* getCIOGeneration in {1, 2} */
#define CW_SPEED4       (1u << 11)  /* getCableSpeed == 4; macOS-only, public sources do not know it */
#define CW_ASYM         (1u << 12)  /* isCableAsymmetric; macOS-only */

/* cfg (switch delegate configuration word): bits 31:30 are OR-ed into word bits 12:11 when connected; bit 12 skips the write. */
#define CW_CFG_SKIP_WRITE (1u << 12)
#define CW_CFG_FORCE_SHIFT 30

/* Cable state as the NHI side exposes it (IOThunderboltCableState getters, PROVEN). */
struct cable_state {
	int connected;       /* isConnected */
	int legacy;          /* isLegacyAdapter */
	int link_train_mode; /* getLinkTrainingMode: 1 or 2 */
	int cio_generation;  /* getCIOGeneration: 1, 2, 3 */
	int cable_speed;     /* getCableSpeed: 0, 2, 3, 4 (meaning of the values UNKNOWN) */
	int orientation;     /* getPlugOrientation: 0 none, 1, 2 (reverse) */
	int active;          /* isCableActive */
	int asymmetric;      /* isCableAsymmetric */
};

/* Build the word. Not connected: 0 (macOS writes 0 on unplug; cfg is ignored for the value). */
uint32_t cable_word_build(const struct cable_state *s, uint32_t cfg);

/* Fill a cable_state from a normalised HPM data word (hpm_decode.h N word). Mapping from:
 * speed/gen/lt/asym via hpm_cio_*, legacy = N17, active = N22, orientation via hpm_plug_orientation.
 * INFERRED: connected = CIO present (N16 or N17); the exact source of isConnected is not decoded. */
void cable_state_from_hpm(struct cable_state *s, uint32_t n);

enum cable_write_action {
	CW_ACT_SKIP_CFG = 0,   /* cfg bit 12 set: no write at all */
	CW_ACT_SKIP_SAME = 1,  /* read-back equals the word: no write */
	CW_ACT_WRITE = 2       /* write VSE+1 */
};

/* Write decision: skip when cfg bit 12; else read VSE+1 and write only if it differs from `word`.
 * `have_readback` 0 means the read failed or was not done: write. The caller does the read and
 * the (ops) write; the VSE is found by capability search (mask 0xffff00, value 0x500), not by offset. */
enum cable_write_action cable_word_plan(uint32_t word, uint32_t cfg, int have_readback, uint32_t readback);

#ifdef __cplusplus
}
#endif
#endif
