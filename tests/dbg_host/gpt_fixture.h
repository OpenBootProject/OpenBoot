// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* A CRC-valid 4Kn GPT of the M5 disk, as the 11 raw blocks the policy units read, plus the helpers to edit it. */
#ifndef GPT_FIXTURE_H
#define GPT_FIXTURE_H

#include <stddef.h>
#include "nvme_gpt.h"

#define GFX_WIN_FIRST 0xA000100ull
#define GFX_WIN_LAST 0xE7798FFull

#define GFX_ESP "C12A7328-F81F-11D2-BA4B-00A0C93EC93B"
#define GFX_MSR "E3C9E316-0B5C-4DB8-817D-F92DF00215AE"
#define GFX_BASIC "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7"
#define GFX_WINRE "DE94BBA4-06D1-4D40-A16A-BFD50179D6AC"
#define GFX_LINUX "0FC63DAF-8483-4772-8E79-3D69D8477DE4"

/* NSZE 0xE8F5C29, backup array 0xE8F5C24, backup header 0xE8F5C28, last usable 0xE8F5C23. Slots 0-3 are Apple (OBLLLOG is the
 * Basic Data entry in slot 2); with_windows adds ESP, MSR, Basic Data and WinRE in slots 4-7 filling GFX_WIN_FIRST..GFX_WIN_LAST.
 * v is what gpt_read returns for it. */
void gfx_m5(struct gpt_raw *r, struct gpt_view *v, bool with_windows);

/* Recomputes both array CRCs and both header CRCs from the blocks as they are. */
void gfx_recrc(struct gpt_raw *r);

/* Writes a 128-byte entry from GUID texts, with an empty name. */
void gfx_entry(u8 e[128], const char *type, const char *uniq, u64 first, u64 last);

/* ll_gpt_read_fn over a struct gpt_raw as ctx: the 11 blocks, nothing else. */
int gfx_rd(void *ctx, u64 off, void *buf, size_t n);

#endif
