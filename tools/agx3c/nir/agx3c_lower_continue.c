// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agx3c S0: agx3_nir_lower_continue (design 4.1 step 2).
 *
 * In a loop body, `if (c) { A; continue; } R` becomes `if (c) { A } else { R }`, applied
 * recursively; a trailing continue is deleted. It runs BEFORE nir_lower_vars_to_ssa, on
 * variable-form NIR, so no phi has to be repaired (moving R into one arm of the if would
 * otherwise leave the loop header phis with wrong predecessors).
 *
 * Supported: every continue sits in an if arm so that moving the code that follows into the
 * other arm needs one copy of it. A shape that would need R in two arms (a continue nested in
 * an arm that also falls through) aborts: no unproven duplication is done.
 */
#include <stdio.h>
#include <stdlib.h>
#include "nir.h"
#include "nir_control_flow.h"

static bool list_has_continue(struct exec_list *list);

static bool node_has_continue(nir_cf_node *n)
{
   switch (n->type) {
   case nir_cf_node_block: {
      nir_block *b = nir_cf_node_as_block(n);
      nir_instr *last = nir_block_last_instr(b);
      return last && last->type == nir_instr_type_jump &&
             nir_instr_as_jump(last)->type == nir_jump_continue;
   }
   case nir_cf_node_if: {
      nir_if *i = nir_cf_node_as_if(n);
      return list_has_continue(&i->then_list) || list_has_continue(&i->else_list);
   }
   default: /* nested loops own their continues */
      return false;
   }
}

static bool list_has_continue(struct exec_list *list)
{
   foreach_list_typed(nir_cf_node, n, node, list)
      if (node_has_continue(n))
         return true;
   return false;
}

/* the arm's last block ends with a continue jump */
static bool list_ends_with_continue(struct exec_list *list)
{
   nir_cf_node *last = exec_node_data(nir_cf_node, exec_list_get_tail(list), node);
   return last->type == nir_cf_node_block && node_has_continue(last);
}

static bool tail_is_empty(nir_if *nif)
{
   nir_cf_node *next = nir_cf_node_next(&nif->cf_node);
   if (!next)
      return true;
   if (nir_cf_node_next(next))
      return false;
   return next->type == nir_cf_node_block && nir_block_first_instr(nir_cf_node_as_block(next)) == NULL;
}

/* `list` is in tail context: falling off its end reaches the end of the loop body. */
static bool lower_list(struct exec_list *list)
{
   bool progress = false;
   foreach_list_typed_safe(nir_cf_node, n, node, list) {
      if (n->type == nir_cf_node_loop) {
         progress |= lower_list(&nir_cf_node_as_loop(n)->body);
         continue;
      }
      if (n->type == nir_cf_node_block) {
         nir_block *b = nir_cf_node_as_block(n);
         nir_instr *last = nir_block_last_instr(b);
         if (node_has_continue(n)) {
            nir_instr_remove(last); /* the code after it in this list is dead */
            progress = true;
         }
         continue;
      }
      nir_if *nif = nir_cf_node_as_if(n);
      if (!node_has_continue(n)) {
         /* no continue inside: loops nested in the arms are still processed */
         progress |= lower_list(&nif->then_list) | lower_list(&nif->else_list);
         continue;
      }
      bool t_end = list_ends_with_continue(&nif->then_list);
      bool e_end = list_ends_with_continue(&nif->else_list);
      if (!tail_is_empty(nif)) {
         if ((t_end && e_end) || (!t_end && !e_end)) {
            /* both fall through (or both continue: R is dead). Two copies are needed unless
             * both continue. */
            if (!t_end) {
               fprintf(stderr, "agx3c_lower_continue: unsupported shape (continue nested in an "
                               "arm that also falls through, followed by code)\n");
               abort();
            }
         }
         nir_cf_list rest;
         nir_cf_extract(&rest, nir_after_cf_node(n), nir_after_cf_list(list));
         if (t_end && e_end)
            nir_cf_delete(&rest);
         else
            nir_cf_reinsert(&rest, nir_after_cf_list(t_end ? &nif->else_list : &nif->then_list));
      }
      progress |= lower_list(&nif->then_list) | lower_list(&nif->else_list);
      progress = true;
      break; /* nothing follows this if any more */
   }
   return progress;
}

static bool walk(struct exec_list *list)
{
   bool p = false;
   foreach_list_typed(nir_cf_node, n, node, list) {
      if (n->type == nir_cf_node_loop)
         p |= lower_list(&nir_cf_node_as_loop(n)->body);
      else if (n->type == nir_cf_node_if)
         p |= walk(&nir_cf_node_as_if(n)->then_list) | walk(&nir_cf_node_as_if(n)->else_list);
   }
   return p;
}

bool agx3c_lower_continue(nir_shader *shader)
{
   bool progress = false;
   nir_foreach_function_impl(impl, shader) {
      bool p = walk(&impl->body);
      progress |= nir_progress(p, impl, nir_metadata_none);
   }
   return progress;
}
