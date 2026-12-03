#include "codegen/binary/riscv_mir_opt.h"

#include <stdlib.h>
#include <string.h>

#define RM_SOFT_REACH 64
#define RM_SOFT_GROWTH 7

typedef struct {
  RmFunc *m;
  RmInst *out;
  int n;
  int cap;
  int *carry;
} RmSoft;

static int rm_soft_kind_of(const RmInst *in, int *second) {
  if (in->kind != RM_OP || (in->flags & RM_F_DEAD)) {
    return -1;
  }
  return rv_soft_kind((RiscvOp)in->op, second);
}

static int rm_soft_high(int kind) {
  return kind == RV_SOFT_MULHU || kind == RV_SOFT_MULH ||
         kind == RV_SOFT_MULHSU;
}

static const RmInst *rm_soft_joined(const RmInst *a, const RmInst *b,
                                    int *kind) {
  int sa = 0;
  int sb = 0;
  int ka = rm_soft_kind_of(a, &sa);
  int kb = rm_soft_kind_of(b, &sb);
  int straight = a->rs1 == b->rs1 && a->rs2 == b->rs2;
  int crossed = a->rs1 == b->rs2 && a->rs2 == b->rs1;
  if (ka < 0 || kb < 0 || sa == sb) {
    return NULL;
  }
  if (ka == kb) {
    *kind = ka;
    return straight ? a : NULL;
  }
  if (ka == RV_SOFT_MUL && rm_soft_high(kb) && (straight || crossed)) {
    *kind = kb;
    return b;
  }
  if (kb == RV_SOFT_MUL && rm_soft_high(ka) && (straight || crossed)) {
    *kind = ka;
    return a;
  }
  return NULL;
}

static int rm_soft_writes(const RmInst *in, int x, int y) {
  int regs[40];
  int n = rm_defs(in, regs);
  int k;
  for (k = 0; k < n; k++) {
    if (regs[k] == x || regs[k] == y) {
      return 1;
    }
  }
  return 0;
}

static int rm_soft_partner(const RmSoft *s, int at) {
  const RmFunc *m = s->m;
  const RmInst *a = &m->code[at];
  int kind;
  int j;
  if (rm_soft_writes(a, a->rs1, a->rs2)) {
    return -1;
  }
  for (j = at + 1; j < m->count && j <= at + RM_SOFT_REACH; j++) {
    const RmInst *b = &m->code[j];
    if (b->kind == RM_LABEL || rm_ends_block(b) || b->kind == RM_TABLE) {
      return -1;
    }
    if (s->carry[j] == RM_NONE && rm_soft_joined(a, b, &kind)) {
      return j;
    }
    if (rm_soft_writes(b, a->rs1, a->rs2)) {
      return -1;
    }
  }
  return -1;
}

static RmInst *rm_soft_put(RmSoft *s) {
  if (s->n >= s->cap) {
    int cap = s->cap * 2 + 16;
    RmInst *grown = realloc(s->out, (size_t)cap * sizeof(*grown));
    if (!grown) {
      s->m->failed = 1;
      return NULL;
    }
    s->out = grown;
    s->cap = cap;
  }
  return &s->out[s->n++];
}

static int rm_soft_mv(RmSoft *s, int rd, int rs) {
  RmInst *in = rm_soft_put(s);
  if (!in) {
    return 0;
  }
  if (rs == RISCV_ZERO) {
    rm_fill(in, RM_LI, RISCV_OP_INVALID, rd, RM_NONE, RM_NONE, 0, RM_NONE);
  } else {
    rm_fill(in, RM_MV, RISCV_OP_INVALID, rd, rs, RM_NONE, 0, RM_NONE);
  }
  return 1;
}

static int rm_soft_arg(RmSoft *s, int reg, int *out) {
  *out = reg;
  if (rm_is_vreg(reg) || reg == RISCV_ZERO) {
    return 1;
  }
  *out = rm_vreg(s->m);
  return *out != RM_NONE && rm_soft_mv(s, *out, reg);
}

static int rm_soft_call(RmSoft *s, int kind, const RmInst *lead) {
  RmInst *call;
  int x;
  int y;
  if (!rm_soft_arg(s, lead->rs1, &x) || !rm_soft_arg(s, lead->rs2, &y) ||
      !rm_soft_mv(s, RISCV_A0, x) || !rm_soft_mv(s, RISCV_A1, y)) {
    return 0;
  }
  call = rm_soft_put(s);
  if (!call) {
    return 0;
  }
  rm_fill(call, RM_CALL, RISCV_OP_INVALID, RM_NONE, RM_NONE, RM_NONE, 0,
          RM_NONE);
  call->use_mask = (1u << RISCV_A0) | (1u << RISCV_A1);
  call->def_mask = call->use_mask | (1u << RISCV_RA);
  call->sym = rv_soft_name(kind);
  call->flags = RM_F_ROUTINE;
  return 1;
}

static int rm_soft_result(int second) { return second ? RISCV_A1 : RISCV_A0; }

static int rm_soft_one(RmSoft *s, int at) {
  const RmInst *a = &s->m->code[at];
  int second = 0;
  int kind = rm_soft_kind_of(a, &second);
  int j;
  const RmInst *lead;
  int other = 0;
  int fused = kind;
  if (s->carry[at] != RM_NONE) {
    return rm_soft_mv(s, a->rd, s->carry[at]);
  }
  j = rm_soft_partner(s, at);
  lead = j < 0 ? a : rm_soft_joined(a, &s->m->code[j], &fused);
  if (!rm_soft_call(s, fused, lead) ||
      !rm_soft_mv(s, a->rd, rm_soft_result(second))) {
    return 0;
  }
  if (j < 0) {
    return 1;
  }
  rm_soft_kind_of(&s->m->code[j], &other);
  s->carry[j] = rm_vreg(s->m);
  return s->carry[j] != RM_NONE &&
         rm_soft_mv(s, s->carry[j], rm_soft_result(other));
}

static int rm_soft_count(const RmFunc *m) {
  int count = 0;
  int i;
  for (i = 0; i < m->count; i++) {
    count += rm_soft_kind_of(&m->code[i], NULL) >= 0;
  }
  return count;
}

int rm_soft_calls(RmFunc *m) {
  RmSoft s;
  int count;
  int i;
  int ok = 1;
  if (!rm_soft() || m->failed) {
    return !m->failed;
  }
  count = rm_soft_count(m);
  if (count == 0) {
    return 1;
  }
  memset(&s, 0, sizeof(s));
  s.m = m;
  s.cap = m->count + count * RM_SOFT_GROWTH + 8;
  s.out = malloc((size_t)s.cap * sizeof(*s.out));
  s.carry = malloc((size_t)m->count * sizeof(*s.carry));
  for (i = 0; s.carry && i < m->count; i++) {
    s.carry[i] = RM_NONE;
  }
  for (i = 0; ok && s.out && s.carry && i < m->count; i++) {
    RmInst *copy;
    if (rm_soft_kind_of(&m->code[i], NULL) >= 0) {
      ok = rm_soft_one(&s, i);
      continue;
    }
    copy = rm_soft_put(&s);
    ok = copy != NULL;
    if (copy) {
      *copy = m->code[i];
    }
  }
  free(s.carry);
  if (!ok || !s.out || !s.carry || m->failed) {
    free(s.out);
    m->failed = 1;
    return 0;
  }
  free(m->code);
  m->code = s.out;
  m->cap = s.cap;
  m->count = s.n;
  return 1;
}
