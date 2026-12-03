#include "codegen/binary/riscv_mir_opt.h"
#include "codegen/binary/riscv_mir_objective.h"
#include "codegen/binary/riscv_mir_prog.h"

#include <stdlib.h>
#include <string.h>

#define RM_SIMPLIFY_ROUNDS 4

typedef struct {
  RmFunc *m;
  int *defs;
  int *uses;
  int *def_at;
  size_t cap;
  int changed;
} RmSimp;

static int rm_simp_room(RmSimp *x) {
  size_t need = (size_t)(x->m->nvreg - RM_VREG0) + 1;
  int *a;
  int *b;
  int *c;
  if (need <= x->cap) {
    return 1;
  }
  a = realloc(x->defs, need * sizeof(int));
  if (a) {
    x->defs = a;
  }
  b = realloc(x->uses, need * sizeof(int));
  if (b) {
    x->uses = b;
  }
  c = realloc(x->def_at, need * sizeof(int));
  if (c) {
    x->def_at = c;
  }
  if (!a || !b || !c) {
    return 0;
  }
  x->cap = need;
  return 1;
}

static void rm_simp_count(RmSimp *x) {
  int n = x->m->nvreg - RM_VREG0;
  int i;
  if (!rm_simp_room(x)) {
    x->m->failed = 1;
    return;
  }
  memset(x->defs, 0, (size_t)n * sizeof(int));
  memset(x->uses, 0, (size_t)n * sizeof(int));
  for (i = 0; i < x->m->count; i++) {
    const RmInst *in = &x->m->code[i];
    int regs[40];
    int c;
    int k;
    if (in->flags & RM_F_DEAD) {
      continue;
    }
    c = rm_defs(in, regs);
    for (k = 0; k < c; k++) {
      if (rm_is_vreg(regs[k])) {
        x->defs[regs[k] - RM_VREG0]++;
        x->def_at[regs[k] - RM_VREG0] = i;
      }
    }
    c = rm_uses(in, regs);
    for (k = 0; k < c; k++) {
      if (rm_is_vreg(regs[k])) {
        x->uses[regs[k] - RM_VREG0]++;
      }
    }
  }
}

static const RmInst *rm_simp_def(const RmSimp *x, int reg) {
  const RmInst *in;
  if (!rm_is_vreg(reg) || x->defs[reg - RM_VREG0] != 1) {
    return NULL;
  }
  in = &x->m->code[x->def_at[reg - RM_VREG0]];
  return (in->flags & (RM_F_DEAD | RM_F_VOLATILE)) ? NULL : in;
}

static int rm_simp_is_zero(const RmSimp *x, int reg) {
  const RmInst *d = rm_simp_def(x, reg);
  return d && d->kind == RM_LI && d->imm == 0;
}

static int rm_simp_reads_regs(const RmInst *in) {
  if (in->kind == RM_BRANCH) {
    return 1;
  }
  if (in->kind != RM_OP) {
    return 0;
  }
  switch (riscv_op_info((RiscvOp)in->op)->format) {
  case RISCV_FMT_R:
  case RISCV_FMT_I:
  case RISCV_FMT_SHIFT:
  case RISCV_FMT_UNARY:
    return 1;
  default:
    return 0;
  }
}

static void rm_simp_zero_operands(RmSimp *x, RmInst *in) {
  if (!rm_simp_reads_regs(in)) {
    return;
  }
  if (in->rs1 != RISCV_ZERO && rm_simp_is_zero(x, in->rs1)) {
    in->rs1 = RISCV_ZERO;
    x->changed = 1;
  }
  if (in->rs2 != RISCV_ZERO && rm_simp_is_zero(x, in->rs2)) {
    in->rs2 = RISCV_ZERO;
    x->changed = 1;
  }
}

static void rm_simp_to_zero(RmSimp *x, RmInst *in) {
  in->kind = RM_LI;
  in->op = 0;
  in->rs1 = RM_NONE;
  in->rs2 = RM_NONE;
  in->imm = 0;
  x->changed = 1;
}

static int rm_simp_shift_of_zero(const RmInst *in) {
  switch ((RiscvOp)in->op) {
  case RISCV_OP_SLL:
  case RISCV_OP_SRL:
  case RISCV_OP_SRA:
  case RISCV_OP_SLLI:
  case RISCV_OP_SRLI:
  case RISCV_OP_SRAI:
  case RISCV_OP_SLLW:
  case RISCV_OP_SRLW:
  case RISCV_OP_SRAW:
  case RISCV_OP_SLLIW:
  case RISCV_OP_SRLIW:
  case RISCV_OP_SRAIW:
  case RISCV_OP_ANDI:
  case RISCV_OP_MUL:
  case RISCV_OP_MULH:
  case RISCV_OP_MULHU:
    return in->rs1 == RISCV_ZERO;
  default:
    return 0;
  }
}

static int rm_simp_stable(const RmSimp *x, int from, int to, int reg) {
  int i;
  for (i = from + 1; i < to; i++) {
    const RmInst *in = &x->m->code[i];
    int regs[40];
    int n;
    int k;
    if (in->kind == RM_LABEL || rm_ends_block(in) || in->kind == RM_ENTRY) {
      return 0;
    }
    n = rm_defs(in, regs);
    for (k = 0; k < n; k++) {
      if (regs[k] == reg) {
        return 0;
      }
    }
  }
  return 1;
}

static void rm_simp_masks(RmSimp *x, RmInst *in, int at) {
  const RmInst *f = rm_simp_def(x, in->rs1);
  int d;
  if (in->op != RISCV_OP_ANDI || !f || f->kind != RM_OP ||
      f->op != RISCV_OP_ANDI) {
    return;
  }
  d = (int)(f - x->m->code);
  if (d >= at || !rm_simp_stable(x, d, at, f->rs1)) {
    return;
  }
  in->rs1 = f->rs1;
  in->imm &= f->imm;
  x->changed = 1;
  if (in->imm == 0) {
    rm_simp_to_zero(x, in);
  }
}

static RmInst *rm_simp_single(RmSimp *x, int reg, int at) {
  RmInst *f;
  int d;
  if (!rm_is_vreg(reg) || x->defs[reg - RM_VREG0] != 1 ||
      x->uses[reg - RM_VREG0] != 1) {
    return NULL;
  }
  d = x->def_at[reg - RM_VREG0];
  f = &x->m->code[d];
  if (d >= at || f->kind != RM_OP || (f->flags & (RM_F_DEAD | RM_F_VOLATILE))) {
    return NULL;
  }
  return f;
}

static int rm_simp_width(int64_t mask) {
  int w = 0;
  while (w < 63 && (mask >> w) != 0) {
    w++;
  }
  return w;
}

static void rm_simp_demand(RmSimp *x, RmInst *in, int at) {
  RmInst *f;
  int k;
  if (in->op != RISCV_OP_ANDI || in->imm < 0) {
    return;
  }
  f = rm_simp_single(x, in->rs1, at);
  if (!f || (f->op != RISCV_OP_OR && f->op != RISCV_OP_XOR &&
             f->op != RISCV_OP_ADD)) {
    return;
  }
  for (k = 0; k < 2; k++) {
    int shifted = k ? f->rs1 : f->rs2;
    int other = k ? f->rs2 : f->rs1;
    RmInst *s = rm_simp_single(x, shifted, (int)(f - x->m->code));
    int d = (int)(f - x->m->code);
    if (s && s->op == RISCV_OP_SLLI &&
        s->imm >= rm_simp_width(in->imm) && rm_simp_stable(x, d, at, other)) {
      in->rs1 = other;
      f->flags |= RM_F_DEAD;
      s->flags |= RM_F_DEAD;
      x->changed = 1;
      return;
    }
  }
}

static RmInst *rm_field_mask(RmSimp *x, int reg, int at, int64_t *mask) {
  RmInst *f;
  int d;
  if (!rm_is_vreg(reg) || x->defs[reg - RM_VREG0] != 1 ||
      x->uses[reg - RM_VREG0] != 1) {
    return NULL;
  }
  d = x->def_at[reg - RM_VREG0];
  f = &x->m->code[d];
  if (d >= at || (f->flags & (RM_F_DEAD | RM_F_VOLATILE))) {
    return NULL;
  }
  if (f->kind == RM_OP && f->op == RISCV_OP_ANDI) {
    *mask = f->imm;
    return f;
  }
  if (f->kind == RM_EXT && f->width == 1 && (f->flags & RM_F_UNSIGNED)) {
    *mask = 255;
    return f;
  }
  return NULL;
}

static int rm_field_shift(RiscvOp op) {
  return op == RISCV_OP_SRLI || op == RISCV_OP_SRAI || op == RISCV_OP_SRLIW ||
         op == RISCV_OP_SRAIW;
}

static int rm_field_fits(int64_t scaled) {
  return scaled >= -2048 && scaled <= 2047;
}

static void rm_field_apply(RmSimp *x, RmInst *in, RmInst *f, RmInst *g,
                           int64_t scaled) {
  int64_t a = g->imm;
  int64_t s = in->imm;
  in->op = RISCV_OP_ANDI;
  in->imm = scaled;
  f->flags |= RM_F_DEAD;
  if (a == s) {
    in->rs1 = g->rs1;
    g->flags |= RM_F_DEAD;
  } else if (a < s) {
    in->rs1 = g->rd;
    g->op = RISCV_OP_SLLI;
    g->imm = s - a;
  } else {
    in->rs1 = g->rd;
    g->imm = a - s;
  }
  x->m->fields++;
  x->changed = 1;
}

static void rm_simp_field(RmSimp *x, RmInst *in, int at) {
  int64_t mask = 0;
  int64_t scaled;
  RmInst *f;
  RmInst *g;
  int d;
  if (in->op != RISCV_OP_SLLI || rm_pass_skipped("field")) {
    return;
  }
  f = rm_field_mask(x, in->rs1, at, &mask);
  if (!f || f->rs1 == in->rs1) {
    return;
  }
  d = (int)(f - x->m->code);
  g = rm_simp_single(x, f->rs1, d);
  scaled = (int64_t)((uint64_t)mask << in->imm);
  if (!g || !rm_field_shift((RiscvOp)g->op) || !rm_field_fits(scaled) ||
      (scaled >> in->imm) != mask) {
    return;
  }
  if (g->imm <= in->imm && scaled < 0) {
    return;
  }
  if (g->imm == in->imm &&
      !rm_simp_stable(x, (int)(g - x->m->code), at, g->rs1)) {
    return;
  }
  rm_field_apply(x, in, f, g, scaled);
}

static void rm_simp_branch(RmSimp *x, RmInst *in) {
  if (in->rs1 != RISCV_ZERO || in->rs2 != RISCV_ZERO) {
    return;
  }
  if (in->op == RISCV_OP_BEQ || in->op == RISCV_OP_BGE ||
      in->op == RISCV_OP_BGEU) {
    in->kind = RM_JUMP;
    in->op = 0;
    in->rs1 = RM_NONE;
    in->rs2 = RM_NONE;
  } else {
    in->flags |= RM_F_DEAD;
  }
  x->changed = 1;
}

static void rm_simp_visit(RmSimp *x, RmInst *in, int at) {
  if (in->flags & (RM_F_DEAD | RM_F_VOLATILE)) {
    return;
  }
  rm_simp_zero_operands(x, in);
  if (in->kind == RM_BRANCH) {
    rm_simp_branch(x, in);
    return;
  }
  if (in->kind != RM_OP) {
    return;
  }
  if (rm_simp_shift_of_zero(in) ||
      ((in->op == RISCV_OP_SUB || in->op == RISCV_OP_XOR ||
        in->op == RISCV_OP_SUBW) &&
       in->rs1 == in->rs2 && in->rs1 >= 0)) {
    rm_simp_to_zero(x, in);
    return;
  }
  rm_simp_masks(x, in, at);
  if (in->kind == RM_OP) {
    rm_simp_demand(x, in, at);
  }
  if (in->kind == RM_OP && !(in->flags & RM_F_DEAD)) {
    rm_simp_field(x, in, at);
  }
}

static int rm_simp_referenced(const RmFunc *m, int label) {
  int i;
  for (i = 0; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    if ((in->kind == RM_JUMP || in->kind == RM_BRANCH) && in->obj == label &&
        !(in->flags & RM_F_DEAD)) {
      return 1;
    }
  }
  return 0;
}

static void rm_simp_unreachable(RmSimp *x) {
  RmFunc *m = x->m;
  int i;
  int dead = 0;
  for (i = 0; i < m->count; i++) {
    RmInst *in = &m->code[i];
    if (in->flags & RM_F_DEAD) {
      continue;
    }
    if (in->kind == RM_LABEL) {
      if (!rm_simp_referenced(m, in->obj)) {
        in->flags |= RM_F_DEAD;
        x->changed = 1;
        continue;
      }
      dead = 0;
    } else if (dead && in->kind != RM_ENTRY) {
      in->flags |= RM_F_DEAD;
      x->changed = 1;
      continue;
    }
    if (in->kind == RM_JUMP || in->kind == RM_RET) {
      dead = 1;
    }
  }
}

#define RM_FUSE_ARGS 4
#define RM_FUSE_LIMIT 16

static int rm_fuse_arg(const RmInst *in, int *reg) {
  if ((in->kind != RM_MV && in->kind != RM_LI) || rm_is_vreg(in->rd) ||
      in->rd < RISCV_A0 || in->rd >= RISCV_A0 + RM_FUSE_ARGS ||
      (in->flags & RM_F_DEAD)) {
    return 0;
  }
  *reg = in->rd;
  return 1;
}

static int rm_fuse_same_arg(const RmInst *a, const RmInst *b) {
  return a->kind == b->kind && a->rd == b->rd &&
         (a->kind == RM_LI ? a->imm == b->imm : a->rs1 == b->rs1);
}

static int rm_fuse_args(const RmFunc *m, int call) {
  int seen = 0;
  int k;
  for (k = 1; k <= RM_FUSE_ARGS; k++) {
    int reg;
    if (call - k < 0 || !rm_fuse_arg(&m->code[call - k], &reg) ||
        (seen & (1 << (reg - RISCV_A0)))) {
      return 0;
    }
    seen |= 1 << (reg - RISCV_A0);
  }
  return 1;
}

static int rm_fuse_match(const RmSimp *x, int a, int b) {
  const RmFunc *m = x->m;
  int k;
  if (m->code[b].kind != RM_CALL || !(m->code[b].flags & RM_F_ROUTINE) ||
      (m->code[b].flags & RM_F_DEAD) || !m->code[b].sym ||
      strcmp(m->code[a].sym, m->code[b].sym) != 0 || !rm_fuse_args(m, b)) {
    return 0;
  }
  for (k = 1; k <= RM_FUSE_ARGS; k++) {
    const RmInst *pa = &m->code[a - k];
    const RmInst *pb = &m->code[b - k];
    if (!rm_fuse_same_arg(pa, pb) ||
        (pa->kind == RM_MV && !rm_simp_stable(x, a, b - RM_FUSE_ARGS,
                                              pa->rs1))) {
      return 0;
    }
  }
  return 1;
}

static int rm_fuse_partner(const RmSimp *x, int a) {
  const RmFunc *m = x->m;
  int j;
  for (j = a + 1; j < m->count; j++) {
    const RmInst *in = &m->code[j];
    if (in->flags & RM_F_DEAD) {
      continue;
    }
    if (in->kind == RM_CALL) {
      return rm_fuse_match(x, a, j) ? j : -1;
    }
    if (in->kind == RM_LABEL || rm_ends_block(in)) {
      return -1;
    }
  }
  return -1;
}

static int rm_fuse_reads(const RmInst *in) {
  return in->kind == RM_MV && !(in->flags & RM_F_DEAD) &&
         in->rs1 >= RISCV_A0 && in->rs1 < RISCV_A0 + RM_FUSE_ARGS &&
         rm_is_vreg(in->rd);
}

static int rm_fuse_apply(RmFunc *m, int a, int b) {
  int keep[RM_FUSE_ARGS];
  RmInst copy;
  int j;
  int k;
  for (k = 0; k < RM_FUSE_ARGS; k++) {
    keep[k] = RM_NONE;
  }
  for (j = b + 1; j < m->count && rm_fuse_reads(&m->code[j]); j++) {
    int r = m->code[j].rs1 - RISCV_A0;
    if (keep[r] == RM_NONE && (keep[r] = rm_vreg(m)) == RM_NONE) {
      return 0;
    }
    m->code[j].rs1 = keep[r];
  }
  for (k = 0; k <= RM_FUSE_ARGS; k++) {
    m->code[b - k].flags |= RM_F_DEAD;
  }
  for (k = 0; k < RM_FUSE_ARGS; k++) {
    if (keep[k] == RM_NONE) {
      continue;
    }
    memset(&copy, 0, sizeof(copy));
    copy.kind = RM_MV;
    copy.rd = keep[k];
    copy.rs1 = RISCV_A0 + k;
    copy.rs2 = RM_NONE;
    copy.obj = RM_NONE;
    if (!rm_insert(m, a + 1, &copy)) {
      return 0;
    }
  }
  return 1;
}

static int rm_fuse_once(RmSimp *x, int *fused) {
  RmFunc *m = x->m;
  int i;
  *fused = 0;
  rm_simp_count(x);
  for (i = 0; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    int partner;
    if (in->kind != RM_CALL || !(in->flags & RM_F_ROUTINE) || !in->sym ||
        (in->flags & RM_F_DEAD) || !rm_fuse_args(m, i)) {
      continue;
    }
    partner = rm_fuse_partner(x, i);
    if (partner > 0) {
      *fused = 1;
      if (!rm_fuse_apply(m, i, partner)) {
        return 0;
      }
      rm_compact(m);
      return 1;
    }
  }
  return 1;
}

static int rm_fuse_routines(RmSimp *x) {
  int k;
  int fused = 1;
  for (k = 0; k < RM_FUSE_LIMIT && fused; k++) {
    if (!rm_fuse_once(x, &fused)) {
      return 0;
    }
  }
  return 1;
}

static RiscvOp rm_divmod_partner(RiscvOp op) {
  switch (op) {
  case RISCV_OP_REM:
    return RISCV_OP_DIV;
  case RISCV_OP_REMU:
    return RISCV_OP_DIVU;
  case RISCV_OP_REMW:
    return RISCV_OP_DIVW;
  case RISCV_OP_REMUW:
    return RISCV_OP_DIVUW;
  default:
    return RISCV_OP_INVALID;
  }
}

static int rm_same_value(const RmSimp *x, int a, int b) {
  const RmInst *da;
  const RmInst *db;
  if (a == b) {
    return 1;
  }
  da = rm_simp_def(x, a);
  db = rm_simp_def(x, b);
  return da && db && da->kind == RM_LI && db->kind == RM_LI &&
         da->imm == db->imm;
}

static int rm_divmod_find(const RmSimp *x, int at, RiscvOp div) {
  const RmInst *r = &x->m->code[at];
  int j;
  for (j = at + 1; j < x->m->count; j++) {
    const RmInst *in = &x->m->code[j];
    if (in->flags & RM_F_DEAD) {
      continue;
    }
    if (in->kind == RM_OP && in->op == div && in->rs1 == r->rs1 &&
        rm_same_value(x, in->rs2, r->rs2) && rm_is_vreg(in->rd)) {
      return rm_simp_stable(x, at, j, r->rs1) &&
                     rm_simp_stable(x, at, j, r->rs2)
                 ? j
                 : -1;
    }
    if (in->kind == RM_LABEL || rm_ends_block(in) || in->kind == RM_CALL) {
      return -1;
    }
  }
  return -1;
}

static int rm_divmod(RmSimp *x, int at) {
  RmFunc *m = x->m;
  RmInst in = m->code[at];
  RiscvOp div = rm_divmod_partner((RiscvOp)in.op);
  RmInst q;
  RmInst prod;
  int j;
  int t;
  if (div == RISCV_OP_INVALID || in.kind != RM_OP || !rm_is_vreg(in.rd) ||
      (in.flags & (RM_F_DEAD | RM_F_VOLATILE)) || in.rs1 == in.rd ||
      in.rs2 == in.rd) {
    return 0;
  }
  j = rm_divmod_find(x, at, div);
  if (j < 0) {
    return 0;
  }
  t = rm_vreg(m);
  q = in;
  q.op = (unsigned char)div;
  q.rd = rm_vreg(m);
  if (t == RM_NONE || q.rd == RM_NONE) {
    return -1;
  }
  prod = in;
  prod.op = (unsigned char)(m->xlen == 64 && (div == RISCV_OP_DIVW ||
                                              div == RISCV_OP_DIVUW)
                                ? RISCV_OP_MULW
                                : RISCV_OP_MUL);
  prod.rd = t;
  prod.rs1 = q.rd;
  m->code[at].op = (unsigned char)(prod.op == RISCV_OP_MULW ? RISCV_OP_SUBW
                                                            : RISCV_OP_SUB);
  m->code[at].rs2 = t;
  m->code[j].kind = RM_MV;
  m->code[j].op = 0;
  m->code[j].rs1 = q.rd;
  m->code[j].rs2 = RM_NONE;
  if (!rm_insert(m, at, &prod) || !rm_insert(m, at, &q)) {
    return -1;
  }
  return 1;
}

static int rm_divmods(RmSimp *x) {
  int i;
  int k;
  if (rm_objective() == RM_OBJECTIVE_SIZE) {
    return 1;
  }
  for (k = 0; k < RM_FUSE_LIMIT; k++) {
    int done = 0;
    rm_simp_count(x);
    for (i = 0; i < x->m->count && !done; i++) {
      done = rm_divmod(x, i);
      if (done < 0) {
        return 0;
      }
    }
    if (!done) {
      return 1;
    }
    rm_compact(x->m);
  }
  return 1;
}

static int rm_simp_round(RmSimp *x) {
  int i;
  x->changed = 0;
  rm_simp_count(x);
  for (i = 0; i < x->m->count; i++) {
    rm_simp_visit(x, &x->m->code[i], i);
  }
  rm_simp_unreachable(x);
  if (x->changed) {
    rm_compact(x->m);
  }
  return x->changed;
}

int rm_simplify(RmFunc *m) {
  RmSimp x;
  size_t n = (size_t)(m->nvreg - RM_VREG0) + 1;
  int round;
  int any = 0;
  memset(&x, 0, sizeof(x));
  x.m = m;
  m->fields = 0;
  x.defs = malloc(n * sizeof(int));
  x.uses = malloc(n * sizeof(int));
  x.def_at = malloc(n * sizeof(int));
  x.cap = n;
  if (!x.defs || !x.uses || !x.def_at) {
    free(x.defs);
    free(x.uses);
    free(x.def_at);
    return 0;
  }
  for (round = 0; round < RM_SIMPLIFY_ROUNDS && rm_simp_round(&x); round++) {
    any = 1;
  }
  if (!rm_fuse_routines(&x) || !rm_divmods(&x)) {
    any = -1;
  }
  free(x.defs);
  free(x.uses);
  free(x.def_at);
  return any >= 0 && !m->failed && (!any || rm_adce(m) >= 0);
}
