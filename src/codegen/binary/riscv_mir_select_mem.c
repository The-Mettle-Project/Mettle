#include "codegen/binary/riscv_mir_sel.h"

static int rm_chunk(int remaining, int alignment, int word) {
  int chunk = word;
  while (chunk > remaining || chunk > alignment) {
    chunk /= 2;
  }
  return chunk < 1 ? 1 : chunk;
}

int rm_load_bytes(RmSel *s, int rd, int base, int64_t offset, int bytes,
                  int alignment) {
  int pos = 0;
  int acc = RM_NONE;
  while (pos < bytes) {
    int chunk = rm_chunk(bytes - pos, alignment, s->word);
    int t = rm_new(s);
    if (!rm_e_load(s, rv_load_op_w(chunk, 1, s->word), t, base, offset + pos)) {
      return 0;
    }
    if (pos > 0) {
      int shifted = rm_new(s);
      int joined = rm_new(s);
      if (!rm_e_imm(s, RISCV_OP_SLLI, shifted, t, pos * 8) ||
          !rm_e_op(s, RISCV_OP_OR, joined, acc, shifted)) {
        return 0;
      }
      t = joined;
    }
    acc = t;
    pos += chunk;
  }
  return acc == RM_NONE ? rm_e_li(s, rd, 0) : rm_e_mv(s, rd, acc);
}

int rm_store_bytes(RmSel *s, int value, int base, int64_t offset, int bytes,
                   int alignment) {
  int pos = 0;
  while (pos < bytes) {
    int chunk = rm_chunk(bytes - pos, alignment, s->word);
    int source = value;
    if (pos > 0 && value != RISCV_ZERO) {
      source = rm_new(s);
      if (!rm_e_imm(s, RISCV_OP_SRLI, source, value, pos * 8)) {
        return 0;
      }
    }
    if (!rm_e_store(s, rv_store_op(chunk), source, base, offset + pos)) {
      return 0;
    }
    pos += chunk;
  }
  return 1;
}

static int rm_copy_unrolled(RmSel *s, int dst, int src, int bytes,
                            int alignment) {
  int pos = 0;
  while (pos < bytes) {
    int chunk = rm_chunk(bytes - pos, alignment, s->word);
    int t = rm_new(s);
    if (!rm_e_load(s, rv_load_op_w(chunk, 1, s->word), t, src, pos) ||
        !rm_e_store(s, rv_store_op(chunk), t, dst, pos)) {
      return 0;
    }
    pos += chunk;
  }
  return 1;
}

static int rm_copy_known(RmSel *s, int dst, int src, int bytes,
                         int alignment) {
  int unit = rm_chunk(s->word, alignment, s->word);
  int count = bytes / unit;
  int loop;
  int n;
  int p;
  int q;
  int t;
  if (count <= 16) {
    return rm_copy_unrolled(s, dst, src, bytes, alignment);
  }
  loop = rm_label(s->m);
  n = rm_new(s);
  p = rm_new(s);
  q = rm_new(s);
  t = rm_new(s);
  return rm_e_li(s, n, count) && rm_e_mv(s, p, dst) && rm_e_mv(s, q, src) &&
         rm_e_label(s, loop) &&
         rm_e_load(s, rv_load_op_w(unit, 1, s->word), t, q, 0) &&
         rm_e_store(s, rv_store_op(unit), t, p, 0) &&
         rm_e_imm(s, RISCV_OP_ADDI, q, q, unit) &&
         rm_e_imm(s, RISCV_OP_ADDI, p, p, unit) &&
         rm_e_imm(s, RISCV_OP_ADDI, n, n, -1) &&
         rm_e_branch(s, RISCV_OP_BNE, n, RISCV_ZERO, loop) &&
         rm_copy_unrolled(s, p, q, bytes - count * unit, alignment);
}

int rm_copy_bytes(RmSel *s, int dst, int src, int bytes, int alignment) {
  int unit = rm_chunk(s->word, bytes, s->word);
  int slow;
  int done;
  int t;
  int low;
  if (bytes <= 0) {
    return 1;
  }
  if (alignment > 0 || unit == 1) {
    return rm_copy_known(s, dst, src, bytes, alignment > 0 ? alignment : 1);
  }
  slow = rm_label(s->m);
  done = rm_label(s->m);
  t = rm_new(s);
  low = rm_new(s);
  return rm_e_op(s, RISCV_OP_OR, t, dst, src) &&
         rm_e_imm(s, RISCV_OP_ANDI, low, t, unit - 1) &&
         rm_e_branch(s, RISCV_OP_BNE, low, RISCV_ZERO, slow) &&
         rm_copy_known(s, dst, src, bytes, unit) && rm_e_jump(s, done) &&
         rm_e_label(s, slow) && rm_copy_known(s, dst, src, bytes, 1) &&
         rm_e_label(s, done);
}

int rm_access_size(RmSel *s, const IRInstruction *in) {
  if (in->rhs.kind == IR_OPERAND_INT && in->rhs.int_value > 0 &&
      in->rhs.int_value <= 0x7fffffff) {
    return (int)in->rhs.int_value;
  }
  if (in->rhs.kind == IR_OPERAND_NONE) {
    return RV_SLOT;
  }
  rm_decline(s, "a memory access has no constant size");
  return 0;
}

int rm_access_alignment(RmSel *s, const IRInstruction *in) {
  if (in->value_type && rv_type_is_aggregate(in->value_type)) {
    return rv_type_alignment(in->value_type, s->word);
  }
  return 1;
}

static int rm_scalar_size(int size, int word) {
  return (size == 1 || size == 2 || size == 4 || size == 8) && size <= word;
}

void rm_mark_volatile(RmSel *s, const IRInstruction *in) {
  if (in->is_volatile && s->m->count > 0) {
    s->m->code[s->m->count - 1].flags |= RM_F_VOLATILE;
  }
}

void rm_mark_aligned(RmSel *s, const IRInstruction *in) {
  const MtlcType *t = in->value_type;
  if (s->word == 4 && !s->p->abi->e_base &&
      (riscv_emit_extensions(s->p->e) & RISCV_EXT_D) && t &&
      !rv_type_is_aggregate(t) && t->size == 8 && t->alignment >= 8 &&
      s->m->count > 0) {
    s->m->code[s->m->count - 1].flags |= RM_F_ALIGNED;
  }
}

int rm_loads_literal_chars(RmSel *s, const IRInstruction *in, int size) {
  return in->lhs.kind == IR_OPERAND_STRING && size == s->word &&
         !in->is_float && !in->is_volatile;
}

int rm_sel_load(RmSel *s, const IRInstruction *in) {
  int size = rm_access_size(s, in);
  int rd;
  int base;
  if (!size) {
    return 0;
  }
  if (in->is_float) {
    return rm_decline(s, "a floating-point load");
  }
  if (in->is_volatile && !rm_scalar_size(size, s->word)) {
    return rm_decline(s, "a volatile load of %d bytes is not one access",
                      size);
  }
  if (rm_loads_literal_chars(s, in, size)) {
    rd = rm_new(s);
    return rm_string(s, &in->lhs, 1, rd) && rm_store_dest(s, &in->dest, rd);
  }
  if (!rm_operand_address(s, &in->lhs, &base)) {
    return 0;
  }
  if (size > s->word) {
    int ok;
    s->copy_align = rv_copy_alignment(&s->f, &in->lhs, &in->dest);
    ok = rm_store_dest(s, &in->dest, base);
    s->copy_align = 0;
    return ok;
  }
  rd = rm_new(s);
  if (rm_scalar_size(size, s->word)) {
    if (!rm_e_load(s, rv_load_op(size, in->is_unsigned), rd, base, 0)) {
      return 0;
    }
    rm_mark_volatile(s, in);
  } else if (!rm_load_bytes(s, rd, base, 0, size,
                            rm_access_alignment(s, in))) {
    return 0;
  }
  return rm_store_dest(s, &in->dest, rd);
}

int rm_sel_store(RmSel *s, const IRInstruction *in) {
  int size = rm_access_size(s, in);
  int value;
  int base;
  int src;
  if (!size) {
    return 0;
  }
  if (in->is_float || in->lhs.kind == IR_OPERAND_FLOAT) {
    return rm_decline(s, "a floating-point store");
  }
  if (in->is_volatile && !rm_scalar_size(size, s->word)) {
    return rm_decline(s, "a volatile store of %d bytes is not one access",
                      size);
  }
  if (!rm_scalar_size(size, s->word)) {
    return rm_operand_address(s, &in->lhs, &src) &&
           rm_operand_address(s, &in->dest, &base) &&
           rm_copy_bytes(s, base, src, size,
                         rv_copy_alignment(&s->f, &in->lhs, &in->dest));
  }
  if (!rm_use(s, &in->lhs, &value) ||
      !rm_operand_address(s, &in->dest, &base)) {
    return 0;
  }
  if (!rm_e_store(s, rv_store_op(size), value, base, 0)) {
    return 0;
  }
  rm_mark_volatile(s, in);
  return 1;
}

int rm_sel_address_of(RmSel *s, const IRInstruction *in) {
  RvValue *v;
  int rd;
  if (in->lhs.kind != IR_OPERAND_SYMBOL) {
    return rm_decline(s, "only named storage has an address");
  }
  v = rm_value(s, &in->lhs);
  if (!v) {
    return 0;
  }
  if (v->kind == RV_VAL_FUNC) {
    return rm_use(s, &in->lhs, &rd) && rm_store_dest(s, &in->dest, rd);
  }
  if (v->kind != RV_VAL_LOCAL && v->kind != RV_VAL_PARAM &&
      v->kind != RV_VAL_GLOBAL) {
    return rm_decline(s, "'%s' has no address", v->name);
  }
  rd = rm_new(s);
  return rm_symbol_address(s, v, rd) && rm_store_dest(s, &in->dest, rd);
}

int rm_literal_fills(RmSel *s, const IROperand *op, int bytes) {
  (void)s;
  return op->kind == IR_OPERAND_STRING && bytes == 2 * RV_SLOT;
}

int rm_store_literal(RmSel *s, int dst, const IROperand *literal) {
  RiscvOp store = s->word == 8 ? RISCV_OP_SD : RISCV_OP_SW;
  int64_t length = (int64_t)ir_operand_string_length(literal);
  int chars = rm_new(s);
  int count = RISCV_ZERO;
  if (!rm_string(s, literal, 1, chars) ||
      !rm_e_store(s, store, chars, dst, 0)) {
    return 0;
  }
  if (length != 0) {
    count = rm_new(s);
    if (!rm_e_li(s, count, length)) {
      return 0;
    }
  }
  if (s->word == 8) {
    return rm_e_store(s, store, count, dst, RV_SLOT);
  }
  return rm_e_store(s, store, RISCV_ZERO, dst, 4) &&
         rm_e_store(s, store, count, dst, RV_SLOT) &&
         rm_e_store(s, store, RISCV_ZERO, dst, RV_SLOT + 4);
}

int rm_assign_wide(RmSel *s, const IRInstruction *in, int bytes) {
  int source = 0;
  int src;
  int dst;
  if (rv_operand_is_aggregate(&s->f, &in->lhs, &source) && source < bytes) {
    bytes = source;
  }
  if (rm_literal_fills(s, &in->lhs, bytes)) {
    return rm_operand_address(s, &in->dest, &dst) &&
           rm_store_literal(s, dst, &in->lhs);
  }
  return rm_operand_address(s, &in->lhs, &src) &&
         rm_operand_address(s, &in->dest, &dst) &&
         rm_copy_bytes(s, dst, src, bytes,
                       rv_copy_alignment(&s->f, &in->lhs, &in->dest));
}

int rm_sel_assign(RmSel *s, const IRInstruction *in) {
  int bytes = 0;
  int a;
  if (rv_operand_is_aggregate(&s->f, &in->dest, &bytes) && bytes > s->word) {
    return rm_assign_wide(s, in, bytes);
  }
  if (rv_assign_takes_chars(&s->f, in)) {
    a = rm_new(s);
    return rm_string(s, &in->lhs, 1, a) && rm_store_dest(s, &in->dest, a);
  }
  return rm_use(s, &in->lhs, &a) && rm_store_dest(s, &in->dest, a);
}

int rm_sel_memcpy(RmSel *s, const IRInstruction *in) {
  int src;
  int dst;
  if (in->rhs.kind != IR_OPERAND_INT || in->rhs.int_value < 0 ||
      in->rhs.int_value > 0x7fffffff) {
    return rm_decline(s, "an inline copy has no constant byte count");
  }
  return rm_operand_address(s, &in->lhs, &src) &&
         rm_operand_address(s, &in->dest, &dst) &&
         rm_copy_bytes(s, dst, src, (int)in->rhs.int_value,
                       rv_copy_alignment(&s->f, &in->lhs, &in->dest));
}
