/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* hpm_decode.h: pure decode of the HPM Data Status (reg 0x5f) and Status (reg 0x1a) words.
 * Source of every rule: observed behaviour of the reference system (macOS): setDataStatus and the hand-off.
 * Pure C99, no globals, no MMIO, no allocation: safe in EL2, in the KMDF driver and in host tests.
 * Event driven: callers decode a word they already read after an HPM event; nothing here waits.
 */
#ifndef TBCORE_HPM_DECODE_H
#define TBCORE_HPM_DECODE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Raw Data Status (0x5f) bit names. table, "source" column. */
#define HPM_R_CONNECTED       (1u << 0)  /* R0: data connection (-> N0) */
#define HPM_R_FLIPPED         (1u << 1)  /* R1: orientation flipped (-> N1) */
#define HPM_R_USB2            (1u << 4)  /* R4: USB2 (N4 = R4 | R5) */
#define HPM_R_USB3            (1u << 5)  /* R5: USB3 (-> N5, also N4) */
#define HPM_R_UFP             (1u << 7)  /* R7: UFP, M5 is the device (-> N7) */
#define HPM_R_DP              (1u << 8)  /* R8: DP connection (-> N8) */
#define HPM_R_DP_SINK         (1u << 9)  /* R9: DP sink (N9 = R9 only when R8, else stale) */
#define HPM_R_HPD_IRQ         (1u << 14) /* R14: HPD IRQ (sticky into N13) */
#define HPM_R_HPD_LEVEL       (1u << 15) /* R15: HPD level (-> N15) */
#define HPM_R_TBT             (1u << 16) /* R16: TBT3 connection (-> N16, N17 with R17, N20) */
#define HPM_R_TBT_LEGACY      (1u << 17) /* R17: with R16 gives N17 legacy TBT adapter */
#define HPM_R_OPTICAL         (1u << 18) /* R18: optical cable (-> N18) */
#define HPM_R_DP_OVERDRIVE    (1u << 19) /* R19: DP overdrive active (-> N19) */
#define HPM_R_LINK_TRAIN      (1u << 20) /* R20: link-training mode (N20 = R20 | R23) */
#define HPM_R_ACTIVE_CABLE    (1u << 22) /* R22: active cable (-> N22) */
#define HPM_R_USB4            (1u << 23) /* R23: USB4 connection (-> N23, also N16, N20) */
#define HPM_R_ASYM            (1u << 30) /* R30: AsymmetricModeSupportedBit (-> N30) */

/* Normalised word N (HPM interface state) bit names. */
#define HPM_N_CONNECTED       (1u << 0)
#define HPM_N_FLIPPED         (1u << 1)
#define HPM_N_USB2            (1u << 4)
#define HPM_N_USB3            (1u << 5)
#define HPM_N_UFP             (1u << 7)
#define HPM_N_DP              (1u << 8)
#define HPM_N_DP_SINK         (1u << 9)
#define HPM_N_HPD_IRQ         (1u << 13)
#define HPM_N_HPD_LEVEL       (1u << 15)
#define HPM_N_CIO             (1u << 16) /* CIO (TBT or USB4) transport = R16 | R23 */
#define HPM_N_LEGACY_TBT      (1u << 17) /* R16 & R17 */
#define HPM_N_OPTICAL         (1u << 18)
#define HPM_N_DP_OVERDRIVE    (1u << 19)
#define HPM_N_LINK_TRAIN      (1u << 20) /* R20 | R23 */
#define HPM_N_ACTIVE_CABLE    (1u << 22)
#define HPM_N_USB4            (1u << 23)
#define HPM_N_ASYM            (1u << 30)
/* Fields: DP pin assignment N11:10, cable speed N27:25, cable generation N29:28. */
#define HPM_N_DP_PIN_SHIFT    10
#define HPM_N_CABLE_SPD_SHIFT 25
#define HPM_N_CABLE_GEN_SHIFT 28

/* Bits macOS never takes from R: N bits 2, 3, 12, 14, 21, 24, 31 are old value kept or masked.
 * The decoder leaves them 0 (UNKNOWN whether old value or masked; unused by macOS). */

/* Normalise a raw 0x5f word. `old_n` is the previous normalised word: it supplies the two
 * stateful bits, N9 (kept when R8 is clear) and N13 (sticky HPD IRQ, old | R14). */
uint32_t hpm_data_status_normalise(uint32_t raw, uint32_t old_n);

/* Transports, in the order macOS processModeFlags configures them:
 * USB3, USB2, DP, CIO (N16 or N17). */
enum hpm_transport {
	HPM_TR_USB3 = 0,
	HPM_TR_USB2 = 1,
	HPM_TR_DP = 2,
	HPM_TR_CIO = 3,
	HPM_TR_COUNT = 4
};
#define HPM_TR_MASK(t) (1u << (t))

/* Mask of present transports (bit per enum hpm_transport). CIO is present when N16 or N17. */
uint32_t hpm_transport_mask(uint32_t n);

/* configureTBTPortObject results; only meaningful when hpm_cio_present. */
int hpm_cio_present(uint32_t n);        /* N & 0x30000 (N16 or N17) */
int hpm_cio_generation(uint32_t n);     /* 1 if N17, else 3 if N23, else 2 (legacy TBT / USB4 / TBT3) */
int hpm_cio_link_training_mode(uint32_t n); /* 2 if N20 else 1 */
int hpm_cio_cable_speed(uint32_t n);    /* N27:25 if 2, 3 or 4 else 0; meaning of the value UNKNOWN */
int hpm_cio_cable_generation(uint32_t n); /* N29:28: 0 -> 1, 1 -> 2, else 0 */
int hpm_cio_asym_supported(uint32_t n); /* N30 */

/* Plug orientation: 0 no plug, 2 when
 * N1 set, 1 otherwise. INFERRED: "N1" is bit 1 of the normalised data word. */
int hpm_plug_orientation(uint32_t n);

/* Status (0x1a) one-byte decode, HPMType1Status. */
#define HPM_S_PLUG      (1u << 0) /* = R0 */
#define HPM_S_NOT_RA    (1u << 1) /* (R & 0xe) != 8: connection state is not "Ra only" */
#define HPM_S_SOURCE    (1u << 2) /* = R5 */
#define HPM_S_DFP       (1u << 3) /* = R6 */
#define HPM_S_R27       (1u << 6) /* = R27 */
#define HPM_S_R10R9_SHIFT 4       /* bits 5:4 = R10:9 */
uint32_t hpm_status_normalise(uint32_t raw_status);

#ifdef __cplusplus
}
#endif
#endif /* TBCORE_HPM_DECODE_H */
