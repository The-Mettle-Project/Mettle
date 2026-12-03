#include "codegen/binary/riscv_stack.h"

#include <stdlib.h>
#include <string.h>

#define RS_CSR_MSTATUS 0x300
#define RS_CSR_MTVEC 0x305
#define RS_MIE_BIT 8

enum { RK_UNKNOWN = 0, RK_CONST, RK_SP, RK_LABEL, RK_SYM, RK_SPVAR };

typedef struct {
  int64_t d;
  unsigned char kind[32];
  int64_t val[32];
} RsState;

typedef struct {
  RsCtx *c;
  size_t fn;
  size_t base;
  size_t count;
  RsState **st;
  size_t *work;
  size_t work_count;
  unsigned char *queued;
  RsResult *out;
} RsWalk;

static void rs_unbounded(RsResult *r, const char *why) {
  if (r->bounded) {
    r->bounded = 0;
    snprintf(r->why, sizeof(r->why), "%s", why);
  }
}

static void rs_take(RsResult *acc, int64_t d, const RsResult *callee,
                    size_t callee_fn) {
  if (!callee->bounded) {
    rs_unbounded(acc, callee->why);
  }
  if (!acc->irq_on[0] && callee->irq_on[0]) {
    snprintf(acc->irq_on, sizeof(acc->irq_on), "%s", callee->irq_on);
  }
  if (d + callee->depth > acc->depth ||
      (acc->deep == RS_NO_FN && d + callee->depth == acc->depth &&
       callee->depth > 0)) {
    acc->depth = d + callee->depth;
    acc->deep = callee_fn;
  }
}

static void rs_value(const RsState *s, int reg, int *kind, int64_t *val) {
  if (reg == RISCV_SP) {
    *kind = RK_SP;
    *val = s->d;
    return;
  }
  *kind = s->kind[reg];
  *val = s->val[reg];
}

static void rs_set(RsState *s, int reg, int kind, int64_t val) {
  if (reg > 0 && reg < 32 && reg != RISCV_SP) {
    s->kind[reg] = (unsigned char)kind;
    s->val[reg] = kind == RK_UNKNOWN ? 0 : val;
  }
}

static int64_t rs_sext32(int64_t v) { return (int64_t)(int32_t)(uint32_t)v; }

static int rs_add_kinds(int ka, int64_t va, int kb, int64_t vb, int sub,
                        int64_t *out) {
  if (ka == RK_CONST && kb == RK_CONST) {
    *out = sub ? va - vb : va + vb;
    return RK_CONST;
  }
  if (ka == RK_SP && kb == RK_CONST) {
    *out = sub ? va + vb : va - vb;
    return RK_SP;
  }
  if (!sub && ka == RK_CONST && kb == RK_SP) {
    *out = vb - va;
    return RK_SP;
  }
  return RK_UNKNOWN;
}

static int rs_const_op(const RiscvInst *in, int64_t v, int64_t *out) {
  switch (in->op) {
  case RISCV_OP_SLLI:
    *out = (int64_t)((uint64_t)v << (in->imm & 63));
    return RK_CONST;
  case RISCV_OP_ORI:
    *out = v | in->imm;
    return RK_CONST;
  case RISCV_OP_XORI:
    *out = v ^ in->imm;
    return RK_CONST;
  default:
    *out = v & in->imm;
    return RK_CONST;
  }
}

static int rs_compute(const RsState *s, const RiscvInst *in, int64_t *out) {
  int ka;
  int kb;
  int64_t va;
  int64_t vb;
  rs_value(s, in->rs1, &ka, &va);
  switch (in->op) {
  case RISCV_OP_ADDI:
    return rs_add_kinds(ka, va, RK_CONST, in->imm, 0, out);
  case RISCV_OP_ADDIW:
    if (ka != RK_CONST) {
      return RK_UNKNOWN;
    }
    *out = rs_sext32(va + in->imm);
    return RK_CONST;
  case RISCV_OP_LUI:
    *out = rs_sext32((int64_t)((uint64_t)in->imm << 12));
    return RK_CONST;
  case RISCV_OP_ANDI:
    if (ka == RK_SP && in->imm < 0 && (-in->imm & (-in->imm - 1)) == 0) {
      *out = va - in->imm - 1;
      return RK_SP;
    }
    return ka == RK_CONST ? rs_const_op(in, va, out) : RK_UNKNOWN;
  case RISCV_OP_SLLI:
  case RISCV_OP_ORI:
  case RISCV_OP_XORI:
    return ka == RK_CONST ? rs_const_op(in, va, out) : RK_UNKNOWN;
  case RISCV_OP_ADD:
  case RISCV_OP_SUB:
    rs_value(s, in->rs2, &kb, &vb);
    return rs_add_kinds(ka, va, kb, vb, in->op == RISCV_OP_SUB, out);
  default:
    return RK_UNKNOWN;
  }
}

static int rs_from_sp(const RsState *s, int reg) {
  return reg == RISCV_SP || s->kind[reg] == RK_SP || s->kind[reg] == RK_SPVAR;
}

static int rs_derives_sp(const RsState *s, const RiscvInst *in) {
  const RiscvOpInfo *info = riscv_op_info(in->op);
  if (!info || in->op == RISCV_OP_JALR) {
    return 0;
  }
  if (info->format == RISCV_FMT_I || info->format == RISCV_FMT_SHIFT) {
    return rs_from_sp(s, in->rs1);
  }
  return info->format == RISCV_FMT_R &&
         (rs_from_sp(s, in->rs1) || rs_from_sp(s, in->rs2));
}

static int rs_writes_x(const RiscvInst *in) {
  const RiscvOpInfo *info = riscv_op_info(in->op);
  if (!info || in->rd <= 0 || in->rd >= 32) {
    return 0;
  }
  switch (info->format) {
  case RISCV_FMT_S:
  case RISCV_FMT_B:
  case RISCV_FMT_FIXED:
  case RISCV_FMT_STACK:
  case RISCV_FMT_SPAIR:
  case RISCV_FMT_FLOAD:
  case RISCV_FMT_FSTORE:
  case RISCV_FMT_FR4:
    return 0;
  default:
    return !riscv_op_freg(in->op, RISCV_F_RD);
  }
}

static void rs_clobber_saved(RsState *s, int a01) {
  int r;
  for (r = 0; r < 32; r++) {
    if (r == RISCV_RA || riscv_reg_is_callee_saved(r) ||
        (a01 && (r == RISCV_A0 || r == RISCV_A0 + 1))) {
      rs_set(s, r, RK_UNKNOWN, 0);
    }
  }
}

static void rs_clobber_call(RsState *s) {
  int r;
  for (r = 1; r < 32; r++) {
    if (r != RISCV_SP && !riscv_reg_is_callee_saved(r)) {
      rs_set(s, r, RK_UNKNOWN, 0);
    }
  }
}

static int rs_process_entry(const RsWalk *w) {
  const char *name = w->c->fns[w->fn].name;
  return riscv_ecall_linux() && name && strcmp(name, "_start") == 0;
}

static void rs_reset(RsWalk *w, size_t item, int main_stack) {
  rs_add_root(w->c, main_stack ? RS_ROOT_MAIN : RS_ROOT_HART, w->fn,
              item + 1);
}

static void rs_note_irq_on(RsWalk *w, size_t item) {
  char where[96];
  if (!w->out->irq_on[0]) {
    rs_where(w->c, item, where, sizeof(where));
    snprintf(w->out->irq_on, sizeof(w->out->irq_on), "%s", where);
  }
}

static void rs_trap_target(RsWalk *w, const RsState *s, int reg) {
  if (s->kind[reg] == RK_LABEL) {
    size_t item = rs_label_item(w->c, (int)s->val[reg]);
    size_t fn = item == (size_t)-1 ? RS_NO_FN : rs_fn_of_item(w->c, item);
    if (fn != RS_NO_FN) {
      rs_add_root(w->c, RS_ROOT_IRQ, fn, item);
    }
  } else if (s->kind[reg] == RK_SYM) {
    size_t fn =
        rs_fn_by_name(w->c, w->c->e->items[(size_t)s->val[reg]].symbol);
    if (fn != RS_NO_FN) {
      rs_add_root(w->c, RS_ROOT_IRQ, fn, w->c->fns[fn].start);
    }
  }
}

static void rs_csr(RsWalk *w, size_t item, const RsState *s,
                   const RiscvInst *in) {
  int writes = in->op == RISCV_OP_CSRRW || in->op == RISCV_OP_CSRRWI ||
               ((in->op == RISCV_OP_CSRRS) && in->rs1 != RISCV_ZERO);
  if (in->csr == RS_CSR_MTVEC && in->op == RISCV_OP_CSRRW) {
    rs_trap_target(w, s, in->rs1);
  }
  if (in->csr != RS_CSR_MSTATUS) {
    return;
  }
  if (in->op == RISCV_OP_CSRRSI || in->op == RISCV_OP_CSRRWI) {
    writes = (in->imm & RS_MIE_BIT) != 0;
  }
  if (in->op == RISCV_OP_CSRRS && s->kind[in->rs1] == RK_CONST) {
    writes = (s->val[in->rs1] & RS_MIE_BIT) != 0;
  }
  if (writes) {
    rs_note_irq_on(w, item);
  }
}

static void rs_stack_op(RsState *s, const RiscvInst *in) {
  if (in->op == RISCV_OP_CM_PUSH) {
    s->d -= in->imm;
    return;
  }
  if (in->op == RISCV_OP_CM_MVA01S || in->op == RISCV_OP_CM_MVSA01) {
    rs_clobber_saved(s, 1);
    return;
  }
  s->d -= in->imm;
  rs_clobber_saved(s, in->op == RISCV_OP_CM_POPRETZ);
}

static int rs_inst(RsWalk *w, size_t item, RsState *s) {
  const RiscvInst *in = &w->c->e->items[item].inst;
  const RiscvOpInfo *info = riscv_op_info(in->op);
  int64_t v = 0;
  int kind;
  char where[96];
  char why[RS_WHY];
  if (info && (info->format == RISCV_FMT_CSR ||
               info->format == RISCV_FMT_CSR_IMM)) {
    rs_csr(w, item, s, in);
  }
  if (info && (info->format == RISCV_FMT_STACK ||
               info->format == RISCV_FMT_SPAIR)) {
    rs_stack_op(s, in);
    return 1;
  }
  if (!rs_writes_x(in)) {
    return 1;
  }
  kind = rs_compute(s, in, &v);
  if (kind == RK_UNKNOWN && rs_derives_sp(s, in)) {
    kind = RK_SPVAR;
    v = 0;
  }
  if (in->rd != RISCV_SP) {
    rs_set(s, in->rd, kind, v);
    return 1;
  }
  if (kind == RK_SPVAR) {
    rs_where(w->c, item, where, sizeof(where));
    snprintf(why, sizeof(why),
             "sp moves by an amount that is not a constant at %s", where);
    rs_unbounded(w->out, why);
    return 0;
  }
  if (kind != RK_SP) {
    rs_reset(w, item, rs_process_entry(w));
    return 0;
  }
  s->d = v;
  return 1;
}

static int rs_pair(RsWalk *w, size_t item, RsState *s) {
  const RiscvItem *it = &w->c->e->items[item];
  if (it->inst.op == RISCV_OP_ADDI) {
    if (it->inst.rd == RISCV_SP) {
      rs_reset(w, item, strcmp(it->symbol, "__mettle_stack_top") == 0);
      return 0;
    }
    rs_set(s, it->inst.rd, RK_SYM, (int64_t)item);
    return 1;
  }
  if (rs_writes_x(&it->inst)) {
    if (it->inst.rd == RISCV_SP) {
      rs_reset(w, item, 0);
      return 0;
    }
    rs_set(s, it->inst.rd, RK_UNKNOWN, 0);
  }
  return 1;
}

static int rs_effect(RsWalk *w, size_t item, RsState *s) {
  const RiscvItem *it = &w->c->e->items[item];
  switch (it->kind) {
  case RISCV_ITEM_INST:
    return rs_inst(w, item, s);
  case RISCV_ITEM_LABEL_ADDRESS:
    rs_set(s, it->inst.rd, RK_LABEL, it->label);
    return 1;
  case RISCV_ITEM_SYMBOL_PAIR:
    return rs_pair(w, item, s);
  case RISCV_ITEM_SYMBOL_CALL:
    rs_set(s, it->base, RK_UNKNOWN, 0);
    return 1;
  default:
    return 1;
  }
}

static int rs_same(const RsState *a, const RsState *b) {
  return memcmp(a->kind, b->kind, sizeof(a->kind)) == 0 &&
         memcmp(a->val, b->val, sizeof(a->val)) == 0;
}

static void rs_push(RsWalk *w, size_t item) {
  if (!w->queued[item - w->base]) {
    w->queued[item - w->base] = 1;
    w->work[w->work_count++] = item;
  }
}

static int rs_call(RsWalk *w, const RsState *s, size_t target);
static int rs_tail(RsWalk *w, const RsState *s, size_t target);

static void rs_flow_to(RsWalk *w, size_t item, const RsState *s) {
  RsState **slot;
  char where[96];
  char why[RS_WHY];
  int r;
  if (item < w->base || item >= w->base + w->count) {
    if (item < w->c->e->item_count && rs_tail(w, s, item)) {
      w->out->returns = 1;
    }
    return;
  }
  slot = &w->st[item - w->base];
  if (!*slot) {
    *slot = malloc(sizeof(RsState));
    if (!*slot) {
      w->c->failed = 1;
      return;
    }
    **slot = *s;
    rs_push(w, item);
    return;
  }
  if ((*slot)->d != s->d) {
    rs_where(w->c, item, where, sizeof(where));
    snprintf(why, sizeof(why), "sp differs on the paths into %s", where);
    rs_unbounded(w->out, why);
    return;
  }
  if (rs_same(*slot, s)) {
    return;
  }
  for (r = 0; r < 32; r++) {
    int a = (*slot)->kind[r];
    int b = s->kind[r];
    if (a != b || (*slot)->val[r] != s->val[r]) {
      int moved = a == RK_SPVAR || b == RK_SPVAR || (a == RK_SP && b == RK_SP);
      rs_set(*slot, r, moved ? RK_SPVAR : RK_UNKNOWN, 0);
    }
  }
  rs_push(w, item);
}

static void rs_recursion(RsWalk *w, size_t callee) {
  char why[RS_WHY];
  size_t at = 0;
  size_t k;
  size_t used;
  while (at < w->c->path_count && w->c->path[at] != callee) {
    at++;
  }
  used = (size_t)snprintf(why, sizeof(why), "recursion:");
  for (k = at; k < w->c->path_count && used < sizeof(why); k++) {
    used += (size_t)snprintf(why + used, sizeof(why) - used, " %s ->",
                             rs_name(w->c->fns[w->c->path[k]].name));
  }
  if (used < sizeof(why)) {
    snprintf(why + used, sizeof(why) - used, " %s",
             rs_name(w->c->fns[callee].name));
  }
  rs_unbounded(w->out, why);
}

static int rs_flat_cycle(const RsCtx *c, size_t fn) {
  size_t at = 0;
  size_t k;
  while (at < c->path_count && c->path[at] != fn) {
    at++;
  }
  for (k = at + 1; k < c->path_count; k++) {
    if (!c->path_flat[k]) {
      return 0;
    }
  }
  return at < c->path_count;
}

static int rs_call_as(RsWalk *w, const RsState *s, size_t target, int tail) {
  size_t fn = rs_fn_of_item(w->c, target);
  const RsResult *r;
  RsResult tmp;
  if (fn == RS_NO_FN) {
    rs_unbounded(w->out, "a call into no function");
    return 1;
  }
  if (w->c->e->items[target].offset == w->c->fns[fn].off) {
    w->c->entering_flat = tail && s->d == 0;
    r = rs_fn_result(w->c, fn);
    w->c->entering_flat = 0;
    if (!r && tail && s->d == 0 && rs_flat_cycle(w->c, fn)) {
      return 1;
    }
    if (!r) {
      rs_recursion(w, fn);
      return 1;
    }
  } else {
    rs_entry_result(w->c, fn, target, &tmp);
    r = &tmp;
  }
  rs_take(w->out, s->d, r, fn);
  return r->returns;
}

static int rs_call(RsWalk *w, const RsState *s, size_t target) {
  return rs_call_as(w, s, target, 0);
}

static int rs_tail(RsWalk *w, const RsState *s, size_t target) {
  return rs_call_as(w, s, target, 1);
}

static int rs_indirect(RsWalk *w, const RsState *s, size_t item, int jump) {
  size_t *list = NULL;
  size_t count = 0;
  size_t i;
  char where[96];
  char why[RS_WHY];
  int returns = 0;
  int open;
  if (w->c->thread_entry != RS_NO_FN && w->fn == w->c->thread_main) {
    return rs_call_as(w, s, w->c->fns[w->c->thread_entry].start, jump);
  }
  rs_candidates(w->c, w->fn, jump, &list, &count);
  open = rs_open_sites(w->c, w->fn);
  if (!count && !open && w->c->fns[w->fn].ir &&
      !w->c->fns[w->fn].ir->is_naked) {
    free(list);
    return 0;
  }
  if (!count || open) {
    rs_where(w->c, item, where, sizeof(where));
    snprintf(why, sizeof(why), "indirect %s at %s: %s", jump ? "jump" : "call",
             where,
             open == 2 ? "a function pointer made from an integer"
             : jump    ? "no address-taken function it can reach"
                       : "no address-taken function of its type");
    rs_unbounded(w->out, why);
    returns = 1;
  }
  for (i = 0; i < count; i++) {
    returns |= rs_call_as(w, s, w->c->fns[list[i]].start, jump);
  }
  free(list);
  return returns;
}

static int rs_register_target(RsWalk *w, const RsState *s, int reg,
                              size_t *target) {
  if (s->kind[reg] == RK_LABEL) {
    *target = rs_label_item(w->c, (int)s->val[reg]);
    return *target != (size_t)-1;
  }
  if (s->kind[reg] == RK_SYM) {
    size_t fn =
        rs_fn_by_name(w->c, w->c->e->items[(size_t)s->val[reg]].symbol);
    *target = fn == RS_NO_FN ? (size_t)-1 : w->c->fns[fn].start;
    return fn != RS_NO_FN;
  }
  return 0;
}

static void rs_ijump(RsWalk *w, size_t item, const RsState *s) {
  size_t target;
  size_t first = 0;
  size_t n = 0;
  size_t i;
  char where[96];
  char why[RS_WHY];
  int table;
  int reg = w->c->e->items[item].inst.rs1;
  if (w->c->e->items[item].kind == RISCV_ITEM_INST &&
      rs_register_target(w, s, reg, &target)) {
    if (target > w->base && target < w->base + w->count) {
      rs_flow_to(w, target, s);
    } else if (rs_tail(w, s, target)) {
      w->out->returns = 1;
    }
    return;
  }
  table = rs_jump_table(w->c, w->fn, item, &first, &n);
  if (table > 0) {
    for (i = 0; i < n; i++) {
      target = rs_label_item(w->c, w->c->e->items[first + i].label);
      if (target != (size_t)-1) {
        rs_flow_to(w, target, s);
      }
    }
    return;
  }
  if (table < 0) {
    rs_where(w->c, item, where, sizeof(where));
    snprintf(why, sizeof(why),
             "indirect jump at %s: a jump table of this function does not "
             "follow its jump",
             where);
    rs_unbounded(w->out, why);
    w->out->returns = 1;
    return;
  }
  if (rs_indirect(w, s, item, 1)) {
    w->out->returns = 1;
  }
}

static void rs_after_call(RsWalk *w, size_t item, RsState *s, int returns) {
  if (returns) {
    rs_clobber_call(s);
    rs_flow_to(w, item + 1, s);
  }
}

static void rs_icall(RsWalk *w, size_t item, RsState *s) {
  size_t target;
  int reg = w->c->e->items[item].inst.rs1;
  int returns;
  if (rs_thread_clone(w->c, w->fn)) {
    return;
  }
  if (w->c->e->items[item].kind == RISCV_ITEM_INST &&
      rs_register_target(w, s, reg, &target)) {
    returns = rs_call(w, s, target);
  } else {
    returns = rs_indirect(w, s, item, 0);
  }
  rs_after_call(w, item, s, returns);
}

static void rs_fall(RsWalk *w, size_t item, const RsState *s) {
  if (item + 1 < w->base + w->count) {
    rs_flow_to(w, item + 1, s);
  } else if (item + 1 < w->c->e->item_count && rs_tail(w, s, item + 1)) {
    w->out->returns = 1;
  }
}

static void rs_flow(RsWalk *w, size_t item, RsState *s) {
  RsStep step = rs_step(w->c, w->fn, item);
  switch (step.flow) {
  case RS_FALL:
    rs_fall(w, item, s);
    return;
  case RS_BRANCH:
    rs_flow_to(w, step.target, s);
    rs_fall(w, item, s);
    return;
  case RS_GOTO:
    rs_flow_to(w, step.target, s);
    return;
  case RS_CALL:
    rs_after_call(w, item, s, rs_call(w, s, step.target));
    return;
  case RS_TAIL:
    if (rs_tail(w, s, step.target)) {
      w->out->returns = 1;
    }
    return;
  case RS_ICALL:
    rs_icall(w, item, s);
    return;
  case RS_IJUMP:
    rs_ijump(w, item, s);
    return;
  case RS_RET:
    w->out->returns = 1;
    return;
  default:
    return;
  }
}

static void rs_visit(RsWalk *w, size_t item) {
  RsState s = *w->st[item - w->base];
  w->queued[item - w->base] = 0;
  if (!rs_effect(w, item, &s)) {
    return;
  }
  if (s.d > w->out->depth) {
    w->out->depth = s.d;
    w->out->deep = RS_NO_FN;
  }
  rs_flow(w, item, &s);
}

static void rs_init_result(RsResult *r) {
  memset(r, 0, sizeof(*r));
  r->bounded = 1;
  r->deep = RS_NO_FN;
}

static void rs_walk(RsCtx *c, size_t fn, size_t entry, RsResult *out) {
  RsWalk w;
  RsState first;
  size_t i;
  memset(&w, 0, sizeof(w));
  rs_init_result(out);
  w.c = c;
  w.fn = fn;
  w.base = c->fns[fn].start;
  w.count = c->fns[fn].end - w.base;
  w.out = out;
  w.st = calloc(w.count + 1, sizeof(*w.st));
  w.work = calloc(w.count + 1, sizeof(*w.work));
  w.queued = calloc(w.count + 1, 1);
  if (!w.st || !w.work || !w.queued) {
    c->failed = 1;
  } else {
    memset(&first, 0, sizeof(first));
    first.kind[0] = RK_CONST;
    rs_flow_to(&w, entry, &first);
    while (w.work_count && !c->failed) {
      rs_visit(&w, w.work[--w.work_count]);
    }
  }
  for (i = 0; w.st && i < w.count; i++) {
    free(w.st[i]);
  }
  free(w.st);
  free(w.work);
  free(w.queued);
}

static int rs_fixed_routine(const RsCtx *c, RsFn *f) {
  if (!f->name || strcmp(f->name, RV_UDIV_NAME) != 0 ||
      !rv_udiv_digits_wanted(c->p)) {
    return 0;
  }
  rs_init_result(&f->res);
  f->res.depth = RV_UDIV_FRAME;
  f->res.returns = 1;
  return 1;
}

const RsResult *rs_fn_result(RsCtx *c, size_t fn) {
  RsFn *f = &c->fns[fn];
  if (f->state == 2) {
    return &f->res;
  }
  if (f->state == 1) {
    return NULL;
  }
  if (rs_fixed_routine(c, f)) {
    f->state = 2;
    return &f->res;
  }
  f->state = 1;
  c->path_flat[c->path_count] = (unsigned char)c->entering_flat;
  c->entering_flat = 0;
  c->path[c->path_count++] = fn;
  rs_walk(c, fn, f->start, &f->res);
  c->path_count--;
  f->state = 2;
  return &f->res;
}

void rs_entry_result(RsCtx *c, size_t fn, size_t item, RsResult *out) {
  if (c->nest > 64) {
    rs_init_result(out);
    rs_unbounded(out, "entries inside functions nest too deeply");
    return;
  }
  c->nest++;
  rs_walk(c, fn, item, out);
  c->nest--;
}

int rs_push_root(RsCtx *c, RsRootKind kind, size_t fn, size_t item) {
  RsRoot *grown;
  if (c->root_count == c->root_cap) {
    size_t cap = c->root_cap ? c->root_cap * 2 : 16;
    grown = realloc(c->roots, cap * sizeof(*grown));
    if (!grown) {
      c->failed = 1;
      return 0;
    }
    c->roots = grown;
    c->root_cap = cap;
  }
  memset(&c->roots[c->root_count], 0, sizeof(c->roots[0]));
  c->roots[c->root_count].kind = kind;
  c->roots[c->root_count].fn = fn;
  c->roots[c->root_count].item = item;
  c->root_count++;
  return 1;
}

void rs_add_root(RsCtx *c, RsRootKind kind, size_t fn, size_t item) {
  size_t i;
  if (c->e->items[item].offset == c->fns[fn].off) {
    item = c->fns[fn].start;
  }
  for (i = 0; i < c->root_count; i++) {
    if (c->roots[i].kind == kind && c->roots[i].item == item &&
        !c->roots[i].thread) {
      return;
    }
  }
  rs_push_root(c, kind, fn, item);
}
