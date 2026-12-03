#include "codegen/binary/riscv_mir_opt.h"
#include "codegen/binary/riscv_mir_objective.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RM_CRC_SLOTS 48
#define RM_CRC_STEPS 4096
#define RM_CRC_DEPTH 4
#define RM_CRC_TABLES 64
#define RM_CRC_CHAIN 64
#define RM_CRC_SHORTEST 16

typedef struct {
  uint64_t col[64];
  uint64_t c;
} RmAff;

typedef struct {
  RmAff v[RM_CRC_SLOTS];
  unsigned char set[RM_CRC_SLOTS];
  unsigned char written[RM_CRC_SLOTS];
  unsigned char lost[RM_CRC_SLOTS];
} RmEnv;

typedef struct {
  RmFunc *m;
  const RmCfg *g;
  int loop;
  int bits;
  uint64_t mask;
  int *slot;
  int regs[RM_CRC_SLOTS];
  int nslot;
  int input;
  int *defs;
  int *single;
  int steps;
} RmCrc;

typedef struct {
  uint64_t entry[256];
  int count;
  int bytes;
  int load;
  char name[32];
} RmCrcTable;

static RmCrcTable g_rm_crc_tables[RM_CRC_TABLES];
static int g_rm_crc_count;

static int rm_aff_const(const RmCrc *c, const RmAff *a) {
  int i;
  for (i = 0; i < c->bits; i++) {
    if (a->col[i]) {
      return 0;
    }
  }
  return 1;
}

static void rm_aff_set_const(const RmCrc *c, RmAff *a, uint64_t k) {
  memset(a->col, 0, sizeof(a->col));
  a->c = k & c->mask;
}

static int rm_aff_bit(const RmCrc *c, const RmAff *a) {
  int i;
  if (a->c & ~(uint64_t)1) {
    return 0;
  }
  for (i = 0; i < c->bits; i++) {
    if (a->col[i] & ~(uint64_t)1) {
      return 0;
    }
  }
  return 1;
}

static int rm_crc_slot(RmCrc *c, int reg) {
  int r = reg - RM_VREG0;
  if (c->slot[r] >= 0) {
    return c->slot[r];
  }
  if (c->nslot == RM_CRC_SLOTS) {
    return -1;
  }
  c->regs[c->nslot] = reg;
  c->slot[r] = c->nslot;
  return c->nslot++;
}

static int rm_crc_const_of(const RmCrc *c, int reg, int64_t *k) {
  const RmInst *in;
  if (reg == RISCV_ZERO) {
    *k = 0;
    return 1;
  }
  if (!rm_is_vreg(reg) || c->defs[reg - RM_VREG0] != 1 ||
      c->single[reg - RM_VREG0] < 0) {
    return 0;
  }
  in = &c->m->code[c->single[reg - RM_VREG0]];
  if (in->kind != RM_LI) {
    return 0;
  }
  *k = in->imm;
  return 1;
}

static int rm_crc_entry(RmCrc *c, int reg, RmAff *out) {
  int pre = c->loop >= 0 ? c->g->loop_pre[c->loop] : -1;
  int64_t k;
  int i;
  if (rm_crc_const_of(c, reg, &k)) {
    rm_aff_set_const(c, out, (uint64_t)k);
    return 1;
  }
  for (i = pre >= 0 ? c->g->b.last[pre] : -1;
       pre >= 0 && i >= c->g->b.first[pre]; i--) {
    const RmInst *in = &c->m->code[i];
    int regs[40];
    int n = rm_defs(in, regs);
    int j;
    for (j = 0; j < n && regs[j] != reg; j++) {
    }
    if (j == n) {
      continue;
    }
    if (in->kind == RM_LI) {
      rm_aff_set_const(c, out, (uint64_t)in->imm);
      return 1;
    }
    if (in->kind == RM_MV && rm_crc_const_of(c, in->rs1, &k)) {
      rm_aff_set_const(c, out, (uint64_t)k);
      return 1;
    }
    break;
  }
  if (c->input != RM_NONE && c->input != reg) {
    return 0;
  }
  c->input = reg;
  memset(out->col, 0, sizeof(out->col));
  for (i = 0; i < c->bits; i++) {
    out->col[i] = (uint64_t)1 << i;
  }
  out->c = 0;
  return 1;
}

static int rm_crc_read(RmCrc *c, RmEnv *e, int reg, RmAff *out) {
  int s;
  if (reg == RISCV_ZERO) {
    rm_aff_set_const(c, out, 0);
    return 1;
  }
  if (!rm_is_vreg(reg) || (s = rm_crc_slot(c, reg)) < 0) {
    return 0;
  }
  if (e->lost[s]) {
    return 0;
  }
  if (!e->set[s]) {
    if (!rm_crc_entry(c, reg, &e->v[s])) {
      return 0;
    }
    e->set[s] = 1;
  }
  *out = e->v[s];
  return 1;
}

static int rm_crc_write(RmCrc *c, RmEnv *e, int reg, const RmAff *v) {
  int s = rm_is_vreg(reg) ? rm_crc_slot(c, reg) : -1;
  if (s < 0) {
    return 0;
  }
  e->v[s] = *v;
  e->set[s] = 1;
  e->written[s] = 1;
  e->lost[s] = 0;
  return 1;
}

static uint64_t rm_crc_imm(const RmCrc *c, int64_t imm) {
  return (uint64_t)imm & c->mask;
}

static uint64_t rm_crc_word(const RmCrc *c, int op, uint64_t v, int k) {
  uint32_t w = (uint32_t)v;
  (void)c;
  w = op == RISCV_OP_SRLIW ? w >> k : w << k;
  return (uint64_t)(int64_t)(int32_t)w;
}

static int rm_crc_shift(const RmCrc *c, const RmInst *in, RmAff *r) {
  int word = in->op == RISCV_OP_SRLIW || in->op == RISCV_OP_SLLIW;
  int i;
  if (in->imm < 0 || in->imm >= (word ? 32 : c->bits) ||
      (word && c->bits != 64)) {
    return 0;
  }
  for (i = 0; i < c->bits; i++) {
    r->col[i] = word ? rm_crc_word(c, in->op, r->col[i], (int)in->imm)
                : in->op == RISCV_OP_SRLI ? r->col[i] >> in->imm
                                          : (r->col[i] << in->imm) & c->mask;
  }
  r->c = word ? rm_crc_word(c, in->op, r->c, (int)in->imm)
         : in->op == RISCV_OP_SRLI ? r->c >> in->imm
                                   : (r->c << in->imm) & c->mask;
  return 1;
}

static int rm_crc_arith(const RmCrc *c, const RmInst *in, const RmAff *a,
                        const RmAff *b, RmAff *r) {
  int i;
  if (rm_aff_const(c, a) && rm_aff_const(c, b)) {
    r->c = (in->op == RISCV_OP_ADD ? a->c + b->c : a->c - b->c) & c->mask;
    return 1;
  }
  if (in->op != RISCV_OP_SUB || !rm_aff_const(c, a) || a->c != 0 ||
      !rm_aff_bit(c, b)) {
    return 0;
  }
  for (i = 0; i < c->bits; i++) {
    r->col[i] = b->col[i] ? c->mask : 0;
  }
  r->c = b->c ? c->mask : 0;
  return 1;
}

static int rm_crc_op(RmCrc *c, RmEnv *e, const RmInst *in) {
  RmAff a;
  RmAff b;
  RmAff r;
  int i;
  int ka;
  int kb;
  if (!rm_crc_read(c, e, in->rs1, &a)) {
    return 0;
  }
  ka = rm_aff_const(c, &a);
  memset(&b, 0, sizeof(b));
  kb = 1;
  if (riscv_op_info((RiscvOp)in->op)->format == RISCV_FMT_R) {
    if (!rm_crc_read(c, e, in->rs2, &b)) {
      return 0;
    }
    kb = rm_aff_const(c, &b);
  }
  r = a;
  switch (in->op) {
  case RISCV_OP_XOR:
    for (i = 0; i < c->bits; i++) {
      r.col[i] ^= b.col[i];
    }
    r.c ^= b.c;
    break;
  case RISCV_OP_XORI:
    r.c ^= rm_crc_imm(c, in->imm);
    break;
  case RISCV_OP_ANDI:
  case RISCV_OP_AND: {
    uint64_t k = in->op == RISCV_OP_ANDI ? rm_crc_imm(c, in->imm) : b.c;
    if (in->op == RISCV_OP_AND && !kb) {
      if (!ka) {
        return 0;
      }
      r = b;
      k = a.c;
    }
    for (i = 0; i < c->bits; i++) {
      r.col[i] &= k;
    }
    r.c &= k;
    break;
  }
  case RISCV_OP_SRLI:
  case RISCV_OP_SLLI:
  case RISCV_OP_SRLIW:
  case RISCV_OP_SLLIW:
    if (!rm_crc_shift(c, in, &r)) {
      return 0;
    }
    break;
  case RISCV_OP_ADDIW:
    if (!ka || c->bits != 64) {
      return 0;
    }
    r.c = (uint64_t)(int64_t)(int32_t)(uint32_t)(a.c + rm_crc_imm(c, in->imm));
    break;
  case RISCV_OP_ADDI:
    if (!ka) {
      return 0;
    }
    r.c = (a.c + rm_crc_imm(c, in->imm)) & c->mask;
    break;
  case RISCV_OP_ADD:
  case RISCV_OP_SUB:
    if (!rm_crc_arith(c, in, &a, &b, &r)) {
      return 0;
    }
    break;
  default:
    return 0;
  }
  return rm_crc_write(c, e, in->rd, &r);
}

static int rm_crc_decide(RmCrc *c, RmEnv *e, const RmInst *in, int *taken,
                         RmAff *bit) {
  RmAff a;
  RmAff b;
  int64_t x;
  int64_t y;
  if (!rm_crc_read(c, e, in->rs1, &a) || !rm_crc_read(c, e, in->rs2, &b)) {
    return 0;
  }
  if (rm_aff_const(c, &a) && rm_aff_const(c, &b)) {
    x = c->bits == 32 ? (int64_t)(int32_t)a.c : (int64_t)a.c;
    y = c->bits == 32 ? (int64_t)(int32_t)b.c : (int64_t)b.c;
    switch (in->op) {
    case RISCV_OP_BEQ:
      *taken = a.c == b.c;
      return 1;
    case RISCV_OP_BNE:
      *taken = a.c != b.c;
      return 1;
    case RISCV_OP_BLT:
      *taken = x < y;
      return 1;
    case RISCV_OP_BGE:
      *taken = x >= y;
      return 1;
    case RISCV_OP_BLTU:
      *taken = a.c < b.c;
      return 1;
    case RISCV_OP_BGEU:
      *taken = a.c >= b.c;
      return 1;
    default: return 0;
    }
  }
  if ((in->op != RISCV_OP_BEQ && in->op != RISCV_OP_BNE) ||
      in->rs2 != RISCV_ZERO || !rm_aff_bit(c, &a)) {
    return 0;
  }
  *bit = a;
  *taken = -1;
  return 1;
}

static int rm_crc_at_label(const RmCrc *c, int label) {
  int block = label >= 0 && label < c->m->nlabel ? c->g->b.label_block[label]
                                                 : -1;
  return block >= 0 ? c->g->b.first[block] : -1;
}

static int rm_crc_inside(const RmCrc *c, int at) {
  return at >= 0 && at < c->m->count &&
         rm_cfg_in_loop(c->g, c->loop, c->g->b.block_of[at]);
}

static int rm_crc_merge(RmCrc *c, RmEnv *one, RmEnv *zero, const RmAff *bit,
                        RmEnv *out) {
  int s;
  *out = *zero;
  for (s = 0; s < c->nslot; s++) {
    RmAff a;
    RmAff b;
    RmAff r;
    uint64_t d;
    int i;
    if (!one->set[s] && !zero->set[s]) {
      continue;
    }
    if (one->lost[s] || zero->lost[s] ||
        (one->set[s] && !zero->set[s] && one->written[s]) ||
        (zero->set[s] && !one->set[s] && zero->written[s])) {
      out->lost[s] = 1;
      out->set[s] = 1;
      out->written[s] = 1;
      continue;
    }
    if (!rm_crc_read(c, one, c->regs[s], &a) ||
        !rm_crc_read(c, zero, c->regs[s], &b)) {
      return 0;
    }
    for (i = 0; i < c->bits; i++) {
      if (a.col[i] != b.col[i]) {
        return 0;
      }
    }
    d = a.c ^ b.c;
    r = b;
    for (i = 0; i < c->bits; i++) {
      r.col[i] ^= (bit->col[i] & 1) ? d : 0;
    }
    r.c ^= (bit->c & 1) ? d : 0;
    out->v[s] = r;
    out->set[s] = 1;
    out->written[s] = one->written[s] | zero->written[s];
  }
  return 1;
}

static int rm_crc_run(RmCrc *c, RmEnv *e, int at, int stop, int depth,
                      int *end);

static int rm_crc_fork(RmCrc *c, RmEnv *e, int at, const RmAff *bit,
                       int depth, int *end) {
  const RmInst *in = &c->m->code[at];
  int target = rm_crc_at_label(c, in->obj);
  RmEnv *fall = malloc(sizeof(RmEnv));
  RmEnv *jump = malloc(sizeof(RmEnv));
  int join = -1;
  int r;
  int ok = 0;
  if (!fall || !jump || depth >= RM_CRC_DEPTH || target < 0) {
    free(fall);
    free(jump);
    return 0;
  }
  *fall = *e;
  *jump = *e;
  r = rm_crc_run(c, fall, at + 1, target, depth + 1, &join);
  if (r == 1) {
    join = target;
    ok = 1;
  } else if (r == 2) {
    ok = rm_crc_run(c, jump, target, join, depth + 1, end) == 1;
  }
  if (ok) {
    ok = in->op == RISCV_OP_BEQ ? rm_crc_merge(c, fall, jump, bit, e)
                                : rm_crc_merge(c, jump, fall, bit, e);
  }
  free(fall);
  free(jump);
  *end = join;
  return ok;
}

static int rm_crc_run(RmCrc *c, RmEnv *e, int at, int stop, int depth,
                      int *end) {
  while (c->steps++ < RM_CRC_STEPS) {
    const RmInst *in;
    if (at == stop) {
      return 1;
    }
    if (!rm_crc_inside(c, at)) {
      *end = at;
      return depth == 0 ? 3 : 0;
    }
    if (depth > 0 && at == c->g->b.first[c->g->loop_head[c->loop]]) {
      return 0;
    }
    in = &c->m->code[at];
    if (in->flags & (RM_F_ASM | RM_F_ASM_BLOCK | RM_F_VOLATILE | RM_F_TABLE)) {
      return 0;
    }
    switch (in->kind) {
    case RM_LABEL:
      at++;
      continue;
    case RM_LI: {
      RmAff k;
      rm_aff_set_const(c, &k, (uint64_t)in->imm);
      if (!rm_crc_write(c, e, in->rd, &k)) {
        return 0;
      }
      at++;
      continue;
    }
    case RM_MV: {
      RmAff v;
      if (!rm_crc_read(c, e, in->rs1, &v) || !rm_crc_write(c, e, in->rd, &v)) {
        return 0;
      }
      at++;
      continue;
    }
    case RM_OP:
      if (!rm_crc_op(c, e, in)) {
        return 0;
      }
      at++;
      continue;
    case RM_JUMP: {
      int to = rm_crc_at_label(c, in->obj);
      if (to < 0) {
        return 0;
      }
      if (depth > 0 && to != stop) {
        *end = to;
        return 2;
      }
      at = to;
      continue;
    }
    case RM_BRANCH: {
      int taken;
      RmAff bit;
      if (!rm_crc_decide(c, e, in, &taken, &bit)) {
        return 0;
      }
      if (taken >= 0) {
        at = taken ? rm_crc_at_label(c, in->obj) : at + 1;
        if (at < 0) {
          return 0;
        }
        continue;
      }
      if (!rm_crc_fork(c, e, at, &bit, depth, &at) || at < 0) {
        return 0;
      }
      continue;
    }
    default:
      return 0;
    }
  }
  return 0;
}

static uint64_t rm_crc_apply(const RmCrc *c, const RmAff *a, uint64_t x) {
  uint64_t v = a->c;
  int i;
  for (i = 0; i < c->bits; i++) {
    if ((x >> i) & 1) {
      v ^= a->col[i];
    }
  }
  return v;
}

static int rm_crc_rest(const RmCrc *c, const RmAff *a, int width, int op) {
  int i;
  if (a->c != 0) {
    return 0;
  }
  for (i = width; i < c->bits; i++) {
    uint64_t one = (uint64_t)1 << i;
    uint64_t want = op == RISCV_OP_SRLI ? one >> width
                                        : rm_crc_word(c, RISCV_OP_SRLIW, one,
                                                      width);
    if (a->col[i] != want) {
      return 0;
    }
  }
  return 1;
}

static int rm_crc_shape(const RmCrc *c, const RmAff *a, int width) {
  if (rm_crc_rest(c, a, width, RISCV_OP_SRLI)) {
    return RISCV_OP_SRLI;
  }
  if (c->bits == 64 && rm_crc_rest(c, a, width, RISCV_OP_SRLIW)) {
    return RISCV_OP_SRLIW;
  }
  return 0;
}

static const char *rm_crc_register(const RmCrc *c, const RmAff *a) {
  RmCrcTable t;
  uint64_t most = 0;
  int k;
  memset(&t, 0, sizeof(t));
  t.count = 256;
  for (k = 0; k < t.count; k++) {
    t.entry[k] = rm_crc_apply(c, a, (uint64_t)k);
    most |= t.entry[k];
  }
  t.bytes = most >> 16 ? 4 : 2;
  t.load = most >> 16 ? (c->bits == 64 ? RISCV_OP_LWU : RISCV_OP_LW)
                      : RISCV_OP_LHU;
  if (most >> 32) {
    int sext = 1;
    for (k = 0; k < t.count; k++) {
      sext &= t.entry[k] == (uint64_t)(int64_t)(int32_t)(uint32_t)t.entry[k];
    }
    t.bytes = sext ? 4 : 8;
    t.load = sext ? RISCV_OP_LW : RISCV_OP_LD;
  }
  if (t.bytes == 8 && c->bits == 32) {
    return NULL;
  }
  for (k = 0; k < g_rm_crc_count; k++) {
    if (g_rm_crc_tables[k].count == t.count &&
        g_rm_crc_tables[k].load == t.load &&
        memcmp(g_rm_crc_tables[k].entry, t.entry,
               sizeof(uint64_t) * (size_t)t.count) == 0) {
      return g_rm_crc_tables[k].name;
    }
  }
  if (g_rm_crc_count == RM_CRC_TABLES) {
    return NULL;
  }
  snprintf(t.name, sizeof(t.name), ".Lrv.crc.%d", g_rm_crc_count);
  g_rm_crc_tables[g_rm_crc_count] = t;
  return g_rm_crc_tables[g_rm_crc_count++].name;
}

int rm_crc_table_bytes(const char *name, unsigned char *out, size_t size,
                       size_t *used, int *align) {
  int k;
  for (k = 0; k < g_rm_crc_count; k++) {
    const RmCrcTable *t = &g_rm_crc_tables[k];
    size_t n = (size_t)t->count * (size_t)t->bytes;
    int i;
    int b;
    if (strcmp(t->name, name) != 0) {
      continue;
    }
    if (n > size) {
      return 0;
    }
    for (i = 0; i < t->count; i++) {
      for (b = 0; b < t->bytes; b++) {
        out[i * t->bytes + b] = (unsigned char)(t->entry[i] >> (8 * b));
      }
    }
    *used = n;
    *align = t->bytes;
    return 1;
  }
  return 0;
}

static int rm_crc_load_op(const char *name) {
  int k;
  for (k = 0; k < g_rm_crc_count; k++) {
    if (strcmp(g_rm_crc_tables[k].name, name) == 0) {
      return g_rm_crc_tables[k].load;
    }
  }
  return RISCV_OP_INVALID;
}

static int rm_crc_bytes_of(const char *name) {
  int k;
  for (k = 0; k < g_rm_crc_count; k++) {
    if (strcmp(g_rm_crc_tables[k].name, name) == 0) {
      return g_rm_crc_tables[k].bytes;
    }
  }
  return 0;
}

static int rm_crc_step(RmFunc *m, RmInst *out, int from, int to,
                       const char *table, int op, int shift_op) {
  int idx = rm_vreg(m);
  int scaled = rm_vreg(m);
  int base = rm_vreg(m);
  int slot = rm_vreg(m);
  int value = rm_vreg(m);
  int rest = rm_vreg(m);
  int bytes = rm_crc_bytes_of(table);
  int n = 0;
  rm_fill(&out[n++], RM_OP, RISCV_OP_ANDI, idx, from, RM_NONE, 255, RM_NONE);
  rm_fill(&out[n++], RM_OP, RISCV_OP_SLLI, scaled, idx, RM_NONE,
          bytes == 2 ? 1 : bytes == 4 ? 2 : 3, RM_NONE);
  rm_fill(&out[n], RM_SYM, RISCV_OP_INVALID, base, RM_NONE, RM_NONE, 0,
          RM_NONE);
  out[n++].sym = table;
  rm_fill(&out[n++], RM_OP, RISCV_OP_ADD, slot, base, scaled, 0, RM_NONE);
  rm_fill(&out[n++], RM_OP, (RiscvOp)op, value, slot, RM_NONE, 0, RM_NONE);
  rm_fill(&out[n++], RM_OP, (RiscvOp)shift_op, rest, from, RM_NONE, 8,
          RM_NONE);
  rm_fill(&out[n++], RM_OP, RISCV_OP_XOR, to, value, rest, 0, RM_NONE);
  return n;
}

static int rm_crc_replace(RmCrc *c, int out_reg, int exit_at, const char *table,
                          int shift_op) {
  RmFunc *m = c->m;
  int pre = c->g->loop_pre[c->loop];
  int at = rm_cfg_insert_point(m, c->g, pre);
  int last = c->g->b.last[pre];
  int skip = m->code[last].kind == RM_JUMP ? last : -1;
  int op = rm_crc_load_op(table);
  RmInst piece[12];
  RmInst *code;
  int n = 0;
  int i;
  int k = 0;
  if (op == RISCV_OP_INVALID || m->code[exit_at].kind != RM_LABEL) {
    return 0;
  }
  n = rm_crc_step(m, piece, c->input, out_reg, table, op, shift_op);
  rm_fill(&piece[n++], RM_JUMP, RISCV_OP_INVALID, RM_NONE, RM_NONE, RM_NONE, 0,
          m->code[exit_at].obj);
  if (m->failed) {
    return 0;
  }
  code = malloc(((size_t)m->count + (size_t)n + 1) * sizeof(*code));
  if (!code) {
    return 0;
  }
  for (i = 0; i <= m->count; i++) {
    if (i == at) {
      memcpy(code + k, piece, (size_t)n * sizeof(*piece));
      k += n;
    }
    if (i < m->count && i != skip) {
      code[k++] = m->code[i];
    }
  }
  free(m->code);
  m->code = code;
  m->count = k;
  m->cap = k + 1;
  return 1;
}

static int rm_crc_live_out(RmCrc *c, const RmEnv *e, int exit_at, int *out) {
  RmLive L;
  int block = c->g->b.block_of[exit_at];
  int s;
  int found = RM_NONE;
  if (!rm_live_build(c->m, &c->g->b, &L)) {
    return 0;
  }
  for (s = 0; s < c->nslot; s++) {
    int node = rm_node(c->regs[s]);
    const uint64_t *in = L.in + (size_t)block * L.words;
    if (!e->written[s] || node < 0 ||
        !((in[node / 64] >> (node % 64)) & 1)) {
      continue;
    }
    if (found != RM_NONE) {
      found = -2;
      break;
    }
    found = c->regs[s];
  }
  rm_live_free(&L);
  *out = found;
  return found != RM_NONE && found != -2;
}

static int rm_crc_try(RmFunc *m, const RmCfg *g, int loop, int *defs,
                      int *single, int *slot) {
  RmCrc c;
  RmEnv *e = calloc(1, sizeof(RmEnv));
  int head = g->loop_head[loop];
  int pre = g->loop_pre[loop];
  int exit_at = -1;
  int out_reg = RM_NONE;
  int shift_op = 0;
  const char *table = NULL;
  int s;
  if (!e || pre < 0 || m->code[g->b.last[pre]].kind == RM_BRANCH) {
    free(e);
    return 0;
  }
  memset(&c, 0, sizeof(c));
  c.m = m;
  c.g = g;
  c.loop = loop;
  c.bits = m->xlen == 32 ? 32 : 64;
  c.mask = c.bits == 32 ? 0xFFFFFFFFu : ~(uint64_t)0;
  c.slot = slot;
  c.input = RM_NONE;
  c.defs = defs;
  c.single = single;
  if (rm_crc_run(&c, e, g->b.first[head], -1, 0, &exit_at) == 3 &&
      c.input != RM_NONE && rm_crc_live_out(&c, e, exit_at, &out_reg)) {
    const RmAff *f = &e->v[c.slot[out_reg - RM_VREG0]];
    shift_op = rm_crc_shape(&c, f, 8);
    table = shift_op ? rm_crc_register(&c, f) : NULL;
  }
  s = table && rm_crc_replace(&c, out_reg, exit_at, table, shift_op);
  for (; c.nslot > 0; c.nslot--) {
    slot[c.regs[c.nslot - 1] - RM_VREG0] = -1;
  }
  free(e);
  return s;
}

static int rm_crc_splice(RmFunc *m, int from, int to, const RmInst *piece,
                         int n) {
  RmInst *code = malloc(((size_t)m->count + (size_t)n) * sizeof(*code));
  int k = 0;
  int i;
  if (!code) {
    return 0;
  }
  for (i = 0; i < from; i++) {
    code[k++] = m->code[i];
  }
  for (i = 0; i < n; i++) {
    code[k++] = piece[i];
  }
  for (i = to + 1; i < m->count; i++) {
    code[k++] = m->code[i];
  }
  free(m->code);
  m->code = code;
  m->count = k;
  m->cap = k > 0 ? k : 1;
  return 1;
}

static int rm_crc_chain_end(RmCrc *c, RmEnv *e, const uint64_t *live,
                            int rd) {
  int s;
  for (s = 0; s < c->nslot; s++) {
    int node = rm_node(c->regs[s]);
    if (e->written[s] && c->regs[s] != rd && node >= 0 &&
        ((live[node / 64] >> (node % 64)) & 1)) {
      return 0;
    }
  }
  return 1;
}

static int rm_crc_chain_at(RmCrc *c, int from, int last, uint64_t **live) {
  RmFunc *m = c->m;
  RmEnv *e = calloc(1, sizeof(RmEnv));
  int done = 0;
  int j;
  if (!e) {
    return 0;
  }
  for (j = from; j <= last && j < from + RM_CRC_CHAIN && !done; j++) {
    const RmInst *in = &m->code[j];
    int shift_op;
    if (in->kind == RM_OP) {
      if (!rm_crc_op(c, e, in)) {
        break;
      }
    } else if (in->kind == RM_MV) {
      RmAff v;
      if (!rm_crc_read(c, e, in->rs1, &v) || !rm_crc_write(c, e, in->rd, &v)) {
        break;
      }
    } else if (in->kind == RM_LI) {
      RmAff k;
      rm_aff_set_const(c, &k, (uint64_t)in->imm);
      if (!rm_crc_write(c, e, in->rd, &k)) {
        break;
      }
    } else {
      break;
    }
    if (j - from + 1 < RM_CRC_SHORTEST || c->input == RM_NONE ||
        (in->flags & (RM_F_ASM | RM_F_ASM_BLOCK | RM_F_VOLATILE)) ||
        !rm_crc_chain_end(c, e, live[j - from], in->rd)) {
      continue;
    }
    shift_op = rm_crc_shape(c, &e->v[c->slot[in->rd - RM_VREG0]], 8);
    if (shift_op) {
      const char *table =
          rm_crc_register(c, &e->v[c->slot[in->rd - RM_VREG0]]);
      int op = table ? rm_crc_load_op(table) : RISCV_OP_INVALID;
      RmInst piece[12];
      int n;
      if (op == RISCV_OP_INVALID) {
        break;
      }
      n = rm_crc_step(m, piece, c->input, in->rd, table, op, shift_op);
      done = !m->failed && rm_crc_splice(m, from, j, piece, n);
    }
  }
  for (; c->nslot > 0; c->nslot--) {
    c->slot[c->regs[c->nslot - 1] - RM_VREG0] = -1;
  }
  c->input = RM_NONE;
  free(e);
  return done;
}

static int rm_crc_chains(RmFunc *m, const RmCfg *g, int *defs, int *single,
                         int *slot) {
  RmLive L;
  RmCrc c;
  uint64_t *rows[RM_CRC_CHAIN];
  uint64_t *store;
  int done = 0;
  int k;
  if (!rm_live_build(m, &g->b, &L)) {
    return 0;
  }
  store = malloc((size_t)RM_CRC_CHAIN * L.words * sizeof(uint64_t) + 8);
  memset(&c, 0, sizeof(c));
  c.m = m;
  c.g = g;
  c.loop = -1;
  c.bits = m->xlen == 32 ? 32 : 64;
  c.mask = c.bits == 32 ? 0xFFFFFFFFu : ~(uint64_t)0;
  c.slot = slot;
  c.input = RM_NONE;
  c.defs = defs;
  c.single = single;
  for (k = 0; k < RM_CRC_CHAIN && store; k++) {
    rows[k] = store + (size_t)k * L.words;
  }
  for (k = 0; k < g->b.count && store && !done; k++) {
    int first = g->b.first[k];
    int last = g->b.last[k];
    int i;
    if (last - first + 1 < RM_CRC_SHORTEST) {
      continue;
    }
    for (i = first; i <= last && !done; i++) {
      int top = i + RM_CRC_CHAIN - 1 < last ? i + RM_CRC_CHAIN - 1 : last;
      int j;
      if (m->code[i].kind != RM_OP) {
        continue;
      }
      memcpy(rows[top - i], L.out + (size_t)k * L.words,
             L.words * sizeof(uint64_t));
      if (top < last) {
        int q;
        for (q = last; q > top; q--) {
          rm_live_step(&m->code[q], rows[top - i]);
        }
      }
      for (j = top; j > i; j--) {
        memcpy(rows[j - 1 - i], rows[j - i], L.words * sizeof(uint64_t));
        rm_live_step(&m->code[j], rows[j - 1 - i]);
      }
      c.steps = 0;
      done = rm_crc_chain_at(&c, i, last, rows);
    }
    rm_work(m, (int64_t)(last - first + 1) * RM_CRC_CHAIN);
  }
  free(store);
  rm_live_free(&L);
  return done;
}

int rm_crc_tables(RmFunc *m) {
  RmCfg g;
  int *defs;
  int *single;
  int *slot;
  size_t n = (size_t)(m->nvreg - RM_VREG0) + 1;
  int done = 0;
  int rank;
  int i;
  if (!rm_release() || rm_objective() != RM_OBJECTIVE_SPEED || m->thrifty ||
      !rm_cfg_build(m, &g)) {
    return 0;
  }
  defs = malloc(n * sizeof(int));
  single = malloc(n * sizeof(int));
  slot = malloc(n * sizeof(int));
  if (defs && single && slot) {
    rm_count_defs(m, defs);
    for (i = 0; i < (int)n; i++) {
      single[i] = -1;
      slot[i] = -1;
    }
    for (i = 0; i < m->count; i++) {
      int regs[40];
      int c = rm_defs(&m->code[i], regs);
      int k;
      for (k = 0; k < c; k++) {
        if (rm_is_vreg(regs[k])) {
          single[regs[k] - RM_VREG0] = i;
        }
      }
    }
    for (rank = 0; rank < g.nloops && !done; rank++) {
      int loop = rm_cfg_loop_by_rank(&g, rank);
      done = loop >= 0 && rm_crc_try(m, &g, loop, defs, single, slot);
    }
    if (!done) {
      done = rm_crc_chains(m, &g, defs, single, slot);
    }
  }
  free(defs);
  free(single);
  free(slot);
  rm_cfg_free(&g);
  return done;
}
