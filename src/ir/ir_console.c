#include "ir_console.h"

#include "../codegen/target.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum {
  CS_LIT = 1,
  CS_INT,
  CS_UINT,
  CS_CHAR,
  CS_BOOL,
  CS_CSTR,
  CS_INT32,
  CS_UINT32,
  CS_STR,
  CS_CONCAT
} CsKind;

typedef struct {
  const char *name;
  CsKind kind;
  size_t def;
  size_t uses;
  size_t chain_uses;
  long free_at;
  long sides[2];
  IROperand value;
  int captured;
} CsNode;

typedef struct {
  const char *name;
  long node;
  size_t assign_at;
  size_t uses;
  long print_at;
  long free_at;
} CsLocal;

typedef struct {
  IRFunction *fn;
  const IRInstruction *code;
  size_t count;
  CsNode *nodes;
  size_t node_count;
  size_t node_capacity;
  CsLocal *locals;
  size_t local_count;
  size_t local_capacity;
  unsigned char *drop;
  long *site;
  unsigned next_temp;
  int failed;
} CsFunc;

static const char *const CS_LEAVES[][2] = {
    {"mettle_string_from_int", "mettle_console_int"},
    {"mettle_string_from_uint", "mettle_console_uint"},
    {"mettle_string_from_char", "mettle_console_char"},
    {"mettle_string_from_bool", "mettle_console_bool"},
    {"mettle_string_from_cstring", "mettle_console_cstring"},
    {"mettle_string_from_int32", "mettle_console_int32"},
    {"mettle_string_from_uint32", "mettle_console_uint32"}};

static int cs_ends_with(const char *text, const char *tail);

static int g_cs_wide = 0;

static const char *cs_leaf_writer(CsKind kind) {
  if (g_cs_wide && kind == CS_INT32) {
    return "mettle_console_int";
  }
  if (g_cs_wide && kind == CS_UINT32) {
    return "mettle_console_uint";
  }
  return CS_LEAVES[kind - CS_INT][1];
}

static int cs_program_wide(const IRProgram *program) {
  static const char *const wide[] = {
      "mettle_string_from_int", "mettle_string_from_uint",
      "mettle_console_int", "mettle_console_uint"};
  for (size_t f = 0; f < program->function_count; f++) {
    const IRFunction *fn = program->functions[f];
    for (size_t i = 0; fn && i < fn->instruction_count; i++) {
      const IRInstruction *in = &fn->instructions[i];
      for (size_t k = 0; in->op == IR_OP_CALL && in->text &&
                         k < sizeof(wide) / sizeof(wide[0]);
           k++) {
        if (strcmp(in->text, wide[k]) == 0 && fn->name &&
            !strstr(fn->name, "mettle_string_") &&
            !strstr(fn->name, "mettle_console_")) {
          return 1;
        }
      }
    }
  }
  return 0;
}

static CsKind cs_leaf_kind(const char *callee) {
  size_t i;
  for (i = 0; i < sizeof(CS_LEAVES) / sizeof(CS_LEAVES[0]); i++) {
    if (strcmp(callee, CS_LEAVES[i][0]) == 0) {
      return (CsKind)(CS_INT + i);
    }
  }
  return (CsKind)0;
}

static int cs_is_call(const IRInstruction *in, const char *name, size_t args) {
  return in->op == IR_OP_CALL && in->text && strcmp(in->text, name) == 0 &&
         in->argument_count == args;
}

static int cs_named(const IROperand *op, IROperandKind kind) {
  return op->kind == kind && op->name;
}

static long cs_find_node(const CsFunc *f, const IROperand *op) {
  size_t i;
  if (!cs_named(op, IR_OPERAND_TEMP)) {
    return -1;
  }
  for (i = 0; i < f->node_count; i++) {
    if (strcmp(f->nodes[i].name, op->name) == 0) {
      return (long)i;
    }
  }
  return -1;
}

static long cs_find_local(const CsFunc *f, const IROperand *op) {
  size_t i;
  if (!cs_named(op, IR_OPERAND_SYMBOL)) {
    return -1;
  }
  for (i = 0; i < f->local_count; i++) {
    if (strcmp(f->locals[i].name, op->name) == 0) {
      return (long)i;
    }
  }
  return -1;
}

static CsNode *cs_new_node(CsFunc *f, const IRInstruction *in, size_t at,
                           CsKind kind) {
  CsNode *node;
  if (f->node_count == f->node_capacity) {
    size_t grown = f->node_capacity ? f->node_capacity * 2 : 16;
    CsNode *table = realloc(f->nodes, grown * sizeof(CsNode));
    if (!table) {
      f->failed = 1;
      return NULL;
    }
    f->nodes = table;
    f->node_capacity = grown;
  }
  node = &f->nodes[f->node_count++];
  memset(node, 0, sizeof(*node));
  node->name = in->dest.name;
  node->kind = kind;
  node->def = at;
  node->free_at = -1;
  node->sides[0] = -1;
  node->sides[1] = -1;
  return node;
}

static void cs_new_local(CsFunc *f, const IRInstruction *in, size_t at,
                         long node) {
  CsLocal *local;
  if (f->local_count == f->local_capacity) {
    size_t grown = f->local_capacity ? f->local_capacity * 2 : 16;
    CsLocal *table = realloc(f->locals, grown * sizeof(CsLocal));
    if (!table) {
      f->failed = 1;
      return;
    }
    f->locals = table;
    f->local_capacity = grown;
  }
  local = &f->locals[f->local_count++];
  local->name = in->dest.name;
  local->node = node;
  local->assign_at = at;
  local->uses = 0;
  local->print_at = -1;
  local->free_at = -1;
}

static void cs_define(CsFunc *f, size_t at) {
  const IRInstruction *in = &f->code[at];
  CsKind kind;
  CsNode *node;
  if (in->op != IR_OP_CALL || !in->text ||
      !cs_named(&in->dest, IR_OPERAND_TEMP) ||
      cs_find_node(f, &in->dest) >= 0) {
    return;
  }
  kind = cs_leaf_kind(in->text);
  if (kind && in->argument_count == 1) {
    node = cs_new_node(f, in, at, kind);
    if (node) {
      node->value = in->arguments[0];
    }
    return;
  }
  if (cs_is_call(in, "mettle_string_concat", 2)) {
    node = cs_new_node(f, in, at, CS_CONCAT);
    if (node) {
      node->sides[0] = cs_find_node(f, &in->arguments[0]);
      node->sides[1] = cs_find_node(f, &in->arguments[1]);
    }
  }
}

static void cs_count_operand(CsFunc *f, const IROperand *op) {
  long node = cs_find_node(f, op);
  long local = cs_find_local(f, op);
  if (node >= 0) {
    f->nodes[node].uses++;
  }
  if (local >= 0) {
    f->locals[local].uses++;
  }
}

static void cs_count_uses(CsFunc *f, size_t at) {
  const IRInstruction *in = &f->code[at];
  size_t k;
  if (in->op == IR_OP_DECLARE_LOCAL) {
    return;
  }
  cs_count_operand(f, &in->lhs);
  cs_count_operand(f, &in->rhs);
  cs_count_operand(f, &in->dest);
  for (k = 0; k < in->argument_count; k++) {
    cs_count_operand(f, &in->arguments[k]);
  }
}

static void cs_chain_use(CsFunc *f, const IROperand *op) {
  long node = cs_find_node(f, op);
  if (node >= 0) {
    f->nodes[node].chain_uses++;
  }
}

static void cs_note_free(CsFunc *f, size_t at) {
  const IRInstruction *in = &f->code[at];
  long node = cs_find_node(f, &in->arguments[0]);
  long local = cs_find_local(f, &in->arguments[0]);
  if (node >= 0 && f->nodes[node].free_at < 0) {
    f->nodes[node].free_at = (long)at;
    f->nodes[node].chain_uses++;
  }
  if (local >= 0 && f->locals[local].free_at < 0 &&
      f->locals[local].print_at >= 0) {
    f->locals[local].free_at = (long)at;
  }
}

static int cs_declared(const CsFunc *f, const IROperand *op) {
  size_t i;
  for (i = 0; i < f->count; i++) {
    const IRInstruction *in = &f->code[i];
    if (in->op == IR_OP_DECLARE_LOCAL &&
        cs_named(&in->dest, IR_OPERAND_SYMBOL) &&
        strcmp(in->dest.name, op->name) == 0) {
      return 1;
    }
  }
  return 0;
}

static void cs_classify(CsFunc *f, size_t at, const char *const *printers) {
  const IRInstruction *in = &f->code[at];
  long local;
  if (in->op == IR_OP_ASSIGN && cs_named(&in->dest, IR_OPERAND_SYMBOL) &&
      cs_find_node(f, &in->lhs) >= 0 && cs_find_local(f, &in->dest) < 0 &&
      cs_declared(f, &in->dest)) {
    cs_chain_use(f, &in->lhs);
    cs_new_local(f, in, at, cs_find_node(f, &in->lhs));
    return;
  }
  if (cs_is_call(in, "mettle_string_concat", 2) &&
      cs_named(&in->dest, IR_OPERAND_TEMP)) {
    cs_chain_use(f, &in->arguments[0]);
    cs_chain_use(f, &in->arguments[1]);
    return;
  }
  if (cs_is_call(in, "mettle_string_free", 1)) {
    cs_note_free(f, at);
    return;
  }
  if (cs_is_call(in, printers[0], 1) || cs_is_call(in, printers[1], 1)) {
    local = cs_find_local(f, &in->arguments[0]);
    if (local >= 0 && f->locals[local].print_at < 0) {
      f->locals[local].print_at = (long)at;
    }
  }
}

static int cs_quiet(const CsFunc *f, const IRInstruction *in) {
  switch (in->op) {
  case IR_OP_NOP:
  case IR_OP_LABEL:
  case IR_OP_JUMP:
  case IR_OP_BRANCH_ZERO:
  case IR_OP_BRANCH_EQ:
  case IR_OP_DECLARE_LOCAL:
  case IR_OP_ADDRESS_OF:
  case IR_OP_LOAD:
  case IR_OP_BINARY:
  case IR_OP_UNARY:
  case IR_OP_CAST:
  case IR_OP_SELECT:
    return 1;
  case IR_OP_ASSIGN:
    return in->dest.kind == IR_OPERAND_TEMP;
  case IR_OP_CALL:
    if (cs_is_call(in, "mettle_string_free", 1)) {
      return cs_find_node(f, &in->arguments[0]) >= 0;
    }
    return in->text && (cs_leaf_kind(in->text) ||
                        strcmp(in->text, "mettle_string_concat") == 0);
  default:
    return 0;
  }
}

static int cs_still(const CsFunc *f, size_t from, size_t to, size_t chain) {
  size_t i;
  if (from > to) {
    return 0;
  }
  for (i = from + 1; i < to; i++) {
    if (i != chain && !cs_quiet(f, &f->code[i])) {
      return 0;
    }
  }
  return 1;
}

static int cs_side_closed(const CsFunc *f, const CsNode *node, int side,
                          const CsLocal *local, int depth);

static int cs_closed(const CsFunc *f, long index, const CsLocal *local,
                     int depth) {
  const CsNode *node = &f->nodes[index];
  size_t expected = 1 + (node->free_at >= 0 ? 1u : 0u);
  if (depth > 256 || node->chain_uses != expected ||
      node->uses != expected + 1 || node->def >= (size_t)local->print_at) {
    return 0;
  }
  if (node->kind == CS_CONCAT) {
    return cs_side_closed(f, node, 0, local, depth) &&
           cs_side_closed(f, node, 1, local, depth);
  }
  if (node->kind == CS_CSTR) {
    return cs_still(f, node->def, (size_t)local->print_at, local->assign_at);
  }
  return 1;
}

static int cs_side_closed(const CsFunc *f, const CsNode *node, int side,
                          const CsLocal *local, int depth) {
  const IROperand *op = &f->code[node->def].arguments[side];
  if (node->sides[side] >= 0) {
    return cs_closed(f, node->sides[side], local, depth + 1);
  }
  if (op->kind == IR_OPERAND_STRING) {
    return 1;
  }
  if (op->kind != IR_OPERAND_SYMBOL) {
    return 0;
  }
  return cs_still(f, node->def, (size_t)local->print_at, local->assign_at);
}

static int cs_local_streams(const CsFunc *f, const CsLocal *local) {
  size_t expected = 2 + (local->free_at >= 0 ? 1u : 0u);
  if (local->print_at < 0 || local->uses != expected ||
      local->assign_at >= (size_t)local->print_at ||
      (local->free_at >= 0 && local->free_at < local->print_at)) {
    return 0;
  }
  return cs_closed(f, local->node, local, 0);
}

static void cs_mark(CsFunc *f, long index) {
  CsNode *node = &f->nodes[index];
  f->drop[node->def] = 1;
  if (node->free_at >= 0) {
    f->drop[node->free_at] = 1;
  }
  if (node->kind == CS_CONCAT) {
    if (node->sides[0] >= 0) {
      cs_mark(f, node->sides[0]);
    }
    if (node->sides[1] >= 0) {
      cs_mark(f, node->sides[1]);
    }
    return;
  }
  node->captured = node->value.kind == IR_OPERAND_SYMBOL;
}

static void cs_plan(CsFunc *f, const char *const *printers) {
  size_t i;
  for (i = 0; i < f->count; i++) {
    cs_define(f, i);
  }
  for (i = 0; i < f->count && !f->failed; i++) {
    cs_classify(f, i, printers);
  }
  for (i = 0; i < f->count; i++) {
    cs_count_uses(f, i);
  }
  for (i = 0; i < f->local_count && !f->failed; i++) {
    CsLocal *local = &f->locals[i];
    if (!cs_local_streams(f, local)) {
      continue;
    }
    cs_mark(f, local->node);
    f->drop[local->assign_at] = 1;
    if (local->free_at >= 0) {
      f->drop[local->free_at] = 1;
    }
    f->site[local->print_at] = (long)i;
  }
}

static int cs_push(CsFunc *f, const IRInstruction *in) {
  if (!ir_function_append_instruction(f->fn, in)) {
    f->failed = 1;
    return 0;
  }
  return 1;
}

static int cs_call(CsFunc *f, const IRInstruction *at, const char *callee,
                   IROperand *args, size_t count) {
  IRInstruction n;
  memset(&n, 0, sizeof(n));
  n.op = IR_OP_CALL;
  n.location = at->location;
  n.text = (char *)callee;
  n.dest = ir_operand_none();
  n.arguments = args;
  n.argument_count = count;
  return cs_push(f, &n);
}

static int cs_write_text(CsFunc *f, const IRInstruction *at,
                         const IROperand *text, int line) {
  IROperand args[2];
  IRInstruction load;
  char name[32];
  int ok;
  snprintf(name, sizeof(name), ".cs%u", f->next_temp++);
  memset(&load, 0, sizeof(load));
  load.op = IR_OP_LOAD;
  load.location = at->location;
  load.dest = ir_operand_temp(name);
  load.lhs = *text;
  load.rhs = ir_operand_int((long long)mtlc_target_pointer_bytes());
  load.is_unsigned = mtlc_target_pointer_bytes() < 8;
  args[0] = load.dest;
  args[1] = ir_operand_int((long long)ir_operand_string_length(text));
  ok = cs_push(f, &load) &&
       cs_call(f, at, line ? "mettle_console_line" : "mettle_console_write",
               args, 2);
  ir_operand_destroy(&load.dest);
  return ok;
}

static int cs_capture(CsFunc *f, CsNode *node) {
  const IRInstruction *at = &f->code[node->def];
  IRInstruction n;
  char name[32];
  int ok;
  snprintf(name, sizeof(name), ".cs%u", f->next_temp++);
  memset(&n, 0, sizeof(n));
  n.op = IR_OP_ASSIGN;
  n.location = at->location;
  n.dest = ir_operand_temp(name);
  n.lhs = at->arguments[0];
  ok = cs_push(f, &n);
  if (ok) {
    node->value = f->fn->instructions[f->fn->instruction_count - 1].dest;
  }
  ir_operand_destroy(&n.dest);
  return ok;
}

static int cs_emit_side(CsFunc *f, const IRInstruction *at, const CsNode *node,
                        int side, const char *printer, int last);

static int cs_emit_node(CsFunc *f, const IRInstruction *at, long index,
                        const char *printer, int last) {
  const CsNode *node = &f->nodes[index];
  IROperand args[1];
  if (node->kind == CS_CONCAT) {
    if (!cs_emit_side(f, at, node, 0, printer, 0)) {
      return 0;
    }
    return cs_emit_side(f, at, node, 1, printer, last);
  }
  args[0] = node->value;
  return cs_call(f, at, cs_leaf_writer(node->kind), args, 1) ? 1 + last : 0;
}

static int cs_emit_side(CsFunc *f, const IRInstruction *at, const CsNode *node,
                        int side, const char *printer, int last) {
  const IROperand *op = &f->code[node->def].arguments[side];
  IROperand args[1];
  if (node->sides[side] >= 0) {
    return cs_emit_node(f, at, node->sides[side], printer, last);
  }
  if (op->kind == IR_OPERAND_STRING) {
    return cs_write_text(f, at, op, last == 1);
  }
  args[0] = *op;
  return cs_call(f, at, printer, args, 1) ? 1 + last : 0;
}

static int cs_emit_site(CsFunc *f, const IRInstruction *at,
                        const CsLocal *local, const char *const *printers) {
  IROperand args[1];
  int line = strcmp(at->text, printers[1]) == 0;
  int state = cs_emit_node(f, at, local->node, printers[0], line);
  if (state != 2) {
    return state;
  }
  args[0] = ir_operand_int(10);
  return cs_call(f, at, "mettle_console_char", args, 1);
}

static int cs_rewrite_one(CsFunc *f, size_t at, const char *const *printers) {
  const IRInstruction *in = &f->code[at];
  long node;
  if (f->site[at] >= 0) {
    return cs_emit_site(f, in, &f->locals[f->site[at]], printers);
  }
  if (f->drop[at]) {
    node = cs_find_node(f, &in->dest);
    if (node >= 0 && f->nodes[node].def == at && f->nodes[node].captured) {
      return cs_capture(f, &f->nodes[node]);
    }
    return 1;
  }
  if ((cs_is_call(in, printers[0], 1) || cs_is_call(in, printers[1], 1)) &&
      in->arguments[0].kind == IR_OPERAND_STRING) {
    return cs_write_text(f, in, &in->arguments[0],
                         strcmp(in->text, printers[1]) == 0);
  }
  return cs_push(f, in);
}

static void cs_destroy(IRInstruction *list, size_t count) {
  size_t i;
  for (i = 0; i < count; i++) {
    ir_instruction_destroy(&list[i]);
  }
  free(list);
}

static int cs_wanted(const CsFunc *f, const char *const *printers) {
  size_t i;
  for (i = 0; i < f->count; i++) {
    if (cs_is_call(&f->code[i], printers[0], 1) ||
        cs_is_call(&f->code[i], printers[1], 1)) {
      return 1;
    }
  }
  return 0;
}

static int cs_function(IRFunction *fn, const char *const *printers) {
  CsFunc f;
  IRInstruction *old = fn->instructions;
  size_t old_count = fn->instruction_count;
  size_t old_capacity = fn->instruction_capacity;
  size_t i;
  memset(&f, 0, sizeof(f));
  f.fn = fn;
  f.code = old;
  f.count = old_count;
  if (!cs_wanted(&f, printers)) {
    return 1;
  }
  f.drop = calloc(old_count + 1, 1);
  f.site = malloc((old_count + 1) * sizeof(long));
  if (f.drop && f.site) {
    for (i = 0; i < old_count; i++) {
      f.site[i] = -1;
    }
    cs_plan(&f, printers);
    fn->instructions = NULL;
    fn->instruction_count = 0;
    fn->instruction_capacity = 0;
    for (i = 0; i < old_count && !f.failed; i++) {
      if (!cs_rewrite_one(&f, i, printers)) {
        f.failed = 1;
      }
    }
    if (f.failed) {
      cs_destroy(fn->instructions, fn->instruction_count);
      fn->instructions = old;
      fn->instruction_count = old_count;
      fn->instruction_capacity = old_capacity;
    } else {
      cs_destroy(old, old_count);
      ir_function_clear_cfg(fn);
      ir_function_touch_structure(fn);
    }
  } else {
    f.failed = 1;
  }
  free(f.drop);
  free(f.site);
  free(f.nodes);
  free(f.locals);
  return !f.failed;
}

static int cs_ends_with(const char *text, const char *tail) {
  size_t n = text ? strlen(text) : 0;
  size_t m = strlen(tail);
  return n >= m && strcmp(text + n - m, tail) == 0;
}

static int cs_library_printer(const IRProgram *program, const char *name) {
  size_t i;
  for (i = 0; i < program->function_count; i++) {
    const IRFunction *fn = program->functions[i];
    if (fn && fn->name && strcmp(fn->name, name) == 0) {
      return fn->parameter_count == 1 &&
             (cs_ends_with(fn->location.filename, "std/io.bare.mettle") ||
              cs_ends_with(fn->location.filename, "std/io.nolibc.mettle"));
    }
  }
  return 0;
}

static int cs_runtime_ready(const IRProgram *program) {
  static const char *const names[] = {
      "mettle_console_write", "mettle_console_line", "mettle_console_int",
      "mettle_console_uint",  "mettle_console_char", "mettle_console_bool",
      "mettle_console_cstring"};
  size_t i;
  for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
    const IRModuleSymbol *symbol = ir_program_lookup_symbol(program, names[i]);
    if (!symbol || symbol->kind != IR_MODSYM_FUNCTION) {
      return 0;
    }
  }
  return 1;
}

static int cs_inside_library(const IRFunction *fn) {
  return cs_ends_with(fn->location.filename, "std/io.bare.mettle") ||
         cs_ends_with(fn->location.filename, "std/io.nolibc.mettle") ||
         cs_ends_with(fn->location.filename, "std/rt/bare.mettle") ||
         cs_ends_with(fn->location.filename, "std/rt/linux.mettle");
}

int ir_console_stream(IRProgram *program) {
  static const char *const printers[] = {"print", "println"};
  size_t i;
  if (!program || !cs_runtime_ready(program) ||
      !cs_library_printer(program, printers[0]) ||
      !cs_library_printer(program, printers[1])) {
    return 1;
  }
  g_cs_wide = cs_program_wide(program);
  for (i = 0; i < program->function_count; i++) {
    IRFunction *fn = program->functions[i];
    if (fn && !fn->is_naked && !cs_inside_library(fn) &&
        !cs_function(fn, printers)) {
      return 0;
    }
  }
  return 1;
}
