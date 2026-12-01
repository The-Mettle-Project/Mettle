#include "ir_optimize_internal.h"
#include "../../common.h"

static MTLC_THREAD_LOCAL unsigned long g_private_array_serial;

static int ir_pa_is_candidate(const IRInstruction *in) {
  return in->op == IR_OP_ADDRESS_SPACE_ALLOC &&
         in->address_space == MTLC_ADDRESS_SPACE_PRIVATE &&
         ir_operand_is_symbol(&in->dest) && in->rhs.kind == IR_OPERAND_INT &&
         in->rhs.int_value > 0 && in->value_type &&
         in->value_type->kind == MTLC_TYPE_POINTER &&
         in->value_type->base_type && in->value_type->base_type->size > 0;
}

static int ir_pa_operand_names(const IROperand *operand, const char *name) {
  return (operand->kind == IR_OPERAND_SYMBOL ||
          operand->kind == IR_OPERAND_TEMP) &&
         operand->name && strcmp(operand->name, name) == 0;
}

static int ir_pa_count_refs(const IRInstruction *in, const char *name) {
  int refs = ir_pa_operand_names(&in->dest, name) +
             ir_pa_operand_names(&in->lhs, name) +
             ir_pa_operand_names(&in->rhs, name);
  for (size_t a = 0; a < in->argument_count; a++) {
    refs += ir_pa_operand_names(&in->arguments[a], name);
  }
  return refs;
}

static int ir_pa_is_access_through(const IRInstruction *in, const char *name) {
  if (ir_pa_count_refs(in, name) != 1) return 0;
  if (in->op == IR_OP_LOAD) return ir_pa_operand_names(&in->lhs, name);
  if (in->op == IR_OP_STORE) return ir_pa_operand_names(&in->dest, name);
  return 0;
}

static int ir_pa_offset_used_only_for_access(const IRFunction *function,
                                             const char *temp, size_t def) {
  for (size_t i = 0; i < function->instruction_count; i++) {
    const IRInstruction *in = &function->instructions[i];
    if (i == def || ir_pa_count_refs(in, temp) == 0) continue;
    if (!ir_pa_is_access_through(in, temp)) return 0;
  }
  return 1;
}

static int ir_pa_offset_is_slot(const IRInstruction *alloc,
                                 const IROperand *offset) {
  long long element = (long long)alloc->value_type->base_type->size;
  return offset->kind == IR_OPERAND_INT && offset->int_value >= 0 &&
         offset->int_value % element == 0 &&
         offset->int_value / element < alloc->rhs.int_value;
}

static int ir_pa_use_is_local(const IRFunction *function, size_t index,
                              const IRInstruction *alloc) {
  const char *name = alloc->dest.name;
  const IRInstruction *in = &function->instructions[index];
  if (ir_pa_is_access_through(in, name)) return 1;
  if (in->op != IR_OP_BINARY || in->is_float || !in->text ||
      strcmp(in->text, "+") != 0 || !ir_operand_is_temp(&in->dest) ||
      !ir_pa_operand_names(&in->lhs, name) ||
      !ir_pa_offset_is_slot(alloc, &in->rhs)) {
    return 0;
  }
  return ir_pa_offset_used_only_for_access(function, in->dest.name, index);
}

static int ir_pa_stays_local(const IRFunction *function, size_t alloc) {
  const IRInstruction *storage = &function->instructions[alloc];
  const char *name = storage->dest.name;
  if (storage->rhs.int_value > IR_SROA_MAX_SLOTS) return 0;
  for (size_t i = 0; i < function->instruction_count; i++) {
    const IRInstruction *in = &function->instructions[i];
    if (i == alloc || ir_pa_count_refs(in, name) == 0) continue;
    if (in->op == IR_OP_ADDRESS_SPACE_ALLOC || in->op == IR_OP_DECLARE_LOCAL ||
        !ir_pa_use_is_local(function, i, storage)) {
      return 0;
    }
  }
  return 1;
}

static int ir_pa_declare(IRInstructionVector *vector, const IRInstruction *alloc) {
  const MtlcType *array = mtlc_type_array(alloc->value_type->base_type,
                                          (size_t)alloc->rhs.int_value);
  if (!array || !array->name) return 0;
  IRInstruction declaration = {0};
  declaration.op = IR_OP_DECLARE_LOCAL;
  declaration.location = alloc->location;
  declaration.dest = ir_operand_symbol(alloc->dest.name);
  declaration.text = mettle_strdup(array->name);
  declaration.value_type = (MtlcType *)array;
  if (!declaration.dest.name || !declaration.text ||
      !ir_instruction_vector_append_move(vector, &declaration)) {
    ir_instruction_destroy_storage(&declaration);
    return 0;
  }
  return 1;
}

static int ir_pa_address(IRInstructionVector *vector, const IRInstruction *use,
                         const char *name, IROperand *slot) {
  char temp[64];
  snprintf(temp, sizeof(temp), ".pa%lu", ++g_private_array_serial);
  IRInstruction address = {0};
  address.op = IR_OP_ADDRESS_OF;
  address.location = use->location;
  address.dest = ir_operand_temp(temp);
  address.lhs = ir_operand_symbol(name);
  if (!address.dest.name || !address.lhs.name ||
      !ir_instruction_vector_append_move(vector, &address)) {
    ir_instruction_destroy_storage(&address);
    return 0;
  }
  mettle_free_string(slot->name);
  *slot = ir_operand_temp(temp);
  return slot->name != NULL;
}

static IROperand *ir_pa_slot(IRInstruction *in, const char *name) {
  if (in->op == IR_OP_STORE) return &in->dest;
  return ir_pa_operand_names(&in->lhs, name) ? &in->lhs : NULL;
}

static int ir_pa_rewrite(IRFunction *function, size_t alloc) {
  const char *name = function->instructions[alloc].dest.name;
  IRInstructionVector vector = {0};
  int ok = 1;
  for (size_t i = 0; ok && i < function->instruction_count; i++) {
    IRInstruction *in = &function->instructions[i];
    if (i == alloc) {
      ok = ir_pa_declare(&vector, in);
      continue;
    }
    IRInstruction cloned = {0};
    ok = ir_clone_instruction_plain(in, &cloned);
    IROperand *slot =
        ok && ir_pa_count_refs(&cloned, name) ? ir_pa_slot(&cloned, name) : NULL;
    ok = ok && (!slot || ir_pa_address(&vector, &cloned, name, slot)) &&
         ir_instruction_vector_append_move(&vector, &cloned);
    if (!ok) ir_instruction_destroy_storage(&cloned);
  }
  ok = ok && ir_function_replace_instructions(function, &vector);
  if (!ok) ir_instruction_vector_destroy(&vector);
  return ok;
}

int ir_localize_private_arrays_pass(IRFunction *function, int *changed) {
  if (!function) return 0;
  for (size_t i = 0; i < function->instruction_count; i++) {
    const IRInstruction *in = &function->instructions[i];
    if (!ir_pa_is_candidate(in) || !ir_pa_stays_local(function, i)) continue;
    if (!ir_pa_rewrite(function, i)) return 0;
    if (changed) *changed = 1;
  }
  return 1;
}
