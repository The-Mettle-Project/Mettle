#include "codegen/binary/riscv_facts.h"
#include "codegen/binary/riscv_ir_internal.h"
#include "codegen/binary/riscv_mir_objective.h"
#include "common.h"
#include "string_intern.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RV_NULL_MESSAGE "Fatal error: null pointer dereference"
#define RV_BOUNDS_MESSAGE "Fatal error: array index out of bounds"
#define RV_DIVIDE_MESSAGE "Fatal error: integer divide by zero"
#define RV_DIVIDE_KIND 5
#define RV_KINDS 3
#define RV_DIVIDE_OK "rv_divide_ok_"

typedef struct {
  const char *label;
  size_t call;
  int kind;
} RvTrapBlock;

typedef struct {
  RvTrapBlock *blocks;
  size_t count;
  int used[RV_KINDS];
} RvTraps;

static const char *const rv_check_routines[RV_KINDS] = {
    RV_CHECK_NULL, RV_CHECK_BOUNDS, RV_CHECK_DIVIDE};
static const char *const rv_cold_labels[RV_KINDS] = {
    "rv_cold_null", "rv_cold_bounds", "rv_cold_divide"};

static int rv_trap_kind(const IRInstruction *call) {
  const IROperand *message;
  if (call->op != IR_OP_CALL || !call->text ||
      strcmp(call->text, "mettle_crash_trap_ex") != 0 ||
      call->argument_count != 4) {
    return -1;
  }
  message = &call->arguments[1];
  if (message->kind != IR_OPERAND_STRING || !message->name) {
    return -1;
  }
  if (strcmp(message->name, RV_NULL_MESSAGE) == 0) {
    return 0;
  }
  if (strcmp(message->name, RV_DIVIDE_MESSAGE) == 0) {
    return 2;
  }
  return strcmp(message->name, RV_BOUNDS_MESSAGE) == 0 ? 1 : -1;
}

static void rv_set_text(IRInstruction *in, const char *text) {
  mettle_free_string(in->text);
  in->text = (char *)string_intern(text);
}

static void rv_make_nop(IRInstruction *in) {
  size_t k;
  ir_operand_destroy(&in->dest);
  ir_operand_destroy(&in->lhs);
  ir_operand_destroy(&in->rhs);
  for (k = 0; k < in->argument_count; k++) {
    ir_operand_destroy(&in->arguments[k]);
  }
  free(in->arguments);
  free(in->argument_types);
  in->arguments = NULL;
  in->argument_types = NULL;
  in->argument_count = 0;
  mettle_free_string(in->text);
  in->text = NULL;
  in->op = IR_OP_NOP;
}

static int rv_find_traps(IRFunction *fn, RvTraps *t) {
  size_t i;
  t->blocks = calloc(fn->instruction_count + 1, sizeof(*t->blocks));
  t->count = 0;
  if (!t->blocks) {
    return 0;
  }
  for (i = 0; i + 1 < fn->instruction_count; i++) {
    IRInstruction *label = &fn->instructions[i];
    int kind = rv_trap_kind(&fn->instructions[i + 1]);
    if (label->op != IR_OP_LABEL || !label->text || kind < 0) {
      continue;
    }
    t->blocks[t->count].label = label->text;
    t->blocks[t->count].call = i + 1;
    t->blocks[t->count].kind = kind;
    t->count++;
  }
  return 1;
}

static int rv_trap_of(const RvTraps *t, const char *label) {
  size_t k;
  for (k = 0; label && k < t->count; k++) {
    if (strcmp(t->blocks[k].label, label) == 0) {
      return t->blocks[k].kind;
    }
  }
  return -1;
}

static int rv_bound_fits(const IRInstruction *less, long long bound) {
  int is_unsigned = 0;
  int width = 8;
  if (less->value_type && !rv_type_is_aggregate(less->value_type)) {
    width = rv_scalar_width(less->value_type, 8, &is_unsigned);
  }
  return width >= 4 || bound <= (1LL << (8 * width - 1));
}

static int rv_fuse_bounds(IRFunction *fn, size_t i, const RvTraps *t) {
  IRInstruction *in = &fn->instructions[i];
  IRInstruction *less = in;
  IRInstruction *branch = in + 1;
  IRInstruction *sign = in + 2;
  IRInstruction *sign_branch = in + 3;
  if (i + 3 >= fn->instruction_count || less->op != IR_OP_BINARY ||
      !less->text || strcmp(less->text, "<") != 0 || less->is_unsigned ||
      less->rhs.kind != IR_OPERAND_INT || less->rhs.int_value <= 0 ||
      branch->op != IR_OP_BRANCH_ZERO || rv_trap_of(t, branch->text) != 1 ||
      !ir_operand_same(&branch->lhs, &less->dest) ||
      sign->op != IR_OP_BINARY || !sign->text ||
      strcmp(sign->text, ">=") != 0 || sign->rhs.kind != IR_OPERAND_INT ||
      sign->rhs.int_value != 0 || !ir_operand_same(&sign->lhs, &less->lhs) ||
      sign_branch->op != IR_OP_BRANCH_ZERO || !sign_branch->text ||
      strcmp(sign_branch->text, branch->text) != 0 ||
      !ir_operand_same(&sign_branch->lhs, &sign->dest) ||
      !rv_bound_fits(less, less->rhs.int_value)) {
    return 0;
  }
  less->is_unsigned = 1;
  rv_make_nop(sign);
  rv_make_nop(sign_branch);
  return 1;
}

static void rv_retarget(IRFunction *fn, RvTraps *t) {
  size_t i;
  for (i = 0; i < fn->instruction_count; i++) {
    IRInstruction *in = &fn->instructions[i];
    int kind;
    rv_fuse_bounds(fn, i, t);
    if (in->op != IR_OP_BRANCH_ZERO && in->op != IR_OP_BRANCH_EQ &&
        in->op != IR_OP_JUMP) {
      continue;
    }
    kind = rv_trap_of(t, in->text);
    if (kind < 0) {
      continue;
    }
    rv_set_text(in, rv_cold_labels[kind]);
    t->used[kind] = 1;
  }
}

static int rv_label_referenced(const IRFunction *fn, const char *label) {
  size_t i;
  for (i = 0; i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    if (in->op != IR_OP_LABEL && in->text && strcmp(in->text, label) == 0) {
      return 1;
    }
  }
  return 0;
}

static void rv_settle_blocks(IRFunction *fn, const RvTraps *t) {
  size_t k;
  for (k = 0; k < t->count; k++) {
    IRInstruction *call = &fn->instructions[t->blocks[k].call];
    if (!rv_label_referenced(fn, t->blocks[k].label)) {
      rv_make_nop(call);
      continue;
    }
    rv_make_nop(call);
    call->op = IR_OP_CALL;
    call->text = (char *)string_intern(rv_check_routines[t->blocks[k].kind]);
    call->cold_path = 1;
  }
}

static int rv_ends_closed(const IRFunction *fn) {
  const IRInstruction *last = &fn->instructions[fn->instruction_count - 1];
  return last->op == IR_OP_RETURN || last->op == IR_OP_JUMP;
}

static int rv_append_cold(IRFunction *fn, int kind) {
  IRInstruction label;
  IRInstruction call;
  memset(&label, 0, sizeof(label));
  memset(&call, 0, sizeof(call));
  label.op = IR_OP_LABEL;
  label.text = (char *)rv_cold_labels[kind];
  call.op = IR_OP_CALL;
  call.text = (char *)rv_check_routines[kind];
  call.dest = ir_operand_none();
  call.cold_path = 1;
  return ir_function_append_instruction(fn, &label) &&
         ir_function_append_instruction(fn, &call);
}

static int rv_is_cold_label(const char *text) {
  int kind;
  for (kind = 0; text && kind < RV_KINDS; kind++) {
    if (strcmp(text, rv_cold_labels[kind]) == 0) {
      return 1;
    }
  }
  return 0;
}

static size_t rv_cold_branches(IRFunction *fn, int drop) {
  size_t i;
  size_t n = 0;
  for (i = 0; i < fn->instruction_count; i++) {
    IRInstruction *in = &fn->instructions[i];
    if (in->op == IR_OP_LABEL || !rv_is_cold_label(in->text)) {
      continue;
    }
    n++;
    if (drop) {
      rv_make_nop(in);
    }
  }
  return n;
}

static size_t g_rv_checks_emitted;

static int rv_has_body(const IRProgram *prog, const char *name) {
  size_t i;
  for (i = 0; i < prog->function_count; i++) {
    const IRFunction *fn = prog->functions[i];
    if (fn && fn->name && strcmp(fn->name, name) == 0) {
      return fn->instruction_count > 0;
    }
  }
  return 0;
}

static int rv_compact_function(IRFunction *fn, int drop) {
  RvTraps t;
  int ok = 1;
  int kind;
  memset(&t, 0, sizeof(t));
  if (!rv_find_traps(fn, &t)) {
    return 0;
  }
  if (t.count > 0 && rv_ends_closed(fn)) {
    rv_retarget(fn, &t);
    g_rv_checks_emitted += rv_cold_branches(fn, drop);
    for (kind = 0; kind < RV_KINDS && ok && !drop; kind++) {
      ok = !t.used[kind] || rv_append_cold(fn, kind);
    }
  }
  if (ok && t.count > 0) {
    rv_settle_blocks(fn, &t);
  }
  free(t.blocks);
  return ok;
}

static int rv_site_function(IRFunction *fn) {
  RvTraps t;
  size_t i;
  memset(&t, 0, sizeof(t));
  if (!rv_find_traps(fn, &t)) {
    return 0;
  }
  for (i = 0; t.count > 0 && i < fn->instruction_count; i++) {
    rv_fuse_bounds(fn, i, &t);
  }
  rv_settle_blocks(fn, &t);
  free(t.blocks);
  return 1;
}

static const char *rv_imported_name(const char *name) {
  const char *p = name;
  if (strncmp(p, "__import_", 9) != 0) {
    return name;
  }
  p += 9;
  while ((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f')) {
    p++;
  }
  return *p == '_' ? p + 1 : name;
}

static size_t rv_fn_index(const IRProgram *prog, const char *name) {
  size_t i;
  for (i = 0; name && i < prog->function_count; i++) {
    const IRFunction *fn = prog->functions[i];
    if (fn && fn->name && fn->instruction_count &&
        (strcmp(fn->name, name) == 0 ||
         strcmp(fn->name, rv_imported_name(name)) == 0)) {
      return i;
    }
  }
  return prog->function_count;
}

static int rv_std_function(const IRFunction *fn) {
  return mettle_path_find(fn->location.filename, "/std/") != NULL;
}

static int rv_strip_fault_checks(IRFunction *fn) {
  RvTraps t;
  size_t i;
  memset(&t, 0, sizeof(t));
  if (!rv_find_traps(fn, &t)) {
    return 0;
  }
  for (i = 0; i < fn->instruction_count; i++) {
    IRInstruction *in = &fn->instructions[i];
    if ((in->op == IR_OP_BRANCH_ZERO || in->op == IR_OP_BRANCH_EQ) &&
        rv_trap_of(&t, in->text) >= 0) {
      rv_make_nop(in);
    }
  }
  free(t.blocks);
  return 1;
}

static int rv_fault_through(void) {
  return riscv_image_crash() && !riscv_image_crash_table();
}

static void rv_fault_visit(const IRProgram *prog, size_t at, size_t *queue,
                           size_t *tail, unsigned char *seen) {
  if (at < prog->function_count && !seen[at] &&
      (rv_fault_through() || rv_std_function(prog->functions[at]))) {
    seen[at] = 1;
    queue[(*tail)++] = at;
  }
}

static int rv_strip_fault_path(const IRProgram *prog) {
  static const char *const roots[] = {"mettle_crash_trap_ex",
                                      "mettle_crash_panic", "mettle_bare_trap"};
  size_t *queue = calloc(prog->function_count + 1, sizeof(*queue));
  unsigned char *seen = calloc(prog->function_count + 1, 1);
  size_t head = 0;
  size_t tail = 0;
  size_t i;
  int ok = queue && seen;
  for (i = 0; ok && i < sizeof(roots) / sizeof(roots[0]); i++) {
    rv_fault_visit(prog, rv_fn_index(prog, roots[i]), queue, &tail, seen);
  }
  while (ok && head < tail) {
    IRFunction *fn = prog->functions[queue[head++]];
    ok = !rv_std_function(fn) || rv_strip_fault_checks(fn);
    for (i = 0; ok && i < fn->instruction_count; i++) {
      const IRInstruction *in = &fn->instructions[i];
      if (in->op == IR_OP_CALL) {
        rv_fault_visit(prog, rv_fn_index(prog, in->text), queue, &tail, seen);
      }
    }
  }
  free(queue);
  free(seen);
  return ok;
}

static IRFunction *rv_function_named(const IRProgram *prog, const char *name) {
  size_t i;
  for (i = 0; i < prog->function_count; i++) {
    IRFunction *fn = prog->functions[i];
    if (fn && fn->name && strcmp(fn->name, name) == 0) {
      return fn;
    }
  }
  return NULL;
}

static int rv_names(const IROperand *op, const char *name) {
  return (op->kind == IR_OPERAND_SYMBOL || op->kind == IR_OPERAND_TEMP) &&
         op->name && strcmp(op->name, name) == 0;
}

static int rv_reads_symbol(const IRFunction *fn, const char *name) {
  size_t i;
  size_t a;
  for (i = 0; i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    if (in->op == IR_OP_INLINE_ASM || rv_names(&in->dest, name) ||
        rv_names(&in->lhs, name) || rv_names(&in->rhs, name)) {
      return 1;
    }
    for (a = 0; in->arguments && a < in->argument_count; a++) {
      if (rv_names(&in->arguments[a], name)) {
        return 1;
      }
    }
  }
  return 0;
}

static int rv_bare_main_arguments(const IRProgram *prog) {
  IRFunction *entry = rv_function_named(prog, "main");
  IRInstruction set = {0};
  size_t at = 0;
  if (!entry || entry->parameter_count == 0 || !entry->instruction_count ||
      !rv_has_body(prog, "mettle_bare_start") ||
      !rv_has_body(prog, "mettle_board_exit")) {
    return 1;
  }
  if (entry->instructions[0].op == IR_OP_LABEL) {
    at = 1;
  }
  if (entry->parameter_count >= 2 && rv_has_body(prog, "mettle_bare_args") &&
      (rm_objective() != RM_OBJECTIVE_SIZE ||
       rv_reads_symbol(entry, entry->parameter_names[1]))) {
    set.op = IR_OP_CALL;
    set.text = "mettle_bare_args";
    set.dest = ir_operand_symbol(entry->parameter_names[1]);
    set.value_type = ir_program_lookup_type(prog, "rawptr");
    set.location = entry->location;
    if (!ir_function_insert_instruction(entry, at, &set)) {
      return 0;
    }
  }
  memset(&set, 0, sizeof(set));
  set.op = IR_OP_ASSIGN;
  set.dest = ir_operand_symbol(entry->parameter_names[0]);
  set.lhs = ir_operand_int(1);
  set.value_type = ir_program_lookup_type(prog, entry->parameter_types[0]);
  set.location = entry->location;
  return ir_function_insert_instruction(entry, at, &set);
}

static int rv_divides(const IRInstruction *in) {
  if (in->op != IR_OP_BINARY || in->is_float || !in->text ||
      (strcmp(in->text, "/") != 0 && strcmp(in->text, "%") != 0) ||
      (in->value_type && (rv_type_is_aggregate(in->value_type) ||
                          rv_type_is_float(in->value_type)))) {
    return 0;
  }
  return in->rhs.kind == IR_OPERAND_TEMP ||
         in->rhs.kind == IR_OPERAND_SYMBOL ||
         (in->rhs.kind == IR_OPERAND_INT && in->rhs.int_value == 0);
}

static int rv_put(IRFunction *fn, size_t *at, const IRInstruction *in) {
  if (!ir_function_insert_instruction(fn, *at, in)) {
    return 0;
  }
  *at += 1;
  return 1;
}

static int rv_guard_divide(IRFunction *fn, size_t *at, size_t serial) {
  IRInstruction step;
  IROperand args[4];
  char trap[40];
  char ok[40];
  SourceLocation where = fn->instructions[*at].location;
  IROperand divisor = ir_operand_copy(&fn->instructions[*at].rhs);
  int done;
  snprintf(trap, sizeof(trap), "rv_divide_trap_%zu", serial);
  snprintf(ok, sizeof(ok), RV_DIVIDE_OK "%zu", serial);
  args[0] = ir_operand_int(RV_DIVIDE_KIND);
  args[1] = ir_operand_string(RV_DIVIDE_MESSAGE);
  args[2] = ir_operand_int(0);
  args[3] = ir_operand_int(0);
  memset(&step, 0, sizeof(step));
  step.location = where;
  step.op = IR_OP_BRANCH_ZERO;
  step.lhs = divisor;
  step.text = trap;
  done = rv_put(fn, at, &step);
  step.lhs = ir_operand_none();
  step.op = IR_OP_JUMP;
  step.text = ok;
  done = done && rv_put(fn, at, &step);
  step.op = IR_OP_LABEL;
  step.text = trap;
  done = done && rv_put(fn, at, &step);
  step.op = IR_OP_CALL;
  step.text = (char *)"mettle_crash_trap_ex";
  step.dest = ir_operand_none();
  step.arguments = args;
  step.argument_count = 4;
  done = done && rv_put(fn, at, &step);
  step.arguments = NULL;
  step.argument_count = 0;
  step.op = IR_OP_LABEL;
  step.text = ok;
  done = done && rv_put(fn, at, &step);
  ir_operand_destroy(&divisor);
  ir_operand_destroy(&args[1]);
  return done;
}

static int rv_plain_step(const IRInstruction *in) {
  return in->op == IR_OP_BINARY || in->op == IR_OP_UNARY ||
         in->op == IR_OP_ASSIGN || in->op == IR_OP_CAST ||
         in->op == IR_OP_LOAD || in->op == IR_OP_NOP;
}

static int rv_plain_local(const IRFunction *fn, const IROperand *op) {
  size_t k;
  if (op->kind == IR_OPERAND_TEMP) {
    return 1;
  }
  for (k = 0; op->kind == IR_OPERAND_SYMBOL && k < fn->instruction_count;
       k++) {
    const IRInstruction *in = &fn->instructions[k];
    if (in->op == IR_OP_DECLARE_LOCAL && ir_operand_same(&in->dest, op)) {
      return !in->text || !strstr(in->text, "volatile");
    }
  }
  return 0;
}

static int rv_divisor_checked(const IRFunction *fn, size_t last, size_t at) {
  const IROperand *divisor = &fn->instructions[at].rhs;
  size_t k;
  if (last >= at || !rv_plain_local(fn, divisor) ||
      !ir_operand_same(&fn->instructions[last].rhs, divisor)) {
    return 0;
  }
  for (k = last; k < at; k++) {
    const IRInstruction *in = &fn->instructions[k];
    if (!rv_plain_step(in) || ir_operand_same(&in->dest, divisor)) {
      return 0;
    }
  }
  return 1;
}

static int rv_divide_guarded(const IRFunction *fn, size_t at) {
  const IRInstruction *in = at > 0 ? &fn->instructions[at - 1] : NULL;
  return in && in->op == IR_OP_LABEL && in->text &&
         strncmp(in->text, RV_DIVIDE_OK, sizeof(RV_DIVIDE_OK) - 1) == 0;
}

static int rv_divide_checks(IRFunction *fn) {
  size_t i;
  size_t serial = 0;
  size_t last = (size_t)-1;
  for (i = 0; i < fn->instruction_count; i++) {
    serial += rv_divide_guarded(fn, i + 1);
  }
  for (i = 0; i < fn->instruction_count; i++) {
    if (!rv_divides(&fn->instructions[i])) {
      continue;
    }
    if (!rv_divide_guarded(fn, i) && !rv_divisor_checked(fn, last, i) &&
        !rv_guard_divide(fn, &i, serial++)) {
      return 0;
    }
    last = i;
  }
  return 1;
}

static int rv_crash_init(const IRProgram *prog) {
  IRFunction *entry = rv_function_named(prog, "main");
  IRInstruction call = {0};
  size_t at = 0;
  if (!entry || !entry->instruction_count ||
      !rv_has_body(prog, "mettle_crash_init")) {
    return 1;
  }
  if (entry->instructions[0].op == IR_OP_LABEL) {
    at = 1;
  }
  call.op = IR_OP_CALL;
  call.text = (char *)string_intern("mettle_crash_init");
  call.dest = ir_operand_none();
  call.location = entry->location;
  return ir_function_insert_instruction(entry, at, &call);
}

int rv_compact_checks(const IRProgram *prog) {
  size_t i;
  if (!rv_bare_main_arguments(prog) || !rv_crash_init(prog)) {
    return 0;
  }
  for (i = 0; i < prog->function_count; i++) {
    IRFunction *fn = prog->functions[i];
    if (fn && fn->instruction_count && !rv_divide_checks(fn)) {
      return 0;
    }
  }
  if (getenv("METTLE_RISCV_FULL_CHECKS")) {
    return 1;
  }
  int drop = getenv("METTLE_RISCV_NO_CHECKS") != NULL;
  if (!rv_strip_fault_path(prog)) {
    return 0;
  }
  if (rv_has_body(prog, "mettle_crash_putc") &&
      rv_has_body(prog, RV_CHECK_NULL) && rv_has_body(prog, RV_CHECK_BOUNDS) &&
      rv_has_body(prog, RV_CHECK_DIVIDE)) {
    for (i = 0; i < prog->function_count; i++) {
      IRFunction *fn = prog->functions[i];
      if (fn && fn->instruction_count && !rv_site_function(fn)) {
        return 0;
      }
    }
    return 1;
  }
  if (rv_has_body(prog, "mettle_crash_trap_ex") &&
      (!rv_has_body(prog, RV_CHECK_NULL) ||
       !rv_has_body(prog, RV_CHECK_BOUNDS) ||
       !rv_has_body(prog, RV_CHECK_DIVIDE))) {
    return 1;
  }
  g_rv_checks_emitted = 0;
  for (i = 0; i < prog->function_count; i++) {
    IRFunction *fn = prog->functions[i];
    if (fn && fn->instruction_count && !rv_compact_function(fn, drop)) {
      return 0;
    }
  }
  if (g_rv_checks_emitted) {
    long long count = (long long)g_rv_checks_emitted;
    rv_fact(getenv("METTLE_RISCV_REPORT") != NULL, RV_FACT_CHECKS, NULL, NULL,
            &count, 1, "riscv-checks emitted=%zu\n", g_rv_checks_emitted);
  }
  return 1;
}
