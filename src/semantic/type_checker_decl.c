#include "type_checker_internal.h"
#include "codegen/target.h"
#include "monomorphize.h"

static Type *type_checker_narrow_to_target_word(TypeChecker *checker,
                                               Type *type) {
  int bits = mtlc_target()->code_bits;
  MtlcTargetArch arch = mtlc_target()->arch;
  size_t word;
  if (!checker || !type || bits >= 64 ||
      (arch != MTLC_TARGET_ARCH_X86_32 && arch != MTLC_TARGET_ARCH_X86_16)) {
    return NULL;
  }
  word = (size_t)(bits / 8);
  if (type->size <= word) {
    return NULL;
  }
  switch (type->kind) {
  case TYPE_INT16:
  case TYPE_INT32:
  case TYPE_INT64:
    return type_checker_get_type_by_name(checker,
                                         bits == 16 ? "int16" : "int32");
  case TYPE_UINT16:
  case TYPE_UINT32:
  case TYPE_UINT64:
    return type_checker_get_type_by_name(checker,
                                         bits == 16 ? "uint16" : "uint32");
  default:
    return NULL;
  }
}

static int gpu_kernel_scalar_type(const Type *type) {
  if (!type) {
    return 0;
  }
  switch (type->kind) {
  case TYPE_INT8:
  case TYPE_INT16:
  case TYPE_INT32:
  case TYPE_INT64:
  case TYPE_UINT8:
  case TYPE_UINT16:
  case TYPE_UINT32:
  case TYPE_UINT64:
  case TYPE_BOOL:
  case TYPE_FLOAT32:
  case TYPE_FLOAT64:
  case TYPE_FLOAT16:
  case TYPE_BFLOAT16:
    return 1;
  default:
    return 0;
  }
}

static Symbol *find_enclosing_parameter(TypeChecker *checker,
                                        const char *name) {
  if (!checker || !checker->symbol_table || !name) {
    return NULL;
  }

  Scope *function_scope =
      symbol_table_get_current_scope(checker->symbol_table);
  while (function_scope && function_scope->type != SCOPE_FUNCTION) {
    function_scope = function_scope->parent;
  }
  if (!function_scope) {
    return NULL;
  }

  for (size_t i = 0; i < function_scope->symbol_count; i++) {
    Symbol *symbol = function_scope->symbols[i];
    if (symbol && symbol->kind == SYMBOL_PARAMETER && symbol->name &&
        strcmp(symbol->name, name) == 0) {
      return symbol;
    }
  }
  return NULL;
}

static int layoutable_global_initializer(TypeChecker *checker,
                                         const Type *declared,
                                         const ASTNode *expression,
                                         int top_level) {
  if (!expression) {
    return 1;
  }

  if (declared && declared->kind == TYPE_STRING) {
    return expression->type == AST_STRING_LITERAL;
  }

  switch (expression->type) {
  case AST_NUMBER_LITERAL:
  case AST_STRING_LITERAL:
    return 1;
  case AST_IDENTIFIER: {
    const Identifier *identifier = (const Identifier *)expression->data;
    const Symbol *symbol =
        (checker && identifier && identifier->name)
            ? type_checker_resolve_identifier(checker, (Identifier *)identifier)
            : NULL;
    return !symbol || !symbol->is_extern;
  }
  case AST_UNARY_EXPRESSION: {
    const UnaryExpression *unary = (const UnaryExpression *)expression->data;
    if (!unary || !unary->operator|| !unary->operand) {
      return 0;
    }
    if (strcmp(unary->operator, "&") == 0) {
      return top_level && unary->operand->type == AST_IDENTIFIER;
    }
    if (strcmp(unary->operator, "+") == 0 ||
        strcmp(unary->operator, "-") == 0 ||
        strcmp(unary->operator, "!") == 0 ||
        strcmp(unary->operator, "~") == 0) {
      return layoutable_global_initializer(checker, declared, unary->operand, 0);
    }
    return 0;
  }
  case AST_BINARY_EXPRESSION: {
    const BinaryExpression *binary = (const BinaryExpression *)expression->data;
    return binary && binary->left && binary->right &&
           layoutable_global_initializer(checker, declared, binary->left, 0) &&
           layoutable_global_initializer(checker, declared, binary->right, 0);
  }
  case AST_CAST_EXPRESSION: {
    const CastExpression *cast = (const CastExpression *)expression->data;
    return cast && cast->operand &&
           layoutable_global_initializer(checker, declared, cast->operand, 0);
  }
  case AST_FUNCTION_CALL: {
    const CallExpression *call = (const CallExpression *)expression->data;
    const Symbol *callee;
    if (!call || !call->function_name) {
      return 0;
    }
    if (strcmp(call->function_name, "sizeof") == 0) {
      return 1;
    }
    callee = (checker && !call->object)
                 ? symbol_table_lookup(checker->symbol_table,
                                       call->function_name)
                 : NULL;
    return callee && callee->kind == SYMBOL_FUNCTION && !callee->is_extern;
  }
  default:
    return 0;
  }
}

static int gpu_kernel_value_type(const Type *type, int depth);

int type_checker_gpu_abi_type(const Type *type) {
  return gpu_kernel_value_type(type, 0);
}

static int gpu_kernel_value_type(const Type *type, int depth) {
  if (!type || depth > 8) {
    return 0;
  }
  if (gpu_kernel_scalar_type(type)) {
    return 1;
  }
  switch (type->kind) {
  case TYPE_POINTER:
    return type->base_type && gpu_kernel_value_type(type->base_type, depth + 1);
  case TYPE_ARRAY:
    return type->base_type && gpu_kernel_value_type(type->base_type, depth + 1);
  case TYPE_STRUCT:
  case TYPE_SLICE:
    if (!type->field_count) {
      return 0;
    }
    for (size_t i = 0; i < type->field_count; i++) {
      if (!type->field_types ||
          !gpu_kernel_value_type(type->field_types[i], depth + 1)) {
        return 0;
      }
    }
    return 1;
  default:
    return 0;
  }
}

static int gpu_kernel_parameter_type(const Type *type) {
  return gpu_kernel_value_type(type, 0);
}

static int type_checker_claim_struct_placeholder(TypeChecker *checker,
                                                 const Type *type) {
  size_t i;
  if (!checker || !type) {
    return 0;
  }
  for (i = 0; i < checker->struct_placeholder_count; i++) {
    if (checker->struct_placeholders[i] == type) {
      size_t last = checker->struct_placeholder_count - 1;
      checker->struct_placeholders[i] = checker->struct_placeholders[last];
      checker->struct_placeholder_decls[i] =
          checker->struct_placeholder_decls[last];
      checker->struct_placeholder_count--;
      return 1;
    }
  }
  return 0;
}

ASTNode *type_checker_placeholder_declaration(TypeChecker *checker,
                                              const Type *type) {
  for (size_t i = 0; checker && i < checker->struct_placeholder_count; i++) {
    if (checker->struct_placeholders[i] == type) {
      return checker->struct_placeholder_decls[i];
    }
  }
  return NULL;
}

static int type_checker_enum_is_tagged(const EnumDeclaration *decl) {
  for (size_t i = 0; decl && i < decl->variant_count; i++) {
    if (decl->variants[i].payload_type) {
      return 1;
    }
  }
  return 0;
}

int type_checker_declare_struct_placeholder(TypeChecker *checker,
                                            ASTNode *struct_decl) {
  const char *name = NULL;
  Type *placeholder_type;
  Symbol *placeholder_symbol;
  Type **grown;
  ASTNode **grown_decls;

  if (!checker || !struct_decl) {
    return 0;
  }
  if (struct_decl->type == AST_STRUCT_DECLARATION) {
    StructDeclaration *decl = (StructDeclaration *)struct_decl->data;
    if (!decl || !decl->name || decl->type_param_count > 0) {
      return 1;
    }
    name = decl->name;
    placeholder_type = type_create(TYPE_STRUCT, name);
    if (placeholder_type) {
      placeholder_type->columnar_hint =
          decl->meta_ref_hint ||
          (decl->meta_layout && decl->meta_layout->region_count > 1);
    }
  } else if (struct_decl->type == AST_ENUM_DECLARATION) {
    EnumDeclaration *decl = (EnumDeclaration *)struct_decl->data;
    if (!decl || !decl->name || decl->type_param_count > 0 ||
        !type_checker_enum_is_tagged(decl)) {
      return 1;
    }
    name = decl->name;
    placeholder_type = type_create(TYPE_TAGGED_ENUM, name);
  } else {
    return 1;
  }
  if (!placeholder_type) {
    return 0;
  }
  if (symbol_table_lookup_current_scope(checker->symbol_table, name)) {
    type_destroy(placeholder_type);
    return 1;
  }
  placeholder_type->layout_state = 1;
  placeholder_symbol = symbol_create(
      name,
      struct_decl->type == AST_STRUCT_DECLARATION ? SYMBOL_STRUCT : SYMBOL_ENUM,
      placeholder_type);
  if (!placeholder_symbol) {
    type_destroy(placeholder_type);
    return 0;
  }
  if (!symbol_table_declare(checker->symbol_table, placeholder_symbol)) {
    symbol_destroy(placeholder_symbol);
    return 0;
  }

  if (checker->struct_placeholder_count ==
      checker->struct_placeholder_capacity) {
    size_t capacity = checker->struct_placeholder_capacity
                          ? checker->struct_placeholder_capacity * 2
                          : 8;
    grown = realloc(checker->struct_placeholders, capacity * sizeof(Type *));
    if (!grown) {
      return 0;
    }
    checker->struct_placeholders = grown;
    grown_decls = realloc(checker->struct_placeholder_decls,
                          capacity * sizeof(ASTNode *));
    if (!grown_decls) {
      return 0;
    }
    checker->struct_placeholder_decls = grown_decls;
    checker->struct_placeholder_capacity = capacity;
  }
  checker->struct_placeholders[checker->struct_placeholder_count] =
      placeholder_type;
  checker->struct_placeholder_decls[checker->struct_placeholder_count++] =
      struct_decl;
  return 1;
}

static int type_checker_struct_fields_are_distinct(
    TypeChecker *checker, ASTNode *struct_decl, const StructDeclaration *decl) {
  for (size_t i = 1; i < decl->field_count; i++) {
    for (size_t j = 0; j < i; j++) {
      if (decl->field_names[i] && decl->field_names[j] &&
          strcmp(decl->field_names[i], decl->field_names[j]) == 0) {
        type_checker_set_error_at_location(
            checker, struct_decl->location,
            "Struct '%s' declares the field '%s' twice", decl->name,
            decl->field_names[i]);
        return 0;
      }
    }
  }
  return 1;
}

static int type_checker_lay_out_struct(TypeChecker *checker,
                                       ASTNode *struct_decl);

static int type_checker_holds_variant_of(const Type *values, const Type *te);

int type_checker_process_struct_declaration(TypeChecker *checker,
                                            ASTNode *struct_decl) {
  int ok;
  int saved_pointee_depth;
  SourceLocation saved_location;
  if (!checker || !struct_decl) {
    return 0;
  }
  saved_pointee_depth = checker->pointee_depth;
  saved_location = checker->layout_location;
  checker->pointee_depth = 0;
  checker->layout_location = struct_decl->location;
  checker->layouts_in_progress++;
  ok = type_checker_lay_out_struct(checker, struct_decl);
  checker->layouts_in_progress--;
  checker->pointee_depth = saved_pointee_depth;
  type_checker_drain_layouts(checker);
  checker->layout_location = saved_location;
  return ok;
}

static int type_checker_lay_out_struct(TypeChecker *checker,
                                       ASTNode *struct_decl) {
  if (!checker || !struct_decl || struct_decl->type != AST_STRUCT_DECLARATION) {
    return 0;
  }

  StructDeclaration *decl = (StructDeclaration *)struct_decl->data;
  if (!decl || !decl->name) {
    return 0;
  }
  if (strcmp(decl->name, "Type") == 0 || strcmp(decl->name, "Field") == 0) {
    type_checker_set_error_at_location(
        checker, struct_decl->location,
        "'%s' is a reserved compile-time type name", decl->name);
    return 0;
  }

  Symbol *existing =
      symbol_table_lookup_current_scope(checker->symbol_table, decl->name);
  Type *placeholder = NULL;
  if (existing) {
    if (type_checker_claim_struct_placeholder(checker, existing->type)) {
      placeholder = existing->type;
    } else {
      type_checker_report_duplicate_declaration(checker, struct_decl->location,
                                                decl->name);
      return 0;
    }
  }

  Type *struct_type = placeholder;
  if (!struct_type) {
    Symbol *struct_symbol;
    struct_type = type_create(TYPE_STRUCT, decl->name);
    if (!struct_type) {
      return 0;
    }
    struct_type->columnar_hint =
        decl->meta_ref_hint ||
        (decl->meta_layout && decl->meta_layout->region_count > 1);
    struct_symbol = symbol_create(decl->name, SYMBOL_STRUCT, struct_type);
    if (!struct_symbol) {
      type_destroy(struct_type);
      return 0;
    }
    if (!symbol_table_declare(checker->symbol_table, struct_symbol)) {
      symbol_destroy(struct_symbol);
      return 0;
    }
  }
  struct_type->layout_state = 2;
  struct_type->variant_values = decl->variant_values;
  struct_type->variant_enum = decl->variant_enum;
  struct_type->variant_name = decl->variant_name;

  if (!type_checker_struct_fields_are_distinct(checker, struct_decl, decl)) {
    return 0;
  }

  Type **field_types = malloc(decl->field_count * sizeof(Type *));
  if (!field_types) {
    return 0;
  }

  for (size_t i = 0; i < decl->field_count; i++) {
    int errors_before =
        checker->error_reporter
            ? error_reporter_get_error_count(checker->error_reporter)
            : 0;
    field_types[i] =
        type_checker_get_type_by_name(checker, decl->field_types[i]);
    if (!field_types[i] && checker->error_reporter &&
        error_reporter_get_error_count(checker->error_reporter) >
            errors_before) {
      free(field_types);
      return 0;
    }
    if (!field_types[i]) {
      char error_msg[512];
      snprintf(error_msg, sizeof(error_msg),
               "Unknown type '%s' in struct field", decl->field_types[i]);
      type_checker_explain_bad_array(checker, decl->field_types[i], error_msg,
                                     sizeof(error_msg));
      type_checker_set_error_at_location(checker, struct_decl->location,
                                         error_msg);
      free(field_types);
      return 0;
    }
    if (type_checker_reject_no_runtime_repr(checker, struct_decl->location,
                                            field_types[i])) {
      free(field_types);
      return 0;
    }
    const Type *field_base = field_types[i];
    while (field_base && field_base->kind == TYPE_ARRAY) {
      field_base = field_base->base_type;
    }
    if (field_base == struct_type) {
      char error_msg[512];
      snprintf(error_msg, sizeof(error_msg),
               "Struct '%s' contains itself by value in field '%s'. A struct "
               "cannot hold a copy of itself; store a pointer '%s*'",
               decl->name, decl->field_names[i], decl->name);
      type_checker_set_error_at_location(checker, struct_decl->location,
                                         error_msg);
      free(field_types);
      return 0;
    }
    if (field_base && field_base->layout_state == 2 &&
        type_checker_holds_variant_of(struct_type, field_base)) {
      type_checker_set_error_at_location(
          checker, struct_decl->location,
          "'%s' stores a value of itself in variant '%s', so it has no size. "
          "Hold it by pointer: '%s*'",
          type_written_name(field_base->name), decl->variant_name,
          type_written_name(field_base->name));
      free(field_types);
      return 0;
    }
    if (field_base && field_base->layout_state == 2) {
      type_checker_set_error_at_location(
          checker, struct_decl->location,
          "'%s' and '%s' each store a value of the other, so neither has a "
          "size. Hold one of them by pointer: '%s*'",
          type_written_name(decl->name), type_written_name(field_base->name),
          type_written_name(field_base->name));
      free(field_types);
      return 0;
    }
  }

  if (!type_alloc_fields(struct_type, decl->field_count)) {
    free(field_types);
    return 0;
  }
  for (size_t i = 0; i < decl->field_count; i++) {
    if (!type_set_field(struct_type, i, decl->field_names[i], field_types[i],
                        0)) {
      free(field_types);
      return 0;
    }
  }
  if (!type_compute_layout(struct_type)) {
    free(field_types);
    type_checker_set_error_at_location(
        checker, struct_decl->location,
        "Failed to compute layout for struct '%s'", decl->name);
    return 0;
  }
  if (decl->meta_layout) {
    char why[512];
    if (!type_apply_meta_layout(struct_type, decl->meta_layout, why,
                                sizeof(why))) {
      free(field_types);
      type_checker_set_error_at_location(checker, struct_decl->location,
                                         "%s", why);
      return 0;
    }
  }
  if (struct_type->size > (size_t)INT_MAX) {
    free(field_types);
    type_checker_set_error_at_location(
        checker, struct_decl->location,
        "Struct '%s' needs %zu bytes, past the %d-byte limit on one object",
        decl->name, struct_type->size, INT_MAX);
    return 0;
  }
  free(field_types);
  struct_type->layout_state = 0;
  type_checker_intern_type(checker, struct_type);
  type_checker_set_qualified_name(checker, struct_type,
                                  struct_decl->location.filename);
  return 1;
}

static int type_checker_payload_is_self_pointer(const char *payload_type,
                                                const char *type_name) {
  size_t base_length;

  if (!payload_type || !type_name)
    return 0;
  base_length = strlen(payload_type);
  if (base_length == 0 || payload_type[base_length - 1] != '*')
    return 0;
  base_length--;
  return base_length == strlen(type_name) &&
         strncmp(payload_type, type_name, base_length) == 0;
}

static int type_checker_holds_variant_of(const Type *values, const Type *te) {
  return values && te && values->variant_enum &&
         ((te->name && strcmp(values->variant_enum, te->name) == 0) ||
          (te->generic_template_name &&
           strcmp(values->variant_enum, te->generic_template_name) == 0));
}

static int type_checker_fill_tagged_enum_type(TypeChecker *checker, Type *te,
                                              EnumDeclaration *enum_decl) {
  const char *type_name = te->name;
  size_t count = enum_decl->variant_count;
  size_t max_payload_size = 0;
  size_t max_payload_align = 1;
  int ok = 1;
  Type **payloads = calloc(count ? count : 1, sizeof(Type *));
  if (!payloads) {
    return 0;
  }
  int saved_pointee_depth = checker->pointee_depth;
  checker->pointee_depth = 0;
  te->layout_state = 2;
  checker->layouts_in_progress++;
  for (size_t i = 0; i < count && ok; i++) {
    const char *pt = enum_decl->variants[i].payload_type;
    const Type *base = NULL;
    Type *payload_ty = NULL;
    if (!pt)
      continue;
    payload_ty = type_checker_get_type_by_name(checker, pt);
    if (!payload_ty && type_checker_payload_is_self_pointer(pt, type_name)) {
      payload_ty = type_checker_pointer_to(checker, te);
    }
    if (!payload_ty) {
      continue;
    }
    base = payload_ty;
    while (base && base->kind == TYPE_ARRAY) {
      base = base->base_type;
    }
    if (base == te ||
        (base && base->layout_state == 2 &&
         type_checker_holds_variant_of(base, te))) {
      type_checker_set_error_at_location(
          checker, checker->layout_location,
          "'%s' stores a value of itself in variant '%s', so it has no size. "
          "Hold it by pointer: '%s*'",
          type_written_name(type_name), enum_decl->variants[i].name,
          type_written_name(type_name));
      ok = 0;
    } else if (base && base->layout_state == 2) {
      type_checker_set_error_at_location(
          checker, checker->layout_location,
          "'%s' and '%s' each store a value of the other through variant "
          "'%s', so neither has a size. Hold one of them by pointer: '%s*'",
          type_written_name(type_name), type_written_name(base->name),
          enum_decl->variants[i].name, type_written_name(base->name));
      ok = 0;
    }
    payloads[i] = payload_ty;
    if (payload_ty->size > max_payload_size)
      max_payload_size = payload_ty->size;
    if (payload_ty->alignment > max_payload_align)
      max_payload_align = payload_ty->alignment;
  }
  checker->layouts_in_progress--;
  checker->pointee_depth = saved_pointee_depth;

  size_t data_align = max_payload_align < 4 ? 4 : max_payload_align;
  size_t data_offset = (4 + data_align - 1) & ~(data_align - 1);
  size_t total_size = max_payload_size > 0 ? data_offset + max_payload_size
                                           : data_offset;
  total_size = (total_size + data_align - 1) & ~(data_align - 1);
  if (total_size < 8) total_size = 8;

  if (ok) {
    te->size = total_size;
    te->alignment = data_align;
    te->tagged_variant_count = count;
    te->tagged_data_offset = data_offset;
    te->tagged_data_size = max_payload_size;
    te->tagged_variant_names = malloc((count ? count : 1) * sizeof(char *));
    te->tagged_variant_tags = malloc((count ? count : 1) * sizeof(int));
    te->tagged_variant_payloads = malloc((count ? count : 1) * sizeof(Type *));
    ok = te->tagged_variant_names && te->tagged_variant_tags &&
         te->tagged_variant_payloads;
  }
  for (size_t i = 0; ok && i < count; i++) {
    te->tagged_variant_names[i] =
        (char *)string_intern(enum_decl->variants[i].name);
    te->tagged_variant_tags[i] = (int)i;
    te->tagged_variant_payloads[i] = payloads[i];
  }
  if (ok) {
    te->layout_state = 0;
  }
  free(payloads);
  type_checker_drain_layouts(checker);
  return ok;
}

Type *type_checker_build_tagged_enum_type(TypeChecker *checker,
                                          const char *type_name,
                                          EnumDeclaration *enum_decl) {
  if (!checker || !type_name || !enum_decl)
    return NULL;
  Type *te = type_create(TYPE_TAGGED_ENUM, type_name);
  if (!te)
    return NULL;
  if (!type_checker_fill_tagged_enum_type(checker, te, enum_decl)) {
    type_destroy(te);
    return NULL;
  }
  type_checker_intern_type(checker, te);
  return te;
}

int type_checker_process_tagged_enum(TypeChecker *checker,
                                            ASTNode *enum_decl_node) {
  EnumDeclaration *enum_decl = (EnumDeclaration *)enum_decl_node->data;
  Symbol *existing =
      symbol_table_lookup_current_scope(checker->symbol_table, enum_decl->name);
  SourceLocation saved_location = checker->layout_location;
  Type *te = NULL;
  int declared = 0;

  checker->layout_location = enum_decl_node->location;
  if (existing && existing->kind == SYMBOL_ENUM &&
      type_checker_claim_struct_placeholder(checker, existing->type)) {
    te = existing->type;
    declared = 1;
    if (!type_checker_fill_tagged_enum_type(checker, te, enum_decl)) {
      checker->layout_location = saved_location;
      return 0;
    }
    type_checker_intern_type(checker, te);
  } else {
    te = type_checker_build_tagged_enum_type(checker, enum_decl->name,
                                             enum_decl);
  }
  checker->layout_location = saved_location;
  type_checker_set_qualified_name(checker, te,
                                  enum_decl_node->location.filename);
  if (te && enum_decl->type_param_count == 0) {
    for (size_t i = 0; i < enum_decl->variant_count; i++) {
      if (enum_decl->variants[i].payload_type &&
          !te->tagged_variant_payloads[i]) {
        type_checker_set_error_at_location(
            checker, enum_decl_node->location,
            "Variant '%s' of enum '%s' carries a payload of unknown type '%s'",
            enum_decl->variants[i].name, enum_decl->name,
            enum_decl->variants[i].payload_type);
        return 0;
      }
    }
  }
  if (!te) {
    type_checker_set_error_at_location(checker, enum_decl_node->location,
                                       "Failed to create tagged enum type '%s'",
                                       enum_decl->name);
    return 0;
  }

  if (!declared) {
    Symbol *enum_sym = symbol_create(enum_decl->name, SYMBOL_ENUM, te);
    if (!enum_sym) {
      type_destroy(te);
      return 0;
    }
    if (!symbol_table_declare(checker->symbol_table, enum_sym)) {
      symbol_destroy(enum_sym);
      return 0;
    }
  }

  for (size_t i = 0; i < enum_decl->variant_count; i++) {
    if (!type_checker_register_variant_constructor(
            checker, te, enum_decl->name, enum_decl->variants[i].name,
            enum_decl->variants[i].bare_name, i, 0)) {
      return 0;
    }
  }

  return 1;
}

static Symbol *type_checker_make_variant_constructor(Type *te,
                                                     const char *name,
                                                     size_t index) {
  Symbol *ctor = symbol_create(name, SYMBOL_TAGGED_ENUM_CONSTRUCTOR, te);
  if (!ctor) {
    return NULL;
  }
  ctor->data.constructor.enum_type = te;
  ctor->data.constructor.tag_value = (int)index;
  ctor->data.constructor.payload_type = te->tagged_variant_payloads[index];
  ctor->data.constructor.is_undecided = 0;
  ctor->is_initialized = 1;
  return ctor;
}

int type_checker_register_variant_constructor(TypeChecker *checker, Type *te,
                                              const char *enum_name,
                                              const char *variant_name,
                                              const char *bare_name,
                                              size_t index, int from_generic) {
  size_t qualified_len = strlen(enum_name) + 2 + strlen(variant_name) + 1;
  char *qualified = malloc(qualified_len);
  if (!qualified) {
    return 0;
  }
  snprintf(qualified, qualified_len, "%s__%s", enum_name, variant_name);
  if (!symbol_table_lookup(checker->symbol_table, qualified)) {
    Symbol *ctor = type_checker_make_variant_constructor(te, qualified, index);
    if (!ctor) {
      free(qualified);
      return 0;
    }
    symbol_table_insert(checker->symbol_table, ctor);
  }
  free(qualified);
  if (type_checker_name_is_declared(checker, bare_name)) {
    return 1;
  }
  Symbol *bare = symbol_table_lookup(checker->symbol_table, bare_name);
  if (!bare) {
    Symbol *ctor = type_checker_make_variant_constructor(te, bare_name, index);
    if (!ctor) {
      return 0;
    }
    ctor->data.constructor.is_undecided = from_generic;
    symbol_table_insert(checker->symbol_table, ctor);
  } else if (bare->kind == SYMBOL_TAGGED_ENUM_CONSTRUCTOR &&
             (from_generic || bare->data.constructor.enum_type != te)) {
    bare->data.constructor.is_undecided = 1;
  }
  return 1;
}

static size_t type_checker_split_type_args(const char *text, char ***out) {
  size_t count = 0;
  size_t depth = 0;
  const char *start = text;
  char **args = NULL;
  for (const char *p = text;; p++) {
    if (*p == '<' || *p == '[') {
      depth++;
    } else if (*p == '>' || *p == ']') {
      if (depth > 0) depth--;
    } else if ((*p == ',' && depth == 0) || *p == '\0') {
      const char *a = start;
      const char *b = p;
      while (a < b && (*a == ' ' || *a == '\t')) a++;
      while (b > a && (b[-1] == ' ' || b[-1] == '\t')) b--;
      char **grown = realloc(args, (count + 1) * sizeof(char *));
      if (!grown) {
        for (size_t i = 0; i < count; i++) free(args[i]);
        free(args);
        return 0;
      }
      args = grown;
      args[count] = malloc((size_t)(b - a) + 1);
      if (!args[count]) {
        for (size_t i = 0; i < count; i++) free(args[i]);
        free(args);
        return 0;
      }
      memcpy(args[count], a, (size_t)(b - a));
      args[count][b - a] = '\0';
      count++;
      start = p + 1;
      if (*p == '\0') break;
    }
  }
  *out = args;
  return count;
}

Type *type_checker_instantiate_generic_enum(TypeChecker *checker,
                                                    const char *generic_name,
                                                    const char *type_arg_str) {
  if (!checker || !generic_name || !type_arg_str)
    return NULL;

  char **args = NULL;
  size_t arg_count = type_checker_split_type_args(type_arg_str, &args);
  if (arg_count == 0)
    return NULL;

  char *mangled =
      mono_mangle_name(generic_name, args, arg_count);
  if (!mangled) {
    for (size_t i = 0; i < arg_count; i++) free(args[i]);
    free(args);
    return NULL;
  }

  Type *existing = type_checker_get_type_by_name(checker, mangled);
  if (existing) {
    for (size_t i = 0; i < arg_count; i++) free(args[i]);
    free(args);
    free(mangled);
    return existing;
  }

  ASTNode *template_node = NULL;
  for (size_t i = 0; i < checker->generic_enum_template_count; i++) {
    ASTNode *n = checker->generic_enum_templates[i];
    if (!n) continue;
    EnumDeclaration *ed = (EnumDeclaration *)n->data;
    if (ed && ed->name && strcmp(ed->name, generic_name) == 0) {
      template_node = n;
      break;
    }
  }
  EnumDeclaration *tmpl =
      template_node ? (EnumDeclaration *)template_node->data : NULL;
  if (!tmpl || tmpl->type_param_count != arg_count) {
    for (size_t i = 0; i < arg_count; i++) free(args[i]);
    free(args);
    free(mangled);
    return NULL;
  }

  for (size_t i = 0; i < arg_count; i++) {
    if (!type_checker_get_type_by_name(checker, args[i])) {
      for (size_t j = 0; j < arg_count; j++) free(args[j]);
      free(args);
      free(mangled);
      return NULL;
    }
  }

  EnumVariant *concrete_variants =
      malloc(tmpl->variant_count * sizeof(EnumVariant));
  if (!concrete_variants) {
    for (size_t i = 0; i < arg_count; i++) free(args[i]);
    free(args);
    free(mangled);
    return NULL;
  }
  for (size_t i = 0; i < tmpl->variant_count; i++) {
    concrete_variants[i].name = tmpl->variants[i].name;
    concrete_variants[i].bare_name = tmpl->variants[i].bare_name;
    concrete_variants[i].value = NULL;
    concrete_variants[i].payload_type = mono_substitute_type_params(
        tmpl->variants[i].payload_type, tmpl->type_params, args, arg_count);
  }

  EnumDeclaration concrete_decl;
  concrete_decl.name = mangled;
  concrete_decl.variants = concrete_variants;
  concrete_decl.variant_count = tmpl->variant_count;
  concrete_decl.is_exported = 0;
  concrete_decl.type_params = NULL;
  concrete_decl.type_param_count = 0;

  Type *te = type_create(TYPE_TAGGED_ENUM, mangled);
  Symbol *enum_sym = te ? symbol_create(mangled, SYMBOL_ENUM, te) : NULL;
  TypeCheckerLazyEnum *grown = NULL;
  if (te) {
    te->generic_template_name = (char *)string_intern(generic_name);
  }
  for (size_t i = 0; i < arg_count; i++) free(args[i]);
  free(args);
  free(mangled);
  if (!enum_sym || (checker->lazy_enum_count == checker->lazy_enum_capacity &&
                    !(grown = realloc(checker->lazy_enums,
                                      (checker->lazy_enum_capacity
                                           ? checker->lazy_enum_capacity * 2
                                           : 8) *
                                          sizeof(TypeCheckerLazyEnum))))) {
    for (size_t i = 0; i < tmpl->variant_count; i++) {
      free(concrete_variants[i].payload_type);
    }
    free(concrete_variants);
    symbol_destroy(enum_sym);
    if (te && !enum_sym) {
      type_destroy(te);
    }
    return NULL;
  }
  if (grown) {
    checker->lazy_enums = grown;
    checker->lazy_enum_capacity =
        checker->lazy_enum_capacity ? checker->lazy_enum_capacity * 2 : 8;
  }
  symbol_table_insert(checker->symbol_table, enum_sym);
  te->layout_state = 1;
  type_checker_intern_type(checker, te);
  concrete_decl.name = te->name;
  checker->lazy_enums[checker->lazy_enum_count].te = te;
  checker->lazy_enums[checker->lazy_enum_count].decl = concrete_decl;
  checker->lazy_enum_count++;

  if (checker->pointee_depth == 0 || checker->layouts_in_progress == 0) {
    type_checker_lay_out_now(checker, te);
    if (te->layout_state != 0) {
      return NULL;
    }
  }
  return te;
}

static size_t type_checker_find_lazy_enum(TypeChecker *checker,
                                          const Type *type) {
  for (size_t i = 0; i < checker->lazy_enum_count; i++) {
    if (checker->lazy_enums[i].te == type) {
      return i;
    }
  }
  return (size_t)-1;
}

static void type_checker_free_lazy_enum(TypeCheckerLazyEnum *lazy) {
  for (size_t i = 0; i < lazy->decl.variant_count; i++) {
    free(lazy->decl.variants[i].payload_type);
  }
  free(lazy->decl.variants);
}

static int type_checker_fill_lazy_enum(TypeChecker *checker, size_t index) {
  TypeCheckerLazyEnum lazy = checker->lazy_enums[index];
  int ok;
  checker->lazy_enums[index] = checker->lazy_enums[--checker->lazy_enum_count];
  ok = type_checker_fill_tagged_enum_type(checker, lazy.te, &lazy.decl);
  for (size_t i = 0; ok && i < lazy.decl.variant_count; i++) {
    if (lazy.decl.variants[i].payload_type &&
        !lazy.te->tagged_variant_payloads[i]) {
      type_checker_set_error_at_location(
          checker, checker->layout_location,
          "Variant '%s' of '%s' carries a payload of unknown type '%s'",
          lazy.decl.variants[i].name, type_written_name(lazy.te->name),
          lazy.decl.variants[i].payload_type);
      lazy.te->layout_state = 2;
      ok = 0;
    }
  }
  for (size_t i = 0; ok && i < lazy.decl.variant_count; i++) {
    ok = type_checker_register_variant_constructor(
        checker, lazy.te, lazy.te->name, lazy.decl.variants[i].name,
        lazy.decl.variants[i].bare_name, i, 1);
  }
  type_checker_free_lazy_enum(&lazy);
  return ok;
}

void type_checker_lay_out_now(TypeChecker *checker, Type *type) {
  size_t lazy;
  ASTNode *decl;
  if (!checker || !type || type->layout_state != 1) {
    return;
  }
  lazy = type_checker_find_lazy_enum(checker, type);
  if (lazy != (size_t)-1) {
    type_checker_fill_lazy_enum(checker, lazy);
    return;
  }
  decl = type_checker_placeholder_declaration(checker, type);
  if (decl && !decl->type_registered) {
    type_checker_settle_declaration(checker, decl);
  }
}

void type_checker_drain_layouts(TypeChecker *checker) {
  if (!checker || checker->layouts_in_progress > 0 ||
      checker->layouts_draining) {
    return;
  }
  checker->layouts_draining = 1;
  while (checker->lazy_enum_count > 0) {
    type_checker_fill_lazy_enum(checker, checker->lazy_enum_count - 1);
  }
  checker->layouts_draining = 0;
}

void type_checker_lazy_enums_destroy(TypeChecker *checker) {
  for (size_t i = 0; checker && i < checker->lazy_enum_count; i++) {
    type_checker_free_lazy_enum(&checker->lazy_enums[i]);
  }
  if (checker) {
    free(checker->lazy_enums);
    checker->lazy_enums = NULL;
    checker->lazy_enum_count = 0;
  }
}

int type_checker_predicate_is_uniform(ASTNode *predicate,
                                      const char *binding) {
  CallExpression *call;
  Identifier *argument;
  if (!predicate || predicate->type != AST_FUNCTION_CALL) {
    return 0;
  }
  call = (CallExpression *)predicate->data;
  if (!call || !call->function_name ||
      strcmp(call->function_name, "uniform") != 0 ||
      call->argument_count != 1 || !call->arguments[0] ||
      call->arguments[0]->type != AST_IDENTIFIER) {
    return 0;
  }
  argument = (Identifier *)call->arguments[0]->data;
  return argument && argument->name && binding &&
         strcmp(argument->name, binding) == 0;
}

static ASTNode *g_declared_type_templates[64];
static size_t g_declared_type_template_count = 0;

void type_checker_reset_declared_type_templates(void) {
  g_declared_type_template_count = 0;
}

const Type *type_checker_layout_that_cannot_cross(const Type *type,
                                                  int in_memory, int depth) {
  if (!type || depth > 16) {
    return NULL;
  }
  if (type->kind == TYPE_POINTER || type->kind == TYPE_SLICE ||
      type_is_element_ref(type)) {
    return type_checker_layout_that_cannot_cross(type->base_type, 1, depth + 1);
  }
  if (type->kind == TYPE_ARRAY) {
    return type_checker_layout_that_cannot_cross(type->base_type, in_memory,
                                                 depth + 1);
  }
  if (type->kind != TYPE_STRUCT) {
    return NULL;
  }
  if (type->meta_layout &&
      (!in_memory || type->meta_layout->region_count > 1)) {
    return type;
  }
  for (size_t f = 0; f < type->field_count; f++) {
    const Type *field = type->field_types ? type->field_types[f] : NULL;
    if (field && field->kind != TYPE_POINTER) {
      const Type *found =
          type_checker_layout_that_cannot_cross(field, in_memory, depth + 1);
      if (found) {
        return found;
      }
    }
  }
  return NULL;
}

ASTNode *type_checker_declared_type_template(const char *name) {
  if (!name) {
    return NULL;
  }
  for (size_t i = 0; i < g_declared_type_template_count; i++) {
    const TypeDeclaration *decl =
        (const TypeDeclaration *)g_declared_type_templates[i]->data;
    if (decl && decl->name && strcmp(decl->name, name) == 0) {
      return g_declared_type_templates[i];
    }
  }
  return NULL;
}

int type_checker_process_type_declaration(TypeChecker *checker,
                                          ASTNode *type_decl_node) {
  TypeDeclaration *decl =
      type_decl_node ? (TypeDeclaration *)type_decl_node->data : NULL;
  Type *base;
  Type *refined;
  Symbol *symbol;
  if (!checker || !decl || !decl->name || !decl->base_type) {
    return 0;
  }
  if (decl->type_param_count > 0) {
    if (type_checker_declared_type_template(decl->name)) {
      return 1;
    }
    if (g_declared_type_template_count >= 64) {
      type_checker_set_error_at_location(
          checker, type_decl_node->location,
          "too many parameterised declared types in one program");
      return 0;
    }
    g_declared_type_templates[g_declared_type_template_count++] =
        type_decl_node;
    return 1;
  }
  if (type_checker_get_type_by_name(checker, decl->name)) {
    type_checker_set_error_at_location(checker, type_decl_node->location,
                                       "Type '%s' already declared",
                                       decl->name);
    return 0;
  }
  base = type_checker_get_type_by_name(checker, decl->base_type);
  if (!base) {
    type_checker_set_error_at_location(checker, type_decl_node->location,
                                       "Unknown base type '%s' for type '%s'",
                                       decl->base_type, decl->name);
    return 0;
  }
  if (base->kind == TYPE_VOID || base->kind == TYPE_ENUM ||
      base->kind == TYPE_TAGGED_ENUM || base->kind == TYPE_FUNCTION_POINTER ||
      type_is_comptime_only(base)) {
    type_checker_set_error_at_location(
        checker, type_decl_node->location,
        "a declared type refines a number, a bool, a char, a string, a "
        "pointer or a slice; '%s' is none of those",
        decl->base_type);
    return 0;
  }
  refined = type_create(base->kind, decl->name);
  if (!refined) {
    type_checker_set_error_at_location(checker, type_decl_node->location,
                                       "Failed to create type '%s'",
                                       decl->name);
    return 0;
  }
  refined->size = base->size;
  refined->alignment = base->alignment;
  refined->base_type = base->base_type;
  refined->array_size = base->array_size;
  refined->view_rank = base->view_rank;
  refined->is_volatile = base->is_volatile;
  refined->refined_base = base;
  refined->field_names = base->field_names;
  refined->field_types = base->field_types;
  refined->field_offsets = base->field_offsets;
  refined->field_bit_offsets = base->field_bit_offsets;
  refined->field_bit_widths = base->field_bit_widths;
  refined->field_count = base->field_count;
  refined->meta_layout = base->meta_layout;
  refined->refinement = decl->predicate;
  refined->refine_binding =
      decl->binding ? string_intern(decl->binding) : "value";
  type_checker_intern_type(checker, refined);
  type_checker_set_qualified_name(checker, refined,
                                  type_decl_node->location.filename);
  symbol = symbol_create(decl->name, SYMBOL_STRUCT, refined);
  if (!symbol) {
    return 0;
  }
  symbol->decl_line = type_decl_node->location.line;
  symbol->decl_column = type_decl_node->location.column;
  symbol->decl_file = type_decl_node->location.filename;
  if (!symbol_table_declare(checker->symbol_table, symbol)) {
    symbol_destroy(symbol);
    type_checker_set_error_at_location(checker, type_decl_node->location,
                                       "Type '%s' already declared",
                                       decl->name);
    return 0;
  }
  return 1;
}

Type *type_checker_instantiate_declared_type(TypeChecker *checker,
                                             const char *base_name,
                                             const char *argument_text) {
  ASTNode *node = type_checker_declared_type_template(base_name);
  TypeDeclaration *decl = node ? (TypeDeclaration *)node->data : NULL;
  char instance_name[256];
  char base_spelling[256];
  const char *parameter;
  const char *found;
  Type *base;
  Type *refined;

  if (!decl || !checker || !argument_text || decl->type_param_count != 1) {
    return NULL;
  }
  snprintf(instance_name, sizeof(instance_name), "%s<%s>", base_name,
           argument_text);
  {
    Type *existing = NULL;
    for (size_t i = 0; i < checker->type_table_count; i++) {
      Type *candidate = checker->type_table[i];
      if (candidate && candidate->name &&
          strcmp(candidate->name, instance_name) == 0) {
        existing = candidate;
        break;
      }
    }
    if (existing) {
      return existing;
    }
  }
  parameter = decl->type_params[0];
  found = strstr(decl->base_type, parameter);
  if (found) {
    size_t lead = (size_t)(found - decl->base_type);
    snprintf(base_spelling, sizeof(base_spelling), "%.*s%s%s", (int)lead,
             decl->base_type, argument_text, found + strlen(parameter));
  } else {
    snprintf(base_spelling, sizeof(base_spelling), "%s", decl->base_type);
  }
  base = type_checker_get_type_by_name(checker, base_spelling);
  if (!base || base->kind == TYPE_VOID || type_is_comptime_only(base)) {
    return NULL;
  }
  refined = type_create(base->kind, instance_name);
  if (!refined) {
    return NULL;
  }
  refined->size = base->size;
  refined->alignment = base->alignment;
  refined->base_type = base->base_type;
  refined->array_size = base->array_size;
  refined->view_rank = base->view_rank;
  refined->is_volatile = base->is_volatile;
  refined->device_space = base->device_space;
  refined->cache_policy = base->cache_policy;
  refined->declared_align = base->declared_align;
  refined->refined_base = base;
  refined->field_names = base->field_names;
  refined->field_types = base->field_types;
  refined->field_offsets = base->field_offsets;
  refined->field_bit_offsets = base->field_bit_offsets;
  refined->field_bit_widths = base->field_bit_widths;
  refined->field_count = base->field_count;
  refined->meta_layout = base->meta_layout;
  refined->refinement = decl->predicate;
  refined->refine_binding =
      decl->binding ? string_intern(decl->binding) : "value";
  refined->refine_uniform =
      type_checker_predicate_is_uniform(decl->predicate, refined->refine_binding);
  type_checker_intern_type(checker, refined);
  return refined;
}

static int predicate_free_name(TypeChecker *checker, ASTNode *node,
                               const char *binding, const char **out_name) {
  if (!node) {
    return 0;
  }
  if (node->type == AST_IDENTIFIER) {
    const Identifier *identifier = (const Identifier *)node->data;
    if (identifier && identifier->name &&
        strcmp(identifier->name, binding ? binding : "value") != 0 &&
        !symbol_table_lookup(checker->symbol_table, identifier->name)) {
      *out_name = identifier->name;
      return 1;
    }
  }
  for (size_t i = 0; i < node->child_count; i++) {
    if (predicate_free_name(checker, node->children[i], binding, out_name)) {
      return 1;
    }
  }
  return 0;
}

int type_checker_predicate_is_relational(TypeChecker *checker,
                                         ASTNode *predicate,
                                         const char *binding, Type *refined) {
  const char *name = NULL;
  if (!checker || !predicate || !refined) {
    return 0;
  }
  if (!predicate_free_name(checker, predicate, binding, &name)) {
    return 0;
  }
  refined->refine_relational = 1;
  refined->refine_relation_name = string_intern(name);
  return 1;
}

int type_checker_check_type_predicate(TypeChecker *checker,
                                      ASTNode *type_decl_node) {
  TypeDeclaration *decl =
      type_decl_node ? (TypeDeclaration *)type_decl_node->data : NULL;
  Type *refined;
  Type *base;
  if (!checker || !decl || !decl->name) {
    return 0;
  }
  refined = type_checker_get_type_by_name(checker, decl->name);
  if (!refined || !refined->refined_base) {
    return 1;
  }
  base = refined->refined_base;
  if (type_checker_predicate_is_uniform(decl->predicate,
                                        refined->refine_binding)) {
    refined->refine_uniform = 1;
    return 1;
  }
  if (decl->predicate &&
      type_checker_predicate_is_relational(checker, decl->predicate,
                                           refined->refine_binding, refined)) {
    return 1;
  }

  if (decl->predicate) {
    Type *predicate_type;
    Symbol *value_symbol;
    if (!symbol_table_enter_scope(checker->symbol_table, SCOPE_BLOCK)) {
      return 0;
    }
    value_symbol = symbol_create(
        refined->refine_binding ? refined->refine_binding : "value",
        SYMBOL_PARAMETER, base);
    if (!value_symbol ||
        !symbol_table_declare(checker->symbol_table, value_symbol)) {
      if (value_symbol) {
        symbol_destroy(value_symbol);
      }
      symbol_table_exit_scope(checker->symbol_table);
      return 0;
    }
    value_symbol->is_initialized = 1;
    value_symbol->is_used = 1;
    predicate_type = type_checker_infer_type(checker, decl->predicate);
    symbol_table_exit_scope(checker->symbol_table);
    if (!predicate_type) {
      return 0;
    }
    if (!type_checker_is_numeric_type(predicate_type)) {
      type_checker_set_error_at_location(
          checker, decl->predicate->location,
          "the predicate of type '%s' must be a condition over `value`, "
          "and this one is a '%s'",
          decl->name, predicate_type->name ? predicate_type->name : "?");
      return 0;
    }
  }
  type_checker_compute_refinement_range(checker, refined);
  return 1;
}

int type_checker_process_enum_declaration(TypeChecker *checker,
                                          ASTNode *enum_decl_node) {
  if (!checker || !enum_decl_node ||
      enum_decl_node->type != AST_ENUM_DECLARATION) {
    return 0;
  }

  EnumDeclaration *enum_decl = (EnumDeclaration *)enum_decl_node->data;
  if (!enum_decl || !enum_decl->name) {
    type_checker_set_error_at_location(checker, enum_decl_node->location,
                                       "Invalid enum declaration");
    return 0;
  }

  if (enum_decl->type_param_count > 0) {
    ASTNode **new_tmpl = realloc(
        checker->generic_enum_templates,
        (checker->generic_enum_template_count + 1) * sizeof(ASTNode *));
    if (!new_tmpl)
      return 0;
    checker->generic_enum_templates = new_tmpl;
    checker->generic_enum_templates[checker->generic_enum_template_count++] =
        enum_decl_node;
    return 1;
  }

  int is_tagged = 0;
  for (size_t i = 0; i < enum_decl->variant_count; i++) {
    if (enum_decl->variants[i].payload_type) {
      is_tagged = 1;
      break;
    }
  }

  Symbol *own =
      symbol_table_lookup_current_scope(checker->symbol_table, enum_decl->name);
  int has_placeholder =
      own && own->kind == SYMBOL_ENUM &&
      type_checker_placeholder_declaration(checker, own->type) ==
          enum_decl_node;
  if (!has_placeholder &&
      type_checker_get_type_by_name(checker, enum_decl->name)) {
    type_checker_set_error_at_location(checker, enum_decl_node->location,
                                       "Type '%s' already declared",
                                       enum_decl->name);
    return 0;
  }

  if (is_tagged) {
    return type_checker_process_tagged_enum(checker, enum_decl_node);
  }

  Type *new_enum_type = type_create(TYPE_ENUM, enum_decl->name);
  if (!new_enum_type) {
    type_checker_set_error_at_location(checker, enum_decl_node->location,
                                       "Failed to create enum type");
    return 0;
  }
  new_enum_type->size = 8;
  new_enum_type->alignment = 8;
  if (enum_decl->base_type) {
    Type *base = type_checker_get_type_by_name(checker, enum_decl->base_type);
    if (!base || !type_checker_is_integer_type(base) ||
        base->kind == TYPE_BOOL || base->kind == TYPE_CHAR) {
      type_destroy(new_enum_type);
      type_checker_set_error_at_location(
          checker, enum_decl_node->location,
          "Enum '%s' gives '%s' as its width; the width is an integer type "
          "such as uint8, int32 or uint32",
          enum_decl->name, enum_decl->base_type);
      return 0;
    }
    new_enum_type->enum_base = base;
    new_enum_type->size = base->size;
    new_enum_type->alignment = base->size;
  }
  if (!type_alloc_enum_members(new_enum_type, enum_decl->variant_count)) {
    type_destroy(new_enum_type);
    type_checker_set_error_at_location(checker, enum_decl_node->location,
                                       "Out of memory recording enum members");
    return 0;
  }
  type_checker_intern_type(checker, new_enum_type);
  type_checker_set_qualified_name(checker, new_enum_type,
                                  enum_decl_node->location.filename);

  Symbol *enum_symbol =
      symbol_create(enum_decl->name, SYMBOL_ENUM, new_enum_type);
  if (!enum_symbol) {
    type_destroy(new_enum_type);
    return 0;
  }
  if (!symbol_table_declare(checker->symbol_table, enum_symbol)) {
    symbol_destroy(enum_symbol);
    return 0;
  }

  long long current_val = 0;
  for (size_t i = 0; i < enum_decl->variant_count; i++) {
    EnumVariant *variant = &enum_decl->variants[i];

    if (variant->value) {
      ASTNode *val_node = variant->value;
      if (val_node->type == AST_NUMBER_LITERAL) {
        current_val = ((NumberLiteral *)val_node->data)->int_value;
      } else if (val_node->type == AST_UNARY_EXPRESSION &&
                 ((UnaryExpression *)val_node->data)->operand->type ==
                     AST_NUMBER_LITERAL &&
                 strcmp(((UnaryExpression *)val_node->data)->operator, "-") ==
                     0) {
        current_val = -((NumberLiteral *)((UnaryExpression *)val_node->data)
                            ->operand->data)
                           ->int_value;
      } else {
        type_checker_set_error_at_location(
            checker, val_node->location,
            "Enum variant initializer must be a constant integer");
        return 0;
      }
    }

    for (size_t earlier = 0; earlier < i; earlier++) {
      if (strcmp(enum_decl->variants[earlier].name, variant->name) == 0) {
        type_checker_set_error_at_location(
            checker, enum_decl_node->location,
            "Enum '%s' declares variant '%s' twice", enum_decl->name,
            variant->name);
        return 0;
      }
    }

    if (new_enum_type->enum_base && new_enum_type->size < 8) {
      int is_unsigned = new_enum_type->enum_base->kind == TYPE_UINT8 ||
                        new_enum_type->enum_base->kind == TYPE_UINT16 ||
                        new_enum_type->enum_base->kind == TYPE_UINT32;
      unsigned bits = (unsigned)new_enum_type->size * 8u;
      long long low = is_unsigned ? 0 : -(1LL << (bits - 1));
      long long high =
          is_unsigned ? (long long)((1ULL << bits) - 1) : (1LL << (bits - 1)) - 1;
      if (current_val < low || current_val > high) {
        type_checker_set_error_at_location(
            checker,
            variant->value ? variant->value->location
                           : enum_decl_node->location,
            "Enum '%s' variant '%s' is %lld, which does not fit its width "
            "'%s' (%lld to %lld)",
            enum_decl->name, variant->name, current_val,
            enum_decl->base_type, low, high);
        return 0;
      }
    }
    if (new_enum_type->enum_base && new_enum_type->enum_base->kind ==
                                        TYPE_UINT64 && current_val < 0) {
      type_checker_set_error_at_location(
          checker,
          variant->value ? variant->value->location : enum_decl_node->location,
          "Enum '%s' variant '%s' is negative, and its width 'uint64' holds "
          "no negative value",
          enum_decl->name, variant->name);
      return 0;
    }
    if (!type_checker_declare_enum_constant(checker, new_enum_type,
                                            variant->bare_name, current_val)) {
      return 0;
    }
    type_set_enum_member(new_enum_type, i, variant->name, current_val);
    current_val++;
  }

  return 1;
}

static int type_checker_process_deferred(TypeChecker *checker,
                                   ASTNode *declaration,
                                   int *handled) {
  *handled = 1;
  switch (declaration->type) {
  case AST_DEFER_STATEMENT:
    type_checker_set_error_at_location(checker, declaration->location,
                                       "Defer statement outside of a function");
    return 0;

  case AST_ERRDEFER_STATEMENT:
    type_checker_set_error_at_location(
        checker, declaration->location,
        "Errdefer statement outside of a function");
    return 0;

  case AST_FUNCTION_CALL: {
    CallExpression *call = (CallExpression *)declaration->data;
    if (call && call->function_name &&
        strcmp(call->function_name, "static_assert") == 0) {
      return type_checker_validate_static_assert(checker, call,
                                                 declaration->location);
    }
    type_checker_set_error_at_location(
        checker, declaration->location,
        "A call to '%s' cannot stand at file scope. File scope holds "
        "declarations; move the call into a function body",
        call && call->function_name ? call->function_name : "a function");
    if (checker->error_reporter)
      error_reporter_set_last_label(checker->error_reporter,
                                    "this call needs a function to run in");
    return 0;
  }

  default:
    *handled = 0;
    break;
  }
  return 0;
}

static int type_checker_check_declared_address_space(
    TypeChecker *checker, ASTNode *declaration, VarDeclaration *var_decl,
    Scope *current_scope, Type **var_type_io) {
  Type *var_type = *var_type_io;
  FunctionDeclaration *owner =
      checker->current_function_decl &&
              checker->current_function_decl->type == AST_FUNCTION_DECLARATION
          ? (FunctionDeclaration *)checker->current_function_decl->data
          : NULL;
  if (!owner || !owner->is_kernel || !current_scope ||
      current_scope->type == SCOPE_GLOBAL) {
    type_checker_set_error_at_location(
        checker, declaration->location,
        "%s storage is only legal inside a GPU kernel",
        var_decl->address_space == AST_ADDRESS_SPACE_WORKGROUP ? "workgroup"
                                                               : "private");
    return 0;
  }
  if (var_decl->is_const || var_decl->is_extern || var_decl->is_exported) {
    type_checker_set_error_at_location(
        checker, declaration->location,
        "GPU address-space storage must be a local 'var' binding");
    return 0;
  }
  if (var_decl->initializer) {
    type_checker_set_error_at_location(
        checker, declaration->location,
        "%s storage cannot have a declaration initializer; initialize "
        "elements explicitly",
        var_decl->address_space == AST_ADDRESS_SPACE_WORKGROUP ? "workgroup"
                                                               : "private");
    return 0;
  }
  int is_static_storage =
      var_type && var_type->kind == TYPE_ARRAY && var_type->base_type &&
      var_type->array_size > 0 && var_type->array_size <= UINT32_MAX;
  int is_static_view = var_type && var_type->kind == TYPE_SLICE &&
                       var_type->base_type && var_type->view_extents[0] > 0;
  type_checker_note_device_type_in(
      checker, var_decl->name, var_type,
      var_decl->address_space == AST_ADDRESS_SPACE_WORKGROUP
          ? DEVICE_SPACE_SHARED
          : DEVICE_SPACE_LOCAL,
      declaration->location);
  int is_dynamic_workgroup_view =
      var_type && var_type->kind == TYPE_POINTER && var_type->base_type &&
      var_decl->address_space == AST_ADDRESS_SPACE_WORKGROUP;
  if (!is_static_storage && !is_static_view && !is_dynamic_workgroup_view) {
    type_checker_set_error_at_location(
        checker, declaration->location,
        "GPU address-space storage requires a statically sized array type "
        "with at most %u elements, or a pointer type for a dynamic "
        "workgroup view",
        UINT32_MAX);
    return 0;
  }
  Type *element_type = var_type->base_type;
  switch (element_type->kind) {
  case TYPE_INT8:
  case TYPE_INT16:
  case TYPE_INT32:
  case TYPE_INT64:
  case TYPE_UINT8:
  case TYPE_UINT16:
  case TYPE_UINT32:
  case TYPE_UINT64:
  case TYPE_BOOL:
  case TYPE_FLOAT32:
  case TYPE_FLOAT64:
  case TYPE_FLOAT16:
  case TYPE_BFLOAT16:
    break;
  default:
    type_checker_set_error_at_location(
        checker, declaration->location,
        "GPU address-space binding '%s' must have a scalar numeric element "
        "type",
        var_decl->name);
    return 0;
  }
  return 1;
}

static int type_checker_check_address_space(TypeChecker *checker,
                                            ASTNode *declaration,
                                            VarDeclaration *var_decl,
                                            Scope *current_scope,
                                            Type **var_type_io) {
  Type *var_type = *var_type_io;
  if (type_checker_is_tile(var_type)) {
    return type_checker_check_tile_declaration(checker, declaration, var_decl,
                                               current_scope, var_type);
  }
  if (var_decl->address_space != AST_ADDRESS_SPACE_DEFAULT) {
    return type_checker_check_declared_address_space(
        checker, declaration, var_decl, current_scope, var_type_io);
  }
  *var_type_io = var_type;
  return 1;
}

static int type_checker_is_number_literal(const ASTNode *node) {
  if (node && node->type == AST_UNARY_EXPRESSION && node->data) {
    const UnaryExpression *unary = (const UnaryExpression *)node->data;
    if (unary->operator && strcmp(unary->operator, "-") == 0) {
      node = unary->operand;
    }
  }
  return node && node->type == AST_NUMBER_LITERAL && node->data &&
         !((const NumberLiteral *)node->data)->is_char;
}

static const ASTNode *type_checker_find_promotion(const ASTNode *expression) {
  if (!expression || !expression->data) {
    return NULL;
  }
  if (expression->type == AST_UNARY_EXPRESSION) {
    const UnaryExpression *unary = (const UnaryExpression *)expression->data;
    int keeps_operand_type =
        unary->operator && (strcmp(unary->operator, "-") == 0 ||
                            strcmp(unary->operator, "+") == 0 ||
                            strcmp(unary->operator, "~") == 0);
    return keeps_operand_type ? type_checker_find_promotion(unary->operand)
                              : NULL;
  }
  if (expression->type == AST_BINARY_EXPRESSION) {
    const BinaryExpression *binary = (const BinaryExpression *)expression->data;
    const char *op = binary->operator;
    Type *left;
    Type *right;
    Type *result = expression->resolved_type;
    const ASTNode *inner;
    if (!op || strcmp(op, "==") == 0 || strcmp(op, "!=") == 0 ||
        strcmp(op, "<") == 0 || strcmp(op, ">") == 0 || strcmp(op, "<=") == 0 ||
        strcmp(op, ">=") == 0 || strcmp(op, "&&") == 0 ||
        strcmp(op, "||") == 0) {
      return NULL;
    }
    inner = type_checker_find_promotion(binary->left);
    if (inner) {
      return inner;
    }
    inner = type_checker_find_promotion(binary->right);
    if (inner) {
      return inner;
    }
    left = binary->left ? binary->left->resolved_type : NULL;
    right = binary->right ? binary->right->resolved_type : NULL;
    if (!left || !right || !result) {
      return expression;
    }
    if (strcmp(op, "<<") == 0 || strcmp(op, ">>") == 0) {
      return type_checker_types_equal(result, left) ? NULL : expression;
    }
    if (type_checker_types_equal(left, right) ||
        (left->kind == TYPE_POINTER && type_checker_is_integer_type(right)) ||
        type_checker_is_number_literal(binary->right)) {
      return type_checker_types_equal(result, left) ? NULL : expression;
    }
    if (right->kind == TYPE_POINTER && type_checker_is_integer_type(left)) {
      return NULL;
    }
    if (type_checker_is_number_literal(binary->left)) {
      return type_checker_types_equal(result, right) ? NULL : expression;
    }
    return expression;
  }
  return NULL;
}

static int type_checker_refuse_inferred_binding(TypeChecker *checker,
                                                ASTNode *declaration,
                                                VarDeclaration *var_decl,
                                                const char *why,
                                                const char *type_name) {
  type_checker_set_error_at_location(
      checker, declaration->location,
      "'%s' needs a written type: %s; write '%s %s: %s = ...'", var_decl->name,
      why, var_decl->is_const ? "const" : "var", var_decl->name, type_name);
  return 0;
}

int type_checker_append_type_text(const Type *type, char *text,
                                         size_t capacity, size_t *used) {
  if (*used >= capacity) {
    return 0;
  }
  if (!type || type->kind != TYPE_FUNCTION_POINTER) {
    const char *name = type ? type->name : "void";
    if (!name) {
      return 0;
    }
    *used += (size_t)snprintf(text + *used, capacity - *used, "%s", name);
    return *used < capacity;
  }
  *used += (size_t)snprintf(text + *used, capacity - *used, "%s(",
                            type->closure_env ? "Fn" : "fn");
  for (size_t i = 0; i < type->fn_param_count; i++) {
    if (*used >= capacity) {
      return 0;
    }
    if (i > 0) {
      *used += (size_t)snprintf(text + *used, capacity - *used, ",");
    }
    if (!type->fn_param_types[i] ||
        !type_checker_append_type_text(type->fn_param_types[i], text, capacity,
                                       used)) {
      return 0;
    }
  }
  if (*used >= capacity) {
    return 0;
  }
  *used += (size_t)snprintf(text + *used, capacity - *used, ")->");
  return type_checker_append_type_text(type->fn_return_type, text, capacity,
                                       used);
}

static const char *type_checker_undecided_constructor(TypeChecker *checker,
                                                      const ASTNode *initializer) {
  const char *name = NULL;
  const Symbol *symbol;
  if (initializer->type == AST_FUNCTION_CALL && initializer->data) {
    const CallExpression *call = (const CallExpression *)initializer->data;
    name = call->object ? NULL : call->function_name;
  } else if (initializer->type == AST_IDENTIFIER && initializer->data) {
    name = ((const Identifier *)initializer->data)->name;
  }
  symbol = name ? symbol_table_lookup(checker->symbol_table, name) : NULL;
  return symbol && symbol->kind == SYMBOL_TAGGED_ENUM_CONSTRUCTOR &&
                 symbol->data.constructor.is_undecided
             ? name
             : NULL;
}

static int type_checker_infer_binding_type(TypeChecker *checker,
                                           ASTNode *declaration,
                                           VarDeclaration *var_decl,
                                           Type *init_type, Type **var_type_io) {
  const ASTNode *promotion = type_checker_find_promotion(var_decl->initializer);
  const char *constructor =
      type_checker_undecided_constructor(checker, var_decl->initializer);
  Type *named = NULL;
  const char *written = init_type->name;
  char signature[1024];
  if (init_type->kind == TYPE_VOID) {
    return type_checker_refuse_inferred_binding(
        checker, declaration, var_decl, "its initializer returns nothing",
        "<type>");
  }
  if (constructor) {
    char why[256];
    snprintf(why, sizeof(why),
             "a bare '%s' does not say which enum it builds", constructor);
    return type_checker_refuse_inferred_binding(checker, declaration, var_decl,
                                                why, "<type>");
  }
  if (promotion) {
    const BinaryExpression *binary = (const BinaryExpression *)promotion->data;
    const char *result = promotion->resolved_type && promotion->resolved_type->name
                             ? promotion->resolved_type->name
                             : "?";
    type_checker_set_error_at_location(
        checker, promotion->location,
        "'%s' needs a written type: '%s %s %s' gives '%s' by promotion, so the "
        "line does not say it; write '%s %s: %s = ...'",
        var_decl->name,
        binary->left->resolved_type && binary->left->resolved_type->name
            ? binary->left->resolved_type->name
            : "?",
        binary->operator,
        binary->right->resolved_type && binary->right->resolved_type->name
            ? binary->right->resolved_type->name
            : "?",
        result, var_decl->is_const ? "const" : "var", var_decl->name, result);
    return 0;
  }
  if (init_type->kind == TYPE_FUNCTION_POINTER) {
    size_t used = 0;
    if (type_checker_append_type_text(init_type, signature, sizeof(signature),
                                      &used)) {
      written = signature;
      named = type_checker_get_type_by_name(checker, signature);
    }
  } else if (init_type->name) {
    named = type_checker_get_type_by_name(checker, init_type->name);
    if (named && !type_checker_types_equal(named, init_type)) {
      named = NULL;
    }
  }
  if (!named) {
    return type_checker_refuse_inferred_binding(
        checker, declaration, var_decl,
        "the type of its initializer has no name it could be written with",
        "<type>");
  }
  if (var_decl->type_is_inferred && var_decl->type_name) {
    Type *stated = type_checker_get_type_by_name(checker, var_decl->type_name);
    if (!stated || !type_checker_types_equal(stated, named)) {
      char why[512];
      snprintf(why, sizeof(why),
               "the generic and closure passes read its initializer as '%s' "
               "and the type checker found '%s'",
               var_decl->type_name, written);
      return type_checker_refuse_inferred_binding(checker, declaration,
                                                  var_decl, why, written);
    }
  }
  var_decl->type_name = (char *)string_intern(written);
  var_decl->type_is_inferred = 1;
  *var_type_io = named;
  return 1;
}

static void type_checker_note_failed_binding(TypeChecker *checker,
                                             const char *name) {
  if (checker->failed_bindings_owner != checker->current_function) {
    checker->failed_bindings_owner = checker->current_function;
    checker->failed_binding_count = 0;
  }
  if (checker->failed_binding_count < sizeof(checker->failed_bindings) /
                                           sizeof(checker->failed_bindings[0])) {
    checker->failed_bindings[checker->failed_binding_count++] = name;
  }
}

static void type_checker_report_undeclared_assignment(TypeChecker *checker,
                                                      ASTNode *declaration,
                                                      const char *name) {
  char *closest =
      symbol_table_suggest_similar(checker->symbol_table, name, NULL, 0);
  if (closest) {
    free(closest);
    type_checker_report_undefined_symbol(checker, declaration->location, name,
                                         "variable");
    return;
  }
  char message[256];
  char help[256];
  snprintf(message, sizeof(message),
           "'%s' is assigned here but was never declared", name);
  snprintf(help, sizeof(help),
           "declare it with its first value: `var %s = ...;`", name);
  type_checker_error_help(checker, declaration->location, name, message,
                          "not declared", help);
}

static int type_checker_settle_inferred_binding(
    TypeChecker *checker, ASTNode *declaration, VarDeclaration *var_decl,
    Scope *current_scope, Type *init_type, Type **var_type_io,
    int *poisoned_io) {
  if (*var_type_io || var_decl->structural_type || !current_scope ||
      current_scope->type == SCOPE_GLOBAL) {
    return 1;
  }
  if (!type_checker_infer_binding_type(checker, declaration, var_decl,
                                       init_type, var_type_io)) {
    *var_type_io = init_type;
    *poisoned_io = 1;
    return 1;
  }
  return !type_checker_is_tile(*var_type_io) ||
         type_checker_check_address_space(checker, declaration, var_decl,
                                          current_scope, var_type_io);
}

static int signed_integer_bits(const Type *type) {
  switch (type ? type->kind : TYPE_VOID) {
  case TYPE_INT8: return 8;
  case TYPE_INT16: return 16;
  case TYPE_INT32: return 32;
  case TYPE_INT64: return 64;
  default: return 0;
  }
}

static void type_checker_warn_global_constant_wrap(TypeChecker *checker,
                                                   ASTNode *expression,
                                                   int depth) {
  if (!expression || depth > 64 || !checker->error_reporter) {
    return;
  }
  for (size_t i = 0; i < expression->child_count; i++) {
    type_checker_warn_global_constant_wrap(checker, expression->children[i],
                                           depth + 1);
  }
  if (expression->type != AST_BINARY_EXPRESSION || !expression->data) {
    return;
  }
  BinaryExpression *binary = (BinaryExpression *)expression->data;
  int bits = signed_integer_bits(expression->resolved_type);
  long long left = 0;
  long long right = 0;
  long long result = 0;
  int wraps;
  if (!bits || !binary->operator || binary->operator[1] != '\0' ||
      (binary->operator[0] != '+' && binary->operator[0] != '-' &&
       binary->operator[0] != '*') ||
      !signed_integer_bits(binary->left ? binary->left->resolved_type : NULL) ||
      !signed_integer_bits(binary->right ? binary->right->resolved_type
                                         : NULL) ||
      !type_checker_eval_integer_constant_with_checker(checker, binary->left,
                                                       &left) ||
      !type_checker_eval_integer_constant_with_checker(checker, binary->right,
                                                       &right)) {
    return;
  }
  wraps = binary->operator[0] == '+'   ? __builtin_add_overflow(left, right, &result)
          : binary->operator[0] == '-' ? __builtin_sub_overflow(left, right, &result)
                                       : __builtin_mul_overflow(left, right, &result);
  if (!wraps && bits < 64) {
    long long limit = 1LL << (bits - 1);
    wraps = result < -limit || result >= limit;
  }
  if (!wraps) {
    return;
  }
  char message[512];
  char help[256];
  snprintf(message, sizeof(message),
           "The constant `%lld %s %lld` does not fit `%s` and wraps", left,
           binary->operator, right, expression->resolved_type->name);
  if (bits < 64) {
    snprintf(help, sizeof(help),
             "write one operand with a cast to a wider type, for example "
             "`(int64)%lld`, and declare the constant that wide",
             left);
  } else {
    snprintf(help, sizeof(help),
             "no wider integer exists; write it in `uint64` if the wrap is "
             "intended");
  }
  error_reporter_add_warning_with_suggestion(checker->error_reporter,
                                             ERROR_SEMANTIC,
                                             expression->location, message,
                                             help);
  error_reporter_set_last_code(checker->error_reporter, "M0124");
}

static void type_checker_widen_literal_arithmetic(Type *destination,
                                                  ASTNode *expression) {
  if (destination && destination->name) {
    ast_widen_literal_arithmetic(destination->name, expression);
  }
}

static int type_checker_check_variable_initializer(
    TypeChecker *checker, ASTNode *declaration,
    VarDeclaration *var_decl, Scope *current_scope, Type **var_type_io,
    int *poisoned_io) {
  Type *var_type = *var_type_io;
  int poisoned = *poisoned_io;
  if (var_decl->initializer && var_decl->initializer->type == AST_VALUE_SCOPE &&
      (var_decl->is_const ||
       (current_scope && current_scope->type == SCOPE_GLOBAL))) {
    ASTNode *picked =
        type_checker_pick_constant_value(checker, var_decl->initializer);
    if (picked) {
      ast_replace_child(declaration, var_decl->initializer, picked);
      var_decl->initializer = picked;
    }
  }
  if (var_decl->initializer) {
    size_t reports_before =
        checker->error_reporter ? checker->error_reporter->count : 0;
    checker->aggregate_target_type =
        var_decl->initializer->type == AST_AGGREGATE_LITERAL ||
                var_decl->initializer->type == AST_FUNCTION_CALL ||
                var_decl->initializer->type == AST_IDENTIFIER ||
                var_decl->initializer->type == AST_VALUE_SCOPE
            ? var_type
            : NULL;
    checker->aggregate_requires_constant =
        var_decl->is_const ||
        (current_scope && current_scope->type == SCOPE_GLOBAL);
    Type *init_type = type_checker_infer_type(checker, var_decl->initializer);
    checker->aggregate_target_type = NULL;
    checker->aggregate_requires_constant = 0;
    if (!init_type) {
      int already_reported =
          checker->error_reporter
              ? checker->error_reporter->count > reports_before
              : checker->has_error;
      if (!already_reported) {
        type_checker_set_error_at_location(
            checker, var_decl->initializer->location,
            "Cannot infer type of initializer for variable '%s'",
            var_decl->name);
      }
      checker->has_error = 1;
      if (!var_type) {
        type_checker_note_failed_binding(checker, var_decl->name);
        return 0;
      }
      poisoned = 1;
    }
    if (init_type && current_scope && current_scope->type == SCOPE_GLOBAL &&
        checker->error_reporter && checker->error_reporter->filename &&
        declaration->location.filename &&
        strcmp(declaration->location.filename,
               checker->error_reporter->filename) == 0) {
      type_checker_warn_global_constant_wrap(checker, var_decl->initializer, 0);
    }
    if (!poisoned &&
        !type_checker_settle_inferred_binding(checker, declaration, var_decl,
                                              current_scope, init_type,
                                              &var_type, &poisoned)) {
      return 0;
    }
    if (!poisoned && var_type) {
      if (init_type && init_type->kind == TYPE_FUNCTION_POINTER &&
          init_type->closure_env &&
          !(var_type->kind == TYPE_FUNCTION_POINTER && var_type->closure_env)) {
        char var_type_room[160];
        type_checker_set_error_at_location(
            checker, var_decl->initializer->location,
            "a capturing closure cannot be stored in a plain function-pointer "
            "type '%s'; declare '%s' with a closure type 'Fn(...)' instead",
            type_checker_spell_type(var_type, var_type_room,
                                    sizeof(var_type_room)),
            var_decl->name);
        poisoned = 1;
      }
      else if (type_is_comptime_only(init_type) &&
               !type_is_comptime_only(var_type)) {
        type_checker_reject_comptime_escape(
            checker, var_decl->initializer->location, init_type);
        poisoned = 1;
      } else if (!(type_checker_takes_null(var_type, var_decl->initializer)) &&
          !type_checker_is_assignable_from(checker, var_type, init_type,
                                           var_decl->initializer)) {
        type_checker_report_assign_mismatch(
            checker, var_decl->initializer,
            var_decl->initializer->location, var_type, init_type);
        poisoned = 1;
      } else {
        type_checker_warn_integer_division(checker, var_type,
                                           var_decl->initializer);
      }
    } else if (poisoned) {
    } else if (var_decl->structural_type ||
               (var_decl->is_const &&
                (!current_scope || current_scope->type == SCOPE_GLOBAL))) {
      var_type = init_type;
      if (var_decl->is_loop_element && var_type &&
          var_type->kind == TYPE_STRUCT && var_type->name) {
        var_decl->loop_element_type = string_intern(var_type->name);
      }
      if (var_decl->structural_type) {
        Type *narrowed = type_checker_narrow_to_target_word(checker, var_type);
        if (narrowed && narrowed->name) {
          char *narrowed_name = strdup(narrowed->name);
          if (!narrowed_name) {
            type_checker_set_error_at_location(
                checker, declaration->location,
                "Out of memory narrowing '%s' to the target's word",
                var_decl->name);
            return 0;
          }
          free(var_decl->type_name);
          var_decl->type_name = narrowed_name;
          var_type = narrowed;
        }
      }
    } else {
      type_checker_set_error_at_location(
          checker, declaration->location,
          "global variable '%s' requires an explicit type: write 'var %s: "
          "<type> = ...' (only a local binding may leave it off)",
          var_decl->name, var_decl->name);
      var_type = init_type;
      poisoned = 1;
    }
  } else if (!var_type) {
    type_checker_set_error_at_location(
        checker, declaration->location,
        "Variable '%s' must have either a type annotation or an initializer",
        var_decl->name);
    return 0;
  }
  *var_type_io = var_type;
  *poisoned_io = poisoned;
  return 1;
}

static int type_checker_declare_comptime_const(
    TypeChecker *checker, ASTNode *declaration,
    VarDeclaration *var_decl, Type *var_type, int poisoned,
    int *handled) {
  *handled = 1;
  if (var_type && type_contains_comptime_only(var_type)) {
    if (!var_decl->is_const || !type_is_comptime_only(var_type)) {
      type_checker_reject_no_runtime_repr(checker, declaration->location,
                                          var_type);
      return 0;
    }
    if (!var_decl->initializer) {
      type_checker_set_error_at_location(
          checker, declaration->location,
          "Constant '%s' must have an initializer", var_decl->name);
      return 0;
    }
    if (poisoned) {
      return 0;
    }
    ComptimeValue folded = comptime_none();
    if (!type_checker_eval_comptime(checker, var_decl->initializer,
                                    &folded) ||
        (var_type->kind == TYPE_TYPE && folded.kind != COMPTIME_TYPE_REF) ||
        (var_type->kind == TYPE_FIELD &&
         folded.kind != COMPTIME_FIELD_REF)) {
      type_checker_set_error_at_location(
          checker, var_decl->initializer->location,
          "Constant '%s' initializer must be a compile-time %s value",
          var_decl->name, var_type->name);
      return 0;
    }
    if (symbol_table_lookup_current_scope(checker->symbol_table,
                                          var_decl->name)) {
      type_checker_report_duplicate_declaration(
          checker, declaration->location, var_decl->name);
      return 0;
    }
    Symbol *const_symbol =
        symbol_create(var_decl->name, SYMBOL_CONSTANT, var_type);
    if (!const_symbol) {
      type_checker_set_error_at_location(
          checker, declaration->location,
          "Failed to create symbol for constant '%s'", var_decl->name);
      return 0;
    }
    const_symbol->comptime_value = folded;
    const_symbol->is_initialized = 1;
    const_symbol->is_immutable = 1;
    const_symbol->decl_line = declaration->location.line;
    const_symbol->decl_column = declaration->location.column;
    const_symbol->decl_file = declaration->location.filename;
    if (!symbol_table_declare(checker->symbol_table, const_symbol)) {
      type_checker_report_duplicate_declaration(
          checker, declaration->location, var_decl->name);
      symbol_destroy(const_symbol);
      return 0;
    }
    return 1;
  }
  *handled = 0;
  return 1;
}

static int type_checker_fold_const_string(TypeChecker *checker,
                                          VarDeclaration *var_decl,
                                          ASTNode *declaration,
                                          const Type *var_type) {
  ComptimeValue folded = comptime_none();
  ASTNode *replacement;
  if (!checker || !var_decl || !var_decl->is_const || !var_decl->initializer ||
      !var_type || var_type->kind != TYPE_STRING ||
      var_decl->initializer->type == AST_STRING_LITERAL) {
    return 0;
  }
  if (!type_checker_eval_comptime(checker, var_decl->initializer, &folded) ||
      folded.kind != COMPTIME_STRING || !folded.as.string.value) {
    return 0;
  }
  replacement = ast_create_string_literal(folded.as.string.value,
                                          strlen(folded.as.string.value),
                                          var_decl->initializer->location);
  if (!replacement) {
    return 0;
  }
  for (size_t i = 0; declaration && i < declaration->child_count; i++) {
    if (declaration->children[i] == var_decl->initializer) {
      declaration->children[i] = replacement;
    }
  }
  var_decl->initializer = replacement;
  return 1;
}

static int type_checker_check_global_initializer(
    TypeChecker *checker, ASTNode *declaration,
    VarDeclaration *var_decl, Type *var_type, Scope *current_scope,
    int *poisoned_io) {
  int poisoned = *poisoned_io;
  type_checker_fold_const_string(checker, var_decl, declaration, var_type);
  if (!poisoned && var_decl->initializer && !var_decl->is_extern && var_type &&
      (var_type->kind == TYPE_STRUCT || var_type->kind == TYPE_ARRAY) &&
      var_decl->initializer->type != AST_AGGREGATE_LITERAL &&
      var_decl->initializer->type != AST_FUNCTION_CALL &&
      (!current_scope || current_scope->type == SCOPE_GLOBAL)) {
    type_checker_set_error_at_location(
        checker, var_decl->initializer->location,
        "a global of aggregate type must be initialized with an aggregate "
        "literal (%s), whose value is known at compile time; '%s' has type "
        "'%s'",
        var_type->kind == TYPE_STRUCT ? "'{ field: value, ... }'"
                                      : "'[ value, ... ]'",
        var_decl->name, var_type->name ? var_type->name : "?");
    checker->has_error = 1;
    poisoned = 1;
  }

  if (!poisoned && var_decl->initializer && !var_decl->is_extern && var_type &&
      !var_decl->computed_initializer &&
      var_type->kind != TYPE_STRUCT && var_type->kind != TYPE_ARRAY &&
      (!current_scope || current_scope->type == SCOPE_GLOBAL) &&
       !(var_decl->is_const && type_checker_is_numeric_type(var_type)) &&
      !layoutable_global_initializer(checker, var_type, var_decl->initializer,
                                    1)) {
    type_checker_set_error_at_location(
        checker, var_decl->initializer->location,
        "a global's initializer must be known at compile time; '%s' is "
        "initialized with a value that is only available at run time. Move "
        "the initialization into a function, or make the initializer a "
        "constant expression",
        var_decl->name);
    checker->has_error = 1;
    poisoned = 1;
  }
  *poisoned_io = poisoned;
  return 1;
}

static int type_checker_fold_const_value(
    TypeChecker *checker, ASTNode *declaration,
    VarDeclaration *var_decl, Type *var_type, Scope *current_scope,
    int *has_folded_value_io, int poisoned, int *folded_is_float_io,
    long long *folded_integer_value_io, double *folded_float_value_io) {
  int folded_is_float = *folded_is_float_io;
  long long folded_integer_value = *folded_integer_value_io;
  double folded_float_value = *folded_float_value_io;
if (var_decl->is_const) {
  if (!var_decl->initializer) {
    type_checker_set_error_at_location(
        checker, declaration->location,
        "Constant '%s' must have an initializer", var_decl->name);
    return 0;
  }
  if (!poisoned && type_checker_is_numeric_type(var_type) &&
      !var_decl->computed_initializer) {
    long long const_value = 0;
    double float_value = 0.0;
    int is_float = type_checker_is_floating_type(var_type);
    int evaluated = is_float
                        ? type_checker_eval_float_constant_with_checker(
                              checker, var_decl->initializer, &float_value)
                        : type_checker_eval_integer_constant_with_checker(
                              checker, var_decl->initializer, &const_value);
    if (!evaluated) {
      type_checker_set_error_at_location(
          checker, var_decl->initializer->location,
          is_float
              ? "Constant '%s' initializer must be a compile-time "
                "constant expression"
              : "Constant '%s' initializer must be a compile-time integer "
                "constant expression",
          var_decl->name);
      return 0;
    }
    *has_folded_value_io = 1;
    folded_is_float = is_float;
    folded_integer_value = const_value;
    folded_float_value = float_value;
    if (current_scope && current_scope->type == SCOPE_GLOBAL && !is_float) {
      Symbol *existing = symbol_table_lookup_current_scope(
          checker->symbol_table, var_decl->name);
      if (existing && declaration->type_registered &&
          existing->kind == SYMBOL_CONSTANT && existing->has_constant_value &&
          existing->constant_integer_value == const_value &&
          existing->type == var_type) {
        return 2;
      }
      if (existing) {
        type_checker_report_duplicate_declaration(
            checker, declaration->location, var_decl->name);
        return 0;
      }
      Symbol *const_symbol =
          symbol_create(var_decl->name, SYMBOL_CONSTANT, var_type);
      if (!const_symbol) {
        type_checker_set_error_at_location(
            checker, declaration->location,
            "Failed to create symbol for constant '%s'", var_decl->name);
        return 0;
      }
      const_symbol->data.constant.value = const_value;
      const_symbol->has_constant_value = 1;
      const_symbol->constant_integer_value = const_value;
      const_symbol->is_initialized = 1;
      if (!symbol_table_declare(checker->symbol_table, const_symbol)) {
        type_checker_report_duplicate_declaration(
            checker, declaration->location, var_decl->name);
        symbol_destroy(const_symbol);
        return 0;
      }
      return 2;
    }
  }
}
  *folded_is_float_io = folded_is_float;
  *folded_integer_value_io = folded_integer_value;
  *folded_float_value_io = folded_float_value;
  return 1;
}

static int type_checker_track_local_initialization(
    TypeChecker *checker, ASTNode *declaration,
    VarDeclaration *var_decl, Symbol *var_symbol, Type *var_type) {
if (checker->current_function && !var_decl->is_extern) {
  Scope *declare_scope =
      symbol_table_get_current_scope(checker->symbol_table);
  if (declare_scope && declare_scope->type != SCOPE_GLOBAL) {
    int track_definite_init =
        !var_symbol->is_address_space_binding &&
        !type_checker_is_tile(var_type) &&
        !(var_type &&
          (var_type->kind == TYPE_ARRAY || var_type->kind == TYPE_STRUCT ||
           var_type->kind == TYPE_STRING));
    if (track_definite_init) {
      if (!type_checker_init_tracker_declare(
              checker, var_decl->name, var_decl->initializer != NULL)) {
        type_checker_set_error_at_location(
            checker, declaration->location,
            "Out of memory while tracking initialization state for '%s'",
            var_decl->name);
        return 0;
      }
    }

    if (var_type && var_type->kind == TYPE_POINTER) {
      long long known_extent = type_checker_extract_known_buffer_extent(
          checker, var_decl->initializer);
      long long known_alignment =
          type_checker_extract_known_pointer_alignment(
              checker, var_decl->initializer);
      if (!type_checker_buffer_extent_declare(checker, var_decl->name,
                                              known_extent,
                                              known_alignment)) {
        type_checker_set_error_at_location(
            checker, declaration->location,
            "Out of memory while tracking buffer extent for '%s'",
            var_decl->name);
        return 0;
      }
    }
  }
  }
  return 1;
}

const Type *type_checker_zero_rejecting(const Type *type, int depth) {
  if (!type || depth > 32) {
    return NULL;
  }
  if (type->refined_base && type->refine_has_range &&
      (type->refine_min > 0 || type->refine_max < 0)) {
    return type;
  }
  if (type->kind == TYPE_STRUCT) {
    for (size_t i = 0; type->field_types && i < type->field_count; i++) {
      const Type *found =
          type_checker_zero_rejecting(type->field_types[i], depth + 1);
      if (found) {
        return found;
      }
    }
  }
  if (type->kind == TYPE_ARRAY) {
    return type_checker_zero_rejecting(type->base_type, depth + 1);
  }
  return NULL;
}

int type_checker_refuse_zero_start(TypeChecker *checker, SourceLocation where,
                                   const Type *type, const char *what) {
  const Type *rejecting = type_checker_zero_rejecting(type, 0);
  if (!rejecting) {
    return 0;
  }
  type_checker_set_error_at_location(
      checker, where,
      "%s starts at zero, and '%s' holds only %lld to %lld; give it a value "
      "where it is made",
      what, rejecting->name ? rejecting->name : "?", rejecting->refine_min,
      rejecting->refine_max);
  return 1;
}

static int type_checker_declare_variable(
    TypeChecker *checker, ASTNode *declaration,
    VarDeclaration *var_decl, Type *var_type, Scope *current_scope,
    int *poisoned_io) {
  int poisoned = *poisoned_io;
  if (!poisoned && !var_decl->initializer && !var_decl->is_extern &&
      var_type &&
      (var_type->kind == TYPE_STRUCT || var_type->kind == TYPE_ARRAY ||
       !current_scope || current_scope->type == SCOPE_GLOBAL)) {
    char what[300];
    snprintf(what, sizeof(what), "'%s', declared with no initializer,",
             var_decl->name);
    if (type_checker_refuse_zero_start(checker, declaration->location,
                                       var_type, what)) {
      poisoned = 1;
    }
  }
  int has_folded_value = 0;
  int folded_is_float = 0;
  long long folded_integer_value = 0;
  double folded_float_value = 0.0;

  {
    int folded = type_checker_fold_const_value(
        checker, declaration, var_decl, var_type, current_scope,
        &has_folded_value, poisoned, &folded_is_float,
        &folded_integer_value, &folded_float_value);
    if (folded != 1) {
      return folded == 2 ? 1 : 0;
    }
  }

  Symbol *existing = symbol_table_lookup_current_scope(checker->symbol_table,
                                                       var_decl->name);
  if (existing) {
    if (existing->kind != SYMBOL_VARIABLE) {
      type_checker_report_duplicate_declaration_prev(
          checker, declaration->location, var_decl->name, existing);
      return 0;
    }
    if (existing->is_extern != var_decl->is_extern) {
      type_checker_set_error_at_location(
          checker, declaration->location,
          "Variable '%s' redeclared with conflicting extern/non-extern "
          "linkage",
          var_decl->name);
      return 0;
    }
    if (!var_decl->is_extern) {
      type_checker_report_duplicate_declaration_prev(
          checker, declaration->location, var_decl->name, existing);
      return 0;
    }
    if (!type_checker_types_equal(existing->type, var_type)) {
      type_checker_set_error_at_location(
          checker, declaration->location,
          "Extern variable '%s' redeclared with conflicting type",
          var_decl->name);
      return 0;
    }
    if (!type_checker_link_name_matches_symbol(existing, var_decl->name,
                                               var_decl->is_extern,
                                               var_decl->link_name)) {
      type_checker_set_error_at_location(
          checker, declaration->location,
          "Extern variable '%s' redeclared with conflicting link name",
          var_decl->name);
      return 0;
    }
    return 1;
  }

  Symbol *var_symbol =
      symbol_create(var_decl->name, SYMBOL_VARIABLE, var_type);
  if (var_symbol) {
    var_symbol->decl_line = declaration->location.line;
    var_symbol->decl_column = declaration->location.column;
    var_symbol->decl_file = declaration->location.filename;
  }
  if (!var_symbol) {
    type_checker_set_error_at_location(
        checker, declaration->location,
        "Failed to create symbol for variable '%s'", var_decl->name);
    return 0;
  }

  var_symbol->is_extern = var_decl->is_extern;
  var_symbol->is_immutable = var_decl->is_const;
  if (var_decl->is_const && var_decl->initializer &&
      var_decl->initializer->type == AST_AGGREGATE_LITERAL) {
    var_symbol->constant_initializer = var_decl->initializer;
  }
  if (var_decl->is_const && var_decl->initializer &&
      var_decl->initializer->type == AST_STRING_LITERAL &&
      var_decl->initializer->data) {
    const StringLiteral *literal =
        (const StringLiteral *)var_decl->initializer->data;
    if (literal->value) {
      var_symbol->comptime_value = comptime_string(string_intern(literal->value));
    }
  }
  if (has_folded_value) {
    var_symbol->has_constant_value = 1;
    var_symbol->constant_is_float = folded_is_float;
    var_symbol->constant_integer_value = folded_integer_value;
    var_symbol->constant_float_value = folded_float_value;
  }
  var_symbol->is_address_space_binding =
      var_decl->address_space != AST_ADDRESS_SPACE_DEFAULT;
  var_symbol->address_space =
      var_decl->address_space == AST_ADDRESS_SPACE_WORKGROUP
          ? MTLC_ADDRESS_SPACE_WORKGROUP
      : var_decl->address_space == AST_ADDRESS_SPACE_PRIVATE
          ? MTLC_ADDRESS_SPACE_PRIVATE
          : MTLC_ADDRESS_SPACE_DEFAULT;
  if (var_decl->is_extern) {
    const char *effective_link_name = type_checker_decl_link_name(
        var_decl->name, var_decl->is_extern, var_decl->link_name);
    var_symbol->link_name =
        effective_link_name ? strdup(effective_link_name) : NULL;
    if (!var_symbol->link_name) {
      type_checker_set_error_at_location(
          checker, declaration->location,
          "Failed to allocate link name for extern variable '%s'",
          var_decl->name);
      symbol_destroy(var_symbol);
      return 0;
    }
  }

  if (!symbol_table_declare(checker->symbol_table, var_symbol)) {
    type_checker_report_duplicate_declaration_prev(
        checker, declaration->location, var_decl->name,
        symbol_table_lookup_current_scope(checker->symbol_table,
                                          var_decl->name));
    symbol_destroy(var_symbol);
    return 0;
  }

  if (!type_checker_track_local_initialization(checker, declaration,
                                               var_decl, var_symbol,
                                               var_type)) {
    return 0;
  }
  *poisoned_io = poisoned;
  return 1;
}

static int type_checker_process_variable(TypeChecker *checker,
                                   ASTNode *declaration,
                                   int *handled) {
  *handled = 1;
  switch (declaration->type) {
  case AST_VAR_DECLARATION: {
    VarDeclaration *var_decl = (VarDeclaration *)declaration->data;
    if (!var_decl || !var_decl->name) {
      type_checker_set_error_at_location(checker, declaration->location,
                                         "Invalid variable declaration");
      return 0;
    }

    if (var_decl->link_name && !var_decl->is_extern) {
      type_checker_set_error_at_location(
          checker, declaration->location,
          "Link-name suffix is only allowed on extern declarations");
      return 0;
    }

    Scope *current_scope =
        symbol_table_get_current_scope(checker->symbol_table);
    if (var_decl->is_extern &&
        (!current_scope || current_scope->type != SCOPE_GLOBAL)) {
      type_checker_set_error_at_location(
          checker, declaration->location,
          "Extern declarations are only allowed at top level");
      return 0;
    }

    if (var_decl->is_extern && var_decl->initializer) {
      type_checker_set_error_at_location(
          checker, declaration->location,
          "Extern variable '%s' cannot have an initializer", var_decl->name);
      return 0;
    }
    if (var_decl->is_extern && !var_decl->type_name) {
      type_checker_set_error_at_location(
          checker, declaration->location,
          "Extern variable '%s' requires an explicit type annotation",
          var_decl->name);
      return 0;
    }

    if (current_scope && current_scope->type != SCOPE_GLOBAL) {
      Symbol *parameter = find_enclosing_parameter(checker, var_decl->name);
      if (parameter) {
        type_checker_report_parameter_shadow(checker, declaration->location,
                                             var_decl->name, parameter);
        return 0;
      }
    }

    Type *var_type = NULL;

    if (var_decl->type_name && !var_decl->type_is_inferred) {
      type_checker_bake_local_sizes(checker, &var_decl->type_name);
      var_type = type_checker_get_type_by_name(checker, var_decl->type_name);
      if (!var_type) {
        type_checker_report_undefined_symbol(checker, declaration->location,
                                             var_decl->type_name, "type");
        return 0;
      }
    }

    int poisoned = 0;
    if (!type_checker_check_address_space(checker, declaration, var_decl,
                                         current_scope, &var_type) ||
        !type_checker_check_variable_initializer(checker, declaration,
                                                 var_decl, current_scope,
                                                 &var_type, &poisoned)) {
      return 0;
    }
    {
      int const_handled = 0;
      int declared = type_checker_declare_comptime_const(
          checker, declaration, var_decl, var_type, poisoned,
          &const_handled);
      if (const_handled) {
        return declared;
      }
    }
    if (!type_checker_check_global_initializer(checker, declaration, var_decl,
                                               var_type, current_scope,
                                               &poisoned) ||
        !type_checker_declare_variable(checker, declaration, var_decl, var_type,
                                       current_scope, &poisoned)) {
      return 0;
    }
    return poisoned ? 0 : 1;
  }

  default:
    *handled = 0;
    break;
  }
  return 0;
}

static Symbol *type_checker_build_function_symbol(
    TypeChecker *checker, ASTNode *declaration,
    FunctionDeclaration *func_decl, Type *return_type) {
  Type **param_types = NULL;
  if (func_decl->parameter_count > 0) {
    param_types = malloc(func_decl->parameter_count * sizeof(Type *));
    if (!param_types) {
      type_checker_set_error_at_location(
          checker, declaration->location,
          "Memory allocation failed for function parameters");
      return 0;
    }

    for (size_t i = 0; i < func_decl->parameter_count; i++) {
      for (size_t j = i + 1; j < func_decl->parameter_count; j++) {
        if (strcmp(func_decl->parameter_names[i],
                   func_decl->parameter_names[j]) == 0) {
          type_checker_report_duplicate_declaration(
              checker, declaration->location, func_decl->parameter_names[i]);
          free(param_types);
          return 0;
        }
      }
    }

    type_checker_note_gathered_parameter(func_decl);
    for (size_t i = 0; i + 1 < func_decl->parameter_count; i++) {
      const char *written = func_decl->parameter_types[i];
      size_t written_length = written ? strlen(written) : 0;
      if (written_length > 4 &&
          strcmp(written + written_length - 4, "[..]") == 0) {
        type_checker_set_error_at_location(
            checker, declaration->location,
            "'%s' gathers the rest of the call's arguments, so it has to be "
            "the last parameter of '%s'",
            func_decl->parameter_names[i], func_decl->name);
        free(param_types);
        return 0;
      }
    }

    for (size_t i = 0; i < func_decl->parameter_count; i++) {
      param_types[i] = type_checker_get_type_by_name(
          checker, func_decl->parameter_types[i]);
      if (!param_types[i]) {
        type_checker_report_undefined_symbol(checker, declaration->location,
                                             func_decl->parameter_types[i],
                                             "type");
        free(param_types);
        return 0;
      }
      if (type_checker_reject_no_runtime_repr(checker, declaration->location,
                                              param_types[i])) {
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
      if (func_decl->is_kernel &&
          !gpu_kernel_parameter_type(param_types[i])) {
        type_checker_set_error_at_location(
            checker, declaration->location,
            "GPU kernel '%s' parameter '%s' has unsupported ABI type '%s'; "
            "use a scalar, a pointer, or a record built from those",
            func_decl->name, func_decl->parameter_names[i],
            param_types[i]->name ? param_types[i]->name : "unknown");
        free(param_types);
        return 0;
      }
    }
  }

  char **param_names_copy = NULL;
  if (func_decl->parameter_count > 0) {
    param_names_copy = malloc(func_decl->parameter_count * sizeof(char *));
    if (!param_names_copy) {
      if (param_types)
        free(param_types);
      type_checker_set_error_at_location(
          checker, declaration->location,
          "Memory allocation failed for function parameter names");
      return 0;
    }
    for (size_t i = 0; i < func_decl->parameter_count; i++) {
      param_names_copy[i] = strdup(func_decl->parameter_names[i]);
      if (!param_names_copy[i]) {
        for (size_t j = 0; j < i; j++) {
          free(param_names_copy[j]);
        }
        free(param_names_copy);
        if (param_types)
          free(param_types);
        type_checker_set_error_at_location(
            checker, declaration->location,
            "Memory allocation failed for parameter name copy");
        return 0;
      }
    }
  }

  Symbol *func_symbol =
      symbol_create(func_decl->name, SYMBOL_FUNCTION, return_type);
  if (!func_symbol) {
    type_checker_set_error_at_location(
        checker, declaration->location,
        "Memory allocation failed for function symbol");
    if (param_names_copy) {
      for (size_t i = 0; i < func_decl->parameter_count; i++) {
        free(param_names_copy[i]);
      }
      free(param_names_copy);
    }
    if (param_types)
      free(param_types);
    return 0;
  }

  func_symbol->data.function.parameter_count = func_decl->parameter_count;
  func_symbol->data.function.parameter_names = param_names_copy;
  func_symbol->data.function.parameter_types = param_types;
  func_symbol->data.function.return_type = return_type;
  func_symbol->is_kernel = func_decl->is_kernel;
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
      type_checker_set_error_at_location(
          checker, declaration->location,
          "Failed to allocate link name for extern function '%s'",
          func_decl->name);
      symbol_destroy(func_symbol);
      return 0;
    }
  }
  return func_symbol;
}

static int type_checker_function_result_missing(
    TypeChecker *checker, ASTNode *declaration,
    FunctionDeclaration *func_decl, Type *return_type) {
  int returns = 0;
  if (!func_decl->body || !return_type || return_type->kind == TYPE_VOID) {
    return 0;
  }
  if (func_decl->tail_must_yield &&
      type_checker_flow_completes(checker, func_decl->body)) {
    type_checker_set_error_at_location(
        checker, declaration->location,
        "Function '%s' can reach its end without a value; end each path with "
        "an expression and no ';', or with 'return'",
        func_decl->name ? func_decl->name : "<lambda>");
    return 1;
  }
  if (func_decl->is_naked || strcmp(func_decl->name, "main") == 0) {
    return 0;
  }
  returns = type_checker_ast_contains_node_type(func_decl->body,
                                                AST_RETURN_STATEMENT);
  if (returns && type_checker_flow_completes(checker, func_decl->body)) {
    char message[512];
    char help[256];
    snprintf(message, sizeof(message),
             "Function '%s' can reach its end without returning a '%s'; end "
             "the last path with 'return' or with an expression and no ';'",
             func_decl->name, return_type->name);
    snprintf(help, sizeof(help),
             "an `if` with no `else`, a loop that can stop, or a switch with "
             "no `default` lets control fall past it; add a final "
             "`return ...;` before the closing '}' of '%s'",
             func_decl->name);
    type_checker_error_help(checker, declaration->location, func_decl->name,
                            message, "some path ends without a return", help);
    return 1;
  }
  if (!returns) {
    type_checker_set_error_at_location(
        checker, declaration->location,
        "Function '%s' has non-void return type '%s' but contains no return "
        "statement",
        func_decl->name, return_type->name);
    return 1;
  }
  return 0;
}

static int type_checker_check_function_body(
    TypeChecker *checker, ASTNode *declaration,
    FunctionDeclaration *func_decl, Type *return_type) {
  Type **active_param_types =
      checker->current_function->data.function.parameter_types;
  if (func_decl->parameter_count > 0) {
    for (size_t i = 0; i < func_decl->parameter_count; i++) {
      Symbol *param_symbol =
          symbol_create(func_decl->parameter_names[i], SYMBOL_PARAMETER,
                        active_param_types ? active_param_types[i] : NULL);
      if (!param_symbol) {
        type_checker_set_error_at_location(
            checker, declaration->location,
            "Failed to create parameter symbol");
        symbol_table_exit_scope(checker->symbol_table);
        return 0;
      }
      if (func_decl->is_kernel && active_param_types &&
          active_param_types[i] &&
          active_param_types[i]->kind == TYPE_POINTER) {
        unsigned char declared = active_param_types[i]->device_space;
        if (declared == DEVICE_SPACE_SHARED ||
            declared == DEVICE_SPACE_LOCAL) {
          type_checker_set_error_at_location(
              checker, declaration->location,
              "kernel parameter '%s' is declared%s, and a launch has no%s "
              "address to pass; declare it 'global', 'constant', or leave it "
              "generic",
              func_decl->parameter_names[i],
              type_checker_device_space_word(declared),
              type_checker_device_space_word(declared));
          symbol_destroy(param_symbol);
          symbol_table_exit_scope(checker->symbol_table);
          return 0;
        }
        param_symbol->address_space =
            declared == DEVICE_SPACE_CONSTANT ? MTLC_ADDRESS_SPACE_CONSTANT
            : declared == DEVICE_SPACE_GENERIC ? MTLC_ADDRESS_SPACE_GENERIC
                                               : MTLC_ADDRESS_SPACE_GLOBAL;
      }
      param_symbol->decl_line = declaration->location.line;
      param_symbol->decl_column = declaration->location.column;
      param_symbol->decl_file = declaration->location.filename;
      type_checker_note_device_type(checker, func_decl->parameter_names[i],
                                    active_param_types
                                        ? active_param_types[i]
                                        : NULL,
                                    declaration->location);
      if (!symbol_table_declare(checker->symbol_table, param_symbol)) {
        type_checker_report_duplicate_declaration(
            checker, declaration->location, func_decl->parameter_names[i]);
        symbol_destroy(param_symbol);
        type_checker_init_tracker_reset(checker);
        symbol_table_exit_scope(checker->symbol_table);
        return 0;
      }
      if (!type_checker_init_tracker_declare(
              checker, func_decl->parameter_names[i], 1)) {
        type_checker_set_error_at_location(
            checker, declaration->location,
            "Out of memory while tracking parameter initialization");
        type_checker_init_tracker_reset(checker);
        symbol_table_exit_scope(checker->symbol_table);
        return 0;
      }
      Type *param_type = active_param_types ? active_param_types[i] : NULL;
      if (param_type && param_type->kind == TYPE_POINTER) {
        if (!type_checker_buffer_extent_declare(
                checker, func_decl->parameter_names[i], -1, -1)) {
          type_checker_set_error_at_location(
              checker, declaration->location,
              "Out of memory while tracking pointer parameter extent");
          type_checker_init_tracker_reset(checker);
          symbol_table_exit_scope(checker->symbol_table);
          return 0;
        }
      }
    }
  }

  if (func_decl->body &&
      !type_checker_check_statement(checker, func_decl->body)) {
    type_checker_init_tracker_reset(checker);
    symbol_table_exit_scope(checker->symbol_table);
    return 0;
  }
  if (func_decl->body && func_decl->is_kernel &&
      !type_checker_fold_kernel_literals(func_decl->body)) {
    type_checker_set_error_at_location(checker, declaration->location,
                                       "Out of memory folding constants");
    type_checker_init_tracker_reset(checker);
    symbol_table_exit_scope(checker->symbol_table);
    return 0;
  }

  if (func_decl->body &&
      !type_checker_check_function_memory(checker, declaration)) {
    type_checker_init_tracker_reset(checker);
    symbol_table_exit_scope(checker->symbol_table);
    return 0;
  }

  if (type_checker_function_result_missing(checker, declaration, func_decl,
                                           return_type)) {
    type_checker_init_tracker_reset(checker);
    symbol_table_exit_scope(checker->symbol_table);
    return 0;
  }
  return 1;
}

static int type_checker_return_type_fits_declaration(
    TypeChecker *checker, ASTNode *declaration, FunctionDeclaration *func_decl,
    Type *return_type) {
  if (func_decl->name && strcmp(func_decl->name, "main") == 0 &&
      !func_decl->is_extern && return_type->kind != TYPE_VOID &&
      return_type->kind != TYPE_BOOL &&
      !type_checker_is_integer_type(return_type)) {
    type_checker_set_error_at_location(
        checker, declaration->location,
        "'main' returns the exit status, so it cannot return '%s': declare it "
        "'-> int32' or with no result",
        return_type->name ? return_type->name : "this type");
    return 0;
  }
  if (func_decl->is_extern && return_type->kind == TYPE_ARRAY) {
    type_checker_set_error_at_location(
        checker, declaration->location,
        "extern '%s' returns the array '%s', and the C ABI has no array "
        "result: return a struct holding it or a pointer",
        func_decl->name, return_type->name ? return_type->name : "");
    return 0;
  }
  return 1;
}

static Type *type_checker_function_return_type(
    TypeChecker *checker, ASTNode *declaration,
    FunctionDeclaration *func_decl) {
  Type *return_type = NULL;
  if (func_decl->return_type_count > 0 &&
      !type_checker_ensure_multi_return_type(checker, func_decl,
                                             declaration->location)) {
    if (!checker->has_error) {
      type_checker_set_error_at_location(
          checker, declaration->location,
          "Could not build the multiple return type for function '%s'",
          func_decl->name);
    }
    return 0;
  }
  if (func_decl->return_type) {
    return_type =
        type_checker_get_type_by_name(checker, func_decl->return_type);
    if (!return_type) {
      type_checker_report_undefined_symbol(checker, declaration->location,
                                           func_decl->return_type, "type");
      return 0;
    }
    if (type_checker_reject_no_runtime_repr(checker, declaration->location,
                                            return_type)) {
      return 0;
    }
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
  if (!type_checker_return_type_fits_declaration(checker, declaration,
                                                 func_decl, return_type)) {
    return 0;
  }
  if (func_decl->is_kernel && return_type->kind != TYPE_VOID) {
    type_checker_set_error_at_location(
        checker, declaration->location,
        "GPU kernel '%s' must return void (remove '-> %s')", func_decl->name,
        return_type->name ? return_type->name : "non-void");
    return 0;
  }
  if (func_decl->is_kernel && func_decl->kernel_block_expression) {
    ComptimeValue block = comptime_none();
    if (!type_checker_eval_comptime(checker, func_decl->kernel_block_expression,
                                    &block) ||
        block.kind != COMPTIME_INT || block.as.int_value < 1 ||
        block.as.int_value > 1024 ||
        (func_decl->kernel_threads_per_item > 1 &&
         block.as.int_value % func_decl->kernel_threads_per_item != 0)) {
      type_checker_set_error_at_location(
          checker, func_decl->kernel_block_expression->location,
          "kernel '%s' needs a block size the compiler knows: a compile-time "
          "integer between 1 and 1024%s",
          func_decl->name,
          func_decl->kernel_threads_per_item > 1
              ? ", a whole number of 32-lane warps"
              : "");
      return 0;
    }
    func_decl->kernel_block[0] = (int)block.as.int_value;
    func_decl->kernel_block[1] = 1;
    func_decl->kernel_block[2] = 1;
  }
  if (func_decl->is_kernel && func_decl->kernel_roles.count) {
    const AstKernelRoles *roles = &func_decl->kernel_roles;
    const AstKernelRole *last = &roles->roles[roles->count - 1];
    int subgroups = last->first + last->size * last->instances;
    if (func_decl->kernel_block[1] > 1 || func_decl->kernel_block[2] > 1) {
      type_checker_set_error_at_location(
          checker, declaration->location,
          "kernel '%s' declares roles, which split a one-dimensional block "
          "(block = N) by subgroup",
          func_decl->name);
      return 0;
    }
    if (func_decl->kernel_block[0] != subgroups * 32) {
      type_checker_set_error_at_location(
          checker, declaration->location,
          "kernel '%s' has roles for %d subgroups, %d work items, and a "
          "block of %d",
          func_decl->name, subgroups, subgroups * 32,
          func_decl->kernel_block[0]);
      return 0;
    }
  }
  if (func_decl->numerics_contract) {
    Symbol *contract = symbol_table_lookup(checker->symbol_table,
                                           func_decl->numerics_contract);
    size_t length = contract && contract->type && contract->type->name
                        ? strlen(contract->type->name)
                        : 0;
    if (!contract ||
        (contract->kind != SYMBOL_CONSTANT &&
         contract->kind != SYMBOL_VARIABLE) ||
        length < 8 ||
        strcmp(contract->type->name + length - 8, "Numerics") != 0) {
      type_checker_set_error_at_location(
          checker, declaration->location,
          "'@numerics(%s)' names a contract: a const of type Numerics from "
          "std/numerics",
          func_decl->numerics_contract);
      return 0;
    }
    if (!func_decl->is_kernel &&
        (func_decl->parameter_count > 0 || return_type->kind != TYPE_VOID)) {
      type_checker_set_error_at_location(
          checker, declaration->location,
          "'%s' is a harness of contract '%s': it takes no parameters and "
          "returns nothing, and launches the contract's kernels the way the "
          "host does",
          func_decl->name, func_decl->numerics_contract);
      return 0;
    }
  }
  return return_type;
}

static int type_checker_runtime_module(const char *file, char *out,
                                       size_t out_size) {
  const char *at = mettle_path_find(file, "std/rt/");
  size_t k;
  if (!at)
    at = mettle_path_find(file, "std/board/");
  if (!at || out_size == 0)
    return 0;
  for (k = 0; at[k] && k + 1 < out_size; k++)
    out[k] = at[k] == '\\' ? '/' : at[k];
  out[k] = '\0';
  return 1;
}

static void type_checker_report_linkage_conflict(
    TypeChecker *checker, ASTNode *declaration,
    FunctionDeclaration *func_decl, Symbol *existing) {
  SourceLocation location = declaration->location;
  char runtime[512];
  int found = type_checker_runtime_module(existing->decl_file, runtime,
                                          sizeof(runtime));
  if (!found && func_decl->is_extern == 0 && existing->decl_file) {
    found = type_checker_runtime_module(declaration->location.filename,
                                        runtime, sizeof(runtime));
    if (found) {
      location = source_location_create(existing->decl_line,
                                        existing->decl_column);
      location.filename = existing->decl_file;
    }
  }
  if (!found) {
    type_checker_set_error_at_location(
        checker, location,
        "Function '%s' redeclared with conflicting extern/non-extern "
        "linkage",
        func_decl->name);
    return;
  }
  type_checker_set_error_at_location(
      checker, location,
      "Function '%s' redeclared with conflicting extern/non-extern linkage: "
      "the runtime already defines it in %s, so call %s() without declaring "
      "it and remove this extern declaration",
      func_decl->name, runtime, func_decl->name);
}

static int type_checker_bind_function_symbol(
    TypeChecker *checker, ASTNode *declaration,
    FunctionDeclaration *func_decl, Symbol *func_symbol,
    int *is_resolving_forward, Symbol **existing_before_out,
    int *handled) {
  *handled = 1;
  Symbol *existing_before = symbol_table_lookup_current_scope(
      checker->symbol_table, func_decl->name);
  *is_resolving_forward =
      (existing_before && existing_before->kind == SYMBOL_FUNCTION &&
       existing_before->is_forward_declaration);

  if (existing_before && existing_before->kind != SYMBOL_FUNCTION) {
    type_checker_report_duplicate_declaration(checker, declaration->location,
                                              func_decl->name);
    symbol_destroy(func_symbol);
    return 0;
  }

  if (existing_before && existing_before->kind == SYMBOL_FUNCTION) {
    if (existing_before->is_extern != func_decl->is_extern) {
      type_checker_report_linkage_conflict(checker, declaration, func_decl,
                                           existing_before);
      symbol_destroy(func_symbol);
      return 0;
    }
    if ((existing_before->is_extern || func_decl->is_extern) &&
        !type_checker_link_name_matches_symbol(
            existing_before, func_decl->name, func_decl->is_extern,
            func_decl->link_name)) {
      type_checker_set_error_at_location(
          checker, declaration->location,
          "Function '%s' redeclared with conflicting link name",
          func_decl->name);
      symbol_destroy(func_symbol);
      return 0;
    }
  }

  if (!func_decl->body) {
    func_symbol->is_initialized = 0;
    if (!symbol_table_declare_forward(checker->symbol_table, func_symbol)) {
      type_checker_set_error_at_location(
          checker, declaration->location,
          "Invalid or conflicting forward declaration for function '%s'",
          func_decl->name);
      symbol_destroy(func_symbol);
      return 0;
    }
    if (*is_resolving_forward) {
      symbol_destroy(func_symbol);
    }
    return 1;
  }

  func_symbol->is_initialized = 1;
  if (existing_before && existing_before->kind == SYMBOL_FUNCTION &&
      !existing_before->is_forward_declaration) {
    type_checker_report_duplicate_declaration(checker, declaration->location,
                                              func_decl->name);
    symbol_destroy(func_symbol);
    return 0;
  }
  if (!symbol_table_resolve_forward_declaration(checker->symbol_table,
                                                func_symbol)) {
    type_checker_set_error_at_location(
        checker, declaration->location,
        "Function definition for '%s' does not match existing declaration",
        func_decl->name);
    symbol_destroy(func_symbol);
    return 0;
  }
  *existing_before_out = existing_before;
  *handled = 0;
  return 1;
}

static void type_checker_report_layout_border(TypeChecker *checker,
                                              SourceLocation location,
                                              const Type *custom,
                                              const char *function) {
  const char *name = custom->name ? custom->name : "?";
  char message[400];
  if (custom->meta_layout->region_count > 1) {
    snprintf(message, sizeof(message),
             "'%s' keeps its fields in %zu separate regions, so it has no "
             "single address to hand to '%s'. Pass the columns, or copy into a "
             "struct with one region",
             name, custom->meta_layout->region_count, function);
  } else {
    snprintf(message, sizeof(message),
             "'%s' has a custom layout, and a struct passed by value to '%s' "
             "travels in registers by the default one. Pass '%s*'",
             name, function, name);
  }
  error_reporter_add_error(checker->error_reporter, ERROR_SEMANTIC, location,
                           message);
  error_reporter_set_last_code(checker->error_reporter, "L0004");
  checker->has_error = 1;
}

static int type_checker_check_layout_border(
    TypeChecker *checker, const ASTNode *declaration,
    const FunctionDeclaration *func_decl) {
  if (!func_decl->is_extern && !func_decl->is_kernel) {
    return 1;
  }
  const Symbol *border =
      symbol_table_lookup(checker->symbol_table, func_decl->name);
  if (!border || border->kind != SYMBOL_FUNCTION) {
    return 1;
  }
  Type **parameters = border->data.function.parameter_types;
  const Type *custom = type_checker_layout_that_cannot_cross(
      border->data.function.return_type, 0, 0);
  for (size_t p = 0; !custom && parameters && p < func_decl->parameter_count;
       p++) {
    custom = type_checker_layout_that_cannot_cross(parameters[p], 0, 0);
  }
  if (custom) {
    type_checker_report_layout_border(checker, declaration->location, custom,
                                      func_decl->name);
  }
  return !custom;
}

static int type_checker_process_function(TypeChecker *checker,
                                   ASTNode *declaration,
                                   int *handled) {
  *handled = 1;
  switch (declaration->type) {
  case AST_FUNCTION_DECLARATION: {
    FunctionDeclaration *func_decl = (FunctionDeclaration *)declaration->data;
    if (!func_decl || !func_decl->name) {
      type_checker_set_error_at_location(checker, declaration->location,
                                         "Invalid function declaration");
      return 0;
    }

    if (func_decl->link_name && !func_decl->is_extern) {
      type_checker_set_error_at_location(
          checker, declaration->location,
          "Link-name suffix is only allowed on extern declarations");
      return 0;
    }

    if (func_decl->is_rule) {
      Symbol *rule_symbol =
          symbol_table_lookup(checker->symbol_table, func_decl->name);
      Type **rule_params = rule_symbol && rule_symbol->kind == SYMBOL_FUNCTION
                               ? rule_symbol->data.function.parameter_types
                               : NULL;
      Type *rule_return = rule_symbol && rule_symbol->kind == SYMBOL_FUNCTION
                              ? rule_symbol->data.function.return_type
                              : NULL;
      if (!type_checker_validate_rule_signature(checker, declaration, func_decl,
                                                rule_params, rule_return)) {
        return 0;
      }
    }

    if (!type_checker_check_layout_border(checker, declaration, func_decl)) {
      return 0;
    }

    Scope *current_scope =
        symbol_table_get_current_scope(checker->symbol_table);
    if (func_decl->is_kernel &&
        (!current_scope || current_scope->type != SCOPE_GLOBAL)) {
      type_checker_set_error_at_location(
          checker, declaration->location,
          "GPU kernel '%s' must be declared at top level", func_decl->name);
      return 0;
    }
    if (func_decl->is_kernel && !func_decl->is_extern && !func_decl->body) {
      type_checker_set_error_at_location(
          checker, declaration->location,
          "GPU kernel '%s' must have a body (an 'extern kernel' declaration "
          "names one defined in a device module)",
          func_decl->name);
      return 0;
    }
    if (func_decl->is_extern &&
        (!current_scope || current_scope->type != SCOPE_GLOBAL)) {
      type_checker_set_error_at_location(
          checker, declaration->location,
          "Extern declarations are only allowed at top level");
      return 0;
    }
    if (func_decl->is_extern && func_decl->body) {
      type_checker_set_error_at_location(
          checker, declaration->location,
          "Extern function '%s' must not have a body", func_decl->name);
      return 0;
    }

    Type *return_type =
        type_checker_function_return_type(checker, declaration, func_decl);
    if (!return_type) {
      return 0;
    }
    if (!type_checker_check_gpu_intrinsic_declaration(checker, declaration,
                                                      func_decl, return_type)) {
      return 0;
    }

    Symbol *func_symbol = type_checker_build_function_symbol(
        checker, declaration, func_decl, return_type);
    if (!func_symbol) {
      return 0;
    }

    int is_resolving_forward = 0;
    Symbol *existing_before = NULL;
    {
      int bound = 0;
      int result = type_checker_bind_function_symbol(
          checker, declaration, func_decl, func_symbol,
          &is_resolving_forward, &existing_before, &bound);
      if (bound) {
        return result;
      }
    }

    if (is_resolving_forward) {
      checker->current_function = existing_before;
      symbol_destroy(func_symbol);
      func_symbol = existing_before;
    } else {
      checker->current_function = func_symbol;
    }
    checker->current_function_decl = declaration;
    checker->errdefer_scan_decl = NULL;
    type_checker_movement_index_drop(checker);
    type_checker_facts_reset(checker);
    type_checker_summary_begin(checker);

    if (!symbol_table_enter_scope(checker->symbol_table, SCOPE_FUNCTION)) {
      type_checker_set_error_at_location(
          checker, declaration->location,
          "Out of memory while entering function scope");
      return 0;
    }
    type_checker_init_tracker_reset(checker);
    if (!type_checker_init_tracker_enter_scope(checker)) {
      type_checker_set_error_at_location(
          checker, declaration->location,
          "Out of memory while initializing flow analysis scope");
      symbol_table_exit_scope(checker->symbol_table);
      return 0;
    }

    if (!type_checker_check_function_body(checker, declaration, func_decl,
                                         return_type)) {
      return 0;
    }
    type_checker_warn_unconditional_recursion(checker, declaration, func_decl);
    if (func_symbol && func_symbol->post_state == 1) {
      func_symbol->post_state = 2;
    }
    type_checker_summary_end(checker);

    type_checker_init_tracker_exit_scope(checker);
    type_checker_init_tracker_reset(checker);

    symbol_table_exit_scope(checker->symbol_table);

    checker->current_function = NULL;
    checker->current_function_decl = NULL;

    return 1;
  }

  default:
    *handled = 0;
    break;
  }
  return 0;
}

static int type_checker_process_member(TypeChecker *checker,
                                   ASTNode *declaration,
                                   int *handled) {
  (void)checker;
  *handled = 1;
  switch (declaration->type) {
  case AST_METHOD_DECLARATION:
    return 1;

  case AST_INLINE_ASM:
    return 1;

  case AST_EFFECT_DECLARATION:
    return 1;

  default:
    *handled = 0;
    break;
  }
  return 0;
}

static int type_checker_check_multi_assignment(
    TypeChecker *checker, ASTNode *declaration,
    Assignment *assignment, int *handled) {
  *handled = 1;
  if (assignment->target_count > 0) {
    Type *value_type = type_checker_infer_type(checker, assignment->value);
    if (!value_type || value_type->kind != TYPE_STRUCT ||
        value_type->field_count != assignment->target_count) {
      type_checker_set_error_at_location(
          checker, assignment->value->location,
          "Multiple assignment needs a matching multiple return value");
      return 0;
    }

    for (size_t i = 0; i < assignment->target_count; i++) {
      ASTNode *target = assignment->targets[i];
      if (!target || target->type != AST_IDENTIFIER) {
        type_checker_set_error_at_location(
            checker, target ? target->location : declaration->location,
            "Multiple return assignment targets must be identifiers");
        return 0;
      }
      Identifier *identifier = (Identifier *)target->data;
      Symbol *symbol = identifier && identifier->name
                           ? type_checker_resolve_identifier(checker,
                                                             identifier)
                           : NULL;
      if (!symbol || (symbol->kind != SYMBOL_VARIABLE &&
                      symbol->kind != SYMBOL_PARAMETER)) {
        type_checker_report_undefined_symbol(
            checker, target->location,
            identifier && identifier->name ? identifier->name : "<invalid>",
            "variable");
        return 0;
      }
      if (symbol->is_immutable) {
        type_checker_set_error_at_location(
            checker, target->location, "'%s' is a constant and cannot be assigned to",
            identifier->name);
        return 0;
      }
      Type *field_type = value_type->field_types[i];
      if (!type_checker_is_assignable(checker, symbol->type, field_type)) {
        type_checker_report_assign_mismatch(checker, NULL, target->location,
                                            symbol->type, field_type);
        return 0;
      }
      if (checker->current_function && symbol->scope &&
          symbol->scope->type != SCOPE_GLOBAL) {
        type_checker_init_tracker_set_initialized(checker, identifier->name);
      }
    }
    return 1;
  }
  *handled = 0;
  return 1;
}

static int type_checker_check_member_assignment(
    TypeChecker *checker, Assignment *assignment,
    MemberAccess *member) {
  if (!member || !member->object || !member->member) {
    type_checker_set_error_at_location(checker,
                                       assignment->target->location,
                                       "Invalid field assignment target");
    return 0;
  }

  Type *object_type = type_checker_infer_type(checker, member->object);
  if (!object_type) {
    return 0;
  }
  if (object_type->kind == TYPE_POINTER && object_type->base_type) {
    object_type = object_type->base_type;
  }
  if (type_is_element_ref(object_type)) {
    object_type = object_type->base_type;
  }

  if (object_type->kind != TYPE_STRUCT &&
      object_type->kind != TYPE_STRING) {
    char error_msg[512];
    snprintf(error_msg, sizeof(error_msg),
             "Cannot assign field '%s' on non-struct/string type '%s'",
             member->member, object_type->name);
    type_checker_set_error_at_location(
        checker, assignment->target->location, error_msg);
    return 0;
  }

  Type *field_type = type_get_field_type(object_type, member->member);
  if (!field_type) {
    char error_msg[512];
    snprintf(error_msg, sizeof(error_msg),
             "Field '%s' not found in type '%s'", member->member,
             object_type->name);
    type_checker_set_error_at_location(
        checker, assignment->target->location, error_msg);
    return 0;
  }

  checker->aggregate_target_type = field_type;
  Type *value_type = type_checker_infer_type(checker, assignment->value);
  checker->aggregate_target_type = NULL;
  if (!value_type) {
    if (!checker->has_error) {
      type_checker_set_error_at_location(
          checker, assignment->value->location,
          "Cannot infer type of assignment value");
    }
    return 0;
  }

  if (!(type_checker_takes_null(field_type, assignment->value)) &&
      !type_checker_is_assignable_from(checker, field_type, value_type,
                                       assignment->value)) {
    type_checker_report_assign_mismatch(checker, assignment->value,
                                        assignment->value->location,
                                        field_type, value_type);
    return 0;
  }

  if (!type_checker_check_field_write(checker, member->object, member->member,
                                      assignment->value,
                                      assignment->target->location)) {
    return 0;
  }

  return 1;
}

static int type_checker_refuse_constant_place(TypeChecker *checker,
                                              ASTNode *target) {
  ASTNode *node = target;
  while (node) {
    if (node->type == AST_MEMBER_ACCESS) {
      MemberAccess *member = (MemberAccess *)node->data;
      Type *object_type =
          member && member->object
              ? type_checker_infer_type(checker, member->object)
              : NULL;
      if (!object_type || object_type->kind == TYPE_POINTER ||
          type_is_element_ref(object_type)) {
        return 1;
      }
      node = member->object;
    } else if (node->type == AST_INDEX_EXPRESSION) {
      ArrayIndexExpression *index = (ArrayIndexExpression *)node->data;
      Type *array_type = index && index->array
                             ? type_checker_infer_type(checker, index->array)
                             : NULL;
      if (!array_type || array_type->kind != TYPE_ARRAY) {
        return 1;
      }
      node = index->array;
    } else if (node->type == AST_IDENTIFIER) {
      Identifier *identifier = (Identifier *)node->data;
      Symbol *symbol = identifier && identifier->name
                           ? type_checker_resolve_identifier(checker,
                                                             identifier)
                           : NULL;
      if (symbol && (symbol->is_immutable ||
                     symbol->kind == SYMBOL_CONSTANT)) {
        char message[512];
        snprintf(message, sizeof(message),
                 "'%s' is a constant; no part of it can be assigned to",
                 identifier->name);
        type_checker_error_help(
            checker, target->location, identifier->name, message,
            "assigned here",
            "declare it with `var` where it is defined if it needs to "
            "change, or copy it into a `var` and change the copy");
        type_checker_note_declared_here(checker, symbol, "constant");
        return 0;
      }
      return 1;
    } else {
      return 1;
    }
  }
  return 1;
}

static int type_checker_check_target_assignment(
    TypeChecker *checker, Assignment *assignment, int *handled) {
  *handled = 1;
  if (assignment->target &&
      (assignment->target->type == AST_MEMBER_ACCESS ||
       assignment->target->type == AST_INDEX_EXPRESSION) &&
      !type_checker_refuse_constant_place(checker, assignment->target)) {
    return 0;
  }
  if (assignment->target) {
    if (assignment->target->type == AST_MEMBER_ACCESS) {
      MemberAccess *member = (MemberAccess *)assignment->target->data;
      return type_checker_check_member_assignment(checker, assignment,
                                                  member);
    } else if (assignment->target->type == AST_INDEX_EXPRESSION) {
      ArrayIndexExpression *target_index =
          (ArrayIndexExpression *)assignment->target->data;
      if (!target_index || !target_index->array || !target_index->index) {
        type_checker_set_error_at_location(checker,
                                           assignment->target->location,
                                           "Invalid array assignment target");
        return 0;
      }

      Type *target_array_type =
          type_checker_infer_type(checker, target_index->array);
      if (!target_array_type) {
        return 0;
      }
      if (target_array_type->kind == TYPE_STRING) {
        type_checker_set_error_at_location(
            checker, assignment->target->location,
            "Cannot assign through a string index: a string is a borrowed "
            "view and its bytes may be read-only");
        if (checker->error_reporter) {
          error_reporter_set_last_label(
              checker->error_reporter,
              "write through 's.chars' when the bytes are yours to change");
        }
        return 0;
      }
      if (target_array_type->kind == TYPE_ARRAY) {
        long long constant_index = 0;
        if (type_checker_eval_integer_constant(target_index->index,
                                               &constant_index)) {
          if (constant_index < 0 ||
              (unsigned long long)constant_index >=
                  (unsigned long long)target_array_type->array_size) {
            type_checker_report_index_out_of_bounds(
                checker, target_index->index->location, constant_index,
                target_array_type);
            return 0;
          }
        }
      }

      Type *element_type =
          type_checker_infer_type(checker, assignment->target);
      if (!element_type) {
        return 0;
      }

      checker->aggregate_target_type = element_type;
      Type *value_type = type_checker_infer_type(checker, assignment->value);
      checker->aggregate_target_type = NULL;
      if (!value_type) {
        if (!checker->has_error) {
          type_checker_set_error_at_location(
              checker, assignment->value->location,
              "Cannot infer type of assignment value");
        }
        return 0;
      }

      if (!(type_checker_takes_null(element_type, assignment->value)) &&
          !type_checker_is_assignable_from(checker, element_type, value_type,
                                           assignment->value)) {
        type_checker_report_assign_mismatch(checker, assignment->value,
                                            assignment->value->location,
                                            element_type, value_type);
        return 0;
      }

      return 1;
    } else if (assignment->target->type == AST_UNARY_EXPRESSION) {
      UnaryExpression *target_unary =
          (UnaryExpression *)assignment->target->data;
      if (!target_unary || !target_unary->operator ||
          strcmp(target_unary->operator, "*") != 0) {
        type_checker_set_error_at_location(checker,
                                           assignment->target->location,
                                           "Invalid assignment target");
        return 0;
      }

      Type *target_type =
          type_checker_infer_type(checker, assignment->target);
      if (!target_type) {
        return 0;
      }

      checker->aggregate_target_type = target_type;
      Type *value_type = type_checker_infer_type(checker, assignment->value);
      checker->aggregate_target_type = NULL;
      if (!value_type) {
        if (!checker->has_error) {
          type_checker_set_error_at_location(
              checker, assignment->value->location,
              "Cannot infer type of assignment value");
        }
        return 0;
      }

      if (!(type_checker_takes_null(target_type, assignment->value)) &&
          !type_checker_is_assignable_from(checker, target_type, value_type,
                                           assignment->value)) {
        type_checker_report_assign_mismatch(checker, assignment->value,
                                            assignment->value->location,
                                            target_type, value_type);
        return 0;
      }

      return 1;
    }

    type_checker_set_error_at_location(checker, assignment->target->location,
                                       "Invalid assignment target");
    return 0;
  }
  *handled = 0;
  return 1;
}

static void type_checker_hold_compound_place(TypeChecker *checker,
                                             Assignment *assignment,
                                             int checked) {
  ASTNode *value = assignment->value;
  if (!checked || !assignment->compound || !assignment->target || !value ||
      value->type != AST_BINARY_EXPRESSION || !value->data) {
    return;
  }
  assignment->place_once = type_checker_place_changes_under(
      checker, assignment->target, ((BinaryExpression *)value->data)->right);
}

static int type_checker_process_assignment(TypeChecker *checker,
                                   ASTNode *declaration,
                                   int *handled) {
  *handled = 1;
  switch (declaration->type) {
  case AST_ASSIGNMENT: {
    Assignment *assignment = (Assignment *)declaration->data;
    if (!assignment || !assignment->value) {
      type_checker_set_error_at_location(checker, declaration->location,
                                         "Invalid assignment statement");
      return 0;
    }

    {
      int multi_handled = 0;
      int checked = type_checker_check_multi_assignment(
          checker, declaration, assignment, &multi_handled);
      if (multi_handled) {
        return checked;
      }
    }

    {
      int target_handled = 0;
      int checked = type_checker_check_target_assignment(
          checker, assignment, &target_handled);
      if (target_handled) {
        type_checker_hold_compound_place(checker, assignment, checked);
        return checked;
      }
    }

    if (!assignment->variable_name) {
      type_checker_set_error_at_location(checker, declaration->location,
                                         "Invalid assignment statement");
      return 0;
    }

    Symbol *var_symbol =
        symbol_table_lookup(checker->symbol_table, assignment->variable_name);
    if (!var_symbol) {
      type_checker_report_undeclared_assignment(checker, declaration,
                                                assignment->variable_name);
      type_checker_note_failed_binding(checker, assignment->variable_name);
      return 0;
    }

    if (var_symbol->kind != SYMBOL_VARIABLE &&
        var_symbol->kind != SYMBOL_PARAMETER) {
      char error_msg[512];
      const char *symbol_type =
          (var_symbol->kind == SYMBOL_FUNCTION)   ? "function"
          : (var_symbol->kind == SYMBOL_STRUCT)   ? "struct"
          : (var_symbol->kind == SYMBOL_CONSTANT) ? "constant"
                                                  : "symbol";
      snprintf(error_msg, sizeof(error_msg),
               "'%s' is a %s and cannot be assigned to",
               assignment->variable_name, symbol_type);
      type_checker_error_help(
          checker, declaration->location, assignment->variable_name,
          error_msg, "assigned here",
          var_symbol->kind == SYMBOL_CONSTANT
              ? "declare it with `var` if it needs to change, or keep a "
                "separate `var` for the changing value"
              : "only a `var` or a parameter takes a new value");
      type_checker_note_declared_here(checker, var_symbol, symbol_type);
      return 0;
    }

    if (var_symbol->is_immutable) {
      char message[512];
      snprintf(message, sizeof(message),
               "'%s' is a constant and cannot be assigned to",
               assignment->variable_name);
      type_checker_error_help(
          checker, declaration->location, assignment->variable_name, message,
          "assigned here",
          "declare it with `var` where it is defined if it needs to change, "
          "or keep a separate `var` for the changing value");
      type_checker_note_declared_here(checker, var_symbol, "constant");
      return 0;
    }
    if (var_symbol->is_address_space_binding) {
      type_checker_set_error_at_location(
          checker, declaration->location,
          "GPU address-space binding '%s' cannot be rebound; assign its "
          "elements instead",
          assignment->variable_name);
      return 0;
    }

    if (!assignment->compound) {
      type_checker_widen_literal_arithmetic(var_symbol->type,
                                            assignment->value);
    }
    checker->aggregate_target_type = var_symbol->type;
    Type *value_type = type_checker_infer_type(checker, assignment->value);
    checker->aggregate_target_type = NULL;
    if (!value_type) {
      if (!checker->has_error) {
        type_checker_set_error_at_location(
            checker, assignment->value->location,
            "Cannot infer type of assignment value");
      }
      return 0;
    }
    if (type_checker_reject_comptime_escape(
            checker, assignment->value->location, value_type)) {
      return 0;
    }

    if (!(type_checker_takes_null(var_symbol->type, assignment->value)) &&
        !type_checker_is_assignable_from(checker, var_symbol->type, value_type,
                                         assignment->value)) {
      type_checker_report_assign_mismatch(checker, assignment->value,
                                          assignment->value->location,
                                          var_symbol->type, value_type);
      return 0;
    }
    type_checker_warn_self_assignment(checker, declaration, assignment);
    type_checker_warn_integer_division(checker, var_symbol->type,
                                       assignment->value);

    if (checker->current_function && var_symbol->scope &&
        var_symbol->scope->type != SCOPE_GLOBAL) {
      type_checker_init_tracker_set_initialized(checker,
                                                assignment->variable_name);
      if (var_symbol->type && var_symbol->type->kind == TYPE_POINTER) {
        long long known_extent =
            type_checker_extract_known_buffer_extent(checker, assignment->value);
        long long known_alignment = type_checker_extract_known_pointer_alignment(
            checker, assignment->value);
        if (!type_checker_buffer_extent_set(checker, assignment->variable_name,
                                            known_extent, known_alignment)) {
          type_checker_set_error_at_location(
              checker, assignment->value->location,
              "Out of memory while tracking buffer extent for '%s'",
              assignment->variable_name);
          return 0;
        }
      }
    }

    return 1;
  }

  default:
    *handled = 0;
    break;
  }
  return 0;
}

static int type_checker_reject_file_scope(TypeChecker *checker,
                                          ASTNode *declaration) {
    const char *shape = "statement";
    switch (declaration->type) {
    case AST_ASSIGNMENT:
      shape = "assignment";
      break;
    case AST_BINARY_EXPRESSION:
    case AST_UNARY_EXPRESSION:
      shape = "expression";
      break;
    case AST_MEMBER_ACCESS:
      shape = "field read";
      break;
    case AST_INDEX_EXPRESSION:
      shape = "index read";
      break;
    case AST_IF_STATEMENT:
      shape = "'if'";
      break;
    case AST_WHILE_STATEMENT:
    case AST_FOR_STATEMENT:
      shape = "loop";
      break;
    case AST_RETURN_STATEMENT:
      shape = "'return'";
      break;
    case AST_SWITCH_STATEMENT:
      shape = "'switch'";
      break;
    default:
      break;
    }
    type_checker_set_error_at_location(
        checker, declaration->location,
        "This %s cannot stand at file scope. File scope holds declarations "
        "(fn, struct, enum, var, const, import); move it into a function body",
        shape);
    if (checker->error_reporter)
      error_reporter_set_last_label(checker->error_reporter,
                                    "this needs a function to run in");
    return 0;
}

int type_checker_process_declaration(TypeChecker *checker,
                                     ASTNode *declaration) {
  static int (*const PROCESSORS[])(TypeChecker *, ASTNode *, int *) = {
      type_checker_process_deferred,
      type_checker_process_variable,
      type_checker_process_function,
      type_checker_process_member,
      type_checker_process_assignment};
  size_t processor;

  if (!checker || !declaration) {
    return 0;
  }

  for (processor = 0; processor < sizeof(PROCESSORS) / sizeof(PROCESSORS[0]);
       processor++) {
    int handled = 0;
    int checked = PROCESSORS[processor](checker, declaration, &handled);
    if (handled) {
      return checked;
    }
  }
  return type_checker_reject_file_scope(checker, declaration);
}
