#include "codegen/binary/riscv_mir_prog.h"

#include "codegen/binary/riscv_mir_opt.h"

#include <stdlib.h>
#include <string.h>

#define RM_MAX_DEAD_PARAMS 64
#define RM_CONST_PARAMS 8

static int rm_fn_index(const RvProgram *p, const char *name) {
  RvFnInfo *info = name ? rv_find_fn(p, name) : NULL;
  return info ? (int)(info - p->fns) : -1;
}

static void rm_mark_taken(RvProgram *p, void *work, const char *name) {
  unsigned char *taken = (unsigned char *)work;
  int k = rm_fn_index(p, name);
  if (k >= 0) {
    taken[k] = 1;
  }
}

static void rm_taken_operand(RvProgram *p, unsigned char *taken,
                             const IROperand *op) {
  if (op->kind == IR_OPERAND_SYMBOL) {
    rm_mark_taken(p, taken, op->name);
  }
}

static void rm_taken_in(RvProgram *p, unsigned char *taken,
                        const IRFunction *fn) {
  size_t i;
  size_t k;
  for (i = 0; i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    if (in->op == IR_OP_INLINE_ASM) {
      (void)rv_mark_asm_names(p, in->text, rm_mark_taken, taken);
    }
    rm_taken_operand(p, taken, &in->dest);
    rm_taken_operand(p, taken, &in->lhs);
    rm_taken_operand(p, taken, &in->rhs);
    for (k = 0; k < in->argument_count; k++) {
      rm_taken_operand(p, taken, &in->arguments[k]);
    }
  }
}

static void rm_taken_globals(RvProgram *p, unsigned char *taken) {
  size_t i;
  size_t k;
  for (i = 0; i < p->global_count; i++) {
    const IRModuleSymbol *g = p->globals[i].symbol;
    rm_mark_taken(p, taken, g->init_symbol_ref);
    for (k = 0; k < g->init_reloc_count; k++) {
      rm_mark_taken(p, taken, g->init_relocs[k].symbol);
    }
  }
}

static int rm_is_internal(const RvProgram *p, size_t i,
                          const unsigned char *taken) {
  const RvFnInfo *info = &p->fns[i];
  const IRFunction *fn = info->fn;
  if (!info->reachable || taken[i] || fn->is_exported || fn->is_naked ||
      fn->is_interrupt) {
    return 0;
  }
  if (info->symbol && (info->symbol->is_exported || info->symbol->is_extern)) {
    return 0;
  }
  return strcmp(fn->name, "main") != 0 && strcmp(fn->name, "_start") != 0;
}

static int rm_names(const IROperand *op, const char *name) {
  return (op->kind == IR_OPERAND_TEMP || op->kind == IR_OPERAND_SYMBOL) &&
         op->name && strcmp(op->name, name) == 0;
}

static int rm_reads(const IRInstruction *in, const char *name, int dest_too) {
  size_t k;
  if (rm_names(&in->lhs, name) || rm_names(&in->rhs, name) ||
      (dest_too && rm_names(&in->dest, name))) {
    return 1;
  }
  for (k = 0; k < in->argument_count; k++) {
    if (rm_names(&in->arguments[k], name)) {
      return 1;
    }
  }
  return 0;
}

static int rm_param_read(const IRFunction *fn, const char *name) {
  size_t i;
  for (i = 0; i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    int dest_read = in->op == IR_OP_STORE || in->op == IR_OP_MEMCPY_INLINE ||
                    in->op == IR_OP_INLINE_ASM;
    if (rm_reads(in, name, dest_read)) {
      return 1;
    }
  }
  return 0;
}

static int rm_has_asm(const IRFunction *fn) {
  size_t i;
  for (i = 0; i < fn->instruction_count; i++) {
    if (fn->instructions[i].op == IR_OP_INLINE_ASM ||
        fn->instructions[i].op == IR_OP_ASM_RESULT) {
      return 1;
    }
  }
  return 0;
}

static uint64_t rm_dead_params(const RvProgram *p, size_t i) {
  const IRFunction *fn = p->fns[i].fn;
  uint64_t dead = 0;
  size_t k;
  if (rm_has_asm(fn)) {
    return 0;
  }
  for (k = 0; k < fn->parameter_count && k < RM_MAX_DEAD_PARAMS; k++) {
    if (!rm_param_read(fn, fn->parameter_names[k])) {
      dead |= (uint64_t)1 << k;
    }
  }
  return dead;
}

static int rm_dest_read(const IRFunction *fn, size_t at) {
  const IROperand *dest = &fn->instructions[at].dest;
  size_t i;
  if (dest->kind == IR_OPERAND_NONE) {
    return 0;
  }
  if (!dest->name) {
    return 1;
  }
  for (i = 0; i < fn->instruction_count; i++) {
    if (i != at && rm_reads(&fn->instructions[i], dest->name, 1)) {
      return 1;
    }
  }
  return 0;
}

static void rm_results_read(RvProgram *p, unsigned char *dead) {
  size_t f;
  size_t i;
  for (f = 0; f < p->fn_count; f++) {
    const IRFunction *fn = p->fns[f].fn;
    if (!p->fns[f].reachable) {
      continue;
    }
    for (i = 0; i < fn->instruction_count; i++) {
      const IRInstruction *in = &fn->instructions[i];
      int callee = in->op == IR_OP_CALL ? rm_fn_index(p, in->text) : -1;
      if (callee >= 0 && dead[callee] && rm_dest_read(fn, i)) {
        dead[callee] = 0;
      }
    }
  }
}

static void rm_const_site(RmProgram *prog, unsigned char *seen,
                          unsigned char *mixed, int callee,
                          const IRFunction *fn, size_t at, size_t count) {
  const IRInstruction *in = &fn->instructions[at];
  size_t k;
  for (k = 0; k < RM_CONST_PARAMS; k++) {
    unsigned char bit = (unsigned char)(1u << k);
    int64_t *slot = &prog->param_const[(size_t)callee * RM_CONST_PARAMS + k];
    const IROperand *arg = k < in->argument_count ? &in->arguments[k] : NULL;
    int64_t value = 0;
    if (k >= count) {
      break;
    }
    if ((mixed[callee] & bit) || in->argument_count != count ||
        !rm_ir_arg_constant(fn, at, arg, &value)) {
      mixed[callee] |= bit;
    } else if (!(seen[callee] & bit)) {
      seen[callee] |= bit;
      *slot = value;
    } else if (*slot != value) {
      mixed[callee] |= bit;
    }
  }
}

static int rm_const_params(RvProgram *p, RmProgram *prog) {
  unsigned char *mixed = calloc(p->fn_count + 1, 1);
  size_t f;
  size_t i;
  prog->param_const_known = calloc(p->fn_count + 1, 1);
  prog->param_const =
      calloc((p->fn_count + 1) * RM_CONST_PARAMS, sizeof(int64_t));
  if (!mixed || !prog->param_const_known || !prog->param_const) {
    free(mixed);
    return 0;
  }
  for (f = 0; !rm_pass_skipped("constants") && f < p->fn_count; f++) {
    const IRFunction *fn = p->fns[f].fn;
    for (i = 0; p->fns[f].reachable && fn && i < fn->instruction_count; i++) {
      const IRInstruction *in = &fn->instructions[i];
      int callee = in->op == IR_OP_CALL ? rm_fn_index(p, in->text) : -1;
      if (callee >= 0 && prog->internal[callee] && p->fns[callee].fn) {
        rm_const_site(prog, prog->param_const_known, mixed, callee, fn, i,
                      p->fns[callee].fn->parameter_count);
      }
    }
  }
  for (f = 0; f < p->fn_count; f++) {
    prog->param_const_known[f] &= (unsigned char)~mixed[f];
    if (!prog->internal[f] || rm_has_asm(p->fns[f].fn)) {
      prog->param_const_known[f] = 0;
    }
  }
  free(mixed);
  return 1;
}

void rm_param_constants_copy(RmProgram *prog, size_t to, size_t from) {
  if (prog->param_const_known) {
    prog->param_const_known[to] = prog->param_const_known[from];
    memcpy(&prog->param_const[to * RM_CONST_PARAMS],
           &prog->param_const[from * RM_CONST_PARAMS],
           RM_CONST_PARAMS * sizeof(int64_t));
  }
}

int rm_param_constant(const RvProgram *p, const char *name, int k,
                      int64_t *value) {
  RmProgram *prog = rm_program(p);
  int i = rm_fn_index(p, name);
  if (!prog || !prog->param_const_known || i < 0 || k < 0 ||
      k >= RM_CONST_PARAMS || !prog->internal[i] ||
      !((prog->param_const_known[i] >> k) & 1u)) {
    return 0;
  }
  *value = prog->param_const[(size_t)i * RM_CONST_PARAMS + (size_t)k];
  return 1;
}

int rm_conventions_plan(RvProgram *p, RmProgram *prog) {
  unsigned char *taken = calloc(p->fn_count + 1, 1);
  size_t i;
  prog->internal = calloc(p->fn_count + 1, 1);
  prog->param_dead = calloc(p->fn_count + 1, sizeof(uint64_t));
  prog->result_dead = calloc(p->fn_count + 1, 1);
  if (!taken || !prog->internal || !prog->param_dead || !prog->result_dead) {
    free(taken);
    return 0;
  }
  for (i = 0; i < p->fn_count; i++) {
    if (p->fns[i].reachable) {
      rm_taken_in(p, taken, p->fns[i].fn);
    }
  }
  rm_taken_globals(p, taken);
  for (i = 0; i < p->fn_count; i++) {
    prog->internal[i] = (unsigned char)rm_is_internal(p, i, taken);
    if (prog->internal[i]) {
      prog->param_dead[i] = rm_dead_params(p, i);
      prog->result_dead[i] = 1;
    }
  }
  rm_results_read(p, prog->result_dead);
  free(taken);
  return rm_const_params(p, prog);
}

void rm_conventions_free(RmProgram *prog) {
  free(prog->internal);
  free(prog->param_dead);
  free(prog->result_dead);
  free(prog->param_const_known);
  free(prog->param_const);
}

int rm_param_dead(const RvProgram *p, const char *callee, int k) {
  RmProgram *prog = rm_program(p);
  int i = rm_fn_index(p, callee);
  if (!prog || !prog->param_dead || i < 0 || k < 0 ||
      k >= RM_MAX_DEAD_PARAMS) {
    return 0;
  }
  return prog->internal[i] && ((prog->param_dead[i] >> k) & 1u);
}

int rm_result_dead(const RvProgram *p, const RvFnInfo *info) {
  RmProgram *prog = rm_program(p);
  if (!prog || !prog->result_dead) {
    return 0;
  }
  return prog->internal[info - p->fns] && prog->result_dead[info - p->fns];
}
