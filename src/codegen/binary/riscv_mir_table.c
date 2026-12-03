#include "codegen/binary/riscv_facts.h"
#include "codegen/binary/riscv_mir_opt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RM_POOL_SCRATCH ".Lrv.mir.scratch"
#define RM_POOL_ENTRY 8

static int rm_wide_constant(int64_t value) {
  return value < -(int64_t)0x80000000 || value > (int64_t)0x7fffffff;
}

int rm_pool_constants(RmFunc *m) {
  int changed = 0;
  int i;
  if (m->xlen != 64) {
    return 0;
  }
  for (i = 0; i < m->count; i++) {
    RmInst *in = &m->code[i];
    if (in->kind == RM_LI && rm_is_vreg(in->rd) && !(in->flags & RM_F_POOL) &&
        rm_wide_constant(in->imm)) {
      in->flags |= RM_F_POOL;
      changed = 1;
    }
  }
  return changed;
}

static int rm_inline_bytes(const RiscvEmit *like, int rd, int64_t value) {
  RiscvEmit e;
  int bytes = -1;
  riscv_emit_init(&e, like->xlen);
  riscv_emit_set_extensions(&e, riscv_emit_extensions(like));
  if (riscv_emit_load_imm(&e, rd, value) && riscv_emit_finalize(&e)) {
    bytes = (int)e.code_size;
  }
  riscv_emit_free(&e);
  return bytes;
}

static int rm_pooled_bytes(const RiscvEmit *like, int rd) {
  RiscvEmit e;
  int bytes = -1;
  riscv_emit_init(&e, like->xlen);
  riscv_emit_set_extensions(&e, riscv_emit_extensions(like));
  if (riscv_emit_symbol_load(&e, RISCV_OP_LD, rd, RM_POOL_SCRATCH, 0) &&
      riscv_emit_finalize(&e)) {
    bytes = (int)e.code_size + RM_POOL_ENTRY;
  }
  riscv_emit_free(&e);
  return bytes;
}

static int rm_pool_entry(RvProgram *p, int64_t value, char *symbol,
                         size_t capacity) {
  unsigned char bytes[RM_POOL_ENTRY];
  size_t offset = 0;
  int k;
  for (k = 0; k < RM_POOL_ENTRY; k++) {
    bytes[k] = (unsigned char)((uint64_t)value >> (8 * k));
  }
  snprintf(symbol, capacity, ".Lrv.pool.%u", p->string_id++);
  return binary_emitter_align_section(p->emitter, p->rodata, RM_POOL_ENTRY,
                                      0) &&
         binary_emitter_append_bytes(p->emitter, p->rodata, bytes,
                                     RM_POOL_ENTRY, &offset) &&
         binary_emitter_define_symbol(p->emitter, symbol, BINARY_SYMBOL_LOCAL,
                                      p->rodata, offset, RM_POOL_ENTRY);
}

int rm_emit_constant(RvProgram *p, RiscvEmit *e, int scratch, int rd,
                     const RmInst *in) {
  char symbol[48];
  int inline_bytes;
  int pooled_bytes;
  if (!(in->flags & RM_F_POOL) || p->xlen != 64 || rd == RISCV_ZERO) {
    return riscv_emit_load_imm(e, rd, in->imm);
  }
  inline_bytes = rm_inline_bytes(e, rd, in->imm);
  pooled_bytes = rm_pooled_bytes(e, rd);
  if (inline_bytes < 0 || pooled_bytes < 0 || pooled_bytes >= inline_bytes) {
    return riscv_emit_load_imm(e, rd, in->imm);
  }
  if (scratch) {
    static const unsigned char entry[RM_POOL_ENTRY] = {0};
    return riscv_emit_symbol_load(e, RISCV_OP_LD, rd, RM_POOL_SCRATCH, 0) &&
           riscv_emit_data(e, entry, RM_POOL_ENTRY);
  }
  if (!rm_pool_entry(p, in->imm, symbol, sizeof(symbol))) {
    riscv_fail(e, "cannot place a constant in .rodata");
    return 0;
  }
  return riscv_emit_symbol_load(e, RISCV_OP_LD, rd, symbol, 0);
}

#define RM_TABLE_MIN 4
#define RM_TABLE_SPAN 512
#define RM_TABLE_CODE 6000
#define RM_TABLE_GAP 3

typedef struct {
  int64_t value;
  int label;
} RmCase;

typedef struct {
  RmFunc *m;
  RmDefs d;
  int from;
  int to;
  int reg;
  RmCase *cases;
  int count;
  int64_t low;
  int64_t span;
} RmChain;

static int rm_case_constant(const RmChain *c, int at, int reg,
                            int64_t *value) {
  const RmFunc *m = c->m;
  const RmInst *def = rm_single_def(&c->d, reg);
  int i;
  if (reg == RISCV_ZERO) {
    *value = 0;
    return 1;
  }
  for (i = at - 1; !def && i >= c->from; i--) {
    if (m->code[i].kind == RM_LI && m->code[i].rd == reg) {
      def = &m->code[i];
    }
  }
  if (!def || def->kind != RM_LI) {
    return 0;
  }
  *value = def->imm;
  return 1;
}

static int rm_case_at(RmChain *c, int at) {
  const RmInst *in = &c->m->code[at];
  int64_t value;
  int reg;
  if (in->kind != RM_BRANCH || in->op != RISCV_OP_BEQ ||
      (in->flags & (RM_F_TABLE | RM_F_COPIED_TEST | RM_F_UNLIKELY))) {
    return 0;
  }
  if (rm_is_vreg(in->rs1) && rm_case_constant(c, at, in->rs2, &value)) {
    reg = in->rs1;
  } else if (rm_is_vreg(in->rs2) && rm_case_constant(c, at, in->rs1, &value)) {
    reg = in->rs2;
  } else {
    return 0;
  }
  if (c->count > 0 && reg != c->reg) {
    return 0;
  }
  c->reg = reg;
  c->cases[c->count].value = value;
  c->cases[c->count].label = in->obj;
  c->count++;
  c->to = at;
  return 1;
}

static int rm_chain_scan(RmChain *c, int from) {
  const RmFunc *m = c->m;
  int at = from;
  c->from = from;
  c->count = 0;
  c->reg = RM_NONE;
  while (at < m->count && c->count < RM_TABLE_SPAN) {
    int next = at;
    while (next < m->count && next - at < RM_TABLE_GAP &&
           m->code[next].kind == RM_LI && rm_is_vreg(m->code[next].rd) &&
           m->code[next].rd != c->reg && !(m->code[next].flags & RM_F_POOL)) {
      next++;
    }
    if (next >= m->count || !rm_case_at(c, next)) {
      break;
    }
    at = next + 1;
  }
  return c->count;
}

static int rm_chain_dense(RmChain *c) {
  int64_t high;
  int i;
  int j;
  c->low = high = c->cases[0].value;
  for (i = 0; i < c->count; i++) {
    if (c->cases[i].value < c->low) {
      c->low = c->cases[i].value;
    }
    if (c->cases[i].value > high) {
      high = c->cases[i].value;
    }
    for (j = 0; j < i; j++) {
      if (c->cases[j].value == c->cases[i].value) {
        return 0;
      }
    }
  }
  c->span = high - c->low + 1;
  return c->count >= RM_TABLE_MIN && c->span <= RM_TABLE_SPAN &&
         c->span <= 2 * (int64_t)c->count + 2 && c->low >= -2047 &&
         c->low <= 2048;
}

static int rm_chain_entries(const RmChain *c) {
  int n = (int)c->span + 1;
  return n + (n & 1);
}

static int rm_table_bytes(const RmChain *c, int xlen, int table) {
  RiscvEmit e;
  int bytes = -1;
  int target;
  int ok = 1;
  int i;
  riscv_emit_init(&e, xlen);
  target = riscv_new_label(&e);
  if (table) {
    ok = (c->low == 0 || riscv_emit_i(&e, RISCV_OP_ADDI, 11, 10, -c->low)) &&
         riscv_emit_load_imm(&e, 12, c->span) &&
         riscv_emit_branch(&e, RISCV_OP_BGEU, 11, 12, target) &&
         riscv_emit_i(&e, RISCV_OP_SLLI, 11, 11, 1) &&
         riscv_emit_label_address(&e, 12, target) &&
         riscv_emit_r(&e, RISCV_OP_ADD, 11, 11, 12) &&
         riscv_emit_load(&e, RISCV_OP_LH, 11, 11, 0) &&
         riscv_emit_r(&e, RISCV_OP_ADD, 11, 11, 12) &&
         riscv_emit_i(&e, RISCV_OP_JALR, RISCV_ZERO, 11, 0);
  }
  for (i = 0; ok && !table && i < c->count; i++) {
    int64_t v = c->cases[i].value;
    ok = (v == 0 || riscv_emit_load_imm(&e, 11, v)) &&
         riscv_emit_branch(&e, RISCV_OP_BEQ, 10, v == 0 ? RISCV_ZERO : 11,
                           target);
  }
  ok = ok && riscv_bind_label(&e, target);
  for (i = 0; ok && table && i < rm_chain_entries(c); i++) {
    ok = riscv_emit_label_distance(&e, target, target);
  }
  if (ok && riscv_emit_finalize(&e)) {
    bytes = (int)e.code_size;
  }
  riscv_emit_free(&e);
  return bytes;
}

static void rm_table_note(const RmChain *c, int chain_bytes, int table_bytes,
                          long chain_cycles, long table_cycles) {
  long long v[8];
  int pays;
  if (!rm_why_on()) {
    return;
  }
  pays = rm_objective() == RM_OBJECTIVE_SIZE ? table_bytes < chain_bytes
         : rm_objective() == RM_OBJECTIVE_SPEED
             ? table_cycles < chain_cycles
             : table_bytes * table_cycles < chain_bytes * chain_cycles;
  v[0] = rm_why_line(c->m, c->from);
  v[1] = c->count;
  v[2] = chain_bytes;
  v[3] = chain_cycles;
  v[4] = table_bytes;
  v[5] = table_cycles;
  v[6] = pays;
  v[7] = rm_objective();
  rv_fact(0, pays ? RV_FACT_DID : RV_FACT_DECLINED, NULL, "table", v, 8,
          NULL);
}

static int rm_table_pays(const RmChain *c, int hoisted) {
  int chain_bytes = rm_table_bytes(c, c->m->xlen, 0);
  int table_bytes = rm_table_bytes(c, c->m->xlen, 1);
  long chain_cycles = c->count + 2;
  long table_cycles = (hoisted ? 8 : 11) + (c->low != 0);
  if (chain_bytes < 0 || table_bytes < 0) {
    return 0;
  }
  rm_table_note(c, chain_bytes, table_bytes, chain_cycles, table_cycles);
  switch (rm_objective()) {
  case RM_OBJECTIVE_SIZE:
    return table_bytes < chain_bytes;
  case RM_OBJECTIVE_SPEED:
    return table_cycles < chain_cycles;
  default:
    return table_bytes * table_cycles < chain_bytes * chain_cycles;
  }
}

static int rm_case_target(const RmChain *c, int64_t value, int missing) {
  int i;
  for (i = 0; i < c->count; i++) {
    if (c->cases[i].value == value) {
      return c->cases[i].label;
    }
  }
  return missing;
}

static void rm_table_put(RmInst *out, int *n, RmKind kind, RiscvOp op, int rd,
                         int rs1, int rs2, int64_t imm, int obj) {
  rm_fill(&out[(*n)++], kind, op, rd, rs1, rs2, imm, obj);
}

static int rm_table_emit(RmChain *c, RmInst *out) {
  RmFunc *m = c->m;
  int index = c->reg;
  int bound = rm_vreg(m);
  int scaled = rm_vreg(m);
  int base = rm_vreg(m);
  int slot = rm_vreg(m);
  int offset = rm_vreg(m);
  int target = rm_vreg(m);
  int table = rm_label(m);
  int missing = rm_label(m);
  int n = 0;
  int64_t k;
  int i;
  for (i = c->from; i <= c->to; i++) {
    const RmInst *in = &m->code[i];
    if (in->kind == RM_LI && c->d.uses[in->rd - RM_VREG0] > 1) {
      out[n++] = *in;
    }
  }
  if (c->low != 0) {
    index = rm_vreg(m);
    rm_table_put(out, &n, RM_OP, RISCV_OP_ADDI, index, c->reg, RM_NONE,
                 -c->low, RM_NONE);
  }
  rm_table_put(out, &n, RM_LI, RISCV_OP_INVALID, bound, RM_NONE, RM_NONE,
               c->span, RM_NONE);
  rm_table_put(out, &n, RM_BRANCH, RISCV_OP_BGEU, RM_NONE, index, bound, 0,
               missing);
  rm_table_put(out, &n, RM_OP, RISCV_OP_SLLI, scaled, index, RM_NONE, 1,
               RM_NONE);
  rm_table_put(out, &n, RM_TABLE, RISCV_OP_INVALID, base, RM_NONE, RM_NONE, 0,
               table);
  rm_table_put(out, &n, RM_OP, RISCV_OP_ADD, slot, scaled, base, 0, RM_NONE);
  rm_table_put(out, &n, RM_OP, RISCV_OP_LH, offset, slot, RM_NONE, 0, RM_NONE);
  rm_table_put(out, &n, RM_OP, RISCV_OP_ADD, target, offset, base, 0, RM_NONE);
  rm_table_put(out, &n, RM_BRANCH, RISCV_OP_BEQ, RM_NONE, target, RM_NONE, 0,
               c->cases[0].label);
  out[n - 1].flags = RM_F_TABLE;
  rm_table_put(out, &n, RM_LABEL, RISCV_OP_INVALID, RM_NONE, RM_NONE, RM_NONE,
               0, table);
  for (k = 0; k < rm_chain_entries(c); k++) {
    int to = k < c->span ? rm_case_target(c, c->low + k, missing) : table;
    rm_table_put(out, &n, RM_BRANCH, RISCV_OP_BEQ, RM_NONE, RM_NONE, RM_NONE,
                 table, to);
    out[n - 1].flags = RM_F_TABLE;
  }
  rm_table_put(out, &n, RM_LABEL, RISCV_OP_INVALID, RM_NONE, RM_NONE, RM_NONE,
               0, missing);
  return m->failed ? -1 : n;
}

static int rm_chain_shared(const RmChain *c) {
  const RmFunc *m = c->m;
  int i;
  for (i = c->from; i <= c->to; i++) {
    const RmInst *in = &m->code[i];
    int uses = in->kind == RM_LI ? c->d.uses[in->rd - RM_VREG0] : 1;
    if (in->kind == RM_LI && (c->d.defs[in->rd - RM_VREG0] != 1 || uses > 1)) {
      return 1;
    }
  }
  return 0;
}

static int rm_table_replace(RmChain *c) {
  RmFunc *m = c->m;
  int extra = rm_chain_entries(c) + (c->to - c->from) + 16;
  RmInst *out = malloc(((size_t)m->count + (size_t)extra) * sizeof(*out));
  RmInst *piece = malloc((size_t)extra * sizeof(*piece));
  int n = 0;
  int count;
  int i;
  if (!out || !piece) {
    free(out);
    free(piece);
    return -1;
  }
  count = rm_table_emit(c, piece);
  for (i = 0; count >= 0 && i < c->from; i++) {
    out[n++] = m->code[i];
  }
  for (i = 0; i < count; i++) {
    out[n++] = piece[i];
  }
  for (i = c->to + 1; count >= 0 && i < m->count; i++) {
    out[n++] = m->code[i];
  }
  free(piece);
  if (count < 0) {
    free(out);
    return -1;
  }
  free(m->code);
  m->code = out;
  m->cap = m->count + extra;
  m->count = n;
  return 1;
}

static int rm_table_try(RmChain *c, int at) {
  RmFunc *m = c->m;
  RmBlocks b;
  int hoisted;
  if (rm_chain_scan(c, at) < RM_TABLE_MIN || !rm_chain_dense(c) ||
      rm_chain_shared(c) || !rm_blocks_build(m, &b)) {
    return 0;
  }
  hoisted = !m->thrifty && b.depth[b.block_of[c->from]] > 0;
  rm_blocks_free(&b);
  return rm_table_pays(c, hoisted) ? rm_table_replace(c) : 0;
}

static int rm_tables_round(RmFunc *m, int *from) {
  RmChain c;
  int made = 0;
  int i;
  memset(&c, 0, sizeof(c));
  c.m = m;
  c.cases = malloc(((size_t)RM_TABLE_SPAN + 1) * sizeof(*c.cases));
  if (!c.cases || !rm_defs_build(m, &c.d)) {
    free(c.cases);
    return -1;
  }
  for (i = *from; i < m->count && !made; i++) {
    if (m->code[i].kind == RM_LI || m->code[i].kind == RM_BRANCH) {
      made = rm_table_try(&c, i);
    }
  }
  *from = i;
  rm_defs_free(&c.d);
  free(c.cases);
  return made;
}

int rm_build_tables(RmFunc *m) {
  int changed = 0;
  int from = 0;
  int made = 1;
  if (rm_pass_skipped("tables") || m->count > RM_TABLE_CODE) {
    return 0;
  }
  while (made > 0 && !m->failed) {
    made = rm_tables_round(m, &from);
    changed |= made > 0;
  }
  if (made < 0 || m->failed) {
    return -1;
  }
  if (changed) {
    rm_pass_changed("tables");
    if (rm_adce(m) < 0) {
      return -1;
    }
    if (!m->thrifty && !rm_pass_skipped("hoist")) {
      rm_hoist_invariants(m);
    }
  }
  return m->failed ? -1 : changed;
}

int rm_emit_table_branch(RiscvEmit *e, const int *labels, int reg,
                         const RmInst *in) {
  if (in->rs1 != RM_NONE) {
    return riscv_emit_i(e, RISCV_OP_JALR, RISCV_ZERO, reg, 0);
  }
  return riscv_emit_label_distance(e, labels[in->obj], labels[(int)in->imm]);
}
