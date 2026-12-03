#include "codegen/binary/riscv_mir_opt.h"

#include <stdlib.h>
#include <string.h>

#define RM_SINK_SHIFT 12

static int rm_sink_fits(int64_t v) { return v >= -2048 && v <= 2047; }

static RmInst *rm_sink_def(RmDefs *d, int reg) {
  const RmInst *def;
  if (!rm_is_vreg(reg) || d->uses[reg - RM_VREG0] != 1) {
    return NULL;
  }
  def = rm_single_def(d, reg);
  return def && def->kind == RM_OP && !(def->flags & RM_F_DEAD)
             ? (RmInst *)def
             : NULL;
}

static int rm_sink_changing(const RmDefs *d, int reg) {
  return rm_is_vreg(reg) && d->defs[reg - RM_VREG0] > 1;
}

static int rm_sink_step(const RmDefs *d, const RmInst *in, int reg) {
  const RmInst *add = in;
  if (in->kind == RM_MV) {
    add = rm_single_def(d, in->rs1);
  } else if (in->rd != reg) {
    return 0;
  }
  return add && add->kind == RM_OP && add->rs1 == reg && add->imm != 0 &&
         (add->op == RISCV_OP_ADDI || add->op == RISCV_OP_ADDIW);
}

static int rm_sink_counter(const RmDefs *d, int reg) {
  const RmFunc *m = d->m;
  int steps = 0;
  int i;
  if (!rm_sink_changing(d, reg)) {
    return 0;
  }
  for (i = 0; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    int regs[40];
    int n = (in->flags & RM_F_DEAD) ? 0 : rm_defs(in, regs);
    int k;
    for (k = 0; k < n; k++) {
      if (regs[k] != reg) {
        continue;
      }
      if (rm_sink_step(d, in, reg)) {
        steps++;
      } else if (in->kind != RM_LI && in->kind != RM_MV) {
        return 0;
      }
    }
  }
  return steps == 1;
}

static int rm_sink_one(RmDefs *d, RmInst *shift) {
  RmInst *mask;
  RmInst *offset;
  int s = (int)shift->imm;
  int64_t m;
  if (shift->kind != RM_OP || shift->op != RISCV_OP_SLLI || s <= 0 ||
      s > RM_SINK_SHIFT) {
    return 0;
  }
  mask = rm_sink_def(d, shift->rs1);
  if (!mask || mask->op != RISCV_OP_ANDI) {
    return 0;
  }
  m = (int64_t)((uint64_t)mask->imm << s);
  offset = rm_sink_def(d, mask->rs1);
  if (!rm_sink_fits(m)) {
    return 0;
  }
  if (offset && offset->op == RISCV_OP_ADDI &&
      rm_sink_counter(d, offset->rs1) &&
      rm_sink_fits((int64_t)((uint64_t)offset->imm << s))) {
    int64_t c = (int64_t)((uint64_t)offset->imm << s);
    rm_fill(offset, RM_OP, RISCV_OP_SLLI, offset->rd, offset->rs1, RM_NONE, s,
            RM_NONE);
    rm_fill(mask, RM_OP, RISCV_OP_ADDI, mask->rd, offset->rd, RM_NONE, c,
            RM_NONE);
  } else if (rm_sink_counter(d, mask->rs1)) {
    rm_fill(mask, RM_OP, RISCV_OP_SLLI, mask->rd, mask->rs1, RM_NONE, s,
            RM_NONE);
  } else {
    return 0;
  }
  rm_fill(shift, RM_OP, RISCV_OP_ANDI, shift->rd, mask->rd, RM_NONE, m,
          RM_NONE);
  return 1;
}

static int rm_sink_untouched(const RmFunc *m, int from, int to, int reg) {
  int i;
  for (i = from + 1; i < to; i++) {
    const RmInst *in = &m->code[i];
    int regs[40];
    int n = rm_defs(in, regs);
    int k;
    if (in->kind == RM_LABEL || rm_ends_block(in)) {
      return 0;
    }
    for (k = 0; k < n; k++) {
      if (regs[k] == reg) {
        return 0;
      }
    }
  }
  return 1;
}

static int rm_factor_mask(RmDefs *d, RmInst *in) {
  RmFunc *m = d->m;
  RmInst *a;
  RmInst *b;
  RmInst *first;
  RmInst *second;
  int64_t mask;
  if (in->kind != RM_OP ||
      (in->op != RISCV_OP_XOR && in->op != RISCV_OP_OR &&
       in->op != RISCV_OP_AND) ||
      in->rs1 == in->rs2) {
    return 0;
  }
  a = rm_sink_def(d, in->rs1);
  b = rm_sink_def(d, in->rs2);
  if (!a || !b || a->op != RISCV_OP_ANDI || b->op != RISCV_OP_ANDI ||
      a->imm != b->imm || a == b) {
    return 0;
  }
  mask = a->imm;
  first = a < b ? a : b;
  second = a < b ? b : a;
  if (!rm_sink_untouched(m, (int)(first - m->code), (int)(second - m->code),
                         first->rs1)) {
    return 0;
  }
  rm_fill(second, RM_OP, (RiscvOp)in->op, second->rd, first->rs1, second->rs1,
          0, RM_NONE);
  first->flags |= RM_F_DEAD;
  rm_fill(in, RM_OP, RISCV_OP_ANDI, in->rd, second->rd, RM_NONE, mask,
          RM_NONE);
  return 1;
}

int rm_sink_shifts(RmFunc *m) {
  RmDefs d;
  int changed = 0;
  int i;
  if (!rm_defs_build(m, &d)) {
    return 0;
  }
  for (i = 0; rm_objective() != RM_OBJECTIVE_SIZE && i < m->count; i++) {
    changed |= rm_sink_one(&d, &m->code[i]);
  }
  rm_defs_free(&d);
  if (rm_pass_skipped("masks") || !rm_defs_build(m, &d)) {
    return changed;
  }
  for (i = 0; i < m->count; i++) {
    int done = rm_factor_mask(&d, &m->code[i]);
    changed |= done;
    if (done) {
      rm_defs_free(&d);
      rm_compact(m);
      if (!rm_defs_build(m, &d)) {
        return changed;
      }
    }
  }
  rm_defs_free(&d);
  return changed;
}

static int rm_operand_constant(const RmDefs *d, const RmInst *in, int64_t *c) {
  const RmInst *def;
  if (in->op == RISCV_OP_XORI || in->op == RISCV_OP_ORI) {
    *c = in->imm;
    return 1;
  }
  if (in->op != RISCV_OP_XOR && in->op != RISCV_OP_OR) {
    return 0;
  }
  def = rm_is_vreg(in->rs2) ? rm_single_def(d, in->rs2) : NULL;
  if (!def || def->kind != RM_LI) {
    return 0;
  }
  *c = def->imm;
  return 1;
}

static int rm_or_disjoint(const RmFunc *m, const unsigned char *zeros,
                          const RmInst *in, int64_t c) {
  int free_bits;
  uint64_t low;
  if (!rm_is_vreg(in->rs1) ||
      (in->op != RISCV_OP_OR && in->op != RISCV_OP_ORI)) {
    return 0;
  }
  if (m->xlen == 32) {
    c = (int64_t)(int32_t)c;
  }
  free_bits = 64 - zeros[in->rs1 - RM_VREG0];
  if (free_bits <= 0) {
    return 1;
  }
  low = free_bits >= 64 ? ~(uint64_t)0 : (((uint64_t)1 << free_bits) - 1);
  return ((uint64_t)c & low) == 0;
}

static int rm_merge_one(RmFunc *m, RmDefs *d, const unsigned char *zeros,
                        RmInst *in) {
  RmInst *first;
  int64_t a = 0;
  int64_t b = 0;
  int64_t c;
  int src;
  int r;
  if (in->kind != RM_OP || !rm_operand_constant(d, in, &b) ||
      (in->op != RISCV_OP_XOR && in->op != RISCV_OP_XORI &&
       !rm_or_disjoint(m, zeros, in, b))) {
    return 0;
  }
  first = rm_sink_def(d, in->rs1);
  if (!first || !rm_operand_constant(d, first, &a) ||
      (first->op != RISCV_OP_XOR && first->op != RISCV_OP_XORI) ||
      !rm_is_vreg(first->rs1) ||
      !rm_sink_untouched(m, (int)(first - m->code), (int)(in - m->code),
                         first->rs1)) {
    return 0;
  }
  src = first->rs1;
  c = m->xlen == 32 ? (int64_t)(int32_t)(a ^ b) : (a ^ b);
  if (c >= -2048 && c <= 2047) {
    rm_fill(in, RM_OP, RISCV_OP_XORI, in->rd, src, RM_NONE, c, RM_NONE);
    first->flags |= RM_F_DEAD;
    return 1;
  }
  r = rm_vreg(m);
  if (r == RM_NONE) {
    return 0;
  }
  rm_fill(first, RM_LI, RISCV_OP_INVALID, r, RM_NONE, RM_NONE, c, RM_NONE);
  rm_fill(in, RM_OP, RISCV_OP_XOR, in->rd, src, r, 0, RM_NONE);
  return 1;
}

int rm_merge_constants(RmFunc *m) {
  RmDefs d;
  unsigned char *zeros;
  unsigned char *signs;
  size_t n = (size_t)(m->nvreg - RM_VREG0) + 1;
  int changed = 0;
  int i;
  if (rm_pass_skipped("merge") || !rm_defs_build(m, &d)) {
    return 0;
  }
  zeros = calloc(n, 1);
  signs = calloc(n, 1);
  if (zeros && signs && !rm_known_bits(m, &d, zeros, signs)) {
    memset(zeros, 0, n);
  }
  for (i = 0; zeros && signs && i < m->count; i++) {
    if (rm_merge_one(m, &d, zeros, &m->code[i])) {
      changed = 1;
      break;
    }
  }
  free(zeros);
  free(signs);
  rm_defs_free(&d);
  rm_compact(m);
  return changed;
}
