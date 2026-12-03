#include "codegen/binary/riscv_ir_internal.h"
#include "codegen/binary/riscv_vector.h"
#include "codegen/target.h"
#include "ir/ir_lanes.h"
#include "ir/ir_scalarize.h"

#include <stdarg.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#define RVK_LOAD 0
#define RVK_IOTA 1
#define RVK_CONST 2
#define RVK_ADD 3
#define RVK_SUB 4
#define RVK_MUL 5
#define RVK_DIV 6
#define RVK_SCALAR 7
#define RVK_AND 8
#define RVK_OR 9
#define RVK_XOR 10
#define RVK_SHL 11
#define RVK_SAR 12
#define RVK_SHR 13
#define RVK_MIN 14
#define RVK_MAX 15
#define RVK_CMPGT 16
#define RVK_PAIR 17
#define RVK_SELECT 18
#define RVK_CMPEQ 19

#define RVK_BASES 4
#define RVK_NODES 48
#define RVK_STACK 22
#define RVK_SPLATS 7
#define RVK_ACC 31
#define RVK_SPLAT0 24

#define RVK_REM RISCV_A0
#define RVK_VL RISCV_T0
#define RVK_CAP RISCV_T1
#define RVK_TMP RISCV_T2
#define RVK_IDX RISCV_T3
#define RVK_VAL RISCV_T4

typedef struct {
  int reduce;
  int n_arrays;
  int n_nodes;
  int n_consts;
  int n_scalars;
  size_t scalars_off;
  size_t nodes_off;
  size_t consts_off;
  int is_int;
  int is_float;
  int elem8;
  int sew;
  int shift;
  int lmul;
  int n_dist;
  int dist_of[RVK_BASES];
  const IROperand *dist[RVK_BASES];
} RvkLoop;

static int rvk_xlen = 64;
static const IRFunction *rvk_fn;

static int rvk_same(const IROperand *a, const IROperand *b) {
  return a->name && b->name && strcmp(a->name, b->name) == 0;
}

static int rvk_add_dist(RvkLoop *k, const IROperand *op) {
  int j;
  for (j = 0; j < k->n_dist; j++) {
    if (rvk_same(k->dist[j], op)) {
      return j;
    }
  }
  if (k->n_dist >= RVK_BASES) {
    return -1;
  }
  k->dist[k->n_dist] = op;
  return k->n_dist++;
}

static int rvk_shape(RvkLoop *k, const IRInstruction *in) {
  k->is_int = in->op == IR_OP_SIMD_VLOOP_I32;
  if (k->is_int && in->float_bits != 32 && in->float_bits != 8) {
    return 0;
  }
  if (!k->is_int && in->float_bits != 32 && in->float_bits != 64) {
    return 0;
  }
  k->is_float = !k->is_int;
  k->elem8 = k->is_int && in->float_bits == 8;
  k->sew = k->elem8 ? 8 : (k->is_int ? 32 : in->float_bits);
  k->shift = k->sew == 8 ? 0 : (k->sew == 32 ? 2 : 3);
  return 1;
}

static int rvk_pops(int tag);

static int rvk_lmul(const RvkLoop *k, const IRInstruction *in) {
  int depth = 0;
  int most = 0;
  int lmul;
  int i;
  if (k->reduce) {
    return 1;
  }
  for (i = 0; i < k->n_nodes; i++) {
    depth -= rvk_pops((int)in->arguments[k->nodes_off + 3 * i].int_value);
    most = depth > most ? depth : most;
  }
  for (lmul = 4; lmul > 1; lmul /= 2) {
    if (lmul * (most + 1 + k->n_consts + k->n_scalars) <= 32) {
      return lmul;
    }
  }
  return 1;
}

static int rvk_decode(RvkLoop *k, const IRInstruction *in) {
  const IROperand *a = in->arguments;
  int i;
  memset(k, 0, sizeof(*k));
  if (in->argument_count < 7 || !a || in->dest.kind != IR_OPERAND_SYMBOL ||
      !rvk_shape(k, in)) {
    return 0;
  }
  k->reduce = (int)a[0].int_value;
  k->n_arrays = (int)a[1].int_value;
  k->n_nodes = (int)a[2].int_value;
  k->n_consts = (int)a[4].int_value;
  k->n_scalars = (int)a[5].int_value;
  if (k->reduce < 0 || k->reduce > 3 || k->n_arrays < 0 ||
      k->n_arrays > RVK_BASES || k->n_nodes <= 0 ||
      k->n_nodes > RVK_NODES || k->n_consts < 0 || k->n_scalars < 0 ||
      k->n_consts + k->n_scalars > RVK_SPLATS ||
      in->argument_count != (size_t)(7 + k->n_arrays + k->n_scalars +
                                     3 * k->n_nodes + k->n_consts)) {
    return 0;
  }
  k->scalars_off = (size_t)(7 + k->n_arrays);
  k->nodes_off = k->scalars_off + (size_t)k->n_scalars;
  k->consts_off = k->nodes_off + (size_t)(3 * k->n_nodes);
  if (!k->reduce && rvk_add_dist(k, &in->dest) < 0) {
    return 0;
  }
  for (i = 0; i < k->n_arrays; i++) {
    k->dist_of[i] = rvk_add_dist(k, &a[7 + i]);
    if (k->dist_of[i] < 0) {
      return 0;
    }
  }
  k->lmul = rvk_lmul(k, in);
  return 1;
}

static int rvk_tag_ok(const RvkLoop *k, int tag, int imm) {
  switch (tag) {
  case RVK_LOAD:
  case RVK_CONST:
  case RVK_SCALAR:
  case RVK_ADD:
  case RVK_SUB:
  case RVK_MUL:
    return 1;
  case RVK_DIV:
    return k->is_float;
  case RVK_IOTA:
    return k->is_int && !k->elem8;
  case RVK_AND:
  case RVK_OR:
  case RVK_XOR:
    return k->is_int;
  case RVK_SHL:
    return k->is_int && imm >= 0 && imm < (k->elem8 ? 8 : 32);
  case RVK_SAR:
  case RVK_SHR:
    return k->is_int && !k->elem8 && imm >= 0 && imm < 32;
  case RVK_MIN:
  case RVK_MAX:
  case RVK_CMPGT:
  case RVK_CMPEQ:
  case RVK_PAIR:
  case RVK_SELECT:
    return k->is_int && !k->elem8;
  default:
    return 0;
  }
}

static int rvk_pops(int tag) {
  if (tag == RVK_LOAD || tag == RVK_IOTA || tag == RVK_CONST ||
      tag == RVK_SCALAR) {
    return -1;
  }
  if (tag == RVK_SHL || tag == RVK_SAR || tag == RVK_SHR || tag == RVK_PAIR) {
    return 0;
  }
  return tag == RVK_SELECT ? 2 : 1;
}

static int rvk_nodes_ok(const RvkLoop *k, const IRInstruction *in) {
  const IROperand *a = in->arguments;
  int depth = 0;
  int i;
  for (i = 0; i < k->n_nodes; i++) {
    int tag = (int)a[k->nodes_off + 3 * i].int_value;
    int op0 = (int)a[k->nodes_off + 3 * i + 1].int_value;
    if (!rvk_tag_ok(k, tag, (int)a[k->nodes_off + 3 * i + 2].int_value)) {
      return 0;
    }
    if ((tag == RVK_LOAD && (op0 < 0 || op0 >= k->n_arrays)) ||
        (tag == RVK_CONST && (op0 < 0 || op0 >= k->n_consts)) ||
        (tag == RVK_SCALAR && (op0 < 0 || op0 >= k->n_scalars))) {
      return 0;
    }
    depth -= rvk_pops(tag);
    if (depth < 1 || depth > RVK_STACK ||
        (tag == RVK_SELECT && depth < 1) || (tag == RVK_PAIR && depth < 2)) {
      return 0;
    }
  }
  return depth == 1;
}

static int rvk_vloop_ok(const IRInstruction *in) {
  RvkLoop k;
  if (!rvk_decode(&k, in) || !rvk_nodes_ok(&k, in)) {
    return 0;
  }
  if (k.reduce >= 2 && (!k.is_int || k.elem8)) {
    return 0;
  }
  if (k.reduce && k.elem8) {
    return 0;
  }
  if (1 + k.n_dist + k.n_scalars + (k.reduce ? 1 : 0) > 8) {
    return 0;
  }
  return !(k.sew == 64 && rvk_xlen == 32 &&
           (k.n_consts + k.n_scalars > 0 || k.reduce));
}

static int rvk_kernel(IROpcode op) {
  switch (op) {
  case IR_OP_COUNT_WORD_STARTS:
  case IR_OP_SIMD_SUM_I32:
  case IR_OP_SIMD_SUM_U8:
  case IR_OP_SIMD_BYTE_MAP:
  case IR_OP_SIMD_FILL:
  case IR_OP_SIMD_COPY:
  case IR_OP_SIMD_MATMUL_N32:
  case IR_OP_SIMD_INSERTION_SORT_I32:
  case IR_OP_SIMD_DOT_I32:
  case IR_OP_SIMD_DOT_I8:
  case IR_OP_SIMD_SLP_MAC_I32:
  case IR_OP_SIMD_SLP_MAC_I8:
  case IR_OP_SIMD_SCALE_I32:
  case IR_OP_SIMD_CLAMP_I32:
  case IR_OP_SIMD_REVERSE_COPY_I32:
  case IR_OP_LOWER_BOUND_I32:
  case IR_OP_PREFIX_SUM_I32:
  case IR_OP_SIMD_MINMAX_I32:
  case IR_OP_SIMD_SUM_F64:
  case IR_OP_SIMD_SUM_F32:
  case IR_OP_SIMD_DOT_F64:
  case IR_OP_SIMD_DOT_F32:
  case IR_OP_SIMD_AFFINE_MAP_F64:
  case IR_OP_SIMD_AFFINE_MAP_F32:
  case IR_OP_SIMD_EXP_F32:
  case IR_OP_SIMD_SILU_F32:
  case IR_OP_SIMD_I2F_REDUCE_F64:
  case IR_OP_SIMD_VLOOP_F64:
  case IR_OP_SIMD_VLOOP_I32:
  case IR_OP_SIMD_FIND:
  case IR_OP_SIMD_OUTER_LANE_F64:
  case IR_OP_SIMD_LCG_U32:
  case IR_OP_TILE:
  case IR_OP_TENSOR_SCALE_ROWS:
  case IR_OP_SIMD_MULTIDOT_F32:
  case IR_OP_SIMD_LANES:
    return 1;
  default:
    return 0;
  }
}

static int rvk_copy_ok(const IRInstruction *in) {
  long long size = in->argument_count >= 1 &&
                           in->arguments[0].kind == IR_OPERAND_INT
                       ? in->arguments[0].int_value
                       : 0;
  return size == 1 || size == 2 || size == 4 || size == 8;
}

static const char *rvk_type_of(const IROperand *op) {
  size_t i;
  if (!rvk_fn || !op->name) {
    return NULL;
  }
  for (i = 0; i < rvk_fn->instruction_count; i++) {
    const IRInstruction *in = &rvk_fn->instructions[i];
    if (in->op == IR_OP_DECLARE_LOCAL && in->dest.name && in->text &&
        strcmp(in->dest.name, op->name) == 0) {
      return in->text;
    }
  }
  for (i = 0; i < rvk_fn->parameter_count; i++) {
    if (rvk_fn->parameter_names && rvk_fn->parameter_types &&
        rvk_fn->parameter_names[i] && rvk_fn->parameter_types[i] &&
        strcmp(rvk_fn->parameter_names[i], op->name) == 0) {
      return rvk_fn->parameter_types[i];
    }
  }
  return NULL;
}

static int rvk_narrow(const IROperand *op) {
  static const char *const names[] = {"int8",  "uint8",  "int16",
                                      "uint16", "int32", "uint32"};
  const char *type;
  size_t i;
  if (rvk_xlen == 64) {
    return 1;
  }
  if (op->kind == IR_OPERAND_INT) {
    return op->int_value >= -2147483647LL - 1 && op->int_value <= 2147483647LL;
  }
  type = rvk_type_of(op);
  for (i = 0; type && i < sizeof(names) / sizeof(names[0]); i++) {
    if (strcmp(type, names[i]) == 0) {
      return 1;
    }
  }
  return 0;
}

static int rvk_elements_ok(const IRInstruction *in) {
  unsigned long long ext = mtlc_target_riscv_extensions();
  int wide = in->op == IR_OP_SIMD_SUM_I32 || in->op == IR_OP_SIMD_SUM_F64 ||
             in->op == IR_OP_SIMD_DOT_I32 ||
             (in->op == IR_OP_SIMD_VLOOP_F64 && in->float_bits == 64) ||
             (in->op == IR_OP_SIMD_COPY && in->argument_count > 0 &&
              in->arguments[0].int_value == 8);
  int fp = in->op == IR_OP_SIMD_SUM_F32 || in->op == IR_OP_SIMD_SUM_F64 ||
           in->op == IR_OP_SIMD_DOT_F32 ||
           in->op == IR_OP_SIMD_VLOOP_F64 || in->op == IR_OP_SIMD_LANES;
  int fp64 = in->op == IR_OP_SIMD_SUM_F64 ||
             (in->op == IR_OP_SIMD_VLOOP_F64 && in->float_bits == 64);
  if (wide && !(ext & RISCV_EXT_ZVE64X)) {
    return 0;
  }
  if (fp64 && !(ext & RISCV_EXT_ZVE64D)) {
    return 0;
  }
  if (fp && in->op != IR_OP_SIMD_LANES && !(ext & RISCV_EXT_ZVE32F)) {
    return 0;
  }
  return !(in->op == IR_OP_SIMD_LANES && !(ext & RISCV_EXT_ZVE32F) &&
           riscv_lanes_float(in));
}

static int rvk_fill_value_ok(const IROperand *value, const IRInstruction *in) {
  if (value->kind == IR_OPERAND_INT) {
    return 1;
  }
  return (value->kind == IR_OPERAND_TEMP || value->kind == IR_OPERAND_SYMBOL) &&
         !in->is_float;
}

static int rvk_fill_ok(const IRInstruction *in) {
  unsigned long long ext = mtlc_target_riscv_extensions();
  long long size;
  long long mode;
  if (in->argument_count < 5 || in->argument_count > 6 ||
      in->arguments[0].kind != IR_OPERAND_INT ||
      in->arguments[1].kind != IR_OPERAND_INT) {
    return 0;
  }
  size = in->arguments[0].int_value;
  mode = in->arguments[1].int_value;
  if (!(size == 1 || size == 2 || size == 4 || size == 8) ||
      (mode != 0 && mode != 2) || !rvk_fill_value_ok(&in->arguments[2], in)) {
    return 0;
  }
  if (size == 8 && (rvk_xlen == 32 || !(ext & RISCV_EXT_ZVE64X))) {
    return 0;
  }
  if (in->dest.kind != IR_OPERAND_NONE && in->dest.kind != IR_OPERAND_SYMBOL) {
    return 0;
  }
  return rvk_narrow(&in->rhs) && rvk_narrow(&in->arguments[3]) &&
         rvk_narrow(&in->arguments[4]) &&
         (in->dest.kind == IR_OPERAND_NONE || rvk_narrow(&in->dest));
}

static int rvk_counts_ok(const IRInstruction *in) {
  switch (in->op) {
  case IR_OP_SIMD_FILL:
  case IR_OP_SIMD_AFFINE_MAP_F32:
  case IR_OP_SIMD_AFFINE_MAP_F64:
  case IR_OP_SIMD_FIND:
    return 1;
  case IR_OP_SIMD_LANES:
    return rvk_narrow(&in->dest) && rvk_narrow(&in->lhs);
  case IR_OP_SIMD_SUM_I32:
  case IR_OP_SIMD_SUM_F32:
  case IR_OP_SIMD_SUM_F64:
  case IR_OP_SIMD_COPY:
    return rvk_narrow(&in->rhs);
  case IR_OP_SIMD_DOT_I8:
  case IR_OP_SIMD_DOT_I32:
  case IR_OP_SIMD_DOT_F32:
    return in->argument_count >= 1 && rvk_narrow(&in->arguments[0]);
  default:
    return rvk_narrow(&in->lhs);
  }
}

static int rvk_affine_scalar(const IROperand *op) {
  return op->kind == IR_OPERAND_FLOAT || op->kind == IR_OPERAND_TEMP ||
         op->kind == IR_OPERAND_SYMBOL;
}

static int rvk_absent(const IROperand *op) {
  return op->kind == IR_OPERAND_FLOAT && op->float_value == 0.0;
}

static int rvk_unit(const IROperand *op) {
  return op->kind == IR_OPERAND_FLOAT && op->float_value == 1.0;
}

static int rvk_affine_ok(const IRInstruction *in) {
  unsigned long long ext = mtlc_target_riscv_extensions();
  int bits = in->op == IR_OP_SIMD_AFFINE_MAP_F32 ? 32 : 64;
  int j;
  if (in->argument_count != 4 || in->float_bits != bits ||
      !rvk_narrow(&in->arguments[0]) ||
      in->lhs.kind != IR_OPERAND_SYMBOL || in->rhs.kind != IR_OPERAND_SYMBOL ||
      (rvk_absent(&in->arguments[1]) && rvk_absent(&in->arguments[2]) &&
       rvk_absent(&in->arguments[3]))) {
    return 0;
  }
  for (j = 1; j < 4; j++) {
    if (!rvk_affine_scalar(&in->arguments[j])) {
      return 0;
    }
  }
  if (bits == 32) {
    return (ext & RISCV_EXT_ZVE32F) != 0;
  }
  return rvk_xlen == 64 && (ext & RISCV_EXT_ZVE64D);
}

static int rvk_find_ok(const IRInstruction *in) {
  long long pred;
  long long kind;
  long long rhs;
  const char *type;
  if (in->argument_count < 4 || in->argument_count > 5 ||
      in->arguments[0].kind != IR_OPERAND_INT ||
      in->arguments[1].kind != IR_OPERAND_INT ||
      in->arguments[2].kind != IR_OPERAND_INT ||
      in->dest.kind != IR_OPERAND_SYMBOL || !rvk_narrow(&in->lhs) ||
      (in->argument_count == 5 && !rvk_narrow(&in->arguments[4]))) {
    return 0;
  }
  if (!(mtlc_target_riscv_extensions() & RISCV_EXT_ZVE32X)) {
    return 0;
  }
  pred = in->arguments[0].int_value;
  kind = in->arguments[1].int_value;
  rhs = in->arguments[2].int_value;
  if (pred < 0 || pred > 6 || (kind != 0 && kind != 1) ||
      (rhs != 0 && rhs != 1 && rhs != 2) || (pred == 6 && kind != 1)) {
    return 0;
  }
  if (rhs == 0) {
    return in->arguments[3].kind == IR_OPERAND_INT &&
           (kind == 1 ? in->arguments[3].int_value >= 0 &&
                            in->arguments[3].int_value <= 255
                      : in->arguments[3].int_value >= -2147483647LL - 1 &&
                            in->arguments[3].int_value <= 4294967295LL);
  }
  if (rhs == 2) {
    return in->arguments[3].kind == IR_OPERAND_SYMBOL;
  }
  type = rvk_type_of(&in->arguments[3]);
  return type && (kind == 1 ? strcmp(type, "uint8") == 0
                            : strcmp(type, "int32") == 0 ||
                                  strcmp(type, "uint32") == 0);
}

static int rvk_ok(const IRInstruction *in) {
  if (!rvk_kernel(in->op)) {
    return 1;
  }
  if (!rvk_elements_ok(in) || !rvk_counts_ok(in)) {
    return 0;
  }
  switch (in->op) {
  case IR_OP_SIMD_VLOOP_I32:
  case IR_OP_SIMD_VLOOP_F64:
    return rvk_vloop_ok(in);
  case IR_OP_SIMD_SUM_F32:
    return 1;
  case IR_OP_SIMD_LANES:
    return riscv_lanes_ok(in, rvk_xlen);
  case IR_OP_SIMD_COPY:
    return rvk_copy_ok(in);
  case IR_OP_SIMD_SUM_I32:
  case IR_OP_SIMD_SUM_F64:
  case IR_OP_SIMD_DOT_I32:
    return rvk_xlen == 64;
  case IR_OP_SIMD_DOT_F32:
    return in->float_bits == 32 && !(in->argument_count > 1 &&
                                     in->arguments[1].kind == IR_OPERAND_INT &&
                                     in->arguments[1].int_value != 0);
  case IR_OP_SIMD_DOT_I8:
    return 1;
  case IR_OP_SIMD_FILL:
    return rvk_fill_ok(in);
  case IR_OP_SIMD_AFFINE_MAP_F32:
  case IR_OP_SIMD_AFFINE_MAP_F64:
    return rvk_affine_ok(in);
  case IR_OP_SIMD_FIND:
    return rvk_find_ok(in);
  default:
    return 0;
  }
}

static const char *rvk_why_now;

static const char *rvk_why_shape(const IRInstruction *in) {
  switch (in->op) {
  case IR_OP_SIMD_VLOOP_I32:
  case IR_OP_SIMD_VLOOP_F64:
    return "an operation, the count of arrays and scalars, or a 64-bit "
           "constant on RV32 is beyond the vector loop";
  case IR_OP_SIMD_SUM_I32:
  case IR_OP_SIMD_SUM_F64:
  case IR_OP_SIMD_DOT_I32:
    return "the 64-bit accumulator needs RV64";
  case IR_OP_SIMD_DOT_F32:
    return "only a float32 dot product lowers";
  case IR_OP_SIMD_FILL:
    return "a float fill, or a fill that is neither an index range nor a "
           "byte stride, has no vector form";
  case IR_OP_SIMD_AFFINE_MAP_F32:
  case IR_OP_SIMD_AFFINE_MAP_F64:
    return "a float64 affine map needs RV64, and each coefficient must be a "
           "constant or a scalar";
  case IR_OP_SIMD_FIND:
    return "only int32 and byte finds against a constant, a value of the "
           "element's type or a second array lower";
  case IR_OP_SIMD_COPY:
    return "only 1, 2, 4 and 8-byte elements copy";
  case IR_OP_SIMD_LANES:
    return "the lane program uses an operation or width with no vector form";
  default:
    return "the backend has no vector form for this shape";
  }
}

static int rvk_check(const IRInstruction *in) {
  if (rvk_ok(in)) {
    return 1;
  }
  if (!rvk_elements_ok(in)) {
    rvk_why_now = "the elements need more of the vector extension than "
                  "--isa names: zve64x for 64-bit, zve32f for float32, "
                  "zve64d for float64";
  } else if (!rvk_counts_ok(in)) {
    rvk_why_now = "on RV32 the loop counter, its bound or a value is wider "
                  "than 32 bits";
  } else {
    rvk_why_now = rvk_why_shape(in);
  }
  return 0;
}

const char *riscv_vector_why(void) { return rvk_why_now; }

static int rvk_ok32(const IRFunction *fn, const IRInstruction *in) {
  rvk_xlen = 32;
  rvk_fn = fn;
  return rvk_check(in);
}

static int rvk_ok64(const IRFunction *fn, const IRInstruction *in) {
  rvk_xlen = 64;
  rvk_fn = fn;
  return rvk_check(in);
}

RiscvVectorGate riscv_vector_gate(int xlen) {
  return xlen == 32 ? rvk_ok32 : rvk_ok64;
}

typedef struct {
  RiscvEmit *e;
  int xlen;
} RvkOut;

int riscv_vector_text(RiscvEmit *e, int xlen, const char *line) {
  char text[128];
  char error[200];
  const char *ops[8];
  unsigned char bytes[4];
  RiscvIsa isa;
  uint32_t word;
  char *p;
  int n = 0;
  int i;
  snprintf(text, sizeof(text), "%s", line);
  p = strchr(text, ' ');
  if (p) {
    *p++ = '\0';
    while (p && n < 8) {
      ops[n++] = p;
      p = strchr(p, ',');
      if (p) {
        *p++ = '\0';
      }
    }
  }
  isa.xlen = xlen;
  isa.extensions = riscv_emit_extensions(e);
  if (!riscv_vector_assemble(&isa, text, ops, n, &word, error,
                             sizeof(error))) {
    riscv_fail(e, "vector loop: %s", error);
    return 0;
  }
  for (i = 0; i < 4; i++) {
    bytes[i] = (unsigned char)(word >> (8 * i));
  }
  return riscv_emit_data(e, bytes, sizeof(bytes));
}

static int rvv(RvkOut *f, const char *fmt, ...) {
  char text[128];
  va_list args;
  va_start(args, fmt);
  vsnprintf(text, sizeof(text), fmt, args);
  va_end(args);
  return riscv_vector_text(f->e, f->xlen, text);
}

static const char *rvk_r(int reg) { return riscv_reg_name(reg); }

static int rvk_base(int j) { return RISCV_A1 + j; }

static int rvk_scalar(const RvkLoop *k, int s) {
  return RISCV_A1 + k->n_dist + s;
}

static int rvk_acc_in(const RvkLoop *k) {
  return RISCV_A1 + k->n_dist + k->n_scalars;
}

static int rvk_v(const RvkLoop *k, int slot) { return slot * k->lmul; }

static int rvk_splat(const RvkLoop *k, int c) {
  if (k->lmul == 1) {
    return RVK_SPLAT0 + c;
  }
  return 32 - k->lmul * (k->n_consts + k->n_scalars - c);
}

static int rvv_type(RvkOut *f, const char *rd, const char *avl,
                    const RvkLoop *k) {
  return rvv(f, "vsetvli %s,%s,e%d,m%d,ta,ma", rd, avl, k->sew, k->lmul);
}

static const char *rvk_vtype(int sew) {
  return sew == 8 ? "e8,m1,ta,ma" : sew == 16 ? "e16,m1,ta,ma"
                  : sew == 32 ? "e32,m1,ta,ma" : "e64,m1,ta,ma";
}

static int64_t rvk_const_bits(const RvkLoop *k, const IROperand *op) {
  if (k->is_int) {
    return (int64_t)(int32_t)(uint32_t)(uint64_t)op->int_value;
  }
  if (k->sew == 32) {
    float fv = (float)op->float_value;
    uint32_t b;
    memcpy(&b, &fv, sizeof(b));
    return (int64_t)(int32_t)b;
  }
  {
    double dv = op->float_value;
    uint64_t b;
    memcpy(&b, &dv, sizeof(b));
    return (int64_t)b;
  }
}

static int rvk_splats(RvkOut *f, const RvkLoop *k, const IRInstruction *in) {
  int c;
  for (c = 0; c < k->n_consts + k->n_scalars; c++) {
    int reg = RVK_VAL;
    if (c < k->n_consts) {
      if (!riscv_emit_load_imm(
              f->e, RVK_VAL,
              rvk_const_bits(k, &in->arguments[k->consts_off + c]))) {
        return 0;
      }
    } else {
      reg = rvk_scalar(k, c - k->n_consts);
    }
    if (!rvv(f, "vmv.v.x v%d,%s", rvk_splat(k, c), rvk_r(reg))) {
      return 0;
    }
  }
  return 1;
}

static const char *rvk_binop(const RvkLoop *k, int tag) {
  static const char *const ints[] = {
      NULL, NULL, NULL,      "vadd.vv", "vsub.vv", "vmul.vv",
      NULL, NULL, "vand.vv", "vor.vv",  "vxor.vv", NULL,
      NULL, NULL, "vmin.vv", "vmax.vv"};
  static const char *const floats[] = {NULL, NULL, NULL, "vfadd.vv",
                                       "vfsub.vv", "vfmul.vv", "vfdiv.vv"};
  if (k->is_float) {
    return tag < 7 ? floats[tag] : NULL;
  }
  return tag < 16 ? ints[tag] : NULL;
}

static int rvk_leaf(RvkOut *f, const RvkLoop *k, int tag, int op0, int v) {
  switch (tag) {
  case RVK_LOAD:
    return rvv(f, "vle%d.v v%d,(%s)", k->sew, rvk_v(k, v),
               rvk_r(rvk_base(k->dist_of[op0])));
  case RVK_CONST:
    return rvv(f, "vmv.v.v v%d,v%d", rvk_v(k, v), rvk_splat(k, op0));
  case RVK_SCALAR:
    return rvv(f, "vmv.v.v v%d,v%d", rvk_v(k, v),
               rvk_splat(k, k->n_consts + op0));
  default:
    return rvv(f, "vid.v v%d", rvk_v(k, v)) &&
           rvv(f, "vadd.vx v%d,v%d,%s", rvk_v(k, v), rvk_v(k, v),
               rvk_r(RVK_IDX));
  }
}

static int rvk_compare(RvkOut *f, const RvkLoop *k, int tag, int a, int b) {
  a = rvk_v(k, a);
  b = rvk_v(k, b);
  return (tag == RVK_CMPGT ? rvv(f, "vmslt.vv v0,v%d,v%d", b, a)
                           : rvv(f, "vmseq.vv v0,v%d,v%d", a, b)) &&
         rvv(f, "vmv.v.i v%d,0", a) && rvv(f, "vmerge.vim v%d,v%d,-1,v0", a, a);
}

static int rvk_node(RvkOut *f, const RvkLoop *k, const IROperand *node,
                    int *nv) {
  int tag = (int)node[0].int_value;
  int top = *nv;
  if (rvk_pops(tag) < 0) {
    (*nv)++;
    return rvk_leaf(f, k, tag, (int)node[1].int_value, top + 1);
  }
  if (tag == RVK_PAIR) {
    return 1;
  }
  if (tag == RVK_SHL || tag == RVK_SAR || tag == RVK_SHR) {
    return rvv(f, "%s v%d,v%d,%d",
               tag == RVK_SHL ? "vsll.vi" : tag == RVK_SAR ? "vsra.vi"
                                                           : "vsrl.vi",
               rvk_v(k, top), rvk_v(k, top), (int)node[2].int_value);
  }
  if (tag == RVK_SELECT) {
    int a = rvk_v(k, top - 2);
    int b = rvk_v(k, top - 1);
    int c = rvk_v(k, top);
    *nv -= 2;
    return rvv(f, "vxor.vv v%d,v%d,v%d", b, b, c) &&
           rvv(f, "vand.vv v%d,v%d,v%d", b, b, a) &&
           rvv(f, "vxor.vv v%d,v%d,v%d", a, b, c);
  }
  (*nv)--;
  if (tag == RVK_CMPGT || tag == RVK_CMPEQ) {
    return rvk_compare(f, k, tag, top - 1, top);
  }
  return rvv(f, "%s v%d,v%d,v%d", rvk_binop(k, tag), rvk_v(k, top - 1),
             rvk_v(k, top - 1), rvk_v(k, top));
}

static int rvk_body(RvkOut *f, const RvkLoop *k, const IRInstruction *in) {
  int nv = 0;
  int i;
  for (i = 0; i < k->n_nodes; i++) {
    if (!rvk_node(f, k, &in->arguments[k->nodes_off + 3 * i], &nv)) {
      return 0;
    }
  }
  return nv == 1;
}

static int rvk_overlap(RvkOut *f, const RvkLoop *k) {
  int j;
  if (k->reduce || k->n_dist < 2) {
    return 1;
  }
  if (!riscv_emit_load_imm(f->e, RVK_CAP, 0)) {
    return 0;
  }
  for (j = 1; j < k->n_dist; j++) {
    int dir;
    for (dir = 0; dir < 2; dir++) {
      int hi = dir ? rvk_base(0) : rvk_base(j);
      int lo = dir ? rvk_base(j) : rvk_base(0);
      if (!riscv_emit_r(f->e, RISCV_OP_SUB, RVK_TMP, hi, lo) ||
          (k->shift &&
           !riscv_emit_i(f->e, RISCV_OP_SRLI, RVK_TMP, RVK_TMP, k->shift)) ||
          !riscv_emit_r(f->e, RISCV_OP_SLTU, RVK_TMP, RVK_TMP, RVK_REM) ||
          !riscv_emit_r(f->e, RISCV_OP_OR, RVK_CAP, RVK_CAP, RVK_TMP)) {
        return 0;
      }
    }
  }
  return 1;
}

static int rvk_trip(RvkOut *f, const RvkLoop *k) {
  int capped = !k->reduce && k->n_dist >= 2;
  int keep = riscv_new_label(f->e);
  if (keep < 0 || !riscv_emit_i(f->e, RISCV_OP_ADDI, RVK_TMP, RVK_REM, 0)) {
    return 0;
  }
  if (capped && (!riscv_emit_branch(f->e, RISCV_OP_BEQ, RVK_CAP, RISCV_ZERO,
                                    keep) ||
                 !riscv_emit_load_imm(f->e, RVK_TMP, 1))) {
    return 0;
  }
  return riscv_bind_label(f->e, keep) &&
         rvv_type(f, rvk_r(RVK_VL), rvk_r(RVK_TMP), k);
}

static int rvk_advance(RvkOut *f, const RvkLoop *k, int iota) {
  int j;
  if (!riscv_emit_i(f->e, RISCV_OP_SLLI, RVK_TMP, RVK_VL, k->shift)) {
    return 0;
  }
  for (j = 0; j < k->n_dist; j++) {
    if (!riscv_emit_r(f->e, RISCV_OP_ADD, rvk_base(j), rvk_base(j), RVK_TMP)) {
      return 0;
    }
  }
  if (iota && !riscv_emit_r(f->e, RISCV_OP_ADD, RVK_IDX, RVK_IDX, RVK_VL)) {
    return 0;
  }
  return riscv_emit_r(f->e, RISCV_OP_SUB, RVK_REM, RVK_REM, RVK_VL);
}

static const char *rvk_reduction(const RvkLoop *k) {
  if (k->reduce == 2) {
    return "vredmax.vs";
  }
  if (k->reduce == 3) {
    return "vredmin.vs";
  }
  return k->is_float ? "vfredosum.vs" : "vredsum.vs";
}

static int rvk_has_iota(const RvkLoop *k, const IRInstruction *in) {
  int i;
  for (i = 0; i < k->n_nodes; i++) {
    if ((int)in->arguments[k->nodes_off + 3 * i].int_value == RVK_IOTA) {
      return 1;
    }
  }
  return 0;
}

static int rvk_prologue(RvkOut *f, const RvkLoop *k, const IRInstruction *in,
                        int done) {
  if (!rvv_type(f, rvk_r(RVK_VL), "zero", k) || !rvk_splats(f, k, in) ||
      (k->reduce &&
       !rvv(f, "vmv.s.x v%d,%s", RVK_ACC, rvk_r(rvk_acc_in(k)))) ||
      !riscv_emit_branch(f->e, RISCV_OP_BGE, RISCV_ZERO, RVK_REM, done)) {
    return 0;
  }
  return rvk_overlap(f, k) && riscv_emit_load_imm(f->e, RVK_IDX, 0);
}

static int rvk_emit_vloop(RvkOut *f, const IRInstruction *in) {
  RvkLoop k;
  int top;
  int done;
  int iota;
  if (!rvk_decode(&k, in)) {
    riscv_fail(f->e, "a vector loop is malformed");
    return 0;
  }
  iota = rvk_has_iota(&k, in);
  top = riscv_new_label(f->e);
  done = riscv_new_label(f->e);
  if (top < 0 || done < 0 || !rvk_prologue(f, &k, in, done) ||
      !riscv_bind_label(f->e, top) || !rvk_trip(f, &k) ||
      !rvk_body(f, &k, in)) {
    return 0;
  }
  if (k.reduce ? !rvv(f, "%s v%d,v1,v%d", rvk_reduction(&k), RVK_ACC, RVK_ACC)
               : !rvv(f, "vse%d.v v%d,(%s)", k.sew, rvk_v(&k, 1),
                      rvk_r(rvk_base(0)))) {
    return 0;
  }
  if (!rvk_advance(f, &k, iota) ||
      !riscv_emit_branch(f->e, RISCV_OP_BNE, RVK_REM, RISCV_ZERO, top) ||
      !riscv_bind_label(f->e, done)) {
    return 0;
  }
  if (!k.reduce) {
    return 1;
  }
  return rvv(f, "vsetvli %s,zero,%s", rvk_r(RVK_VL), rvk_vtype(k.sew)) &&
         rvv(f, "vmv.x.s a0,v%d", RVK_ACC);
}

static int rvk_sum_trip(RvkOut *f, int wide, int sew) {
  if (wide) {
    return rvv(f, "vsetvli %s,%s,e32,m2,ta,ma", rvk_r(RVK_VL),
               rvk_r(RVK_REM)) &&
           rvv(f, "vle32.v v8,(a1)") &&
           rvv(f, "vsetvli zero,zero,e64,m4,ta,ma") &&
           rvv(f, "vsext.vf2 v4,v8") &&
           rvv(f, "vredsum.vs v%d,v4,v%d", RVK_ACC, RVK_ACC);
  }
  return rvv(f, "vsetvli %s,%s,e%d,m4,ta,ma", rvk_r(RVK_VL), rvk_r(RVK_REM),
             sew) &&
         rvv(f, "vle%d.v v4,(a1)", sew) &&
         rvv(f, "vfredosum.vs v%d,v4,v%d", RVK_ACC, RVK_ACC);
}

static int rvk_emit_sum(RvkOut *f, const IRInstruction *in) {
  int wide = in->op == IR_OP_SIMD_SUM_I32;
  int sew = in->op == IR_OP_SIMD_SUM_F32 ? 32 : 64;
  int top = riscv_new_label(f->e);
  int done = riscv_new_label(f->e);
  return top >= 0 && done >= 0 &&
         rvv(f, "vsetvli %s,zero,%s", rvk_r(RVK_VL), rvk_vtype(sew)) &&
         rvv(f, "vmv.s.x v%d,a2", RVK_ACC) &&
         riscv_emit_branch(f->e, RISCV_OP_BGE, RISCV_ZERO, RVK_REM, done) &&
         riscv_bind_label(f->e, top) && rvk_sum_trip(f, wide, sew) &&
         riscv_emit_i(f->e, RISCV_OP_SLLI, RVK_TMP, RVK_VL,
                      sew == 64 && !wide ? 3 : 2) &&
         riscv_emit_r(f->e, RISCV_OP_ADD, RISCV_A1, RISCV_A1, RVK_TMP) &&
         riscv_emit_r(f->e, RISCV_OP_SUB, RVK_REM, RVK_REM, RVK_VL) &&
         riscv_emit_branch(f->e, RISCV_OP_BNE, RVK_REM, RISCV_ZERO, top) &&
         riscv_bind_label(f->e, done) &&
         rvv(f, "vsetvli %s,zero,%s", rvk_r(RVK_VL), rvk_vtype(sew)) &&
         rvv(f, "vmv.x.s a0,v%d", RVK_ACC);
}

static int rvk_dot_trip(RvkOut *f, const IRInstruction *in) {
  if (in->op == IR_OP_SIMD_DOT_F32) {
    return rvv(f, "vsetvli %s,%s,e32,m4,ta,ma", rvk_r(RVK_VL),
               rvk_r(RVK_REM)) &&
           rvv(f, "vle32.v v8,(a1)") && rvv(f, "vle32.v v12,(a2)") &&
           rvv(f, "vfmul.vv v8,v8,v12") &&
           rvv(f, "vfredosum.vs v%d,v8,v%d", RVK_ACC, RVK_ACC);
  }
  if (in->op == IR_OP_SIMD_DOT_I32) {
    return rvv(f, "vsetvli %s,%s,e32,m2,ta,ma", rvk_r(RVK_VL),
               rvk_r(RVK_REM)) &&
           rvv(f, "vle32.v v8,(a1)") && rvv(f, "vle32.v v12,(a2)") &&
           rvv(f, "vwmul.vv v16,v8,v12") &&
           rvv(f, "vsetvli zero,zero,e64,m4,ta,ma") &&
           rvv(f, "vredsum.vs v%d,v16,v%d", RVK_ACC, RVK_ACC);
  }
  return rvv(f, "vsetvli %s,%s,e8,m1,ta,ma", rvk_r(RVK_VL), rvk_r(RVK_REM)) &&
         rvv(f, "vle8.v v8,(a1)") && rvv(f, "vle8.v v9,(a2)") &&
         rvv(f, in->is_unsigned ? "vwmulu.vv v10,v8,v9"
                                : "vwmul.vv v10,v8,v9") &&
         rvv(f, "vsetvli zero,zero,e32,m4,ta,ma") &&
         rvv(f, in->is_unsigned ? "vzext.vf2 v12,v10" : "vsext.vf2 v12,v10") &&
         rvv(f, "vredsum.vs v%d,v12,v%d", RVK_ACC, RVK_ACC);
}

static int rvk_emit_dot(RvkOut *f, const IRInstruction *in) {
  int sew = in->op == IR_OP_SIMD_DOT_I32 ? 64 : 32;
  int shift = in->op == IR_OP_SIMD_DOT_I8 ? 0 : 2;
  int top = riscv_new_label(f->e);
  int done = riscv_new_label(f->e);
  return top >= 0 && done >= 0 &&
         rvv(f, "vsetvli %s,zero,%s", rvk_r(RVK_VL), rvk_vtype(sew)) &&
         rvv(f, "vmv.s.x v%d,a3", RVK_ACC) &&
         riscv_emit_branch(f->e, RISCV_OP_BGE, RISCV_ZERO, RVK_REM, done) &&
         riscv_bind_label(f->e, top) && rvk_dot_trip(f, in) &&
         (shift == 0 ||
          riscv_emit_i(f->e, RISCV_OP_SLLI, RVK_TMP, RVK_VL, shift)) &&
         riscv_emit_r(f->e, RISCV_OP_ADD, RISCV_A1, RISCV_A1,
                      shift ? RVK_TMP : RVK_VL) &&
         riscv_emit_r(f->e, RISCV_OP_ADD, RISCV_A2, RISCV_A2,
                      shift ? RVK_TMP : RVK_VL) &&
         riscv_emit_r(f->e, RISCV_OP_SUB, RVK_REM, RVK_REM, RVK_VL) &&
         riscv_emit_branch(f->e, RISCV_OP_BNE, RVK_REM, RISCV_ZERO, top) &&
         riscv_bind_label(f->e, done) &&
         rvv(f, "vsetvli %s,zero,%s", rvk_r(RVK_VL), rvk_vtype(sew)) &&
         rvv(f, "vmv.x.s a0,v%d", RVK_ACC);
}

static int rvk_emit_fill(RvkOut *f, const IRInstruction *in) {
  RiscvEmit *e = f->e;
  int size = (int)in->arguments[0].int_value;
  int mode = (int)in->arguments[1].int_value;
  int shift = size == 1 ? 0 : size == 2 ? 1 : size == 4 ? 2 : 3;
  int top = riscv_new_label(e);
  int done = riscv_new_label(e);
  int ok = top >= 0 && done >= 0 &&
           riscv_emit_i(e, RISCV_OP_ADDI, RISCV_T3, RISCV_A3, 0) &&
           riscv_emit_branch(e, RISCV_OP_BGE, RISCV_A3, RISCV_A1, done) &&
           riscv_emit_r(e, RISCV_OP_SUB, RISCV_T1, RISCV_A1, RISCV_A3);
  if (!ok) {
    return 0;
  }
  if (mode == 0) {
    ok = riscv_emit_i(e, RISCV_OP_ADDI, RISCV_T3, RISCV_A1, 0) &&
         riscv_emit_r(e, RISCV_OP_ADD, RISCV_T2, RISCV_A3, RISCV_A4) &&
         (shift == 0 ||
          riscv_emit_i(e, RISCV_OP_SLLI, RISCV_T2, RISCV_T2, shift)) &&
         riscv_emit_r(e, RISCV_OP_ADD, RISCV_A0, RISCV_A0, RISCV_T2);
  } else {
    ok = (shift == 0 ||
          (riscv_emit_i(e, RISCV_OP_ADDI, RISCV_T1, RISCV_T1, size - 1) &&
           riscv_emit_i(e, RISCV_OP_SRLI, RISCV_T1, RISCV_T1, shift))) &&
         riscv_emit_i(e, RISCV_OP_SLLI, RISCV_T2, RISCV_T1, shift) &&
         riscv_emit_r(e, RISCV_OP_ADD, RISCV_T3, RISCV_A3, RISCV_T2) &&
         riscv_emit_r(e, RISCV_OP_ADD, RISCV_A0, RISCV_A0, RISCV_A3);
  }
  return ok && rvv(f, "vsetvli t0,zero,e%d,m8,ta,ma", 8 * size) &&
         rvv(f, "vmv.v.x v8,a2") && riscv_bind_label(e, top) &&
         rvv(f, "vsetvli t0,t1,e%d,m8,ta,ma", 8 * size) &&
         rvv(f, "vse%d.v v8,(a0)", 8 * size) &&
         (shift == 0 ||
          riscv_emit_i(e, RISCV_OP_SLLI, RISCV_T2, RISCV_T0, shift)) &&
         riscv_emit_r(e, RISCV_OP_ADD, RISCV_A0, RISCV_A0,
                      shift ? RISCV_T2 : RISCV_T0) &&
         riscv_emit_r(e, RISCV_OP_SUB, RISCV_T1, RISCV_T1, RISCV_T0) &&
         riscv_emit_branch(e, RISCV_OP_BNE, RISCV_T1, RISCV_ZERO, top) &&
         riscv_bind_label(e, done) &&
         riscv_emit_i(e, RISCV_OP_ADDI, RISCV_A0, RISCV_T3, 0);
}

static int rvk_read_vl(RiscvEmit *e, int rd) {
  RiscvInst inst;
  memset(&inst, 0, sizeof(inst));
  inst.op = RISCV_OP_CSRRS;
  inst.rd = rd;
  inst.rs1 = RISCV_ZERO;
  inst.csr = 0xc20;
  return riscv_emit(e, &inst);
}

static int rvk_affine_splat(RvkOut *f, const IROperand *op, int sew, int v,
                            int *next) {
  int reg = RVK_VAL;
  if (op->kind == IR_OPERAND_FLOAT) {
    RvkLoop k;
    memset(&k, 0, sizeof(k));
    k.sew = sew;
    if (!riscv_emit_load_imm(f->e, RVK_VAL, rvk_const_bits(&k, op))) {
      return 0;
    }
  } else {
    reg = (*next)++;
  }
  return rvv(f, "vmv.v.x v%d,%s", v, rvk_r(reg));
}

static int rvk_affine_setup(RvkOut *f, const IRInstruction *in, int sew,
                            int done) {
  RiscvEmit *e = f->e;
  int src = !rvk_absent(&in->arguments[1]);
  int alias = src && strcmp(in->lhs.name, in->rhs.name) != 0;
  int next = RISCV_A3;
  if (!rvv(f, "vsetvli %s,zero,e%d,m4,ta,ma", rvk_r(RVK_VL), sew) ||
      (src && !rvk_unit(&in->arguments[1]) &&
       !rvk_affine_splat(f, &in->arguments[1], sew, 16, &next)) ||
      (!rvk_absent(&in->arguments[2]) && !rvk_unit(&in->arguments[2]) &&
       !rvk_affine_splat(f, &in->arguments[2], sew, 20, &next)) ||
      (!rvk_absent(&in->arguments[3]) &&
       !rvk_affine_splat(f, &in->arguments[3], sew, 24, &next)) ||
      !riscv_emit_branch(e, RISCV_OP_BGE, RISCV_ZERO, RVK_REM, done) ||
      !riscv_emit_load_imm(e, RVK_CAP, 0)) {
    return 0;
  }
  return !alias ||
         (riscv_emit_r(e, RISCV_OP_SUB, RVK_TMP, RISCV_A2, RISCV_A1) &&
          riscv_emit_i(e, RISCV_OP_ADDI, RVK_TMP, RVK_TMP, -1) &&
          riscv_emit_i(e, RISCV_OP_SLLI, RVK_CAP, RVK_REM, sew == 32 ? 2 : 3) &&
          riscv_emit_i(e, RISCV_OP_ADDI, RVK_CAP, RVK_CAP, -1) &&
          riscv_emit_r(e, RISCV_OP_SLTU, RVK_CAP, RVK_TMP, RVK_CAP));
}

static int rvk_affine_math(RvkOut *f, const IRInstruction *in, int sew) {
  int src = !rvk_absent(&in->arguments[1]);
  int dst = !rvk_absent(&in->arguments[2]);
  int bias = !rvk_absent(&in->arguments[3]);
  int result = src ? 8 : dst ? 12 : 24;
  return (!src || rvv(f, "vle%d.v v8,(a1)", sew)) &&
         (!dst || rvv(f, "vle%d.v v12,(a2)", sew)) &&
         (!src || rvk_unit(&in->arguments[1]) ||
          rvv(f, "vfmul.vv v8,v8,v16")) &&
         (!dst || rvk_unit(&in->arguments[2]) ||
          rvv(f, "vfmul.vv v12,v12,v20")) &&
         (!src || !dst || rvv(f, "vfadd.vv v8,v8,v12")) &&
         (!bias || result == 24 ||
          rvv(f, "vfadd.vv v%d,v%d,v24", result, result)) &&
         rvv(f, "vse%d.v v%d,(a2)", sew, result);
}

static int rvk_emit_affine(RvkOut *f, const IRInstruction *in) {
  RiscvEmit *e = f->e;
  int sew = in->op == IR_OP_SIMD_AFFINE_MAP_F32 ? 32 : 64;
  int top = riscv_new_label(e);
  int keep = riscv_new_label(e);
  int done = riscv_new_label(e);
  return top >= 0 && keep >= 0 && done >= 0 &&
         rvk_affine_setup(f, in, sew, done) && riscv_bind_label(e, top) &&
         riscv_emit_i(e, RISCV_OP_ADDI, RVK_TMP, RVK_REM, 0) &&
         riscv_emit_branch(e, RISCV_OP_BEQ, RVK_CAP, RISCV_ZERO, keep) &&
         riscv_emit_load_imm(e, RVK_TMP, 1) && riscv_bind_label(e, keep) &&
         rvv(f, "vsetvli %s,%s,e%d,m4,ta,ma", rvk_r(RVK_VL), rvk_r(RVK_TMP),
             sew) &&
         rvk_affine_math(f, in, sew) &&
         riscv_emit_i(e, RISCV_OP_SLLI, RVK_TMP, RVK_VL, sew == 32 ? 2 : 3) &&
         riscv_emit_r(e, RISCV_OP_ADD, RISCV_A1, RISCV_A1, RVK_TMP) &&
         riscv_emit_r(e, RISCV_OP_ADD, RISCV_A2, RISCV_A2, RVK_TMP) &&
         riscv_emit_r(e, RISCV_OP_SUB, RVK_REM, RVK_REM, RVK_VL) &&
         riscv_emit_branch(e, RISCV_OP_BNE, RVK_REM, RISCV_ZERO, top) &&
         riscv_bind_label(e, done);
}

static int rvk_find_mask(RvkOut *f, const IRInstruction *in) {
  long long pred = in->arguments[0].int_value;
  int vv = in->arguments[2].int_value == 2;
  static const char *const vx[] = {"vmseq.vx v0,v8,a2", "vmsne.vx v0,v8,a2",
                                   "vmslt.vx v0,v8,a2", "vmsgt.vx v0,v8,a2",
                                   "vmsle.vx v0,v8,a2", "vmslt.vx v0,v8,a2"};
  static const char *const vvs[] = {"vmseq.vv v0,v8,v16", "vmsne.vv v0,v8,v16",
                                    "vmslt.vv v0,v8,v16", "vmslt.vv v0,v16,v8",
                                    "vmsle.vv v0,v8,v16", "vmsle.vv v0,v16,v8"};
  if (pred == 6) {
    return riscv_emit_load_imm(f->e, RVK_VAL, -97) &&
           rvv(f, "vor.vi v16,v8,0x20") &&
           rvv(f, "vadd.vx v16,v16,%s", rvk_r(RVK_VAL)) &&
           riscv_emit_load_imm(f->e, RVK_VAL, 25) &&
           rvv(f, "vmsleu.vx v1,v16,%s", rvk_r(RVK_VAL)) &&
           riscv_emit_load_imm(f->e, RVK_VAL, -48) &&
           rvv(f, "vadd.vx v16,v8,%s", rvk_r(RVK_VAL)) &&
           rvv(f, "vmsleu.vi v2,v16,9") &&
           riscv_emit_load_imm(f->e, RVK_VAL, 95) &&
           rvv(f, "vmseq.vx v3,v8,%s", rvk_r(RVK_VAL)) &&
           rvv(f, "vmor.mm v1,v1,v2") && rvv(f, "vmnor.mm v0,v1,v3");
  }
  if (vv) {
    return rvv(f, "%s", vvs[pred]);
  }
  return rvv(f, "%s", vx[pred]) &&
         (pred != 5 || rvv(f, "vmnand.mm v0,v0,v0"));
}

static int rvk_emit_find(RvkOut *f, const IRInstruction *in) {
  RiscvEmit *e = f->e;
  int byte = in->arguments[1].int_value == 1;
  int two = in->arguments[2].int_value == 2;
  int sew = byte ? 8 : 32;
  int shift = byte ? 0 : 2;
  int top = riscv_new_label(e);
  int found = riscv_new_label(e);
  int done = riscv_new_label(e);
  if (top < 0 || found < 0 || done < 0 ||
      !riscv_emit_i(e, RISCV_OP_ADDI, RVK_IDX, RISCV_A3, 0) ||
      !riscv_emit_load_imm(e, RISCV_A3, 0) ||
      !riscv_emit_branch(e, RISCV_OP_BGE, RVK_IDX, RISCV_A0, found) ||
      !riscv_emit_r(e, RISCV_OP_SUB, RVK_CAP, RISCV_A0, RVK_IDX) ||
      (shift && !riscv_emit_i(e, RISCV_OP_SLLI, RVK_TMP, RVK_IDX, shift)) ||
      !riscv_emit_r(e, RISCV_OP_ADD, RISCV_A1, RISCV_A1,
                    shift ? RVK_TMP : RVK_IDX) ||
      (two && !riscv_emit_r(e, RISCV_OP_ADD, RISCV_A2, RISCV_A2,
                            shift ? RVK_TMP : RVK_IDX)) ||
      !riscv_bind_label(e, top) ||
      !rvv(f, "vsetvli %s,%s,e%d,m2,ta,ma", rvk_r(RVK_VL), rvk_r(RVK_CAP),
           sew) ||
      !rvv(f, "vle%dff.v v8,(a1)", sew) ||
      (two && !rvv(f, "vle%dff.v v16,(a2)", sew)) ||
      !rvk_read_vl(e, RVK_VL) || !rvk_find_mask(f, in) ||
      !rvv(f, "vfirst.m a3,v0") ||
      !riscv_emit_branch(e, RISCV_OP_BGE, RISCV_A3, RISCV_ZERO, found) ||
      !riscv_emit_r(e, RISCV_OP_ADD, RVK_IDX, RVK_IDX, RVK_VL) ||
      (shift && !riscv_emit_i(e, RISCV_OP_SLLI, RVK_TMP, RVK_VL, shift)) ||
      !riscv_emit_r(e, RISCV_OP_ADD, RISCV_A1, RISCV_A1,
                    shift ? RVK_TMP : RVK_VL) ||
      (two && !riscv_emit_r(e, RISCV_OP_ADD, RISCV_A2, RISCV_A2,
                            shift ? RVK_TMP : RVK_VL)) ||
      !riscv_emit_r(e, RISCV_OP_SUB, RVK_CAP, RVK_CAP, RVK_VL) ||
      !riscv_emit_branch(e, RISCV_OP_BNE, RVK_CAP, RISCV_ZERO, top) ||
      !riscv_emit_jump(e, done) || !riscv_bind_label(e, found) ||
      !riscv_emit_r(e, RISCV_OP_ADD, RISCV_A0, RVK_IDX, RISCV_A3)) {
    return 0;
  }
  return riscv_bind_label(e, done);
}

static int rvk_is_dot(IROpcode op) {
  return op == IR_OP_SIMD_DOT_I8 || op == IR_OP_SIMD_DOT_I32 ||
         op == IR_OP_SIMD_DOT_F32;
}

static int rvk_emit_copy(RvkOut *f, const IRInstruction *in) {
  int size = (int)in->arguments[0].int_value;
  int shift = size == 1 ? 0 : size == 2 ? 1 : size == 4 ? 2 : 3;
  int wide = riscv_new_label(f->e);
  int slow = riscv_new_label(f->e);
  int done = riscv_new_label(f->e);
  RiscvEmit *e = f->e;
  return wide >= 0 && slow >= 0 && done >= 0 &&
         riscv_emit_branch(e, RISCV_OP_BGE, RISCV_ZERO, RISCV_A2, done) &&
         riscv_emit_i(e, RISCV_OP_SLLI, RISCV_T1, RISCV_A2, shift) &&
         riscv_emit_r(e, RISCV_OP_SUB, RISCV_T2, RISCV_A0, RISCV_A1) &&
         riscv_emit_branch(e, RISCV_OP_BLTU, RISCV_T2, RISCV_T1, slow) &&
         riscv_bind_label(e, wide) &&
         rvv(f, "vsetvli t0,t1,e8,m8,ta,ma") && rvv(f, "vle8.v v8,(a1)") &&
         rvv(f, "vse8.v v8,(a0)") &&
         riscv_emit_r(e, RISCV_OP_ADD, RISCV_A0, RISCV_A0, RISCV_T0) &&
         riscv_emit_r(e, RISCV_OP_ADD, RISCV_A1, RISCV_A1, RISCV_T0) &&
         riscv_emit_r(e, RISCV_OP_SUB, RISCV_T1, RISCV_T1, RISCV_T0) &&
         riscv_emit_branch(e, RISCV_OP_BNE, RISCV_T1, RISCV_ZERO, wide) &&
         riscv_emit_jump(e, done) && riscv_bind_label(e, slow) &&
         riscv_emit_load_imm(e, RISCV_T3, 1) &&
         rvv(f, "vsetvli t0,t3,e%d,m1,ta,ma", 8 * size) &&
         rvv(f, "vle%d.v v8,(a1)", 8 * size) &&
         rvv(f, "vse%d.v v8,(a0)", 8 * size) &&
         riscv_emit_i(e, RISCV_OP_ADDI, RISCV_A0, RISCV_A0, size) &&
         riscv_emit_i(e, RISCV_OP_ADDI, RISCV_A1, RISCV_A1, size) &&
         riscv_emit_i(e, RISCV_OP_ADDI, RISCV_A2, RISCV_A2, -1) &&
         riscv_emit_branch(e, RISCV_OP_BNE, RISCV_A2, RISCV_ZERO, slow) &&
         riscv_bind_label(e, done);
}

#define RVK_CALL_PREFIX "__mettle_rvv_"

static IRInstruction *rvk_kernels;
static size_t rvk_kernel_count;
static size_t rvk_kernel_cap;

static int rvk_call_index(const char *name) {
  size_t n = strlen(RVK_CALL_PREFIX);
  long index = 0;
  const char *p;
  if (!name || strncmp(name, RVK_CALL_PREFIX, n) != 0 || !name[n]) {
    return -1;
  }
  for (p = name + n; *p; p++) {
    if (*p < '0' || *p > '9' || index > 100000000L) {
      return -1;
    }
    index = index * 10 + (*p - '0');
  }
  return index < (long)rvk_kernel_count ? (int)index : -1;
}

int riscv_vector_call(const char *name) { return rvk_call_index(name) >= 0; }

static int rvk_emit_kernel(RiscvEmit *e, int xlen, const IRInstruction *in);

int riscv_vector_call_emit(RiscvEmit *e, int xlen, const char *name) {
  int index = rvk_call_index(name);
  if (index < 0) {
    riscv_fail(e, "'%s' is not a vector loop", name ? name : "?");
    return 0;
  }
  return rvk_emit_kernel(e, xlen, &rvk_kernels[index]);
}

static int rvk_emit_kernel(RiscvEmit *e, int xlen, const IRInstruction *in) {
  RvkOut out;
  out.e = e;
  out.xlen = xlen;
  if (in->op == IR_OP_SIMD_VLOOP_I32 || in->op == IR_OP_SIMD_VLOOP_F64) {
    return rvk_emit_vloop(&out, in);
  }
  if (in->op == IR_OP_SIMD_LANES) {
    return riscv_lanes_emit(e, xlen, in);
  }
  if (in->op == IR_OP_SIMD_COPY) {
    return rvk_emit_copy(&out, in);
  }
  if (rvk_is_dot(in->op)) {
    return rvk_emit_dot(&out, in);
  }
  if (in->op == IR_OP_SIMD_FILL) {
    return rvk_emit_fill(&out, in);
  }
  if (in->op == IR_OP_SIMD_AFFINE_MAP_F32 ||
      in->op == IR_OP_SIMD_AFFINE_MAP_F64) {
    return rvk_emit_affine(&out, in);
  }
  if (in->op == IR_OP_SIMD_FIND) {
    return rvk_emit_find(&out, in);
  }
  return rvk_emit_sum(&out, in);
}

static int rvk_keep(const IRInstruction *in) {
  if (rvk_kernel_count == rvk_kernel_cap) {
    size_t cap = rvk_kernel_cap ? 2 * rvk_kernel_cap : 16;
    IRInstruction *grown = realloc(rvk_kernels, cap * sizeof(*grown));
    if (!grown) {
      return -1;
    }
    rvk_kernels = grown;
    rvk_kernel_cap = cap;
  }
  rvk_kernels[rvk_kernel_count] = *in;
  return (int)rvk_kernel_count++;
}

static int rvk_call_args(const IRInstruction *in, IROperand *args) {
  RvkLoop k;
  int n = 0;
  int j;
  if (in->op == IR_OP_SIMD_LANES) {
    return riscv_lanes_args(in, args);
  }
  if (in->op == IR_OP_SIMD_COPY) {
    args[n++] = ir_operand_copy(&in->dest);
    args[n++] = ir_operand_copy(&in->lhs);
    args[n++] = ir_operand_copy(&in->rhs);
    return n;
  }
  if (in->op == IR_OP_SIMD_FILL) {
    args[n++] = ir_operand_copy(&in->lhs);
    args[n++] = ir_operand_copy(&in->rhs);
    args[n++] = ir_operand_copy(&in->arguments[2]);
    args[n++] = ir_operand_copy(&in->arguments[3]);
    args[n++] = ir_operand_copy(&in->arguments[4]);
    return n;
  }
  if (in->op == IR_OP_SIMD_AFFINE_MAP_F32 ||
      in->op == IR_OP_SIMD_AFFINE_MAP_F64) {
    args[n++] = ir_operand_copy(&in->arguments[0]);
    args[n++] = ir_operand_copy(&in->lhs);
    args[n++] = ir_operand_copy(&in->rhs);
    for (j = 1; j < 4; j++) {
      if (in->arguments[j].kind != IR_OPERAND_FLOAT) {
        args[n++] = ir_operand_copy(&in->arguments[j]);
      }
    }
    return n;
  }
  if (in->op == IR_OP_SIMD_FIND) {
    args[n++] = ir_operand_copy(&in->lhs);
    args[n++] = ir_operand_copy(&in->rhs);
    args[n++] = ir_operand_copy(&in->arguments[3]);
    args[n++] = in->argument_count > 4 ? ir_operand_copy(&in->arguments[4])
                                       : ir_operand_int(0);
    return n;
  }
  if (rvk_is_dot(in->op)) {
    args[n++] = ir_operand_copy(&in->arguments[0]);
    args[n++] = ir_operand_copy(&in->lhs);
    args[n++] = ir_operand_copy(&in->rhs);
    args[n++] = ir_operand_copy(&in->dest);
    return n;
  }
  if (in->op != IR_OP_SIMD_VLOOP_I32 && in->op != IR_OP_SIMD_VLOOP_F64) {
    args[n++] = ir_operand_copy(&in->rhs);
    args[n++] = ir_operand_copy(&in->lhs);
    args[n++] = ir_operand_copy(&in->dest);
    return n;
  }
  if (!rvk_decode(&k, in)) {
    return -1;
  }
  args[n++] = ir_operand_copy(&in->lhs);
  for (j = 0; j < k.n_dist; j++) {
    args[n++] = ir_operand_copy(k.dist[j]);
  }
  for (j = 0; j < k.n_scalars; j++) {
    args[n++] = ir_operand_copy(&in->arguments[k.scalars_off + j]);
  }
  if (k.reduce) {
    args[n++] = ir_operand_copy(&in->dest);
  }
  return n;
}

static int rvk_reduces(const IRInstruction *in) {
  if (in->op == IR_OP_SIMD_COPY || in->op == IR_OP_SIMD_AFFINE_MAP_F32 ||
      in->op == IR_OP_SIMD_AFFINE_MAP_F64) {
    return 0;
  }
  if (in->op == IR_OP_SIMD_FILL) {
    return in->dest.kind == IR_OPERAND_SYMBOL;
  }
  return (in->op != IR_OP_SIMD_VLOOP_I32 && in->op != IR_OP_SIMD_VLOOP_F64) ||
         in->arguments[0].int_value != 0;
}

static const char *rvk_declared(const IRFunction *fn, const IROperand *op) {
  size_t i;
  for (i = 0; op->name && i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    if (in->op == IR_OP_DECLARE_LOCAL && in->dest.name && in->text &&
        strcmp(in->dest.name, op->name) == 0) {
      return in->text;
    }
  }
  return "int64";
}

static MtlcType *rvk_result_type(const IRProgram *prog, const IRFunction *fn,
                                 const IRInstruction *in) {
  const char *name = "int32";
  if (in->op == IR_OP_SIMD_LANES || in->op == IR_OP_SIMD_FILL) {
    name = rvk_declared(fn, &in->dest);
  } else if (in->op == IR_OP_SIMD_SUM_I32 || in->op == IR_OP_SIMD_DOT_I32) {
    name = "int64";
  } else if (in->op == IR_OP_SIMD_DOT_I8 || in->op == IR_OP_SIMD_FIND) {
    name = "int32";
  } else if (in->op == IR_OP_SIMD_SUM_F32 || in->op == IR_OP_SIMD_DOT_F32 ||
             (in->op == IR_OP_SIMD_VLOOP_F64 && in->float_bits == 32)) {
    name = "float32";
  } else if (in->op != IR_OP_SIMD_VLOOP_I32) {
    name = "float64";
  }
  return ir_program_lookup_type(prog, name);
}

static int rvk_replace(const IRProgram *prog, IRFunction *fn, size_t at) {
  IRInstruction call;
  IROperand args[8];
  MtlcType *types[8];
  char name[40];
  int n = rvk_call_args(&fn->instructions[at], args);
  int index;
  int ok;
  int j;
  if (n < 0) {
    return 0;
  }
  memset(&call, 0, sizeof(call));
  call.op = IR_OP_CALL;
  call.arguments = args;
  call.argument_count = (size_t)n;
  call.location = fn->instructions[at].location;
  call.dest = rvk_reduces(&fn->instructions[at])
                  ? ir_operand_copy(&fn->instructions[at].dest)
                  : ir_operand_none();
  call.value_type = rvk_result_type(prog, fn, &fn->instructions[at]);
  if (rvk_xlen == 32) {
    for (j = 0; j < n; j++) {
      types[j] = ir_program_lookup_type(prog, "int32");
    }
    call.argument_types = types;
  }
  index = rvk_keep(&fn->instructions[at]);
  snprintf(name, sizeof(name), RVK_CALL_PREFIX "%d", index);
  call.text = name;
  ok = index >= 0 && ir_function_insert_instruction(fn, at, &call);
  for (j = 0; j < n; j++) {
    ir_operand_destroy(&args[j]);
  }
  ir_operand_destroy(&call.dest);
  if (!ok) {
    return 0;
  }
  memmove(&fn->instructions[at + 1], &fn->instructions[at + 2],
          (fn->instruction_count - at - 2) * sizeof(IRInstruction));
  fn->instruction_count--;
  return 1;
}

static int rvk_args_fit(const IRInstruction *in) {
  RvkLoop k;
  if (in->op != IR_OP_SIMD_VLOOP_I32 && in->op != IR_OP_SIMD_VLOOP_F64) {
    return 1;
  }
  return rvk_decode(&k, in) &&
         1 + k.n_dist + k.n_scalars + (k.reduce ? 1 : 0) <= 8;
}

static char rvk_why[200];

const char *riscv_ir_vector_error(void) { return rvk_why; }

int riscv_ir_vector_calls(IRProgram *prog, int xlen) {
  size_t f;
  rvk_xlen = xlen;
  rvk_why[0] = '\0';
  for (f = 0; prog && f < prog->function_count; f++) {
    IRFunction *fn = prog->functions[f];
    int fresh = 0;
    size_t i;
    rvk_fn = fn;
    for (i = 0; fn && i < fn->instruction_count; i++) {
      char why[160];
      int fits;
      if (!rvk_kernel(fn->instructions[i].op)) {
        continue;
      }
      fits = rvk_ok(&fn->instructions[i]) && rvk_args_fit(&fn->instructions[i]);
      if (fits) {
        if (!rvk_replace(prog, fn, i)) {
          snprintf(rvk_why, sizeof(rvk_why),
                   "a vector loop could not be prepared");
          return 0;
        }
        continue;
      }
      why[0] = '\0';
      if (!ir_scalarize_instruction(fn, i, &fresh, why, sizeof(why))) {
        snprintf(rvk_why, sizeof(rvk_why),
                 "in '%s' a loop became %s, which neither the vector lowering "
                 "nor the scalar fallback handles: %s",
                 fn->name ? fn->name : "?",
                 ir_opcode_name(fn->instructions[i].op),
                 why[0] ? why : "out of memory");
        return 0;
      }
      i--;
    }
  }
  return 1;
}
