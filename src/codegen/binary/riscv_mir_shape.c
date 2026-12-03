#include "codegen/binary/riscv_core.h"
#include "codegen/binary/riscv_mir_objective.h"
#include "codegen/binary/riscv_mir_opt.h"

#include <stdlib.h>
#include <string.h>

int rm_label_after(const RmFunc *m, int i, int label) {
  int j;
  for (j = i + 1; j < m->count && m->code[j].kind == RM_LABEL; j++) {
    if (m->code[j].obj == label) {
      return 1;
    }
  }
  return 0;
}

RiscvOp rm_invert(RiscvOp op) {
  switch (op) {
  case RISCV_OP_BEQ:
    return RISCV_OP_BNE;
  case RISCV_OP_BNE:
    return RISCV_OP_BEQ;
  case RISCV_OP_BLT:
    return RISCV_OP_BGE;
  case RISCV_OP_BGE:
    return RISCV_OP_BLT;
  case RISCV_OP_BLTU:
    return RISCV_OP_BGEU;
  default:
    return RISCV_OP_BLTU;
  }
}

int rm_simplify_jumps(RmFunc *m) {
  int i;
  int changed = 0;
  for (i = 0; i < m->count; i++) {
    RmInst *in = &m->code[i];
    if ((in->kind == RM_JUMP || in->kind == RM_BRANCH) &&
        rm_label_after(m, i, in->obj)) {
      in->flags |= RM_F_DEAD;
      changed = 1;
      continue;
    }
    if (in->kind == RM_BRANCH && i + 1 < m->count &&
        m->code[i + 1].kind == RM_JUMP && rm_label_after(m, i + 1, in->obj)) {
      in->op = (unsigned char)rm_invert((RiscvOp)in->op);
      in->obj = m->code[i + 1].obj;
      m->code[i + 1].flags |= RM_F_DEAD;
      changed = 1;
    }
  }
  rm_compact(m);
  return changed;
}

typedef struct {
  int head;
  int branch;
  int jump;
} RmLoop;

static int rm_find_branch(const RmFunc *m, int head) {
  int i;
  for (i = head + 1; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    if (in->kind == RM_BRANCH) {
      return i;
    }
    if (in->kind == RM_LABEL || in->kind == RM_JUMP || in->kind == RM_RET ||
        in->kind == RM_ENTRY) {
      return -1;
    }
  }
  return -1;
}

static int rm_find_back_jump(const RmFunc *m, int from, int head_label,
                             int exit_label) {
  int i;
  for (i = from + 1; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    if (in->kind == RM_JUMP && in->obj == head_label &&
        rm_label_after(m, i, exit_label)) {
      return i;
    }
  }
  return -1;
}

static int rm_find_loop(const RmFunc *m, int start, RmLoop *loop) {
  int h;
  for (h = start; h < m->count; h++) {
    if (m->code[h].kind != RM_LABEL) {
      continue;
    }
    loop->head = h;
    loop->branch = rm_find_branch(m, h);
    if (loop->branch < 0) {
      continue;
    }
    loop->jump = rm_find_back_jump(m, loop->branch, m->code[h].obj,
                                   m->code[loop->branch].obj);
    if (loop->jump >= 0) {
      return 1;
    }
  }
  return 0;
}

static int rm_falls_into(const RmFunc *m, int at) {
  const RmInst *prev;
  if (at == 0) {
    return 1;
  }
  prev = &m->code[at - 1];
  return prev->kind != RM_JUMP && prev->kind != RM_RET;
}

static void rm_put_inst(RmInst *out, int *n, const RmInst *in) {
  out[(*n)++] = *in;
}

static int rm_rotate(RmFunc *m, const RmLoop *lp) {
  RmInst *out = malloc((size_t)(m->cap + 2) * sizeof(*out));
  RmInst glue = m->code[lp->head];
  RmInst cond = m->code[lp->branch];
  int body = rm_label(m);
  int n = 0;
  int i;
  if (!out) {
    return 0;
  }
  for (i = 0; i < lp->head; i++) {
    rm_put_inst(out, &n, &m->code[i]);
  }
  if (rm_falls_into(m, lp->head)) {
    glue.kind = RM_JUMP;
    rm_put_inst(out, &n, &glue);
  }
  glue.kind = RM_LABEL;
  glue.obj = body;
  rm_put_inst(out, &n, &glue);
  for (i = lp->branch + 1; i < lp->jump; i++) {
    rm_put_inst(out, &n, &m->code[i]);
  }
  for (i = lp->head; i < lp->branch; i++) {
    rm_put_inst(out, &n, &m->code[i]);
  }
  cond.op = (unsigned char)rm_invert((RiscvOp)cond.op);
  cond.obj = body;
  rm_put_inst(out, &n, &cond);
  for (i = lp->jump + 1; i < m->count; i++) {
    rm_put_inst(out, &n, &m->code[i]);
  }
  free(m->code);
  m->code = out;
  m->cap += 2;
  m->count = n;
  return 1;
}

int rm_rotate_loops(RmFunc *m) {
  RmLoop lp;
  int start = 0;
  int rounds = 0;
  while (rounds++ < 4096 && rm_find_loop(m, start, &lp)) {
    if (!rm_rotate(m, &lp)) {
      return 0;
    }
    start = lp.head + 1;
  }
  return 1;
}

#define RM_ZERO_INLINE 16
#define RM_ZERO_REFERENCE 64
#define RM_ZERO_SITES 64
#define RM_ZERO_FORMS 4
#define RM_ZERO_ONCE 1024

static int rm_zero_step(const RmInst *in) {
  return in->op == RISCV_OP_SD ? 8 : 4;
}

static int rm_zero_store(const RmInst *in, int obj, int64_t offset) {
  return in->kind == RM_OP &&
         (in->op == RISCV_OP_SD || in->op == RISCV_OP_SW) && in->obj >= 0 &&
         in->rs2 == RISCV_ZERO && !(in->flags & RM_F_VOLATILE) &&
         (obj < 0 || (in->obj == obj && in->imm == offset));
}

static int rm_zero_run(const RmFunc *m, int at) {
  int n = 1;
  const RmInst *first = &m->code[at];
  while (at + n < m->count &&
         m->code[at + n].op == first->op &&
         rm_zero_store(&m->code[at + n], first->obj,
                       first->imm + (int64_t)rm_zero_step(first) * n)) {
    n++;
  }
  return n;
}

void rm_fill(RmInst *in, RmKind kind, RiscvOp op, int rd, int rs1,
                    int rs2, int64_t imm, int obj) {
  memset(in, 0, sizeof(*in));
  in->kind = (unsigned char)kind;
  in->op = (unsigned char)op;
  in->rd = rd;
  in->rs1 = rs1;
  in->rs2 = rs2;
  in->imm = imm;
  in->obj = obj;
}

typedef struct {
  int count;
  int64_t weight;
  int64_t freq;
} RmZeroTrade;

static int rm_form_count(int body, int words) {
  return body == 0 || words < body ? words : 4 + body + words % body;
}

static int64_t rm_form_cycles(int body, int words) {
  int64_t base = rm_core_cost(RISCV_COST_BASE);
  int64_t taken = rm_core_cost(RISCV_COST_BRANCH_TAKEN);
  int64_t trips;
  if (body == 0 || words < body) {
    return words * base;
  }
  trips = words / body;
  return (2 + trips * (body + 2) + words % body) * base + (trips - 1) * taken;
}

static long rm_form_cost(const RmZeroTrade *t, int body, int words) {
  return rm_trade_cost(t->count + rm_form_count(body, words),
                       t->weight + rm_form_cycles(body, words) * t->freq);
}

static int rm_form_pick(const RmZeroTrade *t, int words);

static int rm_form_body(const RmZeroTrade *t, int words) {
  int objective = rm_objective();
  int body;
  if (objective != RM_OBJECTIVE_BALANCED || t->freq > RM_ZERO_ONCE) {
    return rm_form_pick(t, words);
  }
  rm_set_objective(RM_OBJECTIVE_SIZE);
  body = rm_form_pick(t, words);
  rm_set_objective(objective);
  return body;
}

static int rm_form_pick(const RmZeroTrade *t, int words) {
  static const int bodies[RM_ZERO_FORMS] = {1, 2, 4, 8};
  int best = 1;
  int limit = 0;
  int n;
  int k;
  for (k = 1; k < RM_ZERO_FORMS; k++) {
    if (rm_form_cost(t, bodies[k], RM_ZERO_REFERENCE) <
        rm_form_cost(t, best, RM_ZERO_REFERENCE)) {
      best = bodies[k];
    }
  }
  for (n = 1; n <= RM_ZERO_INLINE; n++) {
    if (rm_form_cost(t, 0, n) > rm_form_cost(t, best, n)) {
      break;
    }
    limit = n;
  }
  return words <= limit || words < best ? 0 : best;
}

static int rm_zero_form(RmFunc *m, RmInst *out, int op, int obj,
                        int64_t offset, int words, int body) {
  int step = op == RISCV_OP_SD ? 8 : 4;
  int trips = body ? words / body : 0;
  int p = body ? rm_vreg(m) : RM_NONE;
  int end = body ? rm_vreg(m) : RM_NONE;
  int loop = body ? rm_label(m) : RM_NONE;
  int k = 0;
  int j;
  if (body == 0) {
    for (j = 0; j < words; j++) {
      rm_fill(&out[k++], RM_OP, (RiscvOp)op, RM_NONE, RM_NONE, RISCV_ZERO,
              offset + (int64_t)step * j, obj);
    }
    return k;
  }
  if (p == RM_NONE || end == RM_NONE) {
    return 0;
  }
  rm_fill(&out[k++], RM_FRAME, RISCV_OP_INVALID, p, RM_NONE, RM_NONE, offset,
          obj);
  rm_fill(&out[k++], RM_FRAME, RISCV_OP_INVALID, end, RM_NONE, RM_NONE,
          offset + (int64_t)step * trips * body, obj);
  rm_fill(&out[k++], RM_LABEL, RISCV_OP_INVALID, RM_NONE, RM_NONE, RM_NONE,
          0, loop);
  for (j = 0; j < body; j++) {
    rm_fill(&out[k++], RM_OP, (RiscvOp)op, RM_NONE, p, RISCV_ZERO,
            (int64_t)step * j, RM_NONE);
  }
  rm_fill(&out[k++], RM_OP, RISCV_OP_ADDI, p, p, RM_NONE,
          (int64_t)step * body, RM_NONE);
  rm_fill(&out[k++], RM_BRANCH, RISCV_OP_BNE, RM_NONE, p, end, 0, loop);
  out[k - 1].flags |= RM_F_FILL;
  for (j = 0; j < words - trips * body; j++) {
    rm_fill(&out[k++], RM_OP, (RiscvOp)op, RM_NONE, p, RISCV_ZERO,
            (int64_t)step * j, RM_NONE);
  }
  return k;
}

typedef struct {
  RmFillSite sites[RM_ZERO_SITES];
  int nsites;
  int64_t *freq;
  RmCfg g;
  RmZeroTrade t;
} RmZeroPlan;

static int rm_zero_plan(RmFunc *m, RmZeroPlan *z) {
  memset(z, 0, sizeof(*z));
  z->nsites = rm_fill_sites(m, z->sites, RM_ZERO_SITES);
  z->t.count = m->count;
  z->t.weight = rm_dynamic_weight(m);
  if (z->t.weight < 0 || !rm_cfg_build(m, &z->g)) {
    return 0;
  }
  z->freq = malloc(((size_t)z->g.b.count + 1) * sizeof(int64_t));
  if (!z->freq) {
    rm_cfg_free(&z->g);
    return 0;
  }
  rm_block_frequencies(m, &z->g, z->freq);
  return 1;
}

static void rm_zero_unplan(RmZeroPlan *z) {
  free(z->freq);
  rm_cfg_free(&z->g);
}

static const RmFillSite *rm_zero_site_at(const RmZeroPlan *z, int at) {
  int k;
  for (k = 0; k < z->nsites; k++) {
    if (z->sites[k].lo == at) {
      return &z->sites[k];
    }
  }
  return NULL;
}

static int rm_zero_emit(RmFunc *m, RmZeroPlan *z, RmInst *out, int *n,
                        int at, int *used) {
  const RmFillSite *site = rm_zero_site_at(z, at);
  const RmInst *in = &m->code[at];
  int run = site ? 0 : (rm_zero_store(in, -1, 0) ? rm_zero_run(m, at) : 1);
  int words = site ? site->words : run;
  int k;
  z->t.freq = site ? site->freq : z->freq[z->g.b.block_of[at]];
  if (site) {
    if (at > 0 && m->code[at - 1].kind == RM_JUMP && *n > 0) {
      (*n)--;
    }
    k = rm_zero_form(m, out + *n, site->op, site->obj, site->offset, words,
                     rm_form_body(&z->t, words));
    *used = site->hi - site->lo + 1;
  } else if (run > 1) {
    k = rm_zero_form(m, out + *n, in->op, in->obj, in->imm, words,
                     rm_form_body(&z->t, words));
    *used = run;
  } else {
    out[(*n)] = *in;
    k = 1;
    *used = 1;
  }
  *n += k;
  return k > 0;
}

int rm_zero_runs(RmFunc *m) {
  RmZeroPlan *z = malloc(sizeof(*z));
  RmInst *out;
  int extra;
  int i = 0;
  int n = 0;
  if (!z || !rm_zero_plan(m, z)) {
    free(z);
    return 0;
  }
  extra = m->count + 32 * (z->nsites + 1);
  out = malloc((size_t)(m->cap + extra) * sizeof(*out));
  while (out && i < m->count) {
    int used = 1;
    if (!rm_zero_emit(m, z, out, &n, i, &used)) {
      free(out);
      out = NULL;
      break;
    }
    i += used;
  }
  rm_zero_unplan(z);
  free(z);
  if (!out) {
    return 0;
  }
  free(m->code);
  m->code = out;
  m->cap += extra;
  m->count = n;
  return 2;
}

#define RM_TAIL_LIMIT 4

static int rm_tail_end(const RmFunc *m, int from) {
  int size = 0;
  int i;
  for (i = from; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    if (in->kind == RM_LABEL) {
      continue;
    }
    if (++size > RM_TAIL_LIMIT || in->kind == RM_CALL ||
        in->kind == RM_ENTRY) {
      return -1;
    }
    if (rm_ends_block(in)) {
      return i;
    }
  }
  return -1;
}

static int rm_tail_closes_loop(const RmFunc *m, const RmCfg *g, int at,
                               int last) {
  const RmInst *test = &m->code[last];
  int loop = g->block_loop[g->b.block_of[at]];
  int block = g->b.block_of[last];
  int stays;
  int leaves;
  if (test->kind != RM_BRANCH || loop < 0) {
    return 0;
  }
  stays = g->b.label_block[test->obj];
  leaves = g->b.succ[block][1];
  return stays >= 0 && leaves >= 0 && rm_cfg_in_loop(g, loop, block) &&
         rm_cfg_in_loop(g, loop, stays) && !rm_cfg_in_loop(g, loop, leaves);
}

static int rm_tail_wanted(const RmFunc *m, const RmCfg *g, int at,
                          int *first, int *last) {
  const RmInst *in = &m->code[at];
  if (in->kind != RM_JUMP || (in->flags & RM_F_DEAD) ||
      rm_cfg_loop_depth(g, g->b.block_of[at]) < 1) {
    return 0;
  }
  *first = g->b.label_block[in->obj] < 0
               ? -1
               : g->b.first[g->b.label_block[in->obj]];
  *last = *first < 0 ? -1 : rm_tail_end(m, *first + 1);
  return *last >= 0 && (at < *first || at > *last) &&
         rm_tail_closes_loop(m, g, at, *last);
}

static int rm_copy_tail(RmFunc *m, RmInst *out, int n, int first, int last,
                        int resume) {
  int i;
  for (i = first + 1; i <= last; i++) {
    if (m->code[i].kind != RM_LABEL) {
      out[n++] = m->code[i];
    }
  }
  if (m->code[last].kind == RM_BRANCH) {
    out[n - 1].flags |= RM_F_COPIED_TEST;
    rm_fill(&out[n++], RM_JUMP, RISCV_OP_INVALID, RM_NONE, RM_NONE, RM_NONE,
            0, resume);
  }
  return n;
}

static int rm_plan_tails(RmFunc *m, const RmCfg *g, int *span, int *resume) {
  int changed = 0;
  int i;
  for (i = 0; i < m->count; i++) {
    resume[i] = RM_NONE;
  }
  for (i = 0; i < m->count; i++) {
    span[2 * i + 1] = -1;
    if (rm_tail_wanted(m, g, i, &span[2 * i], &span[2 * i + 1])) {
      if (resume[span[2 * i + 1]] == RM_NONE) {
        resume[span[2 * i + 1]] = rm_label(m);
      }
      changed = 1;
    } else {
      span[2 * i + 1] = -1;
    }
  }
  return changed;
}

int rm_duplicate_tails(RmFunc *m) {
  RmCfg g;
  RmInst *out;
  int *resume;
  int *span;
  int cap = m->count * (RM_TAIL_LIMIT + 2) + 8;
  int n = 0;
  int changed = 0;
  int i;
  if (m->thrifty || !rm_cfg_build(m, &g)) {
    return 0;
  }
  out = malloc((size_t)cap * sizeof(*out));
  resume = malloc(((size_t)m->count + 1) * sizeof(int));
  span = malloc(((size_t)m->count + 1) * 2 * sizeof(int));
  changed = out && resume && span && rm_plan_tails(m, &g, span, resume);
  for (i = 0; changed && i < m->count; i++) {
    if (span[2 * i + 1] >= 0) {
      n = rm_copy_tail(m, out, n, span[2 * i], span[2 * i + 1],
                       resume[span[2 * i + 1]]);
      continue;
    }
    out[n++] = m->code[i];
    if (resume[i] != RM_NONE) {
      rm_fill(&out[n++], RM_LABEL, RISCV_OP_INVALID, RM_NONE, RM_NONE,
              RM_NONE, 0, resume[i]);
    }
  }
  rm_cfg_free(&g);
  free(resume);
  free(span);
  if (!changed) {
    free(out);
    return 0;
  }
  free(m->code);
  m->code = out;
  m->cap = cap;
  m->count = n;
  return 1;
}
