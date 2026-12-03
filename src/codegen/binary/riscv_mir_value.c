#include "codegen/binary/riscv_mir_opt.h"

#include <stdlib.h>
#include <string.h>

static int rm_stable(const int *defs, int reg) {
  return reg == RISCV_ZERO || reg == RM_NONE ||
         (rm_is_vreg(reg) && defs[reg - RM_VREG0] == 1);
}

static int rm_copy_source(const RmInst *in, const int *defs) {
  return !(in->flags & (RM_F_DEAD | RM_F_ARRIVES)) && in->kind == RM_MV &&
         rm_is_vreg(in->rd) &&
         defs[in->rd - RM_VREG0] == 1 && rm_is_vreg(in->rs1) &&
         defs[in->rs1 - RM_VREG0] == 1;
}

static int rm_resolve(const int *alias, int reg) {
  int steps = 0;
  while (rm_is_vreg(reg) && alias[reg - RM_VREG0] != RM_NONE && steps++ < 64) {
    reg = alias[reg - RM_VREG0];
  }
  return reg;
}

static int rm_rewrite_uses(RmInst *in, const int *alias) {
  int a = rm_resolve(alias, in->rs1);
  int b = rm_resolve(alias, in->rs2);
  int changed = a != in->rs1 || b != in->rs2;
  in->rs1 = a;
  in->rs2 = b;
  return changed;
}

int rm_propagate_copies(RmFunc *m) {
  int n = m->nvreg - RM_VREG0;
  int *defs = malloc(((size_t)n + 1) * sizeof(int));
  int *alias = malloc(((size_t)n + 1) * sizeof(int));
  int i;
  int changed = 0;
  if (!defs || !alias) {
    free(defs);
    free(alias);
    return 0;
  }
  rm_count_defs(m, defs);
  for (i = 0; i < n; i++) {
    alias[i] = RM_NONE;
  }
  for (i = 0; i < m->count; i++) {
    RmInst *in = &m->code[i];
    if (rm_copy_source(in, defs)) {
      alias[in->rd - RM_VREG0] = in->rs1;
      in->flags |= RM_F_DEAD;
      changed = 1;
    }
  }
  for (i = 0; changed && i < m->count; i++) {
    RmInst *in = &m->code[i];
    if (!(in->flags & RM_F_DEAD) && in->kind != RM_LABEL &&
        in->kind != RM_JUMP && in->kind != RM_RET && in->kind != RM_ENTRY) {
      rm_rewrite_uses(in, alias);
    }
  }
  free(defs);
  free(alias);
  rm_compact(m);
  return changed;
}

typedef struct {
  int at;
  int block;
  int next;
} RmSeen;

typedef struct {
  RmFunc *m;
  const RmCfg *g;
  const int *defs;
  RmSeen *seen;
  int count;
  int *bucket;
  int buckets;
} RmNumbering;

static int rm_same_value(const RmInst *a, const RmInst *b) {
  return a->kind == b->kind && a->op == b->op && a->width == b->width &&
         a->flags == b->flags && a->rs1 == b->rs1 && a->rs2 == b->rs2 &&
         a->imm == b->imm && a->obj == b->obj && a->sym == b->sym;
}

static unsigned rm_value_hash(const RmInst *in) {
  uint64_t h = (uint64_t)in->kind * 31 + in->op;
  h = h * 1000003u + (uint64_t)(unsigned)in->rs1;
  h = h * 1000003u + (uint64_t)(unsigned)in->rs2;
  h = h * 1000003u + (uint64_t)in->imm;
  h = h * 1000003u + (uint64_t)(unsigned)in->obj;
  h = h * 1000003u + (uint64_t)(uintptr_t)in->sym;
  return (unsigned)(h ^ (h >> 29));
}

static int rm_numberable(const RmNumbering *v, const RmInst *in) {
  return rm_pure_value(in) && in->kind != RM_MV &&
         v->defs[in->rd - RM_VREG0] == 1 && rm_stable(v->defs, in->rs1) &&
         rm_stable(v->defs, in->rs2);
}

static int rm_number_one(RmNumbering *v, int at, int block) {
  RmInst *in = &v->m->code[at];
  unsigned slot = rm_value_hash(in) % (unsigned)v->buckets;
  int k;
  for (k = v->bucket[slot]; k >= 0; k = v->seen[k].next) {
    const RmInst *prior = &v->m->code[v->seen[k].at];
    if (rm_same_value(prior, in) &&
        (v->seen[k].block == block ||
         rm_cfg_dominates(v->g, v->seen[k].block, block))) {
      int from = prior->rd;
      in->kind = RM_MV;
      in->op = RISCV_OP_INVALID;
      in->rs1 = from;
      in->rs2 = RM_NONE;
      in->imm = 0;
      in->obj = RM_NONE;
      in->sym = NULL;
      in->flags = 0;
      in->width = 0;
      return 1;
    }
  }
  v->seen[v->count].at = at;
  v->seen[v->count].block = block;
  v->seen[v->count].next = v->bucket[slot];
  v->bucket[slot] = v->count++;
  return 0;
}

#define RM_LOCAL_WINDOW 32

static int rm_writes_reg(const RmInst *in, int reg) {
  int regs[40];
  int n = rm_defs(in, regs);
  int k;
  for (k = 0; k < n; k++) {
    if (regs[k] == reg) {
      return 1;
    }
  }
  return 0;
}

static int rm_number_local_one(RmFunc *m, const int *defs, int first, int i) {
  RmInst *in = &m->code[i];
  int j;
  for (j = i - 1; j >= first && j >= i - RM_LOCAL_WINDOW; j--) {
    const RmInst *prior = &m->code[j];
    if (rm_writes_reg(prior, in->rs1) || rm_writes_reg(prior, in->rs2)) {
      return 0;
    }
    if (!(prior->flags & RM_F_DEAD) && rm_is_vreg(prior->rd) &&
        defs[prior->rd - RM_VREG0] == 1 && rm_same_value(prior, in)) {
      rm_fill(in, RM_MV, RISCV_OP_INVALID, in->rd, prior->rd, RM_NONE, 0,
              RM_NONE);
      return 1;
    }
  }
  return 0;
}

static int rm_number_local(RmFunc *m, const RmCfg *g, const int *defs) {
  int changed = 0;
  int k;
  int i;
  if (rm_pass_skipped("local")) {
    return 0;
  }
  for (k = 0; k < g->b.count; k++) {
    for (i = g->b.first[k] + 1; i <= g->b.last[k]; i++) {
      const RmInst *in = &m->code[i];
      if (!(in->flags & RM_F_DEAD) && rm_pure_value(in) && in->kind != RM_MV &&
          rm_is_vreg(in->rd) && defs[in->rd - RM_VREG0] == 1 &&
          (!rm_stable(defs, in->rs1) || !rm_stable(defs, in->rs2))) {
        changed |= rm_number_local_one(m, defs, g->b.first[k], i);
      }
    }
  }
  return changed;
}

static int rm_number_pure(RmFunc *m, const RmCfg *g, const int *defs) {
  RmNumbering v;
  int changed = 0;
  int k;
  int i;
  v.m = m;
  v.g = g;
  v.defs = defs;
  v.count = 0;
  v.buckets = m->count * 2 + 1;
  v.seen = malloc(((size_t)m->count + 1) * sizeof(*v.seen));
  v.bucket = malloc((size_t)v.buckets * sizeof(int));
  if (!v.seen || !v.bucket) {
    free(v.seen);
    free(v.bucket);
    return 0;
  }
  for (i = 0; i < v.buckets; i++) {
    v.bucket[i] = -1;
  }
  for (k = 0; k < g->reachable; k++) {
    int block = g->order[k];
    for (i = g->b.first[block]; i <= g->b.last[block]; i++) {
      if (rm_numberable(&v, &m->code[i])) {
        changed |= rm_number_one(&v, i, block);
      }
    }
  }
  free(v.seen);
  free(v.bucket);
  return changed;
}

#define RM_LOAD_TABLE 16

typedef struct {
  int at[RM_LOAD_TABLE];
  int count;
} RmLoads;

static int rm_is_load(const RmInst *in) {
  if (in->flags & (RM_F_DEAD | RM_F_VOLATILE)) {
    return 0;
  }
  if (in->kind == RM_LOAD_SYM) {
    return 1;
  }
  return in->kind == RM_OP &&
         riscv_op_info((RiscvOp)in->op)->format == RISCV_FMT_LOAD;
}

static int rm_writes_memory(const RmInst *in) {
  if (in->kind == RM_CALL || in->kind == RM_STORE_SYM) {
    return 1;
  }
  if (in->kind != RM_OP) {
    return 0;
  }
  switch (riscv_op_info((RiscvOp)in->op)->format) {
  case RISCV_FMT_R:
  case RISCV_FMT_I:
  case RISCV_FMT_SHIFT:
  case RISCV_FMT_LOAD:
  case RISCV_FMT_U:
    return in->op == RISCV_OP_JALR;
  default:
    return 1;
  }
}

static void rm_forget_register(const RmFunc *m, RmLoads *t, int reg) {
  int k;
  for (k = 0; k < t->count; k++) {
    const RmInst *load = &m->code[t->at[k]];
    if (load->rd == reg || load->rs1 == reg) {
      t->at[k--] = t->at[--t->count];
    }
  }
}

static int rm_reuse_load(RmFunc *m, RmLoads *t, int at, const int *defs) {
  RmInst *in = &m->code[at];
  int k;
  if (!rm_is_vreg(in->rd) || defs[in->rd - RM_VREG0] != 1) {
    return 0;
  }
  for (k = 0; k < t->count; k++) {
    const RmInst *prior = &m->code[t->at[k]];
    if (rm_same_value(prior, in)) {
      int from = prior->rd;
      in->kind = RM_MV;
      in->op = RISCV_OP_INVALID;
      in->rs1 = from;
      in->imm = 0;
      in->obj = RM_NONE;
      in->sym = NULL;
      return 1;
    }
  }
  if (t->count < RM_LOAD_TABLE) {
    t->at[t->count++] = at;
  }
  return 0;
}

static int rm_stored_bytes(const RmInst *in) {
  if ((in->kind != RM_OP && in->kind != RM_STORE_SYM) ||
      (in->flags & (RM_F_DEAD | RM_F_VOLATILE))) {
    return 0;
  }
  switch ((RiscvOp)in->op) {
  case RISCV_OP_SB:
    return 1;
  case RISCV_OP_SH:
    return 2;
  case RISCV_OP_SW:
    return 4;
  case RISCV_OP_SD:
    return 8;
  default:
    return 0;
  }
}

static int rm_loaded_bytes(RiscvOp op, int *is_unsigned) {
  *is_unsigned = op == RISCV_OP_LBU || op == RISCV_OP_LHU ||
                 op == RISCV_OP_LWU;
  switch (op) {
  case RISCV_OP_LB:
  case RISCV_OP_LBU:
    return 1;
  case RISCV_OP_LH:
  case RISCV_OP_LHU:
    return 2;
  case RISCV_OP_LW:
  case RISCV_OP_LWU:
    return 4;
  case RISCV_OP_LD:
    return 8;
  default:
    return 0;
  }
}

static int rm_forward_store(const RmFunc *m, const RmInst *st, RmInst *in) {
  int is_unsigned = 0;
  int bytes = rm_loaded_bytes((RiscvOp)in->op, &is_unsigned);
  int whole = bytes * 8 >= m->xlen;
  int paired = in->kind == RM_OP ? st->kind == RM_OP && in->rs1 == st->rs1
                                 : st->kind == RM_STORE_SYM;
  int narrow = (bytes == 4 && !is_unsigned) || (bytes == 1 && is_unsigned);
  if (!bytes || !paired || bytes != rm_stored_bytes(st) ||
      in->imm != st->imm || in->obj != st->obj ||
      (in->sym != st->sym &&
       (!in->sym || !st->sym || strcmp(in->sym, st->sym) != 0)) ||
      !(whole || narrow)) {
    return 0;
  }
  in->kind = whole ? RM_MV : RM_EXT;
  in->op = RISCV_OP_INVALID;
  in->rs1 = st->rs2;
  in->rs2 = RM_NONE;
  in->imm = 0;
  in->obj = RM_NONE;
  in->sym = NULL;
  in->flags = is_unsigned ? RM_F_UNSIGNED : 0;
  in->width = whole ? 0 : (unsigned char)bytes;
  return 1;
}

static int rm_number_loads(RmFunc *m, const RmCfg *g, const int *defs) {
  RmLoads t;
  int changed = 0;
  int stored = -1;
  int i;
  t.count = 0;
  for (i = 0; i < m->count; i++) {
    RmInst *in = &m->code[i];
    int block = g->b.block_of[i];
    int regs[40];
    int n;
    int k;
    if (i == g->b.first[block] &&
        (rm_cfg_pred_count(g, block) != 1 || block == 0 ||
         g->pred_list[g->pred_start[block]] != block - 1)) {
      t.count = 0;
      stored = -1;
    }
    if (in->flags & RM_F_DEAD) {
      continue;
    }
    if (rm_writes_memory(in)) {
      t.count = 0;
      stored = rm_stored_bytes(in) && rm_is_vreg(in->rs2) &&
                       (in->kind == RM_STORE_SYM || rm_is_vreg(in->rs1))
                   ? i
                   : -1;
    }
    if (stored >= 0 && rm_is_load(in) && rm_is_vreg(in->rd) &&
        defs[in->rd - RM_VREG0] == 1 &&
        rm_forward_store(m, &m->code[stored], in)) {
      changed = 1;
    } else if (rm_is_load(in)) {
      if (rm_is_vreg(in->rd) && defs[in->rd - RM_VREG0] == 1) {
        changed |= rm_reuse_load(m, &t, i, defs);
      } else {
        rm_forget_register(m, &t, in->rd);
      }
      continue;
    }
    n = rm_defs(in, regs);
    for (k = 0; k < n; k++) {
      rm_forget_register(m, &t, regs[k]);
      if (stored >= 0 && (regs[k] == m->code[stored].rs1 ||
                          regs[k] == m->code[stored].rs2)) {
        stored = -1;
      }
    }
  }
  return changed;
}

int rm_number_values(RmFunc *m) {
  RmCfg g;
  int *defs = malloc(((size_t)(m->nvreg - RM_VREG0) + 1) * sizeof(int));
  int changed = 0;
  if (!defs || !rm_cfg_build(m, &g)) {
    free(defs);
    return 0;
  }
  rm_count_defs(m, defs);
  changed |= rm_number_pure(m, &g, defs);
  changed |= rm_number_local(m, &g, defs);
  changed |= rm_number_loads(m, &g, defs);
  rm_cfg_free(&g);
  free(defs);
  return changed;
}

#define RM_COPY_WINDOW 8

typedef struct {
  int to[RM_COPY_WINDOW];
  int from[RM_COPY_WINDOW];
  int at[RM_COPY_WINDOW];
  int rewritten[RM_COPY_WINDOW];
  int count;
} RmWindow;

static void rm_window_close(RmFunc *m, RmWindow *w, const RmDefs *d, int k) {
  if (w->rewritten[k] == d->uses[w->to[k] - RM_VREG0]) {
    m->code[w->at[k]].flags |= RM_F_DEAD;
  }
  w->count--;
  w->to[k] = w->to[w->count];
  w->from[k] = w->from[w->count];
  w->at[k] = w->at[w->count];
  w->rewritten[k] = w->rewritten[w->count];
}

static void rm_window_flush(RmFunc *m, RmWindow *w, const RmDefs *d) {
  while (w->count > 0) {
    rm_window_close(m, w, d, w->count - 1);
  }
}

static int rm_window_read(RmWindow *w, int *reg) {
  int k;
  for (k = 0; k < w->count; k++) {
    if (w->to[k] == *reg) {
      *reg = w->from[k];
      w->rewritten[k]++;
      return 1;
    }
  }
  return 0;
}

static int rm_reads_registers(const RmInst *in) {
  return in->kind == RM_OP || in->kind == RM_MV || in->kind == RM_EXT ||
         in->kind == RM_STORE_SYM || in->kind == RM_BRANCH ||
         in->kind == RM_CALL;
}

static int rm_window_step(RmFunc *m, RmWindow *w, const RmDefs *d, int at) {
  RmInst *in = &m->code[at];
  int regs[40];
  int n;
  int k;
  int j;
  int changed = 0;
  if (rm_reads_registers(in)) {
    int uses = rm_uses(in, regs);
    for (j = 0; j < uses; j++) {
      if (regs[j] == in->rs1) {
        changed |= rm_window_read(w, &in->rs1);
      } else if (regs[j] == in->rs2) {
        changed |= rm_window_read(w, &in->rs2);
      }
    }
  }
  n = rm_defs(in, regs);
  for (j = 0; j < n; j++) {
    for (k = 0; k < w->count; k++) {
      if (w->to[k] == regs[j] || w->from[k] == regs[j]) {
        rm_window_close(m, w, d, k--);
      }
    }
  }
  if (in->kind == RM_MV && !(in->flags & RM_F_ARRIVES) && rm_is_vreg(in->rd) &&
      rm_is_vreg(in->rs1) && in->rd != in->rs1 &&
      d->defs[in->rd - RM_VREG0] == 1 && w->count < RM_COPY_WINDOW) {
    w->to[w->count] = in->rd;
    w->from[w->count] = in->rs1;
    w->at[w->count] = at;
    w->rewritten[w->count] = 0;
    w->count++;
  }
  return changed;
}

int rm_forward_copies(RmFunc *m) {
  RmDefs d;
  RmWindow w;
  int i;
  int changed = 0;
  if (!rm_defs_build(m, &d)) {
    return 0;
  }
  w.count = 0;
  for (i = 0; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    if (in->flags & RM_F_DEAD) {
      continue;
    }
    if (in->kind == RM_LABEL) {
      rm_window_flush(m, &w, &d);
    }
    changed |= rm_window_step(m, &w, &d, i);
    if (rm_ends_block(in)) {
      rm_window_flush(m, &w, &d);
    }
  }
  rm_window_flush(m, &w, &d);
  rm_defs_free(&d);
  rm_compact(m);
  return changed;
}

int rm_drop_unused(RmFunc *m) {
  int n = m->nvreg - RM_VREG0;
  int *uses = malloc(((size_t)n + 1) * sizeof(int));
  int changed = 0;
  int again = 1;
  int rounds = 0;
  int i;
  if (!uses) {
    return 0;
  }
  while (again && rounds++ < 6) {
    again = 0;
    memset(uses, 0, ((size_t)n + 1) * sizeof(int));
    for (i = 0; i < m->count; i++) {
      int regs[40];
      int k = (m->code[i].flags & RM_F_DEAD) ? 0 : rm_uses(&m->code[i], regs);
      int j;
      for (j = 0; j < k; j++) {
        if (rm_is_vreg(regs[j])) {
          uses[regs[j] - RM_VREG0]++;
        }
      }
    }
    for (i = 0; i < m->count; i++) {
      RmInst *in = &m->code[i];
      if (rm_pure_value(in) && uses[in->rd - RM_VREG0] == 0) {
        in->flags |= RM_F_DEAD;
        again = 1;
        changed = 1;
      }
    }
    rm_work(m, 2 * (int64_t)m->count);
  }
  free(uses);
  rm_compact(m);
  return changed;
}
