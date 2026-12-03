#include "codegen/binary/riscv_mir_sel.h"
#include "codegen/binary/riscv_core.h"
#include "codegen/binary/riscv_mir_objective.h"
#include "codegen/binary/riscv_mir_float.h"
#include "codegen/binary/riscv_mir_opt.h"
#include "codegen/binary/riscv_mir_prog.h"
#include "codegen/binary/riscv_facts.h"
#include "codegen/binary/riscv_pgo.h"
#include "codegen/binary/riscv_verify.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RM_DECLINED (-1)
#define RM_TIE_BAND 117

typedef struct {
  RmFunc m;
  RmFrame fr;
  RmSummary sum;
  long cost;
  int64_t local_weight;
  long local_cost;
  int routine;
  int valid;
} RmCandidate;

static const char *const rm_order_names[RM_ORDER_COUNT] = {
    "args-first",         "temps-first",         "args-eager",
    "args-first-thrifty", "temps-first-thrifty", "args-eager-thrifty",
    "args-first-graph",   "temps-first-graph",   "args-eager-graph"};

static const char *rm_always_baseline(const RvProgram *p,
                                      const IRFunction *fn) {
  size_t i;
  if (fn->is_naked) {
    return "naked function";
  }
  if (fn->is_interrupt && (rm_pass_skipped("interrupts") ||
                           fn->parameter_count > 0 ||
                           (fn->return_type_name && fn->return_type_name[0] &&
                            strcmp(fn->return_type_name, "void") != 0))) {
    return "interrupt function";
  }
  for (i = 0; i < fn->instruction_count; i++) {
    IROpcode op = fn->instructions[i].op;
    unsigned writes;
    if (op == IR_OP_ASM_RESULT ||
        (op == IR_OP_INLINE_ASM &&
         (fn->is_interrupt ||
          !rv_asm_block_writes(p, fn->instructions[i].text, &writes)))) {
      return "inline assembly";
    }
  }
  return NULL;
}

static void rm_report(const RvProgram *p, const RvFnInfo *info,
                      const char *lowering, const char *detail) {
  long long optimizing = 0;
  rv_fact(p->mir_report > 0, RV_FACT_LOWER, info->fn->name, detail,
          &optimizing, 1, "riscv-lower %s %s%s%s\n", info->fn->name,
          lowering, detail ? ": " : "", detail ? detail : "");
}

static int rm_decline_with(const RvProgram *p, const RvFnInfo *info,
                           const char *why) {
  rm_report(p, info, "baseline", why);
  return RM_DECLINED;
}

const char *rm_order_name(int k) {
  return k >= 0 && k < RM_ORDER_COUNT ? rm_order_names[k] : "?";
}

static int rm_tied(long x, long y) {
  long gap = x > y ? x - y : y - x;
  return rm_counts_wanted() && rm_objective() == RM_OBJECTIVE_BALANCED &&
         gap <= RM_TIE_BAND;
}

#define RM_SIZE_SLOW_SHIFT 6
#define RM_SIZE_SLOW_PER_BYTE 2

static int rm_size_worth(const RmCandidate *small, const RmCandidate *big) {
  int64_t extra = small->sum.weight - big->sum.weight;
  int64_t saved = (int64_t)big->sum.bytes - small->sum.bytes;
  int64_t bytes = big->sum.bytes > 0 ? big->sum.bytes : 1;
  if (extra <= 0 || big->sum.weight <= 0) {
    return 1;
  }
  return extra * bytes <<
             RM_SIZE_SLOW_SHIFT <=
         big->sum.weight *
             ((RM_SIZE_SLOW_PER_BYTE * saved << RM_SIZE_SLOW_SHIFT) + bytes);
}

static int rm_cheaper(const RmCandidate *a, const RmCandidate *b) {
  if (rm_tied(a->cost, b->cost) &&
      a->local_cost != b->local_cost) {
    return a->local_cost < b->local_cost;
  }
  if (a->cost != b->cost) {
    return a->cost < b->cost;
  }
  return rm_objective() == RM_OBJECTIVE_SIZE && a->sum.weight < b->sum.weight;
}

static long rm_cost(const RmStrategy *st, const RmSummary *sum) {
  switch (st->cost) {
  case RM_COST_BYTES:
  default:
    return rm_objective_cost(sum->bytes, sum->weight);
  }
}

#define RM_LIVE_WORDS (1 << 22)

static int rm_block_count(const RmFunc *m) {
  int count = 1;
  int i;
  for (i = 0; i < m->count; i++) {
    if (m->code[i].kind == RM_LABEL || rm_ends_block(&m->code[i])) {
      count++;
    }
  }
  return count;
}

static int rm_small_enough(const RmFunc *m) {
  double words = ((double)rm_node_count(m) + 63) / 64;
  return words * rm_block_count(m) <= RM_LIVE_WORDS;
}

static int rm_labels_placed(const RmFunc *m) {
  char *placed = calloc((size_t)m->nlabel + 1, 1);
  int i;
  int ok = placed != NULL;
  for (i = 0; ok && i < m->count; i++) {
    if (m->code[i].kind == RM_LABEL) {
      placed[m->code[i].obj] = 1;
    }
  }
  for (i = 0; ok && i < m->count; i++) {
    const RmInst *in = &m->code[i];
    if ((in->kind == RM_JUMP || in->kind == RM_BRANCH) && !placed[in->obj]) {
      ok = 0;
    }
  }
  free(placed);
  return ok;
}

static uint32_t rm_summary_writes(const RmFunc *m) {
  uint32_t writes = 0;
  int i;
  for (i = 0; i < m->count; i++) {
    int regs[40];
    int n = rm_defs(&m->code[i], regs);
    int k;
    for (k = 0; k < n; k++) {
      int c = rm_is_vreg(regs[k]) ? m->color[regs[k] - RM_VREG0] : regs[k];
      if (c >= 0 && c < 32) {
        writes |= 1u << c;
      }
    }
  }
  return writes;
}

static int rm_measure(RvProgram *p, RvFnInfo *info, RmCandidate *c) {
  RiscvEmit e;
  int ok;
  riscv_emit_init(&e, p->xlen);
  riscv_emit_set_extensions(&e, riscv_emit_extensions(p->e));
  ok = rm_emit(p, info, &c->m, &c->fr, &e, 1) && riscv_emit_finalize(&e);
  c->sum.bytes = ok ? (int)e.code_size : 0;
  riscv_emit_free(&e);
  c->sum.writes = rm_summary_writes(&c->m);
  rm_exact_trips(1);
  c->sum.weight = rm_dynamic_weight(&c->m);
  c->local_weight = c->sum.weight;
  if (rm_counts_wanted()) {
    int held = rm_counts_hold(1);
    int measured = rm_profile_active();
    if (measured) {
      rm_profile_pause(1);
    }
    c->local_weight = rm_dynamic_weight(&c->m);
    if (measured) {
      rm_profile_pause(0);
    }
    rm_counts_hold(held);
  }
  rm_exact_trips(0);
  c->sum.stack = c->fr.frame;
  c->sum.leaf = !c->fr.calls;
  return ok;
}

static int64_t rm_entry_weight(const RmFrame *fr, uint32_t written) {
  int64_t store = 2 * rm_core_cost(RISCV_COST_BASE);
  int64_t load = store + 2 * rm_core_cost(RISCV_COST_LOAD);
  uint32_t saved = fr->saved & written & ~(1u << RISCV_RA);
  int64_t total = fr->frame > 0 ? 2 * store : 0;
  int k;
  if (rm_pass_skipped("entry")) {
    return 0;
  }
  for (k = 0; k < 32; k++) {
    total += (int64_t)(((saved >> k) & 1u) + ((fr->fsaved >> k) & 1u)) *
             (store + load);
  }
  return total * 1024;
}

typedef enum { RM_RUN_OK = 0, RM_RUN_DECLINE, RM_RUN_ERROR } RmRun;

static RmRun rm_run_candidate(RvProgram *p, RvFnInfo *info,
                              const RmFunc *base, const RmStrategy *st,
                              RmCandidate *c, char *why, size_t size) {
  int64_t held = 0;
  int64_t extra;
  uint32_t written;
  int floats;
  if (!rm_copy(&c->m, base)) {
    snprintf(why, size, "out of memory copying the machine IR");
    return RM_RUN_DECLINE;
  }
  if ((!st->prepared && !rm_optimize(&c->m, st)) ||
      !rm_isa_select(p, &c->m) || !rm_soft_calls(&c->m) ||
      rm_build_tables(&c->m) < 0 || !rm_place_arms(&c->m)) {
    if (rm_verify_failed()) {
      snprintf(why, size, "%s", rm_verify_reason());
      return RM_RUN_ERROR;
    }
    snprintf(why, size, "out of memory optimizing");
    return RM_RUN_DECLINE;
  }
  floats = rm_float_lower(
      &c->m, p->mir_check,
      (riscv_emit_extensions(p->e) & RISCV_EXT_D) != 0, why, size);
  if (floats <= 0) {
    return floats < 0 ? RM_RUN_ERROR : RM_RUN_DECLINE;
  }
  if (rm_verify_on()) {
    rm_verify_break(&c->m, "imm");
    rm_verify_break(&c->m, "reg");
    rm_verify_break(&c->m, "isa");
    if (!rm_verify(&c->m, "floats", RM_V_DEFS | RM_V_ISA | RM_V_FLOATS)) {
      snprintf(why, size, "%s", rm_verify_reason());
      return RM_RUN_ERROR;
    }
  }
  if (c->m.nvreg - RM_VREG0 > RM_MAX_VREGS) {
    snprintf(why, size, "more than %d virtual registers (%d)", RM_MAX_VREGS,
             c->m.nvreg - RM_VREG0);
    return RM_RUN_DECLINE;
  }
  if (p->mir_report > 1) {
    rm_dump(&c->m, "before allocation", info->fn->name);
  }
  rm_handler_rename(p, &c->m);
  rm_sink_copies(&c->m);
  rm_time_allocation(0);
  if (!rm_allocate(&c->m, st, why, size)) {
    return RM_RUN_DECLINE;
  }
  rm_time_allocation(1);
  if (p->mir_report > 1) {
    rm_dump(&c->m, "after allocation", info->fn->name);
  }
  if (p->mir_check && !rm_check(&c->m, why, size)) {
    return RM_RUN_ERROR;
  }
  if (!rm_verify(&c->m, "allocation",
                 RM_V_DEFS | RM_V_ISA | RM_V_FLOATS | RM_V_COLORS)) {
    snprintf(why, size, "%s", rm_verify_reason());
    return RM_RUN_ERROR;
  }
  written = rm_summary_writes(&c->m);
  if (rm_hold_constants(&c->m, &held) && p->mir_check &&
      !rm_check(&c->m, why, size)) {
    return RM_RUN_ERROR;
  }
  rm_tidy(&c->m);
  rm_schedule_loads(&c->m);
  rm_mark_tail_calls(&c->m);
  rm_handler_prepare(p, &c->m);
  rm_frame_layout(&c->m, &c->fr, p->word);
  rm_frame_choose(p, info, &c->m, &c->fr);
  if (rm_verify_on()) {
    rm_verify_break_frame(&c->fr);
    if (!rm_verify(&c->m, "frame",
                   RM_V_DEFS | RM_V_ISA | RM_V_FLOATS | RM_V_COLORS |
                       RM_V_PLACED) ||
        !rm_verify_frame(&c->m, &c->fr)) {
      snprintf(why, size, "%s", rm_verify_reason());
      return RM_RUN_ERROR;
    }
  }
  if (p->mir_check && !rm_frame_check(&c->m, &c->fr, why, size)) {
    return RM_RUN_ERROR;
  }
  if (!rm_handler_check(p, &c->m, &c->fr, why, size)) {
    return RM_RUN_ERROR;
  }
  if (!rm_measure(p, info, c)) {
    snprintf(why, size, "a candidate could not be emitted");
    return RM_RUN_DECLINE;
  }
  extra = held + rm_entry_weight(&c->fr, written) +
          rm_reentry_weight(&c->m, info->fn->name, c->fr.saved);
  c->routine = rm_routine_predict(p, info, &c->m, &c->fr, c->sum.bytes,
                                  c->sum.weight + extra);
  if (c->routine) {
    extra += rm_routine_weight(&c->fr, written);
  }
  c->sum.weight += extra;
  c->cost = rm_cost(st, &c->sum);
  c->local_cost = rm_objective_cost(c->sum.bytes, c->local_weight + extra);
  c->valid = 1;
  return RM_RUN_OK;
}

static int rm_select_base(RvProgram *p, RvFnInfo *info, RmFunc *base,
                          char *why, size_t size) {
  RmSel *s = rm_sel_create(p, info, base);
  int ok;
  why[0] = '\0';
  if (!s) {
    snprintf(why, size, "out of memory");
    return 0;
  }
  ok = rm_select(s);
  if (ok && !rm_small_enough(base) &&
      (rm_adce(base) < 0 || !rm_renumber(base))) {
    snprintf(why, size, "out of memory trimming the machine IR");
    ok = 0;
  }
  if (!ok) {
    if (!why[0]) {
      snprintf(why, size, "%s", rm_sel_reason(s));
    }
  } else if (!rm_small_enough(base)) {
    snprintf(why, size, "%d virtual registers over %d blocks is too large "
             "to analyze", base->nvreg - RM_VREG0, rm_block_count(base));
    ok = 0;
  } else if (!rm_labels_placed(base)) {
    snprintf(why, size, "a branch targets a label that is never placed");
    ok = 0;
  }
  if (ok && p->mir_report > 0 && p->xlen == 32) {
    char shape[160];
    if (rm_upper_report(s, base, shape, sizeof(shape))) {
      rv_fact(p->mir_report > 0, RV_FACT_UPPER, info->fn->name, shape, NULL,
              0, "riscv-upper %s %s\n", info->fn->name, shape);
    }
  }
  rm_sel_destroy(s);
  return ok;
}

static void rm_report_weights(const RvProgram *p, const RvFnInfo *info,
                              const RmCandidate *all) {
  long long weights[RM_ORDER_COUNT];
  char text[RM_ORDER_COUNT * 24 + 1];
  int at = 0;
  int k;
  if (!rv_fact_wanted(p->mir_report > 0)) {
    return;
  }
  text[0] = '\0';
  for (k = 0; k < RM_ORDER_COUNT; k++) {
    weights[k] = all[k].valid ? (long long)all[k].sum.weight : -1LL;
    at += snprintf(text + at, sizeof(text) - (size_t)at, " %lld", weights[k]);
  }
  rv_fact(p->mir_report > 0, RV_FACT_WEIGHTS, info->fn->name, NULL, weights,
          RM_ORDER_COUNT, "riscv-weights %s%s\n", info->fn->name, text);
}

static uint32_t rm_writes_deep(const RvProgram *p, const RmFunc *m) {
  uint32_t writes = 0;
  int i;
  for (i = 0; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    const RvFnInfo *callee = NULL;
    int regs[40];
    int n;
    int k;
    if (in->kind == RM_ENTRY) {
      continue;
    }
    if (in->kind == RM_CALL && in->rs1 == RM_NONE && in->sym &&
        !(in->flags & (RM_F_ASM | RM_F_ROUTINE))) {
      callee = rv_find_fn(p, in->sym);
    }
    if (callee && callee->mir_done) {
      writes |= (callee->mir_writes_real & rm_caller_saved_mask()) |
                (1u << RISCV_RA);
      continue;
    }
    n = rm_defs(in, regs);
    for (k = 0; k < n; k++) {
      int c = rm_is_vreg(regs[k]) ? m->color[regs[k] - RM_VREG0] : regs[k];
      if (c >= 0 && c < 32) {
        writes |= 1u << c;
      }
    }
  }
  return writes;
}

static int rm_never_returns(const RmFunc *m) {
  int i;
  for (i = 0; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    if (in->kind == RM_RET ||
        (in->kind == RM_CALL && (in->flags & RM_F_TAIL)) ||
        (in->kind == RM_OP && in->op == RISCV_OP_JALR)) {
      return 0;
    }
  }
  return m->count > 0;
}

static void rm_report_shape(const RvProgram *p, const RvFnInfo *info,
                            const RmCandidate *c, int winner) {
  int known;
  int unknown;
  int calls = 0;
  int saved = 0;
  int i;
  if (!rv_fact_wanted(p->mir_report > 0)) {
    return;
  }
  rm_loop_census(&c->m, &known, &unknown);
  for (i = 0; i < c->m.count; i++) {
    calls += c->m.code[i].kind == RM_CALL;
  }
  for (i = 0; i < 32; i++) {
    saved += (int)(((c->fr.saved & ~(1u << RISCV_RA)) >> i) & 1u) +
             (int)((c->fr.fsaved >> i) & 1u);
  }
  {
    long long shape[9];
    shape[0] = winner;
    shape[1] = known;
    shape[2] = unknown;
    shape[3] = calls;
    shape[4] = saved;
    shape[5] = c->fr.frame;
    shape[6] = (long long)c->sum.weight;
    shape[7] = (long long)c->fr.saved;
    shape[8] = (long long)c->fr.fsaved;
    rv_fact(p->mir_report > 0, RV_FACT_SHAPE, info->fn->name, NULL, shape, 9,
            "riscv-shape %s winner=%d known=%d unknown=%d calls=%d saved=%d "
            "frame=%d weight=%lld\n",
            info->fn->name, winner, known, unknown, calls, saved, c->fr.frame,
            (long long)c->sum.weight);
  }
  {
    long long fields = c->m.fields;
    rv_fact(p->mir_report > 0, RV_FACT_FIELD, info->fn->name, NULL, &fields,
            1, "riscv-field %s rewritten=%d\n", info->fn->name, c->m.fields);
  }
  if (!p->mir_dry) {
    long long chosen = winner;
    rv_fact(p->mir_report > 0, RV_FACT_FINAL, info->fn->name, NULL, &chosen,
            1, "riscv-final %s %s %d\n", info->fn->name, info->fn->name,
            winner);
  }
}

static int rm_commit(RvProgram *p, RvFnInfo *info, RmCandidate *best,
                     int winner, const RmCandidate *all) {
  char detail[400];
  int k;
  int at = 0;
  int stopped = best->m.exhausted;
  info->mir_noreturn = rm_never_returns(&best->m) && !info->fn->is_interrupt;
  info->mir_writes_real = rm_writes_deep(p, &best->m);
  rm_report_shape(p, info, best, winner);
  info->mir_weight = best->sum.weight;
  if (!(p->mir_dry ? rm_program_stash(p, info, &best->m, &best->fr, winner)
                   : rm_emit(p, info, &best->m, &best->fr, p->e, 0))) {
    return 0;
  }
  info->mir_done = 1;
  info->mir_bytes = best->sum.bytes;
  info->mir_writes = best->sum.writes;
  info->mir_stack = best->sum.stack;
  info->mir_leaf = best->sum.leaf;
  at += snprintf(detail, sizeof(detail), "%d bytes, %s", best->sum.bytes,
                 rm_order_names[winner]);
  if (stopped) {
    at += snprintf(detail + at, sizeof(detail) - (size_t)at,
                   " pass-budget-reached");
  }
  for (k = 0; k < RM_ORDER_COUNT && at < (int)sizeof(detail) - 24; k++) {
    at += snprintf(detail + at, sizeof(detail) - (size_t)at, " %s=%d",
                   rm_order_names[k], all[k].valid ? all[k].sum.bytes : -1);
  }
  {
    long long bytes[RM_ORDER_COUNT + 3];
    bytes[0] = 1;
    bytes[1] = winner;
    bytes[2] = stopped;
    for (k = 0; k < RM_ORDER_COUNT; k++) {
      bytes[k + 3] = all[k].valid ? all[k].sum.bytes : -1;
    }
    rv_fact(p->mir_report > 0, RV_FACT_LOWER, info->fn->name, detail, bytes,
            RM_ORDER_COUNT + 3, "riscv-lower %s %s%s%s\n", info->fn->name,
            "optimizing", ": ", detail);
  }
  rm_report_weights(p, info, all);
  if (p->mir_dry && best->routine) {
    rv_fact(p->mir_report > 0, RV_FACT_ROUTINE_EXPECTED, info->fn->name, NULL,
            NULL, 0, "riscv-routine %s is expected to enter it\n",
            info->fn->name);
  }
  return 1;
}

static int rm_order_named(const char *text, size_t n) {
  int k;
  if (n > 0 && text[0] >= '0' && text[0] <= '9') {
    return atoi(text);
  }
  for (k = 0; k < RM_ORDER_COUNT; k++) {
    if (strlen(rm_order_names[k]) == n &&
        strncmp(rm_order_names[k], text, n) == 0) {
      return k;
    }
  }
  return -1;
}

static int rm_forced_order(const char *list, const char *name) {
  size_t len = strlen(name);
  int all = -1;
  while (list && *list) {
    const char *end = strchr(list, ',');
    const char *eq = strchr(list, '=');
    size_t n = end ? (size_t)(end - list) : strlen(list);
    if (eq && eq < list + n) {
      if ((size_t)(eq - list) == len && strncmp(list, name, len) == 0) {
        return rm_order_named(eq + 1, n - len - 1);
      }
    } else if (all < 0) {
      all = rm_order_named(list, n);
    }
    list = end ? end + 1 : NULL;
  }
  return all;
}

static int rm_forced_candidate(const RmCandidate *cands, int best,
                               const char *name) {
  int k = rm_forced_order(getenv("METTLE_RISCV_CANDIDATE"), name);
  return k >= 0 && k < RM_ORDER_COUNT && cands[k].valid ? k : best;
}

static void rm_strategy(RmStrategy *st, int k) {
  memset(st, 0, sizeof(*st));
  st->order = (RmColorOrder)(k % RM_ORDER_THRIFTY);
  st->thrifty = k / RM_ORDER_THRIFTY == 1;
  st->graph = k / RM_ORDER_THRIFTY == 2;
  st->cost = RM_COST_BYTES;
}

static int rm_plain_candidate(const RvProgram *p, const RvFnInfo *info,
                              const RmCandidate *cands, int best) {
  RmProgram *prog = rm_program(p);
  int w;
  if (best < 0 || !p->mir_dry || !prog || !prog->plain_winner) {
    return best;
  }
  w = prog->plain_winner[info - p->fns];
  if (w < 0 || w >= RM_ORDER_COUNT || !cands[w].valid ||
      w / RM_ORDER_THRIFTY == best / RM_ORDER_THRIFTY) {
    return best;
  }
  {
    long long pair[2];
    pair[0] = w;
    pair[1] = best;
    rv_fact(p->mir_report > 0, RV_FACT_CANDIDATE, info->fn->name, NULL, pair,
            2,
            "riscv-candidate %s keeps the plain build's %s; the profile "
            "would take %s\n",
            info->fn->name, rm_order_names[w], rm_order_names[best]);
  }
  return w;
}

static RmRun rm_short_variant(RvProgram *p, RvFnInfo *info,
                              const RmFunc *source, const RmStrategy *st,
                              RmCandidate *plain, RmRun plain_run, char *why,
                              size_t size) {
  RmStrategy biased = *st;
  RmCandidate alt;
  RmRun run;
  biased.ext = riscv_emit_extensions(p->e);
  if (!(biased.ext & RISCV_EXT_C) || rm_pass_skipped("short-colouring")) {
    return plain_run;
  }
  memset(&alt, 0, sizeof(alt));
  run = rm_run_candidate(p, info, source, &biased, &alt, why, size);
  if (run == RM_RUN_ERROR) {
    rm_free(&alt.m);
    return run;
  }
  if (run == RM_RUN_OK &&
      (plain_run != RM_RUN_OK ||
       (rm_cheaper(&alt, plain) && rm_size_worth(&alt, plain)))) {
    rm_free(&plain->m);
    *plain = alt;
    return run;
  }
  rm_free(&alt.m);
  return plain_run;
}

static int rm_lower_candidates(RvProgram *p, RvFnInfo *info,
                               const RmFunc *base) {
  RmCandidate cands[RM_ORDER_COUNT];
  RmFunc prepared[3];
  int ready[3] = {0, 0, 0};
  char why[192];
  int best = -1;
  int k;
  int n;
  int first = rm_graph_forced() ? RM_ORDER_GRAPH : 0;
  int result = RM_DECLINED;
  int objective = rm_objective();
  rm_set_objective(riscv_pgo_objective(info->fn->name, objective));
  memset(cands, 0, sizeof(cands));
  memset(prepared, 0, sizeof(prepared));
  why[0] = '\0';
  rv_facts_drop(info->fn->name);
  for (n = 0; n < RM_ORDER_COUNT; n++) {
    RmStrategy st;
    RmRun run;
    const RmFunc *source;
    k = (n + first) % RM_ORDER_COUNT;
    rm_strategy(&st, k);
    rv_facts_scope(info->fn->name, k / RM_ORDER_THRIFTY);
    source = first && !st.graph && best >= 0
                 ? NULL
                 : rm_prepare(base, &st, prepared, ready);
    if (!source) {
      rv_facts_scope(NULL, -1);
      if (rm_verify_failed()) {
        riscv_fail(p->e, "%s", rm_verify_reason());
        result = 0;
        break;
      }
      continue;
    }
    rv_facts_scope(info->fn->name, 100 + k);
    run = rm_run_candidate(p, info, source, &st, &cands[k], why, sizeof(why));
    rv_facts_scope(NULL, -1);
    if (rm_verify_failed()) {
      riscv_fail(p->e, "%s", rm_verify_reason());
      result = 0;
      break;
    }
    if (run == RM_RUN_ERROR) {
      riscv_fail(p->e, "'%s': the allocation check failed: %s",
                 info->fn->name, why);
      result = 0;
      break;
    }
    if (run != RM_RUN_ERROR && rm_objective() == RM_OBJECTIVE_SIZE &&
        k % RM_ORDER_THRIFTY == RM_ORDER_ARGS_FIRST) {
      run = rm_short_variant(p, info, source, &st, &cands[k], run, why,
                             sizeof(why));
      if (rm_verify_failed()) {
        riscv_fail(p->e, "%s", rm_verify_reason());
        result = 0;
        break;
      }
      if (run == RM_RUN_ERROR) {
        riscv_fail(p->e, "'%s': the allocation check failed: %s",
                   info->fn->name, why);
        result = 0;
        break;
      }
    }
    if (run == RM_RUN_OK && (best < 0 || rm_cheaper(&cands[k], &cands[best]))) {
      best = k;
    }
  }
  best = rm_forced_candidate(cands, rm_plain_candidate(p, info, cands, best),
                             info->fn->name);
  if (result != 0 && best >= 0) {
    result = rm_commit(p, info, &cands[best], best, cands);
  } else if (result != 0) {
    result = rm_decline_with(p, info, why);
  }
  rm_set_objective(objective);
  for (k = 0; k < RM_ORDER_COUNT; k++) {
    rm_free(&cands[k].m);
  }
  rm_free(&prepared[0]);
  rm_free(&prepared[1]);
  rm_free(&prepared[2]);
  return result;
}

static int rm_wants_fixed(const RmFunc *base) {
  RmFunc probe;
  RmStrategy st;
  int used = 0;
  if (!base->args.known || !rm_copy(&probe, base)) {
    return 0;
  }
  rm_strategy(&st, 0);
  if (rm_optimize(&probe, &st)) {
    used = probe.args.used;
  }
  rm_free(&probe);
  return used;
}

static int rm_select_fixed(RvProgram *p, RvFnInfo *info, RmFunc *base,
                           char *why, size_t size) {
  int ok;
  int xlen = base->xlen;
  int handler = base->handler;
  int once = base->once;
  uint32_t handler_free = base->handler_free;
  rm_free(base);
  if (!rm_init(base)) {
    snprintf(why, size, "out of memory");
    return 0;
  }
  base->xlen = xlen;
  base->handler = handler;
  base->once = once;
  base->handler_free = handler_free;
  rm_force_fixed_args(1);
  ok = rm_select_base(p, info, base, why, size);
  rm_force_fixed_args(0);
  return ok;
}

int rv_mir_lower_function(RvProgram *p, RvFnInfo *info) {
  const char *always = rm_always_baseline(p, info->fn);
  char why[192];
  RmFunc base;
  int result = rm_program_replay(p, info);
  if (result != RM_NOT_PREPARED) {
    return result;
  }
  if (p->mir_baseline) {
    return p->mir_report > 0 ? rm_decline_with(p, info, "METTLE_RISCV_BASELINE")
                             : RM_DECLINED;
  }
  if (always) {
    return rm_decline_with(p, info, always);
  }
  if (!rm_init(&base)) {
    return rm_decline_with(p, info, "out of memory");
  }
  base.xlen = p->xlen;
  base.handler = info->fn->is_interrupt;
  base.once = strcmp(info->fn->name, "main") == 0 ||
              strcmp(info->fn->name, "_start") == 0;
  base.handler_free = base.handler ? p->handler_free : 0;
  rm_verify_function(info->fn->name);
  if (!rm_select_base(p, info, &base, why, sizeof(why)) ||
      (rm_wants_fixed(&base) && !rm_select_fixed(p, info, &base, why,
                                                  sizeof(why)))) {
    rm_free(&base);
    if (rm_verify_failed()) {
      riscv_fail(p->e, "%s", rm_verify_reason());
      return 0;
    }
    return rm_decline_with(p, info, why);
  }
  if (rm_verify_on()) {
    if (!rm_verify(&base, "selection", 0)) {
      riscv_fail(p->e, "%s", rm_verify_reason());
      rm_free(&base);
      return 0;
    }
  }
  rm_profile_begin(p, info, &base);
  result = rm_lower_candidates(p, info, &base);
  rm_profile_end();
  rm_free(&base);
  return result;
}
