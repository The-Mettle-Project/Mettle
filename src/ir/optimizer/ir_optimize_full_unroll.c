#include "ir_optimize_internal.h"
#include "../../common.h"

#include <ctype.h>

#define IR_FULL_UNROLL_MAX_TRIPS 4096
#define IR_FULL_UNROLL_MAX_COPIED 65536
#define IR_FULL_UNROLL_ARRAY_TRIPS 64
#define IR_FULL_UNROLL_ARRAY_COPIED 8192
#define IR_FULL_UNROLL_SMALL_TRIPS 32
#define IR_FULL_UNROLL_SMALL_COPIED 512
#define IR_FULL_UNROLL_FUNCTION_CAP 200000

typedef struct {
  size_t marker;
  int factor;
  size_t header;
  size_t branch;
  size_t increment;
  size_t back_jump;
  size_t end_label;
  const char *counter;
  long long start;
  long long step;
  long long limit;
  const char *op;
  int is_unsigned;
  long long trips;
  size_t body_size;
  int nested_loop;
  int has_exit;
  int touches_local_array;
} IRFullLoop;

static MTLC_THREAD_LOCAL int g_device_code;

void ir_optimize_set_device_code(int enabled) { g_device_code = enabled; }

int ir_optimize_device_code(void) { return g_device_code; }

static int ir_fu_is_branch(const IRInstruction *in) {
  return in->op == IR_OP_JUMP || in->op == IR_OP_BRANCH_ZERO ||
         in->op == IR_OP_BRANCH_EQ;
}

static int ir_fu_marker_factor(const IRInstruction *in) {
  size_t prefix = strlen(IR_UNROLL_MARKER_PREFIX);
  if (in->op != IR_OP_NOP || !in->text ||
      strncmp(in->text, IR_UNROLL_MARKER_PREFIX, prefix) != 0) {
    return 0;
  }
  if (strcmp(in->text + prefix, "full") == 0) {
    return -1;
  }
  return atoi(in->text + prefix);
}

static size_t ir_fu_prev_non_nop(const IRFunction *function, size_t index) {
  while (index > 0) {
    index--;
    if (function->instructions[index].op != IR_OP_NOP) {
      return index;
    }
  }
  return (size_t)-1;
}

static int ir_fu_ends_straight_line(const IRInstruction *in) {
  return in->op == IR_OP_LABEL || ir_fu_is_branch(in) ||
         in->op == IR_OP_RETURN;
}

static void ir_fu_find_marker(const IRFunction *function, IRFullLoop *loop) {
  loop->marker = (size_t)-1;
  loop->factor = 0;
  for (size_t i = loop->header; i > 0;) {
    i--;
    const IRInstruction *in = &function->instructions[i];
    if (ir_fu_ends_straight_line(in)) {
      return;
    }
    int factor = ir_fu_marker_factor(in);
    if (factor != 0) {
      loop->marker = i;
      loop->factor = factor;
      return;
    }
  }
}

static int ir_fu_label_after(const IRFunction *function, size_t from,
                             size_t *out) {
  for (size_t i = from; i < function->instruction_count; i++) {
    const IRInstruction *in = &function->instructions[i];
    if (in->op == IR_OP_LABEL) {
      *out = i;
      return 1;
    }
    if (ir_fu_ends_straight_line(in)) {
      return 0;
    }
  }
  return 0;
}

static int ir_fu_find_start(const IRFunction *function, IRFullLoop *loop) {
  for (size_t i = loop->header; i > 0;) {
    i--;
    const IRInstruction *in = &function->instructions[i];
    if (ir_fu_ends_straight_line(in)) {
      return 0;
    }
    if (in->op == IR_OP_DECLARE_LOCAL &&
        ir_operand_is_symbol_named(&in->dest, loop->counter)) {
      return 0;
    }
    if (!ir_instruction_writes_destination(in) ||
        !ir_operand_is_symbol_named(&in->dest, loop->counter)) {
      continue;
    }
    if (in->op != IR_OP_ASSIGN || in->lhs.kind != IR_OPERAND_INT) {
      return 0;
    }
    loop->start = in->lhs.int_value;
    return 1;
  }
  return 0;
}

static const char *ir_fu_flip(const char *op) {
  if (strcmp(op, "<") == 0) return ">";
  if (strcmp(op, "<=") == 0) return ">=";
  if (strcmp(op, ">") == 0) return "<";
  if (strcmp(op, ">=") == 0) return "<=";
  if (strcmp(op, "!=") == 0) return "!=";
  return NULL;
}

static int ir_fu_parse_compare(const IRFunction *function, size_t compare,
                               IRFullLoop *loop, const char **reason) {
  const IRInstruction *in = &function->instructions[compare];
  if (in->op != IR_OP_BINARY || in->is_float || !in->text ||
      !ir_operand_is_temp(&in->dest) || !ir_fu_flip(in->text)) {
    return 0;
  }
  const IROperand *counter = &in->lhs;
  const IROperand *limit = &in->rhs;
  loop->op = in->text;
  if (!ir_operand_is_symbol(counter)) {
    counter = &in->rhs;
    limit = &in->lhs;
    loop->op = ir_fu_flip(in->text);
  }
  if (!ir_operand_is_symbol(counter)) {
    return 0;
  }
  loop->counter = counter->name;
  loop->is_unsigned = in->is_unsigned;
  if (limit->kind != IR_OPERAND_INT) {
    *reason = "its trip count is not known while compiling";
    return 0;
  }
  loop->limit = limit->int_value;
  return 1;
}

static int ir_fu_parse_step(const IRInstruction *in, const char *counter,
                            long long *step) {
  if (in->op != IR_OP_BINARY || in->is_float || !in->text ||
      !ir_operand_is_symbol_named(&in->lhs, counter) ||
      in->rhs.kind != IR_OPERAND_INT || in->rhs.int_value == 0) {
    return 0;
  }
  if (strcmp(in->text, "+") == 0) {
    *step = in->rhs.int_value;
    return 1;
  }
  if (strcmp(in->text, "-") == 0) {
    *step = -in->rhs.int_value;
    return 1;
  }
  return 0;
}

static int ir_fu_parse_increment(const IRFunction *function, IRFullLoop *loop) {
  size_t at = ir_fu_prev_non_nop(function, loop->back_jump);
  if (at == (size_t)-1 || at <= loop->branch) {
    return 0;
  }
  const IRInstruction *in = &function->instructions[at];
  if (!ir_operand_is_symbol_named(&in->dest, loop->counter)) {
    return 0;
  }
  loop->increment = at;
  if (in->op == IR_OP_BINARY) {
    return ir_fu_parse_step(in, loop->counter, &loop->step);
  }
  if (in->op != IR_OP_ASSIGN || !ir_operand_is_temp(&in->lhs)) {
    return 0;
  }
  for (size_t i = at; i > loop->branch + 1;) {
    i--;
    const IRInstruction *producer = &function->instructions[i];
    if (ir_instruction_writes_destination(producer) &&
        ir_operand_is_temp_named(&producer->dest, in->lhs.name)) {
      return ir_fu_parse_step(producer, loop->counter, &loop->step);
    }
  }
  return 0;
}

static long long ir_fu_ceil_div(long long span, long long step) {
  return (span + step - 1) / step;
}

static int ir_fu_trip_count(IRFullLoop *loop) {
  long long s = loop->start;
  long long l = loop->limit;
  long long step = loop->step;
  const long long bound = 1LL << 40;
  if (s > bound || s < -bound || l > bound || l < -bound) return 0;
  if (loop->is_unsigned && (s < 0 || l < 0)) return 0;
  const char *op = loop->op;
  if (strcmp(op, "!=") == 0) {
    if ((l - s) % step != 0 || (l - s) / step < 0) return 0;
    loop->trips = (l - s) / step;
    return 1;
  }
  int up = op[0] == '<';
  if ((up && step < 0) || (!up && step > 0)) return 0;
  long long span = up ? l - s : s - l;
  long long stride = up ? step : -step;
  if (op[1] == '=') span++;
  loop->trips = span <= 0 ? 0 : ir_fu_ceil_div(span, stride);
  return 1;
}

static int ir_fu_parse_shape(const IRFunction *function, size_t header,
                             IRFullLoop *loop, const char **reason) {
  const IRInstruction *label = &function->instructions[header];
  size_t compare = 0;
  size_t branch = 0;
  memset(loop, 0, sizeof(*loop));
  loop->header = header;
  if (label->op != IR_OP_LABEL || !label->text ||
      !ir_find_next_non_nop(function, header + 1, &compare) ||
      !ir_find_next_non_nop(function, compare + 1, &branch)) {
    return 0;
  }
  const IRInstruction *test = &function->instructions[branch];
  if (test->op != IR_OP_BRANCH_ZERO || !test->text ||
      !ir_operand_is_temp_named(&test->lhs,
                                function->instructions[compare].dest.name)) {
    return 0;
  }
  loop->branch = branch;
  loop->end_label = (size_t)-1;
  for (size_t i = branch + 1; i < function->instruction_count; i++) {
    const IRInstruction *in = &function->instructions[i];
    if (in->op == IR_OP_LABEL && in->text && strcmp(in->text, test->text) == 0) {
      loop->end_label = i;
      break;
    }
  }
  if (loop->end_label == (size_t)-1) return 0;
  loop->back_jump = ir_fu_prev_non_nop(function, loop->end_label);
  if (loop->back_jump == (size_t)-1 || loop->back_jump <= branch) return 0;
  const IRInstruction *back = &function->instructions[loop->back_jump];
  if (back->op != IR_OP_JUMP || !back->text ||
      strcmp(back->text, label->text) != 0) {
    return 0;
  }
  ir_fu_find_marker(function, loop);
  if (!ir_fu_parse_compare(function, compare, loop, reason)) return 0;
  if (!ir_fu_find_start(function, loop)) {
    *reason = "its counter does not start at a value known while compiling";
    return 0;
  }
  if (!ir_fu_parse_increment(function, loop)) {
    *reason = "its counter does not step by a constant";
    return 0;
  }
  if (!ir_fu_trip_count(loop)) {
    *reason = "its trip count is not known while compiling";
    return 0;
  }
  return 1;
}

static int ir_fu_operand_has_label(const IRInstruction *in) {
  if (in->lhs.kind == IR_OPERAND_LABEL || in->rhs.kind == IR_OPERAND_LABEL ||
      in->dest.kind == IR_OPERAND_LABEL) {
    return 1;
  }
  for (size_t a = 0; a < in->argument_count; a++) {
    if (in->arguments[a].kind == IR_OPERAND_LABEL) return 1;
  }
  return 0;
}

static int ir_fu_op_copyable(const IRInstruction *in) {
  switch (in->op) {
  case IR_OP_ADDRESS_SPACE_ALLOC:
  case IR_OP_GPU_LAUNCH:
  case IR_OP_PHI:
    return 0;
  case IR_OP_TENSOR_TRANSFER:
  case IR_OP_TENSOR_MMA:
  case IR_OP_TENSOR_MATMUL:
  case IR_OP_TENSOR_EPILOGUE:
  case IR_OP_TENSOR_COMMIT:
  case IR_OP_TENSOR_SCALE_ROWS:
    return in->tensor_residency_role == IR_TENSOR_RESIDENCY_NONE;
  default:
    return !ir_fu_operand_has_label(in);
  }
}

static int ir_fu_writes_counter(const IRInstruction *in, const char *counter) {
  if (in->op == IR_OP_ROTATE_ADD) {
    return ir_operand_is_symbol_named(&in->lhs, counter) ||
           ir_operand_is_symbol_named(&in->rhs, counter);
  }
  return ir_instruction_writes_destination(in) &&
         ir_operand_is_symbol_named(&in->dest, counter);
}

typedef struct {
  IRNameIndex headers;
  IRNameIndex arrays;
} IRFuScan;

static void ir_fu_scan_destroy(IRFuScan *scan) {
  ir_name_index_destroy(&scan->headers);
  ir_name_index_destroy(&scan->arrays);
}

static int ir_fu_is_array_storage(const IRInstruction *in) {
  if (!ir_operand_is_symbol(&in->dest)) return 0;
  if (in->op == IR_OP_DECLARE_LOCAL) {
    return in->text && strchr(in->text, '[') != NULL;
  }
  return in->op == IR_OP_ADDRESS_SPACE_ALLOC &&
         in->address_space == MTLC_ADDRESS_SPACE_PRIVATE;
}

static size_t ir_fu_array_slots(const IRInstruction *in) {
  if (in->op == IR_OP_ADDRESS_SPACE_ALLOC) {
    return (size_t)in->rhs.int_value;
  }
  const MtlcType *scalar = in->value_type;
  if (!scalar || scalar->kind != MTLC_TYPE_ARRAY) return (size_t)-1;
  while (scalar->kind == MTLC_TYPE_ARRAY && scalar->base_type) {
    scalar = scalar->base_type;
  }
  if (scalar->kind == MTLC_TYPE_ARRAY || scalar->size == 0) return (size_t)-1;
  return in->value_type->size / scalar->size;
}

typedef struct {
  IRNameIndex decls;
  IRNameIndex counters;
  IRNameIndex affine;
  IRNameIndex addresses;
  unsigned char *bad;
} IRFuArrays;

static void ir_fu_arrays_destroy(IRFuArrays *a) {
  ir_name_index_destroy(&a->decls);
  ir_name_index_destroy(&a->counters);
  ir_name_index_destroy(&a->affine);
  ir_name_index_destroy(&a->addresses);
  free(a->bad);
}

static int ir_fu_operand_affine(const IRFuArrays *a, const IROperand *o) {
  return o->kind == IR_OPERAND_NONE || o->kind == IR_OPERAND_INT ||
         (o->kind == IR_OPERAND_SYMBOL &&
          ir_name_index_find(&a->counters, o->name, NULL)) ||
         (o->kind == IR_OPERAND_TEMP &&
          ir_name_index_find(&a->affine, o->name, NULL));
}

static int ir_fu_affine_def(const IRFuArrays *a, const IRInstruction *in) {
  int arith = in->op == IR_OP_BINARY && !in->is_float && in->text &&
              (strcmp(in->text, "+") == 0 || strcmp(in->text, "-") == 0 ||
               strcmp(in->text, "*") == 0 || strcmp(in->text, "<<") == 0);
  return (arith || in->op == IR_OP_ASSIGN || in->op == IR_OP_CAST) &&
         ir_fu_operand_affine(a, &in->lhs) && ir_fu_operand_affine(a, &in->rhs);
}

static int ir_fu_array_base(const IRFuArrays *a, const IROperand *o,
                            size_t *decl) {
  if (o->kind == IR_OPERAND_TEMP) {
    return ir_name_index_find(&a->addresses, o->name, decl);
  }
  return o->kind == IR_OPERAND_SYMBOL &&
         ir_name_index_find(&a->decls, o->name, decl);
}

static void ir_fu_mark_operand(IRFuArrays *a, const IROperand *o) {
  size_t decl = 0;
  if (o->name && ir_fu_array_base(a, o, &decl)) {
    a->bad[decl] = 1;
  }
}

static int ir_fu_array_step(IRFuArrays *a, const IRInstruction *in) {
  size_t decl = 0;
  if (in->op == IR_OP_ADDRESS_OF && ir_operand_is_temp(&in->dest) &&
      ir_operand_is_symbol(&in->lhs) &&
      ir_name_index_find(&a->decls, in->lhs.name, &decl)) {
    ir_name_index_insert(&a->addresses, in->dest.name, decl);
    return 1;
  }
  if (in->op == IR_OP_BINARY && in->text && strcmp(in->text, "+") == 0 &&
      ir_operand_is_temp(&in->dest) && in->lhs.name &&
      ir_fu_array_base(a, &in->lhs, &decl)) {
    if (!ir_fu_operand_affine(a, &in->rhs)) a->bad[decl] = 1;
    ir_name_index_insert(&a->addresses, in->dest.name, decl);
    ir_fu_mark_operand(a, &in->rhs);
    return 1;
  }
  if (in->op == IR_OP_LOAD) {
    ir_fu_mark_operand(a, &in->dest);
    return 1;
  }
  if (in->op == IR_OP_STORE) {
    ir_fu_mark_operand(a, &in->lhs);
    return 1;
  }
  return in->op == IR_OP_DECLARE_LOCAL || in->op == IR_OP_ADDRESS_SPACE_ALLOC;
}

static void ir_fu_array_visit(IRFuArrays *a, const IRInstruction *in) {
  if (!ir_fu_array_step(a, in)) {
    ir_fu_mark_operand(a, &in->dest);
    ir_fu_mark_operand(a, &in->lhs);
    ir_fu_mark_operand(a, &in->rhs);
    for (size_t k = 0; k < in->argument_count; k++) {
      ir_fu_mark_operand(a, &in->arguments[k]);
    }
  }
  if (ir_instruction_writes_destination(in) && ir_operand_is_temp(&in->dest) &&
      ir_fu_affine_def(a, in)) {
    ir_name_index_insert(&a->affine, in->dest.name, 0);
  }
}

static void ir_fu_note_counters(const IRFunction *function,
                                const IRNameIndex *headers, IRFuArrays *a) {
  for (size_t i = 0; i < function->instruction_count; i++) {
    const IRInstruction *in = &function->instructions[i];
    size_t at = 0;
    IRFullLoop loop;
    const char *reason = NULL;
    if (in->op != IR_OP_LABEL || !in->text ||
        !ir_name_index_find(headers, in->text, &at) || at != i ||
        !ir_fu_parse_shape(function, i, &loop, &reason) ||
        loop.trips > IR_FULL_UNROLL_ARRAY_TRIPS ||
        (loop.factor > 0 && loop.factor < loop.trips)) {
      continue;
    }
    ir_name_index_insert(&a->counters, loop.counter, i);
  }
}

static int ir_fu_find_arrays(const IRFunction *function, IRFuScan *scan) {
  IRFuArrays a;
  size_t n = function->instruction_count;
  memset(&a, 0, sizeof(a));
  a.bad = (unsigned char *)calloc(n + 1, 1);
  if (!a.bad || !ir_name_index_init(&a.decls, n) ||
      !ir_name_index_init(&a.counters, n) || !ir_name_index_init(&a.affine, n) ||
      !ir_name_index_init(&a.addresses, n)) {
    ir_fu_arrays_destroy(&a);
    return 0;
  }
  for (size_t i = 0; i < n; i++) {
    const IRInstruction *in = &function->instructions[i];
    size_t first = 0;
    if (!ir_fu_is_array_storage(in)) continue;
    if (ir_name_index_find(&a.decls, in->dest.name, &first)) {
      a.bad[first] = 1;
      continue;
    }
    ir_name_index_insert(&a.decls, in->dest.name, i);
    a.bad[i] = ir_fu_array_slots(in) > IR_SROA_MAX_SLOTS;
  }
  ir_fu_note_counters(function, &scan->headers, &a);
  for (size_t i = 0; i < n; i++) {
    ir_fu_array_visit(&a, &function->instructions[i]);
  }
  for (size_t i = 0; i < n; i++) {
    const IRInstruction *in = &function->instructions[i];
    size_t first = 0;
    if (ir_fu_is_array_storage(in) && !a.bad[i] &&
        ir_name_index_find(&a.decls, in->dest.name, &first) && first == i) {
      ir_name_index_insert(&scan->arrays, in->dest.name, i);
    }
  }
  ir_fu_arrays_destroy(&a);
  return 1;
}

static int ir_fu_scan_init(const IRFunction *function, IRFuScan *scan) {
  IRNameIndex labels;
  size_t n = function->instruction_count;
  memset(scan, 0, sizeof(*scan));
  if (!ir_name_index_init(&labels, n) ||
      !ir_name_index_init(&scan->headers, n) ||
      !ir_name_index_init(&scan->arrays, n)) {
    ir_name_index_destroy(&labels);
    ir_fu_scan_destroy(scan);
    return 0;
  }
  for (size_t i = 0; i < n; i++) {
    const IRInstruction *in = &function->instructions[i];
    if (in->op == IR_OP_LABEL && in->text) {
      ir_name_index_insert(&labels, in->text, i);
    }
  }
  for (size_t i = 0; i < n; i++) {
    const IRInstruction *in = &function->instructions[i];
    size_t target = 0;
    if (in->op == IR_OP_JUMP && in->text &&
        ir_name_index_find(&labels, in->text, &target) && target < i) {
      ir_name_index_insert(&scan->headers, in->text, target);
    }
  }
  ir_name_index_destroy(&labels);
  if (!ir_fu_find_arrays(function, scan)) {
    ir_fu_scan_destroy(scan);
    return 0;
  }
  return 1;
}

static void ir_fu_note_array_touch(const IRFuScan *scan,
                                   const IRInstruction *in, IRFullLoop *loop) {
  const IROperand *ops[3] = {&in->dest, &in->lhs, &in->rhs};
  for (size_t o = 0; o < 3 && !loop->touches_local_array; o++) {
    if (ir_operand_is_symbol(ops[o]) &&
        ir_name_index_find(&scan->arrays, ops[o]->name, NULL)) {
      loop->touches_local_array = 1;
    }
  }
}

static int ir_fu_collect_body_labels(const IRFunction *function,
                                     const IRFullLoop *loop,
                                     IRNameIndex *labels) {
  if (!ir_name_index_init(labels, loop->back_jump - loop->branch + 1)) {
    return 0;
  }
  for (size_t i = loop->branch + 1; i < loop->back_jump; i++) {
    const IRInstruction *in = &function->instructions[i];
    if (in->op == IR_OP_LABEL && in->text) {
      ir_name_index_insert(labels, in->text, i);
    }
  }
  return 1;
}

static int ir_fu_branches_stay_inside(const IRFunction *function,
                                      IRFullLoop *loop,
                                      const IRNameIndex *labels,
                                      const char **reason) {
  const char *header = function->instructions[loop->header].text;
  for (size_t i = 0; i < function->instruction_count; i++) {
    const IRInstruction *in = &function->instructions[i];
    if (!ir_fu_is_branch(in) || !in->text || i == loop->back_jump ||
        i == loop->branch) {
      continue;
    }
    int inside = i > loop->branch && i < loop->back_jump;
    size_t target = 0;
    int to_body = ir_name_index_find(labels, in->text, &target);
    if (inside && !to_body && strcmp(in->text, header) == 0) {
      *reason = "its body jumps back to the loop test";
      return 0;
    }
    if (inside && !to_body) {
      loop->has_exit = 1;
    }
    if (!inside && (to_body || strcmp(in->text, header) == 0)) {
      *reason = "code outside the loop jumps into it";
      return 0;
    }
    if (inside && target < i) {
      loop->nested_loop = 1;
    }
  }
  return 1;
}

static int ir_fu_asm_defines_label(const IRInstruction *in) {
  const char *p = in->op == IR_OP_INLINE_ASM ? in->text : NULL;
  while (p && *p) {
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' || *p == ';' ||
           *p == '{' || *p == '}') {
      p++;
    }
    const char *word = p;
    while (*p == '_' || *p == '$' || isalnum((unsigned char)*p)) {
      p++;
    }
    if (p > word && *p == ':') {
      return 1;
    }
    while (*p && *p != '\n' && *p != ';') {
      p++;
    }
  }
  return 0;
}

static int ir_fu_is_loop_contract_marker(const IRInstruction *in) {
  return in->op == IR_OP_NOP && in->text &&
         (strncmp(in->text, IR_SIMD_MARKER_PREFIX,
                  strlen(IR_SIMD_MARKER_PREFIX)) == 0 ||
          strncmp(in->text, IR_PARALLEL_MARKER_PREFIX,
                  strlen(IR_PARALLEL_MARKER_PREFIX)) == 0);
}

static int ir_fu_check_body(const IRFunction *function, const IRFuScan *scan,
                            IRFullLoop *loop, const char **reason) {
  IRNameIndex labels;
  if (ir_symbol_address_taken(function, loop->counter)) {
    *reason = "its counter's address is taken";
    return 0;
  }
  for (size_t i = loop->branch + 1; i < loop->back_jump; i++) {
    const IRInstruction *in = &function->instructions[i];
    if (ir_fu_is_loop_contract_marker(in)) {
      *reason = "its body holds a loop marked '@simd' or '@parallel'";
      return 0;
    }
    if (ir_fu_asm_defines_label(in)) {
      *reason = "its body holds an 'asm' block that defines a label";
      return 0;
    }
    if (in->op == IR_OP_NOP || i == loop->increment) continue;
    if (!ir_fu_op_copyable(in)) {
      *reason = "its body holds an operation that cannot be copied";
      return 0;
    }
    if (ir_fu_writes_counter(in, loop->counter)) {
      *reason = "its body writes the counter";
      return 0;
    }
    ir_fu_note_array_touch(scan, in, loop);
    loop->body_size++;
  }
  if (!ir_fu_collect_body_labels(function, loop, &labels)) return 0;
  int contained = ir_fu_branches_stay_inside(function, loop, &labels, reason);
  ir_name_index_destroy(&labels);
  return contained;
}

static int ir_fu_analyze(const IRFunction *function, const IRFuScan *scan,
                         size_t header, IRFullLoop *loop, const char **reason) {
  *reason = NULL;
  return ir_fu_parse_shape(function, header, loop, reason) &&
         ir_fu_check_body(function, scan, loop, reason);
}

static int ir_fu_wanted(const IRFullLoop *loop) {
  long long copied = loop->trips * (long long)loop->body_size;
  if (loop->factor == -1 || (loop->factor > 1 && loop->factor >= loop->trips)) {
    return loop->trips <= IR_FULL_UNROLL_MAX_TRIPS &&
           copied <= IR_FULL_UNROLL_MAX_COPIED;
  }
  if (loop->factor != 0 || !g_device_code) {
    return 0;
  }
  if (loop->touches_local_array) {
    return loop->trips <= IR_FULL_UNROLL_ARRAY_TRIPS &&
           copied <= IR_FULL_UNROLL_ARRAY_COPIED;
  }
  return !loop->nested_loop && loop->trips <= IR_FULL_UNROLL_SMALL_TRIPS &&
         copied <= IR_FULL_UNROLL_SMALL_COPIED;
}

typedef struct {
  IRNameIndex body_labels;
  IRNameIndex private_temps;
  IRNameIndex copy_locals;
  const IRFuScan *scan;
  char serial[METTLE_FUNCTION_JOB_TAG_SIZE];
  long long copy;
  long long value;
  const char *counter;
} IRFuCopy;

static const char *ir_fu_copy_declares(const IRInstruction *in,
                                       const IRFuCopy *copy) {
  if (in->op != IR_OP_DECLARE_LOCAL || !ir_operand_is_symbol(&in->dest)) {
    return NULL;
  }
  if (ir_fu_is_array_storage(in) &&
      !ir_name_index_find(&copy->scan->arrays, in->dest.name, NULL)) {
    return NULL;
  }
  return in->dest.name;
}

static char *ir_fu_suffixed(const char *name, const char *serial,
                            long long copy) {
  size_t len = strlen(name) + METTLE_FUNCTION_JOB_TAG_SIZE + 32;
  char *out = (char *)malloc(len);
  if (out) {
    snprintf(out, len, "%s__f%s_%lld", name, serial, copy);
  }
  return out;
}

static int ir_fu_rename_text(char **text, const IRFuCopy *copy) {
  if (!*text || !ir_name_index_find(&copy->body_labels, *text, NULL)) {
    return 1;
  }
  char *renamed = ir_fu_suffixed(*text, copy->serial, copy->copy);
  if (!renamed) return 0;
  mettle_free_string(*text);
  *text = renamed;
  return 1;
}

static int ir_fu_rename_operand(IROperand *operand, const IRFuCopy *copy) {
  char *renamed = ir_fu_suffixed(operand->name, copy->serial, copy->copy);
  if (!renamed) return 0;
  mettle_free_string(operand->name);
  operand->name = renamed;
  return 1;
}

static int ir_fu_rewrite_operand(IROperand *operand, int written,
                                 const IRFuCopy *copy) {
  if (!operand->name) return 1;
  if (operand->kind == IR_OPERAND_TEMP &&
      ir_name_index_find(&copy->private_temps, operand->name, NULL)) {
    return ir_fu_rename_operand(operand, copy);
  }
  if (operand->kind != IR_OPERAND_SYMBOL) return 1;
  if (ir_name_index_find(&copy->copy_locals, operand->name, NULL)) {
    return ir_fu_rename_operand(operand, copy);
  }
  if (!written && strcmp(operand->name, copy->counter) == 0) {
    mettle_free_string(operand->name);
    *operand = ir_operand_int(copy->value);
  }
  return 1;
}

static int ir_fu_rewrite_clone(IRInstruction *out, const char *declared,
                               IRFuCopy *copy) {
  if (out->op == IR_OP_LABEL || ir_fu_is_branch(out)) {
    if (!ir_fu_rename_text(&out->text, copy)) return 0;
  }
  if (declared) {
    ir_name_index_insert(&copy->copy_locals, declared, 0);
  }
  int dest_written = ir_instruction_writes_destination(out);
  if (!ir_fu_rewrite_operand(&out->dest, dest_written, copy) ||
      !ir_fu_rewrite_operand(&out->lhs, out->op == IR_OP_ROTATE_ADD, copy) ||
      !ir_fu_rewrite_operand(&out->rhs, out->op == IR_OP_ROTATE_ADD, copy)) {
    return 0;
  }
  for (size_t a = 0; a < out->argument_count; a++) {
    if (!ir_fu_rewrite_operand(&out->arguments[a], 0, copy)) return 0;
  }
  return 1;
}

static void ir_fu_note_temps(const IRInstruction *in, int skip_written_dest,
                             const IRNameIndex *except, IRNameIndex *into) {
  const IROperand *ops[3] = {&in->dest, &in->lhs, &in->rhs};
  int written = ir_instruction_writes_destination(in);
  for (size_t o = 0; o < 3; o++) {
    if (o == 0 && written && skip_written_dest) continue;
    if (ops[o]->kind == IR_OPERAND_TEMP && ops[o]->name &&
        !(except && ir_name_index_find(except, ops[o]->name, NULL))) {
      ir_name_index_insert(into, ops[o]->name, 0);
    }
  }
  for (size_t a = 0; a < in->argument_count; a++) {
    const IROperand *arg = &in->arguments[a];
    if (arg->kind == IR_OPERAND_TEMP && arg->name &&
        !(except && ir_name_index_find(except, arg->name, NULL))) {
      ir_name_index_insert(into, arg->name, 0);
    }
  }
}

static int ir_fu_collect_private_temps(const IRFunction *function,
                                       const IRFullLoop *loop,
                                       IRNameIndex *temps) {
  IRNameIndex shared;
  size_t n = function->instruction_count;
  if (!ir_name_index_init(&shared, n) || !ir_name_index_init(temps, n)) {
    ir_name_index_destroy(&shared);
    return 0;
  }
  for (size_t i = 0; i < n; i++) {
    if (i < loop->header || i > loop->end_label) {
      ir_fu_note_temps(&function->instructions[i], 0, NULL, &shared);
    }
  }
  for (size_t i = loop->branch + 1; i < loop->back_jump; i++) {
    const IRInstruction *in = &function->instructions[i];
    if (i == loop->increment) continue;
    ir_fu_note_temps(in, 1, temps, &shared);
    if (ir_instruction_writes_destination(in) &&
        in->dest.kind == IR_OPERAND_TEMP && in->dest.name &&
        !ir_name_index_find(&shared, in->dest.name, NULL)) {
      ir_name_index_insert(temps, in->dest.name, 0);
    }
  }
  ir_name_index_destroy(&shared);
  return 1;
}

static int ir_fu_append_clone(IRInstructionVector *vector,
                              const IRInstruction *source) {
  IRInstruction cloned = {0};
  if (!ir_clone_instruction_plain(source, &cloned) ||
      !ir_instruction_vector_append_move(vector, &cloned)) {
    ir_instruction_destroy_storage(&cloned);
    return 0;
  }
  return 1;
}

static int ir_fu_append_copy(IRInstructionVector *vector,
                             const IRFunction *function,
                             const IRFullLoop *loop, IRFuCopy *copy) {
  if (!ir_name_index_init(&copy->copy_locals, loop->body_size + 1)) return 0;
  int ok = 1;
  for (size_t b = loop->branch + 1; ok && b < loop->back_jump; b++) {
    const IRInstruction *in = &function->instructions[b];
    if ((in->op == IR_OP_NOP && !ir_fu_marker_factor(in)) ||
        b == loop->increment) {
      continue;
    }
    IRInstruction cloned = {0};
    const char *declared = ir_fu_copy_declares(in, copy);
    ok = ir_clone_instruction_plain(in, &cloned) &&
         ir_fu_rewrite_clone(&cloned, declared, copy) &&
         ir_instruction_vector_append_move(vector, &cloned);
    if (!ok) ir_instruction_destroy_storage(&cloned);
  }
  ir_name_index_destroy(&copy->copy_locals);
  return ok;
}

static int ir_fu_append_counter(IRInstructionVector *vector,
                                const IRFullLoop *loop, long long value,
                                SourceLocation location) {
  IRInstruction assign = {0};
  assign.op = IR_OP_ASSIGN;
  assign.location = location;
  assign.dest = ir_operand_symbol(loop->counter);
  assign.lhs = ir_operand_int(value);
  if (!assign.dest.name || !ir_instruction_vector_append_move(vector, &assign)) {
    ir_instruction_destroy_storage(&assign);
    return 0;
  }
  return 1;
}

static int ir_fu_build(const IRFunction *function, const IRFullLoop *loop,
                       IRInstructionVector *vector, IRFuCopy *copy) {
  for (size_t i = 0; i < loop->header; i++) {
    if (i != loop->marker &&
        !ir_fu_append_clone(vector, &function->instructions[i])) {
      return 0;
    }
  }
  SourceLocation location = function->instructions[loop->header].location;
  for (long long k = 0; k < loop->trips; k++) {
    copy->copy = k;
    copy->value = loop->start + k * loop->step;
    if ((loop->has_exit &&
         !ir_fu_append_counter(vector, loop, copy->value, location)) ||
        !ir_fu_append_copy(vector, function, loop, copy)) {
      return 0;
    }
  }
  if (!ir_fu_append_counter(vector, loop,
                            loop->start + loop->trips * loop->step, location)) {
    return 0;
  }
  for (size_t i = loop->end_label; i < function->instruction_count; i++) {
    if (!ir_fu_append_clone(vector, &function->instructions[i])) return 0;
  }
  return 1;
}

static void ir_fu_explain(const IRFunction *function, const IRFullLoop *loop,
                          SourceLocation location) {
  if (!ir_explain_enabled()) return;
  char headline[112];
  snprintf(headline, sizeof(headline),
           "fully unrolled (%lld iteration%s, counter folded to constants)",
           loop->trips, loop->trips == 1 ? "" : "s");
  ir_explain_remark(function->name, "loop", location, 1, headline, NULL, NULL,
                    NULL);
  ir_explain_remark_code("unrolled");
  ir_explain_remark_quantity("iterations", (long)loop->trips);
}

static int ir_fu_unroll(IRFunction *function, const IRFuScan *scan,
                        const IRFullLoop *loop) {
  IRFuCopy copy;
  IRInstructionVector vector = {0};
  SourceLocation location = function->instructions[loop->header].location;
  memset(&copy, 0, sizeof(copy));
  copy.scan = scan;
  mettle_function_job_tag(copy.serial);
  copy.counter = loop->counter;
  if (!ir_fu_collect_body_labels(function, loop, &copy.body_labels)) return 0;
  int ok = ir_fu_collect_private_temps(function, loop, &copy.private_temps) &&
           ir_fu_build(function, loop, &vector, &copy) &&
           ir_function_replace_instructions(function, &vector);
  ir_name_index_destroy(&copy.body_labels);
  ir_name_index_destroy(&copy.private_temps);
  if (!ok) {
    ir_instruction_vector_destroy(&vector);
    return 0;
  }
  ir_fu_explain(function, loop, location);
  return 1;
}

static int ir_fu_is_loop_header(const IRFunction *function,
                                const IRFuScan *scan, size_t index) {
  const IRInstruction *label = &function->instructions[index];
  size_t at = 0;
  return label->op == IR_OP_LABEL && label->text &&
         ir_name_index_find(&scan->headers, label->text, &at) && at == index;
}

static int ir_fu_unroll_first(IRFunction *function, int *fired) {
  IRFuScan scan;
  *fired = 0;
  if (!ir_fu_scan_init(function, &scan)) return 0;
  int ok = 1;
  for (size_t i = 0; i < function->instruction_count && !*fired; i++) {
    IRFullLoop loop;
    const char *reason = NULL;
    if (!ir_fu_is_loop_header(function, &scan, i) ||
        !ir_fu_analyze(function, &scan, i, &loop, &reason) ||
        !ir_fu_wanted(&loop)) {
      continue;
    }
    ok = ir_fu_unroll(function, &scan, &loop);
    *fired = ok;
    break;
  }
  ir_fu_scan_destroy(&scan);
  return ok;
}

int ir_unroll_constant_trip_loops_pass(IRFunction *function, int *changed) {
  if (!function) return 0;
  int fired = 1;
  while (fired && function->instruction_count <= IR_FULL_UNROLL_FUNCTION_CAP) {
    if (!ir_fu_unroll_first(function, &fired)) return 0;
    if (fired && changed) *changed = 1;
  }
  return 1;
}

static void ir_fu_report(const IRInstruction *marker, const char *reason) {
  const SourceLocation *at = &marker->location;
  fprintf(stderr,
          "%s:%zu:%zu: error: '@unroll' cannot fully unroll this loop: %s\n",
          at->filename ? at->filename : "<input>", at->line, at->column,
          reason);
  ir_optimize_note_user_error();
}

int ir_verify_full_unroll_contracts(IRFunction *function) {
  IRFuScan scan;
  int ok = 1;
  if (!function || !ir_fu_scan_init(function, &scan)) return function == NULL;
  for (size_t i = 0; i < function->instruction_count; i++) {
    const IRInstruction *marker = &function->instructions[i];
    size_t header = 0;
    if (ir_fu_marker_factor(marker) != -1 ||
        !ir_fu_label_after(function, i + 1, &header) ||
        !ir_fu_is_loop_header(function, &scan, header)) {
      continue;
    }
    IRFullLoop loop;
    const char *reason = NULL;
    if (!ir_fu_analyze(function, &scan, header, &loop, &reason)) {
      ir_fu_report(marker, reason ? reason : "the loop is not a counted loop");
    } else {
      ir_fu_report(marker,
                   "it would copy the body more than the compiler allows");
    }
    ok = 0;
  }
  ir_fu_scan_destroy(&scan);
  return ok;
}
