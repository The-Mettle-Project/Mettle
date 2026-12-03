#include "codegen/binary/riscv_mir_egraph.h"

#include <stdlib.h>
#include <string.h>

void rg_graph_free(RgGraph *g) {
  free(g->node);
  free(g->parent);
  free(g->head);
  free(g->tail);
  free(g->size);
  free(g->attr);
  free(g->value);
  free(g->attr_sym);
  free(g->attr_obj);
  free(g->zeros);
  free(g->signs);
  free(g->bucket);
  memset(g, 0, sizeof(*g));
}

static int rg_resize(void **array, size_t count, size_t width) {
  void *grown = realloc(*array, count * width);
  if (!grown) {
    return 0;
  }
  *array = grown;
  return 1;
}

static int rg_graph_grow(RgGraph *g) {
  size_t cap = g->cap ? (size_t)g->cap * 2 : 256;
  int ok;
  if (g->count < g->cap) {
    return 1;
  }
  ok = rg_resize((void **)&g->node, cap, sizeof(*g->node));
  ok = ok && rg_resize((void **)&g->parent, cap, sizeof(int));
  ok = ok && rg_resize((void **)&g->head, cap, sizeof(int));
  ok = ok && rg_resize((void **)&g->tail, cap, sizeof(int));
  ok = ok && rg_resize((void **)&g->size, cap, sizeof(int));
  ok = ok && rg_resize((void **)&g->attr, cap, 1);
  ok = ok && rg_resize((void **)&g->value, cap, sizeof(int64_t));
  ok = ok && rg_resize((void **)&g->attr_sym, cap, sizeof(char *));
  ok = ok && rg_resize((void **)&g->attr_obj, cap, sizeof(int));
  ok = ok && rg_resize((void **)&g->zeros, cap, 1);
  ok = ok && rg_resize((void **)&g->signs, cap, 1);
  if (!ok) {
    g->failed = 1;
    return 0;
  }
  g->cap = (int)cap;
  return 1;
}

int rg_graph_init(RgGraph *g, RmFunc *m) {
  int i;
  memset(g, 0, sizeof(*g));
  g->m = m;
  g->xlen = m->xlen;
  g->max_nodes = RG_NODES_BASE + RG_NODES_PER_INSTRUCTION * m->count;
  g->max_rules = RG_RULES_BASE + (int64_t)RG_RULES_PER_INSTRUCTION * m->count;
  g->buckets = 1024;
  while (g->buckets < g->max_nodes * 2) {
    g->buckets *= 2;
  }
  g->bucket = malloc((size_t)g->buckets * sizeof(int));
  if (!g->bucket || !rg_graph_grow(g)) {
    rg_graph_free(g);
    return 0;
  }
  for (i = 0; i < g->buckets; i++) {
    g->bucket[i] = RG_NONE;
  }
  g->no_rules = rm_pass_skipped("graph-rules");
  return 1;
}

int rg_find(const RgGraph *g, int c) {
  while (c >= 0 && g->parent[c] != c) {
    g->parent[c] = g->parent[g->parent[c]];
    c = g->parent[c];
  }
  return c;
}

int64_t rg_wrap(const RgGraph *g, int64_t value) {
  return g->xlen == 32 ? (int64_t)(int32_t)(uint32_t)value : value;
}

void rg_node_clear(RgNode *n, RgKind kind) {
  memset(n, 0, sizeof(*n));
  n->kind = (unsigned char)kind;
  n->a = RG_NONE;
  n->b = RG_NONE;
  n->obj = RG_NONE;
  n->next = RG_NONE;
  n->hash_next = RG_NONE;
}

int rg_commutative(RiscvOp op) {
  switch (op) {
  case RISCV_OP_ADD:
  case RISCV_OP_ADDW:
  case RISCV_OP_AND:
  case RISCV_OP_OR:
  case RISCV_OP_XOR:
  case RISCV_OP_MUL:
  case RISCV_OP_MULW:
  case RISCV_OP_MULH:
  case RISCV_OP_MULHU:
    return 1;
  default:
    return 0;
  }
}

static unsigned rg_hash(const RgNode *n) {
  uint64_t h = (uint64_t)n->kind * 131 + n->op;
  h = h * 1000003u + n->width;
  h = h * 1000003u + n->base;
  h = h * 1000003u + n->flags;
  h = h * 1000003u + (uint64_t)(unsigned)n->a;
  h = h * 1000003u + (uint64_t)(unsigned)n->b;
  h = h * 1000003u + (uint64_t)(unsigned)n->obj;
  h = h * 1000003u + (uint64_t)n->imm;
  h = h * 1000003u + (uint64_t)(uintptr_t)n->sym;
  h = h * 1000003u + (uint64_t)(unsigned)n->ver0;
  h = h * 1000003u + (uint64_t)(unsigned)n->ver1;
  h = h * 1000003u + (uint64_t)(unsigned)n->site;
  return (unsigned)(h ^ (h >> 29));
}

static int rg_same(const RgNode *x, const RgNode *y) {
  return x->kind == y->kind && x->op == y->op && x->width == y->width &&
         x->base == y->base && x->flags == y->flags && x->a == y->a &&
         x->b == y->b && x->obj == y->obj && x->imm == y->imm &&
         x->sym == y->sym && x->ver0 == y->ver0 && x->ver1 == y->ver1 &&
         x->site == y->site;
}

static void rg_canonical(const RgGraph *g, RgNode *n) {
  n->a = n->a >= 0 ? rg_find(g, n->a) : RG_NONE;
  n->b = n->b >= 0 ? rg_find(g, n->b) : RG_NONE;
  if (n->kind == RG_OP && rg_commutative((RiscvOp)n->op) && n->a > n->b) {
    int t = n->a;
    n->a = n->b;
    n->b = t;
  }
  if (n->kind == RG_LI) {
    n->imm = rg_wrap(g, n->imm);
  }
}

static int rg_lookup_node(const RgGraph *g, const RgNode *key) {
  int at = g->bucket[rg_hash(key) & (unsigned)(g->buckets - 1)];
  while (at >= 0 && !rg_same(&g->node[at], key)) {
    at = g->node[at].hash_next;
  }
  return at;
}

int rg_lookup(const RgGraph *g, const RgNode *key) {
  RgNode k = *key;
  int found;
  rg_canonical(g, &k);
  found = rg_lookup_node(g, &k);
  return found >= 0 ? rg_find(g, found) : RG_NONE;
}

static int rg_new_node(RgGraph *g, const RgNode *from) {
  int id = g->count;
  if (!rg_graph_grow(g)) {
    return RG_NONE;
  }
  g->node[id] = *from;
  g->node[id].next = RG_NONE;
  g->node[id].hash_next = RG_NONE;
  g->node[id].block = g->block;
  g->parent[id] = id;
  g->head[id] = id;
  g->tail[id] = id;
  g->size[id] = 1;
  g->attr[id] = 0;
  g->value[id] = 0;
  g->attr_sym[id] = NULL;
  g->attr_obj[id] = RG_NONE;
  g->zeros[id] = 0;
  g->signs[id] = 1;
  g->count++;
  rm_work(g->m, RG_WORK_NODE);
  if (g->count > g->max_nodes) {
    g->over = 1;
  }
  return id;
}

int rg_leaf(RgGraph *g, RgKind kind) {
  RgNode n;
  rg_node_clear(&n, kind);
  return rg_new_node(g, &n);
}

static void rg_set_attributes(RgGraph *g, int id) {
  const RgNode *n = &g->node[id];
  if (n->kind == RG_LI) {
    g->attr[id] = RG_ATTR_CONST;
    g->value[id] = n->imm;
  } else if (n->kind == RG_SYM) {
    g->attr[id] = RG_ATTR_SYM;
    g->value[id] = n->imm;
    g->attr_sym[id] = n->sym;
  } else if (n->kind == RG_FRAME) {
    g->attr[id] = RG_ATTR_FRAME;
    g->value[id] = n->imm;
    g->attr_obj[id] = n->obj;
  }
}

int rg_make_node(RgGraph *g, const RgNode *key, int *node) {
  RgNode k = *key;
  unsigned slot;
  int id;
  rg_canonical(g, &k);
  id = rg_lookup_node(g, &k);
  if (id < 0) {
    id = rg_new_node(g, &k);
    if (id < 0) {
      *node = RG_NONE;
      return RG_NONE;
    }
    slot = rg_hash(&k) & (unsigned)(g->buckets - 1);
    g->node[id].hash_next = g->bucket[slot];
    g->bucket[slot] = id;
    rg_set_attributes(g, id);
    if (!g->over && !g->no_rules && g->depth < RG_RULE_DEPTH &&
        (k.kind == RG_OP || k.kind == RG_EXT)) {
      g->depth++;
      rg_rules_apply(g, id);
      g->depth--;
    }
  }
  *node = id;
  return rg_find(g, id);
}

int rg_make(RgGraph *g, const RgNode *key) {
  int node;
  return rg_make_node(g, key, &node);
}

int rg_constant(RgGraph *g, int64_t value) {
  RgNode n;
  rg_node_clear(&n, RG_LI);
  n.imm = value;
  return rg_make(g, &n);
}

int rg_is_constant(const RgGraph *g, int c, int64_t *value) {
  int root = rg_find(g, c);
  if (root < 0 || !(g->attr[root] & RG_ATTR_CONST)) {
    return 0;
  }
  *value = g->value[root];
  return 1;
}

void rg_fact(RgGraph *g, int c, int zeros, int signs) {
  int root = rg_find(g, c);
  if (root < 0) {
    return;
  }
  if (zeros > g->zeros[root]) {
    g->zeros[root] = (unsigned char)zeros;
  }
  if (signs > g->signs[root]) {
    g->signs[root] = (unsigned char)signs;
  }
}

void rg_union(RgGraph *g, int a, int b) {
  int keep = rg_find(g, a);
  int gone = rg_find(g, b);
  if (keep < 0 || gone < 0 || keep == gone) {
    return;
  }
  if (gone < keep) {
    int t = keep;
    keep = gone;
    gone = t;
  }
  g->parent[gone] = keep;
  g->node[g->tail[keep]].next = g->head[gone];
  g->tail[keep] = g->tail[gone];
  g->size[keep] += g->size[gone];
  if (!g->attr[keep] && g->attr[gone]) {
    g->attr[keep] = g->attr[gone];
    g->value[keep] = g->value[gone];
    g->attr_sym[keep] = g->attr_sym[gone];
    g->attr_obj[keep] = g->attr_obj[gone];
  }
  rg_fact(g, keep, g->zeros[gone], g->signs[gone]);
}

static int rg_rehash(RgGraph *g) {
  int merged = 0;
  int id;
  int i;
  for (i = 0; i < g->buckets; i++) {
    g->bucket[i] = RG_NONE;
  }
  for (id = 0; id < g->count; id++) {
    RgNode *n = &g->node[id];
    unsigned slot;
    int at;
    if (n->kind == RG_PHI || n->kind == RG_OPAQUE) {
      continue;
    }
    rg_canonical(g, n);
    at = rg_lookup_node(g, n);
    if (at >= 0) {
      if (rg_find(g, at) != rg_find(g, id)) {
        rg_union(g, at, id);
        merged = 1;
      }
      continue;
    }
    slot = rg_hash(n) & (unsigned)(g->buckets - 1);
    n->hash_next = g->bucket[slot];
    g->bucket[slot] = id;
  }
  return merged;
}

int rg_rebuild(RgGraph *g) {
  int round;
  int merged = 1;
  int any = 0;
  for (round = 0; merged && round < RG_CLOSURE_ROUNDS; round++) {
    merged = rg_rehash(g);
    any |= merged;
    if (!rm_work(g->m, g->count)) {
      break;
    }
  }
  return any;
}

void rg_build_free(RgBuild *b) {
  rg_graph_free(&b->graph);
  rg_mem_free(&b->mem);
  rg_ssa_free(&b->ssa);
  free(b->site);
  free(b->phi_class);
  free(b->arg_class);
  free(b->arg_anchor);
  free(b->cur);
  free(b->undo_var);
  free(b->undo_class);
  free(b->vec);
  free(b->zeros);
  free(b->signs);
  memset(b, 0, sizeof(*b));
}

static int rg_define(RgBuild *b, int reg, int cls) {
  int v = reg - RM_VREG0;
  if (cls < 0) {
    return 0;
  }
  if (b->undo_count == b->undo_cap) {
    size_t cap = b->undo_cap ? (size_t)b->undo_cap * 2 : 256;
    if (!rg_resize((void **)&b->undo_var, cap, sizeof(int)) ||
        !rg_resize((void **)&b->undo_class, cap, sizeof(int))) {
      return 0;
    }
    b->undo_cap = (int)cap;
  }
  b->undo_var[b->undo_count] = v;
  b->undo_class[b->undo_count] = b->cur[v];
  b->undo_count++;
  b->cur[v] = cls;
  if (b->known) {
    int z = b->zeros[v];
    int s = b->signs[v];
    if (b->m->xlen == 32) {
      z = z > 32 ? z - 32 : 0;
      s = s > 32 ? s - 32 : 1;
    }
    rg_fact(&b->graph, cls, z, s);
  }
  return 1;
}

static int rg_operand(RgBuild *b, int reg) {
  if (reg == RISCV_ZERO) {
    return rg_constant(&b->graph, 0);
  }
  return rm_is_vreg(reg) ? b->cur[reg - RM_VREG0] : RG_NONE;
}

static int rg_plain(int reg) { return reg == RISCV_ZERO || rm_is_vreg(reg); }

static int rg_is_copy(const RmFunc *m, const RmInst *in) {
  if ((in->flags & (RM_F_VOLATILE | RM_F_ARRIVES)) || !rm_is_vreg(in->rd) ||
      !rg_plain(in->rs1)) {
    return 0;
  }
  return in->kind == RM_MV || (in->kind == RM_EXT && in->width * 8 >= m->xlen);
}

static int rg_is_value(const RmInst *in) {
  RiscvFormat f;
  if (!rm_pure_value(in)) {
    return 0;
  }
  switch (in->kind) {
  case RM_LI:
  case RM_SYM:
  case RM_FUNC:
  case RM_FRAME:
    return 1;
  case RM_EXT:
    return rg_plain(in->rs1);
  case RM_OP:
    f = riscv_op_info((RiscvOp)in->op)->format;
    return rg_plain(in->rs1) && (f != RISCV_FMT_R || rg_plain(in->rs2));
  default:
    return 0;
  }
}

static int rg_is_load(const RmInst *in) {
  return rg_mem_is_load(in) && !(in->flags & RM_F_VOLATILE) &&
         rm_is_vreg(in->rd) &&
         (in->kind == RM_LOAD_SYM || in->obj >= 0 || rm_is_vreg(in->rs1));
}

static int rg_value_key(RgBuild *b, const RmInst *in, RgNode *key) {
  switch (in->kind) {
  case RM_LI:
    rg_node_clear(key, RG_LI);
    key->imm = in->imm;
    return 1;
  case RM_SYM:
    rg_node_clear(key, RG_SYM);
    key->sym = rg_mem_symbol(&b->mem, in->sym);
    key->imm = in->imm;
    return 1;
  case RM_FUNC:
    rg_node_clear(key, RG_FUNC);
    key->sym = in->sym;
    key->imm = in->imm;
    return 1;
  case RM_FRAME:
    rg_node_clear(key, RG_FRAME);
    key->obj = in->obj;
    key->imm = in->imm;
    return 1;
  case RM_EXT:
    rg_node_clear(key, RG_EXT);
    key->width = in->width;
    key->flags = in->flags & RM_F_UNSIGNED;
    key->a = rg_operand(b, in->rs1);
    return key->a >= 0;
  default:
    rg_node_clear(key, RG_OP);
    key->op = in->op;
    key->a = rg_operand(b, in->rs1);
    if (riscv_op_info((RiscvOp)in->op)->format == RISCV_FMT_R) {
      key->b = rg_operand(b, in->rs2);
      return key->a >= 0 && key->b >= 0;
    }
    key->imm = in->imm;
    return key->a >= 0;
  }
}

static int rg_address(RgBuild *b, const RmInst *in, RgNode *key) {
  const RgGraph *g = &b->graph;
  int root;
  key->imm = in->imm;
  if (in->kind != RM_OP) {
    key->base = RG_BASE_SYM;
    key->sym = rg_mem_symbol(&b->mem, in->sym);
    return 1;
  }
  if (in->obj >= 0) {
    key->base = RG_BASE_OBJ;
    key->obj = in->obj;
    return 1;
  }
  root = rm_is_vreg(in->rs1) ? rg_find(g, b->cur[in->rs1 - RM_VREG0]) : RG_NONE;
  if (root < 0) {
    return 0;
  }
  if (g->attr[root] & RG_ATTR_SYM) {
    key->base = RG_BASE_SYM;
    key->sym = g->attr_sym[root];
    key->imm = in->imm + g->value[root];
  } else if (g->attr[root] & RG_ATTR_FRAME) {
    key->base = RG_BASE_OBJ;
    key->obj = g->attr_obj[root];
    key->imm = in->imm + g->value[root];
  } else {
    key->base = RG_BASE_REG;
    key->a = root;
  }
  return 1;
}

static int rg_load_key(RgBuild *b, const RmInst *in, int at, RiscvOp op,
                       RgNode *key) {
  rg_node_clear(key, RG_LOAD);
  key->op = (unsigned char)op;
  if (!rg_address(b, in, key)) {
    return 0;
  }
  key->site = b->mem.site[at];
  rg_mem_key(&b->mem, key->site, b->vec, &key->ver0, &key->ver1);
  return 1;
}

static int rg_stored_value(RgBuild *b, int value, int bytes, int is_unsigned) {
  RgNode ext;
  if (bytes * 8 >= b->m->xlen) {
    return value;
  }
  rg_node_clear(&ext, RG_EXT);
  ext.width = (unsigned char)bytes;
  ext.flags = is_unsigned ? RM_F_UNSIGNED : 0;
  ext.a = value;
  return rg_make(&b->graph, &ext);
}

static int rg_seed(RgBuild *b, const RmInst *in, int at, int value,
                   RiscvOp load, int bytes, int is_unsigned) {
  RgNode key;
  int node;
  int cls;
  int same;
  if (!rg_load_key(b, in, at, load, &key)) {
    return 1;
  }
  key.seeded = 1;
  cls = rg_make_node(&b->graph, &key, &node);
  same = rg_stored_value(b, value, bytes, is_unsigned);
  if (cls < 0 || same < 0) {
    return 0;
  }
  b->graph.node[node].seeded = 1;
  rg_union(&b->graph, cls, same);
  return 1;
}

static int rg_forward_store(RgBuild *b, const RmInst *in, int at) {
  int value = rg_operand(b, in->rs2);
  if ((in->flags & RM_F_VOLATILE) || value < 0 || b->no_forward) {
    return 1;
  }
  switch (in->op) {
  case RISCV_OP_SB:
    return rg_seed(b, in, at, value, RISCV_OP_LB, 1, 0) &&
           rg_seed(b, in, at, value, RISCV_OP_LBU, 1, 1);
  case RISCV_OP_SH:
    return rg_seed(b, in, at, value, RISCV_OP_LH, 2, 0) &&
           rg_seed(b, in, at, value, RISCV_OP_LHU, 2, 1);
  case RISCV_OP_SW:
    return rg_seed(b, in, at, value, RISCV_OP_LW, 4, 0) &&
           (b->m->xlen == 32 ||
            rg_seed(b, in, at, value, RISCV_OP_LWU, 4, 1));
  case RISCV_OP_SD:
    return rg_seed(b, in, at, value, RISCV_OP_LD, 8, 0);
  default:
    return 1;
  }
}

static int rg_used(const RmInst *in, int reg) {
  int regs[40];
  int n = rm_uses(in, regs);
  int k;
  for (k = 0; k < n; k++) {
    if (regs[k] == reg) {
      return 1;
    }
  }
  return 0;
}

static int rg_skeleton(RgBuild *b, const RmInst *in, int at) {
  RgSite *site = &b->site[at];
  site->kind = RG_SITE_SKELETON;
  if (rm_is_vreg(in->rs1) && rg_used(in, in->rs1)) {
    site->rs1 = b->cur[in->rs1 - RM_VREG0];
    if (site->rs1 < 0) {
      return 0;
    }
  }
  if (rm_is_vreg(in->rs2) && rg_used(in, in->rs2)) {
    site->rs2 = b->cur[in->rs2 - RM_VREG0];
    if (site->rs2 < 0) {
      return 0;
    }
  }
  rg_mem_step(&b->mem, b->m, at, b->vec);
  if (rg_mem_is_store(in) && !rg_forward_store(b, in, at)) {
    return 0;
  }
  if (rm_is_vreg(in->rd) && in->kind != RM_LABEL && in->kind != RM_JUMP &&
      in->kind != RM_BRANCH && in->kind != RM_RET) {
    int regs[40];
    int n = rm_defs(in, regs);
    int k;
    for (k = 0; k < n; k++) {
      if (regs[k] == in->rd) {
        site->rd = rg_leaf(&b->graph, RG_OPAQUE);
        return rg_define(b, in->rd, site->rd);
      }
    }
  }
  return 1;
}

static int rg_visit(RgBuild *b, int at) {
  const RmInst *in = &b->m->code[at];
  RgSite *site = &b->site[at];
  RgNode key;
  site->rd = RG_NONE;
  site->rs1 = RG_NONE;
  site->rs2 = RG_NONE;
  site->node = RG_NONE;
  if (rg_is_copy(b->m, in)) {
    site->kind = RG_SITE_COPY;
    site->rd = rg_operand(b, in->rs1);
    return rg_define(b, in->rd, site->rd);
  }
  if (rg_is_value(in)) {
    site->kind = RG_SITE_VALUE;
    if (!rg_value_key(b, in, &key)) {
      return 0;
    }
    site->rd = rg_make_node(&b->graph, &key, &site->node);
    return rg_define(b, in->rd, site->rd);
  }
  if (rg_is_load(in)) {
    site->kind = RG_SITE_LOAD;
    if (!rg_load_key(b, in, at, (RiscvOp)in->op, &key)) {
      return 0;
    }
    site->rd = rg_make_node(&b->graph, &key, &site->node);
    return rg_define(b, in->rd, site->rd);
  }
  return rg_skeleton(b, in, at);
}

static int rg_enter(RgBuild *b, int block) {
  const RgSsa *s = &b->ssa;
  int q;
  int i;
  int j;
  b->graph.block = block;
  for (q = s->phi_start[block]; q < s->phi_start[block + 1]; q++) {
    b->phi_class[q] = rg_leaf(&b->graph, RG_PHI);
    if (!rg_define(b, s->phi_var[q], b->phi_class[q])) {
      return 0;
    }
  }
  memcpy(b->vec, b->mem.in + (size_t)block * b->mem.ncomp,
         (size_t)b->mem.ncomp * sizeof(int));
  for (i = s->g.b.first[block]; i <= s->g.b.last[block]; i++) {
    if (!rg_visit(b, i) || b->graph.over || b->graph.failed ||
        b->m->exhausted) {
      return 0;
    }
  }
  for (j = 0; j < 2; j++) {
    int next = s->g.b.succ[block][j];
    int slot = next < 0 ? -1 : rg_ssa_slot(s, block, next);
    for (q = next < 0 ? 0 : s->phi_start[next];
         next >= 0 && q < s->phi_start[next + 1]; q++) {
      int cls = b->cur[s->phi_var[q] - RM_VREG0];
      if (slot < 0 || cls < 0) {
        return 0;
      }
      b->arg_class[s->arg_start[q] + slot] = cls;
    }
  }
  return 1;
}

static void rg_leave(RgBuild *b, int mark) {
  while (b->undo_count > mark) {
    b->undo_count--;
    b->cur[b->undo_var[b->undo_count]] = b->undo_class[b->undo_count];
  }
}

static int rg_rename(RgBuild *b) {
  const RgSsa *s = &b->ssa;
  int n = s->nblock;
  int *stack = malloc(((size_t)n + 1) * sizeof(int));
  int *next = calloc((size_t)n + 1, sizeof(int));
  int *mark = malloc(((size_t)n + 1) * sizeof(int));
  int depth = 0;
  int ok = stack && next && mark;
  if (ok) {
    mark[0] = b->undo_count;
    stack[depth++] = 0;
    ok = rg_enter(b, 0);
  }
  while (ok && depth > 0) {
    int top = stack[depth - 1];
    int at = s->child_start[top] + next[top];
    if (at < s->child_start[top + 1]) {
      int child = s->child_list[at];
      next[top]++;
      mark[child] = b->undo_count;
      stack[depth++] = child;
      ok = rg_enter(b, child);
    } else {
      rg_leave(b, mark[top]);
      depth--;
    }
  }
  free(stack);
  free(next);
  free(mark);
  return ok;
}

static int rg_build_tables(RgBuild *b) {
  const RmFunc *m = b->m;
  size_t n = (size_t)(m->nvreg - RM_VREG0) + 1;
  RmDefs d;
  size_t i;
  b->site = calloc((size_t)m->count + 1, sizeof(*b->site));
  b->phi_class = malloc(((size_t)b->ssa.nphi + 1) * sizeof(int));
  b->arg_class = malloc(((size_t)b->ssa.nargs + 1) * sizeof(int));
  b->cur = malloc(n * sizeof(int));
  b->vec = malloc(((size_t)b->mem.ncomp + 1) * sizeof(int));
  b->zeros = calloc(n, 1);
  b->signs = calloc(n, 1);
  if (!b->site || !b->phi_class || !b->arg_class || !b->cur || !b->vec ||
      !b->zeros || !b->signs) {
    return 0;
  }
  for (i = 0; i < n; i++) {
    b->cur[i] = RG_NONE;
  }
  for (i = 0; i < (size_t)b->ssa.nargs; i++) {
    b->arg_class[i] = RG_NONE;
  }
  if (!rm_pass_skipped("graph-facts") && rm_defs_build(b->m, &d)) {
    b->known = rm_known_bits(b->m, &d, b->zeros, b->signs);
    rm_defs_free(&d);
  }
  return 1;
}

int rg_build(RgBuild *b, RmFunc *m) {
  memset(b, 0, sizeof(*b));
  b->m = m;
  b->no_forward = rm_pass_skipped("graph-forward");
  if (!rg_ssa_build(&b->ssa, m)) {
    return 0;
  }
  if (!rg_mem_build(&b->mem, m, &b->ssa.g) || !rg_graph_init(&b->graph, m) ||
      !rg_build_tables(b) || !rg_rename(b) || !rg_phis(b)) {
    rg_build_free(b);
    return 0;
  }
  return 1;
}
