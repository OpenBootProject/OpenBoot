// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
// OpenBootPmuEmuDxe completes the PMU system-register accesses the M5 cores
// cannot do (m2a-t10: bootmgfw.efi reads PMCCNTR_EL0 at entry, EC 0x00, and
// there is no higher EL to trap to). Every other exception keeps the dump.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <PiDxe.h>
#include <Library/ArmLib.h>
#include <Library/CpuExceptionHandlerLib.h>
#include <Library/OpenBootHandoffLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <OpenBootPmuEmu.h>
#include <Protocol/Cpu.h>

BOOLEAN PmuEmuStep(UINT32 Insn, UINT64 *X, UINT64 Counter);
EFI_STATUS EFIAPI OpenBootPmuEmuInitialize(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *SystemTable);

EFI_BOOT_SERVICES *gBS;
EFI_GUID gEfiCpuArchProtocolGuid;

#define COUNTER 0x1122334455667788ULL
#define SENTINEL 0xA5A5A5A5A5A5A5A5ULL

#define MRS(Op1, Crn, Crm, Op2, Rt) \
    (0xD5300000U | (1U << 19) | ((Op1) << 16) | ((Crn) << 12) | ((Crm) << 8) | ((Op2) << 5) | (Rt))
#define MSR(Op1, Crn, Crm, Op2, Rt) \
    (0xD5100000U | (1U << 19) | ((Op1) << 16) | ((Crn) << 12) | ((Crm) << 8) | ((Op2) << 5) | (Rt))

static EFI_CPU_INTERRUPT_HANDLER sync_handler;
static unsigned dump_calls;

UINT64 EFIAPI ArmReadCntPct(VOID) { return COUNTER; }
VOID EFIAPI DumpCpuContext(EFI_EXCEPTION_TYPE Type, EFI_SYSTEM_CONTEXT Context) { dump_calls++; }
CONST OPENBOOT_UEFI_HANDOFF *EFIAPI OpenBootHandoffGet(VOID) { return NULL; }
CONST VOID *EFIAPI OpenBootHandoffFindExtension(IN CONST OPENBOOT_UEFI_HANDOFF *Handoff, IN UINT32 Type) { return NULL; }

static EFI_STATUS EFIAPI cpu_register(EFI_CPU_ARCH_PROTOCOL *This,
                                       EFI_EXCEPTION_TYPE Type,
                                       EFI_CPU_INTERRUPT_HANDLER Handler)
{
    assert(Type == EXCEPT_AARCH64_SYNCHRONOUS_EXCEPTIONS);
    sync_handler = Handler;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI locate(EFI_GUID *Guid, VOID *Registration, VOID **Interface)
{
    static EFI_CPU_ARCH_PROTOCOL cpu;
    cpu.RegisterInterruptHandler = cpu_register;
    *Interface = &cpu;
    return EFI_SUCCESS;
}

static void fill(UINT64 *x)
{
    for (int i = 0; i < 31; i++)
        x[i] = SENTINEL;
}

// The step handles Insn and leaves every register but X[Rt] alone.
static void step_reads(UINT32 insn, unsigned rt, UINT64 want)
{
    UINT64 x[31], before[31];
    fill(x);
    memcpy(before, x, sizeof(x));
    assert(PmuEmuStep(insn, x, COUNTER));
    before[rt] = want;
    assert(memcmp(x, before, sizeof(x)) == 0);
}

static void step_leaves_registers(UINT32 insn, int handled)
{
    UINT64 x[31], before[31];
    fill(x);
    memcpy(before, x, sizeof(x));
    assert(PmuEmuStep(insn, x, COUNTER) == handled);
    assert(memcmp(x, before, sizeof(x)) == 0);
}

// The table the EL2 trap of the EL1 guest reads too.
static void table_is_the_unit(void)
{
    assert(OpenBootPmuIsPmuRegister(3, 3, 9, 13, 0));
    assert(OpenBootPmuReadValue(3, 9, 13, 0, COUNTER) == COUNTER);
    assert(OpenBootPmuIsPmuRegister(3, 3, 9, 12, 0));
    assert(OpenBootPmuReadValue(3, 9, 12, 0, COUNTER) == 0xC0);
    assert(!OpenBootPmuIsPmuRegister(3, 3, 14, 0, 1));
    // op0 2 is the debug registers, even where Op1/CRn/CRm match a PMU one.
    assert(!OpenBootPmuIsPmuRegister(2, 3, 9, 12, 0));
}

int main(void)
{
    EFI_BOOT_SERVICES bs = {0};
    EFI_SYSTEM_CONTEXT_AARCH64 frame;
    EFI_SYSTEM_CONTEXT context = {.SystemContextAArch64 = &frame};
    UINT32 code[2];

    table_is_the_unit();

    // The fault bootmgfw takes: mrs x9, PMCCNTR_EL0 gets the counter.
    step_reads(0xd53b9d09, 9, COUNTER);
    // PMCR_EL0 reads LC|LP and N 0 (no event counters), any other PMU register 0.
    step_reads(MRS(3, 9, 12, 0, 3), 3, 0xC0);
    step_reads(MRS(3, 14, 8, 0, 5), 5, 0);
    step_reads(MRS(0, 9, 14, 6, 7), 7, 0);
    // A write is ignored.
    step_leaves_registers(MSR(3, 9, 12, 0, 3), 1);
    // Rt 31 discards the result.
    step_leaves_registers(0xd53b9d1f, 1);
    // Not the PMU: the counter, an ID register, an undefined encoding.
    step_leaves_registers(MRS(3, 14, 0, 0, 1), 0);
    step_leaves_registers(MRS(0, 0, 0, 0, 0), 0);
    step_leaves_registers(0x00000000, 0);

    bs.LocateProtocol = locate;
    gBS = &bs;
    assert(OpenBootPmuEmuInitialize((EFI_HANDLE)1, NULL) == EFI_SUCCESS);
    assert(sync_handler != NULL);

    // EC 0x00 and a PMU register: the access is completed and execution moves on.
    memset(&frame, 0, sizeof(frame));
    code[0] = 0xd53b9d09;
    frame.ELR = (UINTN)code;
    sync_handler(EXCEPT_AARCH64_SYNCHRONOUS_EXCEPTIONS, context);
    assert(frame.X9 == COUNTER && frame.ELR == (UINTN)code + 4 && dump_calls == 0);

    // Another EC keeps the dump, the same instruction or not.
    frame.X9 = 0;
    frame.ELR = (UINTN)code;
    frame.ESR = 0x15U << 26;
    sync_handler(EXCEPT_AARCH64_SYNCHRONOUS_EXCEPTIONS, context);
    assert(dump_calls == 1 && frame.X9 == 0 && frame.ELR == (UINTN)code);

    // EC 0x00 and a non-PMU instruction keeps the dump.
    code[0] = 0x00000000;
    frame.ESR = 0;
    sync_handler(EXCEPT_AARCH64_SYNCHRONOUS_EXCEPTIONS, context);
    assert(dump_calls == 2 && frame.ELR == (UINTN)code);

    puts("OpenBoot PMU emulation tests OK");
    return 0;
}
