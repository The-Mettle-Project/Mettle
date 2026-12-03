#include "ir_effects.h"

#include <stdlib.h>
#include <string.h>

int ir_function_symbol_is_parameter(const IRFunction *function,
                                    const char *name);
int ir_instruction_writes_symbol(const IRInstruction *instruction);
const char *ir_function_local_declared_type(const IRFunction *function,
                                            const char *name);

#define CX_MAX_ROOTS 64
#define CX_NONE ((size_t)-1)

typedef enum { CX_MAIN = 0, CX_IRQ, CX_CORE } CxKind;

typedef enum {
  CX_OPEN = 0,
  CX_ATOMIC,
  CX_MASKED,
  CX_LOCKED
} CxGuard;

typedef struct {
  const char *object;
  size_t fn;
  int write;
  CxGuard guard;
} CxAccess;

typedef struct {
  CxKind kind;
  size_t fn;
  unsigned char *reach;
} CxRoot;

typedef struct {
  const char *name;
  size_t fn;
} CxName;

typedef struct {
  const IRProgram *prog;
  size_t fn_count;
  CxName *names;
  unsigned char *taken;
  unsigned char *enables;
  unsigned char *entry_masked;
  CxRoot roots[CX_MAX_ROOTS];
  size_t root_count;
  CxAccess *acc;
  size_t acc_count;
  size_t acc_cap;
  char **owned;
  size_t owned_count;
  size_t owned_cap;
  int failed;
} Cx;

static int cx_name_cmp(const void *a, const void *b) {
  return strcmp(((const CxName *)a)->name, ((const CxName *)b)->name);
}

static size_t cx_find(const Cx *c, const char *name) {
  size_t lo = 0;
  size_t hi = c->fn_count;
  while (name && lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    int cmp = strcmp(c->names[mid].name, name);
    if (cmp == 0) {
      return c->names[mid].fn;
    }
    if (cmp < 0) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  return CX_NONE;
}

static const IRFunction *cx_fn(const Cx *c, size_t i) {
  return c->prog->functions[i];
}

static int cx_is_global(const Cx *c, const IRFunction *fn, const char *name) {
  const IRModuleSymbol *s;
  if (!name || ir_function_symbol_is_parameter(fn, name) ||
      ir_function_local_declared_type(fn, name)) {
    return 0;
  }
  s = ir_program_lookup_symbol(c->prog, name);
  return s && s->kind == IR_MODSYM_VARIABLE;
}

static const IRInstruction *cx_def(const IRFunction *fn, size_t at,
                                   const char *temp) {
  size_t i;
  for (i = at; i-- > 0;) {
    const IRInstruction *in = &fn->instructions[i];
    if (ir_operand_is_temp(&in->dest) && in->dest.name &&
        strcmp(in->dest.name, temp) == 0) {
      return in;
    }
  }
  return NULL;
}

static const char *cx_base(const Cx *c, const IRFunction *fn, size_t at,
                           IROperand address) {
  int guard = 0;
  while (guard++ < 16) {
    const IRInstruction *def;
    if (address.kind == IR_OPERAND_SYMBOL) {
      return cx_is_global(c, fn, address.name) ? address.name : NULL;
    }
    if (address.kind != IR_OPERAND_TEMP || !address.name) {
      return NULL;
    }
    def = cx_def(fn, at, address.name);
    if (!def || (def->op != IR_OP_BINARY && def->op != IR_OP_ASSIGN &&
                 def->op != IR_OP_CAST && def->op != IR_OP_ADDRESS_OF)) {
      return NULL;
    }
    address = def->lhs;
  }
  return NULL;
}

static const char *cx_object(Cx *c, const char *base) {
  const IRModuleSymbol *s = ir_program_lookup_symbol(c->prog, base);
  char *star;
  char **grown;
  if (!s || !s->type || s->type->kind != MTLC_TYPE_POINTER) {
    return base;
  }
  if (c->owned_count == c->owned_cap) {
    size_t cap = c->owned_cap ? c->owned_cap * 2 : 32;
    grown = realloc(c->owned, cap * sizeof(*grown));
    if (!grown) {
      c->failed = 1;
      return base;
    }
    c->owned = grown;
    c->owned_cap = cap;
  }
  star = malloc(strlen(base) + 2);
  if (!star) {
    c->failed = 1;
    return base;
  }
  star[0] = '*';
  strcpy(star + 1, base);
  c->owned[c->owned_count++] = star;
  return star;
}

static void cx_note(Cx *c, const char *base, size_t fn, int write,
                    CxGuard guard) {
  CxAccess *grown;
  if (!base) {
    return;
  }
  if (c->acc_count == c->acc_cap) {
    size_t cap = c->acc_cap ? c->acc_cap * 2 : 256;
    grown = realloc(c->acc, cap * sizeof(*grown));
    if (!grown) {
      c->failed = 1;
      return;
    }
    c->acc = grown;
    c->acc_cap = cap;
  }
  c->acc[c->acc_count].object = cx_object(c, base);
  c->acc[c->acc_count].fn = fn;
  c->acc[c->acc_count].write = write;
  c->acc[c->acc_count].guard = guard;
  c->acc_count++;
}

static const char *cx_link(const Cx *c, const char *name) {
  const IRModuleSymbol *s = ir_program_lookup_symbol(c->prog, name);
  return s && s->link_name ? s->link_name : name;
}

static int cx_has(const char *name, const char *part) {
  return name && strstr(name, part) != NULL;
}

static int cx_atomic(const Cx *c, const char *name) {
  return name && strncmp(cx_link(c, name), "mettle_atomic_", 14) == 0;
}

typedef struct {
  int masked;
  int locked;
} CxState;

static CxGuard cx_guard(const CxState *s) {
  if (s->locked > 0) {
    return CX_LOCKED;
  }
  return s->masked ? CX_MASKED : CX_OPEN;
}

static int cx_enabling(const char *name) {
  return cx_has(name, "mettle_irq_restore") ||
         cx_has(name, "mettle_irq_enable");
}

static void cx_mask_after(const Cx *c, const char *name, int *masked) {
  size_t callee = cx_find(c, name);
  if (cx_has(name, "mettle_irq_disable")) {
    *masked = 1;
  } else if (cx_enabling(name) || (callee != CX_NONE && c->enables[callee])) {
    *masked = 0;
  }
}

static int cx_enables_pass(Cx *c) {
  size_t i;
  size_t j;
  int changed = 0;
  for (i = 0; i < c->fn_count; i++) {
    const IRFunction *f = cx_fn(c, i);
    for (j = 0; f && !c->enables[i] && j < f->instruction_count; j++) {
      const IRInstruction *in = &f->instructions[j];
      size_t callee = in->op == IR_OP_CALL ? cx_find(c, in->text) : CX_NONE;
      if (in->op == IR_OP_CALL && (cx_enabling(in->text) ||
                                   (callee != CX_NONE && c->enables[callee]))) {
        c->enables[i] = 1;
        changed = 1;
      }
    }
  }
  return changed;
}

static int cx_entry_pass(Cx *c) {
  size_t i;
  size_t j;
  int changed = 0;
  for (i = 0; i < c->fn_count; i++) {
    const IRFunction *f = cx_fn(c, i);
    int masked = c->entry_masked[i];
    for (j = 0; f && j < f->instruction_count; j++) {
      const IRInstruction *in = &f->instructions[j];
      size_t callee;
      if (in->op != IR_OP_CALL) {
        continue;
      }
      callee = cx_find(c, in->text);
      if (callee != CX_NONE && c->entry_masked[callee] && !masked) {
        c->entry_masked[callee] = 0;
        changed = 1;
      }
      cx_mask_after(c, in->text, &masked);
    }
  }
  return changed;
}

static void cx_masking(Cx *c) {
  size_t i;
  for (i = 0; i < c->fn_count; i++) {
    c->entry_masked[i] = !c->taken[i];
  }
  while (cx_enables_pass(c)) {
  }
  while (cx_entry_pass(c)) {
  }
}

static void cx_call(Cx *c, size_t fn, size_t at, CxState *s) {
  const IRFunction *f = cx_fn(c, fn);
  const IRInstruction *in = &f->instructions[at];
  const char *name = in->text;
  size_t k;
  if (cx_atomic(c, name)) {
    for (k = 0; k < in->argument_count; k++) {
      cx_note(c, cx_base(c, f, at, in->arguments[k]), fn, 1, CX_ATOMIC);
    }
    return;
  }
  cx_mask_after(c, name, &s->masked);
  if (cx_has(name, "_unlock")) {
    s->locked--;
  } else if (cx_has(name, "_lock") || cx_has(name, "rwlock_read") ||
             cx_has(name, "rwlock_write")) {
    s->locked++;
  }
}

static void cx_reads(Cx *c, size_t fn, const IRInstruction *in, CxGuard g) {
  const IRFunction *f = cx_fn(c, fn);
  size_t k;
  if (in->op == IR_OP_ADDRESS_OF || in->op == IR_OP_CALL) {
    return;
  }
  if (in->lhs.kind == IR_OPERAND_SYMBOL && cx_is_global(c, f, in->lhs.name)) {
    cx_note(c, in->lhs.name, fn, 0, g);
  }
  if (in->rhs.kind == IR_OPERAND_SYMBOL && cx_is_global(c, f, in->rhs.name)) {
    cx_note(c, in->rhs.name, fn, 0, g);
  }
  for (k = 0; k < in->argument_count; k++) {
    if (in->arguments[k].kind == IR_OPERAND_SYMBOL &&
        cx_is_global(c, f, in->arguments[k].name)) {
      cx_note(c, in->arguments[k].name, fn, 0, g);
    }
  }
}

static void cx_scan(Cx *c, size_t fn) {
  const IRFunction *f = cx_fn(c, fn);
  CxState s;
  size_t i;
  memset(&s, 0, sizeof(s));
  s.masked = c->entry_masked[fn];
  for (i = 0; i < f->instruction_count; i++) {
    const IRInstruction *in = &f->instructions[i];
    CxGuard g = cx_guard(&s);
    if (in->op == IR_OP_CALL) {
      cx_call(c, fn, i, &s);
      continue;
    }
    if (in->op == IR_OP_STORE) {
      cx_note(c, cx_base(c, f, i, in->dest), fn, 1, g);
    } else if (in->op == IR_OP_LOAD) {
      cx_note(c, cx_base(c, f, i, in->lhs), fn, 0, g);
    } else if (ir_instruction_writes_symbol(in) && in->dest.name &&
               cx_is_global(c, f, in->dest.name)) {
      cx_note(c, in->dest.name, fn, 1, g);
    }
    cx_reads(c, fn, in, g);
  }
}

static void cx_mark_taken(Cx *c, const IROperand *op) {
  size_t fn;
  if (op->kind != IR_OPERAND_SYMBOL) {
    return;
  }
  fn = cx_find(c, op->name);
  if (fn != CX_NONE) {
    c->taken[fn] = 1;
  }
}

static void cx_find_taken(Cx *c) {
  size_t i;
  size_t j;
  size_t k;
  for (i = 0; i < c->fn_count; i++) {
    const IRFunction *f = cx_fn(c, i);
    for (j = 0; f && j < f->instruction_count; j++) {
      const IRInstruction *in = &f->instructions[j];
      cx_mark_taken(c, &in->lhs);
      cx_mark_taken(c, &in->rhs);
      for (k = 0; k < in->argument_count; k++) {
        cx_mark_taken(c, &in->arguments[k]);
      }
    }
  }
}

static void cx_push(const Cx *c, size_t fn, unsigned char *reach,
                    size_t *queue, size_t *tail) {
  if (fn != CX_NONE && !reach[fn] && !cx_fn(c, fn)->is_interrupt) {
    reach[fn] = 1;
    queue[(*tail)++] = fn;
  }
}

static void cx_reach(Cx *c, CxRoot *r) {
  size_t *queue = calloc(c->fn_count + 1, sizeof(*queue));
  size_t head = 0;
  size_t tail = 0;
  size_t i;
  r->reach = calloc(c->fn_count + 1, 1);
  if (!queue || !r->reach) {
    free(queue);
    c->failed = 1;
    return;
  }
  r->reach[r->fn] = 1;
  queue[tail++] = r->fn;
  while (head < tail) {
    const IRFunction *f = cx_fn(c, queue[head++]);
    int indirect = 0;
    for (i = 0; i < f->instruction_count; i++) {
      const IRInstruction *in = &f->instructions[i];
      if (in->op == IR_OP_CALL) {
        cx_push(c, cx_find(c, in->text), r->reach, queue, &tail);
      }
      indirect |= in->op == IR_OP_CALL_INDIRECT;
    }
    for (i = 0; indirect && i < c->fn_count; i++) {
      if (c->taken[i]) {
        cx_push(c, i, r->reach, queue, &tail);
      }
    }
  }
  free(queue);
}

static void cx_add_root(Cx *c, CxKind kind, size_t fn) {
  size_t i;
  if (fn == CX_NONE || c->root_count == CX_MAX_ROOTS) {
    return;
  }
  for (i = 0; i < c->root_count; i++) {
    if (c->roots[i].fn == fn) {
      return;
    }
  }
  c->roots[c->root_count].kind = kind;
  c->roots[c->root_count].fn = fn;
  c->root_count++;
}

static size_t cx_entry_arg(const Cx *c, const IRFunction *f, size_t at) {
  const IRInstruction *in = &f->instructions[at];
  IROperand op;
  const IRInstruction *def;
  if (in->argument_count < 2) {
    return CX_NONE;
  }
  op = in->arguments[1];
  if (op.kind == IR_OPERAND_TEMP && op.name) {
    def = cx_def(f, at, op.name);
    if (def && (def->op == IR_OP_ADDRESS_OF || def->op == IR_OP_ASSIGN ||
                def->op == IR_OP_CAST)) {
      op = def->lhs;
    }
  }
  return op.kind == IR_OPERAND_SYMBOL ? cx_find(c, op.name) : CX_NONE;
}

static void cx_find_roots(Cx *c) {
  size_t i;
  size_t j;
  cx_add_root(c, CX_MAIN, cx_find(c, "main"));
  for (i = 0; i < c->fn_count; i++) {
    const IRFunction *f = cx_fn(c, i);
    if (!f) {
      continue;
    }
    if (f->is_interrupt) {
      cx_add_root(c, CX_IRQ, i);
    }
    for (j = 0; j < f->instruction_count; j++) {
      const IRInstruction *in = &f->instructions[j];
      if (in->op == IR_OP_CALL && in->text &&
          strcmp(in->text, "mettle_board_hart_start") == 0) {
        cx_add_root(c, CX_CORE, cx_entry_arg(c, f, j));
      }
    }
  }
}

static const char *cx_kind_name(CxKind k) {
  switch (k) {
  case CX_IRQ:
    return "Irq(1)";
  case CX_CORE:
    return "Core(n)";
  default:
    return "Core(0)";
  }
}

static int cx_protected(CxKind ka, const CxAccess *a, CxKind kb,
                        const CxAccess *b) {
  if (ka == CX_CORE || kb == CX_CORE) {
    return (a->guard == CX_ATOMIC || a->guard == CX_LOCKED) &&
           (b->guard == CX_ATOMIC || b->guard == CX_LOCKED);
  }
  if (ka == CX_MAIN && kb == CX_IRQ) {
    return a->guard != CX_OPEN;
  }
  if (kb == CX_MAIN && ka == CX_IRQ) {
    return b->guard != CX_OPEN;
  }
  return 1;
}

static int cx_pair_applies(const CxRoot *a, const CxRoot *b) {
  if (a == b) {
    return a->kind == CX_CORE;
  }
  return !(a->kind == CX_IRQ && b->kind == CX_IRQ) &&
         !(a->kind == CX_MAIN && b->kind == CX_MAIN);
}

static const char *cx_guard_name(CxGuard g) {
  switch (g) {
  case CX_ATOMIC:
    return "atomic";
  case CX_MASKED:
    return "interrupts off";
  case CX_LOCKED:
    return "locked";
  default:
    return "unguarded";
  }
}

static int cx_conflict(const Cx *c, size_t lo, size_t hi, size_t ra,
                       size_t rb, FILE *out) {
  const CxRoot *A = &c->roots[ra];
  const CxRoot *B = &c->roots[rb];
  size_t i;
  size_t j;
  for (i = lo; i < hi; i++) {
    const CxAccess *a = &c->acc[i];
    if (!A->reach[a->fn]) {
      continue;
    }
    for (j = lo; j < hi; j++) {
      const CxAccess *b = &c->acc[j];
      if (!B->reach[b->fn] || !(a->write || b->write) ||
          cx_protected(A->kind, a, B->kind, b)) {
        continue;
      }
      fprintf(out,
              "context shared %s: %s in %s (%s, %s), %s in %s (%s, %s)\n",
              a->object, a->write ? "written" : "read",
              cx_fn(c, a->fn)->name, cx_kind_name(A->kind),
              cx_guard_name(a->guard), b->write ? "written" : "read",
              cx_fn(c, b->fn)->name, cx_kind_name(B->kind),
              cx_guard_name(b->guard));
      return 1;
    }
  }
  return 0;
}

static int cx_access_cmp(const void *a, const void *b) {
  const CxAccess *x = (const CxAccess *)a;
  const CxAccess *y = (const CxAccess *)b;
  int cmp = strcmp(x->object, y->object);
  if (cmp) {
    return cmp;
  }
  if (x->fn != y->fn) {
    return x->fn < y->fn ? -1 : 1;
  }
  return y->write - x->write;
}

static int cx_group(const Cx *c, size_t lo, size_t hi, FILE *out) {
  size_t a;
  size_t b;
  for (a = 0; a < c->root_count; a++) {
    for (b = a; b < c->root_count; b++) {
      if (cx_pair_applies(&c->roots[a], &c->roots[b]) &&
          cx_conflict(c, lo, hi, a, b, out)) {
        return 1;
      }
    }
  }
  return 0;
}

static void cx_report(Cx *c, FILE *out) {
  size_t i;
  size_t lo = 0;
  size_t found = 0;
  for (i = 0; i < c->root_count; i++) {
    size_t n = 0;
    size_t k;
    for (k = 0; k < c->fn_count; k++) {
      n += c->roots[i].reach[k];
    }
    fprintf(out, "context %s: %s, %zu functions\n",
            cx_fn(c, c->roots[i].fn)->name, cx_kind_name(c->roots[i].kind),
            n);
  }
  qsort(c->acc, c->acc_count, sizeof(*c->acc), cx_access_cmp);
  for (i = 1; i <= c->acc_count; i++) {
    if (i == c->acc_count || strcmp(c->acc[i].object, c->acc[lo].object)) {
      found += (size_t)cx_group(c, lo, i, out);
      lo = i;
    }
  }
  fprintf(out, "context findings: %zu objects shared without an atomic, a "
               "mask or a lock\n",
          found);
}

static void cx_free(Cx *c) {
  size_t i;
  for (i = 0; i < c->root_count; i++) {
    free(c->roots[i].reach);
  }
  for (i = 0; i < c->owned_count; i++) {
    free(c->owned[i]);
  }
  free(c->owned);
  free(c->acc);
  free(c->names);
  free(c->taken);
  free(c->enables);
  free(c->entry_masked);
}

void ir_contexts_report(const IRProgram *program, FILE *out) {
  Cx c;
  size_t i;
  memset(&c, 0, sizeof(c));
  c.prog = program;
  c.fn_count = program->function_count;
  c.names = calloc(c.fn_count + 1, sizeof(*c.names));
  c.taken = calloc(c.fn_count + 1, 1);
  c.enables = calloc(c.fn_count + 1, 1);
  c.entry_masked = calloc(c.fn_count + 1, 1);
  if (!c.names || !c.taken || !c.enables || !c.entry_masked) {
    cx_free(&c);
    return;
  }
  for (i = 0; i < c.fn_count; i++) {
    c.names[i].name =
        program->functions[i] ? program->functions[i]->name : "";
    c.names[i].fn = i;
  }
  qsort(c.names, c.fn_count, sizeof(*c.names), cx_name_cmp);
  cx_find_taken(&c);
  cx_masking(&c);
  cx_find_roots(&c);
  for (i = 0; i < c.root_count; i++) {
    cx_reach(&c, &c.roots[i]);
  }
  for (i = 0; i < c.fn_count && !c.failed; i++) {
    if (program->functions[i]) {
      cx_scan(&c, i);
    }
  }
  if (!c.failed && c.root_count > 1) {
    cx_report(&c, out);
  }
  cx_free(&c);
}
