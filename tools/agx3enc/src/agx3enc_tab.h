// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* internal: layout of the generated data (agx3enc_data.c) */
#ifndef AGX3ENC_TAB_H
#define AGX3ENC_TAB_H
#include <stdint.h>
#include "agx3enc_limits.h"

typedef struct { uint8_t j; uint8_t n; uint32_t off; } agx3_map;                        /* feature bit j -> n bit positions at agx3_pos[off..] */
typedef struct { uint64_t key; uint32_t off; uint16_t n; } agx3_tabent;                /* group value / enumerated register name index -> xor mask */
enum { AGX3_FK_IMM = 0, AGX3_FK_REG = 1, AGX3_FK_UEXPR = 2, AGX3_FK_TABLE = 3, AGX3_FK_GROUP = 4 };
typedef struct {
    uint8_t opi, kind, nkinds, hbits;
    uint8_t kinds[6];
    uint16_t nmap; uint32_t m0;
    uint16_t ntab; uint32_t t0;
    uint64_t gmask;     /* GROUP: the value bits it covers */
    uint64_t vmask;     /* IMM: the value bits this sub-field maps */
} agx3_field;
typedef struct {
    uint16_t id, index;
    uint8_t length, fi, L0, nops;
    uint32_t f0; uint16_t nf;
    uint32_t k0; uint16_t nk; uint32_t form;
    uint8_t base[AGX3_MAXLEN], opmask[AGX3_MAXLEN], opval[AGX3_MAXLEN];
} agx3_variant;
typedef struct { uint8_t v[12]; } agx3_key;
typedef struct { uint8_t j, len; } agx3_nbit;                                           /* len 0xFF: refused by the reference emitter */
typedef struct { uint64_t gmask; uint16_t nv; uint32_t v0; } agx3_ngrp;
typedef struct { uint64_t v; uint8_t len; } agx3_nval;
typedef struct { uint8_t kind; uint16_t ulo, uhi; uint8_t len; } agx3_nreg;
typedef struct { uint16_t name; uint8_t len; } agx3_nname;
typedef struct { uint8_t size; uint16_t nlo, nhi; uint8_t len; } agx3_nuni;
typedef struct { uint8_t kind, sext; uint16_t n1; uint32_t e1; uint16_t n2; uint32_t e2; } agx3_need;   /* kind: 0 none 1 imm 2 reg 3 name 4 uni */
typedef struct { uint16_t id; uint8_t fi, nops; uint32_t var0; uint16_t nvar; uint32_t need0; char pattern[16]; } agx3_form;
typedef struct { uint16_t id; const char *name; } agx3_idname;

extern const uint8_t agx3_pos[]; extern const uint32_t agx3_n_pos;
extern const agx3_map agx3_maps[]; extern const uint32_t agx3_maps_n;
extern const agx3_tabent agx3_tabents[]; extern const uint32_t agx3_tabents_n;
extern const agx3_field agx3_fields[]; extern const uint32_t agx3_fields_n;
extern const agx3_variant agx3_variants[]; extern const uint32_t agx3_variants_n;
extern const agx3_key agx3_keys[]; extern const uint32_t agx3_keys_n;
extern const agx3_nbit agx3_nbits[]; extern const uint32_t agx3_nbits_n;
extern const agx3_ngrp agx3_ngrps[]; extern const uint32_t agx3_ngrps_n;
extern const agx3_nval agx3_nvals[]; extern const uint32_t agx3_nvals_n;
extern const agx3_nreg agx3_nregs[]; extern const uint32_t agx3_nregs_n;
extern const agx3_nname agx3_nnames[]; extern const uint32_t agx3_nnames_n;
extern const agx3_nuni agx3_nunis[]; extern const uint32_t agx3_nunis_n;
extern const agx3_need agx3_needs[]; extern const uint32_t agx3_needs_n;
extern const agx3_form agx3_forms[]; extern const uint32_t agx3_forms_n;
extern const char *const agx3_regnames[]; extern const uint32_t agx3_regnames_n;
extern const agx3_idname agx3_idnames[]; extern const uint32_t agx3_idnames_n;
#endif
