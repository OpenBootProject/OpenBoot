/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The boot policy (design A4, A6): menu or auto-boot, and which volume the firmware is told to boot. Pure; the inputs are gathered in uefi_launch.c. */

#ifndef BOOT_POLICY_H
#define BOOT_POLICY_H

#include "dbg_hold.h"
#include "ob_menu.h"
#include "ob_settings.h"
#include "types.h"

/* the handoff's targets (uefi/OpenBootPkg/Include/OpenBootHandoff.h, same spelling) */
#ifndef OPENBOOT_BOOT_TARGET_AUTO
#define OPENBOOT_BOOT_TARGET_AUTO      0U
#define OPENBOOT_BOOT_TARGET_INTERNAL  1U
#define OPENBOOT_BOOT_TARGET_REMOVABLE 2U
#define OPENBOOT_BOOT_TARGET_MENU      3U
void boot_layout_loader(const struct ob_settings *set, u32 target, const u8 esp[16], u8 out[96]);

#endif

#define BOOT_FAILS_TO_MENU 3 /* consecutive failed boots after which an unattended boot stops in the menu */
#define BOOT_CODE_NO_FD    6 /* E6: the embedded FD is bad */

enum boot_action { BOOT_MENU, BOOT_AUTOBOOT };

/* why a MENU result is a menu (BOOT_WHY_NONE: an autoboot, or the E6 stop) */
enum { BOOT_WHY_NONE, BOOT_WHY_AUTOBOOT_OFF, BOOT_WHY_NO_DEFAULT, BOOT_WHY_DEFAULT_MISSING, BOOT_WHY_KEY, BOOT_WHY_FAILS, BOOT_WHY_DEV, BOOT_WHY_MACOS_NO_WRITE, BOOT_WHY_DEBUG };

struct boot_in {
    enum hold_verdict hold;
    u32 resume;                        /* OB_RESUME_* flags of the old proxy hold: nothing sets them now */
    bool debug_hold;                   /* a host is present (HOLD_DEBUG) and `boot auto` has not been said: the host drives, nothing autoboots */
    bool use_settings;                 /* OB_STANDALONE object, not HELD, no ob. token (ob_cmdline_any) */
    const struct ob_settings *set;     /* NULL unless use_settings */
    bool default_found;                /* ob_menu_default() >= 0 */
    u8 default_kind;                   /* enum ob_entry_kind of that entry (OBE_WIN_ESP when none) */
    bool key_menu;                     /* Space seen in the window */
    bool chosen;                       /* a menu entry or the stored default picked the target of this start (it gets a boot-policy record) */
    bool fd_ok;
    const char *cmd_boot, *cmd_target; /* values of ob.boot / ob.target, or NULL */
    u8 fails;                          /* set->fail_count when use_settings, else 0 */
    bool macos_write_ok;               /* the build may write settings (OB_SETTINGS_WRITE): the macOS default is an unattended NVRAM write (its count and alt-boot-volume) */
};

struct boot_out {
    enum boot_action action;
    u32 target; /* OPENBOOT_BOOT_TARGET_* */
    u8 code;    /* 0 or BOOT_CODE_NO_FD */
    u8 why;     /* BOOT_WHY_*, for a MENU */
    u8 entry;   /* enum ob_entry_kind the settings' default names (an AUTOBOOT of the settings); OBE_WIN_ESP otherwise */
    u8 esp[16]; /* that entry's partition GUID (GPT order): the record's EspGuid; all zero = the window's, or none (macOS) */
};

#define MENU_KEY_MIN_MS 500u
#define UEFI_AUTOLAUNCH_DELAY_MS 10000u /* after the paced usb-drd2 bring-up (starts 3 s after openboot_usb_start, about 3 s plus the port wait), so both host ports are handed over */

/* pure: when the autoboot fires, in ms after the main loop started: the latest of the host hand-over wait, one keyboard report period after the
 * keyboard came up (kbd_ready false: the keyboard is not counted, a dead MTP never holds the boot back) and ob-timeout. */
u32 boot_launch_at_ms(bool kbd_ready, u32 kbd_ready_ms, u8 timeout_s);

/* pure: the banner line for a MENU's why (the empty string, length 0, for a why that needs none: ob_menu_banner names a missing default). fail_code
 * and fails are the stored ob-lastfail. Returns the length. */
u32 boot_why_text(u8 why, u8 fail_code, u8 fails, char *out, u32 cap);

void boot_policy(const struct boot_in *in, struct boot_out *out);

/* true when the inputs name a target themselves (ob.target=auto|internal|removable|menu, the removable resume flag, a menu entry or the stored default
 * that started this boot): only then does the firmware get a boot-policy record; a development image with no instruction hands over the handoff it always did. */
bool boot_policy_names_target(const struct boot_in *in);

/* The target the firmware is told to boot, and whether the layout gets a boot-policy record at all (false: nothing asked for one). set/set_target: the
 * target a uefi_autoboot call stored, applied only when something asked for a record. INTERNAL needs the vANS window and a configured ESP GUID
 * (has_window): without them it becomes AUTO and *downgraded is set so the caller says so on the console. */
bool boot_layout_target(const struct boot_in *in, bool set, u32 set_target, bool has_window, u32 *target, bool *downgraded);

/* The partition GUID the record carries: the chosen entry's when there is one, else (a token or a resume flag) the window's ESP when there is a
 * window. A REMOVABLE record without a chosen entry names none: the firmware would look for a stick with the internal ESP's GUID and find no stick. */
void boot_layout_esp(u32 target, const u8 chosen[16], const u8 window[16], bool has_window, u8 esp[16]);

void boot_layout_loader(const struct ob_settings *set, u32 target, const u8 esp[16], u8 out[96]);

/* Secure Boot for this boot. cmd is the boot command line's ob.secureboot value (SB_CMD_*), monitor_on the monitor's ob.secureboot=on|1 flag, default_on
 * the build's OB_SECUREBOOT_DEFAULT, has_record/target the boot-policy record the layout carries. An explicit on (either source) wins; else an explicit
 * off; else (nothing, or a value not understood: the build's policy decides, never half-on) the default applies to the INTERNAL target of a record only. */
enum { SB_CMD_NONE, SB_CMD_ON, SB_CMD_OFF, SB_CMD_BAD };
u32 boot_secureboot_cmd(const char *value); /* NULL: SB_CMD_NONE; "1"/"on": ON; "0"/"off": OFF; anything else: BAD */
bool boot_secureboot_wanted(u32 cmd, bool monitor_on, bool default_on, bool has_record, u32 target);

/* The boot policy a monitor host asks for in one `uefi prepare` / `uefi launch` (target=auto|internal|removable [esp=<guid>] [loader=<path>], words separated
 * by single spaces, in any order, each at most once). esp: GPT order bytes, all zero when none was given (the layout then names the window's ESP, or none
 * for removable). loader: the NUL terminated path, empty when none; it needs an esp. */
struct boot_launch_policy {
    u32 target; /* OPENBOOT_BOOT_TARGET_AUTO, _INTERNAL or _REMOVABLE */
    bool has_esp;
    u8 esp[16];
    u8 loader[96];
    bool has_target; /* false when the words were only dbgcore=give: no boot-policy record is made */
    bool dbg_give;   /* dbgcore=give (test images): park the debug core and give its cpu to the guest, see uefi_launch.c */
};

/* pure: parses text into *p; NULL when it is a policy, else the reason it is not (a static string for the monitor's reply; *p is then unspecified).
 * Refused: no target=, an unknown word or value (target=menu included), a word twice, a bad GUID text, a loader that OpenBootLoaderPath.h does not accept,
 * a loader without an esp. */
const char *boot_launch_parse(const char *text, struct boot_launch_policy *p);

/* One start of the guest from the boot core (unattended autoboot and the menu's "Windows (internal)"). prepare builds the handoff (uefi_prepare); when
 * need_window, the vANS window is then prepared (S1 bring-up and el2_nvme_med_prepare, which validates the disk's GPT against the configured window)
 * and tested: a window that is not ok refuses the start and nothing is launched. launch (uefi_launch) returns only when it refused. */
struct boot_start_ops {
    void *ctx;
    int (*prepare)(void *ctx);                         /* the handoff size, < 0 refuses */
    void (*window_prepare)(void *ctx);                 /* a no-op after the first call: boot_window_once */
    bool (*window_ok)(void *ctx, const char **reason); /* the verdict of that prepare, and its reason */
    int (*launch)(void *ctx, int prepared);            /* prepared: what prepare returned */
};
enum boot_start { BOOT_START_RETURNED, BOOT_START_PREPARE_FAILED, BOOT_START_WINDOW_REFUSED };

/* *rc: the prepare's result when it failed. *reason: the window's reason when it refused. */
enum boot_start boot_start(const struct boot_start_ops *ops, bool need_window, int *rc, const char **reason);

/* The window is prepared once per boot, whoever gets there first (the start above or uefi_launch itself, the monitor's path): a second
 * el2_nvme_med_prepare would allocate a second shadow and re-initialise the mediator. */
void boot_window_once(bool *done, void (*prepare)(void *ctx), void *ctx);

/* The ranges the mediator checks guest DMA against, as one prepare of the handoff gave them: the guest RAM and the RAM media's reservation (0 0 for none).
 * The mediator is prepared by the start's early uefi_prepare, uefi_launch prepares again: when the second handoff differs (the media staged in between,
 * the GOP buffer withheld or not) the DMA bounds would be stale, and the launch is refused. Nothing in the mediator can be re-prepared. */
struct boot_win_ranges {
    u64 ram_base, ram_size, media_base, media_size;
};

/* true when no window was prepared (taken is NULL) or the two agree */
bool boot_win_ranges_ok(const struct boot_win_ranges *taken, const struct boot_win_ranges *now);

/* The launch's check of the handoff it jumps with, run at each prepare that can follow the mediator's (before the USB hand-over, and again after
 * it, which re-prepares when a port was dropped): 0 when boot_win_ranges_ok, else say(ctx, taken, now) once (the console line) and -EL2_OVERLAP. */
int boot_win_ranges_verdict(const struct boot_win_ranges *taken, const struct boot_win_ranges *now,
                            void (*say)(void *ctx, const struct boot_win_ranges *taken, const struct boot_win_ranges *now), void *ctx);

#endif
