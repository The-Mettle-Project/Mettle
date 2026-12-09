#include "../../common.h"
#include "codegen/binary/riscv_facts.h"
#include "codegen/binary/riscv_core.h"
#include "codegen/binary/riscv_mir_objective.h"
#include "codegen/binary/riscv_mir_opt.h"
#include "codegen/binary/riscv_mir_prog.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  size_t callee;
  double freq[2];
  double save;
} RmCallEdge;

typedef struct {
  RvProgram *p;
  RmProgram *prog;
  size_t n;
  size_t entry;
  size_t *code;
  const IRFunction **source;
  size_t *first;
  RmCallEdge *edges;
  size_t edge_count;
  size_t edge_cap;
  double *incl;
  double *own[2];
  int mode;
  unsigned char *mark;
  size_t *stack;
  size_t *cursor;
  size_t *order;
  size_t *rank;
  double *freq;
  size_t done;
} RmChoice;

typedef struct {
  double bytes;
  double total[2];
  double local[2];
  double calls[2];
} RmChoiceForm;

static int rm_alt_usable(const RvProgram *p, const RmProgram *prog, size_t c,
                         size_t a) {
  return p->fns[c].mir_done && p->fns[a].mir_done &&
         prog->fns[c].state == RM_PREP_READY &&
         prog->fns[a].state == RM_PREP_READY;
}

void rm_alternatives_link(RvProgram *p, RmProgram *prog) {
  size_t i;
  for (i = 0; i < p->fn_count; i++) {
    int floats = 0;
    size_t a;
    if (!p->fns[i].alt || p->fns[i].is_alt) {
      continue;
    }
    for (a = i + 1; a; a = p->fns[a - 1].alt) {
      floats |= p->fns[a - 1].floats;
    }
    for (a = p->fns[i].alt; a; a = p->fns[a - 1].alt) {
      prog->internal[a - 1] = prog->internal[i];
      prog->param_dead[a - 1] = prog->param_dead[i];
      rm_param_constants_copy(prog, a - 1, i);
      prog->result_dead[a - 1] = prog->result_dead[i];
    }
    for (a = i + 1; a; a = p->fns[a - 1].alt) {
      p->fns[a - 1].floats = floats;
    }
  }
}

static int rm_alternatives_ready(const RvProgram *p, size_t c) {
  size_t a;
  for (a = c + 1; a; a = p->fns[a - 1].alt) {
    if (!p->fns[a - 1].mir_done) {
      return 0;
    }
  }
  return 1;
}

void rm_alternatives_merge(RvProgram *p, RmProgram *prog, RvFnInfo *info) {
  size_t c = (size_t)(info - p->fns);
  size_t a;
  uint64_t single = ~(uint64_t)0;
  if (!info->alt || !rm_alternatives_ready(p, c)) {
    return;
  }
  for (a = info->alt; a; a = p->fns[a - 1].alt) {
    RvFnInfo *alt = &p->fns[a - 1];
    info->mir_writes |= alt->mir_writes;
    info->mir_leaf = info->mir_leaf && alt->mir_leaf;
    if (alt->mir_stack > info->mir_stack) {
      info->mir_stack = alt->mir_stack;
    }
  }
  for (a = c + 1; prog->param_single && a; a = p->fns[a - 1].alt) {
    single &= prog->param_single[a - 1];
  }
  for (a = c + 1; a; a = p->fns[a - 1].alt) {
    RvFnInfo *alt = &p->fns[a - 1];
    alt->mir_writes = info->mir_writes;
    alt->mir_leaf = info->mir_leaf;
    alt->mir_stack = info->mir_stack;
    if (prog->param_single) {
      prog->param_single[a - 1] = single;
    }
  }
}

static int rm_choice_edge(RmChoice *ch, size_t callee, double narrow,
                          double wide, double save) {
  if (ch->edge_count == ch->edge_cap) {
    size_t cap = ch->edge_cap * 2 + 64;
    RmCallEdge *grown = realloc(ch->edges, cap * sizeof(*grown));
    if (!grown) {
      return 0;
    }
    ch->edges = grown;
    ch->edge_cap = cap;
  }
  ch->edges[ch->edge_count].callee = callee;
  ch->edges[ch->edge_count].freq[0] = narrow;
  ch->edges[ch->edge_count].freq[1] = wide;
  ch->edges[ch->edge_count].save = save;
  ch->edge_count++;
  return 1;
}

static int rm_choice_color(const RmFunc *m, int reg) {
  return rm_is_vreg(reg) ? m->color[reg - RM_VREG0] : reg;
}

static double rm_choice_extra(const RmFunc *m, const RmInst *in) {
  if (in->kind == RM_RET) {
    return 2.0;
  }
  if (in->kind == RM_MV) {
    return rm_choice_color(m, in->rd) == rm_choice_color(m, in->rs1) ? -1.0
                                                                     : 1.0;
  }
  return 0.0;
}

static double rm_choice_frame(const RmFrame *fr) {
  int saved = 0;
  int k;
  for (k = 0; k < 32; k++) {
    saved += (int)((fr->saved >> k) & 1u);
  }
  if (fr->calls && !((fr->saved >> RISCV_RA) & 1u)) {
    saved++;
  }
  return 1024.0 * (6.0 * saved + (fr->frame > 0 ? 4.0 : 0.0));
}

static void rm_choice_own(RmChoice *ch, size_t s, const RmFunc *m,
                          const RmCfg *g, int64_t *freq, int mode) {
  int i;
  rm_exact_trips(mode ? 2 : 3);
  rm_block_frequencies(m, g, freq);
  ch->own[mode][s] = (double)rm_dynamic_weight(m) +
                     rm_choice_frame(&ch->prog->fns[s].fr);
  rm_exact_trips(0);
  for (i = 0; i < m->count; i++) {
    if (g->b.block_of[i] >= 0) {
      ch->own[mode][s] +=
          rm_choice_extra(m, &m->code[i]) * (double)freq[g->b.block_of[i]];
    }
  }
}

static int rm_choice_pure(const RmInst *in) {
  RiscvFormat f;
  if (in->kind == RM_LI || in->kind == RM_MV || in->kind == RM_EXT) {
    return 1;
  }
  if (in->kind != RM_OP || in->op == RISCV_OP_JALR) {
    return 0;
  }
  f = riscv_op_info((RiscvOp)in->op)->format;
  return f == RISCV_FMT_R || f == RISCV_FMT_I || f == RISCV_FMT_SHIFT ||
         f == RISCV_FMT_U;
}

static uint64_t rm_choice_bit(const RmFunc *m, int reg) {
  int r = rm_choice_color(m, reg);
  return r >= 0 && r < 64 ? (uint64_t)1 << r : 0;
}

static int rm_choice_all_steady(const RmFunc *m, const RmInst *in,
                                uint64_t steady) {
  int regs[48];
  int n = rm_uses(in, regs);
  int k;
  for (k = 0; k < n; k++) {
    uint64_t bit = rm_choice_bit(m, regs[k]);
    if (rm_choice_color(m, regs[k]) != 0 && !(steady & bit)) {
      return 0;
    }
  }
  return 1;
}

static double rm_choice_steady_body(const RmFunc *m, uint64_t args) {
  uint64_t steady = args;
  uint64_t clean = args;
  double count = 0;
  int i;
  for (i = 0; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    int regs[48];
    int n = in->kind == RM_ENTRY ? 0 : rm_defs(in, regs);
    int pure = rm_choice_pure(in) && rm_choice_all_steady(m, in, steady);
    int k;
    if (in->kind == RM_LABEL) {
      steady &= clean;
    }
    count += pure && n > 0;
    for (k = 0; k < n; k++) {
      uint64_t bit = rm_choice_bit(m, regs[k]);
      steady = pure ? steady | bit : steady & ~bit;
      clean = pure ? clean : clean & ~bit;
    }
  }
  return count;
}

static uint64_t rm_choice_arg_mask(int argc) {
  uint64_t mask = 0;
  int j;
  for (j = 0; j < argc && j < 8; j++) {
    mask |= (uint64_t)1 << (RISCV_A0 + j);
  }
  return mask;
}

static int rm_choice_written_in(const RmFunc *m, const RmCfg *g, int loop,
                                int reg) {
  uint64_t bit = (uint64_t)1 << reg;
  int i;
  for (i = 0; i < m->count; i++) {
    int regs[48];
    int n;
    int k;
    if (g->b.block_of[i] < 0 || !rm_cfg_in_loop(g, loop, g->b.block_of[i])) {
      continue;
    }
    n = rm_defs(&m->code[i], regs);
    for (k = 0; k < n; k++) {
      if (rm_choice_bit(m, regs[k]) & bit) {
        return 1;
      }
    }
  }
  return 0;
}

static int rm_choice_source(const RmFunc *m, const RmCfg *g, int at, int reg) {
  int b = g->b.block_of[at];
  int k;
  for (k = at - 1; k >= g->b.first[b]; k--) {
    const RmInst *in = &m->code[k];
    int regs[48];
    int n = rm_defs(in, regs);
    int j;
    for (j = 0; j < n; j++) {
      if (rm_choice_color(m, regs[j]) == reg) {
        return in->kind == RM_LI ? -2
               : in->kind == RM_MV ? rm_choice_color(m, in->rs1)
                                   : -1;
      }
    }
  }
  return reg;
}

static uint64_t rm_choice_steady_args(const RmFunc *m, const RmCfg *g, int at,
                                      int argc) {
  int loop = g->block_loop[g->b.block_of[at]];
  uint64_t mask = 0;
  int j;
  for (j = 0; j < argc && j < 8; j++) {
    int src = rm_choice_source(m, g, at, RISCV_A0 + j);
    if (loop < 0 || src == -2 ||
        (src >= 0 && src < 64 && !rm_choice_written_in(m, g, loop, src))) {
      mask |= (uint64_t)1 << (RISCV_A0 + j);
    }
  }
  return mask;
}

static double rm_choice_site_save(const RmChoice *ch, const RmFunc *m,
                                  const RmCfg *g, int at, size_t callee,
                                  int shared) {
  const RmPrepared *to = &ch->prog->fns[callee];
  const IRFunction *fn = ch->p->fns[callee].fn;
  int argc = fn ? (int)fn->parameter_count : 0;
  long base = 2 * rm_core_cost(RISCV_COST_BASE);
  long jump = rm_core_cost(RISCV_COST_JUMP);
  double body = 0;
  if (to->state != RM_PREP_READY) {
    return 0;
  }
  body = rm_choice_steady_body(&to->m, rm_choice_steady_args(m, g, at, argc));
  if (shared) {
    double common = rm_choice_steady_body(&to->m, rm_choice_arg_mask(argc));
    body += common > body ? (common - body) / 2.0 : 0.0;
  }
  return 1024.0 * ((double)(2 * (base + 2 * jump) + 2 +
                            (argc + 1) * rm_core_cost(RISCV_COST_BASE)) +
                   body * (double)base) +
         rm_choice_frame(&to->fr);
}

static int rm_choice_shared(const RmFunc *m, const RmCfg *g, int at) {
  int b = g->b.block_of[at];
  int calls = 0;
  int k;
  for (k = g->b.first[b]; k <= g->b.last[b] && k < m->count; k++) {
    calls += m->code[k].kind == RM_CALL;
  }
  return calls > 1;
}

static int rm_choice_calls(RmChoice *ch, size_t s) {
  const RmFunc *m = &ch->prog->fns[s].m;
  RmCfg g;
  int64_t *freq[2];
  int i;
  int ok = 1;
  if (ch->prog->fns[s].state != RM_PREP_READY || !rm_cfg_build(m, &g)) {
    return 1;
  }
  freq[0] = malloc(((size_t)g.b.count + 1) * sizeof(int64_t));
  freq[1] = malloc(((size_t)g.b.count + 1) * sizeof(int64_t));
  if (!freq[0] || !freq[1]) {
    free(freq[0]);
    free(freq[1]);
    rm_cfg_free(&g);
    return 0;
  }
  rm_choice_own(ch, s, m, &g, freq[1], 1);
  rm_choice_own(ch, s, m, &g, freq[0], 0);
  for (i = 0; ok && i < m->count; i++) {
    const RmInst *in = &m->code[i];
    RvFnInfo *callee;
    int b = g.b.block_of[i];
    if (in->kind != RM_CALL || (in->flags & (RM_F_ROUTINE | RM_F_DEAD)) ||
        !in->sym || in->rs1 != RM_NONE || b < 0) {
      continue;
    }
    callee = rv_find_fn(ch->p, in->sym);
    if (callee) {
      size_t to = (size_t)(callee - ch->p->fns);
      ok = rm_choice_edge(ch, to, (double)freq[0][b] / 1024.0,
                          (double)freq[1][b] / 1024.0,
                          rm_choice_site_save(ch, m, &g, i, to,
                                              rm_choice_shared(m, &g, i)));
    }
  }
  free(freq[0]);
  free(freq[1]);
  rm_cfg_free(&g);
  return ok;
}

static int rm_choice_init(RmChoice *ch, RvProgram *p, RmProgram *prog) {
  size_t n = p->fn_count;
  size_t s;
  RvFnInfo *entry = rv_find_fn(p, "_start");
  memset(ch, 0, sizeof(*ch));
  ch->p = p;
  ch->prog = prog;
  ch->n = n;
  if (!entry || !entry->mir_done) {
    entry = rv_find_fn(p, "main");
  }
  if (!entry) {
    return 0;
  }
  ch->entry = (size_t)(entry - p->fns);
  ch->code = malloc((n + 1) * sizeof(size_t));
  ch->source = malloc((n + 1) * sizeof(*ch->source));
  ch->first = calloc(n + 2, sizeof(size_t));
  ch->incl = calloc(n + 1, sizeof(double));
  ch->own[0] = calloc(n + 1, sizeof(double));
  ch->own[1] = calloc(n + 1, sizeof(double));
  ch->mark = calloc(n + 1, 1);
  ch->stack = malloc((n + 1) * sizeof(size_t));
  ch->cursor = malloc((n + 1) * sizeof(size_t));
  ch->order = malloc((n + 1) * sizeof(size_t));
  ch->rank = malloc((n + 1) * sizeof(size_t));
  ch->freq = malloc((n + 1) * sizeof(double));
  if (!ch->order || !ch->rank || !ch->freq || !ch->code || !ch->source ||
      !ch->first || !ch->incl || !ch->own[0] || !ch->own[1] || !ch->mark ||
      !ch->stack || !ch->cursor) {
    return 0;
  }
  for (s = 0; s < n; s++) {
    ch->code[s] = s;
    ch->source[s] = p->fns[s].fn;
    ch->first[s] = ch->edge_count;
    if (!rm_choice_calls(ch, s)) {
      return 0;
    }
  }
  ch->first[n] = ch->edge_count;
  return 1;
}

static void rm_choice_free(RmChoice *ch) {
  free(ch->code);
  free(ch->source);
  free(ch->first);
  free(ch->edges);
  free(ch->incl);
  free(ch->own[0]);
  free(ch->own[1]);
  free(ch->mark);
  free(ch->stack);
  free(ch->cursor);
  free(ch->order);
  free(ch->rank);
  free(ch->freq);
}

static double rm_choice_self(const RmChoice *ch, size_t s) {
  double own = ch->own[ch->mode][ch->code[s]];
  return own > 0 ? own : 0.0;
}

static void rm_choice_finish(RmChoice *ch, size_t s) {
  size_t c = ch->code[s];
  size_t e;
  double total = rm_choice_self(ch, s);
  for (e = ch->first[c]; e < ch->first[c + 1]; e++) {
    total += ch->edges[e].freq[ch->mode] * ch->incl[ch->edges[e].callee];
  }
  ch->incl[s] = total > 1e300 ? 1e300 : total;
  ch->mark[s] = 2;
  ch->rank[s] = ch->done;
  ch->order[ch->done++] = s;
}

static double rm_choice_weight(RmChoice *ch) {
  size_t depth = 0;
  ch->done = 0;
  memset(ch->mark, 0, ch->n + 1);
  memset(ch->incl, 0, (ch->n + 1) * sizeof(double));
  ch->stack[depth++] = ch->entry;
  ch->cursor[ch->entry] = ch->first[ch->code[ch->entry]];
  ch->mark[ch->entry] = 1;
  while (depth > 0) {
    size_t s = ch->stack[depth - 1];
    size_t c = ch->code[s];
    if (ch->cursor[s] < ch->first[c + 1]) {
      size_t to = ch->edges[ch->cursor[s]++].callee;
      if (!ch->mark[to]) {
        ch->mark[to] = 1;
        ch->cursor[to] = ch->first[ch->code[to]];
        ch->stack[depth++] = to;
      }
      continue;
    }
    rm_choice_finish(ch, s);
    depth--;
  }
  return ch->incl[ch->entry];
}

static void rm_choice_install(RmChoice *ch) {
  size_t s;
  for (s = 0; s < ch->n; s++) {
    ch->p->fns[s].fn = ch->source[ch->code[s]];
  }
}

static void rm_choice_restore(RmChoice *ch) {
  size_t s;
  for (s = 0; s < ch->n; s++) {
    ch->p->fns[s].fn = ch->source[s];
  }
}

static double rm_choice_calls_of(RmChoice *ch, size_t focus) {
  size_t k;
  memset(ch->freq, 0, (ch->n + 1) * sizeof(double));
  ch->freq[ch->entry] = 1.0;
  for (k = ch->done; k-- > 0;) {
    size_t s = ch->order[k];
    size_t c = ch->code[s];
    size_t e;
    for (e = ch->first[c]; e < ch->first[c + 1]; e++) {
      size_t to = ch->edges[e].callee;
      double f;
      if (ch->mark[to] != 2 || ch->rank[to] >= ch->rank[s]) {
        continue;
      }
      f = ch->freq[to] + ch->freq[s] * ch->edges[e].freq[ch->mode];
      ch->freq[to] = f > 1e300 ? 1e300 : f;
    }
  }
  return ch->mark[focus] == 2 ? ch->freq[focus] : 0.0;
}

static int rm_choice_measure(RmChoice *ch, size_t focus, RmChoiceForm *form) {
  int mode;
  size_t s;
  int ok;
  rm_choice_install(ch);
  ok = rv_reach_again(ch->p);
  form->bytes = 0;
  for (s = 0; ok && s < ch->n; s++) {
    if (ch->p->fns[s].reachable) {
      form->bytes += (double)ch->p->fns[ch->code[s]].mir_bytes;
    }
  }
  rm_choice_restore(ch);
  for (mode = 0; mode < 2; mode++) {
    ch->mode = mode;
    form->total[mode] = rm_choice_weight(ch);
    form->local[mode] = ch->mark[focus] == 2 ? ch->incl[focus] : 0.0;
    form->calls[mode] = rm_choice_calls_of(ch, focus);
  }
  return ok;
}

static int rm_choice_forced(int better, int later) {
  const char *force = getenv("METTLE_RISCV_ALTERNATIVES");
  if (force && strcmp(force, "inline") == 0) {
    return 1;
  }
  if (force && strcmp(force, "hot") == 0) {
    return !later;
  }
  if (force && strcmp(force, "call") == 0) {
    return 0;
  }
  return better;
}

static double rm_choice_ratio(double a, double b) {
  return b > 0 ? a / b : 1.0;
}

typedef struct {
  double gain[2];
  double cap;
  double share;
  double part;
  double seen;
} RmChoiceGain;

static int rm_choice_calls_to(const RmChoice *ch, size_t from, size_t callee) {
  size_t e;
  for (e = ch->first[from]; e < ch->first[from + 1]; e++) {
    if (ch->edges[e].callee == callee) {
      return 1;
    }
  }
  return 0;
}

static double rm_choice_cap(const RmChoice *ch, size_t from, size_t to,
                            int mode) {
  double cap = rm_choice_frame(&ch->prog->fns[from].fr) -
               rm_choice_frame(&ch->prog->fns[to].fr);
  size_t e;
  cap = cap > 0 ? cap : 0;
  for (e = ch->first[from]; e < ch->first[from + 1]; e++) {
    if (!rm_choice_calls_to(ch, to, ch->edges[e].callee)) {
      cap += ch->edges[e].freq[mode] * ch->edges[e].save;
    }
  }
  return cap;
}

static void rm_choice_price(const RmChoice *ch, size_t from, size_t to,
                            const double *was, const double *now,
                            double calls, double total, RmChoiceGain *g) {
  int mode;
  for (mode = 0; mode < 2; mode++) {
    double cap = rm_choice_cap(ch, from, to, mode);
    double delta = was[mode] - now[mode];
    g->gain[mode] = delta < cap ? delta : cap;
    if (mode == 1) {
      g->cap = cap;
    }
  }
  g->part = rm_choice_ratio(g->gain[1], was[1]);
  g->share = rm_choice_ratio(calls * g->gain[1], total);
}

static int rm_choice_pays(const RmChoiceGain *g) {
  return g->gain[0] >= 0 && g->part >= 0.05;
}

static int rm_choice_rule(double bytes, double old_bytes, double share,
                          int pays, double *seen) {
  *seen = rm_choice_ratio(bytes, old_bytes) * (1.0 - share);
  switch (rm_objective()) {
  case RM_OBJECTIVE_SIZE:
    return bytes < old_bytes;
  case RM_OBJECTIVE_SPEED:
    return share > 0;
  default:
    return (bytes < old_bytes && share >= 0) ||
           (bytes == old_bytes && share > 0) || (pays && *seen < 1.0);
  }
}

static int rm_choice_judge(const RmChoice *ch, size_t from, size_t to,
                           const RmChoiceForm *old, const RmChoiceForm *trial,
                           RmChoiceGain *g) {
  rm_choice_price(ch, from, to, old->local, trial->local, old->calls[1],
                  old->total[1], g);
  return trial->total[1] > 0 &&
         rm_choice_rule(trial->bytes, old->bytes, g->share, rm_choice_pays(g),
                        &g->seen);
}

static int rm_choice_speed_inlines(const RvProgram *p, const char *name) {
  const RvFnInfo *copy = rv_find_fn(p, name);
  size_t i;
  if (!copy || !copy->fn) {
    return 0;
  }
  for (i = 0; i < copy->fn->instruction_count; i++) {
    const IRInstruction *in = &copy->fn->instructions[i];
    const RvFnInfo *callee;
    if (in->op == IR_OP_CALL_INDIRECT) {
      return 0;
    }
    if (in->op != IR_OP_CALL) {
      continue;
    }
    callee = in->text ? rv_find_fn(p, in->text) : NULL;
    if (!callee || !callee->fn || callee->fn->is_noinline ||
        callee->fn->is_naked || callee->fn->is_interrupt) {
      return 0;
    }
  }
  return 1;
}

static void rm_choice_explain(const RvProgram *p, const char *name,
                              const RmChoiceForm *old,
                              const RmChoiceForm *trial, const RmChoiceGain *g,
                              const char *verdict) {
  long long v[12];
  if (!rv_fact_wanted(p->mir_report > 0)) {
    return;
  }
  v[0] = (long long)old->calls[1];
  v[1] = (long long)old->bytes;
  v[2] = (long long)trial->bytes;
  v[3] = (long long)old->local[1];
  v[4] = (long long)(old->local[1] - trial->local[1]);
  v[5] = (long long)g->cap;
  v[6] = (long long)g->gain[1];
  v[7] = (long long)(g->part * 1000000.0);
  v[8] = (long long)(g->share * 1000000.0);
  v[9] = (long long)(g->seen * 1000000.0);
  v[10] = rm_objective();
  v[11] = rm_choice_speed_inlines(p, name);
  rv_fact(p->mir_report > 0, RV_FACT_INLINE, name, verdict, v, 12,
          "riscv-inline %s: runs %.0f times; whole program %.0f -> %.0f "
          "bytes; per call %.0f cycles at 8 trips, estimated %.0f fewer, "
          "at most %.0f from the calls removed, counted %.0f (%.1f%% of "
          "the call, %.1f%% of the program); bytes x cycles %.3f, %s\n",
          name, old->calls[1], old->bytes, trial->bytes,
          old->local[1] / 1024.0, (old->local[1] - trial->local[1]) / 1024.0,
          g->cap / 1024.0, g->gain[1] / 1024.0, 100.0 * g->part,
          100.0 * g->share, g->seen, verdict);
}

static int rm_choice_try(RmChoice *ch, size_t c, size_t a, int later,
                         RmChoiceForm *cur) {
  RmChoiceForm trial;
  RmChoiceGain g;
  size_t held = ch->code[c];
  int better;
  ch->code[c] = a;
  if (!rm_choice_measure(ch, c, &trial)) {
    return 0;
  }
  better = rm_choice_forced(rm_choice_judge(ch, held, a, cur, &trial, &g),
                            later);
  rm_choice_explain(ch->p, ch->p->fns[a].fn->name, cur, &trial, &g,
                    better ? "copy taken" : "calls kept");
  if (better) {
    *cur = trial;
    return 2;
  }
  ch->code[c] = held;
  return 1;
}

static int rm_choice_measure_all(RmChoice *ch, RmChoiceForm *form,
                                 double **local, double *calls) {
  int mode;
  if (!rm_choice_measure(ch, ch->entry, form)) {
    return 0;
  }
  for (mode = 0; mode < 2; mode++) {
    ch->mode = mode;
    form->total[mode] = rm_choice_weight(ch);
    memcpy(local[mode], ch->incl, (ch->n + 1) * sizeof(double));
  }
  if (calls) {
    rm_choice_calls_of(ch, ch->entry);
    memcpy(calls, ch->freq, (ch->n + 1) * sizeof(double));
  }
  return 1;
}

static int rm_choice_joint_holds(const RmChoice *ch, const RmChoiceForm *old,
                                 const RmChoiceForm *trial, double **was,
                                 double **now, const double *calls,
                                 RmChoiceGain *sum) {
  size_t c;
  int pays = 1;
  memset(sum, 0, sizeof(*sum));
  for (c = 0; c < ch->n; c++) {
    RmChoiceGain g;
    double w[2];
    double v[2];
    if (ch->code[c] == c) {
      continue;
    }
    w[0] = was[0][c];
    w[1] = was[1][c];
    v[0] = now[0][c];
    v[1] = now[1][c];
    rm_choice_price(ch, c, ch->code[c], w, v, calls[c], old->total[1], &g);
    pays = pays && rm_choice_pays(&g);
    sum->share += g.share;
    sum->cap += calls[c] * g.cap;
    sum->gain[1] += calls[c] * g.gain[1];
  }
  return trial->total[1] > 0 &&
         rm_choice_rule(trial->bytes, old->bytes, sum->share, pays,
                        &sum->seen);
}

static void rm_choice_joint_explain(const RmChoice *ch, int moved,
                                    const RmChoiceForm *old,
                                    const RmChoiceForm *trial,
                                    const RmChoiceGain *g, int taken) {
  long long v[3];
  if (!rv_fact_wanted(ch->p->mir_report > 0)) {
    return;
  }
  v[0] = moved;
  v[1] = (long long)old->bytes;
  v[2] = (long long)trial->bytes;
  rv_fact(ch->p->mir_report > 0, RV_FACT_INLINE_JOINT, NULL,
          taken ? "copies taken" : "calls kept", v, 3,
          "riscv-inline together %d callers: whole program %.0f -> %.0f "
          "bytes; program %.0f cycles at 8 trips, estimated %.0f fewer, at "
          "most %.0f from the calls removed, counted %.0f (%.1f%%); bytes x "
          "cycles %.3f, %s\n",
          moved, old->bytes, trial->bytes, old->total[1] / 1024.0,
          (old->total[1] - trial->total[1]) / 1024.0, g->cap / 1024.0,
          g->gain[1] / 1024.0, 100.0 * g->share, g->seen,
          taken ? "copies taken" : "calls kept");
}

static int rm_choice_joint(RmChoice *ch) {
  RmChoiceForm old;
  RmChoiceForm trial;
  RmChoiceGain sum;
  double *was[2];
  double *now[2];
  double *calls = malloc((ch->n + 1) * sizeof(double));
  size_t c;
  int moved = 0;
  int ok = 0;
  int i;
  for (i = 0; i < 2; i++) {
    was[i] = malloc((ch->n + 1) * sizeof(double));
    now[i] = malloc((ch->n + 1) * sizeof(double));
  }
  if (!calls || !was[0] || !was[1] || !now[0] || !now[1] ||
      !rm_choice_measure_all(ch, &old, was, calls)) {
    goto done;
  }
  for (c = 0; c < ch->n; c++) {
    size_t a = ch->p->fns[c].alt;
    if (!ch->p->fns[c].is_alt && a &&
        rm_alt_usable(ch->p, ch->prog, c, a - 1)) {
      ch->code[c] = a - 1;
      moved++;
    }
  }
  ok = 1;
  if (moved < 2 || mettle_env_flag("METTLE_RISCV_ALTERNATIVES")) {
    goto revert;
  }
  ok = rm_choice_measure_all(ch, &trial, now, NULL);
  if (ok) {
    int taken = rm_choice_joint_holds(ch, &old, &trial, was, now, calls, &sum);
    rm_choice_joint_explain(ch, moved, &old, &trial, &sum, taken);
    if (taken) {
      goto done;
    }
  }
revert:
  for (c = 0; c < ch->n; c++) {
    ch->code[c] = c;
  }
done:
  for (i = 0; i < 2; i++) {
    free(was[i]);
    free(now[i]);
  }
  free(calls);
  return ok;
}

static int rm_choice_undo(RmChoice *ch, size_t c) {
  RmChoiceForm cur;
  RmChoiceForm back;
  RmChoiceGain g;
  size_t held = ch->code[c];
  int keep;
  if (!rm_choice_measure(ch, c, &cur)) {
    return 0;
  }
  ch->code[c] = c;
  if (!rm_choice_measure(ch, c, &back)) {
    return 0;
  }
  keep = rm_choice_judge(ch, c, held, &back, &cur, &g);
  rm_choice_explain(ch->p, ch->p->fns[held].fn->name, &back, &cur, &g,
                    keep ? "copy kept" : "back to calls");
  if (keep) {
    ch->code[c] = held;
  }
  return 1;
}

static int rm_choice_search(RmChoice *ch) {
  size_t c;
  if (!rm_choice_joint(ch)) {
    return 0;
  }
  for (c = 0; c < ch->n; c++) {
    if (ch->code[c] != c && !rm_choice_undo(ch, c)) {
      return 0;
    }
  }
  for (c = 0; c < ch->n; c++) {
    RmChoiceForm cur;
    size_t a = ch->p->fns[c].alt;
    if (ch->p->fns[c].is_alt || !a) {
      continue;
    }
    if (ch->code[c] != c) {
      a = ch->p->fns[a - 1].alt;
    }
    if (!a) {
      continue;
    }
    if (!rm_choice_measure(ch, c, &cur)) {
      return 0;
    }
    for (; a; a = ch->p->fns[a - 1].alt) {
      if (rm_alt_usable(ch->p, ch->prog, c, a - 1) &&
          !rm_choice_try(ch, c, a - 1, a != ch->p->fns[c].alt, &cur)) {
        return 0;
      }
    }
  }
  return 1;
}

static void rm_choice_swap(RvProgram *p, RmProgram *prog, size_t c, size_t a) {
  RvFnInfo *x = &p->fns[c];
  RvFnInfo *y = &p->fns[a];
  RvFnInfo held = *x;
  RmPrepared slot = prog->fns[c];
  IRFunction *fx = (IRFunction *)x->fn;
  IRFunction *fy = (IRFunction *)y->fn;
  char *name = fx->name;
  prog->fns[c] = prog->fns[a];
  prog->fns[a] = slot;
  x->fn = y->fn;
  x->mir_bytes = y->mir_bytes;
  x->mir_weight = y->mir_weight;
  x->key_hash = y->key_hash;
  x->key_count = y->key_count;
  y->fn = held.fn;
  y->mir_bytes = held.mir_bytes;
  y->mir_weight = held.mir_weight;
  y->key_hash = held.key_hash;
  y->key_count = held.key_count;
  fx->name = fy->name;
  fy->name = name;
}

static void rm_choice_drop(RvProgram *p, RmProgram *prog, size_t s) {
  rm_free(&prog->fns[s].m);
  free(prog->fns[s].sites);
  memset(&prog->fns[s], 0, sizeof(prog->fns[s]));
  p->fns[s].reachable = 0;
  p->fns[s].label = -1;
  p->fns[s].mir_done = 0;
}

static int rm_alternatives_any(const RvProgram *p) {
  size_t s;
  for (s = 0; s < p->fn_count; s++) {
    if (p->fns[s].is_alt) {
      return 1;
    }
  }
  return 0;
}

size_t *rm_alternatives_decide(RvProgram *p, RmProgram *prog) {
  RmChoice ch;
  size_t *code = NULL;
  if (!rm_alternatives_any(p)) {
    return NULL;
  }
  if (rm_choice_init(&ch, p, prog) && rm_choice_search(&ch)) {
    code = malloc((p->fn_count + 1) * sizeof(size_t));
    if (code) {
      memcpy(code, ch.code, p->fn_count * sizeof(size_t));
    }
  }
  rm_choice_free(&ch);
  return code;
}

static int rm_choice_usable(const RmChoice *ch, const size_t *code) {
  size_t s;
  for (s = 0; s < ch->n; s++) {
    if (code[s] != s && !rm_alt_usable(ch->p, ch->prog, s, code[s])) {
      return 0;
    }
  }
  return 1;
}

static double rm_choice_cycles(RmChoice *ch, const size_t *code) {
  memcpy(ch->code, code, ch->n * sizeof(size_t));
  ch->mode = 1;
  return rm_choice_weight(ch);
}

static int rm_choice_floor(RmChoice *ch, const size_t *plain) {
  size_t *found;
  double measured;
  double held;
  int kept;
  if (!plain || !rm_choice_usable(ch, plain) ||
      memcmp(ch->code, plain, ch->n * sizeof(size_t)) == 0) {
    return 1;
  }
  found = malloc((ch->n + 1) * sizeof(size_t));
  if (!found) {
    return 0;
  }
  memcpy(found, ch->code, ch->n * sizeof(size_t));
  measured = rm_choice_cycles(ch, found);
  held = rm_choice_cycles(ch, plain);
  kept = measured <= held;
  memcpy(ch->code, kept ? found : plain, ch->n * sizeof(size_t));
  {
    long long v[3];
    v[0] = (long long)measured;
    v[1] = (long long)held;
    v[2] = kept;
    rv_fact(ch->p->mir_report > 0, RV_FACT_INLINE_PROFILE, NULL, NULL, v, 3,
            "riscv-inline with the profile: %.0f cycles against the plain "
            "build's choice at %.0f, %s\n",
            measured / 1024.0, held / 1024.0,
            kept ? "the new choice is kept"
                 : "the plain build's choice stands");
  }
  free(found);
  return 1;
}

int rm_alternatives_choose(RvProgram *p, RmProgram *prog,
                           const size_t *plain) {
  RmChoice ch;
  size_t s;
  int ok = 1;
  if (!rm_alternatives_any(p)) {
    return 1;
  }
  if (rm_choice_init(&ch, p, prog)) {
    ok = rm_choice_search(&ch) && rm_choice_floor(&ch, plain);
    for (s = 0; ok && s < p->fn_count; s++) {
      if (ch.code[s] != s) {
        rm_choice_swap(p, prog, s, ch.code[s]);
      }
    }
  }
  rm_choice_free(&ch);
  if (!ok) {
    return 0;
  }
  for (s = 0; s < p->fn_count; s++) {
    if (p->fns[s].is_alt) {
      rm_choice_drop(p, prog, s);
    }
    p->fns[s].alt = 0;
  }
  if (!rv_reach_again(p)) {
    return 0;
  }
  for (s = 0; s < p->fn_count; s++) {
    if (!p->fns[s].reachable && p->fns[s].label >= 0) {
      rm_choice_drop(p, prog, s);
    }
  }
  return 1;
}
