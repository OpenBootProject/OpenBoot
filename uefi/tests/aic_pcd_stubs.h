// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <Base.h>

RETURN_STATUS test_pcd_set(UINTN token, UINT32 value);
#define _PCD_SET_MODE_32_S_PcdArmArchTimerSecIntrNum(Value)  test_pcd_set(1, Value)
#define _PCD_SET_MODE_32_S_PcdArmArchTimerIntrNum(Value)     test_pcd_set(2, Value)
#define _PCD_SET_MODE_32_S_PcdArmArchTimerVirtIntrNum(Value) test_pcd_set(3, Value)
#define _PCD_SET_MODE_32_S_PcdArmArchTimerHypIntrNum(Value)  test_pcd_set(4, Value)
