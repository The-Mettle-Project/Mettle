#include "codegen/binary/riscv_asm.h"
#include "codegen/binary/riscv_elf.h"
#include "codegen/binary/riscv_ir_internal.h"
#include "codegen/flat_emitter.h"

#include <stdio.h>
#include <string.h>

#define RV_INTERRUPT_SAVED_COUNT 16

static const RiscvReg RV_INTERRUPT_SAVED[RV_INTERRUPT_SAVED_COUNT] = {
    RISCV_RA, RISCV_T0, RISCV_T1, RISCV_T2, RISCV_T3, RISCV_T4,
    RISCV_T5, RISCV_T6, RISCV_A0, RISCV_A1, RISCV_A2, RISCV_A3,
    RISCV_A4, RISCV_A5, RISCV_A6, RISCV_A7};

#define RV_INTERRUPT_SAVED_E_COUNT 10

static const RiscvReg RV_INTERRUPT_SAVED_E[RV_INTERRUPT_SAVED_E_COUNT] = {
    RISCV_RA, RISCV_T0, RISCV_T1, RISCV_T2, RISCV_A0,
    RISCV_A1, RISCV_A2, RISCV_A3, RISCV_A4, RISCV_A5};

typedef struct {
  RvFunc *f;
  int naked;
  int whole;
} RvAsmScope;

static int rv_asm_global(RvFunc *f, const char *name, RiscvAsmRef *out) {
  const IRModuleSymbol *symbol = ir_program_lookup_symbol(f->p->prog, name);
  if (!symbol || symbol->kind != IR_MODSYM_VARIABLE) {
    return 0;
  }
  out->kind = RISCV_ASM_REF_SYMBOL;
  out->symbol = rv_link_name(symbol);
  return 1;
}

static int rv_asm_function(RvFunc *f, const char *name, RiscvAsmRef *out) {
  RvFnInfo *info = rv_find_fn(f->p, name);
  const IRModuleSymbol *symbol;
  if (info && info->label >= 0) {
    out->kind = RISCV_ASM_REF_LABEL;
    out->label = info->label;
    out->symbol =
        info->symbol ? rv_link_name(info->symbol) : info->fn->name;
    return 1;
  }
  symbol = rv_module_function(f->p, name);
  if (!symbol) {
    return 0;
  }
  out->kind = RISCV_ASM_REF_SYMBOL;
  out->symbol = rv_link_name(symbol);
  return 1;
}

static int rv_asm_layout(const char *name, RiscvAsmRef *out) {
  if (!flat_layout_symbol_known(name) &&
      !riscv_elf_is_linux_layout_symbol(name)) {
    return 0;
  }
  out->kind = RISCV_ASM_REF_SYMBOL;
  out->symbol = name;
  return 1;
}

static int rv_asm_trap(RvAsmScope *scope, RiscvAsmRef *out, char *error,
                       size_t capacity) {
  RvFnInfo *info = rv_find_fn(scope->f->p, "mettle_trap");
  const IRFunction *fn = info ? info->fn : NULL;
  if (fn && !fn->is_interrupt && !fn->is_naked) {
    scope->whole = 1;
    snprintf(error, capacity,
             "%s:%zu: `mettle_trap` is entered by the hardware, not called; "
             "declare it `@interrupt fn mettle_trap()`",
             fn->location.filename ? fn->location.filename : "?",
             fn->location.line);
    return 0;
  }
  if (rv_asm_function(scope->f, "mettle_trap", out)) {
    return 1;
  }
  scope->whole = 1;
  snprintf(error, capacity,
           "mettle_board_trap_install() needs a trap handler and the program "
           "has none; write `@interrupt fn mettle_trap() { ... }` "
           "(docs/bare-metal.md, \"Interrupts\")");
  return 0;
}

static int rv_asm_resolve(void *context, const char *name, int binding,
                          RiscvAsmRef *out, char *error, size_t capacity) {
  RvAsmScope *scope = (RvAsmScope *)context;
  RvValue *v = scope->naked ? NULL : rv_value(scope->f, name);
  memset(out, 0, sizeof(*out));
  out->label = -1;
  if (!binding && strcmp(name, RV_TRAP_VECTOR) == 0) {
    if (!rv_trap_vectored(scope->f->p)) {
      return rv_asm_trap(scope, out, error, capacity);
    }
    out->kind = RISCV_ASM_REF_SYMBOL;
    out->symbol = RV_TRAP_VECTORS;
    out->offset = 1;
    return 1;
  }
  if (!binding && strcmp(name, "mettle_trap") == 0) {
    return rv_asm_trap(scope, out, error, capacity);
  }
  if (!binding) {
    return rv_asm_function(scope->f, name, out) ||
           rv_asm_global(scope->f, name, out) || rv_asm_layout(name, out);
  }
  if (v && (v->kind == RV_VAL_LOCAL || v->kind == RV_VAL_PARAM)) {
    out->kind = RISCV_ASM_REF_FRAME;
    out->offset = v->offset;
    return 1;
  }
  if (rv_asm_global(scope->f, name, out)) {
    return 1;
  }
  if (scope->naked) {
    snprintf(error, capacity,
             "`{%s}` is not a global, and a @naked function has no frame "
             "for a local",
             name);
  } else {
    snprintf(error, capacity,
             "`{%s}` names no local, parameter or global in scope", name);
  }
  return 0;
}

static int rv_lower_asm(RvFunc *f, const IRInstruction *in, int naked) {
  RvAsmScope scope;
  RiscvAsmEnv env;
  char error[512];
  int line = 0;
  if (!in->text || !in->text[0]) {
    return 1;
  }
  scope.f = f;
  scope.naked = naked;
  scope.whole = 0;
  env.resolve = rv_asm_resolve;
  env.context = &scope;
  if (riscv_asm_assemble(f->e, in->text, &env, error, sizeof(error),
                         &line)) {
    return 1;
  }
  f->e->reason[0] = '\0';
  if (scope.whole) {
    riscv_fail(f->e, "%s", error);
    return 0;
  }
  if (in->location.filename && in->location.line) {
    riscv_fail(f->e, "asm block in '%s' at %s:%zu (line %d of the block): %s",
               f->fn->name ? f->fn->name : "?", in->location.filename,
               in->location.line, line,
               error[0] ? error : "it does not assemble");
    return 0;
  }
  riscv_fail(f->e, "asm block in '%s' (line %d of the block): %s",
             f->fn->name ? f->fn->name : "?", line,
             error[0] ? error : "it does not assemble");
  return 0;
}

int rv_assemble_text(RvProgram *p, RiscvEmit *e, const char *text,
                     const char *where) {
  RvFunc f;
  IRInstruction in;
  memset(&f, 0, sizeof(f));
  memset(&in, 0, sizeof(in));
  f.p = p;
  f.e = e;
  in.text = (char *)text;
  {
    IRFunction fn;
    memset(&fn, 0, sizeof(fn));
    fn.name = (char *)where;
    f.fn = &fn;
    return rv_lower_asm(&f, &in, 1);
  }
}

int rv_lower_inline_asm(RvFunc *f, const IRInstruction *in) {
  if (in->op == IR_OP_ASM_RESULT || in->asm_operands) {
    return rv_fail(f, "asm operands bound for a device kernel have no "
                      "RISC-V meaning");
  }
  return rv_lower_asm(f, in, 0);
}

static int rv_naked_step(RvFunc *f, const IRInstruction *in, int *saw_asm) {
  switch (in->op) {
  case IR_OP_NOP:
  case IR_OP_LABEL:
  case IR_OP_DECLARE_LOCAL:
    return 1;
  case IR_OP_RETURN:
    if (in->lhs.kind != IR_OPERAND_NONE) {
      return rv_fail(f, "it is @naked, so it has no frame to return a value "
                        "from; the asm block leaves the result in a0 itself");
    }
    return 1;
  case IR_OP_INLINE_ASM:
    *saw_asm = 1;
    return rv_lower_asm(f, in, 1);
  default:
    return rv_fail(f, "it is @naked: its body may hold only asm blocks "
                      "(found `%s`)",
                   ir_opcode_name(in->op));
  }
}

int rv_lower_naked(RvProgram *p, RvFnInfo *info) {
  RvFunc f;
  size_t i;
  int saw_asm = 0;
  memset(&f, 0, sizeof(f));
  f.p = p;
  f.e = p->e;
  f.fn = info->fn;
  if (!riscv_bind_label(p->e, info->label)) {
    return 0;
  }
  for (i = 0; i < info->fn->instruction_count; i++) {
    const SourceLocation *at = &info->fn->instructions[i].location;
    if (!riscv_emit_note_line(p->e, at->filename, at->line, at->column) ||
        !rv_naked_step(&f, &info->fn->instructions[i], &saw_asm)) {
      return 0;
    }
  }
  if (!saw_asm) {
    return rv_fail(&f, "it is @naked but its body holds no asm block");
  }
  return !riscv_emit_failed(p->e);
}

int rv_check_interrupt(RvFunc *f) {
  const char *ret = f->fn->return_type_name;
  if (f->fn->parameter_count > 0) {
    return rv_fail(f, "it is @interrupt: the CPU enters it with nothing to "
                      "pass, so on RISC-V it takes no parameters");
  }
  if (ret && ret[0] && strcmp(ret, "void") != 0) {
    return rv_fail(f, "it is @interrupt: an interrupt handler returns "
                      "nothing, because mret has nowhere to hand a value");
  }
  return 1;
}

static int rv_interrupt_count(const RvFunc *f) {
  return f->p->abi->e_base ? RV_INTERRUPT_SAVED_E_COUNT
                           : RV_INTERRUPT_SAVED_COUNT;
}

static int rv_interrupt_saved(const RvFunc *f, int i) {
  return f->p->abi->e_base ? RV_INTERRUPT_SAVED_E[i] : RV_INTERRUPT_SAVED[i];
}

static const int rv_interrupt_fregs[] = {0,  1,  2,  3,  4,  5,  6,
                                         7,  10, 11, 12, 13, 14, 15,
                                         16, 17, 28, 29, 30, 31};

static int rv_interrupt_fcount(const RvFunc *f) {
  return riscv_emit_extensions(f->e) & RISCV_EXT_F
             ? (int)(sizeof(rv_interrupt_fregs) / sizeof(rv_interrupt_fregs[0]))
             : 0;
}

static int rv_interrupt_fsize(const RvFunc *f) {
  return riscv_emit_extensions(f->e) & RISCV_EXT_D ? 8 : 4;
}

static int rv_interrupt_fbase(const RvFunc *f) {
  return rv_round(rv_interrupt_count(f) * f->p->word, rv_interrupt_fsize(f));
}

static int rv_interrupt_area(const RvFunc *f) {
  return rv_round(rv_interrupt_fbase(f) +
                      rv_interrupt_fcount(f) * rv_interrupt_fsize(f),
                  f->p->abi->stack_alignment);
}

static int rv_interrupt_floats(RvFunc *f, int save) {
  int at = rv_interrupt_fbase(f);
  int size = rv_interrupt_fsize(f);
  int d = size == 8;
  int i;
  for (i = 0; i < rv_interrupt_fcount(f); i++) {
    if (!(save ? riscv_emit_s(f->e, d ? RISCV_OP_FSD : RISCV_OP_FSW,
                              rv_interrupt_fregs[i], RISCV_SP,
                              at + size * i)
               : riscv_emit_i(f->e, d ? RISCV_OP_FLD : RISCV_OP_FLW,
                              rv_interrupt_fregs[i], RISCV_SP,
                              at + size * i))) {
      return 0;
    }
  }
  return 1;
}

int rv_interrupt_entry(RvFunc *f) {
  int w = f->p->word;
  int i;
  if (!riscv_emit_add_imm(f->e, RISCV_SP, RISCV_SP, -rv_interrupt_area(f))) {
    return 0;
  }
  for (i = 0; i < rv_interrupt_count(f); i++) {
    if (!riscv_emit_store(f->e, rv_word_store(f), rv_interrupt_saved(f, i),
                          RISCV_SP, (int64_t)i * w)) {
      return 0;
    }
  }
  return rv_interrupt_floats(f, 1);
}

int rv_interrupt_exit(RvFunc *f) {
  int w = f->p->word;
  int i;
  if (!riscv_bind_label(f->e, f->epilogue) ||
      !riscv_emit_load(f->e, rv_word_load(f), RISCV_RA, RISCV_S0, -w) ||
      !riscv_emit_load(f->e, rv_word_load(f), RV_AUX, RISCV_S0, -2 * w) ||
      !riscv_emit_i(f->e, RISCV_OP_ADDI, RISCV_SP, RISCV_S0, 0) ||
      !riscv_emit_i(f->e, RISCV_OP_ADDI, RISCV_S0, RV_AUX, 0)) {
    return 0;
  }
  for (i = 0; i < rv_interrupt_count(f); i++) {
    if (!riscv_emit_load(f->e, rv_word_load(f), rv_interrupt_saved(f, i),
                         RISCV_SP, (int64_t)i * w)) {
      return 0;
    }
  }
  return rv_interrupt_floats(f, 0) &&
         riscv_emit_add_imm(f->e, RISCV_SP, RISCV_SP, rv_interrupt_area(f)) &&
         riscv_emit_fixed(f->e, riscv_trap_return_op());
}

typedef struct {
  RvProgram *p;
  void (*mark)(RvProgram *p, void *work, const char *name);
  void *work;
} RvAsmMark;

static void rv_asm_mark_name(void *context, const char *name) {
  RvAsmMark *mark = (RvAsmMark *)context;
  mark->mark(mark->p, mark->work, name);
}

int rv_mark_asm_names(RvProgram *p, const char *text,
                      void (*mark)(RvProgram *p, void *work, const char *name),
                      void *work) {
  RvAsmMark context;
  context.p = p;
  context.mark = mark;
  context.work = work;
  return riscv_asm_each_name(text, rv_asm_mark_name, &context);
}
