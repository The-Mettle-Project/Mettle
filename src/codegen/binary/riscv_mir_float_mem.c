#include "codegen/binary/riscv_mir_float.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
  RmFunc *m;
  int count;
  int *defs;
  int *uses;
  int *def_at;
  int *use_at;
} RmFm;

static int rm_fm_index(const RmFm *f, int reg) {
  return rm_is_vreg(reg) && reg - RM_VREG0 < f->count ? reg - RM_VREG0 : -1;
}

static void rm_fm_count(RmFm *f) {
  int i;
  for (i = 0; i < f->m->count; i++) {
    int regs[40];
    int n = rm_defs(&f->m->code[i], regs);
    int k;
    for (k = 0; k < n; k++) {
      int v = rm_fm_index(f, regs[k]);
      if (v >= 0) {
        f->defs[v]++;
        f->def_at[v] = i;
      }
    }
    n = rm_uses(&f->m->code[i], regs);
    for (k = 0; k < n; k++) {
      int v = rm_fm_index(f, regs[k]);
      if (v >= 0) {
        f->uses[v]++;
        f->use_at[v] = i;
      }
    }
  }
}

static int rm_fm_once(const RmFm *f, int reg) {
  int v = rm_fm_index(f, reg);
  return v >= 0 && f->defs[v] == 1 && f->uses[v] == 1;
}

static int rm_fm_plain(const RmInst *in, int reads) {
  const RiscvOpInfo *info;
  if (in->flags & RM_F_VOLATILE) {
    return 0;
  }
  switch (in->kind) {
  case RM_MV:
  case RM_EXT:
  case RM_SYM:
  case RM_FUNC:
  case RM_STR:
  case RM_FRAME:
    return 1;
  case RM_OP:
    break;
  default:
    return 0;
  }
  info = riscv_op_info((RiscvOp)in->op);
  if (!info) {
    return 0;
  }
  switch (info->format) {
  case RISCV_FMT_LOAD:
  case RISCV_FMT_FLOAD:
    return reads;
  case RISCV_FMT_R:
  case RISCV_FMT_I:
  case RISCV_FMT_SHIFT:
  case RISCV_FMT_U:
  case RISCV_FMT_UNARY:
  case RISCV_FMT_FR:
  case RISCV_FMT_FR4:
  case RISCV_FMT_FUNARY:
  case RISCV_FMT_FRN:
  case RISCV_FMT_FUNARYN:
    return 1;
  default:
    return 0;
  }
}

static int rm_fm_defines(const RmInst *in, int reg) {
  int regs[40];
  int n = rm_defs(in, regs);
  int k;
  for (k = 0; reg != RM_NONE && k < n; k++) {
    if (regs[k] == reg) {
      return 1;
    }
  }
  return 0;
}

static int rm_fm_quiet(const RmFunc *m, int from, int to, int reg,
                       int plain) {
  int i;
  for (i = from + 1; i < to; i++) {
    const RmInst *in = &m->code[i];
    if ((plain && !rm_fm_plain(in, plain > 1)) || rm_fm_defines(in, reg) ||
        in->kind == RM_LABEL) {
      return 0;
    }
  }
  return 1;
}

static int rm_fm_halves(const RmInst *lo, const RmInst *hi, RiscvOp op) {
  return lo->kind == RM_OP && hi->kind == RM_OP && lo->op == op &&
         hi->op == op && (lo->flags & RM_F_ALIGNED) &&
         (hi->flags & RM_F_ALIGNED) &&
         !((lo->flags | hi->flags) & RM_F_VOLATILE) && lo->rs1 == hi->rs1 &&
         lo->obj == hi->obj && !lo->sym && !hi->sym &&
         hi->imm == lo->imm + 4;
}

static void rm_fm_kill(RmInst *in) { in->flags |= RM_F_DEAD; }

static int rm_fm_load(RmFm *f, int i) {
  RmInst *in = &f->m->code[i];
  int a;
  int b;
  RmInst t;
  if (!rm_fm_once(f, in->rs1) || !rm_fm_once(f, in->rs2)) {
    return 0;
  }
  a = f->def_at[in->rs1 - RM_VREG0];
  b = f->def_at[in->rs2 - RM_VREG0];
  if (a >= i || b != a + 1 ||
      !rm_fm_halves(&f->m->code[a], &f->m->code[b], RISCV_OP_LW) ||
      !rm_fm_quiet(f->m, b, i, f->m->code[a].rs1, 2)) {
    return 0;
  }
  t = f->m->code[a];
  t.op = (unsigned char)RISCV_OP_FLD;
  t.rd = in->rd;
  t.flags = 0;
  rm_fm_kill(&f->m->code[a]);
  rm_fm_kill(&f->m->code[b]);
  *in = t;
  return 1;
}

static int rm_fm_half_move(const RmFm *f, int reg, int part, int *at) {
  const RmInst *in;
  if (!rm_fm_once(f, reg)) {
    return 0;
  }
  *at = f->def_at[reg - RM_VREG0];
  in = &f->m->code[*at];
  return in->kind == RM_OP && in->op == RISCV_OP_FMV_X_D && in->imm == part &&
         in->rd == reg;
}

static int rm_fm_next_store(const RmFunc *m, int a) {
  int b;
  for (b = a + 1; b < m->count; b++) {
    const RmInst *in = &m->code[b];
    if (in->kind == RM_OP && in->op == RISCV_OP_SW) {
      return b;
    }
    if (!rm_fm_plain(in, 0) || rm_fm_defines(in, m->code[a].rs1)) {
      return -1;
    }
  }
  return -1;
}

static int rm_fm_store(RmFm *f, int a) {
  RmInst *lo = &f->m->code[a];
  RmInst *hi;
  int b = rm_fm_next_store(f->m, a);
  int p;
  int q;
  int value;
  if (b < 0) {
    return 0;
  }
  hi = &f->m->code[b];
  if (!rm_fm_halves(lo, hi, RISCV_OP_SW) ||
      !rm_fm_half_move(f, lo->rs2, 0, &p) ||
      !rm_fm_half_move(f, hi->rs2, 1, &q) ||
      f->m->code[p].rs1 != f->m->code[q].rs1 || p > a || q > b) {
    return 0;
  }
  value = f->m->code[p].rs1;
  if (!rm_fm_quiet(f->m, p < q ? p : q, b, value, 0)) {
    return 0;
  }
  hi->op = (unsigned char)RISCV_OP_FSD;
  hi->rs2 = value;
  hi->imm = lo->imm;
  hi->flags = 0;
  rm_fm_kill(lo);
  rm_fm_kill(&f->m->code[p]);
  rm_fm_kill(&f->m->code[q]);
  return 1;
}

static int rm_fm_scan(RmFm *f) {
  int changed = 0;
  int i;
  for (i = 0; i < f->m->count; i++) {
    const RmInst *in = &f->m->code[i];
    if (in->kind != RM_OP || (in->flags & RM_F_DEAD)) {
      continue;
    }
    if (in->op == RISCV_OP_FMV_D_X) {
      changed |= rm_fm_load(f, i);
    } else if (in->op == RISCV_OP_SW) {
      changed |= rm_fm_store(f, i);
    }
  }
  return changed;
}

static int rm_fm_paired(const RmFunc *m) {
  int i;
  for (i = 0; i < m->count; i++) {
    if (m->code[i].kind == RM_OP && m->code[i].op == RISCV_OP_FMV_D_X) {
      return 1;
    }
  }
  return 0;
}

static void rm_fm_unshare(RmFm *f) {
  int i;
  for (i = 0; i < f->m->count; i++) {
    RmInst *in = &f->m->code[i];
    int v = in->kind == RM_MV ? rm_fm_index(f, in->rs1) : -1;
    if (v >= 0 && f->defs[v] == 1 && f->m->code[f->def_at[v]].kind == RM_LI) {
      int rd = in->rd;
      *in = f->m->code[f->def_at[v]];
      in->rd = rd;
    }
  }
}

static int rm_fm_run(RmFunc *m, int unshare) {
  RmFm f;
  size_t n;
  int ok;
  if (m->xlen != 32 || !rm_fm_paired(m)) {
    return 1;
  }
  memset(&f, 0, sizeof(f));
  f.m = m;
  f.count = m->nvreg - RM_VREG0;
  n = (size_t)f.count + 1;
  f.defs = calloc(n, sizeof(int));
  f.uses = calloc(n, sizeof(int));
  f.def_at = calloc(n, sizeof(int));
  f.use_at = calloc(n, sizeof(int));
  ok = f.defs && f.uses && f.def_at && f.use_at;
  if (ok) {
    rm_fm_count(&f);
    if (unshare) {
      rm_fm_unshare(&f);
    } else if (rm_fm_scan(&f)) {
      rm_compact(m);
    }
  }
  free(f.defs);
  free(f.uses);
  free(f.def_at);
  free(f.use_at);
  return ok && !m->failed;
}

int rm_float_unshare(RmFunc *m) { return rm_fm_run(m, 1); }

int rm_float_direct(RmFunc *m) { return rm_fm_run(m, 0); }
