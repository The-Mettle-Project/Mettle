#include "codegen/binary/riscv_mir_egraph.h"
#include "common.h"

#include <stdlib.h>
#include <string.h>

#define RG_INFINITE 1e300
#define RG_DEPTH 48
#define RG_EXTRACT_ROUNDS 8
#define RG_VERIFY_WORDS (1 << 22)

typedef struct {
  RgBuild *b;
  RmFunc *m;
  const RmInst *code;
  RgOut out;
  double *cost;
  int *best;
  unsigned char *needed;
  int *reg;
  int *reg_block;
  int *scope_next;
  int *scope_head;
  int64_t *freq;
  int *loop_exit;
  double bytes_scale;
  double time_scale;
  int block;
  int anchor;
  int depth;
  int strict;
  int no_hoist;
  int no_loads;
  int *dbg;
  int *dbg_block;
} RgElab;

static int rg_dbg_classes(RgElab *e);

static void rg_elab_free(RgElab *e) {
  int k;
  for (k = 0; e->out.body && k < e->b->ssa.nblock; k++) {
    free(e->out.body[k].v);
  }
  free(e->out.body);
  free(e->out.term);
  free(e->out.has_term);
  free(e->out.phi_dst);
  free(e->out.arg_reg);
  free(e->out.arg_imm);
  free(e->out.arg_const);
  free(e->cost);
  free(e->best);
  free(e->needed);
  free(e->reg);
  free(e->reg_block);
  free(e->scope_next);
  free(e->scope_head);
  free(e->freq);
  free(e->loop_exit);
  free(e->dbg);
  free(e->dbg_block);
}

static void rg_scales(RgElab *e) {
  const RmFunc *m = e->m;
  double bytes = 3.0 * m->count + 1.0;
  double time = 1.0;
  int i;
  for (i = 0; i < m->count; i++) {
    time += 2.0 * (double)e->freq[e->b->ssa.g.b.block_of[i]];
  }
  e->bytes_scale = 1.0 / bytes;
  e->time_scale = 1.0 / time;
  if (rm_objective() == RM_OBJECTIVE_SIZE) {
    e->time_scale *= 1e-6;
  } else if (rm_objective() == RM_OBJECTIVE_SPEED) {
    e->bytes_scale *= 1e-6;
  }
}

static void rg_loop_exits(RgElab *e) {
  const RgSsa *s = &e->b->ssa;
  const RmCfg *g = &s->g;
  int loop;
  int k;
  int j;
  for (loop = 0; loop < g->nloops; loop++) {
    int meet = RG_NONE;
    for (k = 0; k < g->b.count; k++) {
      int leaves = 0;
      for (j = 0; j < 2 && rm_cfg_in_loop(g, loop, k); j++) {
        int to = g->b.succ[k][j];
        leaves |= to >= 0 && !rm_cfg_in_loop(g, loop, to);
      }
      if (!leaves) {
        continue;
      }
      if (meet < 0) {
        meet = k;
      }
      while (!rg_ssa_dominates(s, meet, k)) {
        meet = g->idom[meet];
      }
    }
    e->loop_exit[loop] = meet;
  }
}

static int rg_elab_init(RgElab *e, RgBuild *b) {
  const RgSsa *s = &b->ssa;
  size_t nodes = (size_t)b->graph.count + 1;
  size_t blocks = (size_t)s->nblock + 1;
  size_t i;
  int measured;
  memset(e, 0, sizeof(*e));
  e->b = b;
  e->m = b->m;
  e->code = b->m->code;
  e->out.s = &b->ssa;
  e->out.m = b->m;
  e->out.body = calloc(blocks, sizeof(*e->out.body));
  e->out.term = calloc(blocks, sizeof(*e->out.term));
  e->out.has_term = calloc(blocks, 1);
  e->out.phi_dst = malloc(((size_t)s->nphi + 1) * sizeof(int));
  e->out.arg_reg = malloc(((size_t)s->nargs + 1) * sizeof(int));
  e->out.arg_imm = calloc((size_t)s->nargs + 1, sizeof(int64_t));
  e->out.arg_const = calloc((size_t)s->nargs + 1, 1);
  e->cost = malloc(nodes * sizeof(double));
  e->best = malloc(nodes * sizeof(int));
  e->needed = calloc(nodes, 1);
  e->reg = malloc(nodes * sizeof(int));
  e->reg_block = malloc(nodes * sizeof(int));
  e->scope_next = malloc(nodes * sizeof(int));
  e->scope_head = malloc(blocks * sizeof(int));
  e->freq = malloc(blocks * sizeof(int64_t));
  e->loop_exit = malloc(((size_t)s->g.nloops + 1) * sizeof(int));
  if (!e->out.body || !e->out.term || !e->out.has_term || !e->out.phi_dst ||
      !e->out.arg_reg || !e->out.arg_imm || !e->out.arg_const || !e->cost ||
      !e->best || !e->needed || !e->reg || !e->reg_block || !e->scope_next ||
      !e->scope_head || !e->freq || !e->loop_exit) {
    return 0;
  }
  for (i = 0; i < nodes; i++) {
    e->cost[i] = RG_INFINITE;
    e->best[i] = RG_NONE;
    e->reg[i] = RG_NONE;
  }
  if (!rg_dbg_classes(e)) {
    return 0;
  }
  for (i = 0; i < blocks; i++) {
    e->scope_head[i] = RG_NONE;
  }
  measured = rm_profile_active();
  if (measured) {
    rm_profile_pause(1);
  }
  rm_block_frequencies(e->m, &s->g, e->freq);
  if (measured) {
    rm_profile_pause(0);
  }
  rg_scales(e);
  rg_loop_exits(e);
  e->anchor = RG_NONE;
  e->strict = !rm_pass_skipped("graph-strict");
  e->no_hoist = rm_pass_skipped("graph-hoist");
  e->no_loads = rm_pass_skipped("graph-loads");
  return 1;
}

static void rg_constant_price(int64_t v, double *bytes, double *weight) {
  *weight = 2;
  if (v >= -32 && v <= 31) {
    *bytes = 2;
  } else if (v >= -2048 && v <= 2047) {
    *bytes = 4;
  } else if (v == (int64_t)(int32_t)v) {
    *bytes = 7;
    *weight = 4;
  } else {
    *bytes = 16;
    *weight = 8;
  }
}

static void rg_op_price(const RgNode *n, double *bytes, double *weight) {
  int small = n->imm >= -32 && n->imm <= 31;
  *bytes = 4;
  *weight = 2;
  switch (n->op) {
  case RISCV_OP_ADD:
  case RISCV_OP_SUB:
  case RISCV_OP_AND:
  case RISCV_OP_OR:
  case RISCV_OP_XOR:
  case RISCV_OP_ADDW:
  case RISCV_OP_SUBW:
  case RISCV_OP_SLLI:
  case RISCV_OP_SRLI:
  case RISCV_OP_SRAI:
    *bytes = 3;
    break;
  case RISCV_OP_ADDI:
  case RISCV_OP_ADDIW:
  case RISCV_OP_ANDI:
    *bytes = small ? 3 : 4;
    break;
  case RISCV_OP_MUL:
  case RISCV_OP_MULH:
  case RISCV_OP_MULHSU:
  case RISCV_OP_MULHU:
  case RISCV_OP_MULW:
    *weight = 4;
    break;
  case RISCV_OP_DIV:
  case RISCV_OP_DIVU:
  case RISCV_OP_REM:
  case RISCV_OP_REMU:
  case RISCV_OP_DIVW:
  case RISCV_OP_DIVUW:
  case RISCV_OP_REMW:
  case RISCV_OP_REMUW:
    *weight = 68;
    break;
  default:
    break;
  }
}

static void rg_price(const RgElab *e, const RgNode *n, double *bytes,
                     double *weight) {
  *bytes = 4;
  *weight = 2;
  switch (n->kind) {
  case RG_LI:
    rg_constant_price(n->imm, bytes, weight);
    break;
  case RG_OP:
    rg_op_price(n, bytes, weight);
    break;
  case RG_EXT:
    if (n->width == 4 && !(n->flags & RM_F_UNSIGNED)) {
      *bytes = 3;
    } else if (n->width != 1 || !(n->flags & RM_F_UNSIGNED)) {
      *bytes = 6;
      *weight = 4;
    }
    break;
  case RG_SYM:
  case RG_FUNC:
    *bytes = 8;
    *weight = 4;
    break;
  case RG_FRAME:
    *bytes = 3;
    break;
  case RG_LOAD:
    *bytes = n->base == RG_BASE_SYM ? 8 : 3;
    *weight = n->base == RG_BASE_SYM ? 6 : 4;
    break;
  default:
    *bytes = 0;
    *weight = 0;
    break;
  }
  (void)e;
}

static double rg_class_cost(const RgElab *e, int cls) {
  return cls < 0 ? 0.0 : e->cost[rg_find(&e->b->graph, cls)];
}

static double rg_node_cost(const RgElab *e, int id) {
  const RgNode *n = &e->b->graph.node[id];
  double bytes;
  double weight;
  double own;
  if (n->kind == RG_PHI || n->kind == RG_OPAQUE ||
      (n->kind == RG_LI && n->imm == 0)) {
    return 0.0;
  }
  if (n->kind == RG_LOAD && n->seeded) {
    return RG_INFINITE;
  }
  rg_price(e, n, &bytes, &weight);
  own = bytes * e->bytes_scale +
        weight * (double)e->freq[n->block] * e->time_scale;
  return own + rg_class_cost(e, n->a) + rg_class_cost(e, n->b);
}

static int rg_extract(RgElab *e) {
  const RgGraph *g = &e->b->graph;
  int round;
  int changed = 1;
  for (round = 0; changed && round < RG_EXTRACT_ROUNDS; round++) {
    int id;
    changed = 0;
    for (id = 0; id < g->count; id++) {
      int root = rg_find(g, id);
      double cost = rg_node_cost(e, id);
      if (cost < e->cost[root]) {
        e->cost[root] = cost;
        e->best[root] = id;
        changed = 1;
      }
    }
    rm_work(e->m, g->count);
  }
  return 1;
}

static void rg_need(RgElab *e, int cls, int *stack, int *depth) {
  int root = cls < 0 ? RG_NONE : rg_find(&e->b->graph, cls);
  if (root >= 0 && !e->needed[root]) {
    e->needed[root] = 1;
    stack[(*depth)++] = root;
  }
}

static int rg_mark_needed(RgElab *e) {
  const RgGraph *g = &e->b->graph;
  int *stack = malloc(((size_t)g->count + 1) * sizeof(int));
  int depth = 0;
  int i;
  if (!stack) {
    return 0;
  }
  for (i = 0; i < e->m->count; i++) {
    if (e->b->site[i].kind == RG_SITE_SKELETON) {
      rg_need(e, e->b->site[i].rs1, stack, &depth);
      rg_need(e, e->b->site[i].rs2, stack, &depth);
    }
  }
  for (i = 0; i < e->b->ssa.nargs; i++) {
    rg_need(e, e->b->arg_class[i], stack, &depth);
  }
  while (depth > 0) {
    int node = g->head[stack[--depth]];
    for (; node >= 0; node = g->node[node].next) {
      rg_need(e, g->node[node].a, stack, &depth);
      rg_need(e, g->node[node].b, stack, &depth);
    }
  }
  free(stack);
  return 1;
}

static void rg_bind(RgElab *e, int root, int reg, int block) {
  if (e->reg[root] != RG_NONE) {
    return;
  }
  e->reg[root] = reg;
  e->reg_block[root] = block;
  e->scope_next[root] = e->scope_head[block];
  e->scope_head[block] = root;
}

static void rg_unbind(RgElab *e, int block) {
  int root = e->scope_head[block];
  while (root >= 0) {
    e->reg[root] = RG_NONE;
    root = e->scope_next[root];
  }
  e->scope_head[block] = RG_NONE;
}

static int rg_place(RgElab *e, int root, int original);

static int rg_resolve(RgElab *e, int cls, int zero_ok) {
  const RgGraph *g = &e->b->graph;
  int root = rg_find(g, cls);
  int64_t value;
  if (root < 0) {
    return RM_NONE;
  }
  if (zero_ok && rg_is_constant(g, root, &value) && value == 0) {
    return RISCV_ZERO;
  }
  return e->reg[root] != RG_NONE ? e->reg[root] : rg_place(e, root, RG_NONE);
}

static int rg_defined_above(const RgElab *e, int cls, int reg, int block) {
  int root;
  if (reg == RM_NONE || reg == RISCV_ZERO) {
    return 1;
  }
  root = rg_find(&e->b->graph, cls);
  return rg_ssa_dominates(&e->b->ssa, e->reg_block[root], block);
}

static int rg_runs_once_entered(const RgElab *e, int loop, int from) {
  int meet = e->loop_exit[loop];
  return meet < 0 || rg_ssa_dominates(&e->b->ssa, from, meet);
}

static int rg_load_valid(const RgElab *e, const RgNode *n, int block) {
  const RgMem *mem = &e->b->mem;
  int v0;
  int v1;
  if (n->base == RG_BASE_REG || e->no_loads) {
    return 0;
  }
  rg_mem_key(mem, n->site, mem->out + (size_t)block * mem->ncomp, &v0, &v1);
  return v0 == n->ver0 && v1 == n->ver1;
}

static int rg_can_hoist(const RgElab *e, const RgNode *n, int a, int b,
                        int loop, int from) {
  const RmCfg *g = &e->b->ssa.g;
  int pre = g->loop_pre[loop];
  if (pre < 0 || !rg_defined_above(e, n->a, a, pre) ||
      !rg_defined_above(e, n->b, b, pre) || e->freq[pre] > e->freq[from]) {
    return 0;
  }
  if (n->kind == RG_LOAD && !rg_load_valid(e, n, pre)) {
    return 0;
  }
  if (e->strict && (g->b.succ[pre][1] >= 0 ||
                    !rg_runs_once_entered(e, loop, from))) {
    return 0;
  }
  return 1;
}

static int rg_target(const RgElab *e, const RgNode *n, int a, int b) {
  const RmCfg *g = &e->b->ssa.g;
  int at = e->block;
  while (!e->no_hoist) {
    int loop = g->block_loop[at];
    if (loop < 0 || !rg_can_hoist(e, n, a, b, loop, at)) {
      break;
    }
    at = g->loop_pre[loop];
  }
  return at;
}

static void rg_node_inst(const RgNode *n, int rd, int a, int b, RmInst *in) {
  switch (n->kind) {
  case RG_LI:
    rm_fill(in, RM_LI, RISCV_OP_INVALID, rd, RM_NONE, RM_NONE, n->imm,
            RM_NONE);
    break;
  case RG_EXT:
    rm_fill(in, RM_EXT, RISCV_OP_INVALID, rd, a, RM_NONE, 0, RM_NONE);
    in->width = n->width;
    in->flags = n->flags;
    break;
  case RG_SYM:
  case RG_FUNC:
    rm_fill(in, n->kind == RG_SYM ? RM_SYM : RM_FUNC, RISCV_OP_INVALID, rd,
            RM_NONE, RM_NONE, n->imm, RM_NONE);
    in->sym = n->sym;
    break;
  case RG_FRAME:
    rm_fill(in, RM_FRAME, RISCV_OP_INVALID, rd, RM_NONE, RM_NONE, n->imm,
            n->obj);
    break;
  case RG_LOAD:
    if (n->base == RG_BASE_SYM) {
      rm_fill(in, RM_LOAD_SYM, (RiscvOp)n->op, rd, RM_NONE, RM_NONE, n->imm,
              RM_NONE);
      in->sym = n->sym;
    } else {
      rm_fill(in, RM_OP, (RiscvOp)n->op, rd,
              n->base == RG_BASE_REG ? a : RM_NONE, RM_NONE, n->imm,
              n->base == RG_BASE_OBJ ? n->obj : RM_NONE);
    }
    break;
  default:
    rm_fill(in, RM_OP, (RiscvOp)n->op, rd, a, b, n->imm, RM_NONE);
    break;
  }
}

static int rg_dbg_classes(RgElab *e) {
  size_t nodes = (size_t)e->b->graph.count + 1;
  int i;
  e->dbg = calloc(nodes, sizeof(int));
  e->dbg_block = calloc(nodes, sizeof(int));
  if (!e->dbg || !e->dbg_block) {
    return 0;
  }
  for (i = 0; i < e->m->count; i++) {
    const RgSite *site = &e->b->site[i];
    int root;
    if (e->code[i].dbg <= 0 || site->rd < 0 ||
        (site->kind != RG_SITE_VALUE && site->kind != RG_SITE_LOAD)) {
      continue;
    }
    root = rg_find(&e->b->graph, site->rd);
    e->dbg[root] = e->dbg[root] ? -1 : e->code[i].dbg;
    e->dbg_block[root] = e->b->ssa.g.b.block_of[i];
  }
  return 1;
}

static int rg_dbg_take(RgElab *e, int root, int at) {
  int dbg = e->dbg[root];
  if (dbg <= 0 || e->dbg_block[root] != at) {
    return 0;
  }
  e->dbg[root] = -1;
  return dbg;
}

static int rg_emit_node(RgElab *e, int root, int id) {
  const RgNode *n = &e->b->graph.node[id];
  RmInst in;
  int a = RM_NONE;
  int b = RM_NONE;
  int at;
  int rd;
  if (n->kind == RG_PHI || n->kind == RG_OPAQUE ||
      (n->kind == RG_LOAD && id != e->anchor)) {
    return RM_NONE;
  }
  if (n->a >= 0) {
    a = rg_resolve(e, n->a, n->kind == RG_OP);
    if (a == RM_NONE) {
      return RM_NONE;
    }
  }
  if (n->b >= 0) {
    b = rg_resolve(e, n->b, 1);
    if (b == RM_NONE) {
      return RM_NONE;
    }
  }
  if (e->reg[root] != RG_NONE) {
    return e->reg[root];
  }
  at = rg_target(e, n, a, b);
  rd = rm_vreg(e->m);
  if (rd == RM_NONE) {
    return RM_NONE;
  }
  rg_node_inst(n, rd, a, b, &in);
  in.dbg = rg_dbg_take(e, root, at);
  if (!rg_list_push(&e->out.body[at], &in)) {
    return RM_NONE;
  }
  rg_bind(e, root, rd, at);
  rm_work(e->m, 1);
  return rd;
}

static int rg_place(RgElab *e, int root, int original) {
  int reg = RM_NONE;
  if (e->depth >= RG_DEPTH || !rm_work(e->m, 1)) {
    return RM_NONE;
  }
  e->depth++;
  if (e->best[root] >= 0) {
    reg = rg_emit_node(e, root, e->best[root]);
  }
  if (reg == RM_NONE && original >= 0 && original != e->best[root]) {
    reg = rg_emit_node(e, root, original);
  }
  e->depth--;
  return reg;
}

static int rg_zero_allowed(const RmInst *in, int second) {
  if (in->kind == RM_BRANCH) {
    return 1;
  }
  return second && rg_mem_is_store(in);
}

static int rg_emit_skeleton(RgElab *e, int at) {
  const RgSite *site = &e->b->site[at];
  RmInst in = e->code[at];
  if (site->rs1 >= 0) {
    in.rs1 = rg_resolve(e, site->rs1, rg_zero_allowed(&in, 0));
    if (in.rs1 == RM_NONE) {
      return 0;
    }
  }
  if (site->rs2 >= 0) {
    in.rs2 = rg_resolve(e, site->rs2, rg_zero_allowed(&in, 1));
    if (in.rs2 == RM_NONE) {
      return 0;
    }
  }
  if (site->rd >= 0) {
    in.rd = rm_vreg(e->m);
    if (in.rd == RM_NONE) {
      return 0;
    }
    rg_bind(e, rg_find(&e->b->graph, site->rd), in.rd, e->block);
  }
  if (rm_ends_block(&in)) {
    e->out.term[e->block] = in;
    e->out.has_term[e->block] = 1;
    return 1;
  }
  return rg_list_push(&e->out.body[e->block], &in);
}

static int rg_emit_anchor(RgElab *e, int at) {
  const RgSite *site = &e->b->site[at];
  int root = rg_find(&e->b->graph, site->rd);
  int reg;
  if (root < 0 || !e->needed[root] || e->reg[root] != RG_NONE) {
    return root >= 0;
  }
  e->anchor = site->kind == RG_SITE_LOAD ? site->node : RG_NONE;
  reg = rg_place(e, root, site->node);
  e->anchor = RG_NONE;
  return reg != RM_NONE;
}

static int rg_argument(RgElab *e, int root, int at) {
  int anchor = e->b->arg_anchor ? e->b->arg_anchor[at] : RG_NONE;
  int reg;
  if (anchor < 0 || e->reg[root] != RG_NONE) {
    return rg_resolve(e, root, 0);
  }
  e->anchor = anchor;
  reg = rg_place(e, root, anchor);
  e->anchor = RG_NONE;
  return reg;
}

static int rg_emit_arguments(RgElab *e, int block) {
  const RgSsa *s = &e->b->ssa;
  const RgGraph *g = &e->b->graph;
  int j;
  for (j = 0; j < 2; j++) {
    int next = s->g.b.succ[block][j];
    int slot = next < 0 ? -1 : rg_ssa_slot(s, block, next);
    int q;
    for (q = next < 0 ? 0 : s->phi_start[next];
         next >= 0 && q < s->phi_start[next + 1]; q++) {
      int at = s->arg_start[q] + slot;
      int root = rg_find(g, e->b->arg_class[at]);
      int64_t value = 0;
      if (slot < 0 || root < 0) {
        return 0;
      }
      if (rg_is_constant(g, root, &value) &&
          (e->reg[root] == RG_NONE || (value >= -2048 && value <= 2047))) {
        e->out.arg_const[at] = 1;
        e->out.arg_imm[at] = value;
        e->out.arg_reg[at] = RM_NONE;
        continue;
      }
      e->out.arg_reg[at] = rg_argument(e, root, at);
      if (e->out.arg_reg[at] == RM_NONE) {
        return 0;
      }
    }
  }
  return 1;
}

static int rg_enter(RgElab *e, int block) {
  const RgSsa *s = &e->b->ssa;
  int q;
  int i;
  e->block = block;
  for (q = s->phi_start[block]; q < s->phi_start[block + 1]; q++) {
    int root = rg_find(&e->b->graph, e->b->phi_class[q]);
    e->out.phi_dst[q] = rm_vreg(e->m);
    if (e->out.phi_dst[q] == RM_NONE) {
      return 0;
    }
    rg_bind(e, root, e->out.phi_dst[q], block);
  }
  for (i = s->g.b.first[block]; i <= s->g.b.last[block]; i++) {
    int kind = e->b->site[i].kind;
    int ok = 1;
    if (kind == RG_SITE_SKELETON) {
      ok = rg_emit_skeleton(e, i);
    } else if (kind != RG_SITE_COPY) {
      ok = rg_emit_anchor(e, i);
    }
    if (!ok || e->m->exhausted || e->m->failed) {
      return 0;
    }
  }
  return rg_emit_arguments(e, block);
}

static int rg_walk(RgElab *e) {
  const RgSsa *s = &e->b->ssa;
  int n = s->nblock;
  int *stack = malloc(((size_t)n + 1) * sizeof(int));
  int *next = calloc((size_t)n + 1, sizeof(int));
  int depth = 0;
  int ok = stack && next;
  if (ok) {
    stack[depth++] = 0;
    ok = rg_enter(e, 0);
  }
  while (ok && depth > 0) {
    int top = stack[depth - 1];
    int at = s->child_start[top] + next[top];
    if (at < s->child_start[top + 1]) {
      int child = s->child_list[at];
      next[top]++;
      stack[depth++] = child;
      ok = rg_enter(e, child);
    } else {
      rg_unbind(e, top);
      depth--;
    }
  }
  free(stack);
  free(next);
  return ok;
}

static void rg_join_defined(const RmCfg *g, const uint64_t *out, size_t words,
                            int block, uint64_t *cur) {
  int first = 1;
  int p;
  size_t w;
  memset(cur, 0, words * sizeof(uint64_t));
  for (p = g->pred_start[block]; p < g->pred_start[block + 1]; p++) {
    const uint64_t *from = out + (size_t)g->pred_list[p] * words;
    if (g->number[g->pred_list[p]] < 0) {
      continue;
    }
    for (w = 0; w < words; w++) {
      cur[w] = first ? from[w] : (cur[w] & from[w]);
    }
    first = 0;
  }
}

static int rg_scan_defined(const RmFunc *m, const RmCfg *g, int block,
                           uint64_t *cur, int check) {
  int i;
  for (i = g->b.first[block]; i <= g->b.last[block]; i++) {
    int regs[40];
    int n = check ? rm_uses(&m->code[i], regs) : 0;
    int k;
    for (k = 0; k < n; k++) {
      if (rm_is_vreg(regs[k]) && !rm_bit(cur, regs[k] - RM_VREG0)) {
        return 0;
      }
    }
    n = rm_defs(&m->code[i], regs);
    for (k = 0; k < n; k++) {
      if (rm_is_vreg(regs[k])) {
        rm_bit_set(cur, regs[k] - RM_VREG0);
      }
    }
  }
  return 1;
}

static int rg_verify(const RmFunc *m) {
  RmCfg g;
  size_t words = ((size_t)(m->nvreg - RM_VREG0) + 64) / 64;
  uint64_t *out;
  uint64_t *cur;
  int changed = 1;
  int ok = 1;
  int at;
  if (!rm_cfg_build(m, &g)) {
    return 0;
  }
  if (words * (size_t)g.b.count > RG_VERIFY_WORDS) {
    rm_cfg_free(&g);
    return 0;
  }
  out = malloc(words * ((size_t)g.b.count + 1) * sizeof(uint64_t));
  cur = malloc(words * sizeof(uint64_t));
  if (!out || !cur) {
    free(out);
    free(cur);
    rm_cfg_free(&g);
    return 0;
  }
  memset(out, 0xff, words * (size_t)g.b.count * sizeof(uint64_t));
  while (changed) {
    changed = 0;
    for (at = 0; at < g.reachable; at++) {
      int block = g.order[at];
      uint64_t *mine = out + (size_t)block * words;
      rg_join_defined(&g, out, words, block, cur);
      rg_scan_defined(m, &g, block, cur, 0);
      if (memcmp(mine, cur, words * sizeof(uint64_t)) != 0) {
        memcpy(mine, cur, words * sizeof(uint64_t));
        changed = 1;
      }
    }
  }
  for (at = 0; ok && at < g.reachable; at++) {
    rg_join_defined(&g, out, words, g.order[at], cur);
    ok = rg_scan_defined(m, &g, g.order[at], cur, 1);
  }
  free(out);
  free(cur);
  rm_cfg_free(&g);
  return ok;
}

static int rg_run(RmFunc *trial) {
  RgBuild b;
  RgElab e;
  int ok;
  if (!rg_build(&b, trial)) {
    return 0;
  }
  ok = rg_elab_init(&e, &b) && rg_extract(&e) && rg_mark_needed(&e) &&
       rg_walk(&e) && rg_ssa_leave(&e.out);
  rg_elab_free(&e);
  rg_build_free(&b);
  return ok;
}

int rm_graph(RmFunc *m) {
  RmFunc trial;
  RmFunc old;
  int ok;
  rg_rules_dump_once();
  if (m->exhausted || m->failed || m->count > RG_MAX_INSTRUCTIONS) {
    return 0;
  }
  rm_drop_unreachable(m);
  if (!rm_copy(&trial, m)) {
    return 0;
  }
  ok = rg_run(&trial) && !trial.failed && !trial.exhausted &&
       rm_renumber(&trial);
  if (ok && !rg_verify(&trial)) {
    rm_pass_changed("graph-refused");
    ok = mettle_env_flag("METTLE_RISCV_CHECK");
  }
  if (!ok) {
    rm_free(&trial);
    return 0;
  }
  old = *m;
  *m = trial;
  m->color = NULL;
  rm_free(&old);
  return 1;
}

int rm_graph_early(RmFunc *m) {
  if (rm_pass_skipped("graph")) {
    return 0;
  }
  if (rm_pass_skipped("graph-early")) {
    return 1;
  }
  if (!rm_graph(m)) {
    return 0;
  }
  rm_pass_changed("graph");
  return rm_cleanup(m);
}

static int rm_graph_pays(const RmFunc *trial, const RmFunc *m) {
  int blurred = rm_profile_blurred(m) || rm_profile_blurred(trial);
  int pays;
  if (blurred) {
    rm_profile_pause(1);
  }
  pays = rm_trade_cost(trial->count, rm_exact_weight(trial)) <
         rm_trade_cost(m->count, rm_exact_weight(m));
  if (blurred) {
    rm_profile_pause(0);
  }
  return pays;
}

int rm_graph_late(RmFunc *m) {
  RmFunc trial;
  RmFunc old;
  if (rm_pass_skipped("graph-late") || m->exhausted || m->failed) {
    return !m->failed;
  }
  if (!rm_copy(&trial, m)) {
    return 1;
  }
  if (rm_graph(&trial) && rm_cleanup(&trial) && !trial.failed &&
      rm_graph_pays(&trial, m)) {
    old = *m;
    *m = trial;
    rm_free(&old);
    rm_pass_changed("graph");
    return 1;
  }
  rm_free(&trial);
  return 1;
}

int rm_graph_same(const RmFunc *a, const RmFunc *b) {
  int i;
  if (a->count != b->count || a->nvreg != b->nvreg) {
    return 0;
  }
  for (i = 0; i < a->count; i++) {
    const RmInst *x = &a->code[i];
    const RmInst *y = &b->code[i];
    if (x->kind != y->kind || x->op != y->op || x->flags != y->flags ||
        x->width != y->width || x->rd != y->rd || x->rs1 != y->rs1 ||
        x->rs2 != y->rs2 || x->obj != y->obj || x->imm != y->imm ||
        x->sym != y->sym || x->str != y->str || x->use_mask != y->use_mask ||
        x->def_mask != y->def_mask) {
      return 0;
    }
  }
  return 1;
}

int rm_graph_forced(void) { return rm_pass_skipped("classic"); }

static MTLC_THREAD_LOCAL int g_rm_graph_form = 0;

void rm_set_graph_form(int on) { g_rm_graph_form = on; }

int rm_graph_form(void) { return g_rm_graph_form; }
