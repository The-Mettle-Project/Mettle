#include "codegen/binary/riscv_facts.h"
#include "codegen/binary/riscv_mir_prog.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RM_FREE_NEVER                                                          \
  ((1u << RISCV_ZERO) | (1u << RISCV_RA) | (1u << RISCV_SP) |                 \
   (1u << RISCV_GP) | (1u << RISCV_TP) | (1u << RISCV_T0) |                   \
   (1u << RISCV_T5) | (1u << RISCV_T6))

static int rm_free_color(const RmFunc *m, int reg) {
  if (reg >= RM_VREG0 && m->color) {
    return m->color[reg - RM_VREG0];
  }
  return reg;
}

static uint32_t rm_free_regs(const RmFunc *m, const int *regs, int n) {
  uint32_t out = 0;
  int k;
  for (k = 0; k < n; k++) {
    int c = rm_free_color(m, regs[k]);
    if (c >= 0 && c < 32) {
      out |= 1u << c;
    }
  }
  return out;
}

static uint32_t rm_free_asm(const RvProgram *p, const RmInst *in) {
  const RvFnInfo *callee;
  RvAsmFx fx;
  if (in->flags & RM_F_ASM_BLOCK) {
    return rv_asm_effects(p, in->sym, &fx) ? fx.names : 0xFFFFFFFFu;
  }
  callee = rv_find_fn(p, in->sym);
  return callee && callee->asm_named ? callee->asm_names : 0xFFFFFFFFu;
}

static uint32_t rm_free_named(const RvProgram *p, const RmPrepared *slot) {
  const RmFunc *m = &slot->m;
  uint32_t named = slot->fr.saved | (1u << RISCV_SP);
  int i;
  for (i = 0; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    int regs[40];
    if ((in->flags & RM_F_DEAD) || in->kind == RM_ENTRY ||
        in->kind == RM_RET) {
      continue;
    }
    named |= rm_free_regs(m, regs, rm_uses(in, regs));
    named |= rm_free_regs(m, regs, rm_defs(in, regs));
    if (in->kind == RM_OP || in->kind == RM_LI || in->kind == RM_SYM ||
        in->kind == RM_FUNC || in->kind == RM_STR || in->kind == RM_FRAME ||
        in->kind == RM_LOAD_SYM || in->kind == RM_STORE_SYM ||
        in->kind == RM_TABLE) {
      int c1 = rm_free_color(m, in->rs1);
      int c2 = rm_free_color(m, in->rs2);
      int cd = rm_free_color(m, in->rd);
      named |= (c1 >= 0 && c1 < 32 ? 1u << c1 : 0) |
               (c2 >= 0 && c2 < 32 ? 1u << c2 : 0) |
               (cd >= 0 && cd < 32 ? 1u << cd : 0);
    }
    if (in->kind == RM_CALL) {
      named |= (1u << RISCV_RA) | in->def_mask | in->use_mask;
      if (in->flags & RM_F_ASM) {
        named |= rm_free_asm(p, in);
      }
    }
  }
  return named;
}

static int rm_free_handler(const RvProgram *p, size_t i) {
  return p->fns[i].fn && p->fns[i].fn->is_interrupt;
}

void rm_handlers_last(const RvProgram *p, size_t *order, size_t n) {
  size_t *tail = malloc((n + 1) * sizeof(*tail));
  size_t k;
  size_t a = 0;
  size_t b = 0;
  if (!tail) {
    return;
  }
  for (k = 0; k < n; k++) {
    if (rm_free_handler(p, order[k])) {
      tail[b++] = order[k];
    } else {
      order[a++] = order[k];
    }
  }
  memcpy(order + a, tail, b * sizeof(*tail));
  free(tail);
}

static int rm_free_unmasks(const IRFunction *fn) {
  static const char *const names[] = {"mettle_irq_enable", "mettle_irq_restore",
                                      "mettle_csr_set_mstatus",
                                      "mettle_csr_write_mstatus"};
  size_t i;
  size_t k;
  for (k = 0; k < sizeof(names) / sizeof(names[0]); k++) {
    if (fn->name && strcmp(fn->name, names[k]) == 0) {
      return 1;
    }
  }
  for (i = 0; i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    if ((in->op == IR_OP_INLINE_ASM && in->text &&
         (strstr(in->text, "mstatus") || strstr(in->text, "sstatus"))) ||
        in->op == IR_OP_CALL_INDIRECT) {
      return 1;
    }
  }
  return 0;
}

static int rm_free_nests(const RvProgram *p, size_t root, char *seen) {
  size_t *stack = malloc((p->fn_count + 1) * sizeof(*stack));
  size_t depth = 0;
  int nests = 0;
  if (!stack) {
    return 1;
  }
  stack[depth++] = root;
  seen[root] = 1;
  while (depth > 0 && !nests) {
    const IRFunction *fn = p->fns[stack[--depth]].fn;
    size_t i;
    nests = rm_free_unmasks(fn);
    for (i = 0; !nests && i < fn->instruction_count; i++) {
      const IRInstruction *in = &fn->instructions[i];
      RvFnInfo *callee = in->op == IR_OP_CALL && in->text
                             ? rv_find_fn(p, in->text)
                             : NULL;
      size_t c;
      if (!callee) {
        continue;
      }
      c = (size_t)(callee - p->fns);
      if (!seen[c]) {
        seen[c] = 1;
        stack[depth++] = c;
      }
    }
  }
  free(stack);
  return nests;
}

static int rm_free_handlers_nest(const RvProgram *p) {
  char *seen = calloc(p->fn_count + 1, 1);
  size_t i;
  int nests = !seen;
  for (i = 0; !nests && i < p->fn_count; i++) {
    if (p->fns[i].reachable && rm_free_handler(p, i)) {
      memset(seen, 0, p->fn_count + 1);
      nests = rm_free_nests(p, i, seen);
    }
  }
  free(seen);
  return nests;
}

void rm_handler_free_plan(RvProgram *p, RmProgram *prog) {
  uint32_t named = RM_FREE_NEVER;
  size_t i;
  p->handler_free = 0;
  if ((riscv_emit_extensions(p->e) & RISCV_EXT_E) ||
      rm_free_handlers_nest(p)) {
    return;
  }
  for (i = 0; i < p->fn_count; i++) {
    const RvFnInfo *info = &p->fns[i];
    if (!info->reachable || info->label < 0 || rm_free_handler(p, i)) {
      continue;
    }
    if (info->fn->is_naked) {
      named |= info->asm_named ? info->asm_names : 0xFFFFFFFFu;
    } else if (prog->fns[i].state == RM_PREP_READY) {
      named |= rm_free_named(p, &prog->fns[i]);
    } else {
      named |= 0xFFFFFFFFu;
    }
    {
      long long mask = (long long)named;
      rv_fact(p->mir_report > 0, RV_FACT_FREE_NAMED, info->fn->name, NULL,
              &mask, 1, "riscv-free-named %s %08x\n", info->fn->name,
              (unsigned)named);
    }
  }
  p->handler_free = ~named;
  {
    long long mask = (long long)p->handler_free;
    rv_fact(p->mir_report > 0, RV_FACT_FREE, NULL, NULL, &mask, 1,
            "riscv-free %08x\n", (unsigned)p->handler_free);
  }
}

static int rm_free_by_start(const void *a, const void *b) {
  size_t x = *(const size_t *)a;
  size_t y = *(const size_t *)b;
  return x < y ? -1 : x > y;
}

static int rm_free_owner_handler(const RvProgram *p, const size_t *starts,
                                 const size_t *owner, size_t count,
                                 size_t item) {
  size_t lo = 0;
  size_t hi = count;
  while (lo < hi) {
    size_t mid = (lo + hi) / 2;
    if (starts[mid] <= item) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  return lo > 0 && rm_free_handler(p, owner[lo - 1]);
}

static int rm_free_check_items(RvProgram *p, const size_t *starts,
                               const size_t *owner, size_t count) {
  size_t k;
  for (k = 0; k < p->e->item_count; k++) {
    unsigned hit;
    if (k < p->functions_end &&
        rm_free_owner_handler(p, starts, owner, count, k)) {
      continue;
    }
    hit = rv_asm_item_names(&p->e->items[k]) & p->handler_free;
    if (hit) {
      int r = 0;
      while (!((hit >> r) & 1u)) {
        r++;
      }
      riscv_fail(p->e,
                 "an interrupt handler keeps x%d without saving it, but code "
                 "outside every handler names it",
                 r);
      return 0;
    }
  }
  return 1;
}

int rv_handler_free_scan(RvProgram *p) {
  size_t *pairs;
  size_t *starts;
  size_t *owner;
  size_t count = 0;
  size_t i;
  int ok;
  if (!p->handler_free) {
    return 1;
  }
  pairs = malloc((p->fn_count + 1) * 2 * sizeof(*pairs));
  starts = malloc((p->fn_count + 1) * sizeof(*starts));
  owner = malloc((p->fn_count + 1) * sizeof(*owner));
  if (!pairs || !starts || !owner) {
    free(pairs);
    free(starts);
    free(owner);
    return 0;
  }
  for (i = 0; i < p->fn_count; i++) {
    const RvFnInfo *info = &p->fns[i];
    if (info->reachable && info->label >= 0 &&
        info->label < p->e->label_count) {
      pairs[2 * count] = p->e->label_item[info->label];
      pairs[2 * count + 1] = i;
      count++;
    }
  }
  qsort(pairs, count, 2 * sizeof(*pairs), rm_free_by_start);
  for (i = 0; i < count; i++) {
    starts[i] = pairs[2 * i];
    owner[i] = pairs[2 * i + 1];
  }
  ok = rm_free_check_items(p, starts, owner, count);
  free(pairs);
  free(starts);
  free(owner);
  return ok;
}

#define RM_RENAME_MAX 6

typedef struct {
  int from[RM_RENAME_MAX];
  int to[RM_RENAME_MAX];
  int count;
} RmRename;

static uint32_t rm_phys_refs(const RmInst *in) {
  uint32_t out = 0;
  int regs[40];
  int n;
  int k;
  n = rm_uses(in, regs);
  for (k = 0; k < n; k++) {
    out |= regs[k] >= 0 && regs[k] < 32 ? 1u << regs[k] : 0;
  }
  n = rm_defs(in, regs);
  for (k = 0; k < n; k++) {
    out |= regs[k] >= 0 && regs[k] < 32 ? 1u << regs[k] : 0;
  }
  return out;
}

static uint32_t rm_phys_reads(const RmInst *in) {
  uint32_t out = 0;
  int regs[40];
  int n = rm_uses(in, regs);
  int k;
  for (k = 0; k < n; k++) {
    out |= regs[k] >= 0 && regs[k] < 32 ? 1u << regs[k] : 0;
  }
  return out;
}

static int rm_rename_to(const RmRename *r, int reg) {
  int k;
  for (k = 0; k < r->count; k++) {
    if (r->from[k] == reg) {
      return r->to[k];
    }
  }
  return reg;
}

static int rm_rename_inputs(const RmFunc *m, int at, uint32_t inputs,
                            int *first) {
  uint32_t seen = 0;
  int i = at - 1;
  while (i >= 0 && (m->code[i].kind == RM_MV || m->code[i].kind == RM_LI) &&
         m->code[i].rd >= 0 && m->code[i].rd < 32 &&
         ((inputs >> m->code[i].rd) & 1u)) {
    seen |= 1u << m->code[i].rd;
    i--;
  }
  *first = i + 1;
  return seen == inputs;
}

static int rm_rename_outputs(const RmFunc *m, int at, uint32_t defs,
                             int *last) {
  uint32_t live = defs;
  int i = at + 1;
  while (i < m->count && m->code[i].kind == RM_MV &&
         m->code[i].rs1 >= 0 && m->code[i].rs1 < 32 &&
         ((live >> m->code[i].rs1) & 1u) && rm_is_vreg(m->code[i].rd)) {
    i++;
  }
  *last = i;
  for (; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    uint32_t reads = rm_phys_reads(in);
    uint32_t refs = rm_phys_refs(in);
    if (reads & live) {
      return 0;
    }
    live &= ~(refs & ~reads);
    if (!live) {
      return 1;
    }
  }
  return 1;
}

static int rm_rename_pick(RmRename *r, uint32_t regs, uint32_t avail) {
  int reg;
  r->count = 0;
  for (reg = 1; reg < 32; reg++) {
    int f = 0;
    if (!((regs >> reg) & 1u)) {
      continue;
    }
    while (f < 32 && !((avail >> f) & 1u)) {
      f++;
    }
    if (f >= 32 || r->count >= RM_RENAME_MAX) {
      return 0;
    }
    avail &= ~(1u << f);
    r->from[r->count] = reg;
    r->to[r->count++] = f;
  }
  return 1;
}

static int64_t rm_rename_pack(const RmRename *r) {
  int64_t packed = 0;
  int k;
  for (k = 0; k < r->count; k++) {
    packed |= (int64_t)(r->from[k] | (r->to[k] << 5)) << (10 * k);
  }
  return packed;
}

static void rm_rename_apply(RmFunc *m, int first, int at, int last,
                            const RmRename *r) {
  int i;
  for (i = first; i < at; i++) {
    m->code[i].rd = rm_rename_to(r, m->code[i].rd);
  }
  for (i = at + 1; i < last; i++) {
    m->code[i].rs1 = rm_rename_to(r, m->code[i].rs1);
  }
  m->code[at].use_mask = 0;
  m->code[at].def_mask = 0;
  for (i = 0; i < r->count; i++) {
    m->code[at].def_mask |= 1u << r->to[i];
  }
  for (i = first; i < at; i++) {
    m->code[at].use_mask |= 1u << m->code[i].rd;
  }
  m->code[at].imm = rm_rename_pack(r);
}

static int rm_rename_text_ok(const RvProgram *p, const RmInst *in) {
  const RvFnInfo *callee;
  const char *text = in->sym;
  RvAsmFx fx;
  if (!(in->flags & RM_F_ASM_BLOCK)) {
    callee = rv_find_fn(p, in->sym);
    text = callee ? callee->asm_inline : NULL;
  }
  return text && !strstr(text, "c.") && rv_asm_effects(p, text, &fx) &&
         !fx.floats;
}

void rm_handler_rename(const RvProgram *p, RmFunc *m) {
  uint32_t used = 0;
  int i;
  if (!m->handler || !m->handler_free) {
    return;
  }
  for (i = 0; i < m->count; i++) {
    used |= rm_phys_refs(&m->code[i]);
  }
  for (i = 0; i < m->count; i++) {
    RmInst *in = &m->code[i];
    RmRename r;
    int first;
    int last;
    uint32_t touched = in->use_mask | in->def_mask;
    if (in->kind != RM_CALL || !(in->flags & RM_F_ASM) || in->imm != 0 ||
        !rm_rename_text_ok(p, in) ||
        !rm_rename_inputs(m, i, in->use_mask, &first) ||
        !rm_rename_outputs(m, i, in->def_mask, &last) ||
        !rm_rename_pick(&r, touched, m->handler_free & ~used)) {
      continue;
    }
    rm_rename_apply(m, first, i, last, &r);
  }
}

int rm_rename_emitted(RiscvEmit *e, size_t from, int64_t packed) {
  RmRename r;
  size_t k;
  r.count = 0;
  while (packed && r.count < RM_RENAME_MAX) {
    r.from[r.count] = (int)(packed & 31);
    r.to[r.count++] = (int)((packed >> 5) & 31);
    packed >>= 10;
  }
  for (k = from; k < e->item_count; k++) {
    RiscvItem *item = &e->items[k];
    if (riscv_op_is_float(item->inst.op)) {
      return 0;
    }
    item->inst.rd = rm_rename_to(&r, item->inst.rd);
    item->inst.rs1 = rm_rename_to(&r, item->inst.rs1);
    item->inst.rs2 = rm_rename_to(&r, item->inst.rs2);
    item->base = rm_rename_to(&r, item->base);
  }
  return riscv_emit_refresh(e, from);
}

static int rm_reach_next(const RmFunc *m, const char *reach, const int *at,
                         int i) {
  const RmInst *in = &m->code[i];
  int follows = i + 1 < m->count && reach[i + 1];
  int target = in->obj >= 0 && in->obj < m->nlabel && at[in->obj] >= 0 &&
               reach[at[in->obj]];
  switch (in->kind) {
  case RM_RET:
  case RM_TABLE:
    return 1;
  case RM_JUMP:
    return target;
  case RM_BRANCH:
    return follows || target;
  case RM_CALL:
    return in->def_mask == 0 && !(in->flags & RM_F_ASM) ? 0 : follows;
  default:
    return follows;
  }
}

uint32_t rm_handler_written(const RmFunc *m, int *calls) {
  char *reach = calloc((size_t)m->count + 1, 1);
  int *at = malloc(((size_t)m->nlabel + 1) * sizeof(int));
  uint32_t written = 0;
  int changed = 1;
  int i;
  *calls = 0;
  if (!reach || !at) {
    free(reach);
    free(at);
    return 0xFFFFFFFFu;
  }
  for (i = 0; i < m->nlabel; i++) {
    at[i] = -1;
  }
  for (i = 0; i < m->count; i++) {
    if (m->code[i].kind == RM_LABEL && m->code[i].obj >= 0 &&
        m->code[i].obj < m->nlabel) {
      at[m->code[i].obj] = i;
    }
  }
  while (changed) {
    changed = 0;
    for (i = m->count - 1; i >= 0; i--) {
      char r = (char)rm_reach_next(m, reach, at, i);
      if (r != reach[i]) {
        reach[i] = r;
        changed = 1;
      }
    }
  }
  for (i = 0; i < m->count; i++) {
    int regs[40];
    if (!reach[i]) {
      continue;
    }
    if (m->code[i].kind == RM_CALL && !(m->code[i].flags & RM_F_ASM)) {
      *calls = 1;
    }
    written |= rm_free_regs(m, regs, rm_defs(&m->code[i], regs));
  }
  free(reach);
  free(at);
  return written;
}
