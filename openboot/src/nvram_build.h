/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * Phase 2 of "Boot macOS" (docs/boot-macos.md): the new NVRAM bank, built on the host side of the line. Pure
 * C, no hardware, no libc, host tested (tests/dbg_host/test_nvbuild.c). It decides what the bank
 * will hold; nor_write.c puts it on the flash, and only inside a bank that is not the active one.
 *
 * nvram_build_set follows observation answer K52: a COMPACT copy of the active v3 bank. The 24 byte header is the
 * active one's with generation + 1; then every present (0x7F) record byte for byte in file order, so
 * boot-volume, auto-boot and the rest cannot change; then the new record, built from the K52 template; the rest
 * of the bank is 0xFF. The superseded records (0x7C, 0xFD, ... and a 0x7E that has a 0x7F twin) are not carried
 * forward; a 0x7E with no 0x7F of its name and GUID may hold the live value of a cut update, so it is refused. A record of a state the builder does
 * not know is carried through byte for byte, except that one with the name of a written variable is refused too (it would sit beside the new record). system_size and
 * common_size are caps on the PRESENT bytes of each class (a GUID that is not the System one is Common), there
 * is no bank checksum and the record CRC covers the value only, so the builder checks the caps and re-parses its
 * own image (nvram_build_verify) before it returns. An alt-boot-volume that is already there is dropped, the
 * new one replaces it. Anything it cannot prove it refuses and returns the numbers.
 *
 * nvram_build_vars() is the same method for up to NVB_VARS_MAX variables of any GUID (the settings writer):
 * each is replaced, added or deleted, and one that needs no change stays where it is. nvram_build_set() is the
 * one-variable call with the System GUID, as altboot made it.
 */

#ifndef NVRAM_BUILD_H
#define NVRAM_BUILD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "nvram_parse.h"

enum {
    NVB_OK = 0,
    NVB_NOOP = 1,           /* every variable already holds its value (or is absent, for a delete): nothing to write */
    NVB_E_HDR = -1,         /* not a v3 bank, or the walk of the records ends in an error */
    NVB_E_CAP = -2,         /* the present bytes of a class would exceed system_size or common_size: struct nvram_layout */
    NVB_E_TAIL = -3,        /* the bytes after the last record are not erased: another region the walk cannot see */
    NVB_E_NOTEMPLATE = -4,  /* no PRESENT boot-volume in the system class to take the System GUID from */
    NVB_E_EXISTS = -5,      /* a present record of the name of a variable, with another GUID than the variable's */
    NVB_E_FULL = -6,        /* the compact bank does not fit the size field of the header */
    NVB_E_ARG = -7,
    NVB_E_GEN = -8,         /* the generation cannot grow */
    NVB_E_CRC = -9,         /* a PRESENT record of the active bank has a bad CRC: not copied forward */
    NVB_E_VERSION = -10,    /* the bank header version is not 1 */
    NVB_E_GUID = -11,       /* the GUID of boot-volume is not the K52 System GUID */
    NVB_E_VERIFY = -12,     /* the built image did not re-parse as the compact copy */
    NVB_E_STATE = -13       /* a 0x7E record (added, in deleted transition) with no 0x7F record of its name and GUID, or a record of a state the builder does not know with the name of a written variable */
};

#define NVB_VALUE_MAX 127 /* characters; boot-volume is 110 */
#define NVB_VARS_MAX  4   /* variables in one call */

/* K52: the System GUID as the 16 bytes of a record. Every other GUID is Common. */
extern const uint8_t NVB_SYS_GUID[16];

/* One variable of a commit: the 16 GUID bytes as a record holds them, the name, the value (NULL deletes it). */
struct nvb_var {
    const uint8_t *guid;
    const char *name;
    const char *value;
};

/* The numbers behind NVB_E_CAP, for the report. size, system_size and common_size are the header fields
 * (@4, @16, @20); used_end is where the last record of the active bank ends; sys_bytes and com_bytes are the
 * bytes of the PRESENT records of each class in the new bank, the new record included (K52: 36 + name + data
 * each). The builder accepts a bank when sys_bytes <= system_size and com_bytes <= common_size. */
struct nvram_layout {
    uint32_t size, used_end, system_size, sys_bytes, common_size, com_bytes;
};

struct nvram_build {
    uint32_t old_gen, new_gen;
    uint32_t rec_off, rec_len; /* where the new record sits in out, and its length */
    uint32_t new_end;          /* where the records of out end */
    uint32_t kept;             /* present records copied */
    uint32_t dropped;          /* superseded (not 0x7F) records left behind */
    uint32_t unknown;          /* records of a state the builder does not know, carried forward unchanged (they are in kept as well) */
    uint32_t replaced;         /* present records of the variables dropped for the new ones (alt-boot-volume for altboot) */
    struct nvram_layout lay;
};

/* act: the active bank, len bytes. out: len bytes or more, not overlapping act. NVB_OK with out[0..len)
 * filled, NVB_NOOP, or a NVB_E_ code with out unspecified. */
int nvram_build_set(const uint8_t *act, uint32_t len, const char *name, const char *value, uint8_t *out,
                    uint32_t out_len, struct nvram_build *bi);

/* The K52 compact copy of act with every var applied, new records in the order given after the kept ones. out and act as for
 * nvram_build_set; bi->rec_off and rec_len cover all the new records (rec_len 0 for deletes only), replaced counts the present
 * records removed. NVB_NOOP when nothing would change (out untouched), NVB_E_ARG for n 0 or above NVB_VARS_MAX, a name twice,
 * a NULL guid or name, a name or value that is not printable (or longer than 63 / 127), a NULL value is a delete. */
int nvram_build_vars(const uint8_t *act, uint32_t len, const struct nvb_var *vars, uint32_t n, uint8_t *out, uint32_t out_len,
                     struct nvram_build *bi);

/* True when img is exactly what nvram_build_vars() makes of act for vars (the same checks as nvram_build_verify, for each var). */
bool nvram_build_verify_vars(const uint8_t *act, uint32_t len, const uint8_t *img, const struct nvb_var *vars, uint32_t n);

/* True when img (len bytes) is exactly what the K52 method makes of act for name = value: a v3 bank with the
 * generation of act + 1 and the rest of the header as it was, the present records of act in order and byte for
 * byte (without the old record of that name), then the new record, every CRC good, the rest erased, and
 * name / boot-volume read back as they should. nvram_build_set() calls it on its own output. */
bool nvram_build_verify(const uint8_t *act, uint32_t len, const uint8_t *img, const char *name, const char *value);

/* The bank a new generation goes to: the next one after the active bank in ring order, and only when the
 * ring looks the way it does on the M5 (the active bank is v3 and holds the highest generation, the next bank
 * holds the oldest generation or is blank or invalid). -1 otherwise. */
int nvram_pick_target(const struct nvram_bank *banks, uint32_t count, int active);

/* A 32 bit number (never 0) that names one plan: the banks, the generations and every byte of the image. A
 * commit is accepted only with the token of the plan it recomputes, so what the maintainer confirmed is what is
 * written. */
uint32_t nvram_plan_token(uint32_t active, uint32_t old_gen, uint32_t target, uint32_t new_gen, const uint8_t *img,
                          uint32_t len);

#endif
