#include "codegen/binary/riscv_ir_internal.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

int rv_fail(RvFunc *f, const char *fmt, ...) {
  char message[160];
  va_list args;
  va_start(args, fmt);
  vsnprintf(message, sizeof(message), fmt, args);
  va_end(args);
  if (!riscv_emit_failed(f->e)) {
    riscv_fail(f->e, "'%s': %s", f->fn && f->fn->name ? f->fn->name : "?",
               message);
  }
  return 0;
}

int rv_round(int value, int to) { return (value + to - 1) / to * to; }

int rv_type_is_aggregate(const MtlcType *type) {
  return type && (type->kind == MTLC_TYPE_STRUCT ||
                  type->kind == MTLC_TYPE_ARRAY ||
                  type->kind == MTLC_TYPE_TAGGED_ENUM ||
                  type->kind == MTLC_TYPE_STRING);
}

int rv_type_is_float(const MtlcType *type) { return mtlc_type_is_float(type); }

int rv_type_size(const MtlcType *type, int word) {
  if (!type || type->kind == MTLC_TYPE_POINTER ||
      type->kind == MTLC_TYPE_FUNCTION_POINTER) {
    return word;
  }
  return (int)type->size;
}

int rv_type_alignment(const MtlcType *type, int word) {
  int align;
  if (!type) {
    return word;
  }
  align = (int)type->alignment;
  if (align <= 0) {
    align = 1;
  }
  return align > word ? word : align;
}

int rv_scalar_width(const MtlcType *type, int word, int *is_unsigned) {
  int size;
  *is_unsigned = 0;
  if (!type) {
    return RV_SLOT;
  }
  switch (type->kind) {
  case MTLC_TYPE_POINTER:
  case MTLC_TYPE_FUNCTION_POINTER:
    *is_unsigned = 1;
    return word;
  case MTLC_TYPE_BOOL:
    *is_unsigned = 1;
    return 1;
  case MTLC_TYPE_ENUM:
    size = (int)type->size;
    return size == 1 || size == 2 || size == 8 ? size : 4;
  default:
    break;
  }
  if (!mtlc_type_is_integer(type)) {
    return RV_SLOT;
  }
  *is_unsigned = mtlc_type_is_unsigned(type);
  size = (int)type->size;
  return size == 1 || size == 2 || size == 4 ? size : RV_SLOT;
}

const MtlcType *rv_lookup_type(const RvProgram *p, const char *name) {
  if (!name || !name[0]) {
    return NULL;
  }
  return ir_program_lookup_type(p->prog, name);
}

RiscvOp rv_load_op(int size, int is_unsigned) {
  switch (size) {
  case 1:
    return is_unsigned ? RISCV_OP_LBU : RISCV_OP_LB;
  case 2:
    return is_unsigned ? RISCV_OP_LHU : RISCV_OP_LH;
  case 4:
    return is_unsigned ? RISCV_OP_LWU : RISCV_OP_LW;
  default:
    return RISCV_OP_LD;
  }
}

RiscvOp rv_load_op_w(int size, int is_unsigned, int word) {
  if (size >= word) {
    return word == 8 ? RISCV_OP_LD : RISCV_OP_LW;
  }
  return rv_load_op(size, is_unsigned);
}

int rv_split(const RvProgram *p) { return p->word < RV_SLOT; }

RiscvOp rv_store_op(int size) {
  switch (size) {
  case 1:
    return RISCV_OP_SB;
  case 2:
    return RISCV_OP_SH;
  case 4:
    return RISCV_OP_SW;
  default:
    return RISCV_OP_SD;
  }
}

RiscvOp rv_word_load(const RvFunc *f) {
  return f->p->word == 8 ? RISCV_OP_LD : RISCV_OP_LW;
}

RiscvOp rv_word_store(const RvFunc *f) {
  return f->p->word == 8 ? RISCV_OP_SD : RISCV_OP_SW;
}

int rv_canonicalize(RvFunc *f, int rd, int rs, int bytes, int is_unsigned) {
  int shift = f->p->xlen - bytes * 8;
  if (bytes >= f->p->word) {
    return rd == rs || riscv_emit_i(f->e, RISCV_OP_ADDI, rd, rs, 0);
  }
  if (bytes == 4 && !is_unsigned) {
    return riscv_emit_i(f->e, RISCV_OP_ADDIW, rd, rs, 0);
  }
  if (bytes == 1 && is_unsigned) {
    return riscv_emit_i(f->e, RISCV_OP_ANDI, rd, rs, 255);
  }
  return riscv_emit_i(f->e, RISCV_OP_SLLI, rd, rs, shift) &&
         riscv_emit_i(f->e, is_unsigned ? RISCV_OP_SRLI : RISCV_OP_SRAI, rd,
                      rd, shift);
}

int rv_canonicalize_type(RvFunc *f, int rd, const MtlcType *type) {
  int is_unsigned = 0;
  int width;
  if (!type || rv_type_is_aggregate(type)) {
    return 1;
  }
  width = rv_scalar_width(type, f->p->word, &is_unsigned);
  if (width >= f->p->word) {
    return 1;
  }
  return rv_canonicalize(f, rd, rd, width, is_unsigned);
}

int rv_abi_extend(RvFunc *f, int rd, const MtlcType *type) {
  int is_unsigned = 0;
  int width;
  if (!type || rv_type_is_aggregate(type)) {
    return 1;
  }
  width = rv_scalar_width(type, f->p->word, &is_unsigned);
  if (width == 4 && f->p->xlen == 64) {
    return riscv_emit_i(f->e, RISCV_OP_ADDIW, rd, rd, 0);
  }
  return rv_canonicalize_type(f, rd, type);
}

static int rv_chunk(int remaining, int alignment, int word) {
  int chunk = word;
  while (chunk > remaining || chunk > alignment) {
    chunk /= 2;
  }
  return chunk < 1 ? 1 : chunk;
}

int rv_load_bytes(RvFunc *f, int rd, int base, int64_t offset, int bytes,
                  int alignment) {
  int pos = 0;
  if (rd == RV_AUX || base == RV_AUX || base == rd) {
    return rv_fail(f, "internal register conflict in a partial load");
  }
  while (pos < bytes) {
    int chunk = rv_chunk(bytes - pos, alignment, f->p->word);
    int target = pos == 0 ? rd : RV_AUX;
    if (!riscv_emit_load(f->e, rv_load_op_w(chunk, 1, f->p->word), target,
                         base, offset + pos)) {
      return 0;
    }
    if (pos > 0 &&
        (!riscv_emit_i(f->e, RISCV_OP_SLLI, RV_AUX, RV_AUX, pos * 8) ||
         !riscv_emit_r(f->e, RISCV_OP_OR, rd, rd, RV_AUX))) {
      return 0;
    }
    pos += chunk;
  }
  return 1;
}

int rv_store_bytes(RvFunc *f, int rs, int base, int64_t offset, int bytes,
                   int alignment) {
  int pos = 0;
  if (rs == RV_AUX || base == RV_AUX) {
    return rv_fail(f, "internal register conflict in a partial store");
  }
  while (pos < bytes) {
    int chunk = rv_chunk(bytes - pos, alignment, f->p->word);
    int source = rs;
    if (pos > 0) {
      if (!riscv_emit_i(f->e, RISCV_OP_SRLI, RV_AUX, rs, pos * 8)) {
        return 0;
      }
      source = RV_AUX;
    }
    if (!riscv_emit_store(f->e, rv_store_op(chunk), source, base,
                          offset + pos)) {
      return 0;
    }
    pos += chunk;
  }
  return 1;
}

static int rv_copy_unrolled(RvFunc *f, int bytes, int alignment) {
  int pos = 0;
  while (pos < bytes) {
    int chunk = rv_chunk(bytes - pos, alignment, f->p->word);
    if (!riscv_emit_load(f->e, rv_load_op_w(chunk, 1, f->p->word), RV_AUX,
                         RV_Q, pos) ||
        !riscv_emit_store(f->e, rv_store_op(chunk), RV_AUX, RV_P, pos)) {
      return 0;
    }
    pos += chunk;
  }
  return 1;
}

static int rv_copy_known(RvFunc *f, int bytes, int alignment) {
  int unit = rv_chunk(f->p->word, alignment, f->p->word);
  int count = bytes / unit;
  int loop;
  if (count <= 16) {
    return rv_copy_unrolled(f, bytes, alignment);
  }
  loop = riscv_new_label(f->e);
  if (loop < 0 || !riscv_emit_load_imm(f->e, RV_X, count) ||
      !riscv_bind_label(f->e, loop) ||
      !riscv_emit_load(f->e, rv_load_op_w(unit, 1, f->p->word), RV_AUX, RV_Q,
                       0) ||
      !riscv_emit_store(f->e, rv_store_op(unit), RV_AUX, RV_P, 0) ||
      !riscv_emit_i(f->e, RISCV_OP_ADDI, RV_Q, RV_Q, unit) ||
      !riscv_emit_i(f->e, RISCV_OP_ADDI, RV_P, RV_P, unit) ||
      !riscv_emit_i(f->e, RISCV_OP_ADDI, RV_X, RV_X, -1) ||
      !riscv_emit_branch(f->e, RISCV_OP_BNE, RV_X, RISCV_ZERO, loop)) {
    return 0;
  }
  return rv_copy_unrolled(f, bytes - count * unit, alignment);
}

int rv_copy(RvFunc *f, int bytes, int alignment) {
  int unit = rv_chunk(f->p->word, bytes, f->p->word);
  int slow;
  int done;
  if (bytes <= 0) {
    return 1;
  }
  if (alignment > 0 || unit == 1) {
    return rv_copy_known(f, bytes, alignment > 0 ? alignment : 1);
  }
  slow = riscv_new_label(f->e);
  done = riscv_new_label(f->e);
  return riscv_emit_r(f->e, RISCV_OP_OR, RV_AUX, RV_P, RV_Q) &&
         riscv_emit_i(f->e, RISCV_OP_ANDI, RV_AUX, RV_AUX, unit - 1) &&
         riscv_emit_branch(f->e, RISCV_OP_BNE, RV_AUX, RISCV_ZERO, slow) &&
         rv_copy_known(f, bytes, unit) && riscv_emit_jump(f->e, done) &&
         riscv_bind_label(f->e, slow) && rv_copy_known(f, bytes, 1) &&
         riscv_bind_label(f->e, done);
}
