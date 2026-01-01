/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The pure half of the hpm0 debug-mux arming (hpm_arm.c is the glue to the SPMI transport, hpm_debug.c).
 *
 * The M5's USB-C port controllers are sn201202x parts on SPMI. macOS arms the debug mux from AppleHPM::enterDebugMode by sending the 4CC "KDP " to the
 * chip, and force-UFP is the 4CC "UFPf" with the one payload byte 0x81 . The sequence this
 * module sends, in this order, to hpm0 only:
 *   1. UFPf, payload 0x81  (force the USB device role)
 *   2. "KDP "              (enter debug mode)
 * Both go through the bank-1 mailbox: command/claim register 0x08, payload window 0x09, the opcode as plain ASCII on the wire (not reversed), reg 0x08
 * reading 0 when the chip accepted it and "!CMD" when it refused it (observation, 16.2). "PACA" (delay UVDM) is an SMC key (startSMCDelayUVDM), not a chip
 * command: it is not sent from here (hpm_arm.c says why).
 *
 * The only registers this code writes are 0x08 and 0x09 (hpm_write_allowed). Register 0x18 (the interrupt clear, which the SMC acknowledges events
 * through) and every other register are never written, so a polling or arming mistake cannot acknowledge an event the SMC waits for.
 *
 * Reading: STATUS 0x1a (5 bytes), DATA_STATUS 0x5f (5 bytes), MODE 0x03 (4 bytes ASCII). The data-status bits are the kext's (from the
 * static analysis of setDataStatus): bit 4 or 5 a USB connection (USB2), bit 5 USB3, bit 7 data role (1 = UFP), bit 8 DP, bit 16 or 23 Thunderbolt. STATUS bit 0
 * is "plug present". A port with a plug and no USB connection is "CC only": the partner answers the power-delivery identity, nothing carries USB2 (the
 * M1 sees profile B or UFP and no device).
 */
#ifndef HPM_ARM_CORE_H
#define HPM_ARM_CORE_H

#include "stdbool.h"
#include "types.h"

#define HPM_REG_MODE        0x03
#define HPM_REG_CMD         0x08
#define HPM_REG_DATA        0x09
#define HPM_REG_STATUS      0x1a
#define HPM_REG_POWER_STATE 0x20
#define HPM_REG_DATA_STATUS 0x5f

#define HPM_CLAIM_REJECT 0x444d4321u /* "!CMD", little endian: the chip refused the command */

/* The pure functions reach the chip only through these, and write only the registers hpm_write_allowed names. 0 or -1. */
struct hpm_io {
    int (*read)(void *ctx, u8 reg, u8 *buf, size_t len);
    int (*write)(void *ctx, u8 reg, const u8 *buf, size_t len);
    void (*pause)(void *ctx); /* the spacing between two reads of the same register while it is polled; nothing waits for a fixed time */
    void *ctx;
};

/* Only the command register and its payload window: nothing else is ever written (0x18 above all: the SMC acknowledges events through it). */
bool hpm_write_allowed(u8 reg);

enum hpm_rc {
    HPM_OK = 0,
    HPM_E_IO = -1,        /* a register read failed */
    HPM_E_BUSY = -2,      /* another owner holds the mailbox and ABRT did not free it */
    HPM_E_PAYLOAD = -3,   /* the payload write failed */
    HPM_E_WRITE = -4,     /* the opcode write failed */
    HPM_E_POLICY = -5,    /* a write to a register other than 0x08 and 0x09 was refused */
    HPM_E_REJECTED = -100, /* reg 0x08 read "!CMD" */
    HPM_E_TIMEOUT = -101, /* reg 0x08 never changed within HPM_POLLS reads */
};
#define HPM_E_PENDING (-102) /* hpm_cc_check: the opcode is still in reg 0x08, the chip has not answered yet */
const char *hpm_rc_name(int rc);

#define HPM_POLLS 500 /* reads of reg 0x08 per command, each a register read plus the glue's 50 us pause: about 100 to 150 ms, what the kext's IECS path allows */

/* One 4CC through the bank-1 mailbox (observation): read the claim (a foreign claim gets "ABRT"), payload to 0x09, the opcode to 0x08, poll 0x08.
 * *claim receives the last value read from 0x08 (0 when it was never read). HPM_OK when the chip cleared the register. A "!CMD" is left as it is. */
int hpm_cc_exec(const struct hpm_io *io, const char op[4], const u8 *data, u8 len, u32 *claim);

/* The same command in two halves, for a caller that must not wait in one place (the role fix, hpm_arm.c): AppleHPM::atomic4CC gives a command 5 s / 3 with a read
 * of reg 0x08 every 5 ms, hpm_cc_exec about 0.15 s.
 *   hpm_cc_begin  the claim (a foreign claim gets "ABRT"), the payload to 0x09, the opcode to 0x08. HPM_OK = the opcode is written.
 *   hpm_cc_check  one read of 0x08: HPM_OK = the chip cleared it (the reply is in 0x09), HPM_E_PENDING = not yet, HPM_E_REJECTED = "!CMD", and the register
 *                 is cleared with a write of 0 as atomic4CC does, HPM_E_IO.
 *   hpm_cc_abort  the deadline passed: "ABRT" to 0x08, as atomic4CC does, then 0 when the chip left the "ABRT" there. *claim = the last value read. */
int hpm_cc_begin(const struct hpm_io *io, const char op[4], const u8 *data, u8 len, u32 *claim);
int hpm_cc_check(const struct hpm_io *io, u32 *claim);
int hpm_cc_abort(const struct hpm_io *io, u32 *claim);

struct hpm_step {
    const char *name;
    char op[4]; /* the bytes on the wire, first character first */
    u8 data[1];
    u8 len;
};
/* The arming sequence, in order. */
const struct hpm_step *hpm_arm_steps(size_t *n);

#define HPM_MAX_STEPS 4

struct hpm_arm_result {
    int rc;          /* HPM_OK, or the code of the first step that failed */
    const char *cmd; /* that step's name, NULL when all went through */
    u32 claim;       /* reg 0x08 as the last step left it */
    u32 steps_ok;
    u32 steps_run;   /* steps tried: a refused step does not stop the next one (the chip may take one command and not the other), anything else does */
    int step_rc[HPM_MAX_STEPS]; /* the code of each step tried */
};
int hpm_arm_run(const struct hpm_io *io, struct hpm_arm_result *r);

/* One reading of the port: STATUS, DATA_STATUS, MODE. */
struct hpm_port {
    u8 status[5];
    u8 data[5];
    u8 mode[4];
};
/* 0, or HPM_E_IO with *bad the register that could not be read (read only). */
int hpm_sample(const struct hpm_io *io, struct hpm_port *p, u8 *bad);

struct hpm_fields {
    bool plug, usb2, usb3, dp, tbt, ufp;
};
void hpm_decode(const struct hpm_port *p, struct hpm_fields *f);
/* A plug and no USB connection (see above). */
bool hpm_port_cc_only(const struct hpm_port *p);
bool hpm_port_equal(const struct hpm_port *a, const struct hpm_port *b);

/* The watch: what the main loop does with each reading. A change is counted and logged; entering the CC-only state starts an episode, and an episode
 * that is still CC-only HPM_CC_SETTLE_MS later asks for one re-arm (a plug-in is CC-only for a moment before USB is up: the delay lets that pass).
 * At most one re-arm per episode, HPM_REARM_MIN_GAP_MS apart and HPM_REARM_MAX in a boot. */
#define HPM_POLL_MS          250
#define HPM_POLL_BACKOFF_MS  3000 /* after HPM_POLL_FAILS reads in a row failed */
#define HPM_POLL_FAILS       3
#define HPM_CC_SETTLE_MS     3000
#define HPM_REARM_MIN_GAP_MS 10000
#define HPM_REARM_MAX        8

struct hpm_watch {
    struct hpm_port last;
    bool have;
    bool in_cc; /* the state is CC-only */
    bool rearmed_this_episode;
    u32 cc_since_ms;
    bool have_arm;
    u32 last_arm_ms;
    u32 changes, rearms;
};

enum hpm_act { HPM_ACT_NONE, HPM_ACT_CHANGED, HPM_ACT_REARM };

/* The first reading seeds the watch. *prev gets the reading before this one (the same as cur on the first). */
enum hpm_act hpm_watch_step(struct hpm_watch *w, const struct hpm_port *cur, u32 now_ms, struct hpm_port *prev);
/* The boot-time arm ran at now_ms: the first re-arm keeps its distance from it. */
void hpm_watch_armed(struct hpm_watch *w, u32 now_ms);
/* How long the CC-only episode has lasted, 0 outside one. */
u32 hpm_watch_cc_ms(const struct hpm_watch *w, u32 now_ms);

/* The poll schedule: the next poll's time after one that succeeded or failed (fails = reads in a row that failed, including this one). */
u32 hpm_poll_next(u32 now_ms, u32 fails);
bool hpm_poll_due(u32 now_ms, u32 next_ms);

/* The console text. `hpm: debug mux armed (mode=APP status=.. data_status=..)` / `hpm: debug mux arm FAILED (UFPf rc -100 rejected; mode=.. status=.. data_status=..)`,
 * a second failed step named before the state: `(UFPf rc -100 rejected; KDP rc -100 rejected; mode=..)` (p NULL: the readback failed, the state part says so).
 * Returns the length or what snprintf does. */
int hpm_fmt_arm(char *buf, size_t n, const struct hpm_arm_result *r, const struct hpm_port *p);
/* `status=0db20c1000 data=0000000000 mode=APP`, and the same decoded after it as `plug=1 usb2=0 usb3=0 dp=0 tbt=0 ufp=0` when decode is set. */
int hpm_fmt_port(char *buf, size_t n, const struct hpm_port *p, bool decode);
/* `plug=1 usb2=0 usb3=0 dp=0 tbt=0 ufp=0` */
int hpm_fmt_flags(char *buf, size_t n, const struct hpm_port *p);
/* The on-screen line for a change of the port, the state first and then why it changed: `CC-only, plug in (status=.. data=.. mode=APP)`, `USB2, was CC-only (..)`,
 * `no plug, unplug (..)`, `CC-only, mode APP->DBMa (..)`, `USB3+DP, status bits changed (..)`. The states are no plug, CC-only, USB2, USB3, with +DP and +TBT added. */
int hpm_fmt_event(char *buf, size_t n, const struct hpm_port *prev, const struct hpm_port *cur);
/* 1 (info) or 2 (warn: the port is CC-only and not just plugged in), the UI's UIL_INFO and UIL_WARN. */
int hpm_event_level(const struct hpm_port *prev, const struct hpm_port *cur);
/* `status 0db20c1000->0db2001000 data .. mode ..`: only the parts that differ, and "same" when none does. */
int hpm_fmt_diff(char *buf, size_t n, const struct hpm_port *a, const struct hpm_port *b);

/* `hpm vdm` (read only): the received-VDM registers as the controller returns them. A 0x4f read is byte0 = seq (bits 7:5), sop (bits 4:3), nwords (bits 2:0),
 * then little-endian 32-bit words. Writes `seq=<n> sop=<n> n=<n> w0=0x........ w1=0x........` (the words that fit in len bytes, at most 7; n is printed as read). */
int hpm_fmt_vdm_rx(char *buf, size_t n, const u8 *raw, size_t len);
/* Lower-case hex of b[0..len). */
int hpm_fmt_hex(char *buf, size_t n, const u8 *b, size_t len);

/* The VDM watch (read only): the main loop reads 0x4f (9 bytes) and 0x4d (9 bytes, hardware 2026-11-13: the SVDM the host sent lands in 0x4d with the same record
 * layout as 0x4f) at each poll and logs any change of the raw bytes. The first reading is the baseline. */
#define HPM_REG_VDM_RX    0x4f
#define HPM_REG_VDM_MBOX  0x4d
#define HPM_VDM_RX_LEN    9
#define HPM_VDM_MBOX_LEN  9
#define HPM_VDM_MAX       9

struct hpm_vdm_watch {
    u8 last[HPM_VDM_MAX];
    u8 len;
    bool have;
    u32 changes; /* readings that differed from the one before (the baseline is not one) */
};
enum hpm_vdm_ev { HPM_VDM_NONE, HPM_VDM_BASELINE, HPM_VDM_CHANGED };
/* One reading of len (<= HPM_VDM_MAX) bytes: BASELINE for the first, CHANGED when any byte differs from the last, else NONE. */
enum hpm_vdm_ev hpm_vdm_step(struct hpm_vdm_watch *w, const u8 *raw, size_t len);
/* The name of a known debug VDM in a 0x4f or 0x4d record (w0=0x05AC8012 with w1=0x01824606 "debugusb"; w1 with action 0x4606 and bit 25 set "debugusb-exit"; w1
 * alone: 0x01840306 "serial", 0x00000105 "reboot", 0x00000106 "dfu"), NULL otherwise or when the record is shorter than two words. */
const char *hpm_vdm_tag(const u8 *raw, size_t len);
/* True for the tag "debugusb" (the VDM that makes macOS-side tools ask for the debug USB link), false for NULL and every other tag. */
bool hpm_vdm_tag_is_debugusb(const char *tag);
/* The tick's watch of 0x4d when no debug core listens (all-cores plan, a late debugusb into a DARK boot): the first reading is the baseline, and a reading tagged debugusb, baseline
 * or changed, latches (sticky). A baseline record may be stale; for the TX-only relay a stale latch costs nothing (a FIFO nobody reads fills and the relay stops at TX_FREE 0). */
struct hpm_tick_watch {
    struct hpm_vdm_watch w;
    bool latched;
    u32 reads;
};
bool hpm_tick_watch_step(struct hpm_tick_watch *t, const u8 *raw, size_t len);

/* What a reading of 0x4d means for the native KIS service (native_kis_core.h): NEV_RECORD for a CHANGED reading tagged debugusb, NEV_BOOT_RECORD for a BASELINE reading tagged
 * debugusb (it may be stale), -1 for any other tag, NULL or HPM_VDM_NONE. */
int hpm_vdm_native_event(enum hpm_vdm_ev ev, const char *tag);
/* The event text (no `hpm: ` prefix): for reg 0x4f `vdm rx[ at boot] seq=3 sop=0 n=2 w0=0x05ac8012 w1=0x01824606 (debugusb)`, for 0x4d the same with `rx(0x4d)` and
 * the raw bytes after the tag: `vdm rx(0x4d)[ at boot] seq=1 sop=0 n=2 w0=0x05ac8012 w1=0x01824606 (debugusb) raw=221280ac05...`. */
/* The hold detector's host-present evidence (read only): true when byte 0 of STATUS (0x1a) has the plug bit set AND the 0x4d record (mlen >= HPM_VDM_MBOX_LEN) is tagged "debugusb"
 * ("debugusb-exit", every other tag, a short or NULL record, an unplugged port: false). The record is not aged: a fresh boot reads 0x4d empty (366 of 366 boots in the hardware
 * archive), so one that is there was sent since the controller last reset, and the plug bit keeps it from holding a boot whose cable is out. */
bool hpm_debugusb_record(const u8 *status, size_t slen, const u8 *mbox, size_t mlen);
int hpm_fmt_vdm_event(char *buf, size_t n, u8 reg, const u8 *raw, size_t len, bool baseline);

/* The deaf-boot trace (read only, 2026-11-18): after a Windows session the first debugusb of the next boot sometimes never reaches the port controller (reset-path.md,
 * outcome-table.md). A deaf boot left nothing but screen photos; this is what it should leave in the console and the lifeline ring: every HPM_TRACE_MS, for the first
 * HPM_TRACE_MAX lines of a boot, the controller's own state (reg 0x20 power state, 0x14 the interrupt event bytes, 0x1a status, 0x5f data status, 0x03 mode) and the
 * PMU crumb iBoot left (boot_stage, error_count, error_stage: boot_crumbs_core.h). Reads only: nothing here writes a register of the chip or of the PMU. */
#define HPM_REG_INT_EVENT 0x14
#define HPM_INT_EVENT_LEN 11
#define HPM_TRACE_MS  5000
#define HPM_TRACE_MAX 24

struct hpm_trace {
    u32 n;            /* the line number, from 1 */
    u32 t_ms;         /* the time of the reading, ms since the first poll of the boot */
    bool pwr_ok, int_ok, port_ok;
    u8 pwr;
    u8 intev[HPM_INT_EVENT_LEN];
    struct hpm_port port;
    u8 bad_reg;       /* port not read: the register that failed */
    bool crumb_ok;    /* the PMU scratchpad was read at boot */
    u8 boot_stage, error_count, error_stage;
};
/* `hpm: trace #3 +10000ms pwr=0x00 int=00000000000000000000 status=.. data=.. mode=APP plug=1 .. | pmu boot_stage=0x30 error_count=1 error_stage=0x00`; a register that
 * could not be read prints `?` (the port: `port=unreadable(reg 0x1a)`), a missing crumb `pmu crumb=unread`. Returns the length or what snprintf does. */
int hpm_fmt_trace(char *buf, size_t n, const struct hpm_trace *t);
/* The line that is due: 0 when the next one is not yet (or all HPM_TRACE_MAX are out), else its number (count + 1). The caller stores the next time as
 * now_ms + HPM_TRACE_MS after the line is out. next_ms is 0 for "start now". */
u32 hpm_trace_due(u32 count, u32 now_ms, u32 next_ms);

#endif
