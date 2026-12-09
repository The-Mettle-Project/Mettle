#include "codegen/binary/riscv_asm.h"
#include "codegen/binary/riscv_elf.h"
#include "codegen/binary/riscv_ir_internal.h"
#include "codegen/flat_emitter.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RV_FX_INLINE_END "mettle_inline_end"
#define RV_FX_INLINE_MAX 40

typedef struct {
  const RvProgram *p;
  RvAsmFx *fx;
} RvFxScope;

static void rv_fx_callee(RvAsmFx *fx, const char *name) {
  int i;
  for (i = 0; i < fx->callee_count; i++) {
    if (strcmp(fx->callees[i], name) == 0) {
      return;
    }
  }
  if (fx->callee_count >= RV_ASM_CALLEES ||
      strlen(name) >= sizeof(fx->callees[0])) {
    fx->unknown = 1;
    return;
  }
  strcpy(fx->callees[fx->callee_count++], name);
}

static int rv_fx_resolve(void *context, const char *name, int binding,
                         RiscvAsmRef *out, char *error, size_t capacity) {
  RvFxScope *scope = (RvFxScope *)context;
  const IRModuleSymbol *symbol = ir_program_lookup_symbol(scope->p->prog, name);
  int variable = symbol && symbol->kind == IR_MODSYM_VARIABLE;
  memset(out, 0, sizeof(*out));
  out->label = -1;
  out->kind = RISCV_ASM_REF_SYMBOL;
  out->symbol = name;
  if (binding) {
    if (!variable) {
      snprintf(error, capacity, "`{%s}` is not a global", name);
    }
    return variable;
  }
  if (strcmp(name, RV_TRAP_VECTOR) == 0) {
    return 1;
  }
  if (rv_find_fn(scope->p, name) || rv_module_function(scope->p, name)) {
    scope->fx->functions++;
    rv_fx_callee(scope->fx, name);
    return 1;
  }
  return variable || flat_layout_symbol_known(name) ||
         riscv_elf_is_linux_layout_symbol(name);
}

static void rv_fx_reg(RvAsmFx *fx, int reg, int write) {
  if (reg <= 0 || reg >= 32) {
    return;
  }
  fx->names |= 1u << reg;
  if (write) {
    fx->writes |= 1u << reg;
  } else if (reg == RISCV_RA) {
    fx->ra_read = 1;
  }
}

static int rv_fx_ra_slot(RvAsmFx *fx, int64_t slot) {
  int i;
  for (i = 0; i < fx->ra_slot_count; i++) {
    if (fx->ra_slots[i] == slot) {
      return i;
    }
  }
  return -1;
}

static void rv_fx_stack(RvAsmFx *fx, const RiscvInst *x,
                        const RiscvOpInfo *info) {
  int64_t slot = fx->sp_delta + x->imm;
  int at;
  if (x->op == RISCV_OP_ADDI && x->rd == RISCV_SP && x->rs1 == RISCV_SP) {
    fx->sp_delta += x->imm;
    return;
  }
  if ((info->format != RISCV_FMT_S && info->format != RISCV_FMT_FSTORE) ||
      x->rs1 != RISCV_SP) {
    return;
  }
  at = rv_fx_ra_slot(fx, slot);
  if (info->format == RISCV_FMT_S && x->rs2 == RISCV_RA) {
    if (at < 0 && fx->ra_slot_count >= RV_ASM_CALLEES) {
      fx->opaque = 1;
    } else if (at < 0) {
      fx->ra_slots[fx->ra_slot_count++] = slot;
    }
  } else if (at >= 0) {
    fx->ra_slots[at] = fx->ra_slots[--fx->ra_slot_count];
  }
}

static void rv_fx_frame(RvAsmFx *fx, const RiscvInst *x) {
  const RiscvOpInfo *info = riscv_op_info(x->op);
  if (x->rd == RISCV_SP &&
      !(x->op == RISCV_OP_ADDI && x->rs1 == RISCV_SP)) {
    fx->opaque = 1;
  }
  if (x->rd == RISCV_RA &&
      !(info && info->format == RISCV_FMT_LOAD && x->rs1 == RISCV_SP &&
        rv_fx_ra_slot(fx, fx->sp_delta + x->imm) >= 0)) {
    fx->opaque = 1;
  }
}

static void rv_fx_fields(RvAsmFx *fx, const RiscvInst *x, int rd, int rs1,
                         int rs2) {
  if (rd && !riscv_op_freg(x->op, RISCV_F_RD)) {
    rv_fx_frame(fx, x);
    rv_fx_reg(fx, x->rd, 1);
  }
  if (rs1 && !riscv_op_freg(x->op, RISCV_F_RS1)) {
    rv_fx_reg(fx, x->rs1, 0);
  }
  if (rs2 && !riscv_op_freg(x->op, RISCV_F_RS2)) {
    rv_fx_reg(fx, x->rs2, 0);
  }
}

static int rv_fx_float_csr(int csr) { return csr >= 1 && csr <= 3; }

static void rv_fx_jalr(RvAsmFx *fx, const RiscvInst *x) {
  if (x->rd == RISCV_ZERO && x->rs1 == RISCV_RA && x->imm == 0) {
    fx->rets++;
    fx->names |= 1u << RISCV_RA;
    return;
  }
  fx->unknown = 1;
}

static void rv_fx_inst(RvAsmFx *fx, const RiscvInst *x) {
  const RiscvOpInfo *info = riscv_op_info(x->op);
  fx->count++;
  if (!info) {
    fx->unknown = 1;
    return;
  }
  if (riscv_op_is_float(x->op)) {
    fx->floats = 1;
  }
  rv_fx_stack(fx, x, info);
  if (x->op == RISCV_OP_JALR) {
    rv_fx_jalr(fx, x);
    return;
  }
  if (x->op == RISCV_OP_JAL || riscv_op_is_trap_return(x->op)) {
    fx->leaves = 1;
    fx->unknown |= x->op == RISCV_OP_JAL;
    fx->opaque |= x->op != RISCV_OP_JAL;
    return;
  }
  switch (info->format) {
  case RISCV_FMT_STACK:
  case RISCV_FMT_SPAIR:
    fx->unknown = 1;
    return;
  case RISCV_FMT_FIXED:
    if (x->op == RISCV_OP_EBREAK || x->op == RISCV_OP_WFI ||
        (x->op == RISCV_OP_ECALL && !riscv_ecall_returns())) {
      fx->opaque = 1;
    }
    fx->fixed = 1;
    if (x->op == RISCV_OP_ECALL) {
      fx->writes |= riscv_ecall_writes();
      fx->names |= riscv_ecall_writes();
    }
    return;
  case RISCV_FMT_CSR:
  case RISCV_FMT_CSR_IMM:
    if (rv_fx_float_csr(x->csr)) {
      fx->floats = 1;
    }
    rv_fx_fields(fx, x, 1, info->format == RISCV_FMT_CSR, 0);
    return;
  case RISCV_FMT_U:
  case RISCV_FMT_J:
    rv_fx_fields(fx, x, 1, 0, 0);
    return;
  case RISCV_FMT_S:
  case RISCV_FMT_B:
  case RISCV_FMT_FSTORE:
    rv_fx_fields(fx, x, 0, 1, 1);
    return;
  case RISCV_FMT_R:
  case RISCV_FMT_RBS:
  case RISCV_FMT_RS:
  case RISCV_FMT_AMO:
  case RISCV_FMT_FR:
  case RISCV_FMT_FR4:
  case RISCV_FMT_FRN:
    rv_fx_fields(fx, x, 1, 1, 1);
    return;
  default:
    rv_fx_fields(fx, x, 1, 1, 0);
    return;
  }
}

static void rv_fx_link(RvAsmFx *fx, int reg) {
  if (reg == RISCV_SP || reg == RISCV_RA) {
    fx->opaque = 1;
  }
}

static void rv_fx_target(RvAsmFx *fx, const RiscvItem *item) {
  int i;
  if (item->base == RISCV_SP || item->inst.rd == RISCV_SP) {
    fx->opaque = 1;
  }
  for (i = 0; item->symbol && i < fx->callee_count; i++) {
    if (strcmp(fx->callees[i], item->symbol) == 0) {
      return;
    }
  }
  fx->opaque = 1;
}

static void rv_fx_item(RvAsmFx *fx, const RiscvItem *item) {
  switch (item->kind) {
  case RISCV_ITEM_INST:
    rv_fx_inst(fx, &item->inst);
    return;
  case RISCV_ITEM_LABEL:
    return;
  case RISCV_ITEM_BRANCH:
    fx->count++;
    rv_fx_reg(fx, item->inst.rs1, 0);
    rv_fx_reg(fx, item->inst.rs2, 0);
    return;
  case RISCV_ITEM_JUMP:
    fx->count++;
    return;
  case RISCV_ITEM_CALL:
    fx->count++;
    rv_fx_reg(fx, RISCV_RA, 1);
    fx->unknown = 1;
    return;
  case RISCV_ITEM_LABEL_ADDRESS:
    fx->count += 2;
    rv_fx_link(fx, item->inst.rd);
    rv_fx_reg(fx, item->inst.rd, 1);
    return;
  case RISCV_ITEM_SYMBOL_CALL:
    fx->count += 2;
    rv_fx_target(fx, item);
    rv_fx_reg(fx, item->base, 1);
    rv_fx_reg(fx, item->inst.rd, 1);
    if (item->inst.rd == RISCV_ZERO) {
      fx->leaves = 1;
    }
    return;
  case RISCV_ITEM_SYMBOL_PAIR:
    rv_fx_link(fx, item->base);
    rv_fx_reg(fx, item->base, 1);
    rv_fx_inst(fx, &item->inst);
    fx->count++;
    return;
  default:
    fx->unknown = 1;
    return;
  }
}

unsigned rv_asm_item_names(const RiscvItem *item) {
  RvAsmFx fx;
  memset(&fx, 0, sizeof(fx));
  rv_fx_item(&fx, item);
  return fx.names;
}

int rv_asm_effects(const RvProgram *p, const char *text, RvAsmFx *fx) {
  RiscvEmit e;
  RvFxScope scope;
  RiscvAsmEnv env;
  char error[160];
  size_t i;
  int ok;
  memset(fx, 0, sizeof(*fx));
  scope.p = p;
  scope.fx = fx;
  env.resolve = rv_fx_resolve;
  env.context = &scope;
  riscv_emit_init(&e, p->xlen);
  riscv_emit_set_extensions(&e, riscv_emit_extensions(p->e));
  ok = riscv_asm_assemble(&e, text, &env, error, sizeof(error), NULL);
  for (i = 0; ok && i < e.item_count; i++) {
    rv_fx_item(fx, &e.items[i]);
  }
  if (e.scratch_used) {
    rv_fx_reg(fx, (int)riscv_abi(p->xlen)->scratch0, 1);
  }
  riscv_emit_free(&e);
  if (!ok) {
    fx->unknown = 1;
    fx->assembly_failed = 1;
  }
  return !fx->unknown;
}

int rv_asm_block_writes(const RvProgram *p, const char *text,
                        unsigned *writes) {
  RvAsmFx fx;
  if (!text || !rv_asm_effects(p, text, &fx) || fx.leaves || fx.rets ||
      fx.functions || fx.floats ||
      (fx.writes & ((1u << RISCV_RA) | (1u << RISCV_SP)))) {
    return 0;
  }
  *writes = fx.writes;
  return 1;
}

static char *rv_naked_text(const IRFunction *fn) {
  size_t total = 1;
  size_t i;
  char *text;
  for (i = 0; i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    if (in->op == IR_OP_INLINE_ASM && in->text) {
      total += strlen(in->text) + 1;
    }
  }
  text = malloc(total);
  if (!text) {
    return NULL;
  }
  text[0] = '\0';
  for (i = 0; i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    if (in->op == IR_OP_INLINE_ASM && in->text) {
      strcat(text, in->text);
      strcat(text, "\n");
    }
  }
  return text;
}

static const char *rv_fx_statement(const char *line, const char *end) {
  const char *p = line;
  for (;;) {
    const char *q;
    while (p < end && (*p == ' ' || *p == '\t')) {
      p++;
    }
    q = p;
    while (q < end && (isalnum((unsigned char)*q) || *q == '_' || *q == '.')) {
      q++;
    }
    if (q > p && q < end && *q == ':') {
      p = q + 1;
      continue;
    }
    return p;
  }
}

static int rv_fx_is_ret(const char *s, const char *end) {
  while (end > s && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r')) {
    end--;
  }
  return end - s == 3 && strncmp(s, "ret", 3) == 0;
}

static char *rv_inline_text(const char *text, int rets) {
  size_t length = strlen(text);
  char *out = malloc(length * 2 + 64);
  const char *p = text;
  size_t n = 0;
  size_t last = 0;
  int seen = 0;
  int last_ret = 0;
  if (!out || strstr(text, RV_FX_INLINE_END) || strchr(text, '#') ||
      strstr(text, "//")) {
    free(out);
    return NULL;
  }
  while (*p) {
    const char *end = strchr(p, '\n');
    const char *s;
    if (!end) {
      end = p + strlen(p);
    }
    s = rv_fx_statement(p, end);
    if (s < end && rv_fx_is_ret(s, end)) {
      memcpy(out + n, p, (size_t)(s - p));
      n += (size_t)(s - p);
      last = n;
      n += (size_t)sprintf(out + n, "j %s\n", RV_FX_INLINE_END);
      seen++;
      last_ret = 1;
    } else {
      memcpy(out + n, p, (size_t)(end - p));
      n += (size_t)(end - p);
      out[n++] = '\n';
      if (rv_fx_statement(p, end) < end) {
        last_ret = 0;
      }
    }
    p = *end ? end + 1 : end;
  }
  if (seen != rets || !last_ret) {
    free(out);
    return NULL;
  }
  n = last;
  n += (size_t)sprintf(out + n, "%s:\n", RV_FX_INLINE_END);
  out[n] = '\0';
  return out;
}

/* Asm that reads ra, other than to return, sees its own call's return address,
   which a copy inlined into the caller would not: a saved recovery point. */
static int rv_fx_inlinable(const RvAsmFx *fx) {
  unsigned frame = (1u << RISCV_RA) | (1u << RISCV_SP);
  return !fx->unknown && !fx->leaves && !fx->floats && !fx->functions &&
         !fx->ra_read && fx->rets > 0 && !(fx->writes & frame) &&
         fx->count - fx->rets <= RV_FX_INLINE_MAX;
}

static int rv_returns_twice(const IRFunction *fn) {
  return fn->name && strcmp(fn->name, "mettle_linux_setjmp") == 0;
}

static void rv_asm_one(RvProgram *p, RvFnInfo *info, char *text, int plain) {
  RvAsmFx fx;
  info->asm_state = -1;
  if (rv_returns_twice(info->fn)) {
    free(text);
    return;
  }
  if (!text) {
    return;
  }
  rv_asm_effects(p, text, &fx);
  if (plain && (fx.unknown || fx.opaque || fx.callee_count)) {
    free(text);
    return;
  }
  info->asm_named = !fx.assembly_failed;
  info->asm_names = fx.names;
  info->asm_opaque = fx.opaque;
  if (!fx.unknown && !fx.opaque) {
    info->asm_state = 1;
    info->asm_writes = fx.writes;
    info->asm_names = fx.names;
    info->asm_size = fx.count - fx.rets;
    if (rv_fx_inlinable(&fx)) {
      RvAsmFx check;
      info->asm_inline = rv_inline_text(text, fx.rets);
      info->asm_inline_writes = fx.writes;
      info->asm_plain = !fx.fixed;
      if (info->asm_inline && (!rv_asm_effects(p, info->asm_inline, &check) ||
                               check.rets || check.leaves ||
                               (check.writes & ~fx.writes))) {
        free(info->asm_inline);
        info->asm_inline = NULL;
      }
    }
  }
  free(text);
}

static void rv_naked_one(RvProgram *p, RvFnInfo *info) {
  rv_asm_one(p, info, rv_naked_text(info->fn), 0);
}

static int rv_naked_alias(RvProgram *p, RvFnInfo *info, const RvAsmFx *fx) {
  RvFnInfo *target;
  if (fx->callee_count != 1 || fx->count != 2 || !fx->leaves || fx->rets) {
    return 0;
  }
  target = rv_find_fn(p, fx->callees[0]);
  if (!target || target == info || !target->asm_inline) {
    return 0;
  }
  info->asm_inline = malloc(strlen(target->asm_inline) + 1);
  if (info->asm_inline) {
    strcpy(info->asm_inline, target->asm_inline);
    info->asm_inline_writes = target->asm_inline_writes;
    info->asm_size = target->asm_size;
  }
  return 1;
}

static int rv_naked_close(RvProgram *p, RvFnInfo *info) {
  RvAsmFx fx;
  char *text = rv_naked_text(info->fn);
  unsigned writes = info->asm_writes;
  int i;
  if (!text || !rv_asm_effects(p, text, &fx)) {
    free(text);
    info->asm_state = -1;
    return 1;
  }
  free(text);
  for (i = 0; i < fx.callee_count; i++) {
    RvFnInfo *callee = rv_find_fn(p, fx.callees[i]);
    if (!callee || callee->asm_state != 1) {
      info->asm_state = -1;
      info->asm_opaque |= callee && callee->asm_opaque;
      return 1;
    }
    writes |= callee->asm_writes;
  }
  if (!info->asm_inline) {
    rv_naked_alias(p, info, &fx);
  }
  if (writes == info->asm_writes) {
    return 0;
  }
  info->asm_writes = writes;
  return 1;
}

static void rv_naked_site(RvProgram *p, const char *name, int weight) {
  RvFnInfo *callee = name ? rv_find_fn(p, name) : NULL;
  if (callee && callee->fn) {
    callee->asm_sites += weight;
  }
}

static void rv_naked_operand(RvProgram *p, const IROperand *op) {
  if (op->kind == IR_OPERAND_SYMBOL) {
    rv_naked_site(p, op->name, 2);
  }
}

static void rv_naked_sites(RvProgram *p) {
  size_t i;
  size_t k;
  size_t a;
  for (i = 0; i < p->fn_count; i++) {
    p->fns[i].asm_sites = 0;
  }
  for (i = 0; i < p->fn_count; i++) {
    const IRFunction *fn = p->fns[i].fn;
    if (!p->fns[i].reachable || !fn) {
      continue;
    }
    for (k = 0; k < fn->instruction_count; k++) {
      const IRInstruction *in = &fn->instructions[k];
      if (in->op == IR_OP_CALL) {
        rv_naked_site(p, in->text, 1);
      }
      rv_naked_operand(p, &in->dest);
      rv_naked_operand(p, &in->lhs);
      rv_naked_operand(p, &in->rhs);
      for (a = 0; a < in->argument_count; a++) {
        rv_naked_operand(p, &in->arguments[a]);
      }
    }
  }
}

void rv_naked_effects(RvProgram *p) {
  size_t i;
  int changed = 1;
  rv_naked_sites(p);
  for (i = 0; i < p->fn_count; i++) {
    RvFnInfo *info = &p->fns[i];
    if (info->reachable && info->fn && info->fn->is_naked) {
      rv_naked_one(p, info);
    } else if (info->reachable && info->fn) {
      rv_asm_one(p, info, rv_plain_asm_text(p, info), 1);
    }
  }
  while (changed) {
    changed = 0;
    for (i = 0; i < p->fn_count; i++) {
      RvFnInfo *info = &p->fns[i];
      if (info->asm_state == 1 && info->fn->is_naked &&
          rv_naked_close(p, info)) {
        changed = 1;
      }
    }
  }
  for (i = 0; i < p->fn_count; i++) {
    RvFnInfo *info = &p->fns[i];
    if (info->asm_state != 1) {
      free(info->asm_inline);
      info->asm_inline = NULL;
    }
  }
}

void rv_naked_release(RvProgram *p) {
  size_t i;
  for (i = 0; i < p->fn_count; i++) {
    free(p->fns[i].asm_inline);
    p->fns[i].asm_inline = NULL;
  }
}

static const char *const rv_cause_names[12] = {
    NULL, NULL, NULL, "mettle_trap_software", NULL, NULL,
    NULL, "mettle_trap_timer", NULL, NULL, NULL, "mettle_trap_external"};

static const char *const rv_cause_names_s[12] = {
    NULL, "mettle_trap_software", NULL, NULL, NULL, "mettle_trap_timer",
    NULL, NULL, NULL, "mettle_trap_external", NULL, NULL};

const char *rv_trap_cause_handler(int cause) {
  if (cause < 0 || cause >= 12) {
    return NULL;
  }
  return riscv_supervisor() ? rv_cause_names_s[cause] : rv_cause_names[cause];
}

static RvFnInfo *rv_cause_fn(const RvProgram *p, int cause) {
  const char *name = rv_trap_cause_handler(cause);
  RvFnInfo *info = name ? rv_find_fn(p, name) : NULL;
  return info && info->fn->is_interrupt && info->reachable ? info : NULL;
}

int rv_trap_vectored(const RvProgram *p) {
  int cause;
  for (cause = 0; cause < 12; cause++) {
    if (rv_cause_fn(p, cause)) {
      return 1;
    }
  }
  return 0;
}

int rv_emit_trap_vectors(RvProgram *p) {
  RvFnInfo *fallback = rv_find_fn(p, "mettle_trap");
  RiscvExtSet saved = riscv_emit_extensions(p->e);
  int cause;
  int ok;
  p->vector_label = -1;
  if (!rv_trap_vectored(p)) {
    return 1;
  }
  if (!fallback || fallback->label < 0) {
    riscv_fail(p->e, "a vectored interrupt handler needs mettle_trap for "
                     "exceptions and the causes it does not name");
    return 0;
  }
  p->vector_label = riscv_new_label(p->e);
  ok = p->vector_label >= 0 && riscv_emit_align(p->e, 64) &&
       riscv_bind_label(p->e, p->vector_label);
  riscv_emit_set_extensions(p->e, saved & ~RISCV_EXT_C);
  for (cause = 0; ok && cause < 12; cause++) {
    RvFnInfo *target = rv_cause_fn(p, cause);
    ok = riscv_emit_jump(p->e, (target ? target : fallback)->label);
  }
  riscv_emit_set_extensions(p->e, saved);
  return ok;
}
