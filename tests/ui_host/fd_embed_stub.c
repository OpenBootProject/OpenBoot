// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* fd_embed_ok for the OB_STANDALONE build of the UI model: the test says whether the boot object carries a good FD. */
#include "types.h"
int uih_fd_ok;
bool fd_embed_ok(void) { return uih_fd_ok != 0; }
