/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The private direct-call interface obbt (v1.1.0) exposes to obbtaud for the SCO data path
 * (DESIGN.md of 2026-11-17-bt-mic, section 3). Shared verbatim by both drivers.
 * obbtaud opens GUID_DEVINTERFACE_OBBT_SCO on obbt's FDO and sends IOCTL_OBBT_SCO_QUERY_INTERFACE
 * from kernel mode only; the returned OBBT_SCO_INTERFACE follows the standard INTERFACE pattern
 * (Size, Version, Context, InterfaceReference, InterfaceDereference). All callbacks validate the
 * Size/Version of their structures and return STATUS_DEVICE_NOT_CONNECTED once the interface is
 * gone (D0 exit, failure, removal). ReadSco/WriteSco/Stop/GetStats never allocate, touch pageable
 * memory or wait; Start runs at PASSIVE_LEVEL and never sleeps or polls. */
#ifndef OBBT_SCOIF_H
#define OBBT_SCOIF_H

#include <ntddk.h>

DEFINE_GUID(GUID_DEVINTERFACE_OBBT_SCO, 0xd952c58d, 0x5d9a, 0x4f27, 0x84, 0x18, 0xf2, 0xbd, 0xec, 0x88, 0x6f, 0xd8);

#define OBBT_SCO_IF_VERSION 1
/* a private function code: never overlaps the system codes obbt's PDO answers */
#define IOCTL_OBBT_SCO_QUERY_INTERFACE CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS)

/* what obbt knows about the live sync link, filled by Start (and echoed in GetStats): the audio
 * driver builds its 3-byte HCI SCO header from HciHandle and never guesses it. MaxPacket is the
 * largest HCI SCO packet obbt moves (the 724-byte ring footer). */
typedef struct _OBBT_SCO_STREAM_INFO {
    ULONG Size;           /* sizeof(OBBT_SCO_STREAM_INFO) */
    ULONG Version;        /* OBBT_SCO_IF_VERSION */
    ULONG HciHandle;      /* the 12-bit connection handle from event 0x2C/0x2D */
    ULONG TxPacketLength; /* negotiated, from the sync connection events */
    ULONG RxPacketLength;
    ULONG AirMode;     /* the tracked 0x2C value, HCI coding: 0 u-law, 1 A-law, 2 CVSD, 3 transparent (a 0x2D changes it never) */
    ULONG CodecId;     /* 1 = 8-kHz mono PCM16 (NB/CVSD), 2 = 16-kHz mono PCM16 (WB/mSBC) */
    ULONG PcmSampleRate; /* CodecId 1 -> 8000, 2 -> 16000 */
    ULONG MaxPacket;
} OBBT_SCO_STREAM_INFO, *POBBT_SCO_STREAM_INFO;

/* bounded counters (never audio): what moved, what was dropped and why */
typedef struct _OBBT_SCO_STATS {
    ULONG Size;    /* sizeof(OBBT_SCO_STATS) */
    ULONG Version; /* OBBT_SCO_IF_VERSION */
    ULONG HciHandle;
    ULONG HandleValid; /* a live 0x2C/0x2D handle exists */
    ULONG Started;     /* an obbtaud stream holds Start */
    ULONG RxPackets, TxPackets;
    ULONG RxBadLength; /* malformed SCO packets from the module */
    ULONG RxBadHandle; /* packets for no/other handle */
    ULONG RxOverrun;   /* the RX FIFO dropped its oldest (a stalled consumer) */
    ULONG TxOverrun;   /* WriteSco refused: the TX FIFO is full */
    ULONG RxEmpty;     /* ReadSco found nothing (audio-side starvation) */
    ULONG RxAcipc, TxAcipc; /* ACIPC element completions per direction */
    ULONG StartCalls, StartNotReady, StartBadCodec, StopCalls;
} OBBT_SCO_STATS, *POBBT_SCO_STATS;

typedef struct _OBBT_SCO_INTERFACE {
    USHORT Size;
    USHORT Version;
    PVOID Context; /* POBBT_FDO, opaque to the caller */
    PINTERFACE_REFERENCE InterfaceReference;   /* the query takes one reference; dereference only after Stop and target closure */
    PINTERFACE_DEREFERENCE InterfaceDereference;
    /* PASSIVE_LEVEL, nonblocking: fails STATUS_DEVICE_NOT_READY when no successful 0x2C/0x2D has
     * supplied a live handle yet (no waiting for it); else arms the queues and returns the stream info. */
    NTSTATUS (*Start)(PVOID Context, ULONG CodecId, OBBT_SCO_STREAM_INFO *Info);
    /* up to DISPATCH_LEVEL: disarms the queues and drops queued audio; the HCI link itself is left
     * alone (BthHfEnum/bthport own it). */
    NTSTATUS (*Stop)(PVOID Context);
    /* up to DISPATCH_LEVEL: one complete HCI SCO packet (3-byte header + payload), validated against
     * the live handle; STATUS_DEVICE_BUSY when the TX FIFO is full; *PacketLength = the length taken. */
    NTSTATUS (*WriteSco)(PVOID Context, const UCHAR *Packet, ULONG BufferLength, ULONG *PacketLength);
    /* up to DISPATCH_LEVEL: the next RX packet; STATUS_NO_MORE_ENTRIES when the FIFO is empty. */
    NTSTATUS (*ReadSco)(PVOID Context, UCHAR *Buffer, ULONG BufferLength, ULONG *PacketLength);
    /* up to DISPATCH_LEVEL: the counters and the link state. */
    NTSTATUS (*GetStats)(PVOID Context, OBBT_SCO_STATS *Stats);
} OBBT_SCO_INTERFACE, *POBBT_SCO_INTERFACE;

#endif
