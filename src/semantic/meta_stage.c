#include "meta_stage.h"

#include "../codegen/target.h"
#include "../compiler/compiler_context.h"
#include "../ir/ir_interp.h"
#include "../ir/ir_lowering.h"
#include "../ir/ir_optimize.h"
#include "../ir/ir_rules.h"
#include "../ir/ir_verify.h"
#include "../ir/optimizer/ir_optimize_internal.h"
#include "../lexer/lexer.h"
#include "../parser/parser.h"
#include "import_resolver.h"
#include "monomorphize.h"
#include "rule_reflect.h"
#include "symbol_table.h"
#include "type_checker_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define META_DEFAULT_FUEL 2000000000LL
#define META_MAX_ROUNDS 16

IRFunction *ir_program_find_function(IRProgram *program, const char *name);

typedef struct {
  char **names;
  int *via;
  size_t count;
  size_t capacity;
  int *slots;
  size_t slot_count;
} NameSet;

typedef struct {
  const FunctionDeclaration *generator;
  const char *target;
  const char *name;
} MetaCallDone;

typedef struct {
  ASTNode *program;
  ErrorReporter *reporter;
  const char *root_file;
  const char *source;
  const char *target;
  long long fuel;
  MetaStageReport *report;
  MetaCallDone *calls_done;
  size_t calls_done_count;
} MetaStage;

typedef struct {
  ASTNode *clone;
  ErrorReporter *reporter;
  SymbolTable *symbols;
  TypeChecker *checker;
  IRProgram *ir;
  const char *first_error;
} StageBuild;

static const char *meta_strip_import(const char *name) {
  return rule_reflect_strip_import_prefix(name);
}

static size_t name_hash(const char *text) {
  size_t hash = 14695981039346656037ull;
  for (const char *p = text; *p; p++) {
    hash ^= (unsigned char)*p;
    hash *= 1099511628211ull;
  }
  return hash;
}

static int name_set_find(const NameSet *set, const char *name) {
  if (!set->slot_count) {
    return -1;
  }
  size_t at = name_hash(name) & (set->slot_count - 1);
  while (set->slots[at] >= 0) {
    if (strcmp(set->names[set->slots[at]], name) == 0) {
      return set->slots[at];
    }
    at = (at + 1) & (set->slot_count - 1);
  }
  return -1;
}

static int name_set_grow(NameSet *set) {
  size_t next = set->slot_count ? set->slot_count * 2 : 256;
  int *slots = malloc(next * sizeof(int));
  if (!slots) {
    return 0;
  }
  for (size_t i = 0; i < next; i++) {
    slots[i] = -1;
  }
  for (size_t i = 0; i < set->count; i++) {
    size_t at = name_hash(set->names[i]) & (next - 1);
    while (slots[at] >= 0) {
      at = (at + 1) & (next - 1);
    }
    slots[at] = (int)i;
  }
  free(set->slots);
  set->slots = slots;
  set->slot_count = next;
  return 1;
}

static int name_set_add(NameSet *set, const char *name, int via) {
  if (!name || !*name || name_set_find(set, name) >= 0) {
    return 1;
  }
  if ((set->count + 1) * 2 >= set->slot_count && !name_set_grow(set)) {
    return 0;
  }
  if (set->count == set->capacity) {
    size_t next = set->capacity ? set->capacity * 2 : 128;
    char **names = realloc(set->names, next * sizeof(char *));
    int *vias = realloc(set->via, next * sizeof(int));
    if (!names || !vias) {
      return 0;
    }
    set->names = names;
    set->via = vias;
    set->capacity = next;
  }
  set->names[set->count] = strdup(name);
  set->via[set->count] = via;
  size_t at = name_hash(name) & (set->slot_count - 1);
  while (set->slots[at] >= 0) {
    at = (at + 1) & (set->slot_count - 1);
  }
  set->slots[at] = (int)set->count;
  set->count++;
  return 1;
}

static void name_set_free(NameSet *set) {
  for (size_t i = 0; i < set->count; i++) {
    free(set->names[i]);
  }
  free(set->names);
  free(set->via);
  free(set->slots);
  memset(set, 0, sizeof(*set));
}

static int word_char(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9') || c == '_';
}

static void type_words_add(NameSet *types, const char *text, int via) {
  char word[256];
  size_t length = 0;
  if (!text) {
    return;
  }
  for (const char *p = text;; p++) {
    if (word_char(*p) && length + 1 < sizeof(word)) {
      word[length++] = *p;
      continue;
    }
    if (length) {
      word[length] = '\0';
      name_set_add(types, word, via);
      length = 0;
    }
    if (!*p) {
      break;
    }
  }
}

static void collect_bound_names(const ASTNode *node, NameSet *bound) {
  if (!node) {
    return;
  }
  if (node->data && node->type == AST_VAR_DECLARATION) {
    name_set_add(bound, ((const VarDeclaration *)node->data)->name, -1);
  } else if (node->data && node->type == AST_COMPTIME_FOR) {
    name_set_add(bound, ((const ComptimeForStatement *)node->data)->binding_name,
                 -1);
  } else if (node->data && node->type == AST_LAMBDA_EXPRESSION) {
    const FunctionDeclaration *lambda =
        (const FunctionDeclaration *)node->data;
    for (size_t i = 0; i < lambda->parameter_count; i++) {
      name_set_add(bound, lambda->parameter_names[i], -1);
    }
  } else if (node->data && node->type == AST_MATCH_STATEMENT) {
    const MatchStatement *match = (const MatchStatement *)node->data;
    for (size_t i = 0; i < match->arm_count; i++) {
      name_set_add(bound, match->arms[i].binding_name, -1);
    }
  }
  for (size_t i = 0; i < node->child_count; i++) {
    collect_bound_names(node->children[i], bound);
  }
}

static const char *member_root_name(const ASTNode *node) {
  while (node && node->data) {
    if (node->type == AST_IDENTIFIER) {
      return ((const Identifier *)node->data)->name;
    }
    if (node->type == AST_MEMBER_ACCESS) {
      node = ((const MemberAccess *)node->data)->object;
    } else if (node->type == AST_INDEX_EXPRESSION) {
      node = ((const ArrayIndexExpression *)node->data)->array;
    } else if (node->type == AST_UNARY_EXPRESSION) {
      node = ((const UnaryExpression *)node->data)->operand;
    } else {
      return NULL;
    }
  }
  return NULL;
}

static int name_is_bound(const NameSet *bound, const char *name) {
  return bound && name && name_set_find(bound, name) >= 0;
}

static void collect_free_names(const ASTNode *node, NameSet *names,
                               NameSet *types, int via, const NameSet *bound) {
  if (!node) {
    return;
  }
  switch (node->type) {
  case AST_IDENTIFIER:
    if (node->data &&
        !name_is_bound(bound, ((const Identifier *)node->data)->name)) {
      name_set_add(names, ((const Identifier *)node->data)->name, via);
    }
    break;
  case AST_FUNCTION_CALL:
    if (node->data) {
      name_set_add(names, ((const CallExpression *)node->data)->function_name,
                   via);
    }
    break;
  case AST_MEMBER_ACCESS:
    if (node->data && !name_is_bound(bound, member_root_name(node))) {
      name_set_add(names, ((const MemberAccess *)node->data)->member, via);
    }
    break;
  case AST_VAR_DECLARATION:
    if (node->data) {
      type_words_add(types, ((const VarDeclaration *)node->data)->type_name,
                     via);
    }
    break;
  case AST_CAST_EXPRESSION:
    if (node->data) {
      type_words_add(types, ((const CastExpression *)node->data)->type_name,
                     via);
    }
    break;
  case AST_NEW_EXPRESSION:
    if (node->data) {
      type_words_add(types, ((const NewExpression *)node->data)->type_name,
                     via);
    }
    break;
  default:
    break;
  }
  for (size_t i = 0; i < node->child_count; i++) {
    collect_free_names(node->children[i], names, types, via, bound);
  }
}

static void collect_names(const ASTNode *node, NameSet *names, NameSet *types,
                          int via) {
  collect_free_names(node, names, types, via, NULL);
}

static void collect_function_names(const FunctionDeclaration *fd,
                                   NameSet *names, NameSet *types, int via) {
  type_words_add(types, fd->return_type, via);
  for (size_t i = 0; i < fd->parameter_count; i++) {
    type_words_add(types, fd->parameter_types[i], via);
  }
  NameSet bound = {0};
  for (size_t i = 0; i < fd->parameter_count; i++) {
    name_set_add(&bound, fd->parameter_names[i], -1);
  }
  collect_bound_names(fd->body, &bound);
  collect_free_names(fd->body, names, types, via, &bound);
  name_set_free(&bound);
}

static const FunctionDeclaration *find_function(const Program *program,
                                                const char *name, int role,
                                                const ASTNode **out_decl) {
  for (size_t i = 0; i < program->declaration_count; i++) {
    const ASTNode *decl = program->declarations[i];
    const FunctionDeclaration *fd;
    if (!decl || decl->type != AST_FUNCTION_DECLARATION || !decl->data) {
      continue;
    }
    fd = (const FunctionDeclaration *)decl->data;
    if (fd->name && fd->meta_role == role &&
        strcmp(meta_strip_import(fd->name), name) == 0) {
      if (out_decl) {
        *out_decl = decl;
      }
      return fd;
    }
  }
  return NULL;
}

static const FunctionDeclaration *find_any_metafunction(const Program *program,
                                                        const char *name) {
  const FunctionDeclaration *fd =
      find_function(program, name, META_ROLE_LAYOUT, NULL);
  return fd ? fd : find_function(program, name, META_ROLE_GENERATE, NULL);
}

static void report_at(MetaStage *stage, SourceLocation location,
                      const char *code, const char *message,
                      const char *note) {
  error_reporter_add_error(stage->reporter, ERROR_SEMANTIC, location, message);
  error_reporter_set_last_code(stage->reporter, code);
  if (note) {
    error_reporter_add_note_of_span(stage->reporter,
                                    source_span_from_location(location, 1),
                                    note);
  }
}

static int struct_pending(const StructDeclaration *sd) {
  return sd->meta_decorator_count > 0 && !sd->meta_layout;
}

static int struct_has_layout_decorator(const Program *program,
                                       const StructDeclaration *sd) {
  for (size_t d = 0; d < sd->meta_decorator_count; d++) {
    if (find_function(program, sd->meta_decorators[d].name, META_ROLE_LAYOUT,
                      NULL)) {
      return 1;
    }
  }
  return 0;
}

static int program_has_decorators(const Program *program) {
  for (size_t i = 0; i < program->declaration_count; i++) {
    const ASTNode *decl = program->declarations[i];
    if (!decl || !decl->data) {
      continue;
    }
    if (decl->type == AST_STRUCT_DECLARATION &&
        ((const StructDeclaration *)decl->data)->meta_decorator_count > 0) {
      return 1;
    }
    if (decl->type == AST_FUNCTION_DECLARATION &&
        (((const FunctionDeclaration *)decl->data)->meta_decorator_count > 0 ||
         ((const FunctionDeclaration *)decl->data)->meta_role !=
             META_ROLE_NONE)) {
      return 1;
    }
    if (decl->type == AST_TRAIT_DECLARATION &&
        ((const TraitDeclaration *)decl->data)->meta_decorator_count > 0) {
      return 1;
    }
    if (decl->type == AST_COMPTIME_FOR) {
      const ASTNode *body = ((const ComptimeForStatement *)decl->data)->body;
      if (body && body->data && program_has_decorators((const Program *)body->data)) {
        return 1;
      }
    }
  }
  return 0;
}

static int program_declares_generator_calls(const Program *program) {
  for (size_t i = 0; i < program->declaration_count; i++) {
    const ASTNode *decl = program->declarations[i];
    if (decl && decl->type == AST_FUNCTION_DECLARATION && decl->data &&
        ((const FunctionDeclaration *)decl->data)->meta_role ==
            META_ROLE_GENERATE) {
      return 1;
    }
  }
  return 0;
}

static int check_one_decorator_known(MetaStage *stage, const Program *program,
                                     const MetaDecorator *decorator) {
  char message[400];
  if (find_any_metafunction(program, decorator->name)) {
    return 1;
  }
  if (strcmp(decorator->name, "insn") == 0 ||
      strcmp(decorator->name, "alias") == 0 ||
      strcmp(decorator->name, "device") == 0) {
    return 1;
  }
  snprintf(message, sizeof(message),
           "Unknown decorator after '@': no '@layout' or '@generate' function "
           "is named '%s', and it is not one of 'inline', 'noinline', 'pure', "
           "'noalloc', 'test', 'rule', 'naked', 'interrupt', 'swappable', "
           "'simd', 'parallel', 'numerics', 'unroll', 'insn', 'alias' or "
           "'device'",
           decorator->name);
  report_at(stage, decorator->location, "L0001", message, NULL);
  return 0;
}

static int check_decorators_known(MetaStage *stage, const Program *program) {
  int ok = 1;
  for (size_t i = 0; i < program->declaration_count; i++) {
    const ASTNode *decl = program->declarations[i];
    const MetaDecorator *decorators = NULL;
    size_t count = 0;
    if (!decl || !decl->data) {
      continue;
    }
    if (decl->type == AST_STRUCT_DECLARATION) {
      decorators = ((const StructDeclaration *)decl->data)->meta_decorators;
      count = ((const StructDeclaration *)decl->data)->meta_decorator_count;
    } else if (decl->type == AST_FUNCTION_DECLARATION) {
      decorators = ((const FunctionDeclaration *)decl->data)->meta_decorators;
      count = ((const FunctionDeclaration *)decl->data)->meta_decorator_count;
    } else if (decl->type == AST_TRAIT_DECLARATION) {
      decorators = ((const TraitDeclaration *)decl->data)->meta_decorators;
      count = ((const TraitDeclaration *)decl->data)->meta_decorator_count;
    }
    for (size_t d = 0; d < count; d++) {
      if (!check_one_decorator_known(stage, program, &decorators[d])) {
        ok = 0;
      }
    }
  }
  return ok;
}

static int calls_generator(const Program *program, const ASTNode *node) {
  if (!node) {
    return 0;
  }
  if (node->type == AST_FUNCTION_CALL && node->data) {
    const CallExpression *call = (const CallExpression *)node->data;
    if (call->function_name &&
        find_function(program, call->function_name, META_ROLE_GENERATE, NULL)) {
      return 1;
    }
  }
  for (size_t i = 0; i < node->child_count; i++) {
    if (calls_generator(program, node->children[i])) {
      return 1;
    }
  }
  return 0;
}

static int directive_wants_stage(const Program *program, const ASTNode *directive) {
  const ASTNode *body = ((const ComptimeForStatement *)directive->data)->body;
  const Program *declared = body ? (const Program *)body->data : NULL;
  if (!declared) {
    return 0;
  }
  if (program_has_decorators(declared)) {
    return 1;
  }
  for (size_t i = 0; i < declared->declaration_count; i++) {
    const ASTNode *decl = declared->declarations[i];
    if (decl && decl->type == AST_FUNCTION_DECLARATION && decl->data &&
        calls_generator(program,
                        ((const FunctionDeclaration *)decl->data)->body)) {
      return 1;
    }
    if (decl && decl->type == AST_COMPTIME_FOR &&
        directive_wants_stage(program, decl)) {
      return 1;
    }
  }
  return 0;
}

static void clear_clone_roles(Program *clone);

static int expand_wanted_directives(MetaStage *stage, int *progressed) {
  Program *program = (Program *)stage->program->data;
  int wanted = 0;
  for (size_t i = 0; i < program->declaration_count && !wanted; i++) {
    const ASTNode *decl = program->declarations[i];
    wanted = decl && decl->type == AST_COMPTIME_FOR && decl->data &&
             directive_wants_stage(program, decl);
  }
  if (!wanted) {
    return 1;
  }
  ASTNode *clone = ast_clone_node(stage->program);
  ErrorReporter *reporter = error_reporter_create(stage->root_file, stage->source);
  SymbolTable *symbols = symbol_table_create();
  TypeChecker *checker =
      symbols && reporter
          ? type_checker_create_with_error_reporter(symbols, reporter)
          : NULL;
  if (!clone || !checker) {
    return 0;
  }
  clear_clone_roles((Program *)clone->data);
  checker->defer_unresolved_comptime = 1;
  type_checker_reset_declared_type_templates();
  type_checker_prepare_directives(checker, clone);
  type_checker_reset_declared_type_templates();
  ASTNode **rebuilt = NULL;
  size_t rebuilt_count = 0;
  size_t rebuilt_capacity = 0;
  for (size_t i = 0; i < program->declaration_count; i++) {
    ASTNode *decl = program->declarations[i];
    ASTNode *single[1] = {decl};
    ASTNode **batch = single;
    size_t incoming = 1;
    ASTNode **made = NULL;
    size_t made_count = 0;
    if (decl && decl->type == AST_COMPTIME_FOR && decl->data &&
        directive_wants_stage(program, decl) &&
        type_checker_expand_directive_now(checker, decl, &made, &made_count)) {
      batch = made;
      incoming = made_count;
      *progressed = 1;
    }
    if (rebuilt_count + incoming > rebuilt_capacity) {
      size_t next = (rebuilt_count + incoming) * 2 + 8;
      ASTNode **grown = realloc(rebuilt, next * sizeof(ASTNode *));
      if (!grown) {
        return 0;
      }
      rebuilt = grown;
      rebuilt_capacity = next;
    }
    memcpy(rebuilt + rebuilt_count, batch, incoming * sizeof(ASTNode *));
    rebuilt_count += incoming;
    free(made);
  }
  free(program->declarations);
  program->declarations = rebuilt;
  program->declaration_count = rebuilt_count;
  free(stage->program->children);
  stage->program->children = NULL;
  stage->program->child_count = 0;
  stage->program->child_capacity = 0;
  stage->program->child_capacity_owner = NULL;
  for (size_t i = 0; i < rebuilt_count; i++) {
    ast_add_child(stage->program, rebuilt[i]);
  }
  return 1;
}

static void close_over_functions(const Program *clone, NameSet *names,
                                 NameSet *types) {
  size_t done = 0;
  while (done < names->count) {
    const char *name = names->names[done];
    for (size_t i = 0; i < clone->declaration_count; i++) {
      const ASTNode *decl = clone->declarations[i];
      const FunctionDeclaration *fd;
      if (!decl || decl->type != AST_FUNCTION_DECLARATION || !decl->data) {
        continue;
      }
      fd = (const FunctionDeclaration *)decl->data;
      if (fd->name && strcmp(fd->name, name) == 0) {
        collect_function_names(fd, names, types, (int)done);
      }
    }
    done++;
  }
}

static void prune_clone(Program *clone, const NameSet *keep) {
  size_t kept = 0;
  for (size_t i = 0; i < clone->declaration_count; i++) {
    ASTNode *decl = clone->declarations[i];
    int retain = 1;
    if (decl && decl->type == AST_FUNCTION_DECLARATION && decl->data) {
      FunctionDeclaration *fd = (FunctionDeclaration *)decl->data;
      retain = fd->is_test || fd->is_rule || fd->rewrite_role
                   ? 0
                   : (!fd->body || (fd->name && name_set_find(keep, fd->name) >= 0));
    }
    if (retain) {
      clone->declarations[kept++] = decl;
    }
  }
  clone->declaration_count = kept;
}

static int decl_is_static_assert(const ASTNode *decl) {
  const CallExpression *call = decl->type == AST_FUNCTION_CALL
                                   ? (const CallExpression *)decl->data
                                   : NULL;
  return call && call->function_name &&
         strcmp(call->function_name, "static_assert") == 0;
}

static void clear_clone_roles(Program *clone) {
  size_t kept = 0;
  for (size_t i = 0; i < clone->declaration_count; i++) {
    ASTNode *decl = clone->declarations[i];
    if (!decl ||
        (decl->type != AST_TRAIT_DECLARATION && !decl_is_static_assert(decl))) {
      clone->declarations[kept++] = decl;
    }
  }
  clone->declaration_count = kept;
  for (size_t i = 0; i < clone->declaration_count; i++) {
    ASTNode *decl = clone->declarations[i];
    if (!decl || !decl->data) {
      continue;
    }
    if (decl->type == AST_FUNCTION_DECLARATION) {
      FunctionDeclaration *fd = (FunctionDeclaration *)decl->data;
      fd->meta_role = META_ROLE_NONE;
      fd->meta_decorator_count = 0;
    } else if (decl->type == AST_STRUCT_DECLARATION) {
      ((StructDeclaration *)decl->data)->meta_decorator_count = 0;
    } else if (decl->type == AST_TRAIT_DECLARATION) {
      ((TraitDeclaration *)decl->data)->meta_decorator_count = 0;
    }
  }
}

static int append_parsed(MetaStage *stage, ASTNode *into, const char *text,
                         const char *virtual_file, ASTNode ***out_new,
                         size_t *out_count) {
  Program *program = (Program *)into->data;
  Lexer *lexer = lexer_create(text);
  ErrorReporter *reporter = error_reporter_create(virtual_file, text);
  Parser *parser;
  ASTNode *parsed;
  Program *data;
  const char *previous = mettle_compiler_ctx()->current_filename;
  if (!lexer || !reporter) {
    return 0;
  }
  parser = parser_create_with_error_reporter(lexer, reporter);
  if (!parser) {
    return 0;
  }
  mettle_compiler_ctx_set_current_filename(virtual_file);
  parsed = parser_parse_program(parser);
  mettle_compiler_ctx_set_current_filename(previous);
  if (!parsed || error_reporter_has_errors(reporter) || !parsed->data) {
    if (reporter->count > 0 && reporter->errors[0].message && stage->report) {
      stage->report->pending_error = strdup(reporter->errors[0].message);
    }
    return 0;
  }
  data = (Program *)parsed->data;
  ASTNode **grown =
      realloc(program->declarations, (program->declaration_count +
                                      data->declaration_count + 1) *
                                         sizeof(ASTNode *));
  if (!grown) {
    return 0;
  }
  program->declarations = grown;
  size_t first = program->declaration_count;
  for (size_t i = 0; i < data->declaration_count; i++) {
    program->declarations[program->declaration_count++] = data->declarations[i];
    ast_add_child(into, data->declarations[i]);
  }
  if (out_new) {
    *out_new = program->declarations + first;
  }
  if (out_count) {
    *out_count = data->declaration_count;
  }
  return 1;
}

static int append_generated(MetaStage *stage, const char *text,
                            const char *virtual_file, ASTNode ***out_new,
                            size_t *out_count) {
  Program *program = (Program *)stage->program->data;
  Lexer *lexer = lexer_create(text);
  ErrorReporter *reporter = error_reporter_create(virtual_file, text);
  Parser *parser;
  ASTNode *parsed;
  Program *data;
  const char *previous = mettle_compiler_ctx()->current_filename;
  if (!lexer || !reporter) {
    return 0;
  }
  parser = parser_create_with_error_reporter(lexer, reporter);
  if (!parser) {
    return 0;
  }
  mettle_compiler_ctx_set_current_filename(virtual_file);
  parsed = parser_parse_program(parser);
  mettle_compiler_ctx_set_current_filename(previous);
  if (!parsed || error_reporter_has_errors(reporter) || !parsed->data) {
    if (reporter->count > 0 && reporter->errors[0].message && stage->report) {
      stage->report->pending_error = strdup(reporter->errors[0].message);
    }
    return 0;
  }
  if (!resolve_imports_of_generated(parsed, stage->root_file, stage->reporter)) {
    if (stage->report && stage->reporter->count > 0) {
      stage->report->pending_error =
          strdup(stage->reporter->errors[stage->reporter->count - 1].message);
      stage->reporter->count--;
    }
    return -1;
  }
  mettle_compiler_ctx_set_current_filename(virtual_file);
  int new_generics = 0;
  int monomorphized = monomorphize_generated(parsed, stage->program,
                                             stage->reporter, &new_generics);
  mettle_compiler_ctx_set_current_filename(previous);
  if (!monomorphized) {
    if (stage->report && stage->reporter->count > 0) {
      stage->report->pending_error =
          strdup(stage->reporter->errors[stage->reporter->count - 1].message);
      stage->reporter->count--;
    }
    return -1;
  }
  data = (Program *)parsed->data;
  ASTNode **grown =
      realloc(program->declarations, (program->declaration_count +
                                      data->declaration_count + 1) *
                                         sizeof(ASTNode *));
  if (!grown) {
    return 0;
  }
  program->declarations = grown;
  size_t first = program->declaration_count;
  for (size_t i = 0; i < data->declaration_count; i++) {
    program->declarations[program->declaration_count++] = data->declarations[i];
    ast_add_child(stage->program, data->declarations[i]);
  }
  if (new_generics && !monomorphize_revisit(stage->program, stage->reporter)) {
    return 0;
  }
  if (out_new) {
    *out_new = program->declarations + first;
  }
  if (out_count) {
    *out_count = program->declaration_count - first;
  }
  return 1;
}

static const FunctionDeclaration *library_function(const Program *program,
                                                   const char *name) {
  return find_function(program, name, META_ROLE_NONE, NULL);
}

static char *layout_driver_text(const Program *program,
                                const StructDeclaration *sd, size_t target,
                                char *why, size_t why_size) {
  const FunctionDeclaration *find_type =
      library_function(program, "layout_type");
  const FunctionDeclaration *make_default =
      library_function(program, "layout_default");
  size_t capacity = 4096;
  size_t used = 0;
  char *text;
  if (!find_type || !make_default || find_type->parameter_count != 2 ||
      make_default->parameter_count != 1) {
    snprintf(why, why_size, "a layout decorator needs 'import \"std/layout\";'");
    return NULL;
  }
  text = malloc(capacity);
  if (!text) {
    return NULL;
  }
  used += (size_t)snprintf(
      text + used, capacity - used,
      "fn __meta_layout_%zu(p: %s) -> %s {\n"
      "  var t: %s = %s(p, \"%s\");\n"
      "  var l: %s = %s(t);\n",
      target, find_type->parameter_types[0], make_default->return_type,
      find_type->return_type, find_type->name, meta_strip_import(sd->name),
      make_default->return_type, make_default->name);
  for (size_t d = 0; d < sd->meta_decorator_count; d++) {
    const MetaDecorator *decorator = &sd->meta_decorators[d];
    const FunctionDeclaration *fn =
        find_function(program, decorator->name, META_ROLE_LAYOUT, NULL);
    if (!fn) {
      continue;
    }
    if (used + 1024 > capacity) {
      capacity *= 2;
      char *grown = realloc(text, capacity);
      if (!grown) {
        free(text);
        return NULL;
      }
      text = grown;
    }
    if (fn->parameter_count == 3) {
      used += (size_t)snprintf(text + used, capacity - used,
                               "  var a%zu: string[] = new string[%zu];\n", d,
                               decorator->arg_count);
      for (size_t a = 0; a < decorator->arg_count; a++) {
        used += (size_t)snprintf(text + used, capacity - used,
                                 "  a%zu[%zu] = \"%s\";\n", d, a,
                                 decorator->args[a]);
      }
      used += (size_t)snprintf(text + used, capacity - used,
                               "  l = %s(t, l, a%zu);\n", fn->name, d);
    } else if (fn->parameter_count == 2) {
      if (decorator->arg_count > 0) {
        snprintf(why, why_size,
                 "'%s' takes no arguments: declare a third parameter "
                 "'args: string[]' to read them",
                 decorator->name);
        free(text);
        return NULL;
      }
      used += (size_t)snprintf(text + used, capacity - used,
                               "  l = %s(t, l);\n", fn->name);
    } else {
      snprintf(why, why_size,
               "a @layout function is 'fn %s(t: TypeInfo, l: Layout) -> Layout', "
               "with an optional third parameter 'args: string[]'",
               decorator->name);
      free(text);
      return NULL;
    }
  }
  snprintf(text + used, capacity - used, "  return l;\n}\n");
  return text;
}

static int stage_build(MetaStage *stage, const NameSet *keep, const char *drivers,
                       StageBuild *out) {
  char *lower_error = NULL;
  memset(out, 0, sizeof(*out));
  out->clone = ast_clone_node(stage->program);
  if (!out->clone) {
    return 0;
  }
  Program *clone = (Program *)out->clone->data;
  clear_clone_roles(clone);
  if (keep) {
    prune_clone(clone, keep);
  }
  if (drivers && !append_parsed(stage, out->clone, drivers, "<metafunctions>",
                                NULL, NULL)) {
    return 0;
  }
  out->reporter = error_reporter_create(stage->root_file, stage->source);
  out->symbols = symbol_table_create();
  if (!out->reporter || !out->symbols) {
    return 0;
  }
  out->checker =
      type_checker_create_with_error_reporter(out->symbols, out->reporter);
  if (!out->checker) {
    return 0;
  }
  out->checker->defer_unresolved_comptime = 1;
  stage->report->stage_builds++;
  type_checker_reset_declared_type_templates();
  int checked = type_checker_check_program(out->checker, out->clone);
  type_checker_reset_declared_type_templates();
  if (!checked) {
    out->first_error = out->reporter->count > 0 ? out->reporter->errors[0].message
                       : out->checker->error_message
                           ? out->checker->error_message
                           : "the metaprogram did not type check";
    return 0;
  }
  out->ir = ir_lower_program(out->clone, out->checker, out->symbols,
                             &lower_error, 0, 0);
  if (!out->ir) {
    out->first_error = lower_error ? lower_error : "the metaprogram did not lower";
    return 0;
  }
  return 1;
}

static int read_bytes(IRInterpMachine *machine, unsigned long long address,
                      void *out, size_t size) {
  return ir_interp_read_bytes(machine, address, (unsigned char *)out,
                              (long long)size) == (long long)size;
}

static long long read_i64(IRInterpMachine *machine, unsigned long long address) {
  long long value = 0;
  read_bytes(machine, address, &value, 8);
  return value;
}

static char *read_text(IRInterpMachine *machine, unsigned long long address) {
  unsigned long long chars = ir_interp_read_pointer(machine, address);
  long long length = read_i64(machine, address + 8);
  char *text;
  if (length < 0 || length > (1ll << 30)) {
    return NULL;
  }
  text = malloc((size_t)length + 1);
  if (!text) {
    return NULL;
  }
  if (length > 0 && !read_bytes(machine, chars, text, (size_t)length)) {
    free(text);
    return NULL;
  }
  text[length] = '\0';
  return text;
}

static size_t field_at(const Type *type, const char *name) {
  int index = type_get_field_index(type, name);
  return index >= 0 ? type->field_offsets[index] : 0;
}

static const Type *slice_element(const Type *type, const char *field) {
  int index = type_get_field_index(type, field);
  return index >= 0 && type->field_types[index]
             ? type->field_types[index]->base_type
             : NULL;
}

static TypeMetaLayout *decode_layout(IRInterpMachine *machine,
                                     const Type *layout_type,
                                     unsigned long long address,
                                     const char *written_by) {
  const Type *region_type = slice_element(layout_type, "regions");
  const Type *place_type = slice_element(layout_type, "places");
  TypeMetaLayout *layout = calloc(1, sizeof(TypeMetaLayout));
  if (!layout || !region_type || !place_type) {
    return NULL;
  }
  unsigned long long regions = address + field_at(layout_type, "regions");
  unsigned long long places = address + field_at(layout_type, "places");
  unsigned long long region_data = ir_interp_read_pointer(machine, regions);
  unsigned long long place_data = ir_interp_read_pointer(machine, places);
  layout->region_count = (size_t)read_i64(machine, regions + 8);
  layout->place_count = (size_t)read_i64(machine, places + 8);
  if (layout->region_count > 4096 || layout->place_count > 65536) {
    return NULL;
  }
  layout->regions = calloc(layout->region_count + 1, sizeof(TypeMetaRegion));
  layout->places = calloc(layout->place_count + 1, sizeof(TypeMetaPlace));
  if (!layout->regions || !layout->places) {
    return NULL;
  }
  for (size_t r = 0; r < layout->region_count; r++) {
    unsigned long long at = region_data + r * region_type->size;
    layout->regions[r].stride =
        (size_t)read_i64(machine, at + field_at(region_type, "stride"));
    layout->regions[r].alignment =
        (size_t)read_i64(machine, at + field_at(region_type, "align"));
  }
  for (size_t p = 0; p < layout->place_count; p++) {
    unsigned long long at = place_data + p * place_type->size;
    TypeMetaPlace *place = &layout->places[p];
    place->field = read_text(machine, at + field_at(place_type, "field"));
    place->region =
        (uint32_t)read_i64(machine, at + field_at(place_type, "region"));
    place->offset =
        (size_t)read_i64(machine, at + field_at(place_type, "offset"));
    place->word = (uint32_t)read_i64(machine, at + field_at(place_type, "word"));
    place->bit = (uint32_t)read_i64(machine, at + field_at(place_type, "bit"));
    place->width =
        (uint32_t)read_i64(machine, at + field_at(place_type, "width"));
    place->scale =
        (uint32_t)read_i64(machine, at + field_at(place_type, "scale"));
  }
  char *allocator =
      read_text(machine, address + field_at(layout_type, "allocator"));
  layout->allocator = allocator && *allocator ? allocator : NULL;
  char *releaser =
      read_text(machine, address + field_at(layout_type, "releaser"));
  layout->releaser = releaser && *releaser ? releaser : NULL;
  if (type_get_field_index(layout_type, "refused") >= 0) {
    char *refused =
        read_text(machine, address + field_at(layout_type, "refused"));
    layout->refused = refused && *refused ? refused : NULL;
  }
  layout->written_by = written_by;
  return layout;
}

static void refresh_type(Type *type) {
  if (!type) {
    return;
  }
  if (type->kind == TYPE_ARRAY) {
    refresh_type(type->base_type);
    type_compute_layout(type);
    return;
  }
  if (type->kind != TYPE_STRUCT || type->meta_layout) {
    return;
  }
  for (size_t i = 0; i < type->field_count; i++) {
    refresh_type(type->field_types[i]);
  }
  type_compute_layout(type);
}

static void refresh_stage_types(TypeChecker *checker) {
  for (size_t i = 0; i < checker->type_table_count; i++) {
    refresh_type(checker->type_table[i]);
  }
}

static const char *interp_failure(IRInterpMachine *machine,
                                  IRInterpStatus status) {
  if (status == IR_INTERP_FUEL) {
    return "did not finish within its step budget; --meta-budget=N raises it";
  }
  if (status == IR_INTERP_UNSUPPORTED) {
    return ir_interp_status_detail(machine);
  }
  return ir_interp_status_detail(machine);
}

static int run_driver(MetaStage *stage, StageBuild *build, const char *driver,
                      IRRuleImage *image, IRInterpMachine **out_machine,
                      unsigned long long *out_address, SourceLocation at) {
  char message[800];
  IRFunction *function = ir_program_find_function(build->ir, driver);
  IRInterpMachine *machine = ir_interp_create(build->ir);
  unsigned long long address = 0;
  if (!function || !machine ||
      !ir_rule_image_place(machine, image, &address)) {
    report_at(stage, at, "L0001",
              "the compiler could not prepare the interpreter for this "
              "metafunction",
              NULL);
    return 0;
  }
  IRInterpValue arg;
  IRInterpValue result;
  memset(&arg, 0, sizeof(arg));
  memset(&result, 0, sizeof(result));
  arg.i = (long long)address;
  IRInterpStatus status =
      ir_interp_run(machine, function, &arg, 1, &result, stage->fuel);
  stage->report->steps += stage->fuel - ir_interp_fuel_remaining(machine);
  if (status != IR_INTERP_OK) {
    snprintf(message, sizeof(message), "the metafunction %s",
             interp_failure(machine, status));
    report_at(stage, at, "L0001", message, NULL);
    ir_interp_destroy(machine);
    return 0;
  }
  *out_machine = machine;
  *out_address = (unsigned long long)result.i;
  return 1;
}

typedef struct {
  ASTNode *decl;
  StructDeclaration *sd;
  int done;
} LayoutTarget;

static int holds_target_by_value(const StructDeclaration *holder,
                                 const StructDeclaration *held) {
  size_t length = strlen(held->name);
  for (size_t f = 0; f < holder->field_count; f++) {
    const char *type = holder->field_types[f];
    if (type && strncmp(type, held->name, length) == 0 &&
        (type[length] == '\0' || type[length] == '[')) {
      return 1;
    }
  }
  return 0;
}

static int print_chain(const NameSet *names, const NameSet *types, int entry,
                       char *out, size_t capacity) {
  int at = types->via[entry];
  size_t used = (size_t)snprintf(out, capacity, "%s", types->names[entry]);
  while (at >= 0 && used + 8 < capacity) {
    used += (size_t)snprintf(out + used, capacity - used, " <- %s",
                             meta_strip_import(names->names[at]));
    at = names->via[at];
  }
  return 1;
}

static int run_layouts(MetaStage *stage, LayoutTarget *targets, size_t count,
                       const NameSet *names, const NameSet *types) {
  Program *program = (Program *)stage->program->data;
  char why[800];
  size_t capacity = 4096 + count * 2048;
  char *drivers = malloc(capacity);
  size_t used = 0;
  StageBuild build;
  if (!drivers) {
    return 0;
  }
  drivers[0] = '\0';
  for (size_t i = 0; i < count; i++) {
    int entry = name_set_find(types, targets[i].sd->name);
    if (entry >= 0) {
      char chain[600];
      char message[800];
      print_chain(names, types, entry, chain, sizeof(chain));
      snprintf(message, sizeof(message),
               "A metafunction reaches '%s', whose layout it decides: %s",
               targets[i].sd->name, chain);
      report_at(stage, targets[i].decl->location, "L0006", message,
                "use field names and sizes from the TypeInfo the metafunction "
                "receives");
      free(drivers);
      return 0;
    }
    char *text = layout_driver_text(program, targets[i].sd, i, why, sizeof(why));
    if (!text) {
      report_at(stage, targets[i].decl->location, "L0001", why, NULL);
      free(drivers);
      return 0;
    }
    size_t length = strlen(text);
    if (used + length + 1 > capacity) {
      capacity = (used + length + 1) * 2;
      char *grown = realloc(drivers, capacity);
      if (!grown) {
        free(text);
        return 0;
      }
      drivers = grown;
    }
    memcpy(drivers + used, text, length + 1);
    used += length;
    free(text);
  }
  NameSet keep = {0};
  for (size_t i = 0; i < names->count; i++) {
    name_set_add(&keep, names->names[i], -1);
  }
  char driver_name[64];
  for (size_t i = 0; i < count; i++) {
    snprintf(driver_name, sizeof(driver_name), "__meta_layout_%zu", i);
    name_set_add(&keep, driver_name, -1);
  }
  int built = stage_build(stage, &keep, drivers, &build);
  name_set_free(&keep);
  if (!built) {
    stage->report->stage_builds--;
    const char *pruned_error = build.first_error;
    built = stage_build(stage, NULL, drivers, &build);
    if (!built) {
      free(drivers);
      stage->report->pending_error =
          build.first_error ? build.first_error : pruned_error;
      return 1;
    }
  }
  free(drivers);

  const FunctionDeclaration *make_default =
      library_function(program, "layout_default");
  Type *layout_type =
      type_checker_get_type_by_name(build.checker, make_default->return_type);
  size_t remaining = count;
  while (remaining > 0) {
    size_t progressed = 0;
    for (size_t i = 0; i < count; i++) {
      int waiting = 0;
      if (targets[i].done) {
        continue;
      }
      for (size_t j = 0; j < count && !waiting; j++) {
        if (j != i && !targets[j].done &&
            holds_target_by_value(targets[i].sd, targets[j].sd)) {
          waiting = 1;
        }
      }
      if (waiting) {
        continue;
      }
      IRRuleImage image;
      char *image_error = NULL;
      if (!rule_reflect_build(build.checker, build.clone, stage->root_file,
                              stage->target, NULL, &image, &image_error)) {
        report_at(stage, targets[i].decl->location, "L0001",
                  image_error ? image_error
                              : "could not reflect the program for this layout",
                  NULL);
        return 0;
      }
      IRInterpMachine *machine = NULL;
      unsigned long long address = 0;
      snprintf(driver_name, sizeof(driver_name), "__meta_layout_%zu", i);
      if (!run_driver(stage, &build, driver_name, &image, &machine, &address,
                      targets[i].decl->location)) {
        return 0;
      }
      char *written_by = strdup(targets[i].sd->meta_decorators[0].name);
      TypeMetaLayout *layout =
          decode_layout(machine, layout_type, address, written_by);
      ir_interp_destroy(machine);
      ir_rule_image_free(&image);
      if (!layout) {
        report_at(stage, targets[i].decl->location, "L0001",
                  "the layout function returned a Layout the compiler could "
                  "not read",
                  NULL);
        return 0;
      }
      Type *stage_type =
          type_checker_get_type_by_name(build.checker, targets[i].sd->name);
      if (!type_apply_meta_layout(stage_type, layout, why, sizeof(why))) {
        char message[900];
        snprintf(message, sizeof(message), "Layout from '@%s' on '%s' fails: %s",
                 written_by, targets[i].sd->name, why);
        report_at(stage, targets[i].decl->location, "L0002", message, NULL);
        return 0;
      }
      refresh_stage_types(build.checker);
      targets[i].sd->meta_layout = layout;
      targets[i].done = 1;
      stage->report->layouts++;
      remaining--;
      progressed++;
    }
    if (!progressed) {
      report_at(stage, targets[0].decl->location, "L0006",
                "These layouts wait on each other by value", NULL);
      return 0;
    }
  }
  return 1;
}

typedef enum {
  GEN_ON_FUNCTION,
  GEN_ON_STRUCT,
  GEN_ON_TRAIT,
  GEN_AT_CALL
} GeneratorSite;

typedef struct {
  GeneratorSite site;
  ASTNode *decl;
  ASTNode *call;
  const MetaDecorator *decorator;
  const FunctionDeclaration *generator;
  const char *generator_name;
  const char *target;
  char *inner_name;
  const char *reuse_name;
} GenWork;

typedef struct {
  GenWork *items;
  size_t count;
} GenList;

static int gen_list_add(GenList *list, GenWork work) {
  GenWork *grown = realloc(list->items, (list->count + 1) * sizeof(GenWork));
  if (!grown) {
    return 0;
  }
  list->items = grown;
  list->items[list->count++] = work;
  return 1;
}

static const FunctionDeclaration *generator_named(const Program *program,
                                                  const char *name) {
  return find_function(program, name, META_ROLE_GENERATE, NULL);
}

static void collect_generator_calls(MetaStage *stage, ASTNode *node, GenList *list) {
  Program *program = (Program *)stage->program->data;
  if (!node) {
    return;
  }
  if (node->type == AST_FUNCTION_CALL && node->data) {
    CallExpression *call = (CallExpression *)node->data;
    const FunctionDeclaration *generator =
        call->function_name ? generator_named(program, call->function_name)
                            : NULL;
    if (generator && call->argument_count >= 1 &&
        call->arguments[0]->type == AST_IDENTIFIER &&
        call->arguments[0]->data) {
      GenWork work;
      memset(&work, 0, sizeof(work));
      work.site = GEN_AT_CALL;
      work.call = node;
      work.generator = generator;
      work.generator_name = call->function_name;
      work.target = ((Identifier *)call->arguments[0]->data)->name;
      gen_list_add(list, work);
      return;
    }
  }
  for (size_t i = 0; i < node->child_count; i++) {
    collect_generator_calls(stage, node->children[i], list);
  }
}

static char *unused_inner_name(const Program *program, const char *name) {
  size_t length = strlen(name) + 32;
  char *inner = malloc(length);
  int suffix = 0;
  if (!inner) {
    return NULL;
  }
  snprintf(inner, length, "%s__inner", name);
  while (find_function(program, inner, META_ROLE_NONE, NULL)) {
    suffix++;
    snprintf(inner, length, "%s__inner%d", name, suffix);
  }
  return inner;
}

static int collect_generators(MetaStage *stage, GenList *list) {
  Program *program = (Program *)stage->program->data;
  for (size_t i = 0; i < program->declaration_count; i++) {
    ASTNode *decl = program->declarations[i];
    if (!decl || !decl->data) {
      continue;
    }
    if (decl->type == AST_FUNCTION_DECLARATION) {
      FunctionDeclaration *fd = (FunctionDeclaration *)decl->data;
      if (fd->meta_decorator_count > 0) {
        const MetaDecorator *last =
            &fd->meta_decorators[fd->meta_decorator_count - 1];
        const FunctionDeclaration *generator =
            generator_named(program, last->name);
        if (!generator && find_function(program, last->name, META_ROLE_LAYOUT,
                                        NULL)) {
          char message[300];
          snprintf(message, sizeof(message),
                   "'@%s' is a layout function, and it decorates the function "
                   "'%s'",
                   last->name, fd->name);
          report_at(stage, last->location, "L0001", message, NULL);
          return 0;
        }
        if (generator) {
          GenWork work;
          memset(&work, 0, sizeof(work));
          work.site = GEN_ON_FUNCTION;
          work.decl = decl;
          work.decorator = last;
          work.generator = generator;
          work.generator_name = last->name;
          work.target = fd->name;
          work.inner_name = unused_inner_name(program, fd->name);
          if (!gen_list_add(list, work)) {
            return 0;
          }
        }
      }
      if (!fd->meta_role) {
        collect_generator_calls(stage, fd->body, list);
      }
    } else if (decl->type == AST_TRAIT_DECLARATION) {
      TraitDeclaration *td = (TraitDeclaration *)decl->data;
      for (size_t d = 0; d < td->meta_decorator_count; d++) {
        const FunctionDeclaration *generator =
            generator_named(program, td->meta_decorators[d].name);
        if (!generator && find_function(program, td->meta_decorators[d].name,
                                        META_ROLE_LAYOUT, NULL)) {
          char message[300];
          snprintf(message, sizeof(message),
                   "'@%s' is a layout function, and it decorates the trait '%s'",
                   td->meta_decorators[d].name, td->name);
          report_at(stage, td->meta_decorators[d].location, "L0001", message,
                    NULL);
          return 0;
        }
        if (!generator) {
          continue;
        }
        GenWork work;
        memset(&work, 0, sizeof(work));
        work.site = GEN_ON_TRAIT;
        work.decl = decl;
        work.decorator = &td->meta_decorators[d];
        work.generator = generator;
        work.generator_name = td->meta_decorators[d].name;
        work.target = td->name;
        if (!gen_list_add(list, work)) {
          return 0;
        }
      }
    } else if (decl->type == AST_STRUCT_DECLARATION) {
      StructDeclaration *sd = (StructDeclaration *)decl->data;
      for (size_t d = 0; d < sd->meta_decorator_count; d++) {
        const FunctionDeclaration *generator =
            generator_named(program, sd->meta_decorators[d].name);
        if (generator) {
          GenWork work;
          memset(&work, 0, sizeof(work));
          work.site = GEN_ON_STRUCT;
          work.decl = decl;
          work.decorator = &sd->meta_decorators[d];
          work.generator = generator;
          work.generator_name = sd->meta_decorators[d].name;
          work.target = sd->name;
          if (!gen_list_add(list, work)) {
            return 0;
          }
        }
      }
    }
  }
  return 1;
}

static void text_append(char **text, size_t *used, size_t *capacity,
                        const char *more) {
  size_t length = strlen(more);
  if (*used + length + 1 > *capacity) {
    size_t next = (*used + length + 1) * 2;
    char *grown = realloc(*text, next);
    if (!grown) {
      return;
    }
    *text = grown;
    *capacity = next;
  }
  memcpy(*text + *used, more, length + 1);
  *used += length;
}

static char *generator_driver_text(const Program *program, const GenList *list) {
  char *text = NULL;
  size_t used = 0;
  size_t capacity = 0;
  char line[1024];
  text_append(&text, &used, &capacity, "");
  for (size_t i = 0; i < list->count; i++) {
    const GenWork *work = &list->items[i];
    const FunctionDeclaration *g = work->generator;
    const char *parameter = g->parameter_count > 0 ? g->parameter_types[0] : "";
    if (strcmp(parameter, "FunctionInfo") == 0) {
      snprintf(line, sizeof(line),
               "fn __meta_gen_%zu(f: FunctionInfo) -> Generated {\n", i);
      text_append(&text, &used, &capacity, line);
    } else if (strcmp(parameter, "TypeInfo") == 0) {
      const FunctionDeclaration *find = library_function(program, "layout_type");
      snprintf(line, sizeof(line),
               "fn __meta_gen_%zu(p: Program) -> Generated {\n"
               "  var f: TypeInfo = %s(p, \"%s\");\n",
               i, find ? find->name : "layout_type", work->target);
      text_append(&text, &used, &capacity, line);
    } else if (strcmp(parameter, "TraitInfo") == 0 && work->site == GEN_ON_TRAIT) {
      const TraitDeclaration *td = (const TraitDeclaration *)work->decl->data;
      snprintf(line, sizeof(line),
               "fn __meta_gen_%zu(p: Program) -> Generated {\n"
               "  var f: TraitInfo;\n  f.name = \"%s\";\n"
               "  f.implementors = new string[%zu];\n"
               "  f.methods = new MethodInfo[%zu];\n",
               i, td->name, td->implementor_count, td->method_count);
      text_append(&text, &used, &capacity, line);
      for (size_t k = 0; k < td->implementor_count; k++) {
        snprintf(line, sizeof(line), "  f.implementors[%zu] = \"%s\";\n", k,
                 td->implementors[k]);
        text_append(&text, &used, &capacity, line);
      }
      for (size_t m = 0; m < td->method_count; m++) {
        const FunctionDeclaration *method =
            (const FunctionDeclaration *)td->methods[m]->data;
        snprintf(line, sizeof(line),
                 "  f.methods[%zu].name = \"%s\";\n"
                 "  f.methods[%zu].return_type = \"%s\";\n"
                 "  f.methods[%zu].param_names = new string[%zu];\n"
                 "  f.methods[%zu].param_types = new string[%zu];\n",
                 m, method->name, m,
                 method->return_type ? method->return_type : "void", m,
                 method->parameter_count, m, method->parameter_count);
        text_append(&text, &used, &capacity, line);
        for (size_t a = 0; a < method->parameter_count; a++) {
          snprintf(line, sizeof(line),
                   "  f.methods[%zu].param_names[%zu] = \"%s\";\n"
                   "  f.methods[%zu].param_types[%zu] = \"%s\";\n",
                   m, a, method->parameter_names[a], m, a,
                   method->parameter_types[a]);
          text_append(&text, &used, &capacity, line);
        }
      }
    } else {
      return NULL;
    }
    size_t arg_count = work->decorator ? work->decorator->arg_count : 0;
    if (g->parameter_count == 2) {
      snprintf(line, sizeof(line), "  var a: string[] = new string[%zu];\n",
               arg_count);
      text_append(&text, &used, &capacity, line);
      for (size_t a = 0; a < arg_count; a++) {
        snprintf(line, sizeof(line), "  a[%zu] = \"%s\";\n", a,
                 work->decorator->args[a]);
        text_append(&text, &used, &capacity, line);
      }
      snprintf(line, sizeof(line), "  return %s(f, a);\n}\n", g->name);
    } else {
      snprintf(line, sizeof(line), "  return %s(f);\n}\n", g->name);
    }
    text_append(&text, &used, &capacity, line);
  }
  return text;
}

static int apply_generated(MetaStage *stage, GenWork *work, const char *text,
                           const char *name) {
  Program *program = (Program *)stage->program->data;
  char note[300];
  char file[300];
  snprintf(note, sizeof(note), "@%s on %s", work->generator_name, work->target);
  snprintf(file, sizeof(file), "<generated by @%s on %s>", work->generator_name,
           work->target);
  char *kept_note = strdup(note);
  char *kept_file = strdup(file);
  char *kept_text = strdup(text);
  ASTNode **added = NULL;
  size_t added_count = 0;
  const FunctionDeclaration *existing_inner = NULL;
  (void)existing_inner;
  if (work->site == GEN_ON_FUNCTION) {
    FunctionDeclaration *fd = (FunctionDeclaration *)work->decl->data;
    fd->name = work->inner_name;
  }
  error_reporter_register_source(stage->reporter, kept_file, kept_text);
  int appended = append_generated(stage, kept_text, kept_file, &added, &added_count);
  if (appended != 1) {
    char message[900];
    snprintf(message, sizeof(message), "'@%s' wrote source that %s: %s",
             work->generator_name,
             appended == 0 ? "does not parse" : "did not resolve",
             stage->report->pending_error ? stage->report->pending_error : "?");
    stage->report->pending_error = NULL;
    SourceLocation at = work->decl ? work->decl->location : work->call->location;
    report_at(stage, at, "L0001", message, kept_text);
    return 0;
  }
  program = (Program *)stage->program->data;
  int states_a_relation = 0;
  for (size_t i = 0; i < added_count; i++) {
    ASTNode *decl = added[i];
    if (decl->type == AST_FUNCTION_DECLARATION && decl->data &&
        decl->location.filename &&
        strcmp(decl->location.filename, kept_file) == 0) {
      FunctionDeclaration *fd = (FunctionDeclaration *)decl->data;
      fd->generated_by = kept_note;
      if (fd->is_rule) {
        states_a_relation = 1;
      }
    }
  }
  if (!states_a_relation) {
    SourceLocation at = work->decl ? work->decl->location : work->call->location;
    char message[300];
    snprintf(message, sizeof(message),
             "'@%s' wrote code and no @rule that checks it, so nothing checks "
             "the output",
             work->generator_name);
    error_reporter_add_warning(stage->reporter, ERROR_SEMANTIC, at, message);
    error_reporter_set_last_code(stage->reporter, "L0005");
  }
  if (work->site == GEN_ON_FUNCTION) {
    FunctionDeclaration *inner = (FunctionDeclaration *)work->decl->data;
    MetaDecorator *remaining = inner->meta_decorators;
    size_t remaining_count = inner->meta_decorator_count - 1;
    inner->meta_decorator_count = 0;
    for (size_t i = 0; i < added_count; i++) {
      ASTNode *decl = added[i];
      if (decl->type != AST_FUNCTION_DECLARATION || !decl->data) {
        continue;
      }
      FunctionDeclaration *fd = (FunctionDeclaration *)decl->data;
      if (strcmp(fd->name, work->target) == 0) {
        fd->is_exported = inner->is_exported;
        fd->meta_decorators = remaining;
        fd->meta_decorator_count = remaining_count;
      }
    }
  } else if (work->site == GEN_ON_STRUCT) {
    StructDeclaration *sd = (StructDeclaration *)work->decl->data;
    size_t kept = 0;
    for (size_t d = 0; d < sd->meta_decorator_count; d++) {
      if (&sd->meta_decorators[d] != work->decorator) {
        sd->meta_decorators[kept++] = sd->meta_decorators[d];
      }
    }
    sd->meta_decorator_count = kept;
  } else if (work->site == GEN_ON_TRAIT) {
    TraitDeclaration *td = (TraitDeclaration *)work->decl->data;
    size_t kept = 0;
    for (size_t d = 0; d < td->meta_decorator_count; d++) {
      if (&td->meta_decorators[d] != work->decorator) {
        td->meta_decorators[kept++] = td->meta_decorators[d];
      }
    }
    td->meta_decorator_count = kept;
    if (kept == 0) {
      size_t write = 0;
      for (size_t i = 0; i < program->declaration_count; i++) {
        if (program->declarations[i] != work->decl) {
          program->declarations[write++] = program->declarations[i];
        }
      }
      program->declaration_count = write;
    }
  } else if (work->site == GEN_AT_CALL) {
    ASTNode *call = work->call;
    ASTNode *replacement =
        ast_create_identifier(name && *name ? name : work->target, call->location);
    if (!replacement) {
      return 0;
    }
    call->type = replacement->type;
    call->data = replacement->data;
    call->child_count = 0;
  }
  stage->report->generators++;
  stage->report->generated_bytes += strlen(text);
  return 1;
}

static int build_for_generators(MetaStage *stage, const GenList *list,
                                StageBuild *build, const char **why) {
  Program *program = (Program *)stage->program->data;
  NameSet names = {0};
  NameSet types = {0};
  for (size_t i = 0; i < list->count; i++) {
    name_set_add(&names, list->items[i].generator->name, -1);
    name_set_add(&names, list->items[i].target, -1);
  }
  const FunctionDeclaration *helper = library_function(program, "layout_type");
  if (helper) {
    name_set_add(&names, helper->name, -1);
  }
  close_over_functions(program, &names, &types);
  for (size_t i = 0; i < program->declaration_count; i++) {
    const ASTNode *decl = program->declarations[i];
    if (!decl || decl->type == AST_FUNCTION_DECLARATION) {
      continue;
    }
    collect_names(decl, &names, &types, -1);
  }
  close_over_functions(program, &names, &types);
  char *drivers = generator_driver_text(program, list);
  if (!drivers) {
    report_at(stage, list->items[0].generator ? stage->program->location
                                              : stage->program->location,
              "L0001",
              "A @generate function takes a FunctionInfo or a TypeInfo, and "
              "optionally 'args: string[]'",
              NULL);
    return 0;
  }
  int built = stage_build(stage, &names, drivers, build);
  if (!built) {
    stage->report->stage_builds--;
    const char *pruned_error = build->first_error;
    built = stage_build(stage, NULL, drivers, build);
    if (!built) {
      *why = build->first_error ? build->first_error : pruned_error;
    }
  }
  free(drivers);
  name_set_free(&names);
  name_set_free(&types);
  return built;
}

static int build_optimized(MetaStage *stage, const GenList *list,
                           StageBuild *out) {
  Program *program = (Program *)stage->program->data;
  NameSet names = {0};
  NameSet types = {0};
  for (size_t i = 0; i < list->count; i++) {
    if (list->items[i].generator->meta_optimized) {
      name_set_add(&names, list->items[i].target, -1);
    }
  }
  close_over_functions(program, &names, &types);
  int built = stage_build(stage, &names, NULL, out);
  if (!built) {
    stage->report->stage_builds--;
    built = stage_build(stage, NULL, NULL, out);
  }
  name_set_free(&names);
  name_set_free(&types);
  if (!built) {
    return 0;
  }
  IROptimizeOptions options;
  memset(&options, 0, sizeof(options));
  int verifying = ir_verify_enabled();
  ir_verify_set_enabled(0);
  int optimized = ir_optimize_program(out->ir, &options);
  ir_verify_set_enabled(verifying);
  return optimized;
}

static int run_generator_list(MetaStage *stage, GenList *list,
                              StageBuild *build_in) {
  StageBuild build = *build_in;
  StageBuild optimized;
  int have_optimized = 0;
  for (size_t i = 0; i < list->count; i++) {
    GenWork *work = &list->items[i];
    char driver[64];
    IRRuleImage image;
    char *image_error = NULL;
    IRInterpMachine *machine = NULL;
    unsigned long long address = 0;
    SourceLocation at = work->decl ? work->decl->location : work->call->location;
    int reads_function =
        strcmp(work->generator->parameter_types[0], "FunctionInfo") == 0;
    StageBuild *read_from = &build;
    if (reads_function && work->generator->meta_optimized) {
      if (!have_optimized) {
        if (!build_optimized(stage, list, &optimized)) {
          report_at(stage, at, "L0001",
                    "the optimizer could not run for a generator that reads "
                    "optimized code",
                    NULL);
          return 0;
        }
        have_optimized = 1;
      }
      read_from = &optimized;
    }
    int imaged =
        reads_function
            ? rule_reflect_build_function(read_from->checker, read_from->ir,
                                          work->target, work->inner_name, &image,
                                          &image_error)
            : rule_reflect_build(build.checker, build.clone, stage->root_file,
                                 stage->target, NULL, &image, &image_error);
    if (!imaged) {
      report_at(stage, at, "L0001",
                image_error ? image_error : "could not reflect the target",
                NULL);
      return 0;
    }
    snprintf(driver, sizeof(driver), "__meta_gen_%zu", i);
    if (!run_driver(stage, &build, driver, &image, &machine, &address, at)) {
      return 0;
    }
    Type *generated_type =
        type_checker_get_type_by_name(build.checker, "Generated");
    if (!generated_type) {
      report_at(stage, at, "L0001", "a generator needs 'import \"std/meta\";'",
                NULL);
      return 0;
    }
    char *refused =
        read_text(machine, address + field_at(generated_type, "refused"));
    char *text = read_text(machine, address + field_at(generated_type, "text"));
    char *name = read_text(machine, address + field_at(generated_type, "name"));
    ir_interp_destroy(machine);
    ir_rule_image_free(&image);
    if (refused && *refused) {
      report_at(stage, at, "L0001", refused, NULL);
      return 0;
    }
    if (!text) {
      report_at(stage, at, "L0001",
                "the generator returned text the compiler could not read",
                NULL);
      return 0;
    }
    int reused = 0;
    if (work->site == GEN_AT_CALL) {
      for (size_t earlier = 0; earlier < stage->calls_done_count; earlier++) {
        MetaCallDone *other = &stage->calls_done[earlier];
        if (other->generator == work->generator &&
            strcmp(other->target, work->target) == 0) {
          ASTNode *replacement =
              ast_create_identifier(other->name, work->call->location);
          work->call->type = replacement->type;
          work->call->data = replacement->data;
          work->call->child_count = 0;
          reused = 1;
          break;
        }
      }
      if (!reused) {
        MetaCallDone *grown =
            realloc(stage->calls_done,
                    (stage->calls_done_count + 1) * sizeof(MetaCallDone));
        if (!grown) {
          return 0;
        }
        stage->calls_done = grown;
        stage->calls_done[stage->calls_done_count].generator = work->generator;
        stage->calls_done[stage->calls_done_count].target = work->target;
        stage->calls_done[stage->calls_done_count].name =
            name && *name ? name : work->target;
        stage->calls_done_count++;
      }
    }
    if (!reused && !apply_generated(stage, work, text, name)) {
      return 0;
    }
  }
  return 1;
}

static int run_generators(MetaStage *stage, GenList *list, int *ran) {
  StageBuild build;
  const char *first_error = NULL;
  const char *why = NULL;
  if (build_for_generators(stage, list, &build, &why)) {
    *ran = 1;
    return run_generator_list(stage, list, &build);
  }
  first_error = why;
  for (size_t i = 0; i < list->count; i++) {
    GenList one = {&list->items[i], 1};
    why = NULL;
    if (build_for_generators(stage, &one, &build, &why)) {
      *ran = 1;
      if (!run_generator_list(stage, &one, &build)) {
        return 0;
      }
    } else if (!first_error) {
      first_error = why;
    }
  }
  if (!*ran) {
    stage->report->pending_error = first_error;
  }
  return 1;
}

static void direct_generated_calls(const Program *program, ASTNode *node) {
  if (!node) {
    return;
  }
  if (node->type == AST_FUNC_PTR_CALL && node->data) {
    FuncPtrCall *call = (FuncPtrCall *)node->data;
    if (call->function && call->function->type == AST_IDENTIFIER &&
        call->function->data) {
      const char *name = ((Identifier *)call->function->data)->name;
      const FunctionDeclaration *target =
          find_function(program, name, META_ROLE_NONE, NULL);
      if (target && target->generated_by) {
        ASTNode *direct = ast_create_call_expression(
            name, call->arguments, call->argument_count, node->location);
        if (direct) {
          node->type = direct->type;
          node->data = direct->data;
          node->children = direct->children;
          node->child_count = direct->child_count;
        }
      }
    }
  }
  for (size_t i = 0; i < node->child_count; i++) {
    direct_generated_calls(program, node->children[i]);
  }
}

static int generator_round(MetaStage *stage, int *progressed) {
  GenList list = {0};
  if (!collect_generators(stage, &list)) {
    return 0;
  }
  if (list.count == 0) {
    return 1;
  }
  int ok = run_generators(stage, &list, progressed);
  free(list.items);
  if (ok && !stage->report->pending_error) {
    Program *program = (Program *)stage->program->data;
    for (size_t i = 0; i < program->declaration_count; i++) {
      ASTNode *decl = program->declarations[i];
      if (decl && decl->type == AST_FUNCTION_DECLARATION && decl->data) {
        direct_generated_calls(program,
                               ((FunctionDeclaration *)decl->data)->body);
      }
    }
  }
  return ok;
}

static int stage_round(MetaStage *stage) {
  Program *program = (Program *)stage->program->data;
  LayoutTarget *targets = NULL;
  size_t target_count = 0;
  NameSet names = {0};
  NameSet types = {0};
  int ok = 1;
  for (size_t i = 0; i < program->declaration_count; i++) {
    ASTNode *decl = program->declarations[i];
    if (!decl || decl->type != AST_STRUCT_DECLARATION || !decl->data) {
      continue;
    }
    StructDeclaration *sd = (StructDeclaration *)decl->data;
    if (!struct_pending(sd) || !struct_has_layout_decorator(program, sd)) {
      continue;
    }
    LayoutTarget *grown =
        realloc(targets, (target_count + 1) * sizeof(LayoutTarget));
    if (!grown) {
      return 0;
    }
    targets = grown;
    targets[target_count].decl = decl;
    targets[target_count].sd = sd;
    targets[target_count].done = 0;
    target_count++;
    for (size_t d = 0; d < sd->meta_decorator_count; d++) {
      const FunctionDeclaration *fn = find_function(
          program, sd->meta_decorators[d].name, META_ROLE_LAYOUT, NULL);
      if (fn) {
        name_set_add(&names, fn->name, -1);
      }
    }
  }
  if (target_count == 0) {
    free(targets);
    return 1;
  }
  const FunctionDeclaration *helper = library_function(program, "layout_type");
  if (helper) {
    name_set_add(&names, helper->name, -1);
  }
  helper = library_function(program, "layout_default");
  if (helper) {
    name_set_add(&names, helper->name, -1);
  }
  close_over_functions(program, &names, &types);
  NameSet ambient = {0};
  for (size_t i = 0; i < program->declaration_count; i++) {
    const ASTNode *decl = program->declarations[i];
    if (!decl || decl->type == AST_FUNCTION_DECLARATION) {
      continue;
    }
    collect_names(decl, &names, &ambient, -1);
    if (decl->type == AST_STRUCT_DECLARATION && decl->data) {
      const StructDeclaration *sd = (const StructDeclaration *)decl->data;
      for (size_t m = 0; m < sd->method_count; m++) {
        collect_names(sd->methods[m], &names, &ambient, -1);
      }
    }
  }
  close_over_functions(program, &names, &ambient);
  ok = run_layouts(stage, targets, target_count, &names, &types);
  name_set_free(&names);
  name_set_free(&types);
  name_set_free(&ambient);
  if (ok && !stage->report->pending_error) {
    int rerun = 0;
    for (size_t t = 0; t < target_count; t++) {
      StructDeclaration *sd = targets[t].sd;
      if (!sd->meta_layout) {
        continue;
      }
      if (sd->meta_layout->region_count <= 1) {
        if (sd->meta_ref_hint) {
          report_at(stage, targets[t].decl->location, "L0002",
                    "This layout keeps its fields in separate regions when "
                    "pointers to the struct are thin, and in one region when "
                    "they are references",
                    NULL);
          free(targets);
          return 0;
        }
        continue;
      }
      if (sd->meta_ref_hint) {
        continue;
      }
      sd->meta_ref_hint = 1;
      for (size_t i = 0; i < program->declaration_count && !rerun; i++) {
        const ASTNode *decl = program->declarations[i];
        if (!decl || decl->type != AST_STRUCT_DECLARATION || !decl->data) {
          continue;
        }
        const StructDeclaration *holder = (const StructDeclaration *)decl->data;
        size_t length = strlen(sd->name);
        for (size_t f = 0; f < holder->field_count && !rerun; f++) {
          const char *type = holder->field_types[f];
          rerun = type && strncmp(type, sd->name, length) == 0 &&
                  type[length] == '*';
        }
      }
    }
    if (rerun) {
      for (size_t t = 0; t < target_count; t++) {
        targets[t].sd->meta_layout = NULL;
        stage->report->layouts--;
      }
      free(targets);
      return stage_round(stage);
    }
  }
  free(targets);
  return ok;
}

typedef struct {
  const char *name;
  char driver[96];
  StageBuild *build;
} LatePass;

static MetaStage g_late;
static StageBuild g_late_build;
static LatePass *g_late_passes = NULL;
static size_t g_late_pass_count = 0;
static IRLibraryPass *g_late_table = NULL;
static StageBuild g_builtin_build;
static int g_builtin_state = 0;
static LatePass g_builtin_pass;

static IROperand late_read_operand(IRInterpMachine *machine, const Type *t,
                                   unsigned long long at) {
  long long kind = read_i64(machine, at + field_at(t, "kind"));
  char *name = read_text(machine, at + field_at(t, "name"));
  long long int_value = read_i64(machine, at + field_at(t, "int_value"));
  double float_value = 0.0;
  read_bytes(machine, at + field_at(t, "float_value"), &float_value, 8);
  long long float_bits = read_i64(machine, at + field_at(t, "float_bits"));
  IROperand out = ir_operand_none();
  switch (kind) {
  case IR_OPERAND_TEMP:
    out = ir_operand_temp(name);
    break;
  case IR_OPERAND_SYMBOL:
    out = ir_operand_symbol(name);
    break;
  case IR_OPERAND_INT:
    out = ir_operand_int(int_value);
    break;
  case IR_OPERAND_FLOAT:
    out = ir_operand_float_sized(float_value, (int)float_bits);
    break;
  case IR_OPERAND_STRING:
    out = ir_operand_string(name ? name : "");
    break;
  case IR_OPERAND_LABEL:
    out = ir_operand_label(name);
    break;
  default:
    break;
  }
  free(name);
  return out;
}

static int late_opcode_named(const char *name, IROpcode *out) {
  for (int op = 0; op < IR_OP_KIND_COUNT; op++) {
    const char *known = ir_opcode_name((IROpcode)op);
    if (known && name && strcmp(known, name) == 0) {
      *out = (IROpcode)op;
      return 1;
    }
  }
  return 0;
}

static int late_same_instruction(const IRInstruction *a, const IRInstruction *b) {
  if (a->op != b->op || a->is_float != b->is_float ||
      a->float_bits != b->float_bits || a->is_unsigned != b->is_unsigned ||
      a->is_volatile != b->is_volatile || a->alias_class != b->alias_class ||
      a->argument_count != b->argument_count ||
      !ir_operand_same(&a->dest, &b->dest) || !ir_operand_same(&a->lhs, &b->lhs) ||
      !ir_operand_same(&a->rhs, &b->rhs)) {
    return 0;
  }
  if ((a->text == NULL) != (b->text == NULL) ||
      (a->text && strcmp(a->text, b->text) != 0)) {
    return 0;
  }
  for (size_t i = 0; i < a->argument_count; i++) {
    if (!ir_operand_same(&a->arguments[i], &b->arguments[i])) {
      return 0;
    }
  }
  return 1;
}

static void late_copy_kept_fields(IRInstruction *to, const IRInstruction *from) {
  to->uniform_branch = from->uniform_branch;
  to->uniform_value = from->uniform_value;
  to->uniform_mark = from->uniform_mark;
  to->role_first = from->role_first;
  to->role_size = from->role_size;
  to->role_instances = from->role_instances;
  to->role_id = from->role_id;
  to->divergent_call = from->divergent_call;
  to->gpu_launch_indirect = from->gpu_launch_indirect;
  to->column_base = from->column_base;
  to->expansion_note = from->expansion_note;
  to->effect_signature = from->effect_signature;
}

static void late_error(const IRFunction *function, const char *format,
                       const char *a, const char *b) {
  const char *file =
      function->location.filename ? function->location.filename : "?";
  fprintf(stderr, "%s:%zu:%zu: error[L0007]: ", file,
          (size_t)function->location.line, (size_t)function->location.column);
  fprintf(stderr, format, a, b);
  fputc('\n', stderr);
  ir_optimize_note_user_error();
}

static int late_load_source_laid_out(StageBuild *build, const char *text,
                                     const char *virtual_file) {
  char *lower_error = NULL;
  memset(build, 0, sizeof(*build));
  Lexer *lexer = lexer_create(text);
  ErrorReporter *reporter = error_reporter_create(virtual_file, text);
  Parser *parser =
      lexer && reporter ? parser_create_with_error_reporter(lexer, reporter) : NULL;
  ASTNode *parsed = parser ? parser_parse_program(parser) : NULL;
  if (!parsed || error_reporter_has_errors(reporter) ||
      !resolve_imports_isolated(parsed, g_late.root_file, reporter) ||
      !monomorphize_program(parsed, reporter)) {
    return 0;
  }
  clear_clone_roles((Program *)parsed->data);
  build->clone = parsed;
  build->reporter = reporter;
  build->symbols = symbol_table_create();
  build->checker = build->symbols ? type_checker_create_with_error_reporter(
                                        build->symbols, reporter)
                                  : NULL;
  if (!build->checker) {
    return 0;
  }
  type_checker_set_launch_report(0);
  type_checker_set_gpu_type_report(0);
  ir_lowering_set_explain(0);
  ir_lowering_set_refinement_checks(0);
  ir_lowering_set_task_checks(0);
  ir_lowering_set_live(0);
  ir_lowering_set_overflow_checks(0);
  ir_lowering_set_assume_no_signed_overflow(0);
  type_checker_reset_declared_type_templates();
  int checked = type_checker_check_program(build->checker, parsed);
  type_checker_reset_declared_type_templates();
  if (!checked) {
    return 0;
  }
  build->ir = ir_lower_program(parsed, build->checker, build->symbols,
                               &lower_error, 0, 0);
  return build->ir != NULL;
}

static int late_load_source(StageBuild *build, const char *text,
                            const char *virtual_file) {
  int loaded;
  mtlc_target_enter_interpreter_layout();
  loaded = late_load_source_laid_out(build, text, virtual_file);
  mtlc_target_leave_interpreter_layout();
  return loaded;
}

static TypeChecker *g_capture_checker = NULL;
static char *g_capture_text = NULL;
static size_t g_capture_used = 0;
static size_t g_capture_capacity = 0;
static StageBuild g_render_build;
static int g_render_state = 0;

static void late_print_result(LatePass *pass, IRFunction *function) {
  static const char RENDER[] =
      "import \"std/meta\";\n"
      "fn __meta_render(f: FunctionInfo) -> Generated {\n"
      "  return render_function(f, f.name);\n"
      "}\n";
  char line[512];
  if (g_render_state == 0) {
    const char *pass_name = mettle_compiler_ctx()->pass_name;
    const char *function_name = mettle_compiler_ctx()->function_name;
    g_render_state = late_load_source(&g_render_build, RENDER, "<std/meta>") ? 1 : -1;
    mettle_compiler_ctx_set_pass_name(pass_name);
    mettle_compiler_ctx_set_function_name(function_name);
  }
  if (g_render_state < 0) {
    late_error(function, "pass '%s' wrote code that cannot print: %s", pass->name,
               "std/meta did not load");
    return;
  }
  IRRuleImage image;
  char *image_error = NULL;
  if (!rule_reflect_build_one_function(g_render_build.checker, g_capture_checker,
                                       function, &image, &image_error)) {
    late_error(function, "pass '%s' wrote code that cannot print: %s", pass->name,
               image_error ? image_error : "?");
    return;
  }
  IRInterpMachine *machine = NULL;
  unsigned long long address = 0;
  size_t errors_before = g_late.reporter->count;
  if (!run_driver(&g_late, &g_render_build, "__meta_render", &image, &machine,
                  &address, function->location)) {
    g_late.reporter->count = errors_before;
    late_error(function, "pass '%s' wrote code that cannot print: %s", pass->name,
               "the printer stopped");
    return;
  }
  const Type *generated =
      type_checker_get_type_by_name(g_render_build.checker, "Generated");
  char *refused = read_text(machine, address + field_at(generated, "refused"));
  char *text = read_text(machine, address + field_at(generated, "text"));
  ir_interp_destroy(machine);
  ir_rule_image_free(&image);
  if (refused && refused[0]) {
    late_error(function, "pass '%s' wrote code that cannot print: %s", pass->name,
               refused);
    return;
  }
  snprintf(line, sizeof(line), "\n// after @%s, '%s' reads:\n", pass->name,
           function->name);
  text_append(&g_capture_text, &g_capture_used, &g_capture_capacity, line);
  text_append(&g_capture_text, &g_capture_used, &g_capture_capacity,
              text ? text : "");
}

static int late_apply_pass(LatePass *pass, IRFunction *function,
                           IRInterpMachine *machine, unsigned long long address,
                           int *changed) {
  TypeChecker *checker = pass->build->checker;
  const Type *function_type =
      type_checker_get_type_by_name(checker, "PassFunction");
  const Type *op_type = type_checker_get_type_by_name(checker, "PassOp");
  const Type *operand_type =
      type_checker_get_type_by_name(checker, "PassOperand");
  unsigned long long code = address + field_at(function_type, "code");
  unsigned long long data = ir_interp_read_pointer(machine, code);
  size_t count = (size_t)read_i64(machine, code + 8);
  size_t old_count = function->instruction_count;
  IRInstruction *decoded = calloc(count + 1, sizeof(IRInstruction));
  long long *origins = calloc(count + 1, sizeof(long long));
  unsigned char *taken = calloc(old_count + 1, 1);
  if (!decoded || !origins || !taken) {
    return 0;
  }
  for (size_t i = 0; i < count; i++) {
    unsigned long long at = data + i * op_type->size;
    IRInstruction *ins = &decoded[i];
    char *op_name = read_text(machine, at + field_at(op_type, "op"));
    IROpcode op = IR_OP_NOP;
    if (!late_opcode_named(op_name, &op)) {
      late_error(function, "pass '%s' wrote an operation named '%s', and the IR has none",
                 pass->name, op_name ? op_name : "");
      free(op_name);
      return 1;
    }
    free(op_name);
    ins->op = op;
    char *text = read_text(machine, at + field_at(op_type, "text"));
    if (text && text[0]) {
      ins->text = mettle_strdup(text);
    }
    free(text);
    ins->dest =
        late_read_operand(machine, operand_type, at + field_at(op_type, "dest"));
    ins->lhs =
        late_read_operand(machine, operand_type, at + field_at(op_type, "lhs"));
    ins->rhs =
        late_read_operand(machine, operand_type, at + field_at(op_type, "rhs"));
    unsigned long long args = at + field_at(op_type, "args");
    unsigned long long args_data = ir_interp_read_pointer(machine, args);
    size_t arg_count = (size_t)read_i64(machine, args + 8);
    if (arg_count > 0) {
      ins->arguments = calloc(arg_count, sizeof(IROperand));
      ins->argument_count = arg_count;
      for (size_t a = 0; a < arg_count; a++) {
        ins->arguments[a] = late_read_operand(machine, operand_type,
                                              args_data + a * operand_type->size);
      }
    }
    unsigned char flag = 0;
    read_bytes(machine, at + field_at(op_type, "is_float"), &flag, 1);
    ins->is_float = flag != 0;
    ins->float_bits = (int)read_i64(machine, at + field_at(op_type, "float_bits"));
    flag = 0;
    read_bytes(machine, at + field_at(op_type, "is_unsigned"), &flag, 1);
    ins->is_unsigned = flag != 0;
    flag = 0;
    read_bytes(machine, at + field_at(op_type, "is_volatile"), &flag, 1);
    ins->is_volatile = flag != 0;
    ins->alias_class =
        (unsigned char)read_i64(machine, at + field_at(op_type, "alias_class"));
    origins[i] = read_i64(machine, at + field_at(op_type, "origin"));
    long long place = read_i64(machine, at + field_at(op_type, "place"));
    if (origins[i] >= (long long)old_count) {
      origins[i] = -1;
    }
    ins->location = place >= 0 && place < (long long)old_count
                        ? function->instructions[place].location
                        : function->location;
  }
  int same = count == old_count;
  for (size_t i = 0; same && i < count; i++) {
    same = origins[i] == (long long)i &&
           late_same_instruction(&decoded[i], &function->instructions[i]);
  }
  if (same) {
    for (size_t i = 0; i < count; i++) {
      ir_instruction_destroy_storage(&decoded[i]);
    }
    free(decoded);
    free(origins);
    free(taken);
    return 1;
  }
  IRVerifySnapshot *before = ir_verify_snapshot_capture(function);
  IRInstruction *old = function->instructions;
  IRInstruction *items = calloc(count + 1, sizeof(IRInstruction));
  if (!items) {
    return 0;
  }
  for (size_t i = 0; i < count; i++) {
    long long origin = origins[i];
    if (origin >= 0 && !taken[origin] &&
        late_same_instruction(&decoded[i], &old[origin])) {
      items[i] = old[origin];
      taken[origin] = 1;
      ir_instruction_destroy_storage(&decoded[i]);
      continue;
    }
    items[i] = decoded[i];
    if (origin >= 0) {
      IRInstruction *kept = &old[origin];
      items[i].value_type = kept->value_type;
      items[i].ast_ref = kept->ast_ref;
      items[i].allocates = kept->allocates;
      items[i].intrinsic = kept->intrinsic;
      items[i].memory_order = kept->memory_order;
      items[i].failure_memory_order = kept->failure_memory_order;
      items[i].memory_scope = kept->memory_scope;
      items[i].memory_regions = kept->memory_regions;
      items[i].address_space = kept->address_space;
      late_copy_kept_fields(&items[i], kept);
    }
  }
  for (size_t i = 0; i < old_count; i++) {
    if (!taken[i]) {
      ir_instruction_destroy_storage(&old[i]);
    }
  }
  free(old);
  function->instructions = items;
  function->instruction_count = count;
  function->instruction_capacity = count + 1;
  ir_function_clear_cfg(function);
  free(decoded);
  free(origins);
  free(taken);
  *changed = 1;
  char structure[300];
  IRStructureReport structure_report;
  structure[0] = '\0';
  memset(&structure_report, 0, sizeof(structure_report));
  if (!ir_function_check_structure(function, &structure_report, structure,
                                   sizeof(structure))) {
    late_error(function, "pass '%s' wrote code with a broken shape: %s",
               pass->name, structure);
    ir_verify_snapshot_restore(function, before);
    ir_function_clear_cfg(function);
    ir_verify_snapshot_free(before);
    *changed = 0;
    return 1;
  }
  char why[400];
  char cex[600];
  char skip[300];
  IRVerifyRewriteVerdict verdict = ir_verify_check_rewrite(
      ir_optimize_get_program(), function, before, why, sizeof(why), cex,
      sizeof(cex), skip, sizeof(skip));
  if (verdict == IR_VERIFY_REWRITE_DIVERGED) {
    late_error(function, "pass '%s' changed what '%s' does", pass->name,
               function->name);
    fprintf(stderr, "  counterexample %s\n  divergence: %s\n", cex, why);
    ir_verify_snapshot_restore(function, before);
    ir_function_clear_cfg(function);
    *changed = 0;
  } else if (verdict == IR_VERIFY_REWRITE_UNVERIFIABLE) {
    g_late.report->passes_unchecked++;
  } else {
    g_late.report->passes_checked++;
  }
  ir_verify_snapshot_free(before);
  if (*changed && g_capture_checker) {
    late_print_result(pass, function);
  }
  return 1;
}

static int late_run_pass_laid_out(IRFunction *function, void *context,
                                  int *changed) {
  LatePass *pass = (LatePass *)context;
  IRRuleImage image;
  char *image_error = NULL;
  IRInterpMachine *machine = NULL;
  unsigned long long address = 0;
  if (!rule_reflect_build_pass(pass->build->checker, function, &image,
                               &image_error)) {
    late_error(function, "pass '%s' could not read its function: %s", pass->name,
               image_error ? image_error : "?");
    return 1;
  }
  size_t errors_before = g_late.reporter->count;
  if (!run_driver(&g_late, pass->build, pass->driver, &image, &machine, &address,
                  function->location)) {
    const char *message = g_late.reporter->count > errors_before
                              ? g_late.reporter->errors[errors_before].message
                              : "it did not run";
    g_late.reporter->count = errors_before;
    late_error(function, "pass '%s' stopped: %s", pass->name, message);
    return 1;
  }
  g_late.report->passes_run++;
  int ok = late_apply_pass(pass, function, machine, address, changed);
  ir_interp_destroy(machine);
  ir_rule_image_free(&image);
  return ok;
}

static int late_run_pass(IRFunction *function, void *context, int *changed) {
  int ok;
  mtlc_target_enter_interpreter_layout();
  ok = late_run_pass_laid_out(function, context, changed);
  mtlc_target_leave_interpreter_layout();
  return ok;
}

static int late_load_builtin(void) {
  static const char TEXT[] =
      "import \"std/pass\";\n"
      "fn __meta_builtin_or_chain_bitset(f: PassFunction) -> PassFunction {\n"
      "  return or_chain_bitset(f);\n"
      "}\n";
  return late_load_source(&g_builtin_build, TEXT, "<std/pass>");
}

int meta_stage_has_passes(void) { return g_late_pass_count > 0; }

void meta_stage_capture_passes(void *checker) {
  g_capture_checker = (TypeChecker *)checker;
}

void meta_stage_print_captured(FILE *out) {
  if (g_capture_text) {
    fputs(g_capture_text, out);
  }
}

static int late_builtin_run(const char *name, IRFunction *function, int *changed) {
  const char *pass_name = mettle_compiler_ctx()->pass_name;
  const char *function_name = mettle_compiler_ctx()->function_name;
  if (g_builtin_state == 0) {
    g_builtin_state = late_load_builtin() ? 1 : -1;
    mettle_compiler_ctx_set_pass_name(pass_name);
    mettle_compiler_ctx_set_function_name(function_name);
  }
  if (g_builtin_state < 0) {
    late_error(function, "the pass '%s' could not load from %s", name, "std/pass");
    return 1;
  }
  g_builtin_pass.name = name;
  g_builtin_pass.build = &g_builtin_build;
  snprintf(g_builtin_pass.driver, sizeof(g_builtin_pass.driver),
           "__meta_builtin_%s", name);
  return late_run_pass(function, &g_builtin_pass, changed);
}

static int late_allocate_laid_out(const MirAllocRequest *request,
                                  int *out_registers, char *why,
                                  size_t why_size) {
  IRRuleImage image;
  char *image_error = NULL;
  StageBuild *build = &g_late_build;
  if (!rule_reflect_build_alloc(build->checker, request, &image, &image_error)) {
    snprintf(why, why_size, "%s", image_error ? image_error : "?");
    return 0;
  }
  IRInterpMachine *machine = NULL;
  unsigned long long address = 0;
  size_t errors_before = g_late.reporter->count;
  SourceLocation at = {0, 0, NULL};
  if (!run_driver(&g_late, build, "__meta_regalloc", &image, &machine, &address,
                  at)) {
    snprintf(why, why_size, "%s",
             g_late.reporter->count > errors_before
                 ? g_late.reporter->errors[errors_before].message
                 : "it did not run");
    g_late.reporter->count = errors_before;
    return 0;
  }
  const Type *assignment = type_checker_get_type_by_name(build->checker, "Assignment");
  unsigned long long registers = address + field_at(assignment, "registers");
  unsigned long long data = ir_interp_read_pointer(machine, registers);
  size_t count = (size_t)read_i64(machine, registers + 8);
  if (count != request->count) {
    snprintf(why, why_size, "it returned %zu registers for %zu vregs", count,
             request->count);
    ir_interp_destroy(machine);
    ir_rule_image_free(&image);
    return 0;
  }
  for (size_t i = 0; i < count; i++) {
    out_registers[i] = (int)read_i64(machine, data + i * 8);
  }
  ir_interp_destroy(machine);
  ir_rule_image_free(&image);
  return 1;
}

static int late_allocate(const MirAllocRequest *request, int *out_registers,
                         char *why, size_t why_size) {
  int ok;
  mtlc_target_enter_interpreter_layout();
  ok = late_allocate_laid_out(request, out_registers, why, why_size);
  mtlc_target_leave_interpreter_layout();
  return ok;
}

static int late_stage_build(MetaStage *stage, const NameSet *keep,
                            const char *drivers, StageBuild *out) {
  int built;
  mtlc_target_enter_interpreter_layout();
  built = stage_build(stage, keep, drivers, out);
  mtlc_target_leave_interpreter_layout();
  return built;
}

static int late_prepare(MetaStage *stage) {
  Program *program = (Program *)stage->program->data;
  NameSet names = {0};
  NameSet types = {0};
  char *text = NULL;
  size_t used = 0;
  size_t capacity = 0;
  char line[512];
  size_t passes = 0;
  const char *allocator = NULL;
  text_append(&text, &used, &capacity, "");
  for (size_t i = 0; i < program->declaration_count; i++) {
    const ASTNode *decl = program->declarations[i];
    const FunctionDeclaration *fd;
    if (!decl || decl->type != AST_FUNCTION_DECLARATION || !decl->data) {
      continue;
    }
    fd = (const FunctionDeclaration *)decl->data;
    if (fd->meta_role == META_ROLE_REGALLOC) {
      if (allocator) {
        report_at(stage, decl->location, "L0001",
                  "A program has one @regalloc function", NULL);
        return 0;
      }
      if (fd->parameter_count != 1 ||
          strcmp(meta_strip_import(fd->parameter_types[0]), "AllocGraph") != 0 ||
          !fd->return_type ||
          strcmp(meta_strip_import(fd->return_type), "Assignment") != 0) {
        report_at(stage, decl->location, "L0001",
                  "A @regalloc function is 'fn name(g: AllocGraph) -> Assignment'",
                  NULL);
        return 0;
      }
      allocator = fd->name;
      snprintf(line, sizeof(line),
               "fn __meta_regalloc(g: AllocGraph) -> Assignment {\n"
               "  return %s(g);\n}\n",
               fd->name);
      text_append(&text, &used, &capacity, line);
      name_set_add(&names, fd->name, -1);
      continue;
    }
    if (fd->meta_role != META_ROLE_PASS) {
      continue;
    }
    if (fd->parameter_count != 1 ||
        strcmp(meta_strip_import(fd->parameter_types[0]), "PassFunction") != 0 ||
        !fd->return_type ||
        strcmp(meta_strip_import(fd->return_type), "PassFunction") != 0) {
      report_at(stage, decl->location, "L0001",
                "A @pass function is 'fn name(f: PassFunction) -> PassFunction'",
                NULL);
      return 0;
    }
    if (!ir_optimizer_point_known(fd->meta_point)) {
      snprintf(line, sizeof(line),
               "The optimizer has no point named '%s': use a stage (pre_inline, "
               "fixpoint, loop_canonical, recognizers, cleanup, ssa, end) or "
               "after_<pass>",
               fd->meta_point);
      report_at(stage, decl->location, "L0001", line, NULL);
      return 0;
    }
    snprintf(line, sizeof(line),
             "fn __meta_pass_%zu(f: PassFunction) -> PassFunction {\n"
             "  return %s(f);\n}\n",
             passes, fd->name);
    text_append(&text, &used, &capacity, line);
    name_set_add(&names, fd->name, -1);
    passes++;
  }
  if (passes == 0 && !allocator) {
    name_set_free(&names);
    name_set_free(&types);
    free(text);
    return 1;
  }
  close_over_functions(program, &names, &types);
  for (size_t p = 0; p < passes; p++) {
    snprintf(line, sizeof(line), "__meta_pass_%zu", p);
    name_set_add(&names, line, -1);
  }
  name_set_add(&names, "__meta_regalloc", -1);
  int built = late_stage_build(stage, &names, text, &g_late_build);
  if (!built) {
    stage->report->stage_builds--;
    const char *pruned_error = g_late_build.first_error;
    built = late_stage_build(stage, NULL, text, &g_late_build);
    if (!built) {
      stage->report->pending_error =
          g_late_build.first_error ? g_late_build.first_error : pruned_error;
      free(text);
      return 1;
    }
  }
  free(text);
  name_set_free(&names);
  name_set_free(&types);
  if (allocator) {
    mir_set_external_allocator(late_allocate, meta_strip_import(allocator));
  }
  g_late_passes = calloc(passes + 1, sizeof(LatePass));
  g_late_table = calloc(passes + 1, sizeof(IRLibraryPass));
  if (!g_late_passes || !g_late_table) {
    return 0;
  }
  size_t at = 0;
  for (size_t i = 0; i < program->declaration_count; i++) {
    const ASTNode *decl = program->declarations[i];
    const FunctionDeclaration *fd;
    if (!decl || decl->type != AST_FUNCTION_DECLARATION || !decl->data) {
      continue;
    }
    fd = (const FunctionDeclaration *)decl->data;
    if (fd->meta_role != META_ROLE_PASS) {
      continue;
    }
    g_late_passes[at].name = meta_strip_import(fd->name);
    snprintf(g_late_passes[at].driver, sizeof(g_late_passes[at].driver),
             "__meta_pass_%zu", at);
    g_late_passes[at].build = &g_late_build;
    g_late_table[at].name = g_late_passes[at].name;
    g_late_table[at].point = fd->meta_point;
    g_late_table[at].run = late_run_pass;
    g_late_table[at].context = &g_late_passes[at];
    at++;
  }
  g_late_pass_count = at;
  ir_library_passes_set(g_late_table, at);
  return 1;
}

int meta_stage_run(ASTNode *program, ErrorReporter *reporter,
                   const char *root_file, const char *source,
                   const char *target, long long fuel,
                   MetaStageReport *report) {
  MetaStage stage;
  Program *data = program && program->type == AST_PROGRAM
                      ? (Program *)program->data
                      : NULL;
  stage.program = program;
  stage.reporter = reporter;
  stage.root_file = root_file;
  stage.source = source;
  stage.target = target;
  stage.fuel = fuel > 0 ? fuel : META_DEFAULT_FUEL;
  stage.report = report;
  stage.calls_done = NULL;
  stage.calls_done_count = 0;
  g_late = stage;
  ir_builtin_library_set(late_builtin_run);
  ir_library_passes_set(NULL, 0);
  mir_set_external_allocator(NULL, NULL);
  if (!data || (!program_has_decorators(data) &&
                !program_declares_generator_calls(data))) {
    return 1;
  }
  for (int round = 0; round < META_MAX_ROUNDS; round++) {
    int progressed = 0;
    if (!stage_round(&stage) || report->pending_error) {
      return report->pending_error ? 1 : 0;
    }
    if (!expand_wanted_directives(&stage, &progressed)) {
      return 0;
    }
    if (!stage_round(&stage) || report->pending_error) {
      return report->pending_error ? 1 : 0;
    }
    if (!generator_round(&stage, &progressed) || report->pending_error) {
      return report->pending_error ? 1 : 0;
    }
    if (!progressed) {
      return check_decorators_known(&stage, (Program *)program->data) &&
             late_prepare(&stage);
    }
  }
  error_reporter_add_error(reporter, ERROR_SEMANTIC, program->location,
                           "Generators kept writing new decorators after 16 "
                           "rounds");
  error_reporter_set_last_code(reporter, "L0001");
  return 0;
}

static int constant_type_is_numeric(const char *type) {
  static const char *const numbers[] = {
      "int8",    "int16",   "int32",    "int64",   "uint8",   "uint16",
      "uint32",  "uint64",  "float16",  "bfloat16", "float32", "float64",
      "bool",    "char"};
  for (size_t i = 0; type && i < sizeof(numbers) / sizeof(numbers[0]); i++) {
    if (strcmp(type, numbers[i]) == 0) {
      return 1;
    }
  }
  return 0;
}

static int constant_is_target(const ASTNode *decl) {
  const VarDeclaration *var = decl && decl->type == AST_VAR_DECLARATION
                                  ? (const VarDeclaration *)decl->data
                                  : NULL;
  return var && var->is_const && var->computed_initializer &&
         constant_type_is_numeric(var->type_name);
}

static const char *constant_init_name(const VarDeclaration *var,
                                      char *buffer, size_t size) {
  snprintf(buffer, size, "%s%s", IR_GLOBAL_INIT_PREFIX, var->name);
  return string_intern(buffer);
}

static void constant_close_names(const Program *program, NameSet *names,
                                 NameSet *types) {
  size_t before = 0;
  while (before != names->count) {
    before = names->count;
    close_over_functions(program, names, types);
    for (size_t i = 0; i < program->declaration_count; i++) {
      const ASTNode *decl = program->declarations[i];
      const VarDeclaration *var = decl && decl->type == AST_VAR_DECLARATION
                                      ? (const VarDeclaration *)decl->data
                                      : NULL;
      char buffer[512];
      if (!var || !var->name || name_set_find(names, var->name) < 0) {
        continue;
      }
      type_words_add(types, var->type_name, 0);
      collect_names(var->initializer, names, types, 0);
      if (var->computed_initializer) {
        name_set_add(names, constant_init_name(var, buffer, sizeof(buffer)),
                     0);
      }
    }
  }
}

static int constant_text_names(const char *text, const NameSet *targets) {
  NameSet words;
  int found = 0;
  memset(&words, 0, sizeof(words));
  type_words_add(&words, text, 0);
  for (size_t i = 0; i < words.count && !found; i++) {
    found = name_set_find(targets, words.names[i]) >= 0;
  }
  name_set_free(&words);
  return found;
}

static int constant_decl_sized_by(const ASTNode *decl,
                                  const NameSet *targets) {
  if (decl->type == AST_STRUCT_DECLARATION && decl->data) {
    const StructDeclaration *sd = (const StructDeclaration *)decl->data;
    for (size_t f = 0; f < sd->field_count; f++) {
      if (constant_text_names(sd->field_types[f], targets)) {
        return 1;
      }
    }
  } else if (decl->type == AST_ENUM_DECLARATION && decl->data) {
    const EnumDeclaration *ed = (const EnumDeclaration *)decl->data;
    for (size_t v = 0; v < ed->variant_count; v++) {
      if (constant_text_names(ed->variants[v].payload_type, targets)) {
        return 1;
      }
    }
  } else if (decl->type == AST_TYPE_DECLARATION && decl->data) {
    return constant_text_names(((const TypeDeclaration *)decl->data)->base_type,
                               targets);
  }
  return 0;
}

static void constant_prune(Program *clone, const NameSet *names,
                           const NameSet *targets) {
  size_t kept = 0;
  for (size_t i = 0; i < clone->declaration_count; i++) {
    ASTNode *decl = clone->declarations[i];
    int retain = 1;
    if (!decl) {
      continue;
    }
    if (decl->type == AST_FUNCTION_DECLARATION && decl->data) {
      const FunctionDeclaration *fd = (const FunctionDeclaration *)decl->data;
      retain = !(fd->is_test || fd->is_rule || fd->rewrite_role) &&
               (!fd->body || (fd->name && name_set_find(names, fd->name) >= 0));
    } else if (decl->type == AST_VAR_DECLARATION && decl->data) {
      const VarDeclaration *var = (const VarDeclaration *)decl->data;
      retain = var->name && name_set_find(names, var->name) >= 0;
    } else if (decl->type == AST_STRUCT_DECLARATION ||
               decl->type == AST_ENUM_DECLARATION ||
               decl->type == AST_TYPE_DECLARATION) {
      retain = !constant_decl_sized_by(decl, targets);
    }
    if (retain) {
      clone->declarations[kept++] = decl;
    }
  }
  clone->declaration_count = kept;
}

static void constant_drop_function(ASTNode *program, const char *name) {
  Program *data = (Program *)program->data;
  size_t kept = 0;
  ASTNode *dropped = NULL;
  for (size_t i = 0; i < data->declaration_count; i++) {
    ASTNode *decl = data->declarations[i];
    if (!dropped && decl && decl->type == AST_FUNCTION_DECLARATION &&
        decl->data && ((FunctionDeclaration *)decl->data)->name &&
        strcmp(((FunctionDeclaration *)decl->data)->name, name) == 0) {
      dropped = decl;
      continue;
    }
    data->declarations[kept++] = decl;
  }
  data->declaration_count = kept;
  if (!dropped) {
    return;
  }
  kept = 0;
  for (size_t i = 0; i < program->child_count; i++) {
    if (program->children[i] != dropped) {
      program->children[kept++] = program->children[i];
    }
  }
  program->child_count = kept;
  ast_destroy_node(dropped);
}

int meta_stage_fold_constants(ASTNode *program, ErrorReporter *reporter,
                              const char *root_file, const char *source,
                              const char *target, MetaStageReport *report) {
  Program *data = program && program->type == AST_PROGRAM
                      ? (Program *)program->data
                      : NULL;
  NameSet names;
  NameSet types;
  NameSet targets;
  StageBuild build;
  char *lower_error = NULL;
  int checked;
  (void)target;
  memset(&names, 0, sizeof(names));
  memset(&types, 0, sizeof(types));
  memset(&targets, 0, sizeof(targets));
  memset(&build, 0, sizeof(build));
  for (size_t i = 0; data && i < data->declaration_count; i++) {
    if (constant_is_target(data->declarations[i])) {
      const VarDeclaration *var =
          (const VarDeclaration *)data->declarations[i]->data;
      name_set_add(&targets, var->name, 0);
      name_set_add(&names, var->name, 0);
    }
  }
  if (targets.count == 0) {
    return 1;
  }
  (void)reporter;
  constant_close_names(data, &names, &types);
  build.clone = ast_clone_node(program);
  if (build.clone) {
    clear_clone_roles((Program *)build.clone->data);
    constant_prune((Program *)build.clone->data, &names, &targets);
  }
  build.reporter = error_reporter_create(root_file, source);
  build.symbols = symbol_table_create();
  build.checker = build.reporter && build.symbols
                      ? type_checker_create_with_error_reporter(build.symbols,
                                                                 build.reporter)
                      : NULL;
  if (!build.clone || !build.checker) {
    name_set_free(&names);
    name_set_free(&types);
    name_set_free(&targets);
    return 0;
  }
  build.checker->defer_unresolved_comptime = 1;
  if (report) {
    report->stage_builds++;
  }
  type_checker_reset_declared_type_templates();
  checked = type_checker_check_program(build.checker, build.clone);
  type_checker_reset_declared_type_templates();
  build.ir = checked ? ir_lower_program(build.clone, build.checker,
                                        build.symbols, &lower_error, 0, 0)
                     : NULL;
  for (size_t i = 0; build.ir && i < data->declaration_count; i++) {
    ASTNode *decl = data->declarations[i];
    VarDeclaration *var = NULL;
    const IRModuleSymbol *folded = NULL;
    ASTNode *literal = NULL;
    char buffer[512];
    if (!constant_is_target(decl)) {
      continue;
    }
    var = (VarDeclaration *)decl->data;
    folded = ir_program_lookup_symbol(build.ir, var->name);
    if (!folded || !folded->has_initializer || folded->init_symbol_ref ||
        folded->init_string) {
      continue;
    }
    if (folded->init_is_float) {
      double value = 0.0;
      memcpy(&value, &folded->init_bits, sizeof(value));
      literal = ast_create_float_literal(value, var->initializer->location);
    } else {
      literal = ast_create_number_literal(folded->init_bits,
                                          var->initializer->location, 10);
      if (literal && (long long)folded->init_bits < 0 && var->type_name) {
        ASTNode *typed = ast_create_cast_expression(
            var->type_name, literal, var->initializer->location);
        if (typed) {
          literal = typed;
        }
      }
    }
    if (!literal) {
      continue;
    }
    for (size_t c = 0; c < decl->child_count; c++) {
      if (decl->children[c] == var->initializer) {
        decl->children[c] = literal;
      }
    }
    ast_destroy_node(var->initializer);
    var->initializer = literal;
    var->computed_initializer = 0;
    constant_drop_function(program, constant_init_name(var, buffer,
                                                       sizeof(buffer)));
  }
  name_set_free(&names);
  name_set_free(&types);
  name_set_free(&targets);
  return 1;
}

void meta_stage_print_report(const MetaStageReport *report, FILE *out) {
  if (!report->layouts && !report->generators && !g_late_pass_count &&
      !report->stage_builds) {
    fprintf(out, "metaprograms: none; nothing ran\n");
    return;
  }
  fprintf(out,
          "metaprograms: %zu layouts, %zu generators, %zu bytes of source "
          "generated, %zu stage builds, %lld interpreter steps\n",
          report->layouts, report->generators, report->generated_bytes,
          report->stage_builds, report->steps);
}

void meta_stage_print_pass_report(const MetaStageReport *report, FILE *out) {
  if (report->passes_run > 0) {
    fprintf(out,
            "passes: %zu runs, %zu results checked on inputs, %zu could not run\n",
            report->passes_run, report->passes_checked, report->passes_unchecked);
  }
}
