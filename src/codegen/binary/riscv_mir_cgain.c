#include "codegen/binary/riscv_mir_alloc.h"

#include <stdlib.h>
#include <string.h>

#define RM_CG_SHORT RISCV_A0
#define RM_CG_LONG RISCV_T0

static int rm_cg_reg(int reg, int v, int as, int other) {
  if (reg == v) {
    return as;
  }
  if (!rm_is_vreg(reg)) {
    return reg >= 0 && reg < 32 ? reg : RISCV_ZERO;
  }
  return other;
}

static int rm_cg_fits(const RiscvIsa *isa, const RmInst *in, int v, int as,
                      int merged) {
  RiscvInst x;
  uint16_t half;
  int rs1 = in->rs1;
  if (merged && rm_is_vreg(in->rd) && rm_is_vreg(rs1)) {
    rs1 = in->rd == v || rs1 == v ? v : in->rd;
  }
  x.op = (RiscvOp)in->op;
  x.rd = in->kind == RM_BRANCH ? RISCV_ZERO
                               : rm_cg_reg(merged && rs1 == v ? v : in->rd, v,
                                           as, RISCV_A1);
  x.rs1 = rm_cg_reg(rs1, v, as, rs1 == in->rd ? RISCV_A1 : RISCV_A2);
  x.rs2 = rm_cg_reg(in->rs2, v, as,
                    in->rs2 == in->rd ? RISCV_A1
                    : in->rs2 == in->rs1 ? RISCV_A2 : RISCV_A3);
  x.csr = 0;
  x.imm = in->kind == RM_BRANCH ? 8 : in->imm;
  return riscv_compress(isa, &x, &half);
}

static int rm_cg_shape(const RmInst *in) {
  RiscvFormat f;
  if (in->kind == RM_BRANCH) {
    return in->rs2 == RISCV_ZERO;
  }
  if (in->kind != RM_OP || in->obj >= 0 || riscv_op_is_float((RiscvOp)in->op)) {
    return 0;
  }
  f = riscv_op_info((RiscvOp)in->op)->format;
  return f == RISCV_FMT_R || f == RISCV_FMT_I || f == RISCV_FMT_SHIFT ||
         f == RISCV_FMT_LOAD || f == RISCV_FMT_S;
}

static int rm_cg_wants(const RiscvIsa *isa, const RmInst *in, int v) {
  int merged;
  for (merged = 0; merged < 2; merged++) {
    if (rm_cg_fits(isa, in, v, RM_CG_SHORT, merged) &&
        !rm_cg_fits(isa, in, v, RM_CG_LONG, merged)) {
      return 1;
    }
  }
  return 0;
}

static int rm_cg_paired(const RiscvIsa *isa, const RmInst *in, int same) {
  RiscvInst x;
  uint16_t half;
  x.op = (RiscvOp)in->op;
  x.rd = RISCV_A0;
  x.rs1 = same == 1 ? RISCV_A0 : RISCV_A1;
  x.rs2 = same == 2 ? RISCV_A0 : RISCV_A2;
  x.csr = 0;
  x.imm = in->imm;
  return riscv_compress(isa, &x, &half);
}

static void rm_cg_tie(RmAlloc *a, const RiscvIsa *isa, const RmInst *in) {
  RiscvFormat f = riscv_op_info((RiscvOp)in->op)->format;
  int d;
  if (in->kind != RM_OP || f == RISCV_FMT_LOAD || f == RISCV_FMT_S ||
      !rm_is_vreg(in->rd) || rm_cg_paired(isa, in, 0)) {
    return;
  }
  d = rm_node(in->rd);
  if (in->rs1 >= 0 && in->rs1 != in->rd && rm_cg_paired(isa, in, 1)) {
    a->tie[d] = rm_node(in->rs1);
  } else if (f == RISCV_FMT_R && in->rs2 >= 0 && in->rs2 != in->rd &&
             rm_cg_paired(isa, in, 2)) {
    a->tie[d] = rm_node(in->rs2);
  }
}

void rm_compress_gain(RmAlloc *a, const RmInst *in) {
  RiscvIsa isa;
  int regs[3];
  int k;
  if (!a->gain || !a->st || !(a->st->ext & RISCV_EXT_C) || !rm_cg_shape(in)) {
    return;
  }
  isa.xlen = a->m->xlen;
  isa.extensions = a->st->ext;
  rm_cg_tie(a, &isa, in);
  regs[0] = in->rd;
  regs[1] = in->rs1;
  regs[2] = in->rs2;
  for (k = 0; k < 3; k++) {
    if (rm_is_vreg(regs[k]) && (k == 0 || regs[k] != regs[0]) &&
        (k < 2 || regs[k] != regs[1]) && rm_cg_wants(&isa, in, regs[k])) {
      a->gain[rm_node(regs[k])]++;
    }
  }
}

#define RM_SHORT_REGS 0xFF00u

static int rm_cg_rep(const RmAlloc *a, int n) {
  while (a->state[n] == RM_N_COALESCED) {
    n = a->alias[n];
  }
  return n;
}

static int rm_cg_color(const RmAlloc *a, int n) {
  int r = rm_cg_rep(a, n);
  if (r < 32) {
    return r;
  }
  return a->state[r] == RM_N_COLORED ? a->color[r] : RM_NONE;
}

static uint32_t rm_cg_busy(const RmAlloc *a, const int *rep, int g) {
  uint32_t busy = 0;
  int m;
  for (m = 32; m < a->n; m++) {
    int i;
    if (rep[m] != g) {
      continue;
    }
    for (i = 0; i < a->adj[m].len; i++) {
      int c = rm_cg_color(a, a->adj[m].items[i]);
      if (c >= 0 && c < 32) {
        busy |= 1u << c;
      }
    }
  }
  return busy;
}

static void rm_cg_mark_kept(const RmAlloc *a, char *kept) {
  int i;
  for (i = 0; i < a->nmoves; i++) {
    int x = rm_cg_rep(a, a->moves[i].dst);
    int y = rm_cg_rep(a, a->moves[i].src);
    if (rm_cg_color(a, x) == rm_cg_color(a, y)) {
      kept[x] = kept[y] = 1;
    }
  }
  for (i = 32; i < a->n; i++) {
    if (a->tie[i] != RM_NONE) {
      int x = rm_cg_rep(a, i);
      int y = rm_cg_rep(a, a->tie[i]);
      if (rm_cg_color(a, x) == rm_cg_color(a, y)) {
        kept[x] = kept[y] = 1;
      }
    }
  }
}

static int rm_cg_lowest(uint32_t mask) {
  int r;
  for (r = 0; r < 32; r++) {
    if ((mask >> r) & 1u) {
      return r;
    }
  }
  return RM_NONE;
}

static void rm_cg_neighbors(const RmAlloc *a, const int *rep, int g,
                            char *nb) {
  int m;
  memset(nb, 0, (size_t)a->n);
  for (m = 32; m < a->n; m++) {
    int i;
    if (rep[m] != g) {
      continue;
    }
    for (i = 0; i < a->adj[m].len; i++) {
      nb[rep[a->adj[m].items[i]]] = 1;
    }
  }
}

static int rm_cg_evict(RmAlloc *a, const int *rep, const char *kept,
                       char *nb, int g, int c, uint32_t longs) {
  int moved[64];
  int to[64];
  int count = 0;
  int lost = 0;
  int h;
  int i;
  rm_cg_neighbors(a, rep, g, nb);
  if (nb[c]) {
    return 0;
  }
  for (h = 32; h < a->n; h++) {
    uint32_t free_long;
    if (!nb[h] || rep[h] != h || a->state[h] != RM_N_COLORED ||
        a->color[h] != c) {
      continue;
    }
    lost += a->gain[h];
    if (lost >= a->gain[g] || kept[h] || count == 64) {
      return 0;
    }
    free_long = longs & ~rm_cg_busy(a, rep, h);
    for (i = 0; i < count; i++) {
      free_long &= ~(1u << to[i]);
    }
    if (!free_long) {
      return 0;
    }
    moved[count] = h;
    to[count++] = rm_cg_lowest(free_long);
  }
  for (i = 0; i < count; i++) {
    a->color[moved[i]] = to[i];
  }
  return 1;
}

void rm_recolor_short(RmAlloc *a) {
  uint32_t allowed;
  uint32_t shorts;
  int *rep;
  char *kept;
  char *nb;
  int *order;
  int count = 0;
  int k;
  int g;
  if (!a->st || !(a->st->ext & RISCV_EXT_C) || a->spilled || a->m->handler) {
    return;
  }
  allowed = rm_pool_mask() & (rm_caller_saved_mask() | a->used_callee);
  shorts = allowed & RM_SHORT_REGS;
  rep = malloc((size_t)a->n * sizeof(int));
  kept = calloc((size_t)a->n, 1);
  nb = malloc((size_t)a->n);
  if (!rep || !kept || !nb) {
    free(rep);
    free(kept);
    free(nb);
    return;
  }
  for (g = 0; g < a->n; g++) {
    rep[g] = rm_cg_rep(a, g);
  }
  rm_cg_mark_kept(a, kept);
  order = malloc((size_t)a->n * sizeof(int));
  for (g = 32; order && g < a->n; g++) {
    int j = count++;
    if (rep[g] != g || a->state[g] != RM_N_COLORED || a->gain[g] <= 0) {
      count--;
      continue;
    }
    while (j > 0 && a->gain[order[j - 1]] < a->gain[g]) {
      order[j] = order[j - 1];
      j--;
    }
    order[j] = g;
  }
  for (k = 0; k < count; k++) {
    uint32_t free_short;
    int c;
    g = order[k];
    if (kept[g] || ((shorts >> a->color[g]) & 1u)) {
      continue;
    }
    free_short = shorts & ~rm_cg_busy(a, rep, g);
    if (free_short) {
      a->color[g] = rm_cg_lowest(free_short);
      continue;
    }
    for (c = 8; c < 16; c++) {
      if (((shorts >> c) & 1u) &&
          rm_cg_evict(a, rep, kept, nb, g, c, allowed & ~RM_SHORT_REGS)) {
        a->color[g] = c;
        break;
      }
    }
  }
  free(order);
  free(rep);
  free(kept);
  free(nb);
}
