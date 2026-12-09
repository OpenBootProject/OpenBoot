// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
// Link stubs for the host test of OpenBootTbAcpiDxe: pool allocation with a leak counter; the entry point is compiled but never called (it
// needs boot services and the handoff).
#include <stdlib.h>
#include <string.h>
#include <Uefi.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/OpenBootHandoffLib.h>

int tbacpi_shim_pools;   // pools allocated and not yet freed

VOID *EFIAPI AllocateCopyPool(UINTN Size, CONST VOID *Buffer)
{
    VOID *p = malloc(Size);
    if (p != NULL) {
        memcpy(p, Buffer, Size);
        tbacpi_shim_pools++;
    }
    return p;
}

VOID EFIAPI FreePool(IN VOID *Buffer)
{
    tbacpi_shim_pools--;
    free(Buffer);
}

EFI_BOOT_SERVICES *gBS;
EFI_GUID gEfiAcpiTableProtocolGuid;

CONST OPENBOOT_UEFI_HANDOFF *EFIAPI OpenBootHandoffGet(VOID)
{
    return NULL;
}

CONST VOID *EFIAPI OpenBootHandoffFindExtension(IN CONST OPENBOOT_UEFI_HANDOFF *Handoff, IN UINT32 Type)
{
    return NULL;
}
