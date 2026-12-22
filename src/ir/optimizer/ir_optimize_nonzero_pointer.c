#include "ir_optimize_internal.h"

#include <string.h>

#define IR_NZ_MAX_DEPTH 8

static MTLC_THREAD_LOCAL int g_ir_nonzero_pointers = 0;

void ir_optimize_set_nonzero_pointers(int on) { g_ir_nonzero_pointers = on; }

int ir_optimize_nonzero_pointers(void) {
  return g_ir_nonzero_pointers;
}

static int ir_nz_named(const IROperand *op) {
  return (op->kind == IR_OPERAND_TEMP || op->kind == IR_OPERAND_SYMBOL) &&
         op->name;
}

static int ir_nz_same(const IROperand *a, const IROperand *b) {
  return a->kind == b->kind && a->name && b->name &&
         strcmp(a->name, b->name) == 0;
}

static int ir_nz_pointer_type(const char *type) {
  size_t n = type ? strlen(type) : 0;
  return n > 0 && type[n - 1] == '*';
}

static int ir_nz_local(const IRFunction *fn, const IROperand *op) {
  for (size_t i = 0; i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    if (in->op == IR_OP_DECLARE_LOCAL && ir_nz_same(&in->dest, op)) {
      return 1;
    }
  }
  return 0;
}

static int ir_nz_address_taken(const IRFunction *fn, const IROperand *op) {
  if (op->kind != IR_OPERAND_SYMBOL) {
    return 0;
  }
  if (!ir_nz_local(fn, op)) {
    return 1;
  }
  for (size_t i = 0; i < fn->parameter_count; i++) {
    if (fn->parameter_names && fn->parameter_names[i] &&
        strcmp(fn->parameter_names[i], op->name) == 0) {
      return 1;
    }
  }
  for (size_t i = 0; i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    if (in->op == IR_OP_ADDRESS_OF && ir_nz_same(&in->lhs, op)) {
      return 1;
    }
  }
  return 0;
}

static int ir_nz_writes(const IRInstruction *in, const IROperand *op) {
  return ir_nz_same(&in->dest, op);
}

static int ir_nz_value(const IRFunction *fn, size_t use, const IROperand *op,
                       int depth);

static int ir_nz_wide(const IRFunction *fn, const IROperand *op) {
  if (op->kind == IR_OPERAND_TEMP) {
    return 1;
  }
  for (size_t i = 0; i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    if (in->op == IR_OP_DECLARE_LOCAL && ir_nz_same(&in->dest, op)) {
      const char *t = in->text;
      return t && (ir_nz_pointer_type(t) || strstr(t, "32") ||
                   strstr(t, "64") || strstr(t, "size"));
    }
  }
  return 0;
}

static int ir_nz_defined_nonzero(const IRFunction *fn, size_t at,
                                 const IRInstruction *def, int depth) {
  if (def->op == IR_OP_ASSIGN) {
    if (def->lhs.kind == IR_OPERAND_INT) {
      return (def->lhs.int_value & 0xFFFFFFFFLL) != 0 &&
             ir_nz_wide(fn, &def->dest);
    }
    return ir_nz_value(fn, at, &def->lhs, depth + 1);
  }
  if (def->op == IR_OP_CAST && !def->is_float &&
      ir_nz_pointer_type(def->text)) {
    if (def->lhs.kind == IR_OPERAND_INT) {
      return (def->lhs.int_value & 0xFFFFFFFFLL) != 0;
    }
    return ir_nz_value(fn, at, &def->lhs, depth + 1);
  }
  return 0;
}

static int ir_nz_value(const IRFunction *fn, size_t use, const IROperand *op,
                       int depth) {
  if (depth > IR_NZ_MAX_DEPTH || !ir_nz_named(op) ||
      ir_nz_address_taken(fn, op)) {
    return 0;
  }
  for (size_t i = use; i-- > 0;) {
    const IRInstruction *in = &fn->instructions[i];
    if (in->op == IR_OP_LABEL || in->op == IR_OP_INLINE_ASM) {
      return 0;
    }
    if (ir_nz_writes(in, op)) {
      return ir_nz_defined_nonzero(fn, i, in, depth);
    }
  }
  return 0;
}

static int ir_nz_fold_instruction(IRFunction *fn, size_t i, int *changed) {
  IRInstruction *in = &fn->instructions[i];
  if (in->op == IR_OP_BRANCH_ZERO && ir_nz_value(fn, i, &in->lhs, 0)) {
    ir_instruction_make_nop(in);
    *changed = 1;
    return 1;
  }
  if (in->op != IR_OP_BINARY || !in->text || in->is_float ||
      in->dest.kind != IR_OPERAND_TEMP || in->rhs.kind != IR_OPERAND_INT ||
      in->rhs.int_value != 0) {
    return 1;
  }
  int eq = strcmp(in->text, "==") == 0;
  if ((!eq && strcmp(in->text, "!=") != 0) ||
      !ir_nz_value(fn, i, &in->lhs, 0)) {
    return 1;
  }
  return ir_rewrite_to_assign_int(in, eq ? 0 : 1, changed);
}

int ir_nonzero_pointer_fold(IRFunction *fn, int *changed) {
  if (!g_ir_nonzero_pointers || !fn) {
    return 1;
  }
  int local = 0;
  for (size_t i = 0; i < fn->instruction_count; i++) {
    if (!ir_nz_fold_instruction(fn, i, &local)) {
      return 0;
    }
  }
  if (local && changed) {
    *changed = 1;
  }
  return 1;
}
