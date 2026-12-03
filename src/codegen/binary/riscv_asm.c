#include "codegen/binary/riscv_asm.h"
#include "codegen/binary/riscv_vector.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RA_MAX_OPERANDS 8
#define RA_LINE_MAX 512
#define RA_NAME_MAX 128

#define RA_OPTION_DEPTH 16

#define RA_X0 (-1)
#define RA_RA (-2)
#define RA_NA (-3)
#define RA_FIX (-1)

typedef struct {
  char *name;
  int label;
} RaLabel;

typedef struct {
  int is_binding;
  RiscvAsmRef ref;
  int base;
  int64_t offset;
} RaMem;

typedef struct {
  int reg;
  int csr;
  int64_t imm;
  RaMem mem;
  RiscvAsmRef target;
  char *text;
} RaOperand;

typedef struct {
  RiscvEmit *e;
  const RiscvAsmEnv *env;
  RaLabel *labels;
  size_t label_count;
  size_t label_cap;
  const char *mnemonic;
  char *error;
  size_t capacity;
  RiscvExtSet base_extensions;
  RiscvExtSet saved[RA_OPTION_DEPTH];
  int depth;
  int ordering;
  char pattern[8];
  int region;
  int skip;
} RaState;

typedef struct RaForm RaForm;

typedef int (*RaHandler)(RaState *s, const RaForm *form, RaOperand *ops,
                         int count);

struct RaForm {
  const char *name;
  const char *pattern;
  RaHandler handler;
  RiscvOp op;
  signed char rd;
  signed char rs1;
  signed char rs2;
  signed char csr;
  signed char imm;
  long long value;
};

static int ra_error(RaState *s, const char *fmt, ...) {
  va_list args;
  if (s->error && s->capacity && !s->error[0]) {
    va_start(args, fmt);
    vsnprintf(s->error, s->capacity, fmt, args);
    va_end(args);
  }
  return 0;
}

static int ra_ok(RaState *s, int result) {
  if (!result || riscv_emit_failed(s->e)) {
    return ra_error(s, "`%s`: %s", s->mnemonic,
                    riscv_error_reason(s->e));
  }
  return 1;
}

static int ra_fits12(int64_t value) {
  return value >= -2048 && value <= 2047;
}

static int ra_ident_start(int c) {
  return isalpha((unsigned char)c) || c == '_' || c == '.';
}

static int ra_ident_char(int c) {
  return isalnum((unsigned char)c) || c == '_' || c == '.' || c == '$';
}

static int ra_is_ident(const char *text) {
  if (!ra_ident_start(*text)) {
    return 0;
  }
  while (ra_ident_char(*text)) {
    text++;
  }
  return *text == '\0';
}

static char *ra_trim(char *text) {
  char *end;
  while (*text == ' ' || *text == '\t' || *text == '\r') {
    text++;
  }
  end = text + strlen(text);
  while (end > text && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r')) {
    *--end = '\0';
  }
  return text;
}

static char *ra_blank_to(char *p, const char *stop) {
  while (*p && (stop ? strncmp(p, stop, strlen(stop)) != 0 : *p != '\n')) {
    if (*p != '\n') {
      *p = ' ';
    }
    p++;
  }
  if (stop && *p) {
    memset(p, ' ', strlen(stop));
    p += strlen(stop);
  }
  return p;
}

static char *ra_skip_char_literal(char *p) {
  p++;
  if (*p == '\\' && p[1]) {
    p++;
  }
  if (*p && *p != '\n') {
    p++;
  }
  return *p == '\'' ? p + 1 : p;
}

static void ra_strip_comments(char *text) {
  char *p = text;
  while (*p) {
    if (p[0] == '/' && p[1] == '*') {
      p = ra_blank_to(p, "*/");
    } else if (*p == '#' || *p == ';' || (p[0] == '/' && p[1] == '/')) {
      p = ra_blank_to(p, NULL);
    } else if (*p == '\'') {
      p = ra_skip_char_literal(p);
    } else {
      p++;
    }
  }
}

static int ra_digit(int c, int base) {
  int value = -1;
  if (c >= '0' && c <= '9') {
    value = c - '0';
  } else if (c >= 'a' && c <= 'f') {
    value = c - 'a' + 10;
  } else if (c >= 'A' && c <= 'F') {
    value = c - 'A' + 10;
  }
  return value < base ? value : -1;
}

static int ra_char_value(const char *p, uint64_t *out) {
  static const char escapes[][2] = {{'n', '\n'}, {'t', '\t'}, {'r', '\r'},
                                    {'0', '\0'}, {'\\', '\\'}, {'\'', '\''}};
  size_t i;
  if (p[0] != '\\') {
    *out = (unsigned char)p[0];
    return p[0] && p[1] == '\'' && p[2] == '\0';
  }
  for (i = 0; i < sizeof(escapes) / sizeof(escapes[0]); i++) {
    if (p[1] == escapes[i][0]) {
      *out = (unsigned char)escapes[i][1];
      return p[2] == '\'' && p[3] == '\0';
    }
  }
  return 0;
}

static int ra_magnitude(const char *p, uint64_t *out) {
  int base = 10;
  uint64_t value = 0;
  if (*p == '\'') {
    return ra_char_value(p + 1, out);
  }
  if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
    base = 16;
    p += 2;
  } else if (p[0] == '0' && (p[1] == 'b' || p[1] == 'B')) {
    base = 2;
    p += 2;
  }
  if (!*p) {
    return 0;
  }
  for (; *p; p++) {
    int d = ra_digit(*p, base);
    if (d < 0 || value > (UINT64_MAX - (uint64_t)d) / (uint64_t)base) {
      return 0;
    }
    value = value * (uint64_t)base + (uint64_t)d;
  }
  *out = value;
  return 1;
}

static int ra_parse_number(const char *text, int64_t *out) {
  const uint64_t top = (uint64_t)1 << 63;
  int negative = text[0] == '-';
  uint64_t value;
  if (text[0] == '-' || text[0] == '+') {
    text++;
  }
  if (!ra_magnitude(text, &value)) {
    return 0;
  }
  if (negative) {
    if (value > top) {
      return 0;
    }
    *out = value == 0 ? 0 : -(int64_t)(value - 1) - 1;
    return 1;
  }
  *out = value >= top ? -(int64_t)(~value) - 1 : (int64_t)value;
  return 1;
}

static int ra_find_label(const RaState *s, const char *name) {
  size_t i;
  for (i = 0; i < s->label_count; i++) {
    if (strcmp(s->labels[i].name, name) == 0) {
      return s->labels[i].label;
    }
  }
  return -1;
}

static int ra_add_label(RaState *s, const char *name) {
  RaLabel *slot;
  if (strlen(name) >= RA_NAME_MAX) {
    return ra_error(s, "the label `%.32s...` is too long", name);
  }
  if (ra_find_label(s, name) >= 0) {
    return ra_error(s, "the label `%s` is defined twice", name);
  }
  if (s->label_count == s->label_cap) {
    size_t cap = s->label_cap ? s->label_cap * 2 : 8;
    RaLabel *grown = realloc(s->labels, cap * sizeof(*grown));
    if (!grown) {
      return ra_error(s, "out of memory recording labels");
    }
    s->labels = grown;
    s->label_cap = cap;
  }
  slot = &s->labels[s->label_count];
  slot->name = malloc(strlen(name) + 1);
  slot->label = riscv_new_label(s->e);
  if (!slot->name || slot->label < 0) {
    free(slot->name);
    return ra_error(s, "out of memory recording labels");
  }
  strcpy(slot->name, name);
  s->label_count++;
  return 1;
}

static int ra_e(const RaState *s) {
  return (riscv_emit_extensions(s->e) & RISCV_EXT_E) != 0;
}

static int ra_temp(const RaState *s) {
  return ra_e(s) ? RISCV_T1 : RISCV_T6;
}

static int ra_reg(RaState *s, const char *text, int *out) {
  *out = riscv_reg_from_name(text);
  if (*out < 0) {
    return ra_error(s, "`%s` is not a register", text);
  }
  if (*out >= RISCV_E_REG_COUNT && ra_e(s)) {
    return ra_error(s, "`%s` is x%d, which RV32E does not have: an asm block "
                       "for an E target may name only x0 to x15",
                    text, *out);
  }
  return 1;
}

static int ra_freg(RaState *s, const char *text, int *out) {
  *out = riscv_freg_from_name(text);
  if (*out < 0) {
    return ra_error(s, "`%s` is not a floating-point register", text);
  }
  return 1;
}

static int ra_rm(RaState *s, const char *text, int *out) {
  *out = riscv_rm_from_name(text);
  if (*out < 0) {
    return ra_error(s, "`%s` is not a rounding mode; write rne, rtz, rdn, "
                       "rup, rmm or dyn",
                    text);
  }
  return 1;
}

static int ra_imm(RaState *s, const char *text, int64_t *out) {
  if (!ra_parse_number(text, out)) {
    return ra_error(s, "`%s` is not a constant", text);
  }
  return 1;
}

static int ra_csr(RaState *s, const char *text, int *out) {
  int64_t number;
  *out = riscv_csr_from_name(text);
  if (*out >= 0) {
    return 1;
  }
  if (ra_parse_number(text, &number) && number >= 0 && number <= 4095) {
    *out = (int)number;
    return 1;
  }
  return ra_error(s, "`%s` is not a control and status register", text);
}

static int ra_binding(RaState *s, char *text, RiscvAsmRef *out) {
  size_t length = strlen(text);
  char *name;
  if (length < 2 || text[length - 1] != '}') {
    return ra_error(s, "`%s` is not a binding; write `{name}`", text);
  }
  text[length - 1] = '\0';
  name = ra_trim(text + 1);
  if (!ra_is_ident(name)) {
    return ra_error(s, "`{%s}` does not name a variable", name);
  }
  memset(out, 0, sizeof(*out));
  out->label = -1;
  if (!s->env->resolve(s->env->context, name, 1, out, s->error,
                       s->capacity)) {
    return ra_error(s, "`{%s}` names nothing in scope", name);
  }
  if (out->kind != RISCV_ASM_REF_FRAME && out->kind != RISCV_ASM_REF_SYMBOL) {
    return ra_error(s, "`{%s}` is not a variable", name);
  }
  return 1;
}

static int ra_mem(RaState *s, char *text, RaMem *out) {
  char *open = strchr(text, '(');
  char *close;
  char *offset;
  memset(out, 0, sizeof(*out));
  if (text[0] == '{') {
    out->is_binding = 1;
    return ra_binding(s, text, &out->ref);
  }
  close = open ? strchr(open, ')') : NULL;
  if (!open || !close || ra_trim(close + 1)[0] != '\0') {
    return ra_error(s, "`%s` is not a memory operand; write offset(register)",
                    text);
  }
  *open = '\0';
  *close = '\0';
  offset = ra_trim(text);
  if (offset[0] && !ra_imm(s, offset, &out->offset)) {
    return 0;
  }
  return ra_reg(s, ra_trim(open + 1), &out->base);
}

static int ra_target(RaState *s, const char *text, RiscvAsmRef *out) {
  memset(out, 0, sizeof(*out));
  out->label = ra_find_label(s, text);
  if (out->label >= 0) {
    out->kind = RISCV_ASM_REF_LABEL;
    return 1;
  }
  if (!ra_is_ident(text)) {
    return ra_error(s, "`%s` is not a label or a symbol", text);
  }
  if (!s->env->resolve(s->env->context, text, 0, out, s->error,
                       s->capacity)) {
    return ra_error(s,
                    "undefined label `%s`: it is not a label in this block, "
                    "a function or a global",
                    text);
  }
  return 1;
}

static int ra_address(RaState *s, char *text, RaOperand *op) {
  if (text[0] == '{') {
    return ra_mem(s, text, &op->mem);
  }
  return ra_target(s, text, &op->target);
}

static int ra_operand(RaState *s, char kind, RaOperand *op) {
  switch (kind) {
  case 'r':
    return ra_reg(s, op->text, &op->reg);
  case 'F':
    return ra_freg(s, op->text, &op->reg);
  case 'o':
    return ra_rm(s, op->text, &op->csr);
  case 'i':
    return ra_imm(s, op->text, &op->imm);
  case 'c':
    return ra_csr(s, op->text, &op->csr);
  case 'm':
    return ra_mem(s, op->text, &op->mem);
  case 't':
    return ra_target(s, op->text, &op->target);
  case 'a':
    return ra_address(s, op->text, op);
  default:
    return 1;
  }
}

static int ra_field(int code, const RaOperand *ops) {
  if (code >= 0) {
    return ops[code].reg;
  }
  return code == RA_RA ? RISCV_RA : RISCV_ZERO;
}

static void ra_bounds(const RaState *s, RiscvOp op, int64_t *lo,
                      int64_t *hi) {
  const RiscvOpInfo *info = riscv_op_info(op);
  *lo = -2048;
  *hi = 2047;
  if (info->format == RISCV_FMT_SHIFT) {
    *lo = 0;
    *hi = op == RISCV_OP_SLLI_UW ? 63 : info->rv64_only ? 31 : s->e->xlen - 1;
  } else if (info->format == RISCV_FMT_U) {
    *lo = 0;
    *hi = 0xFFFFF;
  } else if (info->format == RISCV_FMT_CSR_IMM) {
    *lo = 0;
    *hi = 31;
  }
}

static int ra_check_imm(RaState *s, RiscvOp op, int64_t value,
                        const char *what) {
  int64_t lo;
  int64_t hi;
  ra_bounds(s, op, &lo, &hi);
  if (value < lo || value > hi) {
    return ra_error(s, "%s %lld is out of range for `%s` (%lld to %lld)",
                    what, (long long)value, s->mnemonic, (long long)lo,
                    (long long)hi);
  }
  return 1;
}

static int ra_table_jump(RaState *s, const RaForm *f, RaOperand *ops,
                         int count) {
  RiscvInst inst;
  int jalt = f->op == RISCV_OP_CM_JALT;
  (void)count;
  if (ops[0].imm < (jalt ? 32 : 0) || ops[0].imm > (jalt ? 255 : 31)) {
    return ra_error(s, "index %lld is out of range for `%s` (%d to %d)",
                    (long long)ops[0].imm, s->mnemonic, jalt ? 32 : 0,
                    jalt ? 255 : 31);
  }
  memset(&inst, 0, sizeof(inst));
  inst.op = f->op;
  inst.imm = ops[0].imm;
  return ra_ok(s, riscv_emit(s->e, &inst));
}

static int ra_alias(RaState *s, const RaForm *f, RaOperand *ops, int count) {
  RiscvInst inst;
  (void)count;
  memset(&inst, 0, sizeof(inst));
  inst.op = f->op;
  inst.rd = ra_field(f->rd, ops);
  inst.rs1 = ra_field(f->rs1, ops);
  inst.rs2 = ra_field(f->rs2, ops);
  inst.csr = f->csr >= 0 ? ops[f->csr].csr : 0;
  inst.imm = f->imm >= 0 ? ops[f->imm].imm : f->value;
  if (f->imm >= 0 && !ra_check_imm(s, f->op, inst.imm, "immediate")) {
    return 0;
  }
  return ra_ok(s, riscv_emit(s->e, &inst));
}

static int ra_mem_binding(RaState *s, RiscvOp op, int reg, int store,
                          const RiscvAsmRef *ref) {
  if (store && reg == ra_temp(s) &&
      (ref->kind == RISCV_ASM_REF_SYMBOL || !ra_fits12(ref->offset))) {
    return ra_error(s, "`%s` cannot store %s there: %s is the assembler's "
                       "temporary for that address",
                    s->mnemonic, ra_e(s) ? "t1" : "t6", ra_e(s) ? "t1" : "t6");
  }
  if (ref->kind == RISCV_ASM_REF_FRAME) {
    return ra_ok(s, store ? riscv_emit_store(s->e, op, reg, RISCV_S0,
                                             ref->offset)
                          : riscv_emit_load(s->e, op, reg, RISCV_S0,
                                            ref->offset));
  }
  return ra_ok(s, store ? riscv_emit_symbol_store(s->e, op, reg, ra_temp(s),
                                                  ref->symbol, 0)
                        : riscv_emit_symbol_load(s->e, op, reg, ref->symbol,
                                                 0));
}

static int ra_memory(RaState *s, const RaForm *f, RaOperand *ops, int count) {
  RiscvFormat format = riscv_op_info(f->op)->format;
  int store = format == RISCV_FMT_S || format == RISCV_FMT_FSTORE;
  const RaMem *mem = &ops[1].mem;
  (void)count;
  if (mem->is_binding && riscv_op_is_float(f->op)) {
    return ra_error(s, "`%s` takes offset(register), not a binding",
                    s->mnemonic);
  }
  if (mem->is_binding) {
    return ra_mem_binding(s, f->op, ops[0].reg, store, &mem->ref);
  }
  if (!ra_check_imm(s, f->op, mem->offset, "offset")) {
    return 0;
  }
  return ra_ok(s, store ? riscv_emit_s(s->e, f->op, ops[0].reg, mem->base,
                                       mem->offset)
                        : riscv_emit_i(s->e, f->op, ops[0].reg, mem->base,
                                       mem->offset));
}

static int ra_jalr_mem(RaState *s, const RaForm *f, RaOperand *ops,
                       int count) {
  (void)count;
  if (ops[1].mem.is_binding) {
    return ra_error(s, "`jalr` jumps through a register, not a binding");
  }
  if (!ra_check_imm(s, f->op, ops[1].mem.offset, "offset")) {
    return 0;
  }
  return ra_ok(s, riscv_emit_i(s->e, RISCV_OP_JALR, ops[0].reg,
                               ops[1].mem.base, ops[1].mem.offset));
}

static int ra_cbo(RaState *s, const RaForm *f, RaOperand *ops, int count) {
  RiscvInst inst;
  const RaMem *mem = &ops[count - 1].mem;
  if (mem->is_binding || mem->offset != 0) {
    return ra_error(s, "`%s` takes its address as (register), with no offset",
                    s->mnemonic);
  }
  memset(&inst, 0, sizeof(inst));
  inst.op = f->op;
  inst.rs1 = mem->base;
  return ra_ok(s, riscv_emit(s->e, &inst));
}

static int ra_atomic(RaState *s, const RaForm *f, RaOperand *ops, int count) {
  RiscvInst inst;
  const RaMem *mem = &ops[count - 1].mem;
  if (mem->is_binding || mem->offset != 0) {
    return ra_error(s, "`%s` takes its address as (register), with no offset",
                    s->mnemonic);
  }
  memset(&inst, 0, sizeof(inst));
  inst.op = f->op;
  inst.rd = ops[0].reg;
  inst.rs1 = mem->base;
  inst.rs2 = count == 3 ? ops[1].reg : RISCV_ZERO;
  inst.imm = s->ordering;
  return ra_ok(s, riscv_emit(s->e, &inst));
}

static RiscvOp ra_invert(RiscvOp op) {
  return (RiscvOp)(RISCV_OP_BEQ + ((op - RISCV_OP_BEQ) ^ 1));
}

static int ra_branch(RaState *s, const RaForm *f, RaOperand *ops, int count) {
  int rs1 = ra_field(f->rs1, ops);
  int rs2 = ra_field(f->rs2, ops);
  const RiscvAsmRef *t = &ops[f->imm].target;
  int skip;
  (void)count;
  if (t->kind == RISCV_ASM_REF_LABEL) {
    return ra_ok(s, riscv_emit_branch(s->e, f->op, rs1, rs2, t->label));
  }
  skip = riscv_new_label(s->e);
  return ra_ok(s, skip >= 0 &&
                      riscv_emit_branch(s->e, ra_invert(f->op), rs1, rs2,
                                        skip) &&
                      riscv_emit_symbol_jump(s->e, RISCV_ZERO, ra_temp(s),
                                             t->symbol) &&
                      riscv_bind_label(s->e, skip));
}

static int ra_jump(RaState *s, const RaForm *f, RaOperand *ops, int count) {
  int link = ra_field(f->rd, ops);
  const RiscvAsmRef *t = &ops[f->imm].target;
  (void)count;
  if (link != RISCV_RA && link != RISCV_ZERO) {
    return ra_error(s, "`%s` can link only through ra or zero here",
                    s->mnemonic);
  }
  if (t->kind == RISCV_ASM_REF_LABEL) {
    return ra_ok(s, link == RISCV_RA ? riscv_emit_call(s->e, t->label)
                                     : riscv_emit_jump(s->e, t->label));
  }
  return ra_ok(s, link == RISCV_RA
                      ? riscv_emit_symbol_call(s->e, t->symbol)
                      : riscv_emit_symbol_jump(s->e, RISCV_ZERO, ra_temp(s),
                                               t->symbol));
}

static int ra_li(RaState *s, const RaForm *f, RaOperand *ops, int count) {
  int64_t value = ops[1].imm;
  (void)f;
  (void)count;
  if (s->e->xlen == 32 && (value < -2147483648LL || value > 4294967295LL)) {
    return ra_error(s, "`li` constant %lld does not fit in 32 bits",
                    (long long)value);
  }
  return ra_ok(s, riscv_emit_load_imm(s->e, ops[0].reg, value));
}

static int ra_la(RaState *s, const RaForm *f, RaOperand *ops, int count) {
  int rd = ops[0].reg;
  const RiscvAsmRef *ref =
      ops[1].mem.is_binding ? &ops[1].mem.ref : &ops[1].target;
  (void)f;
  (void)count;
  if (ref->kind == RISCV_ASM_REF_FRAME) {
    return ra_ok(s, riscv_emit_add_imm(s->e, rd, RISCV_S0, ref->offset));
  }
  if (ref->kind == RISCV_ASM_REF_LABEL) {
    return ra_ok(s, riscv_emit_label_address(s->e, rd, ref->label));
  }
  return ra_ok(s, riscv_emit_symbol_address(s->e, rd, ref->symbol,
                                            ref->offset));
}

static int ra_data_symbol(RaState *s, const char *text, int size) {
  RiscvAsmRef ref;
  if (ra_find_label(s, text) >= 0) {
    return ra_error(s, "`%s` is a label of this block; a data word takes a "
                       "constant or the name of a function or global",
                    text);
  }
  if (size == 4 && s->e->xlen != 32) {
    return ra_error(s, "`.word %s`: an address on RV64 is 64 bits; write "
                       "`.dword %s`",
                    text, text);
  }
  memset(&ref, 0, sizeof(ref));
  ref.label = -1;
  if (!s->env->resolve(s->env->context, text, 0, &ref, s->error,
                       s->capacity)) {
    return ra_error(s, "`%s` is not a constant, a function or a global",
                    text);
  }
  if ((ref.kind != RISCV_ASM_REF_SYMBOL && ref.kind != RISCV_ASM_REF_LABEL) ||
      !ref.symbol) {
    return ra_error(s, "`%s` has no address a data word can hold", text);
  }
  return ra_ok(s, riscv_emit_symbol_word(s->e, ref.symbol, ref.offset,
                                         (size_t)size));
}

static int ra_data(RaState *s, const RaForm *f, RaOperand *ops, int count) {
  unsigned char bytes[RA_MAX_OPERANDS * 8];
  int size = (int)f->value;
  int i;
  int b;
  int held = 0;
  if (size == 8 && s->e->xlen != 64) {
    return ra_error(s, "`.dword` is RV64 only; riscv32 has no 64-bit word");
  }
  for (i = 0; i < count; i++) {
    int64_t value;
    if (!ra_parse_number(ops[i].text, &value) && ra_is_ident(ops[i].text)) {
      if (held && !riscv_emit_data(s->e, bytes, (size_t)(held * size))) {
        return ra_ok(s, 0);
      }
      if (!ra_data_symbol(s, ops[i].text, size)) {
        return 0;
      }
      held = 0;
      continue;
    }
    if (!ra_imm(s, ops[i].text, &value)) {
      return 0;
    }
    if (size == 4 && (value < -2147483648LL || value > 4294967295LL)) {
      return ra_error(s, "`.word` value %lld does not fit in 32 bits",
                      (long long)value);
    }
    for (b = 0; b < size; b++) {
      bytes[held * size + b] =
          (unsigned char)(((uint64_t)value >> (8 * b)) & 0xFFu);
    }
    held++;
  }
  return ra_ok(s, (held == 0 && count > 0) ||
                      riscv_emit_data(s->e, bytes, (size_t)(held * size)));
}

static int ra_float(RaState *s, const RaForm *f, RaOperand *ops, int count) {
  RiscvInst inst;
  memset(&inst, 0, sizeof(inst));
  inst.op = f->op;
  inst.rd = ops[0].reg;
  inst.rs1 = ops[1].reg;
  inst.rs2 = f->rs2 >= 0 ? ops[f->rs2].reg : 0;
  inst.csr = f->csr >= 0 && f->csr < count ? ops[f->csr].csr
             : f->op == RISCV_OP_FCVT_S_H || f->op == RISCV_OP_FCVT_D_H ||
                     f->op == RISCV_OP_FCVT_D_W ||
                     f->op == RISCV_OP_FCVT_D_WU || f->op == RISCV_OP_FCVT_D_S
                 ? RISCV_RM_RNE
                 : RISCV_RM_DYN;
  inst.imm = f->imm >= 0 ? ops[f->imm].reg : 0;
  return ra_ok(s, riscv_emit(s->e, &inst));
}

static RiscvInst ra_inst(const RaForm *f, RaOperand *ops) {
  RiscvInst inst;
  memset(&inst, 0, sizeof(inst));
  inst.op = f->op;
  inst.rd = ra_field(f->rd, ops);
  inst.rs1 = ra_field(f->rs1, ops);
  inst.rs2 = ra_field(f->rs2, ops);
  inst.imm = f->imm >= 0 ? ops[f->imm].imm : f->value;
  return inst;
}

static int ra_c_alias(RaState *s, const RaForm *f, RaOperand *ops,
                      int count) {
  RiscvInst inst = ra_inst(f, ops);
  (void)count;
  return ra_ok(s, riscv_emit_compressed(s->e, f->name, &inst));
}

static int ra_c_memory(RaState *s, const RaForm *f, RaOperand *ops,
                       int count) {
  RiscvInst inst;
  int store = riscv_op_info(f->op)->format == RISCV_FMT_S;
  (void)count;
  if (ops[1].mem.is_binding) {
    return ra_error(s, "`%s` takes offset(register), not a binding",
                    s->mnemonic);
  }
  memset(&inst, 0, sizeof(inst));
  inst.op = f->op;
  inst.rs1 = ops[1].mem.base;
  inst.imm = ops[1].mem.offset;
  if (store) {
    inst.rs2 = ops[0].reg;
  } else {
    inst.rd = ops[0].reg;
  }
  return ra_ok(s, riscv_emit_compressed(s->e, f->name, &inst));
}

static int ra_c_target(RaState *s, const RaForm *f, RaOperand *ops,
                       int count) {
  const RiscvAsmRef *t = &ops[f->imm].target;
  (void)count;
  if (t->kind != RISCV_ASM_REF_LABEL) {
    return ra_error(s, "`%s` reaches only a label in this block", s->mnemonic);
  }
  if (f->op == RISCV_OP_JAL) {
    return ra_ok(s, riscv_emit_short_jump(s->e, ra_field(f->rd, ops),
                                          t->label));
  }
  return ra_ok(s, riscv_emit_short_branch(s->e, f->op, ops[0].reg, t->label));
}

static int ra_option_rvc(RaState *s, int on) {
  RiscvExtSet extensions = riscv_emit_extensions(s->e);
  if (on && !(s->base_extensions & RISCV_EXT_C)) {
    return ra_error(s, "`.option rvc`: the image's ISA has no C extension");
  }
  riscv_emit_set_extensions(s->e, on ? extensions | RISCV_EXT_C
                                     : extensions & ~(RiscvExtSet)RISCV_EXT_C);
  return 1;
}

static int ra_option(RaState *s, const RaForm *f, RaOperand *ops, int count) {
  const char *what = count == 1 ? ops[0].text : "";
  (void)f;
  if (strcmp(what, "rvc") == 0 || strcmp(what, "norvc") == 0) {
    return ra_option_rvc(s, what[0] == 'r');
  }
  if (strcmp(what, "relax") == 0 || strcmp(what, "norelax") == 0) {
    return 1;
  }
  if (strcmp(what, "push") == 0) {
    if (s->depth == RA_OPTION_DEPTH) {
      return ra_error(s, "`.option push` nests more than %d deep",
                      RA_OPTION_DEPTH);
    }
    s->saved[s->depth++] = riscv_emit_extensions(s->e);
    return 1;
  }
  if (strcmp(what, "pop") == 0) {
    if (s->depth == 0) {
      return ra_error(s, "`.option pop` without an `.option push`");
    }
    riscv_emit_set_extensions(s->e, s->saved[--s->depth]);
    return 1;
  }
  return ra_error(s, "`.option %s`: this assembler knows rvc, norvc, relax, "
                     "norelax, push and pop",
                  what);
}

static int ra_rlist_last(const char *text) {
  int last;
  if (strcmp(text, "ra") == 0) {
    return 4;
  }
  if (strncmp(text, "ra,", 3) != 0) {
    return -1;
  }
  text += 3;
  while (*text == ' ') {
    text++;
  }
  if (strcmp(text, "s0") == 0) {
    return 5;
  }
  if (strncmp(text, "s0-s", 4) != 0 || !text[4]) {
    return -1;
  }
  last = riscv_reg_from_name(text + 3);
  if (last == RISCV_S1) {
    return 6;
  }
  if (last >= RISCV_S2 && last <= RISCV_S9) {
    return last - RISCV_S2 + 7;
  }
  return last == RISCV_S11 ? 15 : -1;
}

static int ra_stack(RaState *s, const RaForm *f, RaOperand *ops, int count) {
  char list[64];
  const char *close;
  const char *text = ops[0].text;
  RiscvInst inst;
  size_t length;
  (void)count;
  close = strchr(text, '}');
  memset(&inst, 0, sizeof(inst));
  inst.op = f->op;
  length = close ? (size_t)(close - text - 1) : 0;
  if (text[0] != '{' || !close || length >= sizeof(list)) {
    return ra_error(s, "`%s` takes a register list and a stack adjustment, "
                       "e.g. {ra, s0-s1}, -16",
                    s->mnemonic);
  }
  memcpy(list, text + 1, length);
  list[length] = '\0';
  inst.rd = ra_rlist_last(ra_trim(list));
  close = ra_trim((char *)close + 1);
  if (inst.rd < 0 || close[0] != ',' ||
      !ra_parse_number(ra_trim((char *)close + 1), &inst.imm)) {
    return ra_error(s, "`%s`: the list is {ra}, {ra, s0} or {ra, s0-sN} "
                       "(N 1 to 9, or 11), then a comma and the stack "
                       "adjustment",
                    s->mnemonic);
  }
  return ra_ok(s, riscv_emit(s->e, &inst));
}

static int ra_balign(RaState *s, const RaForm *f, RaOperand *ops, int count) {
  int64_t alignment;
  (void)f;
  if (count != 1) {
    return ra_error(s, "`.balign` takes one operand, the alignment; padding "
                       "is always nops");
  }
  if (!ra_parse_number(ops[0].text, &alignment) || alignment < 1 ||
      alignment > 4096 || (alignment & (alignment - 1)) != 0) {
    return ra_error(s,
                    "`.balign %s`: the alignment is a power of two from 1 "
                    "to 4096",
                    ops[0].text);
  }
  if (alignment < 4) {
    return 1;
  }
  return ra_ok(s, riscv_emit_align(s->e, (size_t)alignment));
}

#define RA_FORM(n, p, h, o, d, s1, s2, c, i, v)                             \
  { n, p, h, RISCV_OP_##o, d, s1, s2, c, i, v }

static const RaForm RA_PSEUDO[] = {
    RA_FORM("nop", "", ra_alias, ADDI, RA_X0, RA_X0, RA_NA, RA_NA, RA_FIX, 0),
    RA_FORM("mv", "rr", ra_alias, ADDI, 0, 1, RA_NA, RA_NA, RA_FIX, 0),
    RA_FORM("not", "rr", ra_alias, XORI, 0, 1, RA_NA, RA_NA, RA_FIX, -1),
    RA_FORM("neg", "rr", ra_alias, SUB, 0, RA_X0, 1, RA_NA, RA_FIX, 0),
    RA_FORM("negw", "rr", ra_alias, SUBW, 0, RA_X0, 1, RA_NA, RA_FIX, 0),
    RA_FORM("sext.w", "rr", ra_alias, ADDIW, 0, 1, RA_NA, RA_NA, RA_FIX, 0),
    RA_FORM("seqz", "rr", ra_alias, SLTIU, 0, 1, RA_NA, RA_NA, RA_FIX, 1),
    RA_FORM("snez", "rr", ra_alias, SLTU, 0, RA_X0, 1, RA_NA, RA_FIX, 0),
    RA_FORM("sltz", "rr", ra_alias, SLT, 0, 1, RA_X0, RA_NA, RA_FIX, 0),
    RA_FORM("sgtz", "rr", ra_alias, SLT, 0, RA_X0, 1, RA_NA, RA_FIX, 0),
    RA_FORM("jr", "r", ra_alias, JALR, RA_X0, 0, RA_NA, RA_NA, RA_FIX, 0),
    RA_FORM("ret", "", ra_alias, JALR, RA_X0, RA_RA, RA_NA, RA_NA, RA_FIX, 0),
    RA_FORM("jalr", "r", ra_alias, JALR, RA_RA, 0, RA_NA, RA_NA, RA_FIX, 0),
    RA_FORM("jalr", "rr", ra_alias, JALR, 0, 1, RA_NA, RA_NA, RA_FIX, 0),
    RA_FORM("jalr", "rri", ra_alias, JALR, 0, 1, RA_NA, RA_NA, 2, 0),
    RA_FORM("jalr", "rm", ra_jalr_mem, JALR, 0, RA_NA, RA_NA, RA_NA, 1, 0),
    RA_FORM("csrr", "rc", ra_alias, CSRRS, 0, RA_X0, RA_NA, 1, RA_FIX, 0),
    RA_FORM("csrw", "cr", ra_alias, CSRRW, RA_X0, 1, RA_NA, 0, RA_FIX, 0),
    RA_FORM("csrs", "cr", ra_alias, CSRRS, RA_X0, 1, RA_NA, 0, RA_FIX, 0),
    RA_FORM("csrc", "cr", ra_alias, CSRRC, RA_X0, 1, RA_NA, 0, RA_FIX, 0),
    RA_FORM("csrwi", "ci", ra_alias, CSRRWI, RA_X0, RA_NA, RA_NA, 0, 1, 0),
    RA_FORM("csrsi", "ci", ra_alias, CSRRSI, RA_X0, RA_NA, RA_NA, 0, 1, 0),
    RA_FORM("csrci", "ci", ra_alias, CSRRCI, RA_X0, RA_NA, RA_NA, 0, 1, 0),
    RA_FORM("li", "ri", ra_li, ADDI, 0, RA_NA, RA_NA, RA_NA, RA_FIX, 0),
    RA_FORM("la", "ra", ra_la, AUIPC, 0, RA_NA, RA_NA, RA_NA, RA_FIX, 0),
    RA_FORM("j", "t", ra_jump, JAL, RA_X0, RA_NA, RA_NA, RA_NA, 0, 0),
    RA_FORM("tail", "t", ra_jump, JAL, RA_X0, RA_NA, RA_NA, RA_NA, 0, 0),
    RA_FORM("call", "t", ra_jump, JAL, RA_RA, RA_NA, RA_NA, RA_NA, 0, 0),
    RA_FORM("jal", "t", ra_jump, JAL, RA_RA, RA_NA, RA_NA, RA_NA, 0, 0),
    RA_FORM("jal", "rt", ra_jump, JAL, 0, RA_NA, RA_NA, RA_NA, 1, 0),
    RA_FORM("beqz", "rt", ra_branch, BEQ, RA_NA, 0, RA_X0, RA_NA, 1, 0),
    RA_FORM("bnez", "rt", ra_branch, BNE, RA_NA, 0, RA_X0, RA_NA, 1, 0),
    RA_FORM("bltz", "rt", ra_branch, BLT, RA_NA, 0, RA_X0, RA_NA, 1, 0),
    RA_FORM("bgez", "rt", ra_branch, BGE, RA_NA, 0, RA_X0, RA_NA, 1, 0),
    RA_FORM("blez", "rt", ra_branch, BGE, RA_NA, RA_X0, 0, RA_NA, 1, 0),
    RA_FORM("bgtz", "rt", ra_branch, BLT, RA_NA, RA_X0, 0, RA_NA, 1, 0),
    RA_FORM("bgt", "rrt", ra_branch, BLT, RA_NA, 1, 0, RA_NA, 2, 0),
    RA_FORM("ble", "rrt", ra_branch, BGE, RA_NA, 1, 0, RA_NA, 2, 0),
    RA_FORM("bgtu", "rrt", ra_branch, BLTU, RA_NA, 1, 0, RA_NA, 2, 0),
    RA_FORM("bleu", "rrt", ra_branch, BGEU, RA_NA, 1, 0, RA_NA, 2, 0),
    RA_FORM(".word", "*", ra_data, INVALID, RA_NA, RA_NA, RA_NA, RA_NA,
            RA_FIX, 4),
    RA_FORM(".dword", "*", ra_data, INVALID, RA_NA, RA_NA, RA_NA, RA_NA,
            RA_FIX, 8),
    RA_FORM(".balign", "*", ra_balign, INVALID, RA_NA, RA_NA, RA_NA, RA_NA,
            RA_FIX, 0),
    RA_FORM(".option", "*", ra_option, INVALID, RA_NA, RA_NA, RA_NA, RA_NA,
            RA_FIX, 0),
    RA_FORM("c.nop", "", ra_c_alias, ADDI, RA_X0, RA_X0, RA_NA, RA_NA, RA_FIX,
            0),
    RA_FORM("c.ebreak", "", ra_c_alias, EBREAK, RA_NA, RA_NA, RA_NA, RA_NA,
            RA_FIX, 0),
    RA_FORM("c.addi", "ri", ra_c_alias, ADDI, 0, 0, RA_NA, RA_NA, 1, 0),
    RA_FORM("c.addiw", "ri", ra_c_alias, ADDIW, 0, 0, RA_NA, RA_NA, 1, 0),
    RA_FORM("c.addi16sp", "ri", ra_c_alias, ADDI, 0, 0, RA_NA, RA_NA, 1, 0),
    RA_FORM("c.addi4spn", "rri", ra_c_alias, ADDI, 0, 1, RA_NA, RA_NA, 2, 0),
    RA_FORM("c.li", "ri", ra_c_alias, ADDI, 0, RA_X0, RA_NA, RA_NA, 1, 0),
    RA_FORM("c.lui", "ri", ra_c_alias, LUI, 0, RA_NA, RA_NA, RA_NA, 1, 0),
    RA_FORM("c.slli", "ri", ra_c_alias, SLLI, 0, 0, RA_NA, RA_NA, 1, 0),
    RA_FORM("c.srli", "ri", ra_c_alias, SRLI, 0, 0, RA_NA, RA_NA, 1, 0),
    RA_FORM("c.srai", "ri", ra_c_alias, SRAI, 0, 0, RA_NA, RA_NA, 1, 0),
    RA_FORM("c.andi", "ri", ra_c_alias, ANDI, 0, 0, RA_NA, RA_NA, 1, 0),
    RA_FORM("c.mv", "rr", ra_c_alias, ADD, 0, RA_X0, 1, RA_NA, RA_FIX, 0),
    RA_FORM("c.add", "rr", ra_c_alias, ADD, 0, 0, 1, RA_NA, RA_FIX, 0),
    RA_FORM("c.sub", "rr", ra_c_alias, SUB, 0, 0, 1, RA_NA, RA_FIX, 0),
    RA_FORM("c.xor", "rr", ra_c_alias, XOR, 0, 0, 1, RA_NA, RA_FIX, 0),
    RA_FORM("c.or", "rr", ra_c_alias, OR, 0, 0, 1, RA_NA, RA_FIX, 0),
    RA_FORM("c.and", "rr", ra_c_alias, AND, 0, 0, 1, RA_NA, RA_FIX, 0),
    RA_FORM("c.subw", "rr", ra_c_alias, SUBW, 0, 0, 1, RA_NA, RA_FIX, 0),
    RA_FORM("c.addw", "rr", ra_c_alias, ADDW, 0, 0, 1, RA_NA, RA_FIX, 0),
    RA_FORM("c.jr", "r", ra_c_alias, JALR, RA_X0, 0, RA_NA, RA_NA, RA_FIX, 0),
    RA_FORM("c.jalr", "r", ra_c_alias, JALR, RA_RA, 0, RA_NA, RA_NA, RA_FIX,
            0),
    RA_FORM("c.lw", "rm", ra_c_memory, LW, RA_NA, RA_NA, RA_NA, RA_NA, RA_FIX,
            0),
    RA_FORM("c.ld", "rm", ra_c_memory, LD, RA_NA, RA_NA, RA_NA, RA_NA, RA_FIX,
            0),
    RA_FORM("c.sw", "rm", ra_c_memory, SW, RA_NA, RA_NA, RA_NA, RA_NA, RA_FIX,
            0),
    RA_FORM("c.sd", "rm", ra_c_memory, SD, RA_NA, RA_NA, RA_NA, RA_NA, RA_FIX,
            0),
    RA_FORM("c.lwsp", "rm", ra_c_memory, LW, RA_NA, RA_NA, RA_NA, RA_NA,
            RA_FIX, 0),
    RA_FORM("c.ldsp", "rm", ra_c_memory, LD, RA_NA, RA_NA, RA_NA, RA_NA,
            RA_FIX, 0),
    RA_FORM("c.swsp", "rm", ra_c_memory, SW, RA_NA, RA_NA, RA_NA, RA_NA,
            RA_FIX, 0),
    RA_FORM("c.sdsp", "rm", ra_c_memory, SD, RA_NA, RA_NA, RA_NA, RA_NA,
            RA_FIX, 0),
    RA_FORM("c.j", "t", ra_c_target, JAL, RA_X0, RA_NA, RA_NA, RA_NA, 0, 0),
    RA_FORM("c.jal", "t", ra_c_target, JAL, RA_RA, RA_NA, RA_NA, RA_NA, 0, 0),
    RA_FORM("c.beqz", "rt", ra_c_target, BEQ, RA_NA, 0, RA_X0, RA_NA, 1, 0),
    RA_FORM("c.bnez", "rt", ra_c_target, BNE, RA_NA, 0, RA_X0, RA_NA, 1, 0),
    RA_FORM("c.lbu", "rm", ra_c_memory, LBU, RA_NA, RA_NA, RA_NA, RA_NA,
            RA_FIX, 0),
    RA_FORM("c.lhu", "rm", ra_c_memory, LHU, RA_NA, RA_NA, RA_NA, RA_NA,
            RA_FIX, 0),
    RA_FORM("c.lh", "rm", ra_c_memory, LH, RA_NA, RA_NA, RA_NA, RA_NA, RA_FIX,
            0),
    RA_FORM("c.sb", "rm", ra_c_memory, SB, RA_NA, RA_NA, RA_NA, RA_NA, RA_FIX,
            0),
    RA_FORM("c.sh", "rm", ra_c_memory, SH, RA_NA, RA_NA, RA_NA, RA_NA, RA_FIX,
            0),
    RA_FORM("c.zext.b", "r", ra_c_alias, ANDI, 0, 0, RA_NA, RA_NA, RA_FIX,
            255),
    RA_FORM("c.sext.b", "r", ra_c_alias, SEXT_B, 0, 0, RA_NA, RA_NA, RA_FIX,
            0),
    RA_FORM("c.zext.h", "r", ra_c_alias, ZEXT_H, 0, 0, RA_NA, RA_NA, RA_FIX,
            0),
    RA_FORM("c.sext.h", "r", ra_c_alias, SEXT_H, 0, 0, RA_NA, RA_NA, RA_FIX,
            0),
    RA_FORM("c.zext.w", "r", ra_c_alias, ADD_UW, 0, 0, RA_X0, RA_NA, RA_FIX,
            0),
    RA_FORM("c.not", "r", ra_c_alias, XORI, 0, 0, RA_NA, RA_NA, RA_FIX, -1),
    RA_FORM("c.mul", "rr", ra_c_alias, MUL, 0, 0, 1, RA_NA, RA_FIX, 0),
    RA_FORM("zext.b", "rr", ra_alias, ANDI, 0, 1, RA_NA, RA_NA, RA_FIX, 255),
    RA_FORM("zext.w", "rr", ra_alias, ADD_UW, 0, 1, RA_X0, RA_NA, RA_FIX, 0),
};

static const RaForm RA_FORMATS[] = {
    [RISCV_FMT_R] = RA_FORM(NULL, "rrr", ra_alias, INVALID, 0, 1, 2, RA_NA,
                            RA_FIX, 0),
    [RISCV_FMT_I] = RA_FORM(NULL, "rri", ra_alias, INVALID, 0, 1, RA_NA,
                            RA_NA, 2, 0),
    [RISCV_FMT_SHIFT] = RA_FORM(NULL, "rri", ra_alias, INVALID, 0, 1, RA_NA,
                                RA_NA, 2, 0),
    [RISCV_FMT_LOAD] = RA_FORM(NULL, "rm", ra_memory, INVALID, RA_NA, RA_NA,
                               RA_NA, RA_NA, RA_FIX, 0),
    [RISCV_FMT_S] = RA_FORM(NULL, "rm", ra_memory, INVALID, RA_NA, RA_NA,
                            RA_NA, RA_NA, RA_FIX, 0),
    [RISCV_FMT_B] = RA_FORM(NULL, "rrt", ra_branch, INVALID, RA_NA, 0, 1,
                            RA_NA, 2, 0),
    [RISCV_FMT_U] = RA_FORM(NULL, "ri", ra_alias, INVALID, 0, RA_NA, RA_NA,
                            RA_NA, 1, 0),
    [RISCV_FMT_J] = RA_FORM(NULL, "rt", ra_jump, INVALID, 0, RA_NA, RA_NA,
                            RA_NA, 1, 0),
    [RISCV_FMT_CSR] = RA_FORM(NULL, "rcr", ra_alias, INVALID, 0, 2, RA_NA, 1,
                              RA_FIX, 0),
    [RISCV_FMT_CSR_IMM] = RA_FORM(NULL, "rci", ra_alias, INVALID, 0, RA_NA,
                                  RA_NA, 1, 2, 0),
    [RISCV_FMT_FIXED] = RA_FORM(NULL, "", ra_alias, INVALID, RA_NA, RA_NA,
                                RA_NA, RA_NA, RA_FIX, 0),
    [RISCV_FMT_UNARY] = RA_FORM(NULL, "rr", ra_alias, INVALID, 0, 1, RA_NA,
                                RA_NA, RA_FIX, 0),
    [RISCV_FMT_STACK] = RA_FORM(NULL, "*", ra_stack, INVALID, RA_NA, RA_NA,
                                RA_NA, RA_NA, RA_FIX, 0),
    [RISCV_FMT_SPAIR] = RA_FORM(NULL, "rr", ra_alias, INVALID, RA_NA, 0, 1,
                                RA_NA, RA_FIX, 0),
    [RISCV_FMT_AMO] = RA_FORM(NULL, "rrm", ra_atomic, INVALID, RA_NA, RA_NA,
                              RA_NA, RA_NA, RA_FIX, 0),
    [RISCV_FMT_LR] = RA_FORM(NULL, "rm", ra_atomic, INVALID, RA_NA, RA_NA,
                             RA_NA, RA_NA, RA_FIX, 0),
    [RISCV_FMT_FLOAD] = RA_FORM(NULL, "Fm", ra_memory, INVALID, RA_NA, RA_NA,
                                RA_NA, RA_NA, RA_FIX, 0),
    [RISCV_FMT_FSTORE] = RA_FORM(NULL, "Fm", ra_memory, INVALID, RA_NA,
                                 RA_NA, RA_NA, RA_NA, RA_FIX, 0),
    [RISCV_FMT_FR] = RA_FORM(NULL, "FFF", ra_float, INVALID, 0, 1, 2, 3,
                             RA_FIX, 0),
    [RISCV_FMT_FR4] = RA_FORM(NULL, "FFFF", ra_float, INVALID, 0, 1, 2, 4, 3,
                              0),
    [RISCV_FMT_FUNARY] = RA_FORM(NULL, "FF", ra_float, INVALID, 0, 1, RA_NA,
                                 2, RA_FIX, 0),
    [RISCV_FMT_FRN] = RA_FORM(NULL, "FFF", ra_float, INVALID, 0, 1, 2, RA_NA,
                              RA_FIX, 0),
    [RISCV_FMT_FUNARYN] = RA_FORM(NULL, "FF", ra_float, INVALID, 0, 1, RA_NA,
                                  RA_NA, RA_FIX, 0),
    [RISCV_FMT_RBS] = RA_FORM(NULL, "rrri", ra_alias, INVALID, 0, 1, 2, RA_NA,
                              3, 0),
    [RISCV_FMT_RNUM] = RA_FORM(NULL, "rri", ra_alias, INVALID, 0, 1, RA_NA,
                               RA_NA, 2, 0),
    [RISCV_FMT_RS] = RA_FORM(NULL, "rr", ra_alias, INVALID, RA_NA, 0, 1, RA_NA,
                             RA_FIX, 0),
    [RISCV_FMT_CBO] = RA_FORM(NULL, "m", ra_cbo, INVALID, RA_NA, RA_NA, RA_NA,
                              RA_NA, RA_FIX, 0),
    [RISCV_FMT_JT] = RA_FORM(NULL, "i", ra_table_jump, INVALID, RA_NA, RA_NA,
                             RA_NA, RA_NA, 0, 0),
};

static void ra_float_pattern(RaState *s, RaForm *form, int count) {
  static const unsigned fields[4] = {RISCV_F_RD, RISCV_F_RS1, RISCV_F_RS2,
                                     RISCV_F_RS3};
  size_t n = strlen(form->pattern);
  size_t i;
  for (i = 0; i < n && i < 4; i++) {
    s->pattern[i] = riscv_op_freg(form->op, fields[i]) &&
                            !(riscv_emit_extensions(s->e) & RISCV_EXT_ZFINX)
                        ? 'F'
                        : 'r';
  }
  if (form->pattern[0] == 'F' && form->pattern[1] == 'm') {
    s->pattern[0] = 'F';
    s->pattern[1] = 'm';
  }
  if (form->csr >= 0 && (size_t)count == n + 1) {
    s->pattern[n++] = 'o';
  }
  s->pattern[n] = '\0';
  form->pattern = s->pattern;
}

static int ra_pattern_fits(const RaForm *form, int count) {
  if (strcmp(form->pattern, "*") == 0) {
    return count > 0;
  }
  return (int)strlen(form->pattern) == count;
}

static int ra_shape_fits(const RaForm *form, const RaOperand *ops,
                         int count) {
  int i;
  if (!ra_pattern_fits(form, count) || form->pattern[0] == '*') {
    return ra_pattern_fits(form, count);
  }
  for (i = 0; i < count; i++) {
    int memory = strchr(ops[i].text, '(') != NULL || ops[i].text[0] == '{';
    if ((form->pattern[i] == 'm') != memory && form->pattern[i] != 'a') {
      return 0;
    }
  }
  return 1;
}

static const RaForm *ra_find_form(RaState *s, const RaOperand *ops,
                                  int count, RaForm *scratch) {
  size_t i;
  int named = 0;
  RiscvOp op;
  for (i = 0; i < sizeof(RA_PSEUDO) / sizeof(RA_PSEUDO[0]); i++) {
    if (strcmp(RA_PSEUDO[i].name, s->mnemonic) == 0) {
      named = 1;
      if (ra_shape_fits(&RA_PSEUDO[i], ops, count)) {
        return &RA_PSEUDO[i];
      }
    }
  }
  if (named) {
    ra_error(s, "`%s` does not take %d operand%s of that kind", s->mnemonic,
             count, count == 1 ? "" : "s");
    return NULL;
  }
  op = riscv_op_from_mnemonic(s->mnemonic);
  if (op == RISCV_OP_INVALID) {
    ra_error(s, "unknown instruction `%s`", s->mnemonic);
    return NULL;
  }
  *scratch = RA_FORMATS[riscv_op_info(op)->format];
  scratch->name = s->mnemonic;
  scratch->op = op;
  if (riscv_op_is_float(op)) {
    ra_float_pattern(s, scratch, count);
  }
  if (!ra_pattern_fits(scratch, count)) {
    ra_error(s, "`%s` takes %d operand%s, not %d", s->mnemonic,
             (int)strlen(scratch->pattern),
             strlen(scratch->pattern) == 1 ? "" : "s", count);
    return NULL;
  }
  return scratch;
}

static int ra_split(RaState *s, char *text, RaOperand *ops) {
  int count = 0;
  char *p = ra_trim(text);
  if (!*p) {
    return 0;
  }
  for (;;) {
    char *comma = strchr(p, ',');
    if (comma) {
      *comma = '\0';
    }
    if (count == RA_MAX_OPERANDS) {
      return ra_error(s, "`%s` has more than %d operands", s->mnemonic,
                      RA_MAX_OPERANDS) - 1;
    }
    ops[count].text = ra_trim(p);
    if (!ops[count].text[0]) {
      return ra_error(s, "`%s` has an empty operand", s->mnemonic) - 1;
    }
    count++;
    if (!comma) {
      return count;
    }
    p = comma + 1;
  }
}

static int ra_width_ok(RaState *s, const RaForm *form) {
  const RiscvOpInfo *info = riscv_op_info(form->op);
  if (info && info->extension == RISCV_EXT_D &&
      !(riscv_emit_extensions(s->e) & (RISCV_EXT_D | RISCV_EXT_ZDINX))) {
    return ra_error(s, "`%s` is a double-precision floating-point (D) "
                       "instruction, and the image's ISA has no d; add d "
                       "to --isa",
                    s->mnemonic);
  }
  if (riscv_op_is_float(form->op) &&
      !(riscv_emit_extensions(s->e) & (RISCV_EXT_F | RISCV_EXT_ZFINX))) {
    return ra_error(s, "`%s` is a single-precision floating-point (F) "
                       "instruction, and the image's ISA has no f; add f "
                       "to --isa",
                    s->mnemonic);
  }
  if (info && info->rv64_only && s->e->xlen != 64) {
    return ra_error(s, "`%s` is RV64 only; riscv32 has no such instruction",
                    s->mnemonic);
  }
  return 1;
}

static int ra_ordering_suffix(char *mnemonic) {
  static const char *const suffixes[] = {".aq.rl", ".aqrl", ".aq", ".rl"};
  static const int bits[] = {3, 3, 2, 1};
  size_t length = strlen(mnemonic);
  size_t i;
  for (i = 0; i < sizeof(suffixes) / sizeof(suffixes[0]); i++) {
    size_t n = strlen(suffixes[i]);
    if (length > n && strcmp(mnemonic + length - n, suffixes[i]) == 0) {
      RiscvOp op;
      char kept = mnemonic[length - n];
      mnemonic[length - n] = '\0';
      op = riscv_op_from_mnemonic(mnemonic);
      if (op != RISCV_OP_INVALID &&
          (riscv_op_info(op)->format == RISCV_FMT_AMO ||
           riscv_op_info(op)->format == RISCV_FMT_LR)) {
        return bits[i];
      }
      mnemonic[length - n] = kept;
    }
  }
  return 0;
}

static int ra_vector(RaState *s, RaOperand *ops, int count) {
  const char *texts[RA_MAX_OPERANDS];
  unsigned char bytes[4];
  char reason[160];
  RiscvIsa isa;
  uint32_t word;
  int i;
  for (i = 0; i < count; i++) {
    texts[i] = ops[i].text;
  }
  isa.xlen = s->e->xlen;
  isa.extensions = riscv_emit_extensions(s->e);
  if (!riscv_vector_assemble(&isa, s->mnemonic, texts, count, &word, reason,
                             sizeof(reason))) {
    return ra_error(s, "%s", reason);
  }
  for (i = 0; i < 4; i++) {
    bytes[i] = (unsigned char)(word >> (8 * i));
  }
  return ra_ok(s, riscv_emit_data(s->e, bytes, sizeof(bytes)));
}

static int ra_statement(RaState *s, char *text) {
  RaOperand ops[RA_MAX_OPERANDS];
  RaForm scratch;
  const RaForm *form;
  char *p = text;
  int count;
  int i;
  while (*p && *p != ' ' && *p != '\t') {
    *p = (char)tolower((unsigned char)*p);
    p++;
  }
  if (*p) {
    *p++ = '\0';
  }
  s->ordering = ra_ordering_suffix(text);
  s->mnemonic = text;
  memset(ops, 0, sizeof(ops));
  if (strncmp(text, "cm.p", 4) == 0) {
    ops[0].text = ra_trim(p);
    count = ops[0].text[0] ? 1 : 0;
  } else {
    count = ra_split(s, p, ops);
  }
  if (count < 0) {
    return 0;
  }
  if (riscv_vector_known(text)) {
    return ra_vector(s, ops, count);
  }
  form = ra_find_form(s, ops, count, &scratch);
  if (!form || !ra_width_ok(s, form)) {
    return 0;
  }
  for (i = 0; form->pattern[0] != '*' && i < count; i++) {
    if (!ra_operand(s, form->pattern[i], &ops[i])) {
      return 0;
    }
  }
  return form->handler(s, form, ops, count);
}

static char *ra_peel_label(char *line, char **name) {
  char *p = line;
  char *end;
  if (!ra_ident_start(*p)) {
    return NULL;
  }
  while (ra_ident_char(*p)) {
    p++;
  }
  end = p;
  while (*p == ' ' || *p == '\t') {
    p++;
  }
  if (*p != ':') {
    return NULL;
  }
  *end = '\0';
  *name = line;
  return ra_trim(p + 1);
}

static int ra_region(RaState *s, const char *line, int *handled) {
  int open = strcmp(line, ".ifdata") == 0 ? 1
             : strcmp(line, ".ifbss") == 0 ? 2
                                           : 0;
  *handled = open != 0 || strcmp(line, ".endif") == 0;
  if (!*handled) {
    return 1;
  }
  if (open && s->region) {
    return ra_error(s, "`%s` inside another `.ifdata` or `.ifbss`: they do "
                       "not nest",
                    line);
  }
  if (!open && !s->region) {
    return ra_error(s, "`.endif` without `.ifdata` or `.ifbss`");
  }
  s->region = open;
  s->skip = open == 1 ? s->e->no_data : open == 2 ? s->e->no_bss : 0;
  return 1;
}

static int ra_line(RaState *s, char *line, int emit) {
  char *name;
  char *rest;
  int handled = 0;
  line = ra_trim(line);
  if (!ra_region(s, line, &handled)) {
    return 0;
  }
  if (handled || s->skip) {
    return 1;
  }
  while ((rest = ra_peel_label(line, &name)) != NULL) {
    if (!emit && !ra_add_label(s, name)) {
      return 0;
    }
    if (emit && !ra_ok(s, riscv_bind_label(s->e, ra_find_label(s, name)))) {
      return 0;
    }
    line = rest;
  }
  if (!emit || !*line) {
    return 1;
  }
  return ra_statement(s, line);
}

static int ra_pass(RaState *s, const char *text, int emit, int *line_out) {
  char buffer[RA_LINE_MAX];
  const char *p = text;
  int line = 0;
  s->region = 0;
  s->skip = 0;
  while (*p) {
    const char *end = strchr(p, '\n');
    size_t length = end ? (size_t)(end - p) : strlen(p);
    line++;
    *line_out = line;
    if (length >= sizeof(buffer)) {
      return ra_error(s, "the line is longer than %d characters",
                      RA_LINE_MAX - 1);
    }
    memcpy(buffer, p, length);
    buffer[length] = '\0';
    if (!ra_line(s, buffer, emit)) {
      return 0;
    }
    p = end ? end + 1 : p + length;
  }
  if (s->region) {
    return ra_error(s, "`%s` has no `.endif`",
                    s->region == 1 ? ".ifdata" : ".ifbss");
  }
  return 1;
}

int riscv_asm_assemble(RiscvEmit *e, const char *text, const RiscvAsmEnv *env,
                       char *error, size_t capacity, int *line) {
  RaState s;
  char *copy;
  int line_seen = 0;
  int ok;
  size_t i;
  if (error && capacity) {
    error[0] = '\0';
  }
  memset(&s, 0, sizeof(s));
  s.e = e;
  s.env = env;
  s.error = error;
  s.capacity = capacity;
  s.mnemonic = "";
  copy = malloc(strlen(text) + 1);
  if (!copy) {
    return ra_error(&s, "out of memory reading the block");
  }
  strcpy(copy, text);
  ra_strip_comments(copy);
  s.base_extensions = riscv_emit_extensions(e);
  ok = ra_pass(&s, copy, 0, &line_seen) && ra_pass(&s, copy, 1, &line_seen);
  riscv_emit_set_extensions(e, s.base_extensions);
  for (i = 0; i < s.label_count; i++) {
    free(s.labels[i].name);
  }
  free(s.labels);
  free(copy);
  if (line) {
    *line = ok ? 0 : line_seen;
  }
  return ok;
}

int riscv_asm_each_name(const char *text, RiscvAsmNameVisitor visit,
                        void *context) {
  char *copy;
  char *p;
  if (!text) {
    return 1;
  }
  copy = malloc(strlen(text) + 1);
  if (!copy) {
    return 0;
  }
  strcpy(copy, text);
  ra_strip_comments(copy);
  p = copy;
  while (*p) {
    char *start = p;
    char saved;
    if (!ra_ident_start(*p)) {
      p++;
      continue;
    }
    while (ra_ident_char(*p)) {
      p++;
    }
    saved = *p;
    *p = '\0';
    visit(context, start);
    *p = saved;
  }
  free(copy);
  return 1;
}
