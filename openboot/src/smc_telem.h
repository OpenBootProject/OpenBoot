/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* SMC telemetry for the guest (SMC_TELEM=1 images): a periodic, non-blocking, READ-ONLY sampler of a fixed table of SMC keys on the guard's
 * engine, and the versioned telemetry page the guest reads. Pure: types.h, smc_engine.h, smc_proto.h and smc_value.h; the clock is an argument,
 * no MMIO, no printf, no float, never waits. The EL2 glue (el2_smctelem.c) owns the page storage and serves the guest's loads.
 *
 * Shim reason: Windows has no SMC driver (no model for the Apple SMC mailbox); exit path: a native Windows SMC/thermal driver, after which
 * the window and this sampler are removed. Same pattern as the CPPC window: the IPA range is above DRAM, stage 2 leaves it unmapped, every
 * guest load faults to EL2 and is answered from the page (stores are ignored). Serving by trap also lets EL2 enforce freshness AT READ TIME:
 * a page that has not been refreshed for SMCT_STALE_MS reads every derived channel as invalid, whatever the sampler is doing.
 *
 * Page layout (little-endian, 4 KiB, offsets fixed so that AML can read the channels with plain DWORD fields):
 *   0x00 u32 magic SMCT_MAGIC ("OBTM" as bytes)   0x04 u32 version SMCT_VERSION   0x08 u32 seq   0x0c u32 size (0x1000)
 *   0x10 u64 ts_ms (EL2 clock at the last publish)  0x18 u32 flags (SMCT_F_*)  0x1c u32 round (key reads completed, wraps)
 *   0x20 u32 nent  0x24 u32 ent_off (0x100)  0x28 u32 ent_size (16)  0x2c u32 stale_ms (SMCT_STALE_MS)
 *   0x30 u32 reads_ok  0x34 u32 reads_err  0x38 u32 timeouts  0x3c u32 busy (EBUSY submits)
 *   0x40.. derived channels, one u32 each, index = enum smct_ch (SMCT_CH_OFF + 4 * ch): temperatures in tenths of Kelvin (the ACPI unit),
 *          fan speeds in RPM, power in milliwatts; 0 when the channel is not valid. Channel validity is bit ch of VALID_MASK.
 *   0xc0 u32 VALID_MASK (0 when the page is stale)
 *   0x100.. nent entries of 16 bytes: u32 key (smc_fourcc: first character in the high byte), s32 milli (the decoded 'flt ' value in milli-units
 *          of the key's unit: milli-degC, milli-RPM, milli-W), u32 stamp_ms (low 32 bits of the EL2 clock at the read), u16 flags
 *          (SMCT_EF_*), u8 ch (the channel the key feeds, SMCT_CH_NONE for raw-only keys), u8 errs (consecutive failed reads, saturating).
 * Consistency: a seqlock. The writer makes seq odd, stores, makes it even. A reader that needs a consistent set reads seq (even), the words,
 * then seq again, and retries on a change; single words are atomic. The derived channels are what ACPI / agxkmd read (one word each).
 * Read-only by construction: the only opcode this module submits is READ_KEY (smc_enc_read_key); there is no write path in any file of it. */
#ifndef SMC_TELEM_H
#define SMC_TELEM_H

#include "types.h"
#include "smc_engine.h"

#define SMCT_WIN_BASE 0x1F001300000ULL /* IPA above DRAM, next to the CPPC window (0x1F001200000) and the WLAN ECAM (0x1F001400000) */
#define SMCT_WIN_SIZE 0x1000u
#define SMCT_MAGIC 0x4D54424Fu         /* the bytes 'O' 'B' 'T' 'M' in memory (little-endian u32) */
#define SMCT_VERSION 1u
#define SMCT_ENT_OFF 0x100u
#define SMCT_ENT_SIZE 16u
#define SMCT_MAX_ENT 224u              /* SMCT_ENT_OFF + 224 * 16 = 0xF00 <= 0x1000 */
#define SMCT_CH_OFF 0x40u
#define SMCT_VALID_OFF 0xC0u
#define SMCT_STALE_MS 3000u            /* the page is stale when ts_ms is older than this at the time of a read */

enum smct_ch { /* derived channels */
    SMCT_CH_CPU = 0,  /* max of the CPU die sensors, dK */
    SMCT_CH_GPU,      /* max of the GPU die sensors, dK */
    SMCT_CH_SKIN,     /* Ts0P (palm rest), dK */
    SMCT_CH_SKIN2,    /* Ts1P, dK */
    SMCT_CH_AMBIENT,  /* TaLP, dK */
    SMCT_CH_BATTERY,  /* TB0T, dK */
    SMCT_CH_SSD,      /* TH0x (NAND), dK */
    SMCT_CH_WIFI,     /* TW0P, dK */
    SMCT_CH_FAN0,     /* F0Ac, RPM */
    SMCT_CH_FAN1,     /* F1Ac, RPM */
    SMCT_CH_FAN0_MAX, /* F0Mx, RPM */
    SMCT_CH_FAN1_MAX, /* F1Mx, RPM */
    SMCT_CH_PSYS,     /* PSTR, mW (system total) */
    SMCT_CH_PDC,      /* PDTR, mW (DC in) */
    SMCT_CH_PGPU,     /* the build's GPU power key (SMC_TELEM_GPU_PWR_KEY), mW; never valid when the build names none */
    SMCT_CH_COUNT,
    SMCT_CH_NONE = 0xff
};

enum { SMCT_F_LIVE = 1u, SMCT_F_DEAD = 2u, SMCT_F_NOENG = 4u };   /* header flags */
enum { SMCT_EF_VALID = 1u, SMCT_EF_RANGE = 2u, SMCT_EF_SEEN = 4u }; /* entry flags: a decoded value / an implausible value rejected / a read ever completed */

struct smct_entry {
    u32 key;
    s32 milli;
    u32 stamp_ms;
    u16 flags;
    u8 ch;
    u8 errs;
};

struct smct_page {
    u32 magic, version, seq, size;
    u64 ts_ms;
    u32 flags, round;
    u32 nent, ent_off, ent_size, stale_ms;
    u32 reads_ok, reads_err, timeouts, busy;
    u32 ch[(SMCT_VALID_OFF - SMCT_CH_OFF) / 4]; /* SMCT_CH_OFF..0xbf: channels 0..SMCT_CH_COUNT-1, the rest reads 0 */
    u32 valid_mask;
    u32 pad2[(SMCT_ENT_OFF - SMCT_VALID_OFF) / 4 - 1];
    struct smct_entry ent[SMCT_MAX_ENT];
    u8 tail[SMCT_WIN_SIZE - SMCT_ENT_OFF - SMCT_MAX_ENT * SMCT_ENT_SIZE];
};
_Static_assert(SMCT_CH_COUNT <= (SMCT_VALID_OFF - SMCT_CH_OFF) / 4 && SMCT_CH_COUNT <= 32, "channels fit the mask");
_Static_assert(sizeof(struct smct_entry) == SMCT_ENT_SIZE, "entry size");
_Static_assert(__builtin_offsetof(struct smct_page, ts_ms) == 0x10, "ts_ms");
_Static_assert(__builtin_offsetof(struct smct_page, ch) == SMCT_CH_OFF, "channels");
_Static_assert(__builtin_offsetof(struct smct_page, valid_mask) == SMCT_VALID_OFF, "valid mask");
_Static_assert(__builtin_offsetof(struct smct_page, ent) == SMCT_ENT_OFF, "entries");
_Static_assert(sizeof(struct smct_page) == SMCT_WIN_SIZE, "page size");

/* the sampler's table: one row per key; every key is 'flt ' of 4 bytes (checked against the T6050 walk of the M5 Pro) */
struct smct_key {
    const char name[5];
    u8 ch;
    u32 period_ms; /* a new read is due this long after the last submit */
    u32 fresh_ms;  /* a value older than this no longer counts for its channel */
};
extern const struct smct_key smct_keys[];
extern const u32 smct_nkeys;

#define SMCT_IDLE 0xffffffffu

struct smct {
    struct smct_page *page;
    u32 key[SMCT_MAX_ENT];     /* smc_fourcc of table row i */
    u32 period_ms[SMCT_MAX_ENT], fresh_ms[SMCT_MAX_ENT]; /* the row's table values (the appended GPU power row has its own) */
    u64 due_ms[SMCT_MAX_ENT];  /* next submit of row i */
    u64 pub_ms;                /* clock of the last publish */
    u32 n;                     /* rows in use */
    u32 cursor;                /* rotating scan start, so no row starves another */
    u32 cur;                   /* row in flight, SMCT_IDLE none */
    s8 id;                     /* engine ID in flight, -1 none */
    bool started;
    u32 acts_max;              /* most engine actions seen in one smct_poll (a test hook for the bound; <= 2) */
};

/* Zeroes t, stamps the page header (magic, version, nent, offsets) and the per-row entry keys; the channels read invalid. gpu_pwr_key: the four
 * characters of the build's GPU power key, or NULL (the PGPU channel then never becomes valid); the key is appended to the table as a raw row. */
void smct_init(struct smct *t, struct smct_page *pg, const char *gpu_pwr_key);
/* One poll (the guard host's poll, one engine action pair at most): complete the key in flight if its reply is there (or its engine timeout
 * passed), then, when `idle` (the host has no other engine request in flight) and a row is due, submit one READ_KEY. e NULL or dead: the page
 * is published once with SMCT_F_NOENG / SMCT_F_DEAD and invalid channels, no traffic. Never spins. */
void smct_poll(struct smct *t, struct smc_engine *e, u64 now_ms, bool idle);

/* The guest's load: width 4 or 8, naturally aligned, inside the window. true with *val (little-endian) for a served read, false for a refused
 * access (the caller reads it as 0, never faults the guest). Freshness is enforced here: a stale page reads 0 for every channel and the mask. */
bool smct_win_read(const struct smct *t, u64 now_ms, u32 off, u32 width, u64 *val);

/* ---- pure helpers, also used by the consumers' tests ---- */
/* milli-degC -> tenths of Kelvin, rounded; 0 for an implausible value (outside -40..150 C) */
u32 smct_milli_c_to_dk(s32 milli_c);
/* the derived channel value of milli-units: temperatures dK, fans RPM, power mW; false when the value is not plausible for the channel */
bool smct_channel_value(u32 ch, s32 milli, u32 *out);

#endif
