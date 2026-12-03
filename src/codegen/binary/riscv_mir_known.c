#include "codegen/binary/riscv_mir_opt.h"

#include "common.h"

#include <stdlib.h>
#include <string.h>

#define RM_KNOWN 48
#define RM_KNOWN_LABELS 4096

typedef struct {
  int reg[RM_KNOWN];
  int64_t value[RM_KNOWN];
  int count;
  int xlen;
} RmKnown;

typedef struct {
  RmKnown now;
  RmKnown *at;
  int *pending;
  unsigned char *met;
  int live;
} RmFlow;

static MTLC_THREAD_LOCAL int64_t *g_rm_known_fixed = NULL;
static MTLC_THREAD_LOCAL unsigned char *g_rm_known_has = NULL;
static MTLC_THREAD_LOCAL int g_rm_known_regs = 0;

static int64_t rm_known_wrap(const RmKnown *t, int64_t v, int word) {
  return t->xlen == 32 || word ? (int64_t)(int32_t)v : v;
}

static int rm_known_get(const RmKnown *t, int reg, int64_t *value) {
  int k;
  if (reg == RISCV_ZERO) {
    *value = 0;
    return 1;
  }
  for (k = 0; k < t->count; k++) {
    if (t->reg[k] == reg) {
      *value = t->value[k];
      return 1;
    }
  }
  k = reg - RM_VREG0;
  if (g_rm_known_has && rm_is_vreg(reg) && k < g_rm_known_regs &&
      g_rm_known_has[k] == 1) {
    *value = g_rm_known_fixed[k];
    return 1;
  }
  return 0;
}

static void rm_known_fixed_open(const RmFunc *m) {
  int n = m->nvreg - RM_VREG0;
  int i;
  g_rm_known_regs = n > 0 ? n : 0;
  g_rm_known_has = calloc((size_t)g_rm_known_regs + 1, 1);
  g_rm_known_fixed = calloc((size_t)g_rm_known_regs + 1, sizeof(int64_t));
  if (!g_rm_known_has || !g_rm_known_fixed) {
    free(g_rm_known_has);
    free(g_rm_known_fixed);
    g_rm_known_has = NULL;
    g_rm_known_fixed = NULL;
    return;
  }
  for (i = 0; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    int regs[40];
    int d = (in->flags & RM_F_DEAD) ? 0 : rm_defs(in, regs);
    int k;
    for (k = 0; k < d; k++) {
      int v = regs[k] - RM_VREG0;
      if (!rm_is_vreg(regs[k]) || v >= g_rm_known_regs) {
        continue;
      }
      if (g_rm_known_has[v] == 0 && in->kind == RM_LI) {
        g_rm_known_has[v] = 1;
        g_rm_known_fixed[v] =
            m->xlen == 32 ? (int64_t)(int32_t)in->imm : in->imm;
      } else {
        g_rm_known_has[v] = 2;
      }
    }
  }
}

static void rm_known_fixed_close(void) {
  free(g_rm_known_has);
  free(g_rm_known_fixed);
  g_rm_known_has = NULL;
  g_rm_known_fixed = NULL;
  g_rm_known_regs = 0;
}

static void rm_known_drop(RmKnown *t, int reg) {
  int k;
  for (k = 0; k < t->count; k++) {
    if (t->reg[k] == reg) {
      int rest = t->count - k - 1;
      memmove(&t->reg[k], &t->reg[k + 1], (size_t)rest * sizeof(t->reg[0]));
      memmove(&t->value[k], &t->value[k + 1],
              (size_t)rest * sizeof(t->value[0]));
      t->count--;
      return;
    }
  }
}

static void rm_known_set(RmKnown *t, int reg, int64_t value) {
  rm_known_drop(t, reg);
  if (t->count == RM_KNOWN) {
    rm_known_drop(t, t->reg[0]);
  }
  t->reg[t->count] = reg;
  t->value[t->count] = value;
  t->count++;
}

static void rm_known_meet(RmKnown *into, const RmKnown *other) {
  int k = 0;
  while (k < into->count) {
    int64_t value;
    if (rm_known_get(other, into->reg[k], &value) &&
        value == into->value[k]) {
      k++;
    } else {
      rm_known_drop(into, into->reg[k]);
    }
  }
}

static int rm_known_sum(const RmKnown *t, RiscvOp op, int64_t a, int64_t b,
                        int64_t *out) {
  uint64_t ua = (uint64_t)a;
  uint64_t ub = (uint64_t)b;
  switch (op) {
  case RISCV_OP_ADD:
  case RISCV_OP_ADDI:
    *out = rm_known_wrap(t, (int64_t)(ua + ub), 0);
    return 1;
  case RISCV_OP_ADDW:
  case RISCV_OP_ADDIW:
    *out = rm_known_wrap(t, (int64_t)(ua + ub), 1);
    return 1;
  case RISCV_OP_SUB:
    *out = rm_known_wrap(t, (int64_t)(ua - ub), 0);
    return 1;
  case RISCV_OP_SUBW:
    *out = rm_known_wrap(t, (int64_t)(ua - ub), 1);
    return 1;
  case RISCV_OP_MUL:
    *out = rm_known_wrap(t, (int64_t)(ua * ub), 0);
    return 1;
  case RISCV_OP_MULW:
    *out = rm_known_wrap(t, (int64_t)(ua * ub), 1);
    return 1;
  default:
    return 0;
  }
}

static int rm_known_logic(const RmKnown *t, RiscvOp op, int64_t a, int64_t b,
                         int64_t *out) {
  uint64_t ua = (uint64_t)a;
  uint64_t ub = (uint64_t)b;
  switch (op) {
  case RISCV_OP_AND:
  case RISCV_OP_ANDI:
    *out = a & b;
    return 1;
  case RISCV_OP_OR:
  case RISCV_OP_ORI:
    *out = a | b;
    return 1;
  case RISCV_OP_XOR:
  case RISCV_OP_XORI:
    *out = a ^ b;
    return 1;
  case RISCV_OP_SLT:
  case RISCV_OP_SLTI:
    *out = a < b;
    return 1;
  case RISCV_OP_SLTU:
  case RISCV_OP_SLTIU:
    *out = ua < ub;
    return 1;
  case RISCV_OP_SLLI:
    if (b < 0 || b >= t->xlen) {
      return 0;
    }
    *out = rm_known_wrap(t, (int64_t)(ua << b), 0);
    return 1;
  default:
    return 0;
  }
}

static int rm_known_binary(const RmKnown *t, RiscvOp op, int64_t a, int64_t b,
                           int64_t *out) {
  return rm_known_sum(t, op, a, b, out) || rm_known_logic(t, op, a, b, out);
}

static int rm_known_taken(RiscvOp op, int64_t a, int64_t b) {
  switch (op) {
  case RISCV_OP_BEQ:
    return a == b;
  case RISCV_OP_BNE:
    return a != b;
  case RISCV_OP_BLT:
    return a < b;
  case RISCV_OP_BGE:
    return a >= b;
  case RISCV_OP_BLTU:
    return (uint64_t)a < (uint64_t)b;
  default:
    return (uint64_t)a >= (uint64_t)b;
  }
}

static int rm_known_fold_op(const RmKnown *t, RmInst *in) {
  RiscvFormat f = riscv_op_info((RiscvOp)in->op)->format;
  int64_t a;
  int64_t b = in->imm;
  int64_t value;
  int has_a = rm_known_get(t, in->rs1, &a);
  int has_b = f != RISCV_FMT_R || rm_known_get(t, in->rs2, &b);
  if ((f != RISCV_FMT_R && f != RISCV_FMT_I && f != RISCV_FMT_SHIFT) ||
      !rm_is_vreg(in->rd) || (in->flags & RM_F_VOLATILE)) {
    return 0;
  }
  if (has_a && has_b && rm_known_binary(t, (RiscvOp)in->op, a, b, &value)) {
    rm_fill(in, RM_LI, RISCV_OP_INVALID, in->rd, RM_NONE, RM_NONE, value,
            RM_NONE);
    return 1;
  }
  if (in->op == RISCV_OP_ADD && has_a != has_b) {
    int64_t c = has_a ? a : b;
    int other = has_a ? in->rs2 : in->rs1;
    if (c >= -2048 && c <= 2047 && rm_is_vreg(other)) {
      rm_fill(in, RM_OP, RISCV_OP_ADDI, in->rd, other, RM_NONE, c, RM_NONE);
      return 1;
    }
  }
  return 0;
}

static int rm_known_fold(const RmKnown *t, RmInst *in) {
  int64_t a;
  int64_t b;
  if (in->kind == RM_BRANCH && !(in->flags & RM_F_TABLE) &&
      rm_known_get(t, in->rs1, &a) && rm_known_get(t, in->rs2, &b)) {
    if (rm_known_taken((RiscvOp)in->op, a, b)) {
      rm_fill(in, RM_JUMP, RISCV_OP_INVALID, RM_NONE, RM_NONE, RM_NONE, 0,
              in->obj);
    } else {
      in->flags |= RM_F_DEAD;
    }
    return 2;
  }
  if (in->kind == RM_MV && rm_is_vreg(in->rd) &&
      rm_known_get(t, in->rs1, &a)) {
    rm_fill(in, RM_LI, RISCV_OP_INVALID, in->rd, RM_NONE, RM_NONE, a, RM_NONE);
    return 1;
  }
  return in->kind == RM_OP ? rm_known_fold_op(t, in) : 0;
}

static void rm_flow_free(RmFlow *w) {
  free(w->at);
  free(w->pending);
  free(w->met);
}

static void rm_flow_open(RmFlow *w, const RmFunc *m) {
  size_t labels = (size_t)m->nlabel + 1;
  int plain = m->nlabel <= RM_KNOWN_LABELS;
  int i;
  memset(w, 0, sizeof(*w));
  w->now.xlen = m->xlen;
  w->live = 1;
  for (i = 0; i < m->count && plain; i++) {
    plain = m->code[i].kind != RM_TABLE && !(m->code[i].flags & RM_F_TABLE);
  }
  if (!plain) {
    return;
  }
  w->at = malloc(labels * sizeof(*w->at));
  w->pending = calloc(labels, sizeof(*w->pending));
  w->met = calloc(labels, 1);
  if (!w->at || !w->pending || !w->met) {
    rm_flow_free(w);
    w->at = NULL;
    return;
  }
  for (i = 0; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    if ((in->kind == RM_JUMP || in->kind == RM_BRANCH) &&
        !(in->flags & RM_F_DEAD)) {
      w->pending[in->obj]++;
    }
  }
}

static void rm_flow_label(RmFlow *w, int label) {
  int settled = w->at && w->pending[label] == 0;
  if (!settled) {
    w->now.count = 0;
    w->live = 1;
  } else if (w->met[label] && w->live) {
    rm_known_meet(&w->now, &w->at[label]);
  } else if (w->met[label]) {
    w->now.count = w->at[label].count;
    memcpy(w->now.reg, w->at[label].reg, sizeof(w->now.reg));
    memcpy(w->now.value, w->at[label].value, sizeof(w->now.value));
    w->live = 1;
  }
}

static void rm_flow_edge(RmFlow *w, int label) {
  if (!w->at) {
    return;
  }
  w->pending[label]--;
  if (!w->live) {
    return;
  }
  if (w->met[label]) {
    rm_known_meet(&w->at[label], &w->now);
  } else {
    w->at[label] = w->now;
    w->met[label] = 1;
  }
}

static int rm_flow_step(RmFlow *w, RmInst *in, int label) {
  int regs[40];
  int made = w->live ? rm_known_fold(&w->now, in) : 0;
  int n = (in->flags & RM_F_DEAD) ? 0 : rm_defs(in, regs);
  int k;
  if (made == 2 || in->kind == RM_JUMP || in->kind == RM_BRANCH) {
    if (in->flags & RM_F_DEAD) {
      if (w->at) {
        w->pending[label]--;
      }
    } else {
      rm_flow_edge(w, label);
    }
  }
  for (k = 0; k < n; k++) {
    rm_known_drop(&w->now, regs[k]);
  }
  if (in->kind == RM_LI && rm_is_vreg(in->rd) && !(in->flags & RM_F_DEAD)) {
    rm_known_set(&w->now, in->rd, rm_known_wrap(&w->now, in->imm, 0));
  }
  if (!(in->flags & RM_F_DEAD) && (in->kind == RM_JUMP || in->kind == RM_RET)) {
    w->live = 0;
    w->now.count = 0;
  }
  return made;
}

static int rm_jump_lands_next(const RmFunc *m, int at) {
  int i;
  for (i = at + 1; i < m->count && m->code[i].kind == RM_LABEL; i++) {
    if (m->code[i].obj == m->code[at].obj) {
      return 1;
    }
  }
  return 0;
}

static void rm_straighten(RmFunc *m) {
  int *refs = calloc((size_t)m->nlabel + 1, sizeof(*refs));
  int plain = refs != NULL;
  int i;
  for (i = 0; i < m->count && plain; i++) {
    plain = m->code[i].kind != RM_TABLE && !(m->code[i].flags & RM_F_TABLE);
  }
  for (i = 0; i < m->count && plain; i++) {
    RmInst *in = &m->code[i];
    if (in->kind == RM_JUMP && rm_jump_lands_next(m, i)) {
      in->flags |= RM_F_DEAD;
    } else if (in->kind == RM_JUMP || in->kind == RM_BRANCH) {
      refs[in->obj]++;
    }
  }
  for (i = 0; i < m->count && plain; i++) {
    RmInst *in = &m->code[i];
    if (in->kind == RM_LABEL && refs[in->obj] == 0) {
      in->flags |= RM_F_DEAD;
    }
  }
  free(refs);
  rm_compact(m);
}

int rm_fold_local_constants(RmFunc *m) {
  RmFlow w;
  int changed = 0;
  int flow = 0;
  int i;
  rm_flow_open(&w, m);
  if (rm_counts_wanted()) {
    rm_known_fixed_open(m);
  }
  for (i = 0; i < m->count; i++) {
    RmInst *in = &m->code[i];
    int made;
    if (in->flags & RM_F_DEAD) {
      continue;
    }
    if (in->kind == RM_LABEL) {
      rm_flow_label(&w, in->obj);
      continue;
    }
    made = rm_flow_step(&w, in, in->obj);
    changed |= made != 0;
    flow |= made == 2;
  }
  rm_flow_free(&w);
  rm_known_fixed_close();
  rm_compact(m);
  if (flow) {
    rm_simplify_jumps(m);
    rm_drop_unreachable(m);
    rm_straighten(m);
  }
  return flow ? 2 : changed;
}
