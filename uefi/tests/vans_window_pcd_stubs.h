// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#ifndef VANS_WINDOW_PCD_STUBS_H_
#define VANS_WINDOW_PCD_STUBS_H_

#include <PiDxe.h>

extern UINT64 test_win_first, test_win_last;

#define _PCD_SET_MODE_64_S_PcdOpenBootVansWinFirst(Value) (test_win_first = (Value), RETURN_SUCCESS)
#define _PCD_SET_MODE_64_S_PcdOpenBootVansWinLast(Value) (test_win_last = (Value), RETURN_SUCCESS)

#endif
