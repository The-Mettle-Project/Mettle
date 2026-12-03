#include "codegen/binary/riscv_mir_prog.h"

#include <string.h>

#define RM_ANCHOR_GROUPS 16
#define RM_ANCHOR_MIN 2
#define RM_ANCHOR_WINDOW 2048

typedef struct {
  size_t section;
  int64_t window;
  int count;
  const char *sym;
  int64_t sym_offset;
  int base;
} RmAnchor;

typedef struct {
  RmAnchor group[RM_ANCHOR_GROUPS];
  int count;
} RmAnchors;

static int rm_anchors_usable(const RvProgram *p) {
  return !p->object && !p->mir_baseline;
}

static const RvGlobalInfo *rm_anchor_global(const RvProgram *p,
                                            const char *sym) {
  size_t i;
  if (!sym) {
    return NULL;
  }
  for (i = 0; i < p->global_count; i++) {
    const RvGlobalInfo *g = &p->globals[i];
    if (g->placed && strcmp(rv_link_name(g->symbol), sym) == 0) {
      return g;
    }
  }
  return NULL;
}

static int64_t rm_anchor_window(int64_t at) {
  int64_t w = at / RM_ANCHOR_WINDOW;
  return at < 0 && w * RM_ANCHOR_WINDOW != at ? w - 1 : w;
}

static int64_t rm_anchor_center(int64_t window) {
  return window * RM_ANCHOR_WINDOW;
}

static int rm_anchor_access(const RmInst *in) {
  return !(in->flags & RM_F_DEAD) &&
         (in->kind == RM_LOAD_SYM || in->kind == RM_STORE_SYM ||
          in->kind == RM_SYM);
}

static RmAnchor *rm_anchor_group(RmAnchors *a, const RvProgram *p,
                                 const RmInst *in, int add, int64_t *at) {
  const RvGlobalInfo *g;
  int64_t window;
  int k;
  if (!rm_anchor_access(in) || !(g = rm_anchor_global(p, in->sym))) {
    return NULL;
  }
  *at = (int64_t)g->offset + in->imm;
  window = rm_anchor_window(*at);
  for (k = 0; k < a->count; k++) {
    if (a->group[k].section == g->section && a->group[k].window == window) {
      return &a->group[k];
    }
  }
  if (!add || a->count == RM_ANCHOR_GROUPS) {
    return NULL;
  }
  k = a->count++;
  a->group[k].section = g->section;
  a->group[k].window = window;
  a->group[k].count = 0;
  a->group[k].sym = in->sym;
  a->group[k].sym_offset = (int64_t)g->offset;
  a->group[k].base = RM_NONE;
  return &a->group[k];
}

static void rm_anchor_rewrite(RmInst *in, int base, int64_t offset) {
  if (in->kind == RM_SYM) {
    in->op = RISCV_OP_ADDI;
  } else if (in->kind == RM_STORE_SYM) {
    in->rd = RM_NONE;
  }
  in->kind = RM_OP;
  in->rs1 = base;
  in->imm = offset;
  in->sym = NULL;
}

static int rm_anchor_insert(RmFunc *m, RmAnchor *g) {
  RmInst in;
  int at = m->count > 0 && m->code[0].kind == RM_ENTRY ? 1 : 0;
  memset(&in, 0, sizeof(in));
  in.kind = RM_SYM;
  in.rd = rm_vreg(m);
  in.rs1 = RM_NONE;
  in.rs2 = RM_NONE;
  in.obj = RM_NONE;
  in.sym = g->sym;
  in.imm = rm_anchor_center(g->window) - g->sym_offset;
  g->base = in.rd;
  return in.rd != RM_NONE && rm_insert(m, at, &in);
}

int rm_anchor_globals(RvProgram *p, RmFunc *m) {
  RmAnchors a;
  int64_t at;
  int i;
  int k;
  if (!rm_anchors_usable(p)) {
    return 1;
  }
  a.count = 0;
  for (i = 0; i < m->count; i++) {
    RmAnchor *g = rm_anchor_group(&a, p, &m->code[i], 1, &at);
    if (g) {
      g->count++;
    }
  }
  for (k = 0; k < a.count; k++) {
    if (a.group[k].count >= RM_ANCHOR_MIN &&
        !rm_anchor_insert(m, &a.group[k])) {
      return 0;
    }
  }
  for (i = 0; i < m->count; i++) {
    RmAnchor *g = rm_anchor_group(&a, p, &m->code[i], 0, &at);
    if (g && g->base != RM_NONE &&
        !(m->code[i].kind == RM_SYM && m->code[i].rd == g->base)) {
      rm_anchor_rewrite(&m->code[i], g->base,
                        at - rm_anchor_center(g->window));
    }
  }
  return 1;
}

static int rm_absolute_access(const RmInst *in, int v) {
  RiscvFormat f;
  if (in->kind != RM_OP || in->rs1 != v || in->rs2 == v || in->rd == v ||
      in->obj != RM_NONE || in->sym) {
    return 0;
  }
  f = riscv_op_info((RiscvOp)in->op)->format;
  return f == RISCV_FMT_LOAD || f == RISCV_FMT_S;
}

static int rm_absolute_short(const RmInst *in, int64_t at) {
  int64_t step = in->op == RISCV_OP_LD || in->op == RISCV_OP_SD ? 8 : 4;
  int64_t top = step == 8 ? 248 : 124;
  return (in->op == RISCV_OP_LW || in->op == RISCV_OP_SW ||
          in->op == RISCV_OP_LD || in->op == RISCV_OP_SD) &&
         at >= 0 && at <= top && at % step == 0;
}

static int rm_absolute_uses(const RmFunc *m, int def, int64_t lo) {
  int v = m->code[def].rd;
  int uses = 0;
  int near = 1;
  int i;
  for (i = 0; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    if (i == def) {
      continue;
    }
    if (rm_absolute_access(in, v)) {
      int64_t at = in->imm + lo;
      if (at < -2048 || at > 2047) {
        return 0;
      }
      near &= rm_absolute_short(in, at);
      uses++;
    } else if (in->rd == v || in->rs1 == v || in->rs2 == v) {
      return 0;
    }
  }
  return uses == 1 || (uses > 1 && near) ? uses : 0;
}

int rm_split_absolute(RmFunc *m) {
  int i;
  int k;
  for (i = 0; i < m->count; i++) {
    RmInst *in = &m->code[i];
    int64_t lo;
    int64_t hi;
    if (in->kind != RM_LI || !rm_is_vreg(in->rd) || in->flags != 0) {
      continue;
    }
    lo = (int64_t)(((uint64_t)in->imm & 0xfff) ^ 0x800) - 0x800;
    hi = in->imm - lo;
    if (lo == 0 || (in->imm >= -2048 && in->imm <= 2047) ||
        hi < -2147483647LL - 1 || hi > 2147483647LL ||
        (m->xlen == 32 && (in->imm < -2147483647LL - 1 ||
                           in->imm > 4294967295LL)) ||
        !rm_absolute_uses(m, i, lo)) {
      continue;
    }
    for (k = 0; k < m->count; k++) {
      if (k != i && rm_absolute_access(&m->code[k], in->rd)) {
        m->code[k].imm += lo;
      }
    }
    in->imm = hi;
  }
  return 1;
}
