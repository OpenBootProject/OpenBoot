/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* `pmp-m5c` main-core half (plan 2026-11-15-pmp-m5c1.md, design stage M5C1): the pure ApplePMPv2 endpoint-0x20
 * protocol engine and the hold-state run. The message table is PROVEN in m5c-endpoint-analysis.md §2.2 from the
 * t6050pmp firmware's own init task; v1 Startup/Configure/Init words, the 0x46 host registry set and any PM/CLPC
 * vote are NOT part of M5C1 and exist nowhere in this unit. The engine runs over injected send/recv/map/read/write/
 * alloc/prop/clock seams, so every request/reply word, the DVA buffer access order and the wrong/late/fault/timeout
 * stops are host-testable; the firmware wiring passes rtkit/dart-backed callbacks. */

#ifndef PMP_M5C_H
#define PMP_M5C_H

#include <stddef.h>

#include "pmp_m5b_main.h" /* pmp_m5b_rd32/pmp_m5b_wait and the shared witness addresses */
#include "types.h"

/* The wire words (type nibble bits 55:52, subtype bits 51:48; the enum key is bits 47:32 = the word >> 48). */
#define PMP_M5C_MSG_MEM_INIT (0x10ULL << 48)     /* firmware -> host, MEM_INIT_REQ */
#define PMP_M5C_MSG_MEM_INIT_OK (0x11ULL << 48)  /* host reply: low-48 = window table DVA, 0 = none (macOS) */
#define PMP_M5C_MSG_MEM_ALLOC (0x12ULL << 48)    /* firmware -> host, size = low 24 bits */
#define PMP_M5C_MSG_MEM_ALLOC_OK (0x13ULL << 48) /* host reply: low-48 = buffer DVA */
#define PMP_M5C_MSG_MEM_FREE (0x14ULL << 48)     /* firmware -> host, addr = low 48 */
#define PMP_M5C_MSG_MEM_FREE_OK (0x15ULL << 48)  /* host reply: bare, the mapping is retained */
#define PMP_M5C_MSG_PING (0x20ULL << 48)         /* host -> firmware liveness ping (subtype+1 ack) */
#define PMP_M5C_MSG_PING_ACK (0x21ULL << 48)
#define PMP_M5C_MSG_REG_INIT (0x30ULL << 48)     /* firmware -> host, low-48 = 16-byte buffer DVA */
#define PMP_M5C_MSG_REG_INIT_OK (0x31ULL << 48)  /* host reply: bare */
#define PMP_M5C_MSG_ADVERTISE (0x32ULL << 48)    /* firmware -> host, low-48 = 0x50 name buffer DVA */
#define PMP_M5C_MSG_ADVERTISE_OK (0x33ULL << 48) /* host reply: index<<32 | size, size 0 = unknown property */
#define PMP_M5C_MSG_RM_ENTRY (0x34ULL << 48)     /* firmware -> host, index = low 16 */
#define PMP_M5C_MSG_RM_ENTRY_OK (0x35ULL << 48)  /* host reply: echo the low-16 index */
#define PMP_M5C_MSG_SET_ENTRY (0x36ULL << 48)    /* firmware -> host, id = low 16 */
#define PMP_M5C_MSG_SET_ENTRY_OK (0x37ULL << 48) /* host reply: count of applied entries, 0 in M5C1 */

/* The pump windows: how long the init requests may take, how long silence means the config builder is done, and
 * the whole-exchange cap. */
#define PMP_M5C_INIT_WAIT_MS 5000u
#define PMP_M5C_PUMP_IDLE_MS 300u
#define PMP_M5C_SERVE_MS 3000u /* quiet time on endpoint 0x20 that ends the serving phase */
#define PMP_M5C_PUMP_OVERALL_MS 12000u
#define PMP_M5C_PING_WAIT_MS 1000u
#define PMP_M5C_MAX_MSGS 4096u
/* the largest property written to the firmware's value buffer (the firmware allocates 0x4000 for it) */
#define PMP_M5C_VALUE_MAX 0x4000u

/* The PTD witnesses: both PMP-STATUS candidates and DVFS-STATE, value+meta, twice PMP_M5B_PTD_SAMPLE_MS apart. */
#define PMP_M5C_PTD_PMP_STATUS0_PA 0x284240010ULL
#define PMP_M5C_PTD_PMP_STATUS100_PA 0x284240100ULL
#define PMP_M5C_PTD_DVFS_STATE_PA 0x284240080ULL

/* The injected IO. Every callback returns 0 on success unless documented otherwise; a negative return or an
 * unmapped DVA stops the exchange without retry or undo. */
struct pmp_m5c_io {
    /* 1: *msg set, 0: timeout_ms elapsed, <0: fault. Only EP-0x20 application traffic reaches recv. */
    int (*recv)(void *ctx, u64 *msg, u32 timeout_ms);
    int (*send)(void *ctx, u64 msg); /* 0 ok, <0 fault */
    u64 (*dva_to_pa)(void *ctx, u64 dva); /* ~0ULL when unmapped */
    int (*read)(void *ctx, u64 pa, void *dst, u32 len);
    int (*write)(void *ctx, u64 pa, const void *src, u32 len);
    /* allocate normal EL2 RAM mapped into dart-pmp0: 0 on failure, else the PA, *dva set; the mapping is retained */
    u64 (*alloc)(void *ctx, u32 size, u64 *dva);
    /* the host property fixture: false = unknown (the Advertise reply is size 0 and touches nothing) */
    bool (*prop)(void *ctx, const char *name, u32 nlen, const void **data, u32 *size);
    u64 (*now_ms)(void *ctx);
    void *ctx;
    /* optional (last, so existing initialisers leave it NULL): MEM_FREE of a buffer, for a host that recycles */
    void (*release)(void *ctx, u64 dva);
};

/* The exchange state the steps carry: which init request is still expected, the saved value-buffer DVA and the
 * running Advertise index. */
struct pmp_m5c_state {
    u8 phase; /* 0: expect MEM_INIT, 1: expect REGISTRY_INIT, 2: serving */
    u8 has_value_buf;
    u64 value_buf;
    u32 index;
};

/* Handle one received EP-0x20 message: 0 when the reply went out, <0 when the exchange must stop (the log names the
 * reason; nothing is retried and no undo exists). The send log of a session contains only the v2 reply family. */
int pmp_m5c_step(struct pmp_m5c_io *io, u64 msg, char *log, size_t cap, struct pmp_m5c_state *st);

/* Serve the exchange from the first MEM_INIT to the idle window after REGISTRY_INIT: 0 when the config builder's
 * pulls are done, <0 on a stop (timeout, fault, malformed or wrong/late message), each named in the log. */
int pmp_m5c_pump(struct pmp_m5c_io *io, char *log, size_t cap);

/* The whole main-core reply of `pmp-m5c`: the M5B preparation/adoption and the sole RUN (pmp_m5b_boot), endpoint
 * 0x20 start, the pump, one liveness ping, and the PTD witnesses twice at least 2 s apart with the meta verdict.
 * Every failure is a factual partial line in the text, never a retry, a stop, an undo or a chainload. */
int pmp_m5c_main_run(char *text, size_t cap, struct pmp_m5c_io *io, pmp_m5b_rd32 rd, pmp_m5b_wait wait, void *wctx);

/* What a run that served its pump leaves for the standing service (the tick keeps answering the firmware): the
 * devices and the pump state. ok is 0 until a run got as far as "pump served". */
struct pmp_m5c_handover {
    u8 ok;
    struct pmp_m5b_devs devs;
    struct pmp_m5c_state st;
};
const struct pmp_m5c_handover *pmp_m5c_last(void);

/* The standing service (dbg_main.c): the tick's step and the exit path. */
void pmp_svc_tick(u64 now_ms);
void pmp_svc_stop(void);

#endif
