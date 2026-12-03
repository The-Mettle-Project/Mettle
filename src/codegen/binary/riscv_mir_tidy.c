#include "codegen/binary/riscv_mir_opt.h"

static int rm_colour(const RmFunc *m, int reg) {
  return rm_is_vreg(reg) ? m->color[reg - RM_VREG0] : reg;
}

int rm_tidy(RmFunc *m) {
  int i;
  int changed = 0;
  int rounds = 0;
  if (!m->color || rm_pass_skipped("tidy")) {
    return 0;
  }
  for (i = 0; i < m->count; i++) {
    RmInst *in = &m->code[i];
    if (in->kind == RM_MV && rm_colour(m, in->rd) == rm_colour(m, in->rs1)) {
      in->flags |= RM_F_DEAD;
      changed = 1;
    }
  }
  if (!changed) {
    return 0;
  }
  rm_compact(m);
  while (rounds++ < 8 && rm_simplify_jumps(m)) {
  }
  rm_pass_changed("tidy");
  return 1;
}
