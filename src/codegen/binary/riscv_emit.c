#include "codegen/binary/riscv_emit.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RISCV_UNBOUND ((size_t)-1)
#define RISCV_PCREL_LOW (-2147483648LL - 0x800LL)
#define RISCV_PCREL_HIGH (2147483647LL - 0x800LL)

void riscv_emit_init(RiscvEmit *e, int xlen) {
  memset(e, 0, sizeof(*e));
  e->xlen = xlen;
  e->extensions = RISCV_EXT_DEFAULT;
  if (xlen != 32 && xlen != 64) {
    riscv_fail(e, "unsupported xlen %d", xlen);
  }
}

void riscv_emit_init_isa(RiscvEmit *e, const RiscvIsa *isa) {
  riscv_emit_init(e, isa ? isa->xlen : 0);
  if (isa) {
    e->extensions = isa->extensions;
  }
}

void riscv_emit_set_extensions(RiscvEmit *e, RiscvExtSet extensions) {
  e->extensions = extensions;
}

RiscvExtSet riscv_emit_extensions(const RiscvEmit *e) { return e->extensions; }

void riscv_emit_set_origin(RiscvEmit *e, uint64_t origin) {
  e->origin = origin;
}

static RiscvIsa riscv_isa_with(const RiscvEmit *e, RiscvExtSet extensions) {
  RiscvIsa isa;
  isa.xlen = e->xlen;
  isa.extensions = extensions;
  return isa;
}

static int riscv_has_c(RiscvExtSet extensions) {
  return (extensions & RISCV_EXT_C) != 0;
}

static int riscv_line_same(const RiscvLine *a, const char *file, size_t line,
                           size_t column) {
  return a->line == line && a->column == column &&
         (a->file == file ||
          (a->file && file && strcmp(a->file, file) == 0));
}

int riscv_emit_note_line(RiscvEmit *e, const char *file, size_t line,
                         size_t column) {
  RiscvLine *last;
  if (!e->lines_on || line == 0) {
    return 1;
  }
  last = e->line_count ? &e->lines[e->line_count - 1] : NULL;
  if (last && riscv_line_same(last, file, line, column)) {
    return 1;
  }
  if (last && last->item == e->item_count) {
    last->file = file;
    last->line = line;
    last->column = column;
    return 1;
  }
  if (e->line_count == e->line_cap) {
    size_t cap = e->line_cap ? e->line_cap * 2 : 256;
    RiscvLine *grown = realloc(e->lines, cap * sizeof(*grown));
    if (!grown) {
      riscv_fail(e, "out of memory recording line information");
      return 0;
    }
    e->lines = grown;
    e->line_cap = cap;
  }
  last = &e->lines[e->line_count++];
  last->item = e->item_count;
  last->file = file;
  last->line = line;
  last->column = column;
  return 1;
}

void riscv_emit_free(RiscvEmit *e) {
  size_t i;
  for (i = 0; i < e->item_count; i++) {
    free(e->items[i].symbol);
    free(e->items[i].bytes);
  }
  free(e->items);
  free(e->label_item);
  free(e->code);
  free(e->relocs);
  free(e->lines);
  free(e->starts);
  free(e->regions);
  memset(e, 0, sizeof(*e));
}

void riscv_fail(RiscvEmit *e, const char *fmt, ...) {
  if (!e->error || !e->reason[0]) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(e->reason, sizeof(e->reason), fmt, ap);
    va_end(ap);
  }
  e->error = 1;
}

int riscv_emit_failed(const RiscvEmit *e) { return e->error; }

const char *riscv_error_reason(const RiscvEmit *e) {
  return e->reason[0] ? e->reason : "no error";
}

static int64_t riscv_asr(int64_t value, int amount) {
  if (value >= 0) {
    return value >> amount;
  }
  return -1 - ((-1 - value) >> amount);
}

static int64_t riscv_sext(uint64_t value, int bits) {
  uint64_t sign = (uint64_t)1 << (bits - 1);
  uint64_t mask = bits == 64 ? ~(uint64_t)0 : (((uint64_t)1 << bits) - 1);
  value &= mask;
  if (value & sign) {
    return -(int64_t)((~value & mask) + 1);
  }
  return (int64_t)value;
}

static int riscv_fits(int64_t value, int bits) {
  int64_t limit = (int64_t)1 << (bits - 1);
  return value >= -limit && value < limit;
}

static const char *riscv_mnemonic(RiscvOp op) {
  const RiscvOpInfo *info = riscv_op_info(op);
  return info ? info->mnemonic : "<invalid op>";
}

static int riscv_format_is(RiscvOp op, RiscvFormat format) {
  const RiscvOpInfo *info = riscv_op_info(op);
  return info && info->format == format;
}

static int riscv_usable(RiscvEmit *e) {
  if (e->error) {
    return 0;
  }
  if (e->finalized) {
    riscv_fail(e, "emission after the emitter was finalized");
    return 0;
  }
  return 1;
}

static int riscv_sixteen_only(RiscvOp op) {
  return riscv_format_is(op, RISCV_FMT_STACK) ||
         riscv_format_is(op, RISCV_FMT_SPAIR) ||
         riscv_format_is(op, RISCV_FMT_JT);
}

static int riscv_check(RiscvEmit *e, const RiscvInst *inst) {
  RiscvIsa isa = riscv_isa_with(e, e->extensions);
  uint32_t word;
  uint16_t half;
  const RiscvOpInfo *info = riscv_op_info(inst->op);
  if ((inst->op == RISCV_OP_FCVT_D_H || inst->op == RISCV_OP_FCVT_H_D) &&
      !(isa.extensions & (RISCV_EXT_D | RISCV_EXT_ZDINX))) {
    riscv_fail(e, "%s needs the d extension as well, which the ISA does not "
                  "have",
               riscv_mnemonic(inst->op));
    return 0;
  }
  if (info && !riscv_op_available(&isa, inst->op) &&
      (!info->rv64_only || e->xlen == 64) &&
      !(riscv_isa_implied(isa.extensions) & info->extension)) {
    if (riscv_extension_name(info->extension)) {
      riscv_fail(e, "%s needs the %s extension, which the ISA does not have",
                 riscv_mnemonic(inst->op),
                 riscv_extension_name(info->extension));
    } else {
      riscv_fail(e, "%s: the ISA does not have the extension it belongs to",
                 riscv_mnemonic(inst->op));
    }
    return 0;
  }
  if ((isa.extensions & RISCV_EXT_ZFINX) &&
      !riscv_inst_pairs_ok(e->xlen, inst)) {
    riscv_fail(e, "%s names an odd register for a double; on RV32 zdinx "
                  "keeps a double in an even-odd register pair",
               riscv_mnemonic(inst->op));
    return 0;
  }
  if (riscv_sixteen_only(inst->op) ? !riscv_compress(&isa, inst, &half)
                                   : !riscv_encode(e->xlen, inst, &word)) {
    riscv_fail(e, "%s: operands out of range or not valid at xlen %d",
               riscv_mnemonic(inst->op), e->xlen);
    return 0;
  }
  if ((e->extensions & RISCV_EXT_E) &&
      riscv_inst_register_beyond_e(inst) >= 0) {
    riscv_fail(e, "%s: x%d does not exist on RV32E, which has x0 to x15",
               riscv_mnemonic(inst->op), riscv_inst_register_beyond_e(inst));
    return 0;
  }
  return 1;
}

static size_t riscv_inst_size(const RiscvEmit *e, RiscvExtSet extensions,
                              const char *name, const RiscvInst *inst) {
  RiscvIsa isa = riscv_isa_with(e, extensions);
  uint16_t half;
  if (name) {
    return riscv_compress_named(&isa, name, inst, &half) ? 2 : 0;
  }
  return riscv_compress(&isa, inst, &half) ? 2 : 4;
}

static RiscvInst riscv_make(RiscvOp op, int rd, int rs1, int rs2,
                            int64_t imm) {
  RiscvInst inst;
  memset(&inst, 0, sizeof(inst));
  inst.op = op;
  inst.rd = rd;
  inst.rs1 = rs1;
  inst.rs2 = rs2;
  inst.imm = imm;
  return inst;
}

static RiscvItem *riscv_push(RiscvEmit *e, RiscvItemKind kind) {
  RiscvItem *item;
  if (e->item_count == e->item_cap) {
    size_t cap = e->item_cap ? e->item_cap * 2 : 64;
    RiscvItem *grown = realloc(e->items, cap * sizeof(*grown));
    if (!grown) {
      riscv_fail(e, "out of memory growing the item list");
      return NULL;
    }
    e->items = grown;
    e->item_cap = cap;
  }
  item = &e->items[e->item_count++];
  memset(item, 0, sizeof(*item));
  item->kind = kind;
  item->label = -1;
  item->extensions = e->extensions;
  return item;
}

int riscv_emit(RiscvEmit *e, const RiscvInst *inst) {
  RiscvItem *item;
  if (!riscv_usable(e)) {
    return 0;
  }
  if (!inst) {
    riscv_fail(e, "riscv_emit: no instruction");
    return 0;
  }
  if (!riscv_check(e, inst)) {
    return 0;
  }
  item = riscv_push(e, RISCV_ITEM_INST);
  if (!item) {
    return 0;
  }
  item->inst = *inst;
  item->size = riscv_inst_size(e, e->extensions, NULL, inst);
  return 1;
}

int riscv_emit_compressed(RiscvEmit *e, const char *name,
                          const RiscvInst *inst) {
  const char *known = riscv_compressed_name_known(name);
  RiscvItem *item;
  if (!riscv_usable(e)) {
    return 0;
  }
  if (!inst || !known) {
    riscv_fail(e, "%s is not a compressed instruction", name ? name : "?");
    return 0;
  }
  if (!riscv_has_c(e->extensions)) {
    riscv_fail(e, "%s: compressed instructions are off (no C extension)",
               known);
    return 0;
  }
  if (riscv_inst_size(e, e->extensions, known, inst) != 2) {
    riscv_fail(e, "%s: operands that have no 16-bit encoding, or an "
                  "extension the ISA does not have",
               known);
    return 0;
  }
  item = riscv_push(e, RISCV_ITEM_INST);
  if (!item) {
    return 0;
  }
  item->inst = *inst;
  item->compressed = known;
  item->size = 2;
  return 1;
}

int riscv_emit_r(RiscvEmit *e, RiscvOp op, int rd, int rs1, int rs2) {
  RiscvInst inst = riscv_make(op, rd, rs1, rs2, 0);
  return riscv_emit(e, &inst);
}

int riscv_emit_i(RiscvEmit *e, RiscvOp op, int rd, int rs1, int64_t imm) {
  RiscvInst inst = riscv_make(op, rd, rs1, 0, imm);
  return riscv_emit(e, &inst);
}

int riscv_emit_s(RiscvEmit *e, RiscvOp op, int rs2, int rs1, int64_t imm) {
  RiscvInst inst = riscv_make(op, 0, rs1, rs2, imm);
  return riscv_emit(e, &inst);
}

int riscv_emit_u(RiscvEmit *e, RiscvOp op, int rd, int64_t imm) {
  RiscvInst inst = riscv_make(op, rd, 0, 0, imm);
  return riscv_emit(e, &inst);
}

int riscv_emit_fixed(RiscvEmit *e, RiscvOp op) {
  RiscvInst inst = riscv_make(op, 0, 0, 0, 0);
  return riscv_emit(e, &inst);
}

int riscv_new_label(RiscvEmit *e) {
  if (e->error) {
    return -1;
  }
  if (e->label_count == e->label_cap) {
    int cap = e->label_cap ? e->label_cap * 2 : 16;
    size_t *grown = realloc(e->label_item, (size_t)cap * sizeof(*grown));
    if (!grown) {
      riscv_fail(e, "out of memory growing the label table");
      return -1;
    }
    e->label_item = grown;
    e->label_cap = cap;
  }
  e->label_item[e->label_count] = RISCV_UNBOUND;
  return e->label_count++;
}

static int riscv_label_valid(RiscvEmit *e, int label) {
  if (label < 0 || label >= e->label_count) {
    riscv_fail(e, "label %d outside the table (%d labels)", label,
               e->label_count);
    return 0;
  }
  return 1;
}

int riscv_bind_label(RiscvEmit *e, int label) {
  RiscvItem *item;
  if (!riscv_usable(e) || !riscv_label_valid(e, label)) {
    return 0;
  }
  if (e->label_item[label] != RISCV_UNBOUND) {
    riscv_fail(e, "label %d bound twice", label);
    return 0;
  }
  item = riscv_push(e, RISCV_ITEM_LABEL);
  if (!item) {
    return 0;
  }
  item->label = label;
  e->label_item[label] = e->item_count - 1;
  return 1;
}

static int riscv_short_eligible(const RiscvEmit *e, const RiscvItem *item) {
  if (!riscv_has_c(item->extensions)) {
    return 0;
  }
  if (item->kind == RISCV_ITEM_BRANCH) {
    return (item->inst.op == RISCV_OP_BEQ || item->inst.op == RISCV_OP_BNE) &&
           item->inst.rs2 == RISCV_ZERO && item->inst.rs1 >= RISCV_S0 &&
           item->inst.rs1 <= RISCV_A5;
  }
  if (item->kind == RISCV_ITEM_CALL) {
    return e->xlen == 32;
  }
  return item->kind == RISCV_ITEM_JUMP && item->inst.rd == RISCV_ZERO;
}

static int riscv_last_form(const RiscvItem *item) {
  if (item->pinned) {
    return item->form;
  }
  return item->kind == RISCV_ITEM_BRANCH ? 3 : 2;
}

static size_t riscv_form_size(const RiscvEmit *e, const RiscvItem *item,
                              int form) {
  size_t inverted = riscv_short_eligible(e, item) ? 2 : 4;
  if (form == 0) {
    return 2;
  }
  if (form == 1) {
    return 4;
  }
  if (item->kind != RISCV_ITEM_BRANCH) {
    return 8;
  }
  return inverted + (form == 2 ? 4 : 8);
}

int riscv_emit_refresh(RiscvEmit *e, size_t from) {
  size_t k;
  for (k = from; k < e->item_count; k++) {
    RiscvItem *item = &e->items[k];
    if (item->compressed || item->pinned) {
      return 0;
    }
    if (item->kind == RISCV_ITEM_BRANCH || item->kind == RISCV_ITEM_JUMP ||
        item->kind == RISCV_ITEM_CALL) {
      item->form = riscv_short_eligible(e, item) ? 0 : 1;
      item->size = riscv_form_size(e, item, item->form);
    } else if (item->kind == RISCV_ITEM_INST &&
               !riscv_check(e, &item->inst)) {
      return 0;
    }
  }
  return 1;
}

static int riscv_push_target(RiscvEmit *e, RiscvItemKind kind,
                             const RiscvInst *inst, int label, int pinned) {
  RiscvItem *item;
  if (!riscv_label_valid(e, label) || !riscv_check(e, inst)) {
    return 0;
  }
  item = riscv_push(e, kind);
  if (!item) {
    return 0;
  }
  item->inst = *inst;
  item->label = label;
  item->form = riscv_short_eligible(e, item) ? 0 : 1;
  if (pinned && item->form != 0) {
    riscv_fail(e, "%s: no 16-bit form for these operands at this ISA",
               kind == RISCV_ITEM_BRANCH ? "c.beqz/c.bnez" : "c.j/c.jal");
    return 0;
  }
  item->pinned = pinned;
  item->size = riscv_form_size(e, item, item->form);
  return 1;
}

static RiscvOp riscv_invert(RiscvOp op) {
  switch (op) {
  case RISCV_OP_BEQ:
    return RISCV_OP_BNE;
  case RISCV_OP_BNE:
    return RISCV_OP_BEQ;
  case RISCV_OP_BLT:
    return RISCV_OP_BGE;
  case RISCV_OP_BGE:
    return RISCV_OP_BLT;
  case RISCV_OP_BLTU:
    return RISCV_OP_BGEU;
  case RISCV_OP_BGEU:
    return RISCV_OP_BLTU;
  default:
    return RISCV_OP_INVALID;
  }
}

static int riscv_branch_item(RiscvEmit *e, RiscvOp op, int rs1, int rs2,
                             int label, int pinned) {
  RiscvInst inst = riscv_make(op, 0, rs1, rs2, 0);
  if (!riscv_usable(e)) {
    return 0;
  }
  if (riscv_invert(op) == RISCV_OP_INVALID) {
    riscv_fail(e, "%s is not a conditional branch", riscv_mnemonic(op));
    return 0;
  }
  return riscv_push_target(e, RISCV_ITEM_BRANCH, &inst, label, pinned);
}

int riscv_emit_branch(RiscvEmit *e, RiscvOp op, int rs1, int rs2, int label) {
  return riscv_branch_item(e, op, rs1, rs2, label, 0);
}

int riscv_emit_short_branch(RiscvEmit *e, RiscvOp op, int rs1, int label) {
  if (op != RISCV_OP_BEQ && op != RISCV_OP_BNE) {
    riscv_fail(e, "%s has no 16-bit form", riscv_mnemonic(op));
    return 0;
  }
  return riscv_branch_item(e, op, rs1, RISCV_ZERO, label, 1);
}

static int riscv_jump_item(RiscvEmit *e, int link, int label, int pinned) {
  RiscvInst inst = riscv_make(RISCV_OP_JAL, link, 0, 0, 0);
  if (!riscv_usable(e)) {
    return 0;
  }
  return riscv_push_target(
      e, link == RISCV_RA ? RISCV_ITEM_CALL : RISCV_ITEM_JUMP, &inst, label,
      pinned);
}

int riscv_emit_jump(RiscvEmit *e, int label) {
  return riscv_jump_item(e, RISCV_ZERO, label, 0);
}

int riscv_emit_call(RiscvEmit *e, int label) {
  return riscv_jump_item(e, RISCV_RA, label, 0);
}

int riscv_emit_link_call(RiscvEmit *e, int link, int label) {
  return riscv_jump_item(e, link, label, 0);
}

int riscv_emit_short_jump(RiscvEmit *e, int link, int label) {
  if (link != RISCV_ZERO && link != RISCV_RA) {
    riscv_fail(e, "c.j and c.jal link only through zero or ra");
    return 0;
  }
  return riscv_jump_item(e, link, label, 1);
}

int riscv_emit_label_address(RiscvEmit *e, int rd, int label) {
  RiscvInst inst = riscv_make(RISCV_OP_ADDI, rd, rd, 0, 0);
  RiscvItem *item;
  if (!riscv_usable(e) || !riscv_label_valid(e, label) ||
      !riscv_check(e, &inst)) {
    return 0;
  }
  item = riscv_push(e, RISCV_ITEM_LABEL_ADDRESS);
  if (!item) {
    return 0;
  }
  item->inst = inst;
  item->label = label;
  item->size = 8;
  return 1;
}

static int riscv_push_symbol(RiscvEmit *e, RiscvItemKind kind,
                             const RiscvInst *second, int base,
                             const char *symbol, int64_t addend) {
  RiscvInst upper = riscv_make(RISCV_OP_AUIPC, base, 0, 0, 0);
  RiscvItem *item;
  char *copy;
  if (!symbol || !symbol[0]) {
    riscv_fail(e, "%s: empty symbol name", riscv_mnemonic(second->op));
    return 0;
  }
  if (!riscv_check(e, &upper) || !riscv_check(e, second)) {
    return 0;
  }
  copy = malloc(strlen(symbol) + 1);
  if (!copy) {
    riscv_fail(e, "out of memory copying symbol '%s'", symbol);
    return 0;
  }
  strcpy(copy, symbol);
  item = riscv_push(e, kind);
  if (!item) {
    free(copy);
    return 0;
  }
  item->inst = *second;
  item->base = base;
  item->symbol = copy;
  item->addend = addend;
  item->size = 8;
  return 1;
}

int riscv_emit_symbol_call(RiscvEmit *e, const char *symbol) {
  RiscvInst second = riscv_make(RISCV_OP_JALR, RISCV_RA, RISCV_RA, 0, 0);
  if (!riscv_usable(e)) {
    return 0;
  }
  return riscv_push_symbol(e, RISCV_ITEM_SYMBOL_CALL, &second, RISCV_RA,
                           symbol, 0);
}

int riscv_emit_symbol_jump(RiscvEmit *e, int link, int via,
                           const char *symbol) {
  RiscvInst second = riscv_make(RISCV_OP_JALR, link, via, 0, 0);
  if (!riscv_usable(e)) {
    return 0;
  }
  return riscv_push_symbol(e, RISCV_ITEM_SYMBOL_CALL, &second, via, symbol,
                           0);
}

int riscv_emit_symbol_address(RiscvEmit *e, int rd, const char *symbol,
                              int64_t addend) {
  RiscvInst second = riscv_make(RISCV_OP_ADDI, rd, rd, 0, 0);
  if (!riscv_usable(e)) {
    return 0;
  }
  return riscv_push_symbol(e, RISCV_ITEM_SYMBOL_PAIR, &second, rd, symbol,
                           addend);
}

int riscv_emit_symbol_load(RiscvEmit *e, RiscvOp op, int rd,
                           const char *symbol, int64_t addend) {
  RiscvInst second = riscv_make(op, rd, rd, 0, 0);
  if (!riscv_usable(e)) {
    return 0;
  }
  if (!riscv_format_is(op, RISCV_FMT_LOAD)) {
    riscv_fail(e, "symbol load: %s is not a load", riscv_mnemonic(op));
    return 0;
  }
  return riscv_push_symbol(e, RISCV_ITEM_SYMBOL_PAIR, &second, rd, symbol,
                           addend);
}

int riscv_emit_symbol_store(RiscvEmit *e, RiscvOp op, int rs2, int base,
                            const char *symbol, int64_t addend) {
  RiscvInst second = riscv_make(op, 0, base, rs2, 0);
  if (!riscv_usable(e)) {
    return 0;
  }
  if (!riscv_format_is(op, RISCV_FMT_S)) {
    riscv_fail(e, "symbol store: %s is not a store", riscv_mnemonic(op));
    return 0;
  }
  if (base == rs2) {
    riscv_fail(e, "symbol store: %s base register equals the value register",
               riscv_mnemonic(op));
    return 0;
  }
  return riscv_push_symbol(e, RISCV_ITEM_SYMBOL_PAIR, &second, base, symbol,
                           addend);
}

#define RISCV_PLAN_MAX 16

typedef struct {
  RiscvInst inst[RISCV_PLAN_MAX];
  int count;
} RiscvPlan;

static void riscv_plan_add(RiscvPlan *plan, RiscvOp op, int rd, int rs1,
                           int64_t imm) {
  if (plan->count < RISCV_PLAN_MAX) {
    plan->inst[plan->count] = riscv_make(op, rd, rs1, 0, imm);
  }
  plan->count++;
}

static void riscv_plan_imm32(RiscvPlan *plan, int rd, int64_t value,
                             RiscvOp low_op) {
  int64_t hi;
  int64_t lo;
  if (riscv_fits(value, 12)) {
    riscv_plan_add(plan, RISCV_OP_ADDI, rd, RISCV_ZERO, value);
    return;
  }
  hi = riscv_asr(value + 0x800, 12);
  lo = value - hi * 4096;
  riscv_plan_add(plan, RISCV_OP_LUI, rd, 0, hi & 0xFFFFF);
  if (lo != 0) {
    riscv_plan_add(plan, low_op, rd, rd, lo);
  }
}

static void riscv_plan_imm64(RiscvPlan *plan, int rd, int64_t value) {
  int64_t lo12;
  int64_t hi;
  int shift = 12;
  if (riscv_fits(value, 32)) {
    riscv_plan_imm32(plan, rd, value, RISCV_OP_ADDIW);
    return;
  }
  lo12 = riscv_sext((uint64_t)value, 12);
  hi = riscv_asr((int64_t)((uint64_t)value - (uint64_t)lo12), 12);
  while ((hi & 1) == 0) {
    hi = riscv_asr(hi, 1);
    shift++;
  }
  riscv_plan_imm64(plan, rd, hi);
  riscv_plan_add(plan, RISCV_OP_SLLI, rd, rd, shift);
  if (lo12 != 0) {
    riscv_plan_add(plan, RISCV_OP_ADDI, rd, rd, lo12);
  }
}

static void riscv_plan_plain(const RiscvEmit *e, RiscvPlan *plan, int rd,
                             int64_t value) {
  if (e->xlen == 64) {
    riscv_plan_imm64(plan, rd, value);
  } else {
    riscv_plan_imm32(plan, rd, value, RISCV_OP_ADDI);
  }
}

static size_t riscv_plan_bytes(const RiscvEmit *e, const RiscvPlan *plan) {
  size_t bytes = 0;
  int i;
  if (plan->count > RISCV_PLAN_MAX) {
    return (size_t)-1;
  }
  for (i = 0; i < plan->count; i++) {
    bytes += riscv_inst_size(e, e->extensions, NULL, &plan->inst[i]);
  }
  return bytes;
}

static int riscv_trailing_zeros(uint64_t value) {
  int count = 0;
  while (value && (value & 1) == 0) {
    value >>= 1;
    count++;
  }
  return count;
}

static int riscv_leading_zeros(uint64_t value, int width) {
  int count = 0;
  while (count < width && !((value >> (width - 1 - count)) & 1)) {
    count++;
  }
  return count;
}

static void riscv_plan_best(const RiscvEmit *e, RiscvPlan *best, int rd,
                            int64_t value, int depth);

static void riscv_plan_keep(const RiscvEmit *e, RiscvPlan *best,
                            const RiscvPlan *candidate) {
  if (riscv_plan_bytes(e, candidate) < riscv_plan_bytes(e, best)) {
    *best = *candidate;
  }
}

static void riscv_plan_right(const RiscvEmit *e, RiscvPlan *best, int rd,
                             int64_t start, int amount, int depth) {
  RiscvPlan candidate;
  memset(&candidate, 0, sizeof(candidate));
  riscv_plan_best(e, &candidate, rd, start, depth - 1);
  riscv_plan_add(&candidate, RISCV_OP_SRLI, rd, rd, amount);
  riscv_plan_keep(e, best, &candidate);
}

static void riscv_plan_shifted(const RiscvEmit *e, RiscvPlan *best, int rd,
                               int64_t value, int depth) {
  uint64_t bits = (uint64_t)value;
  RiscvPlan candidate;
  int zeros = riscv_trailing_zeros(bits);
  int top;
  if (zeros > 0 && zeros < e->xlen) {
    memset(&candidate, 0, sizeof(candidate));
    riscv_plan_best(e, &candidate, rd, riscv_asr(value, zeros), depth - 1);
    riscv_plan_add(&candidate, RISCV_OP_SLLI, rd, rd, zeros);
    riscv_plan_keep(e, best, &candidate);
  }
  if (e->xlen == 32) {
    bits &= 0xFFFFFFFFu;
  }
  top = riscv_leading_zeros(bits, e->xlen);
  if (value > 0 && top > 0 && top < e->xlen) {
    riscv_plan_right(e, best, rd, riscv_sext(bits << top, e->xlen), top,
                     depth);
    riscv_plan_right(
        e, best, rd,
        riscv_sext((bits << top) | (((uint64_t)1 << top) - 1), e->xlen), top,
        depth);
  }
}

static void riscv_plan_best(const RiscvEmit *e, RiscvPlan *best, int rd,
                            int64_t value, int depth) {
  memset(best, 0, sizeof(*best));
  riscv_plan_plain(e, best, rd, value);
  if (depth > 0 && riscv_has_c(e->extensions)) {
    riscv_plan_shifted(e, best, rd, value, depth);
  }
}

static int riscv_emit_plan(RiscvEmit *e, const RiscvPlan *plan) {
  int i;
  for (i = 0; i < plan->count && i < RISCV_PLAN_MAX; i++) {
    if (!riscv_emit(e, &plan->inst[i])) {
      return 0;
    }
  }
  return plan->count <= RISCV_PLAN_MAX;
}

int riscv_emit_load_imm(RiscvEmit *e, int rd, int64_t value) {
  RiscvPlan plan;
  if (!riscv_usable(e)) {
    return 0;
  }
  if (e->xlen == 32 && (value < -2147483648LL || value > 4294967295LL)) {
    riscv_fail(e, "load_imm: %lld does not fit in 32 bits", (long long)value);
    return 0;
  }
  if (e->xlen == 32) {
    value = riscv_sext((uint64_t)value, 32);
  }
  riscv_plan_best(e, &plan, rd, value, 3);
  return riscv_emit_plan(e, &plan);
}

static int riscv_is_e(const RiscvEmit *e) {
  return (e->extensions & RISCV_EXT_E) != 0;
}

static int riscv_e_borrow(int a, int b, int c) {
  static const int order[] = {RISCV_T0, RISCV_T1, RISCV_T2, RISCV_A0,
                              RISCV_A1, RISCV_A2, RISCV_A3, RISCV_A4};
  int i;
  for (i = 0; i < (int)(sizeof(order) / sizeof(order[0])); i++) {
    if (order[i] != a && order[i] != b && order[i] != c) {
      return order[i];
    }
  }
  return -1;
}

static int riscv_e_word(const RiscvEmit *e) { return e->xlen / 8; }

static int riscv_e_push(RiscvEmit *e, int reg) {
  return riscv_emit_i(e, RISCV_OP_ADDI, RISCV_SP, RISCV_SP,
                      -riscv_e_word(e)) &&
         riscv_emit_s(e, e->xlen == 64 ? RISCV_OP_SD : RISCV_OP_SW, reg,
                      RISCV_SP, 0);
}

static int riscv_e_pop(RiscvEmit *e, int reg) {
  return riscv_emit_i(e, e->xlen == 64 ? RISCV_OP_LD : RISCV_OP_LW, reg,
                      RISCV_SP, 0) &&
         riscv_emit_i(e, RISCV_OP_ADDI, RISCV_SP, RISCV_SP, riscv_e_word(e));
}

static int riscv_e_add_imm(RiscvEmit *e, int rd, int rs1, int64_t value) {
  int64_t first = value > 0 ? 2047 : -2048;
  int borrowed;
  if (rd != RISCV_SP && riscv_fits(value - first, 12)) {
    return riscv_emit_i(e, RISCV_OP_ADDI, rd, rs1, first) &&
           riscv_emit_i(e, RISCV_OP_ADDI, rd, rd, value - first);
  }
  if (rd != rs1 && rd != RISCV_ZERO && rd != RISCV_SP) {
    return riscv_emit_load_imm(e, rd, value) &&
           riscv_emit_r(e, RISCV_OP_ADD, rd, rs1, rd);
  }
  if (rd != RISCV_SP) {
    borrowed = riscv_e_borrow(rd, rs1, RISCV_ZERO);
    return riscv_e_push(e, borrowed) &&
           riscv_emit_load_imm(e, borrowed, value) &&
           riscv_emit_r(e, RISCV_OP_ADD, rd, rs1, borrowed) &&
           riscv_e_pop(e, borrowed);
  }
  if (value < -(int64_t)2048 * 64 || value > (int64_t)2047 * 64) {
    riscv_fail(e, "add_imm: moving sp by %lld needs a scratch register, "
                  "which RV32E does not keep free",
               (long long)value);
    return 0;
  }
  while (!riscv_fits(value, 12)) {
    int64_t step = value > 0 ? 2032 : -2048;
    if (!riscv_emit_i(e, RISCV_OP_ADDI, rd, rs1, step)) {
      return 0;
    }
    rs1 = rd;
    value -= step;
  }
  return (value == 0 && rs1 == rd) ||
         riscv_emit_i(e, RISCV_OP_ADDI, rd, rs1, value);
}

static int riscv_e_far_access(RiscvEmit *e, RiscvOp op, int reg, int base,
                              int64_t offset, int store) {
  int64_t hi;
  int via = store || reg == base || reg == RISCV_ZERO ? -1 : reg;
  int borrowed = -1;
  if (reg == RISCV_SP || !riscv_fits(offset + riscv_e_word(e), 32)) {
    riscv_fail(e, "memory access: offset %lld from x%d needs a scratch "
                  "register, which the E base does not keep free",
               (long long)offset, base);
    return 0;
  }
  if (via < 0) {
    borrowed = via = riscv_e_borrow(reg, base, RISCV_SP);
    if (!riscv_e_push(e, borrowed)) {
      return 0;
    }
    offset += base == RISCV_SP ? riscv_e_word(e) : 0;
  }
  hi = riscv_asr(offset + 0x800, 12);
  if (!riscv_emit_u(e, RISCV_OP_LUI, via, hi & 0xFFFFF) ||
      !riscv_emit_r(e, RISCV_OP_ADD, via, via, base) ||
      !(store ? riscv_emit_s(e, op, reg, via, offset - hi * 4096)
              : riscv_emit_i(e, op, reg, via, offset - hi * 4096))) {
    return 0;
  }
  return borrowed < 0 || riscv_e_pop(e, borrowed);
}

static int riscv_add_imm_pair(RiscvEmit *e, int rd, int rs1, int64_t value) {
  int64_t first = value > 0 ? (rd == RISCV_SP ? 2032 : 2047) : -2048;
  RiscvPlan pair;
  RiscvPlan load;
  int scratch = riscv_abi(e->xlen)->scratch0;
  if (!riscv_has_c(e->extensions) || !riscv_fits(value - first, 12)) {
    return 0;
  }
  memset(&pair, 0, sizeof(pair));
  riscv_plan_add(&pair, RISCV_OP_ADDI, rd, rs1, first);
  riscv_plan_add(&pair, RISCV_OP_ADDI, rd, rd, value - first);
  riscv_plan_best(e, &load, scratch, value, 3);
  riscv_plan_add(&load, RISCV_OP_ADD, rd, rs1, 0);
  if (load.count <= RISCV_PLAN_MAX) {
    load.inst[load.count - 1].rs2 = scratch;
  }
  if (rs1 != scratch &&
      riscv_plan_bytes(e, &load) <= riscv_plan_bytes(e, &pair)) {
    return 0;
  }
  return riscv_emit_plan(e, &pair) ? 1 : -1;
}

int riscv_emit_add_imm(RiscvEmit *e, int rd, int rs1, int64_t value) {
  const RiscvAbi *abi = riscv_abi(e->xlen);
  int paired;
  if (!riscv_usable(e)) {
    return 0;
  }
  if (value == 0 && rd == rs1) {
    return 1;
  }
  if (riscv_fits(value, 12)) {
    return riscv_emit_i(e, RISCV_OP_ADDI, rd, rs1, value);
  }
  if (riscv_is_e(e)) {
    return riscv_e_add_imm(e, rd, rs1, value);
  }
  paired = riscv_add_imm_pair(e, rd, rs1, value);
  if (paired != 0) {
    return paired > 0;
  }
  if (rs1 == (int)abi->scratch0) {
    riscv_fail(e, "add_imm: source register is the scratch register");
    return 0;
  }
  e->scratch_used = 1;
  return riscv_emit_load_imm(e, abi->scratch0, value) &&
         riscv_emit_r(e, RISCV_OP_ADD, rd, rs1, abi->scratch0);
}

static int riscv_offset_base(RiscvEmit *e, int base, int64_t offset,
                             int64_t *low) {
  int scratch = riscv_abi(e->xlen)->scratch0;
  int64_t hi = riscv_asr(offset + 0x800, 12);
  if (base == scratch) {
    riscv_fail(e, "memory access: base register is the scratch register");
    return -1;
  }
  if (e->xlen == 32 && !riscv_fits(offset, 32)) {
    riscv_fail(e, "memory access: offset %lld does not fit in 32 bits",
               (long long)offset);
    return -1;
  }
  e->scratch_used = 1;
  if (riscv_fits(hi, 20)) {
    *low = offset - hi * 4096;
    if (!riscv_emit_u(e, RISCV_OP_LUI, scratch, hi & 0xFFFFF)) {
      return -1;
    }
  } else {
    *low = 0;
    if (!riscv_emit_load_imm(e, scratch, offset)) {
      return -1;
    }
  }
  return riscv_emit_r(e, RISCV_OP_ADD, scratch, scratch, base) ? scratch : -1;
}

int riscv_emit_load(RiscvEmit *e, RiscvOp op, int rd, int base,
                    int64_t offset) {
  int64_t low = offset;
  if (!riscv_usable(e)) {
    return 0;
  }
  if (!riscv_format_is(op, RISCV_FMT_LOAD) &&
      !riscv_format_is(op, RISCV_FMT_FLOAD)) {
    riscv_fail(e, "load: %s is not a load", riscv_mnemonic(op));
    return 0;
  }
  if (!riscv_fits(offset, 12) && riscv_is_e(e)) {
    return riscv_e_far_access(e, op, rd, base, offset, 0);
  }
  if (!riscv_fits(offset, 12)) {
    base = riscv_offset_base(e, base, offset, &low);
    if (base < 0) {
      return 0;
    }
  }
  return riscv_emit_i(e, op, rd, base, low);
}

int riscv_emit_store(RiscvEmit *e, RiscvOp op, int rs2, int base,
                     int64_t offset) {
  int64_t low = offset;
  if (!riscv_usable(e)) {
    return 0;
  }
  if (!riscv_format_is(op, RISCV_FMT_S) &&
      !riscv_format_is(op, RISCV_FMT_FSTORE)) {
    riscv_fail(e, "store: %s is not a store", riscv_mnemonic(op));
    return 0;
  }
  if (!riscv_fits(offset, 12) && riscv_is_e(e)) {
    return riscv_e_far_access(e, op, rs2, base, offset, 1);
  }
  if (!riscv_fits(offset, 12)) {
    if (rs2 == (int)riscv_abi(e->xlen)->scratch0 &&
        riscv_format_is(op, RISCV_FMT_S)) {
      riscv_fail(e, "store: value register is the scratch register");
      return 0;
    }
    base = riscv_offset_base(e, base, offset, &low);
    if (base < 0) {
      return 0;
    }
  }
  return riscv_emit_s(e, op, rs2, base, low);
}

int riscv_emit_data(RiscvEmit *e, const void *bytes, size_t size) {
  RiscvItem *item;
  unsigned char *copy;
  if (!riscv_usable(e)) {
    return 0;
  }
  if (size % 4 != 0 || (!bytes && size)) {
    riscv_fail(e, "data: %zu bytes is not a whole number of words", size);
    return 0;
  }
  copy = malloc(size ? size : 1);
  if (!copy) {
    riscv_fail(e, "out of memory copying %zu data bytes", size);
    return 0;
  }
  if (size) {
    memcpy(copy, bytes, size);
  }
  item = riscv_push(e, RISCV_ITEM_DATA);
  if (!item) {
    free(copy);
    return 0;
  }
  item->bytes = copy;
  item->byte_count = size;
  item->size = size;
  return 1;
}

int riscv_emit_symbol_word(RiscvEmit *e, const char *symbol, int64_t addend,
                           size_t size) {
  unsigned char zero[8] = {0};
  char *copy;
  if (!riscv_usable(e)) {
    return 0;
  }
  if (!symbol || !symbol[0] || (size != 4 && size != 8)) {
    riscv_fail(e, "data: an address needs a symbol and 4 or 8 bytes");
    return 0;
  }
  copy = malloc(strlen(symbol) + 1);
  if (!copy) {
    riscv_fail(e, "out of memory copying symbol '%s'", symbol);
    return 0;
  }
  strcpy(copy, symbol);
  if (!riscv_emit_data(e, zero, size)) {
    free(copy);
    return 0;
  }
  e->items[e->item_count - 1].symbol = copy;
  e->items[e->item_count - 1].addend = addend;
  return 1;
}

int riscv_emit_label_distance(RiscvEmit *e, int label, int base) {
  RiscvItem *item;
  if (!riscv_usable(e) || !riscv_label_valid(e, label) ||
      !riscv_label_valid(e, base)) {
    return 0;
  }
  item = riscv_push(e, RISCV_ITEM_LABEL_DISTANCE);
  if (!item) {
    return 0;
  }
  item->label = label;
  item->base = base;
  item->size = 2;
  return 1;
}

static int riscv_put_distance(RiscvEmit *e, const RiscvItem *item) {
  int64_t delta;
  if (e->label_item[item->base] == RISCV_UNBOUND) {
    riscv_fail(e, "label %d is referenced but never bound", item->base);
    return 0;
  }
  delta = (int64_t)e->items[e->label_item[item->label]].offset -
          (int64_t)e->items[e->label_item[item->base]].offset;
  if (delta < -32768 || delta > 32767) {
    riscv_fail(e, "a label distance of %lld does not fit 16 bits",
               (long long)delta);
    return 0;
  }
  e->code[item->offset] = (unsigned char)((uint64_t)delta & 0xff);
  e->code[item->offset + 1] = (unsigned char)(((uint64_t)delta >> 8) & 0xff);
  return 1;
}

int riscv_emit_align(RiscvEmit *e, size_t alignment) {
  RiscvItem *item;
  if (!riscv_usable(e)) {
    return 0;
  }
  if (alignment < 4 || (alignment & (alignment - 1)) != 0) {
    riscv_fail(e, "align: %zu is not a power of two of at least 4",
               alignment);
    return 0;
  }
  item = riscv_push(e, RISCV_ITEM_ALIGN);
  if (!item) {
    return 0;
  }
  item->alignment = alignment;
  return 1;
}

int riscv_emit_soft_align(RiscvEmit *e) {
  RiscvItem *item;
  if (!riscv_usable(e)) {
    return 0;
  }
  item = riscv_push(e, RISCV_ITEM_ALIGN);
  if (!item) {
    return 0;
  }
  item->alignment = 4;
  item->soft = 1;
  return 1;
}

static int64_t riscv_target_delta(const RiscvEmit *e, const RiscvItem *item,
                                  size_t from) {
  size_t target = e->items[e->label_item[item->label]].offset;
  return (int64_t)target - (int64_t)(item->offset + from);
}

static int riscv_pcrel_ok(int64_t delta) {
  return delta >= RISCV_PCREL_LOW && delta <= RISCV_PCREL_HIGH;
}

static int riscv_jal_ok(int64_t delta) {
  return delta >= -1048576 && delta <= 1048574;
}

static int riscv_in_range(int64_t delta, int64_t low, int64_t high) {
  return delta >= low && delta <= high;
}

static int riscv_branch_fits(const RiscvEmit *e, const RiscvItem *item) {
  size_t inverted = item->size - (item->form == 2 ? 4 : 8);
  switch (item->form) {
  case 0:
    return riscv_in_range(riscv_target_delta(e, item, 0), -256, 254);
  case 1:
    return riscv_in_range(riscv_target_delta(e, item, 0), -4096, 4094);
  case 2:
    return riscv_jal_ok(riscv_target_delta(e, item, inverted));
  default:
    return riscv_pcrel_ok(riscv_target_delta(e, item, inverted));
  }
}

int riscv_emit_mark_start(RiscvEmit *e, int label) {
  if (!riscv_label_valid(e, label)) {
    return 0;
  }
  if (e->start_count == e->start_cap) {
    size_t cap = e->start_cap ? e->start_cap * 2 : 64;
    int *grown = realloc(e->starts, cap * sizeof(*grown));
    if (!grown) {
      riscv_fail(e, "out of memory marking the function sections");
      return 0;
    }
    e->starts = grown;
    e->start_cap = cap;
  }
  e->starts[e->start_count++] = label;
  return 1;
}

static int riscv_crosses(const RiscvEmit *e, const RiscvItem *item) {
  size_t at = (size_t)(item - e->items);
  return e->regions && item->label >= 0 &&
         e->regions[at] != e->regions[e->label_item[item->label]];
}

static size_t riscv_split_jal_at(const RiscvItem *item) {
  if (item->kind != RISCV_ITEM_BRANCH) {
    return 0;
  }
  return item->size - (item->form == 2 ? 4 : 8);
}

static int riscv_split_fits(const RiscvEmit *e, const RiscvItem *item) {
  int least = item->kind == RISCV_ITEM_BRANCH ? 2 : 1;
  int64_t delta;
  if (!riscv_crosses(e, item) || (item->kind != RISCV_ITEM_BRANCH &&
                                  item->kind != RISCV_ITEM_JUMP &&
                                  item->kind != RISCV_ITEM_CALL)) {
    return 1;
  }
  if (item->form < least) {
    return 0;
  }
  delta = riscv_target_delta(e, item, riscv_split_jal_at(item));
  return item->form > least || (delta >= -0x80000 && delta <= 0x80000);
}

static int riscv_split_regions(RiscvEmit *e) {
  unsigned char *start = calloc(e->item_count + 1, 1);
  size_t *need;
  size_t region = 0;
  size_t i;
  e->regions = malloc((e->item_count + 1) * sizeof(*e->regions));
  need = calloc(e->item_count + 2, sizeof(*need));
  if (!start || !e->regions || !need) {
    free(start);
    free(need);
    riscv_fail(e, "out of memory splitting the code into sections");
    return 0;
  }
  for (i = 0; i < e->start_count; i++) {
    if (e->label_item[e->starts[i]] != RISCV_UNBOUND) {
      start[e->label_item[e->starts[i]]] = 1;
    }
  }
  for (i = 0; i < e->item_count; i++) {
    region += start[i];
    e->regions[i] = region;
    if (e->items[i].kind == RISCV_ITEM_ALIGN &&
        e->items[i].alignment > need[region]) {
      need[region] = e->items[i].alignment;
    }
  }
  for (i = 0; i < e->item_count; i++) {
    if (start[i] && need[e->regions[i]] > 2) {
      e->items[i].alignment = need[e->regions[i]];
    }
  }
  free(start);
  free(need);
  return 1;
}

static int riscv_item_fits(const RiscvEmit *e, const RiscvItem *item) {
  int64_t delta;
  if (!riscv_split_fits(e, item)) {
    return 0;
  }
  switch (item->kind) {
  case RISCV_ITEM_BRANCH:
    return riscv_branch_fits(e, item);
  case RISCV_ITEM_JUMP:
  case RISCV_ITEM_CALL:
    delta = riscv_target_delta(e, item, 0);
    if (item->form == 0) {
      return riscv_in_range(delta, -2048, 2046);
    }
    return item->form == 1 ? riscv_jal_ok(delta) : riscv_pcrel_ok(delta);
  case RISCV_ITEM_LABEL_ADDRESS:
    return riscv_pcrel_ok(riscv_target_delta(e, item, 0));
  case RISCV_ITEM_LABEL_DISTANCE:
    return !e->regions || e->label_item[item->base] == RISCV_UNBOUND ||
           e->regions[e->label_item[item->label]] ==
               e->regions[e->label_item[item->base]];
  default:
    return 1;
  }
}

static int riscv_relaxes(const RiscvItem *item) {
  return item->kind == RISCV_ITEM_BRANCH || item->kind == RISCV_ITEM_JUMP ||
         item->kind == RISCV_ITEM_CALL;
}

static int riscv_widenable(const RiscvItem *item) {
  if ((item->kind == RISCV_ITEM_BRANCH || item->kind == RISCV_ITEM_JUMP) &&
      item->form == 0 && item->size == 2 && !item->pinned) {
    return 1;
  }
  return item->kind == RISCV_ITEM_INST && item->size == 2 &&
         !item->compressed && !item->pinned &&
         !riscv_sixteen_only(item->inst.op);
}

static size_t riscv_window_start(const RiscvEmit *e, size_t at) {
  size_t i = at;
  while (i > 0) {
    const RiscvItem *item = &e->items[i - 1];
    if (item->kind == RISCV_ITEM_LABEL || item->kind == RISCV_ITEM_ALIGN ||
        item->kind == RISCV_ITEM_DATA ||
        item->kind == RISCV_ITEM_LABEL_DISTANCE) {
      break;
    }
    i--;
  }
  return i;
}

static int riscv_widen_before(RiscvEmit *e, size_t at) {
  size_t from = riscv_window_start(e, at);
  int pass;
  for (pass = 0; pass < 2; pass++) {
    size_t i = at;
    while (i > from) {
      RiscvItem *item = &e->items[--i];
      size_t k;
      if (!riscv_widenable(item) ||
          (pass == 0 && item->kind == RISCV_ITEM_INST)) {
        continue;
      }
      if (item->kind != RISCV_ITEM_INST) {
        item->form = 1;
      }
      item->size = 4;
      item->soft = 1;
      for (k = i + 1; k < at; k++) {
        e->items[k].offset += 2;
      }
      return 1;
    }
  }
  return 0;
}

static void riscv_assign_offsets(RiscvEmit *e) {
  size_t offset = 0;
  size_t i;
  for (i = 0; i < e->item_count; i++) {
    RiscvItem *item = &e->items[i];
    item->offset = offset;
    if (item->kind == RISCV_ITEM_LABEL && item->alignment > 1) {
      item->pad = (size_t)((item->alignment -
                            (e->origin + offset) % item->alignment) %
                           item->alignment);
      offset += item->pad;
      item->offset = offset;
    }
    if (item->kind == RISCV_ITEM_ALIGN) {
      size_t past = (size_t)((e->origin + offset) % item->alignment);
      item->size = (item->alignment - past) % item->alignment;
      if (item->soft && item->size == 2) {
        item->size = 0;
        if (riscv_widen_before(e, i)) {
          offset += 2;
          item->offset = offset;
        }
      }
    }
    offset += item->size;
  }
}

static int riscv_grow_pass(RiscvEmit *e) {
  int grown = 0;
  size_t i;
  for (i = 0; i < e->item_count; i++) {
    RiscvItem *item = &e->items[i];
    if (riscv_relaxes(item) && item->form < riscv_last_form(item) &&
        !riscv_item_fits(e, item)) {
      item->form++;
      item->size = riscv_form_size(e, item, item->form);
      grown = 1;
    }
  }
  return grown;
}

static int riscv_check_labels(RiscvEmit *e) {
  size_t i;
  for (i = 0; i < e->item_count; i++) {
    const RiscvItem *item = &e->items[i];
    if (item->label >= 0 && item->kind != RISCV_ITEM_LABEL &&
        e->label_item[item->label] == RISCV_UNBOUND) {
      riscv_fail(e, "label %d is referenced but never bound", item->label);
      return 0;
    }
  }
  return 1;
}

static int riscv_layout(RiscvEmit *e) {
  size_t i;
  if (!riscv_check_labels(e)) {
    return 0;
  }
  if (e->start_count && !riscv_split_regions(e)) {
    return 0;
  }
  do {
    riscv_assign_offsets(e);
  } while (riscv_grow_pass(e));
  for (i = 0; i < e->item_count; i++) {
    if (!riscv_item_fits(e, &e->items[i])) {
      riscv_fail(e, "target of item %zu at offset %zu is out of range", i,
                 e->items[i].offset);
      return 0;
    }
  }
  return 1;
}

static int riscv_put(RiscvEmit *e, size_t at, RiscvInst inst) {
  uint32_t word;
  if (!riscv_encode(e->xlen, &inst, &word)) {
    riscv_fail(e, "%s: cannot encode at offset %zu", riscv_mnemonic(inst.op),
               at);
    return 0;
  }
  e->code[at] = (unsigned char)(word & 0xFFu);
  e->code[at + 1] = (unsigned char)((word >> 8) & 0xFFu);
  e->code[at + 2] = (unsigned char)((word >> 16) & 0xFFu);
  e->code[at + 3] = (unsigned char)((word >> 24) & 0xFFu);
  return 1;
}

static int riscv_put16(RiscvEmit *e, size_t at, RiscvExtSet extensions,
                       const char *name, RiscvInst inst) {
  RiscvIsa isa = riscv_isa_with(e, extensions);
  uint16_t half;
  int ok = name ? riscv_compress_named(&isa, name, &inst, &half)
                : riscv_compress(&isa, &inst, &half);
  if (!ok) {
    riscv_fail(e, "%s: no 16-bit encoding at offset %zu",
               riscv_mnemonic(inst.op), at);
    return 0;
  }
  e->code[at] = (unsigned char)(half & 0xFFu);
  e->code[at + 1] = (unsigned char)((half >> 8) & 0xFFu);
  return 1;
}

static int riscv_put_sized(RiscvEmit *e, size_t at, size_t size,
                           RiscvExtSet extensions, RiscvInst inst) {
  return size == 2 ? riscv_put16(e, at, extensions, NULL, inst)
                   : riscv_put(e, at, inst);
}

static int riscv_put_pair(RiscvEmit *e, size_t at, int upper_rd,
                          RiscvInst second, int64_t delta) {
  int64_t hi = riscv_asr(delta + 0x800, 12);
  second.imm = delta - hi * 4096;
  return riscv_put(e, at, riscv_make(RISCV_OP_AUIPC, upper_rd, 0, 0,
                                     hi & 0xFFFFF)) &&
         riscv_put(e, at + 4, second);
}

static int riscv_put_branch(RiscvEmit *e, const RiscvItem *item) {
  RiscvInst inst = item->inst;
  int scratch = riscv_abi(e->xlen)->scratch0;
  size_t inverted;
  if (item->form <= 1) {
    inst.imm = riscv_target_delta(e, item, 0);
    return riscv_put_sized(e, item->offset, item->size, item->extensions,
                           inst);
  }
  inverted = item->size - (item->form == 2 ? 4 : 8);
  inst.op = riscv_invert(inst.op);
  inst.imm = (int64_t)item->size;
  if (!riscv_put_sized(e, item->offset, inverted, item->extensions, inst)) {
    return 0;
  }
  if (item->form == 2) {
    return riscv_put(e, item->offset + inverted,
                     riscv_make(RISCV_OP_JAL, RISCV_ZERO, 0, 0,
                                riscv_target_delta(e, item, inverted)));
  }
  if (riscv_is_e(e)) {
    riscv_fail(e, "a branch farther than 1 MiB needs a scratch register, "
                  "which RV32E does not keep free");
    return 0;
  }
  return riscv_put_pair(e, item->offset + inverted, scratch,
                        riscv_make(RISCV_OP_JALR, RISCV_ZERO, scratch, 0, 0),
                        riscv_target_delta(e, item, inverted));
}

static int riscv_put_jump(RiscvEmit *e, const RiscvItem *item) {
  int link = item->kind == RISCV_ITEM_CALL ? RISCV_RA : item->inst.rd;
  int via = item->kind == RISCV_ITEM_CALL ? RISCV_RA
                                          : (int)riscv_abi(e->xlen)->scratch0;
  int64_t delta = riscv_target_delta(e, item, 0);
  if (item->form <= 1) {
    return riscv_put_sized(e, item->offset, item->size, item->extensions,
                           riscv_make(RISCV_OP_JAL, link, 0, 0, delta));
  }
  if (riscv_is_e(e) && link == RISCV_ZERO) {
    riscv_fail(e, "a jump farther than 1 MiB needs a scratch register, "
                  "which RV32E does not keep free");
    return 0;
  }
  return riscv_put_pair(e, item->offset, via,
                        riscv_make(RISCV_OP_JALR, link, via, 0, 0), delta);
}

static int riscv_put_symbol(RiscvEmit *e, const RiscvItem *item) {
  RiscvReloc *reloc = &e->relocs[e->reloc_count++];
  reloc->offset = item->offset;
  reloc->symbol = item->symbol;
  reloc->addend = item->addend;
  reloc->label = -1;
  if (item->kind == RISCV_ITEM_SYMBOL_CALL) {
    reloc->kind = RISCV_RELOC_CALL;
  } else if (riscv_format_is(item->inst.op, RISCV_FMT_S)) {
    reloc->kind = RISCV_RELOC_PCREL_S;
  } else {
    reloc->kind = RISCV_RELOC_PCREL_I;
  }
  return riscv_put(e, item->offset,
                   riscv_make(RISCV_OP_AUIPC, item->base, 0, 0, 0)) &&
         riscv_put(e, item->offset + 4, item->inst);
}

static int riscv_put_align(RiscvEmit *e, const RiscvItem *item) {
  RiscvInst nop = riscv_make(RISCV_OP_ADDI, RISCV_ZERO, RISCV_ZERO, 0, 0);
  size_t at = 0;
  if (item->size % 4 == 2) {
    if (!riscv_put16(e, item->offset, item->extensions | RISCV_EXT_C, NULL,
                     nop)) {
      return 0;
    }
    at = 2;
  }
  for (; at < item->size; at += 4) {
    if (!riscv_put(e, item->offset + at, nop)) {
      return 0;
    }
  }
  return 1;
}

static void riscv_put_crossing(RiscvEmit *e, const RiscvItem *item) {
  RiscvReloc *reloc = &e->relocs[e->reloc_count++];
  int far = item->form == (item->kind == RISCV_ITEM_BRANCH ? 3 : 2);
  reloc->offset = item->offset + riscv_split_jal_at(item);
  reloc->symbol = NULL;
  reloc->addend = 0;
  reloc->label = item->label;
  reloc->kind = far ? RISCV_RELOC_CALL : RISCV_RELOC_JAL;
  if (item->kind == RISCV_ITEM_LABEL_ADDRESS) {
    reloc->offset = item->offset;
    reloc->kind = RISCV_RELOC_PCREL_I;
  }
}

static int riscv_put_label_pad(RiscvEmit *e, const RiscvItem *item) {
  RiscvItem gap;
  memset(&gap, 0, sizeof(gap));
  gap.offset = item->offset - item->pad;
  gap.size = item->pad;
  gap.extensions = item->extensions;
  return riscv_put_align(e, &gap);
}

static int riscv_put_item_bytes(RiscvEmit *e, const RiscvItem *item);

static void riscv_clear_field(RiscvEmit *e, size_t at, uint32_t keep) {
  uint32_t word = (uint32_t)e->code[at] | ((uint32_t)e->code[at + 1] << 8) |
                  ((uint32_t)e->code[at + 2] << 16) |
                  ((uint32_t)e->code[at + 3] << 24);
  word &= keep;
  e->code[at] = (unsigned char)(word & 0xFFu);
  e->code[at + 1] = (unsigned char)((word >> 8) & 0xFFu);
  e->code[at + 2] = (unsigned char)((word >> 16) & 0xFFu);
  e->code[at + 3] = (unsigned char)((word >> 24) & 0xFFu);
}

static int riscv_put_cleared(RiscvEmit *e, const RiscvItem *item) {
  const RiscvReloc *reloc;
  if (!riscv_put_item_bytes(e, item)) {
    return 0;
  }
  reloc = &e->relocs[e->reloc_count - 1];
  if (reloc->kind == RISCV_RELOC_JAL) {
    riscv_clear_field(e, reloc->offset, 0xFFFu);
    return 1;
  }
  riscv_clear_field(e, reloc->offset, 0xFFFu);
  riscv_clear_field(e, reloc->offset + 4, 0xFFFFFu);
  return 1;
}

static int riscv_put_item(RiscvEmit *e, const RiscvItem *item) {
  if (riscv_crosses(e, item) && item->kind != RISCV_ITEM_LABEL_DISTANCE) {
    riscv_put_crossing(e, item);
    return riscv_put_cleared(e, item);
  }
  return riscv_put_item_bytes(e, item);
}

static int riscv_put_item_bytes(RiscvEmit *e, const RiscvItem *item) {
  if (item->kind == RISCV_ITEM_LABEL && item->pad) {
    return riscv_put_label_pad(e, item);
  }
  switch (item->kind) {
  case RISCV_ITEM_INST:
    if (item->size == 2) {
      return riscv_put16(e, item->offset, item->extensions, item->compressed,
                         item->inst);
    }
    return riscv_put(e, item->offset, item->inst);
  case RISCV_ITEM_BRANCH:
    return riscv_put_branch(e, item);
  case RISCV_ITEM_JUMP:
  case RISCV_ITEM_CALL:
    return riscv_put_jump(e, item);
  case RISCV_ITEM_LABEL_ADDRESS:
    return riscv_put_pair(e, item->offset, item->inst.rd, item->inst,
                          riscv_target_delta(e, item, 0));
  case RISCV_ITEM_SYMBOL_CALL:
  case RISCV_ITEM_SYMBOL_PAIR:
    return riscv_put_symbol(e, item);
  case RISCV_ITEM_DATA:
    if (item->byte_count) {
      memcpy(e->code + item->offset, item->bytes, item->byte_count);
    }
    if (item->symbol) {
      RiscvReloc *reloc = &e->relocs[e->reloc_count++];
      reloc->offset = item->offset;
      reloc->symbol = item->symbol;
      reloc->addend = item->addend;
      reloc->label = -1;
      reloc->kind =
          item->byte_count == 8 ? RISCV_RELOC_ABS64 : RISCV_RELOC_ABS32;
    }
    return 1;
  case RISCV_ITEM_ALIGN:
    return riscv_put_align(e, item);
  case RISCV_ITEM_LABEL_DISTANCE:
    return riscv_put_distance(e, item);
  default:
    return 1;
  }
}

static size_t riscv_symbol_items(const RiscvEmit *e) {
  size_t count = 0;
  size_t i;
  for (i = 0; i < e->item_count; i++) {
    if (e->items[i].symbol) {
      count++;
    }
  }
  return count;
}

int riscv_emit_finalize(RiscvEmit *e) {
  size_t total;
  size_t i;
  if (e->error) {
    return 0;
  }
  if (e->finalized) {
    return 1;
  }
  if (!riscv_layout(e)) {
    return 0;
  }
  total = e->item_count ? e->items[e->item_count - 1].offset +
                              e->items[e->item_count - 1].size
                        : 0;
  e->code = malloc(total ? total : 1);
  e->relocs = malloc((riscv_symbol_items(e) +
                      (e->regions ? e->item_count : 0) + 1) *
                     sizeof(*e->relocs));
  if (!e->code || !e->relocs) {
    riscv_fail(e, "out of memory allocating %zu bytes of code", total);
    return 0;
  }
  e->code_size = total;
  e->reloc_count = 0;
  for (i = 0; i < e->item_count; i++) {
    if (!riscv_put_item(e, &e->items[i])) {
      return 0;
    }
  }
  e->finalized = 1;
  return 1;
}

size_t riscv_label_offset(const RiscvEmit *e, int label) {
  if (!e->finalized || label < 0 || label >= e->label_count ||
      e->label_item[label] == RISCV_UNBOUND) {
    return (size_t)-1;
  }
  return e->items[e->label_item[label]].offset;
}

static BinaryRelocationKind riscv_binary_kind(RiscvRelocKind kind) {
  switch (kind) {
  case RISCV_RELOC_CALL:
    return BINARY_RELOCATION_RISCV_CALL;
  case RISCV_RELOC_PCREL_S:
    return BINARY_RELOCATION_RISCV_PCREL_S;
  case RISCV_RELOC_ABS32:
    return BINARY_RELOCATION_ADDR32NB;
  case RISCV_RELOC_ABS64:
    return BINARY_RELOCATION_ADDR64;
  default:
    return BINARY_RELOCATION_RISCV_PCREL_I;
  }
}

int riscv_emit_to_section(RiscvEmit *e, BinaryEmitter *emitter,
                          size_t section_index, size_t *base_offset_out) {
  size_t base = 0;
  size_t i;
  if (e->error) {
    return 0;
  }
  if (!e->finalized) {
    riscv_fail(e, "to_section: the emitter is not finalized");
    return 0;
  }
  for (i = 0; i < e->reloc_count; i++) {
    if (e->relocs[i].symbol && !riscv_fits(e->relocs[i].addend, 32)) {
      riscv_fail(e, "to_section: addend of '%s' does not fit in 32 bits",
                 e->relocs[i].symbol);
      return 0;
    }
  }
  if (!binary_emitter_align_section(emitter, section_index, 4, 0) ||
      !binary_emitter_append_bytes(emitter, section_index, e->code,
                                   e->code_size, &base)) {
    riscv_fail(e, "to_section: cannot append code to section %zu",
               section_index);
    return 0;
  }
  for (i = 0; i < e->reloc_count; i++) {
    const RiscvReloc *reloc = &e->relocs[i];
    if (reloc->label >= 0) {
      continue;
    }
    if (!binary_emitter_add_relocation(
            emitter, section_index, base + reloc->offset,
            riscv_binary_kind(reloc->kind), reloc->symbol,
            (int32_t)reloc->addend)) {
      riscv_fail(e, "to_section: cannot add relocation for '%s'",
                 reloc->symbol);
      return 0;
    }
  }
  if (base_offset_out) {
    *base_offset_out = base;
  }
  return 1;
}
