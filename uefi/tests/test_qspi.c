// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <PiDxe.h>
#include <Library/OpenBootQspiLib.h>
#include "qspi_mock.h"

VOID *EFIAPI ZeroMem(VOID *Buffer, UINTN Length) { return memset(Buffer, 0, Length); }
VOID *EFIAPI CopyMem(VOID *Dest, CONST VOID *Src, UINTN Length) { return memmove(Dest, Src, Length); }
UINTN EFIAPI MicroSecondDelay(UINTN MicroSeconds) { return MicroSeconds; }

static OPENBOOT_NVSTORE_EXTENSION extension;

static void initialize(UINT32 flags)
{
    QspiMockReset();
    memset(&extension, 0, sizeof(extension));
    extension.ControllerPBase = QspiMockPBase();
    extension.ControllerCBase = QspiMockCBase();
    extension.VariableBase = 0x2000;
    extension.VariableSize = 0x10000;
    extension.FtwWorkingBase = 0x12000;
    extension.FtwWorkingSize = 0x1000;
    extension.FtwSpareBase = 0x13000;
    extension.FtwSpareSize = 0x10000;
    extension.EraseSize = 0x1000;
    extension.Flags = flags;
    extension.JedecId = 0xC88317;
    extension.SectorCount = 2048;
    extension.PageSize = 256;
    extension.BlockEraseSize = 0x10000;
    if ((flags & OPENBOOT_NVSTORE_CLOCK_CONFIGURED) != 0) {
        extension.NclkHz = 405000000;
        extension.SpiClockPeriodNs = 25;
        extension.SpiClockHz = 40000000;
    }
    assert(OpenBootQspiInitialize(&extension) == EFI_SUCCESS);
}

int main(void)
{
    UINT8 input[5000];
    UINT8 output[5000];
    UINT8 data[300];
    UINT32 transactions;
    UINTN index;
    EFI_STATUS status;

    initialize(OPENBOOT_NVSTORE_WRITE_ENABLE | OPENBOOT_NVSTORE_CLOCK_CONFIGURED);
    assert((QspiMockLastHeader() & ~0xF000U) == 0x00010039U);
    assert(extension.JedecId == 0xC88317 && extension.SectorCount == 2048);
    assert(extension.PageSize == 256 && extension.BlockEraseSize == 0x10000);
    for (index = 0; index < sizeof(input); index++)
        input[index] = (UINT8)(index * 13 + 7);
    memcpy(QspiMockFlash() + 0x1200, input, sizeof(input));
    memset(output, 0, sizeof(output));
    status = OpenBootQspiRead(&extension, 0x1200, output, sizeof(output));
    assert(status == EFI_SUCCESS);
    assert(memcmp(input, output, sizeof(input)) == 0);
    assert((QspiMockLastHeader() & ~0xF000U) == 0x0804003BU);

    for (index = 0; index < sizeof(data); index++)
        data[index] = (UINT8)(0xf0 ^ index);
    assert(OpenBootQspiWrite(&extension, 0x80f0, data, sizeof(data)) == EFI_SUCCESS);
    assert(memcmp(QspiMockFlash() + 0x80f0, data, sizeof(data)) == 0);
    assert(QspiMockWrdiCount() == 3);
    memset(output, 0, sizeof(output));
    assert(OpenBootQspiRead(&extension, 0x80f0, output, sizeof(data)) == EFI_SUCCESS);
    assert(memcmp(output, data, sizeof(data)) == 0);
    assert(OpenBootQspiErase(&extension, 0x8000) == EFI_SUCCESS);
    assert(QspiMockWrdiCount() == 4);
    for (index = 0; index < 0x1000; index++)
        assert(QspiMockFlash()[0x8000 + index] == 0xff);
    assert(OpenBootQspiEraseBlock(&extension, 0x10000) == EFI_SUCCESS);
    assert(QspiMockWrdiCount() == 5);
    for (index = 0; index < 0x10000; index++)
        assert(QspiMockFlash()[0x10000 + index] == 0xff);

    assert(OpenBootQspiRead(&extension, 0x7ffffd, output, 2) == EFI_SUCCESS);
    assert(OpenBootQspiRead(&extension, 0x7ffffd, output, 4) == EFI_INVALID_PARAMETER);
    assert(OpenBootQspiErase(&extension, 0x2100) == EFI_INVALID_PARAMETER);
    transactions = QspiMockTransactionCount();
    extension.Flags = OPENBOOT_NVSTORE_WRITE_ENABLE;
    assert(OpenBootQspiWrite(&extension, 0x3000, data, 1) == EFI_WRITE_PROTECTED);
    assert(OpenBootQspiErase(&extension, 0x3000) == EFI_WRITE_PROTECTED);
    assert(QspiMockTransactionCount() == transactions);

    QspiMockSetCompletionTimeout(TRUE);
    extension.Flags = OPENBOOT_NVSTORE_WRITE_ENABLE | OPENBOOT_NVSTORE_CLOCK_CONFIGURED;
    assert(OpenBootQspiRead(&extension, 0x4000, output, 4) == EFI_TIMEOUT);

    puts("OpenBoot QSPI tests OK");
    return 0;
}
