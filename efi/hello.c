// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "efi.h"

static const EFI_GUID GOP_GUID = {
    0x9042a9de, 0x23dc, 0x4a38, {0x96, 0xfb, 0x7a, 0xde, 0xd0, 0x80, 0x51, 0x6a}};

__attribute__((target("branch-protection=bti"), noinline))
#ifdef OPENBOOT_BOOTKC
__attribute__((section(".boot_exec.openboot_efi_app"), visibility("hidden")))
#endif
EFI_STATUS EFIAPI efi_main(EFI_HANDLE image_handle, EFI_SYSTEM_TABLE *system_table)
{
    (void)image_handle;
    EFI_BOOT_SERVICES *services = system_table->BootServices;
    if (!services)
        return 50;

    EFI_MEMORY_DESCRIPTOR map;
    UINTN map_size = sizeof(map);
    UINTN map_key = 0;
    UINTN descriptor_size = 0;
    UINT32 descriptor_version = 0;
    if (services->GetMemoryMap(&map_size, &map, &map_key, &descriptor_size,
                               &descriptor_version) != EFI_SUCCESS)
        return 51;
    if (map_size != sizeof(map) || !map_key || descriptor_size != sizeof(map) ||
        descriptor_version != 1 || !map.NumberOfPages)
        return 52;

    void *pool = 0;
    if (services->AllocatePool(EfiBootServicesData, 32, &pool) != EFI_SUCCESS || !pool)
        return 53;
    for (UINTN index = 0; index < 32; index++)
        ((UINT8 *)pool)[index] = (UINT8)(index ^ 0xa5);
    if (services->FreePool(pool) != EFI_SUCCESS)
        return 54;

    UINT32 crc = 0;
    if (services->CalculateCrc32((void *)"123456789", 9, &crc) != EFI_SUCCESS ||
        crc != 0xcbf43926)
        return 55;

    EFI_GRAPHICS_OUTPUT_PROTOCOL *gop = 0;
    if (services->LocateProtocol((EFI_GUID *)&GOP_GUID, 0, (void **)&gop) != EFI_SUCCESS || !gop)
        return 56;
    EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *info = 0;
    UINTN info_size = sizeof(*info);
    if (gop->QueryMode(gop, 0, &info_size, &info) != EFI_SUCCESS || !info)
        return 57;
    UINTN valid = info_size == sizeof(*info) && info->HorizontalResolution && info->VerticalResolution;
    if (services->FreePool(info) != EFI_SUCCESS || !valid)
        return 57;
    EFI_GRAPHICS_OUTPUT_BLT_PIXEL green = {.Blue = 0, .Green = 255, .Red = 0, .Reserved = 0};
    if (gop->Blt(gop, &green, EfiBltVideoFill, 0, 0, 0, 0, 1, 1, 0) != EFI_SUCCESS)
        return 58;

    system_table->ConOut->OutputString(system_table->ConOut, u"OpenBoot EFI Hello World\r\n");
    return 42;
}
