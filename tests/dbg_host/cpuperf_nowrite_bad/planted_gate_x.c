// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Self-test fixture of check_cpuperf_nowrite.sh: this file must be rejected on its own. Never compiled. */
#ifdef CPUPERF_PSC_WRITE_X
void planted(void)
{
    write64(0x210e20020ULL, 0);
}
#endif
