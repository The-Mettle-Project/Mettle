#include "codegen/binary/riscv_mir_opt.h"

#include <stdlib.h>
#include <string.h>

#define RM_REUSE_SLOTS 24
#define RM_REUSE_ROUNDS 8

typedef struct {
  RmInst fact[RM_REUSE_SLOTS];
  int count;
  int top;
} RmAvail;

typedef struct {
  int to[RM_REUSE_SLOTS];
  int from[RM_REUSE_SLOTS];
  int count;
} RmAliases;

static int rm_reuse_load_op(const RmInst *in) {
  if (in->flags & (RM_F_DEAD | RM_F_VOLATILE)) {
    return 0;
  }
  return in->kind == RM_OP &&
         riscv_op_info((RiscvOp)in->op)->format == RISCV_FMT_LOAD;
}

static int rm_reuse_candidate(const RmInst *in) {
  if (!rm_is_vreg(in->rd) || in->rd == in->rs1 || in->rd == in->rs2) {
    return 0;
  }
  return (in->kind == RM_OP && rm_pure_value(in)) || rm_reuse_load_op(in);
}

static int rm_reuse_writes_memory(const RmInst *in) {
  RiscvFormat f;
  if (in->kind == RM_CALL || in->kind == RM_STORE_SYM) {
    return 1;
  }
  if (in->kind != RM_OP) {
    return 0;
  }
  if (in->flags & RM_F_VOLATILE) {
    return 1;
  }
  f = riscv_op_info((RiscvOp)in->op)->format;
  return f != RISCV_FMT_R && f != RISCV_FMT_I && f != RISCV_FMT_SHIFT &&
         f != RISCV_FMT_LOAD && f != RISCV_FMT_U;
}

static int rm_reuse_same(const RmInst *a, const RmInst *b) {
  return a->kind == b->kind && a->op == b->op && a->width == b->width &&
         a->flags == b->flags && a->rs1 == b->rs1 && a->rs2 == b->rs2 &&
         a->imm == b->imm && a->obj == b->obj && a->sym == b->sym;
}

static int rm_reuse_fact_equal(const RmInst *a, const RmInst *b) {
  return a->rd == b->rd && rm_reuse_same(a, b);
}

static void rm_reuse_rename(const RmAliases *al, int *reg) {
  int k;
  for (k = 0; k < al->count; k++) {
    if (al->to[k] == *reg) {
      *reg = al->from[k];
      return;
    }
  }
}

static void rm_reuse_operands(const RmAliases *al, RmInst *in) {
  int regs[40];
  int n;
  int j;
  int a = in->rs1;
  int b = in->rs2;
  if (al->count == 0 || (in->kind != RM_OP && in->kind != RM_BRANCH &&
                         in->kind != RM_MV && in->kind != RM_EXT)) {
    return;
  }
  n = rm_uses(in, regs);
  for (j = 0; j < n; j++) {
    if (regs[j] == a && rm_is_vreg(a)) {
      rm_reuse_rename(al, &in->rs1);
    }
    if (regs[j] == b && rm_is_vreg(b) && in->kind != RM_MV &&
        in->kind != RM_EXT) {
      rm_reuse_rename(al, &in->rs2);
    }
  }
}

static void rm_reuse_kill(RmAvail *t, RmAliases *al, int reg) {
  int k;
  for (k = 0; k < t->count; k++) {
    const RmInst *e = &t->fact[k];
    if (e->rd == reg || e->rs1 == reg || e->rs2 == reg) {
      t->fact[k--] = t->fact[--t->count];
    }
  }
  for (k = 0; al && k < al->count; k++) {
    if (al->to[k] == reg || al->from[k] == reg) {
      al->count--;
      al->to[k] = al->to[al->count];
      al->from[k] = al->from[al->count];
      k--;
    }
  }
}

static void rm_reuse_forget_loads(RmAvail *t) {
  int k;
  for (k = 0; k < t->count; k++) {
    if (rm_reuse_load_op(&t->fact[k])) {
      t->fact[k--] = t->fact[--t->count];
    }
  }
}

static int rm_reuse_lookup(const RmAvail *t, const RmInst *in) {
  int k;
  for (k = 0; k < t->count; k++) {
    if (rm_reuse_same(&t->fact[k], in)) {
      return k;
    }
  }
  return -1;
}

static int rm_reuse_rewrite(RmInst *in, RmAliases *al, int from) {
  int to = in->rd;
  if (from == to) {
    in->flags |= RM_F_DEAD;
    return 1;
  }
  rm_fill(in, RM_MV, RISCV_OP_INVALID, to, from, RM_NONE, 0, RM_NONE);
  if (al->count < RM_REUSE_SLOTS) {
    al->to[al->count] = to;
    al->from[al->count] = from;
    al->count++;
  }
  return 1;
}

static int rm_reuse_step(RmInst *in, RmAvail *t, RmAliases *al) {
  RmInst was;
  int regs[40];
  int n;
  int j;
  int hit = -1;
  int from = RM_NONE;
  int changed = 0;
  int candidate;
  if (al) {
    rm_reuse_operands(al, in);
  }
  was = *in;
  candidate = rm_reuse_candidate(&was);
  if (candidate) {
    hit = rm_reuse_lookup(t, &was);
  }
  if (hit >= 0) {
    from = t->fact[hit].rd;
  }
  if (rm_reuse_writes_memory(&was)) {
    rm_reuse_forget_loads(t);
  }
  n = rm_defs(&was, regs);
  for (j = 0; j < n; j++) {
    rm_reuse_kill(t, al, regs[j]);
  }
  if (al && hit >= 0) {
    changed = rm_reuse_rewrite(in, al, from);
  }
  if (candidate && t->count < RM_REUSE_SLOTS) {
    t->fact[t->count++] = was;
  }
  return changed;
}

static int rm_reuse_skip(const RmInst *in) {
  return (in->flags & RM_F_DEAD) || in->kind == RM_LABEL;
}

static int rm_reuse_barrier(const RmInst *in) {
  return (in->flags & (RM_F_TABLE | RM_F_ASM)) != 0;
}

static void rm_reuse_block(RmFunc *m, const RmCfg *g, int b, RmAvail *t,
                           RmAliases *al, int *changed) {
  int i;
  for (i = g->b.first[b]; i <= g->b.last[b]; i++) {
    RmInst *in = &m->code[i];
    if (rm_reuse_skip(in)) {
      continue;
    }
    if (rm_reuse_barrier(in)) {
      t->count = 0;
      if (al) {
        al->count = 0;
      }
      continue;
    }
    if (rm_reuse_step(in, t, al) && changed) {
      *changed = 1;
    }
  }
}

static void rm_reuse_meet(RmAvail *into, const RmAvail *from) {
  int k;
  if (from->top) {
    return;
  }
  if (into->top) {
    *into = *from;
    return;
  }
  for (k = 0; k < into->count; k++) {
    int j;
    int kept = 0;
    for (j = 0; j < from->count && !kept; j++) {
      kept = rm_reuse_fact_equal(&into->fact[k], &from->fact[j]);
    }
    if (!kept) {
      into->fact[k--] = into->fact[--into->count];
    }
  }
}

static void rm_reuse_entry(const RmCfg *g, const RmAvail *out, int b,
                           RmAvail *in) {
  int p;
  memset(in, 0, sizeof(*in));
  in->top = b != 0;
  for (p = g->pred_start[b]; p < g->pred_start[b + 1]; p++) {
    rm_reuse_meet(in, &out[g->pred_list[p]]);
  }
  if (in->top && b != 0 && g->pred_start[b] == g->pred_start[b + 1]) {
    in->top = 0;
  }
}

static int rm_reuse_same_set(const RmAvail *a, const RmAvail *b) {
  int k;
  if (a->top != b->top || a->count != b->count) {
    return 0;
  }
  for (k = 0; k < a->count; k++) {
    int j;
    int found = 0;
    for (j = 0; j < b->count && !found; j++) {
      found = rm_reuse_fact_equal(&a->fact[k], &b->fact[j]);
    }
    if (!found) {
      return 0;
    }
  }
  return 1;
}

static int rm_reuse_solve(RmFunc *m, const RmCfg *g, RmAvail *out) {
  int round;
  int moved = 1;
  int k;
  for (k = 0; k < g->b.count; k++) {
    memset(&out[k], 0, sizeof(out[k]));
    out[k].top = 1;
  }
  for (round = 0; round < RM_REUSE_ROUNDS && moved; round++) {
    moved = 0;
    for (k = 0; k < g->reachable; k++) {
      int b = g->order[k];
      RmAvail t;
      rm_reuse_entry(g, out, b, &t);
      if (!t.top) {
        rm_reuse_block(m, g, b, &t, NULL, NULL);
      }
      if (!rm_reuse_same_set(&t, &out[b])) {
        out[b] = t;
        moved = 1;
      }
    }
    rm_work(m, 2 * (int64_t)m->count);
  }
  return !moved;
}

static int rm_reuse_continues(const RmCfg *g, int block) {
  return block > 0 && rm_cfg_pred_count(g, block) == 1 &&
         g->pred_list[g->pred_start[block]] == block - 1;
}

static int rm_reuse_apply(RmFunc *m, const RmCfg *g, const RmAvail *out) {
  RmAliases al;
  int changed = 0;
  int b;
  memset(&al, 0, sizeof(al));
  for (b = 0; b < g->b.count; b++) {
    RmAvail t;
    if (g->number[b] < 0) {
      al.count = 0;
      continue;
    }
    rm_reuse_entry(g, out, b, &t);
    if (t.top) {
      t.top = 0;
      t.count = 0;
    }
    if (!rm_reuse_continues(g, b)) {
      al.count = 0;
    }
    rm_reuse_block(m, g, b, &t, &al, &changed);
  }
  return changed;
}

int rm_reuse_extended(RmFunc *m) {
  RmCfg g;
  RmAvail *out;
  int changed = 0;
  if (m->count == 0 || !rm_cfg_build(m, &g)) {
    return 0;
  }
  out = malloc(((size_t)g.b.count + 1) * sizeof(RmAvail));
  if (out && rm_reuse_solve(m, &g, out)) {
    changed = rm_reuse_apply(m, &g, out);
  }
  free(out);
  rm_cfg_free(&g);
  rm_compact(m);
  return changed;
}
