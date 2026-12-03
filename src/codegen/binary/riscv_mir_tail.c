#include "codegen/binary/riscv_mir.h"

#define RM_TAIL_STEPS 64

static int rm_color(const RmFunc *m, int reg) {
  return rm_is_vreg(reg) ? m->color[reg - RM_VREG0] : reg;
}

static int rm_quiet(const RmFunc *m, const RmInst *in) {
  if (in->kind == RM_LABEL) {
    return 1;
  }
  return in->kind == RM_MV && rm_color(m, in->rd) == rm_color(m, in->rs1);
}

static int rm_label_at(const RmFunc *m, int label) {
  int i;
  for (i = 0; i < m->count; i++) {
    if (m->code[i].kind == RM_LABEL && m->code[i].obj == label) {
      return i;
    }
  }
  return -1;
}

static int rm_reaches_return(const RmFunc *m, int at) {
  int steps = 0;
  int i = at + 1;
  while (i >= 0 && i < m->count && steps++ < RM_TAIL_STEPS) {
    const RmInst *in = &m->code[i];
    if (in->kind == RM_RET) {
      return 1;
    }
    if (in->kind == RM_JUMP) {
      i = rm_label_at(m, in->obj);
      continue;
    }
    if (!rm_quiet(m, in)) {
      return 0;
    }
    i++;
  }
  return 0;
}

static int rm_frame_escapes(const RmFunc *m) {
  int i;
  if (m->outgoing > 0) {
    return 1;
  }
  for (i = 0; i < m->count; i++) {
    if (m->code[i].kind == RM_FRAME) {
      return 1;
    }
  }
  return 0;
}

static int rm_target_survives(const RmFunc *m, const RmInst *call) {
  int c;
  if (call->rs1 == RM_NONE) {
    return 1;
  }
  c = rm_color(m, call->rs1);
  return c >= 0 && !riscv_reg_is_callee_saved(c) && c != RISCV_RA;
}

static void rm_drop_until_label(RmFunc *m, int at) {
  int i;
  for (i = at + 1; i < m->count && m->code[i].kind != RM_LABEL; i++) {
    m->code[i].flags |= RM_F_DEAD;
  }
}

int rm_mark_tail_calls(RmFunc *m) {
  int i;
  int marked = 0;
  if (!m->color || m->handler || rm_frame_escapes(m)) {
    return 0;
  }
  for (i = 0; i < m->count; i++) {
    RmInst *in = &m->code[i];
    if (in->kind != RM_CALL ||
        (in->flags & (RM_F_ROUTINE | RM_F_DEAD | RM_F_ASM)) ||
        !rm_target_survives(m, in) || !rm_reaches_return(m, i) ||
        (in->sym && riscv_vector_call(in->sym))) {
      continue;
    }
    in->flags |= RM_F_TAIL;
    rm_drop_until_label(m, i);
    marked++;
  }
  if (marked) {
    rm_compact(m);
  }
  return marked;
}
