// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* S5B-W2 LOOPSTW (AGX3_GG_LOOPSTW, agx3_waits.c loop_store_waits): a loop that stores to an image re-stages the store's window (U0..U7) in the next iteration; the wait pass ORs the store's
 * token (token 1 = 0x1000000) into every break test (op599 / op598) at the loop's own level, as Apple's cs_1_thread does (`op599 #0x1000000, FLAG1, #0x2`).  With the bit clear nothing changes.
 *   make -C tools/agx3c/native OUT=... test_loopstw */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx3_ir.h"

static int nfail;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s: ", name); printf(__VA_ARGS__); printf("\n"); nfail++; } } while (0)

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

static void store(struct agx3_func *f, unsigned win)
{
   E(f, 612, 5, OP_U(win, 4), OP_I(0), OP_I(0), OP_S(10), OP_I(0));                                /* stage the texel into the window */
   E(f, 11840, 10, OP_I(0), OP_I(0), OP_U(8, 8), OP_I(0), OP_I(0), OP_U(win, 32), OP_I(0x10), OP_I(0), OP_I(0), OP_I(0));
}

/* nloops: 1 = one loop with a store; 2 = an outer loop with a store whose own break test is the outer one, and an inner loop WITHOUT a store */
static void build(struct agx3_func *f, int nested)
{
   memset(f, 0, sizeof *f);
   agx3_func_init(f);
   E(f, 602, 3, OP_I(0), OP_FTRUE(), OP_I(2));
   E(f, AGX3_ID_LABEL, 1, OP_L(1));
   store(f, 0);
   if (nested) {
      E(f, 602, 3, OP_I(0), OP_FTRUE(), OP_I(2));
      E(f, AGX3_ID_LABEL, 1, OP_L(2));
      E(f, 599, 3, OP_I(0), OP_F(0), OP_I(2));            /* the inner loop's break: no store inside it */
      E(f, 478, 2, OP_I(0), OP_L(2));
   }
   E(f, 599, 3, OP_I(0), OP_F(0), OP_I(2));               /* the outer loop's own break test */
   E(f, 478, 2, OP_I(0), OP_L(1));
   E(f, 706, 1, OP_I(0));
}

static unsigned long long waitof(const struct agx3_func *f, unsigned id, unsigned k)
{
   for (unsigned b = 0; b < f->nblocks; b++)
      for (unsigned i = 0; i < f->blocks[b].n; i++)
         if (f->blocks[b].ins[i].id == id && !k--)
            return (unsigned long long)f->blocks[b].ins[i].ops[0].imm;
   return ~0ull;
}

static void run(int nested)
{
   const char *name = nested ? "nested" : "one_loop";
   struct agx3_func f;
   char err[256] = "";

   memset(&agx3_opts, 0, sizeof agx3_opts);
   agx3_opts.st_ld_gap = AGX3_ST_LD_GAP_DEFAULT;
   build(&f, nested);
   CHECK(agx3_waits(&f, err, sizeof err), "wait pass refused: %s", err);
   const unsigned long long w1 = waitof(&f, 599, 0), w2 = waitof(&f, 599, 1);
   if (!nested) {
      CHECK(w1 == 0x1000000ull, "loop break test wait 0x%llx", w1);
   } else {
      CHECK(w1 == 0ull, "the inner loop (no store) got wait 0x%llx", w1);
      CHECK(w2 == 0x1000000ull, "the outer loop break test wait 0x%llx", w2);
   }
   CHECK(agx3_validate_waits(&f, err, sizeof err), "validator: %s", err);
}

int main(void)
{
   for (int nested = 0; nested < 2; nested++)
      run(nested);
   printf("test_loopstw: %s\n", nfail ? "FAIL" : "2/2 pass");
   return nfail != 0;
}
