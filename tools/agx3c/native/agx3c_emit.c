// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <stdlib.h>
/* Typed emission: back-end instructions (opcode id + operands) -> the encoder's operands (agx3enc port, tools/agx3enc/src/port/agx3_ref.h) -> bytes.
 * The map from operand tokens to MC operands is the generated table agx3c_mctab.c (probed from the black box once) plus the closed form of the uniform expression objects;
 * `agx3c_encode_instr` is what `BB.tool_asm(text)` was. */
#include "agx3c_native.h"
#include <stdio.h>

void agx3c_prog_free(struct agx3c_prog *p) { free(p->ins); memset(p, 0, sizeof *p); }

bool agx3c_prog_insert(struct agx3c_prog *p, unsigned at, const struct agx3_instr *i)
{
   if (p->n == p->cap) {
      unsigned nc = p->cap ? p->cap * 2 : 64;
      struct agx3_instr *q = realloc(p->ins, nc * sizeof *q);
      if (!q) return false;
      p->ins = q, p->cap = nc;
   }
   memmove(p->ins + at + 1, p->ins + at, (p->n - at) * sizeof *p->ins);
   p->ins[at] = *i;
   p->n++;
   return true;
}
bool agx3c_prog_push(struct agx3c_prog *p, const struct agx3_instr *i) { return agx3c_prog_insert(p, p->n, i); }

bool agx3c_prog_from_func(struct agx3c_prog *p, const struct agx3_func *fn)
{
   for (unsigned b = 0; b < fn->nblocks; b++)
      for (unsigned k = 0; k < fn->blocks[b].n; k++) {
         struct agx3_instr x = fn->blocks[b].ins[k];
         if (x.id != AGX3_ID_LABEL && agx3_is_pseudo(x.id))
            continue;
         for (unsigned q = 0; q < x.nops; q++) {
            struct agx3_op *o = &x.ops[q];
            if (o->kind == OPK_DST || o->kind == OPK_SRC) {
               o->v = (fn->reg ? fn->reg[o->v] : o->v) + o->off;
               o->off = 0;
            }
         }
         if (!agx3c_prog_push(p, &x))
            return false;
      }
   return true;
}

/* the uniform expression operand (kind 5): outer {4, 0, variant 0, &inner, size w}, inner {1, 0, 2n, 0, 4}; closed form checked against the black box by gen_mctab.py */
static void uexpr(uint8_t buf[0x50], unsigned n, uint64_t w)
{
   uint64_t v;
   memset(buf, 0, 0x50);
   uint8_t *outer = buf, *inner = buf + 0x28;
   v = 4; memcpy(outer, &v, 8);
   uint64_t ip = (uint64_t)(uintptr_t)inner; memcpy(outer + 0x18, &ip, 8);
   memcpy(outer + 0x20, &w, 8);
   v = 1; memcpy(inner, &v, 8);
   v = 2u * n; memcpy(inner + 0x10, &v, 8);
   v = 4; memcpy(inner + 0x20, &v, 8);
}

unsigned agx3c_mc_operands(const struct agx3_instr *i, int64_t disp, agx3_ref_op *ops, uint8_t (*uobj)[0x50], bool *ok)
{
   unsigned nu = 0;
   *ok = true;
   for (unsigned k = 0; k < i->nops; k++) {
      const struct agx3_op *o = &i->ops[k];
      switch (o->kind) {
      case OPK_IMM: ops[k].kind = 2; ops[k].value = o->imm; break;
      case OPK_LABEL: ops[k].kind = 2; ops[k].value = (uint64_t)disp; break;
      case OPK_DST:
      case OPK_SRC: {
         unsigned r = o->v;
         ops[k].kind = 1;
         if (o->ntup == 2 && r < 127) ops[k].value = agx3c_mc_pair[r];
         else if (o->ntup == 4 && r < 125) ops[k].value = agx3c_mc_quad[r];
         else if (o->ntup == 3 && r < 126) ops[k].value = (uint16_t)(AGX3C_MC_TRIPLE0 + r);   /* R<n>_R<n+1>_R<n+2>: probed against the black-box bytes of ldcfr (4 rows) 2026-11-24, see VARYINGS.md */
         else if (o->ntup > 1 || r >= 128) { *ok = false; return 0; }
         else ops[k].value = o->half == 1 ? agx3c_mc_rl[r] : o->half == 2 ? agx3c_mc_rh[r] : agx3c_mc_r[r];
         break;
      }
      case OPK_UNI:
         if (nu >= 4) { *ok = false; return 0; }
         uexpr(uobj[nu], o->v, o->imm);
         ops[k].kind = 5; ops[k].value = (uint64_t)(uintptr_t)uobj[nu++];
         break;
      case OPK_SR:
         if (o->v >= 18) { *ok = false; return 0; }
         ops[k].kind = 1; ops[k].value = o->v == SR_CVGINFO ? 9 : o->v == SR_INSTVAL ? 19 : agx3c_mc_sr[o->v];     /* SR_CVGINFO: MC register 9, decoded from the captured rld (g_r_cent_mix) */
         break;
      case OPK_FLAG:
         if (o->v == AGX3_FLAGTRUE) ops[k].value = agx3c_mc_flagtrue;
         else if (o->v < 8) ops[k].value = agx3c_mc_flag[o->v];
         else { *ok = false; return 0; }
         ops[k].kind = 1;
         break;
      default: *ok = false; return 0;
      }
   }
   return i->nops;
}

/* why the last agx3c_encode_instr refused (NULL: no specific reason), for the assembler's error text */
static AGX3_TLS const char *g_refuse_why;

/* GG2SPEC B.1: the texture instruction family beyond the forms of Apple's black-box encoder (gen_texenc.py): template + bit maps, tables in agx3c_texenc.c.
 * `old` forms (everything the compiler emitted before this round) keep going through the black box, so every program that compiled before is byte-identical; the other
 * forms are encoded here or refused (never half-encoded by the old patches: some of them return wrong bytes for the new operand values). */
#include "agx3c_texenc.h"
AGX3_TLS uint64_t agx3c_enc_gg;
static int g_try_old_15693;
static bool tex_family(unsigned id)
{
   return id == 15677 || id == 15613 || id == 15581 || id == 15693 || id == 15597 || id == 16445 || id == 16349 || id == 16461 || id == 14741 || id == 14745 || id == 14746 || id == 14723 || id == 493 || id == 1574;
}
/* the non-texture members of the family: pack ops and the cube face selection ALU forms (GG2B3: op493 / op1574 / op3344 / op12320 have no black-box form of these operands); flags word at operand 2 (pack, 1574, 3344) or 1 (493, 12320) */
static bool tex_nontex(unsigned id) { return id == 14723 || id == 14741 || id == 14745 || id == 14746 || id == 493 || id == 1574; }
static unsigned tex_fpos(unsigned id) { return id == 14741 || id == 14745 || id == 14746 || id == 1574 ? 2 : 1; }
static bool tex_old_form(const struct agx3_instr *i)
{
   const struct agx3_op *o = i->ops;
   if (i->id == 14741) return i->nops == 8 && o[3].kind == OPK_IMM && (o[3].imm == 0x102 || o[3].imm == 0x4);
   if (i->id == 14745) return i->nops == 9 && o[3].kind == OPK_IMM && o[3].imm == 0x20404;
   if (i->nops < 5 || o[2].kind != OPK_IMM) return false;
   uint64_t f = o[2].imm;
   /* HIRESFIX (LDIDXENC, HIRES-DECODE.md): the black box only writes a correct 8-byte form for state index 0..7; for index >= 8 it writes a 14-byte form with destination R0.
    * The single-result Load of index >= 8 goes through the template encoder (capg_rows_ldidx.tsv: Apple's own 8 / 10-byte rows, M1 oracle G17X). */
   if (i->id == 16349) return (f == 0x800000002904ull || f == 0x800000004904ull) && !(i->nops > 7 && o[7].kind == OPK_IMM && o[7].imm >= 8);
   if (i->id == 16445) return f == 0x80000001e904ull || f == 0x80008001e904ull || f == 0x80000001e800ull;   /* e800: the 1-D Load, the black box encodes its rows (capg_rows_tex.tsv) */
   if (i->id == 15693) return g_try_old_15693;   /* the black box patch first (bias half of texture 0), the template for what it refuses */
   if (i->id == 15677 && i->nops == 13 && o[3].kind == OPK_IMM && o[4].kind == OPK_IMM) {
      if (o[4].imm == 0) return f == 0x21e804 || f == 0x21e904 || f == 0x21e884 || f == 0x21ea04 || f == 0x21ea84 || f == 0x8021e904 || f == 0x8021e804 || f == 0x8021ea04 || f == 0x21e80c || f == 0x21e810 || (f & ~0x180000ull) == 0x1e824;
      if (o[4].imm == 1 && !o[3].imm && f == 0x21e805) return true;
      return false;
   }
   return false;
}
static uint64_t tex_xtok(uint64_t v) { return (v & ~(15ull << 20)) | ((((v >> 20) & 15) - 1) & 7) << 20; }
static int tex_encode_new(const struct agx3_instr *i, uint8_t out[32])
{
   uint64_t fv[14];
   uint8_t shp[14][3];
   if (i->nops > 14) return 0;
   for (unsigned k = 0; k < i->nops; k++) {
      const struct agx3_op *o = &i->ops[k];
      if (o->kind == OPK_IMM) { fv[k] = o->imm; shp[k][0] = 0; shp[k][1] = shp[k][2] = 0; }
      else if (o->kind == OPK_UNI) { fv[k] = o->v; shp[k][0] = 1; shp[k][1] = o->half == 2; shp[k][2] = (uint8_t)o->imm; }
      else if (o->kind == OPK_SRC || o->kind == OPK_DST) { fv[k] = o->v; shp[k][0] = 2; shp[k][1] = (uint8_t)((o->ntup ? o->ntup : 1) * 4 + o->half); shp[k][2] = 0; }
      else return 0;
   }
   if (i->id == 493 && shp[0][0] == 2 && shp[0][1] == 8) shp[0][1] = 11;     /* GG2B3: op493's destination is a register pair printed R<n>L_R<n>H_R<n+1>L (the pair tuple of the IR) */
   unsigned fp = tex_fpos(i->id), last = i->nops - 1;
   for (unsigned t = 0; t < agx3c_ntextmpl; t++) {
      const struct agx3c_textmpl *m = &agx3c_textmpl[t];
      if (m->op != i->id || m->nops != i->nops || (m->keypos < 255 && fv[m->keypos] != m->keyimm)) continue;
      bool ok = true;
      for (unsigned k = 0; k < m->nops && ok; k++)
         if (k != m->keypos && m->shape[k].kind != 0 ? (m->shape[k].kind != shp[k][0] || m->shape[k].a != shp[k][1] || m->shape[k].b != shp[k][2]) : shp[k][0] != 0) ok = false;
      if (!ok) continue;
      memcpy(out, m->bytes, m->len);
      /* the produce-token numbers of the flags word and (texture ops) of the last operand are coded (token - 1) & 7 */
      uint64_t want[14];
      for (unsigned k = 0; k < i->nops; k++) want[k] = (k == fp || (!tex_nontex(i->id) && k == last)) && shp[k][0] == 0 ? tex_xtok(fv[k]) : fv[k];
      /* flags: reachable values only (breadth-first table of the generator) */
      bool hit = false;
      if (!tex_nontex(i->id)) {
         /* texture ops: the flags stream bits take the value of the class table of this instruction length (gen_texenc.py: the decoder reads the flags from these bits only) */
         static const uint8_t fb[21] = {18, 21, 35, 36, 47, 52, 61, 62, 63, 77, 78, 79, 85, 86, 88, 89, 94, 95, 108, 109, 110};
         unsigned L = m->len < 14 ? m->len : 14, nb = L == 8 ? 9 : L == 10 ? 12 : 21;
         for (unsigned c = 0; c < 3 && !hit; c++) {
            if (agx3c_texcls[c].len != L) continue;
            unsigned lo = 0, hi = agx3c_texcls[c].n;
            while (lo < hi) {            /* sorted by flags word */
               unsigned mid = (lo + hi) / 2;
               if (agx3c_texcls[c].e[mid].flags < want[fp]) lo = mid + 1; else hi = mid;
            }
            if (lo < agx3c_texcls[c].n && agx3c_texcls[c].e[lo].flags == want[fp]) {
               hit = true;
               for (unsigned j = 0; j < nb; j++)
                  out[fb[j] >> 3] = (uint8_t)((out[fb[j] >> 3] & ~(1u << (fb[j] & 7))) | (((agx3c_texcls[c].e[lo].region >> j) & 1u) << (fb[j] & 7)));
            }
         }
      } else
      for (unsigned q = 0; q < m->nflag && !hit; q++)
         if (m->flag[q].flags == want[fp]) {
            hit = true;
            for (unsigned b = 0; b < 6; b++)
               if (m->flag[q].sb[b] != 255) out[m->flag[q].sb[b] >> 3] ^= (uint8_t)(1u << (m->flag[q].sb[b] & 7));
         }
      if (!hit) { if (getenv("AGX3C_TEXENC_DEBUG")) fprintf(stderr, "  no flags entry for %#llx (template flags %#llx)\n", (unsigned long long)want[fp], (unsigned long long)m->val[fp]); return 0; }
      for (unsigned k = 0; k < m->nops && ok; k++) {
         if (k == fp || k == m->keypos) continue;
         uint64_t dif = want[k] ^ m->val[k];
         for (unsigned b = 0; b < 64 && dif; b++) {
            if (!(dif >> b & 1)) continue;
            dif &= ~(1ull << b);
            bool found = false;
            for (unsigned q = 0; q < m->nmap && !found; q++)
               if (m->map[q].pos == k && m->map[q].bit == b) {
                  found = true;
                  for (unsigned y = 0; y < m->len; y++) out[y] ^= m->map[q].xr[y];
               }
            if (!found) { ok = false; if (getenv("AGX3C_TEXENC_DEBUG")) fprintf(stderr, "  no map entry for operand %u bit %u (value %#llx, template %#llx)\n", k, b, (unsigned long long)want[k], (unsigned long long)m->val[k]); }
         }
      }
      return ok ? (int)m->len : 0;
   }
   if (getenv("AGX3C_TEXENC_DEBUG")) fprintf(stderr, "  no template for op%u key %#llx\n", i->id, (unsigned long long)fv[i->id == 14741 || i->id == 14745 || i->id == 14746 || i->id == 493 ? 3 : i->id == 1574 ? 1 : 2]);
   return 0;
}

static int g_in_13001;
static int g_in_585;
static int g_in_16257;
static int g_in_10918;
static int g_in_10966;

int agx3c_encode_instr(const struct agx3_instr *i, int64_t disp, uint8_t out[32])
{
   /* GG4SPEC C.1: `op14981 R<r>L, #t << 20, SR_BACKFACE, #0` (oracle ff_fs `op14981 R6L, #0x100000, SR_BACKFACE, #0x0 ; 64c51006`, r < 16, token 1..3): the generic encoder leaves the special register field
    * of this id zero, so the four bytes of Apple's form are written here: byte 0 = r << 4 | 4, byte 1 = 0xc5, byte 2 = 0x10, byte 3 = 6 | (token - 1) << 5; checked by capg_rows_gg4c.tsv through the assembler's own rows */
   if (i->id == 14981 && i->nops == 4 && i->ops[0].half == 1 && i->ops[0].v < 16 && i->ops[1].kind == OPK_IMM && i->ops[2].kind == OPK_SR && i->ops[2].v == SR_BACKFACE && i->ops[3].kind == OPK_IMM && !i->ops[3].imm &&
       i->ops[1].imm >= 0x100000 && i->ops[1].imm <= 0x300000 && !(i->ops[1].imm & 0xfffff)) {
      out[0] = (uint8_t)(i->ops[0].v << 4 | 4); out[1] = 0xc5; out[2] = 0x10; out[3] = (uint8_t)(6 | ((i->ops[1].imm >> 20) - 1) << 5);
      return 4;
   }
   /* MSCOLOR3 (oracle bl_add_s4 / bl_alpha_s4 / m2_bl2_s4 / disc_bl_s4, 16 rows of capg_rows_mscolor3.tsv): op13001 with a sample selector R<n>L / H (operand 4).  The black box leaves the register out;
    * Apple's field is the half-register index h = 2 n + (H): bits 0..1 -> byte 1, bit 2 -> byte 8 (0x04), bit 3 -> byte 12 (0x04), bit 4 -> byte 9 (0x10); h >= 32 is refused */
   if (i->id == 13001 && i->nops == 9 && i->ops[4].kind == OPK_SRC && i->ops[4].half && !g_in_13001) {
      struct agx3_instr t = *i;
      const unsigned h = 2 * i->ops[4].v + (i->ops[4].half == 2);
      int l;

      if (h >= 32)
         return 0;
      g_in_13001 = 1;
      l = agx3c_encode_instr(&t, disp, out);
      g_in_13001 = 0;
      if (l < 13)
         return 0;
      out[1] |= h & 3; out[8] |= (h >> 2 & 1) << 2; out[12] |= (h >> 3 & 1) << 2; out[9] |= (h >> 4 & 1) << 4;
      return l;
   }
   /* MSCOLOR4 (oracle bl_alpha_s4 / x_m4_s4 / dep_out_s4 / dep_f4_s4, 5 rows of capg_rows_mscolor4.tsv): op14753 `R<n>_R<n+1>, #flags, R<m>L, #mod, #0, #0, #0` = the coverage split of Apple's 4x blend
    * (and of the SV_Depth loop).  The black box refuses it; the 14 bytes are written here.  Base (R0 pair, source R0L, no flags) 27 04 05 00 21 80 ae 02 00 02 41 00 00 02 (the row of flags 0x1100000).
    * Dest register r: byte 0 bit 4 = r0, byte 7 bit 3 = r1, bit 4 = r2, byte 0 bit 7 = r3, byte 7 bit 5 = r4 (the field of the other ops, checked at r = 0 / 5 / 9 / 17).  Flags: bit 24 -> byte 1 0x04
    * (already in the base), bit 26 -> byte 1 0x10, bit 23 -> byte 5 0x07; only the three flag words seen are written (0x1800000 four-sample blend, 0x1100000 and 0x4800000 depth loop); the source R<m>L:
    * h = 2m, bit 3 -> byte 12 0x04 (R0L / R4L seen); modifier #0 / #0x10 -> byte 10 bit 4.  Anything else is refused (too few rows to generalize). */
   if (i->id == 14753 && i->nops == 7 && (i->ops[0].kind == OPK_SRC || i->ops[0].kind == OPK_DST) && i->ops[0].ntup == 2 && i->ops[0].v < 32 && i->ops[1].kind == OPK_IMM &&
       (i->ops[1].imm == 0x1800000 || i->ops[1].imm == 0x1100000 || i->ops[1].imm == 0x4800000) && i->ops[2].kind == OPK_SRC && i->ops[2].half == 1 && !i->ops[2].ntup && (i->ops[2].v == 0 || i->ops[2].v == 4) &&
       i->ops[3].kind == OPK_IMM && (i->ops[3].imm == 0 || i->ops[3].imm == 0x10) && i->ops[4].kind == OPK_IMM && !i->ops[4].imm && i->ops[5].kind == OPK_IMM && !i->ops[5].imm && i->ops[6].kind == OPK_IMM && !i->ops[6].imm) {
      static const uint8_t base[14] = {0x27, 0x04, 0x05, 0x00, 0x21, 0x80, 0xae, 0x02, 0x00, 0x02, 0x41, 0x00, 0x00, 0x02};
      const unsigned r = i->ops[0].v;
      const uint64_t f = i->ops[1].imm;

      memcpy(out, base, sizeof base);
      out[0] |= (r & 1) << 4 | (r >> 3 & 1) << 7;
      out[7] |= (r >> 1 & 1) << 3 | (r >> 2 & 1) << 4 | (r >> 4 & 1) << 5;
      out[1] = (uint8_t)((f >> 24 & 1) << 2 | (f >> 26 & 1) << 4);
      if (f >> 23 & 1)
         out[5] |= 0x07;
      if (i->ops[2].v == 4)
         out[12] |= 0x04;
      if (i->ops[3].imm)
         out[10] |= 0x10;
      return 14;
   }
   /* MSCOLOR4 (oracle bl_alpha_s4, `op585 R0H, #0x0, #0x2, U2/2, #0x0` = 2700000b2220a60281001800): the black box leaves byte 3 bit 3 (0x08) clear for the half-uniform source U2/2 (the factor the 4x blend
    * reads as a half).  Only U2/2 is known: any other half-uniform source of op585 is refused. */
   if (i->id == 585 && i->nops == 5 && i->ops[3].kind == OPK_UNI && i->ops[3].imm == 2 && !g_in_585) {
      int l;

      if (i->ops[3].v != 2)
         return 0;
      g_in_585 = 1;
      l = agx3c_encode_instr(i, disp, out);
      g_in_585 = 0;
      if (l < 4)
         return 0;
      out[3] |= 0x08;
      return l;
   }
   /* MSCOLOR5 (oracle dep_only_s4 / dep_out_s4 p1@008a, the SV_Depth loop's staging of the 4x pixel): `op10786 U1/4, #0x0, #0x200000, #0x2, R2, #0x10, R3, #0x10, R3, #0x10, R2, #0x10`
    * = 320047222301a0029601a1202200 (14 bytes).  The black box has the 10-byte form of the other op10786 uses and leaves out the second source pair and the 0x22 / 0x96 fields; the one row is
    * written literally (any other operand set stays with the black box: no second 14-byte row to generalize from; the U-destination rows of psuav / pstex have a lossy decoder text). */
   if (i->id == 10786 && i->nops == 12 && i->ops[0].kind == OPK_UNI && i->ops[0].v == 1 && i->ops[0].imm == 4 && i->ops[1].kind == OPK_IMM && !i->ops[1].imm && i->ops[2].kind == OPK_IMM &&
       i->ops[2].imm == 0x200000 && i->ops[3].kind == OPK_IMM && i->ops[3].imm == 2 && i->ops[4].kind == OPK_SRC && i->ops[4].v == 2 && i->ops[6].kind == OPK_SRC && i->ops[6].v == 3 &&
       i->ops[8].kind == OPK_SRC && i->ops[8].v == 3 && i->ops[10].kind == OPK_SRC && i->ops[10].v == 2 && !i->ops[4].half && !i->ops[6].half && !i->ops[8].half && !i->ops[10].half &&
       i->ops[5].kind == OPK_IMM && i->ops[5].imm == 0x10 && i->ops[7].kind == OPK_IMM && i->ops[7].imm == 0x10 && i->ops[9].kind == OPK_IMM && i->ops[9].imm == 0x10 &&
       i->ops[11].kind == OPK_IMM && i->ops[11].imm == 0x10) {
      static const uint8_t row[14] = {0x32, 0x00, 0x47, 0x22, 0x23, 0x01, 0xa0, 0x02, 0x96, 0x01, 0xa1, 0x20, 0x22, 0x00};

      memcpy(out, row, sizeof row);
      return 14;
   }
   /* S6-W2 (AGX3_GG_PSATOM; 19 oracle rows of capg_rows_psatom.tsv, M1 oracle G17X, Metal atomic_fetch_* on a texture2d in a fragment function): op16257 `R<d>_R<d+1>, flags, #0x180000001e904, #0, #0, U<t>/8, #0,
    * U<n>/4, #0, U<s>/8, #0, #1, U<w>/8, wait` = the texel address of the image state whose handle word is U<n>.  The black box leaves the handle word out: n bit 0 -> byte 5 bit 4, n bits 1..2 -> byte 5
    * bits 5..6, n bit 3 -> byte 8 bit 3 (the 10-byte form of the black box has byte 8 = 0).  n < 16; the flag word with bit 40 (a 14-byte form with byte 10 = 0x20) is not written. */
   if (i->id == 16257 && i->nops == 14 && i->ops[7].kind == OPK_UNI && i->ops[7].imm == 4 && !g_in_16257) {
      int l;
      const unsigned n = i->ops[7].v;

      if (n >= 16 || (i->ops[1].kind == OPK_IMM && (i->ops[1].imm >> 40 & 1)))
         return 0;
      g_in_16257 = 1;
      l = agx3c_encode_instr(i, disp, out);
      g_in_16257 = 0;
      if (l < 8 || ((n & 8) && l < 10))
         return 0;
      out[5] |= (uint8_t)((n & 1) << 4 | (n >> 1 & 3) << 5);
      if (n & 8)
         out[8] |= 0x08;
      return l;
   }
   /* S6-W2 (same rows): op10918 (the device atomic without a result) with the texel address in a register pair `R<n>_R<n+1>`: the black box encodes it as register 0; Apple's bytes carry n in byte 1
    * (2 n) and the register-address form bits (byte 4 |= 0x80, byte 5 |= 1) */
   if (i->id == 10918 && i->nops == 9 && i->ops[2].kind == OPK_SRC && i->ops[2].ntup == 2 && !g_in_10918) {
      int l;
      const unsigned n = i->ops[2].v;

      if (n >= 64)
         return 0;
      g_in_10918 = 1;
      l = agx3c_encode_instr(i, disp, out);
      g_in_10918 = 0;
      if (l < 6)
         return 0;
      out[1] |= (uint8_t)(2 * n);
      out[4] |= 0x80;
      out[5] |= 1;
      return l;
   }
   /* UAVATOM1 (CSIMGATOM; oracle k_xchg / k_addr / k_cmpx, capg_rows_csimgatom.tsv): op10966 / op10967 (the device atomic with a result at the texel address in a register pair `R<n>_R<n+1>`, operand 3): the black box
    * encodes the pair as register 0 and leaves bit 7 of byte 4 out of its 10-byte form; the oracle bytes carry n in byte 1 (2 n), as op10918's */
   if ((i->id == 10966 || i->id == 10967) && i->nops == 10 && i->ops[3].kind == OPK_SRC && i->ops[3].ntup == 2 && !g_in_10966) {
      int l;
      const unsigned n = i->ops[3].v;

      if (n >= 64)
         return 0;
      g_in_10966 = 1;
      l = agx3c_encode_instr(i, disp, out);
      g_in_10966 = 0;
      if (l < 6)
         return 0;
      out[1] |= (uint8_t)(2 * n);
      out[4] |= 0x80;
      return l;
   }
   if (i->id == 15693 && !g_try_old_15693) {
      int lo;
      g_try_old_15693 = 1;
      lo = agx3c_encode_instr(i, disp, out);
      g_try_old_15693 = 0;
      if (lo) return lo;
   }
   /* GG2B3: op14745 #0x2040a (cube SampleLevel: face | lod half) whose second source R<n>H is a NEAR read (modifier #0x20): Apple's decoder prints flags bit 32 with it (k_cube @01c8,
    * `#0x100100000 ... R1H, #0x20`), a stream change the flags tables do not reach (it moves the modifier too).  Encoded as the same instruction with the modifier #0x10 and no bit 32, then
    * the difference of the two oracle rows (@01c8 vs the #0x10 form of the same operands): byte 0 ^= 0x60, byte 10 ^= 0x30.  One row; checked by capg_rows_gg2b3.tsv. */
   if (i->id == 14745 && i->nops == 9 && i->ops[3].kind == OPK_IMM && i->ops[3].imm == 0x2040a && i->ops[2].kind == OPK_IMM && i->ops[7].kind == OPK_IMM && (i->ops[7].imm & 0x30) == 0x20) {
      struct agx3_instr t = *i;
      t.ops[7].imm = (t.ops[7].imm & ~0x30ull) | 0x10;
      t.ops[2].imm &= ~(1ull << 32);
      int ln = tex_encode_new(&t, out);
      if (ln == 14) { out[0] ^= 0x60; out[10] ^= 0x30; }
      return ln;
   }
   if (tex_family(i->id) && !tex_old_form(i)) {
      int ln = tex_encode_new(i, out);
      if (!ln && getenv("AGX3C_TEXENC_DEBUG")) {       /* GG2B: why a texture-family instruction was refused (no template / unreachable flags / a field bit without a map entry) */
         fprintf(stderr, "texenc refuses op%u:", i->id);
         for (unsigned k = 0; k < i->nops; k++) fprintf(stderr, " kind%u:%llx", i->ops[k].kind, (unsigned long long)(i->ops[k].kind == OPK_IMM ? i->ops[k].imm : i->ops[k].v));
         fprintf(stderr, "\n");
      }
      if (ln || i->id != 15693) return ln;
   }
   /* section 18: op593 (a break inside if scopes of a loop; no gpudb row, oracle csnest_mix `op593 #0x0, FLAG1, #0x3` = 9e10180e). The black box writes #3 as #1 (1e10100e) and a wrong
    * 8-byte form for #5. Apple's decoder reads op593 as op602's encoding of the same operands with byte 2 bit 4 set: the 4-byte form for #1..#3 (9e00180e = #3, the oracle row), and for
    * #4 and up op602's 6-byte form widened to 8 bytes with two zero bytes (1e00190e01000000 = #4, ... #8; checked with Apple's decoder: tests/test_nest_apple.py). Wait words refused. */
   if (i->id == 593) {
      if (i->nops != 3 || i->ops[0].kind != OPK_IMM || i->ops[0].imm || i->ops[2].kind != OPK_IMM || i->ops[2].imm < 1 || i->ops[2].imm > 63)
         return 0;
      struct agx3_instr t = *i;
      t.id = 602;
      int l = agx3c_encode_instr(&t, disp, out);
      if (l == 4) {
         out[2] |= 0x10;
         return 4;
      }
      if (l != 6)
         return 0;
      out[2] |= 0x10;
      out[6] = out[7] = 0;
      return 8;
   }
   /* op15677 forms the black box cannot encode (g_r_tex9 programs 2, 3, 6; rows of gpudb): offset (1, 0) (operand 3 #0x21e805, operands 4 / 5 = #0, #1: encoded as the plain
    * form, then byte 6 |= 3, byte 13 = 0x80, byte 14 = 0x01); bias (operand 3 has 0x80 and a lod code: mode bits of byte 1 = 1, byte 4 |= 4, the 16-bit code at bytes 12..13);
    * gradient2d (operand 3 #0x21ea84: plain mode, byte 6 |= 1, byte 9 = 0x18). Each is the diff of ONE captured row; other values are refused (return 0). */
   /* section 19: op15693, Sample with the bias in a 16-bit uniform half (operand 3 = U<n>/2; oracle ps_biascb / ps_b2, capg_rows_samp.tsv): the black box refuses it.  It is op15677's
    * encoding of the same operands with a zero lod code (operand 3 dropped), then byte 1 |= 2, byte 4 |= 4, byte 6 |= 3, byte 9 |= 0x10, byte 10 |= 2, byte 12 = 2 n (the half index;
    * U6/2 -> 0x0c, U7/2 -> 0x0e: rows A / B2 / C).  Row B (texture 1, sampler 1, window U2/8) also has byte 12 bit 0 set: texture / sampler index 0 or window U2 untested together, so
    * only texture 0 is encoded (C: sampler 1 and window U4/8 need no extra bit). */
   if (i->id == 15693) {
      if (i->nops != 14 || i->ops[3].kind != OPK_UNI || i->ops[3].imm != 2 || i->ops[3].v >= 64 || i->ops[8].kind != OPK_IMM || i->ops[8].imm != 0 || i->ops[4].kind != OPK_IMM || i->ops[4].imm ||
          i->ops[5].kind != OPK_IMM || i->ops[5].imm)
         return 0;
      struct agx3_instr t = *i;
      t.id = 15677;
      t.nops = 13;
      t.ops[3] = (struct agx3_op){.kind = OPK_IMM, .imm = 0};
      for (unsigned q = 4; q < 13; q++)
         t.ops[q] = i->ops[q + 1];
      int l = agx3c_encode_instr(&t, disp, out);
      if (l != 22)
         return 0;
      out[1] |= 2; out[4] |= 4; out[6] |= 3; out[9] |= 0x10; out[10] |= 2; out[12] = (uint8_t)(2 * i->ops[3].v);
      return l;
   }
   /* op14203 with two or more waits: the black box returns a 10-byte form that decodes without any wait (tokens 1 + 5) or refuses (1 + 8); only waits 2 + 8 have a row
    * (agx3-encodings.forms.tsv). The wait pass puts the extra tokens on carriers; anything left is refused here instead of losing a wait. */
   if ((i->id == 14203 || i->id == 14209 || i->id == 17333 || i->id == 17342 || i->id == 17360) && i->nops > 1 && i->ops[1].kind == OPK_IMM) {   /* section 15: the based form op14209 is treated the same */
      uint64_t w = i->ops[1].imm >> 24 & 0xff;
      if ((w & (w - 1)) && w != 0x82) return 0;
   }
   /* op15677 waiting on token 8 (flags bit 31) or with flags bit 36: the black box drops byte 9 bit 5 / byte 10 bit 5 (2 of 47 gpudb rows of #0x21e804); refused, the wait pass never needs them */
   if (i->id == 15677 && i->nops > 1 && i->ops[1].kind == OPK_IMM && (i->ops[1].imm >> 31 & 1 || i->ops[1].imm >> 36 & 1))
      return 0;
   static int in_fix;
   if (!in_fix && i->id == 15677 && i->nops == 13 && i->ops[2].kind == OPK_IMM && i->ops[3].kind == OPK_IMM && i->ops[4].kind == OPK_IMM) {
      uint64_t f = i->ops[2].imm;
      struct agx3_instr t = *i;
      int l;
      in_fix = 1;
      if (f == 0x21e805 && i->ops[3].imm == 0 && i->ops[4].imm == 1) {
         t.ops[2].imm = 0x21e804; t.ops[4].imm = 0;
         if (!(l = agx3c_encode_instr(&t, disp, out)) || l != 22) { in_fix = 0; return 0; }
         out[6] |= 3; out[13] = 0x80; out[14] = 0x01;
         { in_fix = 0; return l; }
      }
      if ((f & 0xff) == 0x84 && f != 0x21ea84 && i->ops[3].imm && i->ops[3].imm < 0x10000 && i->ops[4].imm == 0) {
         if (!(l = agx3c_encode_instr(&t, disp, out)) || l != 22) { in_fix = 0; return 0; }
         out[1] = (uint8_t)((out[1] & ~3) | 1); out[4] |= 4; out[12] = (uint8_t)i->ops[3].imm; out[13] = (uint8_t)(i->ops[3].imm >> 8);
         { in_fix = 0; return l; }
      }
      if (f == 0x21ea04 && i->ops[3].imm == 0 && i->ops[4].imm == 0 && i->ops[11].kind == OPK_UNI && i->ops[11].imm == 16) {
         /* lod in word 3 of a /16 coordinate window (op14741 #0x102 writes it; oracle k18, s11_oracle l1..l4: 15 / 15 rows, windows U0..U28, tokens 1..7, capg_rows_lod.tsv):
          * byte 1 bits 0..1 = 3, byte 4 |= 4, byte 9 = 0x18 */
         if (!(l = agx3c_encode_instr(&t, disp, out)) || l != 22) { in_fix = 0; return 0; }
         out[1] = (uint8_t)(out[1] | 3); out[4] |= 4; out[9] = 0x18;
         { in_fix = 0; return l; }
      }
      /* 2-D ARRAY samples (ctl bit 31; window /16 = [x, y, -, layer word], CAPTURE-G-COMPILER.md section 13; the black box refuses all 31 gpudb rows): the 2-D form of the same operands, then
       *   0x8021e904 (SampleLevel, constant lod 0; layer word = op14741 #0x4):        byte 4 |= 4, byte 9 |= 8            (1 row, O ParticleTileRender*: U4/16)
       *   0x8021e804 (pixel Sample, implicit lod; layer word = op14741 #0x4):        byte 1 |= 1, byte 6 |= 3            (1 row, O ParticlePS)
       *   0x8021ea04 (SampleLevel, register lod; word = op14745 / 14727 #0x20404):    the raw 2-D black-box bytes with byte 1 bits 0..1 = 0, byte 4 &= ~4, byte 9 = 0, byte 10 |= 2
       *                                                                              (25 rows, windows U0..U12/16, sampler 0 / 1, tokens 1..4) */
      if ((f == 0x8021e904 || f == 0x8021e804 || f == 0x8021ea04) && i->ops[3].imm == 0 && i->ops[4].imm == 0 && i->ops[11].kind == OPK_UNI && i->ops[11].imm == 16) {
         t.ops[2].imm = f & 0xffffff;
         if (!(l = agx3c_encode_instr(&t, disp, out)) || l != 22) { in_fix = 0; return 0; }
         if (f == 0x8021e904) { out[4] |= 4; out[9] |= 8; }
         else if (f == 0x8021e804) { out[1] |= 1; out[6] |= 3; }
         else { out[1] &= (uint8_t)~3; out[4] &= (uint8_t)~4; out[9] = 0; out[10] |= 2; }
         { in_fix = 0; return l; }
      }
      if (f == 0x21ea84 && i->ops[3].imm == 0 && i->ops[4].imm == 0) {
         if (!(l = agx3c_encode_instr(&t, disp, out)) || l != 22) { in_fix = 0; return 0; }
         out[1] = 0x06; out[6] |= 1; out[9] = 0x18;
         { in_fix = 0; return l; }
      }
      in_fix = 0;
   }
   /* the 8-byte texture-load family (Texture.Load, `txf`, integer coordinates, lod 0): op16349 / 16413 / 16445 = 1 / 3 / 4 result registers, operand 2 = 0x8000000009 04 | component mask << 13.
    * The black box returns a 14-byte form without the destination register for op16349 and loses the token fields of the others (24 of 240 gpudb rows equal). Field map fitted on and checked
    * against all 210 distinct 8-byte gpudb rows of corpora G / O (capg_rows_ld.tsv): base per (id, mask); R<d> bits 4..7 / 22 / 23; last-use (#0x10 of the last operand) bit 20; sampler-pair
    * U2 / U4 bits 10 / 11; coordinate window U<c> (even, < 32) bits 26..29 by U bits 1..4, a /16 window bits 34 / 48 / 49; texture index bits 51 / 44 / 45; second index bits 40..43; operand-1
    * bit 33 = bit 47; wait token number (one wait, 1..7) bits 61..63; (result token - 1) bits 35 / 36 / 52 (operand 1) and 39 / 57 / 58 (last operand). The texture pair must be U0/8. */
   /* the 14-byte gather `op15677 ..., #0x1e824 | component << 19` (GatherRed / Green / Blue; oracle k17): the black box fails it (34 gpudb rows). Same field map as the load family below,
    * component bits 53 / 54, base 0x101801:010000410002020f; checked against all 42 distinct gpudb rows with a /8 coordinate window and one wait (capg_rows_gather.tsv). */
   bool gather = i->id == 15677 && i->nops == 13 && i->ops[2].kind == OPK_IMM && (i->ops[2].imm & ~0x180000ull) == 0x1e824 && i->ops[11].kind == OPK_UNI && i->ops[11].imm == 8;
   if ((gather || i->id == 16349 || i->id == 16413 || i->id == 16445) && i->nops == 13 && (i->ops[0].kind == OPK_DST || i->ops[0].kind == OPK_SRC) && i->ops[2].kind == OPK_IMM && i->ops[3].kind == OPK_IMM && i->ops[3].imm == 0 &&
       i->ops[4].kind == OPK_IMM && i->ops[4].imm == 0 && i->ops[5].kind == OPK_UNI && i->ops[5].v == 0 && i->ops[5].imm == 8 && i->ops[8].kind == OPK_UNI && i->ops[8].imm == 8 &&
       i->ops[11].kind == OPK_UNI && i->ops[1].kind == OPK_IMM && i->ops[12].kind == OPK_IMM && i->ops[7].kind == OPK_IMM && i->ops[10].kind == OPK_IMM) {
      uint64_t ctl = i->ops[2].imm, fl = i->ops[1].imm, last = i->ops[12].imm, v;
      unsigned r = i->ops[0].v, ub = i->ops[8].v, uc = i->ops[11].v, ucw = (unsigned)i->ops[11].imm, ia = (unsigned)i->ops[7].imm, ib = (unsigned)i->ops[10].imm;
      unsigned t = (unsigned)(fl >> 20 & 0xf), tl = (unsigned)(last >> 20 & 0xf), w = 0, nw = 0;
      if (gather) v = 0x10000410002020full | (ctl >> 19 & 1) << 53 | (ctl >> 20 & 1) << 54;
      else if (i->id == 16349 && ctl == 0x800000002904ull) v = 0x1000040000a020full;
      else if (i->id == 16349 && ctl == 0x800000004904ull) v = 0x1200040000a020full;
      else if (i->id == 16413 && ctl == 0x80000000e904ull) v = 0x9400040000a020full;
      else if (i->id == 16445 && ctl == 0x80000001e904ull) v = 0x9600040000a020full;
      else v = 0;
      if (!v || r >= 64 || (ub != 2 && ub != 4) || (uc & 1) || uc >= 32 || (ucw != 8 && ucw != 16) || ia >= 8 || ib >= 16 || (fl & ~0x27ff00000ull) || (last & ~0xf00010ull) || !t || t > 8 || !tl || tl > 8) goto ld_black_box;
      for (unsigned k = 1; k <= 7; k++) if (fl >> (23 + k) & 1) { w = k; nw++; }
      if (nw > 1) goto ld_black_box;
      v |= (uint64_t)(r & 0xf) << 4 | (uint64_t)(r >> 4 & 1) << 22 | (uint64_t)(r >> 5 & 1) << 23 | (uint64_t)(last >> 4 & 1) << 20;
      v |= (uint64_t)(ub >> 1 & 1) << 10 | (uint64_t)(ub >> 2 & 1) << 11 | (uint64_t)(uc >> 1 & 0xf) << 26;
      if (ucw == 16) v |= 1ull << 34 | 1ull << 48 | 1ull << 49;
      v |= (uint64_t)(ia & 1) << 51 | (uint64_t)(ia >> 1 & 1) << 44 | (uint64_t)(ia >> 2 & 1) << 45 | (uint64_t)ib << 40;
      v |= (uint64_t)(fl >> 33 & 1) << 47 | (uint64_t)w << 61;
      t--; tl--;
      v |= (uint64_t)(t & 1) << 35 | (uint64_t)(t >> 1 & 1) << 36 | (uint64_t)(t >> 2 & 1) << 52 | (uint64_t)(tl & 1) << 39 | (uint64_t)(tl >> 1 & 1) << 57 | (uint64_t)(tl >> 2 & 1) << 58;
      for (unsigned k = 0; k < 8; k++) out[k] = (uint8_t)(v >> (8 * k));
      if (gather) {
         out[8] = 0x01; out[9] = 0x18; out[10] = 0x10; out[11] = out[12] = out[13] = 0;
         return 14;
      }
      return 8;
   }
   /* op12636 threadgroup atomic without a result / op12668 with a result, base = a 16-bit uniform `U<k>/2` (CAPTURE-G-COMPILER.md 12 item 2 / sections 13 and 17): the black box returns a
    * garbage word or refuses every row. Field map from the gpudb rows (capg_rows_tga.tsv) and the oracle kernels tga / tga2 / tgr / tgr2 (capg_rows_tga2.tsv, 28 rows):
    *   byte 0 = 0x0f (12636) or (d & 15) << 4 | 0x0f (12668), byte 4 = 0x02 (12636) or 0x03 | ... (12668), byte 2 = 0x03 (12636) or 0x23 | (d >> 4 & 1) << 6 (12668, d < 32), byte 1 = 2k + h (h = the high 16-bit half of U<k>,
    *   the bit Apple's decoder does not print), byte 3 = 2 * index register, byte 6 bit 0 = index high half, byte 5 bit 2 = index modifier #0x10, byte 5 bit 5 = wait on token 1,
    *   byte 9 = 2 * data register, byte 8 bit 7 = data modifier #0x10; 12668's own token t (flags bits 20..23): byte 4 bits 3..4 = (t - 1) & 3, byte 6 bit 4 = (t - 1) >> 2;
    *   byte offset (multiple of 0x40): byte 7 bits 3..4 = off >> 6 & 3, byte 15 = off >> 8 (then the 16-byte form, byte 10 bit 0); flags bits above 23: 0 / bit 36 / bit 41 ->
    *   bytes 10..11 = 00 00 / 60 00 / 40 02; when bytes 10..11 are 0 the instruction is the 10-byte form (byte 7 bit 7 = 0).
    *   atomic code (low byte of the control word) -> byte 4 bit 5, byte 5 bit 3, byte 6 bit 3, byte 11 bit 4: add 0 = 0000, xchg 2 = -111 (12668 only), umin 4 = 1011, imin 5 = 1010,
    *   umax 6 = 0011, imax 7 = 0010, and 8 = 1000, or 9 = 0110, xor a = 1111. op12668 / op12669's token is in byte 4 bits 3..4 and byte 6 bit 4, so byte 4 bit 5 is free for the code: codes 4 / 5 / 8 / a are
    *   encoded for it too (GG5A, oracle rows capg_rows_gg5.tsv; byte offsets of 8-byte units: byte 7 bits 0..2); op12669 = compare-exchange with a result, code 3 = bit 5.3 only, the
    *   data operand a register pair (compare, new); waits of the result are refused (the wait pass puts every token it reads onto a carrier). The element unit is 4 (code 6 also unit 8: byte 7 bit 5, one gpudb row). */
   if ((i->id == 12636 || i->id == 12668 || i->id == 12669) && i->nops == (i->id == 12636 ? 10 : 11)) {
      const unsigned o = i->id != 12636;         /* operand shift: 12668 has the destination first */
      const struct agx3_op *op = i->ops + o;
      if (!(op[0].kind == OPK_IMM && op[1].kind == OPK_IMM && op[2].kind == OPK_UNI && op[2].imm == 2 && op[2].v < 128 && op[3].kind == OPK_IMM && op[3].imm == 0 && op[4].kind == OPK_SRC &&
            op[4].half && op[4].v < 128 && op[5].kind == OPK_IMM && op[6].kind == OPK_IMM && op[7].kind == OPK_IMM && op[8].kind == OPK_SRC && !op[8].half &&
            (i->id == 12669 ? op[8].ntup == 2 : op[8].ntup <= 1) && op[8].v < 64 &&
            op[9].kind == OPK_IMM))
         return 0;
      if (o && (i->ops[0].kind != OPK_DST && i->ops[0].kind != OPK_SRC))
         return 0;
      if (o && (i->ops[0].half || i->ops[0].v >= 32))
         return 0;
      uint64_t f0 = op[0].imm, c2 = op[1].imm, off = op[6].imm;
      unsigned code = (unsigned)(c2 & 0xff), unit = (unsigned)op[7].imm, tok = o ? (unsigned)(f0 >> 20 & 0xf) : 0;
      uint64_t fl = f0 & ~(o ? 0xf00020ull : 0ull) & ~0x1000000ull;          /* 12668: base bit 5 + token; both: the token-1 wait */
      if (o && ((f0 & 0x20) != 0x20 || tok < 1 || tok > 8 || (f0 & 0xfe000000ull)))
         return 0;
      if (!o && (f0 & 0xfe000000ull))
         return 0;
      if ((c2 & ~0xffull) != 0x20040200 || (op[5].imm & ~0x10ull) || (op[9].imm & ~0x10ull) || (o ? (off & 7) : (off & 0x3f)) || off > 0x3fc0)   /* GG5A: op12668 / op12669 rows have byte offsets of 8-byte units in byte 7 bits 0..2 (0x10, 0x20, 0x30) */
         return 0;
      if (fl != 0 && fl != 0x1000000000ull && fl != 0x20000000000ull)
         return 0;
      static const int8_t bits[16] = {0x0, -1, 0x7, 0x4 /* op12669 only: compare-exchange */, 0xb, 0xa, 0x3, 0x2, 0x8, 0x6, 0xf, -1, -1, -1, -1, -1};   /* b4.5 b5.3 b6.3 b11.4 */
      int cb = code < 16 ? bits[code] : -1;
      if (cb < 0 || (code == 3) != (i->id == 12669) || (!o && code == 2) || !(unit == 4 || (unit == 8 && code == 6 && !o)))
         return 0;
      uint8_t w[16] = {0x0f, 0, 0x03, 0, 0x02, 0x02, 0x04, 0xc0, 0x10, 0, 0, 0, 0, 0, 0, 0};
      if (o) {
         w[0] = (uint8_t)((i->ops[0].v & 15) << 4 | 0x0f);
         w[2] = (uint8_t)(0x23 | (i->ops[0].v >> 4 & 1) << 6);
         w[4] = (uint8_t)(0x03 | ((tok - 1) & 3) << 3);
         w[6] |= (uint8_t)(((tok - 1) >> 2) << 4);
      }
      w[1] = (uint8_t)(2 * op[2].v + (op[2].half == 2));
      w[3] = (uint8_t)(2 * op[4].v);
      w[6] |= (uint8_t)(op[4].half == 2);
      if (op[5].imm) w[5] |= 0x04;
      if (f0 & 0x1000000ull) w[5] |= 0x20;
      w[9] = (uint8_t)(2 * op[8].v);
      if (op[9].imm) w[8] |= 0x80;
      if (cb & 0x8) w[4] |= 0x20;
      if (cb & 0x4) w[5] |= 0x08;
      if (cb & 0x2) w[6] |= 0x08;
      if (cb & 0x1) w[11] |= 0x10;
      if (unit == 8) w[7] |= 0x20;
      w[7] |= (uint8_t)((off >> 6 & 3) << 3);
      if (o) w[7] |= (uint8_t)(off >> 3 & 7);
      if (fl == 0x1000000000ull) w[10] |= 0x60;
      if (fl == 0x20000000000ull) { w[10] |= 0x40; w[11] |= 0x02; }
      if (off >> 8) {
         w[10] |= 0x01;
         w[15] = (uint8_t)(off >> 8);
         memcpy(out, w, 16);
         return 16;
      }
      if (!w[10] && !w[11]) {
         w[7] &= 0x7f;
         memcpy(out, w, 10);
         return 10;
      }
      memcpy(out, w, 12);
      return 12;
   }
   /* section 16: the threadgroup vector loads op13249 / op13261 / op13273 (vec2 / vec3 / vec4, base U<k>/2, 16-bit index, byte offset): the black box returns a 12-byte form without the
    * destination for vec3 / vec4 (78 gpudb rows). Every 8- and 14-byte gpudb row of the three ids (107 rows, capg_rows_tgv.tsv) is the op13237 form of the first destination register with
    * the scalar component word #0x20000812, then byte 4 |= (n - 1) << 5 and byte 5 |= 0x08 (n = 2 / 3 / 4 registers). The base half (`U<k>H/2`, section 13.3) is byte 1 bit 0 for the four ids. */
   static int in_tgv;
   if (!in_tgv && (i->id == 13237 || i->id == 13249 || i->id == 13261 || i->id == 13273) && i->nops == 9 && (i->ops[0].kind == OPK_SRC || i->ops[0].kind == OPK_DST) && !i->ops[0].half && i->ops[2].kind == OPK_IMM &&
       i->ops[3].kind == OPK_UNI && i->ops[3].imm == 2) {
      unsigned n = i->id == 13237 ? 1 : i->id == 13249 ? 2 : i->id == 13261 ? 3 : 4;
      static const uint64_t cw[5] = { 0, 0x20000812, 0x20000832, 0x20000872, 0x200008f2 };
      struct agx3_instr t = *i;
      int l;
      if ((n == 1 ? i->ops[0].ntup > 1 : i->ops[0].ntup != n) || i->ops[2].imm != cw[n]) return 0;
      t.id = 13237; t.ops[0].ntup = 0; t.ops[2].imm = cw[1]; t.ops[3].half = 0;
      in_tgv = 1;
      l = agx3c_encode_instr(&t, disp, out);
      in_tgv = 0;
      if (l != 8 && l != 14) return 0;
      if (n > 1) { out[4] |= (uint8_t)((n - 1) << 5); out[5] |= 0x08; }
      if (i->ops[3].half == 2) out[1] |= 1;
      return l;
   }
ld_black_box:;
   agx3_ref_op ops[AGX3_MAX_OPS];
   uint8_t uobj[4][0x50];
   bool ok;
   agx3c_mc_operands(i, disp, ops, uobj, &ok);
   if (!ok) return 0;
   int l = agx3_ref_encode(i->id, ops, i->nops, out);
   /* GG5A: device atomic with a result (op10962) / compare-store (op10915): the black box encodes the waits of tokens 1 / 2 / 4 only and drops the rest silently; Apple's row
    * `#0x80100000` (token 8) has byte 11 bit 5. Tokens 3 / 5 / 6 / 7 have no known field: refused (the wait pass puts them on a carrier first). */
   if (l > 0 && (i->id == 10962 || i->id == 10915)) {
      const uint64_t fl = i->ops[i->id == 10962 ? 1 : 0].imm;
      if (fl & ((1ull << 26) | (1ull << 28) | (1ull << 29) | (1ull << 30)))
         return 0;
      if (fl & (1ull << 31)) {
         if (l < 12) return 0;
         out[11] |= 0x20;
      }
   }
   /* the 4-byte `copy U<n>/4 <- R<m>` (op612) with a destination token and no wait bit: the black box drops the token (byte 2 bit 5 = "token present"). 151 captured rows and the discard
    * coverage block (g_c_discard, g_c_discard_vary: `U0/4, #0x0, #0x100000, R4, #0x10` = 0b082904) agree on `0x20 iff the token field (bits 20..23 of operand 2) is non-zero`. */
   if (l == 4 && i->id == 612 && i->nops == 5 && i->ops[0].kind == OPK_UNI && i->ops[1].kind == OPK_IMM && i->ops[2].kind == OPK_IMM && ((i->ops[2].imm >> 20) & 0xf) && !(out[2] & 0x20))
      out[2] |= 0x20;
   /* the 8-byte `copy U<n>/4 <- R<m>` (staging of texture coordinates / image values, g_k_tex, g_k_imgatom, c_tex_write, the oracle corpus O): the black box returns the 4-byte form with
    * the token dropped (token >= 2) or loses the wait bits. Bit map fitted on and checked against every distinct 8-byte gpudb row with a destination token (capg_rows_udst612.tsv,
    * capg_rows_612w.tsv: 764 rows of corpora G / O / 4 / 5): U<n> (n < 128) bits 4 / 59 / 60 / 7 / 61 / 23 / 19, R<m> (m < 64) bits 9 / 27..31, (token - 1) bits 40..42, source modifier #0x10 = bit 34,
    * #0x20 = bit 15; the wait on token t (bit 23 + t of operand 2) is bit 10 / 11 / 12 / 13 / 14 / 63 / 22 / 3 for t = 1..8; operand-2 bits 32 / 36 / 40 (meaning unknown, seen on staging copies)
    * turn the 2-bit fields at bits 5 / 37 / 53 from 1 to 2. The captured 4-byte rows (token 1 with waits on tokens 1..3 only, no other bit) stay with the black box. */
   if (i->id == 612 && i->nops == 5 && i->ops[0].kind == OPK_UNI && i->ops[0].imm == 4 && i->ops[1].kind == OPK_IMM && i->ops[1].imm == 0 && i->ops[2].kind == OPK_IMM &&
       !(i->ops[2].imm & ~0x111fff00000ull) && ((i->ops[2].imm >> 20) & 0xf) >= 1 && ((i->ops[2].imm >> 20) & 0xf) <= 8 && i->ops[3].kind == OPK_SRC && i->ops[3].ntup <= 1 && !i->ops[3].half &&
       i->ops[4].kind == OPK_IMM && (i->ops[4].imm == 0 || i->ops[4].imm == 0x10 || i->ops[4].imm == 0x20)) {
      uint64_t w = i->ops[2].imm;
      unsigned u = i->ops[0].v, r = i->ops[3].v, t = (unsigned)((w >> 20) & 0xf);
      if (w & ~0x7100000ull) {
         if (u >= 128 || r >= 64) return 0;
         static const uint8_t ub[7] = {4, 59, 60, 7, 61, 23, 19}, rb[6] = {9, 27, 28, 29, 30, 31}, wb[8] = {10, 11, 12, 13, 14, 63, 22, 3};
         uint64_t v = 0x02a4802202070023ull;
         if (i->ops[4].imm == 0x10) v |= 1ull << 34;
         if (i->ops[4].imm == 0x20) v |= 1ull << 15;
         for (unsigned k = 0; k < 7; k++) v |= ((uint64_t)((u >> k) & 1) << ub[k]) | (k < 6 ? (uint64_t)((r >> k) & 1) << rb[k] : 0);
         for (unsigned k = 0; k < 8; k++) if ((w >> (24 + k)) & 1) v |= 1ull << wb[k];
         if ((w >> 32) & 1) v = (v & ~(3ull << 5)) | (2ull << 5);
         if ((w >> 36) & 1) v = (v & ~(3ull << 37)) | (2ull << 37);
         if ((w >> 40) & 1) v = (v & ~(3ull << 53)) | (2ull << 53);
         v |= (uint64_t)(t - 1) << 40;
         for (unsigned k = 0; k < 8; k++) out[k] = (uint8_t)(v >> (8 * k));
         return 8;
      }
   }
   /* texture / image-load instructions: the wait on token w (bit 23 + w of the first flags operand) is byte 7 bits 5..7; the black box drops it when w equals the result token
    * (`op16445 ...,#0x4300000` wait 3 + produce 3: 0x0b instead of 0x6b, g_k_tex @0x110). */
   if ((i->id == 16445 || i->id == 15677) && l >= 8 && i->nops > 1 && i->ops[1].kind == OPK_IMM) {
      uint64_t f = i->ops[1].imm >> 24 & 0x7f;
      if (f && !(f & (f - 1))) {
         unsigned w = 1;
         while (!((f >> (w - 1)) & 1)) w++;
         if (w <= 7 && (unsigned)(out[7] >> 5) != w) out[7] = (uint8_t)((out[7] & 0x1f) | (w << 5));
      }
   }
   /* the other uniform-destination writes with a destination token: the black box drops the token and sets two bits of the unwritten-token form (capg_rows_udst*.tsv, every distinct plain gpudb row of the id).
    * op3352 `U<n>/4 <- R * scale`: byte 2 |= 0x20; token >= 2 is the 8-byte form (byte 4 |= 1, byte 6 = 0, byte 7 = (token - 1) << 2).
    * op12717 `ldimm U<n>/4`: byte 3 &= ~0x10, byte 4 &= ~0x10, byte 5 += token - 1.   op17219 (14 bytes): byte 3 &= ~0x10, byte 4 &= ~0x10, byte 5 += token - 1. */
   if (l > 0 && i->nops >= 3 && i->ops[0].kind == OPK_UNI && i->ops[0].imm == 4 && i->ops[1].kind == OPK_IMM && i->ops[1].imm == 0 && i->ops[2].kind == OPK_IMM && !(i->ops[2].imm & ~0xf00000ull)) {
      unsigned t = (unsigned)(i->ops[2].imm >> 20);
      if (i->id == 3352 && t == 8) return 0;       /* token 8: the 14-byte form of gpudb, not modelled */
      if (i->id == 3352 && l == 6 && t >= 1 && t <= 7) {
         out[2] |= 0x20;
         if (t >= 2) { out[4] |= 1; out[6] = 0; out[7] = (uint8_t)((t - 1) << 2); l = 8; }
      } else if (i->id == 12717 && l == 10 && t >= 1 && t <= 8) {
         out[3] &= (uint8_t)~0x10; out[4] &= (uint8_t)~0x10;
         if (t >= 2) out[5] = (uint8_t)(out[5] + t - 1);
      } else if (i->id == 17219 && l == 14 && t >= 1 && t <= 8) {
         out[3] &= (uint8_t)~0x10; out[4] &= (uint8_t)~0x10;
         if (t >= 2) out[5] = (uint8_t)(out[5] + t - 1);
      }
   }
   /* op14741 `U<n>/4 <- pack(R<s>L, #code)` (the lod / array-index / cube-face word of a /16 texture window; oracle k18, s11_oracle l1..l4, gpudb c2_tarr / c2_tcube / O): the black box sets
    * byte 3 / 4 bit 4, drops (token - 1) of byte 5 bits 0..2 and, for the lod code #0x102, byte 12 bit 4. Waits (bit 24 + t of operand 2) are right. 24 / 24 rows (capg_rows_lod.tsv). */
   /* op14745 `U<n>/4 <- pack(R<a>L, R<b>L|H, #0x20404 / #0x2040a)` (the layer | lod-half word of a 2-D array SampleLevel with a register lod, section 13; Apple also stages it through R with op14727):
    * the black box refuses #0x20404 and drops the second source of #0x2040a. Built as the #0x2040a black-box form with the op14741 fixes, byte 10 |= 0x20 (two sources), the second source
    * R<b> at bits 71.. (byte 8 bit 7 / byte 9) with H = bit 70, byte 12 = 0x21 for #0x20404 (0x09 for #0x2040a, as the black box). 7 / 7 gpudb rows (capg_rows_arr.tsv). */
   if (i->id == 14745 && i->nops == 9 && i->ops[0].kind == OPK_UNI && i->ops[0].imm == 4 && i->ops[1].kind == OPK_IMM && i->ops[1].imm == 0 && i->ops[2].kind == OPK_IMM &&
       i->ops[3].kind == OPK_IMM && (i->ops[3].imm == 0x20404 || i->ops[3].imm == 0x2040a) && i->ops[4].kind == OPK_SRC && i->ops[4].half == 1 && i->ops[6].kind == OPK_SRC && i->ops[6].half &&
       i->ops[6].v < 64 && i->ops[5].kind == OPK_IMM && i->ops[7].kind == OPK_IMM && i->ops[8].kind == OPK_IMM && i->ops[8].imm == 0) {
      struct agx3_instr t = *i;
      unsigned tk = (unsigned)(i->ops[2].imm >> 20 & 0xf), b = i->ops[6].v;
      if (tk < 1 || tk > 7 || i->ops[5].imm != 0x10 || i->ops[7].imm != 0x10) return 0;
      t.ops[3].imm = 0x2040a;
      t.ops[6].v = 0; t.ops[6].half = 1;
      agx3_ref_op o2[AGX3_MAX_OPS];
      uint8_t uo2[4][0x50];
      bool ok2;
      agx3c_mc_operands(&t, disp, o2, uo2, &ok2);
      if (!ok2 || agx3_ref_encode(t.id, o2, t.nops, out) != 14) return 0;
      out[3] &= (uint8_t)~0x10; out[4] &= (uint8_t)~0x10;
      out[5] = (uint8_t)((out[5] & ~7) | (tk - 1));
      out[8] = (uint8_t)((out[8] & 0x3f) | (b & 1) << 7 | (i->ops[6].half == 2) << 6);
      out[9] = (uint8_t)(b >> 1);
      out[10] |= 0x20;
      out[12] = i->ops[3].imm == 0x20404 ? 0x21 : 0x09;
      return 14;
   }
   /* every other op14745 with #0x20404 / #0x2040a (a second source R<b> >= R64, another token / modifier): refused. The black box of the 3.4 MB image refused #0x20404; the 10 MB image
    * (decoder tables) encodes it, but wrong: Apple's decoder reads `#0x0, #0x19404` for `#0x100000, #0x20404` (dxgs-mini ParticleTileRender*CS, merge 2026-11-24). The hand form above
    * has no Apple row with R<b> >= R64 (gpudb, agxoracle compiles of ParticleTileRender*: R<b> <= R39). capg_rows_refuse.tsv. */
   if (i->id == 14745 && i->nops == 9 && i->ops[3].kind == OPK_IMM && (i->ops[3].imm == 0x20404 || i->ops[3].imm == 0x2040a)) {
      g_refuse_why = "op14745 layer|lod-half form: only R<b> < R64, token 1..7, modifiers #0x10 are verified";
      return 0;
   }
   /* op14727 `R<d> <- pack(R<a>L, R<b>L|H, #0x20404)`: the op14745 word into a register (ParticleTileRender* stage it with op612; we write U directly with op14745). Built from the op14745 form
    * (U3, token 1) of the same sources: byte 0 bits 4..7 = 2 | d0 | d3 << 3, byte 2 bit 7 = d5, byte 3 |= 0x10, byte 4 |= 0x08, byte 5 = 0, byte 7 = 0x02 | d1 << 3 | d2 << 4 | d4 << 5 (d = R<d>).
    * 7 / 7 gpudb rows (capg_rows_arr.tsv; every row has R<a> = R4L: the first-source field is the op14745 one, unchecked for other registers). Not emitted by the compiler. */
   if (i->id == 14727 && i->nops == 8 && i->ops[0].kind == OPK_SRC && !i->ops[0].half && i->ops[0].ntup <= 1 && i->ops[0].v < 64 && i->ops[1].kind == OPK_IMM && i->ops[1].imm == 0x20 &&
       i->ops[2].kind == OPK_IMM && i->ops[2].imm == 0x20404) {
      struct agx3_instr t;
      unsigned d = i->ops[0].v;
      memset(&t, 0, sizeof t);
      t.id = 14745; t.nops = 9;
      t.ops[0].kind = OPK_UNI; t.ops[0].v = 3; t.ops[0].imm = 4;
      t.ops[1].kind = OPK_IMM; t.ops[2].kind = OPK_IMM; t.ops[2].imm = 0x100000; t.ops[3].kind = OPK_IMM; t.ops[3].imm = 0x20404;
      for (unsigned k = 3; k < 8; k++) t.ops[k + 1] = i->ops[k];
      if (agx3c_encode_instr(&t, disp, out) != 14) return 0;
      out[0] = (uint8_t)((out[0] & 0x0f) | 0x20 | (d & 1) << 4 | (d >> 3 & 1) << 7);
      out[2] = (uint8_t)((out[2] & 0x7f) | (d >> 5 & 1) << 7);
      out[3] |= 0x10; out[4] |= 0x08; out[5] = 0;
      out[7] = (uint8_t)(0x02 | (d >> 1 & 1) << 3 | (d >> 2 & 1) << 4 | (d >> 4 & 1) << 5);
      return 14;
   }
   /* op14705: the same 14-byte pack form as op14741 (`U<n>/4 <- pack(R<s>L, #0x4 / #0xa)`, the layer word; Apple's corpora 2 / O), the same black-box faults: 6 / 6 rows with the fix below */
   if (l == 14 && (i->id == 14741 || i->id == 14705) && i->nops == 8 && i->ops[0].kind == OPK_UNI && i->ops[2].kind == OPK_IMM && i->ops[3].kind == OPK_IMM) {
      unsigned t = (unsigned)(i->ops[2].imm >> 20 & 0xf);
      if (t < 1 || t > 7) return 0;
      out[3] &= (uint8_t)~0x10; out[4] &= (uint8_t)~0x10;
      out[5] = (uint8_t)((out[5] & ~7) | (t - 1));
      if (i->ops[3].imm == 0x102) out[12] |= 0x10;
   }
   return l;
}

void agx3c_bytes_free(struct agx3c_bytes *b) { free(b->data); free(b->off); free(b->len_of); memset(b, 0, sizeof *b); }

static bool has_label_op(const struct agx3_instr *i)
{
   for (unsigned k = 0; k < i->nops; k++)
      if (i->ops[k].kind == OPK_LABEL) return true;
   return false;
}

bool agx3c_assemble(const struct agx3c_prog *p, struct agx3c_bytes *out, char *err, size_t errsz)
{
   unsigned n = p->n;
   memset(out, 0, sizeof *out);
   out->off = calloc(n + 1, sizeof(unsigned));
   out->len_of = calloc(n + 1, sizeof(unsigned));
   out->data = malloc((size_t)n * 32 + 1);
   int64_t *disp = calloc(n + 1, sizeof(int64_t));
   unsigned *lab = calloc(n + 1, sizeof(unsigned));      /* label number -> instruction index (labels are instructions of length 0) */
   if (!out->off || !out->len_of || !out->data || !disp || !lab) { free(disp); free(lab); agx3c_bytes_free(out); snprintf(err, errsz, "out of memory"); return false; }
   unsigned maxlab = 0;
   for (unsigned k = 0; k < n; k++)
      if (p->ins[k].id == AGX3_ID_LABEL && p->ins[k].ops[0].v + 1 > maxlab) maxlab = p->ins[k].ops[0].v + 1;
   free(lab);
   lab = calloc(maxlab + 1, sizeof(unsigned));
   for (unsigned k = 0; k < n; k++)
      if (p->ins[k].id == AGX3_ID_LABEL) lab[p->ins[k].ops[0].v] = k;
   bool ok = true;
   unsigned *prev = calloc(n + 1, sizeof(unsigned));
   for (unsigned iter = 0; iter < 8 && ok; iter++) {
      size_t pos = 0;
      for (unsigned k = 0; k < n && ok; k++) {
         const struct agx3_instr *i = &p->ins[k];
         out->off[k] = (unsigned)pos;
         if (i->id == AGX3_ID_LABEL) { out->len_of[k] = 0; continue; }
         uint8_t buf[32];
         g_refuse_why = NULL;
         int l = agx3c_encode_instr(i, disp[k], buf);
         if (!l) {
            snprintf(err, errsz, "the encoder refuses instruction %u (op%u)%s%s", k, i->id, g_refuse_why ? ": " : "", g_refuse_why ? g_refuse_why : "");
            if (getenv("AGX3C_DEBUG")) {
               fprintf(stderr, "refused op%u:", i->id);
               for (unsigned q = 0; q < i->nops; q++) fprintf(stderr, " [k%d v%u imm%#llx h%u t%u]", (int)i->ops[q].kind, i->ops[q].v, (unsigned long long)i->ops[q].imm, i->ops[q].half, i->ops[q].ntup);
               fprintf(stderr, "\n");
            }
            ok = false;
            break;
         }
         memcpy(out->data + pos, buf, l);
         out->len_of[k] = (unsigned)l;
         pos += l;
      }
      out->off[n] = (unsigned)pos;
      out->len = pos;
      if (!ok) break;
      bool changed = false;
      for (unsigned k = 0; k < n; k++) {
         if (!has_label_op(&p->ins[k])) continue;
         for (unsigned q = 0; q < p->ins[k].nops; q++) {
            if (p->ins[k].ops[q].kind != OPK_LABEL) continue;
            unsigned li = p->ins[k].ops[q].v < maxlab ? lab[p->ins[k].ops[q].v] : 0;
            int64_t d = (int64_t)out->off[li] - (int64_t)out->off[k];
            if (d != disp[k]) { disp[k] = d; changed = true; }
         }
      }
      if (!changed) break;
      if (iter == 7) { snprintf(err, errsz, "label displacements did not settle"); ok = false; }
   }
   free(prev); free(disp); free(lab);
   if (!ok) { agx3c_bytes_free(out); return false; }
   return true;
}

bool agx3c_align_end(struct agx3c_prog *p, const struct agx3c_bytes *b)
{
   if (!p->n || p->ins[p->n - 1].id != 706) return false;
   if (b->off[p->n - 1] % 4 != 2) return false;
   struct agx3_instr nop;
   memset(&nop, 0, sizeof nop);
   nop.id = 14404;
   nop.nops = 1;
   nop.ops[0].kind = OPK_IMM;
   agx3c_prog_insert(p, p->n - 1, &nop);
   return true;
}

/* the program as a text listing (same syntax as agx3_print_instr: `opN R2, #0x0, U4/4, ...`), for tests and documentation */
static size_t put_op(char *b, size_t cap, const struct agx3_op *o)
{
   switch (o->kind) {
   case OPK_IMM: return (size_t)snprintf(b, cap, "#0x%llx", (unsigned long long)o->imm);
   case OPK_DST:
   case OPK_SRC: {
      unsigned r = o->v + o->off;
      if (o->ntup > 1) {
         size_t n = 0;
         for (unsigned q = 0; q < o->ntup; q++) n += (size_t)snprintf(b + (n < cap ? n : cap), n < cap ? cap - n : 0, "%sR%u", q ? "_" : "", r + q);
         return n;
      }
      return (size_t)snprintf(b, cap, "R%u%s", r, o->half == 1 ? "L" : o->half == 2 ? "H" : "");
   }
   case OPK_UNI: return (size_t)snprintf(b, cap, "U%u/%llu", o->v, (unsigned long long)o->imm);
   case OPK_SR: return (size_t)snprintf(b, cap, "%s", agx3_sr_name(o->v));
   case OPK_FLAG: return o->v == AGX3_FLAGTRUE ? (size_t)snprintf(b, cap, "FLAGTRUE") : (size_t)snprintf(b, cap, "FLAG%u", o->v);
   case OPK_LABEL: return (size_t)snprintf(b, cap, "@L%u", o->v);
   }
   return 0;
}

char *agx3c_prog_listing(const struct agx3c_prog *p)
{
   size_t cap = 64 + (size_t)p->n * 220, n = 0;
   char *s = malloc(cap);
   if (!s) return NULL;
   s[0] = 0;
   for (unsigned k = 0; k < p->n; k++) {
      const struct agx3_instr *i = &p->ins[k];
      if (i->id == AGX3_ID_LABEL) { n += (size_t)snprintf(s + n, cap - n, "L%u:\n", i->ops[0].v); continue; }
      n += (size_t)snprintf(s + n, cap - n, "op%u", i->id);
      for (unsigned q = 0; q < i->nops; q++) {
         n += (size_t)snprintf(s + n, cap - n, "%s", q ? ", " : " ");
         n += put_op(s + n, cap - n, &i->ops[q]);
      }
      n += (size_t)snprintf(s + n, cap - n, "\n");
      if (n + 240 > cap) { cap *= 2; s = realloc(s, cap); if (!s) return NULL; }
   }
   return s;
}
