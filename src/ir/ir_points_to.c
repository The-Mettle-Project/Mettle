#include "ir_points_to.h"
#include "ir_effects.h"
#include "../common.h"
#include "optimizer/ir_optimize_internal.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PT_NONE ((size_t)-1)

enum { PT_UNKNOWN, PT_GLOBAL, PT_SITE, PT_LOCAL };

typedef struct {
  uint32_t *base;
  uint64_t *bits;
  uint32_t n;
  uint32_t cap;
} PtSet;

typedef struct {
  size_t *v;
  size_t n;
  size_t cap;
} PtList;

typedef struct {
  size_t scope;
  const char *name;
  size_t value;
  int used;
} PtSlot;

typedef struct {
  PtSlot *slots;
  size_t cap;
  size_t count;
} PtMap;

typedef struct {
  int kind;
  const char *name;
  size_t fn;
  size_t insn;
  SourceLocation where;
  int unique;
  size_t content;
  char *display;
} PtObject;

struct IRPointsTo {
  IRProgram *program;
  PtObject *objects;
  size_t object_count;
  size_t object_cap;
  PtSet *pts;
  PtSet *pending;
  PtList *copy;
  PtList *loads;
  PtList *stores;
  size_t node_count;
  size_t node_cap;
  PtMap nodes;
  PtMap globals;
  PtMap locals_seen;
  PtMap local_objects;
  PtMap site_objects;
  PtMap functions;
  PtMap params;
  PtMap defs;
  PtMap origin;
  PtMap unstable;
  size_t *temp_lo;
  size_t *temp_span;
  size_t *temp_off;
  size_t *temp_node;
  uint32_t *temp_defs;
  int32_t *temp_origin;
  size_t *returns;
  unsigned char *once;
  unsigned char *open;
  size_t unknown_source;
  size_t escaped;
  size_t *work;
  size_t work_count;
  size_t work_cap;
  size_t *rank;
  size_t *heap_now;
  size_t *heap_next;
  size_t now_count;
  size_t next_count;
  size_t current_rank;
  unsigned char *queued;
  int *out;
  size_t out_cap;
  int failed;
};

static size_t pt_hash(size_t scope, const char *name) {
  size_t hash = 1469598103934665603ull ^ (scope * 0x9E3779B97F4A7C15ull);
  for (const unsigned char *c = (const unsigned char *)name; *c; c++) {
    hash = (hash ^ *c) * 1099511628211ull;
  }
  return hash;
}

static PtSlot *pt_map_slot(PtMap *map, size_t scope, const char *name) {
  size_t mask = map->cap - 1;
  for (size_t i = pt_hash(scope, name) & mask;; i = (i + 1) & mask) {
    PtSlot *slot = &map->slots[i];
    if (!slot->used ||
        (slot->scope == scope && strcmp(slot->name, name) == 0)) {
      return slot;
    }
  }
}

static int pt_map_grow(PtMap *map) {
  size_t cap = map->cap ? map->cap * 2 : 256;
  PtSlot *old = map->slots;
  size_t old_cap = map->cap;
  PtSlot *slots = calloc(cap, sizeof(PtSlot));
  if (!slots) {
    return 0;
  }
  map->slots = slots;
  map->cap = cap;
  for (size_t i = 0; i < old_cap; i++) {
    if (old[i].used) {
      *pt_map_slot(map, old[i].scope, old[i].name) = old[i];
    }
  }
  free(old);
  return 1;
}

static size_t pt_map_get(PtMap *map, size_t scope, const char *name) {
  if (!map->cap || !name) {
    return PT_NONE;
  }
  PtSlot *slot = pt_map_slot(map, scope, name);
  return slot->used ? slot->value : PT_NONE;
}

static int pt_map_put(PtMap *map, size_t scope, const char *name,
                      size_t value) {
  if (!name) {
    return 1;
  }
  if ((map->count + 1) * 2 > map->cap && !pt_map_grow(map)) {
    return 0;
  }
  PtSlot *slot = pt_map_slot(map, scope, name);
  if (!slot->used) {
    slot->used = 1;
    slot->scope = scope;
    slot->name = name;
    map->count++;
  }
  slot->value = value;
  return 1;
}

static void pt_map_free(PtMap *map) {
  free(map->slots);
  memset(map, 0, sizeof(*map));
}

static int pt_list_push(PtList *list, size_t value) {
  if (list->n == list->cap) {
    size_t cap = list->cap ? list->cap * 2 : 4;
    size_t *grown = realloc(list->v, cap * sizeof(size_t));
    if (!grown) {
      return 0;
    }
    list->v = grown;
    list->cap = cap;
  }
  list->v[list->n++] = value;
  return 1;
}

static int pt_set_find(const PtSet *set, uint32_t base, uint32_t *at) {
  uint32_t lo = 0;
  uint32_t hi = set->n;
  while (lo < hi) {
    uint32_t mid = (lo + hi) / 2;
    if (set->base[mid] == base) {
      *at = mid;
      return 1;
    }
    if (set->base[mid] < base) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  *at = lo;
  return 0;
}

static int pt_set_has(const PtSet *set, int value) {
  uint32_t at = 0;
  return value >= 0 && pt_set_find(set, (uint32_t)value >> 6, &at) &&
         (set->bits[at] >> ((uint32_t)value & 63)) & 1;
}

static uint64_t pt_set_or(IRPointsTo *pt, PtSet *set, uint32_t base,
                          uint64_t word) {
  uint32_t at = 0;
  if (pt_set_find(set, base, &at)) {
    uint64_t fresh = word & ~set->bits[at];
    set->bits[at] |= word;
    return fresh;
  }
  if (set->n == set->cap) {
    uint32_t cap = set->cap ? set->cap * 2 : 2;
    uint32_t *bases = realloc(set->base, cap * sizeof(uint32_t));
    if (!bases) {
      pt->failed = 1;
      return 0;
    }
    set->base = bases;
    uint64_t *bits = realloc(set->bits, cap * sizeof(uint64_t));
    if (!bits) {
      pt->failed = 1;
      return 0;
    }
    set->bits = bits;
    set->cap = cap;
  }
  memmove(&set->base[at + 1], &set->base[at],
          (set->n - at) * sizeof(uint32_t));
  memmove(&set->bits[at + 1], &set->bits[at],
          (set->n - at) * sizeof(uint64_t));
  set->base[at] = base;
  set->bits[at] = word;
  set->n++;
  return word;
}

static size_t pt_set_count(const PtSet *set) {
  size_t count = 0;
  for (uint32_t c = 0; c < set->n; c++) {
    count += (size_t)__builtin_popcountll(set->bits[c]);
  }
  return count;
}

static void pt_set_free(PtSet *set) {
  free(set->base);
  free(set->bits);
  memset(set, 0, sizeof(*set));
}

static size_t pt_new_node(IRPointsTo *pt) {
  if (pt->node_count == pt->node_cap) {
    size_t cap = pt->node_cap ? pt->node_cap * 2 : 1024;
    PtSet *pts = realloc(pt->pts, cap * sizeof(PtSet));
    if (pts) {
      pt->pts = pts;
    }
    PtSet *pending = pts ? realloc(pt->pending, cap * sizeof(PtSet)) : NULL;
    if (pending) {
      pt->pending = pending;
    }
    PtList *copy = pending ? realloc(pt->copy, cap * sizeof(PtList)) : NULL;
    if (copy) {
      pt->copy = copy;
    }
    PtList *loads = copy ? realloc(pt->loads, cap * sizeof(PtList)) : NULL;
    if (loads) {
      pt->loads = loads;
    }
    PtList *stores = loads ? realloc(pt->stores, cap * sizeof(PtList)) : NULL;
    if (stores) {
      pt->stores = stores;
    }
    unsigned char *queued =
        stores ? realloc(pt->queued, cap * sizeof(unsigned char)) : NULL;
    if (!queued) {
      pt->failed = 1;
      return PT_NONE;
    }
    pt->queued = queued;
    pt->node_cap = cap;
  }
  size_t id = pt->node_count++;
  memset(&pt->pts[id], 0, sizeof(PtSet));
  memset(&pt->pending[id], 0, sizeof(PtSet));
  memset(&pt->copy[id], 0, sizeof(PtList));
  memset(&pt->loads[id], 0, sizeof(PtList));
  memset(&pt->stores[id], 0, sizeof(PtList));
  pt->queued[id] = 0;
  return id;
}

static void pt_heap_push(IRPointsTo *pt, size_t *heap, size_t *count,
                         size_t node) {
  size_t at = (*count)++;
  while (at > 0) {
    size_t parent = (at - 1) / 2;
    if (pt->rank[heap[parent]] <= pt->rank[node]) {
      break;
    }
    heap[at] = heap[parent];
    at = parent;
  }
  heap[at] = node;
}

static size_t pt_heap_pop(IRPointsTo *pt, size_t *heap, size_t *count) {
  size_t top = heap[0];
  size_t last = heap[--(*count)];
  size_t at = 0;
  if (*count == 0) {
    return top;
  }
  for (;;) {
    size_t child = 2 * at + 1;
    if (child >= *count) {
      break;
    }
    if (child + 1 < *count &&
        pt->rank[heap[child + 1]] < pt->rank[heap[child]]) {
      child++;
    }
    if (pt->rank[heap[child]] >= pt->rank[last]) {
      break;
    }
    heap[at] = heap[child];
    at = child;
  }
  heap[at] = last;
  return top;
}

static void pt_push(IRPointsTo *pt, size_t node) {
  if (node == PT_NONE || pt->queued[node]) {
    return;
  }
  if (pt->rank) {
    pt->queued[node] = 1;
    if (pt->rank[node] > pt->current_rank) {
      pt_heap_push(pt, pt->heap_now, &pt->now_count, node);
    } else {
      pt_heap_push(pt, pt->heap_next, &pt->next_count, node);
    }
    return;
  }
  if (pt->work_count == pt->work_cap) {
    size_t cap = pt->work_cap ? pt->work_cap * 2 : 1024;
    size_t *grown = realloc(pt->work, cap * sizeof(size_t));
    if (!grown) {
      pt->failed = 1;
      return;
    }
    pt->work = grown;
    pt->work_cap = cap;
  }
  pt->queued[node] = 1;
  pt->work[pt->work_count++] = node;
}

static size_t pt_scoped_node(IRPointsTo *pt, PtMap *map, size_t scope,
                             const char *name) {
  size_t node = pt_map_get(map, scope, name);
  if (node != PT_NONE) {
    return node;
  }
  node = pt_new_node(pt);
  if (node == PT_NONE || !pt_map_put(map, scope, name, node)) {
    pt->failed = 1;
    return PT_NONE;
  }
  return node;
}

static size_t pt_global_node(IRPointsTo *pt, const char *name) {
  return pt_scoped_node(pt, &pt->globals, 0, name);
}

static size_t pt_local_node(IRPointsTo *pt, size_t fn, const char *name) {
  return pt_scoped_node(pt, &pt->nodes, fn + 1, name);
}

static int pt_new_object(IRPointsTo *pt, int kind, const char *name, size_t fn,
                         size_t insn, SourceLocation where, int unique) {
  size_t content = PT_NONE;
  if (kind == PT_GLOBAL) {
    content = pt_global_node(pt, name);
  } else if (kind == PT_LOCAL) {
    content = pt_local_node(pt, fn, name);
  } else {
    content = pt_new_node(pt);
  }
  if (pt->object_count == pt->object_cap) {
    size_t cap = pt->object_cap ? pt->object_cap * 2 : 256;
    PtObject *grown = realloc(pt->objects, cap * sizeof(PtObject));
    if (!grown) {
      pt->failed = 1;
      return -1;
    }
    pt->objects = grown;
    pt->object_cap = cap;
  }
  PtObject *object = &pt->objects[pt->object_count];
  memset(object, 0, sizeof(*object));
  object->kind = kind;
  object->name = name;
  object->fn = fn;
  object->insn = insn;
  object->where = where;
  object->unique = unique;
  object->content = content;
  return (int)pt->object_count++;
}

static int pt_object(IRPointsTo *pt, int kind, const char *name, size_t fn,
                     size_t insn, SourceLocation where, int unique) {
  PtMap *map = kind == PT_GLOBAL  ? &pt->globals
               : kind == PT_LOCAL ? &pt->local_objects
                                  : &pt->site_objects;
  size_t scope = kind == PT_GLOBAL  ? (size_t)-2
                 : kind == PT_LOCAL ? fn + 1
                                    : ((fn + 1) << 24) ^ (insn + 1);
  const char *key = kind == PT_SITE ? "" : name;
  size_t found = pt_map_get(map, scope, key);
  if (found != PT_NONE) {
    return (int)found;
  }
  int id = pt_new_object(pt, kind, name, fn, insn, where, unique);
  if (id < 0 || !pt_map_put(map, scope, key, (size_t)id)) {
    pt->failed = 1;
    return -1;
  }
  return id;
}

static int pt_is_local(IRPointsTo *pt, size_t fn, const char *name) {
  return pt_map_get(&pt->locals_seen, fn + 1, name) != PT_NONE;
}

static size_t pt_function_index(IRPointsTo *pt, const char *name) {
  return name ? pt_map_get(&pt->functions, 0, name) : PT_NONE;
}

static size_t pt_temp_id(const char *name) {
  size_t id = 0;
  if (!name || name[0] != '.' || name[1] != 't' || !name[2]) {
    return PT_NONE;
  }
  for (const char *c = name + 2; *c; c++) {
    if (*c < '0' || *c > '9') {
      return PT_NONE;
    }
    id = id * 10 + (size_t)(*c - '0');
  }
  return id;
}

static size_t pt_temp_slot(const IRPointsTo *pt, size_t fn,
                           const IROperand *o) {
  if (!o || o->kind != IR_OPERAND_TEMP || !pt->temp_span ||
      !pt->temp_span[fn]) {
    return PT_NONE;
  }
  size_t id = pt_temp_id(o->name);
  if (id == PT_NONE || id < pt->temp_lo[fn] ||
      id - pt->temp_lo[fn] >= pt->temp_span[fn]) {
    return PT_NONE;
  }
  return pt->temp_off[fn] + (id - pt->temp_lo[fn]);
}

static void pt_note_temp(size_t id, size_t *lo, size_t *hi, size_t *uses) {
  if (id == PT_NONE) {
    return;
  }
  *lo = id < *lo ? id : *lo;
  *hi = id > *hi ? id : *hi;
  (*uses)++;
}

static void pt_index_temps(IRPointsTo *pt) {
  size_t count = pt->program->function_count;
  size_t total = 0;
  pt->temp_lo = calloc(count ? count : 1, sizeof(size_t));
  pt->temp_span = calloc(count ? count : 1, sizeof(size_t));
  pt->temp_off = calloc(count ? count : 1, sizeof(size_t));
  if (!pt->temp_lo || !pt->temp_span || !pt->temp_off) {
    pt->failed = 1;
    return;
  }
  for (size_t f = 0; f < count; f++) {
    const IRFunction *fn = pt->program->functions[f];
    size_t lo = PT_NONE;
    size_t hi = 0;
    size_t uses = 0;
    for (size_t k = 0; fn && k < fn->instruction_count; k++) {
      const IRInstruction *in = &fn->instructions[k];
      if (in->dest.kind == IR_OPERAND_TEMP) {
        pt_note_temp(pt_temp_id(in->dest.name), &lo, &hi, &uses);
      }
      if (in->lhs.kind == IR_OPERAND_TEMP) {
        pt_note_temp(pt_temp_id(in->lhs.name), &lo, &hi, &uses);
      }
      if (in->rhs.kind == IR_OPERAND_TEMP) {
        pt_note_temp(pt_temp_id(in->rhs.name), &lo, &hi, &uses);
      }
      for (size_t a = 0; a < in->argument_count; a++) {
        if (in->arguments[a].kind == IR_OPERAND_TEMP) {
          pt_note_temp(pt_temp_id(in->arguments[a].name), &lo, &hi, &uses);
        }
      }
    }
    if (uses && hi - lo < 4 * uses + 64) {
      pt->temp_lo[f] = lo;
      pt->temp_span[f] = hi - lo + 1;
      pt->temp_off[f] = total;
      total += pt->temp_span[f];
    }
  }
  pt->temp_node = malloc((total ? total : 1) * sizeof(size_t));
  pt->temp_defs = calloc(total ? total : 1, sizeof(uint32_t));
  pt->temp_origin = malloc((total ? total : 1) * sizeof(int32_t));
  if (!pt->temp_node || !pt->temp_defs || !pt->temp_origin) {
    pt->failed = 1;
    return;
  }
  for (size_t i = 0; i < total; i++) {
    pt->temp_node[i] = PT_NONE;
    pt->temp_origin[i] = -1;
  }
}

static size_t pt_defs(IRPointsTo *pt, size_t fn, const IROperand *o) {
  size_t slot = pt_temp_slot(pt, fn, o);
  if (slot != PT_NONE) {
    return pt->temp_defs[slot];
  }
  size_t seen = pt_map_get(&pt->defs, fn + 1, o->name);
  return seen == PT_NONE ? 0 : seen;
}

static void pt_count_def(IRPointsTo *pt, size_t fn, const IROperand *o) {
  size_t slot = pt_temp_slot(pt, fn, o);
  if (slot != PT_NONE) {
    pt->temp_defs[slot] += pt->temp_defs[slot] < 2;
    return;
  }
  if (!pt_map_put(&pt->defs, fn + 1, o->name, pt_defs(pt, fn, o) + 1)) {
    pt->failed = 1;
  }
}

static long pt_temp_origin(IRPointsTo *pt, size_t fn, const IROperand *o) {
  size_t slot = pt_temp_slot(pt, fn, o);
  if (slot != PT_NONE) {
    return pt->temp_origin[slot];
  }
  size_t found = pt_map_get(&pt->origin, fn + 1, o->name);
  return found == PT_NONE ? -1 : (long)found;
}

static void pt_set_origin(IRPointsTo *pt, size_t fn, const IROperand *o,
                          long origin) {
  size_t slot = pt_temp_slot(pt, fn, o);
  if (slot != PT_NONE) {
    pt->temp_origin[slot] = (int32_t)origin;
    return;
  }
  if (!pt_map_put(&pt->origin, fn + 1, o->name, (size_t)origin)) {
    pt->failed = 1;
  }
}

static size_t pt_temp_known(IRPointsTo *pt, size_t fn, const IROperand *o) {
  size_t slot = pt_temp_slot(pt, fn, o);
  return slot != PT_NONE ? pt->temp_node[slot]
                         : pt_map_get(&pt->nodes, fn + 1, o->name);
}

static int pt_bind_temp(IRPointsTo *pt, size_t fn, const IROperand *o,
                        size_t node) {
  size_t slot = pt_temp_slot(pt, fn, o);
  if (slot != PT_NONE) {
    pt->temp_node[slot] = node;
    return 1;
  }
  return pt_map_put(&pt->nodes, fn + 1, o->name, node);
}

static size_t pt_operand_node(IRPointsTo *pt, size_t fn, const IROperand *o) {
  if (!o || !o->name ||
      (o->kind != IR_OPERAND_TEMP && o->kind != IR_OPERAND_SYMBOL)) {
    return PT_NONE;
  }
  if (o->kind == IR_OPERAND_TEMP) {
    size_t node = pt_temp_known(pt, fn, o);
    if (node == PT_NONE) {
      node = pt_new_node(pt);
      if (node == PT_NONE || !pt_bind_temp(pt, fn, o, node)) {
        pt->failed = 1;
        return PT_NONE;
      }
    }
    return node;
  }
  size_t node = pt_map_get(&pt->nodes, fn + 1, o->name);
  if (node != PT_NONE) {
    return node;
  }
  if (pt_is_local(pt, fn, o->name)) {
    return pt_local_node(pt, fn, o->name);
  }
  return pt_global_node(pt, o->name);
}

static size_t pt_operand_lookup(IRPointsTo *pt, size_t fn,
                                const IROperand *o) {
  if (!o || !o->name ||
      (o->kind != IR_OPERAND_TEMP && o->kind != IR_OPERAND_SYMBOL)) {
    return PT_NONE;
  }
  if (o->kind == IR_OPERAND_TEMP) {
    return pt_temp_known(pt, fn, o);
  }
  size_t node = pt_map_get(&pt->nodes, fn + 1, o->name);
  if (node != PT_NONE || o->kind == IR_OPERAND_TEMP ||
      pt_is_local(pt, fn, o->name)) {
    return node;
  }
  return pt_map_get(&pt->globals, 0, o->name);
}

static void pt_add(IRPointsTo *pt, size_t node, const PtSet *src) {
  int any = 0;
  for (uint32_t c = 0; c < src->n && !pt->failed; c++) {
    uint64_t fresh = pt_set_or(pt, &pt->pts[node], src->base[c], src->bits[c]);
    if (fresh) {
      pt_set_or(pt, &pt->pending[node], src->base[c], fresh);
      any = 1;
    }
  }
  if (any) {
    pt_push(pt, node);
  }
}

static void pt_base(IRPointsTo *pt, size_t node, int object) {
  if (node == PT_NONE || object < 0) {
    return;
  }
  uint64_t bit = 1ull << ((uint32_t)object & 63);
  if (pt_set_or(pt, &pt->pts[node], (uint32_t)object >> 6, bit)) {
    pt_set_or(pt, &pt->pending[node], (uint32_t)object >> 6, bit);
    pt_push(pt, node);
  }
}

static void pt_edge(IRPointsTo *pt, size_t from, size_t to) {
  if (from == PT_NONE || to == PT_NONE || from == to) {
    return;
  }
  if (!pt_list_push(&pt->copy[from], to)) {
    pt->failed = 1;
    return;
  }
  if (pt->rank) {
    pt_add(pt, to, &pt->pts[from]);
  }
}

static size_t pt_load_content(IRPointsTo *pt, int object) {
  return object == 0 ? pt->unknown_source : pt->objects[object].content;
}

static void pt_load(IRPointsTo *pt, size_t pointer, size_t into) {
  if (pointer == PT_NONE || into == PT_NONE) {
    return;
  }
  if (!pt_list_push(&pt->loads[pointer], into)) {
    pt->failed = 1;
  }
}

static void pt_store(IRPointsTo *pt, size_t pointer, size_t from) {
  if (pointer == PT_NONE || from == PT_NONE) {
    return;
  }
  if (!pt_list_push(&pt->stores[pointer], from)) {
    pt->failed = 1;
  }
}

static void pt_escape(IRPointsTo *pt, size_t fn, const IROperand *argument) {
  pt_edge(pt, pt_operand_node(pt, fn, argument), pt->escaped);
}

static unsigned char *pt_loop_marks(const IRFunction *f) {
  unsigned char *in_loop = calloc(f->instruction_count + 1, 1);
  long long *open = calloc(f->instruction_count + 1, sizeof(long long));
  PtMap labels = {0};
  if (!in_loop || !open) {
    free(in_loop);
    free(open);
    return NULL;
  }
  for (size_t k = 0; k < f->instruction_count; k++) {
    const IRInstruction *in = &f->instructions[k];
    if (in->op == IR_OP_LABEL && in->text) {
      pt_map_put(&labels, 0, in->text, k);
    }
  }
  for (size_t j = 0; j < f->instruction_count; j++) {
    const IRInstruction *in = &f->instructions[j];
    size_t target = PT_NONE;
    if ((in->op == IR_OP_JUMP || in->op == IR_OP_BRANCH_ZERO ||
         in->op == IR_OP_BRANCH_EQ) &&
        in->text) {
      target = pt_map_get(&labels, 0, in->text);
    }
    if (target != PT_NONE && target <= j) {
      open[target]++;
      open[j + 1]--;
    }
  }
  long long depth = 0;
  for (size_t k = 0; k < f->instruction_count; k++) {
    depth += open[k];
    in_loop[k] = depth > 0;
  }
  pt_map_free(&labels);
  free(open);
  return in_loop;
}

static void pt_mark_taken(IRPointsTo *pt, unsigned char *addressed,
                          const IROperand *o) {
  if (o && o->kind == IR_OPERAND_SYMBOL && o->name) {
    size_t taken = pt_function_index(pt, o->name);
    if (taken != PT_NONE) {
      addressed[taken] = 1;
    }
  }
}

typedef struct {
  size_t *calls;
  size_t *caller;
  size_t *site;
  unsigned char *addressed;
  unsigned char *site_in_loop;
} PTCallFacts;

static void pt_gather_calls(IRPointsTo *pt, PTCallFacts *facts) {
  IRProgram *program = pt->program;
  for (size_t f = 0; f < program->function_count; f++) {
    const IRFunction *fn = program->functions[f];
    for (size_t k = 0; fn && k < fn->instruction_count; k++) {
      const IRInstruction *in = &fn->instructions[k];
      if (in->op == IR_OP_CALL) {
        size_t callee = pt_function_index(pt, in->text);
        if (callee != PT_NONE) {
          facts->calls[callee]++;
          facts->caller[callee] = f;
          facts->site[callee] = k;
        }
      }
      pt_mark_taken(pt, facts->addressed, &in->lhs);
      pt_mark_taken(pt, facts->addressed, &in->rhs);
      for (size_t a = 0; a < in->argument_count; a++) {
        pt_mark_taken(pt, facts->addressed, &in->arguments[a]);
      }
    }
  }
  for (size_t i = 0; i < program->module_symbol_count; i++) {
    const IRModuleSymbol *symbol = &program->module_symbols[i];
    size_t taken = pt_function_index(pt, symbol->init_symbol_ref);
    if (taken != PT_NONE) {
      facts->addressed[taken] = 1;
    }
    for (size_t r = 0; r < symbol->init_reloc_count; r++) {
      taken = pt_function_index(pt, symbol->init_relocs[r].symbol);
      if (taken != PT_NONE) {
        facts->addressed[taken] = 1;
      }
    }
  }
}

static int pt_mark_sites_in_loop(IRPointsTo *pt, PTCallFacts *facts) {
  IRProgram *program = pt->program;
  size_t count = program->function_count;
  unsigned char **marks = calloc(count ? count : 1, sizeof(unsigned char *));
  if (!marks) {
    return 0;
  }
  for (size_t f = 0; f < count; f++) {
    size_t from = facts->caller[f];
    pt->open[f] = facts->addressed[f] || facts->calls[f] == 0;
    if (facts->calls[f] != 1 || !program->functions[from]) {
      continue;
    }
    if (!marks[from]) {
      marks[from] = pt_loop_marks(program->functions[from]);
    }
    facts->site_in_loop[f] = !marks[from] || marks[from][facts->site[f]];
  }
  for (size_t f = 0; f < count; f++) {
    free(marks[f]);
  }
  free(marks);
  return 1;
}

enum { PT_ONCE_UNKNOWN, PT_ONCE_WALKING, PT_ONCE_YES, PT_ONCE_NO };

static unsigned char pt_once_alone(const IRPointsTo *pt,
                                   const PTCallFacts *facts, size_t f) {
  const IRFunction *fn = pt->program->functions[f];
  if (!fn || !fn->name) {
    return PT_ONCE_NO;
  }
  if (strcmp(fn->name, "main") == 0) {
    return facts->calls[f] == 0 && !facts->addressed[f] ? PT_ONCE_YES
                                                         : PT_ONCE_NO;
  }
  return facts->calls[f] == 1 && !facts->addressed[f] &&
                 facts->caller[f] != f && !facts->site_in_loop[f]
             ? PT_ONCE_UNKNOWN
             : PT_ONCE_NO;
}

static int pt_solve_once(IRPointsTo *pt, const PTCallFacts *facts) {
  size_t count = pt->program->function_count;
  unsigned char *state = calloc(count ? count : 1, 1);
  size_t *chain = calloc(count ? count : 1, sizeof(size_t));
  if (!state || !chain) {
    free(state);
    free(chain);
    return 0;
  }
  for (size_t f = 0; f < count; f++) {
    size_t depth = 0;
    size_t x = f;
    while (state[x] == PT_ONCE_UNKNOWN) {
      unsigned char alone = pt_once_alone(pt, facts, x);
      if (alone != PT_ONCE_UNKNOWN) {
        state[x] = alone;
        break;
      }
      state[x] = PT_ONCE_WALKING;
      chain[depth++] = x;
      x = facts->caller[x];
    }
    unsigned char answer = state[x] == PT_ONCE_YES ? PT_ONCE_YES : PT_ONCE_NO;
    while (depth > 0) {
      state[chain[--depth]] = answer;
    }
  }
  for (size_t f = 0; f < count; f++) {
    pt->once[f] = state[f] == PT_ONCE_YES;
  }
  free(state);
  free(chain);
  return 1;
}

static void pt_count_runs(IRPointsTo *pt) {
  size_t count = pt->program->function_count;
  PTCallFacts facts;
  facts.calls = calloc(count ? count : 1, sizeof(size_t));
  facts.caller = calloc(count ? count : 1, sizeof(size_t));
  facts.site = calloc(count ? count : 1, sizeof(size_t));
  facts.addressed = calloc(count ? count : 1, 1);
  facts.site_in_loop = calloc(count ? count : 1, 1);
  pt->once = calloc(count ? count : 1, 1);
  pt->open = calloc(count ? count : 1, 1);
  if (!facts.calls || !facts.caller || !facts.site || !facts.addressed ||
      !facts.site_in_loop || !pt->once || !pt->open) {
    pt->failed = 1;
  } else {
    pt_gather_calls(pt, &facts);
    if (!pt_mark_sites_in_loop(pt, &facts) || !pt_solve_once(pt, &facts)) {
      pt->failed = 1;
    }
  }
  free(facts.calls);
  free(facts.caller);
  free(facts.site);
  free(facts.addressed);
  free(facts.site_in_loop);
}

static int pt_defines_dest(const IRInstruction *in) {
  return in->dest.kind == IR_OPERAND_TEMP && in->dest.name &&
         in->op != IR_OP_STORE && in->op != IR_OP_MEMCPY_INLINE &&
         in->op != IR_OP_SIMD_FILL && in->op != IR_OP_SIMD_COPY;
}

static int pt_is_compare(const char *op) {
  return op && (strcmp(op, "==") == 0 || strcmp(op, "!=") == 0 ||
                strcmp(op, "<") == 0 || strcmp(op, "<=") == 0 ||
                strcmp(op, ">") == 0 || strcmp(op, ">=") == 0 ||
                strcmp(op, "&&") == 0 || strcmp(op, "||") == 0);
}

static int pt_merge_copy(IRPointsTo *pt, size_t f, const IRInstruction *in) {
  const IROperand *source = NULL;
  if (in->dest.kind != IR_OPERAND_TEMP || !in->dest.name ||
      pt_defs(pt, f, &in->dest) != 1 ||
      pt_temp_known(pt, f, &in->dest) != PT_NONE) {
    return 0;
  }
  if (in->op == IR_OP_ASSIGN || in->op == IR_OP_CAST) {
    source = &in->lhs;
  } else if (in->op == IR_OP_BINARY && in->text &&
             (strcmp(in->text, "+") == 0 || strcmp(in->text, "-") == 0) &&
             in->rhs.kind == IR_OPERAND_INT) {
    source = &in->lhs;
  }
  if (!source || (source->kind != IR_OPERAND_TEMP &&
                  source->kind != IR_OPERAND_SYMBOL)) {
    return 0;
  }
  size_t node = pt_operand_node(pt, f, source);
  if (node == PT_NONE) {
    return 0;
  }
  if (!pt_bind_temp(pt, f, &in->dest, node)) {
    pt->failed = 1;
  }
  return 1;
}

static void pt_content_copy(IRPointsTo *pt, size_t f, const IROperand *from,
                            size_t into) {
  size_t source = pt_operand_node(pt, f, from);
  if (source == PT_NONE || into == PT_NONE) {
    return;
  }
  size_t through = pt_new_node(pt);
  pt_load(pt, source, through);
  pt_store(pt, into, through);
}

static int pt_library_call(IRPointsTo *pt, size_t f, const IRInstruction *in,
                           size_t dest) {
  if (!in->text || in->argument_count == 0) {
    return 0;
  }
  size_t to = pt_operand_node(pt, f, &in->arguments[0]);
  if (strcmp(in->text, "memset") == 0) {
    pt_edge(pt, to, dest);
    return 1;
  }
  if (strcmp(in->text, "free") == 0) {
    return 1;
  }
  if ((strcmp(in->text, "memcpy") == 0 || strcmp(in->text, "memmove") == 0) &&
      in->argument_count >= 2) {
    pt_content_copy(pt, f, &in->arguments[1], to);
    pt_edge(pt, to, dest);
    return 1;
  }
  return 0;
}

static void pt_address_of(IRPointsTo *pt, size_t f, size_t k,
                          const IRInstruction *in) {
  int object = -1;
  size_t dest = pt_operand_node(pt, f, &in->dest);
  if (in->lhs.kind == IR_OPERAND_SYMBOL && in->lhs.name) {
    if (pt_is_local(pt, f, in->lhs.name)) {
      object = pt_object(pt, PT_LOCAL, in->lhs.name, f, k, in->location,
                         pt->once[f]);
    } else if (pt_function_index(pt, in->lhs.name) == PT_NONE) {
      object = pt_object(pt, PT_GLOBAL, in->lhs.name, f, k, in->location, 1);
    }
  } else {
    pt_edge(pt, pt_operand_node(pt, f, &in->lhs), dest);
  }
  pt_base(pt, dest, object);
}

static void pt_call(IRPointsTo *pt, size_t f, size_t k, IRInstruction *in,
                    unsigned char **loops) {
  size_t callee =
      in->op == IR_OP_CALL ? pt_function_index(pt, in->text) : PT_NONE;
  size_t dest = pt_operand_node(pt, f, &in->dest);
  if (in->op == IR_OP_NEW ||
      (in->text && ir_effects_name_is_allocator(in->text))) {
    if (!*loops) {
      *loops = pt_loop_marks(pt->program->functions[f]);
    }
    pt_base(pt, dest,
            pt_object(pt, PT_SITE, NULL, f, k, in->location,
                      pt->once[f] && *loops && !(*loops)[k]));
    for (size_t a = 0; a < in->argument_count; a++) {
      pt_content_copy(pt, f, &in->arguments[a], dest);
    }
    return;
  }
  if (callee != PT_NONE) {
    IRFunction *target = pt->program->functions[callee];
    for (size_t a = 0; a < in->argument_count; a++) {
      if (a < target->parameter_count && target->parameter_names[a]) {
        pt_edge(pt, pt_operand_node(pt, f, &in->arguments[a]),
                pt_local_node(pt, callee, target->parameter_names[a]));
      } else {
        pt_escape(pt, f, &in->arguments[a]);
      }
    }
    pt_edge(pt, pt->returns[callee], dest);
    return;
  }
  if (pt_library_call(pt, f, in, dest)) {
    return;
  }
  for (size_t a = 0; a < in->argument_count; a++) {
    pt_escape(pt, f, &in->arguments[a]);
  }
  pt_base(pt, dest, 0);
}

static void pt_join(IRPointsTo *pt, size_t f, const IRInstruction *in) {
  size_t dest = pt_operand_node(pt, f, &in->dest);
  pt_edge(pt, pt_operand_node(pt, f, &in->lhs), dest);
  pt_edge(pt, pt_operand_node(pt, f, &in->rhs), dest);
  for (size_t a = 0; a < in->argument_count; a++) {
    pt_edge(pt, pt_operand_node(pt, f, &in->arguments[a]), dest);
  }
}

static void pt_opaque_call(IRPointsTo *pt, size_t f, const IRInstruction *in) {
  pt_escape(pt, f, &in->lhs);
  for (size_t a = 0; a < in->argument_count; a++) {
    pt_escape(pt, f, &in->arguments[a]);
  }
  if (in->dest.name &&
      (in->dest.kind == IR_OPERAND_TEMP || in->dest.kind == IR_OPERAND_SYMBOL) &&
      in->op != IR_OP_GPU_LAUNCH) {
    pt_base(pt, pt_operand_node(pt, f, &in->dest), 0);
  }
}

static void pt_constraints(IRPointsTo *pt, size_t f) {
  IRFunction *fn = pt->program->functions[f];
  unsigned char *loops = NULL;
  for (size_t k = 0; k < fn->instruction_count; k++) {
    const IRInstruction *in = &fn->instructions[k];
    if (pt_defines_dest(in)) {
      pt_count_def(pt, f, &in->dest);
    }
  }
  if (pt->open[f]) {
    for (size_t p = 0; p < fn->parameter_count; p++) {
      if (fn->parameter_names[p]) {
        pt_base(pt, pt_local_node(pt, f, fn->parameter_names[p]), 0);
      }
    }
    pt_edge(pt, pt->returns[f], pt->escaped);
  }
  for (size_t k = 0; k < fn->instruction_count && !pt->failed; k++) {
    IRInstruction *in = &fn->instructions[k];
    size_t dest = PT_NONE;
    if (pt_merge_copy(pt, f, in)) {
      continue;
    }
    switch (in->op) {
    case IR_OP_ADDRESS_OF:
      pt_address_of(pt, f, k, in);
      break;
    case IR_OP_ASSIGN:
    case IR_OP_CAST:
    case IR_OP_UNARY:
      pt_edge(pt, pt_operand_node(pt, f, &in->lhs),
              pt_operand_node(pt, f, &in->dest));
      break;
    case IR_OP_BINARY:
    case IR_OP_ROTATE_ADD:
      if (in->op == IR_OP_ROTATE_ADD || !pt_is_compare(in->text)) {
        dest = pt_operand_node(pt, f, &in->dest);
        pt_edge(pt, pt_operand_node(pt, f, &in->lhs), dest);
        pt_edge(pt, pt_operand_node(pt, f, &in->rhs), dest);
      }
      break;
    case IR_OP_SELECT:
    case IR_OP_PHI:
      pt_join(pt, f, in);
      break;
    case IR_OP_LOAD:
      pt_load(pt, pt_operand_node(pt, f, &in->lhs),
              pt_operand_node(pt, f, &in->dest));
      break;
    case IR_OP_STORE:
      if (in->rhs.kind == IR_OPERAND_INT && in->rhs.int_value > 8) {
        pt_content_copy(pt, f, &in->lhs, pt_operand_node(pt, f, &in->dest));
      } else {
        pt_store(pt, pt_operand_node(pt, f, &in->dest),
                 pt_operand_node(pt, f, &in->lhs));
      }
      break;
    case IR_OP_NEW:
    case IR_OP_CALL:
      pt_call(pt, f, k, in, &loops);
      break;
    case IR_OP_RETURN:
      pt_edge(pt, pt_operand_node(pt, f, &in->lhs), pt->returns[f]);
      break;
    case IR_OP_CALL_INDIRECT:
    case IR_OP_GPU_LAUNCH:
    case IR_OP_INLINE_ASM:
      pt_opaque_call(pt, f, in);
      break;
    case IR_OP_MEMCPY_INLINE:
    case IR_OP_SIMD_COPY:
      pt_content_copy(pt, f, &in->lhs, pt_operand_node(pt, f, &in->dest));
      break;
    case IR_OP_ASM_RESULT:
    case IR_OP_ADDRESS_SPACE_ALLOC:
    case IR_OP_TILE:
      if (in->dest.name && (in->dest.kind == IR_OPERAND_TEMP ||
                            in->dest.kind == IR_OPERAND_SYMBOL)) {
        pt_base(pt, pt_operand_node(pt, f, &in->dest), 0);
      }
      break;
    default:
      break;
    }
  }
  free(loops);
}

static void pt_initializers(IRPointsTo *pt) {
  IRProgram *program = pt->program;
  SourceLocation none = {0, 0, NULL};
  for (size_t i = 0; i < program->module_symbol_count; i++) {
    const IRModuleSymbol *symbol = &program->module_symbols[i];
    if (!symbol->name) {
      continue;
    }
    if (symbol->init_symbol_ref &&
        pt_function_index(pt, symbol->init_symbol_ref) == PT_NONE) {
      pt_base(pt, pt_global_node(pt, symbol->name),
              pt_object(pt, PT_GLOBAL, symbol->init_symbol_ref, 0, 0, none, 1));
    }
    for (size_t r = 0; r < symbol->init_reloc_count; r++) {
      const char *target = symbol->init_relocs[r].symbol;
      if (target && pt_function_index(pt, target) == PT_NONE) {
        pt_base(pt, pt_global_node(pt, symbol->name),
                pt_object(pt, PT_GLOBAL, target, 0, 0, none, 1));
      }
    }
  }
}

static size_t *pt_topological_rank(IRPointsTo *pt) {
  size_t n = pt->node_count;
  size_t *rank = malloc((n ? n : 1) * sizeof(size_t));
  unsigned char *visited = calloc(n ? n : 1, 1);
  size_t *stack = malloc((n ? n : 1) * sizeof(size_t));
  size_t *next_edge = malloc((n ? n : 1) * sizeof(size_t));
  size_t finished = n;
  if (!rank || !visited || !stack || !next_edge) {
    free(rank);
    free(visited);
    free(stack);
    free(next_edge);
    return NULL;
  }
  for (size_t root = 0; root < n; root++) {
    size_t depth = 0;
    if (visited[root]) {
      continue;
    }
    visited[root] = 1;
    stack[depth] = root;
    next_edge[depth++] = 0;
    while (depth) {
      size_t node = stack[depth - 1];
      if (next_edge[depth - 1] < pt->copy[node].n) {
        size_t to = pt->copy[node].v[next_edge[depth - 1]++];
        if (!visited[to]) {
          visited[to] = 1;
          stack[depth] = to;
          next_edge[depth++] = 0;
        }
        continue;
      }
      rank[node] = --finished;
      depth--;
    }
  }
  free(visited);
  free(stack);
  free(next_edge);
  return rank;
}

static void pt_solve(IRPointsTo *pt) {
  size_t n = pt->node_count;
  size_t *rank = pt_topological_rank(pt);
  pt->heap_now = malloc((n ? n : 1) * sizeof(size_t));
  pt->heap_next = malloc((n ? n : 1) * sizeof(size_t));
  if (!rank || !pt->heap_now || !pt->heap_next) {
    free(rank);
    pt->failed = 1;
    return;
  }
  pt->rank = rank;
  for (size_t i = 0; i < pt->work_count; i++) {
    pt_heap_push(pt, pt->heap_now, &pt->now_count, pt->work[i]);
  }
  pt->work_count = 0;
  while ((pt->now_count || pt->next_count) && !pt->failed) {
    if (!pt->now_count) {
      size_t *swap = pt->heap_now;
      pt->heap_now = pt->heap_next;
      pt->heap_next = swap;
      pt->now_count = pt->next_count;
      pt->next_count = 0;
    }
    size_t node = pt_heap_pop(pt, pt->heap_now, &pt->now_count);
    pt->current_rank = pt->rank[node];
    pt->queued[node] = 0;
    PtSet delta = pt->pending[node];
    memset(&pt->pending[node], 0, sizeof(PtSet));
    for (uint32_t c = 0; c < delta.n && !pt->failed; c++) {
      for (uint64_t w = delta.bits[c]; w; w &= w - 1) {
        int object = (int)(delta.base[c] * 64 + (uint32_t)__builtin_ctzll(w));
        size_t loaded = pt_load_content(pt, object);
        size_t stored = pt->objects[object].content;
        for (size_t l = 0; l < pt->loads[node].n; l++) {
          pt_edge(pt, loaded, pt->loads[node].v[l]);
        }
        for (size_t s = 0; s < pt->stores[node].n; s++) {
          pt_edge(pt, pt->stores[node].v[s], stored);
        }
      }
    }
    for (size_t c = 0; c < pt->copy[node].n && !pt->failed; c++) {
      pt_add(pt, pt->copy[node].v[c], &delta);
    }
    pt_set_free(&delta);
  }
}

static long pt_param_of(IRPointsTo *pt, size_t f, const IROperand *o) {
  if (!o || !o->name) {
    return -1;
  }
  if (o->kind == IR_OPERAND_TEMP) {
    return pt_temp_origin(pt, f, o);
  }
  if (o->kind != IR_OPERAND_SYMBOL) {
    return -1;
  }
  size_t found = pt_map_get(&pt->params, f + 1, o->name);
  return found == PT_NONE ? -1 : (long)found;
}

static int pt_carries_address(IRPointsTo *pt, size_t f, const IROperand *o) {
  size_t node = pt_operand_lookup(pt, f, o);
  return node != PT_NONE && pt->pts[node].n > 0;
}

static void pt_unstable(IRPointsTo *pt, size_t f, const char *name) {
  if (pt_map_get(&pt->params, f + 1, name) != PT_NONE &&
      !pt_map_put(&pt->unstable, f + 1, name, 1)) {
    pt->failed = 1;
  }
}

static void pt_origins(IRPointsTo *pt, size_t f) {
  const IRFunction *fn = pt->program->functions[f];
  for (size_t k = 0; k < fn->instruction_count && !pt->failed; k++) {
    const IRInstruction *in = &fn->instructions[k];
    long origin = -1;
    if (in->op == IR_OP_DECLARE_LOCAL && in->dest.name) {
      pt_unstable(pt, f, in->dest.name);
      continue;
    }
    if (in->op == IR_OP_ADDRESS_OF && in->lhs.kind == IR_OPERAND_SYMBOL &&
        in->lhs.name) {
      pt_unstable(pt, f, in->lhs.name);
    }
    if (in->op == IR_OP_ASSIGN || in->op == IR_OP_CAST) {
      origin = pt_param_of(pt, f, &in->lhs);
    } else if (in->op == IR_OP_BINARY && in->text &&
               (strcmp(in->text, "+") == 0 || strcmp(in->text, "-") == 0)) {
      if (!pt_carries_address(pt, f, &in->rhs)) {
        origin = pt_param_of(pt, f, &in->lhs);
      } else if (in->text[0] == '+' && !pt_carries_address(pt, f, &in->lhs)) {
        origin = pt_param_of(pt, f, &in->rhs);
      }
    }
    if (pt_defines_dest(in)) {
      if (origin >= 0 && pt_defs(pt, f, &in->dest) == 1) {
        pt_set_origin(pt, f, &in->dest, origin);
      }
    } else if (ir_instruction_writes_symbol(in)) {
      size_t param = pt_map_get(&pt->params, f + 1, in->dest.name);
      if (param != PT_NONE && origin != (long)param) {
        pt_unstable(pt, f, in->dest.name);
      }
    }
  }
}

IRPointsTo *ir_points_to_build(IRProgram *program) {
  IRPointsTo *pt = calloc(1, sizeof(IRPointsTo));
  SourceLocation none = {0, 0, NULL};
  if (!pt || !program) {
    free(pt);
    return NULL;
  }
  pt->program = program;
  for (size_t f = 0; f < program->function_count; f++) {
    IRFunction *fn = program->functions[f];
    if (!fn || !fn->name) {
      continue;
    }
    pt_map_put(&pt->functions, 0, fn->name, f);
    for (size_t p = 0; p < fn->parameter_count; p++) {
      if (fn->parameter_names[p]) {
        pt_map_put(&pt->locals_seen, f + 1, fn->parameter_names[p], 1);
        pt_map_put(&pt->params, f + 1, fn->parameter_names[p], p);
      }
    }
    for (size_t k = 0; k < fn->instruction_count; k++) {
      const IRInstruction *in = &fn->instructions[k];
      if (in->op == IR_OP_DECLARE_LOCAL && in->dest.name) {
        pt_map_put(&pt->locals_seen, f + 1, in->dest.name, 1);
      }
    }
  }
  pt->returns = calloc(program->function_count ? program->function_count : 1,
                       sizeof(size_t));
  if (!pt->returns) {
    ir_points_to_free(pt);
    return NULL;
  }
  pt_new_object(pt, PT_UNKNOWN, "unknown", 0, 0, none, 0);
  pt->escaped = pt->objects[0].content;
  pt->unknown_source = pt_new_node(pt);
  pt_base(pt, pt->unknown_source, 0);
  pt_base(pt, pt->escaped, 0);
  pt_load(pt, pt->escaped, pt->escaped);
  pt_store(pt, pt->escaped, pt->unknown_source);
  for (size_t f = 0; f < program->function_count; f++) {
    pt->returns[f] = pt_new_node(pt);
  }
  pt_index_temps(pt);
  pt_count_runs(pt);
  for (size_t f = 0; f < program->function_count && !pt->failed; f++) {
    if (program->functions[f]) {
      pt_constraints(pt, f);
    }
  }
  pt_initializers(pt);
  pt_solve(pt);
  for (size_t f = 0; f < program->function_count && !pt->failed; f++) {
    if (program->functions[f]) {
      pt_origins(pt, f);
    }
  }
  if (pt->failed) {
    ir_points_to_free(pt);
    return NULL;
  }
  return pt;
}

void ir_points_to_free(IRPointsTo *pt) {
  if (!pt) {
    return;
  }
  for (size_t i = 0; i < pt->node_count; i++) {
    pt_set_free(&pt->pts[i]);
    pt_set_free(&pt->pending[i]);
    free(pt->copy[i].v);
    free(pt->loads[i].v);
    free(pt->stores[i].v);
  }
  for (size_t i = 0; i < pt->object_count; i++) {
    free(pt->objects[i].display);
  }
  free(pt->pts);
  free(pt->pending);
  free(pt->copy);
  free(pt->loads);
  free(pt->stores);
  free(pt->objects);
  free(pt->returns);
  free(pt->once);
  free(pt->open);
  free(pt->work);
  free(pt->rank);
  free(pt->heap_now);
  free(pt->heap_next);
  free(pt->queued);
  free(pt->out);
  free(pt->temp_lo);
  free(pt->temp_span);
  free(pt->temp_off);
  free(pt->temp_node);
  free(pt->temp_defs);
  free(pt->temp_origin);
  pt_map_free(&pt->nodes);
  pt_map_free(&pt->globals);
  pt_map_free(&pt->locals_seen);
  pt_map_free(&pt->local_objects);
  pt_map_free(&pt->site_objects);
  pt_map_free(&pt->functions);
  pt_map_free(&pt->params);
  pt_map_free(&pt->defs);
  pt_map_free(&pt->origin);
  pt_map_free(&pt->unstable);
  free(pt);
}

static size_t pt_targets(IRPointsTo *pt, size_t node, const int **objects,
                         int *exact) {
  if (node == PT_NONE) {
    return 0;
  }
  const PtSet *set = &pt->pts[node];
  size_t count = pt_set_count(set);
  if (count > pt->out_cap) {
    int *grown = realloc(pt->out, count * sizeof(int));
    if (!grown) {
      return 0;
    }
    pt->out = grown;
    pt->out_cap = count;
  }
  size_t at = 0;
  for (uint32_t c = 0; c < set->n; c++) {
    for (uint64_t w = set->bits[c]; w; w &= w - 1) {
      pt->out[at++] = (int)(set->base[c] * 64 + (uint32_t)__builtin_ctzll(w));
    }
  }
  *objects = pt->out;
  *exact = count == 1 && pt->out[0] != 0 && pt->objects[pt->out[0]].unique;
  return count;
}

size_t ir_points_to_store_targets(IRPointsTo *pt, size_t function_index,
                                  size_t instruction, const int **objects,
                                  int *exact) {
  *objects = NULL;
  *exact = 0;
  if (!pt || function_index >= pt->program->function_count) {
    return 0;
  }
  const IRFunction *fn = pt->program->functions[function_index];
  if (!fn || instruction >= fn->instruction_count ||
      fn->instructions[instruction].op != IR_OP_STORE) {
    return 0;
  }
  return pt_targets(
      pt,
      pt_operand_lookup(pt, function_index,
                        &fn->instructions[instruction].dest),
      objects, exact);
}

size_t ir_points_to_operand_targets(IRPointsTo *pt, size_t function_index,
                                    const IROperand *operand,
                                    const int **objects, int *exact) {
  *objects = NULL;
  *exact = 0;
  if (!pt || function_index >= pt->program->function_count || !operand) {
    return 0;
  }
  return pt_targets(pt, pt_operand_lookup(pt, function_index, operand),
                    objects, exact);
}

long ir_points_to_operand_param(IRPointsTo *pt, size_t function_index,
                                const IROperand *operand) {
  if (!pt || function_index >= pt->program->function_count) {
    return -1;
  }
  const IRFunction *fn = pt->program->functions[function_index];
  long param = pt_param_of(pt, function_index, operand);
  if (param < 0 || !fn || (size_t)param >= fn->parameter_count ||
      pt_map_get(&pt->unstable, function_index + 1,
                 fn->parameter_names[param]) != PT_NONE) {
    return -1;
  }
  return param;
}

int ir_points_to_function_is_open(const IRPointsTo *pt,
                                  size_t function_index) {
  return !pt || function_index >= pt->program->function_count ||
         pt->open[function_index];
}

int ir_points_to_object_is_unknown(const IRPointsTo *pt, int object) {
  return !pt || object <= 0 || (size_t)object >= pt->object_count;
}

const char *ir_points_to_object_name(IRPointsTo *pt, int object) {
  if (ir_points_to_object_is_unknown(pt, object)) {
    return "memory the compiler cannot name";
  }
  PtObject *o = &pt->objects[object];
  if (o->display) {
    return o->display;
  }
  char text[640];
  if (o->kind == PT_GLOBAL) {
    snprintf(text, sizeof(text), "%s", o->name);
  } else if (o->kind == PT_LOCAL) {
    const IRFunction *fn = pt->program->functions[o->fn];
    snprintf(text, sizeof(text), "%s of %s", o->name,
             fn && fn->name ? fn->name : "?");
  } else {
    const char *holder = NULL;
    size_t holders = 0;
    for (size_t i = 0; i < pt->globals.cap; i++) {
      const PtSlot *slot = &pt->globals.slots[i];
      if (slot->used && slot->scope == 0 && slot->value < pt->node_count &&
          pt_set_has(&pt->pts[slot->value], object)) {
        holder = holders == 0 ? slot->name : holder;
        holders++;
      }
    }
    if (holders == 1) {
      snprintf(text, sizeof(text), "*%s", holder);
    } else {
      const IRFunction *fn = pt->program->functions[o->fn];
      snprintf(text, sizeof(text), "the block %s allocates at line %zu",
               fn && fn->name ? fn->name : "?", o->where.line);
    }
  }
  o->display = mettle_strdup(text);
  return o->display ? o->display : "?";
}
