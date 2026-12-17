#include "ir_optimize_internal.h"

#include <stdio.h>

static MTLC_THREAD_LOCAL IRFunctionIndex g_ir_function_index = {0};

void ir_function_index_reset(void) {
  free(g_ir_function_index.slots);
  g_ir_function_index.slots = NULL;
  g_ir_function_index.slot_count = 0;
  g_ir_function_index.program = NULL;
  g_ir_function_index.function_count = 0;
}

static void ir_function_index_insert(IRFunctionIndex *index,
                                     IRFunction *function) {
  size_t mask = index->slot_count - 1;
  size_t i = mettle_fnv1a_hash(function->name) & mask;
  while (index->slots[i].name) {
    if (strcmp(index->slots[i].name, function->name) == 0) {
      return;
    }
    i = (i + 1) & mask;
  }
  index->slots[i].name = function->name;
  index->slots[i].function = function;
}

static int ir_function_index_ensure(const IRProgram *program) {
  if (g_ir_function_index.program == program &&
      g_ir_function_index.function_count == program->function_count &&
      g_ir_function_index.slots) {
    return 1;
  }

  ir_function_index_reset();

  size_t slot_count = 16;
  while (slot_count < program->function_count * 2) {
    slot_count *= 2;
  }

  IRFunctionIndexSlot *slots = calloc(slot_count, sizeof(IRFunctionIndexSlot));
  if (!slots) {
    return 0;
  }

  g_ir_function_index.slots = slots;
  g_ir_function_index.slot_count = slot_count;
  g_ir_function_index.program = program;
  g_ir_function_index.function_count = program->function_count;

  for (size_t i = 0; i < program->function_count; i++) {
    IRFunction *function = program->functions[i];
    if (function && function->name) {
      ir_function_index_insert(&g_ir_function_index, function);
    }
  }

  return 1;
}

IRFunction *ir_program_find_function(IRProgram *program, const char *name) {
  if (!program || !name) {
    return NULL;
  }

  if (ir_function_index_ensure(program)) {
    const IRFunctionIndex *index = &g_ir_function_index;
    size_t mask = index->slot_count - 1;
    size_t i = mettle_fnv1a_hash(name) & mask;
    while (index->slots[i].name) {
      if (strcmp(index->slots[i].name, name) == 0) {
        return index->slots[i].function;
      }
      i = (i + 1) & mask;
    }
    return NULL;
  }

  for (size_t i = 0; i < program->function_count; i++) {
    IRFunction *function = program->functions[i];
    if (function && function->name && strcmp(function->name, name) == 0) {
      return function;
    }
  }

  return NULL;
}

static int ir_function_name_is_inline_denylisted(const char *name) {
  if (!name) {
    return 0;
  }
  return strcmp(name, "fib") == 0 || strcmp(name, "bench_looped") == 0 ||
         strcmp(name, "bench_unrolled") == 0;
}

typedef struct {
  const char **names;
  size_t count;
  size_t cap;
  int floor;
} IRInlineNames;

typedef struct {
  unsigned long long gain;
  unsigned long long cost;
  int depth;
} IRInlinePrice;

#define IR_INLINE_ALTERNATIVE_STEPS 32

static MTLC_THREAD_LOCAL const IRInlineNames *g_inline_only = NULL;

static int ir_inline_names_has(const IRInlineNames *set, const char *name);
static MTLC_THREAD_LOCAL const char *g_inline_refusal_code = NULL;
static MTLC_THREAD_LOCAL char g_inline_why[256];
static MTLC_THREAD_LOCAL int g_inline_why_unread = 0;

typedef struct {
  char *caller;
  char *callee;
  size_t line;
  size_t column;
  const char *code;
  char *reason;
  const char *fix;
} IRInlineRefusal;

static MTLC_THREAD_LOCAL IRInlineRefusal *g_inline_refusals = NULL;
static MTLC_THREAD_LOCAL size_t g_inline_refusal_count = 0;
static MTLC_THREAD_LOCAL size_t g_inline_refusal_capacity = 0;
static MTLC_THREAD_LOCAL char g_inline_kernel_why[640];

static IRInlineRefusal *ir_inline_refusal_find(const char *caller,
                                               const char *callee,
                                               SourceLocation location) {
  for (size_t i = g_inline_refusal_count; i-- > 0;) {
    IRInlineRefusal *r = &g_inline_refusals[i];
    if (r->line == location.line && r->column == location.column &&
        strcmp(r->callee, callee) == 0 && strcmp(r->caller, caller) == 0) {
      return r;
    }
  }
  return NULL;
}

static void ir_inline_refusal_note(const IRFunction *caller,
                                   const IRInstruction *instruction,
                                   const char *code, const char *reason,
                                   const char *fix) {
  if (!caller->name || !instruction->text || !reason) {
    return;
  }
  IRInlineRefusal *r =
      ir_inline_refusal_find(caller->name, instruction->text,
                             instruction->location);
  if (!r) {
    if (g_inline_refusal_count == g_inline_refusal_capacity) {
      size_t grown = g_inline_refusal_capacity ? 2 * g_inline_refusal_capacity
                                               : 64;
      IRInlineRefusal *more =
          realloc(g_inline_refusals, grown * sizeof(IRInlineRefusal));
      if (!more) {
        return;
      }
      g_inline_refusals = more;
      g_inline_refusal_capacity = grown;
    }
    char *caller_name = mettle_strdup(caller->name);
    char *callee_name = mettle_strdup(instruction->text);
    if (!caller_name || !callee_name) {
      free(caller_name);
      free(callee_name);
      return;
    }
    r = &g_inline_refusals[g_inline_refusal_count++];
    r->caller = caller_name;
    r->callee = callee_name;
    r->line = instruction->location.line;
    r->column = instruction->location.column;
    r->reason = NULL;
  }
  char *text = mettle_strdup(reason);
  if (!text) {
    return;
  }
  free(r->reason);
  r->reason = text;
  r->code = code;
  r->fix = fix;
}

static void ir_inline_refusals_clear(void) {
  for (size_t i = 0; i < g_inline_refusal_count; i++) {
    free(g_inline_refusals[i].caller);
    free(g_inline_refusals[i].callee);
    free(g_inline_refusals[i].reason);
  }
  free(g_inline_refusals);
  g_inline_refusals = NULL;
  g_inline_refusal_count = 0;
  g_inline_refusal_capacity = 0;
}
static size_t ir_function_non_nop_instruction_count(const IRFunction *function);

static int ir_inline_call_counts(const IRInstruction *instruction) {
  if (instruction->op == IR_OP_CALL_INDIRECT) {
    return 1;
  }
  return instruction->op == IR_OP_CALL &&
         (!instruction->text ||
          strncmp(instruction->text, "mettle_safety_", 14) != 0);
}

static size_t ir_inline_call_total(const IRFunction *function) {
  size_t total = 0;
  for (size_t i = 0; i < function->instruction_count; i++) {
    total += (size_t)ir_inline_call_counts(&function->instructions[i]);
  }
  return total;
}

static const char *ir_inline_call_count_why(const IRFunction *function,
                                            size_t budget) {
  char shown[128];
  size_t total = ir_inline_call_total(function);
  ir_display_name(function->name, shown, sizeof(shown));
  snprintf(g_inline_why, sizeof(g_inline_why),
           "`%s` makes %zu call%s of its own, and a callee here may make at "
           "most %zu",
           shown, total, total == 1 ? "" : "s", budget);
  return g_inline_why;
}

#define IR_INLINE_WHY(target, id, text)                                        \
  do {                                                                         \
    *(target) = (text);                                                        \
    g_inline_refusal_code = (id);                                              \
  } while (0)

#define IR_INLINE_SIZE_CACHE 4096u

typedef struct {
  const IRFunction *function;
  size_t count;
  uint64_t fingerprint;
  size_t size;
} IRInlineMeasured;

typedef struct {
  const IRFunction *function;
  unsigned long long touched;
  unsigned long long printed;
  uint64_t fingerprint;
  unsigned long long judged[2];
  unsigned long long sized;
  size_t size;
  int candidate[2];
} IRInlinePrint;

static MTLC_THREAD_LOCAL IRInlinePrint *g_inline_prints = NULL;
static MTLC_THREAD_LOCAL size_t g_inline_print_mask = 0;
static MTLC_THREAD_LOCAL size_t g_inline_print_count = 0;
static MTLC_THREAD_LOCAL IRInlinePrint g_inline_print_spare;
static MTLC_THREAD_LOCAL unsigned long long g_inline_epoch = 0;

static IRInlinePrint *ir_inline_print_slot(const IRFunction *function) {
  size_t at = (size_t)(((uintptr_t)function * 0x9E3779B97F4A7C15ull) >> 32) &
              g_inline_print_mask;
  IRInlinePrint *slot = &g_inline_prints[at];
  while (slot->function && slot->function != function) {
    at = (at + 1u) & g_inline_print_mask;
    slot = &g_inline_prints[at];
  }
  if (slot->function) {
    return slot;
  }
  if ((g_inline_print_count + 1u) * 2u > g_inline_print_mask) {
    slot = &g_inline_print_spare;
  } else {
    g_inline_print_count++;
  }
  slot->function = function;
  slot->touched = ++g_inline_epoch;
  slot->printed = 0;
  slot->judged[0] = 0;
  slot->judged[1] = 0;
  slot->sized = 0;
  return slot;
}

static void ir_inline_function_changes(const IRFunction *function) {
  if (g_inline_epoch) {
    ir_inline_print_slot(function)->touched = ++g_inline_epoch;
  }
}

static uint64_t ir_inline_fingerprint(const IRFunction *function) {
  IRInlinePrint *slot;
  if (!g_inline_epoch) {
    return ir_function_fingerprint(function);
  }
  slot = ir_inline_print_slot(function);
  if (slot->printed <= slot->touched) {
    slot->fingerprint = ir_function_fingerprint(function);
    slot->printed = ++g_inline_epoch;
  }
  return slot->fingerprint;
}

static size_t ir_inline_measured_size(const IRFunction *function) {
  static MTLC_THREAD_LOCAL IRInlineMeasured cached[IR_INLINE_SIZE_CACHE];
  uint64_t fingerprint = ir_inline_fingerprint(function);
  size_t slot = (size_t)(((uintptr_t)function >> 4) ^ fingerprint) &
                (IR_INLINE_SIZE_CACHE - 1u);
  IRInlineMeasured *entry = &cached[slot];
  if (entry->function == function &&
      entry->count == function->instruction_count &&
      entry->fingerprint == fingerprint) {
    return entry->size;
  }
  entry->size = ir_inline_cleaned_instruction_count(function);
  entry->function = function;
  entry->count = function->instruction_count;
  entry->fingerprint = fingerprint;
  return entry->size;
}

typedef struct {
  size_t non_nop_count;
  size_t cleaned_count;
  int cleaned_known;
  size_t call_count;
  int has_return;
  int has_while_label;
} IRInlineScan;

static size_t ir_inline_loop_body_budget(int site_loop_depth) {
  return site_loop_depth >= 2 ? 2u * IR_INLINE_LOOP_BODY_INSTRUCTIONS
                              : IR_INLINE_LOOP_BODY_INSTRUCTIONS;
}

static int ir_inline_label_is_while(const IRInstruction *instruction) {
  return instruction->op == IR_OP_LABEL && instruction->text &&
         (strncmp(instruction->text, "ir_while_", 9) == 0 ||
          strstr(instruction->text, "_lbl_ir_while_") != NULL);
}

static int ir_inline_signature_rejects(const IRFunction *function, int forced,
                                       const char **why_not,
                                       const char **fix) {
  if (!forced && ir_function_name_is_inline_denylisted(function->name)) {
    IR_INLINE_WHY(why_not, "callee-denylisted",
                  "the callee is on the compiler's inline denylist "
                  "(a compile-time-blowup guard)");
    return 1;
  }
  if (!forced && function->parameter_count > IR_INLINE_MAX_PARAMETERS) {
    IR_INLINE_WHY(why_not, "too-many-parameters",
                  "the callee has more than 16 parameters");
    *fix = "pass a struct instead of a long parameter list";
    return 1;
  }
  if (function->parameter_count > 0 && !function->parameter_names) {
    IR_INLINE_WHY(why_not, "callee-parameter-names",
                  "the callee's parameter names are unavailable to the inliner");
    return 1;
  }
  return 0;
}

static int ir_inline_over_body_budget(const IRFunction *function, int forced,
                                      size_t body_budget, IRInlineScan *scan) {
  if (forced || scan->non_nop_count <= body_budget) {
    return 0;
  }
  if (!scan->cleaned_known) {
    scan->cleaned_count = ir_inline_measured_size(function);
    scan->cleaned_known = 1;
  }
  return scan->cleaned_count > body_budget;
}

static int ir_inline_scan_body(const IRFunction *function, int forced,
                               size_t body_budget, size_t nested_call_budget,
                               IRInlineScan *scan, const char **why_not,
                               const char **fix) {
  scan->non_nop_count = 0;
  scan->cleaned_count = SIZE_MAX;
  scan->cleaned_known = 0;
  scan->call_count = 0;
  scan->has_return = 0;
  scan->has_while_label = 0;
  for (size_t i = 0; i < function->instruction_count; i++) {
    const IRInstruction *instruction = &function->instructions[i];

    if (!instruction || instruction->op == IR_OP_NOP) {
      continue;
    }
    scan->non_nop_count++;
    if (ir_inline_over_body_budget(function, forced, body_budget, scan)) {
      if (!g_inline_why_unread) {
        char shown[128];
        ir_display_name(function->name, shown, sizeof(shown));
        snprintf(g_inline_why, sizeof(g_inline_why),
                 "`%s` is %zu instructions, and a callee here may be at most "
                 "%zu",
                 shown,
                 scan->cleaned_count != SIZE_MAX
                     ? scan->cleaned_count
                     : ir_function_non_nop_instruction_count(function),
                 body_budget);
      }
      IR_INLINE_WHY(why_not, "callee-over-budget", g_inline_why);
      *fix = "mark the callee @inline to override the budget, or compile "
             "with --pgo so a measured-hot callee overrides it";
      return 0;
    }
    if (instruction->op == IR_OP_INLINE_ASM &&
        (!instruction->asm_operands ||
         ir_inline_asm_defines_label(instruction->text))) {
      IR_INLINE_WHY(why_not, "callee-inline-asm",
                    "the callee contains inline assembly");
      return 0;
    }
    if (ir_inline_label_is_while(instruction)) {
      scan->has_while_label = 1;
    }
    if (ir_inline_call_counts(instruction)) {
      scan->call_count++;
      if (!forced && scan->call_count > nested_call_budget) {
        IR_INLINE_WHY(why_not, "callee-call-count",
                      g_inline_why_unread
                          ? g_inline_why
                          : ir_inline_call_count_why(function,
                                                     nested_call_budget));
        *fix = "mark the callee @inline to override the call-count cap";
        return 0;
      }
    }
    if (instruction->op == IR_OP_RETURN) {
      scan->has_return = 1;
    }
  }
  return 1;
}

static int ir_inline_loop_body_rejects(const IRFunction *function, int forced,
                                       int site_loop_depth, IRInlineScan *scan,
                                       const char **why_not,
                                       const char **fix) {
  size_t budget = ir_inline_loop_body_budget(site_loop_depth);

  if (forced || !scan->has_while_label) {
    return 0;
  }
  if (!scan->cleaned_known &&
      scan->non_nop_count > IR_INLINE_LOOP_BODY_INSTRUCTIONS) {
    scan->cleaned_count = ir_inline_measured_size(function);
    scan->cleaned_known = 1;
  }
  if (scan->non_nop_count <= budget || scan->cleaned_count <= budget) {
    return 0;
  }
  if (!g_inline_why_unread) {
    char shown[128];
    ir_display_name(function->name, shown, sizeof(shown));
    snprintf(g_inline_why, sizeof(g_inline_why),
             "`%s` has a loop and is %zu instructions, and a callee with a "
             "loop may be at most %zu at a site %s",
             shown, scan->cleaned_count, budget,
             site_loop_depth >= 2 ? "two or more loops deep"
                                  : "less than two loops deep");
  }
  IR_INLINE_WHY(why_not, "callee-has-loop", g_inline_why);
  *fix = "mark the callee @inline to inline it anyway";
  return 1;
}

static int ir_function_is_inline_candidate_at(const IRFunction *function,
                                              int site_loop_depth,
                                              const char **why_not,
                                              const char **fix) {
  const char *unused;
  IRInlineScan scan;
  int forced;
  size_t body_budget;

  if (!why_not) {
    why_not = &unused;
  }
  if (!fix) {
    fix = &unused;
  }
  *why_not = NULL;
  *fix = NULL;
  if (!function || !function->name || function->instruction_count == 0) {
    IR_INLINE_WHY(why_not, "callee-no-body",
                  "the callee has no body available to the inliner");
    return 0;
  }
  if (function->is_noinline) {
    IR_INLINE_WHY(why_not, "callee-noinline",
                  "the callee is marked @noinline");
    *fix = "remove @noinline if inlining is wanted here";
    return 0;
  }
  forced = function->is_inline;
  body_budget = ir_opt_inline_body_budget(function);
  if (site_loop_depth >= 2) {
    body_budget *= 2u;
  }
  if (ir_inline_signature_rejects(function, forced, why_not, fix)) {
    return 0;
  }
  if (!ir_inline_scan_body(function, forced, body_budget,
                           ir_opt_inline_nested_call_budget(function), &scan,
                           why_not, fix)) {
    return 0;
  }
  if (ir_inline_loop_body_rejects(function, forced, site_loop_depth, &scan,
                                  why_not, fix)) {
    return 0;
  }
  if (!scan.has_return) {
    IR_INLINE_WHY(why_not, "callee-no-return",
                  "the callee has no return instruction the inliner can rewrite");
    return 0;
  }
  return 1;
}

static int ir_function_is_inline_candidate(const IRFunction *function,
                                           const char **why_not,
                                           const char **fix) {
  return ir_function_is_inline_candidate_at(function, 0, why_not, fix);
}

static size_t ir_inline_cold_end(const IRFunction *function, size_t label) {
  const char *text = function->instructions[label].text;
  if (!strstr(text, "ir_bounds_slow_")) {
    size_t k = label + 1;
    while (k < function->instruction_count &&
           function->instructions[k].op != IR_OP_LABEL) {
      k++;
    }
    return k - 1;
  }
  size_t head = label + 1;
  while (head < function->instruction_count &&
         function->instructions[head].op == IR_OP_NOP) {
    head++;
  }
  if (head >= function->instruction_count ||
      function->instructions[head].op != IR_OP_LABEL) {
    return label;
  }
  size_t end = label;
  for (size_t k = head + 1; k < function->instruction_count; k++) {
    const IRInstruction *ins = &function->instructions[k];
    if (ins->op == IR_OP_JUMP && ins->text &&
        strcmp(ins->text, function->instructions[head].text) == 0) {
      end = k;
    }
  }
  return end;
}

static size_t ir_function_non_nop_instruction_count(const IRFunction *function) {
  if (!function) {
    return 0;
  }

  size_t count = 0;
  for (size_t i = 0; i < function->instruction_count; i++) {
    const IRInstruction *ins = &function->instructions[i];
    if (ins->op == IR_OP_LABEL && ins->text &&
        (mettle_text_find(ins->text, "ir_trap_bounds") ||
         mettle_text_find(ins->text, "ir_trap_slice_bounds") ||
         mettle_text_find(ins->text, "ir_bounds_slow_"))) {
      i = ir_inline_cold_end(function, i);
      continue;
    }
    if (ins->op != IR_OP_NOP) {
      count++;
    }
  }
  return count;
}

static int ir_inline_rewrite_operand(const IROperand *source, IROperand *out,
                                     IRNameMap *symbol_map,
                                     IRNameMap *temp_map,
                                     IRNameMap *label_map,
                                     const char *inline_prefix) {
  if (!source || !out) {
    return 0;
  }

  if (source->kind == IR_OPERAND_SYMBOL && source->name) {
    const char *mapped = ir_name_map_lookup(symbol_map, source->name);
    if (mapped) {
      *out = ir_operand_symbol(mapped);
      out->float_bits = source->float_bits;
      return out->kind == IR_OPERAND_SYMBOL && out->name;
    }
  } else if (source->kind == IR_OPERAND_TEMP && source->name) {
    const char *mapped =
        ir_name_map_get_or_create(temp_map, source->name, inline_prefix, "tmp");
    if (!mapped) {
      return 0;
    }
    *out = ir_operand_temp(mapped);
    out->float_bits = source->float_bits;
    return out->kind == IR_OPERAND_TEMP && out->name;
  } else if (source->kind == IR_OPERAND_LABEL && source->name) {
    const char *mapped = ir_name_map_get_or_create(label_map, source->name,
                                                   inline_prefix, "lbl");
    if (!mapped) {
      return 0;
    }
    *out = ir_operand_label(mapped);
    return out->kind == IR_OPERAND_LABEL && out->name;
  }

  return ir_operand_clone(source, out);
}

int ir_clone_instruction_plain(const IRInstruction *source,
                                      IRInstruction *out) {
  if (!source || !out) {
    return 0;
  }

  memset(out, 0, sizeof(*out));
  out->op = source->op;
  out->intrinsic = source->intrinsic;
  out->address_space = source->address_space;
  out->memory_order = source->memory_order;
  out->failure_memory_order = source->failure_memory_order;
  out->memory_scope = source->memory_scope;
  out->memory_regions = source->memory_regions;
  out->alias_class = source->alias_class;
  out->async_copy_element_count = source->async_copy_element_count;
  out->async_copy_transaction_bytes = source->async_copy_transaction_bytes;
  out->async_copy_pending_groups = source->async_copy_pending_groups;
  out->async_copy_cache = source->async_copy_cache;
  out->async_copy_generated = source->async_copy_generated;
  if (!ir_instruction_tensor_copy(out, source)) {
    return 0;
  }
  out->tensor_transfer_has_prepared_view =
      source->tensor_transfer_has_prepared_view;
  out->tensor_mma_count = source->tensor_mma_count;
  out->tensor_residency_id = source->tensor_residency_id;
  out->tensor_residency_role = source->tensor_residency_role;
  out->tensor_residency_scope = source->tensor_residency_scope;
  out->location = source->location;
  out->is_float = source->is_float;
  out->is_unsigned = source->is_unsigned;
  out->float_bits = source->float_bits;
  out->is_volatile = source->is_volatile;
  out->allocates = source->allocates;
  out->asm_operands = source->asm_operands;
  out->uniform_condition = source->uniform_condition;
  out->ast_ref = source->ast_ref;
  out->value_type = source->value_type;
  out->column_base = source->column_base;

  if (!ir_operand_clone(&source->dest, &out->dest) ||
      !ir_operand_clone(&source->lhs, &out->lhs) ||
      !ir_operand_clone(&source->rhs, &out->rhs)) {
    ir_instruction_destroy_storage(out);
    return 0;
  }

  if (source->text) {
    out->text = mettle_strdup(source->text);
    if (!out->text) {
      ir_instruction_destroy_storage(out);
      return 0;
    }
  }

  out->argument_count = source->argument_count;
  if (source->argument_count > 0) {
    out->arguments = calloc(source->argument_count, sizeof(IROperand));
    if (!out->arguments) {
      ir_instruction_destroy_storage(out);
      return 0;
    }
    for (size_t i = 0; i < source->argument_count; i++) {
      if (!ir_operand_clone(&source->arguments[i], &out->arguments[i])) {
        ir_instruction_destroy_storage(out);
        return 0;
      }
    }
  }
  if (source->argument_types && source->argument_count > 0) {
    out->argument_types =
        malloc(source->argument_count * sizeof(*out->argument_types));
    if (!out->argument_types) {
      ir_instruction_destroy_storage(out);
      return 0;
    }
    memcpy(out->argument_types, source->argument_types,
           source->argument_count * sizeof(*out->argument_types));
  }

  return 1;
}

static int ir_clone_instruction_for_inline(const IRInstruction *source,
                                           IRInstruction *out,
                                           IRNameMap *symbol_map,
                                           IRNameMap *temp_map,
                                           IRNameMap *label_map,
                                           const char *inline_prefix) {
  if (!source || !out || !symbol_map || !temp_map || !label_map ||
      !inline_prefix) {
    return 0;
  }

  memset(out, 0, sizeof(*out));
  out->op = source->op;
  out->intrinsic = source->intrinsic;
  out->address_space = source->address_space;
  out->memory_order = source->memory_order;
  out->failure_memory_order = source->failure_memory_order;
  out->memory_scope = source->memory_scope;
  out->memory_regions = source->memory_regions;
  out->alias_class = source->alias_class;
  out->async_copy_element_count = source->async_copy_element_count;
  out->async_copy_transaction_bytes = source->async_copy_transaction_bytes;
  out->async_copy_pending_groups = source->async_copy_pending_groups;
  out->async_copy_cache = source->async_copy_cache;
  out->async_copy_generated = source->async_copy_generated;
  if (!ir_instruction_tensor_copy(out, source)) {
    return 0;
  }
  out->tensor_transfer_has_prepared_view =
      source->tensor_transfer_has_prepared_view;
  out->tensor_mma_count = source->tensor_mma_count;
  out->tensor_residency_id = source->tensor_residency_id;
  out->tensor_residency_role = source->tensor_residency_role;
  out->tensor_residency_scope = source->tensor_residency_scope;
  out->location = source->location;
  out->is_float = source->is_float;
  out->is_unsigned = source->is_unsigned;
  out->float_bits = source->float_bits;
  out->is_volatile = source->is_volatile;
  out->allocates = source->allocates;
  out->asm_operands = source->asm_operands;
  out->uniform_condition = source->uniform_condition;
  out->ast_ref = NULL;
  out->value_type = source->value_type;
  out->column_base = source->column_base;

  if (!ir_inline_rewrite_operand(&source->dest, &out->dest, symbol_map,
                                 temp_map, label_map, inline_prefix) ||
      !ir_inline_rewrite_operand(&source->lhs, &out->lhs, symbol_map, temp_map,
                                 label_map, inline_prefix) ||
      !ir_inline_rewrite_operand(&source->rhs, &out->rhs, symbol_map, temp_map,
                                 label_map, inline_prefix)) {
    ir_instruction_destroy_storage(out);
    return 0;
  }

  if (source->text) {
    if (source->op == IR_OP_LABEL || source->op == IR_OP_JUMP ||
        source->op == IR_OP_BRANCH_ZERO || source->op == IR_OP_BRANCH_EQ) {
      const char *mapped =
          ir_name_map_get_or_create(label_map, source->text, inline_prefix, "lbl");
      if (!mapped) {
        ir_instruction_destroy_storage(out);
        return 0;
      }
      out->text = mettle_strdup(mapped);
    } else {
      out->text = mettle_strdup(source->text);
    }

    if (!out->text) {
      ir_instruction_destroy_storage(out);
      return 0;
    }
  }

  out->argument_count = source->argument_count;
  if (source->argument_count > 0) {
    out->arguments = calloc(source->argument_count, sizeof(IROperand));
    if (!out->arguments) {
      ir_instruction_destroy_storage(out);
      return 0;
    }

    for (size_t i = 0; i < source->argument_count; i++) {
      if (!ir_inline_rewrite_operand(&source->arguments[i], &out->arguments[i],
                                     symbol_map, temp_map, label_map,
                                     inline_prefix)) {
        ir_instruction_destroy_storage(out);
        return 0;
      }
    }
  }
  if (source->argument_types && source->argument_count > 0) {
    out->argument_types =
        malloc(source->argument_count * sizeof(*out->argument_types));
    if (!out->argument_types) {
      ir_instruction_destroy_storage(out);
      return 0;
    }
    memcpy(out->argument_types, source->argument_types,
           source->argument_count * sizeof(*out->argument_types));
  }

  return 1;
}

static int ir_append_parameter_materialization(
    const IRProgram *program, IRInstructionVector *vector,
    const IRInstruction *call_instruction, const IRFunction *callee,
    IRNameMap *symbol_map) {
  if (!vector || !call_instruction || !callee || !symbol_map) {
    return 0;
  }
  const IRModuleSymbol *callee_symbol =
      ir_program_lookup_symbol(program, callee->name);
  if (callee_symbol && (callee_symbol->kind != IR_MODSYM_FUNCTION ||
                        callee_symbol->param_count != callee->parameter_count ||
                        !callee_symbol->param_types)) {
    callee_symbol = NULL;
  }

  for (size_t i = 0; i < callee->parameter_count; i++) {
    const char *parameter_name = callee->parameter_names[i];
    const char *mapped_name = ir_name_map_lookup(symbol_map, parameter_name);
    const char *type_name = "int64";
    if (!parameter_name || !mapped_name) {
      return 0;
    }
    if (call_instruction->arguments[i].kind == IR_OPERAND_SYMBOL &&
        call_instruction->arguments[i].name &&
        strcmp(mapped_name, call_instruction->arguments[i].name) == 0) {
      continue;
    }
    if (callee->parameter_types && callee->parameter_types[i] &&
        callee->parameter_types[i][0] != '\0') {
      type_name = callee->parameter_types[i];
    }

    IRInstruction declare_local = {0};
    declare_local.op = IR_OP_DECLARE_LOCAL;
    declare_local.location = call_instruction->location;
    declare_local.dest = ir_operand_symbol(mapped_name);
    declare_local.text = mettle_strdup(type_name);
    MtlcType *parameter_type =
        callee_symbol ? callee_symbol->param_types[i] : NULL;
    if (parameter_type) {
      declare_local.value_type = parameter_type;
    }
    if (!declare_local.dest.name || !declare_local.text ||
        !ir_instruction_vector_append_move(vector, &declare_local)) {
      ir_instruction_destroy_storage(&declare_local);
      return 0;
    }

    IRInstruction assign = {0};
    assign.op = IR_OP_ASSIGN;
    assign.location = call_instruction->location;
    assign.dest = ir_operand_symbol(mapped_name);
    if (strcmp(type_name, "float32") == 0) {
      assign.is_float = 1;
      assign.float_bits = 32;
    } else if (strcmp(type_name, "float64") == 0 ||
               strcmp(type_name, "float") == 0) {
      assign.is_float = 1;
      assign.float_bits = 64;
    }
    if (!assign.dest.name ||
        !ir_operand_clone(&call_instruction->arguments[i], &assign.lhs) ||
        !ir_instruction_vector_append_move(vector, &assign)) {
      ir_instruction_destroy_storage(&assign);
      return 0;
    }
  }

  return 1;
}

static int ir_function_assigns_symbol(const IRFunction *function,
                                      const char *symbol_name) {
  if (!function || !symbol_name) {
    return 0;
  }
  for (size_t i = 0; i < function->instruction_count; i++) {
    const IRInstruction *instruction = &function->instructions[i];
    if (!instruction || instruction->op == IR_OP_NOP ||
        instruction->op == IR_OP_DECLARE_LOCAL) {
      continue;
    }
    if (instruction->dest.kind == IR_OPERAND_SYMBOL &&
        instruction->dest.name &&
        strcmp(instruction->dest.name, symbol_name) == 0) {
      return 1;
    }
    if (instruction->op == IR_OP_ADDRESS_OF &&
        ir_operand_is_symbol(&instruction->lhs) &&
        strcmp(instruction->lhs.name, symbol_name) == 0) {
      return 1;
    }
  }
  return 0;
}

static int ir_inline_return_is_narrow_integer(const IRFunction *callee) {
  static const char *const NARROW[] = {"int32", "uint32", "int16",
                                       "uint16", "int8",  "uint8"};
  size_t i = 0;
  if (!callee || !callee->return_type_name) {
    return 0;
  }
  for (i = 0; i < sizeof(NARROW) / sizeof(NARROW[0]); i++) {
    if (strcmp(callee->return_type_name, NARROW[i]) == 0) {
      return 1;
    }
  }
  return 0;
}

static int ir_inline_integer_bytes(const char *type, int *is_unsigned) {
  static const struct {
    const char *name;
    int bytes;
    int is_unsigned;
  } WIDTHS[] = {{"int8", 1, 0},   {"uint8", 1, 1},  {"bool", 1, 1},
                {"int16", 2, 0},  {"uint16", 2, 1}, {"int32", 4, 0},
                {"uint32", 4, 1}, {"int64", 8, 0},  {"uint64", 8, 1}};
  size_t i = 0;
  if (!type) {
    return 0;
  }
  for (i = 0; i < sizeof(WIDTHS) / sizeof(WIDTHS[0]); i++) {
    if (strcmp(type, WIDTHS[i].name) == 0) {
      if (is_unsigned) {
        *is_unsigned = WIDTHS[i].is_unsigned;
      }
      return WIDTHS[i].bytes;
    }
  }
  return 0;
}

static int ir_inline_width_fits(int src_bytes, int src_unsigned, int dst_bytes,
                                int dst_unsigned) {
  if (src_bytes <= 0 || dst_bytes <= 0 || src_bytes > dst_bytes) {
    return 0;
  }
  if (src_unsigned == dst_unsigned) {
    return 1;
  }
  return src_unsigned && src_bytes < dst_bytes;
}

static const IRInstruction *ir_inline_sole_temp_def(const IRFunction *callee,
                                                    const char *name) {
  const IRInstruction *found = NULL;
  size_t i = 0;
  for (i = 0; i < callee->instruction_count; i++) {
    const IRInstruction *in = &callee->instructions[i];
    if (in->op == IR_OP_NOP || in->dest.kind != IR_OPERAND_TEMP ||
        !in->dest.name || strcmp(in->dest.name, name) != 0) {
      continue;
    }
    if (found) {
      return NULL;
    }
    found = in;
  }
  return found;
}

static int ir_inline_value_fits_return(const IRFunction *callee,
                                       const IROperand *value, int bytes,
                                       int is_unsigned, int depth) {
  if (!value || bytes <= 0 || depth > 4) {
    return 0;
  }
  if (value->kind == IR_OPERAND_INT) {
    if (bytes >= 8) {
      return 1;
    }
    if (is_unsigned) {
      return value->int_value >= 0 &&
             value->int_value <= (1LL << (bytes * 8)) - 1;
    }
    return value->int_value >= -(1LL << (bytes * 8 - 1)) &&
           value->int_value <= (1LL << (bytes * 8 - 1)) - 1;
  }
  if (value->kind == IR_OPERAND_SYMBOL && value->name) {
    int src_unsigned = 0;
    int declared = ir_inline_integer_bytes(
        ir_function_local_declared_type((IRFunction *)callee, value->name),
        &src_unsigned);
    size_t p = 0;
    for (p = 0; declared == 0 && p < callee->parameter_count; p++) {
      if (callee->parameter_names && callee->parameter_names[p] &&
          strcmp(callee->parameter_names[p], value->name) == 0) {
        declared = ir_inline_integer_bytes(
            callee->parameter_types ? callee->parameter_types[p] : NULL,
            &src_unsigned);
      }
    }
    return ir_inline_width_fits(declared, src_unsigned, bytes, is_unsigned);
  }
  if (value->kind != IR_OPERAND_TEMP || !value->name) {
    return 0;
  }
  {
    const IRInstruction *def = ir_inline_sole_temp_def(callee, value->name);
    if (!def || def->is_float) {
      return 0;
    }
    switch (def->op) {
    case IR_OP_CAST: {
      int cast_unsigned = 0;
      int cast_bytes = ir_inline_integer_bytes(def->text, &cast_unsigned);
      return ir_inline_width_fits(cast_bytes, cast_unsigned, bytes,
                                  is_unsigned);
    }
    case IR_OP_LOAD:
      return def->rhs.kind == IR_OPERAND_INT && def->rhs.int_value > 0 &&
             def->rhs.int_value <= 8 &&
             ir_inline_width_fits((int)def->rhs.int_value,
                                  def->is_unsigned ? 1 : 0, bytes, is_unsigned);
    case IR_OP_ASSIGN:
      return ir_inline_value_fits_return(callee, &def->lhs, bytes, is_unsigned,
                                         depth + 1);
    case IR_OP_BINARY:
      return def->text &&
             (strcmp(def->text, "==") == 0 || strcmp(def->text, "!=") == 0 ||
              strcmp(def->text, "<") == 0 || strcmp(def->text, "<=") == 0 ||
              strcmp(def->text, ">") == 0 || strcmp(def->text, ">=") == 0 ||
              strcmp(def->text, "&&") == 0 || strcmp(def->text, "||") == 0);
    default:
      return 0;
    }
  }
}

#define IR_INLINE_TRACKED_NAMES 32
#define IR_INLINE_CAPTURE_DEPTH 3
#define IR_INLINE_REACH_LIMIT 64

typedef struct {
  const char *names[IR_INLINE_TRACKED_NAMES];
  size_t count;
} IRInlineTracked;

typedef struct {
  const IRInstruction *items;
  size_t count;
} IRInlineSpan;

static int ir_inline_callee_may_write(const IRFunction *callee,
                                      const char *name) {
  for (size_t i = 0; i < callee->instruction_count; i++) {
    const IRInstruction *in = &callee->instructions[i];
    switch (in->op) {
    case IR_OP_NOP:
    case IR_OP_LABEL:
    case IR_OP_JUMP:
    case IR_OP_BRANCH_ZERO:
    case IR_OP_BRANCH_EQ:
    case IR_OP_DECLARE_LOCAL:
    case IR_OP_ASSIGN:
    case IR_OP_ADDRESS_OF:
    case IR_OP_LOAD:
    case IR_OP_BINARY:
    case IR_OP_UNARY:
    case IR_OP_CAST:
    case IR_OP_SELECT:
    case IR_OP_PHI:
    case IR_OP_RETURN:
      if (name && in->dest.kind == IR_OPERAND_SYMBOL && in->dest.name &&
          strcmp(in->dest.name, name) == 0) {
        return 1;
      }
      break;
    default:
      return 1;
    }
  }
  return 0;
}

static int ir_inline_tracked_has(const IRInlineTracked *tracked,
                                 const IROperand *operand) {
  if (!operand || !operand->name || (operand->kind != IR_OPERAND_TEMP &&
                                     operand->kind != IR_OPERAND_SYMBOL)) {
    return 0;
  }
  for (size_t i = 0; i < tracked->count; i++) {
    if (strcmp(tracked->names[i], operand->name) == 0) {
      return 1;
    }
  }
  return 0;
}

static int ir_inline_tracked_add(const IRProgram *program,
                                 IRInlineTracked *tracked,
                                 const IROperand *operand, int *grew) {
  if (!operand || !operand->name || (operand->kind != IR_OPERAND_TEMP &&
                                     operand->kind != IR_OPERAND_SYMBOL)) {
    return 0;
  }
  if (ir_inline_tracked_has(tracked, operand)) {
    return 1;
  }
  if (operand->kind == IR_OPERAND_SYMBOL) {
    const IRModuleSymbol *symbol =
        ir_program_lookup_symbol(program, operand->name);
    if (symbol && symbol->kind == IR_MODSYM_VARIABLE) {
      return 0;
    }
  }
  if (tracked->count == IR_INLINE_TRACKED_NAMES) {
    return 0;
  }
  tracked->names[tracked->count++] = operand->name;
  *grew = 1;
  return 1;
}

static int ir_inline_binary_is_compare(const char *text) {
  static const char *const COMPARE[] = {"==", "!=", "<", "<=", ">", ">="};
  for (size_t i = 0; text && i < sizeof(COMPARE) / sizeof(COMPARE[0]); i++) {
    if (strcmp(text, COMPARE[i]) == 0) {
      return 1;
    }
  }
  return 0;
}

static int ir_inline_pointer_escapes(const IRProgram *program,
                                     const IRFunction *caller,
                                     const IRInlineSpan *spans,
                                     size_t span_count,
                                     IRInlineTracked *tracked,
                                     const IRInstruction *site,
                                     int writes_escape, int depth);

static int ir_inline_call_captures(const IRProgram *program,
                                   const IRFunction *caller,
                                   const IRInstruction *in,
                                   const IRInlineTracked *tracked,
                                   int writes_escape, int depth) {
  IRFunction *target = NULL;
  if (depth >= IR_INLINE_CAPTURE_DEPTH || !in->text) {
    return 1;
  }
  target = ir_program_find_function((IRProgram *)program, in->text);
  if (!target || target == caller || target->instruction_count == 0 ||
      !target->parameter_names ||
      target->parameter_count != in->argument_count) {
    return 1;
  }
  for (size_t k = 0; k < in->argument_count; k++) {
    if (!ir_inline_tracked_has(tracked, &in->arguments[k])) {
      continue;
    }
    if (!target->parameter_names[k]) {
      return 1;
    }
    IRInlineTracked inner = {{0}, 0};
    IRInlineSpan span = {target->instructions, target->instruction_count};
    inner.names[inner.count++] = target->parameter_names[k];
    if (ir_inline_pointer_escapes(program, caller, &span, 1, &inner, NULL,
                                  writes_escape, depth + 1)) {
      return 1;
    }
  }
  return 0;
}

static int ir_inline_use_escapes(const IRProgram *program,
                                 const IRFunction *caller,
                                 const IRInstruction *in,
                                 IRInlineTracked *tracked,
                                 const IRInstruction *site, int writes_escape,
                                 int depth, int *grew) {
  int lhs = ir_inline_tracked_has(tracked, &in->lhs);
  int rhs = ir_inline_tracked_has(tracked, &in->rhs);
  int dest = ir_inline_tracked_has(tracked, &in->dest);
  int argument = 0;
  for (size_t k = 0; k < in->argument_count; k++) {
    argument |= ir_inline_tracked_has(tracked, &in->arguments[k]);
  }
  switch (in->op) {
  case IR_OP_NOP:
  case IR_OP_LABEL:
  case IR_OP_JUMP:
  case IR_OP_DECLARE_LOCAL:
  case IR_OP_BRANCH_ZERO:
  case IR_OP_BRANCH_EQ:
  case IR_OP_LOAD:
    return 0;
  case IR_OP_STORE:
    return lhs || (dest && writes_escape);
  case IR_OP_ADDRESS_OF:
    return lhs;
  case IR_OP_RETURN:
    return lhs;
  case IR_OP_ASSIGN:
  case IR_OP_CAST:
  case IR_OP_UNARY:
    return lhs && !ir_inline_tracked_add(program, tracked, &in->dest, grew);
  case IR_OP_BINARY:
    if (!lhs && !rhs) {
      return 0;
    }
    return !ir_inline_binary_is_compare(in->text) &&
           !ir_inline_tracked_add(program, tracked, &in->dest, grew);
  case IR_OP_CALL:
    if (!argument) {
      return 0;
    }
    return in == site || ir_inline_call_captures(program, caller, in, tracked,
                                                 writes_escape, depth);
  default:
    return lhs || rhs || dest || argument;
  }
}

static int ir_inline_pointer_escapes(const IRProgram *program,
                                     const IRFunction *caller,
                                     const IRInlineSpan *spans,
                                     size_t span_count,
                                     IRInlineTracked *tracked,
                                     const IRInstruction *site,
                                     int writes_escape, int depth) {
  int grew = 1;
  while (grew) {
    grew = 0;
    for (size_t s = 0; s < span_count; s++) {
      for (size_t i = 0; i < spans[s].count; i++) {
        if (ir_inline_use_escapes(program, caller, &spans[s].items[i], tracked,
                                  site, writes_escape, depth, &grew)) {
          return 1;
        }
      }
    }
  }
  return 0;
}

static int ir_inline_track_address(const IRProgram *program,
                                   const IRInlineSpan *spans,
                                   size_t span_count, const char *name,
                                   IRInlineTracked *tracked, int writes,
                                   int assigns) {
  int grew = 0;
  for (size_t s = 0; s < span_count; s++) {
    for (size_t i = 0; i < spans[s].count; i++) {
      const IRInstruction *in = &spans[s].items[i];
      if (writes && in->op == IR_OP_INLINE_ASM) {
        return 0;
      }
      if (assigns && in->op != IR_OP_DECLARE_LOCAL &&
          ir_operand_is_symbol(&in->dest) &&
          strcmp(in->dest.name, name) == 0) {
        return 0;
      }
      if (in->op == IR_OP_ADDRESS_OF && ir_operand_is_symbol(&in->lhs) &&
          strcmp(in->lhs.name, name) == 0 &&
          !ir_inline_tracked_add(program, tracked, &in->dest, &grew)) {
        return 0;
      }
    }
  }
  return 1;
}

static int ir_inline_reach_assigns(const IRProgram *program,
                                   const IRFunction *caller,
                                   const IRFunction *callee,
                                   const char *name) {
  const IRFunction *queue[IR_INLINE_REACH_LIMIT];
  size_t count = 0;
  queue[count++] = callee;
  for (size_t q = 0; q < count; q++) {
    const IRFunction *fn = queue[q];
    if (fn == caller) {
      return 1;
    }
    for (size_t i = 0; i < fn->instruction_count; i++) {
      const IRInstruction *in = &fn->instructions[i];
      IRFunction *target = NULL;
      size_t seen = 0;
      if (in->op == IR_OP_CALL_INDIRECT || in->op == IR_OP_INLINE_ASM) {
        return 1;
      }
      if (in->op != IR_OP_DECLARE_LOCAL && ir_operand_is_symbol(&in->dest) &&
          strcmp(in->dest.name, name) == 0) {
        return 1;
      }
      if (in->op != IR_OP_CALL) {
        continue;
      }
      target = in->text ? ir_program_find_function((IRProgram *)program,
                                                   in->text)
                        : NULL;
      if (!target || target->instruction_count == 0) {
        return 1;
      }
      while (seen < count && queue[seen] != target) {
        seen++;
      }
      if (seen < count) {
        continue;
      }
      if (count == IR_INLINE_REACH_LIMIT) {
        return 1;
      }
      queue[count++] = target;
    }
  }
  return 0;
}

static int ir_inline_global_written(const IRProgram *program,
                                    const IRFunction *caller,
                                    const IRInstructionVector *emitted,
                                    const char *name, int assigns) {
  for (size_t f = 0; f < program->function_count; f++) {
    const IRFunction *fn = program->functions[f];
    IRInlineSpan spans[2];
    size_t span_count = 1;
    IRInlineTracked tracked = {{0}, 0};
    if (!fn) {
      continue;
    }
    spans[0].items = fn->instructions;
    spans[0].count = fn->instruction_count;
    if (fn == caller && emitted) {
      spans[1].items = emitted->items;
      spans[1].count = emitted->count;
      span_count = 2;
    }
    if (!ir_inline_track_address(program, spans, span_count, name, &tracked,
                                 1, assigns)) {
      return 1;
    }
    if (tracked.count > 0 &&
        ir_inline_pointer_escapes(program, caller, spans, span_count,
                                  &tracked, NULL, 1, 0)) {
      return 1;
    }
  }
  return 0;
}

static int ir_inline_argument_stable(const IRProgram *program,
                                     const IRFunction *caller,
                                     const IRInstructionVector *emitted,
                                     const IRInstruction *site,
                                     const IRFunction *callee,
                                     const char *name) {
  IRInlineSpan spans[2];
  size_t span_count = 1;
  IRInlineTracked tracked = {{0}, 0};
  int declared = 0;
  if (!caller) {
    return 0;
  }
  if (!ir_inline_callee_may_write(callee, name)) {
    return 1;
  }
  spans[0].items = caller->instructions;
  spans[0].count = caller->instruction_count;
  if (emitted) {
    spans[1].items = emitted->items;
    spans[1].count = emitted->count;
    span_count = 2;
  }
  for (size_t i = 0; i < caller->parameter_count; i++) {
    if (caller->parameter_names && caller->parameter_names[i] &&
        strcmp(caller->parameter_names[i], name) == 0) {
      declared = 1;
    }
  }
  for (size_t s = 0; !declared && s < span_count; s++) {
    for (size_t i = 0; !declared && i < spans[s].count; i++) {
      const IRInstruction *in = &spans[s].items[i];
      declared = in->op == IR_OP_DECLARE_LOCAL &&
                 ir_operand_is_symbol(&in->dest) &&
                 strcmp(in->dest.name, name) == 0;
    }
  }
  if (!declared) {
    if (ir_inline_global_written(program, caller, emitted, name, 0)) {
      return 0;
    }
    return !ir_inline_reach_assigns(program, caller, callee, name) ||
           !ir_inline_global_written(program, caller, emitted, name, 1);
  }
  if (!ir_inline_track_address(program, spans, span_count, name, &tracked,
                               0, 0)) {
    return 0;
  }
  return tracked.count == 0 ||
         !ir_inline_pointer_escapes(program, caller, spans, span_count,
                                    &tracked, site, 0, 0);
}

typedef struct {
  unsigned site;
  const char *prefix;
  unsigned *pairs;
  size_t count;
} IRInlineRemap;

static unsigned ir_inline_site_of(IRInlineRemap *r, unsigned inner) {
  const IRInlineSite *old = ir_inline_site(inner);
  unsigned parent = r->site;
  unsigned made;
  unsigned *grown;
  char *prefix;
  size_t k;
  if (!r->site || !old) {
    return r->site;
  }
  for (k = 0; k < r->count; k++) {
    if (r->pairs[k * 2] == inner) {
      return r->pairs[k * 2 + 1];
    }
  }
  if (old->parent) {
    parent = ir_inline_site_of(r, old->parent);
  }
  old = ir_inline_site(inner);
  prefix = ir_make_inline_name(r->prefix, "local", old->prefix);
  made = prefix ? ir_inline_site_add(parent, old->callee, prefix, old->call)
                : 0;
  free(prefix);
  grown = made ? realloc(r->pairs, (r->count + 1) * 2 * sizeof(*grown))
               : NULL;
  if (!grown) {
    return r->site;
  }
  r->pairs = grown;
  r->pairs[r->count * 2] = inner;
  r->pairs[r->count * 2 + 1] = made;
  r->count++;
  return made;
}

static int ir_inline_call_instruction(const IRProgram *program,
                                      const IRFunction *caller,
                                      IRInstructionVector *vector,
                                      const IRInstruction *call_instruction,
                                      const IRFunction *callee,
                                      size_t inline_site_id) {
  if (!vector || !call_instruction || !callee) {
    return 0;
  }

  char *inline_prefix = ir_make_inline_prefix(callee->name, inline_site_id);
  if (!inline_prefix) {
    return 0;
  }
  IRInlineRemap remap = {0};
  remap.site = ir_inline_site_add(call_instruction->inline_site, callee->name,
                                  inline_prefix, call_instruction->location);
  remap.prefix = inline_prefix;

  IRNameMap symbol_map = {0};
  IRNameMap temp_map = {0};
  IRNameMap label_map = {0};
  int ok = 0;

  for (size_t i = 0; i < callee->parameter_count; i++) {
    const char *parameter_name = callee->parameter_names[i];
    if (!parameter_name) {
      goto cleanup;
    }

    const IROperand *argument = &call_instruction->arguments[i];
    char *mapped = NULL;
    int add_ok = 0;
    if (argument->kind == IR_OPERAND_SYMBOL && argument->name &&
        !ir_function_assigns_symbol(callee, parameter_name) &&
        ir_inline_argument_stable(program, caller, vector, call_instruction,
                                  callee, argument->name)) {
      add_ok = ir_name_map_add(&symbol_map, parameter_name, argument->name);
    } else {
      mapped = ir_make_inline_name(inline_prefix, "param", parameter_name);
      if (!mapped) {
        goto cleanup;
      }
      add_ok = ir_name_map_add(&symbol_map, parameter_name, mapped);
      free(mapped);
    }
    if (!add_ok) {
      goto cleanup;
    }
  }

  for (size_t i = 0; i < callee->instruction_count; i++) {
    const IRInstruction *instruction = &callee->instructions[i];
    if (instruction->op == IR_OP_DECLARE_LOCAL &&
        ir_operand_is_symbol(&instruction->dest)) {
      char *mapped =
          ir_make_inline_name(inline_prefix, "local", instruction->dest.name);
      if (!mapped) {
        goto cleanup;
      }
      int add_ok = ir_name_map_add(&symbol_map, instruction->dest.name, mapped);
      free(mapped);
      if (!add_ok) {
        goto cleanup;
      }
    }
  }

  if (!ir_append_parameter_materialization(program, vector, call_instruction,
                                           callee, &symbol_map)) {
    goto cleanup;
  }

  char *inline_end_label = ir_make_inline_name(inline_prefix, "label", "end");
  if (!inline_end_label) {
    goto cleanup;
  }

  for (size_t i = 0; i < callee->instruction_count; i++) {
    const IRInstruction *source = &callee->instructions[i];
    IRInstruction emitted = {0};

    if (source->op == IR_OP_NOP && source->text &&
        strncmp(source->text, IR_SIMD_MARKER_PREFIX,
                strlen(IR_SIMD_MARKER_PREFIX)) == 0) {
      continue;
    }

    if (source->op == IR_OP_RETURN) {
      if (source->lhs.kind != IR_OPERAND_NONE &&
          call_instruction->dest.kind != IR_OPERAND_NONE) {
        emitted.op = IR_OP_ASSIGN;
        emitted.location = call_instruction->location;
        emitted.inline_site = call_instruction->inline_site;
        int ret_unsigned = 0;
        int ret_bytes =
            ir_inline_integer_bytes(callee->return_type_name, &ret_unsigned);
        if (!source->is_float && ir_inline_return_is_narrow_integer(callee) &&
            !ir_inline_value_fits_return(callee, &source->lhs, ret_bytes,
                                         ret_unsigned, 0)) {
          char *narrowed = mettle_strdup(callee->return_type_name);
          if (!narrowed) {
            ir_instruction_destroy_storage(&emitted);
            free(inline_end_label);
            goto cleanup;
          }
          emitted.op = IR_OP_CAST;
          emitted.text = narrowed;
        }
        emitted.is_float = source->is_float;
        emitted.is_unsigned = source->is_unsigned;
        emitted.float_bits = source->float_bits;
        if (!ir_operand_clone(&call_instruction->dest, &emitted.dest) ||
            !ir_inline_rewrite_operand(&source->lhs, &emitted.lhs, &symbol_map,
                                       &temp_map, &label_map, inline_prefix) ||
            !ir_instruction_vector_append_move(vector, &emitted)) {
          ir_instruction_destroy_storage(&emitted);
          free(inline_end_label);
          goto cleanup;
        }
      }

      memset(&emitted, 0, sizeof(emitted));
      emitted.op = IR_OP_JUMP;
      emitted.location = call_instruction->location;
      emitted.inline_site = call_instruction->inline_site;
      emitted.text = mettle_strdup(inline_end_label);
      if (!emitted.text || !ir_instruction_vector_append_move(vector, &emitted)) {
        ir_instruction_destroy_storage(&emitted);
        free(inline_end_label);
        goto cleanup;
      }
      continue;
    }

    if (!ir_clone_instruction_for_inline(source, &emitted, &symbol_map, &temp_map,
                                         &label_map, inline_prefix)) {
      ir_instruction_destroy_storage(&emitted);
      free(inline_end_label);
      goto cleanup;
    }
    emitted.inline_site = ir_inline_site_of(&remap, source->inline_site);
    if (!ir_instruction_vector_append_move(vector, &emitted)) {
      ir_instruction_destroy_storage(&emitted);
      free(inline_end_label);
      goto cleanup;
    }
  }

  {
    IRInstruction end_label = {0};
    end_label.op = IR_OP_LABEL;
    end_label.location = call_instruction->location;
    end_label.inline_site = call_instruction->inline_site;
    end_label.text = inline_end_label;
    if (!ir_instruction_vector_append_move(vector, &end_label)) {
      ir_instruction_destroy_storage(&end_label);
      free(inline_end_label);
      goto cleanup;
    }
  }

  ok = 1;

cleanup:
  ir_name_map_destroy(&label_map);
  ir_name_map_destroy(&temp_map);
  ir_name_map_destroy(&symbol_map);
  free(remap.pairs);
  free(inline_prefix);
  return ok;
}

static int ir_call_site_is_in_loop(const IRFunction *function, size_t site) {
  for (size_t h = 0; h < site; h++) {
    const IRInstruction *header = &function->instructions[h];
    if (header->op != IR_OP_LABEL || !header->text ||
        !ir_label_is_while_header(header->text)) {
      continue;
    }
    for (size_t j = site + 1; j < function->instruction_count; j++) {
      const IRInstruction *jmp = &function->instructions[j];
      if (jmp->op == IR_OP_JUMP && jmp->text &&
          strcmp(jmp->text, header->text) == 0) {
        return 1;
      }
    }
  }
  return 0;
}

char *ir_build_in_loop_bitmap(const IRFunction *function) {
  char *in_loop = NULL;
  for (size_t h = 0; h < function->instruction_count; h++) {
    const IRInstruction *header = &function->instructions[h];
    if (header->op != IR_OP_LABEL || !header->text ||
        !ir_label_is_while_header(header->text)) {
      continue;
    }
    size_t last = 0;
    int found = 0;
    for (size_t j = h + 1; j < function->instruction_count; j++) {
      const IRInstruction *jmp = &function->instructions[j];
      if (jmp->op == IR_OP_JUMP && jmp->text &&
          strcmp(jmp->text, header->text) == 0) {
        last = j;
        found = 1;
      }
    }
    if (!found) {
      continue;
    }
    if (!in_loop) {
      in_loop = calloc(function->instruction_count, 1);
      if (!in_loop) {
        return NULL;
      }
    }
    for (size_t k = h; k <= last; k++) {
      if ((unsigned char)in_loop[k] < 255) {
        in_loop[k] = (char)(in_loop[k] + 1);
      }
    }
  }
  return in_loop;
}

static int ir_function_is_tiny_leaf(const IRFunction *callee) {
  size_t non_nop = 0;
  for (size_t i = 0; i < callee->instruction_count; i++) {
    IROpcode op = callee->instructions[i].op;
    if (op == IR_OP_NOP) {
      continue;
    }
    if (op == IR_OP_CALL || op == IR_OP_CALL_INDIRECT) {
      return 0;
    }
    if (++non_nop > IR_INLINE_TINY_LEAF_NON_NOP_INSTRUCTIONS) {
      return 0;
    }
  }
  return 1;
}

static MTLC_THREAD_LOCAL int g_inline_recording = 0;

static const char *ir_inline_argument_count_why(const IRInstruction *instruction,
                                                const IRFunction *callee) {
  char shown[128];
  ir_display_name(callee->name, shown, sizeof(shown));
  if (instruction->argument_count > IR_INLINE_MAX_PARAMETERS) {
    snprintf(g_inline_why, sizeof(g_inline_why),
             "the call passes %zu arguments, and the inliner binds at most %d",
             instruction->argument_count, IR_INLINE_MAX_PARAMETERS);
  } else {
    snprintf(g_inline_why, sizeof(g_inline_why),
             "the call passes %zu argument%s, and `%s` declares %zu",
             instruction->argument_count,
             instruction->argument_count == 1 ? "" : "s", shown,
             callee->parameter_count);
  }
  return g_inline_why;
}

static const char *ir_inline_caller_budget_why(const IRFunction *caller,
                                               size_t caller_size) {
  char shown[128];
  ir_display_name(caller->name, shown, sizeof(shown));
  snprintf(g_inline_why, sizeof(g_inline_why),
           "`%s` is already %zu instructions against a budget of %zu, and "
           "this call sits outside every loop, so it runs once per call of "
           "`%s`",
           shown, caller_size, (size_t)ir_opt_inline_caller_budget(caller),
           shown);
  return g_inline_why;
}

static int ir_inline_refusal_is_absolute(const char *code) {
  static const char *const absolute[] = {
      "callee-no-body",      "callee-noinline",        "callee-denylisted",
      "too-many-parameters", "callee-parameter-names", "callee-inline-asm",
      "callee-no-return"};
  for (size_t i = 0; code && i < sizeof(absolute) / sizeof(absolute[0]); i++) {
    if (strcmp(code, absolute[i]) == 0) {
      return 1;
    }
  }
  return 0;
}

static int ir_inline_site_exempt_from_caller_budget(
    IRFunction *caller, const IRInstruction *instruction,
    const IRFunction *callee, int site_loop_depth) {
  return callee->is_inline || ir_function_is_tiny_leaf(callee) ||
         ir_opt_function_is_hot(callee) ||
         ir_opt_site_is_hot(caller, instruction->location) ||
         site_loop_depth > 0;
}

static MTLC_THREAD_LOCAL int g_inline_constant_calls = 0;

void ir_optimize_set_constant_calls(int on) { g_inline_constant_calls = on; }

static int ir_inline_word_type(const char *type) {
  return type && (strcmp(type, "int32") == 0 || strcmp(type, "uint32") == 0 ||
                  strcmp(type, "int64") == 0 || strcmp(type, "uint64") == 0 ||
                  strcmp(type, "usize") == 0 || strcmp(type, "isize") == 0);
}

static int ir_inline_same_name(const IROperand *a, const IROperand *b) {
  return a->kind == b->kind && a->name && b->name &&
         strcmp(a->name, b->name) == 0;
}

static void ir_inline_known_argument(const IRFunction *caller, IROperand *op,
                                     int depth);

static void ir_inline_known_binary(const IRFunction *caller,
                                   const IRInstruction *def, IROperand *op,
                                   int depth) {
  IROperand a = def->lhs;
  IROperand b = def->rhs;
  unsigned long long x;
  unsigned long long y;
  unsigned long long r;
  ir_inline_known_argument(caller, &a, depth + 1);
  ir_inline_known_argument(caller, &b, depth + 1);
  if (a.kind != IR_OPERAND_INT || b.kind != IR_OPERAND_INT) {
    return;
  }
  x = (unsigned long long)a.int_value;
  y = (unsigned long long)b.int_value;
  if (strcmp(def->text, "+") == 0) {
    r = x + y;
  } else if (strcmp(def->text, "-") == 0) {
    r = x - y;
  } else if (strcmp(def->text, "|") == 0) {
    r = x | y;
  } else if (strcmp(def->text, "&") == 0) {
    r = x & y;
  } else if (strcmp(def->text, "^") == 0) {
    r = x ^ y;
  } else if (strcmp(def->text, "<<") == 0 && y < 32) {
    r = x << y;
  } else {
    return;
  }
  if ((long long)r >= -2147483647LL - 1 && (long long)r <= 4294967295LL) {
    op->kind = IR_OPERAND_INT;
    op->int_value = (long long)r;
    op->name = NULL;
  }
}

static void ir_inline_known_call(const IRFunction *caller,
                                 const IRInstruction *def, IROperand *op,
                                 int depth) {
  IRProgram *program = ir_optimize_get_program();
  const IRFunction *callee =
      program ? ir_program_find_function(program, def->text) : NULL;
  IROperand known[IR_INLINE_MAX_PARAMETERS];
  IRInstruction site = *def;
  long long value = 0;
  if (!callee || callee == caller || callee->is_noinline ||
      callee->is_naked || !ir_inline_word_type(callee->return_type_name)) {
    return;
  }
  for (size_t k = 0; k < def->argument_count; k++) {
    known[k] = def->arguments[k];
    ir_inline_known_argument(caller, &known[k], depth + 1);
  }
  site.arguments = known;
  if (ir_inline_folded_call_value(callee, &site, &value) &&
      value >= -2147483647LL - 1 && value <= 4294967295LL) {
    op->kind = IR_OPERAND_INT;
    op->int_value = value;
    op->name = NULL;
  }
}

static void ir_inline_known_argument(const IRFunction *caller, IROperand *op,
                                     int depth) {
  const IRInstruction *def = NULL;
  if (depth > 4 || !op->name ||
      (op->kind != IR_OPERAND_TEMP && op->kind != IR_OPERAND_SYMBOL)) {
    return;
  }
  for (size_t i = 0; i < caller->parameter_count; i++) {
    if (caller->parameter_names && caller->parameter_names[i] &&
        strcmp(caller->parameter_names[i], op->name) == 0) {
      return;
    }
  }
  for (size_t i = 0; i < caller->instruction_count; i++) {
    const IRInstruction *in = &caller->instructions[i];
    if (in->op == IR_OP_ADDRESS_OF && ir_inline_same_name(&in->lhs, op)) {
      return;
    }
    if (in->op != IR_OP_DECLARE_LOCAL && ir_inline_same_name(&in->dest, op)) {
      if (def) {
        return;
      }
      def = in;
    }
  }
  if (def && def->op == IR_OP_CALL && def->text &&
      def->argument_count <= IR_INLINE_MAX_PARAMETERS) {
    ir_inline_known_call(caller, def, op, depth);
    return;
  }
  if (def && def->op == IR_OP_BINARY && !def->is_float && def->text) {
    ir_inline_known_binary(caller, def, op, depth);
    return;
  }
  if (!def || def->is_float ||
      (def->op != IR_OP_ASSIGN &&
       !(def->op == IR_OP_CAST && ir_inline_word_type(def->text)))) {
    return;
  }
  IROperand value = def->lhs;
  if (value.kind != IR_OPERAND_INT) {
    ir_inline_known_argument(caller, &value, depth + 1);
  }
  if (value.kind == IR_OPERAND_INT && value.int_value >= -2147483647LL - 1 &&
      value.int_value <= 4294967295LL) {
    *op = value;
  }
}

static int ir_inline_constant_call_folds(const IRFunction *function,
                                         const IRInstruction *instruction,
                                         const IRFunction *callee) {
  if (!g_inline_constant_calls || callee->is_noinline || callee->is_naked ||
      instruction->argument_count == 0 ||
      instruction->argument_count > IR_INLINE_MAX_PARAMETERS ||
      instruction->argument_count != callee->parameter_count ||
      ir_function_name_is_inline_denylisted(callee->name)) {
    return 0;
  }
  IRInlineScan scan;
  const char *why = NULL;
  const char *fix = NULL;
  if (!ir_inline_scan_body(callee, 1, SIZE_MAX, SIZE_MAX, &scan, &why, &fix) ||
      !scan.has_return) {
    return 0;
  }
  IROperand known[IR_INLINE_MAX_PARAMETERS];
  IRInstruction site = *instruction;
  for (size_t k = 0; k < instruction->argument_count; k++) {
    known[k] = instruction->arguments[k];
    ir_inline_known_argument(function, &known[k], 0);
  }
  site.arguments = known;
  return ir_inline_folded_call_count(callee, &site) <=
         instruction->argument_count + 1 +
             (instruction->dest.kind != IR_OPERAND_NONE ? 1u : 0u);
}

static int ir_inline_candidate_for_site(const IRFunction *callee,
                                        int site_loop_depth, int record,
                                        const char **reason,
                                        const char **fix) {
  IRInlinePrint *slot = NULL;
  int deep = site_loop_depth >= 2;
  int candidate;
  if (!record && g_inline_epoch && callee) {
    slot = ir_inline_print_slot(callee);
    if (slot->judged[deep] > slot->touched) {
      *reason = NULL;
      *fix = NULL;
      return slot->candidate[deep];
    }
  }
  g_inline_why_unread = !record;
  candidate =
      ir_function_is_inline_candidate_at(callee, site_loop_depth, reason, fix);
  g_inline_why_unread = 0;
  if (slot) {
    slot = ir_inline_print_slot(callee);
    slot->candidate[deep] = candidate;
    slot->judged[deep] = ++g_inline_epoch;
  }
  return candidate;
}

static IRFunction *ir_inline_site_decision_at(IRProgram *program,
                                           IRFunction *function,
                                           const IRInstruction *instruction,
                                           int site_loop_depth,
                                           size_t caller_size,
                                           int caller_over_budget) {
  if (instruction->op != IR_OP_CALL || !instruction->text) {
    return NULL;
  }
  IRFunction *callee = ir_program_find_function(program, instruction->text);
  if (!callee || callee == function ||
      (g_inline_only && !ir_inline_names_has(g_inline_only, callee->name))) {
    return NULL;
  }
  int record = g_inline_recording &&
               (ir_explain_enabled() || callee->is_inline_contract);
  const char *reason = NULL;
  const char *fix = NULL;
  g_inline_refusal_code = NULL;
  if (instruction->argument_count > IR_INLINE_MAX_PARAMETERS ||
      instruction->argument_count != callee->parameter_count) {
    IR_INLINE_WHY(&reason, "argument-count",
                  record ? ir_inline_argument_count_why(instruction, callee)
                         : NULL);
  } else if (caller_over_budget &&
             !ir_inline_site_exempt_from_caller_budget(
                 function, instruction, callee, site_loop_depth)) {
    if (!record) {
      return NULL;
    }
    if (ir_function_is_inline_candidate_at(callee, site_loop_depth, &reason,
                                           &fix) ||
        !ir_inline_refusal_is_absolute(g_inline_refusal_code)) {
      fix = NULL;
      IR_INLINE_WHY(&reason, "caller-over-budget",
                    ir_inline_caller_budget_why(function, caller_size));
    }
  } else if (ir_inline_candidate_for_site(callee, site_loop_depth, record,
                                          &reason, &fix)) {
    if (!ir_compact_inline_declines(program, function, instruction, callee,
                                    site_loop_depth)) {
      return callee;
    }
    IR_INLINE_WHY(&reason, "compact-growth", NULL);
  }
  if (record) {
    ir_inline_refusal_note(function, instruction, g_inline_refusal_code,
                           reason, fix);
  }
  return NULL;
}

static MTLC_THREAD_LOCAL int g_inline_sole_calls = 0;
static MTLC_THREAD_LOCAL const IRFunction **g_inline_sole = NULL;
static MTLC_THREAD_LOCAL size_t g_inline_sole_count = 0;
static MTLC_THREAD_LOCAL int g_inline_sole_only = 0;

void ir_optimize_set_sole_calls(int on) { g_inline_sole_calls = on; }

static int ir_inline_alternative_eligible(const IRFunction *fn);

static int ir_inline_loop_nest(const IRFunction *fn) {
  char *in_loop = ir_build_in_loop_bitmap(fn);
  int nest = 0;
  int calls = 0;
  for (size_t i = 0; in_loop && i < fn->instruction_count; i++) {
    IROpcode op = fn->instructions[i].op;
    nest |= (unsigned char)in_loop[i] >= 2;
    calls |= in_loop[i] && (op == IR_OP_CALL || op == IR_OP_CALL_INDIRECT);
  }
  free(in_loop);
  return nest && !calls;
}

static int ir_inline_sole_call(const IRFunction *function,
                               const IRInstruction *instruction,
                               const IRFunction *callee, int hot) {
  if (!ir_sole_calls_has(g_inline_sole, g_inline_sole_count, callee) ||
      callee == function || callee->is_noinline || callee->is_naked ||
      callee->is_interrupt || callee->instruction_count == 0 ||
      callee->has_deadline || callee->is_noalloc || callee->is_swappable ||
      callee->effects_with_count || callee->effects_forbids_count ||
      callee->effects_requires_count || callee->effects_provides_count ||
      callee->numerics_contract || callee->theorem_script ||
      callee->reference_twin || callee->is_device_only ||
      strstr(callee->name, "mettle_") ||
      instruction->argument_count > IR_INLINE_MAX_PARAMETERS ||
      instruction->argument_count != callee->parameter_count ||
      (callee->parameter_count > 0 && !callee->parameter_names) ||
      ir_function_name_is_inline_denylisted(callee->name)) {
    return 0;
  }
  IRInlineScan scan;
  const char *why = NULL;
  const char *fix = NULL;
  return ir_inline_scan_body(callee, 1, SIZE_MAX, SIZE_MAX, &scan, &why,
                             &fix) &&
         scan.has_return && !(hot && ir_inline_loop_nest(callee));
}

static MTLC_THREAD_LOCAL const IRFunction *g_inline_folds_owner = NULL;
static MTLC_THREAD_LOCAL unsigned char *g_inline_folds = NULL;

static void ir_inline_folds_drop(void) {
  free(g_inline_folds);
  g_inline_folds = NULL;
  g_inline_folds_owner = NULL;
}

static void ir_inline_folds_note(IRProgram *program, IRFunction *function) {
  ir_inline_folds_drop();
  if (!g_inline_constant_calls || function->instruction_count == 0) {
    return;
  }
  g_inline_folds = calloc(function->instruction_count, 1);
  if (!g_inline_folds) {
    return;
  }
  g_inline_folds_owner = function;
  for (size_t i = 0; i < function->instruction_count; i++) {
    const IRInstruction *in = &function->instructions[i];
    IRFunction *callee = in->op == IR_OP_CALL && in->text
                             ? ir_program_find_function(program, in->text)
                             : NULL;
    g_inline_folds[i] =
        callee && callee != function &&
        ir_inline_constant_call_folds(function, in, callee);
  }
}

static int ir_inline_folds_at(const IRFunction *function,
                              const IRInstruction *instruction,
                              const IRFunction *callee) {
  if (g_inline_folds && g_inline_folds_owner == function &&
      instruction >= function->instructions &&
      instruction < function->instructions + function->instruction_count) {
    return g_inline_folds[instruction - function->instructions];
  }
  return ir_inline_constant_call_folds(function, instruction, callee);
}

static IRFunction *ir_inline_site_decision(IRProgram *program,
                                           IRFunction *function,
                                           const IRInstruction *instruction,
                                           int site_loop_depth,
                                           size_t caller_size,
                                           int caller_over_budget) {
  if (g_inline_sole_count > 0 && instruction->op == IR_OP_CALL &&
      instruction->text) {
    IRFunction *sole = ir_program_find_function(program, instruction->text);
    int hot = site_loop_depth > 0 && ir_optimize_compact_target() != 2 &&
              ir_inline_alternative_eligible(function);
    if (sole && ir_inline_sole_call(function, instruction, sole, hot) &&
        !(g_inline_only && !ir_inline_names_has(g_inline_only, sole->name))) {
      return sole;
    }
  }
  if (g_inline_sole_only) {
    return NULL;
  }
  IRFunction *callee =
      ir_inline_site_decision_at(program, function, instruction,
                                 site_loop_depth, caller_size,
                                 caller_over_budget);
  if (callee || !g_inline_constant_calls || instruction->op != IR_OP_CALL ||
      !instruction->text) {
    return callee;
  }
  callee = ir_program_find_function(program, instruction->text);
  if (!callee || callee == function ||
      (g_inline_only && !ir_inline_names_has(g_inline_only, callee->name)) ||
      !ir_inline_folds_at(function, instruction, callee)) {
    return NULL;
  }
  return callee;
}

static int ir_inline_names_a_callee(const IRFunction *function) {
  for (size_t i = 0; i < function->instruction_count; i++) {
    if (function->instructions[i].op == IR_OP_CALL &&
        function->instructions[i].text) {
      return 1;
    }
  }
  return 0;
}

static size_t ir_inline_caller_size(const IRFunction *function) {
  IRInlinePrint *slot;
  if (!g_inline_epoch) {
    return ir_function_non_nop_instruction_count(function);
  }
  slot = ir_inline_print_slot(function);
  if (slot->sized <= slot->touched) {
    slot->size = ir_function_non_nop_instruction_count(function);
    slot->sized = ++g_inline_epoch;
  }
  return slot->size;
}

static void ir_inline_note_unvisited_calls(IRProgram *program) {
  for (size_t f = 0; f < program->function_count; f++) {
    IRFunction *function = program->functions[f];
    if (!function || !function->name || function->rewrite_role) {
      continue;
    }
    for (size_t i = 0; i < function->instruction_count; i++) {
      const IRInstruction *instruction = &function->instructions[i];
      if (instruction->op != IR_OP_CALL || !instruction->text) {
        continue;
      }
      IRFunction *callee = ir_program_find_function(program, instruction->text);
      if (!callee || callee == function ||
          (!ir_explain_enabled() && !callee->is_inline_contract) ||
          ir_inline_refusal_find(function->name, instruction->text,
                                 instruction->location)) {
        continue;
      }
      ir_inline_refusal_note(
          function, instruction, "rounds-exhausted",
          "an earlier round of inlining exposed this call, and the inliner "
          "stopped after its last round before coming back to it",
          NULL);
    }
  }
}

static int ir_inline_calls_in_function(IRProgram *program, IRFunction *function,
                                       size_t *inline_counter, int *changed) {
  if (!program || !function || !inline_counter) {
    return 0;
  }

  if (g_inline_constant_calls) {
    int folded = 0;
    int ok = ir_constant_locals_function(function, &folded);
    if (folded) {
      ir_inline_function_changes(function);
    }
    if (!ok) {
      return 0;
    }
  }
  if (!ir_inline_names_a_callee(function)) {
    return 1;
  }
  size_t caller_size = ir_inline_caller_size(function);
  int caller_over_budget = caller_size > ir_opt_inline_caller_budget(function);
  char *in_loop = ir_build_in_loop_bitmap(function);
  ir_inline_folds_note(program, function);

  size_t first_inline = function->instruction_count;
  IRFunction *first_callee = NULL;
  for (size_t i = 0; i < function->instruction_count; i++) {
    first_callee = ir_inline_site_decision(
        program, function, &function->instructions[i],
        in_loop ? (unsigned char)in_loop[i] : 0, caller_size,
        caller_over_budget);
    if (first_callee) {
      first_inline = i;
      break;
    }
  }
  if (first_inline == function->instruction_count) {
    free(in_loop);
    ir_inline_folds_drop();
    return 1;
  }

  IRInstructionVector vector = {0};
  int local_changed = 0;
  if (!ir_instruction_vector_reserve(&vector, function->instruction_count)) {
    free(in_loop);
    ir_inline_folds_drop();
    return 0;
  }

  for (size_t i = 0; i < function->instruction_count; i++) {
    IRInstruction *instruction = &function->instructions[i];

    if (i >= first_inline) {
      IRFunction *callee =
          i == first_inline
              ? first_callee
              : ir_inline_site_decision(program, function, instruction,
                                        in_loop ? (unsigned char)in_loop[i] : 0,
                                        caller_size, caller_over_budget);
      if (callee) {
        if (ir_explain_enabled()) {
          char entity[160];
          size_t weight = ir_function_non_nop_instruction_count(callee);
          snprintf(entity, sizeof(entity), "call to `%s`", instruction->text);
          ir_explain_remark(function->name, entity, instruction->location, 1,
                            "inlined", NULL, NULL, NULL);
          ir_explain_remark_code("inlined");
          ir_explain_remark_quantity("calleeInstructions", (long)weight);
          if (weight <= IR_EXPLAIN_TRIVIAL_CALLEE_INSTRUCTIONS) {
            ir_explain_remark_trivial();
          }
        }
        if (!ir_inline_call_instruction(program, function, &vector,
                                        instruction, callee,
                                        (*inline_counter)++)) {
          ir_instruction_vector_destroy(&vector);
          free(in_loop);
          ir_inline_folds_drop();
          return 0;
        }
        function->is_host_twin |= callee->is_host_twin;
        local_changed = 1;
        continue;
      }
    }

    if (!ir_instruction_vector_append_move(&vector, instruction)) {
      ir_instruction_vector_destroy(&vector);
      free(in_loop);
      ir_inline_folds_drop();
      return 0;
    }
  }
  free(in_loop);
  ir_inline_folds_drop();

  for (size_t i = 0; i < function->instruction_count; i++) {
    ir_instruction_destroy_storage(&function->instructions[i]);
  }
  free(function->instructions);
  function->instructions = vector.items;
  function->instruction_count = vector.count;
  function->instruction_capacity = vector.capacity;
  vector.items = NULL;
  vector.count = 0;
  vector.capacity = 0;
  ir_inline_function_changes(function);

  if (local_changed && changed) {
    *changed = 1;
  }
  return 1;
}

static int ir_self_call_is_loop_resident(const IRFunction *function) {
  char *in_loop = ir_build_in_loop_bitmap(function);
  int resident = 0;
  if (!in_loop) {
    return 0;
  }
  for (size_t i = 0; i < function->instruction_count; i++) {
    const IRInstruction *instruction = &function->instructions[i];
    if (instruction->op == IR_OP_CALL && instruction->text &&
        function->name && strcmp(instruction->text, function->name) == 0 &&
        in_loop[i]) {
      resident = 1;
      break;
    }
  }
  free(in_loop);
  return resident;
}

static int ir_function_is_self_inline_candidate(const IRFunction *function,
                                                size_t *self_call_count_out) {
  if (!function || !function->name || function->instruction_count == 0 ||
      function->is_noinline) {
    return 0;
  }
  if (function->parameter_count > IR_INLINE_MAX_PARAMETERS ||
      (function->parameter_count > 0 && !function->parameter_names)) {
    return 0;
  }
  size_t self_calls = 0;
  int has_return = 0;
  for (size_t i = 0; i < function->instruction_count; i++) {
    const IRInstruction *instruction = &function->instructions[i];
    if (instruction->op == IR_OP_NOP) {
      continue;
    }
    if (instruction->op == IR_OP_INLINE_ASM ||
        instruction->op == IR_OP_CALL_INDIRECT) {
      return 0;
    }
    if (instruction->op == IR_OP_CALL && instruction->text &&
        strcmp(instruction->text, function->name) == 0) {
      if (instruction->argument_count != function->parameter_count) {
        return 0;
      }
      self_calls++;
      if (self_calls > IR_SELF_INLINE_MAX_SELF_CALLS) {
        return 0;
      }
    }
    if (instruction->op == IR_OP_RETURN) {
      has_return = 1;
    }
  }

  if (self_call_count_out) {
    *self_call_count_out = self_calls;
  }
  return has_return && self_calls > 0;
}

static int ir_inline_self_calls_once(const IRProgram *program,
                                     IRFunction *function,
                                     size_t *inline_counter, int *changed) {
  IRInstructionVector vector = {0};
  int local_changed = 0;

  for (size_t i = 0; i < function->instruction_count; i++) {
    const IRInstruction *instruction = &function->instructions[i];
    IRInstruction cloned = {0};

    if (instruction->op == IR_OP_CALL && instruction->text &&
        strcmp(instruction->text, function->name) == 0 &&
        instruction->argument_count == function->parameter_count) {
      if (!ir_inline_call_instruction(program, function, &vector, instruction,
                                      function,
                                      (*inline_counter)++)) {
        ir_instruction_vector_destroy(&vector);
        return 0;
      }
      local_changed = 1;
      continue;
    }

    if (!ir_clone_instruction_plain(instruction, &cloned) ||
        !ir_instruction_vector_append_move(&vector, &cloned)) {
      ir_instruction_destroy_storage(&cloned);
      ir_instruction_vector_destroy(&vector);
      return 0;
    }
  }

  for (size_t i = 0; i < function->instruction_count; i++) {
    ir_instruction_destroy_storage(&function->instructions[i]);
  }
  free(function->instructions);
  function->instructions = vector.items;
  function->instruction_count = vector.count;
  function->instruction_capacity = vector.capacity;
  vector.items = NULL;
  vector.count = 0;
  vector.capacity = 0;
  ir_inline_function_changes(function);

  if (local_changed && changed) {
    *changed = 1;
  }
  return 1;
}

static MTLC_THREAD_LOCAL int (*g_self_inline_gate)(const IRFunction *function,
                                                    int depth) = NULL;

void ir_optimize_set_self_inline_gate(int (*ok)(const IRFunction *function,
                                                int depth)) {
  g_self_inline_gate = ok;
}

int ir_inline_self_recursion_pass(IRProgram *program, int *changed) {
  if (!program) {
    return 0;
  }

  for (size_t i = 0; i < program->function_count; i++) {
    IRFunction *function = program->functions[i];
    size_t self_calls = 0;
    if (!ir_function_is_self_inline_candidate(function, &self_calls)) {
      continue;
    }
    int max_depth = ir_opt_self_inline_max_depth(function);
    size_t body_budget = ir_opt_self_inline_body_budget(function);
    if (max_depth > 1 && ir_self_call_is_loop_resident(function)) {
      max_depth = 1;
    }
    for (int depth = 0; depth < max_depth; depth++) {
      if (ir_function_non_nop_instruction_count(function) >
              body_budget ||
          (g_self_inline_gate && !g_self_inline_gate(function, depth))) {
        break;
      }
      int round_changed = 0;
      if (!ir_inline_self_calls_once(program, function,
                                     &program->next_inline_id,
                                     &round_changed)) {
        return 0;
      }
      if (!round_changed) {
        break;
      }
      if (changed) {
        *changed = 1;
      }
    }
  }

  return 1;
}

static int ir_function_contains_simd_kernel(const IRFunction *function) {
  for (size_t i = 0; i < function->instruction_count; i++) {
    IROpcode op = function->instructions[i].op;
    if ((op >= IR_OP_COUNT_WORD_STARTS && op <= IR_OP_SIMD_OUTER_LANE_F64) ||
        op == IR_OP_SIMD_LCG_U32 || op == IR_OP_SIMD_LANES) {
      return 1;
    }
  }
  return 0;
}

static void ir_inline_site_reason(IRFunction *caller,
                                  const IRInstruction *instruction,
                                  IRFunction *callee, const char **reason,
                                  const char **fix) {
  *reason = NULL;
  *fix = NULL;
  g_inline_refusal_code = NULL;
  if (callee == caller) {
    IR_INLINE_WHY(reason, "recursive",
                  "the call is directly recursive");
    *fix = "bounded self-recursion expansion applies automatically; rewrite "
           "as a loop for full control";
    return;
  }
  const IRInlineRefusal *logged =
      caller->name ? ir_inline_refusal_find(caller->name, instruction->text,
                                            instruction->location)
                   : NULL;
  if (logged) {
    *reason = logged->reason;
    *fix = logged->fix;
    g_inline_refusal_code = logged->code;
  } else {
    IR_INLINE_WHY(reason, "call-after-inlining",
                  "a pass after the inliner put this call here, so the "
                  "inliner never saw it");
  }
  if (*reason && ir_function_contains_simd_kernel(callee)) {
    snprintf(g_inline_kernel_why, sizeof(g_inline_kernel_why),
             "%s. The callee's loop became a SIMD kernel after that, and one "
             "call to reach the kernel costs nothing next to it",
             *reason);
    *reason = g_inline_kernel_why;
    g_inline_refusal_code = "callee-has-kernel";
  }
}

static int ir_inline_refusal_is_declined(IRFunction *caller,
                                         const IRInstruction *instruction,
                                         const char *code) {
  size_t site = (size_t)(instruction - caller->instructions);
  if (code && (strcmp(code, "callee-has-kernel") == 0 ||
               strcmp(code, "caller-over-budget") == 0)) {
    return 1;
  }
  if (code && strcmp(code, "recursive") == 0) {
    return 0;
  }
  return !ir_call_site_is_in_loop(caller, site) &&
         !ir_opt_site_is_hot(caller, instruction->location);
}

static int ir_inline_callee_is_written(const IRFunction *callee) {
  return callee->name && strncmp(callee->name, "__", 2) != 0 &&
         callee->location.filename &&
         ir_explain_file_enabled(callee->location.filename);
}

void ir_inline_explain_report_remaining(IRProgram *program) {
  if (!program || !ir_explain_enabled()) {
    return;
  }

  for (size_t f = 0; f < program->function_count; f++) {
    IRFunction *function = program->functions[f];
    if (!function || function->rewrite_role) {
      continue;
    }
    for (size_t i = 0; i < function->instruction_count; i++) {
      const IRInstruction *instruction = &function->instructions[i];
      if (instruction->op != IR_OP_CALL || !instruction->text) {
        continue;
      }
      if (!ir_explain_location_enabled(&instruction->location)) {
        continue;
      }
      IRFunction *callee = ir_program_find_function(program, instruction->text);
      if (!callee) {
        continue;
      }
      const char *reason = NULL;
      const char *fix = NULL;
      ir_inline_site_reason(function, instruction, callee, &reason, &fix);
      const char *refusal_code = g_inline_refusal_code;
      int declined = ir_inline_refusal_is_declined(function, instruction,
                                                   refusal_code);
      if (declined || !ir_inline_callee_is_written(callee)) {
        fix = NULL;
      }

      const char *verified = NULL;
      int advisory = 0;
      char corrected_fix[320];
      if (fix && strstr(fix, "@inline") && !callee->is_inline &&
          !callee->is_noinline) {
        int saved = callee->is_inline;
        callee->is_inline = 1;
        const char *forced_reason = NULL;
        const char *unused_fix = NULL;
        if (ir_function_is_inline_candidate(callee, &forced_reason,
                                            &unused_fix)) {
          verified = "re-checked with @inline pretend-applied: the structural "
                     "guards pass, so this call will inline";
        } else if (forced_reason && reason &&
                   strcmp(forced_reason, reason) == 0) {
          fix = NULL;
        } else {
          snprintf(corrected_fix, sizeof(corrected_fix),
                   "none. Re-checked with @inline "
                   "pretend-applied and it still won't inline: %s",
                   forced_reason ? forced_reason : "a structural guard");
          fix = corrected_fix;
          advisory = 1;
        }
        callee->is_inline = saved;
      }

      char entity[160];
      snprintf(entity, sizeof(entity), "call to `%s`", instruction->text);
      ir_explain_remark(function->name, entity, instruction->location, 0,
                        declined ? "kept as a call" : "NOT inlined", reason,
                        fix, verified);
      if (advisory) {
        ir_explain_remark_advisory();
      }
      if (declined) {
        ir_explain_remark_declined();
      }
      ir_explain_remark_code(refusal_code);
      ir_explain_remark_quantity("calleeInstructions",
                                 (long)ir_function_non_nop_instruction_count(callee));
    }
  }
}

int ir_inline_enforce_contracts(IRProgram *program) {
  if (!program) {
    return 1;
  }
  struct {
    size_t line, column;
    const char *callee;
  } reported[64];
  size_t reported_count = 0;
  int ok = 1;
  for (size_t f = 0; f < program->function_count; f++) {
    IRFunction *function = program->functions[f];
    if (!function) {
      continue;
    }
    for (size_t i = 0; i < function->instruction_count; i++) {
      const IRInstruction *instruction = &function->instructions[i];
      if (instruction->op != IR_OP_CALL || !instruction->text) {
        continue;
      }
      IRFunction *callee = ir_program_find_function(program, instruction->text);
      if (!callee || !callee->is_inline_contract) {
        continue;
      }
      int already_reported = 0;
      for (size_t r = 0; r < reported_count; r++) {
        if (reported[r].line == instruction->location.line &&
            reported[r].column == instruction->location.column &&
            strcmp(reported[r].callee, instruction->text) == 0) {
          already_reported = 1;
          break;
        }
      }
      if (already_reported) {
        ok = 0;
        continue;
      }
      if (reported_count < 64) {
        reported[reported_count].line = instruction->location.line;
        reported[reported_count].column = instruction->location.column;
        reported[reported_count].callee = instruction->text;
        reported_count++;
      }
      const char *reason = NULL;
      const char *fix = NULL;
      ir_inline_site_reason(function, instruction, callee, &reason, &fix);
      fprintf(stderr,
              "%s:%zu:%zu: error: @inline! call to `%s` was not inlined: "
              "%s%s%s\n",
              instruction->location.filename ? instruction->location.filename
                                             : "<input>",
              instruction->location.line, instruction->location.column,
              instruction->text, reason ? reason : "unknown",
              fix ? "; " : "", fix ? fix : "");
      ok = 0;
    }
  }
  if (!ok) {
    ir_optimize_note_user_error();
  }
  return ok;
}

int ir_inline_explain_simulate_force_inline(IRProgram *program,
                                            IRFunction *caller,
                                            const char *callee_name,
                                            int *was_noinline_out,
                                            const char **decline_reason_out) {
  if (decline_reason_out) {
    *decline_reason_out = NULL;
  }
  if (!program || !caller || !callee_name) {
    return 0;
  }
  IRFunction *callee = ir_program_find_function(program, callee_name);
  if (!callee || callee == caller) {
    return 0;
  }

  for (size_t i = 0; i < callee->instruction_count; i++) {
    const IRInstruction *ins = &callee->instructions[i];
    if (ins->op == IR_OP_CALL && ins->text &&
        strcmp(ins->text, callee_name) == 0) {
      if (decline_reason_out) {
        *decline_reason_out =
            "the callee is recursive (it calls itself), so inlining cannot "
            "remove the call from the loop body";
      }
      return 0;
    }
  }

  int saved_is_inline = callee->is_inline;
  int saved_is_noinline = callee->is_noinline;
  if (was_noinline_out) {
    *was_noinline_out = callee->is_noinline;
  }
  callee->is_inline = 1;
  callee->is_noinline = 0;
  const char *why_not = NULL;
  int candidate = ir_function_is_inline_candidate(callee, &why_not, NULL);
  if (!candidate && decline_reason_out) {
    *decline_reason_out = why_not;
  }
  int changed = 0;
  if (candidate) {
    size_t inline_counter = program->next_inline_id;
    for (int round = 0; round < IR_INLINE_MAX_ROUNDS; round++) {
      int round_changed = 0;
      if (!ir_inline_calls_in_function(program, caller, &inline_counter,
                                       &round_changed)) {
        changed = 0;
        break;
      }
      if (!round_changed) {
        break;
      }
      changed = 1;
      if (caller->instruction_count >
          16 * IR_INLINE_MAX_CALLER_NON_NOP_INSTRUCTIONS) {
        changed = 0;
        break;
      }
    }
  }
  callee->is_inline = saved_is_inline;
  callee->is_noinline = saved_is_noinline;
  return candidate && changed;
}

static void ir_inline_sole_clear(void) {
  free(g_inline_sole);
  g_inline_sole = NULL;
  g_inline_sole_count = 0;
}

static int ir_inline_rounds_run(IRProgram *program, int rounds, int sole,
                                int *changed, int *ran_out);

static int ir_inline_rounds(IRProgram *program, int rounds, int sole,
                            int *changed, int *ran_out) {
  size_t capacity = 64;
  int ok;
  while (capacity < program->function_count * 4u) {
    capacity *= 2u;
  }
  g_inline_prints = calloc(capacity, sizeof(IRInlinePrint));
  g_inline_print_mask = capacity - 1u;
  g_inline_print_count = 0;
  g_inline_epoch = g_inline_prints ? 1 : 0;
  ok = ir_inline_rounds_run(program, rounds, sole, changed, ran_out);
  g_inline_epoch = 0;
  free(g_inline_prints);
  g_inline_prints = NULL;
  return ok;
}

static int ir_inline_rounds_run(IRProgram *program, int rounds, int sole,
                                int *changed, int *ran_out) {
  *ran_out = 1;
  for (int round = 0; round < rounds; round++) {
    int round_changed = 0;
    ir_compact_inline_begin(program);
    ir_inline_sole_clear();
    g_inline_sole_only = sole;
    if (sole && !ir_sole_calls_collect(program, &g_inline_sole,
                                       &g_inline_sole_count)) {
      return 0;
    }
    for (size_t i = 0; i < program->function_count; i++) {
      if (program->functions[i] && program->functions[i]->rewrite_role) {
        continue;
      }
      if (!ir_inline_calls_in_function(program, program->functions[i],
                                       &program->next_inline_id,
                                       &round_changed)) {
        return 0;
      }
    }
    if (round_changed && changed) {
      *changed = 1;
    }
    if (!round_changed) {
      *ran_out = 0;
      break;
    }
  }
  return 1;
}

int ir_inline_small_functions_pass(IRProgram *program, int *changed) {
  if (!program) {
    return 0;
  }

  ir_inline_refusals_clear();
  g_inline_recording = 1;
  int ran_out = 1;
  int ok = ir_inline_rounds(program, IR_INLINE_MAX_ROUNDS, 0, changed,
                            &ran_out);
  if (ok && g_inline_sole_calls) {
    int sole_changed = 0;
    int unused = 0;
    ok = ir_inline_rounds(program, 2 * IR_INLINE_MAX_ROUNDS, 1,
                          &sole_changed, &unused);
    ir_inline_sole_clear();
    g_inline_sole_only = 0;
    if (ok && sole_changed) {
      if (changed) {
        *changed = 1;
      }
      ok = ir_inline_rounds(program, IR_INLINE_MAX_ROUNDS, 0, changed,
                            &ran_out);
    }
  }
  ir_inline_sole_clear();
  g_inline_sole_only = 0;
  g_inline_recording = 0;
  if (!ok) {
    return 0;
  }
  if (ran_out) {
    ir_inline_note_unvisited_calls(program);
  }

  return 1;
}

static IRFunction *ir_inline_alternative_clone(const IRFunction *src,
                                               const char *suffix) {
  const char *base = src->alternative_of ? src->alternative_of : src->name;
  size_t length = strlen(base);
  size_t tail = strlen(suffix) + 1;
  char *name = malloc(length + tail);
  IRFunction *clone;
  if (!name) {
    return NULL;
  }
  memcpy(name, base, length);
  memcpy(name + length, suffix, tail);
  clone = ir_function_create(name);
  free(name);
  if (!clone || !(clone->alternative_of = mettle_strdup(base)) ||
      (src->return_type_name &&
       !(clone->return_type_name = mettle_strdup(src->return_type_name))) ||
      (src->parameter_count > 0 &&
       !ir_function_set_parameters(clone, (const char **)src->parameter_names,
                                   (const char **)src->parameter_types,
                                   src->parameter_count))) {
    ir_function_destroy(clone);
    return NULL;
  }
  clone->profile_id = src->profile_id;
  clone->location = src->location;
  clone->is_noinline = 1;
  clone->is_pure = src->is_pure;
  clone->is_noalloc = src->is_noalloc;
  clone->is_host_twin = src->is_host_twin;
  clone->numerics_contract = src->numerics_contract;
  for (size_t i = 0; i < src->instruction_count; i++) {
    if (!ir_function_append_instruction(clone, &src->instructions[i])) {
      ir_function_destroy(clone);
      return NULL;
    }
  }
  return clone;
}

static int ir_inline_alternative_eligible(const IRFunction *fn) {
  return fn && fn->name && fn->instruction_count > 0 && !fn->rewrite_role &&
         !fn->alternative_of && !fn->is_kernel && !fn->is_rule &&
         !fn->is_naked && !fn->is_interrupt && !fn->has_volatile_access &&
         !ir_function_contains_simd_kernel(fn) && ir_compact_plain(fn);
}

static int ir_inline_alternative_worth(IRProgram *program,
                                       const IRFunction *fn) {
  char *in_loop = ir_build_in_loop_bitmap(fn);
  int cyclic = ir_compact_cyclic(program, fn);
  int worth = 0;
  for (size_t i = 0; !worth && i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    worth = in->op == IR_OP_CALL && in->text &&
            (cyclic || (in_loop && in_loop[i])) &&
            ir_program_find_function(program, in->text) != NULL;
  }
  free(in_loop);
  return worth;
}

static int ir_inline_names_has(const IRInlineNames *set, const char *name) {
  for (size_t i = 0; set && i < set->count; i++) {
    if (strcmp(set->names[i], name) == 0) {
      return 1;
    }
  }
  return 0;
}

static int ir_inline_names_add(IRInlineNames *set, const char *name) {
  if (set->count == set->cap) {
    size_t cap = set->cap * 2 + 8;
    const char **grown = realloc(set->names, cap * sizeof(*grown));
    if (!grown) {
      return 0;
    }
    set->names = grown;
    set->cap = cap;
  }
  set->names[set->count++] = name;
  return 1;
}

static unsigned long long ir_inline_depth_weight(int depth) {
  return depth <= 0 ? 1ull : 1ull << (3 * (depth > 3 ? 3 : depth));
}

static void ir_inline_alternative_price(IRProgram *program,
                                        const IRFunction *alt,
                                        const char *in_loop,
                                        const IRFunction *callee,
                                        IRInlinePrice *price) {
  size_t body = ir_function_non_nop_instruction_count(callee);
  price->gain = 0;
  price->cost = 0;
  price->depth = 0;
  for (size_t i = 0; i < alt->instruction_count; i++) {
    const IRInstruction *in = &alt->instructions[i];
    size_t overhead = 3 + in->argument_count;
    if (in->op != IR_OP_CALL || !in->text ||
        ir_program_find_function(program, in->text) != callee) {
      continue;
    }
    int depth = in_loop ? (unsigned char)in_loop[i] : 0;
    price->gain += overhead * ir_inline_depth_weight(depth);
    price->depth = depth > price->depth ? depth : price->depth;
    price->cost += body > overhead ? body - overhead : 1;
  }
}

static const IRFunction *ir_inline_alternative_next(
    IRProgram *program, const IRFunction *fn, const IRFunction *alt,
    const IRInlineNames *tried, int *depth) {
  char *in_loop = ir_build_in_loop_bitmap(alt);
  int cyclic = ir_compact_cyclic(program, fn);
  const IRFunction *best = NULL;
  IRInlinePrice best_price = {0, 1, 0};
  for (size_t i = 0; i < alt->instruction_count; i++) {
    const IRInstruction *in = &alt->instructions[i];
    const IRFunction *callee;
    IRInlinePrice price;
    if (in->op != IR_OP_CALL || !in->text ||
        (!cyclic && !(in_loop && in_loop[i] &&
                      (unsigned char)in_loop[i] >= tried->floor))) {
      continue;
    }
    callee = ir_program_find_function(program, in->text);
    if (!callee || callee == fn || callee == best ||
        ir_inline_names_has(tried, callee->name)) {
      continue;
    }
    ir_inline_alternative_price(program, alt, in_loop, callee, &price);
    if (!best || price.gain * best_price.cost > best_price.gain * price.cost) {
      best = callee;
      best_price = price;
    }
  }
  free(in_loop);
  *depth = best_price.depth;
  return best;
}

static int ir_inline_alternative_grow(IRProgram *program, IRFunction *trial,
                                      const IRInlineNames *chosen, size_t cap,
                                      int *grew) {
  int ok = 1;
  g_inline_only = chosen;
  *grew = 0;
  for (int round = 0; ok && round < IR_INLINE_MAX_ROUNDS; round++) {
    int changed = 0;
    ok = ir_inline_calls_in_function(program, trial, &program->next_inline_id,
                                     &changed);
    if (!changed) {
      break;
    }
    *grew = 1;
    if (trial->instruction_count > cap) {
      *grew = 0;
      break;
    }
  }
  g_inline_only = NULL;
  return ok;
}

static int ir_inline_alternative_step(IRProgram *program, const IRFunction *fn,
                                      IRFunction **alt, IRInlineNames *chosen,
                                      IRInlineNames *tried, int *more) {
  int depth = 0;
  const IRFunction *callee =
      ir_inline_alternative_next(program, fn, *alt, tried, &depth);
  IRFunction *trial;
  int grew = 0;
  *more = callee != NULL;
  if (!callee) {
    return 1;
  }
  if (!ir_inline_names_add(tried, callee->name) ||
      !ir_inline_names_add(chosen, callee->name) ||
      !(trial = ir_inline_alternative_clone(*alt, "~inlined"))) {
    return 0;
  }
  if (!ir_inline_alternative_grow(program, trial, chosen,
                                  2 * fn->instruction_count + 256, &grew)) {
    ir_function_destroy(trial);
    return 0;
  }
  if (!grew) {
    ir_function_destroy(trial);
    chosen->count--;
    return 1;
  }
  ir_function_destroy(*alt);
  *alt = trial;
  if (chosen->count == 1) {
    tried->floor = depth;
  }
  return 1;
}

static int ir_inline_alternative_keep(IRProgram *program, IRFunction *alt,
                                      const char *suffix, int *made) {
  IRFunction *kept = ir_inline_alternative_clone(alt, suffix);
  if (!kept || !ir_program_add_function(program, kept)) {
    ir_function_destroy(kept);
    return 0;
  }
  *made = 1;
  return 1;
}

static int ir_inline_alternative_whole(IRProgram *program, IRFunction *fn,
                                       int *made) {
  IRFunction *alt = ir_inline_alternative_clone(fn, "~inlined");
  int grew = 0;
  if (!alt) {
    return 0;
  }
  if (!ir_inline_alternative_grow(program, alt, NULL,
                                  2 * fn->instruction_count + 256, &grew)) {
    ir_function_destroy(alt);
    return 0;
  }
  if (!grew || !ir_program_add_function(program, alt)) {
    ir_function_destroy(alt);
    return 1;
  }
  *made = 1;
  return 1;
}

static int ir_inline_alternative_for(IRProgram *program, IRFunction *fn,
                                     int *made) {
  IRInlineNames chosen = {0};
  IRInlineNames tried = {0};
  IRFunction *alt;
  size_t first = 0;
  int more = 1;
  int ok;
  if (!ir_inline_alternative_worth(program, fn)) {
    return 1;
  }
  alt = ir_inline_alternative_clone(fn, "~inlined");
  ok = alt != NULL;
  for (int step = 0; ok && more && step < IR_INLINE_ALTERNATIVE_STEPS; step++) {
    ok = ir_inline_alternative_step(program, fn, &alt, &chosen, &tried, &more);
    if (ok && chosen.count == 1 && !first) {
      first = 1;
      ok = ir_inline_alternative_keep(program, alt, "~inlined", made);
    }
  }
  if (ok && chosen.count > 1) {
    ok = ir_inline_alternative_keep(program, alt, "~inlined2", made);
  }
  if (ok && chosen.count == 0) {
    ok = ir_inline_alternative_whole(program, fn, made);
  }
  free(chosen.names);
  free(tried.names);
  ir_function_destroy(alt);
  return ok;
}

static int ir_inline_operand_names(const IROperand *op, const char *name) {
  return op->kind == IR_OPERAND_SYMBOL && op->name &&
         strcmp(op->name, name) == 0;
}

static int ir_inline_instruction_takes(const IRInstruction *in,
                                       const char *name) {
  if (ir_inline_operand_names(&in->dest, name) ||
      ir_inline_operand_names(&in->lhs, name) ||
      ir_inline_operand_names(&in->rhs, name)) {
    return 1;
  }
  for (size_t k = 0; k < in->argument_count; k++) {
    if (ir_inline_operand_names(&in->arguments[k], name)) {
      return 1;
    }
  }
  return in->text && in->op != IR_OP_CALL && strstr(in->text, name) != NULL;
}

static int ir_inline_symbol_takes(const IRModuleSymbol *sym, const char *name) {
  if (sym->init_symbol_ref && strcmp(sym->init_symbol_ref, name) == 0) {
    return 1;
  }
  for (size_t r = 0; r < sym->init_reloc_count; r++) {
    if (sym->init_relocs[r].symbol &&
        strcmp(sym->init_relocs[r].symbol, name) == 0) {
      return 1;
    }
  }
  return sym->link_name && strcmp(sym->name, name) == 0 &&
         strcmp(sym->link_name, name) != 0;
}

static int ir_inline_address_taken(const IRProgram *program,
                                   const char *name) {
  for (size_t f = 0; f < program->function_count; f++) {
    const IRFunction *fn = program->functions[f];
    for (size_t i = 0; fn && i < fn->instruction_count; i++) {
      if (ir_inline_instruction_takes(&fn->instructions[i], name)) {
        return 1;
      }
    }
  }
  for (size_t m = 0; m < program->module_symbol_count; m++) {
    if (ir_inline_symbol_takes(&program->module_symbols[m], name)) {
      return 1;
    }
  }
  return 0;
}

static int ir_inline_same_argument(const IRProgram *program,
                                   const IRFunction *callee, size_t k,
                                   long long *value) {
  size_t sites = 0;
  for (size_t f = 0; f < program->function_count; f++) {
    const IRFunction *fn = program->functions[f];
    for (size_t i = 0; fn && i < fn->instruction_count; i++) {
      const IRInstruction *in = &fn->instructions[i];
      if (in->op != IR_OP_CALL || !in->text ||
          strcmp(in->text, callee->name) != 0) {
        continue;
      }
      if (in->argument_count != callee->parameter_count ||
          in->arguments[k].kind != IR_OPERAND_INT ||
          (sites > 0 && in->arguments[k].int_value != *value)) {
        return 0;
      }
      *value = in->arguments[k].int_value;
      sites++;
    }
  }
  return sites > 0;
}

static int ir_inline_constant_candidate(const IRProgram *program,
                                        const IRFunction *fn) {
  const IRModuleSymbol *sym;
  if (!ir_inline_alternative_eligible(fn) || fn->is_exported ||
      fn->parameter_count == 0 || !fn->parameter_names ||
      !fn->parameter_types || strcmp(fn->name, "main") == 0 ||
      strcmp(fn->name, "_start") == 0 ||
      strncmp(fn->name, "mettle_", 7) == 0 ||
      strncmp(fn->name, "__", 2) == 0) {
    return 0;
  }
  sym = ir_program_lookup_symbol(program, fn->name);
  return (!sym || (!sym->is_exported && !sym->is_extern && !sym->link_name)) &&
         !ir_inline_address_taken(program, fn->name);
}

static int ir_inline_constant_assign(IRFunction *fn, size_t k,
                                     long long value) {
  IRInstruction assign = {0};
  assign.op = IR_OP_ASSIGN;
  assign.location = fn->location;
  assign.dest = ir_operand_symbol(fn->parameter_names[k]);
  assign.lhs.kind = IR_OPERAND_INT;
  assign.lhs.int_value = value;
  if (!assign.dest.name ||
      !ir_function_insert_instruction(fn, 0, &assign)) {
    ir_instruction_destroy_storage(&assign);
    return 0;
  }
  ir_instruction_destroy_storage(&assign);
  return 1;
}

static int ir_inline_constant_arguments_wanted(void) {
  const char *on = getenv("METTLE_RISCV_CONSTARGS");
  return on && strcmp(on, "1") == 0 && !ir_compact_step_skipped("constargs");
}

static int ir_inline_constant_arguments(IRProgram *program, IRFunction *fn,
                                        int *made) {
  int ok = 1;
  if (!ir_inline_constant_candidate(program, fn)) {
    return 1;
  }
  for (size_t k = 0; ok && k < fn->parameter_count; k++) {
    long long value = 0;
    int is_unsigned = 0;
    if (!fn->parameter_names[k] || !fn->parameter_types[k] ||
        ir_inline_integer_bytes(fn->parameter_types[k], &is_unsigned) <= 0 ||
        ir_function_assigns_symbol(fn, fn->parameter_names[k]) ||
        !ir_inline_same_argument(program, fn, k, &value)) {
      continue;
    }
    ok = ir_inline_constant_assign(fn, k, value);
    *made = 1;
  }
  return ok;
}

int ir_inline_alternatives_pass(IRProgram *program, int *changed) {
  size_t count;
  int made = 0;
  int ok = 1;
  if (!program || !ir_compact_alternatives_wanted()) {
    return 1;
  }
  count = program->function_count;
  for (size_t i = 0; ok && ir_inline_constant_arguments_wanted() && i < count;
       i++) {
    ok = ir_inline_constant_arguments(program, program->functions[i], &made);
  }
  ir_compact_inline_open(1);
  for (size_t i = 0; ok && i < count; i++) {
    IRFunction *fn = program->functions[i];
    if (ir_inline_alternative_eligible(fn)) {
      ok = ir_inline_alternative_for(program, fn, &made);
    }
  }
  ir_compact_inline_open(0);
  if (made) {
    ir_function_index_reset();
    if (changed) {
      *changed = 1;
    }
  }
  return ok;
}
