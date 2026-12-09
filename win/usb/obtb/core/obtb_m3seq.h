/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obtb_m3seq: the ACIO M3 RTKit cold-boot handshake as pure logic (no register access, no OS call); host-tested by
 * tests/tb_host/test_obtb_m3seq.c. The glue (kmdf/obtb_bringup.c) pops each message from the mailbox, feeds it here and
 * writes back what this returns.
 *
 * The sequence is the one that passed on hardware (tbmon `tb m3fast 2 206`, runs tb5-deep-6..10 and tb5-h5-default, port 2):
 *   IOP HELLO (type 1, versions 11..12)        -> AP HELLO ack, min = max = 12          0x00200000000c000c
 *   IOP EPMAP block 0 (ep 0, 1, 2), MORE        -> AP EPMAP reply base 0, MORE (bit 0)   0x0080000000000001
 *   IOP EPMAP block 1 (ep 0x20), LAST           -> AP EPMAP reply base 1, LAST (bit 51)  0x0088000100000000
 *   AP STARTEP crashlog (ep 1)                                                         0x0050000100000002
 *   IOP crashlog buffer request on ep 1         -> AP reply on ep 1, same pages, address 0 (no crash buffer)
 *                                                  e.g. 0x0010400010009a00 -> 0x0010400000000000
 *   IOP power ack (type 7)                      -> AP power ON, exactly once                0x00b0000000000020
 *   IOP AP-power ack (type 0xb)                 -> ready
 * The M3's boot power transition waits without a time limit for the crashlog start and the buffer answer; an AP power
 * message sent before the type 7 is not processed, and a second one panics the firmware: the sequencer never sends two.
 * Syslog (ep 2) and drmb (0x20) are announced but not started (not needed for the router read; HW tb5-deep-6..10).
 * Message layouts: type bits 55:52 (4 bits), EPMAP base bits 34:32, LAST bit 51, buffer pages bits 51:44.
 */
#ifndef OBTB_M3SEQ_H
#define OBTB_M3SEQ_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Mailbox registers, offsets in the acio-cpu reg 0 row (OBTB_ROW_MAILBOX). The data words are accessed 64 bits wide, as
 * the hardware-proven monitor does; writing A2I_MSG1 (endpoint in its low byte) commits the message, reading I2A_MSG1
 * pops it. */
#define OBTB_MB_A2I_CTRL 0x110u /* bit 16 inbox full, bit 17 inbox empty */
#define OBTB_MB_I2A_CTRL 0x114u /* bit 17 outbox empty */
#define OBTB_MB_A2I_MSG0 0x800u
#define OBTB_MB_A2I_MSG1 0x808u
#define OBTB_MB_I2A_MSG0 0x830u
#define OBTB_MB_I2A_MSG1 0x838u
#define OBTB_MB_FULL 0x00010000u
#define OBTB_MB_EMPTY 0x00020000u

int obtb_mb_inbox_full(uint32_t a2i_ctrl);
int obtb_mb_inbox_empty(uint32_t a2i_ctrl);
int obtb_mb_outbox_empty(uint32_t i2a_ctrl);
uint8_t obtb_mb_ep(uint64_t msg1); /* endpoint of a popped message: low byte of msg1 */

/* Endpoints (endpoint table of the M3 image: 0 management, 1 crashlog, 2 syslog, 0x20 drmb). */
#define OBTB_EP_MGMT 0u
#define OBTB_EP_CRASHLOG 1u
#define OBTB_EP_SYSLOG 2u

/* Management message types. */
#define OBTB_RTK_HELLO 1u
#define OBTB_RTK_HELLO_ACK 2u
#define OBTB_RTK_STARTEP 5u
#define OBTB_RTK_IOP_PWR_ACK 7u
#define OBTB_RTK_EPMAP 8u
#define OBTB_RTK_AP_PWR 0xbu
#define OBTB_RTK_PWR_ON 0x20u
#define OBTB_RTK_VER_MIN 11u
#define OBTB_RTK_VER_MAX 12u

/* ---- codec ---- */
unsigned obtb_rtk_type(uint64_t m0);
uint64_t obtb_rtk_hello_ack(unsigned ver);
uint64_t obtb_rtk_epmap_reply(unsigned base, int last);
uint64_t obtb_rtk_startep(unsigned ep);
uint64_t obtb_rtk_buf_reply(uint64_t request, uint64_t addr); /* type 1, the request's page count, addr bits 43:0 */
uint64_t obtb_rtk_ap_power(unsigned state);

/* ---- sequencer ---- */
enum obtb_m3_state {
	OBTB_M3_IDLE = 0,
	OBTB_M3_WAIT_HELLO,
	OBTB_M3_WAIT_EPMAP,
	OBTB_M3_WAIT_BUFREQ, /* crashlog started, waiting for its buffer request on ep 1 */
	OBTB_M3_WAIT_IOP_PWR,
	OBTB_M3_WAIT_AP_PWR,
	OBTB_M3_READY,
	OBTB_M3_CRASHED, /* a crashlog message after ready: the firmware reports a crash (no buffer was given) */
	OBTB_M3_FAILED
};

struct obtb_m3_tx {
	uint64_t m0;
	uint8_t ep;
};

#define OBTB_M3_MAXTX 2u

struct obtb_m3seq {
	int state;
	unsigned ver;
	uint32_t epmap[8]; /* endpoint bits announced by the IOP */
	int ap_sent;       /* the AP power ON went out (never twice) */
	uint32_t iop_pwr, ap_pwr;
	uint64_t bufreq;   /* the crashlog buffer request as received */
	const char *fail;  /* why the sequence failed, or NULL */
	unsigned rx, ignored;
};

void obtb_m3seq_start(struct obtb_m3seq *s); /* call right after the reconfig edge: state WAIT_HELLO */
/* Feed one popped message. Writes up to OBTB_M3_MAXTX messages to send, in order, to tx and their count to *ntx.
 * Returns the new state. Messages that do not belong to the current step are counted in s->ignored. */
int obtb_m3seq_rx(struct obtb_m3seq *s, uint64_t m0, uint8_t ep, struct obtb_m3_tx *tx, unsigned *ntx);
int obtb_m3seq_done(const struct obtb_m3seq *s); /* READY, CRASHED or FAILED */
/* Failure ceiling for the wait of the current state, microseconds (the hardware answered each step in under 10 ms). */
uint32_t obtb_m3seq_ceiling_us(int state);
const char *obtb_m3seq_name(int state);
int obtb_m3seq_ep_announced(const struct obtb_m3seq *s, unsigned ep);

#ifdef __cplusplus
}
#endif

#endif
