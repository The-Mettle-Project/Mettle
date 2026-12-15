
#include "type_checker_internal.h"
#include "ownership.h"
#include "../ir/ir_explain_memory.h"
#include "../ir/ir_explain_ledger.h"
#include "codegen/target.h"
#include "../proof/smt.h"
#include "static_init.h"
#include <stdlib.h>
#include <stdio.h>

#define MEM_MAX_LOCALS 256
#define MEM_MAX_PARAMS 32
#define MEM_SUMMARY_MAX_ITER 8

typedef enum {
  MEM_FREED_NO = 0,
  MEM_FREED_DEFINITE = 1,
  MEM_FREED_MAYBE = 2
} MemFreedState;

typedef enum {
  BORROW_OK = 0,
  BORROW_SCOPE,
  BORROW_REALLOC,
  BORROW_FREE
} BorrowKill;

typedef enum {
  MEM_MODE_LOCAL = 0,
  MEM_MODE_SUMMARY,
  MEM_MODE_INTERPROC
} MemMode;

typedef struct {
  const char *name;
  FunctionDeclaration *fn;
  unsigned frees_definite;
  unsigned frees_maybe;
  unsigned stores;
  int returns_fresh;
  unsigned stores_elsewhere;
  unsigned returned_params;
  int returns_other;
  unsigned held_params;
} MemFnSummary;

typedef struct {
  MemFnSummary *items;
  size_t count;
  size_t *buckets;
  size_t bucket_count;
} MemSummaryTable;

typedef struct {
  const char *name;
  const char *type_name;
  SourceLocation decl_loc;
  int param_index;
  int is_stack;
  int is_pointer;
  int reassigned;
  MemFreedState freed;
  SourceLocation freed_loc;
  const char *freed_via;
  int holds_alloc;
  SourceLocation alloc_loc;
  const char *alloc_via;
  int escaped;
  int ever_freed;
  const char *points_to_stack;
  size_t points_to_slot;
  int out_of_scope;
  int scope_level;
  const char *borrows_heap;
  BorrowKill borrow_dangling;
  SourceLocation borrow_killed_loc;
  const char *borrow_killed_via;
  int alias_group;
  const char *freed_alias;
  int freed_realloc;
  int maybe_reported;
  int leak_reported;
  int null_tested;
  int tested_in_condition;
  int is_literal_text;
  const char *interior_of;
  long long interior_offset;
  long long heap_bytes;
  const char *slice_of_stack;
  long long slice_length;
  const char *holds_stack_address;
  int is_null;
  SourceLocation null_loc;
  int is_wild;
  long long wild_value;
  SourceLocation wild_loc;
  long long points_to_offset;
  int has_const_value;
  long long const_value;
  int handed_over;
  SourceLocation handover_loc;
  const char *handover_via;
  const FunctionDeclaration *handover_fn;
  unsigned param_alias_mask;
  unsigned held_param_mask;
  const char *held_stack_via_call;
  const char *held_stack_callee;
  unsigned version;
  SmtTerm freed_when;
  int address_state;
} MemLocal;

typedef struct {
  size_t slot;
  size_t arm;
  SourceLocation loc;
} MemArmNull;

typedef struct {
  TypeChecker *checker;
  FunctionDeclaration *fn;
  SourceLocation fn_loc;
  MemMode mode;
  const MemSummaryTable *summaries;
  MemFnSummary *collect;
  size_t local_count;
  int depth;
  int scope_level;
  int next_alias_group;
  int in_defer;
  int in_condition;
  int fn_returns_pointer;
  int saw_value_return;
  int returns_all_fresh;
  int had_error;
  int guarded;
  MemArmNull arm_null;
  struct MemExit *exits;
  SmtCtx *smt;
  SmtTerm path;
  const ASTNode **name_memo_nodes;
  size_t *name_memo_values;
  size_t name_memo_cap;
  size_t name_memo_count;
  MemLocal locals[MEM_MAX_LOCALS];
} MemCtx;

static unsigned g_mem_version;
static SmtCtx *g_mem_join_smt;

static int mem_type_is_pointer(const char *type_name) {
  size_t len = type_name ? strlen(type_name) : 0;
  if (len == 0) {
    return 0;
  }
  if (type_name[len - 1] == '*') {
    return 1;
  }
  return strcmp(type_name, "cstring") == 0 ||
         strcmp(type_name, "rawptr") == 0 ||
         strcmp(type_name, "string") == 0 ||
         strncmp(type_name, "Fn(", 3) == 0;
}

static long long mem_scalar_size(MemCtx *ctx, const char *type_name) {
  if (!type_name) {
    return 0;
  }
  if (mem_type_is_pointer(type_name)) {
    return 8;
  }
  if (strcmp(type_name, "int8") == 0 || strcmp(type_name, "uint8") == 0 ||
      strcmp(type_name, "bool") == 0) {
    return 1;
  }
  if (strcmp(type_name, "int16") == 0 || strcmp(type_name, "uint16") == 0) {
    return 2;
  }
  if (strcmp(type_name, "int32") == 0 || strcmp(type_name, "uint32") == 0 ||
      strcmp(type_name, "float32") == 0) {
    return 4;
  }
  if (strcmp(type_name, "int64") == 0 || strcmp(type_name, "uint64") == 0 ||
      strcmp(type_name, "float64") == 0) {
    return 8;
  }
  if (strcmp(type_name, "string") == 0) {
    return 16;
  }
  Type *type = type_checker_get_type_by_name(ctx->checker, (char *)type_name);
  return type && type->size > 0 ? (long long)type->size : 0;
}

static int mem_array_extent(MemCtx *ctx, const char *type_name,
                            long long *count_out, long long *elem_size_out) {
  const char *bracket = type_name ? strchr(type_name, '[') : NULL;
  if (!bracket || bracket == type_name || strchr(bracket + 1, '[')) {
    return 0;
  }
  char *end = NULL;
  long long n = strtoll(bracket + 1, &end, 10);
  if (!end || *end != ']' || n <= 0) {
    return 0;
  }
  char elem[96];
  size_t elem_len = (size_t)(bracket - type_name);
  if (elem_len >= sizeof(elem)) {
    return 0;
  }
  memcpy(elem, type_name, elem_len);
  elem[elem_len] = '\0';
  long long elem_size = mem_scalar_size(ctx, elem);
  if (elem_size <= 0) {
    return 0;
  }
  *count_out = n;
  *elem_size_out = elem_size;
  return 1;
}

static MemFnSummary *mem_summary_find(const MemSummaryTable *table,
                                      const char *name) {
  if (!table || !name) {
    return NULL;
  }
  if (table->bucket_count) {
    size_t b = mettle_fnv1a_hash(name) & (table->bucket_count - 1);
    while (table->buckets[b]) {
      MemFnSummary *s = &table->items[table->buckets[b] - 1];
      if (strcmp(s->name, name) == 0) {
        return s;
      }
      b = (b + 1) & (table->bucket_count - 1);
    }
    return NULL;
  }
  for (size_t i = 0; i < table->count; i++) {
    if (strcmp(table->items[i].name, name) == 0) {
      return &table->items[i];
    }
  }
  return NULL;
}

static void mem_summary_index_put(MemSummaryTable *table, size_t slot) {
  if (!table->bucket_count) {
    return;
  }
  size_t b =
      mettle_fnv1a_hash(table->items[slot].name) & (table->bucket_count - 1);
  while (table->buckets[b]) {
    b = (b + 1) & (table->bucket_count - 1);
  }
  table->buckets[b] = slot + 1;
}

static MemLocal *mem_referent(MemCtx *ctx, MemLocal *borrow);

static MemLocal *mem_find_local(MemCtx *ctx, const char *name) {
  if (!name) {
    return NULL;
  }
  for (size_t i = ctx->local_count; i > 0; i--) {
    if (!ctx->locals[i - 1].out_of_scope &&
        strcmp(ctx->locals[i - 1].name, name) == 0) {
      return &ctx->locals[i - 1];
    }
  }
  for (size_t i = ctx->local_count; i > 0; i--) {
    if (strcmp(ctx->locals[i - 1].name, name) == 0) {
      return &ctx->locals[i - 1];
    }
  }
  return NULL;
}

static size_t mem_name_memo_slot(const MemCtx *ctx, const ASTNode *node) {
  uint64_t h = (uint64_t)(uintptr_t)node * 0x9e3779b97f4a7c15ull;
  return (size_t)(h >> 32) & (ctx->name_memo_cap - 1u);
}

static int mem_name_memo_get(const MemCtx *ctx, const ASTNode *node,
                             int *out) {
  if (!ctx->name_memo_cap) {
    return 0;
  }
  for (size_t at = mem_name_memo_slot(ctx, node); ctx->name_memo_nodes[at];
       at = (at + 1u) & (ctx->name_memo_cap - 1u)) {
    if (ctx->name_memo_nodes[at] == node) {
      size_t value = ctx->name_memo_values[at];
      if ((value >> 1) != ctx->local_count) {
        return 0;
      }
      *out = (int)(value & 1u);
      return 1;
    }
  }
  return 0;
}

static void mem_name_memo_put(MemCtx *ctx, const ASTNode *node, int holds) {
  if ((ctx->name_memo_count + 1u) * 2u > ctx->name_memo_cap) {
    size_t old_cap = ctx->name_memo_cap;
    const ASTNode **old_nodes = ctx->name_memo_nodes;
    size_t *old_values = ctx->name_memo_values;
    size_t cap = old_cap ? old_cap * 2u : 256u;
    const ASTNode **nodes = calloc(cap, sizeof(*nodes));
    size_t *values = malloc(cap * sizeof(*values));
    if (!nodes || !values) {
      free(nodes);
      free(values);
      return;
    }
    ctx->name_memo_nodes = nodes;
    ctx->name_memo_values = values;
    ctx->name_memo_cap = cap;
    for (size_t i = 0; i < old_cap; i++) {
      if (old_nodes[i]) {
        size_t at = mem_name_memo_slot(ctx, old_nodes[i]);
        while (nodes[at]) {
          at = (at + 1u) & (cap - 1u);
        }
        nodes[at] = old_nodes[i];
        values[at] = old_values[i];
      }
    }
    free(old_nodes);
    free(old_values);
  }
  size_t at = mem_name_memo_slot(ctx, node);
  while (ctx->name_memo_nodes[at] && ctx->name_memo_nodes[at] != node) {
    at = (at + 1u) & (ctx->name_memo_cap - 1u);
  }
  ctx->name_memo_count += ctx->name_memo_nodes[at] == NULL;
  ctx->name_memo_nodes[at] = node;
  ctx->name_memo_values[at] = (ctx->local_count << 1) | (holds ? 1u : 0u);
}

static int mem_names_local(MemCtx *ctx, const ASTNode *node) {
  if (!node) {
    return 0;
  }
  if (node->type == AST_IDENTIFIER) {
    return node->data &&
           mem_find_local(ctx, ((const Identifier *)node->data)->name) != NULL;
  }
  int holds = 0;
  if (mem_name_memo_get(ctx, node, &holds)) {
    return holds;
  }
  for (size_t i = 0; i < node->child_count && !holds; i++) {
    holds = mem_names_local(ctx, node->children[i]);
  }
  mem_name_memo_put(ctx, node, holds);
  return holds;
}

static void mem_ctx_release(MemCtx *ctx) {
  free(ctx->name_memo_nodes);
  free(ctx->name_memo_values);
  ctx->name_memo_nodes = NULL;
  ctx->name_memo_values = NULL;
  ctx->name_memo_cap = 0;
  ctx->name_memo_count = 0;
}

static int mem_eval_constant(MemCtx *ctx, ASTNode *expression,
                             long long *out_value) {
  return !mem_names_local(ctx, expression) &&
         type_checker_eval_integer_constant_with_checker(ctx->checker,
                                                         expression, out_value);
}

typedef int (*MemVisit)(MemCtx *ctx, const ASTNode *node, const char *name);

static int mem_child_of(const ASTNode *node, const ASTNode *part) {
  for (size_t i = 0; part && i < node->child_count; i++) {
    if (node->children[i] == part) {
      return 1;
    }
  }
  return 0;
}

static int mem_visit_part(MemCtx *ctx, const ASTNode *node,
                          const ASTNode *part, MemVisit visit,
                          const char *name) {
  return part && !mem_child_of(node, part) && visit(ctx, part, name);
}

static int mem_visit_parts(MemCtx *ctx, const ASTNode *node, MemVisit visit,
                           const char *name) {
  for (size_t i = 0; i < node->child_count; i++) {
    if (visit(ctx, node->children[i], name)) {
      return 1;
    }
  }
  if (node->type == AST_IF_STATEMENT && node->data) {
    const IfStatement *s = (const IfStatement *)node->data;
    if (mem_visit_part(ctx, node, s->condition, visit, name) ||
        mem_visit_part(ctx, node, s->then_branch, visit, name) ||
        mem_visit_part(ctx, node, s->else_branch, visit, name)) {
      return 1;
    }
    for (size_t i = 0; i < s->else_if_count; i++) {
      if (mem_visit_part(ctx, node, s->else_ifs[i].condition, visit, name) ||
          mem_visit_part(ctx, node, s->else_ifs[i].body, visit, name)) {
        return 1;
      }
    }
  } else if (node->type == AST_WHILE_STATEMENT && node->data) {
    const WhileStatement *s = (const WhileStatement *)node->data;
    return mem_visit_part(ctx, node, s->condition, visit, name) ||
           mem_visit_part(ctx, node, s->body, visit, name);
  } else if (node->type == AST_FOR_STATEMENT && node->data) {
    const ForStatement *s = (const ForStatement *)node->data;
    return mem_visit_part(ctx, node, s->initializer, visit, name) ||
           mem_visit_part(ctx, node, s->condition, visit, name) ||
           mem_visit_part(ctx, node, s->increment, visit, name) ||
           mem_visit_part(ctx, node, s->body, visit, name);
  }
  return 0;
}

static const ASTNode *mem_address_root(const ASTNode *node) {
  while (node && node->data && (node->type == AST_MEMBER_ACCESS ||
                                node->type == AST_INDEX_EXPRESSION)) {
    node = node->type == AST_MEMBER_ACCESS
               ? ((const MemberAccess *)node->data)->object
               : ((const ArrayIndexExpression *)node->data)->array;
  }
  return node;
}

static int mem_ast_takes_address(MemCtx *ctx, const ASTNode *node,
                                 const char *name) {
  if (!node) {
    return 0;
  }
  if (node->type == AST_UNARY_EXPRESSION && node->data) {
    const UnaryExpression *unary = (const UnaryExpression *)node->data;
    const ASTNode *root = mem_address_root(unary->operand);
    if (unary->operator && strcmp(unary->operator, "&") == 0 && root &&
        root->type == AST_IDENTIFIER && root->data &&
        strcmp(((const Identifier *)root->data)->name, name) == 0) {
      return 1;
    }
    if (mem_visit_part(ctx, node, unary->operand, mem_ast_takes_address,
                       name)) {
      return 1;
    }
  }
  return mem_visit_parts(ctx, node, mem_ast_takes_address, name);
}

static int mem_address_taken(MemCtx *ctx, MemLocal *local) {
  if (!local->address_state) {
    local->address_state =
        mem_ast_takes_address(ctx, ctx->fn->body, local->name) ? 2 : 1;
  }
  return local->address_state == 2;
}

static int mem_holds_scalar(MemCtx *ctx, MemLocal *local) {
  const char *type = local->type_name;
  if (!type || strstr(type, "float") || mem_address_taken(ctx, local)) {
    return 0;
  }
  return local->is_pointer ||
         (mem_scalar_size(ctx, type) > 0 && mem_scalar_size(ctx, type) <= 8 &&
          (strncmp(type, "int", 3) == 0 || strncmp(type, "uint", 4) == 0 ||
           strcmp(type, "bool") == 0 || strcmp(type, "char") == 0));
}

static SmtTerm mem_value_term(MemCtx *ctx, ASTNode *node) {
  long long value = 0;
  if (!node) {
    return 0;
  }
  if (node->type == AST_NUMBER_LITERAL && node->data &&
      !((NumberLiteral *)node->data)->is_float) {
    return smt_bv_i64(ctx->smt, 64, ((NumberLiteral *)node->data)->int_value);
  }
  if (type_checker_is_null_pointer_constant(node)) {
    return smt_bv_u64(ctx->smt, 64, 0);
  }
  if (node->type == AST_IDENTIFIER && node->data) {
    MemLocal *local = mem_find_local(ctx, ((Identifier *)node->data)->name);
    if (local && mem_holds_scalar(ctx, local)) {
      char name[64];
      snprintf(name, sizeof(name), "m%zu@%u", (size_t)(local - ctx->locals),
               local->version);
      return smt_var(ctx->smt, name, smt_bv_sort(ctx->smt, 64));
    }
  }
  if (mem_eval_constant(ctx, node, &value)) {
    return smt_bv_i64(ctx->smt, 64, value);
  }
  return 0;
}

static SmtTerm mem_compare_term(MemCtx *ctx, BinaryExpression *binary) {
  SmtTerm a = mem_value_term(ctx, binary->left);
  SmtTerm b = mem_value_term(ctx, binary->right);
  const char *op = binary->operator;
  if (!a || !b) {
    return 0;
  }
  int is_unsigned =
      binary->left && binary->right &&
      type_checker_compare_is_unsigned(binary->left->resolved_type,
                                       binary->right->resolved_type);
  SmtKind lt = is_unsigned ? SMT_K_BVULT : SMT_K_BVSLT;
  SmtKind le = is_unsigned ? SMT_K_BVULE : SMT_K_BVSLE;
  if (strcmp(op, "==") == 0) {
    return smt_eq(ctx->smt, a, b);
  }
  if (strcmp(op, "!=") == 0) {
    return smt_not(ctx->smt, smt_eq(ctx->smt, a, b));
  }
  if (strcmp(op, "<") == 0) {
    return smt_mk2(ctx->smt, lt, a, b);
  }
  if (strcmp(op, "<=") == 0) {
    return smt_mk2(ctx->smt, le, a, b);
  }
  if (strcmp(op, ">") == 0) {
    return smt_mk2(ctx->smt, lt, b, a);
  }
  if (strcmp(op, ">=") == 0) {
    return smt_mk2(ctx->smt, le, b, a);
  }
  return 0;
}

static SmtTerm mem_condition_term(MemCtx *ctx, ASTNode *node) {
  SmtTerm out = 0;
  if (!ctx->smt) {
    return 0;
  }
  if (node && node->type == AST_BINARY_EXPRESSION && node->data) {
    BinaryExpression *binary = (BinaryExpression *)node->data;
    if (binary->operator && strcmp(binary->operator, "&&") == 0) {
      return smt_and(ctx->smt, mem_condition_term(ctx, binary->left),
                     mem_condition_term(ctx, binary->right));
    }
    if (binary->operator && strcmp(binary->operator, "||") == 0) {
      return smt_or(ctx->smt, mem_condition_term(ctx, binary->left),
                    mem_condition_term(ctx, binary->right));
    }
    out = binary->operator ? mem_compare_term(ctx, binary) : 0;
  } else if (node && node->type == AST_UNARY_EXPRESSION && node->data) {
    UnaryExpression *unary = (UnaryExpression *)node->data;
    if (unary->operator && strcmp(unary->operator, "!") == 0) {
      return smt_not(ctx->smt, mem_condition_term(ctx, unary->operand));
    }
  } else {
    SmtTerm value = mem_value_term(ctx, node);
    out = value ? smt_not(ctx->smt,
                          smt_eq(ctx->smt, value, smt_bv_u64(ctx->smt, 64, 0)))
                : 0;
  }
  return out ? out : smt_fresh(ctx->smt, "c", smt_bool_sort(ctx->smt));
}

static int mem_paths_apart(MemCtx *ctx, SmtTerm a, SmtTerm b) {
  if (!ctx->smt || !a || !b) {
    return 0;
  }
  SmtTerm both = smt_and(ctx->smt, a, b);
  return both == smt_false(ctx->smt) ||
         smt_prove(ctx->smt, smt_not(ctx->smt, both), 0, 1000, NULL) ==
             SMT_UNSAT;
}

static int mem_bump_assigned(MemCtx *ctx, const ASTNode *node,
                             const char *unused) {
  (void)unused;
  if (!node) {
    return 0;
  }
  if (node->type == AST_ASSIGNMENT && node->data) {
    const Assignment *assign = (const Assignment *)node->data;
    MemLocal *local = !assign->target && assign->variable_name
                          ? mem_find_local(ctx, assign->variable_name)
                          : NULL;
    if (local) {
      local->version = ++g_mem_version;
    }
  }
  mem_visit_parts(ctx, node, mem_bump_assigned, unused);
  return 0;
}

static MemLocal *mem_referent(MemCtx *ctx, MemLocal *borrow) {
  if (!ctx || !borrow || !borrow->points_to_stack) {
    return NULL;
  }
  if (borrow->points_to_slot > 0 &&
      borrow->points_to_slot <= ctx->local_count) {
    return &ctx->locals[borrow->points_to_slot - 1];
  }
  return mem_find_local(ctx, borrow->points_to_stack);
}

static MemLocal *mem_add_local(MemCtx *ctx, const char *name,
                               const char *type_name, SourceLocation loc,
                               int param_index) {
  if (!name || !type_name || ctx->local_count >= MEM_MAX_LOCALS) {
    return NULL;
  }
  MemLocal *local = &ctx->locals[ctx->local_count++];
  memset(local, 0, sizeof(*local));
  local->name = name;
  local->type_name = type_name;
  local->decl_loc = loc;
  local->param_index = param_index;
  local->is_pointer = mem_type_is_pointer(type_name);
  local->is_stack = param_index < 0 && !local->is_pointer &&
                    strncmp(type_name, "fn", 2) != 0;
  local->scope_level = ctx->scope_level;
  local->version = ++g_mem_version;
  return local;
}

static void mem_warn(MemCtx *ctx, const char *code, SourceLocation loc,
                     const char *fmt, ...) {
  char message[512];
  va_list args;
  if (ctx->mode == MEM_MODE_SUMMARY) {
    return;
  }
  va_start(args, fmt);
  vsnprintf(message, sizeof(message), fmt, args);
  va_end(args);
  error_reporter_add_warning(ctx->checker->error_reporter, ERROR_SEMANTIC, loc,
                             message);
  error_reporter_set_last_code(ctx->checker->error_reporter, code);
  ir_explain_memory_note(
      error_reporter_current_filename(ctx->checker->error_reporter), 0,
      loc.line, code, message, NULL);
}

static void mem_warn_suggest(MemCtx *ctx, const char *code, SourceLocation loc,
                             const char *suggestion, const char *fmt, ...) {
  char message[512];
  va_list args;
  if (ctx->mode == MEM_MODE_SUMMARY) {
    return;
  }
  va_start(args, fmt);
  vsnprintf(message, sizeof(message), fmt, args);
  va_end(args);
  error_reporter_add_warning_with_suggestion(ctx->checker->error_reporter,
                                             ERROR_SEMANTIC, loc, message,
                                             suggestion);
  error_reporter_set_last_code(ctx->checker->error_reporter, code);
  ir_explain_memory_note(
      error_reporter_current_filename(ctx->checker->error_reporter), 0,
      loc.line, code, message, suggestion);
}

static void mem_error(MemCtx *ctx, const char *code, SourceLocation loc,
                      const char *suggestion, const char *fmt, ...) {
  char message[512];
  va_list args;
  if (ctx->mode != MEM_MODE_LOCAL) {
    return;
  }
  va_start(args, fmt);
  vsnprintf(message, sizeof(message), fmt, args);
  va_end(args);
  error_reporter_add_error_with_suggestion(ctx->checker->error_reporter,
                                           ERROR_SEMANTIC, loc, message,
                                           suggestion);
  error_reporter_set_last_code(ctx->checker->error_reporter, code);
  ir_explain_memory_note(
      error_reporter_current_filename(ctx->checker->error_reporter), 1,
      loc.line, code, message, suggestion);
  ctx->checker->has_error = 1;
  ctx->had_error = 1;
}

static int g_mem_allow_faults;

void type_checker_set_allow_faults(int enabled) {
  g_mem_allow_faults = enabled;
}

int type_checker_report_memory(TypeChecker *checker, int fatal,
                               const char *code, SourceLocation loc,
                               const char *label, SourceLocation note_loc,
                               const char *note, const char *suggestion,
                               const char *message) {
  ErrorReporter *reporter = checker->error_reporter;
  SourceSpan span = source_span_from_location(loc, 1);
  if (fatal && !g_mem_allow_faults) {
    error_reporter_add_error_with_span_and_suggestion(
        reporter, ERROR_SEMANTIC, span, message, suggestion);
  } else {
    error_reporter_add_warning_span_suggestion(reporter, ERROR_SEMANTIC, span,
                                               message, suggestion);
  }
  error_reporter_set_last_code(reporter, code);
  if (label) {
    error_reporter_set_last_label(reporter, label);
  }
  if (note && note_loc.line > 0) {
    error_reporter_add_note_of_span(reporter,
                                    source_span_from_location(note_loc, 1),
                                    note);
  }
  ir_explain_memory_note(error_reporter_current_filename(reporter),
                         fatal && !g_mem_allow_faults, loc.line, code, message,
                         suggestion);
  if (fatal && !g_mem_allow_faults) {
    checker->has_error = 1;
    return 1;
  }
  return 0;
}

static void mem_report(MemCtx *ctx, int fatal, const char *code,
                       SourceLocation loc, const char *label,
                       SourceLocation note_loc, const char *note,
                       const char *suggestion, const char *message) {
  if (type_checker_report_memory(ctx->checker, fatal, code, loc, label,
                                 note_loc, note, suggestion, message)) {
    ctx->had_error = 1;
  }
}

static void mem_fail(MemCtx *ctx, MemMode mode, const char *code,
                     SourceLocation loc, const char *label,
                     SourceLocation note_loc, const char *note,
                     const char *suggestion, const char *fmt, ...) {
  char message[512];
  va_list args;
  if (ctx->mode != mode) {
    return;
  }
  va_start(args, fmt);
  vsnprintf(message, sizeof(message), fmt, args);
  va_end(args);
  mem_report(ctx, 1, code, loc, label, note_loc, note, suggestion, message);
}

static void mem_error_late(MemCtx *ctx, const char *code, SourceLocation loc,
                           const char *suggestion, const char *fmt, ...) {
  char message[512];
  va_list args;
  if (ctx->mode != MEM_MODE_INTERPROC) {
    return;
  }
  va_start(args, fmt);
  vsnprintf(message, sizeof(message), fmt, args);
  va_end(args);
  error_reporter_add_error_with_suggestion(ctx->checker->error_reporter,
                                           ERROR_SEMANTIC, loc, message,
                                           suggestion);
  error_reporter_set_last_code(ctx->checker->error_reporter, code);
  ir_explain_memory_note(
      error_reporter_current_filename(ctx->checker->error_reporter), 1,
      loc.line, code, message, suggestion);
  ctx->checker->has_error = 1;
  ctx->had_error = 1;
}

static ASTNode *mem_unwrap_cast(ASTNode *node) {
  int guard = 0;
  while (node && node->type == AST_CAST_EXPRESSION && guard++ < 8) {
    CastExpression *cast = (CastExpression *)node->data;
    node = cast ? cast->operand : NULL;
  }
  return node;
}

static MemLocal *mem_addr_of_stack_at(MemCtx *ctx, ASTNode *expr,
                                      long long *offset_out) {
  if (offset_out) {
    *offset_out = -1;
  }
  expr = mem_unwrap_cast(expr);
  if (!expr || expr->type != AST_UNARY_EXPRESSION) {
    return NULL;
  }
  UnaryExpression *unary = (UnaryExpression *)expr->data;
  if (!unary || !unary->operator || strcmp(unary->operator, "&") != 0) {
    return NULL;
  }

  ASTNode *direct = mem_unwrap_cast(unary->operand);
  if (offset_out && direct && direct->type == AST_IDENTIFIER) {
    Identifier *id = (Identifier *)direct->data;
    MemLocal *local = id ? mem_find_local(ctx, id->name) : NULL;
    if (local && local->is_stack) {
      *offset_out = 0;
      return local;
    }
    return NULL;
  }
  if (offset_out && direct && direct->type == AST_INDEX_EXPRESSION) {
    ArrayIndexExpression *index = (ArrayIndexExpression *)direct->data;
    ASTNode *array = index ? mem_unwrap_cast(index->array) : NULL;
    if (array && array->type == AST_IDENTIFIER) {
      Identifier *id = (Identifier *)array->data;
      MemLocal *local = id ? mem_find_local(ctx, id->name) : NULL;
      long long constant = 0;
      if (local && local->is_stack) {
        if (mem_eval_constant(ctx, index->index, &constant) &&
            constant >= 0) {
          *offset_out = constant;
        }
        return local;
      }
      return NULL;
    }
  }

  ASTNode *node = unary->operand;
  int guard = 0;
  while (node && guard++ < 16) {
    node = mem_unwrap_cast(node);
    if (!node) {
      return NULL;
    }
    if (node->type == AST_IDENTIFIER) {
      Identifier *id = (Identifier *)node->data;
      MemLocal *local = id ? mem_find_local(ctx, id->name) : NULL;
      return (local && local->is_stack) ? local : NULL;
    }
    if (node->type == AST_INDEX_EXPRESSION) {
      ArrayIndexExpression *index = (ArrayIndexExpression *)node->data;
      node = index ? index->array : NULL;
      continue;
    }
    if (node->type == AST_MEMBER_ACCESS) {
      MemberAccess *member = (MemberAccess *)node->data;
      node = member ? member->object : NULL;
      continue;
    }
    return NULL;
  }
  return NULL;
}

static MemLocal *mem_addr_of_stack(MemCtx *ctx, ASTNode *expr) {
  return mem_addr_of_stack_at(ctx, expr, NULL);
}

static MemLocal *mem_addr_of_heap_at(MemCtx *ctx, ASTNode *expr,
                                     long long *offset_out) {
  if (offset_out) {
    *offset_out = -1;
  }
  expr = mem_unwrap_cast(expr);
  if (!expr || expr->type != AST_UNARY_EXPRESSION) {
    return NULL;
  }
  UnaryExpression *unary = (UnaryExpression *)expr->data;
  if (!unary || !unary->operator || strcmp(unary->operator, "&") != 0) {
    return NULL;
  }
  ASTNode *direct = mem_unwrap_cast(unary->operand);
  if (!direct || direct->type != AST_INDEX_EXPRESSION) {
    return NULL;
  }
  ArrayIndexExpression *index = (ArrayIndexExpression *)direct->data;
  ASTNode *array = index ? mem_unwrap_cast(index->array) : NULL;
  if (!array || array->type != AST_IDENTIFIER) {
    return NULL;
  }
  Identifier *id = (Identifier *)array->data;
  MemLocal *local = id ? mem_find_local(ctx, id->name) : NULL;
  if (!local || !local->is_pointer) {
    return NULL;
  }
  long long constant = 0;
  if (offset_out &&
      mem_eval_constant(ctx, index->index, &constant) &&
      constant >= 0) {
    *offset_out = constant;
  }
  return local;
}

static int mem_is_allocation(MemCtx *ctx, ASTNode *expr, const char **via_out) {
  *via_out = NULL;
  expr = mem_unwrap_cast(expr);
  if (!expr) {
    return 0;
  }
  if (expr->type == AST_NEW_EXPRESSION) {
    return 1;
  }
  if (expr->type != AST_FUNCTION_CALL) {
    return 0;
  }
  CallExpression *call = (CallExpression *)expr->data;
  if (!call || !call->function_name || call->object) {
    return 0;
  }
  if (strcmp(call->function_name, "malloc") == 0 ||
      strcmp(call->function_name, "calloc") == 0 ||
      strcmp(call->function_name, "realloc") == 0) {
    return 1;
  }
  if (ctx->summaries) {
    MemFnSummary *summary = mem_summary_find(ctx->summaries,
                                             call->function_name);
    if (summary && summary->returns_fresh) {
      *via_out = summary->name;
      return 1;
    }
  }
  return 0;
}

static MemLocal *mem_expr_as_local(MemCtx *ctx, ASTNode *expr) {
  expr = mem_unwrap_cast(expr);
  if (!expr || expr->type != AST_IDENTIFIER) {
    return NULL;
  }
  Identifier *id = (Identifier *)expr->data;
  return id ? mem_find_local(ctx, id->name) : NULL;
}

static MemLocal *mem_expr_view_source(MemCtx *ctx, ASTNode *expr) {
  ASTNode *node = mem_unwrap_cast(expr);
  if (node && node->type == AST_MEMBER_ACCESS) {
    MemberAccess *member = (MemberAccess *)node->data;
    if (member && member->member && strcmp(member->member, "chars") == 0) {
      MemLocal *base = mem_expr_as_local(ctx, member->object);
      if (base && base->type_name && strcmp(base->type_name, "string") == 0) {
        return base;
      }
    }
    return NULL;
  }
  return mem_expr_as_local(ctx, expr);
}

static MemLocal *mem_addr_root_local(MemCtx *ctx, ASTNode *expr) {
  ASTNode *node = expr;
  int guard = 0;
  while (node && guard++ < 16) {
    node = mem_unwrap_cast(node);
    if (!node) {
      return NULL;
    }
    if (node->type == AST_IDENTIFIER) {
      Identifier *id = (Identifier *)node->data;
      return id ? mem_find_local(ctx, id->name) : NULL;
    }
    if (node->type == AST_INDEX_EXPRESSION) {
      ArrayIndexExpression *index = (ArrayIndexExpression *)node->data;
      node = index ? index->array : NULL;
      continue;
    }
    if (node->type == AST_MEMBER_ACCESS) {
      MemberAccess *member = (MemberAccess *)node->data;
      node = member ? member->object : NULL;
      continue;
    }
    if (node->type == AST_UNARY_EXPRESSION) {
      UnaryExpression *unary = (UnaryExpression *)node->data;
      if (unary && unary->operator && strcmp(unary->operator, "*") == 0) {
        node = unary->operand;
        continue;
      }
      return NULL;
    }
    return NULL;
  }
  return NULL;
}

static void mem_walk_expr(MemCtx *ctx, ASTNode *expr);
static void mem_walk_statement(MemCtx *ctx, ASTNode *statement);
static long long mem_pointee_size(MemCtx *ctx, const char *pointer_type);

static void mem_check_null_deref(MemCtx *ctx, ASTNode *pointer_expr,
                                 SourceLocation loc) {
  if (ctx->mode != MEM_MODE_LOCAL || ctx->in_defer) {
    return;
  }
  MemLocal *local = mem_expr_as_local(ctx, pointer_expr);
  if (!local || !local->is_pointer) {
    return;
  }
  if (mtlc_target()->freestanding) {
    local->is_null = 0;
    local->is_wild = 0;
    return;
  }
  if (local->is_null) {
    char suggestion[160];
    snprintf(suggestion, sizeof(suggestion),
             "Assign a valid address first, or guard the access with "
             "`if (%s != 0)`",
             local->name);
    if (local->null_tested) {
      mem_fail(ctx, MEM_MODE_LOCAL, "M0113", loc, "null on this path",
               local->null_loc, "the test that makes it null here",
               suggestion,
               "`%s` is null here: this code runs only when the test at line "
               "%zu found it null, so this dereference will trap",
               local->name, local->null_loc.line);
    } else {
      mem_fail(ctx, MEM_MODE_LOCAL, "M0113", loc, "dereferences null",
               local->null_loc, "set to null here", suggestion,
               "`%s` is null here (assigned at line %zu and never "
               "reassigned); this dereference will trap at runtime",
               local->name, local->null_loc.line);
    }
    local->is_null = 0;
    return;
  }
  if (local->is_wild) {
    char message[320];
    snprintf(message, sizeof(message),
             "`%s` points at the constant address %lld (assigned at line "
             "%zu); the low 64K of the address space is never mapped, so "
             "this dereference will fault",
             local->name, local->wild_value, local->wild_loc.line);
    mem_report(ctx, 0, "M0114", loc, "unmapped address", local->wild_loc,
               "set to a constant address here",
               "point it at real storage: a variable's address, or memory "
               "from `malloc`",
               message);
    local->is_wild = 0;
  }
}

static void mem_check_borrow_use(MemCtx *ctx, MemLocal *local,
                                 SourceLocation loc) {
  if (!local || ctx->in_defer || ctx->mode != MEM_MODE_LOCAL ||
      local->borrow_dangling == BORROW_OK) {
    return;
  }
  BorrowKill why = local->borrow_dangling;
  const char *via = local->borrow_killed_via ? local->borrow_killed_via : "it";
  size_t at = local->borrow_killed_loc.line;
  local->borrow_dangling = BORROW_OK;
  if (why == BORROW_SCOPE) {
    char suggestion[200];
    snprintf(suggestion, sizeof(suggestion),
             "Copy the value out before the block ends, or widen `%s`'s scope "
             "so it outlives `%s`",
             via, local->name);
    mem_fail(ctx, MEM_MODE_LOCAL, "M0110", loc, "dangling pointer",
             local->borrow_killed_loc, "the storage it points into", suggestion,
             "Use of `%s` after the scope of `%s` ended; `%s` borrows "
             "into `%s`, declared at line %zu in a block that has exited, "
             "so this pointer is dangling",
             local->name, via, local->name, via, at);
  } else if (why == BORROW_REALLOC) {
    char suggestion[200];
    snprintf(suggestion, sizeof(suggestion),
             "Re-derive `%s` from `%s` after the `realloc`", local->name, via);
    mem_fail(ctx, MEM_MODE_LOCAL, "M0111", loc, "dangling pointer",
             local->borrow_killed_loc, "the block may move here", suggestion,
             "Use of `%s` after `%s` was reallocated at line %zu; "
             "`realloc` may move the block, so this pointer is "
             "dangling",
             local->name, via, at);
  } else {
    char suggestion[200];
    snprintf(suggestion, sizeof(suggestion),
             "Take the borrow after the last `free`, or copy the value out "
             "before freeing `%s`",
             via);
    mem_fail(ctx, MEM_MODE_LOCAL, "M0112", loc, "use after free",
             local->borrow_killed_loc, "the block is freed here", suggestion,
             "Use of `%s` after `%s` was freed at line %zu; `%s` "
             "borrows into `%s`'s block, so this is use-after-free "
             "through an interior pointer",
             local->name, via, at, local->name, via);
  }
}

static void mem_invalidate_heap_borrows(MemCtx *ctx, const char *buf_name,
                                        BorrowKill why, SourceLocation loc) {
  if (!buf_name || ctx->mode != MEM_MODE_LOCAL || ctx->depth != 0 ||
      ctx->in_defer) {
    return;
  }
  for (size_t i = 0; i < ctx->local_count; i++) {
    MemLocal *p = &ctx->locals[i];
    if (p->borrows_heap && strcmp(p->borrows_heap, buf_name) == 0) {
      p->borrow_dangling = why;
      p->borrow_killed_loc = loc;
      p->borrow_killed_via = buf_name;
    }
  }
}

static void mem_alias_join(MemCtx *ctx, MemLocal *a, MemLocal *b) {
  if (!a || !b || a == b || !a->is_pointer || !b->is_pointer) {
    return;
  }
  int group = b->alias_group;
  if (group == 0) {
    group = ctx->next_alias_group++;
    b->alias_group = group;
  }
  if (a->alias_group == group) {
    return;
  }
  if (a->alias_group == 0) {
    a->alias_group = group;
    return;
  }
  int old = a->alias_group;
  for (size_t i = 0; i < ctx->local_count; i++) {
    if (ctx->locals[i].alias_group == old) {
      ctx->locals[i].alias_group = group;
    }
  }
}

static void mem_alias_invalidate(MemCtx *ctx, MemLocal *victim, BorrowKill why,
                                 SourceLocation loc) {
  if (!victim || victim->alias_group == 0 || ctx->in_defer ||
      ctx->mode != MEM_MODE_LOCAL) {
    return;
  }
  for (size_t i = 0; i < ctx->local_count; i++) {
    MemLocal *m = &ctx->locals[i];
    if (m == victim || m->alias_group != victim->alias_group) {
      continue;
    }
    m->ever_freed = 1;
    if (why == BORROW_REALLOC) {
      if (m->borrow_dangling == BORROW_OK) {
        m->borrow_dangling = BORROW_REALLOC;
        m->borrow_killed_loc = loc;
        m->borrow_killed_via = victim->name;
      }
    } else if (m->freed != MEM_FREED_DEFINITE) {
      m->freed = ctx->depth == 0 ? MEM_FREED_DEFINITE : MEM_FREED_MAYBE;
      m->freed_loc = loc;
      m->freed_via = NULL;
      m->freed_alias = victim->name;
      m->freed_when = ctx->path;
    }
  }
}

static void mem_check_maybe_use(MemCtx *ctx, MemLocal *local,
                                SourceLocation loc) {
  if (ctx->mode != MEM_MODE_LOCAL || ctx->depth != 0 || ctx->in_condition ||
      local->freed_via || local->freed_realloc || local->maybe_reported ||
      !local->is_pointer || mem_paths_apart(ctx, local->freed_when, ctx->path)) {
    return;
  }
  char suggestion[240];
  snprintf(suggestion, sizeof(suggestion),
           "free `%s` after its last use on every path, or set it to 0 where "
           "it is freed and test it before this use",
           local->name);
  char message[320];
  snprintf(message, sizeof(message),
           "`%s` may already be freed here: a path to this line frees it at "
           "line %zu and nothing reassigns it after",
           local->name, local->freed_loc.line);
  error_reporter_add_warning_span_suggestion(
      ctx->checker->error_reporter, ERROR_SEMANTIC,
      source_span_from_location(loc, 1), message, suggestion);
  error_reporter_set_last_code(ctx->checker->error_reporter, "M0101");
  error_reporter_set_last_label(ctx->checker->error_reporter,
                                "possibly freed");
  error_reporter_add_note_of_span(ctx->checker->error_reporter,
                                  source_span_from_location(local->freed_loc, 1),
                                  "freed here on one path");
  local->maybe_reported = 1;
}

static void mem_check_use(MemCtx *ctx, MemLocal *local, SourceLocation loc) {
  mem_check_borrow_use(ctx, local, loc);
  if (!local || ctx->in_defer) {
    return;
  }
  if (local->freed == MEM_FREED_MAYBE) {
    mem_check_maybe_use(ctx, local, loc);
    return;
  }
  if (local->freed != MEM_FREED_DEFINITE) {
    return;
  }
  if (ctx->mode == MEM_MODE_LOCAL && local->freed_via == NULL) {
    if (local->freed_alias) {
      char suggestion[200];
      snprintf(suggestion, sizeof(suggestion),
               "`%s` and `%s` name the same block; free it once, after the "
               "last use of either",
               local->name, local->freed_alias);
      mem_fail(ctx, MEM_MODE_LOCAL, "M0101", loc, "use after free",
               local->freed_loc, "the shared block is freed here", suggestion,
               "Use of `%s` after the block it shares with `%s` was "
               "freed at line %zu; freeing one alias frees the block "
               "both names point to, so this is use-after-free",
               local->name, local->freed_alias, local->freed_loc.line);
    } else {
      char suggestion[200];
      snprintf(suggestion, sizeof(suggestion),
               "move the `free(%s)` below this line, or use `defer free(%s);` "
               "right after the allocation",
               local->name, local->name);
      mem_fail(ctx, MEM_MODE_LOCAL, "M0101", loc, "use after free",
               local->freed_loc, "freed here", suggestion,
               "Use of `%s` after it was freed (freed at line %zu); this is "
               "use-after-free",
               local->name, local->freed_loc.line);
    }
    local->freed = MEM_FREED_MAYBE;
    local->maybe_reported = 1;
  } else if (ctx->mode == MEM_MODE_INTERPROC && local->freed_via != NULL) {
    char suggestion[200];
    snprintf(suggestion, sizeof(suggestion),
             "`%s` frees its argument; read `%s` before the call, or stop "
             "freeing it inside `%s`",
             local->freed_via, local->name, local->freed_via);
    mem_fail(ctx, MEM_MODE_INTERPROC, "M0108", loc, "use after free",
             local->freed_loc, "this call frees it", suggestion,
             "Use of `%s` after the call to `%s` at line %zu freed it; this "
             "is use-after-free",
             local->name, local->freed_via, local->freed_loc.line);
    local->freed = MEM_FREED_MAYBE;
    local->maybe_reported = 1;
  }
}

static void mem_free_event(MemCtx *ctx, MemLocal *local, SourceLocation loc,
                           const char *via) {
  if (!local || !local->is_pointer) {
    return;
  }
  local->ever_freed = 1;
  if (ctx->mode == MEM_MODE_SUMMARY && local->param_index >= 0 &&
      local->param_index < MEM_MAX_PARAMS && !local->reassigned &&
      ctx->collect) {
    if (ctx->depth == 0 && ctx->guarded == 0) {
      ctx->collect->frees_definite |= 1u << local->param_index;
    } else {
      ctx->collect->frees_maybe |= 1u << local->param_index;
    }
  }
  if (ctx->in_defer) {
    return;
  }
  if (local->freed == MEM_FREED_DEFINITE) {
    int involves_call = local->freed_via != NULL || via != NULL;
    const char *once = "free each block exactly once, after its last use";
    if (ctx->mode == MEM_MODE_LOCAL && !involves_call) {
      if (local->freed_alias) {
        mem_fail(ctx, MEM_MODE_LOCAL, "M0102", loc, "second free",
                 local->freed_loc, "the shared block is first freed here",
                 once,
                 "Double free of `%s`: it aliases `%s`, already freed at line "
                 "%zu",
                 local->name, local->freed_alias, local->freed_loc.line);
      } else {
        mem_fail(ctx, MEM_MODE_LOCAL, "M0102", loc, "second free",
                 local->freed_loc, "first freed here", once,
                 "Double free of `%s` (already freed at line %zu)",
                 local->name, local->freed_loc.line);
      }
    } else if (ctx->mode == MEM_MODE_INTERPROC && involves_call) {
      if (via && local->freed_via) {
        mem_fail(ctx, MEM_MODE_INTERPROC, "M0109", loc, "second free",
                 local->freed_loc, "first freed by this call", once,
                 "Double free of `%s`: the call to `%s` frees it, but the "
                 "call to `%s` at line %zu already did",
                 local->name, via, local->freed_via, local->freed_loc.line);
      } else if (via) {
        mem_fail(ctx, MEM_MODE_INTERPROC, "M0109", loc, "second free",
                 local->freed_loc, "first freed here", once,
                 "Double free of `%s`: the call to `%s` frees it, but it was "
                 "already freed at line %zu",
                 local->name, via, local->freed_loc.line);
      } else {
        mem_fail(ctx, MEM_MODE_INTERPROC, "M0109", loc, "second free",
                 local->freed_loc, "this call already freed it", once,
                 "Double free of `%s`: already freed by the call to `%s` at "
                 "line %zu",
                 local->name, local->freed_via, local->freed_loc.line);
      }
    }
    return;
  }
  if (local->freed == MEM_FREED_MAYBE && ctx->mode == MEM_MODE_LOCAL &&
      ctx->depth == 0 && !via && !local->freed_via && !local->freed_realloc &&
      !local->maybe_reported &&
      !mem_paths_apart(ctx, local->freed_when, ctx->path)) {
    char message[320];
    snprintf(message, sizeof(message),
             "`%s` may already be freed here: a path to this line frees it at "
             "line %zu and nothing reassigns it after",
             local->name, local->freed_loc.line);
    error_reporter_add_warning_span_suggestion(
        ctx->checker->error_reporter, ERROR_SEMANTIC,
        source_span_from_location(loc, 1), message,
        "free it in one place that every path reaches, or set it to 0 where "
        "it is freed and test it here");
    error_reporter_set_last_code(ctx->checker->error_reporter, "M0102");
    error_reporter_set_last_label(ctx->checker->error_reporter,
                                  "possible second free");
    error_reporter_add_note_of_span(
        ctx->checker->error_reporter,
        source_span_from_location(local->freed_loc, 1),
        "freed here on one path");
  }
  local->freed = ctx->depth == 0 ? MEM_FREED_DEFINITE : MEM_FREED_MAYBE;
  local->freed_loc = loc;
  local->freed_via = via;
  local->freed_realloc = 0;
  local->maybe_reported = 0;
  local->freed_when = ctx->path;
}

static MemLocal *mem_pointer_offset_base(MemCtx *ctx, ASTNode *expr,
                                         long long *offset_out) {
  expr = mem_unwrap_cast(expr);
  *offset_out = 0;
  if (!expr) {
    return NULL;
  }
  if (expr->type == AST_IDENTIFIER) {
    MemLocal *local = mem_expr_as_local(ctx, expr);
    if (local && local->is_pointer && local->interior_of) {
      MemLocal *base = mem_find_local(ctx, local->interior_of);
      *offset_out = local->interior_offset;
      return base;
    }
    return local && local->is_pointer && local->holds_alloc ? local : NULL;
  }
  if (expr->type != AST_BINARY_EXPRESSION) {
    return NULL;
  }
  BinaryExpression *binary = (BinaryExpression *)expr->data;
  if (!binary || !binary->operator ||
      (strcmp(binary->operator, "+") != 0 &&
       strcmp(binary->operator, "-") != 0)) {
    return NULL;
  }
  long long step = 0;
  if (!mem_eval_constant(ctx, binary->right, &step)) {
    return NULL;
  }
  long long inner = 0;
  MemLocal *base = mem_pointer_offset_base(ctx, binary->left, &inner);
  if (!base) {
    return NULL;
  }
  *offset_out = strcmp(binary->operator, "+") == 0 ? inner + step : inner - step;
  return base;
}

static int mem_type_is_fixed_array(const char *type_name) {
  const char *bracket = type_name ? strchr(type_name, '[') : NULL;
  return bracket && bracket[1] >= '0' && bracket[1] <= '9';
}

static void mem_free_target_error(MemCtx *ctx, const char *callee,
                                  SourceLocation loc, const char *label,
                                  SourceLocation note_loc, const char *note,
                                  const char *suggestion, const char *what) {
  mem_fail(ctx, MEM_MODE_LOCAL, "M0126", loc, label, note_loc, note,
           suggestion,
           "`%s` releases only memory that `malloc`, `calloc` or `realloc` "
           "returned, and %s",
           callee, what);
}

static void mem_check_free_target(MemCtx *ctx, const char *callee,
                                  ASTNode *argument, SourceLocation loc) {
  if (ctx->mode != MEM_MODE_LOCAL) {
    return;
  }
  ASTNode *bare = mem_unwrap_cast(argument);
  char what[256];
  char help[256];
  if (!bare) {
    return;
  }
  if (bare->type == AST_STRING_LITERAL) {
    mem_free_target_error(
        ctx, callee, loc, "not from malloc", loc, NULL,
        "a string literal needs no freeing; free only what you allocated",
        "a string literal lives in the program image");
    return;
  }
  MemLocal *stack = mem_addr_of_stack(ctx, bare);
  if (stack) {
    snprintf(what, sizeof(what), "`%s` lives on the stack", stack->name);
    snprintf(help, sizeof(help),
             "remove the `%s`: `%s` is reclaimed when its block ends",
             callee, stack->name);
    mem_free_target_error(ctx, callee, loc, "stack memory", stack->decl_loc,
                          "declared here, on the stack", help, what);
    return;
  }
  MemLocal *local = mem_expr_as_local(ctx, bare);
  if (local && local->param_index < 0 && !local->is_pointer &&
      mem_type_is_fixed_array(local->type_name)) {
    snprintf(what, sizeof(what), "`%s` is an array on the stack", local->name);
    snprintf(help, sizeof(help),
             "remove the `%s`: `%s` is reclaimed when its block ends",
             callee, local->name);
    mem_free_target_error(ctx, callee, loc, "stack memory", local->decl_loc,
                          "declared here, on the stack", help, what);
    return;
  }
  if (local && local->points_to_stack) {
    MemLocal *target = mem_referent(ctx, local);
    snprintf(what, sizeof(what), "`%s` points at stack local `%s`",
             local->name, target ? target->name : local->points_to_stack);
    snprintf(help, sizeof(help),
             "remove the `%s`; a stack local is reclaimed when its block ends",
             callee);
    mem_free_target_error(ctx, callee, loc, "stack memory",
                          target ? target->decl_loc : local->decl_loc,
                          "declared here, on the stack", help, what);
    return;
  }
  if (local && local->is_literal_text) {
    snprintf(what, sizeof(what),
             "`%s` holds a string literal, which lives in the program image",
             local->name);
    mem_free_target_error(
        ctx, callee, loc, "not from malloc", local->decl_loc,
        "assigned a literal here",
        "a string literal needs no freeing; free only what you allocated",
        what);
    return;
  }
  if (local && local->interior_of && local->interior_offset != 0) {
    snprintf(what, sizeof(what),
             "`%s` points %lld element%s %s the start of the block `%s` "
             "holds",
             local->name,
             local->interior_offset < 0 ? -local->interior_offset
                                        : local->interior_offset,
             (local->interior_offset == 1 || local->interior_offset == -1)
                 ? ""
                 : "s",
             local->interior_offset > 0 ? "past" : "before",
             local->interior_of);
    snprintf(help, sizeof(help), "free the start of the block: `%s(%s)`",
             callee, local->interior_of);
    mem_free_target_error(ctx, callee, loc, "not the start of a block",
                          local->decl_loc, "derived here", help, what);
    return;
  }
  long long offset = 0;
  MemLocal *base = mem_pointer_offset_base(ctx, bare, &offset);
  if (base && offset != 0) {
    snprintf(what, sizeof(what),
             "this address is %lld element%s from the start of the block "
             "`%s` holds",
             offset < 0 ? -offset : offset,
             (offset == 1 || offset == -1) ? "" : "s", base->name);
    snprintf(help, sizeof(help), "free the start of the block: `%s(%s)`",
             callee, base->name);
    mem_free_target_error(ctx, callee, loc, "not the start of a block", loc,
                          NULL, help, what);
  }
}

static const struct {
  const char *name;
  int dest_index;
  int size_index;
} MEM_OPS[] = {
    {"memcpy", 0, 2},  {"memmove", 0, 2},  {"memset", 0, 2},
    {"mem_copy", 0, 2}, {"mem_move", 0, 2}, {"mem_zero", 0, 1},
    {"mem_fill", 0, 2},
};

static long long mem_dest_capacity(MemCtx *ctx, ASTNode *dest,
                                   const char **array_name_out) {
  dest = mem_unwrap_cast(dest);
  if (!dest) {
    return 0;
  }
  long long count = 0, elem_size = 0;
  if (dest->type == AST_UNARY_EXPRESSION) {
    UnaryExpression *unary = (UnaryExpression *)dest->data;
    if (!unary || !unary->operator || strcmp(unary->operator, "&") != 0) {
      return 0;
    }
    ASTNode *target = mem_unwrap_cast(unary->operand);
    if (target && target->type == AST_IDENTIFIER) {
      Identifier *id = (Identifier *)target->data;
      MemLocal *local = id ? mem_find_local(ctx, id->name) : NULL;
      if (local && local->is_stack &&
          mem_array_extent(ctx, local->type_name, &count, &elem_size)) {
        *array_name_out = local->name;
        return count * elem_size;
      }
      return 0;
    }
    if (target && target->type == AST_INDEX_EXPRESSION) {
      ArrayIndexExpression *index = (ArrayIndexExpression *)target->data;
      ASTNode *array = index ? mem_unwrap_cast(index->array) : NULL;
      if (!array || array->type != AST_IDENTIFIER) {
        return 0;
      }
      Identifier *id = (Identifier *)array->data;
      MemLocal *local = id ? mem_find_local(ctx, id->name) : NULL;
      long long offset = 0;
      if (local && local->is_stack &&
          mem_array_extent(ctx, local->type_name, &count, &elem_size) &&
          mem_eval_constant(ctx, index->index, &offset) &&
          offset >= 0 && offset <= count) {
        *array_name_out = local->name;
        return (count - offset) * elem_size;
      }
      return 0;
    }
    return 0;
  }
  if (dest->type == AST_IDENTIFIER) {
    MemLocal *local = mem_expr_as_local(ctx, dest);
    if (local && local->points_to_stack) {
      MemLocal *target = mem_referent(ctx, local);
      if (target &&
          mem_array_extent(ctx, target->type_name, &count, &elem_size)) {
        *array_name_out = target->name;
        return count * elem_size;
      }
    }
  }
  return 0;
}

static void mem_check_mem_op(MemCtx *ctx, CallExpression *call,
                             SourceLocation loc) {
  if (ctx->mode != MEM_MODE_LOCAL) {
    return;
  }
  for (size_t i = 0; i < sizeof(MEM_OPS) / sizeof(MEM_OPS[0]); i++) {
    if (strcmp(call->function_name, MEM_OPS[i].name) != 0) {
      continue;
    }
    if ((size_t)MEM_OPS[i].dest_index >= call->argument_count ||
        (size_t)MEM_OPS[i].size_index >= call->argument_count) {
      return;
    }
    long long size = 0;
    if (!mem_eval_constant(ctx, call->arguments[MEM_OPS[i].size_index], &size) ||
        size <= 0) {
      return;
    }
    const char *array_name = NULL;
    long long capacity = mem_dest_capacity(
        ctx, call->arguments[MEM_OPS[i].dest_index], &array_name);
    if (capacity > 0 && size > capacity) {
      mem_error(ctx, "M0106", loc,
                "Shrink the copy, or grow the destination array",
                "`%s` writes %lld bytes into `%s`, which only has %lld bytes "
                "left at this offset; this corrupts the stack frame",
                call->function_name, size, array_name, capacity);
    }
    return;
  }
}

static int mem_check_sized_index(MemCtx *ctx, MemLocal *local,
                                 long long value, SourceLocation loc) {
  if (local->is_pointer && local->heap_bytes > 0 && !local->interior_of) {
    long long element = mem_pointee_size(ctx, local->type_name);
    if (element <= 0) {
      return 0;
    }
    long long fits = local->heap_bytes / element;
    if (value >= 0 && (value + 1) * element <= local->heap_bytes) {
      return 1;
    }
    char suggestion[256];
    char what[96];
    snprintf(what, sizeof(what), "%lld", fits);
    snprintf(suggestion, sizeof(suggestion),
             "`malloc` counts bytes: `malloc(%lld * %lld)` holds %lld "
             "elements of this type",
             value + 1, element, value + 1);
    mem_fail(ctx, MEM_MODE_LOCAL, "M0105", loc, "past the end of the block",
             local->alloc_loc, "allocated here", suggestion,
             "Index %lld is past the end of the block `%s` points to: %lld "
             "bytes hold %s element%s of %lld bytes",
             value, local->name, local->heap_bytes, what,
             fits == 1 ? "" : "s", element);
    return 1;
  }
  if (!local->is_pointer && local->slice_length > 0) {
    if (value >= 0 && value < local->slice_length) {
      return 1;
    }
    char suggestion[160];
    snprintf(suggestion, sizeof(suggestion),
             "Valid indexes for `%s` are 0..%lld", local->name,
             local->slice_length - 1);
    mem_fail(ctx, MEM_MODE_LOCAL, "M0105", loc, "out of bounds",
             local->decl_loc, "the slice takes its length here", suggestion,
             "Index %lld is out of bounds for `%s`, which holds %lld "
             "element%s",
             value, local->name, local->slice_length,
             local->slice_length == 1 ? "" : "s");
    return 1;
  }
  return 0;
}

static void mem_check_const_index(MemCtx *ctx, ASTNode *expr) {
  if (ctx->mode != MEM_MODE_LOCAL) {
    return;
  }
  ArrayIndexExpression *index = (ArrayIndexExpression *)expr->data;
  ASTNode *array = index ? mem_unwrap_cast(index->array) : NULL;
  if (!array || array->type != AST_IDENTIFIER) {
    return;
  }
  Identifier *id = (Identifier *)array->data;
  MemLocal *local = id ? mem_find_local(ctx, id->name) : NULL;
  long long count = 0, elem_size = 0, value = 0;
  MemLocal *index_local = mem_expr_as_local(ctx, index->index);
  int index_known = mem_eval_constant(ctx, index->index, &value);
  if (!index_known && index_local && !index_local->is_pointer &&
      !index_local->escaped && index_local->has_const_value &&
      ctx->guarded == 0) {
    value = index_local->const_value;
    index_known = 1;
  }
  if (!local || !index_known) {
    return;
  }
  if (mem_check_sized_index(ctx, local, value, expr->location)) {
    return;
  }
  if (local->is_stack &&
      mem_array_extent(ctx, local->type_name, &count, &elem_size)) {
    if (value < 0 || value >= count) {
      char suggestion[128];
      snprintf(suggestion, sizeof(suggestion),
               "Valid indexes for `%s` are 0..%lld", local->name, count - 1);
      mem_error(ctx, "M0105", expr->location, suggestion,
                "Index %lld is out of bounds for `%s` (%s)", value,
                local->name, local->type_name);
    }
    return;
  }

  if (local->is_pointer && local->points_to_stack &&
      local->points_to_offset >= 0) {
    MemLocal *target = mem_referent(ctx, local);
    if (!target ||
        !mem_array_extent(ctx, target->type_name, &count, &elem_size)) {
      return;
    }
    const char *bracket = strchr(target->type_name, '[');
    size_t elem_len = bracket ? (size_t)(bracket - target->type_name) : 0;
    size_t ptr_len = strlen(local->type_name);
    if (elem_len == 0 || ptr_len == 0 ||
        local->type_name[ptr_len - 1] != '*' || ptr_len - 1 != elem_len ||
        strncmp(local->type_name, target->type_name, elem_len) != 0) {
      return;
    }
    long long effective = local->points_to_offset + value;
    if (effective < 0 || effective >= count) {
      char suggestion[160];
      snprintf(suggestion, sizeof(suggestion),
               "`%s` starts at `%s[%lld]`, so valid indexes through it are "
               "0..%lld",
               local->name, target->name, local->points_to_offset,
               count - 1 - local->points_to_offset);
      mem_error(ctx, "M0105", expr->location, suggestion,
                "Index %lld through `%s` lands at `%s[%lld]`, out of bounds "
                "for %s",
                value, local->name, target->name, effective,
                target->type_name);
    }
  }
}

static void mem_collect_param_store(MemCtx *ctx, MemLocal *local) {
  if (ctx->mode != MEM_MODE_SUMMARY || !local || !ctx->collect) {
    return;
  }
  unsigned mask = local->param_alias_mask;
  if (local->param_index >= 0 && local->param_index < MEM_MAX_PARAMS &&
      !local->reassigned) {
    mask |= 1u << local->param_index;
  }
  ctx->collect->stores |= mask;
  ctx->collect->stores_elsewhere |= mask;
}

static void mem_collect_param_maybe_free(MemCtx *ctx, MemLocal *local) {
  if (ctx->mode == MEM_MODE_SUMMARY && local && local->param_index >= 0 &&
      local->param_index < MEM_MAX_PARAMS && !local->reassigned &&
      ctx->collect) {
    ctx->collect->frees_maybe |= 1u << local->param_index;
  }
}

static int mem_extern_lends(MemCtx *ctx, const char *callee) {
  static const char *const lends[] = {
      "fwrite",   "fread",    "fputs",     "puts",          "printf",
      "fprintf",  "sprintf",  "snprintf",  "vsnprintf",     "write",
      "read",     "open",     "fopen",     "remove",        "unlink",
      "rename",   "getenv",   "system",    "memcpy",        "memmove",
      "memset",   "memcmp",   "strlen",    "strnlen",       "strcmp",
      "strncmp",  "strtol",   "strtoll",   "strtoul",       "strtoull",
      "strtod",   "atoi",     "atol",      "atof",          "WriteFile",
      "ReadFile", "CreateFileA", "CreateFileW", "WriteConsoleA",
      "WriteConsoleW", "OutputDebugStringA", "mettle_metal_rt_note", NULL,
  };
  Symbol *symbol = callee ? symbol_table_lookup(ctx->checker->symbol_table,
                                                callee)
                          : NULL;
  const char *link = symbol && symbol->is_extern
                         ? (symbol->link_name ? symbol->link_name : callee)
                         : NULL;
  for (size_t i = 0; link && lends[i]; i++) {
    if (strcmp(link, lends[i]) == 0) {
      char what[192];
      snprintf(what, sizeof(what), "extern `%s` keeps no pointer", callee);
      ir_explain_belief(what,
                        "it is on the compiler's list of C and system "
                        "functions that read or write through a pointer only "
                        "during the call, so a string or block handed to it "
                        "is still freed by its owner afterwards");
      return 1;
    }
  }
  return 0;
}

static void mem_apply_call_arg(MemCtx *ctx, MemLocal *local,
                               const char *callee, size_t arg_index,
                               SourceLocation loc) {
  if (!local || !local->is_pointer) {
    return;
  }
  MemFnSummary *summary =
      ctx->summaries && callee ? mem_summary_find(ctx->summaries, callee)
                               : NULL;
  if (!summary && mem_extern_lends(ctx, callee)) {
    return;
  }
  if (!summary || arg_index >= MEM_MAX_PARAMS) {
    local->escaped = 1;
    mem_collect_param_store(ctx, local);
    return;
  }
  unsigned bit = 1u << arg_index;
  if (summary->frees_definite & bit) {
    mem_free_event(ctx, local, loc, summary->name);
    return;
  }
  if (summary->frees_maybe & bit) {
    local->ever_freed = 1;
    local->escaped = 1;
    mem_collect_param_maybe_free(ctx, local);
    return;
  }
  if (summary->stores & bit) {
    local->escaped = 1;
    mem_collect_param_store(ctx, local);
    return;
  }
}

static MemLocal *mem_freed_arg_to_body(MemCtx *ctx, CallExpression *call,
                                       size_t index) {
  if (call->object || call->is_indirect_call || !call->function_name ||
      index >= MEM_MAX_PARAMS || ctx->in_defer) {
    return NULL;
  }
  Symbol *symbol =
      symbol_table_lookup(ctx->checker->symbol_table, call->function_name);
  if (!symbol || symbol->kind != SYMBOL_FUNCTION || symbol->is_extern) {
    return NULL;
  }
  ASTNode *arg = mem_unwrap_cast(call->arguments[index]);
  if (!arg || arg->type != AST_IDENTIFIER) {
    return NULL;
  }
  Identifier *id = (Identifier *)arg->data;
  MemLocal *local = id && id->name ? mem_find_local(ctx, id->name) : NULL;
  if (!local || !local->is_pointer || local->freed != MEM_FREED_DEFINITE) {
    return NULL;
  }
  return local;
}

static int mem_callee_frees_arg(MemCtx *ctx, const char *callee,
                                size_t index) {
  MemFnSummary *summary =
      ctx->summaries ? mem_summary_find(ctx->summaries, callee) : NULL;
  return summary && (summary->frees_definite & (1u << index));
}

static void mem_report_freed_arg(MemCtx *ctx, MemLocal *local,
                                 SourceLocation loc) {
  char suggestion[200];
  snprintf(suggestion, sizeof(suggestion),
           "move the `free(%s)` below this call, or use `defer free(%s);` "
           "right after the allocation",
           local->name, local->name);
  mem_fail(ctx, MEM_MODE_INTERPROC, "M0101", loc, "use after free",
           local->freed_loc, "freed here", suggestion,
           "Use of `%s` after it was freed (freed at line %zu); this is "
           "use-after-free",
           local->name, local->freed_loc.line);
  local->freed = MEM_FREED_MAYBE;
  local->maybe_reported = 1;
}

static MemLocal *mem_address_operand(MemCtx *ctx, ASTNode *expr) {
  ASTNode *arg = mem_unwrap_cast(expr);
  if (!arg || arg->type != AST_UNARY_EXPRESSION || !arg->data) {
    return NULL;
  }
  UnaryExpression *unary = (UnaryExpression *)arg->data;
  if (!unary->operator || strcmp(unary->operator, "&") != 0) {
    return NULL;
  }
  ASTNode *operand = mem_unwrap_cast(unary->operand);
  if (!operand || operand->type != AST_IDENTIFIER || !operand->data) {
    return NULL;
  }
  Identifier *id = (Identifier *)operand->data;
  return id->name ? mem_find_local(ctx, id->name) : NULL;
}

static const char *mem_named_function(MemCtx *ctx, ASTNode *expr) {
  ASTNode *arg = mem_unwrap_cast(expr);
  UnaryExpression *unary = NULL;
  ASTNode *operand = NULL;
  Identifier *id = NULL;
  MemFnSummary *body = NULL;
  if (!arg || arg->type != AST_UNARY_EXPRESSION) {
    return NULL;
  }
  unary = (UnaryExpression *)arg->data;
  if (!unary || !unary->operator || strcmp(unary->operator, "&") != 0) {
    return NULL;
  }
  operand = mem_unwrap_cast(unary->operand);
  if (!operand || operand->type != AST_IDENTIFIER) {
    return NULL;
  }
  id = (Identifier *)operand->data;
  if (!id || !id->name || mem_find_local(ctx, id->name)) {
    return NULL;
  }
  body = mem_summary_find(ctx->summaries, id->name);
  return body && body->fn ? id->name : NULL;
}

static const char *mem_carried_function(ASTNode *expr) {
  ASTNode *node = mem_unwrap_cast(expr);
  ASTNode *root = node;
  int guard = 0;
  if (!node || !node->resolved_type ||
      node->resolved_type->kind != TYPE_FUNCTION_POINTER) {
    return NULL;
  }
  while (root && guard++ < 16) {
    root = mem_unwrap_cast(root);
    if (!root) {
      return NULL;
    }
    if (root->type == AST_IDENTIFIER) {
      Identifier *id = (Identifier *)root->data;
      if (!id || !id->name) {
        return NULL;
      }
      return id->name;
    }
    if (root->type == AST_MEMBER_ACCESS) {
      MemberAccess *member = (MemberAccess *)root->data;
      root = member ? member->object : NULL;
      continue;
    }
    if (root->type == AST_INDEX_EXPRESSION) {
      ArrayIndexExpression *index = (ArrayIndexExpression *)root->data;
      root = index ? index->array : NULL;
      continue;
    }
    return NULL;
  }
  return NULL;
}

static const char *mem_task_entry(MemCtx *ctx, CallExpression *call,
                                  size_t *arg_out) {
  size_t i;
  MemFnSummary *callee = NULL;
  if (!ctx->summaries || !call || call->object || call->is_indirect_call ||
      !call->function_name) {
    return NULL;
  }
  callee = mem_summary_find(ctx->summaries, call->function_name);
  if (callee && callee->fn) {
    return NULL;
  }
  for (i = 0; i + 1 < call->argument_count; i++) {
    const char *named = mem_named_function(ctx, call->arguments[i]);
    const char *carried = NULL;
    if (named) {
      *arg_out = i + 1;
      return named;
    }
    carried = mem_carried_function(call->arguments[i]);
    if (carried) {
      *arg_out = i + 1;
      return carried;
    }
  }
  return NULL;
}

static void mem_check_task_capture(MemCtx *ctx, CallExpression *call,
                                   SourceLocation loc) {
  size_t at = 0;
  const char *entry = mem_task_entry(ctx, call, &at);
  ASTNode *arg = NULL;
  MemLocal *frame = NULL;
  MemLocal *held = NULL;
  if (!entry || at >= call->argument_count) {
    return;
  }
  arg = call->arguments[at];
  call->task_capture_argument = at;
  call->task_entry_name = entry;
  frame = mem_addr_of_stack(ctx, arg);
  held = mem_expr_as_local(ctx, arg);
  if (!frame && held && held->points_to_stack) {
    frame = held;
  }
  if (frame) {
    mem_error_late(
        ctx, "M0121", loc,
        "put what the task reads where it outlives the task: a global, an "
        "allocation the task or a later join owns, or a value passed by copy",
        "'%s' is handed to the task '%s', and it points into the frame of "
        "'%s', which the task can still be reading after that frame returns",
        frame->name, entry,
        ctx->fn && ctx->fn->name ? ctx->fn->name : "this function");
  }
  if (held && held->is_pointer) {
    MemFnSummary *entry_summary =
        ctx->summaries ? mem_summary_find(ctx->summaries, entry) : NULL;
    held->handed_over = 1;
    held->handover_loc = loc;
    held->handover_via = entry;
    held->handover_fn = entry_summary ? entry_summary->fn : NULL;
  }
}

#define MEM_SCAN_MAX_FUNCTIONS 16

static int mem_function_mentions_member(const MemCtx *ctx, ASTNode *node,
                                        const char *member,
                                        const FunctionDeclaration **seen,
                                        size_t *seen_count, int depth) {
  if (!node || depth > 200) {
    return 0;
  }
  if (node->type == AST_MEMBER_ACCESS && node->data) {
    const MemberAccess *access = (const MemberAccess *)node->data;
    if (access->member && strcmp(access->member, member) == 0) {
      return 1;
    }
  }
  if (node->type == AST_FUNCTION_CALL && node->data) {
    const CallExpression *call = (const CallExpression *)node->data;
    MemFnSummary *callee =
        call->function_name && ctx->summaries
            ? mem_summary_find(ctx->summaries, call->function_name)
            : NULL;
    if (callee && callee->fn && callee->fn->body) {
      int known = 0;
      for (size_t i = 0; i < *seen_count; i++) {
        if (seen[i] == callee->fn) {
          known = 1;
        }
      }
      if (!known && *seen_count < MEM_SCAN_MAX_FUNCTIONS) {
        seen[(*seen_count)++] = callee->fn;
        if (mem_function_mentions_member(ctx, callee->fn->body, member, seen,
                                         seen_count, depth + 1)) {
          return 1;
        }
      }
    }
  }
  for (size_t i = 0; i < node->child_count; i++) {
    if (mem_function_mentions_member(ctx, node->children[i], member, seen,
                                     seen_count, depth + 1)) {
      return 1;
    }
  }
  return 0;
}

static int mem_task_never_names_field(const MemCtx *ctx, const MemLocal *root,
                                      ASTNode *target) {
  const FunctionDeclaration *seen[MEM_SCAN_MAX_FUNCTIONS];
  size_t seen_count = 0;
  ASTNode *access = mem_unwrap_cast(target);
  if (!root->handover_fn || !root->handover_fn->body || !access ||
      access->type != AST_MEMBER_ACCESS || !access->data) {
    return 0;
  }
  const MemberAccess *member = (const MemberAccess *)access->data;
  ASTNode *object = mem_unwrap_cast(member->object);
  if (object && object->type == AST_UNARY_EXPRESSION && object->data) {
    const UnaryExpression *deref = (const UnaryExpression *)object->data;
    if (deref->operator && strcmp(deref->operator, "*") == 0) {
      object = deref->operand;
    }
  }
  if (!member->member || !object ||
      mem_expr_as_local((MemCtx *)ctx, object) != root) {
    return 0;
  }
  seen[seen_count++] = root->handover_fn;
  return !mem_function_mentions_member(ctx, root->handover_fn->body,
                                       member->member, seen, &seen_count, 0);
}

static void mem_check_handover_write(MemCtx *ctx, ASTNode *target,
                                     SourceLocation loc) {
  MemLocal *root = mem_addr_root_local(ctx, target);
  if (!root || !root->handed_over) {
    return;
  }
  if (mem_task_never_names_field(ctx, root, target)) {
    return;
  }
  mem_error_late(ctx, "M0122", loc,
                 "write it before the task starts, or hand the task its own "
                 "copy and keep this one",
                 "'%s' was handed to the task '%s' on line %d, and this "
                 "writes through it afterwards",
                 root->name, root->handover_via ? root->handover_via : "?",
                 (int)root->handover_loc.line);
  root->handed_over = 0;
}

static int mem_type_is_unsigned_integer(const Type *type) {
  return type && (type->kind == TYPE_UINT8 || type->kind == TYPE_UINT16 ||
                  type->kind == TYPE_UINT32 || type->kind == TYPE_UINT64);
}

static int mem_signed_bits(const Type *type) {
  switch (type ? type->kind : TYPE_VOID) {
  case TYPE_INT8: return 8;
  case TYPE_INT16: return 16;
  case TYPE_INT32: return 32;
  case TYPE_INT64: return 64;
  default: return 0;
  }
}

static void mem_check_const_wrap(MemCtx *ctx, BinaryExpression *binary,
                                 Type *result_type, SourceLocation loc) {
  long long left = 0;
  long long value = 0;
  long long product = 0;
  Type *operand_type =
      result_type ? result_type
                  : (binary->left ? binary->left->resolved_type : NULL);
  if (mem_type_is_unsigned_integer(binary->left ? binary->left->resolved_type
                                                : NULL) ||
      mem_type_is_unsigned_integer(binary->right ? binary->right->resolved_type
                                                 : NULL)) {
    return;
  }
  int bits = mem_signed_bits(operand_type);
  if (!bits || !mem_eval_constant(ctx, binary->left, &left) ||
      !mem_eval_constant(ctx, binary->right, &value)) {
    return;
  }
  int wide = binary->operator[0] == '+'
                 ? __builtin_add_overflow(left, value, &product)
                 : binary->operator[0] == '-'
                       ? __builtin_sub_overflow(left, value, &product)
                       : __builtin_mul_overflow(left, value, &product);
  if (!wide && bits < 64) {
    long long limit = 1LL << (bits - 1);
    wide = product < -limit || product >= limit;
  }
  if (wide && bits == 64) {
    mem_warn(ctx, "M0124", loc,
             "The constant `%lld %s %lld` does not fit `%s` and wraps; no "
             "wider integer exists, so write it in `uint64` if the wrap is "
             "intended",
             left, binary->operator, value, operand_type->name);
  } else if (wide) {
    mem_warn(ctx, "M0124", loc,
             "The constant `%lld %s %lld` does not fit `%s` and wraps; write "
             "one operand with a cast to a wider type, for example "
             "`(int64)%lld`",
             left, binary->operator, value, operand_type->name, left);
  }
}

static void mem_check_const_arithmetic(MemCtx *ctx, BinaryExpression *binary,
                                       Type *result_type, SourceLocation loc) {
  if (ctx->mode != MEM_MODE_LOCAL || !binary->operator) {
    return;
  }
  long long value = 0;
  if (strcmp(binary->operator, "+") == 0 || strcmp(binary->operator, "-") == 0 ||
      strcmp(binary->operator, "*") == 0) {
    mem_check_const_wrap(ctx, binary, result_type, loc);
    return;
  }
  if (strcmp(binary->operator, "/") == 0 || strcmp(binary->operator, "%") == 0) {
    if (mem_eval_constant(ctx, binary->right, &value) &&
        value == 0) {
      mem_error(ctx, "M0116", loc, "Fix the constant, or guard the divisor",
                "%s by a constant zero; this traps the moment it executes",
                strcmp(binary->operator, "/") == 0 ? "Division" : "Modulo");
    }
    return;
  }
  if (strcmp(binary->operator, "<<") == 0 ||
      strcmp(binary->operator, ">>") == 0) {
    if (!mem_eval_constant(ctx, binary->right, &value)) {
      return;
    }
    Type *left_type = binary->left ? binary->left->resolved_type : NULL;
    if (!left_type || left_type->size == 0 || left_type->size > 8) {
      return;
    }
    switch (left_type->kind) {
    case TYPE_INT8: case TYPE_UINT8: case TYPE_INT16: case TYPE_UINT16:
    case TYPE_INT32: case TYPE_UINT32: case TYPE_INT64: case TYPE_UINT64:
      break;
    default:
      return;
    }
    long long width = (long long)left_type->size * 8;
    if (value < 0 || value >= width) {
      mem_warn(ctx, "M0115", loc,
               "Shift by %lld on a %lld-bit value (`%s`); the hardware masks "
               "the shift count, so this does not produce the zero the code "
               "reads as",
               value, width, left_type->name ? left_type->name : "?");
    }
  }
}

static int mem_child_is_field(const ASTNode *node, const ASTNode *child) {
  switch (node->type) {
  case AST_IF_STATEMENT: {
    const IfStatement *s = (const IfStatement *)node->data;
    if (!s) {
      return 0;
    }
    if (child == s->condition || child == s->then_branch ||
        child == s->else_branch) {
      return 1;
    }
    for (size_t i = 0; i < s->else_if_count; i++) {
      if (child == s->else_ifs[i].condition || child == s->else_ifs[i].body) {
        return 1;
      }
    }
    return 0;
  }
  case AST_WHILE_STATEMENT: {
    const WhileStatement *s = (const WhileStatement *)node->data;
    return s && (child == s->condition || child == s->body);
  }
  case AST_FOR_STATEMENT: {
    const ForStatement *s = (const ForStatement *)node->data;
    return s && (child == s->initializer || child == s->condition ||
                 child == s->increment || child == s->body);
  }
  case AST_ASSIGNMENT: {
    const Assignment *s = (const Assignment *)node->data;
    return s && (child == s->target || child == s->value);
  }
  case AST_RETURN_STATEMENT: {
    const ReturnStatement *s = (const ReturnStatement *)node->data;
    return s && child == s->value;
  }
  case AST_INDEX_EXPRESSION: {
    const ArrayIndexExpression *s = (const ArrayIndexExpression *)node->data;
    return s && (child == s->array || child == s->index);
  }
  case AST_BINARY_EXPRESSION: {
    const BinaryExpression *s = (const BinaryExpression *)node->data;
    return s && (child == s->left || child == s->right);
  }
  case AST_UNARY_EXPRESSION: {
    const UnaryExpression *s = (const UnaryExpression *)node->data;
    return s && child == s->operand;
  }
  case AST_CAST_EXPRESSION: {
    const CastExpression *s = (const CastExpression *)node->data;
    return s && child == s->operand;
  }
  case AST_FUNCTION_CALL: {
    const CallExpression *s = (const CallExpression *)node->data;
    for (size_t i = 0; s && i < s->argument_count; i++) {
      if (child == s->arguments[i]) {
        return 1;
      }
    }
    return 0;
  }
  default:
    return 0;
  }
}

static int mem_ast_contains_exit(ASTNode *node) {
  if (!node) {
    return 0;
  }
  if (node->type == AST_BREAK_STATEMENT ||
      node->type == AST_CONTINUE_STATEMENT ||
      node->type == AST_RETURN_STATEMENT ||
      node->type == AST_YIELD_STATEMENT) {
    return 1;
  }
  switch (node->type) {
  case AST_IF_STATEMENT: {
    IfStatement *if_stmt = (IfStatement *)node->data;
    if (if_stmt) {
      if (mem_ast_contains_exit(if_stmt->then_branch) ||
          mem_ast_contains_exit(if_stmt->else_branch)) {
        return 1;
      }
      for (size_t i = 0; i < if_stmt->else_if_count; i++) {
        if (mem_ast_contains_exit(if_stmt->else_ifs[i].body)) {
          return 1;
        }
      }
    }
    break;
  }
  case AST_WHILE_STATEMENT: {
    WhileStatement *w = (WhileStatement *)node->data;
    if (w && mem_ast_contains_exit(w->body)) {
      return 1;
    }
    break;
  }
  case AST_FOR_STATEMENT: {
    ForStatement *f = (ForStatement *)node->data;
    if (f && mem_ast_contains_exit(f->body)) {
      return 1;
    }
    break;
  }
  case AST_SWITCH_STATEMENT:
  case AST_MATCH_STATEMENT:
  case AST_DEFER_STATEMENT:
  case AST_ERRDEFER_STATEMENT:
    return 1;
  default:
    break;
  }
  for (size_t i = 0; i < node->child_count; i++) {
    if (!mem_child_is_field(node, node->children[i]) &&
        mem_ast_contains_exit(node->children[i])) {
      return 1;
    }
  }
  return 0;
}

static int mem_expr_is_increment_of(ASTNode *expr, const char *iv) {
  expr = mem_unwrap_cast(expr);
  if (!expr || expr->type != AST_BINARY_EXPRESSION) {
    return 0;
  }
  BinaryExpression *binary = (BinaryExpression *)expr->data;
  if (!binary || !binary->operator || strcmp(binary->operator, "+") != 0) {
    return 0;
  }
  ASTNode *left = mem_unwrap_cast(binary->left);
  ASTNode *right = mem_unwrap_cast(binary->right);
  ASTNode *ident = NULL, *literal = NULL;
  if (left && left->type == AST_IDENTIFIER) {
    ident = left;
    literal = right;
  } else if (right && right->type == AST_IDENTIFIER) {
    ident = right;
    literal = left;
  }
  if (!ident || !literal || literal->type != AST_NUMBER_LITERAL) {
    return 0;
  }
  Identifier *id = (Identifier *)ident->data;
  NumberLiteral *num = (NumberLiteral *)literal->data;
  return id && num && !num->is_float && num->int_value == 1 &&
         strcmp(id->name, iv) == 0;
}

static void mem_count_iv_writes(ASTNode *node, const char *iv, int *count,
                                int *clean_increment) {
  if (!node) {
    return;
  }
  if (node->type == AST_ASSIGNMENT) {
    Assignment *assign = (Assignment *)node->data;
    if (assign && !assign->target && assign->variable_name &&
        strcmp(assign->variable_name, iv) == 0) {
      (*count)++;
      if (!mem_expr_is_increment_of(assign->value, iv)) {
        *clean_increment = 0;
      }
    }
  } else if (node->type == AST_VAR_DECLARATION) {
    VarDeclaration *decl = (VarDeclaration *)node->data;
    if (decl && decl->name && strcmp(decl->name, iv) == 0) {
      *clean_increment = 0;
    }
  } else if (node->type == AST_IF_STATEMENT) {
    IfStatement *if_stmt = (IfStatement *)node->data;
    if (if_stmt) {
      mem_count_iv_writes(if_stmt->then_branch, iv, count, clean_increment);
      mem_count_iv_writes(if_stmt->else_branch, iv, count, clean_increment);
      for (size_t i = 0; i < if_stmt->else_if_count; i++) {
        mem_count_iv_writes(if_stmt->else_ifs[i].body, iv, count,
                            clean_increment);
      }
    }
  } else if (node->type == AST_WHILE_STATEMENT) {
    WhileStatement *w = (WhileStatement *)node->data;
    if (w) {
      mem_count_iv_writes(w->body, iv, count, clean_increment);
    }
  } else if (node->type == AST_FOR_STATEMENT) {
    ForStatement *f = (ForStatement *)node->data;
    if (f) {
      mem_count_iv_writes(f->initializer, iv, count, clean_increment);
      mem_count_iv_writes(f->body, iv, count, clean_increment);
      mem_count_iv_writes(f->increment, iv, count, clean_increment);
    }
  }
  for (size_t i = 0; i < node->child_count; i++) {
    if (mem_child_is_field(node, node->children[i])) {
      continue;
    }
    mem_count_iv_writes(node->children[i], iv, count, clean_increment);
  }
}

static void mem_find_oob_iv_indexes(MemCtx *ctx, ASTNode *node, const char *iv,
                                    long long max_iv, int *reported) {
  if (!node || *reported) {
    return;
  }
  if (node->type == AST_INDEX_EXPRESSION) {
    ArrayIndexExpression *index = (ArrayIndexExpression *)node->data;
    ASTNode *array = index ? mem_unwrap_cast(index->array) : NULL;
    ASTNode *index_expr = index ? mem_unwrap_cast(index->index) : NULL;
    if (array && array->type == AST_IDENTIFIER && index_expr &&
        index_expr->type == AST_IDENTIFIER) {
      Identifier *array_id = (Identifier *)array->data;
      Identifier *index_id = (Identifier *)index_expr->data;
      if (array_id && index_id && strcmp(index_id->name, iv) == 0) {
        MemLocal *local = mem_find_local(ctx, array_id->name);
        long long count = 0, elem_size = 0;
        if (local && local->is_stack &&
            mem_array_extent(ctx, local->type_name, &count, &elem_size) &&
            max_iv >= count) {
          char suggestion[160];
          if (max_iv == count) {
            snprintf(suggestion, sizeof(suggestion),
                     "Use `%s < %lld` (the `<=` runs one iteration too many)",
                     iv, count);
          } else {
            snprintf(suggestion, sizeof(suggestion),
                     "Valid indexes for `%s` are 0..%lld", local->name,
                     count - 1);
          }
          mem_error(ctx, "M0117", node->location, suggestion,
                    "This loop runs `%s` up to %lld, but `%s` has %lld "
                    "element%s (valid indexes 0..%lld); the final iteration "
                    "reads or writes past the end",
                    iv, max_iv, local->name, count, count == 1 ? "" : "s",
                    count - 1);
          *reported = 1;
          return;
        }
      }
    }
  }
  switch (node->type) {
  case AST_IF_STATEMENT: {
    IfStatement *if_stmt = (IfStatement *)node->data;
    if (if_stmt) {
      mem_find_oob_iv_indexes(ctx, if_stmt->condition, iv, max_iv, reported);
      mem_find_oob_iv_indexes(ctx, if_stmt->then_branch, iv, max_iv, reported);
      mem_find_oob_iv_indexes(ctx, if_stmt->else_branch, iv, max_iv, reported);
      for (size_t i = 0; i < if_stmt->else_if_count && !*reported; i++) {
        mem_find_oob_iv_indexes(ctx, if_stmt->else_ifs[i].condition, iv,
                                max_iv, reported);
        mem_find_oob_iv_indexes(ctx, if_stmt->else_ifs[i].body, iv, max_iv,
                                reported);
      }
    }
    break;
  }
  case AST_ASSIGNMENT: {
    Assignment *assign = (Assignment *)node->data;
    if (assign) {
      mem_find_oob_iv_indexes(ctx, assign->target, iv, max_iv, reported);
      mem_find_oob_iv_indexes(ctx, assign->value, iv, max_iv, reported);
    }
    break;
  }
  case AST_RETURN_STATEMENT: {
    ReturnStatement *ret = (ReturnStatement *)node->data;
    if (ret) {
      mem_find_oob_iv_indexes(ctx, ret->value, iv, max_iv, reported);
    }
    break;
  }
  case AST_INDEX_EXPRESSION: {
    ArrayIndexExpression *index = (ArrayIndexExpression *)node->data;
    if (index) {
      mem_find_oob_iv_indexes(ctx, index->array, iv, max_iv, reported);
      mem_find_oob_iv_indexes(ctx, index->index, iv, max_iv, reported);
    }
    break;
  }
  case AST_BINARY_EXPRESSION: {
    BinaryExpression *binary = (BinaryExpression *)node->data;
    if (binary) {
      mem_find_oob_iv_indexes(ctx, binary->left, iv, max_iv, reported);
      mem_find_oob_iv_indexes(ctx, binary->right, iv, max_iv, reported);
    }
    break;
  }
  case AST_UNARY_EXPRESSION: {
    UnaryExpression *unary = (UnaryExpression *)node->data;
    if (unary) {
      mem_find_oob_iv_indexes(ctx, unary->operand, iv, max_iv, reported);
    }
    break;
  }
  case AST_CAST_EXPRESSION: {
    CastExpression *cast = (CastExpression *)node->data;
    if (cast) {
      mem_find_oob_iv_indexes(ctx, cast->operand, iv, max_iv, reported);
    }
    break;
  }
  case AST_FUNCTION_CALL: {
    CallExpression *call = (CallExpression *)node->data;
    if (call) {
      for (size_t i = 0; i < call->argument_count && !*reported; i++) {
        mem_find_oob_iv_indexes(ctx, call->arguments[i], iv, max_iv, reported);
      }
    }
    break;
  }
  default:
    break;
  }
  for (size_t i = 0; i < node->child_count && !*reported; i++) {
    if (mem_child_is_field(node, node->children[i])) {
      continue;
    }
    mem_find_oob_iv_indexes(ctx, node->children[i], iv, max_iv, reported);
  }
}

static void mem_check_loop_bounds(MemCtx *ctx, ASTNode *condition,
                                  ASTNode *body, ASTNode *increment) {
  if (ctx->mode != MEM_MODE_LOCAL || !condition || !body) {
    return;
  }
  if (condition->type != AST_BINARY_EXPRESSION) {
    return;
  }
  BinaryExpression *cmp = (BinaryExpression *)condition->data;
  if (!cmp || !cmp->operator ||
      (strcmp(cmp->operator, "<") != 0 && strcmp(cmp->operator, "<=") != 0)) {
    return;
  }
  ASTNode *left = mem_unwrap_cast(cmp->left);
  if (!left || left->type != AST_IDENTIFIER) {
    return;
  }
  Identifier *iv_id = (Identifier *)left->data;
  if (!iv_id || !iv_id->name) {
    return;
  }
  const char *iv = iv_id->name;

  long long bound = 0;
  if (!mem_eval_constant(ctx, cmp->right, &bound)) {
    return;
  }
  long long max_iv = strcmp(cmp->operator, "<=") == 0 ? bound : bound - 1;

  MemLocal *iv_local = mem_find_local(ctx, iv);
  if (!iv_local || iv_local->is_pointer || !iv_local->has_const_value ||
      iv_local->const_value < 0 || iv_local->const_value > max_iv) {
    return;
  }

  if (mem_ast_contains_exit(body)) {
    return;
  }
  int writes = 0;
  int clean = 1;
  mem_count_iv_writes(body, iv, &writes, &clean);
  if (increment) {
    mem_count_iv_writes(increment, iv, &writes, &clean);
  }
  if (writes != 1 || !clean) {
    return;
  }

  int reported = 0;
  mem_find_oob_iv_indexes(ctx, body, iv, max_iv, &reported);
}

static long long mem_loop_trip_count(MemCtx *ctx, ASTNode *condition,
                                     ASTNode *body, ASTNode *increment) {
  if (!condition || condition->type != AST_BINARY_EXPRESSION || !body) {
    return 0;
  }
  BinaryExpression *cmp = (BinaryExpression *)condition->data;
  if (!cmp || !cmp->operator ||
      (strcmp(cmp->operator, "<") != 0 && strcmp(cmp->operator, "<=") != 0)) {
    return 0;
  }
  ASTNode *left = mem_unwrap_cast(cmp->left);
  Identifier *iv = left && left->type == AST_IDENTIFIER
                       ? (Identifier *)left->data
                       : NULL;
  long long bound = 0;
  if (!iv || !iv->name || !mem_eval_constant(ctx, cmp->right, &bound)) {
    return 0;
  }
  MemLocal *counter = mem_find_local(ctx, iv->name);
  if (!counter || counter->is_pointer || !counter->has_const_value) {
    return 0;
  }
  int writes = 0;
  int clean = 1;
  mem_count_iv_writes(body, iv->name, &writes, &clean);
  if (increment) {
    mem_count_iv_writes(increment, iv->name, &writes, &clean);
  }
  if (writes != 1 || !clean || mem_ast_contains_exit(body)) {
    return 0;
  }
  long long last = strcmp(cmp->operator, "<=") == 0 ? bound : bound - 1;
  return last - counter->const_value + 1;
}

static int mem_ast_declares(const ASTNode *node, const char *name) {
  if (!node) {
    return 0;
  }
  if (node->type == AST_VAR_DECLARATION && node->data) {
    const VarDeclaration *decl = (const VarDeclaration *)node->data;
    if (decl->name && strcmp(decl->name, name) == 0) {
      return 1;
    }
  }
  for (size_t i = 0; i < node->child_count; i++) {
    if (mem_ast_declares(node->children[i], name)) {
      return 1;
    }
  }
  return 0;
}

static void mem_check_loop_frees(MemCtx *ctx, ASTNode *condition,
                                 ASTNode *body, ASTNode *increment) {
  if (ctx->mode != MEM_MODE_LOCAL || ctx->depth != 0 || ctx->in_defer ||
      !body || body->type != AST_PROGRAM) {
    return;
  }
  long long trips = mem_loop_trip_count(ctx, condition, body, increment);
  if (trips < 2) {
    return;
  }
  for (size_t i = 0; i < body->child_count; i++) {
    ASTNode *statement = body->children[i];
    if (!statement || statement->type != AST_FUNCTION_CALL) {
      continue;
    }
    CallExpression *call = (CallExpression *)statement->data;
    if (!call || !call->function_name || call->object ||
        strcmp(call->function_name, "free") != 0 ||
        call->argument_count != 1) {
      continue;
    }
    MemLocal *local = mem_expr_as_local(ctx, call->arguments[0]);
    if (!local || !local->is_pointer || local->freed != MEM_FREED_NO ||
        type_checker_body_assigns(body, local->name) ||
        mem_ast_declares(body, local->name)) {
      continue;
    }
    char suggestion[200];
    snprintf(suggestion, sizeof(suggestion),
             "free `%s` once after the loop, or allocate a fresh block at "
             "the top of each pass",
             local->name);
    mem_fail(ctx, MEM_MODE_LOCAL, "M0102", statement->location,
             "freed on every pass", condition->location,
             "this loop runs more than once", suggestion,
             "`%s` is freed on every pass of a loop that runs %lld times, "
             "and nothing gives it a new block in between, so the second "
             "pass frees it again",
             local->name, trips);
    return;
  }
}

static int mem_walk_release_call(MemCtx *ctx, CallExpression *call,
                                 SourceLocation loc) {
  if (!call->function_name || call->object || call->argument_count < 1 ||
      (strcmp(call->function_name, "free") != 0 &&
       strcmp(call->function_name, "realloc") != 0)) {
    return 0;
  }
  int is_realloc = strcmp(call->function_name, "realloc") == 0;
  BorrowKill why = is_realloc ? BORROW_REALLOC : BORROW_FREE;
  MemLocal *consumed = mem_expr_as_local(ctx, call->arguments[0]);
  mem_check_free_target(ctx, call->function_name, call->arguments[0], loc);
  mem_free_event(ctx, consumed, loc, NULL);
  if (consumed) {
    if (is_realloc && consumed->freed == MEM_FREED_DEFINITE) {
      consumed->freed = MEM_FREED_MAYBE;
    }
    consumed->freed_realloc = is_realloc;
    mem_invalidate_heap_borrows(ctx, consumed->name, why, loc);
    mem_alias_invalidate(ctx, consumed, why, loc);
  }
  for (size_t i = 1; i < call->argument_count; i++) {
    mem_walk_expr(ctx, call->arguments[i]);
  }
  return 1;
}

// a callee given &p may store any pointer there, so p's freed and null state is unknown
static void mem_take_address(MemLocal *local) {
  local->escaped = 1;
  local->ever_freed = 1;
  local->is_null = 0;
  local->is_wild = 0;
  if (local->is_pointer) {
    local->freed = MEM_FREED_NO;
    local->freed_via = NULL;
    local->freed_alias = NULL;
    local->freed_realloc = 0;
    local->maybe_reported = 0;
  }
}

#define MEM_NARROW_MAX 8

// a pointer the left side of && or || tests against null, with its state before the test
typedef struct {
  MemLocal *local;
  int is_null;
  int null_tested;
  SourceLocation null_loc;
  int is_wild;
  int now_null;
} MemNarrowed;

// the right side of && runs where the left was true, of || where it was false
static void mem_narrow(MemCtx *ctx, ASTNode *node, int truth,
                       MemNarrowed *saved, size_t *count) {
  node = mem_unwrap_cast(node);
  if (!node || !node->data || *count >= MEM_NARROW_MAX ||
      mtlc_target()->freestanding) {
    return;
  }
  if (node->type == AST_UNARY_EXPRESSION) {
    UnaryExpression *unary = (UnaryExpression *)node->data;
    if (unary->operator && strcmp(unary->operator, "!") == 0) {
      mem_narrow(ctx, unary->operand, !truth, saved, count);
    }
    return;
  }
  if (node->type != AST_BINARY_EXPRESSION) {
    return;
  }
  BinaryExpression *binary = (BinaryExpression *)node->data;
  if (!binary->operator) {
    return;
  }
  if (strcmp(binary->operator, truth ? "&&" : "||") == 0) {
    mem_narrow(ctx, binary->left, truth, saved, count);
    mem_narrow(ctx, binary->right, truth, saved, count);
    return;
  }
  int equal = strcmp(binary->operator, "==") == 0;
  if (!equal && strcmp(binary->operator, "!=") != 0) {
    return;
  }
  MemLocal *local = NULL;
  if (type_checker_is_null_pointer_constant(binary->right)) {
    local = mem_expr_as_local(ctx, binary->left);
  } else if (type_checker_is_null_pointer_constant(binary->left)) {
    local = mem_expr_as_local(ctx, binary->right);
  }
  if (!local || !local->is_pointer) {
    return;
  }
  MemNarrowed *s = &saved[(*count)++];
  s->local = local;
  s->is_null = local->is_null;
  s->null_tested = local->null_tested;
  s->null_loc = local->null_loc;
  s->is_wild = local->is_wild;
  s->now_null = equal == truth;
  local->is_null = s->now_null;
  local->is_wild = 0;
  if (s->now_null) {
    local->null_tested = 1;
    local->null_loc = node->location;
  }
}

// undoes mem_narrow unless the right side changed the state
static void mem_unnarrow(MemNarrowed *saved, size_t count) {
  while (count > 0) {
    MemNarrowed *s = &saved[--count];
    if (s->local->is_null == s->now_null && s->local->is_wild == 0) {
      s->local->is_null = s->is_null;
      s->local->null_tested = s->null_tested;
      s->local->null_loc = s->null_loc;
      s->local->is_wild = s->is_wild;
    }
  }
}

static void mem_walk_binary(MemCtx *ctx, ASTNode *expr) {
  BinaryExpression *binary = (BinaryExpression *)expr->data;
  if (!binary) {
    return;
  }
  mem_check_const_arithmetic(ctx, binary, expr->resolved_type, expr->location);
  mem_walk_expr(ctx, binary->left);
  int is_and = binary->operator && strcmp(binary->operator, "&&") == 0;
  int is_or = binary->operator && strcmp(binary->operator, "||") == 0;
  MemNarrowed narrowed[MEM_NARROW_MAX];
  size_t narrowed_count = 0;
  if (is_and || is_or) {
    mem_narrow(ctx, binary->left, is_and, narrowed, &narrowed_count);
  }
  mem_walk_expr(ctx, binary->right);
  mem_unnarrow(narrowed, narrowed_count);
}

static void mem_walk_identifier(MemCtx *ctx, ASTNode *expr) {
  Identifier *id = (Identifier *)expr->data;
  MemLocal *local = id ? mem_find_local(ctx, id->name) : NULL;
  mem_check_use(ctx, local, expr->location);
  if (local && local->is_pointer && ctx->in_condition) {
    local->is_null = 0;
    local->is_wild = 0;
    local->tested_in_condition = 1;
  }
}

static void mem_walk_aggregate(MemCtx *ctx, const AggregateLiteral *literal) {
  if (literal->repeat_count) {
    mem_walk_expr(ctx, literal->repeat_count);
  }
  for (size_t i = 0; i < literal->element_count; i++) {
    ASTNode *element = literal->elements ? literal->elements[i] : NULL;
    mem_walk_expr(ctx, element);
    MemLocal *source = mem_expr_view_source(ctx, element);
    if (source && source->is_pointer) {
      source->escaped = 1;
      mem_collect_param_store(ctx, source);
    }
  }
}

static void mem_walk_address_of(MemCtx *ctx, ASTNode *operand) {
  MemLocal *local = mem_expr_as_local(ctx, operand);
  if (local) {
    mem_take_address(local);
    return;
  }
  MemLocal *root = mem_addr_root_local(ctx, operand);
  if (root && root->is_pointer) {
    root->escaped = 1;
  }
}

static void mem_walk_unary(MemCtx *ctx, const UnaryExpression *unary,
                           SourceLocation location) {
  if (unary->operator && strcmp(unary->operator, "&") == 0) {
    mem_walk_address_of(ctx, unary->operand);
    return;
  }
  if (unary->operator && strcmp(unary->operator, "*") == 0) {
    mem_check_null_deref(ctx, unary->operand, location);
  }
  mem_walk_expr(ctx, unary->operand);
}

static void mem_walk_index(MemCtx *ctx, ASTNode *expr) {
  ArrayIndexExpression *index = (ArrayIndexExpression *)expr->data;
  mem_check_const_index(ctx, expr);
  if (!index) {
    return;
  }
  MemLocal *base = mem_expr_as_local(ctx, index->array);
  if (base && base->is_pointer) {
    mem_check_null_deref(ctx, index->array, expr->location);
  }
  mem_walk_expr(ctx, index->array);
  mem_walk_expr(ctx, index->index);
}

static void mem_walk_call_arg(MemCtx *ctx, CallExpression *call, size_t i,
                              SourceLocation location) {
  MemLocal *handed = mem_freed_arg_to_body(ctx, call, i);
  int frees = handed && ctx->mode == MEM_MODE_INTERPROC &&
              mem_callee_frees_arg(ctx, call->function_name, i);
  if (!handed || (!frees && handed->freed_via)) {
    mem_walk_expr(ctx, call->arguments[i]);
  } else if (ctx->mode == MEM_MODE_INTERPROC && !frees) {
    mem_report_freed_arg(ctx, handed, location);
  }
}

static void mem_walk_call(MemCtx *ctx, CallExpression *call,
                          SourceLocation location) {
  const char *direct = !call->object && !call->is_indirect_call
                           ? call->function_name
                           : NULL;
  if (call->object) {
    mem_walk_expr(ctx, call->object);
  }
  if (mem_walk_release_call(ctx, call, location)) {
    return;
  }
  if (call->function_name && !call->object) {
    mem_check_mem_op(ctx, call, location);
  }
  for (size_t i = 0; i < call->argument_count; i++) {
    mem_walk_call_arg(ctx, call, i, location);
  }
  for (size_t i = 0; i < call->argument_count; i++) {
    mem_apply_call_arg(ctx, mem_expr_view_source(ctx, call->arguments[i]),
                       direct, i, location);
    MemLocal *replaced = mem_address_operand(ctx, call->arguments[i]);
    if (replaced && replaced->is_pointer) {
      replaced->heap_bytes = 0;
      replaced->interior_of = NULL;
    }
  }
  mem_check_task_capture(ctx, call, location);
}

static void mem_walk_func_ptr_call(MemCtx *ctx, const FuncPtrCall *call) {
  mem_walk_expr(ctx, call->function);
  for (size_t i = 0; i < call->argument_count; i++) {
    mem_walk_expr(ctx, call->arguments[i]);
    MemLocal *local = mem_expr_as_local(ctx, call->arguments[i]);
    if (local && local->is_pointer) {
      local->escaped = 1;
    }
  }
}

static int mem_is_leaf_without_data(const ASTNode *expr) {
  switch (expr->type) {
  case AST_AGGREGATE_LITERAL:
  case AST_CAST_EXPRESSION:
  case AST_UNARY_EXPRESSION:
  case AST_MEMBER_ACCESS:
  case AST_FUNCTION_CALL:
  case AST_FUNC_PTR_CALL:
  case AST_VALUE_SCOPE:
    return !expr->data;
  default:
    return 0;
  }
}

static void mem_walk_value_scope(MemCtx *ctx, ValueScope *scope);

static void mem_walk_expr(MemCtx *ctx, ASTNode *expr) {
  if (!expr || mem_is_leaf_without_data(expr)) {
    return;
  }
  switch (expr->type) {
  case AST_IDENTIFIER:
    mem_walk_identifier(ctx, expr);
    return;
  case AST_AGGREGATE_LITERAL:
    mem_walk_aggregate(ctx, (AggregateLiteral *)expr->data);
    return;
  case AST_CAST_EXPRESSION:
    mem_walk_expr(ctx, ((CastExpression *)expr->data)->operand);
    return;
  case AST_UNARY_EXPRESSION:
    mem_walk_unary(ctx, (UnaryExpression *)expr->data, expr->location);
    return;
  case AST_MEMBER_ACCESS: {
    MemberAccess *member = (MemberAccess *)expr->data;
    mem_check_null_deref(ctx, member->object, expr->location);
    mem_walk_expr(ctx, member->object);
    return;
  }
  case AST_INDEX_EXPRESSION:
    mem_walk_index(ctx, expr);
    return;
  case AST_BINARY_EXPRESSION:
    mem_walk_binary(ctx, expr);
    return;
  case AST_FUNCTION_CALL:
    mem_walk_call(ctx, (CallExpression *)expr->data, expr->location);
    return;
  case AST_FUNC_PTR_CALL:
    mem_walk_func_ptr_call(ctx, (FuncPtrCall *)expr->data);
    return;
  case AST_VALUE_SCOPE:
    mem_walk_value_scope(ctx, (ValueScope *)expr->data);
    return;
  case AST_LAMBDA_EXPRESSION: {
    const FunctionDeclaration *lambda = (const FunctionDeclaration *)expr->data;
    for (size_t i = 0; lambda && lambda->captured_names &&
                       i < lambda->captured_count;
         i++) {
      MemLocal *captured = mem_find_local(ctx, lambda->captured_names[i]);
      if (captured && captured->param_index >= 0) {
        captured->escaped = 1;
        mem_collect_param_store(ctx, captured);
      }
    }
    for (size_t i = 0; i < expr->child_count; i++) {
      mem_walk_expr(ctx, expr->children[i]);
    }
    return;
  }
  default:
    for (size_t i = 0; i < expr->child_count; i++) {
      mem_walk_expr(ctx, expr->children[i]);
    }
    return;
  }
}

static long long mem_pointee_size(MemCtx *ctx, const char *pointer_type) {
  size_t length = pointer_type ? strlen(pointer_type) : 0;
  char element[96];
  if (length < 2 || pointer_type[length - 1] != '*' ||
      length - 1 >= sizeof(element)) {
    return 0;
  }
  memcpy(element, pointer_type, length - 1);
  element[length - 1] = '\0';
  return mem_scalar_size(ctx, element);
}

static long long mem_allocation_bytes(MemCtx *ctx, ASTNode *value) {
  value = mem_unwrap_cast(value);
  if (!value || value->type != AST_FUNCTION_CALL) {
    return 0;
  }
  CallExpression *call = (CallExpression *)value->data;
  long long a = 0;
  long long b = 0;
  if (!call || !call->function_name || call->object) {
    return 0;
  }
  if (strcmp(call->function_name, "malloc") == 0 &&
      call->argument_count == 1 &&
      mem_eval_constant(ctx, call->arguments[0], &a) && a > 0) {
    return a;
  }
  if (strcmp(call->function_name, "calloc") == 0 &&
      call->argument_count == 2 &&
      mem_eval_constant(ctx, call->arguments[0], &a) &&
      mem_eval_constant(ctx, call->arguments[1], &b) && a > 0 && b > 0) {
    return a * b;
  }
  if (strcmp(call->function_name, "realloc") == 0 &&
      call->argument_count == 2 &&
      mem_eval_constant(ctx, call->arguments[1], &a) && a > 0) {
    return a;
  }
  return 0;
}

static void mem_note_pointer_origin(MemCtx *ctx, MemLocal *local,
                                    ASTNode *value) {
  ASTNode *bare = mem_unwrap_cast(value);
  if (bare && bare->type == AST_STRING_LITERAL) {
    local->is_literal_text = 1;
    return;
  }
  long long bytes = mem_allocation_bytes(ctx, value);
  if (bytes > 0 && mem_pointee_size(ctx, local->type_name) > 0) {
    local->heap_bytes = bytes;
  }
  long long offset = 0;
  MemLocal *base = mem_pointer_offset_base(ctx, value, &offset);
  if (base && base != local && offset != 0) {
    local->interior_of = base->name;
    local->interior_offset = offset;
    return;
  }
  long long index = -1;
  MemLocal *heap = mem_addr_of_heap_at(ctx, value, &index);
  if (heap && heap != local && heap->holds_alloc && index > 0) {
    local->interior_of = heap->name;
    local->interior_offset = index;
  }
}

static unsigned mem_param_mask_in(MemCtx *ctx, ASTNode *value);
static const char *mem_stack_via_call(MemCtx *ctx, ASTNode *value,
                                      const char **callee);

static const char *mem_stack_address_in(MemCtx *ctx, ASTNode *value) {
  value = mem_unwrap_cast(value);
  if (!value) {
    return NULL;
  }
  MemLocal *stack = mem_addr_of_stack(ctx, value);
  if (stack) {
    return stack->name;
  }
  MemLocal *local = mem_expr_as_local(ctx, value);
  if (local && local->is_pointer && local->points_to_stack) {
    MemLocal *target = mem_referent(ctx, local);
    return target ? target->name : local->points_to_stack;
  }
  if (local && !local->is_pointer && local->holds_stack_address) {
    return local->holds_stack_address;
  }
  if (value->type == AST_AGGREGATE_LITERAL) {
    AggregateLiteral *literal = (AggregateLiteral *)value->data;
    for (size_t i = 0; literal && i < literal->element_count; i++) {
      const char *inner =
          mem_stack_address_in(ctx, literal->elements ? literal->elements[i]
                                                      : NULL);
      if (inner) {
        return inner;
      }
    }
    return NULL;
  }
  if (value->type == AST_LAMBDA_EXPRESSION) {
    FunctionDeclaration *lambda = (FunctionDeclaration *)value->data;
    for (size_t i = 0; lambda && lambda->captured_names &&
                       i < lambda->captured_count;
         i++) {
      MemLocal *captured = mem_find_local(ctx, lambda->captured_names[i]);
      if (captured && captured->is_pointer && captured->points_to_stack) {
        MemLocal *target = mem_referent(ctx, captured);
        return target ? target->name : captured->points_to_stack;
      }
    }
    return NULL;
  }
  if (value->type == AST_FUNCTION_CALL) {
    CallExpression *call = (CallExpression *)value->data;
    if (call && call->function_name && !call->object &&
        (strncmp(call->function_name, "__make_lam_", 11) == 0 ||
         strncmp(call->function_name, "__amake_", 8) == 0)) {
      for (size_t i = 0; i < call->argument_count; i++) {
        const char *inner = mem_stack_address_in(ctx, call->arguments[i]);
        if (inner) {
          return inner;
        }
      }
    }
  }
  return NULL;
}

static void mem_note_value_origin(MemCtx *ctx, MemLocal *local,
                                  ASTNode *value) {
  size_t length = strlen(local->type_name);
  MemLocal *source = mem_expr_as_local(ctx, value);
  long long count = 0;
  long long element = 0;
  if (length > 2 && strcmp(local->type_name + length - 2, "[]") == 0 &&
      source && mem_array_extent(ctx, source->type_name, &count, &element)) {
    local->slice_of_stack = source->param_index < 0 ? source->name : NULL;
    local->slice_length = count;
    return;
  }
  if (length > 2 && strcmp(local->type_name + length - 2, "[]") == 0 &&
      value && value->type == AST_AGGREGATE_LITERAL && value->resolved_type &&
      value->resolved_type->kind == TYPE_ARRAY && value->resolved_type->name &&
      mem_array_extent(ctx, value->resolved_type->name, &count, &element)) {
    local->slice_of_stack = local->name;
    local->slice_length = count;
    return;
  }
  local->holds_stack_address = mem_stack_address_in(ctx, value);
  if (!local->is_pointer) {
    local->held_param_mask = mem_param_mask_in(ctx, value);
    local->held_stack_via_call =
        mem_stack_via_call(ctx, value, &local->held_stack_callee);
  }
}

static void mem_apply_assignment(MemCtx *ctx, const char *name, ASTNode *value,
                                 SourceLocation loc) {
  MemLocal *local = mem_find_local(ctx, name);
  if (local) {
    local->version = ++g_mem_version;
    if (local->param_index >= 0) {
      local->reassigned = 1;
    }
    if (local->is_pointer) {
      local->freed = MEM_FREED_NO;
      local->handed_over = 0;
      local->handover_via = NULL;
      local->freed_via = NULL;
      local->freed_alias = NULL;
      local->holds_alloc = 0;
      local->points_to_stack = NULL;
      local->points_to_slot = 0;
      local->points_to_offset = -1;
      local->borrows_heap = NULL;
      local->borrow_dangling = BORROW_OK;
      local->alias_group = 0;
      local->is_null = 0;
      local->null_tested = 0;
      local->is_wild = 0;
      local->freed_realloc = 0;
      local->maybe_reported = 0;
      local->is_literal_text = 0;
      local->interior_of = NULL;
      local->interior_offset = 0;
      local->heap_bytes = 0;
      if (!ctx->in_defer && ctx->depth == 0) {
        mem_note_pointer_origin(ctx, local, value);
      }
      if (!ctx->in_defer && ctx->depth == 0 &&
          type_checker_is_null_pointer_constant(value)) {
        local->is_null = 1;
        local->null_loc = loc;
      } else if (!ctx->in_defer && ctx->depth == 0) {
        long long constant = 0;
        if (mem_eval_constant(ctx, mem_unwrap_cast(value), &constant) &&
            constant > 0 && constant < 65536) {
          local->is_wild = 1;
          local->wild_value = constant;
          local->wild_loc = loc;
        }
      }
      const char *via = NULL;
      if (!ctx->in_defer && ctx->depth == 0 &&
          mem_is_allocation(ctx, value, &via)) {
        local->holds_alloc = 1;
        local->alloc_loc = loc;
        local->alloc_via = via;
        local->escaped = 0;
        local->ever_freed = 0;
      }
      long long stack_offset = -1;
      MemLocal *stack_target = mem_addr_of_stack_at(ctx, value, &stack_offset);
      if (stack_target && ctx->depth == 0 && !ctx->in_defer) {
        local->points_to_stack = stack_target->name;
        local->points_to_slot = (size_t)(stack_target - ctx->locals) + 1;
        local->points_to_offset = stack_offset;
      }
      MemLocal *heap_target = mem_addr_of_heap_at(ctx, value, NULL);
      if (heap_target && ctx->depth == 0 && !ctx->in_defer) {
        local->borrows_heap = heap_target->name;
      }
      MemLocal *source = mem_expr_view_source(ctx, value);
      if (source && source->is_pointer) {
        source->escaped = 1;
        local->param_alias_mask |= source->param_alias_mask;
        if (source->param_index >= 0 && source->param_index < MEM_MAX_PARAMS &&
            !source->reassigned) {
          local->param_alias_mask |= 1u << source->param_index;
        }
        if (ctx->depth == 0 && !ctx->in_defer) {
          local->points_to_stack = source->points_to_stack;
          local->points_to_slot = source->points_to_slot;
          local->points_to_offset = source->points_to_offset;
          mem_alias_join(ctx, local, source);
        }
      }
    } else {
      local->has_const_value = 0;
      long long value_const = 0;
      if (!ctx->in_defer && ctx->depth == 0 &&
          mem_eval_constant(ctx, value, &value_const)) {
        local->has_const_value = 1;
        local->const_value = value_const;
      }
      local->slice_of_stack = NULL;
      local->slice_length = 0;
      local->holds_stack_address = NULL;
      if (!ctx->in_defer && ctx->depth == 0) {
        mem_note_value_origin(ctx, local, value);
      }
    }
    return;
  }

  MemLocal *stack_target = mem_addr_of_stack(ctx, value);
  if (stack_target && ctx->mode == MEM_MODE_LOCAL) {
    mem_warn(ctx, "M0104", loc,
             "Global `%s` is assigned the address of stack local `%s`; that "
             "address is dangling as soon as this function returns",
             name, stack_target->name);
  }
  MemLocal *source = mem_expr_view_source(ctx, value);
  if (source && source->is_pointer) {
    source->escaped = 1;
    mem_collect_param_store(ctx, source);
  }
}

static void mem_walk_statement(MemCtx *ctx, ASTNode *statement);

static void mem_walk_block(MemCtx *ctx, ASTNode *block) {
  if (!block) {
    return;
  }
  if (block->type == AST_PROGRAM) {
    for (size_t i = 0; i < block->child_count; i++) {
      mem_walk_statement(ctx, block->children[i]);
    }
    return;
  }
  mem_walk_statement(ctx, block);
}

static void mem_scope_exit_check(MemCtx *ctx, int level) {
  for (size_t i = 0; i < ctx->local_count; i++) {
    MemLocal *p = &ctx->locals[i];
    if (!p->points_to_stack || p->scope_level >= level) {
      continue;
    }
    MemLocal *referent = mem_referent(ctx, p);
    if (referent && referent->is_stack && referent->scope_level >= level) {
      p->borrow_dangling = BORROW_SCOPE;
      p->borrow_killed_loc = referent->decl_loc;
      p->borrow_killed_via = referent->name;
    }
  }
  for (size_t i = 0; i < ctx->local_count; i++) {
    if (ctx->locals[i].scope_level >= level) {
      ctx->locals[i].out_of_scope = 1;
    }
  }
}

typedef struct {
  MemLocal *locals;
  size_t count;
} MemPath;

static int mem_path_save(const MemCtx *ctx, MemPath *out) {
  out->count = ctx->local_count;
  out->locals = NULL;
  if (out->count == 0) {
    return 1;
  }
  out->locals = malloc(out->count * sizeof(MemLocal));
  if (!out->locals) {
    out->count = 0;
    return 0;
  }
  memcpy(out->locals, ctx->locals, out->count * sizeof(MemLocal));
  return 1;
}

static void mem_path_free(MemPath *path) {
  free(path->locals);
  path->locals = NULL;
  path->count = 0;
}

static void mem_path_restore(MemCtx *ctx, const MemPath *path) {
  if (path->count > 0 && path->locals) {
    memcpy(ctx->locals, path->locals, path->count * sizeof(MemLocal));
  }
}

static void mem_local_join_origins(MemLocal *into, const MemLocal *a,
                                   const MemLocal *b);

static void mem_local_join(MemLocal *into, const MemLocal *a,
                           const MemLocal *b) {
  into->ever_freed = a->ever_freed || b->ever_freed;
  into->escaped = a->escaped || b->escaped;
  into->reassigned = a->reassigned || b->reassigned;
  into->out_of_scope = a->out_of_scope || b->out_of_scope;
  into->handed_over = a->handed_over || b->handed_over;
  if (into->handed_over) {
    const MemLocal *from = a->handed_over ? a : b;
    into->handover_loc = from->handover_loc;
    into->handover_via = from->handover_via;
  }

  into->version = a->version == b->version ? a->version : ++g_mem_version;
  if (a->freed != MEM_FREED_NO && b->freed != MEM_FREED_NO) {
    into->freed_when = a->freed_when && b->freed_when && g_mem_join_smt
                           ? smt_or(g_mem_join_smt, a->freed_when,
                                    b->freed_when)
                           : 0;
  } else {
    into->freed_when =
        a->freed != MEM_FREED_NO ? a->freed_when : b->freed_when;
  }
  if (a->freed == MEM_FREED_DEFINITE && b->freed == MEM_FREED_DEFINITE) {
    into->freed = MEM_FREED_DEFINITE;
    into->freed_loc = a->freed_loc;
    into->freed_via = a->freed_via;
    into->freed_alias = a->freed_alias;
  } else if (a->freed != MEM_FREED_NO || b->freed != MEM_FREED_NO) {
    const MemLocal *from = a->freed != MEM_FREED_NO ? a : b;
    into->freed = MEM_FREED_MAYBE;
    into->freed_loc = from->freed_loc;
    into->freed_via = from->freed_via;
    into->freed_alias = from->freed_alias;
  } else {
    into->freed = MEM_FREED_NO;
    into->freed_via = NULL;
    into->freed_alias = NULL;
  }

  if (a->holds_alloc && b->holds_alloc) {
    into->holds_alloc = 1;
    into->alloc_loc = a->alloc_loc;
    into->alloc_via = a->alloc_via;
  } else {
    into->holds_alloc = 0;
    into->alloc_via = NULL;
  }

  if (a->is_null && b->is_null) {
    into->is_null = 1;
    into->null_loc = a->null_loc;
  } else {
    into->is_null = 0;
  }

  if (a->is_wild && b->is_wild && a->wild_value == b->wild_value) {
    into->is_wild = 1;
    into->wild_value = a->wild_value;
    into->wild_loc = a->wild_loc;
  } else {
    into->is_wild = 0;
  }

  if (a->borrow_dangling != BORROW_OK && b->borrow_dangling != BORROW_OK) {
    into->borrow_dangling = a->borrow_dangling;
    into->borrow_killed_loc = a->borrow_killed_loc;
    into->borrow_killed_via = a->borrow_killed_via;
  } else {
    into->borrow_dangling = BORROW_OK;
    into->borrow_killed_via = NULL;
  }

  if (a->has_const_value && b->has_const_value &&
      a->const_value == b->const_value) {
    into->has_const_value = 1;
    into->const_value = a->const_value;
  } else {
    into->has_const_value = 0;
  }

  if (a->points_to_stack && b->points_to_stack &&
      a->points_to_slot == b->points_to_slot &&
      a->points_to_offset == b->points_to_offset) {
    into->points_to_stack = a->points_to_stack;
    into->points_to_slot = a->points_to_slot;
    into->points_to_offset = a->points_to_offset;
  } else {
    into->points_to_stack = NULL;
    into->points_to_slot = 0;
    into->points_to_offset = -1;
  }

  if (a->borrows_heap && b->borrows_heap &&
      strcmp(a->borrows_heap, b->borrows_heap) == 0) {
    into->borrows_heap = a->borrows_heap;
  } else {
    into->borrows_heap = NULL;
  }

  into->alias_group = a->alias_group == b->alias_group ? a->alias_group : 0;
  mem_local_join_origins(into, a, b);
}

static void mem_local_join_origins(MemLocal *into, const MemLocal *a,
                                   const MemLocal *b) {
  into->freed_realloc = a->freed_realloc || b->freed_realloc;
  into->maybe_reported = a->maybe_reported || b->maybe_reported;
  into->leak_reported = a->leak_reported || b->leak_reported;
  into->null_tested = into->is_null && a->null_tested && b->null_tested;
  into->tested_in_condition =
      a->tested_in_condition || b->tested_in_condition;
  into->is_literal_text = a->is_literal_text && b->is_literal_text;
  if (a->interior_of && b->interior_of &&
      strcmp(a->interior_of, b->interior_of) == 0 &&
      a->interior_offset == b->interior_offset) {
    into->interior_of = a->interior_of;
    into->interior_offset = a->interior_offset;
  } else {
    into->interior_of = NULL;
    into->interior_offset = 0;
  }
  into->heap_bytes = a->heap_bytes == b->heap_bytes ? a->heap_bytes : 0;
  if (a->slice_length == b->slice_length) {
    into->slice_length = a->slice_length;
    into->slice_of_stack =
        a->slice_of_stack && b->slice_of_stack &&
                strcmp(a->slice_of_stack, b->slice_of_stack) == 0
            ? a->slice_of_stack
            : NULL;
  } else {
    into->slice_length = 0;
    into->slice_of_stack = NULL;
  }
  into->holds_stack_address =
      a->holds_stack_address && b->holds_stack_address &&
              strcmp(a->holds_stack_address, b->holds_stack_address) == 0
          ? a->holds_stack_address
          : NULL;
}

static void mem_path_join(MemCtx *ctx, const MemPath *a, const MemPath *b) {
  size_t i;
  size_t shared = a->count < b->count ? a->count : b->count;
  g_mem_join_smt = ctx->smt;
  for (i = 0; i < shared && i < ctx->local_count; i++) {
    mem_local_join(&ctx->locals[i], &a->locals[i], &b->locals[i]);
  }
}

typedef enum { MEM_EXIT_LOOP, MEM_EXIT_SWITCH, MEM_EXIT_VALUE } MemExitKind;

typedef struct MemExit {
  struct MemExit *outer;
  MemExitKind kind;
  int scope_id;
  int reached;
  MemPath state;
} MemExit;

static void mem_exit_open(MemCtx *ctx, MemExit *into, MemExitKind kind,
                          int scope_id) {
  memset(into, 0, sizeof(*into));
  into->outer = ctx->exits;
  into->kind = kind;
  into->scope_id = scope_id;
  ctx->exits = into;
}

static void mem_exit_take(MemCtx *ctx, MemExit *into) {
  if (!into->reached) {
    into->reached = mem_path_save(ctx, &into->state);
    return;
  }
  g_mem_join_smt = ctx->smt;
  for (size_t i = 0; i < into->state.count && i < ctx->local_count; i++) {
    MemLocal held = into->state.locals[i];
    mem_local_join(&into->state.locals[i], &held, &ctx->locals[i]);
  }
}

static int mem_exit_is_target(const MemExit *into, const ASTNode *jump) {
  if (jump->type == AST_YIELD_STATEMENT) {
    return into->kind == MEM_EXIT_VALUE &&
           into->scope_id == ((const YieldStatement *)jump->data)->scope_id;
  }
  if (jump->type == AST_FALLTHROUGH_STATEMENT) {
    return into->kind == MEM_EXIT_SWITCH;
  }
  if (into->kind != MEM_EXIT_LOOP) {
    return 0;
  }
  return !jump->data ||
         !((const LoopControlStatement *)jump->data)->target_label;
}

static void mem_note_jump(MemCtx *ctx, const ASTNode *jump) {
  for (MemExit *into = ctx->exits; into; into = into->outer) {
    mem_exit_take(ctx, into);
    if (mem_exit_is_target(into, jump)) {
      return;
    }
  }
}

static void mem_exit_close(MemCtx *ctx, MemExit *from) {
  ctx->exits = from->outer;
  g_mem_join_smt = ctx->smt;
  for (size_t i = 0; from->reached && i < from->state.count &&
                     i < ctx->local_count;
       i++) {
    MemLocal now = ctx->locals[i];
    MemLocal *local = &ctx->locals[i];
    mem_local_join(local, &now, &from->state.locals[i]);
    local->out_of_scope = now.out_of_scope;
    local->freed = now.freed;
    local->freed_when = now.freed_when;
    local->freed_loc = now.freed_loc;
    local->freed_via = now.freed_via;
    local->freed_alias = now.freed_alias;
    local->freed_realloc = now.freed_realloc;
    local->ever_freed = now.ever_freed;
    local->handed_over = now.handed_over;
    local->handover_loc = now.handover_loc;
    local->handover_via = now.handover_via;
  }
  mem_path_free(&from->state);
}

static void mem_apply_arm_fact(MemCtx *ctx, const MemArmNull *fact,
                               size_t arm_index) {
  if (!fact || fact->slot == 0 || fact->slot > ctx->local_count ||
      arm_index != fact->arm) {
    return;
  }
  MemLocal *local = &ctx->locals[fact->slot - 1];
  local->is_null = 1;
  local->null_tested = 1;
  local->null_loc = fact->loc;
}

static int mem_walk_path(MemCtx *ctx, ASTNode *body, const MemPath *entry,
                         MemPath *out, const MemArmNull *fact,
                         size_t arm_index) {
  int level;
  mem_path_restore(ctx, entry);
  mem_apply_arm_fact(ctx, fact, arm_index);
  level = ++ctx->scope_level;
  ctx->guarded++;
  mem_walk_block(ctx, body);
  ctx->guarded--;
  mem_scope_exit_check(ctx, level);
  ctx->scope_level--;
  return mem_path_save(ctx, out);
}

static void mem_walk_arms_on(MemCtx *ctx, ASTNode **arms, size_t arm_count,
                             int exhaustive, const SmtTerm *guards);

static void mem_walk_arms(MemCtx *ctx, ASTNode **arms, size_t arm_count,
                          int exhaustive) {
  mem_walk_arms_on(ctx, arms, arm_count, exhaustive, NULL);
}

static void mem_walk_arms_paths(MemCtx *ctx, ASTNode **arms, size_t arm_count,
                                int exhaustive, const SmtTerm *guards,
                                SmtTerm *after);

static void mem_walk_arms_on(MemCtx *ctx, ASTNode **arms, size_t arm_count,
                             int exhaustive, const SmtTerm *guards) {
  SmtTerm after = ctx->path;
  mem_walk_arms_paths(ctx, arms, arm_count, exhaustive, guards, &after);
  ctx->path = after;
}

static void mem_walk_arms_paths(MemCtx *ctx, ASTNode **arms, size_t arm_count,
                                int exhaustive, const SmtTerm *guards,
                                SmtTerm *after) {
  MemPath entry = {NULL, 0};
  MemPath merged = {NULL, 0};
  MemPath arm = {NULL, 0};
  size_t i;
  int have_merged = 0;
  SmtTerm path = ctx->path;
  MemArmNull fact = ctx->arm_null;
  memset(&ctx->arm_null, 0, sizeof(ctx->arm_null));

  if (ctx->depth > 0 || !mem_path_save(ctx, &entry)) {
    for (i = 0; i < arm_count; i++) {
      if (!arms[i]) {
        continue;
      }
      {
        int level = ++ctx->scope_level;
        ctx->depth++;
        ctx->guarded++;
        mem_walk_block(ctx, arms[i]);
        ctx->guarded--;
        ctx->depth--;
        mem_scope_exit_check(ctx, level);
        ctx->scope_level--;
      }
    }
    mem_path_free(&entry);
    return;
  }

  for (i = 0; i < arm_count; i++) {
    if (!arms[i]) {
      continue;
    }
    ctx->path = guards && path ? smt_and(ctx->smt, path, guards[i]) : path;
    int walked = mem_walk_path(ctx, arms[i], &entry, &arm, &fact, i);
    ctx->path = path;
    if (!walked) {
      mem_path_free(&arm);
      mem_path_free(&merged);
      mem_path_free(&entry);
      return;
    }
    if (type_checker_statement_guarantees_termination(arms[i])) {
      if (guards && *after) {
        *after = smt_and(ctx->smt, *after, smt_not(ctx->smt, guards[i]));
      }
      mem_path_free(&arm);
      continue;
    }
    if (!have_merged) {
      merged = arm;
      arm.locals = NULL;
      arm.count = 0;
      have_merged = 1;
    } else {
      mem_path_restore(ctx, &merged);
      mem_path_join(ctx, &merged, &arm);
      mem_path_free(&merged);
      mem_path_free(&arm);
      if (!mem_path_save(ctx, &merged)) {
        mem_path_free(&entry);
        return;
      }
    }
  }

  if (!have_merged) {
    mem_path_restore(ctx, &entry);
    mem_path_free(&entry);
    return;
  }

  if (!exhaustive) {
    mem_path_restore(ctx, &merged);
    mem_path_join(ctx, &merged, &entry);
  } else {
    mem_path_restore(ctx, &merged);
  }
  mem_path_free(&merged);
  mem_path_free(&entry);
}

static int mem_condition_always_true(const ASTNode *condition) {
  if (!condition || !condition->data) {
    return 0;
  }
  if (condition->type == AST_NUMBER_LITERAL) {
    const NumberLiteral *literal = (const NumberLiteral *)condition->data;
    return !literal->is_float && literal->int_value != 0;
  }
  if (condition->type == AST_IDENTIFIER) {
    const Identifier *id = (const Identifier *)condition->data;
    return id->name && strcmp(id->name, "true") == 0;
  }
  return 0;
}

static void mem_set_null_test(MemCtx *ctx, ASTNode *condition,
                              size_t else_if_count, int has_else,
                              size_t arm_count) {
  memset(&ctx->arm_null, 0, sizeof(ctx->arm_null));
  ASTNode *bare = mem_unwrap_cast(condition);
  if (!bare || ctx->depth > 0 || mtlc_target()->freestanding) {
    return;
  }
  MemLocal *local = NULL;
  int null_when_true = 0;
  if (bare->type == AST_UNARY_EXPRESSION) {
    UnaryExpression *unary = (UnaryExpression *)bare->data;
    if (unary && unary->operator && strcmp(unary->operator, "!") == 0) {
      local = mem_expr_as_local(ctx, unary->operand);
      null_when_true = 1;
    }
  } else if (bare->type == AST_BINARY_EXPRESSION) {
    BinaryExpression *binary = (BinaryExpression *)bare->data;
    int equal = binary && binary->operator &&
                strcmp(binary->operator, "==") == 0;
    int differ = binary && binary->operator &&
                 strcmp(binary->operator, "!=") == 0;
    if (equal || differ) {
      if (type_checker_is_null_pointer_constant(binary->right)) {
        local = mem_expr_as_local(ctx, binary->left);
      } else if (type_checker_is_null_pointer_constant(binary->left)) {
        local = mem_expr_as_local(ctx, binary->right);
      }
      null_when_true = equal;
    }
  }
  if (!local || !local->is_pointer) {
    return;
  }
  if (null_when_true) {
    ctx->arm_null.arm = 0;
  } else if (has_else && else_if_count == 0) {
    ctx->arm_null.arm = arm_count - 1;
  } else {
    return;
  }
  ctx->arm_null.slot = (size_t)(local - ctx->locals) + 1;
  ctx->arm_null.loc = condition->location;
}

static void mem_walk_branch(MemCtx *ctx, ASTNode *body) {
  ASTNode *arms[1];
  arms[0] = body;
  mem_walk_arms(ctx, arms, 1, 0);
}

static void mem_walk_if(MemCtx *ctx, IfStatement *if_stmt) {
  size_t i;
  if (!if_stmt) {
    return;
  }
  ctx->in_condition++;
  mem_walk_expr(ctx, if_stmt->condition);
  for (i = 0; i < if_stmt->else_if_count; i++) {
    mem_walk_expr(ctx, if_stmt->else_ifs[i].condition);
  }
  ctx->in_condition--;

  if (if_stmt->else_if_count == 0 &&
      mem_condition_always_true(if_stmt->condition)) {
    int level = ++ctx->scope_level;
    mem_walk_block(ctx, if_stmt->then_branch);
    mem_scope_exit_check(ctx, level);
    ctx->scope_level--;
    return;
  }
  size_t arm_count =
      1 + if_stmt->else_if_count + (if_stmt->else_branch ? 1 : 0);
  mem_set_null_test(ctx, if_stmt->condition, if_stmt->else_if_count,
                    if_stmt->else_branch != NULL, arm_count);
  ASTNode **arms = malloc(arm_count * sizeof(ASTNode *));
  if (!arms) {
    memset(&ctx->arm_null, 0, sizeof(ctx->arm_null));
    mem_walk_branch(ctx, if_stmt->then_branch);
    for (i = 0; i < if_stmt->else_if_count; i++) {
      mem_walk_branch(ctx, if_stmt->else_ifs[i].body);
    }
    if (if_stmt->else_branch) {
      mem_walk_branch(ctx, if_stmt->else_branch);
    }
    return;
  }
  arms[0] = if_stmt->then_branch;
  for (i = 0; i < if_stmt->else_if_count; i++) {
    arms[1 + i] = if_stmt->else_ifs[i].body;
  }
  if (if_stmt->else_branch) {
    arms[arm_count - 1] = if_stmt->else_branch;
  }
  SmtTerm *guards = ctx->smt ? malloc(arm_count * sizeof(SmtTerm)) : NULL;
  if (guards) {
    SmtTerm none_yet = smt_true(ctx->smt);
    for (i = 0; i <= if_stmt->else_if_count; i++) {
      SmtTerm test = mem_condition_term(
          ctx, i ? if_stmt->else_ifs[i - 1].condition : if_stmt->condition);
      guards[i] = smt_and(ctx->smt, none_yet, test);
      none_yet = smt_and(ctx->smt, none_yet, smt_not(ctx->smt, test));
    }
    if (if_stmt->else_branch) {
      guards[arm_count - 1] = none_yet;
    }
  }
  mem_walk_arms_on(ctx, arms, arm_count, if_stmt->else_branch != NULL,
                   guards);
  free(guards);
  free(arms);
}

static void mem_walk_value_scope(MemCtx *ctx, ValueScope *scope) {
  MemExit exits;
  mem_exit_open(ctx, &exits, MEM_EXIT_VALUE, scope->scope_id);
  mem_walk_statement(ctx, scope->body);
  mem_exit_close(ctx, &exits);
}

static void mem_walk_loop_body(MemCtx *ctx, ASTNode *condition, ASTNode *body,
                               ASTNode *increment) {
  ASTNode *arms[1] = {body};
  SmtTerm guard = 0;
  if (ctx->smt) {
    mem_bump_assigned(ctx, body, NULL);
    mem_bump_assigned(ctx, increment, NULL);
    guard = condition ? mem_condition_term(ctx, condition)
                      : smt_true(ctx->smt);
  }
  MemExit exits;
  mem_exit_open(ctx, &exits, MEM_EXIT_LOOP, 0);
  mem_walk_arms_on(ctx, arms, 1, 0, ctx->smt ? &guard : NULL);
  mem_exit_close(ctx, &exits);
}

static unsigned mem_param_mask_in(MemCtx *ctx, ASTNode *value) {
  value = mem_unwrap_cast(value);
  if (!value) {
    return 0;
  }
  MemLocal *local = mem_expr_as_local(ctx, value);
  if (local) {
    unsigned mask = local->held_param_mask;
    if (local->is_pointer && !local->reassigned) {
      mask |= local->param_alias_mask;
      if (local->param_index >= 0 && local->param_index < MEM_MAX_PARAMS) {
        mask |= 1u << local->param_index;
      }
    }
    return mask;
  }
  unsigned mask = 0;
  if (value->type == AST_AGGREGATE_LITERAL && value->data) {
    AggregateLiteral *literal = (AggregateLiteral *)value->data;
    for (size_t i = 0; literal->elements && i < literal->element_count; i++) {
      mask |= mem_param_mask_in(ctx, literal->elements[i]);
    }
    return mask;
  }
  if (value->type == AST_FUNCTION_CALL && value->data && ctx->summaries) {
    CallExpression *call = (CallExpression *)value->data;
    MemFnSummary *summary =
        call->function_name && !call->object
            ? mem_summary_find(ctx->summaries, call->function_name)
            : NULL;
    for (size_t i = 0; summary && i < call->argument_count && i < 32; i++) {
      if (summary->held_params & (1u << i)) {
        mask |= mem_param_mask_in(ctx, call->arguments[i]);
      }
    }
  }
  return mask;
}

static const char *mem_stack_address_in(MemCtx *ctx, ASTNode *value);

static const char *mem_stack_via_call(MemCtx *ctx, ASTNode *value,
                                      const char **callee) {
  value = mem_unwrap_cast(value);
  if (!value || !ctx->summaries) {
    return NULL;
  }
  MemLocal *local = mem_expr_as_local(ctx, value);
  if (local) {
    if (local->held_stack_via_call && callee) {
      *callee = local->held_stack_callee;
    }
    return local->is_pointer ? NULL : local->held_stack_via_call;
  }
  if (value->type == AST_AGGREGATE_LITERAL && value->data) {
    AggregateLiteral *literal = (AggregateLiteral *)value->data;
    for (size_t i = 0; literal->elements && i < literal->element_count; i++) {
      const char *inner = mem_stack_via_call(ctx, literal->elements[i], callee);
      if (inner) {
        return inner;
      }
    }
    return NULL;
  }
  if (value->type != AST_FUNCTION_CALL || !value->data) {
    return NULL;
  }
  CallExpression *call = (CallExpression *)value->data;
  MemFnSummary *summary =
      call->function_name && !call->object
          ? mem_summary_find(ctx->summaries, call->function_name)
          : NULL;
  for (size_t i = 0; summary && i < call->argument_count && i < 32; i++) {
    if (!(summary->held_params & (1u << i))) {
      continue;
    }
    const char *inner = mem_stack_address_in(ctx, call->arguments[i]);
    if (!inner) {
      inner = mem_stack_via_call(ctx, call->arguments[i], callee);
    }
    if (inner) {
      if (callee) {
        *callee = call->function_name;
      }
      return inner;
    }
  }
  return NULL;
}

static void mem_note_field_store(MemCtx *ctx, ASTNode *target,
                                 ASTNode *value) {
  if (ctx->depth != 0 || ctx->in_defer) {
    return;
  }
  ASTNode *node = mem_unwrap_cast(target);
  while (node && node->type == AST_MEMBER_ACCESS && node->data) {
    node = mem_unwrap_cast(((MemberAccess *)node->data)->object);
  }
  MemLocal *holder = mem_expr_as_local(ctx, node);
  if (!holder || holder->is_pointer || node == mem_unwrap_cast(target)) {
    return;
  }
  holder->holds_stack_address = mem_stack_address_in(ctx, value);
  holder->held_param_mask |= mem_param_mask_in(ctx, value);
  if (!holder->held_stack_via_call) {
    holder->held_stack_via_call =
        mem_stack_via_call(ctx, value, &holder->held_stack_callee);
  }
}

static void mem_check_returned_storage(MemCtx *ctx, ASTNode *value) {
  if (ctx->mode != MEM_MODE_LOCAL || !ctx->fn || !ctx->fn->return_type) {
    return;
  }
  const char *return_type = ctx->fn->return_type;
  size_t length = strlen(return_type);
  MemLocal *local = mem_expr_as_local(ctx, value);
  const char *help = "Allocate the memory (`new` / `malloc`) or have the "
                     "caller pass a buffer in";
  int static_init = ctx->fn->name &&
                    strncmp(ctx->fn->name, STATIC_INIT_PREFIX,
                            strlen(STATIC_INIT_PREFIX)) == 0;
  if (!static_init && length > 2 &&
      strcmp(return_type + length - 2, "[]") == 0 && value &&
      value->type == AST_AGGREGATE_LITERAL && value->data &&
      !((const AggregateLiteral *)value->data)->field_names) {
    mem_fail(ctx, MEM_MODE_LOCAL, "M0103", value->location,
             "a view of this frame", value->location,
             "the literal's elements live in this function's frame",
             "allocate the elements with `new T[n]` and return that slice, "
             "or have the caller pass the array in",
             "Returning a slice of an array literal built in this frame; the "
             "frame is destroyed when this function returns, so the caller's "
             "slice points at dead storage");
    return;
  }
  if (length > 2 && strcmp(return_type + length - 2, "[]") == 0 && local) {
    const char *array = NULL;
    SourceLocation array_loc = local->decl_loc;
    if (local->param_index < 0 && !local->is_pointer &&
        mem_type_is_fixed_array(local->type_name)) {
      array = local->name;
    } else if (local->slice_of_stack) {
      MemLocal *source = mem_find_local(ctx, local->slice_of_stack);
      array = local->slice_of_stack;
      array_loc = source ? source->decl_loc : local->decl_loc;
    }
    if (array && local->slice_of_stack &&
        strcmp(local->slice_of_stack, local->name) == 0) {
      mem_fail(ctx, MEM_MODE_LOCAL, "M0103", value->location,
               "a view of this frame", array_loc,
               "the literal's elements live in this function's frame",
               "allocate the elements with `new T[n]` and return that slice, "
               "or have the caller pass the array in",
               "Returning `%s`, a slice of an array literal built in this "
               "frame; the frame is destroyed when this function returns, so "
               "the caller's slice points at dead storage",
               array);
      return;
    }
    if (array) {
      mem_fail(ctx, MEM_MODE_LOCAL, "M0103", value->location,
               "a view of this frame", array_loc,
               "the array lives in this function's frame",
               "allocate the elements with `new T[n]` and return that slice, "
               "or have the caller pass the array in",
               "Returning a slice of stack array `%s`; the frame is destroyed "
               "when this function returns, so the caller's slice points at "
               "dead storage",
               array);
      return;
    }
  }
  const char *target = mem_stack_address_in(ctx, value);
  if (!target) {
    return;
  }
  MemLocal *stack = mem_find_local(ctx, target);
  SourceLocation stack_loc = stack ? stack->decl_loc : value->location;
  if (local) {
    mem_fail(ctx, MEM_MODE_LOCAL, "M0103", value->location,
             "carries a stack address", stack_loc,
             "the stack local it points at", help,
             "Returning `%s`, which holds the address of stack local `%s`; "
             "the frame is destroyed when this function returns, so the "
             "caller receives a dangling pointer",
             local->name, target);
  } else {
    mem_fail(ctx, MEM_MODE_LOCAL, "M0103", value->location,
             "carries a stack address", stack_loc,
             "the stack local it points at", help,
             "This return value holds the address of stack local `%s`; the "
             "frame is destroyed when this function returns, so the caller "
             "receives a dangling pointer",
             target);
  }
}

static void mem_check_return_leaks(MemCtx *ctx, MemLocal *returned,
                                   SourceLocation loc) {
  if (ctx->mode != MEM_MODE_INTERPROC || ctx->in_defer || ctx->guarded == 0 ||
      !ctx->fn || !ctx->fn->name || strcmp(ctx->fn->name, "main") == 0) {
    return;
  }
  for (size_t i = 0; i < ctx->local_count; i++) {
    MemLocal *local = &ctx->locals[i];
    if (local == returned || !local->holds_alloc || local->ever_freed ||
        local->escaped || local->leak_reported || local->out_of_scope ||
        local->is_null || local->tested_in_condition) {
      continue;
    }
    char suggestion[200];
    snprintf(suggestion, sizeof(suggestion),
             "free it before this return, or add `defer free(%s);` right "
             "after the allocation so every path frees it",
             local->name);
    char message[320];
    snprintf(message, sizeof(message),
             "`%s` leaks on this return: it holds an allocation that is not "
             "freed, returned, stored, or passed on before here",
             local->name);
    error_reporter_add_warning_span_suggestion(
        ctx->checker->error_reporter, ERROR_SEMANTIC,
        source_span_from_location(loc, 1), message, suggestion);
    error_reporter_set_last_code(ctx->checker->error_reporter, "M0107");
    error_reporter_set_last_label(ctx->checker->error_reporter,
                                  "returns without freeing");
    error_reporter_add_note_of_span(
        ctx->checker->error_reporter,
        source_span_from_location(local->alloc_loc, 1), "allocated here");
    local->leak_reported = 1;
  }
}

static void mem_walk_return(MemCtx *ctx, ASTNode *statement) {
  ReturnStatement *ret = (ReturnStatement *)statement->data;
  if (!ret || !ret->value) {
    if (ret && ret->value_count == 0) {
      mem_check_return_leaks(ctx, NULL, statement->location);
    }
    return;
  }
  mem_walk_expr(ctx, ret->value);
  if (ret->value) {
    ctx->saw_value_return = 1;
    const char *via = NULL;
    MemLocal *returned_local = mem_expr_as_local(ctx, ret->value);
    int fresh = mem_is_allocation(ctx, ret->value, &via) ||
                (returned_local && returned_local->holds_alloc &&
                 !returned_local->escaped);
    if (!fresh) {
      ctx->returns_all_fresh = 0;
    }
  }
  if (ctx->fn_returns_pointer && ctx->mode == MEM_MODE_LOCAL) {
    MemLocal *stack_target = mem_addr_of_stack(ctx, ret->value);
    const char *via = NULL;
    if (!stack_target) {
      MemLocal *local = mem_expr_as_local(ctx, ret->value);
      if (local && local->points_to_stack) {
        stack_target = mem_referent(ctx, local);
        via = local->name;
      }
    }
    if (stack_target) {
      if (via) {
        mem_error(ctx, "M0103", ret->value->location,
                  "Allocate the memory (`new` / `malloc`) or have the "
                  "caller pass a buffer in",
                  "Returning `%s`, which points at stack local `%s`; the "
                  "frame is destroyed when this function returns, so the "
                  "caller receives a dangling pointer",
                  via, stack_target->name);
      } else {
        mem_error(ctx, "M0103", ret->value->location,
                  "Allocate the memory (`new` / `malloc`) or have the "
                  "caller pass a buffer in",
                  "Returning the address of stack local `%s`; the frame is "
                  "destroyed when this function returns, so the caller "
                  "receives a dangling pointer",
                  stack_target->name);
      }
    }
  }
  if (ctx->mode == MEM_MODE_SUMMARY && ctx->collect &&
      !ctx->fn_returns_pointer) {
    ctx->collect->held_params |= mem_param_mask_in(ctx, ret->value);
  }
  if (ctx->mode == MEM_MODE_INTERPROC && !ctx->fn_returns_pointer &&
      ctx->depth == 0 && !ctx->in_defer) {
    const char *callee = NULL;
    const char *dying = mem_stack_via_call(ctx, ret->value, &callee);
    if (dying) {
      mem_error_late(ctx, "M0103", ret->value->location,
                "Allocate the value on the heap, or keep it in the caller "
                "and pass its address down",
                "This returns a value that holds the address of `%s`, put "
                "there by `%s`; `%s` dies when `%s` returns, so the caller "
                "receives a dangling pointer",
                dying, callee ? callee : "a call", dying,
                ctx->fn && ctx->fn->name ? ctx->fn->name : "this function");
    }
  }
  MemLocal *returned = mem_expr_as_local(ctx, ret->value);
  if (ctx->mode == MEM_MODE_SUMMARY && ctx->collect) {
    unsigned handed = 0;
    if (returned) {
      handed = returned->param_alias_mask;
      if (returned->param_index >= 0 && returned->param_index < MEM_MAX_PARAMS &&
          !returned->reassigned) {
        handed |= 1u << returned->param_index;
      }
    }
    if (handed == 0 || (handed & (handed - 1)) != 0) {
      ctx->collect->returns_other = 1;
    } else {
      ctx->collect->returned_params |= handed;
    }
  }
  if (returned && returned->is_pointer) {
    returned->escaped = 1;
    if (ctx->mode == MEM_MODE_SUMMARY && ctx->collect) {
      unsigned elsewhere = ctx->collect->stores_elsewhere;
      mem_collect_param_store(ctx, returned);
      ctx->collect->stores_elsewhere = elsewhere;
    }
  } else if (!returned) {
    MemLocal *viewed = mem_expr_view_source(ctx, ret->value);
    if (viewed) {
      viewed->escaped = 1;
      if (ctx->mode == MEM_MODE_SUMMARY && ctx->collect) {
        unsigned elsewhere = ctx->collect->stores_elsewhere;
        mem_collect_param_store(ctx, viewed);
        ctx->collect->stores_elsewhere = elsewhere;
      }
    }
  }
  if (!ctx->fn_returns_pointer) {
    mem_check_returned_storage(ctx, ret->value);
  }
  mem_check_return_leaks(ctx, returned, ret->value->location);
  return;
}

static void mem_note_asm_bindings(MemCtx *ctx, const InlineAsm *inline_asm) {
  const char *at = inline_asm && inline_asm->assembly_code
                       ? strchr(inline_asm->assembly_code, '{')
                       : NULL;
  for (; at; at = strchr(at + 1, '{')) {
    char name[128];
    size_t length = 0;
    const char *cursor = at + 1;
    while (*cursor == ' ' || *cursor == '\t') {
      cursor++;
    }
    while (*cursor && *cursor != '}' && *cursor != ' ' && *cursor != '\t' &&
           length + 1 < sizeof(name)) {
      name[length++] = *cursor++;
    }
    name[length] = '\0';
    MemLocal *local = mem_find_local(ctx, name);
    if (local) {
      local->escaped = 1;
    }
  }
}

static void mem_walk_var_declaration(MemCtx *ctx, ASTNode *statement) {
  VarDeclaration *decl = (VarDeclaration *)statement->data;
  if (!decl || !decl->name) {
    return;
  }
  const char *decl_type = decl->type_name;
  if (!decl_type) {
    long long structural_start = 0;
    if (decl->structural_type && decl->initializer &&
        mem_eval_constant(ctx, decl->initializer, &structural_start)) {
      decl_type = "int64";
    }
  }
  if (!decl_type) {
    return;
  }
  if (decl->initializer) {
    mem_walk_expr(ctx, decl->initializer);
  }
  mem_add_local(ctx, decl->name, decl_type, statement->location, -1);
  if (decl->initializer) {
    mem_apply_assignment(ctx, decl->name, decl->initializer,
                         statement->location);
  }
}

static void mem_walk_statement(MemCtx *ctx, ASTNode *statement) {
  if (!statement) {
    return;
  }
  switch (statement->type) {
  case AST_INLINE_ASM:
    mem_note_asm_bindings(ctx, (const InlineAsm *)statement->data);
    return;
  case AST_VAR_DECLARATION:
    mem_walk_var_declaration(ctx, statement);
    return;
  case AST_ASSIGNMENT: {
    Assignment *assign = (Assignment *)statement->data;
    if (!assign) {
      return;
    }
    mem_walk_expr(ctx, assign->value);
    if (assign->target) {
      mem_walk_expr(ctx, assign->target);
      mem_check_handover_write(ctx, assign->target, statement->location);
      mem_note_field_store(ctx, assign->target, assign->value);
      MemLocal *source = mem_expr_view_source(ctx, assign->value);
      if (source && source->is_pointer) {
        source->escaped = 1;
        mem_collect_param_store(ctx, source);
      }
      return;
    }
    if (assign->variable_name) {
      mem_apply_assignment(ctx, assign->variable_name, assign->value,
                           statement->location);
    }
    return;
  }
  case AST_RETURN_STATEMENT:
    mem_walk_return(ctx, statement);
    return;
  case AST_YIELD_STATEMENT: {
    YieldStatement *yield = (YieldStatement *)statement->data;
    if (yield && yield->value) {
      mem_walk_expr(ctx, yield->value);
      MemLocal *source = mem_expr_as_local(ctx, yield->value);
      if (source && source->is_pointer) {
        source->escaped = 1;
        mem_collect_param_store(ctx, source);
      }
    }
    if (yield) {
      mem_note_jump(ctx, statement);
    }
    return;
  }
  case AST_BREAK_STATEMENT:
  case AST_CONTINUE_STATEMENT:
  case AST_FALLTHROUGH_STATEMENT:
    mem_note_jump(ctx, statement);
    return;
  case AST_VALUE_SCOPE:
    mem_walk_expr(ctx, statement);
    return;
  case AST_IF_STATEMENT:
    mem_walk_if(ctx, (IfStatement *)statement->data);
    return;
  case AST_WHILE_STATEMENT: {
    WhileStatement *while_stmt = (WhileStatement *)statement->data;
    if (!while_stmt) {
      return;
    }
    mem_check_loop_bounds(ctx, while_stmt->condition, while_stmt->body, NULL);
    mem_check_loop_frees(ctx, while_stmt->condition, while_stmt->body, NULL);
    ctx->in_condition++;
    mem_walk_expr(ctx, while_stmt->condition);
    ctx->in_condition--;
    mem_walk_loop_body(ctx, while_stmt->condition, while_stmt->body, NULL);
    return;
  }
  case AST_FOR_STATEMENT: {
    ForStatement *for_stmt = (ForStatement *)statement->data;
    if (!for_stmt) {
      return;
    }
    if (for_stmt->initializer) {
      mem_walk_statement(ctx, for_stmt->initializer);
    }
    mem_check_loop_bounds(ctx, for_stmt->condition, for_stmt->body,
                          for_stmt->increment);
    mem_check_loop_frees(ctx, for_stmt->condition, for_stmt->body,
                         for_stmt->increment);
    ctx->in_condition++;
    mem_walk_expr(ctx, for_stmt->condition);
    ctx->in_condition--;
    mem_walk_loop_body(ctx, for_stmt->condition, for_stmt->body,
                       for_stmt->increment);
    if (for_stmt->increment) {
      int increment_depth = ctx->depth;
      ctx->depth++;
      mem_walk_statement(ctx, for_stmt->increment);
      ctx->depth = increment_depth;
    }
    return;
  }
  case AST_SWITCH_STATEMENT: {
    SwitchStatement *switch_stmt = (SwitchStatement *)statement->data;
    if (!switch_stmt) {
      return;
    }
    ASTNode **arms = NULL;
    size_t arm_count = 0;
    int has_default = 0;
    size_t i;
    mem_walk_expr(ctx, switch_stmt->expression);
    if (switch_stmt->case_count > 0) {
      arms = malloc(switch_stmt->case_count * sizeof(ASTNode *));
    }
    if (!arms) {
      for (i = 0; i < switch_stmt->case_count; i++) {
        CaseClause *clause = switch_stmt->cases[i]
                                 ? (CaseClause *)switch_stmt->cases[i]->data
                                 : NULL;
        if (clause) {
          mem_walk_branch(ctx, clause->body);
        }
      }
      return;
    }
    for (i = 0; i < switch_stmt->case_count; i++) {
      CaseClause *clause = switch_stmt->cases[i]
                               ? (CaseClause *)switch_stmt->cases[i]->data
                               : NULL;
      arms[arm_count++] = clause ? clause->body : NULL;
      if (clause && clause->is_default) {
        has_default = 1;
      }
    }
    MemExit exits;
    mem_exit_open(ctx, &exits, MEM_EXIT_SWITCH, 0);
    mem_walk_arms(ctx, arms, arm_count, has_default);
    mem_exit_close(ctx, &exits);
    free(arms);
    return;
  }
  case AST_MATCH_STATEMENT: {
    MatchStatement *match = (MatchStatement *)statement->data;
    if (!match) {
      return;
    }
    ASTNode **arms = NULL;
    size_t i;
    mem_walk_expr(ctx, match->expression);
    if (match->arm_count > 0) {
      arms = malloc(match->arm_count * sizeof(ASTNode *));
    }
    if (!arms) {
      for (i = 0; i < match->arm_count; i++) {
        mem_walk_branch(ctx, match->arms[i].body);
      }
      return;
    }
    for (i = 0; i < match->arm_count; i++) {
      arms[i] = match->arms[i].body;
    }
    mem_walk_arms(ctx, arms, match->arm_count, 1);
    free(arms);
    return;
  }
  case AST_DEFER_STATEMENT:
  case AST_ERRDEFER_STATEMENT: {
    DeferStatement *defer = (DeferStatement *)statement->data;
    if (!defer) {
      return;
    }
    int saved = ctx->in_defer;
    ctx->in_defer = 1;
    mem_walk_statement(ctx, defer->statement);
    ctx->in_defer = saved;
    return;
  }
  case AST_PROGRAM: {
    int block_level = ++ctx->scope_level;
    mem_walk_block(ctx, statement);
    mem_scope_exit_check(ctx, block_level);
    ctx->scope_level--;
    return;
  }
  case AST_FUNCTION_CALL:
  case AST_FUNC_PTR_CALL:
  case AST_GPU_LAUNCH:
    mem_walk_expr(ctx, statement);
    return;
  default:
    for (size_t i = 0; i < statement->child_count; i++) {
      mem_walk_statement(ctx, statement->children[i]);
    }
    return;
  }
}

static void mem_ctx_init(MemCtx *ctx, TypeChecker *checker, ASTNode *decl,
                         FunctionDeclaration *fn, MemMode mode,
                         const MemSummaryTable *summaries,
                         MemFnSummary *collect) {
  memset(ctx, 0, offsetof(MemCtx, locals));
  ctx->checker = checker;
  ctx->fn = fn;
  ctx->fn_loc = decl->location;
  ctx->mode = mode;
  ctx->summaries = summaries;
  ctx->collect = collect;
  ctx->next_alias_group = 1;
  ctx->returns_all_fresh = 1;
  ctx->fn_returns_pointer = fn->return_type &&
                            mem_type_is_pointer(fn->return_type) &&
                            strncmp(fn->return_type, "Fn(", 3) != 0;
  for (size_t i = 0; i < fn->parameter_count; i++) {
    mem_add_local(ctx, fn->parameter_names[i], fn->parameter_types[i],
                  decl->location, (int)i);
  }
}

int type_checker_check_function_memory(TypeChecker *checker,
                                       ASTNode *declaration) {
  if (!checker || !checker->error_reporter || !declaration ||
      declaration->type != AST_FUNCTION_DECLARATION) {
    return 1;
  }
  FunctionDeclaration *fn = (FunctionDeclaration *)declaration->data;
  if (!fn || !fn->body || fn->is_extern) {
    return 1;
  }

  MemCtx ctx;
  mem_ctx_init(&ctx, checker, declaration, fn, MEM_MODE_LOCAL, NULL, NULL);
  ctx.smt = smt_ctx_new();
  ctx.path = smt_true(ctx.smt);
  mem_walk_block(&ctx, fn->body);
  smt_ctx_free(ctx.smt);
  mem_ctx_release(&ctx);
  return ctx.had_error ? 0 : 1;
}

static int mem_decl_is_analyzable(ASTNode *decl) {
  if (!decl || decl->type != AST_FUNCTION_DECLARATION) {
    return 0;
  }
  FunctionDeclaration *fn = (FunctionDeclaration *)decl->data;
  return fn && fn->body && !fn->is_extern && fn->type_param_count == 0 &&
         fn->name;
}

static int mem_collect_summary(TypeChecker *checker, ASTNode *decl,
                               MemSummaryTable *table, MemFnSummary *summary) {
  FunctionDeclaration *fn = (FunctionDeclaration *)decl->data;
  MemFnSummary before = *summary;

  MemCtx ctx;
  mem_ctx_init(&ctx, checker, decl, fn, MEM_MODE_SUMMARY, table, summary);
  mem_walk_block(&ctx, fn->body);
  mem_ctx_release(&ctx);

  int fresh = ctx.fn_returns_pointer && ctx.saw_value_return &&
              ctx.returns_all_fresh;
  summary->returns_fresh |= fresh;

  return summary->frees_definite != before.frees_definite ||
         summary->frees_maybe != before.frees_maybe ||
         summary->stores != before.stores ||
         summary->returns_fresh != before.returns_fresh ||
         summary->held_params != before.held_params;
}

static int mem_fn_may_return_fresh(const ASTNode *decl) {
  const FunctionDeclaration *fn =
      decl && decl->type == AST_FUNCTION_DECLARATION
          ? (const FunctionDeclaration *)decl->data
          : NULL;
  return fn && fn->body && fn->return_type &&
         (strcmp(fn->return_type, "string") == 0 ||
          strncmp(fn->return_type, "Fn(", 3) == 0) &&
         !fn->is_extern;
}

static int mem_is_closure(const Type *type) {
  return type && type->kind == TYPE_FUNCTION_POINTER && type->closure_env;
}

static int mem_string_expr_is_fresh(const TypeChecker *checker,
                                    const ASTNode *expr) {
  if (!expr) {
    return 0;
  }
  if (expr->type == AST_CLOSURE_ADAPT_EXPRESSION) {
    return 1;
  }
  if (expr->type == AST_LAMBDA_EXPRESSION) {
    const FunctionDeclaration *lambda = (const FunctionDeclaration *)expr->data;
    return lambda && lambda->captured_count > 0 &&
           mem_is_closure(expr->resolved_type);
  }
  if (expr->type == AST_BINARY_EXPRESSION && expr->data) {
    const BinaryExpression *binary = (const BinaryExpression *)expr->data;
    return binary->operator && strcmp(binary->operator, "+") == 0 &&
           expr->resolved_type && expr->resolved_type->kind == TYPE_STRING;
  }
  if (expr->type != AST_FUNCTION_CALL || !expr->data) {
    return 0;
  }
  const CallExpression *call = (const CallExpression *)expr->data;
  if (!call->function_name || call->object || call->is_indirect_call) {
    return 0;
  }
  if (strcmp(call->function_name, "__mtl_interp_fmt") == 0) {
    return 1;
  }
  {
    Symbol *symbol =
        symbol_table_lookup(checker->symbol_table, call->function_name);
    if (symbol && symbol->is_extern && symbol->link_name &&
        ((strncmp(symbol->link_name, "mettle_string_from_", 19) == 0 &&
          strcmp(symbol->link_name, "mettle_string_from_bool") != 0) ||
         strcmp(symbol->link_name, "mettle_string_concat") == 0)) {
      return 1;
    }
  }
  if (strcmp(call->function_name, "__mtl_interp") == 0) {
    const Type *type = call->argument_count == 1 && call->arguments &&
                               call->arguments[0]
                           ? call->arguments[0]->resolved_type
                           : NULL;
    if (!type) {
      return 0;
    }
    switch (type->kind) {
    case TYPE_CHAR:
    case TYPE_INT8:
    case TYPE_INT16:
    case TYPE_INT32:
    case TYPE_INT64:
    case TYPE_UINT8:
    case TYPE_UINT16:
    case TYPE_UINT32:
    case TYPE_UINT64:
    case TYPE_FLOAT32:
    case TYPE_FLOAT64:
      return 1;
    default:
      return 0;
    }
  }
  return type_checker_callee_returns_fresh(checker, call->function_name);
}

static size_t mem_fact_hash(const char *name) {
  size_t hash = 1469598103934665603ull;
  for (const unsigned char *p = (const unsigned char *)name; *p; p++) {
    hash = (hash ^ *p) * 1099511628211ull;
  }
  return hash;
}

static void mem_index_facts(TypeChecker *checker) {
  size_t slots = 16;
  free(checker->borrow_fact_index);
  checker->borrow_fact_index = NULL;
  checker->borrow_fact_slots = 0;
  while (slots < checker->borrow_fact_count * 2) {
    slots <<= 1;
  }
  size_t *index = malloc(slots * sizeof(size_t));
  if (!index) {
    return;
  }
  for (size_t s = 0; s < slots; s++) {
    index[s] = SIZE_MAX;
  }
  for (size_t i = 0; i < checker->borrow_fact_count; i++) {
    const char *name = checker->borrow_facts[i].name;
    size_t s = name ? mem_fact_hash(name) & (slots - 1) : 0;
    while (name && index[s] != SIZE_MAX &&
           strcmp(checker->borrow_facts[index[s]].name, name) != 0) {
      s = (s + 1) & (slots - 1);
    }
    if (name && index[s] == SIZE_MAX) {
      index[s] = i;
    }
  }
  checker->borrow_fact_index = index;
  checker->borrow_fact_slots = slots;
}

static const TypeCheckerBorrowFact *mem_find_fact(const TypeChecker *checker,
                                                  const char *callee) {
  if (!checker || !callee) {
    return NULL;
  }
  if (!checker->borrow_fact_index) {
    for (size_t i = 0; i < checker->borrow_fact_count; i++) {
      if (checker->borrow_facts[i].name &&
          strcmp(checker->borrow_facts[i].name, callee) == 0) {
        return &checker->borrow_facts[i];
      }
    }
    return NULL;
  }
  size_t mask = checker->borrow_fact_slots - 1;
  for (size_t s = mem_fact_hash(callee) & mask;
       checker->borrow_fact_index[s] != SIZE_MAX; s = (s + 1) & mask) {
    const TypeCheckerBorrowFact *fact =
        &checker->borrow_facts[checker->borrow_fact_index[s]];
    if (strcmp(fact->name, callee) == 0) {
      return fact;
    }
  }
  return NULL;
}

static int mem_returns_are_fresh(const TypeChecker *checker,
                                 const ASTNode *node, int *seen) {
  if (!node || node->type == AST_LAMBDA_EXPRESSION) {
    return 1;
  }
  if (node->type == AST_RETURN_STATEMENT) {
    const ReturnStatement *ret = (const ReturnStatement *)node->data;
    *seen = 1;
    if (!ret || ret->value_count > 1 ||
        !mem_string_expr_is_fresh(checker, ret->value)) {
      return 0;
    }
  }
  for (size_t i = 0; i < node->child_count; i++) {
    if (!mem_returns_are_fresh(checker, node->children[i], seen)) {
      return 0;
    }
  }
  return 1;
}

int type_checker_lambda_holds(TypeChecker *checker, const ASTNode *node,
                              const char **what) {
  const FunctionDeclaration *lambda =
      node && node->type == AST_LAMBDA_EXPRESSION
          ? (const FunctionDeclaration *)node->data
          : NULL;
  for (size_t i = 0; lambda && lambda->captured_types && i < lambda->captured_count;
       i++) {
    Type *type = lambda->captured_types[i]
                     ? type_checker_get_type_by_name(checker,
                                                     lambda->captured_types[i])
                     : NULL;
    if (type && ownership_type_owns(checker, type)) {
      if (what) {
        *what = lambda->captured_names ? lambda->captured_names[i] : NULL;
      }
      return 1;
    }
  }
  return 0;
}

static int mem_returns_hold(TypeChecker *checker, const ASTNode *node) {
  if (!node || node->type == AST_LAMBDA_EXPRESSION) {
    return 0;
  }
  if (node->type == AST_RETURN_STATEMENT) {
    const ReturnStatement *ret = (const ReturnStatement *)node->data;
    const ASTNode *value = ret ? ret->value : NULL;
    if (type_checker_lambda_holds(checker, value, NULL)) {
      return 1;
    }
    if (value && value->type == AST_FUNCTION_CALL && value->data) {
      const CallExpression *call = (const CallExpression *)value->data;
      if (call->function_name && !call->object && !call->callee_closure_env &&
          type_checker_callee_returns_holding(checker, call->function_name)) {
        return 1;
      }
    }
  }
  for (size_t i = 0; i < node->child_count; i++) {
    if (mem_returns_hold(checker, node->children[i])) {
      return 1;
    }
  }
  return 0;
}

static void mem_settle_returns_holding(TypeChecker *checker, ASTNode **decls,
                                       size_t count) {
  int changed = 1;
  while (changed) {
    changed = 0;
    size_t k = 0;
    for (size_t i = 0; i < count; i++) {
      if (!decls[i]) {
        continue;
      }
      TypeCheckerBorrowFact *fact = &checker->borrow_facts[k++];
      const FunctionDeclaration *fn = (const FunctionDeclaration *)decls[i]->data;
      if (fact->returns_fresh && !fact->returns_holding &&
          mem_returns_hold(checker, fn->body)) {
        fact->returns_holding = 1;
        changed = 1;
      }
    }
  }
}

static void mem_settle_returns_fresh(TypeChecker *checker, ASTNode **decls,
                                     size_t count) {
  int changed = 1;
  while (changed) {
    changed = 0;
    size_t k = 0;
    for (size_t i = 0; i < count; i++) {
      if (!decls[i]) {
        continue;
      }
      TypeCheckerBorrowFact *fact = &checker->borrow_facts[k++];
      const FunctionDeclaration *fn = (const FunctionDeclaration *)decls[i]->data;
      int seen = 0;
      if (fact->returns_fresh &&
          (!mem_returns_are_fresh(checker, fn->body, &seen) || !seen)) {
        fact->returns_fresh = 0;
        changed = 1;
      }
    }
  }
}

int type_checker_check_program_memory(TypeChecker *checker, ASTNode *program) {
  if (!checker || !checker->error_reporter || !program ||
      program->type != AST_PROGRAM || checker->has_error) {
    return 1;
  }
  Program *prog = (Program *)program->data;
  if (!prog) {
    return 1;
  }

  size_t capacity = prog->declaration_count + 4;
  MemFnSummary *items = calloc(capacity, sizeof(MemFnSummary));
  ASTNode **decls = calloc(capacity, sizeof(ASTNode *));
  if (!items || !decls) {
    free(items);
    free(decls);
    return 1;
  }
  MemSummaryTable table = {items, 0, NULL, 0};
  {
    size_t nb = 64;
    while (nb < capacity * 2) {
      nb *= 2;
    }
    table.buckets = calloc(nb, sizeof(size_t));
    table.bucket_count = table.buckets ? nb : 0;
  }

  items[table.count] = (MemFnSummary){"free", NULL, 1u, 0, 0, 0, 0, 0, 0, 0};
  mem_summary_index_put(&table, table.count++);
  items[table.count] =
      (MemFnSummary){"realloc", NULL, 1u, 0, 0, 1, 0, 0, 0, 0};
  mem_summary_index_put(&table, table.count++);
  items[table.count] = (MemFnSummary){"malloc", NULL, 0, 0, 0, 1, 0, 0, 0, 0};
  mem_summary_index_put(&table, table.count++);
  items[table.count] = (MemFnSummary){"calloc", NULL, 0, 0, 0, 1, 0, 0, 0, 0};
  mem_summary_index_put(&table, table.count++);

  for (size_t i = 0; i < prog->declaration_count; i++) {
    if (!mem_decl_is_analyzable(prog->declarations[i]) ||
        table.count >= capacity) {
      continue;
    }
    FunctionDeclaration *fn =
        (FunctionDeclaration *)prog->declarations[i]->data;
    if (mem_summary_find(&table, fn->name)) {
      continue;
    }
    decls[table.count] = prog->declarations[i];
    items[table.count] = (MemFnSummary){fn->name, fn, 0, 0, 0, 0, 0, 0, 0, 0};
    mem_summary_index_put(&table, table.count);
    table.count++;
  }

  for (int iteration = 0; iteration < MEM_SUMMARY_MAX_ITER; iteration++) {
    int changed = 0;
    for (size_t i = 0; i < table.count; i++) {
      if (decls[i]) {
        changed |= mem_collect_summary(checker, decls[i], &table, &items[i]);
      }
    }
    if (!changed) {
      break;
    }
  }

  free(checker->borrow_facts);
  free(checker->borrow_fact_index);
  checker->borrow_fact_index = NULL;
  checker->borrow_fact_slots = 0;
  checker->borrow_facts = calloc(table.count, sizeof(TypeCheckerBorrowFact));
  checker->borrow_fact_count = 0;
  if (checker->borrow_facts) {
    for (size_t i = 0; i < table.count; i++) {
      if (!decls[i]) {
        continue;
      }
      checker->borrow_facts[checker->borrow_fact_count].name = items[i].name;
      checker->borrow_facts[checker->borrow_fact_count].stores = items[i].stores;
      checker->borrow_facts[checker->borrow_fact_count].frees =
          items[i].frees_definite | items[i].frees_maybe;
      checker->borrow_facts[checker->borrow_fact_count].handed_back =
          !items[i].returns_other && items[i].returned_params != 0 &&
                  (items[i].returned_params & (items[i].returned_params - 1)) == 0
              ? items[i].returned_params
              : 0u;
      checker->borrow_facts[checker->borrow_fact_count].stores_elsewhere =
          items[i].stores_elsewhere;
      checker->borrow_facts[checker->borrow_fact_count].returns_fresh =
          mem_fn_may_return_fresh(decls[i]);
      checker->borrow_fact_count++;
    }
    mem_index_facts(checker);
    mem_settle_returns_fresh(checker, decls, table.count);
    mem_settle_returns_holding(checker, decls, table.count);
  }

  for (size_t i = 0; i < table.count; i++) {
    if (!decls[i]) {
      continue;
    }
    FunctionDeclaration *fn = (FunctionDeclaration *)decls[i]->data;
    MemCtx ctx;
    mem_ctx_init(&ctx, checker, decls[i], fn, MEM_MODE_INTERPROC, &table,
                 NULL);
    mem_walk_block(&ctx, fn->body);
    mem_ctx_release(&ctx);

    if (strcmp(fn->name, "main") != 0) {
      for (size_t j = 0; j < ctx.local_count; j++) {
        MemLocal *local = &ctx.locals[j];
        if (!local->holds_alloc || local->ever_freed || local->escaped ||
            local->leak_reported) {
          continue;
        }
        char suggestion[160];
        snprintf(suggestion, sizeof(suggestion),
                 "Add `defer free(%s);` right after the allocation, or free "
                 "it on every path out of `%s`",
                 local->name, fn->name);
        if (local->alloc_via) {
          mem_warn_suggest(&ctx, "M0107", local->alloc_loc, suggestion,
                           "`%s` holds the allocation `%s` returns, but it "
                           "is never freed, returned, stored, or passed on; "
                           "the allocation leaks when `%s` returns",
                           local->name, local->alloc_via, fn->name);
        } else {
          mem_warn_suggest(&ctx, "M0107", local->alloc_loc, suggestion,
                           "`%s` is allocated here but never freed, "
                           "returned, stored, or passed on; the allocation "
                           "leaks when `%s` returns",
                           local->name, fn->name);
        }
      }
    }
  }

  free(table.buckets);
  free(items);
  free(decls);
  return !checker->has_error;
}

int type_checker_callee_returns_fresh(const TypeChecker *checker,
                                      const char *callee) {
  const TypeCheckerBorrowFact *fact = mem_find_fact(checker, callee);
  return fact && fact->returns_fresh;
}

int type_checker_callee_returns_holding(const TypeChecker *checker,
                                        const char *callee) {
  const TypeCheckerBorrowFact *fact = mem_find_fact(checker, callee);
  return fact && fact->returns_holding;
}

int type_checker_callee_hands_back(const TypeChecker *checker,
                                   const char *callee, size_t index) {
  const TypeCheckerBorrowFact *fact =
      index < MEM_MAX_PARAMS ? mem_find_fact(checker, callee) : NULL;
  unsigned bit = 1u << index;
  return fact && fact->handed_back == bit &&
         (fact->stores_elsewhere & bit) == 0u && (fact->frees & bit) == 0u;
}

int type_checker_callee_borrows(const TypeChecker *checker, const char *callee,
                                size_t index) {
  const TypeCheckerBorrowFact *fact =
      index < MEM_MAX_PARAMS ? mem_find_fact(checker, callee) : NULL;
  unsigned bit = 1u << index;
  return fact && (fact->stores & bit) == 0u && (fact->frees & bit) == 0u;
}
