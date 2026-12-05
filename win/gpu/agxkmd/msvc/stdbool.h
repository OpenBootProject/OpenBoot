// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Build shim for the EWDK cl build only, see stdint.h in this directory. */
#ifndef AGX_MSVC_STDBOOL_H
#define AGX_MSVC_STDBOOL_H

#define bool  _Bool
#define true  1
#define false 0
#define __bool_true_false_are_defined 1

#endif
