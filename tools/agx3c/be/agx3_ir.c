// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <stdlib.h>
#include <string.h>
#include "agx3_ir.h"

void agx3_func_init(struct agx3_func *f)
{
   memset(f, 0, sizeof(*f));
   agx3_new_block(f);
}

void agx3_func_free(struct agx3_func *f)
{
   for (unsigned b = 0; b < f->nblocks; b++)
      free(f->blocks[b].ins);
   free(f->blocks);
   free(f->reg);
   free(f->vclass);
   free(f->vhalf);
   memset(f, 0, sizeof(*f));
}

unsigned agx3_new_block(struct agx3_func *f)
{
   f->blocks = realloc(f->blocks, (f->nblocks + 1) * sizeof(*f->blocks));
   memset(&f->blocks[f->nblocks], 0, sizeof(*f->blocks));
   return f->nblocks++;
}

unsigned agx3_new_vreg(struct agx3_func *f) { return f->nvregs++; }

struct agx3_instr *agx3_emit(struct agx3_func *f, unsigned block, unsigned id, unsigned nops,
                             const struct agx3_op *ops)
{
   struct agx3_block *b = &f->blocks[block];
   if (b->n == b->cap) {
      b->cap = b->cap ? 2 * b->cap : 16;
      b->ins = realloc(b->ins, b->cap * sizeof(*b->ins));
   }
   struct agx3_instr *i = &b->ins[b->n++];
   memset(i, 0, sizeof(*i));
   i->id = id;
   i->nops = nops;
   memcpy(i->ops, ops, nops * sizeof(*ops));
   return i;
}

void agx3_foreach_reg(struct agx3_instr *i, agx3_reg_cb cb, void *ctx)
{
   const struct agx3_opinfo *oi = agx3_opinfo(i->id);
   if (!oi)
      return;
   for (unsigned k = 0; k < i->nops && oi->pattern[k]; k++) {
      char c = oi->pattern[k];
      if (c == 'd')
         cb(i, k, true, false, ctx);
      else if (c == 's' && i->ops[k].kind != OPK_UNI)      /* S6: a uniform window as a source operand (kernel arguments) is no register */
         cb(i, k, false, false, ctx);
      else if (c == 'S')
         cb(i, k, false, true, ctx);
      else if (c == 'B' && i->ops[k].kind == OPK_SRC && i->ops[k].ntup == 2)      /* GG6F: a register-pair base (load_global / store_global) */
         cb(i, k, false, false, ctx);
   }
}

unsigned agx3_mod_index(const struct agx3_instr *i, unsigned opi, bool is_data)
{
   (void)i;
   return is_data ? agx3_flags_index(i) : opi + 1;
}

/* the index register of a memory access (device load / store / atomic, threadgroup load / store): the first 's' operand after the control word */
bool agx3_is_mem_index(const struct agx3_instr *i, unsigned opi)
{
   const struct agx3_opinfo *oi = agx3_opinfo(i->id);
   if (!oi || oi->pattern[opi] != 's')
      return false;
   if (strchr(oi->pattern, 'B'))
      return true;
   return i->id == 13237 || i->id == 13249 || i->id == 13273 || i->id == 14209 || i->id == 13231 || i->id == 14203;
}
