#include "codegen/binary/riscv_ir_internal.h"

#include <stdlib.h>

static int rv_pair_part_bytes(RvFunc *f, const RvCallPlan *plan, int k,
                              int lo, int hi) {
  const RvArgType *t = &plan->types[k];
  if (!rv_arg_address(f, plan, k, RV_P) ||
      !rv_load_bytes(f, lo, RV_P, 0, t->size < 4 ? t->size : 4,
                     t->alignment)) {
    return 0;
  }
  if (hi == RV_NO_REG) {
    return 1;
  }
  if (t->size <= 4) {
    return rv_pair_high(f, lo, hi, 1);
  }
  return rv_load_bytes(f, hi, RV_P, 4, t->size - 4, t->alignment);
}

static int rv_pair_arg_value(RvFunc *f, const RvCallPlan *plan, int k,
                             int lo, int hi) {
  const RvArgType *t = &plan->types[k];
  int is_unsigned = 0;
  int width;
  if (plan->args[k].kind == IR_OPERAND_STRING && rv_type_is_cstring(t->type)) {
    return rv_string_literal(f, &plan->args[k], 1, lo) &&
           rv_pair_high(f, lo, hi, 1);
  }
  if (t->aggregate && plan->by_address[k]) {
    return rv_pair_part_bytes(f, plan, k, lo, hi);
  }
  if (t->aggregate || t->size == RV_SLOT) {
    return rv_pair_load(f, &plan->args[k], lo, hi);
  }
  width = rv_scalar_width(t->type, f->p->word, &is_unsigned);
  return rv_pair_load(f, &plan->args[k], lo, RV_NO_REG) &&
         rv_pair_canon(f, lo, RV_NO_REG, width, is_unsigned);
}

static int rv_pair_check_args(RvFunc *f, const IRInstruction *in,
                              const RvCallPlan *plan) {
  int k;
  if (in->op == IR_OP_CALL_INDIRECT && !rv_indirect_signature_known(f, in)) {
    return rv_fail(f, "an indirect call goes through a value whose function "
                      "type is not known, so its RV32 convention cannot be "
                      "chosen");
  }
  for (k = 0; k < plan->count; k++) {
    if (!plan->types[k].type) {
      return rv_fail(f, "argument %d of a call has no known type, so its "
                        "RV32 convention cannot be chosen",
                     k + 1);
    }
  }
  return 1;
}

static int rv_pair_stack_one(RvFunc *f, const RvCallPlan *plan, int k,
                             const RiscvArgLocation *loc) {
  RiscvEmit *e = f->e;
  if (loc->kind == RISCV_ARG_SPLIT_REGISTER_STACK) {
    return rv_pair_arg_value(f, plan, k, RV_XL, RV_XH) &&
           riscv_emit_store(e, RISCV_OP_SW, RV_XH, RISCV_SP,
                            loc->stack_offset);
  }
  if (loc->kind != RISCV_ARG_ON_STACK) {
    return 1;
  }
  if (loc->by_reference) {
    return rv_slot_address(f, RV_XL, f->arg_copy + plan->copy_offset[k]) &&
           riscv_emit_store(e, RISCV_OP_SW, RV_XL, RISCV_SP,
                            loc->stack_offset);
  }
  return rv_pair_arg_value(f, plan, k, RV_XL, RV_XH) &&
         riscv_emit_store(e, RISCV_OP_SW, RV_XL, RISCV_SP, loc->stack_offset) &&
         (plan->types[k].size <= 4 ||
          riscv_emit_store(e, RISCV_OP_SW, RV_XH, RISCV_SP,
                           loc->stack_offset + 4));
}

static int rv_pair_register_one(RvFunc *f, const RvCallPlan *plan, int k,
                                const RiscvArgLocation *loc) {
  if (loc->kind == RISCV_ARG_ON_STACK) {
    return 1;
  }
  if (loc->kind == RISCV_ARG_IN_FLOAT && loc->float_bits == 64) {
    return rv_pair_arg_value(f, plan, k, RV_X, RV_Y) &&
           rv_pair_to_float(f, loc->reg, RV_X, RV_Y);
  }
  if (loc->kind == RISCV_ARG_IN_FLOAT) {
    return loc->float_bits == 32 &&
           rv_pair_arg_value(f, plan, k, RV_XL, RV_NO_REG) &&
           riscv_emit_r(f->e, RISCV_OP_FMV_W_X, loc->reg, RV_XL, 0);
  }
  if (loc->by_reference) {
    return rv_slot_address(f, loc->reg, f->arg_copy + plan->copy_offset[k]);
  }
  return rv_pair_arg_value(f, plan, k, loc->reg,
                           loc->kind == RISCV_ARG_IN_REGISTER_PAIR
                               ? loc->reg_high
                               : RV_NO_REG);
}

static int rv_pair_args(RvFunc *f, const RvCallPlan *plan, int base) {
  int k;
  for (k = 0; k < plan->count; k++) {
    if (!rv_pair_stack_one(f, plan, k, &plan->locs[base + k])) {
      return 0;
    }
  }
  for (k = 0; k < plan->count; k++) {
    if (!rv_pair_register_one(f, plan, k, &plan->locs[base + k])) {
      return 0;
    }
  }
  return 1;
}

static int rv_pair_take_result(RvFunc *f, const IRInstruction *in,
                               const RvCallPlan *plan, size_t index) {
  const RvArgType *r = &plan->result;
  int is_unsigned = 0;
  int width;
  if (plan->lead && r->size > RV_SLOT) {
    return rv_take_lead_result(f, in, plan);
  }
  if (in->dest.kind == IR_OPERAND_NONE || r->size == 0) {
    return 1;
  }
  if (plan->fresult == 64 &&
      !rv_pair_from_float(f, 10, RISCV_A0, RISCV_A1)) {
    return 0;
  }
  if (plan->fresult == 32 &&
      !riscv_emit_r(f->e, RISCV_OP_FMV_X_W, RISCV_A0, 10, 0)) {
    return 0;
  }
  if (r->aggregate && r->size > RV_SLOT) {
    return rv_slot_address(f, RV_XL, f->call_buffer[index]) &&
           rv_pair_store(f, &in->dest, RV_XL, RISCV_ZERO);
  }
  if (!r->aggregate && r->size < RV_SLOT) {
    width = rv_scalar_width(r->type, f->p->word, &is_unsigned);
    if (!rv_pair_canon(f, RISCV_A0, RISCV_A1, width, is_unsigned)) {
      return 0;
    }
  }
  return rv_pair_store(f, &in->dest, RISCV_A0, RISCV_A1);
}

int rv_pair_lower_call(RvFunc *f, const IRInstruction *in, size_t index) {
  RvCallPlan *plan;
  int base;
  int ok;
  if (rv_is_builtin_call(f->p, in)) {
    return rv_builtin(f, in);
  }
  plan = malloc(sizeof(*plan));
  if (!plan) {
    return rv_fail(f, "out of memory planning a call");
  }
  ok = rv_call_plan(f, in, plan) && rv_pair_check_args(f, in, plan);
  base = plan->sret ? 1 : 0;
  ok = ok && rv_arg_copies(f, plan, base) && rv_pair_args(f, plan, base) &&
       rv_result_pointer(f, in, plan, index) && rv_emit_transfer(f, in) &&
       rv_pair_take_result(f, in, plan, index);
  free(plan);
  return ok;
}
