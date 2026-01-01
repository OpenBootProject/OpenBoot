// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
// OpenBootGopDxe installs GOP with a well-formed device path (m2a-t7i: a lone
// AcpiAdr node with no End node tripped Handle.c(279) in IsDevicePathInstalled).
#include <assert.h>
#include "device_path_check.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <PiDxe.h>
#include <Library/FrameBufferBltLib.h>
#include <Library/OpenBootHandoffLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/EdidActive.h>
#include <Protocol/EdidDiscovered.h>
#include <Protocol/GraphicsOutput.h>

EFI_GUID gEfiGraphicsOutputProtocolGuid = {0x9042a9de, 0x23dc, 0x4a38, {0x96, 0xfb, 0x7a, 0xde, 0xd0, 0x80, 0x51, 0x6a}};
EFI_GUID gEfiDevicePathProtocolGuid = {0x09576e91, 0x6d3f, 0x11d2, {0x8e, 0x39, 0, 0xa0, 0xc9, 0x69, 0x72, 0x3b}};
EFI_GUID gEfiEdidDiscoveredProtocolGuid = {0x1C0C34F6, 0xD380, 0x41FA, {0xA0, 0x49, 0x8A, 0xD0, 0x6C, 0x1A, 0x66, 0xAA}};
EFI_GUID gEfiEdidActiveProtocolGuid = {0xBD8C1056, 0x9F36, 0x44EC, {0x92, 0xA8, 0xA6, 0x33, 0x7F, 0x81, 0x79, 0x86}};
EFI_BOOT_SERVICES *gBS;
static OPENBOOT_UEFI_HANDOFF handoff;
static unsigned gop_installed;

static const unsigned char golden_edid[128] = {
    0x00,0xff,0xff,0xff,0xff,0xff,0xff,0x00, 0x3c,0x54,0x56,0x34,0x00,0x00,0x00,0x00,
    0x00,0x24,0x01,0x04,0xa5,0x22,0x16,0x78, 0x06,0xee,0x91,0xa3,0x54,0x4c,0x99,0x26,
    0x0f,0x50,0x54,0x00,0x00,0x00,0x01,0x01, 0x01,0x01,0x01,0x01,0x01,0x01,0x01,0x01,
    0x01,0x01,0x01,0x01,0x01,0x01,0x48,0xc9, 0x80,0xa0,0xd0,0xba,0x8d,0x80,0x30,0x20,
    0x3a,0x00,0x59,0xdf,0x10,0x00,0x00,0x1a, 0x00,0x00,0x00,0xfc,0x00,0x4f,0x70,0x65,
    0x6e,0x42,0x6f,0x6f,0x74,0x0a,0x20,0x20, 0x20,0x20,0x00,0x00,0x00,0x10,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00, 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x10,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00, 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xa4 };

static OPENBOOT_DISPLAY_EXTENSION display;
static int have_display;
static int fail_second_install;

typedef struct {
    EFI_HANDLE Handle;
    EFI_GUID *Guid[3];
    VOID *Interface[3];
    unsigned Count;
} INSTALL_CALL;
static INSTALL_CALL calls[4];
static unsigned call_count;

VOID *EFIAPI CopyMem(VOID *Destination, CONST VOID *Source, UINTN Length) { return memcpy(Destination, Source, Length); }
CONST VOID *EFIAPI OpenBootHandoffFindExtension(CONST OPENBOOT_UEFI_HANDOFF *Handoff, UINT32 Type)
{
    return (Type == OPENBOOT_EXT_DISPLAY && have_display) ? &display : NULL;
}
VOID *EFIAPI ZeroMem(VOID *Buffer, UINTN Length) { return memset(Buffer, 0, Length); }
VOID *EFIAPI AllocatePool(UINTN Size) { return malloc(Size); }
VOID *EFIAPI AllocateCopyPool(UINTN Size, CONST VOID *Buffer) { return memcpy(malloc(Size), Buffer, Size); }
VOID EFIAPI FreePool(VOID *Buffer) { free(Buffer); }
CONST OPENBOOT_UEFI_HANDOFF *EFIAPI OpenBootHandoffGet(VOID) { return &handoff; }
RETURN_STATUS EFIAPI FrameBufferBltConfigure(VOID *FrameBuffer, EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *Info,
                                             FRAME_BUFFER_CONFIGURE *Configure, UINTN *ConfigureSize)
{
    if (Configure == NULL || *ConfigureSize < 64) {
        *ConfigureSize = 64;
        return RETURN_BUFFER_TOO_SMALL;
    }
    return RETURN_SUCCESS;
}
RETURN_STATUS EFIAPI FrameBufferBlt(FRAME_BUFFER_CONFIGURE *Configure, EFI_GRAPHICS_OUTPUT_BLT_PIXEL *BltBuffer,
                                    EFI_GRAPHICS_OUTPUT_BLT_OPERATION BltOperation, UINTN SourceX, UINTN SourceY,
                                    UINTN DestinationX, UINTN DestinationY, UINTN Width, UINTN Height, UINTN Delta)
{
    return RETURN_SUCCESS;
}

static EFI_STATUS EFIAPI install(EFI_HANDLE *Handle, ...)
{
    va_list args;
    INSTALL_CALL *call = &calls[call_count++];
    if (*Handle == NULL)
        *Handle = (EFI_HANDLE)0x1234;
    call->Handle = *Handle;
    va_start(args, Handle);
    for (EFI_GUID *g = va_arg(args, EFI_GUID *); g != NULL; g = va_arg(args, EFI_GUID *)) {
        VOID *i = va_arg(args, VOID *);
        call->Guid[call->Count] = g;
        call->Interface[call->Count++] = i;
        if (g == &gEfiDevicePathProtocolGuid)
            check_device_path(i);
        if (g == &gEfiGraphicsOutputProtocolGuid)
            gop_installed++;
    }
    va_end(args);
    if (call_count == 2 && fail_second_install)
        return EFI_OUT_OF_RESOURCES;
    return EFI_SUCCESS;
}

extern EFI_STATUS EFIAPI OpenBootGopInitialize(EFI_HANDLE, EFI_SYSTEM_TABLE *);

int main(void)
{
    static EFI_BOOT_SERVICES services;
    services.InstallMultipleProtocolInterfaces = install;
    gBS = &services;
    handoff.Flags = OPENBOOT_HANDOFF_HAS_FRAME_BUFFER;
    handoff.FrameBufferBase = 0x20000000000ULL;
    handoff.FrameBufferSize = 0x2000000ULL;
    handoff.FrameBufferWidth = 3456;
    handoff.FrameBufferHeight = 2234;
    handoff.FrameBufferStride = 3456 * 4;
    handoff.PixelFormat = PixelBitMask;
    memset(display.Edid, 0, sizeof(display.Edid));
    memcpy(display.Edid, golden_edid, sizeof(golden_edid));

    /* gop_edid_is_a_static_copy_on_the_gop_handle */
    have_display = 1;
    assert(OpenBootGopInitialize(NULL, NULL) == EFI_SUCCESS);
    assert(call_count == 2 && gop_installed == 1 && device_paths_checked == 1);
    assert(calls[0].Count == 2 && calls[0].Guid[0] == &gEfiGraphicsOutputProtocolGuid &&
           calls[0].Guid[1] == &gEfiDevicePathProtocolGuid);
    assert(calls[1].Handle == (EFI_HANDLE)0x1234 && calls[1].Count == 2);
    assert(calls[1].Guid[0] == &gEfiEdidDiscoveredProtocolGuid && calls[1].Guid[1] == &gEfiEdidActiveProtocolGuid);
    {
        EFI_EDID_DISCOVERED_PROTOCOL *d = calls[1].Interface[0];
        EFI_EDID_ACTIVE_PROTOCOL *a = calls[1].Interface[1];
        assert(d->SizeOfEdid == 128 && a->SizeOfEdid == 128);
        assert(d->Edid == a->Edid && d->Edid != display.Edid);
        assert(memcmp(d->Edid, golden_edid, 128) == 0);
        /* the record may go away: the protocols still hold the bytes */
        memset(display.Edid, 0xEE, sizeof(display.Edid));
        assert(memcmp(a->Edid, golden_edid, 128) == 0);
    }

    /* gop_without_display_record_installs_no_edid */
    have_display = 0;
    memset(calls, 0, sizeof(calls));
    call_count = 0;
    gop_installed = 0;
    assert(OpenBootGopInitialize(NULL, NULL) == EFI_SUCCESS);
    assert(call_count == 1 && gop_installed == 1 && calls[0].Count == 2);

    /* gop_stays_when_edid_install_fails */
    have_display = 1;
    fail_second_install = 1;
    memset(calls, 0, sizeof(calls));
    call_count = 0;
    gop_installed = 0;
    assert(OpenBootGopInitialize(NULL, NULL) == EFI_SUCCESS);
    assert(call_count == 2 && gop_installed == 1);

    puts("OpenBoot GOP tests OK");
    return 0;
}
