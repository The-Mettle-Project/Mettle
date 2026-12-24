#include "type_checker_internal.h"
#include <limits.h>
#include <math.h>
#include "codegen/target.h"
#include "monomorphize.h"
#include "overloads.h"
#include "string_intern.h"

static void type_checker_report_not_function(TypeChecker *checker,
                                             ASTNode *expression,
                                             CallExpression *call,
                                             Symbol *func_symbol);

static void type_checker_report_arithmetic_operand(TypeChecker *checker,
                                                   const char *op,
                                                   ASTNode *bad, Type *bad_type,
                                                   ASTNode *other,
                                                   Type *other_type) {
  int bad_text = bad_type && bad_type->kind == TYPE_STRING;
  int other_text = other_type && other_type->kind == TYPE_STRING;
  if (strcmp(op, "+") == 0 && (bad_text || other_text)) {
    ASTNode *value = bad_text ? other : bad;
    const char *name = value && value->type == AST_IDENTIFIER && value->data
                           ? ((Identifier *)value->data)->name
                           : "value";
    char message[256];
    char help[256];
    snprintf(message, sizeof(message),
             "'+' cannot join a 'string' with a value of type '%s'",
             bad_text ? (other_type && other_type->name ? other_type->name
                                                         : "?")
                      : (bad_type && bad_type->name ? bad_type->name : "?"));
    snprintf(help, sizeof(help),
             "put the value inside the string with braces: \"text {%s}\"",
             name);
    type_checker_error_help(checker, bad->location, NULL, message,
                            "not text", help);
    return;
  }
  type_checker_report_type_mismatch(checker, bad->location, "numeric type",
                                    bad_type ? bad_type->name : "?");
}

static void type_checker_report_uncallable(TypeChecker *checker,
                                           ASTNode *expression,
                                           ASTNode *callee, Type *callee_type) {
  if (callee && callee->type == AST_NEW_EXPRESSION) {
    const char *name = callee_type && callee_type->kind == TYPE_POINTER &&
                               callee_type->base_type &&
                               callee_type->base_type->name
                           ? callee_type->base_type->name
                           : "T";
    char help[256];
    snprintf(help, sizeof(help),
             "`new %s` takes no arguments and returns a zeroed %s; set the "
             "fields after: `var p: %s* = new %s; p->x = 1;`",
             name, name, name, name);
    type_checker_error_help(checker, expression->location, NULL,
                            "'new' allocates a zeroed value; it calls no "
                            "constructor",
                            "no constructor here", help);
    return;
  }
  type_checker_set_error_at_location(
      checker, expression->location,
      "Cannot call non-function-pointer expression");
}

static void type_checker_report_incomparable(TypeChecker *checker,
                                             SourceLocation location,
                                             Type *left, Type *right) {
  char message[512];
  snprintf(message, sizeof(message), "Cannot compare '%s' with '%s'",
           left->name, right->name);
  int char_and_text = (left->kind == TYPE_CHAR && right->kind == TYPE_STRING) ||
                      (left->kind == TYPE_STRING && right->kind == TYPE_CHAR);
  type_checker_error_help(
      checker, location, NULL, message, "different types",
      char_and_text ? "a character literal uses single quotes: 'a'; double "
                      "quotes make a string"
                    : NULL);
}

size_t type_checker_expression_multiple_of(TypeChecker *checker,
                                           ASTNode *expression, int depth) {
  long long folded = 0;
  if (!expression || depth > 16) {
    return 1;
  }
  if (type_checker_eval_integer_constant_with_checker(checker, expression,
                                                      &folded)) {
    unsigned long long magnitude =
        folded < 0 ? (unsigned long long)(-folded) : (unsigned long long)folded;
    if (magnitude == 0) {
      return 4096;
    }
    return (size_t)(magnitude & (~magnitude + 1));
  }
  if (expression->resolved_type && expression->resolved_type->refinement) {
    ASTNode *predicate = expression->resolved_type->refinement;
    if (predicate->type == AST_BINARY_EXPRESSION) {
      BinaryExpression *equality = (BinaryExpression *)predicate->data;
      long long zero = 0;
      if (equality && equality->operator &&
          strcmp(equality->operator, "==") == 0 && equality->left &&
          equality->left->type == AST_BINARY_EXPRESSION && equality->right &&
          type_checker_eval_integer_constant_with_checker(checker,
                                                          equality->right,
                                                          &zero) &&
          zero == 0) {
        BinaryExpression *modulo = (BinaryExpression *)equality->left->data;
        long long divisor = 0;
        if (modulo && modulo->operator && strcmp(modulo->operator, "%") == 0 &&
            type_checker_eval_integer_constant_with_checker(
                checker, modulo->right, &divisor) &&
            divisor > 0 && divisor <= 4096 &&
            (divisor & (divisor - 1)) == 0) {
          return (size_t)divisor;
        }
      }
    }
  }
  switch (expression->type) {
  case AST_BINARY_EXPRESSION: {
    BinaryExpression *binary = (BinaryExpression *)expression->data;
    size_t left, right;
    if (!binary || !binary->operator) {
      return 1;
    }
    left = type_checker_expression_multiple_of(checker, binary->left, depth + 1);
    right =
        type_checker_expression_multiple_of(checker, binary->right, depth + 1);
    if (strcmp(binary->operator, "*") == 0) {
      return left > 4096 / right ? 4096 : left * right;
    }
    if (strcmp(binary->operator, "+") == 0 ||
        strcmp(binary->operator, "-") == 0 ||
        strcmp(binary->operator, "|") == 0) {
      return left < right ? left : right;
    }
    if (strcmp(binary->operator, "<<") == 0) {
      long long shift = 0;
      if (type_checker_eval_integer_constant_with_checker(checker, binary->right,
                                                          &shift) &&
          shift >= 0 && shift < 12) {
        size_t scaled = left << shift;
        return scaled > 4096 ? 4096 : scaled;
      }
      return 1;
    }
    return 1;
  }
  case AST_CAST_EXPRESSION: {
    CastExpression *cast = (CastExpression *)expression->data;
    return cast ? type_checker_expression_multiple_of(checker, cast->operand,
                                                      depth + 1)
                : 1;
  }
  default:
    break;
  }
  return 1;
}

static size_t type_checker_unary_alignment(TypeChecker *checker,
                                           ASTNode *expression) {
  UnaryExpression *unary = (UnaryExpression *)expression->data;
  if (unary && unary->operator && strcmp(unary->operator, "&") == 0 &&
      unary->operand && unary->operand->type == AST_INDEX_EXPRESSION) {
    ArrayIndexExpression *index = (ArrayIndexExpression *)unary->operand->data;
    Type *base = index && index->array ? index->array->resolved_type : NULL;
    Type *element = base ? base->base_type : NULL;
    size_t base_align = 0;
    size_t stride = element ? element->size : 0;
    size_t offset_multiple;
    if (!index || !base || !element || stride == 0) {
      return 0;
    }
    if (base->declared_align) {
      base_align = base->declared_align;
    } else if (type_checker_lvalue_device_space(checker, index->array) ==
               DEVICE_SPACE_SHARED) {
      base_align = 32;
    } else if (base->kind == TYPE_ARRAY) {
      base_align = base->alignment ? base->alignment : element->size;
    } else if (base->kind == TYPE_POINTER || base->kind == TYPE_SLICE) {
      base_align = element->alignment ? element->alignment : element->size;
    }
    if (!base_align) {
      return 0;
    }
    offset_multiple =
        type_checker_expression_multiple_of(checker, index->index, 0);
    if (offset_multiple > 4096 / (stride ? stride : 1)) {
      offset_multiple = 4096;
    } else {
      offset_multiple *= stride;
    }
    return base_align < offset_multiple ? base_align : offset_multiple;
  }
  return 0;
}

size_t type_checker_address_alignment(TypeChecker *checker, ASTNode *expression,
                                      int depth) {
  if (!checker || !expression || depth > 16) {
    return 0;
  }
  if (expression->type == AST_CAST_EXPRESSION) {
    CastExpression *cast = (CastExpression *)expression->data;
    if (expression->resolved_type && expression->resolved_type->declared_align) {
      return expression->resolved_type->declared_align;
    }
    return cast ? type_checker_address_alignment(checker, cast->operand,
                                                 depth + 1)
                : 0;
  }
  if (expression->resolved_type && expression->resolved_type->declared_align) {
    return expression->resolved_type->declared_align;
  }
  if (expression->type == AST_UNARY_EXPRESSION) {
    return type_checker_unary_alignment(checker, expression);
  }
  if (expression->type == AST_IDENTIFIER) {
    Identifier *identifier = (Identifier *)expression->data;
    Symbol *symbol = identifier && identifier->name
                         ? symbol_table_lookup(checker->symbol_table,
                                               identifier->name)
                         : NULL;
    if (symbol && symbol->is_address_space_binding &&
        symbol->address_space == MTLC_ADDRESS_SPACE_WORKGROUP) {
      return 32;
    }
    if (symbol && symbol->type && symbol->type->kind == TYPE_ARRAY) {
      return symbol->type->alignment;
    }
  }
  return 0;
}

int type_checker_static_view_index_is_bounded(TypeChecker *checker,
                                              ASTNode *index, size_t extent) {
  long long constant = 0;
  int has_min = 0;
  int has_max = 0;
  long long min = 0;
  long long max = 0;
  if (!checker || !index || extent == 0) {
    return 0;
  }
  if (type_checker_eval_integer_constant(index, &constant)) {
    return constant >= 0 && (unsigned long long)constant < extent;
  }
  if (index->resolved_type &&
      type_checker_refined_index_fits(index->resolved_type, extent)) {
    return 1;
  }
  if (index->type == AST_FUNCTION_CALL) {
    CallExpression *call = (CallExpression *)index->data;
    ASTNode *owner_node = checker->current_function_decl;
    FunctionDeclaration *owner =
        owner_node && owner_node->type == AST_FUNCTION_DECLARATION
            ? (FunctionDeclaration *)owner_node->data
            : NULL;
    if (call && call->is_gpu_index && call->function_name && owner &&
        owner->is_kernel && strncmp(call->function_name, "gpu_tid_", 8) == 0) {
      int axis = call->function_name[8] == 'y'   ? 1
                 : call->function_name[8] == 'z' ? 2
                                                 : 0;
      int declared = owner->kernel_block[axis];
      if (axis > 0 && declared <= 0) {
        declared = 1;
      }
      if (declared > 0 && (size_t)declared <= extent) {
        return 1;
      }
    }
  }
  if (type_checker_expression_range(checker, index, &has_min, &min, &has_max,
                                    &max) &&
      has_min && has_max && min >= 0 && (unsigned long long)max < extent) {
    return 1;
  }
  return 0;
}

int type_checker_module_has_kernel(TypeChecker *checker) {
  ASTNode *module = checker ? checker->module_program : NULL;
  Program *program = module && module->data ? (Program *)module->data : NULL;
  if (!program) {
    return 0;
  }
  if (checker->kernel_scan_program == module &&
      checker->kernel_scan_declarations == program->declaration_count) {
    return checker->kernel_scan_found;
  }
  int found = 0;
  for (size_t i = 0; i < program->declaration_count && !found; i++) {
    ASTNode *declaration = program->declarations[i];
    FunctionDeclaration *function =
        declaration && declaration->type == AST_FUNCTION_DECLARATION
            ? (FunctionDeclaration *)declaration->data
            : NULL;
    found = function && function->is_kernel;
  }
  checker->kernel_scan_program = module;
  checker->kernel_scan_declarations = program->declaration_count;
  checker->kernel_scan_found = found;
  return found;
}

const char *type_checker_device_space_word(unsigned char space) {
  switch (space) {
  case DEVICE_SPACE_GLOBAL:
    return " global";
  case DEVICE_SPACE_SHARED:
    return " shared";
  case DEVICE_SPACE_CONSTANT:
    return " constant";
  case DEVICE_SPACE_LOCAL:
    return " local";
  case DEVICE_SPACE_GENERIC:
  default:
    return "";
  }
}

static unsigned char type_checker_space_from_mtlc(MtlcAddressSpace space) {
  switch (space) {
  case MTLC_ADDRESS_SPACE_GLOBAL:
    return DEVICE_SPACE_GLOBAL;
  case MTLC_ADDRESS_SPACE_WORKGROUP:
    return DEVICE_SPACE_SHARED;
  case MTLC_ADDRESS_SPACE_CONSTANT:
    return DEVICE_SPACE_CONSTANT;
  case MTLC_ADDRESS_SPACE_PRIVATE:
    return DEVICE_SPACE_LOCAL;
  case MTLC_ADDRESS_SPACE_GENERIC:
    return DEVICE_SPACE_GENERIC;
  default:
    return DEVICE_SPACE_NONE;
  }
}

unsigned char type_checker_lvalue_device_space(TypeChecker *checker,
                                               ASTNode *node) {
  int depth = 0;
  while (node && depth++ < 32) {
    switch (node->type) {
    case AST_IDENTIFIER: {
      Identifier *identifier = (Identifier *)node->data;
      Symbol *symbol = identifier && identifier->name
                           ? symbol_table_lookup(checker->symbol_table,
                                                 identifier->name)
                           : NULL;
      if (symbol && symbol->is_address_space_binding) {
        return type_checker_space_from_mtlc(symbol->address_space);
      }
      if (symbol && symbol->type && symbol->type->device_space) {
        return symbol->type->device_space;
      }
      return DEVICE_SPACE_NONE;
    }
    case AST_INDEX_EXPRESSION: {
      ArrayIndexExpression *index = (ArrayIndexExpression *)node->data;
      Type *base = index && index->array ? index->array->resolved_type : NULL;
      if (base && base->device_space) {
        return base->device_space;
      }
      node = index ? index->array : NULL;
      break;
    }
    case AST_MEMBER_ACCESS: {
      MemberAccess *member = (MemberAccess *)node->data;
      node = member ? member->object : NULL;
      break;
    }
    case AST_UNARY_EXPRESSION: {
      UnaryExpression *unary = (UnaryExpression *)node->data;
      Type *operand = unary && unary->operand ? unary->operand->resolved_type
                                              : NULL;
      if (unary && unary->operator && strcmp(unary->operator, "*") == 0 &&
          operand && operand->device_space) {
        return operand->device_space;
      }
      node = unary ? unary->operand : NULL;
      break;
    }
    default:
      return DEVICE_SPACE_NONE;
    }
  }
  return DEVICE_SPACE_NONE;
}

static ASTNode *type_checker_pointer_receiver(TypeChecker *checker,
                                              ASTNode *object) {
  UnaryExpression *unary = NULL;
  Type *inner_type = NULL;

  if (!object || object->type != AST_UNARY_EXPRESSION) {
    return NULL;
  }
  unary = (UnaryExpression *)object->data;
  if (!unary || !unary->operator|| strcmp(unary->operator, "*") != 0 ||
      !unary->operand) {
    return NULL;
  }
  inner_type = type_checker_infer_type(checker, unary->operand);
  if (!inner_type ||
      (inner_type->kind != TYPE_POINTER && !type_is_element_ref(inner_type)) ||
      !type_checker_type_has_methods(inner_type->base_type)) {
    return NULL;
  }
  return unary->operand;
}

static const char *type_checker_simple_name(const ASTNode *node) {
  if (node && node->type == AST_IDENTIFIER && node->data) {
    return ((const Identifier *)node->data)->name;
  }
  return NULL;
}

static void type_checker_describe_methods(TypeChecker *checker,
                                          const char *struct_name,
                                          const char *method,
                                          const char *mangled_name, char *out,
                                          size_t out_size) {
  const char *names[64];
  size_t count = 0;
  size_t prefix = strlen(struct_name);
  Scope *global = checker->symbol_table ? checker->symbol_table->global_scope
                                        : NULL;
  for (size_t i = 0; global && i < global->symbol_count && count < 64; i++) {
    Symbol *symbol = global->symbols[i];
    if (!symbol || symbol->kind != SYMBOL_FUNCTION || !symbol->name ||
        strncmp(symbol->name, struct_name, prefix) != 0 ||
        symbol->name[prefix] != '_' || !symbol->name[prefix + 1]) {
      continue;
    }
    names[count++] = symbol->name + prefix + 1;
  }
  char *closest = error_reporter_closest_candidate(method, names, count);
  if (closest) {
    size_t length = strlen(closest);
    const char *suffix = MONO_PTR_RECEIVER_SUFFIX;
    size_t suffix_length = strlen(suffix);
    if (length > suffix_length &&
        strcmp(closest + length - suffix_length, suffix) == 0) {
      closest[length - suffix_length] = '\0';
    }
    snprintf(out, out_size, "did you mean '%s'?", closest);
    free(closest);
    return;
  }
  snprintf(out, out_size,
           "a method is a function named for its type; define it as `fn "
           "%s(self: %s) -> ...`, or `fn %s%s(self: %s*)` to change the "
           "receiver",
           mangled_name, struct_name, mangled_name, MONO_PTR_RECEIVER_SUFFIX,
           struct_name);
}

static void type_checker_report_undefined_method(TypeChecker *checker,
                                                 ASTNode *expression,
                                                 CallExpression *call,
                                                 const char *struct_name,
                                                 const char *mangled_name) {
  char pointer_name[512];
  char message[1024];

  snprintf(pointer_name, sizeof(pointer_name), "%s_%s%s", struct_name,
           call->function_name, MONO_PTR_RECEIVER_SUFFIX);
  if (strcmp(pointer_name, mangled_name) != 0 &&
      symbol_table_lookup(checker->symbol_table, pointer_name)) {
    mono_pointer_receiver_message(message, sizeof(message), struct_name,
                                  call->function_name, pointer_name,
                                  call->object);
    type_checker_set_error_at_location(checker, expression->location, "%s",
                                       message);
    return;
  }
  snprintf(message, sizeof(message),
           "Undefined method '%s.%s' (expected function '%s')", struct_name,
           call->function_name, mangled_name);
  char help[768];
  type_checker_describe_methods(checker, struct_name, call->function_name,
                                mangled_name, help, sizeof(help));
  type_checker_error_help(checker, expression->location, call->function_name,
                          message, "no such method", help);
}

static int type_checker_auto_address_receiver(TypeChecker *checker,
                                              ASTNode *expression,
                                              CallExpression *call,
                                              Type *struct_type,
                                              Type *receiver_type,
                                              char **out_name) {
  const char *found = type_checker_find_method(
      checker, struct_type->name, call->function_name,
      MONO_PTR_RECEIVER_SUFFIX, expression->location.filename, NULL);
  ASTNode *object = call->object;
  char *name;
  if (type_is_element_ref(receiver_type) || !found) {
    return 0;
  }
  name = mettle_strdup(found);
  if (!name) {
    type_checker_set_error_at_location(
        checker, expression->location,
        "Out of memory while resolving struct method call");
    return -1;
  }
  if (receiver_type->kind == TYPE_POINTER) {
    *out_name = name;
    return 1;
  }
  if (!type_checker_is_lvalue_expression(object)) {
    type_checker_set_error_at_location(
        checker, object->location,
        "'%s' writes through its receiver, and this one is a temporary; "
        "store it in a variable first",
        name);
    free(name);
    return -1;
  }
  ASTNode *address = ast_create_unary_expression("&", object, object->location);
  if (!address) {
    free(name);
    type_checker_set_error_at_location(
        checker, expression->location,
        "Out of memory while resolving struct method call");
    return -1;
  }
  for (size_t i = 0; i < expression->child_count; i++) {
    if (expression->children[i] == object) {
      expression->children[i] = address;
      break;
    }
  }
  call->object = address;
  if (!type_checker_infer_type(checker, address)) {
    free(name);
    return -1;
  }
  *out_name = name;
  return 1;
}

static void type_checker_report_method_without_struct(TypeChecker *checker,
                                                      ASTNode *expression,
                                                      CallExpression *call,
                                                      Type *receiver_type) {
  const char *receiver_name =
      (receiver_type && receiver_type->name) ? receiver_type->name : "unknown";
  int is_sequence = receiver_type && (receiver_type->kind == TYPE_ARRAY ||
                                      receiver_type->kind == TYPE_SLICE ||
                                      receiver_type->kind == TYPE_STRING);
  int asks_length = strcmp(call->function_name, "len") == 0 ||
                    strcmp(call->function_name, "length") == 0 ||
                    strcmp(call->function_name, "size") == 0 ||
                    strcmp(call->function_name, "count") == 0;
  char message[512];
  snprintf(message, sizeof(message),
           "'.%s()' calls a method, and methods belong to structs; this "
           "value has type '%s'",
           call->function_name, receiver_name);
  type_checker_error_help(
      checker, expression->location, call->function_name, message,
      "no methods here",
      is_sequence && asks_length
          ? "the length is a field: write `.length` with no parentheses"
          : "call a function with the value as its argument: "
            "`name(value)`");
}

static int type_checker_call_through_field(TypeChecker *checker,
                                           ASTNode *expression,
                                           CallExpression *call) {
  ASTNode **args = call->arguments;
  size_t argc = call->argument_count;
  ASTNode *member = ast_create_member_access(call->object, call->function_name,
                                             expression->location);
  FuncPtrCall *fp = member ? malloc(sizeof(FuncPtrCall)) : NULL;
  if (!fp) {
    type_checker_set_error_at_location(
        checker, expression->location,
        "Out of memory while resolving field call");
    return 0;
  }
  fp->function = member;
  fp->arguments = args;
  fp->argument_count = argc;
  fp->effect_signature = NULL;
  expression->child_count = 0;
  expression->type = AST_FUNC_PTR_CALL;
  expression->data = fp;
  expression->resolved_type = NULL;
  ast_add_child(expression, member);
  for (size_t i = 0; i < argc; i++) {
    if (args[i]) {
      ast_add_child(expression, args[i]);
    }
  }
  return 1;
}

static int type_checker_method_takes_value(TypeChecker *checker,
                                           const char *name) {
  const OverloadSet *set = overloads_find(name);
  const Symbol *method = symbol_table_lookup_global(
      checker->symbol_table, set ? set->members[0].name : name);
  const Type *self = method && method->kind == SYMBOL_FUNCTION &&
                             method->data.function.parameter_count > 0
                         ? method->data.function.parameter_types[0]
                         : NULL;
  return type_checker_type_has_methods(self);
}

int type_checker_desugar_struct_method_call(TypeChecker *checker,
                                                   ASTNode *expression,
                                                   CallExpression *call) {
  Type *receiver_type = NULL;
  Type *struct_type = NULL;
  ASTNode *pointer_receiver = NULL;
  char *mangled_name = NULL;
  const char *hidden_in = NULL;
  ASTNode **new_args = NULL;
  size_t name_len = 0;

  if (!checker || !expression || !call || !call->object ||
      !call->function_name) {
    return 1;
  }

  receiver_type = type_checker_infer_type(checker, call->object);
  struct_type = type_checker_method_receiver_struct_type(receiver_type);
  if (!struct_type || !struct_type->name) {
    type_checker_report_method_without_struct(checker, expression, call,
                                              receiver_type);
    return 0;
  }

  pointer_receiver = type_checker_pointer_receiver(checker, call->object);
  if (pointer_receiver) {
    const char *found = type_checker_find_method(
        checker, struct_type->name, call->function_name,
        MONO_PTR_RECEIVER_SUFFIX, expression->location.filename, NULL);
    mangled_name = found ? mettle_strdup(found) : NULL;
    if (mangled_name) {
      ASTNode *deref = call->object;
      UnaryExpression *unary = (UnaryExpression *)deref->data;
      for (size_t i = 0; i < expression->child_count; i++) {
        if (expression->children[i] == deref) {
          expression->children[i] = pointer_receiver;
          break;
        }
      }
      unary->operand = NULL;
      deref->child_count = 0;
      ast_destroy_node(deref);
      call->object = pointer_receiver;
    } else {
      pointer_receiver = NULL;
    }
  }

  if (!mangled_name) {
    const char *found = type_checker_find_method(
        checker, struct_type->name, call->function_name, "",
        expression->location.filename, &hidden_in);
    name_len = strlen(struct_type->name) + 1 + strlen(call->function_name) + 1;
    mangled_name = found ? mettle_strdup(found) : malloc(name_len);
    if (!mangled_name) {
      type_checker_set_error_at_location(
          checker, expression->location,
          "Out of memory while resolving struct method call");
      return 0;
    }
    if (!found) {
      snprintf(mangled_name, name_len, "%s_%s", struct_type->name,
               call->function_name);
    }
  }

  if (!type_checker_function_exists(checker, mangled_name) &&
      !pointer_receiver) {
    char *pointer_name = NULL;
    int addressed = type_checker_auto_address_receiver(
        checker, expression, call, struct_type, receiver_type, &pointer_name);
    if (addressed < 0) {
      free(mangled_name);
      return 0;
    }
    if (addressed > 0) {
      free(mangled_name);
      mangled_name = pointer_name;
    }
  }

  if (!type_checker_function_exists(checker, mangled_name)) {
    Type *field_type = type_get_field_type(struct_type, call->function_name);
    if (field_type && field_type->kind == TYPE_FUNCTION_POINTER) {
      free(mangled_name);
      return type_checker_call_through_field(checker, expression, call);
    }

    if (!hidden_in) {
      type_checker_find_method(checker, struct_type->name, call->function_name,
                               MONO_PTR_RECEIVER_SUFFIX,
                               expression->location.filename, &hidden_in);
    }
    if (hidden_in) {
      type_checker_set_error_at_location(
          checker, expression->location,
          "'%s.%s' exists in '%s', and this file does not import it; export "
          "it there, and name it in a selective import",
          type_written_name(struct_type->name), call->function_name, hidden_in);
    } else {
      type_checker_report_undefined_method(checker, expression, call,
                                           struct_type->name, mangled_name);
    }
    free(mangled_name);
    return 0;
  }

  if (receiver_type->kind == TYPE_POINTER &&
      !type_is_element_ref(receiver_type)) {
    if (type_checker_method_takes_value(checker, mangled_name)) {
      ASTNode *object = call->object;
      ASTNode *deref =
          ast_create_unary_expression("*", object, object->location);
      if (!deref) {
        free(mangled_name);
        type_checker_set_error_at_location(
            checker, expression->location,
            "Out of memory while resolving struct method call");
        return 0;
      }
      for (size_t i = 0; i < expression->child_count; i++) {
        if (expression->children[i] == object) {
          expression->children[i] = deref;
          break;
        }
      }
      call->object = deref;
      if (!type_checker_infer_type(checker, deref)) {
        free(mangled_name);
        return 0;
      }
    }
  }

  new_args = malloc((call->argument_count + 1) * sizeof(ASTNode *));
  if (!new_args) {
    free(mangled_name);
    type_checker_set_error_at_location(
        checker, expression->location,
        "Out of memory while rewriting struct method call");
    return 0;
  }

  new_args[0] = call->object;
  for (size_t i = 0; i < call->argument_count; i++) {
    new_args[i + 1] = call->arguments[i];
  }
  free(call->arguments);
  call->arguments = new_args;
  call->argument_count++;
  call->object = NULL;

  mettle_free_string(call->function_name);
  call->function_name = mangled_name;
  return 1;
}

static Type *type_checker_gpu_index_builtin(TypeChecker *checker,
                                            ASTNode *expression,
                                            CallExpression *call,
                                            int *handled) {
  *handled = 0;
  if (!call || !call->is_gpu_index) return NULL;
  *handled = 1;
  FunctionDeclaration *owner =
      checker->current_function_decl &&
              checker->current_function_decl->type == AST_FUNCTION_DECLARATION
          ? (FunctionDeclaration *)checker->current_function_decl->data
          : NULL;
  if (!owner || !owner->is_kernel) {
    type_checker_set_error_at_location(
        checker, expression->location,
        "GPU index built-ins are only legal directly inside a GPU kernel");
    return NULL;
  }
  if (call->argument_count != 0) {
    type_checker_set_error_at_location(checker, expression->location,
                                       "GPU index built-ins take no arguments");
    return NULL;
  }
  return checker->builtin_int32;
}

static Type *type_checker_layout_copy_builtin(TypeChecker *checker,
                                              ASTNode *expression,
                                              CallExpression *call,
                                              int *handled) {
  Type *destination;
  Type *source;
  *handled = 0;
  if (!call || !call->function_name || call->object ||
      strcmp(call->function_name, "layout_copy") != 0) {
    return NULL;
  }
  *handled = 1;
  if (call->argument_count != 2) {
    type_checker_set_error_at_location(
        checker, expression->location,
        "'layout_copy' takes the view to write and the view to read");
    return NULL;
  }
  destination = type_checker_infer_type(checker, call->arguments[0]);
  source = type_checker_infer_type(checker, call->arguments[1]);
  if (!destination || !source) {
    return NULL;
  }
  if (destination->kind != TYPE_SLICE || source->kind != TYPE_SLICE ||
      destination->view_extents[0] == 0 || source->view_extents[0] == 0 ||
      type_view_rank(destination) != 2 || type_view_rank(source) != 2) {
    type_checker_set_error_at_location(
        checker, expression->location,
        "'layout_copy' moves elements between two views whose extents are in "
        "their types");
    return NULL;
  }
  if (destination->view_extents[0] != source->view_extents[0] ||
      destination->view_extents[1] != source->view_extents[1] ||
      !type_checker_types_equal(destination->base_type, source->base_type)) {
    type_checker_set_error_at_location(
        checker, expression->location,
        "'layout_copy' needs the same shape on both sides: '%s' and '%s' are "
        "different tiles",
        destination->name ? destination->name : "?",
        source->name ? source->name : "?");
    return NULL;
  }
  if (destination->view_layout == source->view_layout &&
      destination->view_layout_param == source->view_layout_param) {
    type_checker_set_error_at_location(
        checker, expression->location,
        "both sides of this 'layout_copy' are laid out the same way, so it "
        "moves nothing");
    return NULL;
  }
  return checker->builtin_void;
}

static Type *type_checker_uniform_mark_builtin(TypeChecker *checker,
                                               ASTNode *expression,
                                               CallExpression *call,
                                               int *handled) {
  Type *value_type;
  *handled = 0;
  if (call && call->function_name && !call->object && !call->is_role_test &&
      strcmp(call->function_name, "gpu_role_test") == 0) {
    *handled = 1;
    type_checker_set_error_at_location(
        checker, expression->location,
        "'gpu_role_test' is what 'role.NAME' becomes in a kernel that "
        "declares roles; write the role");
    return NULL;
  }
  if (!call || !call->function_name || call->object ||
      (strcmp(call->function_name, "workgroup_uniform") != 0 &&
       strcmp(call->function_name, "subgroup_uniform") != 0) ||
      !type_checker_module_has_kernel(checker)) {
    return NULL;
  }
  *handled = 1;
  if (call->argument_count != 1) {
    type_checker_set_error_at_location(
        checker, expression->location, "'%s' takes one value, got %llu",
        call->function_name, (unsigned long long)call->argument_count);
    return NULL;
  }
  value_type = type_checker_infer_type(checker, call->arguments[0]);
  if (!value_type) return NULL;
  if (value_type != checker->builtin_bool &&
      !type_checker_is_integer_type(value_type) &&
      !type_checker_is_floating_type(value_type) &&
      value_type->kind != TYPE_POINTER) {
    type_checker_set_error_at_location(
        checker, call->arguments[0]->location,
        "'%s' marks a bool, an integer, a float or a pointer, and this is "
        "'%s'",
        call->function_name, value_type->name ? value_type->name : "unknown");
    return NULL;
  }
  if (!type_checker_declare_gpu_intrinsic(checker, call->function_name) &&
      !symbol_table_lookup(checker->symbol_table, call->function_name)) {
    type_checker_set_error_at_location(
        checker, expression->location, "Out of memory declaring '%s'",
        call->function_name);
    return NULL;
  }
  return value_type;
}

static Type *type_checker_subgroup_builtin(TypeChecker *checker,
                                           ASTNode *expression,
                                           CallExpression *call,
                                           int *handled) {
  const char *selected = NULL;
  Type *value_type = NULL;
  *handled = 0;
  if (!call || !call->function_name || call->object) return NULL;
  int is_local_id = strcmp(call->function_name, "subgroup_local_id") == 0;
  int is_size = strcmp(call->function_name, "subgroup_size") == 0;
  int is_broadcast = strcmp(call->function_name, "subgroup_broadcast") == 0;
  int is_shuffle = strcmp(call->function_name, "subgroup_shuffle") == 0;
  int is_ballot = strcmp(call->function_name, "subgroup_ballot") == 0;
  int is_any = strcmp(call->function_name, "subgroup_any") == 0;
  int is_all = strcmp(call->function_name, "subgroup_all") == 0;
  int is_reduce_add =
      strcmp(call->function_name, "subgroup_reduce_add") == 0;
  int is_reduce_min =
      strcmp(call->function_name, "subgroup_reduce_min") == 0;
  int is_reduce_max =
      strcmp(call->function_name, "subgroup_reduce_max") == 0;
  int is_scan_inclusive =
      strcmp(call->function_name, "subgroup_scan_inclusive_add") == 0;
  int is_scan_exclusive =
      strcmp(call->function_name, "subgroup_scan_exclusive_add") == 0;
  if (!is_local_id && !is_size && !is_broadcast && !is_shuffle &&
      !is_ballot && !is_any && !is_all && !is_reduce_add &&
      !is_reduce_min && !is_reduce_max && !is_scan_inclusive &&
      !is_scan_exclusive) {
    return NULL;
  }
  *handled = 1;

  FunctionDeclaration *owner =
      checker->current_function_decl &&
              checker->current_function_decl->type == AST_FUNCTION_DECLARATION
          ? (FunctionDeclaration *)checker->current_function_decl->data
          : NULL;
  if (!owner || !type_checker_module_has_kernel(checker)) {
    type_checker_set_error_at_location(
        checker, expression->location,
        "Subgroup built-ins are only legal inside a GPU kernel or a device "
        "function a kernel in the same module reaches");
    return NULL;
  }
  size_t expected = (is_local_id || is_size) ? 0
                    : (is_broadcast || is_shuffle || is_ballot) ? 2
                                                                  : 1;
  if (call->argument_count != expected) {
    type_checker_set_error_at_location(
        checker, expression->location,
        "Subgroup built-in '%s' expects %llu arguments, got %llu",
        call->function_name, (unsigned long long)expected,
        (unsigned long long)call->argument_count);
    return NULL;
  }
  if (is_local_id || is_size) return checker->builtin_uint32;

  if (is_ballot || is_any || is_all) {
    Type *predicate_type =
        type_checker_infer_type(checker, call->arguments[0]);
    if (!predicate_type) return NULL;
    if (predicate_type != checker->builtin_bool) {
      type_checker_set_error_at_location(
          checker, call->arguments[0]->location,
          "Subgroup '%s' predicate must be bool, got '%s'",
          is_ballot ? "ballot" : is_any ? "any" : "all",
          predicate_type->name ? predicate_type->name : "unknown");
      return NULL;
    }
    if (is_ballot) {
      Type *word_type =
          type_checker_infer_type(checker, call->arguments[1]);
      if (!word_type) return NULL;
      if (!type_checker_is_integer_type(word_type)) {
        type_checker_set_error_at_location(
            checker, call->arguments[1]->location,
            "Subgroup ballot word index must be an integer, got '%s'",
            word_type->name ? word_type->name : "unknown");
        return NULL;
      }
      selected = "subgroup_ballot_word";
    } else {
      selected = is_any ? "subgroup_any" : "subgroup_all";
    }
    char *replacement = strdup(selected);
    if (!replacement) {
      type_checker_set_error_at_location(
          checker, expression->location,
          "Out of memory resolving subgroup built-in");
      return NULL;
    }
    mettle_free_string(call->function_name);
    call->function_name = replacement;
    return is_ballot ? checker->builtin_uint32 : checker->builtin_bool;
  }

  value_type = type_checker_infer_type(checker, call->arguments[0]);
  if (!value_type) return NULL;
  if (value_type != checker->builtin_uint32 &&
      value_type != checker->builtin_float32) {
    const char *operation = is_broadcast          ? "broadcast"
                            : is_shuffle          ? "shuffle"
                            : is_reduce_add        ? "reduce_add"
                            : is_reduce_min        ? "reduce_min"
                            : is_reduce_max        ? "reduce_max"
                            : is_scan_inclusive    ? "scan_inclusive_add"
                                                   : "scan_exclusive_add";
    type_checker_set_error_at_location(
        checker, call->arguments[0]->location,
        "Subgroup '%s' value must be uint32 or float32, got '%s'",
        operation,
        value_type->name ? value_type->name : "unknown");
    return NULL;
  }
  if (is_broadcast || is_shuffle) {
    Type *lane_type = type_checker_infer_type(checker, call->arguments[1]);
    if (!lane_type) return NULL;
    if (!type_checker_is_integer_type(lane_type)) {
      type_checker_set_error_at_location(
          checker, call->arguments[1]->location,
          "Subgroup %s source lane must be an integer, got '%s'",
          is_shuffle ? "shuffle" : "broadcast",
          lane_type->name ? lane_type->name : "unknown");
      return NULL;
    }
  }

  if (is_broadcast) {
    selected = value_type == checker->builtin_float32
                   ? "subgroup_broadcast_f32"
                   : "subgroup_broadcast_u32";
  } else if (is_shuffle) {
    selected = value_type == checker->builtin_float32
                   ? "subgroup_shuffle_f32"
                   : "subgroup_shuffle_u32";
  } else if (is_reduce_add) {
    selected = value_type == checker->builtin_float32
                   ? "subgroup_reduce_add_f32"
                   : "subgroup_reduce_add_u32";
  } else if (is_reduce_min) {
    selected = value_type == checker->builtin_float32
                   ? "subgroup_reduce_min_f32"
                   : "subgroup_reduce_min_u32";
  } else if (is_reduce_max) {
    selected = value_type == checker->builtin_float32
                   ? "subgroup_reduce_max_f32"
                   : "subgroup_reduce_max_u32";
  } else if (is_scan_inclusive) {
    selected = value_type == checker->builtin_float32
                   ? "subgroup_scan_inclusive_add_f32"
                   : "subgroup_scan_inclusive_add_u32";
  } else {
    selected = value_type == checker->builtin_float32
                   ? "subgroup_scan_exclusive_add_f32"
                   : "subgroup_scan_exclusive_add_u32";
  }
  char *replacement = strdup(selected);
  if (!replacement) {
    type_checker_set_error_at_location(checker, expression->location,
                                       "Out of memory resolving subgroup built-in");
    return NULL;
  }
  mettle_free_string(call->function_name);
  call->function_name = replacement;
  return value_type;
}

const char *type_checker_tensor_option_identifier(ASTNode *node) {
  if (!node || node->type != AST_IDENTIFIER || !node->data) return NULL;
  return ((Identifier *)node->data)->name;
}

static MtlcMemoryOrder type_checker_atomic_order_name(const char *name) {
  if (!name) return MTLC_MEMORY_ORDER_DEFAULT;
  if (!strcmp(name, "relaxed")) return MTLC_MEMORY_ORDER_RELAXED;
  if (!strcmp(name, "acquire")) return MTLC_MEMORY_ORDER_ACQUIRE;
  if (!strcmp(name, "release")) return MTLC_MEMORY_ORDER_RELEASE;
  if (!strcmp(name, "acq_rel")) return MTLC_MEMORY_ORDER_ACQ_REL;
  if (!strcmp(name, "seq_cst")) return MTLC_MEMORY_ORDER_SEQ_CST;
  return MTLC_MEMORY_ORDER_DEFAULT;
}

static MtlcMemoryScope type_checker_atomic_scope_name(const char *name) {
  if (!name) return MTLC_MEMORY_SCOPE_DEFAULT;
  if (!strcmp(name, "work_item")) return MTLC_MEMORY_SCOPE_WORK_ITEM;
  if (!strcmp(name, "subgroup")) return MTLC_MEMORY_SCOPE_SUBGROUP;
  if (!strcmp(name, "workgroup")) return MTLC_MEMORY_SCOPE_WORKGROUP;
  if (!strcmp(name, "device")) return MTLC_MEMORY_SCOPE_DEVICE;
  if (!strcmp(name, "system")) return MTLC_MEMORY_SCOPE_SYSTEM;
  return MTLC_MEMORY_SCOPE_DEFAULT;
}

static MtlcAddressSpace type_checker_atomic_space_name(const char *name) {
  if (name && !strcmp(name, "global")) return MTLC_ADDRESS_SPACE_GLOBAL;
  if (name && !strcmp(name, "workgroup"))
    return MTLC_ADDRESS_SPACE_WORKGROUP;
  return MTLC_ADDRESS_SPACE_DEFAULT;
}

static int type_checker_atomic_failure_valid(MtlcMemoryOrder success,
                                             MtlcMemoryOrder failure) {
  if (failure != MTLC_MEMORY_ORDER_RELAXED &&
      failure != MTLC_MEMORY_ORDER_ACQUIRE &&
      failure != MTLC_MEMORY_ORDER_SEQ_CST)
    return 0;
  switch (success) {
  case MTLC_MEMORY_ORDER_RELAXED:
    return failure == MTLC_MEMORY_ORDER_RELAXED;
  case MTLC_MEMORY_ORDER_ACQUIRE:
  case MTLC_MEMORY_ORDER_ACQ_REL:
    return failure == MTLC_MEMORY_ORDER_RELAXED ||
           failure == MTLC_MEMORY_ORDER_ACQUIRE;
  case MTLC_MEMORY_ORDER_RELEASE:
    return failure == MTLC_MEMORY_ORDER_RELAXED;
  case MTLC_MEMORY_ORDER_SEQ_CST:
    return 1;
  default:
    return 0;
  }
}

static Type *type_checker_atomic_builtin(TypeChecker *checker,
                                         ASTNode *expression,
                                         CallExpression *call,
                                         int *handled) {
  const char *stem = NULL;
  size_t positional_count = 3;
  int is_compare_exchange = 0;
  int is_load = 0, is_store = 0;
  *handled = 0;
  if (!call || !call->function_name || call->object) return NULL;
  if (!strcmp(call->function_name, "atomic_fetch_add")) stem = "atomic_add";
  else if (!strcmp(call->function_name, "atomic_fetch_sub")) stem = "atomic_sub";
  else if (!strcmp(call->function_name, "atomic_fetch_min")) stem = "atomic_min";
  else if (!strcmp(call->function_name, "atomic_fetch_max")) stem = "atomic_max";
  else if (!strcmp(call->function_name, "atomic_fetch_and")) stem = "atomic_and";
  else if (!strcmp(call->function_name, "atomic_fetch_or")) stem = "atomic_or";
  else if (!strcmp(call->function_name, "atomic_fetch_xor")) stem = "atomic_xor";
  else if (!strcmp(call->function_name, "atomic_load")) {
    stem = "atomic_load";
    positional_count = 2;
    is_load = 1;
  }
  else if (!strcmp(call->function_name, "atomic_store")) {
    stem = "atomic_store";
    positional_count = 3;
    is_store = 1;
  }
  else if (!strcmp(call->function_name, "atomic_exchange")) stem = "atomic_exchange";
  else if (!strcmp(call->function_name, "atomic_compare_exchange")) {
    stem = "atomic_compare_exchange";
    positional_count = 4;
    is_compare_exchange = 1;
  } else {
    return NULL;
  }
  *handled = 1;

  FunctionDeclaration *owner =
      checker->current_function_decl &&
              checker->current_function_decl->type == AST_FUNCTION_DECLARATION
          ? (FunctionDeclaration *)checker->current_function_decl->data
          : NULL;
  if (!owner || !owner->is_kernel) {
    type_checker_set_error_at_location(
        checker, expression->location,
        "Atomic GPU built-ins are only legal directly inside a GPU kernel");
    return NULL;
  }
  if (call->argument_count < positional_count) {
    type_checker_set_error_at_location(
        checker, expression->location,
        "Atomic built-in '%s' expects %llu positional operands before named options",
        call->function_name, (unsigned long long)positional_count);
    return NULL;
  }
  for (size_t i = 0; i < positional_count; i++) {
    if (call->argument_names && call->argument_names[i]) {
      type_checker_set_error_at_location(
          checker, call->arguments[i]->location,
          "The first %llu atomic operands are positional",
          (unsigned long long)positional_count);
      return NULL;
    }
  }

  Type *buffer_type =
      type_checker_infer_type(checker, call->arguments[0]);
  Type *value_type =
      buffer_type &&
              (buffer_type->kind == TYPE_POINTER ||
               buffer_type->kind == TYPE_ARRAY)
          ? buffer_type->base_type
          : NULL;
  if (!value_type || (value_type != checker->builtin_uint32 &&
                      value_type != checker->builtin_uint64)) {
    type_checker_set_error_at_location(
        checker, call->arguments[0]->location,
        "Atomic storage must be a uint32* or uint64* (or matching workgroup array)");
    return NULL;
  }
  Type *index_type =
      type_checker_infer_type(checker, call->arguments[1]);
  if (!index_type || !type_checker_is_integer_type(index_type)) {
    type_checker_set_error_at_location(
        checker, call->arguments[1]->location,
        "Atomic element index must have integer type");
    return NULL;
  }
  for (size_t i = 2; i < positional_count; i++) {
    Type *operand_type =
        type_checker_infer_type(checker, call->arguments[i]);
    int compatible = operand_type == value_type;
    if (!compatible && call->arguments[i]->type == AST_NUMBER_LITERAL) {
      NumberLiteral *literal = (NumberLiteral *)call->arguments[i]->data;
      compatible = literal && !literal->is_float && literal->int_value >= 0 &&
                   (value_type == checker->builtin_uint64 ||
                    (unsigned long long)literal->int_value <= UINT32_MAX);
    }
    if (!compatible) {
      type_checker_set_error_at_location(
          checker, call->arguments[i]->location,
          "Atomic value operand %llu must match storage element type '%s'",
          (unsigned long long)(i - 1),
          value_type->name ? value_type->name : "unsigned integer");
      return NULL;
    }
  }

  MtlcAddressSpace inferred_space = MTLC_ADDRESS_SPACE_GLOBAL;
  int fixed_space = 0;
  if (call->arguments[0]->type == AST_IDENTIFIER &&
      call->arguments[0]->data) {
    Identifier *identifier = (Identifier *)call->arguments[0]->data;
    Symbol *symbol = type_checker_resolve_identifier(checker, identifier);
    if (symbol && symbol->address_space != MTLC_ADDRESS_SPACE_DEFAULT) {
      inferred_space = symbol->address_space;
      fixed_space = symbol->is_address_space_binding ||
                    symbol->address_space == MTLC_ADDRESS_SPACE_GLOBAL;
    }
  }
  if (inferred_space != MTLC_ADDRESS_SPACE_GLOBAL &&
      inferred_space != MTLC_ADDRESS_SPACE_WORKGROUP) {
    type_checker_set_error_at_location(
        checker, call->arguments[0]->location,
        "Atomics require global or workgroup storage");
    return NULL;
  }

  MtlcAddressSpace address_space = inferred_space;
  MtlcMemoryOrder order = MTLC_MEMORY_ORDER_SEQ_CST;
  MtlcMemoryOrder failure_order = MTLC_MEMORY_ORDER_DEFAULT;
  MtlcMemoryScope scope = MTLC_MEMORY_SCOPE_DEFAULT;
  int have_failure_order = 0;
  for (size_t i = positional_count; i < call->argument_count; i++) {
    const char *option = call->argument_names ? call->argument_names[i] : NULL;
    const char *identifier =
        type_checker_tensor_option_identifier(call->arguments[i]);
    if (!option) {
      type_checker_set_error_at_location(
          checker, call->arguments[i]->location,
          "Atomic configuration operands must be named");
      return NULL;
    }
    for (size_t prior = positional_count; prior < i; prior++) {
      if (call->argument_names[prior] &&
          !strcmp(call->argument_names[prior], option)) {
        type_checker_set_error_at_location(checker,
                                           call->arguments[i]->location,
                                           "Duplicate atomic option '%s'",
                                           option);
        return NULL;
      }
    }
    if (!strcmp(option, "order") || !strcmp(option, "success_order")) {
      order = type_checker_atomic_order_name(identifier);
      if (order == MTLC_MEMORY_ORDER_DEFAULT) {
        type_checker_set_error_at_location(
            checker, call->arguments[i]->location,
            "Atomic order must be relaxed, acquire, release, acq_rel, or seq_cst");
        return NULL;
      }
    } else if (!strcmp(option, "failure_order")) {
      failure_order = type_checker_atomic_order_name(identifier);
      have_failure_order = 1;
      if (failure_order == MTLC_MEMORY_ORDER_DEFAULT) {
        type_checker_set_error_at_location(
            checker, call->arguments[i]->location,
            "Atomic failure_order must be relaxed, acquire, or seq_cst");
        return NULL;
      }
    } else if (!strcmp(option, "scope")) {
      scope = type_checker_atomic_scope_name(identifier);
      if (scope == MTLC_MEMORY_SCOPE_DEFAULT) {
        type_checker_set_error_at_location(
            checker, call->arguments[i]->location,
            "Atomic scope must be work_item, subgroup, workgroup, device, or system");
        return NULL;
      }
    } else if (!strcmp(option, "space")) {
      address_space = type_checker_atomic_space_name(identifier);
      if (address_space == MTLC_ADDRESS_SPACE_DEFAULT) {
        type_checker_set_error_at_location(
            checker, call->arguments[i]->location,
            "Atomic space must be global or workgroup");
        return NULL;
      }
      if (fixed_space && address_space != inferred_space) {
        type_checker_set_error_at_location(
            checker, call->arguments[i]->location,
            "Atomic space conflicts with the storage operand's declared address space");
        return NULL;
      }
    } else {
      type_checker_set_error_at_location(checker,
                                         call->arguments[i]->location,
                                         "Unknown atomic option '%s'", option);
      return NULL;
    }
  }
  if (!is_compare_exchange && have_failure_order) {
    type_checker_set_error_at_location(
        checker, expression->location,
        "failure_order is only valid for atomic_compare_exchange");
    return NULL;
  }
  if (is_compare_exchange) {
    if (!have_failure_order) {
      failure_order = order == MTLC_MEMORY_ORDER_SEQ_CST
                          ? MTLC_MEMORY_ORDER_SEQ_CST
                      : (order == MTLC_MEMORY_ORDER_ACQUIRE ||
                         order == MTLC_MEMORY_ORDER_ACQ_REL)
                          ? MTLC_MEMORY_ORDER_ACQUIRE
                          : MTLC_MEMORY_ORDER_RELAXED;
    }
    if (!type_checker_atomic_failure_valid(order, failure_order)) {
      type_checker_set_error_at_location(
          checker, expression->location,
          "Atomic failure_order may not be release/acq_rel or stronger than success order");
      return NULL;
    }
  } else {
    failure_order = MTLC_MEMORY_ORDER_RELAXED;
  }
  if (is_load && order != MTLC_MEMORY_ORDER_RELAXED &&
      order != MTLC_MEMORY_ORDER_ACQUIRE &&
      order != MTLC_MEMORY_ORDER_SEQ_CST) {
    type_checker_set_error_at_location(
        checker, expression->location,
        "Atomic load order must be relaxed, acquire, or seq_cst");
    return NULL;
  }
  if (is_store && order != MTLC_MEMORY_ORDER_RELAXED &&
      order != MTLC_MEMORY_ORDER_RELEASE &&
      order != MTLC_MEMORY_ORDER_SEQ_CST) {
    type_checker_set_error_at_location(
        checker, expression->location,
        "Atomic store order must be relaxed, release, or seq_cst");
    return NULL;
  }
  if (scope == MTLC_MEMORY_SCOPE_DEFAULT) {
    scope = address_space == MTLC_ADDRESS_SPACE_WORKGROUP
                ? MTLC_MEMORY_SCOPE_WORKGROUP
                : MTLC_MEMORY_SCOPE_DEVICE;
  }
  if (address_space == MTLC_ADDRESS_SPACE_WORKGROUP &&
      scope > MTLC_MEMORY_SCOPE_WORKGROUP) {
    type_checker_set_error_at_location(
        checker, expression->location,
        "Workgroup atomics cannot request device or system scope");
    return NULL;
  }

  char selected[64];
  snprintf(selected, sizeof(selected), "%s_%s", stem,
           value_type == checker->builtin_uint64 ? "u64" : "u32");
  char *replacement = strdup(selected);
  if (!replacement) {
    type_checker_set_error_at_location(checker, expression->location,
                                       "Out of memory resolving atomic built-in");
    return NULL;
  }
  mettle_free_string(call->function_name);
  call->function_name = replacement;
  call->is_gpu_atomic = 1;
  call->atomic_address_space = address_space;
  call->atomic_memory_order = order;
  call->atomic_failure_order = failure_order;
  call->atomic_memory_scope = scope;
  return is_store ? checker->builtin_void : value_type;
}

static Type *type_checker_async_copy_builtin(TypeChecker *checker,
                                             ASTNode *expression,
                                             CallExpression *call,
                                             int *handled) {
  int is_copy = 0, is_commit = 0, is_wait = 0;
  *handled = 0;
  if (!call || !call->function_name || call->object) return NULL;
  if (!strcmp(call->function_name, "async_copy_workgroup")) {
    is_copy = 1;
  } else if (!strcmp(call->function_name, "async_copy_commit")) {
    is_commit = 1;
  } else if (!strcmp(call->function_name, "async_copy_wait")) {
    is_wait = 1;
  } else {
    return NULL;
  }
  *handled = 1;

  FunctionDeclaration *owner =
      checker->current_function_decl &&
              checker->current_function_decl->type == AST_FUNCTION_DECLARATION
          ? (FunctionDeclaration *)checker->current_function_decl->data
          : NULL;
  if (!owner || !owner->is_kernel) {
    type_checker_set_error_at_location(
        checker, expression->location,
        "Asynchronous workgroup copies are only legal directly inside a GPU kernel");
    return NULL;
  }

  call->is_gpu_async_copy = 1;
  call->async_copy_cache = MTLC_ASYNC_CACHE_ALL;
  call->async_copy_transaction_bytes = 4;
  if (is_commit) {
    if (call->argument_count != 0) {
      type_checker_set_error_at_location(
          checker, expression->location,
          "async_copy_commit expects no arguments");
      return NULL;
    }
    return checker->builtin_void;
  }
  if (is_wait) {
    long long pending = -1;
    if (call->argument_count != 1 ||
        !type_checker_comptime_integer(checker, call->arguments[0],
                                       &pending) ||
        pending < 0 || pending > 7 ||
        (call->argument_names && call->argument_names[0])) {
      type_checker_set_error_at_location(
          checker, expression->location,
          "async_copy_wait expects one compile-time pending-group count in [0, 7]");
      return NULL;
    }
    call->async_copy_pending_groups = (uint32_t)pending;
    return checker->builtin_void;
  }

  if (!is_copy || call->argument_count < 3) {
    type_checker_set_error_at_location(
        checker, expression->location,
        "async_copy_workgroup expects destination, source, and a compile-time element count");
    return NULL;
  }
  for (size_t i = 0; i < 3; i++) {
    if (call->argument_names && call->argument_names[i]) {
      type_checker_set_error_at_location(
          checker, call->arguments[i]->location,
          "The first three async_copy_workgroup operands are positional");
      return NULL;
    }
  }
  Type *destination = type_checker_infer_type(checker, call->arguments[0]);
  Type *source = type_checker_infer_type(checker, call->arguments[1]);
  Type *destination_element =
      destination && (destination->kind == TYPE_POINTER ||
                      destination->kind == TYPE_ARRAY)
          ? destination->base_type
          : NULL;
  Type *source_element =
      source && (source->kind == TYPE_POINTER || source->kind == TYPE_ARRAY)
          ? source->base_type
          : NULL;
  int scalar_element =
      destination_element &&
      (destination_element->kind == TYPE_INT8 ||
       destination_element->kind == TYPE_INT16 ||
       destination_element->kind == TYPE_INT32 ||
       destination_element->kind == TYPE_INT64 ||
       destination_element->kind == TYPE_UINT8 ||
       destination_element->kind == TYPE_UINT16 ||
       destination_element->kind == TYPE_UINT32 ||
       destination_element->kind == TYPE_UINT64 ||
       destination_element->kind == TYPE_BOOL ||
       destination_element->kind == TYPE_FLOAT32 ||
       destination_element->kind == TYPE_FLOAT64 ||
       destination_element->kind == TYPE_FLOAT16 ||
       destination_element->kind == TYPE_BFLOAT16);
  if (!destination_element || !source_element ||
      !scalar_element ||
      destination_element->kind != source_element->kind ||
      destination_element->size != source_element->size ||
      destination_element->size == 0 || destination_element->size > 8) {
    type_checker_set_error_at_location(
        checker, expression->location,
        "async_copy_workgroup requires matching scalar source and destination element types");
    return NULL;
  }
  long long count = 0;
  if (!type_checker_comptime_integer(checker, call->arguments[2], &count) ||
      count <= 0 || count > 4096 ||
      (unsigned long long)count > 65536ull / destination_element->size) {
    type_checker_set_error_at_location(
        checker, call->arguments[2]->location,
        "async_copy_workgroup element count must be a compile-time value producing 1..65536 bytes");
    return NULL;
  }
  uint32_t element_count = (uint32_t)count;
  size_t copy_bytes = destination_element->size * (size_t)element_count;
  if ((copy_bytes & 3u) != 0) {
    type_checker_set_error_at_location(
        checker, call->arguments[2]->location,
        "async_copy_workgroup byte span must be a multiple of four");
    return NULL;
  }

  for (size_t i = 3; i < call->argument_count; i++) {
    const char *option = call->argument_names ? call->argument_names[i] : NULL;
    const char *value = type_checker_tensor_option_identifier(call->arguments[i]);
    if (!option ||
        (strcmp(option, "cache") != 0 &&
         strcmp(option, "transaction") != 0)) {
      type_checker_set_error_at_location(
          checker, call->arguments[i]->location,
          "async_copy_workgroup accepts only named cache and transaction options");
      return NULL;
    }
    for (size_t prior = 3; prior < i; prior++) {
      if (call->argument_names[prior] &&
          !strcmp(call->argument_names[prior], option)) {
        type_checker_set_error_at_location(
            checker, call->arguments[i]->location,
            "Duplicate async_copy_workgroup option '%s'", option);
        return NULL;
      }
    }
    if (!strcmp(option, "cache") && value && !strcmp(value, "all")) {
      call->async_copy_cache = MTLC_ASYNC_CACHE_ALL;
    } else if (!strcmp(option, "cache") && value &&
               !strcmp(value, "global")) {
      call->async_copy_cache = MTLC_ASYNC_CACHE_GLOBAL;
    } else if (!strcmp(option, "transaction")) {
      long long transaction = 0;
      if (!type_checker_comptime_integer(checker, call->arguments[i],
                                         &transaction) ||
          (transaction != 4 && transaction != 8 && transaction != 16)) {
        type_checker_set_error_at_location(
            checker, call->arguments[i]->location,
            "async copy transaction must be 4, 8, or 16 bytes");
        return NULL;
      }
      call->async_copy_transaction_bytes = (uint32_t)transaction;
    } else {
      type_checker_set_error_at_location(
          checker, call->arguments[i]->location,
          "async copy cache must be all or global");
      return NULL;
    }
  }
  if (copy_bytes % call->async_copy_transaction_bytes != 0) {
    type_checker_set_error_at_location(
        checker, expression->location,
        "async copy byte span must be divisible by its transaction size");
    return NULL;
  }
  if (call->async_copy_cache == MTLC_ASYNC_CACHE_GLOBAL &&
      call->async_copy_transaction_bytes != 16) {
    type_checker_set_error_at_location(
        checker, expression->location,
        "global-only async copy caching requires 16-byte transactions");
    return NULL;
  }
  call->async_copy_element_count = element_count;
  return checker->builtin_void;
}

int type_checker_comptime_integer(TypeChecker *checker, ASTNode *node,
                                  long long *out_value) {
  ComptimeValue value = comptime_none();
  if (!node || !type_checker_eval_comptime(checker, node, &value) ||
      value.kind != COMPTIME_INT) {
    return 0;
  }
  *out_value = value.as.int_value;
  return 1;
}

int type_checker_tensor_option_u32(TypeChecker *checker, ASTNode *node,
                                   const char *name, uint32_t maximum,
                                   uint32_t *out_value) {
  ComptimeValue value = comptime_none();
  if (!node || !type_checker_eval_comptime(checker, node, &value) ||
      value.kind != COMPTIME_INT || value.as.int_value <= 0 ||
      (unsigned long long)value.as.int_value > maximum) {
    type_checker_set_error_at_location(
        checker, node ? node->location : (SourceLocation){0},
        "Tensor option '%s' must be a compile-time integer in [1, %u]", name,
        (unsigned)maximum);
    return 0;
  }
  *out_value = (uint32_t)value.as.int_value;
  return 1;
}

static int type_checker_tensor_option_bool(TypeChecker *checker, ASTNode *node,
                                           const char *name,
                                           uint8_t *out_value) {
  const char *identifier = type_checker_tensor_option_identifier(node);
  if (identifier && (strcmp(identifier, "true") == 0 ||
                     strcmp(identifier, "false") == 0)) {
    *out_value = strcmp(identifier, "true") == 0;
    return 1;
  }
  NumberLiteral *literal =
      node && node->type == AST_NUMBER_LITERAL
          ? (NumberLiteral *)node->data
          : NULL;
  if (literal && !literal->is_float &&
      (literal->int_value == 0 || literal->int_value == 1)) {
    *out_value = (uint8_t)literal->int_value;
    return 1;
  }
  type_checker_set_error_at_location(
      checker, node ? node->location : (SourceLocation){0},
      "Tensor option '%s' must be true or false", name);
  return 0;
}

MtlcTensorElement type_checker_tensor_element_name(const char *name) {
  if (!name) return MTLC_TENSOR_ELEMENT_INVALID;
  if (!strcmp(name, "f16") || !strcmp(name, "float16"))
    return MTLC_TENSOR_ELEMENT_FLOAT16;
  if (!strcmp(name, "bf16") || !strcmp(name, "bfloat16"))
    return MTLC_TENSOR_ELEMENT_BFLOAT16;
  if (!strcmp(name, "tf32")) return MTLC_TENSOR_ELEMENT_TFLOAT32;
  if (!strcmp(name, "f32") || !strcmp(name, "float32"))
    return MTLC_TENSOR_ELEMENT_FLOAT32;
  if (!strcmp(name, "f64") || !strcmp(name, "float64"))
    return MTLC_TENSOR_ELEMENT_FLOAT64;
  if (!strcmp(name, "e4m3") || !strcmp(name, "fp8_e4m3"))
    return MTLC_TENSOR_ELEMENT_FLOAT8_E4M3;
  if (!strcmp(name, "e5m2") || !strcmp(name, "fp8_e5m2"))
    return MTLC_TENSOR_ELEMENT_FLOAT8_E5M2;
  if (!strcmp(name, "e2m3") || !strcmp(name, "fp6_e2m3"))
    return MTLC_TENSOR_ELEMENT_FLOAT6_E2M3;
  if (!strcmp(name, "e3m2") || !strcmp(name, "fp6_e3m2"))
    return MTLC_TENSOR_ELEMENT_FLOAT6_E3M2;
  if (!strcmp(name, "e2m1") || !strcmp(name, "fp4_e2m1"))
    return MTLC_TENSOR_ELEMENT_FLOAT4_E2M1;
  if (!strcmp(name, "ue8m0")) return MTLC_TENSOR_ELEMENT_SCALE_UE8M0;
  if (!strcmp(name, "ue4m3")) return MTLC_TENSOR_ELEMENT_SCALE_UE4M3;
  if (!strcmp(name, "i8") || !strcmp(name, "int8"))
    return MTLC_TENSOR_ELEMENT_INT8;
  if (!strcmp(name, "u8") || !strcmp(name, "uint8"))
    return MTLC_TENSOR_ELEMENT_UINT8;
  if (!strcmp(name, "i4") || !strcmp(name, "int4"))
    return MTLC_TENSOR_ELEMENT_INT4;
  if (!strcmp(name, "u4") || !strcmp(name, "uint4"))
    return MTLC_TENSOR_ELEMENT_UINT4;
  if (!strcmp(name, "b1") || !strcmp(name, "bit1"))
    return MTLC_TENSOR_ELEMENT_BIT1;
  if (!strcmp(name, "i32") || !strcmp(name, "int32"))
    return MTLC_TENSOR_ELEMENT_INT32;
  return MTLC_TENSOR_ELEMENT_INVALID;
}

MtlcTensorLayout type_checker_tensor_layout_name(const char *name) {
  if (name && (!strcmp(name, "row") || !strcmp(name, "row_major")))
    return MTLC_TENSOR_LAYOUT_ROW_MAJOR;
  if (name && (!strcmp(name, "col") || !strcmp(name, "column_major")))
    return MTLC_TENSOR_LAYOUT_COLUMN_MAJOR;
  return MTLC_TENSOR_LAYOUT_INVALID;
}

static TypeKind type_checker_tensor_storage_kind(MtlcTensorElement element) {
  switch (element) {
  case MTLC_TENSOR_ELEMENT_FLOAT16:
  case MTLC_TENSOR_ELEMENT_BFLOAT16:
    return TYPE_UINT16;
  case MTLC_TENSOR_ELEMENT_TFLOAT32:
  case MTLC_TENSOR_ELEMENT_FLOAT32:
    return TYPE_FLOAT32;
  case MTLC_TENSOR_ELEMENT_FLOAT64:
    return TYPE_FLOAT64;
  case MTLC_TENSOR_ELEMENT_INT8:
    return TYPE_INT8;
  case MTLC_TENSOR_ELEMENT_INT32:
    return TYPE_INT32;
  default:
    return TYPE_UINT8;
  }
}

int type_checker_tensor_pointer_matches(Type *type,
                                        MtlcTensorElement element) {
  return type && type->kind == TYPE_POINTER && type->base_type &&
         type->base_type->kind == type_checker_tensor_storage_kind(element);
}

int type_checker_tensor_view_matches(Type *type, MtlcTensorElement element) {
  TypeKind kind;
  if (!type || type->kind != TYPE_SLICE || !type->view_extents[0] ||
      type->view_rank != 2 || type_checker_is_tile(type) || !type->base_type)
    return 0;
  kind = type->base_type->kind;
  if (kind == type_checker_tensor_storage_kind(element))
    return 1;
  return (element == MTLC_TENSOR_ELEMENT_FLOAT16 && kind == TYPE_FLOAT16) ||
         (element == MTLC_TENSOR_ELEMENT_BFLOAT16 && kind == TYPE_BFLOAT16);
}

static int type_checker_tensor_dimension_option(const char *option,
                                                const char *prefix,
                                                unsigned *dimension) {
  size_t prefix_length;
  if (!option || !prefix || !dimension) return 0;
  prefix_length = strlen(prefix);
  if (strncmp(option, prefix, prefix_length) != 0 ||
      option[prefix_length] < '0' || option[prefix_length] > '4' ||
      option[prefix_length + 1] != '\0')
    return 0;
  *dimension = (unsigned)(option[prefix_length] - '0');
  return 1;
}

static int type_checker_tensor_option_u64(TypeChecker *checker, ASTNode *node,
                                          const char *name,
                                          uint64_t *out_value) {
  NumberLiteral *literal =
      node && node->type == AST_NUMBER_LITERAL
          ? (NumberLiteral *)node->data
          : NULL;
  if (!literal || literal->is_float || literal->int_value <= 0) {
    type_checker_set_error_at_location(
        checker, node ? node->location : (SourceLocation){0},
        "Tensor option '%s' must be a positive compile-time integer", name);
    return 0;
  }
  *out_value = (uint64_t)literal->int_value;
  return 1;
}

static Type *type_checker_tensor_transfer_builtin(TypeChecker *checker,
                                                  ASTNode *expression,
                                                  CallExpression *call,
                                                  int *handled) {
  MtlcTensorTransferDesc desc = {0};
  int have_rank = 0, have_element = 0, have_direction = 0;
  int have_extent[MTLC_TENSOR_MAX_RANK] = {0};
  int have_stride[MTLC_TENSOR_MAX_RANK] = {0};
  int have_tile[MTLC_TENSOR_MAX_RANK] = {0};
  int have_element_stride[MTLC_TENSOR_MAX_RANK] = {0};
  size_t coordinate_arguments[MTLC_TENSOR_MAX_RANK];
  size_t view_argument = SIZE_MAX;
  *handled = 0;
  if (!call || !call->function_name || call->object ||
      strcmp(call->function_name, "tensor_transfer_workgroup") != 0)
    return NULL;
  *handled = 1;
  for (size_t dimension = 0; dimension < MTLC_TENSOR_MAX_RANK; dimension++)
    coordinate_arguments[dimension] = SIZE_MAX;
  FunctionDeclaration *owner =
      checker->current_function_decl &&
              checker->current_function_decl->type == AST_FUNCTION_DECLARATION
          ? (FunctionDeclaration *)checker->current_function_decl->data
          : NULL;
  if (!owner || !owner->is_kernel) {
    type_checker_set_error_at_location(
        checker, expression->location,
        "Tensor transfers are only legal directly inside a GPU kernel");
    return NULL;
  }
  if (call->argument_count < 2 ||
      (call->argument_names &&
       (call->argument_names[0] || call->argument_names[1]))) {
    type_checker_set_error_at_location(
        checker, expression->location,
        "tensor_transfer_workgroup expects positional destination and source pointers followed by named geometry");
    return NULL;
  }
  desc.direction = MTLC_TENSOR_TRANSFER_GLOBAL_TO_WORKGROUP;
  desc.packing = MTLC_TENSOR_PACKING_LOGICAL;
  desc.bounds = MTLC_TENSOR_BOUNDS_ZERO;
  desc.scope = MTLC_MEMORY_SCOPE_WORKGROUP;
  for (size_t i = 2; i < call->argument_count; i++) {
    const char *option = call->argument_names ? call->argument_names[i] : NULL;
    const char *identifier =
        type_checker_tensor_option_identifier(call->arguments[i]);
    unsigned dimension = 0;
    if (!option) {
      type_checker_set_error_at_location(
          checker, call->arguments[i]->location,
          "Tensor transfer geometry and coordinates must be named");
      return NULL;
    }
    for (size_t prior = 2; prior < i; prior++) {
      if (call->argument_names[prior] &&
          !strcmp(call->argument_names[prior], option)) {
        type_checker_set_error_at_location(
            checker, call->arguments[i]->location,
            "Duplicate tensor transfer option '%s'", option);
        return NULL;
      }
    }
    if (!strcmp(option, "rank")) {
      uint32_t rank = 0;
      if (!type_checker_tensor_option_u32(checker, call->arguments[i], option,
                                          MTLC_TENSOR_MAX_RANK, &rank))
        return NULL;
      desc.rank = (uint8_t)rank;
      have_rank = 1;
    } else if (!strcmp(option, "element")) {
      desc.element = type_checker_tensor_element_name(identifier);
      if (desc.element == MTLC_TENSOR_ELEMENT_INVALID) {
        type_checker_set_error_at_location(
            checker, call->arguments[i]->location,
            "Unknown tensor transfer element format");
        return NULL;
      }
      have_element = 1;
    } else if (!strcmp(option, "direction")) {
      if (identifier &&
          (!strcmp(identifier, "load") ||
           !strcmp(identifier, "global_to_workgroup"))) {
        desc.direction = MTLC_TENSOR_TRANSFER_GLOBAL_TO_WORKGROUP;
      } else if (identifier &&
                 (!strcmp(identifier, "store") ||
                  !strcmp(identifier, "workgroup_to_global"))) {
        desc.direction = MTLC_TENSOR_TRANSFER_WORKGROUP_TO_GLOBAL;
      } else {
        type_checker_set_error_at_location(
            checker, call->arguments[i]->location,
            "Tensor transfer direction must be load/global_to_workgroup or store/workgroup_to_global");
        return NULL;
      }
      have_direction = 1;
    } else if (!strcmp(option, "bounds")) {
      if (!identifier || strcmp(identifier, "zero")) {
        type_checker_set_error_at_location(
            checker, call->arguments[i]->location,
            "Tensor transfer bounds mode must be zero");
        return NULL;
      }
    } else if (!strcmp(option, "view")) {
      view_argument = i;
    } else if (type_checker_tensor_dimension_option(option, "extent",
                                                    &dimension)) {
      if (!type_checker_tensor_option_u64(checker, call->arguments[i], option,
                                          &desc.global_extent[dimension]))
        return NULL;
      have_extent[dimension] = 1;
    } else if (type_checker_tensor_dimension_option(option, "stride",
                                                    &dimension)) {
      if (!type_checker_tensor_option_u64(
              checker, call->arguments[i], option,
              &desc.global_stride_bytes[dimension]))
        return NULL;
      have_stride[dimension] = 1;
    } else if (type_checker_tensor_dimension_option(option, "tile",
                                                    &dimension)) {
      if (!type_checker_tensor_option_u32(
              checker, call->arguments[i], option, UINT32_MAX,
              &desc.tile_extent[dimension]))
        return NULL;
      have_tile[dimension] = 1;
    } else if (type_checker_tensor_dimension_option(option, "element_stride",
                                                    &dimension)) {
      if (!type_checker_tensor_option_u32(
              checker, call->arguments[i], option, UINT32_MAX,
              &desc.element_stride[dimension]))
        return NULL;
      have_element_stride[dimension] = 1;
    } else if (type_checker_tensor_dimension_option(option, "coordinate",
                                                    &dimension)) {
      coordinate_arguments[dimension] = i;
    } else {
      type_checker_set_error_at_location(
          checker, call->arguments[i]->location,
          "Unknown tensor transfer option '%s'", option);
      return NULL;
    }
  }
  if (!have_rank || !have_element) {
    type_checker_set_error_at_location(
        checker, expression->location,
        "Tensor transfer requires rank and element options");
    return NULL;
  }
  (void)have_direction;
  for (size_t dimension = 0; dimension < MTLC_TENSOR_MAX_RANK; dimension++) {
    if (dimension < desc.rank) {
      if (!have_extent[dimension] || !have_stride[dimension] ||
          !have_tile[dimension] || coordinate_arguments[dimension] == SIZE_MAX) {
        type_checker_set_error_at_location(
            checker, expression->location,
            "Tensor transfer rank %u requires extent%u, stride%u, tile%u, and coordinate%u",
            (unsigned)desc.rank, (unsigned)dimension, (unsigned)dimension,
            (unsigned)dimension, (unsigned)dimension);
        return NULL;
      }
      if (!have_element_stride[dimension])
        desc.element_stride[dimension] = 1;
      Type *coordinate = type_checker_infer_type(
          checker, call->arguments[coordinate_arguments[dimension]]);
      if (coordinate != checker->builtin_int32) {
        type_checker_set_error_at_location(
            checker, call->arguments[coordinate_arguments[dimension]]->location,
            "Tensor transfer coordinate%u must have int32 type",
            (unsigned)dimension);
        return NULL;
      }
    } else if (have_extent[dimension] || have_stride[dimension] ||
               have_tile[dimension] || have_element_stride[dimension] ||
               coordinate_arguments[dimension] != SIZE_MAX) {
      type_checker_set_error_at_location(
          checker, expression->location,
          "Tensor transfer option for dimension %u exceeds rank %u",
          (unsigned)dimension, (unsigned)desc.rank);
      return NULL;
    }
  }
  Type *destination =
      type_checker_infer_type(checker, call->arguments[0]);
  Type *source = type_checker_infer_type(checker, call->arguments[1]);
  if (!type_checker_tensor_pointer_matches(destination, desc.element) ||
      !type_checker_tensor_pointer_matches(source, desc.element)) {
    type_checker_set_error_at_location(
        checker, expression->location,
        "Tensor transfer source and destination pointer storage must match the element format");
    return NULL;
  }
  if (view_argument != SIZE_MAX) {
    Type *view = type_checker_infer_type(checker,
                                         call->arguments[view_argument]);
    if (!view || view->kind != TYPE_POINTER || !view->base_type ||
        view->base_type->kind != TYPE_UINT8) {
      type_checker_set_error_at_location(
          checker, call->arguments[view_argument]->location,
          "Tensor transfer view must be a uint8* provider handle");
      return NULL;
    }
  }
  if (!mtlc_tensor_transfer_desc_is_valid(&desc)) {
    type_checker_set_error_at_location(
        checker, expression->location,
        "Invalid tensor transfer descriptor (check byte strides, tile volume, and unused dimensions)");
    return NULL;
  }
  call->is_tensor_transfer = 1;
  call->tensor_transfer_desc = desc;
  call->tensor_transfer_view_argument = view_argument;
  memcpy(call->tensor_transfer_coordinate_arguments, coordinate_arguments,
         sizeof(coordinate_arguments));
  return checker->builtin_void;
}

static int type_checker_tensor_unsigned_scalar(const Type *type) {
  if (!type) return 0;
  return type->kind == TYPE_UINT8 || type->kind == TYPE_UINT16 ||
         type->kind == TYPE_UINT32 || type->kind == TYPE_UINT64;
}

typedef struct {
  int m;
  int n;
  int k;
  int a;
  int b;
  int accumulator;
  int result;
  int shape;
  int stride[4];
} TensorHave;

static int type_checker_tensor_scope_option(TypeChecker *checker,
                                      CallExpression *call, size_t i,
                                      MtlcTensorMmaDesc *desc,
                                      const char *option,
                                      const char *identifier, ASTNode *value) {
  if (!strcmp(option, "scope")) {
    if (identifier && !strcmp(identifier, "subgroup"))
      desc->scope = MTLC_MEMORY_SCOPE_SUBGROUP;
    else if (identifier && !strcmp(identifier, "workgroup"))
      desc->scope = MTLC_MEMORY_SCOPE_WORKGROUP;
    else {
      type_checker_set_error_at_location(checker, value->location,
                                         "Tensor scope must be subgroup or workgroup");
      return 0;
    }
  } else if (!strcmp(option, "metadata")) {
    call->tensor_metadata_argument = i;
  } else if (!strcmp(option, "a_scale")) {
    call->tensor_a_scale_argument = i;
  } else if (!strcmp(option, "b_scale")) {
    call->tensor_b_scale_argument = i;
  } else if (!strcmp(option, "c_scale")) {
    call->tensor_c_scale_argument = i;
  } else {
    type_checker_set_error_at_location(checker, value->location,
                                       "Unknown tensor option '%s'", option);
    return 0;
  }
  return 1;
}

static int type_checker_tensor_layout_option(TypeChecker *checker,
                                      CallExpression *call, size_t i,
                                      MtlcTensorMmaDesc *desc,
                                      const char *option,
                                      const char *identifier, ASTNode *value) {
  if (!strcmp(option, "a_packing") ||
             !strcmp(option, "b_packing")) {
    MtlcTensorPacking packing;
    if (identifier && (!strcmp(identifier, "logical") ||
                       !strcmp(identifier, "unpacked")))
      packing = MTLC_TENSOR_PACKING_LOGICAL;
    else if (identifier && (!strcmp(identifier, "packed") ||
                            !strcmp(identifier, "dense_subbyte")))
      packing = MTLC_TENSOR_PACKING_DENSE_SUBBYTE;
    else if (identifier && !strcmp(identifier, "halves"))
      packing = MTLC_TENSOR_PACKING_HALVES;
    else {
      type_checker_set_error_at_location(
          checker, value->location,
          "Tensor packing must be logical, dense_subbyte or halves");
      return 0;
    }
    if (option[0] == 'a') desc->a_packing = packing;
    else desc->b_packing = packing;
  } else if (!strcmp(option, "ldsa") || !strcmp(option, "ldsb") ||
             !strcmp(option, "a_scale_ld") ||
             !strcmp(option, "b_scale_ld")) {
    uint32_t dimension = 0;
    if (!type_checker_tensor_option_u32(checker, value, option, UINT32_MAX,
                                        &dimension))
      return 0;
    if (option[0] == 'a' || option[3] == 'a')
      desc->a_scale_leading_dimension = dimension;
    else
      desc->b_scale_leading_dimension = dimension;
  } else if (!strcmp(option, "a_swizzle") ||
             !strcmp(option, "b_swizzle")) {
    uint32_t swizzle = 0;
    if (!type_checker_tensor_option_u32(checker, value, option, 128,
                                        &swizzle))
      return 0;
    if (swizzle != 32 && swizzle != 64 && swizzle != 128) {
      type_checker_set_error_at_location(
          checker, value->location,
          "Tensor option '%s' must be 32, 64 or 128 (bytes)", option);
      return 0;
    }
    if (option[0] == 'a') desc->a_swizzle = (uint8_t)swizzle;
    else desc->b_swizzle = (uint8_t)swizzle;
  } else if (!strcmp(option, "a_zero_point") ||
             !strcmp(option, "b_zero_point")) {
    uint32_t zero_point = 0;
    if (!type_checker_tensor_option_u32(checker, value, option, 255,
                                        &zero_point))
      return 0;
    if (option[0] == 'a') desc->a_zero_point = (uint8_t)zero_point;
    else desc->b_zero_point = (uint8_t)zero_point;
  } else if (!strcmp(option, "transpose_a") ||
             !strcmp(option, "transpose_b")) {
    uint8_t transpose = 0;
    if (!type_checker_tensor_option_bool(checker, value, option, &transpose))
      return 0;
    if (option[10] == 'a') desc->transpose_a = transpose;
    else desc->transpose_b = transpose;
  } else {
    return type_checker_tensor_scope_option(checker, call, i, desc, option,
                                            identifier, value);
  }
  return 1;
}

static int type_checker_tensor_scale_option(TypeChecker *checker,
                                      CallExpression *call, size_t i,
                                      MtlcTensorMmaDesc *desc,
                                      const char *option,
                                      const char *identifier, ASTNode *value) {
  if (!strcmp(option, "a_scale_mode") ||
             !strcmp(option, "b_scale_mode")) {
    MtlcTensorScaleMode mode = MTLC_TENSOR_SCALE_NONE;
    if (identifier && !strcmp(identifier, "none"))
      mode = MTLC_TENSOR_SCALE_NONE;
    else if (identifier && !strcmp(identifier, "per_tensor"))
      mode = MTLC_TENSOR_SCALE_PER_TENSOR;
    else if (identifier && !strcmp(identifier, "block16"))
      mode = MTLC_TENSOR_SCALE_BLOCK_16;
    else if (identifier && !strcmp(identifier, "block32"))
      mode = MTLC_TENSOR_SCALE_BLOCK_32;
    else {
      type_checker_set_error_at_location(checker, value->location,
                                         "Unknown tensor scale mode");
      return 0;
    }
    if (option[0] == 'a') desc->a_scale_mode = mode;
    else desc->b_scale_mode = mode;
  } else if (!strcmp(option, "c_scale_mode")) {
    if (identifier && !strcmp(identifier, "none"))
      desc->c_scale_mode = MTLC_TENSOR_SCALE_NONE;
    else if (identifier && !strcmp(identifier, "per_row"))
      desc->c_scale_mode = MTLC_TENSOR_SCALE_PER_ROW;
    else {
      type_checker_set_error_at_location(
          checker, value->location,
          "Tensor C scale mode must be none or per_row");
      return 0;
    }
  } else if (!strcmp(option, "a_scale_type") ||
             !strcmp(option, "b_scale_type")) {
    MtlcTensorElement element = type_checker_tensor_element_name(identifier);
    if (element != MTLC_TENSOR_ELEMENT_SCALE_UE8M0 &&
        element != MTLC_TENSOR_ELEMENT_SCALE_UE4M3 &&
        element != MTLC_TENSOR_ELEMENT_FLOAT32 &&
        element != MTLC_TENSOR_ELEMENT_FLOAT16) {
      type_checker_set_error_at_location(
          checker, value->location,
          "Tensor scale type must be ue8m0, ue4m3, f32 or f16");
      return 0;
    }
    if (option[0] == 'a') desc->a_scale_element = element;
    else desc->b_scale_element = element;
  } else if (!strcmp(option, "a_scale_values") ||
             !strcmp(option, "b_scale_values")) {
    MtlcTensorElement element = type_checker_tensor_element_name(identifier);
    if (element != MTLC_TENSOR_ELEMENT_FLOAT16 &&
        element != MTLC_TENSOR_ELEMENT_BFLOAT16) {
      type_checker_set_error_at_location(
          checker, value->location,
          "Tensor scale values must be f16 or bf16 (exact values of that "
          "format, stored as the scale type)");
      return 0;
    }
    if (option[0] == 'a') desc->a_scale_values = element;
    else desc->b_scale_values = element;
  } else {
    return type_checker_tensor_layout_option(checker, call, i, desc, option,
                                             identifier, value);
  }
  return 1;
}

static int type_checker_tensor_mode_option(TypeChecker *checker,
                                      CallExpression *call, size_t i,
                                      MtlcTensorMmaDesc *desc,
                                      const char *option,
                                      const char *identifier, ASTNode *value) {
  if (!strcmp(option, "math")) {
    if (identifier && !strcmp(identifier, "multiply_add"))
      desc->math_mode = MTLC_TENSOR_MATH_MULTIPLY_ADD;
    else if (identifier && !strcmp(identifier, "xor_popcount"))
      desc->math_mode = MTLC_TENSOR_MATH_XOR_POPCOUNT;
    else if (identifier && !strcmp(identifier, "and_popcount"))
      desc->math_mode = MTLC_TENSOR_MATH_AND_POPCOUNT;
    else {
      type_checker_set_error_at_location(checker, value->location,
                                         "Unknown tensor math mode");
      return 0;
    }
  } else if (!strcmp(option, "sparsity")) {
    if (identifier && !strcmp(identifier, "dense"))
      desc->sparsity = MTLC_TENSOR_SPARSITY_DENSE;
    else if (identifier && !strcmp(identifier, "structured_1_to_2"))
      desc->sparsity = MTLC_TENSOR_SPARSITY_STRUCTURED_1_TO_2;
    else if (identifier && !strcmp(identifier, "structured_2_to_4"))
      desc->sparsity = MTLC_TENSOR_SPARSITY_STRUCTURED_2_TO_4;
    else if (identifier && !strcmp(identifier, "structured_4_to_8"))
      desc->sparsity = MTLC_TENSOR_SPARSITY_STRUCTURED_4_TO_8;
    else {
      type_checker_set_error_at_location(checker, value->location,
                                         "Unknown tensor sparsity mode");
      return 0;
    }
  } else if (!strcmp(option, "rounding")) {
    if (identifier && !strcmp(identifier, "default"))
      desc->rounding = MTLC_TENSOR_ROUND_DEFAULT;
    else if (identifier && !strcmp(identifier, "nearest_even"))
      desc->rounding = MTLC_TENSOR_ROUND_NEAREST_EVEN;
    else if (identifier && !strcmp(identifier, "toward_zero"))
      desc->rounding = MTLC_TENSOR_ROUND_TOWARD_ZERO;
    else if (identifier && !strcmp(identifier, "down"))
      desc->rounding = MTLC_TENSOR_ROUND_DOWN;
    else if (identifier && !strcmp(identifier, "up"))
      desc->rounding = MTLC_TENSOR_ROUND_UP;
    else {
      type_checker_set_error_at_location(checker, value->location,
                                         "Unknown tensor rounding mode");
      return 0;
    }
  } else if (!strcmp(option, "overflow")) {
    if (identifier && !strcmp(identifier, "wrap"))
      desc->overflow = MTLC_TENSOR_OVERFLOW_WRAP;
    else if (identifier && !strcmp(identifier, "saturate_finite"))
      desc->overflow = MTLC_TENSOR_OVERFLOW_SATURATE_FINITE;
    else {
      type_checker_set_error_at_location(checker, value->location,
                                         "Unknown tensor overflow mode");
      return 0;
    }
  } else {
    return type_checker_tensor_scale_option(checker, call, i, desc, option,
                                            identifier, value);
  }
  return 1;
}

static int type_checker_tensor_type_option(TypeChecker *checker,
                                      CallExpression *call, size_t i,
                                      MtlcTensorMmaDesc *desc,
                                      TensorHave *have, const char *option,
                                      const char *identifier, ASTNode *value) {
  if (!strcmp(option, "input_type") ||
             !strcmp(option, "a_type") || !strcmp(option, "b_type") ||
             !strcmp(option, "output_type") ||
             !strcmp(option, "accumulator_type") ||
             !strcmp(option, "result_type")) {
    MtlcTensorElement element = type_checker_tensor_element_name(identifier);
    if (element == MTLC_TENSOR_ELEMENT_INVALID) {
      type_checker_set_error_at_location(checker, value->location,
                                         "Unknown tensor element format");
      return 0;
    }
    if (!strcmp(option, "input_type")) {
      desc->a_element = desc->b_element = element;
      have->a = have->b = 1;
    } else if (!strcmp(option, "a_type")) {
      desc->a_element = element;
      have->a = 1;
    } else if (!strcmp(option, "b_type")) {
      desc->b_element = element;
      have->b = 1;
    } else if (!strcmp(option, "output_type")) {
      desc->accumulator_element = desc->result_element = element;
      have->accumulator = have->result = 1;
    } else if (!strcmp(option, "accumulator_type")) {
      desc->accumulator_element = element;
      have->accumulator = 1;
    } else {
      desc->result_element = element;
      have->result = 1;
    }
  } else if (!strcmp(option, "a_layout") ||
             !strcmp(option, "b_layout") ||
             !strcmp(option, "c_layout") ||
             !strcmp(option, "d_layout")) {
    MtlcTensorLayout layout = type_checker_tensor_layout_name(identifier);
    if (layout == MTLC_TENSOR_LAYOUT_INVALID) {
      type_checker_set_error_at_location(checker, value->location,
                                         "Tensor layout must be row or col");
      return 0;
    }
    if (option[0] == 'a') desc->a_layout = layout;
    if (option[0] == 'b') desc->b_layout = layout;
    if (option[0] == 'c') desc->c_layout = layout;
    if (option[0] == 'd') desc->d_layout = layout;
  } else if (!strcmp(option, "lda") || !strcmp(option, "ldb") ||
             !strcmp(option, "ldc") || !strcmp(option, "ldd")) {
    int slot = option[2] - 'a';
    long long constant = 0;
    uint32_t *descriptor_stride =
        slot == 0   ? &desc->a_leading_dimension
        : slot == 1 ? &desc->b_leading_dimension
        : slot == 2 ? &desc->c_leading_dimension
                    : &desc->d_leading_dimension;
    size_t *runtime_argument =
        slot == 0   ? &call->tensor_a_stride_argument
        : slot == 1 ? &call->tensor_b_stride_argument
        : slot == 2 ? &call->tensor_c_stride_argument
                    : &call->tensor_d_stride_argument;
    have->stride[slot] = 1;
    if (type_checker_eval_integer_constant_with_checker(checker, value,
                                                        &constant)) {
      if (constant <= 0 || (unsigned long long)constant > UINT32_MAX) {
        type_checker_set_error_at_location(
            checker, value->location,
            "Tensor option '%s' must be an integer in [1, %u] or a runtime integer expression",
            option, UINT32_MAX);
        return 0;
      }
      *descriptor_stride = (uint32_t)constant;
    } else {
      Type *stride_type = type_checker_infer_type(checker, value);
      if (!stride_type || !type_checker_is_integer_type(stride_type)) {
        type_checker_set_error_at_location(
            checker, value->location,
            "Runtime tensor option '%s' must have integer type", option);
        return 0;
      }
      *descriptor_stride = 0;
      *runtime_argument = i;
    }
  } else {
    return type_checker_tensor_mode_option(checker, call, i, desc, option,
                                           identifier, value);
  }
  return 1;
}

static int type_checker_tensor_option(TypeChecker *checker,
                                      CallExpression *call, size_t i,
                                      size_t positional_count,
                                      MtlcTensorMmaDesc *desc,
                                      TensorHave *have) {
  const char *option = call->argument_names ? call->argument_names[i] : NULL;
  ASTNode *value = call->arguments[i];
  const char *identifier = type_checker_tensor_option_identifier(value);
  if (!option) {
    type_checker_set_error_at_location(
        checker, value->location,
        "Tensor configuration arguments after the positional operands must be named");
    return 0;
  }
  for (size_t prior = positional_count; prior < i; prior++) {
    if (call->argument_names[prior] &&
        strcmp(call->argument_names[prior], option) == 0) {
      type_checker_set_error_at_location(checker, value->location,
                                         "Duplicate tensor option '%s'",
                                         option);
      return 0;
    }
  }
  if (!strcmp(option, "shape")) {
    unsigned m = 0, n = 0, k = 0;
    char tail = 0;
    if (!identifier ||
        sscanf(identifier, "m%un%uk%u%c", &m, &n, &k, &tail) != 3 ||
        m == 0 || n == 0 || k == 0 || m > UINT16_MAX || n > UINT16_MAX ||
        k > UINT16_MAX || have->m || have->n || have->k) {
      type_checker_set_error_at_location(
          checker, value->location,
          "Tensor shape must be an identifier like m16n16k16 and cannot be mixed with m/n/k");
      return 0;
    }
    desc->m = (uint16_t)m;
    desc->n = (uint16_t)n;
    desc->k = (uint16_t)k;
    have->m = have->n = have->k = have->shape = 1;
  } else if (!strcmp(option, "m") || !strcmp(option, "n") ||
             !strcmp(option, "k")) {
    uint32_t dimension = 0;
    if (have->shape ||
        !type_checker_tensor_option_u32(checker, value, option, UINT16_MAX,
                                        &dimension)) {
      if (have->shape)
        type_checker_set_error_at_location(
            checker, value->location,
            "Tensor shape cannot be mixed with explicit m/n/k options");
      return 0;
    }
    if (!strcmp(option, "m")) desc->m = (uint16_t)dimension, have->m = 1;
    if (!strcmp(option, "n")) desc->n = (uint16_t)dimension, have->n = 1;
    if (!strcmp(option, "k")) desc->k = (uint16_t)dimension, have->k = 1;
  } else {
    return type_checker_tensor_type_option(checker, call, i, desc, have,
                                           option, identifier, value);
  }
  return 1;
}

static int type_checker_tensor_required(TypeChecker *checker,
                                        ASTNode *expression,
                                        const char *operation,
                                        int is_matmul,
                                        const TensorHave *have) {
  if (!have->m || !have->n || !have->k || !have->a || !have->b ||
      !have->accumulator || !have->result) {
    type_checker_set_error_at_location(
        checker, expression->location,
        "%s requires shape (or m/n/k), input types, and accumulator/result types",
        operation);
    return 0;
  }
  if (is_matmul &&
      (!have->stride[0] || !have->stride[1] || !have->stride[2] ||
       !have->stride[3])) {
    type_checker_set_error_at_location(
        checker, expression->location,
        "tensor_matmul requires explicit lda, ldb, ldc, and ldd for whole matrices");
    return 0;
  }
  return 1;
}

static Type *type_checker_tensor_mma_builtin(TypeChecker *checker,
                                             ASTNode *expression,
                                             CallExpression *call,
                                             int *handled) {
  MtlcTensorMmaDesc desc = {0};
  TensorHave have = {0};
  *handled = 0;
  if (!call || !call->function_name || call->object) {
    return NULL;
  }
  int is_matmul = strcmp(call->function_name, "tensor_matmul") == 0;
  if (!is_matmul && strcmp(call->function_name, "tensor_mma") != 0)
    return NULL;
  const char *operation = is_matmul ? "tensor_matmul" : "tensor_mma";
  size_t positional_count = is_matmul ? 9u : 4u;
  *handled = 1;
  FunctionDeclaration *owner =
      checker->current_function_decl &&
              checker->current_function_decl->type == AST_FUNCTION_DECLARATION
          ? (FunctionDeclaration *)checker->current_function_decl->data
          : NULL;
  if (!owner || !owner->is_kernel) {
    type_checker_set_error_at_location(
        checker, expression->location,
        "%s is only legal directly inside a GPU kernel", operation);
    return NULL;
  }
  if (call->argument_count <= positional_count) {
    type_checker_set_error_at_location(
        checker, expression->location,
        "%s expects %llu positional operands followed by named compile-time options",
        operation, (unsigned long long)positional_count);
    return NULL;
  }
  for (size_t i = 0; i < positional_count; i++) {
    if (call->argument_names && call->argument_names[i]) {
      type_checker_set_error_at_location(
          checker, call->arguments[i]->location,
          "The first %llu %s operands are positional",
          (unsigned long long)positional_count, operation);
      return NULL;
    }
  }
  desc.math_mode = MTLC_TENSOR_MATH_MULTIPLY_ADD;
  desc.sparsity = MTLC_TENSOR_SPARSITY_DENSE;
  desc.a_layout = MTLC_TENSOR_LAYOUT_ROW_MAJOR;
  desc.b_layout = MTLC_TENSOR_LAYOUT_COLUMN_MAJOR;
  desc.c_layout = MTLC_TENSOR_LAYOUT_ROW_MAJOR;
  desc.d_layout = MTLC_TENSOR_LAYOUT_ROW_MAJOR;
  desc.rounding = MTLC_TENSOR_ROUND_DEFAULT;
  desc.overflow = MTLC_TENSOR_OVERFLOW_WRAP;
  desc.scope = MTLC_MEMORY_SCOPE_SUBGROUP;
  call->tensor_metadata_argument = SIZE_MAX;
  call->tensor_a_scale_argument = SIZE_MAX;
  call->tensor_b_scale_argument = SIZE_MAX;
  call->tensor_c_scale_argument = SIZE_MAX;
  call->tensor_a_stride_argument = SIZE_MAX;
  call->tensor_b_stride_argument = SIZE_MAX;
  call->tensor_c_stride_argument = SIZE_MAX;
  call->tensor_d_stride_argument = SIZE_MAX;

  for (size_t i = positional_count; i < call->argument_count; i++) {
    if (!type_checker_tensor_option(checker, call, i, positional_count, &desc,
                                    &have)) {
      return NULL;
    }
  }
  if (!type_checker_tensor_required(checker, expression, operation,
                                   is_matmul, &have)) {
    return NULL;
  }
  uint32_t a_storage_k = desc.k;
  if (desc.sparsity != MTLC_TENSOR_SPARSITY_DENSE)
    a_storage_k = desc.k / 2u;
  uint32_t a_rows = desc.transpose_a ? a_storage_k : desc.m;
  uint32_t a_columns = desc.transpose_a ? desc.m : a_storage_k;
  uint32_t b_rows = desc.transpose_b ? desc.n : desc.k;
  uint32_t b_columns = desc.transpose_b ? desc.k : desc.n;
  if (!have.stride[0])
    desc.a_leading_dimension =
        desc.a_layout == MTLC_TENSOR_LAYOUT_ROW_MAJOR ? a_columns : a_rows;
  if (!have.stride[1])
    desc.b_leading_dimension =
        desc.b_layout == MTLC_TENSOR_LAYOUT_ROW_MAJOR ? b_columns : b_rows;
  if (!have.stride[2])
    desc.c_leading_dimension =
        desc.c_layout == MTLC_TENSOR_LAYOUT_ROW_MAJOR ? desc.n : desc.m;
  if (!have.stride[3])
    desc.d_leading_dimension =
        desc.d_layout == MTLC_TENSOR_LAYOUT_ROW_MAJOR ? desc.n : desc.m;
  if (!is_matmul && !have.stride[2] && call->argument_count > 3 &&
      type_checker_tensor_c_is_zero_literal(call->arguments[2]) &&
      (call->tensor_d_stride_argument == SIZE_MAX ||
       call->arguments[call->tensor_d_stride_argument]->type ==
           AST_IDENTIFIER)) {
    desc.c_layout = desc.d_layout;
    desc.c_leading_dimension = desc.d_leading_dimension;
    call->tensor_c_stride_argument = call->tensor_d_stride_argument;
  }
  if (!mtlc_tensor_mma_desc_is_valid(&desc)) {
    type_checker_set_error_at_location(checker, expression->location,
                                       "Invalid tensor MMA descriptor");
    return NULL;
  }
  Type *operand_types[4];
  for (size_t i = 0; i < 4; i++) {
    operand_types[i] = type_checker_infer_type(checker, call->arguments[i]);
    if (!operand_types[i]) return NULL;
  }
  if (is_matmul) {
    static const char *control_names[5] = {
        "row origin", "column origin", "problem M", "problem N", "problem K"};
    for (size_t i = 0; i < 5; i++) {
      Type *type = type_checker_infer_type(checker, call->arguments[4 + i]);
      if (!type_checker_tensor_unsigned_scalar(type)) {
        type_checker_set_error_at_location(
            checker, call->arguments[4 + i]->location,
            "tensor_matmul %s must have unsigned integer type",
            control_names[i]);
        return NULL;
      }
    }
  }
  MtlcTensorElement expected_elements[4] = {
      desc.a_element, desc.b_element, desc.accumulator_element,
      desc.result_element};
  const char *operand_names[4] = {"A", "B", "C", "D"};
  if (is_matmul) {
    call->tensor_c_zero = 0;
    call->tensor_tile_mask = 0;
  } else if (!type_checker_tile_mma_operands(checker, expression, call, &desc,
                                             operand_types)) {
    return NULL;
  }
  for (size_t i = 0; i < 4; i++) {
    if ((call->tensor_tile_mask & (1u << i)) ||
        (i == 2 && call->tensor_c_zero)) {
      continue;
    }
    if (i == 1 && call->tensor_tile_mask &&
        type_checker_tensor_view_matches(operand_types[i],
                                         expected_elements[i])) {
      continue;
    }
    if (!type_checker_tensor_pointer_matches(operand_types[i],
                                             expected_elements[i])) {
      type_checker_set_error_at_location(
          checker, call->arguments[i]->location,
          "Tensor operand %s has storage type '%s' incompatible with its element format",
          operand_names[i], operand_types[i]->name ? operand_types[i]->name
                                                   : "unknown");
      return NULL;
    }
  }
  int needs_metadata = desc.sparsity != MTLC_TENSOR_SPARSITY_DENSE;
  int needs_a_scale = desc.a_scale_mode != MTLC_TENSOR_SCALE_NONE;
  int needs_b_scale = desc.b_scale_mode != MTLC_TENSOR_SCALE_NONE;
  if (needs_metadata != (call->tensor_metadata_argument != SIZE_MAX) ||
      needs_a_scale != (call->tensor_a_scale_argument != SIZE_MAX) ||
      needs_b_scale != (call->tensor_b_scale_argument != SIZE_MAX)) {
    type_checker_set_error_at_location(
        checker, expression->location,
        "Tensor metadata/scale operands must exactly match sparsity and scale modes");
    return NULL;
  }
  if (call->tensor_metadata_argument != SIZE_MAX) {
    Type *type = type_checker_infer_type(
        checker, call->arguments[call->tensor_metadata_argument]);
    if (!type_checker_tensor_pointer_matches(
            type, MTLC_TENSOR_ELEMENT_UINT8)) {
      type_checker_set_error_at_location(
          checker, call->arguments[call->tensor_metadata_argument]->location,
          "Tensor metadata operand must be a uint8 pointer");
      return NULL;
    }
  }
  int needs_c_scale = desc.c_scale_mode != MTLC_TENSOR_SCALE_NONE;
  if (needs_c_scale != (call->tensor_c_scale_argument != SIZE_MAX)) {
    type_checker_set_error_at_location(
        checker, expression->location,
        "Tensor c_scale must be given exactly when c_scale_mode is per_row");
    return NULL;
  }
  if (needs_c_scale && is_matmul) {
    type_checker_set_error_at_location(
        checker, expression->location,
        "tensor_matmul has no C row scale; use tensor_mma");
    return NULL;
  }
  if (needs_c_scale && !(call->tensor_tile_mask & 16u)) {
    Type *type = type_checker_infer_type(
        checker, call->arguments[call->tensor_c_scale_argument]);
    if (!type_checker_tensor_pointer_matches(type,
                                             MTLC_TENSOR_ELEMENT_FLOAT32)) {
      type_checker_set_error_at_location(
          checker, call->arguments[call->tensor_c_scale_argument]->location,
          "Tensor C row scale must be a float32 pointer");
      return NULL;
    }
  }
  size_t scale_indices[2] = {call->tensor_a_scale_argument,
                             call->tensor_b_scale_argument};
  MtlcTensorElement scale_elements[2] = {desc.a_scale_element,
                                         desc.b_scale_element};
  const char *scale_names[2] = {"A", "B"};
  for (size_t i = 0; i < 2; i++) {
    if (scale_indices[i] == SIZE_MAX) continue;
    Type *type =
        type_checker_infer_type(checker, call->arguments[scale_indices[i]]);
    if (!type_checker_tensor_pointer_matches(type, scale_elements[i])) {
      type_checker_set_error_at_location(
          checker, call->arguments[scale_indices[i]]->location,
          "Tensor %s scale has storage type '%s' incompatible with its scale format",
          scale_names[i], type && type->name ? type->name : "unknown");
      return NULL;
    }
  }
  size_t stride_indices[4] = {call->tensor_a_stride_argument,
                              call->tensor_b_stride_argument,
                              call->tensor_c_stride_argument,
                              call->tensor_d_stride_argument};
  for (size_t i = 0; i < 4; i++) {
    if (stride_indices[i] == SIZE_MAX) continue;
    Type *type =
        type_checker_infer_type(checker, call->arguments[stride_indices[i]]);
    if (!type || !type_checker_is_integer_type(type)) {
      type_checker_set_error_at_location(
          checker, call->arguments[stride_indices[i]]->location,
          "Runtime tensor leading dimension must have integer type");
      return NULL;
    }
    if (is_matmul && !type_checker_tensor_unsigned_scalar(type)) {
      type_checker_set_error_at_location(
          checker, call->arguments[stride_indices[i]]->location,
          "Runtime tensor_matmul leading dimensions must have unsigned integer type");
      return NULL;
    }
    if (is_matmul && type->kind == TYPE_UINT64) {
      type_checker_set_error_at_location(
          checker, call->arguments[stride_indices[i]]->location,
          "Runtime tensor_matmul leading dimensions must fit the descriptor's uint32 range");
      return NULL;
    }
  }
  call->is_tensor_mma = !is_matmul;
  call->is_tensor_matmul = is_matmul;
  call->tensor_mma_desc = desc;
  return checker->builtin_void;
}

static int type_checker_tensor_scale_rows_option(TypeChecker *checker,
                                                 CallExpression *call,
                                                 size_t i,
                                                 MtlcTensorMmaDesc *desc,
                                                 TensorHave *have) {
  const char *option = call->argument_names ? call->argument_names[i] : NULL;
  ASTNode *value = call->arguments[i];
  const char *identifier = type_checker_tensor_option_identifier(value);
  if (!option) {
    type_checker_set_error_at_location(
        checker, value->location,
        "tensor_scale_rows options after D and the row scales must be named");
    return 0;
  }
  for (size_t prior = 2; prior < i; prior++) {
    if (call->argument_names[prior] &&
        strcmp(call->argument_names[prior], option) == 0) {
      type_checker_set_error_at_location(checker, value->location,
                                         "Duplicate tensor option '%s'",
                                         option);
      return 0;
    }
  }
  if (!strcmp(option, "shape")) {
    unsigned m = 0, n = 0;
    char tail = 0;
    if (!identifier || sscanf(identifier, "m%un%u%c", &m, &n, &tail) != 2 ||
        m == 0 || n == 0 || m > UINT16_MAX || n > UINT16_MAX) {
      type_checker_set_error_at_location(
          checker, value->location,
          "tensor_scale_rows shape must be an identifier like m16n32");
      return 0;
    }
    desc->m = (uint16_t)m;
    desc->n = (uint16_t)n;
    have->shape = 1;
    return 1;
  }
  if (!strcmp(option, "scope")) {
    return type_checker_tensor_scope_option(checker, call, i, desc, option,
                                            identifier, value);
  }
  if (!strcmp(option, "output_type") || !strcmp(option, "accumulator_type") ||
      !strcmp(option, "d_layout") || !strcmp(option, "ldd")) {
    return type_checker_tensor_type_option(checker, call, i, desc, have,
                                           option, identifier, value);
  }
  type_checker_set_error_at_location(
      checker, value->location,
      "tensor_scale_rows takes shape, accumulator_type, d_layout, ldd and "
      "scope; '%s' is none of them",
      option);
  return 0;
}

static int type_checker_tensor_scale_rows_operands(TypeChecker *checker,
                                                   CallExpression *call,
                                                   const MtlcTensorMmaDesc *desc) {
  Type *d_type = type_checker_infer_type(checker, call->arguments[0]);
  Type *scale_type = type_checker_infer_type(checker, call->arguments[1]);
  if (!d_type || !scale_type) return 0;
  if (!type_checker_tensor_pointer_matches(d_type, desc->accumulator_element)) {
    type_checker_set_error_at_location(
        checker, call->arguments[0]->location,
        "tensor_scale_rows D has storage type '%s' incompatible with its "
        "accumulator format",
        d_type->name ? d_type->name : "unknown");
    return 0;
  }
  if (!type_checker_tensor_pointer_matches(scale_type,
                                           MTLC_TENSOR_ELEMENT_FLOAT32)) {
    type_checker_set_error_at_location(
        checker, call->arguments[1]->location,
        "tensor_scale_rows row scales must be a float32 pointer, one value "
        "per row of D");
    return 0;
  }
  return 1;
}

static void type_checker_tensor_scale_rows_defaults(MtlcTensorMmaDesc *desc) {
  desc->math_mode = MTLC_TENSOR_MATH_MULTIPLY_ADD;
  desc->sparsity = MTLC_TENSOR_SPARSITY_DENSE;
  desc->a_layout = MTLC_TENSOR_LAYOUT_ROW_MAJOR;
  desc->b_layout = MTLC_TENSOR_LAYOUT_COLUMN_MAJOR;
  desc->c_layout = MTLC_TENSOR_LAYOUT_ROW_MAJOR;
  desc->d_layout = MTLC_TENSOR_LAYOUT_ROW_MAJOR;
  desc->rounding = MTLC_TENSOR_ROUND_DEFAULT;
  desc->overflow = MTLC_TENSOR_OVERFLOW_WRAP;
  desc->scope = MTLC_MEMORY_SCOPE_SUBGROUP;
  desc->a_element = desc->b_element = MTLC_TENSOR_ELEMENT_FLOAT16;
  desc->accumulator_element = MTLC_TENSOR_ELEMENT_FLOAT32;
  desc->k = 8;
  desc->a_leading_dimension = desc->b_leading_dimension = 8;
}

static Type *type_checker_tensor_scale_rows_builtin(TypeChecker *checker,
                                                    ASTNode *expression,
                                                    CallExpression *call,
                                                    int *handled) {
  MtlcTensorMmaDesc desc = {0};
  TensorHave have = {0};
  *handled = 0;
  if (!call || !call->function_name || call->object ||
      strcmp(call->function_name, "tensor_scale_rows") != 0)
    return NULL;
  *handled = 1;
  FunctionDeclaration *owner =
      checker->current_function_decl &&
              checker->current_function_decl->type == AST_FUNCTION_DECLARATION
          ? (FunctionDeclaration *)checker->current_function_decl->data
          : NULL;
  if (!owner || !owner->is_kernel) {
    type_checker_set_error_at_location(
        checker, expression->location,
        "tensor_scale_rows is only legal directly inside a GPU kernel");
    return NULL;
  }
  if (call->argument_count < 3 ||
      (call->argument_names &&
       (call->argument_names[0] || call->argument_names[1]))) {
    type_checker_set_error_at_location(
        checker, expression->location,
        "tensor_scale_rows expects D and the row scales, then named options "
        "with at least shape");
    return NULL;
  }
  type_checker_tensor_scale_rows_defaults(&desc);
  call->tensor_c_stride_argument = SIZE_MAX;
  call->tensor_d_stride_argument = SIZE_MAX;
  for (size_t i = 2; i < call->argument_count; i++) {
    if (!type_checker_tensor_scale_rows_option(checker, call, i, &desc,
                                               &have))
      return NULL;
  }
  desc.result_element = desc.accumulator_element;
  if (!have.shape ||
      (desc.accumulator_element != MTLC_TENSOR_ELEMENT_FLOAT32 &&
       desc.accumulator_element != MTLC_TENSOR_ELEMENT_FLOAT16)) {
    type_checker_set_error_at_location(
        checker, expression->location,
        "tensor_scale_rows needs shape: mXnY and scales an f32 or f16 "
        "accumulator");
    return NULL;
  }
  if (!have.stride[3])
    desc.d_leading_dimension =
        desc.d_layout == MTLC_TENSOR_LAYOUT_ROW_MAJOR ? desc.n : desc.m;
  desc.c_layout = desc.d_layout;
  desc.c_leading_dimension = desc.d_leading_dimension;
  if (!type_checker_tensor_scale_rows_operands(checker, call, &desc))
    return NULL;
  call->is_tensor_scale_rows = 1;
  call->tensor_mma_desc = desc;
  return checker->builtin_void;
}

Type *type_checker_infer_type(TypeChecker *checker, ASTNode *expression) {
  if (!checker || !expression)
    return NULL;

  if (expression->resolved_type) {
    return expression->resolved_type;
  }

  Type *type = type_checker_infer_type_internal(checker, expression);
  expression->resolved_type = type;
  return type;
}

static int type_checker_gather_variant_values(ASTNode *expression,
                                              CallExpression *call) {
  size_t count = call->argument_count;
  ASTNode **elements = malloc(count * sizeof(ASTNode *));
  char **fields = malloc(count * sizeof(char *));
  ASTNode **arguments = malloc(sizeof(ASTNode *));
  ASTNode *literal = NULL;
  size_t kept = 0;
  if (!elements || !fields || !arguments) {
    free(elements);
    free(fields);
    free(arguments);
    return 0;
  }
  for (size_t i = 0; i < count; i++) {
    char name[32];
    snprintf(name, sizeof(name), "_%zu", i);
    elements[i] = call->arguments[i];
    fields[i] = (char *)string_intern(name);
  }
  literal = ast_create_aggregate_literal(1, elements, fields, count, NULL,
                                         expression->location);
  if (!literal) {
    free(elements);
    free(fields);
    free(arguments);
    return 0;
  }
  for (size_t c = 0; c < expression->child_count; c++) {
    ASTNode *child = expression->children[c];
    int is_value = 0;
    for (size_t i = 0; i < count; i++) {
      is_value |= child == elements[i];
    }
    if (child == elements[0]) {
      expression->children[kept++] = literal;
    } else if (!is_value) {
      expression->children[kept++] = child;
    }
  }
  expression->child_count = kept;
  if (call->argument_names) {
    for (size_t i = 0; i < count; i++) {
      if (call->argument_names[i] &&
          !string_is_interned(call->argument_names[i])) {
        free(call->argument_names[i]);
      }
    }
    free(call->argument_names);
    call->argument_names = NULL;
  }
  free(call->arguments);
  arguments[0] = literal;
  call->arguments = arguments;
  call->argument_count = 1;
  return 1;
}

static Symbol *type_checker_retarget_constructor(TypeChecker *checker,
                                                 Symbol *ctor, Type *target,
                                                 const char *variant,
                                                 char **name_slot) {
  if (!ctor || !target || target->kind != TYPE_TAGGED_ENUM ||
      ctor->data.constructor.enum_type == target || !target->name) {
    return ctor;
  }
  const Type *made = ctor->data.constructor.enum_type;
  size_t tag = (size_t)ctor->data.constructor.tag_value;
  if (made && made->tagged_variant_names && tag < made->tagged_variant_count) {
    variant = made->tagged_variant_names[tag];
  }
  int found = 0;
  for (size_t i = 0; i < target->tagged_variant_count; i++) {
    if (strcmp(target->tagged_variant_names[i], variant) == 0) {
      found = 1;
      break;
    }
  }
  if (!found) {
    return ctor;
  }
  size_t len = strlen(target->name) + 2 + strlen(variant) + 1;
  char *qualified = malloc(len);
  if (!qualified) {
    return ctor;
  }
  snprintf(qualified, len, "%s__%s", target->name, variant);
  Symbol *resolved = symbol_table_lookup(checker->symbol_table, qualified);
  if (resolved && resolved->kind == SYMBOL_TAGGED_ENUM_CONSTRUCTOR) {
    if (!string_is_interned(*name_slot)) {
      free(*name_slot);
    }
    *name_slot = (char *)string_intern(qualified);
    ctor = resolved;
  }
  free(qualified);
  return ctor;
}

static Type *type_checker_infer_literal(TypeChecker *checker,
                                  ASTNode *expression,
                                  int *handled) {
  *handled = 1;
  switch (expression->type) {
  case AST_NUMBER_LITERAL: {
    NumberLiteral *literal = (NumberLiteral *)expression->data;
    if (literal->is_float) {
      return checker->builtin_float64;
    }
    if (literal->is_char) {
      return checker->builtin_char;
    }

    return type_checker_default_integer_literal_type(checker, literal);
  }

  case AST_IMPORT_STR: {
    char why[400];
    if (type_checker_fold_import_str(checker, expression, why, sizeof(why))) {
      type_checker_set_error_at_location(checker, expression->location, "%s",
                                         why);
      return NULL;
    }
    return checker->builtin_string;
  }

  case AST_STRING_LITERAL:
    return checker->builtin_string;

  case AST_AGGREGATE_LITERAL: {
    Type *target = checker->aggregate_target_type;
    int requires_constant = checker->aggregate_requires_constant;
    checker->aggregate_target_type = NULL;
    checker->aggregate_requires_constant = 0;
    return type_checker_check_aggregate_literal(checker, expression, target,
                                                requires_constant);
  }

  default:
    *handled = 0;
    break;
  }
  return NULL;
}

static int type_checker_identifier_is_kernel_constant(TypeChecker *checker,
                                                      Symbol *symbol) {
  return checker->current_function && checker->current_function->is_kernel &&
         symbol->kind == SYMBOL_VARIABLE && symbol->is_immutable &&
         symbol->has_constant_value && !symbol->constant_is_float &&
         !symbol->is_address_space_binding && symbol->type &&
         type_checker_is_integer_type(symbol->type) && symbol->scope &&
         symbol->scope->type != SCOPE_GLOBAL;
}

static Type *type_checker_infer_identifier(TypeChecker *checker,
                                  ASTNode *expression,
                                  int *handled) {
  *handled = 1;
  switch (expression->type) {
  case AST_IDENTIFIER: {
    Identifier *id = (Identifier *)expression->data;
    if (!type_checker_settle_overload_name(checker, id,
                                           expression->location)) {
      return NULL;
    }
    Symbol *symbol = type_checker_resolve_identifier(checker, id);
    if (symbol && symbol->kind == SYMBOL_TAGGED_ENUM_CONSTRUCTOR && id) {
      Type *ident_target = checker->aggregate_target_type;
      checker->aggregate_target_type = NULL;
      symbol = type_checker_retarget_constructor(checker, symbol, ident_target,
                                                 id->name, &id->name);
    }
    if (!symbol) {
      Type *named = id && id->name
                        ? type_checker_get_type_by_name(checker, id->name)
                        : NULL;
      if (named) {
        return type_checker_type_value(checker, named, expression);
      }
      type_checker_report_undefined_symbol(checker, expression->location,
                                           id->name, "variable");
      return NULL;
    }
    long long named_value = 0;
    Type *wanted = checker->aggregate_target_type;
    if (symbol->shared_with && symbol->type && wanted &&
        type_enum_member_value(wanted, id->name, &named_value)) {
      ASTNode *owner = ast_create_identifier(wanted->name, expression->location);
      ASTNode *access =
          owner ? ast_create_member_access(owner, id->name, expression->location)
                : NULL;
      if (!access) {
        return NULL;
      }
      free(expression->data);
      free(expression->children);
      expression->type = access->type;
      expression->data = access->data;
      expression->children = access->children;
      expression->child_count = access->child_count;
      expression->child_capacity = access->child_capacity;
      expression->child_capacity_owner = access->child_capacity_owner;
      free(access);
      return type_checker_infer_type_internal(checker, expression);
    }
    if (symbol->shared_with && symbol->type) {
      type_checker_set_error_at_location(
          checker, expression->location,
          "'%s' is a variant of both '%s' and '%s'; write '%s.%s' or '%s.%s'",
          id->name, symbol->type->name, symbol->shared_with->name,
          symbol->type->name, id->name, symbol->shared_with->name, id->name);
      return NULL;
    }
    if (symbol->kind == SYMBOL_STRUCT || symbol->kind == SYMBOL_ENUM) {
      if (!symbol->type) {
        type_checker_set_error_at_location(
            checker, expression->location,
            "Type '%s' has no complete definition", id->name);
        return NULL;
      }
      return type_checker_type_value(checker, symbol->type, expression);
    }
    if (symbol->is_comptime_binding &&
        (symbol->comptime_value.kind == COMPTIME_INT ||
         symbol->comptime_value.kind == COMPTIME_FLOAT ||
         symbol->comptime_value.kind == COMPTIME_STRING)) {
      Type *declared = symbol->type;
      Type *folded = type_checker_comptime_result(
          checker, symbol->comptime_value, expression);
      if (!folded) {
        return NULL;
      }
      return declared ? declared : folded;
    }
    if (symbol->kind == SYMBOL_FUNCTION) {
      Type *fn_return = symbol->data.function.return_type
                            ? symbol->data.function.return_type
                            : checker->builtin_void;
      Type *fn_pointer = type_create_function_pointer(
          symbol->data.function.parameter_types,
          symbol->data.function.parameter_count, fn_return);
      if (!fn_pointer) {
        type_checker_set_error_at_location(
            checker, expression->location,
            "Failed to create function pointer type for '%s'", id->name);
        return NULL;
      }
      fn_pointer->fn_c_variadic = symbol->data.function.is_c_variadic &&
                                  !symbol->data.function.is_variadic;
      return fn_pointer;
    }
    if (type_is_comptime_only(symbol->type)) {
      return symbol->type;
    }
    if (type_checker_identifier_is_kernel_constant(checker, symbol)) {
      if (!ast_fold_member_access_to_int(expression,
                                         symbol->constant_integer_value)) {
        type_checker_set_error_at_location(checker, expression->location,
                                           "Out of memory folding a constant");
        return NULL;
      }
      return symbol->type;
    }
    if (checker->current_function &&
        (symbol->kind == SYMBOL_VARIABLE || symbol->kind == SYMBOL_PARAMETER) &&
        symbol->scope && symbol->scope->type != SCOPE_GLOBAL) {
      int skip_uninit_check =
          symbol->type && (symbol->type->kind == TYPE_ARRAY ||
                           symbol->type->kind == TYPE_STRUCT ||
                           symbol->type->kind == TYPE_STRING);
      int known = 0;
      int initialized =
          type_checker_init_tracker_is_initialized(checker, id->name, &known);
      if (!skip_uninit_check && known && !initialized) {
        char message[512];
        char help[512];
        char spelled[256];
        const char *type_text =
            type_checker_spell_type(symbol->type, spelled, sizeof(spelled));
        int pointer = symbol->type && symbol->type->kind == TYPE_POINTER;
        snprintf(message, sizeof(message),
                 "Variable '%s' may be used before initialization", id->name);
        snprintf(help, sizeof(help),
                 pointer ? "give it an address before reading through it, as "
                           "in `var %s: %s = &value;` or `= malloc(...)`"
                         : "give it a value where it is declared, as in `var "
                           "%s: %s = 0;`, or assign it on every path before "
                           "this line",
                 id->name, type_text);
        type_checker_error_help(checker, expression->location, id->name,
                                message, "read before any value is stored",
                                help);
        type_checker_note_declared_here(checker, symbol, "variable");
        return NULL;
      }
    }
    return symbol->type;
  }

  default:
    *handled = 0;
    break;
  }
  return NULL;
}

static Type *type_checker_infer_lambda(TypeChecker *checker,
                                       ASTNode *expression,
                                       int *handled) {
  *handled = 1;
  switch (expression->type) {
  case AST_LAMBDA_EXPRESSION: {
    FunctionDeclaration *lam = (FunctionDeclaration *)expression->data;
    if (!lam || !lam->name) {
      type_checker_set_error_at_location(checker, expression->location,
                                         "Internal: lambda was not converted");
      return NULL;
    }

    type_checker_mark_captures_used(checker, lam);

    char sig[1024];
    {
      size_t off = 0;
      int wrote = snprintf(sig, sizeof(sig), "fn(");
      if (wrote > 0)
        off += (size_t)wrote;
      for (size_t i = 0; i < lam->parameter_count && off < sizeof(sig); i++) {
        wrote = snprintf(sig + off, sizeof(sig) - off, "%s%s", i ? "," : "",
                         lam->parameter_types[i]);
        if (wrote > 0)
          off += (size_t)wrote;
      }
      if (off < sizeof(sig))
        snprintf(sig + off, sizeof(sig) - off, ")->%s",
                 lam->return_type ? lam->return_type : "void");
    }

    for (size_t i = 0; i < lam->captured_count; i++) {
      Type *captured = (lam->captured_types && lam->captured_types[i])
                           ? type_checker_get_type_by_name(
                                 checker, lam->captured_types[i])
                           : NULL;
      if (captured && captured->kind == TYPE_ARRAY) {
        type_checker_set_error_at_location(
            checker, expression->location,
            "Closure captures array '%s'; an array cannot be captured by "
            "value. Capture a pointer to its first element, or hold it in a "
            "struct",
            lam->captured_names && lam->captured_names[i]
                ? lam->captured_names[i]
                : "?");
        return NULL;
      }
    }

    if (lam->captured_count > 0) {
      Type **ptypes = NULL;
      if (lam->parameter_count > 0) {
        ptypes = malloc(lam->parameter_count * sizeof(Type *));
        if (!ptypes) {
          return NULL;
        }
        for (size_t i = 0; i < lam->parameter_count; i++) {
          ptypes[i] =
              type_checker_get_type_by_name(checker, lam->parameter_types[i]);
          if (!ptypes[i]) {
            type_checker_set_error_at_location(
                checker, expression->location,
                "Unknown lambda parameter type '%s'", lam->parameter_types[i]);
            free(ptypes);
            return NULL;
          }
        }
      }
      Type *return_type =
          lam->return_type
              ? type_checker_get_type_by_name(checker, lam->return_type)
              : checker->builtin_void;
      if (!return_type) {
        return_type = checker->builtin_void;
      }
      Type *closure_type = type_create_function_pointer(
          ptypes, lam->parameter_count, return_type);
      free(ptypes);
      if (!closure_type) {
        type_checker_set_error_at_location(checker, expression->location,
                                           "Failed to create closure type");
        return NULL;
      }
      closure_type->name = (char *)string_intern(sig);
      closure_type->closure_env =
          type_checker_get_type_by_name(checker, lam->env_struct_name);
      return closure_type;
    }

    Symbol *sym = symbol_table_lookup(checker->symbol_table, lam->name);
    if (!sym || sym->kind != SYMBOL_FUNCTION) {
      type_checker_set_error_at_location(checker, expression->location,
                                         "Internal: lifted lambda function '%s' "
                                         "not found",
                                         lam->name);
      return NULL;
    }
    Type *return_type = sym->data.function.return_type;
    if (!return_type) {
      return_type = checker->builtin_void;
    }
    Type *fp_type = type_create_function_pointer(
        sym->data.function.parameter_types,
        sym->data.function.parameter_count, return_type);
    if (!fp_type) {
      type_checker_set_error_at_location(checker, expression->location,
                                         "Failed to create lambda type");
      return NULL;
    }
    fp_type->name = (char *)string_intern(sig);
    return fp_type;
  }
  default:
    *handled = 0;
    break;
  }
  return NULL;
}

static Type *type_checker_infer_closure(TypeChecker *checker,
                                  ASTNode *expression,
                                  int *handled) {
  *handled = 1;
  switch (expression->type) {
  case AST_BINARY_EXPRESSION: {
    BinaryExpression *binop = (BinaryExpression *)expression->data;
    return type_checker_check_binary_expression(checker, binop,
                                                expression->location);
  }

  case AST_CLOSURE_ADAPT_EXPRESSION: {
    ClosureAdapt *adapt = (ClosureAdapt *)expression->data;
    if (!adapt || !adapt->ctor_name || !adapt->inner) {
      type_checker_set_error_at_location(
          checker, expression->location,
          "Internal: closure adapter was not synthesized");
      return NULL;
    }
    if (!type_checker_infer_type(checker, adapt->inner)) {
      return NULL;
    }
    Type **ptypes = NULL;
    if (adapt->param_count > 0) {
      ptypes = malloc(adapt->param_count * sizeof(Type *));
      if (!ptypes) {
        return NULL;
      }
      for (size_t i = 0; i < adapt->param_count; i++) {
        ptypes[i] =
            type_checker_get_type_by_name(checker, adapt->param_types[i]);
        if (!ptypes[i]) {
          type_checker_set_error_at_location(
              checker, expression->location,
              "Unknown adapter parameter type '%s'", adapt->param_types[i]);
          free(ptypes);
          return NULL;
        }
      }
    }
    Type *adapt_return_type =
        adapt->return_type
            ? type_checker_get_type_by_name(checker, adapt->return_type)
            : checker->builtin_void;
    if (!adapt_return_type) {
      adapt_return_type = checker->builtin_void;
    }
    Type *closure_type = type_create_function_pointer(
        ptypes, adapt->param_count, adapt_return_type);
    free(ptypes);
    if (!closure_type) {
      type_checker_set_error_at_location(checker, expression->location,
                                         "Failed to create adapted closure type");
      return NULL;
    }
    char adapt_sig[1024];
    {
      size_t off = 0;
      int wrote = snprintf(adapt_sig, sizeof(adapt_sig), "Fn(");
      if (wrote > 0)
        off += (size_t)wrote;
      for (size_t i = 0; i < adapt->param_count && off < sizeof(adapt_sig);
           i++) {
        wrote = snprintf(adapt_sig + off, sizeof(adapt_sig) - off, "%s%s",
                         i ? "," : "", adapt->param_types[i]);
        if (wrote > 0)
          off += (size_t)wrote;
      }
      if (off < sizeof(adapt_sig))
        snprintf(adapt_sig + off, sizeof(adapt_sig) - off, ")->%s",
                 adapt->return_type ? adapt->return_type : "void");
    }
    closure_type->name = (char *)string_intern(adapt_sig);
    closure_type->closure_env = type_checker_closure_env_sentinel();
    return closure_type;
  }

  default:
    *handled = 0;
    break;
  }
  return NULL;
}

static Type *type_checker_infer_address_of(TypeChecker *checker,
                                           ASTNode *expression,
                                           UnaryExpression *unop) {
  if (unop->operand->type == AST_IDENTIFIER) {
    Identifier *id = (Identifier *)unop->operand->data;
    if (!type_checker_settle_overload_name(checker, id,
                                           unop->operand->location)) {
      return NULL;
    }
    if (id && id->name) {
      Symbol *sym = type_checker_resolve_identifier(checker, id);
      if (sym && sym->kind == SYMBOL_VARIABLE) {
        type_checker_init_tracker_set_initialized(checker, id->name);
      }
      if (sym && sym->kind == SYMBOL_FUNCTION) {
        Type **param_types = sym->data.function.parameter_types;
        size_t param_count = sym->data.function.parameter_count;
        Type *return_type = sym->data.function.return_type;
        if (!return_type) {
          return_type = checker->builtin_void;
        }
        Type *fp_type = type_create_function_pointer(
            param_types, param_count, return_type);
        if (!fp_type) {
          type_checker_set_error_at_location(
              checker, expression->location,
              "Failed to create function pointer type");
          return NULL;
        }
        fp_type->fn_c_variadic = sym->data.function.is_c_variadic &&
                                 !sym->data.function.is_variadic;
        return fp_type;
      }
    }
  }

  if (!type_checker_is_lvalue_expression(unop->operand)) {
    type_checker_error_help(
        checker, unop->operand->location, NULL,
        "'&' takes the address of a variable, field or element, and this "
        "value has no storage",
        "no address",
        "store it in a variable first: `var v: int32 = ...; var p: int32* = "
        "&v;`");
    return NULL;
  }

  Type *operand_type = type_checker_infer_type(checker, unop->operand);
  if (!operand_type) {
    return NULL;
  }
  if (type_checker_reject_comptime_escape(checker, unop->operand->location,
                                          operand_type)) {
    return NULL;
  }
  if (unop->operand->type == AST_IDENTIFIER) {
    Identifier *id = (Identifier *)unop->operand->data;
    Symbol *sym = id && id->name ? type_checker_resolve_identifier(checker, id)
                                 : NULL;
    if (sym && sym->kind == SYMBOL_CONSTANT) {
      type_checker_set_error_at_location(
          checker, unop->operand->location,
          "'%s' is a constant and has no address: copy it into a variable "
          "first",
          id->name);
      return NULL;
    }
  }
  if (type_checker_is_tile(operand_type)) {
    return type_checker_tile_unary(checker, "&", operand_type,
                                   expression->location);
  }

  const char *operand_name = operand_type->name ? operand_type->name : "unknown";
  unsigned char operand_space = DEVICE_SPACE_NONE;
  const char *space_word = "";
  size_t pointer_name_len;
  char *pointer_name;
  operand_space = type_checker_lvalue_device_space(checker, unop->operand);
  space_word = type_checker_device_space_word(operand_space);
  int grouped = operand_type->kind == TYPE_FUNCTION_POINTER;
  pointer_name_len = strlen(operand_name) + strlen(space_word) + 4;
  pointer_name = malloc(pointer_name_len);
  if (!pointer_name) {
    type_checker_set_error_at_location(checker, expression->location,
                                       "Memory allocation failed");
    return NULL;
  }
  snprintf(pointer_name, pointer_name_len, grouped ? "(%s)%s*" : "%s%s*",
           operand_name, space_word);

  Type *pointer_type = type_checker_get_type_by_name(checker, pointer_name);
  free(pointer_name);
  if (!pointer_type) {
    pointer_type = type_checker_device_pointer_to(
        checker, operand_type, operand_space, 0, space_word);
  }
  if (!pointer_type) {
    type_checker_set_error_at_location(checker, expression->location,
                                       "Failed to resolve pointer type");
    return NULL;
  }

  return pointer_type;
}

static Type *type_checker_infer_unary(TypeChecker *checker,
                                  ASTNode *expression,
                                  int *handled) {
  *handled = 1;
  switch (expression->type) {
  case AST_UNARY_EXPRESSION: {
    UnaryExpression *unop = (UnaryExpression *)expression->data;
    if (!unop || !unop->operator || !unop->operand) {
      type_checker_set_error_at_location(checker, expression->location,
                                         "Invalid unary expression");
      return NULL;
    }

    if (strcmp(unop->operator, "&") == 0) {
      return type_checker_infer_address_of(checker, expression, unop);
    }

    if (strcmp(unop->operator, "*") == 0) {
      Type *operand_type = type_checker_infer_type(checker, unop->operand);
      if (!operand_type) {
        return NULL;
      }
      if (type_checker_reject_comptime_escape(checker, unop->operand->location,
                                              operand_type)) {
        return NULL;
      }
      if (type_checker_is_null_pointer_constant(unop->operand)) {
        type_checker_set_error_at_location(checker, expression->location,
                                           "Null pointer dereference");
        return NULL;
      }
      if (type_is_element_ref(operand_type)) {
        return operand_type->base_type;
      }
      if (operand_type->kind != TYPE_POINTER || !operand_type->base_type) {
        const char *name = type_checker_simple_name(unop->operand);
        char message[512];
        snprintf(message, sizeof(message),
                 "'*' reads through a pointer, but %s%s%s has type '%s'",
                 name ? "'" : "", name ? name : "this value",
                 name ? "'" : "",
                 operand_type->name ? operand_type->name : "?");
        type_checker_error_help(
            checker, expression->location, "*", message, "not a pointer",
            name ? "use the value directly, or declare it as a pointer type "
                   "such as 'int32*' and give it an address with '&'"
                 : "only a pointer can be dereferenced");
        return NULL;
      }
      if (type_checker_is_rawptr_type(operand_type) &&
          type_checker_reject_rawptr_element_use(checker, expression->location,
                                                 "dereference")) {
        return NULL;
      }
      return operand_type->base_type;
    }

    Type *operand_type = type_checker_infer_type(checker, unop->operand);
    if (!operand_type) {
      return NULL;
    }
    if (type_checker_reject_comptime_escape(checker, unop->operand->location,
                                            operand_type)) {
      return NULL;
    }
    if (type_checker_is_tile(operand_type)) {
      return type_checker_tile_unary(checker, unop->operator, operand_type,
                                     expression->location);
    }

    if (strcmp(unop->operator, "+") == 0 || strcmp(unop->operator, "-") == 0) {
      if (!type_checker_is_numeric_type(operand_type)) {
        type_checker_report_type_mismatch(checker, unop->operand->location,
                                          "numeric type", operand_type->name);
        return NULL;
      }
      if (unop->operator[0] == '-' &&
          type_checker_is_int64_min_magnitude(unop->operand)) {
        return checker->builtin_int64;
      }
      return operand_type;
    }

    if (strcmp(unop->operator, "~") == 0) {
      if (!type_checker_is_integer_type(operand_type)) {
        type_checker_report_type_mismatch(checker, unop->operand->location,
                                          "integer type", operand_type->name);
        return NULL;
      }
      return operand_type;
    }

    if (strcmp(unop->operator, "!") == 0) {
      if (!type_checker_is_numeric_type(operand_type) &&
          operand_type->kind != TYPE_POINTER) {
        type_checker_report_type_mismatch(checker, unop->operand->location,
                                          "numeric or pointer type",
                                          operand_type->name);
        return NULL;
      }
      return checker->builtin_bool;
    }

    type_checker_set_error_at_location(checker, expression->location,
                                       "Unsupported unary operator '%s'",
                                       unop->operator);
    return NULL;
  }

  default:
    *handled = 0;
    break;
  }
  return NULL;
}

static int type_checker_syscall_operand_type_ok(Type *type) {
  if (!type) {
    return 0;
  }
  if (type_checker_is_integer_type(type)) {
    return 1;
  }
  switch (type->kind) {
  case TYPE_BOOL:
  case TYPE_CHAR:
  case TYPE_POINTER:
  case TYPE_FUNCTION_POINTER:
    return 1;
  default:
    return 0;
  }
}

static Type *type_checker_check_syscall(TypeChecker *checker,
                                        ASTNode *expression,
                                        CallExpression *call) {
  const MtlcTarget *target = mtlc_target();
  int maximum = mtlc_target_syscall_max_arguments(target);
  FunctionDeclaration *owner =
      checker->current_function_decl &&
              checker->current_function_decl->type == AST_FUNCTION_DECLARATION
          ? (FunctionDeclaration *)checker->current_function_decl->data
          : NULL;

  if (owner && owner->is_kernel) {
    type_checker_set_error_at_location(
        checker, expression->location,
        "'syscall' asks the operating system for something, and a GPU kernel "
        "runs where there is no operating system");
    return NULL;
  }
  if (maximum < 0) {
    type_checker_set_error_at_location(
        checker, expression->location,
        "'syscall' has no instruction to emit on target '%s'",
        target && target->triple[0] ? target->triple : "?");
    return NULL;
  }
  if (call->argument_count == 0) {
    type_checker_set_error_at_location(
        checker, expression->location,
        "'syscall' takes the system-call number first, then its arguments");
    return NULL;
  }
  if (call->argument_count > (size_t)maximum + 1) {
    type_checker_set_error_at_location(
        checker, expression->location,
        "'syscall' passes at most %d arguments after the number on target "
        "'%s', got %llu",
        maximum, target && target->triple[0] ? target->triple : "?",
        (unsigned long long)(call->argument_count - 1));
    return NULL;
  }

  for (size_t i = 0; i < call->argument_count; i++) {
    if (call->argument_names && call->argument_names[i]) {
      type_checker_set_error_at_location(
          checker, call->arguments[i]->location,
          "'syscall' operands are positional");
      return NULL;
    }
    Type *operand = type_checker_infer_type(checker, call->arguments[i]);
    if (!operand) {
      return NULL;
    }
    if (i == 0 && !type_checker_is_integer_type(operand)) {
      type_checker_set_error_at_location(
          checker, call->arguments[0]->location,
          "The system-call number must have integer type, got '%s'",
          operand->name ? operand->name : "?");
      return NULL;
    }
    if (!type_checker_syscall_operand_type_ok(operand)) {
      type_checker_set_error_at_location(
          checker, call->arguments[i]->location,
          "'syscall' argument %llu has type '%s'; a system-call argument is an "
          "integer, a boolean, a character, or a pointer",
          (unsigned long long)i, operand->name ? operand->name : "?");
      return NULL;
    }
  }
  return checker->builtin_int64;
}

static Type *type_checker_interp_builtin(TypeChecker *checker,
                                         CallExpression *call,
                                         ASTNode *expression) {
  if (call->argument_count != 1 || !call->arguments ||
      !call->arguments[0]) {
    type_checker_set_error_at_location(
        checker, expression->location,
        "String interpolation takes exactly one value");
    return NULL;
  }
  Type *value_type =
      type_checker_infer_type(checker, call->arguments[0]);
  if (!value_type) {
    return NULL;
  }
  if (type_checker_string_view_of(checker, value_type, call->arguments[0],
                                  1)) {
    value_type = call->arguments[0]->resolved_type
                     ? call->arguments[0]->resolved_type
                     : type_checker_infer_type(checker, call->arguments[0]);
    if (!value_type) {
      return NULL;
    }
  }
  switch (value_type->kind) {
  case TYPE_INT8:
  case TYPE_INT16:
  case TYPE_INT32:
  case TYPE_INT64:
  case TYPE_UINT8:
  case TYPE_UINT16:
  case TYPE_UINT32:
  case TYPE_UINT64:
  case TYPE_BOOL:
  case TYPE_CHAR:
  case TYPE_FLOAT32:
  case TYPE_FLOAT64:
  case TYPE_FLOAT16:
  case TYPE_BFLOAT16:
  case TYPE_STRING:
    return checker->builtin_string;
  case TYPE_POINTER:
    if (value_type->name && strcmp(value_type->name, "cstring") == 0) {
      return checker->builtin_string;
    }
    goto interpolation_unsupported;
  default:
  interpolation_unsupported:
    type_checker_set_error_at_location(
        checker, call->arguments[0]->location,
        "Cannot interpolate a value of type '%s' into a string; "
        "interpolation takes integers, characters, booleans, floats, "
        "strings and C strings",
        value_type->name ? value_type->name : "?");
    return NULL;
  }
  return NULL;
}

static Type *type_checker_interp_format_builtin(TypeChecker *checker,
                                                CallExpression *call,
                                                ASTNode *expression) {
  if (call->argument_count != 2 || !call->arguments || !call->arguments[1] ||
      call->arguments[1]->type != AST_NUMBER_LITERAL) {
    type_checker_set_error_at_location(checker, expression->location,
                                       "Malformed formatted interpolation");
    return NULL;
  }
  CallExpression plain = *call;
  plain.argument_count = 1;
  Type *text = type_checker_interp_builtin(checker, &plain, expression);
  if (!text) {
    return NULL;
  }
  Type *value_type = call->arguments[0]->resolved_type
                         ? call->arguments[0]->resolved_type
                         : type_checker_infer_type(checker, call->arguments[0]);
  while (value_type && value_type->refined_base) {
    value_type = value_type->refined_base;
  }
  long long spec = ((NumberLiteral *)call->arguments[1]->data)->int_value;
  int has_precision = ((spec >> 16) & 0xffff) != 0;
  int kind = (int)((spec >> 36) & 7);
  int is_float = value_type && type_checker_is_floating_type(value_type);
  int is_integer = value_type && type_checker_is_integer_type(value_type) &&
                   value_type->kind != TYPE_CHAR &&
                   value_type->kind != TYPE_BOOL;
  if (has_precision && !is_float) {
    type_checker_set_error_at_location(
        checker, call->arguments[0]->location,
        "A precision such as '.2' applies to floats, and this value is '%s'",
        value_type && value_type->name ? value_type->name : "?");
    return NULL;
  }
  if (kind != 0 && !is_integer) {
    type_checker_set_error_at_location(
        checker, call->arguments[0]->location,
        "The x, X, b and o formats apply to integers, and this value is '%s'",
        value_type && value_type->name ? value_type->name : "?");
    return NULL;
  }
  return text;
}

static Type *type_checker_fma_builtin(TypeChecker *checker, ASTNode *expression,
                                      CallExpression *call) {
  Type *types[3];
  Type *first = NULL;
  if (call->argument_count != 3) {
    type_checker_set_error_at_location(checker, expression->location,
                                       "__mtl_fma takes three values");
    return NULL;
  }
  for (size_t i = 0; i < 3; i++) {
    types[i] = type_checker_infer_type(checker, call->arguments[i]);
    if (!types[i]) {
      return NULL;
    }
  }
  for (size_t i = 0; i < 3; i++) {
    for (size_t j = 0; j < 3; j++) {
      if (type_checker_adopt_float_literal(checker, call->arguments[i],
                                           &types[i], types[j]) < 0) {
        return NULL;
      }
    }
  }
  for (size_t i = 0; i < 3; i++) {
    Type *argument = types[i];
    Type *base = type_checker_refinement_base(argument);
    if (base->kind != TYPE_FLOAT32 && base->kind != TYPE_FLOAT64) {
      type_checker_set_error_at_location(checker, call->arguments[i]->location,
                                         "__mtl_fma does not take '%s'",
                                         argument->name ? argument->name : "?");
      return NULL;
    }
    if (first && base->kind != first->kind) {
      type_checker_set_error_at_location(
          checker, call->arguments[i]->location,
          "__mtl_fma takes three values of one float type, and this one is "
          "'%s' after '%s'",
          base->name ? base->name : "?", first->name ? first->name : "?");
      return NULL;
    }
    first = first ? first : base;
  }
  return first;
}

static Type *type_checker_float_bits_builtin(TypeChecker *checker,
                                             ASTNode *expression,
                                             CallExpression *call,
                                             int *handled) {
  if (strcmp(call->function_name, "__mtl_fma") == 0) {
    *handled = 1;
    return type_checker_fma_builtin(checker, expression, call);
  }
  static const struct {
    const char *name;
    TypeKind takes;
    TypeKind takes_too;
  } builtins[] = {
      {"__mtl_sqrt", TYPE_FLOAT32, TYPE_FLOAT64},
      {"__mtl_f32_bits", TYPE_FLOAT32, TYPE_FLOAT32},
      {"__mtl_f64_bits", TYPE_FLOAT64, TYPE_FLOAT64},
      {"__mtl_f32_from_bits", TYPE_UINT32, TYPE_INT32},
      {"__mtl_f64_from_bits", TYPE_INT64, TYPE_UINT64},
  };
  size_t which = sizeof(builtins) / sizeof(builtins[0]);
  for (size_t i = 0; i < sizeof(builtins) / sizeof(builtins[0]); i++) {
    if (strcmp(call->function_name, builtins[i].name) == 0) {
      which = i;
    }
  }
  *handled = which < sizeof(builtins) / sizeof(builtins[0]);
  if (!*handled) {
    return NULL;
  }
  if (call->argument_count != 1) {
    type_checker_set_error_at_location(checker, expression->location,
                                       "%s takes one value",
                                       call->function_name);
    return NULL;
  }
  Type *argument = type_checker_infer_type(checker, call->arguments[0]);
  if (!argument) {
    return NULL;
  }
  Type *base = type_checker_refinement_base(argument);
  int takes_bits = which >= 3 && type_checker_is_integer_type(base) &&
                   base->kind != TYPE_BOOL && base->kind != TYPE_CHAR;
  if (!takes_bits && base->kind != builtins[which].takes &&
      base->kind != builtins[which].takes_too) {
    type_checker_set_error_at_location(
        checker, call->arguments[0]->location, "%s does not take '%s'",
        call->function_name, argument->name ? argument->name : "?");
    return NULL;
  }
  switch (which) {
  case 0:
    return base;
  case 1:
    return checker->builtin_uint32;
  case 2:
    return checker->builtin_int64;
  case 3:
    return checker->builtin_float32;
  default:
    return checker->builtin_float64;
  }
}

static Type *type_checker_infer_named_builtin(TypeChecker *checker,
                                              ASTNode *expression,
                                              CallExpression *call,
                                              int *handled) {
  *handled = 1;
  if (strcmp(call->function_name, "sizeof") == 0) {
    Type *sized_type =
        type_checker_resolve_sizeof_argument(checker, call,
                                             expression->location);
    return sized_type ? checker->builtin_int64 : NULL;
  }

  if (strcmp(call->function_name, "offsetof") == 0) {
    long long offset = 0;
    if (!type_checker_eval_offsetof(checker, call, expression->location,
                                    &offset)) {
      return NULL;
    }
    return checker->builtin_int64;
  }

  if (strcmp(call->function_name, "typeof") == 0) {
    Type *referred = type_checker_resolve_typeof_argument(
        checker, call, expression->location);
    if (!referred) {
      return NULL;
    }
    return type_checker_type_value(checker, referred, expression);
  }

  if (strcmp(call->function_name, "layoutof") == 0) {
    long long digest = 0;
    if (!type_checker_eval_layoutof(checker, call, expression->location,
                                    &digest)) {
      return NULL;
    }
    return checker->builtin_int64;
  }

  if (strcmp(call->function_name, "textof") == 0) {
    ComptimeValue folded = comptime_none();
    if (call->argument_count != 1 || !call->arguments[0] ||
        !type_checker_eval_comptime(checker, expression, &folded) ||
        folded.kind != COMPTIME_STRING) {
      type_checker_set_error_at_location(
          checker, expression->location,
          "textof(x) needs one value the compiler already knows: a constant, "
          "a compile-time binding, or an expression over those");
      return NULL;
    }
    return checker->builtin_string;
  }

  if (strcmp(call->function_name, "fieldof") == 0) {
    ComptimeValue field = comptime_none();
    if (!type_checker_eval_fieldof(checker, call, expression->location,
                                   &field)) {
      return NULL;
    }
    Type *owner = type_checker_type_from_index(
        checker, field.as.field_ref.type_index);
    return type_checker_field_value(checker, owner,
                                    field.as.field_ref.field_index,
                                    expression);
  }

  if (strcmp(call->function_name, "syscall") == 0) {
    return type_checker_check_syscall(checker, expression, call);
  }

  if (strcmp(call->function_name, "static_assert") == 0) {
    return type_checker_validate_static_assert(checker, call,
                                               expression->location)
               ? checker->builtin_void
               : NULL;
  }

  if (!call->object &&
      (strcmp(call->function_name, "prove") == 0 ||
       strcmp(call->function_name, "invariant") == 0) &&
      !symbol_table_peek(checker->symbol_table, call->function_name)) {
    int is_invariant = call->function_name[0] == 'i';
    if (call->argument_count != 1 || !call->arguments[0]) {
      type_checker_set_error_at_location(
          checker, expression->location,
          is_invariant ? "invariant takes one condition, a bool that holds "
                         "every time the loop's test is reached"
                       : "prove takes one condition, a bool the compiler "
                         "proves holds whenever the call is reached");
      return NULL;
    }
    Type *condition = type_checker_infer_type(checker, call->arguments[0]);
    if (!condition) {
      return NULL;
    }
    if (condition->kind != TYPE_BOOL) {
      type_checker_set_error_at_location(
          checker, call->arguments[0]->location,
          "%s needs a bool condition, found '%s'",
          is_invariant ? "invariant" : "prove",
          condition->name ? condition->name : "?");
      return NULL;
    }
    call->function_name = (char *)string_intern(
        is_invariant ? "__mettle_invariant" : "__mettle_prove");
    return checker->builtin_void;
  }

  if ((strcmp(call->function_name, "__mettle_prove") == 0 ||
       strcmp(call->function_name, "__mettle_invariant") == 0) &&
      !call->object) {
    return checker->builtin_void;
  }

  if (strcmp(call->function_name, "__mtl_interp") == 0) {
    return type_checker_interp_builtin(checker, call, expression);
  }
  if (strcmp(call->function_name, "__mtl_interp_fmt") == 0) {
    return type_checker_interp_format_builtin(checker, call, expression);
  }

  if (!call->object && strncmp(call->function_name, "__mtl_", 6) == 0) {
    int math_handled = 0;
    Type *math = type_checker_float_bits_builtin(checker, expression, call,
                                                 &math_handled);
    if (math_handled) {
      return math;
    }
  }

  if (!call->object && (strcmp(call->function_name, "drop") == 0 ||
                        strcmp(call->function_name, "forget") == 0)) {
    if (call->argument_count != 1 || !call->arguments ||
        !call->arguments[0]) {
      type_checker_set_error_at_location(
          checker, expression->location,
          "%s takes one value: the place or the value to %s",
          call->function_name, call->function_name);
      return NULL;
    }
    return type_checker_infer_type(checker, call->arguments[0])
               ? checker->builtin_void
               : NULL;
  }

  *handled = 0;
  return NULL;
}

static int type_checker_check_c_variadic_argument(TypeChecker *checker,
                                                  CallExpression *call,
                                                  size_t index);

static Type *type_checker_infer_fn_pointer_call(TypeChecker *checker,
                                                ASTNode *expression,
                                                CallExpression *call,
                                                Symbol *func_symbol,
                                                int *handled) {
  *handled = 1;
if ((func_symbol->kind == SYMBOL_VARIABLE ||
     func_symbol->kind == SYMBOL_PARAMETER) &&
    func_symbol->type &&
    func_symbol->type->kind == TYPE_FUNCTION_POINTER) {
  call->is_indirect_call = 1;
  Type *fp_type = func_symbol->type;
  call->callee_closure_env = fp_type->closure_env;
  call->effect_signature = fp_type->fn_effect_signature;
  size_t fixed = fp_type->fn_param_count;
  int c_variadic = fp_type->fn_c_variadic;
  if (c_variadic ? call->argument_count < fixed
                 : call->argument_count != fixed) {
    char error_msg[512];
    snprintf(error_msg, sizeof(error_msg),
             "Function pointer expects %s%llu arguments, got %llu",
             c_variadic ? "at least " : "", (unsigned long long)fixed,
             (unsigned long long)call->argument_count);
    type_checker_set_error_at_location(checker, expression->location,
                                       error_msg);
    return NULL;
  }
  call->c_variadic_fixed = c_variadic ? (int)fixed + 1 : 0;
  for (size_t i = fixed; c_variadic && i < call->argument_count; i++) {
    if (!type_checker_check_c_variadic_argument(checker, call, i)) {
      return NULL;
    }
  }
  for (size_t i = 0; i < fixed; i++) {
    Type *arg_type = type_checker_infer_type(checker, call->arguments[i]);
    if (!arg_type)
      return NULL;
    if (type_checker_reject_comptime_escape(
            checker, call->arguments[i]->location, arg_type)) {
      return NULL;
    }
    Type *param_type = fp_type->fn_param_types[i];
    int is_null =
        type_checker_takes_null(param_type, call->arguments[i]);
    if (!is_null &&
        !type_checker_is_assignable_from(checker, param_type, arg_type,
                                         call->arguments[i])) {
      type_checker_report_assign_mismatch(checker, call->arguments[i],
                                          call->arguments[i]->location,
                                          param_type, arg_type);
      return NULL;
    }
  }
  return fp_type->fn_return_type;
}
  *handled = 0;
  return NULL;
}

static int type_checker_check_gathered_arguments(TypeChecker *checker,
                                                 ASTNode *expression,
                                                 CallExpression *call,
                                                 Symbol *func_symbol) {
  size_t fixed = func_symbol->data.function.parameter_count - 1;
  Type *gathered = func_symbol->data.function.parameter_types[fixed];
  Type *element = gathered ? gathered->base_type : NULL;
  size_t i;

  if (!element) {
    return 0;
  }
  if (call->argument_count < fixed) {
    char message[256];
    snprintf(message, sizeof(message),
             "Function '%s' expects at least %llu argument%s, got %llu",
             call->function_name, (unsigned long long)fixed,
             fixed == 1 ? "" : "s",
             (unsigned long long)call->argument_count);
    type_checker_set_error_at_location(checker, expression->location, message);
    return 0;
  }

  for (i = 0; i < fixed; i++) {
    Type *argument = type_checker_infer_type(checker, call->arguments[i]);
    Type *parameter = func_symbol->data.function.parameter_types[i];
    if (!argument) {
      return 0;
    }
    if (!(parameter && type_checker_takes_null(parameter, call->arguments[i])) &&
        !type_checker_is_assignable_from(checker, parameter, argument,
                                         call->arguments[i])) {
      type_checker_report_assign_mismatch(checker, call->arguments[i],
                                          call->arguments[i]->location,
                                          parameter, argument);
      return 0;
    }
  }

  if (call->argument_count == fixed + 1) {
    Type *only = type_checker_infer_type(checker, call->arguments[fixed]);
    if (!only) {
      return 0;
    }
    if ((only->kind == TYPE_SLICE || only->kind == TYPE_ARRAY) &&
        only->base_type &&
        type_checker_types_equal(only->base_type, element)) {
      return 1;
    }
  }

  for (i = fixed; i < call->argument_count; i++) {
    Type *argument = type_checker_infer_type(checker, call->arguments[i]);
    if (!argument) {
      return 0;
    }
    if (!(type_checker_takes_null(element, call->arguments[i])) &&
        !type_checker_is_assignable_from(checker, element, argument,
                                         call->arguments[i])) {
      type_checker_report_assign_mismatch(checker, call->arguments[i],
                                          call->arguments[i]->location,
                                          element, argument);
      return 0;
    }
  }

  {
    size_t gathered_count = call->argument_count - fixed;
    ASTNode **elements = NULL;
    ASTNode *gathered_literal = NULL;
    ASTNode **new_arguments = NULL;

    if (gathered_count == 0) {
      ASTNode **empty_arguments = malloc((fixed + 1) * sizeof(ASTNode *));
      ASTNode *empty = ast_create_aggregate_literal(1, NULL, NULL, 0, NULL,
                                                    expression->location);
      if (!empty_arguments || !empty) {
        free(empty_arguments);
        if (empty) {
          ast_destroy_node(empty);
        }
        type_checker_set_error_at_location(
            checker, expression->location,
            "Out of memory gathering the arguments of '%s'",
            call->function_name);
        return 0;
      }
      ast_add_child(expression, empty);
      for (i = 0; i < fixed; i++) {
        empty_arguments[i] = call->arguments[i];
      }
      empty_arguments[fixed] = empty;
      free(call->arguments);
      call->arguments = empty_arguments;
      call->argument_count = fixed + 1;
      return type_checker_check_aggregate_literal(checker, empty, gathered,
                                                  0) != NULL;
    }

    elements = malloc(gathered_count * sizeof(ASTNode *));
    new_arguments = malloc((fixed + 1) * sizeof(ASTNode *));
    if (!elements || !new_arguments) {
      free(elements);
      free(new_arguments);
      type_checker_set_error_at_location(
          checker, expression->location,
          "Out of memory gathering the arguments of '%s'",
          call->function_name);
      return 0;
    }
    for (i = 0; i < gathered_count; i++) {
      elements[i] = call->arguments[fixed + i];
    }
    gathered_literal = ast_create_aggregate_literal(
        0, elements, NULL, gathered_count, NULL,
        call->arguments[fixed]->location);
    if (!gathered_literal) {
      free(elements);
      free(new_arguments);
      type_checker_set_error_at_location(
          checker, expression->location,
          "Out of memory gathering the arguments of '%s'",
          call->function_name);
      return 0;
    }
    ((AggregateLiteral *)gathered_literal->data)->is_gathered = 1;
    {
      size_t kept = 0;
      for (size_t c = 0; c < expression->child_count; c++) {
        int moved = 0;
        for (size_t e = 0; e < gathered_count && !moved; e++) {
          moved = expression->children[c] == elements[e];
        }
        if (!moved) {
          expression->children[kept++] = expression->children[c];
        }
      }
      expression->child_count = kept;
    }
    ast_add_child(expression, gathered_literal);

    for (i = 0; i < fixed; i++) {
      new_arguments[i] = call->arguments[i];
    }
    new_arguments[fixed] = gathered_literal;
    free(call->arguments);
    call->arguments = new_arguments;
    call->argument_count = fixed + 1;

    if (!type_checker_check_aggregate_literal(checker, gathered_literal,
                                              gathered, 0)) {
      return 0;
    }
    (void)0;
  }
  return 1;
}

static int type_checker_c_variadic_scalar(const Type *type) {
  switch (type->kind) {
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
  case TYPE_BOOL:
  case TYPE_CHAR:
  case TYPE_POINTER:
  case TYPE_FUNCTION_POINTER:
  case TYPE_ENUM:
  case TYPE_STRING:
    return 1;
  default:
    return 0;
  }
}

static const char *type_checker_c_variadic_promotion(const Type *type) {
  switch (type->kind) {
  case TYPE_INT8:
  case TYPE_INT16:
  case TYPE_UINT8:
  case TYPE_UINT16:
  case TYPE_BOOL:
  case TYPE_CHAR:
  case TYPE_ENUM:
    return "int32";
  case TYPE_FLOAT32:
    return "float64";
  case TYPE_STRING:
    return "cstring";
  default:
    return NULL;
  }
}

static ASTNode *type_checker_wrap_cast(const char *type_name, ASTNode *inner) {
  return inner ? ast_create_cast_expression(type_name, inner, inner->location) : NULL;
}

static int type_checker_is_slot_cast(ASTNode *arg) {
  if (!arg || arg->type != AST_CAST_EXPRESSION) {
    return 0;
  }
  CastExpression *cast = (CastExpression *)arg->data;
  return cast && cast->type_name && strcmp(cast->type_name, "uint64") == 0 &&
         arg->resolved_type && arg->resolved_type->kind == TYPE_UINT64;
}

static ASTNode *type_checker_c_slot_value(ASTNode *arg, Type *type) {
  switch (type->kind) {
  case TYPE_FLOAT32:
  case TYPE_FLOAT64: {
    ASTNode *wide = type->kind == TYPE_FLOAT32 ? type_checker_wrap_cast("float64", arg) : arg;
    ASTNode **args = malloc(sizeof(ASTNode *));
    if (!args || !wide) {
      return NULL;
    }
    args[0] = wide;
    return type_checker_wrap_cast(
        "uint64", ast_create_call_expression("__mtl_f64_bits", args, 1, arg->location));
  }
  case TYPE_STRING:
    return type_checker_wrap_cast("uint64", type_checker_wrap_cast("cstring", arg));
  case TYPE_UINT8:
  case TYPE_UINT16:
  case TYPE_UINT32:
  case TYPE_POINTER:
  case TYPE_FUNCTION_POINTER:
    return type_checker_wrap_cast("uint64", arg);
  case TYPE_UINT64:
    return arg;
  default:
    return type_checker_wrap_cast("uint64", type_checker_wrap_cast("int64", arg));
  }
}

static int type_checker_check_c_variadic_argument(TypeChecker *checker,
                                                  CallExpression *call,
                                                  size_t index);

static ASTNode *type_checker_c_slot(TypeChecker *checker, ASTNode *arg) {
  if (type_checker_is_slot_cast(arg)) {
    return arg;
  }
  CallExpression probe = {0};
  ASTNode *one[1] = {arg};
  probe.arguments = one;
  probe.argument_count = 1;
  if (!type_checker_check_c_variadic_argument(checker, &probe, 0)) {
    return NULL;
  }
  ASTNode *checked = one[0];
  Type *type = type_checker_infer_type(checker, checked);
  if (!type) {
    return NULL;
  }
  ASTNode *slot = type_checker_c_slot_value(checked, type);
  if (slot && !type_checker_infer_type(checker, slot)) {
    return NULL;
  }
  return slot;
}

static int type_checker_check_c_variadic_argument(TypeChecker *checker,
                                                  CallExpression *call,
                                                  size_t index) {
  ASTNode *arg = call->arguments[index];
  Type *arg_type = type_checker_infer_type(checker, arg);
  if (!arg_type) {
    return 0;
  }
  if (type_checker_c_variadic_scalar(arg_type) &&
      !(arg_type->kind == TYPE_FUNCTION_POINTER && arg_type->closure_env) &&
      !(arg_type->kind == TYPE_STRING && arg->type != AST_STRING_LITERAL)) {
    const char *promoted = type_checker_c_variadic_promotion(arg_type);
    if (!promoted) {
      return 1;
    }
    ASTNode *cast = ast_create_cast_expression(promoted, arg, arg->location);
    if (!cast) {
      return 0;
    }
    call->arguments[index] = cast;
    return type_checker_infer_type(checker, cast) != NULL;
  }
  char room[160];
  type_checker_set_error_at_location(
      checker, arg->location,
      "a C variadic argument passes a number, a pointer or a string literal; "
      "this one is '%s'",
      type_checker_spell_type(arg_type, room, sizeof(room)));
  checker->has_error = 1;
  return 0;
}

static int type_checker_check_call_arguments(TypeChecker *checker,
                                             ASTNode *expression,
                                             CallExpression *call,
                                             Symbol *func_symbol) {
if (func_symbol->data.function.is_variadic &&
    func_symbol->data.function.is_c_variadic &&
    func_symbol->data.function.parameter_count > 0) {
  size_t fixed = func_symbol->data.function.parameter_count - 1;
  for (size_t i = fixed; i < call->argument_count; i++) {
    ASTNode *slot = type_checker_c_slot(checker, call->arguments[i]);
    if (!slot) {
      return 0;
    }
    call->arguments[i] = slot;
  }
}
if (func_symbol->data.function.is_variadic &&
    func_symbol->data.function.parameter_count > 0) {
  return type_checker_check_gathered_arguments(checker, expression, call,
                                               func_symbol);
}
int c_variadic = func_symbol->data.function.is_c_variadic;
size_t fixed_count = func_symbol->data.function.parameter_count;
if (c_variadic ? call->argument_count < fixed_count
               : call->argument_count != fixed_count) {
  char error_msg[512];
  snprintf(error_msg, sizeof(error_msg),
           "Function '%s' expects %llu arguments, got %llu",
           call->function_name,
           (unsigned long long)func_symbol->data.function.parameter_count,
           (unsigned long long)call->argument_count);
  checker->has_error = 1;
  free(checker->error_message);
  checker->error_message = strdup(error_msg);
  if (checker->error_reporter) {
    SourceSpan span = source_span_from_location(
        expression->location, strlen(call->function_name));
    if (span.column > strlen(call->function_name))
      span.column -= strlen(call->function_name);
    span = error_reporter_span_snap_to_token(checker->error_reporter, span,
                                             call->function_name);
    error_reporter_add_error_with_span(checker->error_reporter,
                                       ERROR_SEMANTIC, span, error_msg);
    char label[128];
    snprintf(label, sizeof(label), "expected %llu argument%s, got %llu",
             (unsigned long long)func_symbol->data.function.parameter_count,
             func_symbol->data.function.parameter_count == 1 ? "" : "s",
             (unsigned long long)call->argument_count);
    error_reporter_set_last_label(checker->error_reporter, label);
    type_checker_note_declared_here(checker, func_symbol, "function");
  }
  return 0;
}

call->c_variadic_fixed = c_variadic ? (int)fixed_count + 1 : 0;
for (size_t i = fixed_count; c_variadic && i < call->argument_count; i++) {
  if (!type_checker_check_c_variadic_argument(checker, call, i)) {
    return 0;
  }
}

int argument_mismatched = 0;
for (size_t i = 0; i < fixed_count; i++) {
  checker->aggregate_target_type =
      func_symbol->data.function.parameter_types[i];
  Type *arg_type = type_checker_infer_type(checker, call->arguments[i]);
  checker->aggregate_target_type = NULL;
  if (!arg_type) {
    return 0;
  }
  if (type_checker_reject_comptime_escape(
          checker, call->arguments[i]->location, arg_type)) {
    return 0;
  }
  if (type_checker_refuse_tile_argument(checker, call->arguments[i], arg_type,
                                        call->function_name)) {
    return 0;
  }

  Type *param_type = func_symbol->data.function.parameter_types[i];
  int is_null_pointer_arg =
      type_checker_takes_null(param_type, call->arguments[i]);
  if (type_is_element_ref(arg_type) && call->function_name &&
      strcmp(call->function_name, "free") == 0) {
    is_null_pointer_arg = 1;
  }
  if (!is_null_pointer_arg &&
       !type_checker_is_assignable_from(checker, param_type, arg_type,
                                        call->arguments[i])) {
    type_checker_report_assign_mismatch(checker, call->arguments[i],
                                        call->arguments[i]->location,
                                        param_type, arg_type);
    if (func_symbol->data.function.parameter_names &&
        func_symbol->data.function.parameter_names[i] &&
        checker->error_reporter) {
      char label[512];
      char expected_room[160];
      char actual_room[160];
      snprintf(label, sizeof(label),
               "parameter '%s' expects '%s', this argument is '%s'",
               func_symbol->data.function.parameter_names[i],
               type_checker_spell_type(param_type, expected_room,
                                       sizeof(expected_room)),
               type_checker_spell_type(arg_type, actual_room,
                                       sizeof(actual_room)));
      error_reporter_set_last_label(checker->error_reporter, label);
    }
    if (!argument_mismatched) {
      type_checker_note_declared_here(checker, func_symbol, "function");
    }
    argument_mismatched = 1;
  }

}
if (argument_mismatched) {
  return 0;
}

type_checker_warn_recv_buffer_bounds(checker, call);
type_checker_check_call_loop_bounds(checker, call, func_symbol,
                                    expression->location);
  return 1;
}

static Type *type_checker_infer_constructor_call(TypeChecker *checker,
                                                 ASTNode *expression,
                                                 CallExpression *call,
                                                 Symbol *func_symbol,
                                                 Type *call_target);
static int type_checker_call_allowed_here(TypeChecker *checker,
                                          ASTNode *expression,
                                          CallExpression *call,
                                          Symbol *func_symbol);

static Type *type_checker_infer_user_call(TypeChecker *checker,
                                          ASTNode *expression,
                                          CallExpression *call,
                                          Type *call_target) {
  if (call && call->object) {
    if (!type_checker_desugar_struct_method_call(checker, expression, call)) {
      return NULL;
    }
    if (expression->type != AST_FUNCTION_CALL) {
      return type_checker_infer_type_internal(checker, expression);
    }
  }
  if (call && !type_checker_settle_overload(checker, expression, call)) {
    return NULL;
  }

  Symbol *func_symbol =
      symbol_table_lookup(checker->symbol_table, call->function_name);
  if (!func_symbol && !call->object) {
    func_symbol =
        type_checker_declare_gpu_intrinsic(checker, call->function_name);
  }
  if (!func_symbol) {
    type_checker_report_undefined_symbol(
        checker, expression->location,
        call->written_name ? call->written_name : call->function_name,
        "function");
    return NULL;
  }

  {
    int pointer_handled = 0;
    Type *through_pointer = type_checker_infer_fn_pointer_call(
        checker, expression, call, func_symbol, &pointer_handled);
    if (pointer_handled) {
      return through_pointer;
    }
  }

  if (func_symbol->kind == SYMBOL_TAGGED_ENUM_CONSTRUCTOR) {
    return type_checker_infer_constructor_call(checker, expression, call,
                                               func_symbol, call_target);
  }

  if (func_symbol->kind != SYMBOL_FUNCTION) {
    type_checker_report_not_function(checker, expression, call, func_symbol);
    return NULL;
  }

  if (!type_checker_call_allowed_here(checker, expression, call,
                                      func_symbol) ||
      !type_checker_check_call_arguments(checker, expression, call,
                                         func_symbol)) {
    return NULL;
  }

  return func_symbol->data.function.return_type;
}

static Type *type_checker_infer_constructor_call(TypeChecker *checker,
                                                 ASTNode *expression,
                                                 CallExpression *call,
                                                 Symbol *func_symbol,
                                                 Type *call_target) {
  func_symbol = type_checker_retarget_constructor(
      checker, func_symbol, call_target, call->function_name,
      &call->function_name);
  Type *enum_type = func_symbol->data.constructor.enum_type;
  Type *payload_type = func_symbol->data.constructor.payload_type;
  size_t expected_args = payload_type ? 1 : 0;

  if (payload_type && payload_type->variant_values >= 2 &&
      !(call->argument_count == 1 && call->arguments[0] &&
        call->arguments[0]->type == AST_AGGREGATE_LITERAL)) {
    if (call->argument_count != payload_type->variant_values) {
      type_checker_set_error_at_location(
          checker, expression->location,
          "'%s' carries %zu values, and this call passes %zu",
          call->function_name, payload_type->variant_values,
          call->argument_count);
      return NULL;
    }
    if (!type_checker_gather_variant_values(expression, call)) {
      type_checker_set_error_at_location(checker, expression->location,
                                         "Out of memory");
      return NULL;
    }
  }

  if (call->argument_count != expected_args) {
    char error_msg[512];
    snprintf(error_msg, sizeof(error_msg),
             "Constructor '%s' expects %llu arguments, got %llu",
             call->function_name, (unsigned long long)expected_args,
             (unsigned long long)call->argument_count);
    type_checker_set_error_at_location(checker, expression->location,
                                       error_msg);
    return NULL;
  }

  if (payload_type && call->argument_count == 1) {
    Type *saved_target = checker->aggregate_target_type;
    checker->aggregate_target_type = payload_type;
    Type *arg_type = type_checker_infer_type(checker, call->arguments[0]);
    checker->aggregate_target_type = saved_target;
    if (!arg_type) {
      return NULL;
    }
    if (!type_checker_is_assignable_from(checker, payload_type, arg_type,
                                         call->arguments[0])) {
      type_checker_report_assign_mismatch(checker, call->arguments[0],
                                          call->arguments[0]->location,
                                          payload_type, arg_type);
      return NULL;
    }
  }

  return enum_type;
}

static void type_checker_report_call_site(TypeChecker *checker,
                                          ASTNode *expression,
                                          const CallExpression *call,
                                          const char *message,
                                          const char *suggestion) {
  checker->has_error = 1;
  free(checker->error_message);
  checker->error_message = strdup(message);
  if (checker->error_reporter) {
    SourceSpan span = source_span_from_location(expression->location,
                                                strlen(call->function_name));
    span = error_reporter_span_snap_to_token(checker->error_reporter, span,
                                             call->function_name);
    error_reporter_add_error_with_span_and_suggestion(
        checker->error_reporter, ERROR_SEMANTIC, span, message, suggestion);
  }
}

static int type_checker_call_allowed_here(TypeChecker *checker,
                                          ASTNode *expression,
                                          CallExpression *call,
                                          Symbol *func_symbol) {
  FunctionDeclaration *caller =
      checker->current_function_decl && checker->current_function_decl->data
          ? (FunctionDeclaration *)checker->current_function_decl->data
          : NULL;
  char error_msg[256];
  if (func_symbol->is_kernel) {
    type_checker_set_error_at_location(
        checker, expression->location,
        "'%s' directly calls kernel '%s'; a kernel is launched with "
        "'dispatch'",
        checker->current_function && checker->current_function->name
            ? checker->current_function->name
            : "this module",
        func_symbol->name);
    return 0;
  }
  if (func_symbol->is_rule &&
      (!caller || (!caller->is_rule && !caller->meta_role))) {
    snprintf(error_msg, sizeof(error_msg),
             "'%s' is a %s: it runs while compiling and is not part of "
             "the program, so the program cannot call it",
             call->function_name,
             func_symbol->is_meta ? "metafunction" : "@rule");
    type_checker_report_call_site(
        checker, expression, call, error_msg,
        "move the shared logic into an ordinary function both can call");
    return 0;
  }
  return 1;
}

static int type_checker_layout_allocator_fits(TypeChecker *checker,
                                              const Type *allocated,
                                              SourceLocation location) {
  const char *named = allocated && allocated->meta_layout
                          ? allocated->meta_layout->allocator
                          : NULL;
  if (!named) {
    return 1;
  }
  Symbol *allocator = symbol_table_lookup(checker->symbol_table, named);
  int is_function = allocator && allocator->kind == SYMBOL_FUNCTION;
  Type **params =
      is_function ? allocator->data.function.parameter_types : NULL;
  Type *returned = is_function ? allocator->data.function.return_type : NULL;
  if (params && returned && allocator->data.function.parameter_count == 2 &&
      params[0]->kind == TYPE_INT64 && params[1]->kind == TYPE_INT64 &&
      returned->kind != TYPE_VOID &&
      returned->size == mtlc_target_pointer_bytes()) {
    return 1;
  }
  char error_msg[400];
  snprintf(error_msg, sizeof(error_msg),
           "The layout of '%s' allocates with '%s', which must be "
           "'fn %s(bytes: int64, align: int64) -> cstring' and return "
           "zeroed memory",
           allocated->name, named, named);
  error_reporter_add_error(checker->error_reporter, ERROR_SEMANTIC, location,
                           error_msg);
  error_reporter_set_last_code(checker->error_reporter, "L0001");
  checker->has_error = 1;
  return 0;
}

static Type *type_checker_infer_layout_call(TypeChecker *checker,
                                            ASTNode *expression,
                                            CallExpression *call) {
  const Type *subject = type_checker_layout_subject(checker, call->object);
  int allocates = strcmp(call->function_name, "allocate") == 0;
  if (!allocates && strcmp(call->function_name, "bytes") != 0) {
    type_checker_set_error_at_location(
        checker, expression->location,
        "a layout answers '.size', '.align', '.regions', '.bytes(n)' and "
        "'.allocate(bytes)'; '%s' is not one of them",
        call->function_name);
    return NULL;
  }
  if (call->argument_count != 1) {
    type_checker_set_error_at_location(
        checker, expression->location, "'.%s' takes one argument, the %s",
        call->function_name, allocates ? "bytes to take" : "element count");
    return NULL;
  }
  Type *given = type_checker_infer_type(checker, call->arguments[0]);
  if (!given) {
    return NULL;
  }
  if (!type_checker_is_integer_type(given)) {
    type_checker_set_error_at_location(
        checker, call->arguments[0]->location,
        "'.%s' takes an integer, and this is '%s'", call->function_name,
        given->name ? given->name : "?");
    return NULL;
  }
  if (subject->size == 0) {
    type_checker_set_error_at_location(
        checker, expression->location, "'%s' has no size to allocate",
        subject->name ? subject->name : "?");
    return NULL;
  }
  if (!allocates) {
    return checker->builtin_int64;
  }
  return type_checker_layout_allocator_fits(checker, subject,
                                            expression->location)
             ? checker->builtin_rawptr
             : NULL;
}

static Type *type_checker_infer_call(TypeChecker *checker,
                                  ASTNode *expression,
                                  int *handled) {
  *handled = 1;
  switch (expression->type) {
  case AST_FUNCTION_CALL: {
    Type *call_target = checker->aggregate_target_type;
    checker->aggregate_target_type = NULL;
    CallExpression *call = (CallExpression *)expression->data;
    if (call && call->function_name &&
        type_checker_layout_subject(checker, call->object)) {
      return type_checker_infer_layout_call(checker, expression, call);
    }
    {
      int tile_handled = 0;
      Type *tile_result =
          type_checker_tile_builtin(checker, expression, call, &tile_handled);
      if (tile_handled) {
        return tile_result;
      }
    }
    if (call && call->function_name) {
      int builtin_handled = 0;
      Type *builtin = type_checker_infer_named_builtin(
          checker, expression, call, &builtin_handled);
      if (builtin_handled) {
        return builtin;
      }
    }

    {
      int handled = 0;
      int layout_handled = 0;
      Type *layout_result = type_checker_layout_copy_builtin(
          checker, expression, call, &layout_handled);
      if (layout_handled) {
        return layout_result;
      }

      Type *index_type = type_checker_gpu_index_builtin(
          checker, expression, call, &handled);
      if (handled) return index_type;
    }

    {
      int handled = 0;
      Type *atomic_type = type_checker_atomic_builtin(
          checker, expression, call, &handled);
      if (handled) return atomic_type;
    }

    {
      int handled = 0;
      Type *async_type = type_checker_async_copy_builtin(
          checker, expression, call, &handled);
      if (handled) return async_type;
    }

    {
      int handled = 0;
      Type *transfer_type = type_checker_tensor_transfer_builtin(
          checker, expression, call, &handled);
      if (handled) return transfer_type;
    }

    {
      int handled = 0;
      Type *tensor_type = type_checker_tensor_mma_builtin(
          checker, expression, call, &handled);
      if (handled) return tensor_type;
    }

    {
      int handled = 0;
      Type *epilogue_type = type_checker_tensor_epilogue_builtin(
          checker, expression, call, &handled);
      if (handled) return epilogue_type;
    }

    {
      int handled = 0;
      Type *scale_type = type_checker_tensor_scale_rows_builtin(
          checker, expression, call, &handled);
      if (handled) return scale_type;
    }

    {
      int handled = 0;
      Type *subgroup_type = type_checker_subgroup_builtin(
          checker, expression, call, &handled);
      if (handled) return subgroup_type;
    }

    {
      int handled = 0;
      Type *marked_type = type_checker_uniform_mark_builtin(
          checker, expression, call, &handled);
      if (handled) return marked_type;
    }

    if (call && call->object && call->object->type == AST_IDENTIFIER &&
        call->function_name) {
      Identifier *recv_id = (Identifier *)call->object->data;
      if (recv_id && recv_id->name) {
        Symbol *recv_sym = type_checker_resolve_identifier(checker, recv_id);
        if (!recv_sym && type_checker_report_generic_enum_owner(
                             checker, call->object, call->function_name)) {
          return NULL;
        }
        if (recv_sym && recv_sym->kind == SYMBOL_ENUM) {
          const char *enum_name =
              recv_sym->type && recv_sym->type->name ? recv_sym->type->name
                                                     : recv_sym->name;
          size_t qualified_len =
              strlen(enum_name) + 2 + strlen(call->function_name) + 1;
          char *qualified = malloc(qualified_len);
          if (!qualified) {
            return NULL;
          }
          snprintf(qualified, qualified_len, "%s__%s", enum_name,
                   call->function_name);
          if (symbol_table_lookup(checker->symbol_table, qualified)) {
            if (!string_is_interned(call->function_name)) {
              free(call->function_name);
            }
            call->function_name = (char *)string_intern(qualified);
          } else if (!symbol_table_lookup(checker->symbol_table,
                                          call->function_name) &&
                     recv_sym->type) {
            free(qualified);
            type_checker_report_missing_variant(checker, expression->location,
                                                recv_sym->type, enum_name,
                                                call->function_name);
            return NULL;
          }
          free(qualified);
          call->object = NULL;
        }
      }
    }

    return type_checker_infer_user_call(checker, expression, call,
                                       call_target);
  }

  default:
    *handled = 0;
    break;
  }
  return NULL;
}

static Type *type_checker_infer_indirect_call(TypeChecker *checker,
                                  ASTNode *expression,
                                  int *handled) {
  *handled = 1;
  switch (expression->type) {
  case AST_FUNC_PTR_CALL: {
    FuncPtrCall *fp_call = (FuncPtrCall *)expression->data;
    if (!fp_call || !fp_call->function) {
      type_checker_set_error_at_location(checker, expression->location,
                                         "Invalid function pointer call");
      return NULL;
    }

    Type *func_type = type_checker_infer_type(checker, fp_call->function);
    if (!func_type) {
      return NULL;
    }

    if (func_type->kind != TYPE_FUNCTION_POINTER &&
        fp_call->function->type == AST_IDENTIFIER) {
      Identifier *id = (Identifier *)fp_call->function->data;
      Symbol *sym = type_checker_resolve_identifier(checker, id);
      if (sym && sym->kind == SYMBOL_FUNCTION) {
        Type **param_types = sym->data.function.parameter_types;
        size_t param_count = sym->data.function.parameter_count;
        Type *return_type = sym->data.function.return_type;
        if (!return_type)
          return_type = checker->builtin_void;
        func_type =
            type_create_function_pointer(param_types, param_count, return_type);
        if (!func_type) {
          type_checker_set_error_at_location(
              checker, expression->location,
              "Failed to create function pointer type");
          return NULL;
        }
        func_type->fn_c_variadic = sym->data.function.is_c_variadic &&
                                   !sym->data.function.is_variadic;
      }
    }

    if (func_type->kind != TYPE_FUNCTION_POINTER) {
      type_checker_report_uncallable(checker, expression, fp_call->function,
                                     func_type);
      return NULL;
    }
    fp_call->effect_signature = func_type->fn_effect_signature;

    size_t fixed = func_type->fn_param_count;
    int c_variadic = func_type->fn_c_variadic;
    if (c_variadic ? fp_call->argument_count < fixed
                   : fp_call->argument_count != fixed) {
      char error_msg[512];
      snprintf(error_msg, sizeof(error_msg),
               "Function pointer expects %s%llu arguments, got %llu",
               c_variadic ? "at least " : "", (unsigned long long)fixed,
               (unsigned long long)fp_call->argument_count);
      type_checker_set_error_at_location(checker, expression->location,
                                         error_msg);
      return NULL;
    }

    for (size_t i = fixed; c_variadic && i < fp_call->argument_count; i++) {
      CallExpression probe = {0};
      probe.arguments = fp_call->arguments;
      probe.argument_count = fp_call->argument_count;
      if (!type_checker_check_c_variadic_argument(checker, &probe, i)) {
        return NULL;
      }
    }

    for (size_t i = 0; i < fixed; i++) {
      Type *arg_type = type_checker_infer_type(checker, fp_call->arguments[i]);
      if (!arg_type) {
        return NULL;
      }

      Type *param_type = func_type->fn_param_types[i];
      int is_null_pointer_arg =
          type_checker_takes_null(param_type, fp_call->arguments[i]);
      if (!is_null_pointer_arg &&
          !type_checker_is_assignable_from(checker, param_type, arg_type,
                                           fp_call->arguments[i])) {
        type_checker_report_assign_mismatch(checker, fp_call->arguments[i],
                                            fp_call->arguments[i]->location,
                                            param_type, arg_type);
        return NULL;
      }
    }

    return func_type->fn_return_type;
  }

  default:
    *handled = 0;
    break;
  }
  return NULL;
}

static Type *type_checker_infer_enum_member(TypeChecker *checker,
                                            ASTNode *expression,
                                            MemberAccess *member,
                                            int *handled) {
  *handled = 1;
  if (member->object && member->object->type == AST_IDENTIFIER) {
    Identifier *obj_id = (Identifier *)member->object->data;
    if (obj_id && obj_id->name) {
      Symbol *enum_sym = type_checker_resolve_identifier(checker, obj_id);
      if (enum_sym && enum_sym->kind == SYMBOL_ENUM && enum_sym->type) {
        Type *enum_ty = enum_sym->type;
        if (enum_ty->kind == TYPE_ENUM) {
          for (size_t i = 0; i < enum_ty->enum_member_count; i++) {
            if (enum_ty->enum_member_names[i] &&
                strcmp(enum_ty->enum_member_names[i], member->member) == 0) {
              return enum_ty;
            }
          }
          type_checker_report_missing_variant(checker, expression->location,
                                              enum_ty, obj_id->name,
                                              member->member);
          return NULL;
        }
        if (enum_ty->kind == TYPE_TAGGED_ENUM) {
          for (size_t i = 0; i < enum_ty->tagged_variant_count; i++) {
            if (enum_ty->tagged_variant_names &&
                enum_ty->tagged_variant_names[i] &&
                strcmp(enum_ty->tagged_variant_names[i], member->member) ==
                    0) {
              return enum_ty;
            }
          }
          type_checker_report_missing_variant(checker, expression->location,
                                              enum_ty, obj_id->name,
                                              member->member);
          return NULL;
        }
      }
      if (!enum_sym && type_checker_report_generic_enum_owner(
                           checker, member->object, member->member)) {
        return NULL;
      }
    }
  }
  *handled = 0;
  return NULL;
}

static Type *type_checker_infer_type_query(TypeChecker *checker,
                                           ASTNode *expression,
                                           MemberAccess *member,
                                           Type *object_type,
                                           int *handled) {
  *handled = 1;
  if (object_type && object_type->kind == TYPE_TYPE) {
    ComptimeValue owner = comptime_none();
    if (!type_checker_eval_comptime(checker, member->object, &owner) ||
        owner.kind != COMPTIME_TYPE_REF) {
      type_checker_set_error_at_location(
          checker, expression->location,
          "field access on 'Type' requires a compile-time type value");
      return NULL;
    }
    Type *referred =
        type_checker_type_from_index(checker, owner.as.type_ref.type_index);
    if (!referred) {
      type_checker_set_error_at_location(
          checker, expression->location,
          "field access on 'Type' refers to an unknown type");
      return NULL;
    }
    int field_index = type_get_field_index(referred, member->member);
    if (field_index >= 0) {
      return type_checker_field_value(checker, referred,
                                      (uint32_t)field_index, expression);
    }
    if (!type_checker_type_member_exists(member->member)) {
      type_checker_set_error_at_location(
          checker, expression->location,
          "type '%s' has no field or query '%s'; a Type answers 'kind', "
          "'name', 'size', 'align', 'fields', 'variants', 'pointee', "
          "'element', 'len' and 'owns'",
          referred->name ? referred->name : "<anonymous>", member->member);
      return NULL;
    }
    ComptimeValue queried = comptime_none();
    if (!type_checker_eval_type_member(checker, owner, member->member,
                                       &queried)) {
      type_checker_set_error_at_location(
          checker, expression->location,
          "type '%s' cannot answer '.%s'",
          referred->name ? referred->name : "<anonymous>", member->member);
      return NULL;
    }
    if (strcmp(member->member, "kind") == 0) {
      return type_checker_kind_result(checker, queried, expression);
    }
    return type_checker_comptime_result(checker, queried, expression);
  }
  *handled = 0;
  return NULL;
}

static int type_checker_reject_arrow_on_value(TypeChecker *checker,
                                              ASTNode *expression,
                                              MemberAccess *member) {
  ASTNode *object = member->object;
  if (!object || object->type != AST_UNARY_EXPRESSION || !object->data ||
      object->location.line != expression->location.line ||
      object->location.column != expression->location.column) {
    return 0;
  }
  UnaryExpression *deref = (UnaryExpression *)object->data;
  if (!deref->operator || strcmp(deref->operator, "*") != 0 ||
      !deref->operand) {
    return 0;
  }
  Type *operand_type = type_checker_infer_type(checker, deref->operand);
  if (!operand_type || operand_type->kind == TYPE_POINTER ||
      type_is_element_ref(operand_type)) {
    return 0;
  }
  const char *name = type_checker_simple_name(deref->operand);
  char message[512];
  char help[512];
  snprintf(message, sizeof(message),
           "'->' reads through a pointer, but %s%s%s is a value of type '%s'",
           name ? "'" : "", name ? name : "this", name ? "'" : "",
           operand_type->name ? operand_type->name : "?");
  snprintf(help, sizeof(help), "use '.' on a value: %s.%s",
           name ? name : "value", member->member ? member->member : "field");
  type_checker_error_help(checker, expression->location, "->", message,
                          "not a pointer", help);
  return 1;
}

static void type_checker_report_not_function(TypeChecker *checker,
                                             ASTNode *expression,
                                             CallExpression *call,
                                             Symbol *func_symbol) {
  int is_struct = func_symbol->kind == SYMBOL_STRUCT;
  const char *symbol_type = (func_symbol->kind == SYMBOL_VARIABLE ||
                             func_symbol->kind == SYMBOL_PARAMETER)
                                ? "variable"
                            : is_struct ? "struct"
                                        : "symbol";
  char error_msg[512];
  char help[768];
  help[0] = '\0';
  snprintf(error_msg, sizeof(error_msg), "'%s' is a %s, not a function",
           call->function_name, symbol_type);
  if (is_struct) {
    type_checker_struct_literal_example(func_symbol->type, call->function_name,
                                        help, sizeof(help));
  }
  type_checker_error_help(checker, expression->location, call->function_name,
                          error_msg,
                          is_struct ? "a struct is built with a literal"
                                    : "not callable",
                          help[0] ? help : NULL);
}

static Type *type_checker_infer_row_member(TypeChecker *checker,
                                           ASTNode *expression,
                                           MemberAccess *member) {
  ComptimeValue row = comptime_none();
  ComptimeValue answered = comptime_none();
  if (!type_checker_eval_comptime(checker, member->object, &row) ||
      row.kind != COMPTIME_ROW) {
    type_checker_set_error_at_location(
        checker, expression->location,
        "'.%s' needs a compile-time table row on its left", member->member);
    return NULL;
  }
  if (!type_checker_row_member_exists(checker, row, member->member)) {
    type_checker_set_error_at_location(
        checker, expression->location,
        "this table's rows have no column '%s'", member->member);
    return NULL;
  }
  if (!type_checker_eval_row_member(checker, row, member->member,
                                    &answered)) {
    type_checker_set_error_at_location(
        checker, expression->location,
        "column '%s' of this row is not a compile-time constant",
        member->member);
    return NULL;
  }
  Type *row_type = type_checker_type_from_index(checker, row.as.row.type_index);
  Type *column_type = row_type && strcmp(member->member, "index") != 0
                          ? type_get_field_type(row_type, member->member)
                          : NULL;
  Type *folded = type_checker_comptime_result(checker, answered, expression);
  if (folded && answered.kind == COMPTIME_INT && column_type &&
      type_checker_is_integer_type(column_type)) {
    return column_type;
  }
  return folded;
}

static void type_checker_report_missing_field(TypeChecker *checker,
                                              ASTNode *expression,
                                              MemberAccess *member,
                                              Type *object_type) {
  char error_msg[512];
  char help[512];
  char method[256];
  snprintf(method, sizeof(method), "%s_%s",
           object_type->name ? object_type->name : "", member->member);
  Symbol *as_method = object_type->kind == TYPE_STRUCT
                          ? symbol_table_lookup(checker->symbol_table, method)
                          : NULL;
  snprintf(error_msg, sizeof(error_msg), "'%s' has no field '%s'",
           object_type->name, member->member);
  if (as_method && as_method->kind == SYMBOL_FUNCTION) {
    snprintf(help, sizeof(help),
             "'%s' is a method; call it with parentheses: .%s()",
             member->member, member->member);
  } else {
    type_checker_describe_fields(object_type, member->member, help,
                                 sizeof(help));
  }
  type_checker_error_help(checker, expression->location, member->member,
                          error_msg, "no such field", help);
}

static Type *type_checker_fold_array_length(TypeChecker *checker,
                                            ASTNode *expression,
                                            Type *array_type) {
  ASTNode *count = ast_create_number_literal(
      (long long)array_type->array_size, expression->location, 10);
  ASTNode *cast = count ? ast_create_cast_expression("int64", count,
                                                     expression->location)
                        : NULL;
  if (!cast) {
    type_checker_set_error_at_location(checker, expression->location,
                                       "Out of memory");
    return NULL;
  }
  expression->type = cast->type;
  expression->data = cast->data;
  expression->children = cast->children;
  expression->child_count = cast->child_count;
  expression->child_capacity = cast->child_capacity;
  expression->child_capacity_owner = cast->child_capacity_owner;
  expression->resolved_type = NULL;
  return type_checker_infer_type(checker, expression);
}

static Type *type_checker_member_of_non_struct(TypeChecker *checker,
                                               ASTNode *expression,
                                               MemberAccess *member,
                                               Type *object_type) {
  int is_array = object_type->kind == TYPE_ARRAY;
  const char *name = member->member ? member->member : "";
  if (is_array && strcmp(name, "length") == 0 && object_type->array_size > 0) {
    return type_checker_fold_array_length(checker, expression, object_type);
  }
  char error_msg[512];
  if (is_array && (strcmp(name, "len") == 0 || strcmp(name, "size") == 0 ||
                   strcmp(name, "count") == 0)) {
    snprintf(error_msg, sizeof(error_msg),
             "'%s' has no field '%s'; its length is `.length`",
             object_type->name, name);
  } else if (is_array) {
    snprintf(error_msg, sizeof(error_msg),
             "'%s' is an array; it answers `.length` and indexing, and has no "
             "field '%s'",
             object_type->name, name);
  } else {
    snprintf(error_msg, sizeof(error_msg),
             "'%s' has no fields, so '.%s' cannot be read from it",
             object_type->name, name);
  }
  type_checker_set_error_at_location(checker, expression->location, error_msg);
  return NULL;
}

static Type *type_checker_infer_member(TypeChecker *checker,
                                  ASTNode *expression,
                                  int *handled) {
  *handled = 1;
  switch (expression->type) {
  case AST_MEMBER_ACCESS: {
    MemberAccess *member = (MemberAccess *)expression->data;

    {
      int enum_handled = 0;
      Type *variant = type_checker_infer_enum_member(checker, expression,
                                                     member, &enum_handled);
      if (enum_handled) {
        return variant;
      }
    }

    if (type_checker_reject_arrow_on_value(checker, expression, member)) {
      return NULL;
    }
    if (type_checker_layout_subject(checker, member->object)) {
      ComptimeValue answered = comptime_none();
      if (!type_checker_eval_comptime(checker, expression, &answered)) {
        type_checker_set_error_at_location(
            checker, expression->location,
            "a layout answers '.size', '.align', '.regions', '.bytes(n)' and "
            "'.allocate(bytes)'; '%s' is not one of them",
            member->member);
        return NULL;
      }
      return type_checker_comptime_result(checker, answered, expression);
    }
    Type *object_type = type_checker_infer_type(checker, member->object);
    if (object_type && object_type->kind == TYPE_POINTER &&
        object_type->base_type) {
      object_type = object_type->base_type;
    }
    if (type_is_element_ref(object_type) && member->member &&
        strncmp(member->member, "__", 2) != 0) {
      object_type = object_type->base_type;
    }
    {
      int query_handled = 0;
      Type *queried = type_checker_infer_type_query(
          checker, expression, member, object_type, &query_handled);
      if (query_handled) {
        return queried;
      }
    }
    if (object_type && object_type->kind == TYPE_SEQUENCE) {
      ComptimeValue answered = comptime_none();
      if (!type_checker_eval_comptime(checker, expression, &answered)) {
        type_checker_set_error_at_location(
            checker, expression->location,
            "a compile-time sequence answers only '.length'; '%s' is not a "
            "query",
            member->member);
        return NULL;
      }
      return type_checker_comptime_result(checker, answered, expression);
    }
    if (object_type && object_type == checker->builtin_row) {
      return type_checker_infer_row_member(checker, expression, member);
    }
    if (object_type && object_type->kind == TYPE_FIELD) {
      if (!type_checker_field_member_exists(member->member)) {
        type_checker_set_error_at_location(
            checker, expression->location,
            "'Field' has no member '%s'; a field has 'name', 'type', "
            "'offset' and 'index', and an enum variant has 'name', 'type', "
            "'value', 'carries' and 'index'. Ask '.type' about the type, for "
            "example '%s.type.size'",
            member->member,
            member->object && member->object->type == AST_IDENTIFIER &&
                    member->object->data
                ? ((Identifier *)member->object->data)->name
                : "field");
        return NULL;
      }
      ComptimeValue value = comptime_none();
      if (!type_checker_eval_comptime(checker, expression, &value)) {
        type_checker_set_error_at_location(
            checker, expression->location,
            "'.%s' needs a compile-time Field on its left", member->member);
        return NULL;
      }
      return type_checker_comptime_result(checker, value,
                                          expression);
    }
    if (object_type && (object_type->kind == TYPE_STRUCT ||
                        object_type->kind == TYPE_STRING ||
                        object_type->kind == TYPE_SLICE)) {
      Type *field_type = type_get_field_type(object_type, member->member);
      if (!field_type) {
        type_checker_report_missing_field(checker, expression, member,
                                          object_type);
      }
      return field_type;
    }
    if (object_type) {
      return type_checker_member_of_non_struct(checker, expression, member,
                                               object_type);
    }
    return NULL;
  }

  default:
    *handled = 0;
    break;
  }
  return NULL;
}

static Type *type_checker_index_sequence(TypeChecker *checker,
                                         ASTNode *expression) {
  ComptimeValue element = comptime_none();
  if (!type_checker_eval_comptime(checker, expression, &element)) {
    type_checker_set_error_at_location(
        checker, expression->location,
        "a compile-time sequence needs a constant index that is in range");
    return NULL;
  }
  return type_checker_comptime_result(checker, element, expression);
}

static Type *type_checker_widen_enum_index(TypeChecker *checker,
                                           ASTNode *expression,
                                           ArrayIndexExpression *idx) {
  ASTNode *variant = idx->index;
  ASTNode *widened =
      ast_create_cast_expression("int64", variant, variant->location);
  if (!widened) {
    return NULL;
  }
  for (size_t i = 0; i < expression->child_count; i++) {
    if (expression->children[i] == variant) {
      expression->children[i] = widened;
      break;
    }
  }
  idx->index = widened;
  return type_checker_infer_type(checker, widened);
}

static int type_checker_check_index_operand(TypeChecker *checker,
                                            ASTNode *expression,
                                            ArrayIndexExpression *idx,
                                            Type *array_type) {
  Type *index_type = type_checker_infer_type(checker, idx->index);
  if (!index_type ||
      type_checker_reject_comptime_escape(checker, idx->array->location,
                                          array_type) ||
      type_checker_reject_comptime_escape(checker, idx->index->location,
                                          index_type)) {
    return 0;
  }
  if (index_type->kind == TYPE_ENUM) {
    index_type = type_checker_widen_enum_index(checker, expression, idx);
    if (!index_type) {
      return 0;
    }
  }
  if (!type_checker_is_integer_type(index_type)) {
    type_checker_report_type_mismatch(checker, idx->index->location,
                                      "integer type", index_type->name);
    return 0;
  }
  return 1;
}

static Type *type_checker_index_static_view(TypeChecker *checker,
                                            ASTNode *expression,
                                            ArrayIndexExpression *idx,
                                            Type *view) {
  const char *name = view->name ? view->name : "the view";
  size_t rank = type_view_rank(view);
  size_t depth = 0;
  for (ASTNode *scan = idx->array; scan && scan->type == AST_INDEX_EXPRESSION;
       depth++) {
    scan = ((ArrayIndexExpression *)scan->data)->array;
  }
  if (depth >= rank) {
    type_checker_set_error_at_location(
        checker, expression->location,
        "'%s' has %zu dimensions and this is index %zu", name, rank,
        depth + 1);
    return NULL;
  }
  if (!type_checker_static_view_index_is_bounded(checker, idx->index,
                                                 view->view_extents[depth])) {
    type_checker_set_error_at_location(
        checker, idx->index->location,
        "this index is not bounded to 0..%zu, which '%s' is; give it a "
        "declared type, test it, or write a constant",
        view->view_extents[depth] - 1, name);
    return NULL;
  }
  return depth + 1 < rank ? view : view->base_type;
}

static Type *type_checker_index_slice(TypeChecker *checker,
                                      ASTNode *expression,
                                      ArrayIndexExpression *idx, Type *slice) {
  if (slice->view_extents[0] > 0) {
    return type_checker_index_static_view(checker, expression, idx, slice);
  }
  if (type_view_rank(slice) > 1) {
    return type_checker_view_of(checker, slice->base_type,
                                type_view_rank(slice) - 1);
  }
  return slice->base_type;
}

static Type *type_checker_index_pointer(TypeChecker *checker,
                                        ASTNode *expression,
                                        ArrayIndexExpression *idx,
                                        Type *pointer) {
  if (type_checker_is_rawptr_type(pointer) &&
      type_checker_reject_rawptr_element_use(checker, expression->location,
                                             "index")) {
    return NULL;
  }
  if (type_checker_is_null_pointer_constant(idx->array)) {
    type_checker_set_error_at_location(checker, idx->array->location,
                                       "Null pointer dereference");
    return NULL;
  }
  return pointer->base_type;
}

static Type *type_checker_index_array(TypeChecker *checker,
                                      ArrayIndexExpression *idx, Type *array) {
  long long index = 0;
  if (type_checker_eval_integer_constant(idx->index, &index) &&
      (index < 0 ||
       (unsigned long long)index >= (unsigned long long)array->array_size)) {
    type_checker_report_index_out_of_bounds(checker, idx->index->location,
                                            index, array);
    return NULL;
  }
  return array->base_type;
}

static Type *type_checker_index_element(TypeChecker *checker,
                                        ASTNode *expression,
                                        ArrayIndexExpression *idx,
                                        Type *indexed) {
  if (indexed->kind != TYPE_SLICE && type_is_element_ref(indexed)) {
    return indexed->base_type;
  }
  switch (indexed->kind) {
  case TYPE_SLICE:
  case TYPE_ARRAY:
  case TYPE_POINTER:
    break;
  case TYPE_STRING:
    return checker->builtin_char;
  default:
    type_checker_set_error_at_location(checker, expression->location,
                                       "Cannot index non-array type '%s'",
                                       indexed->name);
    return NULL;
  }
  if (!indexed->base_type) {
    type_checker_set_error_at_location(checker, expression->location,
                                       "Indexed type has no element type");
    return NULL;
  }
  if (indexed->kind == TYPE_SLICE) {
    return type_checker_index_slice(checker, expression, idx, indexed);
  }
  return indexed->kind == TYPE_POINTER
             ? type_checker_index_pointer(checker, expression, idx, indexed)
             : type_checker_index_array(checker, idx, indexed);
}

static Type *type_checker_infer_index(TypeChecker *checker,
                                  ASTNode *expression,
                                  int *handled) {
  ArrayIndexExpression *idx = (ArrayIndexExpression *)expression->data;
  Type *array_type;
  *handled = expression->type == AST_INDEX_EXPRESSION;
  if (!*handled) {
    return NULL;
  }
  if (!idx || !idx->array || !idx->index) {
    type_checker_set_error_at_location(checker, expression->location,
                                       "Invalid array indexing expression");
    return NULL;
  }
  array_type = type_checker_infer_type(checker, idx->array);
  if (!array_type) {
    return NULL;
  }
  if (type_checker_is_tile(array_type)) {
    type_checker_set_error_at_location(
        checker, expression->location,
        "'%s' is spread over a subgroup's registers and has no element "
        "address; work on every element with tile_row, tile_col and "
        "select",
        array_type->name);
    return NULL;
  }
  if (array_type->kind == TYPE_SEQUENCE) {
    return type_checker_index_sequence(checker, expression);
  }
  if (!type_checker_check_index_operand(checker, expression, idx,
                                        array_type)) {
    return NULL;
  }
  return type_checker_index_element(checker, expression, idx, array_type);
}

static Type *type_checker_infer_allocation(TypeChecker *checker,
                                  ASTNode *expression,
                                  int *handled) {
  *handled = 1;
  switch (expression->type) {
  case AST_ASSIGNMENT: {
    Assignment *assignment = (Assignment *)expression->data;
    if (assignment && assignment->value) {
      return type_checker_infer_type(checker, assignment->value);
    }
    return NULL;
  }

  case AST_NEW_EXPRESSION: {
    NewExpression *new_expr = (NewExpression *)expression->data;
    if (new_expr && new_expr->type_name) {
      type_checker_bake_local_sizes(checker, &new_expr->type_name);
      const Type *allocated =
          type_checker_get_type_by_name(checker, new_expr->type_name);
      if (!type_checker_layout_allocator_fits(checker, allocated,
                                              expression->location)) {
        return NULL;
      }
      if (type_checker_refuse_zero_start(checker, expression->location,
                                         allocated, "memory from 'new'")) {
        return NULL;
      }
    }
    if (!new_expr || !new_expr->type_name) {
      type_checker_set_error_at_location(checker, expression->location,
                                         "Invalid 'new' expression");
      return NULL;
    }

    if (new_expr->count) {
      Type *element =
          type_checker_get_type_by_name(checker, new_expr->type_name);
      Type *count_type = type_checker_infer_type(checker, new_expr->count);
      if (!element) {
        type_checker_set_error_at_location(
            checker, expression->location,
            "Unknown type '%s' in 'new %s[...]'", new_expr->type_name,
            new_expr->type_name);
        return NULL;
      }
      if (element->size == 0) {
        type_checker_set_error_at_location(
            checker, expression->location,
            "'%s' has no size, so 'new %s[...]' has nothing to allocate",
            new_expr->type_name, new_expr->type_name);
        return NULL;
      }
      if (!count_type) {
        return NULL;
      }
      if (!type_checker_is_integer_type(count_type)) {
        type_checker_report_type_mismatch(checker, new_expr->count->location,
                                          "integer type", count_type->name);
        return NULL;
      }
      for (size_t i = 0; i < new_expr->extent_count; i++) {
        Type *extent_type =
            type_checker_infer_type(checker, new_expr->extents[i]);
        if (!extent_type) {
          return NULL;
        }
        if (!type_checker_is_integer_type(extent_type)) {
          type_checker_report_type_mismatch(checker,
                                            new_expr->extents[i]->location,
                                            "integer type", extent_type->name);
          return NULL;
        }
      }
      if (new_expr->extent_count > 0) {
        return type_checker_view_of(checker, element,
                                    new_expr->extent_count + 1);
      }
      return type_checker_slice_of(checker, element);
    }

    Symbol *type_symbol =
        symbol_table_lookup(checker->symbol_table, new_expr->type_name);
    if (!type_symbol || type_symbol->kind != SYMBOL_STRUCT) {
      Type *allocated =
          type_checker_get_type_by_name(checker, new_expr->type_name);
      if (!allocated) {
        type_checker_set_error_at_location(
            checker, expression->location,
            "Unknown type '%s' in 'new %s'", new_expr->type_name,
            new_expr->type_name);
        return NULL;
      }
      if (allocated->size == 0 || allocated->kind == TYPE_VOID) {
        type_checker_set_error_at_location(
            checker, expression->location,
            "'%s' has no size, so 'new %s' has nothing to allocate",
            new_expr->type_name, new_expr->type_name);
        return NULL;
      }
    }

    size_t pointer_name_len = strlen(new_expr->type_name) + 2;
    char *pointer_name = malloc(pointer_name_len);
    if (!pointer_name) {
      type_checker_set_error_at_location(checker, expression->location,
                                         "Memory allocation failed");
      return NULL;
    }
    snprintf(pointer_name, pointer_name_len, "%s*", new_expr->type_name);

    Type *pointer_type = type_checker_get_type_by_name(checker, pointer_name);
    free(pointer_name);
    if (!pointer_type) {
      type_checker_set_error_at_location(checker, expression->location,
                                         "Failed to resolve pointer type");
      return NULL;
    }

    return pointer_type;
  }

  default:
    *handled = 0;
    break;
  }
  return NULL;
}

static Type *type_checker_infer_cast(TypeChecker *checker,
                                  ASTNode *expression,
                                  int *handled) {
  *handled = 1;
  switch (expression->type) {
  case AST_CAST_EXPRESSION: {
    CastExpression *cast_expr = (CastExpression *)expression->data;
    if (!cast_expr || !cast_expr->type_name || !cast_expr->operand) {
      type_checker_set_error_at_location(checker, expression->location,
                                         "Invalid cast expression");
      return NULL;
    }

    type_checker_bake_local_sizes(checker, &cast_expr->type_name);
    Type *target_type =
        type_checker_get_type_by_name(checker, cast_expr->type_name);
    if (!target_type) {
      type_checker_set_error_at_location(checker, expression->location,
                                         "Unknown target type for cast");
      return NULL;
    }
    if (type_checker_reject_no_runtime_repr(checker, expression->location,
                                            target_type)) {
      return NULL;
    }

    Type *operand_type = NULL;
    if (cast_expr->operand->type == AST_AGGREGATE_LITERAL) {
      Type *saved_target = checker->aggregate_target_type;
      checker->aggregate_target_type = target_type;
      operand_type = type_checker_infer_type(checker, cast_expr->operand);
      checker->aggregate_target_type = saved_target;
    } else {
      operand_type = type_checker_infer_type(checker, cast_expr->operand);
    }
    if (!operand_type) {
      return NULL;
    }
    if (type_checker_reject_comptime_escape(checker, cast_expr->operand->location,
                                            operand_type)) {
      return NULL;
    }

    if (operand_type->kind == TYPE_POINTER &&
        target_type->kind == TYPE_SLICE && target_type->view_extents[0] &&
        !type_checker_is_tile(target_type)) {
      return type_checker_view_cast(checker, expression, cast_expr->operand,
                                    operand_type, target_type);
    }
    if (type_checker_is_tile(operand_type) ||
        type_checker_is_tile(target_type)) {
      return type_checker_tile_cast(checker, expression, operand_type,
                                    target_type);
    }

    if ((type_is_element_ref(operand_type) || type_is_element_ref(target_type)) &&
        !type_checker_types_equal(operand_type, target_type) &&
        !(type_is_element_ref(target_type) &&
          type_checker_is_null_pointer_constant(cast_expr->operand))) {
      char error_msg[512];
      const Type *held = type_is_element_ref(target_type) ? target_type->base_type
                                                          : operand_type->base_type;
      snprintf(error_msg, sizeof(error_msg),
               "'%s*' holds a base, an index and a count, because '%s' keeps "
               "its fields in separate regions, so it does not cast to or from "
               "'%s'. Allocate with 'new %s[n]', or wrap memory you already "
               "have as 'var a: %s[] = { data: p, length: n }', and take "
               "'&a[i]'",
               held->name,
               held->name,
               type_is_element_ref(target_type) ? operand_type->name
                                                : target_type->name,
               held->name, held->name);
      type_checker_set_error_at_location(checker, expression->location, "%s",
                                         error_msg);
      if (checker->error_reporter) {
        error_reporter_set_last_code(checker->error_reporter, "L0003");
      }
      return NULL;
    }
    if (type_is_element_ref(target_type)) {
      return target_type;
    }
    if (!type_checker_is_cast_valid(operand_type, target_type)) {
      char error_msg[512];
      snprintf(error_msg, sizeof(error_msg),
               "Cannot cast from type '%s' to type '%s'", operand_type->name,
               target_type->name);
      type_checker_set_error_at_location(checker, expression->location,
                                         error_msg);
      return NULL;
    }

    if (operand_type->kind == TYPE_POINTER && target_type->kind == TYPE_POINTER &&
        operand_type->device_space != DEVICE_SPACE_NONE &&
        operand_type->device_space != DEVICE_SPACE_GENERIC &&
        target_type->device_space != DEVICE_SPACE_NONE &&
        target_type->device_space != DEVICE_SPACE_GENERIC &&
        operand_type->device_space != target_type->device_space) {
      type_checker_set_error_at_location(
          checker, expression->location,
          "this address is in%s memory and the cast claims%s memory; the two "
          "are different memories, so no cast makes one the other",
          type_checker_device_space_word(operand_type->device_space),
          type_checker_device_space_word(target_type->device_space));
      return NULL;
    }

    if (target_type->declared_align &&
        target_type->declared_align >
            type_checker_address_alignment(checker, cast_expr->operand, 0)) {
      size_t reached =
          type_checker_address_alignment(checker, cast_expr->operand, 0);
      type_checker_set_error_at_location(
          checker, expression->location,
          "this address is %zu-byte aligned and the cast claims %zu; the "
          "offset it is built from is not bounded to %zu",
          reached, target_type->declared_align, target_type->declared_align);
      return NULL;
    }

    type_checker_warn_potential_misaligned_cast(checker, expression, cast_expr,
                                                target_type);
    type_checker_warn_pointer_integer_round_trip(checker, expression, cast_expr,
                                                 target_type);

    if (target_type->refined_base &&
        !type_checker_types_equal(target_type, operand_type) &&
        !type_checker_prove_refinement(checker, target_type,
                                       cast_expr->operand)) {
      type_checker_report_refinement_failure(checker, cast_expr->operand,
                                             expression->location);
      return NULL;
    }

    return target_type;
  }

  default:
    *handled = 0;
    break;
  }
  return NULL;
}

static Type *type_checker_infer_match(TypeChecker *checker,
                                  ASTNode *expression,
                                  int *handled) {
  *handled = 1;
  switch (expression->type) {
  case AST_VALUE_SCOPE:
    return type_checker_check_value_scope(checker, expression);

  case AST_MATCH_STATEMENT:
    type_checker_set_error_at_location(
        checker, expression->location,
        "statement-form 'match' does not yield a value; use "
        "'match (x) { case A: v, default: w }' expression form");
    return NULL;

  default:
    *handled = 0;
    break;
  }
  return NULL;
}

Type *type_checker_infer_type_internal(TypeChecker *checker,
                                       ASTNode *expression) {
  if (checker->aggregate_target_type &&
      (expression->type == AST_BINARY_EXPRESSION ||
       expression->type == AST_UNARY_EXPRESSION ||
       expression->type == AST_CAST_EXPRESSION ||
       expression->type == AST_MEMBER_ACCESS ||
       expression->type == AST_INDEX_EXPRESSION) &&
      type_checker_ast_contains_node_type(expression, AST_VALUE_SCOPE)) {
    checker->aggregate_target_type = NULL;
  }
  static Type *(*const INFERRERS[])(TypeChecker *, ASTNode *, int *) = {
      type_checker_infer_literal,
      type_checker_infer_identifier,
      type_checker_infer_closure,
      type_checker_infer_lambda,
      type_checker_infer_unary,
      type_checker_infer_call,
      type_checker_infer_indirect_call,
      type_checker_infer_member,
      type_checker_infer_index,
      type_checker_infer_allocation,
      type_checker_infer_cast,
      type_checker_infer_match};
  size_t inferrer;

  if (!checker || !expression ||
      !type_checker_apply_operator(checker, expression))
    return NULL;

  for (inferrer = 0; inferrer < sizeof(INFERRERS) / sizeof(INFERRERS[0]);
       inferrer++) {
    int handled = 0;
    Type *inferred = INFERRERS[inferrer](checker, expression, &handled);
    if (handled) {
      return inferred;
    }
  }
  return NULL;
}

int type_checker_check_expression(TypeChecker *checker, ASTNode *expression) {
  if (!checker || !expression)
    return 0;

  Type *expr_type = type_checker_infer_type(checker, expression);
  if (!expr_type) {
    return 0;
  }
  if (type_checker_reject_comptime_escape(checker, expression->location,
                                          expr_type)) {
    return 0;
  }
  return 1;
}

static int type_checker_report_call_without_parens(TypeChecker *checker,
                                                   ASTNode *operand) {
  if (!operand || operand->type != AST_IDENTIFIER || !operand->data) {
    return 0;
  }
  Identifier *id = (Identifier *)operand->data;
  Symbol *symbol = id ? type_checker_resolve_identifier(checker, id) : NULL;
  if (!symbol || symbol->kind != SYMBOL_FUNCTION) {
    return 0;
  }
  type_checker_set_error_at_location(
      checker, operand->location,
      "'%s' is a function, not a value; write '%s(%s)' to call it", id->name,
      id->name, symbol->data.function.parameter_count ? "..." : "");
  return 1;
}

static const char *bare_comparison_operator(const ASTNode *node) {
  static const char *const comparisons[] = {"==", "!=", "<", "<=", ">", ">="};
  const BinaryExpression *binary =
      node && node->type == AST_BINARY_EXPRESSION
          ? (const BinaryExpression *)node->data
          : NULL;
  if (!binary || !binary->operator || binary->parenthesized) {
    return NULL;
  }
  for (size_t i = 0; i < sizeof(comparisons) / sizeof(comparisons[0]); i++) {
    if (strcmp(binary->operator, comparisons[i]) == 0) {
      return comparisons[i];
    }
  }
  return NULL;
}

static void type_checker_warn_loose_bitwise(TypeChecker *checker,
                                            const char *op,
                                            BinaryExpression *binop) {
  const ASTNode *side = binop->right;
  const char *inner = bare_comparison_operator(side);
  char message[512];
  char help[512];
  if (!inner) {
    side = binop->left;
    inner = bare_comparison_operator(side);
  }
  if (!inner || !checker->error_reporter) {
    return;
  }
  snprintf(message, sizeof(message),
           "`%s` binds looser than `%s`, so the comparison runs first and "
           "`%s` applies to its 0 or 1 result",
           op, inner, op);
  snprintf(help, sizeof(help),
           "to test bits, write `(x %s mask) %s value`; to combine two "
           "conditions, use `%s`",
           op, inner, op[0] == '|' ? "||" : "&&");
  error_reporter_add_warning_with_suggestion(
      checker->error_reporter, ERROR_SEMANTIC, side->location, message, help);
  error_reporter_set_last_code(checker->error_reporter, "M0137");
}

static void type_checker_warn_chained_compare(TypeChecker *checker,
                                              const char *op,
                                              BinaryExpression *binop) {
  const char *inner = bare_comparison_operator(binop->left);
  char message[512];
  char help[512];
  if (!inner || !checker->error_reporter) {
    return;
  }
  snprintf(message, sizeof(message),
           "`a %s b %s c` compares the bool result of `a %s b` with `c`",
           inner, op, inner);
  snprintf(help, sizeof(help),
           "to test both, write `a %s b && b %s c`; to compare the bool, "
           "write `(a %s b) %s c`",
           inner, op, inner, op);
  error_reporter_add_warning_with_suggestion(
      checker->error_reporter, ERROR_SEMANTIC, binop->left->location, message,
      help);
  error_reporter_set_last_code(checker->error_reporter, "M0137");
}

static Type *type_checker_comparison_result(TypeChecker *checker,
                                            SourceLocation location,
                                            const char *op, int is_equality,
                                            BinaryExpression *binop,
                                            Type *left_type, Type *right_type) {
  (void)is_equality;
  type_checker_warn_chained_compare(checker, op, binop);
  type_checker_warn_mixed_sign_compare(checker, location, op, binop->left,
                                       left_type, binop->right, right_type);
  type_checker_warn_decided_compare(checker, location, op, binop->left,
                                    left_type, binop->right, right_type);

  if (left_type->kind == TYPE_STRUCT || left_type->kind == TYPE_ARRAY ||
      left_type->kind == TYPE_TAGGED_ENUM || left_type->kind == TYPE_SLICE) {
    type_checker_set_error_at_location(
        checker, location,
        "Cannot compare '%s' with '%s': compare the fields or elements one "
        "by one",
        left_type->name, right_type->name);
    return NULL;
  }
  return checker->builtin_bool;
}

static int literal_tree_walk(const ASTNode *node, int *has_float,
                             int *fits_float32) {
  if (!node) {
    return 0;
  }
  if (node->type == AST_NUMBER_LITERAL) {
    const NumberLiteral *literal = (const NumberLiteral *)node->data;
    if (!literal || literal->is_char) {
      return 0;
    }
    if (literal->is_float) {
      *has_float = 1;
      if (fabs(literal->float_value) >= 3.4028235677973366e38) {
        *fits_float32 = 0;
      }
    }
    return 1;
  }
  if (node->type == AST_UNARY_EXPRESSION) {
    const UnaryExpression *unary = (const UnaryExpression *)node->data;
    return unary && unary->operator &&
           (!strcmp(unary->operator, "-") || !strcmp(unary->operator, "+")) &&
           literal_tree_walk(unary->operand, has_float, fits_float32);
  }
  if (node->type == AST_BINARY_EXPRESSION) {
    const BinaryExpression *binary = (const BinaryExpression *)node->data;
    const char *op = binary ? binary->operator : NULL;
    return op && strchr("+-*/", op[0]) && op[1] == '\0' &&
           literal_tree_walk(binary->left, has_float, fits_float32) &&
           literal_tree_walk(binary->right, has_float, fits_float32);
  }
  return 0;
}

int type_checker_is_float_literal_tree(const ASTNode *node) {
  int has_float = 0, fits = 1;
  return literal_tree_walk(node, &has_float, &fits) && has_float;
}

static void literal_tree_retype(ASTNode *node, Type *target) {
  if (!node || !node->resolved_type ||
      node->resolved_type->kind != TYPE_FLOAT64) {
    return;
  }
  node->resolved_type = target;
  if (node->type == AST_UNARY_EXPRESSION) {
    literal_tree_retype(((UnaryExpression *)node->data)->operand, target);
  } else if (node->type == AST_BINARY_EXPRESSION) {
    literal_tree_retype(((BinaryExpression *)node->data)->left, target);
    literal_tree_retype(((BinaryExpression *)node->data)->right, target);
  }
}

int type_checker_adopt_float_literal(TypeChecker *checker, ASTNode *literal,
                                     Type **literal_type, Type *partner) {
  int has_float = 0, fits = 1;
  Type *base = partner ? type_checker_refinement_base(partner) : NULL;
  if (!literal || !*literal_type || (*literal_type)->kind != TYPE_FLOAT64 ||
      !base ||
      (base->kind != TYPE_FLOAT32 && base->kind != TYPE_FLOAT16 &&
       base->kind != TYPE_BFLOAT16) ||
      !literal_tree_walk(literal, &has_float, &fits) || !has_float) {
    return 0;
  }
  if (!fits) {
    type_checker_set_error_at_location(
        checker, literal->location,
        "This literal is beyond float32's range, so it cannot take the "
        "float32 type of the other operand; cast the other operand to "
        "float64 to compute in float64");
    return -1;
  }
  literal_tree_retype(literal, checker->builtin_float32);
  *literal_type = checker->builtin_float32;
  return 1;
}

static int binary_literal_follows(TypeChecker *checker, ASTNode *literal,
                                  Type *partner) {
  ASTNode *node = literal;
  long long value = 0;
  if (node && node->type == AST_UNARY_EXPRESSION && node->data) {
    UnaryExpression *unary = (UnaryExpression *)node->data;
    node = unary->operator && strcmp(unary->operator, "-") == 0
               ? unary->operand
               : NULL;
  }
  NumberLiteral *number = node && node->type == AST_NUMBER_LITERAL
                              ? (NumberLiteral *)node->data
                              : NULL;
  if (!number || number->is_float || number->is_char ||
      !type_checker_is_integer_type(partner) || partner->kind == TYPE_ENUM ||
      !type_checker_eval_integer_constant_with_checker(checker, literal,
                                                       &value)) {
    return 0;
  }
  return type_checker_constant_fits_type(partner, literal->resolved_type,
                                         value);
}

static Type *binary_bits_type(TypeChecker *checker, BinaryExpression *binop,
                              Type *left_type, Type *right_type) {
  const char *op = binop->operator;
  if (op[0] != '<' && op[0] != '>' && !left_type->refined_base &&
      !right_type->refined_base) {
    if (binary_literal_follows(checker, binop->right, left_type)) {
      return left_type;
    }
    if (binary_literal_follows(checker, binop->left, right_type)) {
      return right_type;
    }
  }
  return type_checker_promote_types(checker, left_type, right_type, op);
}

static int binary_operand_types(TypeChecker *checker, BinaryExpression *binop,
                                Type **left_type, Type **right_type) {
  int conjunction = binop->operator && strcmp(binop->operator, "&&") == 0;
  type_checker_range_test_depth(conjunction);
  *left_type = type_checker_infer_type(checker, binop->left);
  *right_type = type_checker_infer_type(checker, binop->right);
  type_checker_range_test_depth(-conjunction);
  if (!*left_type || !*right_type) {
    return 0;
  }
  const char *op = binop->operator ? binop->operator : "";
  if (strcmp(op, "+") == 0 || strcmp(op, "==") == 0 ||
      strcmp(op, "!=") == 0 || strcmp(op, "<") == 0 ||
      strcmp(op, "<=") == 0 || strcmp(op, ">") == 0 ||
      strcmp(op, ">=") == 0) {
    if (type_checker_string_view_of(checker, *left_type, binop->left, 1)) {
      *left_type = checker->builtin_string;
    }
    if (type_checker_string_view_of(checker, *right_type, binop->right, 1)) {
      *right_type = checker->builtin_string;
    }
  }
  if (type_checker_reject_comptime_escape(checker, binop->left->location,
                                          *left_type) ||
      type_checker_reject_comptime_escape(checker, binop->right->location,
                                          *right_type)) {
    return 0;
  }
  return type_checker_adopt_float_literal(checker, binop->left, left_type,
                                          *right_type) >= 0 &&
         type_checker_adopt_float_literal(checker, binop->right, right_type,
                                          *left_type) >= 0;
}

static const char *type_checker_space_word(unsigned char space) {
  switch (space) {
  case DEVICE_SPACE_GLOBAL: return " global";
  case DEVICE_SPACE_SHARED: return " shared";
  case DEVICE_SPACE_CONSTANT: return " constant";
  case DEVICE_SPACE_LOCAL: return " local";
  default: return "";
  }
}

static Type *type_checker_offset_pointer(TypeChecker *checker, Type *pointer,
                                         ASTNode *offset) {
  Type *element = pointer->base_type;
  if (pointer->kind != TYPE_POINTER || !pointer->declared_align || !element ||
      element->size == 0) {
    return pointer;
  }
  size_t stride = element->size;
  size_t multiple = type_checker_expression_multiple_of(checker, offset, 0);
  size_t reached = multiple > 4096 / stride ? 4096 : multiple * stride;
  reached &= ~reached + 1;
  if (reached >= pointer->declared_align) {
    return pointer;
  }
  size_t natural = element->alignment ? element->alignment : stride;
  size_t align = reached > natural ? reached : 0;
  char qualifiers[64];
  int used = snprintf(qualifiers, sizeof(qualifiers), "%s%s",
                      type_checker_space_word(pointer->device_space),
                      pointer->cache_policy ? " stream" : "");
  if (align) {
    snprintf(qualifiers + used, sizeof(qualifiers) - (size_t)used,
             " align(%zu)", align);
  }
  return type_checker_device_pointer_to(checker, element, pointer->device_space,
                                        align, qualifiers);
}

Type *type_checker_check_binary_expression(TypeChecker *checker,
                                           BinaryExpression *binop,
                                           SourceLocation location) {
  if (!checker || !binop)
    return NULL;

  if (binop->operator && strcmp(binop->operator, "==") != 0 &&
      strcmp(binop->operator, "!=") != 0 &&
      (type_checker_report_call_without_parens(checker, binop->left) ||
       type_checker_report_call_without_parens(checker, binop->right))) {
    return NULL;
  }

  Type *left_type = NULL;
  Type *right_type = NULL;
  if (!binary_operand_types(checker, binop, &left_type, &right_type)) {
    return NULL;
  }

  const char *op = binop->operator;

  if (type_checker_is_tile(left_type) || type_checker_is_tile(right_type)) {
    return type_checker_tile_binary(checker, binop, left_type, right_type,
                                    location);
  }

  if (left_type->refined_base && right_type->refined_base &&
      !type_checker_types_equal(left_type, right_type) &&
      (!left_type->refinement || !right_type->refinement)) {
    type_checker_set_error_at_location(
        checker, location,
        "'%s' and '%s' are different declared types and do not mix; convert "
        "one of them where the meaning is decided",
        left_type->name ? left_type->name : "?",
        right_type->name ? right_type->name : "?");
    return NULL;
  }

  if (strcmp(op, "+") == 0) {
    if (left_type == checker->builtin_string &&
        right_type == checker->builtin_string) {
      return checker->builtin_string;
    }
  }

  if (strcmp(op, "+") == 0 || strcmp(op, "-") == 0) {
    int left_is_pointer =
        left_type->kind == TYPE_POINTER || type_is_element_ref(left_type);
    int right_is_pointer =
        right_type->kind == TYPE_POINTER || type_is_element_ref(right_type);
    int left_is_integer = type_checker_is_integer_type(left_type);
    int right_is_integer = type_checker_is_integer_type(right_type);

    if (left_is_pointer || right_is_pointer) {
      if ((type_checker_is_rawptr_type(left_type) ||
           type_checker_is_rawptr_type(right_type)) &&
          type_checker_reject_rawptr_element_use(checker, location,
                                                 "offset")) {
        return NULL;
      }
      if (strcmp(op, "+") == 0) {
        if (left_is_pointer && right_is_integer) {
          return type_checker_offset_pointer(checker, left_type, binop->right);
        }
        if (right_is_pointer && left_is_integer) {
          return type_checker_offset_pointer(checker, right_type, binop->left);
        }
      } else {
        if (left_is_pointer && right_is_integer) {
          return type_checker_offset_pointer(checker, left_type, binop->right);
        }
        if (left_is_pointer && right_is_pointer &&
            type_checker_types_equal(left_type, right_type)) {
          return checker->builtin_int64;
        }
      }

      type_checker_set_error_at_location(
          checker, location,
          "Pointer arithmetic requires pointer +/- integer or pointer - "
          "pointer of same type");
      return NULL;
    }
  }

  if (strcmp(op, "+") == 0 || strcmp(op, "-") == 0 || strcmp(op, "*") == 0 ||
      strcmp(op, "/") == 0 || strcmp(op, "%") == 0) {

    if (!type_checker_is_numeric_type(left_type)) {
      type_checker_report_arithmetic_operand(checker, op, binop->left,
                                             left_type, binop->right,
                                             right_type);
      return NULL;
    }

    if (!type_checker_is_numeric_type(right_type)) {
      type_checker_report_arithmetic_operand(checker, op, binop->right,
                                             right_type, binop->left,
                                             left_type);
      return NULL;
    }

    if (strcmp(op, "%") == 0 && (!type_checker_is_integer_type(left_type) ||
                                 !type_checker_is_integer_type(right_type))) {
      int left_float = !type_checker_is_integer_type(left_type);
      ASTNode *bad = left_float ? binop->left : binop->right;
      Type *bad_type = left_float ? left_type : right_type;
      char message[256];
      snprintf(message, sizeof(message),
               "'%%' takes integers, and this side is '%s'",
               bad_type && bad_type->name ? bad_type->name : "a float");
      checker->has_error = 1;
      free(checker->error_message);
      checker->error_message = strdup(message);
      if (checker->error_reporter) {
        error_reporter_add_error_with_span_and_suggestion(
            checker->error_reporter, ERROR_TYPE,
            source_span_from_location(bad->location, 1), message,
            "for the remainder of a float division call math.fmod(x, y) "
            "after 'import \"std/math\" as math;'");
        error_reporter_set_last_label(checker->error_reporter,
                                      "not an integer");
      }
      return NULL;
    }
    if (!type_checker_reject_known_zero_divisor(checker, op, binop,
                                                right_type)) {
      return NULL;
    }

    type_checker_warn_mixed_sign_arithmetic(checker, binop->left->location, op,
                                            binop->left, left_type,
                                            binop->right, right_type);
    return type_checker_promote_types(checker, left_type, right_type, op);
  }

  if (strcmp(op, "&") == 0 || strcmp(op, "|") == 0 || strcmp(op, "^") == 0 ||
      strcmp(op, "<<") == 0 || strcmp(op, ">>") == 0) {
    if (!type_checker_is_integer_type(left_type)) {
      type_checker_report_type_mismatch(checker, binop->left->location,
                                        "integer type", left_type->name);
      return NULL;
    }
    if (!type_checker_is_integer_type(right_type)) {
      type_checker_report_type_mismatch(checker, binop->right->location,
                                        "integer type", right_type->name);
      return NULL;
    }
    if (op[1] == '\0') {
      type_checker_warn_loose_bitwise(checker, op, binop);
    }
    return binary_bits_type(checker, binop, left_type, right_type);
  }

  if (strcmp(op, "==") == 0 || strcmp(op, "!=") == 0 || strcmp(op, "<") == 0 ||
      strcmp(op, "<=") == 0 || strcmp(op, ">") == 0 || strcmp(op, ">=") == 0) {
    int is_equality = (strcmp(op, "==") == 0 || strcmp(op, "!=") == 0);
    int left_is_pointer = type_checker_type_accepts_null_pointer(left_type);
    int right_is_pointer = type_checker_type_accepts_null_pointer(right_type);

    if (left_is_pointer || right_is_pointer) {
      if (!is_equality) {
        type_checker_set_error_at_location(
            checker, location,
            "Pointer ordering comparisons are not supported");
        return NULL;
      }

      int left_is_null = type_checker_is_null_pointer_constant(binop->left);
      int right_is_null = type_checker_is_null_pointer_constant(binop->right);
      int rawptr_pair = left_is_pointer && right_is_pointer &&
                        (type_checker_is_rawptr_type(left_type) ||
                         type_checker_is_rawptr_type(right_type));
      int comparable = (left_is_pointer && right_is_pointer &&
                        type_checker_types_equal(left_type, right_type)) ||
                       rawptr_pair || (left_is_pointer && right_is_null) ||
                       (right_is_pointer && left_is_null);

      if (!comparable) {
        char error_msg[512];
        snprintf(error_msg, sizeof(error_msg), "Cannot compare '%s' with '%s'",
                 left_type->name, right_type->name);
        type_checker_set_error_at_location(checker, location, error_msg);
        return NULL;
      }

      return checker->builtin_bool;
    }

    if (!type_checker_are_compatible(left_type, right_type)) {
      type_checker_report_incomparable(checker, location, left_type,
                                       right_type);
      return NULL;
    }

    return type_checker_comparison_result(checker, location, op, is_equality,
                                          binop, left_type, right_type);
  }

  if (strcmp(op, "&&") == 0 || strcmp(op, "||") == 0) {
    int left_ok = type_checker_is_numeric_type(left_type) ||
                  left_type->kind == TYPE_BOOL;
    int right_ok = type_checker_is_numeric_type(right_type) ||
                   right_type->kind == TYPE_BOOL;
    if (!left_ok) {
      type_checker_report_type_mismatch(checker, binop->left->location,
                                        "bool or numeric type", left_type->name);
      return NULL;
    }
    if (!right_ok) {
      type_checker_report_type_mismatch(checker, binop->right->location,
                                        "bool or numeric type", right_type->name);
      return NULL;
    }
    return checker->builtin_bool;
  }

  char error_msg[512];
  snprintf(error_msg, sizeof(error_msg), "Unknown binary operator '%s'", op);
  type_checker_set_error_at_location(checker, location, error_msg);
  return NULL;
}

static int fold_integer_literal(const ASTNode *node, long long *out) {
  const NumberLiteral *literal =
      node && node->type == AST_NUMBER_LITERAL
          ? (const NumberLiteral *)node->data
          : NULL;
  if (!literal || literal->is_float || literal->is_char) {
    return 0;
  }
  *out = literal->int_value;
  return 1;
}

static int fold_integer_width(const Type *type, unsigned *bits,
                              int *is_unsigned) {
  if (!type) {
    return 0;
  }
  switch (type->kind) {
  case TYPE_INT8: *bits = 8; *is_unsigned = 0; return 1;
  case TYPE_INT16: *bits = 16; *is_unsigned = 0; return 1;
  case TYPE_INT32: *bits = 32; *is_unsigned = 0; return 1;
  case TYPE_INT64: *bits = 64; *is_unsigned = 0; return 1;
  case TYPE_UINT8: *bits = 8; *is_unsigned = 1; return 1;
  case TYPE_UINT16: *bits = 16; *is_unsigned = 1; return 1;
  case TYPE_UINT32: *bits = 32; *is_unsigned = 1; return 1;
  case TYPE_UINT64: *bits = 64; *is_unsigned = 1; return 1;
  default: return 0;
  }
}

static long long fold_wrap(unsigned long long raw, unsigned bits,
                           int is_unsigned) {
  unsigned long long mask;
  if (bits >= 64) {
    return (long long)raw;
  }
  mask = (1ULL << bits) - 1;
  raw &= mask;
  if (!is_unsigned && (raw >> (bits - 1)) & 1ULL) {
    raw |= ~mask;
  }
  return (long long)raw;
}

static int fold_binary(const char *op, long long a, long long b,
                       unsigned bits, int is_unsigned, long long *out) {
  unsigned long long ua = (unsigned long long)fold_wrap(
      (unsigned long long)a, bits, is_unsigned);
  unsigned long long ub = (unsigned long long)fold_wrap(
      (unsigned long long)b, bits, is_unsigned);
  unsigned long long mask = bits >= 64 ? ~0ULL : (1ULL << bits) - 1;
  long long sa = fold_wrap((unsigned long long)a, bits, 0);
  long long sb = fold_wrap((unsigned long long)b, bits, 0);
  unsigned long long raw;
  if (!strcmp(op, "+")) {
    raw = ua + ub;
  } else if (!strcmp(op, "-")) {
    raw = ua - ub;
  } else if (!strcmp(op, "*")) {
    raw = ua * ub;
  } else if (!strcmp(op, "&")) {
    raw = ua & ub;
  } else if (!strcmp(op, "|")) {
    raw = ua | ub;
  } else if (!strcmp(op, "^")) {
    raw = ua ^ ub;
  } else if (!strcmp(op, "/") || !strcmp(op, "%")) {
    if ((is_unsigned ? (ub & mask) : (unsigned long long)sb) == 0 ||
        (!is_unsigned && sb == -1 && sa == LLONG_MIN)) {
      return 0;
    }
    if (is_unsigned) {
      raw = !strcmp(op, "/") ? (ua & mask) / (ub & mask)
                             : (ua & mask) % (ub & mask);
    } else {
      raw = (unsigned long long)(!strcmp(op, "/") ? sa / sb : sa % sb);
    }
  } else if (!strcmp(op, "<<") || !strcmp(op, ">>")) {
    if (b < 0 || b >= (long long)bits) {
      return 0;
    }
    if (!strcmp(op, "<<")) {
      raw = ua << b;
    } else if (is_unsigned) {
      raw = (ua & mask) >> b;
    } else {
      raw = (unsigned long long)(sa >> b);
    }
  } else {
    return 0;
  }
  *out = fold_wrap(raw, bits, is_unsigned);
  return 1;
}

int type_checker_fold_kernel_literals(ASTNode *node) {
  unsigned bits = 0;
  int is_unsigned = 0;
  if (!node || node->type == AST_LAMBDA_EXPRESSION) {
    return 1;
  }
  for (size_t i = 0; i < node->child_count; i++) {
    if (!type_checker_fold_kernel_literals(node->children[i])) {
      return 0;
    }
  }
  if (!fold_integer_width(node->resolved_type, &bits, &is_unsigned)) {
    return 1;
  }
  if (node->type == AST_CAST_EXPRESSION) {
    const CastExpression *cast = (const CastExpression *)node->data;
    long long value = 0;
    if (cast && fold_integer_literal(cast->operand, &value)) {
      return ast_fold_expression_to_int(
          node, fold_wrap((unsigned long long)value, bits, is_unsigned));
    }
    return 1;
  }
  if (node->type == AST_BINARY_EXPRESSION) {
    const BinaryExpression *binary = (const BinaryExpression *)node->data;
    long long a = 0, b = 0, value = 0;
    if (binary && binary->operator &&
        fold_integer_literal(binary->left, &a) &&
        fold_integer_literal(binary->right, &b) &&
        fold_binary(binary->operator, a, b, bits, is_unsigned, &value)) {
      return ast_fold_expression_to_int(node, value);
    }
  }
  return 1;
}
