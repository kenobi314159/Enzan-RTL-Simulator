/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * What NVC's analysis needs from outside the files Enzan builds of it (docs/development/nvc_integration.md).
 *
 * Three things. NVC's driver, nvc.c, defines the version string its report of an internal error
 * prints, and Enzan builds no driver. And NVC's simplifier folds locally static expressions through
 * its constant evaluator, eval.c, which lowers them and runs them on NVC's JIT interpreter; that
 * path is most of NVC and is the one Enzan does not use. These two functions are the whole of what
 * the simplifier calls of it, so replacing them is the seam: nothing is folded during analysis, the
 * tree keeps those expressions, and the VHDL adapter folds them as it translates. Last, the copy of
 * bounds.c that accepts a case choice known only at elaboration (CMakeLists.txt) asks whether one is
 * known already.
 */

#include "util.h"
#include "common.h"
#include "eval.h"
#include "tree.h"
#include "type.h"

#include <stdint.h>

const char version_string[] = PACKAGE_STRING;

bool eval_possible(tree_t t, unit_registry_t *ur, mir_context_t *mc)
{
   (void)t;
   (void)ur;
   (void)mc;
   return false;
}

tree_t eval_try_fold(jit_t *jit, tree_t expr, unit_registry_t *registry, lower_unit_t *parent,
                     void *context)
{
   (void)jit;
   (void)registry;
   (void)parent;
   (void)context;
   return expr;
}

/* Whether the index the elements of `type` start from is known. */
static bool index_known(type_t type)
{
   int64_t folded;
   if (type_is_unconstrained(type))
      return false;

   tree_t r = range_of(type, 0);
   return tree_subkind(r) != RANGE_EXPR && folded_int(tree_left(r), &folded);
}

/* Whether get_case_choice_char (common.c) can read every element of `value`, a choice of an array
   type, which ends the analysis with a fatal error or an assertion on one it cannot. */
bool enzan_choice_known(tree_t value)
{
   int64_t folded;
   switch (tree_kind(value)) {
   case T_STRING:
      return true;

   case T_AGGREGATE:
      {
         const int nassocs = tree_assocs(value);
         for (int i = 0; i < nassocs; i++) {
            tree_t a = tree_assoc(value, i);
            tree_t element = tree_value(a);
            switch (tree_subkind(a)) {
            case A_POS:
            case A_OTHERS:
               if (!folded_int(element, &folded))
                  return false;
               break;

            case A_NAMED:
               if (!index_known(tree_type(value)) || !folded_int(tree_name(a), &folded)
                   || !folded_int(element, &folded))
                  return false;
               break;

            case A_CONCAT:
               if (type_is_unconstrained(tree_type(element))
                   || !folded_length(range_of(tree_type(element), 0), &folded)
                   || !enzan_choice_known(element))
                  return false;
               break;

            case A_SLICE:
               if (!index_known(tree_type(value))
                   || !folded_int(tree_left(tree_range(a, 0)), &folded)
                   || !folded_int(tree_right(tree_range(a, 0)), &folded)
                   || !enzan_choice_known(element))
                  return false;
               break;

            default:
               return false;
            }
         }
         return true;
      }

   case T_REF:
      {
         tree_t decl = tree_ref(value);
         const tree_kind_t kind = tree_kind(decl);
         return (kind == T_CONST_DECL || kind == T_ALIAS) && tree_has_value(decl)
            && enzan_choice_known(tree_value(decl));
      }

   case T_ARRAY_SLICE:
      return tree_subkind(tree_range(value, 0)) != RANGE_EXPR
         && index_known(tree_type(tree_value(value)))
         && folded_int(tree_left(tree_range(value, 0)), &folded)
         && enzan_choice_known(tree_value(value));

   default:
      return false;
   }
}
