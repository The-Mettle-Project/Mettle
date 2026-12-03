#include "codegen/binary/riscv_facts.h"
#include "codegen/binary/riscv_ir_zero.h"
#include "codegen/binary/riscv_ir.h"
#include "codegen/binary/riscv_mir_opt.h"

#include <stdlib.h>
#include <string.h>

#define RZ_LOCAL_MAX ((int64_t)1 << 20)
#define RZ_INDEX_DEPTH 6
#define RZ_CONST_DEPTH 6

int rz_int(const IROperand *op, int64_t *value) {
  if (op->kind != IR_OPERAND_INT) {
    return 0;
  }
  *value = op->int_value;
  return 1;
}

int rz_is_op(const IRInstruction *in, const char *text) {
  return in->op == IR_OP_BINARY && in->text && strcmp(in->text, text) == 0;
}

int rz_cast_width(const RzFunc *z, const IRInstruction *in) {
  static const char *const names[] = {"int8",  "uint8",  "int16", "uint16",
                                      "int32", "uint32", "int64", "uint64"};
  static const int widths[] = {1, 1, 2, 2, 4, 4, 8, 8};
  size_t k;
  if (in->op != IR_OP_CAST || in->is_float) {
    return 0;
  }
  if (in->value_type) {
    return (int)in->value_type->size;
  }
  for (k = 0; in->text && k < sizeof(widths) / sizeof(widths[0]); k++) {
    if (strcmp(in->text, names[k]) == 0) {
      return widths[k];
    }
  }
  (void)z;
  return 0;
}

int rz_name(const RzFunc *z, const IROperand *op) {
  int id;
  if ((op->kind != IR_OPERAND_TEMP && op->kind != IR_OPERAND_SYMBOL) ||
      !op->name || !rv_map_get(&z->names, op->name, &id)) {
    return RZ_NONE;
  }
  return id;
}

int rz_single_def(const RzFunc *z, int name) {
  return name >= 0 && z->defs[name] == 1 && !z->in_memory[name]
             ? z->def_at[name]
             : RZ_NONE;
}

static int rz_writes(const IRInstruction *in) {
  return in->op != IR_OP_DECLARE_LOCAL && in->op != IR_OP_STORE &&
         ir_instruction_writes_destination(in) &&
         (in->dest.kind == IR_OPERAND_TEMP ||
          in->dest.kind == IR_OPERAND_SYMBOL);
}

int rz_writes_name(const RzFunc *z, int i, int name) {
  const IRInstruction *in = &z->fn->instructions[i];
  return rz_writes(in) && rz_name(z, &in->dest) == name;
}

int rz_const_name(const RzFunc *z, int name, int64_t *value, int depth) {
  int at = rz_single_def(z, name);
  const IRInstruction *in;
  if (at < 0 || depth > RZ_CONST_DEPTH) {
    return 0;
  }
  in = &z->fn->instructions[at];
  if (in->op != IR_OP_ASSIGN) {
    return 0;
  }
  return rz_int(&in->lhs, value) ||
         rz_const_name(z, rz_name(z, &in->lhs), value, depth + 1);
}

static int rz_add_name(RzFunc *z, const IROperand *op) {
  int id;
  if ((op->kind != IR_OPERAND_TEMP && op->kind != IR_OPERAND_SYMBOL) ||
      !op->name) {
    return 1;
  }
  if (rv_map_get(&z->names, op->name, &id)) {
    if (z->is_temp[id] != (op->kind == IR_OPERAND_TEMP)) {
      z->in_memory[id] = 1;
    }
    return 1;
  }
  id = z->nnames++;
  z->name_text[id] = op->name;
  z->is_temp[id] = op->kind == IR_OPERAND_TEMP;
  return rv_map_put(&z->names, op->name, id);
}

static int rz_names_of(RzFunc *z, const IRInstruction *in) {
  size_t k;
  if (!rz_add_name(z, &in->dest) || !rz_add_name(z, &in->lhs) ||
      !rz_add_name(z, &in->rhs)) {
    return 0;
  }
  for (k = 0; k < in->argument_count; k++) {
    if (!rz_add_name(z, &in->arguments[k])) {
      return 0;
    }
  }
  return 1;
}

static size_t rz_operand_slots(const IRFunction *fn) {
  size_t n = 1;
  size_t i;
  for (i = 0; i < fn->instruction_count; i++) {
    n += 3 + fn->instructions[i].argument_count;
  }
  return n;
}

static int rz_open_names(RzFunc *z) {
  size_t slots = rz_operand_slots(z->fn);
  size_t i;
  if (!rv_map_init(&z->names, slots)) {
    return 0;
  }
  z->name_text = calloc(slots, sizeof(*z->name_text));
  z->defs = calloc(slots, sizeof(int));
  z->def_at = calloc(slots, sizeof(int));
  z->is_temp = calloc(slots, 1);
  z->in_memory = calloc(slots, 1);
  z->nonneg = calloc(slots, 1);
  z->addr = calloc(slots, sizeof(RzAddr));
  z->locals = calloc(slots, sizeof(RzLocal));
  if (!z->name_text || !z->defs || !z->def_at || !z->is_temp ||
      !z->in_memory || !z->nonneg || !z->addr || !z->locals) {
    return 0;
  }
  for (i = 0; i < z->fn->instruction_count; i++) {
    if (!rz_names_of(z, &z->fn->instructions[i])) {
      return 0;
    }
  }
  return 1;
}

static void rz_count_defs(RzFunc *z) {
  size_t i;
  for (i = 0; i < z->fn->instruction_count; i++) {
    const IRInstruction *in = &z->fn->instructions[i];
    int id;
    if (in->op == IR_OP_ADDRESS_OF) {
      id = rz_name(z, &in->lhs);
      if (id >= 0) {
        z->in_memory[id] = 1;
      }
    }
    if (!rz_writes(in)) {
      continue;
    }
    id = rz_name(z, &in->dest);
    if (id >= 0) {
      z->defs[id]++;
      z->def_at[id] = (int)i;
    }
  }
}

static int rz_before(const RzFunc *z, int a, int b) {
  int ba = z->g.block_of[a];
  int bb = z->g.block_of[b];
  return ba == bb ? a < b : rz_dominates(&z->g, ba, bb);
}

static int rz_in_any_loop(const RzCfg *g, int block) {
  int l;
  for (l = 0; l < g->nloops; l++) {
    if (rz_in_loop(g, l, block)) {
      return 1;
    }
  }
  return 0;
}

static int rz_carrier_use(const RzFunc *z, int name, int at, int i,
                          const IROperand *op) {
  const IRInstruction *in = &z->fn->instructions[i];
  if (rz_name(z, op) != name) {
    return 1;
  }
  if (in->op == IR_OP_DECLARE_LOCAL && op == &in->dest) {
    return rz_before(z, i, at) &&
           (z->g.block_of[i] == z->g.block_of[at] ||
            !rz_in_any_loop(&z->g, z->g.block_of[i]));
  }
  return (i == at && op == &in->dest) || rz_before(z, at, i);
}

static int rz_carrier_uses(const RzFunc *z, int name, int at) {
  size_t i;
  int declared = 0;
  for (i = 0; i < z->fn->instruction_count; i++) {
    const IRInstruction *in = &z->fn->instructions[i];
    size_t k;
    declared |= in->op == IR_OP_DECLARE_LOCAL && rz_name(z, &in->dest) == name;
    if (!rz_carrier_use(z, name, at, (int)i, &in->dest) ||
        !rz_carrier_use(z, name, at, (int)i, &in->lhs) ||
        !rz_carrier_use(z, name, at, (int)i, &in->rhs)) {
      return 0;
    }
    for (k = 0; k < in->argument_count; k++) {
      if (!rz_carrier_use(z, name, at, (int)i, &in->arguments[k])) {
        return 0;
      }
    }
  }
  return declared;
}

static int rz_address_value(const RzFunc *z, const IRInstruction *in) {
  int src;
  int at;
  if (in->op == IR_OP_ADDRESS_OF) {
    return 1;
  }
  src = in->op == IR_OP_ASSIGN ? rz_name(z, &in->lhs) : RZ_NONE;
  at = src >= 0 && z->is_temp[src] ? rz_single_def(z, src) : RZ_NONE;
  return at >= 0 && z->fn->instructions[at].op == IR_OP_ADDRESS_OF;
}

static void rz_find_carriers(RzFunc *z) {
  int k;
  if (!z->g.reachable) {
    return;
  }
  for (k = 0; k < z->nnames; k++) {
    int at = rz_single_def(z, k);
    const IRInstruction *in = at >= 0 ? &z->fn->instructions[at] : NULL;
    if (!in || z->is_temp[k] || z->g.idom[z->g.block_of[at]] == RZ_NONE ||
        !rz_address_value(z, in) ||
        (z->param && strcmp(z->name_text[k], z->param) == 0)) {
      continue;
    }
    if (rz_carrier_uses(z, k, at)) {
      z->is_temp[k] = 1;
    }
  }
}

static void rz_open_locals(RzFunc *z) {
  size_t i;
  int k;
  for (k = 0; k < z->nnames; k++) {
    z->addr[k].local = RZ_NONE;
    z->addr[k].index = RZ_NONE;
    z->addr[k].site = RZ_NONE;
  }
  for (i = 0; i < z->fn->instruction_count; i++) {
    const IRInstruction *in = &z->fn->instructions[i];
    int id = in->op == IR_OP_DECLARE_LOCAL ? rz_name(z, &in->dest) : RZ_NONE;
    int64_t size;
    if (id < 0 || z->is_temp[id]) {
      continue;
    }
    size = in->value_type ? (int64_t)in->value_type->size : 0;
    if (z->addr[id].local == RZ_NONE) {
      z->addr[id].local = z->nlocals;
      z->locals[z->nlocals].name = z->name_text[id];
      z->locals[z->nlocals].size = size;
      z->nlocals++;
    } else if (z->locals[z->addr[id].local].size != size) {
      z->locals[z->addr[id].local].escaped = 1;
    }
    if (size <= 0 || size > RZ_LOCAL_MAX) {
      z->locals[z->addr[id].local].escaped = 1;
    }
  }
}

static int rz_local_of_symbol(const RzFunc *z, const IROperand *op) {
  int id = rz_name(z, op);
  return id >= 0 && !z->is_temp[id] && z->addr[id].local >= 0
             ? z->addr[id].local
             : RZ_NONE;
}

static void rz_index_of(const RzFunc *z, int name, int site, RzAddr *a,
                        int depth) {
  int at = rz_single_def(z, name);
  const IRInstruction *in = at >= 0 ? &z->fn->instructions[at] : NULL;
  int64_t c = 0;
  if (in && depth < RZ_INDEX_DEPTH && z->is_temp[name]) {
    if (rz_is_op(in, "<<") && rz_int(&in->rhs, &c) && c >= 0 && c < 31) {
      a->scale <<= c;
      rz_index_of(z, rz_name(z, &in->lhs), at, a, depth + 1);
      return;
    }
    if (rz_is_op(in, "*") && rz_int(&in->rhs, &c) && c > 0 && c < 65536) {
      a->scale *= c;
      rz_index_of(z, rz_name(z, &in->lhs), at, a, depth + 1);
      return;
    }
    if (rz_cast_width(z, in) >= 4 && in->lhs.kind != IR_OPERAND_INT) {
      rz_index_of(z, rz_name(z, &in->lhs), at, a, depth + 1);
      return;
    }
  }
  a->index = name >= 0 ? name : RZ_VARIABLE;
  a->site = site;
}

static int rz_address_add(RzFunc *z, int at, const IRInstruction *in,
                          RzAddr *out) {
  int l = rz_name(z, &in->lhs);
  int r = rz_name(z, &in->rhs);
  int64_t c = 0;
  int base = l >= 0 && z->addr[l].local >= 0 && z->is_temp[l] ? l : RZ_NONE;
  int other = r;
  const IROperand *value = &in->rhs;
  if (base < 0 && rz_is_op(in, "+") && r >= 0 && z->addr[r].local >= 0 &&
      z->is_temp[r]) {
    base = r;
    other = l;
    value = &in->lhs;
  }
  if (base < 0) {
    return 0;
  }
  *out = z->addr[base];
  if (rz_int(value, &c)) {
    out->offset += rz_is_op(in, "-") ? -c : c;
    return 1;
  }
  if (rz_is_op(in, "-") || out->index != RZ_NONE || other < 0 ||
      z->addr[other].local >= 0) {
    out->index = RZ_VARIABLE;
    return 1;
  }
  out->scale = 1;
  rz_index_of(z, other, at, out, 0);
  return 1;
}

static int rz_address_def(RzFunc *z, int at, RzAddr *out) {
  const IRInstruction *in = &z->fn->instructions[at];
  int src;
  if (in->op == IR_OP_ADDRESS_OF) {
    out->local = rz_local_of_symbol(z, &in->lhs);
    out->offset = 0;
    out->index = RZ_NONE;
    out->scale = 0;
    out->site = RZ_NONE;
    return out->local >= 0;
  }
  if (in->op == IR_OP_ASSIGN) {
    src = rz_name(z, &in->lhs);
    if (src >= 0 && z->is_temp[src] && z->addr[src].local >= 0) {
      *out = z->addr[src];
      return 1;
    }
    return 0;
  }
  return (rz_is_op(in, "+") || rz_is_op(in, "-")) &&
         rz_address_add(z, at, in, out);
}

static int rz_address_round(RzFunc *z) {
  size_t i;
  int changed = 0;
  for (i = 0; i < z->fn->instruction_count; i++) {
    const IRInstruction *in = &z->fn->instructions[i];
    RzAddr a;
    int d = rz_writes(in) ? rz_name(z, &in->dest) : RZ_NONE;
    int taken = in->op == IR_OP_ADDRESS_OF ? rz_local_of_symbol(z, &in->lhs)
                                           : RZ_NONE;
    if (taken >= 0 && (d < 0 || !z->is_temp[d])) {
      z->locals[taken].escaped = 1;
      continue;
    }
    if (d < 0 || !z->is_temp[d] || z->addr[d].local >= 0) {
      continue;
    }
    if (!rz_address_def(z, (int)i, &a)) {
      continue;
    }
    if (!z->is_temp[d] || z->defs[d] != 1 || z->in_memory[d]) {
      z->locals[a.local].escaped = 1;
      continue;
    }
    z->addr[d] = a;
    changed = 1;
  }
  return changed;
}

static int rz_is_address(const RzFunc *z, const IROperand *op) {
  int id = rz_name(z, op);
  return id >= 0 && z->is_temp[id] && z->addr[id].local >= 0;
}

static int rz_memset_fill(const RzFunc *z, const IRInstruction *in) {
  int64_t v = 1;
  int64_t n = 0;
  return z->fills_known && in->op == IR_OP_CALL && in->text &&
         strcmp(in->text, "memset") == 0 && in->argument_count == 3 &&
         rz_int(&in->arguments[1], &v) && v == 0 &&
         rz_int(&in->arguments[2], &n) && n >= 0;
}

static int rz_copy_size(int64_t n) {
  return n != 1 && n != 2 && n != 4 && n != 8;
}

static int64_t rz_size(const RzFunc *z, const IRInstruction *in) {
  int64_t n = 0;
  (void)z;
  if (in->rhs.kind == IR_OPERAND_NONE) {
    return RV_SLOT;
  }
  return rz_int(&in->rhs, &n) && n > 0 ? n : 0;
}

static int rz_access_of(const RzFunc *z, int i, RzAccess *a) {
  const IRInstruction *in = &z->fn->instructions[i];
  int64_t v = 1;
  memset(a, 0, sizeof(*a));
  a->at.local = RZ_NONE;
  a->from.local = RZ_NONE;
  if (in->op == IR_OP_LOAD && rz_is_address(z, &in->lhs)) {
    a->kind = RZ_ACCESS_LOAD;
    a->at = z->addr[rz_name(z, &in->lhs)];
    a->size = rz_size(z, in);
    a->value = rz_name(z, &in->dest);
  } else if (in->op == IR_OP_STORE && (rz_is_address(z, &in->dest) ||
                                       (rz_copy_size(rz_size(z, in)) &&
                                        rz_is_address(z, &in->lhs)))) {
    a->size = rz_size(z, in);
    a->kind = rz_copy_size(a->size) ? RZ_ACCESS_COPY : RZ_ACCESS_STORE;
    if (rz_is_address(z, &in->dest)) {
      a->at = z->addr[rz_name(z, &in->dest)];
    }
    if (a->kind == RZ_ACCESS_COPY && rz_is_address(z, &in->lhs)) {
      a->from = z->addr[rz_name(z, &in->lhs)];
    }
    a->zero = a->kind == RZ_ACCESS_STORE && rz_int(&in->lhs, &v) && v == 0;
    a->value = rz_name(z, &in->lhs);
  } else if (rz_memset_fill(z, in) && rz_is_address(z, &in->arguments[0])) {
    a->kind = RZ_ACCESS_FILL;
    a->at = z->addr[rz_name(z, &in->arguments[0])];
    a->size = in->arguments[2].int_value;
    a->zero = 1;
  }
  return a->kind != RZ_ACCESS_NONE;
}

int rz_access(const RzFunc *z, int i, RzAccess *a) {
  if (z->access && i >= 0 && (size_t)i < z->fn->instruction_count) {
    *a = z->access[i];
    return a->kind != RZ_ACCESS_NONE;
  }
  return rz_access_of(z, i, a);
}

void rz_access_freeze(RzFunc *z) {
  size_t i;
  z->access = malloc((z->fn->instruction_count + 1) * sizeof(RzAccess));
  for (i = 0; z->access && i < z->fn->instruction_count; i++) {
    rz_access_of(z, (int)i, &z->access[i]);
  }
}

void rz_access_thaw(RzFunc *z) {
  free(z->access);
  z->access = NULL;
}

static int rz_allowed_use(const RzFunc *z, int i, const IROperand *op) {
  const IRInstruction *in = &z->fn->instructions[i];
  if (in->op == IR_OP_LOAD) {
    return op == &in->lhs && rz_size(z, in) > 0 && rz_size(z, in) <= RV_SLOT &&
           !in->is_volatile;
  }
  if (in->op == IR_OP_STORE) {
    return !in->is_volatile && rz_size(z, in) > 0 &&
           (op == &in->dest ||
            (op == &in->lhs && rz_copy_size(rz_size(z, in))));
  }
  if (in->op == IR_OP_CALL) {
    return (rz_memset_fill(z, in) && op == &in->arguments[0]) ||
           (!z->param && rz_callee(z, in) && op != &in->dest);
  }
  if (in->op == IR_OP_ASSIGN || rz_is_op(in, "+") ||
      (rz_is_op(in, "-") && op == &in->lhs)) {
    int d = rz_name(z, &in->dest);
    int s = rz_name(z, op);
    const IROperand *other = op == &in->lhs ? &in->rhs : &in->lhs;
    return op != &in->dest && d >= 0 && z->is_temp[d] &&
           z->addr[d].local >= 0 && z->addr[d].local == z->addr[s].local &&
           (in->op == IR_OP_ASSIGN || !rz_is_address(z, other));
  }
  return 0;
}

static void rz_check_operand(RzFunc *z, int i, const IROperand *op) {
  const IRInstruction *in = &z->fn->instructions[i];
  int id = rz_name(z, op);
  int local;
  if (id < 0) {
    return;
  }
  local = z->addr[id].local;
  if (local < 0) {
    return;
  }
  if (!z->is_temp[id]) {
    if (!((in->op == IR_OP_DECLARE_LOCAL && op == &in->dest) ||
          (in->op == IR_OP_ADDRESS_OF && op == &in->lhs))) {
      z->locals[local].escaped = 1;
    }
    return;
  }
  if (op == &in->dest &&
      (rz_writes(in) || in->op == IR_OP_DECLARE_LOCAL)) {
    return;
  }
  if (!rz_allowed_use(z, i, op)) {
    z->locals[local].escaped = 1;
  }
}

static void rz_check_escapes(RzFunc *z) {
  size_t i;
  for (i = 0; i < z->fn->instruction_count; i++) {
    const IRInstruction *in = &z->fn->instructions[i];
    size_t k;
    rz_check_operand(z, (int)i, &in->dest);
    rz_check_operand(z, (int)i, &in->lhs);
    rz_check_operand(z, (int)i, &in->rhs);
    for (k = 0; k < in->argument_count; k++) {
      rz_check_operand(z, (int)i, &in->arguments[k]);
    }
  }
}

IRFunction *rz_callee(const RzFunc *z, const IRInstruction *in) {
  size_t i;
  if (!z->prog || in->op != IR_OP_CALL || !in->text ||
      strcmp(in->text, "memset") == 0 || strcmp(in->text, "memcpy") == 0 ||
      strcmp(in->text, "memmove") == 0) {
    return NULL;
  }
  for (i = 0; i < z->prog->function_count; i++) {
    IRFunction *fn = z->prog->functions[i];
    if (fn && fn->name && fn->instruction_count > 0 &&
        strcmp(fn->name, in->text) == 0) {
      return fn->parameter_count == in->argument_count ? fn : NULL;
    }
  }
  return NULL;
}

int rz_call_offset(const RzFunc *z, int i, int local, int64_t *offset) {
  const IRInstruction *in = &z->fn->instructions[i];
  size_t k;
  if (in->op != IR_OP_CALL || rz_memset_fill(z, in)) {
    return RZ_NONE;
  }
  for (k = 0; k < in->argument_count; k++) {
    int id = rz_name(z, &in->arguments[k]);
    if (rz_is_address(z, &in->arguments[k]) && z->addr[id].local == local) {
      *offset = z->addr[id].offset;
      return (int)k;
    }
  }
  return RZ_NONE;
}

static void rz_check_call(RzFunc *z, const IRInstruction *in) {
  size_t k;
  size_t m;
  for (k = 0; k < in->argument_count; k++) {
    const RzAddr *a;
    if (!rz_is_address(z, &in->arguments[k])) {
      continue;
    }
    a = &z->addr[rz_name(z, &in->arguments[k])];
    if (a->index != RZ_NONE || a->offset < 0 ||
        a->offset >= z->locals[a->local].size) {
      z->locals[a->local].escaped = 1;
    }
    for (m = 0; m < k; m++) {
      if (rz_is_address(z, &in->arguments[m]) &&
          z->addr[rz_name(z, &in->arguments[m])].local == a->local) {
        z->locals[a->local].escaped = 1;
      }
    }
  }
}

static void rz_check_calls(RzFunc *z) {
  size_t i;
  for (i = 0; i < z->fn->instruction_count; i++) {
    const IRInstruction *in = &z->fn->instructions[i];
    if (in->op == IR_OP_CALL && !rz_memset_fill(z, in)) {
      rz_check_call(z, in);
    }
  }
}

static int rz_range_ok(const RzFunc *z, const RzAddr *a, int64_t size) {
  return a->local < 0 || a->index != RZ_NONE ||
         (a->offset >= 0 && size >= 0 &&
          a->offset + size <= z->locals[a->local].size);
}

static void rz_check_ranges(RzFunc *z) {
  size_t i;
  for (i = 0; i < z->fn->instruction_count; i++) {
    RzAccess a;
    if (!rz_access(z, (int)i, &a)) {
      continue;
    }
    if (!rz_range_ok(z, &a.at, a.size) || a.size <= 0) {
      if (a.at.local >= 0) {
        z->locals[a.at.local].escaped = 1;
      }
    }
    if (!rz_range_ok(z, &a.from, a.size) && a.from.local >= 0) {
      z->locals[a.from.local].escaped = 1;
    }
  }
}

int rz_function_supported(const IRFunction *fn) {
  size_t i;
  for (i = 0; i < fn->instruction_count; i++) {
    IROpcode op = fn->instructions[i].op;
    if (op == IR_OP_INLINE_ASM || op == IR_OP_ASM_RESULT || op == IR_OP_PHI) {
      return 0;
    }
  }
  return 1;
}

void rz_close(RzFunc *z) {
  rv_map_free(&z->names);
  free(z->name_text);
  free(z->defs);
  free(z->def_at);
  free(z->is_temp);
  free(z->in_memory);
  free(z->nonneg);
  free(z->addr);
  free(z->locals);
  rz_cfg_free(&z->g);
  memset(z, 0, sizeof(*z));
}

static void rz_seed_param(RzFunc *z) {
  int id;
  RzLocal *l;
  z->param_id = RZ_NONE;
  if (!z->param || !rv_map_get(&z->names, z->param, &id)) {
    return;
  }
  z->param_id = id;
  l = &z->locals[z->nlocals];
  l->name = z->param;
  l->size = z->param_size;
  l->escaped = z->defs[id] != 0 || z->in_memory[id] || z->is_temp[id] ||
               z->addr[id].local != RZ_NONE || z->param_size <= 0 ||
               z->param_size > RZ_LOCAL_MAX;
  z->addr[id].local = z->nlocals;
  z->addr[id].offset = 0;
  z->addr[id].index = RZ_NONE;
  z->addr[id].scale = 0;
  z->addr[id].site = RZ_NONE;
  z->is_temp[id] = 1;
  z->nlocals++;
}

int rz_open(RzFunc *z, IRFunction *fn, int word, int fills_known) {
  int round;
  const IRProgram *prog = z->prog;
  const char *param = z->param;
  int64_t param_size = z->param_size;
  memset(z, 0, sizeof(*z));
  z->fn = fn;
  z->prog = prog;
  z->param = param;
  z->param_size = param_size;
  z->word = word;
  z->fills_known = fills_known;
  if (!rz_open_names(z)) {
    return 0;
  }
  rz_count_defs(z);
  if (!rz_cfg_build(z)) {
    return 0;
  }
  rz_find_carriers(z);
  rz_open_locals(z);
  rz_seed_param(z);
  for (round = 0; round < RZ_INDEX_DEPTH * 4 && rz_address_round(z); round++) {
  }
  rz_check_escapes(z);
  rz_check_calls(z);
  rz_check_ranges(z);
  if (z->g.reachable) {
    rz_nonneg(z);
  }
  return 1;
}

static int rz_any_local(const RzFunc *z) {
  int k;
  for (k = 0; k < z->nlocals; k++) {
    if (!z->locals[k].escaped) {
      return 1;
    }
  }
  return 0;
}

static void rz_note(const RzFunc *z, const IRFunction *fn, int changed) {
  long long v[3];
  int k;
  if (!rv_fact_wanted(0) || !fn->name) {
    return;
  }
  v[0] = 0;
  v[1] = changed;
  v[2] = 0;
  for (k = 0; k < z->nlocals; k++) {
    v[2] += z->locals[k].escaped != 0;
  }
  if (v[1] || v[2]) {
    rv_fact(0, RV_FACT_DID, fn->name, "zero", v, 3, NULL);
  }
}

static int rz_function(const IRProgram *prog, IRFunction *fn, int word,
                       int fills_known) {
  RzFunc z;
  int changed = 0;
  int ok;
  if (!rz_function_supported(fn)) {
    return 1;
  }
  memset(&z, 0, sizeof(z));
  z.prog = rm_pass_skipped("zerocall") ? NULL : prog;
  if (fills_known && !rm_pass_skipped("zerocopy")) {
    ok = rz_open(&z, fn, word, fills_known);
    if (ok && z.g.reachable && rz_any_local(&z)) {
      ok = rz_forward_zero_copies(&z, &changed);
    }
    rz_close(&z);
    if (!ok) {
      return 0;
    }
  }
  if (rm_pass_skipped("zerodead")) {
    return 1;
  }
  z.prog = rm_pass_skipped("zerocall") ? NULL : prog;
  z.param = NULL;
  ok = rz_open(&z, fn, word, fills_known);
  if (ok && z.g.reachable && rz_any_local(&z)) {
    ok = rz_drop_dead_zeroing(&z, &changed);
  }
  rz_note(&z, fn, changed);
  rz_close(&z);
  return ok;
}

static int rz_program_defines(const IRProgram *prog, const char *name) {
  size_t i;
  for (i = 0; i < prog->function_count; i++) {
    const IRFunction *fn = prog->functions[i];
    if (fn && fn->name && fn->instruction_count > 0 &&
        strcmp(fn->name, name) == 0) {
      return 1;
    }
  }
  return 0;
}

int riscv_ir_zero_locals(IRProgram *prog, int xlen) {
  int fills_known;
  size_t i;
  if (!prog) {
    return 1;
  }
  if (!riscv_ir_vector_calls(prog, xlen) || !riscv_ir_bulk_loops(prog, xlen)) {
    return 0;
  }
  fills_known = !rz_program_defines(prog, "memset");
  for (i = 0; i < prog->function_count; i++) {
    IRFunction *fn = prog->functions[i];
    if (fn && fn->instruction_count > 0 &&
        !rz_function(prog, fn, xlen / 8, fills_known)) {
      return 0;
    }
  }
  return 1;
}
