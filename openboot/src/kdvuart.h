/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * KD_VUART=1: the guest's virtual serial port for Windows kernel debugging (WinDbg over serial). A PL011 UART emulated at a guest PA that stage 2
 * leaves unmapped (every access faults to EL2, el2_kdvuart.c); DBG2 (OpenBootAcpiDxe, OPENBOOT_KD_VUART) tells Windows where it is, kdcom drives it
 * polled. This file is the pure part: the register model and the two byte rings, no MMIO, no MRS, host-tested (tests/dbg_host/test_kdvuart.c).
 *
 * Data path. Guest -> host: DR writes fill the TX ring (tx_head moves, guest side); the host side (the debug core's `kd` monitor command, or the host tests)
 * drains it (tx_tail moves, host side). Host -> guest: the host side fills the RX ring (rx_head), DR reads empty it (rx_tail, guest side). Every index is
 * a free-running u32 written by exactly one side; the data is written before the index that publishes it. The guest side runs under one lock (el2_kdvuart.c)
 * because several vCPUs can reach the port; the host side takes none.
 *
 * Nobody listening. The host side counts its polls in poll_seq. The guest side calls the host "attached" while poll_seq moved within KDV_ATTACH_MS of its
 * own clock; while it is not, DR writes are discarded (counted in tx_drop), TXFF is never set and TXFE is always set, so a guest that has debugging on but
 * no debugger connected never blocks on the port. While attached, a full TX ring raises TXFF and the guest waits for the host to drain it (back-pressure,
 * nothing is lost).
 *
 * Interrupts: none. FR/DR are the interface; RIS/MIS read what the data state says, no SPI is raised (KD polls). The baud registers are stored and ignored:
 * the speed of the path is the host link's, not the programmed baud rate.
 */
#ifndef KDVUART_H
#define KDVUART_H

#include <stddef.h>
#include "types.h"

#define KDV_BASE 0x1F002000000ULL /* above DRAM, next to the vGIC (0x1F000000000), vxhci (…1000000), CPPC (…1200000) and WLAN ECAM (…1400000) windows */
#define KDV_SIZE 0x1000ULL

/* DBG2 PortSubtype (ACPI DBG2 table, Microsoft "Debug Port Table 2" spec) */
#define KDV_SUBTYPE_PL011 0x0003U
#define KDV_SUBTYPE_SBSA  0x000EU /* ARM SBSA Generic UART, 8/16/32-bit access */
/* The handoff's OPENBOOT_EXT_SERIAL.Flags values of this port (OpenBootHandoff.h OPENBOOT_SERIAL_VUART_*) */
#define KDV_SERIAL_FLAGS_PL011 3U
#define KDV_SERIAL_FLAGS_SBSA  4U

/* PL011 registers (ARM DDI 0183) */
#define KDV_DR     0x000
#define KDV_RSR    0x004
#define KDV_FR     0x018
#define KDV_ILPR   0x020
#define KDV_IBRD   0x024
#define KDV_FBRD   0x028
#define KDV_LCRH   0x02c
#define KDV_CR     0x030
#define KDV_IFLS   0x034
#define KDV_IMSC   0x038
#define KDV_RIS    0x03c
#define KDV_MIS    0x040
#define KDV_ICR    0x044
#define KDV_DMACR  0x048
#define KDV_PERIPH 0xfe0 /* PeriphID0..3 at 0xfe0..0xfec, PCellID0..3 at 0xff0..0xffc */

#define KDV_FR_CTS  (1u << 0)
#define KDV_FR_DSR  (1u << 1)
#define KDV_FR_DCD  (1u << 2)
#define KDV_FR_BUSY (1u << 3)
#define KDV_FR_RXFE (1u << 4)
#define KDV_FR_TXFF (1u << 5)
#define KDV_FR_RXFF (1u << 6)
#define KDV_FR_TXFE (1u << 7)
#define KDV_INT_RX  (1u << 4)
#define KDV_INT_TX  (1u << 5)

#define KDV_MAGIC   0x5544564bU /* "KVDU" little endian */
#define KDV_VERSION 1
#define KDV_TX_SIZE 8192u /* powers of two */
#define KDV_RX_SIZE 4096u
#define KDV_ATTACH_MS 3000u

/* The shared page. Offsets of the index words are part of the host side's contract (kdv_hdr_* below); the data rings follow the 256-byte header. */
struct kdv_hdr {
    u32 magic, version;
    u64 base;
    u32 size, subtype;
    u32 tx_head, tx_tail; /* guest writes head, host writes tail */
    u32 rx_head, rx_tail; /* host writes head, guest writes tail */
    u32 poll_seq;         /* host side: +1 per poll */
    u32 host_flags;       /* host side: bit 0 = a `kd` client has polled at least once */
    /* guest side only, under the lock */
    u32 seen_seq;
    u32 attached; /* the last verdict, for the status line */
    u64 seen_ms;
    u32 ibrd, fbrd, lcrh, cr, ifls, imsc, dmacr, ilpr;
    /* counters (guest side) */
    u32 reads, writes, unknown, bad_size, tx_bytes, rx_bytes, tx_drop, tx_stall;
    u32 rx_empty_reads, rx_over_host; /* DR reads that found nothing; bytes the host side could not queue */
};
struct kdv_page {
    union {
        struct kdv_hdr h;
        u8 pad[256];
    };
    u8 tx[KDV_TX_SIZE];
    u8 rx[KDV_RX_SIZE];
};
_Static_assert(sizeof(struct kdv_hdr) <= 256, "header fits");
_Static_assert(offsetof(struct kdv_page, tx) == 256, "ring offset");

#define KDV_HDR_BYTES 256u

/* guest side (lock held by the caller). now_ms: any monotonic millisecond clock. */
void kdv_init(struct kdv_page *p, u32 subtype);
u32 kdv_read(struct kdv_page *p, u32 off, u8 size, u64 now_ms);
void kdv_write(struct kdv_page *p, u32 off, u8 size, u32 val, u64 now_ms);
bool kdv_attached(struct kdv_page *p, u64 now_ms);

/* host side: reaches the page through guarded copies (the debug core) or plain memory (tests). 0 from rd/wr = success. */
struct kdv_mem {
    int (*rd)(void *ctx, u64 addr, void *dst, u32 len);
    int (*wr)(void *ctx, u64 addr, const void *src, u32 len);
    void *ctx;
};
struct kdv_poll {
    u32 got;         /* guest bytes taken into out */
    u32 sent;        /* host bytes queued for the guest */
    u32 tx_pending;  /* guest bytes still waiting */
    u32 rx_free;     /* room left in the RX ring */
    u32 poll_seq;    /* after this poll */
};
enum { KDV_POLL_OK = 0, KDV_POLL_FAULT = -1, KDV_POLL_BAD_PAGE = -2 };
/* One poll: moves up to out_max guest bytes into out, queues up to in_n bytes for the guest, bumps poll_seq. */
int kdv_host_poll(const struct kdv_mem *m, u64 page, const u8 *in, u32 in_n, u8 *out, u32 out_max, struct kdv_poll *res);

#endif
