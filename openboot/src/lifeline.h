/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * Lifeline debug channel.
 *
 * Two independent mechanisms to keep debug output alive across a UEFI
 * launch hang:
 *
 * 1. A DRAM log carveout (magic + ring buffer) at a fixed physical address
 *    below the UEFI FD.  Every console write (printf, exception dumps)
 *    is appended here.  After any hang + VDM reboot, the next stage-1 boot
 *    prints the previous boot's tail, so a silent hang still leaves a log.
 *
 * 2. A "lifeline" secondary CPU parked in EL2 polling the USB iodev, so the
 *    proxy protocol keeps answering even while the BSP is dead in UEFI.
 *    Start it right before uefi_launch() and it services NOP/PROXY/
 *    MEMREAD/MEMWRITE on the USB vuart from its own stack.
 */

#ifndef __LIFELINE_H__
#define __LIFELINE_H__

#include "ob_layout.h"
#include "types.h"

/* The carveout of the log: derived at the start of the boot (ob_layout_resolve, devlayout.h rule A: end of the load island - 0xb00000), above
 * any slide of the boot object and clear of the window of the default FD base. On the M5 Pro it is 0x10023500000, the literal this macro held
 * before (tests/dbg_host/j716s_layout.h M5_LIFELINE_LOG_BASE, compared by test_devlayout). Not a constant expression. */
#define LIFELINE_LOG_BASE ((unsigned long long)ob_layout.lifeline_log_base)
#define LIFELINE_LOG_SIZE 0x10000ULL /* 64 KiB */
#define LIFELINE_LOG_HDR  0x40
#define LIFELINE_LOG_DATA (LIFELINE_LOG_SIZE - LIFELINE_LOG_HDR)

/* Fixed 64 KiB bounce buffer for linearized log reads (proxy op 0x160b).
 * Sits BELOW the ring so the protected region [bounce, ring_end) is one block. */
#define LIFELINE_LOG_BOUNCE_BASE (LIFELINE_LOG_BASE - LIFELINE_LOG_SIZE)
#define LIFELINE_REGION_BASE     LIFELINE_LOG_BOUNCE_BASE
#define LIFELINE_REGION_SIZE     (2 * LIFELINE_LOG_SIZE)

#define LIFELINE_LOG_MAGIC 0x4f424c4c31445547ULL /* "OBLL1DUG" */

typedef struct {
    u64 magic;      /* LIFELINE_LOG_MAGIC when valid */
    u64 size;       /* LIFELINE_LOG_SIZE */
    u64 write_off;  /* total bytes ever written (mod LIFELINE_LOG_DATA for ring) */
    u64 generation; /* incremented per boot that adopted the carveout */
    u32 crc32;      /* over data[0 .. min(write_off, DATA)) last-generation snapshot; 0 = unused */
    u32 flags;
    u64 time_base;  /* wall-clock epoch seconds at ticks_base (0 = uncalibrated) */
    u64 ticks_base; /* CNTPCT value when time_base was taken */
    u64 _pad;       /* keep data at offset 0x40: header + data must fit LOG_SIZE; the UEFI
                       firmware keeps its framebuffer console text row here (OpenBootLogLib) */
    char data[LIFELINE_LOG_DATA];
} lifeline_log_t;

void lifeline_log_init(void); /* adopt or reset the carveout: it clears the previous boot's log, so openboot_main calls lifeline_log_boot instead */
void lifeline_log_boot(void); /* print the previous boot's tail, then adopt the carveout; call once, very early */
void lifeline_log_write(const void *buf, size_t len);
void lifeline_log_dump_previous(void); /* print tail of previous boot, then reset */

/* Calibrate the wall clock: the host passes the real epoch seconds (e.g. from
 * the sync proxy op); we anchor it against CNTPCT so later stamps are real
 * time, not uptime. */
void lifeline_time_calibrate(u64 host_epoch_seconds);

/* Disk persistence (NVMe).  lifeline_disk_sync(host_epoch) snapshots the ring
 * to the obll.log exFAT file on the OBLLLOG partition; pass the real epoch to
 * also calibrate the log clock, or 0 to skip calibration. */
bool lifeline_disk_sync(u64 host_epoch);
void lifeline_disk_load(void);

/* Host-facing log API (proxy ops).  The ring is addressable as a logical
 * stream [0, write_off) for offset/length reads (pagination by the host). */
u64 lifeline_log_write_off(void);
u64 lifeline_log_tail(char *buf, u64 max); /* the last bytes of this boot's ring into buf (no bounce buffer) */
u64 lifeline_log_generation(void);
u64 lifeline_log_linearize(u64 offset, u64 len); /* -> bounce, count returned */
void *lifeline_log_bounce(void);
void lifeline_log_clear(void);            /* ring only; sync() to truncate disk */
u64 lifeline_log_write_mem(u64 addr, u64 len);

#endif