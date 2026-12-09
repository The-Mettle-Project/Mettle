#include "ir_optimize_internal.h"


#define IR_NULL_REPEAT_SLOTS 16

typedef struct {
  const char *names[IR_NULL_REPEAT_SLOTS];
  size_t count;
} IRNullChecked;

typedef struct {
  const char **names;
  size_t count;
} IRLabelUses;

static int ir_null_checked_has(const IRNullChecked *set, const char *name) {
  for (size_t i = 0; i < set->count; i++) {
    if (strcmp(set->names[i], name) == 0) {
      return 1;
    }
  }
  return 0;
}

static void ir_null_checked_drop(IRNullChecked *set, const char *name) {
  for (size_t i = 0; i < set->count; i++) {
    if (strcmp(set->names[i], name) == 0) {
      set->count--;
      set->names[i] = set->names[set->count];
      return;
    }
  }
}

static int ir_label_uses_order(const void *a, const void *b) {
  return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static int ir_label_uses_build(const IRFunction *function, IRLabelUses *uses) {
  size_t most = 0;
  for (size_t i = 0; i < function->instruction_count; i++) {
    most += 1 + function->instructions[i].argument_count;
  }
  uses->count = 0;
  uses->names = malloc((most ? most : 1) * sizeof(*uses->names));
  if (!uses->names) {
    return 0;
  }
  for (size_t i = 0; i < function->instruction_count; i++) {
    const IRInstruction *insn = &function->instructions[i];
    if ((insn->op == IR_OP_JUMP || insn->op == IR_OP_BRANCH_ZERO ||
         insn->op == IR_OP_BRANCH_EQ) &&
        insn->text) {
      uses->names[uses->count++] = insn->text;
    }
    for (size_t j = 0; insn->arguments && j < insn->argument_count; j++) {
      const IROperand *operand = &insn->arguments[j];
      if (operand->kind == IR_OPERAND_LABEL && operand->name) {
        uses->names[uses->count++] = operand->name;
      }
    }
  }
  qsort(uses->names, uses->count, sizeof(*uses->names), ir_label_uses_order);
  return 1;
}

static size_t ir_label_uses_of(const IRLabelUses *uses, const char *label) {
  size_t low = 0;
  size_t high = uses->count;
  while (low < high) {
    size_t mid = low + (high - low) / 2;
    if (strcmp(uses->names[mid], label) < 0) {
      low = mid + 1;
    } else {
      high = mid;
    }
  }
  size_t end = low;
  while (end < uses->count && strcmp(uses->names[end], label) == 0) {
    end++;
  }
  return end - low;
}

static int ir_null_repeat_alone(const IRFunction *function,
                                const IRLabelUses *uses, size_t start,
                                size_t end) {
  return ir_label_uses_of(uses, function->instructions[start].text) == 1 &&
         ir_label_uses_of(uses, function->instructions[end].text) == 1;
}

static void ir_null_repeat_step(const IRInstruction *insn,
                                IRNullChecked *set) {
  if (insn->op == IR_OP_LABEL || insn->op == IR_OP_INLINE_ASM ||
      insn->op == IR_OP_ASM_RESULT) {
    set->count = 0;
    return;
  }
  if (insn->dest.kind == IR_OPERAND_SYMBOL && insn->dest.name) {
    ir_null_checked_drop(set, insn->dest.name);
  }
}

static int ir_null_repeat_seen(const IRFunction *function,
                               const IRLabelUses *uses, size_t start,
                               size_t end, const char *name,
                               IRNullChecked *set) {
  int alone = ir_null_repeat_alone(function, uses, start, end);
  if (alone && ir_null_checked_has(set, name)) {
    return 1;
  }
  if (!alone) {
    set->count = 0;
  } else if (set->count < IR_NULL_REPEAT_SLOTS &&
             !ir_symbol_address_taken(function, name)) {
    set->names[set->count++] = name;
  }
  return 0;
}

int ir_null_check_repeat_pass(IRFunction *function, int *changed) {
  if (!function) {
    return 0;
  }
  IRLabelUses uses;
  size_t *starts = malloc((function->instruction_count + 1) * sizeof(*starts));
  if (!starts || !ir_label_uses_build(function, &uses)) {
    free(starts);
    return 0;
  }
  size_t found = 0;
  IRNullChecked set = {{0}, 0};
  for (size_t i = 0; i < function->instruction_count; i++) {
    size_t end = 0;
    const char *name = NULL;
    if (!ir_match_null_trap_diamond(function, i, &end, &name)) {
      ir_null_repeat_step(&function->instructions[i], &set);
      continue;
    }
    if (ir_null_repeat_seen(function, &uses, i, end, name, &set)) {
      starts[found++] = i;
    }
    i = end;
  }
  free(uses.names);
  for (size_t f = 0; f < found; f++) {
    size_t end = 0;
    const char *name = NULL;
    ir_match_null_trap_diamond(function, starts[f], &end, &name);
    for (size_t k = starts[f]; k <= end; k++) {
      ir_instruction_make_nop(&function->instructions[k]);
    }
  }
  if (found > 0 && changed) {
    *changed = 1;
  }
  free(starts);
  return 1;
}
