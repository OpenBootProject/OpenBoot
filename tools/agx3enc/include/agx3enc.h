// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agx3enc: encoder and decoder of the AGX3 (Apple M5 Pro GPU) shader instruction set.
 *
 * C11, libc only (string.h), no dynamic allocation, no bitfields, no GNU extensions, no 128-bit integers: builds with clang, gcc and MSVC.
 * The layout data (src/agx3enc_data.c) is generated from the bit-layout table of the probing delivery; see README.md for what that means for confidence.
 */
#ifndef AGX3ENC_H
#define AGX3ENC_H

#include <stddef.h>
#include <stdint.h>
#include "agx3enc_limits.h"   /* AGX3_MAXLEN (bytes of the longest instruction), AGX3_MAXOPS (most operands of a form) */

#ifdef __cplusplus
extern "C" {
#endif

/* ---- operands -------------------------------------------------------------------------------------------------------------------------------- */
enum { AGX3_OP_NONE = 0, AGX3_OP_IMM = 1, AGX3_OP_REG = 2, AGX3_OP_UNI = 3 };
/* register kinds: full 32-bit register Rn, half register RnL / RnH, tuples Rn_Rn+1 (2), ... (N), enumerated hardware register (SR_*, FLAG*: num = name index) */
enum { AGX3_RK_FULL = 0, AGX3_RK_HALF = 1, AGX3_RK_TUP2 = 2, AGX3_RK_TUP3 = 3, AGX3_RK_TUP4 = 4, AGX3_RK_NAME = 255 };

typedef struct { uint8_t rk; uint8_t hi; uint16_t num; } agx3_reg;    /* hi: RnH (rk == HALF only); num: register number or name index */
typedef struct { uint16_t n; uint8_t size; } agx3_uni;                 /* uniform U<n>/<size>, size 2, 4 or 8 */
typedef struct {
    uint8_t kind;      /* AGX3_OP_* */
    agx3_reg reg;
    agx3_uni uni;
    uint64_t imm;      /* two's complement, 64 bit */
} agx3_operand;

agx3_operand agx3_op_imm(uint64_t v);
agx3_operand agx3_op_reg(agx3_reg r);
agx3_operand agx3_op_uni(agx3_uni u);
agx3_reg agx3_r(unsigned n);                 /* Rn */
agx3_reg agx3_rl(unsigned n);                /* RnL */
agx3_reg agx3_rh(unsigned n);                /* RnH */
agx3_reg agx3_rt(unsigned n, unsigned cnt);  /* Rn_Rn+1_.. (cnt registers) */
agx3_reg agx3_rname(const char *name);       /* SR_*, FLAG*; rk == AGX3_RK_NAME with num = AGX3_NONAME when unknown */
#define AGX3_NONAME 0xFFFF

/* ---- one instruction in the generic form ------------------------------------------------------------------------------------------------------ */
typedef struct {
    uint16_t id;                   /* opcode id (the numbers of the listings: op11079) */
    uint8_t nops;
    agx3_operand op[AGX3_MAXOPS];
    uint8_t length;                /* out of encode / decode: bytes. in (encode): force the length when non-zero (non-canonical long forms) */
    uint16_t variant;              /* out of decode: layout variant (table index); in (agx3_encode_variant): the variant to use */
} agx3_insn;

enum {
    AGX3_OK = 0,
    AGX3_E_NOID = -1,        /* id not in the table */
    AGX3_E_NOPS = -2,        /* wrong number of operands */
    AGX3_E_KIND = -3,        /* operand kind does not fit the form (R / I / U pattern) */
    AGX3_E_DOMAIN = -4,      /* operand outside what the table knows (register / uniform / immediate bit refused by the reference emitter) */
    AGX3_E_NOVARIANT = -5,   /* no layout variant takes the operands */
    AGX3_E_REGLIMIT = -6,    /* register beyond R125 or a tuple that is not consecutive */
    AGX3_E_DROP = -7,        /* strict: immediate bits that the selected variant does not encode */
    AGX3_E_BADVARIANT = -8,
    AGX3_E_NOMATCH = -9,     /* decode: no variant matches the bytes */
    AGX3_E_SHORT = -10
};
#define AGX3_F_STRICT 1      /* refuse immediate bits the selected variant drops silently */
#define AGX3_F_RAW 2         /* do not apply the register limit */

/* Canonical encoding: the length and the layout variant are chosen from the operands (the rule of the reference emitter, see README).
 * out must hold AGX3_MAXLEN bytes. Returns the length (> 0) or a negative AGX3_E_*. in->variant is set on success when `in` is not const (see agx3_encode_ex). */
int agx3_encode(const agx3_insn *in, uint8_t *out, int flags);
int agx3_encode_ex(agx3_insn *in, uint8_t *out, int flags);          /* also stores length and variant into *in */
/* Raw layout encoding with the variant given in in->variant: no selection, no need check. This is what decode() is the inverse of. */
int agx3_encode_variant(const agx3_insn *in, uint8_t *out);

/* Decode one instruction at buf. length: the instruction length when known, 0 to search (shortest length with a matching variant).
 * Fills *out (operands, id, length, variant) and returns the length, or a negative AGX3_E_*. */
int agx3_decode(const uint8_t *buf, size_t avail, int length, agx3_insn *out);
/* Like agx3_decode but only the variants of this id. */
int agx3_decode_id(const uint8_t *buf, size_t avail, int length, int id, agx3_insn *out);

/* ---- text ----------------------------------------------------------------------------------------------------------------------------------- */
/* "op11079 R0, #0x0, #3, R1, #0x10" -> insn (forced length via "op12715.8"); returns 0 or a negative code. Operands: R5 R5L R5H R4_R5 U4/8 SR_X FLAG0 #imm. */
int agx3_parse(const char *line, agx3_insn *out);
int agx3_format(const agx3_insn *in, char *buf, size_t n);
const char *agx3_id_name(unsigned id);       /* mnemonic of the id or "" */
int agx3_have_id(unsigned id);
size_t agx3_id_list(uint16_t *ids, size_t max);
const char *agx3_strerror(int code);

/* Number of table entries (diagnostics). */
size_t agx3_variant_count(void);

#ifdef __cplusplus
}
#endif
#endif
