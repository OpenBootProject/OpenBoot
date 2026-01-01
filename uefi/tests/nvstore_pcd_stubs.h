// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#ifndef NVSTORE_PCD_STUBS_H_
#define NVSTORE_PCD_STUBS_H_

#include <PiDxe.h>

RETURN_STATUS TestPcdSet64(UINT64 Value);
RETURN_STATUS TestPcdSet32(UINT32 Value);
UINT64 TestPcdGet64(VOID);

#define _PCD_SET_MODE_64_S_PcdNvStoreCacheBase(Value) TestPcdSet64(Value)
#define _PCD_SET_MODE_32_S_PcdVariableStoreSize(Value) TestPcdSet32(Value)
#define _PCD_GET_MODE_64_PcdNvStoreCacheBase TestPcdGet64()
#define _PCD_GET_MODE_32_PcdVariableStoreSize 0x10000U

#endif
