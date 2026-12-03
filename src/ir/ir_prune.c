#include "ir_prune.h"

#include "ir_soft_float_internal.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
  IRProgram *program;
  IRPruneAliases aliases;
  IRPruneAliases call_aliases;
  SfNames index;
  unsigned char *reached;
  size_t *work;
  size_t work_count;
  int floats;
  int floats_rooted;
} PrReach;

static const char *const pr_float_prefixes[] = {
    "__mettle_f32_", "__mettle_f64_", "__mettle_f16_", "__mettle_bf16_"};

static const char *const pr_runtime_prefixes[] = {
    "mettle_safety_", "mettle_profile_", "mettle_trace_",
    "mettle_parallel_range"};

static const char *const pr_runtime_calls[] = {"main", "_start", "memcmp",
                                                "mettle_bare_args"};

#define PR_COUNT(list) (sizeof(list) / sizeof((list)[0]))

static int pr_has_prefix(const char *name, const char *const *prefixes,
                         size_t count) {
  size_t i;
  for (i = 0; name && i < count; i++) {
    if (strncmp(name, prefixes[i], strlen(prefixes[i])) == 0) {
      return 1;
    }
  }
  return 0;
}

static int pr_is_soft_float(const char *name) {
  return name && (strstr(name, "__mettle_sf_") ||
                  pr_has_prefix(name, pr_float_prefixes,
                                PR_COUNT(pr_float_prefixes)));
}

static int pr_slot(const PrReach *r, const char *name) {
  int at = name ? sf_names_find(&r->index, name) : -1;
  return at < 0 ? -1 : r->index.bits[at];
}

static void pr_reach_function(PrReach *r, const char *name) {
  int which = pr_slot(r, name);
  if (which >= 0 && !r->reached[which]) {
    r->reached[which] = 1;
    r->work[r->work_count++] = (size_t)which;
  }
}

static void pr_reach_link(PrReach *r, const char *name) {
  const char *aliases[4];
  size_t count;
  size_t i;
  pr_reach_function(r, name);
  count = r->aliases ? r->aliases(name, aliases, PR_COUNT(aliases)) : 0;
  for (i = 0; i < count; i++) {
    pr_reach_function(r, aliases[i]);
  }
}

static void pr_reach_call_alias(PrReach *r, const char *name) {
  const char *aliases[4];
  size_t count;
  size_t i;
  count = r->call_aliases ? r->call_aliases(name, aliases, PR_COUNT(aliases))
                          : 0;
  for (i = 0; i < count; i++) {
    pr_reach_function(r, aliases[i]);
  }
}

static void pr_reach_name_as(PrReach *r, const char *name, int call) {
  const IRModuleSymbol *symbol;
  int external;
  if (!name || !name[0]) {
    return;
  }
  pr_reach_link(r, name);
  symbol = ir_program_lookup_symbol(r->program, name);
  external = symbol && symbol->kind == IR_MODSYM_FUNCTION && symbol->is_extern;
  if (call || external) {
    pr_reach_call_alias(r, name);
  }
  if (symbol && symbol->kind == IR_MODSYM_FUNCTION && symbol->link_name &&
      strcmp(symbol->link_name, name) != 0) {
    pr_reach_link(r, symbol->link_name);
    if (call || external) {
      pr_reach_call_alias(r, symbol->link_name);
    }
  }
}

static void pr_reach_name(PrReach *r, const char *name) {
  pr_reach_name_as(r, name, 1);
}

static int pr_name_char(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '$';
}

static void pr_reach_assembly(PrReach *r, const char *text) {
  char name[160];
  while (text && *text) {
    size_t n = 0;
    while (*text && !pr_name_char(*text)) {
      text++;
    }
    while (pr_name_char(text[n])) {
      n++;
    }
    if (n > 0 && n < sizeof(name)) {
      memcpy(name, text, n);
      name[n] = '\0';
      pr_reach_name(r, name);
    }
    text += n;
  }
}

static void pr_reach_operand(PrReach *r, const IROperand *op) {
  if (op->kind == IR_OPERAND_SYMBOL) {
    pr_reach_name_as(r, op->name, 0);
  }
}

static void pr_reach_body(PrReach *r, const IRFunction *fn) {
  size_t i;
  size_t k;
  pr_reach_name(r, fn->reference_twin);
  for (i = 0; i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    if (in->op == IR_OP_INLINE_ASM) {
      pr_reach_assembly(r, in->text);
    } else if (in->op == IR_OP_CALL) {
      pr_reach_name(r, in->text);
    } else if (in->op == IR_OP_BINARY && !in->is_float && in->text &&
               (strcmp(in->text, "/") == 0 || strcmp(in->text, "%") == 0)) {
      pr_reach_name(r, "mettle_check_divide");
    }
    pr_reach_operand(r, &in->dest);
    pr_reach_operand(r, &in->lhs);
    pr_reach_operand(r, &in->rhs);
    for (k = 0; k < in->argument_count; k++) {
      pr_reach_operand(r, &in->arguments[k]);
    }
  }
}

static int pr_always_kept(const IRFunction *fn) {
  return (fn->is_naked && !pr_is_soft_float(fn->name)) || fn->is_interrupt ||
         fn->is_rule || fn->rewrite_role ||
         pr_has_prefix(fn->name, pr_runtime_prefixes,
                       PR_COUNT(pr_runtime_prefixes));
}

static void pr_reach_roots(PrReach *r) {
  IRProgram *program = r->program;
  size_t i;
  size_t k;
  for (i = 0; i < PR_COUNT(pr_runtime_calls); i++) {
    pr_reach_name(r, pr_runtime_calls[i]);
  }
  for (i = 0; i < program->module_symbol_count; i++) {
    const IRModuleSymbol *symbol = &program->module_symbols[i];
    pr_reach_name(r, symbol->init_symbol_ref);
    for (k = 0; k < symbol->init_reloc_count; k++) {
      pr_reach_name(r, symbol->init_relocs[k].symbol);
    }
  }
  for (i = 0; i < program->function_count; i++) {
    const IRFunction *fn = program->functions[i];
    if (fn && fn->name && pr_always_kept(fn)) {
      pr_reach_function(r, fn->name);
    }
  }
}

static void pr_reach_soft_float(PrReach *r) {
  size_t i;
  r->floats_rooted = 1;
  for (i = 0; i < r->program->function_count; i++) {
    const IRFunction *fn = r->program->functions[i];
    if (fn && pr_is_soft_float(fn->name)) {
      pr_reach_function(r, fn->name);
    }
  }
}

static int pr_reach_all(PrReach *r) {
  SfPass pass;
  size_t next = 0;
  memset(&pass, 0, sizeof(pass));
  pass.program = r->program;
  pr_reach_roots(r);
  while (next < r->work_count || (r->floats && !r->floats_rooted)) {
    IRFunction *fn;
    if (next == r->work_count) {
      pr_reach_soft_float(r);
      continue;
    }
    fn = r->program->functions[r->work[next++]];
    if (pr_is_soft_float(fn->name)) {
      r->floats = 1;
    } else if (!r->floats &&
               !sf_function_needs_floats(&pass, fn, &r->floats)) {
      return 0;
    }
    pr_reach_body(r, fn);
  }
  return 1;
}

static int pr_init(PrReach *r, IRProgram *program, IRPruneAliases aliases,
                   IRPruneAliases call_aliases) {
  size_t i;
  memset(r, 0, sizeof(*r));
  r->program = program;
  r->aliases = aliases;
  r->call_aliases = call_aliases;
  r->reached = calloc(program->function_count + 1, 1);
  r->work = calloc(program->function_count + 1, sizeof(*r->work));
  if (!r->reached || !r->work) {
    return 0;
  }
  for (i = 0; i < program->function_count; i++) {
    const IRFunction *fn = program->functions[i];
    if (fn && fn->name && !sf_names_put(&r->index, fn->name, (int)i, NULL)) {
      return 0;
    }
  }
  return 1;
}

static void pr_free(PrReach *r) {
  sf_names_free(&r->index);
  free(r->reached);
  free(r->work);
}

static int pr_keeps(const PrReach *r, const IRFunction *fn, int mode) {
  int which;
  if (!fn || !fn->name) {
    return 1;
  }
  if (mode == IR_PRUNE_SOFT_FLOAT_ONLY && !pr_is_soft_float(fn->name)) {
    return 1;
  }
  which = pr_slot(r, fn->name);
  return which < 0 || r->reached[which];
}

int ir_prune_unreached(IRProgram *program, IRPruneAliases aliases,
                       IRPruneAliases call_aliases, int mode) {
  PrReach r;
  size_t kept = 0;
  size_t i;
  int ok;
  if (!program || program->function_count == 0) {
    return 1;
  }
  ok = pr_init(&r, program, aliases, call_aliases) && pr_reach_all(&r);
  for (i = 0; ok && i < program->function_count; i++) {
    IRFunction *fn = program->functions[i];
    if (pr_keeps(&r, fn, mode)) {
      program->functions[kept++] = fn;
    } else {
      ir_function_destroy(fn);
    }
  }
  if (ok) {
    program->function_count = kept;
  }
  pr_free(&r);
  return ok;
}

int ir_prune_reaches(IRProgram *program, IRPruneAliases aliases,
                     IRPruneAliases call_aliases, const char *name,
                     int *reached) {
  PrReach r;
  int which;
  int ok;
  *reached = 0;
  if (!program || program->function_count == 0) {
    return 1;
  }
  ok = pr_init(&r, program, aliases, call_aliases) && pr_reach_all(&r);
  which = ok ? pr_slot(&r, name) : -1;
  *reached = which >= 0 && r.reached[which];
  pr_free(&r);
  return ok;
}
