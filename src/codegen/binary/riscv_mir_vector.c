#include "codegen/binary/riscv_ir_internal.h"
#include "codegen/binary/riscv_vector.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  const unsigned char *uses;
  int found;
} RvVectorMark;

static int rv_vector_register(const char *word) {
  const char *p = word + 1;
  int value = 0;
  if (word[0] != 'v' || !isdigit((unsigned char)*p) || (p[0] == '0' && p[1])) {
    return 0;
  }
  while (isdigit((unsigned char)*p) && value < 32) {
    value = value * 10 + (*p++ - '0');
  }
  return *p == '\0' && value < 32;
}

static int rv_vector_word(const char *t, size_t n) {
  static const char *const csrs[] = {"vl",   "vtype", "vlenb", "vstart",
                                     "vxrm", "vxsat", "vcsr"};
  char word[48];
  size_t i;
  if (n == 0 || n >= sizeof(word) || tolower((unsigned char)t[0]) != 'v') {
    return 0;
  }
  for (i = 0; i < n; i++) {
    word[i] = (char)tolower((unsigned char)t[i]);
  }
  word[n] = '\0';
  for (i = 0; i < sizeof(csrs) / sizeof(csrs[0]); i++) {
    if (strcmp(word, csrs[i]) == 0) {
      return 1;
    }
  }
  return riscv_vector_known(word) || rv_vector_register(word);
}

static int rv_vector_asm_text(const char *s) {
  int depth = 0;
  while (s && *s) {
    size_t n = 0;
    if (*s == '{' || *s == '}') {
      depth += *s == '{' ? 1 : -1;
      s++;
      continue;
    }
    if (!isalpha((unsigned char)*s) && *s != '_') {
      s++;
      continue;
    }
    while (isalnum((unsigned char)s[n]) || s[n] == '_' || s[n] == '.') {
      n++;
    }
    if (depth == 0 && rv_vector_word(s, n)) {
      return 1;
    }
    s += n;
  }
  return 0;
}

static void rv_vector_asm_name(RvProgram *p, void *work, const char *name) {
  RvVectorMark *mark = (RvVectorMark *)work;
  RvFnInfo *callee = rv_find_fn(p, name);
  if (callee && mark->uses[callee - p->fns]) {
    mark->found = 1;
  }
}

static const unsigned char *rv_vector_stops;

static long rv_vector_label(const IRFunction *fn, const char *name) {
  size_t i;
  for (i = 0; name && i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    if (in->op == IR_OP_LABEL && in->text && strcmp(in->text, name) == 0) {
      return (long)i;
    }
  }
  return -1;
}

static int rv_vector_returns(const IRFunction *fn) {
  size_t n = fn->instruction_count;
  unsigned char *seen = calloc(n + 1, 1);
  size_t *stack = malloc((n + 1) * sizeof(size_t));
  size_t top = 0;
  int returns = 0;
  if (!seen || !stack) {
    free(seen);
    free(stack);
    return 1;
  }
  stack[top++] = 0;
  while (top > 0 && !returns) {
    size_t i = stack[--top];
    while (!returns) {
      const IRInstruction *in;
      long target;
      if (i >= n) {
        returns = 1;
        break;
      }
      if (seen[i]) {
        break;
      }
      seen[i] = 1;
      in = &fn->instructions[i];
      if (in->op == IR_OP_RETURN || in->op == IR_OP_INLINE_ASM ||
          in->op == IR_OP_CALL_INDIRECT) {
        returns = 1;
        break;
      }
      if (in->op != IR_OP_JUMP && in->op != IR_OP_BRANCH_ZERO &&
          in->op != IR_OP_BRANCH_EQ) {
        i++;
        continue;
      }
      target = rv_vector_label(fn, in->text);
      if (target < 0) {
        returns = 1;
        break;
      }
      if (in->op == IR_OP_JUMP) {
        i = (size_t)target;
        continue;
      }
      if (top <= n) {
        stack[top++] = (size_t)target;
      }
      i++;
    }
  }
  free(seen);
  free(stack);
  return returns;
}

static int rv_vector_inst(RvProgram *p, const IRInstruction *in,
                          const unsigned char *uses) {
  RvFnInfo *callee;
  RvVectorMark mark;
  switch (in->op) {
  case IR_OP_CALL:
    if (rv_hard_float(in) || rv_is_builtin_call(p, in)) {
      return 0;
    }
    callee = rv_find_fn(p, in->text);
    if (!callee) {
      return 1;
    }
    return uses[callee - p->fns] &&
           !(rv_vector_stops && rv_vector_stops[callee - p->fns]);
  case IR_OP_CALL_INDIRECT:
    return 1;
  case IR_OP_INLINE_ASM:
    if (rv_vector_asm_text(in->text)) {
      return 1;
    }
    mark.uses = uses;
    mark.found = 0;
    (void)rv_mark_asm_names(p, in->text, rv_vector_asm_name, &mark);
    return mark.found;
  default:
    return 0;
  }
}

static int rv_vector_function(RvProgram *p, const IRFunction *fn,
                              const unsigned char *uses) {
  size_t i;
  for (i = 0; i < fn->instruction_count; i++) {
    if (rv_vector_inst(p, &fn->instructions[i], uses)) {
      return 1;
    }
  }
  return 0;
}

static void rv_vector_reach(RvProgram *p, unsigned char *uses) {
  int changed = 1;
  size_t i;
  while (changed) {
    changed = 0;
    for (i = 0; i < p->fn_count; i++) {
      if (p->fns[i].reachable && !uses[i] &&
          rv_vector_function(p, p->fns[i].fn, uses)) {
        uses[i] = 1;
        changed = 1;
      }
    }
  }
}

static int rv_vector_has_handler(const RvProgram *p) {
  size_t i;
  for (i = 0; i < p->fn_count; i++) {
    if (p->fns[i].reachable && p->fns[i].fn->is_interrupt) {
      return 1;
    }
  }
  return 0;
}

int rv_vector_handlers_check(RvProgram *p) {
  unsigned char *uses;
  unsigned char *stops;
  size_t i;
  if (!(riscv_emit_extensions(p->e) & RISCV_EXT_ZVE32X) ||
      !rv_vector_has_handler(p)) {
    return 1;
  }
  uses = calloc(p->fn_count + 1, 1);
  if (!uses) {
    riscv_fail(p->e, "out of memory checking interrupt handlers");
    return 0;
  }
  stops = calloc(p->fn_count + 1, 1);
  if (!stops) {
    free(uses);
    riscv_fail(p->e, "out of memory checking interrupt handlers");
    return 0;
  }
  for (i = 0; i < p->fn_count; i++) {
    stops[i] = p->fns[i].reachable && !p->fns[i].fn->is_interrupt &&
               !rv_vector_returns(p->fns[i].fn);
  }
  rv_vector_stops = stops;
  rv_vector_reach(p, uses);
  rv_vector_stops = NULL;
  free(stops);
  for (i = 0; i < p->fn_count; i++) {
    p->fns[i].vsave =
        p->fns[i].reachable && p->fns[i].fn->is_interrupt && uses[i];
  }
  free(uses);
  return 1;
}
