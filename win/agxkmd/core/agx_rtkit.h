// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* RTKit transport on top of the ASC mailbox: message codec, management endpoint 0 handshake and
 * the shared-buffer requests of the standard endpoints. observation page abbreviations: see agx_asc_mbox.h.
 *
 * Wire layout on M5 (host class is the base RTBuddy, not RTBuddy64):
 *   word0 = the 64-bit RTKit message as given, management type in bits [55:52] [PROVEN]
 *   word1 = endpoint id in bits [31:0], bits [63:32] zero on send [PROVEN]
 * The RTBuddy64 packing (endpoint in word0 [63:56]) is NOT used on M5:.
 * For the GFX endpoints 0x20/0x21 the framing is settled from the firmware side: the firmware send helper
 * takes the endpoint as a separate argument and builds the slot {word, u32 endpoint, u32 0}, so the word
 * carries no endpoint bits and word1[31:0] is the endpoint [PROVEN bytes]. The one remaining
 * confirmation (a live word pair, U18-c) is a capture, not a observation gap . */
#ifndef AGX_RTKIT_H
#define AGX_RTKIT_H

#include "agx.h"

#define AGX_RTKIT_TYPE_SHIFT    52                      /* word0 [55:52] [PROVEN] */
#define AGX_RTKIT_TYPE_MASK     0xfull
#define AGX_RTKIT_PAYLOAD_MASK  ((1ull << AGX_RTKIT_TYPE_SHIFT) - 1)
#define AGX_RTKIT_EP_MASK       0xffffffffull           /* word1 [31:0] [PROVEN] */

/* endpoints; 0..0xd per the RTBuddy createEndpoint switch [INFERRED]. The protocol spaces
 * (the analysis rtkit.c epmap handling): system endpoints 0..0xf, application endpoints 0x20..0x3f. */
#define AGX_RTKIT_EP_MGMT       0
#define AGX_RTKIT_EP_CRASHLOG   1
#define AGX_RTKIT_EP_SYSLOG     2
#define AGX_RTKIT_EP_IOREPORT   4
#define AGX_RTKIT_EP_ANALYTICS  0x07   /* the firmware's "analytics" endpoint (the analysis name; unknown to the static
                                        * g17s set): its buffer reply carries bit 54 and its records are handed back
                                        * with bits 55:54 = 11 (S1-C item 5, the analysis e02fb14e, live-SRAM run pmp-m5c1-pmgr) */
#define AGX_RTKIT_EP_GFX_CMD    0x20   /* command/init channel: host init word, firmware ready and event words; roll-call group 1 bit 0 [PROVEN code] */
#define AGX_RTKIT_EP_GFX_NOTES  0x21   /* message/async-note channel: every kick word and the 0x89 ack go here, never on 0x20; roll-call group 1 bit 1 [PROVEN code] */
#define AGX_RTKIT_EP_GFX_IOP_MSGS 0x22 /* g17s set 1 "gfx_iop_msgs", table 0xfffffc000005f540, ep_register call 0xfffffc000001bb9c [PROVEN VR2 Q2]; the host sends no START_EP; the firmware starts set 1 itself, FUN_364a4(1,1) [PROVEN VR3 Q3]; any host duty is UNRESOLVED */
#define AGX_RTKIT_EP_GFX_IOP_INTS 0x23 /* g17s set 1 "gfx_iop_ints" [PROVEN VR2 Q2]; the host sends no START_EP (firmware-started, VR3 Q3). Set 0 (table 0xfffffc00000735b0, call 0xfffffc00000319f4) has eps 0, 1, 0x20, 0x21; no ep 2 or 4 is created */

/* management endpoint message types, word0 [55:52] [PROVEN] */
#define AGX_RTKIT_MGMT_HELLO         1
#define AGX_RTKIT_MGMT_HELLO_ACK     2
#define AGX_RTKIT_MGMT_PING          3
#define AGX_RTKIT_MGMT_PING_ACK      4
#define AGX_RTKIT_MGMT_START_EP      5
#define AGX_RTKIT_MGMT_IOP_PWR_STATE 6
#define AGX_RTKIT_MGMT_POWER_ACK     7
#define AGX_RTKIT_MGMT_EP_ROLLCALL   8
#define AGX_RTKIT_MGMT_AP_PWR_STATE  0xb

/* HEARTBEAT: UNKNOWN — no G17X management message type is identified as a heartbeat anywhere in the
 * observation corpus, and the local captured evidence (2026-11-10-agx, the hw-queue) names none. Do NOT guess
 * a type: the decoder is capture-gated. TODO(S1-H3): from the first S1-H2 capture's
 * "agx rtkit: mgmt type %u word 0x%llx ignored" lines (and the unknown-word log of the poll DPC)
 * identify the type, then add a saturating counter + a two-sample report at least 2 s apart, with
 * pure tests built from the captured bytes. Until then agx_wddm_poll_start prints one explicit
 * "agx: heartbeat unknown" witness line per boot; a stalled counter (once it exists) is reported,
 * never hidden. */

#define AGX_RTKIT_VERSION              12                       /* HELLO accepted iff min <= 12 <= max [PROVEN] */
#define AGX_RTKIT_HELLO_ACK_WORD       0x200000000c000cull       /* version 12 twice, caps 0 [PROVEN word; caps 0 INFERRED valid] */
#define AGX_RTKIT_HELLO_BAD_VERSION    0x200000ffff0badull       /* macOS reply on a bad range [PROVEN] */
#define AGX_RTKIT_ROLLCALL_DONE_BIT    (1ull << 51)              /* [PROVEN] */
#define AGX_RTKIT_ROLLCALL_REPLY       0x80000000000000ull       /* type 8 reply base [PROVEN] */
#define AGX_RTKIT_ROLLCALL_REPLY_KEEP  0x8003f00000000ull        /* done bit and group base [37:32] echoed [PROVEN] */
#define AGX_RTKIT_START_EP_ENABLE      2                         /* op [1:0] [PROVEN encoding] */
#define AGX_RTKIT_POWER_ACK_READY      0x20                      /* low byte -> IOP status 8 [PROVEN] */
#define AGX_RTKIT_AP_PWR_ON            0x20                      /* AP_PWR_STATE payload [PROVEN] */

/* GFX endpoint words (word0 only; the endpoint is word1). The sub-type is word0 [53:48] [PROVEN bytes] */
#define AGX_RTKIT_GFX_SUB(word)         ((unsigned)(((word) >> 48) & 0x3f))
#define AGX_RTKIT_GFX_INIT_WORD         0x0081000000000000ull     /* host init word on 0x20: | block address A (44 bit) [PROVEN] */
#define AGX_RTKIT_GFX_INIT_ADDR_MASK    0xfffffffffffull          /* A is the low 44 bits of the GPU (UAT) VA of the role block (never a PA or CPU VA) [PROVEN] [PROVEN byte level, K-46 address part] */
#define AGX_RTKIT_GFX_READY_WORD        0x0009000000000000ull     /* firmware ready on 0x20 (sub 9) [PROVEN] */
#define AGX_RTKIT_GFX_EVENT_SUB         2                         /* firmware event/doorbell 0x0042<<48 on 0x20 [PROVEN] */
#define AGX_RTKIT_GFX_ACK_WORD          0x0089000000000000ull     /* host ack after ready, on 0x21 [PROVEN] */

/* shared-buffer request fields of endpoints 1, 2, 4 (word0) [PROVEN for ep1/ep4] */
#define AGX_RTKIT_BUF_CMD_SHIFT    54      /* [55:54]; 0 = buffer request */
#define AGX_RTKIT_BUF_UNIT_SHIFT   52      /* [53:52]; 1 = 4 KiB (bit 52), 2 = 1 MiB (bit 53) [PROVEN VR 2 S6, FW 0x38228-0x38244]; 0 and 3 never produced, AGX_EUNRESOLVED */
#define AGX_RTKIT_BUF_COUNT_SHIFT  44      /* [51:44], 8 bits */
#define AGX_RTKIT_BUF_ADDR_MASK    0xfffffffffffull   /* [43:0]; 0 = "host, allocate for me" */
/* The GPU VA band the host buffers of endpoints 1/2/4 are mapped in. macOS replies with the 44-bit GPU VA of a range-9 createFWGPUMapping
 * (identity convertGPUVAToFWVA), never a PA and never a DART DVA, and the firmware uses the address as a VA after sign-extending it from bit 43
 *. The RTKit buffers use kext gart
 * range 9 [PROVEN iovmMapMemory worker `mov w3,#9` <kext address>], which lies in the firmware CPU's TTBR1 slot 2 (plan AU4-4, design
 * round-4 A.1: a bank-0 VA is untranslatable for the firmware CPU). The band is the upper part of range 9 (AGX_MM_FW9_RTKIT_BASE, agx_mm.h; the
 * lower part holds T1 and E4); where in range 9 is driver policy [INFERRED, the run-time pick is not visible statically, 20.7]. Buffers are handed
 * out back to back, never reused until agx_rtkit_release_buffers. The leaf class of these buffers is UNRESOLVED (flags 0x3 or 0x1, HWQ-A18
 * add. 6 item 3 (unk-Q3-r4)): see struct agx_rtkit.buf_flags; with the default nothing is allocated, mapped or answered. */
#define AGX_RTKIT_BUF_VA_BASE      0xfffffc2140000000ull /* == AGX_MM_FW9_RTKIT_BASE */
#define AGX_RTKIT_BUF_VA_END       0xfffffc2180000000ull /* exclusive; == the end of gart record 9 [PROVEN] */
#define AGX_RTKIT_BUF_VA_FW1       0xfffffc2160000000ull /* the upper half of the band: the role-1 firmware's buffers (driver placement) */
#define AGX_RTKIT_BUF_PAGE         0x4000ull          /* 16 KiB: the UAT granule; buffers are allocated 16 KiB-aligned and 16 KiB-contiguous */
#define AGX_RTKIT_SYSLOG_ACK       0x50000000000000ull /* syslog entry ack, OR'd with word[31:0] [PROVEN, name INFERRED] */
#define AGX_RTKIT_IOREPORT_REMOTE_REPLY 0x80000000000000ull /* reply to ioreport cmd 2 [PROVEN] */
#define AGX_RTKIT_BUF_REPLY_ANALYTICS_FLAG (1ull << 54) /* the analytics endpoint's buffer-reply flag: its inbound handler
 * drops the plain type-1 echo the other endpoints accept (S1-C item 5, the analysis e02fb14e: the reply is the request word's
 * field layout — unit in bits 53:52, the GPU VA in the low 44 bits — with bit 54 set). Bits 55:54 = 10 announce an
 * analytics record {index 47:32}; 11 with the index hands it back (agx_rtkit_analytics_rec_reply is not needed as a
 * separate helper: the handback keeps word[47:32] and word[31:0] and sets bits 55:54 to 11). */
/* every announced system endpoint 1..0xf may be started: 2 GFX endpoints + 15 system endpoints */
#define AGX_RTKIT_BOOT_MAX_START  17

/* macOS a7iop_enable_timeout default 10 s ; _iopValidate default 20 s  */
#define AGX_RTKIT_SEND_TIMEOUT_US 10000000u
#define AGX_RTKIT_BOOT_TIMEOUT_US 20000000u
/* how long agx_rtkit_rx_disarm waits for a running DPC; a drain of a few words takes microseconds */
#define AGX_RTKIT_DISARM_WAIT_US  100000u
/* Sends at DISPATCH_LEVEL (the DPC's replies, submit-path kicks) never wait: one look at INBOX0_CTRL FULL under the tx
 * lock, and a word that finds the inbox full goes into this ring and out later, in order (agx_rtkit_dpc_drain flushes it,
 * agx_rtkit_send_kick flushes it first). Replies are one word each; 16 outlasts any burst the endpoints can produce. */
#define AGX_RTKIT_TXQ_LEN         16
/* a DPC that leaves the queue non-empty queues itself again at most this many times in a row: the retry has no inbox-empty
 * interrupt to lean on (AIC 2797 has no host-writable gate, is asserted whenever the inbox is idle and must not be wired
 * 17.3), and a requeue loop would trip the cumulative DPC watchdog */
#define AGX_RTKIT_TX_REQUEUE_MAX  8

/* The ISR-owned receive ring. After the hand-off the outbox FIFO is popped by the ISR (DIRQL), not by the DPC: AIC 2800 is a level
 * line derived from the FIFO count and has no ack, so it stays asserted until the FIFO is empty , and a
 * handler that only queues a DPC would be re-entered on the same CPU forever. The ISR moves words into this ring; the DPC consumes the
 * ring. Every access to the ring and its indices is under the interrupt lock (the ISR holds it; the DPC takes it through agx_sync_isr
 * one entry at a time), so no memory-ordering argument is needed. 64 entries is far more than the hardware FIFO holds. */
#define AGX_RTKIT_RXQ_LEN         64

enum agx_rtkit_state {
    AGX_RTKIT_IDLE,
    AGX_RTKIT_WAIT_HELLO,     /* IOP status 4 [PROVEN] */
    AGX_RTKIT_HELLO_ACKED,    /* IOP status 5 */
    AGX_RTKIT_ROLLCALL_DONE,  /* IOP status 6 [INFERRED] */
};

/* Who consumes the ASC outbox. Exactly one consumer at any time; the zero value is the safe one, so a zeroed
 * agx_rtkit never lets the ISR or the DPC near the mailbox. The field and rx_dpc_active are written only inside
 * agx_sync_isr callbacks (the interrupt lock), so the ISR, which runs under that lock, reads them without one. */
enum agx_rx_owner {
    AGX_RX_BRINGUP = 0, /* StartDevice polls (agx_rtkit_boot, agx_rtkit_gfx_init); ISR and DPC leave the device alone */
    AGX_RX_DPC,         /* after the ready word: the ISR pops the FIFO into the receive ring (agx_rtkit_isr_pull), the DPC consumes the
                         * ring (agx_rtkit_dpc_drain); nobody polls, and nobody but the ISR/hand-off reads the OUTBOX0 registers */
};

struct agx_rtkit_shmem {
    void *va;
    uint64_t pa;
    uint32_t bytes;
    uint64_t gpu_va;     /* where the UAT maps it, the address of the reply */
    uint32_t map_bytes;  /* bytes rounded up to AGX_RTKIT_BUF_PAGE: what is allocated and mapped */
};

#define AGX_RTKIT_NSHMEM 0x10 /* indexed by endpoint: every system endpoint 1..0xf may ask for a buffer
                               * (S1-C item 5: the live firmware is authoritative), not only the static 1/2/4 */

struct agx_rtkit_rx {
    uint64_t w0, w1; /* the outbox item as popped: word0 (message), word1 (endpoint in [31:0]) */
};

struct agx_rtkit_tx {
    uint64_t w0, w1; /* the inbox item: word0, word1 (endpoint in word1) */
};

/* The IOP's own crashlog buffer, as offered on ep 1 (VR2 Q2 [PROVEN firmware side: __rtk_crashlog_is_local = 1, size 0x8000, _gCrashLog]). unit and
 * count are the offer word's fields; count 8 is INFERRED/UNRESOLVED (HWQ-A14 addendum 3). The address is never dereferenced or mapped. */
struct agx_rtkit_offer {
    uint64_t addr;
    uint8_t unit, count;
    _Bool seen;
};

struct agx_rtkit {
    enum agx_rtkit_state state;
    _Bool gfx_ready;      /* the type-9 ready word arrived on 0x20 and the 0x89 ack went out on 0x21 */
    uint32_t gfx_events;  /* firmware event words (0x42<<48) seen on 0x20; the DPC re-signals them as AGX_IRQ_RING_DRAIN  */
    uint32_t crash_offers; /* SECRF F1: how many ep-1 crash-log offers arrived (every offer counts, unlike crashlog_offer which keeps the last); agx_gpu_recover ends its reset watch when this moves */
    struct agx_rtkit_offer crashlog_offer; /* last ep-1 offer; recorded without reply or mapping (Ruling VR2 3, INFERRED, Asahi rtkit.c:259-330) */
    uint64_t announced;   /* endpoints 0..63 from EP_ROLLCALL groups 0 and 1; higher groups are logged and dropped */
    uint8_t iop_power;    /* low byte of the last POWER_ACK */
    uint8_t trace;        /* debug: non-zero (role + 1) logs every word received and sent; set by the EL2 host's recover command only */
    enum agx_rx_owner rx_owner;
    _Bool rx_dpc_active;  /* one DPC is inside agx_rtkit_dpc_drain; a second one (another CPU) must not pop the FIFO too */
    struct agx_rtkit_shmem shmem[AGX_RTKIT_NSHMEM]; /* indexed by endpoint 1..0xf: 1 crashlog, 2 syslog, 4 ioreport,
                                                     * 7 analytics, every announced system endpoint included */
    uint64_t buf_va_next; /* next free VA of the AGX_RTKIT_BUF_VA_BASE band; 0 = the base */
    /* Plan AU4-4: the SPTM flags word of the RTKit buffer mappings. UNRESOLVED: 0x3 or 0x1 (iovmMapMemory flag = bit 1 of the IODMA
     * mapOptions, HWQ-A18 add. 6 item 3 (unk-Q3-r4; not the unk-Q4-r4 region-17 entry)). 0 (the agx_rtkit_init value) = not decided: a buffer request returns AGX_EUNRESOLVED before any
     * allocation, nothing is mapped or sent. Set only by agx_bringup_run, right after agx_rtkit_init, from the bring-up input rtkit_buf_flags, which
     * the glue takes from the registry value AgxHwqA18RtkitBufFlags through agx_switch_rtkit_buf_flags (absent by default, A8-SWITCH; owner
     * decision after HWQ-A18 add. 6 item 3 (unk-Q3-r4)); 0x3 maps with AGX_UAT_CLASS_SHARED_RW, 0x1 has no leaf class here and stays AGX_EUNRESOLVED. */
    uint32_t buf_flags;
    uint32_t buf_leaked;  /* blocks kept with live UAT leaves after a part-way map failure while the firmware was live (Ruling D-11); never freed, never reset */
    /* Send side. Written only inside the agx_os tx lock (queue, counters) except tx_nowait, which the claimed DPC drain sets
     * and clears itself (nobody else runs agx_rtkit_handle while it is set). */
    _Bool tx_nowait;      /* sends made by agx_rtkit_handle never wait (set for the duration of a DPC drain); else they poll up to AGX_RTKIT_SEND_TIMEOUT_US (PASSIVE_LEVEL bring-up) */
    uint8_t tx_head;      /* oldest queued word */
    uint8_t tx_count;     /* words waiting for room in the inbox */
    uint8_t tx_requeues;  /* consecutive DPC self-requeues for the current stuck queue */
    uint32_t tx_stalls;   /* times the requeue budget ran out with words still queued (saturating) */
    uint32_t tx_refused;  /* words refused with AGX_EAGAIN because the ring was full (saturating) */
    struct agx_rtkit_tx txq[AGX_RTKIT_TXQ_LEN];
    /* ISR side: interrupts that arrived before the DPC owned the outbox (saturating). Written only by the ISR (interrupt lock). */
    uint32_t early_isr;
    /* Receive ring (AGX_RTKIT_RXQ_LEN). Producer: the ISR and the hand-off callback; consumer: the DPC, through agx_sync_isr. All fields
     * below are read and written only under the interrupt lock. */
    uint8_t rx_head;      /* oldest word */
    uint8_t rx_count;     /* words waiting for the DPC */
    _Bool rx_gated;       /* the ISR found the ring full with words left in the FIFO and cleared OUTBOX0_CTRL bit 0; the DPC sets it again once the ring is empty */
    uint32_t rx_overflow; /* times that happened (saturating); nothing is dropped, the words stay in the hardware FIFO */
    uint32_t rx_isr_words;/* words the ISR/hand-off moved into the ring (wrapping counter, diagnostic) */
    struct agx_rtkit_rx rxq[AGX_RTKIT_RXQ_LEN];
    /* Two firmwares (agx_bringup.h struct agx_fw1). Inputs, set after agx_rtkit_init (which zeroes them); zero keeps the one-firmware
     * behaviour. defer_ack: the ready word only sets ready_seen, and agx_rtkit_gfx_ack sends the 0x89 ack (macOS acks both roles only after
     * the second ready word, AGXArmFirmware::receivedMessageFromAKF kext [PROVEN]). buf_va_base: the first VA of this
     * instance's RTKit buffers (0 = AGX_RTKIT_BUF_VA_BASE); both firmwares share one firmware VA space, so the second instance takes its
     * own part of the band (AGX_RTKIT_BUF_VA_FW1). */
    _Bool defer_ack;
    uint64_t buf_va_base;
    /* the type-9 ready word arrived on 0x20 (set with or without the ack) */
    _Bool ready_seen;
    /* Task E (AGX_STOP_RTKIT_WAKE): one outbox word a pre-HELLO hook popped that was not the one it waited for; agx_rtkit_boot handles it first, so nothing is lost. */
    _Bool stash_valid;
    uint64_t stash_m0, stash_m1;
};

agx_status agx_rtkit_init(struct agx_rtkit *rk, agx_dev *dev);
/* observation order HELLO -> HELLO_ACK -> EP_ROLLCALL replies -> START_EP 0x20 and 0x21 ( [PROVEN order]).
 * The standard buffer endpoints are started after them: the firmware needs none of them before it reads
 * the init word ( [PROVEN code]), and no type-6 power word is sent on a fresh boot .
 * AP_PWR_STATE on goes last; the observation gives no GFX statement on it (m1n1 sends it), so it stays.
 * AGX_EIO on a HELLO outside version 12; mailbox errors pass through. */
agx_status agx_rtkit_boot(agx_dev *dev);
/* One received item. Called only by the current outbox consumer (agx_rtkit_boot / agx_rtkit_gfx_init while
 * AGX_RX_BRINGUP, agx_rtkit_dpc_drain once AGX_RX_DPC). Serves endpoints 0, every system endpoint 1..0xf
 * (buffer requests in the common reply format, analytics (0x07) with bit 54 and its record handback;
 * syslog/ioreport entry acks; the IOP crashlog offer is recorded) and the GFX endpoint 0x20 (ready word:
 * sets gfx_ready and sends the 0x89 ack on 0x21; event word: counts it); other endpoints return
 * AGX_EINVAL for the caller. */
agx_status agx_rtkit_handle(agx_dev *dev, uint64_t msg0, uint64_t msg1);

/* Host init word for the GFX firmware: AGX_RTKIT_GFX_INIT_WORD | (block_addr & 44-bit mask), the kext's
 * `mov x1,#0x81<<48; bfxil x1,x0,#0,#0x2c`. block_addr is the GPU (UAT) VA of the
 * role-0 init block (agx_fwinit_block_gpu_va); convertGPUVAToFWVA is the identity.
 * Bits above 43 are dropped like the kext does. Since AU4-4 the block is a slot-2 VA (0xfffffc20...), not below 1 << 43: the encoder drops bits 44..63
 * and the firmware rebuilds them (agx_fwcpu_init_va, see agx_rtkit_gfx_init_word_checked below). */
uint64_t agx_rtkit_gfx_init_word(uint64_t block_addr);
/* The init word as agx_rtkit_gfx_init sends it (plan AU4-1, U-13b). The firmware CPU reads the block at 0xfffff00000000000 | (word & 44 bits)
 * [PROVEN armfw 0x214b8] and has TTBR0 walks disabled (TCR EPD0 = 1), so only a block in its slot 2 is reachable (agx_fwcpu_va_ok).
 * AGX_EINVAL, nothing written, when word is NULL, block_fwva is not 16 KiB aligned (the block is one page, AGX_UAT_PAGE) or
 * !agx_fwcpu_va_ok(block_fwva, 0x4000); else *word = agx_rtkit_gfx_init_word(block_fwva), and agx_fwcpu_init_va(*word) == block_fwva. */
agx_status agx_rtkit_gfx_init_word_checked(uint64_t block_fwva, uint64_t *word);
/* Post the init word on 0x20, then receive until the ready word has been handled (which sends the 0x89
 * ack on 0x21) [PROVEN order]. Needs agx_rtkit_boot first and the block UAT-mapped and filled
 *. BLOCKING: polls the mailbox for up to AGX_RTKIT_BOOT_TIMEOUT_US
 * per word, so call it from StartDevice at PASSIVE_LEVEL, never from the ISR or the DPC. It is the only consumer
 * of the outbox until it returns: the ISR and the DPC do not touch the mailbox while rx_owner is AGX_RX_BRINGUP.
 * When the ready word has been handled, ownership passes to the DPC (through agx_sync_isr, which also enables the outbox
 * line, OUTBOX0_CTRL bit 0 by RMW, if agx_asc_start ran in late mode (asc_outbox_late; in macOS order it is already set and not written); any word already pending is popped into the receive ring there and the DPC is queued for it) and AGX_OK is returned. On any error the owner stays AGX_RX_BRINGUP.
 * AGX_EIO if the state is not ROLLCALL_DONE, or if agx_os.sync_isr refused the hand-off (returned 0: the owner stays AGX_RX_BRINGUP
 * and the DPC would never consume), AGX_EINVAL if the DPC already owns the outbox, and AGX_EINVAL with nothing sent, nothing read and a log line
 * when agx_rtkit_gfx_init_word_checked refuses block_addr (not inside the firmware CPU's slot 2, or not 16 KiB aligned; plan AU4-1). */
agx_status agx_rtkit_gfx_init(agx_dev *dev, uint64_t block_addr);
/* agx_rtkit_gfx_init in three parts, for two firmwares (agx_bringup.h struct agx_fw1; rk->defer_ack set):
 *   agx_rtkit_gfx_init_send: the checks and the init word of agx_rtkit_gfx_init, nothing received.
 *   agx_rtkit_gfx_wait_ready: receive on dev until its ready word has been handled (rk->ready_seen); in between, every word pending in
 *     `also`'s outbox (another instance still owned by bring-up, may be NULL) is handled too, so the first firmware is not left with a full
 *     outbox while the second boots. Polls in AGX_MBOX_POLL_US steps for up to AGX_RTKIT_BOOT_TIMEOUT_US without a word on dev
 *     (AGX_ETIMEDOUT). The first error of dev's handler stops it; also's are logged by the handler and ignored. BLOCKING, PASSIVE_LEVEL.
 *   agx_rtkit_gfx_ack: after the ready word, the 0x89 ack on 0x21, gfx_ready, then the hand-off to the DPC exactly as agx_rtkit_gfx_init.
 * Each returns AGX_EINVAL when dev has no rtkit or the DPC already owns the outbox; agx_rtkit_gfx_init_send also AGX_EIO before ROLLCALL_DONE,
 * agx_rtkit_gfx_ack AGX_EIO before the ready word or after the ack. */
agx_status agx_rtkit_gfx_init_send(agx_dev *dev, uint64_t block_addr);
agx_status agx_rtkit_gfx_wait_ready(agx_dev *dev, agx_dev *also);
agx_status agx_rtkit_gfx_ack(agx_dev *dev);
/* ISR body for the outbox line (DIRQL, interrupt lock held; call it after agx_rtkit_isr_gate returned true). Pops every pending outbox
 * item, word1 then word0 like agx_mbox_recv (K-47: macOS order, reading both words always pops), into the receive
 * ring, so that the level line AIC 2800 drops by itself (: it follows the FIFO count, there is no ack). Bounded: at most
 * AGX_RTKIT_RXQ_LEN pops, never waits, never logs, never allocates. Queues the DPC when it moved a word or gated the line.
 * Ring full with words still in the FIFO: stops popping, counts it in rx_overflow, and clears OUTBOX0_CTRL bit 0 by the V6 RMW
 * (agx_asc_outbox_gate: read, replace bit 0, write back, every other bit as read) so the line is down; the words stay in the FIFO and
 * the DPC sets the bit again once it has emptied the ring. labels, one by one:
 *   - bit 0 is the hardware enable of the outbox-not-empty line to the AIC: PROVEN (V6:395-401; _enableOutbox byte level, 25.2);
 *   - the RMW writes FIFOCNT 23:20, OVERFLOW 18, EMPTY 17, FULL 16, RPTR 15:12 and WPTR 11:8 back unchanged and no software path can flush
 *     or reset the FIFO (OUTBOX0 data 0x8830/0x8838 have no flush anywhere): queued words survive a bit-0 toggle, PROVEN at kext level
 *     (25.2 "Survival", "no flush/reset path ... PROVEN, negative");
 *   - clearing bit 0 deasserts the line with the FIFO non-empty: INFERRED, near-PROVEN (a line enable gates the level; macOS's stopCPU
 *     clears it first, while words may be pending, and nothing storms); that the drop is immediate (combinational) is INFERRED only and
 *     stays UNRESOLVED until an AIC HwIntMon poll or a scope shows it (25.4); rx_overflow in the DPC log is the evidence on hardware;
 *   - the line returns when bit 0 is set again iff the FIFO is still non-empty and the words are then delivered: INFERRED, strongly
 *     supported (startCPUWithOptions re-enables with no drain or flush in between; 25.2 "Delivery after re-set");
 *   - OUTBOX0_CTRL bit 18 (OVERFLOW) W1C-ness and which of 0x8830/0x8838 is the pop read stay open (V6 17.5, 25.4): both words are read
 *     on every pop. The observation's own guidance (25.2 "Windows guidance") is this back-pressure path.
 * Returns true if it handled the line (moved a word or gated it), false if there was nothing to do. */
_Bool agx_rtkit_isr_pull(agx_dev *dev);
uint32_t agx_rtkit_rx_overflow_count(const agx_dev *dev);
/* ISR gate (DIRQL): true once the DPC owns the outbox, i.e. the firmware has said ready. Until then the whole ISR
 * returns FALSE without a register read: the mailbox belongs to StartDevice, and the GPU window may be unmapped or
 * unpowered. The ISR is already interrupt-synchronized; this takes no lock. */
_Bool agx_rtkit_rx_armed(const agx_dev *dev);
/* true for the one agx_os.sync_isr callback that arms the outbox (the hand-off of agx_rtkit_gfx_init): it sets the owner to the DPC,
 * may enable the outbox line and pulls the FIFO into the ring, so from its first store on the ISR may run. A glue that cannot take
 * the interrupt lock must skip it (return 0) even before the hand-off, never run it unsynchronized. */
_Bool agx_rtkit_sync_fn_arms(void (*fn)(void *ctx));
/* The ISR's entry check (DIRQL): agx_rtkit_rx_armed, and when not armed it counts the interrupt in rtkit.early_isr
 * (saturating) first. No register access, no wait, no DPC: this is the whole pre-ready ISR. The count is a diagnostic, not
 * a cure. What can reach it before ready: the outbox line (AIC 2800, level) if the bit-0 gate is on during bring-up (macOS
 * order, dev->asc_outbox_late == 0: it asserts as soon as the firmware's HELLO is in the FIFO, until StartDevice pops it) and
 * the sgx lines 450/2463/2465, which cannot assert before ready on this Mac. In macOS order the only protection
 * against the outbox line is that the platform keeps it masked until dxgkrnl connects the interrupt (an AIC vector is masked
 * at AIC start [PROVEN]); with asc_outbox_late == 1 the device itself holds it down until the hand-off. StartDevice
 * logs the count. */
_Bool agx_rtkit_isr_gate(agx_dev *dev);
uint32_t agx_rtkit_early_isr_count(const agx_dev *dev);
/* DPC (DISPATCH_LEVEL): consume the receive ring (filled by agx_rtkit_isr_pull) into agx_rtkit_handle, in order, but only as the owner and
 * only one DPC at a time. The DPC never reads the OUTBOX0 registers: the ISR owns the FIFO. Each entry is taken under the interrupt lock
 * (agx_sync_isr), and the claim is let go only while the ring is empty, checked under the same lock; once the ring is empty a gated line
 * (ring overflow) is enabled again there. A word the ISR pushes after that check raises an interrupt after rx_dpc_active is clear, whose
 * DPC claims. Returns AGX_OK without touching the ring when the DPC does not own the outbox (bring-up polls) or another DPC is
 * already draining. *gfx_events (may be NULL) = firmware event words handled by this call.
 * Otherwise the first non-AGX_OK status of agx_rtkit_handle (the drain continues past it).
 * AGX_EIO when agx_os.sync_isr refused (returned 0, the interrupt lock could not be taken after the hand-off): the claim was not
 * taken, or a pop / the release was skipped and the drain stopped there; nothing is replayed, the entries stay in the ring. */
agx_status agx_rtkit_dpc_drain(agx_dev *dev, uint32_t *gfx_events);
/* (the drain also pushes out words queued by the non-waiting senders, and queues the DPC again, at most
 * AGX_RTKIT_TX_REQUEUE_MAX times in a row, if the inbox is still full after it.) */
/* Poll mode (steps 2-4, Ruling D-14, design 6.5): from a periodic timer DPC at DISPATCH_LEVEL (1 ms), instead of an outbox interrupt.
 * Before the hand-off (rx_owner == AGX_RX_BRINGUP, or no rtkit yet, or after agx_rtkit_rx_disarm) it returns AGX_OK without any access:
 * no register, no interrupt lock, no state change (the owner is peeked without the lock; the pull below re-checks it under the lock, so
 * a hand-off or a disarm racing the peek costs at most one tick). After it: runs agx_rtkit_isr_pull inside agx_sync_isr (the interrupt
 * lock, the same rules as the ISR: the only reader of the OUTBOX0 registers, bounded to one ring's worth per call, the full-ring gate
 * and its re-enable by the drain unchanged; its agx_queue_dpc is kept, the queued DPC finds the ring empty or loses the claim), then
 * agx_rtkit_dpc_drain(dev, gfx_events) under the one-DPC claim, so a poll and an interrupt DPC never both consume. Adds no new
 * concurrency rule. *gfx_events (may be NULL) = firmware event words handled by this call. AGX_EIO when agx_os.sync_isr refused the
 * pull (nothing popped, no drain); otherwise what agx_rtkit_dpc_drain returns. */
agx_status agx_rtkit_poll(agx_dev *dev, uint32_t *gfx_events);
/* StopDevice / failed StartDevice: first the outbox-line gate (OUTBOX0_CTRL bit 0, RMW) is cleared, then ownership goes
 * back to AGX_RX_BRINGUP (the ISR goes quiet), both inside one agx_sync_isr callback; then wait a bounded time for a running
 * DPC to leave agx_rtkit_dpc_drain. The gate is written only if agx_asc_start ran (dev->asc_started), and the flag is cleared
 * with it, so a second call or a bring-up that never reached the ASC touches no register. PASSIVE_LEVEL.
 * AGX_OK: disarmed and no DPC running. AGX_ETIMEDOUT: disarmed, a DPC was still draining after the bounded wait.
 * AGX_EIO: agx_os.sync_isr refused (returned 0): nothing was disarmed, the ISR and DPC may still run and the caller must not
 * unmap the windows. */
agx_status agx_rtkit_rx_disarm(agx_dev *dev);
/* Kick transport installed in agx_chans.send_kick: sends word on endpoint 0x21 via the role slot +0x8a8
 * (sendAsyncNoteToFirmware) [PROVEN code]. role 1 (gfx1-asc) has no mailbox in dev:
 * AGX_EUNRESOLVED. AGX_EINVAL before the ready word . Fire-and-forget: no reply.
 * Callable at DISPATCH_LEVEL (DxgkDdiSubmitCommand runs there, d3dkmddi.h) and NEVER WAITS: queued words go out first
 * (order is kept), then this word; if the inbox is full the word is queued and the DPC is queued to retry, and AGX_OK
 * is returned. AGX_EAGAIN when the queue itself is full (the word is not sent, the caller may retry). */
agx_status agx_rtkit_send_kick(agx_dev *dev, unsigned role, uint64_t word);

/* Unmap (agx_uat_unmap; the TLB invalidate stays UNRESOLVED, agx_uat.h) and free every buffer the IOP asked for, and let the band be handed out
 * again. Call it only after the ASC has stopped using them (teardown after agx_power_off). Safe with no buffers and with no UAT.
 * Kept cases (Ruling D-11, grow-only while the firmware is live): a buffer whose unmap is refused stays allocated and in its slot, and a
 * block leaked by a part-way map failure (buf_leaked != 0) is never freed. Either one makes the result AGX_EUNRESOLVED and leaves the
 * band closed (buf_va_next unchanged), so no later request is mapped over a live leaf. AGX_OK means nothing is kept. */
agx_status agx_rtkit_release_buffers(agx_dev *dev);

/* codec; endpoint ids this driver uses are below 0x100, so the low byte of word1 is the id */
uint8_t agx_rtkit_msg_ep(uint64_t word1);
uint8_t agx_rtkit_msg_type(uint64_t word0);
/* word0 of a message: type in [55:52], payload in [51:0]. On M5 the endpoint is not part of word0
 * (it is word1, see the layout note above); ep is accepted for symmetry with agx_rtkit_msg_ep and
 * must be passed to agx_mbox_send as msg1. */
uint64_t agx_rtkit_make(uint8_t ep, uint8_t type, uint64_t payload);

/* The pure protocol helpers behind agx_rtkit_boot / the buffer replies (host-testable, no device):
 * the START_EP set for an announced roll-call mask, 0x20/0x21 first (the firmware reads its init word
 * before anything else), then EVERY announced system endpoint 1..0xf ascending
 * (S1-C item 5, the the analysis generic rule d2a4dc92: all announced system endpoints are started, known or
 * not — the live preloaded firmware is authoritative and its announced set can differ from any payload
 * file's). Application endpoints other than 0x20/0x21 are never host-started (0x22/0x23 are
 * firmware-started, VR3 Q3) and are only logged. out has room for AGX_RTKIT_BOOT_MAX_START entries;
 * the return is the count (<= AGX_RTKIT_BOOT_MAX_START). */
unsigned agx_rtkit_boot_start_eps(uint64_t announced, uint8_t out[AGX_RTKIT_BOOT_MAX_START]);
/* word0 of a buffer reply: unit in bits 53:52, count in bits 51:44, the 44-bit GPU VA of the mapping.
 * Every endpoint gets this common layout ( [PROVEN for eps 1/2/4]; S1-C
 * item 5 generalizes it to every announced endpoint, the analysis ffa7ac3d) except the documented
 * endpoint-specific formats: the analytics endpoint's reply ORs in AGX_RTKIT_BUF_REPLY_ANALYTICS_FLAG.
 * observation analysis attributes a different reply shape (type<<48 | va44) to a kdebug endpoint's handler
 * (RTBuddyKdebugEndpoint::_handleBufferRequest); the g17s firmware never announces ep 3
 * (VR2 Q2), and if live firmware does, the common reply is sent per the the analysis generic rule — the
 * H2 capture adjudicates. */
uint64_t agx_rtkit_buf_reply_word(unsigned ep, unsigned unit, unsigned count, uint64_t gpu_va);


/* ---- suspend / resume inside one boot (`agxfw suspend` / `agxfw resume`) ----
 * RTKit power-state values: QUIESCED 0x10 (AP and IOP), SLEEP 0x201 (what macOS RTBuddy sends for sleep; state 1 ends in a masked WFI loop and must not be used), WAKE 0x220. */
#define AGX_RTKIT_PWR_QUIESCED 0x10u
#define AGX_RTKIT_PWR_SLEEP    0x201u
#define AGX_RTKIT_PWR_WAKE     0x220u
/* resume flags */
#define AGX_RTKIT_RESUME_NO_START_EP 1u /* do not start the endpoints again after the wake */
#define AGX_RTKIT_RESUME_NO_AP_ON    2u /* no AP_PWR_STATE on at the end */
#define AGX_RTKIT_RESUME_NO_WAKE     4u /* no IOP_PWR_STATE 0x220 (diagnostic) */
#define AGX_RTKIT_RESUME_GFX_INIT    8u /* experiment: the handshake leaves the outbox with the caller (no hand-off) and re-arms the ready / ack bookkeeping so that agx_rtkit_gfx_init_send, agx_rtkit_gfx_wait_ready and agx_rtkit_gfx_ack can run again as at boot */
#define AGX_RTKIT_RESUME_SETTLE_US   20000u /* words behind the handshake are served for this long */
struct agx_rtkit_susp {
    agx_status ap_st, iop_st;     /* AGX_OK = acked; AGX_ETIMEDOUT = no ack in the wait */
    uint64_t ap_ack, iop_ack;
    uint32_t ap_ack_us, iop_ack_us; /* about, in 10 us steps */
    uint32_t other;               /* words that were not the ack */
    uint32_t cpu_status, idle_status;
};
/* AP_PWR_STATE 0x10 + ack, IOP_PWR_STATE 0x201 + ack, each waited ack_wait_us. Needs rx_owner == AGX_RX_BRINGUP (agx_rtkit_rx_disarm first). A missing IOP ack is not an
 * error (out->iop_st says it); a missing AP ack is. Sets the handshake state to WAIT_HELLO. Frees and resets nothing. PASSIVE_LEVEL. */
#define AGX_RTKIT_SUSPEND_AP_ONLY 1u /* quiesce only: AP_PWR_STATE 0x10 + ack, no IOP_PWR_STATE (the firmware keeps running, the GPU stays powered); the way back is agx_rtkit_ap_on */
agx_status agx_rtkit_suspend(agx_dev *dev, unsigned role, unsigned flags, uint32_t ack_wait_us, struct agx_rtkit_susp *out);
/* The way back from a quiesce-only suspend: AP_PWR_STATE on (0x20), its ack waited, the outbox handed back. */
agx_status agx_rtkit_ap_on(agx_dev *dev, unsigned role, uint32_t ack_wait_us, uint32_t *ack_us);
struct agx_asc_susp_halt { uint32_t idle_status, cpu_status, cc0, cc1, cc2, idle_us; _Bool idle; };
/* The macOS stop: wait for IDLE_STATUS & 3 (idle_wait_us), outbox line off, CPU_CONTROL bit 4 cleared, then bit 5 (two writes). */
agx_status agx_asc_suspend_halt(agx_dev *dev, unsigned role, uint32_t idle_wait_us, struct agx_asc_susp_halt *out);
struct agx_rtkit_resume { uint32_t cc0, cpu_status, idle_status, hello_us, words; _Bool gfx_ready_word; };
/* RUN if clear, IOP_PWR_STATE 0x220, then the management handshake (HELLO, roll-call, START_EP, AP_PWR_STATE on) with every word logged and an unexpected order accepted;
 * no GFX init word, no wait for a GFX ready word, no table / ring / firmware-data write. word_wait_us bounds the silence before each word. Ends with the outbox handed back to
 * the ISR / DPC. Needs rx_owner == AGX_RX_BRINGUP. PASSIVE_LEVEL. */
agx_status agx_rtkit_resume(agx_dev *dev, unsigned role, unsigned flags, uint32_t word_wait_us, struct agx_rtkit_resume *out);
void agx_rtkit_gfx_reinit_begin(agx_dev *dev);
agx_status agx_rtkit_rx_handback(agx_dev *dev);

#endif
