/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The virtual-input status page: written by EL2's virtual xHCI (counters, the first window accesses, enumeration milestones),
 * read by the debug monitor; the debug core writes the injection ring. Shared by the main image and the debug core, so it holds
 * only the layout and static inline helpers.
 */

#ifndef VINPUT_PAGE_H
#define VINPUT_PAGE_H

#include "types.h"

#define VINPUT_MAGIC     0x31305455504E4956ULL /* "VINPUT01" */
#define VINPUT_VERSION   2 /* 2: vMSC counters and slot 2 in the counters' reserved bytes */
#define VINPUT_INJ_SLOTS 256
#define VINPUT_LOG_SLOTS 32
#define VINPUT_USAGE_FN  0xFF /* the Fn key as an event usage (keyboard page 0xE8-0xFF is reserved, HUT 10) */

enum { VINPUT_INJ_NONE, VINPUT_INJ_KEY, VINPUT_INJ_TOUCH /* reserved for B3 */ };
enum { VX_MS_MMIO, VX_MS_HCRST, VX_MS_RUN, VX_MS_PORT_RESET, VX_MS_SLOT, VX_MS_ADDRESSED, VX_MS_DEV_DESC, VX_MS_CONFIGURED,
       VX_MS_REPORT_DESC, VX_MS_EP_RUNNING, VX_MS_FIRST_IN, VX_MS_FIRST_REPORT, VX_MS_LEDS, VX_MS_HCE,
       VX_MS_IRQ_ENABLE /* the guest set the INTID's enable bit in the vGIC distributor */, VX_MS_COUNT };

struct vinput_inj {
    u32 seq; /* index + 1, written before inj_head moves past it */
    u8 kind, code, down, rsvd;
}; /* 8 */

struct vinput_mmio_rec {
    u32 off;
    u8 size, write, rsvd[2];
    u64 val;
}; /* 16 */

/* The trace ring: the last VINPUT_TRACE_SLOTS commands, EP0 transfers and EP0/port events of the virtual xHCI, with a code naming
 * the site of every refusal, and the first refusal kept for good. Debug state in the page (EL2 BSS), written under vx_lock,
 * read by `vxhci trace`; it goes with the debug core and holds no other resource. */
#define VINPUT_TRACE_SLOTS 32
enum { VXT_NONE, VXT_CMD, VXT_XFER, VXT_EVENT, VXT_KINDS };
enum { /* refusal sites; 0 = none */
    VXS_NONE,
    VXS_CMD_TYPE, VXS_CMD_SLOT, VXS_CMD_ENABLE, VXS_CMD_ADDR_STATE, VXS_CMD_ADDR_FLAGS, VXS_CMD_ADDR_PORT, VXS_CMD_ADDR_EPTYPE,
    VXS_CMD_CFG_STATE, VXS_CMD_CFG_EP, VXS_CMD_EVAL_STATE, VXS_CMD_EP_STATE, VXS_CMD_EP_DCI, VXS_CMD_EP_DISABLED, VXS_CMD_DEV_STATE,
    VXS_TD_FIRST /* the TD does not start with a Setup TRB with IDT */, VXS_TD_TYPE /* a TRB type that cannot be in a control TD */,
    VXS_TD_AFTER_STATUS /* a TRB chained to the Status that is not Event Data */, VXS_TD_LONG, VXS_TD_NORMAL_FIRST, VXS_TD_IN_IDT,
    VXS_TD_IDT_LEN, VXS_TD_OUT_LEN, VXS_TD_STALL /* the device refused the request */, VXS_IN_TRB, VXS_COUNT };

struct vinput_trace_rec { /* 24 */
    u32 d[4];                       /* the TRB or event, dwords 0-3 as the guest sees them */
    u8 kind, site, slot, ep, cc, rsvd; /* cc: completion code (a command's, an event's, a transfer's); 0 = none yet */
    u16 seq;                        /* the low 16 bits of the entry's index */
};

struct vinput_trace { /* 800 */
    u32 n, refused;                 /* entries written (the ring holds the last 32), refusals among them */
    struct vinput_trace_rec first;  /* the first refusal, never overwritten (kind 0 = none yet) */
    struct vinput_trace_rec r[VINPUT_TRACE_SLOTS];
};

static inline const char *vinput_trace_kind(u32 k)
{
    static const char *const names[VXT_KINDS] = {"-", "cmd", "xfer", "event"};

    return k < VXT_KINDS ? names[k] : "?";
}

static inline const char *vinput_trace_site(u32 s)
{
    static const char *const names[VXS_COUNT] = {
        "-", "cmd_type", "cmd_slot", "cmd_enable", "cmd_addr_state", "cmd_addr_flags", "cmd_addr_port", "cmd_addr_eptype",
        "cmd_cfg_state", "cmd_cfg_ep", "cmd_eval_state", "cmd_ep_state", "cmd_ep_dci", "cmd_ep_disabled", "cmd_dev_state",
        "td_first", "td_type", "td_after_status", "td_long", "td_normal_first", "td_in_idt", "td_idt_len", "td_out_len",
        "td_stall", "in_trb"};

    return s < VXS_COUNT ? names[s] : "?";
}

struct vinput_counters { /* 256, EL2 writes under vx_lock */
    u64 mmio_reads, mmio_writes, mmio_unknown, doorbells;  /* +0 */
    u64 pumps, pump_busy, events, log_n;                   /* +32 */
    u32 usbcmd, usbsts, portsc, iman;                      /* +64 the model's last values */
    u32 slot_state, dev_addr, config, protocol;            /* +80 */
    u32 idle, leds, led_reports, cmds;                     /* +96 */
    u32 cmd_errors, xfers, xfer_errors, stalls;            /* +112 */
    u32 ev_full, bad_dma, in_trbs, reports;                /* +128 */
    u32 reports_done, coalesced, dropped_unconfigured, kbd_lost; /* +144 */
    u32 kbd_raw_bad, rollover, irq_up, irq_down;           /* +160 */
    u64 msc_rd[2];                                         /* +176 vMSC: blocks of accepted READ commands per LUN */
    u32 msc_bad_cbw, msc_present, s2_state, s2_ep3;        /* +192 s2_*: slot 2's state and its endpoints 3 (bulk IN) and 4 */
    u32 s2_ep4, rsvd1;                                     /* +208 */
    u8 rsvd[40];                                           /* +216 */
};

struct vinput_page { /* 4096, ALIGNED(4096) in EL2 BSS */
    u64 magic;
    u32 version, intid;
    u64 base, size;
    u8 rsvd0[32];                       /* +0    EL2 at prepare */
    u64 inj_head;
    u8 rsvd1[56];                       /* +64   the debug core only */
    u64 inj_tail;
    u32 inj_taken, inj_bad, inj_dropped;
    u8 rsvd2[44];                       /* +128  EL2 only */
    u32 ms_t[16];                       /* +192  ms since prepare + 1; 0 = not reached */
    struct vinput_counters c;           /* +256 */
    struct vinput_mmio_rec log[VINPUT_LOG_SLOTS]; /* +512 the first 32 window accesses after prepare */
    struct vinput_trace tr;             /* +1024 the trace ring (800) */
    u8 rsvd_b3[224];                    /* +1824 B3's touch evidence */
    struct vinput_inj inj[VINPUT_INJ_SLOTS]; /* +2048 */
};

_Static_assert(offsetof(struct vinput_counters, pumps) == 32, "c.pumps");
_Static_assert(offsetof(struct vinput_counters, usbcmd) == 64, "c.usbcmd");
_Static_assert(offsetof(struct vinput_counters, slot_state) == 80, "c.slot_state");
_Static_assert(offsetof(struct vinput_counters, idle) == 96, "c.idle");
_Static_assert(offsetof(struct vinput_counters, cmd_errors) == 112, "c.cmd_errors");
_Static_assert(offsetof(struct vinput_counters, ev_full) == 128, "c.ev_full");
_Static_assert(offsetof(struct vinput_counters, reports_done) == 144, "c.reports_done");
_Static_assert(offsetof(struct vinput_counters, kbd_raw_bad) == 160, "c.kbd_raw_bad");
_Static_assert(offsetof(struct vinput_counters, msc_rd) == 176, "c.msc_rd");
_Static_assert(offsetof(struct vinput_counters, rsvd) == 216, "c.rsvd");
_Static_assert(sizeof(struct vinput_counters) == 256, "vinput_counters size");
_Static_assert(sizeof(struct vinput_inj) == 8, "vinput_inj size");
_Static_assert(sizeof(struct vinput_mmio_rec) == 16, "vinput_mmio_rec size");
_Static_assert(offsetof(struct vinput_page, version) == 8, "version");
_Static_assert(offsetof(struct vinput_page, base) == 16, "base");
_Static_assert(offsetof(struct vinput_page, size) == 24, "size");
_Static_assert(offsetof(struct vinput_page, inj_head) == 64, "inj_head");
_Static_assert(offsetof(struct vinput_page, inj_tail) == 128, "inj_tail");
_Static_assert(offsetof(struct vinput_page, inj_taken) == 136, "inj_taken");
_Static_assert(offsetof(struct vinput_page, ms_t) == 192, "ms_t");
_Static_assert(offsetof(struct vinput_page, c) == 256, "c");
_Static_assert(offsetof(struct vinput_page, log) == 512, "log");
_Static_assert(sizeof(struct vinput_trace_rec) == 24, "vinput_trace_rec size");
_Static_assert(sizeof(struct vinput_trace) == 800, "vinput_trace size");
_Static_assert(offsetof(struct vinput_page, tr) == 1024, "tr");
_Static_assert(offsetof(struct vinput_page, rsvd_b3) == 1824, "rsvd_b3");
_Static_assert(offsetof(struct vinput_page, inj) == 2048, "inj");
_Static_assert(sizeof(struct vinput_page) == 4096, "vinput_page size");

static inline const char *vinput_ms_name(u32 m)
{
    static const char *const names[VX_MS_COUNT] = {"mmio", "hcrst", "run", "port_reset", "slot", "addressed", "dev_desc",
                                                   "configured", "report_desc", "ep_running", "first_in", "first_report",
                                                   "leds", "hce", "irq_enable"};

    return m < VX_MS_COUNT ? names[m] : "?";
}

/* ms_t[m] = rel_ms + 1, once: the first time a milestone is reached is the one that counts */
static inline void vinput_ms_mark(struct vinput_page *p, u32 m, u32 rel_ms)
{
    if (m < VX_MS_COUNT && !p->ms_t[m])
        p->ms_t[m] = rel_ms + 1;
}

/* US layout: the usage and whether Shift is held for one ASCII character. Anything the layout has no key for is false. */
static inline bool vinput_ascii_key(char c, u8 *usage, bool *shift)
{
    static const char sym[] = "!@#$%^&*()";
    static const char pair[] = "-_=+[{]}\\|;:'\"`~,<.>/?"; /* lower, upper of each key, in usage order */
    static const u8 pair_usage[] = {0x2D, 0x2E, 0x2F, 0x30, 0x31, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38};

    *shift = false;
    if (c >= 'a' && c <= 'z') {
        *usage = (u8)(0x04 + (c - 'a'));
    } else if (c >= 'A' && c <= 'Z') {
        *usage = (u8)(0x04 + (c - 'A'));
        *shift = true;
    } else if (c >= '1' && c <= '9') {
        *usage = (u8)(0x1E + (c - '1'));
    } else if (c == '0') {
        *usage = 0x27;
    } else if (c == ' ') {
        *usage = 0x2C;
    } else if (c == '\n') {
        *usage = 0x28;
    } else if (c == '\t') {
        *usage = 0x2B;
    } else {
        for (u32 i = 0; sym[i]; i++)
            if (sym[i] == c) {
                *usage = (u8)(0x1E + i);
                *shift = true;
                return true;
            }
        for (u32 i = 0; pair[i]; i++)
            if (pair[i] == c) {
                *usage = pair_usage[i / 2];
                *shift = i & 1;
                return true;
            }
        return false;
    }
    return true;
}

/* The key names of `input inject key|chord`: usages of the keyboard page (HUT 10); fn is VINPUT_USAGE_FN. */
static inline bool vinput_key_name(const char *s, u8 *usage)
{
    static const struct {
        const char *name;
        u8 usage;
    } names[] = {
        {"enter", 0x28}, {"esc", 0x29},   {"bksp", 0x2A},  {"tab", 0x2B},    {"space", 0x2C},  {"caps", 0x39},
        {"f1", 0x3A},    {"f2", 0x3B},    {"f3", 0x3C},    {"f4", 0x3D},     {"f5", 0x3E},     {"f6", 0x3F},
        {"f7", 0x40},    {"f8", 0x41},    {"f9", 0x42},    {"f10", 0x43},    {"f11", 0x44},    {"f12", 0x45},
        {"home", 0x4A},  {"pgup", 0x4B},  {"del", 0x4C},   {"end", 0x4D},    {"pgdn", 0x4E},   {"right", 0x4F},
        {"left", 0x50},  {"down", 0x51},  {"up", 0x52},    {"lctrl", 0xE0},  {"lshift", 0xE1}, {"lalt", 0xE2},
        {"lgui", 0xE3},  {"rctrl", 0xE4}, {"rshift", 0xE5}, {"ralt", 0xE6},  {"rgui", 0xE7},   {"fn", VINPUT_USAGE_FN},
    };

    for (u32 i = 0; i < sizeof names / sizeof names[0]; i++) {
        const char *a = s, *b = names[i].name;

        while (*a && *a == *b) {
            a++;
            b++;
        }
        if (!*a && !*b) {
            *usage = names[i].usage;
            return true;
        }
    }
    return false;
}

#endif
