#include "codegen/binary/riscv_mir_opt.h"

#include <stdlib.h>
#include <string.h>

#define RM_PROMOTE_ROUNDS 16
#define RM_PROMOTE_SCAN 96
#define RM_PROMOTE_SAME 8
#define RM_BASE_ROUNDS 64

enum { RM_BASE_TOP = 0, RM_BASE_ANY, RM_BASE_FRAME, RM_BASE_SYM, RM_BASE_ARG };

typedef struct {
  int kind;
  int id;
  const char *sym;
} RmBase;

typedef struct {
  int at;
  int store;
  int width;
  int addr;
  int64_t off;
  RmBase base;
} RmAccess;

typedef struct {
  int at;
  int order;
  RmInst inst;
} RmPut;

typedef struct {
  RmFunc *m;
  RmCfg g;
  RmBase *base;
  int *inside;
  int loop;
  RmPut *puts;
  int nput;
  int cap;
  int tail_label;
  int failed;
} RmPromote;

typedef struct {
  int addr;
  int64_t off;
  int width;
  int load_op;
  int store_op;
  int guard;
  int via;
} RmSlot;

static RmBase rm_base(int kind, int id, const char *sym) {
  RmBase b;
  b.kind = kind;
  b.id = id;
  b.sym = sym;
  return b;
}

static int rm_base_known(RmBase b) { return b.kind >= RM_BASE_FRAME; }

static int rm_base_same(RmBase a, RmBase b) {
  if (a.kind != b.kind) {
    return 0;
  }
  if (a.kind == RM_BASE_SYM) {
    return a.sym && b.sym && strcmp(a.sym, b.sym) == 0;
  }
  return a.id == b.id;
}

static RmBase rm_base_meet(RmBase a, RmBase b) {
  if (a.kind == RM_BASE_TOP) {
    return b;
  }
  if (b.kind == RM_BASE_TOP || rm_base_same(a, b)) {
    return a;
  }
  return rm_base(RM_BASE_ANY, 0, NULL);
}

static RmBase rm_base_reg(const RmPromote *p, int reg) {
  return rm_is_vreg(reg) ? p->base[reg - RM_VREG0]
                         : rm_base(RM_BASE_ANY, 0, NULL);
}

static RmBase rm_base_sum(RmBase a, RmBase b) {
  if (a.kind == RM_BASE_TOP || b.kind == RM_BASE_TOP) {
    return rm_base(RM_BASE_TOP, 0, NULL);
  }
  if (rm_base_known(a) && rm_base_known(b)) {
    return rm_base_same(a, b) ? a : rm_base(RM_BASE_ANY, 0, NULL);
  }
  return rm_base_known(a) ? a : b;
}

static RmBase rm_base_difference(RmBase a, RmBase b) {
  if (a.kind == RM_BASE_TOP || b.kind == RM_BASE_TOP) {
    return rm_base(RM_BASE_TOP, 0, NULL);
  }
  return rm_base_known(a) && !rm_base_known(b) ? a
                                               : rm_base(RM_BASE_ANY, 0, NULL);
}

static RmBase rm_base_arrival(const RmFunc *m, const RmInst *in) {
  int k;
  for (k = 0; k < RM_ARG_FACTS; k++) {
    if (in->rd == m->args.vreg[k] && rm_is_vreg(in->rd) &&
        (m->args.apart[k] || ((m->args.apart_frame >> k) & 1u) ||
         ((m->args.apart_symbols >> k) & 1u) ||
         ((m->args.named >> k) & 1u))) {
      return rm_base(RM_BASE_ARG, k, NULL);
    }
  }
  return rm_base(RM_BASE_ANY, 0, NULL);
}

static RmBase rm_base_result(const RmPromote *p, const RmInst *in) {
  switch (in->kind) {
  case RM_FRAME:
    return rm_base(RM_BASE_FRAME, in->obj, NULL);
  case RM_SYM:
    return in->sym ? rm_base(RM_BASE_SYM, 0, in->sym)
                   : rm_base(RM_BASE_ANY, 0, NULL);
  case RM_MV:
    return rm_is_vreg(in->rs1) ? rm_base_reg(p, in->rs1)
                               : rm_base_arrival(p->m, in);
  case RM_EXT:
    return in->width * 8 >= p->m->xlen ? rm_base_reg(p, in->rs1)
                                       : rm_base(RM_BASE_ANY, 0, NULL);
  case RM_OP:
    if (in->op == RISCV_OP_ADDI) {
      return rm_base_reg(p, in->rs1);
    }
    if (in->op == RISCV_OP_ADD) {
      return rm_base_sum(rm_base_reg(p, in->rs1), rm_base_reg(p, in->rs2));
    }
    if (in->op == RISCV_OP_SUB) {
      return rm_base_difference(rm_base_reg(p, in->rs1),
                                rm_base_reg(p, in->rs2));
    }
    return rm_base(RM_BASE_ANY, 0, NULL);
  default:
    return rm_base(RM_BASE_ANY, 0, NULL);
  }
}

static int rm_base_round(RmPromote *p) {
  int changed = 0;
  int i;
  for (i = 0; i < p->m->count; i++) {
    const RmInst *in = &p->m->code[i];
    int regs[40];
    int n = rm_defs(in, regs);
    int k;
    for (k = 0; k < n; k++) {
      RmBase *slot;
      RmBase next;
      if (!rm_is_vreg(regs[k])) {
        continue;
      }
      slot = &p->base[regs[k] - RM_VREG0];
      next = rm_base_meet(*slot, n == 1 ? rm_base_result(p, in)
                                        : rm_base(RM_BASE_ANY, 0, NULL));
      if (!rm_base_same(next, *slot)) {
        *slot = next;
        changed = 1;
      }
    }
  }
  return changed;
}

static void rm_base_build(RmPromote *p) {
  int n = p->m->nvreg - RM_VREG0;
  int k;
  int round;
  for (k = 0; k <= n; k++) {
    p->base[k] = rm_base(RM_BASE_TOP, 0, NULL);
  }
  for (round = 0; round < RM_BASE_ROUNDS && rm_base_round(p); round++) {
  }
  if (round == RM_BASE_ROUNDS) {
    for (k = 0; k <= n; k++) {
      p->base[k] = rm_base(RM_BASE_ANY, 0, NULL);
    }
  }
}

static int rm_arg_misses(const RmFunc *m, int arg, const char *sym) {
  int k;
  if (!((m->args.named >> arg) & 1u) || !sym) {
    return 0;
  }
  for (k = 0; k < m->args.nsyms[arg]; k++) {
    if (strcmp(m->args.syms[arg][k], sym) == 0) {
      return 0;
    }
  }
  return 1;
}

static int rm_bases_apart(const RmFunc *m, RmBase a, RmBase b) {
  if (!rm_base_known(a) || !rm_base_known(b)) {
    return 0;
  }
  if (a.kind == RM_BASE_ARG && b.kind != RM_BASE_ARG) {
    RmBase t = a;
    a = b;
    b = t;
  }
  if (b.kind == RM_BASE_ARG) {
    switch (a.kind) {
    case RM_BASE_ARG:
      return a.id != b.id && ((m->args.apart[b.id] >> a.id) & 1u);
    case RM_BASE_FRAME:
      return (m->args.apart_frame >> b.id) & 1u;
    default:
      return ((m->args.apart_symbols >> b.id) & 1u) ||
             rm_arg_misses(m, b.id, a.sym);
    }
  }
  return !rm_base_same(a, b);
}

static int rm_width_of(int op) {
  switch (op) {
  case RISCV_OP_LB:
  case RISCV_OP_LBU:
  case RISCV_OP_SB:
    return 1;
  case RISCV_OP_LH:
  case RISCV_OP_LHU:
  case RISCV_OP_SH:
    return 2;
  case RISCV_OP_LW:
  case RISCV_OP_LWU:
  case RISCV_OP_SW:
    return 4;
  case RISCV_OP_LD:
  case RISCV_OP_SD:
    return 8;
  default:
    return 0;
  }
}

static int rm_store_for(int width) {
  switch (width) {
  case 1:
    return RISCV_OP_SB;
  case 2:
    return RISCV_OP_SH;
  case 4:
    return RISCV_OP_SW;
  default:
    return RISCV_OP_SD;
  }
}

static int rm_load_for(const RmFunc *m, int width) {
  switch (width) {
  case 1:
    return RISCV_OP_LB;
  case 2:
    return RISCV_OP_LH;
  case 4:
    return RISCV_OP_LW;
  default:
    return m->xlen == 64 ? RISCV_OP_LD : RISCV_OP_INVALID;
  }
}

static int rm_load_unsigned(int op) {
  return op == RISCV_OP_LBU || op == RISCV_OP_LHU || op == RISCV_OP_LWU;
}

static int rm_access_of(const RmPromote *p, int at, RmAccess *a) {
  const RmInst *in = &p->m->code[at];
  RiscvFormat f;
  a->at = at;
  a->addr = RM_NONE;
  a->off = in->imm;
  a->store = 0;
  a->width = 8;
  if (in->kind == RM_LOAD_SYM || in->kind == RM_STORE_SYM) {
    a->store = in->kind == RM_STORE_SYM;
    a->base = rm_base(RM_BASE_SYM, 0, in->sym);
    return 1;
  }
  if (in->kind != RM_OP) {
    return 0;
  }
  f = riscv_op_info((RiscvOp)in->op)->format;
  if (f != RISCV_FMT_LOAD && f != RISCV_FMT_S && f != RISCV_FMT_FLOAD &&
      f != RISCV_FMT_FSTORE) {
    return 0;
  }
  a->store = f == RISCV_FMT_S || f == RISCV_FMT_FSTORE;
  if (rm_width_of(in->op)) {
    a->width = rm_width_of(in->op);
  }
  if (in->obj >= 0) {
    a->base = rm_base(RM_BASE_FRAME, in->obj, NULL);
    return 1;
  }
  a->addr = in->rs1;
  a->base = rm_base_reg(p, in->rs1);
  return 1;
}

static int rm_unknown_effect(const RmInst *in) {
  RiscvFormat f;
  if (in->kind == RM_CALL || in->kind == RM_TABLE || in->kind == RM_ENTRY ||
      (in->flags & (RM_F_VOLATILE | RM_F_TABLE))) {
    return 1;
  }
  if (in->kind != RM_OP) {
    return 0;
  }
  f = riscv_op_info((RiscvOp)in->op)->format;
  switch (f) {
  case RISCV_FMT_R:
  case RISCV_FMT_I:
  case RISCV_FMT_SHIFT:
  case RISCV_FMT_UNARY:
  case RISCV_FMT_U:
  case RISCV_FMT_LOAD:
  case RISCV_FMT_S:
  case RISCV_FMT_FLOAD:
  case RISCV_FMT_FSTORE:
    return in->op == RISCV_OP_JALR;
  default:
    return 1;
  }
}

static int rm_loop_clean(RmPromote *p) {
  int k;
  for (k = rm_cfg_next_block(&p->g, p->loop, -1); k >= 0;
       k = rm_cfg_next_block(&p->g, p->loop, k)) {
    int i;
    for (i = p->g.b.first[k]; i <= p->g.b.last[k]; i++) {
      if (rm_unknown_effect(&p->m->code[i])) {
        return 0;
      }
    }
  }
  return 1;
}

static void rm_count_inside(RmPromote *p) {
  int n = p->m->nvreg - RM_VREG0;
  int k;
  memset(p->inside, 0, ((size_t)n + 1) * sizeof(int));
  for (k = rm_cfg_next_block(&p->g, p->loop, -1); k >= 0;
       k = rm_cfg_next_block(&p->g, p->loop, k)) {
    int i;
    for (i = p->g.b.first[k]; i <= p->g.b.last[k]; i++) {
      int regs[40];
      int c = rm_defs(&p->m->code[i], regs);
      int j;
      for (j = 0; j < c; j++) {
        if (rm_is_vreg(regs[j])) {
          p->inside[regs[j] - RM_VREG0]++;
        }
      }
    }
  }
}

static int rm_overlaps(int64_t a, int wa, int64_t b, int wb) {
  return a < b + wb && b < a + wa;
}

static int rm_slot_matches(const RmPromote *p, const RmSlot *s,
                           const RmAccess *a) {
  const RmInst *in = &p->m->code[a->at];
  return a->addr == s->addr && a->off == s->off && in->kind == RM_OP &&
         rm_width_of(in->op) == s->width;
}

static int rm_slot_check(const RmPromote *p, RmSlot *s, const RmAccess *a) {
  const RmInst *in = &p->m->code[a->at];
  if (rm_slot_matches(p, s, a)) {
    if (!a->store) {
      if (s->load_op != RISCV_OP_INVALID && s->load_op != in->op) {
        return 0;
      }
      s->load_op = in->op;
    }
    return 1;
  }
  if (a->addr == s->addr && a->addr != RM_NONE) {
    return !rm_overlaps(s->off, s->width, a->off, a->width);
  }
  return rm_bases_apart(p->m, rm_base_reg(p, s->addr), a->base);
}

static int rm_slot_fits(RmPromote *p, RmSlot *s) {
  int k;
  for (k = rm_cfg_next_block(&p->g, p->loop, -1); k >= 0;
       k = rm_cfg_next_block(&p->g, p->loop, k)) {
    int i;
    for (i = p->g.b.first[k]; i <= p->g.b.last[k]; i++) {
      RmAccess a;
      if (rm_access_of(p, i, &a) && !rm_slot_check(p, s, &a)) {
        return 0;
      }
    }
  }
  if (s->load_op == RISCV_OP_INVALID) {
    s->load_op = rm_load_for(p->m, s->width);
  }
  return s->load_op != RISCV_OP_INVALID;
}

static int rm_same_drop(int *same, int *n, int reg, int with) {
  int k;
  for (k = 0; k < *n; k++) {
    if (same[k] == reg) {
      if (rm_is_vreg(with)) {
        same[k] = with;
      } else {
        same[k] = same[--*n];
      }
      return 1;
    }
  }
  return 0;
}

static int rm_same_has(const int *same, int n, int reg) {
  int k;
  for (k = 0; k < n; k++) {
    if (same[k] == reg) {
      return 1;
    }
  }
  return 0;
}

static int rm_touches_slot(const RmInst *in, const RmSlot *s, int loads) {
  RiscvFormat f;
  if (in->kind != RM_OP || !rm_width_of(in->op) ||
      rm_width_of(in->op) != s->width || in->obj >= 0 || in->imm != s->off) {
    return 0;
  }
  f = riscv_op_info((RiscvOp)in->op)->format;
  return f == RISCV_FMT_S || (loads && f == RISCV_FMT_LOAD);
}

static int rm_accessed_before(const RmPromote *p, const RmSlot *s, int block,
                              int from, int loads) {
  int same[RM_PROMOTE_SAME];
  int n = 1;
  int steps = 0;
  int i = from;
  same[0] = s->addr;
  while (n > 0 && steps++ < RM_PROMOTE_SCAN) {
    const RmInst *in;
    int regs[40];
    int c;
    int k;
    if (i < p->g.b.first[block]) {
      int pred;
      if (rm_cfg_pred_count(&p->g, block) != 1) {
        return 0;
      }
      pred = p->g.pred_list[p->g.pred_start[block]];
      if (pred == block) {
        return 0;
      }
      block = pred;
      i = p->g.b.last[block];
      continue;
    }
    in = &p->m->code[i--];
    if (in->kind == RM_CALL) {
      return 0;
    }
    if (rm_touches_slot(in, s, loads) && rm_same_has(same, n, in->rs1)) {
      return 1;
    }
    c = rm_defs(in, regs);
    for (k = 0; k < c; k++) {
      int with = in->kind == RM_MV && c == 1 ? in->rs1 : RM_NONE;
      if (rm_same_drop(same, &n, regs[k], with) && n == 0) {
        return 0;
      }
    }
  }
  return 0;
}

static int rm_entry_jump(const RmPromote *p) {
  int pre = p->g.loop_pre[p->loop];
  int head = p->g.loop_head[p->loop];
  int last = p->g.b.last[pre];
  int test = p->g.b.last[head];
  const RmInst *jump = &p->m->code[last];
  const RmInst *br = &p->m->code[test];
  int i;
  if (jump->kind != RM_JUMP || p->g.b.label_block[jump->obj] != head ||
      br->kind != RM_BRANCH || last + 1 >= p->m->count ||
      p->m->code[last + 1].kind != RM_LABEL ||
      p->m->code[last + 1].obj != br->obj || p->g.b.succ[head][1] < 0 ||
      rm_cfg_in_loop(&p->g, p->loop, p->g.b.succ[head][1])) {
    return -1;
  }
  for (i = p->g.b.first[head]; i < test; i++) {
    if (p->m->code[i].kind != RM_LABEL) {
      return -1;
    }
  }
  return last;
}

static int rm_covers(const RmPromote *p, int block, int at, int exiting) {
  if (block != exiting) {
    return rm_cfg_dominates(&p->g, block, exiting);
  }
  return at < p->g.b.last[exiting];
}

static int rm_guarded_entry(const RmPromote *p) {
  int pre = p->g.loop_pre[p->loop];
  int head = p->g.loop_head[p->loop];
  int last = p->g.b.last[pre];
  int taken = p->g.b.succ[pre][0];
  if (p->m->code[last].kind != RM_BRANCH || p->g.b.succ[pre][1] != head ||
      taken < 0 || rm_cfg_in_loop(&p->g, p->loop, taken) ||
      p->g.b.first[head] != last + 1 ||
      p->m->code[last + 1].kind != RM_LABEL) {
    return -1;
  }
  return last + 1;
}

static int rm_touch_covers(const RmPromote *p, int at, int test_head) {
  int head = p->g.loop_head[p->loop];
  int block = p->g.b.block_of[at];
  int k;
  for (k = rm_cfg_next_block(&p->g, p->loop, -1); k >= 0;
       k = rm_cfg_next_block(&p->g, p->loop, k)) {
    int j;
    int leaves = 0;
    for (j = 0; j < 2; j++) {
      int t = p->g.b.succ[k][j];
      leaves |= t >= 0 && !rm_cfg_in_loop(&p->g, p->loop, t);
    }
    if (!leaves) {
      continue;
    }
    if (k == head && test_head) {
      int q;
      for (q = p->g.pred_start[head]; q < p->g.pred_start[head + 1]; q++) {
        int pred = p->g.pred_list[q];
        if (rm_cfg_in_loop(&p->g, p->loop, pred) &&
            !rm_cfg_dominates(&p->g, block, pred)) {
          return 0;
        }
      }
    } else if (!rm_covers(p, block, at, k)) {
      return 0;
    }
  }
  return 1;
}

static int rm_touched_first(const RmPromote *p, const RmSlot *s, int stores,
                            int test_head) {
  int k;
  for (k = rm_cfg_next_block(&p->g, p->loop, -1); k >= 0;
       k = rm_cfg_next_block(&p->g, p->loop, k)) {
    int i;
    for (i = p->g.b.first[k]; i <= p->g.b.last[k]; i++) {
      RmAccess a;
      if (rm_access_of(p, i, &a) && rm_slot_matches(p, s, &a) &&
          (a.store || !stores) && rm_touch_covers(p, i, test_head)) {
        return 1;
      }
    }
  }
  return 0;
}

static int rm_slot_safe(const RmPromote *p, RmSlot *s) {
  int pre = p->g.loop_pre[p->loop];
  RmBase b = rm_base_reg(p, s->addr);
  s->guard = 0;
  if (b.kind == RM_BASE_FRAME ||
      rm_accessed_before(p, s, pre,
                         rm_cfg_insert_point(p->m, &p->g, pre) - 1, 0)) {
    return 1;
  }
  if (rm_pass_skipped("guards")) {
    return 0;
  }
  if (rm_entry_jump(p) >= 0 && rm_touched_first(p, s, 0, 1) &&
      rm_touched_first(p, s, 1, 1)) {
    s->guard = 1;
    return 1;
  }
  if (rm_guarded_entry(p) >= 0 && rm_touched_first(p, s, 0, 0) &&
      rm_touched_first(p, s, 1, 0)) {
    s->guard = 2;
    return 1;
  }
  return 0;
}

static void rm_put(RmPromote *p, int at, const RmInst *in) {
  if (p->nput == p->cap) {
    int cap = p->cap ? p->cap * 2 : 16;
    RmPut *grown = realloc(p->puts, (size_t)cap * sizeof(*grown));
    if (!grown) {
      p->failed = 1;
      return;
    }
    p->puts = grown;
    p->cap = cap;
  }
  p->puts[p->nput].at = at;
  p->puts[p->nput].order = p->nput;
  p->puts[p->nput].inst = *in;
  p->nput++;
}

static void rm_put_store(RmPromote *p, const RmSlot *s, int reg, int at) {
  RmInst st;
  rm_fill(&st, RM_OP, (RiscvOp)s->store_op, RM_NONE, s->addr, reg, s->off,
          RM_NONE);
  rm_put(p, at, &st);
}

static void rm_tail_exit(RmPromote *p, const RmSlot *s, int reg, int branch) {
  RmInst in;
  int label = rm_label(p->m);
  rm_fill(&in, RM_LABEL, RISCV_OP_INVALID, RM_NONE, RM_NONE, RM_NONE, 0,
          label);
  rm_put(p, p->m->count, &in);
  rm_put_store(p, s, reg, p->m->count);
  rm_fill(&in, RM_JUMP, RISCV_OP_INVALID, RM_NONE, RM_NONE, RM_NONE, 0,
          p->m->code[branch].obj);
  rm_put(p, p->m->count, &in);
  p->m->code[branch].obj = label;
}

static int rm_plan_exits(RmPromote *p, const RmSlot *s, int reg) {
  int k;
  for (k = rm_cfg_next_block(&p->g, p->loop, -1); k >= 0;
       k = rm_cfg_next_block(&p->g, p->loop, k)) {
    int last = p->g.b.last[k];
    const RmInst *end = &p->m->code[last];
    int j;
    for (j = 0; j < 2; j++) {
      int t = p->g.b.succ[k][j];
      if (t < 0 || rm_cfg_in_loop(&p->g, p->loop, t)) {
        continue;
      }
      if (end->kind == RM_BRANCH && j == 0) {
        rm_tail_exit(p, s, reg, last);
      } else if (end->kind == RM_JUMP) {
        rm_put_store(p, s, reg, last);
      } else {
        rm_put_store(p, s, reg, last + 1);
      }
    }
  }
  return !p->failed;
}

static void rm_rewrite_slot(RmPromote *p, const RmSlot *s, int reg) {
  int k;
  for (k = rm_cfg_next_block(&p->g, p->loop, -1); k >= 0;
       k = rm_cfg_next_block(&p->g, p->loop, k)) {
    int i;
    for (i = p->g.b.first[k]; i <= p->g.b.last[k]; i++) {
      RmInst *in = &p->m->code[i];
      RmAccess a;
      int value;
      if (!rm_access_of(p, i, &a) || !rm_slot_matches(p, s, &a)) {
        continue;
      }
      if (!a.store) {
        rm_fill(in, RM_MV, RISCV_OP_INVALID, in->rd, reg, RM_NONE, 0, RM_NONE);
        continue;
      }
      value = in->rs2;
      if (value == RISCV_ZERO) {
        rm_fill(in, RM_LI, RISCV_OP_INVALID, reg, RM_NONE, RM_NONE, 0, RM_NONE);
      } else if (s->width * 8 >= p->m->xlen) {
        rm_fill(in, RM_MV, RISCV_OP_INVALID, reg, value, RM_NONE, 0, RM_NONE);
      } else {
        rm_fill(in, RM_EXT, RISCV_OP_INVALID, reg, value, RM_NONE, 0, RM_NONE);
        in->width = (unsigned char)s->width;
        in->flags = rm_load_unsigned(s->load_op) ? RM_F_UNSIGNED : 0;
      }
    }
  }
}

static int rm_compare_puts(const void *a, const void *b) {
  const RmPut *x = a;
  const RmPut *y = b;
  if (x->at != y->at) {
    return x->at < y->at ? -1 : 1;
  }
  return x->order < y->order ? -1 : x->order > y->order;
}

static int rm_apply_puts(RmPromote *p) {
  RmFunc *m = p->m;
  RmInst *out = malloc(((size_t)m->count + (size_t)p->nput + 1) * sizeof(*out));
  int n = 0;
  int i;
  int k = 0;
  if (!out) {
    return 0;
  }
  qsort(p->puts, (size_t)p->nput, sizeof(*p->puts), rm_compare_puts);
  for (i = 0; i <= m->count; i++) {
    while (k < p->nput && p->puts[k].at == i) {
      out[n++] = p->puts[k++].inst;
    }
    if (i < m->count) {
      out[n++] = m->code[i];
    }
  }
  free(m->code);
  m->code = out;
  m->cap = m->count + p->nput + 1;
  m->count = n;
  return 1;
}

static int rm_ends_closed(const RmFunc *m) {
  return m->count > 0 && (m->code[m->count - 1].kind == RM_RET ||
                          m->code[m->count - 1].kind == RM_JUMP);
}

static int rm_promote_slot(RmPromote *p, const RmSlot *s) {
  int reg = rm_vreg(p->m);
  int pre = p->g.loop_pre[p->loop];
  RmInst load;
  if (reg == RM_NONE) {
    return 0;
  }
  p->nput = 0;
  p->failed = 0;
  rm_fill(&load, RM_OP, (RiscvOp)s->load_op, reg, s->addr, RM_NONE, s->off,
          RM_NONE);
  if (s->guard == 2) {
    rm_put(p, rm_guarded_entry(p), &load);
    if (!rm_plan_exits(p, s, reg)) {
      return 0;
    }
  } else if (s->guard) {
    int jump = rm_entry_jump(p);
    int head = p->g.loop_head[p->loop];
    const RmInst *test = &p->m->code[p->g.b.last[head]];
    int skip = rm_label(p->m);
    RmInst label;
    rm_fill(&p->m->code[jump], RM_BRANCH, rm_invert((RiscvOp)test->op),
            RM_NONE, test->rs1, test->rs2, 0, skip);
    rm_put(p, jump + 1, &load);
    if (!rm_plan_exits(p, s, reg)) {
      return 0;
    }
    rm_fill(&label, RM_LABEL, RISCV_OP_INVALID, RM_NONE, RM_NONE, RM_NONE, 0,
            skip);
    rm_put(p, p->g.b.last[head] + 1, &label);
  } else {
    rm_put(p, rm_cfg_insert_point(p->m, &p->g, pre), &load);
    if (!rm_plan_exits(p, s, reg)) {
      return 0;
    }
  }
  rm_rewrite_slot(p, s, reg);
  return rm_apply_puts(p);
}

static int g_rm_promote_line;

static int rm_find_slot(RmPromote *p, RmSlot *s) {
  int k;
  for (k = rm_cfg_next_block(&p->g, p->loop, -1); k >= 0;
       k = rm_cfg_next_block(&p->g, p->loop, k)) {
    int i;
    for (i = p->g.b.first[k]; i <= p->g.b.last[k]; i++) {
      const RmInst *in = &p->m->code[i];
      RmAccess a;
      int fits;
      if (!rm_access_of(p, i, &a) || !a.store || in->kind != RM_OP ||
          !rm_width_of(in->op) || !rm_is_vreg(a.addr) ||
          p->inside[a.addr - RM_VREG0] != 0 || in->obj >= 0) {
        continue;
      }
      s->addr = a.addr;
      s->off = a.off;
      s->width = a.width;
      s->store_op = rm_store_for(a.width);
      s->load_op = RISCV_OP_INVALID;
      fits = rm_slot_fits(p, s);
      if (fits && rm_slot_safe(p, s)) {
        g_rm_promote_line = rm_why_line(p->m, i);
        return 1;
      }
      rm_why_declined(fits ? "promote-guard" : "promote-alias",
                      rm_why_line(p->m, i), 0);
    }
  }
  return 0;
}

static int rm_promote_open(RmPromote *p, RmFunc *m) {
  size_t n = (size_t)(m->nvreg - RM_VREG0) + 1;
  memset(p, 0, sizeof(*p));
  p->m = m;
  if (!rm_cfg_build(m, &p->g)) {
    return 0;
  }
  p->base = malloc(n * sizeof(*p->base));
  p->inside = malloc(n * sizeof(int));
  if (!p->base || !p->inside) {
    free(p->base);
    free(p->inside);
    rm_cfg_free(&p->g);
    return 0;
  }
  rm_base_build(p);
  return 1;
}

static void rm_promote_close(RmPromote *p) {
  free(p->base);
  free(p->inside);
  free(p->puts);
  rm_cfg_free(&p->g);
}

static int rm_promote_once(RmFunc *m) {
  RmPromote p;
  int rank;
  int done = 0;
  if (!rm_ends_closed(m) || !rm_promote_open(&p, m)) {
    return 0;
  }
  for (rank = p.g.nloops - 1; rank >= 0 && !done; rank--) {
    RmSlot s;
    p.loop = rm_cfg_loop_by_rank(&p.g, rank);
    if (p.loop < 0 || p.g.loop_pre[p.loop] < 0 || !rm_loop_clean(&p)) {
      continue;
    }
    rm_count_inside(&p);
    rm_work(m, p.g.b.count);
    if (rm_find_slot(&p, &s)) {
      done = rm_promote_slot(&p, &s) ? 1 : -1;
    }
  }
  rm_promote_close(&p);
  return done;
}

static int rm_promote_pays(const RmFunc *trial, const RmFunc *m) {
  int64_t a = rm_dynamic_weight(trial);
  int64_t b = rm_dynamic_weight(m);
  if (a < 0 || b < 0) {
    return 0;
  }
  if (rm_objective() == RM_OBJECTIVE_SIZE && trial->count > m->count) {
    return 0;
  }
  return a < b;
}

int rm_promote_memory(RmFunc *m) {
  int changed = 0;
  int round;
  for (round = 0; round < RM_PROMOTE_ROUNDS && !m->exhausted; round++) {
    RmFunc trial;
    int r;
    if (!rm_copy(&trial, m)) {
      break;
    }
    r = rm_promote_once(&trial);
    if (r <= 0 || !rm_cleanup(&trial) || trial.failed ||
        !rm_promote_pays(&trial, m)) {
      rm_free(&trial);
      break;
    }
    rm_why_did("promote", g_rm_promote_line, 0);
    rm_free(m);
    *m = trial;
    changed = 1;
  }
  return changed;
}

#define RM_READ_SLOTS 32
#define RM_READ_SKIPS 16
#define RM_READ_TRIES 4

typedef struct {
  RmSlot s;
  int uses;
} RmRead;

typedef struct {
  int labels[RM_READ_SKIPS];
  int count;
} RmReadSkips;

static int rm_read_fits(const RmPromote *p, const RmSlot *s) {
  int uses = 0;
  int k;
  for (k = rm_cfg_next_block(&p->g, p->loop, -1); k >= 0;
       k = rm_cfg_next_block(&p->g, p->loop, k)) {
    int i;
    for (i = p->g.b.first[k]; i <= p->g.b.last[k]; i++) {
      RmAccess a;
      if (!rm_access_of(p, i, &a)) {
        continue;
      }
      if (!a.store) {
        if (rm_slot_matches(p, s, &a)) {
          if (p->m->code[i].op != s->load_op) {
            return 0;
          }
          uses++;
        }
        continue;
      }
      if (a.addr == s->addr && a.addr != RM_NONE) {
        if (rm_overlaps(s->off, s->width, a.off, a.width)) {
          return 0;
        }
        continue;
      }
      if (!rm_bases_apart(p->m, rm_base_reg(p, s->addr), a.base)) {
        return 0;
      }
    }
  }
  return uses;
}

static int rm_read_mode(const RmPromote *p) {
  int pre = p->g.loop_pre[p->loop];
  const RmInst *last = &p->m->code[p->g.b.last[pre]];
  if (rm_entry_jump(p) >= 0) {
    return 1;
  }
  if (rm_guarded_entry(p) >= 0) {
    return 2;
  }
  if (last->kind != RM_BRANCH && last->kind != RM_RET &&
      p->g.b.succ[pre][0] == p->g.loop_head[p->loop] &&
      p->g.b.succ[pre][1] < 0) {
    return 3;
  }
  return 0;
}

static int rm_defined_in(const RmFunc *m, int reg, int from, int to) {
  int i;
  for (i = from; i < to; i++) {
    int regs[40];
    int c = rm_defs(&m->code[i], regs);
    int k;
    for (k = 0; k < c; k++) {
      if (regs[k] == reg) {
        return 1;
      }
    }
  }
  return 0;
}

static int rm_skip_loads_slot(const RmInst *in, const RmSlot *s,
                              const int *same, int n) {
  return in->kind == RM_OP && in->op == s->load_op && in->obj < 0 &&
         in->imm == s->off && !(in->flags & RM_F_VOLATILE) &&
         rm_same_has(same, n, in->rs1);
}

static int rm_skip_loads(const RmPromote *p, const RmSlot *s, int mode) {
  const RmFunc *m = p->m;
  int pre = p->g.loop_pre[p->loop];
  int last = p->g.b.last[pre];
  int head = p->g.loop_head[p->loop];
  int taken = mode == 1 ? p->g.b.succ[head][1] : p->g.b.succ[pre][0];
  int same[2];
  int n = 1;
  int steps = 0;
  int i;
  same[0] = s->addr;
  for (i = last - 1; i >= p->g.b.first[pre]; i--) {
    const RmInst *in = &m->code[i];
    if (rm_defined_in(m, s->addr, i, i + 1)) {
      if (in->kind == RM_MV && rm_is_vreg(in->rs1) &&
          !rm_defined_in(m, in->rs1, i, last + 1)) {
        same[n++] = in->rs1;
      }
      break;
    }
  }
  for (i = p->g.b.first[taken]; i < m->count && steps++ < RM_PROMOTE_SCAN;
       i++) {
    const RmInst *in = &m->code[i];
    RmAccess a;
    int regs[40];
    int c;
    int k;
    if (in->kind == RM_LABEL) {
      continue;
    }
    if (rm_skip_loads_slot(in, s, same, n)) {
      return in->rs1;
    }
    if (rm_ends_block(in) || rm_unknown_effect(in) ||
        (in->flags & (RM_F_ASM | RM_F_ASM_BLOCK)) ||
        (rm_access_of(p, i, &a) && a.store)) {
      return 0;
    }
    c = rm_defs(in, regs);
    for (k = 0; k < c; k++) {
      if (rm_same_drop(same, &n, regs[k], RM_NONE) && n == 0) {
        return 0;
      }
    }
  }
  return 0;
}

static int rm_read_safe(const RmPromote *p, RmSlot *s, int mode) {
  int pre = p->g.loop_pre[p->loop];
  s->guard = 0;
  if (rm_base_reg(p, s->addr).kind == RM_BASE_FRAME ||
      rm_accessed_before(p, s, pre,
                         rm_cfg_insert_point(p->m, &p->g, pre) - 1, 1)) {
    return 1;
  }
  if (mode == 0 || rm_pass_skipped("guards") ||
      !rm_touched_first(p, s, 0, mode == 1)) {
    return 0;
  }
  if (mode != 3 && !rm_pass_skipped("guard-skip")) {
    s->via = rm_skip_loads(p, s, mode);
    if (s->via) {
      return 1;
    }
    s->via = s->addr;
  }
  s->guard = mode;
  return 1;
}

static int rm_read_listed(const RmRead *r, int n, const RmSlot *s) {
  int k;
  for (k = 0; k < n; k++) {
    if (r[k].s.addr == s->addr && r[k].s.off == s->off &&
        r[k].s.width == s->width) {
      return 1;
    }
  }
  return 0;
}

static int rm_read_candidate(const RmPromote *p, int i, RmSlot *s) {
  const RmInst *in = &p->m->code[i];
  RmAccess a;
  if (!rm_access_of(p, i, &a) || a.store || in->kind != RM_OP ||
      !rm_width_of(in->op) || in->obj >= 0 || !rm_is_vreg(a.addr) ||
      p->inside[a.addr - RM_VREG0] != 0 || (in->flags & RM_F_VOLATILE)) {
    return 0;
  }
  s->addr = a.addr;
  s->off = a.off;
  s->width = a.width;
  s->load_op = in->op;
  s->store_op = RISCV_OP_INVALID;
  s->guard = 0;
  s->via = a.addr;
  return 1;
}

static int rm_read_collect(const RmPromote *p, RmRead *r, int most) {
  int mode = rm_read_mode(p);
  int n = 0;
  int k;
  for (k = rm_cfg_next_block(&p->g, p->loop, -1); k >= 0 && n < most;
       k = rm_cfg_next_block(&p->g, p->loop, k)) {
    int i;
    for (i = p->g.b.first[k]; i <= p->g.b.last[k] && n < most; i++) {
      RmSlot s;
      int uses;
      if (!rm_read_candidate(p, i, &s) || rm_read_listed(r, n, &s)) {
        continue;
      }
      uses = rm_read_fits(p, &s);
      if (uses > 0 && rm_read_safe(p, &s, mode)) {
        r[n].s = s;
        r[n].uses = uses;
        n++;
      }
    }
  }
  return n;
}

static int rm_compare_reads(const void *a, const void *b) {
  const RmRead *x = a;
  const RmRead *y = b;
  return y->uses - x->uses;
}

static void rm_read_convert(RmPromote *p, int jump) {
  int head = p->g.loop_head[p->loop];
  const RmInst *test = &p->m->code[p->g.b.last[head]];
  int skip = rm_label(p->m);
  RmInst label;
  rm_fill(&p->m->code[jump], RM_BRANCH, rm_invert((RiscvOp)test->op), RM_NONE,
          test->rs1, test->rs2, 0, skip);
  rm_fill(&label, RM_LABEL, RISCV_OP_INVALID, RM_NONE, RM_NONE, RM_NONE, 0,
          skip);
  rm_put(p, p->g.b.last[head] + 1, &label);
}

static int rm_read_apply(RmPromote *p, const RmRead *r, int n) {
  int at = rm_cfg_insert_point(p->m, &p->g, p->g.loop_pre[p->loop]);
  int jump = rm_entry_jump(p);
  int guarded = rm_guarded_entry(p);
  int converted = 0;
  int k;
  p->nput = 0;
  p->failed = 0;
  for (k = 0; k < n; k++) {
    int reg = rm_vreg(p->m);
    int where = at;
    RmInst load;
    if (reg == RM_NONE) {
      return 0;
    }
    if (r[k].s.guard == 2) {
      where = guarded;
    } else if (r[k].s.guard == 1) {
      if (!converted) {
        rm_read_convert(p, jump);
        converted = 1;
      }
      where = jump + 1;
    }
    rm_fill(&load, RM_OP, (RiscvOp)r[k].s.load_op, reg, r[k].s.via, RM_NONE,
            r[k].s.off, RM_NONE);
    rm_put(p, where, &load);
    rm_rewrite_slot(p, &r[k].s, reg);
  }
  return !p->failed && rm_apply_puts(p);
}

static int rm_head_label(const RmPromote *p) {
  int head = p->g.loop_head[p->loop];
  const RmInst *in = &p->m->code[p->g.b.first[head]];
  if (rm_entry_jump(p) >= 0) {
    return p->m->code[p->g.b.last[head]].obj;
  }
  return in->kind == RM_LABEL ? in->obj : RM_NONE;
}

static int rm_read_clean(RmPromote *p) {
  int k;
  for (k = rm_cfg_next_block(&p->g, p->loop, -1); k >= 0;
       k = rm_cfg_next_block(&p->g, p->loop, k)) {
    int i;
    for (i = p->g.b.first[k]; i <= p->g.b.last[k]; i++) {
      if (p->m->code[i].flags & (RM_F_ASM | RM_F_ASM_BLOCK)) {
        return 0;
      }
    }
  }
  return rm_loop_clean(p);
}

static int rm_read_skipped(const RmReadSkips *skips, int label) {
  int k;
  for (k = 0; k < skips->count; k++) {
    if (skips->labels[k] == label) {
      return 1;
    }
  }
  return 0;
}

static int rm_read_once(RmFunc *m, const RmReadSkips *skips, int most,
                        int *label, int *used, int *via) {
  RmPromote p;
  RmRead *r = malloc((size_t)RM_READ_SLOTS * sizeof(*r));
  int rank;
  int done = 0;
  if (!r || !rm_ends_closed(m) || !rm_promote_open(&p, m)) {
    free(r);
    return 0;
  }
  for (rank = p.g.nloops - 1; rank >= 0 && !done; rank--) {
    int n;
    p.loop = rm_cfg_loop_by_rank(&p.g, rank);
    if (p.loop < 0 || p.g.loop_pre[p.loop] < 0 ||
        rm_head_label(&p) == RM_NONE ||
        rm_read_skipped(skips, rm_head_label(&p)) || !rm_read_clean(&p)) {
      continue;
    }
    rm_count_inside(&p);
    rm_work(m, p.g.b.count);
    n = rm_read_collect(&p, r, RM_READ_SLOTS);
    if (n == 0) {
      continue;
    }
    qsort(r, (size_t)n, sizeof(*r), rm_compare_reads);
    *used = n < most ? n : most;
    *label = rm_head_label(&p);
    done = rm_read_apply(&p, r, *used) ? 1 : -1;
    for (n = 0; n < *used; n++) {
      *via |= r[n].s.via != r[n].s.addr;
    }
  }
  rm_promote_close(&p);
  free(r);
  return done;
}

static int rm_bits_in(uint64_t v) {
  int n = 0;
  while (v) {
    v &= v - 1;
    n++;
  }
  return n;
}

static int rm_read_count_live(const uint64_t *live, const uint64_t *mask,
                              size_t words) {
  int n = 0;
  size_t w;
  for (w = 0; w < words; w++) {
    n += rm_bits_in(live[w] & mask[w]);
  }
  return n;
}

static void rm_read_mask(const RmFunc *m, const RmCfg *g, int loop,
                         uint64_t *mask) {
  int k;
  for (k = rm_cfg_next_block(g, loop, -1); k >= 0;
       k = rm_cfg_next_block(g, loop, k)) {
    int i;
    for (i = g->b.first[k]; i <= g->b.last[k]; i++) {
      int regs[40];
      int n = rm_uses(&m->code[i], regs);
      int j;
      n += rm_defs(&m->code[i], regs + n);
      for (j = 0; j < n; j++) {
        if (rm_is_vreg(regs[j]) || rm_in_pool(regs[j])) {
          rm_bit_set(mask, rm_node(regs[j]));
        }
      }
    }
  }
}

static int rm_read_pressure(const RmFunc *m, const RmCfg *g, int loop) {
  RmLive L;
  uint64_t *mask;
  uint64_t *live;
  int best = 0;
  int k;
  if (!rm_live_build(m, &g->b, &L)) {
    return -1;
  }
  mask = calloc(L.words + 1, sizeof(uint64_t));
  live = malloc((L.words + 1) * sizeof(uint64_t));
  if (!mask || !live) {
    free(mask);
    free(live);
    rm_live_free(&L);
    return -1;
  }
  rm_read_mask(m, g, loop, mask);
  for (k = rm_cfg_next_block(g, loop, -1); k >= 0;
       k = rm_cfg_next_block(g, loop, k)) {
    int i;
    int c;
    memcpy(live, L.out + (size_t)k * L.words, L.words * sizeof(uint64_t));
    c = rm_read_count_live(live, mask, L.words);
    best = c > best ? c : best;
    for (i = g->b.last[k]; i >= g->b.first[k]; i--) {
      rm_live_step(&m->code[i], live);
      c = rm_read_count_live(live, mask, L.words);
      best = c > best ? c : best;
    }
  }
  free(mask);
  free(live);
  rm_live_free(&L);
  return best;
}

static int rm_loop_pressure(const RmFunc *m, int label) {
  RmCfg g;
  int result = -1;
  int block;
  if (label < 0 || label >= m->nlabel || !rm_cfg_build(m, &g)) {
    return -1;
  }
  block = g.b.label_block[label];
  if (block >= 0 && g.block_loop[block] >= 0) {
    result = rm_read_pressure(m, &g, g.block_loop[block]);
  }
  rm_cfg_free(&g);
  return result;
}

static int rm_read_pays(const RmFunc *trial, const RmFunc *m, int via) {
  RmFunc reused;
  int pays;
  if (rm_promote_pays(trial, m)) {
    return 1;
  }
  if (!via || rm_pass_skipped("guard-skip") || !rm_copy(&reused, trial)) {
    return 0;
  }
  pays = rm_reuse_extended(&reused) && rm_cleanup(&reused) && !reused.failed &&
         rm_promote_pays(&reused, m);
  rm_free(&reused);
  return pays;
}

static int rm_read_round(RmFunc *m, RmReadSkips *skips) {
  int most = RM_READ_SLOTS;
  int tries;
  int label = RM_NONE;
  int room = -1;
  for (tries = 0; tries < RM_READ_TRIES && most > 0; tries++) {
    RmFunc trial;
    int used = 0;
    int via = 0;
    int r;
    int after = -1;
    if (!rm_copy(&trial, m)) {
      return 0;
    }
    r = rm_read_once(&trial, skips, most, &label, &used, &via);
    if (r == 0) {
      rm_free(&trial);
      return 0;
    }
    if (room < 0) {
      int before = rm_loop_pressure(m, label);
      room = before > rm_pool_size() ? before : rm_pool_size();
    }
    if (r > 0 && rm_cleanup(&trial) && !trial.failed) {
      after = rm_loop_pressure(&trial, label);
    }
    if (after >= 0 && after <= room && rm_read_pays(&trial, m, via)) {
      rm_free(m);
      *m = trial;
      return 2;
    }
    rm_free(&trial);
    most = after > room ? used - (after - room) : 0;
  }
  if (skips->count == RM_READ_SKIPS) {
    return 0;
  }
  skips->labels[skips->count++] = label;
  return 1;
}

int rm_hoist_loads(RmFunc *m) { return !m->thrifty && rm_hoist_reads(m); }

int rm_hoist_reads(RmFunc *m) {
  RmReadSkips skips;
  int changed = 0;
  int round;
  skips.count = 0;
  if (rm_hoist_invariants(m) && (m->failed || !rm_cleanup(m))) {
    return 0;
  }
  for (round = 0; round < RM_PROMOTE_ROUNDS * 2 && !m->exhausted; round++) {
    int r = rm_read_round(m, &skips);
    if (r == 0) {
      break;
    }
    changed |= r == 2;
  }
  if (changed && !rm_pass_skipped("guard-skip") && !m->failed &&
      rm_reuse_extended(m) && !rm_cleanup(m)) {
    return 0;
  }
  return changed;
}
