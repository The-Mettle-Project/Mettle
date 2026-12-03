#include "codegen/binary/riscv_mir_opt.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
  RmFunc *m;
  RmInst *out;
  int count;
  int cap;
  int failed;
  unsigned char *zeros;
  unsigned char *signs;
  int known;
} RmDiv;

typedef struct {
  uint64_t value;
  int carry;
  int shift;
} RmMagic;

static RmInst *rm_div_push(RmDiv *v) {
  if (v->count >= v->cap) {
    int cap = v->cap * 2 + 16;
    RmInst *grown = realloc(v->out, (size_t)cap * sizeof(*grown));
    if (!grown) {
      v->failed = 1;
      return NULL;
    }
    v->out = grown;
    v->cap = cap;
  }
  return &v->out[v->count++];
}

static int rm_div_emit(RmDiv *v, RmKind kind, RiscvOp op, int rs1, int rs2,
                       int64_t imm) {
  RmInst *in = rm_div_push(v);
  int rd = rm_vreg(v->m);
  if (!in || rd == RM_NONE) {
    v->failed = 1;
    return RISCV_ZERO;
  }
  rm_fill(in, kind, op, rd, rs1, rs2, imm, RM_NONE);
  return rd;
}

static int rm_div_r(RmDiv *v, RiscvOp op, int a, int b) {
  return rm_div_emit(v, RM_OP, op, a, b, 0);
}

static int rm_div_i(RmDiv *v, RiscvOp op, int a, int64_t imm) {
  return rm_div_emit(v, RM_OP, op, a, RM_NONE, imm);
}

static int rm_div_li(RmDiv *v, int64_t imm) {
  if (v->m->xlen == 32) {
    imm = (int64_t)(int32_t)(uint32_t)imm;
  }
  return rm_div_emit(v, RM_LI, RISCV_OP_INVALID, RM_NONE, RM_NONE, imm);
}

static void rm_div_into(RmDiv *v, int rd) {
  if (!v->failed && v->count > 0) {
    v->out[v->count - 1].rd = rd;
  }
}

static int rm_log2_exact(uint64_t d) {
  int k = 0;
  if (!d || (d & (d - 1))) {
    return -1;
  }
  while (!(d & 1)) {
    d >>= 1;
    k++;
  }
  return k;
}

static void rm_power_over(int p, uint64_t d, RmMagic *q, uint64_t *rest) {
  uint64_t quotient = 0;
  uint64_t rem = 0;
  int carry = 0;
  int i;
  for (i = p; i >= 0; i--) {
    int top = (int)(rem >> 63);
    int bit;
    rem = (rem << 1) | (i == p ? 1u : 0u);
    bit = top || rem >= d;
    if (bit) {
      rem -= d;
    }
    carry |= (int)(quotient >> 63);
    quotient = (quotient << 1) | (uint64_t)bit;
  }
  q->value = quotient;
  q->carry = carry;
  *rest = rem;
}

static int rm_find_magic_from(uint64_t d, int bits, int strict, int least,
                              RmMagic *magic) {
  int p;
  for (p = bits > least ? bits : least; p <= bits + 64 && p <= 127; p++) {
    uint64_t rest;
    int slack = p - bits;
    uint64_t room = slack >= 64 ? ~(uint64_t)0 : ((uint64_t)1 << slack);
    rm_power_over(p, d, magic, &rest);
    if (slack >= 64 || d - rest < room || (!strict && d - rest == room)) {
      magic->shift = p;
      magic->value += 1;
      if (magic->value == 0) {
        magic->carry += 1;
      }
      return 1;
    }
  }
  return 0;
}

static int rm_find_magic(uint64_t d, int bits, int strict, RmMagic *magic) {
  return rm_find_magic_from(d, bits, strict, 0, magic);
}

static int rm_div_zeros(const RmDiv *v, int reg) {
  if (reg == RISCV_ZERO) {
    return 64;
  }
  return v->known && rm_is_vreg(reg) ? v->zeros[reg - RM_VREG0] : 0;
}

static int rm_div_signs(const RmDiv *v, int reg) {
  if (reg == RISCV_ZERO) {
    return 64;
  }
  return v->known && rm_is_vreg(reg) ? v->signs[reg - RM_VREG0] : 1;
}

static int rm_unsigned_small(RmDiv *v, int n, uint64_t d, int bits) {
  RmMagic magic;
  int clean = rm_div_zeros(v, n) >= 32;
  int wide;
  int b;
  int t;
  int c;
  if (!rm_find_magic(d, bits, 0, &magic) || magic.carry ||
      magic.shift > 63) {
    return RM_NONE;
  }
  if (clean && (magic.value >> (64 - bits)) == 0) {
    c = rm_div_li(v, (int64_t)magic.value);
    t = rm_div_r(v, RISCV_OP_MUL, n, c);
    return rm_div_i(v, RISCV_OP_SRLI, t, magic.shift);
  }
  wide = (magic.value >> 32) != 0;
  b = wide ? 31 : 32;
  if ((magic.value >> 33) || magic.shift - 32 + b < 0 ||
      magic.shift - 32 + b > 63) {
    return RM_NONE;
  }
  t = rm_div_i(v, RISCV_OP_SLLI, n, 32);
  c = rm_div_li(v, (int64_t)(magic.value << b));
  t = rm_div_r(v, RISCV_OP_MULHU, t, c);
  return rm_div_i(v, RISCV_OP_SRLI, t, magic.shift - 32 + b);
}

static int rm_unsigned_wide(RmDiv *v, int n, uint64_t d) {
  RmMagic magic;
  int h;
  int t;
  if (!rm_find_magic(d, 64, 0, &magic) || magic.carry > 1) {
    return RM_NONE;
  }
  t = rm_div_li(v, (int64_t)magic.value);
  h = rm_div_r(v, RISCV_OP_MULHU, n, t);
  if (!magic.carry) {
    return magic.shift == 64 ? h
                             : rm_div_i(v, RISCV_OP_SRLI, h, magic.shift - 64);
  }
  t = rm_div_r(v, RISCV_OP_SUB, n, h);
  t = rm_div_i(v, RISCV_OP_SRLI, t, 1);
  t = rm_div_r(v, RISCV_OP_ADD, t, h);
  return rm_div_i(v, RISCV_OP_SRLI, t, magic.shift - 65);
}

static int rm_low_bits(RmDiv *v, int n, int k) {
  int width = v->m->xlen;
  int t;
  if (k <= 11) {
    return rm_div_i(v, RISCV_OP_ANDI, n, ((int64_t)1 << k) - 1);
  }
  t = rm_div_i(v, RISCV_OP_SLLI, n, width - k);
  return rm_div_i(v, RISCV_OP_SRLI, t, width - k);
}

static int rm_shift_down(RmDiv *v, RiscvOp op, int value, int amount) {
  return amount > 0 ? rm_div_i(v, op, value, amount) : value;
}

static int rm_narrow_unsigned(RmDiv *v, int n, uint64_t d) {
  RmMagic magic;
  int zeros = rm_div_zeros(v, n);
  int h;
  int t;
  if (!rm_find_magic_from(d, zeros > 32 ? 64 - zeros : 32, 0, 32, &magic) ||
      magic.carry ||
      (magic.value >> 33) || magic.shift > 63) {
    return RM_NONE;
  }
  t = rm_div_li(v, (int64_t)magic.value);
  h = rm_div_r(v, RISCV_OP_MULHU, n, t);
  if (!(magic.value >> 32)) {
    return rm_shift_down(v, RISCV_OP_SRLI, h, magic.shift - 32);
  }
  t = rm_div_r(v, RISCV_OP_SUB, n, h);
  t = rm_div_i(v, RISCV_OP_SRLI, t, 1);
  t = rm_div_r(v, RISCV_OP_ADD, t, h);
  return rm_shift_down(v, RISCV_OP_SRLI, t, magic.shift - 33);
}

static int rm_narrow_signed(RmDiv *v, int n, uint64_t d) {
  RmMagic magic;
  int h;
  int t;
  if (!rm_find_magic_from(d, 31, 1, 32, &magic) || magic.carry ||
      (magic.value >> 32) || magic.shift > 62) {
    return RM_NONE;
  }
  t = rm_div_li(v, (int64_t)magic.value);
  h = rm_div_r(v, RISCV_OP_MULH, n, t);
  if (magic.value >> 31) {
    h = rm_div_r(v, RISCV_OP_ADD, h, n);
  }
  h = rm_shift_down(v, RISCV_OP_SRAI, h, magic.shift - 32);
  t = rm_div_i(v, RISCV_OP_SRLI, n, 31);
  return rm_div_r(v, RISCV_OP_ADD, h, t);
}

static int rm_unsigned_quotient(RmDiv *v, int n, uint64_t d, int word) {
  int k = rm_log2_exact(d);
  int zeros = rm_div_zeros(v, n);
  if (k >= 0) {
    return rm_div_i(v, word ? RISCV_OP_SRLIW : RISCV_OP_SRLI, n, k);
  }
  if (v->m->xlen == 32) {
    return rm_narrow_unsigned(v, n, d);
  }
  if (word || zeros >= 32) {
    int bits = zeros >= 32 ? 64 - zeros : 32;
    return d >> 31 ? RM_NONE : rm_unsigned_small(v, n, d, bits < 1 ? 1 : bits);
  }
  return rm_unsigned_wide(v, n, d);
}

static int rm_signed_power(RmDiv *v, int n, int k, int word) {
  RiscvOp sra = word ? RISCV_OP_SRAIW : RISCV_OP_SRAI;
  RiscvOp srl = word ? RISCV_OP_SRLIW : RISCV_OP_SRLI;
  RiscvOp add = word ? RISCV_OP_ADDW : RISCV_OP_ADD;
  int width = word ? 32 : v->m->xlen;
  int bias;
  if (k == 1) {
    bias = rm_div_i(v, srl, n, width - 1);
  } else {
    bias = rm_div_i(v, sra, n, width - 1);
    bias = rm_div_i(v, srl, bias, width - k);
  }
  bias = rm_div_r(v, add, n, bias);
  return rm_div_i(v, sra, bias, k);
}

static int rm_signed_word(RmDiv *v, int n, uint64_t d) {
  RmMagic magic;
  int t;
  int c;
  int sign;
  if (!rm_find_magic(d, 31, 1, &magic) || magic.carry ||
      (magic.value >> 32) || magic.shift > 62) {
    return RM_NONE;
  }
  if (rm_div_signs(v, n) < 33) {
    n = rm_div_i(v, RISCV_OP_ADDIW, n, 0);
  }
  c = rm_div_li(v, (int64_t)magic.value);
  t = rm_div_r(v, RISCV_OP_MUL, n, c);
  sign = rm_div_i(v, RISCV_OP_SRLI, t, 63);
  t = rm_div_i(v, RISCV_OP_SRAI, t, magic.shift);
  return rm_div_r(v, RISCV_OP_ADD, t, sign);
}

static int rm_signed_quotient(RmDiv *v, int n, int64_t d, int word) {
  int k = rm_log2_exact((uint64_t)d);
  if (d < 2) {
    return RM_NONE;
  }
  if (k >= 0) {
    return rm_signed_power(v, n, k, word);
  }
  if (v->m->xlen == 32) {
    return rm_narrow_signed(v, n, (uint64_t)d);
  }
  if (d >= 0x40000000 || (!word && rm_div_signs(v, n) < 33)) {
    return RM_NONE;
  }
  return rm_signed_word(v, n, (uint64_t)d);
}

typedef struct {
  int is_signed;
  int word;
  int remainder;
} RmDivKind;

static int rm_div_kind(RiscvOp op, RmDivKind *k) {
  memset(k, 0, sizeof(*k));
  switch (op) {
  case RISCV_OP_DIVU:
    return 1;
  case RISCV_OP_REMU:
    k->remainder = 1;
    return 1;
  case RISCV_OP_DIVUW:
    k->word = 1;
    return 1;
  case RISCV_OP_REMUW:
    k->word = k->remainder = 1;
    return 1;
  case RISCV_OP_DIV:
    k->is_signed = 1;
    return 1;
  case RISCV_OP_REM:
    k->is_signed = k->remainder = 1;
    return 1;
  case RISCV_OP_DIVW:
    k->is_signed = k->word = 1;
    return 1;
  case RISCV_OP_REMW:
    k->is_signed = k->word = k->remainder = 1;
    return 1;
  default:
    return 0;
  }
}

static int64_t rm_divisor(const RmDivKind *kind, int xlen, int64_t d) {
  if (!kind->word && xlen != 32) {
    return d;
  }
  return kind->is_signed ? (int64_t)(int32_t)(uint32_t)d
                         : (int64_t)(uint32_t)d;
}

static int rm_div_expand(RmDiv *v, const RmInst *in, int64_t d,
                         const RmDivKind *kind) {
  int start = v->count;
  int n = in->rs1;
  int k = rm_log2_exact((uint64_t)d);
  int q;
  int back;
  if (kind->remainder && !kind->is_signed && k >= 0) {
    rm_low_bits(v, n, k);
    rm_div_into(v, in->rd);
    return !v->failed;
  }
  q = kind->is_signed ? rm_signed_quotient(v, n, d, kind->word)
                      : rm_unsigned_quotient(v, n, (uint64_t)d, kind->word);
  if (q == RM_NONE || v->failed) {
    v->count = start;
    return 0;
  }
  if (kind->remainder) {
    if (k >= 0) {
      back = rm_div_i(v, RISCV_OP_SLLI, q, k);
    } else {
      back = rm_div_li(v, d);
      back = rm_div_r(v, RISCV_OP_MUL, q, back);
    }
    rm_div_r(v, kind->word ? RISCV_OP_SUBW : RISCV_OP_SUB, n, back);
  } else if (v->count == start || v->out[v->count - 1].rd != q) {
    rm_div_emit(v, RM_MV, RISCV_OP_INVALID, q, RM_NONE, 0);
  }
  rm_div_into(v, in->rd);
  return !v->failed;
}

static int rm_div_wanted(const RmFunc *m, const RmCfg *g, int at, int64_t d,
                         const RmDivKind *kind) {
  int power = rm_log2_exact((uint64_t)d) >= 0;
  if (d < 2) {
    return 0;
  }
  if (rm_soft()) {
    return power;
  }
  if (power && !(kind->is_signed && kind->remainder)) {
    return 1;
  }
  (void)m;
  return rm_objective() != RM_OBJECTIVE_SIZE &&
         (rm_objective() == RM_OBJECTIVE_SPEED ||
          rm_cfg_loop_depth(g, g->b.block_of[at]) > 0);
}

static void rm_div_settle_sign(const RmDiv *v, int n, int64_t d,
                               RmDivKind *kind) {
  int narrow = kind->word || v->m->xlen == 32;
  if (kind->is_signed && d >= 2 &&
      rm_div_zeros(v, n) >= (narrow ? 33 : 1)) {
    kind->is_signed = 0;
  }
}

static int rm_div_scan(RmDiv *v, const RmCfg *g, const RmDefs *defs) {
  const RmFunc *m = v->m;
  int changed = 0;
  int i;
  for (i = 0; i < m->count && !v->failed; i++) {
    const RmInst *in = &m->code[i];
    const RmInst *c = in->kind == RM_OP ? rm_single_def(defs, in->rs2) : NULL;
    RmDivKind kind;
    RmInst *copy;
    if (c && c->kind == RM_LI && rm_is_vreg(in->rd) &&
        !(in->flags & RM_F_DEAD) && rm_div_kind((RiscvOp)in->op, &kind)) {
      int64_t d = rm_divisor(&kind, m->xlen, c->imm);
      rm_div_settle_sign(v, in->rs1, d, &kind);
      int wanted = rm_div_wanted(m, g, i, d, &kind);
      if (wanted && rm_div_expand(v, in, d, &kind)) {
        rm_why_did("divide", rm_why_line(m, i), d);
        changed = 1;
        continue;
      }
      if (!wanted && d >= 2 && rm_objective() != RM_OBJECTIVE_SPEED &&
          !rm_soft()) {
        rm_why_declined(rm_objective() == RM_OBJECTIVE_SIZE ? "divide-size"
                                                            : "divide-loop",
                        rm_why_line(m, i), d);
      }
    }
    copy = rm_div_push(v);
    if (copy) {
      *copy = *in;
    }
  }
  return changed;
}

int rm_divide_by_constants(RmFunc *m) {
  RmDiv v;
  RmDefs defs;
  RmCfg g;
  size_t n = (size_t)(m->nvreg - RM_VREG0) + 1;
  int changed = 0;
  memset(&v, 0, sizeof(v));
  if (!rm_defs_build(m, &defs)) {
    return 0;
  }
  if (!rm_cfg_build(m, &g)) {
    rm_defs_free(&defs);
    return 0;
  }
  v.m = m;
  v.zeros = malloc(n);
  v.signs = malloc(n);
  v.known = v.zeros && v.signs && rm_known_bits(m, &defs, v.zeros, v.signs);
  changed = rm_div_scan(&v, &g, &defs);
  if (changed && !v.failed && v.count < RM_MAX_CODE) {
    free(m->code);
    m->code = v.out;
    m->count = v.count;
    m->cap = v.cap;
  } else {
    free(v.out);
    changed = 0;
  }
  free(v.zeros);
  free(v.signs);
  rm_cfg_free(&g);
  rm_defs_free(&defs);
  return changed;
}

#define RM_QUOTIENTS 4

static RiscvOp rm_quotient_of(RiscvOp remainder) {
  switch (remainder) {
  case RISCV_OP_REM:
    return RISCV_OP_DIV;
  case RISCV_OP_REMU:
    return RISCV_OP_DIVU;
  case RISCV_OP_REMW:
    return RISCV_OP_DIVW;
  case RISCV_OP_REMUW:
    return RISCV_OP_DIVUW;
  default:
    return RISCV_OP_INVALID;
  }
}

static int rm_is_quotient(const RmInst *in) {
  return in->kind == RM_OP && rm_is_vreg(in->rd) && in->rd != in->rs1 &&
         in->rd != in->rs2 &&
         (in->op == RISCV_OP_DIV || in->op == RISCV_OP_DIVU ||
          in->op == RISCV_OP_DIVW || in->op == RISCV_OP_DIVUW);
}

static void rm_quotients_forget(const RmDiv *v, int *seen, int *count,
                                int reg) {
  int k;
  for (k = 0; k < *count; k++) {
    const RmInst *q = &v->out[seen[k]];
    if (q->rd == reg || q->rs1 == reg || q->rs2 == reg) {
      seen[k--] = seen[--*count];
    }
  }
}

static int rm_quotient_for(const RmDiv *v, const int *seen, int count,
                           const RmInst *in) {
  RiscvOp wanted = in->kind == RM_OP ? rm_quotient_of((RiscvOp)in->op)
                                     : RISCV_OP_INVALID;
  int k;
  for (k = 0; wanted != RISCV_OP_INVALID && k < count; k++) {
    const RmInst *q = &v->out[seen[k]];
    if (q->op == wanted && q->rs1 == in->rs1 && q->rs2 == in->rs2) {
      return q->rd;
    }
  }
  return RM_NONE;
}

static void rm_quotient_step(RmDiv *v, const RmInst *in, int *seen,
                             int *count) {
  int q = rm_quotient_for(v, seen, *count, in);
  int word = in->op == RISCV_OP_REMW || in->op == RISCV_OP_REMUW;
  int regs[40];
  int n;
  int k;
  RmInst *copy;
  if (in->kind == RM_LABEL) {
    *count = 0;
  }
  if (q != RM_NONE && rm_is_vreg(in->rd)) {
    int back = rm_div_r(v, RISCV_OP_MUL, q, in->rs2);
    rm_div_r(v, word ? RISCV_OP_SUBW : RISCV_OP_SUB, in->rs1, back);
    rm_div_into(v, in->rd);
    rm_quotients_forget(v, seen, count, in->rd);
    return;
  }
  copy = rm_div_push(v);
  if (!copy) {
    return;
  }
  *copy = *in;
  n = rm_defs(in, regs);
  for (k = 0; k < n; k++) {
    rm_quotients_forget(v, seen, count, regs[k]);
  }
  if (rm_is_quotient(in) && !(in->flags & RM_F_DEAD) &&
      *count < RM_QUOTIENTS) {
    seen[(*count)++] = v->count - 1;
  }
}

int rm_reuse_quotients(RmFunc *m) {
  RmDiv v;
  int seen[RM_QUOTIENTS];
  int count = 0;
  int before = m->count;
  int i;
  if (rm_soft()) {
    return 0;
  }
  memset(&v, 0, sizeof(v));
  v.m = m;
  for (i = 0; i < m->count && !v.failed; i++) {
    rm_quotient_step(&v, &m->code[i], seen, &count);
  }
  if (v.failed || v.count == before || v.count >= RM_MAX_CODE) {
    free(v.out);
    return 0;
  }
  free(m->code);
  m->code = v.out;
  m->count = v.count;
  m->cap = v.cap;
  return 1;
}

typedef struct {
  int at;
  int first_arg;
  int args[4];
  int given[4];
  int64_t constant[4];
} RmRoutineCall;

static int rm_division_routine(const RmInst *in) {
  return in->kind == RM_CALL && !(in->flags & RM_F_DEAD) &&
         (in->flags & RM_F_ROUTINE) && in->sym &&
         (strcmp(in->sym, RV_UDIV_NAME) == 0 ||
          strcmp(in->sym, RV_SDIV_NAME) == 0);
}

static int rm_argument_move(const RmInst *in) {
  if ((in->flags & RM_F_DEAD) || in->rd < RISCV_A0 || in->rd > RISCV_A3) {
    return 0;
  }
  return in->kind == RM_LI || (in->kind == RM_MV && rm_is_vreg(in->rs1));
}

static int rm_routine_call_at(const RmFunc *m, int at, RmRoutineCall *c) {
  int k;
  int i = at - 1;
  int found = 0;
  c->at = at;
  for (k = 0; k < 4; k++) {
    c->args[k] = RM_NONE;
    c->given[k] = 0;
    c->constant[k] = 0;
  }
  while (i >= 0 && rm_argument_move(&m->code[i]) &&
         !c->given[m->code[i].rd - RISCV_A0]) {
    k = m->code[i].rd - RISCV_A0;
    c->given[k] = 1;
    c->args[k] = m->code[i].kind == RM_MV ? m->code[i].rs1 : RM_NONE;
    c->constant[k] = m->code[i].imm;
    found++;
    i--;
  }
  c->first_arg = i + 1;
  return found == 4;
}

static int rm_argument_constant(const RmDefs *d, const RmRoutineCall *c,
                                int k, int64_t *value) {
  const RmInst *def = rm_single_def(d, c->args[k]);
  if (c->args[k] == RM_NONE) {
    *value = c->constant[k];
    return 1;
  }
  if (!def || def->kind != RM_LI) {
    return 0;
  }
  *value = def->imm;
  return 1;
}

static int rm_same_argument(const RmDefs *d, const RmRoutineCall *a,
                            const RmRoutineCall *b, int k) {
  int64_t x = 0;
  int64_t y = 0;
  if (a->args[k] != RM_NONE && a->args[k] == b->args[k]) {
    return 1;
  }
  return rm_argument_constant(d, a, k, &x) &&
         rm_argument_constant(d, b, k, &y) && (int32_t)x == (int32_t)y;
}

static int rm_earlier_division(const RmFunc *m, const RmDefs *d,
                               const RmRoutineCall *later,
                               RmRoutineCall *earlier) {
  int i;
  int k;
  for (i = later->first_arg - 1; i >= 0; i--) {
    const RmInst *in = &m->code[i];
    int regs[40];
    int n;
    if (in->kind == RM_LABEL || rm_ends_block(in)) {
      return 0;
    }
    if (in->kind == RM_CALL) {
      break;
    }
    if (in->kind == RM_LI && rm_single_def(d, in->rd)) {
      continue;
    }
    n = rm_defs(in, regs);
    for (k = 0; k < n; k++) {
      if (rm_is_vreg(regs[k]) &&
          (regs[k] == later->args[0] || regs[k] == later->args[1] ||
           regs[k] == later->args[2] || regs[k] == later->args[3])) {
        return 0;
      }
    }
  }
  if (i < 0 || !rm_division_routine(&m->code[i]) ||
      m->code[i].sym != m->code[later->at].sym ||
      !rm_routine_call_at(m, i, earlier)) {
    return 0;
  }
  for (k = 0; k < 4; k++) {
    if (!rm_same_argument(d, earlier, later, k)) {
      return 0;
    }
  }
  return 1;
}

static int rm_reuse_division(RmFunc *m, const RmDefs *d, int at) {
  RmRoutineCall later;
  RmRoutineCall earlier;
  int kept[4];
  int i;
  int k;
  if (!rm_routine_call_at(m, at, &later) ||
      !rm_earlier_division(m, d, &later, &earlier)) {
    return 0;
  }
  for (k = 0; k < 4; k++) {
    kept[k] = RM_NONE;
  }
  for (i = at + 1; i < m->count; i++) {
    RmInst *in = &m->code[i];
    if (in->kind != RM_MV || in->rs1 < RISCV_A0 || in->rs1 > RISCV_A3) {
      break;
    }
    k = in->rs1 - RISCV_A0;
    if (kept[k] == RM_NONE) {
      kept[k] = rm_vreg(m);
    }
    if (kept[k] == RM_NONE) {
      return 0;
    }
    in->rs1 = kept[k];
  }
  for (i = later.first_arg; i <= at; i++) {
    m->code[i].flags |= RM_F_DEAD;
  }
  for (k = 0; k < 4; k++) {
    RmInst capture;
    if (kept[k] == RM_NONE) {
      continue;
    }
    rm_fill(&capture, RM_MV, RISCV_OP_INVALID, kept[k], RISCV_A0 + k, RM_NONE,
            0, RM_NONE);
    if (!rm_insert(m, earlier.at + 1, &capture)) {
      return 0;
    }
  }
  return 1;
}

int rm_reuse_divisions(RmFunc *m) {
  int changed = 0;
  int guard = 0;
  int i;
  if (m->xlen != 32) {
    return 0;
  }
  for (i = 0; i < m->count && guard < 64; i++) {
    RmDefs d;
    int reused;
    if (!rm_division_routine(&m->code[i])) {
      continue;
    }
    if (!rm_defs_build(m, &d)) {
      break;
    }
    reused = rm_reuse_division(m, &d, i);
    rm_defs_free(&d);
    if (reused) {
      changed = 1;
      guard++;
      rm_compact(m);
      i = -1;
    }
  }
  return changed;
}
