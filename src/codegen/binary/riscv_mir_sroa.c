#include "codegen/binary/riscv_mir_opt.h"

#include <stdlib.h>
#include <string.h>

#define RM_AGG_BYTES 256
#define RM_AGG_FIELDS 16
#define RM_PIECES 16
#define RM_ALIGN_DEPTH 8

typedef struct {
  int reg;
  int offset;
  int size;
} RmPiece;

typedef struct {
  RmFunc *m;
  RmDefs d;
  RmBlocks b;
  int word;
  int nv;
  unsigned char *ok;
  int *base;
  unsigned char *cut;
  int *field;
  long *gain;
  int *load_at;
  int *store_uses;
  int *snap;
  int *snap_count;
  RmPiece *pieces;
  int npieces;
  int piece_cap;
  RmInst *out;
  int n;
  int cap;
  int failed;
} RmSroa;

int rm_drop_unreachable(RmFunc *m) {
  RmBlocks b;
  unsigned char *seen;
  int *stack;
  int depth = 0;
  int changed = 0;
  int i;
  if (m->count == 0 || !rm_blocks_build(m, &b)) {
    return 0;
  }
  seen = calloc((size_t)b.count + 1, 1);
  stack = malloc(((size_t)b.count + 1) * sizeof(int));
  if (seen && stack) {
    seen[0] = 1;
    stack[depth++] = 0;
  }
  while (depth > 0) {
    int k = stack[--depth];
    int j;
    for (j = 0; j < 2; j++) {
      int t = b.succ[k][j];
      if (t >= 0 && !seen[t]) {
        seen[t] = 1;
        stack[depth++] = t;
      }
    }
  }
  for (i = 0; seen && stack && i < m->count; i++) {
    if (!seen[b.block_of[i]]) {
      m->code[i].flags |= RM_F_DEAD;
      changed = 1;
    }
  }
  free(seen);
  free(stack);
  rm_blocks_free(&b);
  rm_compact(m);
  return changed;
}

static int rm_trailing_zeros(int64_t value) {
  int n = 0;
  if (value == 0) {
    return 64;
  }
  while (!((uint64_t)value & 1u)) {
    value = (int64_t)((uint64_t)value >> 1);
    n++;
  }
  return n;
}

static int rm_min(int a, int b) { return a < b ? a : b; }

static int rm_max(int a, int b) { return a > b ? a : b; }

static int rm_low_zeros(const RmFunc *m, const RmDefs *d, int reg, int depth);

static int rm_low_zeros_op(const RmFunc *m, const RmDefs *d, const RmInst *in,
                           int depth) {
  int a = rm_low_zeros(m, d, in->rs1, depth + 1);
  int b;
  switch (in->op) {
  case RISCV_OP_SLLI:
    return rm_min(64, a + (int)in->imm);
  case RISCV_OP_ADDI:
  case RISCV_OP_ORI:
  case RISCV_OP_XORI:
    return rm_min(a, rm_trailing_zeros(in->imm));
  case RISCV_OP_ANDI:
    return rm_max(a, rm_trailing_zeros(in->imm));
  case RISCV_OP_ADD:
  case RISCV_OP_SUB:
  case RISCV_OP_OR:
  case RISCV_OP_XOR:
    b = rm_low_zeros(m, d, in->rs2, depth + 1);
    return rm_min(a, b);
  case RISCV_OP_AND:
    b = rm_low_zeros(m, d, in->rs2, depth + 1);
    return rm_max(a, b);
  default:
    return 0;
  }
}

static int rm_low_zeros(const RmFunc *m, const RmDefs *d, int reg,
                        int depth) {
  const RmInst *def;
  int align;
  if (reg == RISCV_ZERO) {
    return 64;
  }
  def = depth < RM_ALIGN_DEPTH ? rm_single_def(d, reg) : NULL;
  if (!def) {
    return 0;
  }
  switch (def->kind) {
  case RM_FRAME:
    align = m->objs[def->obj].align;
    return rm_min(rm_trailing_zeros(align > 16 ? 16 : align),
                  rm_trailing_zeros(def->imm));
  case RM_LI:
    return rm_trailing_zeros(def->imm);
  case RM_MV:
    return rm_low_zeros(m, d, def->rs1, depth + 1);
  case RM_OP:
    return rm_low_zeros_op(m, d, def, depth);
  default:
    return 0;
  }
}

static int rm_mask_bits(int64_t mask) {
  int bits = 0;
  if (mask <= 0 || mask > 15 || (mask & (mask + 1)) != 0) {
    return 0;
  }
  while (mask) {
    bits++;
    mask >>= 1;
  }
  return bits;
}

static int rm_fold_low_mask(RmFunc *m, const RmDefs *d, RmInst *in) {
  int bits = rm_mask_bits(in->imm);
  const RmInst *src;
  if (!bits) {
    return 0;
  }
  if (rm_low_zeros(m, d, in->rs1, 0) >= bits) {
    rm_fill(in, RM_LI, RISCV_OP_INVALID, in->rd, RM_NONE, RM_NONE, 0, RM_NONE);
    return 1;
  }
  src = rm_single_def(d, in->rs1);
  if (!src || src->kind != RM_OP ||
      (src->op != RISCV_OP_OR && src->op != RISCV_OP_ADD &&
       src->op != RISCV_OP_XOR)) {
    return 0;
  }
  if (rm_low_zeros(m, d, src->rs1, 0) >= bits && rm_single_def(d, src->rs2)) {
    in->rs1 = src->rs2;
    return 1;
  }
  if (rm_low_zeros(m, d, src->rs2, 0) >= bits && rm_single_def(d, src->rs1)) {
    in->rs1 = src->rs1;
    return 1;
  }
  return 0;
}

static int rm_known_constant(const RmFunc *m, const RmDefs *d, int reg,
                             int64_t *value) {
  const RmInst *def = rm_single_def(d, reg);
  if (reg == RISCV_ZERO) {
    *value = 0;
    return 1;
  }
  if (!def || def->kind != RM_LI) {
    return 0;
  }
  *value = m->xlen == 32 ? (int64_t)(int32_t)def->imm : def->imm;
  return 1;
}

static int rm_branch_holds(RiscvOp op, int64_t a, int64_t b) {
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

static int rm_fold_known_branches(RmFunc *m) {
  RmDefs d;
  int changed = 0;
  int i;
  if (!rm_defs_build(m, &d)) {
    return 0;
  }
  for (i = 0; i < m->count; i++) {
    RmInst *in = &m->code[i];
    int64_t a;
    int64_t b;
    if (in->kind != RM_BRANCH || !rm_known_constant(m, &d, in->rs1, &a) ||
        !rm_known_constant(m, &d, in->rs2, &b)) {
      continue;
    }
    if (rm_branch_holds((RiscvOp)in->op, a, b)) {
      rm_fill(in, RM_JUMP, RISCV_OP_INVALID, RM_NONE, RM_NONE, RM_NONE, 0,
              in->obj);
    } else {
      in->flags |= RM_F_DEAD;
    }
    changed = 1;
  }
  rm_defs_free(&d);
  rm_compact(m);
  return changed;
}

static int rm_fold_alignment(RmFunc *m) {
  RmDefs d;
  int changed = 0;
  int i;
  if (!rm_defs_build(m, &d)) {
    return 0;
  }
  for (i = 0; i < m->count; i++) {
    RmInst *in = &m->code[i];
    if (in->kind == RM_OP && in->op == RISCV_OP_ANDI && rm_is_vreg(in->rd)) {
      changed |= rm_fold_low_mask(m, &d, in);
    }
  }
  rm_defs_free(&d);
  if (changed && rm_fold_known_branches(m)) {
    rm_drop_unreachable(m);
  }
  return changed;
}

static int rm_access_width(const RmInst *in, int *store) {
  if (in->kind != RM_OP) {
    return 0;
  }
  *store = 0;
  switch (in->op) {
  case RISCV_OP_SB:
    *store = 1;
    return 1;
  case RISCV_OP_LB:
  case RISCV_OP_LBU:
    return 1;
  case RISCV_OP_SH:
    *store = 1;
    return 2;
  case RISCV_OP_LH:
  case RISCV_OP_LHU:
    return 2;
  case RISCV_OP_SW:
    *store = 1;
    return 4;
  case RISCV_OP_LW:
  case RISCV_OP_LWU:
    return 4;
  case RISCV_OP_SD:
    *store = 1;
    return 8;
  case RISCV_OP_LD:
    return 8;
  default:
    return 0;
  }
}

static int rm_load_is_unsigned(const RmInst *in) {
  return in->op == RISCV_OP_LBU || in->op == RISCV_OP_LHU ||
         in->op == RISCV_OP_LWU;
}

static int rm_object_access(const RmSroa *s, const RmInst *in, int *store) {
  int w = rm_access_width(in, store);
  return w && in->obj >= 0 && s->ok[in->obj] ? w : 0;
}

static void rm_sroa_free(RmSroa *s) {
  rm_defs_free(&s->d);
  rm_blocks_free(&s->b);
  free(s->ok);
  free(s->base);
  free(s->cut);
  free(s->field);
  free(s->gain);
  free(s->load_at);
  free(s->store_uses);
  free(s->snap);
  free(s->snap_count);
  free(s->pieces);
}

static int rm_sroa_init(RmSroa *s, RmFunc *m) {
  int total = 0;
  int o;
  int i;
  memset(s, 0, sizeof(*s));
  s->m = m;
  s->word = m->xlen / 8;
  s->nv = m->nvreg - RM_VREG0;
  if (!rm_defs_build(m, &s->d)) {
    return 0;
  }
  if (!rm_blocks_build(m, &s->b)) {
    rm_defs_free(&s->d);
    memset(&s->d, 0, sizeof(s->d));
    return 0;
  }
  s->ok = calloc((size_t)m->nobj + 1, 1);
  s->base = calloc((size_t)m->nobj + 1, sizeof(int));
  s->gain = calloc((size_t)m->nobj + 1, sizeof(long));
  for (o = 0; s->ok && s->base && o < m->nobj; o++) {
    const RmObj *obj = &m->objs[o];
    s->base[o] = total;
    if (obj->kind == RM_OBJ_LOCAL && obj->size > 0 &&
        obj->size <= RM_AGG_BYTES) {
      s->ok[o] = 1;
      total += obj->size + 1;
    }
  }
  s->cut = calloc((size_t)total + 1, 1);
  s->field = malloc(((size_t)total + 1) * sizeof(int));
  s->load_at = malloc(((size_t)s->nv + 1) * sizeof(int));
  s->store_uses = calloc((size_t)s->nv + 1, sizeof(int));
  s->snap = malloc(((size_t)s->nv + 1) * sizeof(int));
  s->snap_count = calloc((size_t)s->nv + 1, sizeof(int));
  if (!s->ok || !s->base || !s->gain || !s->cut || !s->field ||
      !s->load_at || !s->store_uses || !s->snap || !s->snap_count) {
    rm_sroa_free(s);
    return 0;
  }
  for (i = 0; i <= total; i++) {
    s->field[i] = RM_NONE;
  }
  for (i = 0; i <= s->nv; i++) {
    s->load_at[i] = -1;
    s->snap[i] = -1;
  }
  return 1;
}

static void rm_sroa_other(RmSroa *s, const RmInst *in) {
  int store = 0;
  if (in->obj < 0 || in->obj >= s->m->nobj || in->kind == RM_LABEL ||
      in->kind == RM_JUMP || in->kind == RM_BRANCH ||
      rm_access_width(in, &store)) {
    return;
  }
  s->ok[in->obj] = 0;
}

static void rm_sroa_scan(RmSroa *s) {
  RmFunc *m = s->m;
  int o;
  int i;
  for (i = 0; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    int store = 0;
    int w;
    if (in->kind == RM_FRAME && in->obj >= 0) {
      s->ok[in->obj] = 0;
      continue;
    }
    w = rm_object_access(s, in, &store);
    if (!w) {
      rm_sroa_other(s, in);
      continue;
    }
    if ((in->flags & RM_F_VOLATILE) || in->imm < 0 ||
        in->imm + w > m->objs[in->obj].size) {
      s->ok[in->obj] = 0;
      continue;
    }
    if (store) {
      s->cut[s->base[in->obj] + in->imm] = 1;
      s->cut[s->base[in->obj] + in->imm + w] = 1;
    }
  }
  for (o = 0; o < m->nobj; o++) {
    if (s->ok[o]) {
      s->cut[s->base[o]] = 1;
      s->cut[s->base[o] + m->objs[o].size] = 1;
    }
  }
}

static void rm_sroa_loads(RmSroa *s) {
  RmFunc *m = s->m;
  int i;
  for (i = 0; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    int store = 0;
    int w = rm_object_access(s, in, &store);
    if (w && !store && rm_is_vreg(in->rd) &&
        s->d.defs[in->rd - RM_VREG0] == 1) {
      s->load_at[in->rd - RM_VREG0] = i;
    }
  }
  for (i = 0; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    int store = 0;
    int w = rm_access_width(in, &store);
    int at;
    if (!w || !store || !rm_is_vreg(in->rs2) || (in->flags & RM_F_VOLATILE) ||
        (in->obj < 0 && in->rs1 == in->rs2)) {
      continue;
    }
    at = s->load_at[in->rs2 - RM_VREG0];
    if (at >= 0 && rm_access_width(&m->code[at], &store) == w) {
      s->store_uses[in->rs2 - RM_VREG0]++;
    }
  }
}

static int rm_forwarded(const RmSroa *s, int reg) {
  int r = reg - RM_VREG0;
  if (!rm_is_vreg(reg) || r >= s->nv || s->load_at[r] < 0 ||
      !s->ok[s->m->code[s->load_at[r]].obj]) {
    return 0;
  }
  return s->d.uses[r] > 0 && s->d.uses[r] == s->store_uses[r];
}

static int rm_sroa_spread_cuts(RmSroa *s) {
  RmFunc *m = s->m;
  int changed = 0;
  int i;
  for (i = 0; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    const RmInst *load;
    int store = 0;
    int w = rm_object_access(s, in, &store);
    int k;
    if (!w || !store || !rm_forwarded(s, in->rs2)) {
      continue;
    }
    load = &m->code[s->load_at[in->rs2 - RM_VREG0]];
    for (k = 1; k < w; k++) {
      int from = s->base[load->obj] + (int)load->imm + k;
      int to = s->base[in->obj] + (int)in->imm + k;
      if (s->cut[from] && !s->cut[to]) {
        s->cut[to] = 1;
        changed = 1;
      }
    }
  }
  return changed;
}

static int rm_field_start(const RmSroa *s, int obj, int offset) {
  while (offset > 0 && !s->cut[s->base[obj] + offset]) {
    offset--;
  }
  return offset;
}

static int rm_field_end(const RmSroa *s, int obj, int offset) {
  int size = s->m->objs[obj].size;
  offset++;
  while (offset < size && !s->cut[s->base[obj] + offset]) {
    offset++;
  }
  return offset;
}

static int rm_field_size_ok(const RmSroa *s, int size) {
  return (size == 1 || size == 2 || size == 4 || size == 8) && size <= s->word;
}

static int rm_count_fields(const RmSroa *s, int obj, int offset, int w) {
  int at = rm_field_start(s, obj, offset);
  int n = 0;
  if (at != offset || !s->cut[s->base[obj] + offset + w]) {
    int end = rm_field_end(s, obj, at);
    return offset + w <= end && rm_field_size_ok(s, end - at) ? 0 : -1;
  }
  while (at < offset + w) {
    int end = rm_field_end(s, obj, at);
    if (!rm_field_size_ok(s, end - at)) {
      return -1;
    }
    at = end;
    n++;
  }
  return n;
}

static long rm_access_gain(const RmSroa *s, const RmInst *in, int store,
                           int w, int n) {
  if (store) {
    return in->rs2 == RISCV_ZERO || rm_forwarded(s, in->rs2) ? 2 - n
                                                             : 4 - 3 * n;
  }
  if (rm_forwarded(s, in->rd)) {
    return 4;
  }
  if (n == 0) {
    return 0;
  }
  if (n == 1) {
    return w < s->word ? 2 : 3;
  }
  return 8 - 6 * n;
}

static void rm_sroa_split_cost(RmSroa *s, const RmInst *in, long weight) {
  const RmInst *load;
  int store = 0;
  int w = rm_access_width(in, &store);
  int n;
  if (!w || !store || (in->obj >= 0 && s->ok[in->obj]) ||
      !rm_forwarded(s, in->rs2)) {
    return;
  }
  load = &s->m->code[s->load_at[in->rs2 - RM_VREG0]];
  n = rm_count_fields(s, load->obj, (int)load->imm, w);
  if (n > 1) {
    s->gain[load->obj] -= weight * (2 * n - 2);
  }
}

static int rm_sroa_price(RmSroa *s) {
  RmFunc *m = s->m;
  int dropped = 0;
  int o;
  int i;
  memset(s->gain, 0, ((size_t)m->nobj + 1) * sizeof(long));
  for (i = 0; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    int depth = s->b.depth[s->b.block_of[i]];
    long weight = 1L << (3 * (depth > 4 ? 4 : depth));
    int store = 0;
    int w = rm_object_access(s, in, &store);
    int n;
    rm_sroa_split_cost(s, in, weight);
    if (!w) {
      continue;
    }
    n = rm_count_fields(s, in->obj, (int)in->imm, w);
    if (n < 0) {
      s->ok[in->obj] = 0;
      dropped++;
      continue;
    }
    s->gain[in->obj] += weight * rm_access_gain(s, in, store, w, n);
  }
  for (o = 0; o < m->nobj; o++) {
    int fields = 0;
    int k;
    for (k = 1; s->ok[o] && k <= m->objs[o].size; k++) {
      fields += s->cut[s->base[o] + k];
    }
    if (s->ok[o] && (s->gain[o] <= 0 || fields > RM_AGG_FIELDS)) {
      s->ok[o] = 0;
      dropped++;
    }
  }
  return dropped;
}

static RmInst *rm_sroa_put(RmSroa *s, const RmInst *in) {
  if (s->n == s->cap) {
    int cap = s->cap * 2 + 64;
    RmInst *grown = realloc(s->out, (size_t)cap * sizeof(*grown));
    if (!grown) {
      s->failed = 1;
      return NULL;
    }
    s->out = grown;
    s->cap = cap;
  }
  s->out[s->n] = *in;
  return &s->out[s->n++];
}

static void rm_sroa_emit(RmSroa *s, RmKind kind, RiscvOp op, int rd, int rs1,
                         int64_t imm) {
  RmInst in;
  rm_fill(&in, kind, op, rd, rs1, RM_NONE, imm, RM_NONE);
  rm_sroa_put(s, &in);
}

static void rm_sroa_move(RmSroa *s, int rd, int rs) {
  if (rs == RISCV_ZERO) {
    rm_sroa_emit(s, RM_LI, RISCV_OP_INVALID, rd, RM_NONE, 0);
  } else if (rd != rs) {
    rm_sroa_emit(s, RM_MV, RISCV_OP_INVALID, rd, rs, 0);
  }
}

static void rm_sroa_extend(RmSroa *s, int rd, int rs, int bytes,
                           int is_unsigned) {
  RmInst in;
  if (rs == RISCV_ZERO || bytes >= s->word) {
    rm_sroa_move(s, rd, rs);
    return;
  }
  if (bytes == 1 || bytes == 2 || bytes == 4) {
    rm_fill(&in, RM_EXT, RISCV_OP_INVALID, rd, rs, RM_NONE, 0, RM_NONE);
    in.width = (unsigned char)bytes;
    in.flags = is_unsigned ? RM_F_UNSIGNED : 0;
    rm_sroa_put(s, &in);
    return;
  }
  rm_sroa_emit(s, RM_OP, RISCV_OP_SLLI, rd, rs, s->m->xlen - bytes * 8);
  rm_sroa_emit(s, RM_OP, is_unsigned ? RISCV_OP_SRLI : RISCV_OP_SRAI, rd, rd,
               s->m->xlen - bytes * 8);
}

static int rm_sroa_shift(RmSroa *s, RiscvOp op, int rs, int bytes) {
  int rd;
  if (bytes == 0) {
    return rs;
  }
  rd = rm_vreg(s->m);
  rm_sroa_emit(s, RM_OP, op, rd, rs, bytes * 8);
  return rd;
}

static int rm_sroa_gather(RmSroa *s, const RmPiece *p, int count, int from,
                          int size) {
  int acc = RM_NONE;
  int end = from + size;
  int k;
  for (k = 0; k < count; k++) {
    int lo = rm_max(p[k].offset, from);
    int hi = rm_min(p[k].offset + p[k].size, end);
    int part = p[k].reg;
    if (lo >= hi || part == RISCV_ZERO) {
      continue;
    }
    part = rm_sroa_shift(s, RISCV_OP_SRLI, part, lo - p[k].offset);
    if (hi < end) {
      int narrow = rm_vreg(s->m);
      rm_sroa_extend(s, narrow, part, hi - lo, 1);
      part = narrow;
    }
    part = rm_sroa_shift(s, RISCV_OP_SLLI, part, lo - from);
    if (acc != RM_NONE) {
      RmInst in;
      int joined = rm_vreg(s->m);
      rm_fill(&in, RM_OP, RISCV_OP_OR, joined, acc, part, 0, RM_NONE);
      rm_sroa_put(s, &in);
      part = joined;
    }
    acc = part;
  }
  return acc == RM_NONE ? RISCV_ZERO : acc;
}

static int rm_sroa_field(RmSroa *s, int obj, int offset) {
  int *slot = &s->field[s->base[obj] + offset];
  if (*slot == RM_NONE) {
    *slot = rm_vreg(s->m);
  }
  return *slot;
}

static int rm_sroa_pieces(RmSroa *s, int obj, int offset, int w,
                          RmPiece *out) {
  int at = rm_field_start(s, obj, offset);
  int n = 0;
  while (at < offset + w && n < RM_PIECES) {
    int end = rm_field_end(s, obj, at);
    out[n].reg = rm_sroa_field(s, obj, at);
    out[n].offset = at - offset;
    out[n].size = end - at;
    n++;
    at = end;
  }
  return n;
}

static int rm_sroa_keep(RmSroa *s, const RmPiece *p, int count) {
  int k;
  if (s->npieces + count > s->piece_cap) {
    int cap = s->piece_cap * 2 + 64;
    RmPiece *grown = realloc(s->pieces, (size_t)cap * sizeof(*grown));
    if (!grown) {
      s->failed = 1;
      return -1;
    }
    s->pieces = grown;
    s->piece_cap = cap;
  }
  for (k = 0; k < count; k++) {
    int held = rm_vreg(s->m);
    rm_sroa_move(s, held, p[k].reg);
    s->pieces[s->npieces + k] = p[k];
    s->pieces[s->npieces + k].reg = held;
  }
  s->npieces += count;
  return s->npieces - count;
}

static void rm_sroa_load(RmSroa *s, const RmInst *in, int w) {
  RmPiece p[RM_PIECES];
  int n = rm_sroa_pieces(s, in->obj, (int)in->imm, w, p);
  int value;
  if (rm_forwarded(s, in->rd)) {
    s->snap[in->rd - RM_VREG0] = rm_sroa_keep(s, p, n);
    s->snap_count[in->rd - RM_VREG0] = n;
    return;
  }
  value = rm_sroa_gather(s, p, n, 0, w);
  rm_sroa_extend(s, in->rd, value, w, rm_load_is_unsigned(in));
}

static int rm_sroa_source(const RmSroa *s, const RmInst *in, int w,
                          RmPiece *one, const RmPiece **p) {
  if (rm_is_vreg(in->rs2) && in->rs2 - RM_VREG0 < s->nv &&
      s->snap[in->rs2 - RM_VREG0] >= 0) {
    *p = &s->pieces[s->snap[in->rs2 - RM_VREG0]];
    return s->snap_count[in->rs2 - RM_VREG0];
  }
  one->reg = in->rs2;
  one->offset = 0;
  one->size = w;
  *p = one;
  return 1;
}

static void rm_sroa_store(RmSroa *s, const RmInst *in, int w) {
  RmPiece one;
  RmPiece to[RM_PIECES];
  const RmPiece *p;
  int count = rm_sroa_source(s, in, w, &one, &p);
  int n = rm_sroa_pieces(s, in->obj, (int)in->imm, w, to);
  int k;
  for (k = 0; k < n; k++) {
    int value = rm_sroa_gather(s, p, count, to[k].offset, to[k].size);
    rm_sroa_move(s, to[k].reg, value);
  }
}

static int rm_sroa_splits(const RmInst *in, const RmPiece *p, int count,
                          int w) {
  int k;
  for (k = 0; k < count; k++) {
    int64_t at = in->imm + p[k].offset;
    if (p[k].offset < 0 || p[k].offset + p[k].size > w) {
      return 0;
    }
    if (in->obj < 0 && (at < -2048 || at > 2047)) {
      return 0;
    }
  }
  return count > 1;
}

static void rm_sroa_outside_store(RmSroa *s, const RmInst *in, int w) {
  RmPiece one;
  const RmPiece *p;
  int count = rm_sroa_source(s, in, w, &one, &p);
  RmInst *put;
  int k;
  if (p == &one) {
    rm_sroa_put(s, in);
    return;
  }
  if (!rm_sroa_splits(in, p, count, w)) {
    int value = rm_sroa_gather(s, p, count, 0, w);
    put = rm_sroa_put(s, in);
    if (put) {
      put->rs2 = value;
    }
    return;
  }
  for (k = 0; k < count; k++) {
    put = rm_sroa_put(s, in);
    if (put) {
      put->op = (unsigned char)rv_store_op(p[k].size);
      put->rs2 = p[k].reg;
      put->imm = in->imm + p[k].offset;
    }
  }
}

static void rm_sroa_rewrite(RmSroa *s) {
  RmFunc *m = s->m;
  int count = m->count;
  int i;
  for (i = 0; i < count && !s->failed; i++) {
    RmInst in = m->code[i];
    int store = 0;
    int w = rm_access_width(&in, &store);
    if (w && in.obj >= 0 && s->ok[in.obj]) {
      if (store) {
        rm_sroa_store(s, &in, w);
      } else {
        rm_sroa_load(s, &in, w);
      }
    } else if (w && store) {
      rm_sroa_outside_store(s, &in, w);
    } else {
      rm_sroa_put(s, &in);
    }
  }
}

static int rm_sroa_any(const RmSroa *s) {
  int o;
  for (o = 0; o < s->m->nobj; o++) {
    if (s->ok[o]) {
      return 1;
    }
  }
  return 0;
}

static int rm_sroa_commit(RmSroa *s) {
  RmFunc *m = s->m;
  int o;
  if (s->failed || m->failed) {
    free(s->out);
    m->failed = 1;
    return 0;
  }
  free(m->code);
  m->code = s->out;
  m->count = s->n;
  m->cap = s->cap;
  for (o = 0; o < m->nobj; o++) {
    if (s->ok[o]) {
      m->objs[o].size = 0;
      m->objs[o].align = 1;
    }
  }
  return 1;
}

static int rm_split_objects(RmFunc *m) {
  RmSroa s;
  int rounds = 0;
  int changed = 0;
  if (m->nobj == 0 || !rm_sroa_init(&s, m)) {
    return 0;
  }
  rm_sroa_scan(&s);
  rm_sroa_loads(&s);
  while (rounds++ < 64 && rm_sroa_spread_cuts(&s)) {
  }
  while (rm_sroa_price(&s)) {
  }
  if (rm_sroa_any(&s)) {
    rm_sroa_rewrite(&s);
    changed = rm_sroa_commit(&s);
  }
  rm_sroa_free(&s);
  if (changed && !rm_zero_undefined(m)) {
    m->failed = 1;
  }
  return changed;
}

int rm_promote_objects(RmFunc *m) {
  int changed = rm_fold_alignment(m);
  if (changed && !rm_cleanup(m)) {
    m->failed = 1;
    return 1;
  }
  changed |= rm_split_objects(m);
  return changed;
}
