#include "codegen/binary/riscv_mir_sel.h"

#include "common.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
  RiscvArgSpec *specs;
  RiscvArgLocation *locs;
  RvArgType *types;
  int incoming[32];
} RmParams;

static RiscvOp rm_word_load(const RmSel *s) {
  return s->word == 8 ? RISCV_OP_LD : RISCV_OP_LW;
}

static RiscvOp rm_word_store(const RmSel *s) {
  return s->word == 8 ? RISCV_OP_SD : RISCV_OP_SW;
}

static int rm_incoming_word(RmSel *s, int offset, int *reg) {
  *reg = rm_new(s);
  return rm_e_load_obj(s, rm_word_load(s), *reg, s->incoming, offset);
}

static int rm_store_param(RmSel *s, const RvValue *v, int reg) {
  int home = s->home[rm_value_index(s, v)];
  IROperand op;
  if (home != RM_NONE && rm_abi_canonical(s, v->type)) {
    return rm_e_arrives(s, home, reg, v->type);
  }
  memset(&op, 0, sizeof(op));
  op.kind = IR_OPERAND_SYMBOL;
  op.name = (char *)v->name;
  return rm_store_dest(s, &op, reg);
}

static int rm_param_by_reference(RmSel *s, const RmParams *pr, int obj,
                                 const RiscvArgLocation *loc,
                                 const RvArgType *t) {
  int from;
  int dst = rm_new(s);
  if (loc->kind == RISCV_ARG_ON_STACK) {
    if (!rm_incoming_word(s, loc->stack_offset, &from)) {
      return 0;
    }
  } else {
    from = pr->incoming[loc->reg];
  }
  return rm_e_frame(s, dst, obj, 0) &&
         rm_copy_bytes(s, dst, from, t->size, t->alignment);
}

static int rm_param_aggregate(RmSel *s, const RmParams *pr, int obj,
                              const RiscvArgLocation *loc,
                              const RvArgType *t) {
  int w = s->word;
  int v;
  int k;
  if (loc->kind == RISCV_ARG_ON_STACK) {
    for (k = 0; k * w < t->size; k++) {
      if (!rm_incoming_word(s, loc->stack_offset + k * w, &v) ||
          !rm_e_store_obj(s, rm_word_store(s), v, obj, (int64_t)k * w)) {
        return 0;
      }
    }
    return 1;
  }
  if (!rm_e_store_obj(s, rm_word_store(s), pr->incoming[loc->reg], obj, 0)) {
    return 0;
  }
  if (loc->kind == RISCV_ARG_IN_REGISTER_PAIR) {
    return rm_e_store_obj(s, rm_word_store(s), pr->incoming[loc->reg_high],
                          obj, w);
  }
  if (loc->kind == RISCV_ARG_SPLIT_REGISTER_STACK) {
    return rm_incoming_word(s, loc->stack_offset, &v) &&
           rm_e_store_obj(s, rm_word_store(s), v, obj, w);
  }
  return 1;
}

static int rm_pair_param_home(RmSel *s, const RmParams *pr, const RvValue *v,
                              const RiscvArgLocation *loc) {
  IROperand op;
  RmPair value;
  int lo;
  int hi;
  if (loc->kind == RISCV_ARG_ON_STACK) {
    if (!rm_incoming_word(s, loc->stack_offset, &lo) ||
        !rm_incoming_word(s, loc->stack_offset + 4, &hi)) {
      return 0;
    }
  } else {
    lo = pr->incoming[loc->reg];
    if (loc->kind == RISCV_ARG_IN_REGISTER_PAIR) {
      hi = pr->incoming[loc->reg_high];
    } else if (loc->kind == RISCV_ARG_SPLIT_REGISTER_STACK) {
      if (!rm_incoming_word(s, loc->stack_offset, &hi)) {
        return 0;
      }
    } else {
      hi = RISCV_ZERO;
    }
  }
  value = rm_pair_implied(lo, RM_UPPER_ANY);
  value.kind = RM_HI_REG;
  value.hi = hi;
  memset(&op, 0, sizeof(op));
  op.kind = IR_OPERAND_SYMBOL;
  op.name = (char *)v->name;
  return rm_pair_store_dest(s, &op, &value);
}

static int rm_pair_param_float(RmSel *s, const RvValue *v,
                               const RiscvArgLocation *loc) {
  IROperand op;
  RmPair value;
  int lo = rm_new(s);
  int hi = rm_new(s);
  if (!rm_float_pair_transfer(s, 0, loc->reg, lo, hi)) {
    return 0;
  }
  value = rm_pair_implied(lo, RM_UPPER_ANY);
  value.kind = RM_HI_REG;
  value.hi = hi;
  memset(&op, 0, sizeof(op));
  op.kind = IR_OPERAND_SYMBOL;
  op.name = (char *)v->name;
  return rm_pair_store_dest(s, &op, &value);
}

static MTLC_THREAD_LOCAL int g_rm_fixed_forced = 0;

void rm_force_fixed_args(int on) { g_rm_fixed_forced = on; }

static int rm_param_known(RmSel *s, const RvArgType *t, size_t k, int *reg) {
  int64_t value;
  int fixed;
  if (!rm_param_constant(s->p, s->f.fn->name, (int)k, &value)) {
    return 1;
  }
  if (t->size < s->word &&
      (value < 0 || value >= ((int64_t)1 << (8 * t->size - 1)))) {
    return 1;
  }
  if (!g_rm_fixed_forced && !mettle_env_flag("METTLE_RISCV_CONSTANT_ARGS")) {
    if (k < RM_ARG_FACTS && s->m->args.vreg[k] == *reg) {
      s->m->args.fixed[k] = value;
      s->m->args.known |= (unsigned char)(1u << k);
    }
    return 1;
  }
  fixed = rm_new(s);
  if (k < RM_ARG_FACTS) {
    s->m->args.vreg[k] = RM_NONE;
  }
  *reg = fixed;
  return rm_e_li(s, fixed, value);
}

static int rm_param_one(RmSel *s, const RmParams *pr, const RvValue *v,
                        const RiscvArgLocation *loc, const RvArgType *t,
                        size_t k) {
  int obj = s->obj[rm_value_index(s, v)];
  int reg;
  if (loc->by_reference) {
    return rm_param_by_reference(s, pr, obj, loc, t);
  }
  if (loc->kind == RISCV_ARG_IN_FLOAT && loc->float_bits == 64 &&
      s->word == 4) {
    return rm_pair_param_float(s, v, loc);
  }
  if (loc->kind == RISCV_ARG_IN_FLOAT) {
    reg = rm_new(s);
    return rm_float_transfer(s, 0, loc->float_bits, loc->reg, reg) &&
           rm_param_known(s, t, k, &reg) && rm_store_param(s, v, reg);
  }
  if (!t->aggregate && t->size <= s->word) {
    if (loc->kind == RISCV_ARG_ON_STACK) {
      if (!rm_incoming_word(s, loc->stack_offset, &reg)) {
        return 0;
      }
    } else {
      reg = pr->incoming[loc->reg];
      if (k < RM_ARG_FACTS) {
        s->m->args.vreg[k] = reg;
        s->m->args.phys[k] = (unsigned char)loc->reg;
      }
    }
    if (!rm_param_known(s, t, k, &reg)) {
      return 0;
    }
    return rm_store_param(s, v, reg);
  }
  if (s->word == 4 && s->home[rm_value_index(s, v)] != RM_NONE) {
    return rm_pair_param_home(s, pr, v, loc);
  }
  if (obj == RM_NONE) {
    return rm_decline(s, "parameter '%s' has no frame object", v->name);
  }
  return rm_param_aggregate(s, pr, obj, loc, t);
}

static int rm_param_types(RmSel *s, RmParams *pr, size_t count, int base) {
  size_t k;
  pr->specs[0].size = s->word;
  pr->specs[0].alignment = s->word;
  for (k = 0; k < count; k++) {
    RvValue *v = rv_value(&s->f, s->f.fn->parameter_names[k]);
    if (!v) {
      return rm_decline(s, "a parameter has no storage");
    }
    if (rv_type_is_float(v->type)) {
      return rm_decline(s, "parameter '%s' is floating point", v->name);
    }
    rm_describe(s->word, v->type, &pr->types[k]);
    pr->specs[base + (int)k].size = pr->types[k].size;
    pr->specs[base + (int)k].alignment = pr->types[k].alignment;
  }
  if (!rv_layout_args(s->p, s->f.fn->name, pr->specs, base, (int)count,
                      pr->locs, NULL)) {
    return rm_decline(s, "cannot lay out its parameters");
  }
  return 1;
}

static int rm_entry(RmSel *s, RmParams *pr) {
  RmInst *entry = rm_push(s->m, RM_ENTRY);
  int r;
  if (!entry) {
    return rm_ok(s);
  }
  for (r = 0; r < 32; r++) {
    pr->incoming[r] = RM_NONE;
  }
  if (s->m->handler) {
    return 1;
  }
  for (r = RISCV_A0; r < RISCV_A0 + s->p->abi->arg_reg_count; r++) {
    entry->def_mask |= 1u << r;
  }
  for (r = RISCV_A0; r < RISCV_A0 + s->p->abi->arg_reg_count; r++) {
    pr->incoming[r] = rm_new(s);
    if (!rm_e_mv(s, pr->incoming[r], r)) {
      return 0;
    }
  }
  return 1;
}

int rm_sel_params(RmSel *s) {
  size_t count = s->f.fn->parameter_count;
  int base = s->f.sret_slot ? 1 : 0;
  RmParams pr;
  size_t k;
  int ok;
  pr.specs = calloc(count + 1, sizeof(*pr.specs));
  pr.locs = calloc(count + 1, sizeof(*pr.locs));
  pr.types = calloc(count + 1, sizeof(*pr.types));
  ok = pr.specs && pr.locs && pr.types ? rm_entry(s, &pr)
                                       : rm_decline(s, "out of memory");
  ok = ok && rm_param_types(s, &pr, count, base);
  if (ok && base) {
    s->sret = pr.incoming[RISCV_A0];
  }
  for (k = 0; k < count && ok; k++) {
    if (pr.locs[base + (int)k].kind == RISCV_ARG_IN_FLOAT &&
        s->m->code[0].kind == RM_ENTRY) {
      s->m->code[0].fmask |= 1u << pr.locs[base + (int)k].reg;
    }
    ok = rm_param_one(s, &pr, rv_value(&s->f, s->f.fn->parameter_names[k]),
                      &pr.locs[base + (int)k], &pr.types[k], k);
  }
  if (ok && !s->m->handler) {
    rm_roots_note(s->p, s->f.fn, &s->m->args);
  }
  free(pr.specs);
  free(pr.locs);
  free(pr.types);
  return ok && rm_ok(s);
}
