#include "type_checker_internal.h"
#include "import_resolver.h"

int type_checker_is_lvalue_expression(ASTNode *expression) {
  if (!expression) {
    return 0;
  }

  switch (expression->type) {
  case AST_IDENTIFIER:
  case AST_MEMBER_ACCESS:
  case AST_INDEX_EXPRESSION:
    return 1;
  case AST_UNARY_EXPRESSION: {
    UnaryExpression *unary = (UnaryExpression *)expression->data;
    return unary && unary->operator && strcmp(unary->operator, "*") == 0;
  }
  default:
    return 0;
  }
}

typedef struct {
  int is_float;
  long long int_value;
  double float_value;
} TypeCheckerConstant;

static void type_checker_constant_from_int(TypeCheckerConstant *value,
                                           long long int_value) {
  value->is_float = 0;
  value->int_value = int_value;
  value->float_value = (double)int_value;
}

static void type_checker_constant_from_float(TypeCheckerConstant *value,
                                             double float_value) {
  value->is_float = 1;
  value->int_value = (long long)float_value;
  value->float_value = float_value;
}

static int type_checker_integer_type_shape(const Type *type, int *bits_out,
                                           int *is_signed_out) {
  int bits = 0;
  int is_signed = 0;

  if (!type) {
    return 0;
  }
  switch (type->kind) {
  case TYPE_INT8: bits = 8; is_signed = 1; break;
  case TYPE_INT16: bits = 16; is_signed = 1; break;
  case TYPE_INT32: bits = 32; is_signed = 1; break;
  case TYPE_INT64: bits = 64; is_signed = 1; break;
  case TYPE_UINT8: bits = 8; break;
  case TYPE_UINT16: bits = 16; break;
  case TYPE_UINT32: bits = 32; break;
  case TYPE_UINT64: bits = 64; break;
  case TYPE_BOOL: bits = 8; break;
  case TYPE_CHAR: bits = 8; break;
  default:
    return 0;
  }
  *bits_out = bits;
  *is_signed_out = is_signed;
  return 1;
}

static void type_checker_wrap_constant_to_expression_type(
    TypeChecker *checker, ASTNode *expression, TypeCheckerConstant *value);

static long long type_checker_wrap_integer(long long value, int bits,
                                           int is_signed) {
  unsigned long long mask = bits >= 64
                                ? ~0ULL
                                : ((1ULL << bits) - 1ULL);
  unsigned long long bits_value = (unsigned long long)value & mask;

  if (is_signed && bits < 64 &&
      (bits_value & (1ULL << (bits - 1))) != 0ULL) {
    return (long long)(bits_value | ~mask);
  }
  return (long long)bits_value;
}

static void type_checker_wrap_constant_to_expression_type(
    TypeChecker *checker, ASTNode *expression, TypeCheckerConstant *value) {
  Type *type = NULL;
  int bits = 0;
  int is_signed = 0;

  if (!checker || !expression || !value || value->is_float) {
    return;
  }
  type = type_checker_infer_type(checker, expression);
  if (!type || !type_checker_integer_type_shape(type, &bits, &is_signed)) {
    return;
  }
  type_checker_constant_from_int(
      value, type_checker_wrap_integer(value->int_value, bits, is_signed));
}

static int type_checker_eval_numeric_constant(TypeChecker *checker,
                                              ASTNode *expression,
                                              TypeCheckerConstant *out_value);

typedef enum {
  TC_CMP_NONE,
  TC_CMP_EQ,
  TC_CMP_NE,
  TC_CMP_LT,
  TC_CMP_LE,
  TC_CMP_GT,
  TC_CMP_GE,
  TC_CMP_AND,
  TC_CMP_OR
} TypeCheckerCompare;

static TypeCheckerCompare type_checker_compare_kind(const char *op) {
  static const struct {
    const char *text;
    TypeCheckerCompare kind;
  } table[] = {
      {"==", TC_CMP_EQ}, {"!=", TC_CMP_NE}, {"<", TC_CMP_LT},
      {"<=", TC_CMP_LE}, {">", TC_CMP_GT},  {">=", TC_CMP_GE},
      {"&&", TC_CMP_AND}, {"||", TC_CMP_OR},
  };
  for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
    if (strcmp(op, table[i].text) == 0) {
      return table[i].kind;
    }
  }
  return TC_CMP_NONE;
}

static int type_checker_compare_floats(TypeCheckerCompare kind, double a,
                                       double b) {
  switch (kind) {
  case TC_CMP_EQ: return a == b;
  case TC_CMP_NE: return a != b;
  case TC_CMP_LT: return a < b;
  case TC_CMP_LE: return a <= b;
  case TC_CMP_GT: return a > b;
  case TC_CMP_GE: return a >= b;
  case TC_CMP_AND: return (a != 0.0) && (b != 0.0);
  default: return (a != 0.0) || (b != 0.0);
  }
}

static int type_checker_compare_ints(TypeCheckerCompare kind, long long a,
                                     long long b) {
  switch (kind) {
  case TC_CMP_EQ: return a == b;
  case TC_CMP_NE: return a != b;
  case TC_CMP_LT: return a < b;
  case TC_CMP_LE: return a <= b;
  case TC_CMP_GT: return a > b;
  case TC_CMP_GE: return a >= b;
  case TC_CMP_AND: return (a != 0) && (b != 0);
  default: return (a != 0) || (b != 0);
  }
}

static int type_checker_fold_float_binary(const char *op, double left,
                                          double right,
                                          TypeCheckerConstant *out_value) {
  TypeCheckerCompare compare = TC_CMP_NONE;
  if (strcmp(op, "+") == 0) {
    type_checker_constant_from_float(out_value, left + right);
    return 1;
  }
  if (strcmp(op, "-") == 0) {
    type_checker_constant_from_float(out_value, left - right);
    return 1;
  }
  if (strcmp(op, "*") == 0) {
    type_checker_constant_from_float(out_value, left * right);
    return 1;
  }
  if (strcmp(op, "/") == 0) {
    if (right == 0.0) {
      return 0;
    }
    type_checker_constant_from_float(out_value, left / right);
    return 1;
  }
  compare = type_checker_compare_kind(op);
  if (compare == TC_CMP_NONE) {
    return 0;
  }
  type_checker_constant_from_int(
      out_value, type_checker_compare_floats(compare, left, right));
  return 1;
}

typedef struct {
  long long left;
  long long right;
  int bits;
  int is_signed;
  int shaped;
  int compare_unsigned;
} TypeCheckerIntFold;

static int type_checker_compare_unsigned(TypeCheckerCompare kind,
                                         unsigned long long a,
                                         unsigned long long b) {
  switch (kind) {
  case TC_CMP_LT: return a < b;
  case TC_CMP_LE: return a <= b;
  case TC_CMP_GT: return a > b;
  case TC_CMP_GE: return a >= b;
  default:
    return type_checker_compare_ints(kind, (long long)a, (long long)b);
  }
}


static void type_checker_store_shaped(const TypeCheckerIntFold *f,
                                      long long value,
                                      TypeCheckerConstant *out_value) {
  type_checker_constant_from_int(out_value, value);
  if (f->shaped) {
    type_checker_constant_from_int(
        out_value, type_checker_wrap_integer(value, f->bits, f->is_signed));
  }
}

static int type_checker_fold_int_arith(const char *op,
                                       const TypeCheckerIntFold *f,
                                       TypeCheckerConstant *out_value) {
  unsigned long long l = (unsigned long long)f->left;
  unsigned long long r = (unsigned long long)f->right;
  unsigned long long folded = op[0] == '+'   ? l + r
                              : op[0] == '-' ? l - r
                                             : l * r;
  type_checker_store_shaped(f, (long long)folded, out_value);
  return 1;
}

static int type_checker_fold_int_divide(const char *op,
                                        const TypeCheckerIntFold *f,
                                        TypeCheckerConstant *out_value) {
  long long quotient = 0;
  if (f->right == 0) {
    return 0;
  }
  if (f->shaped && !f->is_signed) {
    unsigned long long l =
        (unsigned long long)type_checker_wrap_integer(f->left, f->bits, 0);
    unsigned long long r =
        (unsigned long long)type_checker_wrap_integer(f->right, f->bits, 0);
    if (r == 0) {
      return 0;
    }
    quotient = (long long)(op[0] == '/' ? l / r : l % r);
  } else {
    if (f->left == LLONG_MIN && f->right == -1) {
      return 0;
    }
    quotient = op[0] == '/' ? f->left / f->right : f->left % f->right;
  }
  type_checker_store_shaped(f, quotient, out_value);
  return 1;
}

static int type_checker_fold_int_bitwise(const char *op,
                                         const TypeCheckerIntFold *f,
                                         TypeCheckerConstant *out_value) {
  unsigned long long l = (unsigned long long)f->left;
  unsigned long long r = (unsigned long long)f->right;
  unsigned long long folded = op[0] == '&'   ? l & r
                              : op[0] == '|' ? l | r
                                             : l ^ r;
  type_checker_store_shaped(f, (long long)folded, out_value);
  return 1;
}

static int type_checker_fold_shaped_shift(const TypeCheckerIntFold *f,
                                          int shift_left,
                                          TypeCheckerConstant *out_value) {
  unsigned long long count =
      (unsigned long long)type_checker_wrap_integer(f->right, f->bits, 0) %
      (unsigned long long)f->bits;
  long long value = type_checker_wrap_integer(f->left, f->bits, f->is_signed);
  long long folded;
  if (shift_left) {
    folded = (long long)((unsigned long long)value << count);
  } else if (f->is_signed) {
    folded = value >> count;
  } else {
    folded = (long long)(
        (unsigned long long)type_checker_wrap_integer(value, f->bits, 0) >>
        count);
  }
  type_checker_constant_from_int(
      out_value, type_checker_wrap_integer(folded, f->bits, f->is_signed));
  return 1;
}

static int type_checker_fold_int_shift(const char *op,
                                       const TypeCheckerIntFold *f,
                                       TypeCheckerConstant *out_value) {
  int shift_left = op[0] == '<';
  if (f->shaped) {
    return type_checker_fold_shaped_shift(f, shift_left, out_value);
  }
  if (f->right < 0 || f->right > (shift_left ? 62 : 63)) {
    return 0;
  }
  if (shift_left) {
    if (f->left < 0 || f->left > (LLONG_MAX >> f->right)) {
      return 0;
    }
    type_checker_constant_from_int(out_value, f->left << f->right);
    return 1;
  }
  type_checker_constant_from_int(out_value, f->left >> f->right);
  return 1;
}

static int type_checker_fold_int_binary(const char *op,
                                        const TypeCheckerIntFold *f,
                                        TypeCheckerConstant *out_value) {
  TypeCheckerCompare compare = TC_CMP_NONE;
  if (strcmp(op, "+") == 0 || strcmp(op, "-") == 0 || strcmp(op, "*") == 0) {
    return type_checker_fold_int_arith(op, f, out_value);
  }
  if (strcmp(op, "/") == 0 || strcmp(op, "%") == 0) {
    return type_checker_fold_int_divide(op, f, out_value);
  }
  if (strcmp(op, "&") == 0 || strcmp(op, "|") == 0 || strcmp(op, "^") == 0) {
    return type_checker_fold_int_bitwise(op, f, out_value);
  }
  if (strcmp(op, "<<") == 0 || strcmp(op, ">>") == 0) {
    return type_checker_fold_int_shift(op, f, out_value);
  }
  compare = type_checker_compare_kind(op);
  if (compare == TC_CMP_NONE) {
    return 0;
  }
  type_checker_constant_from_int(
      out_value,
      f->compare_unsigned
          ? type_checker_compare_unsigned(compare,
                                          (unsigned long long)f->left,
                                          (unsigned long long)f->right)
          : type_checker_compare_ints(compare, f->left, f->right));
  return 1;
}

static int type_checker_eval_string_equality(TypeChecker *checker,
                                             BinaryExpression *binary_expr,
                                             TypeCheckerConstant *out_value) {
  ComptimeValue left;
  ComptimeValue right;
  const char *op = binary_expr->operator;
  int order = 0;
  int result = 0;
  if (!checker || !op ||
      (strcmp(op, "==") != 0 && strcmp(op, "!=") != 0 &&
       strcmp(op, "<") != 0 && strcmp(op, "<=") != 0 &&
       strcmp(op, ">") != 0 && strcmp(op, ">=") != 0)) {
    return 0;
  }
  left = comptime_none();
  right = comptime_none();
  if (!type_checker_eval_comptime(checker, binary_expr->left, &left) ||
      left.kind != COMPTIME_STRING || !left.as.string.value ||
      !type_checker_eval_comptime(checker, binary_expr->right, &right) ||
      right.kind != COMPTIME_STRING || !right.as.string.value) {
    return 0;
  }
  order = strcmp(left.as.string.value, right.as.string.value);
  result = strcmp(op, "==") == 0   ? order == 0
           : strcmp(op, "!=") == 0 ? order != 0
           : strcmp(op, "<") == 0  ? order < 0
           : strcmp(op, "<=") == 0 ? order <= 0
           : strcmp(op, ">") == 0  ? order > 0
                                   : order >= 0;
  type_checker_constant_from_int(out_value, result);
  return 1;
}

static void type_checker_fold_in_operation_type(TypeChecker *checker,
                                                BinaryExpression *binary,
                                                TypeCheckerIntFold *fold) {
  const char *op = binary->operator;
  int left_bits = 0, left_signed = 0, right_bits = 0, right_signed = 0;
  if (fold->shaped && fold->bits < 64 &&
      (strcmp(op, "/") == 0 || strcmp(op, "%") == 0)) {
    fold->left = type_checker_wrap_integer(fold->left, fold->bits,
                                           fold->is_signed);
    fold->right = type_checker_wrap_integer(fold->right, fold->bits,
                                            fold->is_signed);
    return;
  }
  if (!fold->compare_unsigned || type_checker_compare_kind(op) == TC_CMP_NONE ||
      !type_checker_integer_type_shape(
          type_checker_infer_type(checker, binary->left), &left_bits,
          &left_signed) ||
      !type_checker_integer_type_shape(
          type_checker_infer_type(checker, binary->right), &right_bits,
          &right_signed)) {
    return;
  }
  int width = left_bits > right_bits ? left_bits : right_bits;
  if (width < 64) {
    fold->left = type_checker_wrap_integer(fold->left, width, 0);
    fold->right = type_checker_wrap_integer(fold->right, width, 0);
  }
}

static int type_checker_eval_binary(TypeChecker *checker, ASTNode *expression,
                                    TypeCheckerConstant *out_value) {
  BinaryExpression *binary_expr = (BinaryExpression *)expression->data;
  TypeCheckerConstant left = {0};
  TypeCheckerConstant right = {0};
  TypeCheckerIntFold fold = {0};
  Type *result_type = NULL;
  if (!binary_expr || !binary_expr->operator || !binary_expr->left ||
      !binary_expr->right) {
    return 0;
  }
  if (type_checker_eval_string_equality(checker, binary_expr, out_value)) {
    return 1;
  }
  if (!type_checker_eval_numeric_constant(checker, binary_expr->left, &left) ||
      !type_checker_eval_numeric_constant(checker, binary_expr->right,
                                          &right)) {
    return 0;
  }
  if (left.is_float || right.is_float) {
    return type_checker_fold_float_binary(
        binary_expr->operator,
        left.is_float ? left.float_value : (double)left.int_value,
        right.is_float ? right.float_value : (double)right.int_value,
        out_value);
  }
  fold.left = left.int_value;
  fold.right = right.int_value;
  result_type = checker ? type_checker_infer_type(checker, expression) : NULL;
  fold.shaped = type_checker_integer_type_shape(result_type, &fold.bits,
                                                &fold.is_signed);
  if (checker) {
    fold.compare_unsigned = type_checker_compare_is_unsigned(
        type_checker_infer_type(checker, binary_expr->left),
        type_checker_infer_type(checker, binary_expr->right));
    type_checker_fold_in_operation_type(checker, binary_expr, &fold);
  }
  return type_checker_fold_int_binary(binary_expr->operator, &fold, out_value);
}

static int type_checker_eval_cast(TypeChecker *checker, ASTNode *expression,
                                  TypeCheckerConstant *out_value) {
  CastExpression *cast = (CastExpression *)expression->data;
  TypeCheckerConstant operand = {0};
  Type *target = NULL;
  int bits = 0;
  int is_signed = 0;

  if (!cast || !cast->type_name || !cast->operand || !checker ||
      !type_checker_eval_numeric_constant(checker, cast->operand, &operand)) {
    return 0;
  }
  target = type_checker_get_type_by_name(checker, cast->type_name);
  if (!target) {
    return 0;
  }
  if (type_checker_is_floating_type(target)) {
    double value =
        operand.is_float ? operand.float_value : (double)operand.int_value;
    if (target->kind == TYPE_FLOAT32) {
      value = (double)(float)value;
    }
    type_checker_constant_from_float(out_value, value);
    return 1;
  }
  if (!type_checker_integer_type_shape(target, &bits, &is_signed)) {
    return 0;
  }
  type_checker_constant_from_int(
      out_value,
      type_checker_wrap_integer(operand.is_float
                                    ? (long long)mettle_float_to_integer_bits(
                                          operand.float_value,
                                          bits == 64 && !is_signed)
                                    : operand.int_value,
                                bits, is_signed));
  return 1;
}

static int type_checker_eval_number(ASTNode *expression,
                                    TypeCheckerConstant *out_value) {
  NumberLiteral *literal = (NumberLiteral *)expression->data;
  if (!literal) {
    return 0;
  }
  if (literal->is_float) {
    type_checker_constant_from_float(out_value, literal->float_value);
  } else {
    type_checker_constant_from_int(out_value, literal->int_value);
  }
  return 1;
}

static int type_checker_eval_identifier_constant(
    TypeChecker *checker, ASTNode *expression,
    TypeCheckerConstant *out_value) {
  Identifier *identifier = (Identifier *)expression->data;
  Symbol *symbol = NULL;
  if (!identifier || !identifier->name) {
    return 0;
  }
  symbol = checker ? type_checker_resolve_identifier(checker, identifier)
                   : NULL;
  if (!symbol ||
      (symbol->kind != SYMBOL_CONSTANT && !symbol->has_constant_value)) {
    return 0;
  }
  if (symbol->has_constant_value && symbol->constant_is_float) {
    type_checker_constant_from_float(out_value, symbol->constant_float_value);
    return 1;
  }
  type_checker_constant_from_int(out_value,
                                 symbol->has_constant_value
                                     ? symbol->constant_integer_value
                                     : symbol->data.constant.value);
  return 1;
}

static int type_checker_eval_sizeof(TypeChecker *checker, CallExpression *call,
                                    TypeCheckerConstant *out_value) {
  Identifier *type_id = NULL;
  Type *type = NULL;
  if (strcmp(call->function_name, "sizeof") != 0 ||
      call->argument_count != 1 || !call->arguments[0] ||
      call->arguments[0]->type != AST_IDENTIFIER) {
    return 0;
  }
  type_id = (Identifier *)call->arguments[0]->data;
  type = (checker && type_id)
             ? type_checker_get_type_by_name(checker, type_id->name)
             : NULL;
  if (!type || type->size > (size_t)LLONG_MAX) {
    return 0;
  }
  type_checker_constant_from_int(out_value, (long long)type->size);
  return 1;
}

static int type_checker_eval_call_constant(TypeChecker *checker,
                                           ASTNode *expression,
                                           TypeCheckerConstant *out_value) {
  CallExpression *call = (CallExpression *)expression->data;
  long long folded = 0;
  if (!call || !call->function_name) {
    return 0;
  }
  if (strcmp(call->function_name, "offsetof") == 0) {
    if (!type_checker_eval_offsetof(checker, call, expression->location,
                                    &folded)) {
      return 0;
    }
    type_checker_constant_from_int(out_value, folded);
    return 1;
  }
  if (strcmp(call->function_name, "layoutof") == 0) {
    if (!type_checker_eval_layoutof(checker, call, expression->location,
                                    &folded)) {
      return 0;
    }
    type_checker_constant_from_int(out_value, folded);
    return 1;
  }
  return type_checker_eval_sizeof(checker, call, out_value);
}

static int type_checker_eval_member_constant(TypeChecker *checker,
                                             ASTNode *expression,
                                             TypeCheckerConstant *out_value) {
  ComptimeValue folded = comptime_none();
  if (!checker || !type_checker_eval_comptime(checker, expression, &folded)) {
    return 0;
  }
  if (folded.kind == COMPTIME_INT) {
    type_checker_constant_from_int(out_value, folded.as.int_value);
    return 1;
  }
  if (folded.kind == COMPTIME_FLOAT) {
    type_checker_constant_from_float(out_value, folded.as.float_value);
    return 1;
  }
  return 0;
}

static int type_checker_eval_unary(TypeChecker *checker, ASTNode *expression,
                                   TypeCheckerConstant *out_value) {
  UnaryExpression *unary_expr = (UnaryExpression *)expression->data;
  TypeCheckerConstant operand = {0};
  const char *op = NULL;
  if (!unary_expr || !unary_expr->operator || !unary_expr->operand ||
      !type_checker_eval_numeric_constant(checker, unary_expr->operand,
                                          &operand)) {
    return 0;
  }
  op = unary_expr->operator;
  if (strcmp(op, "+") == 0) {
    *out_value = operand;
    return 1;
  }
  if (strcmp(op, "-") == 0) {
    if (operand.is_float) {
      type_checker_constant_from_float(out_value, -operand.float_value);
    } else {
      type_checker_constant_from_int(out_value, -operand.int_value);
      type_checker_wrap_constant_to_expression_type(checker, expression,
                                                    out_value);
    }
    return 1;
  }
  if (strcmp(op, "!") == 0) {
    type_checker_constant_from_int(out_value,
                                   operand.is_float
                                       ? operand.float_value == 0.0
                                       : operand.int_value == 0);
    return 1;
  }
  if (strcmp(op, "~") == 0 && !operand.is_float) {
    type_checker_constant_from_int(out_value, ~operand.int_value);
    type_checker_wrap_constant_to_expression_type(checker, expression,
                                                  out_value);
    return 1;
  }
  return 0;
}

static int type_checker_eval_numeric_constant(TypeChecker *checker,
                                              ASTNode *expression,
                                              TypeCheckerConstant *out_value) {
  if (!expression || !out_value) {
    return 0;
  }
  switch (expression->type) {
  case AST_CAST_EXPRESSION:
    return type_checker_eval_cast(checker, expression, out_value);
  case AST_NUMBER_LITERAL:
    return type_checker_eval_number(expression, out_value);
  case AST_IDENTIFIER:
    return type_checker_eval_identifier_constant(checker, expression,
                                                 out_value);
  case AST_FUNCTION_CALL:
    return type_checker_eval_call_constant(checker, expression, out_value);
  case AST_MEMBER_ACCESS:
    return type_checker_eval_member_constant(checker, expression, out_value);
  case AST_UNARY_EXPRESSION:
    return type_checker_eval_unary(checker, expression, out_value);
  case AST_BINARY_EXPRESSION:
    return type_checker_eval_binary(checker, expression, out_value);
  default:
    return 0;
  }
}

int type_checker_eval_integer_constant_with_checker(TypeChecker *checker,
                                                    ASTNode *expression,
                                                    long long *out_value) {
  TypeCheckerConstant value = {0};
  ComptimeValue folded = comptime_none();
  if (!out_value) {
    return 0;
  }
  if (type_checker_eval_numeric_constant(checker, expression, &value)) {
    if (value.is_float) {
      return 0;
    }
    *out_value = value.int_value;
    return 1;
  }
  if (checker && type_checker_eval_comptime(checker, expression, &folded) &&
      folded.kind == COMPTIME_INT) {
    *out_value = folded.as.int_value;
    return 1;
  }
  return 0;
}

int type_checker_eval_float_constant_with_checker(TypeChecker *checker,
                                                 ASTNode *expression,
                                                 double *out_value) {
  TypeCheckerConstant value = {0};
  if (!out_value || !type_checker_eval_numeric_constant(checker, expression,
                                                         &value)) {
    return 0;
  }
  *out_value = value.is_float ? value.float_value : (double)value.int_value;
  return 1;
}

int type_checker_eval_integer_constant(ASTNode *expression,
                                              long long *out_value) {
  return type_checker_eval_integer_constant_with_checker(NULL, expression,
                                                        out_value);
}

Type *type_checker_resolve_sizeof_argument(TypeChecker *checker,
                                                  CallExpression *call,
                                                  SourceLocation location) {
  if (!checker || !call) {
    return NULL;
  }

  if (call->argument_count != 1) {
    type_checker_set_error_at_location(
        checker, location, "sizeof expects exactly one type argument");
    return NULL;
  }

  ASTNode *arg = call->arguments ? call->arguments[0] : NULL;
  if (!arg || arg->type != AST_IDENTIFIER) {
    type_checker_set_error_at_location(
        checker, location, "sizeof expects a type name");
    return NULL;
  }

  Identifier *type_id = (Identifier *)arg->data;
  if (type_id) {
    type_checker_bake_local_sizes(checker, &type_id->name);
  }
  Type *type = type_id ? type_checker_get_type_by_name(checker, type_id->name)
                       : NULL;
  if (!type) {
    type_checker_set_error_at_location(
        checker, arg->location, "Unknown type '%s' in sizeof",
        type_id && type_id->name ? type_id->name : "<invalid>");
    return NULL;
  }

  if (type_contains_comptime_only(type)) {
    type_checker_reject_no_runtime_repr(checker, arg->location, type);
    return NULL;
  }

  return type;
}

static void append_field_names(const Type *owner, char *buffer, size_t size) {
  size_t used = 0;
  buffer[0] = '\0';
  for (size_t i = 0; i < owner->field_count; i++) {
    TypeField field;
    if (!type_field_at((Type *)owner, (uint32_t)i, &field) || !field.name) {
      continue;
    }
    size_t need = strlen(field.name) + (used ? 2 : 0);
    if (used + need + 4 >= size) {
      snprintf(buffer + used, size - used, "%s...", used ? ", " : "");
      return;
    }
    used += (size_t)snprintf(buffer + used, size - used, "%s%s",
                             used ? ", " : "", field.name);
  }
}

static void layout_mix(uint64_t *hash, const void *bytes, size_t length) {
  const unsigned char *p = (const unsigned char *)bytes;
  for (size_t i = 0; i < length; i++) {
    *hash ^= (uint64_t)p[i];
    *hash *= 1099511628211ULL;
  }
}

static void layout_mix_u64(uint64_t *hash, uint64_t value) {
  unsigned char bytes[8];
  for (int i = 0; i < 8; i++) {
    bytes[i] = (unsigned char)((value >> (i * 8)) & 0xFF);
  }
  layout_mix(hash, bytes, sizeof(bytes));
}

static void layout_mix_str(uint64_t *hash, const char *s) {
  layout_mix(hash, s ? s : "", s ? strlen(s) : 0);
  layout_mix_u64(hash, 0x1F);
}

static void layout_digest(const Type *type, uint64_t *hash, int depth) {
  if (!type || depth > 8) {
    layout_mix_u64(hash, 0xDEAD);
    return;
  }
  layout_mix_u64(hash, (uint64_t)type->kind);
  layout_mix_u64(hash, (uint64_t)type->size);
  layout_mix_u64(hash, (uint64_t)type->alignment);
  if (type->kind == TYPE_POINTER) {
    return;
  }
  size_t count = type_field_count(type);
  layout_mix_u64(hash, (uint64_t)count);
  for (size_t i = 0; i < count; i++) {
    TypeField field;
    if (!type_field_at((Type *)type, i, &field)) {
      layout_mix_u64(hash, 0xBAD);
      continue;
    }
    layout_mix_str(hash, field.name);
    layout_mix_u64(hash, (uint64_t)field.byte_offset);
    layout_mix_u64(hash, (uint64_t)field.bit_offset);
    layout_mix_u64(hash, (uint64_t)field.bit_width);
    layout_digest(field.type, hash, depth + 1);
  }
}

Type *type_checker_layout_subject(TypeChecker *checker, const ASTNode *query) {
  const CallExpression *call = query && query->type == AST_FUNCTION_CALL
                                   ? (const CallExpression *)query->data
                                   : NULL;
  if (!checker || !call || call->object || !call->function_name ||
      strcmp(call->function_name, "layoutof") != 0 ||
      call->argument_count != 1 || !call->arguments[0]) {
    return NULL;
  }
  ASTNode *argument = call->arguments[0];
  if (argument->type == AST_IDENTIFIER && argument->data) {
    Identifier *named = (Identifier *)argument->data;
    type_checker_bake_local_sizes(checker, &named->name);
    Type *type = type_checker_get_type_by_name(checker, named->name);
    if (type) {
      return type;
    }
  }
  ComptimeValue owner = comptime_none();
  if (!type_checker_eval_comptime(checker, argument, &owner) ||
      owner.kind != COMPTIME_TYPE_REF) {
    return NULL;
  }
  return type_checker_type_from_index(checker, owner.as.type_ref.type_index);
}

static int type_checker_eval_layout_member(const Type *type, const char *member,
                                           ComptimeValue *out_value) {
  if (strcmp(member, "size") == 0) {
    *out_value = comptime_int((long long)type->size);
  } else if (strcmp(member, "align") == 0) {
    *out_value = comptime_int((long long)type->alignment);
  } else if (strcmp(member, "regions") == 0) {
    *out_value = comptime_int(
        type->meta_layout ? (long long)type->meta_layout->region_count : 1);
  } else {
    return 0;
  }
  return 1;
}

int type_checker_eval_layoutof(TypeChecker *checker, CallExpression *call,
                               SourceLocation location,
                               long long *out_digest) {
  if (!checker || !call || !out_digest) {
    return 0;
  }
  if (call->argument_count != 1 || !call->arguments || !call->arguments[0]) {
    type_checker_set_error_at_location(
        checker, location,
        "layoutof expects exactly one type (for example layoutof(Player))");
    return 0;
  }

  ComptimeValue owner = comptime_none();
  if (!type_checker_eval_comptime(checker, call->arguments[0], &owner) ||
      owner.kind != COMPTIME_TYPE_REF) {
    type_checker_set_error_at_location(
        checker, call->arguments[0]->location,
        "layoutof expects a compile-time type");
    return 0;
  }

  Type *type =
      type_checker_type_from_index(checker, owner.as.type_ref.type_index);
  if (!type) {
    type_checker_set_error_at_location(
        checker, call->arguments[0]->location,
        "layoutof could not read that type from the type table");
    return 0;
  }

  uint64_t hash = 14695981039346656037ULL;
  layout_digest(type, &hash, 0);
  *out_digest = (long long)(hash & 0x7FFFFFFFFFFFFFFFULL);
  return 1;
}

long long type_checker_layout_digest(const Type *type) {
  uint64_t hash = 14695981039346656037ULL;
  if (!type) {
    return 0;
  }
  layout_digest(type, &hash, 0);
  return (long long)(hash & 0x7FFFFFFFFFFFFFFFULL);
}

int type_checker_eval_fieldof(TypeChecker *checker, CallExpression *call,
                              SourceLocation location,
                              ComptimeValue *out_value) {
  if (!checker || !call || !out_value) {
    return 0;
  }
  if (call->argument_count != 2 || !call->arguments || !call->arguments[0] ||
      !call->arguments[1]) {
    type_checker_set_error_at_location(
        checker, location,
        "fieldof expects a type and a field name (for example "
        "fieldof(Point, \"x\"))");
    return 0;
  }

  ComptimeValue owner_value = comptime_none();
  if (!type_checker_eval_comptime(checker, call->arguments[0], &owner_value) ||
      owner_value.kind != COMPTIME_TYPE_REF) {
    type_checker_set_error_at_location(
        checker, call->arguments[0]->location,
        "fieldof expects a compile-time type as its first argument");
    return 0;
  }

  ComptimeValue name_value = comptime_none();
  if (!type_checker_eval_comptime(checker, call->arguments[1], &name_value) ||
      name_value.kind != COMPTIME_STRING || !name_value.as.string.value) {
    type_checker_set_error_at_location(
        checker, call->arguments[1]->location,
        "fieldof expects a compile-time string as its second argument (a "
        "string literal, or a `.name` query)");
    return 0;
  }

  Type *owner =
      type_checker_type_from_index(checker, owner_value.as.type_ref.type_index);
  if (!owner) {
    type_checker_set_error_at_location(
        checker, call->arguments[0]->location,
        "fieldof could not read that type from the type table");
    return 0;
  }

  int field_index = type_get_field_index(owner, name_value.as.string.value);
  if (field_index < 0) {
    char names[256];
    append_field_names(owner, names, sizeof(names));
    if (names[0] != '\0') {
      type_checker_set_error_at_location(
          checker, call->arguments[1]->location,
          "'%s' has no field named '%s'; it has %s",
          owner->name ? owner->name : "<anonymous>",
          name_value.as.string.value, names);
    } else {
      type_checker_set_error_at_location(
          checker, call->arguments[1]->location, "'%s' has no fields",
          owner->name ? owner->name : "<anonymous>");
    }
    return 0;
  }

  *out_value = comptime_field_ref(owner_value.as.type_ref.type_index,
                                  (uint32_t)field_index);
  return 1;
}

int type_checker_eval_offsetof(TypeChecker *checker, CallExpression *call,
                               SourceLocation location, long long *out_offset) {
  if (!checker || !call || !out_offset) {
    return 0;
  }
  if (call->argument_count != 1 || !call->arguments || !call->arguments[0]) {
    type_checker_set_error_at_location(
        checker, location, "offsetof expects exactly one field argument");
    return 0;
  }

  ASTNode *arg = call->arguments[0];
  Type *arg_type = type_checker_infer_type(checker, arg);
  if (!arg_type) {
    return 0;
  }
  if (arg_type->kind != TYPE_FIELD) {
    type_checker_set_error_at_location(
        checker, arg->location,
        "offsetof expects a compile-time Field (for example Point.x)");
    return 0;
  }

  ComptimeValue value = comptime_none();
  if (!type_checker_eval_comptime(checker, arg, &value) ||
      value.kind != COMPTIME_FIELD_REF) {
    type_checker_set_error_at_location(
        checker, arg->location,
        "offsetof argument must be a compile-time Field value");
    return 0;
  }

  Type *owner =
      type_checker_type_from_index(checker, value.as.field_ref.type_index);
  TypeField field;
  if (!owner ||
      !type_field_at(owner, value.as.field_ref.field_index, &field)) {
    type_checker_set_error_at_location(
        checker, arg->location,
        "offsetof could not read that field from the type table");
    return 0;
  }
  if (field.byte_offset > (size_t)LLONG_MAX) {
    type_checker_set_error_at_location(checker, arg->location,
                                       "field offset does not fit in int64");
    return 0;
  }
  *out_offset = (long long)field.byte_offset;
  return 1;
}

Type *type_checker_resolve_typeof_argument(TypeChecker *checker,
                                           CallExpression *call,
                                           SourceLocation location) {
  if (!checker || !call) {
    return NULL;
  }

  if (call->argument_count != 1 || !call->arguments || !call->arguments[0]) {
    type_checker_set_error_at_location(
        checker, location, "typeof expects exactly one argument");
    return NULL;
  }

  ASTNode *arg = call->arguments[0];
  if (arg->type == AST_IDENTIFIER && arg->data) {
    Identifier *id = (Identifier *)arg->data;
    if (id && id->name) {
      Type *named = type_checker_get_type_by_name(checker, id->name);
      Symbol *symbol = type_checker_resolve_identifier(checker, id);
      if (named && (!symbol || symbol->kind == SYMBOL_STRUCT ||
                    symbol->kind == SYMBOL_ENUM)) {
        return named;
      }
    }
  }

  Type *inferred = type_checker_infer_type(checker, arg);
  if (!inferred) {
    return NULL;
  }
  return inferred;
}

static int eval_comptime_from_symbol(TypeChecker *checker, Symbol *symbol,
                                     ComptimeValue *out_value) {
  if (!symbol || !out_value) {
    return 0;
  }
  if (!comptime_is_none(symbol->comptime_value)) {
    *out_value = symbol->comptime_value;
    return 1;
  }
  if (symbol->kind == SYMBOL_STRUCT || symbol->kind == SYMBOL_ENUM) {
    if (!symbol->type) {
      return 0;
    }
    uint32_t index = type_checker_intern_type(checker, symbol->type);
    if (index == UINT32_MAX) {
      return 0;
    }
    *out_value = comptime_type_ref(index);
    return 1;
  }
  if (symbol->has_constant_value) {
    if (symbol->constant_is_float) {
      *out_value = comptime_float(symbol->constant_float_value);
    } else {
      *out_value = comptime_int(symbol->constant_integer_value);
    }
    return 1;
  }
  if (symbol->kind == SYMBOL_CONSTANT) {
    *out_value = comptime_int(symbol->data.constant.value);
    return 1;
  }
  return 0;
}

static int type_checker_eval_comptime_member(TypeChecker *checker,
                                             ASTNode *expression,
                                             ComptimeValue *out_value);

static const char *comptime_text_of(TypeChecker *checker, ComptimeValue value) {
  char buffer[64];
  switch (value.kind) {
  case COMPTIME_STRING:
    return value.as.string.value;
  case COMPTIME_INT:
    snprintf(buffer, sizeof(buffer), "%lld", value.as.int_value);
    return string_intern(buffer);
  case COMPTIME_FLOAT:
    snprintf(buffer, sizeof(buffer), "%g", value.as.float_value);
    return string_intern(buffer);
  default:
    (void)checker;
    return NULL;
  }
}

static int comptime_join(TypeChecker *checker, const char *left,
                         const char *right, ComptimeValue *out_value) {
  size_t total;
  char *joined;
  if (!left || !right) {
    return 0;
  }
  total = strlen(left) + strlen(right);
  joined = malloc(total + 1);
  if (!joined) {
    return 0;
  }
  memcpy(joined, left, strlen(left));
  memcpy(joined + strlen(left), right, strlen(right) + 1);
  *out_value = comptime_string(string_intern(joined));
  free(joined);
  checker->comptime_text_bytes += total;
  return out_value->as.string.value != NULL;
}

static int comptime_text_argument(TypeChecker *checker,
                                  const CallExpression *call, size_t index,
                                  const char **out) {
  ComptimeValue value = comptime_none();
  if (index >= call->argument_count ||
      !type_checker_eval_comptime(checker, call->arguments[index], &value) ||
      value.kind != COMPTIME_STRING || !value.as.string.value) {
    return 0;
  }
  *out = value.as.string.value;
  return 1;
}

static int comptime_int_argument(TypeChecker *checker,
                                 const CallExpression *call, size_t index,
                                 long long *out) {
  ComptimeValue value = comptime_none();
  if (index >= call->argument_count ||
      !type_checker_eval_comptime(checker, call->arguments[index], &value) ||
      value.kind != COMPTIME_INT) {
    return 0;
  }
  *out = value.as.int_value;
  return 1;
}

static int comptime_text_piece(const char *text, size_t start, size_t length,
                               ComptimeValue *out_value) {
  char *piece = malloc(length + 1);
  if (!piece) {
    return 0;
  }
  memcpy(piece, text + start, length);
  piece[length] = '\0';
  *out_value = comptime_string(string_intern(piece));
  free(piece);
  return out_value->as.string.value != NULL;
}

static int comptime_is_space(char c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' ||
         c == '\f';
}

static int comptime_is_std_conv(const Symbol *callee) {
  const char *home = callee ? callee->decl_file : NULL;
  size_t home_length = home ? strlen(home) : 0;
  return callee && callee->kind == SYMBOL_FUNCTION && home_length >= 15 &&
         strcmp(home + home_length - 11, "conv.mettle") == 0 &&
         (strncmp(home + home_length - 15, "std/", 4) == 0 ||
          strncmp(home + home_length - 15, "std\\", 4) == 0);
}

static int comptime_text_pair(const char *name, const char *text,
                              const char *other, ComptimeValue *out_value);

static int comptime_string_call(TypeChecker *checker,
                                const CallExpression *call,
                                ComptimeValue *out_value) {
  const char *name = call->function_name;
  const char *text = NULL;
  const char *other = NULL;
  long long start = 0;
  long long length = 0;
  Symbol *callee = name ? symbol_table_lookup(checker->symbol_table, name)
                        : NULL;
  if (!comptime_is_std_conv(callee) || call->object ||
      !comptime_text_argument(checker, call, 0, &text)) {
    return 0;
  }
  size_t size = strlen(text);
  if (strcmp(name, "str_slice") == 0 && call->argument_count == 3 &&
      comptime_int_argument(checker, call, 1, &start) &&
      comptime_int_argument(checker, call, 2, &length)) {
    if (start < 0 || length < 0 || (size_t)start > size ||
        (size_t)length > size - (size_t)start) {
      return 0;
    }
    return comptime_text_piece(text, (size_t)start, (size_t)length,
                               out_value);
  }
  if ((strcmp(name, "str_trim") == 0 || strcmp(name, "str_trim_start") == 0 ||
       strcmp(name, "str_trim_end") == 0) &&
      call->argument_count == 1) {
    size_t first = 0;
    size_t last = size;
    if (strcmp(name, "str_trim_end") != 0) {
      while (first < size && comptime_is_space(text[first])) {
        first++;
      }
    }
    if (strcmp(name, "str_trim_start") != 0) {
      while (last > first && comptime_is_space(text[last - 1])) {
        last--;
      }
    }
    return comptime_text_piece(text, first, last - first, out_value);
  }
  if (call->argument_count != 2 ||
      !comptime_text_argument(checker, call, 1, &other)) {
    return 0;
  }
  return comptime_text_pair(name, text, other, out_value);
}

static int comptime_text_pair(const char *name, const char *text,
                              const char *other, ComptimeValue *out_value) {
  size_t size = strlen(text);
  size_t other_size = strlen(other);
  if (strcmp(name, "str_compare") == 0) {
    int order = strcmp(text, other);
    *out_value = comptime_int(order < 0 ? -1 : order > 0 ? 1 : 0);
    return 1;
  }
  if (strcmp(name, "str_contains") == 0) {
    *out_value = comptime_int(strstr(text, other) != NULL);
    return 1;
  }
  if (strcmp(name, "str_starts_with") == 0) {
    *out_value = comptime_int(other_size <= size &&
                              memcmp(text, other, other_size) == 0);
    return 1;
  }
  if (strcmp(name, "str_ends_with") == 0) {
    *out_value =
        comptime_int(other_size <= size &&
                     memcmp(text + size - other_size, other, other_size) == 0);
    return 1;
  }
  if (strcmp(name, "str_count") == 0) {
    long long count = 0;
    if (other_size == 0) {
      *out_value = comptime_int((long long)size + 1);
      return 1;
    }
    for (const char *at = strstr(text, other); at;
         at = strstr(at + other_size, other)) {
      count++;
    }
    *out_value = comptime_int(count);
    return 1;
  }
  return 0;
}

static int comptime_binary(TypeChecker *checker, ASTNode *expression,
                           ComptimeValue *out_value) {
  BinaryExpression *binary = (BinaryExpression *)expression->data;
  ComptimeValue left = comptime_none();
  ComptimeValue right = comptime_none();
  const char *op;
  if (!binary || !binary->operator|| !binary->left || !binary->right) {
    return 0;
  }
  op = binary->operator;
  if (!type_checker_eval_comptime(checker, binary->left, &left) ||
      !type_checker_eval_comptime(checker, binary->right, &right)) {
    return 0;
  }
  if (strcmp(op, "+") == 0 &&
      (left.kind == COMPTIME_STRING || right.kind == COMPTIME_STRING)) {
    return comptime_join(checker, comptime_text_of(checker, left),
                         comptime_text_of(checker, right), out_value);
  }
  if (left.kind == COMPTIME_STRING && right.kind == COMPTIME_STRING &&
      left.as.string.value && right.as.string.value) {
    int order = strcmp(left.as.string.value, right.as.string.value);
    order = order < 0 ? -1 : order > 0 ? 1 : 0;
    if (strcmp(op, "==") == 0) {
      *out_value = comptime_int(order == 0);
    } else if (strcmp(op, "!=") == 0) {
      *out_value = comptime_int(order != 0);
    } else if (strcmp(op, "<") == 0) {
      *out_value = comptime_int(order < 0);
    } else if (strcmp(op, "<=") == 0) {
      *out_value = comptime_int(order <= 0);
    } else if (strcmp(op, ">") == 0) {
      *out_value = comptime_int(order > 0);
    } else if (strcmp(op, ">=") == 0) {
      *out_value = comptime_int(order >= 0);
    } else {
      return 0;
    }
    return 1;
  }
  if (left.kind == COMPTIME_INT && right.kind == COMPTIME_INT) {
    long long a = left.as.int_value;
    long long b = right.as.int_value;
    if (strcmp(op, "+") == 0) {
      *out_value = comptime_int(a + b);
    } else if (strcmp(op, "-") == 0) {
      *out_value = comptime_int(a - b);
    } else if (strcmp(op, "*") == 0) {
      *out_value = comptime_int(a * b);
    } else if (strcmp(op, "/") == 0 && b != 0) {
      *out_value = comptime_int(a / b);
    } else if (strcmp(op, "%") == 0 && b != 0) {
      *out_value = comptime_int(a % b);
    } else if (strcmp(op, "<") == 0) {
      *out_value = comptime_int(a < b);
    } else if (strcmp(op, "<=") == 0) {
      *out_value = comptime_int(a <= b);
    } else if (strcmp(op, ">") == 0) {
      *out_value = comptime_int(a > b);
    } else if (strcmp(op, ">=") == 0) {
      *out_value = comptime_int(a >= b);
    } else if (strcmp(op, "==") == 0) {
      *out_value = comptime_int(a == b);
    } else if (strcmp(op, "!=") == 0) {
      *out_value = comptime_int(a != b);
    } else {
      return 0;
    }
    return 1;
  }
  return 0;
}

static int comptime_call(TypeChecker *checker, ASTNode *expression,
                         ComptimeValue *out_value);
static int comptime_index(TypeChecker *checker, ASTNode *expression,
                          ComptimeValue *out_value);

const char *type_checker_fold_import_str(TypeChecker *checker,
                                         ASTNode *expression, char *why,
                                         size_t why_size) {
  ImportStrExpression *embed = (ImportStrExpression *)expression->data;
  ComptimeValue path = comptime_none();
  if (!embed || !embed->path ||
      !type_checker_eval_comptime(checker, embed->path, &path) ||
      path.kind != COMPTIME_STRING || !path.as.string.value) {
    snprintf(why, why_size,
             "'import_str' reads its file while compiling, so its path has to "
             "be text the compiler already knows: a literal, a 'const string', "
             "or a compile-time binding, "
             "declared before this line");
    return why;
  }
  size_t length = 0;
  char *bytes = import_resolver_read_embedded(expression->location.filename,
                                              path.as.string.value, &length);
  StringLiteral *literal = calloc(1, sizeof(StringLiteral));
  if (!bytes || !literal) {
    snprintf(why, why_size, "Could not read embedded file '%s'",
             path.as.string.value);
    free(bytes);
    free(literal);
    return why;
  }
  ast_destroy_node(embed->path);
  free(embed);
  free(expression->children);
  expression->children = NULL;
  expression->child_count = 0;
  expression->child_capacity = 0;
  expression->child_capacity_owner = NULL;
  literal->value = bytes;
  literal->length = length;
  expression->type = AST_STRING_LITERAL;
  expression->data = literal;
  expression->resolved_type = NULL;
  return NULL;
}

int type_checker_eval_comptime(TypeChecker *checker, ASTNode *expression,
                               ComptimeValue *out_value) {
  if (!checker || !expression || !out_value) {
    return 0;
  }
  *out_value = comptime_none();

  switch (expression->type) {
  case AST_NUMBER_LITERAL: {
    NumberLiteral *literal = (NumberLiteral *)expression->data;
    if (!literal) {
      return 0;
    }
    if (literal->is_float) {
      *out_value = comptime_float(literal->float_value);
    } else {
      *out_value = comptime_int(literal->int_value);
    }
    return 1;
  }

  case AST_IMPORT_STR: {
    char why[400];
    return !type_checker_fold_import_str(checker, expression, why,
                                         sizeof(why)) &&
           type_checker_eval_comptime(checker, expression, out_value);
  }

  case AST_STRING_LITERAL: {
    StringLiteral *literal = (StringLiteral *)expression->data;
    if (!literal || !literal->value || strlen(literal->value) < literal->length) {
      return 0;
    }
    *out_value = comptime_string(string_intern(literal->value));
    return out_value->as.string.value != NULL;
  }

  case AST_IDENTIFIER: {
    Identifier *identifier = (Identifier *)expression->data;
    if (!identifier || !identifier->name) {
      return 0;
    }
    Symbol *symbol = type_checker_resolve_identifier(checker, identifier);
    if (eval_comptime_from_symbol(checker, symbol, out_value)) {
      return 1;
    }
    Type *named = type_checker_get_type_by_name(checker, identifier->name);
    if (named) {
      uint32_t index = type_checker_intern_type(checker, named);
      if (index == UINT32_MAX) {
        return 0;
      }
      *out_value = comptime_type_ref(index);
      return 1;
    }
    return 0;
  }

  case AST_FUNCTION_CALL:
    return comptime_call(checker, expression, out_value);

  case AST_BINARY_EXPRESSION:
    return comptime_binary(checker, expression, out_value);

  case AST_MEMBER_ACCESS:
    return type_checker_eval_comptime_member(checker, expression, out_value);

  case AST_INDEX_EXPRESSION:
    return comptime_index(checker, expression, out_value);

  default:
    return 0;
  }
}

static int comptime_interpolated_part(TypeChecker *checker, ASTNode *part,
                                      ComptimeValue *out_value) {
  ComptimeValue value = comptime_none();
  if (!type_checker_eval_comptime(checker, part, &value)) {
    return 0;
  }
  if (value.kind == COMPTIME_INT) {
    Type *type = type_checker_infer_type(checker, part);
    if (!type || !type_checker_is_integer_type(type) ||
        type->kind == TYPE_BOOL || type->kind == TYPE_CHAR ||
        (type->kind == TYPE_UINT64 && value.as.int_value < 0)) {
      return 0;
    }
    const char *text = comptime_text_of(checker, value);
    value = comptime_string(text ? string_intern(text) : NULL);
  }
  *out_value = value;
  return value.kind == COMPTIME_STRING && value.as.string.value;
}

static int comptime_call(TypeChecker *checker, ASTNode *expression,
                         ComptimeValue *out_value) {
  CallExpression *call = (CallExpression *)expression->data;
  if (!call || !call->function_name) {
    return 0;
  }
  if (strcmp(call->function_name, "offsetof") == 0) {
    long long offset = 0;
    if (!type_checker_eval_offsetof(checker, call, expression->location,
                                    &offset)) {
      return 0;
    }
    *out_value = comptime_int(offset);
    return 1;
  }
  if (strcmp(call->function_name, "typeof") == 0) {
    Type *referred = type_checker_resolve_typeof_argument(
        checker, call, expression->location);
    if (!referred) {
      return 0;
    }
    uint32_t index = type_checker_intern_type(checker, referred);
    if (index == UINT32_MAX) {
      return 0;
    }
    *out_value = comptime_type_ref(index);
    return 1;
  }
  if (strcmp(call->function_name, "sizeof") == 0) {
    Type *sized = type_checker_resolve_sizeof_argument(
        checker, call, expression->location);
    if (!sized) {
      return 0;
    }
    *out_value = comptime_int((long long)sized->size);
    return 1;
  }
  if (strcmp(call->function_name, "fieldof") == 0) {
    return type_checker_eval_fieldof(checker, call, expression->location,
                                     out_value);
  }
  if (strcmp(call->function_name, "layoutof") == 0) {
    long long digest = 0;
    if (!type_checker_eval_layoutof(checker, call, expression->location,
                                    &digest)) {
      return 0;
    }
    *out_value = comptime_int(digest);
    return 1;
  }
  if (strcmp(call->function_name, "textof") == 0 &&
      call->argument_count == 1) {
    ComptimeValue inner = comptime_none();
    const char *text;
    if (!type_checker_eval_comptime(checker, call->arguments[0], &inner)) {
      return 0;
    }
    text = comptime_text_of(checker, inner);
    if (!text) {
      return 0;
    }
    *out_value = comptime_string(string_intern(text));
    checker->comptime_text_bytes += strlen(text);
    return out_value->as.string.value != NULL;
  }
  if (strcmp(call->function_name, "__mtl_interp") == 0 &&
      call->argument_count == 1) {
    return comptime_interpolated_part(checker, call->arguments[0], out_value);
  }
  return comptime_string_call(checker, call, out_value);
}

static int comptime_index(TypeChecker *checker, ASTNode *expression,
                          ComptimeValue *out_value) {
  ArrayIndexExpression *index_expr =
      (ArrayIndexExpression *)expression->data;
  if (!index_expr || !index_expr->array || !index_expr->index) {
    return 0;
  }
  ComptimeValue sequence = comptime_none();
  ComptimeValue subscript = comptime_none();
  if (!type_checker_eval_comptime(checker, index_expr->array, &sequence) ||
      (sequence.kind != COMPTIME_SEQUENCE &&
       sequence.kind != COMPTIME_STRING) ||
      !type_checker_eval_comptime(checker, index_expr->index, &subscript) ||
      subscript.kind != COMPTIME_INT) {
    return 0;
  }
  if (sequence.kind == COMPTIME_STRING) {
    const char *text = sequence.as.string.value;
    if (!text || subscript.as.int_value < 0 ||
        (size_t)subscript.as.int_value >= strlen(text)) {
      return 0;
    }
    *out_value =
        comptime_int((unsigned char)text[subscript.as.int_value]);
    return 1;
  }
  return type_checker_eval_sequence_index(sequence, subscript.as.int_value,
                                          out_value);
}

static int type_checker_eval_comptime_member(TypeChecker *checker,
                                             ASTNode *expression,
                                             ComptimeValue *out_value) {
  MemberAccess *member = (MemberAccess *)expression->data;
  if (!member || !member->object || !member->member) {
    return 0;
  }
  const Type *laid_out = type_checker_layout_subject(checker, member->object);
  if (laid_out) {
    return type_checker_eval_layout_member(laid_out, member->member, out_value);
  }
  ComptimeValue owner = comptime_none();
  if (!type_checker_eval_comptime(checker, member->object, &owner)) {
    return 0;
  }
  if (owner.kind == COMPTIME_FIELD_REF) {
    return type_checker_eval_field_member(checker, owner, member->member,
                                          out_value);
  }
  if (owner.kind == COMPTIME_SEQUENCE) {
    return type_checker_eval_sequence_member(checker, owner, member->member,
                                             out_value);
  }
  if (owner.kind == COMPTIME_ROW) {
    return type_checker_eval_row_member(checker, owner, member->member,
                                        out_value);
  }
  if (owner.kind == COMPTIME_STRING && owner.as.string.value &&
      strcmp(member->member, "length") == 0) {
    *out_value = comptime_int((long long)strlen(owner.as.string.value));
    return 1;
  }
  if (owner.kind != COMPTIME_TYPE_REF) {
    return 0;
  }
  Type *referred =
      type_checker_type_from_index(checker, owner.as.type_ref.type_index);
  if (!referred) {
    return 0;
  }
  if (referred->kind == TYPE_ENUM) {
    for (size_t i = 0; i < referred->enum_member_count; i++) {
      if (referred->enum_member_names[i] &&
          strcmp(referred->enum_member_names[i], member->member) == 0) {
        *out_value = comptime_int(referred->enum_member_values[i]);
        return 1;
      }
    }
  }
  int field_index = type_get_field_index(referred, member->member);
  if (field_index >= 0) {
    *out_value = comptime_field_ref(owner.as.type_ref.type_index,
                                    (uint32_t)field_index);
    return 1;
  }
  return type_checker_eval_type_member(checker, owner, member->member,
                                       out_value);
}

int type_checker_validate_static_assert(TypeChecker *checker,
                                               CallExpression *call,
                                               SourceLocation location) {
  if (!checker || !call) {
    return 0;
  }

  if (call->argument_count != 1) {
    type_checker_set_error_at_location(
        checker, location, "static_assert expects exactly one condition");
    return 0;
  }

  long long value = 0;
  if (!type_checker_eval_integer_constant_with_checker(
          checker, call->arguments[0], &value)) {
    if (call->arguments[0] &&
        !type_checker_infer_type(checker, call->arguments[0])) {
      return 0;
    }
    type_checker_set_error_at_location(
        checker, call->arguments[0] ? call->arguments[0]->location : location,
        "static_assert condition must be a compile-time integer expression");
    return 0;
  }

  if (value == 0) {
    type_checker_set_error_at_location(checker, location,
                                       "static_assert failed");
    return 0;
  }

  return 1;
}

void type_checker_buffer_extent_clear(TypeChecker *checker) {
  if (!checker) {
    return;
  }

  TrackedBufferExtent *node = checker->tracked_buffer_extents;
  while (node) {
    TrackedBufferExtent *next = node->next;
    free(node->name);
    free(node);
    node = next;
  }
  checker->tracked_buffer_extents = NULL;
}

void type_checker_buffer_extent_exit_scope(TypeChecker *checker,
                                                  int scope_depth) {
  if (!checker) {
    return;
  }

  TrackedBufferExtent **node_ptr = &checker->tracked_buffer_extents;
  while (*node_ptr) {
    TrackedBufferExtent *node = *node_ptr;
    if (node->scope_depth == scope_depth) {
      *node_ptr = node->next;
      free(node->name);
      free(node);
      continue;
    }
    node_ptr = &node->next;
  }
}

TrackedBufferExtent *
type_checker_buffer_extent_find(TypeChecker *checker, const char *name) {
  if (!checker || !name) {
    return NULL;
  }

  TrackedBufferExtent *node = checker->tracked_buffer_extents;
  while (node) {
    if (node->name && strcmp(node->name, name) == 0) {
      return node;
    }
    node = node->next;
  }
  return NULL;
}

int type_checker_buffer_extent_declare(TypeChecker *checker,
                                              const char *name,
                                              long long byte_count,
                                              long long known_alignment) {
  if (!checker || !name) {
    return 0;
  }

  TrackedBufferExtent *node = malloc(sizeof(TrackedBufferExtent));
  if (!node) {
    return 0;
  }

  node->name = strdup(name);
  if (!node->name) {
    free(node);
    return 0;
  }

  node->byte_count = byte_count;
  node->known_alignment = known_alignment;
  node->scope_depth = checker->tracked_scope_depth;
  node->next = checker->tracked_buffer_extents;
  checker->tracked_buffer_extents = node;
  return 1;
}

int type_checker_buffer_extent_set(TypeChecker *checker, const char *name,
                                          long long byte_count,
                                          long long known_alignment) {
  if (!checker || !name) {
    return 0;
  }

  TrackedBufferExtent *node = type_checker_buffer_extent_find(checker, name);
  if (!node) {
    return type_checker_buffer_extent_declare(checker, name, byte_count,
                                              known_alignment);
  }

  node->byte_count = byte_count;
  node->known_alignment = known_alignment;
  return 1;
}

long long type_checker_default_heap_alignment(void) {
  return 8;
}

long long
type_checker_extract_allocation_call_alignment(CallExpression *call) {
  if (!call || !call->function_name) {
    return -1;
  }
  if (strcmp(call->function_name, "malloc") == 0 ||
      strcmp(call->function_name, "calloc") == 0) {
    return type_checker_default_heap_alignment();
  }
  return -1;
}

long long type_checker_known_alignment_after_offset(long long base_align,
                                                           long long offset) {
  if (base_align <= 0) {
    return -1;
  }
  if (offset == 0) {
    return base_align;
  }
  if (offset == LLONG_MIN) {
    return 1;
  }

  long long magnitude = offset < 0 ? -offset : offset;
  long long result = base_align;
  while (result > 1 && (magnitude % result) != 0) {
    result /= 2;
  }
  return result > 0 ? result : 1;
}

const char *type_checker_extract_identifier_name(ASTNode *expression) {
  if (!expression) {
    return NULL;
  }

  if (expression->type == AST_CAST_EXPRESSION) {
    CastExpression *cast_expr = (CastExpression *)expression->data;
    if (!cast_expr) {
      return NULL;
    }
    return type_checker_extract_identifier_name(cast_expr->operand);
  }

  if (expression->type != AST_IDENTIFIER) {
    return NULL;
  }

  Identifier *id = (Identifier *)expression->data;
  if (!id || !id->name) {
    return NULL;
  }
  return id->name;
}

long long
type_checker_extract_allocation_call_extent(CallExpression *call) {
  if (!call || !call->function_name) {
    return -1;
  }

  if (strcmp(call->function_name, "malloc") == 0) {
    if (call->argument_count != 1) {
      return -1;
    }
    long long size = 0;
    if (!type_checker_eval_integer_constant(call->arguments[0], &size) ||
        size < 0) {
      return -1;
    }
    return size;
  }

  if (strcmp(call->function_name, "calloc") == 0) {
    if (call->argument_count != 2) {
      return -1;
    }
    long long count = 0;
    long long size = 0;
    if (!type_checker_eval_integer_constant(call->arguments[0], &count) ||
        !type_checker_eval_integer_constant(call->arguments[1], &size) ||
        count < 0 || size < 0) {
      return -1;
    }
    if (count > 0 && size > (LLONG_MAX / count)) {
      return -1;
    }
    return count * size;
  }

  return -1;
}

long long type_checker_extract_known_buffer_extent(TypeChecker *checker,
                                                          ASTNode *expression) {
  if (!expression) {
    return -1;
  }

  if (expression->type == AST_CAST_EXPRESSION) {
    CastExpression *cast_expr = (CastExpression *)expression->data;
    if (!cast_expr) {
      return -1;
    }
    return type_checker_extract_known_buffer_extent(checker, cast_expr->operand);
  }

  if (expression->type == AST_FUNCTION_CALL) {
    CallExpression *call = (CallExpression *)expression->data;
    return type_checker_extract_allocation_call_extent(call);
  }

  if (expression->type == AST_BINARY_EXPRESSION) {
    BinaryExpression *binary_expr = (BinaryExpression *)expression->data;
    if (!binary_expr || !binary_expr->operator || !binary_expr->left ||
        !binary_expr->right) {
      return -1;
    }
    if (strcmp(binary_expr->operator, "+") == 0) {
      long long offset = 0;
      long long base_extent = -1;
      if (type_checker_eval_integer_constant(binary_expr->right, &offset)) {
        base_extent =
            type_checker_extract_known_buffer_extent(checker, binary_expr->left);
      } else if (type_checker_eval_integer_constant(binary_expr->left, &offset)) {
        base_extent =
            type_checker_extract_known_buffer_extent(checker, binary_expr->right);
      } else {
        return -1;
      }
      if (base_extent < 0 || offset < 0) {
        return -1;
      }
      if (offset >= base_extent) {
        return 0;
      }
      return base_extent - offset;
    }
  }

  const char *name = type_checker_extract_identifier_name(expression);
  if (!name) {
    return -1;
  }

  TrackedBufferExtent *node = type_checker_buffer_extent_find(checker, name);
  if (!node) {
    return -1;
  }

  return node->byte_count;
}

long long
type_checker_extract_known_pointer_alignment(TypeChecker *checker,
                                             ASTNode *expression) {
  if (!expression) {
    return -1;
  }

  if (expression->type == AST_CAST_EXPRESSION) {
    CastExpression *cast_expr = (CastExpression *)expression->data;
    if (!cast_expr) {
      return -1;
    }
    return type_checker_extract_known_pointer_alignment(checker,
                                                        cast_expr->operand);
  }

  if (expression->type == AST_FUNCTION_CALL) {
    CallExpression *call = (CallExpression *)expression->data;
    return type_checker_extract_allocation_call_alignment(call);
  }

  if (expression->type == AST_BINARY_EXPRESSION) {
    BinaryExpression *binary_expr = (BinaryExpression *)expression->data;
    if (!binary_expr || !binary_expr->operator || !binary_expr->left ||
        !binary_expr->right) {
      return -1;
    }

    if (strcmp(binary_expr->operator, "+") == 0 ||
        strcmp(binary_expr->operator, "-") == 0) {
      long long offset = 0;
      long long base_align = -1;

      if (type_checker_eval_integer_constant(binary_expr->right, &offset)) {
        base_align = type_checker_extract_known_pointer_alignment(
            checker, binary_expr->left);
      } else if (strcmp(binary_expr->operator, "+") == 0 &&
                 type_checker_eval_integer_constant(binary_expr->left,
                                                   &offset)) {
        base_align = type_checker_extract_known_pointer_alignment(
            checker, binary_expr->right);
      } else {
        return -1;
      }

      if (base_align <= 0) {
        return -1;
      }
      return type_checker_known_alignment_after_offset(base_align, offset);
    }
  }

  const char *name = type_checker_extract_identifier_name(expression);
  if (!name) {
    return -1;
  }

  TrackedBufferExtent *node = type_checker_buffer_extent_find(checker, name);
  if (!node) {
    return -1;
  }

  return node->known_alignment;
}

void type_checker_warn_potential_misaligned_cast(TypeChecker *checker,
                                                        ASTNode *expression,
                                                        CastExpression *cast_expr,
                                                        Type *target_type) {
  if (!checker || !checker->error_reporter || !expression || !cast_expr ||
      !target_type || target_type->kind != TYPE_POINTER ||
      !target_type->base_type) {
    return;
  }

  size_t required_alignment = target_type->base_type->alignment;
  if (required_alignment <= 1) {
    return;
  }

  long long known_alignment =
      type_checker_extract_known_pointer_alignment(checker, cast_expr->operand);
  if (known_alignment <= 0) {
    return;
  }

  if (known_alignment < (long long)required_alignment) {
    char message[512];
    snprintf(
        message, sizeof(message),
        "Cast to %s may violate required %zu-byte alignment (known alignment %lld)",
        target_type->name ? target_type->name : "pointer", required_alignment,
        known_alignment);
    error_reporter_add_warning(checker->error_reporter, ERROR_SEMANTIC,
                               expression->location, message);
  }
}

static ASTNode *type_checker_pointer_laundered_through_integer(
    TypeChecker *checker, ASTNode *operand) {
  CastExpression *inner = NULL;
  Type *inner_target = NULL;
  Type *inner_source = NULL;

  if (!operand || operand->type != AST_CAST_EXPRESSION || !operand->data) {
    return NULL;
  }
  inner = (CastExpression *)operand->data;
  if (!inner->type_name || !inner->operand) {
    return NULL;
  }
  inner_target = type_checker_get_type_by_name(checker, inner->type_name);
  if (!inner_target || !type_checker_is_integer_type(inner_target)) {
    return NULL;
  }
  inner_source = inner->operand->resolved_type;
  if (!inner_source) {
    inner_source = type_checker_infer_type(checker, inner->operand);
  }
  if (!inner_source || (inner_source->kind != TYPE_POINTER &&
                        inner_source->kind != TYPE_FUNCTION_POINTER)) {
    return NULL;
  }
  return inner->operand;
}

void type_checker_warn_pointer_integer_round_trip(TypeChecker *checker,
                                                  ASTNode *expression,
                                                  CastExpression *cast_expr,
                                                  Type *target_type) {
  ASTNode *pointer = NULL;
  char message[512];
  char help[512];

  if (!checker || !checker->error_reporter || !expression || !cast_expr ||
      !target_type || (target_type->kind != TYPE_POINTER &&
                       target_type->kind != TYPE_FUNCTION_POINTER)) {
    return;
  }
  pointer = type_checker_pointer_laundered_through_integer(checker,
                                                           cast_expr->operand);
  if (!pointer) {
    return;
  }

  snprintf(message, sizeof(message),
           "This pointer is cast to an integer and straight back to a pointer");
  snprintf(help, sizeof(help),
           "write the pointer cast on its own: (%s)<pointer>. The integer in "
           "between is the same address with its provenance dropped, which the "
           "borrow checker and --verify cannot follow through",
           target_type->name ? target_type->name : "T*");
  error_reporter_add_warning_with_suggestion(
      checker->error_reporter, ERROR_SEMANTIC, expression->location, message,
      help);
  error_reporter_set_last_code(checker->error_reporter, "M0120");
}

static int g_sign_compare_quiet = 0;

void type_checker_sign_compare_quiet(int delta) {
  g_sign_compare_quiet += delta;
}

int type_checker_compare_is_unsigned(const Type *left, const Type *right) {
  int left_bits = 0;
  int left_signed = 0;
  int right_bits = 0;
  int right_signed = 0;
  int left_int = type_checker_integer_type_shape(left, &left_bits, &left_signed);
  int right_int =
      type_checker_integer_type_shape(right, &right_bits, &right_signed);
  if (left_int && right_int && left_signed != right_signed) {
    if (left->kind == TYPE_CHAR || right->kind == TYPE_CHAR) {
      return 0;
    }
    int signed_bits = left_signed ? left_bits : right_bits;
    int unsigned_bits = left_signed ? right_bits : left_bits;
    return signed_bits <= unsigned_bits;
  }
  return (left_int && !left_signed) || (right_int && !right_signed);
}

void type_checker_warn_mixed_sign_compare(TypeChecker *checker,
                                          SourceLocation location,
                                          const char *op, ASTNode *left,
                                          Type *left_type, ASTNode *right,
                                          Type *right_type) {
  int left_bits = 0;
  int left_signed = 0;
  int right_bits = 0;
  int right_signed = 0;
  char message[512];
  char help[512];
  ASTNode *signed_side;
  Type *signed_type;
  Type *unsigned_type;
  int has_min = 0;
  int has_max = 0;
  long long min = 0;
  long long max = 0;

  if (!checker || !checker->error_reporter || g_sign_compare_quiet > 0 ||
      !type_checker_integer_type_shape(left_type, &left_bits, &left_signed) ||
      !type_checker_integer_type_shape(right_type, &right_bits, &right_signed) ||
      left_signed == right_signed ||
      !type_checker_compare_is_unsigned(left_type, right_type)) {
    return;
  }
  signed_side = left_signed ? left : right;
  signed_type = left_signed ? left_type : right_type;
  unsigned_type = left_signed ? right_type : left_type;
  if (type_checker_expression_range(checker, signed_side, &has_min, &min,
                                    &has_max, &max) &&
      has_min && min >= 0) {
    return;
  }
  snprintf(message, sizeof(message),
           "`%s` compares `%s` with `%s` as unsigned, so a negative value reads "
           "as a huge one",
           op, signed_type->name, unsigned_type->name);
  snprintf(help, sizeof(help),
           "cast one side so the comparison says what it means: (%s)<signed "
           "side> if it cannot be negative, (%s)<unsigned side> if the value "
           "fits",
           unsigned_type->name, signed_type->name);
  error_reporter_add_warning_with_suggestion(checker->error_reporter,
                                             ERROR_SEMANTIC, location, message, help);
  error_reporter_set_last_code(checker->error_reporter, "M0125");
}

static int type_checker_is_number_literal(const ASTNode *node);

void type_checker_warn_mixed_sign_arithmetic(TypeChecker *checker,
                                             SourceLocation location,
                                             const char *op, ASTNode *left,
                                             Type *left_type, ASTNode *right,
                                             Type *right_type) {
  int left_bits = 0;
  int left_signed = 0;
  int right_bits = 0;
  int right_signed = 0;
  int has_min = 0;
  int has_max = 0;
  long long min = 0;
  long long max = 0;
  char message[512];
  char help[512];
  const char *main_file =
      checker && checker->error_reporter ? checker->error_reporter->filename
                                         : NULL;
  if (!checker || !checker->error_reporter || g_sign_compare_quiet > 0 ||
      !op || !left || !right || !main_file || !location.filename ||
      strcmp(location.filename, main_file) != 0 ||
      type_checker_is_number_literal(left) ||
      type_checker_is_number_literal(right) ||
      !type_checker_integer_type_shape(left_type, &left_bits, &left_signed) ||
      !type_checker_integer_type_shape(right_type, &right_bits,
                                       &right_signed) ||
      left_bits != right_bits || left_signed == right_signed) {
    return;
  }
  ASTNode *signed_side = left_signed ? left : right;
  if (type_checker_expression_range(checker, signed_side, &has_min, &min,
                                    &has_max, &max) &&
      has_min && min >= 0) {
    return;
  }
  snprintf(message, sizeof(message),
           "`%s %s %s` computes in `%s`, the left operand's type, so "
           "swapping the operands changes the answer when the signed side is "
           "negative",
           left_type->name, op, right_type->name, left_type->name);
  snprintf(help, sizeof(help),
           "cast one side so both operands have one type, as in "
           "`(%s)<right side>`, or widen both to a larger signed type",
           left_type->name);
  error_reporter_add_warning_with_suggestion(checker->error_reporter,
                                             ERROR_SEMANTIC, location, message,
                                             help);
  error_reporter_set_last_code(checker->error_reporter, "M0139");
}

static int g_range_test_depth;

void type_checker_range_test_depth(int delta) {
  g_range_test_depth += delta;
}

static const char *type_checker_flip_compare(const char *op) {
  if (strcmp(op, "<") == 0)
    return ">";
  if (strcmp(op, "<=") == 0)
    return ">=";
  if (strcmp(op, ">") == 0)
    return "<";
  if (strcmp(op, ">=") == 0)
    return "<=";
  return op;
}

static int type_checker_is_number_literal(const ASTNode *node) {
  if (!node)
    return 0;
  if (node->type == AST_NUMBER_LITERAL)
    return 1;
  if (node->type == AST_UNARY_EXPRESSION && node->data) {
    const UnaryExpression *unary = (const UnaryExpression *)node->data;
    return unary->operator && strcmp(unary->operator, "-") == 0 &&
           unary->operand && unary->operand->type == AST_NUMBER_LITERAL;
  }
  return 0;
}

static int type_checker_constant_of(TypeChecker *checker, ASTNode *node,
                                    long long *value) {
  int has_min = 0;
  int has_max = 0;
  long long min = 0;
  long long max = 0;
  if (!node ||
      !type_checker_expression_range(checker, node, &has_min, &min, &has_max,
                                     &max) ||
      !has_min || !has_max || min != max) {
    return 0;
  }
  *value = min;
  return 1;
}

void type_checker_warn_decided_compare(TypeChecker *checker,
                                       SourceLocation location, const char *op,
                                       ASTNode *left, Type *left_type,
                                       ASTNode *right, Type *right_type) {
  char message[512];
  char help[512];
  int bits = 0;
  int is_signed = 0;
  long long constant = 0;
  long long other = 0;
  long long type_min = 0;
  long long type_max = 0;
  int has_type_max = 1;
  int decided = -1;
  ASTNode *typed_side = left;
  Type *typed_type = left_type;

  if (!checker || !checker->error_reporter || g_sign_compare_quiet > 0 ||
      !op || !left || !right || !left_type || !right_type) {
    return;
  }

  if (left->type == AST_IDENTIFIER && right->type == AST_IDENTIFIER &&
      left->data && right->data &&
      type_checker_integer_type_shape(left_type, &bits, &is_signed)) {
    const char *a = ((Identifier *)left->data)->name;
    const char *b = ((Identifier *)right->data)->name;
    if (a && b && strcmp(a, b) == 0) {
      int truth = strcmp(op, "==") == 0 || strcmp(op, "<=") == 0 ||
                  strcmp(op, ">=") == 0;
      snprintf(message, sizeof(message),
               "`%s %s %s` compares `%s` with itself, so it is always %s", a,
               op, a, a, truth ? "true" : "false");
      error_reporter_add_warning_with_suggestion(
          checker->error_reporter, ERROR_SEMANTIC, location, message,
          "one side was meant to be a different name");
      error_reporter_set_last_code(checker->error_reporter, "M0131");
      return;
    }
  }

  Type *constant_type = right_type;
  int constant_bits = 0;
  int constant_signed = 0;
  int right_literal = type_checker_is_number_literal(right);
  int left_literal = type_checker_is_number_literal(left);
  if (right_literal && !left_literal) {
    if (!type_checker_constant_of(checker, right, &constant))
      return;
  } else if (left_literal && !right_literal) {
    if (!type_checker_constant_of(checker, left, &constant))
      return;
    typed_side = right;
    typed_type = right_type;
    constant_type = left_type;
    op = type_checker_flip_compare(op);
  } else if (left_literal && right_literal) {
    return;
  } else if (type_checker_constant_of(checker, right, &constant)) {
    if (type_checker_constant_of(checker, left, &other))
      return;
  } else if (type_checker_constant_of(checker, left, &constant)) {
    typed_side = right;
    typed_type = right_type;
    constant_type = left_type;
    op = type_checker_flip_compare(op);
  } else {
    return;
  }
  if (!type_checker_integer_type_shape(typed_type, &bits, &is_signed) ||
      bits <= 0 || bits > 64) {
    return;
  }
  if (!type_checker_integer_type_shape(constant_type, &constant_bits,
                                       &constant_signed)) {
    return;
  }
  if (constant < 0 && (!is_signed || !constant_signed))
    return;
  int constant_is_literal = typed_side == left ? right_literal : left_literal;
  int unsigned_mix = is_signed != constant_signed &&
                     type_checker_compare_is_unsigned(left_type, right_type);
  if (is_signed) {
    if (bits == 64)
      return;
    type_max = (1LL << (bits - 1)) - 1;
    type_min = -type_max - 1;
  } else if (bits >= 63) {
    has_type_max = 0;
  } else {
    type_max = (1LL << bits) - 1;
  }
  if (unsigned_mix &&
      (!constant_is_literal || constant < type_min ||
       (has_type_max && constant > type_max))) {
    return;
  }

  if (strcmp(op, "<") == 0) {
    if (constant <= type_min)
      decided = 0;
    else if (has_type_max && constant > type_max)
      decided = 1;
  } else if (strcmp(op, "<=") == 0) {
    if (constant < type_min)
      decided = 0;
    else if (has_type_max && constant >= type_max)
      decided = 1;
  } else if (strcmp(op, ">") == 0) {
    if (has_type_max && constant >= type_max)
      decided = 0;
    else if (constant < type_min)
      decided = 1;
  } else if (strcmp(op, ">=") == 0) {
    if (constant <= type_min)
      decided = 1;
    else if (has_type_max && constant > type_max)
      decided = 0;
  } else if (strcmp(op, "==") == 0) {
    if (constant < type_min || (has_type_max && constant > type_max))
      decided = 0;
  } else if (strcmp(op, "!=") == 0) {
    if (constant < type_min || (has_type_max && constant > type_max))
      decided = 1;
  }
  if (decided < 0 || (decided == 1 && g_range_test_depth > 0))
    return;

  (void)typed_side;
  if (has_type_max) {
    snprintf(message, sizeof(message),
             "This comparison is always %s: a `%s` holds %lld to %lld, and it "
             "is tested `%s %lld`",
             decided ? "true" : "false", typed_type->name, type_min, type_max,
             op, constant);
  } else {
    snprintf(message, sizeof(message),
             "This comparison is always %s: a `%s` is never negative, and it "
             "is tested `%s %lld`",
             decided ? "true" : "false", typed_type->name, op, constant);
  }
  if (!is_signed && constant <= 0) {
    snprintf(help, sizeof(help),
             "a countdown that stops below zero needs a signed counter; an "
             "unsigned one wraps to its largest value");
  } else {
    snprintf(help, sizeof(help),
             "widen the variable's type or correct the constant");
  }
  error_reporter_add_warning_with_suggestion(checker->error_reporter,
                                             ERROR_SEMANTIC, location, message,
                                             help);
  error_reporter_set_last_code(checker->error_reporter, "M0132");
}

void type_checker_warn_recv_buffer_bounds(TypeChecker *checker,
                                                 CallExpression *call) {
  if (!checker || !checker->error_reporter || !call || !call->function_name) {
    return;
  }
  if (strcmp(call->function_name, "recv") != 0 || call->argument_count < 3) {
    return;
  }

  const char *buffer_name = type_checker_extract_identifier_name(call->arguments[1]);
  if (!buffer_name) {
    return;
  }

  TrackedBufferExtent *fact =
      type_checker_buffer_extent_find(checker, buffer_name);
  if (!fact || fact->byte_count < 0) {
    return;
  }

  long long recv_len = 0;
  if (!type_checker_eval_integer_constant(call->arguments[2], &recv_len)) {
    return;
  }

  char message[512];
  if (recv_len > fact->byte_count) {
    snprintf(message, sizeof(message),
             "recv length %lld exceeds tracked allocation %lld bytes for '%s'",
             recv_len, fact->byte_count, buffer_name);
    error_reporter_add_warning(checker->error_reporter, ERROR_SEMANTIC,
                               call->arguments[2]->location, message);
  }
}

int type_checker_ast_contains_value_scope(ASTNode *node) {
  if (!node) {
    return 0;
  }
  if (node->type == AST_VALUE_SCOPE) {
    return 1;
  }
  unsigned memo = ast_flow_memo(node);
  if (memo & AST_FLOW_VALUE_SCOPE_KNOWN) {
    return (memo & AST_FLOW_VALUE_SCOPE) != 0;
  }
  int holds = 0;
  for (size_t i = 0; i < node->child_count && !holds; i++) {
    holds = type_checker_ast_contains_value_scope(node->children[i]);
  }
  ast_flow_remember(node, AST_FLOW_VALUE_SCOPE_KNOWN, AST_FLOW_VALUE_SCOPE,
                    holds);
  return holds;
}

int type_checker_ast_contains_node_type(ASTNode *node,
                                               ASTNodeType target_type) {
  if (!node) {
    return 0;
  }
  if (target_type == AST_VALUE_SCOPE) {
    return type_checker_ast_contains_value_scope(node);
  }
  if (node->type == target_type) {
    return 1;
  }
  for (size_t i = 0; i < node->child_count; i++) {
    if (type_checker_ast_contains_node_type(node->children[i], target_type)) {
      return 1;
    }
  }
  return 0;
}

int type_checker_is_null_pointer_constant(ASTNode *expression) {
  long long value = 0;
  return type_checker_eval_integer_constant(expression, &value) && value == 0;
}

int type_checker_type_accepts_null_pointer(const Type *type) {
  if (!type) {
    return 0;
  }
  return type->kind == TYPE_POINTER || type->kind == TYPE_FUNCTION_POINTER ||
         type_is_element_ref(type);
}

int type_checker_takes_null(const Type *type, ASTNode *value) {
  if (!type_checker_type_accepts_null_pointer(type) ||
      !type_checker_is_null_pointer_constant(value)) {
    return 0;
  }
  if (type_is_element_ref(type) && value->type != AST_CAST_EXPRESSION) {
    ASTNode *zero = ast_create_number_literal(0, value->location, 10);
    ASTNode *cast = ast_create_cast_expression(type->name, zero, value->location);
    if (zero && cast) {
      value->type = cast->type;
      value->data = cast->data;
      value->children = cast->children;
      value->child_count = cast->child_count;
      value->child_capacity = cast->child_capacity;
      value->child_capacity_owner = cast->child_capacity_owner;
      value->resolved_type = (struct Type *)type;
    }
  }
  return 1;
}

static int statement_terminates(ASTNode *statement);

int type_checker_statement_guarantees_termination(ASTNode *statement) {
  if (!statement) {
    return 0;
  }
  unsigned memo = ast_flow_memo(statement);
  if (memo & AST_FLOW_TERMINATES_KNOWN) {
    return (memo & AST_FLOW_TERMINATES) != 0;
  }
  int holds = statement_terminates(statement);
  ast_flow_remember(statement, AST_FLOW_TERMINATES_KNOWN, AST_FLOW_TERMINATES,
                    holds);
  return holds;
}

static int statement_terminates(ASTNode *statement) {
  switch (statement->type) {
  case AST_RETURN_STATEMENT:
  case AST_BREAK_STATEMENT:
  case AST_CONTINUE_STATEMENT:
  case AST_YIELD_STATEMENT:
    return 1;
  case AST_QUIESCE_STATEMENT:
    return 0;
  case AST_FALLTHROUGH_STATEMENT:
    return 1;
  case AST_IF_STATEMENT: {
    IfStatement *if_stmt = (IfStatement *)statement->data;
    if (!if_stmt || !if_stmt->then_branch || !if_stmt->else_branch) {
      return 0;
    }
    if (!type_checker_statement_guarantees_termination(if_stmt->then_branch)) {
      return 0;
    }
    for (size_t i = 0; i < if_stmt->else_if_count; i++) {
      if (!if_stmt->else_ifs[i].body ||
          !type_checker_statement_guarantees_termination(
              if_stmt->else_ifs[i].body)) {
        return 0;
      }
    }
    return type_checker_statement_guarantees_termination(if_stmt->else_branch);
  }
  case AST_PROGRAM: {
    for (size_t i = 0; i < statement->child_count; i++) {
      if (type_checker_statement_guarantees_termination(
              statement->children[i])) {
        return 1;
      }
    }
    return 0;
  }
  default:
    return 0;
  }
}

void type_checker_warn_self_assignment(TypeChecker *checker, ASTNode *statement,
                                       Assignment *assignment) {
  char message[512];
  if (!checker || !checker->error_reporter || !assignment ||
      assignment->compound || !assignment->variable_name || !assignment->value ||
      assignment->value->type != AST_IDENTIFIER || !assignment->value->data) {
    return;
  }
  const char *read = ((Identifier *)assignment->value->data)->name;
  if (!read || strcmp(read, assignment->variable_name) != 0)
    return;
  snprintf(message, sizeof(message),
           "`%s = %s` assigns `%s` to itself and changes nothing", read, read,
           read);
  error_reporter_add_warning_with_suggestion(
      checker->error_reporter, ERROR_SEMANTIC, statement->location, message,
      "one side was meant to be a different name");
  error_reporter_set_last_code(checker->error_reporter, "M0133");
}

void type_checker_warn_integer_division(TypeChecker *checker, Type *target,
                                        ASTNode *value) {
  char message[512];
  char help[256];
  int bits = 0;
  int is_signed = 0;
  long long result = 0;
  if (!checker || !checker->error_reporter || !target || !value ||
      !type_checker_is_floating_type(target) ||
      value->type != AST_BINARY_EXPRESSION || !value->data) {
    return;
  }
  BinaryExpression *binary = (BinaryExpression *)value->data;
  if (!binary->operator || strcmp(binary->operator, "/") != 0 ||
      !binary->left || !binary->right) {
    return;
  }
  Type *left_type = type_checker_infer_type(checker, binary->left);
  Type *right_type = type_checker_infer_type(checker, binary->right);
  if (!type_checker_integer_type_shape(left_type, &bits, &is_signed) ||
      !type_checker_integer_type_shape(right_type, &bits, &is_signed)) {
    return;
  }
  if (type_checker_constant_of(checker, value, &result)) {
    snprintf(message, sizeof(message),
             "This divides two integers, so it gives %lld before the result "
             "becomes '%s'",
             result, target->name ? target->name : "a float");
  } else {
    snprintf(message, sizeof(message),
             "This divides two integers and drops the fraction before the "
             "result becomes '%s'",
             target->name ? target->name : "a float");
  }
  snprintf(help, sizeof(help),
           "make one side a float to keep the fraction: a literal as 1.0, a "
           "variable as (%s)x",
           target->name ? target->name : "float64");
  error_reporter_add_warning_with_suggestion(checker->error_reporter,
                                             ERROR_SEMANTIC, value->location,
                                             message, help);
  error_reporter_set_last_code(checker->error_reporter, "M0134");
}

static int type_checker_names_self_call(const ASTNode *node, const char *name) {
  if (!node || node->type != AST_FUNCTION_CALL || !node->data)
    return 0;
  const CallExpression *call = (const CallExpression *)node->data;
  return !call->object && call->function_name &&
         strcmp(call->function_name, name) == 0;
}

static int type_checker_always_calls(const ASTNode *node, const char *name) {
  if (!node)
    return 0;
  switch (node->type) {
  case AST_LAMBDA_EXPRESSION:
  case AST_CLOSURE_ADAPT_EXPRESSION:
  case AST_IF_STATEMENT:
  case AST_WHILE_STATEMENT:
  case AST_FOR_STATEMENT:
  case AST_SWITCH_STATEMENT:
  case AST_MATCH_STATEMENT:
  case AST_COMPTIME_FOR:
  case AST_VALUE_SCOPE:
  case AST_DEFER_STATEMENT:
  case AST_ERRDEFER_STATEMENT:
  case AST_FUNCTION_DECLARATION:
    return 0;
  case AST_BINARY_EXPRESSION: {
    const BinaryExpression *binary = (const BinaryExpression *)node->data;
    if (binary && binary->operator &&
        (strcmp(binary->operator, "&&") == 0 ||
         strcmp(binary->operator, "||") == 0 ||
         strcmp(binary->operator, "??") == 0)) {
      return type_checker_always_calls(binary->left, name);
    }
    break;
  }
  default:
    break;
  }
  if (type_checker_names_self_call(node, name))
    return 1;
  for (size_t i = 0; i < node->child_count; i++) {
    if (type_checker_always_calls(node->children[i], name))
      return 1;
  }
  return 0;
}

static int type_checker_calls_noreturn(TypeChecker *checker,
                                       const ASTNode *node);

static int type_checker_may_leave(TypeChecker *checker, const ASTNode *node);

static int may_leave_part(TypeChecker *checker, const ASTNode *node,
                          const ASTNode *part) {
  return !ast_has_child(node, part) && type_checker_may_leave(checker, part);
}

static int type_checker_may_leave(TypeChecker *checker, const ASTNode *node) {
  if (!node)
    return 0;
  switch (node->type) {
  case AST_RETURN_STATEMENT:
  case AST_BREAK_STATEMENT:
  case AST_YIELD_STATEMENT:
  case AST_INLINE_ASM:
  case AST_FUNC_PTR_CALL:
  case AST_SWITCH_STATEMENT:
  case AST_MATCH_STATEMENT:
  case AST_COMPTIME_FOR:
  case AST_VALUE_SCOPE:
    return 1;
  case AST_LAMBDA_EXPRESSION:
  case AST_CLOSURE_ADAPT_EXPRESSION:
  case AST_FUNCTION_DECLARATION:
    return 0;
  default:
    break;
  }
  if (node->type == AST_FUNCTION_CALL)
    return 1;
  for (size_t i = 0; i < node->child_count; i++) {
    if (type_checker_may_leave(checker, node->children[i]))
      return 1;
  }
  if (node->type == AST_IF_STATEMENT && node->data) {
    const IfStatement *s = (const IfStatement *)node->data;
    if (may_leave_part(checker, node, s->condition) ||
        may_leave_part(checker, node, s->then_branch) ||
        may_leave_part(checker, node, s->else_branch)) {
      return 1;
    }
    for (size_t i = 0; i < s->else_if_count; i++) {
      if (may_leave_part(checker, node, s->else_ifs[i].condition) ||
          may_leave_part(checker, node, s->else_ifs[i].body)) {
        return 1;
      }
    }
  } else if (node->type == AST_WHILE_STATEMENT && node->data) {
    const WhileStatement *s = (const WhileStatement *)node->data;
    return may_leave_part(checker, node, s->condition) ||
           may_leave_part(checker, node, s->body);
  } else if (node->type == AST_FOR_STATEMENT && node->data) {
    const ForStatement *s = (const ForStatement *)node->data;
    return may_leave_part(checker, node, s->initializer) ||
           may_leave_part(checker, node, s->condition) ||
           may_leave_part(checker, node, s->increment) ||
           may_leave_part(checker, node, s->body);
  }
  return 0;
}

static int type_checker_is_control_statement(const ASTNode *node) {
  switch (node->type) {
  case AST_IF_STATEMENT:
  case AST_WHILE_STATEMENT:
  case AST_FOR_STATEMENT:
  case AST_SWITCH_STATEMENT:
  case AST_MATCH_STATEMENT:
  case AST_COMPTIME_FOR:
  case AST_VALUE_SCOPE:
  case AST_PROGRAM:
  case AST_INLINE_ASM:
    return 1;
  default:
    return 0;
  }
}

static int type_checker_calls_noreturn(TypeChecker *checker,
                                       const ASTNode *node) {
  if (!node)
    return 0;
  if ((node->type == AST_FUNCTION_CALL) && node->data) {
    const CallExpression *call = (const CallExpression *)node->data;
    if (call->function_name) {
      Symbol *symbol =
          symbol_table_lookup(checker->symbol_table, call->function_name);
      if (!symbol || symbol->kind != SYMBOL_FUNCTION || symbol->is_noreturn) {
        return 1;
      }
      if (strcmp(call->function_name, "exit") == 0 ||
          strcmp(call->function_name, "abort") == 0 ||
          strcmp(call->function_name, "panic") == 0) {
        return 1;
      }
    }
  }
  for (size_t i = 0; i < node->child_count; i++) {
    if (type_checker_calls_noreturn(checker, node->children[i]))
      return 1;
  }
  return 0;
}

void type_checker_warn_unconditional_recursion(TypeChecker *checker,
                                               ASTNode *declaration,
                                               FunctionDeclaration *func) {
  char message[512];
  if (!checker || !checker->error_reporter || !declaration || !func ||
      !func->name || !func->body || func->is_generic_instance) {
    return;
  }
  ASTNode *body = func->body;
  ASTNode **statements = body->children;
  size_t count = body->child_count;
  if (body->type == AST_PROGRAM && body->data) {
    Program *program = (Program *)body->data;
    statements = program->declarations;
    count = program->declaration_count;
  }
  for (size_t i = 0; i < count; i++) {
    ASTNode *statement = statements[i];
    if (!statement || statement->type == AST_DEFER_STATEMENT ||
        statement->type == AST_ERRDEFER_STATEMENT) {
      continue;
    }
    if (type_checker_is_control_statement(statement)) {
      if (type_checker_may_leave(checker, statement))
        return;
      continue;
    }
    if (type_checker_always_calls(statement, func->name)) {
      snprintf(message, sizeof(message),
               "Every path through '%s' calls '%s' again before it returns, "
               "so the recursion never ends and the stack overflows",
               func->name, func->name);
      error_reporter_add_warning_with_suggestion(
          checker->error_reporter, ERROR_SEMANTIC, statement->location,
          message,
          "test for the base case first and return before the recursive "
          "call");
      error_reporter_set_last_code(checker->error_reporter, "M0135");
      return;
    }
    if (statement->type == AST_RETURN_STATEMENT ||
        statement->type == AST_BREAK_STATEMENT ||
        type_checker_calls_noreturn(checker, statement)) {
      return;
    }
  }
}

int type_checker_reject_known_zero_divisor(TypeChecker *checker,
                                           const char *op,
                                           BinaryExpression *binary,
                                           Type *right_type) {
  long long value = 1;
  char message[512];
  char help[256];
  if (!checker || !op || !binary || !binary->right ||
      (strcmp(op, "/") != 0 && strcmp(op, "%") != 0) ||
      binary->right->type != AST_IDENTIFIER || !binary->right->data ||
      !type_checker_is_integer_type(right_type) ||
      !type_checker_constant_of(checker, binary->right, &value) || value != 0) {
    return 1;
  }
  const char *name = ((Identifier *)binary->right->data)->name;
  snprintf(message, sizeof(message),
           "%s by `%s`, which holds 0 on every path to here; this traps the "
           "moment it executes",
           strcmp(op, "/") == 0 ? "Division" : "Modulo", name);
  snprintf(help, sizeof(help),
           "give `%s` its value before this line, or test `%s != 0` first",
           name, name);
  if (!checker->error_reporter)
    return 1;
  SourceLocation none = {0};
  return !type_checker_report_memory(checker, 1, "M0116",
                                     binary->right->location, "always 0 here",
                                     none, NULL, help, message);
}

static ASTNode **type_checker_block_statements(ASTNode *block, size_t *count) {
  *count = 0;
  if (!block)
    return NULL;
  if (block->type == AST_PROGRAM && block->data) {
    Program *program = (Program *)block->data;
    *count = program->declaration_count;
    return program->declarations;
  }
  *count = block->child_count;
  return block->children;
}

static int type_checker_param_index(FunctionDeclaration *func,
                                    const ASTNode *node) {
  if (!node || node->type != AST_IDENTIFIER || !node->data)
    return -1;
  const char *name = ((const Identifier *)node->data)->name;
  for (size_t i = 0; name && i < func->parameter_count; i++) {
    if (func->parameter_names[i] && strcmp(func->parameter_names[i], name) == 0)
      return (int)i;
  }
  return -1;
}

static int type_checker_writes_name(const ASTNode *node, const char *name);

static int writes_name_part(const ASTNode *node, const ASTNode *part,
                            const char *name) {
  return !ast_has_child(node, part) && type_checker_writes_name(part, name);
}

static int type_checker_writes_name(const ASTNode *node, const char *name) {
  if (!node)
    return 0;
  if (node->type == AST_ASSIGNMENT && node->data) {
    const Assignment *assignment = (const Assignment *)node->data;
    if (assignment->variable_name &&
        strcmp(assignment->variable_name, name) == 0) {
      return 1;
    }
  }
  if (node->type == AST_VAR_DECLARATION && node->data) {
    const VarDeclaration *decl = (const VarDeclaration *)node->data;
    if (decl->name && strcmp(decl->name, name) == 0)
      return 1;
  }
  if (node->type == AST_UNARY_EXPRESSION && node->data) {
    const UnaryExpression *unary = (const UnaryExpression *)node->data;
    if (unary->operator && strcmp(unary->operator, "&") == 0)
      return 1;
  }
  for (size_t i = 0; i < node->child_count; i++) {
    if (type_checker_writes_name(node->children[i], name))
      return 1;
  }
  if (node->type == AST_IF_STATEMENT && node->data) {
    const IfStatement *s = (const IfStatement *)node->data;
    if (writes_name_part(node, s->then_branch, name) ||
        writes_name_part(node, s->else_branch, name))
      return 1;
    for (size_t i = 0; i < s->else_if_count; i++) {
      if (writes_name_part(node, s->else_ifs[i].body, name))
        return 1;
    }
  } else if (node->type == AST_WHILE_STATEMENT && node->data) {
    const WhileStatement *s = (const WhileStatement *)node->data;
    return writes_name_part(node, s->body, name);
  } else if (node->type == AST_FOR_STATEMENT && node->data) {
    const ForStatement *s = (const ForStatement *)node->data;
    return writes_name_part(node, s->initializer, name) ||
           writes_name_part(node, s->increment, name) ||
           writes_name_part(node, s->body, name);
  }
  return 0;
}

static const ASTNode *type_checker_always_indexes(const ASTNode *node,
                                                  FunctionDeclaration *func,
                                                  const char *counter,
                                                  int *array_param) {
  if (!node)
    return NULL;
  switch (node->type) {
  case AST_LAMBDA_EXPRESSION:
  case AST_CLOSURE_ADAPT_EXPRESSION:
  case AST_IF_STATEMENT:
  case AST_WHILE_STATEMENT:
  case AST_FOR_STATEMENT:
  case AST_SWITCH_STATEMENT:
  case AST_MATCH_STATEMENT:
  case AST_COMPTIME_FOR:
  case AST_VALUE_SCOPE:
  case AST_DEFER_STATEMENT:
  case AST_ERRDEFER_STATEMENT:
    return NULL;
  case AST_BINARY_EXPRESSION: {
    const BinaryExpression *binary = (const BinaryExpression *)node->data;
    if (binary && binary->operator &&
        (strcmp(binary->operator, "&&") == 0 ||
         strcmp(binary->operator, "||") == 0 ||
         strcmp(binary->operator, "??") == 0)) {
      return type_checker_always_indexes(binary->left, func, counter,
                                         array_param);
    }
    break;
  }
  case AST_INDEX_EXPRESSION: {
    const ArrayIndexExpression *index =
        (const ArrayIndexExpression *)node->data;
    if (index && index->index && index->index->type == AST_IDENTIFIER &&
        index->index->data &&
        strcmp(((const Identifier *)index->index->data)->name, counter) == 0) {
      int param = type_checker_param_index(func, index->array);
      if (param >= 0) {
        *array_param = param;
        return node;
      }
    }
    break;
  }
  default:
    break;
  }
  for (size_t i = 0; i < node->child_count; i++) {
    const ASTNode *found =
        type_checker_always_indexes(node->children[i], func, counter,
                                    array_param);
    if (found)
      return found;
  }
  return NULL;
}

static FunctionDeclaration *type_checker_find_function(TypeChecker *checker,
                                                       const char *name) {
  size_t count = 0;
  ASTNode **declarations =
      type_checker_block_statements(checker->module_program, &count);
  for (size_t i = 0; i < count; i++) {
    ASTNode *declaration = declarations[i];
    if (declaration && declaration->type == AST_FUNCTION_DECLARATION &&
        declaration->data) {
      FunctionDeclaration *func = (FunctionDeclaration *)declaration->data;
      if (func->name && strcmp(func->name, name) == 0)
        return func;
    }
  }
  return NULL;
}

void type_checker_check_call_loop_bounds(TypeChecker *checker,
                                         CallExpression *call,
                                         Symbol *func_symbol,
                                         SourceLocation call_location) {
  char message[512];
  char note[256];
  char suggestion[256];
  int has_array = 0;
  if (!checker || !checker->error_reporter || !call || !func_symbol ||
      call->object || !call->function_name ||
      func_symbol->kind != SYMBOL_FUNCTION ||
      func_symbol->data.function.parameter_count != call->argument_count) {
    return;
  }
  Type **types = func_symbol->data.function.parameter_types;
  for (size_t i = 0; types && i < call->argument_count; i++) {
    if (types[i] && types[i]->kind == TYPE_ARRAY && types[i]->array_size > 0)
      has_array = 1;
  }
  if (!has_array)
    return;
  FunctionDeclaration *func =
      type_checker_find_function(checker, call->function_name);
  if (!func || !func->body || func->parameter_count != call->argument_count)
    return;

  size_t count = 0;
  ASTNode **statements = type_checker_block_statements(func->body, &count);
  for (size_t s = 0; s < count; s++) {
    ASTNode *statement = statements[s];
    if (!statement)
      continue;
    if (statement->type != AST_FOR_STATEMENT || !statement->data ||
        !((ForStatement *)statement->data)->is_range) {
      if (statement->type == AST_RETURN_STATEMENT ||
          type_checker_may_leave(checker, statement)) {
        return;
      }
      continue;
    }
    ForStatement *loop = (ForStatement *)statement->data;
    if (!loop->initializer || loop->initializer->type != AST_VAR_DECLARATION ||
        !loop->condition || loop->condition->type != AST_BINARY_EXPRESSION) {
      return;
    }
    VarDeclaration *counter = (VarDeclaration *)loop->initializer->data;
    BinaryExpression *test = (BinaryExpression *)loop->condition->data;
    long long start = 0;
    if (!counter || !counter->name || !counter->initializer ||
        counter->initializer->type != AST_NUMBER_LITERAL ||
        ((NumberLiteral *)counter->initializer->data)->is_float || !test) {
      return;
    }
    start = ((NumberLiteral *)counter->initializer->data)->int_value;
    int bound_param = type_checker_param_index(func, test->right);
    if (bound_param < 0)
      return;
    size_t body_count = 0;
    ASTNode **body = type_checker_block_statements(loop->body, &body_count);
    const ASTNode *access = NULL;
    int array_param = -1;
    for (size_t b = 0; b < body_count && !access; b++) {
      ASTNode *inner = body[b];
      if (!inner)
        continue;
      if (type_checker_is_control_statement(inner)) {
        if (type_checker_may_leave(checker, inner) ||
            type_checker_ast_contains_node_type(inner,
                                                AST_CONTINUE_STATEMENT)) {
          return;
        }
        continue;
      }
      access = type_checker_always_indexes(inner, func, counter->name,
                                           &array_param);
      if (!access && (inner->type == AST_RETURN_STATEMENT ||
                      inner->type == AST_CONTINUE_STATEMENT ||
                      type_checker_may_leave(checker, inner))) {
        return;
      }
    }
    if (!access || array_param < 0 || !types[array_param] ||
        types[array_param]->kind != TYPE_ARRAY) {
      return;
    }
    const char *bound_name = func->parameter_names[bound_param];
    const char *array_name = func->parameter_names[array_param];
    for (size_t p = 0; p < s; p++) {
      if (type_checker_writes_name(statements[p], bound_name))
        return;
    }
    if (type_checker_writes_name(loop->body, bound_name) ||
        type_checker_writes_name(loop->body, counter->name)) {
      return;
    }
    long long size = (long long)types[array_param]->array_size;
    int has_min = 0;
    int has_max = 0;
    long long min = 0;
    long long max = 0;
    if (!type_checker_expression_range(checker,
                                       call->arguments[bound_param], &has_min,
                                       &min, &has_max, &max) ||
        !has_min) {
      return;
    }
    long long last = test->operator && strcmp(test->operator, "<=") == 0
                         ? min
                         : min - 1;
    if (start < 0 || start > size || last < size)
      return;
    snprintf(message, sizeof(message),
             "This call passes %s = %lld, so '%s' runs '%s' up to %lld and "
             "indexes '%s' at %lld, but '%s' holds %lld element%s",
             bound_name, min, func->name, counter->name, last, array_name,
             size, array_name, size, size == 1 ? "" : "s");
    snprintf(note, sizeof(note), "'%s[%s]' is read or written here",
             array_name, counter->name);
    snprintf(suggestion, sizeof(suggestion),
             "pass at most %lld for '%s', or give '%s' room for %lld elements",
             test->operator && strcmp(test->operator, "<=") == 0 ? size - 1
                                                                  : size,
             bound_name, array_name, last + 1);
    type_checker_report_memory(checker, 1, "M0117",
                               call->arguments[bound_param]->location,
                               "past the end", access->location, note,
                               suggestion, message);
    (void)call_location;
    return;
  }
}
