// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <PiDxe.h>
#include <Library/ArmHvcLib.h>
#include <Library/ArmLib.h>
#include <Library/OpenBootHandoffLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/Cpu.h>
#include <Protocol/HardwareInterrupt.h>
#include <OpenBootPcSampler.h>

EFI_BOOT_SERVICES *gBS;
EFI_GUID gEfiCpuArchProtocolGuid;
EFI_GUID gHardwareInterruptProtocolGuid;

static OPENBOOT_UEFI_HANDOFF handoff;
static UINT8 *mmio;
static EFI_CPU_INTERRUPT_HANDLER irq_handler;
static EFI_CPU_INTERRUPT_HANDLER fiq_handler;
static UINTN cntp_ctl, cntv_ctl;
static unsigned device_calls;
static EFI_EVENT_NOTIFY exit_handler;
static EFI_HARDWARE_INTERRUPT_PROTOCOL *hardware;
static unsigned pcd_tokens[5];
static UINT32 pcd_values[5];
static unsigned timer_calls;
static OPENBOOT_EL2_EXTENSION el2_record;
static BOOLEAN el2_present;
static unsigned hvc_calls;
static UINTN hvc_fid;
static unsigned timer_calls_at_hvc;
static UINTN cntv_ctl_at_hvc;

VOID *EFIAPI ZeroMem(VOID *Buffer, UINTN Length) { return memset(Buffer, 0, Length); }
VOID *EFIAPI AllocateZeroPool(UINTN Size) { return calloc(1, Size); }
VOID EFIAPI FreePool(VOID *Buffer) { free(Buffer); }
CONST OPENBOOT_UEFI_HANDOFF *EFIAPI OpenBootHandoffGet(VOID) { return &handoff; }
UINTN EFIAPI ArmReadCntpCtl(VOID) { return cntp_ctl; }
VOID EFIAPI ArmWriteCntpCtl(UINTN Val) { cntp_ctl = Val; }
UINTN EFIAPI ArmReadCntvCtl(VOID) { return cntv_ctl; }
VOID EFIAPI ArmWriteCntvCtl(UINTN Val) { cntv_ctl = Val; }
VOID EFIAPI OpenBootHandoffSet(IN CONST OPENBOOT_UEFI_HANDOFF *Handoff) {}
CONST VOID *EFIAPI OpenBootHandoffFindExtension(IN CONST OPENBOOT_UEFI_HANDOFF *Handoff, IN UINT32 Type)
{
    return (Type == OPENBOOT_EXT_EL2 && el2_present) ? &el2_record : NULL;
}
VOID ArmCallHvc(IN OUT ARM_HVC_ARGS *Args)
{
    hvc_calls++;
    hvc_fid = Args->Arg0;
    timer_calls_at_hvc = timer_calls;
    cntv_ctl_at_hvc = cntv_ctl;
}

UINT32 EFIAPI MmioRead32(UINTN Address)
{
    UINT32 *reg = (UINT32 *)(uintptr_t)Address;
    UINT32 value = *reg;
    if (Address == handoff.AicBase + handoff.AicIackOffset)
        *reg = 0;
    return value;
}
UINT32 EFIAPI MmioWrite32(UINTN Address, UINT32 Value)
{
    UINT32 *reg = (UINT32 *)(uintptr_t)Address;
    if (Address == handoff.AicBase + handoff.AicMaskSetOffset)
        *reg |= Value;
    else
        *reg = Value;
    return Value;
}
UINT32 EFIAPI MmioOr32(UINTN Address, UINT32 Value)
{
    return *(UINT32 *)(uintptr_t)Address |= Value;
}

RETURN_STATUS test_pcd_set(UINTN token, UINT32 value)
{
    assert(token < 5);
    pcd_tokens[token]++;
    pcd_values[token] = value;
    return RETURN_SUCCESS;
}

static EFI_STATUS EFIAPI cpu_memory_attributes(EFI_CPU_ARCH_PROTOCOL *This,
                                                EFI_PHYSICAL_ADDRESS Base,
                                                UINT64 Length, UINT64 Attributes)
{
    assert(Base == (UINTN)mmio);
    assert(Length == handoff.AicSize);
    assert((Attributes & EFI_MEMORY_XP) != 0);
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI cpu_register(EFI_CPU_ARCH_PROTOCOL *This,
                                       EFI_EXCEPTION_TYPE Type,
                                       EFI_CPU_INTERRUPT_HANDLER Handler)
{
    assert(Type == ARM_ARCH_EXCEPTION_IRQ || Type == EXCEPT_AARCH64_FIQ);
    if (Type == ARM_ARCH_EXCEPTION_IRQ) {
        irq_handler = Handler;
    } else {
        fiq_handler = Handler;
    }
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI locate(EFI_GUID *Guid, VOID *Registration, VOID **Interface)
{
    static EFI_CPU_ARCH_PROTOCOL cpu;
    cpu.SetMemoryAttributes = cpu_memory_attributes;
    cpu.RegisterInterruptHandler = cpu_register;
    *Interface = &cpu;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI install(EFI_HANDLE *Handle, EFI_GUID *Guid,
                                  EFI_INTERFACE_TYPE Type, VOID *Interface)
{
    *Handle = (EFI_HANDLE)1;
    hardware = Interface;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI uninstall(EFI_HANDLE Handle, EFI_GUID *Guid, VOID *Interface)
{
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI create_event(UINT32 Type, EFI_TPL Tpl,
                                       EFI_EVENT_NOTIFY Notify, VOID *Context,
                                       EFI_EVENT *Event)
{
    exit_handler = Notify;
    *Event = (EFI_EVENT)1;
    return EFI_SUCCESS;
}

// The timer has no AIC line: it is the synthetic source past the last AIC line.
#define TIMER_SOURCE 2048

static VOID EFIAPI timer(HARDWARE_INTERRUPT_SOURCE Source, EFI_SYSTEM_CONTEXT Context)
{
    assert(Source == TIMER_SOURCE);
    timer_calls++;
    assert(hardware->EndOfInterrupt(hardware, Source) == EFI_SUCCESS);
    cntv_ctl &= ~(UINTN)ARM_ARCH_TIMER_ISTATUS;  // TimerDxe moves the compare value
}

static VOID EFIAPI device(HARDWARE_INTERRUPT_SOURCE Source, EFI_SYSTEM_CONTEXT Context)
{
    assert(Source == 30);
    device_calls++;
    hardware->EndOfInterrupt(hardware, Source);
}

static VOID EFIAPI other(HARDWARE_INTERRUPT_SOURCE Source, EFI_SYSTEM_CONTEXT Context) {}

static void initialize(void)
{
    static EFI_BOOT_SERVICES services;
    memset(&services, 0, sizeof(services));
    services.LocateProtocol = locate;
    services.InstallProtocolInterface = install;
    services.UninstallProtocolInterface = uninstall;
    services.CreateEvent = create_event;
    gBS = &services;

    memset(&handoff, 0, sizeof(handoff));
    handoff.Flags = OPENBOOT_HANDOFF_HAS_AIC;
    handoff.AicBase = (UINTN)mmio;
    handoff.AicSize = 0x1cc000;
    handoff.AicIackOffset = 0x2004;
    handoff.AicMaskSetOffset = 0x14400;
    handoff.AicMaskClearOffset = 0x14600;
    handoff.AicMaskSetStride = 0x4a00;
    handoff.AicMaskClearStride = 0x4a00;
    handoff.AicIrqsPerDie = 2048;
    handoff.AicDieCount = 1;
    handoff.AicTimerIrq = 30;
    handoff.AicGlobalConfigOffset = 0x14;
    memset(mmio, 0, handoff.AicSize);
    memset(pcd_tokens, 0, sizeof(pcd_tokens));
    memset(pcd_values, 0, sizeof(pcd_values));
    irq_handler = NULL;
    fiq_handler = NULL;
    cntp_ctl = cntv_ctl = 0;
    device_calls = 0;
    exit_handler = NULL;
    hardware = NULL;
    timer_calls = 0;
    el2_present = FALSE;
    hvc_calls = 0;
}

extern EFI_STATUS EFIAPI OpenBootAicInitialize(EFI_HANDLE, EFI_SYSTEM_TABLE *);

int main(void)
{
    EFI_SYSTEM_CONTEXT_AARCH64 frame;
    EFI_SYSTEM_CONTEXT context;
    const UINTN firing = ARM_ARCH_TIMER_ENABLE | ARM_ARCH_TIMER_ISTATUS;

    memset(&frame, 0, sizeof(frame));
    context.SystemContextAArch64 = &frame;

    mmio = malloc(0x1cc000);
    assert(mmio != NULL);
    initialize();
    assert(OpenBootAicInitialize(NULL, NULL) == EFI_SUCCESS);
    assert(hardware != NULL && irq_handler != NULL && fiq_handler != NULL && exit_handler != NULL);
    assert(*(UINT32 *)(mmio + 0x14) == 1);
    assert(pcd_tokens[1] == 1 && pcd_tokens[2] == 1 && pcd_tokens[3] == 1 && pcd_tokens[4] == 1);
    // TimerDxe's IDs name the FIQ timer source, not handoff.AicTimerIrq or AIC line 0.
    assert(pcd_values[1] == TIMER_SOURCE && pcd_values[2] == TIMER_SOURCE &&
           pcd_values[3] == TIMER_SOURCE && pcd_values[4] == 0);

    // The PC sampler records the interrupted context, before the handler changes it.
    assert(gOpenBootPcSampler.Magic == OPENBOOT_PC_SAMPLER_MAGIC && gOpenBootPcSampler.Count == 0);
    frame.ELR = 0x1000;
    frame.SPSR = 0x389;  // EL2h, FIQ unmasked: the unknown-FIQ path below sets the F bit
    frame.LR = 0x2000;
    frame.FP = 0x3000;
    frame.SP = 0x4000;
    fiq_handler(EXCEPT_AARCH64_FIQ, context);
    assert(gOpenBootPcSampler.Count == 1);
    assert(gOpenBootPcSampler.Ring[0].Elr == 0x1000 && gOpenBootPcSampler.Ring[0].Spsr == 0x389 &&
           gOpenBootPcSampler.Ring[0].Lr == 0x2000 && gOpenBootPcSampler.Ring[0].Fp == 0x3000 &&
           gOpenBootPcSampler.Ring[0].Sp == 0x4000);
    // The 17th sample overwrites the first.
    for (UINTN i = 1; i < 17; ++i) {
        frame.ELR = 0x1000 + i;
        fiq_handler(EXCEPT_AARCH64_FIQ, context);
    }
    assert(gOpenBootPcSampler.Count == 17);
    assert(gOpenBootPcSampler.Ring[0].Elr == 0x1010 && gOpenBootPcSampler.Ring[1].Elr == 0x1001 &&
           gOpenBootPcSampler.Ring[15].Elr == 0x100f);
    frame.SPSR = 0;

    // A timer FIQ before TimerDxe registers is masked, not dumped.
    cntv_ctl = firing;
    fiq_handler(EXCEPT_AARCH64_FIQ, context);
    assert(cntv_ctl == (firing | ARM_ARCH_TIMER_IMASK) && timer_calls == 0);

    memset(mmio + 0x14400, 0, 0x400);
    assert(hardware->RegisterInterruptSource(hardware, TIMER_SOURCE, timer) == EFI_SUCCESS);
    assert(hardware->RegisterInterruptSource(hardware, TIMER_SOURCE, timer) == EFI_SUCCESS);
    assert(hardware->RegisterInterruptSource(hardware, TIMER_SOURCE, other) == EFI_ALREADY_STARTED);
    assert(hardware->RegisterInterruptSource(hardware, TIMER_SOURCE + 1, timer) == EFI_UNSUPPORTED);
    assert(hardware->EnableInterruptSource(hardware, TIMER_SOURCE) == EFI_SUCCESS);
    for (UINTN i = 0x14400; i < 0x14800; ++i) {
        assert(mmio[i] == 0);  // the timer source never touches an AIC mask word
    }

    // A firing CNTV FIQ (the virtual timer, ArmGenericTimerVirtCounterLib) reaches the TimerDxe handler.
    cntv_ctl = firing;
    fiq_handler(EXCEPT_AARCH64_FIQ, context);
    assert(timer_calls == 1 && cntv_ctl == ARM_ARCH_TIMER_ENABLE);
    // A firing CNTP (unused by UEFI) is masked.
    cntp_ctl = firing;
    fiq_handler(EXCEPT_AARCH64_FIQ, context);
    assert(cntp_ctl == (firing | ARM_ARCH_TIMER_IMASK) && timer_calls == 1);
    // An unknown FIQ leaves FIQs masked in the interrupted context.
    assert((frame.SPSR & BIT6) == 0);
    fiq_handler(EXCEPT_AARCH64_FIQ, context);
    assert((frame.SPSR & BIT6) != 0 && timer_calls == 1);
    // Without the EL2 record there is never an hvc.
    assert(hvc_calls == 0);

    assert(hardware->RegisterInterruptSource(hardware, 30, device) == EFI_SUCCESS);
    assert((*(UINT32 *)(mmio + 0x14600) & (1U << 30)) != 0);
    *(UINT32 *)(mmio + 0x2004) = 0x0001001e;
    irq_handler(ARM_ARCH_EXCEPTION_IRQ, context);
    assert(device_calls == 1);

    *(UINT32 *)(mmio + 0x2004) = 0x0001001f;
    irq_handler(ARM_ARCH_EXCEPTION_IRQ, context);
    assert((*(UINT32 *)(mmio + 0x14400) & (1U << 31)) != 0);

    handoff.AicMaskClearOffset = handoff.AicSize;
    assert(hardware->EnableInterruptSource(hardware, 30) == EFI_DEVICE_ERROR);
    handoff.AicMaskClearOffset = 0x14600;
    exit_handler((EFI_EVENT)1, NULL);
    assert((*(UINT32 *)(mmio + 0x14400) & (1U << 30)) != 0);

    // Under OpenBoot's EL2 the timer is a virtual IRQ; every IRQ still ends with hvc FIQ_DONE.
    initialize();
    el2_present = TRUE;
    el2_record.FiqDoneFid = 0xC6000001U;
    assert(OpenBootAicInitialize(NULL, NULL) == EFI_SUCCESS);
    assert(irq_handler != NULL && fiq_handler == NULL);
    frame.SPSR = 0;
    cntv_ctl = firing;
    *(UINT32 *)(mmio + 0x2004) = 0xdeadbeef;  // the virtual IRQ never goes through AIC IACK
    irq_handler(ARM_ARCH_EXCEPTION_IRQ, context);  // no timer handler yet: masked, still ended
    assert(cntv_ctl == (firing | ARM_ARCH_TIMER_IMASK) && hvc_calls == 1 && hvc_fid == 0xC6000001U);
    assert(hardware->RegisterInterruptSource(hardware, TIMER_SOURCE, timer) == EFI_SUCCESS);
    cntv_ctl = firing;
    hvc_calls = 0;
    assert(hardware->EndOfInterrupt(hardware, TIMER_SOURCE) == EFI_SUCCESS);  // TimerDxe's EOI
    assert(hvc_calls == 1 && hvc_fid == 0xC6000001U && cntv_ctl_at_hvc == firing);
    irq_handler(ARM_ARCH_EXCEPTION_IRQ, context);  // EOI inside the handler, then the end of the IRQ
    assert(timer_calls == 1 && hvc_calls == 3 && hvc_fid == 0xC6000001U && timer_calls_at_hvc == 1);
    assert((cntv_ctl_at_hvc & ARM_ARCH_TIMER_ISTATUS) == 0);
    irq_handler(ARM_ARCH_EXCEPTION_IRQ, context);  // unknown
    assert(hvc_calls == 4 && timer_calls == 1 && (frame.SPSR & BIT6) == 0);

    free(mmio);
    puts("OpenBoot AIC tests OK");
    return 0;
}
