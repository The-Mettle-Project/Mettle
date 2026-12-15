#include "type_checker_internal.h"
#include "import_resolver.h"
#include "monomorphize.h"
#include "overloads.h"

int type_checker_function_exists(TypeChecker *checker, const char *name) {
  const Symbol *symbol = symbol_table_lookup_global(checker->symbol_table,
                                                    name);
  return (symbol && symbol->kind == SYMBOL_FUNCTION) ||
         overloads_find(name) != NULL;
}

const char *type_checker_find_method(TypeChecker *checker,
                                     const char *type_name, const char *method,
                                     const char *suffix,
                                     const char *from_file,
                                     const char **hidden_in) {
  size_t length = strlen(type_name) + strlen(method) + strlen(suffix) + 2;
  char *written = malloc(length);
  const char *expected;
  const char *actual;
  int exists;
  if (!written) {
    return NULL;
  }
  snprintf(written, length, "%s_%s%s", type_name, method, suffix);
  expected = string_intern(written);
  free(written);
  exists = type_checker_function_exists(checker, expected);
  actual = import_resolver_method_name(expected, from_file, exists, hidden_in);
  if (actual && type_checker_function_exists(checker, actual)) {
    return actual;
  }
  return exists ? expected : NULL;
}

int type_checker_type_has_methods(const Type *type) {
  return type && type->name &&
         (type->refined_base || type->kind == TYPE_STRUCT ||
          type->kind == TYPE_ENUM || type->kind == TYPE_TAGGED_ENUM);
}

Type *type_checker_method_receiver_struct_type(Type *receiver_type) {
  if (!receiver_type) {
    return NULL;
  }
  if (type_is_element_ref(receiver_type)) {
    return receiver_type->base_type;
  }
  if (type_checker_type_has_methods(receiver_type)) {
    return receiver_type;
  }
  if (receiver_type->kind == TYPE_POINTER &&
      type_checker_type_has_methods(receiver_type->base_type)) {
    return receiver_type->base_type;
  }
  return NULL;
}

typedef enum {
  MATCH_EXACT = 0,
  MATCH_LITERAL = 1,
  MATCH_WIDENS = 2,
  MATCH_CONVERTS = 3,
  MATCH_NONE = 99
} ArgumentMatch;

static int is_constructor_name(TypeChecker *checker, const ASTNode *argument,
                               const char **variant) {
  const char *name = NULL;
  const Symbol *symbol;
  if (argument->type == AST_IDENTIFIER && argument->data) {
    name = ((const Identifier *)argument->data)->name;
  } else if (argument->type == AST_FUNCTION_CALL && argument->data &&
             !((const CallExpression *)argument->data)->object) {
    name = ((const CallExpression *)argument->data)->function_name;
  }
  symbol = name ? symbol_table_lookup(checker->symbol_table, name) : NULL;
  if (!symbol || symbol->kind != SYMBOL_TAGGED_ENUM_CONSTRUCTOR ||
      !symbol->data.constructor.is_undecided) {
    return 0;
  }
  *variant = symbol->data.constructor.enum_type->tagged_variant_names
                 [symbol->data.constructor.tag_value];
  return 1;
}

static int type_has_variant(const Type *type, const char *variant) {
  for (size_t i = 0; type && type->kind == TYPE_TAGGED_ENUM &&
                     i < type->tagged_variant_count;
       i++) {
    if (strcmp(type->tagged_variant_names[i], variant) == 0) {
      return 1;
    }
  }
  return 0;
}

static int literal_names_fields(const AggregateLiteral *literal, Type *type) {
  if (!literal->is_struct) {
    return type->kind == TYPE_ARRAY || type->kind == TYPE_SLICE;
  }
  if (type->kind != TYPE_STRUCT) {
    return 0;
  }
  for (size_t i = 0; i < literal->element_count; i++) {
    if (literal->field_names && literal->field_names[i] &&
        !type_get_field_type(type, literal->field_names[i])) {
      return 0;
    }
  }
  return 1;
}

static const ASTNode *number_under_sign(const ASTNode *node) {
  while (node && node->type == AST_UNARY_EXPRESSION && node->data &&
         ((const UnaryExpression *)node->data)->operator &&
         strcmp(((const UnaryExpression *)node->data)->operator, "-") == 0) {
    node = ((const UnaryExpression *)node->data)->operand;
  }
  return node && node->type == AST_NUMBER_LITERAL && node->data ? node : NULL;
}

static ArgumentMatch match_typed_argument(TypeChecker *checker,
                                          ASTNode *argument, Type *parameter) {
  const ASTNode *number = number_under_sign(argument);
  Type *given = type_checker_infer_type(checker, argument);
  Type *base = parameter->refined_base
                   ? type_checker_refinement_base(parameter)
                   : parameter;
  if (!given) {
    return MATCH_NONE;
  }
  if (type_checker_types_equal(given, parameter)) {
    return MATCH_EXACT;
  }
  if (type_checker_takes_null(parameter, argument)) {
    return MATCH_LITERAL;
  }
  if (number && !((const NumberLiteral *)number->data)->is_char &&
      base->kind != TYPE_ENUM) {
    int is_float = ((const NumberLiteral *)number->data)->is_float;
    long long value = 0;
    if (type_checker_is_floating_type(base)) {
      return is_float ? MATCH_LITERAL : MATCH_WIDENS;
    }
    if (is_float || !type_checker_is_integer_type(base)) {
      return MATCH_NONE;
    }
    return type_checker_eval_integer_constant(argument, &value) &&
                   type_checker_constant_fits_type(base, given, value)
               ? MATCH_LITERAL
               : MATCH_NONE;
  }
  if (given->refined_base &&
      type_checker_types_equal(type_checker_refinement_base(given), base)) {
    return parameter->refined_base ? MATCH_NONE : MATCH_WIDENS;
  }
  if (type_checker_is_assignable(checker, parameter, given)) {
    return type_checker_is_numeric_type(given) ? MATCH_WIDENS : MATCH_CONVERTS;
  }
  if (parameter->refinement &&
      type_checker_is_assignable(checker, base, given)) {
    return MATCH_CONVERTS;
  }
  return parameter == checker->builtin_string &&
                 type_get_field_type(given, "view") == parameter
             ? MATCH_CONVERTS
             : MATCH_NONE;
}

static ArgumentMatch match_argument(TypeChecker *checker, ASTNode *argument,
                                    Type *parameter) {
  const char *variant = NULL;
  if (!argument || !parameter) {
    return MATCH_NONE;
  }
  if (argument->type == AST_AGGREGATE_LITERAL && argument->data) {
    Type *type = parameter->refined_base
                     ? type_checker_refinement_base(parameter)
                     : parameter;
    return literal_names_fields((const AggregateLiteral *)argument->data, type)
               ? MATCH_LITERAL
               : MATCH_NONE;
  }
  if (is_constructor_name(checker, argument, &variant)) {
    return type_has_variant(parameter, variant) ? MATCH_LITERAL : MATCH_NONE;
  }
  return match_typed_argument(checker, argument, parameter);
}

typedef struct {
  const char *name;
  const Symbol *symbol;
  ArgumentMatch *matches;
} Candidate;

static int candidate_accepts(TypeChecker *checker, const CallExpression *call,
                             Candidate *candidate) {
  const Symbol *symbol = candidate->symbol;
  size_t count = call->argument_count;
  if (!symbol || symbol->kind != SYMBOL_FUNCTION ||
      symbol->data.function.is_variadic || symbol->data.function.is_c_variadic ||
      symbol->data.function.parameter_count != count) {
    return 0;
  }
  candidate->matches = calloc(count + 1, sizeof(ArgumentMatch));
  if (!candidate->matches) {
    return 0;
  }
  for (size_t i = 0; i < count; i++) {
    candidate->matches[i] =
        match_argument(checker, call->arguments[i],
                       symbol->data.function.parameter_types[i]);
    if (candidate->matches[i] == MATCH_NONE) {
      return 0;
    }
  }
  return 1;
}

static int candidate_beats(const Candidate *a, const Candidate *b,
                           size_t count) {
  int better = 0;
  for (size_t i = 0; i < count; i++) {
    if (a->matches[i] > b->matches[i]) {
      return 0;
    }
    better = better || a->matches[i] < b->matches[i];
  }
  return better;
}

static size_t gather_candidates(TypeChecker *checker, const OverloadSet *set,
                                const CallExpression *call,
                                Candidate *candidates) {
  size_t viable = 0;
  for (size_t i = 0; i < set->count; i++) {
    Candidate *candidate = &candidates[viable];
    candidate->name = set->members[i].name;
    candidate->matches = NULL;
    candidate->symbol =
        symbol_table_lookup_global(checker->symbol_table, candidate->name);
    if (candidate_accepts(checker, call, candidate)) {
      viable++;
    } else {
      free(candidate->matches);
      candidate->matches = NULL;
    }
  }
  return viable;
}

static const Candidate *best_candidate(const Candidate *candidates,
                                       size_t viable, size_t argument_count) {
  for (size_t i = 0; i < viable; i++) {
    int wins = 1;
    for (size_t j = 0; j < viable && wins; j++) {
      wins = i == j ||
             candidate_beats(&candidates[i], &candidates[j], argument_count);
    }
    if (wins) {
      return &candidates[i];
    }
  }
  return NULL;
}

static const char *choose_overload(TypeChecker *checker, const OverloadSet *set,
                                   const CallExpression *call,
                                   size_t *viable) {
  Candidate *candidates = calloc(set->count + 1, sizeof(Candidate));
  const Candidate *best;
  const char *name = NULL;
  Type *target = checker->aggregate_target_type;
  if (!candidates) {
    *viable = 0;
    return NULL;
  }
  checker->aggregate_target_type = NULL;
  *viable = gather_candidates(checker, set, call, candidates);
  checker->aggregate_target_type = target;
  best = best_candidate(candidates, *viable, call->argument_count);
  name = best ? best->name : NULL;
  for (size_t i = 0; i < *viable; i++) {
    free(candidates[i].matches);
  }
  free(candidates);
  return name;
}

static void list_overloads(TypeChecker *checker, const OverloadSet *set,
                           char *out, size_t size) {
  size_t used = 0;
  out[0] = '\0';
  for (size_t i = 0; i < set->count && used + 8 < size; i++) {
    const Symbol *symbol = symbol_table_lookup_global(checker->symbol_table,
                                                      set->members[i].name);
    if (!symbol || symbol->kind != SYMBOL_FUNCTION) {
      continue;
    }
    used += (size_t)snprintf(out + used, size - used, "%s%s(",
                             used ? ", " : "", set->name);
    for (size_t p = 0;
         p < symbol->data.function.parameter_count && used + 4 < size; p++) {
      const Type *type = symbol->data.function.parameter_types[p];
      used += (size_t)snprintf(out + used, size - used, "%s%s", p ? ", " : "",
                               type && type->name ? type_written_name(type->name)
                                                  : "?");
    }
    if (used + 2 < size) {
      used += (size_t)snprintf(out + used, size - used, ")");
    }
  }
  if (used + 1 >= size) {
    out[size - 1] = '\0';
  }
}

static int arguments_have_types(TypeChecker *checker, CallExpression *call) {
  const char *variant = NULL;
  for (size_t i = 0; i < call->argument_count; i++) {
    ASTNode *argument = call->arguments[i];
    if (argument && argument->type != AST_AGGREGATE_LITERAL &&
        !is_constructor_name(checker, argument, &variant) &&
        !type_checker_infer_type(checker, argument)) {
      return 0;
    }
  }
  return 1;
}

int type_checker_settle_overload(TypeChecker *checker, ASTNode *expression,
                                 CallExpression *call) {
  const OverloadSet *set;
  const char *chosen;
  size_t viable = 0;
  char listed[640];
  if (call->object || !call->function_name ||
      symbol_table_lookup(checker->symbol_table, call->function_name) ||
      !(set = overloads_find(call->function_name))) {
    return 1;
  }
  chosen = choose_overload(checker, set, call, &viable);
  if (!call->written_name) {
    call->written_name = mettle_strdup(set->name);
  }
  if (chosen) {
    if (!string_is_interned(call->function_name)) {
      free(call->function_name);
    }
    call->function_name = (char *)chosen;
    return 1;
  }
  if (!arguments_have_types(checker, call)) {
    return 0;
  }
  list_overloads(checker, set, listed, sizeof(listed));
  type_checker_set_error_at_location(
      checker, expression->location,
      viable > 1 ? "This call fits more than one '%s'; cast an argument to say "
                   "which: %s"
                 : "No '%s' takes these arguments; its overloads are %s",
      set->name, listed);
  return 0;
}

static int overload_has_signature(const Symbol *symbol, const Type *target) {
  if (!symbol || symbol->kind != SYMBOL_FUNCTION ||
      symbol->data.function.parameter_count != target->fn_param_count) {
    return 0;
  }
  for (size_t i = 0; i < target->fn_param_count; i++) {
    if (!type_checker_types_equal(symbol->data.function.parameter_types[i],
                                  target->fn_param_types[i])) {
      return 0;
    }
  }
  return 1;
}

int type_checker_settle_overload_name(TypeChecker *checker, Identifier *name,
                                      SourceLocation location) {
  const Type *target = checker->aggregate_target_type;
  const OverloadSet *set;
  char listed[640];
  if (!name || !name->name ||
      symbol_table_lookup(checker->symbol_table, name->name) ||
      !(set = overloads_find(name->name))) {
    return 1;
  }
  for (size_t i = 0; target && target->kind == TYPE_FUNCTION_POINTER &&
                     i < set->count;
       i++) {
    if (overload_has_signature(
            symbol_table_lookup_global(checker->symbol_table,
                                       set->members[i].name),
            target)) {
      name->name = (char *)set->members[i].name;
      return 1;
    }
  }
  list_overloads(checker, set, listed, sizeof(listed));
  type_checker_set_error_at_location(
      checker, location,
      "'%s' names more than one function, and nothing here says which: %s",
      set->name, listed);
  return 0;
}

static int call_is_viable(TypeChecker *checker, const char *name,
                          const CallExpression *call) {
  const OverloadSet *set = overloads_find(name);
  Candidate candidate = {0};
  size_t viable = 0;
  int accepts;
  if (set) {
    choose_overload(checker, set, call, &viable);
    return viable > 0;
  }
  candidate.symbol = symbol_table_lookup_global(checker->symbol_table, name);
  accepts = candidate_accepts(checker, call, &candidate);
  free(candidate.matches);
  return accepts;
}

static const char *operator_function(TypeChecker *checker, const Type *type,
                                     const char *method, const char *suffix,
                                     const ASTNode *site) {
  const char *name;
  if (!type_checker_type_has_methods(type)) {
    return NULL;
  }
  name = type_checker_find_method(checker, type->name, method, suffix,
                                  site->location.filename, NULL);
  if (name && checker->current_function &&
      (strcmp(checker->current_function->name, name) == 0 ||
       (overloads_written_name(checker->current_function->name) &&
        strcmp(overloads_written_name(checker->current_function->name),
               name) == 0)) &&
      (type->refined_base || type->kind == TYPE_ENUM)) {
    return NULL;
  }
  return name;
}

static int operand_type(TypeChecker *checker, ASTNode *operand, Type **out) {
  *out = NULL;
  if (!operand || operand->type == AST_AGGREGATE_LITERAL ||
      number_under_sign(operand) || operand->type == AST_STRING_LITERAL) {
    return 1;
  }
  *out = type_checker_infer_type(checker, operand);
  return *out != NULL;
}

static int apply_binary_operator(TypeChecker *checker, ASTNode *expression) {
  BinaryExpression *binary = (BinaryExpression *)expression->data;
  const char *method = binary ? operator_method_name(binary->operator, 0)
                              : NULL;
  ASTNode *arguments[2];
  Type *left = NULL;
  Type *right = NULL;
  const char *by_left;
  const char *by_right;
  CallExpression probe = {0};
  if (!method) {
    return 1;
  }
  if (!operand_type(checker, binary->left, &left) ||
      !operand_type(checker, binary->right, &right)) {
    return 0;
  }
  by_left = operator_function(checker, left, method, "", expression);
  by_right = operator_function(checker, right, method, "", expression);
  if (!by_left && !by_right) {
    return 1;
  }
  arguments[0] = binary->left;
  arguments[1] = binary->right;
  probe.arguments = arguments;
  probe.argument_count = 2;
  if (!by_left || (by_right && by_right != by_left &&
                   !call_is_viable(checker, by_left, &probe))) {
    by_left = by_right;
  }
  return operator_become_call(expression, by_left, 0);
}

static int apply_unary_operator(TypeChecker *checker, ASTNode *expression) {
  UnaryExpression *unary = (UnaryExpression *)expression->data;
  const char *method = unary ? operator_method_name(unary->operator, 1) : NULL;
  const char *name;
  Type *operand = NULL;
  if (!method) {
    return 1;
  }
  if (!operand_type(checker, unary->operand, &operand)) {
    return 0;
  }
  name = operator_function(checker, operand, method, "", expression);
  if (!name) {
    return 1;
  }
  return operator_become_call(expression, name, 0);
}

static int apply_index_operator(TypeChecker *checker, ASTNode *expression) {
  ArrayIndexExpression *index = (ArrayIndexExpression *)expression->data;
  Type *indexed = NULL;
  const char *by_pointer;
  const char *by_value;
  if (!index || !operand_type(checker, index->array, &indexed)) {
    return 0;
  }
  if (!indexed || !type_checker_type_has_methods(indexed) ||
      (indexed->refined_base && indexed->kind != TYPE_STRUCT)) {
    return 1;
  }
  by_pointer = type_checker_is_lvalue_expression(index->array)
                   ? operator_function(checker, indexed, "index",
                                       MONO_PTR_RECEIVER_SUFFIX, expression)
                   : NULL;
  by_value = by_pointer ? NULL
                        : operator_function(checker, indexed, "index", "",
                                            expression);
  if (!by_pointer && !by_value) {
    return 1;
  }
  return operator_become_call(expression, by_pointer ? by_pointer : by_value,
                              by_pointer != NULL);
}

int type_checker_apply_operator(TypeChecker *checker, ASTNode *expression) {
  if (!checker->has_operators || !expression->data) {
    return 1;
  }
  switch (expression->type) {
  case AST_BINARY_EXPRESSION:
    return apply_binary_operator(checker, expression);
  case AST_UNARY_EXPRESSION:
    return apply_unary_operator(checker, expression);
  case AST_INDEX_EXPRESSION:
    return apply_index_operator(checker, expression);
  default:
    return 1;
  }
}

void type_checker_note_operators(TypeChecker *checker,
                                 const Program *program) {
  checker->has_operators = overloads_declare_operators(program);
}
