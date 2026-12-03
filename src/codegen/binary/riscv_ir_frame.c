#include "codegen/binary/riscv_ir_internal.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#define RV_FRAME_LIMIT (INT_MAX / 4)

RvValue *rv_value(RvFunc *f, const char *name) {
  int index;
  if (!name || !rv_map_get(&f->names, name, &index)) {
    return NULL;
  }
  return &f->values[index];
}

static RvValue *rv_add_value(RvFunc *f, const char *name, RvValKind kind) {
  RvValue *v;
  if (f->value_count == f->value_cap) {
    size_t cap = f->value_cap ? f->value_cap * 2 : 64;
    RvValue *grown = realloc(f->values, cap * sizeof(*grown));
    if (!grown) {
      rv_fail(f, "out of memory numbering values");
      return NULL;
    }
    f->values = grown;
    f->value_cap = cap;
  }
  if (!rv_map_put(&f->names, name, (int)f->value_count)) {
    rv_fail(f, "out of memory indexing values");
    return NULL;
  }
  v = &f->values[f->value_count++];
  memset(v, 0, sizeof(*v));
  v->name = name;
  v->kind = kind;
  v->offset = 0;
  return v;
}

static int rv_alloc(RvFunc *f, int size, int alignment) {
  int align = alignment < RV_SLOT ? RV_SLOT : alignment;
  if (size < RV_SLOT) {
    size = RV_SLOT;
  }
  if (size > RV_FRAME_LIMIT - f->cursor) {
    rv_fail(f, "the frame exceeds %d bytes", RV_FRAME_LIMIT);
    return 0;
  }
  f->cursor = rv_round(f->cursor + rv_round(size, RV_SLOT), align);
  return -f->cursor;
}

int rv_frame_alloc(RvFunc *f, int size, int alignment) {
  return rv_alloc(f, size, alignment);
}

static int rv_slot_size(RvFunc *f, const MtlcType *type) {
  int size = rv_type_size(type, f->p->word);
  if (!rv_type_is_aggregate(type)) {
    return RV_SLOT;
  }
  return rv_round(size > 0 ? size : 1, RV_SLOT);
}

static const MtlcType *rv_param_type(RvFunc *f, size_t i) {
  const IRModuleSymbol *self = rv_module_function(f->p, f->fn->name);
  if (self && i < self->param_count && self->param_types &&
      self->param_types[i]) {
    return self->param_types[i];
  }
  if (f->fn->parameter_types) {
    return rv_lookup_type(f->p, f->fn->parameter_types[i]);
  }
  return NULL;
}

static int rv_add_params(RvFunc *f) {
  size_t i;
  for (i = 0; i < f->fn->parameter_count; i++) {
    RvValue *v = rv_add_value(f, f->fn->parameter_names[i], RV_VAL_PARAM);
    if (!v) {
      return 0;
    }
    v->type = rv_param_type(f, i);
  }
  return 1;
}

static const MtlcType *rv_declared_type(RvFunc *f, const IRInstruction *in) {
  if (in->value_type) {
    return in->value_type;
  }
  return rv_lookup_type(f->p, in->text);
}

static int rv_add_locals(RvFunc *f) {
  size_t i;
  for (i = 0; i < f->fn->instruction_count; i++) {
    const IRInstruction *in = &f->fn->instructions[i];
    RvValue *v;
    if (in->op != IR_OP_DECLARE_LOCAL || in->dest.kind != IR_OPERAND_SYMBOL ||
        !in->dest.name) {
      continue;
    }
    v = rv_value(f, in->dest.name);
    if (v) {
      const MtlcType *t = rv_declared_type(f, in);
      if (t && v->kind == RV_VAL_LOCAL && rv_slot_size(f, t) > v->size) {
        v->size = rv_slot_size(f, t);
      }
      continue;
    }
    v = rv_add_value(f, in->dest.name, RV_VAL_LOCAL);
    if (!v) {
      return 0;
    }
    v->type = rv_declared_type(f, in);
    if (!v->type) {
      return rv_fail(f, "local '%s' has type '%s', which is not registered",
                     in->dest.name, in->text ? in->text : "?");
    }
  }
  return 1;
}

static int rv_resolve_symbol(RvFunc *f, const char *name) {
  const IRModuleSymbol *symbol = ir_program_lookup_symbol(f->p->prog, name);
  RvValue *v;
  RvFnInfo *info = rv_find_fn(f->p, name);
  RvValKind kind;
  if (symbol && symbol->kind == IR_MODSYM_VARIABLE) {
    kind = RV_VAL_GLOBAL;
  } else if (symbol && symbol->kind == IR_MODSYM_CONSTANT) {
    kind = RV_VAL_CONST;
  } else if (info || (symbol && symbol->kind == IR_MODSYM_FUNCTION)) {
    kind = RV_VAL_FUNC;
  } else {
    return rv_fail(f, "'%s' is neither a local, a parameter nor a module "
                      "symbol",
                   name);
  }
  v = rv_add_value(f, name, kind);
  if (!v) {
    return 0;
  }
  v->symbol = symbol;
  v->type = symbol ? symbol->type : NULL;
  return 1;
}

static int rv_note_operand(RvFunc *f, const IROperand *op) {
  RvValue *v;
  if ((op->kind != IR_OPERAND_TEMP && op->kind != IR_OPERAND_SYMBOL) ||
      !op->name) {
    return 1;
  }
  v = rv_value(f, op->name);
  if (v) {
    v->uses++;
    return 1;
  }
  if (op->kind == IR_OPERAND_SYMBOL) {
    return rv_resolve_symbol(f, op->name);
  }
  v = rv_add_value(f, op->name, RV_VAL_TEMP);
  if (v) {
    v->uses = 1;
  }
  return v != NULL;
}

static int rv_note_operands(RvFunc *f) {
  size_t i;
  size_t k;
  for (i = 0; i < f->fn->instruction_count; i++) {
    const IRInstruction *in = &f->fn->instructions[i];
    if (in->op == IR_OP_DECLARE_LOCAL || in->op == IR_OP_LABEL ||
        in->op == IR_OP_JUMP) {
      continue;
    }
    if (!rv_note_operand(f, &in->dest) || !rv_note_operand(f, &in->lhs) ||
        !rv_note_operand(f, &in->rhs)) {
      return 0;
    }
    for (k = 0; k < in->argument_count; k++) {
      if (!rv_note_operand(f, &in->arguments[k])) {
        return 0;
      }
    }
  }
  return 1;
}

void rv_value_slot(RvFunc *f, RvValue *v) {
  int size;
  if (v->kind == RV_VAL_TEMP) {
    v->offset = rv_alloc(f, RV_SLOT, RV_SLOT);
    return;
  }
  if (v->kind != RV_VAL_LOCAL && v->kind != RV_VAL_PARAM) {
    return;
  }
  size = rv_slot_size(f, v->type);
  if (v->size > size) {
    size = v->size;
  }
  v->size = size;
  v->offset = rv_alloc(f, size, rv_type_alignment(v->type, 16));
}

int rv_assign_slots(RvFunc *f) {
  size_t i;
  for (i = 0; i < f->value_count && !riscv_emit_failed(f->e); i++) {
    rv_value_slot(f, &f->values[i]);
  }
  return !riscv_emit_failed(f->e);
}

static int rv_call_slots(RvFunc *f) {
  size_t i;
  int copy_max = 0;
  f->call_buffer = calloc(f->fn->instruction_count + 1, sizeof(int));
  if (!f->call_buffer) {
    return rv_fail(f, "out of memory laying out calls");
  }
  if (rv_freg_wide(f->p, f->fn->name, NULL) && !f->float_slot) {
    f->float_slot = rv_alloc(f, 8, 8);
  }
  for (i = 0; i < f->fn->instruction_count; i++) {
    const IRInstruction *in = &f->fn->instructions[i];
    int stack = 0;
    int copy = 0;
    int buffer = 0;
    if ((rv_hard_float_pair(f->p, in) || rv_freg_wide(f->p, NULL, in)) &&
        !f->float_slot) {
      f->float_slot = rv_alloc(f, 8, 8);
    }
    if ((in->op != IR_OP_CALL && in->op != IR_OP_CALL_INDIRECT) ||
        rv_is_builtin_call(f->p, in)) {
      continue;
    }
    if (!rv_call_stack_bytes(f, in, &stack, &copy, &buffer)) {
      return 0;
    }
    f->outgoing = stack > f->outgoing ? stack : f->outgoing;
    copy_max = copy > copy_max ? copy : copy_max;
    if (buffer > 0) {
      f->call_buffer[i] = rv_alloc(f, buffer, 16);
    }
  }
  if (copy_max > 0) {
    f->arg_copy = rv_alloc(f, copy_max, 16);
    f->arg_copy_size = copy_max;
  }
  return !riscv_emit_failed(f->e);
}

static const MtlcType *rv_return_type(RvFunc *f) {
  const IRModuleSymbol *self = rv_module_function(f->p, f->fn->name);
  if (self && self->return_type) {
    return self->return_type;
  }
  return rv_lookup_type(f->p, f->fn->return_type_name);
}

int rv_function_layout(RvFunc *f) {
  size_t expected = f->fn->instruction_count * 2 + f->fn->parameter_count;
  if (!rv_map_init(&f->names, expected) || !rv_map_init(&f->labels, 16)) {
    return rv_fail(f, "out of memory");
  }
  f->cursor = 2 * f->p->word;
  f->return_type = rv_return_type(f);
  if (rv_type_is_float(f->return_type)) {
    return rv_fail(f, "it returns floating point, which RV%dIM cannot lower",
                   f->p->xlen);
  }
  if (rv_type_is_aggregate(f->return_type) &&
      riscv_return_in_memory(f->p->abi,
                             rv_type_size(f->return_type, f->p->word))) {
    f->sret_slot = rv_alloc(f, f->p->word, f->p->word);
  }
  if (f->p->abi->e_base) {
    f->saved |= 1u;
    f->save_area = rv_frame_alloc(f, f->p->word, f->p->word);
  }
  if (!rv_add_params(f) || !rv_add_locals(f) || !rv_note_operands(f) ||
      !rv_plan_homes(f) || (!f->planned && !rv_assign_slots(f)) ||
      !rv_call_slots(f)) {
    return 0;
  }
  if (f->outgoing > RV_FRAME_LIMIT - f->cursor) {
    return rv_fail(f, "the frame exceeds %d bytes", RV_FRAME_LIMIT);
  }
  f->frame = rv_round(f->cursor + f->outgoing, f->p->abi->stack_alignment);
  return 1;
}

void rv_function_free(RvFunc *f) {
  rv_map_free(&f->names);
  rv_map_free(&f->labels);
  free(f->values);
  free(f->call_buffer);
  f->values = NULL;
  f->call_buffer = NULL;
}

int rv_declare_local(RvFunc *f, const IRInstruction *in) {
  RvValue *v = in->dest.kind == IR_OPERAND_SYMBOL ? rv_value(f, in->dest.name)
                                                  : NULL;
  const MtlcType *t = rv_declared_type(f, in);
  if (v && v->kind == RV_VAL_LOCAL && t) {
    v->type = t;
  }
  return 1;
}

int rv_slot_address(RvFunc *f, int rd, int offset) {
  return riscv_emit_add_imm(f->e, rd, RISCV_S0, offset);
}

int rv_label(RvFunc *f, const char *name) {
  int label;
  if (!name) {
    rv_fail(f, "a branch has no target label");
    return -1;
  }
  if (rv_map_get(&f->labels, name, &label)) {
    return label;
  }
  label = riscv_new_label(f->e);
  if (label < 0 || !rv_map_put(&f->labels, name, label)) {
    rv_fail(f, "cannot create label '%s'", name);
    return -1;
  }
  return label;
}
