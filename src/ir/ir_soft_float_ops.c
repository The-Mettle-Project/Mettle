#include "ir_soft_float_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SF_MAX_ARGS 256

static void sf_scrub_operand(IROperand *op) {
  if (op->kind != IR_OPERAND_FLOAT) {
    op->float_bits = 0;
  }
}

static int sf_operand_clean(const IROperand *op) {
  return op->kind != IR_OPERAND_FLOAT;
}

int sf_emit(SfFunc *f, const IRInstruction *in) {
  IRInstruction *slot;
  size_t k;
  int clean;
  if (!ir_function_append_instruction(f->fn, in)) {
    return sf_fail(f, "out of memory");
  }
  slot = &f->fn->instructions[f->fn->instruction_count - 1];
  if (slot->op != IR_OP_CALL_INDIRECT) {
    slot->float_bits = 0;
  }
  slot->value_type = (MtlcType *)sf_soften_type(f->pass, slot->value_type);
  sf_scrub_operand(&slot->dest);
  sf_scrub_operand(&slot->lhs);
  sf_scrub_operand(&slot->rhs);
  clean = !slot->is_float && sf_operand_clean(&slot->dest) &&
          sf_operand_clean(&slot->lhs) && sf_operand_clean(&slot->rhs);
  for (k = 0; k < slot->argument_count; k++) {
    sf_scrub_operand(&slot->arguments[k]);
    clean = clean && sf_operand_clean(&slot->arguments[k]);
    if (slot->argument_types) {
      slot->argument_types[k] =
          (MtlcType *)sf_soften_type(f->pass, slot->argument_types[k]);
    }
  }
  if (!clean) {
    return sf_fail(f, "%s on floating point has no software lowering",
                   ir_opcode_name(in->op));
  }
  return 1;
}

static IROperand sf_new_temp(SfFunc *f) {
  char name[32];
  snprintf(name, sizeof(name), ".sf%u", f->next_temp++);
  return ir_operand_temp(name);
}

static IRInstruction sf_blank(const IRInstruction *at, IROpcode op) {
  IRInstruction n;
  memset(&n, 0, sizeof(n));
  n.op = op;
  n.location = at->location;
  return n;
}

static int sf_emit_call(SfFunc *f, const IRInstruction *at, const char *name,
                        const IROperand *dest, IROperand *args, size_t count,
                        int result_bits) {
  IRInstruction n = sf_blank(at, IR_OP_CALL);
  n.text = (char *)name;
  n.dest = *dest;
  n.arguments = args;
  n.argument_count = count;
  n.value_type = (MtlcType *)sf_carrier_type(f->pass, result_bits);
  return sf_emit(f, &n);
}

static int sf_emit_binary(SfFunc *f, const IRInstruction *at, const char *op,
                          const IROperand *dest, const IROperand *a,
                          const IROperand *b) {
  IRInstruction n = sf_blank(at, IR_OP_BINARY);
  n.text = (char *)op;
  n.dest = *dest;
  n.lhs = *a;
  n.rhs = *b;
  return sf_emit(f, &n);
}

static int sf_emit_assign(SfFunc *f, const IRInstruction *at,
                          const IROperand *dest, const IROperand *value) {
  IRInstruction n = sf_blank(at, IR_OP_ASSIGN);
  n.dest = *dest;
  n.lhs = *value;
  return sf_emit(f, &n);
}

static int sf_emit_cast(SfFunc *f, const IRInstruction *at, const char *type,
                        const IROperand *dest, const IROperand *value) {
  IRInstruction n = sf_blank(at, IR_OP_CAST);
  n.text = (char *)type;
  n.dest = *dest;
  n.lhs = *value;
  n.value_type = ir_program_lookup_type(f->pass->program, type);
  if (!n.value_type) {
    return sf_fail(f, "the program has no type named '%s'", type);
  }
  return sf_emit(f, &n);
}

static int sf_call1(SfFunc *f, const IRInstruction *at, const char *name,
                    const IROperand *dest, const IROperand *value,
                    int result_bits) {
  IROperand args[1];
  args[0] = *value;
  return sf_emit_call(f, at, name, dest, args, 1, result_bits);
}

static int sf_convert(SfFunc *f, const IRInstruction *at, const char *name,
                      int result_bits, IROperand *value) {
  IROperand temp = sf_new_temp(f);
  if (!sf_call1(f, at, name, &temp, value, result_bits)) {
    return 0;
  }
  *value = temp;
  return 1;
}

static int sf_hard(const SfFunc *f, int bits) {
  return (bits == 32 && (f->pass->widths & IR_SOFT_FLOAT_HARD32) != 0) ||
         (bits == 64 && (f->pass->widths & IR_SOFT_FLOAT_HARD64) != 0);
}

static const char *const sf_hard_names[][3] = {
    {"add", "__mettle_rvf_add", "__mettle_rvd_add"},
    {"sub", "__mettle_rvf_sub", "__mettle_rvd_sub"},
    {"mul", "__mettle_rvf_mul", "__mettle_rvd_mul"},
    {"div", "__mettle_rvf_div", "__mettle_rvd_div"},
    {"sqrt", "__mettle_rvf_sqrt", "__mettle_rvd_sqrt"},
    {"neg", "__mettle_rvf_neg", "__mettle_rvd_neg"},
    {"lt", "__mettle_rvf_lt", "__mettle_rvd_lt"},
    {"le", "__mettle_rvf_le", "__mettle_rvd_le"},
    {"eq", "__mettle_rvf_eq", "__mettle_rvd_eq"},
    {"from_i32", "__mettle_rvf_from_i32", "__mettle_rvd_from_i32"},
    {"from_u32", "__mettle_rvf_from_u32", "__mettle_rvd_from_u32"},
    {"from_i64", "__mettle_rvf_from_i64", "__mettle_rvd_from_i64"},
    {"from_u64", "__mettle_rvf_from_u64", "__mettle_rvd_from_u64"},
    {"to_i64", "__mettle_rvf_to_i64", "__mettle_rvd_to_i64"},
    {"to_u64", "__mettle_rvf_to_u64", "__mettle_rvd_to_u64"},
};

static const char *sf_hard_name(int bits, const char *op) {
  size_t i;
  for (i = 0; i < sizeof(sf_hard_names) / sizeof(sf_hard_names[0]); i++) {
    if (strcmp(sf_hard_names[i][0], op) == 0) {
      return sf_hard_names[i][bits == 32 ? 1 : 2];
    }
  }
  return NULL;
}

static const char *sf_width_routine(const SfFunc *f, int bits) {
  if (f->pass->widths & IR_SOFT_FLOAT_HARD64) {
    return bits == 32 ? "__mettle_rvd_to_f32" : "__mettle_rvd_from_f32";
  }
  return bits == 32 ? "__mettle_f32_from_f64" : "__mettle_f64_from_f32";
}

static const char *sf_from_i64_routine(const SfFunc *f, int bits) {
  if (bits == 64 && sf_hard(f, 64) &&
      !(f->pass->widths & IR_SOFT_FLOAT_SOFT_WIDE)) {
    return "__mettle_rvd_from_i64";
  }
  return bits == 32 ? "__mettle_f32_from_i64" : "__mettle_f64_from_i64";
}

static int sf_carry(SfFunc *f, const IRInstruction *at, const IROperand *op,
                    int bits, IROperand *out) {
  int have;
  *out = *op;
  if (op->kind == IR_OPERAND_FLOAT) {
    *out = ir_operand_int(sf_const_bits(op->float_value, bits));
    return 1;
  }
  if (op->kind == IR_OPERAND_INT) {
    *out = ir_operand_int(sf_const_bits((double)op->int_value, bits));
    return 1;
  }
  if (op->kind != IR_OPERAND_TEMP && op->kind != IR_OPERAND_SYMBOL) {
    return 1;
  }
  have = sf_operand_bits(f, op);
  out->float_bits = 0;
  if (have == bits) {
    return 1;
  }
  if (have == 0) {
    return sf_convert(f, at, sf_from_i64_routine(f, bits), bits, out);
  }
  return sf_convert(f, at, sf_width_routine(f, bits), bits, out);
}

static int sf_carry_into(SfFunc *f, const IRInstruction *at,
                         const IROperand *op, int bits,
                         const IROperand *dest) {
  int have = sf_operand_bits(f, op);
  IROperand value = *op;
  int is_value = op->kind == IR_OPERAND_TEMP || op->kind == IR_OPERAND_SYMBOL;
  if (!is_value || have == bits) {
    return sf_carry(f, at, op, bits, &value) &&
           sf_emit_assign(f, at, dest, &value);
  }
  value.float_bits = 0;
  if (have == 0) {
    return sf_call1(f, at, sf_from_i64_routine(f, bits), dest, &value, bits);
  }
  return sf_call1(f, at, sf_width_routine(f, bits), dest, &value, bits);
}

static int sf_bits_only(SfFunc *f, const IROperand *op, IROperand *out) {
  *out = *op;
  if (op->kind == IR_OPERAND_FLOAT) {
    *out = ir_operand_int(
        sf_const_bits(op->float_value, sf_operand_bits(f, op)));
  }
  out->float_bits = 0;
  return 1;
}

static long long sf_sign_mask(int bits) {
  return bits == 32 ? -2147483648LL : (long long)(1ULL << 63);
}

static int sf_negate(SfFunc *f, const IRInstruction *at, int bits,
                     IROperand *value) {
  IROperand mask = ir_operand_int(sf_sign_mask(bits));
  IROperand temp;
  if (value->kind == IR_OPERAND_INT) {
    value->int_value ^= mask.int_value;
    return 1;
  }
  temp = sf_new_temp(f);
  if (!sf_emit_binary(f, at, "^", &temp, value, &mask)) {
    return 0;
  }
  *value = temp;
  return 1;
}

static int sf_hard_wide(const SfFunc *f, int bits) {
  return sf_hard(f, bits) && !(f->pass->widths & IR_SOFT_FLOAT_WORD32);
}

static const char *sf_hard_routine(int bits, char op) {
  switch (op) {
  case '*':
    return sf_hard_name(bits, "mul");
  case '/':
    return sf_hard_name(bits, "div");
  case '-':
    return sf_hard_name(bits, "sub");
  default:
    return sf_hard_name(bits, "add");
  }
}

static const char *sf_arith_routine(int bits, char op) {
  switch (op) {
  case '*':
    return bits == 32 ? "__mettle_f32_mul" : "__mettle_f64_mul";
  case '/':
    return bits == 32 ? "__mettle_f32_div" : "__mettle_f64_div";
  default:
    return bits == 32 ? "__mettle_f32_add" : "__mettle_f64_add";
  }
}

static int sf_arithmetic(SfFunc *f, const IRInstruction *in) {
  int bits = in->float_bits == 32 ? 32 : 64;
  IROperand args[2];
  if (!sf_carry(f, in, &in->lhs, bits, &args[0]) ||
      !sf_carry(f, in, &in->rhs, bits, &args[1])) {
    return 0;
  }
  if (sf_hard(f, bits)) {
    return sf_emit_call(f, in, sf_hard_routine(bits, in->text[0]), &in->dest,
                        args, 2, bits);
  }
  if (in->text[0] == '-' && !sf_negate(f, in, bits, &args[1])) {
    return 0;
  }
  return sf_emit_call(f, in, sf_arith_routine(bits, in->text[0]), &in->dest,
                      args, 2, bits);
}

static int sf_compare_width(const SfFunc *f, const IRInstruction *in) {
  int bits = sf_operand_bits(f, &in->lhs);
  if (!bits) {
    bits = sf_operand_bits(f, &in->rhs);
  }
  return bits ? bits : 64;
}

static const char *sf_compare_test(const char *op, int *swap) {
  *swap = op[0] == '>';
  if (op[0] == '<' || op[0] == '>') {
    return op[1] == '=' ? "<=" : "<";
  }
  return op[0] == '=' ? "==" : "!=";
}

static int sf_is_compare(const char *op) {
  return strcmp(op, "<") == 0 || strcmp(op, "<=") == 0 ||
         strcmp(op, ">") == 0 || strcmp(op, ">=") == 0 ||
         strcmp(op, "==") == 0 || strcmp(op, "!=") == 0;
}

static unsigned long long sf_infinity(int bits) {
  return bits == 32 ? 0x7F800000ULL : 0x7FF0000000000000ULL;
}

static unsigned long long sf_sign_bit(int bits) {
  return bits == 32 ? 0x80000000ULL : 0x8000000000000000ULL;
}

static IROperand sf_pattern(unsigned long long pattern, int bits) {
  return ir_operand_int(bits == 32 ? (long long)(int32_t)(uint32_t)pattern
                                   : (long long)pattern);
}

static int sf_test_zero(SfFunc *f, const IRInstruction *in, const char *op,
                        int bits, const IROperand *value) {
  IROperand mask = sf_pattern(sf_sign_bit(bits) - 1, bits);
  IROperand zero = ir_operand_int(0);
  IROperand magnitude = sf_new_temp(f);
  return sf_emit_binary(f, in, "&", &magnitude, value, &mask) &&
         sf_emit_binary(f, in, op, &in->dest, &magnitude, &zero);
}

static int sf_test_range(SfFunc *f, const IRInstruction *in, int bits,
                         const IROperand *value, unsigned long long first,
                         unsigned long long last) {
  IRInstruction test = sf_blank(in, IR_OP_BINARY);
  IROperand low = sf_pattern(first, bits);
  IROperand offset = sf_new_temp(f);
  IROperand narrow = offset;
  IROperand span;
  if (first > last) {
    span = ir_operand_int(0);
    return sf_emit_assign(f, in, &in->dest, &span);
  }
  span = ir_operand_int((long long)(last - first + 1));
  if (!sf_emit_binary(f, in, "-", &offset, value, &low)) {
    return 0;
  }
  if (bits == 32) {
    narrow = sf_new_temp(f);
    if (!sf_emit_cast(f, in, "uint32", &narrow, &offset)) {
      return 0;
    }
  }
  test.text = (char *)"<";
  test.dest = in->dest;
  test.lhs = narrow;
  test.rhs = span;
  test.is_unsigned = 1;
  return sf_emit(f, &test);
}

static const char *sf_mirror(const char *op) {
  if (op[0] == '<') {
    return op[1] ? ">=" : ">";
  }
  if (op[0] == '>') {
    return op[1] ? "<=" : "<";
  }
  return op;
}

static int sf_never_integral(double value, int bits) {
  double rounded = bits == 32 ? (double)(float)value : value;
  return rounded == rounded && rounded - rounded == 0.0 &&
         rounded != (double)(long long)rounded && rounded > -9.0e18 &&
         rounded < 9.0e18;
}

static int sf_compare_constant(SfFunc *f, const IRInstruction *in, int bits,
                               int *done) {
  int left = in->lhs.kind == IR_OPERAND_FLOAT;
  const IROperand *constant = left ? &in->lhs : &in->rhs;
  const IROperand *variable = left ? &in->rhs : &in->lhs;
  const char *op = left ? sf_mirror(in->text) : in->text;
  unsigned long long sign = sf_sign_bit(bits);
  unsigned long long inf = sf_infinity(bits);
  unsigned long long c;
  IROperand value;
  IROperand pattern;
  *done = 0;
  if (constant->kind == IR_OPERAND_FLOAT &&
      (variable->kind == IR_OPERAND_TEMP ||
       variable->kind == IR_OPERAND_SYMBOL) &&
      sf_operand_bits(f, variable) == 0 && (op[0] == '=' || op[0] == '!') &&
      sf_never_integral(constant->float_value, bits)) {
    IROperand answer = ir_operand_int(op[0] == '!');
    *done = 1;
    return sf_emit_assign(f, in, &in->dest, &answer);
  }
  if (constant->kind != IR_OPERAND_FLOAT ||
      (variable->kind != IR_OPERAND_TEMP &&
       variable->kind != IR_OPERAND_SYMBOL) ||
      constant->float_value != constant->float_value ||
      sf_operand_bits(f, variable) != bits) {
    return 1;
  }
  c = (unsigned long long)sf_const_bits(constant->float_value, bits) &
      (sign | (sign - 1));
  sf_bits_only(f, variable, &value);
  pattern = sf_pattern(c, bits);
  *done = 1;
  if ((c & (sign - 1)) == 0 && (op[0] == '=' || op[0] == '!')) {
    return sf_test_zero(f, in, op, bits, &value);
  }
  if (op[0] == '=' || op[0] == '!') {
    return sf_emit_binary(f, in, op, &in->dest, &value, &pattern);
  }
  if ((c & (sign - 1)) == 0) {
    c = op[0] == '>' ? 0 : sign;
    if (!op[1]) {
      return sf_test_range(f, in, bits, &value, c + 1, c + inf);
    }
  } else if ((c < sign) == (op[0] == '>')) {
    unsigned long long end = (c & sign) | inf;
    return sf_test_range(f, in, bits, &value, c + (op[1] ? 0 : 1), end);
  }
  *done = 0;
  return 1;
}

static int sf_hard_compare(SfFunc *f, const IRInstruction *in, int bits,
                           const char *test, IROperand *args) {
  IROperand zero = ir_operand_int(0);
  IROperand equal;
  const char *eq = sf_hard_name(bits, "eq");
  if (test[0] == '<') {
    return sf_emit_call(f, in, sf_hard_name(bits, test[1] ? "le" : "lt"),
                        &in->dest, args, 2, 32);
  }
  if (test[0] == '=') {
    return sf_emit_call(f, in, eq, &in->dest, args, 2, 32);
  }
  equal = sf_new_temp(f);
  return sf_emit_call(f, in, eq, &equal, args, 2, 32) &&
         sf_emit_binary(f, in, "==", &in->dest, &equal, &zero);
}

static const char *sf_compare_routine(const SfFunc *f, int bits,
                                      const char *test) {
  if ((f->pass->widths & IR_SOFT_FLOAT_FENV) && test[0] == '<') {
    return bits == 32 ? "__mettle_f32_cmps" : "__mettle_f64_cmps";
  }
  return bits == 32 ? "__mettle_f32_cmp" : "__mettle_f64_cmp";
}

static int sf_compare(SfFunc *f, const IRInstruction *in) {
  int bits = sf_compare_width(f, in);
  int swap = 0;
  int done = 0;
  const char *test = sf_compare_test(in->text, &swap);
  IROperand zero = ir_operand_int(0);
  IROperand order = sf_new_temp(f);
  IROperand a;
  IROperand b;
  IROperand args[2];
  if (!sf_hard(f, bits) && !(f->pass->widths & IR_SOFT_FLOAT_FENV) &&
      !sf_compare_constant(f, in, bits, &done)) {
    return 0;
  }
  if (done) {
    return 1;
  }
  if (!sf_carry(f, in, &in->lhs, bits, &a) ||
      !sf_carry(f, in, &in->rhs, bits, &b)) {
    return 0;
  }
  args[0] = swap ? b : a;
  args[1] = swap ? a : b;
  if (sf_hard(f, bits)) {
    return sf_hard_compare(f, in, bits, test, args);
  }
  return sf_emit_call(f, in, sf_compare_routine(f, bits, test), &order, args,
                      2, 32) &&
         sf_emit_binary(f, in, test, &in->dest, &order, &zero);
}

static int sf_moves_bits(IROpcode op) {
  switch (op) {
  case IR_OP_ASSIGN:
  case IR_OP_RETURN:
  case IR_OP_CALL:
  case IR_OP_CALL_INDIRECT:
  case IR_OP_SELECT:
  case IR_OP_DECLARE_LOCAL:
  case IR_OP_ADDRESS_OF:
  case IR_OP_INLINE_ASM:
  case IR_OP_ASM_RESULT:
  case IR_OP_MEMCPY_INLINE:
  case IR_OP_PREFETCH:
  case IR_OP_SAFETY_CHECK:
  case IR_OP_NEW:
    return 1;
  default:
    return 0;
  }
}

static int sf_passes_through(const SfFunc *f, const IRInstruction *in) {
  size_t k;
  int floats = sf_operand_bits(f, &in->lhs) || sf_operand_bits(f, &in->rhs);
  if (sf_moves_bits(in->op)) {
    return 1;
  }
  if (in->is_float) {
    return 0;
  }
  if (in->op == IR_OP_LOAD || in->op == IR_OP_STORE ||
      in->op == IR_OP_CAST || in->op == IR_OP_BRANCH_ZERO) {
    return 1;
  }
  for (k = 0; k < in->argument_count; k++) {
    floats = floats || sf_operand_bits(f, &in->arguments[k]);
  }
  return !floats;
}

static int sf_plain(SfFunc *f, const IRInstruction *in) {
  IRInstruction n = *in;
  IROperand args[SF_MAX_ARGS];
  size_t k;
  if (!sf_passes_through(f, in)) {
    return sf_fail(f, "floating-point %s%s%s has no software lowering",
                   ir_opcode_name(in->op), in->text ? " " : "",
                   in->text ? in->text : "");
  }
  if (in->argument_count > SF_MAX_ARGS) {
    return sf_emit(f, in);
  }
  n.is_float = 0;
  sf_bits_only(f, &in->lhs, &n.lhs);
  sf_bits_only(f, &in->rhs, &n.rhs);
  for (k = 0; k < in->argument_count; k++) {
    sf_bits_only(f, &in->arguments[k], &args[k]);
  }
  n.arguments = in->argument_count ? args : NULL;
  return sf_emit(f, &n);
}

static int sf_binary(SfFunc *f, const IRInstruction *in) {
  if (!in->is_float) {
    return sf_plain(f, in);
  }
  if (!in->text) {
    return sf_fail(f, "a floating-point operation has no operator");
  }
  if (in->text[0] && !in->text[1] && strchr("+-*/", in->text[0])) {
    return sf_arithmetic(f, in);
  }
  if (sf_is_compare(in->text)) {
    return sf_compare(f, in);
  }
  return sf_fail(f, "floating-point '%s' has no software lowering", in->text);
}

static int sf_unary_bits(SfFunc *f, const IRInstruction *in) {
  int bits = in->text[1] == '3' ? 32 : 64;
  IROperand value;
  if (!sf_carry(f, in, &in->lhs, bits, &value)) {
    return 0;
  }
  if (bits == 32) {
    return sf_emit_cast(f, in, "uint32", &in->dest, &value);
  }
  return sf_emit_assign(f, in, &in->dest, &value);
}

static int sf_fma(SfFunc *f, const IRInstruction *in, int bits) {
  IROperand args[3];
  unsigned fused = bits == 32 ? IR_SOFT_FLOAT_FUSED32 : IR_SOFT_FLOAT_FUSED64;
  const char *hard = bits == 32 ? "__mettle_rvf_fma" : "__mettle_rvd_fma";
  const char *soft = bits == 32 ? "__mettle_f32_fma" : "__mettle_f64_fma";
  if (in->argument_count != 1) {
    return sf_fail(f, "fma has no addend");
  }
  if (!sf_carry(f, in, &in->lhs, bits, &args[0]) ||
      !sf_carry(f, in, &in->rhs, bits, &args[1]) ||
      !sf_carry(f, in, &in->arguments[0], bits, &args[2])) {
    return 0;
  }
  return sf_emit_call(f, in, (f->pass->widths & fused) ? hard : soft, &in->dest,
                      args, 3, bits);
}

static int sf_unary_float(SfFunc *f, const IRInstruction *in) {
  int bits = in->float_bits == 32 ? 32 : 64;
  const char *op = in->text;
  IROperand value;
  if (strcmp(op, "fma") == 0) {
    return sf_fma(f, in, bits);
  }
  if (strcmp(op, "bitsf") == 0) {
    sf_bits_only(f, &in->lhs, &value);
    return bits == 32 ? sf_emit_cast(f, in, "int32", &in->dest, &value)
                      : sf_emit_assign(f, in, &in->dest, &value);
  }
  if (!sf_carry(f, in, &in->lhs, bits, &value)) {
    return 0;
  }
  if (strcmp(op, "+") == 0) {
    return sf_emit_assign(f, in, &in->dest, &value);
  }
  if (strcmp(op, "sqrt") == 0) {
    return sf_call1(f, in,
                    sf_hard(f, bits) ? sf_hard_name(bits, "sqrt")
                    : bits == 32     ? "__mettle_f32_sqrt"
                                     : "__mettle_f64_sqrt",
                    &in->dest, &value, bits);
  }
  if (strcmp(op, "-") == 0) {
    IROperand mask = ir_operand_int(sf_sign_mask(bits));
    if (sf_hard(f, bits) && value.kind != IR_OPERAND_INT) {
      return sf_call1(f, in, sf_hard_name(bits, "neg"), &in->dest, &value,
                      bits);
    }
    if (value.kind == IR_OPERAND_INT) {
      value.int_value ^= mask.int_value;
      return sf_emit_assign(f, in, &in->dest, &value);
    }
    return sf_emit_binary(f, in, "^", &in->dest, &value, &mask);
  }
  return sf_fail(f, "floating-point unary '%s' has no software lowering", op);
}

static int sf_unary(SfFunc *f, const IRInstruction *in) {
  const char *op = in->text ? in->text : "";
  if (strcmp(op, "f32bits") == 0 || strcmp(op, "f64bits") == 0) {
    return sf_unary_bits(f, in);
  }
  return in->is_float ? sf_unary_float(f, in) : sf_plain(f, in);
}

static const MtlcType *sf_cast_target(const SfFunc *f,
                                      const IRInstruction *in) {
  const MtlcType *named = sf_named_type(f, in->text);
  return named ? named : in->value_type;
}

static int sf_narrow_type(const MtlcType *type) {
  if (!type) {
    return 0;
  }
  switch (type->kind) {
  case MTLC_TYPE_INT8:
  case MTLC_TYPE_INT16:
  case MTLC_TYPE_INT32:
    return 1;
  case MTLC_TYPE_UINT8:
  case MTLC_TYPE_UINT16:
  case MTLC_TYPE_UINT32:
  case MTLC_TYPE_BOOL:
    return 2;
  default:
    return 0;
  }
}

static int sf_narrow_definition(const SfFunc *f, const IRInstruction *def) {
  long long size;
  if (def->op == IR_OP_CAST && !def->is_float) {
    const MtlcType *named = sf_named_type(f, def->text);
    return sf_narrow_type(named ? named : def->value_type);
  }
  if (def->op != IR_OP_LOAD || def->is_float ||
      def->rhs.kind != IR_OPERAND_INT) {
    return 0;
  }
  size = def->rhs.int_value;
  if (size == 1 || size == 2) {
    return def->is_unsigned ? 2 : 1;
  }
  return size == 4 ? (def->is_unsigned ? 2 : 1) : 0;
}

static int sf_narrow_source(const SfFunc *f, const IROperand *op) {
  int kind = -1;
  size_t i;
  if (op->kind == IR_OPERAND_SYMBOL) {
    return sf_narrow_type(sf_value_type(f, op));
  }
  if (op->kind != IR_OPERAND_TEMP || !op->name) {
    return 0;
  }
  for (i = 0; i < f->old_count; i++) {
    const IRInstruction *def = &f->old[i];
    int here;
    if (def->dest.kind != IR_OPERAND_TEMP || !def->dest.name ||
        (def->dest.name != op->name &&
         strcmp(def->dest.name, op->name) != 0)) {
      continue;
    }
    here = sf_narrow_definition(f, def);
    if (!here || (kind >= 0 && kind != here)) {
      return 0;
    }
    kind = here;
  }
  return kind > 0 ? kind : 0;
}

static const char *sf_from_integer(const SfFunc *f, const IRInstruction *in,
                                   int bits) {
  int narrow = f->pass->widths & IR_SOFT_FLOAT_WORD32
                   ? sf_narrow_source(f, &in->lhs)
                   : 0;
  if (sf_hard(f, bits) && narrow == 2) {
    return sf_hard_name(bits, "from_u32");
  }
  if (sf_hard(f, bits) && narrow == 1 && !in->is_unsigned) {
    return sf_hard_name(bits, "from_i32");
  }
  if (sf_hard_wide(f, bits) ||
      (bits == 64 && sf_hard(f, 64) &&
       !(f->pass->widths & IR_SOFT_FLOAT_SOFT_WIDE))) {
    return sf_hard_name(bits, in->is_unsigned ? "from_u64" : "from_i64");
  }
  if (narrow == 2) {
    return bits == 32 ? "__mettle_f32_from_u32" : "__mettle_f64_from_u32";
  }
  if (narrow == 1 && !in->is_unsigned) {
    return bits == 32 ? "__mettle_f32_from_i32" : "__mettle_f64_from_i32";
  }
  if (bits == 32) {
    return in->is_unsigned ? "__mettle_f32_from_u64" : "__mettle_f32_from_i64";
  }
  return in->is_unsigned ? "__mettle_f64_from_u64" : "__mettle_f64_from_i64";
}

static int sf_cast_from_integer(SfFunc *f, const IRInstruction *in,
                                int bits) {
  IROperand value;
  if (in->lhs.kind == IR_OPERAND_INT) {
    long long v = in->lhs.int_value;
    long long pattern;
    if (bits == 32) {
      float narrow =
          in->is_unsigned ? (float)(unsigned long long)v : (float)v;
      pattern = sf_const_bits((double)narrow, 32);
    } else {
      pattern = sf_const_bits(
          in->is_unsigned ? (double)(unsigned long long)v : (double)v, 64);
    }
    value = ir_operand_int(pattern);
    return sf_emit_assign(f, in, &in->dest, &value);
  }
  sf_bits_only(f, &in->lhs, &value);
  return sf_call1(f, in, sf_from_integer(f, in, bits), &in->dest, &value,
                  bits);
}

static int sf_cast_to_integer(SfFunc *f, const IRInstruction *in, int bits) {
  const MtlcType *target = sf_cast_target(f, in);
  int to_u64 = target && target->kind == MTLC_TYPE_UINT64;
  int whole = target && (target->kind == MTLC_TYPE_UINT64 ||
                         target->kind == MTLC_TYPE_INT64);
  const char *name;
  IROperand value;
  IROperand wide;
  IRInstruction narrow = *in;
  if (sf_hard_wide(f, bits)) {
    name = sf_hard_name(bits, to_u64 ? "to_u64" : "to_i64");
  } else if (bits == 32) {
    name = to_u64 ? "__mettle_f32_to_u64" : "__mettle_f32_to_i64";
  } else {
    name = to_u64 ? "__mettle_f64_to_u64" : "__mettle_f64_to_i64";
  }
  if (!sf_carry(f, in, &in->lhs, bits, &value)) {
    return 0;
  }
  if (whole) {
    return sf_call1(f, in, name, &in->dest, &value, 64);
  }
  wide = sf_new_temp(f);
  if (!sf_call1(f, in, name, &wide, &value, 64)) {
    return 0;
  }
  narrow.lhs = wide;
  narrow.is_float = 0;
  narrow.is_unsigned = 0;
  return sf_emit(f, &narrow);
}

static const char *sf_half_name(const SfFunc *f, int to_half) {
  if (f->pass->widths & IR_SOFT_FLOAT_HARD16) {
    return to_half ? "__mettle_rvh_from_f32" : "__mettle_rvh_to_f32";
  }
  return to_half ? "__mettle_f16_from_f32" : "__mettle_f32_from_f16";
}

static int sf_cast_between(SfFunc *f, const IRInstruction *in, int from,
                           int to) {
  const MtlcType *target = sf_cast_target(f, in);
  MtlcTypeKind kind = target ? target->kind : MTLC_TYPE_VOID;
  IROperand value;
  IROperand half;
  IROperand shifted;
  IROperand sixteen = ir_operand_int(16);
  if (kind != MTLC_TYPE_FLOAT16 && kind != MTLC_TYPE_BFLOAT16) {
    if (in->lhs.kind == IR_OPERAND_FLOAT && from != to) {
      double own = from == 32 ? (double)(float)in->lhs.float_value
                              : in->lhs.float_value;
      value = ir_operand_int(sf_const_bits(own, to));
      return sf_emit_assign(f, in, &in->dest, &value);
    }
    return sf_carry_into(f, in, &in->lhs, to, &in->dest);
  }
  if (!sf_carry(f, in, &in->lhs, 32, &value)) {
    return 0;
  }
  half = sf_new_temp(f);
  if (kind == MTLC_TYPE_FLOAT16) {
    return sf_call1(f, in, sf_half_name(f, 1), &half, &value, 32) &&
           sf_call1(f, in, sf_half_name(f, 0), &in->dest, &half, 32);
  }
  shifted = sf_new_temp(f);
  return sf_call1(f, in, "__mettle_bf16_from_f32", &half, &value, 32) &&
         sf_emit_binary(f, in, "<<", &shifted, &half, &sixteen) &&
         sf_emit_cast(f, in, "int32", &in->dest, &shifted);
}

static int sf_cast(SfFunc *f, const IRInstruction *in) {
  int to = sf_type_bits(sf_cast_target(f, in));
  int from = sf_operand_bits(f, &in->lhs);
  if (!to && (in->dest.float_bits == 32 || in->dest.float_bits == 64)) {
    to = in->dest.float_bits;
  }
  if (!from && in->is_float) {
    from = in->float_bits == 32 ? 32 : 64;
  }
  if (to && !from) {
    return sf_cast_from_integer(f, in, to);
  }
  if (!to && from) {
    return sf_cast_to_integer(f, in, from);
  }
  if (to && from) {
    return sf_cast_between(f, in, from, to);
  }
  return sf_plain(f, in);
}

static int sf_access_size(const IRInstruction *in) {
  return in->rhs.kind == IR_OPERAND_INT ? (int)in->rhs.int_value : 8;
}

static int sf_is_half(const IRInstruction *in) {
  return sf_access_size(in) == 2 &&
         (in->alias_class == IR_ALIAS_CLASS_F16 ||
          in->alias_class == IR_ALIAS_CLASS_BF16);
}

static int sf_load_half(SfFunc *f, const IRInstruction *in) {
  IRInstruction raw = *in;
  IROperand half = sf_new_temp(f);
  IROperand shifted;
  IROperand sixteen = ir_operand_int(16);
  raw.dest = half;
  raw.is_float = 0;
  raw.is_unsigned = 1;
  raw.value_type = NULL;
  if (!sf_emit(f, &raw)) {
    return 0;
  }
  if (in->alias_class == IR_ALIAS_CLASS_F16) {
    return sf_call1(f, in, sf_half_name(f, 0), &in->dest, &half, 32);
  }
  shifted = sf_new_temp(f);
  return sf_emit_binary(f, in, "<<", &shifted, &half, &sixteen) &&
         sf_emit_cast(f, in, "int32", &in->dest, &shifted);
}

static int sf_load(SfFunc *f, const IRInstruction *in) {
  IRInstruction n = *in;
  int bits;
  if (!in->is_float) {
    return sf_plain(f, in);
  }
  if (sf_is_half(in)) {
    return sf_load_half(f, in);
  }
  bits = sf_result_bits(f, in);
  if (sf_access_size(in) != bits / 8) {
    return sf_fail(f, "a floating-point load of %d bytes", sf_access_size(in));
  }
  n.is_float = 0;
  n.is_unsigned = 0;
  n.value_type = (MtlcType *)sf_carrier_type(f->pass, bits);
  return sf_emit(f, &n);
}

static int sf_store_half(SfFunc *f, const IRInstruction *in) {
  IRInstruction n = *in;
  IROperand value;
  IROperand half = sf_new_temp(f);
  if (!sf_carry(f, in, &in->lhs, 32, &value) ||
      !sf_call1(f, in,
                in->alias_class == IR_ALIAS_CLASS_F16
                    ? sf_half_name(f, 1)
                    : "__mettle_bf16_from_f32",
                &half, &value, 32)) {
    return 0;
  }
  n.lhs = half;
  n.is_float = 0;
  n.value_type = NULL;
  return sf_emit(f, &n);
}

static int sf_store(SfFunc *f, const IRInstruction *in) {
  IRInstruction n = *in;
  int size = sf_access_size(in);
  int is_float = in->is_float || in->lhs.kind == IR_OPERAND_FLOAT;
  if (!is_float) {
    return sf_plain(f, in);
  }
  if (in->is_float && sf_is_half(in)) {
    return sf_store_half(f, in);
  }
  if (size != 4 && size != 8) {
    return sf_fail(f, "a floating-point store of %d bytes", size);
  }
  if (!sf_carry(f, in, &in->lhs, size * 8, &n.lhs)) {
    return 0;
  }
  n.is_float = 0;
  n.value_type = (MtlcType *)sf_carrier_type(f->pass, size * 8);
  return sf_emit(f, &n);
}

static int sf_assign(SfFunc *f, const IRInstruction *in) {
  IRInstruction n = *in;
  int bits = sf_operand_bits(f, &in->dest);
  if (!bits) {
    return sf_plain(f, in);
  }
  if (in->lhs.kind == IR_OPERAND_TEMP || in->lhs.kind == IR_OPERAND_SYMBOL) {
    int have = sf_operand_bits(f, &in->lhs);
    if (have == 0 || have == bits) {
      return sf_plain(f, in);
    }
  }
  if (in->lhs.kind == IR_OPERAND_TEMP || in->lhs.kind == IR_OPERAND_SYMBOL) {
    return sf_carry_into(f, in, &in->lhs, bits, &in->dest);
  }
  if (!sf_carry(f, in, &in->lhs, bits, &n.lhs)) {
    return 0;
  }
  n.is_float = 0;
  return sf_emit(f, &n);
}

static int sf_declare(SfFunc *f, const IRInstruction *in) {
  IRInstruction n = *in;
  const MtlcType *type =
      in->value_type ? in->value_type : sf_named_type(f, in->text);
  int bits = sf_type_bits(type);
  if (!bits) {
    return sf_emit(f, in);
  }
  n.text = (char *)sf_carrier_name(bits);
  n.value_type = (MtlcType *)sf_carrier_type(f->pass, bits);
  return sf_emit(f, &n);
}

static int sf_argument(SfFunc *f, const IRInstruction *in,
                       const MtlcType *parameter, const IROperand *argument,
                       IROperand *out) {
  int bits = sf_type_bits(parameter);
  if (bits) {
    return sf_carry(f, in, argument, bits, out);
  }
  return sf_bits_only(f, argument, out);
}

static int sf_call_with(SfFunc *f, const IRInstruction *in,
                        MtlcType *const *parameters, size_t count,
                        size_t lead) {
  IRInstruction n = *in;
  IROperand args[SF_MAX_ARGS];
  size_t k;
  if (in->argument_count > SF_MAX_ARGS) {
    return sf_fail(f, "a call passes more than %d arguments", SF_MAX_ARGS);
  }
  for (k = 0; k < in->argument_count; k++) {
    const MtlcType *parameter =
        parameters && k >= lead && k - lead < count ? parameters[k - lead]
                                                    : NULL;
    if (!sf_argument(f, in, parameter, &in->arguments[k], &args[k])) {
      return 0;
    }
  }
  n.arguments = in->argument_count ? args : NULL;
  n.is_float = 0;
  return sf_emit(f, &n);
}

static int sf_call(SfFunc *f, const IRInstruction *in) {
  const IRModuleSymbol *callee = sf_function_symbol(f, in->text);
  if (callee && callee->param_types) {
    return sf_call_with(f, in, callee->param_types, callee->param_count, 0);
  }
  return sf_call_with(f, in, NULL, 0, 0);
}

static int sf_call_indirect(SfFunc *f, const IRInstruction *in) {
  const MtlcType *type = sf_indirect_type(f, in);
  size_t lead;
  if (!type || !type->fn_param_types ||
      in->argument_count < type->fn_param_count) {
    return sf_call_with(f, in, NULL, 0, 0);
  }
  lead = in->argument_count - type->fn_param_count;
  return sf_call_with(f, in, type->fn_param_types, type->fn_param_count,
                      lead);
}

static int sf_return(SfFunc *f, const IRInstruction *in) {
  IRInstruction n = *in;
  const IRModuleSymbol *self = sf_function_symbol(f, f->fn->name);
  int bits = sf_type_bits(self && self->return_type
                              ? self->return_type
                              : sf_named_type(f, f->fn->return_type_name));
  if (!bits || in->lhs.kind == IR_OPERAND_NONE) {
    return sf_plain(f, in);
  }
  if (!sf_carry(f, in, &in->lhs, bits, &n.lhs)) {
    return 0;
  }
  n.is_float = 0;
  return sf_emit(f, &n);
}

static int sf_select(SfFunc *f, const IRInstruction *in) {
  IRInstruction n = *in;
  IROperand args[SF_MAX_ARGS];
  int bits = sf_operand_bits(f, &in->dest);
  size_t k;
  if (in->is_float ||
      (in->text && in->argument_count > 1 &&
       (sf_operand_bits(f, &in->lhs) ||
        sf_operand_bits(f, &in->arguments[1])))) {
    return sf_fail(f, "a select on a floating-point comparison has no "
                      "software lowering");
  }
  if (!bits) {
    bits = sf_result_bits(f, in);
  }
  if (!bits || in->argument_count < 1 || in->argument_count > SF_MAX_ARGS) {
    return sf_plain(f, in);
  }
  for (k = 0; k < in->argument_count; k++) {
    sf_bits_only(f, &in->arguments[k], &args[k]);
  }
  if (!sf_carry(f, in, &in->rhs, bits, &n.rhs) ||
      !sf_carry(f, in, &in->arguments[0], bits, &args[0])) {
    return 0;
  }
  n.arguments = args;
  return sf_emit(f, &n);
}

static int sf_branch_zero(SfFunc *f, const IRInstruction *in) {
  IRInstruction n = *in;
  int bits = sf_operand_bits(f, &in->lhs);
  IROperand value;
  IROperand magnitude;
  IROperand mask;
  if (!bits) {
    return sf_plain(f, in);
  }
  if (!sf_carry(f, in, &in->lhs, bits, &value)) {
    return 0;
  }
  mask = ir_operand_int(~sf_sign_mask(bits));
  magnitude = sf_new_temp(f);
  if (!sf_emit_binary(f, in, "&", &magnitude, &value, &mask)) {
    return 0;
  }
  n.lhs = magnitude;
  n.is_float = 0;
  return sf_emit(f, &n);
}

static int sf_half_load(SfFunc *f, const IRInstruction *at, int kind,
                        IROperand *op) {
  IRInstruction address = sf_blank(at, IR_OP_ADDRESS_OF);
  IRInstruction load = sf_blank(at, IR_OP_LOAD);
  IROperand pointer = sf_new_temp(f);
  IROperand raw = sf_new_temp(f);
  IROperand value = sf_new_temp(f);
  IROperand shifted;
  IROperand sixteen = ir_operand_int(16);
  address.dest = pointer;
  address.lhs = *op;
  load.dest = raw;
  load.lhs = pointer;
  load.rhs = ir_operand_int(2);
  load.is_unsigned = 1;
  if (!sf_names_put(&f->names, value.name, 32, NULL) ||
      !sf_emit(f, &address) || !sf_emit(f, &load)) {
    return 0;
  }
  *op = value;
  if (kind == 16) {
    return sf_call1(f, at, "__mettle_f32_from_f16", &value, &raw, 32);
  }
  shifted = sf_new_temp(f);
  return sf_emit_binary(f, at, "<<", &shifted, &raw, &sixteen) &&
         sf_emit_cast(f, at, "int32", &value, &shifted);
}

static int sf_half_store(SfFunc *f, const IRInstruction *at, int kind,
                         const IROperand *global, const IROperand *value) {
  IRInstruction address = sf_blank(at, IR_OP_ADDRESS_OF);
  IRInstruction store = sf_blank(at, IR_OP_STORE);
  IROperand pointer = sf_new_temp(f);
  IROperand half = sf_new_temp(f);
  address.dest = pointer;
  address.lhs = *global;
  store.dest = pointer;
  store.lhs = half;
  store.rhs = ir_operand_int(2);
  return sf_call1(f, at,
                  kind == 16 ? "__mettle_f16_from_f32"
                             : "__mettle_bf16_from_f32",
                  &half, value, 32) &&
         sf_emit(f, &address) && sf_emit(f, &store);
}

static int sf_dispatch(SfFunc *f, const IRInstruction *in);

static int sf_touches_half(const SfFunc *f, const IRInstruction *in) {
  size_t k;
  if (in->op == IR_OP_ADDRESS_OF || in->op == IR_OP_DECLARE_LOCAL ||
      in->op == IR_OP_INLINE_ASM || in->argument_count > SF_MAX_ARGS) {
    return 0;
  }
  if (sf_half_global(f, &in->dest) || sf_half_global(f, &in->lhs) ||
      sf_half_global(f, &in->rhs)) {
    return 1;
  }
  for (k = 0; k < in->argument_count; k++) {
    if (sf_half_global(f, &in->arguments[k])) {
      return 1;
    }
  }
  return 0;
}

static int sf_rewrite_half(SfFunc *f, const IRInstruction *in) {
  IRInstruction n = *in;
  IROperand args[SF_MAX_ARGS];
  IROperand target = sf_new_temp(f);
  int written = in->op != IR_OP_STORE ? sf_half_global(f, &in->dest) : 0;
  int kind;
  size_t k;
  if (in->op == IR_OP_STORE && sf_half_global(f, &in->dest)) {
    return sf_fail(f, "a store through a float16 global");
  }
  kind = sf_half_global(f, &in->lhs);
  if (kind && !sf_half_load(f, in, kind, &n.lhs)) {
    return 0;
  }
  kind = sf_half_global(f, &in->rhs);
  if (kind && !sf_half_load(f, in, kind, &n.rhs)) {
    return 0;
  }
  for (k = 0; k < in->argument_count; k++) {
    args[k] = in->arguments[k];
    kind = sf_half_global(f, &args[k]);
    if (kind && !sf_half_load(f, in, kind, &args[k])) {
      return 0;
    }
  }
  n.arguments = in->argument_count ? args : NULL;
  if (written) {
    if (!sf_names_put(&f->names, target.name, 32, NULL)) {
      return 0;
    }
    n.dest = target;
  }
  return sf_dispatch(f, &n) &&
         (!written || sf_half_store(f, in, written, &in->dest, &target));
}

int sf_rewrite(SfFunc *f, const IRInstruction *in) {
  return sf_touches_half(f, in) ? sf_rewrite_half(f, in) : sf_dispatch(f, in);
}

static int sf_dispatch(SfFunc *f, const IRInstruction *in) {
  switch (in->op) {
  case IR_OP_DECLARE_LOCAL:
    return sf_declare(f, in);
  case IR_OP_ASSIGN:
    return sf_assign(f, in);
  case IR_OP_LOAD:
    return sf_load(f, in);
  case IR_OP_STORE:
    return sf_store(f, in);
  case IR_OP_BINARY:
    return sf_binary(f, in);
  case IR_OP_UNARY:
    return sf_unary(f, in);
  case IR_OP_CAST:
    return sf_cast(f, in);
  case IR_OP_CALL:
    return sf_call(f, in);
  case IR_OP_CALL_INDIRECT:
    return sf_call_indirect(f, in);
  case IR_OP_RETURN:
    return sf_return(f, in);
  case IR_OP_SELECT:
    return sf_select(f, in);
  case IR_OP_BRANCH_ZERO:
    return sf_branch_zero(f, in);
  case IR_OP_LABEL:
  case IR_OP_JUMP:
  case IR_OP_NOP:
    return sf_emit(f, in);
  default:
    return sf_plain(f, in);
  }
}
