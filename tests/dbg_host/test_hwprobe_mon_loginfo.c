// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The same tests as test_hwprobe_mon.c, built as the AGX_LOG_IN_INFO=1 image is (H2-INIT6 info-at-stop):
 * `info` appends the validated hwprobe agxlog answer; the flag-off hwprobe_mon group pins the default. */
#define AGX_LOG_IN_INFO 1
#include "test_hwprobe_mon.c"
