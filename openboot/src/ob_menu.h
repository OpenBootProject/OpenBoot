/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The boot menu's pure side (design Amendment 1, Am1.1, with the maintainer's overrides of 2026-11-11): the entries, which of them can be
 * the default, which entry the stored default names, the record an entry starts, and the NVRAM variables one action writes. No
 * hardware here; ui_model.c and uefi_launch.c call it, the writer is ob_settings_commit() (ob_settings_write.h).
 *
 * The kind of an entry is also its slot on the Boot page (UIB_* in ui.h), in this order.
 */

#ifndef OB_MENU_H
#define OB_MENU_H

#include "nvram_build.h"
#include "ob_settings.h"
#include "types.h"

/* WIN_ESP: an operating system that boots from an ESP of the internal disk named by its partition GUID (today the window's ESP, Windows);
 * USB: the medium the payload's own USB host stack found. FIRMWARE and OPTIONS are not operating systems. */
enum ob_entry_kind { OBE_WIN_ESP, OBE_USB, OBE_MACOS, OBE_FIRMWARE, OBE_OPTIONS, OBE_KINDS };

struct ob_entry {
    u8 kind;
    bool present;
    u8 esp[16]; /* the ESP's partition GUID (GPT byte order) for WIN_ESP and USB; all zero when not known */
    char name[24];
};

enum ob_action { OBA_MAKE_DEFAULT, OBA_TOGGLE_AUTOBOOT, OBA_START };

/* An operating system that is there and can be named: an ESP entry with a known GUID, or macOS. Never the firmware menu or Options. */
bool ob_menu_can_default(const struct ob_entry *e);

/* Index of the entry the stored default names, -1 when none does (the GUID is on no present entry, macOS is absent) or s has no default. */
int ob_menu_default(const struct ob_entry *e, u32 n, const struct ob_settings *s);

/* What starting e does: OBS_FIRMWARE launches the firmware with the record in *target / esp (INTERNAL + esp, REMOVABLE + esp, MENU with esp zero);
 * OBS_MACOS is the macOS one-shot (bootmac_ui_restart), no record; OBS_NONE: nothing (Options). *target and esp are set only for OBS_FIRMWARE. */
enum ob_start { OBS_NONE, OBS_FIRMWARE, OBS_MACOS };
enum ob_start ob_menu_start(const struct ob_entry *e, u32 *target, u8 esp[16]);

/* The variables one action writes into vars (values into vbuf, each OB_NV_VALUE_MAX + 1 bytes); returns how many. 0 is a refusal when
 * *why is set, and "nothing to write" when it is NULL. e may be NULL for TOGGLE_AUTOBOOT and START. */
u32 ob_menu_action_vars(enum ob_action a, const struct ob_entry *e, const struct ob_settings *s, struct nvb_var *vars,
                        char vbuf[][OB_NV_VALUE_MAX + 1], u32 max, const char **why);

/* The Settings page's Save: ob-timeout for secs (0 deletes it). Same return rules as ob_menu_action_vars; secs above 30 is refused. */
u32 ob_menu_timeout_vars(u8 secs, const struct ob_settings *s, struct nvb_var *vars, char vbuf[][OB_NV_VALUE_MAX + 1], u32 max,
                         const char **why);

/* The line under the entry row: why the stored default starts nothing ("Default <name> {184DEB02...} is not on this disk"), or the first
 * ob- variable that does not parse. Empty (and 0 returned) when there is nothing to say. Returns the length. */
u32 ob_menu_banner(const struct ob_entry *e, u32 n, const struct ob_settings *s, char *out, u32 cap);

#endif
