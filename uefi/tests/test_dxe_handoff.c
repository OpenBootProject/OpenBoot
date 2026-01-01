// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* OpenBootHandoffGet in the DXE (DxeHandoff.c) validates the HOB data in full: what SEC's lite validator lets through for the DXE-only records
 * (BOOTPOLICY, CPUSPEED) does not reach a driver, a good handoff does, and a HOB smaller than its TotalSize is refused. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <PiDxe.h>
#include <Library/ArmHvcLib.h>
#include <Library/BaseLib.h>
#include <Library/HobLib.h>
#include <Library/OpenBootHandoffLib.h>

EFI_GUID  gOpenBootHandoffHobGuid = { 0x1a2b3c4d, 0x1111, 0x2222, { 1, 2, 3, 4, 5, 6, 7, 8 } };   // AutoGen.h declares it in the firmware build

/* One blob per case: the DXE library caches its answer by the address of the HOB data, as a boot has exactly one handoff HOB. */
struct blob {
    EFI_HOB_GUID_TYPE Hob;
    OPENBOOT_UEFI_HANDOFF Core;
    OPENBOOT_BOOTPOLICY_EXTENSION Bp;
};
static struct blob blobs[4];
static struct blob *current;

VOID *EFIAPI GetFirstGuidHob(IN CONST EFI_GUID *Guid) { (void)Guid; return current ? &current->Hob : NULL; }

static unsigned hvc_calls, dead_loops;
static UINTN hvc_fid, hvc_code;
VOID ArmCallHvc(IN OUT ARM_HVC_ARGS *Args) { hvc_calls++; hvc_fid = Args->Arg0; hvc_code = Args->Arg1; }
VOID EFIAPI CpuDeadLoop(VOID) { dead_loops++; }

#include "../OpenBootPkg/Library/OpenBootHandoffLib/DxeHandoff.c"

static unsigned crc32_openboot(unsigned crc, const unsigned char *data, unsigned size)
{
    for (unsigned i = 0; i < size; i++) {
        crc ^= data[i];
        for (unsigned bit = 0; bit < 8; bit++)
            crc = (crc >> 1) ^ (0xedb88320U & (0U - (crc & 1U)));
    }
    return ~crc;
}

static void build(struct blob *b, unsigned target)
{
    struct blob *blob_p = b;
#define blob (*blob_p)
    memset(&blob, 0, sizeof(blob));
    blob.Core.Signature = OPENBOOT_UEFI_HANDOFF_SIGNATURE;
    blob.Core.Version = OPENBOOT_UEFI_HANDOFF_VERSION;
    blob.Core.HeaderSize = sizeof(blob.Core);
    blob.Core.TotalSize = sizeof(blob.Core) + sizeof(blob.Bp);
    blob.Core.FirmwareBase = 0x100000000ULL;
    blob.Core.FirmwareSize = 0x800000;
    blob.Core.FvBase = blob.Core.FirmwareBase + 0x20000;
    blob.Core.FvSize = 0x7e0000;
    blob.Core.SystemMemoryBase = blob.Core.FirmwareBase;
    blob.Core.SystemMemorySize = 0x4000000;
    blob.Core.UefiMemoryBase = blob.Core.FirmwareBase + 0x800000;
    blob.Core.UefiMemorySize = 0x2000000;
    blob.Core.StackBase = blob.Core.UefiMemoryBase + 0x1000000;
    blob.Core.StackSize = 0x10000;
    blob.Bp.Header.Type = OPENBOOT_EXT_BOOTPOLICY;
    blob.Bp.Header.Size = sizeof(blob.Bp);
    blob.Bp.Version = OPENBOOT_BOOTPOLICY_VERSION;
    blob.Bp.Target = target;
    blob.Bp.EspGuid.Data1 = 0x11111111;
    blob.Core.HandoffCrc32 = crc32_openboot(0xffffffffU, (const unsigned char *)&blob.Core, OFFSET_OF(OPENBOOT_UEFI_HANDOFF, HandoffCrc32));
    blob.Core.HandoffCrc32 = crc32_openboot(blob.Core.HandoffCrc32, (const unsigned char *)&blob.Bp, sizeof(blob.Bp));
    blob.Hob.Header.HobType = EFI_HOB_TYPE_GUID_EXTENSION;
    blob.Hob.Header.HobLength = sizeof(blob);
#undef blob
    current = b;
}

int main(void)
{
    build(&blobs[0], OPENBOOT_BOOT_TARGET_INTERNAL);
    assert(OpenBootHandoffGet() == &blobs[0].Core);
    assert(hvc_calls == 0 && dead_loops == 0);          /* a good handoff reports nothing */
    assert(OpenBootHandoffGet() == &blobs[0].Core);   /* the second call is the cached one */


    build(&blobs[1], 7);                               /* a target no one defined: SEC lite lets it pass, the DXE does not */
    assert(OpenBootHandoffGet() == NULL);
    assert(hvc_calls == 1 && hvc_fid == OPENBOOT_HVC_FID_BOOT_FAIL && hvc_code == OPENBOOT_BOOT_FAIL_NOTHING_STARTED && dead_loops == 1);   /* EL2 is told, once */
    assert(OpenBootHandoffGet() == NULL);
    assert(hvc_calls == 1);

    build(&blobs[2], OPENBOOT_BOOT_TARGET_MENU);
    assert(OpenBootHandoffGet() == &blobs[2].Core);

    build(&blobs[3], OPENBOOT_BOOT_TARGET_MENU);       /* the HOB is shorter than the TotalSize the handoff declares */
    blobs[3].Hob.Header.HobLength = sizeof(blobs[3]) - 8;
    mReported = FALSE;
    assert(OpenBootHandoffGet() == NULL);
    assert(hvc_calls == 2);

    current = NULL;                                    /* no HOB at all */
    mReported = FALSE;
    assert(OpenBootHandoffGet() == NULL);
    assert(hvc_calls == 3 && dead_loops == 3);
    puts("OpenBoot DXE handoff tests OK");
    return 0;
}
