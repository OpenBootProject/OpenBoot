/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * Apple NOR NVRAM store parser, read only and pure C (no hardware, no libc): the v3 "3VVN" banks of
 * newer machines and the v1/v2 CHRP banks of older ones. The layout comes from observation answer K50
 * (docs/boot-macos.md); what K50 does not say is marked ASSUMED in nvram_parse.c.
 */

#ifndef NVRAM_PARSE_H
#define NVRAM_PARSE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { NVRAM_FMT_NONE, NVRAM_FMT_V3, NVRAM_FMT_CHRP };
enum { NVRAM_PART_UNKNOWN, NVRAM_PART_SYSTEM, NVRAM_PART_COMMON };

/* v3 record state byte */
#define NVRAM_REC_PRESENT 0x7F
#define NVRAM_REC_DELETED 0xFD
#define NVRAM_REC_TRANSIT 0xFE

#define NVRAM_PROBE_BYTES 32 /* the bank header bytes nvram_bank_probe reads */

struct nvram_bank {
    uint8_t fmt;     /* NVRAM_FMT_*, NONE for a blank or foreign bank */
    bool valid;      /* the header passes its sanity checks and the bank can be the active one */
    uint8_t state;   /* v3 header state byte, 0 for CHRP */
    uint32_t generation;
    uint32_t size;   /* the header's own size field in bytes */
};

/* Reads the first NVRAM_PROBE_BYTES of a bank. bank_size bounds the header's size field. */
void nvram_bank_probe(const uint8_t *hdr, uint32_t bank_size, struct nvram_bank *out);

/* The index of the valid bank with the highest generation, a tie goes to the lower index; -1 when no
 * bank is valid. */
int nvram_pick_active(const struct nvram_bank *banks, uint32_t count);

struct nvram_rec {
    const uint8_t *name; /* not NUL terminated */
    uint32_t name_len;
    const uint8_t *data;
    uint32_t data_len;
    uint32_t off;       /* of the record in the bank */
    uint8_t state;      /* NVRAM_REC_*, CHRP records are always PRESENT */
    uint8_t part;       /* NVRAM_PART_* */
    bool has_crc;       /* v3 records carry a CRC32 of the value, CHRP ones do not */
    bool crc_ok;
};

struct nvram_iter {
    const uint8_t *buf;
    uint32_t len, off, end, bad_off; /* bad_off: where the last -1 was met */
    uint8_t fmt;
    uint32_t next_sec, sec_end; /* CHRP: where to look for the next section header, end of this one */
    uint8_t sec_part;
    bool skip_crc; /* set after init: v3 records are not CRC checked (has_crc and crc_ok false, as for CHRP): a walk
                    * that only compares headers and names costs a fraction of one that does */
};

/* Both read a whole bank image (buf, len). init: 0, or -1 when the header is neither format.
 * next: 1 with *r filled, 0 at the end of the records, -1 for a record with a bad magic or a
 * truncated one (the iterator is then at its end: what was parsed before it stays valid). */
int nvram_iter_init(struct nvram_iter *it, const uint8_t *buf, uint32_t len);
int nvram_iter_next(struct nvram_iter *it, struct nvram_rec *r);

struct nvram_sum {
    uint32_t total, present, deleted, transit, crc_bad;
    uint32_t st7e, st7c, st_other; /* the state byte histogram: present is 0x7F, st_other is any state but 0x7F/7E/7C */
    int err;          /* 0 or what nvram_iter_next returned (or -1 from init) */
    uint32_t err_off; /* where the walk stopped on an error */
    bool adler_bad;   /* CHRP only */
};

void nvram_summarize(const uint8_t *buf, uint32_t len, struct nvram_sum *s);

/* The last PRESENT record with that name (an update appends a record and deletes the old one). A
 * bad CRC does not hide it: r->crc_ok says. */
bool nvram_lookup(const uint8_t *buf, uint32_t len, const char *name, struct nvram_rec *r);

/* A record's value as one printable string in out (size bytes with the NUL): the text itself when every
 * byte is printable ASCII (trailing NULs dropped), else "hex:" and the first 16 bytes. What does not fit
 * ends in "..." so a cut is never silent: a boot-volume is 110 characters, size 128 shows it whole. */
void nvram_value_text(const struct nvram_rec *r, char *out, size_t size);

uint32_t nvram_crc32(const uint8_t *p, size_t n);
uint32_t nvram_adler32(const uint8_t *p, size_t n);

#endif
