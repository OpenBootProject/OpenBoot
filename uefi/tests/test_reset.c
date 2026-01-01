// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
// OpenBootResetSystemLib: under OpenBoot's EL2 a reset is a PSCI call over hvc,
// otherwise it is the handoff callback. Neither path returns, so CpuDeadLoop
// stands for "the call came back" and leaves the test through a longjmp.
#include <assert.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <PiDxe.h>
#include <Library/ArmHvcLib.h>
#include <Library/OpenBootHandoffLib.h>
#include <Library/ResetSystemLib.h>
#include <Library/UefiBootServicesTableLib.h>

EFI_BOOT_SERVICES *gBS;
EFI_GUID gEfiEventVirtualAddressChangeGuid;

static OPENBOOT_UEFI_HANDOFF handoff;
static OPENBOOT_EL2_EXTENSION el2_record;
static BOOLEAN el2_present;
static unsigned hvc_calls;
static UINTN hvc_fid;
static unsigned callback_calls;
static UINT32 callback_type;
static jmp_buf came_back;

CONST OPENBOOT_UEFI_HANDOFF *EFIAPI OpenBootHandoffGet(VOID) { return &handoff; }
CONST VOID *EFIAPI OpenBootHandoffFindExtension(IN CONST OPENBOOT_UEFI_HANDOFF *Handoff, IN UINT32 Type)
{
    return (Type == OPENBOOT_EXT_EL2 && el2_present) ? &el2_record : NULL;
}
EFI_STATUS EFIAPI EfiConvertPointer(UINTN Options, VOID **Address) { return EFI_SUCCESS; }
VOID EFIAPI CpuDeadLoop(VOID) { longjmp(came_back, 1); }
VOID ArmCallHvc(IN OUT ARM_HVC_ARGS *Args)
{
    hvc_calls++;
    hvc_fid = Args->Arg0;
}

static INT32 EFIAPI callback(VOID *Context, UINT32 Type)
{
    callback_calls++;
    callback_type = Type;
    return 0;
}

static EFI_STATUS EFIAPI create_event(UINT32 Type, EFI_TPL Tpl, EFI_EVENT_NOTIFY Notify,
    CONST VOID *Context, CONST EFI_GUID *Group, EFI_EVENT *Event)
{
    return EFI_SUCCESS;
}

extern RETURN_STATUS EFIAPI OpenBootResetSystemLibConstructor(VOID);

// Runs one reset call, which must end in CpuDeadLoop.
#define RESET(call)                  \
    do {                             \
        if (setjmp(came_back) == 0) { \
            call;                    \
            assert(0);               \
        }                            \
    } while (0)

int main(void)
{
    static EFI_BOOT_SERVICES services;

    services.CreateEventEx = create_event;
    gBS = &services;
    handoff.Flags = OPENBOOT_HANDOFF_HAS_RESET;
    handoff.ResetHandler = (UINT64)(UINTN)callback;

    // Under EL2 the PSCI call is made and the callback, though present, is not.
    el2_present = TRUE;
    assert(OpenBootResetSystemLibConstructor() == RETURN_SUCCESS);
    RESET(ResetCold());
    assert(hvc_calls == 1 && hvc_fid == 0x84000009U);
    RESET(ResetWarm());
    assert(hvc_calls == 2 && hvc_fid == 0x84000009U);
    RESET(ResetPlatformSpecific(0, NULL));
    assert(hvc_calls == 3 && hvc_fid == 0x84000009U);
    RESET(ResetShutdown());
    assert(hvc_calls == 4 && hvc_fid == 0x84000008U);
    assert(callback_calls == 0);

    // Without the record the callback gets the reset type.
    el2_present = FALSE;
    assert(OpenBootResetSystemLibConstructor() == RETURN_SUCCESS);
    RESET(ResetCold());
    assert(callback_calls == 1 && callback_type == 0);
    RESET(ResetWarm());
    assert(callback_calls == 2 && callback_type == 1);
    RESET(ResetShutdown());
    assert(callback_calls == 3 && callback_type == 2);
    RESET(ResetPlatformSpecific(0, NULL));
    assert(callback_calls == 4 && callback_type == 3);
    assert(hvc_calls == 4);

    puts("OpenBoot reset tests OK");
    return 0;
}
