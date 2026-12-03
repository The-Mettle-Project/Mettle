#include "codegen/binary/riscv_mir_sel.h"
#include "codegen/binary/riscv_mir_float.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int rm_hf_push(RmSel *s, const RvHardFloat *h, int rd, int a, int b) {
  RmInst *in = rm_push(s->m, RM_OP);
  if (!in) {
    return rm_ok(s);
  }
  in->op = (unsigned char)h->op;
  in->rd = rd;
  in->rs1 = a;
  in->rs2 = h->args == 2 ? b : RM_NONE;
  if (h->op == RISCV_OP_FSGNJN_S || h->op == RISCV_OP_FSGNJN_D) {
    in->rs2 = a;
  }
  in->imm = rv_hard_float_rm(h);
  return 1;
}

static int rm_hf_add_rounded(RmSel *s, int rd, int a, int b) {
  RmInst *in = rm_push(s->m, RM_OP);
  if (!in) {
    return rm_ok(s);
  }
  in->op = (unsigned char)RISCV_OP_FADD_D;
  in->rd = rd;
  in->rs1 = a;
  in->rs2 = b;
  in->imm = rv_round_rm();
  return 1;
}

static int rm_hf_pair_in(RmSel *s, const IROperand *op, int *reg) {
  RmPair v;
  int hi;
  int f;
  if (!rm_pair_use(s, op, &v)) {
    return 0;
  }
  hi = rm_pair_hi(s, &v);
  if (hi == RM_NONE) {
    return rm_ok(s);
  }
  f = rm_new(s);
  if (!rm_e_op(s, RISCV_OP_FMV_D_X, f, v.lo, hi)) {
    return 0;
  }
  *reg = f;
  return 1;
}

static int rm_hf_in(RmSel *s, const RvHardFloat *h, const IROperand *op,
                    int *reg) {
  int f;
  if (h->float_args == 64 && s->m->xlen == 32) {
    return rm_hf_pair_in(s, op, reg);
  }
  if (!rm_use(s, op, reg)) {
    return 0;
  }
  if (!h->float_args) {
    return 1;
  }
  f = rm_new(s);
  if (!rm_e_op(s,
               h->float_args == 64   ? RISCV_OP_FMV_D_X
               : h->float_args == 16 ? RISCV_OP_FMV_H_X
                                     : RISCV_OP_FMV_W_X,
               f, *reg, RM_NONE)) {
    return 0;
  }
  *reg = f;
  return 1;
}

static int rm_hf_pair_out(RmSel *s, const IRInstruction *in, int rd) {
  RmPair d;
  int lo = rm_new(s);
  int hi = rm_new(s);
  if (!rm_e_imm(s, RISCV_OP_FMV_X_D, lo, rd, 0) ||
      !rm_e_imm(s, RISCV_OP_FMV_X_D, hi, rd, 1)) {
    return 0;
  }
  d = rm_pair_implied(lo, RM_UPPER_ANY);
  d.kind = RM_HI_REG;
  d.hi = hi;
  return rm_pair_store_dest(s, &in->dest, &d);
}

static int rm_hf_from64(RmSel *s, const RvHardFloat *h,
                        const IRInstruction *in) {
  RmPair v;
  int hi;
  int part[2];
  int k;
  int scale;
  int f[3];
  if (!rm_pair_use(s, &in->arguments[0], &v)) {
    return 0;
  }
  if (!v.is_const && (v.kind == RM_HI_ZERO ||
                      (v.kind == RM_HI_SIGN && h->op == RISCV_OP_FCVT_D_L))) {
    f[0] = rm_new(s);
    return rm_e_op(s,
                   v.kind == RM_HI_ZERO ? RISCV_OP_FCVT_D_WU
                                        : RISCV_OP_FCVT_D_W,
                   f[0], v.lo, RM_NONE) &&
           rm_hf_pair_out(s, in, f[0]);
  }
  hi = rm_pair_hi(s, &v);
  if (hi == RM_NONE) {
    return rm_ok(s);
  }
  part[0] = rm_new(s);
  part[1] = rm_new(s);
  k = rm_new(s);
  scale = rm_new(s);
  f[0] = rm_new(s);
  f[1] = rm_new(s);
  f[2] = rm_new(s);
  return rm_e_op(s,
                 h->op == RISCV_OP_FCVT_D_LU ? RISCV_OP_FCVT_D_WU
                                             : RISCV_OP_FCVT_D_W,
                 part[0], hi, RM_NONE) &&
         rm_e_op(s, RISCV_OP_FCVT_D_WU, part[1], v.lo, RM_NONE) &&
         rm_e_li(s, k, 65536) &&
         rm_e_op(s, RISCV_OP_FCVT_D_W, scale, k, RM_NONE) &&
         rm_e_op(s, RISCV_OP_FMUL_D, f[0], part[0], scale) &&
         rm_e_op(s, RISCV_OP_FMUL_D, f[1], f[0], scale) &&
         rm_hf_add_rounded(s, f[2], f[1], part[1]) &&
         rm_hf_pair_out(s, in, f[2]);
}

static int rm_inx_arg(RmSel *s, const RvHardFloat *h, const IROperand *op,
                      int k, int *regs, int *values, int *n) {
  RmPair v;
  int hi;
  if (riscv_op_float_bits(h->op, k ? RISCV_F_RS2 : RISCV_F_RS1) != 64) {
    regs[*n] = RISCV_A0 + 2 * k;
    return rm_use(s, op, &values[(*n)++]);
  }
  if (!rm_pair_use(s, op, &v)) {
    return 0;
  }
  hi = rm_pair_hi(s, &v);
  if (hi == RM_NONE) {
    return rm_ok(s);
  }
  regs[*n] = RISCV_A0 + 2 * k;
  values[(*n)++] = v.lo;
  regs[*n] = RISCV_A1 + 2 * k;
  values[(*n)++] = hi;
  return 1;
}

static int rm_inx_pair_sel(RmSel *s, const RvHardFloat *h,
                           const IRInstruction *in) {
  int regs[4];
  int values[4];
  int n = 0;
  int lo;
  int hi;
  RmPair d;
  if (h->wide) {
    return rm_decline(s, "'%s' has no zdinx instruction on RV32", in->text);
  }
  if (!rm_inx_arg(s, h, &in->arguments[0], 0, regs, values, &n) ||
      (h->args == 2 &&
       !rm_inx_arg(s, h, &in->arguments[1], 1, regs, values, &n)) ||
      !rm_routine_call(s, h->name, regs, values, n)) {
    return 0;
  }
  if (s->m->failed || s->m->code[s->m->count - 1].kind != RM_CALL) {
    return rm_ok(s);
  }
  s->m->code[s->m->count - 1].flags |= RM_F_INX;
  lo = rm_new(s);
  if (!rm_e_mv(s, lo, RISCV_A0)) {
    return 0;
  }
  if (h->float_result != 64) {
    return rm_store_dest(s, &in->dest, lo);
  }
  hi = rm_new(s);
  if (!rm_e_mv(s, hi, RISCV_A1)) {
    return 0;
  }
  d = rm_pair_implied(lo, RM_UPPER_ANY);
  d.kind = RM_HI_REG;
  d.hi = hi;
  return rm_pair_store_dest(s, &in->dest, &d);
}

static int rm_inx_sel(RmSel *s, const RvHardFloat *h,
                      const IRInstruction *in) {
  int a = RM_NONE;
  int b = RM_NONE;
  int rd;
  if (rv_hard_float_paired(s->m->xlen, h)) {
    return rm_inx_pair_sel(s, h, in);
  }
  if (h->wide && s->m->xlen != 64) {
    return rm_decline(s, "'%s' has no zfinx instruction on RV32", in->text);
  }
  if (!rm_use(s, &in->arguments[0], &a) ||
      (h->args == 2 && !rm_use(s, &in->arguments[1], &b))) {
    return 0;
  }
  rd = rm_new(s);
  return rm_hf_push(s, h, rd, a, b) && rm_store_dest(s, &in->dest, rd);
}

int rm_hard_float_sel(RmSel *s, const IRInstruction *in) {
  const RvHardFloat *h = rv_hard_float(in);
  int a = RM_NONE;
  int b = RM_NONE;
  int rd;
  int out;
  if (h && riscv_float_in_x()) {
    return rm_inx_sel(s, h, in);
  }
  if (h && h->wide && h->float_result == 64 && s->m->xlen == 32) {
    return rm_hf_from64(s, h, in);
  }
  if (!h || (h->wide && s->m->xlen != 64)) {
    return rm_decline(s, "'%s' has no F instruction here", in->text);
  }
  if (!rm_hf_in(s, h, &in->arguments[0], &a) ||
      (h->args == 2 && !rm_hf_in(s, h, &in->arguments[1], &b))) {
    return 0;
  }
  rd = rm_new(s);
  if (!rm_hf_push(s, h, rd, a, b)) {
    return 0;
  }
  if (h->float_result == 64 && s->m->xlen == 32) {
    return rm_hf_pair_out(s, in, rd);
  }
  out = rd;
  if (h->float_result) {
    out = rm_new(s);
    if (!rm_e_op(s,
                 h->float_result == 64   ? RISCV_OP_FMV_X_D
                 : h->float_result == 16 ? RISCV_OP_FMV_X_H
                                         : RISCV_OP_FMV_X_W,
                 out, rd, RM_NONE)) {
      return 0;
    }
  }
  return rm_store_dest(s, &in->dest, out);
}

int rm_float_field(const RmInst *in, unsigned field) {
  return in->kind == RM_OP && riscv_op_freg((RiscvOp)in->op, field);
}

int rm_float_present(const RmFunc *m) {
  int i;
  if (riscv_float_in_x()) {
    return 0;
  }
  for (i = 0; i < m->count; i++) {
    if (m->code[i].kind == RM_OP && riscv_op_is_float((RiscvOp)m->code[i].op)) {
      return 1;
    }
  }
  return 0;
}

static int rm_fl_mark(const RmFunc *m, unsigned char *cls, int reg,
                      unsigned char width) {
  unsigned char *c;
  if (!rm_is_vreg(reg)) {
    return 0;
  }
  c = &cls[reg - RM_VREG0];
  if ((*c | width) == *c) {
    return 0;
  }
  *c |= width;
  (void)m;
  return 1;
}

static unsigned char rm_fl_width(const RmInst *in, unsigned field) {
  return riscv_op_freg_bits((RiscvOp)in->op, field) == 64 ? 2 : 1;
}

static int rm_fl_is(const unsigned char *cls, int reg) {
  return rm_is_vreg(reg) && cls[reg - RM_VREG0];
}

static void rm_fl_seed(const RmFunc *m, unsigned char *cls) {
  int i;
  for (i = 0; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    if (rm_float_field(in, RISCV_F_RD)) {
      rm_fl_mark(m, cls, in->rd, rm_fl_width(in, RISCV_F_RD));
    }
    if (rm_float_field(in, RISCV_F_RS1)) {
      rm_fl_mark(m, cls, in->rs1, rm_fl_width(in, RISCV_F_RS1));
    }
    if (rm_float_field(in, RISCV_F_RS2)) {
      rm_fl_mark(m, cls, in->rs2, rm_fl_width(in, RISCV_F_RS2));
    }
  }
}

unsigned char *rm_float_classes(const RmFunc *m) {
  unsigned char *cls = calloc((size_t)(m->nvreg - RM_VREG0) + 1, 1);
  int changed = 1;
  int i;
  if (!cls) {
    return NULL;
  }
  rm_fl_seed(m, cls);
  while (changed) {
    changed = 0;
    for (i = 0; i < m->count; i++) {
      const RmInst *in = &m->code[i];
      if (in->kind != RM_MV) {
        continue;
      }
      if (rm_fl_is(cls, in->rs1)) {
        changed |= rm_fl_mark(m, cls, in->rd, cls[in->rs1 - RM_VREG0]);
      }
      if (rm_fl_is(cls, in->rd)) {
        changed |= rm_fl_mark(m, cls, in->rs1, cls[in->rd - RM_VREG0]);
      }
    }
  }
  return cls;
}

static int rm_fl_int_slot(const RmInst *in, int reg, unsigned field) {
  return reg >= 0 && !rm_float_field(in, field);
}

static int rm_fl_conflict(const RmInst *in, const unsigned char *cls) {
  if (in->kind == RM_MV) {
    return rm_fl_is(cls, in->rd) != rm_fl_is(cls, in->rs1) ||
           (rm_fl_is(cls, in->rd) && !rm_is_vreg(in->rs1));
  }
  if (in->kind == RM_OP) {
    return (rm_fl_int_slot(in, in->rd, RISCV_F_RD) && rm_fl_is(cls, in->rd)) ||
           (rm_fl_int_slot(in, in->rs1, RISCV_F_RS1) &&
            rm_fl_is(cls, in->rs1)) ||
           (rm_fl_int_slot(in, in->rs2, RISCV_F_RS2) &&
            rm_fl_is(cls, in->rs2));
  }
  if (in->kind == RM_LI) {
    return rm_fl_is(cls, in->rd) && in->imm != 0;
  }
  return rm_fl_is(cls, in->rd) || rm_fl_is(cls, in->rs1) ||
         rm_fl_is(cls, in->rs2);
}

static int rm_fl_mixed(const RmInst *in, const unsigned char *cls) {
  return (rm_is_vreg(in->rd) && cls[in->rd - RM_VREG0] == 3) ||
         (rm_is_vreg(in->rs1) && cls[in->rs1 - RM_VREG0] == 3) ||
         (rm_is_vreg(in->rs2) && cls[in->rs2 - RM_VREG0] == 3);
}

int rm_float_consistent(RmFunc *m, const unsigned char *cls, char *why,
                        size_t size) {
  int i;
  for (i = 0; i < m->count; i++) {
    RmInst *in = &m->code[i];
    if (rm_fl_conflict(in, cls)) {
      snprintf(why, size, "instruction %d mixes a float and an integer", i);
      return 0;
    }
    if (rm_fl_mixed(in, cls)) {
      snprintf(why, size, "instruction %d names a register holding both "
                          "widths of float",
               i);
      return 0;
    }
    if (in->kind == RM_LI && rm_fl_is(cls, in->rd)) {
      in->kind = RM_OP;
      in->op = cls[in->rd - RM_VREG0] == 1 ? RISCV_OP_FMV_W_X
               : m->xlen == 64             ? RISCV_OP_FMV_D_X
                                           : RISCV_OP_FCVT_D_W;
      in->rs1 = RISCV_ZERO;
      in->rs2 = RM_NONE;
      in->imm = 0;
    }
  }
  return 1;
}

typedef struct {
  RmInst *out;
  int n;
  int cap;
} RmFlOut;

static int rm_fl_put(RmFlOut *o, const RmInst *in) {
  if (o->n == o->cap) {
    int cap = o->cap * 2 + 16;
    RmInst *grown = realloc(o->out, (size_t)cap * sizeof(*grown));
    if (!grown) {
      return 0;
    }
    o->out = grown;
    o->cap = cap;
  }
  o->out[o->n++] = *in;
  return 1;
}

static void rm_fl_commit(RmFunc *m, RmFlOut *o) {
  free(m->code);
  m->code = o->out;
  m->count = o->n;
  m->cap = o->cap;
}

typedef struct {
  RmFunc *m;
  unsigned char *cls;
  int *web;
  int64_t *gain;
  int count;
  int *shadow;
  unsigned char *bits;
  RmBlocks b;
} RmWeb;

static int rm_web_find(RmWeb *w, int v) {
  while (w->web[v] != v) {
    w->web[v] = w->web[w->web[v]];
    v = w->web[v];
  }
  return v;
}

static int rm_web_int(const RmWeb *w, int reg) {
  return rm_is_vreg(reg) && reg - RM_VREG0 < w->count &&
         !w->cls[reg - RM_VREG0];
}

static int rm_web_constant(const RmWeb *w, int reg, const int *defs,
                           const int *def_at) {
  return defs[reg - RM_VREG0] == 1 &&
         w->m->code[def_at[reg - RM_VREG0]].kind == RM_LI;
}

static int rm_web_copy(const RmWeb *w, const RmInst *in) {
  if (in->kind == RM_EXT) {
    return in->width >= 4 &&
           (!(in->flags & RM_F_UNSIGNED) || w->m->xlen == 32);
  }
  return in->kind == RM_MV;
}

static void rm_web_join(RmWeb *w, const int *defs, const int *def_at) {
  int i;
  for (i = 0; i < w->m->count; i++) {
    const RmInst *in = &w->m->code[i];
    if (rm_web_copy(w, in) && rm_web_int(w, in->rd) && rm_web_int(w, in->rs1) &&
        !rm_web_constant(w, in->rs1, defs, def_at)) {
      int x = rm_web_find(w, in->rd - RM_VREG0);
      int y = rm_web_find(w, in->rs1 - RM_VREG0);
      w->web[x] = y;
    }
  }
}

static int rm_web_count_defs(RmWeb *w, int *defs, int *def_at) {
  int i;
  for (i = 0; i < w->m->count; i++) {
    int regs[40];
    int n = rm_defs(&w->m->code[i], regs);
    int k;
    for (k = 0; k < n; k++) {
      if (rm_is_vreg(regs[k])) {
        defs[regs[k] - RM_VREG0]++;
        def_at[regs[k] - RM_VREG0] = i;
      }
    }
  }
  return 1;
}

static int64_t rm_web_weight(const RmWeb *w, int at) {
  int k = w->b.block_of ? w->b.block_of[at] : -1;
  int depth = k >= 0 && w->b.depth ? w->b.depth[k] : 0;
  int64_t weight = 1;
  while (depth-- > 0 && weight < ((int64_t)1 << 40)) {
    weight *= 8;
  }
  return weight;
}

static int rm_web_root(RmWeb *w, int reg) {
  return rm_web_int(w, reg) ? rm_web_find(w, reg - RM_VREG0) : -1;
}

static int rm_web_same(RmWeb *w, int a, int b) {
  return rm_web_root(w, a) >= 0 && rm_web_root(w, a) == rm_web_root(w, b);
}

static void rm_web_add(RmWeb *w, int reg, int64_t amount) {
  int root = rm_web_root(w, reg);
  if (root >= 0) {
    w->gain[root] += amount;
  }
}

static void rm_web_note(RmWeb *w, int reg, unsigned char bits) {
  int root = rm_web_root(w, reg);
  if (root >= 0) {
    w->bits[root] |= bits;
  }
}

static void rm_web_widths(RmWeb *w) {
  int i;
  for (i = 0; i < w->m->count; i++) {
    const RmInst *in = &w->m->code[i];
    if (in->kind == RM_EXT && rm_web_copy(w, in)) {
      rm_web_note(w, in->rd, 4);
    }
    if (in->kind != RM_OP) {
      continue;
    }
    if (in->op == RISCV_OP_FMV_X_W) {
      rm_web_note(w, in->rd, 1);
    } else if (in->op == RISCV_OP_FMV_W_X) {
      rm_web_note(w, in->rs1, 1);
    } else if (in->op == RISCV_OP_FMV_X_D) {
      rm_web_note(w, in->rd, 2);
    } else if (in->op == RISCV_OP_FMV_D_X) {
      rm_web_note(w, in->rs1, 2);
    }
  }
}

static int rm_web_word_op(RiscvOp op) {
  switch (op) {
  case RISCV_OP_LW:
  case RISCV_OP_LH:
  case RISCV_OP_LHU:
  case RISCV_OP_LB:
  case RISCV_OP_LBU:
  case RISCV_OP_FMV_X_W:
  case RISCV_OP_ADDW:
  case RISCV_OP_ADDIW:
  case RISCV_OP_SUBW:
  case RISCV_OP_MULW:
  case RISCV_OP_SLLIW:
  case RISCV_OP_SRLIW:
  case RISCV_OP_SRAIW:
    return 1;
  default:
    return 0;
  }
}

static int rm_web_word_def(RmWeb *w, const RmInst *in) {
  if (w->m->xlen == 32) {
    return 1;
  }
  if (in->kind == RM_EXT) {
    return !(in->flags & RM_F_UNSIGNED) || in->width < 4;
  }
  if (in->kind == RM_LI) {
    return in->imm >= INT32_MIN && in->imm <= INT32_MAX;
  }
  if (in->kind == RM_MV) {
    return rm_web_same(w, in->rd, in->rs1);
  }
  return in->kind == RM_OP && rm_web_word_op((RiscvOp)in->op);
}

static void rm_web_words(RmWeb *w) {
  int i;
  for (i = 0; i < w->m->count; i++) {
    const RmInst *in = &w->m->code[i];
    int regs[40];
    int n = rm_defs(in, regs);
    int k;
    for (k = 0; k < n; k++) {
      if (rm_web_int(w, regs[k]) && !rm_web_word_def(w, in)) {
        rm_web_note(w, regs[k], 8);
      }
    }
  }
}

static int rm_web_wide(RmWeb *w, int reg) {
  int root = rm_web_root(w, reg);
  return root >= 0 && (w->bits[root] & 2) != 0;
}

static int rm_web_load(RmWeb *w, const RmInst *in) {
  return in->kind == RM_OP &&
         (rm_web_wide(w, in->rd) ? in->op == RISCV_OP_LD
                                 : in->op == RISCV_OP_LW);
}

static int rm_web_store(RmWeb *w, const RmInst *in) {
  return in->kind == RM_OP &&
         (rm_web_wide(w, in->rs2) ? in->op == RISCV_OP_SD
                                  : in->op == RISCV_OP_SW);
}

static int rm_web_neutral(RmWeb *w, const RmInst *in, int64_t weight) {
  if (rm_web_copy(w, in) && rm_web_same(w, in->rd, in->rs1)) {
    return 1;
  }
  if (in->kind != RM_OP) {
    return 0;
  }
  if (rm_web_load(w, in) && !rm_web_same(w, in->rd, in->rs1)) {
    rm_web_add(w, in->rs1, -2 * weight);
    return 1;
  }
  if (rm_web_store(w, in) && !rm_web_same(w, in->rs1, in->rs2)) {
    rm_web_add(w, in->rs1, -2 * weight);
    return 1;
  }
  return 0;
}

static void rm_web_judge(RmWeb *w, const RmInst *in, int64_t weight) {
  int regs[40];
  int n;
  int k;
  if (in->kind == RM_OP &&
      (in->op == RISCV_OP_FMV_X_W || in->op == RISCV_OP_FMV_X_D)) {
    rm_web_add(w, in->rd, 2 * weight);
    return;
  }
  if (in->kind == RM_OP &&
      (in->op == RISCV_OP_FMV_W_X || in->op == RISCV_OP_FMV_D_X)) {
    rm_web_add(w, in->rs1, 2 * weight);
    return;
  }
  if (rm_web_neutral(w, in, weight)) {
    return;
  }
  n = rm_uses(in, regs);
  for (k = 0; k < n; k++) {
    rm_web_add(w, regs[k], -2 * weight);
  }
  n = rm_defs(in, regs);
  for (k = 0; k < n; k++) {
    rm_web_add(w, regs[k], -2 * weight);
  }
  if (in->kind == RM_LI) {
    rm_web_add(w, in->rd, weight);
  }
}

static int rm_web_member(RmWeb *w, int reg) {
  int root = rm_web_root(w, reg);
  int bits = root >= 0 ? w->bits[root] : 0;
  return root >= 0 && w->gain[root] > 0 && (bits & 3) != 3 &&
         (bits & 6) != 6 && (bits & 10) != 8;
}

static RiscvOp rm_web_to_int(RmWeb *w, int reg) {
  return rm_web_wide(w, reg) ? RISCV_OP_FMV_X_D : RISCV_OP_FMV_X_W;
}

static RiscvOp rm_web_to_float(RmWeb *w, int reg) {
  return rm_web_wide(w, reg) ? RISCV_OP_FMV_D_X : RISCV_OP_FMV_W_X;
}

static int rm_web_twin(RmWeb *w, int reg) {
  int v = reg - RM_VREG0;
  if (w->shadow[v] == RM_NONE) {
    w->shadow[v] = rm_vreg(w->m);
  }
  return w->shadow[v];
}

static RmInst rm_web_inst(RmKind kind, RiscvOp op, int rd, int rs1) {
  RmInst t;
  memset(&t, 0, sizeof(t));
  t.kind = (unsigned char)kind;
  t.op = (unsigned char)op;
  t.rd = rd;
  t.rs1 = rs1;
  t.rs2 = RM_NONE;
  t.obj = RM_NONE;
  return t;
}

static int rm_web_phys(RmWeb *w, RmFlOut *o, const RmInst *in) {
  RmInst t = *in;
  int to_float = in->op == RISCV_OP_FMV_W_X || in->op == RISCV_OP_FMV_D_X;
  int reg = to_float ? in->rs1 : in->rd;
  int phys = to_float ? in->rd : in->rs1;
  if (in->kind != RM_OP ||
      !(to_float || in->op == RISCV_OP_FMV_X_W || in->op == RISCV_OP_FMV_X_D) ||
      phys < 32 || phys >= 64 || !rm_web_member(w, reg)) {
    return 0;
  }
  t.op = (unsigned char)(rm_web_wide(w, reg) ? RISCV_OP_FSGNJ_D
                                             : RISCV_OP_FSGNJ_S);
  t.rd = to_float ? phys : rm_web_twin(w, reg);
  t.rs1 = to_float ? rm_web_twin(w, reg) : phys;
  t.rs2 = t.rs1;
  t.imm = 0;
  return rm_fl_put(o, &t) ? 1 : -1;
}

static int rm_web_direct(RmWeb *w, RmFlOut *o, const RmInst *in) {
  RmInst t = *in;
  int phys = rm_web_phys(w, o, in);
  if (phys) {
    return phys;
  }
  if (in->kind == RM_OP &&
      (in->op == RISCV_OP_FMV_X_W || in->op == RISCV_OP_FMV_X_D) &&
      rm_web_member(w, in->rd)) {
    t = rm_web_inst(RM_MV, RISCV_OP_INVALID, rm_web_twin(w, in->rd), in->rs1);
  } else if (rm_web_copy(w, in) && rm_web_member(w, in->rd) &&
             rm_web_same(w, in->rd, in->rs1)) {
    t = rm_web_inst(RM_MV, RISCV_OP_INVALID, rm_web_twin(w, in->rd),
                    rm_web_twin(w, in->rs1));
  } else if (rm_web_load(w, in) && rm_web_member(w, in->rd) &&
             !rm_web_member(w, in->rs1)) {
    t.op = rm_web_wide(w, in->rd) ? RISCV_OP_FLD : RISCV_OP_FLW;
    t.rd = rm_web_twin(w, in->rd);
  } else if (rm_web_store(w, in) && rm_web_member(w, in->rs2) &&
             !rm_web_member(w, in->rs1)) {
    t.op = rm_web_wide(w, in->rs2) ? RISCV_OP_FSD : RISCV_OP_FSW;
    t.rs2 = rm_web_twin(w, in->rs2);
  } else if (in->kind == RM_OP &&
             (in->op == RISCV_OP_FMV_W_X || in->op == RISCV_OP_FMV_D_X) &&
             rm_web_member(w, in->rs1)) {
    t = rm_web_inst(RM_MV, RISCV_OP_INVALID, in->rd, rm_web_twin(w, in->rs1));
  } else if (in->kind == RM_LI && rm_web_member(w, in->rd) && in->imm == 0) {
    t = rm_web_inst(RM_OP, rm_web_to_float(w, in->rd), rm_web_twin(w, in->rd),
                    RISCV_ZERO);
  } else if (in->kind == RM_LI && rm_web_member(w, in->rd)) {
    int temp = rm_vreg(w->m);
    t.rd = temp;
    if (!rm_fl_put(o, &t)) {
      return -1;
    }
    t = rm_web_inst(RM_OP, rm_web_to_float(w, in->rd), rm_web_twin(w, in->rd),
                    temp);
  } else {
    return 0;
  }
  return rm_fl_put(o, &t) ? 1 : -1;
}

static int rm_web_use(RmWeb *w, RmFlOut *o, int *field) {
  RmInst t;
  int temp;
  if (!rm_web_member(w, *field)) {
    return 1;
  }
  temp = rm_vreg(w->m);
  t = rm_web_inst(RM_OP, rm_web_to_int(w, *field), temp,
                  rm_web_twin(w, *field));
  *field = temp;
  return rm_fl_put(o, &t);
}

static int rm_web_listed(const int *regs, int n, int reg) {
  int k;
  for (k = 0; reg >= 0 && k < n; k++) {
    if (regs[k] == reg) {
      return 1;
    }
  }
  return 0;
}

static int rm_web_other(RmWeb *w, RmFlOut *o, const RmInst *in) {
  RmInst t = *in;
  RmInst back;
  int regs[40];
  int n = rm_uses(in, regs);
  int ok = 1;
  if (rm_web_listed(regs, n, in->rs1)) {
    ok = rm_web_use(w, o, &t.rs1);
  }
  if (ok && rm_web_listed(regs, n, in->rs2)) {
    ok = in->rs2 == in->rs1 ? (t.rs2 = t.rs1, 1) : rm_web_use(w, o, &t.rs2);
  }
  if (ok && rm_web_listed(regs, n, in->rd) && in->rd != in->rs1 &&
      in->rd != in->rs2) {
    ok = rm_web_use(w, o, &t.rd);
  }
  if (!ok || !rm_fl_put(o, &t)) {
    return 0;
  }
  n = rm_defs(in, regs);
  if (rm_web_listed(regs, n, in->rd) && rm_web_member(w, in->rd)) {
    back = rm_web_inst(RM_OP, rm_web_to_float(w, in->rd),
                       rm_web_twin(w, in->rd), in->rd);
    return rm_fl_put(o, &back);
  }
  return 1;
}

static int rm_web_rewrite(RmWeb *w) {
  RmFlOut o;
  int i;
  memset(&o, 0, sizeof(o));
  for (i = 0; i < w->m->count; i++) {
    const RmInst *in = &w->m->code[i];
    int done = rm_web_direct(w, &o, in);
    if (done < 0 || (done == 0 && !rm_web_other(w, &o, in))) {
      free(o.out);
      return 0;
    }
  }
  rm_fl_commit(w->m, &o);
  return !w->m->failed;
}

static int rm_float_promote(RmFunc *m, unsigned char *cls) {
  RmWeb w;
  int *defs;
  int *def_at;
  int i;
  int ok;
  memset(&w, 0, sizeof(w));
  w.m = m;
  w.cls = cls;
  w.count = m->nvreg - RM_VREG0;
  w.web = malloc(((size_t)w.count + 1) * sizeof(int));
  w.gain = calloc((size_t)w.count + 1, sizeof(int64_t));
  w.shadow = malloc(((size_t)w.count + 1) * sizeof(int));
  w.bits = calloc((size_t)w.count + 1, 1);
  defs = calloc((size_t)w.count + 1, sizeof(int));
  def_at = calloc((size_t)w.count + 1, sizeof(int));
  ok = w.web && w.gain && w.shadow && w.bits && defs && def_at &&
       rm_blocks_build(m, &w.b);
  for (i = 0; ok && i < w.count; i++) {
    w.web[i] = i;
    w.shadow[i] = RM_NONE;
  }
  if (ok) {
    rm_web_count_defs(&w, defs, def_at);
    rm_web_join(&w, defs, def_at);
    rm_web_widths(&w);
    rm_web_words(&w);
    for (i = 0; i < m->count; i++) {
      rm_web_judge(&w, &m->code[i], rm_web_weight(&w, i));
    }
    ok = rm_web_rewrite(&w);
  }
  rm_blocks_free(&w.b);
  free(w.web);
  free(w.gain);
  free(w.shadow);
  free(w.bits);
  free(defs);
  free(def_at);
  return ok;
}

static int rm_fl_removable(const RmInst *in) {
  if (in->flags & (RM_F_DEAD | RM_F_VOLATILE)) {
    return 0;
  }
  if (in->kind == RM_MV || (in->kind == RM_LI && in->flags == 0)) {
    return 1;
  }
  return in->kind == RM_OP && riscv_op_is_float((RiscvOp)in->op) &&
         in->op != RISCV_OP_FSW && in->op != RISCV_OP_FSD;
}

static int rm_float_dce(RmFunc *m, const unsigned char *cls) {
  int count = m->nvreg - RM_VREG0;
  int *uses = malloc(((size_t)count + 1) * sizeof(int));
  int changed = 1;
  int i;
  if (!uses) {
    return 0;
  }
  while (changed) {
    changed = 0;
    memset(uses, 0, ((size_t)count + 1) * sizeof(int));
    for (i = 0; i < m->count; i++) {
      int regs[40];
      int n = rm_uses(&m->code[i], regs);
      int k;
      for (k = 0; k < n; k++) {
        if (rm_is_vreg(regs[k])) {
          uses[regs[k] - RM_VREG0]++;
        }
      }
    }
    for (i = 0; i < m->count; i++) {
      RmInst *in = &m->code[i];
      int rd = in->rd;
      if (rm_fl_removable(in) && rm_is_vreg(rd) && !uses[rd - RM_VREG0] &&
          (in->kind != RM_MV || cls[rd - RM_VREG0])) {
        in->flags |= RM_F_DEAD;
        changed = 1;
      }
    }
    rm_compact(m);
  }
  free(uses);
  return 1;
}

#define RM_FL_MAX 2048
#define RM_FL_MAX_D 6144
#define RM_FL_ROUNDS 8
#define RM_FL_CALLEE 0x0FFC0300u
#define RM_FL_ALL 0xFFFFFFFFu

static const int rm_fl_order[32] = {0,  1,  2,  3,  4,  5,  6,  7,
                                    10, 11, 12, 13, 14, 15, 16, 17,
                                    28, 29, 30, 31, 8,  9,  18, 19,
                                    20, 21, 22, 23, 24, 25, 26, 27};

typedef struct {
  RmFunc *m;
  unsigned char *cls;
  int nf;
  int *index;
  int *vreg;
  uint64_t *adj;
  size_t row;
  int *degree;
  unsigned char *cross;
  uint64_t *cost;
  int *color;
  int (*moves)[2];
  int nmoves;
  uint32_t used;
  int d;
  uint32_t *forbid;
  signed char *hint;
  uint32_t plive;
  int phys_bad;
} RmFl;

static void rm_fl_free(RmFl *a) {
  free(a->index);
  free(a->vreg);
  free(a->adj);
  free(a->degree);
  free(a->cross);
  free(a->cost);
  free(a->color);
  free(a->moves);
  free(a->forbid);
  free(a->hint);
  a->forbid = NULL;
  a->hint = NULL;
  a->index = NULL;
  a->vreg = NULL;
  a->adj = NULL;
  a->degree = NULL;
  a->cross = NULL;
  a->cost = NULL;
  a->color = NULL;
  a->moves = NULL;
}

static int rm_fl_idx(const RmFl *a, int reg) {
  return rm_is_vreg(reg) ? a->index[reg - RM_VREG0] : -1;
}

static int rm_fl_adj(const RmFl *a, int x, int y) {
  return (int)((a->adj[(size_t)x * a->row + (size_t)(y >> 6)] >> (y & 63)) &
               1u);
}

static void rm_fl_edge(RmFl *a, int x, int y) {
  if (x == y || x < 0 || y < 0 || rm_fl_adj(a, x, y)) {
    return;
  }
  a->adj[(size_t)x * a->row + (size_t)(y >> 6)] |= (uint64_t)1 << (y & 63);
  a->adj[(size_t)y * a->row + (size_t)(x >> 6)] |= (uint64_t)1 << (x & 63);
  a->degree[x]++;
  a->degree[y]++;
}

static int rm_fl_setup(RmFl *a) {
  int count = a->m->nvreg - RM_VREG0;
  int v;
  a->nf = 0;
  a->index = malloc(((size_t)count + 1) * sizeof(int));
  a->vreg = malloc(((size_t)count + 1) * sizeof(int));
  if (!a->index || !a->vreg) {
    return 0;
  }
  for (v = 0; v < count; v++) {
    a->index[v] = -1;
    if (a->cls[v]) {
      a->index[v] = a->nf;
      a->vreg[a->nf++] = v + RM_VREG0;
    }
  }
  if (a->nf > (a->d ? RM_FL_MAX_D : RM_FL_MAX)) {
    return 0;
  }
  a->row = ((size_t)a->nf + 63) / 64;
  a->adj = calloc((size_t)a->nf * a->row + 1, sizeof(uint64_t));
  a->degree = calloc((size_t)a->nf + 1, sizeof(int));
  a->cross = calloc((size_t)a->nf + 1, 1);
  a->cost = calloc((size_t)a->nf + 1, sizeof(uint64_t));
  a->color = malloc(((size_t)a->nf + 1) * sizeof(int));
  a->moves = malloc(((size_t)a->m->count + 1) * sizeof(*a->moves));
  a->forbid = calloc((size_t)a->nf + 1, sizeof(uint32_t));
  a->hint = malloc((size_t)a->nf + 1);
  a->nmoves = 0;
  if (a->hint) {
    memset(a->hint, -1, (size_t)a->nf + 1);
  }
  return a->adj && a->degree && a->cross && a->cost && a->color && a->moves &&
         a->forbid && a->hint;
}

static void rm_fl_live_f(const RmFl *a, const uint64_t *live, int *out,
                         int *n) {
  int k;
  *n = 0;
  for (k = 0; k < a->nf; k++) {
    if (rm_bit(live, rm_node(a->vreg[k]))) {
      out[(*n)++] = k;
    }
  }
}

static void rm_fl_inst(RmFl *a, const RmInst *in, const uint64_t *live,
                       int *scratch, uint64_t weight) {
  int regs[40];
  int n = rm_defs(in, regs);
  int nl;
  int k;
  int j;
  int skip = in->kind == RM_MV ? rm_fl_idx(a, in->rs1) : -1;
  if (in->kind == RM_CALL) {
    rm_fl_live_f(a, live, scratch, &nl);
    for (j = 0; j < nl; j++) {
      a->cross[scratch[j]] = 1;
    }
  }
  for (k = 0; k < n; k++) {
    int d = rm_fl_idx(a, regs[k]);
    if (d < 0) {
      continue;
    }
    a->cost[d] += weight;
    rm_fl_live_f(a, live, scratch, &nl);
    for (j = 0; j < nl; j++) {
      if (scratch[j] != skip) {
        rm_fl_edge(a, d, scratch[j]);
      }
    }
  }
  n = rm_uses(in, regs);
  for (k = 0; k < n; k++) {
    int u = rm_fl_idx(a, regs[k]);
    if (u >= 0) {
      a->cost[u] += weight;
    }
  }
  if (skip >= 0 && rm_fl_idx(a, in->rd) >= 0) {
    a->moves[a->nmoves][0] = rm_fl_idx(a, in->rd);
    a->moves[a->nmoves++][1] = skip;
  }
}

static int rm_fl_freg(const RmInst *in, int reg, unsigned field) {
  return reg >= 32 && reg < 64 && rm_float_field(in, field) ? reg - 32 : -1;
}

static void rm_fl_hint(RmFl *a, const RmInst *in) {
  int x;
  if (in->kind == RM_MV) {
    x = rm_fl_idx(a, in->rd);
    if (x >= 0 && in->rs1 >= 32 && in->rs1 < 64) {
      a->hint[x] = (signed char)(in->rs1 - 32);
    }
    x = rm_fl_idx(a, in->rs1);
    if (x >= 0 && in->rd >= 32 && in->rd < 64) {
      a->hint[x] = (signed char)(in->rd - 32);
    }
    return;
  }
  if (in->kind != RM_OP || in->rs1 != in->rs2 ||
      (in->op != RISCV_OP_FSGNJ_S && in->op != RISCV_OP_FSGNJ_D)) {
    return;
  }
  x = rm_fl_idx(a, in->rs1);
  if (x >= 0 && rm_fl_freg(in, in->rd, RISCV_F_RD) >= 0) {
    a->hint[x] = (signed char)(in->rd - 32);
  }
  x = rm_fl_idx(a, in->rd);
  if (x >= 0 && rm_fl_freg(in, in->rs1, RISCV_F_RS1) >= 0) {
    a->hint[x] = (signed char)(in->rs1 - 32);
  }
}

static uint32_t rm_fl_pdefs(RmFl *a, const RmInst *in) {
  int r;
  if (in->kind == RM_CALL) {
    if (a->plive & ~RM_FL_CALLEE & ~(3u << 10)) {
      a->phys_bad = 1;
    }
    return ~RM_FL_CALLEE;
  }
  if (in->kind == RM_ENTRY) {
    if (a->plive & ~in->fmask) {
      a->phys_bad = 1;
    }
    return RM_FL_ALL;
  }
  if (in->kind == RM_MV) {
    return in->rd >= 32 && in->rd < 64 ? 1u << (in->rd - 32) : 0;
  }
  r = in->kind == RM_OP ? rm_fl_freg(in, in->rd, RISCV_F_RD) : -1;
  return r >= 0 ? 1u << r : 0;
}

static uint32_t rm_fl_puses(const RmInst *in) {
  uint32_t uses = in->kind == RM_CALL || in->kind == RM_RET ? in->fmask : 0;
  int r;
  if (in->kind == RM_MV) {
    return in->rs1 >= 32 && in->rs1 < 64 ? 1u << (in->rs1 - 32) : 0;
  }
  if (in->kind != RM_OP) {
    return uses;
  }
  r = rm_fl_freg(in, in->rs1, RISCV_F_RS1);
  uses |= r >= 0 ? 1u << r : 0;
  r = rm_fl_freg(in, in->rs2, RISCV_F_RS2);
  uses |= r >= 0 ? 1u << r : 0;
  return uses;
}

static void rm_fl_phys_step(RmFl *a, const RmInst *in, const uint64_t *live,
                            int *scratch) {
  uint32_t defs = rm_fl_pdefs(a, in);
  int regs[40];
  int n;
  int nl;
  int k;
  if ((in->kind == RM_OP || in->kind == RM_MV) && defs) {
    rm_fl_live_f(a, live, scratch, &nl);
    for (k = 0; k < nl; k++) {
      a->forbid[scratch[k]] |= defs;
    }
  }
  a->plive &= ~defs;
  n = rm_defs(in, regs);
  for (k = 0; k < n; k++) {
    int d = rm_fl_idx(a, regs[k]);
    if (d >= 0) {
      a->forbid[d] |= a->plive;
    }
  }
  if (in->kind == RM_OP && rm_float_field(in, RISCV_F_RD) &&
      rm_fl_idx(a, in->rd) >= 0) {
    a->forbid[rm_fl_idx(a, in->rd)] |= a->plive;
  }
  a->plive |= rm_fl_puses(in);
  rm_fl_hint(a, in);
}

static uint64_t rm_fl_weight(const RmBlocks *b, int k) {
  int depth = b->depth ? b->depth[k] : 0;
  uint64_t w = 1;
  while (depth-- > 0 && w < ((uint64_t)1 << 40)) {
    w *= 8;
  }
  return w;
}

static int rm_fl_build(RmFl *a) {
  RmBlocks b;
  RmLive L;
  uint64_t *live;
  int *scratch;
  int k;
  int ok = 0;
  memset(&b, 0, sizeof(b));
  memset(&L, 0, sizeof(L));
  if (!rm_blocks_build(a->m, &b) || !rm_live_build(a->m, &b, &L)) {
    rm_blocks_free(&b);
    return 0;
  }
  live = malloc((L.words + 1) * sizeof(uint64_t));
  scratch = malloc(((size_t)a->nf + 1) * sizeof(int));
  if (live && scratch) {
    for (k = 0; k < b.count; k++) {
      int i;
      memcpy(live, L.out + (size_t)k * L.words, L.words * sizeof(uint64_t));
      a->plive = 0;
      for (i = b.last[k]; i >= b.first[k]; i--) {
        rm_fl_phys_step(a, &a->m->code[i], live, scratch);
        rm_fl_inst(a, &a->m->code[i], live, scratch, rm_fl_weight(&b, k));
        rm_live_step(&a->m->code[i], live);
      }
      if (a->plive) {
        a->phys_bad = 1;
      }
    }
    ok = !a->phys_bad;
  }
  free(live);
  free(scratch);
  rm_live_free(&L);
  rm_blocks_free(&b);
  return ok;
}

static int rm_fl_k(const RmFl *a, int x) { return a->cross[x] ? 12 : 32; }

static int rm_fl_pick(const RmFl *a, const unsigned char *gone,
                      const int *degree) {
  int best = -1;
  double best_score = 0;
  int x;
  for (x = 0; x < a->nf; x++) {
    double score;
    if (gone[x]) {
      continue;
    }
    if (degree[x] < rm_fl_k(a, x)) {
      return x;
    }
    score = (double)a->cost[x] / (double)(degree[x] + 1);
    if (best < 0 || score < best_score) {
      best = x;
      best_score = score;
    }
  }
  return best;
}

static int rm_fl_order_nodes(const RmFl *a, int *stack) {
  unsigned char *gone = calloc((size_t)a->nf + 1, 1);
  int *degree = malloc(((size_t)a->nf + 1) * sizeof(int));
  int n;
  if (!gone || !degree) {
    free(gone);
    free(degree);
    return 0;
  }
  memcpy(degree, a->degree, (size_t)a->nf * sizeof(int));
  for (n = 0; n < a->nf; n++) {
    int x = rm_fl_pick(a, gone, degree);
    int y;
    gone[x] = 1;
    stack[n] = x;
    for (y = 0; y < a->nf; y++) {
      if (!gone[y] && rm_fl_adj(a, x, y)) {
        degree[y]--;
      }
    }
  }
  free(gone);
  free(degree);
  return 1;
}

static int rm_fl_partner(const RmFl *a, int x, uint32_t ok) {
  int i;
  int hinted = -1;
  for (i = 0; i < a->nmoves; i++) {
    int other = a->moves[i][0] == x   ? a->moves[i][1]
                : a->moves[i][1] == x ? a->moves[i][0]
                                      : -1;
    int c = other >= 0 ? a->color[other] : -1;
    if (c >= 0 && ((ok >> c) & 1u)) {
      return c;
    }
    if (c < 0 && other >= 0 && a->hint[other] >= 0 &&
        ((ok >> a->hint[other]) & 1u)) {
      hinted = a->hint[other];
    }
  }
  return hinted;
}

static int rm_fl_choose(RmFl *a, int x) {
  uint32_t ok = (a->cross[x] ? RM_FL_CALLEE : RM_FL_ALL) & ~a->forbid[x];
  int y;
  int c;
  int i;
  for (y = 0; y < a->nf; y++) {
    if (a->color[y] >= 0 && rm_fl_adj(a, x, y)) {
      ok &= ~(1u << a->color[y]);
    }
  }
  c = a->hint[x] >= 0 && ((ok >> a->hint[x]) & 1u) ? a->hint[x] : -1;
  if (c < 0) {
    c = rm_fl_partner(a, x, ok);
  }
  for (i = 0; c < 0 && i < 32; i++) {
    int r = rm_fl_order[i];
    if (((ok >> r) & 1u) && (!((RM_FL_CALLEE >> r) & 1u) ||
                             ((a->used >> r) & 1u))) {
      c = r;
    }
  }
  for (i = 0; c < 0 && i < 32; i++) {
    if ((ok >> rm_fl_order[i]) & 1u) {
      c = rm_fl_order[i];
    }
  }
  if (c >= 0) {
    a->used |= 1u << c;
  }
  return c;
}

static int rm_fl_color(RmFl *a, unsigned char *spill) {
  int *stack = malloc(((size_t)a->nf + 1) * sizeof(int));
  int spilled = 0;
  int n;
  if (!stack || !rm_fl_order_nodes(a, stack)) {
    free(stack);
    return -1;
  }
  for (n = 0; n < a->nf; n++) {
    a->color[n] = -1;
  }
  for (n = a->nf - 1; n >= 0; n--) {
    int x = stack[n];
    a->color[x] = rm_fl_choose(a, x);
    if (a->color[x] < 0) {
      spill[x] = 1;
      spilled++;
    }
  }
  free(stack);
  return spilled;
}

static int rm_fl_load_op(RiscvOp op) {
  return op == RISCV_OP_FLW || op == RISCV_OP_FLD;
}

static int rm_fl_store_op(RiscvOp op) {
  return op == RISCV_OP_FSW || op == RISCV_OP_FSD;
}

static RmInst rm_fl_mem(RiscvOp op, int reg, int obj, int flag) {
  RmInst t;
  memset(&t, 0, sizeof(t));
  t.kind = RM_OP;
  t.op = (unsigned char)op;
  t.rd = rm_fl_load_op(op) ? reg : RM_NONE;
  t.rs1 = RM_NONE;
  t.rs2 = rm_fl_store_op(op) ? reg : RM_NONE;
  t.obj = obj;
  t.flags = (unsigned int)flag;
  return t;
}

static int rm_fl_spill_field(RmFl *a, const unsigned char *spill,
                             const int *slot, int *field, int *fresh,
                             int *from) {
  int x = rm_fl_idx(a, *field);
  if (x < 0 || !spill[x]) {
    return -1;
  }
  if (*from != *field) {
    *from = *field;
    *fresh = rm_vreg_like(a->m, rm_origin(a->m, *field));
  }
  *field = *fresh;
  return slot[x];
}

static int rm_fl_wide(const RmFl *a, int reg) {
  int x = rm_fl_idx(a, reg);
  return x >= 0 && a->cls[a->vreg[x] - RM_VREG0] == 2;
}

static RiscvOp rm_fl_reload_op(const RmFl *a, int reg) {
  return rm_fl_wide(a, reg) ? RISCV_OP_FLD : RISCV_OP_FLW;
}

static int rm_fl_spill_inst(RmFl *a, RmFlOut *o, const unsigned char *spill,
                            const int *slot, const RmInst *in) {
  RmInst t = *in;
  RmInst mem;
  int fresh = RM_NONE;
  int from = RM_NONE;
  int dslot;
  int s1 = rm_fl_spill_field(a, spill, slot, &t.rs1, &fresh, &from);
  int f1 = fresh;
  int s2;
  fresh = RM_NONE;
  from = t.rs1 == f1 && s1 >= 0 ? in->rs1 : RM_NONE;
  if (from != RM_NONE && in->rs2 == in->rs1) {
    t.rs2 = f1;
    s2 = -1;
  } else {
    from = RM_NONE;
    s2 = rm_fl_spill_field(a, spill, slot, &t.rs2, &fresh, &from);
  }
  if (s1 >= 0) {
    mem = rm_fl_mem(rm_fl_reload_op(a, in->rs1), f1, s1, RM_F_RELOAD);
    if (!rm_fl_put(o, &mem)) {
      return 0;
    }
  }
  if (s2 >= 0) {
    mem = rm_fl_mem(rm_fl_reload_op(a, in->rs2), t.rs2, s2, RM_F_RELOAD);
    if (!rm_fl_put(o, &mem)) {
      return 0;
    }
  }
  fresh = RM_NONE;
  from = RM_NONE;
  dslot = rm_fl_spill_field(a, spill, slot, &t.rd, &fresh, &from);
  if (!rm_fl_put(o, &t)) {
    return 0;
  }
  if (dslot >= 0) {
    mem = rm_fl_mem(rm_fl_wide(a, in->rd) ? RISCV_OP_FSD : RISCV_OP_FSW, t.rd,
                    dslot, RM_F_SPILL);
    return rm_fl_put(o, &mem);
  }
  return 1;
}

static int rm_fl_spill(RmFl *a, const unsigned char *spill) {
  RmFlOut o;
  int *slot = malloc(((size_t)a->nf + 1) * sizeof(int));
  int x;
  int i;
  if (!slot) {
    return 0;
  }
  for (x = 0; x < a->nf; x++) {
    int bytes = a->cls[a->vreg[x] - RM_VREG0] == 2 ? 8 : 4;
    slot[x] = spill[x] ? rm_object(a->m, bytes, bytes, RM_OBJ_SPILL) : RM_NONE;
  }
  memset(&o, 0, sizeof(o));
  for (i = 0; i < a->m->count; i++) {
    if (!rm_fl_spill_inst(a, &o, spill, slot, &a->m->code[i])) {
      free(slot);
      free(o.out);
      return 0;
    }
  }
  free(slot);
  rm_fl_commit(a->m, &o);
  return !a->m->failed;
}

static int rm_fl_saves(RmFl *a) {
  RmFunc *m = a->m;
  uint32_t saved = a->used & RM_FL_CALLEE;
  int bytes = a->d ? 8 : 4;
  int slot[32];
  RmFlOut o;
  int at = m->count > 0 && m->code[0].kind == RM_ENTRY ? 1 : 0;
  int i;
  int r;
  RmInst t;
  if (!saved) {
    return 1;
  }
  for (r = 0; r < 32; r++) {
    slot[r] = (saved >> r) & 1u ? rm_object(m, bytes, bytes, RM_OBJ_SPILL)
                                : RM_NONE;
  }
  memset(&o, 0, sizeof(o));
  for (i = 0; i < m->count; i++) {
    for (r = 0; i == at && r < 32; r++) {
      t = rm_fl_mem(a->d ? RISCV_OP_FSD : RISCV_OP_FSW, 32 + r, slot[r], 0);
      if (slot[r] >= 0 && !rm_fl_put(&o, &t)) {
        return 0;
      }
    }
    for (r = 0; m->code[i].kind == RM_RET && r < 32; r++) {
      t = rm_fl_mem(a->d ? RISCV_OP_FLD : RISCV_OP_FLW, 32 + r, slot[r], 0);
      if (slot[r] >= 0 && !rm_fl_put(&o, &t)) {
        return 0;
      }
    }
    if (!rm_fl_put(&o, &m->code[i])) {
      return 0;
    }
  }
  rm_fl_commit(m, &o);
  return !m->failed;
}

static int rm_fl_phys(const RmFl *a, int reg) {
  int x = rm_fl_idx(a, reg);
  return x >= 0 ? 32 + a->color[x] : reg;
}

static void rm_fl_rewrite(RmFl *a) {
  RmFunc *m = a->m;
  int i;
  for (i = 0; i < m->count; i++) {
    RmInst *in = &m->code[i];
    if (in->kind == RM_MV && rm_fl_idx(a, in->rd) >= 0) {
      in->rd = rm_fl_phys(a, in->rd);
      in->rs1 = rm_fl_phys(a, in->rs1);
      if (in->rd == in->rs1) {
        in->flags |= RM_F_DEAD;
      }
      continue;
    }
    if (in->kind != RM_OP || !riscv_op_is_float((RiscvOp)in->op)) {
      continue;
    }
    in->flags &= ~(unsigned int)(RM_F_SPILL | RM_F_RELOAD);
    if (rm_float_field(in, RISCV_F_RD)) {
      in->rd = rm_fl_phys(a, in->rd);
    }
    if (rm_float_field(in, RISCV_F_RS1)) {
      in->rs1 = rm_fl_phys(a, in->rs1);
    }
    if (rm_float_field(in, RISCV_F_RS2)) {
      in->rs2 = rm_fl_phys(a, in->rs2);
    }
    if ((in->op == RISCV_OP_FSGNJ_S || in->op == RISCV_OP_FSGNJ_D) &&
        in->rd == in->rs1 && in->rs1 == in->rs2) {
      in->flags |= RM_F_DEAD;
    }
  }
  rm_compact(m);
}

typedef struct {
  RmFl *a;
  int *ident;
  int nid;
  int *slot;
  unsigned char *wide;
  int nloc;
  size_t words;
  int failed;
  char *why;
  size_t why_size;
} RmFlCheck;

static uint64_t *rm_fk_loc(const RmFlCheck *c, uint64_t *st, int loc) {
  return st + (size_t)loc * c->words;
}

static int rm_fk_where(const RmFlCheck *c, int reg) {
  int x = rm_fl_idx(c->a, reg);
  if (x >= 0) {
    return c->a->color[x];
  }
  return reg >= 32 && reg < 64 ? reg - 32 : -1;
}

static int rm_fk_id(const RmFlCheck *c, int reg) {
  if (rm_fl_idx(c->a, reg) >= 0) {
    return c->ident[rm_origin(c->a->m, reg) - RM_VREG0];
  }
  return c->nid + (reg - 32);
}

static int rm_fk_fail(RmFlCheck *c, int at, const char *what, int reg) {
  if (!c->failed) {
    snprintf(c->why, c->why_size, "float instruction %d: %s (v%d)", at, what,
             reg);
  }
  c->failed = 1;
  return 0;
}

static void rm_fk_kill(RmFlCheck *c, uint64_t *st, int id) {
  int l;
  for (l = 0; l < c->nloc; l++) {
    rm_bit_clear(rm_fk_loc(c, st, l), id);
  }
}

static void rm_fk_define(RmFlCheck *c, uint64_t *st, int reg) {
  int id = rm_fk_id(c, reg);
  uint64_t *to = rm_fk_loc(c, st, rm_fk_where(c, reg));
  rm_fk_kill(c, st, id);
  memset(to, 0, c->words * sizeof(uint64_t));
  rm_bit_set(to, id);
}

static int rm_fk_slot(const RmFlCheck *c, const RmInst *in) {
  return in->obj >= 0 && c->slot[in->obj] >= 0 ? 32 + c->slot[in->obj] : -1;
}

static int rm_fk_use(RmFlCheck *c, const uint64_t *st, int reg, int at) {
  int loc = rm_fk_where(c, reg);
  if (loc < 0 || loc >= 32) {
    return rm_fk_fail(c, at, "a float value has no register", reg);
  }
  if (!rm_bit((const uint64_t *)rm_fk_loc(c, (uint64_t *)st, loc),
              rm_fk_id(c, reg))) {
    return rm_fk_fail(c, at, "reads a float register that does not hold it",
                      reg);
  }
  return 1;
}

static int rm_fk_uses(RmFlCheck *c, const uint64_t *st, const RmInst *in,
                      int at) {
  int k;
  if (in->kind == RM_MV && rm_fk_where(c, in->rd) >= 0) {
    return rm_fk_use(c, st, in->rs1, at);
  }
  if (in->kind == RM_RET) {
    for (k = 0; k < 32; k++) {
      if (((RM_FL_CALLEE >> k) & 1u) &&
          !rm_bit((const uint64_t *)rm_fk_loc(c, (uint64_t *)st, k),
                  c->nid + k)) {
        return rm_fk_fail(c, at, "returns with a callee-saved float register "
                                 "not restored",
                          32 + k);
      }
    }
    return 1;
  }
  if (in->kind == RM_OP && (in->flags & RM_F_RELOAD) &&
      rm_fk_slot(c, in) >= 0 &&
      !rm_bit((const uint64_t *)rm_fk_loc(c, (uint64_t *)st, rm_fk_slot(c, in)),
              rm_fk_id(c, in->rd))) {
    return rm_fk_fail(c, at, "reloads a float from a slot that does not hold "
                             "it",
                      in->rd);
  }
  return (!rm_float_field(in, RISCV_F_RS1) || rm_fk_use(c, st, in->rs1, at)) &&
         (!rm_float_field(in, RISCV_F_RS2) || rm_fk_use(c, st, in->rs2, at));
}

static void rm_fk_transfer(RmFlCheck *c, uint64_t *st, const RmInst *in) {
  int slot = in->kind == RM_OP ? rm_fk_slot(c, in) : -1;
  int k;
  if (in->kind == RM_CALL) {
    for (k = 0; k < 32; k++) {
      if (!((RM_FL_CALLEE >> k) & 1u)) {
        memset(rm_fk_loc(c, st, k), 0, c->words * sizeof(uint64_t));
      }
    }
    rm_bit_set(rm_fk_loc(c, st, 10), c->nid + 10);
    rm_bit_set(rm_fk_loc(c, st, 11), c->nid + 11);
  } else if (in->kind == RM_MV && rm_fk_where(c, in->rd) >= 0) {
    uint64_t *to = rm_fk_loc(c, st, rm_fk_where(c, in->rd));
    const uint64_t *from = rm_fk_loc(c, st, rm_fk_where(c, in->rs1));
    int id = rm_fk_id(c, in->rd);
    if (to != from) {
      memcpy(to, from, c->words * sizeof(uint64_t));
    }
    for (k = 0; k < c->nloc; k++) {
      if (rm_fk_loc(c, st, k) != to) {
        rm_bit_clear(rm_fk_loc(c, st, k), id);
      }
    }
    rm_bit_set(to, id);
  } else if (in->kind == RM_OP && rm_fl_store_op((RiscvOp)in->op) &&
             slot >= 0) {
    memcpy(rm_fk_loc(c, st, slot), rm_fk_loc(c, st, rm_fk_where(c, in->rs2)),
           c->words * sizeof(uint64_t));
    for (k = 0; in->op == RISCV_OP_FSW && k < c->nid + 32; k++) {
      if (c->wide[k]) {
        rm_bit_clear(rm_fk_loc(c, st, slot), k);
      }
    }
  } else if (in->kind == RM_OP && rm_fl_load_op((RiscvOp)in->op) &&
             slot >= 0) {
    memcpy(rm_fk_loc(c, st, rm_fk_where(c, in->rd)), rm_fk_loc(c, st, slot),
           c->words * sizeof(uint64_t));
  } else if (rm_float_field(in, RISCV_F_RD)) {
    rm_fk_define(c, st, in->rd);
  }
}

static int rm_fk_block(RmFlCheck *c, const RmBlocks *b, int k, uint64_t *st,
                       int check) {
  int i;
  for (i = b->first[k]; i <= b->last[k]; i++) {
    const RmInst *in = &c->a->m->code[i];
    if (check && !rm_fk_uses(c, st, in, i)) {
      return 0;
    }
    rm_fk_transfer(c, st, in);

  }
  return 1;
}

static int rm_fk_merge(RmFlCheck *c, uint64_t *entry, unsigned char *seen,
                       const uint64_t *st, size_t cells) {
  size_t i;
  int changed = 0;
  if (!*seen) {
    memcpy(entry, st, cells * sizeof(uint64_t));
    *seen = 1;
    return 1;
  }
  for (i = 0; i < cells; i++) {
    uint64_t v = entry[i] & st[i];
    changed |= v != entry[i];
    entry[i] = v;
  }
  (void)c;
  return changed;
}

static int rm_fk_solve(RmFlCheck *c, const RmBlocks *b, uint64_t *entry,
                       unsigned char *seen, uint64_t *st, size_t cells) {
  unsigned char *queued = calloc((size_t)b->count + 1, 1);
  int k = 0;
  int j;
  if (!queued) {
    return 0;
  }
  queued[0] = 1;
  while (k < b->count) {
    if (!queued[k]) {
      k++;
      continue;
    }
    int at = k;
    queued[at] = 0;
    memcpy(st, entry + (size_t)at * cells, cells * sizeof(uint64_t));
    rm_fk_block(c, b, at, st, 0);
    for (j = 0; j < 2; j++) {
      int t = b->succ[at][j];
      if (t >= 0 && rm_fk_merge(c, entry + (size_t)t * cells, &seen[t], st,
                                cells)) {
        queued[t] = 1;
        k = t < k ? t : k;
      }
    }
  }
  free(queued);
  return 1;
}

static int rm_fk_prepare(RmFlCheck *c) {
  RmFunc *m = c->a->m;
  int count = m->nvreg - RM_VREG0;
  int i;
  c->ident = malloc(((size_t)count + 1) * sizeof(int));
  c->slot = malloc(((size_t)m->nobj + 1) * sizeof(int));
  if (!c->ident || !c->slot) {
    return 0;
  }
  for (i = 0; i < count; i++) {
    c->ident[i] = -1;
  }
  for (i = 0; i < c->a->nf; i++) {
    int o = rm_origin(m, c->a->vreg[i]) - RM_VREG0;
    if (c->ident[o] < 0) {
      c->ident[o] = c->nid++;
    }
  }
  for (i = 0; i < m->nobj; i++) {
    c->slot[i] = -1;
  }
  c->nloc = 32;
  for (i = 0; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    if (in->kind == RM_OP &&
        (rm_fl_load_op((RiscvOp)in->op) || rm_fl_store_op((RiscvOp)in->op)) &&
        in->obj >= 0 && c->slot[in->obj] < 0 &&
        m->objs[in->obj].kind == RM_OBJ_SPILL) {
      c->slot[in->obj] = c->nloc++ - 32;
    }
  }
  c->words = ((size_t)c->nid + 32 + 63) / 64;
  c->wide = calloc((size_t)c->nid + 33, 1);
  if (!c->wide) {
    return 0;
  }
  for (i = 0; i < c->a->nf; i++) {
    if (c->a->cls[c->a->vreg[i] - RM_VREG0] == 2) {
      c->wide[c->ident[rm_origin(m, c->a->vreg[i]) - RM_VREG0]] = 1;
    }
  }
  for (i = 0; i < 32; i++) {
    c->wide[c->nid + i] = (unsigned char)c->a->d;
  }
  return 1;
}

static int rm_fk_run(RmFlCheck *c, const RmBlocks *b) {
  size_t cells = (size_t)c->nloc * c->words;
  uint64_t *entry = calloc(cells * (size_t)(b->count + 1), sizeof(uint64_t));
  unsigned char *seen = calloc((size_t)b->count + 1, 1);
  uint64_t *st = calloc(cells + 1, sizeof(uint64_t));
  int ok = entry && seen && st && b->count > 0;
  int k;
  for (k = 0; ok && k < 32; k++) {
    rm_bit_set(rm_fk_loc(c, entry, k), c->nid + k);
  }
  if (ok) {
    seen[0] = 1;
    ok = rm_fk_solve(c, b, entry, seen, st, cells);
  }
  for (k = 0; ok && k < b->count; k++) {
    if (seen[k]) {
      memcpy(st, entry + (size_t)k * cells, cells * sizeof(uint64_t));
      ok = rm_fk_block(c, b, k, st, 1);
    }
  }
  free(entry);
  free(seen);
  free(st);
  return ok;
}

static int rm_fl_check(RmFl *a, char *why, size_t size) {
  RmFlCheck c;
  RmBlocks b;
  int ok;
  memset(&c, 0, sizeof(c));
  c.a = a;
  c.why = why;
  c.why_size = size;
  memset(&b, 0, sizeof(b));
  ok = rm_fk_prepare(&c) && rm_blocks_build(a->m, &b) && rm_fk_run(&c, &b);
  rm_blocks_free(&b);
  free(c.ident);
  free(c.slot);
  free(c.wide);
  if (!ok && !c.failed) {
    snprintf(why, size, "out of memory checking the float allocation");
  }
  return ok;
}

static int rm_fl_round(RmFl *a, unsigned char **spill) {
  int spilled;
  a->cls = rm_float_classes(a->m);
  if (!a->cls || !rm_fl_setup(a) || !rm_fl_build(a)) {
    return -1;
  }
  *spill = calloc((size_t)a->nf + 1, 1);
  if (!*spill) {
    return -1;
  }
  a->used = 0;
  spilled = rm_fl_color(a, *spill);
  if (spilled > 0 && !rm_fl_spill(a, *spill)) {
    return -1;
  }
  return spilled;
}

static RmInst rm_fl_word(RiscvOp op, int reg, int obj, int64_t offset) {
  RmInst t = rm_web_inst(RM_OP, op, RM_NONE, RM_NONE);
  if (op == RISCV_OP_SW || op == RISCV_OP_FSD) {
    t.rs2 = reg;
  } else {
    t.rd = reg;
  }
  t.obj = obj;
  t.imm = offset;
  return t;
}

static int rm_fl_pseudo(const RmInst *in) {
  return in->kind == RM_OP &&
         (in->op == RISCV_OP_FMV_D_X || in->op == RISCV_OP_FMV_X_D);
}

static int rm_fl_expand_one(RmFlOut *o, const RmInst *in, int obj,
                            int *stored) {
  RmInst t[3];
  int n = 0;
  int k;
  if (in->op == RISCV_OP_FMV_D_X) {
    t[n++] = rm_fl_word(RISCV_OP_SW, in->rs1, obj, 0);
    t[n++] = rm_fl_word(RISCV_OP_SW, in->rs2, obj, 4);
    t[n++] = rm_fl_word(RISCV_OP_FLD, in->rd, obj, 0);
    *stored = RM_NONE;
  } else {
    if (*stored != in->rs1) {
      t[n++] = rm_fl_word(RISCV_OP_FSD, in->rs1, obj, 0);
    }
    t[n++] = rm_fl_word(RISCV_OP_LW, in->rd, obj, in->imm ? 4 : 0);
    *stored = in->rd == in->rs1 ? RM_NONE : in->rs1;
  }
  for (k = 0; k < n; k++) {
    if (!rm_fl_put(o, &t[k])) {
      return 0;
    }
  }
  return 1;
}

static int rm_fl_expand(RmFunc *m) {
  RmFlOut o;
  int obj = RM_NONE;
  int stored = RM_NONE;
  int i;
  if (m->xlen != 32) {
    return 1;
  }
  memset(&o, 0, sizeof(o));
  for (i = 0; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    if (!rm_fl_pseudo(in)) {
      stored = RM_NONE;
      if (!rm_fl_put(&o, in)) {
        free(o.out);
        return 0;
      }
      continue;
    }
    if (obj == RM_NONE) {
      obj = rm_object(m, 8, 8, RM_OBJ_LOCAL);
    }
    if (obj < 0 || !rm_fl_expand_one(&o, in, obj, &stored)) {
      free(o.out);
      return 0;
    }
  }
  rm_fl_commit(m, &o);
  return !m->failed;
}

static int rm_fl_prepare(RmFunc *m, char *why, size_t size) {
  unsigned char *cls = rm_float_unshare(m) ? rm_float_classes(m) : NULL;
  int ok = cls && rm_float_consistent(m, cls, why, size) &&
           rm_float_pairs(m, cls);
  free(cls);
  ok = ok && rm_float_constants(m) && rm_float_direct(m);
  if (!ok || !rm_fl_expand(m)) {
    return 0;
  }
  cls = rm_float_classes(m);
  ok = cls && rm_float_consistent(m, cls, why, size) &&
       rm_float_promote(m, cls);
  free(cls);
  cls = ok ? rm_float_classes(m) : NULL;
  ok = cls && rm_float_consistent(m, cls, why, size) && rm_float_dce(m, cls);
  free(cls);
  return ok;
}

int rm_float_lower(RmFunc *m, int check, int d, char *why, size_t size) {
  RmFl a;
  int round;
  int result = 0;
  if (!rm_float_present(m)) {
    return 1;
  }
  snprintf(why, size, "the float registers could not be allocated");
  if (!rm_fl_prepare(m, why, size)) {
    return 0;
  }
  memset(&a, 0, sizeof(a));
  a.m = m;
  a.d = d;
  for (round = 0; round < RM_FL_ROUNDS; round++) {
    unsigned char *spill = NULL;
    int spilled = rm_fl_round(&a, &spill);
    free(spill);
    if (spilled == 0) {
      result = 1;
      break;
    }
    rm_fl_free(&a);
    free(a.cls);
    a.cls = NULL;
    if (spilled < 0) {
      break;
    }
  }
  if (result && !rm_fl_saves(&a)) {
    result = 0;
  }
  if (result && check && !rm_fl_check(&a, why, size)) {
    result = -1;
  }
  if (result > 0) {
    rm_fl_rewrite(&a);
  }
  rm_fl_free(&a);
  free(a.cls);
  return result;
}
