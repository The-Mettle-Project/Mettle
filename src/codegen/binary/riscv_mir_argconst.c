#include "codegen/binary/riscv_mir_prog.h"

#include <stdlib.h>
#include <string.h>

#define RM_ARGCONST_LIMIT 8192
#define RM_ARGCONST_DECLARES 8

typedef struct {
  const char *name;
  size_t at;
} RmLabelAt;

static int rm_label_order(const void *a, const void *b) {
  return strcmp(((const RmLabelAt *)a)->name, ((const RmLabelAt *)b)->name);
}

static int rm_same_symbol(const IROperand *op, const char *name) {
  return op->kind == IR_OPERAND_SYMBOL && op->name &&
         strcmp(op->name, name) == 0;
}

static int rm_single_writer(const IRFunction *fn, const char *name,
                            size_t *def, size_t *declares, size_t *ndeclares) {
  int declared = 0;
  int writers = 0;
  size_t i;
  for (i = 0; i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    if (in->op == IR_OP_INLINE_ASM || in->op == IR_OP_ASM_RESULT ||
        (in->op == IR_OP_ADDRESS_OF && rm_same_symbol(&in->lhs, name))) {
      return 0;
    }
    if (!rm_same_symbol(&in->dest, name)) {
      continue;
    }
    if (in->op == IR_OP_DECLARE_LOCAL) {
      if (*ndeclares == RM_ARGCONST_DECLARES) {
        return 0;
      }
      declares[(*ndeclares)++] = i;
      declared = 1;
      continue;
    }
    writers++;
    *def = i;
  }
  return declared && writers == 1;
}

static long rm_label_find(const RmLabelAt *labels, size_t count,
                          const char *name) {
  RmLabelAt key;
  const RmLabelAt *hit;
  key.name = name;
  key.at = 0;
  hit = bsearch(&key, labels, count, sizeof(*labels), rm_label_order);
  return hit ? (long)hit->at : -1;
}

static int rm_reaches_around(const IRFunction *fn, size_t def, size_t from,
                             size_t to) {
  size_t n = fn->instruction_count;
  RmLabelAt *labels = malloc((n + 1) * sizeof(*labels));
  unsigned char *seen = calloc(n + 1, 1);
  size_t *stack = malloc((n + 1) * sizeof(*stack));
  size_t nlabels = 0;
  size_t top = 0;
  size_t i;
  int reached = 1;
  if (!labels || !seen || !stack) {
    goto done;
  }
  for (i = 0; i < n; i++) {
    if (fn->instructions[i].op == IR_OP_LABEL && fn->instructions[i].text) {
      labels[nlabels].name = fn->instructions[i].text;
      labels[nlabels++].at = i;
    }
  }
  qsort(labels, nlabels, sizeof(*labels), rm_label_order);
  reached = 0;
  seen[def] = 1;
  if (from != def) {
    seen[from] = 1;
    stack[top++] = from;
  }
  while (top > 0 && !reached) {
    const IRInstruction *in;
    long target = -1;
    i = stack[--top];
    in = &fn->instructions[i];
    reached = i == to;
    if (in->op != IR_OP_LABEL && in->text) {
      target = rm_label_find(labels, nlabels, in->text);
    }
    if (target >= 0 && !seen[target]) {
      seen[target] = 1;
      stack[top++] = (size_t)target;
    }
    if (in->op != IR_OP_JUMP && in->op != IR_OP_RETURN && i + 1 < n &&
        !seen[i + 1]) {
      seen[i + 1] = 1;
      stack[top++] = i + 1;
    }
  }
done:
  free(labels);
  free(seen);
  free(stack);
  return reached;
}

int rm_ir_arg_constant(const IRFunction *fn, size_t at, const IROperand *arg,
                       int64_t *value) {
  const IRInstruction *def;
  size_t declares[RM_ARGCONST_DECLARES];
  size_t ndeclares = 0;
  size_t d = 0;
  size_t k;
  if (arg->kind == IR_OPERAND_INT) {
    *value = arg->int_value;
    return 1;
  }
  if (arg->kind != IR_OPERAND_SYMBOL || !arg->name ||
      fn->instruction_count > RM_ARGCONST_LIMIT ||
      !rm_single_writer(fn, arg->name, &d, declares, &ndeclares)) {
    return 0;
  }
  def = &fn->instructions[d];
  if (def->op != IR_OP_ASSIGN || def->lhs.kind != IR_OPERAND_INT ||
      d >= at || rm_reaches_around(fn, d, 0, at)) {
    return 0;
  }
  for (k = 0; k < ndeclares; k++) {
    if (rm_reaches_around(fn, d, declares[k], at)) {
      return 0;
    }
  }
  *value = def->lhs.int_value;
  return 1;
}
