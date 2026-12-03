#include "codegen/binary/riscv_mir_opt.h"
#include "codegen/binary/riscv_core.h"
#include "common.h"

#include <stdlib.h>
#include <string.h>

#define RM_RANGE_LIMIT ((int64_t)1 << 31)
#define RM_RANGE_GAP 4
#define RM_RANGE_PRESSURE 15

typedef struct {
  int reg;
  int lower;
  int is_unsigned;
  int64_t value;
} RmBound;

static int rm_range_constant(const RmFunc *m, const RmDefs *d, int at, int reg,
                             int64_t *value) {
  const RmInst *def = rm_single_def(d, reg);
  int i;
  if (reg == RISCV_ZERO) {
    *value = 0;
    return 1;
  }
  for (i = at - 1; !def && i >= 0; i--) {
    const RmInst *in = &m->code[i];
    if (in->kind == RM_LABEL || rm_ends_block(in) || in->kind == RM_CALL) {
      break;
    }
    if (in->rd == reg && rm_pure_value(in)) {
      def = in;
    }
  }
  if (!def || def->kind != RM_LI || def->imm <= -RM_RANGE_LIMIT ||
      def->imm >= RM_RANGE_LIMIT) {
    return 0;
  }
  *value = def->imm;
  return 1;
}

static int rm_range_bound(const RmFunc *m, const RmDefs *d, int at,
                          int stay_when_taken, RmBound *b) {
  const RmInst *in = &m->code[at];
  int64_t c;
  int less = in->op == RISCV_OP_BLT || in->op == RISCV_OP_BLTU;
  int right;
  if (in->kind != RM_BRANCH ||
      (!less && in->op != RISCV_OP_BGE && in->op != RISCV_OP_BGEU)) {
    return 0;
  }
  b->is_unsigned = in->op == RISCV_OP_BLTU || in->op == RISCV_OP_BGEU;
  right = rm_is_vreg(in->rs1) && rm_range_constant(m, d, at, in->rs2, &c);
  if (!right && !(rm_is_vreg(in->rs2) &&
                  rm_range_constant(m, d, at, in->rs1, &c))) {
    return 0;
  }
  b->reg = right ? in->rs1 : in->rs2;
  if (right) {
    b->lower = !less;
    b->value = less ? c - 1 : c;
  } else {
    b->lower = less;
    b->value = less ? c + 1 : c;
  }
  if (!stay_when_taken) {
    b->value += b->lower ? -1 : 1;
    b->lower = !b->lower;
  }
  return !b->is_unsigned || b->value >= 0;
}

static MTLC_THREAD_LOCAL int g_rm_range_any = 0;

static int rm_range_pays(const RmFunc *m, int64_t lo) {
  return lo == 0 || m->thrifty || rm_objective() == RM_OBJECTIVE_SIZE ||
         rm_pass_skipped("spancost") || g_rm_range_any;
}

static int rm_range_pair(const RmBound *a, const RmBound *b, int64_t *lo,
                         int64_t *hi) {
  if (a->reg != b->reg || a->is_unsigned != b->is_unsigned ||
      a->lower == b->lower) {
    return 0;
  }
  *lo = a->lower ? a->value : b->value;
  *hi = a->lower ? b->value : a->value;
  return *lo <= *hi && *lo >= -2047 && *lo <= 2048;
}

static int rm_range_skip_constants(const RmFunc *m, int from, int reg) {
  int i = from;
  while (i < m->count && i - from < RM_RANGE_GAP &&
         m->code[i].kind == RM_LI && m->code[i].rd != reg &&
         rm_is_vreg(m->code[i].rd)) {
    i++;
  }
  return i;
}

static int rm_range_emit(RmFunc *m, int at, int reg, int64_t lo, int64_t hi,
                         RiscvOp op, int target) {
  RmInst in;
  int shifted = reg;
  int limit = rm_vreg(m);
  if (lo != 0) {
    shifted = rm_vreg(m);
    rm_fill(&in, RM_OP, RISCV_OP_ADDI, shifted, reg, RM_NONE, -lo, RM_NONE);
    if (!rm_insert(m, at++, &in)) {
      return 0;
    }
  }
  rm_fill(&in, RM_LI, RISCV_OP_INVALID, limit, RM_NONE, RM_NONE, hi - lo,
          RM_NONE);
  if (!rm_insert(m, at++, &in)) {
    return 0;
  }
  rm_fill(&m->code[at], RM_BRANCH, op, RM_NONE, limit, shifted, 0, target);
  return 1;
}

static int rm_range_adjacent(RmFunc *m, const RmDefs *d, int at) {
  RmBound a;
  RmBound b;
  int64_t lo;
  int64_t hi;
  int next;
  if (!rm_range_bound(m, d, at, 0, &a)) {
    return 0;
  }
  next = rm_range_skip_constants(m, at + 1, a.reg);
  if (next >= m->count || m->code[next].kind != RM_BRANCH ||
      m->code[next].obj != m->code[at].obj ||
      !rm_range_bound(m, d, next, 0, &b) || !rm_range_pair(&a, &b, &lo, &hi) ||
      !rm_range_pays(m, lo)) {
    return 0;
  }
  m->code[at].flags |= RM_F_DEAD;
  return rm_range_emit(m, next, a.reg, lo, hi, RISCV_OP_BLTU,
                       m->code[next].obj);
}

static int rm_range_label(const RmFunc *m, const int *refs, int label) {
  int i;
  if (refs[label] != 1) {
    return -1;
  }
  for (i = 1; i < m->count; i++) {
    if (m->code[i].kind == RM_LABEL && m->code[i].obj == label) {
      const RmInst *before = &m->code[i - 1];
      return before->kind == RM_JUMP || before->kind == RM_RET ? i : -1;
    }
  }
  return -1;
}

static int rm_range_rotated(RmFunc *m, const RmDefs *d, const int *refs,
                            int at) {
  RmBound a;
  RmBound b;
  int64_t lo;
  int64_t hi;
  int label;
  int next;
  if (at + 1 >= m->count || m->code[at + 1].kind != RM_LABEL ||
      !rm_range_bound(m, d, at, 1, &a)) {
    return 0;
  }
  label = rm_range_label(m, refs, m->code[at].obj);
  if (label < 0) {
    return 0;
  }
  next = rm_range_skip_constants(m, label + 1, a.reg);
  if (next >= m->count || m->code[next].kind != RM_BRANCH ||
      m->code[next].obj != m->code[at + 1].obj ||
      !rm_range_bound(m, d, next, 0, &b) || !rm_range_pair(&a, &b, &lo, &hi) ||
      !rm_range_pays(m, lo)) {
    return 0;
  }
  m->code[next].flags |= RM_F_DEAD;
  return rm_range_emit(m, at, a.reg, lo, hi, RISCV_OP_BGEU, m->code[at].obj);
}

static int rm_range_round(RmFunc *m) {
  RmDefs d;
  int *refs = calloc((size_t)m->nlabel + 1, sizeof(int));
  int changed = 0;
  int i;
  if (!refs || !rm_defs_build(m, &d)) {
    free(refs);
    return 0;
  }
  for (i = 0; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    if (in->kind == RM_JUMP || in->kind == RM_BRANCH) {
      refs[in->obj]++;
    }
  }
  for (i = 0; i < m->count && !changed; i++) {
    if (m->code[i].kind == RM_BRANCH &&
        !(m->code[i].flags & (RM_F_COPIED_TEST | RM_F_UNLIKELY))) {
      changed = rm_range_adjacent(m, &d, i) || rm_range_rotated(m, &d, refs, i);
    }
  }
  rm_defs_free(&d);
  free(refs);
  rm_compact(m);
  return changed;
}

static int rm_range_rounds(RmFunc *m) {
  int changed = 0;
  int rounds = 0;
  while (rounds++ < 64 && !m->failed && rm_range_round(m)) {
    changed = 1;
  }
  return changed;
}

static int rm_range_live_count(const uint64_t *live, size_t words) {
  int n = 0;
  size_t w;
  for (w = 0; w < words; w++) {
    n += __builtin_popcountll(live[w]);
  }
  return n;
}

static int *rm_range_held(const RmFunc *m, const RmCfg *g) {
  int n = m->nvreg - RM_VREG0;
  int *defs = malloc(((size_t)n + 1) * sizeof(int));
  int *held = malloc(((size_t)n + 1) * sizeof(int));
  int i;
  if (!defs || !held) {
    free(defs);
    free(held);
    return NULL;
  }
  rm_count_defs(m, defs);
  for (i = 0; i <= n; i++) {
    held[i] = -1;
  }
  for (i = 0; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    if (in->kind == RM_LI && !(in->flags & RM_F_DEAD) && rm_is_vreg(in->rd) &&
        defs[in->rd - RM_VREG0] == 1) {
      held[in->rd - RM_VREG0] = g->b.block_of[i];
    }
  }
  free(defs);
  return held;
}

static int64_t rm_range_reloads(const RmFunc *m, const RmCfg *g,
                                const RmLive *L, const int64_t *freq,
                                const int *held, int k, uint64_t *live) {
  int64_t extra = 0;
  int i;
  memcpy(live, L->out + (size_t)k * L->words, L->words * sizeof(uint64_t));
  for (i = g->b.last[k]; i >= g->b.first[k]; i--) {
    const RmInst *in = &m->code[i];
    rm_live_step(in, live);
    if (in->kind == RM_BRANCH && !(in->flags & RM_F_DEAD) &&
        rm_range_live_count(live, L->words) >= RM_RANGE_PRESSURE) {
      int r[2];
      int j;
      r[0] = in->rs1;
      r[1] = in->rs2;
      for (j = 0; j < 2; j++) {
        if (rm_is_vreg(r[j]) && held[r[j] - RM_VREG0] >= 0 &&
            held[r[j] - RM_VREG0] != k) {
          extra += freq[k] * rm_core_cost(RISCV_COST_BASE);
        }
      }
    }
  }
  return extra;
}

static int64_t rm_range_pressure(const RmFunc *m) {
  RmCfg g;
  RmLive L;
  int64_t *freq;
  int *held;
  uint64_t *live;
  int64_t extra = 0;
  int k;
  if (!rm_cfg_build(m, &g)) {
    return 0;
  }
  if (!rm_live_build(m, &g.b, &L)) {
    rm_cfg_free(&g);
    return 0;
  }
  freq = malloc(((size_t)g.b.count + 1) * sizeof(int64_t));
  held = rm_range_held(m, &g);
  live = malloc((L.words ? L.words : 1) * sizeof(uint64_t));
  if (freq && held && live) {
    rm_exact_frequencies(m, &g, freq);
    for (k = 0; k < g.b.count; k++) {
      if (g.number[k] >= 0) {
        extra += rm_range_reloads(m, &g, &L, freq, held, k, live);
      }
    }
  }
  free(freq);
  free(held);
  free(live);
  rm_live_free(&L);
  rm_cfg_free(&g);
  return extra;
}

static long rm_range_price(const RmFunc *m) {
  int64_t weight = rm_exact_weight(m);
  return weight < 0 ? -1
                    : rm_trade_cost(rm_estimated_bytes(m),
                                    weight + rm_range_pressure(m));
}

static int rm_range_priced(RmFunc *m) {
  RmFunc trial;
  long before;
  long after;
  int kept = 0;
  if (!rm_copy(&trial, m)) {
    return 0;
  }
  g_rm_range_any = 1;
  kept = rm_range_rounds(&trial);
  g_rm_range_any = 0;
  if (kept && !trial.failed && rm_cleanup(&trial) && !trial.failed) {
    rm_hoist_invariants(&trial);
    kept = rm_cleanup(&trial) && !trial.failed;
  } else {
    kept = 0;
  }
  before = kept ? rm_range_price(m) : -1;
  after = kept ? rm_range_price(&trial) : -1;
  kept = kept && before >= 0 && after >= 0 &&
         (after < before || (after == before && rm_estimated_bytes(&trial) <
                                                    rm_estimated_bytes(m)));
  if (before >= 0 && after >= 0) {
    rm_why_trade("spans", 0, m, &trial, kept, -1);
  }
  if (kept) {
    RmFunc old = *m;
    *m = trial;
    trial = old;
  }
  rm_free(&trial);
  return kept;
}

int rm_fuse_ranges(RmFunc *m) {
  int changed = rm_range_rounds(m);
  if (!m->failed && !m->thrifty && rm_release() &&
      rm_objective() != RM_OBJECTIVE_SIZE &&
      !rm_pass_skipped("spancost") && !rm_pass_skipped("spanprice")) {
    if (changed && !rm_cleanup(m)) {
      return changed;
    }
    changed |= rm_range_priced(m);
  }
  return changed;
}
