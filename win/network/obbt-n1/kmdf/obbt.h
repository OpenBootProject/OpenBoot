/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obbt KMDF glue: the FDO on PCI\VEN_106B&DEV_1903 (obbt_fdo.c: BAR0, the common buffer, ACIPC start, rings, vendor init, the polling
 * timer) and its one static child PDO (obbt_pdo.c: the BthX IOCTLs for BthMini). The layouts and decisions come from ../core. */
#ifndef OBBT_H
#define OBBT_H

#include <ntddk.h>
#include <wdf.h>
#include <bthxddi.h>

#include "obbt_core.h"
#include "obbtscoif.h"

#define OBBT_TAG 'tbbO'
#define OBBT_PDO_HARDWARE_ID L"OBBT\\N1HCI"
#define OBBT_PDO_COMPATIBLE_ID L"MS_BTHX_BTHMINI"
#define OBBT_DMA_OFFSET_DEFAULT 0x10000000000ull /* EL2's apple,dma-offset (design 3); used when _DSD does not give one */
#define OBBT_EL2_LO 0x40000000ull                /* device addresses EL2 keeps for itself (design 7) */
#define OBBT_EL2_HI 0x80000000ull
#define OBBT_MSI_DOORBELL 0xfffff000ull           /* apcie0 msi-address: the port takes a write there as an MSI, never as DMA */
#define OBBT_IRQ_PERIOD_MS 20u                   /* the timer once interrupts carry the data path: the watchdog for a lost one */
#define OBBT_IRQ_PROVEN 4                        /* interrupts taken before the timer slows down */
#define OBBT_IRQ_MISSED 10u                      /* timer runs in a row that found work no interrupt announced: back to 1 ms */
#define OBBT_MAX_ACL_IN 2592u                    /* acl-rx footer: the largest ACL the module writes */
#define OBBT_RING_MAX 17u
#define OBBT_VERSION "1.1.1" /* v1.1.1: a D3 or a device restart takes the running transport over, the buffer is never freed (obbt_fdo.c). v1.1.0: the HFP SCO data path for obbtaud — ACIPC sco-rx id 9 / sco-tx id 3 (nine in-place elements, 724-byte footers, SCO-SPEC.md), passive 0x2C/0x2D/Disconnection_Complete tracking while every event still goes up, eight-entry CPU FIFOs each direction with copy-out-and-requeue RX, the private OBBT_SCO_INTERFACE (obbtscoif.h) with Start/Stop/WriteSco/ReadSco/GetStats, bounded counters + the first 16 packet headers; v1.0.9: the function's MSI (EL2's GICv2m frame): ISR, DPC runs the rings; the timer drops from 1 ms to 20 ms once interrupts are seen to arrive and goes back when they stop; v1.0.8: timing of the data path (S-lines, Timing values), write requests run the rings at once, an audio link is kept out of sniff mode (value Tune, bt12); v1.0.7: 0xff77 00 after the Command Complete of every HCI_Reset and before every HCI_Create_Connection (1.0.6 sent it right behind the reset command: the module answered it before its reset ran); v1.0.6: 0xff77 00 after every HCI_Reset (the module refuses the standard HCI_Create_Connection otherwise, bt11), log lines for connection and pairing events, the attempt log wraps; v1.0.1: diagnostics (attempt counter, ms timestamps, ACIPC start steps, context info dump); v1.0.2: 50 ms gap between control 1 and 2, performance-counter timestamps around both; v1.0.3: window and context-address registers written before control 1 as well; v1.0.4: logs the context and window registers as found before the first write; v1.0.5: the buffer at a device address with bit 32 clear, the start order of v1 again, BthX capabilities ScoSupportHCIBypass with one channel (BthMini refuses anything else with 0xC0000182) */
#define OBBT_LOG_LINES 320u  /* per attempt: each FDO instance (pci.sys retries a failed start) logs into its own A<attempt>L<line> values */
#define OBBT_LOG_LEN 160u    /* with the "[ms] " prefix */
#define OBBT_LOG_ATTEMPTS 32u /* log slots in the registry: attempt n writes A<n mod 32>L<line> (its first line names the attempt; lines of an older, longer attempt may follow its last) */
#define OBBT_TRACE_MAX 40u /* BthX commands and events logged one per line, then counted only */
#define OBBT_SLOG_LINES 96u /* the S-lines: link mode, audio start / suspend and one line per media stream; the newest 96, values S00 .. S95 by line number mod 96 */
#define OBBT_SLOG_LEN 256u
#define OBBT_AIR_FIFO 32u  /* acl-tx packets handed to the module whose Number_Of_Completed_Packets is still to come */
#define OBBT_FIRST 6u      /* media packets of a stream whose times are kept one by one */
#define OBBT_TUNE_PUMP 1u    /* value Tune bit 0: a write request runs the rings at once (else the next 1 ms tick does) */
#define OBBT_TUNE_NOSNIFF 2u /* bit 1: for an audio link HCI_Write_Link_Policy_Settings goes out without the sniff bit (obbt_cmd_nosniff) and HCI_Sniff_Mode with a 25 ms interval (obbt_cmd_sniff_short) */
#define OBBT_TUNE_REFUSE 4u  /* bit 2 (with bit 1): HCI_Sniff_Mode for an audio link is made invalid instead, the link stays active */
#define OBBT_TUNE_DEFAULT (OBBT_TUNE_PUMP | OBBT_TUNE_NOSNIFF)
#define OBBT_NOTE_MAX 200u /* connection, pairing and failure lines after that (obbt_evt_notable, link control commands, the first ACL packets) */

typedef struct _OBBT_RING {
    const struct obbt_ring_def *def;
    PUCHAR va;
    u16 head, tail;                 /* host head (next element the host queues) and host tail (next element the host takes back) */
    WDFREQUEST req[OBBT_RING_MAX];  /* transmit: the BthX write in each queued element */
    ULONGLONG put[OBBT_RING_MAX];   /* transmit: when the element was queued (performance counter, microseconds) */
    ULONG media[OBBT_RING_MAX];     /* transmit: 1 + the packet's number in the media stream, 0 for any other packet */
    ULONG seen;                     /* receive: 1 + the element at the tail once the audio and timing readers have seen it */
} OBBT_RING;

/* one run of A2DP media packets to the headset (a gap of 150 ms ends it); times in microseconds */
typedef struct _OBBT_STREAM {
    BOOLEAN open;
    ULONG id, n, frames, loud;      /* packets, SBC frames, loud SBC frames */
    ULONG firstLoud, lastLoud;      /* frame numbers in the stream */
    ULONGLONG t0, last;             /* arrival of the first and of the latest packet */
    ULONG gapMax, a2wMax, w2dMax, airMax, airN;
    ULONGLONG airSum;
    struct { ULONG at, air; } first[OBBT_FIRST]; /* arrival since t0; hand-over to Number_Of_Completed_Packets */
} OBBT_STREAM;

typedef struct _OBBT_REQ {
    ULONGLONG arr;                  /* a WRITE_HCI: when BthMini's request reached this driver */
} OBBT_REQ, *POBBT_REQ;

typedef struct _OBBT_FDO {
    WDFDEVICE device;
    WDFDEVICE pdo;
    WDFQUEUE readEvt, readAcl;      /* PDO manual queues: pended READ_HCI by type */
    WDFQUEUE pend[OBBT_NRINGS];     /* PDO manual queues: WRITE_HCI waiting for room, per transmit ring (index = ring) */

    volatile ULONG *bar;
    SIZE_T barLen;

    PVOID mem;                      /* MmAllocateContiguousMemorySpecifyCache: the buffer the module reaches by DMA, at a device address with bit 32 clear */
    PUCHAR va;
    u64 pa, dev;                    /* physical and device address of the buffer */
    u32 size;
    u32 off[OBBT_NRINGS];

    u64 dmaOffset;
    BOOLEAN bdOk;
    UCHAR bd[6];                    /* apple,bd-address bytes, little endian: the order 0xfc06 takes */

    OBBT_RING ring[OBBT_NRINGS];
    u16 mtrHead, mcrTail;
    BOOLEAN attached;               /* the ring indices in this context are the transport's: what D0 exit parks in the buffer's record */
    struct obbt_router router;

    WDFSPINLOCK lock;
    WDFINTERRUPT intr;              /* the function's one MSI; NULL: no interrupt resource, the 1 ms poll does it all */
    KEVENT irqEvt;                  /* set by the DPC: wakes the synchronous waits of the start */
    volatile LONG irqOn;            /* interrupts enabled (D0EntryPostInterruptsEnabled .. D0ExitPreInterruptsDisabled) */
    volatile LONG nIsr, nDpc;
    LONG isrAtTimer;                /* nIsr at the previous timer run */
    ULONG nWaitIrq, nWaitTimeout;   /* start-time waits ended by the interrupt / by their timeout */
    ULONG periodMs;                 /* the timer: 1 ms polled, OBBT_IRQ_PERIOD_MS while interrupts arrive */
    ULONG missed, nMissed, nFallback; /* timer runs in a row that found work with no interrupt since the one before; all of them; returns to 1 ms */
    volatile LONG progress;         /* elements the rings moved (transmit completions, receive elements first seen): what a pump found */
    ULONGLONG lastWatch, lastFlush; /* ms */
    WDFTIMER timer;
    WDFWORKITEM work;
    volatile LONG ready;            /* rings up and vendor init done: the BthX HCI paths are open */
    volatile LONG failed;
    ULONG ticks;

    ULONG nCmd, nEvt, nAclOut, nAclIn, nDrop, nNote;
    UCHAR modeDue;                  /* an HCI_Reset completed or an HCI_Create_Connection is on its way: 0xff77 00 is the next hci-tx element (f->lock) */
    UCHAR modeWait;                 /* 0xff77 commands of this driver whose Command Complete is still to come; it is not passed up (f->lock) */

    /* bt12: timing and audio links (f->lock) */
    volatile LONG tune;             /* OBBT_TUNE_*: the REG_DWORD Tune of the device's hardware key, read again with every log flush */
    volatile LONG pumping;          /* a write request is running the rings (no second one inside its completions) */
    UCHAR audio[OBBT_HANDLE_MAP];   /* handles with an AVDTP channel */
    struct obbt_hist hTick, hA2w, hW2d, hAir; /* tick to tick; request arrival to ring; ring to the module's completion; ring to Number_Of_Completed_Packets */
    ULONGLONG lastTick;
    struct { ULONGLONG put; ULONG sid, media; } air[OBBT_AIR_FIFO];
    ULONG airHead, airTail;
    OBBT_STREAM st;
    ULONG nRewrite;
    CHAR slog[OBBT_SLOG_LINES][OBBT_SLOG_LEN];
    ULONG slogN, slogFlushed;       /* f->logLock */

    /* v1.1.0: the SCO data path for obbtaud (all under f->lock; the FIFOs are CPU-only, no DMA mapping,
     * everything the module reads stays in the common buffer so the bit-32 rule holds) */
    struct obbt_sco_state sco;      /* the live sync handle + negotiated parameters, from events 0x2C/0x2D */
    struct obbt_sco_fifo scoRx, scoTx;
    BOOLEAN scoStarted;             /* an obbtaud stream holds Start: the queues are armed */
    BOOLEAN scoIfActive;            /* the FDO's SCO interface is enabled (poisoned on D0 exit / failure) */
    OBBT_SCO_STATS scoStats;        /* bounded counters, flushed to the registry with the other counters */
    struct { ULONG len; UCHAR hdr[3]; } scoFirst[16]; /* the first 16 packet headers + lengths per direction (RX then TX), never audio */
    ULONG scoFirstN;

    WDFQUEUE scoQueue;              /* the FDO's parallel, non-power-managed queue: the interface query only */

    WDFSPINLOCK logLock;
    CHAR log[OBBT_LOG_LINES][OBBT_LOG_LEN];
    ULONG logN, logFlushed;
    ULONG attempt;                  /* the REG_DWORD Attempt of the device's hardware key before this instance, counted up at DeviceAdd: 0 on the first */
} OBBT_FDO, *POBBT_FDO;

typedef struct _OBBT_PDO {
    POBBT_FDO fdo;
} OBBT_PDO, *POBBT_PDO;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(OBBT_FDO, ObbtGetFdo)
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(OBBT_PDO, ObbtGetPdo)
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(OBBT_REQ, ObbtGetReq)

/* obbt_pdo.c */
NTSTATUS ObbtCreatePdo(WDFDEVICE fdoDevice);

/* obbt_fdo.c, for the PDO: run the rings now (<= DISPATCH_LEVEL); the router decides the transmit ring of a write */
VOID ObbtPump(POBBT_FDO fdo);
enum obbt_ring_ix ObbtRouteWrite(POBBT_FDO fdo, UCHAR type, const UCHAR *data, ULONG len);
VOID ObbtLog(POBBT_FDO fdo, const char *fmt, ...);
ULONGLONG ObbtNowUs(VOID);

/* obbt_scoif.c, v1.1.0: the SCO pump branches and the obbtaud-facing direct interface (obbtscoif.h).
 * *Locked: f->lock held. */
VOID ObbtRxRequeue(POBBT_FDO f, OBBT_RING *r);          /* the pump's take/requeue of a receive element */
BOOLEAN ObbtTailOk(POBBT_FDO f, OBBT_RING *r, u16 *t);  /* the module's tail index, range-checked */
VOID ObbtScoQueryDispatch(WDFQUEUE queue, WDFREQUEST request, size_t outLen, size_t inLen, ULONG code); /* the FDO queue's device control (obbt_scoif.c) */
VOID ObbtScoRxLocked(POBBT_FDO f);                     /* pump, sco-rx: validate, copy out, requeue at once */
VOID ObbtScoTxPumpLocked(POBBT_FDO f, struct _OBBT_RING *r); /* pump, sco-tx: the software FIFO -> free elements */
VOID ObbtScoEvent(POBBT_FDO f, const u8 *evt, u32 len);      /* f->lock held: passive 0x2C/0x2D / disconnect tracking, every event still goes up */
VOID ObbtScoInit(POBBT_FDO f);                               /* per start: reset the state, the FIFOs and the counters */
VOID ObbtScoPoisonLocked(POBBT_FDO f);                       /* D0 exit / failure: disarm, drop queued audio, poison the interface */

#endif
