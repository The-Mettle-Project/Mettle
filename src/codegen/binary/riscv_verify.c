#include "codegen/binary/riscv_verify.h"
#include "common.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RV_V_PROLOGUE 80

typedef struct {
  RmFunc *m;
  const char *stage;
  unsigned what;
} RvV;

static MTLC_THREAD_LOCAL const RvProgram *g_v_prog;
static MTLC_THREAD_LOCAL RiscvIsa g_v_isa;
static MTLC_THREAD_LOCAL uint32_t g_v_clobber;
static MTLC_THREAD_LOCAL uint32_t g_v_kept;
static MTLC_THREAD_LOCAL const char *g_v_name;
static MTLC_THREAD_LOCAL int g_v_failed;
static MTLC_THREAD_LOCAL char g_v_why[384];

static const char *const rv_v_kinds[] = {
    "op",    "li",    "mv",     "ext",   "sym",  "func",
    "str",   "frame", "load_sym", "store_sym", "call", "ret",
    "label", "jump",  "branch", "entry", "table"};

static int rv_v_level(void) {
  static int cached = -1;
  if (cached < 0) {
    const char *v = getenv("METTLE_RISCV_VERIFY");
    cached = !v || !v[0] || strcmp(v, "0") == 0 ? 0
             : v[0] >= '1' && v[0] <= '9' ? atoi(v)
                                           : 1;
  }
  return cached;
}

int rm_verify_on(void) { return rv_v_level() > 0; }

static uint32_t rv_v_mask(const RiscvReg *regs, int count) {
  uint32_t mask = 0;
  int i;
  for (i = 0; regs && i < count; i++) {
    if ((int)regs[i] >= 0 && (int)regs[i] < 32) {
      mask |= 1u << (int)regs[i];
    }
  }
  return mask;
}

void rm_verify_begin(const RvProgram *p) {
  g_v_prog = p;
  g_v_isa.xlen = p->xlen;
  g_v_isa.extensions = riscv_emit_extensions(p->e);
  g_v_clobber = p->abi ? rv_v_mask(p->abi->caller_saved,
                                   p->abi->caller_saved_count)
                       : 0;
  g_v_kept = p->abi ? rv_v_mask(p->abi->callee_saved,
                                p->abi->callee_saved_count)
                    : 0;
  g_v_failed = 0;
  g_v_why[0] = '\0';
}

void rm_verify_end(void) {
  g_v_prog = NULL;
  g_v_name = NULL;
}

void rm_verify_function(const char *name) { g_v_name = name; }

int rm_verify_failed(void) { return g_v_failed; }

const char *rm_verify_reason(void) { return g_v_why; }

static const char *rv_v_op_name(const RmInst *in) {
  const RiscvOpInfo *info;
  if (in->kind != RM_OP) {
    return in->kind <= RM_TABLE ? rv_v_kinds[in->kind] : "?";
  }
  info = riscv_op_info((RiscvOp)in->op);
  return info && info->mnemonic ? info->mnemonic : "?";
}

static int rv_v_report(const char *stage, int at, const char *op,
                       const char *what, long long detail) {
  const char *name = g_v_name ? g_v_name : "?";
  fprintf(stderr, "RISCV-VERIFY\t%s\tFAIL\t%s\t%s\tinsn=%d\t%s\t%lld\n", name,
          stage, what, at, op, detail);
  if (!g_v_failed) {
    snprintf(g_v_why, sizeof(g_v_why),
             "RISC-V verifier: %s (%lld) at machine instruction %d (%s) "
             "after %s in function '%s'",
             what, detail, at, op, stage, name);
  }
  g_v_failed = 1;
  return 0;
}

static int rv_v_fail(const RvV *v, int at, const char *what,
                     long long detail) {
  const char *op = at >= 0 && at < v->m->count ? rv_v_op_name(&v->m->code[at])
                                               : "-";
  if (rv_v_level() > 1 && !g_v_failed) {
    rm_dump(v->m, v->stage, g_v_name ? g_v_name : "?");
  }
  v->m->failed = 1;
  return rv_v_report(v->stage, at, op, what, detail);
}

static int rv_v_color(const RvV *v, int reg) {
  if (!rm_is_vreg(reg) || !(v->what & RM_V_COLORS) || !v->m->color) {
    return reg;
  }
  return v->m->color[reg - RM_VREG0];
}

static int rv_v_int_reg(const RvV *v, int at, int reg) {
  int c;
  if (reg == RM_NONE) {
    return 1;
  }
  if (reg < 0 || (reg >= 32 && reg < RM_VREG0)) {
    return rv_v_fail(v, at, "a float or invalid register in an integer operand",
                     reg);
  }
  if (rm_is_vreg(reg) && reg >= v->m->nvreg) {
    return rv_v_fail(v, at, "virtual register out of range", reg);
  }
  c = rv_v_color(v, reg);
  if (rm_is_vreg(c)) {
    return 1;
  }
  if (c < 0 || c >= 32) {
    return rv_v_fail(v, at, "virtual register has no register", reg);
  }
  if (rm_e() && c >= RISCV_E_REG_COUNT) {
    return rv_v_fail(v, at, "register beyond x15 under the E base", c);
  }
  if (rm_is_vreg(reg) && (c == RISCV_ZERO || c == RISCV_SP || c == 3 ||
                          c == 4)) {
    return rv_v_fail(v, at, "virtual register given a reserved register", c);
  }
  return 1;
}

static int rv_v_float_reg(const RvV *v, int at, int reg) {
  if (reg == RM_NONE) {
    return 1;
  }
  if (reg >= 32 && reg < RM_VREG0) {
    return 1;
  }
  if (reg >= RM_VREG0 && reg < v->m->nvreg && !(v->what & RM_V_FLOATS)) {
    return 1;
  }
  return rv_v_fail(v, at,
                   reg >= RM_VREG0 && reg < v->m->nvreg
                       ? "float operand left without a float register"
                       : "an integer or invalid register in a float operand",
                   reg);
}

static int rv_v_field(const RvV *v, int at, const RmInst *in, unsigned field,
                      int reg) {
  if (riscv_op_freg((RiscvOp)in->op, field)) {
    return rv_v_float_reg(v, at, reg);
  }
  return rv_v_int_reg(v, at, reg);
}

static int rv_v_encode_reg(const RvV *v, int reg, int is_float) {
  int c = rv_v_color(v, reg);
  if (reg == RM_NONE) {
    return 0;
  }
  if (rm_is_vreg(c) || c < 0) {
    return is_float ? 0 : 5;
  }
  return c >= 32 ? c - 32 : c;
}

static int rv_v_encodable(RiscvFormat f) {
  return f == RISCV_FMT_R || f == RISCV_FMT_I || f == RISCV_FMT_SHIFT ||
         f == RISCV_FMT_UNARY || f == RISCV_FMT_U;
}

static int rv_v_immediate(const RvV *v, int at, const RmInst *in,
                          const RiscvOpInfo *info) {
  RiscvInst x;
  uint32_t word;
  if (!rv_v_encodable(info->format) || riscv_op_is_float((RiscvOp)in->op) ||
      (in->op == RISCV_OP_ADDI && in->rd == RISCV_SP &&
       in->rs1 == RISCV_SP)) {
    return 1;
  }
  memset(&x, 0, sizeof(x));
  x.op = (RiscvOp)in->op;
  x.rd = rv_v_encode_reg(v, in->rd, 0);
  x.rs1 = rv_v_encode_reg(v, in->rs1, 0);
  x.rs2 = rv_v_encode_reg(v, in->rs2, 0);
  x.imm = in->imm;
  if (!riscv_encode(g_v_isa.xlen, &x, &word)) {
    return rv_v_fail(v, at, "operands or immediate do not fit the encoding",
                     (long long)in->imm);
  }
  return 1;
}

static int rv_v_op(const RvV *v, int at, const RmInst *in) {
  const RiscvOpInfo *info = riscv_op_info((RiscvOp)in->op);
  if (!info || in->op == RISCV_OP_INVALID) {
    return rv_v_fail(v, at, "opcode out of range", in->op);
  }
  if ((v->what & RM_V_ISA) && !riscv_op_available(&g_v_isa, (RiscvOp)in->op)) {
    return rv_v_fail(v, at, "instruction outside the ISA in force",
                     (long long)info->extension);
  }
  return rv_v_field(v, at, in, RISCV_F_RD, in->rd) &&
         rv_v_field(v, at, in, RISCV_F_RS1, in->rs1) &&
         rv_v_field(v, at, in, RISCV_F_RS2, in->rs2) &&
         (!(v->what & RM_V_ISA) || rv_v_immediate(v, at, in, info));
}

static int rv_v_plain_reg(const RvV *v, int at, int reg, int floats) {
  if (floats && reg >= 32 && reg < RM_VREG0) {
    return 1;
  }
  return rv_v_int_reg(v, at, reg);
}

static int rv_v_operands(const RvV *v, int at, const RmInst *in) {
  int floats = in->kind == RM_MV;
  if (in->kind == RM_OP) {
    return rv_v_op(v, at, in);
  }
  if (in->kind == RM_CALL || in->kind == RM_ENTRY || in->kind == RM_RET ||
      in->kind == RM_LABEL || in->kind == RM_JUMP) {
    return in->kind != RM_CALL || rv_v_int_reg(v, at, in->rs1);
  }
  return rv_v_plain_reg(v, at, in->rd, floats) &&
         rv_v_plain_reg(v, at, in->rs1, floats) &&
         rv_v_plain_reg(v, at, in->rs2, floats);
}

static int rv_v_object(const RvV *v, int at, const RmInst *in) {
  int uses_obj = (in->flags & (RM_F_SPILL | RM_F_RELOAD)) ||
                 in->kind == RM_FRAME;
  if (in->kind == RM_OP && in->obj >= 0) {
    uses_obj = 1;
  }
  if (uses_obj && (in->obj < 0 || in->obj >= v->m->nobj)) {
    return rv_v_fail(v, at, "stack object out of range", in->obj);
  }
  return 1;
}

static int rv_v_names_ecall(const char *text) {
  const char *at = text;
  while (at && (at = strstr(at, "ecall")) != NULL) {
    int before = at == text || !(isalnum((unsigned char)at[-1]) ||
                                 at[-1] == '_' || at[-1] == '.');
    int after = !(isalnum((unsigned char)at[5]) || at[5] == '_');
    if (before && after) {
      return 1;
    }
    at += 5;
  }
  return 0;
}

static int rv_v_call(const RvV *v, int at, const RmInst *in) {
  uint32_t need;
  if (in->kind == RM_CALL && (in->flags & RM_F_ASM_BLOCK) && in->sym &&
      rv_v_names_ecall(in->sym) &&
      (riscv_ecall_writes() & ~in->def_mask)) {
    return rv_v_fail(v, at,
                     "an asm block with ecall keeps a register the system "
                     "call returns in",
                     (long long)(riscv_ecall_writes() & ~in->def_mask));
  }
  if (in->kind != RM_CALL || (in->flags & (RM_F_ROUTINE | RM_F_ASM)) ||
      in->def_mask == 0) {
    return 1;
  }
  if (in->rs1 == RM_NONE && in->sym && g_v_prog &&
      rv_find_fn(g_v_prog, in->sym)) {
    return 1;
  }
  need = g_v_clobber & rm_pool_mask();
  if (need & ~in->def_mask) {
    return rv_v_fail(v, at,
                     "a call to unknown code keeps registers the ABI lets it "
                     "clobber",
                     (long long)(need & ~in->def_mask));
  }
  return 1;
}

static int rv_v_labels(const RvV *v, char *placed) {
  int i;
  for (i = 0; i < v->m->count; i++) {
    const RmInst *in = &v->m->code[i];
    if (in->kind != RM_LABEL) {
      continue;
    }
    if (in->obj < 0 || in->obj >= v->m->nlabel) {
      return rv_v_fail(v, i, "label out of range", in->obj);
    }
    if (placed[in->obj]) {
      return rv_v_fail(v, i, "label placed twice", in->obj);
    }
    placed[in->obj] = 1;
  }
  for (i = 0; i < v->m->count; i++) {
    const RmInst *in = &v->m->code[i];
    if ((in->kind == RM_JUMP || in->kind == RM_BRANCH) &&
        (in->obj < 0 || in->obj >= v->m->nlabel || !placed[in->obj])) {
      return rv_v_fail(v, i, "branch to a label that is not placed", in->obj);
    }
  }
  return 1;
}

static int rv_v_ends(const RmInst *in) {
  if (in->kind == RM_RET || in->kind == RM_JUMP) {
    return 1;
  }
  if (in->kind == RM_CALL && (in->flags & RM_F_TAIL)) {
    return 1;
  }
  return in->kind == RM_OP &&
         (in->op == RISCV_OP_EBREAK || in->op == RISCV_OP_ECALL ||
          riscv_op_is_trap_return(in->op));
}

static int rv_v_shape(const RvV *v) {
  int i;
  char *placed = calloc((size_t)v->m->nlabel + 1, 1);
  int ok = placed != NULL;
  if (!ok) {
    return rv_v_fail(v, -1, "out of memory", 0);
  }
  for (i = 0; ok && i < v->m->count; i++) {
    const RmInst *in = &v->m->code[i];
    if (in->kind > RM_TABLE) {
      ok = rv_v_fail(v, i, "instruction kind out of range", in->kind);
      break;
    }
    ok = rv_v_operands(v, i, in) && rv_v_object(v, i, in) &&
         rv_v_call(v, i, in);
  }
  ok = ok && rv_v_labels(v, placed);
  free(placed);
  if (ok && v->m->count > 0 && !rv_v_ends(&v->m->code[v->m->count - 1])) {
    ok = rv_v_fail(v, v->m->count - 1, "the code falls off the end", 0);
  }
  return ok;
}

static int rv_v_succ(const RmFunc *m, const RmBlocks *b, int k, int j) {
  const RmInst *last = &m->code[b->last[k]];
  if (last->kind == RM_CALL && (last->flags & RM_F_TAIL)) {
    return -1;
  }
  return b->succ[k][j];
}

typedef struct {
  const RvV *v;
  RmBlocks b;
  size_t words;
  uint64_t *in;
  char *seen;
  int *depth;
} RvFlow;

static int rv_v_tracked(int reg) {
  return rm_is_vreg(reg) || rm_in_pool(reg);
}

static uint32_t rv_v_returns(void) {
  return (1u << 10) | (1u << 11);
}

static int rv_v_loc(const RvFlow *f, int reg) {
  return (f->v->what & RM_V_PLACED) ? rv_v_color(f->v, reg) : reg;
}

static int rv_v_step(RvFlow *f, int at, uint64_t *set, int check) {
  const RmInst *in = &f->v->m->code[at];
  int regs[40];
  int n = rm_uses(in, regs);
  int i;
  for (i = 0; i < n; i++) {
    regs[i] = rv_v_loc(f, regs[i]);
  }
  for (i = 0; check && i < n; i++) {
    if (rv_v_tracked(regs[i]) && rm_bit(set, rm_node(regs[i]))) {
      return rv_v_fail(f->v, at,
                       rm_is_vreg(regs[i])
                           ? "reads a virtual register not defined on every "
                             "path"
                           : "reads a register a call clobbered",
                       regs[i]);
    }
  }
  n = rm_defs(in, regs);
  for (i = 0; i < n; i++) {
    int r = rv_v_loc(f, regs[i]);
    if (!rv_v_tracked(r)) {
      continue;
    }
    if (in->kind == RM_CALL && !(in->flags & (RM_F_ROUTINE | RM_F_ASM)) &&
        !((rv_v_returns() >> r) & 1u)) {
      rm_bit_set(set, rm_node(r));
    } else {
      rm_bit_clear(set, rm_node(r));
    }
  }
  return 1;
}

static int rv_v_block(RvFlow *f, int k, uint64_t *set, int check) {
  int i;
  memcpy(set, f->in + (size_t)k * f->words, f->words * sizeof(uint64_t));
  for (i = f->b.first[k]; i <= f->b.last[k]; i++) {
    if (!rv_v_step(f, i, set, check)) {
      return 0;
    }
  }
  return 1;
}

static int rv_v_merge(RvFlow *f, int t, const uint64_t *set) {
  uint64_t *to = f->in + (size_t)t * f->words;
  int changed = !f->seen[t];
  size_t w;
  f->seen[t] = 1;
  for (w = 0; w < f->words; w++) {
    uint64_t next = to[w] | set[w];
    changed |= next != to[w];
    to[w] = next;
  }
  return changed;
}

static int rv_v_solve(RvFlow *f, uint64_t *set) {
  int changed = 1;
  int k;
  int j;
  while (changed) {
    changed = 0;
    for (k = 0; k < f->b.count; k++) {
      if (!f->seen[k]) {
        continue;
      }
      rv_v_block(f, k, set, 0);
      for (j = 0; j < 2; j++) {
        int t = rv_v_succ(f->v->m, &f->b, k, j);
        if (t >= 0 && rv_v_merge(f, t, set)) {
          changed = 1;
        }
      }
    }
  }
  for (k = 0; k < f->b.count; k++) {
    if (f->seen[k] && !rv_v_block(f, k, set, 1)) {
      return 0;
    }
  }
  return 1;
}

static void rv_v_entry(RvFlow *f) {
  int r;
  f->seen[0] = 1;
  for (r = RM_VREG0; !(f->v->what & RM_V_PLACED) && r < f->v->m->nvreg; r++) {
    rm_bit_set(f->in, rm_node(r));
  }
}

static int rv_v_defined(const RvV *v) {
  RvFlow f;
  uint64_t *set;
  int ok;
  memset(&f, 0, sizeof(f));
  f.v = v;
  if (v->m->count == 0) {
    return 1;
  }
  if (!rm_blocks_build(v->m, &f.b)) {
    return rv_v_fail(v, -1, "out of memory", 0);
  }
  f.words = ((size_t)rm_node_count(v->m) + 63) / 64;
  f.in = calloc((size_t)f.b.count * f.words + 1, sizeof(uint64_t));
  f.seen = calloc((size_t)f.b.count + 1, 1);
  set = calloc(f.words + 1, sizeof(uint64_t));
  ok = f.in && f.seen && set;
  if (ok) {
    rv_v_entry(&f);
    ok = rv_v_solve(&f, set);
  } else {
    rv_v_fail(v, -1, "out of memory", 0);
  }
  free(set);
  free(f.in);
  free(f.seen);
  rm_blocks_free(&f.b);
  return ok;
}

static int rv_v_sp_step(const RvV *v, int at, int *depth) {
  const RmInst *in = &v->m->code[at];
  int regs[40];
  int n;
  int i;
  if (in->kind == RM_OP && in->op == RISCV_OP_ADDI && in->rd == RISCV_SP &&
      in->rs1 == RISCV_SP) {
    *depth += (int)in->imm;
    return 1;
  }
  n = rm_defs(in, regs);
  for (i = 0; i < n; i++) {
    if (rv_v_color(v, regs[i]) == RISCV_SP) {
      return rv_v_fail(v, at, "writes sp outside a balanced adjustment",
                       regs[i]);
    }
  }
  if ((in->kind == RM_RET || (in->kind == RM_CALL && (in->flags & RM_F_TAIL)))
      && *depth != 0) {
    return rv_v_fail(v, at, "leaves with the stack unbalanced", *depth);
  }
  return 1;
}

static int rv_v_stack_block(const RvV *v, const RmBlocks *b, int *at_entry,
                            char *seen, int k, int *changed) {
  int depth = at_entry[k];
  int i;
  int j;
  for (i = b->first[k]; i <= b->last[k]; i++) {
    if (!rv_v_sp_step(v, i, &depth)) {
      return 0;
    }
  }
  for (j = 0; j < 2; j++) {
    int t = rv_v_succ(v->m, b, k, j);
    if (t < 0) {
      continue;
    }
    if (!seen[t]) {
      seen[t] = 1;
      at_entry[t] = depth;
      *changed = 1;
    } else if (at_entry[t] != depth) {
      return rv_v_fail(v, b->first[t],
                       "paths reach a block with different stack depths",
                       depth - at_entry[t]);
    }
  }
  return 1;
}

static int rv_v_stack(const RvV *v) {
  RmBlocks b;
  int *at_entry;
  char *seen;
  int ok = 1;
  int changed = 1;
  int k;
  if (v->m->count == 0) {
    return 1;
  }
  if (!rm_blocks_build(v->m, &b)) {
    return rv_v_fail(v, -1, "out of memory", 0);
  }
  at_entry = calloc((size_t)b.count + 1, sizeof(int));
  seen = calloc((size_t)b.count + 1, 1);
  ok = at_entry && seen;
  if (ok) {
    seen[0] = 1;
  }
  while (ok && changed) {
    changed = 0;
    for (k = 0; ok && k < b.count; k++) {
      if (seen[k]) {
        ok = rv_v_stack_block(v, &b, at_entry, seen, k, &changed);
      }
    }
  }
  free(at_entry);
  free(seen);
  rm_blocks_free(&b);
  return ok;
}

int rm_verify(RmFunc *m, const char *stage, unsigned what) {
  RvV v;
  if (!rm_verify_on() || g_v_failed || !m || m->exhausted) {
    return !g_v_failed;
  }
  if (m->failed) {
    return 1;
  }
  v.m = m;
  v.stage = stage ? stage : "?";
  v.what = what;
  if ((what & RM_V_COLORS) && !m->color) {
    return rv_v_fail(&v, -1, "no register assignment", 0);
  }
  return rv_v_shape(&v) && rv_v_stack(&v) &&
         (!(what & RM_V_DEFS) || rv_v_defined(&v));
}

static uint32_t rv_v_written(const RmFunc *m, int *calls) {
  uint32_t written = 0;
  int i;
  *calls = 0;
  for (i = 0; i < m->count; i++) {
    int regs[40];
    int n = rm_defs(&m->code[i], regs);
    int k;
    if (m->code[i].kind == RM_CALL && (m->code[i].flags & RM_F_TAIL)) {
      continue;
    }
    if (m->code[i].kind == RM_CALL) {
      *calls = 1;
    }
    for (k = 0; k < n; k++) {
      int c = rm_is_vreg(regs[k]) ? m->color[regs[k] - RM_VREG0] : regs[k];
      if (c >= 0 && c < 32) {
        written |= 1u << c;
      }
    }
  }
  return written;
}

typedef struct {
  int slot[32];
  uint32_t regs;
} RvSaves;

static void rv_v_saves_scan(const RmInst *code, int n, int depth, int word,
                            int area, int restore, RvSaves *s) {
  int i;
  memset(s, 0, sizeof(*s));
  for (i = 0; i < n; i++) {
    const RmInst *in = &code[i];
    if (in->kind == RM_CALL && in->obj > 0 && !restore) {
      RmInst list[RV_V_PROLOGUE];
      int c = rm_routine_list(word, in->obj, area, 0, list);
      RvSaves inner;
      int r;
      rv_v_saves_scan(list, c, depth, word, area, 0, &inner);
      for (r = 0; r < 32; r++) {
        if ((inner.regs >> r) & 1u) {
          s->regs |= 1u << r;
          s->slot[r] = inner.slot[r];
        }
      }
      continue;
    }
    if (in->kind != RM_OP) {
      continue;
    }
    if (in->op == RISCV_OP_ADDI && in->rd == RISCV_SP && in->rs1 == RISCV_SP) {
      depth += (int)in->imm;
    } else if (!restore && (in->op == RISCV_OP_SD || in->op == RISCV_OP_SW) &&
               in->rs1 == RISCV_SP && in->rs2 >= 0 && in->rs2 < 32) {
      s->regs |= 1u << in->rs2;
      s->slot[in->rs2] = depth + (int)in->imm;
    } else if (restore && (in->op == RISCV_OP_LD || in->op == RISCV_OP_LW) &&
               in->rs1 == RISCV_SP && in->rd >= 0 && in->rd < 32) {
      s->regs |= 1u << in->rd;
      s->slot[in->rd] = depth + (int)in->imm;
    }
  }
}

static int rv_v_frame_saves(const RmFunc *m, const RmFrame *fr, int word) {
  RmInst pro[RV_V_PROLOGUE];
  RmInst epi[RV_V_PROLOGUE];
  RvSaves in;
  RvSaves out;
  int calls;
  uint32_t need = rv_v_written(m, &calls) & (g_v_kept | (1u << RISCV_RA));
  int r;
  int np = rm_prologue(fr, word, pro);
  int ne = rm_epilogue(fr, word, epi);
  if (fr->push > 0) {
    return (need & ~(fr->saved | (1u << RISCV_RA)))
               ? rv_v_report("frame", -1, "-",
                             "a written callee-saved register is not pushed",
                             (long long)(need & ~fr->saved))
               : 1;
  }
  rv_v_saves_scan(pro, np, 0, word, fr->routine_area, 0, &in);
  rv_v_saves_scan(epi, ne, -fr->frame, word, fr->routine_area, 1, &out);
  if (need & ~in.regs) {
    return rv_v_report("frame", -1, "-",
                       "a written callee-saved register is not saved",
                       (long long)(need & ~in.regs));
  }
  for (r = 0; r < 32 && fr->routine <= 0; r++) {
    if (((need >> r) & 1u) &&
        (!((out.regs >> r) & 1u) || out.slot[r] != in.slot[r])) {
      return rv_v_report("frame", -1, "-",
                         "a saved register is restored from another slot", r);
    }
  }
  return 1;
}

static int rv_v_overlap(int a, int an, int b, int bn) {
  return an > 0 && bn > 0 && a < b + bn && b < a + an;
}

static int rv_v_frame_objects(const RmFunc *m, const RmFrame *fr, int word) {
  int i;
  int j;
  int r;
  for (i = 0; i < m->nobj; i++) {
    const RmObj *o = &m->objs[i];
    if (o->kind == RM_OBJ_INCOMING || o->size <= 0) {
      continue;
    }
    if (o->offset < m->outgoing || o->offset + o->size > fr->frame) {
      return rv_v_report("frame", -1, "-",
                         "a stack object lies outside the frame", i);
    }
    for (j = i + 1; j < m->nobj; j++) {
      const RmObj *q = &m->objs[j];
      if (q->kind != RM_OBJ_INCOMING &&
          rv_v_overlap(o->offset, o->size, q->offset, q->size)) {
        return rv_v_report("frame", -1, "-", "two stack objects overlap", j);
      }
    }
    for (r = 0; r < 32 && fr->push <= 0 && fr->routine <= 0; r++) {
      if (((fr->saved >> r) & 1u) &&
          rv_v_overlap(o->offset, o->size, fr->save_offset[r], word)) {
        return rv_v_report("frame", -1, "-",
                           "a stack object overlaps a save slot", r);
      }
    }
  }
  return 1;
}

int rm_verify_frame(RmFunc *m, const RmFrame *fr) {
  int word = m->xlen == 32 ? 4 : 8;
  char why[192];
  if (!rm_verify_on() || g_v_failed) {
    return !g_v_failed;
  }
  if (!m->color) {
    return 1;
  }
  if (!rm_frame_check(m, fr, why, sizeof(why))) {
    return rv_v_report("frame", -1, "-", why, 0);
  }
  if ((m->handler || rv_v_frame_saves(m, fr, word)) &&
      rv_v_frame_objects(m, fr, word)) {
    return 1;
  }
  if (rv_v_level() > 1) {
    rm_dump(m, "frame", g_v_name ? g_v_name : "?");
    fprintf(stderr, "frame=%d saved=%08x calls=%d push=%d routine=%d\n",
            fr->frame, (unsigned)fr->saved, fr->calls, fr->push, fr->routine);
  }
  return 0;
}

static int rv_v_break_reg(RmFunc *m) {
  int i;
  for (i = 0; i < m->count; i++) {
    RmInst *in = &m->code[i];
    if (in->kind == RM_OP && rm_is_vreg(in->rs1) &&
        !riscv_op_is_float((RiscvOp)in->op)) {
      int fresh = rm_vreg(m);
      if (fresh == RM_NONE) {
        return 0;
      }
      in->rs1 = fresh;
      return 1;
    }
  }
  return 0;
}

static int rv_v_break_imm(RmFunc *m) {
  int i;
  for (i = 0; i < m->count; i++) {
    RmInst *in = &m->code[i];
    if (in->kind == RM_OP && in->op == RISCV_OP_ADDI && in->rd != RISCV_SP) {
      in->imm = 5000;
      return 1;
    }
  }
  return 0;
}

static int rv_v_break_isa(RmFunc *m) {
  int i;
  for (i = 0; i < m->count; i++) {
    RmInst *in = &m->code[i];
    if (in->kind == RM_OP && in->op == RISCV_OP_ADD) {
      in->op = RISCV_OP_SH1ADD;
      return 1;
    }
  }
  return 0;
}

static const char *rv_v_break_mode(void) {
  const char *mode = getenv("METTLE_RISCV_VERIFY_BREAK");
  return mode && mode[0] ? mode : NULL;
}

int rm_verify_break(RmFunc *m, const char *mode) {
  const char *want = rv_v_break_mode();
  if (!want || strcmp(want, mode) != 0) {
    return 0;
  }
  if (strcmp(mode, "reg") == 0) {
    return rv_v_break_reg(m);
  }
  if (strcmp(mode, "imm") == 0) {
    return rv_v_break_imm(m);
  }
  if (strcmp(mode, "isa") == 0) {
    return rv_v_break_isa(m);
  }
  return 0;
}

int rm_verify_break_frame(RmFrame *fr) {
  const char *want = rv_v_break_mode();
  int r;
  if (!want || strcmp(want, "save") != 0) {
    return 0;
  }
  for (r = 0; r < 32; r++) {
    if (r != RISCV_RA && ((fr->saved >> r) & 1u)) {
      fr->saved &= ~(1u << r);
      return 1;
    }
  }
  if (fr->calls && fr->ra_offset >= 0 && fr->push <= 0 && fr->routine <= 0) {
    fr->ra_offset = -1;
    fr->calls = 0;
    return 1;
  }
  return 0;
}

static int rv_v_image_inst(const RiscvEmit *e, const RiscvIsa *isa,
                           size_t at, size_t *len) {
  uint16_t half;
  uint32_t word;
  RiscvInst x;
  RiscvIsa all;
  half = (uint16_t)(e->code[at] | (e->code[at + 1] << 8));
  *len = (size_t)riscv_instruction_length(half);
  if (*len == 2) {
    if (!(riscv_isa_implied(isa->extensions) & RISCV_EXT_C) ||
        !riscv_decode16(isa, half, &x)) {
      return rv_v_report("image", (int)at, "c", "a compressed instruction "
                         "outside the ISA in force", half);
    }
    return 1;
  }
  if (*len != 4 || at + 4 > e->code_size) {
    return rv_v_report("image", (int)at, "-", "an instruction of unknown "
                       "length", half);
  }
  word = (uint32_t)e->code[at] | ((uint32_t)e->code[at + 1] << 8) |
         ((uint32_t)e->code[at + 2] << 16) | ((uint32_t)e->code[at + 3] << 24);
  if (riscv_decode_isa(isa, word, &x)) {
    return 1;
  }
  all = *isa;
  all.extensions = ~(RiscvExtSet)0 & ~RISCV_EXT_E;
  if (riscv_decode_isa(&all, word, &x)) {
    return rv_v_report("image", (int)at, riscv_op_info(x.op)->mnemonic,
                       "an instruction outside the ISA in force", word);
  }
  return rv_v_report("image", (int)at, "-", "an instruction that does not "
                     "decode", word);
}

static int rv_v_code_item(const RiscvItem *item) {
  return item->kind == RISCV_ITEM_INST || item->kind == RISCV_ITEM_BRANCH ||
         item->kind == RISCV_ITEM_JUMP || item->kind == RISCV_ITEM_CALL ||
         item->kind == RISCV_ITEM_LABEL_ADDRESS ||
         item->kind == RISCV_ITEM_SYMBOL_CALL ||
         item->kind == RISCV_ITEM_SYMBOL_PAIR ||
         item->kind == RISCV_ITEM_ALIGN;
}

int rm_verify_image(const RiscvEmit *e, RiscvExtSet extensions) {
  RiscvIsa isa;
  size_t i;
  if (!rm_verify_on() || !e->finalized) {
    return 1;
  }
  isa.xlen = e->xlen;
  isa.extensions = extensions;
  if (rv_v_break_mode() && strcmp(rv_v_break_mode(), "image") == 0) {
    isa.extensions &= ~(RiscvExtSet)(RISCV_EXT_M | RISCV_EXT_ZMMUL);
  }
  g_v_name = "image";
  for (i = 0; i < e->item_count; i++) {
    const RiscvItem *item = &e->items[i];
    size_t at = item->offset;
    size_t len = 0;
    if (!rv_v_code_item(item) || item->extensions != extensions) {
      continue;
    }
    while (at + 2 <= item->offset + item->size && at + 2 <= e->code_size) {
      if (!rv_v_image_inst(e, &isa, at, &len)) {
        return 0;
      }
      at += len;
    }
  }
  return 1;
}
