#include "codegen/binary/riscv_mir_prog.h"

#include "codegen/binary/riscv_mir_opt.h"

#include <stdlib.h>
#include <string.h>

#define RM_ROOT_DEPTH 8
#define RM_ROOT_ROUNDS 16
#define RM_ROOT_TABLE 4096
#define RM_ROOT_SLOTS 8192

typedef struct {
  const char *owner;
  const char *name;
} RmRootName;

struct RmRootFacts {
  RmRootName *names;
  int slot[RM_ROOT_SLOTS];
  int count;
  int cap;
  RmRootSet *sets;
  int *start;
  int changed;
};

typedef struct {
  const IRFunction *fn;
  const char **name;
  int *at;
  int *defs;
  unsigned char *local;
  int size;
} RmDefMap;

static unsigned rm_root_hash(const char *s) {
  unsigned h = 2166136261u;
  while (s && *s) {
    h = (h ^ (unsigned char)*s++) * 16777619u;
  }
  return h;
}

static int rm_root_id(RmRootFacts *r, const char *owner, const char *name) {
  unsigned h = (rm_root_hash(name) ^ rm_root_hash(owner)) & (RM_ROOT_SLOTS - 1);
  while (r->slot[h] >= 0) {
    const RmRootName *seen = &r->names[r->slot[h]];
    if (seen->owner == owner && strcmp(seen->name, name) == 0) {
      return r->slot[h];
    }
    h = (h + 1) & (RM_ROOT_SLOTS - 1);
  }
  if (r->count == RM_ROOT_TABLE) {
    return -1;
  }
  if (r->count == r->cap) {
    int cap = r->cap ? r->cap * 2 : 64;
    RmRootName *grown = realloc(r->names, (size_t)cap * sizeof(*grown));
    if (!grown) {
      return -1;
    }
    r->names = grown;
    r->cap = cap;
  }
  r->names[r->count].owner = owner;
  r->names[r->count].name = name;
  r->slot[h] = r->count;
  return r->count++;
}

static void rm_set_unknown(RmRootSet *s) {
  s->known = 0;
  s->count = 0;
}

static void rm_set_add(RmRootSet *s, int id) {
  int k;
  if (!s->known) {
    return;
  }
  if (id < 0) {
    rm_set_unknown(s);
    return;
  }
  for (k = 0; k < s->count; k++) {
    if (s->ids[k] == id) {
      return;
    }
  }
  if (s->count == RM_ROOT_SET) {
    rm_set_unknown(s);
    return;
  }
  s->ids[s->count++] = id;
}

static int rm_set_merge(RmRootSet *into, const RmRootSet *from) {
  RmRootSet before = *into;
  int k;
  if (!into->known) {
    return 0;
  }
  if (!from->known) {
    rm_set_unknown(into);
    return 1;
  }
  for (k = 0; k < from->count && into->known; k++) {
    rm_set_add(into, from->ids[k]);
  }
  return into->known != before.known || into->count != before.count;
}

static void rm_defmap_put(RmDefMap *d, const char *name, int at, int local) {
  unsigned h = rm_root_hash(name) & (unsigned)(d->size - 1);
  while (d->name[h] && strcmp(d->name[h], name) != 0) {
    h = (h + 1) & (unsigned)(d->size - 1);
  }
  d->name[h] = name;
  if (local) {
    d->local[h] = 1;
    return;
  }
  d->at[h] = at;
  d->defs[h]++;
}

static int rm_defmap_build(RmDefMap *d, const IRFunction *fn) {
  size_t i;
  d->fn = fn;
  d->size = 1;
  while ((size_t)d->size < fn->instruction_count * 2 + 2) {
    d->size *= 2;
  }
  d->name = calloc((size_t)d->size, sizeof(*d->name));
  d->at = calloc((size_t)d->size, sizeof(int));
  d->defs = calloc((size_t)d->size, sizeof(int));
  d->local = calloc((size_t)d->size, 1);
  if (!d->name || !d->at || !d->defs || !d->local) {
    return 0;
  }
  for (i = 0; i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    if (in->op == IR_OP_DECLARE_LOCAL) {
      if (in->dest.name) {
        rm_defmap_put(d, in->dest.name, (int)i, 1);
      }
      if (in->lhs.name) {
        rm_defmap_put(d, in->lhs.name, (int)i, 1);
      }
      continue;
    }
    if ((in->dest.kind == IR_OPERAND_TEMP ||
         in->dest.kind == IR_OPERAND_SYMBOL) &&
        in->dest.name) {
      rm_defmap_put(d, in->dest.name, (int)i, 0);
    }
  }
  return 1;
}

static void rm_defmap_free(RmDefMap *d) {
  free(d->name);
  free(d->at);
  free(d->defs);
  free(d->local);
}

static int rm_defmap_find(const RmDefMap *d, const char *name, int *at) {
  unsigned h = rm_root_hash(name) & (unsigned)(d->size - 1);
  while (d->name[h]) {
    if (strcmp(d->name[h], name) == 0) {
      *at = d->at[h];
      return d->defs[h];
    }
    h = (h + 1) & (unsigned)(d->size - 1);
  }
  return 0;
}

static int rm_param_index(const IRFunction *fn, const char *name) {
  size_t k;
  for (k = 0; k < fn->parameter_count; k++) {
    if (fn->parameter_names[k] && strcmp(fn->parameter_names[k], name) == 0) {
      return (int)k;
    }
  }
  return -1;
}

static int rm_declared_local(const RmDefMap *d, const char *name) {
  unsigned h = rm_root_hash(name) & (unsigned)(d->size - 1);
  if (rm_param_index(d->fn, name) >= 0) {
    return 1;
  }
  while (d->name[h]) {
    if (strcmp(d->name[h], name) == 0) {
      return d->local[h];
    }
    h = (h + 1) & (unsigned)(d->size - 1);
  }
  return 0;
}

typedef struct {
  const RvProgram *p;
  const RmProgram *prog;
  RmRootFacts *r;
  const RmDefMap *defs;
  int fn_index;
} RmRootWalk;

static RmRootSet rm_roots_of(const RmRootWalk *w, const IROperand *op,
                             int depth);

static RmRootSet rm_roots_address(const RmRootWalk *w, const IROperand *op) {
  RmRootSet s;
  const IRFunction *fn = w->defs->fn;
  s.known = 1;
  s.count = 0;
  if (op->kind != IR_OPERAND_SYMBOL || !op->name) {
    rm_set_unknown(&s);
    return s;
  }
  rm_set_add(&s, rm_root_id(w->r, rm_declared_local(w->defs, op->name)
                                      ? fn->name
                                      : NULL,
                            op->name));
  return s;
}

static int rm_roots_nonempty(const RmRootSet *s) {
  return s->known && s->count > 0;
}

static RmRootSet rm_roots_binary(const RmRootWalk *w, const IRInstruction *in,
                                 int depth) {
  RmRootSet a = rm_roots_of(w, &in->lhs, depth + 1);
  RmRootSet b = rm_roots_of(w, &in->rhs, depth + 1);
  RmRootSet none;
  rm_set_unknown(&none);
  if (!in->text || in->is_float) {
    return none;
  }
  if (strcmp(in->text, "+") == 0) {
    if (rm_roots_nonempty(&a) != rm_roots_nonempty(&b)) {
      return rm_roots_nonempty(&a) ? a : b;
    }
    return none;
  }
  if (strcmp(in->text, "-") == 0 && rm_roots_nonempty(&a) &&
      !rm_roots_nonempty(&b)) {
    return a;
  }
  return none;
}

static RmRootSet rm_roots_of(const RmRootWalk *w, const IROperand *op,
                             int depth) {
  const IRFunction *fn = w->defs->fn;
  RmRootSet s;
  int at = -1;
  int defs;
  rm_set_unknown(&s);
  if (depth > RM_ROOT_DEPTH || !op->name ||
      (op->kind != IR_OPERAND_TEMP && op->kind != IR_OPERAND_SYMBOL)) {
    return s;
  }
  defs = rm_defmap_find(w->defs, op->name, &at);
  if (op->kind == IR_OPERAND_SYMBOL && defs == 0) {
    int k = rm_param_index(fn, op->name);
    if (k >= 0 && w->prog->internal[w->fn_index]) {
      return w->r->sets[w->r->start[w->fn_index] + k];
    }
    return s;
  }
  if (defs != 1) {
    return s;
  }
  switch (fn->instructions[at].op) {
  case IR_OP_ADDRESS_OF:
    return rm_roots_address(w, &fn->instructions[at].lhs);
  case IR_OP_ASSIGN:
  case IR_OP_CAST:
    return rm_roots_of(w, &fn->instructions[at].lhs, depth + 1);
  case IR_OP_BINARY:
    return rm_roots_binary(w, &fn->instructions[at], depth);
  default:
    return s;
  }
}

static int rm_callee_of(const RvProgram *p, const IRInstruction *in) {
  RvFnInfo *info;
  if (in->op != IR_OP_CALL || !in->text) {
    return -1;
  }
  info = rv_find_fn(p, in->text);
  return info && info->reachable && info->fn ? (int)(info - p->fns) : -1;
}

static void rm_roots_calls(RmRootWalk *w) {
  const IRFunction *fn = w->defs->fn;
  size_t i;
  for (i = 0; i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    int callee = rm_callee_of(w->p, in);
    int count;
    int k;
    if (callee < 0) {
      continue;
    }
    count = w->r->start[callee + 1] - w->r->start[callee];
    for (k = 0; k < count; k++) {
      RmRootSet *slot = &w->r->sets[w->r->start[callee] + k];
      RmRootSet found;
      if ((size_t)k < in->argument_count) {
        found = rm_roots_of(w, &in->arguments[k], 0);
      } else {
        rm_set_unknown(&found);
      }
      w->r->changed |= rm_set_merge(slot, &found);
    }
  }
}

static int rm_roots_tables(const RvProgram *p, const RmProgram *prog,
                           RmRootFacts *r) {
  size_t n = p->fn_count;
  int total = 0;
  size_t f;
  int k;
  r->start = calloc(n + 2, sizeof(int));
  if (!r->start) {
    return 0;
  }
  for (f = 0; f < n; f++) {
    r->start[f] = total;
    total += p->fns[f].fn ? (int)p->fns[f].fn->parameter_count : 0;
  }
  r->start[n] = total;
  r->sets = malloc(((size_t)total + 1) * sizeof(RmRootSet));
  if (!r->sets) {
    return 0;
  }
  for (f = 0; f < n; f++) {
    for (k = r->start[f]; k < r->start[f + 1]; k++) {
      r->sets[k].known = prog->internal[f] != 0;
      r->sets[k].count = 0;
    }
  }
  return 1;
}

static void rm_roots_round(const RvProgram *p, const RmProgram *prog,
                           RmRootFacts *r, const RmDefMap *maps) {
  size_t f;
  r->changed = 0;
  for (f = 0; f < p->fn_count; f++) {
    RmRootWalk w;
    if (!maps[f].fn) {
      continue;
    }
    w.p = p;
    w.prog = prog;
    w.r = r;
    w.defs = &maps[f];
    w.fn_index = (int)f;
    rm_roots_calls(&w);
  }
}

static RmDefMap *rm_roots_maps(const RvProgram *p) {
  RmDefMap *maps = calloc(p->fn_count + 1, sizeof(*maps));
  size_t f;
  for (f = 0; maps && f < p->fn_count; f++) {
    if (p->fns[f].reachable && p->fns[f].fn &&
        !rm_defmap_build(&maps[f], p->fns[f].fn)) {
      size_t g;
      for (g = 0; g <= f; g++) {
        rm_defmap_free(&maps[g]);
      }
      free(maps);
      return NULL;
    }
  }
  return maps;
}

void rm_roots_free(RmProgram *prog) {
  if (prog->roots) {
    free(prog->roots->names);
    free(prog->roots->sets);
    free(prog->roots->start);
    free(prog->roots);
    prog->roots = NULL;
  }
}

void rm_roots_program(RvProgram *p, RmProgram *prog) {
  RmRootFacts *r;
  RmDefMap *maps;
  int round;
  size_t f;
  int settled = 0;
  if (rm_pass_skipped("roots") || !prog->internal) {
    return;
  }
  r = calloc(1, sizeof(*r));
  prog->roots = r;
  if (!r || !rm_roots_tables(p, prog, r) || !(maps = rm_roots_maps(p))) {
    rm_roots_free(prog);
    return;
  }
  memset(r->slot, 0xff, sizeof(r->slot));
  for (round = 0; round < RM_ROOT_ROUNDS && !settled; round++) {
    rm_roots_round(p, prog, r, maps);
    settled = !r->changed;
  }
  for (f = 0; f < p->fn_count; f++) {
    rm_defmap_free(&maps[f]);
  }
  free(maps);
  if (!settled) {
    rm_roots_free(prog);
  }
}

static int rm_sets_disjoint(const RmRootSet *a, const RmRootSet *b) {
  int i;
  int j;
  for (i = 0; i < a->count; i++) {
    for (j = 0; j < b->count; j++) {
      if (a->ids[i] == b->ids[j]) {
        return 0;
      }
    }
  }
  return 1;
}

static void rm_set_kinds(const RmRootFacts *r, const RmRootSet *s,
                         const char *self, int *global, int *own) {
  int k;
  *global = 0;
  *own = 0;
  for (k = 0; k < s->count; k++) {
    const RmRootName *name = &r->names[s->ids[k]];
    *global |= name->owner == NULL;
    *own |= name->owner == self;
  }
}

static void rm_note_names(const RvProgram *p, const RmRootFacts *r,
                          const RmRootSet *s, int k, RmArgAlias *a) {
  int j;
  if (s->count > RM_ARG_SYMS) {
    return;
  }
  for (j = 0; j < s->count; j++) {
    const RmRootName *name = &r->names[s->ids[j]];
    const IRModuleSymbol *sym =
        name->owner || !name->name
            ? NULL
            : ir_program_lookup_symbol(p->prog, name->name);
    const char *link = sym && sym->kind == IR_MODSYM_VARIABLE
                           ? rv_link_name(sym)
                           : NULL;
    if (!link) {
      return;
    }
    a->syms[k][j] = link;
  }
  a->nsyms[k] = (unsigned char)s->count;
  a->named |= (unsigned char)(1u << k);
}

void rm_roots_note(const RvProgram *p, const IRFunction *fn, RmArgAlias *a) {
  const RmProgram *prog = rm_program(p);
  const RmRootFacts *r = prog ? prog->roots : NULL;
  RvFnInfo *info = fn && fn->name ? rv_find_fn(p, fn->name) : NULL;
  const RmRootSet *sets;
  int count;
  int k;
  int j;
  a->apart_frame = 0;
  a->apart_symbols = 0;
  a->named = 0;
  memset(a->apart, 0, sizeof(a->apart));
  memset(a->nsyms, 0, sizeof(a->nsyms));
  if (!r || !info || info->fn != fn) {
    return;
  }
  sets = &r->sets[r->start[info - p->fns]];
  count = r->start[info - p->fns + 1] - r->start[info - p->fns];
  if (count > RM_ARG_FACTS) {
    count = RM_ARG_FACTS;
  }
  for (k = 0; k < count; k++) {
    int global;
    int own;
    if (!rm_roots_nonempty(&sets[k]) || !rm_is_vreg(a->vreg[k])) {
      continue;
    }
    rm_set_kinds(r, &sets[k], fn->name, &global, &own);
    a->apart_symbols |= (unsigned char)(global ? 0 : 1u << k);
    if (global) {
      rm_note_names(p, r, &sets[k], k, a);
    }
    a->apart_frame |= (unsigned char)(own ? 0 : 1u << k);
    for (j = 0; j < count; j++) {
      if (j != k && rm_roots_nonempty(&sets[j]) && rm_is_vreg(a->vreg[j]) &&
          rm_sets_disjoint(&sets[k], &sets[j])) {
        a->apart[k] |= (unsigned char)(1u << j);
      }
    }
  }
}
