#include "codegen/binary/riscv_mir_opt.h"

enum { RM_SCHED_WINDOW = 12 };

static int rm_sched_colour(const RmFunc *m, int reg) {
  return rm_is_vreg(reg) ? m->color[reg - RM_VREG0] : reg;
}

static RiscvFormat rm_sched_format(const RmInst *in) {
  return riscv_op_info((RiscvOp)in->op)->format;
}

static int rm_sched_raw_float(const RmInst *in) {
  return (in->rd >= 32 && in->rd < RM_VREG0) ||
         (in->rs1 >= 32 && in->rs1 < RM_VREG0) ||
         (in->rs2 >= 32 && in->rs2 < RM_VREG0);
}

static int rm_sched_is_load(const RmInst *in) {
  return in->kind == RM_OP && rm_sched_format(in) == RISCV_FMT_LOAD;
}

static int rm_sched_known(const RmInst *in) {
  if (in->flags & (RM_F_VOLATILE | RM_F_ASM | RM_F_ASM_BLOCK | RM_F_POOL)) {
    return 0;
  }
  if (rm_sched_raw_float(in)) {
    return 0;
  }
  switch (in->kind) {
  case RM_OP:
    switch (rm_sched_format(in)) {
    case RISCV_FMT_R:
    case RISCV_FMT_I:
    case RISCV_FMT_SHIFT:
    case RISCV_FMT_UNARY:
    case RISCV_FMT_U:
    case RISCV_FMT_LOAD:
    case RISCV_FMT_S:
      return 1;
    default:
      return 0;
    }
  case RM_LI:
  case RM_MV:
  case RM_EXT:
  case RM_SYM:
  case RM_FUNC:
  case RM_STR:
  case RM_FRAME:
    return 1;
  default:
    return 0;
  }
}

static int rm_sched_movable(const RmInst *in) {
  if (!rm_sched_known(in)) {
    return 0;
  }
  return !(in->kind == RM_OP && rm_sched_format(in) == RISCV_FMT_S);
}

static int rm_sched_regs(const RmFunc *m, const RmInst *in, int defs,
                         int *out) {
  int k = defs ? rm_defs(in, out) : rm_uses(in, out);
  int i;
  int n = 0;
  for (i = 0; i < k; i++) {
    int r = rm_sched_colour(m, out[i]);
    if (r > 0) {
      out[n++] = r;
    }
  }
  return n;
}

static int rm_sched_meets(const int *a, int na, const int *b, int nb) {
  int i;
  int j;
  for (i = 0; i < na; i++) {
    for (j = 0; j < nb; j++) {
      if (a[i] == b[j]) {
        return 1;
      }
    }
  }
  return 0;
}

static int rm_sched_reads(const RmFunc *m, const RmInst *in, int reg) {
  int regs[40];
  int n = rm_sched_regs(m, in, 0, regs);
  return reg > 0 && rm_sched_meets(regs, n, &reg, 1);
}

static int rm_sched_stalls(const RmFunc *m, int i) {
  const RmInst *in = &m->code[i];
  int regs[40];
  if (i + 1 >= m->count || !rm_sched_is_load(in)) {
    return 0;
  }
  if (rm_sched_regs(m, in, 1, regs) != 1) {
    return 0;
  }
  return rm_sched_reads(m, &m->code[i + 1], regs[0]);
}

static int rm_sched_conflict(const RmFunc *m, const RmInst *a,
                             const RmInst *b) {
  int ad[40];
  int au[40];
  int bd[40];
  int bu[40];
  int nad = rm_sched_regs(m, a, 1, ad);
  int nau = rm_sched_regs(m, a, 0, au);
  int nbd = rm_sched_regs(m, b, 1, bd);
  int nbu = rm_sched_regs(m, b, 0, bu);
  if (rm_sched_meets(ad, nad, bu, nbu) || rm_sched_meets(ad, nad, bd, nbd) ||
      rm_sched_meets(au, nau, bd, nbd)) {
    return 1;
  }
  if ((rm_sched_is_load(a) && b->kind == RM_OP &&
       rm_sched_format(b) == RISCV_FMT_S) ||
      (rm_sched_is_load(b) && a->kind == RM_OP &&
       rm_sched_format(a) == RISCV_FMT_S)) {
    return 1;
  }
  return 0;
}

static int rm_sched_window_stalls(const RmFunc *m, int lo, int hi) {
  int k;
  int n = 0;
  for (k = lo < 0 ? 0 : lo; k <= hi && k < m->count; k++) {
    n += rm_sched_stalls(m, k);
  }
  return n;
}

static void rm_sched_move(RmFunc *m, int from, int to) {
  RmInst moved = m->code[from];
  int k;
  if (to < from) {
    for (k = from; k > to; k--) {
      m->code[k] = m->code[k - 1];
    }
  } else {
    for (k = from; k < to; k++) {
      m->code[k] = m->code[k + 1];
    }
  }
  m->code[to] = moved;
}

static int rm_sched_try(RmFunc *m, int from, int to, int lo, int hi) {
  int before = rm_sched_window_stalls(m, lo, hi);
  rm_sched_move(m, from, to);
  if (rm_sched_window_stalls(m, lo, hi) < before) {
    return 1;
  }
  rm_sched_move(m, to, from);
  return 0;
}

static int rm_sched_later(RmFunc *m, int i, int load_rd) {
  int j;
  for (j = i + 2; j < m->count && j <= i + RM_SCHED_WINDOW; j++) {
    const RmInst *cand = &m->code[j];
    int k;
    int clear = 1;
    if (!rm_sched_known(cand)) {
      return 0;
    }
    if (!rm_sched_movable(cand) || rm_sched_reads(m, cand, load_rd)) {
      continue;
    }
    for (k = i + 1; k < j && clear; k++) {
      clear = !rm_sched_conflict(m, cand, &m->code[k]);
    }
    if (clear && rm_sched_try(m, j, i + 1, i - 1, j + 1)) {
      return 1;
    }
  }
  return 0;
}

static int rm_sched_earlier(RmFunc *m, int i) {
  int p;
  for (p = i - 1; p >= 0 && p >= i - RM_SCHED_WINDOW; p--) {
    const RmInst *cand = &m->code[p];
    int k;
    int clear = 1;
    if (!rm_sched_known(cand)) {
      return 0;
    }
    if (!rm_sched_movable(cand)) {
      continue;
    }
    for (k = p + 1; k <= i && clear; k++) {
      clear = !rm_sched_conflict(m, cand, &m->code[k]);
    }
    if (clear && rm_sched_try(m, p, i, p - 1, i + 1)) {
      return 1;
    }
  }
  return 0;
}

static int rm_sched_fix(RmFunc *m, int i) {
  int regs[40];
  if (rm_sched_regs(m, &m->code[i], 1, regs) != 1) {
    return 0;
  }
  return (rm_sched_known(&m->code[i + 1]) &&
          rm_sched_later(m, i, regs[0])) ||
         rm_sched_earlier(m, i);
}

int rm_schedule_loads(RmFunc *m) {
  int i;
  int changed = 0;
  if (!m->color || rm_pass_skipped("schedule")) {
    return 0;
  }
  for (i = 0; i + 1 < m->count; i++) {
    if (!rm_sched_known(&m->code[i]) || !rm_sched_stalls(m, i)) {
      continue;
    }
    changed |= rm_sched_fix(m, i);
  }
  if (changed) {
    rm_pass_changed("schedule");
  }
  return changed;
}
