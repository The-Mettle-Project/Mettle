#include "codegen/binary/riscv_mir_opt.h"

enum { RM_LATE_COPY_WINDOW = 32, RM_LATE_COPY_LIMIT = 20000 };

static int rm_late_copy_has(const int *regs, int n, int reg) {
  int i;
  for (i = 0; i < n; i++) {
    if (regs[i] == reg) {
      return 1;
    }
  }
  return 0;
}

static int rm_late_copy_plain(const RmInst *in) {
  if (in->flags & (RM_F_VOLATILE | RM_F_ASM | RM_F_ASM_BLOCK)) {
    return 0;
  }
  switch (in->kind) {
  case RM_OP:
  case RM_LI:
  case RM_MV:
  case RM_EXT:
  case RM_SYM:
  case RM_FUNC:
  case RM_STR:
  case RM_FRAME:
  case RM_LOAD_SYM:
  case RM_STORE_SYM:
    return 1;
  default:
    return 0;
  }
}

static int rm_late_copy_stop(const RmInst *in, int dst, int src) {
  int regs[40];
  int n;
  if (!rm_late_copy_plain(in)) {
    return 1;
  }
  n = rm_uses(in, regs);
  if (rm_late_copy_has(regs, n, dst)) {
    return 1;
  }
  n = rm_defs(in, regs);
  return rm_late_copy_has(regs, n, dst) || rm_late_copy_has(regs, n, src);
}

static void rm_late_copy_move(RmFunc *m, int from, int to) {
  RmInst moved = m->code[from];
  int k;
  for (k = from; k < to; k++) {
    m->code[k] = m->code[k + 1];
  }
  m->code[to] = moved;
}

static int rm_late_copy_partner(const RmFunc *m, int dst, int src, int reg) {
  int i;
  if (!rm_is_vreg(reg) || reg == dst || reg == src) {
    return 0;
  }
  for (i = 0; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    if (in->kind == RM_MV &&
        ((in->rd == reg && in->rs1 == dst) ||
         (in->rd == dst && in->rs1 == reg))) {
      return 1;
    }
  }
  return 0;
}

static int rm_late_copy_meets(const RmFunc *m, const RmInst *at, int dst,
                              int src) {
  int regs[40];
  int n = rm_uses(at, regs);
  int k;
  for (k = 0; k < n; k++) {
    if (rm_late_copy_partner(m, dst, src, regs[k])) {
      return 1;
    }
  }
  return 0;
}

int rm_sink_copies(RmFunc *m) {
  int i;
  int changed = 0;
  if (rm_pass_skipped("late-copy") || m->count > RM_LATE_COPY_LIMIT) {
    return 0;
  }
  for (i = m->count - 2; i >= 0; i--) {
    RmInst *in = &m->code[i];
    int j;
    int to = i;
    if (in->kind != RM_MV || (in->flags & RM_F_VOLATILE) ||
        !rm_is_vreg(in->rd) || !rm_is_vreg(in->rs1) || in->rd == in->rs1) {
      continue;
    }
    for (j = i + 1; j < m->count && j <= i + RM_LATE_COPY_WINDOW; j++) {
      if (rm_late_copy_stop(&m->code[j], in->rd, in->rs1)) {
        break;
      }
      if (rm_late_copy_meets(m, &m->code[j], in->rd, in->rs1)) {
        to = j;
      }
    }
    if (to > i) {
      rm_late_copy_move(m, i, to);
      changed = 1;
    }
  }
  if (changed) {
    rm_pass_changed("late-copy");
  }
  return changed;
}
