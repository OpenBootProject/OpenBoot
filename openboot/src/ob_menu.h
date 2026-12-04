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

#include "apple_accept.h"
#include "nvme_derive.h"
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

/* ---- the Apple-entry accept page (installer plan, 3.2) ----
 * When macOS changes a partition entry outside the Windows area, derive_window refuses (apple-count / apple-entries) and no window opens. The menu then
 * shows what changed, and one physical confirmation stores the accepted digest in NVRAM (ob-apple-accept, bound to this install and to exactly this live
 * set). The offer is made only when every rule except the Apple-set comparison passes on the live disk (derive_window_live_apple), so a changed geometry,
 * a foreign disk or a wrong binding is never offered. The pure side only: the caller supplies the slot, the live GPT view and the geometry, and does the
 * physical confirmation and the write (ob_settings_commit). */
#define OB_ACCEPT_LINES 8

enum ob_accept_state {
    OBAC_NONE,        /* the window derives: nothing to accept */
    OBAC_OFFER,       /* only the Apple set differs and every other rule passes: show the page, INTERNAL is refused until accepted */
    OBAC_ACCEPTED,    /* only the Apple set differs and the stored digest matches this install and this live set */
    OBAC_NOT_OFFERED  /* refused for another reason (why): nothing to accept; the window stays closed */
};

struct ob_accept {
    u8 state;                       /* enum ob_accept_state */
    const char *why;                /* the derive reason (a literal): empty for NONE, apple-count / apple-entries for OFFER and ACCEPTED */
    int ndiff;                      /* differences found (may exceed the lines stored) */
    struct apple_diff_line line[OB_ACCEPT_LINES];
    u8 live_sha[32];                /* the live Apple set digest, valid for OFFER and ACCEPTED */
    u8 install_id[16];
};

/* nv, nv_len: the decoded stored value (ob_settings_apple_accept), NULL when the variable is absent or unreadable. slot NULL: NOT_OFFERED slot-empty. */
void ob_menu_accept_eval(struct ob_accept *out, const struct obslot_view *slot, const struct gpt_view *v, const struct nvme_geom *g, const u8 vgid[16],
                         const u8 *nv, u32 nv_len);

/* Starting the internal system is refused while an accept is on offer (OBAC_OFFER). Every other state starts it as before (a closed window is read-only). */
bool ob_menu_internal_allowed(const struct ob_accept *a);

/* The page text, lines ending in \n; empty (0 returned) unless the state is OFFER. Returns the length. */
u32 ob_menu_accept_page(const struct ob_accept *a, char *out, u32 cap);

/* The physical confirmation's write: one variable ob-apple-accept (our GUID) with the hex text of apple_accept_value(install_id, live_sha) in val
 * (OB_APPLE_ACCEPT_TEXT_LEN + 1 bytes). 0 and *why set unless the state is OFFER; the caller commits with ob_settings_commit. */
u32 ob_menu_accept_vars(const struct ob_accept *a, struct nvb_var *vars, char *val, u32 valcap, const char **why);
/* The clearing form: ob-apple-accept deleted. */
u32 ob_menu_accept_clear_vars(struct nvb_var *vars);

#endif
