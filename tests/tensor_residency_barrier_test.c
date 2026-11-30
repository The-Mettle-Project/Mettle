#include "ir/ir.h"

#include <stdio.h>
#include <stdlib.h>

static int append_mma(IRFunction *function, IROpcode op,
                      IRTensorResidencyRole role, const char *c_name) {
  IRTensorAux aux = {0};
  aux.mma = mtlc_tensor_mma_f16_f32_m16n16k16_desc();
  IROperand arguments[4] = {ir_operand_symbol("a"), ir_operand_symbol("b"),
                            ir_operand_symbol(c_name), ir_operand_symbol("d")};
  IRInstruction instruction = {0};
  instruction.op = op;
  instruction.tensor = &aux;
  instruction.tensor_mma_count = 1;
  instruction.tensor_residency_id = 1;
  instruction.tensor_residency_role = role;
  instruction.tensor_residency_scope = IR_TENSOR_RESIDENCY_SCOPE_REGION;
  instruction.arguments = arguments;
  instruction.argument_count = 4;
  int ok = ir_function_append_instruction(function, &instruction);
  for (size_t i = 0; i < 4; i++) ir_operand_destroy(&arguments[i]);
  return ok;
}

static int append_barrier(IRFunction *function, unsigned regions) {
  IRInstruction instruction = {0};
  instruction.op = IR_OP_BARRIER;
  instruction.memory_scope = MTLC_MEMORY_SCOPE_WORKGROUP;
  instruction.memory_order = MTLC_MEMORY_ORDER_ACQ_REL;
  instruction.memory_regions = regions;
  return ir_function_append_instruction(function, &instruction);
}

static int append_return(IRFunction *function) {
  IRInstruction instruction = {0};
  instruction.op = IR_OP_RETURN;
  return ir_function_append_instruction(function, &instruction);
}

static int region_with_barrier_accepted(unsigned regions, int *accepted) {
  static const char *names[] = {"a", "b", "c", "d"};
  static const char *types[] = {"uint16*", "uint16*", "float32*", "float32*"};
  const MtlcType *half_pointer = mtlc_type_pointer_in(
      mtlc_type_scalar(MTLC_TYPE_UINT16), MTLC_ADDRESS_SPACE_GLOBAL);
  const MtlcType *float_pointer = mtlc_type_pointer_in(
      mtlc_type_scalar(MTLC_TYPE_FLOAT32), MTLC_ADDRESS_SPACE_GLOBAL);
  MtlcType *param_types[4] = {
      (MtlcType *)half_pointer, (MtlcType *)half_pointer,
      (MtlcType *)float_pointer, (MtlcType *)float_pointer};
  IRProgram *program = ir_program_create();
  IRFunction *function = ir_function_create("k");
  if (!program || !function || !half_pointer || !float_pointer) return 0;
  function->is_kernel = 1;
  IRModuleSymbol symbol = {0};
  symbol.name = "k";
  symbol.kind = IR_MODSYM_FUNCTION;
  symbol.has_body = 1;
  symbol.is_kernel = 1;
  symbol.param_types = param_types;
  symbol.param_count = 4;
  if (!ir_function_set_parameters(function, names, types, 4) ||
      !append_mma(function, IR_OP_TENSOR_MMA, IR_TENSOR_RESIDENCY_START,
                  "c") ||
      !append_mma(function, IR_OP_TENSOR_MMA, IR_TENSOR_RESIDENCY_UPDATE,
                  "d") ||
      !append_barrier(function, regions) ||
      !append_mma(function, IR_OP_TENSOR_COMMIT, IR_TENSOR_RESIDENCY_COMMIT,
                  "c") ||
      !append_return(function) || !ir_program_add_symbol(program, &symbol) ||
      !ir_program_add_function(program, function)) {
    ir_program_destroy(program);
    return 0;
  }
  IRGpuCallGraph graph;
  char *error = NULL;
  *accepted = ir_program_build_gpu_call_graph(program, &graph, &error);
  if (*accepted) {
    ir_gpu_call_graph_destroy(&graph);
  } else if (error) {
    fprintf(stderr, "%s\n", error);
  }
  free(error);
  ir_program_destroy(program);
  return 1;
}

int main(void) {
  int workgroup_only = 0;
  int device = 0;
  if (!region_with_barrier_accepted(MTLC_MEMORY_REGION_WORKGROUP,
                                    &workgroup_only) ||
      !region_with_barrier_accepted(
          MTLC_MEMORY_REGION_WORKGROUP | MTLC_MEMORY_REGION_GLOBAL, &device))
    return 2;
  if (!workgroup_only) {
    fprintf(stderr, "a workgroup barrier inside a device accumulator's region was refused\n");
    return 1;
  }
  if (device) {
    fprintf(stderr, "a device barrier before the commit of a device accumulator was accepted\n");
    return 1;
  }
  printf("tensor residency barrier: ok\n");
  return 0;
}
