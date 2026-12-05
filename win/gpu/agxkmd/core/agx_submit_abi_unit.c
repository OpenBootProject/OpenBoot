/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The kernel build compiles core\*.c and wddm\*.c: this one line brings win/gpu/agxumd/agx_submit_abi.c (the validator and the blob builder of the UMD / KMD ABI, shared
 * unchanged) into the driver. Host tests and the EL2 monitor compile that file directly and must not list this one (they would define every function twice). The build
 * scripts copy win/gpu/agxumd/agx_submit_abi.[ch], agx_user_block.h and agx_user_seen.h next to the core directory (..\..\agxumd of this file). */
#include "../../agxumd/agx_submit_abi.c"
