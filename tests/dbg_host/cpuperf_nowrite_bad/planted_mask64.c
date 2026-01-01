// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Self-test fixture of check_cpuperf_nowrite.sh: this file must be rejected on its own. Never compiled. */
void planted(void)
{
    mask64(0x210e20020ULL, 0x1f, 6);
}
