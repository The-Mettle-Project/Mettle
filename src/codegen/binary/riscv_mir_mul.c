#include "codegen/binary/riscv_mir_opt.h"
#include "codegen/binary/riscv_core.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
  int first;
  int sign;
  int second;
  int steps;
} RmMulPlan;

static int rm_mul_log2(int64_t value) {
  int k = 0;
  if (value <= 0 || (value & (value - 1)) != 0) {
    return -1;
  }
  while (((int64_t)1 << k) != value) {
    k++;
  }
  return k;
}

static int rm_mul_plan(int64_t c, RmMulPlan *p) {
  int tail = 0;
  memset(p, 0, sizeof(*p));
  if (c < 2 || c > ((int64_t)1 << 30)) {
    return 0;
  }
  while (!(c & 1)) {
    c >>= 1;
    tail++;
  }
  p->second = tail;
  if (c == 1) {
    p->first = tail;
    p->second = 0;
    p->steps = 1;
    return 1;
  }
  if (rm_mul_log2(c - 1) > 0) {
    p->first = rm_mul_log2(c - 1);
    p->sign = 1;
  } else if (rm_mul_log2(c + 1) > 0) {
    p->first = rm_mul_log2(c + 1);
    p->sign = -1;
  } else {
    return 0;
  }
  p->steps = tail ? 3 : 2;
  return 1;
}

static RiscvOp rm_mul_op(int word, int which) {
  static const RiscvOp wide[3] = {RISCV_OP_SLLI, RISCV_OP_ADD, RISCV_OP_SUB};
  static const RiscvOp narrow[3] = {RISCV_OP_SLLIW, RISCV_OP_ADDW,
                                    RISCV_OP_SUBW};
  return word ? narrow[which] : wide[which];
}

static int rm_mul_bytes(const RmFunc *m, const RmMulPlan *p, int word,
                        int64_t c, int with_constant, int shifted) {
  RiscvEmit e;
  int bytes = -1;
  int ok;
  riscv_emit_init(&e, m->xlen);
  if (!shifted) {
    ok = (!with_constant || riscv_emit_load_imm(&e, 11, c)) &&
         riscv_emit_r(&e, word ? RISCV_OP_MULW : RISCV_OP_MUL, 10, 12, 11);
  } else {
    ok = riscv_emit_i(&e, rm_mul_op(word, 0), 10, 12, p->first);
    if (ok && p->sign) {
      ok = riscv_emit_r(&e, rm_mul_op(word, p->sign > 0 ? 1 : 2), 10, 10, 12);
    }
    if (ok && p->steps == 3) {
      ok = riscv_emit_i(&e, rm_mul_op(word, 0), 10, 10, p->second);
    }
  }
  if (ok && riscv_emit_finalize(&e)) {
    bytes = (int)e.code_size;
  }
  riscv_emit_free(&e);
  return bytes;
}

static int rm_mul_pays(const RmFunc *m, const RmMulPlan *p, int word,
                       int64_t c, int alone, int local) {
  long old_bytes = rm_mul_bytes(m, p, word, c, alone, 0);
  long new_bytes = rm_mul_bytes(m, p, word, c, alone, 1);
  long old_cycles = rm_core_cost(RISCV_COST_BASE) +
                    rm_core_cost(RISCV_COST_MUL) + (alone && local);
  long new_cycles = p->steps;
  if (old_bytes < 0 || new_bytes < 0) {
    return 0;
  }
  switch (rm_objective()) {
  case RM_OBJECTIVE_SIZE:
    return new_bytes < old_bytes ||
           (new_bytes == old_bytes && new_cycles <= old_cycles);
  case RM_OBJECTIVE_SPEED:
    return new_cycles < old_cycles ||
           (new_cycles == old_cycles && new_bytes <= old_bytes);
  default:
    return new_bytes * new_cycles <= old_bytes * old_cycles;
  }
}

static void rm_mul_put(RmInst *out, int *n, RiscvOp op, int rd, int rs1,
                       int rs2, int64_t imm) {
  rm_fill(&out[(*n)++], RM_OP, op, rd, rs1, rs2, imm, RM_NONE);
}

static int rm_mul_expand(RmFunc *m, const RmInst *in, int x,
                         const RmMulPlan *p, RmInst *out) {
  int word = in->op == RISCV_OP_MULW;
  int n = 0;
  int shifted = p->steps == 1 ? in->rd : rm_vreg(m);
  int summed = p->steps == 3 ? rm_vreg(m) : in->rd;
  rm_mul_put(out, &n, rm_mul_op(word, 0), shifted, x, RM_NONE, p->first);
  if (p->sign) {
    rm_mul_put(out, &n, rm_mul_op(word, p->sign > 0 ? 1 : 2), summed, shifted,
               x, 0);
  }
  if (p->steps == 3) {
    rm_mul_put(out, &n, rm_mul_op(word, 0), in->rd, summed, RM_NONE,
               p->second);
  }
  return n;
}

#define RM_NAF_MAX 40
#define RM_SOFT_BASE 30
#define RM_SOFT_NIBBLE 18

typedef struct {
  int count;
  int pos[RM_NAF_MAX];
  int neg[RM_NAF_MAX];
} RmNaf;

static void rm_naf(uint64_t c, int bits, RmNaf *n) {
  int i;
  n->count = 0;
  for (i = 0; i < bits && c; i++, c >>= 1) {
    if (c & 1) {
      int neg = (c & 3) == 3;
      c = neg ? c + 1 : c - 1;
      n->pos[n->count] = i;
      n->neg[n->count++] = neg;
    }
  }
}

static int rm_naf_emit(RiscvEmit *e, const RmNaf *n) {
  int top = n->count - 1;
  int ok = !n->neg[top] ||
           riscv_emit_r(e, RISCV_OP_SUB, 10, RISCV_ZERO, 12);
  int k;
  for (k = top - 1; ok && k >= 0; k--) {
    ok = riscv_emit_i(e, RISCV_OP_SLLI, 10, 10, n->pos[k + 1] - n->pos[k]) &&
         riscv_emit_r(e, n->neg[k] ? RISCV_OP_SUB : RISCV_OP_ADD, 10, 10, 12);
  }
  return ok && (n->pos[0] == 0 ||
                riscv_emit_i(e, RISCV_OP_SLLI, 10, 10, n->pos[0]));
}

static int rm_naf_steps(const RmNaf *n) {
  return n->neg[n->count - 1] + 2 * (n->count - 1) + (n->pos[0] > 0);
}

static long rm_soft_bytes(const RmFunc *m, const RmNaf *n, int64_t c,
                          int with_constant) {
  RiscvEmit e;
  long bytes = -1;
  int ok;
  riscv_emit_init(&e, m->xlen);
  if (!n) {
    ok = (!with_constant || riscv_emit_load_imm(&e, 11, c)) &&
         riscv_emit_i(&e, RISCV_OP_ADDI, 10, 12, 0) &&
         riscv_emit_i(&e, RISCV_OP_ADDI, 13, 10, 0);
  } else {
    ok = rm_naf_emit(&e, n);
  }
  if (ok && riscv_emit_finalize(&e)) {
    bytes = (long)e.code_size + (n ? 0 : 4);
  }
  riscv_emit_free(&e);
  return bytes;
}

static int rm_soft_pays(const RmFunc *m, const RmNaf *n, int64_t c,
                        int alone) {
  uint64_t u = m->xlen == 64 ? (uint64_t)c : (uint32_t)c;
  long old_bytes = rm_soft_bytes(m, NULL, c, alone);
  long new_bytes = rm_soft_bytes(m, n, c, 0);
  long old_cycles = RM_SOFT_BASE;
  long new_cycles = rm_naf_steps(n);
  for (; u; u >>= 4) {
    old_cycles += RM_SOFT_NIBBLE;
  }
  if (old_bytes < 0 || new_bytes < 0) {
    return 0;
  }
  switch (rm_objective()) {
  case RM_OBJECTIVE_SIZE:
    return new_bytes < old_bytes ||
           (new_bytes == old_bytes && new_cycles <= old_cycles);
  case RM_OBJECTIVE_SPEED:
    return new_cycles < old_cycles ||
           (new_cycles == old_cycles && new_bytes <= old_bytes);
  default:
    return new_bytes * new_cycles <= old_bytes * old_cycles;
  }
}

static int rm_soft_expand(RmFunc *m, const RmInst *in, int x, const RmNaf *n,
                          RmInst *out) {
  int top = n->count - 1;
  int acc = x;
  int made = 0;
  int k;
  if (n->neg[top]) {
    int next = rm_vreg(m);
    rm_mul_put(out, &made, RISCV_OP_SUB, next, RISCV_ZERO, x, 0);
    acc = next;
  }
  for (k = top - 1; k >= 0; k--) {
    int shifted = rm_vreg(m);
    int summed = rm_vreg(m);
    rm_mul_put(out, &made, RISCV_OP_SLLI, shifted, acc, RM_NONE,
               n->pos[k + 1] - n->pos[k]);
    rm_mul_put(out, &made, n->neg[k] ? RISCV_OP_SUB : RISCV_OP_ADD, summed,
               shifted, x, 0);
    acc = summed;
  }
  if (n->pos[0] > 0) {
    rm_mul_put(out, &made, RISCV_OP_SLLI, in->rd, acc, RM_NONE, n->pos[0]);
  } else if (made > 0) {
    out[made - 1].rd = in->rd;
  } else {
    rm_fill(&out[made++], RM_MV, RISCV_OP_INVALID, in->rd, x, RM_NONE, 0,
            RM_NONE);
  }
  return made;
}

static int rm_soft_try(RmFunc *m, const RmInst *in, int x, int64_t c,
                       int alone, RmInst *out) {
  RmNaf n;
  rm_naf(m->xlen == 64 ? (uint64_t)c : (uint32_t)c, m->xlen, &n);
  if (n.count == 0 || in->op != RISCV_OP_MUL ||
      !rm_soft_pays(m, &n, c, alone)) {
    return 0;
  }
  return rm_soft_expand(m, in, x, &n, out);
}

static int rm_mul_constant(const RmDefs *d, int reg, int64_t *c) {
  const RmInst *def = rm_single_def(d, reg);
  if (!def || def->kind != RM_LI || (def->flags & RM_F_VOLATILE)) {
    return 0;
  }
  *c = def->imm;
  return 1;
}

static int rm_mul_local(const RmFunc *m, const RmDefs *d, int at, int reg) {
  int def = d->def_at[reg - RM_VREG0];
  int i;
  if (def > at) {
    return 0;
  }
  for (i = def; i < at; i++) {
    if (m->code[i].kind == RM_LABEL || rm_ends_block(&m->code[i])) {
      return 0;
    }
  }
  return 1;
}

static int rm_mul_try(RmFunc *m, const RmDefs *d, int at, RmInst *out) {
  const RmInst *in = &m->code[at];
  RmMulPlan p;
  int64_t c;
  int x;
  int k;
  if (in->kind != RM_OP || (in->flags & RM_F_DEAD) ||
      (in->op != RISCV_OP_MUL && in->op != RISCV_OP_MULW) ||
      !rm_is_vreg(in->rd)) {
    return 0;
  }
  if (rm_mul_constant(d, in->rs2, &c)) {
    x = in->rs1;
    k = in->rs2;
  } else if (rm_mul_constant(d, in->rs1, &c)) {
    x = in->rs2;
    k = in->rs1;
  } else {
    return 0;
  }
  if (rm_soft_mul()) {
    return rm_is_vreg(x) ? rm_soft_try(m, in, x, c, d->uses[k - RM_VREG0] == 1,
                                       out)
                         : 0;
  }
  if (!rm_is_vreg(x) || !rm_mul_plan(c, &p) ||
      !rm_mul_pays(m, &p, in->op == RISCV_OP_MULW, c,
                   d->uses[k - RM_VREG0] == 1, rm_mul_local(m, d, at, k))) {
    return 0;
  }
  return rm_mul_expand(m, in, x, &p, out);
}

int rm_multiply_by_constants(RmFunc *m) {
  RmDefs d;
  RmInst *out;
  int cap = m->count * 3 + 8;
  int changed = 0;
  int n = 0;
  int i;
  for (i = 0; rm_soft_mul() && i < m->count; i++) {
    cap += m->code[i].kind == RM_OP && m->code[i].op == RISCV_OP_MUL
               ? RM_NAF_MAX * 2
               : 0;
  }
  if (!rm_defs_build(m, &d)) {
    return 0;
  }
  out = malloc((size_t)cap * sizeof(*out));
  for (i = 0; out && i < m->count; i++) {
    int made = rm_mul_try(m, &d, i, out + n);
    if (made > 0) {
      n += made;
      changed = 1;
    } else {
      out[n++] = m->code[i];
    }
  }
  rm_defs_free(&d);
  if (!out || !changed || m->failed) {
    free(out);
    return 0;
  }
  free(m->code);
  m->code = out;
  m->cap = cap;
  m->count = n;
  return 1;
}
