/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The text half of the firmware-side hang diagnostics (see agx_gpudiag.h for the whole): a bounded text sink with no printf, the crash log of one firmware, and the tail of one firmware->host ring
 * read through a fetch callback. Pure and freestanding (stdint only): the Windows kernel driver feeds it from memory it maps, the EL2 monitor (`hwprobe gpu`) from guarded reads. Lines: "GPUDIAG ...". */
#ifndef AGX_DIAG_FMT_H
#define AGX_DIAG_FMT_H

#include <stddef.h>
#include <stdint.h>

#define AGX_DIAG_RING_N 8u            /* default: entries per ring in the report */
#define AGX_DIAG_RING_MAX 32u
#define AGX_DIAG_ENTRY 0x48u          /* bytes of one ring entry (AGX_FWRING_ENTRY) */
#define AGX_DIAG_CRASH_DUMP 0x100u    /* bytes of the crash buffer dumped as words when the firmware did not crash (the buffer's header and first sections) */
#define AGX_DIAG_CRASH_DUMP_CRASHED 0x400u
#define AGX_DIAG_RUNS 10u             /* printable runs of the crash buffer in the report */

struct agx_dsink {
    char *p;
    size_t cap, len;
    _Bool trunc;
};
void agx_dsink_init(struct agx_dsink *s, char *buf, size_t cap);
void agx_dsink_str(struct agx_dsink *s, const char *t);
void agx_dsink_ch(struct agx_dsink *s, char c);
void agx_dsink_dec(struct agx_dsink *s, uint64_t v);
void agx_dsink_hex(struct agx_dsink *s, uint64_t v, unsigned digits); /* "0x" and at least `digits` hex digits (0 = as many as needed) */
/* line helpers: "GPUDIAG <who>", " k=0x..", " k=<dec>", "\n" */
void agx_diag_pre(struct agx_dsink *s, const char *who);
void agx_diag_kv(struct agx_dsink *s, const char *k, uint64_t v, unsigned digits);
void agx_diag_kd(struct agx_dsink *s, const char *k, uint64_t v);
void agx_diag_nl(struct agx_dsink *s);

/* the crash log of firmware `who` ("fw0", "fw1"): p/n = the buffer (NULL = could not be read), pa = where it was offered (0 = no offer seen).
 * Lines: "GPUDIAG crash <who>: ..." */
void agx_diag_crash(struct agx_dsink *s, const char *who, uint64_t pa, const uint8_t *p, size_t n);

/* One firmware->host ring as the numbers and a way to read an entry. fetch(ctx, idx, e) copies the AGX_DIAG_ENTRY bytes of slot idx into e and returns 1, or 0 when they cannot be read. slots 0 or fetch NULL = not bound. */
struct agx_diag_ringv {
    uint32_t slots, rd, wr, consumed, proto_err;
    _Bool stopped;
    int (*fetch)(void *ctx, uint32_t idx, uint8_t e[AGX_DIAG_ENTRY]);
    void *ctx;
};
/* the last n entries (the slots the firmware wrote last, newest first): "GPUDIAG <who> ring: slots S read R write W ... unconsumed U", then one line per entry
 * "GPUDIAG <who>[idx]<mark> t=<type> <17 dwords>"; mark '*' = not yet consumed by the host (the consumed ones stay in the ring memory until overwritten). Entries that are all zero are "(empty)". */
void agx_diag_ring_view(struct agx_dsink *s, const char *who, const struct agx_diag_ringv *v, unsigned n);

#endif
