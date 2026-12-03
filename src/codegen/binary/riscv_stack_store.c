#include "codegen/binary/riscv_stack.h"

#include <stdlib.h>
#include <string.h>

#define RT_DEPTH 24
#define RT_SEEN 2048

typedef struct {
  const IRFunction *fn;
  const char *name;
} RtSeen;

typedef struct {
  RsCtx *c;
  unsigned char *set;
  RtSeen *seen;
  size_t seen_count;
  int forged;
} RtQuery;

static int rt_value(RtQuery *q, const IRFunction *fn, const IROperand *op,
                    int depth);

static int rt_named(const IROperand *op, const char *name) {
  return (op->kind == IR_OPERAND_SYMBOL || op->kind == IR_OPERAND_TEMP) &&
         op->name && strcmp(op->name, name) == 0;
}

static int rt_global(const RsCtx *c, const char *name) {
  int index;
  if (!name || !rv_map_get(&c->p->global_index, name, &index)) {
    return -1;
  }
  return index;
}

static const char *rt_bare(const char *name) {
  const char *end;
  while (strncmp(name, "__import_", 9) == 0) {
    end = strchr(name + 9, '_');
    if (!end) {
      break;
    }
    name = end + 1;
  }
  return name;
}

static int rt_in_asm(const RsCtx *c, const char *name) {
  const char *bare = rt_bare(name);
  size_t i;
  size_t k;
  for (i = 0; i < c->p->fn_count; i++) {
    const IRFunction *fn = c->p->fns[i].fn;
    for (k = 0; fn && k < fn->instruction_count; k++) {
      const IRInstruction *in = &fn->instructions[k];
      if (in->op == IR_OP_INLINE_ASM && in->text &&
          strstr(in->text, bare)) {
        return 1;
      }
    }
  }
  return 0;
}

static int rt_mark(RtQuery *q, const IRFunction *fn, const char *name) {
  size_t i;
  for (i = 0; i < q->seen_count; i++) {
    if (q->seen[i].fn == fn && strcmp(q->seen[i].name, name) == 0) {
      return 0;
    }
  }
  if (q->seen_count >= RT_SEEN) {
    return -1;
  }
  q->seen[q->seen_count].fn = fn;
  q->seen[q->seen_count].name = name;
  q->seen_count++;
  return 1;
}

static int rt_add_fn(RtQuery *q, const char *name) {
  const RvFnInfo *info = rv_find_fn(q->c->p, name);
  size_t fn;
  if (!info || !info->fn) {
    return 0;
  }
  fn = rs_fn_by_name(q->c, info->symbol ? rv_link_name(info->symbol)
                                        : info->fn->name);
  if (fn == RS_NO_FN) {
    return 0;
  }
  q->set[fn] = 1;
  return 1;
}

static int rt_uses(const IRInstruction *in, const char *name) {
  size_t i;
  if (rt_named(&in->dest, name) || rt_named(&in->lhs, name) ||
      rt_named(&in->rhs, name)) {
    return 1;
  }
  for (i = 0; i < in->argument_count; i++) {
    if (rt_named(&in->arguments[i], name)) {
      return 1;
    }
  }
  return 0;
}

static int rt_asm_binds(const char *text, const char *name) {
  size_t length = strlen(name);
  const char *at = text;
  while (at && (at = strchr(at, '{')) != NULL) {
    const char *p = at + 1;
    while (*p == ' ' || *p == '\t') {
      p++;
    }
    if (strncmp(p, name, length) == 0) {
      p += length;
      while (*p == ' ' || *p == '\t') {
        p++;
      }
      if (*p == '}') {
        return 1;
      }
    }
    at++;
  }
  return 0;
}

typedef struct {
  const char **names;
  size_t count;
} RtNames;

typedef struct {
  const char *names[RT_DEPTH];
  size_t count;
} RtPath;

static int rt_has(const RtNames *s, const IROperand *op) {
  size_t i;
  if ((op->kind != IR_OPERAND_TEMP && op->kind != IR_OPERAND_SYMBOL) ||
      !op->name) {
    return 0;
  }
  for (i = 0; i < s->count; i++) {
    if (strcmp(s->names[i], op->name) == 0) {
      return 1;
    }
  }
  return 0;
}

static int rt_feeds(const RtNames *s, const IRInstruction *in) {
  size_t k;
  if (rt_has(s, &in->lhs) || rt_has(s, &in->rhs)) {
    return 1;
  }
  for (k = 0; k < in->argument_count; k++) {
    if (rt_has(s, &in->arguments[k])) {
      return 1;
    }
  }
  return 0;
}

static int rt_flow_op(IROpcode op) {
  return op == IR_OP_ASSIGN || op == IR_OP_CAST || op == IR_OP_BINARY ||
         op == IR_OP_UNARY || op == IR_OP_SELECT || op == IR_OP_PHI;
}

static int rt_takes(const RsCtx *c, const IRInstruction *in, int g) {
  return in->op == IR_OP_ADDRESS_OF && in->lhs.kind == IR_OPERAND_SYMBOL &&
         in->lhs.name && rt_global(c, in->lhs.name) == g;
}

static int rt_derived_set(const RsCtx *c, const IRFunction *fn, int g,
                          RtNames *s) {
  int changed = 1;
  s->count = 0;
  s->names = calloc(fn->instruction_count + 1, sizeof(*s->names));
  if (!s->names) {
    return 0;
  }
  while (changed) {
    size_t i;
    changed = 0;
    for (i = 0; i < fn->instruction_count; i++) {
      const IRInstruction *in = &fn->instructions[i];
      const IROperand *d = &in->dest;
      if ((d->kind != IR_OPERAND_TEMP && d->kind != IR_OPERAND_SYMBOL) ||
          !d->name || rt_global(c, d->name) >= 0 || rt_has(s, d)) {
        continue;
      }
      if (rt_takes(c, in, g) || (rt_flow_op(in->op) && rt_feeds(s, in))) {
        s->names[s->count++] = d->name;
        changed = 1;
      }
    }
  }
  return 1;
}

static int rt_path_push(RtPath *path, const char *name) {
  size_t i;
  for (i = 0; i < path->count; i++) {
    if (strcmp(path->names[i], name) == 0) {
      return 0;
    }
  }
  if (path->count >= RT_DEPTH) {
    return -1;
  }
  path->names[path->count++] = name;
  return 1;
}

static int rt_derives(const RsCtx *c, const IRFunction *fn,
                      const IROperand *op, int g, RtPath *path) {
  size_t i;
  int found = 0;
  int pushed;
  if ((op->kind != IR_OPERAND_TEMP && op->kind != IR_OPERAND_SYMBOL) ||
      !op->name || rt_global(c, op->name) >= 0) {
    return 0;
  }
  pushed = rt_path_push(path, op->name);
  if (pushed <= 0) {
    return pushed == 0;
  }
  for (i = 0; i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    int ok;
    if (in->op == IR_OP_DECLARE_LOCAL || !rt_named(&in->dest, op->name)) {
      continue;
    }
    if (in->op == IR_OP_ADDRESS_OF) {
      ok = rt_takes(c, in, g);
    } else if (in->op == IR_OP_ASSIGN || in->op == IR_OP_CAST) {
      ok = rt_derives(c, fn, &in->lhs, g, path);
    } else if (in->op == IR_OP_BINARY) {
      ok = rt_derives(c, fn, &in->lhs, g, path) ||
           rt_derives(c, fn, &in->rhs, g, path);
    } else {
      ok = 0;
    }
    if (!ok) {
      path->count--;
      return 0;
    }
    found = 1;
  }
  path->count--;
  return found;
}

static int rt_may(const RsCtx *c, const IRFunction *fn, const IROperand *op,
                  int g) {
  RtNames s;
  int in;
  if (!rt_derived_set(c, fn, g, &s)) {
    return 1;
  }
  in = rt_has(&s, op);
  free(s.names);
  return in;
}

static int rt_base(const RsCtx *c, const IRFunction *fn, const IROperand *op) {
  size_t i;
  int base = -1;
  for (i = 0; i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    RtPath path;
    int g;
    if (in->op != IR_OP_ADDRESS_OF || in->lhs.kind != IR_OPERAND_SYMBOL) {
      continue;
    }
    g = rt_global(c, in->lhs.name);
    if (g < 0 || g == base || !rt_may(c, fn, op, g)) {
      continue;
    }
    path.count = 0;
    if (base >= 0 || !rt_derives(c, fn, op, g, &path)) {
      return -1;
    }
    base = g;
  }
  return base;
}

static int rt_pure_op(IROpcode op) {
  return op == IR_OP_ASSIGN || op == IR_OP_CAST || op == IR_OP_BINARY ||
         op == IR_OP_UNARY || op == IR_OP_SELECT || op == IR_OP_PHI ||
         op == IR_OP_BRANCH_ZERO || op == IR_OP_BRANCH_EQ ||
         op == IR_OP_DECLARE_LOCAL || op == IR_OP_NOP;
}

static int rt_address_taken(const IRFunction *fn, const char *name) {
  size_t i;
  for (i = 0; i < fn->instruction_count; i++) {
    if (fn->instructions[i].op == IR_OP_ADDRESS_OF &&
        rt_named(&fn->instructions[i].lhs, name)) {
      return 1;
    }
  }
  return 0;
}

static int rt_pure_escapes(const RsCtx *c, const IRFunction *fn,
                           const IRInstruction *in, int g,
                           const RtNames *s) {
  const IROperand *d = &in->dest;
  if ((d->kind != IR_OPERAND_SYMBOL && d->kind != IR_OPERAND_TEMP) ||
      !d->name) {
    return 0;
  }
  if (rt_global(c, d->name) < 0 && !rt_address_taken(fn, d->name)) {
    return 0;
  }
  return rt_takes(c, in, g) || (rt_flow_op(in->op) && rt_feeds(s, in));
}

static int rt_uses_set(const IRInstruction *in, const RtNames *s) {
  return rt_has(s, &in->dest) || rt_feeds(s, in);
}

static int rt_escapes_in(const RsCtx *c, const IRFunction *fn, int g) {
  RtNames s;
  size_t i;
  int out = 0;
  if (!rt_derived_set(c, fn, g, &s)) {
    return 1;
  }
  for (i = 0; i < fn->instruction_count && !out; i++) {
    const IRInstruction *in = &fn->instructions[i];
    if (in->op == IR_OP_ADDRESS_OF || rt_pure_op(in->op)) {
      out = rt_pure_escapes(c, fn, in, g, &s);
    } else if (in->op == IR_OP_STORE) {
      out = rt_has(&s, &in->lhs);
    } else if (in->op != IR_OP_LOAD) {
      out = rt_uses_set(in, &s);
    }
  }
  free(s.names);
  return out;
}

static int rt_global_closed(const RsCtx *c, int g) {
  const RvGlobalInfo *info = &c->p->globals[g];
  const BinaryEmitter *em = c->p->emitter;
  const char *link = rv_link_name(info->symbol);
  size_t i;
  if (info->symbol->is_extern || !info->placed || info->section != c->p->bss ||
      rt_in_asm(c, info->symbol->name)) {
    return 0;
  }
  for (i = 0; i < em->relocation_count; i++) {
    if (em->relocations[i].section_index != c->text &&
        em->relocations[i].symbol_name &&
        strcmp(em->relocations[i].symbol_name, link) == 0) {
      return 0;
    }
  }
  for (i = 0; i < c->e->item_count; i++) {
    const RiscvItem *it = &c->e->items[i];
    size_t at;
    if (!it->symbol || strcmp(it->symbol, link) != 0) {
      continue;
    }
    at = rs_fn_of_item(c, i);
    if (at == RS_NO_FN || !c->fns[at].ir) {
      return 0;
    }
  }
  for (i = 0; i < c->p->fn_count; i++) {
    const IRFunction *fn = c->p->fns[i].fn;
    if (fn && rt_escapes_in(c, fn, g)) {
      return 0;
    }
  }
  return 1;
}

static int rt_stores(RtQuery *q, int g, int depth) {
  const RsCtx *c = q->c;
  const char *name = c->p->globals[g].symbol->name;
  size_t i;
  size_t k;
  switch (rt_mark(q, NULL, name)) {
  case 0:
    return 1;
  case -1:
    return 0;
  default:
    break;
  }
  if (!rt_global_closed(c, g)) {
    return 0;
  }
  for (i = 0; i < c->p->fn_count; i++) {
    const IRFunction *fn = c->p->fns[i].fn;
    for (k = 0; fn && k < fn->instruction_count; k++) {
      const IRInstruction *in = &fn->instructions[k];
      if (in->op == IR_OP_STORE && rt_may(c, fn, &in->dest, g)) {
        if (!rt_value(q, fn, &in->lhs, depth + 1)) {
          return 0;
        }
      } else if (in->op != IR_OP_DECLARE_LOCAL &&
                 in->dest.kind == IR_OPERAND_SYMBOL && in->dest.name &&
                 rt_global(c, in->dest.name) == g) {
        if ((in->op != IR_OP_ASSIGN && in->op != IR_OP_CAST) ||
            !rt_value(q, fn, &in->lhs, depth + 1)) {
          return 0;
        }
      }
    }
  }
  return 1;
}

static int rt_param(const IRFunction *fn, const char *name) {
  size_t i;
  for (i = 0; i < fn->parameter_count; i++) {
    if (fn->parameter_names[i] && strcmp(fn->parameter_names[i], name) == 0) {
      return (int)i;
    }
  }
  return -1;
}

static int rt_machine_callers(const RsCtx *c, size_t at) {
  size_t i;
  for (i = 0; i < c->e->item_count; i++) {
    size_t from = rs_fn_of_item(c, i);
    RsStep st;
    if (from == RS_NO_FN) {
      continue;
    }
    st = rs_step(c, from, i);
    if ((st.flow == RS_CALL || st.flow == RS_TAIL) &&
        st.target == c->fns[at].start && !c->fns[from].ir) {
      return 0;
    }
  }
  return 1;
}

static int rt_unused(const RsCtx *c, size_t at) {
  size_t i;
  for (i = 0; i < c->e->item_count; i++) {
    size_t from = rs_fn_of_item(c, i);
    RsStep st;
    if (from == RS_NO_FN) {
      continue;
    }
    st = rs_step(c, from, i);
    if ((st.flow == RS_CALL || st.flow == RS_TAIL ||
         st.flow == RS_GOTO) && st.target == c->fns[at].start) {
      return 0;
    }
  }
  return 1;
}

static int rt_callers(RtQuery *q, const IRFunction *fn, int param,
                      int depth) {
  const RsCtx *c = q->c;
  const RvFnInfo *self = NULL;
  size_t i;
  size_t k;
  size_t calls = 0;
  size_t at;
  for (i = 0; i < c->p->fn_count; i++) {
    if (c->p->fns[i].fn == fn) {
      self = &c->p->fns[i];
    }
  }
  if (!self) {
    return 0;
  }
  if (self->label < 0) {
    return 1;
  }
  at = rs_fn_by_name(c, self->symbol ? rv_link_name(self->symbol) : fn->name);
  if (at == RS_NO_FN || c->fns[at].addr_taken || fn->is_interrupt ||
      rt_in_asm(c, fn->name) || !rt_machine_callers(c, at)) {
    return 0;
  }
  for (i = 0; i < c->p->fn_count; i++) {
    const IRFunction *g = c->p->fns[i].fn;
    for (k = 0; g && k < g->instruction_count; k++) {
      const IRInstruction *in = &g->instructions[k];
      const RvFnInfo *callee;
      if (in->op != IR_OP_CALL || !in->text) {
        continue;
      }
      callee = rv_find_fn(c->p, in->text);
      if (!callee || callee->fn != fn) {
        continue;
      }
      if (in->argument_count != fn->parameter_count ||
          !rt_value(q, g, &in->arguments[param], depth + 1)) {
        return 0;
      }
      calls++;
    }
  }
  return calls > 0 || rt_unused(c, at);
}

static int rt_def(RtQuery *q, const IRFunction *fn, const IRInstruction *in,
                  int depth) {
  int g;
  switch (in->op) {
  case IR_OP_ASSIGN:
    return rt_value(q, fn, &in->lhs, depth + 1);
  case IR_OP_CAST:
    if (rt_value(q, fn, &in->lhs, depth + 1)) {
      return 1;
    }
    if (in->value_type &&
        in->value_type->kind == MTLC_TYPE_FUNCTION_POINTER &&
        !(in->lhs.kind == IR_OPERAND_SYMBOL && in->lhs.name &&
          rv_find_fn(q->c->p, in->lhs.name))) {
      q->forged = 1;
    }
    return 0;
  case IR_OP_ADDRESS_OF:
    return in->lhs.kind == IR_OPERAND_SYMBOL && in->lhs.name &&
           rt_global(q->c, in->lhs.name) < 0 && rt_add_fn(q, in->lhs.name);
  case IR_OP_LOAD:
    g = rt_base(q->c, fn, &in->lhs);
    return g >= 0 && rt_stores(q, g, depth + 1);
  default:
    return 0;
  }
}

static int rt_local(RtQuery *q, const IRFunction *fn, const char *name,
                    int depth) {
  size_t i;
  int defs = 0;
  int failed = 0;
  int param = rt_param(fn, name);
  switch (rt_mark(q, fn, name)) {
  case 0:
    return 1;
  case -1:
    return 0;
  default:
    break;
  }
  for (i = 0; i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    if (in->op == IR_OP_INLINE_ASM || in->op == IR_OP_ASM_RESULT) {
      if (rt_uses(in, name) || rt_asm_binds(in->text, name)) {
        return 0;
      }
      continue;
    }
    if (in->op == IR_OP_ADDRESS_OF && rt_named(&in->lhs, name)) {
      return 0;
    }
    if (in->op == IR_OP_DECLARE_LOCAL || !rt_named(&in->dest, name) ||
        in->op == IR_OP_STORE) {
      continue;
    }
    if (!rt_def(q, fn, in, depth)) {
      failed = 1;
    }
    defs++;
  }
  if (failed) {
    return 0;
  }
  if (param >= 0) {
    return rt_callers(q, fn, param, depth);
  }
  return defs > 0;
}

static int rt_declared(const IRFunction *fn, const char *name) {
  size_t i;
  for (i = 0; i < fn->instruction_count; i++) {
    if (fn->instructions[i].op == IR_OP_DECLARE_LOCAL &&
        rt_named(&fn->instructions[i].dest, name)) {
      return 1;
    }
  }
  return 0;
}

static int rt_value(RtQuery *q, const IRFunction *fn, const IROperand *op,
                    int depth) {
  int g;
  if (depth > RT_DEPTH) {
    return 0;
  }
  if (op->kind == IR_OPERAND_INT) {
    if (op->int_value != 0) {
      q->forged = 1;
    }
    return op->int_value == 0;
  }
  if ((op->kind != IR_OPERAND_SYMBOL && op->kind != IR_OPERAND_TEMP) ||
      !op->name) {
    return 0;
  }
  if (op->kind == IR_OPERAND_SYMBOL && rt_param(fn, op->name) < 0 &&
      !rt_declared(fn, op->name)) {
    g = rt_global(q->c, op->name);
    if (g >= 0) {
      return rt_stores(q, g, depth + 1);
    }
  }
  return rt_local(q, fn, op->name, depth);
}

int rs_site_targets(RsCtx *c, const IRFunction *fn, const IRInstruction *in,
                    unsigned char *set) {
  RtQuery q;
  int known;
  memset(&q, 0, sizeof(q));
  q.c = c;
  q.set = calloc(c->fn_count + 1, 1);
  q.seen = calloc(RT_SEEN, sizeof(*q.seen));
  if (!q.set || !q.seen) {
    free(q.set);
    free(q.seen);
    c->failed = 1;
    return 0;
  }
  known = rt_value(&q, fn, &in->lhs, 0);
  if (known) {
    size_t i;
    for (i = 0; i < c->fn_count; i++) {
      set[i] |= q.set[i];
    }
  }
  free(q.set);
  free(q.seen);
  if (known) {
    return 1;
  }
  return q.forged ? -1 : 0;
}
