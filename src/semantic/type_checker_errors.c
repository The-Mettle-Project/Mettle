#include "type_checker_internal.h"
#include "import_resolver.h"
#include "ownership.h"
#include "../runtime/owned.h"

void type_checker_set_error(TypeChecker *checker, const char *format, ...) {
  if (!checker || !format)
    return;

  free(checker->error_message);

  va_list args1, args2;
  va_start(args1, format);
  va_copy(args2, args1);

  int size = vsnprintf(NULL, 0, format, args1);
  va_end(args1);

  if (size < 0) {
    checker->error_message = NULL;
    checker->has_error = 1;
    va_end(args2);
    return;
  }

  checker->error_message = malloc(size + 1);
  if (checker->error_message) {
    vsnprintf(checker->error_message, size + 1, format, args2);
  }

  va_end(args2);
  checker->has_error = 1;
}

void type_checker_set_error_at_location(TypeChecker *checker,
                                        SourceLocation location,
                                        const char *format, ...) {
  if (!checker || !format)
    return;

  checker->has_error = 1;
  free(checker->error_message);

  va_list args;
  va_start(args, format);

  va_list args_copy;
  va_copy(args_copy, args);
  int size = vsnprintf(NULL, 0, format, args_copy);
  va_end(args_copy);

  if (size > 0) {
    checker->error_message = malloc(size + 1);
    if (checker->error_message) {
      vsnprintf(checker->error_message, size + 1, format, args);
    }
  }

  if (checker->error_reporter) {
    char *message = checker->error_message;
    SourceSpan span = source_span_from_location(location, 1);
    error_reporter_add_error_with_span(checker->error_reporter, ERROR_SEMANTIC,
                                       span, message);
  }

  va_end(args);
}

void type_checker_error_help(TypeChecker *checker, SourceLocation location,
                             const char *token, const char *message,
                             const char *label, const char *help) {
  if (!checker || !message)
    return;
  checker->has_error = 1;
  free(checker->error_message);
  checker->error_message = strdup(message);
  if (!checker->error_reporter)
    return;
  size_t length = token && token[0] ? strlen(token) : 1;
  SourceSpan span = source_span_from_location(location, length);
  if (token && token[0]) {
    span = error_reporter_span_snap_to_token(checker->error_reporter, span,
                                             token);
  }
  error_reporter_add_error_with_span_and_suggestion(
      checker->error_reporter, ERROR_SEMANTIC, span, message, help);
  if (label) {
    error_reporter_set_last_label(checker->error_reporter, label);
  }
}

void type_checker_describe_fields(const Type *type, const char *missing,
                                  char *out, size_t out_size) {
  if (!out || out_size == 0)
    return;
  out[0] = '\0';
  if (!type || !type->field_names || type->field_count == 0) {
    snprintf(out, out_size, "'%s' has no fields",
             type && type->name ? type->name : "this type");
    return;
  }
  char *closest = missing ? error_reporter_closest_candidate(
                                missing,
                                (const char *const *)type->field_names,
                                type->field_count)
                          : NULL;
  size_t used = 0;
  if (closest) {
    used += (size_t)snprintf(out + used, out_size - used,
                             "did you mean '%s'? ", closest);
    free(closest);
  }
  if (used < out_size) {
    used += (size_t)snprintf(out + used, out_size - used, "'%s' has %s ",
                             type->name ? type->name : "it",
                             type->field_count == 1 ? "field" : "fields");
  }
  for (size_t i = 0; i < type->field_count && used < out_size; i++) {
    const char *name = type->field_names[i] ? type->field_names[i] : "?";
    const char *separator =
        i == 0 ? "" : (i + 1 == type->field_count ? " and " : ", ");
    if (i >= 12) {
      snprintf(out + used, out_size - used, " and %zu more",
               type->field_count - i);
      break;
    }
    used += (size_t)snprintf(out + used, out_size - used, "%s'%s'", separator,
                             name);
  }
}

void type_checker_report_index_out_of_bounds(TypeChecker *checker,
                                             SourceLocation location,
                                             long long index,
                                             const Type *array_type) {
  char message[256];
  char help[256];
  char label[64];
  size_t size = array_type ? array_type->array_size : 0;
  snprintf(message, sizeof(message),
           "Array index %lld is out of bounds for '%s' (size %zu)", index,
           array_type && array_type->name ? array_type->name : "array", size);
  if (size > 0) {
    snprintf(help, sizeof(help),
             "indexes start at 0, so the valid ones are 0..%zu and the last "
             "element is [%zu]",
             size - 1, size - 1);
  } else {
    snprintf(help, sizeof(help), "this array has no elements");
  }
  snprintf(label, sizeof(label), "past the end of %zu element%s", size,
           size == 1 ? "" : "s");
  type_checker_error_help(checker, location, NULL, message,
                          index < 0 ? "negative index" : label, help);
}

void type_checker_struct_literal_example(const Type *type, const char *name,
                                         char *out, size_t out_size) {
  if (!out || out_size == 0)
    return;
  out[0] = '\0';
  if (!type || type->kind != TYPE_STRUCT || !name)
    return;
  size_t used = (size_t)snprintf(out, out_size,
                                 "build it with a literal that names each "
                                 "field: `var v: %s = {",
                                 name);
  for (size_t i = 0; i < type->field_count && i < 8 && used < out_size; i++) {
    used += (size_t)snprintf(out + used, out_size - used, "%s %s: ...",
                             i ? "," : "",
                             type->field_names[i] ? type->field_names[i] : "?");
  }
  if (used < out_size) {
    snprintf(out + used, out_size - used, "%s };`",
             type->field_count > 8 ? ", ..." : "");
  }
}

size_t type_checker_node_span_length(const ASTNode *node) {
  if (!node || !node->data)
    return 1;
  switch (node->type) {
  case AST_IDENTIFIER: {
    const Identifier *id = (const Identifier *)node->data;
    return id->name ? strlen(id->name) : 1;
  }
  case AST_STRING_LITERAL: {
    const StringLiteral *lit = (const StringLiteral *)node->data;
    return lit->value ? strlen(lit->value) + 2 : 1;
  }
  case AST_NUMBER_LITERAL: {
    const NumberLiteral *num = (const NumberLiteral *)node->data;
    char buf[64];
    int n;
    if (num->is_float)
      n = snprintf(buf, sizeof(buf), "%g", num->float_value);
    else
      n = snprintf(buf, sizeof(buf), "%lld", num->int_value);
    return n > 0 ? (size_t)n : 1;
  }
  case AST_FUNCTION_CALL: {
    const CallExpression *call = (const CallExpression *)node->data;
    return call->function_name ? strlen(call->function_name) : 1;
  }
  default:
    return 1;
  }
}

static char *type_checker_quoted_number_hint(TypeChecker *checker,
                                             SourceLocation location) {
  const char *source =
      location.filename
          ? error_reporter_source_for(checker->error_reporter,
                                      location.filename)
          : NULL;
  if (!source) {
    source = error_reporter_current_source_code(checker->error_reporter);
  }
  char *line = source && location.line
                   ? error_reporter_get_line_from_source(source, location.line)
                   : NULL;
  const char *open = NULL;
  if (line && location.column >= 1 && location.column <= strlen(line)) {
    open = strchr(line + location.column - 1, '"');
  }
  const char *close = open ? strchr(open + 1, '"') : NULL;
  int numeric = close && close > open + 1;
  int digits = 0;
  for (const char *c = open ? open + 1 : NULL; numeric && c < close; c++) {
    if (*c >= '0' && *c <= '9') {
      digits++;
    } else if (!(*c == '-' || *c == '+' || *c == '.' || *c == 'e' ||
                 *c == 'E' || *c == '_')) {
      numeric = 0;
    }
  }
  char hint[256];
  if (numeric && digits) {
    snprintf(hint, sizeof(hint), "drop the quotes: write %.*s, not %.*s",
             (int)(close - open - 1), open + 1, (int)(close - open + 1), open);
  } else {
    snprintf(hint, sizeof(hint),
             "a string is text and does not convert to a number; write a "
             "numeric literal, or parse the text when the program runs");
  }
  free(line);
  return mettle_strdup(hint);
}

static void type_checker_report_type_mismatch_span(TypeChecker *checker,
                                                   SourceLocation location,
                                                   size_t span_length,
                                                   const char *expected,
                                                   const char *actual) {
  if (!checker || !expected || !actual)
    return;
  expected = type_written_name(expected);
  actual = type_written_name(actual);

  char error_msg[512];
  int found_nothing = strcmp(actual, "void") == 0;
  if (found_nothing) {
    snprintf(error_msg, sizeof(error_msg),
             "This call returns no value, and '%s' is needed here", expected);
  } else {
    snprintf(error_msg, sizeof(error_msg),
             "Type mismatch: expected '%s', found '%s'", expected, actual);
  }

  checker->has_error = 1;
  free(checker->error_message);
  checker->error_message = strdup(error_msg);

  if (checker->error_reporter) {
    char *suggestion =
        error_reporter_suggest_for_type_mismatch(expected, actual);
    if (suggestion && strncmp(suggestion, "drop the quotes", 15) == 0) {
      char *literal_hint =
          type_checker_quoted_number_hint(checker, location);
      free(suggestion);
      suggestion = literal_hint;
    }
    SourceSpan span = source_span_from_location(location, span_length);
    if (suggestion) {
      error_reporter_add_error_with_span_and_suggestion(
          checker->error_reporter, ERROR_TYPE, span, error_msg, suggestion);
      free(suggestion);
    } else {
      error_reporter_add_error_with_span(checker->error_reporter, ERROR_TYPE,
                                         span, error_msg);
    }
    char label[192];
    if (found_nothing) {
      snprintf(label, sizeof(label),
               "its function declares no '-> %s' result", expected);
    } else {
      snprintf(label, sizeof(label), "expected '%s', found '%s'", expected,
               actual);
    }
    error_reporter_set_last_label(checker->error_reporter, label);
  }
}

void type_checker_report_type_mismatch(TypeChecker *checker,
                                       SourceLocation location,
                                       const char *expected,
                                       const char *actual) {
  type_checker_report_type_mismatch_span(checker, location, 1, expected,
                                         actual);
}

void type_checker_report_type_mismatch_node(TypeChecker *checker,
                                            const ASTNode *node,
                                            const char *expected,
                                            const char *actual) {
  if (!node) {
    return;
  }
  type_checker_report_type_mismatch_span(checker, node->location,
                                         type_checker_node_span_length(node),
                                         expected, actual);
}

int type_checker_reject_rawptr_element_use(TypeChecker *checker,
                                           SourceLocation location,
                                           const char *what) {
  char message[256];
  char help[256];
  SourceSpan span;

  if (!checker) {
    return 0;
  }
  snprintf(message, sizeof(message),
           "cannot %s a 'rawptr': it has no element type", what);
  snprintf(help, sizeof(help),
           "give the address a type first: `var p: int32* = raw;` and %s that",
           what);
  checker->has_error = 1;
  free(checker->error_message);
  checker->error_message = strdup(message);
  if (checker->error_reporter) {
    span = source_span_from_location(location, 1);
    error_reporter_add_error_with_span_and_suggestion(
        checker->error_reporter, ERROR_TYPE, span, message, help);
    error_reporter_set_last_label(checker->error_reporter,
                                  "an address with no element type");
  }
  return 1;
}

static void type_checker_format_bounds(const Type *type, char *out,
                                       size_t out_size) {
  long long min = 0;
  unsigned long long max = 0;
  if (!type_checker_integer_bounds(type, &min, &max)) {
    snprintf(out, out_size, "?");
    return;
  }
  snprintf(out, out_size, "%lld..%llu", min, max);
}

static size_t type_checker_spell_function(const Type *type, char *room,
                                          size_t room_size, size_t used) {
  const char *head = type->name && strncmp(type->name, "Fn(", 3) == 0
                         ? "Fn("
                         : "fn(";
  for (const char *c = head; *c && used + 1 < room_size; c++) {
    room[used++] = *c;
  }
  for (size_t i = 0; i < type->fn_param_count; i++) {
    const Type *param = type->fn_param_types ? type->fn_param_types[i] : NULL;
    const char *text = param && param->name ? param->name : "?";
    if (i > 0 && used + 2 < room_size) {
      room[used++] = ',';
      room[used++] = ' ';
    }
    if (param && param->kind == TYPE_FUNCTION_POINTER) {
      used = type_checker_spell_function(param, room, room_size, used);
    } else {
      for (const char *c = text; *c && used + 1 < room_size; c++) {
        room[used++] = *c;
      }
    }
  }
  const char *tail = type->fn_c_variadic ? ", .." : "";
  for (const char *c = tail; *c && used + 1 < room_size; c++) {
    room[used++] = *c;
  }
  const char *mid = ") -> ";
  for (const char *c = mid; *c && used + 1 < room_size; c++) {
    room[used++] = *c;
  }
  const Type *ret = type->fn_return_type;
  if (ret && ret->kind == TYPE_FUNCTION_POINTER) {
    used = type_checker_spell_function(ret, room, room_size, used);
  } else {
    const char *text = ret && ret->name ? ret->name : "void";
    for (const char *c = text; *c && used + 1 < room_size; c++) {
      room[used++] = *c;
    }
  }
  room[used] = '\0';
  return used;
}

const char *type_checker_spell_type(const Type *type, char *room,
                                    size_t room_size) {
  const char *name = type && type->name ? type->name : "?";
  if (type && type->kind == TYPE_FUNCTION_POINTER && room_size > 1) {
    type_checker_spell_function(type, room, room_size, 0);
    return room;
  }
  return type_written_name(name);
}

static const char *type_checker_spell_ref(const Type *type, const char *name,
                                          char *room, size_t room_size) {
  if (type && type->kind == TYPE_FUNCTION_POINTER && room_size > 1) {
    type_checker_spell_function(type, room, room_size, 0);
    return room;
  }
  if (!type_is_element_ref(type)) {
    return type_written_name(name);
  }
  snprintf(room, room_size, "%s*", type->base_type->name);
  return room;
}

static int type_checker_refuse_bare_pointer(TypeChecker *checker,
                                            SourceLocation where,
                                            const Type *dest_type,
                                            const Type *src_type) {
  char refused[600];
  if (!checker || !type_is_element_ref(dest_type) || !src_type ||
      src_type->kind != TYPE_POINTER) {
    return 0;
  }
  snprintf(refused, sizeof(refused),
           "'%s*' holds a base, an index and a count, and this value is a bare "
           "pointer. Allocate with 'new %s[n]', or wrap memory you already have "
           "as 'var a: %s[] = { data: p, length: n }', and take '&a[i]'. Only "
           "free(s.data) reads a slice's data pointer",
           dest_type->base_type->name, dest_type->base_type->name,
           dest_type->base_type->name);
  type_checker_set_error_at_location(checker, where, "%s", refused);
  if (checker->error_reporter) {
    error_reporter_set_last_code(checker->error_reporter, "L0003");
  }
  return 1;
}

static void type_checker_report_fn_kind_mismatch(
    TypeChecker *checker, SourceLocation where, size_t span_length,
    Type *dest_type, Type *src_type, const char *expected, const char *actual) {
  char expected_kind[256];
  char actual_kind[256];
  if (dest_type && src_type && dest_type->kind == TYPE_FUNCTION_POINTER &&
      src_type->kind == TYPE_FUNCTION_POINTER && strcmp(expected, actual) == 0 &&
      strncmp(expected + 1, "n(", 2) == 0 &&
      (dest_type->closure_env != NULL) != (src_type->closure_env != NULL)) {
    snprintf(expected_kind, sizeof(expected_kind), "%s%s",
             dest_type->closure_env ? "Fn" : "fn", expected + 2);
    snprintf(actual_kind, sizeof(actual_kind), "%s%s",
             src_type->closure_env ? "Fn" : "fn", actual + 2);
    expected = expected_kind;
    actual = actual_kind;
  }
  type_checker_report_type_mismatch_span(checker, where, span_length, expected,
                                         actual);
}

void type_checker_report_assign_mismatch(TypeChecker *checker,
                                         const ASTNode *src_expr,
                                         SourceLocation location,
                                         Type *dest_type, Type *src_type) {
  if (checker && checker->refine_failure) {
    type_checker_report_refinement_failure(checker, src_expr, location);
    return;
  }
  if (checker && checker->effect_failure) {
    type_checker_report_effect_failure(checker, src_expr, location);
    return;
  }
  const char *expected = dest_type && dest_type->name ? dest_type->name : "?";
  const char *actual = src_type && src_type->name ? src_type->name : "?";
  size_t span_length = src_expr ? type_checker_node_span_length(src_expr) : 1;
  SourceLocation where = src_expr ? src_expr->location : location;
  char expected_ref[160];
  char actual_ref[160];
  expected = type_checker_spell_ref(dest_type, expected, expected_ref, sizeof(expected_ref));
  actual = type_checker_spell_ref(src_type, actual, actual_ref, sizeof(actual_ref));
  if (type_checker_refuse_bare_pointer(checker, where, dest_type, src_type)) {
    return;
  }
  long long folded = 0;
  int is_integer_pair = dest_type && src_type &&
                        type_checker_is_integer_type(dest_type) &&
                        type_checker_is_integer_type(src_type) &&
                        dest_type->kind != TYPE_ENUM &&
                        src_type->kind != TYPE_ENUM;
  int is_float_narrow = dest_type && src_type &&
                        type_checker_is_floating_type(dest_type) &&
                        type_checker_is_floating_type(src_type) &&
                        (dest_type->kind == TYPE_FLOAT16 || dest_type->kind == TYPE_BFLOAT16) &&
                        (src_type->kind == TYPE_FLOAT32 || src_type->kind == TYPE_FLOAT64);
  int folds = 0;
  char message[512];
  char help[320];
  char bounds[80];
  SourceSpan span;

  if (!checker) {
    return;
  }
  if (is_float_narrow) {
    snprintf(message, sizeof(message),
             "Narrowing conversion from '%s' to '%s' needs a cast", actual,
             expected);
    snprintf(help, sizeof(help), "cast explicitly: (%s)value", expected);
    checker->has_error = 1;
    free(checker->error_message);
    checker->error_message = strdup(message);
    if (!checker->error_reporter) {
      return;
    }
    span = source_span_from_location(where, span_length);
    error_reporter_add_error_with_span_and_suggestion(
        checker->error_reporter, ERROR_TYPE, span, message, help);
    error_reporter_set_last_code(checker->error_reporter, "M0119");
    {
      char label[192];
      snprintf(label, sizeof(label), "'%s' value stored as '%s'", actual,
               expected);
      error_reporter_set_last_label(checker->error_reporter, label);
    }
    return;
  }
  if (!is_integer_pair) {
    type_checker_report_fn_kind_mismatch(checker, where, span_length, dest_type,
                                         src_type, expected, actual);
    return;
  }

  folds = src_expr && type_checker_eval_integer_constant_with_checker(
                          checker, (ASTNode *)src_expr, &folded);
  type_checker_format_bounds(dest_type, bounds, sizeof(bounds));

  if (folds) {
    int src_unsigned = src_type->kind == TYPE_UINT8 ||
                       src_type->kind == TYPE_UINT16 ||
                       src_type->kind == TYPE_UINT32 ||
                       src_type->kind == TYPE_UINT64;
    if (src_unsigned) {
      snprintf(message, sizeof(message),
               "Integer %llu is out of range for '%s'",
               (unsigned long long)folded, expected);
    } else {
      snprintf(message, sizeof(message), "Integer %lld is out of range for '%s'",
               folded, expected);
    }
    snprintf(help, sizeof(help),
             "'%s' holds %s. Widen the type, or cast to say the wrap is meant: "
             "(%s)value",
             expected, bounds, expected);
  } else {
    snprintf(message, sizeof(message),
             "Narrowing conversion from '%s' to '%s' needs a cast", actual,
             expected);
    snprintf(help, sizeof(help),
             "cast explicitly: (%s)value. '%s' holds %s, so a value outside it "
             "wraps rather than trapping",
             expected, expected, bounds);
  }

  checker->has_error = 1;
  free(checker->error_message);
  checker->error_message = strdup(message);
  if (!checker->error_reporter) {
    return;
  }
  span = source_span_from_location(where, span_length);
  error_reporter_add_error_with_span_and_suggestion(
      checker->error_reporter, ERROR_TYPE, span, message, help);
  error_reporter_set_last_code(checker->error_reporter,
                               folds ? "M0118" : "M0119");
  {
    char label[192];
    if (folds) {
      snprintf(label, sizeof(label), "does not fit in '%s' (%s)", expected,
               bounds);
    } else {
      snprintf(label, sizeof(label), "'%s' value stored as '%s'", actual,
               expected);
    }
    error_reporter_set_last_label(checker->error_reporter, label);
  }
}

void type_checker_mark_captures_used(TypeChecker *checker,
                                    const FunctionDeclaration *lam) {
  if (!checker || !lam || !lam->captured_names) {
    return;
  }
  for (size_t i = 0; i < lam->captured_count; i++) {
    if (lam->captured_names[i]) {
      symbol_table_lookup(checker->symbol_table, lam->captured_names[i]);
    }
  }
}

void type_checker_warn_unused_locals(TypeChecker *checker) {
  if (!checker || !checker->error_reporter)
    return;
  Scope *scope = symbol_table_get_current_scope(checker->symbol_table);
  if (!scope || scope->type == SCOPE_GLOBAL)
    return;
  const char *main_file = checker->error_reporter->filename;
  for (size_t i = 0; i < scope->symbol_count; i++) {
    Symbol *s = scope->symbols[i];
    if (!s || s->kind != SYMBOL_VARIABLE || s->is_used)
      continue;
    if (!s->name || s->name[0] == '_' || s->name[0] == '.' || !s->decl_line)
      continue;
    if (s->decl_file && main_file && strcmp(s->decl_file, main_file) != 0)
      continue;
    if (ownership_type_owns(checker, s->type))
      continue;
    char msg[256];
    snprintf(msg, sizeof(msg), "unused %s '%s'",
             s->is_immutable ? "constant" : "variable", s->name);
    char suggestion[256];
    snprintf(suggestion, sizeof(suggestion),
             "remove it, or rename it to '_%s' to keep it intentionally",
             s->name);
    SourceSpan span =
        source_span_create(s->decl_line, s->decl_column, strlen(s->name));
    span.filename = s->decl_file;
    span = error_reporter_span_snap_to_token(checker->error_reporter, span,
                                             s->name);
    error_reporter_add_warning_span_suggestion(
        checker->error_reporter, ERROR_SEMANTIC, span, msg, suggestion);
    error_reporter_set_last_code(checker->error_reporter, "M0141");
  }
}

typedef struct {
  const char *name;
  int *kinds;
  ASTNode **nodes;
  size_t count;
  size_t capacity;
  size_t (*loops)[2];
  size_t loop_count;
  size_t loop_capacity;
  int deferred_read;
  int shadowed;
  int declared;
  int failed;
} CopyWrites;

static void copy_writes_event(CopyWrites *w, int kind, ASTNode *node) {
  if (w->failed) {
    return;
  }
  if (w->count == w->capacity) {
    size_t capacity = w->capacity ? w->capacity * 2 : 32;
    int *kinds = realloc(w->kinds, capacity * sizeof(int));
    if (kinds) {
      w->kinds = kinds;
    }
    ASTNode **nodes = realloc(w->nodes, capacity * sizeof(ASTNode *));
    if (nodes) {
      w->nodes = nodes;
    }
    if (!kinds || !nodes) {
      w->failed = 1;
      return;
    }
    w->capacity = capacity;
  }
  w->kinds[w->count] = kind;
  w->nodes[w->count] = node;
  w->count++;
}

static int copy_writes_root_is(const ASTNode *node, const char *name) {
  while (node) {
    if (node->type == AST_IDENTIFIER) {
      const Identifier *id = (const Identifier *)node->data;
      return id && id->name && strcmp(id->name, name) == 0;
    }
    if (node->type == AST_MEMBER_ACCESS) {
      const MemberAccess *member = (const MemberAccess *)node->data;
      node = member ? member->object : NULL;
    } else if (node->type == AST_INDEX_EXPRESSION) {
      const ArrayIndexExpression *index =
          (const ArrayIndexExpression *)node->data;
      node = index ? index->array : NULL;
    } else {
      return 0;
    }
  }
  return 0;
}

static void copy_writes_walk(CopyWrites *w, ASTNode *node, int deferred);

static void copy_writes_target(CopyWrites *w, ASTNode *node, int deferred) {
  while (node && (node->type == AST_MEMBER_ACCESS ||
                  node->type == AST_INDEX_EXPRESSION)) {
    if (node->type == AST_INDEX_EXPRESSION) {
      const ArrayIndexExpression *index =
          (const ArrayIndexExpression *)node->data;
      if (index) {
        copy_writes_walk(w, index->index, deferred);
        node = index->array;
      } else {
        node = NULL;
      }
    } else {
      const MemberAccess *member = (const MemberAccess *)node->data;
      node = member ? member->object : NULL;
    }
  }
}

static void copy_writes_walk(CopyWrites *w, ASTNode *node, int deferred) {
  if (!node || w->failed) {
    return;
  }
  switch (node->type) {
  case AST_IDENTIFIER: {
    const Identifier *id = (const Identifier *)node->data;
    if (id && id->name && strcmp(id->name, w->name) == 0) {
      if (deferred) {
        w->deferred_read = 1;
      }
      copy_writes_event(w, 0, node);
    }
    return;
  }
  case AST_VAR_DECLARATION: {
    const VarDeclaration *var = (const VarDeclaration *)node->data;
    if (var && var->name && strcmp(var->name, w->name) == 0) {
      w->shadowed = 1;
      w->declared++;
    }
    break;
  }
  case AST_DEFER_STATEMENT:
  case AST_ERRDEFER_STATEMENT:
    for (size_t i = 0; i < node->child_count; i++) {
      copy_writes_walk(w, node->children[i], 1);
    }
    return;
  case AST_ASSIGNMENT: {
    Assignment *assign = (Assignment *)node->data;
    if (!assign) {
      break;
    }
    copy_writes_walk(w, assign->value, deferred);
    int writes = 0;
    if (assign->target) {
      if (copy_writes_root_is(assign->target, w->name)) {
        copy_writes_target(w, assign->target, deferred);
        writes = 1;
      } else {
        copy_writes_walk(w, assign->target, deferred);
      }
    }
    for (size_t t = 0; t < assign->target_count; t++) {
      copy_writes_walk(w, assign->targets[t], deferred);
    }
    if (writes) {
      if (assign->compound) {
        copy_writes_event(w, 0, node);
      }
      copy_writes_event(w, deferred ? 0 : 1, node);
    } else if (assign->variable_name &&
               strcmp(assign->variable_name, w->name) == 0) {
      copy_writes_event(w, deferred ? 0 : 1, node);
    }
    return;
  }
  case AST_WHILE_STATEMENT:
  case AST_FOR_STATEMENT: {
    size_t first = w->count;
    for (size_t i = 0; i < node->child_count; i++) {
      copy_writes_walk(w, node->children[i], deferred);
    }
    if (w->loop_count == w->loop_capacity) {
      size_t capacity = w->loop_capacity ? w->loop_capacity * 2 : 8;
      size_t(*loops)[2] = realloc(w->loops, capacity * sizeof(*loops));
      if (!loops) {
        w->failed = 1;
        return;
      }
      w->loops = loops;
      w->loop_capacity = capacity;
    }
    w->loops[w->loop_count][0] = first;
    w->loops[w->loop_count][1] = w->count;
    w->loop_count++;
    return;
  }
  default:
    break;
  }
  for (size_t i = 0; i < node->child_count; i++) {
    copy_writes_walk(w, node->children[i], deferred);
  }
}

static int copy_writes_read_after(const CopyWrites *w, size_t at) {
  for (size_t i = at + 1; i < w->count; i++) {
    if (w->kinds[i] == 0) {
      return 1;
    }
  }
  for (size_t l = 0; l < w->loop_count; l++) {
    if (at < w->loops[l][0] || at >= w->loops[l][1]) {
      continue;
    }
    for (size_t i = w->loops[l][0]; i < w->loops[l][1]; i++) {
      if (w->kinds[i] == 0) {
        return 1;
      }
    }
  }
  return 0;
}

void type_checker_warn_copy_writes(TypeChecker *checker, ASTNode *decl) {
  if (!checker || !checker->error_reporter || !decl ||
      decl->type != AST_FUNCTION_DECLARATION || !decl->data) {
    return;
  }
  const FunctionDeclaration *fd = (const FunctionDeclaration *)decl->data;
  const char *main_file = checker->error_reporter->filename;
  if (!fd->body || !fd->name ||
      (decl->location.filename && main_file &&
       strcmp(decl->location.filename, main_file) != 0)) {
    return;
  }
  for (size_t p = 0; p < fd->parameter_count; p++) {
    const char *name = fd->parameter_names ? fd->parameter_names[p] : NULL;
    const char *type_name = fd->parameter_types ? fd->parameter_types[p] : NULL;
    if (!name || !type_name || name[0] == '_') {
      continue;
    }
    Type *type = type_checker_get_type_by_name(checker, type_name);
    if (!type || type->kind != TYPE_STRUCT ||
        ownership_type_owns(checker, type)) {
      continue;
    }
    CopyWrites w;
    memset(&w, 0, sizeof(w));
    w.name = name;
    copy_writes_walk(&w, fd->body, 0);
    for (size_t i = 0; !w.failed && !w.shadowed && !w.deferred_read &&
                       i < w.count;
         i++) {
      if (w.kinds[i] != 1 || copy_writes_read_after(&w, i)) {
        continue;
      }
      char message[512];
      char help[512];
      snprintf(message, sizeof(message),
               "this write changes '%s', the function's own copy of the "
               "caller's %s, and nothing reads it afterwards",
               name, type_name);
      size_t prefix = strlen(type_name);
      size_t length = strlen(fd->name);
      if (p == 0 && strncmp(fd->name, type_name, prefix) == 0 &&
          fd->name[prefix] == '_' &&
          !(length > 5 && strcmp(fd->name + length - 5, "__ptr") == 0)) {
        snprintf(help, sizeof(help),
                 "to change the caller's value, declare it 'fn %s__ptr(%s: "
                 "%s*)' and write '%s->...'; '%s.%s()' then changes the "
                 "caller's %s",
                 fd->name, name, type_name, name, name,
                 fd->name + prefix + 1, type_name);
      } else {
        snprintf(help, sizeof(help),
                 "to change the caller's value, take '%s: %s*', write "
                 "'%s->...', and pass '&value'",
                 name, type_name, name);
      }
      SourceSpan span = source_span_from_location(w.nodes[i]->location, 1);
      error_reporter_add_warning_span_suggestion(
          checker->error_reporter, ERROR_SEMANTIC, span, message, help);
      error_reporter_set_last_code(checker->error_reporter, "M0130");
      break;
    }
    free(w.kinds);
    free(w.nodes);
    free(w.loops);
  }
}

static void loop_copy_check(TypeChecker *checker, const ASTNode *node) {
  if (!node) {
    return;
  }
  if (node->type == AST_PROGRAM && node->data) {
    const Program *block = (const Program *)node->data;
    const ASTNode *first =
        block->declaration_count == 2 ? block->declarations[0] : NULL;
    const VarDeclaration *element =
        first && first->type == AST_VAR_DECLARATION
            ? (const VarDeclaration *)first->data
            : NULL;
    const char *element_type =
        element ? (element->type_name ? element->type_name
                                      : element->loop_element_type)
                : NULL;
    if (element && element->is_loop_element && element->name &&
        element->name[0] != '_' && element_type) {
      Type *type = type_checker_get_type_by_name(checker, element_type);
      if (type && type->kind == TYPE_STRUCT &&
          !ownership_type_owns(checker, type)) {
        CopyWrites w;
        memset(&w, 0, sizeof(w));
        w.name = element->name;
        copy_writes_walk(&w, block->declarations[1], 0);
        for (size_t i = 0; !w.failed && !w.shadowed && !w.deferred_read &&
                           i < w.count;
             i++) {
          if (w.kinds[i] != 1 || copy_writes_read_after(&w, i)) {
            continue;
          }
          char message[512];
          char help[512];
          snprintf(message, sizeof(message),
                   "this write changes '%s', the loop's copy of one %s, and "
                   "nothing reads it afterwards; the element keeps its old "
                   "value",
                   element->name, element_type);
          snprintf(help, sizeof(help),
                   "to change the elements, loop over the indices and write "
                   "'xs[i].field = ...'");
          SourceSpan span = source_span_from_location(w.nodes[i]->location, 1);
          error_reporter_add_warning_span_suggestion(
              checker->error_reporter, ERROR_SEMANTIC, span, message, help);
          error_reporter_set_last_code(checker->error_reporter, "M0143");
          break;
        }
        free(w.kinds);
        free(w.nodes);
        free(w.loops);
      }
    }
  }
  for (size_t i = 0; i < node->child_count; i++) {
    loop_copy_check(checker, node->children[i]);
  }
}

void type_checker_warn_loop_copy_writes(TypeChecker *checker, ASTNode *decl) {
  if (!checker || !checker->error_reporter || !decl ||
      decl->type != AST_FUNCTION_DECLARATION || !decl->data) {
    return;
  }
  const FunctionDeclaration *fd = (const FunctionDeclaration *)decl->data;
  const char *main_file = checker->error_reporter->filename;
  if (!fd->body || (decl->location.filename && main_file &&
                    strcmp(decl->location.filename, main_file) != 0)) {
    return;
  }
  loop_copy_check(checker, fd->body);
}

static int location_after(SourceLocation later, SourceLocation earlier) {
  return later.line > earlier.line ||
         (later.line == earlier.line && later.column > earlier.column);
}

static const ASTNode *closure_first_event(CopyWrites *w, int kind,
                                          SourceLocation after) {
  for (size_t i = 0; i < w->count; i++) {
    if (w->kinds[i] == kind && location_after(w->nodes[i]->location, after)) {
      return w->nodes[i];
    }
  }
  return NULL;
}

static void closure_copy_check(TypeChecker *checker, ASTNode *body,
                               ASTNode *lambda) {
  const FunctionDeclaration *lam = (const FunctionDeclaration *)lambda->data;
  if (!lam || !lam->captured_uses) {
    return;
  }
  for (size_t c = 0; c < lam->captured_count; c++) {
    const char *name = lam->captured_names ? lam->captured_names[c] : NULL;
    if (!name || name[0] == '_') {
      continue;
    }
    CopyWrites outer;
    memset(&outer, 0, sizeof(outer));
    outer.name = name;
    copy_writes_walk(&outer, body, 0);
    if (!outer.failed && outer.declared <= 1) {
      int write_inside = (lam->captured_uses[c] & 2) != 0;
      int read_inside = (lam->captured_uses[c] & 1) != 0;
      const ASTNode *read_after = closure_first_event(&outer, 0, lambda->location);      const ASTNode *write_after = closure_first_event(&outer, 1, lambda->location);
      char message[512];
      char help[512];
      const ASTNode *site = NULL;
      if (write_inside && read_after) {
        site = lambda;
        snprintf(message, sizeof(message),
                 "this closure writes its own copy of '%s'; the '%s' read "
                 "on line %zu keeps the value it had when the closure was "
                 "made",
                 name, name, read_after->location.line);
      } else if (read_inside && write_after) {
        site = write_after;
        snprintf(message, sizeof(message),
                 "this write changes '%s' after a closure copied it; the "
                 "closure keeps the value it had when it was made",
                 name);
      }
      if (site) {
        snprintf(help, sizeof(help),
                 "a closure captures by value; to share '%s', capture a "
                 "pointer to it, as in `var p: %s* = &%s;`",
                 name,
                 lam->captured_types && lam->captured_types[c]
                     ? lam->captured_types[c]
                     : "T",
                 name);
        SourceSpan span = source_span_from_location(site->location, 1);
        error_reporter_add_warning_span_suggestion(
            checker->error_reporter, ERROR_SEMANTIC, span, message, help);
        error_reporter_set_last_code(checker->error_reporter, "M0136");
      }
    }
    free(outer.kinds);
    free(outer.nodes);
    free(outer.loops);
  }
}

static void closure_copy_walk(TypeChecker *checker, ASTNode *body,
                              ASTNode *node) {
  if (!node) {
    return;
  }
  if (node->type == AST_LAMBDA_EXPRESSION) {    closure_copy_check(checker, body, node);
    const FunctionDeclaration *lam = (const FunctionDeclaration *)node->data;
    if (lam && lam->body) {
      closure_copy_walk(checker, lam->body, lam->body);
    }
    return;
  }
  for (size_t i = 0; i < node->child_count; i++) {
    closure_copy_walk(checker, body, node->children[i]);
  }
}

void type_checker_warn_closure_copies(TypeChecker *checker, ASTNode *decl) {
  if (!checker || !checker->error_reporter || !decl ||
      decl->type != AST_FUNCTION_DECLARATION || !decl->data) {
    return;
  }
  const FunctionDeclaration *fd = (const FunctionDeclaration *)decl->data;
  const char *main_file = checker->error_reporter->filename;  if (!fd->body || (decl->location.filename && main_file &&
                    strcmp(decl->location.filename, main_file) != 0)) {
    return;
  }
  closure_copy_walk(checker, fd->body, fd->body);
}

void type_checker_note_declared_here(TypeChecker *checker,
                                     const Symbol *symbol, const char *what) {
  if (!checker || !checker->error_reporter || !symbol || !symbol->decl_line)
    return;
  char note[256];
  snprintf(note, sizeof(note), "%s '%s' %s here", what, symbol->name,
           symbol->kind == SYMBOL_FUNCTION ? "defined" : "declared");
  SourceSpan span = source_span_create(symbol->decl_line, symbol->decl_column,
                                       strlen(symbol->name));
  span.filename = symbol->decl_file;
  span = error_reporter_span_snap_to_token(checker->error_reporter, span,
                                           symbol->name);
  error_reporter_add_note_of_span(checker->error_reporter, span, note);
}

#define STDLIB_LIST_BYTES (256 * 1024)
#define STDLIB_MODULE_MAX 48

typedef struct {
  char *name;
  char module[STDLIB_MODULE_MAX];
} StdlibExport;

static char *g_stdlib_directory;
static StdlibExport *g_stdlib_exports;
static size_t g_stdlib_export_count;
static size_t g_stdlib_export_capacity;
static int g_stdlib_exports_loaded;

static void stdlib_exports_clear(void) {
  for (size_t i = 0; i < g_stdlib_export_count; i++) {
    free(g_stdlib_exports[i].name);
  }
  free(g_stdlib_exports);
  g_stdlib_exports = NULL;
  g_stdlib_export_count = 0;
  g_stdlib_export_capacity = 0;
  g_stdlib_exports_loaded = 0;
}

void type_checker_set_stdlib_directory(const char *directory) {
  stdlib_exports_clear();
  free(g_stdlib_directory);
  g_stdlib_directory = directory ? strdup(directory) : NULL;
}

static int stdlib_ident_char(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9') || c == '_';
}

static int stdlib_export_keyword(const char *word, size_t length) {
  static const char *const keywords[] = {
      "extern", "fn",     "const", "var",    "struct", "enum",
      "type",   "union",  "inline", "comptime", "pure", "kernel",
      "macro",  "trait",  "rule",  "packed", "theorem", NULL};
  for (size_t i = 0; keywords[i]; i++) {
    if (strlen(keywords[i]) == length &&
        strncmp(keywords[i], word, length) == 0) {
      return 1;
    }
  }
  return 0;
}

static void stdlib_export_add(const char *name, size_t length,
                              const char *module) {
  for (size_t i = 0; i < g_stdlib_export_count; i++) {
    StdlibExport *seen = &g_stdlib_exports[i];
    if (strlen(seen->name) == length && strncmp(seen->name, name, length) == 0 &&
        strcmp(seen->module, module) == 0) {
      return;
    }
  }
  if (g_stdlib_export_count == g_stdlib_export_capacity) {
    size_t capacity = g_stdlib_export_capacity ? g_stdlib_export_capacity * 2 : 512;
    StdlibExport *grown =
        realloc(g_stdlib_exports, capacity * sizeof(*grown));
    if (!grown) {
      return;
    }
    g_stdlib_exports = grown;
    g_stdlib_export_capacity = capacity;
  }
  char *copy = malloc(length + 1);
  if (!copy) {
    return;
  }
  memcpy(copy, name, length);
  copy[length] = '\0';
  StdlibExport *entry = &g_stdlib_exports[g_stdlib_export_count++];
  entry->name = copy;
  snprintf(entry->module, sizeof(entry->module), "%s", module);
}

static void stdlib_scan_line(const char *at, const char *end,
                             const char *module) {
  while (at < end && (*at == ' ' || *at == '\t' || *at == '@')) {
    if (*at == '@') {
      while (at < end && *at != ' ' && *at != '\t') {
        at++;
      }
      continue;
    }
    at++;
  }
  if (end - at < 7 || strncmp(at, "export", 6) != 0 ||
      (at[6] != ' ' && at[6] != '\t')) {
    return;
  }
  at += 6;
  for (;;) {
    while (at < end && (*at == ' ' || *at == '\t')) {
      at++;
    }
    if (at < end && *at == '@') {
      while (at < end && *at != ' ' && *at != '\t') {
        at++;
      }
      continue;
    }
    const char *word = at;
    while (at < end && stdlib_ident_char(*at)) {
      at++;
    }
    size_t length = (size_t)(at - word);
    if (!length) {
      return;
    }
    if (!stdlib_export_keyword(word, length)) {
      stdlib_export_add(word, length, module);
      return;
    }
  }
}

static void stdlib_scan_file(const char *path, const char *module) {
  FILE *file = fopen(path, "rb");
  if (!file) {
    return;
  }
  char line[1024];
  while (fgets(line, sizeof(line), file)) {
    stdlib_scan_line(line, line + strlen(line), module);
  }
  fclose(file);
}

static void stdlib_exports_load(void) {
  if (g_stdlib_exports_loaded || !g_stdlib_directory) {
    return;
  }
  g_stdlib_exports_loaded = 1;
  char directory[1024];
  snprintf(directory, sizeof(directory), "%s/std", g_stdlib_directory);
  char *names = malloc(STDLIB_LIST_BYTES);
  if (!names) {
    return;
  }
  int count = mettle_dir_list(directory, names, STDLIB_LIST_BYTES);
  const char *entry = names;
  for (int i = 0; i < count; i++) {
    const char *file_name = entry + 1;
    size_t length = strlen(file_name);
    if (entry[0] == 'f' && length > 7 &&
        strcmp(file_name + length - 7, ".mettle") == 0) {
      size_t stem = strcspn(file_name, ".");
      char module[STDLIB_MODULE_MAX];
      char path[1200];
      snprintf(module, sizeof(module), "std/%.*s", (int)stem, file_name);
      snprintf(path, sizeof(path), "%s/%s", directory, file_name);
      stdlib_scan_file(path, module);
    }
    entry += length + 2;
  }
  free(names);
}

static int stdlib_module_rank(const char *module) {
  static const char *const preferred[] = {
      "std/io",   "std/mem",  "std/core", "std/math", "std/string",
      "std/collections", "std/c", NULL};
  for (int i = 0; preferred[i]; i++) {
    if (strcmp(preferred[i], module) == 0) {
      return i;
    }
  }
  return 100;
}

static const char *stdlib_module_for(const char *name, size_t *also) {
  stdlib_exports_load();
  const char *best = NULL;
  size_t matches = 0;
  for (size_t i = 0; i < g_stdlib_export_count; i++) {
    const StdlibExport *entry = &g_stdlib_exports[i];
    if (strcmp(entry->name, name) != 0) {
      continue;
    }
    matches++;
    if (!best || stdlib_module_rank(entry->module) < stdlib_module_rank(best) ||
        (stdlib_module_rank(entry->module) == stdlib_module_rank(best) &&
         strcmp(entry->module, best) < 0)) {
      best = entry->module;
    }
  }
  if (also) {
    *also = matches ? matches - 1 : 0;
  }
  return best;
}

int type_checker_stdlib_import_hint(const char *name, char *out,
                                    size_t out_size) {
  if (!name || !out || out_size == 0) {
    return 0;
  }
  size_t base = strcspn(name, "<");
  char bare[128];
  if (base == 0 || base >= sizeof(bare)) {
    return 0;
  }
  memcpy(bare, name, base);
  bare[base] = '\0';
  size_t also = 0;
  const char *module = stdlib_module_for(bare, &also);
  if (!module) {
    return 0;
  }
  snprintf(out, out_size,
           "'%s' comes from %s: add `import \"%s\";` at the top of the file",
           bare, module, module);
  return 1;
}

typedef struct {
  const char *name;
  const char *help;
} ForeignSpelling;

static const ForeignSpelling g_foreign_values[] = {
    {"null", "a null pointer is written `0`, as in `var p: int32* = 0;`"},
    {"nil", "a null pointer is written `0`, as in `var p: int32* = 0;`"},
    {"NULL", "a null pointer is written `0`, as in `var p: int32* = 0;`"},
    {"nullptr", "a null pointer is written `0`, as in `var p: int32* = 0;`"},
    {"Nil", "a null pointer is written `0`, as in `var p: int32* = 0;`"},
    {"True", "booleans are lowercase: `true`"},
    {"TRUE", "booleans are lowercase: `true`"},
    {"False", "booleans are lowercase: `false`"},
    {"FALSE", "booleans are lowercase: `false`"},
    {"elif", "write `else if (condition) { ... }`"},
    {"elsif", "write `else if (condition) { ... }`"},
    {"elseif", "write `else if (condition) { ... }`"},
    {"len", "arrays, slices and strings carry their length: write `xs.length`"},
    {"length", "arrays, slices and strings carry their length: write `xs.length`"},
    {"self", "a method is a function named `Type_name` whose first parameter "
             "is the receiver: `fn Point_sum(p: Point) -> int32 { return p.x; }`"},
    {"range", "a range is written with `..`: `for i in 0..10 { ... }`, and "
              "`0..=10` includes the end"},
    {"and", "the logical operators are `&&`, `||` and `!`"},
    {"or", "the logical operators are `&&`, `||` and `!`"},
    {"not", "the logical operators are `&&`, `||` and `!`"},
    {NULL, NULL}};

static const ForeignSpelling g_foreign_types[] = {
    {"i8", "write `int8`"},      {"i16", "write `int16`"},
    {"i32", "write `int32`"},    {"i64", "write `int64`"},
    {"u8", "write `uint8`"},     {"u16", "write `uint16`"},
    {"u32", "write `uint32`"},   {"u64", "write `uint64`"},
    {"isize", "write `int64`"},  {"usize", "write `uint64`"},
    {"f32", "write `float32`"},  {"f64", "write `float64`"},
    {"int", "the integer types carry their width: `int32` or `int64`"},
    {"uint", "the integer types carry their width: `uint32` or `uint64`"},
    {"long", "write `int64`"},   {"short", "write `int16`"},
    {"float", "write `float32`, or `float64` for double precision"},
    {"double", "write `float64`"},
    {"byte", "write `uint8`"},   {"size_t", "write `uint64`"},
    {"boolean", "write `bool`"}, {"Boolean", "write `bool`"},
    {"Bool", "write `bool`"},
    {"String", "write `string`"}, {"str", "write `string`"},
    {"Integer", "write `int32` or `int64`"},
    {NULL, NULL}};

typedef struct {
  const char *name;
  const char *help;
  const char *lead;
  const char *module;
  const char *needs;
  int is_type;
} LibrarySpelling;

static const LibrarySpelling g_library_spellings[] = {
    {"printf", "`println(\"x = {x}\");` prints any value through interpolation",
     "it comes from std/io: ", "std/io", "println", 0},
    {"puts", "`println(\"text\");` prints a line", "it comes from std/io: ",
     "std/io", "println", 0},
    {"console", "`println(\"x = {x}\");` prints a line",
     "it comes from std/io: ", "std/io", "println", 0},
    {"cout", "`println(\"x = {x}\");` prints a line", "it comes from std/io: ",
     "std/io", "println", 0},
    {"fmt", "`println(\"x = {x}\");` prints a line", "it comes from std/io: ",
     "std/io", "println", 0},
    {"Vec", "a growable list is `List<T>` from std/collections "
            "(`list_init`, `list_push`)", "", "std/collections", "List", 1},
    {"vector", "a growable list is `List<T>` from std/collections "
               "(`list_init`, `list_push`)", "", "std/collections", "List", 1},
    {"ArrayList", "a growable list is `List<T>` from std/collections "
                  "(`list_init`, `list_push`)", "", "std/collections", "List",
     1},
    {"Map", "a hash map is `HashMap<K, V>` from std/collections", "",
     "std/collections", "HashMap", 1},
    {"Dict", "a hash map is `HashMap<K, V>` from std/collections", "",
     "std/collections", "HashMap", 1},
    {"dict", "a hash map is `HashMap<K, V>` from std/collections", "",
     "std/collections", "HashMap", 1}};

static int spelling_matches(const char *spelling, const char *name) {
  size_t base = strcspn(name, "<");
  return strlen(spelling) == base && strncmp(spelling, name, base) == 0;
}

static const char *foreign_spelling_help(const char *name,
                                         const char *symbol_type) {
  const ForeignSpelling *table =
      strcmp(symbol_type, "type") == 0 ? g_foreign_types : g_foreign_values;
  for (size_t i = 0; table[i].name; i++) {
    if (spelling_matches(table[i].name, name)) {
      return table[i].help;
    }
  }
  return NULL;
}

static int library_spelling_help(const char *name, const char *symbol_type,
                                 const char *file, char *out, size_t size) {
  size_t count = sizeof(g_library_spellings) / sizeof(g_library_spellings[0]);
  int is_type = strcmp(symbol_type, "type") == 0;
  const LibrarySpelling *found = NULL;
  const char *alias;
  for (size_t i = 0; i < count && !found; i++) {
    if (g_library_spellings[i].is_type == is_type &&
        spelling_matches(g_library_spellings[i].name, name)) {
      found = &g_library_spellings[i];
    }
  }
  if (!found) {
    return 0;
  }
  if (import_resolver_file_imports(file, found->module)) {
    snprintf(out, size, "%s", found->help);
    return 1;
  }
  alias = import_resolver_alias_holding(file, found->needs);
  if (alias) {
    snprintf(out, size, "%s; this file imports %s as `%s`: write `%s.%s`",
             found->help, found->module, alias, alias, found->needs);
    return 1;
  }
  snprintf(out, size, "%s; %sadd `import \"%s\";`", found->help, found->lead,
           found->module);
  return 1;
}

static const EnumDeclaration *
type_checker_generic_enum_named(const TypeChecker *checker, const char *name) {
  size_t base = strcspn(name, "<");
  for (size_t i = 0; i < checker->generic_enum_template_count; i++) {
    const ASTNode *node = checker->generic_enum_templates[i];
    const EnumDeclaration *decl =
        node ? (const EnumDeclaration *)node->data : NULL;
    if (decl && decl->name && strlen(decl->name) == base &&
        strncmp(decl->name, name, base) == 0) {
      return decl;
    }
  }
  return NULL;
}

static void type_checker_report_variant_names(
    TypeChecker *checker, SourceLocation location, const char *const *names,
    size_t count, const char *enum_name, const char *owner,
    const char *variant) {
  char message[512];
  char help[512];
  char listed[320];
  size_t used = 0;
  listed[0] = '\0';
  for (size_t i = 0; names && i < count && used + 4 < sizeof(listed); i++) {
    if (!names[i])
      continue;
    int wrote = snprintf(listed + used, sizeof(listed) - used, "%s%s",
                         used ? ", " : "", names[i]);
    if (wrote < 0)
      break;
    used += (size_t)wrote;
    if (used >= sizeof(listed))
      used = sizeof(listed) - 1;
  }
  char *closest =
      names ? error_reporter_closest_candidate(variant, names, count) : NULL;
  snprintf(message, sizeof(message), "Enum '%s' has no variant '%s'",
           enum_name, variant);
  if (closest) {
    snprintf(help, sizeof(help), "did you mean '%s%s%s'? Its variants are %s",
             owner, owner[0] ? "." : "", closest, listed);
  } else {
    snprintf(help, sizeof(help), "its variants are %s", listed);
  }
  type_checker_error_help(checker, location, variant, message,
                          closest ? "no such variant" : "not a variant", help);
  free(closest);
}

void type_checker_report_missing_variant(TypeChecker *checker,
                                         SourceLocation location,
                                         const Type *enum_type,
                                         const char *enum_name,
                                         const char *variant) {
  const char *const *names = NULL;
  size_t count = 0;
  if (enum_type && enum_type->kind == TYPE_TAGGED_ENUM) {
    names = (const char *const *)enum_type->tagged_variant_names;
    count = enum_type->tagged_variant_count;
  } else if (enum_type && enum_type->kind == TYPE_ENUM) {
    names = (const char *const *)enum_type->enum_member_names;
    count = enum_type->enum_member_count;
  }
  type_checker_report_variant_names(checker, location, names, count, enum_name,
                                    enum_name, variant);
}

static void type_checker_report_unknown_generic_variant(
    TypeChecker *checker, SourceLocation location, const EnumDeclaration *decl,
    const char *variant) {
  const char **names =
      calloc(decl->variant_count + 1, sizeof(const char *));
  for (size_t i = 0; names && i < decl->variant_count; i++) {
    names[i] = decl->variants[i].name;
  }
  type_checker_report_variant_names(checker, location, names,
                                    decl->variant_count, decl->name, "",
                                    variant);
  free((void *)names);
}

int type_checker_report_generic_enum_owner(TypeChecker *checker,
                                           const ASTNode *object,
                                           const char *variant) {
  const Identifier *owner = object && object->type == AST_IDENTIFIER
                                ? (const Identifier *)object->data
                                : NULL;
  const EnumDeclaration *decl =
      owner && owner->name && variant
          ? type_checker_generic_enum_named(checker, owner->name)
          : NULL;
  char message[512];
  char help[512];
  if (!decl) {
    return 0;
  }
  for (size_t i = 0; i < decl->variant_count; i++) {
    const EnumVariant *found = &decl->variants[i];
    if (!found->name || strcmp(found->name, variant) != 0) {
      continue;
    }
    snprintf(message, sizeof(message),
             "'%s' is a generic enum, and its variants are written without "
             "its name",
             decl->name);
    snprintf(help, sizeof(help), "write `%s%s`", found->bare_name,
             found->payload_type ? "(...)" : "");
    type_checker_error_help(checker, object->location, decl->name, message,
                            "drop this name", help);
    return 1;
  }
  type_checker_report_unknown_generic_variant(checker, object->location, decl,
                                              variant);
  return 1;
}

static int type_checker_private_elsewhere(TypeChecker *checker,
                                          const char *name, char *out,
                                          size_t capacity) {
  const Scope *global =
      checker->symbol_table ? checker->symbol_table->global_scope : NULL;
  size_t length = strlen(name);
  for (size_t i = 0; global && i < global->symbol_count; i++) {
    const Symbol *symbol = global->symbols[i];
    const char *candidate = symbol ? symbol->name : NULL;
    size_t candidate_length = candidate ? strlen(candidate) : 0;
    if (!candidate || strncmp(candidate, "__import_", 9) != 0 ||
        candidate_length <= length + 9 ||
        strcmp(candidate + candidate_length - length, name) != 0 ||
        candidate[candidate_length - length - 1] != '_') {
      continue;
    }
    if (symbol->decl_file) {
      snprintf(out, capacity,
               "'%s' is declared in %s but not exported; mark it `export` "
               "there to use it here",
               name, symbol->decl_file);
    } else {
      snprintf(out, capacity,
               "'%s' is declared in an imported module but not exported; "
               "mark it `export` there to use it here",
               name);
    }
    return 1;
  }
  return 0;
}

static void type_checker_undefined_help(TypeChecker *checker, const char *file,
                                        const char *name,
                                        const char *symbol_type, char *out,
                                        size_t size);

static size_t type_checker_written_type_args(const char *name, char ***out) {
  size_t base = strcspn(name, "<");
  size_t length = strlen(name);
  size_t count = 0;
  char *inner;
  *out = NULL;
  if (name[base] != '<' || name[length - 1] != '>') {
    return 0;
  }
  inner = mettle_strdup(name + base + 1);
  if (inner) {
    inner[length - base - 2] = '\0';
    count = type_checker_split_type_args(inner, out);
    free(inner);
  }
  return count;
}

static int type_checker_core_arity_help(const char *name, size_t given,
                                        char *out, size_t size) {
  if (spelling_matches("Result", name) && given != 2) {
    snprintf(out, size,
             "Result takes two type arguments, the value and the error: "
             "`Result<int32, string>`");
    return 1;
  }
  if (spelling_matches("Option", name) && given != 1) {
    snprintf(out, size, "Option takes one type argument: `Option<int32>`");
    return 1;
  }
  return 0;
}

static void type_checker_generic_arity_help(const EnumDeclaration *decl,
                                            char *out, size_t size) {
  size_t used = (size_t)snprintf(
      out, size, "'%s' takes %llu type argument%s, as in `%s<", decl->name,
      (unsigned long long)decl->type_param_count,
      decl->type_param_count == 1 ? "" : "s", decl->name);
  for (size_t i = 0; i < decl->type_param_count && used < size; i++) {
    used += (size_t)snprintf(out + used, size - used, "%sint32",
                             i ? ", " : "");
  }
  if (used < size) {
    snprintf(out + used, size - used, ">`");
  }
}

static int type_checker_generic_enum_help(TypeChecker *checker,
                                          const char *file, const char *name,
                                          char *out, size_t size) {
  const EnumDeclaration *decl = type_checker_generic_enum_named(checker, name);
  char **args = NULL;
  size_t count;
  if (!decl) {
    return 0;
  }
  count = type_checker_written_type_args(name, &args);
  if (count == decl->type_param_count) {
    snprintf(out, size, "declare '%s' before using it", name);
    for (size_t i = 0; i < count; i++) {
      if (!type_checker_get_type_by_name(checker, args[i])) {
        type_checker_undefined_help(checker, file, args[i], "type", out, size);
        break;
      }
    }
  } else if (!type_checker_core_arity_help(name, count, out, size)) {
    type_checker_generic_arity_help(decl, out, size);
  }
  for (size_t i = 0; i < count; i++) {
    free(args[i]);
  }
  free(args);
  return 1;
}

static int type_checker_alias_help(const char *file, const char *name,
                                   char *out, size_t size) {
  size_t base = strcspn(name, "<");
  char bare[128];
  const char *alias;
  const char *module;
  if (base == 0 || base >= sizeof(bare)) {
    return 0;
  }
  memcpy(bare, name, base);
  bare[base] = '\0';
  alias = import_resolver_alias_holding(file, bare);
  if (!alias) {
    return 0;
  }
  module = import_resolver_alias_module(file, alias);
  snprintf(out, size, "write `%s.%s`: this file imports %s as `%s`", alias,
           name, module ? module : "its module", alias);
  return 1;
}

static int type_checker_core_help(const char *name, char *out, size_t size) {
  static const char *const names[] = {"Result", "Option", "Ok",
                                      "Err",    "Some",   "None"};
  char **args = NULL;
  size_t given = type_checker_written_type_args(name, &args);
  int from_core = 0;
  for (size_t i = 0; i < given; i++) {
    free(args[i]);
  }
  free(args);
  for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
    from_core |= spelling_matches(names[i], name);
  }
  if (strchr(name, '<') &&
      type_checker_core_arity_help(name, given, out, size)) {
    return 1;
  }
  if (from_core) {
    snprintf(out, size, "'%s' comes from std/core: add `import \"std/core\";`",
             name);
  }
  return from_core;
}

static char *type_checker_closest_name(TypeChecker *checker, const char *name,
                                       const char *symbol_type) {
  static const char *const builtin_types[] = {
      "int8",   "int16",   "int32",   "int64",   "uint8",
      "uint16", "uint32",  "uint64",  "float32", "float64",
      "bool",   "char",    "string",  "cstring", "rawptr"};
  char *closest =
      symbol_table_suggest_similar(checker->symbol_table, name, NULL, 0);
  if (!closest && strcmp(symbol_type, "type") == 0) {
    closest = error_reporter_closest_candidate(
        name, builtin_types, sizeof(builtin_types) / sizeof(builtin_types[0]));
  }
  return closest;
}

static void type_checker_undefined_help(TypeChecker *checker, const char *file,
                                        const char *name,
                                        const char *symbol_type, char *out,
                                        size_t size) {
  const char *foreign = foreign_spelling_help(name, symbol_type);
  char *closest;
  if (type_checker_generic_enum_help(checker, file, name, out, size) ||
      type_checker_alias_help(file, name, out, size) ||
      type_checker_core_help(name, out, size)) {
    return;
  }
  if (strncmp(name, "mettle_board_", 13) == 0) {
    snprintf(out, size,
             "'%s' is a board function: the board named with --board "
             "does not provide it, or no board was named",
             name);
    return;
  }
  if (foreign) {
    snprintf(out, size, "%s", foreign);
    return;
  }
  if (library_spelling_help(name, symbol_type, file, out, size) ||
      type_checker_stdlib_import_hint(name, out, size) ||
      type_checker_private_elsewhere(checker, name, out, size)) {
    return;
  }
  closest = type_checker_closest_name(checker, name, symbol_type);
  if (closest) {
    snprintf(out, size, "did you mean '%s'? (or declare '%s' before using it)",
             closest, name);
  } else {
    snprintf(out, size, "declare '%s' before using it", name);
  }
  free(closest);
}

void type_checker_report_undefined_symbol(TypeChecker *checker,
                                          SourceLocation location,
                                          const char *symbol_name,
                                          const char *symbol_type) {
  if (!checker || !symbol_name || !symbol_type)
    return;

  if (checker->current_function &&
      checker->failed_bindings_owner == checker->current_function) {
    for (size_t i = 0; i < checker->failed_binding_count; i++) {
      if (strcmp(checker->failed_bindings[i], symbol_name) == 0) {
        checker->has_error = 1;
        return;
      }
    }
  }

  char error_msg[512];
  snprintf(error_msg, sizeof(error_msg), "Undefined %s '%s'", symbol_type,
           symbol_name);
  int bad_array = strcmp(symbol_type, "type") == 0 &&
                  type_checker_explain_bad_array(checker, symbol_name, error_msg,
                                                 sizeof(error_msg));

  checker->has_error = 1;
  free(checker->error_message);
  checker->error_message = strdup(error_msg);

  if (bad_array && checker->error_reporter) {
    SourceSpan span = source_span_from_location(location, strlen(symbol_name));
    error_reporter_add_error_with_span_and_suggestion(
        checker->error_reporter, ERROR_SEMANTIC, span, error_msg, NULL);
    return;
  }

  if (checker->error_reporter) {
    char suggestion[512];
    type_checker_undefined_help(checker, location.filename, symbol_name,
                                symbol_type, suggestion, sizeof(suggestion));
    SourceSpan span = source_span_from_location(location, strlen(symbol_name));
    span = error_reporter_span_snap_to_token(checker->error_reporter, span,
                                             symbol_name);
    error_reporter_add_error_with_span_and_suggestion(
        checker->error_reporter, ERROR_SEMANTIC, span, error_msg, suggestion);
  }
}

static void type_checker_report_duplicate_name(TypeChecker *checker,
                                               SourceLocation location,
                                               const char *symbol_name);

void type_checker_report_duplicate_declaration_prev(TypeChecker *checker,
                                                    SourceLocation location,
                                                    const char *symbol_name,
                                                    const Symbol *previous) {
  if (!previous || !previous->decl_line) {
    type_checker_report_duplicate_declaration(checker, location, symbol_name);
    return;
  }
  type_checker_report_duplicate_name(checker, location, symbol_name);
  {
    char note[256];
    snprintf(note, sizeof(note), "previous declaration of '%s' is here",
             symbol_name);
    SourceSpan span = source_span_create(
        previous->decl_line, previous->decl_column, strlen(symbol_name));
    span.filename = previous->decl_file;
    span = error_reporter_span_snap_to_token(checker->error_reporter, span,
                                             symbol_name);
    error_reporter_add_note_of_span(checker->error_reporter, span, note);
  }
}

void type_checker_report_duplicate_declaration(TypeChecker *checker,
                                               SourceLocation location,
                                               const char *symbol_name) {
  type_checker_report_duplicate_name(checker, location, symbol_name);
  if (checker && symbol_name) {
    type_checker_note_other_declaration(checker, location, symbol_name);
  }
}

static void type_checker_report_duplicate_name(TypeChecker *checker,
                                               SourceLocation location,
                                               const char *symbol_name) {
  if (!checker || !symbol_name)
    return;

  char error_msg[512];
  snprintf(error_msg, sizeof(error_msg), "Duplicate declaration of '%s'",
           symbol_name);

  checker->has_error = 1;
  free(checker->error_message);
  checker->error_message = strdup(error_msg);

  if (checker->error_reporter) {
    char suggestion[512];
    const char *main_file = checker->error_reporter->filename;
    if (location.filename && main_file &&
        strcmp(location.filename, main_file) != 0) {
      snprintf(suggestion, sizeof(suggestion),
               "two modules that %s imports both export '%s'; import one of "
               "them with a name, `import \"path\" as name;`, or rename one",
               main_file, symbol_name);
    } else {
      snprintf(suggestion, sizeof(suggestion),
               "use a different name or remove the duplicate declaration");
    }
    SourceSpan span = source_span_from_location(location, strlen(symbol_name));
    error_reporter_add_error_with_span_and_suggestion(
        checker->error_reporter, ERROR_SEMANTIC, span, error_msg, suggestion);
  }
}

static const char *comptime_only_type_name(const Type *type) {
  if (!type) {
    return "Type";
  }
  if (type->kind == TYPE_FIELD ||
      (type->name && strcmp(type->name, "Field") == 0)) {
    return "Field";
  }
  if (type_is_comptime_only(type) && type->name) {
    return type->name;
  }
  if (type->kind == TYPE_FIELD) {
    return "Field";
  }
  return type->name ? type->name : "Type";
}

static const Type *comptime_only_payload(const Type *type) {
  if (!type) {
    return NULL;
  }
  if (type_is_comptime_only(type)) {
    return type;
  }
  if (type->kind == TYPE_POINTER || type->kind == TYPE_ARRAY ||
      type->kind == TYPE_SLICE) {
    return comptime_only_payload(type->base_type);
  }
  if (type->kind == TYPE_FUNCTION_POINTER) {
    if (type_contains_comptime_only(type->fn_return_type)) {
      return comptime_only_payload(type->fn_return_type);
    }
    for (size_t i = 0; i < type->fn_param_count; i++) {
      if (type_contains_comptime_only(type->fn_param_types[i])) {
        return comptime_only_payload(type->fn_param_types[i]);
      }
    }
  }
  if (type->kind == TYPE_STRUCT) {
    for (size_t i = 0; i < type->field_count; i++) {
      if (type_contains_comptime_only(type->field_types[i])) {
        return comptime_only_payload(type->field_types[i]);
      }
    }
  }
  return type;
}

int type_checker_reject_no_runtime_repr(TypeChecker *checker,
                                        SourceLocation location,
                                        const Type *type) {
  if (!checker || !type_contains_comptime_only(type)) {
    return 0;
  }

  const Type *payload = comptime_only_payload(type);
  const char *name = comptime_only_type_name(payload ? payload : type);
  char error_msg[512];
  if (type_is_comptime_only(type)) {
    snprintf(error_msg, sizeof(error_msg),
             "type '%s' has no runtime representation", name);
  } else {
    snprintf(error_msg, sizeof(error_msg),
             "type '%s' has no runtime representation, so it cannot appear "
             "inside '%s'",
             name, type->name ? type->name : "this type");
  }

  checker->has_error = 1;
  free(checker->error_message);
  checker->error_message = strdup(error_msg);

  if (checker->error_reporter) {
    SourceSpan span = source_span_from_location(location, name ? strlen(name) : 1);
    span = error_reporter_span_snap_to_token(checker->error_reporter, span, name);
    error_reporter_add_error_with_span_and_suggestion(
        checker->error_reporter, ERROR_TYPE, span, error_msg,
        "'Type' and 'Field' are compile-time reflection values; bind them "
        "with `const` and use them only at compile time");
    error_reporter_set_last_label(checker->error_reporter,
                                  "no runtime representation");
  }
  return 1;
}

int type_checker_reject_comptime_escape(TypeChecker *checker,
                                        SourceLocation location,
                                        const Type *type) {
  if (!checker || !type_is_comptime_only(type)) {
    return 0;
  }

  const char *name = comptime_only_type_name(type);
  char error_msg[512];
  snprintf(error_msg, sizeof(error_msg),
           "value of type '%s' cannot escape into runtime code", name);

  checker->has_error = 1;
  free(checker->error_message);
  checker->error_message = strdup(error_msg);

  if (checker->error_reporter) {
    SourceSpan span = source_span_from_location(location, name ? strlen(name) : 1);
    span = error_reporter_span_snap_to_token(checker->error_reporter, span, name);
    error_reporter_add_error_with_span_and_suggestion(
        checker->error_reporter, ERROR_TYPE, span, error_msg,
        "'Type' and 'Field' exist only at compile time; they cannot be "
        "stored, returned, passed to a function, or used in a runtime "
        "expression");
    error_reporter_set_last_label(checker->error_reporter,
                                  "compile-time only");
  }
  return 1;
}

void type_checker_report_parameter_shadow(TypeChecker *checker,
                                          SourceLocation location,
                                          const char *symbol_name,
                                          const Symbol *parameter) {
  if (!checker || !symbol_name)
    return;

  char error_msg[512];
  snprintf(error_msg, sizeof(error_msg), "Variable '%s' shadows parameter '%s'",
           symbol_name, symbol_name);

  checker->has_error = 1;
  free(checker->error_message);
  checker->error_message = strdup(error_msg);

  if (checker->error_reporter) {
    char suggestion[256];
    snprintf(suggestion, sizeof(suggestion),
             "use a different name so the parameter remains visible");
    SourceSpan span = source_span_from_location(location, strlen(symbol_name));
    span = error_reporter_span_snap_to_token(checker->error_reporter, span,
                                             symbol_name);
    error_reporter_add_error_with_span_and_suggestion(
        checker->error_reporter, ERROR_SEMANTIC, span, error_msg, suggestion);

    if (parameter && parameter->decl_line) {
      char note[256];
      snprintf(note, sizeof(note), "function parameter '%s' is declared here",
               symbol_name);
      SourceSpan parameter_span =
          source_span_create(parameter->decl_line, parameter->decl_column,
                             strlen(symbol_name));
      parameter_span.filename = parameter->decl_file;
      parameter_span = error_reporter_span_snap_to_token(
          checker->error_reporter, parameter_span, symbol_name);
      error_reporter_add_note_of_span(checker->error_reporter, parameter_span,
                                      note);
    }
  }
}
