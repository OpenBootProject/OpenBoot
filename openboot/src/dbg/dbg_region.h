/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * DBG region: the 4 MiB the debug core owns (spec 5.2, DC-6). All of its state lives here.
 * Offsets are 16 KiB aligned (DART page).
 */

#ifndef DBG_REGION_H
#define DBG_REGION_H

#include "ob_layout.h"
#include "types.h"

/* Derived at the start of the boot (ob_layout_resolve, devlayout.h rule A: end of the load island - 0x1000000); on the M5 Pro 0x10023000000, the
 * literal this macro held before (tests/dbg_host/j716s_layout.h M5_DBG_REGION_BASE, compared by test_devlayout). Not a constant expression. */
#define DBG_REGION_BASE   ((unsigned long long)ob_layout.dbg_base)
#define DBG_REGION_SIZE   0x400000ULL
#define DBG_CFG_OFF       0x000000  /* 16 KiB config page */
#define DBG_MBOX_OFF      0x004000  /* 16 KiB mailbox */
#define DBG_CRASH_OFF     0x008000  /* 16 KiB crash record, counters, SYN log */
#define DBG_TRACE_HDR_OFF 0x008200  /* in the crash page: the trace ring's struct dbg_ring */
#define DBG_VARS_OFF      0x008240  /* in the crash page: the runtime's other variables */
#define DBG_DMA_OFF       0x00C000  /* 0x58000 DMA window (only this is DART-mapped) */
#define DBG_DMA_SIZE      0x58000
#define DBG_DART_OFF      0x064000  /* 32 KiB DART L1+L2 */
#define DBG_REASM_OFF     0x06C000  /* 64 KiB mux reassembly */
#define DBG_TCP_OFF       0x07C000  /* 8 x (64 KiB rx + 128 KiB tx) */
#define DBG_RSMDART_BUF_OFF 0x0F0000  /* RSM_DART_TEST: the 64 KiB buffer the device's DMA is mapped onto (`rsmdart buf` prints its physical address); free span between DBG_LINK_END (0xDC000) and DBG_RSP2_OFF */
#define DBG_RSMDART_BUF_SIZE 0x10000
#define DBG_RSMDART_OFF   0x100000  /* NATIVE_KIS and RSM_DART_TEST: dart-rsm's page tables (dbg_rsmdart.h): L0, L1 and up to three L2 pages, 80 KiB, enough for 64 MiB of 16 KiB pages (4096 PTEs, the sideload window) at any 16 KiB IOVA */
#define DBG_RSMDART_TBL_SIZE 0x14000
#define DBG_RSP2_OFF      0x1CC000  /* MON_DOCKCHANNEL: the second RSP stub (dockchannel FIFO), same sizes as the first; the span below DBG_RSP_OFF is free (DBG_LINK_END ends at 0xDC000) */
#define DBG_RSP2_TX_OFF   (DBG_RSP2_OFF + DBG_RSP_RX_SIZE)
#define DBG_RSP_OFF       0x1FC000  /* rx 64 KiB + reply 128 KiB */
#define DBG_RSP_RX_SIZE   0x10000
#define DBG_RSP_TX_OFF    (DBG_RSP_OFF + DBG_RSP_RX_SIZE)
#define DBG_RSP_TX_SIZE   0x20000   /* the largest packet, 0x10005, and the monitor's text past it */
#define DBG_TRACE_OFF     0x22C000  /* 64 KiB trace ring data */
#define DBG_TRACE_SIZE    0x10000
#define DBG_STACK_OFF     0x23C000  /* 64 KiB stack */
#define DBG_STACK_SIZE    0x10000
#define DBG_FBSHOT_OFF    0x250000  /* the fbshot picture (dbg_fbshot.h), the only part of the region `m` packets read */
#define DBG_FBSHOT_SIZE   0x100000
#define DBG_MTP_OFF       0x350000  /* the MTP coprocessor's DART pool (ui_mtp_probe.c): the IOP's log buffers must outlive a sideload, so dbg_prepare's clear stops below it */
#define DBG_MTP_SIZE      0x40000   /* 16 DART pages */
#define DBG_MTP_DART_OFF  0x390000  /* the MTP coprocessor's dart-mtp page tables (dart.c table arena): a running IOP walks them, so they must not move or be overwritten */
#define DBG_MTP_DART_SIZE 0x10000   /* four 16 KiB tables: the L1 and the L2 of the firmware and pool IOVAs */
#define DBG_MTP_STATE_OFF 0x3A0000  /* the MTP driver's state block, written by the image that leaves the session running (ui_mtp_probe.c) */
#define DBG_MTP_STATE_SIZE 0x10000
#define DBG_SLOTFWD_OFF   0x3B0000  /* the measured install slot a sideloading image leaves for the next one (obslot_boot.h, 256 KiB, zero tail included); kept across the clear of the region (above DBG_MTP_OFF) */
#define DBG_SLOTFWD_SIZE  0x40000
#define DBG_PARK_OFF      0x3FC000  /* the last 16 KiB page: one park slot per core (dbg_park.h), kept across the clear of the region by dbg_prepare */
#define DBG_PARK_SLOT     0x100
#define DBG_IOVA_BASE_DEFAULT 0xbabe0000ULL /* CDC driver's XFER_BUFFER_IOVA (7a8613b:usb_dwc3.c:59); K11 */
#define DBG_PORT_DEFAULT  0                 /* usb-drd0; K1 resolved */

/* The freed mux/TCP span, which nothing wired uses; one IN slot (DWC3_IN_MAX_LEN) per buffer */
#define DBG_LINK_OFF       DBG_TCP_OFF
#define DBG_LINK_IMG_OFF   (DBG_LINK_OFF + 0x0000)  /* the static-ID image, <= 8 pages */
#define DBG_LINK_TX_OFF    (DBG_LINK_OFF + 0x9000)  /* the reply being built */
#define DBG_LINK_DEFER_OFF (DBG_LINK_OFF + 0x12000) /* the reply held on DWC3_EBUSY */
#define DBG_LINK_BUF_SIZE  0x9000
/* Per-channel byte rings, 64 KiB each (K46 leaves the FIFO sizes to the device): channel c's
 * host->device ring, then its device->host ring */
#define DBG_CHAN_RING_OFF      (DBG_LINK_OFF + 0x20000)
#define DBG_CHAN_RING_SIZE     0x10000
#define DBG_CHAN_RX_OFF(c) (DBG_CHAN_RING_OFF + (c) * 2 * DBG_CHAN_RING_SIZE)
#define DBG_CHAN_TX_OFF(c) (DBG_CHAN_RX_OFF(c) + DBG_CHAN_RING_SIZE)
#define DBG_LINK_END           DBG_CHAN_RX_OFF(DBG_MAX_CHAN)

/* Service binding table entry (spec 5.6); the table is data, 16 entries. */
struct dbg_binding {
    u16 dport;
    u8 service;
    u8 flags;
};

/* KIS identification description (PCA-1, PCB-1): dbg_link_ident.c turns it into the image */
#define DBG_MAX_CHAN    2 /* portal entries (O3) */
#define DBG_LINK_CFG_ENTRIES 5 /* component-table entry slots, ideFmt0 slots 0..4 */

struct dbg_chan_desc {
    u16 channel_id; /* U2: kept, not placed */
    u8 endpoint_type; /* the portal id the host looks up (M1.2a) */
};

struct dbg_link_comp_desc { /* one columnar component entry [KIS K43] */
    u8 location;           /* nonzero (K44); locationMap overrides the channel pick */
    u8 pid_tag;            /* 0 config (0x1c80ad), 1 data (0x1c81ad), 2 agent0 (0x1c83ad) */
    u32 rom_entry;         /* (base >> 12) << 2 for targetID 0x0B000091 [KIS K44] */
};

struct dbg_link_ident_desc {
    u8 gateway_version, ide_format_version, total_groups, total_pages;
    u32 target_id, window; /* window = staticTable + 0x2c descriptor [KIS K43] */
    u8 nchan, nendpoint, ncomp, group2_pages; /* endpoints in the group-1 page, comps in group 2 */
    u8 extra_portal; /* 0, or the portal id of one more group-1 entry after the nendpoint channel ones: no channel stands
                      * behind it, dbg_sideload.c serves it (0x10, the TADFU download target) */
    struct dbg_chan_desc chan[DBG_MAX_CHAN];
    struct dbg_link_comp_desc comp[DBG_LINK_CFG_ENTRIES];
};

/* The hardware-proven config (hw-2026-11-06): targetID 0x0B000091, gateway 1 / ideFormat 0 (no
 * watchdog), groups of 1 / 1 / 6 pages, endpoints PAM 0x11 and PPM 0x13 (and, on exp/kis-tadfu, 0x10), five component entries
 * (ch0 config, data, agent0; ch1 config, data), window 0x00001e00 [KIS K43, K44]. */
#define DBG_LINK_IDENT_DEFAULT                                                                         \
    {                                                                                                 \
        .gateway_version = 1, .ide_format_version = 0, .total_groups = 3, .total_pages = 8,           \
        .target_id = 0x0B000091, .window = 0x00001e00, .nchan = 2, .nendpoint = 2, .ncomp = 5,        \
        .group2_pages = 6, .extra_portal = 0x10,                                                      \
        .chan = {{.channel_id = 0, .endpoint_type = 0x11}, {.channel_id = 1, .endpoint_type = 0x13}}, \
        .comp = {{1, 0, 0x140000}, {1, 1, 0x140004}, {1, 2, 0x140008}, {1, 0, 0x140040},             \
                 {1, 1, 0x140044}},                                                                   \
    }

/* Defaults are in dbg_cfgpage_default (dbg_util.c). */
struct dbg_tunables {
    u32 out_trbs, out_trb_size, in_queue, cmd_wait_ms, ep0_stuck_ms;
    u32 tcp_sessions, tcp_rx, tcp_tx, seg_payload, rto_ms, rto_max_ms, noprogress_ms;
    u32 auto_ms, syn_log, replay, mbox_timeout_ms, wd_period_ms, main_stall_ms, wdt_check_ms;
    u32 seq_resync, rsp_packet, o_pkt_max;
};

struct dbg_cfgpage {
    u32 magic, version;
    struct dbg_tunables tun;
    struct dbg_binding bind[16];
    u8 version_reply[20];
    u8 legacy_hdr_wire[4];
    u32 debug_port;
    u64 iova_base;
    struct dbg_link_ident_desc link;
};

extern const struct dbg_cfgpage dbg_cfgpage_default;

static inline bool dbg_ranges_overlap(u64 a, u64 alen, u64 b, u64 blen)
{
    return a < b + blen && b < a + alen;
}

#endif
