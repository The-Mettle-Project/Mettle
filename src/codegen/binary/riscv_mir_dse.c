#include "codegen/binary/riscv_mir_opt.h"

#include <stdlib.h>
#include <string.h>

#define RM_ZERO_OBJECT_MAX 16384
#define RM_FILL_STORES 16
#define RM_FILL_SITE_WORDS 1000000

typedef struct {
  RmFunc *m;
  RmCfg g;
  RmDefs d;
  int obj;
  int size;
  unsigned char *covered;
  unsigned char *zeroing;
  int *first_def;
} RmZero;

static int rm_store_size(RiscvOp op) {
  switch (op) {
  case RISCV_OP_SB:
    return 1;
  case RISCV_OP_SH:
    return 2;
  case RISCV_OP_SW:
    return 4;
  case RISCV_OP_SD:
    return 8;
  default:
    return 0;
  }
}

static int rm_is_store(const RmInst *in) {
  return in->kind == RM_OP && !(in->flags & RM_F_DEAD) &&
         riscv_op_info((RiscvOp)in->op)->format == RISCV_FMT_S &&
         rm_store_size((RiscvOp)in->op) > 0;
}

static int rm_zeroes_object(const RmInst *in, int obj) {
  return rm_is_store(in) && in->obj == obj && in->rs2 == RISCV_ZERO &&
         !(in->flags & RM_F_VOLATILE);
}

static int rm_may_read(const RmInst *in, int obj) {
  if (in->flags & RM_F_DEAD) {
    return 0;
  }
  switch (in->kind) {
  case RM_CALL:
  case RM_RET:
  case RM_STR:
    return 1;
  case RM_OP:
    if (riscv_op_info((RiscvOp)in->op)->format != RISCV_FMT_LOAD) {
      return in->op == RISCV_OP_JALR;
    }
    return in->obj < 0 || in->obj == obj;
  default:
    return 0;
  }
}

static void rm_cover(RmZero *z, int64_t from, int64_t to) {
  int64_t k;
  if (from < 0) {
    from = 0;
  }
  for (k = from; k < to && k < z->size; k++) {
    z->covered[k] = 1;
  }
}

static int rm_frame_place(const RmZero *z, int reg, int *obj,
                          int64_t *offset) {
  const RmInst *def = rm_single_def(&z->d, reg);
  if (!def) {
    return 0;
  }
  if (def->kind == RM_FRAME) {
    *obj = def->obj;
    *offset = def->imm;
    return 1;
  }
  return def->kind == RM_MV && rm_frame_place(z, def->rs1, obj, offset);
}

static int rm_reaches(const RmZero *z, int at, int loop) {
  int from = z->g.b.block_of[at];
  int pre = z->g.loop_pre[loop];
  return pre >= 0 && z->g.block_loop[from] == z->g.block_loop[pre] &&
         rm_cfg_dominates(&z->g, from, pre);
}

typedef struct {
  int reg;
  int step_at;
  int start_at;
  int64_t step;
} RmWalker;

static int rm_each_time(const RmZero *z, int loop, int at) {
  int head = z->g.loop_head[loop];
  int block = z->g.b.block_of[at];
  int p;
  if (z->g.block_loop[block] != loop) {
    return 0;
  }
  for (p = z->g.pred_start[head]; p < z->g.pred_start[head + 1]; p++) {
    int pred = z->g.pred_list[p];
    if (rm_cfg_in_loop(&z->g, loop, pred) &&
        !rm_cfg_dominates(&z->g, block, pred)) {
      return 0;
    }
  }
  return 1;
}

static int rm_writes(const RmInst *in, int reg) {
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

static int rm_walker_step(const RmZero *z, int loop, RmWalker *w) {
  int found = 0;
  int k;
  int i;
  for (k = 0; k < z->g.b.count; k++) {
    if (!rm_cfg_in_loop(&z->g, loop, k)) {
      continue;
    }
    for (i = z->g.b.first[k]; i <= z->g.b.last[k]; i++) {
      if (rm_writes(&z->m->code[i], w->reg)) {
        w->step_at = i;
        found++;
      }
    }
  }
  return found == 1;
}

static int rm_walker_start(const RmZero *z, int loop, RmWalker *w) {
  int pre = z->g.loop_pre[loop];
  int a = z->first_def[w->reg - RM_VREG0];
  int b = z->d.def_at[w->reg - RM_VREG0];
  int i;
  for (i = z->g.b.last[pre]; i >= z->g.b.first[pre]; i--) {
    if (rm_writes(&z->m->code[i], w->reg)) {
      w->start_at = i;
      return 1;
    }
  }
  if (z->d.defs[w->reg - RM_VREG0] != 2 || a < 0) {
    return 0;
  }
  w->start_at = a == w->step_at ? b : a;
  return rm_reaches(z, w->start_at, loop);
}

static int rm_walker(const RmZero *z, int loop, int reg, RmWalker *w) {
  const RmInst *step;
  if (!rm_is_vreg(reg) || z->d.defs[reg - RM_VREG0] < 2 ||
      z->g.loop_pre[loop] < 0) {
    return 0;
  }
  w->reg = reg;
  if (!rm_walker_step(z, loop, w) || !rm_walker_start(z, loop, w) ||
      !rm_pure_value(&z->m->code[w->start_at])) {
    return 0;
  }
  step = &z->m->code[w->step_at];
  if (step->kind != RM_OP || step->rs1 != reg || step->imm == 0 ||
      (step->op != RISCV_OP_ADDI && step->op != RISCV_OP_ADDIW) ||
      !rm_each_time(z, loop, w->step_at)) {
    return 0;
  }
  w->step = step->imm;
  return 1;
}

static int rm_known_constant(const RmZero *z, int reg, int64_t *value) {
  const RmInst *def;
  if (reg == RISCV_ZERO) {
    *value = 0;
    return 1;
  }
  def = rm_single_def(&z->d, reg);
  if (!def || def->kind != RM_LI) {
    return 0;
  }
  *value = z->m->xlen == 32 ? (int64_t)(int32_t)(uint32_t)def->imm : def->imm;
  return 1;
}

static int rm_walker_constant(const RmZero *z, const RmWalker *w,
                              int64_t *value) {
  const RmInst *start = &z->m->code[w->start_at];
  if (start->kind == RM_LI) {
    *value = start->imm;
    return 1;
  }
  return start->kind == RM_MV && rm_known_constant(z, start->rs1, value);
}

static int rm_walker_place(const RmZero *z, const RmWalker *w, int *obj,
                           int64_t *offset) {
  const RmInst *start = &z->m->code[w->start_at];
  if (start->kind == RM_FRAME) {
    *obj = start->obj;
    *offset = start->imm;
    return 1;
  }
  if (start->kind == RM_MV) {
    return rm_frame_place(z, start->rs1, obj, offset);
  }
  if (start->kind == RM_OP && start->op == RISCV_OP_ADDI &&
      rm_frame_place(z, start->rs1, obj, offset)) {
    *offset += start->imm;
    return 1;
  }
  return 0;
}

static int rm_span_to(const RmZero *z, int loop, const RmWalker *w, int end,
                      int64_t *span) {
  const RmInst *def = rm_single_def(&z->d, end);
  int64_t a = 0;
  int64_t b = 0;
  int at;
  int same;
  int obj_a = RM_NONE;
  int obj_b = RM_NONE;
  if (rm_walker_constant(z, w, &a) && rm_known_constant(z, end, &b)) {
    *span = b - a;
    return 1;
  }
  if (rm_walker_place(z, w, &obj_a, &a) && rm_frame_place(z, end, &obj_b, &b) &&
      obj_a == obj_b) {
    *span = b - a;
    return 1;
  }
  if (!def || def->kind != RM_OP || def->rs1 != w->reg ||
      (def->op != RISCV_OP_ADDI &&
       (def->op != RISCV_OP_ADD || !rm_known_constant(z, def->rs2, &b)))) {
    return 0;
  }
  at = z->d.def_at[end - RM_VREG0];
  same = z->g.b.block_of[at] == z->g.b.block_of[w->start_at];
  if (!rm_reaches(z, at, loop) || (same && at < w->start_at) ||
      (!same && !rm_cfg_dominates(&z->g, z->g.b.block_of[w->start_at],
                                  z->g.b.block_of[at]))) {
    return 0;
  }
  *span = def->op == RISCV_OP_ADDI ? def->imm : b;
  return 1;
}

static int rm_loop_exit(const RmZero *z, int loop, int *from, int *edges) {
  int exit_block = -1;
  int k;
  int j;
  *edges = 0;
  for (k = 0; k < z->g.b.count; k++) {
    if (!rm_cfg_in_loop(&z->g, loop, k)) {
      continue;
    }
    for (j = 0; j < 2; j++) {
      int t = z->g.b.succ[k][j];
      if (t < 0 || rm_cfg_in_loop(&z->g, loop, t)) {
        continue;
      }
      if (exit_block >= 0 && exit_block != t) {
        return -1;
      }
      exit_block = t;
      *from = k;
      (*edges)++;
    }
  }
  return exit_block;
}

static int rm_after(const RmZero *z, int at, int mark) {
  int here = z->g.b.block_of[at];
  int there = z->g.b.block_of[mark];
  return here == there ? at > mark : rm_cfg_dominates(&z->g, there, here);
}

static int64_t rm_counted_trips(const RmZero *z, int loop, int from) {
  const RmInst *test = &z->m->code[z->g.b.last[from]];
  RmWalker w;
  int64_t first = 0;
  int64_t limit = 0;
  int stays = rm_cfg_in_loop(&z->g, loop, z->g.b.label_block[test->obj]);
  memset(&w, 0, sizeof(w));
  if ((test->op != RISCV_OP_BLT && test->op != RISCV_OP_BGE) ||
      (test->op == RISCV_OP_BLT) != stays ||
      !rm_walker(z, loop, test->rs1, &w) || w.step <= 0 ||
      rm_after(z, z->g.b.last[from], w.step_at) ||
      !rm_walker_constant(z, &w, &first) ||
      !rm_known_constant(z, test->rs2, &limit) || first < -1000000 ||
      first > 1000000 || limit < -1000000 || limit > 1000000) {
    return -1;
  }
  return limit <= first ? 0 : (limit - first + w.step - 1) / w.step;
}

static int64_t rm_trip_count(const RmZero *z, int loop, int from) {
  const RmInst *test = &z->m->code[z->g.b.last[from]];
  RmWalker w;
  int64_t span = 0;
  int leaves_when_equal;
  int limit;
  if (test->kind != RM_BRANCH ||
      !rm_each_time(z, loop, z->g.b.last[from])) {
    return -1;
  }
  if (test->op != RISCV_OP_BNE && test->op != RISCV_OP_BEQ) {
    return rm_counted_trips(z, loop, from);
  }
  leaves_when_equal =
      (test->op == RISCV_OP_BEQ) ==
      !rm_cfg_in_loop(&z->g, loop, z->g.b.label_block[test->obj]);
  limit = test->rs2;
  memset(&w, 0, sizeof(w));
  if (!rm_walker(z, loop, test->rs1, &w)) {
    limit = test->rs1;
    if (!rm_walker(z, loop, test->rs2, &w)) {
      return -1;
    }
  }
  if (!leaves_when_equal || !rm_span_to(z, loop, &w, limit, &span) ||
      span % w.step || span / w.step < 0) {
    return -1;
  }
  return span / w.step;
}

static int rm_walked_store(const RmZero *z, int loop, int at, int *obj,
                           int64_t *first, RmWalker *w) {
  const RmInst *in = &z->m->code[at];
  int64_t start = 0;
  if (!rm_is_store(in) || in->obj >= 0 ||
      !rm_cfg_in_loop(&z->g, loop, z->g.b.block_of[at]) ||
      !rm_each_time(z, loop, at) || !rm_walker(z, loop, in->rs1, w) ||
      w->step <= 0 || !rm_walker_place(z, w, obj, &start)) {
    return 0;
  }
  *first = start + in->imm + (rm_after(z, at, w->step_at) ? w->step : 0);
  return 1;
}

static void rm_cover_by_loop(RmZero *z, int loop, int from) {
  int64_t trips = rm_trip_count(z, loop, from);
  int i;
  for (i = 0; trips > 0 && i < z->m->count; i++) {
    RmWalker w;
    int obj = RM_NONE;
    int64_t first = 0;
    int size;
    memset(&w, 0, sizeof(w));
    if (!rm_walked_store(z, loop, i, &obj, &first, &w) || obj != z->obj) {
      continue;
    }
    size = rm_store_size((RiscvOp)z->m->code[i].op);
    if (size >= w.step) {
      rm_cover(z, first, first + (trips - 1) * w.step + size);
    }
  }
}

typedef struct {
  int loop;
  int store_at;
  int stores;
  int obj;
  int size;
  int from;
  int exit_block;
  int64_t first;
  int64_t trips;
  int64_t step;
} RmFill;

static int rm_fill_member(const RmZero *z, const RmFill *f, int at) {
  const RmInst *in = &z->m->code[at];
  RmWalker w;
  if ((in->flags & RM_F_DEAD) || in->kind == RM_LABEL ||
      in->kind == RM_JUMP || rm_is_store(in) || at == z->g.b.last[f->from]) {
    return 1;
  }
  memset(&w, 0, sizeof(w));
  return in->kind == RM_OP && in->op == RISCV_OP_ADDI && in->rd == in->rs1 &&
         rm_walker(z, f->loop, in->rd, &w);
}

static int rm_exit_is_private(const RmZero *z, int loop, int exit_block) {
  int p;
  for (p = z->g.pred_start[exit_block]; p < z->g.pred_start[exit_block + 1];
       p++) {
    if (!rm_cfg_in_loop(&z->g, loop, z->g.pred_list[p])) {
      return 0;
    }
  }
  return 1;
}

static int rm_fill_store(const RmZero *z, RmFill *f, int at, int64_t *first) {
  const RmInst *in = &z->m->code[at];
  RmWalker w;
  int64_t value = 1;
  int obj = RM_NONE;
  memset(&w, 0, sizeof(w));
  if (!rm_known_constant(z, in->rs2, &value) || value != 0 ||
      (in->flags & RM_F_VOLATILE) ||
      !rm_walked_store(z, f->loop, at, &obj, first, &w) || w.step <= 0) {
    return 0;
  }
  if (f->store_at < 0) {
    f->store_at = at;
    f->obj = obj;
    f->size = rm_store_size((RiscvOp)in->op);
    f->step = w.step;
    f->first = *first;
    return 1;
  }
  return obj == f->obj && w.reg == z->m->code[f->store_at].rs1 &&
         w.step == f->step &&
         rm_store_size((RiscvOp)in->op) == f->size;
}

static int rm_fill_stores(const RmZero *z, RmFill *f) {
  int64_t firsts[RM_FILL_STORES];
  int i;
  int j;
  for (i = 0; i < z->m->count; i++) {
    if (!rm_cfg_in_loop(&z->g, f->loop, z->g.b.block_of[i]) ||
        !rm_is_store(&z->m->code[i])) {
      continue;
    }
    if (f->stores >= RM_FILL_STORES ||
        !rm_fill_store(z, f, i, &firsts[f->stores])) {
      return 0;
    }
    if (firsts[f->stores] < f->first) {
      f->first = firsts[f->stores];
    }
    f->stores++;
  }
  if (f->stores < 1 || f->step != (int64_t)f->stores * f->size) {
    return 0;
  }
  for (i = 0; i < f->stores; i++) {
    int64_t k = firsts[i] - f->first;
    if (k % f->size || k / f->size >= f->stores) {
      return 0;
    }
    for (j = 0; j < i; j++) {
      if (firsts[j] == firsts[i]) {
        return 0;
      }
    }
  }
  return 1;
}

static int rm_fill_loop(const RmZero *z, int loop, RmFill *f) {
  int edges = 0;
  int i;
  memset(f, 0, sizeof(*f));
  f->loop = loop;
  f->store_at = -1;
  f->from = -1;
  if (z->g.loop_size[loop] > 2 || z->g.loop_pre[loop] < 0) {
    return 0;
  }
  f->exit_block = rm_loop_exit(z, loop, &f->from, &edges);
  if (f->exit_block < 0 || edges != 1 ||
      !rm_exit_is_private(z, loop, f->exit_block)) {
    return 0;
  }
  f->trips = rm_trip_count(z, loop, f->from);
  if (f->trips < 1 || !rm_fill_stores(z, f)) {
    return 0;
  }
  for (i = 0; i < z->m->count; i++) {
    if (rm_cfg_in_loop(&z->g, loop, z->g.b.block_of[i]) &&
        !rm_fill_member(z, f, i)) {
      return 0;
    }
  }
  return 1;
}

static int rm_widen_fill(RmZero *z, const RmFill *f) {
  RmFunc *m = z->m;
  int word = m->xlen / 8;
  int factor = f->size > 0 && f->size < word ? word / f->size : 0;
  int i;
  if (!factor || f->stores != 1 || f->obj < 0 ||
      m->objs[f->obj].align < word ||
      (f->first & (word - 1)) || f->first < 0 || f->trips % factor) {
    return 0;
  }
  for (i = 0; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    if (rm_cfg_in_loop(&z->g, f->loop, z->g.b.block_of[i]) &&
        in->kind == RM_OP && in->op == RISCV_OP_ADDI &&
        (in->imm * factor < -2048 || in->imm * factor > 2047)) {
      return 0;
    }
  }
  for (i = 0; i < m->count; i++) {
    RmInst *in = &m->code[i];
    if (rm_cfg_in_loop(&z->g, f->loop, z->g.b.block_of[i]) &&
        in->kind == RM_OP && in->op == RISCV_OP_ADDI) {
      in->imm *= factor;
    }
  }
  m->code[f->store_at].op = word == 8 ? RISCV_OP_SD : RISCV_OP_SW;
  return 1;
}

static void rm_zero_close(RmZero *z) {
  free(z->covered);
  free(z->zeroing);
  free(z->first_def);
  rm_cfg_free(&z->g);
  rm_defs_free(&z->d);
}

static void rm_first_defs(RmZero *z) {
  int n = z->m->nvreg - RM_VREG0;
  int i;
  for (i = 0; i < n; i++) {
    z->first_def[i] = -1;
  }
  for (i = z->m->count - 1; i >= 0; i--) {
    int regs[40];
    int k = (z->m->code[i].flags & RM_F_DEAD) ? 0
                                              : rm_defs(&z->m->code[i], regs);
    int j;
    for (j = 0; j < k; j++) {
      if (rm_is_vreg(regs[j])) {
        z->first_def[regs[j] - RM_VREG0] = i;
      }
    }
  }
}

static int rm_zero_open(RmZero *z, RmFunc *m) {
  memset(z, 0, sizeof(*z));
  z->m = m;
  if (!rm_defs_build(m, &z->d)) {
    return 0;
  }
  if (!rm_cfg_build(m, &z->g)) {
    rm_defs_free(&z->d);
    return 0;
  }
  z->covered = malloc(RM_ZERO_OBJECT_MAX + 1);
  z->zeroing = malloc((size_t)m->count + 1);
  z->first_def = malloc(((size_t)(m->nvreg - RM_VREG0) + 1) * sizeof(int));
  if (!z->covered || !z->zeroing || !z->first_def) {
    rm_zero_close(z);
    return 0;
  }
  rm_first_defs(z);
  return 1;
}

int rm_widen_fills(RmFunc *m) {
  RmZero z;
  int changed = 0;
  int loop;
  if (!rm_zero_open(&z, m)) {
    return 0;
  }
  for (loop = 0; loop < z.g.nloops; loop++) {
    RmFill f;
    if (rm_fill_loop(&z, loop, &f)) {
      changed |= rm_widen_fill(&z, &f);
    }
  }
  rm_zero_close(&z);
  return changed;
}

static int rm_loop_quiet(const RmZero *z, int loop) {
  int i;
  for (i = 0; i < z->m->count; i++) {
    if (rm_cfg_in_loop(&z->g, loop, z->g.b.block_of[i]) &&
        rm_may_read(&z->m->code[i], z->obj)) {
      return 0;
    }
  }
  return 1;
}

static int rm_entered_loop(const RmZero *z, int block, int next) {
  int l;
  for (l = 0; l < z->g.nloops; l++) {
    if (z->g.loop_head[l] == next && z->g.loop_pre[l] == block) {
      return l;
    }
  }
  return -1;
}

static int rm_walk_block(RmZero *z, int block, int at) {
  int i;
  for (i = at; i <= z->g.b.last[block]; i++) {
    const RmInst *in = &z->m->code[i];
    if (z->zeroing[i]) {
      continue;
    }
    if (rm_may_read(in, z->obj)) {
      return 0;
    }
    if (rm_is_store(in) && in->obj == z->obj) {
      rm_cover(z, in->imm, in->imm + rm_store_size((RiscvOp)in->op));
    }
  }
  return 1;
}

static int rm_entry_value(const RmZero *z, int loop, int reg,
                          int64_t *value) {
  int outside = 0;
  int at = -1;
  int i;
  if (rm_known_constant(z, reg, value)) {
    return 1;
  }
  for (i = 0; rm_is_vreg(reg) && i < z->m->count; i++) {
    const RmInst *in = &z->m->code[i];
    int regs[40];
    int n = (in->flags & RM_F_DEAD) ? 0 : rm_defs(in, regs);
    int k;
    for (k = 0; k < n; k++) {
      if (regs[k] == reg &&
          !rm_cfg_in_loop(&z->g, loop, z->g.b.block_of[i])) {
        outside++;
        at = i;
      }
    }
  }
  if (outside != 1 || !rm_reaches(z, at, loop)) {
    return 0;
  }
  if (z->m->code[at].kind == RM_LI) {
    *value = z->m->code[at].imm;
    return 1;
  }
  return z->m->code[at].kind == RM_MV &&
         rm_known_constant(z, z->m->code[at].rs1, value);
}

static int rm_branch_taken(RiscvOp op, int64_t a, int64_t b) {
  switch (op) {
  case RISCV_OP_BEQ:
    return a == b;
  case RISCV_OP_BNE:
    return a != b;
  case RISCV_OP_BLT:
    return a < b;
  case RISCV_OP_BGE:
    return a >= b;
  case RISCV_OP_BLTU:
    return (uint64_t)a < (uint64_t)b;
  default:
    return (uint64_t)a >= (uint64_t)b;
  }
}

static int rm_block_defines(const RmZero *z, int block, int reg) {
  int i;
  for (i = z->g.b.first[block]; i <= z->g.b.last[block]; i++) {
    int regs[40];
    int n = rm_defs(&z->m->code[i], regs);
    int k;
    for (k = 0; k < n; k++) {
      if (regs[k] == reg) {
        return 1;
      }
    }
  }
  return 0;
}

static int rm_first_turn(RmZero *z, int loop, int head) {
  const RmInst *test = &z->m->code[z->g.b.last[head]];
  int64_t a = 0;
  int64_t b = 0;
  int next;
  if (test->kind != RM_BRANCH || rm_block_defines(z, head, test->rs1) ||
      rm_block_defines(z, head, test->rs2) ||
      !rm_walk_block(z, head, z->g.b.first[head]) ||
      !rm_entry_value(z, loop, test->rs1, &a) ||
      !rm_entry_value(z, loop, test->rs2, &b)) {
    return -1;
  }
  next = rm_branch_taken((RiscvOp)test->op, a, b)
             ? z->g.b.label_block[test->obj]
             : z->g.b.succ[head][1];
  return next >= 0 && rm_cfg_pred_count(&z->g, next) == 1 ? next : -1;
}

static int rm_next_block(RmZero *z, int block) {
  const RmInst *last = &z->m->code[z->g.b.last[block]];
  int next = z->g.b.succ[block][0];
  int loop;
  int from = -1;
  int edges = 0;
  if (last->kind == RM_BRANCH || last->kind == RM_RET || next < 0) {
    return -1;
  }
  loop = rm_entered_loop(z, block, next);
  if (loop < 0) {
    return rm_cfg_pred_count(&z->g, next) == 1 ? next : -1;
  }
  if (!rm_loop_quiet(z, loop)) {
    return rm_first_turn(z, loop, next);
  }
  next = rm_loop_exit(z, loop, &from, &edges);
  if (next < 0 || !rm_exit_is_private(z, loop, next)) {
    return -1;
  }
  if (edges == 1) {
    rm_cover_by_loop(z, loop, from);
  }
  return next;
}

static void rm_walk_from(RmZero *z, int block, int at) {
  int steps = 0;
  while (block >= 0 && steps++ <= z->g.b.count &&
         rm_walk_block(z, block, at)) {
    block = rm_next_block(z, block);
    at = block >= 0 ? z->g.b.first[block] : 0;
  }
}

static int rm_all_covered(const RmZero *z, int64_t from, int64_t to) {
  int64_t k;
  for (k = from; k < to; k++) {
    if (k < 0 || k >= z->size || !z->covered[k]) {
      return 0;
    }
  }
  return 1;
}

static int rm_any_covered(const RmZero *z, int64_t from, int64_t to) {
  int64_t k;
  for (k = from < 0 ? 0 : from; k < to && k < z->size; k++) {
    if (z->covered[k]) {
      return 1;
    }
  }
  return 0;
}

static int rm_drop_zeroing(RmZero *z, int first) {
  RmFunc *m = z->m;
  int block = z->g.b.block_of[first];
  int changed = 0;
  int i;
  memset(z->covered, 0, (size_t)z->size + 1);
  memset(z->zeroing, 0, (size_t)m->count + 1);
  for (i = first; i <= z->g.b.last[block]; i++) {
    const RmInst *in = &m->code[i];
    int64_t end = in->imm + rm_store_size((RiscvOp)in->op);
    if (rm_zeroes_object(in, z->obj)) {
      z->zeroing[i] = (unsigned char)!rm_any_covered(z, in->imm, end);
    }
    if (rm_is_store(in) && in->obj == z->obj && !z->zeroing[i]) {
      rm_cover(z, in->imm, end);
    }
  }
  memset(z->covered, 0, (size_t)z->size + 1);
  rm_walk_from(z, block, first);
  for (i = 0; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    if (z->zeroing[i] &&
        rm_all_covered(z, in->imm,
                       in->imm + rm_store_size((RiscvOp)in->op))) {
      m->code[i].flags |= RM_F_DEAD;
      changed = 1;
    }
  }
  return changed;
}

static int rm_first_zeroing(const RmFunc *m, int obj) {
  int i;
  for (i = 0; i < m->count; i++) {
    if (rm_zeroes_object(&m->code[i], obj)) {
      return i;
    }
  }
  return -1;
}

static int rm_only_feeds(const RmZero *z, const RmInst *in, int lo, int hi) {
  int inside = 0;
  int i;
  if (!rm_pure_value(in) || z->d.defs[in->rd - RM_VREG0] != 1) {
    return 0;
  }
  for (i = lo; i <= hi; i++) {
    int regs[40];
    int n = rm_uses(&z->m->code[i], regs);
    int k;
    for (k = 0; k < n; k++) {
      inside += regs[k] == in->rd;
    }
  }
  return inside == z->d.uses[in->rd - RM_VREG0];
}

static int rm_fill_is_removable(const RmZero *z, const RmFill *f, int *lo,
                                int *hi) {
  const RmFunc *m = z->m;
  int pre = z->g.loop_pre[f->loop];
  int i;
  *lo = m->count;
  *hi = -1;
  for (i = 0; i < m->count; i++) {
    if (rm_cfg_in_loop(&z->g, f->loop, z->g.b.block_of[i])) {
      *lo = i < *lo ? i : *lo;
      *hi = i;
    }
  }
  for (i = *lo; i <= *hi; i++) {
    if (!rm_cfg_in_loop(&z->g, f->loop, z->g.b.block_of[i])) {
      return 0;
    }
  }
  if (z->g.b.last[pre] != *lo - 1 || *hi != z->g.b.last[f->from] ||
      z->g.b.first[f->exit_block] != *hi + 1) {
    return 0;
  }
  for (i = 0; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    int regs[40];
    int n = (in->flags & RM_F_DEAD) || (i >= *lo && i <= *hi) ||
                    rm_only_feeds(z, in, *lo, *hi)
                ? 0
                : rm_uses(in, regs);
    int k;
    for (k = 0; k < n; k++) {
      RmWalker w;
      memset(&w, 0, sizeof(w));
      if (rm_walker(z, f->loop, regs[k], &w)) {
        return 0;
      }
    }
  }
  return 1;
}

static int rm_latch_flagged(const RmZero *z, int loop) {
  int k;
  for (k = 0; k < z->g.b.count; k++) {
    const RmInst *last = &z->m->code[z->g.b.last[k]];
    if (rm_cfg_in_loop(&z->g, loop, k) && last->kind == RM_BRANCH &&
        (last->flags & RM_F_FILL)) {
      return 1;
    }
  }
  return 0;
}

static int rm_drop_fill(RmZero *z, int loop) {
  RmFunc *m = z->m;
  RmFill f;
  int lo = 0;
  int hi = 0;
  int i;
  int pre;
  if (!rm_fill_loop(z, loop, &f) || f.obj < 0 ||
      m->objs[f.obj].kind != RM_OBJ_LOCAL || m->objs[f.obj].size <= 0 ||
      m->objs[f.obj].size > RM_ZERO_OBJECT_MAX ||
      !rm_fill_is_removable(z, &f, &lo, &hi)) {
    return 0;
  }
  z->obj = f.obj;
  z->size = m->objs[f.obj].size;
  memset(z->covered, 0, (size_t)z->size + 1);
  memset(z->zeroing, 0, (size_t)m->count + 1);
  rm_walk_from(z, f.exit_block, z->g.b.first[f.exit_block]);
  if (!rm_all_covered(z, f.first, f.first + f.trips * f.step)) {
    return 0;
  }
  pre = z->g.b.last[z->g.loop_pre[loop]];
  if (m->code[pre].kind == RM_JUMP) {
    m->code[pre].flags |= RM_F_DEAD;
  }
  for (i = lo; i <= hi; i++) {
    m->code[i].flags |= RM_F_DEAD;
  }
  return 1;
}

static int rm_drop_one_fill(RmFunc *m) {
  RmZero z;
  int changed = 0;
  int loop;
  if (!rm_zero_open(&z, m)) {
    return 0;
  }
  for (loop = 0; !changed && z.covered && z.zeroing && loop < z.g.nloops;
       loop++) {
    changed = rm_drop_fill(&z, loop);
  }
  rm_zero_close(&z);
  if (changed) {
    rm_compact(m);
  }
  return changed;
}

static int rm_fill_site(RmZero *z, int loop, const int64_t *freq,
                        RmFillSite *site) {
  RmFill f;
  int lo = 0;
  int hi = 0;
  if (!rm_latch_flagged(z, loop) || !rm_fill_loop(z, loop, &f) || f.obj < 0 ||
      f.stores != 1 || !rm_fill_is_removable(z, &f, &lo, &hi) ||
      f.trips > RM_FILL_SITE_WORDS) {
    return 0;
  }
  site->lo = lo;
  site->hi = hi;
  site->obj = f.obj;
  site->offset = f.first;
  site->words = (int)f.trips;
  site->op = z->m->code[f.store_at].op;
  site->freq = freq[z->g.loop_pre[loop]];
  return 1;
}

int rm_fill_sites(RmFunc *m, RmFillSite *sites, int max) {
  RmZero z;
  int64_t *freq;
  int n = 0;
  int loop;
  if (!rm_zero_open(&z, m)) {
    return 0;
  }
  freq = malloc(((size_t)z.g.b.count + 1) * sizeof(int64_t));
  if (freq) {
    rm_block_frequencies(m, &z.g, freq);
    for (loop = 0; loop < z.g.nloops && n < max; loop++) {
      n += rm_fill_site(&z, loop, freq, &sites[n]);
    }
  }
  free(freq);
  rm_zero_close(&z);
  return n;
}

int rm_drop_dead_zeroing(RmFunc *m) {
  RmZero z;
  int changed = 0;
  int obj;
  int rounds = 0;
  if (!rm_zero_open(&z, m)) {
    return 0;
  }
  for (obj = 0; z.covered && z.zeroing && obj < m->nobj; obj++) {
    int first = rm_first_zeroing(m, obj);
    if (first < 0 || m->objs[obj].kind != RM_OBJ_LOCAL ||
        m->objs[obj].size <= 0 || m->objs[obj].size > RM_ZERO_OBJECT_MAX) {
      continue;
    }
    z.obj = obj;
    z.size = m->objs[obj].size;
    if (!rm_work(m, RM_WORK_OBJECT_WALK * (int64_t)m->count)) {
      break;
    }
    changed |= rm_drop_zeroing(&z, first);
  }
  rm_zero_close(&z);
  if (changed) {
    rm_compact(m);
  }
  while (rounds++ < 8 && rm_work(m, RM_WORK_OBJECT_WALK * (int64_t)m->count) &&
         rm_drop_one_fill(m)) {
    changed = 1;
  }
  return changed;
}
