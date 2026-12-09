/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obcm_pkt.h: libobcm packet layer.
 *
 * USB4 / Thunderbolt control packets on NHI ring 0: CRC32C, route string, encode / decode
 * of config read / write requests and responses, notification, plug event and error ack,
 * a synchronous config-space client, and the router-operation sequence.
 *
 * Every number below comes from the observed behaviour of the reference system (macOS), from
 * the names and bit positions of the Windows USB4 router driver interfaces (names only, no code),
 * or is marked INFERRED / UNKNOWN. Conformance against the USB4 specification is postponed.
 * Nothing here is copied from Linux.
 *
 * PERFORMANCE: nothing in here polls in steady state. The transport
 * completes a request from an interrupt / ring event (see struct obcm_xport). The only bounded
 * waits are the router-operation completion poll (bring-up, mirrors macOS) and the
 * caller-supplied transport timeout.
 */
#ifndef OBCM_PKT_H
#define OBCM_PKT_H

#include <stddef.h>
#include <stdint.h>
#include "tbcore_ops.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- result codes (negative; TB_OK / TB_ERR_* come from tbcore_ops.h) ---- */
enum {
	OBCM_ERR_CRC = -32,      /* frame CRC32C mismatch */
	OBCM_ERR_LEN = -33,      /* frame length does not fit the packet type */
	OBCM_ERR_PROTO = -34,    /* wrong packet type, or response does not match the request */
	OBCM_ERR_DEVICE = -35,   /* the router answered with an error acknowledgment */
	OBCM_ERR_NOTSUP = -36,   /* router operation not supported (ROUTER_CS_26.ONS) */
	OBCM_ERR_OPSTATUS = -37, /* router operation finished with a non-zero status field */
	OBCM_ERR_OPCODE = -38    /* router operation opcode not on the allowlist (nothing was sent) */
};

/* ---- CRC32C ---- */
/* Reflected CRC32C (Castagnoli) polynomial; PROVEN: the polynomial used by the
 * Windows USB4 host router driver for ring-0 frames (also the CRC32C of the USB4 specification). */
#define OBCM_CRC32C_POLY 0x82F63B78u
/* CRC init 0xFFFFFFFF and final invert: PROVEN, same function. The frame stores the result
 * big-endian in the last dword (CalculateCrc32 byte-swaps the final value). */
#define OBCM_CRC32C_INIT 0xFFFFFFFFu

/* ---- packet types, the PDF carried beside the frame (PROVEN, Windows USB4 host router driver) ---- */
enum obcm_pdf {
	OBCM_PDF_READ = 1,
	OBCM_PDF_WRITE = 2,
	OBCM_PDF_NOTIFICATION = 3,
	OBCM_PDF_ERROR_ACK = 4,
	OBCM_PDF_PLUG_EVENT = 5,
	OBCM_PDF_INTER_DOMAIN_REQ = 6,
	OBCM_PDF_INTER_DOMAIN_RESP = 7
};

/* ---- config spaces (PROVEN, USB4_CONFIG_SPACE_TYPE) ---- */
enum obcm_space {
	OBCM_SPACE_PATH = 0,
	OBCM_SPACE_ADAPTER = 1,
	OBCM_SPACE_ROUTER = 2,
	OBCM_SPACE_COUNTER = 3
};

/* ---- frame geometry ---- */
/* Max frame buffer 256 bytes per ring-0 TX slot (PROVEN: `lsl #8` slot stride). */
#define OBCM_FRAME_MAX 256u
/* Route string (8) + header dword (4) + CRC (4) = 16 bytes of fixed overhead: read request
 * is exactly 16 bytes; write request is
 * (dwords + 4) * 4 bytes. */
#define OBCM_FRAME_FIXED 16u
/* Largest payload = (256 - 16) / 4 = 60 dwords. The 6-bit length field would allow 63, the 256 byte
 * slot is the binding limit (INFERRED: macOS / Windows limits for read length not read). */
#define OBCM_MAX_DWORDS 60u
/* Notification, plug event, error ack, write response: 16 bytes. Notification and plug event
 * PROVEN; error ack and write response length INFERRED. */
#define OBCM_SHORT_FRAME 16u

/* ---- header dword layout (PROVEN from SendReadTxCommand / SendWriteTxCommand) ---- */
#define OBCM_HDR_OFF_SHIFT 0u   /* dword offset, 13 bits (mask 0x1fff in both functions) */
#define OBCM_HDR_OFF_MASK 0x1fffu
#define OBCM_HDR_LEN_SHIFT 13u  /* dword length, 6 bits */
#define OBCM_HDR_LEN_MASK 0x3fu
#define OBCM_HDR_ADP_SHIFT 19u  /* adapter / port, 6 bits */
#define OBCM_HDR_ADP_MASK 0x3fu
#define OBCM_HDR_SPC_SHIFT 25u  /* config space, 2 bits */
#define OBCM_HDR_SPC_MASK 0x3u
#define OBCM_HDR_SEQ_SHIFT 27u  /* sequence number, 2 bits */
#define OBCM_HDR_SEQ_MASK 0x3u

/* ---- route string (PROVEN, _ROUTE_STRING) ----
 * Host representation: one uint64_t. Level i (0 = first hop from the host router) is a
 * 6-bit adapter number at bit shift 0, 8, 16, 24 (levels 0..3) and 32, 40, 48 (levels 4..6);
 * bit 63 is the "cm" flag (bit 31 of the first wire dword). On the wire the high dword goes
 * first: dword0 = route >> 32 (levels 4..6, cm), dword1 = route & 0xffffffff (levels 0..3).
 * The wire dword order is INFERRED from the read-request frame the Windows code assembles
 * (route bytes 4..5 at +0, bytes 0..3 at +4) and from the macOS
 * frame `{route_hi, route_lo, ...}`. A zero level ends the route. */
#define OBCM_ROUTE_MAX_DEPTH 7u
#define OBCM_ROUTE_CM (1ull << 63)

/* ---- router operations (PROVEN, Windows USB4 device router driver) ---- */
enum obcm_router_op {
	OBCM_OP_QUERY_DP_RESOURCE = 0x10,
	OBCM_OP_ALLOC_DP_RESOURCE = 0x11,
	OBCM_OP_DEALLOC_DP_RESOURCE = 0x12,
	OBCM_OP_CONNECT_DP_OUT = 0x13,
	OBCM_OP_NVM_WRITE = 0x20,
	OBCM_OP_NVM_AUTH_WRITE = 0x21,
	OBCM_OP_NVM_READ = 0x22,
	OBCM_OP_NVM_SET_OFFSET = 0x23,
	OBCM_OP_DROM_READ = 0x24,
	OBCM_OP_NVM_GET_SECTOR_SIZE = 0x25,
	OBCM_OP_GET_PCIE_DS_ENTRY_MAPPING = 0x30,
	OBCM_OP_GET_CAPABILITIES = 0x31,
	OBCM_OP_SET_CAPABILITIES = 0x32,
	OBCM_OP_BUFFER_ALLOC_REQUEST = 0x33,
	OBCM_OP_BLOCK_SIDEBAND = 0x34,
	OBCM_OP_UNBLOCK_SIDEBAND = 0x35,
	OBCM_OP_GET_CONTAINER_ID = 0x36,
	OBCM_OP_GET_CONNECTORS_INFO = 0x37
};

/* Router operation register block, router config space dword offsets (PROVEN,
 * observed behaviour of the reference system): data dwords start at ROUTER_CS_9 (16
 * dwords), metadata is the 17th dword at ROUTER_CS_25, ROUTER_CS_26 (0x1a) = opcode | OV. */
#define OBCM_ROUTER_CS_OP_DATA 9u
#define OBCM_ROUTER_OP_DATA_DW 16u
#define OBCM_ROUTER_CS_OP_META 25u
#define OBCM_ROUTER_CS_OP_CMD 26u
#define OBCM_OPCMD_OV (1u << 31)       /* operation valid / busy, cleared by the router when done */
#define OBCM_OPCMD_ONS (1u << 30)      /* operation not supported (the reference system reports an error) */
#define OBCM_OPCMD_STATUS_SHIFT 24u    /* status bits 29:24 */
#define OBCM_OPCMD_STATUS_MASK 0x3fu
#define OBCM_OPCMD_OPCODE_MASK 0xffu   /* opcode width INFERRED (all known opcodes < 0x40) */
/* Completion poll: 2000 tries x 500 us delay = 1 s (PROVEN, macOS). Bring-up only; the
 * alternative event is none known (ROUTER_CS_26 raises no interrupt in anything we read: UNKNOWN). */
#define OBCM_OP_POLL_TRIES 2000u
#define OBCM_OP_POLL_DELAY_US 500u
/* DROM read metadata (PROVEN, macOS readEEPROMInternal):
 * (byte offset & 0xfffc) | (dwords << 15); the first 4 dwords give the length, then at most 16. */
#define OBCM_DROM_META_OFF_MASK 0xfffcu
#define OBCM_DROM_META_DW_SHIFT 15u
#define OBCM_DROM_HEAD_DW 4u
/* Capability get / set metadata (PROVEN, macOS get/setRouterCapability): get = cap & 0xf,
 * result bit 31 = supported; set = (cap & 0xf) | 0x100 when enabling. Payload beyond that UNKNOWN. */
#define OBCM_CAP_META_CAP_MASK 0xfu
#define OBCM_CAP_META_ENABLE 0x100u
#define OBCM_CAP_META_SUPPORTED (1u << 31)

/* ---- register bit names (PROVEN bit positions) ---- */
/* ROUTER_CS_4 */
#define OBCM_ROUTER_CS_4 4u
#define OBCM_CS4_CM_VERSION_SHIFT 8u  /* ConnectionManagerUSB4Version bits 15:8; our CM writes 0x20 */
#define OBCM_CS4_CM_VERSION_MASK 0xffu
#define OBCM_CS4_USB4_VERSION_SHIFT 24u /* USB4Version bits 31:24, 0x40 = USB4 v2 */
/* ROUTER_CS_5 */
#define OBCM_ROUTER_CS_5 5u
#define OBCM_CS5_SLP (1u << 0)
#define OBCM_CS5_PCIE_TUNNEL_ON (1u << 24)
#define OBCM_CS5_USB_TUNNEL_ON (1u << 25)
#define OBCM_CS5_USB_HC_ON (1u << 26)
#define OBCM_CS5_CV (1u << 31)
/* ROUTER_CS_6 */
#define OBCM_ROUTER_CS_6 6u
#define OBCM_CS6_SLPR (1u << 0)
#define OBCM_CS6_ROUTER_READY (1u << 24)
/* PORT_CS_18 (lane adapter, USB4 port capability, offset relative to the capability) */
#define OBCM_PORT_CS18_BONDING_ENABLED (1u << 8)
#define OBCM_PORT_CS18_TCM (1u << 9)
#define OBCM_PORT_CS18_ROUTER_DETECTED (1u << 13)
#define OBCM_PORT_CS18_TIP (1u << 24)
/* PORT_CS_19 */
#define OBCM_PORT_CS19_PC (1u << 3)
#define OBCM_PORT_CS19_START_ASYM (1u << 24)
#define OBCM_PORT_CS19_INITIATE_GEN4_RECOVERY (1u << 30)
#define OBCM_PORT_CS19_ENABLE_GEN4_RECOVERY (1u << 31)

/* ---- decoded packet types ---- */
struct obcm_hdr {
	uint64_t route;
	uint8_t space;   /* enum obcm_space */
	uint8_t adapter; /* 0..63 */
	uint16_t offset; /* dword offset, 0..0x1fff */
	uint8_t ndw;     /* dword count 1..OBCM_MAX_DWORDS (0 allowed for write responses) */
	uint8_t seq;     /* 0..3 */
};

/* Notification (pdf 3): eventCode 7:0, adapter 13:8, PG 31:30 PROVEN. PG: 0 not hotplug, 2 hot plug, 3 hot unplug. */
/* Notification event code of an address error: HW tb5-w6a-7, the TS5 answers a read of its unimplemented adapter 15 with it. */
#define OBCM_NOTIF_ERR_ADDR 2u
#define OBCM_NOTIF_PG_NONE 0u
#define OBCM_NOTIF_PG_PLUG 2u
#define OBCM_NOTIF_PG_UNPLUG 3u
struct obcm_notif {
	uint64_t route;
	uint8_t event_code;
	uint8_t adapter;
	uint8_t pg;
};

/* Plug event (pdf 5): adapter 5:0, flag bit 31 PROVEN layout; that bit 31 = 1 means
 * "unplug" is INFERRED (spec convention). */
struct obcm_plug {
	uint64_t route;
	uint8_t adapter;
	uint8_t unplug;
};

/* Error acknowledgment (pdf 4): layout UNKNOWN. We keep the raw dword; `code` is the
 * low byte, INFERRED, never used to branch. */
struct obcm_errack {
	uint64_t route;
	uint32_t raw;
	uint8_t code;
};

/* ---- CRC / route ---- */
uint32_t obcm_crc32c(const uint8_t *p, size_t n);
int obcm_route_from_path(const uint8_t *adapters, unsigned n, uint64_t *route);
unsigned obcm_route_depth(uint64_t route);
unsigned obcm_route_level(uint64_t route, unsigned level);
int obcm_route_valid(uint64_t route);

/* ---- encode: return frame length (>0) or a negative code; buf needs `cap` >= length ---- */
int obcm_encode_read_req(uint8_t *buf, size_t cap, const struct obcm_hdr *h);
int obcm_encode_write_req(uint8_t *buf, size_t cap, const struct obcm_hdr *h, const uint32_t *data);
int obcm_encode_read_resp(uint8_t *buf, size_t cap, const struct obcm_hdr *h, const uint32_t *data);
int obcm_encode_write_resp(uint8_t *buf, size_t cap, const struct obcm_hdr *h);
int obcm_encode_notif(uint8_t *buf, size_t cap, const struct obcm_notif *n);
int obcm_encode_plug(uint8_t *buf, size_t cap, const struct obcm_plug *p);
int obcm_encode_errack(uint8_t *buf, size_t cap, const struct obcm_errack *e);

/* ---- decode: TB_OK or OBCM_ERR_*; never reads past `len`; `data` must hold OBCM_MAX_DWORDS ---- */
int obcm_decode_read_req(const uint8_t *buf, size_t len, struct obcm_hdr *h);
int obcm_decode_write_req(const uint8_t *buf, size_t len, struct obcm_hdr *h, uint32_t *data);
int obcm_decode_read_resp(const uint8_t *buf, size_t len, struct obcm_hdr *h, uint32_t *data);
int obcm_decode_write_resp(const uint8_t *buf, size_t len, struct obcm_hdr *h);
int obcm_decode_notif(const uint8_t *buf, size_t len, struct obcm_notif *n);
int obcm_decode_plug(const uint8_t *buf, size_t len, struct obcm_plug *p);
int obcm_decode_errack(const uint8_t *buf, size_t len, struct obcm_errack *e);

/* ---- transport ----
 * One request / one response. The platform implements this over ring 0: queue the TX frame, ring
 * the doorbell, then sleep until the RX interrupt delivers the matching frame (event driven).
 * `timeout_us` is the bring-up bound; the implementation must not spin for it. It stores the response
 * frame and its PDF; returns TB_OK, or TB_ERR_TIMEOUT when no response arrived. Unrelated frames
 * (notifications, plug events) are routed elsewhere by the implementation, not returned here. */
struct obcm_xport {
	void *ctx;
	int (*xfer)(void *ctx, const uint8_t *req, size_t reqlen, uint8_t pdf,
		    uint8_t *resp, size_t cap, size_t *resplen, uint8_t *resp_pdf,
		    uint32_t timeout_us);
};

struct obcm_cfg {
	const struct tb_ops *ops;
	const struct obcm_xport *xp;
	uint32_t timeout_us;  /* per transaction; caller chooses (no value is proven) */
	uint32_t op_tries;    /* router-op completion polls; default OBCM_OP_POLL_TRIES */
	uint8_t seq;          /* next sequence number (2 bits) */
	uint32_t last_error;  /* raw dword of the last error acknowledgment */
};

void obcm_cfg_init(struct obcm_cfg *c, const struct tb_ops *ops, const struct obcm_xport *xp, uint32_t timeout_us);
int obcm_cfg_read(struct obcm_cfg *c, uint64_t route, uint8_t space, uint8_t adapter,
		  uint16_t offset, uint32_t ndw, uint32_t *out);
int obcm_cfg_write(struct obcm_cfg *c, uint64_t route, uint8_t space, uint8_t adapter,
		   uint16_t offset, uint32_t ndw, const uint32_t *in);

/* Router operation, the macOS sequence: write data + metadata (ROUTER_CS_9, 17 dwords),
 * write ROUTER_CS_26 = opcode | OV, poll ROUTER_CS_26 until OV clears (bounded), ONS -> OBCM_ERR_NOTSUP,
 * status field != 0 -> OBCM_ERR_OPSTATUS, then read back 17 dwords. `in` / `out` may be NULL, else 16
 * dwords. `meta` is the metadata dword; `meta_out` receives the metadata read back (may be NULL). */
/* Allowlist: only opcodes in use (read-only or volatile) are sent; NVM_*, DP resource and every unknown
 * opcode are refused with OBCM_ERR_OPCODE before any register is written. */
int obcm_router_op_allowed(uint8_t opcode);

int obcm_router_op(struct obcm_cfg *c, uint64_t route, uint8_t opcode, uint32_t meta,
		   const uint32_t *in, uint32_t *out, uint32_t *meta_out);
/* DROM chunk read (op 0x24), ndw 1..16 starting at byte `off`. */
int obcm_drom_read(struct obcm_cfg *c, uint64_t route, uint16_t off, uint32_t ndw, uint32_t *out);
/* GetCapabilities (op 0x31): *supported = bit 31 of the returned metadata. */
int obcm_router_cap_get(struct obcm_cfg *c, uint64_t route, uint8_t cap, int *supported);
/* SetCapabilities (op 0x32). */
int obcm_router_cap_set(struct obcm_cfg *c, uint64_t route, uint8_t cap, int enable);

#ifdef __cplusplus
}
#endif

#endif /* OBCM_PKT_H */
