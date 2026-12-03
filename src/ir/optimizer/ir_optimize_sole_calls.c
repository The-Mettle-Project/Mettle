#include "ir_optimize_internal.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  const IRFunction *function;
  size_t index;
} IRSoleEntry;

typedef struct {
  IRSoleEntry *by_name;
  size_t count;
  size_t *calls;
  unsigned char *pinned;
  unsigned char *live;
} IRSoleGraph;

static int ir_sole_entry_order(const void *a, const void *b) {
  const IRSoleEntry *x = a;
  const IRSoleEntry *y = b;
  return strcmp(x->function->name, y->function->name);
}

static long ir_sole_find(const IRSoleGraph *g, const char *name) {
  size_t lo = 0;
  size_t hi = g->count;
  while (name && lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    int c = strcmp(g->by_name[mid].function->name, name);
    if (c == 0) {
      return (long)g->by_name[mid].index;
    }
    if (c < 0) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  return -1;
}

static int ir_sole_word_in(const char *text, const char *name) {
  size_t n = name ? strlen(name) : 0;
  for (const char *at = text && n ? strstr(text, name) : NULL; at;
       at = strstr(at + 1, name)) {
    int before = at > text && (isalnum((unsigned char)at[-1]) ||
                               at[-1] == '_' || at[-1] == '.');
    int after = isalnum((unsigned char)at[n]) || at[n] == '_';
    if (!before && !after) {
      return 1;
    }
  }
  return 0;
}

static void ir_sole_pin_name(IRSoleGraph *g, const char *name) {
  long at = ir_sole_find(g, name);
  if (at >= 0) {
    g->pinned[at] = 1;
  }
}

static void ir_sole_pin_operand(IRSoleGraph *g, const IROperand *op) {
  if (op->kind == IR_OPERAND_SYMBOL) {
    ir_sole_pin_name(g, op->name);
  }
}

static void ir_sole_pin_asm(IRSoleGraph *g, const IRProgram *program,
                            const char *text) {
  for (size_t f = 0; f < g->count; f++) {
    const IRFunction *fn = program->functions[f];
    if (fn && fn->name && ir_sole_word_in(text, fn->name)) {
      g->pinned[f] = 1;
    }
  }
  for (size_t s = 0; s < program->module_symbol_count; s++) {
    const IRModuleSymbol *sym = &program->module_symbols[s];
    if (sym->link_name && ir_sole_word_in(text, sym->link_name)) {
      ir_sole_pin_name(g, sym->name);
    }
  }
}

static void ir_sole_scan_instruction(IRSoleGraph *g, const IRProgram *program,
                                     const IRInstruction *in) {
  if (in->op == IR_OP_INLINE_ASM) {
    ir_sole_pin_asm(g, program, in->text);
  } else if (in->op != IR_OP_CALL && in->text) {
    ir_sole_pin_name(g, in->text);
  }
  ir_sole_pin_operand(g, &in->dest);
  ir_sole_pin_operand(g, &in->lhs);
  ir_sole_pin_operand(g, &in->rhs);
  for (size_t k = 0; k < in->argument_count; k++) {
    ir_sole_pin_operand(g, &in->arguments[k]);
  }
}

static void ir_sole_pin_roots(IRSoleGraph *g, const IRProgram *program) {
  for (size_t f = 0; f < g->count; f++) {
    const IRFunction *fn = program->functions[f];
    if (!fn) {
      continue;
    }
    if (strcmp(fn->name, "main") == 0 || fn->is_naked || fn->is_interrupt ||
        fn->is_kernel || fn->rewrite_role || fn->alternative_of) {
      g->pinned[f] = 1;
    }
    for (size_t i = 0; i < fn->instruction_count; i++) {
      ir_sole_scan_instruction(g, program, &fn->instructions[i]);
    }
  }
  for (size_t s = 0; s < program->module_symbol_count; s++) {
    const IRModuleSymbol *sym = &program->module_symbols[s];
    if (sym->link_name && sym->name && strcmp(sym->link_name, sym->name)) {
      ir_sole_pin_name(g, sym->name);
    }
    ir_sole_pin_name(g, sym->init_symbol_ref);
    for (size_t r = 0; r < sym->init_reloc_count; r++) {
      ir_sole_pin_name(g, sym->init_relocs[r].symbol);
    }
  }
}

static int ir_sole_mark_live(IRSoleGraph *g, const IRProgram *program) {
  size_t *stack = malloc((g->count + 1) * sizeof(size_t));
  size_t depth = 0;
  if (!stack) {
    return 0;
  }
  for (size_t f = 0; f < g->count; f++) {
    if (g->pinned[f] && program->functions[f]) {
      g->live[f] = 1;
      stack[depth++] = f;
    }
  }
  while (depth > 0) {
    const IRFunction *fn = program->functions[stack[--depth]];
    for (size_t i = 0; i < fn->instruction_count; i++) {
      const IRInstruction *in = &fn->instructions[i];
      long at = in->op == IR_OP_CALL ? ir_sole_find(g, in->text) : -1;
      if (at >= 0 && !g->live[at]) {
        g->live[at] = 1;
        stack[depth++] = (size_t)at;
      }
    }
  }
  free(stack);
  return 1;
}

static void ir_sole_count_calls(IRSoleGraph *g, const IRProgram *program) {
  for (size_t f = 0; f < g->count; f++) {
    const IRFunction *fn = program->functions[f];
    for (size_t i = 0; fn && g->live[f] && i < fn->instruction_count; i++) {
      const IRInstruction *in = &fn->instructions[i];
      long at = in->op == IR_OP_CALL ? ir_sole_find(g, in->text) : -1;
      if (at >= 0) {
        g->calls[at]++;
      }
    }
  }
}

static void ir_sole_graph_free(IRSoleGraph *g) {
  free(g->by_name);
  free(g->calls);
  free(g->pinned);
  free(g->live);
}

static int ir_sole_graph_build(IRSoleGraph *g, const IRProgram *program) {
  size_t n = program->function_count;
  memset(g, 0, sizeof(*g));
  g->by_name = calloc(n + 1, sizeof(IRSoleEntry));
  g->calls = calloc(n + 1, sizeof(size_t));
  g->pinned = calloc(n + 1, 1);
  g->live = calloc(n + 1, 1);
  if (!g->by_name || !g->calls || !g->pinned || !g->live) {
    return 0;
  }
  size_t named = 0;
  for (size_t f = 0; f < n; f++) {
    const IRFunction *fn = program->functions[f];
    if (fn && fn->name) {
      g->by_name[named].function = fn;
      g->by_name[named].index = f;
      named++;
    } else {
      g->pinned[f] = 1;
    }
  }
  qsort(g->by_name, named, sizeof(IRSoleEntry), ir_sole_entry_order);
  g->count = named;
  if (named != n) {
    return 0;
  }
  ir_sole_pin_roots(g, program);
  if (!ir_sole_mark_live(g, program)) {
    return 0;
  }
  ir_sole_count_calls(g, program);
  return 1;
}

int ir_sole_calls_collect(const IRProgram *program, const IRFunction ***out,
                          size_t *out_count) {
  IRSoleGraph g;
  *out = NULL;
  *out_count = 0;
  if (!program || program->function_count == 0) {
    return 1;
  }
  int ok = ir_sole_graph_build(&g, program);
  int has_main = ok && ir_sole_find(&g, "main") >= 0;
  const IRFunction **sole = calloc(program->function_count, sizeof(*sole));
  size_t count = 0;
  for (size_t f = 0; has_main && sole && f < g.count; f++) {
    if (!g.pinned[f] && g.live[f] && g.calls[f] == 1) {
      sole[count++] = program->functions[f];
    }
  }
  ir_sole_graph_free(&g);
  if (!sole) {
    return 0;
  }
  *out = sole;
  *out_count = count;
  return 1;
}

int ir_sole_calls_has(const IRFunction *const *sole, size_t count,
                      const IRFunction *function) {
  for (size_t i = 0; sole && i < count; i++) {
    if (sole[i] == function) {
      return 1;
    }
  }
  return 0;
}
