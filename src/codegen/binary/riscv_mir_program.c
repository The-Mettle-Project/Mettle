#include "codegen/binary/riscv_facts.h"
#include "codegen/binary/riscv_mir_opt.h"
#include "codegen/binary/riscv_mir_prog.h"
#include "codegen/binary/riscv_profile.h"
#include "codegen/binary/riscv_verify.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  size_t fn;
  size_t at;
} RmVisit;

static int rm_callee_index(const RvProgram *p, const IRInstruction *in,
                           size_t *index) {
  RvFnInfo *info;
  if (in->op != IR_OP_CALL || !in->text) {
    return 0;
  }
  info = rv_find_fn(p, in->text);
  if (!info || !info->reachable) {
    return 0;
  }
  *index = (size_t)(info - p->fns);
  return 1;
}

static int rm_next_callee(const RvProgram *p, RmVisit *v, size_t *callee) {
  const IRFunction *fn = p->fns[v->fn].fn;
  while (v->at < fn->instruction_count) {
    if (rm_callee_index(p, &fn->instructions[v->at++], callee)) {
      return 1;
    }
  }
  return 0;
}

static size_t rm_post_order(const RvProgram *p, size_t root, char *seen,
                            RmVisit *stack, size_t *order, size_t n) {
  size_t depth = 0;
  seen[root] = 1;
  stack[depth].fn = root;
  stack[depth++].at = 0;
  while (depth > 0) {
    RmVisit *top = &stack[depth - 1];
    size_t callee;
    if (rm_next_callee(p, top, &callee)) {
      if (!seen[callee]) {
        seen[callee] = 1;
        stack[depth].fn = callee;
        stack[depth++].at = 0;
      }
      continue;
    }
    order[n++] = top->fn;
    depth--;
  }
  return n;
}

static size_t rm_callee_first(const RvProgram *p, size_t *order) {
  char *seen = calloc(p->fn_count + 1, 1);
  RmVisit *stack = malloc((p->fn_count + 1) * sizeof(*stack));
  size_t n = 0;
  size_t i;
  for (i = 0; seen && stack && i < p->fn_count; i++) {
    if (p->fns[i].reachable && p->fns[i].label >= 0 && !seen[i]) {
      n = rm_post_order(p, i, seen, stack, order, n);
    }
  }
  free(seen);
  free(stack);
  return n;
}

RmProgram *rm_program(const RvProgram *p) {
  return (RmProgram *)p->mir_program;
}

static int rm_prepare_one(RvProgram *p, RmProgram *prog, RvFnInfo *info) {
  int r = rv_mir_lower_function(p, info);
  if (r < 0) {
    prog->fns[info - p->fns].state = RM_PREP_DECLINED;
  }
  return r != 0;
}

static int rm_prepare_all(RvProgram *p, RmProgram *prog, const size_t *order,
                          size_t n) {
  size_t k;
  int ok = 1;
  p->mir_dry = 1;
  for (k = 0; ok && k < n; k++) {
    RvFnInfo *info = &p->fns[order[k]];
    if (info->fn->is_interrupt && !p->object &&
        (k == 0 || !p->fns[order[k - 1]].fn->is_interrupt)) {
      rm_handler_free_plan(p, prog);
    }
    if (!info->is_alt) {
      RvFnInfo *form = info;
      ok = rm_prepare_one(p, prog, info);
      while (ok && form->alt) {
        form = &p->fns[form->alt - 1];
        ok = rm_prepare_one(p, prog, form);
      }
      rm_alternatives_merge(p, prog, info);
    }
  }
  p->mir_dry = 0;
  return ok;
}

static void rm_prepared_clear(RmProgram *prog) {
  size_t i;
  for (i = 0; i < prog->count; i++) {
    rm_free(&prog->fns[i].m);
    free(prog->fns[i].sites);
    memset(&prog->fns[i], 0, sizeof(prog->fns[i]));
  }
}

static void rm_plain_winners(RmProgram *prog) {
  size_t i;
  prog->plain_winner = malloc((prog->count + 1) * sizeof(int));
  for (i = 0; prog->plain_winner && i < prog->count; i++) {
    prog->plain_winner[i] = prog->fns[i].state == RM_PREP_READY
                                ? prog->fns[i].winner
                                : -1;
  }
}

static int rm_has_alternatives(const RvProgram *p) {
  size_t i;
  for (i = 0; i < p->fn_count; i++) {
    if (p->fns[i].is_alt) {
      return 1;
    }
  }
  return 0;
}

static size_t *rm_plain_choice(RvProgram *p, RmProgram *prog,
                               const size_t *order, size_t n) {
  size_t count = p->fn_count + 1;
  RvFnInfo *held;
  uint64_t *single;
  size_t *plain = NULL;
  int report = p->mir_report;
  unsigned handler_free = p->handler_free;
  int candidates = !rm_pass_skipped("plain-candidate");
  if (!riscv_profile_wanted() || (!candidates && !rm_has_alternatives(p))) {
    return NULL;
  }
  held = malloc(count * sizeof(*held));
  single = malloc(count * sizeof(*single));
  if (held && single) {
    memcpy(held, p->fns, p->fn_count * sizeof(*held));
    if (prog->param_single) {
      memcpy(single, prog->param_single, count * sizeof(*single));
    }
    p->mir_report = 0;
    rv_facts_mute(1);
    rm_profile_ignore(1);
    plain = rm_prepare_all(p, prog, order, n)
                ? rm_alternatives_decide(p, prog)
                : NULL;
    if (candidates) {
      rm_plain_winners(prog);
    }
    rm_profile_ignore(0);
    rv_facts_mute(0);
    p->mir_report = report;
    p->handler_free = handler_free;
    rm_prepared_clear(prog);
    memcpy(p->fns, held, p->fn_count * sizeof(*held));
    if (prog->param_single) {
      memcpy(prog->param_single, single, count * sizeof(*single));
    }
  }
  free(held);
  free(single);
  return plain;
}

int rv_mir_prepare(RvProgram *p) {
  RmProgram *prog;
  size_t *order;
  size_t *plain;
  size_t n;
  int ok;
  if (p->mir_baseline) {
    return 1;
  }
  prog = calloc(1, sizeof(*prog));
  order = malloc((p->fn_count + 1) * sizeof(*order));
  if (!prog || !order ||
      !(prog->fns = calloc(p->fn_count + 1, sizeof(*prog->fns)))) {
    free(prog);
    free(order);
    return 0;
  }
  prog->count = p->fn_count;
  p->mir_program = prog;
  rv_naked_effects(p);
  rm_float_reach(p);
  if (!rm_conventions_plan(p, prog)) {
    free(order);
    return 0;
  }
  rm_alternatives_link(p, prog);
  n = rm_callee_first(p, order);
  rm_handlers_last(p, order, n);
  rm_roots_program(p, prog);
  rm_ranges_program(p, prog, order, n);
  plain = rm_plain_choice(p, prog, order, n);
  ok = rm_prepare_all(p, prog, order, n);
  free(order);
  ok = ok && rm_alternatives_choose(p, prog, plain) &&
       rm_prune_unreached(p, prog) && rm_saves_decide(p, prog) &&
       rm_fold_identical(p, prog) && rm_outline(p, prog);
  free(plain);
  return ok;
}

int rm_program_stash(RvProgram *p, RvFnInfo *info, RmFunc *m,
                     const RmFrame *fr, int winner) {
  RmProgram *prog = rm_program(p);
  RmPrepared *slot;
  if (!prog) {
    return 0;
  }
  slot = &prog->fns[info - p->fns];
  slot->state = RM_PREP_READY;
  slot->m = *m;
  slot->fr = *fr;
  slot->form = info->fn->name;
  slot->winner = winner;
  memset(m, 0, sizeof(*m));
  return 1;
}

uint32_t rm_call_clobbers(const RvProgram *p, const char *callee) {
  uint32_t full = rm_caller_saved_mask() | (1u << RISCV_RA);
  RvFnInfo *info = callee ? rv_find_fn(p, callee) : NULL;
  if (info && info->asm_state == 1 && info->fn->is_naked) {
    return (info->asm_writes & rm_caller_saved_mask()) | (1u << RISCV_RA);
  }
  if (!info || !info->mir_done) {
    return full;
  }
  return (info->mir_writes & rm_caller_saved_mask()) | (1u << RISCV_RA);
}

static int rm_calls_hold(RvProgram *p, RvFnInfo *info, const RmFunc *m) {
  int i;
  for (i = 0; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    RvFnInfo *callee;
    uint32_t need;
    if (in->kind != RM_CALL || (in->flags & (RM_F_ROUTINE | RM_F_ASM)) ||
        !in->sym || in->rs1 != RM_NONE) {
      continue;
    }
    callee = rv_find_fn(p, in->sym);
    if (!callee || !callee->mir_done) {
      continue;
    }
    need = callee->mir_noreturn && in->def_mask == 0
               ? 0
               : (callee->mir_writes_real & rm_caller_saved_mask()) |
                     (1u << RISCV_RA);
    if (need & ~in->def_mask) {
      riscv_fail(p->e,
                 "'%s': the allocation check failed: the call to '%s' "
                 "assumes it keeps registers %08x that it writes",
                 info->fn->name, in->sym, (unsigned)(need & ~in->def_mask));
      return 0;
    }
  }
  return 1;
}

int rm_program_replay(RvProgram *p, RvFnInfo *info) {
  RmProgram *prog = rm_program(p);
  RmPrepared *slot;
  int ok;
  if (!prog || p->mir_dry || info < p->fns || info >= p->fns + prog->count) {
    return RM_NOT_PREPARED;
  }
  slot = &prog->fns[info - p->fns];
  if (slot->state == RM_PREP_DECLINED) {
    return -1;
  }
  if (slot->state == RM_PREP_ALIAS) {
    rm_free(&slot->m);
    return 1;
  }
  if (slot->state != RM_PREP_READY) {
    return RM_NOT_PREPARED;
  }
  {
    long long chosen = slot->winner;
    rv_fact(p->mir_report > 0, RV_FACT_FINAL, info->fn->name, slot->form,
            &chosen, 1, "riscv-final %s %s %d\n", info->fn->name,
            slot->form ? slot->form : info->fn->name, slot->winner);
  }
  rm_verify_function(info->fn->name);
  if (!rm_verify(&slot->m, "replay",
                 RM_V_DEFS | RM_V_ISA | RM_V_FLOATS | RM_V_COLORS |
                     RM_V_PLACED)) {
    riscv_fail(p->e, "%s", rm_verify_reason());
    rm_free(&slot->m);
    slot->state = RM_PREP_NONE;
    return 0;
  }
  ok = (!p->mir_check || rm_calls_hold(p, info, &slot->m)) &&
       rm_fold_bind(p, prog, (size_t)(info - p->fns)) &&
       rm_emit(p, info, &slot->m, &slot->fr, p->e, 0);
  rm_free(&slot->m);
  slot->state = RM_PREP_NONE;
  return ok;
}

static void rm_keep_constants(RvProgram *p) {
  size_t i;
  int k;
  for (i = 0; i < p->fn_count; i++) {
    RvFnInfo *info = &p->fns[i];
    info->debug_known = 0;
    info->debug_dead = 0;
    for (k = 0; info->fn && k < 64; k++) {
      if (rm_param_dead(p, info->fn->name, k)) {
        info->debug_dead |= (uint64_t)1 << k;
      }
    }
    for (k = 0; info->fn && k < 8; k++) {
      int64_t value;
      if (rm_param_constant(p, info->fn->name, k, &value)) {
        info->debug_known |= (unsigned char)(1u << k);
        info->debug_value[k] = value;
      }
    }
  }
}

void rv_mir_release(RvProgram *p) {
  RmProgram *prog = rm_program(p);
  size_t i;
  if (!prog) {
    return;
  }
  (void)rm_outline_emit(p, prog);
  (void)rm_saves_emit(p, prog);
  rm_keep_constants(p);
  for (i = 0; i < prog->count; i++) {
    rm_free(&prog->fns[i].m);
  }
  rm_outline_free(prog);
  free(prog->fns);
  rm_conventions_free(prog);
  rm_ranges_program_free(prog);
  rm_roots_free(prog);
  free(prog->plain_winner);
  free(prog);
  rv_naked_release(p);
  p->mir_program = NULL;
}
