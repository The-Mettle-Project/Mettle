#include "codegen/binary/riscv_stack.h"

#include <stdlib.h>
#include <string.h>

#define RS_END ((size_t)-1)
#define RS_CSR_MSTATUS 0x300
#define RS_MIE 8
#define RS_DIV32 17
#define RS_DIV64 33
#define RS_FDIV 16
#define RS_FMADD 2
#define RS_MASK_NONE 1
#define RS_MASK_OFF 2

typedef struct {
  size_t to;
  int64_t extra;
} RsEdge;

typedef struct {
  int found;
  int64_t cost;
  size_t first;
  size_t count;
  int color;
  int64_t dist;
} RsNode;

typedef struct {
  RsCtx *c;
  size_t fn;
  size_t base;
  size_t count;
  int window;
  RsNode *nodes;
  RsEdge *edges;
  size_t edge_count;
  size_t edge_cap;
  size_t *order;
  size_t order_count;
  RsCycles *out;
  int leaks;
} RsDp;

static void rs_cyc_unbounded(RsCycles *r, const char *why) {
  if (r->bounded) {
    r->bounded = 0;
    snprintf(r->why, sizeof(r->why), "%s", why);
  }
}

static int rs_is_mul(RiscvOp op) {
  return op == RISCV_OP_MUL || op == RISCV_OP_MULH ||
         op == RISCV_OP_MULHSU || op == RISCV_OP_MULHU || op == RISCV_OP_MULW;
}

static int rs_is_div(RiscvOp op) {
  return op == RISCV_OP_DIV || op == RISCV_OP_DIVU || op == RISCV_OP_REM ||
         op == RISCV_OP_REMU || op == RISCV_OP_DIVW || op == RISCV_OP_DIVUW ||
         op == RISCV_OP_REMW || op == RISCV_OP_REMUW;
}

static int64_t rs_float_cost(RiscvOp op, RiscvFormat format) {
  if (op == RISCV_OP_FDIV_S || op == RISCV_OP_FDIV_D ||
      op == RISCV_OP_FSQRT_S || op == RISCV_OP_FSQRT_D) {
    return RS_FDIV;
  }
  if (format == RISCV_FMT_FR4) {
    return RS_FMADD;
  }
  if (format == RISCV_FMT_FLOAD) {
    return 1;
  }
  return format == RISCV_FMT_FSTORE ? 0 : 1;
}

static int64_t rs_stack_regs(const RiscvInst *in) {
  return in->rd >= 15 ? 13 : in->rd - 3;
}

static int64_t rs_inst_cost(const RsCtx *c, const RiscvInst *in) {
  const RiscvOpInfo *info = riscv_op_info(in->op);
  RiscvFormat format = info ? info->format : RISCV_FMT_FIXED;
  if (format == RISCV_FMT_STACK) {
    int64_t n = rs_stack_regs(in);
    if (in->op == RISCV_OP_CM_PUSH) {
      return 1 + n;
    }
    return 1 + 2 * n + (in->op != RISCV_OP_CM_POP) +
           (in->op == RISCV_OP_CM_POPRETZ);
  }
  if (format == RISCV_FMT_SPAIR) {
    return 2;
  }
  if (in->op == RISCV_OP_JAL || in->op == RISCV_OP_JALR) {
    return 2;
  }
  if (format == RISCV_FMT_LOAD || format == RISCV_FMT_LR ||
      format == RISCV_FMT_AMO) {
    return 2;
  }
  if (rs_is_mul(in->op)) {
    return 2;
  }
  if (rs_is_div(in->op)) {
    return 1 + (c->p->xlen == 64 ? RS_DIV64 : RS_DIV32);
  }
  return riscv_op_is_float(in->op) ? 1 + rs_float_cost(in->op, format) : 1;
}

static int64_t rs_item_cost(const RsCtx *c, size_t item) {
  const RiscvItem *it = &c->e->items[item];
  switch (it->kind) {
  case RISCV_ITEM_INST:
    return rs_inst_cost(c, &it->inst);
  case RISCV_ITEM_BRANCH:
    return it->size == 8 ? 3 : 1;
  case RISCV_ITEM_JUMP:
  case RISCV_ITEM_CALL:
    return it->size == 8 ? 3 : 2;
  case RISCV_ITEM_SYMBOL_CALL:
    return 3;
  case RISCV_ITEM_SYMBOL_PAIR:
    return riscv_op_info(it->inst.op) &&
                   riscv_op_info(it->inst.op)->format == RISCV_FMT_LOAD
               ? 3
               : 2;
  case RISCV_ITEM_LABEL_ADDRESS:
    return 2;
  case RISCV_ITEM_ALIGN:
    return (int64_t)(it->size / 2);
  default:
    return 0;
  }
}

static int rs_sets_mie(const RiscvInst *in) {
  if (in->csr != RS_CSR_MSTATUS) {
    return 0;
  }
  if (in->op == RISCV_OP_CSRRSI || in->op == RISCV_OP_CSRRWI) {
    return (in->imm & RS_MIE) != 0;
  }
  return in->op == RISCV_OP_CSRRW ||
         (in->op == RISCV_OP_CSRRS && in->rs1 != RISCV_ZERO);
}

static int rs_clears_mie(const RiscvInst *in) {
  if (in->csr != RS_CSR_MSTATUS) {
    return 0;
  }
  if (in->op == RISCV_OP_CSRRCI) {
    return (in->imm & RS_MIE) != 0;
  }
  return in->op == RISCV_OP_CSRRC && in->rs1 != RISCV_ZERO;
}

static const RsCycles *rs_target_cycles(RsCtx *c, size_t target,
                                        RsCycles *tmp, int *returns) {
  size_t fn = rs_fn_of_item(c, target);
  const RsResult *r;
  if (fn == RS_NO_FN) {
    memset(tmp, 0, sizeof(*tmp));
    rs_cyc_unbounded(tmp, "a call into no function");
    *returns = 1;
    return tmp;
  }
  r = rs_fn_result(c, fn);
  *returns = r ? r->returns : 1;
  if (c->e->items[target].offset == c->fns[fn].off) {
    const RsCycles *got = rs_fn_cycles(c, fn);
    if (got) {
      return got;
    }
    memset(tmp, 0, sizeof(*tmp));
    snprintf(tmp->why, sizeof(tmp->why), "recursion through %s",
             rs_name(c->fns[fn].name));
    return tmp;
  }
  rs_entry_cycles(c, fn, target, tmp);
  return tmp;
}

static int rs_enables(RsCtx *c, size_t target) {
  size_t fn = rs_fn_of_item(c, target);
  const RsResult *r = fn == RS_NO_FN ? NULL : rs_fn_result(c, fn);
  return !r || r->irq_on[0];
}

static int rs_edge(RsDp *d, size_t to, int64_t extra) {
  if (d->edge_count == d->edge_cap) {
    size_t cap = d->edge_cap ? d->edge_cap * 2 : 64;
    RsEdge *grown = realloc(d->edges, cap * sizeof(*grown));
    if (!grown) {
      d->c->failed = 1;
      return 0;
    }
    d->edges = grown;
    d->edge_cap = cap;
  }
  if (to != RS_END && (to < d->base || to >= d->base + d->count)) {
    RsCycles tmp;
    int returns;
    const RsCycles *r = rs_target_cycles(d->c, to, &tmp, &returns);
    if (returns && !r->bounded) {
      rs_cyc_unbounded(d->out, r->why);
    }
    extra += returns ? r->cycles : 0;
    to = RS_END;
  }
  d->edges[d->edge_count].to = to;
  d->edges[d->edge_count].extra = extra;
  d->edge_count++;
  return 1;
}

static void rs_call_edges(RsDp *d, size_t item, size_t target, int tail) {
  RsCycles tmp;
  int returns;
  const RsCycles *r = rs_target_cycles(d->c, target, &tmp, &returns);
  if (!returns) {
    rs_edge(d, RS_END, 0);
    return;
  }
  if (!r->bounded) {
    rs_cyc_unbounded(d->out, r->why);
  }
  if (d->window && rs_enables(d->c, target)) {
    rs_edge(d, RS_END, r->cycles);
    return;
  }
  rs_edge(d, tail || !returns ? RS_END : item + 1, r->cycles);
}

static void rs_indirect_edges(RsDp *d, size_t item, int tail) {
  size_t *list = NULL;
  size_t count = 0;
  size_t i;
  int64_t worst = 0;
  int open;
  rs_candidates(d->c, d->fn, tail, &list, &count);
  open = rs_open_sites(d->c, d->fn);
  if (!count && !open && d->c->fns[d->fn].ir &&
      !d->c->fns[d->fn].ir->is_naked) {
    free(list);
    return;
  }
  if (!count || open) {
    rs_cyc_unbounded(d->out, "an indirect call with no target");
  }
  for (i = 0; i < count; i++) {
    RsCycles tmp;
    int returns;
    const RsCycles *r =
        rs_target_cycles(d->c, d->c->fns[list[i]].start, &tmp, &returns);
    if (!returns) {
      continue;
    }
    if (!r->bounded) {
      rs_cyc_unbounded(d->out, r->why);
    }
    if (r->cycles > worst) {
      worst = r->cycles;
    }
  }
  free(list);
  rs_edge(d, tail ? RS_END : item + 1, worst);
}

static void rs_ijump_edges(RsDp *d, size_t item) {
  size_t first = 0;
  size_t n = 0;
  size_t i;
  int table = rs_jump_table(d->c, d->fn, item, &first, &n);
  if (table == 0) {
    rs_indirect_edges(d, item, 1);
    return;
  }
  if (table < 0) {
    rs_cyc_unbounded(d->out, "a jump table that does not follow its jump");
    rs_edge(d, RS_END, 0);
    return;
  }
  for (i = 0; i < n; i++) {
    size_t target = rs_label_item(d->c, d->c->e->items[first + i].label);
    if (target != (size_t)-1) {
      rs_edge(d, target, 0);
    }
  }
}

static void rs_ret_edge(RsDp *d) {
  if (d->window) {
    d->leaks = 1;
  }
  rs_edge(d, RS_END, 0);
}

static void rs_edges(RsDp *d, size_t item) {
  RsStep step = rs_step(d->c, d->fn, item);
  const RiscvItem *it = &d->c->e->items[item];
  if (d->window && it->kind == RISCV_ITEM_INST && rs_sets_mie(&it->inst)) {
    rs_edge(d, RS_END, 0);
    return;
  }
  switch (step.flow) {
  case RS_FALL:
    rs_edge(d, item + 1, 0);
    return;
  case RS_BRANCH:
    rs_edge(d, step.target, it->size == 8 ? 0 : 1);
    rs_edge(d, item + 1, it->size == 8 ? -1 : 0);
    return;
  case RS_GOTO:
    rs_edge(d, step.target, 0);
    return;
  case RS_CALL:
  case RS_TAIL:
    rs_call_edges(d, item, step.target, step.flow == RS_TAIL);
    return;
  case RS_ICALL:
    rs_indirect_edges(d, item, 0);
    return;
  case RS_IJUMP:
    rs_ijump_edges(d, item);
    return;
  case RS_RET:
    rs_ret_edge(d);
    return;
  default:
    rs_edge(d, RS_END, 0);
    return;
  }
}

static int rs_discover(RsDp *d, size_t entry) {
  size_t *queue = calloc(d->count + 1, sizeof(*queue));
  size_t head = 0;
  size_t tail = 0;
  if (!queue) {
    return 0;
  }
  d->nodes[entry - d->base].found = 1;
  queue[tail++] = entry;
  while (head < tail && !d->c->failed) {
    size_t item = queue[head++];
    RsNode *n = &d->nodes[item - d->base];
    size_t k;
    n->cost = rs_item_cost(d->c, item);
    n->first = d->edge_count;
    rs_edges(d, item);
    n->count = d->edge_count - n->first;
    for (k = n->first; k < d->edge_count; k++) {
      size_t to = d->edges[k].to;
      if (to != RS_END && !d->nodes[to - d->base].found) {
        d->nodes[to - d->base].found = 1;
        queue[tail++] = to;
      }
    }
  }
  free(queue);
  return !d->c->failed;
}

static void rs_loop(RsDp *d, size_t item) {
  char where[96];
  char why[RS_WHY];
  rs_where(d->c, item, where, sizeof(where));
  snprintf(why, sizeof(why), "a loop at %s", where);
  rs_cyc_unbounded(d->out, why);
}

static int rs_order(RsDp *d, size_t entry) {
  size_t *stack = calloc(d->count + 1, sizeof(*stack));
  size_t *next = calloc(d->count + 1, sizeof(*next));
  size_t top = 0;
  if (!stack || !next) {
    free(stack);
    free(next);
    return 0;
  }
  stack[top++] = entry;
  d->nodes[entry - d->base].color = 1;
  while (top) {
    size_t item = stack[top - 1];
    RsNode *n = &d->nodes[item - d->base];
    size_t *k = &next[item - d->base];
    if (*k == n->count) {
      n->color = 2;
      d->order[d->order_count++] = item;
      top--;
      continue;
    }
    {
      size_t to = d->edges[n->first + (*k)++].to;
      if (to == RS_END) {
        continue;
      }
      if (d->nodes[to - d->base].color == 1) {
        rs_loop(d, to);
      } else if (!d->nodes[to - d->base].color) {
        d->nodes[to - d->base].color = 1;
        stack[top++] = to;
      }
    }
  }
  free(stack);
  free(next);
  return 1;
}

static void rs_longest(RsDp *d, size_t entry) {
  size_t i;
  for (i = 0; i < d->count; i++) {
    d->nodes[i].dist = -1;
  }
  d->nodes[entry - d->base].dist = 0;
  for (i = d->order_count; i-- > 0;) {
    size_t item = d->order[i];
    RsNode *n = &d->nodes[item - d->base];
    size_t k;
    if (n->dist < 0) {
      continue;
    }
    for (k = n->first; k < n->first + n->count; k++) {
      int64_t at = n->dist + n->cost + d->edges[k].extra;
      size_t to = d->edges[k].to;
      if (to == RS_END) {
        if (at > d->out->cycles) {
          d->out->cycles = at;
        }
      } else if (at > d->nodes[to - d->base].dist) {
        d->nodes[to - d->base].dist = at;
      }
    }
  }
}

static void rs_dp(RsCtx *c, size_t fn, size_t entry, int window,
                  RsCycles *out, int *leaks) {
  RsDp d;
  memset(&d, 0, sizeof(d));
  memset(out, 0, sizeof(*out));
  out->bounded = 1;
  d.c = c;
  d.fn = fn;
  d.base = c->fns[fn].start;
  d.count = c->fns[fn].end - d.base;
  d.window = window;
  d.out = out;
  d.nodes = calloc(d.count + 1, sizeof(*d.nodes));
  d.order = calloc(d.count + 1, sizeof(*d.order));
  if (d.nodes && d.order && entry >= d.base && entry < d.base + d.count &&
      rs_discover(&d, entry) && rs_order(&d, entry)) {
    rs_longest(&d, entry);
  }
  if (leaks) {
    *leaks = d.leaks;
  }
  free(d.nodes);
  free(d.order);
  free(d.edges);
}

const RsCycles *rs_fn_cycles(RsCtx *c, size_t fn) {
  RsFn *f = &c->fns[fn];
  if (f->cyc_state == 2) {
    return &f->cyc;
  }
  if (f->cyc_state == 1) {
    return NULL;
  }
  f->cyc_state = 1;
  rs_dp(c, fn, f->start, 0, &f->cyc, NULL);
  f->cyc_state = 2;
  return &f->cyc;
}

void rs_entry_cycles(RsCtx *c, size_t fn, size_t item, RsCycles *out) {
  if (c->nest > 64) {
    memset(out, 0, sizeof(*out));
    snprintf(out->why, sizeof(out->why), "entries nest too deeply");
    return;
  }
  c->nest++;
  rs_dp(c, fn, item, 0, out, NULL);
  c->nest--;
}

static int rs_mask_class(RsCtx *c, size_t fn) {
  size_t i;
  RsCycles tmp;
  int leaks = 0;
  if (c->fns[fn].mask) {
    return c->fns[fn].mask;
  }
  c->fns[fn].mask = RS_MASK_NONE;
  for (i = c->fns[fn].start; i < c->fns[fn].end; i++) {
    const RiscvItem *it = &c->e->items[i];
    if (it->kind == RISCV_ITEM_INST && rs_clears_mie(&it->inst) &&
        i + 1 < c->fns[fn].end) {
      rs_dp(c, fn, i + 1, 1, &tmp, &leaks);
      if (leaks) {
        c->fns[fn].mask = RS_MASK_OFF;
      }
    }
  }
  return c->fns[fn].mask;
}

static int rs_window_start(RsCtx *c, size_t fn, size_t item) {
  const RiscvItem *it = &c->e->items[item];
  RsStep step;
  size_t callee;
  if (it->kind == RISCV_ITEM_INST && rs_clears_mie(&it->inst)) {
    return rs_mask_class(c, fn) != RS_MASK_OFF;
  }
  step = rs_step(c, fn, item);
  if (step.flow != RS_CALL) {
    return 0;
  }
  callee = rs_fn_of_item(c, step.target);
  return callee != RS_NO_FN && callee != fn &&
         rs_mask_class(c, callee) == RS_MASK_OFF;
}

static void rs_window(RsCtx *c, FILE *out, size_t fn, size_t item,
                      int64_t *worst) {
  RsCycles r;
  int leaks = 0;
  char where[96];
  rs_where(c, item, where, sizeof(where));
  rs_dp(c, fn, item + 1, 1, &r, &leaks);
  if (leaks && r.bounded) {
    snprintf(r.why, sizeof(r.why), "interrupts stay off past the return of %s",
             rs_name(c->fns[fn].name));
    r.bounded = 0;
  }
  if (!r.bounded) {
    *worst = -1;
    if (out) {
      fprintf(out, "stack: irqs-off %s: unbounded: %s\n", where, r.why);
    }
    return;
  }
  r.cycles += rs_item_cost(c, item);
  if (*worst >= 0 && r.cycles > *worst) {
    *worst = r.cycles;
  }
  if (out) {
    fprintf(out, "stack: irqs-off %s: %lld cycles\n", where,
            (long long)r.cycles);
  }
}

void rs_windows(RsCtx *c, FILE *out, int64_t *worst) {
  size_t fn;
  size_t i;
  *worst = 0;
  for (fn = 0; fn < c->fn_count; fn++) {
    if (c->fns[fn].state != 2 || c->fns[fn].interrupt) {
      continue;
    }
    for (i = c->fns[fn].start; i + 1 < c->fns[fn].end; i++) {
      if (rs_window_start(c, fn, i)) {
        rs_window(c, out, fn, i, worst);
      }
    }
  }
}
