#include "ir_lowering_internal.h"
#include "ir_explain_ledger.h"
#include "frontend/mtlc_frontend.h"
#include "codegen/target.h"

int ir_lower_statement_or_expression(IRLoweringContext *context,
                                            IRFunction *function,
                                            ASTNode *node) {
  if (!node) {
    return 1;
  }
  switch (node->type) {
  case AST_VAR_DECLARATION:
  case AST_ASSIGNMENT:
  case AST_FUNCTION_CALL:
  case AST_GPU_LAUNCH:
  case AST_RETURN_STATEMENT:
  case AST_IF_STATEMENT:
  case AST_WHILE_STATEMENT:
  case AST_FOR_STATEMENT:
  case AST_SWITCH_STATEMENT:
  case AST_MATCH_STATEMENT:
  case AST_BREAK_STATEMENT:
  case AST_CONTINUE_STATEMENT:
  case AST_DEFER_STATEMENT:
  case AST_ERRDEFER_STATEMENT:
  case AST_INLINE_ASM:
  case AST_PROGRAM:
  case AST_YIELD_STATEMENT:
    return ir_lower_statement_with_defers(context, function, node, NULL);
  default: {
    IROperand ignored = ir_operand_none();
    int ok = ir_lower_expression(context, function, node, &ignored);
    ir_operand_destroy(&ignored);
    return ok;
  }
  }
}

static int ir_lower_layout_query(IRLoweringContext *context,
                                 IRFunction *function, ASTNode *expression,
                                 IROperand *out_value);

static int ir_lower_layout_copy(IRLoweringContext *context,
                                IRFunction *function, ASTNode *expression,
                                CallExpression *call) {
  Type *destination_type =
      ir_infer_expression_type(context, call->arguments[0]);
  Type *source_type = ir_infer_expression_type(context, call->arguments[1]);
  IROperand destination = ir_operand_none();
  IROperand source = ir_operand_none();
  IROperand counter = ir_operand_none();
  IROperand limit;
  IROperand columns;
  IROperand element_size;
  char *counter_name = ir_new_label_name(context, "layout_i");
  char *top_label = ir_new_label_name(context, "layout_top");
  char *end_label = ir_new_label_name(context, "layout_end");
  long long total;
  int ok = 0;

  if (!destination_type || !source_type || !counter_name || !top_label ||
      !end_label) {
    goto done;
  }
  total = (long long)destination_type->view_extents[0] *
          (long long)destination_type->view_extents[1];
  limit = ir_operand_int(total);
  columns = ir_operand_int((long long)destination_type->view_extents[1]);
  element_size = ir_operand_int(
      (long long)ir_type_array_element_stride(destination_type->base_type));
  if (!ir_lower_expression(context, function, call->arguments[0],
                           &destination) ||
      !ir_lower_expression(context, function, call->arguments[1], &source)) {
    goto done;
  }
  if (!ir_emit_local_declaration(context, function, counter_name, "int32",
                                 expression->location)) {
    goto done;
  }
  counter = ir_operand_symbol(counter_name);
  if (!counter.name) {
    goto done;
  }
  {
    IRInstruction start = {0};
    start.op = IR_OP_ASSIGN;
    start.location = expression->location;
    start.dest = ir_clone_operand_local(&counter);
    start.lhs = ir_operand_int(0);
    if (!ir_emit(context, function, &start)) {
      ir_operand_destroy(&start.dest);
      goto done;
    }
    ir_operand_destroy(&start.dest);
  }
  if (!ir_emit_label_instruction(context, function, top_label,
                                 expression->location)) {
    goto done;
  }
  {
    IROperand still_going = ir_operand_none();
    IRInstruction branch = {0};
    if (!ir_emit_binary_temp(context, function, "<", &counter, &limit,
                             expression->location, &still_going)) {
      goto done;
    }
    branch.op = IR_OP_BRANCH_ZERO;
    branch.location = expression->location;
    branch.lhs = still_going;
    branch.text = end_label;
    if (!ir_emit(context, function, &branch)) {
      ir_operand_destroy(&still_going);
      goto done;
    }
    ir_operand_destroy(&still_going);
  }
  {
    IROperand row = ir_operand_none();
    IROperand column = ir_operand_none();
    IROperand source_offset = ir_operand_none();
    IROperand destination_offset = ir_operand_none();
    IROperand source_bytes = ir_operand_none();
    IROperand destination_bytes = ir_operand_none();
    IROperand source_address = ir_operand_none();
    IROperand destination_address = ir_operand_none();
    IROperand value = ir_operand_none();
    IRInstruction load = {0};
    IRInstruction store = {0};
    IRInstruction step = {0};
    int inner = 0;
    if (!ir_emit_binary_temp(context, function, "/", &counter, &columns,
                             expression->location, &row) ||
        !ir_emit_binary_temp(context, function, "%", &counter, &columns,
                             expression->location, &column) ||
        !ir_lower_static_view_offset(context, function, source_type, &row,
                                     &column, expression->location,
                                     &source_offset) ||
        !ir_lower_static_view_offset(context, function, destination_type, &row,
                                     &column, expression->location,
                                     &destination_offset) ||
        !ir_emit_binary_temp(context, function, "*", &source_offset,
                             &element_size, expression->location,
                             &source_bytes) ||
        !ir_emit_binary_temp(context, function, "*", &destination_offset,
                             &element_size, expression->location,
                             &destination_bytes) ||
        !ir_emit_binary_temp(context, function, "+", &source, &source_bytes,
                             expression->location, &source_address) ||
        !ir_emit_binary_temp(context, function, "+", &destination,
                             &destination_bytes, expression->location,
                             &destination_address) ||
        !ir_make_temp_operand(context, &value)) {
      goto inner_done;
    }
    load.op = IR_OP_LOAD;
    load.location = expression->location;
    load.dest = value;
    load.lhs = ir_clone_operand_local(&source_address);
    load.rhs = ir_operand_int(
        (long long)ir_type_array_element_stride(source_type->base_type));
    load.is_float = source_type->base_type &&
                    (source_type->base_type->kind == TYPE_FLOAT32 ||
                     source_type->base_type->kind == TYPE_FLOAT64);
    load.value_type = mtlc_type_from_frontend(source_type);
    ir_load_apply_pointer_unsigned(&load, source_type->base_type);
    if (!ir_emit(context, function, &load)) {
      ir_operand_destroy(&load.lhs);
      goto inner_done;
    }
    ir_operand_destroy(&load.lhs);
    store.op = IR_OP_STORE;
    store.location = expression->location;
    store.dest = ir_clone_operand_local(&destination_address);
    store.lhs = ir_clone_operand_local(&value);
    store.rhs = ir_operand_int(
        (long long)ir_type_array_element_stride(destination_type->base_type));
    store.is_float = load.is_float;
    store.value_type = mtlc_type_from_frontend(destination_type);
    if (!ir_emit(context, function, &store)) {
      ir_operand_destroy(&store.dest);
      ir_operand_destroy(&store.lhs);
      goto inner_done;
    }
    ir_operand_destroy(&store.dest);
    ir_operand_destroy(&store.lhs);
    step.op = IR_OP_BINARY;
    step.location = expression->location;
    step.dest = ir_clone_operand_local(&counter);
    step.text = (char *)"+";
    step.lhs = ir_clone_operand_local(&counter);
    step.rhs = ir_operand_int(1);
    if (!ir_emit(context, function, &step)) {
      ir_operand_destroy(&step.dest);
      ir_operand_destroy(&step.lhs);
      goto inner_done;
    }
    ir_operand_destroy(&step.dest);
    ir_operand_destroy(&step.lhs);
    inner = 1;
  inner_done:
    ir_operand_destroy(&row);
    ir_operand_destroy(&column);
    ir_operand_destroy(&source_offset);
    ir_operand_destroy(&destination_offset);
    ir_operand_destroy(&source_bytes);
    ir_operand_destroy(&destination_bytes);
    ir_operand_destroy(&source_address);
    ir_operand_destroy(&destination_address);
    ir_operand_destroy(&value);
    if (!inner) {
      goto done;
    }
  }
  if (!ir_emit_jump_instruction(context, function, top_label,
                                expression->location) ||
      !ir_emit_label_instruction(context, function, end_label,
                                 expression->location)) {
    goto done;
  }
  ok = 1;

done:
  ir_operand_destroy(&destination);
  ir_operand_destroy(&source);
  ir_operand_destroy(&counter);
  free(counter_name);
  free(top_label);
  free(end_label);
  return ok;
}

static MtlcType **ir_indirect_slot_types(ASTNode **argument_nodes,
                                        size_t argument_count, size_t lead,
                                        Type **parameter_types,
                                        size_t parameter_count) {
  MtlcType **slot_types = NULL;

  if (argument_count + lead == 0) {
    return NULL;
  }
  slot_types = calloc(argument_count + lead, sizeof(*slot_types));
  if (!slot_types) {
    return NULL;
  }
  for (size_t i = 0; i < argument_count; i++) {
    Type *argument_type =
        argument_nodes && argument_nodes[i] ? argument_nodes[i]->resolved_type
                                            : NULL;
    if (parameter_types && i < parameter_count && parameter_types[i]) {
      argument_type = parameter_types[i];
    }
    if (!argument_type || argument_type->kind == TYPE_STRUCT ||
        argument_type->kind == TYPE_ARRAY ||
        argument_type->kind == TYPE_STRING ||
        argument_type->kind == TYPE_SLICE ||
        argument_type->kind == TYPE_TAGGED_ENUM) {
      continue;
    }
    slot_types[lead + i] = mtlc_type_from_frontend(argument_type);
  }
  return slot_types;
}

static MtlcType **ir_func_ptr_slot_types(ASTNode **argument_nodes,
                                        size_t argument_count, size_t lead,
                                        Type *func_type) {
  if (func_type && func_type->kind == TYPE_FUNCTION_POINTER) {
    return ir_indirect_slot_types(argument_nodes, argument_count, lead,
                                  func_type->fn_param_types,
                                  func_type->fn_param_count);
  }
  return ir_indirect_slot_types(argument_nodes, argument_count, lead, NULL, 0);
}

static int ir_indirect_arg_passes_by_address(Type *type) {
  if (mtlc_target()->arch == MTLC_TARGET_ARCH_AARCH64) {
    return type && type->name &&
           (type->kind == TYPE_STRUCT || type->kind == TYPE_SLICE ||
            type->kind == TYPE_TAGGED_ENUM) &&
           type->size > 8 && type->size <= (size_t)INT_MAX;
  }
  return type && type->name &&
         (type->kind == TYPE_STRUCT || type->kind == TYPE_SLICE ||
          type->kind == TYPE_TAGGED_ENUM) &&
         type->size != 0 && type->size != 1 && type->size != 2 &&
         type->size != 4 && type->size != 8 && type->size <= (size_t)INT_MAX;
}

static int ir_indirect_return_passes_by_pointer(Type *type) {
  if (mtlc_target()->arch == MTLC_TARGET_ARCH_AARCH64) {
    return 0;
  }
  if (mtlc_target_is_riscv()) {
    return type && type->name && type->size <= (size_t)INT_MAX &&
           ir_type_crosses_calls_in_memory(mtlc_type_from_frontend(type));
  }
  return type && type->name &&
         (type->kind == TYPE_STRUCT || type->kind == TYPE_STRING ||
          type->kind == TYPE_SLICE || type->kind == TYPE_TAGGED_ENUM ||
          type->kind == TYPE_ARRAY) &&
         type->size != 0 && type->size != 1 && type->size != 2 &&
         type->size != 4 && type->size != 8 && type->size <= (size_t)INT_MAX;
}

static int ir_make_indirect_return_slot(IRLoweringContext *context,
                                        IRFunction *function, Type *type,
                                        SourceLocation location,
                                        IROperand *out_address) {
  char *slot_name = ir_new_label_name(context, "agg_ret");

  if (!slot_name) {
    ir_set_error(context, "Out of memory while reserving an aggregate return");
    return 0;
  }
  if (!ir_emit_local_declaration(context, function, slot_name, type->name,
                                 location) ||
      !ir_emit_address_of_symbol(context, function, slot_name, location,
                                 out_address)) {
    free(slot_name);
    ir_operand_destroy(out_address);
    return 0;
  }
  free(slot_name);
  return 1;
}

static int ir_pass_aggregate_argument_by_address(IRLoweringContext *context,
                                                 IRFunction *function,
                                                 IROperand *argument,
                                                 Type *type,
                                                 SourceLocation location) {
  char *copy_name = ir_new_label_name(context, "agg_arg");
  IROperand copy_address = ir_operand_none();

  if (!copy_name) {
    ir_set_error(context, "Out of memory while copying aggregate argument");
    return 0;
  }
  if (!ir_emit_local_declaration(context, function, copy_name, type->name,
                                 location) ||
      !ir_emit_address_of_symbol(context, function, copy_name, location,
                                 &copy_address)) {
    free(copy_name);
    ir_operand_destroy(&copy_address);
    return 0;
  }
  free(copy_name);
  if (!ir_try_emit_aggregate_address_memcpy(context, function, &copy_address,
                                            argument, type, location)) {
    ir_operand_destroy(&copy_address);
    ir_set_error(context, "Cannot pass this aggregate through an indirect call");
    return 0;
  }
  ir_operand_destroy(argument);
  *argument = copy_address;
  return 1;
}

static int ir_hold_string_literal_argument(IRLoweringContext *context,
                                           IRFunction *function,
                                           IROperand *argument,
                                           SourceLocation location) {
  char *held_name;
  IRInstruction assign = {0};
  int ok;

  if (argument->kind != IR_OPERAND_STRING) {
    return 1;
  }
  held_name = ir_new_label_name(context, "str_arg");
  if (!held_name) {
    ir_set_error(context, "Out of memory while holding a string argument");
    return 0;
  }
  if (!ir_emit_local_declaration(context, function, held_name, "string",
                                 location)) {
    free(held_name);
    return 0;
  }
  assign.op = IR_OP_ASSIGN;
  assign.location = location;
  assign.dest = ir_operand_symbol(held_name);
  assign.lhs = *argument;
  ok = ir_emit(context, function, &assign);
  ir_operand_destroy(argument);
  *argument = assign.dest;
  free(held_name);
  return ok;
}

static int ir_prepare_indirect_argument(IRLoweringContext *context,
                                        IRFunction *function,
                                        IROperand *argument, Type *type,
                                        SourceLocation location) {
  if (!ir_hold_string_literal_argument(context, function, argument, location)) {
    return 0;
  }
  return !ir_indirect_arg_passes_by_address(type) ||
         ir_pass_aggregate_argument_by_address(context, function, argument,
                                               type, location);
}

static int ir_lower_narrow_digits(void) {
  const MtlcTarget *target = mtlc_target();
  return target && target->arch == MTLC_TARGET_ARCH_RISCV32 &&
         target->os == MTLC_TARGET_OS_NONE;
}

static void ir_declare_interpolation_helper(IRLoweringContext *context,
                                            const char *name) {
  IRModuleSymbol entry = {0};
  MtlcType *params[1];
  if (!context || !context->program || !name || !context->type_checker) {
    return;
  }
  if (ir_program_lookup_symbol(context->program, name)) {
    return;
  }
  params[0] = mtlc_type_from_frontend(context->type_checker->builtin_int64);
  entry.name = (char *)name;
  entry.kind = IR_MODSYM_FUNCTION;
  entry.is_extern = 1;
  entry.type = mtlc_type_from_frontend(context->type_checker->builtin_string);
  entry.return_type = entry.type;
  entry.param_types = params;
  entry.param_count = 1;
  ir_program_add_symbol(context->program, &entry);
}

static void ir_declare_format_helper(IRLoweringContext *context,
                                     const char *name, int text_first) {
  IRModuleSymbol entry = {0};
  MtlcType *params[2];
  if (!context || !context->program || !name || !context->type_checker ||
      ir_program_lookup_symbol(context->program, name)) {
    return;
  }
  params[0] = mtlc_type_from_frontend(
      text_first ? context->type_checker->builtin_string
                 : context->type_checker->builtin_int64);
  params[1] = mtlc_type_from_frontend(context->type_checker->builtin_int64);
  entry.name = (char *)name;
  entry.kind = IR_MODSYM_FUNCTION;
  entry.is_extern = 1;
  entry.type = mtlc_type_from_frontend(context->type_checker->builtin_string);
  entry.return_type = entry.type;
  entry.param_types = params;
  entry.param_count = 2;
  ir_program_add_symbol(context->program, &entry);
}

static void ir_declare_string_concat_helper(IRLoweringContext *context) {
  IRModuleSymbol entry = {0};
  MtlcType *params[2];
  if (!context || !context->program || !context->type_checker) {
    return;
  }
  if (ir_program_lookup_symbol(context->program, "mettle_string_concat")) {
    return;
  }
  params[0] = mtlc_type_from_frontend(context->type_checker->builtin_string);
  params[1] = params[0];
  entry.name = (char *)"mettle_string_concat";
  entry.kind = IR_MODSYM_FUNCTION;
  entry.is_extern = 1;
  entry.type = params[0];
  entry.return_type = entry.type;
  entry.param_types = params;
  entry.param_count = 2;
  ir_program_add_symbol(context->program, &entry);
}

static int ir_lower_interpolation(IRLoweringContext *context,
                                  IRFunction *function,
                                  ASTNode *expression,
                                  IROperand *out_value);
static int ir_lower_interpolation_format(IRLoweringContext *context,
                                         IRFunction *function,
                                         ASTNode *expression,
                                         IROperand *out_value);

static void ir_declare_string_eq_helper(IRLoweringContext *context) {
  IRModuleSymbol entry = {0};
  MtlcType *params[2];
  if (!context || !context->program || !context->type_checker) {
    return;
  }
  if (ir_program_lookup_symbol(context->program, "mettle_string_eq")) {
    return;
  }
  params[0] = mtlc_type_from_frontend(context->type_checker->builtin_string);
  params[1] = params[0];
  entry.name = (char *)"mettle_string_eq";
  entry.kind = IR_MODSYM_FUNCTION;
  entry.is_extern = 1;
  entry.type = mtlc_type_from_frontend(context->type_checker->builtin_int32);
  entry.return_type = entry.type;
  entry.param_types = params;
  entry.param_count = 2;
  ir_program_add_symbol(context->program, &entry);
}

static void ir_declare_string_compare_helper(IRLoweringContext *context) {
  IRModuleSymbol entry = {0};
  MtlcType *params[2];
  if (!context || !context->program || !context->type_checker ||
      ir_program_lookup_symbol(context->program, "mettle_string_compare")) {
    return;
  }
  params[0] = mtlc_type_from_frontend(context->type_checker->builtin_string);
  params[1] = params[0];
  entry.name = (char *)"mettle_string_compare";
  entry.kind = IR_MODSYM_FUNCTION;
  entry.is_extern = 1;
  entry.type = mtlc_type_from_frontend(context->type_checker->builtin_int32);
  entry.return_type = entry.type;
  entry.param_types = params;
  entry.param_count = 2;
  ir_program_add_symbol(context->program, &entry);
}

static void ir_declare_string_free_helper(IRLoweringContext *context) {
  IRModuleSymbol entry = {0};
  MtlcType *params[1];
  if (!context || !context->program || !context->type_checker) {
    return;
  }
  if (ir_program_lookup_symbol(context->program, "mettle_string_free")) {
    return;
  }
  params[0] = mtlc_type_from_frontend(context->type_checker->builtin_string);
  entry.name = (char *)"mettle_string_free";
  entry.kind = IR_MODSYM_FUNCTION;
  entry.is_extern = 1;
  entry.type = mtlc_type_from_frontend(context->type_checker->builtin_int32);
  entry.return_type = entry.type;
  entry.param_types = params;
  entry.param_count = 1;
  ir_program_add_symbol(context->program, &entry);
}

static int ir_interpolated_value_is_owned(IRLoweringContext *context,
                                          ASTNode *argument) {
  Type *type = type_checker_infer_type(context->type_checker, argument);
  if (!type) {
    return 0;
  }
  switch (type->kind) {
    case TYPE_STRING:
    case TYPE_BOOL:
      return 0;
    case TYPE_CHAR:
    case TYPE_INT8:
    case TYPE_INT16:
    case TYPE_INT32:
    case TYPE_INT64:
    case TYPE_UINT8:
    case TYPE_UINT16:
    case TYPE_UINT32:
    case TYPE_UINT64:
    case TYPE_FLOAT32:
    case TYPE_FLOAT64:
    case TYPE_FLOAT16:
    case TYPE_BFLOAT16:
      return 1;
    default:
      return 0;
    }
}

static int ir_call_string_is_owned(IRLoweringContext *context,
                                   CallExpression *call) {
  if (!call || !call->function_name || call->object ||
      call->is_indirect_call) {
    return 0;
  }
  if (strcmp(call->function_name, "__mtl_interp_fmt") == 0) {
    return 1;
  }
  if (strcmp(call->function_name, "__mtl_interp") == 0) {
    return call->argument_count == 1 && call->arguments &&
           ir_interpolated_value_is_owned(context, call->arguments[0]);
  }
  if (type_checker_callee_returns_fresh(context->type_checker,
                                        call->function_name)) {
    return 1;
  }
  for (size_t i = 0; call->arguments && i < call->argument_count; i++) {
    if (type_checker_callee_hands_back(context->type_checker,
                                       call->function_name, i)) {
      return ir_string_temp_is_owned(context, call->arguments[i]);
    }
  }
  return 0;
}

int ir_string_temp_is_owned(IRLoweringContext *context, ASTNode *node) {
  Type *type = NULL;
  if (!context || !node || !context->type_checker) {
    return 0;
  }
  if (node->type == AST_BINARY_EXPRESSION) {
    BinaryExpression *binary = (BinaryExpression *)node->data;
    if (!binary || !binary->operator || strcmp(binary->operator, "+") != 0) {
      return 0;
    }
    type = ir_infer_expression_type(context, node);
    return type && type->kind == TYPE_STRING;
  }
  return node->type == AST_FUNCTION_CALL &&
         ir_call_string_is_owned(context, (CallExpression *)node->data);
}

int ir_emit_string_free(IRLoweringContext *context, IRFunction *function,
                        const IROperand *value, SourceLocation location) {
  IROperand argument[1];
  IRInstruction call = {0};
  if (!context || !function || !value) {
    return 0;
  }
  ir_declare_string_free_helper(context);
  argument[0] = *value;
  call.op = IR_OP_CALL;
  call.location = location;
  call.text = (char *)"mettle_string_free";
  call.arguments = argument;
  call.argument_count = 1;
  return ir_emit(context, function, &call);
}

static int ir_task_argument_is_repeatable(ASTNode *node) {
  int guard = 0;
  while (node && guard++ < 16) {
    if (node->type == AST_CAST_EXPRESSION) {
      CastExpression *cast = (CastExpression *)node->data;
      node = cast ? cast->operand : NULL;
      continue;
    }
    if (node->type == AST_IDENTIFIER) {
      return 1;
    }
    if (node->type == AST_MEMBER_ACCESS) {
      MemberAccess *member = (MemberAccess *)node->data;
      node = member ? member->object : NULL;
      continue;
    }
    if (node->type == AST_UNARY_EXPRESSION) {
      UnaryExpression *unary = (UnaryExpression *)node->data;
      if (!unary || !unary->operator ||
          (strcmp(unary->operator, "&") != 0 &&
           strcmp(unary->operator, "*") != 0)) {
        return 0;
      }
      node = unary->operand;
      continue;
    }
    if (node->type == AST_INDEX_EXPRESSION) {
      ArrayIndexExpression *index = (ArrayIndexExpression *)node->data;
      if (!index || !index->index ||
          (index->index->type != AST_NUMBER_LITERAL &&
           index->index->type != AST_IDENTIFIER)) {
        return 0;
      }
      node = index->array;
      continue;
    }
    return 0;
  }
  return 0;
}

static int ir_emit_task_capture_check(IRLoweringContext *context,
                                      IRFunction *function,
                                      ASTNode *expression,
                                      CallExpression *call) {
  IROperand pointer = ir_operand_none();
  IRInstruction helper = {0};
  int ok = 0;
  ASTNode *argument = NULL;
  if (call->task_capture_argument >= call->argument_count ||
      !call->arguments) {
    return 1;
  }
  argument = call->arguments[call->task_capture_argument];
  if (!ir_task_argument_is_repeatable(argument)) {
    return 1;
  }
  if (!ir_lower_expression(context, function, argument, &pointer)) {
    return 0;
  }
  helper.op = IR_OP_CALL;
  helper.location = expression->location;
  helper.text = "mettle_safety_task_capture_check";
  helper.argument_count = 4;
  helper.arguments = calloc(4, sizeof(IROperand));
  if (!helper.arguments) {
    ir_operand_destroy(&pointer);
    return 0;
  }
  helper.arguments[0] = pointer;
  helper.arguments[1] = ir_operand_string(
      call->task_entry_name ? call->task_entry_name : "?");
  helper.arguments[2] = ir_operand_string(
      context->current_function_name ? context->current_function_name : "?");
  helper.arguments[3] = ir_operand_int((long long)expression->location.line);
  ok = ir_emit(context, function, &helper);
  context->emitted_task_check = 1;
  ir_operand_destroy(&helper.arguments[1]);
  ir_operand_destroy(&helper.arguments[2]);
  free(helper.arguments);
  ir_operand_destroy(&pointer);
  return ok;
}

#if defined(__SIZEOF_INT128__)
typedef __int128 IROverflowWide;
#define IR_OVERFLOW_WIDE 1
#else
#define IR_OVERFLOW_WIDE 0
#endif

static int ir_narrow_type_is_signed(const char *narrow) {
  return narrow && (strcmp(narrow, "int8") == 0 || strcmp(narrow, "int16") == 0 ||
                    strcmp(narrow, "int32") == 0);
}

static int ir_overflow_check_wanted(IRLoweringContext *context,
                                    ASTNode *expression, ASTNode *left_node,
                                    ASTNode *right_node, const char *op,
                                    const struct Type **out_type) {
  const struct Type *type = NULL;
  long long low = 0;
  unsigned long long high = 0;
  *out_type = NULL;
  if (!context->emit_overflow_checks || !expression || !op) {
    return 0;
  }
  if (strcmp(op, "+") != 0 && strcmp(op, "-") != 0 && strcmp(op, "*") != 0) {
    return 0;
  }
  type = expression->resolved_type;
  if (!type || !type_checker_integer_bounds(type, &low, &high)) {
    return 0;
  }
  if (ir_type_is_unsigned_integer(type) || high > (unsigned long long)LLONG_MAX) {
    return 0;
  }
  if (ir_type_is_unsigned_integer(ir_infer_expression_type(context,
                                                           left_node)) ||
      ir_type_is_unsigned_integer(ir_infer_expression_type(context,
                                                           right_node))) {
    return 0;
  }
  *out_type = type;
#if IR_OVERFLOW_WIDE
  if (context->type_checker && left_node && right_node) {
    int a_has_min = 0;
    int a_has_max = 0;
    int b_has_min = 0;
    int b_has_max = 0;
    long long a_min = 0;
    long long a_max = 0;
    long long b_min = 0;
    long long b_max = 0;
    if (type_checker_expression_range(context->type_checker, left_node,
                                      &a_has_min, &a_min, &a_has_max, &a_max) &&
        type_checker_expression_range(context->type_checker, right_node,
                                      &b_has_min, &b_min, &b_has_max, &b_max) &&
        a_has_min && a_has_max && b_has_min && b_has_max && a_min <= a_max &&
        b_min <= b_max) {
      IROverflowWide corners[4];
      IROverflowWide lowest;
      IROverflowWide highest;
      size_t i;
      if (strcmp(op, "+") == 0) {
        corners[0] = (IROverflowWide)a_min + b_min;
        corners[1] = (IROverflowWide)a_min + b_max;
        corners[2] = (IROverflowWide)a_max + b_min;
        corners[3] = (IROverflowWide)a_max + b_max;
      } else if (strcmp(op, "-") == 0) {
        corners[0] = (IROverflowWide)a_min - b_min;
        corners[1] = (IROverflowWide)a_min - b_max;
        corners[2] = (IROverflowWide)a_max - b_min;
        corners[3] = (IROverflowWide)a_max - b_max;
      } else {
        corners[0] = (IROverflowWide)a_min * b_min;
        corners[1] = (IROverflowWide)a_min * b_max;
        corners[2] = (IROverflowWide)a_max * b_min;
        corners[3] = (IROverflowWide)a_max * b_max;
      }
      lowest = corners[0];
      highest = corners[0];
      for (i = 1; i < 4; i++) {
        if (corners[i] < lowest) {
          lowest = corners[i];
        }
        if (corners[i] > highest) {
          highest = corners[i];
        }
      }
      if (lowest >= (IROverflowWide)low &&
          highest <= (IROverflowWide)(long long)high) {
        char detail[224];
        char span[96];
        snprintf(span, sizeof(span), "%lld..%lld", (long long)lowest,
                 (long long)highest);
        snprintf(detail, sizeof(detail),
                 "holds every value the operands can produce here, %s, so the "
                 "check could never fire; consumed by lowering, which decides "
                 "check emission per operation",
                 span);
        g_ir_overflow_proved++;
        ir_explain_type_payoff(expression->location.filename,
                               expression->location.line,
                               context->current_function_name,
                               type->name ? type->name : "?",
                               "no overflow check emitted", detail);
        return 0;
      }
    }
  }
#else
  (void)left_node;
  (void)right_node;
#endif
  return 1;
}

static int ir_lower_call_through_env(IRLoweringContext *context, IRFunction *function, ASTNode *expression, IROperand *out_value, CallExpression *call, int is_func_ptr_var, IROperand destination, IROperand *arguments, IROperand indirect_return_address, Type **call_param_types, size_t call_param_count) {

  if (call->callee_closure_env) {
    size_t lead = 1;
    size_t at = 0;
    IROperand code = ir_operand_none();
    if (indirect_return_address.kind != IR_OPERAND_NONE) {
      lead = 2;
    }
    if (!ir_make_temp_operand(context, &code)) {
      for (size_t i = 0; i < call->argument_count; i++)
        ir_operand_destroy(&arguments[i]);
      free(arguments);
      ir_operand_destroy(&indirect_return_address);
      ir_operand_destroy(&destination);
      return 0;
    }
    IRInstruction load = {0};
    load.op = IR_OP_LOAD;
    load.location = expression->location;
    load.dest = code;
    load.lhs =
        ir_operand_symbol(ir_local_ir_name(context, call->function_name));
    ir_access_set_pointer_width(&load);
    int load_ok = ir_emit(context, function, &load);
    ir_operand_destroy(&load.lhs);
    if (!load_ok) {
      for (size_t i = 0; i < call->argument_count; i++)
        ir_operand_destroy(&arguments[i]);
      free(arguments);
      ir_operand_destroy(&code);
      ir_operand_destroy(&indirect_return_address);
      ir_operand_destroy(&destination);
      return 0;
    }

    IROperand *cargs = calloc(call->argument_count + lead, sizeof(IROperand));
    if (!cargs) {
      for (size_t i = 0; i < call->argument_count; i++)
        ir_operand_destroy(&arguments[i]);
      free(arguments);
      ir_operand_destroy(&code);
      ir_operand_destroy(&indirect_return_address);
      ir_operand_destroy(&destination);
      return 0;
    }
    if (lead == 2) {
      cargs[at++] = indirect_return_address;
      indirect_return_address = ir_operand_none();
    }
    cargs[at++] =
        ir_operand_symbol(ir_local_ir_name(context, call->function_name));
    for (size_t i = 0; i < call->argument_count; i++)
      cargs[at + i] = arguments[i];
    free(arguments);

    IRInstruction cinstr = {0};
    cinstr.op = IR_OP_CALL_INDIRECT;
    cinstr.location = expression->location;
    cinstr.dest = destination;
    cinstr.lhs = code;
    cinstr.effect_signature = call->effect_signature;
    cinstr.value_type = expression->resolved_type
                            ? mtlc_type_from_frontend(expression->resolved_type)
                            : NULL;
    cinstr.arguments = cargs;
    cinstr.argument_count = call->argument_count + lead;
    cinstr.argument_types =
        ir_indirect_slot_types(call->arguments, call->argument_count, lead,
                               call_param_types, call_param_count);
    int ok = ir_emit(context, function, &cinstr);
    free(cinstr.argument_types);
    for (size_t i = 0; i < call->argument_count + lead; i++)
      ir_operand_destroy(&cargs[i]);
    free(cargs);
    ir_operand_destroy(&code);
    if (!ok) {
      ir_operand_destroy(&destination);
      return 0;
    }
    *out_value = destination;
    return 1;
  }

  IROperand *emitted_arguments = arguments;
  size_t emitted_argument_count = call->argument_count;
  IROperand *prefixed_arguments = NULL;
  if (indirect_return_address.kind != IR_OPERAND_NONE) {
    prefixed_arguments = calloc(call->argument_count + 1, sizeof(IROperand));
    if (!prefixed_arguments) {
      for (size_t i = 0; i < call->argument_count; i++)
        ir_operand_destroy(&arguments[i]);
      free(arguments);
      ir_operand_destroy(&indirect_return_address);
      ir_operand_destroy(&destination);
      ir_set_error(context, "Out of memory while lowering an indirect call");
      return 0;
    }
    prefixed_arguments[0] = indirect_return_address;
    indirect_return_address = ir_operand_none();
    for (size_t i = 0; i < call->argument_count; i++)
      prefixed_arguments[i + 1] = arguments[i];
    emitted_arguments = prefixed_arguments;
    emitted_argument_count = call->argument_count + 1;
  }

  IRInstruction instruction = {0};
  instruction.location = expression->location;
  instruction.dest = destination;
  instruction.arguments = emitted_arguments;
  instruction.argument_count = emitted_argument_count;
  instruction.value_type = expression->resolved_type
                               ? mtlc_type_from_frontend(expression->resolved_type)
                               : NULL;

  if (is_func_ptr_var) {
    instruction.op = IR_OP_CALL_INDIRECT;
    instruction.effect_signature = call->effect_signature;
    if (call->c_variadic_fixed > 0) {
      instruction.c_variadic_fixed =
          call->c_variadic_fixed +
          (int)(emitted_argument_count - call->argument_count);
    }
    instruction.argument_types = ir_indirect_slot_types(
        call->arguments, call->argument_count,
        emitted_argument_count - call->argument_count, call_param_types,
        call_param_count);
    instruction.lhs =
        ir_operand_symbol(ir_local_ir_name(context, call->function_name));
    if (instruction.lhs.kind != IR_OPERAND_SYMBOL || !instruction.lhs.name) {
      free(instruction.argument_types);
      ir_operand_destroy(&instruction.lhs);
      for (size_t i = 0; i < emitted_argument_count; i++) {
        ir_operand_destroy(&emitted_arguments[i]);
      }
      free(prefixed_arguments);
      free(arguments);
      ir_operand_destroy(&destination);
      ir_set_error(context,
                   "Out of memory while lowering function pointer call");
      return 0;
    }
  } else {
    instruction.op = IR_OP_CALL;
    instruction.text = call->function_name;
    instruction.intrinsic = ir_intrinsic_from_name(call->function_name);
    if (call->c_variadic_fixed > 0 && mtlc_target_is_riscv()) {
      instruction.argument_types = ir_indirect_slot_types(
          call->arguments, call->argument_count,
          emitted_argument_count - call->argument_count, NULL, 0);
    }
    if (ir_intrinsic_is_atomic(instruction.intrinsic)) {
      instruction.address_space = MTLC_ADDRESS_SPACE_GLOBAL;
      instruction.memory_order = MTLC_MEMORY_ORDER_RELAXED;
      instruction.failure_memory_order = MTLC_MEMORY_ORDER_RELAXED;
      instruction.memory_scope = MTLC_MEMORY_SCOPE_DEVICE;
    }
  }

  if (!ir_emit(context, function, &instruction)) {
    free(instruction.argument_types);
    for (size_t i = 0; i < emitted_argument_count; i++) {
      ir_operand_destroy(&emitted_arguments[i]);
    }
    free(prefixed_arguments);
    free(arguments);
    ir_operand_destroy(&destination);
    return 0;
  }
  free(instruction.argument_types);
  instruction.argument_types = NULL;

  for (size_t i = 0; i < emitted_argument_count; i++) {
    ir_operand_destroy(&emitted_arguments[i]);
  }
  free(prefixed_arguments);
  free(arguments);

  *out_value = destination;
  return 1;
}

static int ir_lower_call_emit(IRLoweringContext *context, IRFunction *function, ASTNode *expression, IROperand *out_value, CallExpression *call, int is_func_ptr_var, IROperand destination, IROperand *arguments, Type **call_param_types, size_t call_param_count) {
  if (call->callee_closure_env || is_func_ptr_var) {
    for (size_t i = 0; i < call->argument_count; i++) {
      Type *argument_type =
          call->arguments[i] ? call->arguments[i]->resolved_type : NULL;
      if (!ir_prepare_indirect_argument(context, function, &arguments[i],
                                        argument_type, expression->location)) {
        for (size_t j = 0; j < call->argument_count; j++) {
          ir_operand_destroy(&arguments[j]);
        }
        free(arguments);
        ir_operand_destroy(&destination);
        return 0;
      }
    }
  }

  IROperand indirect_return_address = ir_operand_none();
  if ((call->callee_closure_env || is_func_ptr_var) &&
      ir_indirect_return_passes_by_pointer(expression->resolved_type) &&
      !ir_make_indirect_return_slot(context, function,
                                    expression->resolved_type,
                                    expression->location,
                                    &indirect_return_address)) {
    for (size_t i = 0; i < call->argument_count; i++)
      ir_operand_destroy(&arguments[i]);
    free(arguments);
    ir_operand_destroy(&destination);
    return 0;
  }
  return ir_lower_call_through_env(context, function, expression, out_value, call, is_func_ptr_var, destination, arguments, indirect_return_address, call_param_types, call_param_count);
}

static int ir_lower_call_arguments(IRLoweringContext *context, IRFunction *function, ASTNode *expression, IROperand *out_value, CallExpression *call, int is_func_ptr_var, IROperand destination, IROperand *arguments, Type **call_param_types, size_t call_param_count) {
  if (call_param_types) {
    size_t typed = call_param_count;
    for (size_t i = 0; i < call->argument_count && i < typed; i++) {
      Type *ptype = call_param_types[i];
      if (!ir_convert_to_target(context, function, ptype, call->arguments[i],
                                &arguments[i], call->arguments[i]->location)) {
        for (size_t j = 0; j < call->argument_count; j++) {
          ir_operand_destroy(&arguments[j]);
        }
        free(arguments);
        ir_operand_destroy(&destination);
        return 0;
      }
      if (ir_should_decay_array_to_address(ptype, call->arguments[i])) {
        if (!ir_decay_array_operand_to_address(
                context, function, &arguments[i],
                call->arguments[i]->location)) {
          for (size_t j = 0; j < call->argument_count; j++) {
            ir_operand_destroy(&arguments[j]);
          }
          free(arguments);
          ir_operand_destroy(&destination);
          return 0;
        }
        continue;
      }
      if (ir_should_build_slice_from_array(ptype, call->arguments[i])) {
        if (!ir_build_slice_operand_from_array(
                context, function, &arguments[i],
                call->arguments[i]->resolved_type, ptype,
                call->arguments[i]->location)) {
          for (size_t j = 0; j < call->argument_count; j++) {
            ir_operand_destroy(&arguments[j]);
          }
          free(arguments);
          ir_operand_destroy(&destination);
          return 0;
        }
        continue;
      }
      if (ir_should_coerce_string_to_cstring(context, ptype,
                                             call->arguments[i])) {
        if (!ir_coerce_string_operand_to_cstring(
                context, function, &arguments[i], call->arguments[i]->location)) {
          for (size_t j = 0; j < call->argument_count; j++) {
            ir_operand_destroy(&arguments[j]);
          }
          free(arguments);
          ir_operand_destroy(&destination);
          return 0;
        }
        continue;
      }
      if (ptype && (ptype->kind == TYPE_FLOAT32 ||
                    ptype->kind == TYPE_FLOAT64 ||
                    ptype->kind == TYPE_FLOAT16 ||
                    ptype->kind == TYPE_BFLOAT16)) {
        ir_operand_apply_float_bits(&arguments[i], ir_type_float_bits(ptype));
      }
    }
  }

  return ir_lower_call_emit(context, function, expression, out_value, call, is_func_ptr_var, destination, arguments, call_param_types, call_param_count);
}

static int ir_lower_ordinary_call(IRLoweringContext *context, IRFunction *function, ASTNode *expression, IROperand *out_value, CallExpression *call, Symbol *callee_symbol) {
  callee_symbol = context->symbol_table
                      ? symbol_table_lookup(context->symbol_table,
                                            call->function_name)
                      : NULL;
  if (callee_symbol &&
      callee_symbol->kind == SYMBOL_TAGGED_ENUM_CONSTRUCTOR) {
    return ir_lower_tagged_enum_constructor_call(
        context, function, expression, callee_symbol, out_value);
  }

  int is_func_ptr_var = call->is_indirect_call;

  IROperand destination = ir_operand_none();
  int returns_void = expression->resolved_type &&
                     expression->resolved_type->kind == TYPE_VOID;
  if (!returns_void && !ir_make_temp_operand(context, &destination)) {
    return 0;
  }

  IROperand *arguments = NULL;
  if (call->argument_count > 0) {
    arguments = calloc(call->argument_count, sizeof(IROperand));
    if (!arguments) {
      ir_operand_destroy(&destination);
      ir_set_error(context, "Out of memory while lowering call arguments");
      return 0;
    }
  }

  for (size_t i = 0; i < call->argument_count; i++) {
    if (call->arguments[i] &&
        call->arguments[i]->type == AST_AGGREGATE_LITERAL &&
        call->arguments[i]->resolved_type) {
      Type *literal_type = call->arguments[i]->resolved_type;
      char *home = ir_new_label_name(context, "arg_literal");
      if (!home ||
          !ir_emit_local_declaration(context, function, home,
                                     literal_type->name,
                                     call->arguments[i]->location) ||
          !ir_emit_aggregate_literal_copy_to_symbol(
              context, function, home, call->arguments[i], literal_type,
              call->arguments[i]->location)) {
        free(home);
        for (size_t j = 0; j < i; j++) {
          ir_operand_destroy(&arguments[j]);
        }
        free(arguments);
        ir_operand_destroy(&destination);
        return 0;
      }
      arguments[i] = ir_operand_symbol(home);
      free(home);
      if (!arguments[i].name) {
        for (size_t j = 0; j < i; j++) {
          ir_operand_destroy(&arguments[j]);
        }
        free(arguments);
        ir_operand_destroy(&destination);
        return 0;
      }
      continue;
    }
    if (!ir_lower_expression(context, function, call->arguments[i],
                             &arguments[i])) {
      for (size_t j = 0; j < i; j++) {
        ir_operand_destroy(&arguments[j]);
      }
      free(arguments);
      ir_operand_destroy(&destination);
      return 0;
    }
  }

  Type **call_param_types = NULL;
  size_t call_param_count = 0;
  if (callee_symbol && callee_symbol->kind == SYMBOL_FUNCTION) {
    call_param_types = callee_symbol->data.function.parameter_types;
    call_param_count = callee_symbol->data.function.parameter_count;
  } else if (is_func_ptr_var) {
    const IRLocalBinding *fp_binding =
        ir_local_binding_find(context, call->function_name);
    Type *fp_type = ir_lookup_symbol_type(context, call->function_name);
    if (!fp_type && fp_binding) {
      fp_type = ir_resolve_named_type(context, fp_binding->type_text);
    }
    if (fp_type && fp_type->kind == TYPE_FUNCTION_POINTER) {
      call_param_types = fp_type->fn_param_types;
      call_param_count = fp_type->fn_param_count;
    }
  }
  return ir_lower_call_arguments(context, function, expression, out_value, call, is_func_ptr_var, destination, arguments, call_param_types, call_param_count);
}

static int ir_lower_uniform_mark_call(IRLoweringContext *context,
                                      IRFunction *function,
                                      ASTNode *expression,
                                      IROperand *out_value,
                                      CallExpression *call,
                                      MtlcIntrinsic intrinsic) {
  IROperand destination = ir_operand_none();
  IROperand argument = ir_operand_none();
  MtlcType *argument_type = NULL;
  Type *marked = expression->resolved_type ? expression->resolved_type
                                           : call->arguments[0]->resolved_type;
  IRInstruction instruction = {0};
  int ok;
  if (!ir_lower_expression(context, function, call->arguments[0], &argument)) {
    return 0;
  }
  if (!ir_make_temp_operand(context, &destination)) {
    ir_operand_destroy(&argument);
    return 0;
  }
  argument_type = marked ? mtlc_type_from_frontend(marked) : NULL;
  instruction.op = IR_OP_CALL;
  instruction.location = expression->location;
  instruction.dest = destination;
  instruction.arguments = &argument;
  instruction.argument_types = &argument_type;
  instruction.argument_count = 1;
  instruction.text = call->function_name;
  instruction.intrinsic = intrinsic;
  instruction.value_type = argument_type;
  instruction.is_float = ir_expression_is_floating(context, call->arguments[0]);
  instruction.float_bits =
      instruction.is_float
          ? ir_expression_float_bits(context, call->arguments[0])
          : 0;
  ok = ir_emit(context, function, &instruction);
  ir_operand_destroy(&argument);
  if (!ok) {
    ir_operand_destroy(&destination);
    return 0;
  }
  *out_value = destination;
  return 1;
}

static int ir_lower_tensor_mma_call(IRLoweringContext *context, IRFunction *function, ASTNode *expression, IROperand *out_value, CallExpression *call, Symbol *callee_symbol) {

  if (call->function_name && !call->object && call->argument_count == 1) {
    MtlcIntrinsic marked = ir_intrinsic_from_name(call->function_name);
    if (marked == MTLC_INTRINSIC_GPU_UNIFORM_WORKGROUP ||
        marked == MTLC_INTRINSIC_GPU_UNIFORM_SUBGROUP) {
      return ir_lower_uniform_mark_call(context, function, expression,
                                        out_value, call, marked);
    }
  }

  if (call->is_gpu_atomic) {
    MtlcIntrinsic intrinsic = ir_intrinsic_from_name(call->function_name);
    int arity = ir_intrinsic_arity(intrinsic);
    int returns_void =
        ir_intrinsic_atomic_result_kind(intrinsic) == MTLC_TYPE_VOID;
    IROperand destination = ir_operand_none();
    IROperand *arguments = NULL;
    if (!ir_intrinsic_is_atomic(intrinsic) || arity < 0 ||
        call->argument_count < (size_t)arity ||
        call->atomic_address_space == MTLC_ADDRESS_SPACE_DEFAULT ||
        call->atomic_memory_order == MTLC_MEMORY_ORDER_DEFAULT ||
        call->atomic_memory_scope == MTLC_MEMORY_SCOPE_DEFAULT) {
      ir_set_error(context, "Invalid native atomic reached IR lowering");
      return 0;
    }
    if (!returns_void && !ir_make_temp_operand(context, &destination))
      return 0;
    arguments = calloc((size_t)arity, sizeof(*arguments));
    if (!arguments) {
      ir_operand_destroy(&destination);
      ir_set_error(context, "Out of memory lowering native atomic");
      return 0;
    }
    for (int i = 0; i < arity; i++) {
      if (!ir_lower_expression(context, function, call->arguments[i],
                               &arguments[i])) {
        for (int j = 0; j < i; j++) ir_operand_destroy(&arguments[j]);
        free(arguments);
        ir_operand_destroy(&destination);
        return 0;
      }
    }
    IRInstruction instruction = {0};
    instruction.op = IR_OP_CALL;
    instruction.location = expression->location;
    instruction.dest = destination;
    instruction.arguments = arguments;
    instruction.argument_count = (size_t)arity;
    instruction.text = call->function_name;
    instruction.intrinsic = intrinsic;
    instruction.address_space = call->atomic_address_space;
    instruction.memory_order = call->atomic_memory_order;
    instruction.failure_memory_order = call->atomic_failure_order;
    instruction.memory_scope = call->atomic_memory_scope;
    instruction.value_type = expression->resolved_type
                                 ? mtlc_type_from_frontend(
                                       expression->resolved_type)
                                 : NULL;
    int ok = ir_emit(context, function, &instruction);
    for (int i = 0; i < arity; i++) ir_operand_destroy(&arguments[i]);
    free(arguments);
    if (!ok) {
      ir_operand_destroy(&destination);
      return 0;
    }
    *out_value = destination;
    return 1;
  }

  return ir_lower_ordinary_call(context, function, expression, out_value, call, callee_symbol);
}

static int ir_lower_tensor_scale_rows_call(IRLoweringContext *context,
                                           IRFunction *function,
                                           ASTNode *expression,
                                           IROperand *out_value,
                                           CallExpression *call) {
  size_t sources[3] = {0, 1, call->tensor_d_stride_argument};
  size_t count = ir_tensor_scale_rows_operand_count(&call->tensor_mma_desc);
  IROperand arguments[3];
  MtlcType *argument_types[3] = {NULL, NULL, NULL};
  size_t lowered = 0;
  int ok = 1;
  memset(arguments, 0, sizeof(arguments));
  if (count > 2 && sources[2] >= call->argument_count) {
    ir_set_error(context, "tensor_scale_rows lost its runtime ldd");
    return 0;
  }
  for (; lowered < count && ok; lowered++) {
    ASTNode *source = call->arguments[sources[lowered]];
    ok = ir_lower_expression(context, function, source, &arguments[lowered]);
    argument_types[lowered] =
        source->resolved_type ? mtlc_type_from_frontend(source->resolved_type)
                              : NULL;
  }
  if (ok) {
    IRInstruction instruction = {0};
    IRTensorAux tensor;
    ir_instruction_tensor_attach(&instruction, &tensor);
    tensor.mma = call->tensor_mma_desc;
    instruction.op = IR_OP_TENSOR_SCALE_ROWS;
    instruction.location = expression->location;
    instruction.arguments = arguments;
    instruction.argument_types = argument_types;
    instruction.argument_count = count;
    ok = ir_emit(context, function, &instruction);
  }
  for (size_t i = 0; i < lowered; i++) ir_operand_destroy(&arguments[i]);
  *out_value = ir_operand_none();
  return ok;
}

static int ir_lower_tensor_call(IRLoweringContext *context, IRFunction *function, ASTNode *expression, IROperand *out_value, CallExpression *call, Symbol *callee_symbol) {
  if (call->is_tensor_scale_rows) {
    return ir_lower_tensor_scale_rows_call(context, function, expression,
                                           out_value, call);
  }
  if (call->is_tensor_mma || call->is_tensor_matmul) {
    size_t count = call->is_tensor_matmul
                       ? ir_tensor_matmul_operand_count(&call->tensor_mma_desc)
                       : ir_tensor_mma_operand_count(&call->tensor_mma_desc);
    size_t source_indices[16] = {0, 1, 2, 3, SIZE_MAX, SIZE_MAX, SIZE_MAX,
                                 SIZE_MAX, SIZE_MAX, SIZE_MAX, SIZE_MAX,
                                 SIZE_MAX, SIZE_MAX, SIZE_MAX, SIZE_MAX,
                                 SIZE_MAX};
    size_t source_count = 4;
    IROperand *arguments = NULL;
    MtlcType **argument_types = NULL;
    if (call->tensor_metadata_argument != SIZE_MAX)
      source_indices[source_count++] = call->tensor_metadata_argument;
    if (call->tensor_a_scale_argument != SIZE_MAX)
      source_indices[source_count++] = call->tensor_a_scale_argument;
    if (call->tensor_b_scale_argument != SIZE_MAX)
      source_indices[source_count++] = call->tensor_b_scale_argument;
    if (call->tensor_a_stride_argument != SIZE_MAX)
      source_indices[source_count++] = call->tensor_a_stride_argument;
    if (call->tensor_b_stride_argument != SIZE_MAX)
      source_indices[source_count++] = call->tensor_b_stride_argument;
    if (call->tensor_c_stride_argument != SIZE_MAX)
      source_indices[source_count++] = call->tensor_c_stride_argument;
    if (call->tensor_d_stride_argument != SIZE_MAX)
      source_indices[source_count++] = call->tensor_d_stride_argument;
    if (call->tensor_c_scale_argument != SIZE_MAX)
      source_indices[source_count++] = call->tensor_c_scale_argument;
    if (call->is_tensor_matmul) {
      for (size_t i = 4; i < 9; i++) source_indices[source_count++] = i;
    }
    if (!count || count != source_count) {
      ir_set_error(context,
                   "Invalid tensor matrix descriptor reached IR lowering");
      return 0;
    }
    arguments = calloc(count, sizeof(*arguments));
    argument_types = calloc(count, sizeof(*argument_types));
    if (!arguments || !argument_types) {
      free(arguments);
      free(argument_types);
      ir_set_error(context, "Out of memory lowering tensor matrix operation");
      return 0;
    }
    for (size_t i = 0; i < count; i++) {
      size_t source_index = source_indices[i];
      ASTNode *source = source_index < call->argument_count
                            ? call->arguments[source_index]
                            : NULL;
      if (!source || !ir_lower_expression(context, function, source,
                                          &arguments[i])) {
        for (size_t j = 0; j < i; j++) ir_operand_destroy(&arguments[j]);
        free(arguments);
        free(argument_types);
        return 0;
      }
      argument_types[i] = source->resolved_type
                              ? mtlc_type_from_frontend(source->resolved_type)
                              : NULL;
    }
    IRInstruction instruction = {0};
    IRTensorAux tensor;
    ir_instruction_tensor_attach(&instruction, &tensor);
    tensor.mma = call->tensor_mma_desc;
    instruction.op = call->is_tensor_matmul ? IR_OP_TENSOR_MATMUL
                                            : IR_OP_TENSOR_MMA;
    instruction.location = expression->location;
    instruction.arguments = arguments;
    instruction.argument_types = argument_types;
    instruction.argument_count = count;
    if (!ir_emit(context, function, &instruction)) {
      for (size_t i = 0; i < count; i++) ir_operand_destroy(&arguments[i]);
      free(arguments);
      free(argument_types);
      return 0;
    }
    for (size_t i = 0; i < count; i++) ir_operand_destroy(&arguments[i]);
    free(arguments);
    free(argument_types);
    *out_value = ir_operand_none();
    return 1;
  }
  return ir_lower_tensor_mma_call(context, function, expression, out_value, call, callee_symbol);
}

static int ir_lower_tensor_epilogue_call(IRLoweringContext *context, IRFunction *function, ASTNode *expression, IROperand *out_value, CallExpression *call, Symbol *callee_symbol) {
  if (call->is_tensor_epilogue) {
    size_t count =
        ir_tensor_epilogue_operand_count(&call->tensor_epilogue_desc);
    size_t source_indices[8] = {0, SIZE_MAX, SIZE_MAX, SIZE_MAX, SIZE_MAX,
                                SIZE_MAX, SIZE_MAX, SIZE_MAX};
    size_t source_count = 1;
    IROperand *arguments = NULL;
    MtlcType **argument_types = NULL;
    if (call->tensor_epilogue_bias_argument != SIZE_MAX)
      source_indices[source_count++] = call->tensor_epilogue_bias_argument;
    if (call->tensor_epilogue_alpha_argument != SIZE_MAX)
      source_indices[source_count++] = call->tensor_epilogue_alpha_argument;
    if (call->tensor_epilogue_beta_argument != SIZE_MAX)
      source_indices[source_count++] = call->tensor_epilogue_beta_argument;
    if (call->tensor_epilogue_clamp_min_argument != SIZE_MAX)
      source_indices[source_count++] =
          call->tensor_epilogue_clamp_min_argument;
    if (call->tensor_epilogue_clamp_max_argument != SIZE_MAX)
      source_indices[source_count++] =
          call->tensor_epilogue_clamp_max_argument;
    if (call->tensor_epilogue_stride_argument != SIZE_MAX)
      source_indices[source_count++] = call->tensor_epilogue_stride_argument;
    if (call->tensor_epilogue_bias_stride_argument != SIZE_MAX)
      source_indices[source_count++] =
          call->tensor_epilogue_bias_stride_argument;
    if (!count || count != source_count) {
      ir_set_error(context,
                   "Invalid tensor epilogue descriptor reached IR lowering");
      return 0;
    }
    arguments = calloc(count, sizeof(*arguments));
    argument_types = calloc(count, sizeof(*argument_types));
    if (!arguments || !argument_types) {
      free(arguments);
      free(argument_types);
      ir_set_error(context, "Out of memory lowering tensor epilogue");
      return 0;
    }
    for (size_t i = 0; i < count; i++) {
      size_t source_index = source_indices[i];
      ASTNode *source = source_index < call->argument_count
                            ? call->arguments[source_index]
                            : NULL;
      if (!source || !ir_lower_expression(context, function, source,
                                          &arguments[i])) {
        for (size_t j = 0; j < i; j++) ir_operand_destroy(&arguments[j]);
        free(arguments);
        free(argument_types);
        return 0;
      }
      argument_types[i] = source->resolved_type
                              ? mtlc_type_from_frontend(source->resolved_type)
                              : NULL;
    }
    IRInstruction instruction = {0};
    IRTensorAux tensor;
    ir_instruction_tensor_attach(&instruction, &tensor);
    tensor.epilogue = call->tensor_epilogue_desc;
    instruction.op = IR_OP_TENSOR_EPILOGUE;
    instruction.location = expression->location;
    instruction.arguments = arguments;
    instruction.argument_types = argument_types;
    instruction.argument_count = count;
    if (!ir_emit(context, function, &instruction)) {
      for (size_t i = 0; i < count; i++) ir_operand_destroy(&arguments[i]);
      free(arguments);
      free(argument_types);
      return 0;
    }
    for (size_t i = 0; i < count; i++) ir_operand_destroy(&arguments[i]);
    free(arguments);
    free(argument_types);
    *out_value = ir_operand_none();
    return 1;
  }

  return ir_lower_tensor_call(context, function, expression, out_value, call, callee_symbol);
}

static int ir_lower_device_call(IRLoweringContext *context, IRFunction *function, ASTNode *expression, IROperand *out_value, CallExpression *call, Symbol *callee_symbol) {
  if (call->is_gpu_async_copy) {
    IRInstruction instruction = {0};
    instruction.location = expression->location;
    if (!strcmp(call->function_name, "async_copy_workgroup")) {
      instruction.async_copy_element_count = call->async_copy_element_count;
      instruction.async_copy_transaction_bytes =
          call->async_copy_transaction_bytes;
      instruction.async_copy_cache = call->async_copy_cache;
      if (call->argument_count < 3 ||
          instruction.async_copy_element_count == 0) {
        ir_set_error(context,
                     "Invalid asynchronous workgroup copy reached IR lowering");
        return 0;
      }
      instruction.op = IR_OP_ASYNC_COPY;
      instruction.argument_count = 2;
      instruction.arguments = calloc(2, sizeof(*instruction.arguments));
      instruction.argument_types =
          calloc(2, sizeof(*instruction.argument_types));
      if (!instruction.arguments || !instruction.argument_types) {
        free(instruction.arguments);
        free(instruction.argument_types);
        ir_set_error(context, "Out of memory lowering asynchronous copy");
        return 0;
      }
      for (size_t i = 0; i < 2; i++) {
        ASTNode *argument = call->arguments[i];
        if (!argument ||
            !ir_lower_expression(context, function, argument,
                                 &instruction.arguments[i])) {
          for (size_t j = 0; j < i; j++)
            ir_operand_destroy(&instruction.arguments[j]);
          free(instruction.arguments);
          free(instruction.argument_types);
          return 0;
        }
        instruction.argument_types[i] =
            argument->resolved_type
                ? mtlc_type_from_frontend(argument->resolved_type)
                : NULL;
      }
    } else if (!strcmp(call->function_name, "async_copy_commit")) {
      instruction.op = IR_OP_ASYNC_COMMIT;
    } else if (!strcmp(call->function_name, "async_copy_wait")) {
      instruction.op = IR_OP_ASYNC_WAIT;
      instruction.async_copy_pending_groups =
          call->async_copy_pending_groups;
    } else {
      ir_set_error(context,
                   "Unknown asynchronous workgroup copy operation reached IR lowering");
      return 0;
    }
    if (!ir_emit(context, function, &instruction)) {
      for (size_t i = 0; i < instruction.argument_count; i++)
        ir_operand_destroy(&instruction.arguments[i]);
      free(instruction.arguments);
      free(instruction.argument_types);
      return 0;
    }
    for (size_t i = 0; i < instruction.argument_count; i++)
      ir_operand_destroy(&instruction.arguments[i]);
    free(instruction.arguments);
    free(instruction.argument_types);
    *out_value = ir_operand_none();
    return 1;
  }

  if (call->is_tensor_transfer) {
    int has_view = call->tensor_transfer_view_argument != SIZE_MAX;
    size_t count = ir_tensor_transfer_operand_count(
        &call->tensor_transfer_desc, has_view);
    size_t source_indices[3 + MTLC_TENSOR_MAX_RANK] = {0};
    size_t source_count = 0;
    IROperand *arguments = NULL;
    MtlcType **argument_types = NULL;
    source_indices[source_count++] = 0;
    source_indices[source_count++] = 1;
    if (has_view)
      source_indices[source_count++] = call->tensor_transfer_view_argument;
    for (uint8_t dimension = 0;
         dimension < call->tensor_transfer_desc.rank; dimension++)
      source_indices[source_count++] =
          call->tensor_transfer_coordinate_arguments[dimension];
    if (!count || count != source_count) {
      ir_set_error(context,
                   "Invalid tensor transfer descriptor reached IR lowering");
      return 0;
    }
    arguments = calloc(count, sizeof(*arguments));
    argument_types = calloc(count, sizeof(*argument_types));
    if (!arguments || !argument_types) {
      free(arguments);
      free(argument_types);
      ir_set_error(context, "Out of memory lowering tensor transfer");
      return 0;
    }
    for (size_t i = 0; i < count; i++) {
      size_t source_index = source_indices[i];
      ASTNode *source = source_index < call->argument_count
                            ? call->arguments[source_index]
                            : NULL;
      if (!source || !ir_lower_expression(context, function, source,
                                          &arguments[i])) {
        for (size_t j = 0; j < i; j++) ir_operand_destroy(&arguments[j]);
        free(arguments);
        free(argument_types);
        return 0;
      }
      argument_types[i] = source->resolved_type
                              ? mtlc_type_from_frontend(source->resolved_type)
                              : NULL;
    }
    IRInstruction instruction = {0};
    IRTensorAux tensor;
    ir_instruction_tensor_attach(&instruction, &tensor);
    tensor.transfer = call->tensor_transfer_desc;
    instruction.op = IR_OP_TENSOR_TRANSFER;
    instruction.location = expression->location;
    instruction.arguments = arguments;
    instruction.argument_types = argument_types;
    instruction.argument_count = count;
    instruction.tensor_transfer_has_prepared_view = has_view;
    if (!ir_emit(context, function, &instruction)) {
      for (size_t i = 0; i < count; i++) ir_operand_destroy(&arguments[i]);
      free(arguments);
      free(argument_types);
      return 0;
    }
    for (size_t i = 0; i < count; i++) ir_operand_destroy(&arguments[i]);
    free(arguments);
    free(argument_types);
    *out_value = ir_operand_none();
    return 1;
  }

  return ir_lower_tensor_epilogue_call(context, function, expression, out_value, call, callee_symbol);
}

static int ir_lower_builtin_call(IRLoweringContext *context, IRFunction *function, ASTNode *expression, IROperand *out_value, CallExpression *call, Symbol *callee_symbol) {

  if (strcmp(call->function_name, "sizeof") == 0) {
    if (call->argument_count != 1 || !call->arguments ||
        !call->arguments[0] || call->arguments[0]->type != AST_IDENTIFIER) {
      ir_set_error(context, "Malformed sizeof expression");
      return 0;
    }

    Identifier *type_id = (Identifier *)call->arguments[0]->data;
    Type *type = (context->type_checker && type_id && type_id->name)
                     ? type_checker_get_type_by_name(context->type_checker,
                                                     type_id->name)
                     : NULL;
    if (!type || type->size > (size_t)LLONG_MAX) {
      ir_set_error(context, "Unable to lower sizeof expression");
      return 0;
    }
    if (type_contains_comptime_only(type)) {
      if (context->type_checker) {
        type_checker_reject_no_runtime_repr(context->type_checker,
                                            expression->location, type);
      }
      ir_set_error(context, "type '%s' has no runtime representation",
                   type->name ? type->name : "Type");
      return 0;
    }

    *out_value = ir_operand_int((long long)type->size);
    return 1;
  }

  if (strcmp(call->function_name, "static_assert") == 0) {
    *out_value = ir_operand_none();
    return 1;
  }

  if ((strcmp(call->function_name, "__mettle_prove") == 0 ||
       strcmp(call->function_name, "__mettle_invariant") == 0) &&
      call->argument_count == 1) {
    IROperand condition = ir_operand_none();
    if (!ir_lower_expression(context, function, call->arguments[0],
                             &condition)) {
      return 0;
    }
    IRInstruction instruction = {0};
    instruction.op = IR_OP_CALL;
    instruction.text = call->function_name;
    instruction.location = expression->location;
    instruction.dest = ir_operand_none();
    instruction.arguments = &condition;
    instruction.argument_count = 1;
    int emitted = ir_emit(context, function, &instruction);
    ir_operand_destroy(&condition);
    if (!emitted) {
      return 0;
    }
    *out_value = ir_operand_none();
    return 1;
  }

  if (strcmp(call->function_name, "syscall") == 0) {
    if (call->argument_count == 0) {
      ir_set_error(context, "Malformed system call reached IR lowering");
      return 0;
    }
    IROperand destination = ir_operand_none();
    if (!ir_make_temp_operand(context, &destination)) {
      return 0;
    }
    IROperand *operands = calloc(call->argument_count, sizeof(IROperand));
    if (!operands) {
      ir_operand_destroy(&destination);
      ir_set_error(context, "Out of memory while lowering a system call");
      return 0;
    }
    for (size_t i = 0; i < call->argument_count; i++) {
      if (!ir_lower_expression(context, function, call->arguments[i],
                               &operands[i])) {
        for (size_t j = 0; j < i; j++) {
          ir_operand_destroy(&operands[j]);
        }
        free(operands);
        ir_operand_destroy(&destination);
        return 0;
      }
    }
    IRInstruction instruction = {0};
    instruction.op = IR_OP_CALL;
    instruction.text = (char *)IR_SYSCALL_CALL_NAME;
    instruction.location = expression->location;
    instruction.dest = destination;
    instruction.arguments = operands;
    instruction.argument_count = call->argument_count;
    instruction.value_type =
        expression->resolved_type
            ? mtlc_type_from_frontend(expression->resolved_type)
            : NULL;
    int emitted = ir_emit(context, function, &instruction);
    for (size_t i = 0; i < call->argument_count; i++) {
      ir_operand_destroy(&operands[i]);
    }
    free(operands);
    if (!emitted) {
      ir_operand_destroy(&destination);
      return 0;
    }
    *out_value = destination;
    return 1;
  }

  if (strcmp(call->function_name, "__mtl_interp") == 0) {
    return ir_lower_interpolation(context, function, expression, out_value);
  }
  if (strcmp(call->function_name, "__mtl_interp_fmt") == 0) {
    return ir_lower_interpolation_format(context, function, expression,
                                         out_value);
  }

  return ir_lower_device_call(context, function, expression, out_value, call, callee_symbol);
}

static int ir_call_is_native_assert(IRLoweringContext *context,
                                    const IRFunction *function,
                                    const CallExpression *call) {
  Symbol *symbol;
  if (function->is_test || call->object ||
      !((strcmp(call->function_name, "assert") == 0 &&
         call->argument_count == 1) ||
        (strcmp(call->function_name, "assert_eq") == 0 &&
         call->argument_count == 2))) {
    return 0;
  }
  symbol = symbol_table_lookup(context->symbol_table, call->function_name);
  return symbol && symbol->is_builtin;
}

static int ir_lower_native_assert(IRLoweringContext *context,
                                  IRFunction *function, ASTNode *expression,
                                  const CallExpression *call,
                                  IROperand *out_value) {
  IROperand holds = ir_operand_none();
  char message[256];
  char *trap_label;
  char *ok_label;
  int ok;
  if (call->argument_count == 2) {
    BinaryExpression same = {call->arguments[0], call->arguments[1],
                             (char *)"==", 0};
    ASTNode node;
    memset(&node, 0, sizeof(node));
    node.type = AST_BINARY_EXPRESSION;
    node.location = expression->location;
    node.data = &same;
    ok = ir_lower_expression(context, function, &node, &holds);
  } else {
    ok = ir_lower_expression(context, function, call->arguments[0], &holds);
  }
  if (!ok) {
    return 0;
  }
  int in_test = context->current_function_node &&
                context->current_function_node->type ==
                    AST_FUNCTION_DECLARATION &&
                context->current_function_node->data &&
                (((const FunctionDeclaration *)
                      context->current_function_node->data)->is_test ||
                 ((const FunctionDeclaration *)
                      context->current_function_node->data)->kept_test);
  snprintf(message, sizeof(message),
           "Fatal error: %s failed in %s'%s' at line %d", call->function_name,
           in_test ? "test " : "", function->name ? function->name : "?",
           (int)expression->location.line);
  trap_label = ir_new_label_name(context, "assert_failed");
  ok_label = ir_new_label_name(context, "assert_held");
  if (!trap_label || !ok_label) {
    free(trap_label);
    free(ok_label);
    ir_operand_destroy(&holds);
    ir_set_error(context, "Out of memory while lowering an assertion");
    return 0;
  }
  IRInstruction branch = {0};
  branch.op = IR_OP_BRANCH_ZERO;
  branch.location = expression->location;
  branch.lhs = holds;
  branch.text = trap_label;
  IRInstruction jump = {0};
  jump.op = IR_OP_JUMP;
  jump.location = expression->location;
  jump.text = ok_label;
  IRInstruction trap = {0};
  trap.op = IR_OP_LABEL;
  trap.location = expression->location;
  trap.text = trap_label;
  IRInstruction held = {0};
  held.op = IR_OP_LABEL;
  held.location = expression->location;
  held.text = ok_label;
  ok = ir_emit(context, function, &branch) && ir_emit(context, function, &jump) &&
       ir_emit(context, function, &trap) &&
       ir_emit_runtime_trap_ex(context, function, expression->location, 0u,
                               message, NULL, NULL) &&
       ir_emit(context, function, &held);
  ir_operand_destroy(&holds);
  free(trap_label);
  free(ok_label);
  if (ok && out_value) {
    *out_value = ir_operand_none();
  }
  return ok;
}

static int ir_call_is_panic(IRLoweringContext *context,
                            const CallExpression *call) {
  Symbol *symbol;
  if (call->object || call->argument_count != 1 ||
      strcmp(call->function_name, "panic") != 0) {
    return 0;
  }
  symbol = symbol_table_lookup(context->symbol_table, "panic");
  return symbol && symbol->is_builtin;
}

static void ir_declare_panic_helper(IRLoweringContext *context) {
  IRModuleSymbol entry = {0};
  MtlcType *params[2];
  if (ir_program_lookup_symbol(context->program, "mettle_crash_panic")) {
    return;
  }
  params[0] = mtlc_type_from_frontend(context->type_checker->builtin_rawptr);
  params[1] = mtlc_type_from_frontend(context->type_checker->builtin_uint64);
  entry.name = (char *)"mettle_crash_panic";
  entry.kind = IR_MODSYM_FUNCTION;
  entry.is_extern = 1;
  entry.type = mtlc_type_from_frontend(context->type_checker->builtin_void);
  entry.return_type = entry.type;
  entry.param_types = params;
  entry.param_count = 2;
  ir_program_add_symbol(context->program, &entry);
}

static int ir_lower_panic(IRLoweringContext *context, IRFunction *function,
                          ASTNode *expression, const CallExpression *call,
                          IROperand *out_value) {
  IROperand message = ir_operand_none();
  IROperand arguments[2] = {ir_operand_none(), ir_operand_none()};
  int ok;
  if (!ir_lower_expression(context, function, call->arguments[0], &message)) {
    return 0;
  }
  ok = ir_string_operand_fields(context, function, &message,
                                expression->location, &arguments[0],
                                &arguments[1]);
  if (ok) {
    IRInstruction instruction = {0};
    instruction.op = IR_OP_CALL;
    instruction.location = expression->location;
    instruction.text = (char *)"mettle_crash_panic";
    instruction.arguments = arguments;
    instruction.argument_count = 2;
    ir_declare_panic_helper(context);
    ok = ir_emit(context, function, &instruction);
  }
  ir_operand_destroy(&message);
  ir_operand_destroy(&arguments[0]);
  ir_operand_destroy(&arguments[1]);
  if (ok && out_value) {
    *out_value = ir_operand_none();
  }
  return ok;
}

static int ir_lower_float_bits_builtin(IRLoweringContext *context,
                                       IRFunction *function,
                                       ASTNode *expression,
                                       const CallExpression *call,
                                       IROperand *out_value, int *handled) {
  static const struct {
    const char *name;
    const char *text;
    int result_float_bits;
  } ops[] = {
      {"__mtl_sqrt", "sqrt", -1},
      {"__mtl_f32_bits", "f32bits", 0},
      {"__mtl_f64_bits", "f64bits", 0},
      {"__mtl_f32_from_bits", "bitsf", 32},
      {"__mtl_f64_from_bits", "bitsf", 64},
  };
  size_t which = sizeof(ops) / sizeof(ops[0]);
  for (size_t i = 0; i < sizeof(ops) / sizeof(ops[0]); i++) {
    if (strcmp(call->function_name, ops[i].name) == 0) {
      which = i;
    }
  }
  *handled = which < sizeof(ops) / sizeof(ops[0]);
  if (!*handled) {
    return 0;
  }
  IROperand operand = ir_operand_none();
  IROperand destination = ir_operand_none();
  if (!ir_lower_expression(context, function, call->arguments[0], &operand)) {
    return 0;
  }
  if (!ir_make_temp_operand(context, &destination)) {
    ir_operand_destroy(&operand);
    return 0;
  }
  int float_bits = ops[which].result_float_bits < 0
                       ? ir_expression_float_bits(context, expression)
                       : ops[which].result_float_bits;
  IRInstruction instruction = {0};
  instruction.op = IR_OP_UNARY;
  instruction.location = expression->location;
  instruction.dest = destination;
  instruction.lhs = operand;
  instruction.text = (char *)ops[which].text;
  instruction.is_float = float_bits != 0;
  instruction.float_bits = float_bits;
  if (float_bits) {
    instruction.dest.float_bits = float_bits;
    destination.float_bits = float_bits;
  }
  int ok = ir_emit(context, function, &instruction);
  ir_operand_destroy(&operand);
  if (!ok) {
    ir_operand_destroy(&destination);
    return 0;
  }
  *out_value = destination;
  return 1;
}

static int ir_lower_fma_builtin(IRLoweringContext *context,
                                IRFunction *function, ASTNode *expression,
                                const CallExpression *call,
                                IROperand *out_value) {
  IROperand operands[3];
  IROperand destination = ir_operand_none();
  size_t lowered = 0;
  int ok = 1;
  while (ok && lowered < 3) {
    operands[lowered] = ir_operand_none();
    ok = ir_lower_expression(context, function, call->arguments[lowered],
                             &operands[lowered]);
    lowered++;
  }
  ok = ok && ir_make_temp_operand(context, &destination);
  if (ok) {
    int float_bits = ir_expression_float_bits(context, expression);
    IRInstruction instruction = {0};
    instruction.op = IR_OP_UNARY;
    instruction.location = expression->location;
    instruction.text = (char *)"fma";
    instruction.is_float = 1;
    instruction.float_bits = float_bits;
    destination.float_bits = float_bits;
    instruction.dest = destination;
    instruction.lhs = operands[0];
    instruction.rhs = operands[1];
    instruction.arguments = &operands[2];
    instruction.argument_count = 1;
    ok = ir_emit(context, function, &instruction);
  }
  for (size_t i = 0; i < lowered; i++) {
    ir_operand_destroy(&operands[i]);
  }
  if (!ok) {
    ir_operand_destroy(&destination);
    return 0;
  }
  *out_value = destination;
  return 1;
}

static int ir_lower_intrinsic_call(IRLoweringContext *context,
                                   IRFunction *function, ASTNode *expression,
                                   CallExpression *call, IROperand *out_value,
                                   int *handled) {
  *handled = 1;
  if (ir_call_is_native_assert(context, function, call)) {
    return ir_lower_native_assert(context, function, expression, call,
                                  out_value);
  }
  if (ir_call_is_panic(context, call)) {
    return ir_lower_panic(context, function, expression, call, out_value);
  }
  *handled = 0;
  if (call->object || strncmp(call->function_name, "__mtl_", 6) != 0) {
    return 0;
  }
  if (call->argument_count == 3 &&
      strcmp(call->function_name, "__mtl_fma") == 0) {
    *handled = 1;
    return ir_lower_fma_builtin(context, function, expression, call, out_value);
  }
  if (call->argument_count != 1) {
    return 0;
  }
  return ir_lower_float_bits_builtin(context, function, expression, call,
                                     out_value, handled);
}

int ir_lower_call_expression(IRLoweringContext *context,
                                    IRFunction *function, ASTNode *expression,
                                    IROperand *out_value) {
  CallExpression *call = (CallExpression *)expression->data;
  Symbol *callee_symbol = NULL;
  if (!call || !call->function_name) {
    ir_set_error(context, "Malformed call expression");
    return 0;
  }
  if (call->object &&
      type_checker_layout_subject(context->type_checker, call->object)) {
    return ir_lower_layout_query(context, function, expression, out_value);
  }

  {
    int handled = 0;
    int lowered = ir_lower_intrinsic_call(context, function, expression, call,
                                          out_value, &handled);
    if (handled) {
      return lowered;
    }
  }

  if (!call->object && (strcmp(call->function_name, "drop") == 0 ||
                        strcmp(call->function_name, "forget") == 0)) {
    return ir_lower_drop_call(context, function, expression, out_value);
  }

  if (context->emit_task_checks &&
      call->task_capture_argument != SIZE_MAX &&
      !ir_emit_task_capture_check(context, function, expression, call)) {
    return 0;
  }

  if (ir_call_is_tile_statement(call)) {
    return ir_lower_tile_call(context, function, expression, out_value);
  }

  if (call->argument_count == 1 && strcmp(call->function_name, "free") == 0 &&
      !context->freeing_column_data) {
    Type *freed = ir_infer_expression_type(context, call->arguments[0]);
    const TypeMetaLayout *layout =
        freed && (freed->kind == TYPE_POINTER || type_is_element_ref(freed)) &&
                freed->base_type
            ? freed->base_type->meta_layout
            : NULL;
    if (layout && layout->allocator && !layout->releaser) {
      ir_set_error(context,
                   "'%s' comes from the allocator '%s', and its layout names "
                   "no function to release it",
                   freed->base_type->name, layout->allocator);
      return 0;
    }
    if (layout) {
      char *written = call->function_name;
      ASTNode *written_argument = call->arguments[0];
      if (layout->allocator) {
        call->function_name = (char *)layout->releaser;
      }
      if (type_is_element_ref(freed)) {
        call->arguments[0] = ast_create_member_access(
            written_argument, "__base", expression->location);
        call->arguments[0]->resolved_type =
            context->type_checker->builtin_rawptr;
      }
      context->freeing_column_data = 1;
      int released =
          ir_lower_call_expression(context, function, expression, out_value);
      context->freeing_column_data = 0;
      call->function_name = written;
      call->arguments[0] = written_argument;
      return released;
    }
  }

  if (strcmp(call->function_name, "layout_copy") == 0 &&
      call->argument_count == 2) {
    *out_value = ir_operand_int(0);
    return ir_lower_layout_copy(context, function, expression, call);
  }

  if (strcmp(call->function_name, "typeof") == 0) {
    if (context->type_checker && context->type_checker->builtin_type) {
      type_checker_reject_comptime_escape(context->type_checker,
                                          expression->location,
                                          context->type_checker->builtin_type);
    }
    ir_set_error(context,
                 "value of type 'Type' cannot escape into runtime code");
    return 0;
  }

  if (strcmp(call->function_name, "offsetof") == 0) {
    long long offset = 0;
    if (!context->type_checker ||
        !type_checker_eval_offsetof(context->type_checker, call,
                                    expression->location, &offset)) {
      ir_set_error(context, "Unable to lower offsetof expression");
      return 0;
    }
    *out_value = ir_operand_int(offset);
    return 1;
  }

  if (strcmp(call->function_name, "layoutof") == 0) {
    long long digest = 0;
    if (!context->type_checker ||
        !type_checker_eval_layoutof(context->type_checker, call,
                                    expression->location, &digest)) {
      ir_set_error(context, "Unable to lower layoutof expression");
      return 0;
    }
    *out_value = ir_operand_int(digest);
    return 1;
  }

  if (strcmp(call->function_name, "fieldof") == 0) {
    if (context->type_checker && context->type_checker->builtin_field) {
      type_checker_reject_comptime_escape(
          context->type_checker, expression->location,
          context->type_checker->builtin_field);
    }
    ir_set_error(context,
                 "value of type 'Field' cannot escape into runtime code");
    return 0;
  }
  return ir_lower_builtin_call(context, function, expression, out_value, call, callee_symbol);
}

static int ir_lower_interpolation(IRLoweringContext *context,
                                  IRFunction *function,
                                  ASTNode *expression,
                                  IROperand *out_value) {
  CallExpression *call = (CallExpression *)expression->data;
  if (call->argument_count != 1 || !call->arguments || !call->arguments[0] ||
      !context->type_checker) {
    ir_set_error(context, "Malformed string interpolation");
    return 0;
  }
  ASTNode *value_node = call->arguments[0];
  Type *value_type = type_checker_infer_type(context->type_checker,
                                             value_node);
  if (!value_type) {
    ir_set_error(context, "Cannot determine interpolated value type");
    return 0;
  }

  IROperand operand = ir_operand_none();
  if (!ir_lower_expression(context, function, value_node, &operand)) {
    return 0;
  }
  if (value_type->kind == TYPE_STRING) {
    *out_value = operand;
    return 1;
  }

  const char *helper = NULL;
  const char *widen_to = NULL;
  int source_is_float = 0;
  int source_float_bits = 0;
  switch (value_type->kind) {
  case TYPE_BOOL:
    helper = "mettle_string_from_bool";
    widen_to = "int64";
    break;
  case TYPE_CHAR:
    helper = "mettle_string_from_char";
    widen_to = "int64";
    break;
  case TYPE_INT8:
  case TYPE_INT16:
  case TYPE_INT32:
    helper = ir_lower_narrow_digits() ? "mettle_string_from_int32"
                                      : "mettle_string_from_int";
    widen_to = "int64";
    break;
  case TYPE_INT64:
    helper = "mettle_string_from_int";
    break;
  case TYPE_UINT8:
  case TYPE_UINT16:
  case TYPE_UINT32:
    helper = ir_lower_narrow_digits() ? "mettle_string_from_uint32"
                                      : "mettle_string_from_uint";
    widen_to = "uint64";
    break;
  case TYPE_UINT64:
    helper = "mettle_string_from_uint";
    break;
  case TYPE_FLOAT32:
    helper = "mettle_string_from_f64";
    widen_to = "float64";
    source_is_float = 1;
    source_float_bits = 32;
    break;
  case TYPE_FLOAT64:
    helper = "mettle_string_from_f64";
    break;
  case TYPE_FLOAT16:
  case TYPE_BFLOAT16:
    helper = "mettle_string_from_f64";
    widen_to = "float64";
    source_is_float = 1;
    source_float_bits = 32;
    break;
  case TYPE_POINTER:
    if (!value_type->name || strcmp(value_type->name, "cstring") != 0) {
      ir_operand_destroy(&operand);
      ir_set_error(context, "Cannot interpolate a value of type '%s'",
                   value_type->name ? value_type->name : "?");
      return 0;
    }
    helper = "mettle_string_from_cstring";
    break;
  default:
    ir_operand_destroy(&operand);
    ir_set_error(context, "Cannot interpolate a value of type '%s'",
                 value_type->name ? value_type->name : "?");
    return 0;
  }

  if (widen_to) {
    IROperand widened = ir_operand_none();
    if (!ir_make_temp_operand(context, &widened)) {
      ir_operand_destroy(&operand);
      return 0;
    }
    IRInstruction cast = {0};
    cast.op = IR_OP_CAST;
    cast.location = expression->location;
    cast.dest = widened;
    cast.lhs = operand;
    cast.text = (char *)widen_to;
    cast.is_float = source_is_float;
    if (source_is_float) {
      cast.float_bits = source_float_bits;
      cast.dest.float_bits = 64;
      widened.float_bits = 64;
    }
    int cast_ok = ir_emit(context, function, &cast);
    ir_operand_destroy(&operand);
    if (!cast_ok) {
      ir_operand_destroy(&widened);
      return 0;
    }
    operand = widened;
  }

  ir_declare_interpolation_helper(context, helper);

  IROperand converted = ir_operand_none();
  if (!ir_make_temp_operand(context, &converted)) {
    ir_operand_destroy(&operand);
    return 0;
  }
  IROperand helper_args[1];
  helper_args[0] = operand;
  IRInstruction convert = {0};
  convert.op = IR_OP_CALL;
  convert.location = expression->location;
  convert.dest = converted;
  convert.text = (char *)helper;
  convert.arguments = helper_args;
  convert.argument_count = 1;
  convert.value_type =
      mtlc_type_from_frontend(context->type_checker->builtin_string);
  convert.allocates = value_type->kind != TYPE_BOOL;
  int convert_ok = ir_emit(context, function, &convert);
  ir_operand_destroy(&operand);
  if (!convert_ok) {
    ir_operand_destroy(&converted);
    return 0;
  }
  *out_value = converted;
  return 1;
}

static int ir_emit_format_call(IRLoweringContext *context,
                               IRFunction *function, SourceLocation location,
                               const char *helper, const IROperand *first,
                               long long second, int text_first,
                               IROperand *out) {
  IROperand result = ir_operand_none();
  ir_declare_format_helper(context, helper, text_first);
  if (!ir_make_temp_operand(context, &result)) {
    return 0;
  }
  IROperand args[2];
  args[0] = *first;
  args[1] = ir_operand_int(second);
  IRInstruction convert = {0};
  convert.op = IR_OP_CALL;
  convert.location = location;
  convert.dest = result;
  convert.text = (char *)helper;
  convert.arguments = args;
  convert.argument_count = 2;
  convert.value_type =
      mtlc_type_from_frontend(context->type_checker->builtin_string);
  convert.allocates = 1;
  if (!ir_emit(context, function, &convert)) {
    ir_operand_destroy(&result);
    return 0;
  }
  *out = result;
  return 1;
}

static int ir_widen_for_format(IRLoweringContext *context,
                               IRFunction *function, SourceLocation location,
                               IROperand *operand, const char *widen_to,
                               int float_bits) {
  IROperand widened = ir_operand_none();
  if (!ir_make_temp_operand(context, &widened)) {
    return 0;
  }
  IRInstruction cast = {0};
  cast.op = IR_OP_CAST;
  cast.location = location;
  cast.dest = widened;
  cast.lhs = *operand;
  cast.text = (char *)widen_to;
  if (float_bits) {
    cast.is_float = 1;
    cast.float_bits = float_bits;
    cast.dest.float_bits = 64;
    widened.float_bits = 64;
  }
  int ok = ir_emit(context, function, &cast);
  ir_operand_destroy(operand);
  if (!ok) {
    ir_operand_destroy(&widened);
    return 0;
  }
  *operand = widened;
  return 1;
}

static int ir_lower_interpolation_format(IRLoweringContext *context,
                                         IRFunction *function,
                                         ASTNode *expression,
                                         IROperand *out_value) {
  CallExpression *call = (CallExpression *)expression->data;
  if (call->argument_count != 2 || !call->arguments || !call->arguments[0] ||
      !call->arguments[1] || call->arguments[1]->type != AST_NUMBER_LITERAL ||
      !context->type_checker) {
    ir_set_error(context, "Malformed formatted interpolation");
    return 0;
  }
  ASTNode *value_node = call->arguments[0];
  long long spec = ((NumberLiteral *)call->arguments[1]->data)->int_value;
  Type *value_type = type_checker_infer_type(context->type_checker, value_node);
  while (value_type && value_type->refined_base) {
    value_type = value_type->refined_base;
  }
  if (!value_type) {
    ir_set_error(context, "Cannot determine interpolated value type");
    return 0;
  }
  int is_float = type_checker_is_floating_type(value_type);
  int is_integer = type_checker_is_integer_type(value_type) &&
                   value_type->kind != TYPE_CHAR &&
                   value_type->kind != TYPE_BOOL;
  if (is_float || is_integer) {
    spec |= 1ll << 48;
  }
  long long precision = ((spec >> 16) & 0xffff) - 1;
  int kind = (int)((spec >> 36) & 7);
  IROperand piece = ir_operand_none();
  int piece_owned = 1;
  if (precision >= 0 || kind != 0) {
    IROperand operand = ir_operand_none();
    if (!ir_lower_expression(context, function, value_node, &operand)) {
      return 0;
    }
    const char *helper = NULL;
    long long second = spec;
    int ok = 1;
    if (precision >= 0) {
      helper = "mettle_string_from_f64_fixed";
      second = precision;
      if (value_type->kind != TYPE_FLOAT64) {
        ok = ir_widen_for_format(context, function, expression->location,
                                 &operand, "float64", 32);
      }
    } else if (value_type->kind == TYPE_UINT8 ||
               value_type->kind == TYPE_UINT16 ||
               value_type->kind == TYPE_UINT32 ||
               value_type->kind == TYPE_UINT64) {
      helper = "mettle_string_from_uint_base";
      if (value_type->kind != TYPE_UINT64) {
        ok = ir_widen_for_format(context, function, expression->location,
                                 &operand, "uint64", 0);
      }
    } else {
      helper = "mettle_string_from_int_base";
      if (value_type->kind != TYPE_INT64) {
        ok = ir_widen_for_format(context, function, expression->location,
                                 &operand, "int64", 0);
      }
    }
    ok = ok && ir_emit_format_call(context, function, expression->location,
                                   helper, &operand, second, 0, &piece);
    ir_operand_destroy(&operand);
    if (!ok) {
      return 0;
    }
  } else {
    CallExpression plain = *call;
    plain.function_name = (char *)"__mtl_interp";
    plain.argument_count = 1;
    ASTNode node = *expression;
    node.data = &plain;
    if (!ir_lower_interpolation(context, function, &node, &piece)) {
      return 0;
    }
    piece_owned = ir_interpolated_value_is_owned(context, value_node);
  }
  if ((spec & 0xffff) == 0 && piece_owned) {
    *out_value = piece;
    return 1;
  }
  IROperand padded = ir_operand_none();
  int ok = ir_emit_format_call(context, function, expression->location,
                               "mettle_string_from_padded", &piece, spec, 1,
                               &padded);
  if (ok && piece_owned) {
    ir_declare_string_free_helper(context);
    ok = ir_emit_string_free(context, function, &piece, expression->location);
  }
  ir_operand_destroy(&piece);
  if (!ok) {
    ir_operand_destroy(&padded);
    return 0;
  }
  *out_value = padded;
  return 1;
}

int ir_emit_condition_false_branch(IRLoweringContext *context,
                                          IRFunction *function,
                                          ASTNode *expression,
                                          const char *false_label) {
  if (!context || !function || !expression || !false_label) {
    return 0;
  }

  if (expression->type == AST_BINARY_EXPRESSION) {
    BinaryExpression *binary = (BinaryExpression *)expression->data;
    if (binary && binary->operator && binary->left && binary->right) {
      if (strcmp(binary->operator, "&&") == 0) {
        return ir_emit_condition_false_branch(context, function, binary->left,
                                              false_label) &&
               ir_emit_condition_false_branch(context, function, binary->right,
                                              false_label);
      }

      if (strcmp(binary->operator, "||") == 0) {
        char *done_label = ir_new_label_name(context, "cond_done");
        if (!done_label) {
          ir_set_error(context, "Out of memory while allocating condition labels");
          return 0;
        }

        if (!ir_emit_condition_true_branch(context, function, binary->left,
                                           done_label) ||
            !ir_emit_condition_false_branch(context, function, binary->right,
                                            false_label) ||
            !ir_emit_label_instruction(context, function, done_label,
                                       expression->location)) {
          free(done_label);
          return 0;
        }

        free(done_label);
        return 1;
      }
    }
  }

  IROperand condition = ir_operand_none();
  if (!ir_lower_expression(context, function, expression, &condition)) {
    return 0;
  }

  IRInstruction branch = {0};
  branch.op = IR_OP_BRANCH_ZERO;
  branch.location = expression->location;
  branch.lhs = condition;
  branch.text = (char *)false_label;
  if (!ir_emit(context, function, &branch)) {
    ir_operand_destroy(&condition);
    return 0;
  }
  ir_operand_destroy(&condition);
  return 1;
}

int ir_emit_condition_true_branch(IRLoweringContext *context,
                                         IRFunction *function,
                                         ASTNode *expression,
                                         const char *true_label) {
  if (!context || !function || !expression || !true_label) {
    return 0;
  }

  if (expression->type == AST_BINARY_EXPRESSION) {
    BinaryExpression *binary = (BinaryExpression *)expression->data;
    if (binary && binary->operator && binary->left && binary->right) {
      if (strcmp(binary->operator, "||") == 0) {
        return ir_emit_condition_true_branch(context, function, binary->left,
                                             true_label) &&
               ir_emit_condition_true_branch(context, function, binary->right,
                                             true_label);
      }

      if (strcmp(binary->operator, "&&") == 0) {
        char *done_label = ir_new_label_name(context, "cond_done");
        if (!done_label) {
          ir_set_error(context, "Out of memory while allocating condition labels");
          return 0;
        }

        if (!ir_emit_condition_false_branch(context, function, binary->left,
                                            done_label) ||
            !ir_emit_condition_true_branch(context, function, binary->right,
                                           true_label) ||
            !ir_emit_label_instruction(context, function, done_label,
                                       expression->location)) {
          free(done_label);
          return 0;
        }

        free(done_label);
        return 1;
      }
    }
  }

  IROperand condition = ir_operand_none();
  if (!ir_lower_expression(context, function, expression, &condition)) {
    return 0;
  }

  char *skip_label = ir_new_label_name(context, "cond_false");
  if (!skip_label) {
    ir_operand_destroy(&condition);
    ir_set_error(context, "Out of memory while allocating condition labels");
    return 0;
  }

  IRInstruction branch = {0};
  branch.op = IR_OP_BRANCH_ZERO;
  branch.location = expression->location;
  branch.lhs = condition;
  branch.text = skip_label;
  if (!ir_emit(context, function, &branch) ||
      !ir_emit_jump_instruction(context, function, true_label,
                                expression->location) ||
      !ir_emit_label_instruction(context, function, skip_label,
                                 expression->location)) {
    ir_operand_destroy(&condition);
    free(skip_label);
    return 0;
  }

  ir_operand_destroy(&condition);
  free(skip_label);
  return 1;
}

static int ir_try_load_aggregate_by_value(IRLoweringContext *context,
                                          IRFunction *function,
                                          IROperand *address, Type *value_type,
                                          SourceLocation location,
                                          IROperand *out_value) {
  char *agg_name = NULL;
  IROperand dest_addr = ir_operand_none();
  IRInstruction store = {0};
  int ok = 0;

  if (!value_type || !value_type->name ||
      (value_type->kind != TYPE_STRUCT && value_type->kind != TYPE_ARRAY &&
       value_type->kind != TYPE_STRING && value_type->kind != TYPE_SLICE &&
       value_type->kind != TYPE_TAGGED_ENUM) ||
      value_type->size == 0 || value_type->size == 1 || value_type->size == 2 ||
      value_type->size == 4 || value_type->size == 8 ||
      value_type->size > (size_t)INT_MAX) {
    return -1;
  }

  agg_name = ir_new_label_name(context, "agg_byval");
  if (!agg_name) {
    ir_operand_destroy(address);
    ir_set_error(context, "Out of memory while copying aggregate value");
    return 0;
  }
  ok = ir_emit_local_declaration(context, function, agg_name, value_type->name,
                                 location) &&
       ir_emit_address_of_symbol(context, function, agg_name, location,
                                 &dest_addr);
  if (!ok) {
    free(agg_name);
    ir_operand_destroy(&dest_addr);
    ir_operand_destroy(address);
    return 0;
  }

  store.op = IR_OP_STORE;
  store.location = location;
  store.dest = dest_addr;
  store.lhs = *address;
  store.rhs = ir_operand_int((long long)value_type->size);
  ok = ir_emit(context, function, &store);
  ir_operand_destroy(&dest_addr);
  ir_operand_destroy(address);
  *address = ir_operand_none();
  if (!ok) {
    free(agg_name);
    return 0;
  }

  *out_value = ir_operand_symbol(agg_name);
  free(agg_name);
  if (!out_value->name) {
    ir_set_error(context, "Out of memory while copying aggregate value");
    return 0;
  }
  return 1;
}

static int ir_lower_string_compare(IRLoweringContext *context,
                       IRFunction *function, ASTNode *expression,
                       BinaryExpression *binary,
                       IROperand *out_value, int *handled) {
  *handled = 1;
  if (strcmp(binary->operator, "<") == 0 ||
      strcmp(binary->operator, "<=") == 0 ||
      strcmp(binary->operator, ">") == 0 ||
      strcmp(binary->operator, ">=") == 0) {
    Type *left_type =
        type_checker_infer_type(context->type_checker, binary->left);
    Type *right_type =
        type_checker_infer_type(context->type_checker, binary->right);
    if (left_type && right_type && left_type->kind == TYPE_STRING &&
        right_type->kind == TYPE_STRING) {
      IROperand left = ir_operand_none();
      IROperand right = ir_operand_none();
      IROperand order = ir_operand_none();
      IROperand result = ir_operand_none();
      if (!ir_lower_expression(context, function, binary->left, &left)) {
        return 0;
      }
      if (!ir_lower_expression(context, function, binary->right, &right)) {
        ir_operand_destroy(&left);
        return 0;
      }
      if (!ir_make_temp_operand(context, &order) ||
          !ir_make_temp_operand(context, &result)) {
        ir_operand_destroy(&order);
        ir_operand_destroy(&right);
        ir_operand_destroy(&left);
        return 0;
      }
      ir_declare_string_compare_helper(context);
      IROperand call_args[2];
      call_args[0] = left;
      call_args[1] = right;
      IRInstruction call = {0};
      call.op = IR_OP_CALL;
      call.location = expression->location;
      call.dest = order;
      call.text = "mettle_string_compare";
      call.arguments = call_args;
      call.argument_count = 2;
      int call_ok = ir_emit(context, function, &call);
      ir_operand_destroy(&right);
      ir_operand_destroy(&left);
      IRInstruction test = {0};
      test.op = IR_OP_BINARY;
      test.location = expression->location;
      test.dest = result;
      test.lhs = order;
      test.rhs = ir_operand_int(0);
      test.text = binary->operator;
      int test_ok = call_ok && ir_emit(context, function, &test);
      ir_operand_destroy(&order);
      if (!test_ok) {
        ir_operand_destroy(&result);
        return 0;
      }
      *out_value = result;
      return 1;
    }
  }
  if (strcmp(binary->operator, "==") == 0 ||
      strcmp(binary->operator, "!=") == 0) {
    Type *left_type =
        type_checker_infer_type(context->type_checker, binary->left);
    Type *right_type =
        type_checker_infer_type(context->type_checker, binary->right);
    if (left_type && right_type && left_type->kind == TYPE_STRING &&
        right_type->kind == TYPE_STRING) {
      IROperand left = ir_operand_none();
      IROperand right = ir_operand_none();
      IROperand equal = ir_operand_none();
      if (!ir_lower_expression(context, function, binary->left, &left)) {
        return 0;
      }
      if (!ir_lower_expression(context, function, binary->right, &right)) {
        ir_operand_destroy(&left);
        return 0;
      }
      if (!ir_make_temp_operand(context, &equal)) {
        ir_operand_destroy(&right);
        ir_operand_destroy(&left);
        return 0;
      }

      ir_declare_string_eq_helper(context);
      IROperand call_args[2];
      call_args[0] = left;
      call_args[1] = right;
      IRInstruction call = {0};
      call.op = IR_OP_CALL;
      call.location = expression->location;
      call.dest = equal;
      call.text = "mettle_string_eq";
      call.arguments = call_args;
      call.argument_count = 2;
      int call_ok = ir_emit(context, function, &call);
      ir_operand_destroy(&right);
      ir_operand_destroy(&left);
      if (!call_ok) {
        ir_operand_destroy(&equal);
        return 0;
      }

      if (strcmp(binary->operator, "==") == 0) {
        *out_value = equal;
        return 1;
      }

      IROperand negated = ir_operand_none();
      if (!ir_make_temp_operand(context, &negated)) {
        ir_operand_destroy(&equal);
        return 0;
      }
      IRInstruction invert = {0};
      invert.op = IR_OP_BINARY;
      invert.location = expression->location;
      invert.dest = negated;
      invert.lhs = equal;
      invert.rhs = ir_operand_int(0);
      invert.text = "==";
      int invert_ok = ir_emit(context, function, &invert);
      ir_operand_destroy(&equal);
      if (!invert_ok) {
        ir_operand_destroy(&negated);
        return 0;
      }
      *out_value = negated;
      return 1;
    }
  }
  *handled = 0;
  return 1;
}

static int ir_lower_string_concat(IRLoweringContext *context,
                       IRFunction *function, ASTNode *expression,
                       BinaryExpression *binary,
                       IROperand *out_value, int *handled) {
  *handled = 1;
  if (strcmp(binary->operator, "+") == 0) {
    Type *expr_type = ir_infer_expression_type(context, expression);
    if (expr_type && expr_type->kind == TYPE_STRING) {
      IROperand destination = ir_operand_none();
      IROperand left = ir_operand_none();
      IROperand right = ir_operand_none();
      if (!ir_make_temp_operand(context, &destination)) {
        return 0;
      }
      if (!ir_lower_expression(context, function, binary->left, &left)) {
        ir_operand_destroy(&destination);
        return 0;
      }
      if (!ir_lower_expression(context, function, binary->right, &right)) {
        ir_operand_destroy(&left);
        ir_operand_destroy(&destination);
        return 0;
      }

      MtlcType *string_type = mtlc_type_from_frontend(
          type_checker_infer_type(context->type_checker, expression));
      IROperand call_args[2];
      MtlcType *call_types[2];
      call_args[0] = left;
      call_args[1] = right;
      call_types[0] = string_type;
      call_types[1] = string_type;
      IRInstruction instruction = {0};
      instruction.op = IR_OP_CALL;
      instruction.location = expression->location;
      instruction.dest = destination;
      instruction.text = "mettle_string_concat";
      instruction.arguments = call_args;
      instruction.argument_types = call_types;
      instruction.argument_count = 2;
      instruction.ast_ref = expression;
      instruction.value_type = string_type;
      instruction.allocates = 1;
      ir_declare_string_concat_helper(context);
      if (!ir_emit(context, function, &instruction)) {
        ir_operand_destroy(&right);
        ir_operand_destroy(&left);
        ir_operand_destroy(&destination);
        return 0;
      }

      if (ir_string_temp_is_owned(context, binary->left) &&
          !ir_emit_string_free(context, function, &left, expression->location)) {
        ir_operand_destroy(&right);
        ir_operand_destroy(&left);
        ir_operand_destroy(&destination);
        return 0;
      }
      if (ir_string_temp_is_owned(context, binary->right) &&
          !ir_emit_string_free(context, function, &right,
                               expression->location)) {
        ir_operand_destroy(&right);
        ir_operand_destroy(&left);
        ir_operand_destroy(&destination);
        return 0;
      }

      ir_operand_destroy(&right);
      ir_operand_destroy(&left);
      *out_value = destination;
      return 1;
    }
  }
  *handled = 0;
  return 1;
}

static int ir_lower_short_circuit(IRLoweringContext *context,
                       IRFunction *function, ASTNode *expression,
                       BinaryExpression *binary,
                       IROperand *out_value, int *handled) {
  *handled = 1;
  if (strcmp(binary->operator, "&&") == 0 ||
      strcmp(binary->operator, "||") == 0) {
    int is_and = strcmp(binary->operator, "&&") == 0;
    IROperand destination = ir_operand_none();
    IROperand left = ir_operand_none();
    IROperand right = ir_operand_none();
    char *rhs_label = NULL;
    char *true_label = NULL;
    char *false_label = NULL;
    char *end_label = NULL;

    if (!ir_make_temp_operand(context, &destination)) {
      return 0;
    }
    if (!ir_lower_expression(context, function, binary->left, &left)) {
      ir_operand_destroy(&destination);
      return 0;
    }

    rhs_label = ir_new_label_name(context, "sc_rhs");
    true_label = ir_new_label_name(context, "sc_true");
    false_label = ir_new_label_name(context, "sc_false");
    end_label = ir_new_label_name(context, "sc_end");
    if (!rhs_label || !true_label || !false_label || !end_label) {
      ir_set_error(context,
                   "Out of memory while creating short-circuit labels");
      free(rhs_label);
      free(true_label);
      free(false_label);
      free(end_label);
      ir_operand_destroy(&left);
      ir_operand_destroy(&destination);
      return 0;
    }

    IRInstruction instruction = {0};
    instruction.location = expression->location;

    instruction.op = IR_OP_BRANCH_ZERO;
    instruction.lhs = left;
    instruction.text = is_and ? false_label : rhs_label;
    if (!ir_emit(context, function, &instruction)) {
      free(rhs_label);
      free(true_label);
      free(false_label);
      free(end_label);
      ir_operand_destroy(&left);
      ir_operand_destroy(&destination);
      return 0;
    }

    if (is_and) {
      instruction = (IRInstruction){0};
      instruction.op = IR_OP_LABEL;
      instruction.location = expression->location;
      instruction.text = rhs_label;
      if (!ir_emit(context, function, &instruction) ||
          !ir_lower_expression(context, function, binary->right, &right)) {
        free(rhs_label);
        free(true_label);
        free(false_label);
        free(end_label);
        ir_operand_destroy(&left);
        ir_operand_destroy(&destination);
        return 0;
      }

      instruction = (IRInstruction){0};
      instruction.op = IR_OP_BRANCH_ZERO;
      instruction.location = expression->location;
      instruction.lhs = right;
      instruction.text = false_label;
      if (!ir_emit(context, function, &instruction)) {
        free(rhs_label);
        free(true_label);
        free(false_label);
        free(end_label);
        ir_operand_destroy(&right);
        ir_operand_destroy(&left);
        ir_operand_destroy(&destination);
        return 0;
      }
    } else {
      instruction = (IRInstruction){0};
      instruction.op = IR_OP_JUMP;
      instruction.location = expression->location;
      instruction.text = true_label;
      if (!ir_emit(context, function, &instruction)) {
        free(rhs_label);
        free(true_label);
        free(false_label);
        free(end_label);
        ir_operand_destroy(&left);
        ir_operand_destroy(&destination);
        return 0;
      }

      instruction = (IRInstruction){0};
      instruction.op = IR_OP_LABEL;
      instruction.location = expression->location;
      instruction.text = rhs_label;
      if (!ir_emit(context, function, &instruction) ||
          !ir_lower_expression(context, function, binary->right, &right)) {
        free(rhs_label);
        free(true_label);
        free(false_label);
        free(end_label);
        ir_operand_destroy(&left);
        ir_operand_destroy(&destination);
        return 0;
      }

      instruction = (IRInstruction){0};
      instruction.op = IR_OP_BRANCH_ZERO;
      instruction.location = expression->location;
      instruction.lhs = right;
      instruction.text = false_label;
      if (!ir_emit(context, function, &instruction)) {
        free(rhs_label);
        free(true_label);
        free(false_label);
        free(end_label);
        ir_operand_destroy(&right);
        ir_operand_destroy(&left);
        ir_operand_destroy(&destination);
        return 0;
      }
    }

    instruction = (IRInstruction){0};
    instruction.op = IR_OP_LABEL;
    instruction.location = expression->location;
    instruction.text = true_label;
    if (!ir_emit(context, function, &instruction)) {
      free(rhs_label);
      free(true_label);
      free(false_label);
      free(end_label);
      ir_operand_destroy(&right);
      ir_operand_destroy(&left);
      ir_operand_destroy(&destination);
      return 0;
    }

    instruction = (IRInstruction){0};
    instruction.op = IR_OP_ASSIGN;
    instruction.location = expression->location;
    instruction.dest = destination;
    instruction.lhs = ir_operand_int(1);
    if (!ir_emit(context, function, &instruction)) {
      free(rhs_label);
      free(true_label);
      free(false_label);
      free(end_label);
      ir_operand_destroy(&right);
      ir_operand_destroy(&left);
      ir_operand_destroy(&destination);
      return 0;
    }

    instruction = (IRInstruction){0};
    instruction.op = IR_OP_JUMP;
    instruction.location = expression->location;
    instruction.text = end_label;
    if (!ir_emit(context, function, &instruction)) {
      free(rhs_label);
      free(true_label);
      free(false_label);
      free(end_label);
      ir_operand_destroy(&right);
      ir_operand_destroy(&left);
      ir_operand_destroy(&destination);
      return 0;
    }

    instruction = (IRInstruction){0};
    instruction.op = IR_OP_LABEL;
    instruction.location = expression->location;
    instruction.text = false_label;
    if (!ir_emit(context, function, &instruction)) {
      free(rhs_label);
      free(true_label);
      free(false_label);
      free(end_label);
      ir_operand_destroy(&right);
      ir_operand_destroy(&left);
      ir_operand_destroy(&destination);
      return 0;
    }

    instruction = (IRInstruction){0};
    instruction.op = IR_OP_ASSIGN;
    instruction.location = expression->location;
    instruction.dest = destination;
    instruction.lhs = ir_operand_int(0);
    if (!ir_emit(context, function, &instruction)) {
      free(rhs_label);
      free(true_label);
      free(false_label);
      free(end_label);
      ir_operand_destroy(&right);
      ir_operand_destroy(&left);
      ir_operand_destroy(&destination);
      return 0;
    }

    instruction = (IRInstruction){0};
    instruction.op = IR_OP_LABEL;
    instruction.location = expression->location;
    instruction.text = end_label;
    if (!ir_emit(context, function, &instruction)) {
      free(rhs_label);
      free(true_label);
      free(false_label);
      free(end_label);
      ir_operand_destroy(&right);
      ir_operand_destroy(&left);
      ir_operand_destroy(&destination);
      return 0;
    }

    free(rhs_label);
    free(true_label);
    free(false_label);
    free(end_label);
    ir_operand_destroy(&right);
    ir_operand_destroy(&left);
    *out_value = destination;
    return 1;
  }
  *handled = 0;
  return 1;
}

static int ir_widen_unsigned_compare_operand(IRLoweringContext *context,
                                             IRFunction *function,
                                             ASTNode *expression, ASTNode *node,
                                             ASTNode *other, IROperand *value,
                                             const IROperand *other_value) {
  Type *type = ir_infer_expression_type(context, node);
  Type *other_type = ir_infer_expression_type(context, other);
  int is_char = type && type->kind == TYPE_CHAR;
  IROperand widened = ir_operand_none();
  IRInstruction cast = {0};
  int emitted;
  if (!(ir_type_is_unsigned_integer(type) || is_char) || !other_type ||
      (other_type->kind != TYPE_INT16 && other_type->kind != TYPE_INT32 &&
       other_type->kind != TYPE_INT64 &&
       !(is_char && other_type->kind == TYPE_INT8)) ||
      type_checker_compare_is_unsigned(type, other_type) ||
      value->kind == IR_OPERAND_INT ||
      (other_value->kind == IR_OPERAND_INT && other_value->int_value >= 0)) {
    return 1;
  }
  if (other_type->kind == TYPE_INT8) {
    other_type = context->type_checker
                     ? type_checker_get_type_by_name(context->type_checker, "int32")
                     : NULL;
    if (!other_type) {
      return 1;
    }
  }
  if (!ir_make_temp_operand(context, &widened)) {
    return 0;
  }
  cast.op = IR_OP_CAST;
  cast.location = expression->location;
  cast.dest = widened;
  cast.lhs = *value;
  cast.text = (char *)ir_backend_type_name(other_type->name);
  cast.value_type = mtlc_type_from_frontend(other_type);
  cast.is_unsigned = 1;
  emitted = ir_emit(context, function, &cast);
  ir_operand_destroy(value);
  *value = widened;
  return emitted;
}

static int ir_mixed_sign_divide_operands(IRLoweringContext *context,
                                         IRFunction *function,
                                         ASTNode *expression,
                                         BinaryExpression *binary,
                                         IROperand *left, IROperand *right,
                                         int *is_unsigned);

static int ir_unsigned_compare_reads_narrow(IRLoweringContext *context,
                                            IRFunction *function,
                                            ASTNode *expression, ASTNode *node,
                                            ASTNode *other, IROperand *value) {
  Type *type = ir_infer_expression_type(context, node);
  Type *other_type = ir_infer_expression_type(context, other);
  if (!type || !other_type ||
      (type->kind != TYPE_INT8 && type->kind != TYPE_INT16 &&
       type->kind != TYPE_INT32) ||
      (other_type->kind != TYPE_UINT8 && other_type->kind != TYPE_UINT16 &&
       other_type->kind != TYPE_UINT32) ||
      !type_checker_compare_is_unsigned(other_type, type)) {
    return 1;
  }
  unsigned long long mask = other_type->kind == TYPE_UINT8    ? 0xFFULL
                            : other_type->kind == TYPE_UINT16 ? 0xFFFFULL
                                                              : 0xFFFFFFFFULL;
  if (value->kind == IR_OPERAND_INT) {
    value->int_value = (long long)((unsigned long long)value->int_value & mask);
    return 1;
  }
  IROperand narrowed = ir_operand_none();
  IRInstruction cast = {0};
  if (!ir_make_temp_operand(context, &narrowed)) {
    return 0;
  }
  cast.op = IR_OP_CAST;
  cast.location = expression->location;
  cast.dest = narrowed;
  cast.lhs = *value;
  cast.text = (char *)ir_backend_type_name(other_type->name);
  cast.value_type = mtlc_type_from_frontend(other_type);
  cast.is_unsigned = 1;
  int emitted = ir_emit(context, function, &cast);
  ir_operand_destroy(value);
  *value = narrowed;
  return emitted;
}

static int ir_widen_compare_operands(IRLoweringContext *context,
                                     IRFunction *function, ASTNode *expression,
                                     BinaryExpression *binary, IROperand *left,
                                     IROperand *right, int *divide_unsigned) {
  if (!ir_binary_operator_is_comparison(binary->operator)) {
    return ir_mixed_sign_divide_operands(context, function, expression, binary,
                                         left, right, divide_unsigned);
  }
  return ir_widen_unsigned_compare_operand(context, function, expression,
                                           binary->left, binary->right, left,
                                           right) &&
         ir_widen_unsigned_compare_operand(context, function, expression,
                                           binary->right, binary->left, right,
                                           left) &&
         ir_unsigned_compare_reads_narrow(context, function, expression,
                                          binary->left, binary->right, left) &&
         ir_unsigned_compare_reads_narrow(context, function, expression,
                                          binary->right, binary->left, right);
}

static int ir_binary_operation_is_unsigned(IRLoweringContext *context,
                                           BinaryExpression *binary,
                                           const IROperand *left,
                                           const IROperand *right,
                                           int forced) {
  if (forced >= 0) {
    return forced;
  }
  Type *left_type = ir_infer_expression_type(context, binary->left);
  if (strcmp(binary->operator, "<<") == 0 ||
      strcmp(binary->operator, ">>") == 0) {
    return ir_type_is_unsigned_integer(left_type);
  }
  Type *right_type = ir_infer_expression_type(context, binary->right);
  if (!ir_type_is_unsigned_integer(left_type) &&
      !ir_type_is_unsigned_integer(right_type)) {
    return 0;
  }
  return !ir_binary_operator_is_comparison(binary->operator) ||
         type_checker_compare_is_unsigned(left_type, right_type) ||
         (left->kind == IR_OPERAND_INT && left->int_value >= 0) ||
         (right->kind == IR_OPERAND_INT && right->int_value >= 0);
}

static int ir_narrow_name_bits(const char *name) {
  return atoi(name + (name[0] == 'u' ? 4 : 3));
}

static int ir_side_leaves_result_range(const char *side, const char *result) {
  if (!side || (side[0] == 'u') == (result[0] == 'u')) {
    return 0;
  }
  return side[0] != 'u' ||
         ir_narrow_name_bits(side) >= ir_narrow_name_bits(result);
}

static int ir_mixed_sign_divide_operands(IRLoweringContext *context,
                                         IRFunction *function,
                                         ASTNode *expression,
                                         BinaryExpression *binary,
                                         IROperand *left, IROperand *right,
                                         int *is_unsigned) {
  const char *op = binary->operator;
  *is_unsigned = -1;
  if (!op || (strcmp(op, "/") != 0 && strcmp(op, "%") != 0)) {
    return 1;
  }
  const char *name = ir_narrow_integer_result_type(
      ir_infer_expression_type(context, expression), "+");
  if (!name) {
    return 1;
  }
  int unsigned_result = name[0] == 'u';
  int bits = ir_narrow_name_bits(name);
  ASTNode *sides[2] = {binary->left, binary->right};
  IROperand *operands[2] = {left, right};
  int differs[2] = {0, 0};
  int unsigned_side[2] = {0, 0};
  int maybe_negative = 0;
  for (int i = 0; i < 2; i++) {
    const char *side = ir_narrow_integer_result_type(
        ir_infer_expression_type(context, sides[i]), "+");
    differs[i] = ir_side_leaves_result_range(side, name);
    unsigned_side[i] = side && side[0] == 'u';
    maybe_negative = maybe_negative ||
                     (side && side[0] != 'u' &&
                      (operands[i]->kind != IR_OPERAND_INT ||
                       operands[i]->int_value < 0));
  }
  for (int i = 0; i < 2 && !unsigned_result && maybe_negative; i++) {
    differs[i] = differs[i] || unsigned_side[i];
  }
  if (!differs[0] && !differs[1]) {
    return 1;
  }
  for (int i = 0; i < 2; i++) {
    if (!differs[i]) {
      continue;
    }
    if (operands[i]->kind == IR_OPERAND_INT) {
      unsigned long long mask = (1ULL << bits) - 1ULL;
      unsigned long long low = (unsigned long long)operands[i]->int_value & mask;
      long long value = (long long)low;
      if (!unsigned_result && (low >> (bits - 1)) != 0) {
        value = (long long)(low | ~mask);
      }
      operands[i]->int_value = value;
      continue;
    }
    IROperand converted = ir_operand_none();
    if (!ir_make_temp_operand(context, &converted)) {
      return 0;
    }
    IRInstruction cast = {0};
    cast.op = IR_OP_CAST;
    cast.location = expression->location;
    cast.dest = converted;
    cast.lhs = *operands[i];
    cast.text = (char *)name;
    if (!ir_emit(context, function, &cast)) {
      ir_operand_destroy(&converted);
      return 0;
    }
    ir_operand_destroy(operands[i]);
    *operands[i] = converted;
  }
  *is_unsigned = unsigned_result;
  return 1;
}

static const char *ir_mixed_sign_bits_narrow(IRLoweringContext *context,
                                             ASTNode *expression,
                                             BinaryExpression *binary,
                                             const char *already,
                                             int is_float) {
  const char *op = binary->operator;
  if (already || is_float || context->address_width_depth > 0 || !op ||
      (strcmp(op, "&") != 0 && strcmp(op, "|") != 0 && strcmp(op, "^") != 0)) {
    return already;
  }
  const char *narrow = ir_narrow_integer_result_type(
      ir_infer_expression_type(context, expression), "+");
  if (!narrow) {
    return NULL;
  }
  ASTNode *sides[2] = {binary->left, binary->right};
  for (int i = 0; i < 2; i++) {
    if (!sides[i] || sides[i]->type == AST_NUMBER_LITERAL) {
      continue;
    }
    if (ir_side_leaves_result_range(
            ir_narrow_integer_result_type(
                ir_infer_expression_type(context, sides[i]), "+"),
            narrow)) {
      return narrow;
    }
  }
  return NULL;
}

static const char *ir_unsigned_quotient_narrow(IRLoweringContext *context,
                                               ASTNode *expression,
                                               const char *op,
                                               const IROperand *right,
                                               int is_float,
                                               const char *already) {
  const MtlcTarget *target = mtlc_target();
  if (already || is_float || context->address_width_depth > 0 || !op ||
      strcmp(op, "/") != 0 || !target ||
      (target->arch != MTLC_TARGET_ARCH_RISCV64 &&
       target->arch != MTLC_TARGET_ARCH_RISCV32)) {
    return already;
  }
  if (right->kind == IR_OPERAND_INT && right->int_value != 0) {
    return already;
  }
  const char *name = ir_narrow_integer_result_type(
      ir_infer_expression_type(context, expression), "+");
  if (!name || name[0] != 'u') {
    return already;
  }
  return name;
}

static int ir_lower_binary_expression(IRLoweringContext *context,
                       IRFunction *function, ASTNode *expression,
                       IROperand *out_value) {
  BinaryExpression *binary = (BinaryExpression *)expression->data;
  if (!binary || !binary->left || !binary->right || !binary->operator) {
    ir_set_error(context, "Malformed binary expression");
    return 0;
  }

  {
    int handled = 0;
    int lowered = ir_lower_string_compare(context, function, expression, binary,
                                          out_value, &handled);
    if (handled) {
      return lowered;
    }
    lowered = ir_lower_string_concat(context, function, expression, binary,
                                     out_value, &handled);
    if (handled) {
      return lowered;
    }
    lowered = ir_lower_short_circuit(context, function, expression, binary,
                                     out_value, &handled);
    if (handled) {
      return lowered;
    }
  }

  if (ir_try_lower_pointer_arithmetic(context, function, binary,
                                      expression->location, out_value)) {
    return 1;
  }
  if ((strcmp(binary->operator, "==") == 0 ||
       strcmp(binary->operator, "!=") == 0) &&
      (type_is_element_ref(ir_infer_expression_type(context, binary->left)) ||
       type_is_element_ref(ir_infer_expression_type(context, binary->right)))) {
    return ir_lower_element_ref_compare(context, function, binary,
                                        expression->location, out_value);
  }

  IROperand left = ir_operand_none();
  IROperand right = ir_operand_none();
  if (!ir_lower_expression(context, function, binary->left, &left) ||
      !ir_lower_expression(context, function, binary->right, &right)) {
    ir_operand_destroy(&left);
    ir_operand_destroy(&right);
    return 0;
  }

  {
    int shift_bits = ir_narrow_integer_shift_bits(
        ir_infer_expression_type(context, expression));
    if (shift_bits &&
        (strcmp(binary->operator, "<<") == 0 ||
         strcmp(binary->operator, ">>") == 0)) {
      long long mask = shift_bits - 1;
      if (right.kind == IR_OPERAND_INT) {
        right.int_value &= mask;
      } else {
        IROperand masked = ir_operand_none();
        IRInstruction bound = {0};
        if (!ir_make_temp_operand(context, &masked)) {
          ir_operand_destroy(&left);
          ir_operand_destroy(&right);
          return 0;
        }
        bound.op = IR_OP_BINARY;
        bound.location = expression->location;
        bound.dest = masked;
        bound.lhs = right;
        bound.rhs = ir_operand_int(mask);
        bound.text = (char *)"&";
        if (!ir_emit(context, function, &bound)) {
          ir_operand_destroy(&masked);
          ir_operand_destroy(&left);
          ir_operand_destroy(&right);
          return 0;
        }
        ir_operand_destroy(&right);
        right = masked;
      }
    }
  }

  int divide_unsigned = -1;
  if (!ir_widen_compare_operands(context, function, expression, binary, &left,
                                 &right, &divide_unsigned)) {
    ir_operand_destroy(&left);
    ir_operand_destroy(&right);
    return 0;
  }

  IROperand destination = ir_operand_none();
  if (!ir_make_temp_operand(context, &destination)) {
    ir_operand_destroy(&left);
    ir_operand_destroy(&right);
    return 0;
  }

  IRInstruction instruction = {0};
  instruction.op = IR_OP_BINARY;
  instruction.location = expression->location;
  instruction.dest = destination;
  instruction.lhs = left;
  instruction.rhs = right;
  instruction.text = binary->operator;
  instruction.is_unsigned = ir_binary_operation_is_unsigned(
      context, binary, &left, &right, divide_unsigned);
  int operation_float_bits = ir_binary_expression_operation_float_bits(
      context, expression, binary);
  instruction.is_float = operation_float_bits != 0;
  if (instruction.is_float) {
    instruction.float_bits = operation_float_bits;
    if (!ir_binary_operator_is_comparison(binary->operator)) {
      instruction.dest.float_bits = instruction.float_bits;
      destination.float_bits = instruction.float_bits;
    }
  }

  if (!ir_emit(context, function, &instruction)) {
    ir_operand_destroy(&destination);
    ir_operand_destroy(&left);
    ir_operand_destroy(&right);
    return 0;
  }

  {
    const struct Type *checked = NULL;
    int wants = ir_overflow_check_wanted(context, expression, binary->left,
                                         binary->right, binary->operator,
                                         &checked);
    const char *narrow = ir_narrow_integer_result_type(
        instruction.is_float ? NULL : ir_infer_expression_type(context,
                                                               expression),
        binary->operator);
    if (context->address_width_depth > 0) {
      wants = 0;
      narrow = NULL;
    }
    if (context->assume_no_signed_overflow && ir_narrow_type_is_signed(narrow)) {
      narrow = NULL;
    }
    narrow = ir_mixed_sign_bits_narrow(context, expression, binary, narrow,
                                       instruction.is_float);
    if (narrow && binary->operator && binary->operator[0] == '/' &&
        binary->operator[1] == '\0' && right.kind == IR_OPERAND_INT &&
        right.int_value != -1) {
      narrow = NULL;
    }
    narrow = ir_unsigned_quotient_narrow(context, expression, binary->operator,
                                         &right, instruction.is_float, narrow);
    if (narrow) {
      IROperand wrapped = ir_operand_none();
      if (!ir_make_temp_operand(context, &wrapped)) {
        ir_operand_destroy(&destination);
        ir_operand_destroy(&left);
        ir_operand_destroy(&right);
        return 0;
      }
      IRInstruction truncate = {0};
      truncate.op = IR_OP_CAST;
      truncate.location = expression->location;
      truncate.dest = wrapped;
      truncate.lhs = destination;
      truncate.text = (char *)narrow;
      if (!ir_emit(context, function, &truncate)) {
        ir_operand_destroy(&wrapped);
        ir_operand_destroy(&destination);
        ir_operand_destroy(&left);
        ir_operand_destroy(&right);
        return 0;
      }
      if (wants &&
          !ir_emit_overflow_check_narrow(context, function,
                                         expression->location, &destination,
                                         &wrapped, binary->operator, narrow)) {
        ir_operand_destroy(&wrapped);
        ir_operand_destroy(&destination);
        ir_operand_destroy(&left);
        ir_operand_destroy(&right);
        return 0;
      }
      ir_operand_destroy(&destination);
      ir_operand_destroy(&left);
      ir_operand_destroy(&right);
      *out_value = wrapped;
      return 1;
    }
    if (wants && checked &&
        !ir_emit_overflow_check_wide(context, function, expression->location,
                                     &destination, &left, &right,
                                     binary->operator, checked->name)) {
      ir_operand_destroy(&destination);
      ir_operand_destroy(&left);
      ir_operand_destroy(&right);
      return 0;
    }
  }

  ir_operand_destroy(&left);
  ir_operand_destroy(&right);
  *out_value = destination;
  return 1;
}

static int ir_lower_unary_expression(IRLoweringContext *context,
                       IRFunction *function, ASTNode *expression,
                       IROperand *out_value) {
  UnaryExpression *unary = (UnaryExpression *)expression->data;
  if (!unary || !unary->operator || !unary->operand) {
    ir_set_error(context, "Malformed unary expression");
    return 0;
  }

  if (strcmp(unary->operator, "&") == 0) {
    Type *target_type = NULL;
    Type *taken = ir_infer_expression_type(context, expression);
    if (type_is_element_ref(taken)) {
      return ir_lower_address_of_element(context, function, unary->operand, taken,
                                         expression->location, out_value);
    }
    if (!ir_lower_lvalue_address(context, function, unary->operand, out_value,
                                 &target_type)) {
      return 0;
    }
    return 1;
  }

  if (strcmp(unary->operator, "*") == 0) {
    IROperand address = ir_operand_none();
    Type *target_type = NULL;
    if (ir_expression_is_column_element(context, expression)) {
      return ir_lower_column_element_load(context, function, expression,
                                          out_value);
    }
    if (!ir_lower_lvalue_address(context, function, expression, &address,
                                 &target_type)) {
      return 0;
    }
    if (!target_type) {
      ir_operand_destroy(&address);
      ir_set_error(context, "Cannot dereference unknown type");
      return 0;
    }

    {
      int handled = ir_try_load_aggregate_by_value(
          context, function, &address, target_type, expression->location,
          out_value);
      if (handled >= 0) {
        return handled;
      }
    }

    IROperand destination = ir_operand_none();
    if (!ir_make_temp_operand(context, &destination)) {
      ir_operand_destroy(&address);
      return 0;
    }

    IRInstruction load = {0};
    load.op = IR_OP_LOAD;
    load.location = expression->location;
    load.dest = destination;
    load.lhs = address;
    load.rhs = ir_operand_int(ir_type_storage_size(target_type));
    ir_load_apply_float_type(&load, target_type);
    ir_load_apply_unsigned(&load, target_type);
    ir_access_apply_alias_class(&load, target_type);
    if (!ir_emit(context, function, &load)) {
      ir_operand_destroy(&destination);
      ir_operand_destroy(&address);
      return 0;
    }
    destination.float_bits = load.dest.float_bits;

    ir_operand_destroy(&address);
    *out_value = destination;
    return 1;
  }

  IROperand operand = ir_operand_none();
  if (!ir_lower_expression(context, function, unary->operand, &operand)) {
    return 0;
  }
  if (operand.kind == IR_OPERAND_FLOAT &&
      (strcmp(unary->operator, "-") == 0 ||
       strcmp(unary->operator, "+") == 0)) {
    if (unary->operator[0] == '-') {
      operand.float_value = -operand.float_value;
    }
    *out_value = operand;
    return 1;
  }

  IROperand destination = ir_operand_none();
  if (!ir_make_temp_operand(context, &destination)) {
    ir_operand_destroy(&operand);
    return 0;
  }

  IRInstruction instruction = {0};
  instruction.op = IR_OP_UNARY;
  instruction.location = expression->location;
  instruction.dest = destination;
  instruction.lhs = operand;
  instruction.text = unary->operator;
  instruction.is_float = ir_expression_is_floating(context, expression);
  if (instruction.is_float) {
    instruction.float_bits = ir_expression_float_bits(context, expression);
    if (instruction.float_bits == 0) {
      instruction.float_bits = 64;
    }
    instruction.dest.float_bits = instruction.float_bits;
    destination.float_bits = instruction.float_bits;
  }

  if (!ir_emit(context, function, &instruction)) {
    ir_operand_destroy(&destination);
    ir_operand_destroy(&operand);
    return 0;
  }

  ir_operand_destroy(&operand);

  {
    const char *narrow = ir_narrow_integer_result_type(
        instruction.is_float ? NULL
                             : ir_infer_expression_type(context, expression),
        unary->operator);
    if (narrow && instruction.lhs.kind == IR_OPERAND_INT &&
        ir_unary_constant_fits(narrow, unary->operator,
                               instruction.lhs.int_value)) {
      narrow = NULL;
    }
    if (context->address_width_depth > 0) {
      narrow = NULL;
    }
    if (context->assume_no_signed_overflow && ir_narrow_type_is_signed(narrow)) {
      narrow = NULL;
    }
    if (narrow) {
      IROperand wrapped = ir_operand_none();
      if (!ir_make_temp_operand(context, &wrapped)) {
        ir_operand_destroy(&destination);
        return 0;
      }
      IRInstruction truncate = {0};
      truncate.op = IR_OP_CAST;
      truncate.location = expression->location;
      truncate.dest = wrapped;
      truncate.lhs = destination;
      truncate.text = (char *)narrow;
      if (!ir_emit(context, function, &truncate)) {
        ir_operand_destroy(&wrapped);
        ir_operand_destroy(&destination);
        return 0;
      }
      ir_operand_destroy(&destination);
      *out_value = wrapped;
      return 1;
    }
  }

  *out_value = destination;
  return 1;
}

static int ir_lower_closure_call(IRLoweringContext *context,
                                 IRFunction *function,
                                 ASTNode *expression,
                                 FuncPtrCall *fp_call,
                                 IROperand *arguments,
                                 IROperand func_ptr,
                                 IROperand destination,
                                 IROperand indirect_return_address,
                                 Type *func_type,
                                 IROperand *out_value) {
  size_t lead = 1;
  size_t at = 0;
  IROperand code = ir_operand_none();
  if (indirect_return_address.kind != IR_OPERAND_NONE) {
    lead = 2;
  }
  if (!ir_make_temp_operand(context, &code)) {
    for (size_t i = 0; i < fp_call->argument_count; i++)
      ir_operand_destroy(&arguments[i]);
    free(arguments);
    ir_operand_destroy(&func_ptr);
    ir_operand_destroy(&destination);
    return 0;
  }
  IRInstruction load = {0};
  load.op = IR_OP_LOAD;
  load.location = expression->location;
  load.dest = code;
  load.lhs = func_ptr;
  ir_access_set_pointer_width(&load);
  int load_ok = ir_emit(context, function, &load);
  if (!load_ok) {
    for (size_t i = 0; i < fp_call->argument_count; i++)
      ir_operand_destroy(&arguments[i]);
    free(arguments);
    ir_operand_destroy(&func_ptr);
    ir_operand_destroy(&code);
    ir_operand_destroy(&indirect_return_address);
    ir_operand_destroy(&destination);
    return 0;
  }
  IROperand *cargs =
      calloc(fp_call->argument_count + lead, sizeof(IROperand));
  if (!cargs) {
    for (size_t i = 0; i < fp_call->argument_count; i++)
      ir_operand_destroy(&arguments[i]);
    free(arguments);
    ir_operand_destroy(&func_ptr);
    ir_operand_destroy(&code);
    ir_operand_destroy(&indirect_return_address);
    ir_operand_destroy(&destination);
    return 0;
  }
  if (lead == 2) {
    cargs[at++] = indirect_return_address;
    indirect_return_address = ir_operand_none();
  }
  cargs[at++] = func_ptr;
  for (size_t i = 0; i < fp_call->argument_count; i++)
    cargs[at + i] = arguments[i];
  free(arguments);
  IRInstruction cinstr = {0};
  cinstr.op = IR_OP_CALL_INDIRECT;
  cinstr.location = expression->location;
  cinstr.dest = destination;
  cinstr.lhs = code;
  cinstr.effect_signature = fp_call->effect_signature;
  cinstr.value_type =
      expression->resolved_type
          ? mtlc_type_from_frontend(expression->resolved_type)
          : NULL;
  cinstr.arguments = cargs;
  cinstr.argument_count = fp_call->argument_count + lead;
  cinstr.argument_types = ir_func_ptr_slot_types(
      fp_call->arguments, fp_call->argument_count, lead, func_type);
  int ok = ir_emit(context, function, &cinstr);
  free(cinstr.argument_types);
  for (size_t i = 0; i < fp_call->argument_count + lead; i++)
    ir_operand_destroy(&cargs[i]);
  free(cargs);
  ir_operand_destroy(&code);
  if (!ok) {
    ir_operand_destroy(&destination);
    return 0;
  }
  *out_value = destination;
  return 1;
}

static int ir_coerce_func_ptr_argument(IRLoweringContext *context,
                                       IRFunction *function, Type *param_type,
                                       ASTNode *argument, IROperand *value) {
  if (!ir_convert_to_target(context, function, param_type, argument, value,
                            argument->location)) {
    return 0;
  }
  return !ir_should_coerce_string_to_cstring(context, param_type, argument) ||
         ir_coerce_string_operand_to_cstring(context, function, value,
                                             argument->location);
}

static int ir_c_variadic_fixed(const Type *func_type, size_t prefixed) {
  if (!func_type || func_type->kind != TYPE_FUNCTION_POINTER ||
      !func_type->fn_c_variadic) {
    return 0;
  }
  return (int)(func_type->fn_param_count + prefixed) + 1;
}

static int ir_lower_func_ptr_call(IRLoweringContext *context,
                       IRFunction *function, ASTNode *expression,
                       IROperand *out_value) {
  FuncPtrCall *fp_call = (FuncPtrCall *)expression->data;
  if (!fp_call || !fp_call->function) {
    ir_set_error(context, "Invalid function pointer call");
    return 0;
  }

  IROperand destination = ir_operand_none();
  if (!ir_make_temp_operand(context, &destination)) {
    return 0;
  }

  IROperand func_ptr = ir_operand_none();
  if (!ir_lower_expression(context, function, fp_call->function, &func_ptr)) {
    ir_operand_destroy(&destination);
    return 0;
  }

  IROperand *arguments = NULL;
  if (fp_call->argument_count > 0) {
    arguments = calloc(fp_call->argument_count, sizeof(IROperand));
    if (!arguments) {
      ir_operand_destroy(&func_ptr);
      ir_operand_destroy(&destination);
      ir_set_error(
          context,
          "Out of memory while lowering function pointer call arguments");
      return 0;
    }
  }

  for (size_t i = 0; i < fp_call->argument_count; i++) {
    if (!ir_lower_expression(context, function, fp_call->arguments[i],
                             &arguments[i])) {
      for (size_t j = 0; j < i; j++) {
        ir_operand_destroy(&arguments[j]);
      }
      free(arguments);
      ir_operand_destroy(&func_ptr);
      ir_operand_destroy(&destination);
      return 0;
    }
  }

  Type *func_type = ir_infer_expression_type(context, fp_call->function);
  if (func_type && func_type->kind == TYPE_FUNCTION_POINTER &&
      func_type->fn_param_types) {
    for (size_t i = 0; i < fp_call->argument_count &&
                       i < func_type->fn_param_count;
         i++) {
      if (ir_should_decay_array_to_address(func_type->fn_param_types[i],
                                           fp_call->arguments[i]) &&
          !ir_decay_array_operand_to_address(
              context, function, &arguments[i],
              fp_call->arguments[i]->location)) {
        for (size_t j = 0; j < fp_call->argument_count; j++) {
          ir_operand_destroy(&arguments[j]);
        }
        free(arguments);
        ir_operand_destroy(&func_ptr);
        ir_operand_destroy(&destination);
        return 0;
      }
      if (!ir_coerce_func_ptr_argument(context, function,
                                       func_type->fn_param_types[i],
                                       fp_call->arguments[i], &arguments[i])) {
        for (size_t j = 0; j < fp_call->argument_count; j++) {
          ir_operand_destroy(&arguments[j]);
        }
        free(arguments);
        ir_operand_destroy(&func_ptr);
        ir_operand_destroy(&destination);
        return 0;
      }
      Type *ptype = func_type->fn_param_types[i];
      if (ptype && (ptype->kind == TYPE_FLOAT32 ||
                    ptype->kind == TYPE_FLOAT64 ||
                    ptype->kind == TYPE_FLOAT16 ||
                    ptype->kind == TYPE_BFLOAT16)) {
        ir_operand_apply_float_bits(&arguments[i], ir_type_float_bits(ptype));
      }
    }
  }

  for (size_t i = 0; i < fp_call->argument_count; i++) {
    Type *argument_type =
        fp_call->arguments[i] ? fp_call->arguments[i]->resolved_type : NULL;
    if (!ir_prepare_indirect_argument(context, function, &arguments[i],
                                      argument_type, expression->location)) {
      for (size_t j = 0; j < fp_call->argument_count; j++) {
        ir_operand_destroy(&arguments[j]);
      }
      free(arguments);
      ir_operand_destroy(&func_ptr);
      ir_operand_destroy(&destination);
      return 0;
    }
  }

  IROperand indirect_return_address = ir_operand_none();
  if (ir_indirect_return_passes_by_pointer(expression->resolved_type) &&
      !ir_make_indirect_return_slot(context, function,
                                    expression->resolved_type,
                                    expression->location,
                                    &indirect_return_address)) {
    for (size_t i = 0; i < fp_call->argument_count; i++) {
      ir_operand_destroy(&arguments[i]);
    }
    free(arguments);
    ir_operand_destroy(&func_ptr);
    ir_operand_destroy(&destination);
    return 0;
  }

  if (func_type && func_type->kind == TYPE_FUNCTION_POINTER &&
      func_type->closure_env) {
    return ir_lower_closure_call(context, function, expression, fp_call,
                                 arguments, func_ptr, destination,
                                 indirect_return_address, func_type,
                                 out_value);
  }

  IROperand *emitted_arguments = arguments;
  size_t emitted_argument_count = fp_call->argument_count;
  IROperand *prefixed_arguments = NULL;
  if (indirect_return_address.kind != IR_OPERAND_NONE) {
    prefixed_arguments =
        calloc(fp_call->argument_count + 1, sizeof(IROperand));
    if (!prefixed_arguments) {
      for (size_t i = 0; i < fp_call->argument_count; i++) {
        ir_operand_destroy(&arguments[i]);
      }
      free(arguments);
      ir_operand_destroy(&func_ptr);
      ir_operand_destroy(&indirect_return_address);
      ir_operand_destroy(&destination);
      ir_set_error(context, "Out of memory while lowering an indirect call");
      return 0;
    }
    prefixed_arguments[0] = indirect_return_address;
    indirect_return_address = ir_operand_none();
    for (size_t i = 0; i < fp_call->argument_count; i++)
      prefixed_arguments[i + 1] = arguments[i];
    emitted_arguments = prefixed_arguments;
    emitted_argument_count = fp_call->argument_count + 1;
  }

  IRInstruction instruction = {0};
  instruction.op = IR_OP_CALL_INDIRECT;
  instruction.location = expression->location;
  instruction.dest = destination;
  instruction.effect_signature = fp_call->effect_signature;
  instruction.lhs = func_ptr;
  instruction.value_type =
      expression->resolved_type
          ? mtlc_type_from_frontend(expression->resolved_type)
          : NULL;
  instruction.arguments = emitted_arguments;
  instruction.argument_count = emitted_argument_count;
  instruction.argument_types = ir_func_ptr_slot_types(
      fp_call->arguments, fp_call->argument_count,
      emitted_argument_count - fp_call->argument_count, func_type);
  instruction.c_variadic_fixed = ir_c_variadic_fixed(
      func_type, emitted_argument_count - fp_call->argument_count);

  if (!ir_emit(context, function, &instruction)) {
    free(instruction.argument_types);
    for (size_t i = 0; i < emitted_argument_count; i++) {
      ir_operand_destroy(&emitted_arguments[i]);
    }
    free(prefixed_arguments);
    free(arguments);
    ir_operand_destroy(&func_ptr);
    ir_operand_destroy(&destination);
    return 0;
  }
  free(instruction.argument_types);
  instruction.argument_types = NULL;

  for (size_t i = 0; i < emitted_argument_count; i++) {
    ir_operand_destroy(&emitted_arguments[i]);
  }
  free(prefixed_arguments);
  free(arguments);
  ir_operand_destroy(&func_ptr);

  *out_value = destination;
  return 1;
}

#define IR_HEAP_ALIGNMENT 16

static int ir_emit_layout_storage(IRLoweringContext *context,
                                  IRFunction *function, Type *element,
                                  const IROperand *bytes,
                                  const IROperand *count,
                                  const IROperand *dest,
                                  SourceLocation location) {
  int aligned = element && element->alignment > IR_HEAP_ALIGNMENT;
  if (element && element->meta_layout && element->meta_layout->allocator) {
    return ir_lower_live_note_own_allocator(element) &&
           ir_emit_layout_allocation(context, function, element, bytes, dest,
                                     location);
  }
  if (!aligned && ir_lower_live_heap_type(element)) {
    return ir_lower_live_new(context, function, dest, bytes, element, count,
                             location);
  }
  IRInstruction allocate = {0};
  allocate.op = IR_OP_NEW;
  allocate.location = location;
  allocate.dest = *dest;
  allocate.rhs = *bytes;
  if (aligned) {
    allocate.lhs = ir_operand_int((long long)element->alignment);
  }
  allocate.text =
      (char *)ir_backend_type_name(element && element->name ? element->name
                                                            : "uint8");
  return ir_emit(context, function, &allocate);
}

static int ir_emit_layout_bytes(IRLoweringContext *context,
                                IRFunction *function, Type *element,
                                const IROperand *count, SourceLocation location,
                                IROperand *out) {
  if (type_is_columnar(element)) {
    return ir_emit_column_bytes(context, function, element, count, location,
                                out);
  }
  IROperand size = ir_operand_int((long long)element->size);
  return ir_emit_binary_temp(context, function, "*", count, &size, location,
                             out);
}

static int ir_lower_layout_query(IRLoweringContext *context,
                                 IRFunction *function, ASTNode *expression,
                                 IROperand *out_value) {
  CallExpression *call = (CallExpression *)expression->data;
  Type *element =
      type_checker_layout_subject(context->type_checker, call->object);
  IROperand argument = ir_operand_none();
  int ok;
  if (!element || call->argument_count != 1 ||
      !ir_lower_expression(context, function, call->arguments[0], &argument)) {
    ir_set_error(context, "Unable to lower a layoutof query");
    return 0;
  }
  if (strcmp(call->function_name, "bytes") == 0) {
    ok = ir_emit_layout_bytes(context, function, element, &argument,
                              expression->location, out_value);
  } else {
    ok = ir_make_temp_operand(context, out_value) &&
         ir_emit_layout_storage(context, function, element, &argument, NULL,
                                out_value, expression->location);
  }
  ir_operand_destroy(&argument);
  return ok;
}

static int ir_lower_new_view(IRLoweringContext *context, IRFunction *function,
                             ASTNode *expression, NewExpression *new_expression,
                             Type *view_type, IROperand *out_value) {
  size_t rank = type_view_rank(view_type);
  Type *element = view_type->base_type;
  IROperand extents[16];
  IROperand leads[16];
  IROperand total = ir_operand_none();
  IROperand bytes = ir_operand_none();
  IROperand pointer = ir_operand_none();
  IROperand view_address = ir_operand_none();
  IROperand element_size = ir_operand_none();
  char *view_name = NULL;
  int ok = 0;

  for (size_t k = 0; k < 16; k++) {
    extents[k] = ir_operand_none();
    leads[k] = ir_operand_none();
  }
  if (rank > 16 || new_expression->extent_count + 1 != rank) {
    ir_set_error(context, "'new T[m, n]' extent count does not match its view");
    return 0;
  }
  if (!ir_lower_expression(context, function, new_expression->count,
                           &extents[0])) {
    return 0;
  }
  for (size_t k = 1; k < rank; k++) {
    if (!ir_lower_expression(context, function,
                             new_expression->extents[k - 1], &extents[k])) {
      goto done;
    }
  }
  for (size_t k = rank - 1; k > 0; k--) {
    if (k == rank - 1) {
      leads[k - 1] = ir_clone_operand_local(&extents[k]);
      if (leads[k - 1].kind != extents[k].kind) {
        goto done;
      }
    } else if (!ir_emit_binary_temp(context, function, "*", &leads[k],
                                    &extents[k], expression->location,
                                    &leads[k - 1])) {
      goto done;
    }
  }
  if (!ir_emit_binary_temp(context, function, "*", &extents[0], &leads[0],
                           expression->location, &total)) {
    goto done;
  }
  element_size = ir_operand_int((long long)element->size);
  if (!ir_emit_binary_temp(context, function, "*", &total, &element_size,
                           expression->location, &bytes) ||
      !ir_make_temp_operand(context, &pointer)) {
    goto done;
  }
  if (!ir_emit_layout_storage(context, function, element, &bytes, &total,
                              &pointer, expression->location)) {
    goto done;
  }
  view_name = ir_new_label_name(context, "view");
  if (!view_name ||
      !ir_emit_local_declaration(context, function, view_name,
                                 view_type->name, expression->location) ||
      !ir_emit_address_of_symbol(context, function, view_name,
                                 expression->location, &view_address) ||
      !ir_emit_store_word(context, function, &view_address, 0, &pointer,
                          expression->location)) {
    goto done;
  }
  for (size_t k = 0; k < rank; k++) {
    if (!ir_emit_store_word(context, function, &view_address, 8 + 8 * k,
                            &extents[k], expression->location)) {
      goto done;
    }
  }
  for (size_t k = 0; k + 1 < rank; k++) {
    if (!ir_emit_store_word(context, function, &view_address,
                            8 + 8 * rank + 8 * k, &leads[k],
                            expression->location)) {
      goto done;
    }
  }
  *out_value = ir_operand_symbol(view_name);
  ok = out_value->name != NULL;

done:
  free(view_name);
  for (size_t k = 0; k < 16; k++) {
    ir_operand_destroy(&extents[k]);
    ir_operand_destroy(&leads[k]);
  }
  ir_operand_destroy(&total);
  ir_operand_destroy(&bytes);
  ir_operand_destroy(&pointer);
  ir_operand_destroy(&view_address);
  return ok;
}

static int ir_lower_new_expression(IRLoweringContext *context,
                                   IRFunction *function,
                                   ASTNode *expression,
                                   IROperand *out_value);
static int ir_lower_cast_expression(IRLoweringContext *context,
                                    IRFunction *function,
                                    ASTNode *expression,
                                    IROperand *out_value);

static int ir_lower_lambda(IRLoweringContext *context, IRFunction *function,
                           ASTNode *expression, IROperand *out_value) {
    FunctionDeclaration *lam = (FunctionDeclaration *)expression->data;
    if (!lam || !lam->name) {
      ir_set_error(context, "Internal: lambda was not converted");
      return 0;
    }
    if (lam->captured_count > 0) {
      IROperand dest = ir_operand_none();
      if (!ir_make_temp_operand(context, &dest)) {
        return 0;
      }
      IROperand *args = calloc(lam->captured_count, sizeof(IROperand));
      if (!args) {
        ir_operand_destroy(&dest);
        return 0;
      }
      for (size_t i = 0; i < lam->captured_count; i++)
        args[i] = ir_operand_symbol(
            ir_local_ir_name(context, lam->captured_names[i]));
      IRInstruction call = {0};
      call.op = IR_OP_CALL;
      call.location = expression->location;
      call.dest = dest;
      call.text = lam->name;
      call.arguments = args;
      call.argument_count = lam->captured_count;
      int ok = ir_emit(context, function, &call);
      for (size_t i = 0; i < lam->captured_count; i++)
        ir_operand_destroy(&args[i]);
      free(args);
      if (!ok) {
        ir_operand_destroy(&dest);
        return 0;
      }
      *out_value = dest;
      return 1;
    }
    return ir_emit_address_of_symbol(context, function, lam->name,
                                     expression->location, out_value);
}

static int ir_lower_closure_adapt(IRLoweringContext *context, IRFunction *function,
                                  ASTNode *expression, IROperand *out_value) {
    ClosureAdapt *adapt = (ClosureAdapt *)expression->data;
    if (!adapt || !adapt->ctor_name || !adapt->inner) {
      ir_set_error(context, "Internal: closure adapter was not synthesized");
      return 0;
    }
    IROperand thin_val = ir_operand_none();
    if (!ir_lower_expression(context, function, adapt->inner, &thin_val)) {
      return 0;
    }
    IROperand dest = ir_operand_none();
    if (!ir_make_temp_operand(context, &dest)) {
      ir_operand_destroy(&thin_val);
      return 0;
    }
    IROperand args[1];
    args[0] = thin_val;
    IRInstruction call = {0};
    call.op = IR_OP_CALL;
    call.location = expression->location;
    call.dest = dest;
    call.text = adapt->ctor_name;
    call.arguments = args;
    call.argument_count = 1;
    int ok = ir_emit(context, function, &call);
    ir_operand_destroy(&thin_val);
    if (!ok) {
      ir_operand_destroy(&dest);
      return 0;
    }
    *out_value = dest;
    return 1;
}

static int ir_pin_identifier_read(IRLoweringContext *context,
                                  IRFunction *function, ASTNode *expression,
                                  IROperand *out_value) {
  Type *type = expression->resolved_type;
  if (type->kind == TYPE_ARRAY || type->kind == TYPE_FUNCTION_POINTER ||
      type_is_comptime_only(type) || !type->name) {
    return 1;
  }
  char *pinned = ir_new_label_name(context, "read");
  if (!pinned ||
      !ir_emit_local_declaration(context, function, pinned, type->name,
                                 expression->location) ||
      !ir_store_named_local_value(context, function, pinned, type, out_value,
                                  expression->location)) {
    free(pinned);
    return 0;
  }
  ir_operand_destroy(out_value);
  *out_value = ir_operand_symbol(pinned);
  free(pinned);
  return out_value->name != NULL;
}

static int ir_lower_identifier_value(IRLoweringContext *context, IRFunction *function,
                                     ASTNode *expression, IROperand *out_value) {
    Identifier *identifier = (Identifier *)expression->data;
    if (!identifier || !identifier->name) {
      ir_set_error(context, "Malformed identifier expression");
      return 0;
    }
    if (context->refine_binding_active && context->refine_binding_name &&
        strcmp(identifier->name, context->refine_binding_name) == 0) {
      *out_value = ir_operand_copy(&context->refine_binding_value);
      return 1;
    }
    Symbol *symbol =
        context->symbol_table &&
                !ir_local_binding_find(context, identifier->name)
            ? symbol_table_lookup(context->symbol_table, identifier->name)
            : NULL;
    if (symbol && symbol->kind == SYMBOL_CONSTANT) {
      *out_value = ir_operand_int(symbol->data.constant.value);
      return 1;
    }
    if (symbol && symbol->kind == SYMBOL_VARIABLE && symbol->is_immutable &&
        symbol->has_constant_value && symbol->constant_is_float &&
        !symbol->is_extern && symbol->scope &&
        symbol->scope->type == SCOPE_GLOBAL && symbol->type) {
      if (symbol->type->kind == TYPE_FLOAT32) {
        *out_value = ir_operand_float_sized(
            (double)(float)symbol->constant_float_value, 32);
        return 1;
      }
      if (symbol->type->kind == TYPE_FLOAT64) {
        *out_value = ir_operand_float(symbol->constant_float_value);
        return 1;
      }
    }

    if (symbol && symbol->kind == SYMBOL_TAGGED_ENUM_CONSTRUCTOR &&
        symbol->data.constructor.payload_type == NULL) {
      return ir_emit_tagged_enum_construct(context, function, symbol,
                                           NULL, expression->location,
                                           out_value);
    }

    if (symbol && symbol->kind == SYMBOL_FUNCTION &&
        expression->resolved_type &&
        expression->resolved_type->kind == TYPE_FUNCTION_POINTER) {
      return ir_emit_address_of_symbol(
          context, function, ir_local_ir_name(context, identifier->name),
          expression->location, out_value);
    }

    if (ir_small_float_local(context, function, identifier->name,
                             ir_local_ir_name(context, identifier->name),
                             expression->resolved_type)) {
      return ir_emit_small_float_home_load(
          context, function, ir_local_ir_name(context, identifier->name),
          expression->resolved_type, expression->location, out_value);
    }
    *out_value =
        ir_operand_symbol(ir_local_ir_name(context, identifier->name));
    if (!out_value->name) {
      ir_set_error(context, "Out of memory while lowering identifier");
      return 0;
    }
    if (context->pin_identifier_reads && expression->resolved_type &&
        ir_local_binding_find(context, identifier->name)) {
      return ir_pin_identifier_read(context, function, expression, out_value);
    }
    return 1;
}

static int ir_lower_member_or_index(IRLoweringContext *context,
                                    IRFunction *function,
                                    ASTNode *expression,
                                    IROperand *out_value) {
  if (ir_expression_is_column_element(context, expression)) {
    return ir_lower_column_element_load(context, function, expression,
                                        out_value);
  }
  if (ir_expression_is_packed_field(context, expression)) {
    return ir_lower_packed_load(context, function, expression, out_value);
  }
  if (expression->type == AST_MEMBER_ACCESS && !context->freeing_column_data) {
    MemberAccess *m = (MemberAccess *)expression->data;
    Type *held = m && m->object ? ir_infer_expression_type(context, m->object)
                                : NULL;
    if (held && held->kind == TYPE_SLICE && type_is_columnar(held->base_type) &&
        m->member && strcmp(m->member, "data") == 0) {
      char message[400];
      snprintf(message, sizeof(message),
               "'.data' on a slice of '%s' points at the first region, and a "
               "'%s*' expects them all together. Only free(s.data) reads it",
               held->base_type->name, held->base_type->name);
      ir_layout_refuse(context, expression->location, message);
      return 0;
    }
  }
  if (expression->type == AST_MEMBER_ACCESS) {
    MemberAccess *m = (MemberAccess *)expression->data;
    if (m && m->object && m->object->type == AST_IDENTIFIER && m->member) {
      Identifier *obj_id = (Identifier *)m->object->data;
      if (obj_id && obj_id->name && context->symbol_table) {
        Symbol *enum_sym =
            symbol_table_lookup(context->symbol_table, obj_id->name);
        if (enum_sym && enum_sym->kind == SYMBOL_ENUM) {
          Type *enum_type = enum_sym->type;
          if (enum_type && enum_type->kind == TYPE_ENUM &&
              enum_type->enum_member_names) {
            for (size_t i = 0; i < enum_type->enum_member_count; i++) {
              if (enum_type->enum_member_names[i] &&
                  strcmp(enum_type->enum_member_names[i], m->member) == 0 &&
                  enum_type->enum_member_values) {
                *out_value = ir_operand_int(enum_type->enum_member_values[i]);
                return 1;
              }
            }
          }
          Symbol *variant_sym = symbol_table_enum_constructor(
              context->symbol_table, enum_type, m->member);
          if (variant_sym &&
              variant_sym->data.constructor.payload_type == NULL) {
            return ir_emit_tagged_enum_construct(context, function, variant_sym,
                                                 NULL, expression->location,
                                                 out_value);
          }
        }
      }
    }
  }
    IROperand address = ir_operand_none();
    Type *value_type = NULL;
    if (!ir_lower_lvalue_address(context, function, expression, &address,
                                 &value_type)) {
      return 0;
    }
    if (!value_type) {
      ir_operand_destroy(&address);
      ir_set_error(context, "Cannot determine type for load");
      return 0;
    }

    IROperand destination = ir_operand_none();
    if (!ir_make_temp_operand(context, &destination)) {
      ir_operand_destroy(&address);
      return 0;
    }

    {
      int handled = ir_try_load_aggregate_by_value(
          context, function, &address, value_type, expression->location,
          out_value);
      if (handled >= 0) {
        ir_operand_destroy(&destination);
        return handled;
      }
    }

    IRInstruction load = {0};
    load.op = IR_OP_LOAD;
    load.location = expression->location;
    load.dest = destination;
    load.lhs = address;
    load.rhs = ir_operand_int(ir_type_storage_size(value_type));
    ir_load_apply_float_type(&load, value_type);
    ir_load_apply_unsigned(&load, value_type);
    ir_access_apply_alias_class(&load, value_type);
    if (!ir_emit(context, function, &load)) {
      ir_operand_destroy(&destination);
      ir_operand_destroy(&address);
      return 0;
    }
    destination.float_bits = load.dest.float_bits;

    ir_operand_destroy(&address);
    *out_value = destination;
    return 1;
}

static int ir_lower_expression_inner(IRLoweringContext *context,
                                     IRFunction *function,
                                     ASTNode *expression,
                                     IROperand *out_value);

static int ir_binary_keeps_address_width(const ASTNode *expression) {
  const BinaryExpression *binary = (const BinaryExpression *)expression->data;
  const char *op = binary ? binary->operator : NULL;
  return op && (strcmp(op, "+") == 0 || strcmp(op, "-") == 0 ||
                strcmp(op, "*") == 0 || strcmp(op, "<<") == 0);
}

static int ir_widen_for_refinement(IRLoweringContext *context,
                                   IRFunction *function, ASTNode *expression,
                                   const IROperand *value,
                                   IROperand *widened) {
  const Type *held = expression->resolved_type;
  const Type *base = expression->proven_refinement;
  IRInstruction cast = {0};
  *widened = ir_operand_none();
  while (held && held->refined_base) {
    held = held->refined_base;
  }
  while (base && base->refined_base) {
    base = base->refined_base;
  }
  if (!held || !base || !base->name || value->kind == IR_OPERAND_INT ||
      held->kind == TYPE_ENUM || base->kind == TYPE_ENUM ||
      !type_checker_is_integer_type((Type *)held) ||
      !type_checker_is_integer_type((Type *)base) ||
      held->kind == base->kind) {
    return 1;
  }
  if (!ir_make_temp_operand(context, widened)) {
    return 0;
  }
  cast.op = IR_OP_CAST;
  cast.location = expression->location;
  cast.dest = *widened;
  cast.lhs = *value;
  cast.text = (char *)ir_backend_type_name(base->name);
  cast.value_type = mtlc_type_from_frontend((Type *)base);
  cast.is_unsigned = ir_type_is_unsigned_integer((Type *)held);
  return ir_emit(context, function, &cast);
}

static int ir_emit_proven_check(IRLoweringContext *context,
                                IRFunction *function, ASTNode *expression,
                                const IROperand *value) {
  IROperand widened = ir_operand_none();
  const IROperand *checked = value;
  int ok = 1;
  if (!ir_widen_for_refinement(context, function, expression, value,
                               &widened)) {
    return 0;
  }
  if (widened.kind != IR_OPERAND_NONE) {
    checked = &widened;
  }
  if (expression->proven_predicate) {
    ok = ir_emit_refinement_predicate(context, function, expression->location,
                                      checked, expression->proven_refinement,
                                      expression->proven_predicate,
                                      expression->proven_binding);
  } else if (expression->proven_refinement->refine_has_range) {
    ok = ir_emit_refinement_check(context, function, expression->location,
                                  checked, expression->proven_refinement);
  }
  ir_operand_destroy(&widened);
  return ok;
}

int ir_lower_expression(IRLoweringContext *context, IRFunction *function,
                        ASTNode *expression, IROperand *out_value) {
  int saved_depth = context ? context->address_width_depth : 0;
  int lowered;
  if (context && expression &&
      (expression->type == AST_FUNCTION_CALL ||
       expression->type == AST_FUNC_PTR_CALL ||
       expression->type == AST_LAMBDA_EXPRESSION ||
       expression->type == AST_CLOSURE_ADAPT_EXPRESSION ||
       expression->type == AST_NEW_EXPRESSION ||
       expression->type == AST_VALUE_SCOPE ||
       expression->type == AST_CAST_EXPRESSION ||
       (expression->type == AST_BINARY_EXPRESSION &&
        !ir_binary_keeps_address_width(expression)))) {
    context->address_width_depth = 0;
  }
  lowered = ir_lower_expression_inner(context, function, expression, out_value);
  if (context) {
    context->address_width_depth = saved_depth;
  }
  if (!lowered) {
    return 0;
  }
  if (context && context->emit_refinement_checks && expression &&
      expression->proven_refinement) {
    return ir_emit_proven_check(context, function, expression, out_value);
  }
  return 1;
}

static int ir_runtime_value_allowed(IRLoweringContext *context,
                                    const ASTNode *expression) {
  if (expression->resolved_type &&
      type_is_comptime_only(expression->resolved_type)) {
    if (context->type_checker) {
      type_checker_reject_comptime_escape(context->type_checker,
                                          expression->location,
                                          expression->resolved_type);
    }
    ir_set_error(context,
                 "value of type '%s' cannot escape into runtime code",
                 expression->resolved_type->name
                     ? expression->resolved_type->name
                     : "Type");
    return 0;
  }
  if (expression->type == AST_MEMBER_ACCESS) {
    const MemberAccess *member = (const MemberAccess *)expression->data;
    if (member && member->object && member->object->resolved_type &&
        type_is_comptime_only(member->object->resolved_type)) {
      ir_set_error(context,
                   "compile-time field member '%s' was not folded",
                   member->member ? member->member : "<unknown>");
      return 0;
    }
  }
  return 1;
}

static int ir_lower_literal_value(IRLoweringContext *context,
                                  ASTNode *expression, IROperand *out_value) {
  if (expression->type == AST_NUMBER_LITERAL) {
    const NumberLiteral *literal = (const NumberLiteral *)expression->data;
    if (!literal) {
      ir_set_error(context, "Malformed number literal");
      return 0;
    }
    if (literal->is_float) {
      Type *literal_type = ir_infer_expression_type(context, expression);
      *out_value =
          literal_type && literal_type->kind == TYPE_FLOAT32
              ? ir_operand_float_sized((double)(float)literal->float_value, 32)
              : ir_operand_float(literal->float_value);
    } else {
      *out_value = ir_operand_int(literal->int_value);
    }
    return 1;
  }
  const StringLiteral *literal = (const StringLiteral *)expression->data;
  if (!literal || !literal->value) {
    ir_set_error(context, "Malformed string literal");
    return 0;
  }
  *out_value = ir_operand_string_n(literal->value, literal->length);
  if (!out_value->name) {
    ir_set_error(context, "Out of memory while lowering string literal");
    return 0;
  }
  return 1;
}

static int ir_lower_expression_inner(IRLoweringContext *context,
                                     IRFunction *function,
                                     ASTNode *expression,
                                     IROperand *out_value) {
  if (!context || !function || !expression || !out_value) {
    return 0;
  }
  if (expression->resolved_type &&
      type_checker_is_tile(expression->resolved_type)) {
    return ir_lower_tile_expression(context, function, expression, NULL,
                                    out_value);
  }

  *out_value = ir_operand_none();

  if (!ir_runtime_value_allowed(context, expression)) {
    return 0;
  }

  switch (expression->type) {
  case AST_NUMBER_LITERAL:
  case AST_STRING_LITERAL:
    return ir_lower_literal_value(context, expression, out_value);

  case AST_IDENTIFIER:
    return ir_lower_identifier_value(context, function, expression, out_value);

  case AST_BINARY_EXPRESSION:
    return ir_lower_binary_expression(context, function, expression,
                                      out_value);

  case AST_CLOSURE_ADAPT_EXPRESSION:
    return ir_lower_closure_adapt(context, function, expression, out_value);

  case AST_LAMBDA_EXPRESSION:
    return ir_lower_lambda(context, function, expression, out_value);

  case AST_UNARY_EXPRESSION:
    return ir_lower_unary_expression(context, function, expression,
                                     out_value);

  case AST_MEMBER_ACCESS:
  case AST_INDEX_EXPRESSION:
    return ir_lower_member_or_index(context, function, expression,
                                    out_value);

  case AST_NEW_EXPRESSION:
    return ir_lower_new_expression(context, function, expression, out_value);

  case AST_CAST_EXPRESSION:
    return ir_lower_cast_expression(context, function, expression, out_value);

  case AST_FUNCTION_CALL:
    return ir_lower_call_expression(context, function, expression, out_value);

  case AST_FUNC_PTR_CALL:
    return ir_lower_func_ptr_call(context, function, expression,
                                  out_value);

  case AST_VALUE_SCOPE:
    return ir_lower_value_scope(context, function, expression, out_value);

  case AST_AGGREGATE_LITERAL: {
    Type *literal_type = expression->resolved_type;
    char *home = literal_type && literal_type->name
                     ? ir_new_label_name(context, "literal")
                     : NULL;
    if (!home ||
        !ir_emit_local_declaration(context, function, home, literal_type->name,
                                   expression->location) ||
        !ir_emit_aggregate_literal_copy_to_symbol(context, function, home,
                                                  expression, literal_type,
                                                  expression->location)) {
      if (!home) {
        ir_set_error(context, "An aggregate literal here has no type");
      }
      free(home);
      return 0;
    }
    *out_value = ir_operand_symbol(home);
    free(home);
    return out_value->name != NULL;
  }

  default:
    ir_set_error(context, "Unsupported expression type in pure IR lowering");
    return 0;
  }
}

static int ir_lower_new_expression(IRLoweringContext *context,
                                   IRFunction *function,
                                   ASTNode *expression,
                                   IROperand *out_value) {
  NewExpression *new_expression = (NewExpression *)expression->data;
  if (!new_expression || !new_expression->type_name) {
    ir_set_error(context, "Invalid new expression");
    return 0;
  }

  if (new_expression->count) {
    Type *slice_type = expression->resolved_type;
    Type *element = slice_type ? slice_type->base_type : NULL;
    IROperand count = ir_operand_none();
    IROperand bytes = ir_operand_none();
    IROperand pointer = ir_operand_none();
    IROperand slice_address = ir_operand_none();
    IROperand slot = ir_operand_none();
    char *slice_name = NULL;
    IRInstruction store = {0};

    if (!slice_type || slice_type->kind != TYPE_SLICE || !element ||
        element->size == 0) {
      ir_set_error(context, "'new T[n]' reached lowering without a slice "
                            "type");
      return 0;
    }
    if (type_view_rank(slice_type) > 1) {
      if (type_is_columnar(element)) {
        ir_set_error(context,
                     "A view of more than one dimension needs one element "
                     "size, and '%s' keeps its fields in separate regions",
                     element->name ? element->name : "?");
        return 0;
      }
      return ir_lower_new_view(context, function, expression, new_expression,
                               slice_type, out_value);
    }
    if (!ir_lower_expression(context, function, new_expression->count,
                             &count) ||
        !ir_make_temp_operand(context, &pointer)) {
      ir_operand_destroy(&count);
      ir_operand_destroy(&pointer);
      return 0;
    }

    Type *count_type = new_expression->count->resolved_type;
    if (count_type && count_type->size > 0 && count_type->size < 8 &&
        count.kind != IR_OPERAND_INT &&
        !ir_widen_for_format(context, function, expression->location, &count,
                             "int64", 0)) {
      ir_operand_destroy(&pointer);
      return 0;
    }
    if (!ir_emit_allocation_count_check(context, function,
                                        expression->location, &count,
                                        (long long)element->size) ||
        !ir_emit_layout_bytes(context, function, element, &count,
                              expression->location, &bytes) ||
        !ir_emit_layout_storage(context, function, element, &bytes, &count,
                                &pointer, expression->location) ||
        !ir_emit_allocation_result_check(context, function,
                                         expression->location, &pointer,
                                         &bytes)) {
      ir_operand_destroy(&count);
      ir_operand_destroy(&bytes);
      ir_operand_destroy(&pointer);
      return 0;
    }

    slice_name = ir_new_label_name(context, "slice");
    if (!slice_name ||
        !ir_emit_local_declaration(context, function, slice_name,
                                   slice_type->name, expression->location) ||
        !ir_emit_address_of_symbol(context, function, slice_name,
                                   expression->location, &slice_address)) {
      free(slice_name);
      ir_operand_destroy(&count);
      ir_operand_destroy(&bytes);
      ir_operand_destroy(&pointer);
      ir_operand_destroy(&slice_address);
      return 0;
    }

    store.op = IR_OP_STORE;
    store.location = expression->location;
    store.dest = ir_clone_operand_local(&slice_address);
    store.lhs = pointer;
    ir_access_set_pointer_width(&store);
    if (!ir_emit(context, function, &store)) {
      ir_operand_destroy(&store.dest);
      free(slice_name);
      ir_operand_destroy(&count);
      ir_operand_destroy(&bytes);
      ir_operand_destroy(&pointer);
      ir_operand_destroy(&slice_address);
      return 0;
    }
    ir_operand_destroy(&store.dest);

    if (!ir_emit_address_with_offset(context, function, &slice_address, 8,
                                     expression->location, &slot)) {
      free(slice_name);
      ir_operand_destroy(&count);
      ir_operand_destroy(&bytes);
      ir_operand_destroy(&pointer);
      ir_operand_destroy(&slice_address);
      return 0;
    }
    {
      IRInstruction length = {0};
      length.op = IR_OP_STORE;
      length.location = expression->location;
      length.dest = slot;
      length.lhs = count;
      length.rhs = ir_operand_int(8);
      if (!ir_emit(context, function, &length)) {
        ir_operand_destroy(&slot);
        free(slice_name);
        ir_operand_destroy(&count);
        ir_operand_destroy(&bytes);
        ir_operand_destroy(&pointer);
        ir_operand_destroy(&slice_address);
        return 0;
      }
    }
    ir_operand_destroy(&slot);
    ir_operand_destroy(&slice_address);
    ir_operand_destroy(&count);
    ir_operand_destroy(&bytes);
    ir_operand_destroy(&pointer);

    *out_value = ir_operand_symbol(slice_name);
    free(slice_name);
    return out_value->name != NULL;
  }

  Type *allocated_type = NULL;
  Type *new_ref_type = NULL;
  if (context->type_checker) {
    Type *new_expr_type =
        type_checker_infer_type(context->type_checker, expression);
    if (new_expr_type && new_expr_type->kind == TYPE_POINTER) {
      allocated_type = new_expr_type->base_type;
    }
    if (type_is_element_ref(new_expr_type)) {
      allocated_type = new_expr_type->base_type;
      new_ref_type = new_expr_type;
    }
    if (!allocated_type) {
      allocated_type = type_checker_get_type_by_name(context->type_checker,
                                                     new_expression->type_name);
    }
  }
  int allocation_size =
      (allocated_type && allocated_type->size > 0 &&
       allocated_type->size <= (size_t)INT_MAX)
          ? (int)allocated_type->size
          : 8;

  IROperand destination = ir_operand_none();
  if (!ir_make_temp_operand(context, &destination)) {
    return 0;
  }

  IROperand bytes = ir_operand_int(allocation_size);
  if (!ir_emit_layout_storage(context, function, allocated_type, &bytes, NULL,
                              &destination, expression->location)) {
    ir_operand_destroy(&destination);
    return 0;
  }

  if (new_ref_type) {
    IROperand zero = ir_operand_int(0);
    IROperand one = ir_operand_int(1);
    int ok = ir_lower_make_element_ref(context, function, new_ref_type, &destination,
                                       &zero, &one, expression->location, out_value);
    ir_operand_destroy(&destination);
    return ok;
  }
  *out_value = destination;
  return 1;
}

static int ir_cast_keeps_aggregate(Type *target, Type *source) {
  target = type_checker_refinement_base(target);
  source = type_checker_refinement_base(source);
  if (!target || !source || target->kind != source->kind ||
      type_checker_is_tile(target) || type_checker_is_tile(source)) {
    return 0;
  }
  return target->kind == TYPE_STRUCT || target->kind == TYPE_TAGGED_ENUM ||
         target->kind == TYPE_ARRAY || target->kind == TYPE_SLICE ||
         target->kind == TYPE_STRING;
}

static int ir_lower_cast_expression(IRLoweringContext *context,
                                    IRFunction *function,
                                    ASTNode *expression,
                                    IROperand *out_value) {
  CastExpression *cast_expr = (CastExpression *)expression->data;
  if (!cast_expr || !cast_expr->type_name || !cast_expr->operand) {
    ir_set_error(context, "Invalid cast expression");
    return 0;
  }

  Type *cast_target = ir_resolve_named_type(context, cast_expr->type_name);
  if (cast_expr->operand->type == AST_AGGREGATE_LITERAL ||
      ir_cast_keeps_aggregate(
          cast_target, ir_infer_expression_type(context, cast_expr->operand))) {
    return ir_lower_expression(context, function, cast_expr->operand,
                               out_value);
  }
  if (type_is_element_ref(cast_target)) {
    if (type_is_element_ref(ir_infer_expression_type(context, cast_expr->operand))) {
      return ir_lower_expression(context, function, cast_expr->operand, out_value);
    }
    IROperand zero = ir_operand_int(0);
    return ir_lower_make_element_ref(context, function, cast_target, &zero, &zero,
                                     &zero, expression->location, out_value);
  }
  int target_is_pointer =
      cast_target && (cast_target->kind == TYPE_POINTER ||
                      cast_target->kind == TYPE_FUNCTION_POINTER);
  ASTNode *cast_operand = cast_expr->operand;

  if (target_is_pointer && cast_operand->type == AST_CAST_EXPRESSION &&
      cast_operand->data) {
    CastExpression *inner = (CastExpression *)cast_operand->data;
    Type *mid = inner->type_name
                    ? ir_resolve_named_type(context, inner->type_name)
                    : NULL;
    Type *source = inner->operand ? inner->operand->resolved_type : NULL;
    if (mid && source && inner->operand &&
        type_checker_is_integer_type(mid) &&
        (source->kind == TYPE_POINTER ||
         source->kind == TYPE_FUNCTION_POINTER)) {
      cast_operand = inner->operand;
    }
  }

  IROperand operand = ir_operand_none();
  if (!ir_lower_expression(context, function, cast_operand, &operand)) {
    return 0;
  }

  if (cast_target && cast_target->kind == TYPE_BOOL) {
    if (!ir_normalize_to_bool(context, function, cast_target, cast_operand,
                              &operand, expression->location)) {
      ir_operand_destroy(&operand);
      return 0;
    }
    *out_value = operand;
    return 1;
  }

  if (cast_target && ir_expression_is_string(context, cast_operand) &&
      (target_is_pointer || type_checker_is_integer_type(cast_target)) &&
      !ir_coerce_string_operand_to_cstring(context, function, &operand,
                                           expression->location)) {
    ir_operand_destroy(&operand);
    return 0;
  }

  IROperand destination = ir_operand_none();
  if (!ir_make_temp_operand(context, &destination)) {
    ir_operand_destroy(&operand);
    return 0;
  }

  IRInstruction instruction = {0};
  instruction.op = IR_OP_CAST;
  instruction.location = expression->location;
  instruction.dest = destination;
  instruction.lhs = operand;
  instruction.text = (char *)ir_backend_type_name(cast_expr->type_name);
  instruction.value_type = expression->resolved_type
                               ? mtlc_type_from_frontend(
                                     expression->resolved_type)
                               : NULL;
  instruction.uniform_value =
      expression->resolved_type && expression->resolved_type->refine_uniform;
  instruction.is_float = ir_expression_is_floating(context, cast_operand);
  instruction.is_unsigned =
      !instruction.is_float &&
      ir_type_is_unsigned_integer(
          ir_infer_expression_type(context, cast_operand));
  if (instruction.is_float) {
    instruction.float_bits = ir_expression_float_bits(context, cast_operand);
    if (instruction.float_bits == 0) {
      instruction.float_bits = 64;
    }
  }
  {
    int target_bits =
        ir_named_type_float_bits(context, cast_expr->type_name);
    if (target_bits) {
      instruction.dest.float_bits = target_bits;
      destination.float_bits = target_bits;
    }
  }

  if (!ir_emit(context, function, &instruction)) {
    ir_operand_destroy(&destination);
    ir_operand_destroy(&operand);
    return 0;
  }

  ir_operand_destroy(&operand);
  *out_value = destination;
  return 1;
}
