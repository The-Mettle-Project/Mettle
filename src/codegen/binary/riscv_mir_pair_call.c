#include "codegen/binary/riscv_mir_sel.h"

#include <stdlib.h>
#include <string.h>

#define RM_PAIR_REG_ARGS 16

typedef struct {
  int reg[RM_PAIR_REG_ARGS];
  int value[RM_PAIR_REG_ARGS];
  int count;
  int freg[RM_PAIR_REG_ARGS];
  int fvalue[RM_PAIR_REG_ARGS];
  int fhigh[RM_PAIR_REG_ARGS];
  int fcount;
} RmPairMoves;

static int rm_pair_note(RmSel *s, RmPairMoves *mv, int reg, int value) {
  if (mv->count >= RM_PAIR_REG_ARGS || reg < 0 || value == RM_NONE) {
    return rm_decline(s, "an argument register is out of range");
  }
  mv->reg[mv->count] = reg;
  mv->value[mv->count] = value;
  mv->count++;
  return 1;
}

static int rm_pair_part_bytes(RmSel *s, const RvCallPlan *plan, int k,
                              RmPair *out) {
  const RvArgType *t = &plan->types[k];
  int addr;
  int lo = rm_new(s);
  int hi;
  if (!rm_arg_address(s, plan, k, &addr) ||
      !rm_load_bytes(s, lo, addr, 0, t->size < 4 ? t->size : 4,
                     t->alignment)) {
    return 0;
  }
  if (t->size <= 4) {
    *out = rm_pair_implied(lo, RM_UPPER_ZERO);
    return 1;
  }
  hi = rm_new(s);
  *out = rm_pair_implied(lo, RM_UPPER_ANY);
  out->kind = RM_HI_REG;
  out->hi = hi;
  return rm_load_bytes(s, hi, addr, 4, t->size - 4, t->alignment);
}

static int rm_pair_arg_value(RmSel *s, const RvCallPlan *plan, int k,
                             RmPair *out) {
  const RvArgType *t = &plan->types[k];
  int is_unsigned = 0;
  int width;
  RmPair v;
  int lo;
  if (plan->args[k].kind == IR_OPERAND_STRING && rv_type_is_cstring(t->type)) {
    lo = rm_new(s);
    *out = rm_pair_implied(lo, RM_UPPER_ZERO);
    return rm_string(s, &plan->args[k], 1, lo);
  }
  if (t->aggregate && plan->by_address[k]) {
    return rm_pair_part_bytes(s, plan, k, out);
  }
  if (t->aggregate || t->size == RV_SLOT) {
    return rm_pair_use(s, &plan->args[k], out);
  }
  width = rv_scalar_width(t->type, s->word, &is_unsigned);
  return rm_pair_use(s, &plan->args[k], &v) &&
         rm_pair_canon(s, v.lo, width, is_unsigned, out);
}

static int rm_pair_check_args(RmSel *s, const IRInstruction *in,
                              const RvCallPlan *plan) {
  int k;
  if (in->op == IR_OP_CALL_INDIRECT &&
      !rv_indirect_signature_known(&s->f, in)) {
    return rm_decline(s, "an indirect call goes through a value whose "
                         "function type is not known, so its RV32 convention "
                         "cannot be chosen");
  }
  for (k = 0; k < plan->count; k++) {
    if (!plan->types[k].type) {
      return rm_decline(s, "argument %d of a call has no known type, so its "
                           "RV32 convention cannot be chosen",
                        k + 1);
    }
  }
  return 1;
}

static int rm_pair_stack_word(RmSel *s, int value, int offset) {
  return value != RM_NONE &&
         rm_e_store(s, RISCV_OP_SW, value, RISCV_SP, offset);
}

static int rm_pair_stack_one(RmSel *s, const RvCallPlan *plan, int k,
                             const RiscvArgLocation *loc) {
  RmPair v;
  int addr;
  if (loc->kind == RISCV_ARG_SPLIT_REGISTER_STACK) {
    return rm_pair_arg_value(s, plan, k, &v) &&
           rm_pair_stack_word(s, rm_pair_hi(s, &v), loc->stack_offset);
  }
  if (loc->kind != RISCV_ARG_ON_STACK) {
    return 1;
  }
  if (loc->by_reference) {
    addr = rm_new(s);
    return rm_e_frame(s, addr, s->arg_copy, plan->copy_offset[k]) &&
           rm_pair_stack_word(s, addr, loc->stack_offset);
  }
  return rm_pair_arg_value(s, plan, k, &v) &&
         rm_pair_stack_word(s, v.lo, loc->stack_offset) &&
         (plan->types[k].size <= 4 ||
          rm_pair_stack_word(s, rm_pair_hi(s, &v), loc->stack_offset + 4));
}

static int rm_pair_register_one(RmSel *s, const RvCallPlan *plan, int k,
                                const RiscvArgLocation *loc,
                                RmPairMoves *mv) {
  RmPair v;
  int addr;
  if (loc->kind == RISCV_ARG_ON_STACK) {
    return 1;
  }
  if (loc->kind == RISCV_ARG_IN_FLOAT) {
    if (mv->fcount >= RM_PAIR_REG_ARGS ||
        (loc->float_bits != 32 && loc->float_bits != 64)) {
      return rm_decline(s, "an argument register is out of range");
    }
    if (!rm_pair_arg_value(s, plan, k, &v)) {
      return 0;
    }
    mv->freg[mv->fcount] = loc->reg;
    mv->fvalue[mv->fcount] = v.lo;
    mv->fhigh[mv->fcount] = RM_NONE;
    if (loc->float_bits == 64) {
      mv->fhigh[mv->fcount] = rm_pair_hi(s, &v);
      if (mv->fhigh[mv->fcount] == RM_NONE) {
        return rm_decline(s, "a float64 argument has no high word");
      }
    }
    mv->fcount++;
    return 1;
  }
  if (loc->by_reference) {
    addr = rm_new(s);
    return rm_e_frame(s, addr, s->arg_copy, plan->copy_offset[k]) &&
           rm_pair_note(s, mv, loc->reg, addr);
  }
  if (!rm_pair_arg_value(s, plan, k, &v) ||
      !rm_pair_note(s, mv, loc->reg, v.lo)) {
    return 0;
  }
  return loc->kind != RISCV_ARG_IN_REGISTER_PAIR ||
         (!plan->lead && !plan->sret &&
          rm_param_single(s->p, s->call_name, k)) ||
         rm_pair_note(s, mv, loc->reg_high, rm_pair_hi(s, &v));
}

static int rm_pair_args(RmSel *s, const RvCallPlan *plan, int base,
                        RmPairMoves *mv) {
  int k;
  for (k = 0; k < plan->count; k++) {
    if (!rm_arg_dead(s, plan, k) &&
        !rm_pair_stack_one(s, plan, k, &plan->locs[base + k])) {
      return 0;
    }
  }
  for (k = 0; k < plan->count; k++) {
    if (!rm_arg_dead(s, plan, k) &&
        !rm_pair_register_one(s, plan, k, &plan->locs[base + k], mv)) {
      return 0;
    }
  }
  return 1;
}

static int rm_pair_result_pointer(RmSel *s, const IRInstruction *in,
                                  const RvCallPlan *plan, int buffer,
                                  RmPairMoves *mv) {
  int v;
  if (!plan->sret) {
    return 1;
  }
  if (plan->lead) {
    return rm_use(s, &in->arguments[0], &v) &&
           rm_pair_note(s, mv, RISCV_A0, v);
  }
  v = rm_new(s);
  return rm_e_frame(s, v, buffer, 0) && rm_pair_note(s, mv, RISCV_A0, v);
}

static int rm_pair_take_result(RmSel *s, const IRInstruction *in,
                               const RvCallPlan *plan, int buffer) {
  const RvArgType *r = &plan->result;
  int is_unsigned = 0;
  int lo;
  int hi;
  RmPair d;
  if (plan->lead && r->size > RV_SLOT) {
    return rm_result_regs(s, &lo, &hi) && rm_take_lead(s, in, plan, lo, hi);
  }
  if (in->dest.kind == IR_OPERAND_NONE || r->size == 0) {
    return 1;
  }
  if (r->aggregate && r->size > RV_SLOT) {
    lo = rm_new(s);
    d = rm_pair_implied(lo, RM_UPPER_ZERO);
    return rm_e_frame(s, lo, buffer, 0) && rm_pair_store_dest(s, &in->dest, &d);
  }
  if (plan->fresult == 64) {
    lo = rm_new(s);
    hi = rm_new(s);
    if (!rm_float_pair_transfer(s, 0, 10, lo, hi)) {
      return 0;
    }
  } else if (plan->fresult) {
    lo = rm_new(s);
    hi = RM_NONE;
    if (!rm_float_transfer(s, 0, plan->fresult, 10, lo)) {
      return 0;
    }
  } else if (!rm_result_regs(s, &lo, &hi)) {
    return 0;
  }
  if (!r->aggregate && r->size < RV_SLOT) {
    if (!rm_pair_canon(s, lo, rv_scalar_width(r->type, s->word, &is_unsigned),
                       is_unsigned, &d)) {
      return 0;
    }
    if (rm_abi_canonical(s, r->type)) {
      d.lo = lo;
    }
  } else {
    d = rm_pair_implied(lo, RM_UPPER_ANY);
    d.kind = RM_HI_REG;
    d.hi = hi;
  }
  return rm_pair_store_dest(s, &in->dest, &d);
}

static int rm_pair_float_args(RmSel *s, const RmPairMoves *mv) {
  int k;
  for (k = 0; k < mv->fcount; k++) {
    if (mv->fhigh[k] != RM_NONE
            ? !rm_float_pair_transfer(s, 1, mv->freg[k], mv->fvalue[k],
                                      mv->fhigh[k])
            : !rm_float_transfer(s, 1, 32, mv->freg[k], mv->fvalue[k])) {
      return 0;
    }
  }
  return 1;
}

static int rm_pair_float_mask(RmSel *s, const RmPairMoves *mv) {
  RmInst *call = s->m->count > 0 ? &s->m->code[s->m->count - 1] : NULL;
  int k;
  if (s->m->failed || !call || call->kind != RM_CALL) {
    return rm_ok(s);
  }
  for (k = 0; k < mv->fcount; k++) {
    call->fmask |= 1u << mv->freg[k];
  }
  return 1;
}

static int rm_pair_call_body(RmSel *s, const IRInstruction *in,
                             const RvCallPlan *plan) {
  RmPairMoves mv;
  int base = plan->sret ? 1 : 0;
  int buffer;
  int target;
  mv.count = 0;
  mv.fcount = 0;
  return rm_pair_check_args(s, in, plan) && rm_call_buffer(s, in, &buffer) &&
         rm_arg_copies_all(s, plan, base) && rm_call_target(s, in, &target) &&
         rm_pair_args(s, plan, base, &mv) &&
         rm_pair_result_pointer(s, in, plan, buffer, &mv) &&
         rm_pair_float_args(s, &mv) &&
         rm_emit_call_regs(s, in, mv.reg, mv.value, mv.count, target) &&
         rm_pair_float_mask(s, &mv) && rm_pair_take_result(s, in, plan, buffer);
}

int rm_pair_sel_call(RmSel *s, const IRInstruction *in) {
  RvCallPlan *plan;
  int ok;
  if (rv_is_builtin_call(s->p, in)) {
    return rm_builtin_call(s, in);
  }
  plan = malloc(sizeof(*plan));
  if (!plan) {
    return rm_decline(s, "out of memory planning a call");
  }
  s->call_name = in->op == IR_OP_CALL ? in->text : NULL;
  ok = rv_call_plan(&s->f, in, plan) ? rm_pair_call_body(s, in, plan)
                                     : rm_ok(s);
  s->call_name = NULL;
  free(plan);
  return ok;
}
