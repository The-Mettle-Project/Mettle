#include "ir_deadline.h"
#include "ir_pgo.h"
#include "../common.h"
#include <stdlib.h>
#include <string.h>

#define DEADLINE_UNBOUNDED (-1)
#define DEADLINE_MAX_BLOCKS 4096

IRFunction *ir_program_find_function(IRProgram *program, const char *name);

typedef struct {
  int measured_trips;
  size_t measured_blocks;
  size_t blocks;
} DeadlineBasis;

typedef struct {
  long long own;
  long long calls;
  long long bus;
  long long runs;
  int measured;
} DeadlineBlock;

typedef struct {
  IRProgram *program;
  ErrorReporter *reporter;
  const IRDeadlineCosts *costs;
  long long *cost;
  int *state;
  DeadlineBasis *basis;
  size_t count;
  int errors;
  FILE *report;
  const IRFunction *report_for;
} Ctx;

static long long deadline_copy_words(const IRInstruction *insn) {
  return insn->rhs.int_value > 0 ? (insn->rhs.int_value + 7) / 8 : 0;
}

static long long op_cost(const IRDeadlineCosts *costs,
                        const IRInstruction *insn) {
  switch (insn->op) {
  case IR_OP_NOP:
  case IR_OP_LABEL:
  case IR_OP_DECLARE_LOCAL:
    return 0;
  case IR_OP_JUMP:
  case IR_OP_BRANCH_ZERO:
  case IR_OP_BRANCH_EQ:
  case IR_OP_RETURN:
    return costs->branch;
  case IR_OP_LOAD:
    return costs->load;
  case IR_OP_STORE:
    return costs->store;
  case IR_OP_ASSIGN:
  case IR_OP_ADDRESS_OF:
  case IR_OP_CAST:
  case IR_OP_UNARY:
    return costs->op;
  case IR_OP_ROTATE_ADD:
    return costs->op * 2;
  case IR_OP_BINARY:
    if (!insn->text) {
      return costs->op;
    }
    if (strcmp(insn->text, "*") == 0) {
      return insn->is_float ? costs->multiply_float : costs->multiply;
    }
    if (strcmp(insn->text, "/") == 0) {
      return insn->is_float ? costs->divide_float : costs->divide;
    }
    if (strcmp(insn->text, "%") == 0) {
      return costs->divide;
    }
    return costs->op;
  case IR_OP_NEW:
    return costs->allocate;
  case IR_OP_MEMCPY_INLINE:
    return insn->rhs.kind == IR_OPERAND_INT
               ? deadline_copy_words(insn) * (costs->load + costs->store)
               : DEADLINE_UNBOUNDED;
  case IR_OP_INLINE_ASM:
    return DEADLINE_UNBOUNDED;
  case IR_OP_CALL_INDIRECT:
  case IR_OP_GPU_LAUNCH:
    return DEADLINE_UNBOUNDED;
  default:
    return costs->op * 2;
  }
}

static long long function_cost(Ctx *ctx, IRFunction *fn);

int ir_deadline_is_helper(const char *name) {
  if (!name) {
    return 0;
  }
  return strstr(name, "crash_trap") != NULL ||
         strncmp(name, "mettle_effects_", 15) == 0 ||
         strncmp(name, "mettle_refine_", 14) == 0 ||
         strncmp(name, "mettle_safety_", 14) == 0 ||
         strncmp(name, "mettle_trace_", 13) == 0;
}

static void basis_join(DeadlineBasis *into, const DeadlineBasis *from) {
  into->measured_trips |= from->measured_trips;
  into->measured_blocks += from->measured_blocks;
  into->blocks += from->blocks;
}

static IRFunction *deadline_callee(const Ctx *ctx, const IRInstruction *insn) {
  IRFunction *callee = insn->op == IR_OP_CALL && insn->text &&
                               !ir_deadline_is_helper(insn->text)
                           ? ir_program_find_function(ctx->program, insn->text)
                           : NULL;
  return callee && callee->instruction_count ? callee : NULL;
}

static long long bus_symbol_accesses(const IRInstruction *insn) {
  return (insn->dest.kind == IR_OPERAND_SYMBOL) +
         (insn->lhs.kind == IR_OPERAND_SYMBOL) +
         (insn->rhs.kind == IR_OPERAND_SYMBOL);
}

static long long bus_accesses(const IRInstruction *insn) {
  long long accesses = bus_symbol_accesses(insn);
  switch (insn->op) {
  case IR_OP_NOP:
  case IR_OP_LABEL:
  case IR_OP_DECLARE_LOCAL:
  case IR_OP_JUMP:
    return 0;
  case IR_OP_LOAD:
  case IR_OP_STORE:
    return accesses + 1;
  case IR_OP_MEMCPY_INLINE:
    return insn->rhs.kind == IR_OPERAND_INT
               ? accesses + 2 * deadline_copy_words(insn)
               : DEADLINE_UNBOUNDED;
  case IR_OP_CALL:
    return accesses + 2 + (long long)insn->argument_count;
  case IR_OP_ASSIGN:
  case IR_OP_ADDRESS_OF:
  case IR_OP_CAST:
  case IR_OP_UNARY:
  case IR_OP_BINARY:
  case IR_OP_ROTATE_ADD:
  case IR_OP_BRANCH_ZERO:
  case IR_OP_BRANCH_EQ:
  case IR_OP_RETURN:
    return accesses;
  default:
    return DEADLINE_UNBOUNDED;
  }
}

static int deadline_price_block(Ctx *ctx, const IRFunction *fn,
                                const IRBasicBlock *block, size_t index,
                                DeadlineBasis *basis, DeadlineBlock *out) {
  long long accesses = 0;
  long long model = 0;
  int opaque = 0;
  int indirect = 0;
  int counted = 1;
  memset(out, 0, sizeof(*out));
  out->measured = ir_block_cycles_find(ctx->costs->measured,
                                       ir_block_cycles_key(fn, block, index),
                                       &out->own, &out->runs);
  for (size_t i = 0; i < block->instruction_count; i++) {
    const IRInstruction *insn = &block->instructions[i];
    IRFunction *callee = deadline_callee(ctx, insn);
    long long one = insn->op != IR_OP_CALL ? op_cost(ctx->costs, insn)
                    : callee || (insn->text && ir_deadline_is_helper(insn->text))
                        ? ctx->costs->call
                        : DEADLINE_UNBOUNDED;
    long long touched = bus_accesses(insn);
    if (callee) {
      long long inner = function_cost(ctx, callee);
      if (inner == DEADLINE_UNBOUNDED) {
        return 0;
      }
      out->calls += inner;
      for (size_t f = 0; f < ctx->count; f++) {
        if (ctx->program->functions[f] == callee) {
          basis_join(basis, &ctx->basis[f]);
          break;
        }
      }
    }
    opaque |= one == DEADLINE_UNBOUNDED;
    indirect |= insn->op == IR_OP_CALL_INDIRECT || insn->op == IR_OP_GPU_LAUNCH;
    model += one == DEADLINE_UNBOUNDED ? 0 : one;
    counted &= touched != DEADLINE_UNBOUNDED;
    accesses += touched == DEADLINE_UNBOUNDED ? 0 : touched;
  }
  if (!out->measured) {
    if (opaque) {
      return 0;
    }
    out->own = model;
  }
  if (indirect) {
    return 0;
  }
  if (!counted || (out->measured && (opaque || accesses > out->own))) {
    accesses = out->own;
  }
  out->bus = accesses * (ctx->costs->bus_masters - 1) * ctx->costs->bus_wait;
  basis->blocks++;
  basis->measured_blocks += out->measured != 0;
  return 1;
}

static int reaches(const IRBasicBlock *blocks, size_t count, size_t from,
                   size_t to, size_t avoid, char *seen) {
  size_t stack[DEADLINE_MAX_BLOCKS];
  size_t depth = 0;
  memset(seen, 0, count);
  if (from == to) {
    return 1;
  }
  if (from == avoid) {
    return 0;
  }
  stack[depth++] = from;
  seen[from] = 1;
  while (depth) {
    size_t at = stack[--depth];
    if (at == to) {
      return 1;
    }
    for (size_t e = 0; e < blocks[at].successor_count; e++) {
      size_t next = blocks[at].successors[e];
      if (next >= count || next == avoid || seen[next]) {
        continue;
      }
      seen[next] = 1;
      if (depth < DEADLINE_MAX_BLOCKS) {
        stack[depth++] = next;
      }
    }
  }
  return 0;
}

static long long longest_path(const IRBasicBlock *blocks, size_t count,
                              const long long *weight, const int *back,
                              const char *member, size_t start, size_t stop,
                              size_t *prev, size_t *end_out) {
  long long *best = calloc(count, sizeof(long long));
  size_t *indegree = calloc(count, sizeof(size_t));
  size_t *queue = calloc(count, sizeof(size_t));
  size_t head = 0;
  size_t tail = 0;
  long long answer = DEADLINE_UNBOUNDED;
  if (!best || !indegree || !queue) {
    free(best);
    free(indegree);
    free(queue);
    return DEADLINE_UNBOUNDED;
  }
  for (size_t i = 0; i < count; i++) {
    best[i] = DEADLINE_UNBOUNDED;
    if (prev) {
      prev[i] = (size_t)-1;
    }
    if (member && !member[i]) {
      continue;
    }
    for (size_t e = 0; e < blocks[i].successor_count; e++) {
      size_t next = blocks[i].successors[e];
      if (next >= count || back[i * count + next]) {
        continue;
      }
      if (member && !member[next]) {
        continue;
      }
      indegree[next]++;
    }
  }
  for (size_t i = 0; i < count; i++) {
    if (member && !member[i]) {
      continue;
    }
    if (indegree[i] == 0) {
      queue[tail++] = i;
    }
  }
  best[start] = weight[start];
  while (head < tail) {
    size_t at = queue[head++];
    for (size_t e = 0; e < blocks[at].successor_count; e++) {
      size_t next = blocks[at].successors[e];
      if (next >= count || back[at * count + next]) {
        continue;
      }
      if (member && !member[next]) {
        continue;
      }
      if (best[at] != DEADLINE_UNBOUNDED &&
          (best[next] == DEADLINE_UNBOUNDED ||
           best[at] + weight[next] > best[next])) {
        best[next] = best[at] + weight[next];
        if (prev) {
          prev[next] = at;
        }
      }
      if (indegree[next] > 0 && --indegree[next] == 0 && tail < count) {
        queue[tail++] = next;
      }
    }
  }
  if (stop != (size_t)-1) {
    answer = best[stop];
    if (end_out) {
      *end_out = stop;
    }
  } else {
    for (size_t i = 0; i < count; i++) {
      if (member && !member[i]) {
        continue;
      }
      if (best[i] != DEADLINE_UNBOUNDED &&
          (answer == DEADLINE_UNBOUNDED || best[i] > answer)) {
        answer = best[i];
        if (end_out) {
          *end_out = i;
        }
      }
    }
  }
  free(best);
  free(indegree);
  free(queue);
  return answer;
}

static void mark_back_edges(const IRBasicBlock *blocks, size_t count,
                            int *back) {
  char *on_stack = calloc(count, 1);
  char *done = calloc(count, 1);
  size_t *stack = calloc(count + 1, sizeof(size_t));
  size_t *edge = calloc(count + 1, sizeof(size_t));
  size_t depth = 0;
  if (!on_stack || !done || !stack || !edge || count == 0) {
    free(on_stack);
    free(done);
    free(stack);
    free(edge);
    return;
  }
  stack[depth] = 0;
  edge[depth] = 0;
  on_stack[0] = 1;
  while (1) {
    size_t at = stack[depth];
    if (edge[depth] < blocks[at].successor_count) {
      size_t next = blocks[at].successors[edge[depth]++];
      if (next >= count) {
        continue;
      }
      if (on_stack[next]) {
        back[at * count + next] = 1;
        continue;
      }
      if (done[next]) {
        continue;
      }
      depth++;
      stack[depth] = next;
      edge[depth] = 0;
      on_stack[next] = 1;
      continue;
    }
    on_stack[at] = 0;
    done[at] = 1;
    if (depth == 0) {
      break;
    }
    depth--;
  }
  free(on_stack);
  free(done);
  free(stack);
  free(edge);
}

static int operand_is(const IROperand *operand, const char *name) {
  return operand && operand->kind == IR_OPERAND_SYMBOL && operand->name &&
         name && strcmp(operand->name, name) == 0;
}

static const IRInstruction *defines_temp(const IRBasicBlock *block,
                                         const IROperand *temp) {
  if (!temp || temp->kind != IR_OPERAND_TEMP || !temp->name) {
    return NULL;
  }
  for (size_t i = block->instruction_count; i-- > 0;) {
    const IRInstruction *insn = &block->instructions[i];
    if (ir_operand_is_temp(&insn->dest) &&
        strcmp(insn->dest.name, temp->name) == 0) {
      return insn;
    }
  }
  return NULL;
}

static const IRInstruction *defines_temp_anywhere(const IRBasicBlock *blocks,
                                                  size_t count,
                                                  const IROperand *temp) {
  for (size_t b = 0; b < count; b++) {
    const IRInstruction *found = defines_temp(&blocks[b], temp);
    if (found) {
      return found;
    }
  }
  return NULL;
}

static long long iv_step(const IRBasicBlock *blocks, size_t count,
                         const char *member, const char *iv, int *found) {
  long long step = 0;
  *found = 0;
  for (size_t b = 0; b < count; b++) {
    if (!member[b]) {
      continue;
    }
    for (size_t i = 0; i < blocks[b].instruction_count; i++) {
      const IRInstruction *insn = &blocks[b].instructions[i];
      const IRInstruction *source = NULL;
      if (!operand_is(&insn->dest, iv)) {
        continue;
      }
      source = insn->op == IR_OP_ASSIGN
                   ? defines_temp_anywhere(blocks, count, &insn->lhs)
                   : insn;
      while (source && source->op == IR_OP_CAST) {
        source = defines_temp_anywhere(blocks, count, &source->lhs);
      }
      if (!source || source->op != IR_OP_BINARY || !source->text ||
          source->is_float) {
        *found = 0;
        return 0;
      }
      if (strcmp(source->text, "+") == 0 && operand_is(&source->lhs, iv) &&
          source->rhs.kind == IR_OPERAND_INT) {
        step = source->rhs.int_value;
      } else if (strcmp(source->text, "-") == 0 &&
                 operand_is(&source->lhs, iv) &&
                 source->rhs.kind == IR_OPERAND_INT) {
        step = -source->rhs.int_value;
      } else {
        *found = 0;
        return 0;
      }
      if (*found) {
        *found = 0;
        return 0;
      }
      *found = 1;
    }
  }
  return step;
}

static int iv_entry(const IRFunction *fn, const IRBasicBlock *blocks,
                    size_t count, const char *member, size_t header,
                    const char *iv, long long *out) {
  size_t limit = blocks[header].first_instruction;
  int seen = 0;
  for (size_t i = 0; i < limit && i < fn->instruction_count; i++) {
    const IRInstruction *insn = &fn->instructions[i];
    if (!operand_is(&insn->dest, iv)) {
      continue;
    }
    if (insn->op == IR_OP_ASSIGN && insn->lhs.kind == IR_OPERAND_INT) {
      *out = insn->lhs.int_value;
      seen = 1;
      continue;
    }
    seen = 0;
  }
  (void)member;
  (void)blocks;
  (void)count;
  return seen;
}

static int symbol_constant_before(const IRFunction *fn,
                                  const IRBasicBlock *blocks, size_t count,
                                  const char *member, size_t header,
                                  const char *name, long long *out) {
  size_t limit = blocks[header].first_instruction;
  int seen = 0;
  for (size_t b = 0; b < count; b++) {
    if (!member[b]) {
      continue;
    }
    for (size_t i = 0; i < blocks[b].instruction_count; i++) {
      if (operand_is(&blocks[b].instructions[i].dest, name)) {
        return 0;
      }
    }
  }
  for (size_t i = 0; i < limit && i < fn->instruction_count; i++) {
    const IRInstruction *insn = &fn->instructions[i];
    if (!operand_is(&insn->dest, name)) {
      continue;
    }
    if (insn->op == IR_OP_ASSIGN && insn->lhs.kind == IR_OPERAND_INT) {
      *out = insn->lhs.int_value;
      seen = 1;
      continue;
    }
    seen = 0;
  }
  return seen;
}

static long long loop_trip_count(const IRFunction *fn,
                                 const IRBasicBlock *blocks, size_t count,
                                 const char *member, size_t header) {
  const IRBasicBlock *block = &blocks[header];
  const IRInstruction *branch = NULL;
  const IRInstruction *test = NULL;
  long long limit = 0;
  long long entry = 0;
  long long step = 0;
  long long span = 0;
  int found = 0;
  const char *iv = NULL;
  if (block->instruction_count == 0) {
    return DEADLINE_UNBOUNDED;
  }
  branch = &block->instructions[block->instruction_count - 1];
  if (branch->op != IR_OP_BRANCH_ZERO) {
    return DEADLINE_UNBOUNDED;
  }
  test = defines_temp(block, &branch->lhs);
  if (!test || test->op != IR_OP_BINARY || !test->text || test->is_float) {
    return DEADLINE_UNBOUNDED;
  }
  if (test->lhs.kind != IR_OPERAND_SYMBOL || !test->lhs.name) {
    return DEADLINE_UNBOUNDED;
  }
  if (test->rhs.kind == IR_OPERAND_INT) {
    limit = test->rhs.int_value;
  } else if (test->rhs.kind != IR_OPERAND_SYMBOL || !test->rhs.name ||
             !symbol_constant_before(fn, blocks, count, member, header,
                                     test->rhs.name, &limit)) {
    return DEADLINE_UNBOUNDED;
  }
  iv = test->lhs.name;
  if (strcmp(test->text, "<") == 0) {
  } else if (strcmp(test->text, "<=") == 0) {
    limit += 1;
  } else if (strcmp(test->text, ">") == 0) {
    limit -= 1;
  } else if (strcmp(test->text, ">=") != 0) {
    return DEADLINE_UNBOUNDED;
  }
  step = iv_step(blocks, count, member, iv, &found);
  if (!found || step == 0) {
    return DEADLINE_UNBOUNDED;
  }
  if (!iv_entry(fn, blocks, count, member, header, iv, &entry)) {
    return DEADLINE_UNBOUNDED;
  }
  span = step > 0 ? limit - entry : entry - limit;
  if (span <= 0) {
    return 1;
  }
  {
    long long magnitude = step > 0 ? step : -step;
    return (span + magnitude - 1) / magnitude + 1;
  }
}

static long long trips_for(Ctx *ctx, IRFunction *fn,
                           const IRBasicBlock *blocks, size_t count,
                           const char *member, size_t header,
                           SourceLocation location, int *from_evidence) {
  long long bound = loop_trip_count(fn, blocks, count, member, header);
  (void)ctx;
  if (bound > 0) {
    return bound;
  }
  if (ir_pgo_enabled()) {
    long long measured = ir_pgo_site_count(fn->name, location);
    if (measured > 0) {
      *from_evidence = 1;
      return measured;
    }
  }
  return DEADLINE_UNBOUNDED;
}

typedef struct {
  long long *weight;
  DeadlineBlock *priced;
  int *back;
  char *member;
  char *seen;
  int any_measured;
} DeadlineWork;

static void deadline_work_free(DeadlineWork *work) {
  free(work->weight);
  free(work->priced);
  free(work->back);
  free(work->member);
  free(work->seen);
}

static int deadline_work_alloc(DeadlineWork *work, size_t count) {
  work->weight = calloc(count, sizeof(long long));
  work->priced = calloc(count, sizeof(DeadlineBlock));
  work->back = calloc(count * count, sizeof(int));
  work->member = calloc(count, 1);
  work->seen = calloc(count, 1);
  return work->weight && work->priced && work->back && work->member &&
         work->seen;
}

static int deadline_block_weights(Ctx *ctx, const IRFunction *fn,
                                  const IRBasicBlock *blocks, size_t count,
                                  DeadlineWork *work, DeadlineBasis *basis) {
  for (size_t b = 0; b < count; b++) {
    DeadlineBlock *priced = &work->priced[b];
    if (!deadline_price_block(ctx, fn, &blocks[b], b, basis, priced)) {
      return 0;
    }
    work->weight[b] = priced->own + priced->calls + priced->bus;
  }
  return 1;
}

static int deadline_smallest_loop(const IRBasicBlock *blocks, size_t count,
                                  const int *back, char *seen,
                                  size_t *source_out, size_t *header_out) {
  size_t best_size = (size_t)-1;

  *source_out = (size_t)-1;
  *header_out = (size_t)-1;
  for (size_t u = 0; u < count; u++) {
    for (size_t h = 0; h < count; h++) {
      size_t size = 1;

      if (back[u * count + h] != 1) {
        continue;
      }
      for (size_t b = 0; b < count; b++) {
        if (b != h && reaches(blocks, count, b, u, h, seen)) {
          size++;
        }
      }
      if (best_size == (size_t)-1 || size < best_size) {
        best_size = size;
        *source_out = u;
        *header_out = h;
      }
    }
  }
  return *source_out != (size_t)-1;
}

static int deadline_fold_loop(Ctx *ctx, IRFunction *fn,
                              const IRBasicBlock *blocks, size_t count,
                              DeadlineWork *work, size_t source, size_t header,
                              DeadlineBasis *basis) {
  SourceLocation at = blocks[header].instruction_count
                          ? blocks[header].instructions[0].location
                          : fn->location;
  long long body;
  long long trips;
  int measured = 0;

  memset(work->member, 0, count);
  work->member[header] = 1;
  for (size_t b = 0; b < count; b++) {
    if (b != header && reaches(blocks, count, b, source, header, work->seen)) {
      work->member[b] = 1;
    }
  }
  body = longest_path(blocks, count, work->weight, work->back, work->member,
                      header, source, NULL, NULL);
  trips = trips_for(ctx, fn, blocks, count, work->member, header, at,
                    &measured);
  if (body == DEADLINE_UNBOUNDED || trips == DEADLINE_UNBOUNDED ||
      (body > 0 && trips > (long long)1 << 40)) {
    return 0;
  }
  if (measured) {
    basis->measured_trips = 1;
  }
  if (mettle_trust_mode_set("METTLE_TRUST_DEADLINES")) {
    trips = 1;
  }
  work->weight[header] += body * (trips - 1);
  work->back[source * count + header] = 2;
  return 1;
}

static void deadline_report_path(FILE *report, const IRFunction *fn,
                                 const IRBasicBlock *blocks,
                                 const DeadlineWork *work, const size_t *prev,
                                 size_t last) {
  size_t chain[DEADLINE_MAX_BLOCKS];
  size_t depth = 0;
  size_t at = last;

  while (at != (size_t)-1 && depth < DEADLINE_MAX_BLOCKS) {
    chain[depth++] = at;
    if (at == 0) {
      break;
    }
    at = prev[at];
  }
  fprintf(report, "  longest path through %s:\n", fn->name ? fn->name : "?");
  while (depth-- > 0) {
    const IRBasicBlock *block = &blocks[chain[depth]];
    size_t line = block->instruction_count
                      ? block->instructions[0].location.line
                      : fn->location.line;
    const DeadlineBlock *priced = &work->priced[chain[depth]];
    fprintf(report, "    %s at line %zu costs %lld",
            block->label ? block->label : "<anon>", line,
            work->weight[chain[depth]]);
    if (priced->measured) {
      fprintf(report, ", %lld a pass at most over %lld measured passes",
              priced->own, priced->runs);
    } else if (priced->own > 0 && work->any_measured) {
      fprintf(report, ", %lld a pass from the cost model", priced->own);
    }
    if (priced->bus > 0) {
      fprintf(report, ", %lld a pass waiting for the bus", priced->bus);
    }
    fputc('\n', report);
  }
}

static long long deadline_longest_path(const IRBasicBlock *blocks,
                                       size_t count, const DeadlineWork *work,
                                       const IRFunction *fn, FILE *report) {
  size_t *prev = calloc(count, sizeof(size_t));
  size_t last = 0;
  long long total = longest_path(blocks, count, work->weight, work->back, NULL,
                                 0, (size_t)-1, prev, &last);

  if (report && prev && total != DEADLINE_UNBOUNDED) {
    deadline_report_path(report, fn, blocks, work, prev, last);
  }
  free(prev);
  return total;
}

static long long compute_cost(Ctx *ctx, IRFunction *fn, DeadlineBasis *basis,
                              FILE *report) {
  size_t count = 0;
  const IRBasicBlock *blocks = NULL;
  DeadlineWork work = {0};
  long long total = DEADLINE_UNBOUNDED;

  ir_function_clear_cfg(fn);
  blocks = ir_function_blocks(fn, &count);
  if (!blocks || count == 0 || count > DEADLINE_MAX_BLOCKS) {
    return DEADLINE_UNBOUNDED;
  }
  if (!deadline_work_alloc(&work, count) ||
      !deadline_block_weights(ctx, fn, blocks, count, &work, basis)) {
    deadline_work_free(&work);
    return DEADLINE_UNBOUNDED;
  }
  work.any_measured = ctx->costs->measured != NULL;
  mark_back_edges(blocks, count, work.back);
  for (size_t rounds = 0; rounds < count; rounds++) {
    size_t source;
    size_t header;

    if (!deadline_smallest_loop(blocks, count, work.back, work.seen, &source,
                                &header)) {
      break;
    }
    if (!deadline_fold_loop(ctx, fn, blocks, count, &work, source, header,
                            basis)) {
      deadline_work_free(&work);
      return DEADLINE_UNBOUNDED;
    }
  }
  total = deadline_longest_path(blocks, count, &work, fn, report);
  deadline_work_free(&work);
  return total;
}

static long long function_cost(Ctx *ctx, IRFunction *fn) {
  size_t index = 0;
  DeadlineBasis basis = {0};
  for (index = 0; index < ctx->count; index++) {
    if (ctx->program->functions[index] == fn) {
      break;
    }
  }
  if (index == ctx->count) {
    return DEADLINE_UNBOUNDED;
  }
  if (ctx->state[index] == 1) {
    return DEADLINE_UNBOUNDED;
  }
  if (ctx->state[index] == 2) {
    return ctx->cost[index];
  }
  ctx->state[index] = 1;
  ctx->cost[index] = compute_cost(ctx, fn, &basis, ctx->report_for == fn
                                                          ? ctx->report
                                                          : NULL);
  ctx->basis[index] = basis;
  ctx->state[index] = 2;
  return ctx->cost[index];
}

static void register_helper(IRProgram *program, const char *name,
                            size_t params) {
  IRModuleSymbol entry;
  MtlcType *types[3];
  MtlcType *cstring = ir_program_lookup_type(program, "cstring");
  MtlcType *word = ir_program_lookup_type(program, "int64");
  if (ir_program_lookup_symbol(program, name)) {
    return;
  }
  memset(&entry, 0, sizeof(entry));
  entry.name = (char *)name;
  entry.kind = IR_MODSYM_FUNCTION;
  entry.is_extern = 1;
  entry.has_body = 0;
  entry.return_type = ir_program_lookup_type(program, "void");
  if (cstring && word && params > 0) {
    types[0] = params == 1 ? word : cstring;
    types[1] = word;
    types[2] = word;
    entry.param_types = types;
    entry.param_count = params;
  }
  ir_program_add_symbol(program, &entry);
}

static int emit_call(IRFunction *fn, size_t at, const char *helper,
                     const IROperand *arguments, size_t count,
                     SourceLocation location) {
  IRInstruction call = {0};
  int ok = 0;
  call.op = IR_OP_CALL;
  call.location = location;
  call.text = (char *)helper;
  call.argument_count = count;
  call.arguments = calloc(count ? count : 1, sizeof(IROperand));
  if (!call.arguments) {
    return 0;
  }
  for (size_t i = 0; i < count; i++) {
    call.arguments[i] = arguments[i];
  }
  ok = ir_function_insert_instruction(fn, at, &call);
  free(call.arguments);
  return ok;
}

static long long *deadline_own_costs(Ctx *ctx, IRFunction *fn,
                                     size_t *count_out) {
  size_t count = 0;
  const IRBasicBlock *blocks;
  long long *own;
  ir_function_clear_cfg(fn);
  blocks = ir_function_blocks(fn, &count);
  own = calloc(count ? count : 1, sizeof(*own));
  for (size_t b = 0; own && blocks && b < count; b++) {
    DeadlineBasis basis = {0};
    DeadlineBlock priced;
    if (deadline_price_block(ctx, fn, &blocks[b], b, &basis, &priced)) {
      own[b] = priced.own + priced.bus;
    }
  }
  *count_out = count;
  return own;
}

static int instrument_function(Ctx *ctx, IRFunction *fn, long long proven) {
  size_t at = 0;
  IROperand entry[3];
  size_t priced_count = 0;
  long long *own = deadline_own_costs(ctx, fn, &priced_count);
  if (!own) {
    return 0;
  }
  while (at < fn->instruction_count &&
         (fn->instructions[at].op == IR_OP_LABEL ||
          fn->instructions[at].op == IR_OP_DECLARE_LOCAL)) {
    at++;
  }
  entry[0] = ir_operand_string(fn->name ? fn->name : "?");
  entry[1] = ir_operand_int(fn->deadline_cycles);
  entry[2] = ir_operand_int(proven);
  if (!emit_call(fn, at, "mettle_safety_deadline_enter", entry, 3,
                 fn->location)) {
    ir_operand_destroy(&entry[0]);
    free(own);
    return 0;
  }
  ir_operand_destroy(&entry[0]);
  for (size_t i = fn->instruction_count; i-- > 0;) {
    if (fn->instructions[i].op != IR_OP_RETURN) {
      continue;
    }
    if (!emit_call(fn, i, "mettle_safety_deadline_leave", NULL, 0,
                   fn->instructions[i].location)) {
      free(own);
      return 0;
    }
  }
  {
    size_t count = 0;
    const IRBasicBlock *blocks = NULL;
    ir_function_clear_cfg(fn);
    blocks = ir_function_blocks(fn, &count);
    if (!blocks || count != priced_count) {
      free(own);
      return blocks && count == 0;
    }
    for (size_t b = count; b-- > 0;) {
      IROperand argument = ir_operand_int(own[b]);
      size_t site = blocks[b].first_instruction;
      if (own[b] <= 0 || site > fn->instruction_count) {
        continue;
      }
      if (fn->instructions[site].op == IR_OP_LABEL) {
        site++;
      }
      if (!emit_call(fn, site, "mettle_safety_deadline_step", &argument, 1,
                     fn->instructions[site < fn->instruction_count
                                          ? site
                                          : fn->instruction_count - 1]
                         .location)) {
        free(own);
        return 0;
      }
    }
  }
  free(own);
  return 1;
}

static const char *deadline_basis_text(const DeadlineBasis *basis) {
  if (basis->measured_blocks && basis->measured_trips) {
    return "held on measured block cycles and a measured trip count";
  }
  if (basis->measured_blocks) {
    return "held on measured block cycles";
  }
  return basis->measured_trips ? "held on a measured trip count"
                               : "proven from the cost model";
}

static long long deadline_without_bus(const Ctx *ctx, IRFunction *fn) {
  IRDeadlineCosts costs = *ctx->costs;
  Ctx quiet = *ctx;
  long long cost = DEADLINE_UNBOUNDED;
  costs.bus_wait = 0;
  quiet.costs = &costs;
  quiet.report = NULL;
  quiet.report_for = NULL;
  quiet.cost = calloc(ctx->count, sizeof(*quiet.cost));
  quiet.state = calloc(ctx->count, sizeof(*quiet.state));
  quiet.basis = calloc(ctx->count, sizeof(*quiet.basis));
  if (quiet.cost && quiet.state && quiet.basis) {
    cost = function_cost(&quiet, fn);
  }
  free(quiet.cost);
  free(quiet.state);
  free(quiet.basis);
  return cost;
}

static void deadline_report_bound(const Ctx *ctx, IRFunction *fn,
                                  const DeadlineBasis *basis,
                                  long long proven) {
  fprintf(ctx->report, "  paths: every one counted\n");
  fprintf(ctx->report, "  loop trips: %s\n",
          basis->measured_trips
              ? "some from a profile, so more trips than it saw cost more"
              : "proven from the loops' own bounds");
  if (!basis->measured_blocks) {
    fprintf(ctx->report, "  block cycles: the cost model, for %zu blocks\n",
            basis->blocks);
  } else if (basis->measured_blocks == basis->blocks) {
    fprintf(ctx->report,
            "  block cycles: the most each of %zu blocks took when measured, "
            "which proves nothing about a slower pass\n",
            basis->blocks);
  } else {
    fprintf(ctx->report,
            "  block cycles: measured for %zu of %zu blocks, the cost model "
            "for the rest\n",
            basis->measured_blocks, basis->blocks);
  }
  if (ctx->costs->bus_masters > 1 && ctx->costs->bus_wait > 0) {
    long long quiet = deadline_without_bus(ctx, fn);
    fprintf(ctx->report,
            "  bus: %lld cycles, every data access waiting %lld for each of "
            "%lld other masters\n",
            quiet == DEADLINE_UNBOUNDED ? 0 : proven - quiet,
            ctx->costs->bus_wait, ctx->costs->bus_masters - 1);
  } else {
    fprintf(ctx->report,
            "  bus: no other master described, so no wait is counted\n");
  }
}

static void deadline_report_totals(FILE *report, const IRDeadlineCosts *costs,
                                   const IRDeadlineStats *stats) {
  if (stats->declared == 0) {
    fprintf(report, "deadlines: none declared\n");
    return;
  }
  fprintf(report,
          "cost model: op %lld, load %lld, store %lld, branch %lld, "
          "multiply %lld/%lld, divide %lld/%lld, call %lld, allocate %lld "
          "(%s)\n",
          costs->op, costs->load, costs->store, costs->branch, costs->multiply,
          costs->multiply_float, costs->divide, costs->divide_float,
          costs->call, costs->allocate,
          costs->described ? "from the target description"
                           : "the target's own");
  if (costs->measured) {
    fprintf(report, "block cycles: %zu blocks of this build read from %s\n",
            ir_block_cycles_used(costs->measured), costs->measured_path);
  }
  fprintf(report,
          "deadlines: %zu declared, %zu proven, %zu held on evidence\n",
          stats->declared, stats->proven, stats->on_evidence);
}

int ir_deadline_run(IRProgram *program, ErrorReporter *reporter,
                    const IRDeadlineCosts *costs, int instrument,
                    int instrumented, FILE *report,
                    IRDeadlineStats *stats) {
  Ctx ctx;
  IRDeadlineStats local;
  int ok = 1;
  if (!program || !costs) {
    return 1;
  }
  memset(&ctx, 0, sizeof(ctx));
  memset(&local, 0, sizeof(local));
  if (!stats) {
    stats = &local;
  }
  memset(stats, 0, sizeof(*stats));
  ctx.program = program;
  ctx.reporter = reporter;
  ctx.costs = costs;
  ctx.count = program->function_count;
  ctx.cost = calloc(ctx.count ? ctx.count : 1, sizeof(long long));
  ctx.state = calloc(ctx.count ? ctx.count : 1, sizeof(int));
  ctx.basis = calloc(ctx.count ? ctx.count : 1, sizeof(DeadlineBasis));
  if (!ctx.cost || !ctx.state || !ctx.basis) {
    free(ctx.cost);
    free(ctx.state);
    free(ctx.basis);
    return 0;
  }
  for (size_t i = 0; i < ctx.count; i++) {
    IRFunction *fn = program->functions[i];
    long long proven = 0;
    long long limit = 0;
    if (!fn || !fn->has_deadline) {
      continue;
    }
    stats->declared++;
    ctx.report = report;
    ctx.report_for = fn;
    proven = function_cost(&ctx, fn);
    ctx.report_for = NULL;
    limit = fn->deadline_inclusive ? fn->deadline_cycles
                                   : fn->deadline_cycles - 1;
    if (proven == DEADLINE_UNBOUNDED) {
      char message[512];
      snprintf(message, sizeof(message),
               "'%s' declares a deadline of %lld cycles, and its longest path "
               "cannot be bounded: a loop with no trip count the compiler can "
               "prove, a call it cannot see into, or an asm block",
               fn->name ? fn->name : "?", fn->deadline_cycles);
      if (reporter) {
        error_reporter_add_error_with_suggestion(
            reporter, ERROR_SEMANTIC, fn->location.line ? fn->location
                                                        : fn->location,
            message,
            "bound the loop, or build with --pgo so a measured trip count "
            "stands in; a call or an asm block takes the cycles "
            "--measure-cycles times on the board");
        error_reporter_set_last_code(reporter, "D0002");
      } else {
        fprintf(stderr, "error[D0002]: %s\n", message);
      }
      ctx.errors++;
      ok = 0;
      continue;
    }
    if (proven > limit) {
      char message[512];
      snprintf(message, sizeof(message),
               "'%s' declares a deadline of %lld cycles, and its longest path "
               "costs %lld on this target",
               fn->name ? fn->name : "?", fn->deadline_cycles, proven);
      if (instrumented) {
        if (reporter) {
          error_reporter_add_warning_with_suggestion(
              reporter, ERROR_SEMANTIC, fn->location, message,
              "this build carries run-time checks the deadline was not "
              "declared against, and they are on the path; build without "
              "them, or declare what the checked build costs");
          error_reporter_set_last_code(reporter, "D0001");
        } else {
          fprintf(stderr, "warning[D0001]: %s\n", message);
        }
        continue;
      }
      if (reporter) {
        error_reporter_add_error_with_suggestion(
            reporter, ERROR_SEMANTIC, fn->location, message,
            "the deadline is a contract: raise it to what the path costs, or "
            "take work off the path");
        error_reporter_set_last_code(reporter, "D0001");
      } else {
        fprintf(stderr, "error[D0001]: %s\n", message);
      }
      ctx.errors++;
      ok = 0;
      continue;
    }
    stats->proven++;
    if (ctx.basis[i].measured_trips || ctx.basis[i].measured_blocks) {
      stats->on_evidence++;
    }
    if (stats->worst_function == NULL || limit - proven < stats->worst_slack) {
      stats->worst_slack = limit - proven;
      stats->worst_function = fn->name;
    }
    if (report) {
      fprintf(report, "deadline %s: %lld of %lld cycles, %lld to spare, %s\n",
              fn->name ? fn->name : "?", proven, fn->deadline_cycles,
              limit - proven, deadline_basis_text(&ctx.basis[i]));
      deadline_report_bound(&ctx, fn, &ctx.basis[i], proven);
    }
  }
  if (report) {
    deadline_report_totals(report, costs, stats);
  }
  if (ok && instrument && stats->declared > 0) {
    register_helper(program, "mettle_safety_deadline_enter", 3);
    register_helper(program, "mettle_safety_deadline_leave", 0);
    register_helper(program, "mettle_safety_deadline_step", 1);
    for (size_t i = 0; i < ctx.count; i++) {
      IRFunction *fn = program->functions[i];
      if (!fn || !fn->has_deadline) {
        continue;
      }
      if (!instrument_function(&ctx, fn, ctx.cost[i])) {
        ok = 0;
        break;
      }
    }
  }
  free(ctx.cost);
  free(ctx.state);
  free(ctx.basis);
  return ok;
}
