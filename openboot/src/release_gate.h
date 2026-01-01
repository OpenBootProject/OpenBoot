/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * Makes `#ifndef RELEASE` mean something in the units of the obhid claim and the debug test-input registration: el2_obhid.c (which gets
 * this header through el2_obhid.h), el2_guest_cfg.c, el2_guest.c and dbg/dbg_mon.c. `make RELEASE=1` puts `#define RELEASE` only into
 * build/build_cfg.h, never into CFLAGS (a global -DRELEASE would also change kboot.c, which is not this stream's), so a unit that tests
 * RELEASE includes this header first, the way display.c includes build_cfg.h. The Makefile's -MMD dependency on the generated header
 * makes a switch of RELEASE rebuild these units. tests/dbg_host/check_release_gate.sh compiles them both ways (objects only) and fails
 * if a gate does not take effect.
 *
 * Host tests build with -DDBG_HOST and have no build/build_cfg.h: they never define RELEASE, unless a test names it on its command line.
 */
#ifndef RELEASE_GATE_H
#define RELEASE_GATE_H

#ifndef DBG_HOST
#include "../build/build_cfg.h"
#endif

#endif
