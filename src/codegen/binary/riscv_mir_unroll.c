#include "codegen/binary/riscv_mir_opt.h"

#include "common.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#define RM_UNROLL_TRIPS 16
#define RM_UNROLL_SPAN 512
#define RM_SHARE_SPAN 4096
#define RM_TRIP_LIMIT 4096
#define RM_TRIP_DEFAULT 8
#define RM_TRIP_FEW 2
#define RM_WIDE_TRIPS (1 << 16)
#define RM_FORM_STEPS 64
#define RM_AVAIL 32
#define RM_LAG_LIMIT 2047
#define RM_UNROLL_MARGIN 128
#define RM_UNROLL_CHOICES 8
#define RM_UNROLL_RING 7
#define RM_RING_DEPTH 12
#define RM_UNROLL_COMPLETE 6
#define RM_FULL_TRIPS 64
#define RM_OWN_TRIPS 32
#define RM_COMPLETE_TOTAL 1024
#define RM_COMPLETE_FAILS 64
#define RM_COMPLETE_ROUNDS 512
#define RM_UNROLL_NEST 3
#define RM_UNROLL_NEST_ROOM 4
#define RM_SPEED_SIZE_SHARE 8
#define RM_SPLIT_RANGES 8
#define RM_SPLIT_TESTS 16
#define RM_F_SPLIT_MARK (1u << 20)

typedef enum {
  RM_FORM_NONE = 0,
  RM_FORM_CONST,
  RM_FORM_FRAME,
  RM_FORM_DEF,
  RM_FORM_REG
} RmFormKind;

typedef struct {
  RmFormKind kind;
  int id;
  int64_t offset;
} RmForm;

typedef struct {
  int entry;
  int body;
  int test;
  int latch;
  int iv;
  int limit;
  int step_at;
  int64_t step;
  int word_step;
  int plain;
  int known;
  int64_t start;
  int trips;
} RmLoopShape;

static MTLC_THREAD_LOCAL int g_rm_exact_trips = 0;
static MTLC_THREAD_LOCAL int g_rm_split_scope = 0;
static MTLC_THREAD_LOCAL int g_rm_trial_label = -1;
static MTLC_THREAD_LOCAL int64_t g_rm_measured_before = -1;
static MTLC_THREAD_LOCAL long g_rm_plain_before = 0;
static MTLC_THREAD_LOCAL int g_rm_own[RM_SPLIT_RANGES];
static MTLC_THREAD_LOCAL int g_rm_nown = 0;
static MTLC_THREAD_LOCAL int g_rm_ring_mode = 0;
static MTLC_THREAD_LOCAL const RmFunc *g_rm_hint_func = NULL;
static MTLC_THREAD_LOCAL RmTripMemo *g_rm_trip_memo = NULL;
static MTLC_THREAD_LOCAL int g_rm_hint_at[RM_SPLIT_TESTS];
static MTLC_THREAD_LOCAL int64_t g_rm_hint_taken[RM_SPLIT_TESTS];
static MTLC_THREAD_LOCAL int64_t g_rm_hint_reached[RM_SPLIT_TESTS];
static MTLC_THREAD_LOCAL int g_rm_nhint = 0;

int rm_split_hint(const RmFunc *m, int at, int taken, int64_t freq,
                  int64_t *share) {
  int k;
  if (m != g_rm_hint_func || m->code[at].kind != RM_BRANCH) {
    return 0;
  }
  for (k = 0; k < g_rm_nhint; k++) {
    if (g_rm_hint_at[k] == at) {
      int64_t yes = g_rm_hint_reached[k] > 0
                        ? (int64_t)((double)freq * (double)g_rm_hint_taken[k] /
                                    (double)g_rm_hint_reached[k])
                        : 0;
      *share = taken ? yes : freq - yes;
      return 1;
    }
  }
  return 0;
}

static int rm_split_own(int label) {
  int k;
  for (k = 0; k < g_rm_nown; k++) {
    if (g_rm_own[k] == label) {
      return 1;
    }
  }
  return 0;
}

static void rm_split_own_set(int n, const int *labels) {
  int k;
  g_rm_nown = n;
  for (k = 0; k < n; k++) {
    g_rm_own[k] = labels[k];
  }
}

static int rm_is_control(const RmInst *in) {
  return in->kind == RM_JUMP || in->kind == RM_BRANCH || in->kind == RM_RET ||
         in->kind == RM_CALL || in->kind == RM_ENTRY;
}

static int rm_defines(const RmInst *in, int reg) {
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

static int rm_span_of(const RmFunc *m, int label) {
  int k;
  for (k = 0; k < m->nshare; k++) {
    if (m->share_label[k] == label) {
      return RM_SHARE_SPAN;
    }
  }
  return RM_UNROLL_SPAN;
}

static int rm_find_label(const RmFunc *m, int from, int label) {
  int i;
  int span = rm_span_of(m, label);
  int low = from > span ? from - span : 0;
  for (i = from - 1; i >= low; i--) {
    if (m->code[i].kind == RM_LABEL && m->code[i].obj == label) {
      return i;
    }
  }
  return -1;
}

static int rm_shape_bounds(const RmFunc *m, int latch, RmLoopShape *s) {
  int i;
  memset(s, 0, sizeof(*s));
  s->latch = latch;
  s->entry = -1;
  s->test = -1;
  s->iv = RM_NONE;
  if (m->code[latch].kind != RM_BRANCH) {
    return 0;
  }
  s->body = rm_find_label(m, latch, m->code[latch].obj);
  if (s->body < 0) {
    return 0;
  }
  for (i = latch - 1; i > s->body; i--) {
    if (m->code[i].kind == RM_LABEL) {
      s->test = i;
      break;
    }
    if (rm_is_control(&m->code[i])) {
      break;
    }
  }
  if (s->body > 0 && m->code[s->body - 1].kind == RM_JUMP) {
    if (s->test < 0 || m->code[s->body - 1].obj != m->code[s->test].obj) {
      return 0;
    }
    s->entry = s->body - 1;
  } else {
    s->test = -1;
  }
  return 1;
}

static int rm_single_def_in(const RmFunc *m, int from, int to, int reg) {
  int found = -1;
  int i;
  for (i = from; i <= to; i++) {
    if (rm_defines(&m->code[i], reg)) {
      if (found >= 0) {
        return -2;
      }
      found = i;
    }
  }
  return found;
}

static int rm_conditional_at(const RmFunc *m, const RmLoopShape *s, int at) {
  int i;
  for (i = s->body + 1; i < at; i++) {
    const RmInst *in = &m->code[i];
    int j;
    if (in->kind != RM_JUMP && in->kind != RM_BRANCH) {
      continue;
    }
    for (j = at + 1; j < s->latch; j++) {
      if (m->code[j].kind == RM_LABEL && m->code[j].obj == in->obj) {
        return 1;
      }
    }
  }
  return 0;
}

static int rm_step_inst(const RmInst *in, int reg) {
  return in->kind == RM_OP &&
         (in->op == RISCV_OP_ADDI || in->op == RISCV_OP_ADDIW) &&
         in->rd == reg && in->rs1 == reg;
}

static int rm_unique_def(const RmFunc *m, int reg);

static int rm_fixed_limit(const RmFunc *m, const RmLoopShape *s, int reg) {
  int at = rm_single_def_in(m, s->body, s->latch, reg);
  return at == -1 || (g_rm_split_scope && at >= 0 &&
                      m->code[at].kind == RM_LI && rm_unique_def(m, reg) == at);
}

static int rm_shape_counter(const RmFunc *m, RmLoopShape *s, int reg,
                            int other) {
  int at;
  if (!rm_is_vreg(reg)) {
    return 0;
  }
  at = rm_single_def_in(m, s->body, s->latch, reg);
  if (at < 0 || !rm_step_inst(&m->code[at], reg) ||
      (s->test >= 0 && at > s->test) || rm_conditional_at(m, s, at)) {
    return 0;
  }
  if (other != RISCV_ZERO &&
      (!rm_is_vreg(other) || !rm_fixed_limit(m, s, other))) {
    return 0;
  }
  s->iv = reg;
  s->limit = other;
  s->step_at = at;
  s->step = m->code[at].imm;
  s->word_step = m->code[at].op == RISCV_OP_ADDIW;
  return s->step != 0;
}

static void rm_memo_defs(RmTripMemo *t) {
  int regs[40];
  int top = RM_VREG0;
  int i;
  int k;
  for (i = 0; i < t->m->count; i++) {
    int n = rm_defs(&t->m->code[i], regs);
    for (k = 0; k < n; k++) {
      top = regs[k] >= top ? regs[k] + 1 : top;
    }
  }
  t->def = malloc(((size_t)(top - RM_VREG0) + 1) * sizeof(int));
  if (!t->def) {
    return;
  }
  t->ndef = top - RM_VREG0;
  for (k = 0; k < t->ndef; k++) {
    t->def[k] = -2;
  }
  for (i = 0; i < t->m->count; i++) {
    int n = rm_defs(&t->m->code[i], regs);
    for (k = 0; k < n; k++) {
      int *d;
      if (!rm_is_vreg(regs[k])) {
        continue;
      }
      d = &t->def[regs[k] - RM_VREG0];
      *d = *d == -2 ? i : (*d == i ? i : -1);
    }
  }
}

static int rm_unique_def(const RmFunc *m, int reg) {
  RmTripMemo *t = g_rm_trip_memo;
  int found = -1;
  int i;
  if (t && t->m == m && rm_is_vreg(reg)) {
    if (!t->def) {
      rm_memo_defs(t);
    }
    if (t->def) {
      found = reg - RM_VREG0 < t->ndef ? t->def[reg - RM_VREG0] : -1;
      return found < 0 ? -1 : found;
    }
  }
  for (i = 0; i < m->count; i++) {
    if (rm_defines(&m->code[i], reg)) {
      if (found >= 0) {
        return -1;
      }
      found = i;
    }
  }
  return found;
}

static int rm_form_step(const RmInst *def, int at, int *reg, RmForm *f) {
  switch (def->kind) {
  case RM_LI:
    f->kind = RM_FORM_CONST;
    f->offset += def->imm;
    return 0;
  case RM_FRAME:
    f->kind = RM_FORM_FRAME;
    f->id = def->obj;
    f->offset += def->imm;
    return 0;
  case RM_MV:
    if (rm_is_vreg(def->rs1)) {
      *reg = def->rs1;
      return 1;
    }
    break;
  case RM_OP:
    if (def->op == RISCV_OP_ADDI &&
        (rm_is_vreg(def->rs1) || def->rs1 == RISCV_ZERO)) {
      f->offset += def->imm;
      *reg = def->rs1;
      return 1;
    }
    break;
  default:
    break;
  }
  f->kind = RM_FORM_DEF;
  f->id = at;
  return 0;
}

static int rm_local_def(const RmFunc *m, int from, int reg) {
  int at = from;
  while (at >= 0 && !rm_defines(&m->code[at], reg)) {
    if (m->code[at].kind == RM_LABEL ||
        (rm_is_control(&m->code[at]) && m->code[at].kind != RM_BRANCH)) {
      return -1;
    }
    at--;
  }
  return at;
}

static int rm_stable_source(const RmFunc *m, const RmInst *def) {
  if (def->kind != RM_MV &&
      (def->kind != RM_OP || def->op != RISCV_OP_ADDI)) {
    return 1;
  }
  return def->rs1 == RISCV_ZERO ||
         (rm_is_vreg(def->rs1) && rm_unique_def(m, def->rs1) >= 0);
}

static void rm_entry_form(const RmFunc *m, int from, int reg, RmForm *f) {
  int steps = 0;
  int at = from;
  int local = 1;
  f->kind = RM_FORM_NONE;
  f->id = 0;
  f->offset = 0;
  while (steps++ < RM_FORM_STEPS) {
    int found = -1;
    if (reg == RISCV_ZERO) {
      f->kind = RM_FORM_CONST;
      return;
    }
    if (!rm_is_vreg(reg)) {
      return;
    }
    if (local) {
      found = rm_local_def(m, at, reg);
      local = found >= 0;
    }
    if (found < 0) {
      found = rm_unique_def(m, reg);
      if (found < 0) {
        f->kind = RM_FORM_REG;
        f->id = reg;
        return;
      }
      if (!rm_stable_source(m, &m->code[found])) {
        f->kind = RM_FORM_DEF;
        f->id = found;
        return;
      }
    }
    if (!rm_form_step(&m->code[found], found, &reg, f)) {
      return;
    }
    at = found - 1;
  }
  f->kind = RM_FORM_NONE;
}

static int64_t rm_wrap(const RmFunc *m, int64_t v, int word_step) {
  return m->xlen == 32 || word_step ? (int64_t)(int32_t)v : v;
}

static int rm_compare_holds(int op, int64_t a, int64_t b) {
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

static int rm_test_holds(const RmFunc *m, const RmLoopShape *s, int64_t iv,
                         int64_t limit) {
  const RmInst *test = &m->code[s->latch];
  int64_t a = test->rs1 == s->iv ? iv : limit;
  int64_t b = test->rs1 == s->iv ? limit : iv;
  return rm_compare_holds(test->op, a, b);
}

static int rm_count_constant(const RmFunc *m, RmLoopShape *s, int64_t start,
                             int64_t limit) {
  int64_t v = rm_wrap(m, start, 0);
  int64_t plain = v;
  int count = 0;
  limit = rm_wrap(m, limit, 0);
  s->plain = 1;
  if (s->entry < 0) {
    v = rm_wrap(m, v + s->step, s->word_step);
    plain += s->step;
    s->plain = v == plain;
    count = 1;
  }
  int most = g_rm_exact_trips > 1 ? RM_WIDE_TRIPS : RM_TRIP_LIMIT;
  while (count <= most && rm_test_holds(m, s, v, limit)) {
    v = rm_wrap(m, v + s->step, s->word_step);
    plain += s->step;
    if (v != plain) {
      s->plain = 0;
    }
    count++;
  }
  return count <= most ? count : -1;
}

static int rm_count_distance(const RmFunc *m, RmLoopShape *s, int64_t d) {
  int64_t n;
  s->plain = 0;
  if (m->code[s->latch].op != RISCV_OP_BNE || s->word_step ||
      d % s->step != 0) {
    return -1;
  }
  n = d / s->step;
  if (n < 0 || n > (g_rm_exact_trips > 1 ? RM_WIDE_TRIPS : RM_TRIP_LIMIT) ||
      (n == 0 && s->entry < 0)) {
    return -1;
  }
  return (int)n;
}

static int rm_shape_trips(const RmFunc *m, RmLoopShape *s) {
  const RmInst *test = &m->code[s->latch];
  RmForm a;
  RmForm b;
  int from = (s->entry >= 0 ? s->entry : s->body) - 1;
  if (!rm_shape_counter(m, s, test->rs1, test->rs2) &&
      !rm_shape_counter(m, s, test->rs2, test->rs1)) {
    return 0;
  }
  rm_entry_form(m, from, s->iv, &a);
  rm_entry_form(m, from, s->limit, &b);
  if (a.kind == RM_FORM_NONE || a.kind != b.kind) {
    return 0;
  }
  if (a.kind == RM_FORM_CONST) {
    s->trips = rm_count_constant(m, s, a.offset, b.offset);
    s->known = 1;
    s->start = a.offset;
  } else if (a.id == b.id) {
    s->trips = rm_count_distance(m, s, b.offset - a.offset);
  } else {
    s->trips = -1;
  }
  return s->trips >= 0;
}

void rm_exact_trips(int on) { g_rm_exact_trips = on; }

int rm_exact_mode(void) { return g_rm_exact_trips; }

static int rm_unknown_trips(void) {
  return g_rm_exact_trips == 3 ? RM_TRIP_FEW : RM_TRIP_DEFAULT;
}

static int rm_share_whole(const RmFunc *m, int label) {
  int k;
  for (k = 0; k < m->nshare; k++) {
    if (m->share_label[k] == label) {
      return m->share_whole[k];
    }
  }
  return 0;
}

static int rm_estimated_trips(const RmFunc *m, int latch) {
  RmLoopShape s;
  int64_t unrolled = m->code[latch].imm > 0 ? m->code[latch].imm : 1;
  int known = rm_shape_bounds(m, latch, &s) && rm_shape_trips(m, &s) &&
              s.trips >= 1;
  int64_t total = known ? RM_TRIP_DEFAULT : rm_unknown_trips();
  int limit = g_rm_exact_trips > 1 ? RM_WIDE_TRIPS : RM_UNROLL_TRIPS;
  int whole = known ? rm_share_whole(m, m->code[latch].obj) : 0;
  int own = known && ((m->code[latch].obj == g_rm_trial_label &&
                       (s.trips * unrolled <= RM_OWN_TRIPS || whole > 0)) ||
                      rm_split_own(m->code[latch].obj));
  if (own || (known && s.trips * unrolled <= limit && whole <= limit)) {
    total = s.trips * unrolled;
  } else if (whole > 0) {
    total = RM_TRIP_DEFAULT * s.trips * unrolled / whole;
    total = total > 0 ? total : 1;
  }
  total = total / unrolled > 0 ? total / unrolled : 1;
  return (int)total + (s.entry >= 0);
}

static int rm_loop_latch(const RmFunc *m, const RmCfg *g, int head) {
  int latch = g->b.last[head];
  int p;
  if (m->code[latch].kind != RM_BRANCH ||
      rm_find_label(m, latch, m->code[latch].obj) < 0) {
    latch = -1;
    for (p = g->pred_start[head]; p < g->pred_start[head + 1]; p++) {
      int pred = g->pred_list[p];
      if (rm_cfg_dominates(g, head, pred) &&
          m->code[g->b.last[pred]].kind == RM_BRANCH) {
        latch = g->b.last[pred];
      }
    }
  }
  return latch;
}

int rm_loop_counted(const RmFunc *m, const RmCfg *g, int head) {
  int latch = rm_loop_latch(m, g, head);
  RmLoopShape s;
  return latch >= 0 && rm_shape_bounds(m, latch, &s) &&
         rm_shape_trips(m, &s) && s.trips >= 1;
}

void rm_trips_begin(RmTripMemo *t, const RmFunc *m, const RmCfg *g) {
  int k;
  if (g_rm_trip_memo && g_rm_trip_memo->m == m && g_rm_trip_memo->g == g) {
    t->m = NULL;
    return;
  }
  t->m = m;
  t->g = g;
  t->def = NULL;
  t->ndef = 0;
  t->outer = g_rm_trip_memo;
  t->trips = malloc(((size_t)g->b.count + 1) * sizeof(int));
  for (k = 0; t->trips && k < g->b.count; k++) {
    t->trips[k] = INT_MIN;
  }
  g_rm_trip_memo = t;
}

void rm_trips_end(RmTripMemo *t) {
  if (!t->m) {
    return;
  }
  g_rm_trip_memo = t->outer;
  free(t->trips);
  free(t->def);
}

static int rm_loop_trips_of(const RmFunc *m, const RmCfg *g, int head);

int rm_loop_trips(const RmFunc *m, const RmCfg *g, int head) {
  RmTripMemo *t = g_rm_trip_memo;
  if (!t || t->m != m || t->g != g || !t->trips) {
    return rm_loop_trips_of(m, g, head);
  }
  if (t->trips[head] == INT_MIN) {
    t->trips[head] = rm_loop_trips_of(m, g, head);
  }
  return t->trips[head];
}

static int rm_loop_trips_of(const RmFunc *m, const RmCfg *g, int head) {
  int latch;
  int p;
  if (rm_profile_trips(m, g, head, &p)) {
    return p;
  }
  if (!g_rm_exact_trips) {
    return RM_TRIP_DEFAULT;
  }
  latch = rm_loop_latch(m, g, head);
  if (latch < 0) {
    return rm_unknown_trips();
  }
  return rm_estimated_trips(m, latch);
}

int rm_loop_exit_share(const RmFunc *m, const RmCfg *g, int from, int to) {
  int loop = g->block_loop[from];
  if (!g_rm_exact_trips) {
    return RM_TRIP_DEFAULT;
  }
  while (loop >= 0 && rm_cfg_in_loop(g, loop, to)) {
    loop = g->loop_parent[loop];
  }
  return loop >= 0 ? rm_loop_trips(m, g, g->loop_head[loop]) : RM_TRIP_DEFAULT;
}

static int rm_merge_steps(RmFunc *m, int from, int to) {
  RmDefs d;
  int removed = 0;
  int i;
  if (!rm_defs_build(m, &d)) {
    return 0;
  }
  for (i = from; i <= to; i++) {
    RmInst *mv = &m->code[i];
    const RmInst *add;
    int at;
    int t;
    if (mv->kind != RM_MV || !rm_is_vreg(mv->rd) || !rm_is_vreg(mv->rs1)) {
      continue;
    }
    t = mv->rs1 - RM_VREG0;
    add = rm_single_def(&d, mv->rs1);
    at = add ? (int)(add - m->code) : -1;
    if (at < from || at >= i || d.uses[t] != 1 || add->kind != RM_OP ||
        (add->op != RISCV_OP_ADDI && add->op != RISCV_OP_ADDIW) ||
        add->rs1 != mv->rd ||
        rm_single_def_in(m, at + 1, i - 1, mv->rd) != -1) {
      continue;
    }
    rm_fill(mv, RM_OP, (RiscvOp)add->op, mv->rd, mv->rd, RM_NONE, add->imm,
            RM_NONE);
    m->code[at].flags |= RM_F_DEAD;
    d.uses[t] = 0;
    removed++;
  }
  rm_defs_free(&d);
  return removed;
}

int rm_merge_all_steps(RmFunc *m) {
  int removed = m->count > 0 ? rm_merge_steps(m, 0, m->count - 1) : 0;
  rm_compact(m);
  return removed;
}

static int rm_label_refs(const RmFunc *m, int label, int from, int to) {
  int count = 0;
  int i;
  for (i = from; i <= to; i++) {
    const RmInst *in = &m->code[i];
    if ((in->kind == RM_JUMP || in->kind == RM_BRANCH) && in->obj == label) {
      count++;
    }
  }
  return count;
}

static int rm_region_closed(const RmFunc *m, const RmLoopShape *s, int back) {
  int i;
  if (rm_label_refs(m, m->code[s->body].obj, 0, m->count - 1) != 1) {
    return 0;
  }
  for (i = s->body + 1; i < s->latch; i++) {
    const RmInst *in = &m->code[i];
    if (in->kind == RM_RET || in->kind == RM_CALL || in->kind == RM_ENTRY ||
        (in->flags & RM_F_VOLATILE)) {
      return 0;
    }
    if (in->kind == RM_LABEL) {
      int inside = rm_label_refs(m, in->obj, s->body, s->latch);
      int all = rm_label_refs(m, in->obj, 0, m->count - 1);
      if (all != inside + (i == s->test && s->entry >= 0 ? 1 : 0)) {
        return 0;
      }
    }
    if (in->kind == RM_JUMP || in->kind == RM_BRANCH) {
      int j;
      int found = 0;
      for (j = back ? s->body + 1 : i + 1; j < s->latch && !found; j++) {
        found = m->code[j].kind == RM_LABEL && m->code[j].obj == in->obj;
      }
      if (!found) {
        return 0;
      }
    }
  }
  return 1;
}

typedef struct {
  RmFunc *m;
  RmInst *out;
  int n;
  int cap;
  int64_t *lag;
  int *lagging;
  int nlagging;
  RmInst avail[RM_AVAIL];
  int navail;
  int plain;
  int failed;
} RmStride;

static void rm_stride_put(RmStride *t, const RmInst *in) {
  if (t->n == t->cap) {
    int cap = t->cap * 2 + 64;
    RmInst *grown = realloc(t->out, (size_t)cap * sizeof(*grown));
    if (!grown) {
      t->failed = 1;
      return;
    }
    t->out = grown;
    t->cap = cap;
  }
  t->out[t->n++] = *in;
}

static void rm_stride_kill(RmStride *t, int reg) {
  int k;
  for (k = 0; k < t->navail; k++) {
    const RmInst *a = &t->avail[k];
    if (a->rd == reg || a->rs1 == reg || a->rs2 == reg) {
      t->avail[k--] = t->avail[--t->navail];
    }
  }
}

static int64_t rm_lag_of(const RmStride *t, int reg) {
  return rm_is_vreg(reg) ? t->lag[reg - RM_VREG0] : 0;
}

static void rm_lag_set(RmStride *t, int reg, int64_t lag) {
  int k;
  if (!rm_is_vreg(reg)) {
    return;
  }
  if (lag != 0 && t->lag[reg - RM_VREG0] == 0) {
    t->lagging[t->nlagging++] = reg;
  }
  if (lag == 0 && t->lag[reg - RM_VREG0] != 0) {
    for (k = 0; k < t->nlagging; k++) {
      if (t->lagging[k] == reg) {
        t->lagging[k] = t->lagging[--t->nlagging];
        break;
      }
    }
  }
  t->lag[reg - RM_VREG0] = lag;
}

static void rm_stride_flush(RmStride *t, int reg) {
  int64_t lag = rm_lag_of(t, reg);
  RmInst in;
  if (lag == 0) {
    return;
  }
  rm_fill(&in, RM_OP, RISCV_OP_ADDI, reg, reg, RM_NONE, lag, RM_NONE);
  rm_stride_put(t, &in);
  rm_stride_kill(t, reg);
  rm_lag_set(t, reg, 0);
}

static void rm_stride_flush_all(RmStride *t) {
  while (t->nlagging > 0) {
    rm_stride_flush(t, t->lagging[t->nlagging - 1]);
  }
  t->navail = 0;
}

static int rm_lag_fits(int64_t lag) {
  return lag >= -RM_LAG_LIMIT && lag <= RM_LAG_LIMIT;
}

static void rm_stride_define(RmStride *t, const RmInst *in, int64_t lag) {
  int regs[40];
  int n = rm_defs(in, regs);
  int k;
  rm_stride_put(t, in);
  for (k = 0; k < n; k++) {
    rm_stride_kill(t, regs[k]);
    rm_lag_set(t, regs[k], 0);
  }
  if (n == 1) {
    rm_lag_set(t, regs[0], lag);
  }
}

static int rm_stride_ring(RmStride *t, const RmInst *in) {
  RmInst add;
  RmInst copy = *in;
  int64_t lag;
  if (!g_rm_ring_mode || in->kind != RM_OP || in->op != RISCV_OP_ANDI ||
      !rm_is_vreg(in->rs1) || rm_lag_of(t, in->rs1) == 0) {
    return 0;
  }
  lag = rm_lag_of(t, in->rs1);
  copy.rs1 = rm_vreg(t->m);
  rm_fill(&add, RM_OP, RISCV_OP_ADDI, copy.rs1, in->rs1, RM_NONE, lag,
          RM_NONE);
  rm_stride_put(t, &add);
  rm_stride_define(t, &copy, 0);
  return 1;
}

static void rm_stride_plain(RmStride *t, const RmInst *in) {
  int regs[40];
  int n = rm_uses(in, regs);
  int k;
  if (rm_stride_ring(t, in)) {
    return;
  }
  for (k = 0; k < n; k++) {
    rm_stride_flush(t, regs[k]);
  }
  rm_stride_define(t, in, 0);
}

static int rm_stride_memory(RmStride *t, const RmInst *in) {
  RiscvFormat f;
  RmInst copy = *in;
  int64_t lag;
  if (in->kind != RM_OP || in->obj >= 0) {
    return 0;
  }
  f = riscv_op_info((RiscvOp)in->op)->format;
  if (f != RISCV_FMT_LOAD && f != RISCV_FMT_S) {
    return 0;
  }
  lag = rm_lag_of(t, in->rs1);
  if (lag != 0 && rm_lag_fits(in->imm + lag) && !(in->flags & RM_F_VOLATILE)) {
    copy.imm += lag;
  } else {
    rm_stride_flush(t, in->rs1);
  }
  if (f == RISCV_FMT_S) {
    if (in->rs2 != in->rs1 || copy.imm == in->imm) {
      rm_stride_flush(t, in->rs2);
    } else {
      rm_stride_flush(t, in->rs1);
      copy.imm = in->imm;
    }
    rm_stride_put(t, &copy);
    return 1;
  }
  rm_stride_define(t, &copy, 0);
  return 1;
}

static int rm_same_inst(const RmInst *a, const RmInst *b) {
  return a->kind == b->kind && a->op == b->op && a->rd == b->rd &&
         a->rs1 == b->rs1 && a->rs2 == b->rs2 && a->imm == b->imm;
}

static void rm_stride_value(RmStride *t, const RmInst *in, int64_t lag) {
  int k;
  if (!rm_lag_fits(lag)) {
    rm_stride_plain(t, in);
    return;
  }
  for (k = 0; k < t->navail; k++) {
    if (rm_same_inst(&t->avail[k], in)) {
      rm_lag_set(t, in->rd, lag);
      return;
    }
  }
  rm_stride_define(t, in, lag);
  if (in->rd != in->rs1 && in->rd != in->rs2 && t->navail < RM_AVAIL) {
    t->avail[t->navail++] = *in;
  }
}

static int rm_stride_affine(RmStride *t, const RmInst *in) {
  int64_t a;
  int64_t b;
  if (!rm_is_vreg(in->rd) || (in->flags & RM_F_VOLATILE)) {
    return 0;
  }
  a = rm_lag_of(t, in->rs1);
  b = rm_lag_of(t, in->rs2);
  if (in->kind == RM_MV) {
    rm_stride_define(t, in, a);
    return 1;
  }
  if (in->kind != RM_OP) {
    return 0;
  }
  switch (in->op) {
  case RISCV_OP_ADDI:
    if (in->rd == in->rs1) {
      if (!rm_lag_fits(a + in->imm)) {
        rm_stride_flush(t, in->rd);
        a = 0;
      }
      rm_lag_set(t, in->rd, a + in->imm);
      return 1;
    }
    rm_stride_value(t, in, a);
    return 1;
  case RISCV_OP_SLLI:
    if (in->imm > 8) {
      return 0;
    }
    rm_stride_value(t, in, (int64_t)((uint64_t)a << in->imm));
    return 1;
  case RISCV_OP_ADD:
    rm_stride_value(t, in, a + b);
    return 1;
  case RISCV_OP_SUB:
    rm_stride_value(t, in, a - b);
    return 1;
  default:
    return 0;
  }
}

static void rm_stride_step(RmStride *t, const RmInst *in) {
  if (in->kind == RM_LABEL || rm_is_control(in)) {
    rm_stride_flush_all(t);
    rm_stride_put(t, in);
    return;
  }
  if (in->kind == RM_OP && in->op == RISCV_OP_ADDIW && in->rd == t->plain &&
      in->rs1 == t->plain) {
    RmInst plain = *in;
    plain.op = RISCV_OP_ADDI;
    rm_stride_affine(t, &plain);
    return;
  }
  if (rm_stride_memory(t, in) || rm_stride_affine(t, in)) {
    return;
  }
  rm_stride_plain(t, in);
}

static int rm_fold_strides(RmFunc *m, int from, int to, int plain) {
  RmStride t;
  int nv = m->nvreg - RM_VREG0;
  int i;
  memset(&t, 0, sizeof(t));
  t.m = m;
  t.plain = plain;
  t.lag = calloc((size_t)nv + 1 + (size_t)(to - from), sizeof(int64_t));
  t.lagging =
      malloc(((size_t)nv + 1 + (size_t)(to - from)) * sizeof(int));
  if (!t.lag || !t.lagging) {
    free(t.lag);
    free(t.lagging);
    return 0;
  }
  for (i = 0; i < from; i++) {
    rm_stride_put(&t, &m->code[i]);
  }
  for (i = from; i < to; i++) {
    rm_stride_step(&t, &m->code[i]);
  }
  rm_stride_flush_all(&t);
  for (i = to; i < m->count; i++) {
    rm_stride_put(&t, &m->code[i]);
  }
  free(t.lag);
  free(t.lagging);
  if (t.failed) {
    free(t.out);
    return 0;
  }
  free(m->code);
  m->code = t.out;
  m->count = t.n;
  m->cap = t.cap;
  return 1;
}

typedef struct {
  RmFunc *m;
  const RmLoopShape *s;
  RmInst *out;
  int n;
  int *fresh;
} RmCopies;

static void rm_copy_range(RmCopies *c, int from, int to, int rename) {
  const RmFunc *m = c->m;
  int i;
  for (i = from; i < to; i++) {
    RmInst in = m->code[i];
    if (in.kind == RM_LABEL || in.kind == RM_JUMP || in.kind == RM_BRANCH) {
      if (!rename || c->fresh[in.obj] == RM_NONE) {
        continue;
      }
      in.obj = c->fresh[in.obj];
    }
    c->out[c->n++] = in;
  }
}

static void rm_fresh_labels(RmCopies *c) {
  RmFunc *m = c->m;
  const RmLoopShape *s = c->s;
  int i;
  for (i = s->body + 1; i < s->latch; i++) {
    const RmInst *in = &m->code[i];
    if (in->kind == RM_LABEL) {
      c->fresh[in->obj] =
          rm_label_refs(m, in->obj, s->body, s->latch) > 0 ? rm_label(m)
                                                          : RM_NONE;
    }
  }
}

static int rm_unroll_one(RmFunc *m, const RmLoopShape *s, int factor) {
  RmCopies c;
  int unit = s->latch - s->body - 1;
  int full = factor == s->trips;
  int head = full ? (s->entry >= 0 ? s->entry : s->body) : s->body + 1;
  int copies = full ? s->trips : factor - 1;
  int labels = m->nlabel;
  int cap = m->count + (unit + 1) * (copies + 1) + 8;
  int start;
  int end;
  int k;
  int i;
  if (!full) {
    int64_t before = m->code[s->latch].imm > 0 ? m->code[s->latch].imm : 1;
    m->code[s->latch].imm = before * factor;
  }
  c.m = m;
  c.s = s;
  c.n = 0;
  c.out = malloc((size_t)cap * sizeof(*c.out));
  c.fresh = malloc(((size_t)labels + 1) * sizeof(int));
  if (!c.out || !c.fresh) {
    free(c.out);
    free(c.fresh);
    return 0;
  }
  for (i = 0; i < head; i++) {
    c.out[c.n++] = m->code[i];
  }
  start = c.n;
  if (full && s->entry >= 0) {
    rm_copy_range(&c, s->test + 1, s->latch, 0);
  }
  for (k = 0; k < copies; k++) {
    for (i = 0; i <= labels; i++) {
      c.fresh[i] = RM_NONE;
    }
    rm_fresh_labels(&c);
    if (full && s->known) {
      rm_fill(&c.out[c.n++], RM_LI, RISCV_OP_INVALID, s->iv, RM_NONE, RM_NONE,
              rm_wrap(m, s->start + (int64_t)k * s->step, s->word_step),
              RM_NONE);
    }
    rm_copy_range(&c, s->body + 1, s->latch, 1);
  }
  for (i = full ? s->latch + 1 : s->body + 1; i < m->count; i++) {
    c.out[c.n++] = m->code[i];
  }
  end = full ? start + (c.n - start - (m->count - s->latch - 1))
             : c.n - (m->count - s->latch - 1);
  free(c.fresh);
  free(m->code);
  m->code = c.out;
  m->cap = cap;
  m->count = c.n;
  if (!rm_fold_strides(m, start, end, s->plain ? s->iv : RM_NONE)) {
    return 0;
  }
  if (full && s->known && !rm_pass_skipped("fold") &&
      rm_fold_local_constants(m) == 2) {
    return rm_fold_strides(m, 0, m->count, RM_NONE);
  }
  return 1;
}

static long rm_unroll_margin(void) {
  return rm_objective() == RM_OBJECTIVE_SPEED ? RM_UNROLL_MARGIN / 4
                                              : RM_UNROLL_MARGIN;
}

static int rm_unroll_budget(void) {
  return rm_objective() == RM_OBJECTIVE_SPEED ? 256 : 128;
}

static int rm_complete_budget(void) {
  return rm_objective() == RM_OBJECTIVE_SPEED ? 2 * RM_COMPLETE_TOTAL
                                              : RM_COMPLETE_TOTAL;
}

static int64_t rm_ring_scale(const RmFunc *m, const RmLoopShape *s, int reg,
                             int depth, int *ok) {
  const RmInst *in;
  int at;
  if (reg == s->iv) {
    return 1;
  }
  at = rm_is_vreg(reg) ? rm_single_def_in(m, s->body, s->latch, reg) : -1;
  if (at == -1) {
    return 0;
  }
  in = at >= 0 ? &m->code[at] : NULL;
  if (!in || depth > RM_RING_DEPTH || rm_conditional_at(m, s, at)) {
    *ok = 0;
    return 0;
  }
  if (in->kind == RM_LI) {
    return 0;
  }
  if (in->kind == RM_MV) {
    return rm_ring_scale(m, s, in->rs1, depth + 1, ok);
  }
  if (in->kind == RM_OP &&
      (in->op == RISCV_OP_ADDI || in->op == RISCV_OP_ADDIW)) {
    return rm_ring_scale(m, s, in->rs1, depth + 1, ok);
  }
  if (in->kind == RM_OP && in->op == RISCV_OP_SLLI && in->imm < 16) {
    return rm_ring_scale(m, s, in->rs1, depth + 1, ok) *
           ((int64_t)1 << in->imm);
  }
  if (in->kind == RM_OP &&
      (in->op == RISCV_OP_ADD || in->op == RISCV_OP_ADDW)) {
    return rm_ring_scale(m, s, in->rs1, depth + 1, ok) +
           rm_ring_scale(m, s, in->rs2, depth + 1, ok);
  }
  if (in->kind == RM_OP &&
      (in->op == RISCV_OP_SUB || in->op == RISCV_OP_SUBW)) {
    return rm_ring_scale(m, s, in->rs1, depth + 1, ok) -
           rm_ring_scale(m, s, in->rs2, depth + 1, ok);
  }
  *ok = 0;
  return 0;
}

static int rm_ring_period(const RmFunc *m, const RmLoopShape *s, int at) {
  const RmInst *in = &m->code[at];
  int ok = 1;
  int64_t scale;
  uint64_t ring;
  uint64_t stride;
  if (in->kind != RM_OP || in->op != RISCV_OP_ANDI || in->imm <= 0 ||
      in->imm >= (1 << 20)) {
    return 1;
  }
  scale = rm_ring_scale(m, s, in->rs1, 0, &ok) * s->step;
  ring = 1;
  while (ring <= (uint64_t)in->imm) {
    ring <<= 1;
  }
  stride = (uint64_t)scale & (ring - 1);
  if (!ok || stride == 0) {
    return 1;
  }
  while ((stride & 1) == 0) {
    stride >>= 1;
    ring >>= 1;
  }
  return ring <= RM_FULL_TRIPS ? (int)ring : 0;
}

static int rm_carried(const RmFunc *m, const RmLoopShape *s, int reg,
                      int def) {
  int i;
  for (i = s->body + 1; i < def; i++) {
    int regs[40];
    int n = rm_uses(&m->code[i], regs);
    int k;
    for (k = 0; k < n; k++) {
      if (regs[k] == reg) {
        return 1;
      }
    }
  }
  return 0;
}

static int rm_rotation(const RmFunc *m, const RmLoopShape *s, int at) {
  int links = 0;
  int steps = 0;
  int reg = m->code[at].rd;
  while (steps++ <= RM_FULL_TRIPS && rm_is_vreg(reg)) {
    int def = rm_single_def_in(m, s->body, s->latch, reg);
    if (def < 0 || rm_conditional_at(m, s, def)) {
      break;
    }
    links += rm_carried(m, s, reg, def);
    if (m->code[def].kind != RM_MV) {
      break;
    }
    reg = m->code[def].rs1;
  }
  return links > 0 ? links : 1;
}

static int rm_chain_head(const RmFunc *m, const RmLoopShape *s, int at) {
  int i;
  for (i = s->body + 1; i < s->latch; i++) {
    if (m->code[i].kind == RM_MV && m->code[i].rs1 == m->code[at].rd &&
        !rm_conditional_at(m, s, i)) {
      return 0;
    }
  }
  return 1;
}

static int rm_gcd(int a, int b) {
  while (b != 0) {
    int t = a % b;
    a = b;
    b = t;
  }
  return a;
}

static int rm_lcm(int a, int b) {
  int64_t l = (int64_t)a / rm_gcd(a, b) * b;
  return l > RM_FULL_TRIPS ? 0 : (int)l;
}

static int rm_ring_factor(const RmFunc *m, const RmLoopShape *s) {
  int ring = 1;
  int turn = 1;
  int i;
  for (i = s->body + 1; i < s->latch && ring > 0 && turn > 0; i++) {
    int period = rm_ring_period(m, s, i);
    ring = period > 0 ? rm_lcm(ring, period) : 0;
    if (m->code[i].kind == RM_MV && rm_chain_head(m, s, i)) {
      turn = rm_lcm(turn, rm_rotation(m, s, i));
    }
  }
  if (ring <= 1 || turn <= 0) {
    return 0;
  }
  return rm_lcm(ring, turn);
}

static int rm_unroll_factor(const RmFunc *m, const RmLoopShape *s, int choice,
                            int room) {
  static const int partial[RM_UNROLL_CHOICES] = {0, 4, 2, 0, 8, 16, 0, 0};
  int whole = choice == 0 || choice == RM_UNROLL_COMPLETE;
  int factor = whole ? s->trips : partial[choice];
  int unit = 0;
  int i;
  if (choice == RM_UNROLL_RING) {
    factor = rm_ring_factor(m, s);
    return factor > 1 && factor < s->trips && s->trips % factor == 0 ? factor
                                                                      : 0;
  }
  for (i = s->body + 1; i < s->latch; i++) {
    unit += m->code[i].kind != RM_LABEL;
  }
  if (s->trips < 1 || factor > s->trips || s->trips % factor != 0 ||
      (!whole && factor == s->trips) || (whole && factor > RM_FULL_TRIPS)) {
    return 0;
  }
  if (whole && m->count + unit * (factor - 1) <= rm_complete_budget()) {
    return factor;
  }
  return choice != RM_UNROLL_COMPLETE &&
                 unit * factor <= rm_unroll_budget() * room
             ? factor
             : 0;
}

int rm_loop_entry(const RmFunc *m, int latch, int *entry, int *test,
                  int *trips) {
  RmLoopShape s;
  if (!rm_shape_bounds(m, latch, &s) || s.entry < 0) {
    return 0;
  }
  *entry = s.entry;
  *test = s.test;
  *trips = rm_shape_trips(m, &s) ? s.trips : -1;
  return 1;
}

int64_t rm_exact_weight(const RmFunc *m) {
  int before = g_rm_exact_trips;
  int64_t weight;
  g_rm_exact_trips = 1;
  weight = rm_dynamic_weight(m);
  g_rm_exact_trips = before;
  return weight;
}

static int rm_small_imm(int64_t v, int64_t low, int64_t high) {
  return v >= low && v <= high;
}

static int rm_inst_bytes(const RmFunc *m, const RmInst *in) {
  RiscvFormat f;
  int width;
  switch (in->kind) {
  case RM_LABEL:
    return 0;
  case RM_MV:
  case RM_JUMP:
  case RM_RET:
    return 2;
  case RM_LI:
    return rm_small_imm(in->imm, -32, 31)
               ? 2
               : (rm_small_imm(in->imm, -2048, 2047) ? 4 : 8);
  case RM_OP:
    break;
  default:
    return 4;
  }
  f = riscv_op_info((RiscvOp)in->op)->format;
  width = m->xlen / 8;
  if (f == RISCV_FMT_LOAD || f == RISCV_FMT_S) {
    return in->obj < 0 && rm_small_imm(in->imm, 0, 31 * width) ? 3 : 4;
  }
  if (in->op == RISCV_OP_ADDI || in->op == RISCV_OP_ADDIW ||
      in->op == RISCV_OP_SLLI || in->op == RISCV_OP_ANDI) {
    return rm_small_imm(in->imm, -32, 31) && in->rd == in->rs1 ? 2 : 4;
  }
  if (in->op == RISCV_OP_ADD || in->op == RISCV_OP_SUB ||
      in->op == RISCV_OP_AND || in->op == RISCV_OP_OR ||
      in->op == RISCV_OP_XOR || in->op == RISCV_OP_ADDW ||
      in->op == RISCV_OP_SUBW) {
    return in->rd == in->rs1 ? 2 : 4;
  }
  return 4;
}

int rm_estimated_bytes(const RmFunc *m) {
  int bytes = 0;
  int i;
  if (rm_objective() == RM_OBJECTIVE_SPEED) {
    return m->count;
  }
  for (i = 0; i < m->count; i++) {
    bytes += rm_inst_bytes(m, &m->code[i]);
  }
  return bytes;
}

long rm_trade_cost(int count, int64_t weight) {
  int objective = rm_objective();
  long time;
  long both;
  if (objective != RM_OBJECTIVE_SPEED) {
    return rm_objective_cost(count, weight);
  }
  time = rm_objective_cost(count, weight);
  rm_set_objective(RM_OBJECTIVE_BALANCED);
  both = rm_objective_cost(count, weight);
  rm_set_objective(objective);
  return time + (both - time) / RM_SPEED_SIZE_SHARE;
}

static long rm_plain_trade(const RmFunc *t) {
  int64_t weight;
  rm_profile_pause(1);
  weight = rm_exact_weight(t);
  rm_profile_pause(0);
  return weight < 0 ? -1 : rm_trade_cost(rm_estimated_bytes(t), weight);
}

static void rm_unroll_plain_before(const RmFunc *t, int64_t weight) {
  g_rm_measured_before = -1;
  if (rm_profile_active()) {
    g_rm_measured_before = weight;
    g_rm_plain_before = rm_plain_trade(t);
  }
}

static int rm_unroll_floor(const RmFunc *t, int64_t weight) {
  long plain;
  if (!rm_profile_active() || g_rm_measured_before < 0 ||
      g_rm_plain_before < 0 || weight > g_rm_measured_before) {
    return 0;
  }
  plain = rm_plain_trade(t);
  return plain >= 0 && plain + rm_unroll_margin() < g_rm_plain_before;
}

static int rm_unroll_step(RmFunc *t, int latch, int choice, int room,
                          long *before) {
  RmLoopShape s;
  int64_t weight;
  int factor;
  int removed;
  if (!rm_shape_bounds(t, latch, &s)) {
    return 0;
  }
  removed = rm_merge_steps(t, s.body, s.latch);
  rm_compact(t);
  if (!rm_shape_bounds(t, latch - removed, &s) || !rm_shape_trips(t, &s) ||
      !rm_region_closed(t, &s, choice == RM_UNROLL_COMPLETE)) {
    return 0;
  }
  factor = rm_unroll_factor(t, &s, choice, room);
  weight = factor ? rm_exact_weight(t) : -1;
  if (weight < 0) {
    return 0;
  }
  if (before) {
    *before = rm_trade_cost(rm_estimated_bytes(t), weight);
    rm_unroll_plain_before(t, weight);
  }
  g_rm_ring_mode = choice == RM_UNROLL_RING;
  removed = rm_unroll_one(t, &s, factor);
  g_rm_ring_mode = 0;
  return removed && rm_cleanup(t) &&
         (!rm_fold_low_bits(t) || rm_cleanup(t)) &&
         (rm_pass_skipped("branches") || !rm_convert_branches(t) ||
          rm_cleanup(t));
}

static int rm_enclosing_label(const RmFunc *m, int latch) {
  RmLoopShape s;
  int head;
  int i;
  if (!rm_shape_bounds(m, latch, &s)) {
    return RM_NONE;
  }
  head = s.entry >= 0 ? s.entry : s.body;
  for (i = latch + 1; i < m->count; i++) {
    int at = m->code[i].kind == RM_BRANCH
                 ? rm_find_label(m, i, m->code[i].obj)
                 : -1;
    if (at >= 0 && at < head) {
      return m->code[i].obj;
    }
  }
  return RM_NONE;
}

static int rm_latch_of(const RmFunc *m, int label) {
  int i;
  for (i = m->count - 1; i >= 0; i--) {
    if (m->code[i].kind == RM_BRANCH && m->code[i].obj == label &&
        rm_find_label(m, i, label) >= 0) {
      return i;
    }
  }
  return -1;
}

static int rm_inner_latch(const RmFunc *m, int threshold, const int *failed,
                          int nfailed) {
  int i;
  for (i = 0; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    int k;
    int skip = 0;
    if (in->kind != RM_BRANCH || in->obj < threshold ||
        rm_find_label(m, i, in->obj) < 0) {
      continue;
    }
    for (k = 0; k < nfailed && !skip; k++) {
      skip = failed[k] == in->obj;
    }
    if (!skip) {
      return i;
    }
  }
  return -1;
}

static int rm_unroll_inner(RmFunc *t, int threshold) {
  int failed[RM_COMPLETE_FAILS];
  int nfailed = 0;
  int round;
  for (round = 0; round < RM_COMPLETE_ROUNDS; round++) {
    int latch;
    RmFunc copy;
    if (!rm_pass_skipped("fold") && rm_fold_local_constants(t) == 2 &&
        !rm_cleanup(t)) {
      return 0;
    }
    latch = rm_inner_latch(t, threshold, failed, nfailed);
    if (latch < 0) {
      return 1;
    }
    if (!rm_copy(&copy, t)) {
      return 0;
    }
    if (rm_unroll_step(&copy, latch, RM_UNROLL_COMPLETE, 1, NULL) &&
        !copy.failed) {
      rm_free(t);
      *t = copy;
      continue;
    }
    rm_free(&copy);
    if (nfailed == RM_COMPLETE_FAILS) {
      return 1;
    }
    failed[nfailed++] = t->code[latch].obj;
  }
  return 1;
}

static int rm_has_inner(const RmFunc *m, int latch) {
  RmLoopShape s;
  int i;
  if (!rm_shape_bounds(m, latch, &s)) {
    return 0;
  }
  for (i = s.body + 1; i < latch; i++) {
    const RmInst *in = &m->code[i];
    int at = in->kind == RM_BRANCH ? rm_find_label(m, i, in->obj) : -1;
    if (at > s.body) {
      return 1;
    }
  }
  return 0;
}

static int rm_known_at(const RmFunc *m, int latch) {
  RmLoopShape s;
  return rm_shape_bounds(m, latch, &s) && rm_shape_trips(m, &s);
}

static int rm_known_at_label(const RmFunc *m, int label) {
  int latch = rm_latch_of(m, label);
  return latch < 0 || rm_known_at(m, latch);
}

static int rm_arrival_copy(const RmFunc *t, int phys) {
  int i;
  for (i = 1; phys > 0 && i < t->count; i++) {
    const RmInst *in = &t->code[i];
    if (in->kind == RM_MV && in->rs1 == phys && rm_is_vreg(in->rd) &&
        rm_unique_def(t, in->rd) == i) {
      return i;
    }
    if (rm_is_control(in) || in->kind == RM_LABEL || rm_defines(in, phys)) {
      return -1;
    }
  }
  return -1;
}

static int rm_fix_args(RmFunc *t) {
  int fixed = 0;
  int k;
  for (k = 0; k < RM_ARG_FACTS; k++) {
    int reg = t->args.vreg[k];
    int at;
    if (!((t->args.known >> k) & 1u) || !rm_is_vreg(reg)) {
      continue;
    }
    at = rm_unique_def(t, reg);
    if (at < 0) {
      at = rm_arrival_copy(t, t->args.phys[k]);
      reg = at >= 0 ? t->code[at].rd : reg;
    }
    if (at < 0 || t->code[at].kind != RM_MV || rm_is_vreg(t->code[at].rs1)) {
      continue;
    }
    rm_fill(&t->code[at], RM_LI, RISCV_OP_INVALID, reg, RM_NONE, RM_NONE,
            rm_wrap(t, t->args.fixed[k], 0), RM_NONE);
    fixed = 1;
  }
  return fixed;
}

static int rm_whole_folded(RmFunc *t, int choice) {
  if ((choice != 0 && choice != RM_UNROLL_COMPLETE) || !rm_counts_wanted() ||
      rm_pass_skipped("constants") || !rm_fold_local_constants(t)) {
    return 1;
  }
  return !t->failed && rm_cleanup(t);
}

static int rm_ring_plain(const RmInst *in) {
  int regs[40];
  int n;
  int k;
  if (in->kind == RM_LABEL || rm_is_control(in) || in->kind == RM_TABLE ||
      (in->flags & (RM_F_ASM | RM_F_ASM_BLOCK)) || in->use_mask ||
      in->def_mask) {
    return 0;
  }
  n = rm_defs(in, regs);
  if (n > 1 || (n == 1 && regs[0] != in->rd)) {
    return 0;
  }
  n = rm_uses(in, regs);
  for (k = 0; k < n; k++) {
    if (regs[k] != in->rs1 && regs[k] != in->rs2) {
      return 0;
    }
  }
  return 1;
}

static int rm_ring_name(const int *cur, int nv, int reg) {
  return rm_is_vreg(reg) && reg - RM_VREG0 < nv ? cur[reg - RM_VREG0] : reg;
}

static void rm_ring_step(RmFunc *m, RmInst *in, int *cur, int nv, int keep,
                         RmInst *out, int *n) {
  int fresh = rm_is_vreg(in->rd) && in->rd != keep && in->rd - RM_VREG0 < nv;
  int from = rm_ring_name(cur, nv, in->rs1);
  in->rs1 = from;
  in->rs2 = rm_ring_name(cur, nv, in->rs2);
  if (fresh && in->kind == RM_MV && rm_is_vreg(from)) {
    cur[in->rd - RM_VREG0] = from;
    return;
  }
  if (fresh) {
    int name = rm_vreg(m);
    cur[in->rd - RM_VREG0] = name;
    in->rd = name;
  }
  out[(*n)++] = *in;
}

static int rm_ring_rename(RmFunc *m, int from, int to, int keep) {
  int nv = m->nvreg - RM_VREG0;
  int cap = m->count + 2 * (to - from) + nv + 8;
  int *cur = malloc(((size_t)nv + 1) * sizeof(int));
  RmInst *out = malloc((size_t)cap * sizeof(*out));
  int n = 0;
  int i;
  if (!cur || !out) {
    free(cur);
    free(out);
    return 0;
  }
  for (i = 0; i < nv; i++) {
    cur[i] = RM_VREG0 + i;
  }
  for (i = 0; i < from; i++) {
    out[n++] = m->code[i];
  }
  for (i = from; i < to; i++) {
    RmInst in = m->code[i];
    rm_ring_step(m, &in, cur, nv, keep, out, &n);
  }
  for (i = 0; i < nv; i++) {
    if (cur[i] != RM_VREG0 + i) {
      rm_fill(&out[n++], RM_MV, RISCV_OP_INVALID, RM_VREG0 + i, cur[i],
              RM_NONE, 0, RM_NONE);
    }
  }
  for (i = to; i < m->count; i++) {
    out[n++] = m->code[i];
  }
  free(cur);
  free(m->code);
  m->code = out;
  m->count = n;
  m->cap = cap;
  return !m->failed;
}

static int rm_ring_body(RmFunc *t, int label) {
  int latch = rm_latch_of(t, label);
  RmLoopShape s;
  int i;
  if (latch < 0 || !rm_shape_bounds(t, latch, &s) || !rm_shape_trips(t, &s)) {
    return 1;
  }
  for (i = s.body + 1; i < latch && rm_ring_plain(&t->code[i]); i++) {
    if (t->code[i].kind == RM_MV && t->code[i].rs1 == s.iv) {
      return 0;
    }
  }
  return i - s.body < 3 || rm_ring_rename(t, s.body + 1, i, s.iv);
}

static int rm_ring_settle(RmFunc *t, int label) {
  int round;
  if (!rm_ring_body(t, label) || !rm_cleanup(t)) {
    return 0;
  }
  for (round = 0; round < 2; round++) {
    int changed = 0;
    if (!rm_pass_skipped("copies")) {
      changed |= rm_propagate_copies(t);
      changed |= rm_forward_copies(t);
    }
    if (!rm_pass_skipped("lowbits")) {
      changed |= rm_fold_low_bits(t);
    }
    if (t->failed || !rm_cleanup(t)) {
      return 0;
    }
    if (!changed) {
      break;
    }
  }
  return t->count <= rm_complete_budget();
}

static int rm_unroll_trial(RmFunc *t, int latch, int choice, long *before,
                           long *after) {
  int nest = choice == RM_UNROLL_NEST;
  int outer = nest ? rm_enclosing_label(t, latch) : RM_NONE;
  int label = t->code[latch].obj;
  int whole = rm_share_whole(t, label);
  int threshold = t->nlabel;
  int64_t weight;
  if (nest && outer == RM_NONE) {
    return 0;
  }
  long plain = 0;
  int fixed = 0;
  if ((choice == RM_UNROLL_COMPLETE ||
       (choice == 0 && !rm_known_at(t, latch))) &&
      t->args.known && !rm_pass_skipped("constants")) {
    int label = t->code[latch].obj;
    plain = rm_trade_cost(rm_estimated_bytes(t), rm_exact_weight(t));
    fixed = rm_fix_args(t);
    if (fixed && rm_fold_local_constants(t) && !rm_cleanup(t)) {
      return 0;
    }
    latch = fixed ? rm_latch_of(t, label) : latch;
    if (latch < 0) {
      return 0;
    }
  }
  if (!rm_unroll_step(t, latch, nest ? 0 : choice, 1, before) ||
      (choice == RM_UNROLL_RING && !rm_ring_settle(t, label))) {
    return 0;
  }
  if (fixed && plain < *before) {
    *before = plain;
  }
  t->args.used |= (unsigned char)fixed;
  if (whole > 0 && !rm_known_at_label(t, label)) {
    return 0;
  }
  if (choice == RM_UNROLL_COMPLETE && !rm_unroll_inner(t, threshold)) {
    return 0;
  }
  if (nest) {
    int at = rm_latch_of(t, outer);
    if (at < 0 || !rm_unroll_step(t, at, 0, RM_UNROLL_NEST_ROOM, NULL)) {
      return 0;
    }
  }
  if (!rm_whole_folded(t, choice)) {
    return 0;
  }
  if (!rm_pass_skipped("loads") && rm_hoist_reads(t) &&
      (t->failed || !rm_cleanup(t))) {
    return 0;
  }
  weight = rm_exact_weight(t);
  *after = rm_trade_cost(rm_estimated_bytes(t), weight);
  return weight >= 0 && !t->failed &&
         (*after + rm_unroll_margin() < *before ||
          rm_trial_forced(nest ? "nests"
                          : choice == RM_UNROLL_COMPLETE ? "complete"
                          : choice == RM_UNROLL_RING     ? "ring"
                                                         : "unroll") ||
          (!fixed && rm_unroll_floor(t, weight)));
}

void rm_loop_census(const RmFunc *m, int *known, int *unknown) {
  int i;
  *known = 0;
  *unknown = 0;
  for (i = 0; i < m->count; i++) {
    if (m->code[i].kind != RM_BRANCH ||
        rm_find_label(m, i, m->code[i].obj) < 0) {
      continue;
    }
    if (rm_known_at(m, i)) {
      (*known)++;
    } else {
      (*unknown)++;
    }
  }
}

static int rm_long_loop(const RmFunc *m, int latch) {
  RmLoopShape s;
  return rm_shape_bounds(m, latch, &s) && rm_shape_trips(m, &s) &&
         (s.trips > RM_UNROLL_TRIPS ||
          rm_share_whole(m, m->code[latch].obj) > RM_UNROLL_TRIPS);
}

typedef struct {
  int at;
  int after;
  int64_t bound;
} RmSplitTest;

typedef struct {
  RmLoopShape s;
  RmSplitTest test[RM_SPLIT_TESTS];
  int ntest;
  int cut[RM_SPLIT_RANGES + 1];
  int64_t value[RM_SPLIT_RANGES + 1];
  int label[RM_SPLIT_RANGES];
  int nrange;
} RmSplit;

static int rm_split_backward(const RmFunc *m, const RmLoopShape *s, int i) {
  const RmInst *in = &m->code[i];
  int at;
  if (in->kind != RM_JUMP && in->kind != RM_BRANCH) {
    return 0;
  }
  at = rm_find_label(m, i, in->obj);
  return at > s->body && at <= s->step_at && i > s->step_at;
}

static int rm_split_closed(const RmFunc *m, const RmLoopShape *s) {
  int i;
  if (rm_label_refs(m, m->code[s->body].obj, 0, m->count - 1) != 1) {
    return 0;
  }
  for (i = s->body + 1; i < s->latch; i++) {
    const RmInst *in = &m->code[i];
    if (in->kind == RM_ENTRY || in->kind == RM_TABLE ||
        (in->flags & (RM_F_TABLE | RM_F_ASM | RM_F_ASM_BLOCK)) ||
        rm_split_backward(m, s, i)) {
      return 0;
    }
    if (in->kind == RM_LABEL &&
        rm_label_refs(m, in->obj, 0, m->count - 1) !=
            rm_label_refs(m, in->obj, s->body, s->latch) +
                (i == s->test && s->entry >= 0 ? 1 : 0)) {
      return 0;
    }
  }
  return 1;
}

static int rm_split_bound(const RmFunc *m, int at, int reg, int64_t *bound) {
  RmForm f;
  if (reg != RISCV_ZERO && !rm_is_vreg(reg)) {
    return 0;
  }
  rm_entry_form(m, at - 1, reg, &f);
  *bound = rm_wrap(m, f.offset, 0);
  return f.kind == RM_FORM_CONST;
}

static int rm_split_tests(const RmFunc *m, RmSplit *p) {
  const RmLoopShape *s = &p->s;
  int i;
  p->ntest = 0;
  for (i = s->body + 1; i < s->latch; i++) {
    const RmInst *in = &m->code[i];
    RmSplitTest *t = &p->test[p->ntest];
    if (in->kind != RM_BRANCH || (in->rs1 == s->iv) == (in->rs2 == s->iv) ||
        !rm_split_bound(m, i, in->rs1 == s->iv ? in->rs2 : in->rs1,
                        &t->bound)) {
      continue;
    }
    if (p->ntest == RM_SPLIT_TESTS) {
      return 0;
    }
    t->at = i;
    t->after = i > s->step_at;
    p->ntest++;
  }
  return p->ntest > 0;
}

static int rm_split_taken(const RmFunc *m, const RmSplit *p, int k,
                          int64_t now, int64_t next) {
  const RmInst *in = &m->code[p->test[k].at];
  int64_t v = p->test[k].after ? next : now;
  return in->rs1 == p->s.iv ? rm_compare_holds(in->op, v, p->test[k].bound)
                            : rm_compare_holds(in->op, p->test[k].bound, v);
}

static uint32_t rm_split_key(const RmFunc *m, const RmSplit *p, int64_t now,
                             int64_t next) {
  uint32_t key = 0;
  int k;
  for (k = 0; k < p->ntest; k++) {
    key |= (uint32_t)rm_split_taken(m, p, k, now, next) << k;
  }
  return key;
}

static int rm_split_ranges(const RmFunc *m, RmSplit *p) {
  const RmLoopShape *s = &p->s;
  int64_t v = rm_wrap(m, s->start, 0);
  uint32_t last = 0;
  int k;
  p->nrange = 0;
  for (k = 0; k < s->trips; k++) {
    int64_t next = rm_wrap(m, v + s->step, s->word_step);
    uint32_t key = rm_split_key(m, p, v, next);
    if (k == 0 || key != last) {
      if (p->nrange == RM_SPLIT_RANGES) {
        return 0;
      }
      p->value[p->nrange] = v;
      p->cut[p->nrange++] = k;
      last = key;
    }
    v = next;
  }
  p->cut[p->nrange] = s->trips;
  p->value[p->nrange] = v;
  return p->nrange > 1;
}

static int rm_split_fate(const RmFunc *m, const RmSplit *p, int r, int i) {
  int k;
  for (k = 0; k < p->ntest; k++) {
    if (p->test[k].at == i) {
      int64_t now = p->value[r];
      int64_t next = rm_wrap(m, now + p->s.step, p->s.word_step);
      return rm_split_taken(m, p, k, now, next) ? 1 : 0;
    }
  }
  return -1;
}

static int rm_split_next(const RmFunc *m, const RmSplit *p, int r, int i,
                         int *other) {
  const RmInst *in = &m->code[i];
  int fate = rm_split_fate(m, p, r, i);
  int at = in->kind == RM_JUMP || in->kind == RM_BRANCH
               ? rm_find_label(m, i, in->obj)
               : -1;
  int target = -1;
  int k;
  for (k = p->s.body + 1; k < p->s.latch && at < 0 &&
                          (in->kind == RM_JUMP || in->kind == RM_BRANCH);
       k++) {
    if (m->code[k].kind == RM_LABEL && m->code[k].obj == in->obj) {
      target = k;
    }
  }
  target = at > p->s.body ? at : target;
  *other = -1;
  if (in->kind == RM_RET || in->kind == RM_JUMP || fate == 1) {
    return in->kind == RM_RET ? -1 : target;
  }
  if (in->kind == RM_BRANCH && fate < 0) {
    *other = target;
  }
  return i + 1;
}

static void rm_split_reach(const RmFunc *m, const RmSplit *p, int r,
                           unsigned char *seen, int *stack) {
  int depth = 0;
  int base = p->s.body;
  int k;
  memset(seen, 0, (size_t)(p->s.latch - base));
  stack[depth++] = base + 1;
  seen[1] = 1;
  while (depth > 0) {
    int i = stack[--depth];
    int next[2];
    next[0] = rm_split_next(m, p, r, i, &next[1]);
    for (k = 0; k < 2; k++) {
      if (next[k] > base && next[k] < p->s.latch && !seen[next[k] - base]) {
        seen[next[k] - base] = 1;
        stack[depth++] = next[k];
      }
    }
  }
}

static int rm_split_hints(const RmFunc *m, const RmSplit *p) {
  int span = p->s.latch - p->s.body;
  unsigned char *seen = malloc((size_t)span);
  int *stack = malloc((size_t)span * 2 * sizeof(int));
  int r;
  int k;
  if (!seen || !stack) {
    free(seen);
    free(stack);
    return 0;
  }
  for (k = 0; k < p->ntest; k++) {
    g_rm_hint_at[k] = p->test[k].at;
    g_rm_hint_taken[k] = 0;
    g_rm_hint_reached[k] = 0;
  }
  for (r = 0; r < p->nrange; r++) {
    int64_t trips = p->cut[r + 1] - p->cut[r];
    rm_split_reach(m, p, r, seen, stack);
    for (k = 0; k < p->ntest; k++) {
      if (seen[p->test[k].at - p->s.body]) {
        g_rm_hint_reached[k] += trips;
        g_rm_hint_taken[k] += rm_split_fate(m, p, r, p->test[k].at) * trips;
      }
    }
  }
  free(seen);
  free(stack);
  g_rm_nhint = p->ntest;
  g_rm_hint_func = m;
  return 1;
}

static void rm_split_rename(RmInst *in, int from, int to) {
  in->rd = in->rd == from ? to : in->rd;
  in->rs1 = in->rs1 == from ? to : in->rs1;
  in->rs2 = in->rs2 == from ? to : in->rs2;
}

static int rm_split_exits(const RmFunc *m, const RmLoopShape *s) {
  int i;
  for (i = s->body + 1; i < s->latch; i++) {
    const RmInst *in = &m->code[i];
    int at = in->kind == RM_JUMP || in->kind == RM_BRANCH
                 ? rm_find_label(m, i, in->obj)
                 : -1;
    int k;
    for (k = i + 1; k < s->latch && at < 0 &&
                    (in->kind == RM_JUMP || in->kind == RM_BRANCH);
         k++) {
      at = m->code[k].kind == RM_LABEL && m->code[k].obj == in->obj ? k : -1;
    }
    if (in->kind == RM_RET ||
        ((in->kind == RM_JUMP || in->kind == RM_BRANCH) && at <= s->body)) {
      return 1;
    }
  }
  return 0;
}

static void rm_split_body(RmFunc *m, const RmSplit *p, int r, RmCopies *c,
                          int iv) {
  const RmLoopShape *s = &p->s;
  int i;
  for (i = s->body + 1; i < s->latch; i++) {
    RmInst in = m->code[i];
    int fate = rm_split_fate(m, p, r, i);
    if (fate == 0) {
      continue;
    }
    if (fate == 1) {
      rm_fill(&in, RM_JUMP, RISCV_OP_INVALID, RM_NONE, RM_NONE, RM_NONE, 0,
              in.obj);
    }
    if ((in.kind == RM_LABEL || in.kind == RM_JUMP || in.kind == RM_BRANCH) &&
        c->fresh[in.obj] != RM_NONE) {
      in.obj = c->fresh[in.obj];
    }
    if (in.kind != RM_LABEL && in.kind != RM_JUMP) {
      rm_split_rename(&in, s->iv, iv);
    }
    c->out[c->n++] = in;
  }
}

static void rm_split_copy(RmFunc *m, RmSplit *p, int r, RmCopies *c,
                          int labels, int own) {
  const RmLoopShape *s = &p->s;
  int last = r == p->nrange - 1;
  int end = rm_vreg(m);
  int iv = own && !last ? rm_vreg(m) : s->iv;
  RmInst latch = m->code[s->latch];
  int i;
  for (i = 0; i <= labels; i++) {
    c->fresh[i] = RM_NONE;
  }
  for (i = s->body + 1; i < s->latch; i++) {
    if (m->code[i].kind == RM_LABEL) {
      c->fresh[m->code[i].obj] = rm_label(m);
    }
  }
  p->label[r] = rm_label(m);
  if (r > 0 || iv != s->iv) {
    rm_fill(&c->out[c->n++], RM_LI, RISCV_OP_INVALID, iv, RM_NONE, RM_NONE,
            p->value[r], RM_NONE);
    c->out[c->n - 1].flags = RM_F_SPLIT_MARK;
  }
  rm_fill(&c->out[c->n++], RM_LI, RISCV_OP_INVALID, end, RM_NONE, RM_NONE,
          p->value[r + 1], RM_NONE);
  c->out[c->n - 1].flags = RM_F_SPLIT_MARK;
  latch.op = RISCV_OP_BNE;
  latch.rs1 = s->iv;
  latch.rs2 = end;
  rm_split_rename(&latch, s->iv, iv);
  rm_fill(&c->out[c->n++], RM_LABEL, RISCV_OP_INVALID, RM_NONE, RM_NONE,
          RM_NONE, 0, p->label[r]);
  rm_split_body(m, p, r, c, iv);
  latch.obj = p->label[r];
  latch.key = 0;
  c->out[c->n++] = latch;
}

static int rm_split_emit(RmFunc *m, RmSplit *p) {
  const RmLoopShape *s = &p->s;
  RmCopies c;
  int head = s->entry >= 0 ? s->entry : s->body;
  int labels = m->nlabel;
  int whole = rm_share_whole(m, m->code[s->latch].obj);
  int own = !rm_split_exits(m, s);
  int cap = m->count + (s->latch - s->body + 4) * p->nrange + 8;
  int r;
  int i;
  c.m = m;
  c.s = s;
  c.n = 0;
  c.out = malloc((size_t)cap * sizeof(*c.out));
  c.fresh = malloc(((size_t)labels + 1) * sizeof(int));
  if (!c.out || !c.fresh) {
    free(c.out);
    free(c.fresh);
    return 0;
  }
  for (i = 0; i < head; i++) {
    c.out[c.n++] = m->code[i];
  }
  for (i = s->entry >= 0 ? s->test + 1 : s->latch; i < s->latch; i++) {
    c.out[c.n++] = m->code[i];
  }
  for (r = 0; r < p->nrange; r++) {
    rm_split_copy(m, p, r, &c, labels, own);
  }
  for (i = s->latch + 1; i < m->count; i++) {
    c.out[c.n++] = m->code[i];
  }
  free(c.fresh);
  free(m->code);
  m->code = c.out;
  m->cap = cap;
  m->count = c.n;
  for (r = 0; r < p->nrange && m->nshare < RM_SHARES; r++) {
    m->share_label[m->nshare] = p->label[r];
    m->share_whole[m->nshare++] = whole > 0 ? whole : s->trips;
  }
  return !m->failed;
}

static void rm_split_labels(RmFunc *m, int first) {
  int i;
  for (i = 0; i < m->count; i++) {
    RmInst *in = &m->code[i];
    if (in->kind == RM_LABEL && in->obj >= first &&
        rm_label_refs(m, in->obj, 0, m->count - 1) == 0) {
      in->flags |= RM_F_DEAD;
    }
  }
  rm_compact(m);
}

static int rm_split_prepare(RmFunc *t, int latch, RmSplit *p) {
  int removed;
  if (!rm_shape_bounds(t, latch, &p->s)) {
    return 0;
  }
  removed = rm_merge_steps(t, p->s.body, p->s.latch);
  rm_compact(t);
  return rm_shape_bounds(t, latch - removed, &p->s) &&
         rm_shape_trips(t, &p->s) && p->s.known && p->s.plain &&
         p->s.trips >= 2 && rm_split_closed(t, &p->s) &&
         rm_split_tests(t, p) && rm_split_ranges(t, p);
}

static int rm_split_rule(int64_t gain, long before, long after) {
  if (gain <= 0) {
    return 0;
  }
  return rm_objective() == RM_OBJECTIVE_SPEED ||
         after + rm_unroll_margin() < before;
}

static int64_t rm_split_marked(RmFunc *t, int clear) {
  int before = g_rm_exact_trips;
  int64_t weight;
  int i;
  g_rm_exact_trips = 1;
  weight = rm_flagged_weight(t, RM_F_SPLIT_MARK);
  g_rm_exact_trips = before;
  for (i = 0; clear && i < t->count; i++) {
    t->code[i].flags &= ~RM_F_SPLIT_MARK;
  }
  return weight;
}

static int64_t rm_split_removed(RmFunc *t, const RmSplit *p) {
  int k;
  for (k = 0; k < p->ntest; k++) {
    t->code[p->test[k].at].flags |= RM_F_SPLIT_MARK;
  }
  return rm_split_marked(t, 1);
}

static int64_t rm_split_gain(int64_t wb, int64_t wa, int64_t removed,
                             int64_t extra) {
  int64_t cap = removed - extra;
  int64_t drop = wb - wa;
  return drop < cap ? drop : cap;
}

static void rm_split_price(RmFunc *t, int plain, const RmSplit *p,
                           int64_t *w, long *cost, int64_t *part) {
  if (plain) {
    rm_profile_pause(1);
  }
  *w = rm_exact_weight(t);
  *cost = rm_trade_cost(rm_estimated_bytes(t), *w);
  *part = p ? rm_split_removed(t, p) : rm_split_marked(t, 0);
  if (plain) {
    rm_profile_pause(0);
  }
}

static void rm_split_unmark(RmFunc *t) {
  int i;
  for (i = 0; i < t->count; i++) {
    t->code[i].flags &= ~RM_F_SPLIT_MARK;
  }
}

static int rm_split_trial(RmFunc *t, int latch) {
  RmSplit p;
  int64_t wb[2] = {0, 0};
  int64_t wa[2] = {0, 0};
  int64_t removed[2] = {0, 0};
  int64_t extra[2] = {0, 0};
  long before[2] = {0, 0};
  long after[2] = {0, 0};
  int measured = rm_profile_active();
  int first;
  int k;
  int ok;
  g_rm_split_scope = 1;
  ok = rm_split_prepare(t, latch, &p);
  if (!ok) {
    g_rm_split_scope = 0;
    return 0;
  }
  rm_split_own_set(1, &t->code[p.s.latch].obj);
  if (!rm_split_hints(t, &p)) {
    rm_split_own_set(0, NULL);
    g_rm_split_scope = 0;
    return 0;
  }
  for (k = 0; k <= measured; k++) {
    rm_split_price(t, k, &p, &wb[k], &before[k], &removed[k]);
  }
  g_rm_hint_func = NULL;
  g_rm_split_scope = 0;
  first = t->nlabel;
  ok = rm_split_emit(t, &p);
  if (ok) {
    rm_drop_unreachable(t);
    rm_simplify_jumps(t);
    rm_split_labels(t, first);
    ok = rm_cleanup(t) && !t->failed;
  }
  rm_split_own_set(p.nrange, p.label);
  for (k = 0; ok && k <= measured; k++) {
    rm_split_price(t, k, NULL, &wa[k], &after[k], &extra[k]);
  }
  rm_split_unmark(t);
  rm_split_own_set(0, NULL);
  if (!ok || wb[0] < 0 || wa[0] < 0 || wb[measured] < 0 || wa[measured] < 0 ||
      removed[measured] < 0 || extra[measured] < 0) {
    return 0;
  }
  return rm_split_rule(rm_split_gain(wb[0], wa[0], removed[0], extra[0]),
                       before[0], after[0]) ||
         rm_trial_forced("split") ||
         (measured && wa[0] <= wb[0] &&
          rm_split_rule(rm_split_gain(wb[1], wa[1], removed[1], extra[1]),
                        before[1], after[1]));
}

static int rm_short_outer(const RmFunc *m, int latch) {
  int outer = rm_enclosing_label(m, latch);
  int at = outer == RM_NONE ? -1 : rm_latch_of(m, outer);
  RmLoopShape s;
  return at >= 0 && rm_shape_bounds(m, at, &s) && rm_shape_trips(m, &s) &&
         s.trips <= RM_FULL_TRIPS;
}

static int rm_split_at(RmFunc *m, int latch) {
  RmFunc trial;
  if (rm_pass_skipped("split") || rm_short_outer(m, latch) ||
      !rm_copy(&trial, m)) {
    return 0;
  }
  if (!rm_split_trial(&trial, latch)) {
    if (!trial.failed) {
      rm_why_trade("split", rm_why_line(m, latch), m, &trial, 0, -1);
    }
    rm_free(&trial);
    return 0;
  }
  rm_why_trade("split", rm_why_line(m, latch), m, &trial, 1, -1);
  rm_free(m);
  *m = trial;
  return 1;
}

static int rm_unroll_skip(const RmFunc *m, int latch, int choice) {
  if (m->thrifty && ((choice != 0 && choice != RM_UNROLL_RING) ||
                     !rm_long_loop(m, latch))) {
    return 1;
  }
  if (choice == RM_UNROLL_NEST &&
      (rm_pass_skipped("nests") || rm_enclosing_label(m, latch) == RM_NONE)) {
    return 1;
  }
  return (choice == RM_UNROLL_COMPLETE &&
          (rm_pass_skipped("complete") || !rm_has_inner(m, latch))) ||
         (choice == RM_UNROLL_RING && rm_pass_skipped("ring"));
}

static int rm_graph_settles(const RmFunc *m, RmFunc *whole) {
  RmFunc plain;
  long before;
  long after;
  if (!rm_counts_wanted() || !rm_graph_form() ||
      rm_objective() != RM_OBJECTIVE_SPEED ||
      rm_profile_active() || !rm_copy(&plain, m)) {
    return 0;
  }
  rm_graph_late(&plain);
  rm_graph_late(whole);
  before = rm_trade_cost(rm_estimated_bytes(&plain), rm_exact_weight(&plain));
  after = rm_trade_cost(rm_estimated_bytes(whole), rm_exact_weight(whole));
  if (plain.failed || whole->failed) {
    before = 0;
  }
  rm_free(&plain);
  return after + rm_unroll_margin() < before;
}

static int rm_unroll_note(const RmFunc *m, int latch, int choice,
                          const RmFunc *trial, long after, int taken) {
  static const char *const names[RM_UNROLL_CHOICES] = {
      "unroll fully",
      "unroll by 4",
      "unroll by 2",
      "unroll with its outer loop",
      "unroll by 8",
      "unroll by 16",
      "unroll with its inner loops",
      "unroll as a ring"};
  if (rm_why_on() && !trial->failed && after > 0 && choice >= 0 &&
      choice < RM_UNROLL_CHOICES) {
    rm_why_trade(names[choice], rm_why_line(m, latch), m, trial, taken,
                 RM_UNROLL_MARGIN / 4);
  }
  return taken;
}

static int rm_unroll_at(RmFunc *m, int latch) {
  RmFunc best;
  RmFunc whole;
  long best_cost = 0;
  int kept = 0;
  int whole_kept = 0;
  int full = 0;
  int choice;
  g_rm_trial_label = m->code[latch].obj;
  for (choice = 0; choice < RM_UNROLL_CHOICES; choice++) {
    RmFunc trial;
    long before = 0;
    long after = 0;
    if (rm_unroll_skip(m, latch, choice)) {
      continue;
    }
    if (!rm_copy(&trial, m)) {
      break;
    }
    int priced = rm_unroll_trial(&trial, latch, choice, &before, &after);
    if (rm_unroll_note(m, latch, choice, &trial, after, priced) &&
        (!kept || after < best_cost)) {
      if (kept) {
        rm_free(&best);
      }
      best = trial;
      best_cost = after;
      kept = 1;
      full = choice == 0 || choice == RM_UNROLL_COMPLETE;
    } else if (choice == 0 && after > 0 && !trial.failed && !whole_kept &&
               rm_counts_wanted()) {
      whole = trial;
      whole_kept = 1;
    } else {
      rm_free(&trial);
    }
  }
  g_rm_trial_label = -1;
  if (!kept && whole_kept && rm_graph_settles(m, &whole)) {
    best = whole;
    kept = 1;
    full = 1;
  } else if (whole_kept) {
    rm_free(&whole);
  }
  g_rm_trial_label = m->code[latch].obj;
  if (!full && rm_split_at(m, latch)) {
    if (kept) {
      rm_free(&best);
    }
    g_rm_trial_label = -1;
    return 2;
  }
  g_rm_trial_label = -1;
  if (kept) {
    rm_free(m);
    *m = best;
  }
  return kept;
}

static int rm_nth_latch(const RmFunc *m, int ordinal) {
  int i;
  for (i = 0; i < m->count; i++) {
    if (m->code[i].kind == RM_BRANCH &&
        rm_find_label(m, i, m->code[i].obj) >= 0 && ordinal-- == 0) {
      return i;
    }
  }
  return -1;
}

static int rm_latch_count(const RmFunc *m) {
  int count = 0;
  int i;
  for (i = 0; i < m->count; i++) {
    count += m->code[i].kind == RM_BRANCH &&
             rm_find_label(m, i, m->code[i].obj) >= 0;
  }
  return count;
}

int rm_unroll_loops(RmFunc *m) {
  int changed = 0;
  int ordinal = 0;
  int tries = 0;
  int before;
  int kept;
  if (rm_objective() == RM_OBJECTIVE_SIZE) {
    return 0;
  }
  while (tries++ < 64) {
    int latch = rm_nth_latch(m, ordinal);
    if (latch < 0) {
      break;
    }
    before = rm_latch_count(m);
    kept = (m->code[latch].flags & RM_F_FILL) ? 0 : rm_unroll_at(m, latch);
    changed |= kept != 0;
    ordinal += kept != 2 && rm_latch_count(m) >= before;
  }
  return changed;
}
