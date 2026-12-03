#include "codegen/binary/riscv_facts.h"
#include "codegen/binary/riscv_ir_internal.h"
#include "codegen/binary/riscv_mir_objective.h"
#include "codegen/binary/riscv_mir_opt.h"
#include "mtlc/type.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RB_MIN_BYTES 32
#define RB_MAX_ADDRS 2
#define RB_MAX_ELEMENT 2
#define RB_CODE_PER_IR 2
#define RB_SITE_BYTES 24
#define RB_KEEP_BYTES 40
#define RB_FILL_BYTES 80
#define RB_COPY_BYTES 84
#define RB_IMAGE_SHARE 2

typedef struct {
  IRFunction *fn;
  int word;
  int fill_ok;
  int copy_ok;
  int serial;
  int keep;
  size_t appended;
} RbFunc;

typedef struct {
  const char *name;
  const IROperand *base;
  int scaled;
} RbAddr;

typedef struct {
  int head;
  int test;
  int first;
  int jump;
  int inc;
  int load;
  int store;
  const char *exit;
  const char *counter;
  const char *offset;
  const char *step;
  int shift;
  RbAddr addr[RB_MAX_ADDRS];
  int naddr;
} RbLoop;

typedef struct {
  IROperand counter;
  IROperand bound;
  IROperand dst;
  IROperand src;
  IROperand value;
  int is_unsigned;
  int copy;
  int shift;
} RbPlan;

static int rb_named(const IROperand *op, const char *name) {
  return name &&
         (op->kind == IR_OPERAND_TEMP || op->kind == IR_OPERAND_SYMBOL) &&
         op->name && strcmp(op->name, name) == 0;
}

static int rb_is_binary(const IRInstruction *in, const char *text) {
  return in->op == IR_OP_BINARY && in->text && strcmp(in->text, text) == 0;
}

static int rb_next_real(const IRFunction *fn, int i) {
  while (i < (int)fn->instruction_count &&
         fn->instructions[i].op == IR_OP_NOP) {
    i++;
  }
  return i;
}

static int rb_mentions(const IRInstruction *in, const char *name) {
  size_t k;
  if (rb_named(&in->dest, name) || rb_named(&in->lhs, name) ||
      rb_named(&in->rhs, name)) {
    return 1;
  }
  for (k = 0; k < in->argument_count; k++) {
    if (rb_named(&in->arguments[k], name)) {
      return 1;
    }
  }
  return 0;
}

static int rb_label_uses(const IRFunction *fn, const char *label) {
  size_t i;
  int n = 0;
  for (i = 0; i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    size_t k;
    if (in->op != IR_OP_LABEL && in->text && strcmp(in->text, label) == 0) {
      n++;
    }
    for (k = 0; k < in->argument_count; k++) {
      if (in->arguments[k].kind == IR_OPERAND_LABEL &&
          in->arguments[k].name && strcmp(in->arguments[k].name, label) == 0) {
        n++;
      }
    }
  }
  return n;
}

static int rb_writes(const IRInstruction *in, const char *name) {
  return in->op != IR_OP_STORE && in->op != IR_OP_DECLARE_LOCAL &&
         ir_instruction_writes_destination(in) && rb_named(&in->dest, name);
}

static int rb_writes_in(const IRFunction *fn, const char *name, int from,
                        int to) {
  int n = 0;
  int i;
  for (i = from; i <= to; i++) {
    n += rb_writes(&fn->instructions[i], name);
  }
  return n;
}

static int rb_used_outside(const IRFunction *fn, const char *name, int from,
                           int to) {
  size_t i;
  for (i = 0; i < fn->instruction_count; i++) {
    if (((int)i < from || (int)i > to) &&
        fn->instructions[i].op != IR_OP_DECLARE_LOCAL &&
        rb_mentions(&fn->instructions[i], name)) {
      return 1;
    }
  }
  return 0;
}

static int rb_address_taken(const IRFunction *fn, const char *name) {
  size_t i;
  for (i = 0; i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    if (in->op == IR_OP_ADDRESS_OF && rb_named(&in->lhs, name)) {
      return 1;
    }
  }
  return 0;
}

static const MtlcType *rb_local_type(const IRFunction *fn, const char *name,
                                     int *found) {
  const MtlcType *type = NULL;
  size_t i;
  *found = 0;
  for (i = 0; i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    if (in->op != IR_OP_DECLARE_LOCAL || !rb_named(&in->dest, name)) {
      continue;
    }
    if (*found && type != in->value_type) {
      return NULL;
    }
    type = in->value_type;
    *found = 1;
  }
  return type;
}

static int rb_is_param(const IRFunction *fn, const char *name) {
  size_t k;
  for (k = 0; k < fn->parameter_count; k++) {
    if (fn->parameter_names[k] && strcmp(fn->parameter_names[k], name) == 0) {
      return 1;
    }
  }
  return 0;
}

static int rb_invariant(const RbFunc *r, const RbLoop *l, const IROperand *op) {
  int found = 0;
  if (op->kind == IR_OPERAND_INT) {
    return 1;
  }
  if ((op->kind != IR_OPERAND_TEMP && op->kind != IR_OPERAND_SYMBOL) ||
      !op->name || rb_named(op, l->counter) ||
      rb_writes_in(r->fn, op->name, l->head, l->jump) > 0) {
    return 0;
  }
  if (op->kind == IR_OPERAND_TEMP) {
    return 1;
  }
  rb_local_type(r->fn, op->name, &found);
  return (found || rb_is_param(r->fn, op->name)) &&
         !rb_address_taken(r->fn, op->name);
}

static int rb_counter_ok(const RbFunc *r, const RbLoop *l, int is_unsigned) {
  int found = 0;
  const MtlcType *t = rb_local_type(r->fn, l->counter, &found);
  return found && t && mtlc_type_is_integer(t) && t->size > 0 &&
         (int)t->size <= r->word &&
         (mtlc_type_is_unsigned(t) != 0) == (is_unsigned != 0) &&
         !rb_address_taken(r->fn, l->counter) &&
         rb_writes_in(r->fn, l->counter, l->head, l->jump) == 1;
}

static int rb_header(const RbFunc *r, RbLoop *l) {
  const IRFunction *fn = r->fn;
  const IRInstruction *label = &fn->instructions[l->head];
  const IRInstruction *test;
  const IRInstruction *br;
  int b;
  l->test = rb_next_real(fn, l->head + 1);
  b = rb_next_real(fn, l->test + 1);
  if (b >= (int)fn->instruction_count || !label->text) {
    return 0;
  }
  test = &fn->instructions[l->test];
  br = &fn->instructions[b];
  if (!rb_is_binary(test, "<") || test->dest.kind != IR_OPERAND_TEMP ||
      test->lhs.kind != IR_OPERAND_SYMBOL || !test->lhs.name ||
      br->op != IR_OP_BRANCH_ZERO || !br->text ||
      !rb_named(&br->lhs, test->dest.name)) {
    return 0;
  }
  l->counter = test->lhs.name;
  l->exit = br->text;
  l->first = b + 1;
  return 1;
}

static int rb_find_jump(const RbFunc *r, RbLoop *l) {
  const IRFunction *fn = r->fn;
  const char *head = fn->instructions[l->head].text;
  int i;
  int after;
  for (i = l->first; i < (int)fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    if (in->op == IR_OP_JUMP && in->text && strcmp(in->text, head) == 0) {
      break;
    }
    if (in->op == IR_OP_LABEL || in->op == IR_OP_JUMP ||
        in->op == IR_OP_BRANCH_ZERO || in->op == IR_OP_BRANCH_EQ ||
        in->op == IR_OP_RETURN) {
      return 0;
    }
  }
  if (i >= (int)fn->instruction_count) {
    return 0;
  }
  l->jump = i;
  after = rb_next_real(fn, i + 1);
  return after < (int)fn->instruction_count &&
         fn->instructions[after].op == IR_OP_LABEL &&
         fn->instructions[after].text &&
         strcmp(fn->instructions[after].text, l->exit) == 0 &&
         rb_label_uses(fn, head) == 1;
}

static int rb_addr_of(const RbLoop *l, const IROperand *op) {
  int k;
  for (k = 0; k < l->naddr; k++) {
    if (rb_named(op, l->addr[k].name)) {
      return k;
    }
  }
  return -1;
}

static int rb_index_side(const RbLoop *l, const IROperand *op) {
  if (rb_named(op, l->counter)) {
    return 1;
  }
  return l->offset && rb_named(op, l->offset) ? 2 : 0;
}

static int rb_body_address(RbLoop *l, const IRInstruction *in) {
  int left = rb_index_side(l, &in->lhs);
  int right = rb_index_side(l, &in->rhs);
  if (in->dest.kind != IR_OPERAND_TEMP || l->naddr >= RB_MAX_ADDRS ||
      (left != 0) == (right != 0)) {
    return 0;
  }
  l->addr[l->naddr].name = in->dest.name;
  l->addr[l->naddr].base = left ? &in->rhs : &in->lhs;
  l->addr[l->naddr].scaled = (left ? left : right) == 2;
  l->naddr++;
  return 1;
}

static int rb_body_offset(RbLoop *l, const IRInstruction *in) {
  int64_t c = in->rhs.kind == IR_OPERAND_INT ? in->rhs.int_value : 0;
  if (l->offset || in->dest.kind != IR_OPERAND_TEMP ||
      !rb_named(&in->lhs, l->counter)) {
    return 0;
  }
  if (rb_is_binary(in, "<<") && c >= 1 && c <= 3) {
    l->shift = (int)c;
  } else if (rb_is_binary(in, "*") && (c == 2 || c == 4 || c == 8)) {
    l->shift = c == 2 ? 1 : c == 4 ? 2 : 3;
  } else {
    return 0;
  }
  l->offset = in->dest.name;
  return 1;
}

static int rb_plain_memory(const IRInstruction *in) {
  return !in->is_volatile && in->memory_order == MTLC_MEMORY_ORDER_DEFAULT &&
         in->rhs.kind == IR_OPERAND_INT;
}

static int rb_is_increment(const RbLoop *l, const IRInstruction *in) {
  return rb_is_binary(in, "+") && rb_named(&in->lhs, l->counter) &&
         in->rhs.kind == IR_OPERAND_INT && in->rhs.int_value == 1 &&
         (in->dest.kind == IR_OPERAND_TEMP ||
          in->dest.kind == IR_OPERAND_SYMBOL) &&
         in->dest.name;
}

static int rb_body_step(RbLoop *l, int i, const IRInstruction *in) {
  if (l->step) {
    l->inc = i;
    return in->op == IR_OP_ASSIGN && rb_named(&in->dest, l->counter) &&
           rb_named(&in->lhs, l->step);
  }
  if (rb_named(&in->dest, l->counter)) {
    l->inc = i;
    return rb_is_increment(l, in);
  }
  if (l->inc >= 0) {
    return 0;
  }
  if (rb_is_increment(l, in)) {
    l->step = in->dest.name;
    return 1;
  }
  if (rb_is_binary(in, "<<") || rb_is_binary(in, "*")) {
    return rb_body_offset(l, in);
  }
  if (rb_is_binary(in, "+")) {
    return rb_body_address(l, in);
  }
  if (in->op == IR_OP_LOAD && l->load < 0 && l->store < 0 &&
      in->dest.kind == IR_OPERAND_TEMP && rb_plain_memory(in) &&
      rb_addr_of(l, &in->lhs) >= 0) {
    l->load = i;
    return 1;
  }
  if (in->op == IR_OP_STORE && l->store < 0 && rb_plain_memory(in) &&
      rb_addr_of(l, &in->dest) >= 0) {
    l->store = i;
    return 1;
  }
  return 0;
}

static int rb_body(const RbFunc *r, RbLoop *l) {
  int i;
  l->inc = -1;
  l->load = -1;
  l->store = -1;
  l->shift = 0;
  l->offset = NULL;
  l->step = NULL;
  l->naddr = 0;
  for (i = l->first; i < l->jump; i++) {
    const IRInstruction *in = &r->fn->instructions[i];
    if (in->op != IR_OP_NOP && !rb_body_step(l, i, in)) {
      return 0;
    }
  }
  return l->inc >= 0 && l->store >= 0;
}

static int rb_splat(int64_t v, int size) {
  int64_t b = v & 255;
  int k;
  for (k = 1; k < size; k++) {
    if (((v >> (8 * k)) & 255) != b) {
      return 0;
    }
  }
  return 1;
}

static int rb_temps_private(const RbFunc *r, const RbLoop *l) {
  int k;
  if ((l->offset && rb_used_outside(r->fn, l->offset, l->first, l->jump)) ||
      (l->step && (rb_used_outside(r->fn, l->step, l->first, l->jump) ||
                   rb_writes_in(r->fn, l->step, l->first, l->jump) != 1 ||
                   rb_address_taken(r->fn, l->step)))) {
    return 0;
  }
  for (k = 0; k < l->naddr; k++) {
    if (rb_used_outside(r->fn, l->addr[k].name, l->first, l->jump) ||
        !rb_invariant(r, l, l->addr[k].base)) {
      return 0;
    }
  }
  return l->load < 0 ||
         !rb_used_outside(r->fn, r->fn->instructions[l->load].dest.name,
                          l->first, l->jump);
}

static int rb_access_scale(const RbLoop *l, const IROperand *addr) {
  const RbAddr *a = &l->addr[rb_addr_of(l, addr)];
  return a->scaled ? 1 << l->shift : 1;
}

static int rb_shape(const RbFunc *r, const RbLoop *l, RbPlan *p) {
  const IRInstruction *st = &r->fn->instructions[l->store];
  const IRInstruction *ld = l->load >= 0 ? &r->fn->instructions[l->load] : NULL;
  int64_t size = st->rhs.int_value;
  if (size > (r->keep && r->word > 4 ? 4 : RB_MAX_ELEMENT) ||
      size != rb_access_scale(l, &st->dest) ||
      (ld && (ld->rhs.int_value != size ||
              rb_access_scale(l, &ld->lhs) != size ||
              !rb_named(&st->lhs, ld->dest.name))) ||
      !rb_temps_private(r, l)) {
    return 0;
  }
  if (!ld && (!rb_invariant(r, l, &st->lhs) ||
              (size > 1 && (st->lhs.kind != IR_OPERAND_INT ||
                            !rb_splat(st->lhs.int_value, (int)size))))) {
    return 0;
  }
  p->copy = ld != NULL;
  p->shift = size == 1 ? 0 : l->shift;
  return p->copy ? r->copy_ok : r->fill_ok;
}

static int rb_match(const RbFunc *r, int head, RbLoop *l, RbPlan *p) {
  const IRInstruction *test;
  const IRInstruction *st;
  memset(l, 0, sizeof(*l));
  l->head = head;
  if (!rb_header(r, l) || !rb_find_jump(r, l) || !rb_body(r, l) ||
      rb_next_real(r->fn, l->inc + 1) != l->jump) {
    return 0;
  }
  test = &r->fn->instructions[l->test];
  if (!rb_counter_ok(r, l, test->is_unsigned) ||
      test->rhs.kind == IR_OPERAND_INT || !rb_invariant(r, l, &test->rhs) ||
      !rb_shape(r, l, p)) {
    return 0;
  }
  st = &r->fn->instructions[l->store];
  p->is_unsigned = test->is_unsigned;
  p->counter = ir_operand_copy(&test->lhs);
  p->bound = ir_operand_copy(&test->rhs);
  p->dst = ir_operand_copy(l->addr[rb_addr_of(l, &st->dest)].base);
  p->value = ir_operand_copy(&st->lhs);
  p->src = l->load >= 0 ? ir_operand_copy(l->addr[rb_addr_of(
                              l, &r->fn->instructions[l->load].lhs)].base)
                        : ir_operand_none();
  return 1;
}

static void rb_plan_free(RbPlan *p) {
  ir_operand_destroy(&p->counter);
  ir_operand_destroy(&p->bound);
  ir_operand_destroy(&p->dst);
  ir_operand_destroy(&p->src);
  ir_operand_destroy(&p->value);
}

static int rb_name_free(const IRFunction *fn, const char *name) {
  size_t i;
  for (i = 0; i < fn->instruction_count; i++) {
    if (rb_mentions(&fn->instructions[i], name)) {
      return 0;
    }
  }
  return 1;
}

static IROperand rb_temp(RbFunc *r) {
  char name[32];
  do {
    snprintf(name, sizeof(name), "__rvb_%d", r->serial++);
  } while (!rb_name_free(r->fn, name));
  return ir_operand_temp(name);
}

static SourceLocation rb_where(const RbFunc *r, int at) {
  size_t i = (size_t)at < r->fn->instruction_count
                 ? (size_t)at
                 : r->fn->instruction_count - 1;
  return r->fn->instructions[i].location;
}

static int rb_put(RbFunc *r, int *at, IRInstruction *in) {
  int ok;
  in->location = rb_where(r, *at);
  ok = ir_function_insert_instruction(r->fn, (size_t)*at, in);
  ir_operand_destroy(&in->dest);
  ir_operand_destroy(&in->lhs);
  ir_operand_destroy(&in->rhs);
  if (ok) {
    (*at)++;
  }
  return ok;
}

static int rb_op(RbFunc *r, int *at, const char *text, IROperand dest,
                 const IROperand *lhs, const IROperand *rhs, int is_unsigned) {
  IRInstruction in;
  memset(&in, 0, sizeof(in));
  in.op = IR_OP_BINARY;
  in.text = (char *)text;
  in.dest = dest;
  in.lhs = ir_operand_copy(lhs);
  in.rhs = ir_operand_copy(rhs);
  in.is_unsigned = is_unsigned;
  return rb_put(r, at, &in);
}

static int rb_branch(RbFunc *r, int *at, IROpcode op, const IROperand *cond,
                     const char *label) {
  IRInstruction in;
  memset(&in, 0, sizeof(in));
  in.op = op;
  in.text = (char *)label;
  in.lhs = cond ? ir_operand_copy(cond) : ir_operand_none();
  in.dest = ir_operand_none();
  in.rhs = ir_operand_none();
  return rb_put(r, at, &in);
}

static int rb_scaled(RbFunc *r, int *at, const IROperand *v, int shift,
                     IROperand *out) {
  IROperand amount = ir_operand_int(shift);
  if (shift == 0) {
    *out = ir_operand_copy(v);
    return 1;
  }
  *out = rb_temp(r);
  return rb_op(r, at, "<<", ir_operand_copy(out), v, &amount, 0);
}

static int rb_call(RbFunc *r, int *at, const RbPlan *p, const IROperand *dst,
                   const IROperand *src, const IROperand *bytes) {
  IRInstruction in;
  IROperand args[3];
  int ok;
  memset(&in, 0, sizeof(in));
  args[0] = ir_operand_copy(dst);
  args[1] = ir_operand_copy(p->copy ? src : &p->value);
  args[2] = ir_operand_copy(bytes);
  in.op = IR_OP_CALL;
  in.text = (char *)(p->copy ? "memcpy" : "memset");
  in.arguments = args;
  in.argument_count = 3;
  in.location = rb_where(r, *at);
  ok = ir_function_insert_instruction(r->fn, (size_t)*at, &in);
  if (ok) {
    r->fn->instructions[*at].cold_path = (unsigned char)r->keep;
  }
  ir_operand_destroy(&args[0]);
  ir_operand_destroy(&args[1]);
  ir_operand_destroy(&args[2]);
  if (ok) {
    (*at)++;
  }
  return ok;
}

static int rb_finish(RbFunc *r, int *at, const RbPlan *p, const char *exit) {
  IRInstruction in;
  memset(&in, 0, sizeof(in));
  in.op = IR_OP_ASSIGN;
  in.dest = ir_operand_copy(&p->counter);
  in.lhs = ir_operand_copy(&p->bound);
  in.rhs = ir_operand_none();
  return rb_put(r, at, &in) && rb_branch(r, at, IR_OP_JUMP, NULL, exit);
}

static int rb_emit_body(RbFunc *r, int *at, const RbPlan *p,
                        const IROperand *bytes, const char *exit) {
  IROperand off;
  IROperand dst = rb_temp(r);
  IROperand src = rb_temp(r);
  int ok = rb_scaled(r, at, &p->counter, p->shift, &off) &&
           rb_op(r, at, "+", ir_operand_copy(&dst), &p->dst, &off, 0) &&
           (!p->copy ||
            rb_op(r, at, "+", ir_operand_copy(&src), &p->src, &off, 0)) &&
           rb_call(r, at, p, &dst, &src, bytes) && rb_finish(r, at, p, exit);
  ir_operand_destroy(&off);
  ir_operand_destroy(&dst);
  ir_operand_destroy(&src);
  return ok;
}

static int rb_emit(RbFunc *r, int head, const RbPlan *p, const char *label,
                   const char *exit) {
  int at = head;
  IROperand enter = rb_temp(r);
  IROperand count = rb_temp(r);
  IROperand bytes;
  IROperand big = rb_temp(r);
  IROperand least = ir_operand_int(RB_MIN_BYTES);
  int ok = rb_op(r, &at, "<", ir_operand_copy(&enter), &p->counter, &p->bound,
                 p->is_unsigned) &&
           rb_branch(r, &at, IR_OP_BRANCH_ZERO, &enter, label) &&
           rb_op(r, &at, "-", ir_operand_copy(&count), &p->bound, &p->counter,
                 0) &&
           rb_scaled(r, &at, &count, p->shift, &bytes);
  ok = ok && rb_op(r, &at, ">=", ir_operand_copy(&big), &bytes, &least, 1) &&
       rb_branch(r, &at, IR_OP_BRANCH_ZERO, &big, label) &&
       rb_emit_body(r, &at, p, &bytes, exit);
  if (ok) {
    ir_operand_destroy(&bytes);
  }
  ir_operand_destroy(&enter);
  ir_operand_destroy(&count);
  ir_operand_destroy(&big);
  return ok;
}

static int rb_text_free(const IRFunction *fn, const char *name) {
  size_t i;
  for (i = 0; i < fn->instruction_count; i++) {
    if (fn->instructions[i].text &&
        strcmp(fn->instructions[i].text, name) == 0) {
      return 0;
    }
  }
  return rb_label_uses(fn, name) == 0 && rb_name_free(fn, name);
}

static int rb_ends_closed(const IRFunction *fn) {
  size_t i = fn->instruction_count;
  while (i > 0 && fn->instructions[i - 1].op == IR_OP_NOP) {
    i--;
  }
  return i > 0 && (fn->instructions[i - 1].op == IR_OP_RETURN ||
                   fn->instructions[i - 1].op == IR_OP_JUMP);
}

static int rb_cold(RbFunc *r, const RbPlan *p, const char *cold,
                   const char *exit) {
  int at = (int)r->fn->instruction_count;
  IRInstruction mark;
  IROperand enter = rb_temp(r);
  IROperand count = rb_temp(r);
  IROperand bytes;
  int ok;
  memset(&mark, 0, sizeof(mark));
  mark.op = IR_OP_LABEL;
  mark.text = (char *)cold;
  mark.dest = ir_operand_none();
  mark.lhs = ir_operand_none();
  mark.rhs = ir_operand_none();
  ok = rb_put(r, &at, &mark) &&
       rb_op(r, &at, "<", ir_operand_copy(&enter), &p->counter, &p->bound,
             p->is_unsigned) &&
       rb_branch(r, &at, IR_OP_BRANCH_ZERO, &enter, exit) &&
       rb_op(r, &at, "-", ir_operand_copy(&count), &p->bound, &p->counter, 0) &&
       rb_scaled(r, &at, &count, p->shift, &bytes);
  ok = ok && rb_emit_body(r, &at, p, &bytes, exit);
  if (ok) {
    ir_operand_destroy(&bytes);
  }
  ir_operand_destroy(&enter);
  ir_operand_destroy(&count);
  return ok;
}

static int rb_keep(RbFunc *r, int head, const RbPlan *p, const char *exit) {
  char cold[48];
  int at = head;
  IROperand reach = rb_temp(r);
  IROperand far = rb_temp(r);
  IROperand least =
      ir_operand_int((p->shift >= 2 ? 2 * RB_MIN_BYTES : RB_MIN_BYTES) >>
                     p->shift);
  size_t before;
  int ok;
  do {
    snprintf(cold, sizeof(cold), "__rvb_cold_%d", r->serial++);
  } while (!rb_text_free(r->fn, cold));
  before = r->fn->instruction_count;
  ok = rb_cold(r, p, cold, exit);
  r->appended += r->fn->instruction_count - before;
  ok = ok &&
       rb_op(r, &at, "+", ir_operand_copy(&reach), &p->counter, &least,
             p->is_unsigned) &&
       rb_op(r, &at, "<", ir_operand_copy(&far), &p->bound, &reach,
             p->is_unsigned) &&
       rb_branch(r, &at, IR_OP_BRANCH_ZERO, &far, cold);
  if (ok) {
    r->fn->instructions[at - 1].cold_path = 1;
  }
  ir_operand_destroy(&reach);
  ir_operand_destroy(&far);
  return ok;
}

static int rb_try(RbFunc *r, int head) {
  RbLoop l;
  RbPlan p;
  char *label;
  char *exit;
  int ok;
  memset(&p, 0, sizeof(p));
  if (!rb_match(r, head, &l, &p)) {
    return 1;
  }
  label = strdup(r->fn->instructions[head].text);
  exit = strdup(l.exit);
  ok = label && exit &&
       (r->keep ? rb_keep(r, head, &p, exit)
                : rb_emit(r, head, &p, label, exit));
  free(label);
  free(exit);
  rb_plan_free(&p);
  return ok;
}

static int rb_function(RbFunc *r) {
  size_t i;
  r->appended = 0;
  for (i = 0; i + r->appended < r->fn->instruction_count; i++) {
    size_t before = r->fn->instruction_count - r->appended;
    if (r->fn->instructions[i].op != IR_OP_LABEL ||
        !r->fn->instructions[i].text) {
      continue;
    }
    if (!rb_try(r, (int)i)) {
      return 0;
    }
    i += r->fn->instruction_count - r->appended - before;
  }
  return 1;
}

static int rb_defines(const IRProgram *prog, const char *name) {
  size_t i;
  for (i = 0; i < prog->function_count; i++) {
    const IRFunction *fn = prog->functions[i];
    if (fn && fn->name && strcmp(fn->name, name) == 0) {
      return 1;
    }
  }
  return 0;
}

typedef struct {
  size_t code;
  int sites;
  int fills;
  int copies;
  int fill_pulled;
  int copy_pulled;
} RbCount;

static int rb_routine_call(const IRInstruction *in, const char *name) {
  int64_t v = 0;
  if (in->op != IR_OP_CALL || !in->text || strcmp(in->text, name) != 0 ||
      in->argument_count != 3) {
    return 0;
  }
  if (strcmp(name, "memset") == 0 &&
      (in->arguments[1].kind != IR_OPERAND_INT ||
       in->arguments[1].int_value != 0)) {
    return 1;
  }
  v = in->arguments[2].kind == IR_OPERAND_INT ? in->arguments[2].int_value : -1;
  return v < 0;
}

static void rb_count_function(RbFunc *r, RbCount *c) {
  size_t i;
  for (i = 0; i < r->fn->instruction_count; i++) {
    const IRInstruction *in = &r->fn->instructions[i];
    RbLoop l;
    RbPlan p;
    if (in->op != IR_OP_NOP && in->op != IR_OP_LABEL &&
        in->op != IR_OP_DECLARE_LOCAL) {
      c->code += RB_CODE_PER_IR;
    }
    c->fill_pulled |= rb_routine_call(in, "memset");
    c->copy_pulled |= rb_routine_call(in, "memcpy") ||
                      rb_routine_call(in, "memmove");
    memset(&p, 0, sizeof(p));
    if (in->op == IR_OP_LABEL && in->text && rb_match(r, (int)i, &l, &p)) {
      c->sites++;
      c->fills += !p.copy;
      c->copies += p.copy;
    }
    rb_plan_free(&p);
  }
}

static int rb_affordable(IRProgram *prog, RbFunc *r) {
  RbCount c;
  size_t added;
  size_t i;
  memset(&c, 0, sizeof(c));
  for (i = 0; i < prog->function_count; i++) {
    IRFunction *fn = prog->functions[i];
    if (!fn || fn->instruction_count == 0 || fn->is_naked ||
        fn->is_interrupt || !rb_ends_closed(fn)) {
      continue;
    }
    r->fn = fn;
    rb_count_function(r, &c);
  }
  added = (size_t)c.sites * RB_SITE_BYTES +
          (c.fills ? RB_KEEP_BYTES + (c.fill_pulled ? 0 : RB_FILL_BYTES) : 0) +
          (c.copies ? RB_KEEP_BYTES + (c.copy_pulled ? 0 : RB_COPY_BYTES) : 0);
  if (rv_fact_wanted(0) && c.sites > 0) {
    long long v[4];
    v[0] = c.sites;
    v[1] = (long long)added;
    v[2] = (long long)c.code;
    v[3] = RB_IMAGE_SHARE;
    rv_fact(0, RV_FACT_DECLINED, "", "bulk", v, 4, NULL);
  }
  return c.sites > 0 && added * 100 <= c.code * RB_IMAGE_SHARE;
}

int riscv_ir_bulk_loops(IRProgram *prog, int xlen) {
  RbFunc r;
  size_t i;
  if (!prog || rm_objective() == RM_OBJECTIVE_SIZE ||
      (rm_objective() != RM_OBJECTIVE_SPEED && rm_e()) ||
      rm_pass_skipped("bulk")) {
    return 1;
  }
  memset(&r, 0, sizeof(r));
  r.keep = rm_objective() != RM_OBJECTIVE_SPEED;
  r.word = xlen / 8;
  r.fill_ok = !rb_defines(prog, "memset");
  r.copy_ok = !rb_defines(prog, "memcpy");
  if (r.keep && !rb_affordable(prog, &r)) {
    return 1;
  }
  for (i = 0; i < prog->function_count && (r.fill_ok || r.copy_ok); i++) {
    IRFunction *fn = prog->functions[i];
    if (!fn || fn->instruction_count == 0 || fn->is_naked ||
        fn->is_interrupt) {
      continue;
    }
    if (r.keep && !rb_ends_closed(fn)) {
      continue;
    }
    r.fn = fn;
    r.serial = 0;
    if (!rb_function(&r)) {
      return 0;
    }
  }
  return 1;
}
