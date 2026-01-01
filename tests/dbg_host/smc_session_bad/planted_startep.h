// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Fixture for check_smc_session.sh (self-test of W2): a START_EP word that differs from the trackpad AFE path's
 * `(5ULL << 52) | (0x20ULL << 32) | 2` (ui_mtp_probe.c). Not compiled. */
#define SMC_SESS_W_START_EP20 ((5ULL << 52) | (0x20ULL << 32) | 3)
