/** @file
  The environment of the obans core (win/storage/obans/core) inside the firmware: its types, its three memory calls and its barriers from EDK II, and the
  switches of this build. The core is compiled as the native transport and read-only: no NVMe WRITE or FLUSH builder exists in the firmware image.

  SPDX-License-Identifier: BSD-2-Clause-Patent
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/
#ifndef ANS_CORE_TYPES_H_
#define ANS_CORE_TYPES_H_

#include <Base.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>

#define OBANS_OWN_TYPES
typedef UINT8    u8;
typedef UINT16   u16;
typedef UINT32   u32;
typedef UINT64   u64;
typedef BOOLEAN  bool;
#define true   TRUE
#define false  FALSE

#define OBANS_NO_STRING_H
#define memcpy(d, s, n)  CopyMem ((d), (s), (n))
#define memset(d, c, n)  SetMem ((d), (n), (UINT8)(c))
#define memcmp(a, b, n)  CompareMem ((a), (b), (n))

#define OBANS_RMB()  MemoryFence ()
#define OBANS_WMB()  MemoryFence ()

#define VANS_U8   UINT8
#define VANS_U32  UINT32
#define VANS_U64  UINT64
#define ANSN_U8   UINT8
#define ANSN_U32  UINT32
#define ANSN_U64  UINT64

#define OBANS_NATIVE   1
#define NVME_NO_WRITE  1

#include "../../../../win/storage/obans/core/obans.h"

#endif
