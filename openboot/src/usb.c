/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: The Asahi Linux Contributors */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Portions derived from m1n1, MIT, see openboot/LICENSE.MIT */

#include "usb.h"
#include "usb_phy2.h"
#include "adt.h"
#include "dbg/dbg_config.h"
#include "dbg/dbg_mode.h"
#include "dbg/dbg_region.h"
#include "i2c.h"
#include "iodev.h"
#include "malloc.h"
#include "pmgr.h"
#include "string.h"
#include "tps6598x.h"
#include "types.h"
#if OB_HOLD
#include "dart.h"
#include "usb_dwc3.h"
#endif
#include "usb_dwc3_regs.h"
#include "utils.h"
#include "vsprintf.h"

#if USB_PORT_COUNT > 100
#error "USB_PORT_COUNT is limited to 100 to prevent overflow in ADT path names"
#endif

// HPM_PATH string is at most
// "/arm-io/i2cX" (12) + "/" + hpmBusManagerX (14) + "/" + "hpmX" (4) + '\0'
#define MAX_HPM_PATH_LEN 40

static tps6598x_irq_state_t tps6598x_irq_state[USB_PORT_COUNT];
static bool usb_is_initialized = false;

/* USB2 PHY regs */
#define USB2PHY_USBCTL           0x00
#define USB2PHY_USBCTL_USB_MODE  0x7
#define USB2PHY_USBCTL_RUN       2
#define USB2PHY_USBCTL_ISOLATION 4

#define USB2PHY_CTL             0x04
#define USB2PHY_CTL_RESET       BIT(0)
#define USB2PHY_CTL_PORT_RESET  BIT(1)
#define USB2PHY_CTL_APB_RESET_N BIT(2)
#define USB2PHY_CTL_SIDDQ       BIT(3)

#define USB2PHY_SIG                      0x08
#define USB2PHY_SIG_VBUSDET_FORCE_VAL    BIT(0)
#define USB2PHY_SIG_VBUSDET_FORCE_EN     BIT(1)
#define USB2PHY_SIG_VBUSVLDEXT_FORCE_VAL BIT(2)
#define USB2PHY_SIG_VBUSVLDEXT_FORCE_EN  BIT(3)
#define USB2PHY_SIG_HOST                 (7 << 12)

#define USB2PHY_MISCTUNE                 0x1c
#define USB2PHY_MISCTUNE_APBCLK_GATE_OFF BIT(29)
#define USB2PHY_MISCTUNE_REFCLK_GATE_OFF BIT(30)

#define PIPEHANDLER_MUX_CTRL             0x0c
#ifdef USB_SS_DIRECT
/* this SoC: PIPE_MODE [1:0], PIPE_CLK_EN [6:4] (macOS setUSB3Mode); the values below are the Asahi layout of the older SoCs */
#define PIPEHANDLER_MUX_SS_USB3        0x10
#define PIPEHANDLER_MUX_SS_USB4_TUNNEL 0x21
#define PIPEHANDLER_MUX_SS_DUMMY       0x42
#endif
#define PIPEHANDLER_MUX_CTRL_USB3        0x08
#define PIPEHANDLER_MUX_CTRL_USB4_TUNNEL 0x11
#define PIPEHANDLER_MUX_CTRL_DUMMY       0x22

#define PIPEHANDLER_LOCK_REQ 0x10
#define PIPEHANDLER_LOCK_ACK 0x14
#define PIPEHANDLER_LOCK_EN  BIT(0)

#define PIPEHANDLER_AON_GEN                     0x1C
#define PIPEHANDLER_AON_GEN_DWC3_FORCE_CLAMP_EN BIT(4)
#define PIPEHANDLER_AON_GEN_DWC3_RESET_N        BIT(0)

#define PIPEHANDLER_NONSELECTED_OVERRIDE 0x20
#define PIPEHANDLER_NATIVE_RESET         BIT(12)
#define PIPEHANDLER_DUMMY_PHY_EN         BIT(15)
#define PIPEHANDLER_NATIVE_POWER_DOWN    GENMASK(3, 0)

int usb_drd_get_regs(u32 idx, struct usb_drd_regs *regs)
{
    int adt_drd_path[8];
    int adt_drd_offset;
    int adt_phy_path[8];
    int adt_phy_offset;
    char phy_path[sizeof(FMT_ATC_PATH)];
    char drd_path[sizeof(FMT_DRD_PATH)];

    snprintf(drd_path, sizeof(drd_path), FMT_DRD_PATH, idx);
    adt_drd_offset = adt_path_offset_trace(adt, drd_path, adt_drd_path);
    if (adt_drd_offset < 0) {
        // Nonexistent device
        return -1;
    }

    snprintf(phy_path, sizeof(phy_path), FMT_ATC_PATH, idx);
    adt_phy_offset = adt_path_offset_trace(adt, phy_path, adt_phy_path);
    if (adt_phy_offset < 0) {
        printf("usb: Error getting phy node %s\n", phy_path);
        return -1;
    }

    if (adt_get_reg(adt, adt_phy_path, "reg", 0, &regs->atc, NULL) < 0) {
        printf("usb: Error getting reg with index 0 for %s.\n", phy_path);
        return -1;
    }
    if (adt_get_reg(adt, adt_drd_path, "reg", 0, &regs->drd_regs, NULL) < 0) {
        printf("usb: Error getting reg with index 0 for %s.\n", drd_path);
        return -1;
    }
    if (adt_get_reg(adt, adt_drd_path, "reg", 3, &regs->drd_regs_unk3, NULL) < 0) {
        printf("usb: Error getting reg with index 3 for %s.\n", drd_path);
        return -1;
    }

    return 0;
}

static void usb_phy2_mmio_wr(void *ctx, u32 off, u32 val)
{
    write32((uintptr_t)ctx + off, val);
}

int usb_phy_bringup(u32 idx)
{
    char path[24];

    if (idx >= USB_PORT_COUNT)
        return -1;

    struct usb_drd_regs usb_regs;
    if (usb_drd_get_regs(idx, &usb_regs) < 0)
        return -1;

    snprintf(path, sizeof(path), FMT_ATC_PATH, idx);
    if (pmgr_adt_power_enable(path) < 0)
        return -1;

    snprintf(path, sizeof(path), FMT_DART_PATH, idx);
    if (pmgr_adt_power_enable(path) < 0)
        return -1;

    snprintf(path, sizeof(path), FMT_DRD_PATH, idx);
    if (pmgr_adt_power_enable(path) < 0)
        return -1;

    /* the USB2 PHY steps are usb_phy2_sequence, shared with the EL2 PHY kick (CTL reads back as written: 3, 2, 0) */
    usb_phy2_sequence(usb_phy2_mmio_wr, (void *)usb_regs.atc);

#ifdef USB_SS_DIRECT
    /* USB_SS_DIRECT: the ports other than the debug link park the USB3 PIPE on this SoC's dummy (mode 2, clock 4) with the macOS
     * NON_SELECTED value (NPD 2, NATIVE_RESET), so `tb ss` can switch it to the ATC PHY. The debug link keeps the values below. */
    if (idx != DBG_PORT_DEFAULT) {
        write32(usb_regs.drd_regs_unk3 + PIPEHANDLER_MUX_CTRL, PIPEHANDLER_MUX_SS_DUMMY);
        write32(usb_regs.drd_regs_unk3 + PIPEHANDLER_AON_GEN, PIPEHANDLER_AON_GEN_DWC3_RESET_N);
        mask32(usb_regs.drd_regs_unk3 + PIPEHANDLER_NONSELECTED_OVERRIDE, PIPEHANDLER_NATIVE_RESET | PIPEHANDLER_NATIVE_POWER_DOWN,
               PIPEHANDLER_NATIVE_RESET | 2);
        return 0;
    }
#endif
    write32(usb_regs.drd_regs_unk3 + PIPEHANDLER_MUX_CTRL, PIPEHANDLER_MUX_CTRL_DUMMY);
    write32(usb_regs.drd_regs_unk3 + PIPEHANDLER_AON_GEN, PIPEHANDLER_AON_GEN_DWC3_RESET_N);
    write32(usb_regs.drd_regs_unk3 + PIPEHANDLER_NONSELECTED_OVERRIDE, 0x9332);

    return 0;
}

#if OB_HOLD
/* The hold module's gadget: the CDC driver of the m1n1 proxy on usb-drd0 only, as the USB0 iodev. Nothing here touches the other ports. */
static dart_dev_t *usb_dart_init(u32 idx)
{
    int mapper_offset;
    char path[sizeof(FMT_DART_MAPPER_PATH)];

    snprintf(path, sizeof(path), FMT_DART_MAPPER_PATH, idx, idx);
    mapper_offset = adt_path_offset(adt, path);
    if (mapper_offset < 0) {
        // Device not present
        return NULL;
    }

    u32 dart_idx;
    if (ADT_GETPROP(adt, mapper_offset, "reg", &dart_idx) < 0) {
        printf("usb: Error getting DART %s device index/\n", path);
        return NULL;
    }

    snprintf(path, sizeof(path), FMT_DART_PATH, idx);
    return dart_init_adt(path, 1, dart_idx, false);
}

static ssize_t usb_0_can_read(void *dev)
{
    return usb_dwc3_can_read(dev, CDC_ACM_PIPE_0);
}

static bool usb_0_can_write(void *dev)
{
    return usb_dwc3_can_write(dev, CDC_ACM_PIPE_0);
}

static ssize_t usb_0_read(void *dev, void *buf, size_t count)
{
    return usb_dwc3_read(dev, CDC_ACM_PIPE_0, buf, count);
}

static ssize_t usb_0_write(void *dev, const void *buf, size_t count)
{
    return usb_dwc3_write(dev, CDC_ACM_PIPE_0, buf, count);
}

static ssize_t usb_0_queue(void *dev, const void *buf, size_t count)
{
    return usb_dwc3_queue(dev, CDC_ACM_PIPE_0, buf, count);
}

static void usb_0_handle_events(void *dev)
{
    usb_dwc3_handle_events(dev);
}

static void usb_0_flush(void *dev)
{
    usb_dwc3_flush(dev, CDC_ACM_PIPE_0);
}

static struct iodev_ops iodev_usb_ops = {
    .can_read = usb_0_can_read,
    .can_write = usb_0_can_write,
    .read = usb_0_read,
    .write = usb_0_write,
    .queue = usb_0_queue,
    .flush = usb_0_flush,
    .handle_events = usb_0_handle_events,
};

bool usb_iodev_init(void)
{
    const u32 idx = DBG_PORT_DEFAULT;
    struct usb_drd_regs usb_reg;
    dart_dev_t *dart = usb_dart_init(idx);
    dwc3_dev_t *opaque;
    struct iodev *usb_iodev;

    if (!dart || usb_drd_get_regs(idx, &usb_reg) < 0)
        return false;
    opaque = usb_dwc3_init(usb_reg.drd_regs, dart);
    if (!opaque)
        return false;

    usb_iodev = memalign(SPINLOCK_ALIGN, sizeof(*usb_iodev));
    if (!usb_iodev) {
        usb_dwc3_shutdown(opaque);
        return false;
    }
    usb_iodev->ops = &iodev_usb_ops;
    usb_iodev->opaque = opaque;
    usb_iodev->usage = USAGE_CONSOLE | USAGE_UARTPROXY;
    spin_init(&usb_iodev->lock);

    iodev_register_device(IODEV_USB0 + idx, usb_iodev);
    printf("USB%d: initialized at %p\n", idx, opaque);
    return true;
}

u32 usb_iodev_bus_resets(void)
{
    return usb_dwc3_usbrst_count(iodev_get_opaque(IODEV_USB0 + DBG_PORT_DEFAULT));
}

/* Read-only diagnostics of the hold's gadget: the controller line (usb_dwc3_diag), then the atc-phy USB2 registers (USBCTL, CTL, SIG as usb_phy_bringup left them) and the
 * pipe handler's MUX_CTRL / AON_GEN / NONSELECTED_OVERRIDE. A line of at most buf cap characters. */
int usb_iodev_diag(char *buf, size_t cap)
{
    struct usb_drd_regs r;
    char d[200];
    void *dev = iodev_get_opaque(IODEV_USB0 + DBG_PORT_DEFAULT);

    usb_dwc3_diag(dev, d, sizeof d);
    if (usb_drd_get_regs(DBG_PORT_DEFAULT, &r) < 0)
        return snprintf(buf, cap, "%s phy=?", d);
    return snprintf(buf, cap, "%s atc usbctl=%08x ctl=%08x sig=%08x ph mux=%08x aon=%08x nonsel=%08x", d, read32(r.atc + USB2PHY_OFF_USBCTL), read32(r.atc + USB2PHY_OFF_CTL),
                    read32(r.atc + USB2PHY_OFF_SIG), read32(r.drd_regs_unk3 + PIPEHANDLER_MUX_CTRL), read32(r.drd_regs_unk3 + PIPEHANDLER_AON_GEN),
                    read32(r.drd_regs_unk3 + PIPEHANDLER_NONSELECTED_OVERRIDE));
}

bool usb_iodev_dtr(void)
{
    return usb_dwc3_pipe_dtr(iodev_get_opaque(IODEV_USB0 + DBG_PORT_DEFAULT), CDC_ACM_PIPE_0);
}

void usb_iodev_shutdown(void)
{
    struct iodev *usb_iodev = iodev_unregister_device(IODEV_USB0 + DBG_PORT_DEFAULT);

    if (!usb_iodev)
        return;
    printf("USB%d: shutdown\n", DBG_PORT_DEFAULT);
    usb_dwc3_shutdown(usb_iodev->opaque);
    free(usb_iodev);
}
#endif

static int hpm_idx(char *hpm_path)
{
    const char *name = strrchr(hpm_path, '/');
    if (!name)
        return -1;
    if (strncmp(name + 1, "hpm", 3) != 0)
        return -1; // unexpected hpm node name
    u8 idx = name[4] - '0';
    if (idx > 9)
        return -2; // unexpected hpm index
    return idx;
}

// The debug core owns the debug port (and its hpm) in debug mode; usb_init leaves both alone
static bool usb_port_is_debug(int idx)
{
    return dbg_mode == DBG_MODE_ON && idx == DBG_PORT_DEFAULT;
}

static bool usb_init_match(char *hpm_path, void *ctx)
{
    (void)ctx;
    int idx = hpm_idx(hpm_path);
    if (idx < 0 || usb_port_is_debug(idx))
        return false;
    if (idx > USB_PORT_COUNT)
        return false;
    return true;
}

static int usb_init_one(char *hpm_path, tps6598x_dev_t *tps, void *ctx)
{
    (void)ctx;
    int idx = hpm_idx(hpm_path);

    if (tps6598x_powerup(tps) < 0)
        printf("usb: tps6598x_powerup failed for %s.\n", hpm_path);

    if (tps6598x_disable_irqs(tps, &tps6598x_irq_state[idx]))
        printf("usb: unable to disable IRQ masks for %s.\n", hpm_path);

    return 0;
}

void usb_init(void)
{
    if (usb_is_initialized)
        return;

    /*
     * A7-A11 uses a custom internal otg controller with the peripheral part
     * being dwc2.
     */
    if (adt_path_offset(adt, "/arm-io/otgphyctrl") > 0 &&
        adt_path_offset(adt, "/arm-io/usb-complex") > 0) {
        /* We do not support the custom controller and dwc2 (yet). */
        return;
    }

    tps6598x_foreach_hpm(usb_init_match, usb_init_one, NULL, true);

    for (int idx = 0; idx < USB_PORT_COUNT; ++idx) {
        if (usb_port_is_debug(idx))
            continue;
        usb_phy_bringup(idx); /* Fails on missing devices, just continue */
    }

    usb_is_initialized = true;
}
