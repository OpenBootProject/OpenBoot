/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: The Asahi Linux Contributors */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Portions derived from m1n1, MIT, see openboot/LICENSE.MIT */

#include "early_logo.h"
#include "adt.h"
#include "chickens.h"
#include "dbg/dbg_core.h"
#include "devident.h"
#include "dockchannel_uart.h"
#include "exception.h"
#include "fdpkg.h"
#include "firmware.h"
#include "ob_layout.h"
#include "smp.h"
#include "string.h"
#include "types.h"
#include "uart.h"
#include "utils.h"
#include "xnuboot.h"

u64 boot_args_addr;
struct boot_args cur_boot_args;
void *adt;

/* True when booted as the SPTM-managed kernel (path C): EL1, MMU on from entry,
 * image laid out as a BootKC with a live BootKC-rx region. */
bool sptm_boot;

static void sptm_boot_detect(void)
{
    sptm_boot = false;
    if (in_el2())
        return;
    if (!(mrs(SCTLR_EL1) & SCTLR_M))
        return;

    /* MMU is on at EL1: we were launched by SPTM. Verify via the ADT (the
     * device tree pointer is already a mapped VA in this mode). */
    struct boot_args *args = &cur_boot_args;
    void *dt = (void *)((u64)args->devtree);
    int node = adt_path_offset(dt, "/chosen/memory-map");
    if (node < 0)
        return;
    u64 rx[2] = {0, 0};
    if (adt_getprop(dt, node, "BootKC-rx", NULL) &&
        ADT_GETPROP(dt, node, "BootKC-rx", rx) == sizeof(rx) && rx[1] != 0)
        sptm_boot = true;
}

struct rela_entry {
    uint64_t off, type, addend;
};

void debug_putc(char c);
void openboot_main(void);

extern char _bss_start[0];
extern char _bss_end[0];

#define R_AARCH64_RELATIVE 1027

void apply_rela(uint64_t base, struct rela_entry *rela_start, struct rela_entry *rela_end)
{
    struct rela_entry *e = rela_start;

    while (e < rela_end) {
        switch (e->type) {
            case R_AARCH64_RELATIVE:
                *(u64 *)(base + e->off) = base + e->addend;
                break;
            default:
                debug_putc('R');
                debug_putc('!');
                while (1)
                    ;
        }
        e++;
    }
}

extern uint32_t _v_sp0_sync[], _v_sp0_irq[], _v_sp0_fiq[], _v_sp0_serr[];
void pan_fixup(void)
{
    if (supports_pan())
        return;

    /* Patch msr pan, #0 to nop */
    _v_sp0_sync[0] = 0xd503201f;
    _v_sp0_irq[0] = 0xd503201f;
    _v_sp0_fiq[0] = 0xd503201f;
    _v_sp0_serr[0] = 0xd503201f;

    sysop("isb");
}

u64 boot_flags, mem_size_actual;
void dump_boot_args(struct boot_args *ba)
{
    if (ba->revision > 3) {
        printf("Unsupported boot_args revision %hu\n!", ba->revision);
    }

    printf("  revision:     %d\n", ba->revision);
    printf("  version:      %d\n", ba->version);
    printf("  virt_base:    0x%lx\n", ba->virt_base);
    printf("  phys_base:    0x%lx\n", ba->phys_base);
    printf("  mem_size:     0x%lx\n", ba->mem_size);
    printf("  top_of_kdata: 0x%lx\n", ba->top_of_kernel_data);
    printf("  video:\n");
    printf("    base:       0x%lx\n", ba->video.base);
    printf("    display:    0x%lx\n", ba->video.display);
    printf("    stride:     0x%lx\n", ba->video.stride);
    printf("    width:      %lu\n", ba->video.width);
    printf("    height:     %lu\n", ba->video.height);
    printf("    depth:      %lubpp\n", ba->video.depth & 0xff);
    printf("    density:    %lu\n", ba->video.depth >> 16);
    printf("  machine_type: %d\n", ba->machine_type);
    printf("  devtree:      %p\n", ba->devtree);
    printf("  devtree_size: 0x%x\n", ba->devtree_size);
    int node = adt_path_offset(adt, "/chosen");

    if (node < 0) {
        printf("ADT: no /chosen found\n");
        return;
    }

    /* This is called very early - before firmware information is initialized */
    u32 len;
    const char *p = adt_getprop(adt, node, "firmware-version", &len);
    if (!p) {
        printf("ADT: failed to find firmware-version\n");
        return;
    }

    uint16_t version = ba->revision;
    u32 iboot_min[IBOOT_VER_COMP] = {0};
    u32 iboot_version[IBOOT_VER_COMP] = {0};
    u32 iboot_ba_v1_max[IBOOT_VER_COMP] = {5539}; /* iOS 13 = 5540 */

    firmware_parse_version(p, iboot_version);
    if (firmware_iboot_in_range(iboot_min, iboot_ba_v1_max, iboot_version))
        version = 1;

    switch (version) {
        case 1:
            printf("  cmdline:      %s\n", ba->rv1.cmdline);
            printf("  boot_flags:   0x%lx\n", ba->rv1.boot_flags);
            printf("  mem_size_act: 0x%lx\n", ba->rv1.mem_size_actual);
            boot_flags = ba->rv1.boot_flags;
            mem_size_actual = ba->rv1.mem_size_actual;
            break;
        case 2:
            printf("  cmdline:      %s\n", ba->rv2.cmdline);
            printf("  boot_flags:   0x%lx\n", ba->rv2.boot_flags);
            printf("  mem_size_act: 0x%lx\n", ba->rv2.mem_size_actual);
            boot_flags = ba->rv2.boot_flags;
            mem_size_actual = ba->rv2.mem_size_actual;
            break;
        case 3:
        default:
            printf("  cmdline:      %s\n", ba->rv3.cmdline);
            printf("  boot_flags:   0x%lx\n", ba->rv3.boot_flags);
            printf("  mem_size_act: 0x%lx\n", ba->rv3.mem_size_actual);
            boot_flags = ba->rv3.boot_flags;
            mem_size_actual = ba->rv3.mem_size_actual;
            break;
    }
    if (!mem_size_actual) {
        if (chip_id == T8012) {
            int anode = adt_path_offset(adt, "/arm-io/mcc");

            /*
             * For T8012, compute mem_size_actual from the amount of memory channels
             * enabled as there are large amounts of reserved memory intended as
             * SSD cache. Cannot use dram-size, it may not exist in older firmwares.
             * /arm-io/mcc/dcs_num_channels is changed from 4 to 2 by iBoot on 1 GB RAM
             * models.
             */

            u32 dcs_num_channels = 0;
            if (anode > 0 && ADT_GETPROP(adt, anode, "dcs_num_channels", &dcs_num_channels) > 0)
                mem_size_actual = dcs_num_channels * 0x20000000;
            else
                mem_size_actual = 0x40000000;
        } else {
            mem_size_actual = ALIGN_UP(ba->phys_base + ba->mem_size - 0x800000000, BIT(30));
        }
        printf("Correcting mem_size_actual to 0x%lx\n", mem_size_actual);
    }
}

extern void get_device_info(void);
void _start_c(void *boot_args, void *base)
{
    u32 cpu_id = 0;

    memset64(_bss_start, 0, _bss_end - _bss_start);
    boot_args_addr = (u64)boot_args;
    memcpy(&cur_boot_args, boot_args, sizeof(cur_boot_args));

    /* First picture of the boot: black screen and the paw, from boot_args.video alone; before any ADT/UART/heap work. Skips itself with the MMU on. */
    early_logo_draw(&cur_boot_args);

    sptm_boot_detect();

    if (sptm_boot) {
        /* Handoff page tables map the device tree at its boot-args VA. */
        adt = (void *)((u64)cur_boot_args.devtree);
    } else {
        adt = (void *)(((u64)cur_boot_args.devtree) - cur_boot_args.virt_base +
                       cur_boot_args.phys_base);
    }

#ifndef BRINGUP
    int node = adt_path_offset(adt, "/cpus");
    if (node >= 0) {
        ADT_FOREACH_CHILD(adt, node)
        {
            const char *state = adt_getprop(adt, node, "state", NULL);
            if (!state)
                continue;
            if (strcmp(state, "running") == 0)
                if (ADT_GETPROP(adt, node, "cpu-id", &cpu_id) == sizeof(cpu_id))
                    break;
        }
    }
#endif

    if (in_el2())
        msr(TPIDR_EL2, cpu_id);
    else
        msr(TPIDR_EL1, cpu_id);

    /* Before the first console write: every write is copied into the lifeline ring, whose address comes from the ADT (device-config phase 0).
     * ob_layout_resolve reads only boot_args and the ADT; what the console writes before it is held in a bounded buffer. */
    ob_layout_resolve(adt, cur_boot_args.phys_base, cur_boot_args.mem_size, (u64)(uintptr_t)base, (u64)(uintptr_t)_end - (u64)(uintptr_t)_base,
                      _payload_start, FDPKG_PKG_SIZE);

    int ret = uart_init();
    if (ret < 0) {
        debug_putc('!');
    }

    /* Use Dockchannel as a secondary UART for now and ignore failure */
    dockchannel_uart_init();

    uart_puts("Initializing");
    ob_layout_enforce(); /* what was decided; on a refusal the message and a stop */
    get_device_info();
    /* The device identity (descriptor, tier, quirk mask) exists from here on: code before this point (ob_layout_resolve, lifeline, uart) cannot
     * ask for a quirk. Written before init_cpu, so readers with the MMU off see it. */
    devident_init(chip_id, board_id);

    printf("CPU init (MIDR: 0x%lx smp_id:0x%x)...\n", mrs(MIDR_EL1), smp_id());
    init_cpu();
    printf("\n");

    printf("boot_args at %p\n", boot_args);

    dump_boot_args(&cur_boot_args);
    printf("\n");

    exception_initialize();
    openboot_main();
}

/* Secondary SMP core boot */
void _cpu_reset_c(void *stack)
{
    // before any output: a non-boot printf with the MMU off writes the lifeline ring
    if (dbg_core_is_me())
        dbg_core_entry(stack);

    if (!is_boot_cpu())
        uart_puts("RVBAR entry on secondary CPU");
    else
        uart_puts("RVBAR entry on primary CPU");

    printf("\n  Stack base: %p\n", stack);
    printf("  MPIDR: 0x%lx\n", mrs(MPIDR_EL1));
    init_cpu();
    printf("  Running in EL%lu\n\n", mrs(CurrentEL) >> 2);

    exception_initialize();

    if (in_el3()) {
        smp_secondary_prep_el3();
        return;
    }

    /* This entry reaches openboot_main without get_device_info and therefore without devident_init, so a quirk query on this path panics loudly
     * by design. Inference, not verified on hardware: this is not the entry taken on the M5 raw-EL2 path. */
    if (!is_boot_cpu())
        smp_secondary_entry();
    else
        openboot_main();
}
