#include "codegen/binary/riscv_mir_sel.h"
#include "codegen/binary/riscv_mir_objective.h"

#include <string.h>

#define RM_FILL_DEPTH 8
#define RM_FILL_UNROLLED 16
#define RM_FILL_UNROLLED_SMALL 4
#define RM_FILL_BYTES_UNROLLED 4

static const IRInstruction *rm_fill_def(RmSel *s, const IROperand *op) {
  const IRInstruction *found = NULL;
  size_t i;
  if (op->kind != IR_OPERAND_TEMP || !op->name) {
    return NULL;
  }
  for (i = 0; i < s->f.fn->instruction_count; i++) {
    const IRInstruction *in = &s->f.fn->instructions[i];
    if (in->op == IR_OP_NOP || in->dest.kind != IR_OPERAND_TEMP ||
        !in->dest.name || strcmp(in->dest.name, op->name) != 0 ||
        in->op == IR_OP_STORE) {
      continue;
    }
    if (found) {
      return NULL;
    }
    found = in;
  }
  return found;
}

static int rm_low_bit(int64_t value, int cap) {
  int a = 1;
  while (a < cap && !(value & a)) {
    a *= 2;
  }
  return a;
}

static int rm_fill_alignment(RmSel *s, const IROperand *op, int depth) {
  const IRInstruction *def = depth < RM_FILL_DEPTH ? rm_fill_def(s, op) : NULL;
  RvValue *v;
  int a;
  if (!def) {
    return 1;
  }
  if (def->op == IR_OP_ADDRESS_OF && def->lhs.kind == IR_OPERAND_SYMBOL) {
    v = rm_value(s, &def->lhs);
    return v && (v->kind == RV_VAL_LOCAL || v->kind == RV_VAL_PARAM)
               ? RV_SLOT
               : 1;
  }
  if (def->op == IR_OP_ASSIGN) {
    return rm_fill_alignment(s, &def->lhs, depth + 1);
  }
  if (def->op != IR_OP_BINARY || !def->text || strcmp(def->text, "+") != 0 ||
      def->rhs.kind != IR_OPERAND_INT) {
    return 1;
  }
  a = rm_fill_alignment(s, &def->lhs, depth + 1);
  return rm_low_bit(def->rhs.int_value, a);
}

static int rm_fill_unrolled_limit(void) {
  return rm_objective() == RM_OBJECTIVE_SIZE ? RM_FILL_UNROLLED_SMALL
                                             : RM_FILL_UNROLLED;
}

static int rm_fill_end(RmSel *s, int end, int from, int64_t bytes) {
  int t;
  if (bytes >= -2048 && bytes <= 2047) {
    return rm_e_imm(s, RISCV_OP_ADDI, end, from, bytes);
  }
  t = rm_new(s);
  return rm_e_li(s, t, bytes) && rm_e_op(s, RISCV_OP_ADD, end, from, t);
}

static int rm_fill_aligned(RmSel *s, int base, int bytes, int unit) {
  int count = bytes / unit;
  int body = 1;
  int head = (count % body) * unit;
  int64_t span = (int64_t)(count / body) * body * unit;
  int loop;
  int p;
  int end;
  int k;
  if (count <= rm_fill_unrolled_limit()) {
    return rm_store_bytes(s, RISCV_ZERO, base, 0, bytes, unit);
  }
  loop = rm_label(s->m);
  p = rm_new(s);
  end = rm_new(s);
  if (!rm_store_bytes(s, RISCV_ZERO, base, 0, head, unit) ||
      !(head ? rm_e_imm(s, RISCV_OP_ADDI, p, base, head)
             : rm_e_mv(s, p, base)) ||
      !rm_fill_end(s, end, p, span) || !rm_e_label(s, loop)) {
    return 0;
  }
  for (k = 0; k < body; k++) {
    if (!rm_e_store(s, rv_store_op(unit), RISCV_ZERO, p, (int64_t)k * unit)) {
      return 0;
    }
  }
  if (!rm_e_imm(s, RISCV_OP_ADDI, p, p, (int64_t)body * unit) ||
      !rm_e_branch(s, RISCV_OP_BNE, p, end, loop)) {
    return 0;
  }
  s->m->code[s->m->count - 1].flags |= RM_F_FILL;
  return rm_store_bytes(s, RISCV_ZERO, end, 0, bytes - head - (int)span, unit);
}

static int rm_fill_byte_loop(RmSel *s, int p, int end, int done) {
  int loop = rm_label(s->m);
  return rm_e_branch(s, RISCV_OP_BEQ, p, end, done) && rm_e_label(s, loop) &&
         rm_e_store(s, RISCV_OP_SB, RISCV_ZERO, p, 0) &&
         rm_e_imm(s, RISCV_OP_ADDI, p, p, 1) &&
         rm_e_branch(s, RISCV_OP_BNE, p, end, loop) && rm_e_label(s, done);
}

static int rm_fill_unknown(RmSel *s, int base, int bytes) {
  int head = rm_label(s->m);
  int words = rm_label(s->m);
  int wloop = rm_label(s->m);
  int done = rm_label(s->m);
  int p = rm_new(s);
  int end = rm_new(s);
  int low = rm_new(s);
  int limit = rm_new(s);
  if (bytes <= RM_FILL_BYTES_UNROLLED) {
    return rm_store_bytes(s, RISCV_ZERO, base, 0, bytes, 1);
  }
  if (!rm_e_mv(s, p, base) || !rm_fill_end(s, end, p, bytes)) {
    return 0;
  }
  if (bytes < 2 * s->word) {
    return rm_fill_byte_loop(s, p, end, done);
  }
  return rm_e_label(s, head) &&
         rm_e_imm(s, RISCV_OP_ANDI, low, p, s->word - 1) &&
         rm_e_branch(s, RISCV_OP_BEQ, low, RISCV_ZERO, words) &&
         rm_e_store(s, RISCV_OP_SB, RISCV_ZERO, p, 0) &&
         rm_e_imm(s, RISCV_OP_ADDI, p, p, 1) && rm_e_jump(s, head) &&
         rm_e_label(s, words) &&
         rm_e_imm(s, RISCV_OP_ANDI, limit, end, -(int64_t)s->word) &&
         rm_e_label(s, wloop) &&
         rm_e_store(s, rv_store_op(s->word), RISCV_ZERO, p, 0) &&
         rm_e_imm(s, RISCV_OP_ADDI, p, p, s->word) &&
         rm_e_branch(s, RISCV_OP_BLTU, p, limit, wloop) &&
         rm_fill_byte_loop(s, p, end, done);
}

int rm_zero_fill(RmSel *s, const IRInstruction *in) {
  int64_t bytes = in->arguments[2].int_value;
  int alignment = rm_fill_alignment(s, &in->arguments[0], 0);
  int unit = alignment < s->word ? alignment : s->word;
  int base;
  int ok;
  if (bytes < 0 || bytes > 0x7fffffff) {
    return rm_decline(s, "a fill of %lld bytes", (long long)bytes);
  }
  if (!rm_use(s, &in->arguments[0], &base)) {
    return 0;
  }
  if (bytes == 0) {
    ok = 1;
  } else if (unit > 1) {
    ok = rm_fill_aligned(s, base, (int)bytes, unit);
  } else {
    ok = rm_fill_unknown(s, base, (int)bytes);
  }
  return ok && rm_use(s, &in->arguments[0], &base) &&
         rm_store_dest(s, &in->dest, base);
}
