/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* OB_STANDALONE (make OB_STANDALONE=1, default 0): this object reads OpenBoot's NVRAM settings and the boot policy may autoboot the stored default. build/dbg_cfg.h
 * carries it as 0 or 1; the host builds of the UI and of the debug core have none of it and get 0, unless a test names it on its command line. */

#ifndef OB_STANDALONE_H
#define OB_STANDALONE_H

#ifndef OB_STANDALONE
#if defined(DBG_HOST) || defined(UI_HOST)
#define OB_STANDALONE 0
#else
#include "dbg/dbg_config.h"
#endif
#endif

/* OB_SECUREBOOT_DEFAULT (make OB_SECUREBOOT_DEFAULT=1, default 0): the internal-Windows boot asks for Secure Boot ON without a command-line token (boot_policy.h boot_secureboot_wanted) */
#ifndef OB_SECUREBOOT_DEFAULT
#define OB_SECUREBOOT_DEFAULT 0
#endif

#endif
