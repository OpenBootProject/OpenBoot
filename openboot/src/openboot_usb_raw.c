/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "adt.h"
#include "log_verbose.h"
#include "openboot_boot_media.h"
#include "openboot_usb_handover.h"
#include "openboot_usb_manager.h"
#include "openboot_usb_msc.h"
#include "openboot_usb_ports.h"
#include "openboot_xhci.h"
#include "pmgr.h"
#include "ui.h"
#include "usb.h"
#include "usb_dwc3_regs.h"
#include "utils.h"

#define DMA_BASE 0x10000000ULL
#define PAGE 0x4000ULL
#define GLOBAL(h, off) ((h)->port->drd_base + (off))
#define CONFIG(h) ((h)->port->config_base)
#define PIPE(h) ((h)->port->pipe_base)
#define POWER(h) ((h)->port->power_base)
#define DART(h) ((h)->port->dart_base)
#define BOOT_PATH "/EFI/BOOT/BOOTAA64.EFI"

/* atc-phyN row0, the USB2 PHY session usb_phy_bringup() leaves running */
#define PHY_USBCTL 0x00
#define PHY_USBCTL_MODE 0x7
#define PHY_USBCTL_RUN 2

enum { STAGE_INIT, STAGE_ENUMERATE, STAGE_DISCOVER };

/* The usb-drd2 bring-up is a list of steps (see "the bring-up as steps" below). Every step is announced in the
 * boot log BEFORE it runs, then a delay (STEP_DELAY_MS) lets the line reach the console, so the last "step N"
 * line on the console is where a wedge happened. The monitor commands wait the delay with mdelay(); the
 * automatic bring-up, and the init after a plug (re-plug init), wait it between two ticks. drd1 never announces:
 * no line, no delay. The delay is only the spacing between steps. Inside a step the code still waits for the
 * hardware with mdelay(), each wait bounded, so one tick can hold the CPU for a while (the stall detector allows
 * 2 s): power_d0 up to 200 ms (and up to 100 ms more for PIPE_PHY_READY), reset_dwc3 up to 50 ms, the four
 * register waits of the xHCI init up to 100 ms each, the PR bit of the port reset up to 1000 ms. Only the wait
 * for a device to show up (PORT_WAIT_MS) is spread over ticks. */
#define USB2_DRD 2
#define STEP_DELAY_MS 100
#define USB2_AUTO_DELAY_MS 3000 /* the automatic bring-up starts this long after openboot_usb_start() */
#define PORT_WAIT_MS 2000       /* how long the port reset step waits for a device */
/* The whole automatic bring-up (or re-plug init), start to done, lasts about 2.5 s plus the 2 s port wait. A run still going after this limit is
 * ended with USB2_TIMEOUT, whatever step it is in: the main loop gets its idle (and TADFU ready) back. A step that never returns (a register access
 * that hangs the bus) cannot be interrupted from here: its crumb is then the last line on the console. */
#define USB2_BRINGUP_LIMIT_MS 20000
#define USB2_TIMEOUT (-34)
#define USB2_BUSY (-16)         /* -EBUSY: a monitor command refused, the automatic bring-up (or re-plug init) runs */
/* Every step is counted and its text kept (last_step: a bring-up that fails says where). The "step N" line prints for a monitor command (usb_loud), while
 * `log verbose usb on` is set (log_verbose.h), and for the whole automatic bring-up / re-plug init of the guarded port (h->crumbs): a bring-up that never
 * returns (runs c-h2-g1u-nowin, d-bu-s2-4: silent after "auto bring-up: start" / power_d0) must name the step it died in. crumb() adds the groups of
 * register accesses inside the long steps. */
#define STEP_LINE(h, fmt, ...)                                                                          \
    do {                                                                                                \
        ++(h)->step_no;                                                                                 \
        snprintf((h)->last_step, sizeof (h)->last_step, fmt, ##__VA_ARGS__);                            \
        if (usb_chatty() || (h)->crumbs)                                                                \
            printf("usb-drd%u: step %u %s ...\n", (h)->port->drd, (h)->step_no, (h)->last_step);       \
    } while (0)
/* a step of enumerate() or discover(): announce, then wait, only under the monitor commands */
#define STEP(h, fmt, ...)                      \
    do {                                       \
        if ((h)->stepping) {                   \
            STEP_LINE(h, fmt, ##__VA_ARGS__);  \
            mdelay(STEP_DELAY_MS);             \
        }                                      \
    } while (0)
/* the first statement of a bring-up step: the announce pass prints the line and leaves, the run pass goes on */
#define BEGIN(h, fmt, ...)                         \
    do {                                           \
        if ((h)->pass == PASS_ANNOUNCE) {          \
            STEP_LINE(h, fmt, ##__VA_ARGS__);      \
            return;                                \
        }                                          \
    } while (0)

enum seq_state {
    SEQ_ADT, /* start-up checks */
    SEQ_DART_GATE,
    SEQ_PMGR, /* sub: atc-phyN, dart-usbN, usb-drdN */
    SEQ_PS,   /* sub: the K49 chain */
    SEQ_PHY_READ,
    SEQ_PHY_START,
    SEQ_VERDICT, /* not a step: log the result of the checks, skip the port or go on to the init */
    SEQ_TUNABLE, /* the init: sub is the DART tunable */
    SEQ_DART_ENABLE,
    SEQ_DART_TTBR,
    SEQ_DART_TCR,
    SEQ_DART_FLUSH,
    SEQ_GCTL,
    SEQ_POWER_D0,
    SEQ_HOST_TUNABLES,
    SEQ_XHCI,
    SEQ_PORT_RESET,
    SEQ_DONE,
};
enum { PASS_ANNOUNCE, PASS_RUN };
enum { AUTO_IDLE, AUTO_WAIT, AUTO_RUN, AUTO_DONE };

/* Everything one host port owns. The ports share nothing, so one failing never touches the other. */
struct usb_host {
    struct openboot_xhci controller; /* first: the DART maps it from DMA_BASE */
    u8 workspace[3 * PAGE] __attribute__((aligned(0x4000))); /* DART root, L2 and a spare page */
    struct openboot_uefi_volume volume;
    struct openboot_usb_msc msc;
    struct openboot_block_reader block;
    struct openboot_media_reader window;
    struct openboot_usb_manager manager;
    u8 bounce[4096] __attribute__((aligned(64)));
    u32 dart_tcr, dart_ttbr, portsc_hs, portsc_ss, descriptor;
    int last_error;
    const struct openboot_usb_port *port;
    int skipped; /* a guard step failed: this port stays untouched for the whole boot */
    int skip_rc;
    int stepping; /* a monitor command or the automatic bring-up is running: announce each step */
    u32 step_no;
    char last_step[112]; /* the text of the step announced last, for the failure line */
    int seq, pass;           /* the bring-up: next step, announce or run */
    u32 sub;                 /* index inside the step: pmgr node, PS register, DART tunable */
    int check_rc, seq_rc;    /* result of the start-up checks (-30..-33), of the init (usb_init_once) */
    u32 inactive;            /* PS registers of the K49 chain that were not ACTIVE */
    int nonblock, poll;      /* tick-driven: the port wait polls once per tick, "poll" asks for another run */
    int port_waiting, port_waited;
    u32 now_ms, port_deadline;
    int auto_state;          /* the automatic bring-up of a guarded port: AUTO_* */
    int crumbs;              /* the automatic bring-up or re-plug init runs: every step line and the crumbs inside the steps are printed */
    int power_lost;          /* a PS register of the K49 chain is not ACTIVE: the controller is never touched again (power_guard) */
    int ps_logged;           /* the raw PS registers of the chain were printed once (power_guard) */
    u32 bringup_start_ms;    /* auto: when the run started, for USB2_BRINGUP_LIMIT_MS */
    int replug;              /* auto: the run is the init after a plug (re-plug init), not the first bring-up */
    int xhci_used;           /* enumerate() ran since the xHCI init: slot and EP0 ring state are not fresh */
    int announced;           /* auto: the next step is announced, its run pass is due */
    u32 due_ms;              /* auto: not before this tick time */
    int controller_up; /* the xHCI started: enumerate and discover may run */
    int handed_to_uefi; /* usb_raw_prepare_for_uefi() ran: the tick never touches this port again */
    int parked;  /* guarded port: the xHCI did not complete a command (or its re-plug init failed), left alone until re-plug */
    int ready;   /* boot media found and shown */
    int seen;    /* last device presence logged: -1 none yet, 0 empty, 1 present */
    int report_stage, report_rc;
    char volume_name[64];
    u8 esp[16]; /* the medium's GPT partition GUID, zero when it has none */
    char subtitle[40];
} __attribute__((aligned(0x4000)));

static struct usb_host hosts[OPENBOOT_USB_PORT_COUNT];

/* Set while a monitor command (usb2 start, usb2 tick) runs: whoever typed it wants the steps. */
static int usb_loud;

static bool usb_chatty(void)
{
    return usb_loud || lv_on(LV_USB);
}

/* A line inside a step, before a group of register accesses, while the bring-up runs with crumbs: the last one on the console is the group that hung.
 * mdelay() gives the debug core time to take the line out of the ring before the access that may not come back. */
#define CRUMB(h, fmt, ...)                                                                   \
    do {                                                                                     \
        if ((h)->crumbs) {                                                                   \
            printf("usb-drd%u: .. step %u: " fmt "\n", (h)->port->drd, (h)->step_no, ##__VA_ARGS__); \
            mdelay(CRUMB_DELAY_MS);                                                          \
        }                                                                                    \
    } while (0)
#define CRUMB_DELAY_MS 3

static void rmw(u64 address, u32 clear, u32 set)
{
    write32(address, (read32(address) & ~clear) | set);
}

static void cache_clean(const void *address, u64 length)
{
    u64 start = (u64)address & ~63ULL;
    for (u64 at = start; at < (u64)address + length; at += 64)
        asm volatile("dc civac, %0" ::"r"(at) : "memory");
    asm volatile("dsb sy" ::: "memory");
}

/* A failing stage retries every second; say it once per distinct result, not once per retry. */
static void report(struct usb_host *h, int stage, const char *what, int result)
{
    if (result && h->report_stage == stage && h->report_rc == result)
        return;
    h->report_stage = stage;
    h->report_rc = result;
    printf("usb-drd%u: %s rc=%d\n", h->port->drd, what, result);
}

static u64 map_dma(void *context, void *address)
{
    struct usb_host *h = context;
    u64 base = (u64)&h->controller;
    u64 va = (u64)address;
    if (va < base || va >= base + sizeof(h->controller))
        return 0;
    return DMA_BASE + va - base;
}

static void sync_dma(struct openboot_xhci *xhci, const void *address, size_t length, int invalidate)
{
    (void)xhci;
    (void)invalidate; /* a clean and invalidate either way: the CPU's copy is dropped after it is written back */
    cache_clean(address, length);
}

/* Reset hook wait. openboot_xhci_init() calls reset_dwc3() right after it writes USBCMD.HCRST. drd1 runs without crumbs, so its hook
 * accessed the registers at once, and every read-modify-write left only its own bits: GCTL 0x00001000, GUSB2PHYCFG 0x00000040,
 * GUSB3PIPECTL 0x00020000, while the writes to +0xcd38..+0xcd40 did not stay (+0xcd38 / +0xcd3c read 0). Its USB3 port, over the USB4
 * tunnel, then never left Polling. drd2's hook runs after a crumb line (3 ms) and keeps the values; drd2's six words copied to drd1 brought
 * the tunnel port to U0 at once (hardware run tb5-ud-2). So the hook first waits for the reset to end: HCRST and CNR clear and GCTL reading
 * back the host role that the GCTL step wrote before the reset. The ceiling is that of the xHCI init's own waits (100 ms); past it the hook
 * goes on as before. Hardware runs usbrhw-on / usbrhw-off (2026-12-06) confirmed it on drd1 and drd2. */
static int hook_wait_reset(struct openboot_xhci *xhci, u32 *us)
{
    struct usb_host *h = xhci->context;
    u64 start = get_ticks();

    for (;;) {
        u32 cmd = xhci->operational[0], sts = xhci->operational[1], gctl = read32(GLOBAL(h, DWC3_GCTL));
        u64 t = ticks_to_usecs(get_ticks() - start);

        if (!(cmd & 0x2) && !(sts & 0x800) && (gctl & 0x3000) == 0x1000) {
            *us = (u32)t;
            return 1;
        }
        if (t >= 100000) {
            *us = (u32)t;
            return 0;
        }
    }
}

static void reset_dwc3(struct openboot_xhci *xhci)
{
    struct usb_host *h = xhci->context;
    CRUMB(h, "DWC3 reset hook: 0xcd38..0xcd40, GCTL, PHY config");
    u32 gctl_first = read32(GLOBAL(h, DWC3_GCTL)), waited_us = 0;
    int over = hook_wait_reset(xhci, &waited_us);
    rmw(GLOBAL(h, 0xcd38), 0xffff0000, 0x0f800000);
    rmw(GLOBAL(h, 0xcd38), 0x0000ffff, 0x00000f80);
    rmw(GLOBAL(h, 0xcd3c), 0xffff0000, 0x0fc00000);
    rmw(GLOBAL(h, 0xcd3c), 0x0000ffff, 0x00000fc0);
    rmw(GLOBAL(h, 0xcd40), 0x00ff0000, 0x00140000);
    rmw(GLOBAL(h, 0xcd40), 0x0000ff00, 0x00000a00);
    rmw(GLOBAL(h, 0xcd40), 0x000000ff, 0x00000010);
    rmw(GLOBAL(h, DWC3_GCTL), 0xfff80000, 0x00680000);
    rmw(GLOBAL(h, DWC3_GCTL), 0, 0x2);
    rmw(GLOBAL(h, DWC3_GUSB2PHYCFG(0)), 0x40, 0);
    rmw(GLOBAL(h, DWC3_GUSB3PIPECTL(0)), 0x20000, 0);
    rmw(GLOBAL(h, DWC3_GCTL), 0x3000, 0x1000);
    u32 iteration = 0;
    CRUMB(h, "DWC3 reset hook: waiting for config+0x0 bit 15 (up to 50 ms)");
    while ((read32(CONFIG(h)) & 0x8000) && iteration++ < 50)
        mdelay(1);
    if (!(read32(CONFIG(h)) & 0x8000)) {
        rmw(GLOBAL(h, DWC3_GUSB3PIPECTL(0)), 0, 0x20000);
        rmw(GLOBAL(h, DWC3_GUSB2PHYCFG(0)), 0, 0x40);
        rmw(PIPE(h) + 0x20, 0, 0x8000);
    }
    CRUMB(h, "DWC3 reset hook done, the xHCI init goes on (HCRST wait, rings, run)");
    printf("usb-drd%u: reset hook: xHCI reset %s after %u us (GCTL read %08x before the wait); GCTL %08x GUSB2PHYCFG %08x "
           "GUSB3PIPECTL %08x +cd38 %08x +cd3c %08x +cd40 %08x\n",
           h->port->drd, over ? "over" : "NOT over at the ceiling", waited_us, gctl_first, read32(GLOBAL(h, DWC3_GCTL)),
           read32(GLOBAL(h, DWC3_GUSB2PHYCFG(0))), read32(GLOBAL(h, DWC3_GUSB3PIPECTL(0))), read32(GLOBAL(h, 0xcd38)),
           read32(GLOBAL(h, 0xcd3c)), read32(GLOBAL(h, 0xcd40)));
}

static void host_tunables(struct usb_host *h)
{
    CRUMB(h, "host tunables: pipe handler +0x44");
    rmw(PIPE(h) + 0x44, 0x4, 0x4);
    CRUMB(h, "host tunables: DWC3 0xc164..0xc200");
    rmw(GLOBAL(h, 0xc164), 0x2, 0);
    rmw(GLOBAL(h, 0xc104), 0x0001ef00, 0x00002f00);
    rmw(GLOBAL(h, 0xc11c), 0x00000100, 0);
    rmw(GLOBAL(h, 0xc12c), 0x000a07ff, 0x000800c8);
    rmw(GLOBAL(h, 0xc200), 0x02000100, 0x02000100);
    CRUMB(h, "host tunables: DWC3 0xc604..0xc684");
    rmw(GLOBAL(h, 0xc604), 0x00001000, 0);
    rmw(GLOBAL(h, 0xc628), 0xff0000ff, 0x06000006);
    rmw(GLOBAL(h, 0xc62c), 0xff0000ff, 0x08000008);
    rmw(GLOBAL(h, 0xc680), 0xffffffff, 0x6f000006);
    rmw(GLOBAL(h, 0xc684), 0xffffffff, 0x00060000);
    CRUMB(h, "host tunables: DWC3 0xcd40, config+0x20, PHY config");
    rmw(GLOBAL(h, 0xcd40), 0x00ff0000, 0x001e0000);
    rmw(CONFIG(h) + 0x20, 0xff, 0x1b);
    rmw(GLOBAL(h, 0xc680), 0x2000, 0);
    rmw(GLOBAL(h, DWC3_GUSB2PHYCFG(0)), 0x40, 0);
    rmw(GLOBAL(h, DWC3_GUSB3PIPECTL(0)), 0x20000, 0);
}

static int wait_mask(u64 address, u32 mask, u32 expected, u32 milliseconds)
{
    for (u32 i = 0; i < milliseconds; i++) {
        if ((read32(address) & mask) == expected)
            return 0;
        mdelay(1);
    }
    return -1;
}

static int power_d0(struct usb_host *h)
{
    CRUMB(h, "power_d0: pipe handler +0x1c");
    rmw(PIPE(h) + 0x1c, 1U << 4, 1U << 0);
    CRUMB(h, "power_d0: power block +0x10, +0x00");
    rmw(POWER(h) + 0x10, 0xf, 0);
    rmw(POWER(h) + 0x00, 0x30, 0);
    asm volatile("dsb sy" ::: "memory");
    CRUMB(h, "power_d0: pipe handler +0x1c, then power block +0x08 (up to 200 ms)");
    rmw(PIPE(h) + 0x1c, 0, 1U << 0);
    int status = wait_mask(POWER(h) + 0x08, 1, 1, 200);
    if (status && h->port->guarded)
        printf("usb-drd%u: power_d0: power block +0x08 = 0x%08x after 200 ms, bit 0 never set\n",
               h->port->drd, read32(POWER(h) + 0x08));
    CRUMB(h, "power_d0: wait for the block is over (rc=%d)", status);
    if (!status)
        rmw(POWER(h) + 0x14, 0xf, 0xd);
    if ((read32(PIPE(h) + 0x0c) & 3) != 2 &&
        wait_mask(CONFIG(h) + 0x28, 1U << 30, 1U << 30, 100))
        return -61;
    return status;
}

static u64 pte(u64 pa)
{
    /* m1n1 dart.c t8110 leaf PTE: SP_START=0 (63:52), SP_END=0xfff (51:40),
     * offset = PA[41:14] at bits [37:10] (== PA>>4 & mask for PA<2^42), valid.
     * Without SP_END the subpage range is empty and the DART blocks the DMA. */
    return (0xfffULL << 40) | ((pa >> 4) & 0x3ffffffc00ULL) | 1;
}

/* m1n1 dart.c walk: TTBR table[IOVA[35:25]] -> L2 table[IOVA[24:14]] -> leaf.
 * IOVA must stay < 2^36 (ttbr_count == 1 on t8110); DMA_BASE is chosen low
 * like the working dwc3 device path (0xbeef0000 etc.), not the ADT vm-base. */
static void dart_tables(struct usb_host *h)
{
    u64 *root = (u64 *)h->workspace;
    u64 *l2 = (u64 *)(h->workspace + PAGE);
    root[(DMA_BASE >> 25) & 0x7ff] = pte((u64)l2);
    u64 pages = (sizeof(h->controller) + PAGE - 1) / PAGE;
    for (u64 page = 0; page < pages; page++)
        l2[((DMA_BASE + page * PAGE) >> 14) & 0x7ff] = pte((u64)&h->controller + page * PAGE);
    cache_clean(h->workspace, 3 * PAGE);
    cache_clean(&h->controller, sizeof(h->controller));
}

static int dart_flush_wait(struct usb_host *h)
{
    for (u32 wait = 0; wait < 100000; wait++) {
        if (!(read32(DART(h) + 0x80) & 0x80000000))
            break;
        if (wait == 99999)
            return -1;
    }
    return 0;
}

static int port_reset(struct usb_host *h)
{
    u32 value = 0;
    for (u32 i = 0; i < (h->port_waited ? 1 : PORT_WAIT_MS); i++) {
        u32 hs = read32((u64)h->controller.operational + 0x400);
        u32 ss = read32((u64)h->controller.operational + 0x410);
        h->controller.root_port = (hs & 1) ? 1 : (ss & 1) ? 2 : 1;
        value = h->controller.root_port == 1 ? hs : ss;
        if (value & 1)
            break;
        mdelay(1);
    }
    h->portsc_hs = read32((u64)h->controller.operational + 0x400);
    h->portsc_ss = read32((u64)h->controller.operational + 0x410);
    printf("usb-drd%u: port status hs=0x%08x ss=0x%08x root_port=%u\n", h->port->drd, h->portsc_hs,
           h->portsc_ss, h->controller.root_port);
    if (!(value & 1))
        return -50;
    if (value & 2)
        return 0;
    u64 portsc = (u64)h->controller.operational + 0x400 + (h->controller.root_port - 1) * 0x10;
    rmw(portsc, 0, 1U << 4);
    for (u32 i = 0; i < 1000; i++) {
        value = read32(portsc);
        if (!(value & (1U << 4)) && (value & 2))
            return 0;
        mdelay(1);
    }
    return -51;
}

/* A command that times out (OPENBOOT_XHCI_ERR_IO) costs a million polls, each one cleaning the DMA
 * window, on the CPU that also runs the boot menu, the keyboard and the debug port. drd1 is proven and
 * keeps retrying once a second. A guarded port whose xHCI never completes a command is parked instead:
 * connected() keeps it quiet until the device is unplugged. */
static int park_on_timeout(struct usb_host *h, int result)
{
    if (result != OPENBOOT_XHCI_ERR_IO || !h->port->guarded)
        return result;
    h->parked = 1;
    printf("usb-drd%u: xHCI does not complete commands, port parked until re-plug\n", h->port->drd);
    return result;
}

static int enumerate(void *context)
{
    struct usb_host *h = context;
    STEP(h, "xHCI Enable Slot");
    h->xhci_used = 1;
    int result = openboot_xhci_enable_slot(&h->controller);
    if (result) {
        report(h, STAGE_ENUMERATE, "enumerate: enable slot", result);
        return park_on_timeout(h, result);
    }
    u64 portsc = (u64)h->controller.operational + 0x400 + (h->controller.root_port - 1) * 0x10;
    u32 value = 0;
    for (u32 i = 0; i < 200; i++) {
        value = read32(portsc);
        if ((value & 2) && !(value & 0x1e0) && ((value >> 10) & 0xf))
            break;
        mdelay(1);
    }
    u32 speed = (value >> 10) & 0xf;
    u32 max_packet = speed == 1 ? 8 : speed == 2 || speed == 3 ? 64 : 512;
    STEP(h, "xHCI Address Device (speed %u)", speed);
    result = openboot_xhci_address_device(&h->controller, speed ? speed : 3, max_packet, 0);
    if (result) {
        report(h, STAGE_ENUMERATE, "enumerate: address device", result);
        return park_on_timeout(h, result);
    }
    mdelay(10);
    u8 data[18];
    STEP(h, "device descriptor");
    result = openboot_xhci_get_device_descriptor(&h->controller, data, sizeof(data));
    if (result) {
        report(h, STAGE_ENUMERATE, "enumerate: device descriptor", result);
        return result;
    }
    h->descriptor = data[0] | (data[1] << 8) | (data[2] << 16) | (data[3] << 24);
    printf("usb-drd%u: device found: slot=%u speed=%u vid=%04x pid=%04x class=%02x\n", h->port->drd,
           h->controller.slot_id, speed, data[8] | (data[9] << 8), data[10] | (data[11] << 8),
           data[4]);
    report(h, STAGE_ENUMERATE, "enumerate", 0);
    return 0;
}

static int configure_bot(struct usb_host *h)
{
    u8 header[9];
    int result = openboot_xhci_get_configuration_descriptor(&h->controller, header, sizeof(header));
    if (result)
        return result;
    u32 total = header[2] | (header[3] << 8);
    if (total > 1024 || total < 9)
        return -60;
    u8 descriptors[1024];
    result = openboot_xhci_get_configuration_descriptor(&h->controller, descriptors, total);
    if (result)
        return result;
    u32 out_dci = 0, in_dci = 0, out_packet = 0, in_packet = 0;
    u32 configuration = header[5];
    int bot_interface = 0;
    for (u32 offset = 0; offset + 2 <= total;) {
        u8 length = descriptors[offset];
        u8 type = descriptors[offset + 1];
        if (length < 2 || offset + length > total)
            return -61;
        if (type == 4 && length >= 9)
            bot_interface = descriptors[offset + 5] == 8 && descriptors[offset + 6] == 6 &&
                            descriptors[offset + 7] == 80;
        if (bot_interface && type == 5 && length >= 7 && (descriptors[offset + 3] & 3) == 2) {
            u32 address = descriptors[offset + 2];
            u32 packet = descriptors[offset + 4] | (descriptors[offset + 5] << 8);
            if (address & 0x80) {
                in_dci = (address & 0xf) * 2 + 1;
                in_packet = packet;
            } else {
                out_dci = (address & 0xf) * 2;
                out_packet = packet;
            }
        }
        offset += length;
    }
    if (!out_dci || !in_dci || !out_packet || !in_packet)
        return -62;
    result = openboot_xhci_set_configuration(&h->controller, configuration);
    if (result)
        return result;
    return openboot_xhci_configure_bulk(&h->controller, out_dci, in_dci,
                                        out_packet > in_packet ? out_packet : in_packet);
}

static int discover(void *context, struct openboot_media_description *description)
{
    struct usb_host *h = context;
    STEP(h, "bulk-only interface (configuration descriptor, set configuration, bulk endpoints)");
    int result = configure_bot(h);
    if (result) {
        report(h, STAGE_DISCOVER, "discover: no bulk-only storage interface", result);
        return result;
    }
    STEP(h, "mass storage init");
    result = openboot_usb_msc_init(&h->msc, &h->controller, openboot_xhci_bulk_read,
                                   openboot_xhci_bulk_write);
    if (result) {
        report(h, STAGE_DISCOVER, "discover: mass storage init", result);
        return result;
    }
    h->block.context = &h->msc;
    h->block.read = openboot_usb_msc_read_bytes;
    h->block.block_size = h->msc.block_size;
    h->block.max_transfer = sizeof(h->controller.data_buffer);
    h->block.bounce = h->bounce;
    struct openboot_media_boot boot;
    STEP(h, "find " BOOT_PATH);
    result = openboot_media_find_boot(&h->volume, &h->window, &h->block, openboot_block_reader_read,
                                      h->msc.block_size, (u64)h->msc.last_lba + 1, BOOT_PATH, &boot);
    if (result) {
        report(h, STAGE_DISCOVER, "discover: no " BOOT_PATH, result);
        return result;
    }
    result = openboot_media_describe(&h->volume, &boot, description);
    if (result) {
        report(h, STAGE_DISCOVER, "discover: describe media", result);
        return result;
    }
    printf("usb-drd%u: boot media: block_size=%u blocks=%u volume=\"%s\" fs=%s payload=\"%s\"\n",
           h->port->drd, (u32)h->msc.block_size, (u32)h->msc.last_lba + 1, description->volume,
           description->fs, description->payload);
    report(h, STAGE_DISCOVER, "discover", 0);
    return 0;
}

/* One USB entry for both ports ("USB: <volume name>"): the first port with boot media shows, it goes dark only
 * when neither has any. */
static void refresh_entry(void)
{
    /* Prefer a medium that can be named (GPT GUID known): an MBR stick has a zero GUID and the menu refuses to start it, so on a port-order tie
     * it must not hide a GPT install stick on the other port. */
    for (u32 pass = 0; pass < 2; pass++)
    for (u32 i = 0; i < OPENBOOT_USB_PORT_COUNT; i++) {
        u32 named = 0;
        for (u32 b = 0; b < 16; b++)
            named |= hosts[i].esp[b];
        if (hosts[i].ready && (pass || named)) {
            char name[24];

            snprintf(name, sizeof name, "USB: %s", hosts[i].volume_name);
            ui_entry_name(UIB_USB, name);
            ui_entry_esp(UIB_USB, hosts[i].esp); /* by GUID, so D can name this medium */
            ui_entry_set(UIB_USB, 1, hosts[i].subtitle);
            return;
        }
    }
    ui_usb_media_detached();
}

struct openboot_uefi_volume *usb_raw_boot_volume(void)
{
    for (u32 i = 0; i < OPENBOOT_USB_PORT_COUNT; i++)
        if (hosts[i].ready)
            return &hosts[i].volume;
    return NULL;
}

struct openboot_uefi_volume *usb_raw_port_volume(uint32_t drd)
{
    for (u32 i = 0; i < OPENBOOT_USB_PORT_COUNT; i++)
        if (hosts[i].ready && openboot_usb_ports[i].drd == drd)
            return &hosts[i].volume;
    return NULL;
}

u32 usb_raw_boot_commands(void)
{
    for (u32 i = 0; i < OPENBOOT_USB_PORT_COUNT; i++)
        if (hosts[i].ready)
            return hosts[i].msc.tag - 1; /* the BOT tag counts the commands, from 1 */
    return 0;
}

static void entry(void *context, int enabled, const struct openboot_media_description *description)
{
    struct usb_host *h = context;
    int was_ready = h->ready;
    h->ready = enabled > 0;
    if (h->ready) {
        u32 i = 0;
        for (; i < sizeof(h->volume_name) - 1 && description->volume[i]; i++)
            h->volume_name[i] = description->volume[i];
        h->volume_name[i] = 0;
        for (i = 0; i < sizeof(h->subtitle) - 1 && description->payload[i]; i++)
            h->subtitle[i] = description->payload[i];
        h->subtitle[i] = 0;
        for (i = 0; i < 16; i++)
            h->esp[i] = description->esp[i];
    }
    if (h->ready != was_ready)
        printf("usb-drd%u: boot media %s\n", h->port->drd, h->ready ? "ready" : "detached");
    refresh_entry();
}

static int port_present(struct usb_host *h)
{
    return (read32((u64)h->controller.operational + 0x400) | read32((u64)h->controller.operational + 0x410)) & 1;
}

static uint32_t connected(void *context)
{
    struct usb_host *h = context;
    if (h->skipped || h->power_lost)
        return 0;
    if (!h->controller.operational)
        return 2;
    h->portsc_hs = read32((u64)h->controller.operational + 0x400);
    h->portsc_ss = read32((u64)h->controller.operational + 0x410);
    uint32_t present = (h->portsc_hs | h->portsc_ss) & 1;
    if (h->parked) {
        /* the manager sees "absent" and stays idle; an unplug lifts the park, and the re-plug runs init again */
        if (!present)
            h->parked = 0;
        return 0;
    }
    if ((int)present != h->seen) {
        h->seen = (int)present;
        printf("usb-drd%u: port %s (PORTSC hs=0x%08x ss=0x%08x)\n", h->port->drd,
               present ? "connected" : "empty", h->portsc_hs, h->portsc_ss);
    }
    return present;
}

static int usb_init_once(void *context);
static const struct openboot_usb_manager_ops ops = {connected, usb_init_once, enumerate, discover, entry};

/* ---- start-up checks: what the ADT says about a port, then the guarded steps (K49) ---- */

static int adt_u32(int node, const char *name, u32 *out)
{
    u32 length = 0;
    const u8 *value = adt_getprop(adt, node, name, &length);
    if (!value || length != 4)
        return 0;
    *out = value[0] | (value[1] << 8) | (value[2] << 16) | ((u32)value[3] << 24);
    return 1;
}

static int check_reg(const struct openboot_usb_port *p, const char *path, u32 index, u64 expected)
{
    int trace[8];
    u64 base = 0;
    if (adt_path_offset_trace(adt, path, trace) < 0 ||
        adt_get_reg(adt, trace, "reg", index, &base, NULL) < 0) {
        printf("usb-drd%u: ADT %s reg[%u] unreadable (table %#lx)\n", p->drd, path, index,
               (unsigned long)expected);
        return 1;
    }
    if (base != expected || usb_chatty())
        printf("usb-drd%u: ADT %s reg[%u] = %#lx %s table %#lx\n", p->drd, path, index,
               (unsigned long)base, base == expected ? "==" : "!=", (unsigned long)expected);
    return base != expected;
}

/* The table is the source of the bases; the ADT must agree with it. */
static int check_bases(const struct openboot_usb_port *p)
{
    char path[24];
    int bad = 0;
    snprintf(path, sizeof(path), FMT_DRD_PATH, p->drd);
    bad += check_reg(p, path, 0, p->drd_base);
    bad += check_reg(p, path, 1, p->config_base);
    bad += check_reg(p, path, 3, p->pipe_base);
    bad += check_reg(p, path, 5, p->power_base);
    snprintf(path, sizeof(path), FMT_DART_PATH, p->drd);
    bad += check_reg(p, path, 1, p->dart_base);
    snprintf(path, sizeof(path), FMT_ATC_PATH, p->drd);
    bad += check_reg(p, path, 0, p->phy_base);
    return bad;
}

/* dart-usbN must show exactly one mapper child before SID 1 is programmed on it. */
static int check_dart(const struct openboot_usb_port *p)
{
    char path[24];
    struct openboot_usb_dart_probe probe = {0};
    snprintf(path, sizeof(path), FMT_DART_PATH, p->drd);
    int dart = adt_path_offset(adt, path);
    if (dart >= 0) {
        probe.children = adt_get_child_count(adt, dart);
        int child = probe.children > 0 ? adt_first_child_offset(adt, dart) : -1;
        if (child >= 0) {
            probe.child_name = adt_get_name(adt, child);
            probe.has_reg = adt_u32(child, "reg", &probe.reg);
            probe.has_phandle = adt_u32(child, "AAPL,phandle", &probe.phandle);
        }
    }
    snprintf(path, sizeof(path), FMT_DRD_PATH, p->drd);
    int drd = adt_path_offset(adt, path);
    if (drd >= 0)
        probe.has_iommu_parent = adt_u32(drd, "iommu-parent", &probe.iommu_parent);
    int result = openboot_usb_dart_check(&probe);
    if (result || usb_chatty())
        printf("usb-drd%u: DART check: dart-usb%u children=%d child=%s sid=%d phandle=%#x "
               "iommu-parent=%#x -> %s\n",
               p->drd, p->drd, (int)probe.children, probe.child_name ? probe.child_name : "-",
               probe.has_reg ? (int)probe.reg : -1, probe.has_phandle ? probe.phandle : 0,
               probe.has_iommu_parent ? probe.iommu_parent : 0, openboot_usb_dart_reason(result));
    return result;
}

static void seq_init_start(struct usb_host *h);

/* ---- the bring-up as steps ----
 * A step is one announced unit of work. usb_init_once() on drd1 (its first init and every re-init after a
 * re-plug) and the monitor command "usb2 start" run the steps back to back; the automatic usb-drd2 bring-up and
 * the usb-drd2 init after a plug (replug_start) run one per tick. seq_step() does the announce pass (prints the
 * "step N" line) or the run pass of the step h->seq and moves h->seq to the next step. */

/* usb-drd2 is guarded: the K49 checks and power steps run before any register of the port is written. A
 * failing check skips the port (rc -30 ADT bases, -31 DART gate, -32 power chain, -33 PHY): its DART and
 * xHCI controller are never programmed. What was already written is the PHY and power set up by usb_init()
 * and, up to the failing step, by the checks (pmgr enables for -32, usb_phy_bringup() for -33). */
static void verdict(struct usb_host *h)
{
    const struct openboot_usb_port *p = h->port;
    if (!h->check_rc || !p->guarded) {
        if (h->check_rc)
            printf("usb-drd%u: checks failed (rc=%d), proven sequence runs anyway\n", p->drd, h->check_rc);
        else if (usb_chatty())
            printf("usb-drd%u: checks passed\n", p->drd);
        if (p->guarded)
            seq_init_start(h);
        else
            h->seq = SEQ_DONE;
        return;
    }
    h->skipped = 1;
    h->skip_rc = h->check_rc;
    printf("usb-drd%u: SKIPPED rc=%d, DART and xHCI controller left untouched "
           "(PHY/power set up by usb_init and the start-up checks only)\n",
           p->drd, h->skip_rc);
    h->seq_rc = h->skip_rc;
    h->seq = SEQ_DONE;
}

/* A run of the wall clock past its limit, wrap safe (the pure part of the bound on a bring-up). */
static inline int bringup_expired(u32 start_ms, u32 now_ms, u32 limit_ms)
{
    return (u32)(now_ms - start_ms) >= limit_ms;
}

/* The K49 chain must still read ACTIVE before a register of the controller, its DART or its pipe handler is touched: a block that lost its clock or its
 * power answers a register access by hanging the bus (no exception, no console line), and nothing from here can interrupt that. The PS registers
 * live in the PMGR and are always readable. Returns 0 when the chain is up, else the 1-based index of the first stage that is not, and the first call
 * of a bring-up with crumbs prints every raw PS register (the flag bits RESET/DEV_DISABLE/was-gated are in it) as data for the next run. */
static u32 power_guard(struct usb_host *h)
{
    const struct openboot_usb_port *p = h->port;
    u32 bad = 0;

    for (u32 k = 0; k < p->chain_count; k++) {
        u32 value = read32(p->chain[k].ps);
        if (((value >> 4) & 0xf) != PMGR_PS_ACTIVE && !bad)
            bad = k + 1;
        if (h->crumbs && !h->ps_logged) {
            if (!k)
                printf("usb-drd%u: power guard, raw PS:", p->drd);
            printf(" %s=0x%08x", p->chain[k].name, value);
            if (k + 1 == p->chain_count) {
                printf("\n");
                h->ps_logged = 1;
            }
        }
    }
    return bad;
}

/* The guard failed at the step about to run: the bring-up ends here, the controller is never touched again. */
static void power_lost_stop(struct usb_host *h, u32 stage, const char *when)
{
    const struct openboot_usb_pmgr_step *c = &h->port->chain[stage - 1];
    u32 value = read32(c->ps);

    h->power_lost = 1;
    printf("usb-drd%u: power guard: %s id=0x%x ps=%#lx reg=0x%08x actual=0x%x is not ACTIVE %s: controller, DART and pipe handler left untouched\n",
           h->port->drd, c->name, c->id, (unsigned long)c->ps, value, (value >> 4) & 0xf, when);
    h->seq_rc = -32;
    h->seq = SEQ_DONE;
    h->poll = 0;
    if (h->controller_up)
        h->parked = 1; /* seq_finish keeps the rc, the manager never ticks it */
}

static void seq_step(struct usb_host *h)
{
    const struct openboot_usb_port *p = h->port;
    char path[24];
    int status;
    u32 value;

    switch (h->seq) {
        case SEQ_ADT:
            BEGIN(h, "ADT cross-check of the six bases (usb-drd%u, dart-usb%u, atc-phy%u)", p->drd, p->drd,
                  p->drd);
            h->check_rc = check_bases(p) ? -30 : 0;
            h->seq = SEQ_DART_GATE;
            return;
        case SEQ_DART_GATE:
            BEGIN(h, "DART gate (dart-usb%u: one mapper child, SID %u)", p->drd, OPENBOOT_USB_DART_SID);
            if (check_dart(p) && !h->check_rc)
                h->check_rc = -31;
            h->sub = 0;
            h->seq = (h->check_rc || !p->guarded) ? SEQ_VERDICT : SEQ_PMGR;
            return;
        case SEQ_PMGR:
            /* the order usb_phy_bringup() has proven on drd1: PHY gates, the DART gate, the controller gate, each
             * with its parents first (pmgr recurses). Already active is a no-op. */
            snprintf(path, sizeof(path),
                     h->sub == 0 ? FMT_ATC_PATH : h->sub == 1 ? FMT_DART_PATH : FMT_DRD_PATH, p->drd);
            BEGIN(h, "pmgr enable %s", path);
            status = pmgr_adt_power_enable(path);
            if (status || usb_chatty())
                printf("usb-drd%u: power: pmgr enable %s rc=%d\n", p->drd, path, status);
            if (status) {
                h->check_rc = -32;
                h->seq = SEQ_VERDICT;
            } else if (++h->sub == 3) {
                h->sub = 0;
                h->inactive = 0;
                h->seq = p->chain_count ? SEQ_PS : SEQ_PHY_READ;
            }
            return;
        case SEQ_PS: {
            /* the PS registers of the K49 chain must read ACTIVE before any register of the port is touched */
            const struct openboot_usb_pmgr_step *c = &p->chain[h->sub];
            BEGIN(h, "read PS %s id=0x%x at %#lx", c->name, c->id, (unsigned long)c->ps);
            value = read32(c->ps);
            u32 actual = (value >> 4) & 0xf;
            if (actual != PMGR_PS_ACTIVE || usb_chatty())
                printf("usb-drd%u: power: %s id=0x%x ps=%#lx reg=0x%08x actual=0x%x %s\n", p->drd, c->name, c->id,
                       (unsigned long)c->ps, value, actual, actual == PMGR_PS_ACTIVE ? "active" : "NOT ACTIVE");
            h->inactive += actual != PMGR_PS_ACTIVE;
            if (++h->sub == p->chain_count) {
                h->check_rc = h->inactive ? -32 : 0;
                h->seq = h->inactive ? SEQ_VERDICT : SEQ_PHY_READ;
            }
            return;
        }
        case SEQ_PHY_READ:
            /* usb_init() runs usb_phy_bringup() for every port, atc-phyN session included. Read it back and
             * only run it here if the session is not up. */
            BEGIN(h, "read atc-phy%u USBCTL at %#lx", p->drd, (unsigned long)(p->phy_base + PHY_USBCTL));
            value = read32(p->phy_base + PHY_USBCTL);
            if ((value & PHY_USBCTL_MODE) != PHY_USBCTL_RUN || usb_chatty()) /* a session that is not running is what the next step starts */
                printf("usb-drd%u: phy: atc-phy%u USBCTL=0x%x at %#lx\n", p->drd, p->drd, value,
                       (unsigned long)p->phy_base);
            h->seq = (value & PHY_USBCTL_MODE) == PHY_USBCTL_RUN ? SEQ_VERDICT : SEQ_PHY_START;
            return;
        case SEQ_PHY_START:
            BEGIN(h, "usb_phy_bringup(%u), the USB2 session is not running", p->drd);
            status = usb_phy_bringup(p->drd);
            value = read32(p->phy_base + PHY_USBCTL);
            printf("usb-drd%u: phy: usb_phy_bringup rc=%d, USBCTL=0x%x\n", p->drd, status, value);
            if (status < 0 || (value & PHY_USBCTL_MODE) != PHY_USBCTL_RUN)
                h->check_rc = -33;
            h->seq = SEQ_VERDICT;
            return;
        case SEQ_VERDICT:
            return; /* run by seq_run_pass() */
        case SEQ_TUNABLE: {
            /* the six dart-tunables-instance-0 records, replayed on a guarded port's DART block */
            const struct openboot_usb_dart_tunable *t = &p->tunables[h->sub];
            BEGIN(h, "DART tunable +0x%x (mask 0x%08x value 0x%08x)", t->offset, t->mask, t->value);
            u64 address = DART(h) + t->offset;
            u32 before = read32(address);
            rmw(address, t->mask, t->value);
            if (usb_chatty())
                printf("usb-drd%u: dart tunable +0x%x: 0x%08x -> 0x%08x\n", p->drd, t->offset, before,
                       read32(address));
            if (++h->sub == p->tunable_count)
                h->seq = SEQ_DART_ENABLE;
            return;
        }
        case SEQ_DART_ENABLE:
            BEGIN(h, "DART write +0xc00 <- 2 at %#lx", (unsigned long)DART(h) + 0xc00);
            dart_tables(h);
            write32(DART(h) + 0xc00, 2);
            h->seq = SEQ_DART_TTBR;
            return;
        case SEQ_DART_TTBR:
            BEGIN(h, "DART TTBR +0x1404 <- root table %#lx", (unsigned long)h->workspace);
            write32(DART(h) + 0x1404, 1 | ((((u64)h->workspace >> 14) & 0xfffffffULL) << 2));
            h->seq = SEQ_DART_TCR;
            return;
        case SEQ_DART_TCR:
            BEGIN(h, "DART TCR +0x1004 <- 1 (enable translation)");
            write32(DART(h) + 0x1004, 1);
            h->dart_tcr = read32(DART(h) + 0x1004);
            h->dart_ttbr = read32(DART(h) + 0x1404);
            h->seq = SEQ_DART_FLUSH;
            return;
        case SEQ_DART_FLUSH:
            BEGIN(h, "DART TLB flush +0x80 <- 0x101");
            write32(DART(h) + 0x80, 0x101);
            if (dart_flush_wait(h)) {
                printf("usb-drd%u: init: dart TLB flush timed out (tcr=0x%x ttbr=0x%x)\n", p->drd, h->dart_tcr,
                       h->dart_ttbr);
                h->seq_rc = -20;
                h->seq = SEQ_DONE;
                return;
            }
            if (usb_chatty())
                printf("usb-drd%u: init: dart programmed tcr=0x%x ttbr=0x%x\n", p->drd, h->dart_tcr, h->dart_ttbr);
            h->seq = SEQ_GCTL;
            return;
        case SEQ_GCTL:
            BEGIN(h, "DWC3 GCTL host mode at %#lx", (unsigned long)GLOBAL(h, DWC3_GCTL));
            rmw(GLOBAL(h, DWC3_GCTL), DWC3_GCTL_PRTCAPDIR(DWC3_GCTL_PRTCAP_OTG),
                DWC3_GCTL_PRTCAPDIR(DWC3_GCTL_PRTCAP_HOST));
            h->seq = SEQ_POWER_D0;
            return;
        case SEQ_POWER_D0:
            BEGIN(h, "power_d0 (pipe handler %#lx, power block %#lx)", (unsigned long)PIPE(h),
                  (unsigned long)POWER(h));
            status = power_d0(h);
            if (status || usb_chatty())
                printf("usb-drd%u: init: power_d0 rc=%d (DRD at %#lx)\n", p->drd, status, (unsigned long)GLOBAL(h, 0));
            if (status && status != -1) {
                h->seq_rc = status;
                h->seq = SEQ_DONE;
                return;
            }
            h->seq = SEQ_HOST_TUNABLES;
            return;
        case SEQ_HOST_TUNABLES:
            BEGIN(h, "DWC3 host tunables");
            host_tunables(h);
            h->controller.context = h;
            h->controller.mmio = (u32 *)p->drd_base;
            h->controller.map = map_dma;
            h->controller.reset = reset_dwc3;
            h->controller.sync = sync_dma;
            h->controller.root_port = 1;
            h->seq = SEQ_XHCI;
            return;
        case SEQ_XHCI:
            BEGIN(h, "xHCI init (DWC3 reset, halt, reset, rings, run)");
            status = openboot_xhci_init(&h->controller);
            if (status || usb_chatty())
                printf("usb-drd%u: init: xhci start rc=%d\n", p->drd, status);
            if (status)
                printf("usb-drd%u: init: xhci failed in the wait at openboot_xhci.c:%u\n", p->drd,
                       h->controller.completion_operation);
            if (status) {
                h->seq_rc = status;
                h->seq = SEQ_DONE;
                if (h->replug) {
                    /* replug_start() took controller_up away for this init. The port was up before it, so a failed init
                     * parks the port instead of leaving it dead: an unplug lifts the park and the next plug runs the
                     * init again (xhci_used is still set). Never ticked again would be no retry at all. */
                    h->controller_up = 1;
                    h->parked = 1;
                    printf("usb-drd%u: xHCI init failed in the re-plug init (rc=%d), port parked until re-plug\n",
                           p->drd, status);
                }
                return;
            }
            h->controller_up = 1;
            h->xhci_used = 0;
            h->seq = SEQ_PORT_RESET;
            return;
        case SEQ_PORT_RESET:
            BEGIN(h, "port reset (waits up to %u s for a device)", PORT_WAIT_MS / 1000);
            if (h->nonblock) {
                /* the wait is spread over ticks, one look at PORTSC each, so the UI keeps running */
                if (!h->port_waiting) {
                    h->port_waiting = 1;
                    h->port_deadline = h->now_ms + PORT_WAIT_MS;
                }
                if (!port_present(h) && (int32_t)(h->now_ms - h->port_deadline) < 0) {
                    h->poll = 1;
                    return;
                }
                h->port_waited = 1;
            }
            status = port_reset(h);
            if (status || usb_chatty())
                printf("usb-drd%u: init: port reset rc=%d\n", p->drd, status);
            h->seq_rc = status;
            h->seq = SEQ_DONE;
            return;
        default:
            h->seq = SEQ_DONE;
            return;
    }
}

static void seq_run_pass(struct usb_host *h)
{
    h->pass = PASS_RUN;
    h->poll = 0;
    if (h->port->guarded && h->seq >= SEQ_TUNABLE && h->seq < SEQ_DONE) {
        u32 stage = power_guard(h);
        if (stage) {
            char when[140];
            snprintf(when, sizeof when, "before step %u (%s)", h->step_no, h->last_step);
            power_lost_stop(h, stage, when);
            return;
        }
    }
    seq_step(h);
    if (h->seq == SEQ_VERDICT)
        verdict(h);
}

/* Back to back until the list is done. Announced steps wait STEP_DELAY_MS after the line (monitor commands). */
static void seq_run_all(struct usb_host *h)
{
    while (h->seq != SEQ_DONE) {
        if (h->stepping) {
            h->pass = PASS_ANNOUNCE;
            seq_step(h);
            mdelay(STEP_DELAY_MS);
        }
        seq_run_pass(h);
    }
}

static void seq_begin(struct usb_host *h)
{
    if (usb_chatty())
        printf("usb-drd%u: host port%s\n", h->port->drd, h->port->guarded ? " (guarded, K49)" : "");
    h->seq = SEQ_ADT;
    h->sub = 0;
    h->check_rc = h->seq_rc = 0;
    h->poll = h->port_waiting = h->port_waited = 0;
}

static void seq_init_start(struct usb_host *h)
{
    if (usb_chatty())
        printf("usb-drd%u: init: dart-usb%u SID %u at %#lx\n", h->port->drd, h->port->drd, OPENBOOT_USB_DART_SID,
               (unsigned long)DART(h));
    h->sub = 0;
    h->seq_rc = 0;
    h->poll = h->port_waiting = h->port_waited = 0;
    h->seq = h->port->tunable_count ? SEQ_TUNABLE : SEQ_DART_ENABLE;
}

/* The init of a guarded port that is up, when the manager sees a plug (it starts from "absent", which every empty
 * tick of the port sets). The back-to-back init is what wedged b55b85d, so this one is the paced run of the
 * bring-up (auto_tick: a line, 100 ms, the step, the next line), and the manager waits for it. A completed init is
 * not thrown away because the port was empty: the DART, the power and the DWC3 setup stay, a plug only redoes
 * what a plug needs:
 *   - the port reset, always (an unplugged port comes back disabled);
 *   - before it the DWC3 host tunables and the xHCI init, when the xHCI was used by a device since its last init
 *     (xhci_used: a parked controller included). Enable Slot leaves the slot enabled and nothing rewinds the EP0
 *     ring, so the next Address Device would have the controller run the old EP0 TRBs again.
 * An xHCI init that fails in this run parks the port (step SEQ_XHCI): an unplug lifts the park, the next plug retries. */
static int replug_start(struct usb_host *h)
{
    if (!h->controller_up || h->skipped)
        return -1; /* a guarded port that is not up is not ticked; never the unpaced init */
    h->replug = 1;
    h->auto_state = AUTO_RUN;
    h->stepping = h->nonblock = h->crumbs = 1;
    h->announced = 0;
    h->due_ms = h->bringup_start_ms = ui_clock_ms();
    h->step_no = 0;
    h->sub = 0;
    h->seq_rc = 0;
    h->poll = h->port_waiting = h->port_waited = 0;
    if (h->xhci_used) {
        h->controller_up = 0; /* up again when step "xHCI init" is through */
        h->seq = SEQ_HOST_TUNABLES;
    } else {
        h->seq = SEQ_PORT_RESET;
    }
    printf("usb-drd%u: re-plug init: start, %s, one step per tick, %u ms between a line and its step\n",
           h->port->drd,
           h->xhci_used ? "DWC3 host tunables, xHCI init, port reset (the xHCI was used)"
                        : "port reset (the xHCI is fresh)",
           STEP_DELAY_MS);
    return OPENBOOT_USB_INIT_PENDING;
}

/* The manager's init. drd1: its first one and every one after a re-plug, back to back (the proven recipe, unchanged).
 * A guarded port: a paced run, see replug_start(). */
static int usb_init_once(void *context)
{
    struct usb_host *h = context;
    if (h->port->guarded)
        return replug_start(h);
    seq_init_start(h);
    seq_run_all(h);
    return h->seq_rc;
}

/* The start-up checks of a port that is not guarded (drd1), at boot. The init follows with the first tick. */
static void prepare(struct usb_host *h)
{
    seq_begin(h);
    seq_run_all(h);
}

/* The result of a finished list: 0 once the xHCI is up (a port without a device is not a failure), else
 * the failing rc. The init above is the manager's init: its first tick goes on to the device. */
static int seq_finish(struct usb_host *h)
{
    int result = h->skipped ? h->skip_rc : h->seq_rc;
    if (h->controller_up) {
        h->manager.initialized = 1;
        if (!h->parked) /* a re-plug init whose xHCI init failed keeps its rc: the port is parked, not started */
            result = 0;
    }
    return result;
}

static void attach(struct usb_host *h, u32 index)
{
    h->port = &openboot_usb_ports[index];
    h->seen = -1;
    h->report_stage = -1;
}

/* Boot starts the proven port (drd1) and schedules the guarded one (usb-drd2). Nothing of the guarded port is
 * read or written here: not the ADT, a PMGR or PS register, the PHY session, the DART or the xHCI. Its bring-up
 * starts by itself USB2_AUTO_DELAY_MS later, from openboot_usb_tick(), one step per tick. */
void openboot_usb_start(void)
{
#ifndef OPENBOOT_USB_NO_AUTOSTART
    for (u32 i = 0; i < OPENBOOT_USB_PORT_COUNT; i++) {
        struct usb_host *h = &hosts[i];
        attach(h, i);
        if (openboot_usb_ports[i].guarded) {
            h->auto_state = AUTO_WAIT;
            h->due_ms = ui_clock_ms() + USB2_AUTO_DELAY_MS;
            continue;
        }
        prepare(h);
        openboot_usb_manager_init(&h->manager, &ops, h);
    }
#endif
}

/* A bring-up (automatic or "usb2 start") starts from nothing: the entry of an earlier run goes, the manager restarts. */
static void usb2_reset(struct usb_host *h)
{
    attach(h, (u32)(h - hosts));
    h->step_no = 0;
    h->replug = h->xhci_used = 0;
    h->skipped = h->parked = h->controller_up = 0;
    h->power_lost = h->ps_logged = 0;
    h->controller.operational = 0;
    if (h->ready) {
        h->ready = 0;
        refresh_entry();
    }
    openboot_usb_manager_init(&h->manager, &ops, h);
    seq_begin(h);
}

/* The automatic bring-up of the guarded port, and its init after a plug (replug_start), called with every tick until
 * it is done. One step is two ticks: the "step N" line, then STEP_DELAY_MS later the step itself (the spacing the
 * monitor run proved on hardware); the next line follows the step at once. The port wait of the last step is polled
 * once per tick. The steps keep their own bounded waits (see the top of the file); no mdelay() paces the sequence. */
static void auto_tick(struct usb_host *h, u32 now_ms)
{
    if ((int32_t)(now_ms - h->due_ms) < 0)
        return;
    h->now_ms = now_ms;
    if (h->auto_state == AUTO_WAIT) {
        h->auto_state = AUTO_RUN;
        h->stepping = h->nonblock = h->crumbs = 1;
        h->bringup_start_ms = now_ms;
        h->announced = 0;
        printf("usb-drd%u: auto bring-up: start, one step per tick, %u ms between a line and its step\n",
               h->port->drd, STEP_DELAY_MS);
        usb2_reset(h);
    }
    if (h->seq != SEQ_DONE && bringup_expired(h->bringup_start_ms, now_ms, USB2_BRINGUP_LIMIT_MS)) {
        /* nothing in the list waits this long: end the run where it stands, the main loop gets its idle back */
        printf("usb-drd%u: bring-up still at step %u after %u ms: %s\n", h->port->drd, h->step_no,
               now_ms - h->bringup_start_ms, h->last_step);
        h->seq_rc = USB2_TIMEOUT;
        h->seq = SEQ_DONE;
        h->poll = 0;
        if (h->controller_up)
            h->parked = 1;
    } else if (!h->announced) {
        h->pass = PASS_ANNOUNCE;
        seq_step(h);
        h->announced = 1;
        h->due_ms = now_ms + STEP_DELAY_MS;
        return;
    } else {
        seq_run_pass(h);
        h->announced = h->poll;
        if (h->poll)
            h->due_ms = now_ms + STEP_DELAY_MS;
    }
    if (h->seq != SEQ_DONE)
        return;
    int result = seq_finish(h);
    h->stepping = h->nonblock = h->crumbs = 0;
    h->auto_state = AUTO_DONE;
    printf("usb-drd%u: %s: done rc=%d after %u steps, controller %s\n", h->port->drd,
           h->replug ? "re-plug init" : "auto bring-up", result, h->step_no,
           h->parked ? "parked" : h->controller_up ? "up" : "not started");
    if (result) /* the step lines are not printed on a normal boot: the failure names the last one */
        printf("usb-drd%u: stopped at step %u: %s\n", h->port->drd, h->step_no, h->last_step);
}

/* drd1 and a brought-up drd2 tick their manager (retry timer, parking rule). A guarded port that is waiting for
 * its bring-up, is in it (or in its re-plug init), or did not come up is not ticked, and neither is a port that was
 * handed to UEFI. */
void openboot_usb_tick(u32 now_ms)
{
    for (u32 i = 0; i < OPENBOOT_USB_PORT_COUNT; i++) {
        struct usb_host *h = &hosts[i];
        if (!h->port || h->handed_to_uefi)
            continue;
        if (h->auto_state == AUTO_WAIT || h->auto_state == AUTO_RUN) {
            auto_tick(h, now_ms);
            continue;
        }
        if (h->port->guarded && !h->controller_up)
            continue;
        if (h->port->guarded && !h->power_lost) {
            u32 stage = power_guard(h);
            if (stage) {
                power_lost_stop(h, stage, "while the port idles");
                continue;
            }
        }
        h->last_error = h->manager.state == OPENBOOT_USB_ERROR;
        openboot_usb_manager_tick(&h->manager, now_ms);
    }
}

/* ---- what the sideload gate (sideload_gate.h) asks: is any port in a bring-up ---- */

/* True when no port is in a bring-up or between a plug and its boot-media verdict: the guarded port's automatic bring-up is through (done, skipped,
 * parked or failed: it is never ticked again then), and a port the manager ticks is looked at (seen) and neither waits to be initialised nor sits in
 * enumerate or discover. ERROR is an end state (the manager retries it once a second, that is not a bring-up). *state names where the guarded port
 * (drd2) ended, for the console line of the gate; a port that never started says "not started". */
bool openboot_usb_settled(const char **state)
{
    bool settled = true;

    *state = "not started";
    for (u32 i = 0; i < OPENBOOT_USB_PORT_COUNT; i++) {
        const struct usb_host *h = &hosts[i];
        const char *what;

        if (!h->port || h->handed_to_uefi)
            continue;
        if (h->auto_state == AUTO_WAIT || h->auto_state == AUTO_RUN) {
            settled = false;
            what = "bring-up running";
        } else if (h->skipped) {
            what = "skipped";
        } else if (h->parked) {
            what = "parked";
        } else if (h->port->guarded && !h->controller_up) {
            what = "failed";
        } else {
            switch (h->manager.state) {
                case OPENBOOT_USB_ENUMERATE:
                case OPENBOOT_USB_DISCOVER:
                    settled = false;
                    what = "enumerating";
                    break;
                case OPENBOOT_USB_READY:
                    what = "boot media ready";
                    break;
                case OPENBOOT_USB_ERROR:
                    what = "device error";
                    break;
                default: /* ABSENT: no device, unless the port was not looked at yet or a device waits for its init */
                    if (h->seen < 0 || h->seen == 1) {
                        settled = false;
                        what = "starting";
                    } else {
                        what = "no device";
                    }
                    break;
            }
        }
        if (h->port->guarded)
            *state = what;
    }
    return settled;
}

/* True while a bring-up of a port runs from the tick (the automatic one, or the init after a plug): the work `usb2 start` does back to back. */
bool openboot_usb_bringup_running(void)
{
    for (u32 i = 0; i < OPENBOOT_USB_PORT_COUNT; i++)
        if (hosts[i].port && !hosts[i].handed_to_uefi && hosts[i].auto_state == AUTO_RUN)
            return true;
    return false;
}

/* ---- the hand-over to UEFI ---- */

/* XhciDxe expects a halted xHCI behind a DWC3 in host role, and DmaLib builds its own DART tree, so the live one of
 * this stack has to go. A guarded port keeps the pacing of its bring-up: every step announced, 100 ms apart. */
static int quiesce(struct usb_host *h)
{
    u64 operational = (u64)h->controller.operational;

    STEP(h, "xHCI halt (USBCMD Run/Stop <- 0, wait for HCHalted)");
    rmw(operational + 0x00, 1, 0);
    if (wait_mask(operational + 0x04, 1, 1, 100))
        return OPENBOOT_USB_HANDOVER_HALT;
    STEP(h, "DART stream %u TCR <- 0", OPENBOOT_USB_DART_SID);
    write32(DART(h) + 0x1004, 0);
    STEP(h, "DART stream %u TTBR <- 0", OPENBOOT_USB_DART_SID);
    write32(DART(h) + 0x1404, 0);
    STEP(h, "DART TLB flush +0x80 <- 0x101");
    write32(DART(h) + 0x80, 0x101);
    return dart_flush_wait(h) ? OPENBOOT_USB_HANDOVER_DART : 0;
}

/* The handover to a new image (`sideload image`): the xHCI controllers this stack runs keep their rings, their device context array and their DART tree in
 * this image's .bss (`hosts`), which the new image overwrites and clears, so each is halted and its DART stream cleared first, and its tick stops for good.
 * A port that never ran (no operational registers, or a guarded bring-up that is not through) is left alone. The count of ports halted, or the first
 * failure's OPENBOOT_USB_HANDOVER_* code (the others are still tried). */
int usb_raw_quiesce_all(void)
{
    int first_error = 0, halted = 0;

    for (u32 i = 0; i < OPENBOOT_USB_PORT_COUNT; i++) {
        struct usb_host *h = &hosts[i];
        int result;

        if (!h->port || h->handed_to_uefi || !h->controller.operational || (h->port->guarded && !h->controller_up))
            continue;
        h->handed_to_uefi = 1; /* from the first register write on, this stack is not run again */
        h->stepping = h->port->guarded;
        h->step_no = 0;
        result = quiesce(h);
        h->stepping = 0;
        printf("usb-drd%u: halted for the next image rc=%d\n", h->port->drd, result);
        if (result && !first_error)
            first_error = result;
        else if (!result)
            halted++;
    }
    return first_error ? first_error : halted;
}

/* A port whose host stack never ran has no DART tree and no xHCI state of ours: only the host role of usb_init_once(). */
static int host_role(struct usb_host *h)
{
    rmw(GLOBAL(h, DWC3_GCTL), DWC3_GCTL_PRTCAPDIR(DWC3_GCTL_PRTCAP_OTG), DWC3_GCTL_PRTCAPDIR(DWC3_GCTL_PRTCAP_HOST));
    int status = power_d0(h);
    if (status && status != -1)
        return OPENBOOT_USB_HANDOVER_POWER;
    host_tunables(h);
    return 0;
}

int usb_raw_prepare_for_uefi(uint32_t drd)
{
    const struct openboot_usb_port *port = openboot_usb_port_find(drd);
    if (!port)
        return OPENBOOT_USB_HANDOVER_NO_PORT;
    u32 index = (u32)(port - openboot_usb_ports);
    struct usb_host *h = &hosts[index];
    if (!h->port)
        attach(h, index);
    /* A guarded port needs the K49 power chain and PHY before any register of it may be read, and only its
     * finished bring-up has been through them. Anything else stays untouched and UEFI does not get it. */
    if (port->guarded && !h->controller_up) {
        printf("usb-drd%u: not handed to UEFI, its bring-up is not through (auto state %d), left untouched\n",
               port->drd, h->auto_state);
        return OPENBOOT_USB_HANDOVER_NOT_UP;
    }
    h->handed_to_uefi = 1; /* from the first register write on, this stack is not run again */
    h->stepping = port->guarded;
    h->step_no = 0;
    int result = h->controller.operational ? quiesce(h) : host_role(h);
    h->stepping = 0;
    printf("usb-drd%u: hand-over to UEFI rc=%d\n", port->drd, result);
    return result;
}

/* ---- usb-drd2 by hand: the "usb2 start" and "usb2 tick" monitor commands (main core), for debugging ---- */

static struct usb_host *usb2_host(void)
{
    for (u32 i = 0; i < OPENBOOT_USB_PORT_COUNT; i++)
        if (openboot_usb_ports[i].drd == USB2_DRD)
            return &hosts[i];
    return 0;
}

static const char *state_name(u32 state)
{
    static const char *const names[] = {"ABSENT", "ENUMERATE", "DISCOVER", "READY", "ERROR"};
    return state < sizeof(names) / sizeof(names[0]) ? names[state] : "?";
}

/* Runs the whole drd2 bring-up once, back to back: every step announced and followed by STEP_DELAY_MS (mdelay). 0: the xHCI
 * is up, with or without a device on the port (the log has the port reset result). Otherwise the failing rc;
 * -30..-33 is a skip, the DART and the controller untouched. Running it again redoes everything. While the
 * automatic bring-up (or the init after a plug) is running it refuses (USB2_BUSY) and touches nothing; before it
 * has started it cancels it. */
int openboot_usb2_start(void)
{
    struct usb_host *h = usb2_host();
    if (!h)
        return -1;
    if (h->auto_state == AUTO_RUN) {
        printf("usb-drd%u: usb2 start refused: the %s is running (step %u)\n", USB2_DRD,
               h->replug ? "re-plug init" : "automatic bring-up", h->step_no);
        return USB2_BUSY;
    }
    if (h->auto_state == AUTO_WAIT) {
        printf("usb-drd%u: automatic bring-up cancelled, usb2 start takes over\n", USB2_DRD);
        h->auto_state = AUTO_DONE;
    }
    h->stepping = 1;
    h->nonblock = 0;
    usb_loud = 1; /* typed at the monitor: the steps are what it is for */
    printf("usb-drd%u: usb2 start: bring-up step by step\n", USB2_DRD);
    usb2_reset(h);
    seq_run_all(h);
    usb_loud = 0;
    h->stepping = 0;
    int result = seq_finish(h);
    printf("usb-drd%u: usb2 start: done rc=%d after %u steps, controller %s\n", h->port->drd, result,
           h->step_no, h->controller_up ? "up" : "not started");
    return result;
}

/* One manager tick, whatever the one-second retry timer says: ABSENT goes to ENUMERATE, then DISCOVER,
 * then READY, one stage per command, each step announced before it runs. Returns the manager state, -1 when
 * the controller is not up, USB2_BUSY while the automatic bring-up or the init after a plug is running. */
int openboot_usb2_tick(void)
{
    struct usb_host *h = usb2_host();
    if (h && h->auto_state == AUTO_RUN) {
        printf("usb-drd%u: usb2 tick refused: the %s is running (step %u)\n", USB2_DRD,
               h->replug ? "re-plug init" : "automatic bring-up", h->step_no);
        return USB2_BUSY;
    }
    if (!h || !h->port || !h->controller_up) {
        printf("usb-drd%u: usb2 tick: no controller, run usb2 start first\n", USB2_DRD);
        return -1;
    }
    h->stepping = 1;
    usb_loud = 1;
    STEP(h, "manager tick in state %s", state_name(h->manager.state));
    h->last_error = h->manager.state == OPENBOOT_USB_ERROR;
    openboot_usb_manager_tick(&h->manager, h->manager.next_retry_ms);
    usb_loud = 0;
    h->stepping = h->auto_state == AUTO_RUN; /* the tick may have found a plug and started the re-plug init */
    printf("usb-drd%u: usb2 tick: state %s\n", h->port->drd, state_name(h->manager.state));
    return (int)h->manager.state;
}
