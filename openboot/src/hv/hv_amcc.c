/* SPDX-License-Identifier: MIT */
/* SPDX-FileCopyrightText: The Asahi Linux Contributors */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "adt.h"
#include "hv.h"
#include "hv_sprr.h"
#include "utils.h"

#define AMCC_MAX_PLANES       512
#define AMCC_INTSTS(n)        (0x25004 + 8 * (n))
#define AMCC_UNEXP_RT_HIT_DIR BIT(8)

static struct {
    u64 base;
    u32 irq;
} amcc_planes[AMCC_MAX_PLANES];
static u32 amcc_plane_count;

bool hv_amcc_handle_irq(u32 irq)
{
    if (hv_sptm_mode != SPTM_EMULATION)
        return false;

    for (u32 i = 0; i < amcc_plane_count; i++) {
        if (amcc_planes[i].irq != irq)
            continue;

        u64 base = amcc_planes[i].base;
        u32 status = read32(base + AMCC_INTSTS(1));
        if (status & AMCC_UNEXP_RT_HIT_DIR)
            printf("hv_amcc: Got UNEXP_RT_HIT_DIR interrupt for plane %d\n", i);
        else
            return false;

        /* ACK the interrupt and make sure the store has fully completed */
        write32(base + AMCC_INTSTS(1), AMCC_UNEXP_RT_HIT_DIR);
        sysop("dsb sy");

        /*
         * Only forward the interrupt to the guest if there are any other pending AMCC
         * interrupts because XNU will also panic if it gets an interrupt but then
         * finds nothing in the AMCC registers.
         */
        u32 pending = 0;
        for (u32 j = 0; j < 7; j++) {
            u32 value = read32(base + AMCC_INTSTS(j));
            if (j == 1)
                value &= ~AMCC_UNEXP_RT_HIT_DIR;
            pending |= value;
        }

        /*
         * Returning early is fine here since the IRQ will just fire again if anything
         * else is pending.
         */
        return !pending;
    }

    return false;
}

/* ADT integers are not always 32 bits wide; accept any little-endian width up to 8 bytes */
static bool get_uint(int node, const char *name, u32 *out)
{
    u32 len;
    const u8 *prop = adt_getprop(adt, node, name, &len);
    if (!prop || !len || len > 8)
        return false;

    u64 value = 0;
    for (u32 i = 0; i < len; i++)
        value |= (u64)prop[i] << (8 * i);

    *out = value;
    return true;
}

bool hv_amcc_init(void)
{
    amcc_plane_count = 0;

    if (hv_sptm_mode != SPTM_EMULATION)
        return true;

    int path[8];
    int error_handler_node = adt_path_offset_trace(adt, "/arm-io/error-handler", path);
    if (error_handler_node < 0) {
        printf("hv_amcc: no /arm-io/error-handler\n");
        return false;
    }

    int amcc_node = adt_path_offset(adt, "/chosen/lock-regs/amcc");
    if (amcc_node < 0) {
        printf("hv_amcc: no /chosen/lock-regs/amcc\n");
        return false;
    }

    struct {
        u32 tag, reg_start, count, irq_start, irq_count, unk;
    } metadata;
    u32 enabled, planes, stride;

    const u32 *irqs;

    if (ADT_GETPROP(adt, error_handler_node, "amcc-metadata", &metadata) == sizeof(metadata)) {
        if (ADT_GETPROP(adt, error_handler_node, "amcc-enable-mask", &enabled) != sizeof(enabled)) {
            /*
             * Older memory controller (M1): no enable mask and one IRQ per AMCC instance
             * rather than one per plane. The interrupt filtering below does not apply, so
             * run without it instead of refusing to start the hypervisor.
             */
            printf("hv_amcc: no amcc-enable-mask (older MCC), AMCC IRQ filtering disabled\n");
            return true;
        }

        irqs = adt_getprop(adt, error_handler_node, "interrupts", NULL);
    } else {
        /* T6050: the AMCC instances are described by the mcc node, the IRQs by its child */
        u32 reg_idx, count;
        int mcc_node = adt_path_offset_trace(adt, "/arm-io/mcc", path);
        int amcc_eh_node = adt_path_offset(adt, "/arm-io/error-handler/amcc-error-handler");
        if (mcc_node < 0 || amcc_eh_node < 0 ||
            !get_uint(mcc_node, "amcc-reg-idx", &reg_idx) ||
            !get_uint(mcc_node, "amcc-count", &count) ||
            !get_uint(mcc_node, "amcc-enable-mask", &enabled)) {
            printf("hv_amcc: mcc props: mcc=%d eh=%d\n", mcc_node, amcc_eh_node);
            return false;
        }

        metadata.reg_start = reg_idx;
        metadata.count = count;
        metadata.irq_start = 0;
        irqs = adt_getprop(adt, amcc_eh_node, "interrupts", NULL);
    }

    if (!get_uint(amcc_node, "plane-count", &planes) || !get_uint(amcc_node, "plane-stride", &stride) ||
        !irqs) {
        printf("hv_amcc: plane props or irqs missing (irqs=%p)\n", irqs);
        return false;
    }

    printf("hv_amcc: count=%u planes=%u stride=%#x enabled=%#x reg_start=%u irq_start=%u\n",
           metadata.count, planes, stride, enabled, metadata.reg_start, metadata.irq_start);

    for (u32 instance = 0; instance < metadata.count; instance++) {
        if (!(enabled & BIT(instance)))
            continue;

        u64 base;
        if (adt_get_reg(adt, path, "reg", metadata.reg_start + instance, &base, NULL) < 0) {
            printf("hv_amcc: reg %u missing\n", metadata.reg_start + instance);
            return false;
        }

        for (u32 plane = 0; plane < planes; plane++) {
            if (amcc_plane_count == ARRAY_SIZE(amcc_planes)) {
                printf("hv_amcc: OVERFLOW amcc_planes[%u] at instance=%u plane=%u "
                       "(count=%u planes=%u)\n",
                       (u32)ARRAY_SIZE(amcc_planes), instance, plane, metadata.count, planes);
                return false;
            }
            u32 irq = irqs[metadata.irq_start + instance * planes + plane];
            amcc_planes[amcc_plane_count].irq = irq;
            amcc_planes[amcc_plane_count++].base = base + (u64)plane * stride;
        }
    }

    if (!amcc_plane_count)
        return true;

    if (!hv_aic_hook()) {
        printf("hv_amcc: hv_aic_hook failed (planes=%u)\n", amcc_plane_count);
        return false;
    }
    return true;
}
