#include "ir_optimize_internal.h"
#include "../ir_optimize.h"

#include <ctype.h>

typedef struct {
  char **names;
  size_t count;
  size_t capacity;
} IRUgNames;

static int ir_ug_has(const IRUgNames *set, const char *name) {
  for (size_t i = 0; name && i < set->count; i++) {
    if (strcmp(set->names[i], name) == 0) {
      return 1;
    }
  }
  return 0;
}

static int ir_ug_add(IRUgNames *set, const char *name) {
  if (!name || ir_ug_has(set, name)) {
    return 1;
  }
  if (set->count == set->capacity) {
    size_t cap = set->capacity ? set->capacity * 2 : 16;
    char **grown = realloc(set->names, cap * sizeof(*grown));
    if (!grown) {
      return 0;
    }
    set->names = grown;
    set->capacity = cap;
  }
  set->names[set->count] = (char *)name;
  set->count++;
  return 1;
}

static int ir_ug_names(const IROperand *op, const char *name) {
  return op->kind == IR_OPERAND_SYMBOL && op->name &&
         strcmp(op->name, name) == 0;
}

static int ir_ug_word_in(const char *text, const char *name) {
  size_t n = name ? strlen(name) : 0;
  for (const char *at = text ? strstr(text, name) : NULL; n && at;
       at = strstr(at + 1, name)) {
    int before = at > text && (isalnum((unsigned char)at[-1]) ||
                               at[-1] == '_' || at[-1] == '.');
    int after = isalnum((unsigned char)at[n]) || at[n] == '_';
    if (!before && !after) {
      return 1;
    }
  }
  return 0;
}

static int ir_ug_symbol_ok(const IRProgram *program,
                           const IRModuleSymbol *sym) {
  if (sym->kind != IR_MODSYM_VARIABLE || !sym->name || sym->is_extern ||
      sym->is_exported || sym->is_volatile || sym->has_unfoldable_initializer ||
      sym->init_string || sym->init_symbol_ref || sym->init_reloc_count ||
      sym->init_is_float || sym->const_value ||
      (sym->init_bytes && !ir_init_image_is_all_zero(sym)) ||
      (!sym->init_bytes && sym->has_initializer && sym->init_bits != 0) ||
      ir_program_extern_binds(program, sym->name)) {
    return 0;
  }
  for (size_t i = 0; i < program->module_symbol_count; i++) {
    const IRModuleSymbol *other = &program->module_symbols[i];
    if (other->init_symbol_ref &&
        strcmp(other->init_symbol_ref, sym->name) == 0) {
      return 0;
    }
    for (size_t r = 0; r < other->init_reloc_count; r++) {
      if (other->init_relocs[r].symbol &&
          strcmp(other->init_relocs[r].symbol, sym->name) == 0) {
        return 0;
      }
    }
  }
  return 1;
}

static int ir_ug_operand_derived(const IRUgNames *derived,
                                 const IROperand *op) {
  return (op->kind == IR_OPERAND_TEMP || op->kind == IR_OPERAND_SYMBOL) &&
         ir_ug_has(derived, op->name);
}

static int ir_ug_derives(const IRInstruction *in, const char *global,
                         const IRUgNames *derived) {
  if (in->op == IR_OP_ADDRESS_OF) {
    return ir_ug_names(&in->lhs, global);
  }
  if (in->op == IR_OP_BINARY || in->op == IR_OP_UNARY ||
      in->op == IR_OP_CAST || in->op == IR_OP_ASSIGN) {
    return ir_ug_operand_derived(derived, &in->lhs) ||
           ir_ug_operand_derived(derived, &in->rhs);
  }
  return 0;
}

static int ir_ug_function_local(const IRFunction *fn, const char *name) {
  for (size_t k = 0; k < fn->parameter_count; k++) {
    if (fn->parameter_names && fn->parameter_names[k] &&
        strcmp(fn->parameter_names[k], name) == 0) {
      return 1;
    }
  }
  for (size_t i = 0; i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    if (in->op == IR_OP_DECLARE_LOCAL && ir_ug_names(&in->dest, name)) {
      return 1;
    }
  }
  return 0;
}

static int ir_ug_local_dest(const IRFunction *fn, const IRInstruction *in,
                            const char *global) {
  if (!in->dest.name || strcmp(in->dest.name, global) == 0) {
    return 0;
  }
  return in->dest.kind == IR_OPERAND_TEMP ||
         (in->dest.kind == IR_OPERAND_SYMBOL &&
          ir_ug_function_local(fn, in->dest.name));
}

static int ir_ug_collect(const IRFunction *fn, const char *global,
                         IRUgNames *derived) {
  int grew = 1;
  while (grew) {
    grew = 0;
    for (size_t i = 0; i < fn->instruction_count; i++) {
      const IRInstruction *in = &fn->instructions[i];
      if (!in->dest.name || ir_ug_has(derived, in->dest.name) ||
          !ir_ug_derives(in, global, derived) ||
          !ir_ug_local_dest(fn, in, global)) {
        continue;
      }
      if (!ir_ug_add(derived, in->dest.name)) {
        return 0;
      }
      grew = 1;
    }
  }
  return 1;
}

static int ir_ug_value_read(const IRInstruction *in) {
  return in->op == IR_OP_ASSIGN || in->op == IR_OP_CAST ||
         in->op == IR_OP_BINARY || in->op == IR_OP_UNARY ||
         in->op == IR_OP_BRANCH_ZERO || in->op == IR_OP_BRANCH_EQ;
}

static int ir_ug_lhs_read(const IRInstruction *in) {
  return in->op == IR_OP_RETURN || in->op == IR_OP_STORE;
}

static int ir_ug_scalar(const IRModuleSymbol *sym) {
  const MtlcType *t = sym->type;
  return t && t->size > 0 && t->size <= 8 &&
         (t->kind == MTLC_TYPE_POINTER ||
          t->kind == MTLC_TYPE_FUNCTION_POINTER || t->kind == MTLC_TYPE_BOOL ||
          t->kind == MTLC_TYPE_ENUM || t->kind <= MTLC_TYPE_UINT64);
}

static int ir_ug_zero_store(const IRInstruction *in) {
  return in->op == IR_OP_ASSIGN && in->dest.kind == IR_OPERAND_SYMBOL &&
         in->lhs.kind == IR_OPERAND_INT && in->lhs.int_value == 0 &&
         !in->is_float && !in->is_volatile;
}

static int ir_ug_use_escapes(const IRFunction *fn, const IRInstruction *in,
                             const char *global, const IRUgNames *derived,
                             int reads) {
  int named = (ir_ug_names(&in->dest, global) &&
               !(reads && ir_ug_zero_store(in))) ||
              (ir_ug_names(&in->lhs, global) &&
               !(reads && !in->is_float &&
                 (ir_ug_value_read(in) || ir_ug_lhs_read(in)))) ||
              (ir_ug_names(&in->rhs, global) &&
               !(reads && !in->is_float && ir_ug_value_read(in)));
  int uses = ir_ug_operand_derived(derived, &in->lhs) ||
             ir_ug_operand_derived(derived, &in->rhs);
  for (size_t k = 0; k < in->argument_count; k++) {
    if (ir_ug_names(&in->arguments[k], global) ||
        ir_ug_operand_derived(derived, &in->arguments[k])) {
      return 1;
    }
  }
  if (in->op == IR_OP_INLINE_ASM && ir_ug_word_in(in->text, global)) {
    return 1;
  }
  if (in->op == IR_OP_DECLARE_LOCAL) {
    return named;
  }
  if (in->op == IR_OP_ADDRESS_OF) {
    return ir_ug_names(&in->dest, global) ||
           ir_ug_operand_derived(derived, &in->lhs) ||
           (ir_ug_names(&in->lhs, global) &&
            !ir_ug_local_dest(fn, in, global));
  }
  if (in->op == IR_OP_LOAD) {
    return named || ir_ug_operand_derived(derived, &in->rhs) ||
           ir_ug_operand_derived(derived, &in->dest);
  }
  if (in->op == IR_OP_BINARY || in->op == IR_OP_UNARY ||
      in->op == IR_OP_CAST || in->op == IR_OP_ASSIGN) {
    return named || (uses && !ir_ug_local_dest(fn, in, global));
  }
  return named || uses || ir_ug_operand_derived(derived, &in->dest);
}

static int ir_ug_global_unwritten(const IRProgram *program, const char *global,
                                  int reads, int *ok) {
  for (size_t f = 0; f < program->function_count; f++) {
    const IRFunction *fn = program->functions[f];
    IRUgNames derived = {0};
    if (!fn) {
      continue;
    }
    if (ir_ug_function_local(fn, global)) {
      return 0;
    }
    if (!ir_ug_collect(fn, global, &derived)) {
      free(derived.names);
      *ok = 0;
      return 0;
    }
    for (size_t i = 0; i < fn->instruction_count; i++) {
      if (ir_ug_use_escapes(fn, &fn->instructions[i], global, &derived,
                            reads)) {
        free(derived.names);
        return 0;
      }
    }
    free(derived.names);
  }
  return 1;
}

static int ir_ug_pure_def(const IRFunction *fn, const char *global,
                           const IRUgNames *derived, const IRInstruction *in,
                           int depth);

static int ir_ug_pure_address(const IRFunction *fn, const char *global,
                              const IRUgNames *derived, const IROperand *op,
                              int depth) {
  int defs = 0;
  if (depth > 16 || op->kind != IR_OPERAND_TEMP || !op->name) {
    return 0;
  }
  for (size_t i = 0; i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    if (in->op == IR_OP_NOP || !in->dest.name ||
        in->dest.kind != IR_OPERAND_TEMP ||
        strcmp(in->dest.name, op->name) != 0) {
      continue;
    }
    if (!ir_ug_pure_def(fn, global, derived, in, depth)) {
      return 0;
    }
    defs++;
  }
  return defs > 0;
}

static int ir_ug_pure_def(const IRFunction *fn, const char *global,
                           const IRUgNames *derived, const IRInstruction *in,
                           int depth) {
  if (in->op == IR_OP_ADDRESS_OF) {
    return ir_ug_names(&in->lhs, global);
  }
  if (in->op == IR_OP_ASSIGN || in->op == IR_OP_CAST) {
    return ir_ug_pure_address(fn, global, derived, &in->lhs, depth + 1);
  }
  if (in->op == IR_OP_BINARY && in->text && !in->is_float &&
      (strcmp(in->text, "+") == 0 || strcmp(in->text, "-") == 0)) {
    int left = ir_ug_operand_derived(derived, &in->lhs);
    int right = ir_ug_operand_derived(derived, &in->rhs);
    if (left && !right) {
      return ir_ug_pure_address(fn, global, derived, &in->lhs, depth + 1);
    }
    if (right && !left && strcmp(in->text, "+") == 0) {
      return ir_ug_pure_address(fn, global, derived, &in->rhs, depth + 1);
    }
  }
  return 0;
}

static void ir_ug_fold_reads(IRFunction *fn, const char *global,
                             int *changed) {
  for (size_t i = 0; i < fn->instruction_count; i++) {
    IRInstruction *in = &fn->instructions[i];
    if (ir_ug_names(&in->dest, global) && ir_ug_zero_store(in)) {
      ir_operand_destroy(&in->dest);
      ir_operand_destroy(&in->lhs);
      in->dest = (IROperand){0};
      in->lhs = (IROperand){0};
      in->op = IR_OP_NOP;
      *changed = 1;
      continue;
    }
    if (ir_ug_lhs_read(in) && !in->is_float &&
        ir_ug_names(&in->lhs, global)) {
      ir_operand_destroy(&in->lhs);
      in->lhs = ir_operand_int(0);
      *changed = 1;
      continue;
    }
    if (!ir_ug_value_read(in) || in->is_float ||
        ir_ug_names(&in->dest, global)) {
      continue;
    }
    if (ir_ug_names(&in->lhs, global)) {
      ir_operand_destroy(&in->lhs);
      in->lhs = ir_operand_int(0);
      *changed = 1;
    }
    if (ir_ug_names(&in->rhs, global)) {
      ir_operand_destroy(&in->rhs);
      in->rhs = ir_operand_int(0);
      *changed = 1;
    }
  }
}

static int ir_ug_fold_function(IRFunction *fn, const char *global,
                               int reads, int *changed) {
  IRUgNames derived = {0};
  if (reads) {
    ir_ug_fold_reads(fn, global, changed);
  }
  if (!ir_ug_collect(fn, global, &derived)) {
    free(derived.names);
    return 0;
  }
  for (size_t i = 0; derived.count && i < fn->instruction_count; i++) {
    IRInstruction *in = &fn->instructions[i];
    if (in->op != IR_OP_LOAD || in->is_float || in->is_volatile ||
        in->lhs.kind != IR_OPERAND_TEMP || in->rhs.kind != IR_OPERAND_INT ||
        (in->rhs.int_value != 1 && in->rhs.int_value != 2 &&
         in->rhs.int_value != 4 && in->rhs.int_value != 8) ||
        !ir_ug_has(&derived, in->lhs.name) ||
        !ir_ug_pure_address(fn, global, &derived, &in->lhs, 0)) {
      continue;
    }
    ir_operand_destroy(&in->lhs);
    ir_operand_destroy(&in->rhs);
    in->op = IR_OP_ASSIGN;
    in->lhs = ir_operand_int(0);
    in->rhs = (IROperand){0};
    *changed = 1;
  }
  free(derived.names);
  return 1;
}

static const char *ir_ug_bare(const char *name) {
  while (name && strncmp(name, "__import_", 9) == 0) {
    const char *end = strchr(name + 9, '_');
    if (!end) {
      break;
    }
    name = end + 1;
  }
  return name;
}

static int ir_ug_in_asm(const IRProgram *program, const char *name) {
  for (size_t f = 0; f < program->function_count; f++) {
    const IRFunction *fn = program->functions[f];
    for (size_t i = 0; fn && i < fn->instruction_count; i++) {
      if (fn->instructions[i].op == IR_OP_INLINE_ASM &&
          ir_ug_word_in(fn->instructions[i].text, name)) {
        return 1;
      }
    }
  }
  return 0;
}

int ir_unwritten_globals_pass(IRProgram *program, int *changed) {
  for (size_t s = 0; program && s < program->module_symbol_count; s++) {
    const IRModuleSymbol *sym = &program->module_symbols[s];
    int ok = 1;
    int reads;
    if (!ir_ug_symbol_ok(program, sym)) {
      continue;
    }
    reads = ir_ug_scalar(sym);
    if (ir_ug_in_asm(program, ir_ug_bare(sym->name))) {
      continue;
    }
    if (!ir_ug_global_unwritten(program, sym->name, reads, &ok)) {
      if (!ok) {
        return 0;
      }
      continue;
    }
    if (sym->link_name && strcmp(sym->link_name, sym->name) != 0) {
      int bound = 0;
      for (size_t f = 0; !bound && f < program->function_count; f++) {
        const IRFunction *fn = program->functions[f];
        for (size_t i = 0; fn && !bound && i < fn->instruction_count; i++) {
          bound = fn->instructions[i].op == IR_OP_INLINE_ASM &&
                  ir_ug_word_in(fn->instructions[i].text, sym->link_name);
        }
      }
      if (bound) {
        continue;
      }
    }
    for (size_t f = 0; f < program->function_count; f++) {
      if (program->functions[f] &&
          !ir_ug_fold_function(program->functions[f], sym->name, reads,
                               changed)) {
        return 0;
      }
    }
  }
  return 1;
}

static const IRInstruction *ir_ug_sole_def(const IRFunction *fn,
                                           const IROperand *op) {
  const IRInstruction *found = NULL;
  if (op->kind != IR_OPERAND_TEMP || !op->name) {
    return NULL;
  }
  for (size_t i = 0; i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    if (in->op != IR_OP_NOP && in->op != IR_OP_STORE &&
        in->dest.kind == IR_OPERAND_TEMP && in->dest.name &&
        strcmp(in->dest.name, op->name) == 0) {
      if (found) {
        return NULL;
      }
      found = in;
    }
  }
  return found;
}

static IRModuleSymbol *ir_ug_copy_source(IRProgram *program,
                                         const IRFunction *fn,
                                         const IRInstruction *in,
                                         const char *local) {
  const IRInstruction *to;
  const IRInstruction *from;
  if (in->op != IR_OP_STORE || in->is_volatile ||
      in->rhs.kind != IR_OPERAND_INT) {
    return NULL;
  }
  to = ir_ug_sole_def(fn, &in->dest);
  from = ir_ug_sole_def(fn, &in->lhs);
  if (!to || !from || to->op != IR_OP_ADDRESS_OF ||
      from->op != IR_OP_ADDRESS_OF || !ir_ug_names(&to->lhs, local) ||
      from->lhs.kind != IR_OPERAND_SYMBOL || !from->lhs.name ||
      strncmp(from->lhs.name, "ir_agg_const_", 13) != 0) {
    return NULL;
  }
  for (size_t s = 0; s < program->module_symbol_count; s++) {
    IRModuleSymbol *sym = &program->module_symbols[s];
    if (sym->kind == IR_MODSYM_VARIABLE && sym->name &&
        strcmp(sym->name, from->lhs.name) == 0) {
      return sym->init_bytes &&
                     sym->init_bytes_size == (size_t)in->rhs.int_value
                 ? sym
                 : NULL;
    }
  }
  return NULL;
}

static size_t ir_ug_references(const IRProgram *program, const char *name) {
  size_t count = 0;
  for (size_t f = 0; f < program->function_count; f++) {
    const IRFunction *fn = program->functions[f];
    for (size_t i = 0; fn && i < fn->instruction_count; i++) {
      const IRInstruction *in = &fn->instructions[i];
      count += (size_t)ir_ug_names(&in->dest, name) +
               (size_t)ir_ug_names(&in->lhs, name) +
               (size_t)ir_ug_names(&in->rhs, name);
      for (size_t k = 0; k < in->argument_count; k++) {
        count += (size_t)ir_ug_names(&in->arguments[k], name);
      }
      if (in->op == IR_OP_INLINE_ASM && ir_ug_word_in(in->text, name)) {
        count += 2;
      }
    }
  }
  for (size_t s = 0; s < program->module_symbol_count; s++) {
    const IRModuleSymbol *other = &program->module_symbols[s];
    if (other->init_symbol_ref && strcmp(other->init_symbol_ref, name) == 0) {
      count += 2;
    }
    for (size_t r = 0; r < other->init_reloc_count; r++) {
      if (other->init_relocs[r].symbol &&
          strcmp(other->init_relocs[r].symbol, name) == 0) {
        count += 2;
      }
    }
  }
  return count;
}

static int ir_ug_entry_reentered(const IRFunction *fn) {
  const IRInstruction *first = &fn->instructions[0];
  if (first->op != IR_OP_LABEL) {
    return 0;
  }
  for (size_t i = 1; i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    if ((in->op != IR_OP_LABEL && in->text && first->text &&
         strcmp(in->text, first->text) == 0) ||
        (in->dest.kind == IR_OPERAND_LABEL && in->dest.name && first->text &&
         strcmp(in->dest.name, first->text) == 0) ||
        (in->lhs.kind == IR_OPERAND_LABEL && in->lhs.name && first->text &&
         strcmp(in->lhs.name, first->text) == 0) ||
        (in->rhs.kind == IR_OPERAND_LABEL && in->rhs.name && first->text &&
         strcmp(in->rhs.name, first->text) == 0)) {
      return 1;
    }
  }
  return 0;
}

static int ir_ug_is_parameter(const IRFunction *fn, const char *name) {
  for (size_t k = 0; k < fn->parameter_count; k++) {
    if (fn->parameter_names && fn->parameter_names[k] &&
        strcmp(fn->parameter_names[k], name) == 0) {
      return 1;
    }
  }
  return 0;
}

static int ir_ug_local_table(IRProgram *program, IRFunction *fn, size_t decl,
                             int *changed) {
  const char *local = fn->instructions[decl].dest.name;
  IRModuleSymbol *source = NULL;
  size_t copy = 0;
  int ok = 1;
  IRUgNames derived = {0};
  if (!local || ir_ug_is_parameter(fn, local)) {
    return 1;
  }
  for (size_t i = 0; i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    if (in->op == IR_OP_LABEL && i > 0) {
      return 1;
    }
    if (in->op == IR_OP_JUMP || in->op == IR_OP_BRANCH_ZERO ||
        in->op == IR_OP_BRANCH_EQ || in->op == IR_OP_RETURN) {
      return 1;
    }
    source = ir_ug_copy_source(program, fn, in, local);
    if (source) {
      copy = i;
      break;
    }
  }
  if (!source || ir_ug_entry_reentered(fn) ||
      ir_ug_references(program, source->name) != 1) {
    return 1;
  }
  if (!ir_ug_collect(fn, local, &derived)) {
    free(derived.names);
    return 0;
  }
  for (size_t i = 0; ok && i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    if (i == copy) {
      continue;
    }
    if (in->op == IR_OP_DECLARE_LOCAL && ir_ug_names(&in->dest, local)) {
      ok = i == decl;
      continue;
    }
    ok = !ir_ug_use_escapes(fn, in, local, &derived, 0);
  }
  free(derived.names);
  if (!ok) {
    return 1;
  }
  for (size_t i = 0; i < fn->instruction_count; i++) {
    IRInstruction *in = &fn->instructions[i];
    if (in->op == IR_OP_ADDRESS_OF && ir_ug_names(&in->lhs, local)) {
      IROperand named = ir_operand_symbol(source->name);
      if (!named.name) {
        return 0;
      }
      ir_operand_destroy(&in->lhs);
      in->lhs = named;
    }
  }
  ir_instruction_destroy_storage(&fn->instructions[copy]);
  memset(&fn->instructions[copy], 0, sizeof(fn->instructions[copy]));
  fn->instructions[copy].op = IR_OP_NOP;
  source->is_immutable = 1;
  *changed = 1;
  return 1;
}

int ir_constant_local_tables_pass(IRProgram *program, int *changed) {
  for (size_t f = 0; program && f < program->function_count; f++) {
    IRFunction *fn = program->functions[f];
    if (!fn || fn->instruction_count == 0 || fn->is_naked) {
      continue;
    }
    for (size_t i = 0; i < fn->instruction_count; i++) {
      if (fn->instructions[i].op == IR_OP_DECLARE_LOCAL &&
          fn->instructions[i].dest.kind == IR_OPERAND_SYMBOL &&
          !ir_ug_local_table(program, fn, i, changed)) {
        return 0;
      }
    }
  }
  return 1;
}
