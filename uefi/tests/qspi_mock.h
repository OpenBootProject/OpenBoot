// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#ifndef QSPI_MOCK_H_
#define QSPI_MOCK_H_

#include <PiDxe.h>

VOID QspiMockReset(VOID);
UINTN QspiMockPBase(VOID);
UINTN QspiMockCBase(VOID);
UINT8 *QspiMockFlash(VOID);
VOID QspiMockSetCompletionTimeout(BOOLEAN Enable);
UINT32 QspiMockTransactionCount(VOID);
UINT32 QspiMockLastHeader(VOID);
UINT32 QspiMockWrdiCount(VOID);
UINT32 QspiMockClockDivider(VOID);

#endif
