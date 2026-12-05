// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Interrupt sources of the GFX node and their acks, from the kext's handleEvent dispatch table
 *. The status word of this module is the per-source
 * bitmask in creation order: bit i = ADT source i of the 8-entry list 2448, 2449, 2450, 2451, 450,
 * 2806, 2463, 2465, the same numbering as the enable mask accel+0x730. */
#ifndef AGX_IRQ_H
#define AGX_IRQ_H

#include "agx.h"
#include "agx_regs.h"

enum agx_irq_src {
    AGX_IRQ_FW_EVENT = 0,   /* 2448: firmware-to-host event; hardware source UNRESOLVED */
    AGX_IRQ_GPC_A = 1,      /* 2449: GPC host interrupt */
    AGX_IRQ_GPC_B = 2,      /* 2450: same handler and status register as 1 */
    AGX_IRQ_GPC_C = 3,      /* 2451: same */
    AGX_IRQ_RING_DRAIN = 4, /* 450: drainFirmwareRings for both roles */
    AGX_IRQ_INVALID_5 = 5,  /* 2806: "Invalid interrupt index received"; meaning UNRESOLVED */
    AGX_IRQ_MCW_DSID = 6,   /* 2463: MCW DS-ID clear completion */
    AGX_IRQ_SAPT = 7,       /* 2465: SAPT access violation, fatal */
};
#define AGX_IRQ_SOURCES 8
#define AGX_IRQ_BIT(src) (1u << (src))

/* Sources the kext creates on this Mac: sgx has-kf = 1 masks idx 0..3, interrupts-valid = 0xdf masks idx 5, so
 * only idx 4 (450), 6 (2463) and 7 (2465) exist  RTBuddy-FW page drivers/com.apple.AGXFirmwareKextG17XRTBuddy/
 * [PROVEN property values; the mask rule is INFERRED from AGXG17X 13.2]. The other bits stay
 * in the enum because the handlers are decoded, but nothing raises them here: idx 0..3 only if the GPC path is
 * implemented (per-line GPC type UNRESOLVED, :744, :756), idx 5 never (:747, :756). */
#define AGX_IRQ_CREATED_MASK (AGX_IRQ_BIT(AGX_IRQ_RING_DRAIN) | AGX_IRQ_BIT(AGX_IRQ_MCW_DSID) | AGX_IRQ_BIT(AGX_IRQ_SAPT))

/* What an AIC line number in a _CRS interrupt resource is for. Lines and roles come from the ADT interrupts
 * of sgx and gfx-asc (RTBuddy-FW page :737-738 [PROVEN lists]) and the minimum interrupt plan for the Windows
 * driver (:756 [INFERRED plan]). The gfx-asc roles (2797 inbox empty, 2800 outbox not empty) are INFERRED from
 * the ASCWrap v6 mailbox (:746, AGXG17X page). Short page names G17X/AGX below: see agx_asc_mbox.h. */
enum agx_irq_line_role {
    AGX_IRQ_LINE_NONE,           /* not a line this driver knows */
    AGX_IRQ_LINE_SGX_RING_DRAIN, /* 450 = sgx idx 4: ring drain and the software-signalled firmware event */
    AGX_IRQ_LINE_SGX_MCW_DSID,   /* 2463 = sgx idx 6 */
    AGX_IRQ_LINE_SGX_SAPT,       /* 2465 = sgx idx 7, fatal */
    AGX_IRQ_LINE_ASC_INBOX_EMPTY,  /* 2797 = gfx-asc idx 1: level, asserted whenever the inbox is idle, no host gate; must NOT be in _CRS */
    AGX_IRQ_LINE_ASC_OUTBOX,       /* 2800 = gfx-asc idx 2: firmware-to-host RTKit words pending */
    AGX_IRQ_LINE_NOT_CREATED,    /* 2448..2451 (has-kf masks them), 2806 (interrupts-valid masks it): do not wire */
};
#define AGX_IRQ_LINE_SGX_RING_DRAIN_AIC 450u  /* sgx idx4 [PROVEN] */
#define AGX_IRQ_LINE_SGX_MCW_DSID_AIC   2463u /* sgx idx6 [PROVEN] */
#define AGX_IRQ_LINE_SGX_SAPT_AIC       2465u /* sgx idx7 [PROVEN] */
#define AGX_IRQ_LINE_ASC_INBOX_EMPTY_AIC 2797u /* gfx-asc idx1 [PROVEN], role [INFERRED] */
#define AGX_IRQ_LINE_ASC_OUTBOX_AIC     2800u /* gfx-asc idx2 [PROVEN], role [INFERRED] */
enum agx_irq_line_role agx_irq_line_role(uint32_t aic_line);

/* R-1 (final-review.md, FR2-R1): the roles of the three wanted lines by their position among the _CRS interrupt descriptors, not by the
 * vector value. OpenBoot's SsdtAgx.c lists the lines as vGIC SPIs 140 / 141 / 142 (Ruling D-7), which are not AIC numbers, and pins the order in
 * the test uefi/tests/test_ssdt_agx.c (gpu0_crs_..._interrupts_140_141_142: outbox, MCW, SAPT, no 450 row): index 0 = gfx-asc outbox (AIC 2800),
 * 1 = sgx MCW DS-ID (2463), 2 = sgx SAPT (2465) [that order is OpenBoot's own emission, PROVEN in this tree]. Any other index is
 * AGX_IRQ_LINE_NONE. That the PnP manager keeps the _CRS order in the translated resource list is INFERRED, not shown (UNRESOLVED until the
 * StartDevice log of an image that carries the node, hw-queue HWQ-A12 addendum R-1 shows the index/vector pairs). The glue still reads
 * the vector as an AIC number (agx_irq_line_role), only to refuse a line that must not be wired. */
#define AGX_IRQ_CRS_INDEX_OUTBOX 0u
#define AGX_IRQ_CRS_INDEX_MCW    1u
#define AGX_IRQ_CRS_INDEX_SAPT   2u
enum agx_irq_line_role agx_irq_crs_role(unsigned index);
/* What the glue credits and warns about for the index-th _CRS interrupt whose vector is `vector`: the role by index (agx_irq_crs_role), except
 * when the vector read as an AIC number is a line that must not be in _CRS (NOT_CREATED, INBOX_EMPTY, RING_DRAIN): then that role, so the glue
 * warns about it and credits nothing. The vector never decides a wanted role. */
enum agx_irq_line_role agx_irq_crs_classify(unsigned index, uint32_t vector);

/* The roles whose AIC line may be in _CRS and enabled, because the ISR can tell that the line is up and what to do about it (a level
 * line it can neither lower nor stop reporting storms): 2800 (the ISR pops the FIFO, agx_rtkit_isr_pull; on ring overflow it gates the
 * line at the device, see agx_rtkit.h), 2463 (status 0xd40e10, ack 0xd40400 + 4*dsid) and 2465 (status 0xd24044; fatal: no ack exists
 * and macOS panics [PROVEN]; agx_irq_read_status latches the fault block once, the glue reports the
 * fault to the OS and the device is never acked, never cleared-and-continued).
 * NOT wanted by agx_irq_line_wanted: 450 (sgx idx 4, ring drain; agx_irq_line_wanted_with wants it once agx_fwring is ready, see below).: the idx-4 handler reads no status register and
 * writes no register; the only acknowledgement is the ring read-index store (header+0x00 of the shared ring header, DMB then a u32
 * store, in AGXFirmwareRingValidator::fetchNextEntry, [PROVEN at byte level]), repeated until every firmware->host ring (event,
 * trace, statistics, log; roles 0 and 1) has read == write, and what asserts the line is UNRESOLVED (INFERRED: the ring state itself;
 * the host-side evidence is exhausted). That ack is implemented by agx_fwring.c (observation gives the ring set, slots and masks); before it existed it was not implementable: which ring headers are the firmware->host ring
 * set of a role, their slot counts (held in the consumer validator, validator+0x28) and the entry handling (event types such as GPURestart
 * and ChannelError would be dropped by a blind drain) are not given concretely; the observation itself says to keep 450 masked until the shared
 * rings are mapped and a drainFirmwareRings equivalent runs to completion. An enabled 450 the ISR cannot identify or lower would storm,
 * so it stays out of _CRS (README, "Interrupt lines"). The firmware's 0x42<<48 event word on ep 0x20 reaches the DPC through the 2800 path.
 * Also not wanted: 2797 (permanently asserted when idle, no host gate), 2798/2799 (role UNRESOLVED), 2448..2451, 2806. */
#define AGX_IRQ_ROLES_WANTED \
    ((1u << AGX_IRQ_LINE_SGX_MCW_DSID) | (1u << AGX_IRQ_LINE_SGX_SAPT) | (1u << AGX_IRQ_LINE_ASC_OUTBOX))
_Bool agx_irq_line_wanted(uint32_t aic_line);
/* Same as agx_irq_line_wanted, except that 450 (AGX_IRQ_LINE_SGX_RING_DRAIN) is wanted when fwring_ready (agx_fwring_ready(): the rings are bound
 * and none is stopped; Ruling D-8, ). agx_irq_line_wanted and AGX_IRQ_ROLES_WANTED are unchanged; the glue keeps 450 out of
 * _CRS until the hardware gate (step 5) because the ISR still cannot tell that 450 is up or lower it: the drain runs from the
 * DPC and what asserts the line is UNRESOLVED. */
_Bool agx_irq_line_wanted_with(uint32_t aic_line, _Bool fwring_ready);

/* status bits derivable from GFX registers: MCW and SAPT, the created sources (AGX_IRQ_CREATED_MASK). The GPC
 * group (0xe01014) is not read: its lines 2449..2451 are not created under has-kf = 1, so the ISR must not
 * claim them; agx_irq_ack still acks GPC bits if a caller asks. Source 4 has no status register in the observation
 * and arrives as a line index from the OS or as a firmware event word (agx_rtkit gfx_events). */
uint32_t agx_irq_read_status(agx_dev *dev);
/* SAPT (bit 7): set once, for the first access violation seen. The call latches dev->sapt_fatal and dev->sapt_fault (four reads, no write)
 * and from then on neither reads the SAPT registers nor reports the bit again ("stop claiming"). Registers only: DIRQL-safe. */
/* acks the sources in bits the way their handlers do; AGX_EUNRESOLVED if bit 5 is set, AGX_EIO when
 * MCW_IRQ_PEND is nonzero without the DS-ID bit (the kext panics there) */
agx_status agx_irq_ack(agx_dev *dev, uint32_t bits);
/* on_event for each set bit in creation order, then agx_irq_ack(status); AGX_EINVAL for bits >= 8,
 * AGX_EIO when the fatal SAPT source is pending */
agx_status agx_irq_dispatch(agx_dev *dev, uint32_t status, void (*on_event)(agx_dev *, enum agx_irq_src));

/* Log gate for the "irq sources" line of the WDDM interrupt DPC (final-review L-5, T18 I-4, FR3-LOWS). In poll mode that DPC runs once per
 * outbox pull, up to 1 kHz on a chatty firmware, and the line is the same almost every time. The memo holds the (source set, overflow
 * count) pair of the last line that was written; agx_irq_log_changed returns true when the pair differs from it (and always on the first
 * call of a zeroed memo), stores the new pair, and stores in *repeats (when not NULL) how many identical runs were silent since the last
 * line, so the new line can say what it stands for. Identical runs return false and only count. A NULL memo returns false. No lock:
 * two DPC instances can overlap only when the DPC is requeued while it runs, and the cost of a lost count or one extra line is a log
 * line, never a behaviour.
 * 154b: after AGX_IRQ_LOG_LINES lines a change of the source set alone is silent too (counted in silent); only an overflow-count change, or AGX_IRQ_LOG_EVERY
 * silent runs, writes the next line. A DPC that flips between two source sets otherwise filled 40 % of the extended log in a 6-minute hang loop. */
#define AGX_IRQ_LOG_LINES 64u
#define AGX_IRQ_LOG_EVERY 1024u
struct agx_irq_logmemo {
    _Bool valid;
    uint32_t pending, overflows, silent, lines;
};
_Bool agx_irq_log_changed(struct agx_irq_logmemo *m, uint32_t pending, uint32_t overflows, uint32_t *repeats);

#endif
