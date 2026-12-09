#include "ir_bounds.h"
#include "../common.h"
#include "optimizer/ir_optimize_internal.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NO_INDEX ((size_t)-1)

typedef struct {
  size_t compare;
  size_t low;
  const IROperand *extent;
  size_t null_branch;
  size_t null_ok;
} Covered;

typedef struct {
  char *from;
  char *to;
} Rename;

typedef struct {
  IRFunction *f;
  size_t head;
  size_t test;
  size_t exit;
  size_t latch;
  size_t end;
  const IROperand *counter;
  const IROperand *bound;
  Covered *covered;
  size_t covered_count;
  IRInstruction *pre;
  size_t pre_count;
  size_t pre_cap;
  Rename *temps;
  size_t temp_count;
  Rename *hoisted;
  size_t hoisted_count;
  unsigned id;
  int failed;
} Version;

static unsigned g_version_id;

static const char *declared_type(const IRFunction *f, const char *name);

static int named(const IROperand *o, IROperandKind kind, const char *name) {
  return o->kind == kind && o->name && name && strcmp(o->name, name) == 0;
}

static int same_operand(const IROperand *a, const IROperand *b) {
  if (a->kind != b->kind) {
    return 0;
  }
  if (a->kind == IR_OPERAND_INT) {
    return a->int_value == b->int_value;
  }
  return (a->kind == IR_OPERAND_TEMP || a->kind == IR_OPERAND_SYMBOL) &&
         named(a, b->kind, b->name);
}

static int starts(const char *text, const char *prefix) {
  return text && strncmp(text, prefix, strlen(prefix)) == 0;
}

static int dest_defines(const IRInstruction *in) {
  switch (in->op) {
  case IR_OP_ASSIGN:
  case IR_OP_ADDRESS_OF:
  case IR_OP_LOAD:
  case IR_OP_BINARY:
  case IR_OP_UNARY:
  case IR_OP_CALL:
  case IR_OP_CALL_INDIRECT:
  case IR_OP_NEW:
  case IR_OP_CAST:
  case IR_OP_SELECT:
  case IR_OP_DECLARE_LOCAL:
    return 1;
  default:
    return 0;
  }
}

static int allowed_in_loop(const IRInstruction *in) {
  switch (in->op) {
  case IR_OP_NOP:
  case IR_OP_LABEL:
  case IR_OP_JUMP:
  case IR_OP_BRANCH_ZERO:
  case IR_OP_BRANCH_EQ:
  case IR_OP_DECLARE_LOCAL:
  case IR_OP_ASSIGN:
  case IR_OP_ADDRESS_OF:
  case IR_OP_LOAD:
  case IR_OP_STORE:
  case IR_OP_BINARY:
  case IR_OP_UNARY:
  case IR_OP_CALL:
  case IR_OP_CALL_INDIRECT:
  case IR_OP_NEW:
  case IR_OP_RETURN:
  case IR_OP_CAST:
  case IR_OP_SELECT:
  case IR_OP_PREFETCH:
    break;
  default:
    return 0;
  }
  if (in->dest.kind == IR_OPERAND_LABEL || in->lhs.kind == IR_OPERAND_LABEL ||
      in->rhs.kind == IR_OPERAND_LABEL) {
    return 0;
  }
  for (size_t a = 0; a < in->argument_count; a++) {
    if (in->arguments[a].kind == IR_OPERAND_LABEL) {
      return 0;
    }
  }
  return 1;
}

static int is_jump(const IRInstruction *in) {
  return in->op == IR_OP_JUMP || in->op == IR_OP_BRANCH_ZERO ||
         in->op == IR_OP_BRANCH_EQ;
}

static size_t next_real(const IRFunction *f, size_t at) {
  for (size_t k = at + 1u; k < f->instruction_count; k++) {
    if (f->instructions[k].op != IR_OP_NOP) {
      return k;
    }
  }
  return NO_INDEX;
}

static size_t prev_real(const IRFunction *f, size_t at) {
  for (size_t k = at; k-- > 0;) {
    if (f->instructions[k].op != IR_OP_NOP) {
      return k;
    }
  }
  return NO_INDEX;
}

static size_t defs_in(const Version *v, const IROperand *o, size_t *count) {
  size_t at = NO_INDEX;
  *count = 0;
  for (size_t k = v->head; k <= v->latch; k++) {
    const IRInstruction *in = &v->f->instructions[k];
    if (dest_defines(in) && in->op != IR_OP_DECLARE_LOCAL &&
        named(&in->dest, o->kind, o->name)) {
      at = k;
      (*count)++;
    }
  }
  return at;
}

static int mentions(const IRInstruction *in, const char *temp) {
  if (named(&in->dest, IR_OPERAND_TEMP, temp) ||
      named(&in->lhs, IR_OPERAND_TEMP, temp) ||
      named(&in->rhs, IR_OPERAND_TEMP, temp)) {
    return 1;
  }
  for (size_t a = 0; a < in->argument_count; a++) {
    if (named(&in->arguments[a], IR_OPERAND_TEMP, temp)) {
      return 1;
    }
  }
  return 0;
}

static int derives(const IRInstruction *in, const char *temp) {
  return in->op == IR_OP_BINARY && in->text && strcmp(in->text, "+") == 0 &&
         named(&in->lhs, IR_OPERAND_TEMP, temp) &&
         in->rhs.kind == IR_OPERAND_INT && in->dest.kind == IR_OPERAND_TEMP;
}

static int pointer_stays(const IRFunction *f, const char *temp, int depth) {
  if (depth > 8) {
    return 0;
  }
  for (size_t k = 0; k < f->instruction_count; k++) {
    const IRInstruction *in = &f->instructions[k];
    if (!mentions(in, temp)) {
      continue;
    }
    if (dest_defines(in) && named(&in->dest, IR_OPERAND_TEMP, temp)) {
      continue;
    }
    if (in->op == IR_OP_LOAD && named(&in->lhs, IR_OPERAND_TEMP, temp) &&
        !named(&in->rhs, IR_OPERAND_TEMP, temp)) {
      continue;
    }
    if (in->op == IR_OP_STORE && named(&in->dest, IR_OPERAND_TEMP, temp) &&
        !named(&in->lhs, IR_OPERAND_TEMP, temp)) {
      continue;
    }
    if (derives(in, temp) && pointer_stays(f, in->dest.name, depth + 1)) {
      continue;
    }
    return 0;
  }
  return 1;
}

static int is_local(const IRFunction *f, const char *name) {
  for (size_t p = 0; p < f->parameter_count; p++) {
    if (f->parameter_names[p] && strcmp(f->parameter_names[p], name) == 0) {
      return 1;
    }
  }
  for (size_t k = 0; k < f->instruction_count; k++) {
    const IRInstruction *in = &f->instructions[k];
    if (in->op == IR_OP_DECLARE_LOCAL &&
        named(&in->dest, IR_OPERAND_SYMBOL, name)) {
      return 1;
    }
  }
  return 0;
}

static int slot_private(const IRFunction *f, const char *name) {
  if (!is_local(f, name)) {
    return 0;
  }
  for (size_t k = 0; k < f->instruction_count; k++) {
    const IRInstruction *in = &f->instructions[k];
    if (in->op == IR_OP_INLINE_ASM) {
      return 0;
    }
    if (in->op == IR_OP_ADDRESS_OF && named(&in->lhs, IR_OPERAND_SYMBOL, name) &&
        (in->dest.kind != IR_OPERAND_TEMP ||
         !pointer_stays(f, in->dest.name, 0))) {
      return 0;
    }
  }
  return 1;
}

static int address_taken(const IRFunction *f, const char *name) {
  for (size_t k = 0; k < f->instruction_count; k++) {
    const IRInstruction *in = &f->instructions[k];
    if (in->op == IR_OP_ADDRESS_OF && named(&in->lhs, IR_OPERAND_SYMBOL, name)) {
      return 1;
    }
  }
  return 0;
}

static const char *slot_root(const Version *v, const IROperand *address,
                             int depth) {
  if (address->kind != IR_OPERAND_TEMP || depth > 8) {
    return NULL;
  }
  size_t count = 0;
  size_t at = defs_in(v, address, &count);
  if (count != 1) {
    return NULL;
  }
  const IRInstruction *in = &v->f->instructions[at];
  if (in->op == IR_OP_ADDRESS_OF && in->lhs.kind == IR_OPERAND_SYMBOL) {
    return in->lhs.name;
  }
  if (in->op == IR_OP_BINARY && in->text && strcmp(in->text, "+") == 0 &&
      in->rhs.kind == IR_OPERAND_INT) {
    return slot_root(v, &in->lhs, depth + 1);
  }
  return NULL;
}

static int rooted_at(const Version *v, const IROperand *address,
                     const char *name, int depth) {
  if (address->kind != IR_OPERAND_TEMP || depth > 8) {
    return 0;
  }
  for (size_t k = 0; k < v->f->instruction_count; k++) {
    const IRInstruction *in = &v->f->instructions[k];
    if (!dest_defines(in) || !named(&in->dest, IR_OPERAND_TEMP, address->name)) {
      continue;
    }
    if (in->op == IR_OP_ADDRESS_OF && named(&in->lhs, IR_OPERAND_SYMBOL, name)) {
      return 1;
    }
    if (in->op == IR_OP_BINARY && in->text && strcmp(in->text, "+") == 0 &&
        rooted_at(v, &in->lhs, name, depth + 1)) {
      return 1;
    }
  }
  return 0;
}

static int symbol_fixed(const Version *v, const char *name) {
  if (address_taken(v->f, name) && !slot_private(v->f, name)) {
    return 0;
  }
  for (size_t k = v->head; k <= v->latch; k++) {
    const IRInstruction *in = &v->f->instructions[k];
    if (dest_defines(in) && in->op != IR_OP_DECLARE_LOCAL &&
        named(&in->dest, IR_OPERAND_SYMBOL, name)) {
      return 0;
    }
    if (in->op == IR_OP_STORE && rooted_at(v, &in->dest, name, 0)) {
      return 0;
    }
  }
  return 1;
}

static int pure_binary(const char *op) {
  static const char *const ok[] = {"+", "-", "*", "&", "|", "^", "<<", ">>"};
  for (size_t i = 0; op && i < sizeof(ok) / sizeof(ok[0]); i++) {
    if (strcmp(op, ok[i]) == 0) {
      return 1;
    }
  }
  return 0;
}

static int invariant(const Version *v, const IROperand *o, int depth) {
  if (depth > 16) {
    return 0;
  }
  if (o->kind == IR_OPERAND_INT) {
    return 1;
  }
  if (o->kind == IR_OPERAND_SYMBOL) {
    return o->name && is_local(v->f, o->name) && symbol_fixed(v, o->name);
  }
  if (o->kind != IR_OPERAND_TEMP || !o->name) {
    return 0;
  }
  size_t count = 0;
  size_t at = defs_in(v, o, &count);
  if (!count) {
    for (size_t k = 0; k < v->head; k++) {
      const IRInstruction *in = &v->f->instructions[k];
      if (dest_defines(in) && named(&in->dest, IR_OPERAND_TEMP, o->name)) {
        return 1;
      }
    }
    return 0;
  }
  if (count != 1) {
    return 0;
  }
  const IRInstruction *in = &v->f->instructions[at];
  switch (in->op) {
  case IR_OP_ADDRESS_OF:
    return in->lhs.kind == IR_OPERAND_SYMBOL && slot_private(v->f, in->lhs.name);
  case IR_OP_LOAD: {
    const char *root = slot_root(v, &in->lhs, 0);
    return !in->is_volatile && root && slot_private(v->f, root) &&
           symbol_fixed(v, root) && invariant(v, &in->lhs, depth + 1);
  }
  case IR_OP_BINARY:
    return !in->is_float && pure_binary(in->text) &&
           invariant(v, &in->lhs, depth + 1) &&
           invariant(v, &in->rhs, depth + 1);
  case IR_OP_CAST:
    return !in->is_float && invariant(v, &in->lhs, depth + 1);
  case IR_OP_ASSIGN:
    return invariant(v, &in->lhs, depth + 1);
  default:
    return 0;
  }
}

static int trap_branch(const IRInstruction *in) {
  return in->op == IR_OP_BRANCH_ZERO &&
         (starts(in->text, "ir_trap_bounds") ||
          starts(in->text, "ir_trap_slice_bounds"));
}

static int is_counter_bump(const Version *v, size_t at) {
  const IRInstruction *in = &v->f->instructions[at];
  if (in->op != IR_OP_ASSIGN || !same_operand(&in->dest, v->counter) ||
      in->lhs.kind != IR_OPERAND_TEMP) {
    return 0;
  }
  size_t count = 0;
  size_t def = defs_in(v, &in->lhs, &count);
  if (count != 1) {
    return 0;
  }
  const IRInstruction *bump = &v->f->instructions[def];
  const char *type = declared_type(v->f, v->counter->name);
  if (bump->op == IR_OP_CAST && bump->text && type &&
      strcmp(bump->text, type) == 0 && bump->lhs.kind == IR_OPERAND_TEMP) {
    def = defs_in(v, &bump->lhs, &count);
    if (count != 1) {
      return 0;
    }
    bump = &v->f->instructions[def];
  }
  return bump->op == IR_OP_BINARY && bump->text &&
         strcmp(bump->text, "+") == 0 && !bump->is_float &&
         same_operand(&bump->lhs, v->counter) &&
         bump->rhs.kind == IR_OPERAND_INT && bump->rhs.int_value == 1;
}

static int counter_steps(const Version *v) {
  if (address_taken(v->f, v->counter->name)) {
    return 0;
  }
  size_t writes = 0, last = prev_real(v->f, v->latch);
  for (size_t k = v->head; k <= v->latch; k++) {
    const IRInstruction *in = &v->f->instructions[k];
    if (dest_defines(in) && in->op != IR_OP_DECLARE_LOCAL &&
        same_operand(&in->dest, v->counter)) {
      writes++;
    }
  }
  return writes == 1 && last != NO_INDEX && is_counter_bump(v, last);
}

static size_t label_at(const IRFunction *f, const char *name) {
  for (size_t k = 0; k < f->instruction_count; k++) {
    const IRInstruction *in = &f->instructions[k];
    if (in->op == IR_OP_LABEL && in->text && strcmp(in->text, name) == 0) {
      return k;
    }
  }
  return NO_INDEX;
}

static int entered_once(const Version *v) {
  const IRFunction *f = v->f;
  for (size_t k = 0; k < f->instruction_count; k++) {
    const IRInstruction *in = &f->instructions[k];
    if (k >= v->head && k <= v->latch) {
      if (!allowed_in_loop(in)) {
        return 0;
      }
      continue;
    }
    if (!is_jump(in) || !in->text) {
      continue;
    }
    size_t target = label_at(f, in->text);
    if (target != NO_INDEX && target >= v->head && target < v->end) {
      return 0;
    }
  }
  return 1;
}

static int frame_loop(Version *v, size_t head) {
  IRFunction *f = v->f;
  const IRInstruction *label = &f->instructions[head];
  if (label->op != IR_OP_LABEL ||
      !(starts(label->text, "ir_while_") || starts(label->text, "ir_for_cond_")) ||
      starts(label->text, "ir_while_end_")) {
    return 0;
  }
  v->head = head;
  v->latch = NO_INDEX;
  for (size_t k = head + 1u; k < f->instruction_count; k++) {
    const IRInstruction *in = &f->instructions[k];
    if (in->op == IR_OP_JUMP && in->text && strcmp(in->text, label->text) == 0) {
      v->latch = k;
    }
  }
  if (v->latch == NO_INDEX) {
    return 0;
  }
  v->end = next_real(f, v->latch);
  if (v->end == NO_INDEX || f->instructions[v->end].op != IR_OP_LABEL) {
    return 0;
  }
  v->exit = NO_INDEX;
  for (size_t k = head + 1u; k < v->latch; k++) {
    const IRInstruction *in = &f->instructions[k];
    if (in->op == IR_OP_LABEL || is_jump(in)) {
      if (in->op == IR_OP_BRANCH_ZERO && in->text &&
          strcmp(in->text, f->instructions[v->end].text) == 0) {
        v->exit = k;
      }
      break;
    }
  }
  if (v->exit == NO_INDEX) {
    return 0;
  }
  v->test = prev_real(f, v->exit);
  const IRInstruction *test = &f->instructions[v->test];
  if (v->test <= head || test->op != IR_OP_BINARY || test->is_float ||
      !test->text || strcmp(test->text, "<") != 0 ||
      !same_operand(&test->dest, &f->instructions[v->exit].lhs) ||
      test->lhs.kind != IR_OPERAND_SYMBOL || !test->lhs.name) {
    return 0;
  }
  v->counter = &test->lhs;
  v->bound = &test->rhs;
  size_t last = prev_real(f, f->instruction_count);
  return last != NO_INDEX &&
         (f->instructions[last].op == IR_OP_RETURN ||
          f->instructions[last].op == IR_OP_JUMP) &&
         counter_steps(v) && entered_once(v) && invariant(v, v->bound, 0);
}

static void find_covered(Version *v) {
  IRFunction *f = v->f;
  const IRInstruction *test = &f->instructions[v->test];
  for (size_t k = v->exit + 1u; k < v->latch; k++) {
    const IRInstruction *high = &f->instructions[k];
    if (high->op != IR_OP_BINARY || !high->text || strcmp(high->text, "<") ||
        !same_operand(&high->lhs, v->counter) ||
        high->is_unsigned != test->is_unsigned) {
      continue;
    }
    size_t b1 = next_real(f, k);
    size_t lo = b1 == NO_INDEX ? NO_INDEX : next_real(f, b1);
    size_t b2 = lo == NO_INDEX ? NO_INDEX : next_real(f, lo);
    if (b2 == NO_INDEX || b2 >= v->latch) {
      continue;
    }
    const IRInstruction *branch = &f->instructions[b1];
    const IRInstruction *low = &f->instructions[lo];
    const IRInstruction *branch2 = &f->instructions[b2];
    if (!trap_branch(branch) || !same_operand(&branch->lhs, &high->dest) ||
        low->op != IR_OP_BINARY || !low->text || strcmp(low->text, ">=") ||
        !same_operand(&low->lhs, v->counter) ||
        low->rhs.kind != IR_OPERAND_INT || low->rhs.int_value != 0 ||
        !trap_branch(branch2) || !same_operand(&branch2->lhs, &low->dest) ||
        strcmp(branch->text, branch2->text) != 0 ||
        !invariant(v, &high->rhs, 0)) {
      continue;
    }
    v->covered = realloc(v->covered, (v->covered_count + 1u) * sizeof(Covered));
    v->covered[v->covered_count].compare = k;
    v->covered[v->covered_count].low = lo;
    v->covered[v->covered_count].extent = &high->rhs;
    v->covered[v->covered_count].null_branch = NO_INDEX;
    v->covered[v->covered_count].null_ok = NO_INDEX;
    v->covered_count++;
  }
  for (size_t k = v->exit + 1u; k < v->latch; k++) {
    const IRInstruction *branch = &f->instructions[k];
    if (branch->op != IR_OP_BRANCH_ZERO || !starts(branch->text, "ir_trap_null") ||
        !invariant(v, &branch->lhs, 0)) {
      continue;
    }
    size_t jump = next_real(f, k);
    size_t trap = jump == NO_INDEX ? NO_INDEX : next_real(f, jump);
    if (trap == NO_INDEX || f->instructions[jump].op != IR_OP_JUMP ||
        f->instructions[trap].op != IR_OP_LABEL ||
        strcmp(f->instructions[trap].text, branch->text) != 0) {
      continue;
    }
    size_t ok = label_at(f, f->instructions[jump].text);
    if (ok == NO_INDEX || ok <= trap || ok >= v->latch) {
      continue;
    }
    v->covered = realloc(v->covered, (v->covered_count + 1u) * sizeof(Covered));
    v->covered[v->covered_count].compare = NO_INDEX;
    v->covered[v->covered_count].low = NO_INDEX;
    v->covered[v->covered_count].extent = &branch->lhs;
    v->covered[v->covered_count].null_branch = k;
    v->covered[v->covered_count].null_ok = ok;
    v->covered_count++;
  }
}

static int covered_branch(const Version *v, size_t at) {
  const IRFunction *f = v->f;
  for (size_t i = 0; i < v->covered_count; i++) {
    if (v->covered[i].null_branch != NO_INDEX) {
      if (at >= v->covered[i].null_branch && at < v->covered[i].null_ok) {
        return 1;
      }
      continue;
    }
    size_t compare = v->covered[i].compare;
    size_t low = v->covered[i].low;
    size_t b1 = next_real(f, compare);
    size_t b2 = next_real(f, low);
    if (at == compare || at == b1 || at == low || at == b2) {
      return 1;
    }
    size_t jump = next_real(f, b2);
    if (jump == NO_INDEX || f->instructions[jump].op != IR_OP_JUMP ||
        at < jump) {
      continue;
    }
    size_t ok = label_at(f, f->instructions[jump].text);
    size_t trap = next_real(f, jump);
    if (ok != NO_INDEX && ok > jump && trap != NO_INDEX &&
        f->instructions[trap].op == IR_OP_LABEL &&
        strcmp(f->instructions[trap].text, f->instructions[b1].text) == 0 &&
        at < ok) {
      return 1;
    }
  }
  return 0;
}

static char *suffixed(const char *name, unsigned id) {
  char buffer[256];
  snprintf(buffer, sizeof(buffer), "%s_v%u", name, id);
  return mettle_strdup(buffer);
}

static const char *lookup(const Rename *map, size_t count, const char *from) {
  for (size_t i = 0; i < count; i++) {
    if (strcmp(map[i].from, from) == 0) {
      return map[i].to;
    }
  }
  return NULL;
}

static void push_pre(Version *v, IRInstruction *in) {
  if (v->pre_count == v->pre_cap) {
    v->pre_cap = v->pre_cap ? v->pre_cap * 2u : 16u;
    v->pre = realloc(v->pre, v->pre_cap * sizeof(IRInstruction));
  }
  in->location = v->f->instructions[v->head].location;
  v->pre[v->pre_count++] = *in;
}

static void copy_extra(IRInstruction *out, const IRInstruction *in) {
  out->inline_site = in->inline_site;
  out->cold_path = in->cold_path;
  out->expansion_note = in->expansion_note;
  out->effect_signature = in->effect_signature;
  out->c_variadic_fixed = in->c_variadic_fixed;
  out->uniform_branch = in->uniform_branch;
  out->uniform_value = in->uniform_value;
}

static int hoist(Version *v, const IROperand *o, IROperand *out, int depth) {
  if (o->kind != IR_OPERAND_TEMP) {
    return ir_operand_clone(o, out);
  }
  size_t count = 0;
  size_t at = defs_in(v, o, &count);
  if (!count) {
    return ir_operand_clone(o, out);
  }
  const char *done = lookup(v->hoisted, v->hoisted_count, o->name);
  if (done) {
    *out = ir_operand_temp(done);
    out->float_bits = o->float_bits;
    return 1;
  }
  if (depth > 16) {
    return 0;
  }
  const IRInstruction *src = &v->f->instructions[at];
  IRInstruction copy;
  if (!ir_clone_instruction_plain(src, &copy)) {
    return 0;
  }
  copy_extra(&copy, src);
  IROperand lhs, rhs;
  memset(&lhs, 0, sizeof(lhs));
  memset(&rhs, 0, sizeof(rhs));
  if (!hoist(v, &src->lhs, &lhs, depth + 1) ||
      !hoist(v, &src->rhs, &rhs, depth + 1)) {
    ir_instruction_destroy_storage(&copy);
    return 0;
  }
  ir_operand_destroy(&copy.lhs);
  ir_operand_destroy(&copy.rhs);
  copy.lhs = lhs;
  copy.rhs = rhs;
  char name[256];
  snprintf(name, sizeof(name), "%s_g%u", o->name, v->id);
  ir_operand_destroy(&copy.dest);
  copy.dest = ir_operand_temp(name);
  copy.dest.float_bits = src->dest.float_bits;
  v->hoisted = realloc(v->hoisted, (v->hoisted_count + 1u) * sizeof(Rename));
  v->hoisted[v->hoisted_count].from = mettle_strdup(o->name);
  v->hoisted[v->hoisted_count].to = mettle_strdup(name);
  v->hoisted_count++;
  push_pre(v, &copy);
  *out = ir_operand_temp(name);
  out->float_bits = o->float_bits;
  return 1;
}

static void guard_compare(Version *v, const IRInstruction *shape,
                          const char *op, IROperand lhs, IROperand rhs,
                          const char *slow) {
  char name[64];
  snprintf(name, sizeof(name), ".tvg%u_%zu", v->id, v->pre_count);
  IRInstruction cmp;
  memset(&cmp, 0, sizeof(cmp));
  cmp.op = IR_OP_BINARY;
  cmp.text = mettle_strdup(op);
  cmp.dest = ir_operand_temp(name);
  cmp.lhs = lhs;
  cmp.rhs = rhs;
  cmp.is_unsigned = shape->is_unsigned;
  cmp.value_type = shape->value_type;
  push_pre(v, &cmp);
  IRInstruction branch;
  memset(&branch, 0, sizeof(branch));
  branch.op = IR_OP_BRANCH_ZERO;
  branch.text = mettle_strdup(slow);
  branch.lhs = ir_operand_temp(name);
  push_pre(v, &branch);
}

static int same_hoisted(const IROperand *a, const IROperand *b) {
  return same_operand(a, b);
}

static const char *declared_type(const IRFunction *f, const char *name) {
  for (size_t p = 0; p < f->parameter_count; p++) {
    if (f->parameter_names[p] && strcmp(f->parameter_names[p], name) == 0) {
      return f->parameter_types ? f->parameter_types[p] : NULL;
    }
  }
  for (size_t k = 0; k < f->instruction_count; k++) {
    const IRInstruction *in = &f->instructions[k];
    if (in->op == IR_OP_DECLARE_LOCAL &&
        named(&in->dest, IR_OPERAND_SYMBOL, name)) {
      return in->text;
    }
  }
  return NULL;
}

static int counter_most(const IRFunction *f, const char *name,
                        long long *most) {
  static const struct {
    const char *type;
    long long most;
  } widths[] = {{"int8", 127},         {"int16", 32767},
                {"int32", 2147483647}, {"int64", 0},
                {"uint8", 255},        {"uint16", 65535},
                {"uint32", 4294967295LL}, {"uint64", 0}};
  const char *type = declared_type(f, name);
  for (size_t i = 0; type && i < sizeof(widths) / sizeof(widths[0]); i++) {
    if (strcmp(type, widths[i].type) == 0) {
      *most = widths[i].most;
      return 1;
    }
  }
  return 0;
}

static void restate_start(Version *v) {
  const IRFunction *f = v->f;
  for (size_t k = v->head; k-- > 0;) {
    const IRInstruction *in = &f->instructions[k];
    if (in->op == IR_OP_LABEL || is_jump(in) || in->op == IR_OP_RETURN) {
      return;
    }
    if (!dest_defines(in) || !same_operand(&in->dest, v->counter)) {
      continue;
    }
    IRInstruction again;
    if (in->op == IR_OP_ASSIGN && in->lhs.kind == IR_OPERAND_INT &&
        ir_clone_instruction_plain(in, &again)) {
      copy_extra(&again, in);
      push_pre(v, &again);
    }
    return;
  }
}

static int build_guard(Version *v, const char *slow) {
  IRFunction *f = v->f;
  size_t first_bounds = NO_INDEX;
  for (size_t i = 0; i < v->covered_count && first_bounds == NO_INDEX; i++) {
    if (v->covered[i].null_branch == NO_INDEX) {
      first_bounds = i;
    }
  }
  if (first_bounds != NO_INDEX) {
    const IRInstruction *low = &f->instructions[v->covered[first_bounds].low];
    IROperand counter, zero;
    if (!ir_operand_clone(v->counter, &counter) ||
        !ir_operand_clone(&low->rhs, &zero)) {
      return 0;
    }
    guard_compare(v, low, ">=", counter, zero, slow);
    long long most = 0;
    if (!counter_most(f, v->counter->name, &most)) {
      return 0;
    }
    if (most) {
      IROperand bound;
      if (!hoist(v, v->bound, &bound, 0)) {
        return 0;
      }
      guard_compare(v, &f->instructions[v->test], "<=", bound,
                    ir_operand_int(most), slow);
    }
  }
  IROperand *done = calloc(v->covered_count, sizeof(IROperand));
  size_t done_count = 0;
  int ok = 1;
  for (size_t i = 0; i < v->covered_count && ok; i++) {
    IROperand extent, bound;
    int is_null = v->covered[i].null_branch != NO_INDEX;
    memset(&extent, 0, sizeof(extent));
    memset(&bound, 0, sizeof(bound));
    if (!hoist(v, v->covered[i].extent, &extent, 0)) {
      ok = 0;
      break;
    }
    int seen = 0;
    for (size_t j = 0; j < done_count && !seen; j++) {
      seen = same_hoisted(&done[j], &extent);
    }
    if (seen) {
      ir_operand_destroy(&extent);
      continue;
    }
    if ((!is_null && !hoist(v, v->bound, &bound, 0)) ||
        !ir_operand_clone(&extent, &done[done_count])) {
      ir_operand_destroy(&extent);
      ok = 0;
      break;
    }
    done_count++;
    if (is_null) {
      guard_compare(v, &f->instructions[v->covered[i].null_branch], "!=",
                    extent, ir_operand_int(0), slow);
    } else {
      guard_compare(v, &f->instructions[v->covered[i].compare], "<=", bound,
                    extent, slow);
    }
  }
  for (size_t j = 0; j < done_count; j++) {
    ir_operand_destroy(&done[j]);
  }
  free(done);
  if (ok) {
    restate_start(v);
  }
  return ok;
}

static void rename_operand(IROperand *o, const Version *v) {
  if (o->kind != IR_OPERAND_TEMP || !o->name) {
    return;
  }
  const char *to = lookup(v->temps, v->temp_count, o->name);
  if (to) {
    int bits = o->float_bits;
    ir_operand_destroy(o);
    *o = ir_operand_temp(to);
    o->float_bits = bits;
  }
}

static int used_outside(const Version *v, const char *temp) {
  for (size_t k = 0; k < v->f->instruction_count; k++) {
    if ((k < v->head || k > v->latch) && mentions(&v->f->instructions[k], temp)) {
      return 1;
    }
  }
  return 0;
}

static int collect_temps(Version *v) {
  for (size_t k = v->head; k <= v->latch; k++) {
    const IRInstruction *in = &v->f->instructions[k];
    if (!dest_defines(in) || in->dest.kind != IR_OPERAND_TEMP ||
        !in->dest.name ||
        lookup(v->temps, v->temp_count, in->dest.name)) {
      continue;
    }
    if (used_outside(v, in->dest.name)) {
      return 0;
    }
    v->temps = realloc(v->temps, (v->temp_count + 1u) * sizeof(Rename));
    v->temps[v->temp_count].from = mettle_strdup(in->dest.name);
    v->temps[v->temp_count].to = suffixed(in->dest.name, v->id);
    v->temp_count++;
  }
  return 1;
}

static int in_loop_label(const Version *v, const char *name) {
  size_t at = label_at(v->f, name);
  return at != NO_INDEX && at >= v->head && at < v->end;
}

static int copy_loop(Version *v, IRInstruction **out, size_t *count) {
  IRFunction *f = v->f;
  size_t cap = v->latch - v->head + 1u;
  IRInstruction *copy = calloc(cap, sizeof(IRInstruction));
  size_t n = 0;
  for (size_t k = v->head; k <= v->latch; k++) {
    const IRInstruction *in = &f->instructions[k];
    if (in->op == IR_OP_NOP || in->op == IR_OP_DECLARE_LOCAL ||
        covered_branch(v, k)) {
      continue;
    }
    IRInstruction *c = &copy[n];
    if (!ir_clone_instruction_plain(in, c)) {
      for (size_t i = 0; i < n; i++) {
        ir_instruction_destroy_storage(&copy[i]);
      }
      free(copy);
      return 0;
    }
    copy_extra(c, in);
    n++;
    if ((in->op == IR_OP_LABEL || is_jump(in)) && in->text &&
        in_loop_label(v, in->text)) {
      char *to = suffixed(in->text, v->id);
      mettle_free_string(c->text);
      c->text = to;
    }
    rename_operand(&c->dest, v);
    rename_operand(&c->lhs, v);
    rename_operand(&c->rhs, v);
    for (size_t a = 0; a < c->argument_count; a++) {
      rename_operand(&c->arguments[a], v);
    }
  }
  *out = copy;
  *count = n;
  return 1;
}

static void free_version(Version *v) {
  for (size_t i = 0; i < v->temp_count; i++) {
    mettle_free_string(v->temps[i].from);
    mettle_free_string(v->temps[i].to);
  }
  for (size_t i = 0; i < v->hoisted_count; i++) {
    mettle_free_string(v->hoisted[i].from);
    mettle_free_string(v->hoisted[i].to);
  }
  for (size_t i = 0; i < v->pre_count; i++) {
    ir_instruction_destroy_storage(&v->pre[i]);
  }
  free(v->temps);
  free(v->hoisted);
  free(v->pre);
  free(v->covered);
}

static size_t splice(Version *v, IRInstruction *copy, size_t copy_count,
                     const char *slow) {
  IRFunction *f = v->f;
  size_t decls = 0;
  for (size_t k = v->head; k <= v->latch; k++) {
    decls += f->instructions[k].op == IR_OP_DECLARE_LOCAL;
  }
  size_t total = f->instruction_count + decls + v->pre_count + copy_count + 1u;
  IRInstruction *all = calloc(total, sizeof(IRInstruction));
  size_t n = v->head;
  SourceLocation at = f->instructions[v->head].location;
  memcpy(all, f->instructions, v->head * sizeof(IRInstruction));
  for (size_t k = v->head; k <= v->latch; k++) {
    if (f->instructions[k].op == IR_OP_DECLARE_LOCAL) {
      all[n++] = f->instructions[k];
      memset(&f->instructions[k], 0, sizeof(IRInstruction));
      f->instructions[k].op = IR_OP_NOP;
    }
  }
  memcpy(&all[n], v->pre, v->pre_count * sizeof(IRInstruction));
  n += v->pre_count;
  v->pre_count = 0;
  size_t fast = n;
  memcpy(&all[n], copy, copy_count * sizeof(IRInstruction));
  n += copy_count;
  memcpy(&all[n], &f->instructions[v->end],
         (f->instruction_count - v->end) * sizeof(IRInstruction));
  n += f->instruction_count - v->end;
  all[n].op = IR_OP_LABEL;
  all[n].text = mettle_strdup(slow);
  all[n].location = at;
  n++;
  memcpy(&all[n], &f->instructions[v->head],
         (v->latch + 1u - v->head) * sizeof(IRInstruction));
  n += v->latch + 1u - v->head;
  free(f->instructions);
  f->instructions = all;
  f->instruction_count = n;
  f->instruction_capacity = total;
  return fast;
}

static size_t version_at(IRFunction *f, size_t head) {
  Version v;
  memset(&v, 0, sizeof(v));
  v.f = f;
  if (!frame_loop(&v, head)) {
    return head + 1u;
  }
  find_covered(&v);
  if (!v.covered_count) {
    free_version(&v);
    return head + 1u;
  }
  v.id = __atomic_fetch_add(&g_version_id, 1u, __ATOMIC_RELAXED);
  char slow[96];
  snprintf(slow, sizeof(slow), "ir_bounds_slow_%u", v.id);
  IRInstruction *copy = NULL;
  size_t copy_count = 0;
  if (!collect_temps(&v) || !build_guard(&v, slow) ||
      !copy_loop(&v, &copy, &copy_count)) {
    free_version(&v);
    return head + 1u;
  }
  size_t fast = splice(&v, copy, copy_count, slow);
  free(copy);
  free_version(&v);
  return fast + 1u;
}

static size_t past_slow_path(const IRFunction *f, size_t head) {
  const IRInstruction *label = &f->instructions[head];
  size_t before = prev_real(f, head);
  if (label->op != IR_OP_LABEL || !label->text || before == NO_INDEX ||
      f->instructions[before].op != IR_OP_LABEL ||
      !starts(f->instructions[before].text, "ir_bounds_slow_")) {
    return NO_INDEX;
  }
  size_t latch = head;
  for (size_t k = head + 1u; k < f->instruction_count; k++) {
    const IRInstruction *in = &f->instructions[k];
    if (in->op == IR_OP_JUMP && in->text && strcmp(in->text, label->text) == 0) {
      latch = k;
    }
  }
  return latch + 1u;
}

size_t ir_bounds_version_loops(IRFunction *f) {
  size_t versioned = 0;
  for (size_t k = 0; f && k < f->instruction_count;) {
    size_t past = past_slow_path(f, k);
    size_t next = past != NO_INDEX ? past : version_at(f, k);
    versioned += past == NO_INDEX && next != k + 1u;
    k = next;
  }
  return versioned;
}
