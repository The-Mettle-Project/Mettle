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
  size_t first;
  size_t last;
} Range;

typedef struct {
  const char *name;
  size_t hash;
  IROperandKind kind;
  size_t label;
  size_t last_loop_jump;
  size_t declared;
  size_t parameter;
  Range jumps;
  Range mentions;
  Range definitions;
  Range addresses;
  int is_private;
  unsigned fixed_for;
  int fixed;
  unsigned renamed_for;
  size_t renamed;
} NameFacts;

typedef struct {
  const IRFunction *f;
  NameFacts *items;
  size_t count;
  size_t capacity;
  size_t *slots;
  size_t slot_count;
  int has_asm;
  int ready;
  unsigned round;
} Names;

typedef struct {
  IRFunction *f;
  Names *names;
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

static const char *declared_type(const Names *n, const char *name);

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

static size_t name_slot(const Names *n, IROperandKind kind, const char *name,
                        size_t hash) {
  size_t mask = n->slot_count - 1u;
  size_t at = (hash + (size_t)kind) & mask;
  while (n->slots[at]) {
    const NameFacts *held = &n->items[n->slots[at] - 1u];
    if (held->hash == hash && held->kind == kind &&
        strcmp(held->name, name) == 0) {
      break;
    }
    at = (at + 1u) & mask;
  }
  return at;
}

static NameFacts *facts_of(const Names *n, IROperandKind kind,
                           const char *name) {
  if (!name) {
    return NULL;
  }
  size_t held = n->slots[name_slot(n, kind, name, mettle_fnv1a_hash(name))];
  return held ? &n->items[held - 1u] : NULL;
}

static void grow_slots(Names *n) {
  free(n->slots);
  n->slot_count = n->slot_count ? n->slot_count * 2u : 256u;
  n->slots = calloc(n->slot_count, sizeof(size_t));
  for (size_t i = 0; i < n->count; i++) {
    const NameFacts *held = &n->items[i];
    n->slots[name_slot(n, held->kind, held->name, held->hash)] = i + 1u;
  }
}

static NameFacts *facts_for(Names *n, IROperandKind kind, const char *name) {
  if ((n->count + 1u) * 2u > n->slot_count) {
    grow_slots(n);
  }
  size_t hash = mettle_fnv1a_hash(name);
  size_t slot = name_slot(n, kind, name, hash);
  if (n->slots[slot]) {
    return &n->items[n->slots[slot] - 1u];
  }
  if (n->count == n->capacity) {
    n->capacity = n->capacity ? n->capacity * 2u : 128u;
    n->items = realloc(n->items, n->capacity * sizeof(NameFacts));
  }
  const Range nowhere = {NO_INDEX, 0};
  NameFacts *made = &n->items[n->count++];
  memset(made, 0, sizeof(*made));
  made->name = name;
  made->hash = hash;
  made->kind = kind;
  made->label = NO_INDEX;
  made->last_loop_jump = NO_INDEX;
  made->declared = NO_INDEX;
  made->parameter = NO_INDEX;
  made->jumps = nowhere;
  made->mentions = nowhere;
  made->definitions = nowhere;
  made->addresses = nowhere;
  made->is_private = -1;
  n->slots[slot] = n->count;
  return made;
}

static void extend(Range *range, size_t at) {
  if (range->first == NO_INDEX) {
    range->first = at;
  }
  range->last = at;
}

static void note_mention(Names *n, const IROperand *o, size_t at) {
  if (o->kind == IR_OPERAND_TEMP && o->name) {
    extend(&facts_for(n, IR_OPERAND_TEMP, o->name)->mentions, at);
  }
}

static void note_control(Names *n, const IRInstruction *in, size_t at) {
  n->has_asm |= in->op == IR_OP_INLINE_ASM;
  if (!in->text || (in->op != IR_OP_LABEL && !is_jump(in))) {
    return;
  }
  NameFacts *label = facts_for(n, IR_OPERAND_LABEL, in->text);
  if (in->op != IR_OP_LABEL) {
    extend(&label->jumps, at);
    label->last_loop_jump = in->op == IR_OP_JUMP ? at : label->last_loop_jump;
  } else if (label->label == NO_INDEX) {
    label->label = at;
  }
}

static void note_names(Names *n, const IRInstruction *in, size_t at) {
  note_control(n, in, at);
  note_mention(n, &in->dest, at);
  note_mention(n, &in->lhs, at);
  note_mention(n, &in->rhs, at);
  for (size_t a = 0; a < in->argument_count; a++) {
    note_mention(n, &in->arguments[a], at);
  }
  if (in->op == IR_OP_ADDRESS_OF && in->lhs.kind == IR_OPERAND_SYMBOL &&
      in->lhs.name) {
    extend(&facts_for(n, IR_OPERAND_SYMBOL, in->lhs.name)->addresses, at);
  }
  if (!dest_defines(in) || !in->dest.name ||
      (in->dest.kind != IR_OPERAND_TEMP && in->dest.kind != IR_OPERAND_SYMBOL)) {
    return;
  }
  NameFacts *dest = facts_for(n, in->dest.kind, in->dest.name);
  if (in->op != IR_OP_DECLARE_LOCAL || in->dest.kind == IR_OPERAND_TEMP) {
    extend(&dest->definitions, at);
  } else if (dest->declared == NO_INDEX) {
    dest->declared = at;
  }
}

static void index_names(Names *n) {
  const IRFunction *f = n->f;
  if (n->ready) {
    return;
  }
  n->count = 0;
  n->has_asm = 0;
  if (n->slots) {
    memset(n->slots, 0, n->slot_count * sizeof(size_t));
  } else {
    grow_slots(n);
  }
  for (size_t p = 0; p < f->parameter_count; p++) {
    if (f->parameter_names[p]) {
      NameFacts *named_so =
          facts_for(n, IR_OPERAND_SYMBOL, f->parameter_names[p]);
      if (named_so->parameter == NO_INDEX) {
        named_so->parameter = p;
      }
    }
  }
  for (size_t k = 0; k < f->instruction_count; k++) {
    note_names(n, &f->instructions[k], k);
  }
  n->ready = 1;
}

static size_t label_at(const Names *n, const char *name) {
  const NameFacts *facts = facts_of(n, IR_OPERAND_LABEL, name);
  return facts ? facts->label : NO_INDEX;
}

static size_t defs_in(const Version *v, const IROperand *o, size_t *count) {
  size_t at = NO_INDEX;
  const NameFacts *facts = facts_of(v->names, o->kind, o->name);
  *count = 0;
  if (!facts || facts->definitions.first == NO_INDEX) {
    return at;
  }
  size_t first = facts->definitions.first;
  size_t last = facts->definitions.last;
  first = first < v->head ? v->head : first;
  last = last > v->latch ? v->latch : last;
  for (size_t k = first; k <= last; k++) {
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

static int pointer_stays(const Names *n, const char *temp, int depth) {
  if (depth > 8) {
    return 0;
  }
  const NameFacts *facts = facts_of(n, IR_OPERAND_TEMP, temp);
  if (!facts) {
    return 1;
  }
  for (size_t k = facts->mentions.first; k <= facts->mentions.last; k++) {
    const IRInstruction *in = &n->f->instructions[k];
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
    if (derives(in, temp) && pointer_stays(n, in->dest.name, depth + 1)) {
      continue;
    }
    return 0;
  }
  return 1;
}

static int is_local(const Names *n, const char *name) {
  const NameFacts *facts = facts_of(n, IR_OPERAND_SYMBOL, name);
  return facts &&
         (facts->parameter != NO_INDEX || facts->declared != NO_INDEX);
}

static int addresses_stay(const Names *n, const NameFacts *facts) {
  if (facts->addresses.first == NO_INDEX) {
    return 1;
  }
  for (size_t k = facts->addresses.first; k <= facts->addresses.last; k++) {
    const IRInstruction *in = &n->f->instructions[k];
    if (in->op == IR_OP_ADDRESS_OF &&
        named(&in->lhs, IR_OPERAND_SYMBOL, facts->name) &&
        (in->dest.kind != IR_OPERAND_TEMP ||
         !pointer_stays(n, in->dest.name, 0))) {
      return 0;
    }
  }
  return 1;
}

static int slot_private(const Names *n, const char *name) {
  NameFacts *facts = facts_of(n, IR_OPERAND_SYMBOL, name);
  if (!facts || n->has_asm || !is_local(n, name)) {
    return 0;
  }
  if (facts->is_private < 0) {
    facts->is_private = addresses_stay(n, facts);
  }
  return facts->is_private;
}

static int address_taken(const Names *n, const char *name) {
  const NameFacts *facts = facts_of(n, IR_OPERAND_SYMBOL, name);
  return facts && facts->addresses.first != NO_INDEX;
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
  const NameFacts *facts = facts_of(v->names, IR_OPERAND_TEMP, address->name);
  if (!facts || facts->definitions.first == NO_INDEX) {
    return 0;
  }
  for (size_t k = facts->definitions.first; k <= facts->definitions.last; k++) {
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

static int loop_leaves_alone(const Version *v, const char *name) {
  if (address_taken(v->names, name) && !slot_private(v->names, name)) {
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

static int symbol_fixed(const Version *v, const char *name) {
  NameFacts *facts = facts_of(v->names, IR_OPERAND_SYMBOL, name);
  if (!facts) {
    return loop_leaves_alone(v, name);
  }
  if (facts->fixed_for != v->names->round) {
    facts->fixed = loop_leaves_alone(v, name);
    facts->fixed_for = v->names->round;
  }
  return facts->fixed;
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
    return o->name && is_local(v->names, o->name) && symbol_fixed(v, o->name);
  }
  if (o->kind != IR_OPERAND_TEMP || !o->name) {
    return 0;
  }
  size_t count = 0;
  size_t at = defs_in(v, o, &count);
  if (!count) {
    const NameFacts *facts = facts_of(v->names, IR_OPERAND_TEMP, o->name);
    return facts && facts->definitions.first < v->head;
  }
  if (count != 1) {
    return 0;
  }
  const IRInstruction *in = &v->f->instructions[at];
  switch (in->op) {
  case IR_OP_ADDRESS_OF:
    return in->lhs.kind == IR_OPERAND_SYMBOL &&
           slot_private(v->names, in->lhs.name);
  case IR_OP_LOAD: {
    const char *root = slot_root(v, &in->lhs, 0);
    return !in->is_volatile && root && slot_private(v->names, root) &&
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
  const char *type = declared_type(v->names, v->counter->name);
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
  if (address_taken(v->names, v->counter->name)) {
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

static int entered_once(const Version *v) {
  for (size_t k = v->head; k <= v->latch; k++) {
    const IRInstruction *in = &v->f->instructions[k];
    if (!allowed_in_loop(in)) {
      return 0;
    }
    if (in->op != IR_OP_LABEL || !in->text) {
      continue;
    }
    const NameFacts *label = facts_of(v->names, IR_OPERAND_LABEL, in->text);
    if (label->label == k && label->jumps.first != NO_INDEX &&
        (label->jumps.first < v->head || label->jumps.last > v->latch)) {
      return 0;
    }
  }
  return 1;
}

static size_t latch_of(const Names *n, size_t head) {
  const NameFacts *label =
      facts_of(n, IR_OPERAND_LABEL, n->f->instructions[head].text);
  return label && label->last_loop_jump != NO_INDEX &&
                 label->last_loop_jump > head
             ? label->last_loop_jump
             : NO_INDEX;
}

static int frame_loop(Version *v, size_t head) {
  IRFunction *f = v->f;
  const IRInstruction *label = &f->instructions[head];
  if (label->op != IR_OP_LABEL ||
      !(starts(label->text, "ir_while_") || starts(label->text, "ir_for_cond_")) ||
      starts(label->text, "ir_while_end_")) {
    return 0;
  }
  index_names(v->names);
  v->head = head;
  v->latch = latch_of(v->names, head);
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
    size_t ok = label_at(v->names, f->instructions[jump].text);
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

static void drop_range(const Version *v, unsigned char *dropped, size_t from,
                       size_t to) {
  for (size_t at = from; at < to && at <= v->latch; at++) {
    dropped[at - v->head] = 1;
  }
}

static void drop_bounds_check(const Version *v, const Covered *check,
                              unsigned char *dropped) {
  const IRFunction *f = v->f;
  size_t b1 = next_real(f, check->compare);
  size_t b2 = next_real(f, check->low);
  drop_range(v, dropped, check->compare, check->compare + 1u);
  drop_range(v, dropped, b1, b1 + 1u);
  drop_range(v, dropped, check->low, check->low + 1u);
  drop_range(v, dropped, b2, b2 + 1u);
  size_t jump = next_real(f, b2);
  if (jump == NO_INDEX || f->instructions[jump].op != IR_OP_JUMP) {
    return;
  }
  size_t ok = label_at(v->names, f->instructions[jump].text);
  size_t trap = next_real(f, jump);
  if (ok != NO_INDEX && ok > jump && trap != NO_INDEX &&
      f->instructions[trap].op == IR_OP_LABEL &&
      strcmp(f->instructions[trap].text, f->instructions[b1].text) == 0) {
    drop_range(v, dropped, jump, ok);
  }
}

static unsigned char *covered_checks(const Version *v) {
  unsigned char *dropped = calloc(v->latch - v->head + 1u, 1);
  for (size_t i = 0; i < v->covered_count; i++) {
    const Covered *check = &v->covered[i];
    if (check->null_branch != NO_INDEX) {
      drop_range(v, dropped, check->null_branch, check->null_ok);
    } else {
      drop_bounds_check(v, check, dropped);
    }
  }
  return dropped;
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

static const char *declared_type(const Names *n, const char *name) {
  const NameFacts *facts = facts_of(n, IR_OPERAND_SYMBOL, name);
  if (facts && facts->parameter != NO_INDEX) {
    return n->f->parameter_types ? n->f->parameter_types[facts->parameter]
                                 : NULL;
  }
  return facts && facts->declared != NO_INDEX
             ? n->f->instructions[facts->declared].text
             : NULL;
}

static int counter_most(const Names *n, const char *name,
                        long long *most) {
  static const struct {
    const char *type;
    long long most;
  } widths[] = {{"int8", 127},         {"int16", 32767},
                {"int32", 2147483647}, {"int64", 0},
                {"uint8", 255},        {"uint16", 65535},
                {"uint32", 4294967295LL}, {"uint64", 0}};
  const char *type = declared_type(n, name);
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
    if (!counter_most(v->names, v->counter->name, &most)) {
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
  const NameFacts *facts = facts_of(v->names, IR_OPERAND_TEMP, o->name);
  if (facts && facts->renamed_for == v->names->round) {
    const char *to = v->temps[facts->renamed].to;
    int bits = o->float_bits;
    ir_operand_destroy(o);
    *o = ir_operand_temp(to);
    o->float_bits = bits;
  }
}

static int collect_temps(Version *v) {
  for (size_t k = v->head; k <= v->latch; k++) {
    const IRInstruction *in = &v->f->instructions[k];
    if (!dest_defines(in) || in->dest.kind != IR_OPERAND_TEMP ||
        !in->dest.name) {
      continue;
    }
    NameFacts *facts = facts_of(v->names, IR_OPERAND_TEMP, in->dest.name);
    if (facts->renamed_for == v->names->round) {
      continue;
    }
    if (facts->mentions.first < v->head || facts->mentions.last > v->latch) {
      return 0;
    }
    facts->renamed_for = v->names->round;
    facts->renamed = v->temp_count;
    v->temps = realloc(v->temps, (v->temp_count + 1u) * sizeof(Rename));
    v->temps[v->temp_count].from = mettle_strdup(in->dest.name);
    v->temps[v->temp_count].to = suffixed(in->dest.name, v->id);
    v->temp_count++;
  }
  return 1;
}

static int in_loop_label(const Version *v, const char *name) {
  size_t at = label_at(v->names, name);
  return at != NO_INDEX && at >= v->head && at < v->end;
}

static int copy_loop(Version *v, IRInstruction **out, size_t *count) {
  IRFunction *f = v->f;
  size_t cap = v->latch - v->head + 1u;
  IRInstruction *copy = calloc(cap, sizeof(IRInstruction));
  unsigned char *dropped = covered_checks(v);
  size_t n = 0;
  for (size_t k = v->head; k <= v->latch; k++) {
    const IRInstruction *in = &f->instructions[k];
    if (in->op == IR_OP_NOP || in->op == IR_OP_DECLARE_LOCAL ||
        dropped[k - v->head]) {
      continue;
    }
    IRInstruction *c = &copy[n];
    if (!ir_clone_instruction_plain(in, c)) {
      for (size_t i = 0; i < n; i++) {
        ir_instruction_destroy_storage(&copy[i]);
      }
      free(copy);
      free(dropped);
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
  free(dropped);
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

static size_t version_at(IRFunction *f, Names *names, size_t head) {
  Version v;
  memset(&v, 0, sizeof(v));
  v.f = f;
  v.names = names;
  names->round++;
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
  names->ready = 0;
  free(copy);
  free_version(&v);
  return fast + 1u;
}

static size_t past_slow_path(const IRFunction *f, Names *names, size_t head) {
  const IRInstruction *label = &f->instructions[head];
  size_t before = prev_real(f, head);
  if (label->op != IR_OP_LABEL || !label->text || before == NO_INDEX ||
      f->instructions[before].op != IR_OP_LABEL ||
      !starts(f->instructions[before].text, "ir_bounds_slow_")) {
    return NO_INDEX;
  }
  index_names(names);
  size_t latch = latch_of(names, head);
  return (latch == NO_INDEX ? head : latch) + 1u;
}

size_t ir_bounds_version_loops(IRFunction *f) {
  size_t versioned = 0;
  Names names;
  memset(&names, 0, sizeof(names));
  names.f = f;
  for (size_t k = 0; f && k < f->instruction_count;) {
    size_t past = past_slow_path(f, &names, k);
    size_t next = past != NO_INDEX ? past : version_at(f, &names, k);
    versioned += past == NO_INDEX && next != k + 1u;
    k = next;
  }
  free(names.items);
  free(names.slots);
  return versioned;
}
