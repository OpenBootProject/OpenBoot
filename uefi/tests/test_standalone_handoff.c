// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#define OPENBOOT_HANDOFF_STANDALONE
#include <OpenBootHandoff.h>

int main(void)
{
    OPENBOOT_UEFI_HANDOFF handoff = {0};
    handoff.Signature = OPENBOOT_UEFI_HANDOFF_SIGNATURE;
    handoff.Version = OPENBOOT_UEFI_HANDOFF_VERSION;
    handoff.HeaderSize = sizeof(handoff);
    handoff.TotalSize = sizeof(handoff);
    return handoff.HeaderSize == 320 && handoff.Signature == 0x313049464545424fULL ? 0 : 1;
}
