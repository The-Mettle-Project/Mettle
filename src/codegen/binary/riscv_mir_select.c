#include "codegen/binary/riscv_mir_sel.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int rm_decline(RmSel *s, const char *fmt, ...) {
  va_list args;
  if (!s->declined) {
    va_start(args, fmt);
    vsnprintf(s->reason, sizeof(s->reason), fmt, args);
    va_end(args);
    s->declined = 1;
  }
  return 0;
}

int rm_ok(RmSel *s) {
  if (s->declined) {
    return 0;
  }
  if (riscv_emit_failed(&s->scratch)) {
    return rm_decline(s, "%s", riscv_error_reason(&s->scratch));
  }
  if (s->m->failed) {
    return rm_decline(s, "the function is too large for the machine IR");
  }
  return 1;
}

const char *rm_sel_reason(const RmSel *s) { return s->reason; }

int rm_new(RmSel *s) { return rm_vreg(s->m); }

int rm_e_op(RmSel *s, RiscvOp op, int rd, int rs1, int rs2) {
  RmInst *in = rm_push(s->m, RM_OP);
  if (!in) {
    return rm_ok(s);
  }
  in->op = (unsigned char)op;
  in->rd = rd;
  in->rs1 = rs1;
  in->rs2 = rs2;
  return 1;
}

int rm_e_imm(RmSel *s, RiscvOp op, int rd, int rs1, int64_t imm) {
  RmInst *in = rm_push(s->m, RM_OP);
  if (!in) {
    return rm_ok(s);
  }
  in->op = (unsigned char)op;
  in->rd = rd;
  in->rs1 = rs1;
  in->imm = imm;
  return 1;
}

int rm_e_li(RmSel *s, int rd, int64_t value) {
  RmInst *in = rm_push(s->m, RM_LI);
  if (!in) {
    return rm_ok(s);
  }
  in->rd = rd;
  in->imm = value;
  return 1;
}

int rm_e_mv(RmSel *s, int rd, int rs) {
  RmInst *in;
  if (rs == RISCV_ZERO) {
    return rm_e_li(s, rd, 0);
  }
  if (rd == rs) {
    return 1;
  }
  in = rm_push(s->m, RM_MV);
  if (!in) {
    return rm_ok(s);
  }
  in->rd = rd;
  in->rs1 = rs;
  return 1;
}

int rm_e_ext(RmSel *s, int rd, int rs, int bytes, int is_unsigned) {
  RmInst *in;
  if (bytes >= s->word) {
    return rm_e_mv(s, rd, rs);
  }
  if (rs == RISCV_ZERO) {
    return rm_e_li(s, rd, 0);
  }
  in = rm_push(s->m, RM_EXT);
  if (!in) {
    return rm_ok(s);
  }
  in->rd = rd;
  in->rs1 = rs;
  in->width = (unsigned char)bytes;
  in->flags = is_unsigned ? RM_F_UNSIGNED : 0;
  return 1;
}

int rm_e_load(RmSel *s, RiscvOp op, int rd, int base, int64_t offset) {
  return rm_e_imm(s, op, rd, base, offset);
}

int rm_e_store(RmSel *s, RiscvOp op, int value, int base, int64_t offset) {
  RmInst *in = rm_push(s->m, RM_OP);
  if (!in) {
    return rm_ok(s);
  }
  in->op = (unsigned char)op;
  in->rs1 = base;
  in->rs2 = value;
  in->imm = offset;
  return 1;
}

int rm_e_load_obj(RmSel *s, RiscvOp op, int rd, int obj, int64_t offset) {
  RmInst *in = rm_push(s->m, RM_OP);
  if (!in) {
    return rm_ok(s);
  }
  in->op = (unsigned char)op;
  in->rd = rd;
  in->obj = obj;
  in->imm = offset;
  return 1;
}

int rm_e_store_obj(RmSel *s, RiscvOp op, int value, int obj, int64_t offset) {
  RmInst *in = rm_push(s->m, RM_OP);
  if (!in) {
    return rm_ok(s);
  }
  in->op = (unsigned char)op;
  in->rs2 = value;
  in->obj = obj;
  in->imm = offset;
  return 1;
}

int rm_e_frame(RmSel *s, int rd, int obj, int64_t offset) {
  RmInst *in = rm_push(s->m, RM_FRAME);
  if (!in) {
    return rm_ok(s);
  }
  in->rd = rd;
  in->obj = obj;
  in->imm = offset;
  return 1;
}

int rm_e_branch(RmSel *s, RiscvOp op, int a, int b, int label) {
  RmInst *in = rm_push(s->m, RM_BRANCH);
  if (!in) {
    return rm_ok(s);
  }
  in->op = (unsigned char)op;
  in->rs1 = a;
  in->rs2 = b;
  in->obj = label;
  return 1;
}

int rm_e_jump(RmSel *s, int label) {
  RmInst *in = rm_push(s->m, RM_JUMP);
  if (!in) {
    return rm_ok(s);
  }
  in->obj = label;
  return 1;
}

int rm_e_label(RmSel *s, int label) {
  RmInst *in = rm_push(s->m, RM_LABEL);
  if (!in) {
    return rm_ok(s);
  }
  in->obj = label;
  return 1;
}

RvValue *rm_value(RmSel *s, const IROperand *op) {
  RvValue *v = op->name ? rv_value(&s->f, op->name) : NULL;
  if (!v) {
    rm_decline(s, "'%s' has no storage", op->name ? op->name : "?");
  }
  return v;
}

int rm_value_index(RmSel *s, const RvValue *v) {
  return (int)(v - s->f.values);
}

int rm_ir_label(RmSel *s, const char *name) {
  int label;
  if (!name) {
    rm_decline(s, "a branch has no target label");
    return RM_NONE;
  }
  if (rv_map_get(&s->labels, name, &label)) {
    return label;
  }
  label = rm_label(s->m);
  if (!rv_map_put(&s->labels, name, label)) {
    rm_decline(s, "out of memory naming labels");
    return RM_NONE;
  }
  return label;
}

int rm_string(RmSel *s, const IROperand *op, int chars_only, int rd) {
  RmInst *in = rm_push(s->m, RM_STR);
  if (!in) {
    return rm_ok(s);
  }
  in->rd = rd;
  in->str = op;
  in->flags = chars_only ? RM_F_CHARS : 0;
  return 1;
}

int rm_named(RmSel *s, RmKind kind, int rd, const char *name,
             int64_t addend) {
  RmInst *in = rm_push(s->m, kind);
  if (!in) {
    return rm_ok(s);
  }
  in->rd = rd;
  in->sym = name;
  in->imm = addend;
  return 1;
}

int rm_symbol_address(RmSel *s, const RvValue *v, int rd) {
  int idx = rm_value_index(s, v);
  if (s->home[idx] != RM_NONE) {
    return rm_decline(s, "'%s' lives in a register and has no address",
                      v->name);
  }
  switch (v->kind) {
  case RV_VAL_LOCAL:
  case RV_VAL_PARAM:
    return rm_e_frame(s, rd, s->obj[idx], 0);
  case RV_VAL_GLOBAL:
    return rm_named(s, RM_SYM, rd, rv_link_name(v->symbol), 0);
  case RV_VAL_FUNC:
    return rm_named(s, RM_FUNC, rd, v->name, 0);
  default:
    return rm_decline(s, "cannot take the address of '%s'", v->name);
  }
}

static int rm_load_symbol(RmSel *s, RvValue *v, int rd) {
  int is_unsigned = 0;
  int width;
  RmInst *in;
  if (rv_type_is_float(v->type)) {
    return rm_decline(s, "'%s' is floating point", v->name);
  }
  if (rv_type_is_aggregate(v->type)) {
    if (rv_type_size(v->type, s->word) > s->word) {
      return rm_symbol_address(s, v, rd);
    }
    width = s->word;
  } else {
    width = rv_scalar_width(v->type, s->word, &is_unsigned);
  }
  if (v->kind != RV_VAL_GLOBAL) {
    return rm_e_load_obj(s, rv_load_op(width, is_unsigned), rd,
                         s->obj[rm_value_index(s, v)], 0);
  }
  if (!rm_named(s, RM_LOAD_SYM, rd, rv_link_name(v->symbol), 0)) {
    return 0;
  }
  in = &s->m->code[s->m->count - 1];
  in->op = (unsigned char)rv_load_op(width, is_unsigned);
  in->flags = v->symbol && v->symbol->is_volatile ? RM_F_VOLATILE : 0;
  return 1;
}

static int rm_use_value(RmSel *s, const IROperand *op, int *reg) {
  RvValue *v = rm_value(s, op);
  int idx;
  if (!v) {
    return 0;
  }
  idx = rm_value_index(s, v);
  if (s->home[idx] != RM_NONE) {
    *reg = s->home[idx];
    return 1;
  }
  *reg = rm_new(s);
  switch (v->kind) {
  case RV_VAL_CONST:
    return rm_e_li(s, *reg, v->symbol->const_value);
  case RV_VAL_FUNC:
    return rm_named(s, RM_FUNC, *reg, v->name, 0);
  case RV_VAL_TEMP:
    return rm_decline(s, "'%s' has no register", v->name);
  default:
    return rm_load_symbol(s, v, *reg);
  }
}

int rm_use(RmSel *s, const IROperand *op, int *reg) {
  if (s->word == 4) {
    RmPair v;
    if (!rm_pair_use(s, op, &v)) {
      return 0;
    }
    *reg = v.lo;
    return 1;
  }
  switch (op->kind) {
  case IR_OPERAND_INT:
    if (op->int_value == 0) {
      *reg = RISCV_ZERO;
      return 1;
    }
    *reg = rm_new(s);
    return rm_e_li(s, *reg, op->int_value);
  case IR_OPERAND_STRING:
    *reg = rm_new(s);
    return rm_string(s, op, 0, *reg);
  case IR_OPERAND_TEMP:
  case IR_OPERAND_SYMBOL:
    return rm_use_value(s, op, reg);
  case IR_OPERAND_FLOAT:
    return rm_decline(s, "a floating-point constant");
  default:
    return rm_decline(s, "an operand of kind %d has no value", (int)op->kind);
  }
}

int rm_use_fresh(RmSel *s, const IROperand *op, int *reg) {
  int r;
  if (!rm_use(s, op, &r)) {
    return 0;
  }
  *reg = rm_new(s);
  return rm_e_mv(s, *reg, r);
}

int rm_canon_type(RmSel *s, int rd, int rs, const MtlcType *type) {
  int is_unsigned = 0;
  int width;
  if (!type || rv_type_is_aggregate(type)) {
    return rm_e_mv(s, rd, rs);
  }
  width = rv_scalar_width(type, s->word, &is_unsigned);
  return rm_e_ext(s, rd, rs, width, is_unsigned);
}

int rm_load_word_symbol(RmSel *s, const RvValue *v, RiscvOp op, int rd,
                        int64_t addend) {
  RmInst *in;
  if (v->kind != RV_VAL_GLOBAL) {
    return rm_e_load_obj(s, op, rd, s->obj[rm_value_index(s, v)], addend);
  }
  if (!rm_named(s, RM_LOAD_SYM, rd, rv_link_name(v->symbol), addend)) {
    return 0;
  }
  in = &s->m->code[s->m->count - 1];
  in->op = (unsigned char)op;
  in->flags = v->symbol && v->symbol->is_volatile ? RM_F_VOLATILE : 0;
  return 1;
}

int rm_store_word_symbol(RmSel *s, const RvValue *v, RiscvOp op, int value,
                         int64_t addend) {
  RmInst *in;
  if (v->kind != RV_VAL_GLOBAL) {
    return rm_e_store_obj(s, op, value, s->obj[rm_value_index(s, v)], addend);
  }
  if (!rm_named(s, RM_STORE_SYM, rm_new(s), rv_link_name(v->symbol), addend)) {
    return 0;
  }
  in = &s->m->code[s->m->count - 1];
  in->op = (unsigned char)op;
  in->rs2 = value;
  in->flags = v->symbol && v->symbol->is_volatile ? RM_F_VOLATILE : 0;
  return 1;
}

static int rm_store_global(RmSel *s, RvValue *v, RiscvOp op, int reg) {
  RmInst *in;
  if (!rm_named(s, RM_STORE_SYM, rm_new(s), rv_link_name(v->symbol), 0)) {
    return 0;
  }
  in = &s->m->code[s->m->count - 1];
  in->op = (unsigned char)op;
  in->rs2 = reg;
  in->flags = v->symbol && v->symbol->is_volatile ? RM_F_VOLATILE : 0;
  return 1;
}

static int rm_store_symbol(RmSel *s, RvValue *v, int reg) {
  int is_unsigned = 0;
  int width;
  if (rv_type_is_float(v->type)) {
    return rm_decline(s, "'%s' is floating point", v->name);
  }
  if (rv_type_is_aggregate(v->type)) {
    int size = rv_type_size(v->type, s->word);
    if (size > s->word) {
      int dst = rm_new(s);
      return rm_symbol_address(s, v, dst) &&
             rm_copy_bytes(s, dst, reg, size, s->copy_align);
    }
    width = s->word;
  } else {
    width = rv_scalar_width(v->type, s->word, &is_unsigned);
  }
  if (v->kind == RV_VAL_GLOBAL) {
    return rm_store_global(s, v, rv_store_op(width), reg);
  }
  return rm_e_store_obj(s, rv_store_op(width), reg,
                        s->obj[rm_value_index(s, v)], 0);
}

int rm_store_dest(RmSel *s, const IROperand *op, int reg) {
  RvValue *v;
  int home;
  if (s->word == 4) {
    RmPair value = rm_pair_implied(reg, RM_UPPER_ZERO);
    return rm_pair_store_dest(s, op, &value);
  }
  if (op->kind == IR_OPERAND_NONE) {
    return 1;
  }
  if (op->kind != IR_OPERAND_TEMP && op->kind != IR_OPERAND_SYMBOL) {
    return rm_decline(s, "an instruction writes to an operand of kind %d",
                      (int)op->kind);
  }
  v = rm_value(s, op);
  if (!v) {
    return 0;
  }
  home = s->home[rm_value_index(s, v)];
  if (home != RM_NONE) {
    return v->kind == RV_VAL_TEMP ? rm_e_mv(s, home, reg)
                                  : rm_canon_type(s, home, reg, v->type);
  }
  if (v->kind == RV_VAL_CONST || v->kind == RV_VAL_FUNC ||
      v->kind == RV_VAL_TEMP) {
    return rm_decline(s, "'%s' is not storage and cannot be written",
                      v->name);
  }
  return rm_store_symbol(s, v, reg);
}

int rm_operand_address(RmSel *s, const IROperand *op, int *reg) {
  if (rv_operand_is_aggregate(&s->f, op, NULL)) {
    *reg = rm_new(s);
    return rm_symbol_address(s, rv_value(&s->f, op->name), *reg);
  }
  return rm_use(s, op, reg);
}

static int rm_shape_key(RmSel *s, const MtlcType *t) {
  int is_unsigned = 0;
  int width;
  if (!t) {
    return -1;
  }
  if (rv_type_is_aggregate(t) || rv_type_is_float(t)) {
    return -2;
  }
  width = rv_scalar_width(t, s->word, &is_unsigned);
  return width * 2 + is_unsigned;
}

static void rm_exclude_operand(RmSel *s, const IROperand *op, char *excluded) {
  int index;
  if ((op->kind == IR_OPERAND_TEMP || op->kind == IR_OPERAND_SYMBOL) &&
      op->name && rv_map_get(&s->f.names, op->name, &index)) {
    excluded[index] = 1;
  }
}

static void rm_exclude_declaration(RmSel *s, const IRInstruction *in,
                                   char *excluded) {
  const MtlcType *t =
      in->value_type ? in->value_type : rv_lookup_type(s->p, in->text);
  RvValue *v = in->dest.kind == IR_OPERAND_SYMBOL && in->dest.name
                   ? rv_value(&s->f, in->dest.name)
                   : NULL;
  if (v && v->kind == RV_VAL_LOCAL &&
      rm_shape_key(s, t) != rm_shape_key(s, v->type)) {
    excluded[v - s->f.values] = 1;
  }
}

static int rm_register_candidate(const RvValue *v) {
  if (v->kind == RV_VAL_TEMP) {
    return 1;
  }
  if (v->kind != RV_VAL_LOCAL && v->kind != RV_VAL_PARAM) {
    return 0;
  }
  return v->type && !rv_type_is_aggregate(v->type) &&
         !rv_type_is_float(v->type);
}

static int rm_place_value(RmSel *s, size_t i, int excluded) {
  RvValue *v = &s->f.values[i];
  int size;
  int align;
  s->home[i] = RM_NONE;
  s->obj[i] = RM_NONE;
  if (!excluded && rm_register_candidate(v)) {
    s->home[i] = rm_new(s);
    return s->home[i] != RM_NONE;
  }
  if (v->kind != RV_VAL_LOCAL && v->kind != RV_VAL_PARAM) {
    return 1;
  }
  size = v->size > RV_SLOT ? v->size : RV_SLOT;
  align = rv_type_alignment(v->type, 16);
  s->obj[i] = rm_object(s->m, rv_round(size, RV_SLOT),
                        align < RV_SLOT ? RV_SLOT : align, RM_OBJ_LOCAL);
  return s->obj[i] != RM_NONE;
}

static int rm_plan_values(RmSel *s) {
  size_t n = s->f.value_count;
  char *excluded = calloc(n + 1, 1);
  size_t i;
  int ok = 1;
  s->home = malloc((n + 1) * sizeof(int));
  s->obj = malloc((n + 1) * sizeof(int));
  s->dbg_values = n;
  if (!excluded || !s->home || !s->obj) {
    free(excluded);
    return rm_decline(s, "out of memory placing values");
  }
  for (i = 0; i < s->f.fn->instruction_count; i++) {
    const IRInstruction *in = &s->f.fn->instructions[i];
    if (in->op == IR_OP_ADDRESS_OF) {
      rm_exclude_operand(s, &in->lhs, excluded);
    } else if (in->op == IR_OP_DECLARE_LOCAL) {
      rm_exclude_declaration(s, in, excluded);
    }
  }
  for (i = 0; i < n && ok; i++) {
    ok = rm_place_value(s, i, excluded[i]);
  }
  free(excluded);
  return ok ? rm_ok(s) : rm_decline(s, "out of memory placing values");
}

RmSel *rm_sel_create(RvProgram *p, RvFnInfo *info, RmFunc *m) {
  RmSel *s = calloc(1, sizeof(*s));
  if (!s) {
    return NULL;
  }
  s->p = p;
  s->m = m;
  s->info = info;
  s->word = p->word;
  s->sret = RM_NONE;
  s->arg_copy = RM_NONE;
  s->probe_program = *p;
  s->probe_program.no_homes = 1;
  riscv_emit_init(&s->scratch, p->xlen);
  s->probe_program.e = &s->scratch;
  s->f.p = &s->probe_program;
  s->f.e = &s->scratch;
  s->f.fn = info->fn;
  s->labels_ready = rv_map_init(&s->labels, 16);
  if (!s->labels_ready) {
    rm_decline(s, "out of memory");
    return s;
  }
  if (!rv_function_layout(&s->f)) {
    rm_ok(s);
    return s;
  }
  s->incoming = rm_object(m, 0, 16, RM_OBJ_INCOMING);
  if (s->f.arg_copy_size > 0) {
    s->arg_copy = rm_object(m, s->f.arg_copy_size, 16, RM_OBJ_LOCAL);
  }
  m->xlen = p->xlen;
  if (rm_plan_values(s)) {
    rm_upper_plan(s);
  }
  return s;
}

void rm_sel_destroy(RmSel *s) {
  if (!s) {
    return;
  }
  rv_function_free(&s->f);
  if (s->labels_ready) {
    rv_map_free(&s->labels);
  }
  riscv_emit_free(&s->scratch);
  free(s->home);
  free(s->obj);
  free(s->home_hi);
  free(s->upper);
  rm_ranges_free(s);
  if (s->oracle) {
    ir_value_range_oracle_destroy(s->oracle);
  }
  free(s);
}

static int rm_sel_control(RmSel *s, const IRInstruction *in, int *done) {
  int label;
  *done = 1;
  switch (in->op) {
  case IR_OP_NOP:
  case IR_OP_PREFETCH:
    return 1;
  case IR_OP_DECLARE_LOCAL:
    return rv_declare_local(&s->f, in);
  case IR_OP_LABEL:
    label = rm_ir_label(s, in->text);
    return label != RM_NONE && rm_e_label(s, label);
  case IR_OP_JUMP:
    label = rm_ir_label(s, in->text);
    return label != RM_NONE && rm_e_jump(s, label);
  case IR_OP_BRANCH_ZERO:
  case IR_OP_BRANCH_EQ:
    return s->word == 4 ? rm_pair_sel_branch(s, in) : rm_sel_branch(s, in);
  case IR_OP_RETURN:
    return s->word == 4 ? rm_pair_sel_return(s, in) : rm_sel_return(s, in);
  case IR_OP_INLINE_ASM:
    return rm_sel_asm(s, in);
  default:
    *done = 0;
    return 1;
  }
}

static int rm_sel_pair_value(RmSel *s, const IRInstruction *in, int *done) {
  *done = 1;
  switch (in->op) {
  case IR_OP_ASSIGN:
    return rm_pair_sel_assign(s, in);
  case IR_OP_LOAD:
    return rm_pair_sel_load(s, in);
  case IR_OP_STORE:
    return rm_pair_sel_store(s, in);
  case IR_OP_BINARY:
    return rm_pair_sel_binary(s, in);
  case IR_OP_UNARY:
    return rm_pair_sel_unary(s, in);
  case IR_OP_CAST:
    return rm_pair_sel_cast(s, in);
  case IR_OP_SELECT:
    return rm_pair_sel_select(s, in);
  case IR_OP_CALL:
  case IR_OP_CALL_INDIRECT:
    return rm_pair_sel_call(s, in);
  default:
    *done = 0;
    return 1;
  }
}

static int rm_sel_value(RmSel *s, const IRInstruction *in, size_t index) {
  int done = 0;
  if (s->word == 4) {
    int ok = rm_sel_pair_value(s, in, &done);
    if (done) {
      return ok;
    }
  }
  switch (in->op) {
  case IR_OP_ASSIGN:
    return rm_sel_assign(s, in);
  case IR_OP_ADDRESS_OF:
    return rm_sel_address_of(s, in);
  case IR_OP_LOAD:
    return rm_sel_load(s, in);
  case IR_OP_STORE:
    return rm_sel_store(s, in);
  case IR_OP_BINARY:
    return rm_sel_binary(s, in);
  case IR_OP_UNARY:
    return rm_sel_unary(s, in);
  case IR_OP_CAST:
    return rm_sel_cast(s, in);
  case IR_OP_SELECT:
    return rm_sel_select(s, in);
  case IR_OP_MEMCPY_INLINE:
    return rm_sel_memcpy(s, in);
  case IR_OP_CALL:
  case IR_OP_CALL_INDIRECT:
    return rm_sel_call(s, in, index);
  case IR_OP_NEW:
    return rm_decline(s, "'new' allocates");
  default:
    return rm_decline(s, "%s has no machine-IR selection",
                      ir_opcode_name(in->op));
  }
}

static int rm_sel_body(RmSel *s) {
  const IRFunction *fn = s->f.fn;
  size_t i;
  for (i = 0; i < fn->instruction_count && rm_ok(s); i++) {
    const IRInstruction *in = &fn->instructions[i];
    int done = 0;
    int start = s->m->count;
    rm_set_source(&in->location);
    rm_set_site(s->p->debug_locals ? in->inline_site : 0);
    if (i + 1 < fn->instruction_count) {
      int fused = s->word == 4
                      ? rm_pair_sel_fuse(s, in, &fn->instructions[i + 1])
                      : rm_sel_fuse(s, in, &fn->instructions[i + 1]);
      if (fused < 0) {
        return 0;
      }
      if (fused) {
        i++;
        if (!rm_dbg_note(s, in, 2, start)) {
          return 0;
        }
        continue;
      }
    }
    if (!rm_sel_control(s, in, &done) ||
        (!done && !rm_sel_value(s, in, i))) {
      return rm_ok(s) ? rm_decline(s, "selection failed") : 0;
    }
    if (!rm_dbg_note(s, in, 1, start)) {
      return 0;
    }
  }
  return rm_ok(s);
}

int rm_select(RmSel *s) {
  RmFunc *m = s->m;
  int body;
  rm_dbg_begin(s);
  body = rm_ok(s) && rm_sel_params(s) && rm_sel_body(s);
  rm_set_source(NULL);
  rm_set_site(0);
  if (!body) {
    return 0;
  }
  if (m->count == 0 || (m->code[m->count - 1].kind != RM_RET &&
                        m->code[m->count - 1].kind != RM_JUMP)) {
    if (!rm_push(m, RM_RET)) {
      return rm_ok(s);
    }
  }
  return rm_ok(s);
}
