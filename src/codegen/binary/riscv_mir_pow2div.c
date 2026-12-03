#include "codegen/binary/riscv_mir_sel.h"

#include <string.h>

static int rm_names_value(const IROperand *op, const char *name) {
  return (op->kind == IR_OPERAND_TEMP || op->kind == IR_OPERAND_SYMBOL) &&
         op->name && name && strcmp(op->name, name) == 0;
}

static int rm_ends_straight_run(const IRInstruction *in) {
  return in->op == IR_OP_LABEL || in->op == IR_OP_JUMP ||
         in->op == IR_OP_BRANCH_ZERO || in->op == IR_OP_BRANCH_EQ ||
         in->op == IR_OP_RETURN || in->op == IR_OP_CALL ||
         in->op == IR_OP_CALL_INDIRECT || in->op == IR_OP_STORE ||
         in->op == IR_OP_MEMCPY_INLINE;
}

static int rm_slot_wide(RmSel *s, const IRInstruction *in) {
  int is_unsigned = 0;
  if (!in->value_type) {
    return 1;
  }
  return !rv_type_is_aggregate(in->value_type) &&
         !rv_type_is_float(in->value_type) &&
         rv_scalar_width(in->value_type, s->word, &is_unsigned) == RV_SLOT;
}

static int rm_shift_of_one(RmSel *s, const IRInstruction *in,
                           const char *name) {
  return in->op == IR_OP_BINARY && !in->is_float && in->text &&
         rm_slot_wide(s, in) &&
         strcmp(in->text, "<<") == 0 && in->lhs.kind == IR_OPERAND_INT &&
         in->lhs.int_value == 1 && rm_names_value(&in->dest, name) &&
         (in->rhs.kind == IR_OPERAND_TEMP ||
          in->rhs.kind == IR_OPERAND_SYMBOL) &&
         in->rhs.name && !rm_names_value(&in->rhs, name);
}

static int rm_defines(const IRInstruction *in, const char *name) {
  return in->op != IR_OP_DECLARE_LOCAL && in->op != IR_OP_STORE &&
         rm_names_value(&in->dest, name);
}

static const IRInstruction *rm_power_def(RmSel *s, const IRFunction *fn,
                                         size_t use, const char *name) {
  size_t i = use;
  while (i-- > 0) {
    const IRInstruction *in = &fn->instructions[i];
    if (rm_ends_straight_run(in)) {
      return NULL;
    }
    if (rm_defines(in, name)) {
      return rm_shift_of_one(s, in, name) ? in : NULL;
    }
  }
  return NULL;
}

static int rm_amount_kept(const IRFunction *fn, const IRInstruction *def,
                          size_t use) {
  size_t i;
  size_t from = (size_t)(def - fn->instructions) + 1;
  for (i = from; i < use; i++) {
    if (rm_defines(&fn->instructions[i], def->rhs.name)) {
      return 0;
    }
  }
  return 1;
}

const IROperand *rm_power_divisor(RmSel *s, const IRInstruction *in) {
  const IRFunction *fn = s->f.fn;
  const IRInstruction *def;
  size_t use;
  if (!fn || in < fn->instructions ||
      in >= fn->instructions + fn->instruction_count || in->is_float ||
      !in->is_unsigned || !in->text || in->text[1] != '\0' ||
      (in->text[0] != '/' && in->text[0] != '%') || !rm_slot_wide(s, in) ||
      (in->rhs.kind != IR_OPERAND_TEMP && in->rhs.kind != IR_OPERAND_SYMBOL)) {
    return NULL;
  }
  use = (size_t)(in - fn->instructions);
  def = rm_power_def(s, fn, use, in->rhs.name);
  return def && rm_amount_kept(fn, def, use) ? &def->rhs : NULL;
}
