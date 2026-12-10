#include "type_checker_internal.h"
#include "import_resolver.h"

static void type_checker_register_panic_builtin(TypeChecker *checker);

Symbol *type_checker_resolve_identifier(TypeChecker *checker,
                                        Identifier *identifier) {
  if (!checker || !checker->symbol_table || !identifier ||
      !identifier->name) {
    return NULL;
  }

  Symbol *symbol =
      type_checker_lookup_expansion_binding(checker, identifier->name);
  if (symbol) {
    identifier->scope_id = AST_SCOPE_ID_UNRESOLVED;
    return symbol;
  }
  symbol = symbol_table_lookup(checker->symbol_table, identifier->name);
  if (!symbol && !checker->user_declares_kind &&
      strcmp(identifier->name, "Kind") == 0) {
    type_checker_register_kind_enum(checker);
    symbol = symbol_table_lookup(checker->symbol_table, identifier->name);
  }
  if (symbol && symbol->scope) {
    identifier->scope_id = symbol->scope->scope_id;
  }
  return symbol;
}

TypeChecker *type_checker_create(SymbolTable *symbol_table) {
  return type_checker_create_with_error_reporter(symbol_table, NULL);
}

TypeChecker *
type_checker_create_with_error_reporter(SymbolTable *symbol_table,
                                        ErrorReporter *error_reporter) {
  TypeChecker *checker = calloc(1, sizeof(TypeChecker));
  if (!checker)
    return NULL;

  checker->symbol_table = symbol_table;
  checker->has_error = 0;
  checker->error_message = NULL;
  checker->error_reporter = error_reporter;
  checker->current_function = NULL;
  checker->current_function_decl = NULL;
  checker->errdefer_scan_decl = NULL;
  checker->errdefer_scan_found = 0;
  checker->loop_depth = 0;
  checker->switch_depth = 0;
  checker->loop_labels = NULL;
  checker->loop_label_count = 0;
  checker->loop_label_capacity = 0;
  checker->tracked_var_names = NULL;
  checker->tracked_var_initialized = NULL;
  checker->tracked_var_scope_depth = NULL;
  checker->tracked_var_count = 0;
  checker->tracked_var_capacity = 0;
  checker->tracked_scope_markers = NULL;
  checker->tracked_scope_count = 0;
  checker->tracked_scope_capacity = 0;
  checker->tracked_scope_depth = 0;
  checker->tracked_buffer_extents = NULL;
  checker->aggregate_target_type = NULL;
  checker->value_frames = NULL;
  checker->value_frame_count = 0;
  checker->value_frame_capacity = 0;
  checker->aggregate_requires_constant = 0;
  checker->module_program = NULL;
  checker->struct_placeholders = NULL;
  checker->struct_placeholder_count = 0;
  checker->struct_placeholder_capacity = 0;

  checker->builtin_int8 = NULL;
  checker->builtin_int16 = NULL;
  checker->builtin_int32 = NULL;
  checker->builtin_int64 = NULL;
  checker->builtin_uint8 = NULL;
  checker->builtin_uint16 = NULL;
  checker->builtin_uint32 = NULL;
  checker->builtin_uint64 = NULL;
  checker->builtin_bool = NULL;
  checker->builtin_float32 = NULL;
  checker->builtin_float64 = NULL;
  checker->builtin_string = NULL;
  checker->builtin_cstring = NULL;
  checker->builtin_void = NULL;
  checker->builtin_type = NULL;
  checker->builtin_field = NULL;
  checker->builtin_row = NULL;
  checker->builtin_sequence = NULL;
  checker->type_table = NULL;
  checker->type_table_count = 0;
  checker->type_table_capacity = 0;
  checker->type_slots = NULL;
  checker->type_slot_capacity = 0;
  checker->expansions = NULL;
  checker->comptime_bindings = NULL;
  checker->comptime_binding_count = 0;
  checker->comptime_binding_capacity = 0;
  checker->builtin_kind = NULL;
  checker->sequences = NULL;
  checker->generic_enum_templates = NULL;
  checker->generic_enum_template_count = 0;
  checker->guards = NULL;
  checker->guard_count = 0;
  checker->guard_capacity = 0;
  checker->refine_failure = NULL;
  checker->effect_failure = NULL;
  checker->effects = NULL;
  checker->effect_count = 0;
  checker->effect_capacity = 0;
  checker->effect_obligations = NULL;
  checker->effect_obligation_count = 0;
  checker->effect_obligation_capacity = 0;

  type_checker_init_builtin_types(checker);
  type_checker_declare_builtin_effects(checker);

  type_checker_register_test_builtin(checker, "assert", 1);
  type_checker_register_test_builtin(checker, "assert_eq", 2);
  type_checker_register_panic_builtin(checker);

  return checker;
}

static void type_checker_register_panic_builtin(TypeChecker *checker) {
  Symbol *symbol = NULL;
  Type **param_types = NULL;
  char **param_names = NULL;
  if (!checker || !checker->symbol_table ||
      symbol_table_lookup_current_scope(checker->symbol_table, "panic")) {
    return;
  }
  symbol = symbol_create("panic", SYMBOL_FUNCTION, checker->builtin_void);
  param_types = malloc(sizeof(Type *));
  param_names = malloc(sizeof(char *));
  if (!symbol || !param_types || !param_names) {
    free(param_types);
    free(param_names);
    if (symbol) {
      symbol_destroy(symbol);
    }
    return;
  }
  param_types[0] = checker->builtin_string;
  param_names[0] = strdup("message");
  symbol->data.function.parameter_count = 1;
  symbol->data.function.parameter_types = param_types;
  symbol->data.function.parameter_names = param_names;
  symbol->data.function.return_type = checker->builtin_void;
  symbol->is_extern = 1;
  symbol->is_builtin = 1;
  symbol->is_noreturn = 1;
  symbol->is_initialized = 1;
  symbol->link_name = strdup("panic");
  if (!symbol_table_declare(checker->symbol_table, symbol)) {
    symbol_destroy(symbol);
  }
}

void type_checker_register_test_builtin(TypeChecker *checker, const char *name,
                                        size_t parameter_count) {
  if (!checker || !checker->symbol_table || parameter_count > 2) {
    return;
  }
  if (symbol_table_lookup_current_scope(checker->symbol_table, name)) {
    return;
  }
  Symbol *symbol = symbol_create(name, SYMBOL_FUNCTION, checker->builtin_void);
  if (!symbol) {
    return;
  }
  Type **param_types = malloc(parameter_count * sizeof(Type *));
  char **param_names = malloc(parameter_count * sizeof(char *));
  if (!param_types || !param_names) {
    free(param_types);
    free(param_names);
    symbol_destroy(symbol);
    return;
  }
  static const char *NAMES[2] = {"left", "right"};
  for (size_t i = 0; i < parameter_count; i++) {
    param_types[i] = checker->builtin_int64;
    param_names[i] = strdup(NAMES[i]);
  }
  symbol->data.function.parameter_count = parameter_count;
  symbol->data.function.parameter_types = param_types;
  symbol->data.function.parameter_names = param_names;
  symbol->data.function.return_type = checker->builtin_void;
  symbol->is_extern = 1;
  symbol->is_builtin = 1;
  symbol->is_initialized = 1;
  symbol->link_name = strdup(name);
  if (!symbol_table_declare(checker->symbol_table, symbol)) {
    symbol_destroy(symbol);
  }
}

void type_checker_destroy(TypeChecker *checker) {
  if (checker) {
    type_checker_movement_index_drop(checker);
  }
  if (checker) {
    free(checker->value_frames);
    free(checker->guards);
    free(checker->kills);
    free((void *)checker->exposed);
    free(checker->refine_failure);
    free(checker->effect_failure);
    free(checker->effects);
    free(checker->effect_obligations);
    for (size_t i = 0; i < checker->proof_log_count; i++) {
      free(checker->proof_log[i].type_name);
      free(checker->proof_log[i].expression);
      free(checker->proof_log[i].proof);
      free(checker->proof_log[i].range);
    }
    free(checker->proof_log);
    free(checker->borrow_facts);
    free(checker->borrow_fact_index);
    free(checker->loop_trips);
    type_destroy(checker->builtin_int8);
    type_destroy(checker->builtin_int16);
    type_destroy(checker->builtin_int32);
    type_destroy(checker->builtin_int64);
    type_destroy(checker->builtin_uint8);
    type_destroy(checker->builtin_uint16);
    type_destroy(checker->builtin_uint32);
    type_destroy(checker->builtin_uint64);
    type_destroy(checker->builtin_bool);
    type_destroy(checker->builtin_float32);
    type_destroy(checker->builtin_float64);
    type_destroy(checker->builtin_string);
    type_destroy(checker->builtin_cstring);
    type_destroy(checker->builtin_void);
    type_destroy(checker->builtin_type);
    type_destroy(checker->builtin_field);
    type_destroy(checker->builtin_row);
    type_destroy(checker->builtin_sequence);
    free(checker->type_table);
    free(checker->type_slots);
    free(checker->struct_placeholders);
    free(checker->struct_placeholder_decls);
    type_checker_lazy_enums_destroy(checker);
    type_checker_expansions_destroy(checker->expansions);
    free(checker->comptime_bindings);
    type_checker_sequences_destroy(checker->sequences);
    free(checker->waiting_constants);
    free(checker->generic_enum_templates);
    free((void *)checker->declared_names);

    for (size_t i = 0; i < checker->tracked_var_count; i++) {
      free(checker->tracked_var_names[i]);
    }
    free(checker->tracked_var_names);
    free(checker->tracked_var_initialized);
    free(checker->tracked_var_scope_depth);
    free(checker->tracked_scope_markers);
    free(checker->loop_labels);
    type_checker_buffer_extent_clear(checker);

    free(checker->error_message);
    free(checker);
  }
}

void type_checker_note_gathered_parameter(FunctionDeclaration *declaration) {
  size_t last = 0;
  const char *written = NULL;
  size_t length = 0;
  if (!declaration || declaration->parameter_count == 0) {
    return;
  }
  last = declaration->parameter_count - 1;
  written = declaration->parameter_types ? declaration->parameter_types[last]
                                         : NULL;
  length = written ? strlen(written) : 0;
  if (length > 4 && strcmp(written + length - 4, "[..]") == 0) {
    declaration->is_variadic = 1;
  }
}

static int type_checker_type_is_named(const Type *type,
                                      const char *qualified) {
  return type && ((type->qualified_name &&
                   strcmp(type->qualified_name, qualified) == 0) ||
                  (type->name && strcmp(type->name, qualified) == 0));
}

int type_checker_validate_rule_signature(TypeChecker *checker,
                                                ASTNode *declaration,
                                                FunctionDeclaration *func_decl,
                                                Type **param_types,
                                                Type *return_type) {
  int subject_ok = func_decl->parameter_count == 1 && param_types &&
                   (type_checker_type_is_named(param_types[0],
                                               "std/rule.Program") ||
                    type_checker_type_is_named(param_types[0],
                                               "std/rule.Machine") ||
                    type_checker_type_is_named(param_types[0],
                                               "std/rule.Trace"));
  int shape_ok = subject_ok &&
                 type_checker_type_is_named(return_type, "std/rule.Verdict");
  if (shape_ok && !func_decl->is_extern && func_decl->body) {
    return 1;
  }
  type_checker_set_error_at_location(
      checker, declaration->location,
      "a @rule is declared `@rule fn %s(p: Program) -> Verdict` with a body, "
      "taking one of Program, Machine or Trace and returning the Verdict "
      "from std/rule",
      func_decl->name ? func_decl->name : "name");
  if (checker->error_reporter) {
    error_reporter_set_last_label(checker->error_reporter,
                                  "signature is not (Program|Machine|Trace) "
                                  "-> Verdict");
  }
  return 0;
}

static Type *type_checker_signature_type(TypeChecker *checker,
                                         ASTNode *declaration,
                                         const char *name) {
  int errors_before = checker->error_reporter
                          ? error_reporter_get_error_count(
                                checker->error_reporter)
                          : 0;
  char *message_before = checker->error_message;
  Type *type = name ? type_checker_get_type_by_name(checker, name) : NULL;
  int reported = checker->error_reporter
                     ? error_reporter_get_error_count(checker->error_reporter) >
                           errors_before
                     : checker->error_message != message_before;
  if (!type && name && !reported) {
    type_checker_report_undefined_symbol(checker, declaration->location, name,
                                         "type");
  }
  return type;
}

int type_checker_register_function_signature(TypeChecker *checker,
                                                    ASTNode *declaration) {
  if (!checker || !declaration ||
      declaration->type != AST_FUNCTION_DECLARATION) {
    return 0;
  }

  FunctionDeclaration *func_decl = (FunctionDeclaration *)declaration->data;
  if (!func_decl || !func_decl->name)
    return 0;

  if (func_decl->return_type_count > 0 &&
      !type_checker_ensure_multi_return_type(checker, func_decl,
                                             declaration->location)) {
    return 0;
  }

  Symbol *existing =
      symbol_table_lookup_current_scope(checker->symbol_table, func_decl->name);
  if (existing)
    return 1;

  Type *return_type = NULL;
  if (func_decl->return_type) {
    return_type = type_checker_signature_type(checker, declaration,
                                              func_decl->return_type);
    if (!return_type)
      return 0;
    if (type_checker_is_tile(return_type)) {
      type_checker_set_error_at_location(
          checker, declaration->location,
          "'%s' returns '%s': a tile is a subgroup's value in registers and "
          "does not cross a call",
          func_decl->name, return_type->name);
      return 0;
    }
  } else {
    return_type = checker->builtin_void;
  }

  type_checker_note_gathered_parameter(func_decl);
  if (!type_checker_validate_effect_clauses(checker, declaration, func_decl)) {
    return 0;
  }

  Type **param_types = NULL;
  if (func_decl->parameter_count > 0) {
    param_types = malloc(func_decl->parameter_count * sizeof(Type *));
    if (!param_types)
      return 0;
    for (size_t i = 0; i < func_decl->parameter_count; i++) {
      param_types[i] = type_checker_signature_type(
          checker, declaration, func_decl->parameter_types[i]);
      if (!param_types[i]) {
        free(param_types);
        return 0;
      }
      if (type_checker_is_tile(param_types[i])) {
        type_checker_set_error_at_location(
            checker, declaration->location,
            "parameter '%s' of '%s' is '%s': a tile is a subgroup's value in "
            "registers and does not cross a call",
            func_decl->parameter_names[i], func_decl->name,
            param_types[i]->name);
        free(param_types);
        return 0;
      }
    }
  }

  char **param_names_copy = NULL;
  if (func_decl->parameter_count > 0) {
    param_names_copy = malloc(func_decl->parameter_count * sizeof(char *));
    if (!param_names_copy) {
      free(param_types);
      return 0;
    }
    for (size_t i = 0; i < func_decl->parameter_count; i++) {
      param_names_copy[i] = strdup(func_decl->parameter_names[i]);
    }
  }

  Symbol *func_symbol =
      symbol_create(func_decl->name, SYMBOL_FUNCTION, return_type);
  if (func_symbol) {
    func_symbol->decl_line = declaration->location.line;
    func_symbol->decl_column = declaration->location.column;
    func_symbol->decl_file = declaration->location.filename;
  }
  if (!func_symbol) {
    for (size_t i = 0; i < func_decl->parameter_count; i++)
      free(param_names_copy[i]);
    free(param_names_copy);
    free(param_types);
    return 0;
  }

  func_symbol->data.function.parameter_count = func_decl->parameter_count;
  func_symbol->data.function.parameter_names = param_names_copy;
  func_symbol->data.function.parameter_types = param_types;
  func_symbol->data.function.return_type = return_type;
  func_symbol->data.function.is_variadic = func_decl->is_variadic;
  func_symbol->data.function.is_c_variadic = func_decl->is_c_variadic;
  func_symbol->is_kernel = func_decl->is_kernel;
  func_symbol->is_rule = func_decl->is_rule || func_decl->meta_role;
  func_symbol->is_noreturn = func_decl->is_noreturn;
  func_symbol->is_meta = func_decl->meta_role != META_ROLE_NONE;
  func_symbol->kernel_block[0] = func_decl->kernel_block[0];
  func_symbol->kernel_block[1] = func_decl->kernel_block[1];
  func_symbol->kernel_block[2] = func_decl->kernel_block[2];
  func_symbol->kernel_threads_per_item = func_decl->kernel_threads_per_item;
  func_symbol->is_extern = func_decl->is_extern;
  if (func_decl->is_extern) {
    const char *effective_link_name = type_checker_decl_link_name(
        func_decl->name, func_decl->is_extern, func_decl->link_name);
    func_symbol->link_name =
        effective_link_name ? strdup(effective_link_name) : NULL;
    if (!func_symbol->link_name) {
      symbol_destroy(func_symbol);
      return 0;
    }
  }
  func_symbol->is_initialized = 0;
  func_symbol->is_forward_declaration = 1;

  if (!symbol_table_declare_forward(checker->symbol_table, func_symbol)) {
    symbol_destroy(func_symbol);
    return 0;
  }

  return 1;
}

static const char *type_decl_name(const ASTNode *decl) {
  if (!decl) {
    return NULL;
  }
  if (decl->type == AST_STRUCT_DECLARATION) {
    const StructDeclaration *s = (const StructDeclaration *)decl->data;
    return s ? s->name : NULL;
  }
  if (decl->type == AST_ENUM_DECLARATION) {
    const EnumDeclaration *en = (const EnumDeclaration *)decl->data;
    return en ? en->name : NULL;
  }
  if (decl->type == AST_TYPE_DECLARATION) {
    const TypeDeclaration *td = (const TypeDeclaration *)decl->data;
    return td ? td->name : NULL;
  }
  return NULL;
}

static int type_text_names(const char *text, const char *what) {
  size_t length;
  const char *at;

  if (!text || !what || !*what) {
    return 0;
  }
  length = strlen(what);
  for (at = strstr(text, what); at; at = strstr(at + 1, what)) {
    int left_ok = at == text || (!isalnum((unsigned char)at[-1]) &&
                                 at[-1] != '_');
    char right = at[length];
    int right_ok = !isalnum((unsigned char)right) && right != '_';
    if (left_ok && right_ok) {
      return 1;
    }
  }
  return 0;
}

static int type_text_names_by_value(const char *text, const char *what) {
  size_t length;
  const char *at;

  if (!text || !what || !*what) {
    return 0;
  }
  length = strlen(what);
  for (at = strstr(text, what); at; at = strstr(at + 1, what)) {
    const char *after;
    int left_ok = at == text || (!isalnum((unsigned char)at[-1]) &&
                                 at[-1] != '_');
    char right = at[length];
    int right_ok = !isalnum((unsigned char)right) && right != '_';
    if (!left_ok || !right_ok) {
      continue;
    }
    after = at + length;
    for (;;) {
      while (*after == ' ' || *after == '	') {
        after++;
      }
      if (*after == '[') {
        const char *close = strchr(after, ']');
        if (!close) {
          break;
        }
        after = close + 1;
        continue;
      }
      break;
    }
    if (*after == '*') {
      continue;
    }
    return 1;
  }
  return 0;
}

static int type_decl_holds_by_value(const ASTNode *decl, const char *name) {
  size_t i;
  if (!decl || !name) {
    return 0;
  }
  if (decl->type == AST_STRUCT_DECLARATION) {
    const StructDeclaration *s = (const StructDeclaration *)decl->data;
    if (!s) {
      return 0;
    }
    for (i = 0; i < s->field_count; i++) {
      if (type_text_names_by_value(s->field_types ? s->field_types[i] : NULL,
                                   name)) {
        return 1;
      }
    }
    return 0;
  }
  if (decl->type == AST_ENUM_DECLARATION) {
    const EnumDeclaration *en = (const EnumDeclaration *)decl->data;
    if (!en) {
      return 0;
    }
    for (i = 0; i < en->variant_count; i++) {
      if (type_text_names_by_value(en->variants[i].payload_type, name)) {
        return 1;
      }
    }
  }
  return 0;
}

static int type_decl_refers_to(const ASTNode *decl, const char *name) {
  size_t i;
  if (!decl || !name) {
    return 0;
  }
  if (decl->type == AST_TYPE_DECLARATION) {
    const TypeDeclaration *td = (const TypeDeclaration *)decl->data;
    return td && type_text_names(td->base_type, name);
  }
  if (decl->type == AST_STRUCT_DECLARATION) {
    const StructDeclaration *s = (const StructDeclaration *)decl->data;
    if (!s) {
      return 0;
    }
    for (i = 0; i < s->field_count; i++) {
      if (type_text_names(s->field_types ? s->field_types[i] : NULL, name)) {
        return 1;
      }
    }
    return 0;
  }
  if (decl->type == AST_ENUM_DECLARATION) {
    const EnumDeclaration *en = (const EnumDeclaration *)decl->data;
    if (!en) {
      return 0;
    }
    for (i = 0; i < en->variant_count; i++) {
      if (type_text_names(en->variants[i].payload_type, name)) {
        return 1;
      }
    }
  }
  return 0;
}

static int type_checker_report_type_cycles(TypeChecker *checker,
                                           Program *prog, char *pending,
                                           size_t *remaining_out) {
  size_t remaining = *remaining_out;
  size_t i, j;
  int ok = 1;

  for (i = 0; i < prog->declaration_count; i++) {
    const char *self;
    if (!pending[i]) {
      continue;
    }
    self = type_decl_name(prog->declarations[i]);
    if (!self) {
      continue;
    }
    for (j = 0; j < prog->declaration_count; j++) {
      const char *other;
      if (j == i || !pending[j]) {
        continue;
      }
      other = type_decl_name(prog->declarations[j]);
      if (!other || !type_decl_holds_by_value(prog->declarations[i],
                                              other) ||
          !type_decl_holds_by_value(prog->declarations[j], self)) {
        continue;
      }
      {
        const ASTNode *values = NULL;
        const char *owner = NULL;
        if (prog->declarations[j]->type == AST_STRUCT_DECLARATION &&
            ((const StructDeclaration *)prog->declarations[j]->data)
                ->variant_enum &&
            strcmp(((const StructDeclaration *)prog->declarations[j]->data)
                       ->variant_enum,
                   self) == 0) {
          values = prog->declarations[j];
          owner = self;
        } else if (prog->declarations[i]->type == AST_STRUCT_DECLARATION &&
                   ((const StructDeclaration *)prog->declarations[i]->data)
                       ->variant_enum &&
                   strcmp(((const StructDeclaration *)prog->declarations[i]
                               ->data)
                              ->variant_enum,
                          other) == 0) {
          values = prog->declarations[i];
          owner = other;
        }
        if (values) {
          type_checker_set_error_at_location(
              checker, prog->declarations[i]->location,
              "'%s' stores a value of itself in variant '%s', so it has no "
              "size. Hold it by pointer: '%s*'",
              owner, ((const StructDeclaration *)values->data)->variant_name,
              owner);
        } else {
          type_checker_set_error_at_location(
              checker, prog->declarations[i]->location,
              "'%s' and '%s' each store a value of the other, so neither has "
              "a size. Hold one of them by pointer: '%s*'",
              self, other, other);
        }
      }
      ok = 0;
      pending[i] = 0;
      pending[j] = 0;
      remaining -= 2;
      break;
    }
  }
  for (i = 0; i < prog->declaration_count; i++) {
    if (pending[i] &&
        (prog->declarations[i]->type == AST_STRUCT_DECLARATION ||
         prog->declarations[i]->type == AST_ENUM_DECLARATION)) {
      type_checker_declare_struct_placeholder(checker,
                                              prog->declarations[i]);
    }
  }
  *remaining_out = remaining;
  return ok;
}

static int type_decl_waits_on(const ASTNode *decl, const char *name,
                              int by_value_only) {
  return by_value_only ? type_decl_holds_by_value(decl, name)
                       : type_decl_refers_to(decl, name);
}

static void type_checker_predeclare_waiting_constants(TypeChecker *checker,
                                                      Program *prog);

static int type_decl_waits_on_constant(const TypeChecker *checker,
                                       const ASTNode *decl) {
  for (size_t i = 0; i < checker->waiting_constant_count; i++) {
    const VarDeclaration *constant =
        (const VarDeclaration *)checker->waiting_constants[i]->data;
    if (type_decl_refers_to(decl, constant->name)) {
      return 1;
    }
  }
  return 0;
}

typedef struct {
  size_t *items;
  size_t count;
  size_t capacity;
} TypeDeps;

typedef struct {
  const char **keys;
  size_t *first;
  size_t size;
  size_t *next;
  const char **names;
} TypeNameIndex;

static size_t type_name_slot(const TypeNameIndex *index, const char *key) {
  uintptr_t v = (uintptr_t)key;
  v ^= v >> 17;
  v *= (uintptr_t)0x9E3779B97F4A7C15ull;
  v ^= v >> 29;
  size_t h = (size_t)v & (index->size - 1);
  while (index->keys[h] && index->keys[h] != key) {
    h = (h + 1) & (index->size - 1);
  }
  return h;
}

static void type_deps_add(TypeDeps *deps, size_t j) {
  for (size_t k = 0; k < deps->count; k++) {
    if (deps->items[k] == j) {
      return;
    }
  }
  if (deps->count == deps->capacity) {
    size_t capacity = deps->capacity ? deps->capacity * 2 : 4;
    size_t *grown = realloc(deps->items, capacity * sizeof(size_t));
    if (!grown) {
      return;
    }
    deps->items = grown;
    deps->capacity = capacity;
  }
  deps->items[deps->count++] = j;
}

static void type_deps_scan(const TypeNameIndex *index, Program *prog,
                           size_t i, const char *text, int by_value_only,
                           TypeDeps *deps) {
  ASTNode *decl = prog->declarations[i];
  const char *self = index->names[i];
  for (const char *c = text; c && *c;) {
    if (!isalnum((unsigned char)*c) && *c != '_') {
      c++;
      continue;
    }
    const char *start = c;
    while (isalnum((unsigned char)*c) || *c == '_') {
      c++;
    }
    const char *key = string_intern_n(start, (size_t)(c - start));
    if (!key) {
      continue;
    }
    size_t h = type_name_slot(index, key);
    if (!index->keys[h]) {
      continue;
    }
    for (size_t j = index->first[h]; j != (size_t)-1; j = index->next[j]) {
      if (j != i && key != self &&
          type_decl_waits_on(decl, key, by_value_only)) {
        type_deps_add(deps, j);
      }
    }
  }
}

static TypeDeps *type_deps_build(Program *prog, const char *pending,
                                 int by_value_only) {
  size_t n = prog->declaration_count;
  TypeNameIndex index = {0};
  TypeDeps *deps = calloc(n ? n : 1, sizeof(TypeDeps));
  index.size = 64;
  while (index.size < n * 2) {
    index.size *= 2;
  }
  index.keys = calloc(index.size, sizeof(char *));
  index.first = malloc(index.size * sizeof(size_t));
  index.next = malloc((n ? n : 1) * sizeof(size_t));
  index.names = calloc(n ? n : 1, sizeof(char *));
  if (!deps || !index.keys || !index.first || !index.next || !index.names) {
    free(deps);
    free(index.keys);
    free(index.first);
    free(index.next);
    free(index.names);
    return NULL;
  }
  for (size_t i = 0; i < n; i++) {
    index.next[i] = (size_t)-1;
    const char *name = pending[i] ? type_decl_name(prog->declarations[i]) : NULL;
    index.names[i] = name ? string_intern(name) : NULL;
  }
  for (size_t i = n; i-- > 0;) {
    if (!index.names[i]) {
      continue;
    }
    size_t h = type_name_slot(&index, index.names[i]);
    if (!index.keys[h]) {
      index.keys[h] = index.names[i];
      index.first[h] = (size_t)-1;
    }
    index.next[i] = index.first[h];
    index.first[h] = i;
  }
  size_t odd_count = 0;
  size_t *odd = malloc((n ? n : 1) * sizeof(size_t));
  for (size_t j = 0; odd && j < n; j++) {
    const char *name = index.names[j];
    int word = name != NULL;
    for (const char *c = name; word && *c; c++) {
      word = isalnum((unsigned char)*c) || *c == '_';
    }
    if (name && !word) {
      odd[odd_count++] = j;
    }
  }
  for (size_t i = 0; i < n; i++) {
    ASTNode *decl = prog->declarations[i];
    if (!pending[i] || !decl) {
      continue;
    }
    for (size_t k = 0; k < odd_count; k++) {
      size_t j = odd[k];
      if (j != i && index.names[j] != index.names[i] &&
          type_decl_waits_on(decl, index.names[j], by_value_only)) {
        type_deps_add(&deps[i], j);
      }
    }
    if (decl->type == AST_TYPE_DECLARATION && decl->data) {
      type_deps_scan(&index, prog, i,
                     ((const TypeDeclaration *)decl->data)->base_type,
                     by_value_only, &deps[i]);
    } else if (decl->type == AST_STRUCT_DECLARATION && decl->data) {
      const StructDeclaration *s = (const StructDeclaration *)decl->data;
      for (size_t f = 0; s->field_types && f < s->field_count; f++) {
        type_deps_scan(&index, prog, i, s->field_types[f], by_value_only,
                       &deps[i]);
      }
    } else if (decl->type == AST_ENUM_DECLARATION && decl->data) {
      const EnumDeclaration *en = (const EnumDeclaration *)decl->data;
      for (size_t v = 0; v < en->variant_count; v++) {
        type_deps_scan(&index, prog, i, en->variants[v].payload_type,
                       by_value_only, &deps[i]);
      }
    }
  }
  free(odd);
  free(index.keys);
  free(index.first);
  free(index.next);
  free(index.names);
  return deps;
}

static void type_deps_free(TypeDeps *deps, size_t n) {
  for (size_t i = 0; deps && i < n; i++) {
    free(deps[i].items);
  }
  free(deps);
}

static int type_decl_waiting(TypeChecker *checker, Program *prog,
                             const char *pending, size_t i,
                             const TypeDeps *deps) {
  ASTNode *decl = prog->declarations[i];
  if (type_decl_waits_on_constant(checker, decl)) {
    return 1;
  }
  for (size_t k = 0; k < deps[i].count; k++) {
    if (pending[deps[i].items[k]]) {
      return 1;
    }
  }
  return 0;
}

static int type_checker_settle_one(TypeChecker *checker, ASTNode *decl) {
  ComptimeDeclScope expansion;
  int ok;
  decl->type_registered = 1;
  type_checker_enter_expansion_decl(checker, decl, &expansion);
  ok = decl->type == AST_TYPE_DECLARATION
           ? type_checker_process_type_declaration(checker, decl)
           : decl->type == AST_STRUCT_DECLARATION
                 ? type_checker_process_struct_declaration(checker, decl)
                 : type_checker_process_enum_declaration(checker, decl);
  type_checker_leave_expansion_decl(checker, &expansion);
  return ok;
}

int type_checker_settle_declaration(TypeChecker *checker, ASTNode *decl) {
  if (!checker || !decl || decl->type_registered) {
    return 1;
  }
  return type_checker_settle_one(checker, decl);
}

static void type_checker_settle_types(TypeChecker *checker, Program *prog,
                                      char *pending, size_t *remaining,
                                      int by_value_only, int *ok) {
  if (*remaining == 0) {
    return;
  }
  TypeDeps *deps = type_deps_build(prog, pending, by_value_only);
  size_t deps_count = prog->declaration_count;
  if (!deps) {
    *ok = 0;
    return;
  }
  while (*remaining > 0) {
    size_t settled = 0;
    for (size_t i = 0; i < deps_count; i++) {
      if (pending[i] && prog->declarations[i]->type_registered) {
        pending[i] = 0;
        (*remaining)--;
        settled++;
        continue;
      }
      if (!pending[i] ||
          type_decl_waiting(checker, prog, pending, i, deps)) {
        continue;
      }
      pending[i] = 0;
      (*remaining)--;
      settled++;
      if (!type_checker_settle_one(checker, prog->declarations[i])) {
        *ok = 0;
      }
    }
    if (settled == 0) {
      break;
    }
    type_checker_predeclare_waiting_constants(checker, prog);
  }
  type_deps_free(deps, deps_count);
}

static int type_checker_register_types(TypeChecker *checker, Program *prog,
                                       int generated_only) {
  int ok = 1;
  char *pending = calloc(prog->declaration_count, 1);
  size_t remaining = 0;
  size_t i;

  type_checker_note_declared_names(checker, prog);
  for (i = 0; i < prog->declaration_count; i++) {
    ASTNode *decl = prog->declarations[i];
    ComptimeDeclScope expansion;
    if (!decl || (decl->type != AST_STRUCT_DECLARATION &&
                  decl->type != AST_ENUM_DECLARATION &&
                  decl->type != AST_TYPE_DECLARATION)) {
      continue;
    }
    if (decl->type_registered) {
      continue;
    }
    type_checker_enter_expansion_decl(checker, decl, &expansion);
    if ((expansion.bindings_pushed > 0) == generated_only) {
      if (pending) {
        pending[i] = 1;
        remaining++;
      }
    }
    type_checker_leave_expansion_decl(checker, &expansion);
  }

  if (pending) {
    type_checker_settle_types(checker, prog, pending, &remaining, 0, &ok);
  }
  if (pending && remaining > 0) {
    if (!type_checker_report_type_cycles(checker, prog, pending,
                                         &remaining)) {
      ok = 0;
    }
    type_checker_settle_types(checker, prog, pending, &remaining, 1, &ok);
  }

  for (i = 0; i < prog->declaration_count; i++) {
    ASTNode *decl;
    ComptimeDeclScope expansion;
    if (pending && !pending[i]) {
      continue;
    }
    decl = prog->declarations[i];
    if (!decl || decl->type_registered ||
        (decl->type != AST_STRUCT_DECLARATION &&
         decl->type != AST_ENUM_DECLARATION)) {
      continue;
    }
    type_checker_enter_expansion_decl(checker, decl, &expansion);
    if ((expansion.bindings_pushed > 0) == generated_only) {
      if (decl->type == AST_STRUCT_DECLARATION
              ? !type_checker_process_struct_declaration(checker, decl)
              : !type_checker_process_enum_declaration(checker, decl)) {
        ok = 0;
      }
    }
    type_checker_leave_expansion_decl(checker, &expansion);
  }

  free(pending);
  return ok;
}

int type_checker_register_generated_types(TypeChecker *checker,
                                          ASTNode *program) {
  Program *prog = program && program->type == AST_PROGRAM
                      ? (Program *)program->data
                      : NULL;
  if (!checker || !prog) {
    return 1;
  }
  return type_checker_register_types(checker, prog, 1);
}

/* null when name is not a plain alias */
static const char *predeclare_alias_base(Program *prog, const char *name) {
  for (size_t i = 0; name && i < prog->declaration_count; i++) {
    ASTNode *decl = prog->declarations[i];
    const TypeDeclaration *td;
    if (!decl || decl->type != AST_TYPE_DECLARATION || !decl->data) {
      continue;
    }
    td = (const TypeDeclaration *)decl->data;
    if (td->name && strcmp(td->name, name) == 0) {
      if (td->predicate || td->type_param_count > 0) {
        return NULL;
      }
      return td->base_type;
    }
  }
  return NULL;
}

/* types register after constants are predeclared, so an alias is followed to its type */
static Type *predeclare_integer_type(TypeChecker *checker, Program *prog,
                                     const char *name) {
  Type *type = type_checker_get_type_by_name(checker, name);
  for (int depth = 0; !type && name && depth < 16; depth++) {
    name = predeclare_alias_base(prog, name);
    if (name) {
      type = type_checker_get_type_by_name(checker, name);
    }
  }
  return type;
}

/* a constant predeclared through an alias takes the alias type once types register */
static void type_checker_retype_predeclared_constants(TypeChecker *checker,
                                                      Program *prog) {
  for (size_t i = 0; i < prog->declaration_count; i++) {
    ASTNode *decl = prog->declarations[i];
    VarDeclaration *var_decl;
    Symbol *symbol;
    Type *written;
    if (!decl || decl->type != AST_VAR_DECLARATION || !decl->data ||
        !decl->type_registered) {
      continue;
    }
    var_decl = (VarDeclaration *)decl->data;
    if (!var_decl->is_const || !var_decl->name || !var_decl->type_name) {
      continue;
    }
    symbol = symbol_table_lookup_current_scope(checker->symbol_table,
                                               var_decl->name);
    written = type_checker_get_type_by_name(checker, var_decl->type_name);
    if (symbol && symbol->kind == SYMBOL_CONSTANT && written &&
        symbol->type != written && type_checker_is_integer_type(written)) {
      symbol->type = written;
    }
  }
}

static void predeclare_forget_types(ASTNode *node) {
  if (!node) {
    return;
  }
  node->resolved_type = NULL;
  for (size_t i = 0; i < node->child_count; i++) {
    predeclare_forget_types(node->children[i]);
  }
}

static int expression_names_unregistered_type(const ASTNode *node,
                                              const Program *prog) {
  if (!node) {
    return 0;
  }
  if (node->type == AST_IDENTIFIER && node->data) {
    const char *text = ((const Identifier *)node->data)->name;
    for (size_t i = 0; i < prog->declaration_count; i++) {
      const ASTNode *decl = prog->declarations[i];
      if (decl && !decl->type_registered &&
          type_text_names(text, type_decl_name(decl))) {
        return 1;
      }
    }
  }
  for (size_t i = 0; i < node->child_count; i++) {
    if (expression_names_unregistered_type(node->children[i], prog)) {
      return 1;
    }
  }
  return 0;
}

static int expression_names_waiting_constant(const TypeChecker *checker,
                                             const ASTNode *node,
                                             const ASTNode *self) {
  if (!node) {
    return 0;
  }
  if (node->type == AST_IDENTIFIER && node->data) {
    const char *text = ((const Identifier *)node->data)->name;
    for (size_t i = 0; i < checker->waiting_constant_count; i++) {
      const ASTNode *held = checker->waiting_constants[i];
      if (held != self &&
          type_text_names(text, ((const VarDeclaration *)held->data)->name)) {
        return 1;
      }
    }
  }
  for (size_t i = 0; i < node->child_count; i++) {
    if (expression_names_waiting_constant(checker, node->children[i], self)) {
      return 1;
    }
  }
  return 0;
}

static void type_checker_predeclare_constant(TypeChecker *checker,
                                             Program *prog, ASTNode *decl) {
  VarDeclaration *var_decl = (VarDeclaration *)decl->data;
  Type *type = predeclare_integer_type(checker, prog, var_decl->type_name);
  Symbol *symbol;
  long long value = 0;
  int evaluated;
  if (!type || !type_checker_is_integer_type(type) ||
      symbol_table_lookup_current_scope(checker->symbol_table,
                                        var_decl->name)) {
    return;
  }
  evaluated = type_checker_eval_integer_constant_with_checker(
      checker, var_decl->initializer, &value);
  predeclare_forget_types(var_decl->initializer);
  if (!evaluated) {
    return;
  }
  symbol = symbol_create(var_decl->name, SYMBOL_CONSTANT, type);
  if (!symbol) {
    return;
  }
  symbol->data.constant.value = value;
  symbol->has_constant_value = 1;
  symbol->constant_integer_value = value;
  symbol->is_initialized = 1;
  if (!symbol_table_declare(checker->symbol_table, symbol)) {
    symbol_destroy(symbol);
    return;
  }
  decl->type_registered = 1;
}

static void type_checker_predeclare_waiting_constants(TypeChecker *checker,
                                                      Program *prog) {
  size_t i = 0;
  while (i < checker->waiting_constant_count) {
    ASTNode *decl = checker->waiting_constants[i];
    const VarDeclaration *var_decl = (const VarDeclaration *)decl->data;
    if (expression_names_unregistered_type(var_decl->initializer, prog) ||
        expression_names_waiting_constant(checker, var_decl->initializer,
                                          decl)) {
      i++;
      continue;
    }
    checker->waiting_constant_count--;
    memmove(checker->waiting_constants + i, checker->waiting_constants + i + 1,
            (checker->waiting_constant_count - i) * sizeof(ASTNode *));
    type_checker_predeclare_constant(checker, prog, decl);
    i = 0;
  }
}

static int type_checker_hold_constant(TypeChecker *checker, ASTNode *decl) {
  size_t count = checker->waiting_constant_count;
  ASTNode **grown =
      realloc(checker->waiting_constants, (count + 1) * sizeof(ASTNode *));
  if (!grown) {
    return 0;
  }
  grown[count] = decl;
  checker->waiting_constants = grown;
  checker->waiting_constant_count = count + 1;
  return 1;
}

static const VarDeclaration *predeclarable_constant(const ASTNode *decl) {
  const VarDeclaration *var_decl =
      decl && decl->type == AST_VAR_DECLARATION
          ? (const VarDeclaration *)decl->data
          : NULL;
  return var_decl && var_decl->is_const && !var_decl->is_extern &&
                 var_decl->name && var_decl->type_name && var_decl->initializer
             ? var_decl
             : NULL;
}

static int type_checker_constant_is_held(const TypeChecker *checker,
                                         const ASTNode *decl) {
  for (size_t i = 0; i < checker->waiting_constant_count; i++) {
    if (checker->waiting_constants[i] == decl) {
      return 1;
    }
  }
  return 0;
}

static void type_checker_hold_type_constants(TypeChecker *checker,
                                             const Program *prog) {
  size_t held;
  for (size_t i = 0; i < prog->declaration_count; i++) {
    const VarDeclaration *constant =
        predeclarable_constant(prog->declarations[i]);
    if (constant &&
        expression_names_unregistered_type(constant->initializer, prog) &&
        !type_checker_hold_constant(checker, prog->declarations[i])) {
      return;
    }
  }
  do {
    held = checker->waiting_constant_count;
    for (size_t i = 0; held > 0 && i < prog->declaration_count; i++) {
      ASTNode *decl = prog->declarations[i];
      const VarDeclaration *constant = predeclarable_constant(decl);
      if (constant && !type_checker_constant_is_held(checker, decl) &&
          expression_names_waiting_constant(checker, constant->initializer,
                                            decl) &&
          !type_checker_hold_constant(checker, decl)) {
        return;
      }
    }
  } while (checker->waiting_constant_count > held);
}

static void type_checker_predeclare_integer_constants(TypeChecker *checker,
                                                     Program *prog) {
  type_checker_hold_type_constants(checker, prog);
  for (size_t i = 0; i < prog->declaration_count; i++) {
    ASTNode *decl = prog->declarations[i];
    if (predeclarable_constant(decl) &&
        !type_checker_constant_is_held(checker, decl)) {
      type_checker_predeclare_constant(checker, prog, decl);
    }
  }
}

int type_checker_prepare_directives(TypeChecker *checker, ASTNode *program) {
  Program *prog = (Program *)program->data;
  int ok = 1;
  checker->module_program = program;

  for (size_t i = 0; i < prog->declaration_count; i++) {
    ASTNode *decl = prog->declarations[i];
    const char *declared = NULL;
    if (!decl || !decl->data)
      continue;
    if (decl->type == AST_STRUCT_DECLARATION)
      declared = ((StructDeclaration *)decl->data)->name;
    else if (decl->type == AST_ENUM_DECLARATION)
      declared = ((EnumDeclaration *)decl->data)->name;
    else if (decl->type == AST_TYPE_DECLARATION)
      declared = ((TypeDeclaration *)decl->data)->name;
    if (declared && strcmp(declared, "Kind") == 0 && !checker->builtin_kind)
      checker->user_declares_kind = 1;
  }

  type_checker_predeclare_integer_constants(checker, prog);
  if (!schedule_expand(checker, program, checker->error_reporter,
                       &checker->schedule_stats)) {
    ok = 0;
  }
  if (!type_checker_register_effects(checker, program)) {
    ok = 0;
  }
  if (!type_checker_register_types(checker, prog, 0)) {
    ok = 0;
  }
  type_checker_retype_predeclared_constants(checker, prog);

  if (!type_checker_expand_comptime_block(checker, program, 1)) {
    ok = 0;
  }
  return ok;
}

typedef struct {
  TypeChecker *checker;
  ASTNode **decls;
  size_t count;
  size_t *slots;
  size_t mask;
  int ok;
} CalleeOrder;

static int type_checker_check_function_now(TypeChecker *checker,
                                           ASTNode *decl) {
  ComptimeDeclScope expansion;
  int ok;
  FunctionDeclaration *fd = (FunctionDeclaration *)decl->data;
  fd->body_checked = 1;
  int noted = 0;
  if (fd->is_generic_instance && fd->instance_site.line > 0 &&
      fd->instance_written && checker->error_reporter) {
    char note[400];
    snprintf(note, sizeof(note), "in %s, the copy this call makes",
             fd->instance_written);
    SourceSpan span = source_span_from_location(fd->instance_site, 1);
    noted = error_reporter_push_note_frame(checker->error_reporter, span, note);
  }
  type_checker_enter_expansion_decl(checker, decl, &expansion);
  ok = type_checker_process_declaration(checker, decl);
  type_checker_leave_expansion_decl(checker, &expansion);
  if (noted) {
    error_reporter_pop_note_frame(checker->error_reporter);
  }
  if (ok) {
    type_checker_warn_copy_writes(checker, decl);
    type_checker_warn_loop_copy_writes(checker, decl);
    type_checker_warn_closure_copies(checker, decl);
  }
  return ok;
}

static size_t callee_order_slot(const CalleeOrder *order, const char *name) {
  size_t h = mettle_fnv1a_hash(name) & order->mask;
  while (order->slots[h]) {
    const FunctionDeclaration *fn =
        (const FunctionDeclaration *)order->decls[order->slots[h] - 1]->data;
    if (strcmp(fn->name, name) == 0) {
      break;
    }
    h = (h + 1u) & order->mask;
  }
  return h;
}

static void callee_order_visit(CalleeOrder *order, ASTNode *decl, int depth);

static void callee_order_calls(CalleeOrder *order, const ASTNode *node,
                               int depth) {
  if (!node) {
    return;
  }
  if (node->type == AST_FUNCTION_CALL && node->data) {
    const CallExpression *call = (const CallExpression *)node->data;
    if (call->function_name && !call->object) {
      size_t at = order->slots[callee_order_slot(order, call->function_name)];
      if (at) {
        callee_order_visit(order, order->decls[at - 1], depth + 1);
      }
    }
  }
  for (size_t i = 0; i < node->child_count; i++) {
    callee_order_calls(order, node->children[i], depth);
  }
}

static void callee_order_visit(CalleeOrder *order, ASTNode *decl, int depth) {
  FunctionDeclaration *fn = (FunctionDeclaration *)decl->data;
  if (fn->body_checked || fn->body_visiting) {
    return;
  }
  fn->body_visiting = 1;
  if (depth < 200) {
    callee_order_calls(order, fn->body, depth);
  }
  fn->body_visiting = 0;
  if (!fn->body_checked &&
      !type_checker_check_function_now(order->checker, decl)) {
    order->ok = 0;
  }
}

static int type_checker_check_functions_callees_first(TypeChecker *checker,
                                                      Program *prog) {
  CalleeOrder order;
  size_t capacity = 16;
  memset(&order, 0, sizeof(order));
  order.checker = checker;
  order.count = prog->declaration_count;
  order.ok = 1;
  while (capacity < order.count * 2) {
    capacity *= 2;
  }
  order.decls = malloc((order.count + 1) * sizeof(ASTNode *));
  order.slots = calloc(capacity, sizeof(size_t));
  order.mask = capacity - 1;
  if (!order.decls || !order.slots) {
    free(order.decls);
    free(order.slots);
    return 1;
  }
  memcpy(order.decls, prog->declarations, order.count * sizeof(ASTNode *));
  for (size_t i = 0; i < order.count; i++) {
    ASTNode *decl = order.decls[i];
    if (decl && decl->type == AST_FUNCTION_DECLARATION && decl->data) {
      FunctionDeclaration *fn = (FunctionDeclaration *)decl->data;
      fn->body_checked = 0;
      fn->body_visiting = 0;
      if (fn->name) {
        size_t h = callee_order_slot(&order, fn->name);
        if (!order.slots[h]) {
          order.slots[h] = i + 1;
        }
      }
    }
  }
  for (size_t i = 0; i < order.count; i++) {
    ASTNode *decl = order.decls[i];
    if (decl && decl->type == AST_FUNCTION_DECLARATION && decl->data) {
      callee_order_visit(&order, decl, 0);
    }
  }
  free(order.decls);
  free(order.slots);
  return order.ok;
}

int type_checker_check_program(TypeChecker *checker, ASTNode *program) {
  if (!checker || !program || program->type != AST_PROGRAM) {
    return 0;
  }

  Program *prog = (Program *)program->data;
  if (!prog)
    return 0;

  int ok = type_checker_prepare_directives(checker, program);
  if (!type_checker_check_composed_names(checker, program)) {
    ok = 0;
  }
  if (!ok)
    return 0;

  type_checker_note_operators(checker, prog);
  if (!type_checker_register_types(checker, prog, 1)) {
    ok = 0;
  }

  for (size_t i = 0; i < prog->declaration_count; i++) {
    ASTNode *decl = prog->declarations[i];
    if (decl && decl->type == AST_FUNCTION_DECLARATION) {
      ComptimeDeclScope expansion;
      type_checker_enter_expansion_decl(checker, decl, &expansion);
      if (!type_checker_register_function_signature(checker, decl)) {
        ok = 0;
      }
      type_checker_leave_expansion_decl(checker, &expansion);
    }
  }

  for (size_t i = 0; i < prog->declaration_count; i++) {
    ASTNode *decl = prog->declarations[i];
    if (decl && decl->type == AST_TYPE_DECLARATION) {
      ComptimeDeclScope expansion;
      type_checker_enter_expansion_decl(checker, decl, &expansion);
      if (!type_checker_check_type_predicate(checker, decl)) {
        ok = 0;
      }
      type_checker_leave_expansion_decl(checker, &expansion);
    }
  }
  if (!ok)
    return 0;

  for (size_t i = 0; i < prog->declaration_count; i++) {
    ASTNode *decl = prog->declarations[i];
    ComptimeDeclScope expansion;
    if (!decl || decl->type == AST_STRUCT_DECLARATION ||
        decl->type == AST_ENUM_DECLARATION ||
        decl->type == AST_TYPE_DECLARATION ||
        decl->type == AST_FUNCTION_DECLARATION) {
      continue;
    }
    type_checker_enter_expansion_decl(checker, decl, &expansion);
    if (!type_checker_process_declaration(checker, decl)) {
      ok = 0;
    }
    type_checker_leave_expansion_decl(checker, &expansion);
  }
  if (!type_checker_check_functions_callees_first(checker, prog)) {
    ok = 0;
  }
  for (size_t i = 0; i < prog->declaration_count; i++) {
    ASTNode *decl = prog->declarations[i];
    if (decl && decl->type == AST_FUNCTION_DECLARATION && decl->data &&
        !((FunctionDeclaration *)decl->data)->body_checked &&
        !type_checker_check_function_now(checker, decl)) {
      ok = 0;
    }
  }

  if (!ok)
    return 0;

  if (!type_checker_check_program_memory(checker, program)) {
    return 0;
  }

  import_resolver_strip_check_only(program);
  return 1;
}

const char *type_checker_decl_link_name(const char *name, int is_extern,
                                               const char *link_name) {
  if (!is_extern) {
    return name;
  }
  if (link_name && link_name[0] != '\0') {
    return link_name;
  }
  return name;
}

const char *type_checker_symbol_link_name(const Symbol *symbol) {
  if (!symbol) {
    return NULL;
  }
  if (symbol->is_extern && symbol->link_name && symbol->link_name[0] != '\0') {
    return symbol->link_name;
  }
  return symbol->name;
}

int type_checker_link_name_matches_symbol(const Symbol *symbol,
                                                 const char *decl_name,
                                                 int decl_is_extern,
                                                 const char *decl_link_name) {
  const char *existing = type_checker_symbol_link_name(symbol);
  const char *incoming =
      type_checker_decl_link_name(decl_name, decl_is_extern, decl_link_name);
  if (!existing || !incoming) {
    return existing == incoming;
  }
  return strcmp(existing, incoming) == 0;
}
