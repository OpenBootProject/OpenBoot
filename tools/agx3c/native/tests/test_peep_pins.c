// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Peephole / allocator guards for values in fixed or ABI registers (CAPTURE-G-COMPILER 17.1). Each case builds a small pre-RA IR by hand, runs
 * agx3_peephole (and agx3_ra where the hazard is in the allocation) and checks what must survive. The bug class: INTEGRATION.md 029 (CSE merged two pinned
 * output copies; one export register was never written).
 *   make -C tools/agx3c/native OUT=... test_peep_pins   (links against libagx3c.a of the same OUT) */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx3_ir.h"

static int nfail, nrun;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s: ", name); printf(__VA_ARGS__); printf("\n"); ok = false; } } while (0)

static void func_new(struct agx3_func *f)
{
   memset(f, 0, sizeof *f);
   agx3_func_init(f);
}

static void E(struct agx3_func *f, unsigned id, unsigned n, ...)
{
   struct agx3_op ops[AGX3_MAX_OPS];
   va_list ap;
   va_start(ap, n);
   for (unsigned k = 0; k < n; k++)
      ops[k] = va_arg(ap, struct agx3_op);
   va_end(ap);
   agx3_emit(f, 0, id, n, ops);
}

static unsigned count_id(const struct agx3_func *f, unsigned id)
{
   unsigned n = 0;
   for (unsigned i = 0; i < f->blocks[0].n; i++)
      n += f->blocks[0].ins[i].id == id;
   return n;
}

/* does any live instruction write vreg v (a register destination naming it) */
static bool written(const struct agx3_func *f, unsigned v)
{
   for (unsigned i = 0; i < f->blocks[0].n; i++) {
      const struct agx3_instr *in = &f->blocks[0].ins[i];
      const struct agx3_opinfo *oi = agx3_opinfo(in->id);
      for (unsigned q = 0; oi && q < in->nops && oi->pattern[q]; q++)
         if (oi->pattern[q] == 'd' && in->ops[q].kind == OPK_DST && in->ops[q].v == v)
            return true;
   }
   return false;
}

static void pin(struct agx3_func *f, unsigned v, unsigned reg)
{
   f->pins[f->npins].v = v;
   f->pins[f->npins++].reg = reg;
}

static void set_class(struct agx3_func *f, unsigned v, unsigned cls)
{
   if (v + 1 > f->vclass_n) {
      f->vclass = realloc(f->vclass, v + 1);
      memset(f->vclass + f->vclass_n, RC_R32, v + 1 - f->vclass_n);
      f->vclass_n = v + 1;
   }
   f->vclass[v] = (uint8_t)cls;
}

static void opts_default(void)
{
   memset(&agx3_opts, 0, sizeof agx3_opts);
   agx3_opts.st_ld_gap = AGX3_ST_LD_GAP_DEFAULT;
   agx3_opts.peep = PEEP_IMM | PEEP_CSE | PEEP_IIMM | PEEP_FIMM | PEEP_COPY | PEEP_DCE;
   agx3_opts.peep_unproven = PEEP_IMM;
}

/* 1. CSE: two pinned output copies of one value stay two copies (029); a pinned ldimm is not merged with an earlier equal unpinned one, nor the other way round */
static bool t_cse_pinned(void)
{
   const char *name = "cse_pinned";
   bool ok = true;
   struct agx3_func f;
   func_new(&f);
   unsigned k = agx3_new_vreg(&f), o0 = agx3_new_vreg(&f), o1 = agx3_new_vreg(&f), a = agx3_new_vreg(&f), b = agx3_new_vreg(&f);
   E(&f, 12715, 3, OP_D(k), OP_I(0), OP_I(0x3f800000));
   E(&f, 11079, 5, OP_D(o0), OP_I(0), OP_I(0), OP_S(k), OP_I(0));
   E(&f, 11079, 5, OP_D(o1), OP_I(0), OP_I(0), OP_S(k), OP_I(0));
   E(&f, 12715, 3, OP_D(a), OP_I(0), OP_I(7));          /* unpinned */
   E(&f, 12715, 3, OP_D(b), OP_I(0), OP_I(7));          /* pinned: an ABI register that must be written */
   pin(&f, o0, 5), pin(&f, o1, 9), pin(&f, b, 12);
   E(&f, AGX3_ID_VUSE, 6, OP_S(o0), OP_I(0), OP_S(o1), OP_I(0), OP_S(b), OP_I(0));
   E(&f, 11082, 6, OP_D(agx3_new_vreg(&f)), OP_I(0), OP_S(a), OP_I(0), OP_S(a), OP_I(0));
   opts_default();
   agx3_peephole(&f);
   CHECK(written(&f, o0) && written(&f, o1), "a pinned output copy was dropped");
   CHECK(written(&f, b), "the pinned ldimm was merged into an equal unpinned one");
   agx3_func_free(&f);
   return ok;
}

/* 2. copy propagation: a copy INTO a pinned value and a copy OUT of a pinned value stay (the copy is what puts the value into / takes it out of the fixed register) */
static bool t_copy_pinned(void)
{
   const char *name = "copy_pinned";
   bool ok = true;
   struct agx3_func f;
   func_new(&f);
   unsigned in = agx3_new_vreg(&f), t = agx3_new_vreg(&f), x = agx3_new_vreg(&f), o = agx3_new_vreg(&f);
   E(&f, AGX3_ID_VFETCH, 2, OP_D(in), OP_I(0));
   pin(&f, in, 4);
   E(&f, 11079, 5, OP_D(t), OP_I(0), OP_I(0), OP_S(in), OP_I(0));    /* copy out of a pinned live-in */
   E(&f, 1020, 6, OP_D(x), OP_I(0), OP_S(t), OP_I(0), OP_S(t), OP_I(0));
   E(&f, 11079, 5, OP_D(o), OP_I(0), OP_I(0), OP_S(x), OP_I(0));      /* copy into a pinned output */
   pin(&f, o, 4);                                                       /* the output register is the input's register */
   E(&f, AGX3_ID_VUSE, 2, OP_S(o), OP_I(0));
   opts_default();
   agx3_peephole(&f);
   CHECK(written(&f, t), "the copy out of the pinned live-in was propagated");
   CHECK(written(&f, o), "the copy into the pinned output was propagated");
   agx3_func_free(&f);
   return ok;
}

/* 3. DCE: a pure instruction whose only reader is the live-out pseudo (VUSE) or a uniform-destination copy (staging window, op612) stays */
static bool t_dce_abi_readers(void)
{
   const char *name = "dce_abi_readers";
   bool ok = true;
   struct agx3_func f;
   func_new(&f);
   unsigned a = agx3_new_vreg(&f), m = agx3_new_vreg(&f), o = agx3_new_vreg(&f);
   E(&f, 12715, 3, OP_D(a), OP_I(0), OP_I(0x1234));
   E(&f, 12715, 3, OP_D(m), OP_I(0), OP_I(0x4321));
   E(&f, 612, 5, OP_U(0, 4), OP_I(0), OP_I(0), OP_S(m), OP_I(0));    /* staging copy U0/4 <- m (the coverage word of the discard frame) */
   E(&f, 14347, 3, OP_I(0), OP_U(0, 4), OP_I(0x10));
   E(&f, 11079, 5, OP_D(o), OP_I(0), OP_I(0), OP_S(a), OP_I(0));
   pin(&f, o, 6);
   E(&f, AGX3_ID_VUSE, 2, OP_S(o), OP_I(0));
   opts_default();
   agx3_peephole(&f);
   CHECK(written(&f, m), "the value staged into U0 was removed");
   CHECK(written(&f, a) || count_id(&f, 12715) == 2, "the value the pinned output copies was removed");
   CHECK(count_id(&f, 612) == 1 && count_id(&f, 14347) == 1, "the staging copy / cmsk changed");
   agx3_func_free(&f);
   return ok;
}

/* 4. CSE never merges an instruction that reads a uniform: a window written between two equal reads (staging) holds a different value at the second read */
static bool t_cse_uniform_written(void)
{
   const char *name = "cse_uniform_written";
   bool ok = true;
   struct agx3_func f;
   func_new(&f);
   unsigned r = agx3_new_vreg(&f), a = agx3_new_vreg(&f), b = agx3_new_vreg(&f), s = agx3_new_vreg(&f);
   E(&f, 12715, 3, OP_D(r), OP_I(0), OP_I(3));
   E(&f, 1020, 6, OP_D(a), OP_I(0), OP_U(0, 4), OP_I(0), OP_S(r), OP_I(0));
   E(&f, 612, 5, OP_U(0, 4), OP_I(0), OP_I(0), OP_S(r), OP_I(0));
   E(&f, 1020, 6, OP_D(b), OP_I(0), OP_U(0, 4), OP_I(0), OP_S(r), OP_I(0));
   E(&f, 1020, 6, OP_D(s), OP_I(0), OP_S(a), OP_I(0), OP_S(b), OP_I(0));
   unsigned o = agx3_new_vreg(&f);
   E(&f, 11079, 5, OP_D(o), OP_I(0), OP_I(0), OP_S(s), OP_I(0));
   pin(&f, o, 0);
   E(&f, AGX3_ID_VUSE, 2, OP_S(o), OP_I(0));
   opts_default();
   agx3_peephole(&f);
   CHECK(written(&f, a) && written(&f, b), "two reads of U0 around a write of U0 were merged");
   agx3_func_free(&f);
   return ok;
}

/* 5. CSE: values of different register classes are not merged (a 16-bit and a 32-bit result of the same instruction are different registers to the allocator) */
static bool t_cse_class(void)
{
   const char *name = "cse_class";
   bool ok = true;
   struct agx3_func f;
   func_new(&f);
   unsigned a = agx3_new_vreg(&f), b = agx3_new_vreg(&f);
   E(&f, 574, 2, OP_D(a), OP_I(0));
   E(&f, 574, 2, OP_D(b), OP_I(0));
   set_class(&f, a, RC_R32);
   set_class(&f, b, RC_H16);
   E(&f, AGX3_ID_VUSE, 4, OP_S(a), OP_I(0), OP_S(b), OP_I(0));
   opts_default();
   agx3_peephole(&f);
   CHECK(written(&f, a) && written(&f, b), "an R32 and an H16 value were merged");
   agx3_func_free(&f);
   return ok;
}

/* 6. integer immediate form + allocator: `iadd d, 0, x << 2` becomes `op11079 d, #0, #0, x, #0x200` (0 + x << 2, a valid form). The allocator took every op11079 with
 *    immediate 0 as a plain copy (operand 4 unchecked): d and x coalesced and the instruction removed as `d = d`, the shift lost. The shift must survive allocation. */
static bool t_iimm_shift_zero(void)
{
   const char *name = "iimm_shift_zero";
   bool ok = true;
   struct agx3_func f;
   func_new(&f);
   unsigned x = agx3_new_vreg(&f), z = agx3_new_vreg(&f), d = agx3_new_vreg(&f), o = agx3_new_vreg(&f);
   E(&f, AGX3_ID_VFETCH, 2, OP_D(x), OP_I(0));
   pin(&f, x, 1);
   E(&f, 574, 2, OP_D(z), OP_I(0));
   E(&f, 11082, 6, OP_D(d), OP_I(0), OP_S(z), OP_I(0), OP_S(x), OP_I(0x200));
   E(&f, 11079, 5, OP_D(o), OP_I(0), OP_I(0), OP_S(d), OP_I(0));
   pin(&f, o, 3);
   E(&f, AGX3_ID_VUSE, 2, OP_S(o), OP_I(0));
   opts_default();
   agx3_peephole(&f);
   char err[256] = "";
   bool ra = agx3_ra(&f, err, sizeof err);
   CHECK(ra, "allocation failed: %s", err);
   bool shift = false;
   for (unsigned i = 0; i < f.blocks[0].n; i++) {
      const struct agx3_instr *in = &f.blocks[0].ins[i];
      if ((in->id == 11079 || in->id == 11082) && (in->ops[in->id == 11079 ? 4 : 5].imm & 0xf00) == 0x200)
         shift = true;
   }
   CHECK(shift, "the x << 2 was removed by the allocator (taken for a copy)");
   agx3_func_free(&f);
   return ok;
}

/* 7. allocator: a copy out of a tuple member is not a copy of the tuple. `d = q.2` with q still live after it: d must not get a register of q
 *    (the copy exemption of build_ifg left out the edge between d and q, so d could take q's first register while q.0 was still to be read) */
static bool t_ra_tuple_member_copy(void)
{
   const char *name = "ra_tuple_member_copy";
   bool ok = true;
   struct agx3_func f;
   func_new(&f);
   unsigned c[4], q = agx3_new_vreg(&f), live[4];
   set_class(&f, q, RC_QUAD);
   for (unsigned k = 0; k < 4; k++) {                 /* R0..R3 taken for the whole program: the lowest free register for d is then inside q */
      live[k] = agx3_new_vreg(&f);
      pin(&f, live[k], k);
   }
   E(&f, AGX3_ID_VFETCH, 8, OP_D(live[0]), OP_I(0), OP_D(live[1]), OP_I(0), OP_D(live[2]), OP_I(0), OP_D(live[3]), OP_I(0));
   (void)c;
   E(&f, 13582, 9, OP_DT(q, 4), OP_I(0x800000), OP_I(0), (struct agx3_op){.kind = OPK_UNI, .v = 0, .imm = 8}, OP_I(0), OP_S(live[0]), OP_I(0), OP_I(0), OP_I(0));   /* vec4 device load */
   unsigned d = agx3_new_vreg(&f), e = agx3_new_vreg(&f), o = agx3_new_vreg(&f);
   E(&f, 11079, 5, OP_D(d), OP_I(0), OP_I(0), OP_SO(q, 2), OP_I(0));
   E(&f, 1020, 6, OP_D(e), OP_I(0), OP_S(d), OP_I(0), OP_SO(q, 0), OP_I(0));      /* q.0 is read after d is written */
   E(&f, 11079, 5, OP_D(o), OP_I(0), OP_I(0), OP_S(e), OP_I(0));
   pin(&f, o, 20);
   E(&f, AGX3_ID_VUSE, 10, OP_S(o), OP_I(0), OP_S(live[0]), OP_I(0), OP_S(live[1]), OP_I(0), OP_S(live[2]), OP_I(0), OP_S(live[3]), OP_I(0));
   opts_default();
   agx3_opts.peep = 0, agx3_opts.peep_unproven = 0;      /* the allocator alone */
   char err[256] = "";
   bool ra = agx3_ra(&f, err, sizeof err);
   CHECK(ra, "allocation failed: %s", err);
   for (unsigned i = 0; ra && i < f.blocks[0].n; i++) {
      const struct agx3_instr *in = &f.blocks[0].ins[i];
      if (in->id == 11079 && in->ops[3].kind == OPK_SRC && in->ops[3].off == 2) {
         unsigned rd = in->ops[0].reg, rq = in->ops[3].reg - 2;
         if (getenv("PEEP_PINS_VERBOSE"))
            printf("  q R%u, d R%u\n", rq, rd);
         CHECK(rd < rq || rd > rq + 3, "d (R%u) overlaps the live tuple q (R%u..R%u)", rd, rq, rq + 3);
      }
   }
   agx3_func_free(&f);
   return ok;
}

int main(void)
{
   bool (*t[])(void) = {t_cse_pinned, t_copy_pinned, t_dce_abi_readers, t_cse_uniform_written, t_cse_class, t_iimm_shift_zero, t_ra_tuple_member_copy};
   for (unsigned k = 0; k < sizeof t / sizeof t[0]; k++) {
      nrun++;
      if (!t[k]())
         nfail++;
   }
   printf("test_peep_pins: %d / %d pass\n", nrun - nfail, nrun);
   return nfail != 0;
}
