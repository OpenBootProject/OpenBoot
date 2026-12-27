/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obwlan stage 3: the WiFiCx client driver (KMDF + NetAdapterCx + WiFiCx; C-style C++ because the WiFiCx headers are C++) for the Wi-Fi function of the Apple N1,
 * PCI\VEN_106B&DEV_1902, as EL2 hands it over with WLAN_FN1=1 (device 00:01.0 of the WLAN segment, exec_stage 2, ipc_status 0, its real MSI enabled).
 * Stage 2: Windows gets a WLAN adapter and its scans return the networks the chip hears. Stage 3: the country is set
 * (active scans), open and WPA2-PSK networks are joined, and the adapter carries traffic.
 *   Connection       WDI_TASK_CONNECT -> AciConnect; the firmware authenticates, associates and runs the real 4-way handshake (or SAE) itself (it has no
 *                    host-keyed mode, spec 6.4), so it needs the PMK or the passphrase, which WiFiCx gives no driver. They come from the IHV extension
 *                    obwlanihv.dll (core/obwlan_ihv.h; WDI_IHV_REQUEST in, WDI_INDICATION_IHV_EVENT out):
 *                    - a profile with <IHV><security> (what the network list makes for a WPA2 / WPA3 personal network): the DLL gives the key ahead of the
 *                      connect. Windows runs no security of its own; the association is indicated when the firmware's handshake is done and the DLL opens
 *                      the port. The network is reported as what it is (WPA3-SAE, 6 GHz).
 *                    - a profile with Microsoft's security (netsh, "Add network", policy): the driver asks (NEED_KEY), the DLL reads the key from Windows'
 *                      saved profile, and toward Windows the driver plays the authenticator of a local WPA2 4-way handshake with the same PMK
 *                      (obwlan_wpa.h): Windows' supplicant authorises the port, the keys it plumbs are accepted and never used, none of those frames is
 *                      transmitted. WPA2-Personal profiles only.
 *   Data path        data-rx TR 12 / CR 15 and data-tx CR 76 with TR 25 (group addresses) and TR 26 (unicast, peer = the BSSID), driven from the NetAdapterCx
 *                    queue callbacks. The firmware exchanges Ethernet II frames; Windows gives a Native 802.11 adapter 802.11 data frames with LLC/SNAP (nwifi
 *                    builds them), so the driver converts both ways. Frames are copied (one 2048-byte buffer each).
 *   PrepareHardware  BAR0; the vendor capability at config 0x60 (DMA offset, the machine's Wi-Fi address); one contiguous 6 MiB buffer; the message interrupt;
 *                    main-stage start (spec 1.3), CR/TR 1..4, AciGetVersion, rate policy, ConfigureInterface, StartInterface, AciGetHwSupportedChannels;
 *                    then the WiFiCx device / station / band / PHY capabilities from what the chip answered. A failed start fails the device (Code 10).
 *   Device restart   (disable / enable, a driver update, a change on the Advanced page) The firmware's transport cannot be stopped and started again without a
 *                    function reset, so it is left running: ReleaseHardware parks it (the link is left, the data-tx rings closed, the rings' state written
 *                    into the buffer: obwlan_core.h, struct obw_keep) and the next device instance takes the buffer and the transport over (ObwStart).
 *   Supervision      (core/obwlan_sup.h) The driver is never left without a next step: a refused join is repeated or goes to another access point inside the
 *                    task; a link the firmware calls up and that carries nothing is given up; without a link the watchdog asks Windows for a connect (through the
 *                    IHV extension), restarts the firmware's interface, then the device, with pauses that grow. While Windows has its network over a cable it
 *                    leaves Wi-Fi alone on purpose: the extension says so, and nothing is restarted. A chip that no longer answers comes back only
 *                    when EL2 offers the function's reset (the vendor capability, ObwChipReset); without it the driver keeps asking and says so.
 *   Work item        (PASSIVE_LEVEL, one at a time under f->lock) queued by the interrupt's DPC, by EvtWifiDeviceSendCommand and by the watchdog timer: takes the
 *                    queued WDI requests, consumes the rings, ends an overdue scan.
 *   Rings            cmd-response carries the responses AND most events (type byte 0x41 / 0x43: aciw 27.0.1 sends ScanComplete and ScanChannelComplete on the
 *                    command pool, the project notes); events carries the rest; management carries one message per beacon / probe response.
 *   WDI              WDI_TASK_SCAN -> AciStartScanNew (passive only until a country is set: nothing is transmitted), every management message ->
 *                    WDI_INDICATION_BSS_ENTRY_LIST, AciEventScanComplete -> WDI_INDICATION_SCAN_COMPLETE; radio state, reset and the plain "set" messages answered.
 * Registry (the device's hardware key, Device Parameters): REG_SZ L000.. the log, REG_SZ Counters; REG_DWORD RawSeq + REG_BINARY RawCmd (u32 command id, then
 * the body after the ACI header): when RawSeq changes the command is sent and RawRsp (REG_BINARY, the whole response) and a log line are written;
 * REG_DWORD Supervise (OBW_SUP_* bits, default OBW_SUP_DEFAULT) and SupTest (OBW_ST_*, trials of the supervision), both looked at every second.
 * HKLM\SYSTEM\CurrentControlSet\Control\OpenBootLog, obwlan.000 .. obwlan.255: the ring (obw_ring_line). It stays over reboots, device restarts and driver updates and
 * has numbers only: no network name, no address, no key. */
#include <ntddk.h>
#include <wdf.h>
#include <initguid.h>
#include <wdmguid.h>
#include <ntstrsafe.h>
#include <stdarg.h>
#include <bcrypt.h>
#include <netadaptercx.h>
#include <net/virtualaddress.h>
#include <wificx.h>
#include <dot11wificxintf.h>
#include <dot11wificxtypes.hpp>
#include <TLVGeneratorParser.hpp>
#include "obwlan_wpa.h"
#include "obwlan_ihv.h"
#include "obwlan_sup.h"

/* the allocator the TLV parser / generator library (WificxTLVGenParse.lib) calls */
void *__cdecl operator new(size_t n, ULONG_PTR) throw() { return ExAllocatePool2(POOL_FLAG_NON_PAGED, n ? n : 1, 'tbOW'); }
void __cdecl operator delete(void *p) throw()
{
    if (p)
        ExFreePool(p);
}
void __cdecl operator delete(void *p, size_t) throw() { operator delete(p); }
void __cdecl operator delete[](void *p) throw() { operator delete(p); }
void __cdecl operator delete[](void *p, size_t) throw() { operator delete(p); }

#define OBW_VERSION "0.6.6"
#define OBW_NMSG 16u /* the MSI messages of the function (INF MessageNumberLimit) */
#define OBW_VERSION_NUM 0x000606u
#define OBW_VERSION_DEC 606u /* in the ring's start lines */
/* 1 = the experiment values and the raw command of the device key are read (ObwKnobs, RawCmd): a debug facility, never in a build called final */
#ifndef OBW_DEBUG_KNOBS
#define OBW_DEBUG_KNOBS 1 /* 0.6.4.1 is a bring-up build (the IHV extension): back to 0 for a build that stays */
#endif
/* REG_DWORD Tune of the device key, read at PrepareHardware. Default 0: the window is the 4 GiB-aligned range that holds the buffer. */
#define OBW_TUNE_WIN0 1u      /* window base 0, size 0xffffffff (ends in exec_stage 3 for a buffer above 4 GiB: run wifi1-a1) */
#define OBW_TUNE_NOSCRATCH 2u /* no scratch region in the context info */
#define OBW_TUNE_CONN_WIDTH 8u /* the join candidate names the BSS's operating width and center, as macOS converts its channel (default: a 20 MHz entry of the primary
                                * channel; the firmware takes the width from the access point all the same: run ihv-c1, 160 MHz on 6 GHz) */
#define OBW_TUNE_BIT32 4u     /* the buffer where bit 32 of the device address is SET */
#define OBW_TUNE_LOW 16u      /* the buffer below 4 GiB of device address */
#define OBW_TUNE_RXPROT 0x40u    /* received data frames go up with the Protected bit set (run wifi3-g1: nwifi then drops them all) */
#define OBW_TUNE_PASSIVE 0x80u   /* passive scans only */
#define OBW_TUNE_LINKSTATE 0x100u /* NetAdapterSetLinkState at link up / down (WiFiCx is expected to do it from the WDI indications) */
#define OBW_TUNE_NOMFP 0x200u    /* no management frame protection toward an access point that only offers it */
#define OBW_TUNE_ROAM 0x400u     /* leave the firmware's own roaming on */
#define OBW_TUNE_TX_MC 0x1000u   /* group-addressed frames go on the group ring TR 25 (run wifi3-d1: every one ends with tx status 0x44, no acknowledgement) */
#define OBW_TUNE_TX_AC0 0x2000u  /* the transfer footer carries the ring's access category in bits 15..17 as before 0.3.9 (0 = the chip sends the buffer as a raw 802.11 body) */
#define OBW_TUNE_TX_LIFE 0x4000u /* the transfer footer carries a relative lifetime of 2 s */
#define OBW_TUNE_MC_BE 0x8000u   /* the group ring is opened as TID 0 / AC 0 (at the next link) */
#define OBW_TUNE_TX_OFF2 0x20000u /* the frame starts 2 bytes into the transmit buffer (as received frames do) */
#define OBW_TUNE_TX_POL1 0x40000u /* the transfer footer names tx policy 1 (bits 48..59, valid bit 60) */
#define OBW_TUNE_TX_LOW 0x80000u  /* the transmit buffers are a separate block below 4 GiB of device address (read at the start) */
#define OBW_TUNE_TX_TD1 0x100000u   /* a transmit descriptor's flags byte is 1 as before 0.3.7 (macOS writes 3: buffer + "header / footer data present") */
#define OBW_TUNE_TX_ENC9 0x200000u  /* the transfer footer has bit 9 set (the firmware's own frames carry "encrypt this frame" there) */
#define OBW_TUNE_TX_EAPOL 0x400000u /* at the next link the eapol ring TR 24 is opened in place of TR 25 and carries every frame (its encryption flag is another bit of the link) */
#define OBW_TUNE_TX_EARLY 0x800000u /* the data-tx rings are opened before AciConnect (default: when the link is up) */
#define OBW_TUNE_6G_WPA2 0x10000u /* with 0x20000000: 6 GHz access points are shown to Windows as WPA2 too (without: not reported) */
#define OBW_TUNE_AS_WPA2 0x20000000u /* as before 0.6.0: a network Windows cannot handshake with natively is shown to it as WPA2-Personal */
#define OBW_TUNE_OLDCAPS 0x40000000u /* as before 0.6.0: no WPA3-SAE and no management frame protection in the capabilities (read at the start) */
#define OBW_TUNE_TX_SHALLOW 0x1000000u /* at most 255 frames in flight on a data-tx ring, as before 0.4.0 (for comparison) */
#define OBW_TUNE_RX_1024 0x4000000u    /* 1024 receive buffers as before 0.4.1 (read at the start) */
#define OBW_TUNE_FAST_1MS 0x10000000u  /* the timer that looks for work behind a sleeping queue runs every 1 ms (default 5 ms) */
#define OBW_TUNE_TX_ONE 0x2000000u     /* every frame on the best-effort ring, as before 0.4.0 */
#define OBW_TUNE_SAE 0x800u      /* a profile with Microsoft's security: a WPA2/WPA3 transition network is joined with SAE (default: WPA2-PSK) */
#define OBW_TUNE_NOSAE 0x80000000u /* a key from the IHV extension: a transition network is joined with WPA2-PSK (default: SAE, which the firmware needs for EHT) */
#define OBW_LOG_LINES 1400u
#define OBW_LOG_LEN 200u
#define OBW_DOORBELL_PAGE 0xffffc000ull /* the 16 KiB device page of the port's MSI doorbell: EL2 keeps it unmapped */
#define OBW_EL2_HI 0x80000000ull        /* device addresses below belong to EL2 */
#define OBW_REQ_N 16u                   /* WDI requests waiting for the work item */
#define OBW_HW_CH 64u
#define OBW_DWELL_MS 110u
#define OBW_FAIL_MS 60000u /* how long an access point that refused a join is tried last */
#define OBW_LEAVE_MS 1000u /* the firmware says DisconnComplete a few ms after a disconnect; a new join waits for it at most this long */
#define OBW_LOST_CMDS 2u   /* commands in a row without a response (3 s each; none in 12000 saved ones, the slowest took 432 ms): the firmware is gone */
#define OBW_SEEN_MS 180000u /* a network counts as there this long after its last beacon (Windows scans about once a minute without a link) */
#define OBW_AIR_MS 300000u
/* REG_DWORD SupTest of the device key: the supervision's steps by hand, for a trial on the machine. The lower bits act once when the value changes; the upper ones last */
#define OBW_ST_DEAD 1u    /* the link is treated as dead */
#define OBW_ST_ASK 2u     /* Windows is asked for a connect */
#define OBW_ST_IFACE 4u   /* the firmware's interface is restarted (without a link) */
#define OBW_ST_DEVICE 8u  /* the device restarts */
#define OBW_ST_RESET 16u  /* the device restarts and the chip's function is reset on the way (when EL2 offers it) */
#define OBW_ST_REFUSE 0x100u /* every join is counted as refused with 802.11 status 37 and none is sent: a driver that never connects, to try the way back to the last one */
#define OBW_CAND_N 16u
#define OBW_INJ_N 4u
#define OBW_BCN_MAX 1536u

#define OBW_MSK_N 8u        /* PMKs of Windows' own profiles the IHV extension has handed over (the firmware needs them at the connect) */
#define OBW_SEC_MS 90000u   /* how long a key given ahead of a connect is kept for it: two connect tasks with the scan between them */
#define OBW_RING_Q 32u      /* ring lines that wait for the registry */
/* the vendor capability EL2 shows (wlan_vcfg.h): the control dword of the function's reset. Written OBW_CAP_CTL_RESET: do it. Read: bits 0..7 the state, 8.. how often it was done */
#define OBW_CAP 0x60u
#define OBW_CAP_CTL 0x18u
#define OBW_CAP_CTL_RESET 0x54535252u /* "RRST" */
#define OBW_CAP_CTL_BUSY 1u
#define OBW_CAP_CTL_DONE 2u
#define OBW_CAP_CTL_FAILED 3u
#define OBW_CAP_CTL_MS 8000u

#define OBW_RSN_N 64u
typedef struct _OBW_RSN_ENT { /* the RSN element an access point really sends (Windows may be shown another: obw_frame_as_wpa2) */
    u8 bssid[6], len, used;
    u8 body[100];
} OBW_RSN_ENT;

typedef struct _OBW_CAND_FR { /* what a join needs of a candidate: struct obw_cand has the rest */
    u32 chan, bcnLen;
    u8 bcn[OBW_BCN_MAX];
} OBW_CAND_FR;

enum { OBW_C_IDLE, OBW_C_START, OBW_C_WAIT_KEY, OBW_C_JOINING, OBW_C_UP, OBW_C_LEAVING,
       OBW_C_NEXT }; /* the next join waits: for the DisconnComplete of what the firmware is still leaving, and for the pause after the last refusal (startAt) */
typedef struct _OBW_CONN {
    ULONG state;
    u16 port, discPort;
    u32 tx, discTx, ssidLen, chan, band, akm, bcnLen;
    int rssi;
    BOOLEAN secure, assoc, keyed, sae;
    BOOLEAN ihv, wantPsk, wantSae; /* ihv: the key came ahead from the IHV extension (no local handshake); want*: the authentication algorithms Windows named */
    u32 wdiAuth, failStage;         /* wdiAuth: the algorithm the association result reports */
    u32 opWidth, opCenter, linkWidth, linkCenter; /* the BSS's operating channel by its beacon (MHz, center channel); the link's by the firmware's status (0 = not read yet) */
    BOOLEAN eht, he;                /* the beacon has EHT / HE capabilities */
    struct obw_rsn ap;              /* what the access point's own RSN element offers */
    u8 bssid[6], ssid[32], rsnOut[20], bcn[OBW_BCN_MAX]; /* bcn: the beacon / probe response body (from the time stamp) Windows chose the network by */
    struct obw_rsn rsn;
    ULONGLONG deadline, assocAt;
    ULONGLONG startAt;              /* OBW_C_NEXT: not before this */
    u32 tries;                      /* the joins of this task so far */
    struct obw_jp jp;               /* the join plan: jp.start = the task's start, jp.cand = the candidate being joined */
} OBW_CONN;
typedef struct _OBW_DTX { /* one data-tx transfer ring: elements [done, head) are in flight */
    u32 id, ac;
    u16 head, done;
    BOOLEAN dirty, open;
    u16 bufOf[OBW_DTX_N];
} OBW_DTX;

typedef struct _OBW_RX { /* a module-to-host ring: buffer k is queued with the tag of its element */
    u32 id, bufOff, bufSz;
    u16 head, crTail;
    u8 bufOf[OBW_RING_N];
} OBW_RX;

typedef struct _OBW_FDO {
    WDFDEVICE device;
    WDFTIMER timer, fast, wake; /* wake: one-shot, runs the work item when a join is due */
    WDFWORKITEM work;
    WDFWAITLOCK lock; /* the transport and everything below it: PASSIVE_LEVEL */
    WDFINTERRUPT intr;            /* the first interrupt object while a message interrupt is assigned (prepare .. release), else NULL */
    WDFINTERRUPT intrs[OBW_NMSG]; /* one object per MSI message, created at device add: the framework gives them the messages in this order */
    ULONG nMsgs;                  /* messages Windows assigned (1 on an EL2 image that offers one, 16 with the per-vector path) */
    volatile LONG nMsg[OBW_NMSG]; /* interrupts per message: with sixteen, the message is the firmware's vector (0 main, 2 control, 3 data-tx, 8 data-rx) */
    NETADAPTER adapter;
    KEVENT irqEvt;
    KSPIN_LOCK logLock, reqLock, rxLock, txLock, qLock;
    /* the connection (under the lock) and what the events left for the next step */
    OBW_CONN conn;
    volatile BOOLEAN linkUp;
    BOOLEAN active, evConn, ev4way, evLoss, evDisc, pollRssi, dataOk;
    u32 connStatus, hsStatus, hsState, lossReason, wdiVersion;
    char country[3];
    /* the local handshake */
    struct obw_auth auth;
    ULONG hs, hsTries;
    ULONGLONG hsDeadline;
    /* the keys (under the lock). msk: the PMKs of profiles with Microsoft's security. Windows delivers no WDI_IHV_REQUEST while one of its connection attempts
     * runs (run ihv-a1: the answer to NEED_KEY came 20 s late, after both tries of the attempt), so the key has to be here before the connect: the extension
     * hands the saved profiles' PMKs over when the adapter starts, and one that is missing is asked for and serves the next attempt. sec: the key the IHV extension gave ahead of a
     * connect of one of its profiles; kept OBW_SEC_MS for Windows' retries, wiped when the link is up, when the key failed, and on CLEAR */
    ULONG keyId, mskNext;
    struct { u8 used, ssidLen, passLen; u8 ssid[32], pmk[32], pass[64]; } msk[OBW_MSK_N];
    u8 pass[64];
    ULONG passLen;
    struct { BOOLEAN valid; u32 kind, ssidLen, passLen; u8 ssid[32], pmk[32], pass[64]; ULONGLONG at; } sec;
    u32 lastStatus, lastStage;
    OBW_RSN_ENT rsnTab[OBW_RSN_N];
    ULONG rsnNext, nRsnLog;
    u8 mgTmp[OBW_MGT_SZ + 32];
    /* the data path. rxLock: data-rx rings, the injected frames; txLock: data-tx rings, the frame from Windows' supplicant; qLock: the queue handles */
    NETPACKETQUEUE rxq, txq;
    volatile LONG rxNotify, txNotify;
    BOOLEAN rxOpen, txOpen, txCrOpen;
    u16 drxHead, drxCrTail, dtxCrTail;
    u32 rxFreeN, txFreeN, injHead, injTail, eapTxLen;
    u32 injLen[OBW_INJ_N];
    OBW_DTX dtx[OBW_DTX_RINGS]; /* 0: the group ring (or the eapol ring as an experiment); 1 + AC: the unicast rings */
    ULONG nTxAc[4], txPeak, rxPeak, nKick;
    /* measuring (under rxLock): the order of the sequence numbers per TID as the chip completes them (ahead: numbers skipped, late: a number behind the last one), the time
     * from the chip's receive time stamp to the receive callback (rxLat: < 0.25, 0.5, 1, 2, 4, 8, 16, 32 ms, more; against the smallest difference of the last seconds),
     * and what the interrupt found (dpcRx: frames in the ring, dpcRxNote: and the queue slept) */
    u16 rxSeq[16];
    u8 rxSeqOk[16];
    ULONG nRxAhead, nRxLate, rxLat[9], nDpcRx, nDpcRxNote, nRxPass;
    ULONGLONG rxBase[2], rxBaseAt;
    u8 rxMod[12], txMod[12];
    ULONG rxModLen, txModLen;
    u16 drxN; /* elements of the data-rx rings = receive buffers: OBW_DRX_N, or 1024 */
    ULONG nRxFrames, nRxDrop, nRxBad, nTxFrames, nTxDone, nTxFail, nTxDrop, nEapTx, nEvtOther, nRxLog, nTxLog, nTxcLog, nTxElLog;
    volatile ULONG *bar;
    ULONG barLen;
    PUCHAR va, txVa; /* txVa / txDev: the transmit buffers (inside the one buffer, or their own block with Tune 0x80000) */
    u64 pa, dev, dmaOffset, txDev;
    u8 mac[6];
    BOOLEAN macOk, up, stopping, radioOn, capsSet;
    BOOLEAN attached; /* the rings' state in this context is the transport's: what ObwPark writes for the next device instance */
    BOOLEAN settle;   /* a taken-over transport's first commands: what the last instance left in the rings is dropped, not handled */
    ULONG nStale;
    ULONG tune;
    /* experiments read from the device key every second (REG_BINARY Mld, ConnTlv, TxFoot, TrClient; REG_DWORD TrFlags): see ObwKnobs */
    u8 connCh[4], mld[14], connTlv[64], txFoot[16], trClient[10], trXor[0x3e], startIf[32], preConn[64], postUp[64];
    ULONG connChLen, mldLen, connTlvLen, txFootLen, trClientLen, trXorLen, startIfLen, preConnLen, postUpLen, trFlags;
    u16 mtrHead, mcrTail, rqHead, rqCrTail, seq, portId;
    OBW_RX rs, ev, mg;
    volatile LONG nIsr, nDpc;
    ULONG nWdiConn, nIndLog, lastTxSt, lastTxRing;
    ULONG nEvt, nMgt, nBss, nRsp, nBad, nWdi, nScan, nWaitIrq, nWaitTimeout, ticks, rawSeq, logN, logFlushed;
    /* the command in flight (one at a time, under the lock) */
    BOOLEAN rspGot;
    u32 rspLen;
    u8 rsp[OBW_RSP_SZ];
    /* the scan task in flight */
    BOOLEAN scanActive;
    u8 scanHandle;
    u16 scanPort;
    u32 scanTx;
    ULONGLONG scanDeadline, scanAt;
    NTSTATUS scanStatus;
    u32 scanFirst[3]; /* ms from the scan's start to its first BSS of 2.4 / 5 / 6 GHz (0xffffffff = none) */
    /* the "Preferred Band" advanced property (REG_SZ PreferredBand of the driver key, OBW_PREF_*): read at the start */
    ULONG prefBand;
    struct obw_fail fail[OBW_FAIL_N]; /* the access points that refused a join in the last OBW_FAIL_MS */
    /* supervision (under the lock): core/obwlan_sup.h */
    struct obw_sup sup;
    struct obw_lw lw;
    ULONG supAllow, supTest;
    ULONGLONG leaveEnd;   /* the firmware is leaving a network: its DisconnComplete clears this; after the time it is not waited for any more (0: nothing to leave) */
    u32 cmdLost, lastCmd; /* commands in a row without a response */
    BOOLEAN fault, probing, restarting, left, ifaceDown, resetOffer; /* fault: the firmware is gone (ObwFault); left: Windows asked for the last disconnect; ifaceDown: a
                                                                      * restart of the firmware's interface failed half way; resetOffer: EL2 resets the function on request */
    BOOLEAN askReset;     /* the next device restart resets the chip's function too */
    BOOLEAN barDead;      /* a reset of the function has failed: nobody may answer at its registers, and an unanswered read is a fault. Not touched until a reset is done */
    BOOLEAN timed;        /* the watchdog has read the registry values once */
    BOOLEAN keyBad;       /* the key given ahead was wiped after a failed handshake and no other one has come: a task without a key is the same failure again */
    u32 supHand, staleRings; /* supHand: SupTest's steps to do once; staleRings: data-tx rings the firmware still has open from before a fault (bits) */
    u32 wantTag, provenTag, bootNo; /* wantTag: a tag of the wanted network's name; provenTag: of the name and key that brought the last link up */
    u32 nTaskFail, nAsk, nFlap;     /* for the ring: connect tasks that failed since the last link, questions to Windows, links since the last one that lasted */
    u32 nWired;                     /* and answers that Windows has its network over a cable */
    ULONGLONG wantAt, airAt;                                /* when the wanted network, and any, was last heard */
    ULONG devs;                                             /* device restarts since the last good link: kept for the next instance in the volatile key (ObwSupSave) */
    ULONGLONG devAt;
    struct obw_rec ringQ[OBW_RING_Q];                       /* ring lines on their way to the registry (logLock) */
    ULONG ringHead, ringTail, ringSeq, ringLost;
    ULONGLONG ringFlushAt;
    BOOLEAN ringOpen, ringDirty, sysDown; /* sysDown: Windows is shutting down or going to sleep and writes the registry itself: no flush of ours in between */
    /* Windows' candidates of the connect task in progress */
    u32 nCand;
    struct obw_cand cand[OBW_CAND_N];
    OBW_CAND_FR candFr[OBW_CAND_N];
    /* from the chip */
    u8 hwCh[OBW_HW_CH][2];
    u32 nHwCh;
    char fwVersion[64];
    WIFIREQUEST req[OBW_REQ_N];
    ULONG reqHead, reqTail;
    u8 ind[OBW_WDI_HDR + 4 + 0x1000];
    u16 rxFree[OBW_DRX_N], txFree[OBW_DTX_BUFS];
    u8 rxPosted[OBW_DRX_N];
    u8 inj[OBW_INJ_N][OBW_EK_MAX], eapTx[OBW_EK_MAX], txTmp[2400], asReq[160], asRsp[64];
    CHAR log[OBW_LOG_LINES][OBW_LOG_LEN];
} OBW_FDO, *POBW_FDO;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(OBW_FDO, ObwGet)
typedef struct _OBW_ADAPTER {
    POBW_FDO f;
} OBW_ADAPTER;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(OBW_ADAPTER, ObwAdapterGet)
typedef struct _OBW_Q { /* a packet queue */
    POBW_FDO f;
    BOOLEAN rx;
    NET_EXTENSION va;
} OBW_Q;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(OBW_Q, ObwQGet)
extern "C" DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD ObwDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE ObwPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE ObwReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY ObwD0Entry;
EVT_WDF_DEVICE_D0_EXIT ObwD0Exit;
EVT_WDF_TIMER ObwTimer, ObwFast, ObwWake;
EVT_WDF_WORKITEM ObwWork;
EVT_WDF_INTERRUPT_ISR ObwIsr;
EVT_WDF_INTERRUPT_DPC ObwDpc;
EVT_WIFI_DEVICE_SEND_COMMAND ObwSendCommand;
EVT_WIFI_DEVICE_CREATE_ADAPTER ObwCreateAdapter;
EVT_WIFI_DEVICE_CREATE_WIFIDIRECTDEVICE ObwCreateWifiDirect;
EVT_NET_ADAPTER_CREATE_TXQUEUE ObwCreateTxQueue;
EVT_NET_ADAPTER_CREATE_RXQUEUE ObwCreateRxQueue;
EVT_PACKET_QUEUE_ADVANCE ObwTxAdvance, ObwRxAdvance;
EVT_PACKET_QUEUE_SET_NOTIFICATION_ENABLED ObwQueueNotify;
EVT_PACKET_QUEUE_CANCEL ObwTxCancel, ObwRxCancel;
EVT_WDF_OBJECT_CONTEXT_DESTROY ObwQueueDestroy;
EVT_WDF_OBJECT_CONTEXT_CLEANUP ObwDeviceCleanup;
static VOID ObwNotifyQueues(POBW_FDO f, BOOLEAN force);
static VOID ObwRing(POBW_FDO f, u32 ev, u32 code, u32 a, u32 b, BOOLEAN ap);
static NTSTATUS ObwDataOpen(POBW_FDO f, BOOLEAN again);
static VOID ObwEvent(POBW_FDO f, const u8 *m, u32 len, const char *ring);
static VOID ObwMgmt(POBW_FDO f, const u8 *m, u32 len);

static ULONGLONG ObwMs(VOID) { return KeQueryInterruptTime() / 10000; }

/* up to DISPATCH_LEVEL (EvtWifiDeviceSendCommand logs too): a line is claimed under the spin lock and formatted outside it */
static VOID ObwLog(POBW_FDO f, const char *fmt, ...)
{
    PSTR end;
    size_t rem;
    va_list ap;
    KIRQL irql;
    ULONG n;

    KeAcquireSpinLock(&f->logLock, &irql);
    n = f->logN;
    if (n < OBW_LOG_LINES)
        f->logN = n + 1;
    KeReleaseSpinLock(&f->logLock, irql);
    if (n >= OBW_LOG_LINES)
        return;
    end = f->log[n];
    rem = OBW_LOG_LEN;
    (void)RtlStringCbPrintfExA(end, rem, &end, &rem, 0, "[%llu] ", ObwMs());
    va_start(ap, fmt);
    (void)RtlStringCbVPrintfA(end, rem, fmt, ap);
    va_end(ap);
}

static VOID ObwHex(char *out, size_t cap, const u8 *p, u32 len)
{
    u32 i;

    out[0] = 0;
    for (i = 0; i < len && 3 * i + 4 <= cap; i++)
        (void)RtlStringCbPrintfA(out + 3 * i, cap - 3 * i, "%02x ", p[i]);
}

static VOID ObwDump(POBW_FDO f, const char *what, const u8 *p, u32 len)
{
    char hex[3 * 32 + 4];
    u32 i;

    for (i = 0; i < len; i += 32) {
        ObwHex(hex, sizeof hex, p + i, len - i < 32 ? len - i : 32);
        ObwLog(f, "%s +%03x: %s", what, i, hex);
    }
}

/* ---- the ring (core/obwlan_sup.h) ---- */
/* a line for the ring: numbers only. ap: the connection's access point belongs to it (its tag, band, channel, signal). Up to DISPATCH_LEVEL */
static VOID ObwRing(POBW_FDO f, u32 ev, u32 code, u32 a, u32 b, BOOLEAN ap)
{
    struct obw_rec *r;
    LARGE_INTEGER t;
    TIME_FIELDS tf;
    KIRQL irql;

    KeQuerySystemTimePrecise(&t);
    RtlTimeToTimeFields(&t, &tf);
    KeAcquireSpinLock(&f->logLock, &irql);
    if (f->ringHead - f->ringTail >= OBW_RING_Q)
        f->ringLost++;
    else {
        r = &f->ringQ[f->ringHead % OBW_RING_Q];
        RtlZeroMemory(r, sizeof *r);
        r->ev = ev;
        r->code = code;
        r->a = a;
        r->b = b;
        r->band = ap ? f->conn.band : 0xffu;
        r->chan = f->conn.chan;
        r->ap = obw_ap_tag(f->conn.bssid);
        r->rssi = f->conn.rssi;
        r->ms = ObwMs();
        r->y = (u32)tf.Year;
        r->mo = (u32)tf.Month;
        r->d = (u32)tf.Day;
        r->h = (u32)tf.Hour;
        r->mi = (u32)tf.Minute;
        r->s = (u32)tf.Second;
        f->ringHead++;
    }
    KeReleaseSpinLock(&f->logLock, irql);
}

/* the lines about one device instance's life: the first restarts without a good link, then the 8th, 16th .. only */
static VOID ObwRingDev(POBW_FDO f, u32 ev, u32 code, u32 a, u32 b)
{
    if (!f->devs || obw_ring_nth(f->devs))
        ObwRing(f, ev, code, a, b, FALSE);
}

/* the waiting lines go to the registry (PASSIVE_LEVEL, from ObwFlush only), and to the disk at most every 10 s (force: now): a power cut a moment after a loss must not
 * take its line along. The key is outside the device's and the driver's own keys, which an uninstall removes. */
static VOID ObwRingFlush(POBW_FDO f, BOOLEAN force)
{
    DECLARE_CONST_UNICODE_STRING(keyName, L"\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Control\\OpenBootLog");
    DECLARE_CONST_UNICODE_STRING(nextName, L"obwlan.Next");
    DECLARE_CONST_UNICODE_STRING(bootName, L"obwlan.Boot");
    char line[OBW_RING_LEN];
    WCHAR name[16], text[OBW_RING_LEN + 4];
    UNICODE_STRING un, ut;
    struct obw_rec r;
    ULONGLONG now = ObwMs();
    WDFKEY key;
    ULONG v = 0;
    KIRQL irql;

    if (f->ringHead == f->ringTail && !(f->ringDirty && !f->sysDown && (force || now >= f->ringFlushAt)))
        return;
    if (!NT_SUCCESS(WdfRegistryCreateKey(NULL, &keyName, KEY_READ | KEY_WRITE, REG_OPTION_NON_VOLATILE, NULL, WDF_NO_OBJECT_ATTRIBUTES, &key)))
        return; /* the lines wait */
    if (!f->ringOpen) { /* this device instance's first lines: the numbers go on where the last instance stopped */
        (void)WdfRegistryQueryULong(key, &nextName, &v);
        f->ringSeq = v;
        f->ringOpen = TRUE;
    }
    while (f->ringTail != f->ringHead) {
        KeAcquireSpinLock(&f->logLock, &irql);
        r = f->ringQ[f->ringTail++ % OBW_RING_Q];
        KeReleaseSpinLock(&f->logLock, irql);
        r.seq = ++f->ringSeq;
        r.boot = f->bootNo;
        (void)obw_ring_line(line, sizeof line, &r);
        (void)RtlStringCbPrintfW(name, sizeof name, L"obwlan.%03lu", r.seq % OBW_RING_LINES);
        (void)RtlStringCbPrintfW(text, sizeof text, L"%S", line);
        RtlInitUnicodeString(&un, name);
        RtlInitUnicodeString(&ut, text);
        (void)WdfRegistryAssignUnicodeString(key, &un, &ut);
        f->ringDirty = TRUE;
    }
    (void)WdfRegistryAssignULong(key, &nextName, f->ringSeq);
    (void)WdfRegistryAssignULong(key, &bootName, f->bootNo);
    if (f->ringDirty && !f->sysDown && (force || now >= f->ringFlushAt)) {
        (void)ZwFlushKey(WdfRegistryWdmGetHandle(key));
        f->ringFlushAt = now + 10000;
        f->ringDirty = FALSE;
    }
    WdfRegistryClose(key);
}

static VOID ObwFlush(POBW_FDO f)
{
    WDFKEY key;
    WCHAR name[16], text[OBW_LOG_LEN + 200];
    static const WCHAR *fmt[2] = {L"L%03u", L"L%04u"};
    UNICODE_STRING un, ut;
    ULONG i;

    ObwRingFlush(f, f->stopping || !f->bar);
    if (!NT_SUCCESS(WdfDeviceOpenRegistryKey(f->device, PLUGPLAY_REGKEY_DEVICE, KEY_SET_VALUE | KEY_QUERY_VALUE, WDF_NO_OBJECT_ATTRIBUTES, &key)))
        return;
    for (i = f->logFlushed; i < f->logN; i++) {
        (void)RtlStringCbPrintfW(name, sizeof name, fmt[i >= 1000], i);
        (void)RtlStringCbPrintfW(text, sizeof text, L"%S", f->log[i]);
        RtlInitUnicodeString(&un, name);
        RtlInitUnicodeString(&ut, text);
        (void)WdfRegistryAssignUnicodeString(key, &un, &ut);
    }
    f->logFlushed = f->logN;
    (void)RtlStringCbPrintfW(text, sizeof text, L"v" OBW_VERSION L" up %u ticks %lu rsp %lu evt %lu mgmt %lu bss %lu bad %lu wdi %lu scans %lu isr %ld dpc %ld waits irq %lu timeout %lu log %lu conn %lu link %u hs %lu rx %lu drop %lu bad %lu tx %lu done %lu fail %lu drop %lu eap %lu ac %lu %lu %lu %lu txpeak %lu rxpeak %lu kick %lu seq ahead %lu late %lu pass %lu dpcrx %lu note %lu lat %lu %lu %lu %lu %lu %lu %lu %lu %lu",
                             f->up, f->ticks, f->nRsp, f->nEvt, f->nMgt, f->nBss, f->nBad, f->nWdi, f->nScan, f->nIsr, f->nDpc, f->nWaitIrq, f->nWaitTimeout, f->logN,
                             f->conn.state, f->linkUp, f->hs, f->nRxFrames, f->nRxDrop, f->nRxBad, f->nTxFrames, f->nTxDone, f->nTxFail, f->nTxDrop, f->nEapTx, f->nTxAc[0], f->nTxAc[1], f->nTxAc[2], f->nTxAc[3], f->txPeak, f->rxPeak, f->nKick,
                             f->nRxAhead, f->nRxLate, f->nRxPass, f->nDpcRx, f->nDpcRxNote, f->rxLat[0], f->rxLat[1], f->rxLat[2], f->rxLat[3], f->rxLat[4], f->rxLat[5], f->rxLat[6], f->rxLat[7], f->rxLat[8]);
    RtlInitUnicodeString(&un, L"Counters");
    RtlInitUnicodeString(&ut, text);
    (void)WdfRegistryAssignUnicodeString(key, &un, &ut);
    (void)RtlStringCbPrintfW(text, sizeof text, L"assigned %lu; per message %ld %ld %ld %ld %ld %ld %ld %ld %ld %ld %ld %ld %ld %ld %ld %ld", f->nMsgs, f->nMsg[0], f->nMsg[1],
                             f->nMsg[2], f->nMsg[3], f->nMsg[4], f->nMsg[5], f->nMsg[6], f->nMsg[7], f->nMsg[8], f->nMsg[9], f->nMsg[10], f->nMsg[11], f->nMsg[12],
                             f->nMsg[13], f->nMsg[14], f->nMsg[15]);
    RtlInitUnicodeString(&un, L"Messages"); /* interrupts per MSI message (the firmware's vectors: 0 main, 2 control, 3 data-tx, 8 data-rx) */
    RtlInitUnicodeString(&ut, text);
    (void)WdfRegistryAssignUnicodeString(key, &un, &ut);
    WdfRegistryClose(key);
}

static ULONG ObwRd(POBW_FDO f, ULONG off) { return READ_REGISTER_ULONG((PULONG)((PUCHAR)f->bar + off)); }
static VOID ObwWr(POBW_FDO f, ULONG off, ULONG v) { WRITE_REGISTER_ULONG((PULONG)((PUCHAR)f->bar + off), v); }
static volatile u16 *ObwIdx(POBW_FDO f, ULONG array, ULONG slot) { return (volatile u16 *)(f->va + array + 2 * slot); }

/* wait for the function's next interrupt, at most 2 ms (the bound covers a lost or not yet connected interrupt: the start runs before the interrupt exists) */
static VOID ObwSleep1(POBW_FDO f)
{
    LARGE_INTEGER t;

    t.QuadPart = -20000;
    if (KeWaitForSingleObject(&f->irqEvt, Executive, KernelMode, FALSE, &t) == STATUS_SUCCESS)
        f->nWaitIrq++;
    else
        f->nWaitTimeout++;
}

/* the function's stage; another one than the os stage is believed when four reads over some milliseconds say so: one bad read must not end a healthy transport */
static ULONG ObwStage(POBW_FDO f)
{
    ULONG ex = ObwRd(f, OBW_R_EXEC_STAGE);
    u32 i;

    for (i = 0; i < 3 && ex != OBW_EXEC_OS; i++) {
        ObwSleep1(f);
        ex = ObwRd(f, OBW_R_EXEC_STAGE);
    }
    return ex;
}

/* the new host head of transfer ring `slot`: the index, then the control doorbell with the constant 1 (spec 1.6) */
static VOID ObwKick(POBW_FDO f, ULONG slot, u16 head)
{
    KeMemoryBarrier();
    *ObwIdx(f, OBW_IDX_TR_HEAD, slot) = head;
    KeMemoryBarrier();
    ObwWr(f, OBW_R_DB_CONTROL, 1);
}

static BOOLEAN ObwWaitStatus(POBW_FDO f, const char *step, ULONG want, ULONG ms)
{
    ULONGLONG t0 = ObwMs();
    ULONG got, ex;

    for (;;) {
        got = ObwRd(f, OBW_R_IPC_STATUS);
        if (got == want) {
            ObwLog(f, "%s: ipc_status %lu after %llu ms", step, got, ObwMs() - t0);
            return TRUE;
        }
        if (ObwMs() - t0 > ms) {
            ex = ObwRd(f, OBW_R_EXEC_STAGE);
            ObwLog(f, "%s: no ipc_status %lu in %lu ms: ipc_status %lu exec_stage %lu", step, want, ms, got, ex);
            return FALSE;
        }
        ObwSleep1(f);
    }
}

/* one message on the MTR and its completion on the MCR (spec 1.4). A completion that is not this message's (one that came after its message had been given up, or
 * something the module says by itself) is dropped: taken for this one's, it would put every later message one off. */
static NTSTATUS ObwMsg(POBW_FDO f, const char *what, const u8 *msg, u32 len)
{
    u16 i = f->mtrHead, h;
    PUCHAR buf = f->va + OBW_MSG + i * OBW_MSG_SZ;
    ULONGLONG t0 = ObwMs();
    struct obw_cd cd;

    if (f->fault)
        return STATUS_DEVICE_NOT_READY;
    RtlZeroMemory(buf, OBW_MSG_SZ);
    RtlCopyMemory(buf, msg, len);
    obw_td(f->va + OBW_MTR + i * 16u, len, f->dev + OBW_MSG + i * OBW_MSG_SZ, i);
    f->mtrHead = obw_next(i, OBW_MSG_N);
    ObwKick(f, 0, f->mtrHead);
    for (;;) {
        h = *ObwIdx(f, OBW_IDX_CR_HEAD, 0);
        if (h >= OBW_MSG_N)
            return STATUS_DEVICE_PROTOCOL_ERROR;
        if (h != f->mcrTail) {
            KeMemoryBarrier();
            obw_cd(f->va + OBW_MCR + f->mcrTail * 16u, &cd);
            f->mcrTail = obw_next(f->mcrTail, OBW_MSG_N);
            *ObwIdx(f, OBW_IDX_CR_TAIL, 0) = f->mcrTail;
            KeMemoryBarrier();
            ObwLog(f, "%s: completion after %llu ms: flags %02x status %02x ring %u tag %u len %u word 0x%x%s", what, ObwMs() - t0, cd.flags, cd.status, cd.ring, cd.tag,
                   cd.len, cd.word, cd.ring || cd.tag != i ? " (not this message's: dropped)" : "");
            if (cd.ring || cd.tag != i)
                continue;
            return obw_cd_ok(&cd) ? STATUS_SUCCESS : STATUS_DEVICE_PROTOCOL_ERROR;
        }
        if (ObwMs() - t0 > 1000) {
            ObwLog(f, "%s: no completion in 1 s; ipc_status %lu exec_stage %lu mtr tail %u", what, ObwRd(f, OBW_R_IPC_STATUS), ObwRd(f, OBW_R_EXEC_STAGE),
                   *ObwIdx(f, OBW_IDX_TR_TAIL, 0));
            return STATUS_IO_TIMEOUT;
        }
        ObwSleep1(f);
    }
}

/* queue buffer b of a receive ring empty at the ring's head */
static VOID ObwRxPost(POBW_FDO f, OBW_RX *r, u8 b)
{
    obw_td(f->va + obw_tr_off(r->id) + r->head * 16u, r->bufSz, f->dev + r->bufOff + (u32)b * r->bufSz, r->head);
    r->bufOf[r->head] = b;
    r->head = obw_next(r->head, OBW_RING_N);
}

static VOID ObwRxInit(POBW_FDO f, OBW_RX *r, u32 id, u32 bufOff, u32 bufSz)
{
    u8 b;

    r->id = id;
    r->bufOff = bufOff;
    r->bufSz = bufSz;
    r->head = 0;
    r->crTail = 0;
    for (b = 0; b < OBW_RING_N - 1; b++)
        ObwRxPost(f, r, b);
    ObwKick(f, id, r->head);
}

/* the next completed buffer of a receive ring: its bytes and length, or NULL. The caller hands it back with ObwRxDone. */
static const u8 *ObwRxNext(POBW_FDO f, OBW_RX *r, u32 *len, u8 *buf)
{
    u16 h = *ObwIdx(f, OBW_IDX_CR_HEAD, r->id);
    struct obw_cd cd;

    for (;;) {
        if (h >= OBW_RING_N || h == r->crTail)
            return NULL;
        KeMemoryBarrier();
        obw_cd(f->va + obw_cr_off(r->id) + r->crTail * 16u, &cd);
        r->crTail = obw_next(r->crTail, OBW_RING_N);
        *ObwIdx(f, OBW_IDX_CR_TAIL, r->id) = r->crTail;
        if (cd.ring == r->id && cd.tag < OBW_RING_N && obw_cd_ok(&cd) && cd.len <= r->bufSz) {
            *buf = r->bufOf[cd.tag];
            *len = cd.len;
            return f->va + r->bufOff + (u32)*buf * r->bufSz;
        }
        f->nBad++;
        if (f->nBad <= 8)
            ObwLog(f, "ring %u: completion not taken: flags %02x status %02x ring %u tag %u len %u", r->id, cd.flags, cd.status, cd.ring, cd.tag, cd.len);
        if (cd.ring == r->id && cd.tag < OBW_RING_N) { /* a failed transfer still returns its buffer */
            ObwRxPost(f, r, r->bufOf[cd.tag]);
            ObwKick(f, r->id, r->head);
        }
    }
}

static VOID ObwRxDone(POBW_FDO f, OBW_RX *r, u8 buf)
{
    ObwRxPost(f, r, buf);
    ObwKick(f, r->id, r->head);
}

/* an indication to WiFiCx: the 16-byte WDI header (port, status, transaction: 0 = unsolicited) and `tl` TLV bytes */
static VOID ObwIndicate(POBW_FDO f, UINT16 id, u16 port, u32 tx, NTSTATUS status, const u8 *tlv, u32 tl)
{
    WDF_OBJECT_ATTRIBUTES at;
    WDFMEMORY mem;
    PUCHAR p;

    WDF_OBJECT_ATTRIBUTES_INIT(&at);
    at.ParentObject = f->device;
    if (!NT_SUCCESS(WdfMemoryCreate(&at, NonPagedPoolNx, 'wbOW', OBW_WDI_HDR + tl, &mem, (PVOID *)&p)))
        return;
    RtlZeroMemory(p, OBW_WDI_HDR);
    obw_p16(p, port);
    obw_p32(p + 4, (u32)status);
    obw_p32(p + 8, tx);
    if (tl)
        RtlCopyMemory(p + OBW_WDI_HDR, tlv, tl);
    WifiDeviceReceiveIndication(f->device, id, mem);
    WdfObjectDelete(mem);
}

/* the scan task ends: its completion indication (M4) */
static VOID ObwScanEnd(POBW_FDO f, NTSTATUS status, const char *why)
{
    if (!f->scanActive)
        return;
    f->scanActive = FALSE;
    ObwLog(f, "scan %u ends (%s) after %lu ms: 0x%08x, mgmt %lu bss %lu; first BSS of 2.4 / 5 / 6 GHz after %d / %d / %d ms", f->scanHandle, why,
           (ULONG)(ObwMs() - f->scanAt), status, f->nMgt, f->nBss, (int)f->scanFirst[0], (int)f->scanFirst[1], (int)f->scanFirst[2]);
    ObwIndicate(f, WDI_INDICATION_SCAN_COMPLETE, f->scanPort, f->scanTx, status, NULL, 0);
}

/* an event (type 0x43), from the events ring or the cmd-response ring */
static VOID ObwEvent(POBW_FDO f, const u8 *m, u32 len, const char *ring)
{
    char hex[3 * 40 + 4];
    u32 id;

    f->nEvt++;
    if (len < OBW_ACI_HDR)
        return;
    id = obw_g32(m + 0x14) & 0xffffffu;
    if (id == OBW_EVT_SCAN_COMPLETE || id == OBW_EVT_SCAN_CHANNEL || id == 0x4e ? f->nEvt <= 100 : f->nEvtOther++ < 300) {
        ObwHex(hex, sizeof hex, m + OBW_ACI_HDR, len - OBW_ACI_HDR < 40 ? len - OBW_ACI_HDR : 40);
        ObwLog(f, "event 0x%x (%s) if %u status %u seq %u size %u: %s", obw_g32(m + 0x14), ring, m[0x0d], obw_g16(m + 0x0e), obw_g16(m + 0x12), obw_g16(m + 0x10), hex);
    }
    if (id == OBW_EVT_SCAN_COMPLETE && len >= 0x21 && f->scanActive && m[0x20] == f->scanHandle)
        ObwScanEnd(f, obw_g16(m + 0x18) == 0 ? STATUS_SUCCESS : obw_g16(m + 0x18) == 1 ? f->scanStatus : STATUS_UNSUCCESSFUL, "ScanComplete");
    /* the connection's events only leave a note: the step (ObwStep, from the work item) acts on it, because this runs inside a command's wait as well */
    else if (id == OBW_EVT_CONNECT_COMPLETE) {
        f->evConn = TRUE;
        f->connStatus = obw_g16(m + 0x0e);
    } else if (id == OBW_EVT_4WAY && len >= 0x1d) {
        f->ev4way = TRUE;
        f->hsStatus = obw_g32(m + 0x18);
        f->hsState = m[0x1c];
    } else if (id == OBW_EVT_CONNECTION_LOSS) {
        f->evLoss = TRUE;
        f->lossReason = len > 0x18 ? m[0x18] : 0;
    } else if (id == OBW_EVT_DISCONN_COMPLETE) {
        /* the end of a leave of ours (ObwLeave): it says nothing about a join or a link that came after it */
        if (f->leaveEnd && f->conn.state != OBW_C_LEAVING)
            f->leaveEnd = 0;
        else
            f->evDisc = TRUE;
    } else if (id == OBW_EVT_BMM)
        ObwRing(f, OBW_RE_BEACON, obw_g16(m + 0x0e), 0, 0, TRUE); /* beacon-miss management: 411 active, 412.. its end (419 the link is lost) */
}

/* a management message: a beacon or probe response becomes one WDI_INDICATION_BSS_ENTRY_LIST */
static VOID ObwMgmt(POBW_FDO f, const u8 *m, u32 len)
{
    const u8 *fr, *rt;
    u32 fl, rl, freq = 0, chan = 0, band = 0, n;
    int dbm = -100;

    f->nMgt++;
    fl = obw_mgmt_frame(m, len, &fr, &rt, &rl);
    if (fl < 36 || ((fr[0] & 0xfc) != 0x80 && (fr[0] & 0xfc) != 0x50)) {
        if (f->nMgt <= 16)
            ObwLog(f, "mgmt message len %u frame len %u fc %02x: not a beacon", len, fl, fl ? fr[0] : 0);
        return;
    }
    if ((obw_radiotap(rt, rl, &freq, &dbm) & 1) == 0 || !obw_freq_chan(freq, &chan, &band)) {
        f->nBad++;
        if (f->nBad <= 8)
            ObwLog(f, "mgmt: no channel in the radiotap header (len %u, frequency %u)", rl, freq);
        return;
    }
    { /* the access point's own RSN element is kept for the join. Windows sees the network as it is: the IHV extension's profiles need no handshake of Windows'
       * own. Tune 0x20000000 brings the presentation of before 0.6.0 back (everything as WPA2-Personal, design (b)) */
        const u8 *rb, *sb = NULL;
        int rl2 = obw_ie(fr + 36, fl - 36, 0x30, &rb), sl = obw_ssid(fr, fl, &sb);
        struct obw_rsn r;

        if (rl2 > 0 && rl2 <= (int)sizeof f->rsnTab[0].body) {
            OBW_RSN_ENT *e = NULL;
            u32 i;

            for (i = 0; i < OBW_RSN_N && !e; i++)
                if (f->rsnTab[i].used && !memcmp(f->rsnTab[i].bssid, fr + 0x10, 6))
                    e = &f->rsnTab[i];
            if (!e) {
                e = &f->rsnTab[f->rsnNext++ % OBW_RSN_N];
                RtlCopyMemory(e->bssid, fr + 0x10, 6);
                e->used = 1;
                e->len = 0;
            }
            if (e->len != rl2 || memcmp(e->body, rb, rl2)) {
                e->len = (u8)rl2;
                RtlCopyMemory(e->body, rb, rl2);
                if (f->nRsnLog < 60) {
                    char hex[3 * 44 + 4];

                    f->nRsnLog++;
                    ObwHex(hex, sizeof hex, rb, rl2 < 44 ? rl2 : 44);
                    ObwLog(f, "rsn %02x:%02x:%02x:%02x:%02x:%02x ch %u/%u \"%.*s\" [%d]: %s", fr[0x10], fr[0x11], fr[0x12], fr[0x13], fr[0x14], fr[0x15], chan, band,
                           sl > 0 && sl <= 32 ? sl : 0, sb ? (const char *)sb : "", rl2, hex);
                }
            }
            /* 6 GHz: Windows associates to a 6 GHz BSS shown as WPA2 and then leaves it without a handshake (run wifi3-e1; 6 GHz is WPA3 only for Windows), and
             * with the WPA3-only entries left as they are it hides the whole SSID (run wifi3-f1). So until the driver has a local SAE peer the 6 GHz access
             * points of a network it can join are not reported, and Windows takes the 2.4 / 5 GHz ones. Tune 0x10000 shows them as WPA2 all the same. */
            if ((f->tune & OBW_TUNE_AS_WPA2) && obw_rsn_parse(rb, (u32)rl2, &r) && !obw_rsn_plain_psk(&r) && r.ccmp && (r.psk || r.psk256 || (r.sae && (r.caps & 0x80)))) {
                if (band == 2 && !(f->tune & OBW_TUNE_6G_WPA2))
                    return; /* not reported at all */
                u32 nl = obw_frame_as_wpa2(fr, fl, f->mgTmp, sizeof f->mgTmp);

                if (nl) {
                    fr = f->mgTmp;
                    fl = nl;
                }
            }
        }
    }
    n = obw_bss_entry(f->ind, sizeof f->ind, fr, fl, dbm, chan, band);
    if (!n)
        return;
    f->nBss++;
    {
        const u8 *sb = NULL;
        int sl = obw_ssid(fr, fl, &sb);

        f->airAt = ObwMs();
        if (sl > 0 && sl <= 32 && f->wantTag && obw_net_tag(sb, (u32)sl) == f->wantTag)
            f->wantAt = f->airAt;
    }
    if (f->scanActive && band < 3 && f->scanFirst[band] == 0xffffffffu)
        f->scanFirst[band] = (u32)(ObwMs() - f->scanAt);
    if (f->nBss <= 6)
        ObwLog(f, "bss %02x:%02x:%02x:%02x:%02x:%02x %s channel %u band %u %d dBm, frame %u bytes", fr[0x10], fr[0x11], fr[0x12], fr[0x13], fr[0x14], fr[0x15],
               (fr[0] & 0xfc) == 0x80 ? "beacon" : "probe-rsp", chan, band, dbm, fl);
    if (f->adapter)
        ObwIndicate(f, WDI_INDICATION_BSS_ENTRY_LIST, f->portId, 0, STATUS_SUCCESS, f->ind, n);
}

/* everything the function has completed (under the lock): request acknowledgements, the cmd-response ring (a response for the waiting command, or an event),
 * the events ring, the management ring */
static VOID ObwPump(POBW_FDO f)
{
    const u8 *m;
    struct obw_cd cd;
    u32 len;
    u16 h;
    u8 b;

    if (!f->up)
        return;
    h = *ObwIdx(f, OBW_IDX_CR_HEAD, OBW_RQ);
    while (h < OBW_RING_N && h != f->rqCrTail) {
        KeMemoryBarrier();
        obw_cd(f->va + obw_cr_off(OBW_RQ) + f->rqCrTail * 16u, &cd);
        f->rqCrTail = obw_next(f->rqCrTail, OBW_RING_N);
        *ObwIdx(f, OBW_IDX_CR_TAIL, OBW_RQ) = f->rqCrTail;
        if (!obw_cd_ok(&cd))
            ObwLog(f, "request completion: status %02x ring %u tag %u len %u", cd.status, cd.ring, cd.tag, cd.len);
    }
    while ((m = ObwRxNext(f, &f->rs, &len, &b)) != NULL) {
        if (len >= OBW_ACI_HDR && m[0] == OBW_ACI_RSP && obw_g16(m + 0x12) != f->seq) { /* the answer to a command that was given up: not the waiting one's */
            f->nStale++;
            if (!f->settle)
                ObwLog(f, "a late response: cmd 0x%x seq %u status %u (the last command has seq %u): dropped", obw_g32(m + 0x14), obw_g16(m + 0x12), obw_g16(m + 0x0e), f->seq);
        } else if (len >= OBW_ACI_HDR && m[0] == OBW_ACI_RSP) {
            f->nRsp++;
            if (!f->rspGot) {
                RtlCopyMemory(f->rsp, m, len);
                f->rspLen = len;
                f->rspGot = TRUE;
            } else
                ObwLog(f, "a second response before the first was taken: cmd 0x%x seq %u", obw_g32(m + 0x14), obw_g16(m + 0x12));
        } else if (f->settle)
            f->nStale++;
        else if (len >= OBW_ACI_HDR && m[0] == OBW_ACI_EVT)
            ObwEvent(f, m, len, "cmd-response");
        else
            ObwLog(f, "cmd-response ring: a message of type %02x len %u", len ? m[0] : 0, len);
        ObwRxDone(f, &f->rs, b);
    }
    while ((m = ObwRxNext(f, &f->ev, &len, &b)) != NULL) {
        if (f->settle)
            f->nStale++;
        else
            ObwEvent(f, m, len, "events");
        ObwRxDone(f, &f->ev, b);
    }
    while ((m = ObwRxNext(f, &f->mg, &len, &b)) != NULL) {
        if (f->settle)
            f->nStale++;
        else
            ObwMgmt(f, m, len);
        ObwRxDone(f, &f->mg, b);
    }
}

/* one ACI command and its response (spec 2.3) under the lock, bounded 3 s; the wait is the interrupt's event and whatever else arrives is handled meanwhile.
 * The response is in f->rsp. */
static NTSTATUS ObwCmd(POBW_FDO f, const char *what, u32 cmd, const u8 *body, u32 blen, u32 *rlen, u32 *status)
{
    u16 i = f->rqHead;
    PUCHAR buf = f->va + OBW_CMD_BUF + (i & 3u) * OBW_CMD_SZ;
    ULONGLONG t0 = ObwMs();
    u32 n;

    *rlen = 0;
    *status = 0xffff;
    if (!f->up || ((f->fault || f->cmdLost >= OBW_LOST_CMDS) && !f->probing)) /* nobody waits 3 s for a firmware that is gone; the watchdog sees to it (ObwSupervise) */
        return STATUS_DEVICE_NOT_READY;
    ObwPump(f);
    f->lastCmd = cmd;
    if (++f->seq == 0)
        f->seq = 1;
    n = obw_aci_req(buf, cmd, f->seq, body, blen);
    if (!n)
        return STATUS_INVALID_PARAMETER;
    f->rspGot = FALSE;
    obw_td(f->va + obw_tr_off(OBW_RQ) + i * 16u, n, f->dev + OBW_CMD_BUF + (i & 3u) * OBW_CMD_SZ, i);
    f->rqHead = obw_next(i, OBW_RING_N);
    ObwKick(f, OBW_RQ, f->rqHead);
    for (;;) {
        ObwPump(f);
        if (f->rspGot) {
            *rlen = f->rspLen;
            *status = obw_g16(f->rsp + 0x0e);
            if (f->nRsp <= 80 || *status)
                ObwLog(f, "%s (0x%x): response after %llu ms: len %u status %u seq %u (sent %u) cmd 0x%x", what, cmd, ObwMs() - t0, f->rspLen, *status,
                       obw_g16(f->rsp + 0x12), f->seq, obw_g32(f->rsp + 0x14));
            if (cmd == 0x20000)
                RtlSecureZeroMemory(buf, n); /* the request held the PMK */
            f->cmdLost = 0;
            return STATUS_SUCCESS;
        }
        if (ObwMs() - t0 > 3000) {
            if (cmd == 0x20000)
                RtlSecureZeroMemory(buf, n);
            f->cmdLost++;
            ObwLog(f, "%s (0x%x): no response in 3 s (%u in a row); exec_stage %lu ipc_status %lu", what, cmd, f->cmdLost, ObwRd(f, OBW_R_EXEC_STAGE), ObwRd(f, OBW_R_IPC_STATUS));
            return STATUS_IO_TIMEOUT;
        }
        ObwSleep1(f);
    }
}

/* ---- the data rings (spec 1.8, 1.9, 3) ---- */
/* data-rx (rxLock held): every free buffer goes to the transfer ring while it has room; the tag of an out-of-order ring's transfer is the buffer */
static BOOLEAN ObwDrxPost(POBW_FDO f)
{
    u16 tail = *ObwIdx(f, OBW_IDX_TR_TAIL, OBW_ID_DRX_TR), h = f->drxHead;
    BOOLEAN any = FALSE;

    if (tail >= f->drxN)
        return FALSE;
    while (f->rxFreeN && obw_next(h, f->drxN) != tail) {
        u16 b = f->rxFree[--f->rxFreeN];

        obw_td(f->va + OBW_DRX_TR + h * 16u, OBW_DATA_SZ, f->dev + OBW_DRX_BUF + (u32)b * OBW_DATA_SZ, b);
        f->rxPosted[b] = 1;
        h = obw_next(h, f->drxN);
        any = TRUE;
    }
    if (any) {
        f->drxHead = h;
        KeMemoryBarrier();
        *ObwIdx(f, OBW_IDX_TR_HEAD, OBW_ID_DRX_TR) = h;
        KeMemoryBarrier();
        ObwWr(f, OBW_R_DB_RX, 1);
    }
    return any;
}

/* data-tx (txLock held): the completions of CR 76; TRUE: there were some. A completion of an in-order ring ends every transfer up to its tag. */
static BOOLEAN ObwDtxReap(POBW_FDO f)
{
    u16 h = *ObwIdx(f, OBW_IDX_CR_HEAD, OBW_SLOT_DTX_CR);
    struct obw_cd cd;
    BOOLEAN any = FALSE;

    if (!f->txCrOpen || h >= OBW_DTX_CRN)
        return FALSE;
    while (f->dtxCrTail != h) {
        OBW_DTX *r;
        u32 st;
        u16 at = f->dtxCrTail;
        char hx[3 * 32 + 4];

        KeMemoryBarrier();
        obw_cd(f->va + OBW_DTX_CR + f->dtxCrTail * 32u, &cd);
        f->dtxCrTail = obw_next(f->dtxCrTail, OBW_DTX_CRN);
        any = TRUE;
        {
            u32 k;

            for (r = NULL, k = 0; cd.ring && k < OBW_DTX_RINGS; k++)
                if (f->dtx[k].open && f->dtx[k].id == cd.ring)
                    r = &f->dtx[k];
        }
        if (!r || cd.tag >= OBW_DTX_N || (u16)((cd.tag - r->done) & (OBW_DTX_N - 1u)) >= (u16)((r->head - r->done) & (OBW_DTX_N - 1u)))
            continue; /* not a transfer in flight (a ring that was closed meanwhile) */
        st = cd.word & 0xffu;
        f->nTxDone++;
        if (f->nTxcLog < 8 || (f->nTxcLog < 120 && (st != f->lastTxSt || cd.ring != f->lastTxRing))) {
            f->lastTxSt = st;
            f->lastTxRing = cd.ring;
            f->nTxcLog++;
            ObwHex(hx, sizeof hx, f->va + OBW_DTX_CR + (u32)at * 32u, 32);
            ObwLog(f, "data-tx completion: ring %u tag %u status %02x len %u word 0x%08x, element %s", cd.ring, cd.tag, cd.status, cd.len, cd.word, hx);
        }
        if (!obw_cd_ok(&cd) || !(st == 0 || st == 1 || st == 0x83))
            f->nTxFail++;
        for (;;) {
            u16 t = r->done;

            if (f->txFreeN < OBW_DTX_BUFS)
                f->txFree[f->txFreeN++] = r->bufOf[t];
            r->done = obw_next(t, OBW_DTX_N);
            if (t == cd.tag)
                break;
        }
    }
    if (any) {
        *ObwIdx(f, OBW_IDX_CR_TAIL, OBW_SLOT_DTX_CR) = f->dtxCrTail;
        KeMemoryBarrier();
        ObwWr(f, OBW_R_DB_TX, 1);
    }
    return any;
}

/* at the start (under the lock): the data-rx pair with its buffers posted, and the data-tx completion ring. The transfer rings of data-tx belong to a link. again: it failed
 * before, and what the firmware may have open of it is closed first */
static NTSTATUS ObwDataOpen(POBW_FDO f, BOOLEAN again)
{
    static const u8 client[10] = {0};
    u8 m[0x40];
    NTSTATUS s;
    KIRQL irql;
    u32 i;

    if (again) {
        s = ObwMsg(f, "close data-tx CR 76", m, obw_ring_close(m, 4, OBW_ID_DTX_CR));
        if (s == STATUS_IO_TIMEOUT || s == STATUS_DEVICE_NOT_READY) /* no answer at all: each message would take its second, with Windows waiting */
            return s;
        (void)ObwMsg(f, "close data-rx TR 12", m, obw_ring_close(m, 3, OBW_ID_DRX_TR));
        (void)ObwMsg(f, "close data-rx CR 15", m, obw_ring_close(m, 4, OBW_ID_DRX_CR));
    }

    *ObwIdx(f, OBW_IDX_CR_HEAD, OBW_SLOT_DRX_CR) = 0;
    *ObwIdx(f, OBW_IDX_CR_TAIL, OBW_SLOT_DRX_CR) = 0;
    *ObwIdx(f, OBW_IDX_TR_HEAD, OBW_ID_DRX_TR) = 0;
    *ObwIdx(f, OBW_IDX_TR_TAIL, OBW_ID_DRX_TR) = 0;
    *ObwIdx(f, OBW_IDX_CR_HEAD, OBW_SLOT_DTX_CR) = 0;
    *ObwIdx(f, OBW_IDX_CR_TAIL, OBW_SLOT_DTX_CR) = 0;
    for (f->drxN = (u16)(f->tune & OBW_TUNE_RX_1024 ? 1024u : OBW_DRX_N);; f->drxN = 1024) {
        i = obw_data_cr_open(m, OBW_ID_DRX_CR, OBW_SLOT_DRX_CR, f->dev + OBW_DRX_CR, f->drxN, 12, 11, 8, client);
        if (f->rxModLen == 12)
            RtlCopyMemory(m + 0x1e, f->rxMod, 12);
        s = ObwMsg(f, "open data-rx CR 15", m, i);
        if (NT_SUCCESS(s)) {
            s = ObwMsg(f, "open data-rx TR 12", m, obw_data_tr_open(m, OBW_ID_DRX_TR, OBW_ID_DRX_TR, f->dev + OBW_DRX_TR, f->drxN, 12, 11, 0x0220, 8, 0, client));
            if (!NT_SUCCESS(s))
                (void)ObwMsg(f, "close data-rx CR 15", m, obw_ring_close(m, 4, OBW_ID_DRX_CR));
        }
        if (NT_SUCCESS(s) || f->drxN == 1024u)
            break;
        ObwLog(f, "data-rx rings of %u elements refused (0x%08x): 1024", f->drxN, s);
        *ObwIdx(f, OBW_IDX_CR_HEAD, OBW_SLOT_DRX_CR) = 0;
        *ObwIdx(f, OBW_IDX_CR_TAIL, OBW_SLOT_DRX_CR) = 0;
        *ObwIdx(f, OBW_IDX_TR_HEAD, OBW_ID_DRX_TR) = 0;
        *ObwIdx(f, OBW_IDX_TR_TAIL, OBW_ID_DRX_TR) = 0;
    }
    if (NT_SUCCESS(s)) {
        i = obw_data_cr_open(m, OBW_ID_DTX_CR, OBW_SLOT_DTX_CR, f->dev + OBW_DTX_CR, OBW_DTX_CRN, 0xffff, 18, 3, client);
        if (f->txModLen == 12)
            RtlCopyMemory(m + 0x1e, f->txMod, 12);
        s = ObwMsg(f, "open data-tx CR 76", m, i);
    }
    if (!NT_SUCCESS(s)) {
        ObwLog(f, "data rings: 0x%08x: no data path yet: the next connect tries again", s);
        return s;
    }
    KeAcquireSpinLock(&f->txLock, &irql);
    f->dtxCrTail = 0;
    f->txCrOpen = TRUE;
    KeReleaseSpinLock(&f->txLock, irql);
    KeAcquireSpinLock(&f->rxLock, &irql);
    for (i = 0; i < f->drxN; i++) {
        f->rxFree[i] = (u16)(f->drxN - 1u - i);
        f->rxPosted[i] = 0;
    }
    f->rxFreeN = f->drxN;
    f->rxBase[0] = f->rxBase[1] = ~0ull;
    f->drxHead = f->drxCrTail = 0;
    f->rxOpen = TRUE;
    ObwDrxPost(f);
    KeReleaseSpinLock(&f->rxLock, irql);
    ObwLog(f, "data rings: data-rx open with %u buffers posted, data-tx completion ring open", f->drxN - f->rxFreeN);
    return STATUS_SUCCESS;
}

/* opens one data-tx transfer ring; one the firmware still has open (a link that ended while it did not answer) is closed first */
static NTSTATUS ObwDtxRingOpen(POBW_FDO f, const char *what, const u8 *m, u32 n, u32 id)
{
    NTSTATUS s = ObwMsg(f, what, m, n);
    u8 c[4];

    if (NT_SUCCESS(s) || s == STATUS_IO_TIMEOUT || s == STATUS_DEVICE_NOT_READY)
        return s;
    (void)ObwMsg(f, "close it first", c, obw_ring_close(c, 3, id));
    return ObwMsg(f, what, m, n);
}

/* a link came up (under the lock): the data-tx transfer rings as macOS opens them for a station (spec 3.2): the group ring, and one unicast ring per access
 * category with the BSSID as its peer (client data: TID {0, 2, 4, 6}[AC], AC). The best-effort ring must open; without one of the others its frames go there. */
static NTSTATUS ObwDataTxOpen(POBW_FDO f)
{
    u8 m[0x40], client[10];
    NTSTATUS s;
    KIRQL irql;
    BOOLEAN opened[OBW_DTX_RINGS];
    u32 i, k, n, id0 = f->tune & OBW_TUNE_TX_EAPOL ? OBW_ID_DTX_EAPOL : OBW_ID_DTX_MC; /* the first ring: the group ring, or the eapol ring as an experiment */

    if (!f->dataOk)
        return STATUS_DEVICE_NOT_READY;
    if (f->txOpen) /* opened before AciConnect (Tune 0x800000) */
        return STATUS_SUCCESS;
    RtlZeroMemory(opened, sizeof opened);
    *ObwIdx(f, OBW_IDX_TR_HEAD, id0) = 0;
    *ObwIdx(f, OBW_IDX_TR_TAIL, id0) = 0;
    RtlZeroMemory(client, sizeof client);
    client[2] = (u8)(f->tune & OBW_TUNE_MC_BE ? 0 : 6);
    client[3] = (u8)(f->tune & OBW_TUNE_MC_BE ? 0 : 3);
    if (id0 == OBW_ID_DTX_MC)
        RtlFillMemory(client + 4, 6, 0xff); /* the eapol ring's peer is 00:00:00:00:00:00 (spec 3.2) */
    n = obw_data_tr_open(m, id0, id0, f->dev + OBW_DTX_TR, OBW_DTX_N, OBW_ID_DTX_CR, 18, f->trFlags, 3, 4, client);
    s = ObwDtxRingOpen(f, id0 == OBW_ID_DTX_MC ? "open data-tx TR 25 (group)" : "open eapol TR 24", m, n, id0);
    opened[0] = NT_SUCCESS(s);
    for (i = 0; NT_SUCCESS(s) && i < 4; i++) {
        u32 id = OBW_ID_DTX_UC + i;
        NTSTATUS so;

        *ObwIdx(f, OBW_IDX_TR_HEAD, id) = 0;
        *ObwIdx(f, OBW_IDX_TR_TAIL, id) = 0;
        RtlZeroMemory(client, sizeof client);
        client[2] = (u8)obw_ac_tid(i);
        client[3] = (u8)i;
        RtlCopyMemory(client + 4, f->conn.bssid, 6);
        if (!i && f->trClientLen >= 4)
            RtlCopyMemory(client, f->trClient, f->trClientLen == 10 ? 10 : 4);
        n = obw_data_tr_open(m, id, id, f->dev + OBW_DTX_TR + (1u + i) * OBW_DTX_N * 32u, OBW_DTX_N, OBW_ID_DTX_CR, 18, f->trFlags, 3, 4, client);
        for (k = 0; !i && k < f->trXorLen && k < n; k++)
            m[k] ^= f->trXor[k];
        if (!i)
            ObwDump(f, "open data-tx TR 26", m, n);
        so = ObwDtxRingOpen(f, i == 0 ? "open data-tx TR 26 (unicast, BE)" : i == 1 ? "open data-tx TR 27 (unicast, BK)" : i == 2 ? "open data-tx TR 28 (unicast, VI)" : "open data-tx TR 29 (unicast, VO)", m, n, id);
        opened[1 + i] = NT_SUCCESS(so);
        if (!i)
            s = so; /* the best-effort ring carries everything the others cannot */
        else if (!NT_SUCCESS(so))
            ObwLog(f, "data-tx ring %u did not open (0x%08x): its frames go on the best-effort ring", id, so);
        if (f->tune & OBW_TUNE_TX_ONE)
            break;
    }
    if (!NT_SUCCESS(s)) {
        if (opened[0])
            (void)ObwMsg(f, "close the first data-tx ring", m, obw_ring_close(m, 3, id0));
        ObwLog(f, "data-tx rings: 0x%08x", s);
        return s;
    }
    KeAcquireSpinLock(&f->txLock, &irql);
    ObwDtxReap(f);
    for (i = 0; i < OBW_DTX_RINGS; i++) {
        f->dtx[i].id = i ? OBW_ID_DTX_UC + i - 1 : id0;
        f->dtx[i].ac = i ? i - 1 : f->tune & OBW_TUNE_MC_BE ? 0u : 3u;
        f->dtx[i].head = f->dtx[i].done = 0;
        f->dtx[i].dirty = FALSE;
        f->dtx[i].open = opened[i];
    }
    for (i = 0; i < OBW_DTX_BUFS; i++)
        f->txFree[i] = (u16)i;
    f->txFreeN = OBW_DTX_BUFS;
    f->txOpen = TRUE;
    KeReleaseSpinLock(&f->txLock, irql);
    return STATUS_SUCCESS;
}

static VOID ObwDataTxClose(POBW_FDO f)
{
    u8 m[4];
    KIRQL irql;
    BOOLEAN was, opened[OBW_DTX_RINGS];
    u32 i;

    KeAcquireSpinLock(&f->txLock, &irql);
    was = f->txOpen;
    f->txOpen = FALSE;
    for (i = 0; i < OBW_DTX_RINGS; i++) {
        opened[i] = was && f->dtx[i].open;
        f->dtx[i].open = FALSE;
    }
    KeReleaseSpinLock(&f->txLock, irql);
    for (i = 0; i < OBW_DTX_RINGS; i++)
        if (opened[i] && f->fault) /* they are closed when the firmware answers again (ObwProbe) */
            f->staleRings |= 1u << i;
    if (!was || !f->up || f->fault)
        return;
    for (i = OBW_DTX_RINGS; i-- > 0;)
        if (opened[i])
            (void)ObwMsg(f, i ? "close a unicast data-tx ring" : "close the first data-tx ring", m, obw_ring_close(m, 3, f->dtx[i].id));
}

/* ---- the transport outside a device instance (obwlan_core.h, struct obw_keep) ---- */
static struct obw_keep *ObwKeep(POBW_FDO f) { return (struct obw_keep *)(f->va + OBW_KEEP); }

/* a new buffer: its record says that the firmware does not have it yet */
static VOID ObwKeepInit(POBW_FDO f)
{
    struct obw_keep *k = ObwKeep(f);

    RtlZeroMemory(k, OBW_KEEP_SZ);
    k->magic = OBW_KEEP_MAGIC;
    k->ver = OBW_KEEP_VER;
    k->total = OBW_TOTAL;
    k->va = (u64)(ULONG_PTR)f->va;
    k->pa = f->pa;
    k->dev = f->dev;
}

/* Where the buffer is, for the next device instance of this boot: REG_BINARY obwlan.Buffer of the volatile key HKLM\SYSTEM\CurrentControlSet\Control\OpenBoot
 * (gone with the boot, as the buffer is; outside the device's and the driver's own keys, which an uninstall of the device or of the package removes). The
 * buffer is never freed: the firmware uses it until the function is reset. */
typedef struct _OBW_KEEP_REC {
    u32 magic, ver;
    u64 va, pa;
    u32 total, pad;
} OBW_KEEP_REC;

static NTSTATUS ObwKeepKey(BOOLEAN create, WDFKEY *key)
{
    DECLARE_CONST_UNICODE_STRING(name, L"\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Control\\OpenBoot");

    return create ? WdfRegistryCreateKey(NULL, &name, KEY_READ | KEY_WRITE, REG_OPTION_VOLATILE, NULL, WDF_NO_OBJECT_ATTRIBUTES, key)
                  : WdfRegistryOpenKey(NULL, &name, KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, key);
}

static VOID ObwKeepRecord(POBW_FDO f)
{
    DECLARE_CONST_UNICODE_STRING(val, L"obwlan.Buffer");
    OBW_KEEP_REC r;
    WDFKEY key;
    NTSTATUS st;

    RtlZeroMemory(&r, sizeof r);
    r.magic = OBW_KEEP_MAGIC;
    r.ver = OBW_KEEP_VER;
    r.va = (u64)(ULONG_PTR)f->va;
    r.pa = f->pa;
    r.total = OBW_TOTAL;
    st = ObwKeepKey(TRUE, &key);
    if (NT_SUCCESS(st)) {
        st = WdfRegistryAssignValue(key, &val, REG_BINARY, sizeof r, &r);
        WdfRegistryClose(key);
    }
    if (!NT_SUCCESS(st))
        ObwLog(f, "the buffer's address is not kept (0x%08x): a device restart will need a reboot", st);
}

#ifndef OBW_KVA_OK /* a kernel address; the host simulation (tests/obwlan_host/test_sim.cpp) runs this file outside the kernel */
#define OBW_KVA_OK(va) (((va) >> 48) == 0xffffu)
#endif
/* the buffer an earlier device instance of this boot left: taken only when the address is mapped kernel memory at the recorded physical address and carries
 * its own record */
static BOOLEAN ObwKeepFind(POBW_FDO f)
{
    DECLARE_CONST_UNICODE_STRING(val, L"obwlan.Buffer");
    OBW_KEEP_REC r;
    WDFKEY key;
    ULONG len = 0, type = 0;
    NTSTATUS st;
    PUCHAR va;
    const struct obw_keep *k;

    if (!NT_SUCCESS(ObwKeepKey(FALSE, &key)))
        return FALSE;
    st = WdfRegistryQueryValue(key, &val, sizeof r, &r, &len, &type);
    WdfRegistryClose(key);
    if (!NT_SUCCESS(st) || len != sizeof r || type != REG_BINARY || r.magic != OBW_KEEP_MAGIC)
        return FALSE;
    va = (PUCHAR)(ULONG_PTR)r.va;
    if (r.ver != OBW_KEEP_VER || r.total != OBW_TOTAL || !OBW_KVA_OK(r.va) || (r.va & (PAGE_SIZE - 1)) || !MmIsAddressValid(va) || !MmIsAddressValid(va + OBW_KEEP) ||
        (u64)MmGetPhysicalAddress(va).QuadPart != r.pa || (u64)MmGetPhysicalAddress(va + OBW_KEEP).QuadPart != r.pa + OBW_KEEP) {
        ObwLog(f, "a kept buffer is recorded (version %u, 0x%x bytes) and is not this build's or not there: not used", r.ver, r.total);
        return FALSE;
    }
    k = (const struct obw_keep *)(va + OBW_KEEP);
    if (k->magic != OBW_KEEP_MAGIC || k->ver != OBW_KEEP_VER || k->total != OBW_TOTAL || k->va != r.va || k->pa != r.pa || k->dev != r.pa - f->dmaOffset) {
        ObwLog(f, "the kept buffer does not carry its record: not used");
        return FALSE;
    }
    f->va = va;
    f->pa = r.pa;
    f->dev = k->dev;
    return TRUE;
}

/* What the supervision keeps for the next device instance of this boot, next to the buffer's address: the boot's number, the restarts so far, the counts of the ring */
#define OBW_SUP_MAGIC 0x5057424fu /* "OBWP" */
#define OBW_SUP_F_IFACE 1u /* the firmware's interface was left down */
#define OBW_SUP_F_RESET 2u /* the next instance resets the chip's function first */
typedef struct _OBW_SUP_REC {
    u32 magic, ver, boot, devs, flags, nTaskFail, nAsk, nFlap;
    u64 devAt;
} OBW_SUP_REC;

static VOID ObwSupSave(POBW_FDO f, BOOLEAN reset)
{
    DECLARE_CONST_UNICODE_STRING(val, L"obwlan.Sup");
    OBW_SUP_REC r;
    WDFKEY key;

    RtlZeroMemory(&r, sizeof r);
    r.magic = OBW_SUP_MAGIC;
    r.ver = 1;
    r.boot = f->bootNo;
    r.devs = f->devs;
    r.devAt = f->devAt;
    if (f->va) {
        obw_p32(f->va + OBW_KEEP_WANT, OBW_KEEP_WANT_MAGIC);
        obw_p32(f->va + OBW_KEEP_WANT + 4, f->wantTag);
    }
    r.nTaskFail = f->nTaskFail; /* the ring's lines stay few over a night of restarts */
    r.nAsk = f->nAsk;
    r.nFlap = f->nFlap;
    r.flags = (f->ifaceDown ? OBW_SUP_F_IFACE : 0u) | (reset ? OBW_SUP_F_RESET : 0u);
    if (NT_SUCCESS(ObwKeepKey(TRUE, &key))) {
        (void)WdfRegistryAssignValue(key, &val, REG_BINARY, sizeof r, &r);
        WdfRegistryClose(key);
    }
}

/* returns whether the last instance asked for a reset of the chip's function. Without a record this is the boot's first instance: the boot gets the next number */
static BOOLEAN ObwSupLoad(POBW_FDO f)
{
    DECLARE_CONST_UNICODE_STRING(val, L"obwlan.Sup");
    DECLARE_CONST_UNICODE_STRING(logName, L"\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Control\\OpenBootLog");
    DECLARE_CONST_UNICODE_STRING(bootName, L"obwlan.Boot");
    OBW_SUP_REC r;
    WDFKEY key;
    ULONG len = 0, type = 0, v = 0;
    NTSTATUS st = STATUS_NOT_FOUND;

    RtlZeroMemory(&r, sizeof r);
    if (NT_SUCCESS(ObwKeepKey(FALSE, &key))) {
        st = WdfRegistryQueryValue(key, &val, sizeof r, &r, &len, &type);
        WdfRegistryClose(key);
    }
    if (NT_SUCCESS(st) && len == sizeof r && type == REG_BINARY && r.magic == OBW_SUP_MAGIC && r.ver == 1) {
        f->bootNo = r.boot;
        f->devs = r.devs;
        f->devAt = r.devAt;
        f->nTaskFail = r.nTaskFail;
        f->nAsk = r.nAsk;
        f->nFlap = r.nFlap;
        f->ifaceDown = (r.flags & OBW_SUP_F_IFACE) != 0;
        return (r.flags & OBW_SUP_F_RESET) != 0;
    }
    if (NT_SUCCESS(WdfRegistryOpenKey(NULL, &logName, KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        (void)WdfRegistryQueryULong(key, &bootName, &v);
        WdfRegistryClose(key);
    }
    f->bootNo = v + 1;
    ObwSupSave(f, FALSE);
    return FALSE;
}

/* The device instance goes (release hardware, under the lock; the link is left and the timers are stopped since D0 exit): the data-tx rings are closed and the
 * state of every ring that stays open goes into the buffer's record. Nothing is said to the firmware: its interface stays started and idle. */
static VOID ObwPark(POBW_FDO f)
{
    struct obw_keep *k;
    ULONG ex, ipc;
    KIRQL irql;
    u32 i;

    if (!f->va || !f->bar || !f->attached)
        return;
    f->attached = FALSE;
    k = ObwKeep(f);
    ex = ObwRd(f, OBW_R_EXEC_STAGE);
    ipc = ex == OBW_EXEC_OS ? ObwRd(f, OBW_R_IPC_STATUS) : 0xff;
    if (ex != OBW_EXEC_OS || ipc != 2) {
        ObwRingDev(f, OBW_RE_STAGE, ex, ipc, 0);
        ObwLog(f, "the transport is not parked: exec_stage %lu ipc_status %lu (the function needs a reset)", ex, ipc);
        return;
    }
    if (f->up)
        ObwDataTxClose(f);
    k->mtrHead = f->mtrHead;
    k->mcrTail = f->mcrTail;
    k->rqHead = f->rqHead;
    k->rqCrTail = f->rqCrTail;
    k->seq = f->seq;
    for (i = 0; i < 3; i++) {
        const OBW_RX *r = i == 0 ? &f->rs : i == 1 ? &f->ev : &f->mg;

        k->rx[i].head = r->head;
        k->rx[i].crTail = r->crTail;
        RtlCopyMemory(k->rx[i].bufOf, r->bufOf, sizeof r->bufOf);
    }
    KeAcquireSpinLock(&f->txLock, &irql); /* no queue callback is inside the rings after these two blocks */
    k->dtxCrTail = f->dtxCrTail;
    f->txOpen = f->txCrOpen = FALSE;
    KeReleaseSpinLock(&f->txLock, irql);
    KeAcquireSpinLock(&f->rxLock, &irql);
    f->rxOpen = FALSE;
    k->dataOk = f->dataOk;
    k->drxN = f->drxN;
    k->drxHead = f->drxHead;
    k->drxCrTail = f->drxCrTail;
    k->rxFreeN = f->rxFreeN;
    RtlCopyMemory(k->rxFree, f->rxFree, sizeof k->rxFree);
    RtlCopyMemory(k->rxPosted, f->rxPosted, sizeof k->rxPosted);
    KeReleaseSpinLock(&f->rxLock, irql);
    k->parks++;
    KeMemoryBarrier();
    k->state = OBW_KEEP_PARKED;
    ObwLog(f, "transport parked (%u): mtr %u mcr %u, request %u/%u, response %u/%u, events %u/%u, management %u/%u, data-rx %u/%u with %u of %u buffers at the module", k->parks,
           k->mtrHead, k->mcrTail, k->rqHead, k->rqCrTail, k->rx[0].head, k->rx[0].crTail, k->rx[1].head, k->rx[1].crTail, k->rx[2].head, k->rx[2].crTail, k->drxHead, k->drxCrTail,
           k->dataOk ? k->drxN - k->rxFreeN : 0, k->dataOk ? k->drxN : 0);
}

/* A parked transport is taken over (under the lock; obw_keep_check passed): the rings go on from the record. Completions the module left meanwhile on the MCR
 * and on the data rings are dropped (their receive buffers go back to the module); what waits in the control rings is dropped by the pump while f->settle. */
static VOID ObwAdopt(POBW_FDO f)
{
    static const struct { u32 id, off, sz; } rx[3] = {{OBW_RS, OBW_RSP_BUF, OBW_RSP_SZ}, {OBW_EV, OBW_EVT_BUF, OBW_EVT_SZ}, {OBW_MG, OBW_MGT_BUF, OBW_MGT_SZ}};
    struct obw_keep *k = ObwKeep(f);
    KIRQL irql;
    u32 i, nMcr = 0, nRx = 0, nTx = 0;
    u16 h;

    k->state = OBW_KEEP_LIVE;
    KeMemoryBarrier();
    f->mtrHead = k->mtrHead;
    f->mcrTail = k->mcrTail;
    f->rqHead = k->rqHead;
    f->rqCrTail = k->rqCrTail;
    f->seq = k->seq;
    for (i = 0; i < 3; i++) {
        OBW_RX *r = i == 0 ? &f->rs : i == 1 ? &f->ev : &f->mg;

        r->id = rx[i].id;
        r->bufOff = rx[i].off;
        r->bufSz = rx[i].sz;
        r->head = k->rx[i].head;
        r->crTail = k->rx[i].crTail;
        RtlCopyMemory(r->bufOf, k->rx[i].bufOf, sizeof r->bufOf);
    }
    h = *ObwIdx(f, OBW_IDX_CR_HEAD, 0);
    while (h < OBW_MSG_N && f->mcrTail != h) { /* module events on the MCR: no message of this instance is in flight */
        f->mcrTail = obw_next(f->mcrTail, OBW_MSG_N);
        nMcr++;
    }
    *ObwIdx(f, OBW_IDX_CR_TAIL, 0) = f->mcrTail;
    f->dataOk = k->dataOk != 0;
    if (f->dataOk) {
        KeAcquireSpinLock(&f->txLock, &irql);
        h = *ObwIdx(f, OBW_IDX_CR_HEAD, OBW_SLOT_DTX_CR);
        if (h < OBW_DTX_CRN) {
            nTx = (u32)(h - k->dtxCrTail) & (OBW_DTX_CRN - 1u);
            f->dtxCrTail = h; /* completions of rings that are closed */
        } else
            f->dtxCrTail = k->dtxCrTail;
        *ObwIdx(f, OBW_IDX_CR_TAIL, OBW_SLOT_DTX_CR) = f->dtxCrTail;
        f->txCrOpen = TRUE;
        if (nTx) {
            KeMemoryBarrier();
            ObwWr(f, OBW_R_DB_TX, 1);
        }
        KeReleaseSpinLock(&f->txLock, irql);
        KeAcquireSpinLock(&f->rxLock, &irql);
        f->drxN = k->drxN;
        f->drxHead = k->drxHead;
        f->drxCrTail = k->drxCrTail;
        f->rxFreeN = k->rxFreeN;
        RtlCopyMemory(f->rxFree, k->rxFree, sizeof f->rxFree);
        RtlCopyMemory(f->rxPosted, k->rxPosted, sizeof f->rxPosted);
        h = *ObwIdx(f, OBW_IDX_CR_HEAD, OBW_SLOT_DRX_CR);
        while (h < f->drxN && f->drxCrTail != h) { /* frames of the link the last instance left */
            struct obw_cd cd;

            KeMemoryBarrier();
            obw_cd(f->va + OBW_DRX_CR + f->drxCrTail * 32u, &cd);
            f->drxCrTail = obw_next(f->drxCrTail, f->drxN);
            if (cd.ring == OBW_ID_DRX_TR && cd.tag < f->drxN && f->rxPosted[cd.tag] && f->rxFreeN < f->drxN) {
                f->rxPosted[cd.tag] = 0;
                f->rxFree[f->rxFreeN++] = cd.tag;
            }
            nRx++;
        }
        *ObwIdx(f, OBW_IDX_CR_TAIL, OBW_SLOT_DRX_CR) = f->drxCrTail;
        f->rxBase[0] = f->rxBase[1] = ~0ull;
        f->rxOpen = TRUE;
        if (!ObwDrxPost(f) && nRx) {
            KeMemoryBarrier();
            ObwWr(f, OBW_R_DB_RX, 1);
        }
        KeReleaseSpinLock(&f->rxLock, irql);
    }
    f->nStale = 0;
    f->settle = TRUE;
    f->up = TRUE;
    f->attached = TRUE;
    ObwLog(f, "start: the running transport is taken over (parked %u time(s)): mtr %u mcr %u, request %u/%u; dropped: %u on the MCR, %u data-rx, %u data-tx completions; data rings %s",
           k->parks, f->mtrHead, f->mcrTail, f->rqHead, f->rqCrTail, nMcr, nRx, nTx, f->dataOk ? "open" : "not open");
}

/* the firmware's station interface gets the machine's address and starts */
static NTSTATUS ObwIfaceUp(POBW_FDO f)
{
    static const u8 startif[5] = {0, 0x0b, 0, 0, 0};
    u8 body[6];
    u32 rl, st;
    NTSTATUS s;

    RtlCopyMemory(body, f->mac, 6);
    body[0] &= 0xfc;
    s = ObwCmd(f, "AciConfigureInterface", 0x0001, body, 6, &rl, &st);
    if (NT_SUCCESS(s) && !st)
        s = ObwCmd(f, "AciStartInterface", 0x0002, f->startIfLen ? f->startIf : startif, f->startIfLen ? f->startIfLen : sizeof startif, &rl, &st);
    if (st == 322) /* it is started: an earlier try got that far */
        st = 0;
    f->ifaceDown = !NT_SUCCESS(s) || st;
    return NT_SUCCESS(s) && st ? STATUS_DEVICE_PROTOCOL_ERROR : s;
}

/* the regulatory country (spec 2.5): REG_SZ Country of the device key, "US" without one (the maintainer's setting; Windows gives a driver none). Only with a country
 * do scans probe actively and does the firmware use that country's channel set. */
static VOID ObwCountry(POBW_FDO f)
{
    u8 body[3] = {(u8)f->country[0], (u8)f->country[1], 1};
    u32 rl, st;

    f->active = NT_SUCCESS(ObwCmd(f, "AciSetRegDomainCountry", 0x0009, body, 3, &rl, &st)) && st == 0 && !(f->tune & OBW_TUNE_PASSIVE);
}

/* Without a link: the firmware's station interface is stopped, configured and started again (spec 2.4: macOS does this whenever the address changes), which clears what
 * the firmware remembers of networks, and the country is set again. TRUE: it is up. */
static BOOLEAN ObwIfaceRestart(POBW_FDO f)
{
    static const u8 stop[5] = {0, 0, 0, 0, 0};
    u32 rl, st = 0xffff;
    NTSTATUS s;

    f->ifaceDown = TRUE; /* until it is up again, whoever finds it */
    ObwSupSave(f, FALSE);
    s = ObwCmd(f, "AciStopInterface", 0x0003, stop, sizeof stop, &rl, &st);
    f->leaveEnd = 0;
    if (NT_SUCCESS(s))
        s = ObwIfaceUp(f);
    if (NT_SUCCESS(s))
        ObwCountry(f);
    ObwLog(f, "the firmware's interface was restarted: stop status %u, then 0x%08x", st, s);
    ObwSupSave(f, FALSE);
    return NT_SUCCESS(s);
}

/* The reset of the chip's Wi-Fi function, which only EL2 can do (Windows sees neither its PCIe capability nor the words 0xf80.. the reset needs): the vendor
 * capability's flags bit 1 says that it is offered, the dword at +0x18 takes the request and shows its state (wlan_vcfg.h). TRUE: the function is fresh (exec_stage 2,
 * ipc_status 0); every address it had is gone, the buffer may be used for a cold start. Bounded; polled, because nothing raises an interrupt here. */
static BOOLEAN ObwChipReset(POBW_FDO f)
{
    BUS_INTERFACE_STANDARD bus;
    u8 c[4];
    ULONGLONG t0 = ObwMs();
    u32 v = 0, n0;
    ULONG ex, ipc;
    LARGE_INTEGER t;

    if (!f->resetOffer || !NT_SUCCESS(WdfFdoQueryForInterface(f->device, &GUID_BUS_INTERFACE_STANDARD, (PINTERFACE)&bus, sizeof bus, 1, NULL)))
        return FALSE;
    (void)bus.GetBusData(bus.Context, PCI_WHICHSPACE_CONFIG, c, OBW_CAP + OBW_CAP_CTL, 4);
    n0 = obw_g32(c) >> 8;
    f->up = f->attached = f->dataOk = FALSE;
    obw_p32(c, OBW_CAP_CTL_RESET);
    (void)bus.SetBusData(bus.Context, PCI_WHICHSPACE_CONFIG, c, OBW_CAP + OBW_CAP_CTL, 4);
    t.QuadPart = -100000; /* 10 ms */
    do {
        (void)KeDelayExecutionThread(KernelMode, FALSE, &t);
        (void)bus.GetBusData(bus.Context, PCI_WHICHSPACE_CONFIG, c, OBW_CAP + OBW_CAP_CTL, 4);
        v = obw_g32(c);
    } while (((v & 0xffu) == OBW_CAP_CTL_BUSY || v >> 8 == n0) && ObwMs() - t0 < OBW_CAP_CTL_MS);
    bus.InterfaceDereference(bus.Context);
    f->barDead = (v & 0xffu) != OBW_CAP_CTL_DONE || v >> 8 == n0;
    ex = f->barDead ? 0xff : ObwRd(f, OBW_R_EXEC_STAGE);
    ipc = ex == OBW_EXEC_OS ? ObwRd(f, OBW_R_IPC_STATUS) : 0xff;
    ObwLog(f, "chip reset: EL2 says 0x%x after %llu ms; exec_stage %lu ipc_status %lu", v, ObwMs() - t0, ex, ipc);
    ObwRingDev(f, OBW_RE_RESET, v & 0xffu, ex, ipc);
    return ex == OBW_EXEC_OS && ipc == 0;
}

/* The start (under the lock; polled: the interrupt is connected later). A fresh function (ipc_status 0): main-stage start, the control rings, and the commands
 * that bring the station interface up. A function whose transport an earlier device instance left running and parked (ipc_status 2, a device restart: disable /
 * enable, a driver update, a change on the Advanced page): the transport is taken over as it is; the interface is still configured and started, so only the
 * country and the channel queries are sent again. Anything else (a transport nobody parked, exec_stage 3) needs the function's reset (ObwStart). */
static NTSTATUS ObwStartCmds(POBW_FDO f, u32 mode);
static NTSTATUS ObwStart1(POBW_FDO f, u32 *how)
{
    struct obw_keep *k = ObwKeep(f);
    u8 m[OBW_TR_OPEN_LEN];
    u32 id, ex, ipc, chk, mode;
    NTSTATUS s;

    ex = ObwRd(f, OBW_R_EXEC_STAGE);
    ipc = ex == OBW_EXEC_OS ? ObwRd(f, OBW_R_IPC_STATUS) : 0xff;
    chk = obw_keep_check(k, f->va);
    mode = obw_start_mode(ex, ipc, chk);
    ObwLog(f, "start: exec_stage %lu ipc_status %lu; the buffer's record: state %u, check %u: %s", ex, ipc, k->state, chk,
           mode == OBW_START_COLD ? "main-stage start" : mode == OBW_START_WARM ? "the transport is taken over" : "no start (the function needs a reset)");
    *how = mode;
    if (mode == OBW_START_NONE)
        return STATUS_DEVICE_NOT_READY;
    if (!f->macOk) {
        ObwLog(f, "no Wi-Fi address from the vendor capability");
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (mode == OBW_START_WARM)
        ObwAdopt(f);
    else {
        k->state = OBW_KEEP_IDLE;
        RtlZeroMemory(f->va, OBW_KEEP);
        obw_ctx(f->va, f->dev);
        if (f->tune & OBW_TUNE_NOSCRATCH)
            RtlZeroMemory(f->va + 0x58, 12);
        obw_p32(f->va + OBW_PERIPH, 2);
        obw_p32(f->va + OBW_PERIPH + 4, 2);
        f->mtrHead = f->mcrTail = f->rqHead = f->rqCrTail = 0;
        k->state = OBW_KEEP_LIVE; /* from here the firmware has the buffer */
        KeMemoryBarrier();
        ObwWr(f, OBW_R_IPC_CONTROL, 1);
        if (!ObwWaitStatus(f, "control 1", 1, 2000))
            return STATUS_IO_TIMEOUT;
        ObwWr(f, OBW_R_WIN_LO, 0);
        ObwWr(f, OBW_R_WIN_HI, f->tune & OBW_TUNE_WIN0 ? 0 : (ULONG)(f->dev >> 32));
        ObwWr(f, OBW_R_WIN_SIZE, 0xffffffff);
        ObwWr(f, OBW_R_CTX_LO, (ULONG)f->dev);
        ObwWr(f, OBW_R_CTX_HI, (ULONG)(f->dev >> 32));
        ObwWr(f, OBW_R_IPC_CONTROL, 2);
        if (!ObwWaitStatus(f, "control 2", 2, 2000))
            return STATUS_IO_TIMEOUT;
        for (id = OBW_RQ; id <= OBW_MG; id++) {
            char what[24];

            (void)RtlStringCbPrintfA(what, sizeof what, "open CR %u", id);
            obw_cr_open(m, id, f->dev + obw_cr_off(id), OBW_RING_N);
            s = ObwMsg(f, what, m, OBW_CR_OPEN_LEN);
            if (!NT_SUCCESS(s))
                return s;
            (void)RtlStringCbPrintfA(what, sizeof what, "open TR %u", id);
            obw_tr_open(m, id, f->dev + obw_tr_off(id), OBW_RING_N);
            s = ObwMsg(f, what, m, OBW_TR_OPEN_LEN);
            if (!NT_SUCCESS(s))
                return s;
        }
        ObwRxInit(f, &f->ev, OBW_EV, OBW_EVT_BUF, OBW_EVT_SZ);
        ObwRxInit(f, &f->mg, OBW_MG, OBW_MGT_BUF, OBW_MGT_SZ);
        ObwRxInit(f, &f->rs, OBW_RS, OBW_RSP_BUF, OBW_RSP_SZ);
        f->up = TRUE;
        f->attached = TRUE;
    }
    /* nobody starts the device again after a failed start (problem code 10): the commands get three tries */
    for (id = 1;; id++) {
        s = ObwStartCmds(f, mode);
        if (NT_SUCCESS(s) || id == 3 || ObwStage(f) != OBW_EXEC_OS)
            return s;
        ObwLog(f, "start: try %u of 3 failed (0x%08x)", id, s);
        f->cmdLost = 0;
    }
}

/* the commands of a start, on a transport that runs */
static NTSTATUS ObwStartCmds(POBW_FDO f, u32 mode)
{
    static const u8 policy[14] = {0x54, 0x01, 0x0a, 0x00, 8, 0, 0, 0, 0xff, 0xff, 0xff, 0xff, 1, 1};
    static const u8 one[1] = {1};
    u32 rl, st;
    NTSTATUS s;

    s = ObwCmd(f, "AciGetVersion", 0x0000, NULL, 0, &rl, &st);
    if (!NT_SUCCESS(s) || st || rl < 0xa8)
        return NT_SUCCESS(s) ? STATUS_DEVICE_PROTOCOL_ERROR : s;
    f->rsp[0x47] = f->rsp[0x6f] = f->rsp[0xa7] = 0;
    ObwLog(f, "chip 0x%x api %u.%u fw \"%s\" phy \"%s\" core \"%s\"", obw_g32(f->rsp + 0x18), obw_g16(f->rsp + 0x1c), obw_g16(f->rsp + 0x1e), (char *)f->rsp + 0x20,
           (char *)f->rsp + 0x48, (char *)f->rsp + 0x80);
    (void)RtlStringCbCopyA(f->fwVersion, sizeof f->fwVersion, (char *)f->rsp + 0x20);
    if (mode == OBW_START_COLD)
        (void)ObwCmd(f, "AciSetHostRatePolicy", 0x0034, policy, sizeof policy, &rl, &st);
    if (mode == OBW_START_COLD || f->ifaceDown) { /* ifaceDown: the last instance could not start the interface again */
        s = ObwIfaceUp(f);
        if (!NT_SUCCESS(s))
            return s;
    }
    ObwCountry(f);
    s = ObwCmd(f, "AciGetHwSupportedChannels", 0x0013, one, 1, &rl, &st);
    if (!NT_SUCCESS(s) || st)
        return NT_SUCCESS(s) ? STATUS_DEVICE_PROTOCOL_ERROR : s;
    f->nHwCh = obw_hw_channels(f->rsp, rl, f->hwCh, OBW_HW_CH);
    ObwLog(f, "hardware channels: %u entries, %u of 20 MHz (6 GHz: the preferred scanning channels)", rl > OBW_ACI_HDR ? f->rsp[OBW_ACI_HDR] : 0, f->nHwCh);
    if (NT_SUCCESS(ObwCmd(f, "AciGetCurrentCountrySupportedChannels", 0x002f, one, 1, &rl, &st)) && st == 0) {
        u8 cc[OBW_HW_CH][2];
        u32 n = obw_hw_channels(f->rsp, rl, cc, OBW_HW_CH), k6, n6 = 0;

        for (k6 = 0; k6 < n; k6++)
            n6 += cc[k6][1] == 2;
        ObwLog(f, "country channels: %u entries, %u of 20 MHz, %u of them 6 GHz", rl > OBW_ACI_HDR ? f->rsp[OBW_ACI_HDR] : 0, n, n6);
        ObwDump(f, "country channels", f->rsp + OBW_ACI_HDR, rl - OBW_ACI_HDR < 0x100 ? rl - OBW_ACI_HDR : 0x100);
        if (n) {
            RtlCopyMemory(f->hwCh, cc, sizeof cc);
            f->nHwCh = n;
        }
    }
    if (NT_SUCCESS(ObwCmd(f, "AciGetRegDomainCountry", 0x000a, NULL, 0, &rl, &st)) && rl >= OBW_ACI_HDR + 2)
        ObwLog(f, "country \"%c%c\", scans %s", f->rsp[0x18], f->rsp[0x19], f->active ? "active" : "passive");
    if (!f->dataOk) /* a cold start, or an instance before this one could not open them */
        f->dataOk = NT_SUCCESS(ObwDataOpen(f, mode != OBW_START_COLD));
    if (mode != OBW_START_COLD) {
        /* the notes the dropped events could have left are cleared with them */
        ObwLog(f, "start: %lu message(s) the last device instance left in the control rings were dropped", f->nStale);
        f->settle = FALSE;
        f->evConn = f->ev4way = f->evLoss = f->evDisc = FALSE;
    }
    f->radioOn = TRUE;
    return f->nHwCh ? STATUS_SUCCESS : STATUS_DEVICE_PROTOCOL_ERROR;
}

/* the start, and when it fails or cannot be tried (or the last instance asked for it) and EL2 offers the function's reset: a reset and one more start, from cold */
static NTSTATUS ObwStart(POBW_FDO f, BOOLEAN reset)
{
    u32 how = OBW_START_NONE;
    NTSTATUS s = STATUS_DEVICE_NOT_READY;

    f->fault = f->probing = FALSE;
    f->cmdLost = 0;
    if (f->barDead) /* since an earlier instance: only another reset can help */
        reset = TRUE;
    if (!reset || !f->resetOffer)
        s = ObwStart1(f, &how);
    if ((!NT_SUCCESS(s) || !f->dataOk) && f->resetOffer) {
        if (!reset)
            ObwRingDev(f, OBW_RE_STARTFAIL, (u32)s, how, 0);
        f->settle = FALSE;
        f->cmdLost = 0;
        if (ObwChipReset(f)) {
            f->ifaceDown = FALSE;
            ObwKeepInit(f);
            s = ObwStart1(f, &how);
        } else if (NT_SUCCESS(s))
            s = STATUS_DEVICE_NOT_READY;
    }
    if (NT_SUCCESS(s))
        ObwRingDev(f, OBW_RE_START, OBW_VERSION_DEC, how, f->devs);
    else {
        ObwLog(f, "start failed (0x%08x) and %s: the machine has to be rebooted", s, f->resetOffer ? "the function's reset did not help" : "EL2 offers no reset of the function");
        ObwRing(f, OBW_RE_STARTFAIL, (u32)s, f->barDead ? 0xffu : ObwRd(f, OBW_R_EXEC_STAGE), f->barDead ? 0xffu : ObwRd(f, OBW_R_IPC_STATUS), FALSE);
    }
    return s;
}

/* RawSeq changed: RawCmd = u32 command id + body; the response goes to RawRsp */
/* one REG_BINARY experiment value of the device key: its bytes and length (0 without the value); a change is logged */
static VOID ObwKnob(POBW_FDO f, WDFKEY key, PCWSTR name, u8 *dst, ULONG cap, ULONG *len)
{
    UNICODE_STRING n;
    u8 tmp[64];
    ULONG got = 0, type = 0;
    char hx[3 * 64 + 4];

    RtlInitUnicodeString(&n, name);
    if (!NT_SUCCESS(WdfRegistryQueryValue(key, &n, sizeof tmp, tmp, &got, &type)) || type != REG_BINARY || got > cap)
        got = 0;
    if (got == *len && RtlCompareMemory(tmp, dst, got) == got)
        return;
    RtlZeroMemory(dst, cap);
    RtlCopyMemory(dst, tmp, got);
    *len = got;
    ObwHex(hx, sizeof hx, dst, got);
    ObwLog(f, "knob %ws: %lu bytes %s", name, got, hx);
}

/* the experiment values of the device key, read at the start and every second. Mld: the value of connect TLV 0x0178 (up to 14 bytes, the rest stays).
 * ConnTlv: raw TLVs appended to AciConnect. TxFoot: 16 bytes ORed into every transfer footer. TrClient: bytes 0..3 (and 4..9, the peer, when 10 are given) of
 * the unicast data-tx ring's client data. TrXor: bytes XORed into the unicast ring's open message. TrFlags: field 0x1e of the data-tx ring open messages.
 * StartIf: the body of AciStartInterface (at the start only). PreConn / PostUp: one raw command (u32 id, body) before AciConnect / when the link is up. */
static VOID ObwKnobs(POBW_FDO f, WDFKEY key)
{
    DECLARE_CONST_UNICODE_STRING(flName, L"TrFlags");
    ULONG t = 0;

    if (!OBW_DEBUG_KNOBS)
        return;
    ObwKnob(f, key, L"Mld", f->mld, sizeof f->mld, &f->mldLen);
    ObwKnob(f, key, L"ConnCh", f->connCh, sizeof f->connCh, &f->connChLen); /* the join candidate's AciChannel {center channel, band, width byte, flags} as given */
    ObwKnob(f, key, L"ConnTlv", f->connTlv, sizeof f->connTlv, &f->connTlvLen);
    ObwKnob(f, key, L"TxFoot", f->txFoot, sizeof f->txFoot, &f->txFootLen);
    ObwKnob(f, key, L"TrClient", f->trClient, sizeof f->trClient, &f->trClientLen);
    ObwKnob(f, key, L"TrXor", f->trXor, sizeof f->trXor, &f->trXorLen);
    ObwKnob(f, key, L"StartIf", f->startIf, sizeof f->startIf, &f->startIfLen);
    ObwKnob(f, key, L"PreConn", f->preConn, sizeof f->preConn, &f->preConnLen);
    ObwKnob(f, key, L"PostUp", f->postUp, sizeof f->postUp, &f->postUpLen);
    ObwKnob(f, key, L"RxMod", f->rxMod, sizeof f->rxMod, &f->rxModLen); /* bytes 0x1e..0x29 of the data-rx completion ring's open message: moderation and accumulation (read at the start) */
    ObwKnob(f, key, L"TxMod", f->txMod, sizeof f->txMod, &f->txModLen); /* the same for the data-tx completion ring */
    (void)WdfRegistryQueryULong(key, &flName, &t);
    if (t != f->trFlags) {
        ObwLog(f, "knob TrFlags 0x%lx -> 0x%lx", f->trFlags, t);
        f->trFlags = t;
    }
}

/* the supervision's two values of the device key, at the start and every second */
static VOID ObwSupKnobs(POBW_FDO f, WDFKEY key)
{
    DECLARE_CONST_UNICODE_STRING(supName, L"Supervise");
    DECLARE_CONST_UNICODE_STRING(testName, L"SupTest");
    ULONG v = OBW_SUP_DEFAULT, t = 0;

    if (!NT_SUCCESS(WdfRegistryQueryULong(key, &supName, &v)))
        v = OBW_SUP_DEFAULT;
    if (v != f->supAllow) {
        ObwLog(f, "supervision 0x%lx -> 0x%lx (1 link watch, 2 ask Windows, 4 interface restart, 8 device restart, 0x10 also after a disconnect by Windows)", f->supAllow, v);
        f->supAllow = v;
    }
    if (!OBW_DEBUG_KNOBS || !NT_SUCCESS(WdfRegistryQueryULong(key, &testName, &t)))
        t = 0;
    if (t != f->supTest) {
        ObwLog(f, "SupTest 0x%lx -> 0x%lx", f->supTest, t);
        f->supHand = f->timed ? t & 0xffu : 0; /* a step is done when the value changes, not because it is still there after a restart */
        f->supTest = t;
    }
}

static VOID ObwRaw(POBW_FDO f)
{
    DECLARE_CONST_UNICODE_STRING(seqName, L"RawSeq");
    DECLARE_CONST_UNICODE_STRING(cmdName, L"RawCmd");
    DECLARE_CONST_UNICODE_STRING(rspName, L"RawRsp");
    static u8 raw[OBW_CMD_SZ]; /* under the lock */
    WDFKEY key;
    ULONG seq = 0, got = 0, type = 0;
    u32 rl, st;

    if (!NT_SUCCESS(WdfDeviceOpenRegistryKey(f->device, PLUGPLAY_REGKEY_DEVICE, KEY_SET_VALUE | KEY_QUERY_VALUE, WDF_NO_OBJECT_ATTRIBUTES, &key)))
        return;
    {
        DECLARE_CONST_UNICODE_STRING(tuneName, L"Tune");
        ULONG t = 0;

        if (NT_SUCCESS(WdfRegistryQueryULong(key, &tuneName, &t)) && t != f->tune) { /* the bits that are looked at while running take effect at once */
            ObwLog(f, "tune 0x%lx -> 0x%lx", f->tune, t);
            f->tune = t;
        }
    }
    ObwSupKnobs(f, key);
    ObwKnobs(f, key);
    f->timed = TRUE;
    if (OBW_DEBUG_KNOBS && f->up && NT_SUCCESS(WdfRegistryQueryULong(key, &seqName, &seq)) && seq != f->rawSeq) {
        f->rawSeq = seq;
        if (NT_SUCCESS(WdfRegistryQueryValue(key, &cmdName, sizeof raw, raw, &got, &type)) && got >= 4 && got - 4 <= OBW_CMD_SZ - OBW_ACI_HDR) {
            if (NT_SUCCESS(ObwCmd(f, "raw", obw_g32(raw), raw + 4, got - 4, &rl, &st))) {
                (void)WdfRegistryAssignValue(key, &rspName, REG_BINARY, rl, f->rsp);
                ObwDump(f, "raw rsp", f->rsp, rl < 0x60 ? rl : 0x60);
            }
        } else
            ObwLog(f, "raw %lu: no usable RawCmd (%lu bytes)", seq, got);
    }
    WdfRegistryClose(key);
}

/* ---- the connection (everything here under the lock, from the work item) ---- */
/* a frame for Windows' receive path that the driver itself makes (the local handshake) */
static VOID ObwInject(POBW_FDO f, const u8 *eth, u32 len)
{
    KIRQL irql;

    KeAcquireSpinLock(&f->rxLock, &irql);
    if (f->injHead - f->injTail < OBW_INJ_N && len <= OBW_EK_MAX) {
        RtlCopyMemory(f->inj[f->injHead % OBW_INJ_N], eth, len);
        f->injLen[f->injHead % OBW_INJ_N] = len;
        f->injHead++;
    }
    KeReleaseSpinLock(&f->rxLock, irql);
    ObwNotifyQueues(f, TRUE);
}

static VOID ObwIndGenerated(POBW_FDO f, UINT16 id, NDIS_STATUS gen, UINT8 *out, ULONG len)
{
    if (gen != NDIS_STATUS_SUCCESS || !out || !len) {
        ObwLog(f, "indication %u: the TLV generator refused it: 0x%08x (%lu bytes)", id, gen, len);
        return;
    }
    if (f->nIndLog < 12) {
        f->nIndLog++;
        ObwLog(f, "indication %u: %lu bytes of TLVs, first %02x %02x %02x %02x", id, len, out[0], out[1], len > 2 ? out[2] : 0, len > 3 ? out[3] : 0);
    }
    ObwIndicate(f, id, f->conn.port, 0, STATUS_SUCCESS, out, len);
    FreeGenerated(out);
}

/* WDI_INDICATION_ASSOCIATION_RESULT. The firmware delivers neither the association request nor the response, so both are rebuilt from what is known: Windows
 * takes its own RSN element for the handshake from the request. */
static VOID ObwIndAssoc(POBW_FDO f, WDI_ASSOC_STATUS status, u32 code)
{
    OBW_CONN *c = &f->conn;
    WDI_INDICATION_ASSOCIATION_RESULT_LIST list;
    WDI_ASSOCIATION_RESULT_CONTAINER res;
    WDI_PHY_TYPE phy = c->band == 0 ? WDI_PHY_TYPE_ERP : WDI_PHY_TYPE_OFDM;
    TLV_CONTEXT ctx = {0, f->wdiVersion};
    const u8 *ies = c->bcn + 12, *b;
    u32 il = c->bcnLen > 12 ? c->bcnLen - 12 : 0, o, rq = 0, rs = 0;
    ULONG len = 0;
    UINT8 *out = NULL;
    int n;
    NDIS_STATUS gen;

    for (o = 0; o + 2 <= il && o + 2 + ies[o + 1] <= il; o += 2 + ies[o + 1]) {
        if (ies[o] == 45 && phy < WDI_PHY_TYPE_HT)
            phy = WDI_PHY_TYPE_HT;
        else if (ies[o] == 191 && phy < WDI_PHY_TYPE_VHT)
            phy = WDI_PHY_TYPE_VHT;
        else if (ies[o] == 255 && ies[o + 1] >= 1 && ies[o + 2] == 35 && phy < WDI_PHY_TYPE_HE)
            phy = WDI_PHY_TYPE_HE;
        else if (ies[o] == 255 && ies[o + 1] >= 1 && ies[o + 2] == 108 && c->sae)
            phy = WDI_PHY_TYPE_EHT; /* the firmware puts its EHT capabilities into the association request for SAE AKMs only (seen on the air, run ihv-a1) */
    }
    RtlCopyMemory(res.BSSID.Address, c->bssid, 6);
    res.AssociationResultParameters.AssociationStatus = status;
    res.AssociationResultParameters.StatusCode = code;
    res.AssociationResultParameters.AuthAlgorithm = c->secure ? (WDI_AUTH_ALGORITHM)c->wdiAuth : WDI_AUTH_ALGO_80211_OPEN;
    res.AssociationResultParameters.UnicastCipherAlgorithm = c->secure ? WDI_CIPHER_ALGO_CCMP : WDI_CIPHER_ALGO_NONE;
    res.AssociationResultParameters.MulticastDataCipherAlgorithm = !c->secure ? WDI_CIPHER_ALGO_NONE : c->rsn.group[3] == 2 ? WDI_CIPHER_ALGO_TKIP : WDI_CIPHER_ALGO_CCMP;
    res.AssociationResultParameters.MulticastMgmtCipherAlgorithm = c->secure && c->ihv && (c->rsnOut[18] & 0x80) ? WDI_CIPHER_ALGO_BIP : WDI_CIPHER_ALGO_NONE;
    res.AssociationResultParameters.DSInfo = WDI_DS_UNKNOWN;
    res.AssociationResultParameters.BandID = (WDI_BAND_ID)obw_wdi_band(c->band);
    if (status == WDI_ASSOC_STATUS_SUCCESS && c->bcnLen >= 12) {
        u8 *q = f->asReq, *r = f->asRsp;

        q[0] = c->bcn[10];
        q[1] = c->bcn[11];
        q[2] = 10; /* listen interval */
        q[3] = 0;
        q[4] = 0;
        q[5] = (u8)c->ssidLen;
        RtlCopyMemory(q + 6, c->ssid, c->ssidLen);
        rq = 6 + c->ssidLen;
        r[0] = c->bcn[10];
        r[1] = c->bcn[11];
        r[2] = r[3] = 0; /* status: successful */
        r[4] = 0x01;     /* association id 1 */
        r[5] = 0xc0;
        rs = 6;
        n = obw_ie(ies, il, 1, &b);
        if (n > 0 && n <= 16) {
            q[rq] = r[rs] = 1;
            q[rq + 1] = r[rs + 1] = (u8)n;
            RtlCopyMemory(q + rq + 2, b, n);
            RtlCopyMemory(r + rs + 2, b, n);
            rq += 2 + n;
            rs += 2 + n;
        }
        if (c->secure) {
            q[rq] = 0x30;
            q[rq + 1] = 20;
            RtlCopyMemory(q + rq + 2, c->rsnOut, 20);
            if (!c->ihv) { /* the local handshake is WPA2-PSK without management frame protection, whatever the firmware negotiated on the air */
                q[rq + 2 + 17] = 2;
                q[rq + 2 + 18] &= 0x3f;
            }
            rq += 22;
        }
        res.Optional.AssociationRequestFrame_IsPresent = 1;
        res.AssociationRequestFrame.SimpleAssign(q, rq);
        res.Optional.AssociationResponseFrame_IsPresent = 1;
        res.AssociationResponseFrame.SimpleAssign(r, rs);
    }
    if (c->bcnLen) {
        res.Optional.BeaconProbeResponse_IsPresent = 1;
        res.BeaconProbeResponse.SimpleAssign(c->bcn, c->bcnLen);
    }
    res.ActivePhyTypeList.SimpleAssign(&phy, 1);
    list.AssociationResults.SimpleAssign(&res, 1);
    gen = GenerateWdiIndicationAssociationResultFromIhv(&list, 0, &ctx, &len, &out); /* first: the arguments below are evaluated in no fixed order */
    ObwIndGenerated(f, WDI_INDICATION_ASSOCIATION_RESULT, gen, out, len);
}

/* WDI_INDICATION_LINK_STATE_CHANGE: the signal is real (the firmware's RSSI), the rates are nominal until the statistics reports are read */
static VOID ObwIndLink(POBW_FDO f)
{
    OBW_CONN *c = &f->conn;
    WDI_INDICATION_LINK_STATE_CHANGE_PARAMETERS p;
    WDI_LINK_INFO_CONTAINER li;
    TLV_CONTEXT ctx = {0, f->wdiVersion};
    ULONG len = 0;
    UINT8 *out = NULL;
    NDIS_STATUS gen;

    RtlCopyMemory(p.LinkStateChangeParameters.PeerMACAddress.Address, c->bssid, 6);
    /* the top rate of two streams at the link's width (the firmware's status names the channel; the rate in use is in its statistics reports, not read yet) */
    p.LinkStateChangeParameters.TxLinkSpeed = obw_top_rate(c->linkWidth ? c->linkWidth : c->opWidth, c->eht && c->sae, c->he);
    p.LinkStateChangeParameters.RxLinkSpeed = p.LinkStateChangeParameters.TxLinkSpeed;
    p.LinkStateChangeParameters.LinkQuality = (UINT8)obw_quality(c->rssi);
    RtlCopyMemory(li.LocalLinkMACAddress.Address, f->mac, 6);
    li.LocalLinkMACAddress.Address[0] &= 0xfc;
    RtlCopyMemory(li.PeerLinkMACAddress.Address, c->bssid, 6);
    li.ChannelNumber = c->chan;
    li.BandId = (WDI_BAND_ID)obw_wdi_band(c->band);
    li.RSSI = c->rssi;
    li.Bandwidth = c->linkWidth ? c->linkWidth : c->opWidth;
    p.LinkInfo.SimpleAssign(&li, 1);
    gen = GenerateWdiIndicationLinkStateChangeFromIhv(&p, 0, &ctx, &len, &out); /* first: the arguments below are evaluated in no fixed order */
    ObwIndGenerated(f, WDI_INDICATION_LINK_STATE_CHANGE, gen, out, len);
}

static VOID ObwIndDisassoc(POBW_FDO f, WDI_ASSOC_STATUS why)
{
    WDI_INDICATION_DISASSOCIATION_PARAMETERS p;
    TLV_CONTEXT ctx = {0, f->wdiVersion};
    ULONG len = 0;
    UINT8 *out = NULL;
    NDIS_STATUS gen;

    RtlCopyMemory(p.DisconnectIndicationParameters.MacAddress.Address, f->conn.bssid, 6);
    p.DisconnectIndicationParameters.DisassociationWABIReason = why;
    gen = GenerateWdiIndicationDisassociationFromIhv(&p, 0, &ctx, &len, &out); /* first: the arguments below are evaluated in no fixed order */
    ObwIndGenerated(f, WDI_INDICATION_DISASSOCIATION, gen, out, len);
}

/* ---- the IHV extension (core/obwlan_ihv.h) ---- */
static VOID ObwSecWipe(POBW_FDO f)
{
    RtlSecureZeroMemory(&f->sec, sizeof f->sec);
}
/* WDI_INDICATION_IHV_EVENT about the connection: NEED_KEY (flags = OBW_IHV_NEED_*) or RESULT */
static VOID ObwIhvEvent(POBW_FDO f, u32 code, u32 status, u32 stage, u32 flags)
{
    OBW_CONN *c = &f->conn;
    struct obw_ihv_event e;
    u8 tlv[4 + OBW_IHV_RESULT_LEN];
    u32 n;

    RtlZeroMemory(&e, sizeof e);
    e.code = code;
    e.id = f->keyId;
    e.flags = flags;
    e.status = status;
    e.stage = stage;
    e.ssidLen = c->ssidLen;
    RtlCopyMemory(e.ssid, c->ssid, sizeof e.ssid);
    RtlCopyMemory(e.bssid, c->bssid, 6);
    e.akm = c->akm;
    e.chan = c->chan;
    e.band = c->band;
    if (code == OBW_IHV_EV_RESULT) {
        f->lastStatus = status;
        f->lastStage = stage;
    }
    n = obw_ihv_put_event(tlv + 4, &e);
    obw_tlv(tlv, OBW_IHV_TLV, n);
    if (f->adapter)
        ObwIndicate(f, WDI_INDICATION_IHV_EVENT, f->portId, 0, STATUS_SUCCESS, tlv, 4 + n);
}
/* WDI_IHV_REQUEST: one message of the extension; the reply goes to `out` (OBW_IHV_STATE_LEN bytes at most), its length is returned. Windows does not
 * serialize these with tasks: the answer to NEED_KEY arrives while the connect task waits. No key byte is logged. */
static u32 ObwIhvRequest(POBW_FDO f, const u8 *m, u32 len, u8 *out)
{
    OBW_CONN *c = &f->conn;
    struct obw_ihv_secret s;
    u32 code = obw_ihv_code(m, len), st = 0;

    switch (code) {
    case OBW_IHV_STATE:
        RtlZeroMemory(out, OBW_IHV_STATE_LEN);
        (void)obw_ihv_put_reply(out, code, 0);
        obw_p32(out + 12, OBW_VERSION_NUM);
        obw_p32(out + 16, c->state);
        obw_p32(out + 20, (f->linkUp ? OBW_IHV_F_LINK : 0u) | (c->ihv ? OBW_IHV_F_IHV : 0u) | (c->state == OBW_C_WAIT_KEY ? OBW_IHV_F_WAIT : 0u) |
                              (f->sec.valid ? OBW_IHV_F_SECRET : 0u));
        obw_p32(out + 24, f->lastStatus);
        obw_p32(out + 28, f->lastStage);
        RtlCopyMemory(out + 32, c->bssid, 6);
        out[38] = (u8)c->ssidLen;
        RtlCopyMemory(out + 40, c->ssid, 32);
        obw_p32(out + 72, c->akm);
        obw_p32(out + 76, c->chan);
        obw_p32(out + 80, c->band);
        return OBW_IHV_STATE_LEN;
    case OBW_IHV_SECRET:
        if (!obw_ihv_get_secret(m, len, &s))
            st = OBW_IHV_ST_BAD;
        else if (s.id == 0) { /* ahead of the connect of an IHV profile */
            if (s.kind == OBW_IHV_KIND_NONE)
                st = OBW_IHV_ST_BAD;
            else {
                f->sec.valid = TRUE;
                f->keyBad = FALSE;
                f->sec.kind = s.kind;
                f->sec.ssidLen = s.ssidLen;
                f->sec.passLen = s.passLen;
                RtlCopyMemory(f->sec.ssid, s.ssid, 32);
                RtlCopyMemory(f->sec.pmk, s.pmk, 32);
                RtlCopyMemory(f->sec.pass, s.pass, 64);
                f->sec.at = ObwMs();
            }
        } else if (s.kind != OBW_IHV_KIND_NONE) { /* the key of one of Windows' own profiles: kept for its connects */
            u32 i, k = OBW_MSK_N;

            for (i = 0; i < OBW_MSK_N; i++)
                if (f->msk[i].used && f->msk[i].ssidLen == s.ssidLen && !memcmp(f->msk[i].ssid, s.ssid, s.ssidLen))
                    k = i;
            if (k == OBW_MSK_N)
                k = f->mskNext++ % OBW_MSK_N;
            RtlSecureZeroMemory(&f->msk[k], sizeof f->msk[k]);
            f->msk[k].used = 1;
            f->msk[k].ssidLen = (u8)s.ssidLen;
            RtlCopyMemory(f->msk[k].ssid, s.ssid, 32);
            RtlCopyMemory(f->msk[k].pmk, s.pmk, 32);
            if (f->tune & OBW_TUNE_SAE) { /* the passphrase only where the experiment needs it */
                f->msk[k].passLen = (u8)s.passLen;
                RtlCopyMemory(f->msk[k].pass, s.pass, 64);
            }
        }
        ObwLog(f, "ihv: key for ssid[%u] \"%.*s\", id %u kind %u (%u bytes of passphrase): status %u (connection state %lu, request %lu)", s.ssidLen, (int)s.ssidLen,
               (const char *)s.ssid, s.id, s.kind, s.passLen, st, c->state, f->keyId);
        RtlSecureZeroMemory(&s, sizeof s);
        return obw_ihv_put_reply(out, code, st);
    case OBW_IHV_ELSEWHERE:
        ObwLog(f, "ihv: Windows has its network over a cable and leaves Wi-Fi alone: nothing is asked or restarted for now");
        if (obw_ring_nth(++f->nWired))
            ObwRing(f, OBW_RE_WIRED, 0, f->nWired, 0, FALSE);
        f->left = FALSE; /* it was Windows' policy, not the user: when the cable goes, the driver may ask again */
        if (f->conn.state == OBW_C_IDLE) /* an answer that comes after a connect task has begun says nothing any more */
            obw_sup_elsewhere(&f->sup, ObwMs());
        return obw_ihv_put_reply(out, code, 0);
    case OBW_IHV_CLEAR:
        ObwLog(f, "ihv: clear (a key given ahead was %s)", f->sec.valid ? "held" : "not held");
        ObwSecWipe(f);
        return obw_ihv_put_reply(out, code, 0);
    default:
        ObwLog(f, "ihv: a request of %u bytes that is not one of ours (code %u)", len, code);
        return obw_ihv_put_reply(out, code & 0x3fu, OBW_IHV_ST_BAD);
    }
}

/* nothing of a connection is left: the keys are wiped (not the one given ahead of a connect: Windows may try again with it) */
static VOID ObwConnReset(POBW_FDO f)
{
    KIRQL irql;

    f->linkUp = FALSE;
    f->hs = 0;
    RtlSecureZeroMemory(&f->auth, sizeof f->auth);
    RtlSecureZeroMemory(f->pass, sizeof f->pass);
    f->passLen = 0;
    KeAcquireSpinLock(&f->rxLock, &irql);
    f->injTail = f->injHead;
    KeReleaseSpinLock(&f->rxLock, irql);
    KeAcquireSpinLock(&f->txLock, &irql);
    f->eapTxLen = 0;
    KeReleaseSpinLock(&f->txLock, irql);
    f->conn.state = OBW_C_IDLE;
    f->evConn = f->ev4way = f->evLoss = f->evDisc = FALSE;
    if (obw_sup_good(&f->sup, ObwMs()))
        f->nFlap = 0;
    obw_sup_link(&f->sup, ObwMs(), 0);
}

static VOID ObwSetLinkState(POBW_FDO f, BOOLEAN up)
{
    NET_ADAPTER_LINK_STATE ls;

    if (!(f->tune & OBW_TUNE_LINKSTATE) || !f->adapter)
        return;
    if (up)
        NET_ADAPTER_LINK_STATE_INIT(&ls, 1000000000ull, MediaConnectStateConnected, MediaDuplexStateFull, NetAdapterPauseFunctionTypeUnsupported,
                                    NetAdapterAutoNegotiationFlagNone);
    else
        NET_ADAPTER_LINK_STATE_INIT_DISCONNECTED(&ls);
    NetAdapterSetLinkState(f->adapter, &ls);
}

/* the firmware leaves the network, quietly toward Windows (the caller indicates what Windows has to hear). TRUE: it had something to leave, a DisconnComplete
 * follows; FALSE: it was idle (status 326, seen after every refused join) or did not take the command */
static BOOLEAN ObwLeave(POBW_FDO f)
{
    u8 body[0x10];
    u32 rl, st;
    NTSTATUS s;

    f->linkUp = FALSE;
    f->evDisc = FALSE;
    s = ObwCmd(f, "AciDisconnect", 0x20001, body, obw_disconnect_body(body, 3), &rl, &st);
    if (NT_SUCCESS(s) && st == 0) /* its DisconnComplete may have come inside the command's wait already (evDisc) */
        f->leaveEnd = f->evDisc ? 0 : ObwMs() + OBW_LEAVE_MS;
    ObwDataTxClose(f);
    ObwSetLinkState(f, FALSE);
    return NT_SUCCESS(s) && st == 0;
}

/* the work item runs again in `ms` (one-shot; a join is due, or a leave has had its time) */
static VOID ObwWakeIn(POBW_FDO f, ULONGLONG ms)
{
    WdfTimerStart(f->wake, WDF_REL_TIMEOUT_IN_MS(ms ? ms : 1));
}

/* candidate `idx` of the connect task becomes the BSS to join: its address, channel, beacon and what follows from them */
static NTSTATUS ObwConnTake(POBW_FDO f, u32 idx)
{
    OBW_CONN *c = &f->conn;
    const OBW_CAND_FR *fr = &f->candFr[idx];
    const u8 *b = NULL;
    int k;
    u32 i;

    c->jp.cand = idx;
    RtlCopyMemory(c->bssid, f->cand[idx].bssid, 6);
    c->chan = fr->chan;
    c->band = f->cand[idx].band < 3 ? f->cand[idx].band : 2u;
    c->rssi = f->cand[idx].rssi;
    c->bcnLen = fr->bcnLen;
    RtlCopyMemory(c->bcn, fr->bcn, fr->bcnLen);
    c->opWidth = 20;
    c->opCenter = c->chan;
    c->linkWidth = c->linkCenter = 0;
    c->he = c->eht = FALSE;
    c->failStage = 0;
    if (c->bcnLen > 12) {
        const u8 *ies = c->bcn + 12, *eb;
        u32 il = c->bcnLen - 12, eo;

        /* at most 160 MHz: the firmware joined a 320 MHz BSS on its primary 160 (run ihv-c1), macOS's channel table ends there, and the chip's own EHT
         * capabilities did not claim 320 MHz (seen in a 5 GHz association). ConnCh can name anything for a trial. */
        obw_bss_width(ies, il, c->chan, c->band, 160, &c->opWidth, &c->opCenter);
        for (eo = 0; eo + 2 <= il && eo + 2 + ies[eo + 1] <= il; eo += 2 + ies[eo + 1]) {
            eb = ies + eo;
            if (eb[0] == 255 && eb[1] >= 1 && eb[2] == 35)
                c->he = TRUE;
            else if (eb[0] == 255 && eb[1] >= 1 && eb[2] == 108)
                c->eht = TRUE;
        }
    }
    if (!c->secure)
        return STATUS_SUCCESS;
    /* what Windows chose by: its group cipher is what the association result reports */
    k = c->bcnLen > 12 ? obw_ie(c->bcn + 12, c->bcnLen - 12, 0x30, &b) : -1;
    if (k < 0 || !obw_rsn_parse(b, (u32)k, &c->rsn))
        return STATUS_NOT_SUPPORTED;
    /* what the access point really sends (the same, unless Tune 0x20000000 shows Windows another element) decides how the firmware joins */
    for (i = 0; i < OBW_RSN_N; i++)
        if (f->rsnTab[i].used && !memcmp(f->rsnTab[i].bssid, c->bssid, 6)) {
            b = f->rsnTab[i].body;
            k = f->rsnTab[i].len;
        }
    if (!(k > 0 && obw_rsn_parse(b, (u32)k, &c->ap) && c->ap.ccmp && (c->ap.psk || c->ap.psk256 || c->ap.sae))) {
        ObwLog(f, "connect: the network's RSN element (%d bytes) offers no CCMP with PSK or SAE", k);
        return STATUS_NOT_SUPPORTED;
    }
    return STATUS_SUCCESS;
}

/* a tag of the network's name and key: has this key brought a link up in this boot? In memory only */
static u32 ObwKeyTag(POBW_FDO f)
{
    u32 h = obw_tag(obw_tag(OBW_TAG0, f->conn.ssid, f->conn.ssidLen), f->auth.pmk, sizeof f->auth.pmk);

    return h ? h : 1u;
}
static BOOLEAN ObwKeyProven(POBW_FDO f) { return f->conn.secure && f->provenTag && f->provenTag == ObwKeyTag(f); }

/* A join of the connect task failed: does the task go on (obw_jp_next: the same access point after a pause, another candidate, a second pass)? Windows would come back
 * only after its own pause (10 s, then more than a minute), and with a list whose first entry may be the same access point. The next join waits for the end of what
 * the firmware is still leaving (OBW_C_NEXT). Windows hears nothing of the failed join. */
static BOOLEAN ObwConnNext(POBW_FDO f, u32 code, const char *why)
{
    OBW_CONN *c = &f->conn;
    ULONGLONG now = ObwMs();
    u32 wait = 0, was = c->jp.cand, stage = c->failStage;
    u32 k = stage == OBW_IHV_STAGE_4WAY && obw_join_class(code) != OBW_JF_KEY ? 362u : code; /* whatever ends the handshake counts as one */

    c->jp.joins++;
    if (obw_ring_nth(f->nTaskFail + 1) && c->jp.joins <= 6)
        ObwRing(f, OBW_RE_JOIN, code, c->tries, stage, TRUE);
    if (obw_jp_note(k))
        obw_fail_note(f->fail, c->bssid, now + OBW_FAIL_MS);
    if (f->fault || f->cmdLost || !f->up || ObwRd(f, OBW_R_EXEC_STAGE) != OBW_EXEC_OS)
        return FALSE;
    do {
        if (obw_jp_next(&c->jp, f->cand, f->nCand, f->fail, now, k, ObwKeyProven(f), &wait) != OBW_JN_JOIN) {
            c->failStage = stage;
            return FALSE;
        }
        k = 0;
    } while (!NT_SUCCESS(ObwConnTake(f, c->jp.cand))); /* a candidate that cannot be joined at all: the one after it */
    ObwLog(f, "join %u failed: %s (code %u); %s candidate %u of %u in %u ms, %llu ms after the task's start", c->tries, why, code, c->jp.cand == was ? "again" : "next", c->jp.cand,
           f->nCand, wait, now - c->jp.start);
    c->state = OBW_C_NEXT;
    c->startAt = now + wait;
    return TRUE;
}

/* the connect task ends without a link: its association result and its completion */
static VOID ObwConnFail(POBW_FDO f, WDI_ASSOC_STATUS status, u32 code, const char *why)
{
    u32 stage = f->conn.failStage ? f->conn.failStage : OBW_IHV_STAGE_OTHER;
    BOOLEAN key = f->conn.secure && (stage == OBW_IHV_STAGE_4WAY || (stage == OBW_IHV_STAGE_ASSOC && code == 15)); /* 15: the handshake timed out */
    BOOLEAN proven = ObwKeyProven(f);

    ObwLog(f, "connect failed after %u join(s) and %llu ms: %s (status %u, code %u, stage %u%s)", f->conn.tries, ObwMs() - f->conn.jp.start, why, status, code, stage,
           key ? proven ? ", the handshake, with a key that has worked in this boot" : ", the key is the likely cause" : "");
    if (f->conn.state != OBW_C_WAIT_KEY && (status != WDI_ASSOC_STATUS_ABORTED || f->conn.jp.joins)) { /* not when Windows took it back before anything had failed */
        obw_sup_task_failed(&f->sup, ObwMs(), key && !proven);
        if (obw_ring_nth(++f->nTaskFail))
            ObwRing(f, OBW_RE_TASKFAIL, code, f->conn.tries, f->nTaskFail, TRUE);
    }
    if (key && !proven) {
        u32 i;

        ObwSecWipe(f);
        f->keyBad = TRUE;
        for (i = 0; i < OBW_MSK_N; i++) /* a profile's key that failed is asked for again */
            if (!f->conn.ihv && f->msk[i].used && f->msk[i].ssidLen == f->conn.ssidLen && !memcmp(f->msk[i].ssid, f->conn.ssid, f->conn.ssidLen))
                RtlSecureZeroMemory(&f->msk[i], sizeof f->msk[i]);
    }
    ObwIhvEvent(f, OBW_IHV_EV_RESULT, code ? code : 0xffffffffu, stage, (f->conn.ihv ? OBW_IHV_F_IHV : 0u) | (key ? OBW_IHV_R_KEY : 0u));
    ObwIndAssoc(f, status, code);
    ObwIndicate(f, WDI_INDICATION_CONNECT_COMPLETE, f->conn.port, f->conn.tx, STATUS_UNSUCCESSFUL, NULL, 0);
    ObwConnReset(f);
}

/* a connect without a key from the extension (a profile with Microsoft's security): the extension is asked for the key of Windows' saved profile */
static VOID ObwKeyAsk(POBW_FDO f)
{
    if (++f->keyId == 0)
        f->keyId = 1; /* 0 means "given ahead" in a SECRET */
    ObwLog(f, "key request %lu to the IHV extension", f->keyId);
    ObwIhvEvent(f, OBW_IHV_EV_NEED_KEY, 0, 0, f->conn.ap.psk || f->conn.ap.psk256 ? 0u : OBW_IHV_NEED_PASS);
}

/* AciConnect with what the connect task named; the PMK (secured networks) is in f->auth */
static VOID ObwJoin(POBW_FDO f)
{
    OBW_CONN *c = &f->conn;
    static u8 body[0x82 + 0x60 + 32 + 24 + 70 + 64]; /* under the lock */
    u32 bl, rl, st;
    NTSTATUS s;

    if (f->supTest & OBW_ST_REFUSE) {
        c->tries++;
        c->failStage = OBW_IHV_STAGE_ASSOC;
        if (!ObwConnNext(f, 137, "SupTest: every join is refused"))
            ObwConnFail(f, WDI_ASSOC_STATUS_ASSOC_EXCHANGE_FAILURE, 137, "SupTest: every join is refused");
        return;
    }
    if (c->secure) {
        /* How the firmware joins. With a passphrase and an access point that offers SAE: SAE for a key from the IHV extension (the firmware adds its EHT
         * capabilities for SAE AKMs only), WPA2-PSK first for a profile with Microsoft's security, as before 0.6.0 (Tune 0x800 / 0x80000000 turn each around).
         * Whatever the first choice cannot do, the other one may. */
        BOOLEAN canSae = c->ap.sae && f->passLen >= 8 && f->passLen <= 63, saeFirst = c->ihv ? !(f->tune & OBW_TUNE_NOSAE) : (f->tune & OBW_TUNE_SAE) != 0;
        u32 got = 0, i;

        c->sae = FALSE;
        for (i = 0; i < 2 && got != 20; i++) {
            if ((i == 0) == saeFirst) {
                if (canSae && (got = obw_rsn_build_sae(&c->ap, c->rsnOut, &c->akm)) == 20)
                    c->sae = TRUE;
            } else
                got = obw_rsn_build(&c->ap, !(f->tune & OBW_TUNE_NOMFP), c->rsnOut, &c->akm);
        }
        if (got != 20) {
            if (!ObwConnNext(f, 0, "the access point offers nothing the key fits"))
                ObwConnFail(f, WDI_ASSOC_STATUS_FAILURE, 0, "the access point offers nothing the key fits (SAE needs the passphrase, a raw key is WPA2 only)");
            return;
        }
        c->wdiAuth = c->ihv && c->wantSae && (c->sae || !c->wantPsk) ? WDI_AUTH_ALGO_WPA3_SAE : WDI_AUTH_ALGO_RSNA_PSK;
        ObwLog(f, "join: RSN of the access point: caps 0x%04x pairwise %u akms %u (psk %u psk-sha256 %u sae %u); joining with AKM %u caps 0x%04x", c->ap.caps, c->ap.npair,
               c->ap.nakm, c->ap.psk, c->ap.psk256, c->ap.sae, c->akm, obw_g16(c->rsnOut + 18));
        ObwLog(f, "join: %s; toward Windows auth %u", c->ihv ? "key from the IHV extension, no local handshake" : "key of Windows' profile, local handshake", c->wdiAuth);
    }
    bl = obw_connect_body(body, c->bssid, c->chan, c->band, c->secure ? c->akm : 0, f->auth.pmk, c->ssid, c->ssidLen, c->rsnOut, 20, f->pass, f->passLen);
    /* the candidate's AciChannel (body + 7), spec 2.2: by default the primary channel as a 20 MHz entry; for trials the BSS's center and width, or ConnCh as it is */
    if (f->connChLen >= 3 && f->connCh[2] > 14) /* run ihv-c2: with the entry 5f 02 1d 00 (320 MHz) the Wi-Fi function went to exec_stage 3 and was gone until the next boot */
        ObwLog(f, "join: ConnCh names a width byte above 14 (320 MHz): the firmware aborts on it, not used");
    else if (f->connChLen >= 3)
        RtlCopyMemory(body + 7, f->connCh, f->connChLen);
    else if ((f->tune & OBW_TUNE_CONN_WIDTH) && c->opWidth > 20) {
        body[7] = (u8)c->opCenter;
        body[9] = (u8)obw_aci_width(c->chan, c->opCenter, c->opWidth);
    }
    ObwLog(f, "join: channel %u band %u, the BSS runs %u MHz around channel %u; candidate channel entry %02x %02x %02x %02x", c->chan, c->band, c->opWidth, c->opCenter,
           body[7], body[8], body[9], body[10]);
    if (f->mldLen) /* TLV 0x0178 is the last one: its 14-byte value ends the body */
        RtlCopyMemory(body + bl - 14, f->mld, f->mldLen);
    ObwDump(f, "connect TLV 0x0178", body + bl - 14, 14);
    if (f->connTlvLen) {
        RtlCopyMemory(body + bl, f->connTlv, f->connTlvLen);
        bl += f->connTlvLen;
    }
    c->tries++; /* the passphrase stays for another candidate; it is wiped when the task ends (ObwLinkUp, ObwConnReset) */
    f->evConn = f->ev4way = f->evLoss = f->evDisc = FALSE;
    f->leaveEnd = 0; /* a DisconnComplete from here on is this join's */
    c->assoc = c->keyed = FALSE;
    if (f->preConnLen >= 4) {
        if (NT_SUCCESS(ObwCmd(f, "PreConn", obw_g32(f->preConn), f->preConn + 4, f->preConnLen - 4, &rl, &st)))
            ObwDump(f, "PreConn rsp", f->rsp, rl < 0x40 ? rl : 0x40);
    }
    if (f->tune & OBW_TUNE_TX_EARLY) {
        ObwDataTxClose(f);
        (void)ObwDataTxOpen(f);
    }
    s = ObwCmd(f, "AciConnect", 0x20000, body, bl, &rl, &st);
    RtlSecureZeroMemory(body, sizeof body);
    if (!NT_SUCCESS(s) || st) {
        c->failStage = OBW_IHV_STAGE_REFUSED;
        if (!NT_SUCCESS(s) || obw_join_class(st) == OBW_JF_BUSY) /* it may have taken the command all the same, or have something left from before */
            (void)ObwLeave(f);
        if (NT_SUCCESS(s) && ObwConnNext(f, st, "the firmware refused AciConnect"))
            return;
        ObwConnFail(f, WDI_ASSOC_STATUS_FAILURE, st, NT_SUCCESS(s) ? "the firmware refused AciConnect" : "no answer to AciConnect");
        return;
    }
    c->state = OBW_C_JOINING;
    c->deadline = obw_jp_until(&c->jp, ObwMs(), OBW_JP_JOIN_MS);
}

/* the RSN element (and RSNXE) of the beacon as Windows saw them: message 3 repeats them */
static u32 ObwBeaconRsn(POBW_FDO f, u8 *out, u32 cap)
{
    const u8 *ies = f->conn.bcn + 12, *b;
    u32 il = f->conn.bcnLen > 12 ? f->conn.bcnLen - 12 : 0, n = 0;
    int k;

    k = obw_ie(ies, il, 0x30, &b);
    if (k > 0 && 2u + k <= cap) {
        RtlCopyMemory(out, b - 2, 2 + k);
        n = 2 + k;
    }
    k = obw_ie(ies, il, 244, &b);
    if (k > 0 && n + 2 + k <= cap) {
        RtlCopyMemory(out + n, b - 2, 2 + k);
        n += 2 + k;
    }
    return n;
}

static VOID ObwHsSend(POBW_FDO f)
{
    u8 e[OBW_EK_MAX], ies[96];
    u32 n = f->hs == 1 ? obw_eapol_m1(e, &f->auth) : obw_eapol_m3(e, &f->auth, ies, ObwBeaconRsn(f, ies, sizeof ies));

    if (n)
        ObwInject(f, e, n);
    f->hsDeadline = ObwMs() + 1000;
}

/* the firmware is associated (and, on a secured network, has finished the real handshake): Windows hears of it, and its supplicant gets its own handshake */
static VOID ObwLinkUp(POBW_FDO f)
{
    OBW_CONN *c = &f->conn;
    u32 rl, st;

    if (f->postUpLen >= 4) {
        if (NT_SUCCESS(ObwCmd(f, "PostUp", obw_g32(f->postUp), f->postUp + 4, f->postUpLen - 4, &rl, &st)))
            ObwDump(f, "PostUp rsp", f->rsp, rl < 0x40 ? rl : 0x40);
    }
    if (!NT_SUCCESS(ObwDataTxOpen(f))) {
        ObwLeave(f);
        if (!ObwConnNext(f, 0, "no data-tx rings"))
            ObwConnFail(f, WDI_ASSOC_STATUS_FAILURE, 0, "no data-tx rings");
        return;
    }
    RtlSecureZeroMemory(f->pass, sizeof f->pass);
    f->passLen = 0;
    if (!(f->tune & OBW_TUNE_ROAM)) /* Windows roams (WDI's model); the firmware would otherwise move between access points behind its back */
        (void)ObwCmd(f, "WctRoamSuspendCmd", 0x20016, NULL, 0, &rl, &st);
    f->linkUp = TRUE;
    f->pollRssi = TRUE; /* the link's channel and width, from the firmware's status, in the next step */
    WdfTimerStart(f->fast, WDF_REL_TIMEOUT_IN_MS(5));
    ObwSetLinkState(f, TRUE);
    c->state = OBW_C_UP;
    obw_fail_clear(f->fail, c->bssid);
    f->leaveEnd = 0;
    f->provenTag = c->secure ? ObwKeyTag(f) : 0;
    f->nAsk = 0;
    if (obw_ring_nth(++f->nFlap))
        ObwRing(f, OBW_RE_UP, 0, (u32)(ObwMs() - c->jp.start), c->tries, TRUE);
    f->nTaskFail = 0;
    obw_sup_link(&f->sup, ObwMs(), 1);
    obw_lw_start(&f->lw, ObwMs(), f->nTxFrames, f->nTxDone, f->nTxFail, f->nRxFrames);
    ObwLog(f, "link up: %02x:%02x:%02x:%02x:%02x:%02x channel %u band %u, %s", c->bssid[0], c->bssid[1], c->bssid[2], c->bssid[3], c->bssid[4], c->bssid[5], c->chan,
           c->band, !c->secure ? "open" : c->ihv ? (c->sae ? "WPA3-SAE, the firmware holds the keys (IHV profile)" : "WPA2-PSK, the firmware holds the keys (IHV profile)") :
           c->sae ? "WPA3-SAE on the air, WPA2-Personal and a local handshake toward Windows" : "WPA2-PSK, the firmware holds the keys, a local handshake toward Windows");
    ObwIndAssoc(f, WDI_ASSOC_STATUS_SUCCESS, 0);
    ObwIndLink(f);
    ObwIndicate(f, WDI_INDICATION_CONNECT_COMPLETE, c->port, c->tx, STATUS_SUCCESS, NULL, 0);
    ObwIhvEvent(f, OBW_IHV_EV_RESULT, 0, OBW_IHV_STAGE_UP, c->ihv ? OBW_IHV_F_IHV : 0u);
    if (c->ihv)
        ObwSecWipe(f); /* the firmware has what it needs; the extension opens the port (Dot11ExtPostAssociateCompletion) */
    if (c->secure && !c->ihv) {
        (void)BCryptGenRandom(NULL, f->auth.anonce, sizeof f->auth.anonce, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
        (void)BCryptGenRandom(NULL, f->auth.gtk, sizeof f->auth.gtk, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
        RtlCopyMemory(f->auth.aa, c->bssid, 6);
        RtlCopyMemory(f->auth.spa, f->mac, 6);
        f->auth.spa[0] &= 0xfc;
        f->auth.rc = 0;
        f->hs = 1;
        f->hsTries = 0;
        ObwHsSend(f);
    }
    ObwNotifyQueues(f, TRUE);
}

/* the local handshake while the link is up: a frame from Windows' supplicant, or a retry */
static VOID ObwHsStep(POBW_FDO f)
{
    u8 e[OBW_EK_MAX];
    KIRQL irql;
    u32 n;
    int r;

    KeAcquireSpinLock(&f->txLock, &irql);
    n = f->eapTxLen;
    if (n)
        RtlCopyMemory(e, f->eapTx, n);
    f->eapTxLen = 0;
    KeReleaseSpinLock(&f->txLock, irql);
    if (n && (f->hs == 1 || f->hs == 3)) {
        r = obw_eapol_rx(e, n, &f->auth);
        ObwLog(f, "local handshake: a %u-byte EAPOL frame from Windows in state %lu: %d", n, f->hs, r);
        if (r == 2) {
            f->hs = 3;
            f->hsTries = 0;
            ObwHsSend(f);
        } else if (r == 4 && f->hs == 3) {
            f->hs = 4;
            RtlSecureZeroMemory(&f->auth, sizeof f->auth);
            ObwLog(f, "local handshake complete: Windows authorises the port");
        } else if (r == -1)
            ObwLog(f, "local handshake: the MIC does not verify: Windows holds another key than the IHV extension read from its profile");
    }
    if ((f->hs == 1 || f->hs == 3) && ObwMs() > f->hsDeadline) {
        if (++f->hsTries > 5) {
            ObwLog(f, "local handshake: no answer from Windows in state %lu", f->hs);
            f->hs = 0;
            RtlSecureZeroMemory(&f->auth, sizeof f->auth);
        } else
            ObwHsSend(f);
    }
}

/* the signal of the link (spec 2.9), every few seconds while it is up; and whether the firmware still has one (OBW_LW_*) */
static u32 ObwRssi(POBW_FDO f)
{
    u32 rl, st, o = 0x20, type, vl;
    const u8 *v;
    BOOLEAN ok = NT_SUCCESS(ObwCmd(f, "AciGetInterfaceStatus", 0x0014, NULL, 0, &rl, &st)), link = FALSE;

    while (ok && !st && rl >= 0x20 && obw_tlv_next(f->rsp, rl, &o, &type, &v, &vl))
        if (type == 0x010c && vl >= 3) {
            int dbm = (int)(signed char)v[1];
            BOOLEAN news = FALSE;

            link = TRUE;
            if (vl >= 0x14 && (f->conn.linkCenter != v[0x10] || f->conn.linkWidth != obw_aci_mhz(v[0x12]))) { /* the AciChannel the link runs on */
                f->conn.linkCenter = v[0x10];
                f->conn.linkWidth = obw_aci_mhz(v[0x12]);
                ObwLog(f, "link channel by the firmware: %02x %02x %02x %02x = center %u, %u MHz (the beacon said %u MHz around %u)", v[0x10], v[0x11], v[0x12], v[0x13],
                       f->conn.linkCenter, f->conn.linkWidth, f->conn.opWidth, f->conn.opCenter);
                ObwDump(f, "link status 0x010c", v, vl < 0x73 ? vl : 0x73);
                news = TRUE;
            }
            if (dbm < 0 && (dbm - f->conn.rssi >= 3 || f->conn.rssi - dbm >= 3)) {
                f->conn.rssi = dbm;
                news = TRUE;
            }
            if (news)
                ObwIndLink(f);
        }
    return obw_lw_poll(&f->lw, ObwMs(), obw_lp_answer(ok, st, link));
}

/* the link is over and Windows did not ask for it. why: 1 ConnectionLoss, 2 DisconnComplete, 3 the firmware has no link any more, 4 it completes no frame, 5 no
 * frame gets through (2 + OBW_LW_*), 6 the firmware is gone, 7 by hand (SupTest) */
static VOID ObwLinkGone(POBW_FDO f, u32 why, u32 code)
{
    ULONGLONG ms = ObwMs() - f->sup.upAt;

    ObwLog(f, "link lost after %llu s: %s, reason %u; tx %lu done %lu failed %lu, rx %lu, %d dBm", ms / 1000,
           why == 1 ? "ConnectionLoss" : why == 2 ? "DisconnComplete" : why == 3 ? "the firmware's status names no link" : why == 4 ? "the chip completes no frame" :
           why == 5 ? "no frame is acknowledged and none is received" : why == 6 ? "the firmware is gone" : "by hand", code, f->nTxFrames, f->nTxDone, f->nTxFail, f->nRxFrames, f->conn.rssi);
    if (obw_ring_nth(f->nFlap))
        ObwRing(f, OBW_RE_LOST, code, (u32)(ms / 1000), why, TRUE);
    (void)ObwLeave(f);
    ObwIndDisassoc(f, why == 1 && code ? WDI_ASSOC_STATUS_PEER_DEAUTHENTICATED : WDI_ASSOC_STATUS_DISASSOCIATE_NOT_VISIBLE);
    ObwConnReset(f);
}

/* one step of the connection: what the events, the IHV extension, Windows' supplicant and the clock ask for */
static VOID ObwStep(POBW_FDO f)
{
    OBW_CONN *c = &f->conn;
    ULONG before, round;

    if (!f->up)
        return;
    if (f->sec.valid && c->state == OBW_C_IDLE && ObwMs() - f->sec.at > OBW_SEC_MS) {
        ObwLog(f, "ihv: the key given ahead was not used in time: wiped");
        ObwSecWipe(f);
    }
    for (round = 0; round < 8; round++) {
        before = c->state;
        switch (c->state) {
        case OBW_C_START:
            ObwJoin(f);
            break;
        case OBW_C_WAIT_KEY:
            /* no PMK for this network here: the extension is asked (after the task's M3), and this attempt ends at once, because the answer cannot arrive
             * while it runs. Windows' next attempt finds the key. */
            ObwKeyAsk(f);
            ObwConnFail(f, WDI_ASSOC_STATUS_FAILURE, 0, "no key of this profile here yet: asked for, the next attempt has it (or Windows has no profile with one)");
            break;
        case OBW_C_JOINING:
            if (f->evConn) {
                f->evConn = FALSE;
                if (f->connStatus == 0 || f->connStatus == 0x1a7) {
                    c->assoc = TRUE;
                    c->assocAt = ObwMs();
                    c->deadline = obw_jp_until(&c->jp, c->assocAt, 7000); /* the handshake has a time of its own, inside the task's */
                }
                else {
                    u32 code = f->connStatus;

                    c->failStage = OBW_IHV_STAGE_ASSOC; /* 15 on a secured network: the handshake timed out, the access point did not accept message 2 */
                    (void)ObwLeave(f);
                    if (!ObwConnNext(f, code, "ConnectComplete with an error"))
                        ObwConnFail(f, WDI_ASSOC_STATUS_ASSOC_EXCHANGE_FAILURE, code, "ConnectComplete with an error");
                    break;
                }
            }
            if (f->ev4way) {
                f->ev4way = FALSE;
                if (f->hsStatus == 0 && f->hsState == 7)
                    c->keyed = TRUE;
                else if (f->hsStatus) {
                    u32 code = f->hsStatus;

                    c->failStage = OBW_IHV_STAGE_4WAY;
                    (void)ObwLeave(f);
                    if (!ObwConnNext(f, code, "the firmware's 4-way handshake failed"))
                        ObwConnFail(f, WDI_ASSOC_STATUS_AUTH_EXCHANGE_FAILURE, code, "the firmware's 4-way handshake failed (a wrong key?)");
                    break;
                }
            }
            if (f->evLoss || f->evDisc) {
                u32 code = f->evLoss ? f->lossReason : 0;

                (void)ObwLeave(f);
                if (!ObwConnNext(f, code, "the link went away while joining"))
                    ObwConnFail(f, WDI_ASSOC_STATUS_FAILURE, code, "the link went away while joining");
            } else if (c->assoc && (c->keyed || !c->secure))
                ObwLinkUp(f);
            else if (c->assoc && ObwMs() > c->assocAt + 6000) {
                /* the 4-way result event 0x50 is known from the host driver of 26.5.1 only; a firmware that does not send it still drops the link on a wrong key */
                ObwLog(f, "no 4-way handshake result event 6 s after ConnectComplete and the link is still there: taken as keyed");
                ObwLinkUp(f);
            }
            else if (ObwMs() > c->deadline) {
                const char *why = c->assoc ? "no 4-way handshake result in time" : "no ConnectComplete in time";

                (void)ObwLeave(f);
                if (!ObwConnNext(f, 0, why))
                    ObwConnFail(f, WDI_ASSOC_STATUS_NO_ASSOC_RESPONSE, 0, why);
            }
            break;
        case OBW_C_NEXT: { /* what the firmware is leaving ends with DisconnComplete (an event); the pause after a refusal with the one-shot timer */
            ULONGLONG now = ObwMs();

            if (f->leaveEnd && now < f->leaveEnd)
                ObwWakeIn(f, f->leaveEnd - now);
            else if (now < c->startAt)
                ObwWakeIn(f, c->startAt - now);
            else
                c->state = OBW_C_START;
            break;
        }
        case OBW_C_UP:
            if (f->evLoss || f->evDisc) {
                ObwLinkGone(f, f->evLoss ? 1 : 2, f->evLoss ? f->lossReason : 0);
                break;
            }
            ObwHsStep(f);
            if (f->pollRssi) {
                u32 why;

                f->pollRssi = FALSE;
                why = ObwRssi(f);
                if (why && (f->supAllow & OBW_SUP_WATCH))
                    ObwLinkGone(f, 2 + why, f->rspGot ? obw_g16(f->rsp + 0x0e) : 0);
            }
            break;
        case OBW_C_LEAVING:
            if (f->evDisc || ObwMs() > c->deadline) {
                ObwDataTxClose(f);
                ObwSetLinkState(f, FALSE);
                ObwIndDisassoc(f, WDI_ASSOC_STATUS_DISASSOCIATED_BY_HOST);
                ObwIndicate(f, WDI_INDICATION_DISCONNECT_COMPLETE, c->discPort, c->discTx, STATUS_SUCCESS, NULL, 0);
                ObwLog(f, "disconnected (%s)", f->evDisc ? "DisconnComplete" : "no DisconnComplete in time");
                if (!f->evDisc)
                    f->leaveEnd = ObwMs() + OBW_LEAVE_MS; /* it may still come */
                ObwConnReset(f);
            }
            break;
        default:
            f->evConn = f->ev4way = f->evLoss = f->evDisc = FALSE;
            break;
        }
        if (c->state == before)
            return;
    }
    ObwWakeIn(f, 1); /* still moving: the rest in the next pass, so that Windows' requests get their turn */
}

/* any connection ends without a word to Windows (a reset, the radio going off, a new connect, D0 exit) */
static VOID ObwDrop(POBW_FDO f, const char *why)
{
    if (f->conn.state == OBW_C_IDLE)
        return;
    ObwLog(f, "connection dropped in state %lu: %s", f->conn.state, why);
    if (f->conn.state == OBW_C_START || f->conn.state == OBW_C_WAIT_KEY || f->conn.state == OBW_C_JOINING || f->conn.state == OBW_C_NEXT) {
        if (f->conn.state == OBW_C_JOINING)
            ObwLeave(f);
        ObwConnFail(f, WDI_ASSOC_STATUS_ABORTED, 0, why);
        return;
    }
    if (f->conn.state == OBW_C_UP)
        ObwLeave(f);
    else
        ObwDataTxClose(f);
    if (f->conn.state == OBW_C_LEAVING) {
        if (!f->evDisc)
            f->leaveEnd = ObwMs() + OBW_LEAVE_MS; /* the next join waits for the end of this leave too */
        ObwIndicate(f, WDI_INDICATION_DISCONNECT_COMPLETE, f->conn.discPort, f->conn.discTx, STATUS_SUCCESS, NULL, 0);
    }
    ObwConnReset(f);
}

/* WDI_TASK_CONNECT: M3 = the task is taken; the association result and M4 (connect complete) come from the step */
static NTSTATUS ObwWdiConnect(POBW_FDO f, const u8 *in, u32 inLen)
{
    OBW_CONN *c = &f->conn;
    WDI_TASK_CONNECT_PARAMETERS cp;
    TLV_CONTEXT ctx = {0, f->wdiVersion};
    NTSTATUS st = STATUS_SUCCESS;
    WDI_AUTH_ALGORITHM auth = WDI_AUTH_ALGO_UNKNOWN;
    BOOLEAN open = FALSE;
    u32 i, pick = 0;

    if (!f->radioOn)
        return STATUS_DEVICE_NOT_READY;
    ObwDrop(f, "a new connect");
    obw_sup_task(&f->sup, ObwMs());
    f->left = FALSE;
    if (!f->fault && !f->dataOk)
        f->dataOk = NT_SUCCESS(ObwDataOpen(f, TRUE));
    if (f->fault || !f->dataOk) {
        obw_sup_task_failed(&f->sup, ObwMs(), 0);
        return STATUS_DEVICE_NOT_READY;
    }
    if (ParseWdiTaskConnectToIhv(inLen - OBW_WDI_HDR, in + OBW_WDI_HDR, &ctx, &cp) != NDIS_STATUS_SUCCESS) {
        ObwLog(f, "connect: the TLV parser refused the task (%u bytes)", inLen);
        ObwDump(f, "connect", in, inLen < 0x100 ? inLen : 0x100);
        return STATUS_INVALID_PARAMETER;
    }
    RtlSecureZeroMemory(c, sizeof *c);
    if (cp.ConnectParameters.SSIDList.ElementCount < 1 || cp.ConnectParameters.SSIDList.pElements[0].ElementCount > 32 || cp.PreferredBSSEntryList.ElementCount < 1)
        st = STATUS_INVALID_PARAMETER;
    else {
        /* Windows' candidates in its order of preference; the first one that is joined: obw_pick_cand. They are kept: the task goes on with another one when a
         * join fails (ObwConnNext) */
        f->nCand = cp.PreferredBSSEntryList.ElementCount < OBW_CAND_N ? cp.PreferredBSSEntryList.ElementCount : OBW_CAND_N;
        for (i = 0; i < f->nCand; i++) {
            const WDI_CONNECT_BSS_ENTRY_CONTAINER *ce = &cp.PreferredBSSEntryList.pElements[i];
            const WDI_BYTE_BLOB *fr = ce->Optional.ProbeResponseFrame_IsPresent ? &ce->ProbeResponseFrame : &ce->BeaconFrame;
            struct obw_cand *cd = &f->cand[i];
            u32 cb = (u32)ce->ChannelInfo.BandId;

            RtlCopyMemory(cd->bssid, ce->BSSID.Address, 6);
            cd->band = (u8)(cb == OBW_WDI_BAND_2400 ? 0u : cb == OBW_WDI_BAND_5000 ? 1u : cb == OBW_WDI_BAND_6000 ? 2u : 0xffu);
            cd->rssi = ce->SignalInfo.RSSI;
            f->candFr[i].chan = ce->ChannelInfo.ChannelNumber;
            f->candFr[i].bcnLen = 0;
            if (fr->ElementCount && fr->ElementCount <= OBW_BCN_MAX) {
                f->candFr[i].bcnLen = fr->ElementCount;
                RtlCopyMemory(f->candFr[i].bcn, fr->pElements, fr->ElementCount);
            }
            if (i < 8)
                ObwLog(f, "connect: candidate %u: %02x:%02x:%02x:%02x:%02x:%02x channel %u band %u %d dBm quality %u flags 0x%x%s", i, cd->bssid[0], cd->bssid[1],
                       cd->bssid[2], cd->bssid[3], cd->bssid[4], cd->bssid[5], ce->ChannelInfo.ChannelNumber, cd->band, cd->rssi,
                       ce->SignalInfo.LinkQuality, ce->Optional.BSSSelectionParameters_IsPresent ? ce->BSSSelectionParameters.SelectionFlags : 0,
                       obw_fail_is(f->fail, cd->bssid, ObwMs()) ? ", refused in the last minute" : "");
        }
        pick = obw_pick_cand(f->cand, f->nCand, f->prefBand, f->fail, ObwMs());
        ObwLog(f, "connect: preferred band %lu: candidate %u of %u is joined first", f->prefBand, pick, cp.PreferredBSSEntryList.ElementCount);
        c->ssidLen = cp.ConnectParameters.SSIDList.pElements[0].ElementCount;
        RtlCopyMemory(c->ssid, cp.ConnectParameters.SSIDList.pElements[0].pElements, c->ssidLen);
        f->wantTag = obw_net_tag(c->ssid, c->ssidLen);
        f->wantAt = ObwMs(); /* Windows names access points of it: it is there */
        if (cp.ConnectParameters.AuthenticationAlgorithms.ElementCount)
            auth = cp.ConnectParameters.AuthenticationAlgorithms.pElements[0];
        ObwLog(f, "connect: ssid[%u] \"%.*s\" auth %u (%u) cipher %u (%u) mfp %u, %u candidates", c->ssidLen, (int)c->ssidLen, (const char *)c->ssid, auth,
               cp.ConnectParameters.AuthenticationAlgorithms.ElementCount,
               cp.ConnectParameters.UnicastCipherAlgorithms.ElementCount ? cp.ConnectParameters.UnicastCipherAlgorithms.pElements[0] : 0,
               cp.ConnectParameters.UnicastCipherAlgorithms.ElementCount, cp.ConnectParameters.ConnectionSettings.MFPEnabled, cp.PreferredBSSEntryList.ElementCount);
        for (i = 0; i < cp.ConnectParameters.AuthenticationAlgorithms.ElementCount; i++) {
            WDI_AUTH_ALGORITHM a = cp.ConnectParameters.AuthenticationAlgorithms.pElements[i];

            if (a == WDI_AUTH_ALGO_RSNA_PSK)
                c->wantPsk = TRUE;
            else if (a == WDI_AUTH_ALGO_WPA3_SAE)
                c->wantSae = TRUE;
            else if (a == WDI_AUTH_ALGO_80211_OPEN)
                open = TRUE;
        }
        if (c->wantPsk || c->wantSae)
            c->secure = TRUE;
        else if (!open)
            st = STATUS_NOT_SUPPORTED;
    }
    CleanupParsedWdiTaskConnectToIhv(&cp);
    if (NT_SUCCESS(st))
        st = ObwConnTake(f, pick);
    if (NT_SUCCESS(st) && c->secure) {
        if (NT_SUCCESS(st)) {
            if (f->sec.valid && ObwMs() - f->sec.at <= OBW_SEC_MS && f->sec.ssidLen == c->ssidLen && !memcmp(f->sec.ssid, c->ssid, c->ssidLen)) {
                /* a profile with <IHV><security>: the extension gave the key in its pre-association. It stays for Windows' retries (ObwSecWipe has the ends). */
                c->ihv = TRUE;
                RtlCopyMemory(f->auth.pmk, f->sec.pmk, 32);
                RtlCopyMemory(f->pass, f->sec.pass, sizeof f->pass);
                f->passLen = f->sec.passLen;
            } else if (!c->wantPsk) {
                ObwLog(f, "connect: refused: a WPA3 profile with Microsoft's security (Windows would run SAE itself). Delete it and connect from the network list");
                st = STATUS_NOT_SUPPORTED;
            }
        }
        if (NT_SUCCESS(st))
            ObwLog(f, "connect: %s; Windows names%s%s", c->ihv ? "the key came ahead from the IHV extension" : "no key from the IHV extension: it is asked for the profile's",
                   c->wantPsk ? " WPA2-PSK" : "", c->wantSae ? " WPA3-SAE" : "");
    }
    if (!NT_SUCCESS(st)) { /* a task that cannot even start is a failed one for the ladder */
        obw_sup_task_failed(&f->sup, ObwMs(), f->keyBad);
        if (obw_ring_nth(++f->nTaskFail))
            ObwRing(f, OBW_RE_TASKFAIL, (u32)st, 0, f->nTaskFail, FALSE);
        RtlSecureZeroMemory(c, sizeof *c);
        return st;
    }
    c->port = (u16)obw_g16(in);
    c->tx = obw_g32(in + 8);
    c->jp.start = ObwMs();
    c->jp.pref = f->prefBand;
    c->state = OBW_C_NEXT; /* the step joins, after M3 and after the end of what the firmware may still be leaving */
    if (c->secure && !c->ihv) {
        c->state = OBW_C_WAIT_KEY;
        for (i = 0; i < OBW_MSK_N; i++)
            if (f->msk[i].used && f->msk[i].ssidLen == c->ssidLen && !memcmp(f->msk[i].ssid, c->ssid, c->ssidLen)) {
                RtlCopyMemory(f->auth.pmk, f->msk[i].pmk, 32);
                RtlCopyMemory(f->pass, f->msk[i].pass, sizeof f->pass);
                f->passLen = f->msk[i].passLen;
                c->state = OBW_C_NEXT;
            }
    }
    return STATUS_SUCCESS;
}

/* ---- WDI ---- */
static VOID ObwStopScan(POBW_FDO f, NTSTATUS status)
{
    u32 rl, st;
    u8 h = f->scanHandle;

    if (!f->scanActive)
        return;
    f->scanStatus = status; /* what the ScanComplete "stopped" will end the task with */
    (void)ObwCmd(f, "AciStopScan", 0x10001, &h, 1, &rl, &st);
    if (f->scanActive && f->scanDeadline > ObwMs() + 1000)
        f->scanDeadline = ObwMs() + 1000;
}

/* WDI_TASK_SCAN: M3 = the firmware took the scan; M4 comes from ObwScanEnd */
static NTSTATUS ObwWdiScan(POBW_FDO f, const u8 *in, u32 inLen)
{
    u8 ch[OBW_CH_MAX][2], body[0x0e + 5 + 4 * OBW_CH_MAX + 9];
    u32 n, bl, rl, st;
    NTSTATUS s;

    if (f->scanActive)
        return STATUS_DEVICE_BUSY;
    if (!f->radioOn)
        return STATUS_DEVICE_NOT_READY;
    n = obw_scan_channels(in + OBW_WDI_HDR, inLen - OBW_WDI_HDR, (const u8 (*)[2])f->hwCh, f->nHwCh, ch);
    if (!n)
        return STATUS_INVALID_PARAMETER;
    f->scanHandle = (u8)(f->scanHandle % 31u + 1u);
    /* active once the country is set; passive (nothing is transmitted) while it is the firmware's default or with Tune 0x80 */
    obw_scan_order(ch, n, f->prefBand); /* the preferred band first: Windows ends a connect scan at the first good candidate */
    bl = obw_scan_body(body, f->scanHandle, !f->active, (const u8 (*)[2])ch, n);
    s = ObwCmd(f, "AciStartScanNew", 0x1000f, body, bl, &rl, &st);
    if (!NT_SUCCESS(s) || st) {
        ObwLog(f, "scan %u of %u channels refused: 0x%08x status %u", f->scanHandle, n, s, st);
        return NT_SUCCESS(s) ? STATUS_UNSUCCESSFUL : s;
    }
    f->nScan++;
    f->scanActive = TRUE;
    f->scanStatus = STATUS_SUCCESS;
    f->scanPort = (u16)obw_g16(in);
    f->scanTx = obw_g32(in + 8);
    f->scanAt = ObwMs();
    f->scanDeadline = f->scanAt + n * (OBW_DWELL_MS + 40u) + 3000u;
    f->scanFirst[0] = f->scanFirst[1] = f->scanFirst[2] = 0xffffffffu;
    if (f->nScan <= 20)
        ObwLog(f, "scan %u started (%s): %u channels, the first %u/%u, port %u transaction %u", f->scanHandle, f->active ? "active" : "passive", n, ch[0][0], ch[0][1],
               f->scanPort, f->scanTx);
    return STATUS_SUCCESS;
}

/* one WDI request (under the lock). A task answers twice: WifiRequestComplete (M3), then its completion indication (M4). */
static VOID ObwWdi(POBW_FDO f, WIFIREQUEST req)
{
    UINT inLen = 0, outLen = 0;
    const u8 *in = (const u8 *)WifiRequestGetInOutBuffer(req, &inLen, &outLen);
    UINT16 id = WifiRequestGetMessageId(req), done = 0;
    NTSTATUS st = STATUS_NOT_SUPPORTED;
    u16 port;
    u32 tx, o = 0, type, vl;
    const u8 *v;
    u8 tlv[8];

    if (!in || inLen < OBW_WDI_HDR) {
        WifiRequestComplete(req, STATUS_INVALID_PARAMETER, 0);
        return;
    }
    port = (u16)obw_g16(in);
    tx = obw_g32(in + 8);
    switch (id) {
    case WDI_TASK_SCAN:
        st = ObwWdiScan(f, in, inLen);
        break;
    case WDI_TASK_CONNECT:
        st = ObwWdiConnect(f, in, inLen);
        break;
    case WDI_TASK_DISCONNECT:
        WifiRequestComplete(req, STATUS_SUCCESS, OBW_WDI_HDR);
        ObwLog(f, "wdi disconnect: port %u transaction %u, connection state %lu", port, tx, f->conn.state);
        if (f->conn.state == OBW_C_UP) {
            u8 body[0x10];
            u32 rl, cs;

            f->left = TRUE;
            if (obw_ring_nth(f->nFlap))
                ObwRing(f, OBW_RE_LEFT, 0, (u32)((ObwMs() - f->sup.upAt) / 1000), 0, TRUE);
            f->linkUp = FALSE;
            f->evDisc = FALSE;
            (void)ObwCmd(f, "AciDisconnect", 0x20001, body, obw_disconnect_body(body, 3), &rl, &cs);
            f->conn.discPort = port;
            f->conn.discTx = tx;
            f->conn.state = OBW_C_LEAVING;
            f->conn.deadline = ObwMs() + 2000;
        } else {
            ObwDrop(f, "a disconnect task");
            ObwIndicate(f, WDI_INDICATION_DISCONNECT_COMPLETE, port, tx, STATUS_SUCCESS, NULL, 0);
        }
        return;
    case WDI_TASK_SET_RADIO_STATE: {
        BOOLEAN on = f->radioOn;

        while (obw_tlv_next(in + OBW_WDI_HDR, inLen - OBW_WDI_HDR, &o, &type, &v, &vl))
            if (type == OBW_TLV_RADIO_PARAMS && vl >= 1)
                on = v[0] != 0;
        st = STATUS_SUCCESS;
        done = WDI_INDICATION_SET_RADIO_STATE_COMPLETE;
        WifiRequestComplete(req, st, OBW_WDI_HDR);
        if (on != f->radioOn) {
            /* software radio: off ends a scan and refuses new ones. Nothing else transmits in this stage (no connection), so the interface stays started. */
            if (!on) {
                ObwStopScan(f, STATUS_SUCCESS);
                ObwDrop(f, "radio off");
            }
            f->radioOn = on;
            ObwRing(f, OBW_RE_RADIO, 0, on, 0, FALSE);
            obw_tlv(tlv, OBW_TLV_RADIO_STATE, 2);
            tlv[4] = 1;
            tlv[5] = on;
            ObwIndicate(f, WDI_INDICATION_RADIO_STATUS, port, 0, STATUS_SUCCESS, tlv, 6);
        }
        ObwLog(f, "wdi radio state: software %u", on);
        ObwIndicate(f, done, port, tx, STATUS_SUCCESS, NULL, 0);
        return;
    }
    case WDI_TASK_DOT11_RESET:
        ObwStopScan(f, STATUS_SUCCESS);
        ObwDrop(f, "dot11 reset");
        WifiRequestComplete(req, STATUS_SUCCESS, OBW_WDI_HDR);
        ObwIndicate(f, WDI_INDICATION_DOT11_RESET_COMPLETE, port, tx, STATUS_SUCCESS, NULL, 0);
        ObwLog(f, "wdi dot11 reset: port %u", port);
        return;
    case WDI_ABORT_TASK:
        /* WDI_TLV_CANCEL_PARAMETERS 0x2b: {u32 original message, u32 original transaction, u16 port} */
        while (obw_tlv_next(in + OBW_WDI_HDR, inLen - OBW_WDI_HDR, &o, &type, &v, &vl))
            if (type == 0x2b && vl >= 8 && f->scanActive && obw_g32(v) == WDI_TASK_SCAN && obw_g32(v + 4) == f->scanTx)
                ObwStopScan(f, STATUS_NDIS_REQUEST_ABORTED);
            else if (type == 0x2b && vl >= 8 && obw_g32(v) == WDI_TASK_CONNECT && obw_g32(v + 4) == f->conn.tx &&
                     (f->conn.state == OBW_C_START || f->conn.state == OBW_C_WAIT_KEY || f->conn.state == OBW_C_JOINING || f->conn.state == OBW_C_NEXT))
                ObwDrop(f, "the connect task was aborted");
        st = STATUS_SUCCESS;
        break;
    case WDI_IHV_REQUEST: { /* a message of obwlanihv.dll (Dot11ExtNicSpecificExtension) in WDI_TLV_IHV_DATA; the reply goes back in the same TLV */
        u8 rsp[4 + OBW_IHV_STATE_LEN];
        u32 n = 0;

        while (!n && obw_tlv_next(in + OBW_WDI_HDR, inLen - OBW_WDI_HDR, &o, &type, &v, &vl))
            if (type == OBW_IHV_TLV) {
                n = ObwIhvRequest(f, v, vl, rsp + 4);
                RtlSecureZeroMemory((u8 *)v, vl); /* the request may carry a key: nothing of it stays in Windows' buffer */
            }
        if (!n)
            break;
        obw_tlv(rsp, OBW_IHV_TLV, n);
        if (outLen >= OBW_WDI_HDR + 4 + n) {
            RtlCopyMemory((u8 *)in + OBW_WDI_HDR, rsp, 4 + n);
            WifiRequestComplete(req, STATUS_SUCCESS, OBW_WDI_HDR + 4 + n);
        } else {
            ObwLog(f, "ihv: a reply of %u bytes does not fit the request's buffer (in %u out %u)", n, inLen, outLen);
            WifiRequestComplete(req, STATUS_SUCCESS, OBW_WDI_HDR);
        }
        return;
    }
    case WDI_SET_ADD_CIPHER_KEYS: /* the keys of the local handshake: the firmware holds the real ones (spec 6.4.6), these are accepted and not kept */
    case WDI_SET_DELETE_CIPHER_KEYS:
    case WDI_SET_DEFAULT_KEY_ID:
    case WDI_SET_ADAPTER_CONFIGURATION: /* the address is the machine's own, the rest is policy */
    case WDI_SET_RECEIVE_PACKET_FILTER:
    case WDI_SET_MULTICAST_LIST:
    case WDI_SET_PRIVACY_EXEMPTION_LIST:
    case WDI_SET_CONNECTION_QUALITY:
    case WDI_SET_FLUSH_BSS_ENTRY: /* the BSS list is the system's (BSSListCachemanagement 0) */
    case WDI_GET_BSS_ENTRY_LIST:
    case WDI_SET_END_DWELL_TIME:
    case WDI_SET_ADVERTISEMENT_INFORMATION:
        st = STATUS_SUCCESS;
        break;
    default:
        break;
    }
    f->nWdi++;
    if (f->nWdi <= 120 || (!NT_SUCCESS(st) && id == WDI_TASK_SCAN) || id == WDI_TASK_CONNECT || (f->conn.state != OBW_C_IDLE && id != WDI_TASK_SCAN && f->nWdiConn++ < 150))
        ObwLog(f, "wdi %u port %u transaction %u in %u out %u: 0x%08x", id, port, tx, inLen, outLen, st);
    WifiRequestComplete(req, st, OBW_WDI_HDR);
}

/* any IRQL up to DISPATCH_LEVEL: the request waits for the work item */
VOID ObwSendCommand(WDFDEVICE device, WIFIREQUEST req)
{
    POBW_FDO f = ObwGet(device);
    KIRQL irql;
    BOOLEAN full;

    KeAcquireSpinLock(&f->reqLock, &irql);
    full = f->reqHead - f->reqTail >= OBW_REQ_N;
    if (!full)
        f->req[f->reqHead++ % OBW_REQ_N] = req;
    KeReleaseSpinLock(&f->reqLock, irql);
    if (full) {
        ObwLog(f, "wdi %u: the request queue is full", WifiRequestGetMessageId(req));
        WifiRequestComplete(req, STATUS_INSUFFICIENT_RESOURCES, 0);
        return;
    }
    WdfWorkItemEnqueue(f->work);
}

VOID ObwWork(WDFWORKITEM work)
{
    POBW_FDO f = ObwGet((WDFDEVICE)WdfWorkItemGetParentObject(work));
    WIFIREQUEST req;
    KIRQL irql;

    WdfWaitLockAcquire(f->lock, NULL);
    for (;;) {
        req = NULL;
        KeAcquireSpinLock(&f->reqLock, &irql);
        if (f->reqTail != f->reqHead)
            req = f->req[f->reqTail++ % OBW_REQ_N];
        KeReleaseSpinLock(&f->reqLock, irql);
        if (!req)
            break;
        ObwWdi(f, req);
    }
    ObwPump(f);
    if (f->scanActive && ObwMs() > f->scanDeadline)
        ObwScanEnd(f, f->scanStatus, "no ScanComplete in time");
    ObwStep(f);
    WdfWaitLockRelease(f->lock);
}

BOOLEAN ObwIsr(WDFINTERRUPT intr, ULONG messageId)
{
    POBW_FDO f = ObwGet(WdfInterruptGetDevice(intr));

    InterlockedIncrement(&f->nIsr);
    InterlockedIncrement(&f->nMsg[messageId % OBW_NMSG]);
    WdfInterruptQueueDpcForIsr(intr);
    return TRUE; /* a message interrupt is never shared; EL2 raises it for every interrupt of the port, so a spurious one is normal */
}

VOID ObwDpc(WDFINTERRUPT intr, WDFOBJECT device)
{
    POBW_FDO f = ObwGet((WDFDEVICE)device);

    UNREFERENCED_PARAMETER(intr);
    InterlockedIncrement(&f->nDpc);
    KeSetEvent(&f->irqEvt, IO_NO_INCREMENT, FALSE);
    if (f->rxOpen && *ObwIdx(f, OBW_IDX_CR_HEAD, OBW_SLOT_DRX_CR) != f->drxCrTail) {
        f->nDpcRx++;
        if (f->rxNotify)
            f->nDpcRxNote++;
    }
    ObwNotifyQueues(f, FALSE);
    WdfWorkItemEnqueue(f->work);
}

/* ---- supervision (core/obwlan_sup.h has the rules; under the lock, from the watchdog) ---- */
/* The firmware is gone: it left its os stage, or two commands in a row without a response. What waits for it ends, and Windows hears that there is no link. */
static VOID ObwFault(POBW_FDO f, ULONG ex)
{
    ULONG ipc = ObwRd(f, OBW_R_IPC_STATUS);

    f->fault = TRUE;
    ObwLog(f, "the firmware is gone: exec_stage %lu ipc_status %lu, %u command(s) without a response, the last 0x%x; a reset of the function is %s", ex, ipc, f->cmdLost, f->lastCmd,
           f->resetOffer ? "offered" : "not offered: only a reboot brings it back unless it answers again");
    ObwRingDev(f, OBW_RE_FAULT, ex, ipc, f->lastCmd);
    ObwScanEnd(f, STATUS_UNSUCCESSFUL, "the firmware is gone");
    if (f->conn.state == OBW_C_UP)
        ObwLinkGone(f, 6, ex);
    else
        ObwDrop(f, "the firmware is gone");
    f->leaveEnd = 0;
    if (ex != OBW_EXEC_OS) {
        f->up = FALSE;
        if (f->adapter)
            ObwIndicate(f, WDI_INDICATION_FIRMWARE_STALLED, f->portId, 0, STATUS_SUCCESS, NULL, 0);
    }
}

/* Does the firmware answer again? One command, when its stage is the os stage (again) and it still runs this instance's transport (ipc_status 2); then what it still has of
 * the old link is closed and its interface starts anew. */
static VOID ObwProbe(POBW_FDO f)
{
    BOOLEAN was = f->up;
    u32 rl, st, i;
    u8 m[4];

    if (!f->attached || ObwRd(f, OBW_R_EXEC_STAGE) != OBW_EXEC_OS || ObwRd(f, OBW_R_IPC_STATUS) != 2)
        return;
    f->up = f->probing = TRUE;
    if (NT_SUCCESS(ObwCmd(f, "AciGetVersion", 0x0000, NULL, 0, &rl, &st))) {
        f->fault = FALSE;
        ObwLog(f, "the firmware answers again");
        ObwRing(f, OBW_RE_ANSWERS, st, f->sup.probes, 0, FALSE);
        (void)ObwLeave(f);
        for (i = 0; i < OBW_DTX_RINGS; i++)
            if (f->staleRings >> i & 1)
                (void)ObwMsg(f, "close a data-tx ring of the old link", m, obw_ring_close(m, 3, f->dtx[i].id));
        f->staleRings = 0;
        (void)ObwIfaceRestart(f);
    } else
        f->up = was;
    f->probing = FALSE;
}

/* Once a second: is the link alive, and without one, what is the next step (OBW_SA_*)? TRUE: the device has to restart (ObwRestart, without the lock). */
static BOOLEAN ObwSupervise(POBW_FDO f)
{
    ULONGLONG now = ObwMs();
    struct obw_sup_in in;
    u32 act, hand = f->supHand, why, fly, done, fail;
    KIRQL irql;

    f->supHand = 0;
    if (f->stopping || !f->bar)
        return FALSE;
    if (f->restarting) {
        if (now - f->devAt < 60000)
            return FALSE;
        f->restarting = FALSE; /* this instance is still here: Windows did not restart it. Everything else goes on */
        ObwLog(f, "the restart of the device did not come");
        ObwRingDev(f, OBW_RE_DEVICE, 2, f->devs, 0);
    }
    if (!f->fault && f->up) {
        ULONG ex = ObwStage(f);

        if (ex != OBW_EXEC_OS || f->cmdLost >= OBW_LOST_CMDS)
            ObwFault(f, ex);
    }
    if (f->conn.state == OBW_C_UP && f->up) {
        BOOLEAN took;
        u32 sent;

        KeAcquireSpinLock(&f->txLock, &irql);
        took = ObwDtxReap(f); /* what the chip has completed counts, also while Windows runs no queue */
        fly = f->txOpen ? OBW_DTX_BUFS - f->txFreeN : 0;
        sent = f->nTxFrames;
        done = f->nTxDone;
        fail = f->nTxFail;
        KeReleaseSpinLock(&f->txLock, irql);
        if (took) /* a queue that waits for room hears of it: the completions it would have seen in the ring are gone from there */
            ObwNotifyQueues(f, TRUE);
        why = obw_lw_tick(&f->lw, now, fly, sent, done, fail, f->nRxFrames);
        if (hand & OBW_ST_DEAD)
            ObwLinkGone(f, 7, 0);
        else if (why && (f->supAllow & OBW_SUP_WATCH))
            ObwLinkGone(f, 2 + why, fly);
    }
    if (f->devs && obw_sup_good(&f->sup, now)) { /* the restarts have helped */
        f->devs = 0;
        ObwSupSave(f, FALSE);
    }
    RtlZeroMemory(&in, sizeof in);
    in.now = now;
    in.devs = f->devs;
    in.devAt = f->devAt;
    in.busy = f->conn.state != OBW_C_IDLE || f->scanActive;
    in.radio = f->radioOn;
    in.left = f->left;
    in.known = f->wantTag != 0;
    in.seen = f->wantTag && f->wantAt && now - f->wantAt < OBW_SEEN_MS;
    in.air = f->airAt && now - f->airAt < OBW_AIR_MS;
    in.fault = f->fault;
    if (f->fault) /* offered by EL2, or done by whoever: a fresh function under this instance */
        in.reset = f->resetOffer || (ObwRd(f, OBW_R_EXEC_STAGE) == OBW_EXEC_OS && ObwRd(f, OBW_R_IPC_STATUS) == 0);
    act = obw_sup_tick(&f->sup, &in, f->supAllow);
    if (hand & (OBW_ST_DEVICE | OBW_ST_RESET)) {
        f->askReset = (hand & OBW_ST_RESET) != 0;
        act = OBW_SA_DEVICE;
    } else if (act == OBW_SA_DEVICE && !f->fault) {
        /* the next instance can only start with a firmware that answers. One that does not is a fault, and the next seconds find that out */
        if (!NT_SUCCESS(ObwCmd(f, "AciGetVersion", 0x0000, NULL, 0, &fly, &done)))
            act = OBW_SA_NONE;
    } else if ((hand & OBW_ST_IFACE) && f->conn.state == OBW_C_IDLE)
        act = OBW_SA_IFACE;
    else if (hand & OBW_ST_ASK)
        act = OBW_SA_ASK;
    switch (act) {
    case OBW_SA_ASK:
        f->nAsk++;
        ObwLog(f, "no link and no connect task from Windows for %llu s: Windows is asked for one (%u)", (now - f->sup.taskAt) / 1000, f->nAsk);
        if (obw_ring_nth(f->nAsk))
            ObwRing(f, OBW_RE_ASK, 0, f->nAsk, (u32)((now - f->sup.downAt) / 1000), FALSE);
        ObwIhvEvent(f, OBW_IHV_EV_RECONNECT, 0, 0, 0);
        break;
    case OBW_SA_WHY:
        ObwLog(f, "Windows ended the link: the extension is asked whether a cable is the reason");
        ObwIhvEvent(f, OBW_IHV_EV_RECONNECT, 0, 0, OBW_IHV_R_LEFT);
        break;
    case OBW_SA_IFACE:
        ObwLog(f, "no link for %llu s, %u connect task(s) failed: the firmware's interface is restarted", (now - f->sup.downAt) / 1000, f->sup.fails);
        fail = !ObwIfaceRestart(f);
        if (obw_ring_nth(f->sup.ifaces))
            ObwRing(f, OBW_RE_IFACE, fail, f->sup.fails, (u32)((now - f->sup.downAt) / 1000), FALSE);
        break;
    case OBW_SA_PROBE:
        ObwProbe(f);
        break;
    default:
        break;
    }
    return act == OBW_SA_DEVICE;
}

/* The device restarts (without the lock): the framework has pci.sys take the device away and find it again, D0 exit and release hardware park the transport, and the next
 * instance takes it over. With a dead firmware, on the third restart without a link, or by hand, the next instance resets the chip's function when EL2 offers it. */
static VOID ObwRestart(POBW_FDO f)
{
    BOOLEAN reset;

    WdfWaitLockAcquire(f->lock, NULL);
    f->restarting = TRUE;
    f->devs++;
    f->devAt = ObwMs();
    reset = f->fault || f->askReset || f->devs >= 3;
    ObwLog(f, "the device is restarted (%lu since the last good link)%s: %llu s without a link, %u connect task(s) failed, %u question(s) to Windows", f->devs,
           reset && f->resetOffer ? " with a reset of the chip's function" : "", (f->devAt - f->sup.downAt) / 1000, f->sup.fails, f->sup.asks);
    ObwRingDev(f, OBW_RE_DEVICE, f->fault, f->devs, (u32)((f->devAt - f->sup.downAt) / 1000));
    ObwSupSave(f, reset);
    WdfWaitLockRelease(f->lock);
    ObwFlush(f);
    WdfDeviceSetFailed(f->device, WdfDeviceFailedAttemptRestart);
}

/* a join or a leave has had its time: the work item looks at the connection */
VOID ObwWake(WDFTIMER timer)
{
    WdfWorkItemEnqueue(ObwGet((WDFDEVICE)WdfTimerGetParentObject(timer))->work);
}

/* the watchdog, once a second at PASSIVE_LEVEL: a lost interrupt, an overdue scan, the supervision, the log, the raw command */
VOID ObwTimer(WDFTIMER timer)
{
    POBW_FDO f = ObwGet((WDFDEVICE)WdfTimerGetParentObject(timer));
    BOOLEAN restart;

    f->ticks++;
    if (f->ticks % 5 == 0)
        f->pollRssi = TRUE;
    ObwNotifyQueues(f, TRUE); /* a lost interrupt must not stall the data path */
    WdfWorkItemEnqueue(f->work);
    WdfWaitLockAcquire(f->lock, NULL);
    ObwRaw(f);
    restart = ObwSupervise(f);
    WdfWaitLockRelease(f->lock);
    if (restart)
        ObwRestart(f);
    ObwFlush(f);
    if (!f->stopping)
        WdfTimerStart(timer, WDF_REL_TIMEOUT_IN_MS(1000));
}

/* While a link is up, every 5 ms: frames or completions that wait in a ring while Windows' queue sleeps on its notification (an interrupt that did not arrive, or
 * arrived before the notification was armed) are told to the queue; counted as "kick". One-shot, re-armed here while the link is up; ObwLinkUp starts it. */
VOID ObwFast(WDFTIMER timer)
{
    POBW_FDO f = ObwGet((WDFDEVICE)WdfTimerGetParentObject(timer));

    if (!f->linkUp || !f->up || f->stopping)
        return;
    if ((f->rxNotify && f->rxOpen && *ObwIdx(f, OBW_IDX_CR_HEAD, OBW_SLOT_DRX_CR) != f->drxCrTail) ||
        (f->txNotify && f->txCrOpen && *ObwIdx(f, OBW_IDX_CR_HEAD, OBW_SLOT_DTX_CR) != f->dtxCrTail)) {
        f->nKick++;
        ObwNotifyQueues(f, FALSE);
    }
    WdfTimerStart(timer, WDF_REL_TIMEOUT_IN_MS(f->tune & OBW_TUNE_FAST_1MS ? 1 : 5));
}

NTSTATUS ObwD0Entry(WDFDEVICE device, WDF_POWER_DEVICE_STATE previous)
{
    POBW_FDO f = ObwGet(device);

    ObwLog(f, "d0 entry from %d, transport %s", previous, f->up ? "up" : "down");
    /* EL2 hides the function's power management capability: a D3 of Windows (sleep, an idle device) does not reach the chip, the transport runs on and this
     * instance goes on with it. Only when the whole machine was off meanwhile (hibernation: EL2 booted the chip again) is the function fresh under a context
     * that says "up": then it is started again. */
    if (f->up && f->bar) {
        ULONG ex = ObwRd(f, OBW_R_EXEC_STAGE), ipc = ex == OBW_EXEC_OS ? ObwRd(f, OBW_R_IPC_STATUS) : 0xff;

        if (ex == OBW_EXEC_OS && ipc == 0) {
            NTSTATUS st;

            ObwLog(f, "d0 entry: the function is fresh (ipc_status 0) under a running context: started again");
            WdfWaitLockAcquire(f->lock, NULL);
            f->up = f->attached = FALSE;
            f->linkUp = FALSE;
            st = ObwStart(f, FALSE);
            f->settle = FALSE;
            if (!NT_SUCCESS(st)) {
                f->up = FALSE;
                f->fault = TRUE; /* the watchdog goes on from here */
            }
            WdfWaitLockRelease(f->lock);
            ObwLog(f, "d0 entry: start 0x%08x, transport %s", st, f->up ? "up" : "down");
        }
    }
    obw_sup_start(&f->sup, ObwMs());
    f->left = f->restarting = f->sysDown = FALSE;
    f->stopping = FALSE;
    WdfTimerStart(f->timer, WDF_REL_TIMEOUT_IN_MS(1000));
    return STATUS_SUCCESS;
}

NTSTATUS ObwD0Exit(WDFDEVICE device, WDF_POWER_DEVICE_STATE target)
{
    POBW_FDO f = ObwGet(device);
    ULONGLONG t0;

    f->sysDown = WdfDeviceGetSystemPowerAction(device) != PowerActionNone;
    f->stopping = TRUE;
    WdfTimerStop(f->timer, TRUE);
    WdfTimerStop(f->timer, TRUE); /* a callback that was running may have armed it once more before it saw the flag */
    WdfTimerStop(f->fast, TRUE);
    WdfTimerStop(f->fast, TRUE);
    WdfTimerStop(f->wake, TRUE);
    WdfWorkItemFlush(f->work);
    WdfTimerStop(f->wake, TRUE); /* the last step may have armed it */
    WdfWaitLockAcquire(f->lock, NULL);
    t0 = ObwMs();
    ObwStopScan(f, STATUS_SUCCESS);
    ObwScanEnd(f, STATUS_SUCCESS, "d0 exit");
    ObwRingDev(f, OBW_RE_STOP, (u32)target, f->conn.state, f->restarting);
    ObwDrop(f, "d0 exit");
    /* the leave is given its time before the power goes. It does not spare the next join a refusal: an access point answered with status 30 ten seconds after a leave that had been
     * completed (driver log of 2026-11-17); what helps is asking again (obw_jp_*) */
    while (f->leaveEnd && f->up && !f->fault && ObwMs() - t0 < 500) {
        ObwSleep1(f);
        ObwPump(f);
    }
    ObwSupSave(f, f->restarting && (f->fault || f->askReset || f->devs >= 3));
    WdfWaitLockRelease(f->lock);
    ObwLog(f, "d0 exit to %d", target); /* the rings stay as they are: the function is not reset, and its interrupts wait in the rings until D0 */
    ObwFlush(f);
    return STATUS_SUCCESS;
}

/* ---- the network adapter's queues. Windows runs a Native 802.11 adapter: both queues carry 802.11 data frames, the firmware Ethernet II (obwlan_core.h). ---- */
/* a queue whose notification is armed is told that its callback has work (force: without looking at the armed flag's reason, e.g. from the watchdog) */
static VOID ObwNotifyQueues(POBW_FDO f, BOOLEAN force)
{
    KIRQL irql;

    UNREFERENCED_PARAMETER(force);
    KeAcquireSpinLock(&f->qLock, &irql);
    if (f->rxq && InterlockedExchange(&f->rxNotify, 0))
        NetRxQueueNotifyMoreReceivedPacketsAvailable(f->rxq);
    if (f->txq && InterlockedExchange(&f->txNotify, 0))
        NetTxQueueNotifyMoreCompletedPacketsAvailable(f->txq);
    KeReleaseSpinLock(&f->qLock, irql);
}

/* one frame from Windows (txLock held): 0 = taken or dropped, 1 = no room now */
static int ObwDtxSend(POBW_FDO f, const u8 *frame, u32 n)
{
    OBW_DTX *r;
    u8 *buf, *e;
    u32 len, tid, ac, fly, off = f->tune & OBW_TUNE_TX_OFF2 ? 2u : 0u;
    u16 b;

    if (!f->txFreeN)
        return 1;
    b = f->txFree[f->txFreeN - 1];
    buf = f->txVa + (u32)b * OBW_DATA_SZ + off;
    if (off)
        buf[-2] = buf[-1] = 0;
    len = obw_dot11_to_eth(frame, n, buf, OBW_DATA_SZ - off, &tid);
    if (f->nTxLog < 12) {
        f->nTxLog++;
        ObwLog(f, "tx from Windows: %u bytes, fc %02x %02x, tid %u -> %u bytes Ethernet, to %02x:%02x:%02x:%02x:%02x:%02x type %02x%02x, link %u", n, frame[0], n > 1 ? frame[1] : 0,
               tid, len, buf[0], buf[1], buf[2], buf[3], buf[4], buf[5], buf[12], buf[13], f->linkUp);
    }
    if (len < 14) {
        f->nTxDrop++;
        return 0;
    }
    if (buf[12] == 0x88 && buf[13] == 0x8e) { /* Windows' supplicant: the local handshake takes it, it is never transmitted */
        f->nEapTx++;
        if (!f->eapTxLen && len <= OBW_EK_MAX) {
            RtlCopyMemory(f->eapTx, buf, len);
            f->eapTxLen = len;
            WdfWorkItemEnqueue(f->work);
        }
        return 0;
    }
    if (!f->linkUp) {
        f->nTxDrop++;
        return 0;
    }
    /* toward its access point every frame of a station is unicast: all of them go on the rings of the BSSID (run wifi3-g1: status 0 there), the ring of the
     * frame's access category as macOS does (AppleWLANDataTxSubmissionQueueSTA::dequeuePackets): Windows' 802.1p priority when nwifi wrote a QoS header, else the
     * precedence bits of the IP header */
    ac = obw_up_ac(tid ? tid : obw_eth_up(buf, len));
    r = &f->dtx[f->dtx[0].id == OBW_ID_DTX_EAPOL || ((buf[0] & 1) && (f->tune & OBW_TUNE_TX_MC)) ? 0 : 1 + ac];
    if (!r->open) {
        ac = 0;
        r = &f->dtx[1];
    }
    fly = (u32)(r->head - r->done) & (OBW_DTX_N - 1u);
    if (fly >= (f->tune & OBW_TUNE_TX_SHALLOW ? 255u : OBW_DTX_N - 1u))
        return 1;
    if (fly + 1 > f->txPeak)
        f->txPeak = fly + 1;
    f->nTxAc[ac]++;
    f->txFreeN--;
    e = f->va + OBW_DTX_TR + (u32)(r - f->dtx) * OBW_DTX_N * 32u + r->head * 32u;
    obw_td(e, len + off, f->txDev + (u32)b * OBW_DATA_SZ, r->head);
    /* macOS: flags 3 on every data transfer, buffer + "header / footer data present" (tr_controller::enqueue_transfer 0x28e234: the Wi-Fi packet always names a footer) */
    e[0] = (u8)(f->tune & OBW_TUNE_TX_TD1 ? 1 : 3);
    /* the transfer footer (spec 3.2). Bits 15..17 are the packet protocol, not an access category: 4 = Ethernet II, which the chip translates (destination into
     * address 3, LLC/SNAP inserted); macOS writes 4 on every station frame (AirshipIPCAdapter::getPacketProtocol 27.0.1 0x9e7054, 6 for AWDL where the host builds
     * the LLC body). With 0 the chip transmits the buffer as the raw frame body under the link's own addresses (runs wifi4, wifi5-a1). Tune 0x4000: a relative
     * lifetime (type 6 in bits 27..29, microseconds) */
    obw_p64(e + 16, (u64)(f->tune & OBW_TUNE_TX_AC0 ? r->ac : 4u) << 15 | (f->tune & OBW_TUNE_TX_LIFE ? 6ull << 27 : 0) |
                        (f->tune & OBW_TUNE_TX_POL1 ? 1ull << 60 | 1ull << 48 : 0) | (f->tune & OBW_TUNE_TX_ENC9 ? 1ull << 9 : 0));
    obw_p64(e + 24, f->tune & OBW_TUNE_TX_LIFE ? 2000000ull : 0);
    if (f->txFootLen == 16) {
        u32 k;

        for (k = 0; k < 16; k++)
            e[16 + k] |= f->txFoot[k];
    }
    if (f->nTxElLog < 6) {
        char hx[3 * 32 + 4];

        f->nTxElLog++;
        ObwHex(hx, sizeof hx, e, 32);
        ObwLog(f, "tx element: ring %u, from %02x:%02x:%02x:%02x:%02x:%02x, %s", r->id, buf[6], buf[7], buf[8], buf[9], buf[10], buf[11], hx);
    }
    r->bufOf[r->head] = b;
    r->head = obw_next(r->head, OBW_DTX_N);
    r->dirty = TRUE;
    f->nTxFrames++;
    return 0;
}

VOID ObwTxAdvance(NETPACKETQUEUE q)
{
    OBW_Q *c = ObwQGet(q);
    POBW_FDO f = c->f;
    NET_RING_COLLECTION const *rc = NetTxQueueGetRingCollection(q);
    NET_RING *pr = NetRingCollectionGetPacketRing(rc), *fr = NetRingCollectionGetFragmentRing(rc);
    UINT32 pi = pr->BeginIndex, i;
    BOOLEAN kick = FALSE;
    KIRQL irql;

    KeAcquireSpinLock(&f->txLock, &irql);
    ObwDtxReap(f);
    for (; pi != pr->EndIndex; pi = NetRingIncrementIndex(pr, pi)) {
        NET_PACKET *p = NetRingGetPacketAtIndex(pr, pi);
        UINT32 fi = p->FragmentIndex, k;
        u32 n = 0;

        if (p->Ignore)
            continue;
        if (!f->txOpen || !f->up) {
            f->nTxDrop++;
            continue;
        }
        const u8 *src = f->txTmp;

        if (p->FragmentCount == 1) { /* the usual case: converted straight from Windows' buffer */
            NET_FRAGMENT *fg = NetRingGetFragmentAtIndex(fr, fi);

            src = (const u8 *)NetExtensionGetFragmentVirtualAddress(&c->va, fi)->VirtualAddress + fg->Offset;
            n = (u32)fg->ValidLength;
        } else
            for (k = 0; k < p->FragmentCount; k++, fi = NetRingIncrementIndex(fr, fi)) {
                NET_FRAGMENT *fg = NetRingGetFragmentAtIndex(fr, fi);
                u32 vl = (u32)fg->ValidLength;

                if (n + vl > sizeof f->txTmp) {
                    n = 0;
                    break;
                }
                RtlCopyMemory(f->txTmp + n, (u8 *)NetExtensionGetFragmentVirtualAddress(&c->va, fi)->VirtualAddress + fg->Offset, vl);
                n += vl;
            }
        if (!n || n > 2400) {
            f->nTxDrop++;
            continue;
        }
        if (ObwDtxSend(f, src, n))
            break; /* no buffer or no ring element: the packet stays, a completion brings the queue back */
    }
    for (i = 0; i < OBW_DTX_RINGS; i++)
        if (f->dtx[i].dirty) {
            f->dtx[i].dirty = FALSE;
            KeMemoryBarrier();
            *ObwIdx(f, OBW_IDX_TR_HEAD, f->dtx[i].id) = f->dtx[i].head;
            kick = TRUE;
        }
    if (kick) {
        KeMemoryBarrier();
        ObwWr(f, OBW_R_DB_TX, 1);
    }
    KeReleaseSpinLock(&f->txLock, irql);
    pr->BeginIndex = pi;
    fr->BeginIndex = pi == pr->EndIndex ? fr->EndIndex : NetRingGetPacketAtIndex(pr, pi)->FragmentIndex;
}
VOID ObwTxCancel(NETPACKETQUEUE q)
{
    NET_RING_COLLECTION const *rc = NetTxQueueGetRingCollection(q);
    NET_RING *pr = NetRingCollectionGetPacketRing(rc), *fr = NetRingCollectionGetFragmentRing(rc);

    pr->BeginIndex = pr->EndIndex; /* frames are copied when they are taken, so nothing of Windows' is held */
    fr->BeginIndex = fr->EndIndex;
}

/* measuring (rxLock held): one data-rx completion element (32 bytes: +16 the chip's 56-bit receive time stamp in 1/24 us, +28 bits 0..11 the sequence number, 12..15 the TID)
 * and the frame it names; now = this pass in the same unit */
static VOID ObwRxMeasure(POBW_FDO f, const u8 *el, const u8 *frame, ULONGLONG now)
{
    u32 sq = obw_g32(el + 28) & 0xffffu, tid = sq >> 12, d;
    ULONGLONG ts = (ULONGLONG)obw_g32(el + 16) | (ULONGLONG)(obw_g32(el + 20) & 0xffffffu) << 32, diff = (now - ts) & 0xffffffffffffffull, base, lat;

    if (!(frame[0] & 1)) { /* the access point numbers group frames apart */
        if (f->rxSeqOk[tid]) {
            d = ((sq & 0xfffu) - f->rxSeq[tid]) & 0xfffu;
            if (d >= 0x800u)
                f->nRxLate++;
            else if (d > 1)
                f->nRxAhead += d - 1;
        }
        if (!f->rxSeqOk[tid] || (((sq & 0xfffu) - f->rxSeq[tid]) & 0xfffu) < 0x800u)
            f->rxSeq[tid] = (u16)(sq & 0xfffu);
        f->rxSeqOk[tid] = 1;
    }
    if (now - f->rxBaseAt > 2u * 24000000u) { /* the smallest difference of this and of the last two-second window is "no wait" */
        f->rxBaseAt = now;
        f->rxBase[1] = f->rxBase[0];
        f->rxBase[0] = ~0ull;
    }
    if (diff < f->rxBase[0])
        f->rxBase[0] = diff;
    base = f->rxBase[1] < f->rxBase[0] ? f->rxBase[1] : f->rxBase[0];
    lat = diff - base;
    f->rxLat[lat < 6000 ? 0 : lat < 12000 ? 1 : lat < 24000 ? 2 : lat < 48000 ? 3 : lat < 96000 ? 4 : lat < 192000 ? 5 : lat < 384000 ? 6 : lat < 768000 ? 7 : 8]++;
}

VOID ObwRxAdvance(NETPACKETQUEUE q)
{
    OBW_Q *c = ObwQGet(q);
    POBW_FDO f = c->f;
    NET_RING_COLLECTION const *rc = NetRxQueueGetRingCollection(q);
    NET_RING *pr = NetRingCollectionGetPacketRing(rc), *fr = NetRingCollectionGetFragmentRing(rc);
    UINT32 pi = pr->BeginIndex, fi = fr->BeginIndex;
    BOOLEAN took = FALSE;
    KIRQL irql;
    u16 h;
    LARGE_INTEGER fq, pc = KeQueryPerformanceCounter(&fq);
    ULONGLONG now = fq.QuadPart == 24000000 ? (ULONGLONG)pc.QuadPart : (ULONGLONG)pc.QuadPart / (ULONGLONG)fq.QuadPart * 24000000ull + (ULONGLONG)pc.QuadPart % (ULONGLONG)fq.QuadPart * 24000000ull / (ULONGLONG)fq.QuadPart;

    KeAcquireSpinLock(&f->rxLock, &irql);
    h = f->rxOpen && f->up ? *ObwIdx(f, OBW_IDX_CR_HEAD, OBW_SLOT_DRX_CR) : f->drxCrTail;
    if (h >= f->drxN)
        h = f->drxCrTail;
    if (((u32)(h - f->drxCrTail) & (f->drxN - 1u)) > f->rxPeak)
        f->rxPeak = (u32)(h - f->drxCrTail) & (f->drxN - 1u);
    while (pi != pr->EndIndex && fi != fr->EndIndex) {
        NET_FRAGMENT *fg = NetRingGetFragmentAtIndex(fr, fi);
        u8 *dst = (u8 *)NetExtensionGetFragmentVirtualAddress(&c->va, fi)->VirtualAddress;
        NET_PACKET *p;
        u32 n = 0;

        if (f->injHead != f->injTail) {
            u32 k = f->injTail++ % OBW_INJ_N;

            n = obw_eth_to_dot11(f->inj[k], f->injLen[k], f->conn.bssid, 0, dst, (u32)fg->Capacity);
        } else if (f->drxCrTail != h) {
            struct obw_cd cd;

            KeMemoryBarrier();
            obw_cd(f->va + OBW_DRX_CR + f->drxCrTail * 32u, &cd);
            f->drxCrTail = obw_next(f->drxCrTail, f->drxN);
            if (!took)
                f->nRxPass++;
            took = TRUE;
            if (cd.ring != OBW_ID_DRX_TR || cd.tag >= f->drxN || !f->rxPosted[cd.tag]) {
                f->nRxBad++;
                continue;
            }
            ObwRxMeasure(f, f->va + OBW_DRX_CR + (u32)(f->drxCrTail ? f->drxCrTail - 1u : f->drxN - 1u) * 32u, f->va + OBW_DRX_BUF + (u32)cd.tag * OBW_DATA_SZ + ((cd.word >> 12) & 0xfu), now);
            /* the client word (spec 3.3): bit 7 = a frame, bits 12..15 = its offset in the buffer, bit 24 = a radiotap frame (monitor: not ours) */
            if (obw_cd_ok(&cd) && (cd.word & 0x80u) && !(cd.word & 0x01000000u) && cd.len <= OBW_DATA_SZ && f->linkUp) {
                u32 off = (cd.word >> 12) & 0xfu;

                if (cd.len > off)
                    n = obw_eth_to_dot11(f->va + OBW_DRX_BUF + (u32)cd.tag * OBW_DATA_SZ + off, cd.len - off, f->conn.bssid,
                                         f->conn.secure && (f->tune & OBW_TUNE_RXPROT), dst, (u32)fg->Capacity);
            }
            if (f->nRxLog < 24) {
                const u8 *d = f->va + OBW_DRX_BUF + (u32)cd.tag * OBW_DATA_SZ + ((cd.word >> 12) & 0xfu);

                f->nRxLog++;
                ObwLog(f, "data-rx: status %02x tag %u len %u word 0x%08x -> %u bytes up; %02x:%02x:%02x:%02x:%02x:%02x < %02x:%02x:%02x:%02x:%02x:%02x type %02x%02x", cd.status,
                       cd.tag, cd.len, cd.word, n, d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7], d[8], d[9], d[10], d[11], d[12], d[13]);
            }
            f->rxPosted[cd.tag] = 0;
            f->rxFree[f->rxFreeN++] = cd.tag;
            if (!n) {
                f->nRxDrop++;
                continue;
            }
            f->nRxFrames++;
        } else
            break;
        if (!n)
            continue;
        fg->ValidLength = n;
        fg->Offset = 0;
        p = NetRingGetPacketAtIndex(pr, pi);
        p->FragmentIndex = fi;
        p->FragmentCount = 1;
        RtlZeroMemory(&p->Layout, sizeof p->Layout);
        fi = NetRingIncrementIndex(fr, fi);
        pi = NetRingIncrementIndex(pr, pi);
    }
    if (took) {
        *ObwIdx(f, OBW_IDX_CR_TAIL, OBW_SLOT_DRX_CR) = f->drxCrTail;
        KeMemoryBarrier();
    }
    /* one doorbell write for both index changes (the register is shared, and a write is a trap into EL2) */
    if (!(f->rxOpen && f->up && ObwDrxPost(f)) && took)
        ObwWr(f, OBW_R_DB_RX, 1);
    KeReleaseSpinLock(&f->rxLock, irql);
    fr->BeginIndex = fi;
    pr->BeginIndex = pi;
}
VOID ObwRxCancel(NETPACKETQUEUE q)
{
    NET_RING_COLLECTION const *rc = NetRxQueueGetRingCollection(q);
    NET_RING *pr = NetRingCollectionGetPacketRing(rc), *fr = NetRingCollectionGetFragmentRing(rc);
    UINT32 i;

    for (i = pr->BeginIndex; i != pr->EndIndex; i = NetRingIncrementIndex(pr, i))
        NetRingGetPacketAtIndex(pr, i)->Ignore = 1;
    pr->BeginIndex = pr->EndIndex;
    fr->BeginIndex = fr->EndIndex;
}
/* Windows arms a queue's notification when its callback found nothing to do. Work that arrived in between must not wait for the next interrupt. */
VOID ObwQueueNotify(NETPACKETQUEUE q, BOOLEAN on)
{
    OBW_Q *c = ObwQGet(q);
    POBW_FDO f = c->f;

    InterlockedExchange(c->rx ? &f->rxNotify : &f->txNotify, on);
    if (!on || !f->up)
        return;
    if (c->rx ? (f->injHead != f->injTail || (f->rxOpen && *ObwIdx(f, OBW_IDX_CR_HEAD, OBW_SLOT_DRX_CR) != f->drxCrTail))
              : (f->txCrOpen && *ObwIdx(f, OBW_IDX_CR_HEAD, OBW_SLOT_DTX_CR) != f->dtxCrTail))
        ObwNotifyQueues(f, FALSE);
}
VOID ObwQueueDestroy(WDFOBJECT q)
{
    OBW_Q *c = ObwQGet(q);
    POBW_FDO f = c->f;
    KIRQL irql;

    KeAcquireSpinLock(&f->qLock, &irql);
    if (c->rx)
        f->rxq = NULL;
    else
        f->txq = NULL;
    KeReleaseSpinLock(&f->qLock, irql);
}

static NTSTATUS ObwCreateQueue(NETADAPTER adapter, NETTXQUEUE_INIT *tx, NETRXQUEUE_INIT *rx)
{
    POBW_FDO f = ObwAdapterGet(adapter)->f;
    NET_PACKET_QUEUE_CONFIG c;
    NET_EXTENSION_QUERY eq;
    WDF_OBJECT_ATTRIBUTES at;
    NETPACKETQUEUE q;
    NTSTATUS st;
    OBW_Q *qc;
    KIRQL irql;

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&at, OBW_Q);
    at.EvtDestroyCallback = ObwQueueDestroy;
    if (rx) {
        NET_PACKET_QUEUE_CONFIG_INIT(&c, ObwRxAdvance, ObwQueueNotify, ObwRxCancel);
        st = NetRxQueueCreate(rx, &at, &c, &q);
    } else {
        NET_PACKET_QUEUE_CONFIG_INIT(&c, ObwTxAdvance, ObwQueueNotify, ObwTxCancel);
        st = NetTxQueueCreate(tx, &at, &c, &q);
    }
    if (!NT_SUCCESS(st))
        return st;
    qc = ObwQGet(q);
    qc->f = f;
    qc->rx = rx != NULL;
    NET_EXTENSION_QUERY_INIT(&eq, NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_NAME, NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_VERSION_1, NetExtensionTypeFragment);
    if (rx)
        NetRxQueueGetExtension(q, &eq, &qc->va);
    else
        NetTxQueueGetExtension(q, &eq, &qc->va);
    KeAcquireSpinLock(&f->qLock, &irql);
    if (rx)
        f->rxq = q;
    else
        f->txq = q;
    KeReleaseSpinLock(&f->qLock, irql);
    return STATUS_SUCCESS;
}
NTSTATUS ObwCreateTxQueue(NETADAPTER adapter, NETTXQUEUE_INIT *init) { return ObwCreateQueue(adapter, init, NULL); }
NTSTATUS ObwCreateRxQueue(NETADAPTER adapter, NETRXQUEUE_INIT *init) { return ObwCreateQueue(adapter, NULL, init); }

NTSTATUS ObwCreateAdapter(WDFDEVICE device, NETADAPTER_INIT *init)
{
    POBW_FDO f = ObwGet(device);
    NET_ADAPTER_DATAPATH_CALLBACKS dp;
    NET_ADAPTER_LINK_LAYER_CAPABILITIES ll;
    NET_ADAPTER_LINK_LAYER_ADDRESS addr;
    NET_ADAPTER_TX_CAPABILITIES txc;
    NET_ADAPTER_RX_CAPABILITIES rxc;
    NET_ADAPTER_LINK_STATE ls;
    WDF_OBJECT_ATTRIBUTES at;
    NETADAPTER adapter;
    NTSTATUS st;
    u8 mac[6];

    if (WifiAdapterInitGetType(init) != WIFI_ADAPTER_EXTENSIBLE_STATION || f->adapter) {
        ObwLog(f, "create adapter: type %d not served", WifiAdapterInitGetType(init));
        return STATUS_NOT_SUPPORTED;
    }
    NET_ADAPTER_DATAPATH_CALLBACKS_INIT(&dp, ObwCreateTxQueue, ObwCreateRxQueue);
    NetAdapterInitSetDatapathCallbacks(init, &dp);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&at, OBW_ADAPTER);
    st = NetAdapterCreate(init, &at, &adapter);
    if (NT_SUCCESS(st))
        st = WifiAdapterInitialize(adapter);
    if (!NT_SUCCESS(st)) {
        ObwLog(f, "create adapter: 0x%08x", st);
        return st;
    }
    ObwAdapterGet(adapter)->f = f;
    NET_ADAPTER_LINK_LAYER_CAPABILITIES_INIT(&ll, 1000000000ull, 1000000000ull);
    NetAdapterSetLinkLayerCapabilities(adapter, &ll);
    NetAdapterSetLinkLayerMtuSize(adapter, 1500);
    RtlCopyMemory(mac, f->mac, 6);
    mac[0] &= 0xfc; /* as given to AciConfigureInterface */
    NET_ADAPTER_LINK_LAYER_ADDRESS_INIT(&addr, 6, mac);
    NetAdapterSetPermanentLinkLayerAddress(adapter, &addr);
    NetAdapterSetCurrentLinkLayerAddress(adapter, &addr);
    NET_ADAPTER_TX_CAPABILITIES_INIT(&txc, 1);
    NET_ADAPTER_RX_CAPABILITIES_INIT_SYSTEM_MANAGED(&rxc, OBW_DATA_SZ, 1);
    txc.FragmentRingNumberOfElementsHint = 1024; /* a queue pass moves as many frames as the chip's rings take */
    rxc.FragmentRingNumberOfElementsHint = 2048;
    NetAdapterSetDataPathCapabilities(adapter, &txc, &rxc);
    NET_ADAPTER_LINK_STATE_INIT_DISCONNECTED(&ls);
    NetAdapterSetLinkState(adapter, &ls);
    st = NetAdapterStart(adapter);
    if (NT_SUCCESS(st)) {
        f->portId = (u16)WifiAdapterGetPortId(adapter);
        f->adapter = adapter;
    }
    ObwLog(f, "create adapter: station, port %u: 0x%08x", f->portId, st);
    return st;
}

NTSTATUS ObwCreateWifiDirect(WDFDEVICE device, WIFIDIRECT_DEVICE_INIT *init)
{
    UNREFERENCED_PARAMETER(init);
    ObwLog(ObwGet(device), "create Wi-Fi Direct device: not served");
    return STATUS_NOT_SUPPORTED;
}

/* the capabilities WiFiCx asks for at PrepareHardware, from what the chip answered. What this stage cannot do yet is not claimed. */
static NTSTATUS ObwSetCaps(POBW_FDO f)
{
    /* Open, WPA2-PSK and WPA3-SAE with CCMP, management frame protection. The firmware does all of it; the key comes from the IHV extension, whose profiles
     * make Windows run no security of its own. A profile with Microsoft's security is served by the local handshake, WPA2-PSK only (ObwWdiConnect refuses a
     * WPA3 one: Windows would run SAE itself). Tune 0x40000000: the capabilities of before 0.6.0 (no SAE, no protection). */
    static DOT11_AUTH_CIPHER_PAIR uni[] = {{DOT11_AUTH_ALGO_80211_OPEN, DOT11_CIPHER_ALGO_NONE}, {DOT11_AUTH_ALGO_RSNA_PSK, DOT11_CIPHER_ALGO_CCMP},
                                           {DOT11_AUTH_ALGO_WPA3_SAE, DOT11_CIPHER_ALGO_CCMP}};
    static DOT11_AUTH_CIPHER_PAIR mgmt[] = {{DOT11_AUTH_ALGO_80211_OPEN, DOT11_CIPHER_ALGO_NONE}, {DOT11_AUTH_ALGO_RSNA_PSK, DOT11_CIPHER_ALGO_BIP},
                                            {DOT11_AUTH_ALGO_WPA3_SAE, DOT11_CIPHER_ALGO_BIP}};
    static RSNA_AKM_SUITE akms[] = {rsna_akm_psk, rsna_akm_sae_pmk256};
    const BOOLEAN old = (f->tune & OBW_TUNE_OLDCAPS) != 0;
    static WDI_PHY_TYPE phy24[] = {WDI_PHY_TYPE_ERP, WDI_PHY_TYPE_HT, WDI_PHY_TYPE_HE, WDI_PHY_TYPE_EHT},
                        phy5[] = {WDI_PHY_TYPE_OFDM, WDI_PHY_TYPE_HT, WDI_PHY_TYPE_VHT, WDI_PHY_TYPE_HE, WDI_PHY_TYPE_EHT}, phy6[] = {WDI_PHY_TYPE_HE, WDI_PHY_TYPE_EHT};
    static const WDI_PHY_TYPE phys[] = {WDI_PHY_TYPE_ERP, WDI_PHY_TYPE_OFDM, WDI_PHY_TYPE_HT, WDI_PHY_TYPE_VHT, WDI_PHY_TYPE_HE, WDI_PHY_TYPE_EHT};
    static const u16 rates[] = {2, 4, 11, 22, 12, 18, 24, 36, 48, 72, 96, 108}; /* 500 kbit/s units; the first four are 2.4 GHz only */
    static WDI_CHANNEL_MAPPING_ENTRY map[3][OBW_HW_CH];
    static UINT32 widths[] = {20, 40, 80, 160}; /* 2.4 GHz: the first two; 5 and 6 GHz: all (320 MHz: see ObwWdiConnect) */
    static WIFI_BAND_INFO bands[3];
    static WIFI_PHY_INFO pi[6];
    static WDI_MAC_ADDRESS mlo[1];
    WIFI_DEVICE_CAPABILITIES dc;
    WIFI_STATION_CAPABILITIES sc;
    WIFI_BAND_CAPABILITIES bc;
    WIFI_PHY_CAPABILITIES pc;
    ULONG n[3] = {0, 0, 0}, nb = 0, i, k;
    NTSTATUS st;

    WIFI_DEVICE_CAPABILITIES_INIT(&dc);
    dc.HardwareRadioState = TRUE;
    dc.SoftwareRadioState = TRUE;
    (void)RtlStringCbCopyA((char *)dc.FirmwareVersion, sizeof dc.FirmwareVersion, f->fwVersion);
    dc.NumRxStreams = 2; /* the machine has two Wi-Fi antennas [inference: not read from AciGetSystemCaps yet] */
    dc.NumTxStreams = 2;
    dc.BluetoothCoexistenceSupport = WDI_BLUETOOTH_COEXISTENCE_PERFORMANCE_MAINTAINED;
    dc.NumRadios = 1;
    st = WifiDeviceSetDeviceCapabilities(f->device, &dc);
    if (!NT_SUCCESS(st)) {
        ObwLog(f, "device capabilities: 0x%08x", st);
        return st;
    }
    WIFI_STATION_CAPABILITIES_INIT(&sc);
    sc.ScanSSIDListSize = 4;
    sc.DesiredSSIDListSize = 1;
    sc.PrivacyExemptionListSize = 1;
    sc.KeyMappingTableSize = 32;
    sc.DefaultKeyTableSize = 4;
    sc.WEPKeyValueMaxLength = 0;
    sc.MaxNumPerSTA = 4;
    sc.MFPCapable = !old;
    sc.NumSupportedUnicastAlgorithms = old ? 2 : ARRAYSIZE(uni);
    sc.UnicastAlgorithmsList = uni;
    sc.NumSupportedMulticastDataAlgorithms = old ? 2 : ARRAYSIZE(uni);
    sc.MulticastDataAlgorithmsList = uni;
    sc.NumSupportedMulticastMgmtAlgorithms = old ? 1 : ARRAYSIZE(mgmt);
    sc.MulticastMgmtAlgorithmsList = mgmt;
    RtlCopyMemory(mlo[0].Address, f->mac, 6);
    mlo[0].Address[0] &= 0xfc;
    sc.MaxMLOLinksSupported = 1;
    sc.MLOAddressesList = mlo;
    sc.NumAkmsSupported = old ? 1 : ARRAYSIZE(akms);
    sc.AkmsList = akms;
    st = WifiDeviceSetStationCapabilities(f->device, &sc);
    if (!NT_SUCCESS(st)) {
        ObwLog(f, "station capabilities: 0x%08x", st);
        return st;
    }
    for (i = 0; i < f->nHwCh; i++) {
        k = f->hwCh[i][1];
        if (k < 3 && n[k] < OBW_HW_CH) {
            map[k][n[k]].ChannelNumber = f->hwCh[i][0];
            map[k][n[k]].ChannelCenterFrequency = obw_chan_freq(f->hwCh[i][0], k);
            n[k]++;
        }
    }
    for (k = 0; k < 3; k++) {
        if (!n[k])
            continue;
        bands[nb].BandID = (WDI_BAND_ID)obw_wdi_band(k);
        bands[nb].BandState = TRUE;
        bands[nb].NumValidPhyTypes = k == 0 ? ARRAYSIZE(phy24) : k == 1 ? ARRAYSIZE(phy5) : ARRAYSIZE(phy6);
        bands[nb].ValidPhyTypeList = k == 0 ? phy24 : k == 1 ? phy5 : phy6;
        bands[nb].NumValidChannelTypes = n[k];
        bands[nb].ValidChannelTypes = map[k];
        bands[nb].NumChannelWidths = k == 0 ? 2 : ARRAYSIZE(widths);
        bands[nb].ChannelWidthList = widths;
        nb++;
    }
    WIFI_BAND_CAPABILITIES_INIT(&bc);
    bc.NumBands = nb;
    bc.BandInfoList = bands;
    st = WifiDeviceSetBandCapabilities(f->device, &bc);
    if (!NT_SUCCESS(st)) {
        ObwLog(f, "band capabilities: 0x%08x", st);
        return st;
    }
    for (i = 0; i < ARRAYSIZE(phys); i++) {
        ULONG first = phys[i] == WDI_PHY_TYPE_ERP ? 0 : 4, r;

        pi[i].PhyType = phys[i];
        pi[i].NumberDataRateEntries = ARRAYSIZE(rates) - first;
        for (r = first; r < ARRAYSIZE(rates); r++) {
            pi[i].DataRateList[r - first].DataRateFlag = WDI_DATA_RATE_RX_RATE | WDI_DATA_RATE_TX_RATE;
            pi[i].DataRateList[r - first].DataRateValue = rates[r];
        }
    }
    WIFI_PHY_CAPABILITIES_INIT(&pc);
    pc.NumPhyTypes = ARRAYSIZE(phys);
    pc.PhyInfoList = pi;
    st = WifiDeviceSetPhyCapabilities(f->device, &pc);
    ObwLog(f, "capabilities: bands %lu (channels %lu + %lu + %lu), phy: 0x%08x", nb, n[0], n[1], n[2], st);
    return st;
}

/* the "Preferred Band" advanced property (obwlan.inf, Ndi\Params\PreferredBand): the network class's property page writes the chosen value as REG_SZ
 * "0" .. "3" into the driver key and restarts the device. A REG_DWORD is taken too; anything else is the INF's default, 6 GHz. */
static VOID ObwReadPref(POBW_FDO f, WDFDEVICE device)
{
    DECLARE_CONST_UNICODE_STRING(name, L"PreferredBand");
    WDFKEY key;
    WCHAR text[4] = {0};
    UNICODE_STRING us;
    ULONG v = 0;
    NTSTATUS st;

    f->prefBand = OBW_PREF_6;
    us.Buffer = text;
    us.Length = 0;
    us.MaximumLength = sizeof text - sizeof(WCHAR);
    st = WdfDeviceOpenRegistryKey(device, PLUGPLAY_REGKEY_DRIVER, KEY_QUERY_VALUE, WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (NT_SUCCESS(st)) {
        if (NT_SUCCESS(WdfRegistryQueryUnicodeString(key, &name, NULL, &us)) && us.Length == sizeof(WCHAR) && text[0] >= L'0' && text[0] <= L'3')
            f->prefBand = (ULONG)(text[0] - L'0');
        else if (NT_SUCCESS(WdfRegistryQueryULong(key, &name, &v)) && v <= OBW_PREF_6)
            f->prefBand = v;
        else
            st = STATUS_OBJECT_NAME_NOT_FOUND;
        WdfRegistryClose(key);
    }
    ObwLog(f, "preferred band %lu (0 none, 1 2.4 GHz, 2 5 GHz, 3 6 GHz)%s", f->prefBand, NT_SUCCESS(st) ? "" : ": no PreferredBand value in the driver key, the default");
}

/* the vendor capability EL2 shows at config 0x60 (wlan_vcfg.h): id 9, version 1, 'OBWL', u64 DMA offset, the address, flags */
static VOID ObwReadCap(POBW_FDO f)
{
    BUS_INTERFACE_STANDARD bus;
    u8 c[0x18], ctl[4] = {0};
    NTSTATUS st = WdfFdoQueryForInterface(f->device, &GUID_BUS_INTERFACE_STANDARD, (PINTERFACE)&bus, sizeof bus, 1, NULL);
    ULONG got = 0;

    RtlZeroMemory(c, sizeof c);
    if (NT_SUCCESS(st)) {
        got = bus.GetBusData(bus.Context, PCI_WHICHSPACE_CONFIG, c, OBW_CAP, sizeof c);
        (void)bus.GetBusData(bus.Context, PCI_WHICHSPACE_CONFIG, ctl, OBW_CAP + OBW_CAP_CTL, sizeof ctl); /* zero on an EL2 without the reset */
        bus.InterfaceDereference(bus.Context);
    }
    if (got == sizeof c && c[0] == 0x09 && c[3] == 1 && !memcmp(c + 4, "OBWL", 4)) {
        f->dmaOffset = obw_g32(c + 8) | (u64)obw_g32(c + 12) << 32;
        RtlCopyMemory(f->mac, c + 0x10, 6);
        f->macOk = (c[0x16] & 1) != 0;
        f->resetOffer = c[2] >= OBW_CAP_CTL + 4 && (c[0x16] & 2); /* long enough for the control dword, and flags bit 1 */
        f->barDead = f->resetOffer && (ctl[0] == OBW_CAP_CTL_FAILED || ctl[0] == OBW_CAP_CTL_BUSY);
    }
    ObwLog(f, "vendor capability: query 0x%08x read %lu id %02x: dma offset 0x%llx, address %02x:%02x:%02x:%02x:%02x:%02x (%s)", st, got, c[0], f->dmaOffset, f->mac[0],
           f->mac[1], f->mac[2], f->mac[3], f->mac[4], f->mac[5], f->macOk ? "valid" : "absent");
    ObwLog(f, "the chip's function reset is %s by EL2", f->resetOffer ? "offered" : "not offered");
}

/* 6 MiB whose device addresses have bit 32 clear: tried from the top 8 GiB-aligned device range down (as obbt) */
static NTSTATUS ObwAlloc(POBW_FDO f)
{
    PHYSICAL_ADDRESS lo, hi, bound;
    LONG k;
    PVOID p;

    bound.QuadPart = 0;
    for (k = f->tune & OBW_TUNE_LOW ? 0 : 127; k >= 0; k--) {
        u64 d0 = ((u64)k << 33) + (f->tune & OBW_TUNE_BIT32 ? 0x100000000ull : 0), start = d0 < OBW_EL2_HI ? OBW_EL2_HI : d0, end = d0 + 0xffffffffull;

        if (d0 == 0)
            end = OBW_DOORBELL_PAGE - 1; /* below the MSI doorbell's page */
        lo.QuadPart = (LONGLONG)(f->dmaOffset + start);
        hi.QuadPart = (LONGLONG)(f->dmaOffset + end);
        p = MmAllocateContiguousMemorySpecifyCache(OBW_TOTAL, lo, hi, bound, MmCached);
        if (!p)
            continue;
        f->va = (PUCHAR)p;
        f->pa = (u64)MmGetPhysicalAddress(p).QuadPart;
        f->dev = f->pa - f->dmaOffset;
        return STATUS_SUCCESS;
    }
    return STATUS_INSUFFICIENT_RESOURCES;
}

NTSTATUS ObwPrepareHardware(WDFDEVICE device, WDFCMRESLIST raw, WDFCMRESLIST translated)
{
    POBW_FDO f = ObwGet(device);
    ULONG i, n = WdfCmResourceListGetCount(translated);
    BOOLEAN kept = FALSE, reset;
    NTSTATUS st;

    for (i = 0; i < n; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d = WdfCmResourceListGetDescriptor(translated, i);

        if (d && d->Type == CmResourceTypeMemory && d->u.Memory.Length >= 0x2000 && !f->bar) {
            f->bar = (volatile ULONG *)MmMapIoSpaceEx(d->u.Memory.Start, d->u.Memory.Length, PAGE_READWRITE | PAGE_NOCACHE);
            f->barLen = d->u.Memory.Length;
            ObwLog(f, "BAR0 0x%llx len 0x%x mapped %s", d->u.Memory.Start.QuadPart, d->u.Memory.Length, f->bar ? "ok" : "FAILED");
        }
        if (d && d->Type == CmResourceTypeInterrupt && (d->Flags & CM_RESOURCE_INTERRUPT_MESSAGE)) {
            /* the objects exist since device add; the framework connects one per assigned message, in their order */
            PCM_PARTIAL_RESOURCE_DESCRIPTOR r = WdfCmResourceListGetDescriptor(raw, i);
            ULONG msgs = r ? r->u.MessageInterrupt.Raw.MessageCount : 1;

            f->nMsgs += msgs ? msgs : 1;
            f->intr = f->intrs[0];
            ObwLog(f, "interrupt: level %u vector 0x%x, %lu message(s)", d->u.MessageInterrupt.Translated.Level, d->u.MessageInterrupt.Translated.Vector, msgs);
        }
    }
    if (!f->intr)
        ObwLog(f, "no message interrupt: the watchdog timer drives the rings");
    ObwReadCap(f);
    {
        DECLARE_CONST_UNICODE_STRING(tuneName, L"Tune");
        WDFKEY key;

        if (NT_SUCCESS(WdfDeviceOpenRegistryKey(device, PLUGPLAY_REGKEY_DEVICE, KEY_QUERY_VALUE, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
            DECLARE_CONST_UNICODE_STRING(ccName, L"Country");
            WCHAR cc[4] = {0};
            UNICODE_STRING us;

            if (!NT_SUCCESS(WdfRegistryQueryULong(key, &tuneName, &f->tune)))
                f->tune = 0;
            ObwKnobs(f, key);
            ObwSupKnobs(f, key);
            us.Buffer = cc;
            us.Length = 0;
            us.MaximumLength = sizeof cc - sizeof(WCHAR);
            f->country[0] = 'U';
            f->country[1] = 'S';
            if (NT_SUCCESS(WdfRegistryQueryUnicodeString(key, &ccName, NULL, &us)) && us.Length == 4 && cc[0] >= L'A' && cc[0] <= L'Z' && cc[1] >= L'A' && cc[1] <= L'Z') {
                f->country[0] = (char)cc[0];
                f->country[1] = (char)cc[1];
            }
            WdfRegistryClose(key);
        }
    }
    ObwReadPref(f, device);
    reset = ObwSupLoad(f);
    st = f->bar && f->dmaOffset ? STATUS_SUCCESS : STATUS_DEVICE_CONFIGURATION_ERROR;
    if (NT_SUCCESS(st) && !f->va) {
        /* the buffer of an earlier device instance of this boot (the firmware may still use it), or a new one whose address is kept for the next instance */
        if (ObwKeepFind(f)) {
            kept = TRUE;
            if (obw_g32(f->va + OBW_KEEP_WANT) == OBW_KEEP_WANT_MAGIC)
                f->wantTag = obw_g32(f->va + OBW_KEEP_WANT + 4);
        } else {
            st = ObwAlloc(f);
            if (NT_SUCCESS(st)) {
                ObwKeepInit(f);
                ObwKeepRecord(f);
            }
        }
    }
    ObwLog(f, "buffer 0x%x bytes (%s): 0x%08x, pa 0x%llx device 0x%llx, tune 0x%lx", OBW_TOTAL, kept ? "kept from an earlier device instance" : "this instance's", st, f->pa,
           f->dev, f->tune);
    if (NT_SUCCESS(st) && !f->txVa) {
        f->txVa = f->va + OBW_DTX_BUF;
        f->txDev = f->dev + OBW_DTX_BUF;
        if (f->tune & OBW_TUNE_TX_LOW) {
            PHYSICAL_ADDRESS lo, hi, bound;
            PVOID p;

            lo.QuadPart = (LONGLONG)(f->dmaOffset + OBW_EL2_HI);
            hi.QuadPart = (LONGLONG)(f->dmaOffset + OBW_DOORBELL_PAGE - 1);
            bound.QuadPart = 0;
            p = MmAllocateContiguousMemorySpecifyCache(OBW_DTX_BUFS * OBW_DATA_SZ, lo, hi, bound, MmCached);
            if (p) {
                f->txVa = (PUCHAR)p;
                f->txDev = (u64)MmGetPhysicalAddress(p).QuadPart - f->dmaOffset;
            }
            ObwLog(f, "transmit buffers below 4 GiB: %s, device 0x%llx", p ? "allocated" : "NO MEMORY THERE (kept in the one buffer)", f->txDev);
        }
    }
    if (NT_SUCCESS(st) && !f->up) {
        WdfWaitLockAcquire(f->lock, NULL);
        st = ObwStart(f, reset);
        f->settle = FALSE;
        if (!NT_SUCCESS(st))
            f->up = FALSE;
        WdfWaitLockRelease(f->lock);
        ObwSupSave(f, FALSE); /* a reset that was asked for is done or cannot be done */
        ObwLog(f, "start: 0x%08x, transport %s", st, f->up ? "up" : "down");
    }
    if (NT_SUCCESS(st) && !f->capsSet) {
        st = ObwSetCaps(f);
        f->capsSet = NT_SUCCESS(st);
    }
    ObwFlush(f);
    return st;
}

NTSTATUS ObwReleaseHardware(WDFDEVICE device, WDFCMRESLIST translated)
{
    POBW_FDO f = ObwGet(device);

    UNREFERENCED_PARAMETER(translated);
    /* the buffer is NOT freed: the function keeps its context, ring and scratch addresses until it is reset. The transport is parked in it for the next device
     * instance (a device restart), which finds the buffer by the address ObwKeepRecord left. */
    WdfWaitLockAcquire(f->lock, NULL);
    ObwPark(f);
    f->up = FALSE;
    f->linkUp = FALSE;
    WdfWaitLockRelease(f->lock);
    {
        KIRQL irql;

        KeAcquireSpinLock(&f->rxLock, &irql); /* no queue callback is inside the registers after this */
        f->rxOpen = FALSE;
        KeReleaseSpinLock(&f->rxLock, irql);
        KeAcquireSpinLock(&f->txLock, &irql);
        f->txOpen = f->txCrOpen = FALSE;
        KeReleaseSpinLock(&f->txLock, irql);
    }
    if (f->bar)
        MmUnmapIoSpace((PVOID)f->bar, f->barLen);
    f->bar = NULL;
    f->intr = NULL;
    f->nMsgs = 0;
    f->adapter = NULL;
    ObwLog(f, "release hardware");
    ObwFlush(f);
    return STATUS_SUCCESS;
}

/* the device object goes: no key outlives it */
VOID ObwDeviceCleanup(WDFOBJECT device)
{
    POBW_FDO f = ObwGet((WDFDEVICE)device);

    RtlSecureZeroMemory(&f->auth, sizeof f->auth);
    RtlSecureZeroMemory(f->pass, sizeof f->pass);
    RtlSecureZeroMemory(f->msk, sizeof f->msk);
    f->provenTag = 0;
    ObwSecWipe(f);
}

NTSTATUS ObwDeviceAdd(WDFDRIVER driver, PWDFDEVICE_INIT init)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES attr;
    WDF_TIMER_CONFIG tc;
    WDF_WORKITEM_CONFIG wc;
    WIFI_DEVICE_CONFIG cfg;
    WDFDEVICE device;
    POBW_FDO f;
    NTSTATUS st;

    UNREFERENCED_PARAMETER(driver);
    st = NetDeviceInitConfig(init);
    if (!NT_SUCCESS(st))
        return st;
    st = WifiDeviceInitConfig(init);
    if (!NT_SUCCESS(st))
        return st;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = ObwPrepareHardware;
    pnp.EvtDeviceReleaseHardware = ObwReleaseHardware;
    pnp.EvtDeviceD0Entry = ObwD0Entry;
    pnp.EvtDeviceD0Exit = ObwD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(init, &pnp);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, OBW_FDO);
    attr.EvtCleanupCallback = ObwDeviceCleanup;
    st = WdfDeviceCreate(&init, &attr, &device);
    if (!NT_SUCCESS(st))
        return st;
    f = ObwGet(device);
    f->device = device;
    for (ULONG i = 0; i < OBW_NMSG; i++) {
        WDF_INTERRUPT_CONFIG ic;

        WDF_INTERRUPT_CONFIG_INIT(&ic, ObwIsr, ObwDpc);
        st = WdfInterruptCreate(device, &ic, WDF_NO_OBJECT_ATTRIBUTES, &f->intrs[i]);
        if (!NT_SUCCESS(st))
            return st;
    }
    KeInitializeSpinLock(&f->logLock);
    KeInitializeSpinLock(&f->reqLock);
    KeInitializeSpinLock(&f->rxLock);
    KeInitializeSpinLock(&f->txLock);
    KeInitializeSpinLock(&f->qLock);
    f->country[0] = 'U';
    f->country[1] = 'S';
    KeInitializeEvent(&f->irqEvt, SynchronizationEvent, FALSE);
    WIFI_DEVICE_CONFIG_INIT(&cfg, WDI_VERSION_LATEST, ObwSendCommand, ObwCreateAdapter, ObwCreateWifiDirect);
    st = WifiDeviceInitialize(device, &cfg);
    if (!NT_SUCCESS(st))
        return st;
    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    attr.ParentObject = device;
    st = WdfWaitLockCreate(&attr, &f->lock);
    if (!NT_SUCCESS(st))
        return st;
    WDF_WORKITEM_CONFIG_INIT(&wc, ObwWork);
    wc.AutomaticSerialization = FALSE;
    st = WdfWorkItemCreate(&wc, &attr, &f->work);
    if (!NT_SUCCESS(st))
        return st;
    WDF_TIMER_CONFIG_INIT(&tc, ObwTimer); /* one-shot, re-armed by its callback: a passive-level timer cannot be periodic */
    tc.AutomaticSerialization = FALSE;
    attr.ExecutionLevel = WdfExecutionLevelPassive;
    st = WdfTimerCreate(&tc, &attr, &f->timer);
    if (!NT_SUCCESS(st))
        return st;
    WDF_TIMER_CONFIG_INIT(&tc, ObwFast);
    tc.AutomaticSerialization = FALSE;
    tc.UseHighResolutionTimer = WdfTrue;
    attr.ExecutionLevel = WdfExecutionLevelDispatch;
    st = WdfTimerCreate(&tc, &attr, &f->fast);
    if (!NT_SUCCESS(st))
        return st;
    WDF_TIMER_CONFIG_INIT(&tc, ObwWake);
    tc.AutomaticSerialization = FALSE;
    st = WdfTimerCreate(&tc, &attr, &f->wake);
    if (!NT_SUCCESS(st))
        return st;
    f->wdiVersion = WifiDeviceGetOsWdiVersion(device);
    ObwLog(f, "obwlan v" OBW_VERSION " stage 3 (WiFiCx, scan, connect, data; keys from the IHV extension) device add, os wdi version 0x%x", f->wdiVersion);
    return STATUS_SUCCESS;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT driverObject, PUNICODE_STRING registryPath)
{
    WDF_DRIVER_CONFIG config;

    WDF_DRIVER_CONFIG_INIT(&config, ObwDeviceAdd);
    return WdfDriverCreate(driverObject, registryPath, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}
