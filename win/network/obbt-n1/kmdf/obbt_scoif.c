/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obbt v1.1.0: the SCO half of the HFP data path (obbt_scoif.c) (SCO-SPEC.md, DESIGN.md of 2026-11-17-bt-mic).
 * The pump branches: sco-rx is validated, copied into the software FIFO and requeued at once (it never
 * waits for a consumer — the opposite of the ACL/event rings); sco-tx moves queued obbtaud packets into
 * free elements and doorbells. Event 0x2C/0x2D and the sync handle's Disconnection_Complete are watched
 * passively while every event still goes up to bthport; obbt never originates a SCO setup command.
 * The direct interface (obbtscoif.h) is handed out by IOCTL_OBBT_SCO_QUERY_INTERFACE to kernel callers
 * only; its callbacks run at PASSIVE (Start) or up to DISPATCH_LEVEL and never wait. */
/* the GUID of the private interface is instantiated here (initguid.h first: exactly one translation unit) */
#include <initguid.h>
#include "obbt.h"

#include <ntstrsafe.h>

static u32 ObbtScoClamp32(size_t n)
{
    return n > 0xFFFFFFFFu ? 0xFFFFFFFFu : (u32)n;
}

/* ---- the pump branches (f->lock held) ------------------------------------------------------------------ */

/* the first packets in each direction: header + length into RAM (flushed to the registry), never audio */
static VOID ObbtScoNoteFirst(POBBT_FDO f, const u8 *pkt, u32 len)
{
    if (f->scoFirstN >= 16)
        return;
    f->scoFirst[f->scoFirstN].len = len;
    f->scoFirst[f->scoFirstN].hdr[0] = pkt[0];
    f->scoFirst[f->scoFirstN].hdr[1] = pkt[1];
    f->scoFirst[f->scoFirstN].hdr[2] = pkt[2];
    f->scoFirstN++;
}

/* sco-rx: the module filled an element; take the packet, requeue the element immediately. No WDF request
 * is involved in either direction; a full FIFO drops the oldest packet and counts the overrun. */
VOID ObbtScoRxLocked(POBBT_FDO f)
{
    OBBT_RING *r = &f->ring[OBBT_SCO_RX];
    u16 t;

    if (!ObbtTailOk(f, r, &t))
        return;
    KeMemoryBarrier();
    while (r->tail != t) {
        const u8 *data = NULL;
        u32 len = 0;
        u8 st;
        int push;

        KeMemoryBarrier();
        if (obbt_elem_payload(r->va + r->tail * obbt_esz(r->def), r->def->footer, &data, &len, &st) != 0 ||
            !obbt_sco_ok(data, len, r->def->footer)) {
            f->scoStats.RxBadLength++;
            if (f->scoStats.RxBadLength <= 4) /* the first few, to see the shape; audio payload is never logged */
                ObbtLog(f, "sco-rx element %u bad: status %02x len %u", r->tail, st, len);
            ObbtRxRequeue(f, r);
            f->scoStats.RxAcipc++;
            f->progress++;
            continue;
        }
        if (!f->sco.active || obbt_sco_handle(data) != f->sco.handle) {
            f->scoStats.RxBadHandle++;
            ObbtRxRequeue(f, r);
            f->scoStats.RxAcipc++;
            f->progress++;
            continue;
        }
        f->scoStats.RxPackets++;
        if (f->scoStats.RxPackets <= 4)
            ObbtLog(f, "sco-rx packet %lu: handle 0x%03x len %u", f->scoStats.RxPackets, obbt_sco_handle(data), len);
        ObbtScoNoteFirst(f, data, len);
        push = obbt_sco_push(&f->scoRx, data, len);
        if (push != 0) /* 1: the FIFO was full, the oldest packet was dropped */
            f->scoStats.RxOverrun++;
        ObbtRxRequeue(f, r);
        f->scoStats.RxAcipc++;
        f->progress++;
    }
}

/* sco-tx: move queued obbtaud packets into free elements; doorbell once per pass (the caller) */
VOID ObbtScoTxPumpLocked(POBBT_FDO f, OBBT_RING *r)
{
    while (obbt_room(r->head, r->tail, r->def->n) && obbt_sco_fifo_used(&f->scoTx)) {
        const u8 *pkt = NULL;
        u32 len = 0;

        if (obbt_sco_peek(&f->scoTx, &pkt, &len) != 0)
            break; /* cannot happen: used != 0 */
        if (!obbt_pkt_elem(r->va + r->head * obbt_esz(r->def), r->def->footer, r->head, pkt, len))
            break; /* cannot happen: the FIFO holds at most a footer-sized packet */
        ObbtScoNoteFirst(f, pkt, len);
        obbt_sco_drop(&f->scoTx);
        r->head = obbt_next(r->head, r->def->n);
    }
}

/* ---- the passive event tracking (f->lock held, called from ObbtEvtSeen before the event goes up) -------- */

VOID ObbtScoEvent(POBBT_FDO f, const u8 *evt, u32 len)
{
    int chg = 0, kind;

    kind = obbt_sco_track(&f->sco, evt, len, &chg);
    if (kind == 1) {
        struct obbt_sco_conn c;

        if (obbt_sco_conn_evt(evt, len, &c)) { /* the status line, never the bd addr */
            if (c.code == 0x2c)
                ObbtLog(f, "sco: Sync Conn Complete status 0x%02x handle 0x%03x link type %u rx len %u tx len %u air mode %u", c.status,
                        c.handle, c.linkType, c.rxLen, c.txLen, c.airMode);
            else /* 0x2D has no air-mode field: the logged value is the tracked 0x2C one */
                ObbtLog(f, "sco: Sync Conn Changed status 0x%02x handle 0x%03x rx len %u tx len %u air mode %u (tracked)", c.status,
                        c.handle, c.rxLen, c.txLen, f->sco.airMode);
        }
    } else if (kind == 2) { /* the live sync handle is gone: disarm, drop queued audio */
        ObbtLog(f, "sco: handle 0x%03x disconnected (status 0x%02x reason 0x%02x): queues stopped, audio dropped", evt[3] | evt[4] << 8,
                evt[2], len > 5 ? evt[5] : 0);
        f->scoStarted = FALSE;
        obbt_sco_fifo_reset(&f->scoRx);
        obbt_sco_fifo_reset(&f->scoTx);
    }
}

/* ---- lifetime -------------------------------------------------------------------------------------------- */

VOID ObbtScoInit(POBBT_FDO f)
{
    obbt_sco_reset(&f->sco);
    obbt_sco_fifo_reset(&f->scoRx);
    obbt_sco_fifo_reset(&f->scoTx);
    f->scoStarted = FALSE;
    f->scoFirstN = 0;
    memset(&f->scoStats, 0, sizeof f->scoStats);
    /* scoIfActive is set once the rings are open and the interface is enabled (ObbtStart) */
}

/* disarm on D0 exit / failure: the queues stop, queued audio is dropped, the interface goes dead.
 * The references obbtaud holds keep it from touching freed memory; its callbacks answer
 * STATUS_DEVICE_NOT_CONNECTED. */
VOID ObbtScoPoisonLocked(POBBT_FDO f)
{
    f->scoIfActive = FALSE;
    f->scoStarted = FALSE;
    obbt_sco_fifo_reset(&f->scoRx);
    obbt_sco_fifo_reset(&f->scoTx);
}

/* ---- the direct interface callbacks ---------------------------------------------------------------------- */

static NTSTATUS ObbtScoStartCb(PVOID ctx, ULONG codecId, OBBT_SCO_STREAM_INFO *info)
{
    POBBT_FDO f = (POBBT_FDO)ctx;

    if (!info || info->Size != sizeof *info || info->Version != OBBT_SCO_IF_VERSION)
        return STATUS_INVALID_PARAMETER;
    if (codecId != 1 && codecId != 2)
        return STATUS_INVALID_PARAMETER;
    WdfSpinLockAcquire(f->lock);
    f->scoStats.StartCalls++;
    if (!f->scoIfActive) {
        WdfSpinLockRelease(f->lock);
        return STATUS_DEVICE_NOT_CONNECTED;
    }
    if (!f->sco.active) { /* no successful 0x2C/0x2D yet: fail, never wait or poll for it */
        f->scoStats.StartNotReady++;
        WdfSpinLockRelease(f->lock);
        return STATUS_DEVICE_NOT_READY;
    }
    if (!obbt_sco_codec_ok(codecId, f->sco.airMode)) { /* codec 1 needs CVSD (air mode 2), codec 2 needs transparent (3) */
        ULONG handle = f->sco.handle;
        u8 air = f->sco.airMode;

        f->scoStats.StartBadCodec++;
        WdfSpinLockRelease(f->lock);
        ObbtLog(f, "sco: start: codec %lu refused: air mode %u (handle 0x%03x) does not carry it", codecId, air, handle);
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (f->scoStarted) {
        WdfSpinLockRelease(f->lock);
        return STATUS_DEVICE_BUSY;
    }
    f->scoStarted = TRUE;
    obbt_sco_fifo_reset(&f->scoRx);
    obbt_sco_fifo_reset(&f->scoTx);
    info->HciHandle = f->sco.handle;
    info->TxPacketLength = f->sco.txLen;
    info->RxPacketLength = f->sco.rxLen;
    info->AirMode = f->sco.airMode;
    info->CodecId = codecId;
    info->PcmSampleRate = codecId == 2 ? 16000 : 8000;
    info->MaxPacket = OBBT_SCO_PKT_MAX;
    WdfSpinLockRelease(f->lock);
    ObbtLog(f, "sco: start: handle 0x%03x codec %lu (%lu Hz) rx len %u tx len %u air mode %u", f->sco.handle, codecId,
            codecId == 2 ? 16000ul : 8000ul, f->sco.rxLen, f->sco.txLen, f->sco.airMode);
    return STATUS_SUCCESS;
}

static NTSTATUS ObbtScoStopCb(PVOID ctx)
{
    POBBT_FDO f = (POBBT_FDO)ctx;
    BOOLEAN active;

    WdfSpinLockAcquire(f->lock);
    f->scoStats.StopCalls++;
    f->scoStarted = FALSE;
    obbt_sco_fifo_reset(&f->scoRx);
    obbt_sco_fifo_reset(&f->scoTx);
    active = f->scoIfActive;
    WdfSpinLockRelease(f->lock);
    return active ? STATUS_SUCCESS : STATUS_DEVICE_NOT_CONNECTED;
}

static NTSTATUS ObbtScoWriteScoCb(PVOID ctx, const UCHAR *packet, ULONG bufferLength, ULONG *packetLength)
{
    POBBT_FDO f = (POBBT_FDO)ctx;
    NTSTATUS st = STATUS_SUCCESS;
    int push;

    if (!packet || !packetLength || !obbt_sco_ok(packet, bufferLength, OBBT_SCO_PKT_MAX))
        return STATUS_INVALID_PARAMETER;
    WdfSpinLockAcquire(f->lock);
    if (!f->scoIfActive || !f->scoStarted || !f->sco.active || obbt_sco_handle(packet) != f->sco.handle) {
        WdfSpinLockRelease(f->lock);
        return STATUS_DEVICE_NOT_CONNECTED;
    }
    push = obbt_sco_put(&f->scoTx, packet, bufferLength); /* full: refuse, nothing dropped (DESIGN 4) */
    if (push != 0) {
        f->scoStats.TxOverrun++;
        st = STATUS_DEVICE_BUSY;
    } else {
        f->scoStats.TxPackets++;
        *packetLength = bufferLength;
    }
    WdfSpinLockRelease(f->lock);
    if (NT_SUCCESS(st) && (f->tune & OBBT_TUNE_PUMP) && InterlockedCompareExchange(&f->pumping, 1, 0) == 0) {
        ObbtPump(f); /* into the ring now, not at the next tick */
        InterlockedExchange(&f->pumping, 0);
    }
    return st;
}

static NTSTATUS ObbtScoReadScoCb(PVOID ctx, UCHAR *buffer, ULONG bufferLength, ULONG *packetLength)
{
    POBBT_FDO f = (POBBT_FDO)ctx;
    NTSTATUS st;
    u32 len = 0;

    if (!packetLength)
        return STATUS_INVALID_PARAMETER;
    WdfSpinLockAcquire(f->lock);
    if (!f->scoIfActive || !f->scoStarted) {
        WdfSpinLockRelease(f->lock);
        return STATUS_DEVICE_NOT_CONNECTED;
    }
    st = obbt_sco_pop(&f->scoRx, buffer, bufferLength, &len) == 0 ? STATUS_SUCCESS : STATUS_NO_MORE_ENTRIES;
    if (NT_SUCCESS(st))
        *packetLength = len;
    else if (st == STATUS_NO_MORE_ENTRIES)
        f->scoStats.RxEmpty++; /* the audio side inserts comfort silence */
    WdfSpinLockRelease(f->lock);
    return st;
}

static NTSTATUS ObbtScoGetStatsCb(PVOID ctx, OBBT_SCO_STATS *stats)
{
    POBBT_FDO f = (POBBT_FDO)ctx;

    if (!stats || stats->Size != sizeof *stats || stats->Version != OBBT_SCO_IF_VERSION)
        return STATUS_INVALID_PARAMETER;
    WdfSpinLockAcquire(f->lock);
    if (!f->scoIfActive) {
        WdfSpinLockRelease(f->lock);
        return STATUS_DEVICE_NOT_CONNECTED;
    }
    *stats = f->scoStats;
    stats->HciHandle = f->sco.handle;
    stats->HandleValid = f->sco.active;
    stats->Started = f->scoStarted;
    WdfSpinLockRelease(f->lock);
    return STATUS_SUCCESS;
}

/* the reference the query takes: it keeps the FDO object (and so the queues and the common buffer)
 * alive until obbtaud has stopped and closed its target; WDF defers the cleanup callback until then. */
static VOID ObbtScoRef(PVOID ctx)
{
    WdfObjectReferenceWithTag(((POBBT_FDO)ctx)->device, (PVOID)(ULONG_PTR)OBBT_TAG);
}

static VOID ObbtScoDeref(PVOID ctx)
{
    WdfObjectDereferenceWithTag(((POBBT_FDO)ctx)->device, (PVOID)(ULONG_PTR)OBBT_TAG);
}

/* ---- the query -------------------------------------------------------------------------------------------- */

/* the FDO queue's device control: only the interface query exists; it is answered inline, never pended,
 * so no request ever waits on the rings and nothing is completed under f->lock. */
static VOID ObbtScoIoctl(WDFQUEUE queue, WDFREQUEST request, size_t outLen, size_t inLen, ULONG code)
{
    POBBT_FDO f = ObbtGetFdo(WdfIoQueueGetDevice(queue));
    NTSTATUS st = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR info = 0;

    if (code == IOCTL_OBBT_SCO_QUERY_INTERFACE) {
        PVOID out = NULL;
        size_t n = 0;
        POBBT_SCO_INTERFACE ifc;

        if (WdfRequestGetRequestorMode(request) != KernelMode) { /* user mode never gets kernel pointers */
            ObbtLog(f, "sco interface query refused: not kernel mode");
            st = STATUS_INVALID_DEVICE_REQUEST;
        } else if (!obbt_sco_query_ok(1, ObbtScoClamp32(inLen), ObbtScoClamp32(outLen), sizeof(OBBT_SCO_INTERFACE)) ||
                   !NT_SUCCESS(WdfRequestRetrieveOutputBuffer(request, sizeof(OBBT_SCO_INTERFACE), &out, &n))) {
            st = STATUS_INVALID_PARAMETER;
        } else {
            ifc = (POBBT_SCO_INTERFACE)out;
            RtlZeroMemory(ifc, sizeof *ifc);
            ifc->Size = sizeof *ifc;
            ifc->Version = OBBT_SCO_IF_VERSION;
            ifc->Context = f;
            ifc->InterfaceReference = ObbtScoRef;
            ifc->InterfaceDereference = ObbtScoDeref;
            ifc->Start = ObbtScoStartCb;
            ifc->Stop = ObbtScoStopCb;
            ifc->WriteSco = ObbtScoWriteScoCb;
            ifc->ReadSco = ObbtScoReadScoCb;
            ifc->GetStats = ObbtScoGetStatsCb;
            ObbtScoRef(f); /* one reference: obbtaud dereferences only after Stop and target closure */
            info = sizeof *ifc;
            st = STATUS_SUCCESS;
            ObbtLog(f, "sco interface handed out (kernel, exact struct)");
        }
    }
    WdfRequestCompleteWithInformation(request, st, info);
}

VOID ObbtScoQueryDispatch(WDFQUEUE queue, WDFREQUEST request, size_t outLen, size_t inLen, ULONG code)
{
    ObbtScoIoctl(queue, request, outLen, inLen, code);
}
