/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The debug port's role fix (pure half; hpm_arm.c is the glue, OB_HPM_ROLEFIX in openboot/Makefile switches it).
 *
 * Both Macs on the debug cable are dual-role ports, so the Type-C attach makes one of them source + DFP and the other sink + UFP. The debug link needs the M5
 * as UFP (the M1 is the USB host of our debug device and sends the debugusb VDM). After a re-attach that the M1 started (a reset of its controller) the M5 is
 * the source and the DFP: hpm0 STATUS fd82821000 / DATA 1300009000 with a USB2 cable, ef82821000 / 1100809600 with a Thunderbolt cable (2026-11-19).
 *
 * Nothing in macOS repairs this on the M5: its ports are AppleHPMInterfaceType10, whose policyEnforcementModeFlags (vtable slot 0xe48) is the base class's
 * `return 0xe00002c7`. The role-swap timer exists in AppleHPMInterfaceType3/14/15 only, and there it runs for a partner with VID 0x05ac and a product ID
 * 0x71xx, not for a Mac (kext code). What this module takes from the kext is the command, AppleHPMInterface::roleSwap (kext code):
 *   4CC `SWUF` through the bank-1 mailbox with a one-byte payload 0x00 in 0x09, a one-byte reply read from 0x09 (0 = done, 1 = "swap waited", retried after
 *   1000 ms, anything else = failed), a deadline of 5 s / 3 with reg 0x08 read every 5 ms, `ABRT` when it passes, a `!CMD` cleared with a write of 0.
 * `SWSk` (PD PR_Swap to sink) is TI's name for the power-role twin; the kext has no power-role swap at all, so the chip may not know it (`!CMD`).
 *
 * The decision, at every poll of the hold (HPM_POLL_MS), from registers that read the same with both cables:
 *   role      STATUS 0x1a byte 0: bit 0 plug, bit 5 source, bit 6 DFP; DATA_STATUS 0x5f byte 0: bit 0 data connection, bit 7 UFP (must agree with bit 6).
 *   attach    starts at the first reading with a plug and a data connection, ends at a reading without one (a re-attach started by the M1 passes through
 *             "CC only", plug still set, not through "no plug").
 *   partner   the identity the controller received, reg 0x48 (AppleHPMDeviceHAL::getRXSOPData, kext code: byte 0 bits 2:0 = number of VDOs, VDO 1
 *             the ID Header at bytes 1..4, the product ID at bytes 11..12), read at each poll of a wrong-role attach until it holds one; a Discover
 *             Identity ACK seen in 0x4f counts the same. An "Apple host" has VID 0x05ac and the USB-host bit (31). When neither gave an ID Header, a VDM with
 *             Apple's VID in its header (0x4f / 0x4d: 0x05ac01d2, 0x05ac0112 in the bad attaches) is enough: the partner is an Apple device that talks first.
 *             An ID Header that is not an Apple host's always wins: a display, a dock, a charger, a hub or a foreign host is never asked to swap.
 *   action    DFP -> SWUF; UFP and source -> SWSk. First command HPM_ROLE_SETTLE_MS after the attach started.
 * Bounded: HPM_ROLE_TRIES commands per attach and HPM_ROLE_BOOT_MAX per boot; a `!CMD` ends that command for the boot, a refusal (reply other than 0 and 1)
 * for the attach. A port that is already UFP + sink is never sent anything, so a working link cannot be disturbed.
 * Every attach gets one `hpm: role: attach #N: ...` line that names the roles, the partner evidence and why something was or was not sent.
 *
 * The ladder (2026-11-19, after e15dc60 on hardware: the mailbox works from EL2, and the controller itself answers SWUF with reply 3 within 2 ms):
 *   step a   SWUF; when it is refused and the M5 is the source, SWSk, and after an accepted SWSk SWUF once more.
 *   step b   the data role is still wrong: the M5 re-rolls the attach itself with the port set to sink only. The command is the kext's own `SCfg`
 *            (AppleHPMInterface::disablePort, kext code): payload ee w0 w1 f4 w2 w3 ff, the four 16-bit words taken from reg 0x28 bytes 0x2e..0x31
 *            and 0x34..0x37; the kext disables a port by setting bits 1:0 of each word (and clearing bit 7) and enables it by sending the words back.
 *            Bits 1:0 = 3 is "disabled" there; 0 = "sink only" is TI's meaning of the same field (0 sink, 1 source, 2 dual role, 3 disabled) and is an
 *            inference for this chip, so the step only runs when the words read 2 (dual role) today. Sequence: SCfg disabled (the kext's exact form) ->
 *            the port detaches -> SCfg sink only -> the M1 has to attach as source + DFP -> SCfg with the original words (2 s after the good attach, at
 *            the HPM_ROLE_REATTACH_MS deadline, on any error, and from hpm_role_leave_hold before an OS starts). SCfg is a run-time command: nothing is
 *            written to the controller's flash, and no register other than 0x08/0x09 is written. HPM_ROLE_FORCE_MAX forced re-attaches per boot.
 */
#ifndef HPM_ROLE_CORE_H
#define HPM_ROLE_CORE_H

#include "hpm_arm_core.h"

#define HPM_REG_RX_IDENTITY 0x48
#define HPM_RX_IDENTITY_LEN 13 /* the count byte and three VDOs; one SPMI extended read carries at most 16 bytes (db08afc asked for 25 and every read failed) */

#define HPM_ROLE_SETTLE_MS   1500  /* attach -> first command (macOS's timer for its 0x71xx partners is 1000 ms) */
#define HPM_ROLE_ID_WAIT_MS  10000 /* attach -> the attach line when the partner is still not identified */
#define HPM_ROLE_ID_READS    60    /* reads of 0x48 per attach */
#define HPM_ROLE_CMD_MS      1700  /* a command's deadline: atomic4CC's 5 s / 3 */
#define HPM_ROLE_CMD_POLL_MS 5     /* between two reads of reg 0x08 while a command runs */
#define HPM_ROLE_NEXT_MS     1000  /* after an accepted command or a "waited" reply (roleswapTimeoutCallback re-arms its 1000 ms timer) */
#define HPM_ROLE_GAP_MS      2000  /* after a command that failed on our side (timeout, bus) */
#define HPM_ROLE_TRIES       4     /* commands per attach */
#define HPM_ROLE_BOOT_MAX    16    /* swap commands per boot */

#define HPM_REG_PORT_CFG      0x28
#define HPM_PORT_CFG_OFF      0x2e  /* the ten bytes disablePort keeps: words at +0, +2 (tag 0xee) and +6, +8 (tag 0xf4) */
#define HPM_PORT_CFG_LEN      10
#define HPM_SCFG_LEN          11
#define HPM_ROLE_FORCE_MAX    2     /* forced re-attaches per boot */
#define HPM_ROLE_DETACH_MS    3000  /* SCfg disabled -> the port has no data connection (or this long) -> SCfg sink only */
#define HPM_ROLE_REATTACH_MS  8000  /* SCfg sink only -> the restore at the latest */
#define HPM_ROLE_GOOD_MS      2000  /* the re-attach reads UFP + sink this long -> the restore */
#define HPM_ROLE_RESTORE_TRIES 3

struct hpm_role_bits {
    bool plug, conn, source, dfp, consistent;
};
void hpm_role_bits(const struct hpm_port *p, struct hpm_role_bits *r);

bool hpm_role_id_apple_host(u32 id_header);

enum hpm_role_partner {
    HPM_PARTNER_UNKNOWN,    /* no ID Header and no Apple VDM in this attach */
    HPM_PARTNER_APPLE_HOST, /* ID Header: VID 0x05ac, USB host */
    HPM_PARTNER_APPLE_VDM,  /* no ID Header, a VDM with Apple's VID */
    HPM_PARTNER_OTHER,      /* an ID Header that is not an Apple host's */
};

enum hpm_role_act { HPM_ROLE_NONE, HPM_ROLE_SWUF, HPM_ROLE_SWSK, HPM_ROLE_GAVE_UP, HPM_ROLE_SCFG_OFF, HPM_ROLE_SCFG_SINK, HPM_ROLE_SCFG_RESTORE };
enum hpm_force_phase { HPM_FORCE_IDLE, HPM_FORCE_WAIT_DETACH, HPM_FORCE_WAIT_ATTACH, HPM_FORCE_NEED_RESTORE };

struct hpm_role {
    bool in_attach;
    u32 attach_ms, attaches;
    /* the partner evidence of this attach */
    bool id_valid;
    u32 id_header;
    u16 pid;
    bool apple_vdm;
    u32 vdm_w0;
    u32 id_reads;      /* reads of 0x48 in this attach */
    int id_rc;         /* the last one's code (0 = read) */
    u8 id_n;           /* and its VDO count */
    bool line_done;    /* the attach line is out */
    /* the commands */
    enum hpm_role_act pending; /* a command is in the mailbox */
    u32 pending_ms;
    u32 tries, next_ms;
    bool gave_up, fixed_logged;
    bool stop_swuf, stop_swsk; /* refused in this attach */
    bool no_swuf, no_swsk;     /* "!CMD" in this boot */
    u32 cmds, swuf_ok, swsk_ok, waited, refused, unknown_cmd, failed, fixed;
    bool swuf_second;          /* the SWUF after an accepted SWSk was allowed in this attach */
    /* step b */
    bool have_cfg, cfg_ok;     /* reg 0x28's ten bytes were read; they have the shape the step needs */
    u8 cfg[HPM_PORT_CFG_LEN];
    bool no_force;             /* step b is off for the boot (the words do not read "dual role", SCfg was refused, a restore failed) */
    bool hold_over;            /* an OS was started: no step b any more */
    bool cfg_dirty;            /* an SCfg other than the original words went out and the restore has not been confirmed */
    enum hpm_force_phase phase;
    u32 phase_ms;              /* the phase's deadline */
    bool good_seen;
    u32 good_since_ms;
    u32 forced, scfg_cmds, restore_tries, restore_fail;
};

/* reg 0x28 bytes 0x2e..0x37 as read once per boot (rc != 0: unreadable). Step b needs bits 1:0 of the first word to read 2. */
void hpm_role_cfg(struct hpm_role *s, int rc, const u8 *cfg);
/* The SCfg payload for one of the three SCFG actions. */
void hpm_role_scfg(u8 out[HPM_SCFG_LEN], const u8 cfg[HPM_PORT_CFG_LEN], enum hpm_role_act a);
/* An OS is about to start: step b is over. True when the caller has to send the restore now (and report it with hpm_role_restored). */
bool hpm_role_leave_hold(struct hpm_role *s);
void hpm_role_restored(struct hpm_role *s, bool ok);
/* "a" for the swaps, "b" for the SCfg actions; "SWUF", "SWSk", "SCfg off", "SCfg sink-only", "SCfg restore". */
const char *hpm_role_step_name(enum hpm_role_act a);
const char *hpm_role_label(enum hpm_role_act a);

void hpm_role_init(struct hpm_role *s);
/* A reading of reg 0x48 (rc 0 and len bytes, or rc != 0). */
void hpm_role_identity(struct hpm_role *s, int rc, const u8 *raw, size_t len);
/* A new record in 0x4f or 0x4d (byte 0 = seq/sop/n, then n little-endian words), read while the plug bit is set. */
void hpm_role_rx(struct hpm_role *s, const u8 *raw, size_t len);
enum hpm_role_partner hpm_role_partner(const struct hpm_role *s);
/* The glue should read 0x48 at this poll (after hpm_role_step). */
bool hpm_role_want_identity(const struct hpm_role *s, const struct hpm_port *p);

/* One port reading while no command is pending: what to send now. GAVE_UP once per attach when the roles are still wrong with an Apple partner and nothing more
 * will be sent. */
enum hpm_role_act hpm_role_step(struct hpm_role *s, const struct hpm_port *p, u32 now_ms);
/* The attach line, once per attach: true when it is due, the text (`hpm: role: attach #2: M5 is DFP+source, partner ...: ...`) in buf. *act = the fix will send
 * commands for this attach. */
bool hpm_role_attach_line(struct hpm_role *s, const struct hpm_port *p, u32 now_ms, char *buf, size_t n, bool *act);

/* hpm_cc_begin returned rc for action a: HPM_OK makes it pending, anything else is a failed command. */
void hpm_role_issued(struct hpm_role *s, enum hpm_role_act a, int rc, u32 now_ms);
/* The pending command's deadline passed. */
bool hpm_role_cmd_expired(const struct hpm_role *s, u32 now_ms);
/* The pending command ended: rc = HPM_OK (result = the reply byte of 0x09, 0xff when it could not be read), HPM_E_REJECTED ("!CMD"), HPM_E_TIMEOUT, HPM_E_IO.
 * Returns the action it was. */
enum hpm_role_act hpm_role_done(struct hpm_role *s, int rc, u8 result, u32 now_ms);
/* True once per attach when a command was sent and the port now reads UFP + sink. */
bool hpm_role_fixed_now(struct hpm_role *s, const struct hpm_port *p);

const char *hpm_role_op(enum hpm_role_act a);
const char *hpm_role_result_name(u8 result);
/* "M5 is DFP+source" and the three others, "role bits disagree". */
const char *hpm_role_text(const struct hpm_port *p);
/* The partner evidence: `Apple host (id 0xd50005ac pid 0x7314)`, `Apple (VDM 0x05ac01d2; 0x48 reads=4 rc=0 n=0)`, `not an Apple host (id 0x...)`,
 * `not identified (0x48 reads=40 rc=0 n=0, no Apple VDM)`. */
int hpm_role_fmt_partner(char *buf, size_t n, const struct hpm_role *s);
/* kind 0: `hpm: role: step a: SWUF #1 sent (M5 is DFP+source, partner ..; status=.. data=.. mode=..)`
 * kind 1: `hpm: role: step a: SWUF #1 rc=0 ok result=0x00 ok after 35 ms claim=0x00000000: <what follows>`
 * kind 2: `hpm: role: M5 is DFP+source, partner ..: gave up after 2 commands in this attach (5 in the boot), port left as it is (status=..)`
 * kind 3: `hpm: role: fixed, M5 is UFP+sink after 2 commands in this attach (status=..)` */
int hpm_role_fmt(char *buf, size_t n, int kind, enum hpm_role_act a, const struct hpm_role *s, const struct hpm_port *p, int rc, u8 result, u32 ms, u32 claim);

#endif
