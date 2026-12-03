#include "codegen/binary/riscv_ir_internal.h"

#include <stdlib.h>
#include <string.h>

static int rv_prologue(RvFunc *f) {
  int w = f->p->word;
  RiscvEmit *e = f->e;
  return riscv_emit_add_imm(e, RISCV_SP, RISCV_SP, -(int64_t)f->frame) &&
         riscv_emit_store(e, rv_word_store(f), RISCV_RA, RISCV_SP,
                          f->frame - w) &&
         riscv_emit_store(e, rv_word_store(f), RISCV_S0, RISCV_SP,
                          f->frame - 2 * w) &&
         riscv_emit_add_imm(e, RISCV_S0, RISCV_SP, f->frame) &&
         rv_save_homes(f, 0);
}

static int rv_epilogue(RvFunc *f) {
  int w = f->p->word;
  RiscvEmit *e = f->e;
  return riscv_bind_label(e, f->epilogue) && rv_save_homes(f, 1) &&
         riscv_emit_load(e, rv_word_load(f), RISCV_RA, RISCV_S0, -w) &&
         riscv_emit_load(e, rv_word_load(f), RV_AUX, RISCV_S0, -2 * w) &&
         riscv_emit_i(e, RISCV_OP_ADDI, RISCV_SP, RISCV_S0, 0) &&
         riscv_emit_i(e, RISCV_OP_ADDI, RISCV_S0, RV_AUX, 0) &&
         riscv_emit_i(e, RISCV_OP_JALR, RISCV_ZERO, RISCV_RA, 0);
}

static int rv_lower_branch(RvFunc *f, const IRInstruction *in) {
  int label = rv_label(f, in->text);
  int x;
  int y;
  if (label < 0 || !rv_use(f, &in->lhs, RV_X, &x)) {
    return 0;
  }
  if (in->op == IR_OP_BRANCH_ZERO) {
    return riscv_emit_branch(f->e, RISCV_OP_BEQ, x, RISCV_ZERO, label);
  }
  return rv_use(f, &in->rhs, RV_Y, &y) &&
         riscv_emit_branch(f->e, RISCV_OP_BEQ, x, y, label);
}

static int rv_lower_control(RvFunc *f, const IRInstruction *in, int *done) {
  int label;
  *done = 1;
  switch (in->op) {
  case IR_OP_NOP:
  case IR_OP_PREFETCH:
    return 1;
  case IR_OP_DECLARE_LOCAL:
    return rv_declare_local(f, in);
  case IR_OP_LABEL:
    label = rv_label(f, in->text);
    return label >= 0 && riscv_bind_label(f->e, label);
  case IR_OP_JUMP:
    label = rv_label(f, in->text);
    return label >= 0 && riscv_emit_jump(f->e, label);
  case IR_OP_BRANCH_ZERO:
  case IR_OP_BRANCH_EQ:
    return f->p->lower->branch(f, in);
  case IR_OP_RETURN:
    return f->p->lower->ret(f, in);
  default:
    *done = 0;
    return 1;
  }
}

static int rv_lower_value(RvFunc *f, const IRInstruction *in, size_t index) {
  const RvLowering *l = f->p->lower;
  switch (in->op) {
  case IR_OP_ASSIGN:
    return l->assign(f, in);
  case IR_OP_ADDRESS_OF:
    return rv_lower_address_of(f, in);
  case IR_OP_LOAD:
    return l->load(f, in);
  case IR_OP_STORE:
    return l->store(f, in);
  case IR_OP_BINARY:
    return l->binary(f, in);
  case IR_OP_UNARY:
    return l->unary(f, in);
  case IR_OP_CAST:
    return l->cast(f, in);
  case IR_OP_SELECT:
    return l->select(f, in);
  case IR_OP_MEMCPY_INLINE:
    return rv_lower_memcpy(f, in);
  case IR_OP_CALL:
  case IR_OP_CALL_INDIRECT:
    return l->call(f, in, index);
  case IR_OP_INLINE_ASM:
  case IR_OP_ASM_RESULT:
    return rv_lower_inline_asm(f, in);
  case IR_OP_NEW:
    return rv_fail(f, "'new' cannot allocate in a function named "
                      "mettle_heap_*; that prefix belongs to the heap's own "
                      "routines, which 'new' calls, so rename the function");
  default:
    return rv_fail(f, "%s has no RISC-V lowering", ir_opcode_name(in->op));
  }
}

static int rv_lower_body(RvFunc *f) {
  size_t i;
  const IRFunction *fn = f->fn;
  for (i = 0; i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    int done = 0;
    if (!riscv_emit_note_line(f->e, in->location.filename, in->location.line,
                              in->location.column)) {
      return 0;
    }
    if (i + 1 < fn->instruction_count) {
      int fused = f->p->lower->fuse(f, in, &fn->instructions[i + 1]);
      if (fused < 0) {
        return 0;
      }
      if (fused) {
        i++;
        continue;
      }
    }
    if (!rv_lower_control(f, in, &done)) {
      return 0;
    }
    if (!done && !rv_lower_value(f, in, i)) {
      return 0;
    }
  }
  return 1;
}

static const RvLowering rv_word_lowering = {
    rv_lower_binary, rv_lower_unary,  rv_lower_cast,
    rv_lower_select, rv_lower_load,   rv_lower_store,
    rv_lower_assign, rv_lower_branch, rv_lower_return,
    rv_lower_call,   rv_try_fuse_branch};

const RvLowering *rv_word_lowering_table(void) { return &rv_word_lowering; }

static int rv_debug_wanted(const RvFunc *f) {
  return f->p->debug_frames && !f->fn->is_naked && !f->fn->is_interrupt;
}

static int rv_debug_body(RvFunc *f, RvFnInfo *info) {
  if (!rv_debug_wanted(f)) {
    return 1;
  }
  info->debug_body = riscv_new_label(f->e);
  return info->debug_body >= 0 && riscv_bind_label(f->e, info->debug_body);
}

static void rv_debug_record(RvFunc *f, RvFnInfo *info) {
  size_t k;
  size_t n = 0;
  free(info->debug_names);
  free(info->debug_offsets);
  info->debug_slots = 0;
  info->debug_count = 0;
  info->debug_names = calloc(f->value_count + 1, sizeof(*info->debug_names));
  info->debug_offsets = calloc(f->value_count + 1, sizeof(int));
  if (!info->debug_names || !info->debug_offsets) {
    return;
  }
  for (k = 0; k < f->value_count; k++) {
    const RvValue *v = &f->values[k];
    if ((v->kind == RV_VAL_LOCAL || v->kind == RV_VAL_PARAM) && !v->home &&
        !v->home_hi && v->offset < 0 && v->name) {
      info->debug_names[n] = v->name;
      info->debug_offsets[n++] = v->offset;
    }
  }
  info->debug_count = n;
  info->debug_end = f->epilogue;
  info->debug_slots = 1;
}

int rv_lower_function(RvProgram *p, RvFnInfo *info) {
  RvFunc f;
  int ok;
  int mir = rv_mir_lower_function(p, info);
  if (mir >= 0) {
    return mir;
  }
  memset(&f, 0, sizeof(f));
  f.p = p;
  f.e = p->e;
  f.fn = info->fn;
  if ((info->fn->is_naked || info->fn->is_interrupt) &&
      !riscv_emit_align(p->e, 4)) {
    return 0;
  }
  if (info->fn->is_naked) {
    return rv_lower_naked(p, info);
  }
  if (info->fn->is_interrupt && !rv_check_interrupt(&f)) {
    return 0;
  }
  f.epilogue = riscv_new_label(p->e);
  ok = f.epilogue >= 0 && rv_function_layout(&f) &&
       riscv_bind_label(p->e, info->label) &&
       riscv_emit_note_line(p->e, info->fn->location.filename,
                            info->fn->location.line,
                            info->fn->location.column) &&
       (!info->fn->is_interrupt || rv_interrupt_entry(&f)) &&
       rv_prologue(&f) && rv_home_parameters(&f) &&
       rv_debug_body(&f, info) && rv_lower_body(&f) &&
       (info->fn->is_interrupt ? rv_interrupt_exit(&f) : rv_epilogue(&f));
  if (ok && rv_debug_wanted(&f)) {
    rv_debug_record(&f, info);
  }
  rv_function_free(&f);
  return ok && !riscv_emit_failed(p->e);
}
