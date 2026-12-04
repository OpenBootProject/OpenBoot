// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* edk2_handoff_set_boot_esp: the ESP of the internal Windows is found in the window the install slot opens, which is decided after the handoff is built.
 * The record is written pending (INTERNAL, zero ESP) and patched here: filled with the ESP, or downgraded to AUTO when the window holds none, and the
 * handoff CRC sealed again. No ADT is needed: the handoff is assembled by hand (the producer test needs a runtime ADT and is skipped without one). */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <PiDxe.h>
#include <Library/OpenBootHandoffLib.h>
#include "../../openboot/src/edk2_handoff.h"

/* edk2_handoff.c reads the CPU and AIC data through these (the producer test has real ones); the boot-policy patch touches none of it. cpuspeed.c asks the generated device table: no chip data is needed */
int boot_cpu_idx;
UINT32 read32(UINT64 address)
{
    (VOID)address;
    return 0;
}
UINT64 smp_get_mpidr(int cpu)
{
    (VOID)cpu;
    return 0;
}
UINT64 smp_get_release_addr(int cpu)
{
    (VOID)cpu;
    return 0;
}
const void *devtable_find_chip(UINT32 chip_id)
{
    (VOID)chip_id;
    return NULL;
}

static UINT8 buf[512] __attribute__((aligned(8)));

static OPENBOOT_BOOTPOLICY_EXTENSION *build(UINT32 target, BOOLEAN loader)
{
    OPENBOOT_UEFI_HANDOFF *core = (VOID *)buf;
    OPENBOOT_EXTENSION_HEADER *other = (VOID *)(buf + sizeof(*core));
    OPENBOOT_BOOTPOLICY_EXTENSION *policy = (VOID *)((UINT8 *)other + 16);

    memset(buf, 0, sizeof buf);
    other->Type = 99; /* an unrelated record in front: the walk skips it by its size */
    other->Size = 16;
    policy->Header.Type = OPENBOOT_EXT_BOOTPOLICY;
    policy->Header.Size = sizeof(*policy);
    policy->Version = OPENBOOT_BOOTPOLICY_VERSION;
    policy->Target = target;
    if (loader) {
        policy->Flags = OPENBOOT_BOOTPOLICY_F_LOADER;
        strcpy((char *)policy->LoaderPath, "\\EFI\\BOOT\\BOOTAA64.EFI");
    }
    core->TotalSize = (UINT32)(sizeof(*core) + 16 + sizeof(*policy));
    return policy;
}

int main(void)
{
    static const UINT8 esp[16] = {0x02, 0xeb, 0x4d, 0x18, 0x9c, 0x55, 0xf4, 0x4f, 0x94, 0x51, 0xdc, 0x8e, 0x64, 0x5c, 0xad, 0x76};
    static const UINT8 zero[16];
    OPENBOOT_UEFI_HANDOFF *core = (VOID *)buf;
    OPENBOOT_BOOTPOLICY_EXTENSION *policy;
    UINT32 crc;

    /* pending INTERNAL: filled, the CRC changes */
    policy = build(OPENBOOT_BOOT_TARGET_INTERNAL, FALSE);
    crc = core->HandoffCrc32;
    assert(edk2_handoff_set_boot_esp(buf, esp));
    assert(memcmp(&policy->EspGuid, esp, 16) == 0 && policy->Target == OPENBOOT_BOOT_TARGET_INTERNAL);
    assert(core->HandoffCrc32 != crc);
    crc = core->HandoffCrc32;
    assert(!edk2_handoff_set_boot_esp(buf, esp)); /* no longer pending: refused, nothing changes */
    assert(core->HandoffCrc32 == crc && memcmp(&policy->EspGuid, esp, 16) == 0);

    /* no ESP in the window (NULL or all zero): AUTO, the loader path (it needs a named volume) dropped */
    for (int variant = 0; variant < 2; variant++) {
        policy = build(OPENBOOT_BOOT_TARGET_INTERNAL, TRUE);
        assert(edk2_handoff_set_boot_esp(buf, variant ? zero : NULL));
        assert(policy->Target == OPENBOOT_BOOT_TARGET_AUTO && policy->Flags == 0 && policy->LoaderPath[0] == 0 && memcmp(&policy->EspGuid, zero, 16) == 0);
    }

    /* other targets and a record with an ESP are not pending */
    policy = build(OPENBOOT_BOOT_TARGET_REMOVABLE, FALSE);
    assert(!edk2_handoff_set_boot_esp(buf, esp));
    policy = build(OPENBOOT_BOOT_TARGET_INTERNAL, FALSE);
    memcpy(&policy->EspGuid, esp, 16);
    assert(!edk2_handoff_set_boot_esp(buf, esp));

    /* no record, a bad size, a bad total */
    policy = build(OPENBOOT_BOOT_TARGET_INTERNAL, FALSE);
    policy->Header.Type = 98;
    assert(!edk2_handoff_set_boot_esp(buf, esp));
    policy = build(OPENBOOT_BOOT_TARGET_INTERNAL, FALSE);
    policy->Header.Size = 4;
    assert(!edk2_handoff_set_boot_esp(buf, esp));
    build(OPENBOOT_BOOT_TARGET_INTERNAL, FALSE);
    core->TotalSize = 4;
    assert(!edk2_handoff_set_boot_esp(buf, esp));
    assert(!edk2_handoff_set_boot_esp(NULL, esp));
    printf("test_handoff_bootesp: PASS\n");
    return 0;
}
