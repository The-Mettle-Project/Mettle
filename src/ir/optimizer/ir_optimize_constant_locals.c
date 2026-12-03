#include "ir_optimize_internal.h"
#include "../ir_optimize.h"

#define IR_CL_MAX_CANDIDATES 64

static int ir_cl_plain_op(IROpcode op) {
  switch (op) {
  case IR_OP_NOP:
  case IR_OP_LABEL:
  case IR_OP_JUMP:
  case IR_OP_BRANCH_ZERO:
  case IR_OP_BRANCH_EQ:
  case IR_OP_DECLARE_LOCAL:
  case IR_OP_ASSIGN:
  case IR_OP_ADDRESS_OF:
  case IR_OP_LOAD:
  case IR_OP_STORE:
  case IR_OP_BINARY:
  case IR_OP_UNARY:
  case IR_OP_CALL:
  case IR_OP_RETURN:
  case IR_OP_CAST:
    return 1;
  default:
    return 0;
  }
}

static int ir_cl_flow_op(IROpcode op) {
  return op == IR_OP_LABEL || op == IR_OP_JUMP || op == IR_OP_BRANCH_ZERO ||
         op == IR_OP_BRANCH_EQ || op == IR_OP_RETURN;
}

static int ir_cl_label_operand(const IROperand *op, const char *name) {
  return op->kind == IR_OPERAND_LABEL && op->name &&
         strcmp(op->name, name) == 0;
}

static int ir_cl_label_targeted(const IRFunction *fn, const char *name) {
  if (!name) {
    return 1;
  }
  for (size_t i = 0; i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    if ((in->op != IR_OP_LABEL && in->text && strcmp(in->text, name) == 0) ||
        ir_cl_label_operand(&in->dest, name) ||
        ir_cl_label_operand(&in->lhs, name) ||
        ir_cl_label_operand(&in->rhs, name)) {
      return 1;
    }
    for (size_t k = 0; k < in->argument_count; k++) {
      if (ir_cl_label_operand(&in->arguments[k], name)) {
        return 1;
      }
    }
  }
  return 0;
}

static size_t ir_cl_prefix_start(const IRFunction *fn) {
  const IRInstruction *first = &fn->instructions[0];
  if (first->op == IR_OP_LABEL && !ir_cl_label_targeted(fn, first->text)) {
    return 1;
  }
  return 0;
}

static int ir_cl_names(const IROperand *op, const char *name) {
  return op->kind == IR_OPERAND_SYMBOL && op->name &&
         strcmp(op->name, name) == 0;
}

static int ir_cl_integer_type(const char *type) {
  static const char *const names[] = {"int8",  "int16",  "int32",  "int64",
                                      "uint8", "uint16", "uint32", "uint64"};
  for (size_t i = 0; type && i < sizeof(names) / sizeof(names[0]); i++) {
    if (strcmp(type, names[i]) == 0) {
      return 1;
    }
  }
  return 0;
}

static int ir_cl_is_parameter(const IRFunction *fn, const char *name) {
  for (size_t k = 0; k < fn->parameter_count; k++) {
    if (fn->parameter_names && fn->parameter_names[k] &&
        strcmp(fn->parameter_names[k], name) == 0) {
      return 1;
    }
  }
  return 0;
}

static int ir_cl_reads(const IRInstruction *in, const char *name) {
  if (ir_cl_names(&in->lhs, name) || ir_cl_names(&in->rhs, name)) {
    return 1;
  }
  for (size_t k = 0; k < in->argument_count; k++) {
    if (ir_cl_names(&in->arguments[k], name)) {
      return 1;
    }
  }
  return 0;
}

static int ir_cl_single_literal(const IRFunction *fn, size_t at) {
  const char *name = fn->instructions[at].dest.name;
  int declared = 0;
  for (size_t i = 0; i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    if (in->op == IR_OP_DECLARE_LOCAL && ir_cl_names(&in->dest, name)) {
      if (i > at || !ir_cl_integer_type(in->text)) {
        return 0;
      }
      declared = 1;
      continue;
    }
    if (i != at && in->op != IR_OP_NOP && ir_cl_names(&in->dest, name)) {
      return 0;
    }
    if (in->op == IR_OP_ADDRESS_OF && ir_cl_names(&in->lhs, name)) {
      return 0;
    }
    if (i < at && ir_cl_reads(in, name)) {
      return 0;
    }
  }
  return declared;
}

static void ir_cl_replace(IROperand *op, const char *name,
                          const IROperand *value, int *changed) {
  if (!ir_cl_names(op, name)) {
    return;
  }
  ir_operand_destroy(op);
  *op = *value;
  op->name = NULL;
  *changed = 1;
}

static void ir_cl_substitute(IRFunction *fn, size_t at, int *changed) {
  const char *name = fn->instructions[at].dest.name;
  IROperand value = fn->instructions[at].lhs;
  for (size_t i = at + 1; i < fn->instruction_count; i++) {
    IRInstruction *in = &fn->instructions[i];
    if (in->op == IR_OP_ADDRESS_OF) {
      continue;
    }
    ir_cl_replace(&in->lhs, name, &value, changed);
    ir_cl_replace(&in->rhs, name, &value, changed);
    for (size_t k = 0; k < in->argument_count; k++) {
      ir_cl_replace(&in->arguments[k], name, &value, changed);
    }
  }
}

static int ir_cl_function_ok(const IRFunction *fn) {
  if (!fn || fn->is_naked || fn->instruction_count == 0) {
    return 0;
  }
  for (size_t i = 0; i < fn->instruction_count; i++) {
    if (!ir_cl_plain_op(fn->instructions[i].op)) {
      return 0;
    }
  }
  return 1;
}

int ir_constant_locals_function(IRFunction *fn, int *changed) {
  size_t seen = 0;
  if (!ir_cl_function_ok(fn)) {
    return 1;
  }
  for (size_t i = ir_cl_prefix_start(fn); i < fn->instruction_count &&
                     !ir_cl_flow_op(fn->instructions[i].op) &&
                     seen < IR_CL_MAX_CANDIDATES;
       i++) {
    const IRInstruction *in = &fn->instructions[i];
    if (in->op != IR_OP_ASSIGN || in->dest.kind != IR_OPERAND_SYMBOL ||
        !in->dest.name || in->lhs.kind != IR_OPERAND_INT ||
        ir_cl_is_parameter(fn, in->dest.name)) {
      continue;
    }
    seen++;
    if (ir_cl_single_literal(fn, i)) {
      ir_cl_substitute(fn, i, changed);
    }
  }
  return 1;
}

int ir_constant_locals_pass(IRProgram *program, int *changed) {
  for (size_t f = 0; program && f < program->function_count; f++) {
    if (!ir_constant_locals_function(program->functions[f], changed)) {
      return 0;
    }
  }
  return 1;
}
