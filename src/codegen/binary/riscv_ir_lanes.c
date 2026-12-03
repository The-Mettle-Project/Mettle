#include "codegen/binary/riscv_ir_internal.h"
#include "ir/ir_lanes.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define RVL_POOL_FIRST 1
#define RVL_POOL_LAST 23
#define RVL_ACC0 24
#define RVL_TMP 28
#define RVL_ARGS 8

#define RVL_I RISCV_A0
#define RVL_END RISCV_A1
#define RVL_VL RISCV_T0
#define RVL_OFF RISCV_T1
#define RVL_ADDR RISCV_T2
#define RVL_T3 RISCV_T3
#define RVL_T4 RISCV_T4
#define RVL_T5 RISCV_T5
#define RVL_REM RISCV_T6

typedef struct {
  LaneLayout L;
  LaneInsn ops[LANES_MAX_OPS];
  int reg[LANES_MAX_OPS];
  int last[LANES_MAX_OPS];
} RvlProg;

typedef struct {
  RiscvEmit *e;
  int xlen;
  const IRInstruction *in;
  RvlProg *p;
  int skip;
} RvlOut;

static RvlProg rvl_prog;

static int rvl_op_known(int op) {
  switch (op) {
  case LANE_CARRY:
  case LANE_OP_COUNT:
    return 0;
  default:
    return op >= LANE_LOAD && op < LANE_OP_COUNT;
  }
}

static int rvl_has_value(int op) {
  return op != LANE_STORE && op != LANE_MSTORE && op != LANE_REDUCE;
}

static int rvl_pinned(int op) { return op == LANE_CONST || op == LANE_SCALAR; }

static int rvl_limit(const LaneLayout *L, const LaneInsn *n) {
  switch (n->op) {
  case LANE_LOAD:
  case LANE_MLOAD:
  case LANE_STORE:
  case LANE_MSTORE:
    return L->n_bases;
  case LANE_CONST:
    return L->n_consts;
  case LANE_SCALAR:
    return L->n_scalars;
  case LANE_REDUCE:
    return L->n_reduce;
  default:
    return -1;
  }
}

static void rvl_alias(RvlProg *p) {
  int alias[LANES_MAX_OPS];
  int i;
  for (i = 0; i < p->L.n_ops; i++) {
    LaneInsn *n = &p->ops[i];
    int *slots[3] = {&n->a, &n->b, &n->c};
    int fields[3];
    int count = ir_lanes_operand_fields(n->op, fields);
    int q;
    for (q = 0; q < count; q++) {
      *slots[fields[q]] = alias[*slots[fields[q]]];
    }
    alias[i] = n->op == LANE_COPY ? n->a : i;
  }
}

static int rvl_check(RvlProg *p, const IRInstruction *in) {
  int i;
  for (i = 0; i < p->L.n_ops; i++) {
    const LaneInsn *n = &p->ops[i];
    int ops[3];
    int count;
    int limit;
    int q;
    if (!rvl_op_known(n->op)) {
      return 0;
    }
    count = ir_lanes_operands(n, ops);
    for (q = 0; q < count; q++) {
      if (ops[q] < 0 || ops[q] >= i) {
        return 0;
      }
    }
    limit = rvl_limit(&p->L, n);
    if ((limit >= 0 && (n->a < 0 || n->a >= limit)) ||
        (n->op == LANE_SCALAR && (n->c < 0 || n->c > 2))) {
      return 0;
    }
    if (n->op == LANE_REDUCE &&
        in->arguments[p->L.kinds_at + n->a].int_value != LANE_REDUCE_ISUM) {
      return 0;
    }
  }
  return 1;
}

static void rvl_liveness(RvlProg *p) {
  int i;
  for (i = 0; i < p->L.n_ops; i++) {
    p->last[i] = rvl_pinned(p->ops[i].op) ? LANES_MAX_OPS : -1;
  }
  for (i = 0; i < p->L.n_ops; i++) {
    int ops[3];
    int count = ir_lanes_operands(&p->ops[i], ops);
    int q;
    for (q = 0; q < count; q++) {
      if (p->last[ops[q]] < i) {
        p->last[ops[q]] = i;
      }
    }
  }
}

static int rvl_take(int *holder, int value) {
  int r;
  for (r = RVL_POOL_FIRST; r <= RVL_POOL_LAST; r++) {
    if (holder[r] < 0) {
      holder[r] = value;
      return r;
    }
  }
  return -1;
}

static void rvl_free_dead(RvlProg *p, int *holder, int now) {
  int r;
  for (r = RVL_POOL_FIRST; r <= RVL_POOL_LAST; r++) {
    if (holder[r] >= 0 && p->last[holder[r]] <= now) {
      holder[r] = -1;
    }
  }
}

static int rvl_allocate(RvlProg *p) {
  int holder[32];
  int i;
  for (i = 0; i < 32; i++) {
    holder[i] = -1;
  }
  for (i = 0; i < p->L.n_ops; i++) {
    p->reg[i] = -1;
    if (rvl_pinned(p->ops[i].op) && (p->reg[i] = rvl_take(holder, i)) < 0) {
      return 0;
    }
  }
  for (i = 0; i < p->L.n_ops; i++) {
    const LaneInsn *n = &p->ops[i];
    rvl_free_dead(p, holder, i);
    if (n->op == LANE_COPY) {
      p->reg[i] = p->reg[n->a];
      continue;
    }
    if (!rvl_has_value(n->op) || rvl_pinned(n->op)) {
      continue;
    }
    if (p->last[i] < 0) {
      p->last[i] = i;
    }
    if ((p->reg[i] = rvl_take(holder, i)) < 0) {
      return 0;
    }
  }
  return 1;
}

static int rvl_args(const LaneLayout *L) {
  return 2 + L->n_bases + L->n_scalars + L->n_reduce;
}

static int rvl_prepare(RvlProg *p, const IRInstruction *in) {
  int i;
  if (!ir_lanes_layout(in, &p->L) || in->dest.kind != IR_OPERAND_SYMBOL ||
      rvl_args(&p->L) > RVL_ARGS) {
    return 0;
  }
  for (i = 0; i < p->L.n_ops; i++) {
    p->ops[i] = ir_lanes_insn(in, &p->L, i);
  }
  if (!rvl_check(p, in)) {
    return 0;
  }
  rvl_alias(p);
  rvl_liveness(p);
  return rvl_allocate(p);
}

static int rvl_wide_scalar(const RvlProg *p) {
  int i;
  for (i = 0; i < p->L.n_ops; i++) {
    if (p->ops[i].op == LANE_SCALAR && p->ops[i].c != 0) {
      return 1;
    }
  }
  return 0;
}

int riscv_lanes_float(const IRInstruction *in) {
  LaneLayout L;
  int i;
  if (!ir_lanes_layout(in, &L)) {
    return 1;
  }
  for (i = 0; i < L.n_ops; i++) {
    LaneInsn n = ir_lanes_insn(in, &L, i);
    if ((n.op >= LANE_FADD && n.op <= LANE_FCMP) || n.op == LANE_CVTI2F ||
        n.op == LANE_CVTF2I) {
      return 1;
    }
  }
  return 0;
}

int riscv_lanes_ok(const IRInstruction *in, int xlen) {
  return rvl_prepare(&rvl_prog, in) &&
         (xlen == 64 || !rvl_wide_scalar(&rvl_prog));
}

int riscv_lanes_args(const IRInstruction *in, IROperand *args) {
  LaneLayout L;
  int n = 0;
  int j;
  if (!ir_lanes_layout(in, &L) || rvl_args(&L) > RVL_ARGS) {
    return -1;
  }
  args[n++] = ir_operand_copy(&in->dest);
  args[n++] = ir_operand_copy(&in->lhs);
  for (j = 0; j < L.n_bases; j++) {
    args[n++] = ir_operand_copy(&in->arguments[L.bases_at + j]);
  }
  for (j = 0; j < L.n_scalars; j++) {
    args[n++] = ir_operand_copy(&in->arguments[L.scalars_at + j]);
  }
  for (j = 0; j < L.n_reduce; j++) {
    args[n++] = ir_operand_copy(&in->arguments[L.partials_at + j]);
  }
  return n;
}

static int rvl_v(RvlOut *o, const char *fmt, ...) {
  char text[128];
  va_list args;
  va_start(args, fmt);
  vsnprintf(text, sizeof(text), fmt, args);
  va_end(args);
  return riscv_vector_text(o->e, o->xlen, text);
}

static const char *rvl_r(int reg) { return riscv_reg_name(reg); }

static int rvl_base(const RvlOut *o, int k) {
  (void)o;
  return RISCV_A2 + k;
}

static int rvl_scalar(const RvlOut *o, int s) {
  return RISCV_A2 + o->p->L.n_bases + s;
}

static int rvl_partial(const RvlOut *o, int r) {
  return RISCV_A2 + o->p->L.n_bases + o->p->L.n_scalars + r;
}

static int rvl_overlap_pair(RvlOut *o, int s, int t) {
  int next = riscv_new_label(o->e);
  RiscvEmit *e = o->e;
  return next >= 0 &&
         riscv_emit_r(e, RISCV_OP_SUB, RVL_T3, rvl_base(o, s),
                      rvl_base(o, t)) &&
         riscv_emit_branch(e, RISCV_OP_BEQ, RVL_T3, RISCV_ZERO, next) &&
         riscv_emit_i(e, RISCV_OP_SRAI, RVL_T4, RVL_T3, o->xlen - 1) &&
         riscv_emit_r(e, RISCV_OP_XOR, RVL_T3, RVL_T3, RVL_T4) &&
         riscv_emit_r(e, RISCV_OP_SUB, RVL_T3, RVL_T3, RVL_T4) &&
         riscv_emit_i(e, RISCV_OP_SRLI, RVL_T3, RVL_T3, 2) &&
         riscv_emit_branch(e, RISCV_OP_BLTU, RVL_T3, RVL_REM, o->skip) &&
         riscv_bind_label(e, next);
}

static int rvl_overlaps(RvlOut *o) {
  const LaneLayout *L = &o->p->L;
  int s;
  int t;
  for (s = 0; s < L->n_bases; s++) {
    if (!(L->store_mask & (1u << s))) {
      continue;
    }
    for (t = 0; t < L->n_bases; t++) {
      int checked = (L->store_mask & (1u << t)) && t < s;
      if (t != s && !checked && !rvl_overlap_pair(o, s, t)) {
        return 0;
      }
    }
  }
  return 1;
}

static int rvl_guards(RvlOut *o) {
  RiscvEmit *e = o->e;
  const LaneLayout *L = &o->p->L;
  if (!riscv_emit_branch(e, RISCV_OP_BLT, RVL_I, RISCV_ZERO, o->skip) ||
      !riscv_emit_r(e, RISCV_OP_SUB, RVL_REM, RVL_END, RVL_I) ||
      (L->keep_last &&
       !riscv_emit_i(e, RISCV_OP_ADDI, RVL_REM, RVL_REM, -1)) ||
      !riscv_emit_branch(e, RISCV_OP_BGE, RISCV_ZERO, RVL_REM, o->skip) ||
      !rvl_overlaps(o)) {
    return 0;
  }
  if (!L->uses_iota) {
    return 1;
  }
  return riscv_emit_r(e, RISCV_OP_ADD, RVL_T3, RVL_I, RVL_REM) &&
         riscv_emit_load_imm(e, RVL_T4, 0x7FFFFFFF) &&
         riscv_emit_branch(e, RISCV_OP_BLTU, RVL_T4, RVL_T3, o->skip);
}

static int rvl_clamp(RvlOut *o, int kind) {
  RiscvEmit *e = o->e;
  int high = riscv_new_label(e);
  int low = riscv_new_label(e);
  if (high < 0 || low < 0 || !riscv_emit_load_imm(e, RVL_T4, 0x7FFFFFFF)) {
    return 0;
  }
  if (kind == 2) {
    return riscv_emit_branch(e, RISCV_OP_BGEU, RVL_T4, RVL_T5, high) &&
           riscv_emit_i(e, RISCV_OP_ADDI, RVL_T5, RVL_T4, 0) &&
           riscv_bind_label(e, high);
  }
  return riscv_emit_branch(e, RISCV_OP_BGE, RVL_T4, RVL_T5, high) &&
         riscv_emit_i(e, RISCV_OP_ADDI, RVL_T5, RVL_T4, 0) &&
         riscv_bind_label(e, high) &&
         riscv_emit_load_imm(e, RVL_T4, -2147483648LL) &&
         riscv_emit_branch(e, RISCV_OP_BGE, RVL_T5, RVL_T4, low) &&
         riscv_emit_i(e, RISCV_OP_ADDI, RVL_T5, RVL_T4, 0) &&
         riscv_bind_label(e, low);
}

static int rvl_splat(RvlOut *o, int i) {
  const LaneInsn *n = &o->p->ops[i];
  int ok;
  if (n->op == LANE_CONST) {
    ok = riscv_emit_load_imm(
        o->e, RVL_T5,
        (int64_t)(int32_t)(uint32_t)o->in->arguments[o->p->L.consts_at + n->a]
            .int_value);
  } else {
    ok = riscv_emit_i(o->e, RISCV_OP_ADDI, RVL_T5, rvl_scalar(o, n->a), 0) &&
         (n->c == 0 || rvl_clamp(o, n->c));
  }
  return ok && rvl_v(o, "vmv.v.x v%d,%s", o->p->reg[i], rvl_r(RVL_T5));
}

static int rvl_prologue(RvlOut *o) {
  int i;
  if (!rvl_v(o, "vsetvli %s,zero,e32,m1,ta,mu", rvl_r(RVL_VL))) {
    return 0;
  }
  for (i = 0; i < o->p->L.n_reduce; i++) {
    if (!rvl_v(o, "vmv.s.x v%d,zero", RVL_ACC0 + i)) {
      return 0;
    }
  }
  for (i = 0; i < o->p->L.n_ops; i++) {
    if (rvl_pinned(o->p->ops[i].op) && !rvl_splat(o, i)) {
      return 0;
    }
  }
  return riscv_emit_load_imm(o->e, RVL_T3, 31);
}

static int rvl_address(RvlOut *o, int base) {
  return riscv_emit_r(o->e, RISCV_OP_ADD, RVL_ADDR, rvl_base(o, base),
                      RVL_OFF);
}

static int rvl_mask_of(RvlOut *o, int v) {
  return rvl_v(o, "vmslt.vx v0,v%d,zero", o->p->reg[v]);
}

static int rvl_to_ints(RvlOut *o, int d) {
  return rvl_v(o, "vmv.v.i v%d,0", d) &&
         rvl_v(o, "vmerge.vim v%d,v%d,-1,v0", d, d);
}

static const char *rvl_plain(int op) {
  switch (op) {
  case LANE_FADD: return "vfadd.vv";
  case LANE_FSUB: return "vfsub.vv";
  case LANE_FMUL: return "vfmul.vv";
  case LANE_FDIV: return "vfdiv.vv";
  case LANE_IADD: return "vadd.vv";
  case LANE_ISUB: return "vsub.vv";
  case LANE_IMUL: return "vmul.vv";
  case LANE_AND: return "vand.vv";
  case LANE_OR: return "vor.vv";
  case LANE_XOR: return "vxor.vv";
  case LANE_IMIN: return "vmin.vv";
  case LANE_IMAX: return "vmax.vv";
  case LANE_UMIN: return "vminu.vv";
  case LANE_UMAX: return "vmaxu.vv";
  default: return NULL;
  }
}

static const char *rvl_fcmp(int c) {
  switch (c) {
  case LANE_CMP_EQ: return "vmfeq.vv";
  case LANE_CMP_LT: return "vmflt.vv";
  case LANE_CMP_LE: return "vmfle.vv";
  default: return "vmfne.vv";
  }
}

static int rvl_shift_var(RvlOut *o, const LaneInsn *n, int d) {
  int a = o->p->reg[n->a];
  int b = o->p->reg[n->b];
  if (n->op == LANE_SARV) {
    return rvl_v(o, "vminu.vx v%d,v%d,%s", RVL_TMP, b, rvl_r(RVL_T3)) &&
           rvl_v(o, "vsra.vv v%d,v%d,v%d", d, a, RVL_TMP);
  }
  return rvl_v(o, "vmsgtu.vx v0,v%d,%s", b, rvl_r(RVL_T3)) &&
         rvl_v(o, "%s v%d,v%d,v%d", n->op == LANE_SHLV ? "vsll.vv" : "vsrl.vv",
               d, a, b) &&
         rvl_v(o, "vmerge.vim v%d,v%d,0,v0", d, d);
}

static int rvl_minmax(RvlOut *o, const LaneInsn *n, int d) {
  int a = o->p->reg[n->a];
  int b = o->p->reg[n->b];
  return (n->op == LANE_FMIN ? rvl_v(o, "vmflt.vv v0,v%d,v%d", a, b)
                             : rvl_v(o, "vmflt.vv v0,v%d,v%d", b, a)) &&
         rvl_v(o, "vmerge.vvm v%d,v%d,v%d,v0", d, b, a);
}

static int rvl_value(RvlOut *o, int i) {
  const LaneInsn *n = &o->p->ops[i];
  int d = o->p->reg[i];
  int a = n->a >= 0 && n->a < LANES_MAX_OPS ? o->p->reg[n->a] : 0;
  int b = n->b >= 0 && n->b < LANES_MAX_OPS ? o->p->reg[n->b] : 0;
  switch (n->op) {
  case LANE_FMIN:
  case LANE_FMAX:
    return rvl_minmax(o, n, d);
  case LANE_FSQRT:
    return rvl_v(o, "vfsqrt.v v%d,v%d", d, a);
  case LANE_FCMP:
    return rvl_v(o, "%s v0,v%d,v%d", rvl_fcmp(n->c), a, b) &&
           rvl_to_ints(o, d);
  case LANE_SHLV:
  case LANE_SHRV:
  case LANE_SARV:
    return rvl_shift_var(o, n, d);
  case LANE_ICMPEQ:
    return rvl_v(o, "vmseq.vv v0,v%d,v%d", a, b) && rvl_to_ints(o, d);
  case LANE_ICMPGT:
    return rvl_v(o, "vmslt.vv v0,v%d,v%d", b, a) && rvl_to_ints(o, d);
  case LANE_MASK01:
    return rvl_v(o, "vsrl.vi v%d,v%d,31", d, a);
  case LANE_SHLI:
  case LANE_SHRI:
  case LANE_SARI:
    return rvl_v(o, "%s v%d,v%d,%d",
                 n->op == LANE_SHLI ? "vsll.vi"
                 : n->op == LANE_SHRI ? "vsrl.vi" : "vsra.vi",
                 d, a, n->b & 31);
  case LANE_CVTI2F:
    return rvl_v(o, "vfcvt.f.x.v v%d,v%d", d, a);
  case LANE_CVTF2I:
    return rvl_v(o, "vfcvt.rtz.x.f.v v%d,v%d", d, a);
  default:
    return rvl_plain(n->op) &&
           rvl_v(o, "%s v%d,v%d,v%d", rvl_plain(n->op), d, a, b);
  }
}

static int rvl_memory(RvlOut *o, int i) {
  const LaneInsn *n = &o->p->ops[i];
  const int *reg = o->p->reg;
  switch (n->op) {
  case LANE_LOAD:
    return rvl_address(o, n->a) &&
           rvl_v(o, "vle32.v v%d,(%s)", reg[i], rvl_r(RVL_ADDR));
  case LANE_STORE:
    return rvl_address(o, n->a) &&
           rvl_v(o, "vse32.v v%d,(%s)", reg[n->b], rvl_r(RVL_ADDR));
  case LANE_MLOAD:
    return rvl_mask_of(o, n->b) && rvl_address(o, n->a) &&
           rvl_v(o, "vmv.v.i v%d,0", reg[i]) &&
           rvl_v(o, "vle32.v v%d,(%s),v0.t", reg[i], rvl_r(RVL_ADDR));
  case LANE_MSTORE:
    return rvl_mask_of(o, n->c) && rvl_address(o, n->a) &&
           rvl_v(o, "vse32.v v%d,(%s),v0.t", reg[n->b], rvl_r(RVL_ADDR));
  default:
    return rvl_v(o, "vredsum.vs v%d,v%d,v%d", RVL_ACC0 + n->a, reg[n->b],
                 RVL_ACC0 + n->a);
  }
}

static int rvl_op(RvlOut *o, int i) {
  const LaneInsn *n = &o->p->ops[i];
  switch (n->op) {
  case LANE_CONST:
  case LANE_SCALAR:
  case LANE_COPY:
    return 1;
  case LANE_IOTA:
    return rvl_v(o, "vid.v v%d", o->p->reg[i]) &&
           rvl_v(o, "vadd.vx v%d,v%d,%s", o->p->reg[i], o->p->reg[i],
                 rvl_r(RVL_I));
  case LANE_SELECT:
    return rvl_mask_of(o, n->a) &&
           rvl_v(o, "vmerge.vvm v%d,v%d,v%d,v0", o->p->reg[i],
                 o->p->reg[n->c], o->p->reg[n->b]);
  case LANE_LOAD:
  case LANE_STORE:
  case LANE_MLOAD:
  case LANE_MSTORE:
  case LANE_REDUCE:
    return rvl_memory(o, i);
  default:
    return rvl_value(o, i);
  }
}

static int rvl_loop(RvlOut *o) {
  int top = riscv_new_label(o->e);
  int i;
  if (top < 0 || !riscv_bind_label(o->e, top) ||
      !rvl_v(o, "vsetvli %s,%s,e32,m1,ta,mu", rvl_r(RVL_VL), rvl_r(RVL_REM)) ||
      !riscv_emit_i(o->e, RISCV_OP_SLLI, RVL_OFF, RVL_I, 2)) {
    return 0;
  }
  for (i = 0; i < o->p->L.n_ops; i++) {
    if (!rvl_op(o, i)) {
      return 0;
    }
  }
  return riscv_emit_r(o->e, RISCV_OP_ADD, RVL_I, RVL_I, RVL_VL) &&
         riscv_emit_r(o->e, RISCV_OP_SUB, RVL_REM, RVL_REM, RVL_VL) &&
         riscv_emit_branch(o->e, RISCV_OP_BNE, RVL_REM, RISCV_ZERO, top);
}

static int rvl_partials(RvlOut *o, int identity) {
  int r;
  for (r = 0; r < o->p->L.n_reduce; r++) {
    if (!identity &&
        !rvl_v(o, "vmv.x.s %s,v%d", rvl_r(RVL_T3), RVL_ACC0 + r)) {
      return 0;
    }
    if (!riscv_emit_store(o->e, RISCV_OP_SW, identity ? RISCV_ZERO : RVL_T3,
                          rvl_partial(o, r), 0)) {
      return 0;
    }
  }
  return 1;
}

int riscv_lanes_emit(RiscvEmit *e, int xlen, const IRInstruction *in) {
  RvlOut o;
  int done;
  o.e = e;
  o.xlen = xlen;
  o.in = in;
  o.p = &rvl_prog;
  if (!rvl_prepare(o.p, in)) {
    riscv_fail(e, "a lane loop cannot be lowered");
    return 0;
  }
  o.skip = riscv_new_label(e);
  done = riscv_new_label(e);
  return o.skip >= 0 && done >= 0 && rvl_guards(&o) && rvl_prologue(&o) &&
         rvl_loop(&o) && rvl_partials(&o, 0) && riscv_emit_jump(e, done) &&
         riscv_bind_label(e, o.skip) && rvl_partials(&o, 1) &&
         riscv_bind_label(e, done);
}
