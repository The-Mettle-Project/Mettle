#include "codegen/binary/riscv_mir_opt.h"
#include "codegen/binary/riscv_verify.h"

#include <stdlib.h>
#include <string.h>

int rm_defs_build(RmFunc *m, RmDefs *d) {
  int n = m->nvreg - RM_VREG0;
  int i;
  d->m = m;
  d->defs = calloc((size_t)n + 1, sizeof(int));
  d->def_at = malloc(((size_t)n + 1) * sizeof(int));
  d->uses = calloc((size_t)n + 1, sizeof(int));
  if (!d->defs || !d->def_at || !d->uses) {
    free(d->defs);
    free(d->def_at);
    free(d->uses);
    return 0;
  }
  for (i = 0; i < m->count; i++) {
    int regs[40];
    int k = rm_defs(&m->code[i], regs);
    int j;
    if (m->code[i].flags & RM_F_DEAD) {
      continue;
    }
    for (j = 0; j < k; j++) {
      if (rm_is_vreg(regs[j])) {
        d->defs[regs[j] - RM_VREG0]++;
        d->def_at[regs[j] - RM_VREG0] = i;
      }
    }
    k = rm_uses(&m->code[i], regs);
    for (j = 0; j < k; j++) {
      if (rm_is_vreg(regs[j])) {
        d->uses[regs[j] - RM_VREG0]++;
      }
    }
  }
  return 1;
}

void rm_defs_free(RmDefs *d) {
  free(d->defs);
  free(d->def_at);
  free(d->uses);
}

static int rm_retargetable(const RmInst *in) {
  if (in->flags & RM_F_DEAD) {
    return 0;
  }
  switch (in->kind) {
  case RM_CALL:
  case RM_ENTRY:
  case RM_STORE_SYM:
  case RM_RET:
  case RM_LABEL:
  case RM_JUMP:
  case RM_BRANCH:
    return 0;
  default:
    return rm_is_vreg(in->rd);
  }
}

static int rm_fold_def_moves(RmFunc *m, RmDefs *d) {
  int i;
  int changed = 0;
  for (i = 0; i + 1 < m->count; i++) {
    RmInst *def = &m->code[i];
    RmInst *mv = &m->code[i + 1];
    int t;
    if (mv->kind != RM_MV || (mv->flags & (RM_F_DEAD | RM_F_ARRIVES)) ||
        !rm_retargetable(def) || def->rd != mv->rs1 || !rm_is_vreg(mv->rd)) {
      continue;
    }
    t = def->rd - RM_VREG0;
    if (d->defs[t] != 1 || d->uses[t] != 1) {
      continue;
    }
    def->rd = mv->rd;
    mv->flags |= RM_F_DEAD;
    d->defs[t] = 0;
    d->uses[t] = 0;
    changed = 1;
  }
  return changed;
}

const RmInst *rm_single_def(const RmDefs *d, int reg) {
  if (!rm_is_vreg(reg) || d->defs[reg - RM_VREG0] != 1) {
    return NULL;
  }
  return &d->m->code[d->def_at[reg - RM_VREG0]];
}

static int rm_fold_constant_moves(RmFunc *m, RmDefs *d) {
  int i;
  int changed = 0;
  for (i = 0; i < m->count; i++) {
    RmInst *in = &m->code[i];
    const RmInst *src;
    if (in->kind != RM_MV || !rm_single_def(d, in->rd)) {
      continue;
    }
    src = rm_single_def(d, in->rs1);
    if (src && src->kind == RM_LI) {
      in->kind = RM_LI;
      in->imm = src->imm;
      in->rs1 = RM_NONE;
      changed = 1;
    }
  }
  return changed;
}

static RiscvOp rm_immediate_form(RiscvOp op) {
  switch (op) {
  case RISCV_OP_ADD:
    return RISCV_OP_ADDI;
  case RISCV_OP_ADDW:
    return RISCV_OP_ADDIW;
  case RISCV_OP_AND:
    return RISCV_OP_ANDI;
  case RISCV_OP_OR:
    return RISCV_OP_ORI;
  case RISCV_OP_XOR:
    return RISCV_OP_XORI;
  case RISCV_OP_SLT:
    return RISCV_OP_SLTI;
  case RISCV_OP_SLTU:
    return RISCV_OP_SLTIU;
  default:
    return RISCV_OP_INVALID;
  }
}

static int rm_commutative(RiscvOp op) {
  return op == RISCV_OP_ADD || op == RISCV_OP_ADDW || op == RISCV_OP_AND ||
         op == RISCV_OP_OR || op == RISCV_OP_XOR;
}

static int rm_fold_one_immediate(RmInst *in, const RmDefs *d) {
  const RmInst *c;
  RiscvOp imm_op = rm_immediate_form((RiscvOp)in->op);
  if (imm_op == RISCV_OP_INVALID) {
    return 0;
  }
  c = rm_single_def(d, in->rs2);
  if ((!c || c->kind != RM_LI) && rm_commutative((RiscvOp)in->op)) {
    const RmInst *other = rm_single_def(d, in->rs1);
    if (other && other->kind == RM_LI) {
      int t = in->rs1;
      in->rs1 = in->rs2;
      in->rs2 = t;
      c = other;
    }
  }
  if (!c || c->kind != RM_LI || c->imm < -2048 || c->imm > 2047) {
    return 0;
  }
  in->op = (unsigned char)imm_op;
  in->imm = c->imm;
  in->rs2 = RM_NONE;
  return 1;
}

static int rm_fold_immediates(RmFunc *m, RmDefs *d) {
  int i;
  int changed = 0;
  for (i = 0; i < m->count; i++) {
    RmInst *in = &m->code[i];
    if (in->kind != RM_OP || (in->flags & RM_F_DEAD)) {
      continue;
    }
    if (riscv_op_info((RiscvOp)in->op)->format == RISCV_FMT_R) {
      changed |= rm_fold_one_immediate(in, d);
    }
  }
  return changed;
}

static int rm_is_memory(const RmInst *in) {
  RiscvFormat f;
  if (in->kind != RM_OP) {
    return 0;
  }
  f = riscv_op_info((RiscvOp)in->op)->format;
  return f == RISCV_FMT_LOAD || f == RISCV_FMT_S;
}

static int rm_fold_address(RmFunc *m, RmDefs *d, RmInst *in) {
  const RmInst *base;
  int is_load;
  if (!rm_is_memory(in) || in->obj >= 0 || (in->flags & RM_F_DEAD)) {
    return 0;
  }
  base = rm_single_def(d, in->rs1);
  if (!base) {
    return 0;
  }
  is_load = riscv_op_info((RiscvOp)in->op)->format == RISCV_FMT_LOAD;
  if (base->kind == RM_FRAME) {
    in->obj = base->obj;
    in->imm += base->imm;
    in->rs1 = RM_NONE;
    return 1;
  }
  if (base->kind != RM_SYM) {
    return 0;
  }
  in->sym = base->sym;
  in->imm += base->imm;
  if (is_load) {
    in->kind = RM_LOAD_SYM;
    in->rs1 = RM_NONE;
    return 1;
  }
  in->kind = RM_STORE_SYM;
  in->rs1 = RM_NONE;
  in->rd = rm_vreg(m);
  return in->rd != RM_NONE;
}

static int rm_fold_addresses(RmFunc *m, RmDefs *d) {
  int i;
  int changed = 0;
  for (i = 0; i < m->count; i++) {
    changed |= rm_fold_address(m, d, &m->code[i]);
  }
  return changed;
}

typedef struct {
  int reg;
  int base;
  int64_t offset;
} RmOffset;

static void rm_forget(RmOffset *known, int *count, int reg) {
  int k;
  for (k = 0; k < *count; k++) {
    if (known[k].reg == reg || known[k].base == reg) {
      known[k] = known[--*count];
      k--;
    }
  }
}

static int rm_lookup_offset(const RmOffset *known, int count, int reg) {
  int k;
  for (k = 0; k < count; k++) {
    if (known[k].reg == reg) {
      return k;
    }
  }
  return -1;
}

#define RM_OFFSET_TABLE 32

static int rm_local_offsets(RmFunc *m) {
  RmOffset known[RM_OFFSET_TABLE];
  int count = 0;
  int i;
  int changed = 0;
  for (i = 0; i < m->count; i++) {
    RmInst *in = &m->code[i];
    int regs[40];
    int n;
    int j;
    if (in->kind == RM_LABEL) {
      count = 0;
    }
    if (rm_is_memory(in) && in->obj < 0) {
      int k = rm_lookup_offset(known, count, in->rs1);
      int64_t total = k >= 0 ? in->imm + known[k].offset : 0;
      if (k >= 0 && total >= -2048 && total <= 2047) {
        in->rs1 = known[k].base;
        in->imm = total;
        changed = 1;
      }
    }
    n = rm_defs(in, regs);
    for (j = 0; j < n; j++) {
      rm_forget(known, &count, regs[j]);
    }
    if (in->kind == RM_OP && in->op == RISCV_OP_ADDI && rm_is_vreg(in->rd) &&
        in->rd != in->rs1 && count < RM_OFFSET_TABLE &&
        (rm_is_vreg(in->rs1) || in->rs1 == RISCV_SP)) {
      known[count].reg = in->rd;
      known[count].base = in->rs1;
      known[count].offset = in->imm;
      count++;
    }
  }
  return changed;
}

int rm_zero_undefined(RmFunc *m) {
  RmBlocks b;
  RmLive L;
  int node;
  int at = 0;
  if (!rm_blocks_build(m, &b)) {
    return 0;
  }
  if (!rm_live_build(m, &b, &L)) {
    rm_blocks_free(&b);
    return 0;
  }
  while (at < m->count && m->code[at].kind != RM_ENTRY) {
    at++;
  }
  at = at < m->count ? at + 1 : 0;
  for (node = 32; node < L.nodes && b.count > 0; node++) {
    if (rm_bit(L.in, node)) {
      RmInst li;
      memset(&li, 0, sizeof(li));
      li.kind = RM_LI;
      li.rd = rm_node_reg(node);
      li.rs1 = li.rs2 = li.obj = RM_NONE;
      if (!rm_insert(m, at, &li)) {
        break;
      }
    }
  }
  rm_live_free(&L);
  rm_blocks_free(&b);
  return !m->failed;
}

static int rm_dead_in_block(RmFunc *m, const RmBlocks *b, const RmLive *L,
                            int k, uint64_t *live) {
  int i;
  int changed = 0;
  memcpy(live, L->out + (size_t)k * L->words, L->words * sizeof(uint64_t));
  for (i = b->last[k]; i >= b->first[k]; i--) {
    RmInst *in = &m->code[i];
    int regs[40];
    int n = rm_defs(in, regs);
    int j;
    int needed = rm_has_effect(in) || n == 0;
    for (j = 0; j < n && !needed; j++) {
      needed = !rm_is_vreg(regs[j]) && !rm_in_pool(regs[j]);
      needed = needed || rm_bit(live, rm_node(regs[j]));
    }
    if (in->kind == RM_MV && in->rd == in->rs1) {
      needed = 0;
    }
    if (!needed) {
      in->flags |= RM_F_DEAD;
      changed = 1;
      continue;
    }
    rm_live_step(in, live);
  }
  return changed;
}

static int rm_dead_code(RmFunc *m, int *changed) {
  RmBlocks b;
  RmLive L;
  uint64_t *live;
  int k;
  *changed = 0;
  if (!rm_blocks_build(m, &b)) {
    return 0;
  }
  if (!rm_live_build(m, &b, &L)) {
    rm_blocks_free(&b);
    return 0;
  }
  live = malloc((L.words ? L.words : 1) * sizeof(uint64_t));
  for (k = 0; live && k < b.count; k++) {
    *changed |= rm_dead_in_block(m, &b, &L, k, live);
  }
  free(live);
  rm_live_free(&L);
  rm_blocks_free(&b);
  rm_compact(m);
  return 1;
}

static int rm_offset_of(const RmFunc *m, const RmDefs *d, int reg, int other,
                        int at) {
  const RmInst *def = rm_single_def(d, reg);
  int from;
  int i;
  if (!def || def->kind != RM_OP || def->op != RISCV_OP_ADDI ||
      def->imm == 0 || def->rs1 != other || other == reg ||
      !rm_is_vreg(other)) {
    return 0;
  }
  from = d->def_at[reg - RM_VREG0];
  if (from >= at) {
    return 0;
  }
  for (i = from + 1; i < at; i++) {
    const RmInst *in = &m->code[i];
    int regs[40];
    int k = rm_defs(in, regs);
    int j;
    if (in->flags & RM_F_DEAD) {
      continue;
    }
    if (in->kind == RM_LABEL || rm_ends_block(in)) {
      return 0;
    }
    for (j = 0; j < k; j++) {
      if (regs[j] == other) {
        return 0;
      }
    }
  }
  return 1;
}

static int rm_fold_offset_branches(RmFunc *m, RmDefs *d) {
  int i;
  int changed = 0;
  for (i = 0; i < m->count; i++) {
    RmInst *in = &m->code[i];
    if (in->kind != RM_BRANCH || (in->flags & RM_F_DEAD) ||
        (in->op != RISCV_OP_BEQ && in->op != RISCV_OP_BNE) ||
        !(rm_offset_of(m, d, in->rs2, in->rs1, i) ||
          rm_offset_of(m, d, in->rs1, in->rs2, i))) {
      continue;
    }
    if (in->op == RISCV_OP_BEQ) {
      in->flags |= RM_F_DEAD;
    } else {
      in->kind = RM_JUMP;
      in->op = 0;
      in->rs1 = RM_NONE;
      in->rs2 = RM_NONE;
    }
    changed = 1;
  }
  return changed;
}

int rm_drop_offset_branches(RmFunc *m) {
  RmDefs d;
  int changed;
  if (!rm_defs_build(m, &d)) {
    return 0;
  }
  changed = rm_fold_offset_branches(m, &d);
  rm_defs_free(&d);
  if (changed) {
    rm_compact(m);
  }
  return changed;
}

static int rm_fold_round(RmFunc *m, int *changed) {
  RmDefs d;
  if (!rm_defs_build(m, &d)) {
    return 0;
  }
  *changed = rm_fold_def_moves(m, &d);
  rm_compact(m);
  rm_defs_free(&d);
  if (!rm_defs_build(m, &d)) {
    return 0;
  }
  *changed |= rm_fold_constant_moves(m, &d);
  *changed |= rm_fold_extensions(m, &d);
  *changed |= rm_trim_extensions(m, &d);
  *changed |= rm_fold_immediates(m, &d);
  *changed |= rm_fold_addresses(m, &d);
  rm_defs_free(&d);
  return !m->failed;
}

int rm_cleanup_light(RmFunc *m) {
  int round;
  int changed = 1;
  for (round = 0; round < 3 && changed; round++) {
    changed = rm_local_offsets(m);
    changed |= rm_drop_unused(m);
    rm_work(m, m->count);
  }
  return !m->failed;
}

int rm_cleanup(RmFunc *m) {
  int round;
  int changed = 1;
  for (round = 0; round < 8 && changed && !m->exhausted; round++) {
    int dead = 0;
    rm_work(m, m->count * (int64_t)(RM_WORK_CLEANUP_ROUND +
                                    (m->nvreg - RM_VREG0) / 256));
    if (!rm_fold_round(m, &changed)) {
      return 0;
    }
    changed |= rm_local_offsets(m);
    changed |= rm_simplify_jumps(m);
    if (!rm_dead_code(m, &dead)) {
      return 0;
    }
    changed |= dead;
    dead = rm_adce(m);
    if (dead < 0) {
      return 0;
    }
    changed |= dead;
  }
  return 1;
}

int rm_optimize(RmFunc *m, const RmStrategy *st) {
  m->thrifty = st ? st->thrifty : 0;
  if (!rm_zero_undefined(m) || !rm_rotate_loops(m)) {
    return 0;
  }
  rm_set_graph_form(st && st->graph);
  if (!rm_verify(m, "zero-undefined", RM_V_DEFS)) {
    return 0;
  }
  if (!rm_cleanup(m) || (st && st->graph && !rm_graph_early(m)) ||
      !rm_improve(m) || (st && st->graph && !rm_graph_late(m))) {
    rm_set_graph_form(0);
    return 0;
  }
  rm_set_graph_form(0);
  if (!rm_pass_skipped("layout") && rm_place_blocks(m)) {
    rm_pass_changed("layout");
  }
  rm_settle(m);
  if (!rm_pass_skipped("chains") && rm_place_chains(m)) {
    rm_pass_changed("chains");
  }
  if (!rm_pass_skipped("pool") && rm_pool_constants(m)) {
    rm_pass_changed("pool");
  }
  if (rm_zero_runs(m) == 2) {
    int dead = 0;
    if (!rm_dead_code(m, &dead)) {
      return 0;
    }
  }
  return !m->failed && rm_renumber(m) && rm_verify(m, "passes", RM_V_DEFS);
}
