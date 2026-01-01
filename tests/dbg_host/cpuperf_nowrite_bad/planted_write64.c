// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Self-test fixture of check_cpuperf_nowrite.sh rule 1b: an unguarded write64 must be rejected. Never compiled. */
void planted(void)
{
    write64(0x210e20020ULL, 0);
}
