/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * Debug build switches (DBG_INLINE, DBG_TEST_HANG_MAIN, DBG_DMA_NONCOHERENT, OB_STANDALONE) come from build/dbg_cfg.h,
 * which the Makefile writes. Host tests build with -DDBG_HOST and none of them, unless a test names one
 * on its command line. Include this before testing any of them.
 */

#ifndef DBG_CONFIG_H
#define DBG_CONFIG_H

#ifndef DBG_HOST
#include "../../build/dbg_cfg.h"
#else
/* DBG_GADGET (the dwc3 debug gadget is in the image): host tests exercise it, so it is 1 unless a test says -DDBG_GADGET=0 */
#ifndef DBG_GADGET
#define DBG_GADGET 1
#endif
#endif

#endif
