#include "codegen/binary/riscv_mir_prog.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RM_HF_CALLEE 0x0FFC0300u
#define RM_HF_CALLER (~RM_HF_CALLEE)
#define RM_HK_UNKNOWN (-1)
#define RM_HK_REGS 64

static int rm_hf_has_f(const RvProgram *p) {
  return (riscv_emit_extensions(p->e) & RISCV_EXT_F) != 0;
}

static int rm_hf_number(const char *t, size_t n, size_t from, int limit) {
  int v = 0;
  size_t i;
  if (from >= n || n - from > 2) {
    return 0;
  }
  for (i = from; i < n; i++) {
    if (!isdigit((unsigned char)t[i])) {
      return 0;
    }
    v = v * 10 + (t[i] - '0');
  }
  return v <= limit;
}

static int rm_hf_float_word(const char *t, size_t n) {
  static const char *const words[] = {"fcsr", "fflags", "frm", "frcsr",
                                      "fscsr", "frflags", "fsflags", "frrm",
                                      "fsrm", "fsflagsi", "fsrmi"};
  size_t i;
  if (n < 2 || t[0] != 'f') {
    return 0;
  }
  for (i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
    if (strlen(words[i]) == n && strncmp(words[i], t, n) == 0) {
      return 1;
    }
  }
  return rm_hf_number(t, n, 1, 31) ||
         (t[1] == 't' && rm_hf_number(t, n, 2, 11)) ||
         (t[1] == 's' && rm_hf_number(t, n, 2, 11)) ||
         (t[1] == 'a' && rm_hf_number(t, n, 2, 7));
}

static int rm_hf_asm_floats(const char *text) {
  const char *s = text;
  int depth = 0;
  while (s && *s) {
    size_t n = 0;
    if (*s == '{' || *s == '}') {
      depth += *s == '{' ? 1 : -1;
      s++;
      continue;
    }
    if (!isalpha((unsigned char)*s) && *s != '_') {
      s++;
      continue;
    }
    while (isalnum((unsigned char)s[n]) || s[n] == '_' || s[n] == '.') {
      n++;
    }
    if (depth == 0 && rm_hf_float_word(s, n)) {
      return 1;
    }
    s += n;
  }
  return 0;
}

typedef struct {
  int floats;
} RmHfMark;

static void rm_hf_asm_name(RvProgram *p, void *work, const char *name) {
  RvFnInfo *callee = rv_find_fn(p, name);
  if (callee && callee->floats) {
    ((RmHfMark *)work)->floats = 1;
  }
}

static int rm_hf_inst(RvProgram *p, const IRInstruction *in) {
  RvFnInfo *callee;
  RmHfMark mark;
  switch (in->op) {
  case IR_OP_CALL:
    if (rv_hard_float(in)) {
      return 1;
    }
    if (rv_is_builtin_call(p, in)) {
      return 0;
    }
    callee = rv_find_fn(p, in->text);
    return !callee || callee->floats;
  case IR_OP_CALL_INDIRECT:
    return 1;
  case IR_OP_INLINE_ASM:
    mark.floats = rm_hf_asm_floats(in->text);
    if (!mark.floats) {
      (void)rv_mark_asm_names(p, in->text, rm_hf_asm_name, &mark);
    }
    return mark.floats;
  default:
    return 0;
  }
}

static int rm_hf_function(RvProgram *p, const IRFunction *fn) {
  size_t i;
  for (i = 0; i < fn->instruction_count; i++) {
    if (rm_hf_inst(p, &fn->instructions[i])) {
      return 1;
    }
  }
  return 0;
}

static int rm_hf_wanted(const RvProgram *p) {
  size_t i;
  if (!rm_hf_has_f(p)) {
    return 0;
  }
  for (i = 0; i < p->fn_count; i++) {
    if (p->fns[i].reachable && p->fns[i].fn->is_interrupt) {
      return 1;
    }
  }
  return 0;
}

void rm_float_reach(RvProgram *p) {
  size_t i;
  int changed = 1;
  for (i = 0; i < p->fn_count; i++) {
    p->fns[i].floats = 0;
  }
  if (!rm_hf_wanted(p)) {
    return;
  }
  while (changed) {
    changed = 0;
    for (i = 0; i < p->fn_count; i++) {
      RvFnInfo *info = &p->fns[i];
      if (info->reachable && !info->floats &&
          (info->asm_opaque || rv_freg_used(p, info->fn->name) ||
           rm_hf_function(p, info->fn))) {
        info->floats = 1;
        changed = 1;
      }
    }
  }
}

uint32_t rm_handler_call_floats(const RvProgram *p, const RmInst *in) {
  RvFnInfo *callee;
  if (in->kind != RM_CALL || !rm_hf_has_f(p) ||
      (in->flags & (RM_F_ROUTINE | RM_F_ASM))) {
    return 0;
  }
  if (in->rs1 != RM_NONE) {
    return RM_HF_CALLER;
  }
  callee = rv_find_fn(p, in->sym);
  return !callee || callee->floats ? RM_HF_CALLER : 0;
}

static int rm_hk_color(const RmFunc *m, int reg) {
  return rm_is_vreg(reg) ? m->color[reg - RM_VREG0] : reg;
}

static int rm_hk_fdef(const RmFunc *m, const RmInst *in) {
  int c;
  if (in->kind == RM_OP) {
    const RiscvOpInfo *info = riscv_op_info((RiscvOp)in->op);
    RiscvFormat format = info ? info->format : RISCV_FMT_FIXED;
    if (format == RISCV_FMT_S || format == RISCV_FMT_FIXED ||
        format == RISCV_FMT_B || format == RISCV_FMT_FSTORE) {
      return -1;
    }
  } else if (in->kind == RM_CALL || in->kind == RM_ENTRY ||
             in->kind == RM_RET || in->kind == RM_LABEL ||
             in->kind == RM_JUMP || in->kind == RM_BRANCH) {
    return -1;
  }
  c = rm_hk_color(m, in->rd);
  return c >= 32 && c < 64 ? c : -1;
}

uint32_t rm_handler_fwritten(const RmFunc *m) {
  uint32_t written = 0;
  int i;
  for (i = 0; i < m->count; i++) {
    int c = rm_hk_fdef(m, &m->code[i]);
    if (c >= 0) {
      written |= 1u << (c - 32);
    }
  }
  return written & RM_HF_CALLER;
}

uint32_t rm_handler_call_ints(const RvProgram *p, const RmInst *in) {
  uint32_t hidden = (1u << RISCV_T5) | (1u << RISCV_T6);
  const RvFnInfo *callee;
  if (in->kind != RM_CALL || in->def_mask == 0) {
    return 0;
  }
  callee = in->sym && !(in->flags & RM_F_ASM_BLOCK) && in->rs1 == RM_NONE
               ? rv_find_fn(p, in->sym)
               : NULL;
  if ((in->flags & RM_F_ASM) ||
      (callee && callee->asm_state == 1 && callee->fn->is_naked)) {
    return in->def_mask;
  }
  return in->def_mask | (rm_e() ? 0 : hidden);
}

int rm_handler_prepare(RvProgram *p, RmFunc *m) {
  int i;
  m->handler_fcalls = 0;
  for (i = 0; m->handler && i < m->count; i++) {
    m->handler_fcalls |= rm_handler_call_floats(p, &m->code[i]);
    m->handler_extra |= rm_handler_call_ints(p, &m->code[i]);
  }
  return 1;
}

int rm_handler_frame(RvProgram *p, RvFnInfo *info, RmFunc *m, RmFrame *fr) {
  int scratch = (int)riscv_abi(p->xlen)->scratch0;
  RiscvEmit e;
  int used;
  rm_frame_layout(m, fr, p->word);
  riscv_emit_init(&e, p->xlen);
  riscv_emit_set_extensions(&e, riscv_emit_extensions(p->e));
  used = rm_emit(p, info, m, fr, &e, 1) && riscv_emit_finalize(&e) &&
         e.scratch_used;
  riscv_emit_free(&e);
  if (used && !((fr->saved >> scratch) & 1u)) {
    m->handler_extra |= 1u << scratch;
    rm_frame_layout(m, fr, p->word);
  }
  return 1;
}

typedef struct {
  const RvProgram *p;
  const RmFunc *m;
  const RmFrame *fr;
  int cells;
  int nloc;
  int floats;
  int failed;
  char *why;
  size_t why_size;
} RmHk;

static int rm_hk_fail(RmHk *k, const char *what, int reg) {
  if (!k->failed) {
    if (reg >= 32) {
      snprintf(k->why, k->why_size, "interrupt handler: %s (f%d)", what,
               reg - 32);
    } else {
      snprintf(k->why, k->why_size, "interrupt handler: %s (x%d)", what, reg);
    }
  }
  k->failed = 1;
  return 0;
}

static int rm_hk_width(RiscvOp op) {
  switch (op) {
  case RISCV_OP_LB:
  case RISCV_OP_LBU:
  case RISCV_OP_SB:
    return 1;
  case RISCV_OP_LH:
  case RISCV_OP_LHU:
  case RISCV_OP_SH:
    return 2;
  case RISCV_OP_LD:
  case RISCV_OP_SD:
    return 8;
  default:
    return 4;
  }
}

static int rm_hk_memory(const RmInst *in, int *store) {
  RiscvFormat f;
  if (in->kind != RM_OP) {
    return 0;
  }
  f = riscv_op_info((RiscvOp)in->op)->format;
  *store = f == RISCV_FMT_S || f == RISCV_FMT_FSTORE;
  return *store || f == RISCV_FMT_LOAD || f == RISCV_FMT_FLOAD;
}

static int rm_hk_address(const RmHk *k, const int *st, const RmInst *in,
                         int64_t *at) {
  int64_t d = st[k->nloc - 1];
  if (in->obj >= 0) {
    *at = d + k->m->objs[in->obj].offset + in->imm + k->fr->frame;
    return 1;
  }
  if (rm_hk_color(k->m, in->rs1) == RISCV_SP) {
    *at = d + in->imm + k->fr->frame;
    return 1;
  }
  return 0;
}

static void rm_hk_forget(const RmHk *k, int *st, int64_t at, int width) {
  int64_t c;
  for (c = at / 4 - 1; c <= (at + width - 1) / 4; c++) {
    int v;
    if (c < 0 || c >= k->cells) {
      continue;
    }
    v = st[RM_HK_REGS + c];
    if (v >= 0 && 4 * c < at + width && at < 4 * c + (v >> 8)) {
      st[RM_HK_REGS + c] = RM_HK_UNKNOWN;
    }
  }
}

static int rm_hk_slot(const RmHk *k, int64_t at, int width) {
  return at >= 0 && at % 4 == 0 && at + width <= 4 * (int64_t)k->cells
             ? RM_HK_REGS + (int)(at / 4)
             : -1;
}

static void rm_hk_access(const RmHk *k, int *st, const RmInst *in, int store) {
  int width = rm_hk_width((RiscvOp)in->op);
  int64_t at;
  int slot;
  int reg;
  if (!rm_hk_address(k, st, in, &at)) {
    return;
  }
  slot = rm_hk_slot(k, at, width);
  if (store) {
    reg = rm_hk_color(k->m, in->rs2);
    rm_hk_forget(k, st, at, width);
    if (slot >= 0 && reg >= 0 && reg < RM_HK_REGS && st[reg] >= 0) {
      st[slot] = st[reg] | (width << 8);
    }
    return;
  }
  reg = rm_hk_color(k->m, in->rd);
  if (slot >= 0 && reg > 0 && reg < RM_HK_REGS && st[slot] >= 0 &&
      (st[slot] >> 8) == width) {
    st[reg] = st[slot] & 0xFF;
  }
}

static void rm_hk_call(const RmHk *k, int *st, const RmInst *in) {
  uint32_t f = rm_handler_call_floats(k->p, in);
  int r;
  uint32_t ints = rm_handler_call_ints(k->p, in);
  if (in->def_mask == 0 && !(in->flags & RM_F_ASM)) {
    for (r = 0; r < RM_HK_REGS; r++) {
      if (r != RISCV_SP) {
        st[r] = r;
      }
    }
    return;
  }
  for (r = 0; r < 32; r++) {
    if ((ints >> r) & 1u) {
      st[r] = RM_HK_UNKNOWN;
    }
    if ((f >> r) & 1u) {
      st[32 + r] = RM_HK_UNKNOWN;
    }
  }
}

static int rm_hk_defs(RmHk *k, int *st, const RmInst *in) {
  int regs[40];
  int n = rm_defs(in, regs);
  int f = rm_hk_fdef(k->m, in);
  int j;
  if (f >= 0) {
    st[f] = RM_HK_UNKNOWN;
  }
  for (j = 0; j < n; j++) {
    int c = rm_hk_color(k->m, regs[j]);
    if (c == RISCV_SP) {
      if (in->kind == RM_OP && in->op == RISCV_OP_ADDI &&
          rm_hk_color(k->m, in->rs1) == RISCV_SP) {
        st[k->nloc - 1] += (int)in->imm;
        continue;
      }
      return rm_hk_fail(k, "sp is written other than by a constant step",
                        RISCV_SP);
    }
    if (c > 0 && c < RM_HK_REGS) {
      st[c] = RM_HK_UNKNOWN;
    }
  }
  return 1;
}

static int rm_hk_step(RmHk *k, int *st, const RmInst *in) {
  int store = 0;
  if (in->flags & RM_F_DEAD) {
    return 1;
  }
  if (in->kind == RM_MV) {
    int to = rm_hk_color(k->m, in->rd);
    int from = rm_hk_color(k->m, in->rs1);
    if (to > 0 && to < RM_HK_REGS && from >= 0 && from < RM_HK_REGS) {
      st[to] = from == 0 ? RM_HK_UNKNOWN : st[from];
      return 1;
    }
  }
  if (in->kind == RM_CALL) {
    rm_hk_call(k, st, in);
    return 1;
  }
  if (rm_hk_memory(in, &store) && store) {
    rm_hk_access(k, st, in, 1);
    return 1;
  }
  if (!rm_hk_defs(k, st, in)) {
    return 0;
  }
  if (rm_hk_memory(in, &store)) {
    rm_hk_access(k, st, in, 0);
  }
  return 1;
}

static int rm_hk_list(RmHk *k, int *st, const RmInst *code, int n) {
  int i;
  for (i = 0; i < n; i++) {
    if (!rm_hk_step(k, st, &code[i])) {
      return 0;
    }
  }
  return 1;
}

static int rm_hk_exit(RmHk *k, const int *in_state, int *st) {
  RmInst epi[80];
  int word = k->m->xlen == 32 ? 4 : 8;
  int n = rm_epilogue(k->fr, word, epi);
  int r;
  memcpy(st, in_state, (size_t)k->nloc * sizeof(int));
  if (n < 1 || epi[n - 1].kind != RM_OP ||
      !riscv_op_is_trap_return(epi[n - 1].op)) {
    return rm_hk_fail(k, "returns without mret", RISCV_RA);
  }
  if (!rm_hk_list(k, st, epi, n - 1)) {
    return 0;
  }
  if (st[k->nloc - 1] != 0) {
    return rm_hk_fail(k, "sp at mret is not sp at entry", RISCV_SP);
  }
  for (r = 1; r < (k->floats ? 64 : 32); r++) {
    if (r < 32 && ((k->m->handler_free >> r) & 1u)) {
      continue;
    }
    if (r != RISCV_SP && st[r] != r) {
      return rm_hk_fail(k, "a register at mret does not hold its value from "
                           "entry",
                        r);
    }
  }
  return 1;
}

static int rm_hk_block(RmHk *k, const RmBlocks *b, int at, int *st,
                       int *scratch, int check) {
  int i;
  for (i = b->first[at]; i <= b->last[at]; i++) {
    const RmInst *in = &k->m->code[i];
    if (in->kind == RM_RET) {
      if (check && !rm_hk_exit(k, st, scratch)) {
        return 0;
      }
      continue;
    }
    if (!rm_hk_step(k, st, in)) {
      return 0;
    }
  }
  return 1;
}

static int rm_hk_merge(RmHk *k, int *entry, unsigned char *seen,
                       const int *st) {
  int changed = 0;
  int i;
  if (!*seen) {
    memcpy(entry, st, (size_t)k->nloc * sizeof(int));
    *seen = 1;
    return 1;
  }
  if (entry[k->nloc - 1] != st[k->nloc - 1]) {
    return rm_hk_fail(k, "two paths reach a block with different sp",
                      RISCV_SP) - 1;
  }
  for (i = 0; i < k->nloc - 1; i++) {
    if (entry[i] != st[i] && entry[i] != RM_HK_UNKNOWN) {
      entry[i] = RM_HK_UNKNOWN;
      changed = 1;
    }
  }
  return changed;
}

static int rm_hk_solve(RmHk *k, const RmBlocks *b, int *entry,
                       unsigned char *seen, int *st) {
  int at = 0;
  unsigned char *queued = calloc((size_t)b->count + 1, 1);
  if (!queued) {
    return 0;
  }
  queued[0] = 1;
  while (at < b->count && !k->failed) {
    int j;
    if (!queued[at]) {
      at++;
      continue;
    }
    queued[at] = 0;
    memcpy(st, entry + (size_t)at * (size_t)k->nloc,
           (size_t)k->nloc * sizeof(int));
    rm_hk_block(k, b, at, st, NULL, 0);
    for (j = 0; j < 2; j++) {
      int t = b->succ[at][j];
      if (t >= 0 && rm_hk_merge(k, entry + (size_t)t * (size_t)k->nloc,
                                &seen[t], st) > 0) {
        queued[t] = 1;
        at = t < at ? t : at;
      }
    }
  }
  free(queued);
  return !k->failed;
}

static int rm_hk_start(RmHk *k, int *st) {
  RmInst pro[80];
  int word = k->m->xlen == 32 ? 4 : 8;
  int n = rm_prologue(k->fr, word, pro);
  int i;
  for (i = 0; i < k->nloc; i++) {
    st[i] = i < RM_HK_REGS ? i : RM_HK_UNKNOWN;
  }
  st[k->nloc - 1] = 0;
  return rm_hk_list(k, st, pro, n);
}

static int rm_hk_run(RmHk *k, const RmBlocks *b) {
  size_t cells = (size_t)k->nloc;
  int *entry = calloc(cells * (size_t)(b->count + 1), sizeof(int));
  unsigned char *seen = calloc((size_t)b->count + 1, 1);
  int *st = calloc(cells, sizeof(int));
  int *exit_state = calloc(cells, sizeof(int));
  int ok = entry && seen && st && exit_state && b->count > 0;
  int at;
  if (ok) {
    ok = rm_hk_start(k, entry);
    seen[0] = 1;
  }
  ok = ok && rm_hk_solve(k, b, entry, seen, st);
  for (at = 0; ok && at < b->count; at++) {
    if (seen[at]) {
      memcpy(st, entry + (size_t)at * cells, cells * sizeof(int));
      ok = rm_hk_block(k, b, at, st, exit_state, 1);
    }
  }
  free(entry);
  free(seen);
  free(st);
  free(exit_state);
  return ok;
}

int rm_handler_check(const RvProgram *p, const RmFunc *m, const RmFrame *fr,
                     char *why, size_t why_size) {
  RmHk k;
  RmBlocks b;
  int ok;
  if (!m->handler) {
    return 1;
  }
  memset(&k, 0, sizeof(k));
  k.p = p;
  k.m = m;
  k.fr = fr;
  k.cells = fr->frame / 4;
  k.nloc = RM_HK_REGS + k.cells + 1;
  k.floats = rm_hf_has_f(p);
  k.why = why;
  k.why_size = why_size;
  memset(&b, 0, sizeof(b));
  ok = rm_blocks_build(m, &b) && rm_hk_run(&k, &b);
  rm_blocks_free(&b);
  if (!ok && !k.failed) {
    snprintf(why, why_size, "out of memory checking the interrupt handler");
  }
  return ok;
}
