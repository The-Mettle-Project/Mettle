#include "codegen/binary/riscv_mir_alloc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RM_ROUNDS 24

static void rm_alloc_free(RmAlloc *a) {
  int i;
  for (i = 0; a->adj && i < a->n; i++) {
    rm_list_free(&a->adj[i]);
    rm_list_free(&a->moves_of[i]);
  }
  free(a->matrix);
  free(a->adj);
  free(a->moves_of);
  free(a->degree);
  free(a->state);
  free(a->alias);
  free(a->color);
  free(a->cost);
  free(a->gain);
  free(a->tie);
  free(a->moves);
  rm_list_free(&a->simplify);
  rm_list_free(&a->freeze);
  rm_list_free(&a->worklist_moves);
  rm_list_free(&a->select);
}

static int rm_rep(const RmAlloc *a, int n) {
  while (a->state[n] == RM_N_COALESCED) {
    n = a->alias[n];
  }
  return n;
}

static int rm_spilled_reg(const RmAlloc *a, int reg) {
  int n;
  if (!rm_is_vreg(reg)) {
    return 0;
  }
  n = rm_node(reg);
  return n < a->n && a->state[rm_rep(a, n)] == RM_N_SPILLED;
}

static int rm_remat_source(const RmFunc *m, const int *defs, const int *def_at,
                           int reg) {
  const RmInst *in;
  if (defs[reg - RM_VREG0] != 1) {
    return RM_NONE;
  }
  in = &m->code[def_at[reg - RM_VREG0]];
  if (in->kind == RM_LI || in->kind == RM_FRAME || in->kind == RM_SYM ||
      in->kind == RM_FUNC) {
    return def_at[reg - RM_VREG0];
  }
  return RM_NONE;
}

typedef struct {
  RmAlloc *a;
  RmInst *out;
  int count;
  int cap;
  int *slot;
  int *remat;
  int held_from[4];
  int held_to[4];
  int held;
} RmRewrite;

static int rm_emit_inst(RmRewrite *w, const RmInst *in) {
  if (w->count == w->cap) {
    int cap = w->cap * 2;
    RmInst *grown = realloc(w->out, (size_t)cap * sizeof(*grown));
    if (!grown) {
      return 0;
    }
    w->out = grown;
    w->cap = cap;
  }
  w->out[w->count++] = *in;
  return 1;
}

static int rm_slot_of(RmRewrite *w, int reg) {
  int rep = rm_rep(w->a, rm_node(reg));
  if (w->slot[rep] == RM_NONE) {
    w->slot[rep] = rm_object(w->a->m, w->a->m->xlen / 8, w->a->m->xlen / 8,
                             RM_OBJ_SPILL);
  }
  return w->slot[rep];
}

static void rm_spill_op(RmInst *t, RiscvOp op, int reg, int obj, int flag) {
  memset(t, 0, sizeof(*t));
  t->kind = RM_OP;
  t->op = (unsigned char)op;
  t->rd = RM_NONE;
  t->rs1 = RM_NONE;
  t->rs2 = RM_NONE;
  t->obj = obj;
  t->flags = (unsigned char)flag;
  if (flag == RM_F_RELOAD) {
    t->rd = reg;
  } else {
    t->rs2 = reg;
  }
}

static int rm_reload(RmRewrite *w, int reg, int temp) {
  RmInst t;
  int at = w->remat[reg - RM_VREG0];
  if (at != RM_NONE) {
    t = w->a->m->code[at];
    t.rd = temp;
    t.dbg = 0;
    return rm_emit_inst(w, &t);
  }
  rm_spill_op(&t, w->a->m->xlen == 32 ? RISCV_OP_LW : RISCV_OP_LD, temp,
              rm_slot_of(w, reg), RM_F_RELOAD);
  return rm_emit_inst(w, &t);
}

static int rm_fresh(RmRewrite *w, int reg, int *map_from, int *map_to,
                    int *count) {
  int k;
  for (k = 0; k < *count; k++) {
    if (map_from[k] == reg) {
      return map_to[k];
    }
  }
  map_from[*count] = reg;
  map_to[*count] = rm_vreg_like(w->a->m, rm_origin(w->a->m, reg));
  return map_to[(*count)++];
}

static int rm_rewrite_field(RmRewrite *w, int *field, int *from, int *to,
                            int *count) {
  if (rm_spilled_reg(w->a, *field)) {
    *field = rm_fresh(w, *field, from, to, count);
    return *field != RM_NONE;
  }
  return 1;
}

static int rm_holds_across(const RmInst *in) {
  return in->kind == RM_OP || in->kind == RM_LI || in->kind == RM_MV ||
         in->kind == RM_EXT || in->kind == RM_SYM || in->kind == RM_FRAME;
}

static void rm_take_held(RmRewrite *w, const RmInst *in, int *from, int *to,
                         int *count) {
  int fields[2];
  int f;
  int k;
  fields[0] = in->rs1;
  fields[1] = in->rs2;
  for (f = 0; f < 2; f++) {
    int seen = 0;
    if (!rm_spilled_reg(w->a, fields[f])) {
      continue;
    }
    for (k = 0; k < *count; k++) {
      seen |= from[k] == fields[f];
    }
    for (k = 0; !seen && k < w->held; k++) {
      if (rm_rep(w->a, rm_node(w->held_from[k])) ==
          rm_rep(w->a, rm_node(fields[f]))) {
        from[*count] = fields[f];
        to[(*count)++] = w->held_to[k];
        break;
      }
    }
  }
}

static void rm_note_held(RmRewrite *w, const RmInst *orig, const RmInst *in,
                         const int *from, const int *to, int count) {
  int k;
  w->held = 0;
  if (!rm_holds_across(orig) ||
      (orig->flags & (RM_F_ASM | RM_F_ASM_BLOCK | RM_F_VOLATILE |
                      RM_F_ROUTINE | RM_F_TABLE | RM_F_FILL))) {
    return;
  }
  for (k = count - 1; k >= 0 && w->held < 4; k--) {
    int rep = rm_rep(w->a, rm_node(from[k]));
    int j;
    int stale = 0;
    for (j = k + 1; j < count; j++) {
      stale |= rm_rep(w->a, rm_node(from[j])) == rep;
    }
    if (!stale && w->remat[from[k] - RM_VREG0] == RM_NONE) {
      w->held_from[w->held] = from[k];
      w->held_to[w->held++] = to[k];
    }
  }
  (void)in;
}

static int rm_rewrite_inst(RmRewrite *w, int i) {
  RmInst in = w->a->m->code[i];
  int regs[40];
  int from[3];
  int to[3];
  int count = 0;
  int taken;
  int n;
  int k;
  if (rm_is_vreg(in.rd) && w->remat[in.rd - RM_VREG0] == i &&
      rm_spilled_reg(w->a, in.rd)) {
    w->held = 0;
    return 1;
  }
  if (in.kind == RM_LABEL || in.kind == RM_ENTRY) {
    w->held = 0;
  }
  rm_take_held(w, &in, from, to, &count);
  taken = count;
  n = rm_uses(&in, regs);
  if (!rm_rewrite_field(w, &in.rs1, from, to, &count) ||
      !rm_rewrite_field(w, &in.rs2, from, to, &count)) {
    return 0;
  }
  for (k = taken; k < count; k++) {
    int used = 0;
    int j;
    for (j = 0; j < n; j++) {
      used |= regs[j] == from[k];
    }
    if (used && !rm_reload(w, from[k], to[k])) {
      return 0;
    }
  }
  if (!rm_rewrite_field(w, &in.rd, from, to, &count) || !rm_emit_inst(w, &in)) {
    return 0;
  }
  n = rm_defs(&w->a->m->code[i], regs);
  for (k = 0; k < n; k++) {
    RmInst t;
    if (!rm_spilled_reg(w->a, regs[k]) ||
        w->remat[regs[k] - RM_VREG0] != RM_NONE) {
      continue;
    }
    rm_spill_op(&t, w->a->m->xlen == 32 ? RISCV_OP_SW : RISCV_OP_SD, in.rd,
                rm_slot_of(w, regs[k]), RM_F_SPILL);
    if (!rm_emit_inst(w, &t)) {
      return 0;
    }
  }
  rm_note_held(w, &w->a->m->code[i], &in, from, to, count);
  return 1;
}

static int rm_remat_table(RmRewrite *w) {
  RmFunc *m = w->a->m;
  int count = m->nvreg - RM_VREG0;
  int *defs = calloc((size_t)count + 1, sizeof(int));
  int *def_at = calloc((size_t)count + 1, sizeof(int));
  int i;
  w->remat = malloc(((size_t)count + 1) * sizeof(int));
  if (!defs || !def_at || !w->remat) {
    free(defs);
    free(def_at);
    return 0;
  }
  for (i = 0; i < m->count; i++) {
    int regs[40];
    int n = rm_defs(&m->code[i], regs);
    int k;
    for (k = 0; k < n; k++) {
      if (rm_is_vreg(regs[k])) {
        defs[regs[k] - RM_VREG0]++;
        def_at[regs[k] - RM_VREG0] = i;
      }
    }
  }
  for (i = 0; i < count; i++) {
    w->remat[i] = rm_remat_source(m, defs, def_at, i + RM_VREG0);
  }
  free(defs);
  free(def_at);
  return 1;
}

int rm_spill_rewrite(RmAlloc *a) {
  RmRewrite w;
  RmFunc *m = a->m;
  int i;
  int ok;
  memset(&w, 0, sizeof(w));
  w.a = a;
  w.cap = m->count * 2 + 16;
  w.out = malloc((size_t)w.cap * sizeof(*w.out));
  w.slot = malloc(((size_t)a->n + 1) * sizeof(int));
  ok = w.out && w.slot && rm_remat_table(&w);
  for (i = 0; ok && i < a->n; i++) {
    w.slot[i] = RM_NONE;
  }
  for (i = 0; ok && i < m->count; i++) {
    ok = rm_rewrite_inst(&w, i);
  }
  if (ok && !m->failed) {
    free(m->code);
    m->code = w.out;
    m->count = w.count;
    m->cap = w.cap;
    w.out = NULL;
  }
  free(w.out);
  free(w.slot);
  free(w.remat);
  return ok && !m->failed;
}

static int rm_store_colors(RmAlloc *a) {
  RmFunc *m = a->m;
  int count = m->nvreg - RM_VREG0;
  int v;
  free(m->color);
  m->color = malloc(((size_t)count + 1) * sizeof(int));
  if (!m->color) {
    return 0;
  }
  for (v = 0; v < count; v++) {
    int node = v + RM_VREG0 - 32;
    m->color[v] = node < a->n ? a->color[node] : RM_NONE;
  }
  return 1;
}

int rm_allocate(RmFunc *m, const RmStrategy *st, char *why, size_t why_size) {
  int round;
  int floor = RM_NONE;
  for (round = 0; round < RM_ROUNDS; round++) {
    RmAlloc a;
    int ok;
    if (rm_node_count(m) > RM_MAX_NODES) {
      snprintf(why, why_size, "more than %d registers after spilling",
               RM_MAX_NODES);
      return 0;
    }
    memset(&a, 0, sizeof(a));
    a.m = m;
    a.st = st;
    a.spill_floor = floor == RM_NONE ? m->nvreg : floor;
    ok = rm_build_graph(&a);
    if (ok) {
      rm_color_graph(&a);
      ok = a.spilled ? rm_spill_rewrite(&a) : rm_store_colors(&a);
    }
    if (floor == RM_NONE && a.spilled) {
      floor = a.spill_floor;
    }
    if (!ok || !a.spilled) {
      rm_alloc_free(&a);
      if (!ok) {
        snprintf(why, why_size, "out of memory allocating registers");
      }
      return ok;
    }
    rm_alloc_free(&a);
  }
  snprintf(why, why_size, "register allocation did not settle in %d rounds",
           RM_ROUNDS);
  return 0;
}
