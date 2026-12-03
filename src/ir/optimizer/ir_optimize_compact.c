#include "ir_optimize_internal.h"
#include "codegen/binary/riscv_profile.h"
#include "../ir_pgo.h"

#include <stdlib.h>
#include <string.h>

#define IR_COMPACT_CALL_COST 8
#define IR_COMPACT_AGGREGATE_COST 16
#define IR_COMPACT_DEPTH_CAP 3
#define IR_COMPACT_HEAT_CAP ((unsigned long long)1 << 24)
#define IR_COMPACT_ROOT_HEAT 1
#define IR_COMPACT_SWEEPS 8
#define IR_COMPACT_FLOOR_SIZE 512
#define IR_COMPACT_FLOOR_WEIGHT 8192

typedef struct {
  size_t to;
  unsigned long long weight;
} IRCompactEdge;

typedef struct {
  const IRProgram *program;
  size_t count;
  size_t *sites;
  unsigned char *taken;
  unsigned long long size;
  unsigned long long weight;
  size_t *slot;
  size_t slots;
  IRCompactEdge *edges;
  size_t edge_count;
  size_t edge_cap;
  size_t *first;
  size_t *rank;
  size_t *order;
  size_t reached;
  unsigned long long *local;
  unsigned long long *body;
  unsigned long long *heat;
  unsigned long long *next;
  unsigned char *cyclic;
} IRCompactPlan;

static MTLC_THREAD_LOCAL IRCompactPlan g_compact_plan = {0};
static MTLC_THREAD_LOCAL int g_compact_open = 0;
static MTLC_THREAD_LOCAL int g_compact_alternatives = 0;

static int ir_compact_skipped(const char *name) {
  const char *list = getenv("METTLE_RISCV_SKIP");
  size_t n = strlen(name);
  const char *at = list ? strstr(list, name) : NULL;
  while (at) {
    if ((at == list || at[-1] == ',') && (at[n] == '\0' || at[n] == ',')) {
      return 1;
    }
    at = strstr(at + 1, name);
  }
  return 0;
}

int ir_compact_step_skipped(const char *name) {
  return ir_compact_skipped(name);
}

static int ir_compact_switched_off(void) {
  return ir_compact_skipped("inlining");
}

static int ir_compact_counts(IROpcode op) {
  return op != IR_OP_NOP && op != IR_OP_LABEL && op != IR_OP_DECLARE_LOCAL &&
         op != IR_OP_JUMP && op != IR_OP_ASSIGN && op != IR_OP_CAST;
}

static unsigned long long ir_compact_depth_weight(int depth) {
  unsigned long long w = 1;
  int k;
  if (depth > IR_COMPACT_DEPTH_CAP) {
    depth = IR_COMPACT_DEPTH_CAP;
  }
  for (k = 0; k < depth; k++) {
    w *= 8;
  }
  return w;
}

static size_t ir_compact_hash(const char *name) {
  size_t h = 1469598103u;
  while (*name) {
    h = (h ^ (unsigned char)*name++) * 16777619u;
  }
  return h;
}

static size_t ir_compact_index(const IRCompactPlan *plan, const char *name) {
  size_t at;
  if (!name || plan->slots == 0) {
    return plan->count;
  }
  at = ir_compact_hash(name) % plan->slots;
  while (plan->slot[at] != 0) {
    const IRFunction *f = plan->program->functions[plan->slot[at] - 1];
    if (strcmp(f->name, name) == 0) {
      return plan->slot[at] - 1;
    }
    at = (at + 1) % plan->slots;
  }
  return plan->count;
}

static void ir_compact_enter(IRCompactPlan *plan, size_t index) {
  const IRFunction *f = plan->program->functions[index];
  size_t at;
  if (!f || !f->name) {
    return;
  }
  at = ir_compact_hash(f->name) % plan->slots;
  while (plan->slot[at] != 0) {
    at = (at + 1) % plan->slots;
  }
  plan->slot[at] = index + 1;
}

static void ir_compact_note_operand(IRCompactPlan *plan, const IROperand *op) {
  size_t at;
  if (!op || op->kind != IR_OPERAND_SYMBOL || !op->name) {
    return;
  }
  at = ir_compact_index(plan, op->name);
  if (at < plan->count) {
    plan->taken[at] = 1;
  }
}

static int ir_compact_edge(IRCompactPlan *plan, size_t to,
                           unsigned long long weight) {
  if (plan->edge_count == plan->edge_cap) {
    size_t cap = plan->edge_cap * 2 + 64;
    IRCompactEdge *grown = realloc(plan->edges, cap * sizeof(*grown));
    if (!grown) {
      return 0;
    }
    plan->edges = grown;
    plan->edge_cap = cap;
  }
  plan->edges[plan->edge_count].to = to;
  plan->edges[plan->edge_count].weight = weight;
  plan->edge_count++;
  return 1;
}

static int ir_compact_scan(IRCompactPlan *plan, size_t index) {
  const IRFunction *function = plan->program->functions[index];
  char *depth = ir_build_in_loop_bitmap(function);
  int ok = 1;
  size_t i;
  size_t k;
  for (i = 0; i < function->instruction_count; i++) {
    const IRInstruction *in = &function->instructions[i];
    unsigned long long w =
        ir_compact_depth_weight(depth ? (unsigned char)depth[i] : 0);
    if (ir_compact_counts(in->op)) {
      plan->body[index]++;
      plan->local[index] += w;
    }
    if (in->op == IR_OP_CALL && in->text) {
      size_t at = ir_compact_index(plan, in->text);
      if (at < plan->count) {
        plan->sites[at]++;
        ok = ok && ir_compact_edge(plan, at, w);
      }
    }
    ir_compact_note_operand(plan, &in->lhs);
    ir_compact_note_operand(plan, &in->rhs);
    for (k = 0; k < in->argument_count; k++) {
      ir_compact_note_operand(plan, &in->arguments[k]);
    }
  }
  free(depth);
  return ok;
}

static int ir_compact_scanned(const IRCompactPlan *plan, size_t index) {
  const IRFunction *f = plan->program->functions[index];
  return f && !f->rewrite_role;
}

static int ir_compact_is_root(const IRCompactPlan *plan, size_t index) {
  const IRFunction *f = plan->program->functions[index];
  return ir_compact_scanned(plan, index) &&
         (plan->sites[index] == 0 || plan->taken[index] || f->is_exported ||
          (f->name && strcmp(f->name, "main") == 0));
}

static void ir_compact_visit(IRCompactPlan *plan, size_t root, size_t *stack,
                             size_t *cursor) {
  size_t depth = 0;
  if (plan->rank[root] != plan->count) {
    return;
  }
  plan->rank[root] = plan->count + 1;
  stack[depth] = root;
  cursor[root] = plan->first[root];
  depth++;
  while (depth > 0) {
    size_t f = stack[depth - 1];
    if (cursor[f] < plan->first[f + 1]) {
      size_t to = plan->edges[cursor[f]++].to;
      if (plan->rank[to] == plan->count) {
        plan->rank[to] = plan->count + 1;
        cursor[to] = plan->first[to];
        stack[depth++] = to;
      }
    } else {
      plan->order[plan->reached++] = f;
      depth--;
    }
  }
}

static int ir_compact_order(IRCompactPlan *plan) {
  size_t *stack = malloc((plan->count + 1) * sizeof(size_t));
  size_t *cursor = malloc((plan->count + 1) * sizeof(size_t));
  size_t i;
  if (!stack || !cursor) {
    free(stack);
    free(cursor);
    return 0;
  }
  for (i = 0; i < plan->count; i++) {
    plan->rank[i] = plan->count;
  }
  for (i = 0; i < plan->count; i++) {
    if (ir_compact_is_root(plan, i)) {
      ir_compact_visit(plan, i, stack, cursor);
    }
  }
  for (i = 0; i < plan->reached / 2; i++) {
    size_t other = plan->reached - 1 - i;
    size_t held = plan->order[i];
    plan->order[i] = plan->order[other];
    plan->order[other] = held;
  }
  for (i = 0; i < plan->reached; i++) {
    plan->rank[plan->order[i]] = i;
  }
  free(stack);
  free(cursor);
  return 1;
}

static unsigned long long ir_compact_capped(unsigned long long heat) {
  return heat > IR_COMPACT_HEAT_CAP ? IR_COMPACT_HEAT_CAP : heat;
}

static int ir_compact_sweep(IRCompactPlan *plan) {
  int changed = 0;
  size_t r;
  size_t e;
  for (r = 0; r < plan->reached; r++) {
    size_t f = plan->order[r];
    plan->next[f] = ir_compact_is_root(plan, f) ? IR_COMPACT_ROOT_HEAT : 0;
  }
  for (r = 0; r < plan->reached; r++) {
    size_t f = plan->order[r];
    for (e = plan->first[f]; e < plan->first[f + 1]; e++) {
      size_t to = plan->edges[e].to;
      if (plan->rank[to] <= r) {
        plan->next[to] = ir_compact_capped(
            plan->next[to] + plan->heat[f] * plan->edges[e].weight);
      }
    }
  }
  for (r = 0; r < plan->reached; r++) {
    size_t f = plan->order[r];
    changed |= plan->heat[f] != plan->next[f];
    plan->heat[f] = plan->next[f];
    for (e = plan->first[f]; e < plan->first[f + 1]; e++) {
      size_t to = plan->edges[e].to;
      if (plan->rank[to] > r) {
        plan->next[to] = ir_compact_capped(
            plan->next[to] + plan->heat[f] * plan->edges[e].weight);
      }
    }
  }
  return changed;
}

static void ir_compact_profiled_heat(IRCompactPlan *plan) {
  size_t r;
  if (!riscv_profile_wanted() || ir_compact_skipped("profile")) {
    return;
  }
  for (r = 0; r < plan->reached; r++) {
    size_t f = plan->order[r];
    const IRFunction *fn = plan->program->functions[f];
    long long calls = fn ? riscv_profile_calls(fn->name) : -1;
    if (calls > 0) {
      plan->heat[f] = ir_compact_capped((unsigned long long)calls *
                                        IR_COMPACT_ROOT_HEAT);
    }
  }
}

static void ir_compact_heat(IRCompactPlan *plan) {
  int flat = ir_compact_skipped("heat");
  int sweep;
  size_t r;
  plan->size = IR_COMPACT_FLOOR_SIZE;
  plan->weight = IR_COMPACT_FLOOR_WEIGHT;
  for (sweep = 0;
       !flat && sweep < IR_COMPACT_SWEEPS && ir_compact_sweep(plan);
       sweep++) {
  }
  ir_compact_profiled_heat(plan);
  for (r = 0; r < plan->reached; r++) {
    size_t f = plan->order[r];
    if (flat) {
      plan->heat[f] = IR_COMPACT_ROOT_HEAT;
    }
    plan->size += plan->body[f];
    plan->weight += plan->heat[f] * plan->local[f];
  }
}

static void ir_compact_release(IRCompactPlan *plan) {
  free(plan->sites);
  free(plan->taken);
  free(plan->slot);
  free(plan->edges);
  free(plan->first);
  free(plan->rank);
  free(plan->order);
  free(plan->local);
  free(plan->body);
  free(plan->heat);
  free(plan->next);
  free(plan->cyclic);
  memset(plan, 0, sizeof(*plan));
}

static int ir_compact_reserve(IRCompactPlan *plan, size_t count) {
  plan->sites = calloc(count + 1, sizeof(size_t));
  plan->taken = calloc(count + 1, 1);
  plan->slot = calloc(count * 2 + 1, sizeof(size_t));
  plan->first = calloc(count + 2, sizeof(size_t));
  plan->rank = calloc(count + 1, sizeof(size_t));
  plan->order = calloc(count + 1, sizeof(size_t));
  plan->local = calloc(count + 1, sizeof(unsigned long long));
  plan->body = calloc(count + 1, sizeof(unsigned long long));
  plan->heat = calloc(count + 1, sizeof(unsigned long long));
  plan->next = calloc(count + 1, sizeof(unsigned long long));
  return plan->sites && plan->taken && plan->slot && plan->first &&
         plan->rank && plan->order && plan->local && plan->body &&
         plan->heat && plan->next;
}

void ir_compact_inline_begin(const IRProgram *program) {
  IRCompactPlan *plan = &g_compact_plan;
  int ok = 1;
  size_t i;
  ir_compact_release(plan);
  if (!program || !ir_optimize_compact_target() ||
      ir_compact_switched_off()) {
    return;
  }
  if (!ir_compact_reserve(plan, program->function_count)) {
    ir_compact_release(plan);
    return;
  }
  plan->program = program;
  plan->count = program->function_count;
  plan->slots = program->function_count * 2 + 1;
  for (i = 0; i < program->function_count; i++) {
    ir_compact_enter(plan, i);
  }
  for (i = 0; i < program->function_count; i++) {
    plan->first[i] = plan->edge_count;
    if (ir_compact_scanned(plan, i)) {
      ok = ir_compact_scan(plan, i) && ok;
    }
  }
  plan->first[plan->count] = plan->edge_count;
  if (!ok || !ir_compact_order(plan)) {
    ir_compact_release(plan);
    return;
  }
  ir_compact_heat(plan);
}

static size_t ir_compact_body(const IRFunction *callee) {
  size_t n = 0;
  size_t i;
  for (i = 0; i < callee->instruction_count; i++) {
    IROpcode op = callee->instructions[i].op;
    n += ir_optimize_compact_target() > 1
             ? op != IR_OP_NOP && op != IR_OP_LABEL && op != IR_OP_DECLARE_LOCAL
             : ir_compact_counts(op);
  }
  return n;
}

static int ir_compact_type_is_plain(const char *type) {
  static const char *const PLAIN[] = {
      "int8",  "int16",  "int32",  "int64",   "uint8",   "uint16", "uint32",
      "uint64", "bool",  "char",   "float32", "float64", "cstring", "void",
      "usize", "isize",  "int",    "uint",    "float",   "double", "rawptr"};
  size_t n = type ? strlen(type) : 0;
  size_t i;
  if (n == 0 || type[n - 1] == '*' || strcmp(type, "string") == 0 ||
      strncmp(type, "fn(", 3) == 0 ||
      (n > 2 && type[n - 1] == ']' && type[n - 2] == '[')) {
    return 1;
  }
  for (i = 0; i < sizeof(PLAIN) / sizeof(PLAIN[0]); i++) {
    if (strcmp(type, PLAIN[i]) == 0) {
      return 1;
    }
  }
  return 0;
}

static size_t ir_compact_aggregates(const IRFunction *callee) {
  size_t count = 0;
  size_t i;
  for (i = 0; i < callee->parameter_count; i++) {
    if (callee->parameter_types &&
        !ir_compact_type_is_plain(callee->parameter_types[i])) {
      count++;
    }
  }
  return count + !ir_compact_type_is_plain(callee->return_type_name);
}

static int ir_compact_is_local(const IRFunction *caller, const char *name) {
  size_t i;
  for (i = 0; name && i < caller->instruction_count; i++) {
    const IRInstruction *in = &caller->instructions[i];
    if (in->op == IR_OP_DECLARE_LOCAL && in->dest.name &&
        strcmp(in->dest.name, name) == 0) {
      return 1;
    }
  }
  return 0;
}

static int ir_compact_frees_local(const IRFunction *caller,
                                  const IRInstruction *call) {
  size_t k;
  size_t i;
  for (k = 0; k < call->argument_count; k++) {
    const IROperand *arg = &call->arguments[k];
    if (arg->kind != IR_OPERAND_TEMP || !arg->name) {
      continue;
    }
    for (i = 0; i < caller->instruction_count; i++) {
      const IRInstruction *in = &caller->instructions[i];
      if (in->op == IR_OP_ADDRESS_OF && in->dest.kind == IR_OPERAND_TEMP &&
          in->dest.name && strcmp(in->dest.name, arg->name) == 0 &&
          in->lhs.kind == IR_OPERAND_SYMBOL &&
          ir_compact_is_local(caller, in->lhs.name)) {
        return 1;
      }
    }
  }
  return 0;
}

static unsigned long long ir_compact_site_heat(const IRCompactPlan *plan,
                                               const IRFunction *caller) {
  size_t at = ir_compact_index(plan, caller->name);
  return at < plan->count && plan->heat[at] > 0 ? plan->heat[at]
                                                : IR_COMPACT_ROOT_HEAT;
}

static int ir_compact_product_exceeds(unsigned long long a,
                                      unsigned long long b,
                                      unsigned long long c,
                                      unsigned long long d) {
  unsigned long long left[2];
  unsigned long long right[2];
  unsigned long long *out = left;
  unsigned long long x = a;
  unsigned long long y = b;
  int k;
  for (k = 0; k < 2; k++) {
    unsigned long long xl = x & 0xffffffffu;
    unsigned long long xh = x >> 32;
    unsigned long long yl = y & 0xffffffffu;
    unsigned long long yh = y >> 32;
    unsigned long long mid = xh * yl + ((xl * yl) >> 32);
    unsigned long long low = xl * yh + (mid & 0xffffffffu);
    out[0] = xh * yh + (mid >> 32) + (low >> 32);
    out[1] = (low << 32) | ((xl * yl) & 0xffffffffu);
    out = right;
    x = c;
    y = d;
  }
  return left[0] != right[0] ? left[0] > right[0] : left[1] > right[1];
}

int ir_compact_plain(const IRFunction *f) {
  size_t i;
  if (f->is_naked || f->is_interrupt) {
    return 0;
  }
  for (i = 0; i < f->instruction_count; i++) {
    IROpcode op = f->instructions[i].op;
    if (op == IR_OP_INLINE_ASM || op == IR_OP_ASM_RESULT) {
      return 0;
    }
  }
  return 1;
}

int ir_compact_inline_declines(const IRProgram *program,
                               const IRFunction *caller,
                               const IRInstruction *call,
                               const IRFunction *callee, int depth) {
  const IRCompactPlan *plan = &g_compact_plan;
  size_t aggregates;
  size_t body;
  size_t overhead;
  size_t at;
  unsigned long long gain;
  if (ir_optimize_compact_target() && g_compact_open) {
    size_t at = plan->cyclic && plan->program == program
                    ? ir_compact_index(plan, callee->name)
                    : plan->count;
    return !ir_compact_plain(caller) || !ir_compact_plain(callee) ||
           at >= plan->count || plan->cyclic[at];
  }
  if (!ir_optimize_compact_target() || plan->program != program ||
      callee->is_inline) {
    return 0;
  }
  if (!ir_compact_plain(caller) ||
      !ir_compact_plain(callee)) {
    return 1;
  }
  body = ir_compact_body(callee);
  aggregates = ir_compact_aggregates(callee);
  overhead = 3 + call->argument_count + IR_COMPACT_AGGREGATE_COST * aggregates;
  if (body <= overhead) {
    return 0;
  }
  at = ir_compact_index(plan, callee->name);
  if (at < plan->count && plan->sites[at] <= 1 && !plan->taken[at] &&
      !callee->is_exported) {
    return 0;
  }
  if (ir_optimize_compact_target() > 1) {
    return 1;
  }
  if (ir_compact_frees_local(caller, call)) {
    return 0;
  }
  gain = (IR_COMPACT_CALL_COST + IR_COMPACT_AGGREGATE_COST * aggregates) *
         ir_compact_depth_weight(depth) * ir_compact_site_heat(plan, caller);
  return !ir_compact_product_exceeds(gain, plan->size, body - overhead,
                                     plan->weight);
}

static int ir_compact_returns(const IRCompactPlan *plan, size_t f,
                              unsigned char *seen, size_t *stack) {
  size_t depth = 0;
  size_t e;
  memset(seen, 0, plan->count + 1);
  for (e = plan->first[f]; e < plan->first[f + 1]; e++) {
    if (!seen[plan->edges[e].to]) {
      seen[plan->edges[e].to] = 1;
      stack[depth++] = plan->edges[e].to;
    }
  }
  while (depth > 0) {
    size_t g = stack[--depth];
    if (g == f) {
      return 1;
    }
    for (e = plan->first[g]; e < plan->first[g + 1]; e++) {
      if (!seen[plan->edges[e].to]) {
        seen[plan->edges[e].to] = 1;
        stack[depth++] = plan->edges[e].to;
      }
    }
  }
  return 0;
}

static void ir_compact_find_cycles(IRCompactPlan *plan) {
  unsigned char *seen = malloc(plan->count + 1);
  size_t *stack = malloc((plan->count + 1) * sizeof(size_t));
  size_t f;
  free(plan->cyclic);
  plan->cyclic = seen && stack ? calloc(plan->count + 1, 1) : NULL;
  for (f = 0; plan->cyclic && f < plan->count; f++) {
    plan->cyclic[f] = (unsigned char)ir_compact_returns(plan, f, seen, stack);
  }
  free(seen);
  free(stack);
}

void ir_compact_inline_open(int open) {
  g_compact_open = open;
  if (open && g_compact_plan.program && g_compact_plan.edges) {
    ir_compact_find_cycles(&g_compact_plan);
  }
}

void ir_compact_set_alternatives(int wanted) {
  g_compact_alternatives = wanted;
}

int ir_compact_alternatives_wanted(void) {
  return g_compact_alternatives && ir_optimize_compact_target() == 1 &&
         !ir_compact_switched_off() &&
         !ir_compact_skipped("alternatives") &&
         (!ir_pgo_enabled() || ir_pgo_from_file());
}

int ir_compact_cyclic(const IRProgram *program, const IRFunction *f) {
  const IRCompactPlan *plan = &g_compact_plan;
  size_t at;
  if (!plan->cyclic || plan->program != program || !f || !f->name) {
    return 0;
  }
  at = ir_compact_index(plan, f->name);
  return at < plan->count && plan->cyclic[at];
}
