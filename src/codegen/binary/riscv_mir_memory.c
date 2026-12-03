#include "codegen/binary/riscv_mir_egraph.h"

#include <stdlib.h>
#include <string.h>

#define RG_BASE_TOP (-2)
#define RG_BASE_ANY (-1)
#define RG_SITE_NONE (-1)
#define RG_SITE_CALL (-2)
#define RG_VERSION_TOP (-1)
#define RG_FLOW_ROUNDS 48

void rg_mem_free(RgMem *mem) {
  free(mem->base);
  free(mem->site);
  free(mem->in);
  free(mem->out);
  memset(mem, 0, sizeof(*mem));
}

static RiscvFormat rg_mem_format(const RmInst *in) {
  const RiscvOpInfo *info = riscv_op_info((RiscvOp)in->op);
  return info ? info->format : RISCV_FMT_FIXED;
}

int rg_mem_is_load(const RmInst *in) {
  return in->kind == RM_LOAD_SYM ||
         (in->kind == RM_OP && rg_mem_format(in) == RISCV_FMT_LOAD);
}

int rg_mem_is_store(const RmInst *in) {
  return in->kind == RM_STORE_SYM ||
         (in->kind == RM_OP && rg_mem_format(in) == RISCV_FMT_S);
}

static int rg_mem_is_call(const RmInst *in) {
  if (in->kind == RM_CALL) {
    return 1;
  }
  if (in->kind != RM_OP) {
    return 0;
  }
  switch (rg_mem_format(in)) {
  case RISCV_FMT_R:
  case RISCV_FMT_I:
  case RISCV_FMT_SHIFT:
  case RISCV_FMT_UNARY:
  case RISCV_FMT_U:
    return in->op == RISCV_OP_JALR;
  case RISCV_FMT_LOAD:
  case RISCV_FMT_S:
    return 0;
  default:
    return 1;
  }
}

static int rg_mem_class(RgMem *mem, const char *sym, int obj) {
  int k;
  for (k = 0; k < mem->nclass; k++) {
    if (sym ? (mem->sym[k] && strcmp(mem->sym[k], sym) == 0)
            : (!mem->sym[k] && mem->obj[k] == obj)) {
      return k;
    }
  }
  if (mem->nclass == RG_ALIAS_CLASSES) {
    return RG_BASE_ANY;
  }
  mem->sym[mem->nclass] = sym;
  mem->obj[mem->nclass] = obj;
  mem->exposed[mem->nclass] = sym != NULL;
  return mem->nclass++;
}

const char *rg_mem_symbol(const RgMem *mem, const char *sym) {
  int k;
  for (k = 0; sym && k < mem->nclass; k++) {
    if (mem->sym[k] && strcmp(mem->sym[k], sym) == 0) {
      return mem->sym[k];
    }
  }
  return sym;
}

static int rg_base_of(const RgMem *mem, int reg) {
  return rm_is_vreg(reg) ? mem->base[reg - RM_VREG0] : RG_BASE_ANY;
}

static int rg_base_sum(int a, int b) {
  if (a == RG_BASE_TOP || b == RG_BASE_TOP) {
    return RG_BASE_TOP;
  }
  if (a >= 0 && b >= 0) {
    return a == b ? a : RG_BASE_ANY;
  }
  return a >= 0 ? a : b;
}

static int rg_base_difference(int a, int b) {
  if (a == RG_BASE_TOP || b == RG_BASE_TOP) {
    return RG_BASE_TOP;
  }
  return a >= 0 && b < 0 ? a : RG_BASE_ANY;
}

static int rg_base_result(RgMem *mem, const RmFunc *m, const RmInst *in) {
  switch (in->kind) {
  case RM_SYM:
    return rg_mem_class(mem, in->sym, RM_NONE);
  case RM_FRAME:
    return rg_mem_class(mem, NULL, in->obj);
  case RM_MV:
    return (in->flags & RM_F_ARRIVES) ? RG_BASE_ANY : rg_base_of(mem, in->rs1);
  case RM_EXT:
    return in->width * 8 >= m->xlen ? rg_base_of(mem, in->rs1) : RG_BASE_ANY;
  case RM_OP:
    if (in->op == RISCV_OP_ADDI) {
      return rg_base_of(mem, in->rs1);
    }
    if (in->op == RISCV_OP_ADD) {
      return rg_base_sum(rg_base_of(mem, in->rs1), rg_base_of(mem, in->rs2));
    }
    if (in->op == RISCV_OP_SUB) {
      return rg_base_difference(rg_base_of(mem, in->rs1),
                                rg_base_of(mem, in->rs2));
    }
    return RG_BASE_ANY;
  default:
    return RG_BASE_ANY;
  }
}

static int rg_base_meet(int old, int found) {
  if (old == RG_BASE_TOP || old == found) {
    return found;
  }
  return found == RG_BASE_TOP ? old : RG_BASE_ANY;
}

static int rg_base_round(RgMem *mem, const RmFunc *m) {
  int changed = 0;
  int i;
  for (i = 0; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    int regs[40];
    int n = rm_defs(in, regs);
    int k;
    for (k = 0; k < n; k++) {
      int v = regs[k] - RM_VREG0;
      int found;
      if (!rm_is_vreg(regs[k])) {
        continue;
      }
      found = regs[k] == in->rd && in->kind != RM_CALL &&
                      in->kind != RM_ENTRY && in->kind != RM_STORE_SYM
                  ? rg_base_result(mem, m, in)
                  : RG_BASE_ANY;
      found = rg_base_meet(mem->base[v], found);
      if (found != mem->base[v]) {
        mem->base[v] = found;
        changed = 1;
      }
    }
  }
  return changed;
}

static int rg_keeps_base(const RmFunc *m, const RmInst *in, int reg) {
  if (rg_mem_is_load(in) || rg_mem_is_store(in)) {
    return in->kind == RM_OP && in->obj < 0 && in->rs1 == reg &&
           !(rg_mem_is_store(in) && in->rs2 == reg);
  }
  if (in->kind == RM_MV) {
    return !(in->flags & RM_F_ARRIVES) && rm_is_vreg(in->rd);
  }
  if (in->kind == RM_EXT) {
    return in->width * 8 >= m->xlen && rm_is_vreg(in->rd);
  }
  if (in->kind != RM_OP || !rm_is_vreg(in->rd)) {
    return 0;
  }
  return in->op == RISCV_OP_ADDI || in->op == RISCV_OP_ADD ||
         (in->op == RISCV_OP_SUB && in->rs1 == reg && in->rs2 != reg);
}

static void rg_mark_merged(RgMem *mem, const RmFunc *m, const RmInst *in) {
  int found;
  if (!rm_is_vreg(in->rd) || in->kind == RM_CALL || in->kind == RM_ENTRY ||
      in->kind == RM_STORE_SYM) {
    return;
  }
  found = rg_base_result(mem, m, in);
  if (found >= 0 && rg_base_of(mem, in->rd) != found) {
    mem->exposed[found] = 1;
  }
}

static void rg_mark_exposed(RgMem *mem, const RmFunc *m) {
  int i;
  for (i = 0; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    int regs[40];
    int n = rm_uses(in, regs);
    int memory = rg_mem_is_load(in) || rg_mem_is_store(in);
    int k;
    rg_mark_merged(mem, m, in);
    for (k = 0; k < n; k++) {
      int base = rg_base_of(mem, regs[k]);
      if (base < 0) {
        continue;
      }
      if (!rg_keeps_base(m, in, regs[k]) ||
          (!memory && rg_base_of(mem, in->rd) != base)) {
        mem->exposed[base] = 1;
      }
    }
  }
}

static int rg_site_of(RgMem *mem, const RmInst *in) {
  int base;
  if (rg_mem_is_call(in)) {
    return RG_SITE_CALL;
  }
  if (!rg_mem_is_load(in) && !rg_mem_is_store(in)) {
    return RG_SITE_NONE;
  }
  if (in->kind != RM_OP) {
    base = rg_mem_class(mem, in->sym, RM_NONE);
  } else if (in->obj >= 0) {
    base = rg_mem_class(mem, NULL, in->obj);
  } else {
    base = rg_base_of(mem, in->rs1);
  }
  return base >= 0 ? base + 1 : 0;
}

static int rg_mem_classify(RgMem *mem, const RmFunc *m) {
  int n = m->nvreg - RM_VREG0;
  int i;
  int round;
  mem->base = malloc(((size_t)n + 1) * sizeof(int));
  mem->site = malloc(((size_t)m->count + 1) * sizeof(int));
  if (!mem->base || !mem->site) {
    return 0;
  }
  for (i = 0; i < n; i++) {
    mem->base[i] = RG_BASE_TOP;
  }
  for (round = 0; round < 64 && rg_base_round(mem, m); round++) {
  }
  if (round == 64) {
    return 0;
  }
  for (i = 0; i < n; i++) {
    if (mem->base[i] == RG_BASE_TOP) {
      mem->base[i] = RG_BASE_ANY;
    }
  }
  for (i = 0; i < m->count; i++) {
    mem->site[i] = rg_site_of(mem, &m->code[i]);
  }
  rg_mark_exposed(mem, m);
  mem->ncomp = mem->nclass + 2;
  return 1;
}

void rg_mem_step(const RgMem *mem, const RmFunc *m, int at, int *vec) {
  int site = mem->site[at];
  int version = at + 1;
  if (site == RG_SITE_CALL) {
    vec[0] = version;
    vec[1] = version;
    return;
  }
  if (site == RG_SITE_NONE || !rg_mem_is_store(&m->code[at])) {
    return;
  }
  if (site == 0) {
    vec[0] = version;
    vec[1] = version;
    return;
  }
  vec[site + 1] = version;
  if (mem->exposed[site - 1]) {
    vec[0] = version;
  }
}

void rg_mem_key(const RgMem *mem, int site, const int *vec, int *v0, int *v1) {
  if (site <= 0) {
    *v0 = vec[0];
    *v1 = -1;
  } else if (mem->exposed[site - 1]) {
    *v0 = vec[site + 1];
    *v1 = vec[1];
  } else {
    *v0 = vec[site + 1];
    *v1 = -2;
  }
}

static int rg_flow_join(const RgMem *mem, const RmCfg *g, int block, int comp,
                        int merge, int sticky) {
  int *in = mem->in + (size_t)block * mem->ncomp;
  int found = RG_VERSION_TOP;
  int p;
  if (sticky && in[comp] == merge) {
    return 0;
  }
  for (p = g->pred_start[block]; p < g->pred_start[block + 1]; p++) {
    int v = mem->out[(size_t)g->pred_list[p] * mem->ncomp + comp];
    if (v == RG_VERSION_TOP || (!sticky && v == merge)) {
      continue;
    }
    if (found != RG_VERSION_TOP && found != v) {
      found = merge;
      break;
    }
    found = v;
  }
  if (found == in[comp]) {
    return 0;
  }
  in[comp] = found;
  return 1;
}

static int rg_flow_block(const RgMem *mem, const RmFunc *m, const RmCfg *g,
                         int block, int sticky) {
  int *in = mem->in + (size_t)block * mem->ncomp;
  int *out = mem->out + (size_t)block * mem->ncomp;
  int changed = 0;
  int comp;
  int i;
  for (comp = 0; block != 0 && comp < mem->ncomp; comp++) {
    changed |= rg_flow_join(mem, g, block, comp, m->count + 1 + block,
                            sticky);
  }
  memcpy(out, in, (size_t)mem->ncomp * sizeof(int));
  for (i = g->b.first[block]; i <= g->b.last[block]; i++) {
    rg_mem_step(mem, m, i, out);
  }
  return changed;
}

static int rg_mem_flow(RgMem *mem, const RmFunc *m, const RmCfg *g) {
  size_t cells = (size_t)g->b.count * mem->ncomp;
  size_t k;
  int round;
  int changed = 1;
  mem->nblock = g->b.count;
  mem->in = malloc((cells + 1) * sizeof(int));
  mem->out = malloc((cells + 1) * sizeof(int));
  if (!mem->in || !mem->out) {
    return 0;
  }
  for (k = 0; k < cells; k++) {
    mem->in[k] = RG_VERSION_TOP;
    mem->out[k] = RG_VERSION_TOP;
  }
  for (k = 0; k < (size_t)mem->ncomp; k++) {
    mem->in[k] = 0;
  }
  for (round = 0; changed && round < RG_FLOW_ROUNDS; round++) {
    int sticky = mem->sticky || round >= RG_FLOW_ROUNDS / 2;
    int at;
    changed = 0;
    for (at = 0; at < g->reachable; at++) {
      changed |= rg_flow_block(mem, m, g, g->order[at], sticky);
    }
    if (round == 0) {
      changed = 1;
    }
  }
  return !changed;
}

int rg_mem_build(RgMem *mem, const RmFunc *m, const RmCfg *g) {
  memset(mem, 0, sizeof(*mem));
  mem->sticky = rm_pass_skipped("graph-versions");
  if (!rg_mem_classify(mem, m) || !rg_mem_flow(mem, m, g)) {
    rg_mem_free(mem);
    return 0;
  }
  return 1;
}
