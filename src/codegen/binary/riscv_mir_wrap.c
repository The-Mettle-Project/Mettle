#include "codegen/binary/riscv_mir.h"

#include <stdlib.h>

static int rm_color_of(const RmFunc *m, int reg) {
  return rm_is_vreg(reg) ? m->color[reg - RM_VREG0] : reg;
}

static int rm_touches_saved(const RmFunc *m, const RmInst *in) {
  int regs[40];
  int n = rm_uses(in, regs);
  int k;
  for (k = 0; k < n; k++) {
    int c = rm_color_of(m, regs[k]);
    if (c >= 0 && riscv_reg_is_callee_saved(c)) {
      return 1;
    }
  }
  n = rm_defs(in, regs);
  for (k = 0; k < n; k++) {
    int c = rm_color_of(m, regs[k]);
    if (c >= 0 && riscv_reg_is_callee_saved(c)) {
      return 1;
    }
  }
  return 0;
}

static int rm_frameless(const RmFunc *m, const RmInst *in) {
  switch (in->kind) {
  case RM_CALL:
  case RM_FRAME:
  case RM_LABEL:
  case RM_JUMP:
  case RM_BRANCH:
  case RM_RET:
    return 0;
  default:
    return in->obj < 0 && !rm_touches_saved(m, in);
  }
}

static int rm_label_refs(const RmFunc *m, int label) {
  int i;
  int refs = 0;
  for (i = 0; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    if ((in->kind == RM_JUMP || in->kind == RM_BRANCH) && in->obj == label) {
      refs++;
    }
  }
  return refs;
}

static int rm_label_index(const RmFunc *m, int label) {
  int i;
  for (i = 0; i < m->count; i++) {
    if (m->code[i].kind == RM_LABEL && m->code[i].obj == label) {
      return i;
    }
  }
  return -1;
}

static int rm_exit_region(const RmFunc *m, int from) {
  int i;
  for (i = from; i < m->count; i++) {
    if (m->code[i].kind == RM_RET) {
      return i;
    }
    if (!rm_frameless(m, &m->code[i])) {
      return -1;
    }
  }
  return -1;
}

static int rm_prefix_branch(const RmFunc *m) {
  int i;
  for (i = 0; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    if (in->kind == RM_BRANCH) {
      return rm_touches_saved(m, in) ? -1 : i;
    }
    if (in->kind != RM_ENTRY && !rm_frameless(m, in)) {
      return -1;
    }
  }
  return -1;
}

static int rm_wrap_fallthrough(const RmFunc *m, int p, RmWrap *w) {
  int r = rm_exit_region(m, p + 1);
  int label = m->code[p].obj;
  if (r < 0 || r + 1 >= m->count || m->code[r + 1].kind != RM_LABEL ||
      m->code[r + 1].obj != label || rm_label_refs(m, label) != 1) {
    return 0;
  }
  w->prologue_at = r + 2;
  w->bare_ret = r;
  return 1;
}

static int rm_wrap_target(const RmFunc *m, int p, RmWrap *w) {
  int label = m->code[p].obj;
  int t = rm_label_index(m, label);
  int r;
  if (t <= p + 1 || rm_label_refs(m, label) != 1 ||
      (m->code[t - 1].kind != RM_RET && m->code[t - 1].kind != RM_JUMP)) {
    return 0;
  }
  r = rm_exit_region(m, t + 1);
  if (r < 0) {
    return 0;
  }
  w->prologue_at = p + 1;
  w->bare_ret = r;
  return 1;
}

int rm_wrap_plan(const RmFunc *m, const RmFrame *fr, RmWrap *w) {
  int p;
  w->prologue_at = 0;
  w->bare_ret = -1;
  if (fr->frame == 0 || !m->color || fr->handler) {
    return 0;
  }
  p = rm_prefix_branch(m);
  if (p < 0) {
    return 0;
  }
  return rm_wrap_fallthrough(m, p, w) || rm_wrap_target(m, p, w);
}
