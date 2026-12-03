#include "codegen/binary/riscv_mir_opt.h"
#include "codegen/binary/riscv_core.h"
#include "common.h"

#include <stdlib.h>
#include <string.h>

#define RM_IV_CLASSES 4
#define RM_IV_PENDING 64
#define RM_WORD_MIN (-2147483647LL - 1)
#define RM_WORD_MAX 2147483647LL

typedef struct {
  int valid;
  int64_t scale;
  int sreg;
  int base[2];
  int64_t weight[2];
  int64_t offset;
} RmAffine;

typedef struct {
  RmAffine form;
  int reg;
  int roots;
} RmIvClass;

typedef struct {
  int at;
  int order;
  RmInst inst;
} RmPending;

typedef struct {
  RmFunc *m;
  RmCfg g;
  RmDefs d;
  int loop;
  int *inside;
  RmAffine *form;
  unsigned char *signs;
  unsigned char *zeros;
  int known;
  int iv;
  int add_at;
  int inc_at;
  int64_t step;
  int word;
  int init_known;
  int64_t init;
  int bounded;
  int64_t bound;
  int ranged;
  int64_t lo;
  int64_t hi;
  int outer_done;
  int first_at;
  int last_at;
  unsigned char *outer_state;
  int64_t *outer_lo;
  int64_t *outer_hi;
  RmIvClass classes[RM_IV_CLASSES];
  int nclass;
  RmPending pending[RM_IV_PENDING];
  int npending;
  int failed;
} RmIvs;

static RmAffine rm_no_form(void) {
  RmAffine f;
  memset(&f, 0, sizeof(f));
  f.sreg = RM_NONE;
  f.base[0] = RM_NONE;
  f.base[1] = RM_NONE;
  return f;
}

static RmAffine rm_form(int64_t scale, int base, int64_t offset) {
  RmAffine f = rm_no_form();
  f.valid = 1;
  f.scale = scale;
  f.base[0] = base;
  f.weight[0] = base == RM_NONE ? 0 : 1;
  f.offset = offset;
  return f;
}

static int64_t rm_wrap_add(int64_t a, int64_t b) {
  return (int64_t)((uint64_t)a + (uint64_t)b);
}

static int64_t rm_wrap_mul(int64_t a, int64_t b) {
  return (int64_t)((uint64_t)a * (uint64_t)b);
}

static int rm_in_loop_at(const RmIvs *s, int at) {
  return rm_cfg_in_loop(&s->g, s->loop, s->g.b.block_of[at]);
}

static int rm_after_step(const RmIvs *s, int at) {
  int here = s->g.b.block_of[at];
  int step = s->g.b.block_of[s->inc_at];
  if (here == step) {
    return at > s->inc_at;
  }
  return rm_cfg_dominates(&s->g, step, here);
}

static int64_t rm_iv_word(const RmIvs *s, int64_t value) {
  return s->m->xlen == 32 ? (int64_t)(int32_t)(uint32_t)value : value;
}

static int rm_iv_constant(const RmIvs *s, int reg, int64_t *value) {
  const RmInst *def;
  if (reg == RISCV_ZERO) {
    *value = 0;
    return 1;
  }
  def = rm_single_def(&s->d, reg);
  if (!def || def->kind != RM_LI) {
    return 0;
  }
  *value = rm_iv_word(s, def->imm);
  return 1;
}

static int rm_iv_invariant(const RmIvs *s, int reg) {
  return rm_is_vreg(reg) && s->inside[reg - RM_VREG0] == 0;
}

static RmAffine rm_form_add(RmAffine a, RmAffine b);
static RmAffine rm_form_scale(RmAffine a, int64_t k);

static int rm_fixed_reg(const RmIvs *s, int reg) {
  return rm_iv_invariant(s, reg) && s->d.defs[reg - RM_VREG0] == 1;
}

static RmAffine rm_invariant_form(const RmIvs *s, int reg, int depth) {
  const RmInst *def = rm_single_def(&s->d, reg);
  RmAffine f = rm_no_form();
  if (depth < 3 && def && def->kind == RM_OP && rm_fixed_reg(s, reg) &&
      !rm_pass_skipped("bases")) {
    if (def->op == RISCV_OP_SLLI && def->imm < 32 &&
        rm_fixed_reg(s, def->rs1)) {
      f = rm_form_scale(rm_invariant_form(s, def->rs1, depth + 1),
                        (int64_t)1 << def->imm);
    } else if (def->op == RISCV_OP_ADD && rm_fixed_reg(s, def->rs1) &&
               rm_fixed_reg(s, def->rs2)) {
      f = rm_form_add(rm_invariant_form(s, def->rs1, depth + 1),
                      rm_invariant_form(s, def->rs2, depth + 1));
    }
  }
  return f.valid ? f : rm_form(0, reg, 0);
}

static RmAffine rm_operand_form(const RmIvs *s, int reg, int at) {
  int64_t c = 0;
  if (reg == s->iv) {
    return rm_form(1, RM_NONE, rm_after_step(s, at) ? s->step : 0);
  }
  if (rm_iv_constant(s, reg, &c)) {
    return rm_form(0, RM_NONE, c);
  }
  if (!rm_is_vreg(reg)) {
    return rm_no_form();
  }
  if (s->form[reg - RM_VREG0].valid) {
    return s->form[reg - RM_VREG0];
  }
  return rm_iv_invariant(s, reg) ? rm_invariant_form(s, reg, 0) : rm_no_form();
}

static int rm_form_term(RmAffine *f, int base, int64_t weight) {
  int k;
  if (base == RM_NONE || weight == 0) {
    return 1;
  }
  for (k = 0; k < 2; k++) {
    if (f->base[k] == base) {
      f->weight[k] = rm_wrap_add(f->weight[k], weight);
      if (f->weight[k] == 0) {
        f->base[k] = RM_NONE;
      }
      return 1;
    }
  }
  for (k = 0; k < 2; k++) {
    if (f->base[k] == RM_NONE) {
      f->base[k] = base;
      f->weight[k] = weight;
      return 1;
    }
  }
  return 0;
}

static void rm_form_order(RmAffine *f) {
  if (f->base[1] != RM_NONE &&
      (f->base[0] == RM_NONE || f->base[0] > f->base[1])) {
    int base = f->base[0];
    int64_t weight = f->weight[0];
    f->base[0] = f->base[1];
    f->weight[0] = f->weight[1];
    f->base[1] = base;
    f->weight[1] = weight;
  }
  if (f->base[1] == RM_NONE) {
    f->weight[1] = 0;
  }
  if (f->base[0] == RM_NONE) {
    f->weight[0] = 0;
  }
}

static RmAffine rm_form_join(RmAffine a, RmAffine b, int64_t sign) {
  RmAffine f = a;
  if (!a.valid || !b.valid ||
      (a.scale != 0 && b.scale != 0 && a.sreg != b.sreg)) {
    return rm_no_form();
  }
  f.sreg = a.scale != 0 ? a.sreg : b.sreg;
  f.scale = rm_wrap_add(a.scale, rm_wrap_mul(sign, b.scale));
  if (f.scale == 0) {
    f.sreg = RM_NONE;
  }
  f.offset = rm_wrap_add(a.offset, rm_wrap_mul(sign, b.offset));
  if (!rm_form_term(&f, b.base[0], rm_wrap_mul(sign, b.weight[0])) ||
      !rm_form_term(&f, b.base[1], rm_wrap_mul(sign, b.weight[1]))) {
    return rm_no_form();
  }
  rm_form_order(&f);
  return f;
}

static RmAffine rm_form_add(RmAffine a, RmAffine b) {
  return rm_form_join(a, b, 1);
}

static RmAffine rm_form_sub(RmAffine a, RmAffine b) {
  return rm_form_join(a, b, -1);
}

static RmAffine rm_form_scale(RmAffine a, int64_t k) {
  if (!a.valid || k == 0) {
    return rm_no_form();
  }
  a.scale = rm_wrap_mul(a.scale, k);
  a.weight[0] = rm_wrap_mul(a.weight[0], k);
  a.weight[1] = rm_wrap_mul(a.weight[1], k);
  a.offset = rm_wrap_mul(a.offset, k);
  return a;
}

static int rm_form_constant(const RmAffine *f) {
  return f->valid && f->scale == 0 && f->base[0] == RM_NONE &&
         f->base[1] == RM_NONE;
}

static int rm_small(int64_t v) {
  return v > -((int64_t)1 << 30) && v < ((int64_t)1 << 30);
}

static int rm_form_single(const RmAffine *f) {
  return f->valid && f->scale == 0 && f->base[0] != RM_NONE &&
         f->base[1] == RM_NONE && f->offset == 0;
}

static RmAffine rm_form_product(RmAffine a, RmAffine b) {
  RmAffine f = rm_no_form();
  if (!rm_form_single(&b) || a.scale == 0 || a.sreg != RM_NONE ||
      a.base[0] != RM_NONE || !rm_small(a.scale) || !rm_small(b.weight[0]) ||
      !rm_small(a.offset)) {
    return f;
  }
  f.valid = 1;
  f.scale = a.scale * b.weight[0];
  f.sreg = b.base[0];
  if (!rm_form_term(&f, b.base[0], a.offset * b.weight[0])) {
    return rm_no_form();
  }
  return f;
}

static RmAffine rm_form_mul(RmAffine a, RmAffine b) {
  RmAffine f;
  if (rm_form_constant(&a)) {
    return rm_form_scale(b, a.offset);
  }
  if (rm_form_constant(&b)) {
    return rm_form_scale(a, b.offset);
  }
  if (rm_pass_skipped("products")) {
    return rm_no_form();
  }
  f = rm_form_product(a, b);
  return f.valid ? f : rm_form_product(b, a);
}

static int rm_span_of(int64_t weight, int64_t lo, int64_t hi, int64_t *from,
                      int64_t *to) {
  int64_t a;
  int64_t b;
  if (!rm_small(weight) || !rm_small(lo) || !rm_small(hi)) {
    return 0;
  }
  a = weight * lo;
  b = weight * hi;
  *from += a < b ? a : b;
  *to += a < b ? b : a;
  return 1;
}

static int rm_form_range(const RmIvs *s, RmAffine f, int64_t *lo,
                         int64_t *hi) {
  int k;
  if (!f.valid || !s->ranged || !rm_small(f.offset) || f.sreg != RM_NONE) {
    return 0;
  }
  *lo = f.offset;
  *hi = f.offset;
  if (!rm_span_of(f.scale, s->lo, s->hi, lo, hi)) {
    return 0;
  }
  for (k = 0; k < 2; k++) {
    int r = f.base[k] - RM_VREG0;
    if (f.base[k] != RM_NONE &&
        (s->outer_state[r] != 1 ||
         !rm_span_of(f.weight[k], s->outer_lo[r], s->outer_hi[r], lo, hi))) {
      return 0;
    }
  }
  return 1;
}

static RmAffine rm_form_word(const RmIvs *s, RmAffine f, int is_unsigned) {
  int64_t lo = 0;
  int64_t hi = 0;
  if (!rm_form_range(s, f, &lo, &hi)) {
    return rm_no_form();
  }
  if (is_unsigned ? (lo < 0 || hi > 0xFFFFFFFFLL)
                  : (lo < RM_WORD_MIN || hi > RM_WORD_MAX)) {
    return rm_no_form();
  }
  return f;
}

static RmAffine rm_derive_op(const RmIvs *s, const RmInst *in, RmAffine a,
                             RmAffine b) {
  RmAffine imm = rm_form(0, RM_NONE, in->imm);
  switch ((RiscvOp)in->op) {
  case RISCV_OP_ADDI:
    return rm_form_add(a, imm);
  case RISCV_OP_ADDIW:
    return rm_form_word(s, rm_form_add(a, imm), 0);
  case RISCV_OP_ADD:
    return rm_form_add(a, b);
  case RISCV_OP_ADDW:
    return rm_form_word(s, rm_form_add(a, b), 0);
  case RISCV_OP_SUB:
    return rm_form_sub(a, b);
  case RISCV_OP_SUBW:
    return rm_form_word(s, rm_form_sub(a, b), 0);
  case RISCV_OP_SLLI:
    return rm_form_scale(a, (int64_t)1 << in->imm);
  case RISCV_OP_SLLIW:
    return rm_form_word(s, rm_form_scale(a, (int64_t)1 << in->imm), 0);
  case RISCV_OP_MUL:
    return rm_form_mul(a, b);
  case RISCV_OP_MULW:
    return rm_form_word(s, rm_form_mul(a, b), 0);
  default:
    return rm_no_form();
  }
}

static RmAffine rm_derive(const RmIvs *s, const RmInst *in, int at) {
  RmAffine a = rm_operand_form(s, in->rs1, at);
  RmAffine b = rm_operand_form(s, in->rs2, at);
  switch (in->kind) {
  case RM_MV:
    return a;
  case RM_EXT:
    return in->width == 4
               ? rm_form_word(s, a, (in->flags & RM_F_UNSIGNED) != 0)
               : rm_no_form();
  case RM_OP:
    return rm_derive_op(s, in, a, b);
  default:
    return rm_no_form();
  }
}

static int rm_derivable(const RmIvs *s, const RmInst *in, int at) {
  return at != s->inc_at && rm_pure_value(in) && in->rd != s->iv &&
         s->d.defs[in->rd - RM_VREG0] == 1;
}

static void rm_derive_forms(RmIvs *s) {
  int changed = 1;
  int guard = 0;
  if (s->add_at != s->inc_at) {
    s->form[s->m->code[s->add_at].rd - RM_VREG0] =
        rm_form(1, RM_NONE, s->step);
  }
  while (changed && guard++ < 16) {
    int i;
    changed = 0;
    for (i = s->first_at; i <= s->last_at; i++) {
      const RmInst *in = &s->m->code[i];
      RmAffine f;
      if (!rm_in_loop_at(s, i) || !rm_derivable(s, in, i) ||
          s->form[in->rd - RM_VREG0].valid) {
        continue;
      }
      f = rm_derive(s, in, i);
      if (f.valid && f.scale != 0) {
        s->form[in->rd - RM_VREG0] = f;
        changed = 1;
      }
    }
  }
}

static int rm_step_shape(RmIvs *s, int def_at) {
  const RmInst *def = &s->m->code[def_at];
  const RmInst *add = def;
  s->inc_at = def_at;
  s->add_at = def_at;
  if (def->kind == RM_MV) {
    add = rm_single_def(&s->d, def->rs1);
    if (!add) {
      return 0;
    }
    s->add_at = s->d.def_at[def->rs1 - RM_VREG0];
    if (!rm_in_loop_at(s, s->add_at) || rm_after_step(s, s->add_at) ||
        s->g.b.block_of[s->add_at] != s->g.b.block_of[def_at]) {
      return 0;
    }
  }
  if (add->kind != RM_OP || add->rs1 != s->iv || add->imm == 0 ||
      (add->op != RISCV_OP_ADDI && add->op != RISCV_OP_ADDIW)) {
    return 0;
  }
  s->step = add->imm;
  s->word = add->op == RISCV_OP_ADDIW;
  return 1;
}

static int rm_runs_each_time(const RmIvs *s, int at) {
  int head = s->g.loop_head[s->loop];
  int block = s->g.b.block_of[at];
  int p;
  if (s->g.block_loop[block] != s->loop) {
    return 0;
  }
  for (p = s->g.pred_start[head]; p < s->g.pred_start[head + 1]; p++) {
    int pred = s->g.pred_list[p];
    if (rm_cfg_in_loop(&s->g, s->loop, pred) &&
        !rm_cfg_dominates(&s->g, block, pred)) {
      return 0;
    }
  }
  return 1;
}

static int rm_find_step(RmIvs *s) {
  int i;
  int def_at = -1;
  for (i = s->first_at; i <= s->last_at; i++) {
    const RmInst *in = &s->m->code[i];
    int regs[40];
    int n = rm_in_loop_at(s, i) ? rm_defs(in, regs) : 0;
    int k;
    for (k = 0; k < n; k++) {
      if (regs[k] == s->iv) {
        def_at = i;
      }
    }
  }
  return def_at >= 0 && rm_step_shape(s, def_at) &&
         rm_runs_each_time(s, s->inc_at);
}

static int rm_reaches_loop(const RmIvs *s, int at) {
  int from = s->g.b.block_of[at];
  int pre = s->g.loop_pre[s->loop];
  return s->g.block_loop[from] == s->g.block_loop[pre] &&
         rm_cfg_dominates(&s->g, from, pre);
}

static int rm_init_value(RmIvs *s, const RmInst *in) {
  s->init = rm_iv_word(s, in->imm);
  return in->kind == RM_LI ||
         (in->kind == RM_MV && rm_iv_constant(s, in->rs1, &s->init));
}

static int rm_defines(const RmInst *in, int reg) {
  int regs[40];
  int n = (in->flags & RM_F_DEAD) ? 0 : rm_defs(in, regs);
  int k;
  for (k = 0; k < n; k++) {
    if (regs[k] == reg) {
      return 1;
    }
  }
  return 0;
}

static void rm_find_init(RmIvs *s) {
  int pre = s->g.loop_pre[s->loop];
  int i;
  int count = 0;
  s->init_known = 0;
  for (i = s->g.b.last[pre]; i >= s->g.b.first[pre]; i--) {
    if (rm_defines(&s->m->code[i], s->iv)) {
      s->init_known = rm_pure_value(&s->m->code[i]) &&
                      rm_init_value(s, &s->m->code[i]);
      return;
    }
  }
  for (i = 0; i < s->m->count; i++) {
    const RmInst *in = &s->m->code[i];
    if (rm_in_loop_at(s, i) || in->rd != s->iv || !rm_pure_value(in)) {
      continue;
    }
    count++;
    s->init_known = rm_init_value(s, in) && rm_reaches_loop(s, i);
  }
  if (count != 1 || s->d.defs[s->iv - RM_VREG0] != 2) {
    s->init_known = 0;
  }
}

typedef struct {
  int holds_at;
  int strict;
  int limit;
} RmGuard;

static int rm_guard_edge(const RmIvs *s, int at, RmGuard *guard) {
  const RmInst *in = &s->m->code[at];
  int block = s->g.b.block_of[at];
  int up = s->step > 0;
  int iv_first = in->rs1 == s->iv;
  int taken;
  if (in->kind != RM_BRANCH || (in->rs1 != s->iv && in->rs2 != s->iv) ||
      in->rs1 == in->rs2 || rm_after_step(s, at) ||
      (in->op != RISCV_OP_BLT && in->op != RISCV_OP_BGE)) {
    return 0;
  }
  guard->limit = iv_first ? in->rs2 : in->rs1;
  if (in->op == RISCV_OP_BLT) {
    taken = iv_first == up;
    guard->strict = 1;
  } else {
    taken = iv_first != up;
    guard->strict = 0;
  }
  if (!taken) {
    guard->strict = !guard->strict;
  }
  guard->holds_at = taken ? s->g.b.label_block[in->obj] : s->g.b.succ[block][1];
  return guard->holds_at >= 0;
}

static int rm_limit_value(const RmIvs *s, int reg, int64_t *value,
                          int *exact) {
  *exact = rm_iv_constant(s, reg, value);
  if (*exact) {
    return 1;
  }
  if (rm_iv_invariant(s, reg) && s->known &&
      s->signs[reg - RM_VREG0] >= 33) {
    *value = s->step > 0 ? RM_WORD_MAX : RM_WORD_MIN;
    return 1;
  }
  return 0;
}

static void rm_find_bound(RmIvs *s) {
  int i;
  s->bounded = 0;
  s->ranged = 0;
  for (i = s->first_at; i <= s->last_at && !s->bounded; i++) {
    RmGuard guard;
    int64_t limit = 0;
    int exact = 0;
    if (!rm_in_loop_at(s, i) || !rm_guard_edge(s, i, &guard) ||
        rm_cfg_pred_count(&s->g, guard.holds_at) != 1 ||
        !rm_cfg_dominates(&s->g, guard.holds_at,
                          s->g.b.block_of[s->inc_at]) ||
        !rm_limit_value(s, guard.limit, &limit, &exact)) {
      continue;
    }
    if (guard.strict) {
      limit += s->step > 0 ? -1 : 1;
    }
    s->bounded = 1;
    s->bound = limit;
    if (exact && s->init_known && rm_small(limit) && rm_small(s->init) &&
        rm_small(s->step)) {
      int64_t far = limit + s->step;
      s->ranged = 1;
      s->lo = s->step > 0 ? s->init : (far < s->init ? far : s->init);
      s->hi = s->step > 0 ? (far > s->init ? far : s->init) : s->init;
    }
  }
}

static int rm_step_wraps(const RmIvs *s) {
  int64_t next;
  if (!s->word) {
    return 0;
  }
  if (!s->bounded || !rm_small(s->step)) {
    return 1;
  }
  next = s->bound + s->step;
  return next < RM_WORD_MIN || next > RM_WORD_MAX;
}

static int rm_reducible(const RmAffine *f) {
  return f->valid && f->scale != 0 &&
         (f->scale != 1 || f->base[0] != RM_NONE || f->sreg != RM_NONE);
}

static int rm_defines_form(const RmIvs *s, const RmInst *in, int at) {
  return rm_derivable(s, in, at) && s->form[in->rd - RM_VREG0].valid;
}

static int rm_same_class(const RmAffine *a, const RmAffine *b) {
  return a->scale == b->scale && a->sreg == b->sreg &&
         a->base[0] == b->base[0] &&
         a->base[1] == b->base[1] && a->weight[0] == b->weight[0] &&
         a->weight[1] == b->weight[1];
}

static RmIvClass *rm_class_of(RmIvs *s, const RmAffine *f, int create) {
  int k;
  for (k = 0; k < s->nclass; k++) {
    if (rm_same_class(&s->classes[k].form, f)) {
      return &s->classes[k];
    }
  }
  if (!create || s->nclass >= RM_IV_CLASSES || !rm_small(f->weight[0]) ||
      !rm_small(f->weight[1])) {
    return NULL;
  }
  s->classes[s->nclass].form = *f;
  s->classes[s->nclass].reg = RM_NONE;
  s->classes[s->nclass].roots = 0;
  return &s->classes[s->nclass++];
}

static void rm_note_root(RmIvs *s, int reg, unsigned char *root) {
  RmAffine *f;
  RmIvClass *c;
  if (!rm_is_vreg(reg) || reg == s->iv) {
    return;
  }
  f = &s->form[reg - RM_VREG0];
  if (!rm_reducible(f) || root[reg - RM_VREG0]) {
    return;
  }
  c = rm_class_of(s, f, 1);
  if (c) {
    c->roots++;
    root[reg - RM_VREG0] = 1;
  }
}

static void rm_find_roots(RmIvs *s, unsigned char *root) {
  int i;
  for (i = s->first_at; i <= s->last_at; i++) {
    const RmInst *in = &s->m->code[i];
    int regs[40];
    int n;
    int k;
    if ((in->flags & RM_F_DEAD) || rm_defines_form(s, in, i)) {
      continue;
    }
    n = rm_uses(in, regs);
    for (k = 0; k < n; k++) {
      rm_note_root(s, regs[k], root);
    }
  }
}

static int rm_fits12(int64_t v) { return v >= -2048 && v <= 2047; }

static void rm_pend(RmIvs *s, int at, RmKind kind, RiscvOp op, int rd, int rs1,
                    int rs2, int64_t imm) {
  if (s->npending >= RM_IV_PENDING) {
    s->failed = 1;
    return;
  }
  s->pending[s->npending].at = at;
  s->pending[s->npending].order = s->npending;
  rm_fill(&s->pending[s->npending].inst, kind, op, rd, rs1, rs2,
          rm_iv_word(s, imm), RM_NONE);
  s->npending++;
}

static int rm_iv_fresh(RmIvs *s) {
  int reg = rm_vreg(s->m);
  if (reg == RM_NONE) {
    s->failed = 1;
    return RISCV_ZERO;
  }
  return reg;
}

static int rm_pend_weighted(RmIvs *s, int at, int reg, int64_t weight) {
  int t;
  int k = 0;
  if (weight == 1) {
    return reg;
  }
  t = rm_iv_fresh(s);
  while (k < 62 && ((int64_t)1 << k) != weight) {
    k++;
  }
  if (((int64_t)1 << k) == weight) {
    rm_pend(s, at, RM_OP, RISCV_OP_SLLI, t, reg, RM_NONE, k);
  } else {
    int c = rm_iv_fresh(s);
    rm_pend(s, at, RM_LI, RISCV_OP_INVALID, c, RM_NONE, RM_NONE, weight);
    rm_pend(s, at, RM_OP, RISCV_OP_MUL, t, reg, c, 0);
  }
  return t;
}

static int rm_pend_plus(RmIvs *s, int at, int a, int b) {
  int sum;
  if (a == RM_NONE || b == RM_NONE) {
    return a == RM_NONE ? b : a;
  }
  sum = rm_iv_fresh(s);
  rm_pend(s, at, RM_OP, RISCV_OP_ADD, sum, a, b, 0);
  return sum;
}

static void rm_pend_sum(RmIvs *s, int at, int rd, int value, int64_t offset) {
  offset = rm_iv_word(s, offset);
  if (value == RM_NONE) {
    rm_pend(s, at, RM_LI, RISCV_OP_INVALID, rd, RM_NONE, RM_NONE, offset);
  } else if (offset == 0) {
    rm_pend(s, at, RM_MV, RISCV_OP_INVALID, rd, value, RM_NONE, 0);
  } else if (rm_fits12(offset)) {
    rm_pend(s, at, RM_OP, RISCV_OP_ADDI, rd, value, RM_NONE, offset);
  } else {
    int c = rm_iv_fresh(s);
    rm_pend(s, at, RM_LI, RISCV_OP_INVALID, c, RM_NONE, RM_NONE, offset);
    rm_pend(s, at, RM_OP, RISCV_OP_ADD, rd, value, c, 0);
  }
}

static void rm_class_start(RmIvs *s, RmIvClass *c, int at) {
  const RmAffine *f = &c->form;
  int value = RM_NONE;
  int64_t offset = f->offset;
  int k;
  c->reg = rm_iv_fresh(s);
  for (k = 0; k < 2; k++) {
    if (f->base[k] != RM_NONE) {
      value = rm_pend_plus(s, at, value,
                           rm_pend_weighted(s, at, f->base[k], f->weight[k]));
    }
  }
  if (f->sreg != RM_NONE) {
    int64_t times = rm_wrap_mul(f->scale, s->init_known ? s->init : 1);
    int factor = f->sreg;
    if (!s->init_known) {
      factor = rm_iv_fresh(s);
      rm_pend(s, at, RM_OP, RISCV_OP_MUL, factor, s->iv, f->sreg, 0);
    }
    if (times != 0) {
      value =
          rm_pend_plus(s, at, value, rm_pend_weighted(s, at, factor, times));
    }
  } else if (s->init_known) {
    offset = rm_wrap_add(offset, rm_wrap_mul(f->scale, s->init));
  } else {
    value = rm_pend_plus(s, at, value,
                         rm_pend_weighted(s, at, s->iv, f->scale));
  }
  rm_pend_sum(s, at, c->reg, value, offset);
}

static int rm_class_wide(const RmIvs *s, const RmIvClass *c) {
  return c->form.sreg != RM_NONE ||
         !rm_fits12(rm_iv_word(s, rm_wrap_mul(c->form.scale, s->step)));
}

static void rm_class_step(RmIvs *s, RmIvClass *c, int pre) {
  int64_t step = rm_wrap_mul(c->form.scale, s->step);
  if (c->form.sreg == RM_NONE && rm_fits12(rm_iv_word(s, step))) {
    rm_pend(s, s->inc_at + 1, RM_OP, RISCV_OP_ADDI, c->reg, c->reg, RM_NONE,
            step);
    return;
  }
  if (c->form.sreg == RM_NONE) {
    int k = rm_iv_fresh(s);
    rm_pend(s, pre, RM_LI, RISCV_OP_INVALID, k, RM_NONE, RM_NONE, step);
    rm_pend(s, s->inc_at + 1, RM_OP, RISCV_OP_ADD, c->reg, c->reg, k, 0);
    return;
  }
  rm_pend(s, s->inc_at + 1, RM_OP, RISCV_OP_ADD, c->reg, c->reg,
          rm_pend_weighted(s, pre, c->form.sreg, step), 0);
}

static void rm_reduce_roots(RmIvs *s, const unsigned char *root) {
  int i;
  for (i = 0; i < s->m->count; i++) {
    RmInst *in = &s->m->code[i];
    RmAffine *f;
    RmIvClass *c;
    int64_t delta;
    if (!rm_in_loop_at(s, i) || !rm_defines_form(s, in, i) ||
        !root[in->rd - RM_VREG0]) {
      continue;
    }
    f = &s->form[in->rd - RM_VREG0];
    c = rm_class_of(s, f, 0);
    if (!c || c->reg == RM_NONE) {
      continue;
    }
    delta = rm_wrap_add(f->offset, -c->form.offset);
    if (rm_after_step(s, i) && f->sreg != RM_NONE) {
      continue;
    }
    if (rm_after_step(s, i)) {
      delta = rm_wrap_add(delta, -rm_wrap_mul(f->scale, s->step));
    }
    delta = rm_iv_word(s, delta);
    if (!rm_fits12(delta)) {
      continue;
    }
    if (delta == 0) {
      rm_fill(in, RM_MV, RISCV_OP_INVALID, in->rd, c->reg, RM_NONE, 0,
              RM_NONE);
    } else {
      rm_fill(in, RM_OP, RISCV_OP_ADDI, in->rd, c->reg, RM_NONE, delta,
              RM_NONE);
    }
  }
}

static int rm_compare_pending(const void *a, const void *b) {
  const RmPending *x = a;
  const RmPending *y = b;
  if (x->at != y->at) {
    return x->at < y->at ? -1 : 1;
  }
  return x->order < y->order ? -1 : x->order > y->order;
}

static int rm_apply_pending(RmIvs *s) {
  RmFunc *m = s->m;
  RmInst *out = malloc(((size_t)m->count + (size_t)s->npending + 1) *
                       sizeof(*out));
  int n = 0;
  int i;
  int k = 0;
  if (!out) {
    return 0;
  }
  qsort(s->pending, (size_t)s->npending, sizeof(s->pending[0]),
        rm_compare_pending);
  for (i = 0; i <= m->count; i++) {
    while (k < s->npending && s->pending[k].at == i) {
      out[n++] = s->pending[k++].inst;
    }
    if (i < m->count) {
      out[n++] = m->code[i];
    }
  }
  free(m->code);
  m->code = out;
  m->cap = m->count + s->npending + 1;
  m->count = n;
  return 1;
}

static void rm_ivs_free(RmIvs *s) {
  rm_cfg_free(&s->g);
  rm_defs_free(&s->d);
  free(s->inside);
  free(s->form);
  free(s->signs);
  free(s->zeros);
  free(s->outer_state);
  free(s->outer_lo);
  free(s->outer_hi);
}

static void rm_ivs_span(RmIvs *s) {
  int k;
  s->first_at = s->m->count;
  s->last_at = -1;
  for (k = rm_cfg_next_block(&s->g, s->loop, -1); k >= 0;
       k = rm_cfg_next_block(&s->g, s->loop, k)) {
    if (s->g.b.first[k] < s->first_at) {
      s->first_at = s->g.b.first[k];
    }
    if (s->g.b.last[k] > s->last_at) {
      s->last_at = s->g.b.last[k];
    }
  }
}

static void rm_ivs_count_inside(RmIvs *s) {
  int i;
  for (i = s->first_at; i <= s->last_at; i++) {
    int regs[40];
    int n = rm_in_loop_at(s, i) ? rm_defs(&s->m->code[i], regs) : 0;
    int k;
    for (k = 0; k < n; k++) {
      if (rm_is_vreg(regs[k])) {
        s->inside[regs[k] - RM_VREG0]++;
      }
    }
  }
}

static int rm_ivs_open(RmIvs *s, RmFunc *m) {
  size_t n = (size_t)(m->nvreg - RM_VREG0) + 1;
  size_t k;
  memset(s, 0, sizeof(*s));
  s->m = m;
  if (!rm_defs_build(m, &s->d)) {
    return 0;
  }
  if (!rm_cfg_build(m, &s->g)) {
    rm_defs_free(&s->d);
    return 0;
  }
  s->inside = calloc(n, sizeof(int));
  s->form = malloc(n * sizeof(RmAffine));
  s->signs = malloc(n);
  s->zeros = malloc(n);
  s->outer_state = calloc(n, 1);
  s->outer_lo = malloc(n * sizeof(int64_t));
  s->outer_hi = malloc(n * sizeof(int64_t));
  if (!s->inside || !s->form || !s->signs || !s->zeros || !s->outer_state ||
      !s->outer_lo || !s->outer_hi) {
    rm_ivs_free(s);
    return 0;
  }
  for (k = 0; k < n; k++) {
    s->form[k] = rm_no_form();
  }
  return 1;
}

static void rm_ivs_forget_forms(RmIvs *s) {
  int i;
  for (i = s->first_at; i <= s->last_at; i++) {
    if (rm_is_vreg(s->m->code[i].rd)) {
      s->form[s->m->code[i].rd - RM_VREG0] = rm_no_form();
    }
  }
  s->nclass = 0;
  s->npending = 0;
}

static int rm_ivs_enter(RmIvs *s, int rank) {
  size_t n = (size_t)(s->m->nvreg - RM_VREG0) + 1;
  rm_ivs_forget_forms(s);
  s->loop = rm_cfg_loop_by_rank(&s->g, s->g.nloops - 1 - rank);
  if (s->loop < 0) {
    return -1;
  }
  if (s->g.loop_pre[s->loop] < 0) {
    return 0;
  }
  rm_ivs_span(s);
  memset(s->inside, 0, n * sizeof(int));
  memset(s->outer_state, 0, n);
  s->outer_done = 0;
  rm_ivs_count_inside(s);
  return 1;
}

static int rm_ivs_init(RmIvs *s, RmFunc *m, int rank) {
  if (!rm_ivs_open(s, m)) {
    return 0;
  }
  if (rm_ivs_enter(s, rank) <= 0) {
    rm_ivs_free(s);
    return 0;
  }
  return 1;
}

static int rm_iv_measure(RmIvs *s, RmIvs *facts) {
  if (!rm_find_step(s)) {
    return 0;
  }
  if (s->word && !facts->known) {
    facts->known = rm_known_bits(s->m, &s->d, s->zeros, s->signs);
  }
  s->known = facts->known;
  rm_find_init(s);
  rm_find_bound(s);
  return !rm_step_wraps(s);
}

static void rm_outer_loop_ranges(RmIvs *s, int loop) {
  size_t n = (size_t)(s->m->nvreg - RM_VREG0) + 1;
  RmIvs *t = malloc(sizeof(*t));
  int reg;
  if (!t) {
    return;
  }
  *t = *s;
  t->loop = loop;
  t->inside = calloc(n, sizeof(int));
  for (reg = RM_VREG0; t->inside && reg < s->m->nvreg; reg++) {
    int r = reg - RM_VREG0;
    if (reg == RM_VREG0) {
      rm_ivs_span(t);
      rm_ivs_count_inside(t);
    }
    if (t->inside[r] != 1 || s->inside[r] != 0 || s->outer_state[r]) {
      continue;
    }
    t->iv = reg;
    if (rm_iv_measure(t, s) && t->ranged) {
      s->outer_state[r] = 1;
      s->outer_lo[r] = t->lo;
      s->outer_hi[r] = t->hi;
    }
  }
  free(t->inside);
  free(t);
}

static void rm_outer_ranges(RmIvs *s) {
  int loop;
  if (s->outer_done || s->m->xlen != 64) {
    return;
  }
  s->outer_done = 1;
  for (loop = s->g.loop_parent[s->loop]; loop >= 0;
       loop = s->g.loop_parent[loop]) {
    if (s->g.loop_pre[loop] >= 0) {
      rm_outer_loop_ranges(s, loop);
    }
  }
}

static int rm_ivs_prepare(RmIvs *s, int iv) {
  s->iv = iv;
  if (!rm_iv_measure(s, s)) {
    return 0;
  }
  if (s->ranged) {
    rm_outer_ranges(s);
  }
  rm_derive_forms(s);
  return 1;
}

typedef struct {
  int iv;
  int64_t scale;
  int64_t offset;
  int based;
  int reg;
} RmTracker;

static int rm_reduce_iv(RmFunc *m, int rank, int iv, RmTracker *tracker) {
  RmIvs *s = malloc(sizeof(*s));
  unsigned char *root;
  int pre;
  int k;
  int done = 0;
  int started = 0;
  memset(tracker, 0, sizeof(*tracker));
  tracker->reg = RM_NONE;
  if (!s) {
    return 0;
  }
  if (!rm_ivs_init(s, m, rank)) {
    free(s);
    return 0;
  }
  root = calloc((size_t)(m->nvreg - RM_VREG0) + 1, 1);
  if (root && rm_ivs_prepare(s, iv)) {
    rm_find_roots(s, root);
    pre = rm_cfg_insert_point(m, &s->g, s->g.loop_pre[s->loop]);
    for (k = 0; k < s->nclass; k++) {
      RmIvClass *c = &s->classes[k];
      if (rm_class_wide(s, c) &&
          (rm_pass_skipped("wide") ||
           (c->form.sreg != RM_NONE &&
            !rm_small(rm_wrap_mul(c->form.scale, s->step))))) {
        continue;
      }
      rm_class_start(s, c, pre);
      rm_class_step(s, c, pre);
      started = 1;
      if (rm_class_wide(s, c)) {
        continue;
      }
      if (tracker->reg == RM_NONE || c->form.base[0] != RM_NONE) {
        tracker->iv = iv;
        tracker->scale = c->form.scale;
        tracker->offset = c->form.offset;
        tracker->based = c->form.base[0] != RM_NONE;
        tracker->reg = c->reg;
      }
    }
    if (!s->failed && started) {
      rm_reduce_roots(s, root);
      done = rm_apply_pending(s);
    }
  }
  free(root);
  rm_ivs_free(s);
  free(s);
  return done;
}

typedef struct {
  int test_at;
  int limit;
  int iv_first;
  int64_t seen;
} RmExitTest;

static int rm_live_after_loop(const RmIvs *s) {
  RmLive live;
  int alive = 0;
  int k;
  int j;
  if (!rm_live_build(s->m, &s->g.b, &live)) {
    return 1;
  }
  for (k = 0; k < s->g.b.count; k++) {
    for (j = 0; j < 2 && rm_cfg_in_loop(&s->g, s->loop, k); j++) {
      int t = s->g.b.succ[k][j];
      if (t >= 0 && !rm_cfg_in_loop(&s->g, s->loop, t)) {
        alive |= rm_bit(live.in + (size_t)t * live.words, rm_node(s->iv));
      }
    }
  }
  rm_live_free(&live);
  return alive;
}

static int rm_only_use_is_test(const RmIvs *s, RmExitTest *t) {
  const RmInst *add = &s->m->code[s->add_at];
  int temp = s->add_at == s->inc_at ? RM_NONE : add->rd;
  int i;
  t->test_at = -1;
  for (i = 0; i < s->m->count; i++) {
    const RmInst *in = &s->m->code[i];
    int regs[40];
    int n = (in->flags & RM_F_DEAD) ? 0 : rm_uses(in, regs);
    int k;
    int reads = 0;
    for (k = 0; k < n; k++) {
      reads |= (regs[k] == s->iv && rm_in_loop_at(s, i)) ||
               (temp != RM_NONE && regs[k] == temp);
    }
    if (!reads || i == s->add_at || i == s->inc_at) {
      continue;
    }
    if (t->test_at >= 0 || in->kind != RM_BRANCH || !rm_in_loop_at(s, i) ||
        (in->rs1 != s->iv && in->rs2 != s->iv) || in->rs1 == in->rs2) {
      return 0;
    }
    t->test_at = i;
    t->iv_first = in->rs1 == s->iv;
    t->limit = t->iv_first ? in->rs2 : in->rs1;
  }
  return t->test_at >= 0 && !rm_live_after_loop(s);
}

static int rm_leaves_at_limit(const RmIvs *s, const RmExitTest *t) {
  const RmInst *in = &s->m->code[t->test_at];
  int block = s->g.b.block_of[t->test_at];
  int reached = in->op == RISCV_OP_BLT ? s->g.b.succ[block][1]
                                       : s->g.b.label_block[in->obj];
  return reached >= 0 && !rm_cfg_in_loop(&s->g, s->loop, reached);
}

static int rm_test_becomes_equality(const RmIvs *s, const RmExitTest *t,
                                    int64_t limit, RiscvOp *op) {
  const RmInst *in = &s->m->code[t->test_at];
  int64_t first = s->init + (rm_after_step(s, t->test_at) ? s->step : 0);
  int64_t span = s->step > 0 ? limit - first : first - limit;
  int64_t stride = s->step > 0 ? s->step : -s->step;
  if (in->op != RISCV_OP_BLT && in->op != RISCV_OP_BGE) {
    return 0;
  }
  if (!rm_small(limit) || !rm_small(first) || !rm_small(s->step) ||
      span < 0 || span % stride) {
    return 0;
  }
  if ((s->step > 0) != t->iv_first || !rm_runs_each_time(s, t->test_at) ||
      !rm_leaves_at_limit(s, t)) {
    return 0;
  }
  *op = in->op == RISCV_OP_BLT ? RISCV_OP_BNE : RISCV_OP_BEQ;
  return 1;
}

static int rm_self_step(const RmInst *in) {
  return in->kind == RM_OP && in->op == RISCV_OP_ADDI && in->rd == in->rs1;
}

static int rm_tracks(const RmIvs *s, const RmTracker *tracker) {
  int i;
  if (!rm_small(tracker->scale) || !rm_is_vreg(tracker->reg) ||
      s->inside[tracker->reg - RM_VREG0] != 1 ||
      s->d.defs[tracker->reg - RM_VREG0] != 2) {
    return 0;
  }
  for (i = s->inc_at + 1; i < s->m->count; i++) {
    const RmInst *in = &s->m->code[i];
    if (!rm_self_step(in)) {
      return 0;
    }
    if (in->rd == tracker->reg) {
      return in->imm == rm_iv_word(s, rm_wrap_mul(tracker->scale, s->step));
    }
  }
  return 0;
}

static int rm_span_fits(const RmIvs *s, int64_t scale, int64_t span) {
  int64_t reach = s->m->xlen == 32 ? ((int64_t)1 << 31) : ((int64_t)1 << 60);
  int64_t a = scale < 0 ? -scale : scale;
  int64_t b = span < 0 ? -span : span;
  return rm_small(scale) && rm_small(span) && (a == 0 || b < reach / a);
}

static int rm_register_limit(const RmIvs *s, const RmExitTest *t,
                             const RmTracker *tracker, int64_t *first,
                             RiscvOp *op) {
  const RmInst *in = &s->m->code[t->test_at];
  int64_t reach = s->m->xlen == 32 ? ((int64_t)1 << 32) : ((int64_t)1 << 60);
  int64_t scale = tracker->scale < 0 ? -tracker->scale : tracker->scale;
  *first = s->init + (rm_after_step(s, t->test_at) ? s->step : 0);
  if (rm_pass_skipped("limits") || s->step != 1 || !t->iv_first ||
      !rm_iv_invariant(s, t->limit) || !rm_small(*first) ||
      !rm_fits12(*first) || !rm_fits12(-*first) || scale == 0 ||
      !rm_small(scale) || RM_WORD_MAX - *first >= reach / scale ||
      (in->op != RISCV_OP_BLT && in->op != RISCV_OP_BGE) ||
      !rm_runs_each_time(s, t->test_at) || !rm_leaves_at_limit(s, t)) {
    return 0;
  }
  *op = in->op == RISCV_OP_BLT ? RISCV_OP_BNE : RISCV_OP_BEQ;
  return 1;
}

static void rm_clamped_end(RmIvs *s, int pre, int end, const RmTracker *tracker,
                           int limit, int64_t first) {
  int below = rm_iv_fresh(s);
  int mask = rm_iv_fresh(s);
  int span = rm_iv_fresh(s);
  int count = rm_iv_fresh(s);
  int sum;
  rm_pend(s, pre, RM_OP, RISCV_OP_SLTI, below, limit, RM_NONE, first);
  rm_pend(s, pre, RM_OP, RISCV_OP_ADDI, mask, below, RM_NONE, -1);
  rm_pend(s, pre, RM_OP, RISCV_OP_ADDI, span, limit, RM_NONE, -first);
  rm_pend(s, pre, RM_OP, RISCV_OP_AND, count, span, mask, 0);
  sum = rm_pend_plus(s, pre, tracker->reg,
                     rm_pend_weighted(s, pre, count, tracker->scale));
  rm_pend_sum(s, pre, end, sum, rm_wrap_mul(tracker->scale, first - s->init));
}

static int rm_guard_entry(const RmFunc *m, const RmIvs *s,
                          const RmExitTest *t) {
  int pre = s->g.loop_pre[s->loop];
  int last = s->g.b.last[pre];
  int block = s->g.b.block_of[t->test_at];
  const RmInst *test = &m->code[t->test_at];
  const RmInst *in = &m->code[last];
  int i;
  if (in->kind != RM_JUMP || last + 1 >= m->count || test->op != RISCV_OP_BLT ||
      !t->iv_first || s->g.b.label_block[in->obj] != block ||
      m->code[last + 1].kind != RM_LABEL ||
      m->code[last + 1].obj != test->obj) {
    return -1;
  }
  for (i = s->g.b.first[block]; i < t->test_at; i++) {
    if (m->code[i].kind != RM_LABEL) {
      return -1;
    }
  }
  return last;
}

static void rm_guarded_end(RmIvs *s, int pre, int end, const RmTracker *tracker,
                           int limit) {
  int span = limit;
  if (s->init != 0) {
    span = rm_iv_fresh(s);
    rm_pend(s, pre, RM_OP, RISCV_OP_ADDI, span, limit, RM_NONE, -s->init);
  }
  rm_pend_sum(s, pre, end,
              rm_pend_plus(s, pre, tracker->reg,
                           rm_pend_weighted(s, pre, span, tracker->scale)),
              0);
}

static void rm_guard_loop(RmFunc *m, RmIvs *s, const RmExitTest *t, int jump) {
  RmInst *entry = &m->code[jump];
  int exit_label;
  if (t->test_at + 1 < m->count && m->code[t->test_at + 1].kind == RM_LABEL) {
    exit_label = m->code[t->test_at + 1].obj;
  } else {
    exit_label = rm_label(m);
    rm_pend(s, t->test_at + 1, RM_LABEL, RISCV_OP_INVALID, RM_NONE, RM_NONE,
            RM_NONE, 0);
    s->pending[s->npending - 1].inst.obj = exit_label;
  }
  rm_fill(entry, RM_BRANCH, RISCV_OP_BGE, RM_NONE, s->iv, t->limit, 0,
          exit_label);
}

static int rm_replace_register_test(RmFunc *m, RmIvs *s,
                                    const RmTracker *tracker,
                                    const RmExitTest *t) {
  RmInst *test = &m->code[t->test_at];
  RiscvOp op = RISCV_OP_INVALID;
  int64_t first = 0;
  int end;
  int pre;
  int jump;
  if (!rm_register_limit(s, t, tracker, &first, &op)) {
    return 0;
  }
  end = rm_iv_fresh(s);
  pre = rm_cfg_insert_point(m, &s->g, s->g.loop_pre[s->loop]);
  jump = first == s->init ? rm_guard_entry(m, s, t) : -1;
  if (jump >= 0) {
    rm_guarded_end(s, pre, end, tracker, t->limit);
    rm_guard_loop(m, s, t, jump);
  } else {
    rm_clamped_end(s, pre, end, tracker, t->limit, first);
  }
  rm_profile_retest(test, op);
  test->rs1 = tracker->reg;
  test->rs2 = end;
  m->code[s->add_at].flags |= RM_F_DEAD;
  m->code[s->inc_at].flags |= RM_F_DEAD;
  return !s->failed && rm_apply_pending(s);
}

#define RM_SIDE_TESTS 4

typedef struct {
  int at[RM_SIDE_TESTS];
  int64_t value[RM_SIDE_TESTS];
  int count;
} RmTests;

static int rm_test_use(const RmIvs *s, const RmInst *in, RmTests *t) {
  int other = in->rs1 == s->iv ? in->rs2 : in->rs1;
  int64_t value = 0;
  if (in->kind != RM_BRANCH || in->rs1 == in->rs2 ||
      t->count == RM_SIDE_TESTS || !rm_iv_constant(s, other, &value) ||
      !rm_small(value)) {
    return 0;
  }
  t->at[t->count] = (int)(in - s->m->code);
  t->value[t->count++] = value;
  return 1;
}

static int rm_uses_are_tests(const RmIvs *s, RmTests *t) {
  int i;
  t->count = 0;
  for (i = 0; i < s->m->count; i++) {
    const RmInst *in = &s->m->code[i];
    int regs[40];
    int n = (in->flags & RM_F_DEAD) ? 0 : rm_uses(in, regs);
    int k;
    int reads = 0;
    for (k = 0; k < n; k++) {
      reads |= regs[k] == s->iv && rm_in_loop_at(s, i);
      if (regs[k] == s->m->code[s->add_at].rd && s->add_at != s->inc_at &&
          i != s->inc_at) {
        return 0;
      }
    }
    if (reads && i != s->add_at && i != s->inc_at && !rm_test_use(s, in, t)) {
      return 0;
    }
  }
  return t->count > 0 && !rm_live_after_loop(s);
}

static int rm_tests_order(const RmIvs *s, const RmTracker *tracker,
                          const RmTests *t) {
  int64_t lo = tracker->scale * s->lo + tracker->offset;
  int64_t hi = tracker->scale * s->hi + tracker->offset;
  int k;
  if (rm_pass_skipped("sides") || tracker->based || tracker->scale <= 0 ||
      !s->ranged || !rm_small(tracker->scale) || !rm_small(tracker->offset) ||
      !rm_small(lo) || !rm_small(hi)) {
    return 0;
  }
  for (k = 0; k < t->count; k++) {
    const RmInst *in = &s->m->code[t->at[k]];
    int64_t mapped = tracker->scale * t->value[k] + tracker->offset;
    int unsigned_test = in->op == RISCV_OP_BLTU || in->op == RISCV_OP_BGEU;
    if (!rm_small(mapped) ||
        (unsigned_test && (lo < 0 || mapped < 0 || s->lo < 0 ||
                           t->value[k] < 0))) {
      return 0;
    }
  }
  return 1;
}

static int rm_replace_tests(RmFunc *m, RmIvs *s, const RmTracker *tracker) {
  RmTests t;
  int pre;
  int k;
  if (!rm_uses_are_tests(s, &t) || !rm_tests_order(s, tracker, &t)) {
    return 0;
  }
  pre = rm_cfg_insert_point(m, &s->g, s->g.loop_pre[s->loop]);
  for (k = 0; k < t.count; k++) {
    RmInst *test = &m->code[t.at[k]];
    int bound = rm_iv_fresh(s);
    int iv_first = test->rs1 == s->iv;
    rm_pend(s, pre, RM_LI, RISCV_OP_INVALID, bound, RM_NONE, RM_NONE,
            tracker->scale * t.value[k] + tracker->offset);
    test->rs1 = iv_first ? tracker->reg : bound;
    test->rs2 = iv_first ? bound : tracker->reg;
  }
  m->code[s->add_at].flags |= RM_F_DEAD;
  m->code[s->inc_at].flags |= RM_F_DEAD;
  return !s->failed && rm_apply_pending(s);
}

static int rm_replace_test(RmFunc *m, int rank, const RmTracker *tracker) {
  RmIvs *s = malloc(sizeof(*s));
  RmExitTest t;
  RiscvOp op = RISCV_OP_INVALID;
  int64_t limit = 0;
  int done = 0;
  if (!s) {
    return 0;
  }
  if (!rm_ivs_init(s, m, rank)) {
    free(s);
    return 0;
  }
  if (rm_ivs_prepare(s, tracker->iv) && s->init_known &&
      rm_tracks(s, tracker) && rm_only_use_is_test(s, &t) &&
      !rm_iv_constant(s, t.limit, &limit)) {
    done = rm_replace_register_test(m, s, tracker, &t) ? 2 : 0;
  } else if (rm_ivs_prepare(s, tracker->iv) && s->init_known &&
      rm_tracks(s, tracker) && rm_only_use_is_test(s, &t) &&
      rm_iv_constant(s, t.limit, &limit) &&
      rm_span_fits(s, tracker->scale, limit - s->init) &&
      rm_test_becomes_equality(s, &t, limit, &op)) {
    RmInst *test = &m->code[t.test_at];
    int end = rm_iv_fresh(s);
    int pre = rm_cfg_insert_point(m, &s->g, s->g.loop_pre[s->loop]);
    rm_pend_sum(s, pre, end, tracker->reg,
                rm_wrap_mul(tracker->scale, limit - s->init));
    rm_profile_retest(test, op);
    test->rs1 = tracker->reg;
    test->rs2 = end;
    m->code[s->add_at].flags |= RM_F_DEAD;
    m->code[s->inc_at].flags |= RM_F_DEAD;
    done = !s->failed && rm_apply_pending(s);
  } else if (rm_ivs_prepare(s, tracker->iv) && s->init_known &&
             rm_tracks(s, tracker)) {
    done = rm_replace_tests(m, s, tracker);
  }
  rm_ivs_free(s);
  free(s);
  if (done) {
    rm_compact(m);
  }
  return done;
}

#define RM_CYCLE_UNIT ((int64_t)1 << 20)
#define RM_TRIP_SCALE ((int64_t)1 << 16)
#define RM_TRIP_CAP 4096
#define RM_FLOW_LIMIT ((int64_t)1 << 40)
#define RM_RETURN_TAKEN 28

static MTLC_THREAD_LOCAL int g_rm_classic_estimate = 0;
static MTLC_THREAD_LOCAL int g_rm_free_copies = 0;
static MTLC_THREAD_LOCAL int g_rm_force_classic = 0;

void rm_classic_estimate(int on) { g_rm_force_classic = on; }

static int64_t rm_inst_weight(const RmInst *in) {
  RiscvFormat f;
  int64_t base = 2 * rm_core_cost(RISCV_COST_BASE);
  switch (in->kind) {
  case RM_LABEL:
  case RM_ENTRY:
    return 0;
  case RM_MV:
    return g_rm_free_copies && rm_is_vreg(in->rd) && rm_is_vreg(in->rs1)
               ? 0
               : rm_core_cost(RISCV_COST_BASE);
  case RM_JUMP:
  case RM_CALL:
    return base + 2 * rm_core_cost(RISCV_COST_JUMP);
  case RM_BRANCH:
    return base + rm_core_cost(RISCV_COST_BRANCH_TAKEN) +
           rm_core_cost(RISCV_COST_BRANCH_MISS);
  case RM_LOAD_SYM:
    return base + 2 * rm_core_cost(RISCV_COST_LOAD);
  case RM_OP:
    f = riscv_op_info((RiscvOp)in->op)->format;
    if (f == RISCV_FMT_LOAD) {
      return base + 2 * rm_core_cost(RISCV_COST_LOAD);
    }
    if (in->op == RISCV_OP_MUL || in->op == RISCV_OP_MULW) {
      return base + 2 * rm_core_cost(RISCV_COST_MUL);
    }
    if (in->op > RISCV_OP_MUL && in->op <= RISCV_OP_MULHU) {
      return base + 2 * rm_core_cost(RISCV_COST_MULH);
    }
    if (in->op >= RISCV_OP_DIV && in->op <= RISCV_OP_REMUW) {
      return base + 2 * rm_core_cost(RISCV_COST_DIV64);
    }
    return base;
  default:
    return base;
  }
}

static int rm_is_head(const RmFunc *m, const RmCfg *g, int block) {
  int p;
  for (p = g->pred_start[block]; p < g->pred_start[block + 1]; p++) {
    int pred = g->pred_list[p];
    if (rm_cfg_dominates(g, block, pred) &&
        (!g_rm_classic_estimate ||
         !(m->code[g->b.last[pred]].flags & RM_F_COPIED_TEST))) {
      return 1;
    }
  }
  return 0;
}

static int rm_leaves_loop(const RmFunc *m, const RmCfg *g, int from,
                          int to) {
  int loop = g->block_loop[from];
  while (loop >= 0 && !rm_is_head(m, g, g->loop_head[loop])) {
    loop = g->loop_parent[loop];
  }
  return loop >= 0 && !rm_cfg_in_loop(g, loop, to);
}

static int rm_equality_chain(const RmFunc *m, const RmCfg *g, int from) {
  const RmInst *first = &m->code[g->b.last[from]];
  int length = 1;
  int block = from;
  if (first->kind != RM_BRANCH || first->op != RISCV_OP_BEQ) {
    return 1;
  }
  while (length < 64) {
    int next = g->b.succ[block][1];
    const RmInst *test = next >= 0 ? &m->code[g->b.last[next]] : NULL;
    if (!test || test->kind != RM_BRANCH || test->op != RISCV_OP_BEQ ||
        test->rs1 != first->rs1 || g->b.last[next] - g->b.first[next] > 2) {
      break;
    }
    block = next;
    length++;
  }
  return length;
}

static int rm_single_bit(int64_t mask) {
  return mask > 0 && (mask & (mask - 1)) == 0;
}

static int rm_bit_test(const RmFunc *m, const RmCfg *g, int from) {
  int at = g->b.last[from];
  const RmInst *test = &m->code[at];
  int reg = test->rs2 == RISCV_ZERO ? test->rs1
            : test->rs1 == RISCV_ZERO ? test->rs2
                                      : RM_NONE;
  int i;
  if (g_rm_classic_estimate || reg == RM_NONE) {
    return 0;
  }
  for (i = at - 1; i >= g->b.first[from]; i--) {
    const RmInst *in = &m->code[i];
    if (in->kind == RM_OP && in->rd == reg) {
      return (in->op == RISCV_OP_ANDI && rm_single_bit(in->imm)) ||
             in->op == RISCV_OP_BEXTI;
    }
    if (in->kind != RM_OP && in->kind != RM_LABEL && in->rd == reg) {
      return 0;
    }
  }
  return 0;
}

static int rm_reaches_return(const RmFunc *m, const RmCfg *g, int block) {
  int steps;
  for (steps = 0; steps < 4 && block >= 0; steps++) {
    int i;
    for (i = g->b.first[block]; i <= g->b.last[block]; i++) {
      if (m->code[i].kind == RM_RET) {
        return 1;
      }
    }
    if (g->b.succ[block][1] >= 0) {
      return 0;
    }
    block = g->b.succ[block][0];
  }
  return 0;
}

static int64_t rm_toward_return(int64_t freq, int64_t share) {
  double toward = (double)share * RM_RETURN_TAKEN;
  double away = (double)(freq - share) * (100 - RM_RETURN_TAKEN);
  return toward + away > 0
             ? (int64_t)((double)freq * toward / (toward + away))
             : share;
}

static int rm_table_padding(const RmFunc *m, const RmCfg *g,
                            const RmInst *entry) {
  int block = g->b.label_block[entry->obj];
  const RmInst *ends = block >= 0 ? &m->code[g->b.last[block]] : NULL;
  return !ends || ((ends->flags & RM_F_TABLE) && ends->rs1 == RM_NONE);
}

static int64_t rm_table_share(const RmFunc *m, const RmCfg *g,
                              const int64_t *freq, int from, int to) {
  int at = g->b.last[from];
  const RmInst *test = &m->code[at];
  int taken = g->b.label_block[test->obj] == to;
  int64_t share;
  int left = 0;
  int i;
  if (test->rs1 != RM_NONE) {
    return taken ? 0 : freq[from];
  }
  if (rm_table_padding(m, g, test)) {
    return taken ? 0 : freq[from];
  }
  for (i = at; i < m->count && m->code[i].kind == RM_BRANCH &&
              (m->code[i].flags & RM_F_TABLE) && m->code[i].rs1 == RM_NONE;
       i++) {
    left += !rm_table_padding(m, g, &m->code[i]);
  }
  share = freq[from] / left;
  if (rm_reaches_return(m, g, g->b.label_block[test->obj])) {
    share = rm_toward_return(freq[from], share);
  }
  return taken ? share : freq[from] - share;
}

static int64_t rm_edge_share(const RmFunc *m, const RmCfg *g,
                             const int64_t *freq, int from, int to) {
  int a = g->b.succ[from][0];
  int b = g->b.succ[from][1];
  int other = a == to ? b : a;
  int64_t share;
  int leaves;
  int other_leaves;
  if (a < 0 || b < 0 || a == b) {
    return freq[from];
  }
  if (rm_profile_edge(g, &m->code[g->b.last[from]], to, freq[from], &share) ||
      (m->code[g->b.last[from]].kind == RM_BRANCH &&
       rm_split_hint(m, g->b.last[from],
                     g->b.label_block[m->code[g->b.last[from]].obj] == to,
                     freq[from], &share))) {
    return share;
  }
  if (!g_rm_classic_estimate && (m->code[g->b.last[from]].flags & RM_F_TABLE) &&
      m->code[g->b.last[from]].kind == RM_BRANCH) {
    return rm_table_share(m, g, freq, from, to);
  }
  leaves = rm_leaves_loop(m, g, from, to);
  other_leaves = rm_leaves_loop(m, g, from, other);
  if (leaves == other_leaves) {
    const RmInst *test = &m->code[g->b.last[from]];
    int64_t rare = freq[from] / (rm_equality_chain(m, g, from) + 3);
    int taken = test->kind == RM_BRANCH && g->b.label_block[test->obj] == to;
    if (test->flags & RM_F_UNLIKELY) {
      return taken ? 0 : freq[from];
    }
    if (rm_bit_test(m, g, from)) {
      return freq[from] / 2;
    }
    if (test->kind == RM_BRANCH && test->op == RISCV_OP_BEQ) {
      return taken ? rare : freq[from] - rare;
    }
    if (test->kind == RM_BRANCH && test->op == RISCV_OP_BNE) {
      return taken ? freq[from] - rare : rare;
    }
    return freq[from] / 2;
  }
  return leaves ? freq[from] / rm_loop_exit_share(m, g, from, to)
                : freq[from] -
                      freq[from] / rm_loop_exit_share(m, g, from, other);
}

static void rm_static_frequencies(const RmFunc *m, const RmCfg *g,
                                  int64_t *freq) {
  int k;
  for (k = 0; k < g->b.count; k++) {
    freq[k] = 0;
  }
  for (k = 0; k < g->reachable; k++) {
    int block = g->order[k];
    int64_t in = block == 0 ? 1024 : 0;
    int p;
    for (p = g->pred_start[block]; p < g->pred_start[block + 1]; p++) {
      int pred = g->pred_list[p];
      if (g->number[pred] >= 0 && !rm_cfg_dominates(g, block, pred)) {
        in += rm_edge_share(m, g, freq, pred, block);
      }
    }
    if (rm_is_head(m, g, block) && in < ((int64_t)1 << 40)) {
      in *= rm_loop_trips(m, g, block);
    }
    freq[block] = in;
  }
}

static int64_t rm_flow_in(const RmFunc *m, const RmCfg *g,
                          const int64_t *freq, int block, int loop) {
  int64_t in = 0;
  int p;
  for (p = g->pred_start[block]; p < g->pred_start[block + 1]; p++) {
    int pred = g->pred_list[p];
    if (g->number[pred] >= 0 && !rm_cfg_dominates(g, block, pred) &&
        (loop < 0 || rm_cfg_in_loop(g, loop, pred))) {
      in += rm_edge_share(m, g, freq, pred, block);
    }
  }
  return in;
}

static int64_t rm_back_flow(const RmFunc *m, const RmCfg *g,
                            const int64_t *freq, int head) {
  int64_t back = 0;
  int p;
  for (p = g->pred_start[head]; p < g->pred_start[head + 1]; p++) {
    int pred = g->pred_list[p];
    if (g->number[pred] >= 0 && rm_cfg_dominates(g, head, pred) &&
        1) {
      back += rm_edge_share(m, g, freq, pred, head);
    }
  }
  return back;
}

static int64_t rm_head_scaled(const RmCfg *g, const int64_t *trips, int block,
                              int64_t in) {
  int loop = g->block_loop[block];
  if (loop < 0 || g->loop_head[loop] != block || in >= RM_FLOW_LIMIT) {
    return in;
  }
  return in * trips[loop] / RM_TRIP_SCALE;
}

static void rm_cyclic_trips(const RmFunc *m, const RmCfg *g, int64_t *local,
                            int64_t *trips) {
  int rank;
  int k;
  for (rank = g->nloops - 1; rank >= 0; rank--) {
    int loop = g->loop_order[rank];
    int head = g->loop_head[loop];
    int64_t back;
    int64_t stay;
    int64_t leave;
    for (k = 0; k < g->reachable; k++) {
      int block = g->order[k];
      if (!rm_cfg_in_loop(g, loop, block)) {
        continue;
      }
      local[block] =
          block == head
              ? RM_CYCLE_UNIT
              : rm_head_scaled(g, trips, block,
                               rm_flow_in(m, g, local, block, loop));
    }
    back = rm_back_flow(m, g, local, head);
    if (rm_profile_cycle(m, g, loop, &stay, &leave)) {
      trips[loop] = stay / leave >= RM_TRIP_CAP
                        ? RM_TRIP_CAP * RM_TRIP_SCALE
                        : ((stay + leave) * RM_TRIP_SCALE + leave / 2) / leave;
      continue;
    }
    trips[loop] = back >= RM_CYCLE_UNIT - RM_CYCLE_UNIT / RM_TRIP_CAP
                      ? RM_TRIP_CAP * RM_TRIP_SCALE
                      : (RM_CYCLE_UNIT * RM_TRIP_SCALE +
                         (RM_CYCLE_UNIT - back) / 2) /
                            (RM_CYCLE_UNIT - back);
  }
}

int64_t rm_edge_frequency(const RmFunc *m, const RmCfg *g,
                          const int64_t *freq, int from, int to) {
  return rm_edge_share(m, g, freq, from, to);
}

static void rm_block_frequencies_of(const RmFunc *m, const RmCfg *g,
                                    int64_t *freq);

void rm_block_frequencies(const RmFunc *m, const RmCfg *g, int64_t *freq) {
  RmTripMemo t;
  rm_trips_begin(&t, m, g);
  rm_block_frequencies_of(m, g, freq);
  rm_trips_end(&t);
}

static void rm_block_frequencies_of(const RmFunc *m, const RmCfg *g,
                                    int64_t *freq) {
  int64_t *trips;
  int k;
  g_rm_classic_estimate = g_rm_force_classic || rm_pass_skipped("estimate");
  trips = g_rm_classic_estimate
              ? NULL
              : malloc(((size_t)g->nloops + 1) * sizeof(int64_t));
  if (!trips) {
    rm_static_frequencies(m, g, freq);
    return;
  }
  for (k = 0; k < g->b.count; k++) {
    freq[k] = 0;
  }
  rm_cyclic_trips(m, g, freq, trips);
  for (k = 0; k < g->b.count; k++) {
    freq[k] = 0;
  }
  for (k = 0; k < g->reachable; k++) {
    int block = g->order[k];
    int64_t in = block == 0 ? 1024 : rm_flow_in(m, g, freq, block, -1);
    freq[block] = rm_head_scaled(g, trips, block, in);
  }
  free(trips);
}

void rm_exact_frequencies(const RmFunc *m, const RmCfg *g, int64_t *freq) {
  rm_exact_trips(1);
  rm_block_frequencies(m, g, freq);
  rm_exact_trips(0);
}

int64_t rm_reentry_weight(const RmFunc *m, const char *name, uint32_t saved) {
  RmCfg g;
  int64_t *freq;
  int64_t entries = 0;
  int count = 0;
  int i;
  for (i = 0; i < 32; i++) {
    count += (int)((saved >> i) & 1u);
  }
  if (!name || count == 0 || rm_pass_skipped("reentry") ||
      !rm_cfg_build(m, &g)) {
    return 0;
  }
  freq = malloc(((size_t)g.b.count + 1) * sizeof(int64_t));
  if (freq) {
    rm_exact_frequencies(m, &g, freq);
    for (i = 0; i < m->count; i++) {
      const RmInst *in = &m->code[i];
      if (in->kind == RM_CALL && in->sym && strcmp(in->sym, name) == 0) {
        entries += freq[g.b.block_of[i]];
      }
    }
  }
  free(freq);
  rm_cfg_free(&g);
  return entries * count * 4;
}

static int64_t rm_pair_weight(const RmInst *in) {
  int64_t base = 2 * rm_core_cost(RISCV_COST_BASE);
  switch (in->kind) {
  case RM_SYM:
  case RM_FUNC:
  case RM_STR:
  case RM_TABLE:
  case RM_STORE_SYM:
    return 2 * base;
  case RM_LOAD_SYM:
    return 2 * base + 2 * rm_core_cost(RISCV_COST_LOAD);
  default:
    return rm_inst_weight(in);
  }
}

static int rm_next_reads(const RmFunc *m, int i, int reg) {
  int regs[40];
  int n;
  int k;
  if (reg == RM_NONE || i + 1 >= m->count) {
    return 0;
  }
  n = rm_uses(&m->code[i + 1], regs);
  for (k = 0; k < n; k++) {
    if (regs[k] == reg) {
      return 1;
    }
  }
  return 0;
}

static int64_t rm_branch_cost(const RmFunc *m, const RmCfg *g,
                              const int64_t *freq, int block,
                              const RmInst *in) {
  int target = g->b.label_block[in->obj];
  int64_t taken = rm_edge_frequency(m, g, freq, block, target);
  int64_t miss = target <= block ? freq[block] - taken : taken;
  return 2 * rm_core_cost(RISCV_COST_BASE) * freq[block] +
         2 * rm_core_cost(RISCV_COST_BRANCH_TAKEN) * taken +
         2 * rm_core_cost(RISCV_COST_BRANCH_MISS) * miss;
}

static int64_t rm_cost_at(const RmFunc *m, const RmCfg *g, const int64_t *freq,
                          int i) {
  const RmInst *in = &m->code[i];
  int block = g->b.block_of[i];
  int64_t taken;
  int64_t fell;
  if (g_rm_classic_estimate) {
    if (in->kind == RM_BRANCH && !(in->flags & RM_F_TABLE)) {
      return rm_branch_cost(m, g, freq, block, in);
    }
    return rm_inst_weight(in) * freq[block];
  }
  if (in->kind == RM_BRANCH && (in->flags & RM_F_TABLE)) {
    return in->rs1 == RM_NONE ? 0
                              : (2 * rm_core_cost(RISCV_COST_BASE) +
                                 2 * rm_core_cost(RISCV_COST_JUMP)) *
                                    freq[block];
  }
  if (in->kind == RM_BRANCH && (rm_profile_measured(in, &taken, &fell) ||
                                rm_core_cost(RISCV_COST_PREDICTOR))) {
    return rm_branch_cost(m, g, freq, block, in);
  }
  if (in->kind == RM_OP && rm_core_cost(RISCV_COST_LOAD_USE) &&
      riscv_op_info((RiscvOp)in->op)->format == RISCV_FMT_LOAD &&
      rm_next_reads(m, i, in->rd)) {
    return (rm_pair_weight(in) + 2 * rm_core_cost(RISCV_COST_LOAD_USE)) *
           freq[block];
  }
  return rm_pair_weight(in) * freq[block];
}

int64_t rm_flagged_weight(const RmFunc *m, unsigned int flag) {
  RmCfg g;
  RmTripMemo t;
  int64_t *freq;
  int64_t total = 0;
  int i;
  if (!rm_cfg_build(m, &g)) {
    return -1;
  }
  freq = malloc(((size_t)g.b.count + 1) * sizeof(int64_t));
  if (!freq) {
    rm_cfg_free(&g);
    return -1;
  }
  rm_trips_begin(&t, m, &g);
  rm_block_frequencies(m, &g, freq);
  for (i = 0; i < m->count; i++) {
    if (m->code[i].flags & flag) {
      total += rm_cost_at(m, &g, freq, i);
    }
  }
  rm_trips_end(&t);
  free(freq);
  rm_cfg_free(&g);
  return total;
}

int64_t rm_dynamic_weight(const RmFunc *m) {
  RmCfg g;
  RmTripMemo t;
  int64_t *freq;
  int64_t total = 0;
  int i;
  if (!rm_cfg_build(m, &g)) {
    return -1;
  }
  freq = malloc(((size_t)g.b.count + 1) * sizeof(int64_t));
  if (!freq) {
    rm_cfg_free(&g);
    return -1;
  }
  rm_trips_begin(&t, m, &g);
  rm_block_frequencies(m, &g, freq);
  for (i = 0; i < m->count; i++) {
    total += rm_cost_at(m, &g, freq, i);
  }
  rm_trips_end(&t);
  free(freq);
  rm_cfg_free(&g);
  return total;
}

static int rm_better(const RmFunc *trial, const RmFunc *m) {
  int64_t a = rm_dynamic_weight(trial);
  int64_t b = rm_dynamic_weight(m);
  if (a < 0 || b < 0) {
    return 0;
  }
  return a < b || (a == b && trial->count < m->count);
}

static int rm_plain_better(const RmFunc *trial, const RmFunc *m) {
  int better;
  rm_profile_pause(1);
  better = rm_better(trial, m);
  rm_profile_pause(0);
  return better;
}

static int rm_measured_no_slower(const RmFunc *trial, const RmFunc *m) {
  int64_t a;
  int64_t b;
  g_rm_free_copies = 1;
  a = rm_dynamic_weight(trial);
  b = rm_dynamic_weight(m);
  g_rm_free_copies = 0;
  return a >= 0 && b >= 0 && a <= b;
}

static int rm_iv_kept(const RmFunc *trial, const RmFunc *m) {
  if (rm_better(trial, m)) {
    return 1;
  }
  return rm_profile_active() && rm_plain_better(trial, m) &&
         rm_measured_no_slower(trial, m);
}

static int rm_trades_well(const RmFunc *trial, const RmFunc *m) {
  int64_t a = rm_dynamic_weight(trial);
  int64_t b = rm_dynamic_weight(m);
  return a >= 0 && b >= 0 &&
         rm_trade_cost(trial->count, a) < rm_trade_cost(m->count, b);
}

static int rm_try_iv(RmFunc *m, int rank, int iv) {
  RmFunc trial;
  RmTracker tracker;
  int kept = 0;
  int64_t spent;
  if (!rm_work(m, RM_WORK_TRIAL * (int64_t)m->count) ||
      !rm_copy(&trial, m)) {
    return 0;
  }
  if (rm_reduce_iv(&trial, rank, iv, &tracker) &&
      rm_cleanup_light(&trial)) {
    RmFunc plain;
    int replaced;
    int saved;
    rm_forward_copies(&trial);
    saved = rm_copy(&plain, &trial);
    replaced = rm_replace_test(&trial, rank, &tracker);
    if (replaced && !rm_cleanup_light(&trial)) {
      trial.failed = 1;
    }
    if (replaced == 2 && !trial.failed && !rm_pass_skipped("hoist")) {
      rm_hoist_invariants(&trial);
    }
    if (saved && replaced == 2 && !trial.failed &&
        !rm_trades_well(&trial, &plain)) {
      RmFunc swap = trial;
      trial = plain;
      plain = swap;
    }
    if (saved) {
      rm_free(&plain);
    }
    if (!trial.failed && rm_iv_kept(&trial, m)) {
      RmFunc old = *m;
      *m = trial;
      trial = old;
      kept = 1;
    }
  }
  spent = kept ? m->work : trial.work;
  rm_free(&trial);
  m->work = spent;
  rm_work(m, 0);
  return kept;
}

static int rm_candidate_listed(const int *out, int count, int reg) {
  int k;
  for (k = 0; k < count; k++) {
    if (out[k] == reg) {
      return 1;
    }
  }
  return 0;
}

static int rm_loop_candidates(RmIvs *s, unsigned char *root, int rank,
                              int *out, int cap) {
  int count = 0;
  int entered = rm_ivs_enter(s, rank);
  int i;
  if (entered <= 0) {
    return entered;
  }
  for (i = s->first_at; i <= s->last_at && count < cap; i++) {
    int reg = s->m->code[i].rd;
    int k;
    if (!rm_in_loop_at(s, i) || !rm_is_vreg(reg) ||
        s->inside[reg - RM_VREG0] != 1 || s->d.defs[reg - RM_VREG0] < 2 ||
        rm_candidate_listed(out, count, reg) ||
        !rm_pure_value(&s->m->code[i])) {
      continue;
    }
    rm_ivs_forget_forms(s);
    if (rm_ivs_prepare(s, reg)) {
      rm_find_roots(s, root);
      for (k = s->first_at; k <= s->last_at; k++) {
        if (rm_is_vreg(s->m->code[k].rd)) {
          root[s->m->code[k].rd - RM_VREG0] = 0;
        }
      }
    }
    if (s->nclass > 0) {
      out[count++] = reg;
    }
  }
  rm_ivs_forget_forms(s);
  return count;
}

typedef struct {
  RmIvs *scan;
  unsigned char *root;
  int open;
} RmScan;

static int rm_scan_open(RmScan *c, RmFunc *m) {
  if (c->open) {
    return 1;
  }
  free(c->root);
  c->root = calloc((size_t)(m->nvreg - RM_VREG0) + 1, 1);
  c->open = c->root && rm_ivs_open(c->scan, m);
  return c->open;
}

static void rm_scan_close(RmScan *c) {
  if (c->open) {
    rm_ivs_free(c->scan);
    c->open = 0;
  }
}

int rm_reduce_strength(RmFunc *m) {
  RmScan c;
  int changed = 0;
  int rank;
  c.scan = malloc(sizeof(*c.scan));
  c.root = NULL;
  c.open = 0;
  for (rank = 0; c.scan && rank < 256 && !m->exhausted; rank++) {
    int candidates[16];
    int n;
    int k;
    if (!rm_scan_open(&c, m)) {
      break;
    }
    n = rm_loop_candidates(c.scan, c.root, rank, candidates, 16);
    if (n < 0) {
      break;
    }
    rm_work(m, RM_WORK_LOOP_SCAN *
                   (int64_t)(c.scan->last_at - c.scan->first_at + 1));
    for (k = 0; k < n && !m->exhausted; k++) {
      if (rm_try_iv(m, rank, candidates[k])) {
        rm_scan_close(&c);
        changed = 1;
      }
    }
  }
  rm_scan_close(&c);
  free(c.root);
  free(c.scan);
  return changed;
}
