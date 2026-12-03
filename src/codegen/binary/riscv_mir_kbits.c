#include "codegen/binary/riscv_mir_opt.h"

#include "common.h"

#include <stdlib.h>
#include <string.h>

#define RM_BITS_ROUNDS 160
#define RM_BITS_JOIN 4
#define RM_BITS_DEPTH 8
#define RM_BITS_BUDGET 3000
#define RM_BITS_SCAN 1000000

static MTLC_THREAD_LOCAL int g_rm_kb_budget = 0;
static MTLC_THREAD_LOCAL int g_rm_kb_scan = 0;

static RmKb rm_kb_word(RmKb r, int xlen) {
  return xlen == 64 ? rm_kb_ext(r, 32, 1, 64) : r;
}

static RmKb rm_kb_load(RiscvOp op, int w) {
  switch (op) {
  case RISCV_OP_LBU:
    return rm_kb_ext(rm_kb_none(), 8, 0, w);
  case RISCV_OP_LHU:
    return rm_kb_ext(rm_kb_none(), 16, 0, w);
  case RISCV_OP_LWU:
    return rm_kb_ext(rm_kb_none(), 32, 0, w);
  default:
    return rm_kb_none();
  }
}

static RmKb rm_kb_imm_op(const RmInst *in, RmKb a, int w) {
  RmKb c = rm_kb_const(in->imm, w);
  int s = (int)(in->imm & (w - 1));
  switch ((RiscvOp)in->op) {
  case RISCV_OP_ADDI:
    return rm_kb_add(a, c, w);
  case RISCV_OP_ANDI:
    return rm_kb_and(a, c);
  case RISCV_OP_ORI:
    return rm_kb_or(a, c);
  case RISCV_OP_XORI:
    return rm_kb_fit(rm_kb_xor(a, c), w);
  case RISCV_OP_SLLI:
    return rm_kb_shl(a, s, w);
  case RISCV_OP_SRLI:
    return rm_kb_lshr(a, s, w);
  case RISCV_OP_SRAI:
    return rm_kb_ashr(a, s, w);
  case RISCV_OP_SLTI:
  case RISCV_OP_SLTIU:
    return rm_kb_bool(w);
  case RISCV_OP_ADDIW:
    return rm_kb_word(rm_kb_add(a, c, 32), w);
  case RISCV_OP_SLLIW:
    return rm_kb_word(rm_kb_shl(a, (int)(in->imm & 31), 32), w);
  case RISCV_OP_SRLIW:
    return rm_kb_word(rm_kb_lshr(a, (int)(in->imm & 31), 32), w);
  case RISCV_OP_SRAIW:
    return rm_kb_word(rm_kb_ashr(a, (int)(in->imm & 31), 32), w);
  default:
    return rm_kb_load((RiscvOp)in->op, w);
  }
}

static RmKb rm_kb_reg_op(const RmInst *in, RmKb a, RmKb b, int w) {
  switch ((RiscvOp)in->op) {
  case RISCV_OP_ADD:
    return rm_kb_add(a, b, w);
  case RISCV_OP_SUB:
    return rm_kb_sub(a, b, w);
  case RISCV_OP_AND:
    return rm_kb_and(a, b);
  case RISCV_OP_OR:
    return rm_kb_or(a, b);
  case RISCV_OP_XOR:
    return rm_kb_xor(a, b);
  case RISCV_OP_MUL:
    return rm_kb_mul(a, b, w);
  case RISCV_OP_SLL:
    return rm_kb_shift_by(a, b, 0, w);
  case RISCV_OP_SRL:
    return rm_kb_shift_by(a, b, 1, w);
  case RISCV_OP_SRA:
    return rm_kb_shift_by(a, b, 2, w);
  case RISCV_OP_SLT:
  case RISCV_OP_SLTU:
    return rm_kb_bool(w);
  case RISCV_OP_ADDW:
    return rm_kb_word(rm_kb_add(a, b, 32), w);
  case RISCV_OP_SUBW:
    return rm_kb_word(rm_kb_sub(a, b, 32), w);
  case RISCV_OP_MULW:
    return rm_kb_word(rm_kb_mul(a, b, 32), w);
  case RISCV_OP_SLLW:
    return rm_kb_word(rm_kb_shift_by(a, b, 0, 32), w);
  case RISCV_OP_SRLW:
    return rm_kb_word(rm_kb_shift_by(a, b, 1, 32), w);
  case RISCV_OP_SRAW:
    return rm_kb_word(rm_kb_shift_by(a, b, 2, 32), w);
  default:
    return rm_kb_none();
  }
}

static int rm_kb_has_rs2(const RmInst *in) {
  switch ((RiscvOp)in->op) {
  case RISCV_OP_ADD:
  case RISCV_OP_SUB:
  case RISCV_OP_AND:
  case RISCV_OP_OR:
  case RISCV_OP_XOR:
  case RISCV_OP_MUL:
  case RISCV_OP_SLL:
  case RISCV_OP_SRL:
  case RISCV_OP_SRA:
  case RISCV_OP_SLT:
  case RISCV_OP_SLTU:
  case RISCV_OP_ADDW:
  case RISCV_OP_SUBW:
  case RISCV_OP_MULW:
  case RISCV_OP_SLLW:
  case RISCV_OP_SRLW:
  case RISCV_OP_SRAW:
    return 1;
  default:
    return 0;
  }
}

static int rm_kb_needs(const RmInst *in) {
  if ((in->flags & (RM_F_ASM | RM_F_ASM_BLOCK | RM_F_VOLATILE | RM_F_FILL)) ||
      in->sym || in->str) {
    return -1;
  }
  switch (in->kind) {
  case RM_LI:
    return 0;
  case RM_MV:
    return (in->flags & RM_F_ARRIVES) ? -1 : 1;
  case RM_EXT:
    return 1;
  case RM_OP:
    return rm_kb_has_rs2(in) ? 2 : 1;
  default:
    return -1;
  }
}

RmKb rm_kb_inst(const RmFunc *m, const RmInst *in, RmKb a, RmKb b) {
  int w = m->xlen;
  switch (in->kind) {
  case RM_LI:
    return rm_kb_const(in->imm, w);
  case RM_MV:
    return rm_kb_fit(a, w);
  case RM_EXT:
    return in->width * 8 >= w
               ? rm_kb_fit(a, w)
               : rm_kb_ext(a, in->width * 8, !(in->flags & RM_F_UNSIGNED), w);
  case RM_OP:
    return rm_kb_fit(rm_kb_has_rs2(in) ? rm_kb_reg_op(in, a, b, w)
                                           : rm_kb_imm_op(in, a, w),
                       w);
  default:
    return rm_kb_none();
  }
}

static RmKb rm_kb_reg(const RmKb *map, const unsigned char *seen,
                          int reg, int w) {
  if (reg == RISCV_ZERO) {
    return rm_kb_const(0, w);
  }
  if (!rm_is_vreg(reg) || seen[reg - RM_VREG0] == 2) {
    return rm_kb_none();
  }
  if (!seen[reg - RM_VREG0]) {
    RmKb top;
    top.zero = rm_kb_mask(w);
    top.one = rm_kb_mask(w);
    return top;
  }
  return map[reg - RM_VREG0];
}

static RmKb rm_kb_eval(const RmFunc *m, const RmKb *map,
                           const unsigned char *seen, const RmInst *in) {
  int need = rm_kb_needs(in);
  RmKb a = rm_kb_none();
  RmKb b = rm_kb_none();
  if (need < 0) {
    return rm_kb_none();
  }
  if (need >= 1) {
    a = rm_kb_reg(map, seen, in->rs1, m->xlen);
  }
  if (need >= 2) {
    b = rm_kb_reg(map, seen, in->rs2, m->xlen);
  }
  if ((a.zero & a.one) || (b.zero & b.one)) {
    RmKb top;
    top.zero = rm_kb_mask(m->xlen);
    top.one = rm_kb_mask(m->xlen);
    return top;
  }
  return rm_kb_inst(m, in, a, b);
}

static int rm_kb_round(const RmFunc *m, RmKb *map, unsigned char *seen) {
  int changed = 0;
  int i;
  for (i = 0; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    int regs[40];
    int n = (in->flags & RM_F_DEAD) ? 0 : rm_defs(in, regs);
    int k;
    for (k = 0; k < n; k++) {
      RmKb v;
      int r = regs[k] - RM_VREG0;
      if (!rm_is_vreg(regs[k])) {
        continue;
      }
      v = n == 1 ? rm_kb_eval(m, map, seen, in) : rm_kb_none();
      if (v.zero & v.one) {
        continue;
      }
      if (seen[r]) {
        v = rm_kb_meet(v, map[r]);
      }
      if (seen[r] != 1 || v.zero != map[r].zero || v.one != map[r].one) {
        seen[r] = 1;
        map[r] = v;
        changed = 1;
      }
    }
  }
  return changed;
}

static void rm_kb_undefined(const RmFunc *m, unsigned char *seen,
                              size_t n) {
  int i;
  memset(seen, 2, n);
  for (i = 0; i < m->count; i++) {
    int regs[40];
    int c = (m->code[i].flags & RM_F_DEAD) ? 0 : rm_defs(&m->code[i], regs);
    int k;
    for (k = 0; k < c; k++) {
      if (rm_is_vreg(regs[k])) {
        seen[regs[k] - RM_VREG0] = 0;
      }
    }
  }
}

static int rm_kb_settled(const RmFunc *m, const RmKb *map,
                           const unsigned char *seen) {
  int i;
  for (i = 0; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    int regs[40];
    int n = (in->flags & RM_F_DEAD) ? 0 : rm_defs(in, regs);
    RmKb v;
    if (n != 1 || !rm_is_vreg(regs[0])) {
      continue;
    }
    v = rm_kb_eval(m, map, seen, in);
    if ((v.zero & v.one) || seen[regs[0] - RM_VREG0] != 1) {
      return 0;
    }
  }
  return 1;
}

RmKb *rm_kb_global(const RmFunc *m) {
  size_t n = (size_t)(m->nvreg - RM_VREG0) + 1;
  RmKb *map = calloc(n, sizeof(RmKb));
  unsigned char *seen = calloc(n, 1);
  int round;
  if (!map || !seen) {
    free(map);
    free(seen);
    return NULL;
  }
  rm_kb_undefined(m, seen, n);
  for (round = 0; round < RM_BITS_ROUNDS && rm_kb_round(m, map, seen);
       round++) {
  }
  if (round == RM_BITS_ROUNDS || !rm_kb_settled(m, map, seen)) {
    memset(map, 0, n * sizeof(RmKb));
  }
  free(seen);
  return map;
}

static int rm_kb_defines(const RmInst *in, int reg) {
  int regs[40];
  int n = (in->flags & RM_F_DEAD) ? 0 : rm_defs(in, regs);
  int k;
  for (k = 0; k < n; k++) {
    if (regs[k] == reg) {
      return n;
    }
  }
  return 0;
}

static RmKb rm_kb_query(const RmKbCtx *c, int reg, int block, int at,
                            int via, int depth);

static RmKb rm_kb_def(const RmKbCtx *c, int i, int via, int depth) {
  const RmInst *in = &c->m->code[i];
  int need = rm_kb_needs(in);
  int block = c->g->b.block_of[i];
  RmKb a = rm_kb_none();
  RmKb b = rm_kb_none();
  if (need < 0 || rm_kb_defines(in, in->rd) != 1) {
    return rm_kb_none();
  }
  if (need >= 1) {
    a = rm_kb_query(c, in->rs1, block, i, via, depth - 1);
  }
  if (need >= 2) {
    b = rm_kb_query(c, in->rs2, block, i, via, depth - 1);
  }
  return rm_kb_inst(c->m, in, a, b);
}

static int rm_kb_edge(const RmKbCtx *c, int from, int to, int *taken) {
  const RmInst *t = &c->m->code[c->g->b.last[from]];
  int by_label;
  int by_fall;
  if (t->kind != RM_BRANCH || (t->flags & (RM_F_TABLE | RM_F_DEAD))) {
    return 0;
  }
  by_label = c->g->b.label_block[t->obj] == to;
  by_fall = c->g->b.succ[from][1] == to;
  if (by_label == by_fall) {
    return 0;
  }
  *taken = by_label;
  return 1;
}

static RmKb rm_kb_rel(RmKb r, int eq, RmKb o, int w) {
  return eq ? rm_kb_equal(r, o, w) : rm_kb_differ(r, o, w);
}

static int rm_kb_source(const RmKbCtx *c, int t, int reg, int pred,
                          uint64_t *mask) {
  int first = c->g->b.first[pred];
  int last = c->g->b.last[pred];
  int i;
  int k;
  for (i = last - 1; i >= first; i--) {
    const RmInst *in = &c->m->code[i];
    if (rm_kb_defines(in, t)) {
      break;
    }
  }
  if (i < first) {
    return 0;
  }
  for (k = i + 1; k < last; k++) {
    if (rm_kb_defines(&c->m->code[k], reg)) {
      return 0;
    }
  }
  {
    const RmInst *in = &c->m->code[i];
    if (rm_kb_defines(in, t) != 1 || in->rs1 != reg ||
        (in->flags & (RM_F_ASM | RM_F_ASM_BLOCK | RM_F_VOLATILE))) {
      return 0;
    }
    if (in->kind == RM_MV && !(in->flags & RM_F_ARRIVES)) {
      *mask = rm_kb_mask(c->m->xlen);
      return 1;
    }
    if (in->kind == RM_OP && in->op == RISCV_OP_ANDI) {
      *mask = (uint64_t)in->imm & rm_kb_mask(c->m->xlen);
      return 1;
    }
  }
  return 0;
}

static RmKb rm_kb_through(const RmKbCtx *c, int reg, int pred, int to,
                              RmKb r, int depth) {
  const RmInst *t = &c->m->code[c->g->b.last[pred]];
  int w = c->m->xlen;
  int at = c->g->b.last[pred];
  int taken;
  int eq;
  int side;
  RiscvOp op;
  if (!rm_kb_edge(c, pred, to, &taken) || t->rs1 == t->rs2) {
    return r;
  }
  op = taken ? (RiscvOp)t->op : rm_invert((RiscvOp)t->op);
  if (op != RISCV_OP_BEQ && op != RISCV_OP_BNE) {
    return r;
  }
  eq = op == RISCV_OP_BEQ;
  for (side = 0; side < 2; side++) {
    int s = side ? t->rs2 : t->rs1;
    int o = side ? t->rs1 : t->rs2;
    uint64_t mask = 0;
    RmKb sb;
    RmKb ob;
    if (s == reg) {
      ob = rm_kb_query(c, o, pred, at, -1, depth);
      return rm_kb_rel(r, eq, ob, w);
    }
    if (!rm_is_vreg(s) || !rm_kb_source(c, s, reg, pred, &mask)) {
      continue;
    }
    sb = rm_kb_query(c, s, pred, at, -1, depth);
    ob = rm_kb_query(c, o, pred, at, -1, depth);
    sb = rm_kb_rel(sb, eq, ob, w);
    sb.zero &= mask;
    sb.one &= mask;
    return rm_kb_join(r, sb);
  }
  return r;
}

static RmKb rm_kb_global_of(const RmKbCtx *c, int reg) {
  if (reg == RISCV_ZERO) {
    return rm_kb_const(0, c->m->xlen);
  }
  if (!c->global || !rm_is_vreg(reg)) {
    return rm_kb_none();
  }
  return c->global[reg - RM_VREG0];
}

static RmKb rm_kb_query(const RmKbCtx *c, int reg, int block, int at,
                            int via, int depth) {
  int first = c->g->b.first[block];
  RmKb g = rm_kb_global_of(c, reg);
  RmKb r;
  int p;
  int n;
  int i;
  if (reg == RISCV_ZERO || !rm_is_vreg(reg)) {
    return g;
  }
  for (i = at - 1; i >= first; i--) {
    if (g_rm_kb_scan-- <= 0) {
      return g;
    }
    if (rm_kb_defines(&c->m->code[i], reg)) {
      return depth > 0 && g_rm_kb_budget-- > 0
                 ? rm_kb_join(rm_kb_def(c, i, via, depth), g)
                 : g;
    }
  }
  n = via >= 0 ? 1 : rm_cfg_pred_count(c->g, block);
  if (depth <= 0 || n < 1 || n > RM_BITS_JOIN || g_rm_kb_budget-- <= 0) {
    return g;
  }
  for (i = 0; i < n; i++) {
    RmKb one;
    p = via >= 0 ? via : c->g->pred_list[c->g->pred_start[block] + i];
    one = rm_kb_query(c, reg, p, c->g->b.last[p] + 1, -1, depth - 1);
    one = rm_kb_through(c, reg, p, block, one, depth - 1);
    r = i ? rm_kb_meet(r, one) : one;
  }
  return rm_kb_join(r, g);
}

RmKb rm_kb_at(const RmKbCtx *c, int reg, int i, int via) {
  g_rm_kb_budget = RM_BITS_BUDGET;
  g_rm_kb_scan = RM_BITS_SCAN;
  return rm_kb_query(c, reg, c->g->b.block_of[i], i, via, RM_BITS_DEPTH);
}

RmKb rm_kb_result(const RmKbCtx *c, int i) {
  g_rm_kb_budget = RM_BITS_BUDGET;
  g_rm_kb_scan = RM_BITS_SCAN;
  return rm_kb_join(rm_kb_def(c, i, -1, RM_BITS_DEPTH),
                      rm_kb_global_of(c, c->m->code[i].rd));
}

static int rm_kb_small(int64_t v) { return v >= -2048 && v < 2048; }

static int64_t rm_kb_value(RmKb r, int w) {
  return w == 32 ? (int64_t)(int32_t)(uint32_t)r.one : (int64_t)r.one;
}

static int rm_kb_copies(const RmKbCtx *c, const RmInst *in, int i,
                          int *from) {
  int w = c->m->xlen;
  uint64_t m = rm_kb_mask(w);
  RmKb a = rm_kb_at(c, in->rs1, i, -1);
  *from = in->rs1;
  if (in->kind == RM_EXT && in->width * 8 < w) {
    uint64_t high = m & ~rm_kb_mask(in->width * 8 - 1);
    if (in->flags & RM_F_UNSIGNED) {
      high = m & ~rm_kb_mask(in->width * 8);
      return (a.zero & high) == high;
    }
    return (a.zero & high) == high || (a.one & high) == high;
  }
  if (in->kind != RM_OP) {
    return 0;
  }
  if (in->op == RISCV_OP_ANDI) {
    return (~a.zero & m & ~(uint64_t)in->imm) == 0;
  }
  if (in->op == RISCV_OP_AND) {
    RmKb b = rm_kb_at(c, in->rs2, i, -1);
    if ((~a.zero & ~b.one & m) == 0) {
      return 1;
    }
    *from = in->rs2;
    return (~b.zero & ~a.one & m) == 0;
  }
  return 0;
}

static int rm_kb_fold_one(const RmKbCtx *c, RmInst *in, int i) {
  int from;
  RmKb r;
  if (in->flags & RM_F_DEAD || !rm_is_vreg(in->rd) ||
      (in->kind != RM_OP && in->kind != RM_EXT) ||
      rm_kb_needs(in) < 0 || rm_kb_defines(in, in->rd) != 1) {
    return 0;
  }
  r = rm_kb_result(c, i);
  if (rm_kb_known(r, c->m->xlen) &&
      rm_kb_small(rm_kb_value(r, c->m->xlen))) {
    rm_fill(in, RM_LI, RISCV_OP_INVALID, in->rd, RM_NONE, RM_NONE,
            rm_kb_value(r, c->m->xlen), RM_NONE);
    return 1;
  }
  if (rm_kb_copies(c, in, i, &from)) {
    rm_fill(in, RM_MV, RISCV_OP_INVALID, in->rd, from, RM_NONE, 0, RM_NONE);
    return 1;
  }
  return 0;
}

int rm_fold_known_bits(RmFunc *m) {
  RmCfg g;
  RmKbCtx c;
  RmKb *global;
  int changed = 0;
  int i;
  if ((m->xlen != 32 && m->xlen != 64) || m->thrifty) {
    return 0;
  }
  global = rm_kb_global(m);
  if (!global) {
    return 0;
  }
  if (!rm_cfg_build(m, &g)) {
    free(global);
    return 0;
  }
  c.m = m;
  c.g = &g;
  c.global = global;
  for (i = 0; i < m->count; i++) {
    changed |= rm_kb_fold_one(&c, &m->code[i], i);
  }
  rm_cfg_free(&g);
  free(global);
  return changed;
}
