#include "codegen/binary/riscv_explain.h"

#include "codegen/binary/riscv_core.h"
#include "codegen/binary/riscv_facts.h"
#include "codegen/binary/riscv_image.h"
#include "codegen/binary/riscv_mir.h"
#include "codegen/binary/riscv_mir_objective.h"
#include "codegen/binary/riscv_profile.h"
#include "codegen/target.h"
#include "ir/ir_optimize.h"
#include "ir/optimizer/ir_optimize_explain_internal.h"
#include "ir/optimizer/ir_optimize_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RV_EX_DIM ir_explain_style(IR_EXPLAIN_STYLE_DIM)
#define RV_EX_BOLD ir_explain_style(IR_EXPLAIN_STYLE_BOLD)
#define RV_EX_RESET ir_explain_style(IR_EXPLAIN_STYLE_RESET)

static const char *g_rv_board;
static int g_rv_safe;

void riscv_explain_set_build(const char *board, int safe) {
  g_rv_board = board;
  g_rv_safe = safe;
}

typedef struct {
  const RvDwarfRow *rows;
  size_t count;
} RvExRows;

static int rv_ex_row_order(const void *a, const void *b) {
  const RvDwarfRow *x = (const RvDwarfRow *)a;
  const RvDwarfRow *y = (const RvDwarfRow *)b;
  return x->address < y->address ? -1 : x->address > y->address;
}

static RvDwarfRow *rv_ex_rows(const RiscvEmit *e, size_t *count) {
  RvDwarfRow *rows = calloc(e->line_count + 1, sizeof(*rows));
  size_t k;
  *count = 0;
  for (k = 0; rows && k < e->line_count; k++) {
    const RiscvLine *line = &e->lines[k];
    RvDwarfRow *row = &rows[(*count)++];
    row->address = line->item < e->item_count ? e->items[line->item].offset
                                              : e->code_size;
    row->file = line->file;
    row->line = line->line;
  }
  if (rows && *count > 1) {
    qsort(rows, *count, sizeof(*rows), rv_ex_row_order);
  }
  return rows;
}

static const RvDwarfRow *rv_ex_row_at(const RvExRows *r, uint64_t at) {
  const RvDwarfRow *found = NULL;
  size_t k;
  for (k = 0; k < r->count && r->rows[k].address <= at; k++) {
    found = &r->rows[k];
  }
  return found;
}

static const char *rv_ex_base(const char *path) {
  const char *base = path;
  const char *p;
  for (p = path; p && *p; p++) {
    if (*p == '/' || *p == '\\') {
      base = p + 1;
    }
  }
  return base;
}

static int rv_ex_same_file(const char *a, const char *b) {
  return a && b && strcmp(rv_ex_base(a), rv_ex_base(b)) == 0;
}

static uint32_t rv_ex_word(const RiscvEmit *e, size_t at) {
  uint32_t word = 0;
  int k;
  for (k = 0; k < 4; k++) {
    word |= at + (size_t)k < e->code_size
                ? (uint32_t)e->code[at + (size_t)k] << (8 * k)
                : 0;
  }
  return word;
}

static void rv_ex_insn(const RvProgram *p, const RvFnInfo *info,
                       const RvExRows *rows, size_t at, size_t start,
                       const char *text) {
  const RvDwarfRow *row = rv_ex_row_at(rows, at);
  const char *file = info->fn->location.filename;
  char origin[256];
  size_t line = 0;
  (void)p;
  origin[0] = '\0';
  if (row && row->line && rv_ex_same_file(row->file, file)) {
    line = row->line;
  } else if (row && row->line && row->file) {
    snprintf(origin, sizeof(origin), "%s:%zu", rv_ex_base(row->file),
             row->line);
  }
  ir_explain_machine_insn(info->fn->name, file, line,
                          origin[0] ? origin : NULL, text, NULL, 0, 0, 0, 0, 0,
                          at - start);
}

typedef struct {
  size_t at;
  int cost;
  long long target;
} RvExCost;

int riscv_explain_op_cost(const RiscvInst *x, int xlen) {
  int base = (int)rm_core_cost(RISCV_COST_BASE);
  RiscvFormat format = riscv_op_info(x->op)->format;
  if (format == RISCV_FMT_LOAD || format == RISCV_FMT_FLOAD) {
    return base + (int)rm_core_cost(RISCV_COST_LOAD);
  }
  if (format == RISCV_FMT_B) {
    return base + (int)rm_core_cost(RISCV_COST_BRANCH_TAKEN);
  }
  if (x->op == RISCV_OP_JAL || x->op == RISCV_OP_JALR) {
    return base + (int)rm_core_cost(RISCV_COST_JUMP);
  }
  if (x->op == RISCV_OP_MUL || x->op == RISCV_OP_MULW) {
    return base + (int)rm_core_cost(RISCV_COST_MUL);
  }
  if (x->op >= RISCV_OP_MULH && x->op <= RISCV_OP_MULHU) {
    return base + (int)rm_core_cost(RISCV_COST_MULH);
  }
  if ((x->op >= RISCV_OP_DIV && x->op <= RISCV_OP_REMU) ||
      (x->op >= RISCV_OP_DIVW && x->op <= RISCV_OP_REMUW)) {
    return base + (int)rm_core_cost(xlen == 64 && x->op <= RISCV_OP_REMU
                                        ? RISCV_COST_DIV64
                                        : RISCV_COST_DIV32);
  }
  return base;
}

static void rv_ex_cost(const RiscvIsa *isa, uint32_t word, int length,
                       RvExCost *c) {
  RiscvInst x;
  int ok = length == 2 ? riscv_decode16(isa, (uint16_t)(word & 0xFFFFu), &x)
                       : riscv_decode(isa->xlen, word, &x);
  c->cost = ok ? riscv_explain_op_cost(&x, isa->xlen)
               : (int)rm_core_cost(RISCV_COST_BASE);
  c->target = -1;
  if (ok && riscv_op_info(x.op)->format == RISCV_FMT_B && x.imm < 0) {
    c->target = (long long)c->at + x.imm;
  } else if (ok && x.op == RISCV_OP_JAL && x.rd == 0 && x.imm < 0) {
    c->target = (long long)c->at + x.imm;
  }
}

static int rv_ex_later_edge(const RvExCost *costs, size_t n, size_t i) {
  size_t k;
  for (k = i + 1; k < n; k++) {
    if (costs[k].target == costs[i].target) {
      return 1;
    }
  }
  return 0;
}

static int rv_ex_depth(const RvExCost *costs, size_t n, size_t i) {
  int depth = 0;
  size_t k;
  for (k = 0; k < n; k++) {
    if (k != i && costs[k].target >= 0 && costs[k].target <= costs[i].target &&
        costs[k].at >= costs[i].at && !rv_ex_later_edge(costs, n, k)) {
      depth++;
    }
  }
  return depth;
}

static void rv_ex_loop_facts(const RvProgram *p, const RvFnInfo *info,
                        const RvExRows *rows, const RvExCost *costs,
                        size_t n) {
  size_t i;
  for (i = 0; i < n; i++) {
    long long v[6];
    const RvDwarfRow *row;
    size_t k;
    if (costs[i].target < 0 || (size_t)costs[i].target < costs[0].at ||
        rv_ex_later_edge(costs, n, i)) {
      continue;
    }
    v[0] = 0;
    v[1] = costs[i].target;
    v[2] = (long long)costs[i].at;
    v[3] = 0;
    v[4] = 0;
    for (k = 0; k < n; k++) {
      if ((long long)costs[k].at >= v[1] && costs[k].at <= costs[i].at) {
        v[3]++;
        v[4] += costs[k].cost;
      }
    }
    row = rv_ex_row_at(rows, (uint64_t)costs[i].target);
    v[0] = row && rv_ex_same_file(row->file, info->fn->location.filename)
               ? (long long)row->line
               : 0;
    v[5] = (long long)(costs[i].at - costs[0].at);
    rv_fact(0, RV_FACT_LOOP, info->fn->name, NULL, v, 6, NULL);
    row = rv_ex_row_at(rows, (uint64_t)costs[i].at);
    ir_explain_backend_loop(
        info->fn->name, info->fn->location.filename, (size_t)v[0],
        row && v[0] > 0 && row->line >= (size_t)v[0] ? row->line
                                                     : (size_t)v[0],
        rv_ex_depth(costs, n, i), (int)(v[4] * 100), NULL, 0, 1);
  }
  (void)p;
}

static long long rv_ex_disassemble(const RvProgram *p, const RvFnInfo *info,
                                   const RvExRows *rows, size_t start,
                                   size_t size) {
  RiscvIsa isa;
  size_t at = start;
  long long count = 0;
  RvExCost *costs = calloc(size / 2 + 1, sizeof(*costs));
  isa.xlen = p->xlen;
  isa.extensions = riscv_emit_extensions(p->e);
  while (at < start + size && at < p->e->code_size) {
    uint32_t word = rv_ex_word(p->e, at);
    int length = riscv_instruction_length(word & 0xFFFFu) == 2 ? 2 : 4;
    char text[96];
    if (riscv_format_word(&isa, word, text, sizeof(text)) < 0) {
      snprintf(text, sizeof(text),
               length == 2 ? ".half 0x%04x" : ".word 0x%08x",
               length == 2 ? word & 0xFFFFu : word);
    }
    if (costs) {
      costs[count].at = at;
      rv_ex_cost(&isa, word, length, &costs[count]);
    }
    rv_ex_insn(p, info, rows, at, start, text);
    count++;
    at += (size_t)length;
  }
  if (costs) {
    rv_ex_loop_facts(p, info, rows, costs, (size_t)count);
  }
  free(costs);
  return count;
}

static const RvImageSymbol *rv_ex_symbol(const RvImageSymbol *symbols,
                                         size_t count, uint64_t address) {
  size_t k;
  for (k = 0; k < count; k++) {
    if (symbols[k].function && symbols[k].address == address) {
      return &symbols[k];
    }
  }
  return NULL;
}

static void rv_ex_backend(const RvFnInfo *info) {
  const RvFact *lower = rv_fact_find(RV_FACT_LOWER, info->fn->name);
  int ok = lower && lower->count > 0 && lower->v[0] == 1;
  ir_explain_backend_function(info->fn->name, info->fn->location.filename, ok,
                              ok || !lower ? NULL : lower->text,
                              info->fn->instruction_count);
}

static void rv_ex_function(const RvProgram *p, const RvFnInfo *info,
                           const RvImageSymbol *symbols, size_t count,
                           const RvExRows *rows) {
  size_t start = riscv_label_offset(p->e, info->label);
  const RvImageSymbol *symbol = rv_ex_symbol(symbols, count, start);
  long long v[4];
  if (!symbol || symbol->size == 0 ||
      !ir_explain_file_enabled(info->fn->location.filename)) {
    return;
  }
  rv_ex_backend(info);
  v[0] = (long long)start;
  v[1] = (long long)symbol->size;
  v[2] = rv_ex_disassemble(p, info, rows, start, (size_t)symbol->size);
  v[3] = (long long)info->fn->location.line;
  rv_fact(0, RV_FACT_CODE, info->fn->name, info->fn->location.filename, v, 4,
          NULL);
}

void riscv_explain_code(RvProgram *p) {
  FlatPlacement *places;
  FlatImage image;
  RvImageSymbol *symbols = NULL;
  size_t count = 0;
  RvExRows rows;
  RvDwarfRow *owned;
  size_t k;
  if (!rv_facts_kept() || !ir_explain_enabled()) {
    return;
  }
  places = calloc(p->emitter->section_count + 1, sizeof(*places));
  memset(&image, 0, sizeof(image));
  for (k = 0; places && k < p->emitter->section_count; k++) {
    places[k].section_index = k;
    places[k].stored = 1;
  }
  image.places = places;
  image.count = places ? p->emitter->section_count : 0;
  owned = rv_ex_rows(p->e, &rows.count);
  rows.rows = owned;
  if (places && owned &&
      rv_image_symbols(p, p->emitter, &image, &symbols, &count)) {
    for (k = 0; k < p->fn_count; k++) {
      if (p->fns[k].label >= 0 && p->fns[k].fn) {
        rv_ex_function(p, &p->fns[k], symbols, count, &rows);
      }
    }
  }
  rv_image_symbols_free(symbols, count);
  free(owned);
  free(places);
}

static const char *rv_ex_objective_name(int objective) {
  return objective == RM_OBJECTIVE_SIZE    ? "size"
         : objective == RM_OBJECTIVE_SPEED ? "speed"
                                           : "balanced";
}

static const char *rv_ex_core_name(void) {
  static const char *const names[] = RISCV_CORE_NAMES;
  int core = rm_core();
  return core >= 0 && core < RISCV_CORE_COUNT ? names[core] : "generic";
}

static long long rv_ex_cycles(long long weight) {
  return (weight + 512) / 1024;
}

static void rv_ex_line(const char *label, const char *text) {
  ir_explain_emit("      %s\\_ %s: %s%s\n", RV_EX_DIM, label, text,
                  RV_EX_RESET);
}

typedef struct {
  const char *fn;
  const RvFact *lower;
  const RvFact *weights;
  const RvFact *shape;
  const RvFact *code;
  int winner;
} RvExFn;

static long long rv_ex_bytes(const RvExFn *f, int k) {
  return f->lower->v[3 + k];
}

static long long rv_ex_weight(const RvExFn *f, int k) {
  return f->weights && k < f->weights->count ? f->weights->v[k] : -1;
}

static int rv_ex_seen(const RvExFn *f, int k) {
  int j;
  for (j = 0; j < k; j++) {
    if (rv_ex_bytes(f, j) == rv_ex_bytes(f, k) &&
        rv_ex_weight(f, j) == rv_ex_weight(f, k)) {
      return 1;
    }
  }
  return 0;
}

static void rv_ex_alternatives(const RvExFn *f) {
  char text[600];
  size_t at = 0;
  int shown = 0;
  int k;
  text[0] = '\0';
  for (k = 0; k < RM_ORDER_COUNT && at < sizeof(text) - 80; k++) {
    if (k == f->winner || rv_ex_bytes(f, k) < 0 || rv_ex_seen(f, k) ||
        (rv_ex_bytes(f, k) == rv_ex_bytes(f, f->winner) &&
         rv_ex_weight(f, k) == rv_ex_weight(f, f->winner))) {
      continue;
    }
    at += (size_t)snprintf(text + at, sizeof(text) - at,
                           "%s%s %lld bytes, %lld cycles", shown ? "; " : "",
                           rm_order_name(k), rv_ex_bytes(f, k),
                           rv_ex_cycles(rv_ex_weight(f, k)));
    shown++;
  }
  if (shown) {
    rv_ex_line("other forms", text);
  } else {
    rv_ex_line("other forms", "every other register order gave the same "
                              "bytes and cycles");
  }
}

static int rv_ex_rival(const RvExFn *f, int smaller) {
  int best = -1;
  int k;
  for (k = 0; k < RM_ORDER_COUNT; k++) {
    long long b = rv_ex_bytes(f, k);
    long long w = rv_ex_weight(f, k);
    if (b < 0 || w < 0 || k == f->winner) {
      continue;
    }
    if (smaller ? b < rv_ex_bytes(f, f->winner)
                : w < rv_ex_weight(f, f->winner)) {
      if (best < 0 || (smaller ? b < rv_ex_bytes(f, best)
                               : w < rv_ex_weight(f, best))) {
        best = k;
      }
    }
  }
  return best;
}

static void rv_ex_why(const RvExFn *f, int objective, char *out,
                      size_t size) {
  int small = rv_ex_rival(f, 1);
  int light = rv_ex_rival(f, 0);
  const RvFact *plain = rv_fact_find(RV_FACT_CANDIDATE, f->fn);
  long long b = rv_ex_bytes(f, f->winner);
  long long w = rv_ex_weight(f, f->winner);
  if (plain) {
    snprintf(out, size, "kept because a profile was given and the plain "
                        "build's choice stands; the profile would take %s",
             rm_order_name((int)plain->v[1]));
  } else if (small < 0 && light < 0) {
    snprintf(out, size, "no other form is smaller or lighter");
  } else if (objective == RM_OBJECTIVE_SIZE && small < 0) {
    snprintf(out, size, "the smallest; --objective size takes the fewest "
                        "bytes");
  } else if (objective == RM_OBJECTIVE_SPEED && light < 0) {
    snprintf(out, size, "the lightest; --objective speed takes the fewest "
                        "estimated cycles");
  } else if (small >= 0) {
    snprintf(out, size,
             "%s is %lld bytes smaller and %lld cycles slower; the %s "
             "objective weighs bytes against cycles and this form costs "
             "less",
             rm_order_name(small), b - rv_ex_bytes(f, small),
             rv_ex_cycles(rv_ex_weight(f, small) - w),
             rv_ex_objective_name(objective));
  } else {
    snprintf(out, size,
             "%s is %lld cycles faster and %lld bytes larger; the %s "
             "objective weighs bytes against cycles and this form costs "
             "less",
             rm_order_name(light), rv_ex_cycles(w - rv_ex_weight(f, light)),
             rv_ex_bytes(f, light) - b, rv_ex_objective_name(objective));
  }
}

static void rv_ex_frame(const RvExFn *f) {
  char text[200];
  long long saved = f->shape ? f->shape->v[4] : 0;
  int routine = rv_fact_find(RV_FACT_ROUTINE, f->fn) != NULL;
  if (!f->shape) {
    return;
  }
  if (saved == 0) {
    snprintf(text, sizeof(text), "%lld bytes of stack, no registers saved",
             f->shape->v[5]);
  } else {
    snprintf(text, sizeof(text), "%lld bytes of stack, %lld register%s saved%s",
             f->shape->v[5], saved, saved == 1 ? "" : "s",
             routine ? " through the shared save routine"
                     : " by its own stores");
  }
  rv_ex_line("frame", text);
}

static void rv_ex_loops(const RvExFn *f) {
  char text[200];
  if (!f->shape || (f->shape->v[1] == 0 && f->shape->v[2] == 0)) {
    return;
  }
  snprintf(text, sizeof(text),
           "%lld with a count known at compile time, %lld whose count is "
           "not known, so the estimate guesses its trips",
           f->shape->v[1], f->shape->v[2]);
  rv_ex_line("loops", text);
}

static void rv_ex_checks(const RvExFn *f) {
  const RvFact *kept = rv_fact_find(RV_FACT_CHECKS_KEPT, f->fn);
  char text[96];
  if (kept) {
    snprintf(text, sizeof(text), "%lld left in the code", kept->v[0]);
    rv_ex_line("run-time checks", text);
  }
}

static void rv_ex_profile(const RvExFn *f) {
  const RvFact *ignored = rv_fact_find(RV_FACT_PROFILE, f->fn);
  const RpFunc *measured =
      riscv_profile_wanted() ? riscv_profile_function(f->fn) : NULL;
  char text[200];
  if (ignored && ignored->text) {
    rv_ex_line("profile not used", ignored->text);
  }
  if (measured && measured->calls > 0) {
    snprintf(text, sizeof(text),
             "%lld call%s, %lld cycles in all, %lld a call, beside the "
             "estimate of %lld",
             (long long)measured->calls, measured->calls == 1 ? "" : "s",
             (long long)measured->cycles,
             (long long)(measured->cycles / measured->calls),
             f->shape ? rv_ex_cycles(f->shape->v[6]) : 0);
    rv_ex_line("measured", text);
  }
}

static int rv_ex_load(RvExFn *f, const RvFact *code) {
  memset(f, 0, sizeof(*f));
  f->fn = code->fn;
  f->code = code;
  f->lower = rv_fact_find(RV_FACT_LOWER, code->fn);
  f->weights = rv_fact_find(RV_FACT_WEIGHTS, code->fn);
  f->shape = rv_fact_find(RV_FACT_SHAPE, code->fn);
  if (f->lower && f->lower->v[0] == 1 &&
      f->lower->count >= 3 + RM_ORDER_COUNT) {
    const RvFact *final = rv_fact_find(RV_FACT_FINAL, code->fn);
    f->winner = final ? (int)final->v[0] : (int)f->lower->v[1];
    if (f->winner < 0 || f->winner >= RM_ORDER_COUNT) {
      f->winner = (int)f->lower->v[1];
    }
    return 1;
  }
  return 0;
}

static void rv_ex_function_text(const RvFact *code, int objective) {
  RvExFn f;
  char text[400];
  int optimized = rv_ex_load(&f, code);
  ir_explain_emit("  %s%s%s: %lld bytes, %lld instructions", RV_EX_BOLD,
                  code->fn, RV_EX_RESET, code->v[1], code->v[2]);
  if (optimized && f.shape) {
    ir_explain_emit(", estimated cost %lld cycles",
                    rv_ex_cycles(f.shape->v[6]));
  }
  ir_explain_emit("\n");
  if (!optimized) {
    rv_ex_line("form", f.lower && f.lower->text
                           ? f.lower->text
                           : "built without the register-allocating backend");
    return;
  }
  snprintf(text, sizeof(text), "%s, %lld bytes, %lld cycles",
           rm_order_name(f.winner), rv_ex_bytes(&f, f.winner),
           rv_ex_cycles(rv_ex_weight(&f, f.winner)));
  rv_ex_line("form", text);
  rv_ex_alternatives(&f);
  rv_ex_why(&f, objective, text, sizeof(text));
  rv_ex_line("why", text);
  rv_ex_frame(&f);
  riscv_explain_saves(f.fn, rv_fact_find(RV_FACT_ROUTINE, f.fn) != NULL);
  rv_ex_loops(&f);
  riscv_explain_loops(f.fn, rv_ex_core_name());
  riscv_explain_reasons(f.fn, f.winner);
  rv_ex_checks(&f);
  rv_ex_profile(&f);
}

static void rv_ex_caller(const char *alt, char *out, size_t size) {
  const char *tilde = strchr(alt, '~');
  size_t n = tilde ? (size_t)(tilde - alt) : strlen(alt);
  snprintf(out, size, "%.*s", (int)n, alt);
}

static void rv_ex_inline_text(const RvFact *f) {
  char caller[128];
  int taken = f->text && strncmp(f->text, "copy", 4) == 0;
  double share = (double)f->v[8] / 10000.0;
  rv_ex_caller(f->fn, caller, sizeof(caller));
  ir_explain_emit("  %scalls in %s%s (copy %s): %s\n", RV_EX_BOLD, caller,
                  RV_EX_RESET, f->fn, taken ? "inlined" : "kept as calls");
  ir_explain_emit("      %s\\_ reason: inlining them makes the program %lld "
                  "bytes %s (%lld to %lld) and its estimated cycles %.1f%% "
                  "%s%s\n",
                  RV_EX_DIM,
                  f->v[2] >= f->v[1] ? f->v[2] - f->v[1] : f->v[1] - f->v[2],
                  f->v[2] >= f->v[1] ? "larger" : "smaller", f->v[1], f->v[2],
                  share < 0 ? -share : share, share >= 0 ? "fewer" : "more",
                  RV_EX_RESET);
  if (!taken && f->v[10] != RM_OBJECTIVE_SPEED && f->v[8] > 0 && f->v[11]) {
    ir_explain_emit("      %s\\_ fix: build with --objective speed, which "
                    "takes any copy that saves cycles%s\n",
                    RV_EX_DIM, RV_EX_RESET);
  }
}

static void rv_ex_scalar_note(void) {
  if (mtlc_target_riscv_extensions() & RISCV_EXT_ZVE32X) {
    ir_explain_emit("  %sthe ISA has a vector unit: each loop the report "
                    "calls a RISC-V vector loop runs as length-agnostic V "
                    "code, sets vl with vsetvli each trip and works at any "
                    "VLEN; everything else is scalar%s\n",
                    RV_EX_DIM, RV_EX_RESET);
    return;
  }
  ir_explain_emit("  %sthe code is scalar: the ISA names no vector "
                  "extension, so the vector widths and port timings of the "
                  "x86-64 report do not apply%s\n",
                  RV_EX_DIM, RV_EX_RESET);
}

static void rv_ex_checks_note(void) {
  const RvFact *checks = rv_fact_find(RV_FACT_CHECKS, NULL);
  if (checks) {
    ir_explain_emit("  run-time checks: %lld emitted for bounds and null "
                    "pointers before the range analysis\n",
                    checks->v[0]);
  } else if (!g_rv_safe) {
    ir_explain_emit("  run-time checks: none; explain builds with --release, "
                    "which makes no bounds or null checks. Add --safe to "
                    "keep them and see which survive\n");
  }
}

static void rv_ex_stack_text(void) {
  const RvFact *stack = rv_fact_find(RV_FACT_STACK, NULL);
  if (!stack) {
    return;
  }
  if (!stack->v[0]) {
    ir_explain_emit("  stack: no proven bound: %s\n",
                    stack->text ? stack->text : "");
    return;
  }
  ir_explain_emit("  stack: at most %lld bytes, proven (main %lld%s%s; "
                  "interrupts %lld)\n",
                  stack->v[1], stack->v[2],
                  stack->text && stack->text[0] ? ", deepest chain " : "",
                  stack->text ? stack->text : "", stack->v[3]);
}

static void rv_ex_header(int objective) {
  ir_explain_print_header("RISC-V backend");
  ir_explain_emit("  %s%s%s, objective %s%s; cycles are estimates from the "
                  "%s core cost table\n",
                  mtlc_target()->triple, g_rv_board ? ", board " : "",
                  g_rv_board ? g_rv_board : "",
                  rv_ex_objective_name(objective),
                  objective == RM_OBJECTIVE_BALANCED ? " (the default)" : "",
                  rv_ex_core_name());
  rv_ex_scalar_note();
  if (riscv_profile_wanted()) {
    ir_explain_emit("  a profile was given: functions it covers are "
                    "weighed by its measured counts\n");
  }
  rv_ex_checks_note();
  riscv_explain_program_notes();
  rv_ex_stack_text();
  ir_explain_emit("\n");
}

static void rv_ex_text(int objective) {
  size_t i;
  rv_ex_header(objective);
  for (i = 0; i < rv_fact_count(); i++) {
    const RvFact *f = rv_fact_at(i);
    if (f->kind == RV_FACT_CODE) {
      rv_ex_function_text(f, objective);
    }
  }
  for (i = 0; i < rv_fact_count(); i++) {
    const RvFact *f = rv_fact_at(i);
    if (f->kind == RV_FACT_INLINE && f->fn) {
      rv_ex_inline_text(f);
    }
  }
  ir_explain_emit("\n");
}

static void rv_ex_json_forms(const RvExFn *f) {
  int k;
  int first = 1;
  ir_explain_json_raw(",\"form\":");
  ir_explain_json_str(rm_order_name(f->winner));
  ir_explain_json_raw(",\"forms\":[");
  for (k = 0; k < RM_ORDER_COUNT; k++) {
    if (rv_ex_bytes(f, k) < 0) {
      continue;
    }
    ir_explain_json_raw("%s{\"name\":", first ? "" : ",");
    ir_explain_json_str(rm_order_name(k));
    ir_explain_json_raw(",\"bytes\":%lld,\"weight\":%lld,\"cycles\":%lld}",
                        rv_ex_bytes(f, k), rv_ex_weight(f, k),
                        rv_ex_cycles(rv_ex_weight(f, k)));
    first = 0;
  }
  ir_explain_json_raw("]");
}

static void rv_ex_json_measured(const char *fn) {
  const RpFunc *measured =
      riscv_profile_wanted() ? riscv_profile_function(fn) : NULL;
  if (measured && measured->calls > 0) {
    ir_explain_json_raw(",\"measuredCalls\":%lld,\"measuredCycles\":%lld",
                        (long long)measured->calls,
                        (long long)measured->cycles);
  }
}

static void rv_ex_json_shape(const RvExFn *f) {
  const RvFact *kept = rv_fact_find(RV_FACT_CHECKS_KEPT, f->fn);
  const RvFact *field = rv_fact_find(RV_FACT_FIELD, f->fn);
  if (f->shape) {
    ir_explain_json_raw(",\"frameBytes\":%lld,\"savedRegisters\":%lld,"
                        "\"saveRoutine\":%s,\"calls\":%lld,"
                        "\"loopsKnown\":%lld,\"loopsUnknown\":%lld,"
                        "\"weight\":%lld,\"cycles\":%lld",
                        f->shape->v[5], f->shape->v[4],
                        rv_fact_find(RV_FACT_ROUTINE, f->fn) ? "true"
                                                             : "false",
                        f->shape->v[3], f->shape->v[1], f->shape->v[2],
                        f->shape->v[6], rv_ex_cycles(f->shape->v[6]));
  }
  ir_explain_json_raw(",\"checksKept\":%lld,\"fieldsRewritten\":%lld",
                      kept ? kept->v[0] : 0, field ? field->v[0] : 0);
  rv_ex_json_measured(f->fn);
}

static void rv_ex_json_function(const RvFact *code, int objective,
                                int first) {
  RvExFn f;
  char why[400];
  int optimized = rv_ex_load(&f, code);
  ir_explain_json_raw("%s{\"fn\":", first ? "" : ",");
  ir_explain_json_str(code->fn);
  ir_explain_json_raw(",\"line\":%lld,\"offset\":%lld,\"bytes\":%lld,"
                      "\"instructions\":%lld,\"optimized\":%s",
                      code->v[3], code->v[0], code->v[1], code->v[2],
                      optimized ? "true" : "false");
  riscv_explain_loops_json(code->fn, code->v[0]);
  if (optimized) {
    rv_ex_json_forms(&f);
    rv_ex_why(&f, objective, why, sizeof(why));
    ir_explain_json_raw(",\"why\":");
    ir_explain_json_str(why);
    rv_ex_json_shape(&f);
    riscv_explain_reasons_json(code->fn, f.winner);
  } else {
    ir_explain_json_raw(",\"why\":");
    ir_explain_json_str(f.lower ? f.lower->text : NULL);
  }
  ir_explain_json_raw("}");
}

static void rv_ex_json_inline(const RvFact *f, int first) {
  char caller[128];
  rv_ex_caller(f->fn, caller, sizeof(caller));
  ir_explain_json_raw("%s{\"caller\":", first ? "" : ",");
  ir_explain_json_str(caller);
  ir_explain_json_raw(",\"copy\":");
  ir_explain_json_str(f->fn);
  ir_explain_json_raw(",\"verdict\":");
  ir_explain_json_str(f->text);
  ir_explain_json_raw(",\"bytesBefore\":%lld,\"bytesAfter\":%lld,"
                      "\"runs\":%lld,\"programShare\":%.4f,"
                      "\"takenAtSpeed\":%s}",
                      f->v[1], f->v[2], f->v[0], (double)f->v[8] / 1000000.0,
                      f->v[8] > 0 && f->v[11] ? "true" : "false");
}

static void rv_ex_json_program(void) {
  const RvFact *stack = rv_fact_find(RV_FACT_STACK, NULL);
  const RvFact *checks = rv_fact_find(RV_FACT_CHECKS, NULL);
  const RvFact *saves = rv_fact_find(RV_FACT_SAVES, NULL);
  ir_explain_json_raw(",\"checksEmitted\":%lld,\"saveRoutines\":%lld",
                      checks ? checks->v[0] : 0, saves ? saves->v[0] : 0);
  if (stack) {
    ir_explain_json_raw(",\"stack\":{\"bounded\":%s,\"need\":%lld,"
                        "\"main\":%lld,\"interrupt\":%lld,\"chain\":",
                        stack->v[0] ? "true" : "false", stack->v[1],
                        stack->v[2], stack->v[3]);
    ir_explain_json_str(stack->text);
    ir_explain_json_raw("}");
  }
}

static void rv_ex_json(int objective) {
  size_t i;
  int first = 1;
  ir_explain_json_raw(",\"riscv\":{\"target\":");
  ir_explain_json_str(mtlc_target()->triple);
  ir_explain_json_raw(",\"board\":");
  ir_explain_json_str(g_rv_board);
  ir_explain_json_raw(",\"objective\":");
  ir_explain_json_str(rv_ex_objective_name(objective));
  ir_explain_json_raw(",\"core\":");
  ir_explain_json_str(rv_ex_core_name());
  ir_explain_json_raw(",\"profile\":%s", riscv_profile_wanted() ? "true"
                                                                 : "false");
  rv_ex_json_program();
  ir_explain_json_raw(",\"functions\":[");
  for (i = 0; i < rv_fact_count(); i++) {
    const RvFact *f = rv_fact_at(i);
    if (f->kind == RV_FACT_CODE) {
      rv_ex_json_function(f, objective, first);
      first = 0;
    }
  }
  ir_explain_json_raw("],\"inlining\":[");
  first = 1;
  for (i = 0; i < rv_fact_count(); i++) {
    const RvFact *f = rv_fact_at(i);
    if (f->kind == RV_FACT_INLINE && f->fn) {
      rv_ex_json_inline(f, first);
      first = 0;
    }
  }
  ir_explain_json_raw("]}");
}

static void riscv_explain_write(void) {
  int objective = rm_objective();
  rv_ex_json(objective);
  rv_ex_text(objective);
}

void riscv_explain_flush(void) {
  if (!ir_explain_enabled()) {
    rv_facts_clear();
    return;
  }
  ir_explain_set_backend_writer(riscv_explain_write);
  ir_explain_backend_flush();
  ir_explain_set_backend_writer(NULL);
  rv_facts_clear();
}
