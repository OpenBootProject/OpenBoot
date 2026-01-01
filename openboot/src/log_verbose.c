/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#include "log_verbose.h"

/* All subsystems quiet until the monitor asks (`log verbose <subsystem> on`). */
volatile u32 log_verbose_mask;
