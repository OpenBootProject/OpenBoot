/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* SMC key probe: a read-only walk of the SMC key table (design D§5.8 SMC_KEY_PROBE, , hw-queue Q-BD3).
 * Pure: types.h and its own headers only; the clock comes from the engine's transport, no MMIO (shmem bytes are read
 * through a reader the caller may replace), no printf (lines go to a callback), no floating point.
 *
 * Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2 (ACPI CPPC with EL2-backed registers),
 * later a native Windows driver.
 *
 * Walk, one engine request per smc_probe_step (synchronous smc_eng_run), two phases (BU1-3, D§16 V1 V2):
 *   Phase A (COUNT, then per index INDEX, and for T/F/P/mTPL keys INFO and READ): the guard keys first, so H2 answers
 *   U-B1 even when the round trip is slow. Keys outside T/F/P/mTPL print nothing in phase A (with no usable shmem every
 *   key prints `info n/a`, because the name is then all there is). Phase B (INFO for every other stored name): best
 *   effort, only with a names buffer of at least n entries and a usable shmem; otherwise the line `phase B skip`.
 *   COUNT  READ_KEY "#KEY", 4 bytes. n = bswap32 of the little-endian value (INFERRED: "#KEY in reversed byte order",
 *          recon-t6050-thermal.md:57); if that is 0 or above SMC_PROBE_MAX_KEYS the little-endian value is tried;
 *          both out of range: the raw line ends the probe.
 *   INDEX  GET_KEY_BY_INDEX i -> key name (smc_key_from_index_value).
 *   INFO   GET_KEY_INFO key (only with a usable shmem); record at shmem offset 0: u8 size, 4-byte type code
 *          (SMC_TYPE(b1, b2, b3, b4)), u8 flags (m1n1, Linux). Offset 0x0c (macOS notes) is answered only by the
 *          raw info0 dump after the first key-info: UNRESOLVED U-B2.
 *   READ   READ_KEY key, size from the key-info (the decode uses it; the reply's own length byte, smc_reply_len, is
 *          printed as rlen and not enforced: diagnostic), for keys starting with 'T', 'F' or 'P' and for "mTPL". Values of
 *          4 bytes or fewer come from the reply VALUE (smc_small_data), larger ones (up to 32) from shmem. Decoded
 *          with smc_val_decode_milli, swap = false; the raw bytes let the reader check the other order (U-B6).
 * Only READ_KEY 0x10, GET_KEY_BY_INDEX 0x12 and GET_KEY_INFO 0x13 are encoded; the engine's allowlist refuses
 * everything else anyway.
 *
 * Lines (exact; hw-queue Q-BD3, ):
 *   smc: #KEY raw=<8 hex> n=<n>                (n=bad: both byte orders out of range, last line)
 *   smc: #KEY err <rc>                         (the count read failed on a live engine, last line)
 *   smc: info0 shmem[00..1f]=<64 hex>          (once, after the first successful key-info)
 *   smc: key <name> len <n> type <tttt> flags 0x<ff>        (key-info only: phase B keys, and phase A keys not read)
 *   smc: key <name> len <n> type <tttt> flags 0x<ff> raw <hex> rlen <r> val <milli|unsupported|nan|sat|badsize> <us>us
 *   smc: probe phase A done n=<n> wanted=<w> <us>us   (<us>: since the probe started)
 *   smc: probe phase B skip                           (no names buffer of n entries, or no usable shmem)
 *   smc: key <name> len <n> type <tttt> flags 0x<ff> read err <rc> <us>us
 *   smc: key <name> len <n> type <tttt> flags 0x<ff> read skip size     (key-info size 0 or above 32)
 *   smc: key <name> info n/a                   (no usable shmem: no key-info and no read for any key)
 *   smc: key <name> info err <rc>
 *   smc: index <i> err <rc>
 *   smc: probe stop dead i=<i> | smc: probe stop budget i=<i> | smc: probe done n=<n>
 * (<i> is the index of the key in progress, in the phase in progress.)
 * A dead engine (smc_engine.h) ends the walk with the stop line; the line of the key in flight is not printed.
 * The budget (SMC_PROBE_BUDGET_US from smc_probe_init) is checked before every request. Raw bytes are printed in
 * the order received (byte 0 first). <rc> is the engine's negative code in decimal. */
#ifndef SMC_PROBE_H
#define SMC_PROBE_H

#include "smc_engine.h"
#include "types.h"

#define SMC_PROBE_MAX_KEYS 4096u
#define SMC_PROBE_REQ_TIMEOUT_US 3000000u /* PROVEN constants: macOS _pollForKeyFinished <kext address>-<kext address>
                                             clock_interval_to_deadline(3000000, 1000); unit 3 s INFERRED-high. macOS's gated
                                             path has no deadline (IOCommandGate::commandSleep(void*, unsigned)). The boot
                                             glue sets it with smc_eng_set_timeout before the walk and restores 0 after it. */
#define SMC_PROBE_BUDGET_US 60000000u     /* Ruling unk-verify-r1 (U-B18): phase A must finish at round trips up to about
                                             15 ms; no static latency bound exists (D§16 V1) */
#define SMC_PROBE_SHMEM_MIN 32u  /* bytes of shmem the probe touches (SMC_SHMEM_USE_LEN of smc.h); shorter = no shmem */
#define SMC_PROBE_READ_MAX 32u   /* largest read-key size (smc_proto.h bound) */
#define SMC_PROBE_LINE_MAX 192u  /* longest line plus NUL */

typedef void (*smc_probe_put)(void *ctx, const char *line);
/* One byte of shmem. The default dereferences the pointer (host tests); the hardware caller installs a single-byte
 * device read so that no merged or unaligned access ever reaches the SMC shmem (alignment UNRESOLVED U-B4). */
typedef u8 (*smc_probe_rd8)(const u8 *addr);

enum smc_probe_state {
    SMC_PROBE_COUNT,
    SMC_PROBE_INDEX,
    SMC_PROBE_INFO,
    SMC_PROBE_READ,
    SMC_PROBE_DONE,
    SMC_PROBE_STOPPED,
};

struct smc_probe_info {
    u8 size;
    u32 type;
    u8 flags;
};

struct smc_probe {
    struct smc_engine *e;
    const u8 *shmem;      /* NULL: no usable shmem */
    smc_probe_rd8 rd8;
    smc_probe_put put;
    void *ctx;
    u8 state;             /* enum smc_probe_state */
    bool info0_done;
    bool phase_b;         /* phase B (key-info of the keys phase A did not read) is running */
    u32 *names;           /* phase A stores key i at names[i] (0 when its by-index failed); NULL: none */
    u32 names_cap;
    u32 wanted;           /* keys phase A found with wants_read(name) */
    u32 nkeys, i, key;
    struct smc_probe_info info;
    u64 t0_us;
    char line[SMC_PROBE_LINE_MAX];
    u32 len;
};

/* shmem is used only when non-NULL and shmem_len >= SMC_PROBE_SHMEM_MIN. e NULL: the probe is STOPPED without a line.
 * put may be NULL (nothing printed). Reads the transport clock once (t0_us). */
void smc_probe_init(struct smc_probe *p, struct smc_engine *e, const u8 *shmem, u32 shmem_len, smc_probe_put put,
                    void *ctx);
/* Phase A stores the name of key i at names[i] while i < cap; phase B needs cap >= nkeys. Call after smc_probe_init,
 * before the first step. names NULL or cap 0: no phase B. */
void smc_probe_set_names(struct smc_probe *p, u32 *names, u32 cap);
/* NULL restores the default reader. */
void smc_probe_set_rd8(struct smc_probe *p, smc_probe_rd8 rd8);
/* One engine request (or none on DONE/STOPPED). true while there is more to do; false when DONE or STOPPED. */
bool smc_probe_step(struct smc_probe *p);

#endif
