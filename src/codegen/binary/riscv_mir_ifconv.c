#include "codegen/binary/riscv_mir_opt.h"

#include <stdlib.h>
#include <string.h>

#define RM_ARM_LIMIT 12
#define RM_SPECULATE_BOTH 4
#define RM_SPECULATE_FIRST 2
#define RM_TAIL_SIZE 4

typedef struct {
  int branch;
  int jump;
  int other;
  int join;
} RmDiamond;

typedef struct {
  RmFunc *m;
  RmBlocks b;
  RmLive L;
  int *refs;
} RmIfs;

static void rm_ifs_free(RmIfs *s) {
  rm_live_free(&s->L);
  rm_blocks_free(&s->b);
  free(s->refs);
  memset(s, 0, sizeof(*s));
}

static int rm_ifs_build(RmIfs *s, RmFunc *m) {
  int i;
  memset(s, 0, sizeof(*s));
  s->m = m;
  if (!rm_blocks_build(m, &s->b)) {
    return 0;
  }
  if (!rm_live_build(m, &s->b, &s->L)) {
    rm_blocks_free(&s->b);
    return 0;
  }
  s->refs = calloc((size_t)m->nlabel + 1, sizeof(int));
  if (!s->refs) {
    rm_ifs_free(s);
    return 0;
  }
  for (i = 0; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    if (in->kind == RM_JUMP || in->kind == RM_BRANCH) {
      s->refs[in->obj]++;
    }
  }
  return 1;
}

static int rm_live_into(const RmIfs *s, int at, int reg) {
  int block = s->b.block_of[at];
  if (!rm_is_vreg(reg)) {
    return 1;
  }
  return rm_bit(s->L.in + (size_t)block * s->L.words, rm_node(reg));
}

static int rm_plain_run(const RmFunc *m, int from) {
  int i = from;
  while (i < m->count && i - from <= RM_ARM_LIMIT) {
    const RmInst *in = &m->code[i];
    if (in->kind == RM_LABEL || rm_ends_block(in) || in->kind == RM_CALL ||
        in->kind == RM_ENTRY) {
      return i;
    }
    i++;
  }
  return -1;
}

static int rm_find_diamond(const RmIfs *s, int at, RmDiamond *d) {
  const RmFunc *m = s->m;
  const RmInst *br = &m->code[at];
  int end;
  if (br->kind != RM_BRANCH) {
    return 0;
  }
  d->branch = at;
  d->jump = rm_plain_run(m, at + 1);
  if (d->jump < 0 || m->code[d->jump].kind != RM_JUMP ||
      d->jump + 1 >= m->count) {
    return 0;
  }
  d->other = d->jump + 1;
  if (m->code[d->other].kind != RM_LABEL ||
      m->code[d->other].obj != br->obj || s->refs[br->obj] != 1) {
    return 0;
  }
  end = rm_plain_run(m, d->other + 1);
  if (end < 0 || m->code[end].kind != RM_LABEL ||
      m->code[end].obj != m->code[d->jump].obj) {
    return 0;
  }
  d->join = end;
  return 1;
}

static int rm_same_compute(const RmInst *a, const RmInst *b) {
  return rm_pure_value(a) && rm_pure_value(b) && a->kind == b->kind &&
         a->op == b->op && a->width == b->width && a->flags == b->flags &&
         a->rs1 == b->rs1 && a->rs2 == b->rs2 && a->imm == b->imm &&
         a->obj == b->obj && a->sym == b->sym;
}

static int rm_hoist_prefix(RmIfs *s, const RmDiamond *d) {
  RmFunc *m = s->m;
  RmInst *br = &m->code[d->branch];
  RmInst *a = &m->code[d->branch + 1];
  RmInst *b = &m->code[d->other + 1];
  RmInst moved;
  if (d->branch + 1 >= d->jump || d->other + 1 >= d->join ||
      !rm_same_compute(a, b) || a->rd == br->rs1 || a->rd == br->rs2) {
    return 0;
  }
  if (a->rd != b->rd && rm_live_into(s, d->other, a->rd)) {
    return 0;
  }
  moved = *a;
  if (a->rd == b->rd) {
    b->flags |= RM_F_DEAD;
  } else {
    rm_fill(b, RM_MV, RISCV_OP_INVALID, b->rd, moved.rd, RM_NONE, 0, RM_NONE);
  }
  *a = *br;
  *br = moved;
  return 1;
}

static int rm_reads_before_write(const RmFunc *m, int from, int to, int reg);

static RiscvOp rm_bitwise_imm(int op) {
  switch (op) {
  case RISCV_OP_XOR:
  case RISCV_OP_XORI:
    return RISCV_OP_XORI;
  case RISCV_OP_OR:
  case RISCV_OP_ORI:
    return RISCV_OP_ORI;
  case RISCV_OP_AND:
  case RISCV_OP_ANDI:
    return RISCV_OP_ANDI;
  default:
    return RISCV_OP_INVALID;
  }
}

static RiscvOp rm_bitwise_reg(RiscvOp imm) {
  return imm == RISCV_OP_XORI  ? RISCV_OP_XOR
         : imm == RISCV_OP_ORI ? RISCV_OP_OR
                               : RISCV_OP_AND;
}

static int rm_bitwise_constant(const RmDefs *d, const RmInst *in,
                               int64_t *value) {
  const RmInst *def;
  if (in->op == RISCV_OP_XORI || in->op == RISCV_OP_ORI ||
      in->op == RISCV_OP_ANDI) {
    *value = in->imm;
    return 1;
  }
  def = rm_single_def(d, in->rs2);
  if (!def || def->kind != RM_LI) {
    return 0;
  }
  *value = def->imm;
  return 1;
}

static int rm_commute_into(RmIfs *s, const RmDefs *d, int x0, int y0, int x1,
                           int y1, int join) {
  RmFunc *m = s->m;
  RmInst *op = &m->code[x0];
  RmInst *shift = &m->code[x0 + 1];
  const RmInst *other = &m->code[y0];
  RiscvOp form = op->kind == RM_OP ? rm_bitwise_imm(op->op) : RISCV_OP_INVALID;
  int64_t c = 0;
  int t = op->rd;
  int src = op->rs1;
  int out = shift->rd;
  int k;
  if (x0 + 2 > x1 || y0 >= y1 || form == RISCV_OP_INVALID ||
      !rm_is_vreg(t) || !rm_is_vreg(src) || t == src ||
      rm_reads_before_write(m, x0 + 2, x1, t) ||
      rm_live_into(s, join, t) ||
      shift->kind != RM_OP || shift->op != RISCV_OP_SRLI || shift->rs1 != t ||
      other->kind != RM_OP || other->op != RISCV_OP_SRLI ||
      other->rs1 != src || other->imm != shift->imm ||
      !rm_bitwise_constant(d, op, &c)) {
    return 0;
  }
  c = m->xlen == 32 ? (int64_t)(int32_t)((uint32_t)c >> shift->imm)
                    : (int64_t)((uint64_t)c >> shift->imm);
  k = shift->imm;
  rm_fill(op, RM_OP, RISCV_OP_SRLI, t, src, RM_NONE, k, RM_NONE);
  if (c >= -2048 && c <= 2047) {
    rm_fill(shift, RM_OP, form, out, t, RM_NONE, c, RM_NONE);
    return 1;
  }
  {
    int r = rm_vreg(m);
    RmInst li;
    if (r == RM_NONE) {
      return 0;
    }
    rm_fill(shift, RM_OP, rm_bitwise_reg(form), out, t, r, 0, RM_NONE);
    rm_fill(&li, RM_LI, RISCV_OP_INVALID, r, RM_NONE, RM_NONE, c, RM_NONE);
    return rm_insert(m, x0 + 1, &li);
  }
}

static int rm_commute_shift(RmIfs *s, const RmDefs *d, const RmDiamond *dm) {
  int a0 = dm->branch + 1;
  int b0 = dm->other + 1;
  if (rm_pass_skipped("commute")) {
    return 0;
  }
  return rm_commute_into(s, d, a0, b0, dm->jump, dm->join, dm->join) ||
         rm_commute_into(s, d, b0, a0, dm->join, dm->jump, dm->join);
}

static int rm_arm_weight(const RmFunc *m, int from, int to) {
  int weight = 0;
  int i;
  for (i = from; i < to; i++) {
    const RmInst *in = &m->code[i];
    if (!rm_pure_value(in)) {
      return 1000;
    }
    if (in->kind == RM_MV) {
      weight += 1;
    } else if (in->kind == RM_OP && in->op >= RISCV_OP_MUL &&
               in->op <= RISCV_OP_REMUW) {
      weight += 1000;
    } else {
      weight += 2;
    }
  }
  return weight;
}

static int rm_arm_defines(const RmFunc *m, int from, int to, int reg) {
  int i;
  for (i = from; i < to; i++) {
    if (m->code[i].rd == reg && rm_pure_value(&m->code[i])) {
      return 1;
    }
  }
  return 0;
}

static int rm_reads_before_write(const RmFunc *m, int from, int to, int reg) {
  int i;
  for (i = from; i < to; i++) {
    const RmInst *in = &m->code[i];
    int regs[40];
    int n = rm_uses(in, regs);
    int k;
    for (k = 0; k < n; k++) {
      if (regs[k] == reg) {
        return 1;
      }
    }
    n = rm_defs(in, regs);
    for (k = 0; k < n; k++) {
      if (regs[k] == reg) {
        return 0;
      }
    }
  }
  return 0;
}

static int rm_can_speculate(const RmIfs *s, const RmDiamond *d, int from,
                            int to, int other_from, int other_to) {
  const RmFunc *m = s->m;
  const RmInst *br = &m->code[d->branch];
  int i;
  for (i = from; i < to; i++) {
    int reg = m->code[i].rd;
    if (!rm_pure_value(&m->code[i]) || reg == br->rs1 || reg == br->rs2 ||
        rm_reads_before_write(m, other_from, other_to, reg)) {
      return 0;
    }
    if (!rm_arm_defines(m, other_from, other_to, reg) &&
        rm_live_into(s, d->join, reg)) {
      return 0;
    }
  }
  return to > from;
}

static void rm_rebuild_diamond(RmFunc *m, const RmDiamond *d, int first_from,
                               int first_to, int rest_from, int rest_to,
                               int invert) {
  RmInst *out = malloc((size_t)(d->join - d->branch + 1) * sizeof(*out));
  RmInst br = m->code[d->branch];
  int n = 0;
  int i;
  if (!out) {
    m->failed = 1;
    return;
  }
  for (i = first_from; i < first_to; i++) {
    out[n++] = m->code[i];
  }
  if (invert) {
    br.op = (unsigned char)rm_invert((RiscvOp)br.op);
  }
  br.obj = m->code[d->join].obj;
  out[n++] = br;
  for (i = rest_from; i < rest_to; i++) {
    out[n++] = m->code[i];
  }
  for (i = 0; i < n; i++) {
    m->code[d->branch + i] = out[i];
  }
  for (i = d->branch + n; i < d->join; i++) {
    m->code[i].flags |= RM_F_DEAD;
  }
  free(out);
}

static int rm_join_closes_loop(const RmFunc *m, int join) {
  int size = 0;
  int i;
  int j;
  for (i = join; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    if (in->kind == RM_LABEL) {
      continue;
    }
    if (++size > RM_TAIL_SIZE || in->kind == RM_CALL || in->kind == RM_JUMP ||
        in->kind == RM_RET) {
      return 0;
    }
    if (in->kind == RM_BRANCH) {
      for (j = i - 1; j >= 0; j--) {
        if (m->code[j].kind == RM_LABEL && m->code[j].obj == in->obj) {
          return 1;
        }
      }
      return 0;
    }
  }
  return 0;
}

static int rm_speculate_arm(RmIfs *s, const RmDiamond *d) {
  RmFunc *m = s->m;
  int a0 = d->branch + 1;
  int a1 = d->jump;
  int b0 = d->other + 1;
  int b1 = d->join;
  if (!m->thrifty && rm_join_closes_loop(m, d->join)) {
    return 0;
  }
  if (rm_arm_weight(m, b0, b1) <= RM_SPECULATE_BOTH &&
      rm_can_speculate(s, d, b0, b1, a0, a1)) {
    rm_rebuild_diamond(m, d, b0, b1, a0, a1, 0);
    return 1;
  }
  if (rm_arm_weight(m, a0, a1) <= RM_SPECULATE_FIRST &&
      rm_can_speculate(s, d, a0, a1, b0, b1)) {
    rm_rebuild_diamond(m, d, a0, a1, b0, b1, 1);
    return 1;
  }
  return 0;
}

static int rm_flag_def(const RmInst *def) {
  if (def->kind != RM_OP) {
    return 0;
  }
  switch (def->op) {
  case RISCV_OP_SLT:
  case RISCV_OP_SLTU:
  case RISCV_OP_SLTI:
  case RISCV_OP_SLTIU:
    return 1;
  case RISCV_OP_ANDI:
    return def->imm == 1;
  default:
    return 0;
  }
}

static int rm_is_flag(const RmFunc *m, const RmDefs *d, int at, int reg) {
  const RmInst *def = rm_single_def(d, reg);
  int i;
  for (i = at - 1; !def && i >= 0; i--) {
    const RmInst *in = &m->code[i];
    if (in->kind == RM_LABEL || rm_ends_block(in) || in->kind == RM_CALL) {
      break;
    }
    if (in->rd == reg && rm_pure_value(in)) {
      def = in;
    }
  }
  return def && rm_flag_def(def);
}

static RiscvOp rm_flag_form(const RmInst *in) {
  if (in->kind != RM_OP || !rm_is_vreg(in->rd) || !rm_is_vreg(in->rs1)) {
    return RISCV_OP_INVALID;
  }
  switch (in->op) {
  case RISCV_OP_ADDI:
    return in->imm == 1 ? RISCV_OP_ADD
                        : in->imm == -1 ? RISCV_OP_SUB : RISCV_OP_INVALID;
  case RISCV_OP_ADDIW:
    return in->imm == 1 ? RISCV_OP_ADDW
                        : in->imm == -1 ? RISCV_OP_SUBW : RISCV_OP_INVALID;
  case RISCV_OP_XORI:
    return in->imm == 1 ? RISCV_OP_XOR : RISCV_OP_INVALID;
  case RISCV_OP_ORI:
    return in->imm == 1 ? RISCV_OP_OR : RISCV_OP_INVALID;
  default:
    return RISCV_OP_INVALID;
  }
}

static int rm_add_flag(RmIfs *s, const RmDefs *d, int at) {
  RmFunc *m = s->m;
  RmInst *br = &m->code[at];
  RmInst *arm = at + 2 < m->count ? &m->code[at + 1] : NULL;
  RiscvOp op;
  if (br->kind != RM_BRANCH || br->op != RISCV_OP_BEQ ||
      br->rs2 != RISCV_ZERO || !arm || m->code[at + 2].kind != RM_LABEL ||
      m->code[at + 2].obj != br->obj || !rm_is_flag(m, d, at, br->rs1)) {
    return 0;
  }
  op = rm_flag_form(arm);
  if (op == RISCV_OP_INVALID || arm->rd == br->rs1 || arm->rs1 == br->rs1) {
    return 0;
  }
  if (arm->rd != arm->rs1) {
    RmInst *set = at > 0 ? &m->code[at - 1] : NULL;
    if (!set || set->kind != RM_MV || set->rd != arm->rd ||
        set->rs1 != arm->rs1) {
      return 0;
    }
    set->flags |= RM_F_DEAD;
  }
  arm->op = (unsigned char)op;
  arm->rs2 = br->rs1;
  arm->imm = 0;
  br->flags |= RM_F_DEAD;
  return 1;
}

static int rm_writes(const RmInst *in, int reg) {
  int regs[40];
  int k = rm_defs(in, regs);
  int j;
  for (j = 0; j < k; j++) {
    if (regs[j] == reg) {
      return 1;
    }
  }
  return 0;
}

static int rm_block_def(const RmFunc *m, int at, int reg) {
  int i;
  for (i = at - 1; i >= 0; i--) {
    const RmInst *in = &m->code[i];
    if (in->flags & RM_F_DEAD) {
      continue;
    }
    if (in->kind == RM_LABEL || rm_ends_block(in)) {
      return -1;
    }
    if (rm_writes(in, reg)) {
      return in->kind == RM_OP && rm_pure_value(in) ? i : -1;
    }
  }
  return -1;
}

static int rm_kept_between(const RmFunc *m, int from, int to, int reg) {
  int i;
  for (i = from + 1; i < to; i++) {
    if (!(m->code[i].flags & RM_F_DEAD) && rm_writes(&m->code[i], reg)) {
      return 0;
    }
  }
  return 1;
}

static int rm_negated_flag(const RmFunc *m, int at, int reg) {
  int def = rm_block_def(m, at, reg);
  const RmInst *in;
  int src;
  if (def < 0) {
    return -1;
  }
  in = &m->code[def];
  if (in->imm != 1 || !rm_is_vreg(in->rs1) || in->rd == in->rs1 ||
      !rm_kept_between(m, def, at, in->rs1)) {
    return -1;
  }
  if (in->op == RISCV_OP_SLTIU) {
    return in->rs1;
  }
  if (in->op != RISCV_OP_XORI) {
    return -1;
  }
  src = rm_block_def(m, def, in->rs1);
  return src >= 0 && rm_flag_def(&m->code[src]) ? in->rs1 : -1;
}

int rm_fold_flag_branches(RmFunc *m) {
  int changed = 0;
  int i;
  for (i = 0; i < m->count; i++) {
    RmInst *br = &m->code[i];
    int reg;
    if (br->kind != RM_BRANCH || (br->flags & RM_F_DEAD) ||
        (br->op != RISCV_OP_BEQ && br->op != RISCV_OP_BNE) ||
        br->rs2 != RISCV_ZERO || !rm_is_vreg(br->rs1)) {
      continue;
    }
    reg = rm_negated_flag(m, i, br->rs1);
    if (reg < 0) {
      continue;
    }
    br->rs1 = reg;
    br->op = (unsigned char)rm_invert((RiscvOp)br->op);
    changed = 1;
    i--;
  }
  return changed;
}

static int rm_convert_round(RmFunc *m) {
  RmIfs s;
  RmDefs d;
  int changed = 0;
  int i;
  if (!rm_ifs_build(&s, m)) {
    return 0;
  }
  if (!rm_defs_build(m, &d)) {
    rm_ifs_free(&s);
    return 0;
  }
  for (i = 0; i < m->count && !changed; i++) {
    RmDiamond dm;
    if (m->code[i].kind != RM_BRANCH) {
      continue;
    }
    if (rm_add_flag(&s, &d, i)) {
      changed = 1;
    } else if (rm_find_diamond(&s, i, &dm)) {
      changed = rm_hoist_prefix(&s, &dm) || rm_commute_shift(&s, &d, &dm) ||
                rm_speculate_arm(&s, &dm);
    }
  }
  rm_defs_free(&d);
  rm_ifs_free(&s);
  rm_compact(m);
  return changed;
}

int rm_convert_branches(RmFunc *m) {
  int changed = 0;
  int rounds = 0;
  while (rounds++ < 256 && !m->failed && rm_convert_round(m)) {
    rm_simplify_jumps(m);
    changed = 1;
  }
  rounds = 0;
  while (changed && rounds++ < 16 && !m->failed && rm_merge_constants(m)) {
  }
  return changed;
}
