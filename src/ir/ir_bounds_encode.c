#include "../common.h"
#include "ir_bounds_internal.h"
#include "ir_smt.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_COUNTERS 8u
#define ENC_LINKS 16u
#define LOOP_SPELL 64u

typedef struct {
  const char *name;
  int size;
  int is_unsigned;
  int is_float;
  int declared;
  int parameter;
  int addressed;
  int escaped;
  int object;
  int crosses;
  size_t origin;
  size_t block;
  size_t write_count;
  size_t declared_at;
  size_t last_read;
} Var;

typedef struct {
  int object;
  int size;
  long long offset;
  BoundsValue value;
  SmtTerm at;
} Cell;

#define SYMBOLIC_OFFSET 0x7fffffffffffffffll

typedef struct {
  Cell *items;
  size_t count;
  size_t cap;
} Cells;

typedef struct {
  int object;
  SmtTerm freed;
  SmtTerm written;
  SmtTerm touched;
  SmtTerm live;
  SmtTerm escaped;
  SourceLocation freed_at;
} Status;

typedef struct {
  Status *items;
  size_t count;
  size_t cap;
} Statuses;

typedef struct Edge {
  size_t target;
  size_t from;
  SmtTerm reach;
  size_t *ids;
  size_t value_count;
  BoundsValue *values;
  Cells cells;
  Statuses status;
  SmtTerm *tested;
  size_t tested_count;
  struct Edge *next;
} Edge;

typedef struct {
  int object;
  SmtTerm reach;
  SourceLocation at;
} Latched;

typedef struct {
  size_t var;
  BoundsValue value;
  BoundsValue entry;
  SmtTerm cond;
  SmtTerm earlier;
  int object;
  long long offset;
  int size;
} LoopSet;

typedef struct {
  size_t end;
  size_t test;
  size_t id;
  size_t header;
  int floor;
  size_t use_floor;
  size_t exit_floor;
  Statuses entry;
  Latched *latched;
  size_t latched_count;
  Cells held;
  unsigned char *written;
  size_t written_count;
  int parallel;
  uint32_t term_floor;
  unsigned char *killed_kind;
  int *killed_what;
  size_t killed_count;
  size_t killed_cap;
  struct Edge *latches;
  LoopSet *sets;
  size_t set_count;
  BoundsValue *start;
  SmtTerm *havoc;
  size_t start_count;
} Here;

enum { KILL_SHARED, KILL_ALL, KILL_SAME, KILL_ALIAS };

typedef struct {
  size_t loop;
  int object;
  SmtTerm offset;
  long long width;
  int write;
  SmtTerm reach;
  SourceLocation at;
} Touch;

typedef struct {
  int object;
  int kind;
  SmtTerm reach;
  SourceLocation location;
  const char *what;
} LoopUse;

typedef struct {
  size_t var;
  long long step;
  BoundsValue entry;
  BoundsValue value;
} Counter;

typedef struct {
  Counter items[MAX_COUNTERS];
  size_t count;
} Counters;

typedef struct {
  int ready;
  unsigned char *written;
  size_t written_count;
  int changes;
  int *targets;
  long long *spans;
  size_t target_count;
  Counters counters;
  int region_changes;
} LoopFacts;

typedef struct {
  BoundsFunction *out;
  SmtCtx *ctx;
  const IRFunction *fn;
  const IRInstruction *insns;
  size_t count;
  Var *vars;
  size_t var_count;
  size_t var_cap;
  size_t *buckets;
  size_t bucket_count;
  size_t *crossing;
  size_t crossing_count;
  SmtTerm probe;
  size_t *suspects;
  size_t suspect_count;
  size_t suspect_cap;
  size_t *span_lo;
  size_t *span_hi;
  size_t *span_start;
  size_t *span_items;
  size_t *target;
  size_t *loop_end;
  size_t *definition;
  BoundsValue *values;
  Cells cells;
  Statuses status;
  SmtTerm *tested;
  size_t tested_count;
  size_t tested_cap;
  LoopUse *uses;
  size_t use_count;
  size_t use_cap;
  SmtTerm *function_terms;
  const char **function_names;
  size_t function_count;
  Touch *touches;
  size_t touch_count;
  size_t touch_cap;
  int parallel_next;
  Edge **exits;
  size_t exit_count;
  size_t exit_cap;
  Edge **edges;
  SmtTerm reach;
  SmtTerm trap;
  Here *here;
  size_t here_count;
  size_t here_cap;
  size_t active;
  size_t pc;
  SourceLocation marked;
  int quiet;
  int havocking;
  int replaying;
  int exact_write;
  int wrote;
  const BoundsSummary *entry_owner;
  SmtTerm *entry_values;
  size_t replay_end;
  int failed;
  size_t *write_pcs;
  size_t *write_start;
  size_t indexed_vars;
  LoopFacts *loop_facts;
  SmtTerm link_maybe[ENC_LINKS];
  SmtTerm link_value[ENC_LINKS];
  size_t link_count;
} Enc;

static SmtTerm word(Enc *e, uint64_t v) { return smt_bv_u64(e->ctx, 64, v); }

static SmtTerm opaque(Enc *e, const char *prefix) {
  return smt_fresh(e->ctx, prefix, smt_bv_sort(e->ctx, 64));
}

static BoundsValue plain(SmtTerm t) {
  BoundsValue v = {BOUNDS_NO_OBJECT, t};
  return v;
}

static BoundsValue pointing(int object, SmtTerm offset) {
  BoundsValue v = {object, offset};
  return v;
}

static int same_value(BoundsValue a, BoundsValue b) {
  return a.object == b.object && a.term == b.term;
}

static int is_jump(const IRInstruction *insn) {
  return insn->op == IR_OP_JUMP || insn->op == IR_OP_BRANCH_ZERO ||
         insn->op == IR_OP_BRANCH_EQ;
}

static int is_name(const IROperand *op) {
  return (op->kind == IR_OPERAND_TEMP || op->kind == IR_OPERAND_SYMBOL) &&
         op->name;
}

static int is_marker(const IRInstruction *insn) {
  return insn->op == IR_OP_NOP && insn->text && insn->argument_count == 3u &&
         strncmp(insn->text, BOUNDS_MARKER_PREFIX,
                 strlen(BOUNDS_MARKER_PREFIX)) == 0;
}

static size_t var_id(Enc *e, const char *name) {
  if ((e->var_count + 1u) * 2u > e->bucket_count) {
    size_t grown = e->bucket_count ? e->bucket_count * 2u : 64u;
    size_t *buckets = calloc(grown, sizeof(size_t));
    for (size_t i = 0; i < e->var_count; i++) {
      size_t at = mettle_fnv1a_hash(e->vars[i].name) & (grown - 1u);
      while (buckets[at]) {
        at = (at + 1u) & (grown - 1u);
      }
      buckets[at] = i + 1u;
    }
    free(e->buckets);
    e->buckets = buckets;
    e->bucket_count = grown;
  }
  size_t at = mettle_fnv1a_hash(name) & (e->bucket_count - 1u);
  while (e->buckets[at]) {
    if (strcmp(e->vars[e->buckets[at] - 1u].name, name) == 0) {
      return e->buckets[at] - 1u;
    }
    at = (at + 1u) & (e->bucket_count - 1u);
  }
  if (e->var_count == e->var_cap) {
    e->var_cap = e->var_cap ? e->var_cap * 2u : 64u;
    e->vars = realloc(e->vars, e->var_cap * sizeof(Var));
    if (e->values) {
      e->values = realloc(e->values, e->var_cap * sizeof(BoundsValue));
    }
  }
  if (e->values) {
    e->values[e->var_count] = plain(0);
  }
  Var *v = &e->vars[e->var_count];
  memset(v, 0, sizeof(*v));
  v->name = name;
  v->object = BOUNDS_NO_OBJECT;
  v->block = (size_t)-1;
  e->buckets[at] = ++e->var_count;
  return e->var_count - 1u;
}

static int summary_visible(const Enc *e, const BoundsSummary *s) {
  return s && __atomic_load_n(&s->ready, __ATOMIC_ACQUIRE) &&
         s->order < e->out->order;
}

static size_t find_var(Enc *e, const char *name) {
  if (!e->bucket_count) {
    return (size_t)-1;
  }
  size_t at = mettle_fnv1a_hash(name) & (e->bucket_count - 1u);
  while (e->buckets[at]) {
    if (strcmp(e->vars[e->buckets[at] - 1u].name, name) == 0) {
      return e->buckets[at] - 1u;
    }
    at = (at + 1u) & (e->bucket_count - 1u);
  }
  return (size_t)-1;
}

static Var *var_of(Enc *e, const char *name) {
  size_t id = var_id(e, name);
  return &e->vars[id];
}

static void note_use(Enc *e, const IROperand *op, size_t block) {
  if (!is_name(op)) {
    return;
  }
  Var *v = var_of(e, op->name);
  if (v->block == (size_t)-1) {
    v->block = block;
  } else if (v->block != block) {
    v->crosses = 1;
  }
}

static int is_float_type(const char *type) {
  return type && (strcmp(type, "float32") == 0 || strcmp(type, "float64") == 0 ||
                  strcmp(type, "float16") == 0 ||
                  strcmp(type, "bfloat16") == 0);
}

static uint64_t aggregate_size(Enc *e, const char *type,
                               const MtlcType *known) {
  if (type && strcmp(type, "string") == 0) {
    return 16;
  }
  if (known && known->size > 0 &&
      (known->kind == MTLC_TYPE_STRUCT || known->kind == MTLC_TYPE_ARRAY ||
       known->kind == MTLC_TYPE_TAGGED_ENUM)) {
    return (uint64_t)known->size;
  }
  const MtlcType *named =
      type ? ir_program_lookup_type(e->out->program, type) : NULL;
  if (named && named->size > 0 &&
      (named->kind == MTLC_TYPE_STRUCT || named->kind == MTLC_TYPE_ARRAY ||
       named->kind == MTLC_TYPE_TAGGED_ENUM)) {
    return (uint64_t)named->size;
  }
  const char *open = type ? strchr(type, '[') : NULL;
  if (!open || open == type || open[1] == ']') {
    return 0;
  }
  char element[64];
  size_t length = (size_t)(open - type);
  int size = 0, is_unsigned = 0;
  if (length >= sizeof(element)) {
    return 0;
  }
  memcpy(element, type, length);
  element[length] = '\0';
  if (strcmp(element, "float32") == 0) {
    size = 4;
  } else if (strcmp(element, "float64") == 0) {
    size = 8;
  } else if (!ir_smt_parse_scalar(element, &size, &is_unsigned)) {
    const MtlcType *inner = ir_program_lookup_type(e->out->program, element);
    size = inner ? (int)inner->size : 0;
  }
  uint64_t total = (uint64_t)size;
  while (*open == '[') {
    char *end = NULL;
    unsigned long long n = strtoull(open + 1, &end, 10);
    if (!end || *end != ']' || n == 0) {
      return 0;
    }
    total *= n;
    open = end + 1;
  }
  return *open == '\0' ? total : 0;
}

static int add_object(Enc *e, int kind, SmtTerm size, const char *name) {
  BoundsFunction *f = e->out;
  f->objects = bounds_room(f->objects, f->object_count, sizeof(BoundsObject));
  BoundsObject *o = &f->objects[f->object_count];
  memset(o, 0, sizeof(*o));
  o->kind = kind;
  o->size = size;
  o->name = name;
  o->argument = -1;
  o->parent = BOUNDS_NO_OBJECT;
  o->was = BOUNDS_NO_OBJECT;
  return (int)f->object_count++;
}

static int path_of(Enc *e, int object, BoundsPath *out) {
  long long offsets[BOUNDS_PATH_DEPTH];
  int depth = 0, at = object;
  const BoundsObject *objects = e->out->objects;
  while (at != BOUNDS_NO_OBJECT && objects[at].kind == BOUNDS_DEREF) {
    if (depth == BOUNDS_PATH_DEPTH || objects[at].rewritten) {
      return 0;
    }
    offsets[depth++] = objects[at].offset;
    at = objects[at].parent;
  }
  if (at == BOUNDS_NO_OBJECT) {
    return 0;
  }
  memset(out, 0, sizeof(*out));
  if (objects[at].kind == BOUNDS_PARAMETER) {
    out->parameter = (int)objects[at].parameter;
  } else if (objects[at].kind == BOUNDS_LOCAL && objects[at].argument >= 0 &&
             depth > 0) {
    out->parameter = objects[at].argument;
  } else if (objects[at].kind == BOUNDS_GLOBAL && depth > 0 &&
             objects[at].name) {
    out->parameter = -1;
    out->global = objects[at].name;
  } else {
    return 0;
  }
  out->depth = depth;
  for (int i = 0; i < depth; i++) {
    out->offset[i] = offsets[depth - 1 - i];
  }
  return 1;
}

static int same_path(const BoundsPath *a, const BoundsPath *b) {
  if (a->parameter != b->parameter || a->depth != b->depth) {
    return 0;
  }
  if (a->parameter < 0 && strcmp(a->global, b->global) != 0) {
    return 0;
  }
  for (int i = 0; i < a->depth; i++) {
    if (a->offset[i] != b->offset[i]) {
      return 0;
    }
  }
  return 1;
}

static BoundsPathEvent *record_event(Enc *e, int uses, int object,
                                     SmtTerm reach) {
  BoundsPath path;
  if (e->quiet || e->replaying || !path_of(e, object, &path)) {
    return NULL;
  }
  BoundsFunction *f = e->out;
  BoundsPathEvent **list = uses ? &f->uses : &f->frees;
  size_t *count = uses ? &f->use_count : &f->free_count;
  for (size_t i = 0; i < *count; i++) {
    if (same_path(&(*list)[i].path, &path)) {
      (*list)[i].reach = smt_or(e->ctx, (*list)[i].reach, reach);
      return &(*list)[i];
    }
  }
  *list = bounds_room(*list, *count, sizeof(BoundsPathEvent));
  BoundsPathEvent *ev = &(*list)[(*count)++];
  memset(ev, 0, sizeof(*ev));
  ev->path = path;
  ev->reach = reach;
  ev->location = e->insns[e->pc].location;
  ev->function = e->fn->name;
  ev->at_known = -1;
  return ev;
}

static void record_free(Enc *e, BoundsValue p, SmtTerm reach) {
  BoundsPathEvent *ev = record_event(e, 0, p.object, reach);
  if (!ev) {
    return;
  }
  uint64_t words[4] = {0};
  int known = smt_term_is_const(e->ctx, p.term) &&
              smt_term_const_words(e->ctx, p.term, words);
  long long at = known ? (long long)words[0] : 0;
  if (ev->at_known == -1) {
    ev->at_known = known;
    ev->at = at;
  } else if (!known || !ev->at_known || ev->at != at) {
    ev->at_known = 0;
  }
}

static SmtTerm object_base(Enc *e, int object) {
  BoundsObject *o = &e->out->objects[object];
  if (!o->base) {
    SmtTerm base = opaque(e, "o:base");
    SmtTerm low = smt_mk2(e->ctx, SMT_K_BVULT, word(e, 65535), base);
    SmtTerm high = smt_mk2(e->ctx, SMT_K_BVULT, base, word(e, 1ull << 47));
    e->out->facts = smt_and(e->ctx, e->out->facts, smt_and(e->ctx, low, high));
    o->base = base;
  }
  return o->base;
}

static SmtTerm as_word(Enc *e, BoundsValue v) {
  if (v.object == BOUNDS_NO_OBJECT) {
    return v.term;
  }
  return smt_mk2(e->ctx, SMT_K_BVADD, object_base(e, v.object), v.term);
}

static size_t status_position(const Statuses *s, int object) {
  size_t low = 0, high = s->count;
  while (low < high) {
    size_t mid = (low + high) / 2u;
    if (s->items[mid].object < object) {
      low = mid + 1u;
    } else {
      high = mid;
    }
  }
  return low;
}

static Status *status_find(Enc *e, int object) {
  size_t at = status_position(&e->status, object);
  return at < e->status.count && e->status.items[at].object == object
             ? &e->status.items[at]
             : NULL;
}

static Status *status_of(Enc *e, int object) {
  Statuses *s = &e->status;
  size_t at = status_position(s, object);
  if (at < s->count && s->items[at].object == object) {
    return &s->items[at];
  }
  if (s->count == s->cap) {
    s->cap = s->cap ? s->cap * 2u : 16u;
    s->items = realloc(s->items, s->cap * sizeof(Status));
  }
  memmove(&s->items[at + 1u], &s->items[at], (s->count - at) * sizeof(Status));
  memset(&s->items[at], 0, sizeof(Status));
  s->items[at].object = object;
  s->count++;
  return &s->items[at];
}

static SmtTerm freed_of(Enc *e, int object) {
  const BoundsObject *o = &e->out->objects[object];
  if (o->kind == BOUNDS_UNION) {
    SmtTerm when = o->when;
    int either = o->either, or_else = o->or_else;
    return smt_ite(e->ctx, when, freed_of(e, either), freed_of(e, or_else));
  }
  const Status *s = status_find(e, object);
  return s && s->freed ? s->freed : smt_false(e->ctx);
}

static SmtTerm written_of(Enc *e, int object) {
  const BoundsObject *o = &e->out->objects[object];
  if (o->kind == BOUNDS_UNION) {
    SmtTerm when = o->when;
    int either = o->either, or_else = o->or_else;
    return smt_ite(e->ctx, when, written_of(e, either),
                   written_of(e, or_else));
  }
  const Status *s = status_find(e, object);
  return s && s->written ? s->written : smt_true(e->ctx);
}

static SmtTerm touched_of(Enc *e, int object) {
  const Status *s = status_find(e, object);
  return s && s->touched ? s->touched : smt_true(e->ctx);
}

static SourceLocation freed_where(Enc *e, int object) {
  const BoundsObject *o = &e->out->objects[object];
  if (o->kind == BOUNDS_UNION) {
    int or_else = o->or_else;
    SourceLocation at = freed_where(e, o->either);
    return at.line ? at : freed_where(e, or_else);
  }
  const Status *s = status_find(e, object);
  SourceLocation none;
  memset(&none, 0, sizeof(none));
  return s && s->freed ? s->freed_at : none;
}

static void free_under(Enc *e, int object, SmtTerm cond, SourceLocation at) {
  const BoundsObject *o = &e->out->objects[object];
  if (o->kind == BOUNDS_UNION) {
    SmtTerm when = o->when;
    int either = o->either, or_else = o->or_else;
    free_under(e, either, smt_and(e->ctx, cond, when), at);
    free_under(e, or_else, smt_and(e->ctx, cond, smt_not(e->ctx, when)), at);
    return;
  }
  if (cond == smt_false(e->ctx)) {
    return;
  }
  SmtTerm before = freed_of(e, object);
  Status *s = status_of(e, object);
  s->freed = smt_or(e->ctx, before, cond);
  if (before == smt_false(e->ctx)) {
    s->freed_at = at;
  }
}

static SmtTerm live_of(Enc *e, int object) {
  const Status *s = status_find(e, object);
  return s && s->live ? s->live : smt_false(e->ctx);
}

static SmtTerm escaped_of(Enc *e, int object) {
  const Status *s = status_find(e, object);
  return s && s->escaped ? s->escaped : smt_false(e->ctx);
}

static Statuses copy_status(const Statuses *from) {
  Statuses out;
  out.count = out.cap = from->count;
  out.items = malloc((from->count + 1u) * sizeof(Status));
  memcpy(out.items, from->items, from->count * sizeof(Status));
  return out;
}

static void mark_written(Enc *e, int object) {
  if (object != BOUNDS_NO_OBJECT &&
      e->out->objects[object].kind == BOUNDS_UNION) {
    int either = e->out->objects[object].either;
    int or_else = e->out->objects[object].or_else;
    mark_written(e, either);
    mark_written(e, or_else);
    return;
  }
  if (object != BOUNDS_NO_OBJECT && e->out->objects[object].unwritten &&
      written_of(e, object) != smt_true(e->ctx)) {
    Status *s = status_of(e, object);
    s->written = smt_true(e->ctx);
    s->touched = smt_true(e->ctx);
  }
}

static SmtTerm probe_byte(Enc *e) {
  if (!e->probe) {
    e->probe = smt_var(e->ctx, "u:byte", smt_bv_sort(e->ctx, 64));
  }
  return e->probe;
}

static SmtTerm field_class(Enc *e, SmtTerm at, long long stride,
                           long long width) {
  SmtCtx *ctx = e->ctx;
  SmtTerm from = smt_mk2(ctx, SMT_K_BVSUB, probe_byte(e), at);
  SmtTerm into =
      (stride & (stride - 1)) == 0
          ? smt_mk2(ctx, SMT_K_BVAND, from, smt_bv_i64(ctx, 64, stride - 1))
          : smt_mk2(ctx, SMT_K_BVSMOD, from, smt_bv_i64(ctx, 64, stride));
  return smt_mk2(ctx, SMT_K_BVULT, into, smt_bv_i64(ctx, 64, width));
}

static void mark_written_when(Enc *e, BoundsValue address, int size,
                              SmtTerm when);

static void mark_written_at(Enc *e, BoundsValue address, int size) {
  mark_written_when(e, address, size, 0);
}

static void mark_field_written(Enc *e, int object, SmtTerm at, long long stride,
                               long long width) {
  if (object == BOUNDS_NO_OBJECT ||
      e->out->objects[object].kind == BOUNDS_UNION) {
    mark_written(e, object);
    return;
  }
  SmtTerm before = written_of(e, object);
  if (!e->out->objects[object].unwritten || before == smt_true(e->ctx)) {
    return;
  }
  Status *s = status_of(e, object);
  s->written = smt_or(e->ctx, before, field_class(e, at, stride, width));
  s->touched = smt_true(e->ctx);
}

static void mark_written_when(Enc *e, BoundsValue address, int size,
                              SmtTerm when) {
  uint64_t words[4] = {0};
  int object = address.object;
  if (object == BOUNDS_NO_OBJECT ||
      e->out->objects[object].kind == BOUNDS_UNION || !address.term) {
    mark_written(e, object);
    return;
  }
  SmtTerm before = written_of(e, object);
  if (!e->out->objects[object].unwritten || before == smt_true(e->ctx)) {
    return;
  }
  SmtCtx *ctx = e->ctx;
  SmtTerm byte = probe_byte(e);
  SmtTerm low = address.term, high;
  if (smt_term_is_const(ctx, address.term) &&
      smt_term_const_words(ctx, address.term, words)) {
    low = smt_bv_u64(ctx, 64, words[0]);
    high = smt_bv_u64(ctx, 64, words[0] + (uint64_t)size);
  } else {
    high = smt_mk2(ctx, SMT_K_BVADD, address.term,
                   smt_bv_u64(ctx, 64, (uint64_t)size));
  }
  SmtTerm inside = smt_and(ctx, smt_mk2(ctx, SMT_K_BVULE, low, byte),
                           smt_mk2(ctx, SMT_K_BVULT, byte, high));
  if (when) {
    inside = smt_and(ctx, inside, when);
  }
  Status *s = status_of(e, object);
  s->written = smt_or(ctx, before, inside);
  s->touched = smt_true(ctx);
}

static void escape_into(Enc *e, int object, int global) {
  if (object != BOUNDS_NO_OBJECT &&
      e->out->objects[object].kind == BOUNDS_UNION) {
    int either = e->out->objects[object].either;
    int or_else = e->out->objects[object].or_else;
    escape_into(e, either, global);
    escape_into(e, or_else, global);
    return;
  }
  if (object == BOUNDS_NO_OBJECT || !e->out->objects[object].allocated) {
    return;
  }
  if (global) {
    e->out->objects[object].kept_by_global = 1;
  } else {
    e->out->objects[object].escaped_other = 1;
  }
  if (escaped_of(e, object) != smt_true(e->ctx)) {
    status_of(e, object)->escaped = smt_true(e->ctx);
  }
}

static void mark_escaped(Enc *e, int object) {
  escape_into(e, object, 0);
}

static void mark_all_unknown(Enc *e) {
  for (size_t i = 0; i < e->status.count; i++) {
    Status *s = &e->status.items[i];
    BoundsObject *o = &e->out->objects[s->object];
    if (o->unwritten) {
      s->written = smt_true(e->ctx);
    }
    if (o->allocated) {
      s->escaped = smt_true(e->ctx);
      o->escaped_other = 1;
    }
  }
}

static void globals_may_be_read(Enc *e) {
  for (size_t i = 0; i < e->out->object_count; i++) {
    if (e->out->objects[i].kept_by_global) {
      e->out->objects[i].escaped_other = 1;
    }
  }
}

static int declared_inside(Enc *e, int object, size_t header);

static void note_touch(Enc *e, BoundsValue address, long long width,
                       int write) {
  if (e->quiet || e->replaying || address.object == BOUNDS_NO_OBJECT || width <= 0 ||
      e->reach == smt_false(e->ctx)) {
    return;
  }
  for (size_t i = e->here_count; i > 0; i--) {
    const Here *h = &e->here[i - 1u];
    if (!h->parallel) {
      continue;
    }
    const BoundsObject *o = &e->out->objects[address.object];
    if (o->kind == BOUNDS_LITERAL || o->kind == BOUNDS_UNION ||
        (address.object >= h->floor && o->allocated) ||
        (o->kind == BOUNDS_LOCAL && declared_inside(e, address.object, h->header))) {
      return;
    }
    if (e->touch_count == e->touch_cap) {
      e->touch_cap = e->touch_cap ? e->touch_cap * 2u : 16u;
      e->touches = realloc(e->touches, e->touch_cap * sizeof(Touch));
    }
    Touch *t = &e->touches[e->touch_count++];
    t->loop = h->id;
    t->object = address.object;
    t->offset = address.term;
    t->width = width;
    t->write = write;
    t->reach = e->reach;
    t->at = e->insns[e->pc].location;
    return;
  }
}

static int cell_order(const Cell *a, int object, long long offset, SmtTerm at) {
  if (a->object != object) {
    return a->object < object ? -1 : 1;
  }
  if (a->offset != offset) {
    return a->offset < offset ? -1 : 1;
  }
  return a->at < at ? -1 : a->at > at;
}

static size_t cell_position(const Cells *c, int object, long long offset,
                            SmtTerm at) {
  size_t low = 0, high = c->count;
  while (low < high) {
    size_t mid = (low + high) / 2u;
    if (cell_order(&c->items[mid], object, offset, at) < 0) {
      low = mid + 1u;
    } else {
      high = mid;
    }
  }
  return low;
}

static void cell_insert(Cells *c, Cell cell) {
  size_t at = cell_position(c, cell.object, cell.offset, cell.at);
  if (c->count == c->cap) {
    c->cap = c->cap ? c->cap * 2u : 16u;
    c->items = realloc(c->items, c->cap * sizeof(Cell));
  }
  memmove(&c->items[at + 1u], &c->items[at], (c->count - at) * sizeof(Cell));
  c->items[at] = cell;
  c->count++;
}

static int dies_unless_private(Enc *e, int object, const void *context);
static int dies_always(Enc *e, int object, const void *context);
static int dies_by_alias(Enc *e, int object, const void *context);

static void forget_held(Enc *e, int (*dies)(Enc *, int, const void *),
                        const void *context) {
  int kind = dies == dies_unless_private ? KILL_SHARED
             : dies == dies_always       ? KILL_ALL
             : dies == dies_by_alias     ? KILL_ALIAS
                                         : KILL_SAME;
  int what = kind == KILL_SAME || kind == KILL_ALIAS ? *(const int *)context : 0;
  for (size_t i = 0; !e->havocking && !e->quiet && i < e->here_count; i++) {
    Here *h = &e->here[i];
    if (h->killed_count == h->killed_cap) {
      h->killed_cap = h->killed_cap ? h->killed_cap * 2u : 16u;
      h->killed_kind = realloc(h->killed_kind, h->killed_cap);
      h->killed_what = realloc(h->killed_what, h->killed_cap * sizeof(int));
    }
    h->killed_kind[h->killed_count] = (unsigned char)kind;
    h->killed_what[h->killed_count++] = what;
  }
  for (size_t i = 0; !e->havocking && i < e->here_count; i++) {
    Cells *held = &e->here[i].held;
    size_t kept = 0;
    for (size_t k = 0; k < held->count; k++) {
      if (!dies(e, held->items[k].object, context)) {
        held->items[kept++] = held->items[k];
      }
    }
    held->count = kept;
  }
}

static int dies_if_same(Enc *e, int object, const void *context);

static void kill_range(Enc *e, int object, long long offset, long long size) {
  forget_held(e, dies_if_same, &object);
  Cells *c = &e->cells;
  size_t kept = 0;
  for (size_t i = 0; i < c->count; i++) {
    const Cell *cell = &c->items[i];
    int hit = cell->object == object &&
              (cell->at || (cell->offset < offset + size &&
                            offset < cell->offset + cell->size));
    if (!hit) {
      c->items[kept++] = *cell;
    }
  }
  c->count = kept;
}

static void kill_objects(Enc *e, int (*dies)(Enc *, int, const void *),
                         const void *context) {
  forget_held(e, dies, context);
  Cells *c = &e->cells;
  size_t kept = 0;
  for (size_t i = 0; i < c->count; i++) {
    if (!dies(e, c->items[i].object, context)) {
      c->items[kept++] = c->items[i];
    }
  }
  c->count = kept;
}

static int dies_unless_private(Enc *e, int object, const void *context) {
  (void)context;
  const BoundsObject *o = &e->out->objects[object];
  return !o->is_private && o->kind != BOUNDS_LITERAL;
}

static int dies_always(Enc *e, int object, const void *context) {
  (void)e;
  (void)object;
  (void)context;
  return 1;
}

static int dies_if_same(Enc *e, int object, const void *context) {
  (void)e;
  return object == *(const int *)context;
}

static int dies_by_alias(Enc *e, int object, const void *context) {
  const BoundsObject *o = &e->out->objects[object];
  int stored = *(const int *)context;
  if (object == stored) {
    return 0;
  }
  return o->kind == BOUNDS_PARAMETER ||
         (o->kind == BOUNDS_GLOBAL &&
          e->out->objects[stored].kind == BOUNDS_PARAMETER);
}

static void forget_shared_memory(Enc *e) {
  kill_objects(e, dies_unless_private, NULL);
  for (size_t i = 0; i < e->status.count; i++) {
    Status *s = &e->status.items[i];
    if (e->out->objects[s->object].unwritten &&
        escaped_of(e, s->object) != smt_false(e->ctx)) {
      s->written = smt_true(e->ctx);
    }
  }
}

static SmtTerm entry_var(Enc *e, int object, long long offset, int size) {
  const BoundsObject *o = &e->out->objects[object];
  if (e->wrote || e->here_count || o->kind != BOUNDS_PARAMETER ||
      o->argument < 0) {
    return 0;
  }
  BoundsFunction *f = e->out;
  for (size_t i = 0; i < f->entry_count; i++) {
    const BoundsEntry *in = &f->entries[i];
    if (in->parameter == o->argument && in->offset == offset &&
        in->size == size) {
      return in->var;
    }
  }
  f->entries = bounds_room(f->entries, f->entry_count, sizeof(BoundsEntry));
  BoundsEntry *in = &f->entries[f->entry_count++];
  in->var = opaque(e, "p:entry");
  in->parameter = o->argument;
  in->offset = offset;
  in->size = size;
  return in->var;
}

static BoundsValue load_cell(Enc *e, BoundsValue address, int size,
                             int is_unsigned) {
  uint64_t words[4] = {0};
  int known = address.object != BOUNDS_NO_OBJECT &&
              smt_term_is_const(e->ctx, address.term) &&
              smt_term_const_words(e->ctx, address.term, words);
  int symbolic = address.object != BOUNDS_NO_OBJECT && !known;
  long long offset = known ? (long long)words[0] : SYMBOLIC_OFFSET;
  SmtTerm at = symbolic ? address.term : 0;
  if (known || symbolic) {
    size_t i = cell_position(&e->cells, address.object, offset, at);
    const Cell *cell = i < e->cells.count ? &e->cells.items[i] : NULL;
    if (cell && cell->object == address.object && cell->offset == offset &&
        cell->at == at && cell->size == size) {
      BoundsValue held = cell->value;
      return held.object == BOUNDS_NO_OBJECT
                 ? plain(ir_smt_narrow(e->ctx, held.term, size, is_unsigned))
                 : held;
    }
  }
  SmtTerm entry = known && size >= 1 && size <= 8
                      ? entry_var(e, address.object, offset, size)
                      : 0;
  BoundsValue fresh = plain(ir_smt_narrow(
      e->ctx, entry ? entry : opaque(e, "o:load"), size, is_unsigned));
  if (known && size == 8) {
    const BoundsObject *from = &e->out->objects[address.object];
    int depth = from->kind == BOUNDS_DEREF ? from->depth : 0;
    if (from->kind != BOUNDS_LITERAL && depth < BOUNDS_PATH_DEPTH) {
      int derived = add_object(e, BOUNDS_DEREF, 0, NULL);
      BoundsObject *o = &e->out->objects[derived];
      o->rewritten = e->out->objects[address.object].rewritten;
      o->parent = address.object;
      o->offset = offset;
      o->depth = depth + 1;
      o->base = fresh.term;
      if (e->here_count) {
        const Here *h = &e->here[e->here_count - 1u];
        size_t at = cell_position(&h->held, address.object, offset, 0);
        if (at < h->held.count && h->held.items[at].object == address.object &&
            h->held.items[at].offset == offset && !h->held.items[at].at) {
          o->was = h->held.items[at].value.object;
          o->was_loop = h->id;
        }
      }
      fresh = pointing(derived, word(e, 0));
    }
  }
  if (known) {
    e->havocking++;
    kill_range(e, address.object, offset, size);
    e->havocking--;
  }
  if (known || symbolic) {
    Cell cell = {address.object, size, offset, fresh, at};
    cell_insert(&e->cells, cell);
  }
  return fresh;
}

static void note_write(Enc *e, int object) {
  if (object == BOUNDS_NO_OBJECT ||
      (e->out->objects[object].kind != BOUNDS_LOCAL &&
       !(e->out->objects[object].kind == BOUNDS_HEAP &&
         e->out->objects[object].allocated))) {
    e->wrote = 1;
  }
  if (e->quiet) {
    return;
  }
  if (object == BOUNDS_NO_OBJECT) {
    e->out->writes_shared = 1;
    return;
  }
  const BoundsObject *o = &e->out->objects[object];
  if (o->kind == BOUNDS_UNION) {
    int or_else = o->or_else;
    note_write(e, o->either);
    note_write(e, or_else);
  } else if (o->argument >= 0) {
    e->out->writes_argument[o->argument] = 1;
    if (!e->exact_write || o->kind != BOUNDS_PARAMETER) {
      e->out->inexact_writes[o->argument] = 1;
    }
  } else if (o->kind == BOUNDS_GLOBAL && o->name) {
    BoundsFunction *f = e->out;
    for (size_t i = 0; i < f->written_global_count; i++) {
      if (strcmp(f->written_globals[i], o->name) == 0) {
        return;
      }
    }
    f->written_globals = realloc(f->written_globals,
                                 (f->written_global_count + 1u) *
                                     sizeof(const char *));
    f->written_globals[f->written_global_count++] = o->name;
  } else if (o->kind == BOUNDS_GLOBAL || o->kind == BOUNDS_DEREF) {
    e->out->writes_shared = 1;
  }
}

static int holds_privately(Enc *e, int object) {
  const BoundsObject *o = &e->out->objects[object];
  return o->kind == BOUNDS_LOCAL && o->is_private;
}

static void store_through(Enc *e, int object) {
  const BoundsObject *o = &e->out->objects[object];
  if (o->kind == BOUNDS_UNION) {
    int or_else = o->or_else;
    store_through(e, o->either);
    store_through(e, or_else);
    return;
  }
  if (o->kind == BOUNDS_DEREF) {
    forget_shared_memory(e);
    return;
  }
  kill_objects(e, dies_by_alias, &object);
  kill_objects(e, dies_if_same, &object);
}

static void settle_suspects(Enc *e, BoundsValue address) {
  for (size_t i = 0; i < e->suspect_count; i++) {
    BoundsSite *site = &e->out->sites[e->suspects[i]];
    if (site->object == address.object && site->index == address.term) {
      site->fault = smt_false(e->ctx);
    }
  }
}

static void note_dropped(Enc *e, int object);

static void store_cell(Enc *e, BoundsValue address, int size,
                       BoundsValue value) {
  uint64_t words[4] = {0};
  note_write(e, address.object);
  if (!e->quiet && address.object != BOUNDS_NO_OBJECT &&
      value.object != BOUNDS_NO_OBJECT &&
      e->out->objects[address.object].kind == BOUNDS_GLOBAL &&
      e->out->objects[value.object].kind != BOUNDS_PARAMETER) {
    e->out->writes_shared = 1;
  }
  int global = address.object != BOUNDS_NO_OBJECT &&
               e->out->objects[address.object].kind == BOUNDS_GLOBAL;
  if (address.object == BOUNDS_NO_OBJECT ||
      !holds_privately(e, address.object)) {
    escape_into(e, value.object, global);
  }
  mark_written_at(e, address, size);
  settle_suspects(e, address);
  if (address.object == BOUNDS_NO_OBJECT ||
      e->out->objects[address.object].kind >= BOUNDS_DEREF) {
    if (address.object == BOUNDS_NO_OBJECT) {
      forget_shared_memory(e);
    } else {
      store_through(e, address.object);
    }
    return;
  }
  kill_objects(e, dies_by_alias, &address.object);
  if (!smt_term_is_const(e->ctx, address.term) ||
      !smt_term_const_words(e->ctx, address.term, words)) {
    Cell cell = {address.object, size, SYMBOLIC_OFFSET, value, address.term};
    kill_objects(e, dies_if_same, &address.object);
    cell_insert(&e->cells, cell);
    return;
  }
  Cell cell = {address.object, size, (long long)words[0], value, 0};
  BoundsValue old = plain(0);
  size_t at = cell_position(&e->cells, address.object, cell.offset, 0);
  if (global && at < e->cells.count &&
      e->cells.items[at].object == address.object &&
      e->cells.items[at].offset == cell.offset && !e->cells.items[at].at) {
    old = e->cells.items[at].value;
  }
  kill_range(e, address.object, cell.offset, size);
  cell_insert(&e->cells, cell);
  if (old.object != BOUNDS_NO_OBJECT && old.object != value.object) {
    note_dropped(e, old.object);
  }
}

static void copy_cells(Enc *e, int to, BoundsValue from, uint64_t size) {
  uint64_t words[4] = {0};
  Cells held = {0};
  int known = from.object != BOUNDS_NO_OBJECT &&
              smt_term_is_const(e->ctx, from.term) &&
              smt_term_const_words(e->ctx, from.term, words);
  long long base = (long long)words[0];
  for (size_t i = 0; known && i < e->cells.count; i++) {
    Cell cell = e->cells.items[i];
    if (cell.object == from.object && !cell.at && cell.offset >= base &&
        cell.offset + cell.size <= base + (long long)size) {
      cell.object = to;
      cell.offset -= base;
      cell_insert(&held, cell);
    }
  }
  kill_objects(e, dies_if_same, &to);
  mark_written(e, to);
  for (size_t i = 0; i < held.count; i++) {
    if (!holds_privately(e, to)) {
      mark_escaped(e, held.items[i].value.object);
    }
    cell_insert(&e->cells, held.items[i]);
  }
  free(held.items);
}

static int copy_cells_at(Enc *e, BoundsValue to, BoundsValue from,
                         long long size) {
  uint64_t words[4] = {0};
  if (to.object == BOUNDS_NO_OBJECT || from.object == BOUNDS_NO_OBJECT ||
      e->out->objects[to.object].kind >= BOUNDS_DEREF ||
      !smt_term_is_const(e->ctx, to.term) ||
      !smt_term_const_words(e->ctx, to.term, words)) {
    return 0;
  }
  long long at = (long long)words[0];
  if (!smt_term_is_const(e->ctx, from.term) ||
      !smt_term_const_words(e->ctx, from.term, words)) {
    return 0;
  }
  long long base = (long long)words[0];
  Cells held = {0};
  for (size_t i = 0; i < e->cells.count; i++) {
    Cell cell = e->cells.items[i];
    if (cell.object == from.object && !cell.at && cell.offset >= base &&
        cell.offset + cell.size <= base + size) {
      cell.object = to.object;
      cell.offset = cell.offset - base + at;
      cell_insert(&held, cell);
    }
  }
  note_write(e, to.object);
  mark_written_at(e, to, (int)size);
  settle_suspects(e, to);
  kill_objects(e, dies_by_alias, &to.object);
  kill_range(e, to.object, at, (int)size);
  for (size_t i = 0; i < held.count; i++) {
    if (!holds_privately(e, to.object)) {
      mark_escaped(e, held.items[i].value.object);
    }
    cell_insert(&e->cells, held.items[i]);
  }
  free(held.items);
  return 1;
}

static void check_leak(Enc *e, int object, SmtTerm reach, const char *how);

static void note_dropped(Enc *e, int object) {
  if (e->quiet || !e->out->objects[object].allocated ||
      live_of(e, object) == smt_false(e->ctx)) {
    return;
  }
  for (size_t i = 0; i < e->var_count; i++) {
    const Var *v = &e->vars[i];
    if (e->values[i].object == object &&
        (v->declared || v->parameter || v->last_read > e->pc ||
         e->here_count)) {
      return;
    }
  }
  for (size_t i = 0; i < e->cells.count; i++) {
    if (e->cells.items[i].value.object == object) {
      return;
    }
  }
  check_leak(e, object, e->reach, "overwrite");
}

static void escape_held(Enc *e, int object) {
  if (object == BOUNDS_NO_OBJECT) {
    return;
  }
  mark_escaped(e, object);
  for (size_t i = 0; i < e->cells.count; i++) {
    if (e->cells.items[i].object == object) {
      mark_escaped(e, e->cells.items[i].value.object);
    }
  }
}


static int global_object(Enc *e, Var *v, const IRModuleSymbol **out) {
  const IRModuleSymbol *sym = ir_program_lookup_symbol(e->out->program, v->name);
  *out = sym;
  if (!sym || sym->kind != IR_MODSYM_VARIABLE || sym->is_extern ||
      !sym->type || sym->type->size == 0) {
    return BOUNDS_NO_OBJECT;
  }
  if (v->object == BOUNDS_NO_OBJECT) {
    v->object = add_object(e, BOUNDS_GLOBAL,
                           word(e, (uint64_t)sym->type->size), v->name);
  }
  return v->object;
}

static int scalar_shape(const MtlcType *t, int *size, int *is_unsigned) {
  switch (t->kind) {
  case MTLC_TYPE_INT8:
  case MTLC_TYPE_INT16:
  case MTLC_TYPE_INT32:
  case MTLC_TYPE_INT64:
  case MTLC_TYPE_ENUM:
    *is_unsigned = 0;
    break;
  case MTLC_TYPE_UINT8:
  case MTLC_TYPE_UINT16:
  case MTLC_TYPE_UINT32:
  case MTLC_TYPE_UINT64:
  case MTLC_TYPE_BOOL:
  case MTLC_TYPE_POINTER:
    *is_unsigned = 1;
    break;
  default:
    return 0;
  }
  *size = (int)t->size;
  return 1;
}

static BoundsSite *check_unwritten(Enc *e, BoundsValue address, int direct,
                                   SmtTerm when);

static BoundsValue read_symbol(Enc *e, size_t id, int is_symbol) {
  Var *v = &e->vars[id];
  if (is_symbol && !v->declared && !v->parameter) {
    const IRModuleSymbol *sym = NULL;
    int size = 0, is_unsigned = 0;
    int object = global_object(e, v, &sym);
    if (sym && sym->kind == IR_MODSYM_CONSTANT) {
      return plain(smt_bv_i64(e->ctx, 64, sym->const_value));
    }
    if (object == BOUNDS_NO_OBJECT) {
      return plain(opaque(e, "o:global"));
    }
    if (!scalar_shape(sym->type, &size, &is_unsigned)) {
      return pointing(object, word(e, 0));
    }
    note_touch(e, pointing(object, word(e, 0)), size, 0);
    return load_cell(e, pointing(object, word(e, 0)), size, is_unsigned);
  }
  if (v->object != BOUNDS_NO_OBJECT) {
    BoundsValue address = pointing(v->object, word(e, 0));
    if (!v->addressed || !v->size) {
      return address;
    }
    check_unwritten(e, address, 1, 0);
    return load_cell(e, address, v->size, v->is_unsigned);
  }
  if (!e->values[id].term) {
    e->values[id] = plain(ir_smt_narrow(e->ctx, opaque(e, "o:undefined"),
                                        v->size, v->is_unsigned));
  }
  return e->values[id];
}

static BoundsValue read_operand(Enc *e, const IROperand *op) {
  switch (op->kind) {
  case IR_OPERAND_INT:
    return plain(smt_bv_i64(e->ctx, 64, op->int_value));
  case IR_OPERAND_TEMP:
  case IR_OPERAND_SYMBOL:
    if (op->name) {
      return read_symbol(e, var_id(e, op->name),
                         op->kind == IR_OPERAND_SYMBOL);
    }
    break;
  case IR_OPERAND_STRING: {
    uint64_t length = (uint64_t)ir_operand_string_length(op);
    int bytes = add_object(e, BOUNDS_LITERAL, word(e, length + 1u), NULL);
    int record = add_object(e, BOUNDS_LITERAL, word(e, 16), NULL);
    Cell chars = {record, 8, 0, pointing(bytes, word(e, 0)), 0};
    Cell count = {record, 8, 8, plain(word(e, length)), 0};
    cell_insert(&e->cells, chars);
    cell_insert(&e->cells, count);
    return pointing(record, word(e, 0));
  }
  default:
    break;
  }
  return plain(opaque(e, "o:operand"));
}

static SmtTerm read_word(Enc *e, const IROperand *op) {
  return as_word(e, read_operand(e, op));
}

static void write_operand(Enc *e, const IROperand *dest, BoundsValue value) {
  if (!is_name(dest)) {
    return;
  }
  size_t id = var_id(e, dest->name);
  Var *v = &e->vars[id];
  int is_symbol = dest->kind == IR_OPERAND_SYMBOL;
  if (is_symbol && !v->declared && !v->parameter) {
    const IRModuleSymbol *sym = NULL;
    int size = 0, is_unsigned = 0;
    int object = global_object(e, v, &sym);
    note_write(e, object);
    if (object == BOUNDS_NO_OBJECT) {
      forget_shared_memory(e);
    } else if (scalar_shape(sym->type, &size, &is_unsigned)) {
      note_touch(e, pointing(object, word(e, 0)), size, 1);
      store_cell(e, pointing(object, word(e, 0)), size, value);
    } else {
      kill_objects(e, dies_if_same, &object);
    }
    return;
  }
  if (v->object != BOUNDS_NO_OBJECT) {
    if (v->addressed && v->size) {
      store_cell(e, pointing(v->object, word(e, 0)), v->size, value);
      return;
    }
    uint64_t words[4] = {0};
    SmtTerm size = e->out->objects[v->object].size;
    note_write(e, v->object);
    if (size && smt_term_const_words(e->ctx, size, words)) {
      copy_cells(e, v->object, value, words[0]);
    } else {
      kill_objects(e, dies_if_same, &v->object);
    }
    return;
  }
  if (value.object == BOUNDS_NO_OBJECT) {
    value.term = ir_smt_narrow(e->ctx, value.term, v->size, v->is_unsigned);
  }
  BoundsValue old = e->values[id];
  e->values[id] = value;
  if (v->declared && old.object != BOUNDS_NO_OBJECT &&
      old.object != value.object) {
    note_dropped(e, old.object);
  }
}

static SmtTerm nonzero(Enc *e, BoundsValue v) {
  if (v.object != BOUNDS_NO_OBJECT) {
    int kind = e->out->objects[v.object].kind;
    if (kind == BOUNDS_LOCAL || kind == BOUNDS_GLOBAL ||
        kind == BOUNDS_LITERAL) {
      return smt_true(e->ctx);
    }
  }
  return smt_not(e->ctx, smt_eq(e->ctx, as_word(e, v), word(e, 0)));
}

static SmtTerm bool_word(Enc *e, SmtTerm b) {
  return smt_ite(e->ctx, b, word(e, 1), word(e, 0));
}

static BoundsSite *add_site(Enc *e, SmtTerm index, SmtTerm extent,
                            uint64_t width) {
  BoundsFunction *f = e->out;
  if (f->site_count == f->site_cap) {
    f->site_cap = f->site_cap ? f->site_cap * 2u : 32u;
    f->sites = realloc(f->sites, f->site_cap * sizeof(BoundsSite));
  }
  BoundsSite *site = &f->sites[f->site_count++];
  memset(site, 0, sizeof(*site));
  site->reach = e->reach;
  site->trap = e->trap;
  site->index = index;
  site->extent = extent;
  site->width = width;
  site->object = BOUNDS_NO_OBJECT;
  site->function = e->fn->name;
  site->location = e->insns[e->pc].location;
  site->loop = e->active;
  return site;
}

static int inside_for_sure(Enc *e, SmtTerm offset, SmtTerm size, int width) {
  uint64_t o[4] = {0}, s[4] = {0};
  return smt_term_is_const(e->ctx, offset) && smt_term_is_const(e->ctx, size) &&
         smt_term_const_words(e->ctx, offset, o) &&
         smt_term_const_words(e->ctx, size, s) && o[0] < s[0] &&
         (uint64_t)width <= s[0] - o[0];
}

static void note_access(Enc *e, BoundsValue address, long long width,
                        int is_store) {
  if (e->quiet || e->replaying || address.object == BOUNDS_NO_OBJECT ||
      width <= 0) {
    return;
  }
  const BoundsObject *o = &e->out->objects[address.object];
  if (o->size && inside_for_sure(e, address.term, o->size, (int)width)) {
    return;
  }
  if (!o->size && o->kind != BOUNDS_PARAMETER) {
    return;
  }
  const SourceLocation *here = &e->insns[e->pc].location;
  if (o->kind != BOUNDS_PARAMETER && e->marked.line == here->line &&
      e->marked.column == here->column && e->marked.filename == here->filename) {
    return;
  }
  BoundsSite *site = add_site(e, address.term, o->size, (uint64_t)width);
  site->object = address.object;
  site->object_name = o->name;
  site->store = is_store;
}

static void note_span(Enc *e, BoundsValue address, BoundsValue length,
                      int is_store) {
  if (e->quiet || e->replaying || address.object == BOUNDS_NO_OBJECT ||
      length.object != BOUNDS_NO_OBJECT || !length.term) {
    return;
  }
  const BoundsObject *o = &e->out->objects[address.object];
  if (!o->size && o->kind != BOUNDS_PARAMETER) {
    return;
  }
  BoundsSite *site = add_site(e, address.term, o->size, 1u);
  site->length = as_word(e, length);
  site->object = address.object;
  site->object_name = o->name;
  site->store = is_store;
}

static void note_block_call(Enc *e, const char *name, const BoundsValue *args,
                            size_t count) {
  if (count != 3u) {
    return;
  }
  if (strcmp(name, "memcpy") == 0 || strcmp(name, "memmove") == 0) {
    note_span(e, args[0], args[2], 1);
    note_span(e, args[1], args[2], 0);
  } else if (strcmp(name, "memset") == 0) {
    note_span(e, args[0], args[2], 1);
  } else if (strcmp(name, "memcmp") == 0) {
    note_span(e, args[0], args[2], 0);
    note_span(e, args[1], args[2], 0);
  }
}

static BoundsSite *add_check(Enc *e, int kind, SmtTerm fault, int object) {
  if (e->quiet || !fault || fault == smt_false(e->ctx) ||
      e->reach == smt_false(e->ctx)) {
    return NULL;
  }
  if (e->replaying && kind != BOUNDS_CHECK_FREED_USE &&
      kind != BOUNDS_CHECK_DOUBLE_FREE && kind != BOUNDS_CHECK_NULL) {
    return NULL;
  }
  BoundsSite *site = add_site(e, 0, 0, 0);
  site->kind = kind;
  site->fault = fault;
  site->object = object;
  site->replayed = e->replaying;
  if (e->replaying && kind == BOUNDS_CHECK_FREED_USE) {
    site->text = "pass";
  }
  if (object != BOUNDS_NO_OBJECT) {
    site->object_name = e->out->objects[object].name;
  }
  return site;
}

static int tested_holds(const Enc *e, SmtTerm t) {
  for (size_t i = 0; i < e->tested_count; i++) {
    if (e->tested[i] == t) {
      return 1;
    }
  }
  return 0;
}

static void note_tested(Enc *e, BoundsValue v) {
  SmtTerm t = 0;
  if (v.object == BOUNDS_NO_OBJECT) {
    t = v.term;
  } else {
    int kind = e->out->objects[v.object].kind;
    if (kind == BOUNDS_PARAMETER || kind == BOUNDS_DEREF ||
        kind == BOUNDS_UNION) {
      t = object_base(e, v.object);
    } else if (e->out->objects[v.object].nullable) {
      t = e->out->objects[v.object].tested;
    }
  }
  if (e->quiet || !t || smt_term_is_const(e->ctx, t) || tested_holds(e, t)) {
    return;
  }
  if (e->tested_count == e->tested_cap) {
    e->tested_cap = e->tested_cap ? e->tested_cap * 2u : 16u;
    e->tested = realloc(e->tested, e->tested_cap * sizeof(SmtTerm));
  }
  e->tested[e->tested_count++] = t;
}

static int null_armed(Enc *e, SmtTerm t) {
  uint64_t words[4] = {0};
  if (smt_term_is_const(e->ctx, t)) {
    return smt_term_const_words(e->ctx, t, words) && words[0] < 4096u;
  }
  if (smt_term_kind(e->ctx, t) == SMT_K_ITE) {
    return null_armed(e, smt_term_arg(e->ctx, t, 1)) ||
           null_armed(e, smt_term_arg(e->ctx, t, 2));
  }
  return 0;
}

static SmtTerm without_offset(Enc *e, SmtTerm t) {
  if (smt_term_kind(e->ctx, t) == SMT_K_BVADD && smt_term_nargs(e->ctx, t) == 2u) {
    SmtTerm a = smt_term_arg(e->ctx, t, 0), b = smt_term_arg(e->ctx, t, 1);
    if (smt_term_is_const(e->ctx, b)) {
      return a;
    }
    if (smt_term_is_const(e->ctx, a)) {
      return b;
    }
  }
  return t;
}

static SmtTerm armed_null(Enc *e, SmtTerm t) {
  uint64_t words[4] = {0};
  if (smt_term_is_const(e->ctx, t)) {
    return smt_term_const_words(e->ctx, t, words) && words[0] < 4096u
               ? smt_true(e->ctx)
               : smt_false(e->ctx);
  }
  if (smt_term_kind(e->ctx, t) == SMT_K_ITE) {
    return smt_ite(e->ctx, smt_term_arg(e->ctx, t, 0),
                   armed_null(e, smt_term_arg(e->ctx, t, 1)),
                   armed_null(e, smt_term_arg(e->ctx, t, 2)));
  }
  if (tested_holds(e, t)) {
    return smt_eq(e->ctx, t, word(e, 0));
  }
  return smt_false(e->ctx);
}

static SmtTerm null_fault(Enc *e, BoundsValue address) {
  SmtTerm base;
  if (address.object != BOUNDS_NO_OBJECT) {
    int kind = e->out->objects[address.object].kind;
    if (kind != BOUNDS_PARAMETER && kind != BOUNDS_DEREF &&
        kind != BOUNDS_UNION) {
      return 0;
    }
    base = object_base(e, address.object);
    if (!tested_holds(e, base) && !null_armed(e, base)) {
      return 0;
    }
  } else {
    uint64_t words[4] = {0};
    if (address.term && smt_term_is_const(e->ctx, address.term) &&
        smt_term_const_words(e->ctx, address.term, words) && words[0] < 4096u) {
      return smt_true(e->ctx);
    }
    base = without_offset(e, address.term);
    if (!tested_holds(e, base) && !null_armed(e, base)) {
      return 0;
    }
  }
  if (tested_holds(e, base)) {
    return smt_eq(e->ctx, base, word(e, 0));
  }
  return armed_null(e, base);
}

static void note_loop_use(Enc *e, int object, int kind, const char *what);

static BoundsSite *check_unchecked(Enc *e, BoundsValue address,
                                   const char *verb) {
  if (address.object == BOUNDS_NO_OBJECT) {
    return NULL;
  }
  BoundsObject *o = &e->out->objects[address.object];
  if (e->replaying || o->kind != BOUNDS_HEAP || o->nullable != 1 ||
      tested_holds(e, o->tested)) {
    return NULL;
  }
  BoundsSite *site =
      add_check(e, BOUNDS_CHECK_NULL,
                smt_fresh(e->ctx, "c:exhausted", smt_bool_sort(e->ctx)),
                address.object);
  if (site) {
    o = &e->out->objects[address.object];
    o->nullable = 2;
    site->what = verb;
    site->origin = o->location;
    site->allocator = o->allocator;
  }
  return site;
}

static BoundsSite *check_unwritten(Enc *e, BoundsValue address, int direct,
                                   SmtTerm when) {
  const BoundsObject *o = &e->out->objects[address.object];
  SmtTerm written = written_of(e, address.object);
  if (!o->unwritten || written == smt_true(e->ctx)) {
    return NULL;
  }
  SmtTerm byte = probe_byte(e);
  SmtTerm here = smt_subst(e->ctx, written, 1, &byte, &address.term);
  SmtTerm fault = smt_not(e->ctx, here);
  if (when) {
    fault = smt_and(e->ctx, fault, when);
  }
  if (o->size) {
    fault = smt_and(e->ctx, fault,
                    smt_mk2(e->ctx, SMT_K_BVULT, address.term, o->size));
  }
  int scalar = o->scalar && direct;
  if (!o->allocated && !scalar) {
    fault = smt_and(e->ctx, fault, touched_of(e, address.object));
  }
  BoundsSite *site =
      add_check(e, BOUNDS_CHECK_UNWRITTEN, fault, address.object);
  if (!site) {
    return NULL;
  }
  site->origin = o->location;
  site->index = address.term;
  site->read_pc = e->pc;
  site->what = o->allocated ? NULL : scalar ? "scalar" : "local";
  if (when) {
    return site;
  }
  if (e->suspect_count == e->suspect_cap) {
    e->suspect_cap = e->suspect_cap ? e->suspect_cap * 2u : 16u;
    e->suspects = realloc(e->suspects, e->suspect_cap * sizeof(size_t));
  }
  e->suspects[e->suspect_count++] = (size_t)(site - e->out->sites);
  return site;
}

static void check_use(Enc *e, BoundsValue address, int is_store) {
  if (e->quiet || e->reach == smt_false(e->ctx)) {
    return;
  }
  const char *verb = is_store ? "writes" : "reads";
  if (address.object != BOUNDS_NO_OBJECT) {
    SmtTerm freed = freed_of(e, address.object);
    BoundsSite *site = add_check(e, BOUNDS_CHECK_FREED_USE, freed, address.object);
    if (site) {
      site->what = verb;
      site->origin = freed_where(e, address.object);
    }
    if (!is_store) {
      check_unwritten(e, address, 0, 0);
    }
    int kind = e->out->objects[address.object].kind;
    if (kind == BOUNDS_PARAMETER || kind == BOUNDS_DEREF) {
      record_event(e, 1, address.object, e->reach);
    }
    note_loop_use(e, address.object, BOUNDS_CHECK_FREED_USE, verb);
  }
  BoundsSite *site = add_check(e, BOUNDS_CHECK_NULL, null_fault(e, address),
                               address.object);
  if (site) {
    site->what = verb;
  }
  check_unchecked(e, address, verb);
}

static void note_marker(Enc *e, const IRInstruction *insn) {
  if (e->quiet || e->replaying) {
    return;
  }
  e->marked = insn->location;
  SmtTerm index = read_word(e, &insn->arguments[0]);
  BoundsValue extent = read_operand(e, &insn->arguments[1]);
  if (strcmp(insn->text, IR_BOUNDS_MARKER_RECORD) == 0) {
    if (extent.object != BOUNDS_NO_OBJECT) {
      extent.term = smt_mk2(e->ctx, SMT_K_BVADD, extent.term, word(e, 8));
      extent = load_cell(e, extent, 8, 0);
    } else {
      extent = plain(opaque(e, "o:length"));
    }
  }
  BoundsSite *site = add_site(e, index, as_word(e, extent), 0);
  site->text = insn->arguments[2].name;
  site->marker = e->pc + 1u;
}

static int writer(const IRInstruction *insn) {
  return insn->op != IR_OP_STORE && is_name(&insn->dest);
}

static void index_writes(Enc *e) {
  size_t n = e->var_count;
  e->write_start = calloc(n + 2u, sizeof(size_t));
  size_t total = 0;
  for (size_t pc = 0; pc < e->count; pc++) {
    if (writer(&e->insns[pc])) {
      size_t id = find_var(e, e->insns[pc].dest.name);
      if (id < n) {
        e->write_start[id + 2u]++;
        total++;
      }
    }
  }
  for (size_t i = 2; i < n + 2u; i++) {
    e->write_start[i] += e->write_start[i - 1u];
  }
  e->write_pcs = malloc((total + 1u) * sizeof(size_t));
  for (size_t pc = 0; pc < e->count; pc++) {
    if (writer(&e->insns[pc])) {
      size_t id = find_var(e, e->insns[pc].dest.name);
      if (id < n) {
        e->write_pcs[e->write_start[id + 1u]++] = pc;
      }
    }
  }
  e->indexed_vars = n;
}

static int writes_of(Enc *e, const char *name, const size_t **first,
                     const size_t **last) {
  size_t id = find_var(e, name);
  if (id >= e->indexed_vars) {
    return 0;
  }
  *first = e->write_pcs + (id ? e->write_start[id] : 0);
  *last = e->write_pcs + e->write_start[id + 1u];
  return 1;
}

static const size_t *first_write_at(const size_t *first, const size_t *last,
                                    size_t pc) {
  while (first < last) {
    const size_t *mid = first + (last - first) / 2;
    if (*mid < pc) {
      first = mid + 1;
    } else {
      last = mid;
    }
  }
  return first;
}

static size_t temp_def(Enc *e, size_t lo, size_t hi, const char *name) {
  const size_t *first, *last;
  if (writes_of(e, name, &first, &last)) {
    const size_t *at = first_write_at(first, last, hi);
    while (at > first && at[-1] >= lo) {
      at--;
      if (e->insns[*at].dest.kind == IR_OPERAND_TEMP) {
        return *at;
      }
    }
    return (size_t)-1;
  }
  for (size_t pc = hi; pc > lo; pc--) {
    const IRInstruction *insn = &e->insns[pc - 1u];
    if (insn->op != IR_OP_STORE && insn->dest.kind == IR_OPERAND_TEMP &&
        insn->dest.name && strcmp(insn->dest.name, name) == 0) {
      return pc - 1u;
    }
  }
  return (size_t)-1;
}

static int keeps_width(const IRInstruction *insn, int width) {
  int size = 0, is_unsigned = 0;
  if (insn->op == IR_OP_ASSIGN) {
    return 1;
  }
  if (insn->op != IR_OP_CAST || insn->is_float || !insn->text) {
    return 0;
  }
  size_t n = strlen(insn->text);
  if (width == 8 && n && insn->text[n - 1u] == '*') {
    return 1;
  }
  return ir_smt_parse_scalar(insn->text, &size, &is_unsigned) && size >= width;
}

static size_t traced_var(Enc *e, size_t lo, size_t hi, const IROperand *op,
                         int width) {
  while (is_name(op)) {
    if (op->kind == IR_OPERAND_SYMBOL) {
      return var_id(e, op->name);
    }
    size_t def = temp_def(e, lo, hi, op->name);
    if (def == (size_t)-1 || !keeps_width(&e->insns[def], width)) {
      break;
    }
    op = &e->insns[def].lhs;
    hi = def;
  }
  return (size_t)-1;
}

static int counter_step(Enc *e, size_t header, size_t at, size_t id,
                        long long *step) {
  int width = e->vars[id].size ? e->vars[id].size : 8;
  for (;;) {
    const IRInstruction *insn = &e->insns[at];
    if (insn->op == IR_OP_BINARY && insn->text && !insn->is_float) {
      int minus = strcmp(insn->text, "-") == 0;
      if (!minus && strcmp(insn->text, "+") != 0) {
        return 0;
      }
      if (insn->rhs.kind == IR_OPERAND_INT &&
          traced_var(e, header, at, &insn->lhs, width) == id) {
        *step = minus ? -insn->rhs.int_value : insn->rhs.int_value;
      } else if (!minus && insn->lhs.kind == IR_OPERAND_INT &&
                 traced_var(e, header, at, &insn->rhs, width) == id) {
        *step = insn->lhs.int_value;
      } else {
        return 0;
      }
      return *step != 0 && *step > -(1ll << 30) && *step < (1ll << 30);
    }
    if (!keeps_width(insn, width) || insn->lhs.kind != IR_OPERAND_TEMP ||
        !insn->lhs.name) {
      return 0;
    }
    at = temp_def(e, header, at, insn->lhs.name);
    if (at == (size_t)-1) {
      return 0;
    }
  }
}

static int runs_every_pass(Enc *e, size_t header, size_t end, size_t write) {
  for (size_t pc = header + 1u; pc < write; pc++) {
    if (e->insns[pc].op == IR_OP_LABEL && e->loop_end[pc] >= write) {
      return 0;
    }
    if (is_jump(&e->insns[pc]) && e->target[pc] > write &&
        e->target[pc] <= end) {
      return 0;
    }
  }
  return 1;
}

static size_t writes_between(Enc *e, size_t lo, size_t hi, const char *name) {
  size_t count = 0;
  const size_t *first, *last;
  if (writes_of(e, name, &first, &last)) {
    for (const size_t *at = first_write_at(first, last, lo);
         at < last && *at <= hi; at++) {
      count += e->insns[*at].op != IR_OP_NOP;
    }
    return count;
  }
  for (size_t pc = lo; pc <= hi; pc++) {
    const IRInstruction *insn = &e->insns[pc];
    count += insn->op != IR_OP_STORE && insn->op != IR_OP_NOP &&
             is_name(&insn->dest) && strcmp(insn->dest.name, name) == 0;
  }
  return count;
}

static void find_counters(Enc *e, size_t header, size_t end, Counters *out) {
  size_t back = 0;
  for (size_t pc = header; pc <= end; pc++) {
    back += is_jump(&e->insns[pc]) && e->target[pc] == header;
  }
  for (size_t pc = header + 1u; back == 1u && pc <= end; pc++) {
    const IRInstruction *insn = &e->insns[pc];
    if (out->count == MAX_COUNTERS || insn->dest.kind != IR_OPERAND_SYMBOL ||
        !insn->dest.name ||
        (insn->op != IR_OP_ASSIGN && insn->op != IR_OP_CAST &&
         insn->op != IR_OP_BINARY)) {
      continue;
    }
    size_t id = var_id(e, insn->dest.name);
    const Var *v = &e->vars[id];
    long long step = 0;
    if ((!v->declared && !v->parameter) || v->object != BOUNDS_NO_OBJECT ||
        v->is_float || writes_between(e, header, end, insn->dest.name) != 1u ||
        !counter_step(e, header, pc, id, &step) ||
        !runs_every_pass(e, header, end, pc)) {
      continue;
    }
    Counter *c = &out->items[out->count++];
    c->var = id;
    c->step = step;
  }
}

static const char *loop_callee(Enc *e, size_t header, size_t pc);
static void regions_written(Enc *e, size_t lo, size_t hi,
                            unsigned char *written, int *changes,
                            int **targets, long long **spans,
                            size_t *target_count);
static int region_changes(Enc *e, size_t lo, size_t hi);
static long long access_size(const IRInstruction *insn);

static const LoopFacts *loop_facts_of(Enc *e, size_t header, size_t end) {
  if (!e->loop_facts) {
    e->loop_facts = calloc(e->count + 1u, sizeof(LoopFacts));
  }
  LoopFacts *facts = &e->loop_facts[header];
  if (facts->ready && facts->written_count == e->var_count) {
    return facts;
  }
  free(facts->written);
  free(facts->targets);
  free(facts->spans);
  memset(facts, 0, sizeof(*facts));
  facts->written_count = e->var_count;
  facts->written = malloc(e->var_count ? e->var_count : 1u);
  regions_written(e, header, end, facts->written, &facts->changes,
                  &facts->targets, &facts->spans, &facts->target_count);
  find_counters(e, header, end, &facts->counters);
  facts->region_changes = region_changes(e, header, end);
  facts->ready = 1;
  return facts;
}

static const Counter *counter_of(const Counters *all, size_t id) {
  for (size_t i = 0; i < all->count; i++) {
    if (all->items[i].var == id) {
      return &all->items[i];
    }
  }
  return NULL;
}

static int touches_memory(const IRInstruction *insn) {
  switch (insn->op) {
  case IR_OP_NOP:
  case IR_OP_LABEL:
  case IR_OP_JUMP:
  case IR_OP_BRANCH_ZERO:
  case IR_OP_BRANCH_EQ:
  case IR_OP_DECLARE_LOCAL:
  case IR_OP_ASSIGN:
  case IR_OP_ADDRESS_OF:
  case IR_OP_LOAD:
  case IR_OP_BINARY:
  case IR_OP_UNARY:
  case IR_OP_RETURN:
  case IR_OP_CAST:
  case IR_OP_SELECT:
  case IR_OP_SAFETY_CHECK:
    return 0;
  case IR_OP_CALL:
    return !insn->text || (!bounds_is_trap(insn->text) &&
                           strncmp(insn->text, "__mettle_", 9) != 0);
  default:
    return 1;
  }
}

static int is_allocator(const char *name) {
  return strcmp(name, "malloc") == 0 || strcmp(name, "calloc") == 0 ||
         strcmp(name, "free") == 0;
}

static int known_memory_op(const IRInstruction *insn) {
  return insn->op == IR_OP_STORE || insn->op == IR_OP_CALL ||
         insn->op == IR_OP_CALL_INDIRECT || insn->op == IR_OP_NEW;
}

static size_t origin_of(Enc *e, const IROperand *op) {
  return is_name(op) ? var_of(e, op->name)->origin : 0;
}

static int constant_operand(Enc *e, size_t lo, size_t pc, const IROperand *op,
                            long long *value, int depth) {
  if (op->kind == IR_OPERAND_INT) {
    *value = op->int_value;
    return 1;
  }
  if (depth == 0 || op->kind != IR_OPERAND_TEMP || !op->name) {
    return 0;
  }
  size_t def = temp_def(e, lo, pc, op->name);
  if (def == (size_t)-1) {
    return 0;
  }
  const IRInstruction *d = &e->insns[def];
  long long a = 0, b = 0;
  if (d->op == IR_OP_ASSIGN) {
    return constant_operand(e, lo, def, &d->lhs, value, depth - 1);
  }
  if (d->op != IR_OP_BINARY || !d->text || d->is_float ||
      !constant_operand(e, lo, def, &d->lhs, &a, depth - 1) ||
      !constant_operand(e, lo, def, &d->rhs, &b, depth - 1)) {
    return 0;
  }
  if (strcmp(d->text, "*") == 0) {
    *value = a * b;
  } else if (strcmp(d->text, "+") == 0) {
    *value = a + b;
  } else if (strcmp(d->text, "-") == 0) {
    *value = a - b;
  } else {
    return 0;
  }
  return 1;
}

static int private_slot(Enc *e, size_t lo, size_t pc, const IROperand *op,
                        const unsigned char *written, long long *offset) {
  long long at = 0;
  for (int hops = 0; hops < 16 && is_name(op); hops++) {
    if (op->kind != IR_OPERAND_TEMP) {
      size_t id = var_id(e, op->name);
      const Var *v = &e->vars[id];
      BoundsValue held = e->values[id];
      uint64_t words[4] = {0};
      if (!v->declared || written[id] || held.object == BOUNDS_NO_OBJECT ||
          !holds_privately(e, held.object) || !held.term ||
          !smt_term_is_const(e->ctx, held.term) ||
          !smt_term_const_words(e->ctx, held.term, words)) {
        return BOUNDS_NO_OBJECT;
      }
      *offset = at + (long long)words[0];
      return held.object;
    }
    size_t def = temp_def(e, lo, pc, op->name);
    if (def == (size_t)-1) {
      return BOUNDS_NO_OBJECT;
    }
    const IRInstruction *d = &e->insns[def];
    if (d->op == IR_OP_ADDRESS_OF && is_name(&d->lhs)) {
      size_t id = var_id(e, d->lhs.name);
      const Var *v = &e->vars[id];
      if (!v->declared || v->object == BOUNDS_NO_OBJECT || written[id] ||
          !holds_privately(e, v->object)) {
        return BOUNDS_NO_OBJECT;
      }
      *offset = at;
      return v->object;
    }
    if (d->op == IR_OP_BINARY && d->text && strcmp(d->text, "+") == 0) {
      long long by = 0;
      if (!constant_operand(e, lo, def, &d->rhs, &by, 4)) {
        return BOUNDS_NO_OBJECT;
      }
      at += by;
    } else if (d->op != IR_OP_ASSIGN && d->op != IR_OP_CAST) {
      return BOUNDS_NO_OBJECT;
    }
    op = &d->lhs;
    pc = def;
  }
  return BOUNDS_NO_OBJECT;
}

static long long gcd_of(long long a, long long b) {
  while (b) {
    long long t = a % b;
    a = b;
    b = t;
  }
  return a < 0 ? -a : a;
}

static long long stride_of(Enc *e, size_t lo, size_t pc, const IROperand *op,
                           int depth) {
  long long value = 0;
  if (constant_operand(e, lo, pc, op, &value, 4)) {
    return 0;
  }
  if (depth == 0 || op->kind != IR_OPERAND_TEMP || !op->name) {
    return -1;
  }
  size_t def = temp_def(e, lo, pc, op->name);
  if (def == (size_t)-1) {
    return -1;
  }
  const IRInstruction *d = &e->insns[def];
  if (d->op == IR_OP_CAST || d->op == IR_OP_ASSIGN) {
    return stride_of(e, lo, def, &d->lhs, depth - 1);
  }
  if (d->op != IR_OP_BINARY || !d->text) {
    return -1;
  }
  long long k = 0;
  if (strcmp(d->text, "*") == 0) {
    if (constant_operand(e, lo, def, &d->rhs, &k, 4) && k) {
      return k < 0 ? -k : k;
    }
    if (constant_operand(e, lo, def, &d->lhs, &k, 4) && k) {
      return k < 0 ? -k : k;
    }
    return -1;
  }
  if (strcmp(d->text, "<<") == 0) {
    return constant_operand(e, lo, def, &d->rhs, &k, 4) && k >= 0 && k < 32
               ? 1ll << k
               : -1;
  }
  if (strcmp(d->text, "+") == 0 || strcmp(d->text, "-") == 0) {
    long long a = stride_of(e, lo, def, &d->lhs, depth - 1);
    long long b = stride_of(e, lo, def, &d->rhs, depth - 1);
    if (a < 0 || b < 0 || (a == 0 && b == 0)) {
      return -1;
    }
    long long c = 0;
    if (a == 0) {
      return constant_operand(e, lo, def, &d->lhs, &c, 4) && c % b == 0 ? b : -1;
    }
    if (b == 0) {
      return constant_operand(e, lo, def, &d->rhs, &c, 4) && c % a == 0 ? a : -1;
    }
    return gcd_of(a, b);
  }
  return -1;
}

static int traced_object(Enc *e, size_t lo, size_t pc, const IROperand *op,
                         const unsigned char *written, long long *offset,
                         long long *stride) {
  long long at = 0;
  int known = 1;
  *stride = 0;
  for (int hops = 0; hops < 16 && is_name(op); hops++) {
    size_t id = var_id(e, op->name);
    const Var *v = &e->vars[id];
    if (v->declared || v->parameter) {
      if (written[id] || v->object != BOUNDS_NO_OBJECT) {
        return BOUNDS_NO_OBJECT;
      }
      uint64_t words[4] = {0};
      BoundsValue held = e->values[id];
      if (!held.term || !smt_term_is_const(e->ctx, held.term) ||
          !smt_term_const_words(e->ctx, held.term, words)) {
        known = 0;
      }
      *offset = known ? at + (long long)words[0] : LLONG_MIN;
      return held.object;
    }
    size_t def = temp_def(e, lo, pc, op->name);
    if (def == (size_t)-1) {
      *offset = LLONG_MIN;
      return written[id] ? BOUNDS_NO_OBJECT : e->values[id].object;
    }
    const IRInstruction *d = &e->insns[def];
    if (d->op == IR_OP_ASSIGN || d->op == IR_OP_CAST) {
      op = &d->lhs;
    } else if (d->op == IR_OP_BINARY && d->text &&
               (strcmp(d->text, "+") == 0 || strcmp(d->text, "-") == 0)) {
      long long by = 0;
      long long step = 0;
      if (constant_operand(e, lo, def, &d->rhs, &by, 4)) {
        at += d->text[0] == '+' ? by : -by;
      } else if (known && (step = stride_of(e, lo, def, &d->rhs, 6)) > 0) {
        *stride = gcd_of(*stride, step);
      } else {
        known = 0;
      }
      op = &d->lhs;
    } else if (d->op == IR_OP_LOAD && access_size(d) == 8) {
      long long slot = 0;
      int holder = private_slot(e, lo, def, &d->lhs, written, &slot);
      if (holder == BOUNDS_NO_OBJECT) {
        return BOUNDS_NO_OBJECT;
      }
      size_t c = cell_position(&e->cells, holder, slot, 0);
      if (c >= e->cells.count || e->cells.items[c].object != holder ||
          e->cells.items[c].offset != slot || e->cells.items[c].at ||
          e->cells.items[c].size != 8) {
        return BOUNDS_NO_OBJECT;
      }
      BoundsValue held = e->cells.items[c].value;
      uint64_t words[4] = {0};
      if (!held.term || !smt_term_is_const(e->ctx, held.term) ||
          !smt_term_const_words(e->ctx, held.term, words)) {
        known = 0;
      }
      *offset = known ? at + (long long)words[0] : LLONG_MIN;
      return held.object;
    } else {
      return BOUNDS_NO_OBJECT;
    }
    pc = def;
  }
  return BOUNDS_NO_OBJECT;
}

static int confined(Enc *e, int object) {
  if (object == BOUNDS_NO_OBJECT) {
    return 0;
  }
  int kind = e->out->objects[object].kind;
  return kind == BOUNDS_HEAP || kind == BOUNDS_LOCAL;
}

typedef struct {
  size_t pc;
  const IROperand *address;
  const BoundsSummary *by;
  size_t argument;
} TracedWrite;

typedef struct {
  unsigned char *written;
  int changes;
  TracedWrite *later;
  size_t later_count;
  int *targets;
  long long *spans;
  size_t target_count;
} RegionWrites;

static void write_through(Enc *e, RegionWrites *r, size_t pc,
                          const IROperand *address, const BoundsSummary *by,
                          size_t argument) {
  size_t origin = origin_of(e, address);
  if (origin) {
    r->written[origin - 1u] = 1;
    return;
  }
  r->later = bounds_room(r->later, r->later_count, sizeof(TracedWrite));
  TracedWrite *write = &r->later[r->later_count++];
  write->pc = pc;
  write->address = address;
  write->by = by;
  write->argument = argument;
}

static void write_by_call(Enc *e, RegionWrites *r, size_t pc,
                          const char *callee) {
  const IRInstruction *insn = &e->insns[pc];
  const BoundsSummary *s = bounds_summary_of(e->out->summaries, callee);
  if (!summary_visible(e, s) || s->parameter_count != insn->argument_count) {
    r->changes = 1;
    return;
  }
  r->changes |= s->writes_shared;
  for (size_t g = 0; g < s->written_global_count; g++) {
    size_t id = find_var(e, s->written_globals[g]);
    if (id != (size_t)-1) {
      r->written[id] = 1;
      r->changes |= e->vars[id].object == BOUNDS_NO_OBJECT;
    }
  }
  for (size_t a = 0; a < insn->argument_count; a++) {
    if (s->writes_argument[a]) {
      write_through(e, r, pc, &insn->arguments[a],
                    s->exact_writes[a] ? s : NULL, a);
    }
  }
}

static int calls_a_writer(const IRInstruction *insn, const char *callee) {
  int calls = insn->op == IR_OP_CALL ||
              (insn->op == IR_OP_CALL_INDIRECT && callee);
  return calls && touches_memory(insn) && !is_allocator(callee);
}

static void write_by_instruction(Enc *e, RegionWrites *r, size_t pc,
                                 const char *callee) {
  const IRInstruction *insn = &e->insns[pc];
  if (calls_a_writer(insn, callee)) {
    write_by_call(e, r, pc, callee);
  } else if (insn->op == IR_OP_STORE) {
    write_through(e, r, pc, &insn->dest, NULL, 0);
  } else if (touches_memory(insn) &&
             !(insn->op == IR_OP_CALL && insn->text &&
               is_allocator(insn->text))) {
    r->changes = 1;
  }
  if (insn->op != IR_OP_STORE && insn->op != IR_OP_NOP &&
      is_name(&insn->dest)) {
    r->written[var_id(e, insn->dest.name)] = 1;
  }
}

static void add_span(RegionWrites *r, int object, long long at, long long width,
                     long long stride) {
  r->targets = bounds_room(r->targets, r->target_count, sizeof(int));
  r->spans = bounds_room(r->spans, r->target_count, 3u * sizeof(long long));
  r->spans[3u * r->target_count] = width > 0 ? at : LLONG_MIN;
  r->spans[3u * r->target_count + 1u] = width;
  r->spans[3u * r->target_count + 2u] = stride;
  r->targets[r->target_count++] = object;
}

static void add_callee_spans(RegionWrites *r, const TracedWrite *write,
                             int object, long long offset, long long stride) {
  const BoundsSummary *by = write->by;
  size_t before = r->target_count;
  for (size_t k = 0; k < by->site_count; k++) {
    const BoundsSummarySite *site = &by->sites[k];
    long long at = offset, width = 0;
    uint64_t words[4] = {0};
    if (!site->store || site->object_parameter != (int)write->argument) {
      continue;
    }
    if (offset != LLONG_MIN && !stride && !site->pass_count &&
        smt_term_is_const(by->ctx, site->index) &&
        smt_term_const_words(by->ctx, site->index, words)) {
      at = offset + (long long)words[0];
      width = (long long)site->width;
    }
    add_span(r, object, at, width, stride);
  }
  if (r->target_count == before) {
    add_span(r, object, offset, 0, stride);
  }
}

static void trace_writes(Enc *e, RegionWrites *r, size_t lo) {
  for (size_t i = 0; i < r->later_count && !r->changes; i++) {
    const TracedWrite *write = &r->later[i];
    const IRInstruction *insn = &e->insns[write->pc];
    long long offset = LLONG_MIN, stride = 0;
    int object = traced_object(e, lo, write->pc, write->address, r->written,
                               &offset, &stride);
    if (!confined(e, object)) {
      r->changes = 1;
    } else if (write->by) {
      add_callee_spans(r, write, object, offset, stride);
    } else {
      add_span(r, object, offset,
               insn->op == IR_OP_STORE ? access_size(insn) : 0, stride);
    }
  }
}

static void regions_written(Enc *e, size_t lo, size_t hi,
                            unsigned char *written, int *changes,
                            int **targets, long long **spans,
                            size_t *target_count) {
  RegionWrites r;
  memset(&r, 0, sizeof(r));
  memset(written, 0, e->var_count);
  r.written = written;
  size_t pc = lo;
  while (pc <= hi && (!touches_memory(&e->insns[pc]) ||
                      known_memory_op(&e->insns[pc]))) {
    int indirect = e->insns[pc].op == IR_OP_CALL_INDIRECT;
    write_by_instruction(e, &r, pc,
                         indirect && e->loop_end[lo] >= hi
                             ? loop_callee(e, lo, pc)
                             : e->insns[pc].text);
    pc++;
  }
  if (pc <= hi) {
    r.changes = 1;
    memset(written, 1, e->var_count);
  }
  trace_writes(e, &r, lo);
  free(r.later);
  *changes = r.changes;
  *targets = r.targets;
  *spans = r.spans;
  *target_count = r.target_count;
}

typedef struct {
  const unsigned char *written;
  int changes;
  const int *targets;
  size_t target_count;
} LoopKill;

static int dies_in_loop(Enc *e, int object, const void *context) {
  const LoopKill *kill = context;
  const BoundsObject *o = &e->out->objects[object];
  if (o->kind == BOUNDS_LITERAL) {
    return 0;
  }
  for (size_t i = 0; i < e->var_count; i++) {
    if (e->vars[i].object == object && kill->written[i]) {
      return 1;
    }
  }
  for (size_t i = 0; i < kill->target_count; i++) {
    if (kill->targets[i] == object) {
      return 1;
    }
  }
  return kill->changes && !o->is_private;
}

static int head_value_stays(Enc *e, size_t header, size_t end, size_t test,
                            const Counters *counters, const IROperand *op,
                            const LoopKill *kill) {
  if (!is_name(op)) {
    return 1;
  }
  size_t id = var_id(e, op->name);
  const Var *v = &e->vars[id];
  if (op->kind == IR_OPERAND_TEMP) {
    return temp_def(e, header, test, op->name) != (size_t)-1 ||
           writes_between(e, header, end, op->name) == 0;
  }
  if (!v->declared && !v->parameter) {
    return !kill->changes && !kill->written[id];
  }
  if (v->object != BOUNDS_NO_OBJECT) {
    return !kill->written[id] &&
           (!kill->changes || e->out->objects[v->object].is_private);
  }
  return counter_of(counters, id) || !kill->written[id];
}

static int head_step_stays(Enc *e, size_t header, size_t end, size_t test,
                           size_t pc, const Counters *counters,
                           const LoopKill *kill) {
  const IRInstruction *insn = &e->insns[pc];
  if (insn->op == IR_OP_NOP) {
    return 1;
  }
  if (insn->dest.kind != IR_OPERAND_TEMP) {
    return 0;
  }
  size_t origin;
  switch (insn->op) {
  case IR_OP_ADDRESS_OF:
    return 1;
  case IR_OP_LOAD:
    origin = origin_of(e, &insn->lhs);
    return !kill->changes ||
           (origin && !e->vars[origin - 1u].escaped &&
            !kill->written[origin - 1u]);
  case IR_OP_ASSIGN:
  case IR_OP_CAST:
  case IR_OP_BINARY:
  case IR_OP_UNARY:
    return !insn->is_float &&
           head_value_stays(e, header, end, test, counters, &insn->lhs, kill) &&
           head_value_stays(e, header, end, test, counters, &insn->rhs, kill);
  default:
    return 0;
  }
}

static int test_is_monotone(Enc *e, size_t header, size_t test,
                            const Counters *counters) {
  const IROperand *lhs = &e->insns[test].lhs;
  size_t def = lhs->kind == IR_OPERAND_TEMP && lhs->name
                   ? temp_def(e, header, test, lhs->name)
                   : (size_t)-1;
  if (def == (size_t)-1) {
    return 0;
  }
  const IRInstruction *cmp = &e->insns[def];
  if (cmp->op != IR_OP_BINARY || !cmp->text || cmp->is_float ||
      (cmp->text[0] != '<' && cmp->text[0] != '>') ||
      (cmp->text[1] != '\0' && strcmp(cmp->text + 1, "=") != 0)) {
    return 0;
  }
  const Counter *left =
      counter_of(counters, traced_var(e, header, def, &cmp->lhs, 1));
  const Counter *right =
      counter_of(counters, traced_var(e, header, def, &cmp->rhs, 1));
  if ((left == NULL) == (right == NULL)) {
    return 0;
  }
  long long step = left ? left->step : -right->step;
  return cmp->text[0] == '<' ? step > 0 : step < 0;
}

static size_t head_test(Enc *e, size_t header, size_t end,
                        const Counters *counters, const LoopKill *kill) {
  size_t test = header + 1u;
  while (test <= end && e->insns[test].op != IR_OP_BRANCH_ZERO) {
    if (is_jump(&e->insns[test]) || e->insns[test].op == IR_OP_LABEL) {
      return 0;
    }
    test++;
  }
  if (test > end || e->target[test] <= end || e->target[test] >= e->count) {
    return 0;
  }
  for (size_t pc = header + 1u; pc < test; pc++) {
    if (!head_step_stays(e, header, end, test, pc, counters, kill)) {
      return 0;
    }
  }
  return test_is_monotone(e, header, test, counters) ? test : 0;
}

static void step(Enc *e, size_t pc);

static BoundsValue shifted(Enc *e, const Counter *c, BoundsValue from,
                           long long by) {
  const Var *v = &e->vars[c->var];
  SmtTerm t = smt_mk2(e->ctx, SMT_K_BVADD, from.term,
                      smt_bv_i64(e->ctx, 64, by));
  if (from.object == BOUNDS_NO_OBJECT) {
    t = ir_smt_narrow(e->ctx, t, v->size, v->is_unsigned);
  }
  return pointing(from.object, t);
}

static SmtTerm eval_head(Enc *e, size_t header, size_t test,
                         const Counters *counters, int which) {
  BoundsValue *saved = malloc(e->var_count * sizeof(BoundsValue));
  memcpy(saved, e->values, e->var_count * sizeof(BoundsValue));
  Statuses saved_status = copy_status(&e->status);
  SmtTerm saved_reach = e->reach, saved_trap = e->trap;
  size_t saved_pc = e->pc;
  for (size_t i = 0; i < counters->count; i++) {
    const Counter *c = &counters->items[i];
    e->values[c->var] = which == 0   ? c->value
                        : which == 1 ? shifted(e, c, c->value, c->step)
                        : which == 2 ? shifted(e, c, c->value, -c->step)
                                     : c->entry;
  }
  e->quiet++;
  for (size_t pc = header + 1u; pc < test; pc++) {
    e->pc = pc;
    step(e, pc);
  }
  SmtTerm out = nonzero(e, read_operand(e, &e->insns[test].lhs));
  e->quiet--;
  memcpy(e->values, saved, e->var_count * sizeof(BoundsValue));
  free(saved);
  free(e->status.items);
  e->status = saved_status;
  e->reach = saved_reach;
  e->trap = saved_trap;
  e->pc = saved_pc;
  return out;
}

static SmtTerm counter_in_range(Enc *e, const Counter *c) {
  const Var *v = &e->vars[c->var];
  SmtTerm fits = smt_true(e->ctx);
  int is_unsigned = v->is_unsigned && c->entry.object == BOUNDS_NO_OBJECT;
  if (c->entry.object == BOUNDS_NO_OBJECT) {
    fits = smt_eq(e->ctx,
                  ir_smt_narrow(e->ctx, c->value.term, v->size, v->is_unsigned),
                  c->value.term);
  }
  SmtKind le = is_unsigned ? SMT_K_BVULE : SMT_K_BVSLE;
  SmtTerm low = c->step > 0 ? c->entry.term : c->value.term;
  SmtTerm high = c->step > 0 ? c->value.term : c->entry.term;
  return smt_and(e->ctx, fits, smt_mk2(e->ctx, le, low, high));
}

static void havoc_loop(Enc *e, const LoopKill *kill) {
  e->havocking++;
  kill_objects(e, dies_in_loop, kill);
  e->havocking--;
  Here *here = e->here_count ? &e->here[e->here_count - 1u] : NULL;
  for (size_t i = 0; i < e->var_count; i++) {
    if (kill->written[i] && e->vars[i].crosses &&
        e->vars[i].object == BOUNDS_NO_OBJECT) {
      e->values[i] = plain(ir_smt_narrow(e->ctx, opaque(e, "h:loop"),
                                         e->vars[i].size,
                                         e->vars[i].is_unsigned));
      if (here && here->havoc && i < here->start_count) {
        here->havoc[i] = e->values[i].term;
      }
    }
  }
}

static int region_changes(Enc *e, size_t lo, size_t hi) {
  for (size_t pc = lo; pc <= hi && pc < e->count; pc++) {
    const IRInstruction *insn = &e->insns[pc];
    if (insn->op == IR_OP_STORE || insn->op == IR_OP_CALL_INDIRECT ||
        (insn->op == IR_OP_CALL && touches_memory(insn)) ||
        (touches_memory(insn) && !known_memory_op(insn))) {
      return 1;
    }
  }
  return 0;
}

static int region_may_escape(Enc *e, size_t header, size_t end) {
  for (size_t pc = header; pc <= end && pc < e->count; pc++) {
    const IRInstruction *insn = &e->insns[pc];
    if (insn->op == IR_OP_CALL_INDIRECT) {
      return 1;
    }
    if (insn->op == IR_OP_CALL) {
      if (!insn->text || strcmp(insn->text, "free") == 0) {
        return 1;
      }
      continue;
    }
    if (touches_memory(insn) && !known_memory_op(insn)) {
      return 1;
    }
  }
  return 0;
}

static int holds_object(const Enc *e, int held, int object, int depth) {
  if (held == object) {
    return 1;
  }
  if (held == BOUNDS_NO_OBJECT || depth == 0) {
    return 0;
  }
  const BoundsObject *o = &e->out->objects[held];
  return o->kind == BOUNDS_UNION &&
         (holds_object(e, o->either, object, depth - 1) ||
          holds_object(e, o->or_else, object, depth - 1));
}

static int carries(Enc *e, const unsigned char *taint, const IROperand *op) {
  return is_name(op) && taint[var_id(e, op->name)];
}

static int object_may_escape(Enc *e, size_t header, size_t end, int object,
                             const BoundsValue *entry, size_t entered,
                             const Cells *before) {
  unsigned char *taint = calloc(e->var_count + 1u, 1);
  for (size_t i = 0; i < e->var_count; i++) {
    taint[i] = holds_object(e, e->values[i].object, object, 8) ||
               (i < entered && holds_object(e, entry[i].object, object, 8));
  }
  int loads = 0;
  for (size_t i = 0; i < before->count && !loads; i++) {
    loads = holds_object(e, before->items[i].value.object, object, 8);
  }
  for (size_t i = 0; i < e->cells.count && !loads; i++) {
    loads = holds_object(e, e->cells.items[i].value.object, object, 8);
  }
  int escapes = 0;
  for (int changed = 1; changed && !escapes;) {
    changed = 0;
    for (size_t pc = header; pc <= end && pc < e->count && !escapes; pc++) {
      const IRInstruction *insn = &e->insns[pc];
      int in = carries(e, taint, &insn->lhs) || carries(e, taint, &insn->rhs);
      for (size_t a = 0; a < insn->argument_count && !in; a++) {
        in = carries(e, taint, &insn->arguments[a]);
      }
      if (insn->op == IR_OP_STORE) {
        escapes = carries(e, taint, &insn->lhs);
        continue;
      }
      if (insn->op == IR_OP_CALL || insn->op == IR_OP_CALL_INDIRECT) {
        int trap = insn->text && bounds_is_trap(insn->text);
        int fresh = insn->text && is_allocator(insn->text);
        escapes = !trap && (in || (loads && !fresh));
        in = !fresh && (in || loads);
      } else if (insn->op == IR_OP_LOAD) {
        in = loads;
      }
      if (!is_name(&insn->dest) || insn->op == IR_OP_STORE) {
        continue;
      }
      size_t d = var_id(e, insn->dest.name);
      if (in && insn->dest.kind == IR_OPERAND_SYMBOL && !e->vars[d].declared &&
          !e->vars[d].parameter) {
        escapes = 1;
      }
      if (in && !taint[d]) {
        taint[d] = 1;
        changed = 1;
      }
    }
  }
  free(taint);
  return escapes;
}

static int loop_writes(Enc *e, const LoopFacts *facts, int object) {
  for (size_t i = 0; i < facts->target_count; i++) {
    int at = facts->targets[i];
    if (at == object || at == BOUNDS_NO_OBJECT) {
      return 1;
    }
    const BoundsObject *o = &e->out->objects[at];
    if (o->kind == BOUNDS_UNION && (o->either == object || o->or_else == object)) {
      return 1;
    }
  }
  for (size_t i = 0; i < facts->written_count && i < e->var_count; i++) {
    if (facts->written[i] && e->vars[i].object == object) {
      return 1;
    }
  }
  return 0;
}

static SmtTerm loop_spans(Enc *e, const LoopFacts *facts, int object) {
  SmtCtx *ctx = e->ctx;
  SmtTerm out = smt_false(ctx);
  for (size_t i = 0; i < e->var_count && i < facts->written_count; i++) {
    if (facts->written[i] && e->vars[i].object == object) {
      return 0;
    }
  }
  for (size_t i = 0; i < facts->target_count; i++) {
    if (facts->targets[i] != object) {
      if (e->out->objects[facts->targets[i]].kind == BOUNDS_UNION) {
        return 0;
      }
      continue;
    }
    long long at = facts->spans[3u * i], width = facts->spans[3u * i + 1u];
    long long stride = facts->spans[3u * i + 2u];
    if (at == LLONG_MIN || width <= 0 || (stride && width >= stride)) {
      return 0;
    }
    SmtTerm byte = probe_byte(e);
    SmtTerm inside =
        stride ? field_class(e, smt_bv_i64(ctx, 64, at), stride, width)
               : smt_and(ctx,
                         smt_mk2(ctx, SMT_K_BVULE, smt_bv_i64(ctx, 64, at), byte),
                         smt_mk2(ctx, SMT_K_BVULT, byte,
                                 smt_bv_i64(ctx, 64, at + width)));
    out = smt_or(ctx, out,
                 smt_and(ctx, smt_fresh(ctx, "h:state", smt_bool_sort(ctx)),
                         inside));
  }
  return out;
}

static void havoc_status(Enc *e, size_t header, size_t end,
                         const BoundsValue *entry, size_t entered,
                         const Cells *before) {
  if (e->quiet) {
    return;
  }
  SmtCtx *ctx = e->ctx;
  const LoopFacts *facts = loop_facts_of(e, header, end);
  int changes = facts->region_changes;
  int escapes = region_may_escape(e, header, end);
  for (size_t i = 0; i < e->status.count; i++) {
    Status *s = &e->status.items[i];
    const BoundsObject *o = &e->out->objects[s->object];
    if (o->allocated && s->escaped != smt_true(ctx) &&
        (escapes || object_may_escape(e, header, end, s->object, entry,
                                      entered, before))) {
      SmtTerm was = s->escaped ? s->escaped : smt_false(ctx);
      s->escaped = smt_or(ctx, was, smt_fresh(ctx, "h:state", smt_bool_sort(ctx)));
    }
    if (!changes) {
      continue;
    }
    int kept = !facts->changes && !loop_writes(e, facts, s->object);
    if (o->unwritten && !kept && s->written && s->written != smt_true(ctx)) {
      SmtTerm spans = facts->changes ? 0 : loop_spans(e, facts, s->object);
      s->written = smt_or(ctx, s->written,
                          spans ? spans
                                : smt_fresh(ctx, "h:state", smt_bool_sort(ctx)));
    }
    if (o->unwritten && !kept && s->touched && s->touched != smt_true(ctx)) {
      s->touched = smt_or(ctx, s->touched,
                          smt_fresh(ctx, "h:state", smt_bool_sort(ctx)));
    }
  }
}

static void note_loop_use_under(Enc *e, int object, int kind, const char *what,
                                SmtTerm reach) {
  const BoundsObject *o = &e->out->objects[object];
  if (o->kind == BOUNDS_UNION) {
    SmtTerm when = o->when;
    int or_else = o->or_else;
    note_loop_use_under(e, o->either, kind, what, smt_and(e->ctx, reach, when));
    note_loop_use_under(e, or_else, kind, what,
                        smt_and(e->ctx, reach, smt_not(e->ctx, when)));
    return;
  }
  if (o->kind != BOUNDS_HEAP && o->kind != BOUNDS_PARAMETER &&
      o->kind != BOUNDS_DEREF) {
    return;
  }
  if (e->use_count == e->use_cap) {
    e->use_cap = e->use_cap ? e->use_cap * 2u : 32u;
    e->uses = realloc(e->uses, e->use_cap * sizeof(LoopUse));
  }
  LoopUse *u = &e->uses[e->use_count++];
  u->object = object;
  u->kind = kind;
  u->reach = reach;
  u->location = e->insns[e->pc].location;
  u->what = what;
}

static void note_loop_use(Enc *e, int object, int kind, const char *what) {
  if (e->quiet || e->replaying || !e->here_count || object == BOUNDS_NO_OBJECT) {
    return;
  }
  note_loop_use_under(e, object, kind, what, e->reach);
}

static void note_exit(Enc *e, Edge *edge) {
  if (e->quiet || !e->here_count ||
      edge->target <= e->here[e->here_count - 1u].end) {
    return;
  }
  if (e->exit_count == e->exit_cap) {
    e->exit_cap = e->exit_cap ? e->exit_cap * 2u : 16u;
    e->exits = realloc(e->exits, e->exit_cap * sizeof(Edge *));
  }
  e->exits[e->exit_count++] = edge;
}

static SmtTerm freed_in(const Statuses *s, SmtCtx *ctx, int object) {
  size_t at = status_position(s, object);
  return at < s->count && s->items[at].object == object && s->items[at].freed
             ? s->items[at].freed
             : smt_false(ctx);
}

static Status *status_in(Statuses *s, int object) {
  size_t at = status_position(s, object);
  if (at < s->count && s->items[at].object == object) {
    return &s->items[at];
  }
  if (s->count == s->cap) {
    s->cap = s->cap ? s->cap * 2u : 16u;
    s->items = realloc(s->items, s->cap * sizeof(Status));
  }
  memmove(&s->items[at + 1u], &s->items[at], (s->count - at) * sizeof(Status));
  memset(&s->items[at], 0, sizeof(Status));
  s->items[at].object = object;
  s->count++;
  return &s->items[at];
}

static int declared_inside(Enc *e, int object, size_t header) {
  for (size_t i = 0; i < e->var_count; i++) {
    if (e->vars[i].object == object) {
      return e->vars[i].declared && e->vars[i].declared_at > header;
    }
  }
  return 0;
}

static int held_across(Enc *e, int object, size_t header) {
  for (size_t i = 0; i < e->crossing_count; i++) {
    const Var *v = &e->vars[e->crossing[i]];
    if (e->values[e->crossing[i]].object == object &&
        ((v->declared && v->declared_at < header) || v->parameter)) {
      return 1;
    }
  }
  for (size_t i = 0; i < e->cells.count; i++) {
    const Cell *c = &e->cells.items[i];
    if (c->value.object == object && !declared_inside(e, c->object, header)) {
      return 1;
    }
  }
  return 0;
}

static int changes_in_loop(Enc *e, const Here *here, int object) {
  for (size_t i = 0; i < e->var_count && i < here->written_count; i++) {
    if (e->vars[i].object == object && here->written[i]) {
      return 1;
    }
  }
  for (size_t k = 0; k < here->killed_count; k++) {
    int what = here->killed_what[k];
    switch (here->killed_kind[k]) {
    case KILL_ALL:
      return 1;
    case KILL_SHARED:
      if (dies_unless_private(e, object, NULL)) {
        return 1;
      }
      break;
    case KILL_ALIAS:
      if (dies_by_alias(e, object, &what)) {
        return 1;
      }
      break;
    default:
      if (object == what) {
        return 1;
      }
      break;
    }
  }
  return 0;
}

static int stable_in_loop(Enc *e, const Here *here, int object) {
  while (object != BOUNDS_NO_OBJECT && object >= here->floor) {
    const BoundsObject *o = &e->out->objects[object];
    if (o->kind != BOUNDS_DEREF) {
      return !o->allocated && o->kind != BOUNDS_UNION &&
             o->kind != BOUNDS_HEAP;
    }
    if (o->parent == BOUNDS_NO_OBJECT || changes_in_loop(e, here, o->parent)) {
      return 0;
    }
    object = o->parent;
  }
  return 1;
}

static void note_latch(Enc *e, size_t target, SmtTerm reach) {
  if (e->quiet || e->replaying || reach == smt_false(e->ctx)) {
    return;
  }
  for (size_t i = e->here_count; i > 0; i--) {
    Here *here = &e->here[i - 1u];
    if (here->header != target) {
      continue;
    }
    for (size_t k = 0; k < e->status.count; k++) {
      const Status *s = &e->status.items[k];
      if (!stable_in_loop(e, here, s->object) || !s->freed ||
          s->freed == smt_false(e->ctx) ||
          freed_in(&here->entry, e->ctx, s->object) != smt_false(e->ctx)) {
        continue;
      }
      SmtTerm when = smt_and(e->ctx, reach, s->freed);
      size_t at = 0;
      while (at < here->latched_count && here->latched[at].object != s->object) {
        at++;
      }
      if (at == here->latched_count) {
        here->latched = bounds_room(here->latched, at, sizeof(Latched));
        here->latched[at].object = s->object;
        here->latched[at].reach = when;
        here->latched[at].at = s->freed_at;
        here->latched_count++;
      } else {
        here->latched[at].reach = smt_or(e->ctx, here->latched[at].reach, when);
      }
    }
    for (size_t k = 0; k < e->status.count; k++) {
      int object = e->status.items[k].object;
      if (object >= here->floor && e->out->objects[object].allocated &&
          e->status.items[k].live && !held_across(e, object, target)) {
        check_leak(e, object, reach, "pass");
      }
    }
    return;
  }
}

static int pass_local(Enc *e, const Here *here, SmtTerm t) {
  SmtTerm *vars;
  unsigned n = bounds_free_vars(e->ctx, t, &vars);
  int local = 0;
  for (unsigned i = 0; i < n && !local; i++) {
    local = vars[i] >= here->term_floor && !bounds_var_is(e->ctx, vars[i], "k:");
  }
  free(vars);
  return local;
}

static SmtTerm on_pass(Enc *e, const Here *here, SmtTerm t, SmtTerm *from,
                       SmtTerm *to, unsigned *n) {
  SmtTerm *vars;
  unsigned found = bounds_free_vars(e->ctx, t, &vars);
  for (unsigned i = 0; i < found; i++) {
    int known = 0;
    for (unsigned k = 0; k < *n && !known; k++) {
      known = from[k] == vars[i];
    }
    if (!known && *n < 64u && vars[i] >= here->term_floor &&
        bounds_var_is(e->ctx, vars[i], "k:")) {
      from[*n] = vars[i];
      to[(*n)++] = opaque(e, "k:pass");
    }
  }
  free(vars);
  return smt_subst(e->ctx, t, *n, from, to);
}

static void check_races(Enc *e, Here *here) {
  SmtCtx *ctx = e->ctx;
  SmtTerm pass = e->out->loops[here->id - 1u].pass;
  if (!pass) {
    return;
  }
  SmtTerm saved = e->reach;
  e->reach = e->out->loops[here->id - 1u].entry_reach;
  for (size_t i = 0; i < e->touch_count; i++) {
    const Touch *w = &e->touches[i];
    if (w->loop != here->id || !w->write || pass_local(e, here, w->offset) ||
        !stable_in_loop(e, here, w->object)) {
      continue;
    }
    for (size_t j = 0; j < e->touch_count; j++) {
      const Touch *a = &e->touches[j];
      if (a->loop != here->id || a->object != w->object ||
          (a->write && j < i) || pass_local(e, here, a->offset)) {
        continue;
      }
      SmtTerm from1[64], to1[64], from2[64], to2[64];
      unsigned n1 = 1, n2 = 1;
      from1[0] = from2[0] = pass;
      to1[0] = opaque(e, "k:pass");
      to2[0] = opaque(e, "k:pass");
      SmtTerm w_at = on_pass(e, here, w->offset, from1, to1, &n1);
      SmtTerm w_reach = on_pass(e, here, w->reach, from1, to1, &n1);
      SmtTerm a_at = on_pass(e, here, a->offset, from2, to2, &n2);
      SmtTerm a_reach = on_pass(e, here, a->reach, from2, to2, &n2);
      SmtTerm both =
          smt_and(ctx, smt_not(ctx, smt_eq(ctx, to1[0], to2[0])),
                  smt_and(ctx, w_reach, a_reach));
      SmtTerm overlap = smt_and(
          ctx,
          smt_mk2(ctx, SMT_K_BVSLT, w_at,
                  smt_mk2(ctx, SMT_K_BVADD, a_at,
                          smt_bv_i64(ctx, 64, a->width))),
          smt_mk2(ctx, SMT_K_BVSLT, a_at,
                  smt_mk2(ctx, SMT_K_BVADD, w_at,
                          smt_bv_i64(ctx, 64, w->width))));
      SmtTerm fault = smt_and(ctx, both, overlap);
      SmtTerm *vars;
      unsigned n = bounds_free_vars(ctx, fault, &vars);
      SmtTerm small = smt_true(ctx);
      for (unsigned v = 0; v < n; v++) {
        SmtSort sort = smt_term_sort(ctx, vars[v]);
        if (smt_sort_is_bool(ctx, sort) || smt_sort_width(ctx, sort) != 64u ||
            bounds_var_is(ctx, vars[v], "o:base")) {
          continue;
        }
        small = smt_and(
            ctx, small,
            smt_and(ctx, smt_mk2(ctx, SMT_K_BVSLE, smt_bv_i64(ctx, 64, -4096),
                                 vars[v]),
                    smt_mk2(ctx, SMT_K_BVSLE, vars[v],
                            smt_bv_i64(ctx, 64, 4096))));
      }
      free(vars);
      BoundsSite *site = add_check(e, BOUNDS_CHECK_RACE,
                                   smt_and(ctx, fault, small), w->object);
      if (site) {
        site->location = w->at;
        site->note_location = a->at;
        site->what = a->write ? "writes" : "reads";
        site->index = overlap;
        site->extent = both;
      }
    }
  }
  e->reach = saved;
}

static void settle_loop_sets(Enc *e, Here *here);

static SmtTerm unfold_pass_joins(Enc *e, SmtTerm t, SmtTerm pass) {
  const BoundsFunction *f = e->out;
  for (int round = 0; round < 16; round++) {
    SmtTerm *vars;
    unsigned n = bounds_free_vars(e->ctx, t, &vars);
    SmtTerm *from = malloc((n + 1u) * sizeof(SmtTerm));
    SmtTerm *to = malloc((n + 1u) * sizeof(SmtTerm));
    unsigned count = 0;
    for (unsigned i = 0; i < n; i++) {
      for (size_t j = 0; j < f->join_count; j++) {
        if (f->join_guard[j] == vars[i] &&
            smt_term_contains(e->ctx, f->join_reach[j], pass)) {
          from[count] = vars[i];
          to[count++] = f->join_reach[j];
          break;
        }
      }
    }
    free(vars);
    if (count) {
      t = smt_subst(e->ctx, t, count, from, to);
    }
    free(from);
    free(to);
    if (!count) {
      break;
    }
  }
  return t;
}

static void close_loop(Enc *e, Here *here, size_t outer_end) {
  SmtCtx *ctx = e->ctx;
  if (here->parallel) {
    check_races(e, here);
  }
  settle_loop_sets(e, here);
  SmtTerm pass = e->out->loops[here->id - 1u].pass;
  for (size_t i = 0; pass && i < here->latched_count; i++) {
    SmtTerm earlier = opaque(e, "k:pass");
    SmtTerm reach = unfold_pass_joins(e, here->latched[i].reach, pass);
    here->latched[i].reach =
        smt_and(ctx, smt_subst(ctx, reach, 1, &pass, &earlier),
                smt_mk2(ctx, SMT_K_BVULT, earlier, pass));
  }
  for (size_t i = 0; i < here->latched_count; i++) {
    const Latched *l = &here->latched[i];
    for (size_t k = here->use_floor; k < e->use_count; k++) {
      const LoopUse *u = &e->uses[k];
      if (u->object != l->object) {
        continue;
      }
      SmtTerm saved = e->reach;
      e->reach = u->reach;
      BoundsSite *site = add_check(e, u->kind, l->reach, u->object);
      e->reach = saved;
      if (site) {
        site->location = u->location;
        site->origin = l->at;
        site->what = u->what;
        site->text = "pass";
      }
    }
    for (size_t k = here->exit_floor; k < e->exit_count; k++) {
      Status *s = status_in(&e->exits[k]->status, l->object);
      SmtTerm was = s->freed ? s->freed : smt_false(ctx);
      if (was == smt_false(ctx)) {
        s->freed_at = l->at;
      }
      s->freed = smt_or(ctx, was, l->reach);
    }
  }
  size_t kept = here->exit_floor;
  for (size_t k = here->exit_floor; k < e->exit_count; k++) {
    if (e->exits[k]->target > outer_end) {
      e->exits[kept++] = e->exits[k];
    }
  }
  e->exit_count = kept;
  if (outer_end == (size_t)-1) {
    e->use_count = here->use_floor;
  }
  free(here->entry.items);
  free(here->latched);
  free(here->held.items);
  free(here->start);
  free(here->havoc);
  here->start = NULL;
  here->havoc = NULL;
  here->start_count = 0;
  free(here->written);
  free(here->killed_kind);
  free(here->killed_what);
  here->killed_kind = NULL;
  here->killed_what = NULL;
  here->killed_count = 0;
  here->killed_cap = 0;
  here->written = NULL;
  memset(&here->held, 0, sizeof(here->held));
  memset(&here->entry, 0, sizeof(here->entry));
  here->latched = NULL;
  here->latched_count = 0;
}

static BoundsValue merged(Enc *e, SmtTerm when, BoundsValue a, BoundsValue b);

static int loop_call_value(Enc *e, size_t header, size_t pc,
                           const unsigned char *written, size_t self,
                           BoundsValue entry, BoundsValue *out);

static int unchanged_value(Enc *e, size_t lo, size_t pc, const IROperand *op,
                           const unsigned char *written, size_t self,
                           BoundsValue entry, BoundsValue *out) {
  for (int hops = 0; hops < 16; hops++) {
    if (op->kind == IR_OPERAND_INT) {
      *out = plain(smt_bv_i64(e->ctx, 64, op->int_value));
      return 1;
    }
    if (!is_name(op)) {
      return 0;
    }
    size_t id = var_id(e, op->name);
    const Var *v = &e->vars[id];
    if (id == self && writes_between(e, lo, e->loop_end[lo], op->name) == 1u) {
      *out = entry;
      return 1;
    }
    size_t def = v->declared || v->parameter ? (size_t)-1
                                             : temp_def(e, lo, pc, op->name);
    if (def == (size_t)-1) {
      if (written[id] || v->object != BOUNDS_NO_OBJECT || !e->values[id].term) {
        return 0;
      }
      *out = e->values[id];
      return 1;
    }
    const IRInstruction *d = &e->insns[def];
    if (d->op == IR_OP_ADDRESS_OF && is_name(&d->lhs)) {
      Var *target = var_of(e, d->lhs.name);
      int object = target->object;
      const IRModuleSymbol *sym = NULL;
      if (object == BOUNDS_NO_OBJECT && !target->declared &&
          !target->parameter) {
        object = global_object(e, target, &sym);
      }
      if (object == BOUNDS_NO_OBJECT) {
        return 0;
      }
      *out = pointing(object, word(e, 0));
      return 1;
    }
    if (d->op == IR_OP_UNARY && d->text && !d->is_float &&
        (strcmp(d->text, "-") == 0 || strcmp(d->text, "~") == 0)) {
      BoundsValue inner;
      if (!unchanged_value(e, lo, def, &d->lhs, written, self, entry, &inner) ||
          inner.object != BOUNDS_NO_OBJECT) {
        return 0;
      }
      *out = plain(smt_mk1(e->ctx, d->text[0] == '-' ? SMT_K_BVNEG : SMT_K_BVNOT,
                           inner.term));
      return 1;
    }
    if (d->op == IR_OP_CALL || d->op == IR_OP_CALL_INDIRECT) {
      return loop_call_value(e, lo, def, written, self, entry, out);
    }
    size_t n = d->text ? strlen(d->text) : 0;
    int pointer_cast = d->op == IR_OP_CAST && n && d->text[n - 1u] == '*';
    if (d->op != IR_OP_ASSIGN && !pointer_cast) {
      return 0;
    }
    op = &d->lhs;
    pc = def;
  }
  return 0;
}

static long long access_size(const IRInstruction *insn);

static int store_target(Enc *e, size_t lo, size_t pc, const IROperand *op,
                        int *object, long long *offset) {
  *offset = 0;
  for (int hops = 0; hops < 16 && is_name(op); hops++) {
    size_t def = temp_def(e, lo, pc, op->name);
    if (def == (size_t)-1) {
      return 0;
    }
    const IRInstruction *d = &e->insns[def];
    if (d->op == IR_OP_ADDRESS_OF && is_name(&d->lhs)) {
      const Var *v = var_of(e, d->lhs.name);
      if (!v->declared || v->object == BOUNDS_NO_OBJECT) {
        return 0;
      }
      *object = v->object;
      return 1;
    }
    if (d->op == IR_OP_BINARY && d->text && strcmp(d->text, "+") == 0 &&
        d->rhs.kind == IR_OPERAND_INT) {
      *offset += d->rhs.int_value;
    } else if (d->op != IR_OP_ASSIGN && d->op != IR_OP_CAST) {
      return 0;
    }
    op = &d->lhs;
    pc = def;
  }
  return 0;
}

static void every_pass_cells(Enc *e, size_t header, size_t end, SmtTerm pass,
                             const unsigned char *written, const Cells *held) {
  for (size_t pc = header; pc <= end && pc < e->count; pc++) {
    const IRInstruction *insn = &e->insns[pc];
    int object = BOUNDS_NO_OBJECT;
    long long offset = 0;
    if (insn->op != IR_OP_STORE || access_size(insn) != 8 ||
        !store_target(e, header, pc, &insn->dest, &object, &offset) ||
        !e->out->objects[object].is_private ||
        !runs_every_pass(e, header, end, pc)) {
      continue;
    }
    int alone = 1;
    for (size_t at = header; at <= end && at < e->count && alone; at++) {
      const IRInstruction *other = &e->insns[at];
      int target = BOUNDS_NO_OBJECT;
      long long where = 0;
      if (at == pc) {
        continue;
      }
      if (other->op == IR_OP_STORE) {
        if (!store_target(e, header, at, &other->dest, &target, &where)) {
          alone = 0;
        } else if (target == object && at > pc && where < offset + 8 &&
                   offset < where + access_size(other)) {
          alone = 0;
        }
      } else if (other->op == IR_OP_CALL || other->op == IR_OP_CALL_INDIRECT ||
                 (touches_memory(other) && !known_memory_op(other))) {
        alone = 0;
      }
    }
    BoundsValue value;
    if (!alone ||
        !unchanged_value(e, header, pc, &insn->lhs, written, (size_t)-1,
                         plain(0), &value)) {
      continue;
    }
    size_t at = cell_position(held, object, offset, 0);
    BoundsValue before;
    if (at < held->count && held->items[at].object == object &&
        held->items[at].offset == offset && !held->items[at].at) {
      before = held->items[at].value;
    } else if (value.object != BOUNDS_NO_OBJECT) {
      int unknown = add_object(e, BOUNDS_DEREF, 0, NULL);
      e->out->objects[unknown].base = opaque(e, "h:loop");
      before = pointing(unknown, word(e, 0));
    } else {
      before = plain(opaque(e, "h:loop"));
    }
    BoundsValue now = merged(e, smt_eq(e->ctx, pass, word(e, 0)), before, value);
    e->havocking++;
    kill_range(e, object, offset, 8);
    e->havocking--;
    Cell cell = {object, 8, offset, now, 0};
    cell_insert(&e->cells, cell);
  }
}

static int last_write(Enc *e, size_t header, size_t end, const char *name,
                      size_t *at) {
  int found = 0;
  const size_t *first, *last;
  if (writes_of(e, name, &first, &last)) {
    for (const size_t *w = first_write_at(first, last, header);
         w < last && *w <= end && *w < e->count; w++) {
      if (e->insns[*w].op != IR_OP_NOP) {
        *at = *w;
        found = 1;
      }
    }
    return found;
  }
  for (size_t pc = header; pc <= end && pc < e->count; pc++) {
    const IRInstruction *insn = &e->insns[pc];
    if (insn->op != IR_OP_STORE && insn->op != IR_OP_NOP &&
        is_name(&insn->dest) && strcmp(insn->dest.name, name) == 0) {
      *at = pc;
      found = 1;
    }
  }
  return found;
}

static int trap_label(const char *name) {
  return name && (strncmp(name, "ir_trap_", 8) == 0 ||
                  strncmp(name, "ir_nonnull_", 11) == 0 ||
                  strncmp(name, "ir_in_bounds_", 13) == 0);
}

static int skipped_guard(Enc *e, size_t header, size_t end, size_t write,
                         size_t label, size_t *branch) {
  size_t first = label;
  while (first > header + 1u && e->insns[first - 1u].op == IR_OP_LABEL) {
    first--;
  }
  size_t j = first;
  int skips = 0;
  while (j > header + 1u && e->insns[j - 1u].op == IR_OP_JUMP) {
    size_t to = e->target[j - 1u];
    if (to > write && to <= end + 1u) {
      skips = 1;
    } else if (to < first || to > label) {
      return 0;
    }
    j--;
  }
  if (!skips || j <= header + 1u) {
    return 0;
  }
  size_t b = j - 1u;
  if (e->insns[b].op != IR_OP_BRANCH_ZERO || e->target[b] < first ||
      e->target[b] > label || !runs_every_pass(e, header, end, b)) {
    return 0;
  }
  for (size_t pc = header; pc <= end && pc < e->count; pc++) {
    if (pc == b || (pc >= j && pc < first) || !is_jump(&e->insns[pc])) {
      continue;
    }
    if (e->target[pc] >= first && e->target[pc] <= label) {
      return 0;
    }
  }
  *branch = b;
  return 1;
}

static int guard_of(Enc *e, size_t header, size_t end, size_t write,
                    size_t *branch, size_t *tail, int *negate) {
  *negate = 0;
  size_t target = 0;
  int chained = 0;
  for (size_t pc = write; pc > header + 1u; pc--) {
    const IRInstruction *insn = &e->insns[pc - 1u];
    if (insn->op == IR_OP_LABEL) {
      if (trap_label(insn->text)) {
        continue;
      }
      if (!chained && skipped_guard(e, header, end, write, pc - 1u, branch)) {
        *negate = 1;
        *tail = *branch;
        return 1;
      }
      return 0;
    }
    if (!is_jump(insn)) {
      continue;
    }
    if (trap_label(insn->text)) {
      continue;
    }
    if (insn->op != IR_OP_BRANCH_ZERO || e->target[pc - 1u] <= write ||
        e->target[pc - 1u] > end + 1u ||
        (chained && e->target[pc - 1u] != target)) {
      return 0;
    }
    if (!chained) {
      *tail = pc - 1u;
      target = e->target[pc - 1u];
      chained = 1;
    }
    if (runs_every_pass(e, header, end, pc - 1u)) {
      *branch = pc - 1u;
      return 1;
    }
  }
  return 0;
}

static int chain_branch(const Enc *e, size_t branch, size_t pc) {
  return pc >= branch && e->insns[pc].op == IR_OP_BRANCH_ZERO &&
         e->target[pc] == e->target[branch];
}

static int guard_stays(Enc *e, size_t header, size_t end, size_t test,
                       size_t branch, size_t tail, const Counters *counters,
                       const LoopKill *kill) {
  for (size_t pc = header + 1u; pc < tail; pc++) {
    const IRInstruction *insn = &e->insns[pc];
    if (pc == test || insn->op == IR_OP_NOP || insn->op == IR_OP_LABEL ||
        chain_branch(e, branch, pc)) {
      continue;
    }
    if (is_jump(insn) ||
        !head_step_stays(e, header, end, tail, pc, counters, kill)) {
      return 0;
    }
  }
  return 1;
}

static SmtTerm eval_before(Enc *e, size_t header, size_t branch, size_t tail,
                           const Counters *counters, SmtTerm pass) {
  BoundsValue *saved = malloc((e->var_count + 1u) * sizeof(BoundsValue));
  memcpy(saved, e->values, e->var_count * sizeof(BoundsValue));
  Statuses saved_status = copy_status(&e->status);
  SmtTerm saved_reach = e->reach, saved_trap = e->trap;
  size_t saved_pc = e->pc;
  for (size_t i = 0; i < counters->count; i++) {
    const Counter *c = &counters->items[i];
    SmtTerm moved = smt_mk2(e->ctx, SMT_K_BVMUL, pass,
                            smt_bv_i64(e->ctx, 64, c->step));
    e->values[c->var] = pointing(
        c->entry.object, smt_mk2(e->ctx, SMT_K_BVADD, c->entry.term, moved));
  }
  e->quiet++;
  SmtTerm out = smt_true(e->ctx);
  for (size_t pc = header + 1u; pc < tail; pc++) {
    const IRInstruction *insn = &e->insns[pc];
    if (chain_branch(e, branch, pc)) {
      out = smt_and(e->ctx, out, nonzero(e, read_operand(e, &insn->lhs)));
      continue;
    }
    if (is_jump(insn) || insn->op == IR_OP_LABEL) {
      continue;
    }
    e->pc = pc;
    step(e, pc);
  }
  out = smt_and(e->ctx, out, nonzero(e, read_operand(e, &e->insns[tail].lhs)));
  e->quiet--;
  memcpy(e->values, saved, e->var_count * sizeof(BoundsValue));
  free(saved);
  free(e->status.items);
  e->status = saved_status;
  e->reach = saved_reach;
  e->trap = saved_trap;
  e->pc = saved_pc;
  return out;
}

static void push_set(Enc *e, LoopSet set) {
  Here *here = &e->here[e->here_count - 1u];
  here->sets = realloc(here->sets, (here->set_count + 1u) * sizeof(LoopSet));
  here->sets[here->set_count++] = set;
}

static int set_condition(Enc *e, size_t header, size_t end, size_t test,
                         size_t write, const Counters *counters,
                         const LoopKill *kill, SmtTerm *cond, SmtTerm *earlier) {
  size_t branch = 0;
  int negate = 0;
  *earlier = opaque(e, "k:pass");
  if (runs_every_pass(e, header, end, write)) {
    *cond = smt_true(e->ctx);
    return 1;
  }
  size_t tail = 0;
  if (!guard_of(e, header, end, write, &branch, &tail, &negate) ||
      !guard_stays(e, header, end, test, branch, tail, counters, kill)) {
    return 0;
  }
  *cond = eval_before(e, header, branch, tail, counters, *earlier);
  if (negate) {
    *cond = smt_not(e->ctx, *cond);
  }
  return 1;
}

static int fixed_target(Enc *e, size_t header, size_t pc, const IROperand *op,
                        const unsigned char *written, const BoundsValue *entry,
                        size_t entered, int *object, long long *offset) {
  long long at = 0;
  for (int hops = 0; hops < 16 && is_name(op); hops++) {
    size_t id = var_id(e, op->name);
    if (op->kind != IR_OPERAND_TEMP) {
      uint64_t words[4] = {0};
      if (id >= entered || written[id] || entry[id].object == BOUNDS_NO_OBJECT ||
          !entry[id].term || !smt_term_is_const(e->ctx, entry[id].term) ||
          !smt_term_const_words(e->ctx, entry[id].term, words)) {
        return 0;
      }
      *object = entry[id].object;
      *offset = at + (long long)words[0];
      return 1;
    }
    size_t def = temp_def(e, header, pc, op->name);
    if (def == (size_t)-1) {
      return 0;
    }
    const IRInstruction *d = &e->insns[def];
    if (d->op == IR_OP_ADDRESS_OF && is_name(&d->lhs)) {
      Var *t = var_of(e, d->lhs.name);
      const IRModuleSymbol *sym = NULL;
      int found = t->object;
      if (found == BOUNDS_NO_OBJECT && !t->declared && !t->parameter) {
        found = global_object(e, t, &sym);
      }
      if (found == BOUNDS_NO_OBJECT) {
        return 0;
      }
      *object = found;
      *offset = at;
      return 1;
    }
    if (d->op == IR_OP_BINARY && d->text && strcmp(d->text, "+") == 0) {
      long long by = 0;
      if (!constant_operand(e, header, def, &d->rhs, &by, 4)) {
        return 0;
      }
      at += by;
    } else if (d->op != IR_OP_ASSIGN && d->op != IR_OP_CAST) {
      return 0;
    }
    op = &d->lhs;
    pc = def;
  }
  return 0;
}

static int global_target(Enc *e, const IRInstruction *insn, int *object,
                         int *size) {
  if (insn->dest.kind != IR_OPERAND_SYMBOL || !insn->dest.name) {
    return 0;
  }
  Var *v = var_of(e, insn->dest.name);
  const IRModuleSymbol *sym = NULL;
  int is_unsigned = 0;
  if (v->declared || v->parameter) {
    return 0;
  }
  *object = global_object(e, v, &sym);
  return *object != BOUNDS_NO_OBJECT && sym &&
         scalar_shape(sym->type, size, &is_unsigned);
}

static void summary_map(Enc *e, const BoundsSummary *s,
                        const BoundsValue *args, BoundsTermMap *map);

static const BoundsSummary *exact_out_call(Enc *e, size_t header, size_t pc) {
  const IRInstruction *in = &e->insns[pc];
  if (in->op != IR_OP_CALL && in->op != IR_OP_CALL_INDIRECT) {
    return NULL;
  }
  const char *callee = loop_callee(e, header, pc);
  const BoundsSummary *s =
      callee ? bounds_summary_of(e->out->summaries, callee) : NULL;
  if (!s || !summary_visible(e, s) || s->parameter_count != in->argument_count ||
      s->writes_shared || s->written_global_count || s->free_count ||
      s->keep_count || s->may_exit || s->never_returns || s->entry_count ||
      !s->out_count) {
    return NULL;
  }
  for (size_t k = 0; k < s->parameter_count; k++) {
    if (!s->writes_argument[k]) {
      continue;
    }
    int outs = 0;
    size_t stores = 0;
    for (int i = 0; i < s->out_count; i++) {
      outs += s->outs[i].parameter == (int)k;
    }
    for (size_t i = 0; i < s->site_count; i++) {
      stores += s->sites[i].store && s->sites[i].object_parameter == (int)k;
    }
    if (!s->exact_writes[k] || !outs || (size_t)outs != stores) {
      return NULL;
    }
  }
  return s;
}

static int region_calls_write(Enc *e, size_t header, size_t end) {
  for (size_t pc = header + 1u; pc <= end && pc < e->count; pc++) {
    const IRInstruction *insn = &e->insns[pc];
    if (exact_out_call(e, header, pc)) {
      continue;
    }
    const char *callee = insn->op == IR_OP_CALL_INDIRECT
                             ? loop_callee(e, header, pc)
                             : insn->text;
    if (insn->op == IR_OP_CALL_INDIRECT && !callee) {
      return 1;
    }
    if ((insn->op != IR_OP_CALL && insn->op != IR_OP_CALL_INDIRECT) || !callee ||
        bounds_is_trap(callee) || strncmp(callee, "__mettle_", 9) == 0 ||
        is_allocator(callee)) {
      continue;
    }
    const BoundsSummary *s = bounds_summary_of(e->out->summaries, callee);
    if (!summary_visible(e, s) || s->writes_shared ||
        s->written_global_count) {
      return 1;
    }
    for (size_t a = 0; a < s->parameter_count; a++) {
      if (s->writes_argument[a]) {
        return 1;
      }
    }
  }
  return 0;
}

static void note_memory_sets(Enc *e, size_t header, size_t end, size_t test,
                             const Counters *counters, const LoopKill *kill,
                             const unsigned char *written,
                             const BoundsValue *entry, size_t entered) {
  const LoopFacts *facts = loop_facts_of(e, header, end);
  if (facts->changes || region_calls_write(e, header, end)) {
    return;
  }
  size_t cap = 0, count = 0;
  LoopSet *found = NULL;
  size_t *at = NULL;
  int *clash = NULL;
  for (size_t pc = header + 1u; pc <= end && pc < e->count; pc++) {
    const IRInstruction *insn = &e->insns[pc];
    int object = BOUNDS_NO_OBJECT, size = 0;
    long long offset = 0;
    const IROperand *value = NULL;
    const BoundsSummary *writer = exact_out_call(e, header, pc);
    if (writer) {
      BoundsValue *args = malloc((insn->argument_count + 1u) * sizeof(BoundsValue));
      int ok = 1;
      for (size_t k = 0; k < insn->argument_count && ok; k++) {
        ok = unchanged_value(e, header, pc, &insn->arguments[k], written,
                             (size_t)-1, plain(0), &args[k]);
      }
      for (int i = 0; ok && i < writer->out_count; i++) {
        const BoundsOut *out = &writer->outs[i];
        int target = BOUNDS_NO_OBJECT;
        long long base = 0;
        if (out->parameter < 0 ||
            !fixed_target(e, header, pc, &insn->arguments[out->parameter],
                          written, entry, entered, &target, &base)) {
          ok = 0;
          break;
        }
        if (count == cap) {
          cap = cap ? cap * 2u : 8u;
          found = realloc(found, cap * sizeof(LoopSet));
          at = realloc(at, cap * sizeof(size_t));
          clash = realloc(clash, cap * sizeof(int));
        }
        LoopSet set;
        memset(&set, 0, sizeof(set));
        set.var = (size_t)-1;
        set.object = target;
        set.offset = base + out->offset;
        set.size = out->size;
        BoundsTermMap map = {0};
        summary_map(e, writer, args, &map);
        set.value = plain(bounds_copy_term(writer->ctx, e->ctx, out->term, &map));
        bounds_map_free(&map);
        clash[count] = 0;
        for (size_t k = 0; k < count; k++) {
          if (found[k].object == target) {
            clash[k] = clash[count] = 1;
          }
        }
        found[count] = set;
        at[count++] = pc;
      }
      free(args);
      if (!ok) {
        free(found);
        free(at);
        free(clash);
        return;
      }
      continue;
    }
    if (insn->op == IR_OP_STORE) {
      size = (int)access_size(insn);
      if (size <= 0 || insn->is_float ||
          !fixed_target(e, header, pc, &insn->dest, written, entry, entered,
                        &object, &offset)) {
        free(found);
        free(at);
        free(clash);
        return;
      }
      value = &insn->lhs;
    } else if (insn->dest.kind == IR_OPERAND_SYMBOL && insn->op != IR_OP_NOP &&
               insn->op != IR_OP_LABEL && global_target(e, insn, &object, &size)) {
      value = insn->op == IR_OP_ASSIGN ? &insn->lhs : NULL;
    } else {
      continue;
    }
    if (count == cap) {
      cap = cap ? cap * 2u : 8u;
      found = realloc(found, cap * sizeof(LoopSet));
      at = realloc(at, cap * sizeof(size_t));
      clash = realloc(clash, cap * sizeof(int));
    }
    LoopSet set;
    memset(&set, 0, sizeof(set));
    set.var = (size_t)-1;
    set.object = object;
    set.offset = offset;
    set.size = size;
    clash[count] = value == NULL;
    for (size_t k = 0; k < count; k++) {
      if (found[k].object == object) {
        clash[k] = clash[count] = 1;
      }
    }
    if (value && !clash[count] &&
        !unchanged_value(e, header, pc, value, written, (size_t)-1, plain(0),
                         &set.value)) {
      clash[count] = 1;
    }
    found[count] = set;
    at[count++] = pc;
  }
  for (size_t k = 0; k < count; k++) {
    if (clash[k] || !set_condition(e, header, end, test, at[k], counters, kill,
                                   &found[k].cond, &found[k].earlier)) {
      continue;
    }
    push_set(e, found[k]);
  }
  free(found);
  free(at);
  free(clash);
}

static BoundsValue summary_result(Enc *e, const BoundsSummary *s,
                                  const BoundsValue *args);

static const char *loop_callee(Enc *e, size_t header, size_t pc) {
  const IRInstruction *in = &e->insns[pc];
  if (in->op == IR_OP_CALL) {
    return in->text;
  }
  const char *name = in->text ? in->text : is_name(&in->lhs) ? in->lhs.name : NULL;
  for (int hops = 0; hops < 16 && name; hops++) {
    size_t def = temp_def(e, header, pc, name);
    if (def == (size_t)-1) {
      size_t writes = 0;
      for (size_t at = header; at <= e->loop_end[header] && at < e->count; at++) {
        const IRInstruction *w = &e->insns[at];
        if (w->op != IR_OP_STORE && w->op != IR_OP_NOP &&
            w->op != IR_OP_DECLARE_LOCAL && is_name(&w->dest) &&
            strcmp(w->dest.name, name) == 0) {
          writes++;
          def = at < pc ? at : def;
        }
      }
      if (writes != 1u || def == (size_t)-1) {
        return NULL;
      }
    }
    const IRInstruction *d = &e->insns[def];
    if (d->op == IR_OP_ADDRESS_OF && is_name(&d->lhs)) {
      const Var *v = var_of(e, d->lhs.name);
      return !v->declared && !v->parameter &&
                     bounds_summary_of(e->out->summaries, d->lhs.name)
                 ? d->lhs.name
                 : NULL;
    }
    if (d->op == IR_OP_LOAD) {
      int object = BOUNDS_NO_OBJECT;
      long long offset = 0;
      if (!store_target(e, header, def, &d->lhs, &object, &offset)) {
        return NULL;
      }
      size_t stores = 0, found = (size_t)-1;
      for (size_t at = header; at <= e->loop_end[header] && at < e->count; at++) {
        const IRInstruction *w = &e->insns[at];
        int other = BOUNDS_NO_OBJECT;
        long long where = 0;
        if (w->op == IR_OP_STORE &&
            store_target(e, header, at, &w->dest, &other, &where) &&
            other == object && where == offset) {
          stores++;
          found = at < def ? at : found;
        }
      }
      if (stores != 1u || found == (size_t)-1 || !is_name(&e->insns[found].lhs)) {
        return NULL;
      }
      name = e->insns[found].lhs.name;
      pc = found;
      continue;
    }
    if (d->op != IR_OP_ASSIGN || !is_name(&d->lhs)) {
      return NULL;
    }
    name = d->lhs.name;
    pc = def;
  }
  return NULL;
}

static int loop_call_value(Enc *e, size_t header, size_t pc,
                           const unsigned char *written, size_t self,
                           BoundsValue entry, BoundsValue *out) {
  const IRInstruction *in = &e->insns[pc];
  const char *callee = loop_callee(e, header, pc);
  const BoundsSummary *s =
      callee ? bounds_summary_of(e->out->summaries, callee) : NULL;
  if (!s || !summary_visible(e, s) || !s->returns_known ||
      s->parameter_count != in->argument_count || s->writes_shared ||
      s->written_global_count || s->free_count || s->keep_count ||
      s->may_exit || s->never_returns || s->entry_count ||
      (s->result_parameter >= 0 && !s->result_global) || s->out_count ||
      s->returns_fresh || s->field_count) {
    return 0;
  }
  BoundsValue *args = malloc((in->argument_count + 1u) * sizeof(BoundsValue));
  int ok = 1;
  for (size_t k = 0; k < in->argument_count && ok; k++) {
    ok = !s->writes_argument[k] &&
         unchanged_value(e, header, pc, &in->arguments[k], written, self, entry,
                         &args[k]);
  }
  if (ok) {
    *out = summary_result(e, s, args);
    ok = out->term &&
         (out->object == BOUNDS_NO_OBJECT ||
          e->out->objects[out->object].kind == BOUNDS_GLOBAL);
  }
  free(args);
  return ok;
}

static void note_loop_sets(Enc *e, size_t header, size_t end, size_t test,
                           const Counters *counters, const LoopKill *kill,
                           const unsigned char *written,
                           const BoundsValue *entry, size_t entered) {
  for (size_t i = 0; i < entered; i++) {
    const Var *v = &e->vars[i];
    size_t write = 0, branch = 0, tail = 0;
    int negate = 0;
    BoundsValue later;
    if (!written[i] || !v->crosses || v->object != BOUNDS_NO_OBJECT ||
        !entry[i].term || counter_of(counters, i) ||
        writes_between(e, header, end, v->name) != 1u ||
        !last_write(e, header, end, v->name, &write) ||
        e->insns[write].op != IR_OP_ASSIGN ||
        runs_every_pass(e, header, end, write) ||
        !guard_of(e, header, end, write, &branch, &tail, &negate) ||
        !guard_stays(e, header, end, test, branch, tail, counters, kill) ||
        !unchanged_value(e, header, write, &e->insns[write].lhs, written, i,
                         entry[i], &later)) {
      continue;
    }
    if (later.object == BOUNDS_NO_OBJECT) {
      later.term = ir_smt_narrow(e->ctx, later.term, v->size, v->is_unsigned);
    }
    LoopSet set;
    memset(&set, 0, sizeof(set));
    set.var = i;
    set.value = later;
    set.entry = entry[i];
    set.earlier = opaque(e, "k:pass");
    set.cond = eval_before(e, header, branch, tail, counters, set.earlier);
    if (negate) {
      set.cond = smt_not(e->ctx, set.cond);
    }
    set.object = BOUNDS_NO_OBJECT;
    push_set(e, set);
  }
  note_memory_sets(e, header, end, test, counters, kill, written, entry, entered);
}

static int decide(Enc *e, SmtTerm formula, SmtTerm probe, uint64_t *value) {
  SmtSolver *solver = smt_solver_new(e->ctx);
  smt_solver_set_conflict_limit(solver, 2000u);
  smt_solver_assert(solver, formula);
  SmtResult r = smt_solver_check(solver);
  int out = r == SMT_SAT ? 1 : r == SMT_UNSAT ? 0 : -1;
  uint64_t words[4] = {0};
  if (out == 1 && probe) {
    if (smt_solver_value(solver, probe, words)) {
      *value = words[0];
    } else {
      out = -1;
    }
  }
  smt_solver_free(solver);
  return out;
}

static int depends_only_on(SmtCtx *ctx, SmtTerm t, SmtTerm var) {
  SmtTerm *vars;
  unsigned n = bounds_free_vars(ctx, t, &vars);
  int only = 1;
  for (unsigned i = 0; i < n && only; i++) {
    only = vars[i] == var;
  }
  free(vars);
  return only;
}

static void put_cell(Cells *cells, Cell cell) {
  size_t kept = 0;
  for (size_t i = 0; i < cells->count; i++) {
    const Cell *c = &cells->items[i];
    int overlaps = c->object == cell.object &&
                   (c->at || (c->offset < cell.offset + cell.size &&
                              cell.offset < c->offset + c->size));
    if (!overlaps) {
      cells->items[kept++] = *c;
    }
  }
  cells->count = kept;
  cell_insert(cells, cell);
}

static void settle_loop_sets(Enc *e, Here *here) {
  SmtCtx *ctx = e->ctx;
  const BoundsLoop *loop = &e->out->loops[here->id - 1u];
  for (size_t s = 0; s < here->set_count && loop->pass && loop->test_here;
       s++) {
    const LoopSet *set = &here->sets[s];
    SmtTerm leaves = smt_and(ctx, loop->valid, smt_not(ctx, loop->test_here));
    BoundsValue value;
    if (!depends_only_on(ctx, set->cond, set->earlier)) {
      uint64_t trips = 0;
      if (set->object != BOUNDS_NO_OBJECT ||
          decide(e, leaves, loop->pass, &trips) != 1 || trips > LOOP_SPELL ||
          decide(e,
                 smt_and(ctx, leaves,
                         smt_not(ctx, smt_eq(ctx, loop->pass, word(e, trips)))),
                 0, NULL) != 0) {
        continue;
      }
      SmtTerm any = smt_false(ctx);
      for (uint64_t k = 0; k < trips; k++) {
        SmtTerm at = word(e, k);
        any = smt_or(ctx, any, smt_subst(ctx, set->cond, 1, &set->earlier, &at));
      }
      value = merged(e, any, set->value, set->entry);
    } else {
      SmtTerm hit = smt_and(
          ctx, smt_mk2(ctx, SMT_K_BVULT, set->earlier, loop->pass), set->cond);
      uint64_t passes = 0;
      int some = decide(e, smt_and(ctx, leaves, hit), loop->pass, &passes);
      int stored = 0;
      if (some == 0) {
        stored = 0;
      } else if (some == 1 &&
                 decide(e,
                        smt_and(ctx, leaves,
                                smt_not(ctx, smt_eq(ctx, loop->pass,
                                                    word(e, passes)))),
                        0, NULL) == 0) {
        stored = 1;
      } else {
        continue;
      }
      if (set->object != BOUNDS_NO_OBJECT && !stored) {
        continue;
      }
      value = stored ? set->value : set->entry;
    }
    for (size_t k = here->exit_floor; k < e->exit_count; k++) {
      Edge *edge = e->exits[k];
      if (edge->from != here->test) {
        continue;
      }
      if (set->object != BOUNDS_NO_OBJECT) {
        Cell cell = {set->object, set->size, set->offset, value, 0};
        put_cell(&edge->cells, cell);
        continue;
      }
      for (size_t at = 0; at < edge->value_count; at++) {
        if (edge->ids[at] == set->var) {
          edge->values[at] = value;
        }
      }
    }
  }
  free(here->sets);
  here->sets = NULL;
  here->set_count = 0;
}

static void enter_loop(Enc *e, size_t header, size_t end) {
  BoundsFunction *f = e->out;
  f->loops = bounds_room(f->loops, f->loop_count, sizeof(BoundsLoop));
  size_t id = ++f->loop_count;
  memset(&f->loops[id - 1u], 0, sizeof(BoundsLoop));
  f->loops[id - 1u].entry_reach = e->reach;
  f->loops[id - 1u].parent = e->active;
  f->loops[id - 1u].valid = smt_true(e->ctx);
  e->active = id;
  if (e->here_count == e->here_cap) {
    e->here_cap = e->here_cap ? e->here_cap * 2u : 8u;
    e->here = realloc(e->here, e->here_cap * sizeof(Here));
  }
  Here *here = &e->here[e->here_count++];
  here->end = end;
  here->test = (size_t)-1;
  here->id = id;
  here->header = header;
  here->floor = (int)f->object_count;
  here->parallel = e->parallel_next && !e->quiet;
  here->term_floor = smt_ctx_term_count(e->ctx);
  e->parallel_next = 0;
  here->written = NULL;
  here->written_count = 0;
  here->killed_kind = NULL;
  here->killed_what = NULL;
  here->killed_count = 0;
  here->killed_cap = 0;
  here->use_floor = e->use_count;
  here->exit_floor = e->exit_count;
  here->latched = NULL;
  here->latched_count = 0;
  here->latches = NULL;
  here->sets = NULL;
  here->set_count = 0;
  here->start = NULL;
  here->havoc = NULL;
  here->start_count = 0;
  memset(&here->entry, 0, sizeof(here->entry));
  memset(&here->held, 0, sizeof(here->held));
  for (size_t i = 0; !e->quiet && i < e->cells.count; i++) {
    const Cell *c = &e->cells.items[i];
    if (!c->at && c->size == 8 && c->value.object != BOUNDS_NO_OBJECT) {
      cell_insert(&here->held, *c);
    }
  }

  const LoopFacts *facts = loop_facts_of(e, header, end);
  unsigned char *written = calloc(e->var_count ? e->var_count : 1u, 1);
  memcpy(written, facts->written,
         facts->written_count < e->var_count ? facts->written_count
                                             : e->var_count);
  int *targets = malloc((facts->target_count + 1u) * sizeof(int));
  memcpy(targets, facts->targets, facts->target_count * sizeof(int));
  LoopKill kill = {written, facts->changes, targets, facts->target_count};
  Counters counters = facts->counters;
  for (size_t i = 0; i < counters.count; i++) {
    counters.items[i].entry = read_symbol(e, counters.items[i].var, 1);
  }
  size_t entered = e->var_count;
  BoundsValue *entry = malloc((entered + 1u) * sizeof(BoundsValue));
  memcpy(entry, e->values, entered * sizeof(BoundsValue));
  Cells before = {0};
  before.count = before.cap = e->cells.count;
  before.items = malloc((before.count + 1u) * sizeof(Cell));
  memcpy(before.items, e->cells.items, before.count * sizeof(Cell));
  Here *opening = &e->here[e->here_count - 1u];
  opening->start_count = entered;
  opening->start = malloc((entered + 1u) * sizeof(BoundsValue));
  memcpy(opening->start, entry, entered * sizeof(BoundsValue));
  opening->havoc = calloc(entered + 1u, sizeof(SmtTerm));
  havoc_loop(e, &kill);
  havoc_status(e, header, end, entry, entered, &before);
  free(before.items);
  e->here[e->here_count - 1u].entry = copy_status(&e->status);
  e->here[e->here_count - 1u].written = malloc(e->var_count + 1u);
  memcpy(e->here[e->here_count - 1u].written, written, e->var_count);
  e->here[e->here_count - 1u].written_count = e->var_count;
  if (counters.count) {
    SmtCtx *ctx = e->ctx;
    size_t test = head_test(e, header, end, &counters, &kill);
    SmtTerm pass = opaque(e, "k:pass");
    SmtTerm valid = smt_mk2(ctx, SMT_K_BVULE, pass, word(e, 1ull << 32));
    for (size_t i = 0; i < counters.count; i++) {
      Counter *c = &counters.items[i];
      SmtTerm moved = smt_mk2(ctx, SMT_K_BVMUL, pass,
                              smt_bv_i64(ctx, 64, c->step));
      c->value = pointing(c->entry.object,
                          smt_mk2(ctx, SMT_K_BVADD, c->entry.term, moved));
      valid = smt_and(ctx, valid, counter_in_range(e, c));
      e->values[c->var] = c->value;
    }
    BoundsLoop *loop = &f->loops[id - 1u];
    loop->pass = pass;
    for (size_t i = 0; !e->quiet && i < entered; i++) {
      const Var *v = &e->vars[i];
      if (!written[i] || !v->crosses || v->object != BOUNDS_NO_OBJECT ||
          !entry[i].term || counter_of(&counters, i)) {
        continue;
      }
      size_t write = 0;
      BoundsValue later;
      const IRInstruction *w = NULL;
      if (last_write(e, header, end, v->name, &write)) {
        w = &e->insns[write];
      }
      if (w && w->op == IR_OP_ASSIGN && runs_every_pass(e, header, end, write) &&
          unchanged_value(e, header, write, &w->lhs, written, i, entry[i],
                          &later)) {
        if (later.object == BOUNDS_NO_OBJECT) {
          later.term = ir_smt_narrow(ctx, later.term, v->size, v->is_unsigned);
        }
      } else if (v->size == 8 && entry[i].object != BOUNDS_NO_OBJECT) {
        int unknown = add_object(e, BOUNDS_DEREF, 0, NULL);
        e->out->objects[unknown].base = e->values[i].term;
        later = pointing(unknown, word(e, 0));
      } else {
        continue;
      }
      e->values[i] = merged(e, smt_eq(ctx, pass, word(e, 0)), entry[i], later);
    }
    if (!e->quiet) {
      every_pass_cells(e, header, end, pass, written,
                       &e->here[e->here_count - 1u].held);
    }
    loop = &f->loops[id - 1u];
    if (test) {
      SmtTerm here_holds = eval_head(e, header, test, &counters, 0);
      SmtTerm next_holds = eval_head(e, header, test, &counters, 1);
      SmtTerm before = eval_head(e, header, test, &counters, 2);
      SmtTerm first = eval_head(e, header, test, &counters, 3);
      loop = &f->loops[id - 1u];
      loop->test_here = here_holds;
      loop->test_next = next_holds;
      loop->counted = 1;
      here->test = test;
      valid = smt_and(ctx, valid,
                      smt_or(ctx, smt_eq(ctx, pass, word(e, 0)),
                             smt_and(ctx, first, before)));
    }
    loop->valid = valid;
    e->reach = smt_and(ctx, e->reach, valid);
    if (test && !e->quiet) {
      note_loop_sets(e, header, end, test, &counters, &kill, written, entry,
                     entered);
    }
  }
  free(written);
  free(targets);
  free(entry);
}

static void take_edge(Enc *e, const Edge *edge, int first);
static void name_join(Enc *e);
static void leave_loops(Enc *e, size_t pc);
static void free_edge(Edge *edge);

static void replay(Enc *e, size_t at) {
  Here *here = &e->here[at];
  Edge *latches = here->latches;
  here->latches = NULL;
  if (!latches || e->quiet || e->replaying) {
    while (latches) {
      Edge *next = latches->next;
      free_edge(latches);
      latches = next;
    }
    return;
  }
  size_t header = here->header, end = here->end;
  BoundsValue *values = malloc((e->var_count + 1u) * sizeof(BoundsValue));
  memcpy(values, e->values, e->var_count * sizeof(BoundsValue));
  size_t var_count = e->var_count;
  Cells cells = e->cells;
  Statuses status = e->status;
  SmtTerm *tested = e->tested;
  size_t tested_count = e->tested_count, tested_cap = e->tested_cap;
  SmtTerm reach = e->reach, trap = e->trap;
  size_t active = e->active, pc = e->pc;
  memset(&e->cells, 0, sizeof(e->cells));
  memset(&e->status, 0, sizeof(e->status));
  e->tested = NULL;
  e->tested_count = e->tested_cap = 0;
  e->reach = smt_false(e->ctx);
  int sources = 0;
  while (latches) {
    Edge *next = latches->next;
    take_edge(e, latches, e->reach == smt_false(e->ctx));
    sources++;
    free_edge(latches);
    latches = next;
  }
  if (sources > 1) {
    name_join(e);
  }
  e->replaying = 1;
  e->replay_end = end;
  for (size_t i = header + 1u; i <= end && i < e->count && !e->failed; i++) {
    e->pc = i;
    leave_loops(e, i);
    step(e, i);
  }
  leave_loops(e, end);
  for (size_t i = header + 1u; i <= end && i < e->count; i++) {
    while (e->edges[i]) {
      Edge *next = e->edges[i]->next;
      free_edge(e->edges[i]);
      e->edges[i] = next;
    }
  }
  e->replaying = 0;
  free(e->cells.items);
  free(e->status.items);
  free(e->tested);
  memcpy(e->values, values, var_count * sizeof(BoundsValue));
  free(values);
  e->cells = cells;
  e->status = status;
  e->tested = tested;
  e->tested_count = tested_count;
  e->tested_cap = tested_cap;
  e->reach = reach;
  e->trap = trap;
  e->active = active;
  e->pc = pc;
}

static int steady_term(Enc *e, const Here *here, SmtTerm t, SmtTerm pass) {
  SmtTerm *vars = NULL;
  unsigned n = bounds_free_vars(e->ctx, t, &vars);
  int steady = 1;
  for (unsigned i = 0; i < n && steady; i++) {
    steady = vars[i] == pass || vars[i] < here->term_floor;
  }
  free(vars);
  return steady;
}

static void latch_sets(Enc *e, Here *here) {
  if (e->quiet || e->replaying || !here->latches || here->latches->next ||
      !here->havoc) {
    return;
  }
  const BoundsLoop *loop = &e->out->loops[here->id - 1u];
  if (!loop->pass || !loop->test_here) {
    return;
  }
  SmtCtx *ctx = e->ctx;
  const Edge *edge = here->latches;
  for (size_t k = 0; k < edge->value_count; k++) {
    size_t i = edge->ids[k];
    if (i >= here->start_count || !here->havoc[i] ||
        e->vars[i].object != BOUNDS_NO_OBJECT || !here->start[i].term) {
      continue;
    }
    int known = 0;
    for (size_t s = 0; s < here->set_count; s++) {
      known |= here->sets[s].var == i;
    }
    BoundsValue v = edge->values[k];
    if (known || v.object != BOUNDS_NO_OBJECT || !v.term ||
        smt_term_kind(ctx, v.term) != SMT_K_ITE) {
      continue;
    }
    SmtTerm c = smt_term_arg(ctx, v.term, 0);
    SmtTerm a = smt_term_arg(ctx, v.term, 1), b = smt_term_arg(ctx, v.term, 2);
    SmtTerm held = here->havoc[i];
    SmtTerm value = b == held ? a : a == held ? b : 0;
    if (!value || !steady_term(e, here, value, 0) ||
        !steady_term(e, here, c, loop->pass)) {
      continue;
    }
    LoopSet set;
    memset(&set, 0, sizeof(set));
    set.var = i;
    set.value = plain(value);
    set.entry = here->start[i];
    set.object = BOUNDS_NO_OBJECT;
    set.earlier = opaque(e, "k:pass");
    SmtTerm when = b == held ? c : smt_not(ctx, c);
    set.cond = smt_subst(ctx, when, 1, &loop->pass, &set.earlier);
    push_set(e, set);
  }
}

static void leave_loops(Enc *e, size_t pc) {
  while (e->here_count && e->here[e->here_count - 1u].end < pc) {
    latch_sets(e, &e->here[e->here_count - 1u]);
    replay(e, e->here_count - 1u);
    Here *here = &e->here[e->here_count - 1u];
    size_t id = here->id;
    size_t outer_end =
        e->here_count > 1u ? e->here[e->here_count - 2u].end : (size_t)-1;
    close_loop(e, here, outer_end);
    e->active = e->out->loops[id - 1u].parent;
    e->here_count--;
  }
}

static void loop_exit(Enc *e, size_t id, SmtTerm reach) {
  BoundsLoop *l = &e->out->loops[id - 1u];
  l->exits = bounds_room(l->exits, l->exit_count, sizeof(SmtTerm));
  l->exits[l->exit_count++] = reach;
}

static void jump_out(Enc *e, size_t target, SmtTerm reach) {
  if (e->quiet || reach == smt_false(e->ctx)) {
    return;
  }
  for (size_t i = e->here_count; i > 0; i--) {
    const Here *here = &e->here[i - 1u];
    if (here->end < target && here->test != e->pc) {
      loop_exit(e, here->id, reach);
    }
  }
}

static void call_may_exit(Enc *e) {
  for (size_t id = e->quiet ? 0 : e->active; id;
       id = e->out->loops[id - 1u].parent) {
    loop_exit(e, id, e->reach);
  }
}

#define SPAN_BUCKET 64u

static void note_mention(Enc *e, const IRInstruction *insn,
                         const IROperand *op, size_t pc, size_t *slot,
                         size_t *defs, size_t *def_at) {
  if (!is_name(op)) {
    return;
  }
  size_t id = find_var(e, op->name);
  if (id == (size_t)-1 || slot[id] == (size_t)-1) {
    return;
  }
  size_t i = slot[id];
  if (op->kind != IR_OPERAND_TEMP) {
    defs[i] += 2;
  }
  if (pc < e->span_lo[i]) {
    e->span_lo[i] = pc;
  }
  if (pc > e->span_hi[i]) {
    e->span_hi[i] = pc;
  }
  if (op == &insn->dest && insn->op != IR_OP_STORE) {
    defs[i]++;
    if (pc < def_at[i]) {
      def_at[i] = pc;
    }
  }
}

static void widen_spans_over_loops(Enc *e) {
  for (int changed = 1; changed;) {
    changed = 0;
    for (size_t h = 0; h < e->count; h++) {
      size_t end = e->loop_end[h];
      if (end <= h) {
        continue;
      }
      for (size_t i = 0; i < e->crossing_count; i++) {
        if (e->span_lo[i] > end || e->span_hi[i] < h ||
            (e->span_lo[i] <= h && e->span_hi[i] >= end)) {
          continue;
        }
        e->span_lo[i] = e->span_lo[i] < h ? e->span_lo[i] : h;
        e->span_hi[i] = e->span_hi[i] > end ? e->span_hi[i] : end;
        changed = 1;
      }
    }
  }
}

static void bucket_spans(Enc *e) {
  size_t buckets = e->count / SPAN_BUCKET + 2u;
  e->span_start = calloc(buckets + 1u, sizeof(size_t));
  for (size_t i = 0; i < e->crossing_count; i++) {
    for (size_t b = e->span_lo[i] / SPAN_BUCKET;
         b <= e->span_hi[i] / SPAN_BUCKET && b < buckets; b++) {
      e->span_start[b + 1u]++;
    }
  }
  for (size_t b = 0; b < buckets; b++) {
    e->span_start[b + 1u] += e->span_start[b];
  }
  size_t *fill = malloc((buckets + 1u) * sizeof(size_t));
  memcpy(fill, e->span_start, (buckets + 1u) * sizeof(size_t));
  e->span_items = malloc((e->span_start[buckets] + 1u) * sizeof(size_t));
  for (size_t i = 0; i < e->crossing_count; i++) {
    for (size_t b = e->span_lo[i] / SPAN_BUCKET;
         b <= e->span_hi[i] / SPAN_BUCKET && b < buckets; b++) {
      e->span_items[fill[b]++] = i;
    }
  }
  free(fill);
}

static void measure_spans(Enc *e) {
  size_t n = e->crossing_count + 1u;
  size_t *slot = malloc((e->var_count + 1u) * sizeof(size_t));
  size_t *defs = calloc(n, sizeof(size_t));
  size_t *def_at = malloc(n * sizeof(size_t));
  e->span_lo = malloc(n * sizeof(size_t));
  e->span_hi = calloc(n, sizeof(size_t));
  for (size_t v = 0; v < e->var_count; v++) {
    slot[v] = (size_t)-1;
  }
  for (size_t i = 0; i < e->crossing_count; i++) {
    slot[e->crossing[i]] = i;
    e->span_lo[i] = (size_t)-1;
    def_at[i] = (size_t)-1;
  }
  for (size_t pc = 0; pc < e->count; pc++) {
    const IRInstruction *insn = &e->insns[pc];
    note_mention(e, insn, &insn->dest, pc, slot, defs, def_at);
    note_mention(e, insn, &insn->lhs, pc, slot, defs, def_at);
    note_mention(e, insn, &insn->rhs, pc, slot, defs, def_at);
    for (size_t a = 0; a < insn->argument_count; a++) {
      note_mention(e, insn, &insn->arguments[a], pc, slot, defs, def_at);
    }
  }
  for (size_t i = 0; i < e->crossing_count; i++) {
    const Var *v = &e->vars[e->crossing[i]];
    int settled = defs[i] == 1 && def_at[i] == e->span_lo[i] &&
                  !v->parameter && !v->declared;
    if (!settled || e->span_lo[i] == (size_t)-1) {
      e->span_lo[i] = 0;
    }
    if (!settled) {
      e->span_hi[i] = e->count;
    }
  }
  widen_spans_over_loops(e);
  bucket_spans(e);
  free(slot);
  free(defs);
  free(def_at);
}

static Edge *snapshot(Enc *e, size_t target, SmtTerm reach) {
  Edge *edge = malloc(sizeof(Edge));
  edge->target = target;
  edge->from = e->pc;
  edge->reach = reach;
  size_t low = target < e->pc ? target : e->pc;
  size_t high = target < e->pc ? e->pc : target;
  size_t bucket = e->pc / SPAN_BUCKET;
  size_t first = e->span_start[bucket], last = e->span_start[bucket + 1u];
  edge->ids = malloc((last - first + 1u) * sizeof(size_t));
  edge->values = malloc((last - first + 1u) * sizeof(BoundsValue));
  edge->value_count = 0;
  for (size_t k = first; k < last; k++) {
    size_t i = e->span_items[k];
    if (e->span_lo[i] <= low && high <= e->span_hi[i]) {
      edge->ids[edge->value_count] = e->crossing[i];
      edge->values[edge->value_count++] = e->values[e->crossing[i]];
    }
  }
  edge->cells.count = edge->cells.cap = e->cells.count;
  edge->cells.items = malloc((e->cells.count + 1u) * sizeof(Cell));
  memcpy(edge->cells.items, e->cells.items, e->cells.count * sizeof(Cell));
  edge->status = copy_status(&e->status);
  edge->tested_count = e->tested_count;
  edge->tested = malloc((e->tested_count + 1u) * sizeof(SmtTerm));
  memcpy(edge->tested, e->tested, e->tested_count * sizeof(SmtTerm));
  edge->next = NULL;
  return edge;
}

static void free_edge(Edge *edge) {
  free(edge->ids);
  free(edge->values);
  free(edge->cells.items);
  free(edge->status.items);
  free(edge->tested);
  free(edge);
}

static void keep_latch(Enc *e, size_t target, SmtTerm reach) {
  if (e->quiet || e->replaying || reach == smt_false(e->ctx)) {
    return;
  }
  for (size_t i = e->here_count; i > 0; i--) {
    Here *here = &e->here[i - 1u];
    if (here->header == target) {
      Edge *edge = snapshot(e, target, reach);
      edge->next = here->latches;
      here->latches = edge;
      return;
    }
  }
}

static void add_edge(Enc *e, size_t pc, SmtTerm condition) {
  size_t target = e->target[pc];
  SmtTerm reach = smt_and(e->ctx, e->reach, condition);
  if (target < e->count && target <= pc) {
    note_latch(e, target, reach);
    keep_latch(e, target, reach);
  }
  if (target >= e->count || target <= pc || reach == smt_false(e->ctx) ||
      (e->replaying && target > e->replay_end)) {
    return;
  }
  if (!e->replaying) {
    jump_out(e, target, reach);
  }
  Edge *edge = snapshot(e, target, reach);
  edge->next = e->edges[target];
  e->edges[target] = edge;
  if (!e->replaying) {
    note_exit(e, edge);
  }
}

static void take_tested(Enc *e, const Edge *edge, int first) {
  if (first) {
    if (edge->tested_count > e->tested_cap) {
      e->tested_cap = edge->tested_count;
      e->tested = realloc(e->tested, e->tested_cap * sizeof(SmtTerm));
    }
    memcpy(e->tested, edge->tested, edge->tested_count * sizeof(SmtTerm));
    e->tested_count = edge->tested_count;
    return;
  }
  size_t kept = 0;
  for (size_t i = 0; i < e->tested_count; i++) {
    for (size_t k = 0; k < edge->tested_count; k++) {
      if (edge->tested[k] == e->tested[i]) {
        e->tested[kept++] = e->tested[i];
        break;
      }
    }
  }
  e->tested_count = kept;
}

static SmtTerm pick(Enc *e, SmtTerm when, SmtTerm a, SmtTerm b,
                    SmtTerm otherwise) {
  a = a ? a : otherwise;
  b = b ? b : otherwise;
  return a == b ? a : smt_ite(e->ctx, when, a, b);
}

static void merge_status(Enc *e, const Edge *edge) {
  Statuses out = {0};
  SmtCtx *ctx = e->ctx;
  size_t i = 0, j = 0;
  while (i < e->status.count || j < edge->status.count) {
    Status none;
    memset(&none, 0, sizeof(none));
    const Status *here = i < e->status.count ? &e->status.items[i] : NULL;
    const Status *there = j < edge->status.count ? &edge->status.items[j] : NULL;
    if (here && (!there || here->object < there->object)) {
      none.object = here->object;
      there = &none;
      i++;
    } else if (there && (!here || there->object < here->object)) {
      none.object = there->object;
      here = &none;
      j++;
    } else {
      i++;
      j++;
    }
    Status merged;
    merged.object = here->object;
    merged.freed = pick(e, edge->reach, there->freed, here->freed, smt_false(ctx));
    merged.written =
        pick(e, edge->reach, there->written, here->written, smt_true(ctx));
    merged.touched =
        pick(e, edge->reach, there->touched, here->touched, smt_true(ctx));
    merged.live = pick(e, edge->reach, there->live, here->live, smt_false(ctx));
    merged.escaped =
        pick(e, edge->reach, there->escaped, here->escaped, smt_false(ctx));
    merged.freed_at = there->freed ? there->freed_at : here->freed_at;
    if (out.count == out.cap) {
      out.cap = out.cap ? out.cap * 2u : 16u;
      out.items = realloc(out.items, out.cap * sizeof(Status));
    }
    out.items[out.count++] = merged;
  }
  free(e->status.items);
  e->status = out;
}

static BoundsValue merged(Enc *e, SmtTerm when, BoundsValue a, BoundsValue b) {
  if (same_value(a, b) || !b.term) {
    return b;
  }
  if (!a.term) {
    return a;
  }
  uint64_t words[4] = {0};
  BoundsValue *null_side = a.object == BOUNDS_NO_OBJECT ? &a : &b;
  if ((a.object == BOUNDS_NO_OBJECT) != (b.object == BOUNDS_NO_OBJECT) &&
      smt_term_is_const(e->ctx, null_side->term) &&
      smt_term_const_words(e->ctx, null_side->term, words) && words[0] == 0) {
    int nothing = add_object(e, BOUNDS_DEREF, 0, NULL);
    e->out->objects[nothing].base = word(e, 0);
    *null_side = pointing(nothing, word(e, 0));
  }
  if (a.object != b.object && a.object != BOUNDS_NO_OBJECT &&
      b.object != BOUNDS_NO_OBJECT) {
    SmtTerm base = smt_ite(e->ctx, when, object_base(e, a.object),
                           object_base(e, b.object));
    int u = add_object(e, BOUNDS_UNION, 0, NULL);
    BoundsObject *o = &e->out->objects[u];
    o->either = a.object;
    o->or_else = b.object;
    o->when = when;
    o->base = base;
    return pointing(u, smt_ite(e->ctx, when, a.term, b.term));
  }
  if (a.object != b.object) {
    return plain(smt_ite(e->ctx, when, as_word(e, a), as_word(e, b)));
  }
  return pointing(a.object, smt_ite(e->ctx, when, a.term, b.term));
}

static void keep_one_side(Enc *e, Cells *out, Cell cell, SmtTerm when,
                          int from_edge) {
  if (cell.at || cell.size != 8) {
    return;
  }
  int unknown = add_object(e, BOUNDS_DEREF, 0, NULL);
  e->out->objects[unknown].base = opaque(e, "o:load");
  BoundsValue other = pointing(unknown, word(e, 0));
  cell.value = from_edge ? merged(e, when, cell.value, other)
                         : merged(e, when, other, cell.value);
  cell_insert(out, cell);
}

static void merge_cells(Enc *e, const Edge *edge) {
  Cells out = {0};
  size_t i = 0, j = 0;
  while (i < e->cells.count || j < edge->cells.count) {
    if (j == edge->cells.count) {
      keep_one_side(e, &out, e->cells.items[i++], edge->reach, 0);
      continue;
    }
    if (i == e->cells.count) {
      keep_one_side(e, &out, edge->cells.items[j++], edge->reach, 1);
      continue;
    }
    Cell a = e->cells.items[i];
    const Cell *b = &edge->cells.items[j];
    int order = cell_order(&a, b->object, b->offset, b->at);
    if (order < 0) {
      keep_one_side(e, &out, a, edge->reach, 0);
      i++;
    } else if (order > 0) {
      keep_one_side(e, &out, *b, edge->reach, 1);
      j++;
    } else {
      if (a.size == b->size) {
        a.value = merged(e, edge->reach, b->value, a.value);
        cell_insert(&out, a);
      }
      i++;
      j++;
    }
  }
  free(e->cells.items);
  e->cells = out;
}

static void take_edge(Enc *e, const Edge *edge, int first) {
  for (size_t i = 0; i < edge->value_count; i++) {
    size_t id = edge->ids[i];
    e->values[id] = first ? edge->values[i]
                          : merged(e, edge->reach, edge->values[i],
                                   e->values[id]);
  }
  take_tested(e, edge, first);
  if (!first) {
    merge_cells(e, edge);
    merge_status(e, edge);
    e->reach = smt_or(e->ctx, e->reach, edge->reach);
    return;
  }
  free(e->cells.items);
  e->cells.count = e->cells.cap = edge->cells.count;
  e->cells.items = malloc((edge->cells.count + 1u) * sizeof(Cell));
  memcpy(e->cells.items, edge->cells.items, edge->cells.count * sizeof(Cell));
  free(e->status.items);
  e->status = copy_status(&edge->status);
  e->reach = edge->reach;
}

static void name_join(Enc *e) {
  BoundsFunction *f = e->out;
  SmtTerm join = smt_fresh(e->ctx, "g:join", smt_bool_sort(e->ctx));
  f->facts = smt_and(e->ctx, f->facts, smt_iff(e->ctx, join, e->reach));
  if (f->join_count == f->join_cap) {
    f->join_cap = f->join_cap ? f->join_cap * 2u : 32u;
    f->join_guard = realloc(f->join_guard, f->join_cap * sizeof(SmtTerm));
    f->join_reach = realloc(f->join_reach, f->join_cap * sizeof(SmtTerm));
  }
  f->join_guard[f->join_count] = join;
  f->join_reach[f->join_count] = e->reach;
  f->join_count++;
  e->reach = join;
}

static void merge_label(Enc *e, size_t pc) {
  int alive = e->reach != smt_false(e->ctx);
  int sources = alive;
  Edge *edge = e->edges[pc];
  e->edges[pc] = NULL;
  while (edge) {
    Edge *next = edge->next;
    take_edge(e, edge, !alive);
    alive = 1;
    sources++;
    free_edge(edge);
    edge = next;
  }
  if (sources > 1 && !e->quiet) {
    name_join(e);
  }
  if (alive && e->loop_end[pc] > pc) {
    enter_loop(e, pc, e->loop_end[pc]);
  }
}

static int feeds_errdefer(Enc *e, size_t pc);

static void step_binary(Enc *e, const IRInstruction *insn) {
  SmtCtx *ctx = e->ctx;
  const char *op = insn->text;
  if (insn->is_float || !op) {
    write_operand(e, &insn->dest, plain(opaque(e, "o:float")));
    return;
  }
  BoundsValue a = read_operand(e, &insn->lhs), b = read_operand(e, &insn->rhs);
  int plus = strcmp(op, "+") == 0, minus = strcmp(op, "-") == 0;
  if ((plus || minus) && a.object != BOUNDS_NO_OBJECT &&
      b.object == BOUNDS_NO_OBJECT) {
    a.term = smt_mk2(ctx, plus ? SMT_K_BVADD : SMT_K_BVSUB, a.term, b.term);
    write_operand(e, &insn->dest, a);
    return;
  }
  if (plus && b.object != BOUNDS_NO_OBJECT && a.object == BOUNDS_NO_OBJECT) {
    b.term = smt_mk2(ctx, SMT_K_BVADD, a.term, b.term);
    write_operand(e, &insn->dest, b);
    return;
  }
  uint64_t zero[4] = {1};
  int against_zero = b.object == BOUNDS_NO_OBJECT &&
                     smt_term_is_const(ctx, b.term) &&
                     smt_term_const_words(ctx, b.term, zero) && zero[0] == 0;
  if (against_zero && (strcmp(op, "==") == 0 || strcmp(op, "!=") == 0) &&
      !feeds_errdefer(e, e->pc)) {
    note_tested(e, a);
  }
  if (against_zero && a.object != BOUNDS_NO_OBJECT &&
      (strcmp(op, "==") == 0 || strcmp(op, "!=") == 0)) {
    SmtTerm set = nonzero(e, a);
    write_operand(e, &insn->dest,
                  plain(bool_word(e, op[0] == '!' ? set : smt_not(ctx, set))));
    return;
  }
  if (a.object != BOUNDS_NO_OBJECT && a.object == b.object) {
    a = plain(a.term);
    b = plain(b.term);
  }
  SmtTerm trap = 0;
  SmtTerm v = ir_smt_binary(ctx, op, insn->is_unsigned, as_word(e, a),
                            as_word(e, b), &trap);
  if (v && trap) {
    e->trap = smt_or(ctx, e->trap, smt_and(ctx, e->reach, trap));
  }
  write_operand(e, &insn->dest, plain(v ? v : opaque(e, "o:binary")));
}

static int feeds_errdefer(Enc *e, size_t pc) {
  const IROperand *value = &e->insns[pc].dest;
  for (size_t at = pc + 1u; at < e->count && at <= pc + 4u; at++) {
    const IRInstruction *insn = &e->insns[at];
    if (insn->op == IR_OP_ASSIGN && is_name(&insn->lhs) && is_name(value) &&
        strcmp(insn->lhs.name, value->name) == 0) {
      value = &insn->dest;
      continue;
    }
    if (insn->op == IR_OP_BRANCH_ZERO && is_name(&insn->lhs) && is_name(value) &&
        strcmp(insn->lhs.name, value->name) == 0) {
      size_t target = e->target[at];
      const char *label = target < e->count ? e->insns[target].text : NULL;
      return label && strncmp(label, "ir_errdefer_ok", 14) == 0;
    }
    return 0;
  }
  return 0;
}

static void step_unary(Enc *e, const IRInstruction *insn) {
  SmtCtx *ctx = e->ctx;
  const char *op = insn->text;
  BoundsValue a = read_operand(e, &insn->lhs);
  SmtTerm v = 0;
  if (op && !insn->is_float) {
    if (strcmp(op, "-") == 0) {
      v = smt_mk1(ctx, SMT_K_BVNEG, as_word(e, a));
    } else if (strcmp(op, "~") == 0) {
      v = smt_mk1(ctx, SMT_K_BVNOT, as_word(e, a));
    } else if (strcmp(op, "!") == 0) {
      note_tested(e, a);
      v = bool_word(e, smt_not(ctx, nonzero(e, a)));
    } else if (strcmp(op, "+") == 0) {
      v = as_word(e, a);
    }
  }
  write_operand(e, &insn->dest, plain(v ? v : opaque(e, "o:unary")));
}

static void step_cast(Enc *e, const IRInstruction *insn) {
  const char *type = insn->text ? insn->text : "";
  size_t n = strlen(type);
  int size = 0, is_unsigned = 0;
  BoundsValue a = read_operand(e, &insn->lhs);
  if (insn->is_float || is_float_type(type)) {
    a = plain(opaque(e, "o:float"));
  } else if ((n && type[n - 1u] == '*') || strcmp(type, "cstring") == 0 ||
             strcmp(type, "rawptr") == 0) {
  } else if (strcmp(type, "bool") == 0) {
    a = plain(bool_word(e, nonzero(e, a)));
  } else if (ir_smt_parse_scalar(type, &size, &is_unsigned)) {
    if (size < 8 || a.object == BOUNDS_NO_OBJECT) {
      a = plain(ir_smt_narrow(e->ctx, as_word(e, a), size, is_unsigned));
    }
  } else {
    a = plain(opaque(e, "o:cast"));
  }
  write_operand(e, &insn->dest, a);
}

static void step_declare(Enc *e, const IRInstruction *insn) {
  if (!insn->dest.name) {
    return;
  }
  size_t id = var_id(e, insn->dest.name);
  Var *v = &e->vars[id];
  if (v->object != BOUNDS_NO_OBJECT) {
    kill_objects(e, dies_if_same, &v->object);
  }
  e->values[id] = plain(0);
}

static void step_address(Enc *e, const IRInstruction *insn) {
  BoundsValue out = plain(opaque(e, "o:address"));
  if (insn->lhs.kind == IR_OPERAND_SYMBOL && insn->lhs.name) {
    Var *v = var_of(e, insn->lhs.name);
    const IRModuleSymbol *sym = NULL;
    int object = v->declared || v->parameter ? v->object
                                             : global_object(e, v, &sym);
    if (object != BOUNDS_NO_OBJECT) {
      out = pointing(object, word(e, 0));
    } else if (!v->declared && !v->parameter &&
               bounds_summary_of(e->out->summaries, insn->lhs.name)) {
      size_t n = e->function_count + 1u;
      e->function_terms = realloc(e->function_terms, n * sizeof(SmtTerm));
      e->function_names = realloc(e->function_names, n * sizeof(char *));
      e->function_terms[e->function_count] = out.term;
      e->function_names[e->function_count++] = insn->lhs.name;
    }
  }
  write_operand(e, &insn->dest, out);
}

static const char *called_function(Enc *e, const IRInstruction *insn) {
  if (!e->function_count || (!insn->text && !is_name(&insn->lhs))) {
    return NULL;
  }
  BoundsValue target = insn->text
                           ? read_symbol(e, var_id(e, insn->text), 0)
                           : read_operand(e, &insn->lhs);
  for (size_t i = 0; i < e->function_count; i++) {
    if (target.object == BOUNDS_NO_OBJECT &&
        e->function_terms[i] == target.term) {
      return e->function_names[i];
    }
  }
  return NULL;
}

static long long access_size(const IRInstruction *insn) {
  return insn->rhs.kind == IR_OPERAND_INT ? insn->rhs.int_value : 0;
}

static void step_load(Enc *e, const IRInstruction *insn) {
  long long size = access_size(insn);
  BoundsValue address = read_operand(e, &insn->lhs);
  note_access(e, address, size, 0);
  check_use(e, address, 0);
  note_touch(e, address, size, 0);
  if (insn->is_float || (size != 1 && size != 2 && size != 4 && size != 8)) {
    write_operand(e, &insn->dest, plain(opaque(e, "o:load")));
    return;
  }
  write_operand(e, &insn->dest,
                load_cell(e, address, (int)size, insn->is_unsigned));
}

static void settle_copies(Enc *e, const IROperand *stored) {
  if (stored->kind != IR_OPERAND_TEMP || !stored->name) {
    return;
  }
  for (size_t i = 0; i < e->suspect_count; i++) {
    BoundsSite *site = &e->out->sites[e->suspects[i]];
    const IRInstruction *read = &e->insns[site->read_pc];
    if (read->op == IR_OP_LOAD && read->dest.kind == IR_OPERAND_TEMP &&
        read->dest.name && strcmp(read->dest.name, stored->name) == 0) {
      site->fault = smt_false(e->ctx);
    }
  }
}

static void step_store(Enc *e, const IRInstruction *insn) {
  long long size = access_size(insn);
  BoundsValue address = read_operand(e, &insn->dest);
  BoundsValue value = read_operand(e, &insn->lhs);
  BoundsValue source = value;
  if (is_name(&insn->lhs) && value.object != BOUNDS_NO_OBJECT &&
      var_of(e, insn->lhs.name)->object == value.object) {
    value = plain(opaque(e, "o:copy"));
  }
  note_access(e, address, size, 1);
  check_use(e, address, 1);
  note_touch(e, address, size, 1);
  settle_copies(e, &insn->lhs);
  if (insn->is_float || (size != 1 && size != 2 && size != 4 && size != 8)) {
    if (!insn->is_float && size > 8 &&
        copy_cells_at(e, address, source, size)) {
      return;
    }
    settle_suspects(e, address);
    mark_written(e, address.object);
    note_write(e, address.object);
    if (address.object == BOUNDS_NO_OBJECT) {
      forget_shared_memory(e);
    } else {
      store_through(e, address.object);
    }
    return;
  }
  e->exact_write = 1;
  store_cell(e, address, (int)size, value);
  e->exact_write = 0;
}

static void summary_map(Enc *e, const BoundsSummary *s,
                        const BoundsValue *args, BoundsTermMap *map) {
  for (size_t p = 0; p < s->parameter_count; p++) {
    bounds_map_put(map, s->parameters[p], as_word(e, args[p]));
  }
  if (e->entry_owner == s) {
    for (size_t i = 0; i < s->entry_count; i++) {
      bounds_map_put(map, s->entries[i].var, e->entry_values[i]);
    }
  }
}

static void prepare_entries(Enc *e, const BoundsSummary *s,
                            const BoundsValue *args, size_t count) {
  free(e->entry_values);
  e->entry_values = NULL;
  e->entry_owner = NULL;
  if (!s || !s->entry_count) {
    return;
  }
  e->entry_values = malloc(s->entry_count * sizeof(SmtTerm));
  for (size_t i = 0; i < s->entry_count; i++) {
    const BoundsEntry *in = &s->entries[i];
    BoundsValue at = (size_t)in->parameter < count
                         ? args[in->parameter]
                         : plain(opaque(e, "o:load"));
    if (at.object == BOUNDS_NO_OBJECT) {
      e->entry_values[i] = opaque(e, "o:load");
      continue;
    }
    at.term = smt_mk2(e->ctx, SMT_K_BVADD, at.term,
                      smt_bv_i64(e->ctx, 64, in->offset));
    e->entry_values[i] = as_word(e, load_cell(e, at, in->size, 1));
  }
  e->entry_owner = s;
}

static void unchecked_through_call(Enc *e, const BoundsSummary *s,
                                   const BoundsSummarySite *in,
                                   const IRInstruction *insn,
                                   const BoundsValue *args) {
  int a = in->object_parameter;
  int object = args[a].object;
  const BoundsObject *o = &e->out->objects[object];
  if (e->quiet || e->replaying || o->kind != BOUNDS_HEAP || o->nullable != 1 ||
      tested_holds(e, o->tested)) {
    return;
  }
  BoundsTermMap map = {0};
  summary_map(e, s, args, &map);
  bounds_map_put(&map, s->parameters[a], word(e, 0));
  for (size_t k = 0; k < in->pass_count; k++) {
    bounds_map_put(&map, in->passes[k], opaque(e, "k:pass"));
  }
  SmtTerm when = bounds_copy_term(s->ctx, e->ctx, in->reach, &map);
  bounds_map_free(&map);
  if (when == smt_false(e->ctx)) {
    return;
  }
  SmtTerm saved = e->reach;
  e->reach = smt_and(e->ctx, saved, when);
  BoundsSite *site = check_unchecked(e, pointing(object, word(e, 0)),
                                     in->store ? "writes" : "reads");
  e->reach = saved;
  if (site) {
    site->callee = insn->text;
    site->call_location = insn->location;
    site->note_location = in->location;
    site->function = in->function;
  }
}

static void apply_summary_sites(Enc *e, const BoundsSummary *s,
                                const IRInstruction *insn,
                                const BoundsValue *args) {
  SmtCtx *from = s->ctx;
  for (size_t i = 0; i < s->site_count && !e->replaying; i++) {
    const BoundsSummarySite *in = &s->sites[i];
    const BoundsValue *through = NULL;
    SmtTerm shift = 0, extent = 0;
    if (in->object_parameter >= 0) {
      through = &args[in->object_parameter];
      if (through->object == BOUNDS_NO_OBJECT) {
        continue;
      }
      const BoundsObject *o = &e->out->objects[through->object];
      if (!o->size && o->kind != BOUNDS_PARAMETER) {
        continue;
      }
      shift = through->term;
      extent = o->size;
    }
    BoundsTermMap map = {0};
    summary_map(e, s, args, &map);
    SmtTerm *passes = NULL;
    if (in->pass_count) {
      passes = malloc(in->pass_count * sizeof(SmtTerm));
    }
    for (size_t k = 0; k < in->pass_count; k++) {
      passes[k] = opaque(e, "k:pass");
      bounds_map_put(&map, in->passes[k], passes[k]);
    }
    SmtTerm index = bounds_copy_term(from, e->ctx, in->index, &map);
    SmtTerm reach = bounds_copy_term(from, e->ctx, in->reach, &map);
    SmtTerm length =
        in->length ? bounds_copy_term(from, e->ctx, in->length, &map) : 0;
    if (!through) {
      extent = bounds_copy_term(from, e->ctx, in->extent, &map);
    } else {
      index = smt_mk2(e->ctx, SMT_K_BVADD, index, shift);
    }
    bounds_map_free(&map);
    SmtTerm here = smt_and(e->ctx, e->reach, reach);
    if (here == smt_false(e->ctx)) {
      free(passes);
      continue;
    }
    BoundsSite *site = add_site(e, index, extent, in->width);
    site->length = length;
    site->reach = here;
    site->call_reach = e->reach;
    site->callee = insn->text;
    site->call_location = insn->location;
    site->location = in->location;
    site->function = in->function;
    site->text = in->text;
    site->passes = passes;
    site->pass_count = in->pass_count;
    site->via_marker = in->marker;
    site->via_function = (size_t)(s - e->out->summaries->items);
    site->store = in->store;
    site->object_name = in->object_name;
    if (through) {
      site->object = through->object;
      site->object_name = e->out->objects[through->object].name;
      unchecked_through_call(e, s, in, insn, args);
    }
    if (through && !in->store && !in->pass_count && !in->length &&
        !s->writes_argument[in->object_parameter]) {
      BoundsSite *read = check_unwritten(
          e, pointing(through->object, index), 0, reach);
      if (read) {
        read->callee = insn->text;
        read->call_location = insn->location;
        read->note_location = in->location;
        read->function = in->function;
      }
    }
  }
}

static BoundsValue named_global(Enc *e, const char *name) {
  Var *g = var_of(e, name);
  const IRModuleSymbol *sym = NULL;
  int object = g->declared || g->parameter ? BOUNDS_NO_OBJECT
                                           : global_object(e, g, &sym);
  return object == BOUNDS_NO_OBJECT ? plain(0) : pointing(object, word(e, 0));
}

static BoundsValue summary_result(Enc *e, const BoundsSummary *s,
                                  const BoundsValue *args) {
  if (!s->returns_known) {
    return plain(opaque(e, "o:result"));
  }
  BoundsTermMap map = {0};
  summary_map(e, s, args, &map);
  SmtTerm *vars = NULL;
  unsigned var_count = bounds_free_vars(s->ctx, s->result, &vars);
  for (unsigned i = 0; i < var_count; i++) {
    if (!bounds_map_has(&map, vars[i]) && bounds_var_is(s->ctx, vars[i], "o:")) {
      SmtSort sort = smt_term_sort(s->ctx, vars[i]);
      SmtSort here = smt_sort_is_bool(s->ctx, sort)
                         ? smt_bool_sort(e->ctx)
                         : smt_bv_sort(e->ctx, smt_sort_width(s->ctx, sort));
      bounds_map_put(&map, vars[i], smt_fresh(e->ctx, "o:result", here));
    }
  }
  free(vars);
  SmtTerm t = bounds_copy_term(s->ctx, e->ctx, s->result, &map);
  bounds_map_free(&map);
  if (s->result_global) {
    BoundsValue g = named_global(e, s->result_global);
    if (g.object == BOUNDS_NO_OBJECT) {
      return plain(opaque(e, "o:result"));
    }
    g.term = t;
    return g;
  }
  if (s->result_parameter < 0) {
    return plain(t);
  }
  BoundsValue through = args[s->result_parameter];
  through.term = smt_mk2(e->ctx, SMT_K_BVADD, through.term, t);
  return through;
}

static BoundsValue resolve_path(Enc *e, const BoundsPath *path,
                                const BoundsValue *args, size_t count);

static BoundsValue summary_fields(Enc *e, const BoundsSummary *s,
                                  const BoundsValue *args, size_t count) {
  long long size = 0;
  for (int i = 0; i < s->field_count; i++) {
    if (s->fields[i].offset + 8 > size) {
      size = s->fields[i].offset + 8;
    }
  }
  int record = add_object(e, BOUNDS_LITERAL, word(e, (uint64_t)size), NULL);
  BoundsTermMap map = {0};
  for (size_t p = 0; p < s->parameter_count && p < count; p++) {
    bounds_map_put(&map, s->parameters[p], as_word(e, args[p]));
  }
  if (e->entry_owner == s) {
    for (size_t i = 0; i < s->entry_count; i++) {
      bounds_map_put(&map, s->entries[i].var, e->entry_values[i]);
    }
  }
  for (int i = 0; i < s->field_count; i++) {
    const BoundsField *field = &s->fields[i];
    if (field->dead) {
      int dead = add_object(e, BOUNDS_HEAP, 0, field->dead);
      e->out->objects[dead].frame = field->frame;
      e->out->objects[dead].location = field->location;
      free_under(e, dead, smt_true(e->ctx), field->location);
      Cell cell = {record, 8, field->offset, pointing(dead, word(e, 0)), 0};
      cell_insert(&e->cells, cell);
      continue;
    }
    BoundsValue v = resolve_path(e, &field->path, args, count);
    if (v.object == BOUNDS_NO_OBJECT) {
      continue;
    }
    SmtTerm shift =
        field->term
            ? bounds_copy_term(s->ctx, e->ctx, field->term, &map)
            : opaque(e, "o:field");
    v.term = smt_mk2(e->ctx, SMT_K_BVADD, v.term, shift);
    Cell cell = {record, 8, field->offset, v, 0};
    cell_insert(&e->cells, cell);
  }
  bounds_map_free(&map);
  return pointing(record, word(e, 0));
}

static void mark_rewritten(Enc *e, int object) {
  BoundsObject *objects = e->out->objects;
  objects[object].rewritten = 1;
  for (size_t i = 0; i < e->out->object_count; i++) {
    for (int at = (int)i; at != BOUNDS_NO_OBJECT && objects[at].kind == BOUNDS_DEREF;
         at = objects[at].parent) {
      if (objects[at].parent == object) {
        objects[i].rewritten = 1;
        break;
      }
    }
  }
}

static int writes_exactly(const BoundsSummary *s, size_t i) {
  return s && s->exact_writes && s->exact_writes[i];
}

static int linear_step(const SmtCtx *ctx, SmtTerm t, SmtTerm pass,
                       uint64_t *step, unsigned *width, int depth) {
  if (t == pass) {
    *step = 1;
    return 1;
  }
  if (depth == 0) {
    return 0;
  }
  SmtKind kind = smt_term_kind(ctx, t);
  unsigned n = smt_term_nargs(ctx, t);
  if (kind == SMT_K_CONST || kind == SMT_K_VAR || n == 0) {
    *step = 0;
    return 1;
  }
  uint64_t a = 0, b = 0;
  if (kind == SMT_K_BVADD || kind == SMT_K_BVSUB) {
    uint64_t sum = 0;
    for (unsigned i = 0; i < n; i++) {
      if (!linear_step(ctx, smt_term_arg(ctx, t, i), pass, &a, width,
                       depth - 1)) {
        return 0;
      }
      sum = kind == SMT_K_BVSUB && i ? sum - a : sum + a;
    }
    *step = sum;
    return 1;
  }
  if (kind == SMT_K_BVNEG) {
    if (!linear_step(ctx, smt_term_arg(ctx, t, 0), pass, &a, width, depth - 1)) {
      return 0;
    }
    *step = (uint64_t)0 - a;
    return 1;
  }
  if ((kind == SMT_K_BVMUL || kind == SMT_K_BVSHL) && n == 2) {
    SmtTerm x = smt_term_arg(ctx, t, 0), y = smt_term_arg(ctx, t, 1);
    uint64_t words[4] = {0};
    if (kind == SMT_K_BVMUL && smt_term_is_const(ctx, x)) {
      SmtTerm swap = x;
      x = y;
      y = swap;
    }
    if (!smt_term_is_const(ctx, y) || !smt_term_const_words(ctx, y, words) ||
        !linear_step(ctx, x, pass, &a, width, depth - 1)) {
      return 0;
    }
    if (kind == SMT_K_BVSHL && words[0] >= 64) {
      return 0;
    }
    *step = kind == SMT_K_BVMUL ? a * words[0] : a << words[0];
    return 1;
  }
  if (kind == SMT_K_SEXT || kind == SMT_K_ZEXT || kind == SMT_K_EXTRACT) {
    SmtTerm x = smt_term_arg(ctx, t, 0);
    if (!linear_step(ctx, x, pass, &b, width, depth - 1)) {
      return 0;
    }
    unsigned w = smt_sort_width(ctx, smt_term_sort(ctx, x));
    unsigned out = smt_sort_width(ctx, smt_term_sort(ctx, t));
    if (kind == SMT_K_EXTRACT && out < w) {
      w = out;
    }
    if (b && w < *width) {
      *width = w;
    }
    *step = b;
    return 1;
  }
  if (!smt_term_contains((SmtCtx *)ctx, t, pass)) {
    *step = 0;
    return 1;
  }
  return 0;
}

static int field_step(const BoundsSummary *s, const BoundsSummarySite *in,
                      long long *stride) {
  uint64_t step = 0;
  unsigned width = 64;
  if (in->pass_count != 1u || in->length || in->width == 0 ||
      !linear_step(s->ctx, in->index, in->passes[0], &step, &width, 24)) {
    return 0;
  }
  long long k = (long long)step;
  if (k < 0) {
    k = -k;
  }
  if (k <= 0 || (unsigned long long)in->width >= (unsigned long long)k ||
      (k & (k - 1)) != 0 || (width < 63 && k > (1ll << width))) {
    return 0;
  }
  *stride = k;
  return 1;
}

static void mark_summary_writes(Enc *e, const BoundsSummary *s, size_t a,
                                const BoundsValue *args) {
  BoundsValue through = args[a];
  for (size_t i = 0; i < s->site_count; i++) {
    const BoundsSummarySite *in = &s->sites[i];
    if (in->object_parameter != (int)a || !in->store) {
      continue;
    }
    long long stride = 0;
    if (in->pass_count && !field_step(s, in, &stride)) {
      mark_written(e, through.object);
      return;
    }
    BoundsTermMap map = {0};
    summary_map(e, s, args, &map);
    if (stride) {
      bounds_map_put(&map, in->passes[0], word(e, 0));
    }
    SmtTerm index = bounds_copy_term(s->ctx, e->ctx, in->index, &map);
    SmtTerm reach = bounds_copy_term(s->ctx, e->ctx, in->reach, &map);
    bounds_map_free(&map);
    index = smt_mk2(e->ctx, SMT_K_BVADD, index, through.term);
    if (stride) {
      mark_field_written(e, through.object, index, stride, (long long)in->width);
      continue;
    }
    mark_written_when(e, pointing(through.object, index), (int)in->width,
                      reach == smt_true(e->ctx) ? 0 : reach);
  }
}

static void call_writes(Enc *e, const BoundsSummary *s, const BoundsValue *args,
                        size_t count) {
  int shared = !s || s->writes_shared;
  for (size_t i = 0; !shared && i < s->written_global_count; i++) {
    const IRModuleSymbol *sym = NULL;
    int object = global_object(e, var_of(e, s->written_globals[i]), &sym);
    if (object == BOUNDS_NO_OBJECT) {
      shared = 1;
      break;
    }
    note_write(e, object);
    kill_objects(e, dies_by_alias, &object);
    kill_objects(e, dies_if_same, &object);
  }
  if (shared) {
    note_write(e, BOUNDS_NO_OBJECT);
    forget_shared_memory(e);
  }
  for (size_t i = 0; i < count; i++) {
    if (args[i].object == BOUNDS_NO_OBJECT ||
        (s && !s->writes_argument[i])) {
      continue;
    }
    if (writes_exactly(s, i)) {
      e->exact_write = 1;
      note_write(e, args[i].object);
      e->exact_write = 0;
      mark_summary_writes(e, s, i, args);
    } else {
      note_write(e, args[i].object);
      mark_written(e, args[i].object);
    }
    mark_rewritten(e, args[i].object);
    kill_objects(e, dies_by_alias, &args[i].object);
    kill_objects(e, dies_if_same, &args[i].object);
  }
}

static int block_call_writes(Enc *e, const char *name, const BoundsValue *args,
                             size_t count) {
  if (count != 3u) {
    return 0;
  }
  if (strcmp(name, "memcmp") == 0) {
    for (size_t i = 0; i < 2u && !e->quiet; i++) {
      escape_held(e, args[i].object);
    }
    return 1;
  }
  if ((strcmp(name, "memcpy") != 0 && strcmp(name, "memmove") != 0 &&
       strcmp(name, "memset") != 0) ||
      args[0].object == BOUNDS_NO_OBJECT) {
    return 0;
  }
  for (size_t i = 0; i < 2u && !e->quiet; i++) {
    escape_held(e, args[i].object);
  }
  note_write(e, args[0].object);
  mark_written(e, args[0].object);
  mark_rewritten(e, args[0].object);
  kill_objects(e, dies_by_alias, &args[0].object);
  kill_objects(e, dies_if_same, &args[0].object);
  return 1;
}

static int location_stays(Enc *e, const BoundsObject *o) {
  if (o->kind != BOUNDS_DEREF || o->parent == BOUNDS_NO_OBJECT) {
    return 0;
  }
  for (size_t i = e->here_count; i > 0; i--) {
    const Here *here = &e->here[i - 1u];
    if (here->id != o->was_loop) {
      continue;
    }
    const LoopFacts *facts = loop_facts_of(e, here->header, here->end);
    return !facts->changes && !loop_writes(e, facts, o->parent);
  }
  return 0;
}

static void free_entry_value(Enc *e, int object, SmtTerm when) {
  const BoundsObject *o = &e->out->objects[object];
  if (o->was == BOUNDS_NO_OBJECT || !o->was_loop) {
    return;
  }
  SmtTerm pass = e->out->loops[o->was_loop - 1u].pass;
  if (!pass) {
    return;
  }
  int was = o->was;
  SmtTerm before = freed_of(e, was);
  SmtTerm first = location_stays(e, o)
                      ? when
                      : smt_and(e->ctx, when, smt_eq(e->ctx, pass, word(e, 0)));
  Status *s = status_of(e, was);
  s->freed = smt_or(e->ctx, before, first);
  if (before == smt_false(e->ctx)) {
    s->freed_at = e->insns[e->pc].location;
  }
}

static void free_sides(Enc *e, int object, SmtTerm when) {
  const BoundsObject *o = &e->out->objects[object];
  if (o->kind == BOUNDS_UNION) {
    SmtTerm side = o->when;
    int either = o->either, or_else = o->or_else;
    free_sides(e, either, smt_and(e->ctx, when, side));
    free_sides(e, or_else, smt_and(e->ctx, when, smt_not(e->ctx, side)));
    return;
  }
  if (o->kind == BOUNDS_LOCAL || o->kind == BOUNDS_GLOBAL ||
      o->kind == BOUNDS_LITERAL) {
    add_check(e, BOUNDS_CHECK_BAD_FREE, when, object);
  }
}

static void step_free(Enc *e, const IRInstruction *insn, BoundsValue p) {
  if (e->quiet || p.object == BOUNDS_NO_OBJECT) {
    return;
  }
  const BoundsObject *o = &e->out->objects[p.object];
  if (o->kind == BOUNDS_LOCAL || o->kind == BOUNDS_GLOBAL ||
      o->kind == BOUNDS_LITERAL) {
    add_check(e, BOUNDS_CHECK_BAD_FREE, smt_true(e->ctx), p.object);
    return;
  }
  if (o->kind == BOUNDS_UNION) {
    free_sides(e, p.object, smt_true(e->ctx));
  }
  if (o->kind == BOUNDS_HEAP) {
    BoundsSite *site =
        add_check(e, BOUNDS_CHECK_BAD_FREE,
                  smt_not(e->ctx, smt_eq(e->ctx, p.term, word(e, 0))), p.object);
    if (site) {
      site->what = "inside";
      site->origin = o->location;
    }
  }
  SmtTerm freed = freed_of(e, p.object);
  if (o->kind == BOUNDS_PARAMETER || o->kind == BOUNDS_DEREF ||
      o->kind == BOUNDS_UNION) {
    freed = smt_and(e->ctx, freed,
                    smt_fresh(e->ctx, "c:nonnull", smt_bool_sort(e->ctx)));
  }
  BoundsSite *site = add_check(e, BOUNDS_CHECK_DOUBLE_FREE, freed, p.object);
  if (site) {
    site->origin = freed_where(e, p.object);
  }
  note_loop_use(e, p.object, BOUNDS_CHECK_DOUBLE_FREE, NULL);
  free_under(e, p.object, smt_true(e->ctx), insn->location);
  record_free(e, p, e->reach);
  free_entry_value(e, p.object, smt_true(e->ctx));
}

static void note_allocation(Enc *e, int object, const IRInstruction *insn,
                            int unwritten) {
  BoundsObject *o = &e->out->objects[object];
  o->allocated = 1;
  o->unwritten = unwritten;
  o->location = insn->location;
  if (e->quiet) {
    return;
  }
  Status *s = status_of(e, object);
  s->live = smt_true(e->ctx);
  if (unwritten) {
    s->written = smt_false(e->ctx);
  }
}

static void step_realloc(Enc *e, const IRInstruction *insn,
                         const BoundsValue *args) {
  BoundsValue old = args[0];
  int object = add_object(e, BOUNDS_HEAP, as_word(e, args[1]), NULL);
  note_allocation(e, object, insn, 0);
  e->out->objects[object].allocator = insn->text;
  if (e->quiet) {
    write_operand(e, &insn->dest, pointing(object, word(e, 0)));
    return;
  }
  SmtTerm moved = smt_fresh(e->ctx, "c:resized", smt_bool_sort(e->ctx));
  status_of(e, object)->live = moved;
  if (old.object != BOUNDS_NO_OBJECT) {
    const BoundsObject *o = &e->out->objects[old.object];
    if (o->kind == BOUNDS_LOCAL || o->kind == BOUNDS_GLOBAL ||
        o->kind == BOUNDS_LITERAL) {
      add_check(e, BOUNDS_CHECK_BAD_FREE, smt_true(e->ctx), old.object);
    } else {
      SmtTerm freed = freed_of(e, old.object);
      if (o->kind == BOUNDS_PARAMETER || o->kind == BOUNDS_DEREF ||
          o->kind == BOUNDS_UNION) {
        freed = smt_and(e->ctx, freed,
                        smt_fresh(e->ctx, "c:nonnull", smt_bool_sort(e->ctx)));
      }
      BoundsSite *site =
          add_check(e, BOUNDS_CHECK_DOUBLE_FREE, freed, old.object);
      if (site) {
        site->origin = freed_where(e, old.object);
      }
      note_loop_use(e, old.object, BOUNDS_CHECK_DOUBLE_FREE, NULL);
      free_under(e, old.object, moved, insn->location);
      record_free(e, old, smt_and(e->ctx, e->reach, moved));
      free_entry_value(e, old.object, moved);
    }
  }
  write_operand(e, &insn->dest,
                merged(e, moved, pointing(object, word(e, 0)),
                       plain(word(e, 0))));
}

static int step_allocation(Enc *e, const IRInstruction *insn,
                           const BoundsValue *args) {
  SmtTerm size = 0;
  int unwritten = 0;
  if (strcmp(insn->text, "malloc") == 0 && insn->argument_count == 1u) {
    size = as_word(e, args[0]);
    unwritten = 1;
  } else if (strcmp(insn->text, "calloc") == 0 && insn->argument_count == 2u) {
    size = smt_mk2(e->ctx, SMT_K_BVMUL, as_word(e, args[0]),
                   as_word(e, args[1]));
  } else if (strcmp(insn->text, "realloc") == 0 &&
             insn->argument_count == 2u) {
    step_realloc(e, insn, args);
    return 1;
  } else {
    if (strcmp(insn->text, "free") != 0) {
      return 0;
    }
    if (insn->argument_count == 1u) {
      step_free(e, insn, args[0]);
    }
    return 1;
  }
  int object = add_object(e, BOUNDS_HEAP, size, NULL);
  note_allocation(e, object, insn, unwritten);
  e->out->objects[object].nullable = 1;
  e->out->objects[object].allocator = insn->text;
  e->out->objects[object].tested =
      smt_fresh(e->ctx, "c:tested", smt_bool_sort(e->ctx));
  write_operand(e, &insn->dest, pointing(object, word(e, 0)));
  return 1;
}

static const char *const STRING_BUILDERS[] = {
    "mettle_string_concat",    "mettle_string_from_uint",
    "mettle_string_from_int",  "mettle_string_from_char",
    "mettle_string_from_cstring", "mettle_string_from_bool",
    "mettle_string_from_f64"};

static int step_runtime_string(Enc *e, const IRInstruction *insn,
                               const BoundsValue *args) {
  if (strcmp(insn->text, "mettle_string_free") == 0) {
    if (insn->argument_count == 1u && args[0].object != BOUNDS_NO_OBJECT) {
      BoundsValue chars = load_cell(e, args[0], 8, 1);
      if (chars.object != BOUNDS_NO_OBJECT &&
          e->out->objects[chars.object].kind != BOUNDS_LITERAL &&
          !e->quiet) {
        free_under(e, chars.object, smt_true(e->ctx), insn->location);
        record_event(e, 0, chars.object, e->reach);
        free_entry_value(e, chars.object, smt_true(e->ctx));
      }
    }
    return 1;
  }
  size_t n = sizeof(STRING_BUILDERS) / sizeof(STRING_BUILDERS[0]);
  size_t k = 0;
  while (k < n && strcmp(insn->text, STRING_BUILDERS[k]) != 0) {
    k++;
  }
  if (k == n) {
    return 0;
  }
  int chars = add_object(e, BOUNDS_HEAP, 0, NULL);
  e->out->objects[chars].location = insn->location;
  int record = add_object(e, BOUNDS_LITERAL, word(e, 16), NULL);
  Cell text = {record, 8, 0, pointing(chars, word(e, 0)), 0};
  Cell length = {record, 8, 8, plain(opaque(e, "o:length")), 0};
  cell_insert(&e->cells, text);
  cell_insert(&e->cells, length);
  write_operand(e, &insn->dest, pointing(record, word(e, 0)));
  return 1;
}

static SmtTerm instantiate(Enc *e, const BoundsSummary *s,
                           const BoundsPathEvent *ev, const BoundsValue *args) {
  SmtCtx *from = s->ctx;
  SmtTerm maybe =
      ev->maybe ? smt_fresh(e->ctx, "c:maybe", smt_bool_sort(e->ctx)) : 0;
  if (maybe && ev->result_when && e->link_count < ENC_LINKS) {
    e->link_maybe[e->link_count] = maybe;
    BoundsTermMap none = {0};
    e->link_value[e->link_count] =
        bounds_copy_term(from, e->ctx, ev->result_when, &none);
    bounds_map_free(&none);
    e->link_count++;
  }
  if (ev->reach == smt_true(from)) {
    return maybe ? maybe : smt_true(e->ctx);
  }
  BoundsTermMap map = {0};
  summary_map(e, s, args, &map);
  for (unsigned i = 0; i < ev->var_count; i++) {
    SmtTerm var = ev->vars[i];
    if (bounds_map_has(&map, var)) {
      continue;
    }
    SmtSort sort = smt_term_sort(from, var);
    SmtSort here = smt_sort_is_bool(from, sort)
                       ? smt_bool_sort(e->ctx)
                       : smt_bv_sort(e->ctx, smt_sort_width(from, sort));
    const char *prefix = bounds_var_is(from, var, "g:") ? "g:call" : "c:";
    bounds_map_put(&map, var, smt_fresh(e->ctx, prefix, here));
  }
  SmtTerm reach = bounds_copy_term(from, e->ctx, ev->reach, &map);
  if (ev->defined) {
    e->out->facts = smt_and(e->ctx, e->out->facts,
                            bounds_copy_term(from, e->ctx, ev->defined, &map));
  }
  bounds_map_free(&map);
  return maybe ? smt_and(e->ctx, maybe, reach) : reach;
}

static BoundsValue resolve_path(Enc *e, const BoundsPath *path,
                                const BoundsValue *args, size_t count) {
  BoundsValue v = plain(0);
  if (path->parameter >= 0) {
    if ((size_t)path->parameter >= count) {
      return plain(0);
    }
    v = args[path->parameter];
  } else {
    Var *g = var_of(e, path->global);
    const IRModuleSymbol *sym = NULL;
    if (g->declared || g->parameter) {
      return plain(0);
    }
    int object = global_object(e, g, &sym);
    if (object == BOUNDS_NO_OBJECT) {
      return plain(0);
    }
    v = pointing(object, word(e, 0));
  }
  for (int i = 0; i < path->depth; i++) {
    if (v.object == BOUNDS_NO_OBJECT) {
      return plain(0);
    }
    BoundsValue at =
        pointing(v.object, smt_mk2(e->ctx, SMT_K_BVADD, v.term,
                                   smt_bv_i64(e->ctx, 64, path->offset[i])));
    v = load_cell(e, at, 8, 1);
  }
  return v;
}

static void call_site(BoundsSite *site, const IRInstruction *insn,
                      const BoundsPathEvent *ev) {
  if (!site) {
    return;
  }
  site->callee = insn->text;
  site->call_location = insn->location;
  site->note_location = ev->location;
  site->function = ev->function;
}

static void apply_frees(Enc *e, const BoundsSummary *s,
                        const IRInstruction *insn, const BoundsValue *args) {
  SmtCtx *ctx = e->ctx;
  for (size_t i = 0; i < s->free_count; i++) {
    const BoundsPathEvent *ev = &s->frees[i];
    BoundsValue x = resolve_path(e, &ev->path, args, insn->argument_count);
    if (x.object == BOUNDS_NO_OBJECT) {
      continue;
    }
    int kind = e->out->objects[x.object].kind;
    SmtTerm reach = instantiate(e, s, ev, args);
    if (kind == BOUNDS_LOCAL || kind == BOUNDS_GLOBAL ||
        kind == BOUNDS_LITERAL) {
      call_site(add_check(e, BOUNDS_CHECK_BAD_FREE, reach, x.object), insn, ev);
      continue;
    }
    BoundsValue at = x;
    if (ev->at_known == 1) {
      at.term = smt_mk2(ctx, SMT_K_BVADD, x.term, smt_bv_i64(ctx, 64, ev->at));
    }
    if (kind == BOUNDS_HEAP && ev->at_known == 1) {
      BoundsSite *inside = add_check(
          e, BOUNDS_CHECK_BAD_FREE,
          smt_and(ctx, reach, smt_not(ctx, smt_eq(ctx, at.term, word(e, 0)))),
          x.object);
      if (inside) {
        inside->what = "inside";
        inside->origin = e->out->objects[x.object].location;
      }
      call_site(inside, insn, ev);
    }
    SmtTerm freed = freed_of(e, x.object);
    if (kind == BOUNDS_PARAMETER || kind == BOUNDS_DEREF ||
        kind == BOUNDS_UNION) {
      freed = smt_and(ctx, freed,
                      smt_fresh(ctx, "c:nonnull", smt_bool_sort(ctx)));
    }
    BoundsSite *site = add_check(e, BOUNDS_CHECK_DOUBLE_FREE,
                                 smt_and(ctx, freed, reach), x.object);
    if (site) {
      site->origin = freed_where(e, x.object);
    }
    call_site(site, insn, ev);
    note_loop_use(e, x.object, BOUNDS_CHECK_DOUBLE_FREE, NULL);
    free_under(e, x.object, reach, insn->location);
    if (ev->at_known == 1) {
      record_free(e, at, smt_and(ctx, e->reach, reach));
    } else {
      BoundsPathEvent *mine =
          record_event(e, 0, x.object, smt_and(ctx, e->reach, reach));
      if (mine) {
        mine->at_known = 0;
      }
    }
    free_entry_value(e, x.object, reach);
  }
}

static void apply_uses(Enc *e, const BoundsSummary *s,
                       const IRInstruction *insn, const BoundsValue *args) {
  SmtCtx *ctx = e->ctx;
  for (size_t i = 0; i < s->use_count; i++) {
    const BoundsPathEvent *ev = &s->uses[i];
    BoundsValue x = resolve_path(e, &ev->path, args, insn->argument_count);
    BoundsPath path;
    SmtTerm freed = x.object != BOUNDS_NO_OBJECT ? freed_of(e, x.object)
                                                 : smt_false(ctx);
    SmtTerm null = null_fault(e, x);
    int carried = x.object != BOUNDS_NO_OBJECT && path_of(e, x.object, &path);
    note_loop_use(e, x.object, BOUNDS_CHECK_FREED_USE, "uses");
    if (freed == smt_false(ctx) && !null && !carried) {
      continue;
    }
    SmtTerm reach = instantiate(e, s, ev, args);
    BoundsSite *site = add_check(e, BOUNDS_CHECK_FREED_USE,
                                 smt_and(ctx, freed, reach), x.object);
    if (site) {
      site->origin = freed_where(e, x.object);
      site->what = "uses";
    }
    call_site(site, insn, ev);
    if (null && !ev->maybe) {
      site = add_check(e, BOUNDS_CHECK_NULL, smt_and(ctx, null, reach),
                       x.object);
      if (site) {
        site->what = "uses";
      }
      call_site(site, insn, ev);
    }
    if (carried) {
      record_event(e, 1, x.object, smt_and(ctx, e->reach, reach));
    }
  }
}

static void apply_temporal(Enc *e, const BoundsSummary *s,
                           const IRInstruction *insn, const BoundsValue *args) {
  if (e->quiet) {
    return;
  }
  apply_uses(e, s, insn, args);
  apply_frees(e, s, insn, args);
}

static void hand_over(Enc *e, int object) {
  escape_held(e, object);
  mark_written(e, object);
  for (size_t k = 0; object != BOUNDS_NO_OBJECT && k < e->cells.count; k++) {
    if (e->cells.items[k].object == object) {
      mark_written(e, e->cells.items[k].value.object);
    }
  }
}

static void apply_keeps(Enc *e, const BoundsSummary *s,
                        const IRInstruction *insn, const BoundsValue *args) {
  for (size_t i = 0; i < s->keep_count; i++) {
    const BoundsPathEvent *ev = &s->keeps[i];
    if (ev->maybe || ev->reach != smt_true(s->ctx)) {
      continue;
    }
    BoundsValue into = plain(0);
    if (ev->global) {
      into = named_global(e, ev->global);
    } else {
      into = resolve_path(e, &ev->path, args, insn->argument_count);
    }
    if (into.object == BOUNDS_NO_OBJECT) {
      continue;
    }
    BoundsValue value;
    if (ev->dead) {
      int dead = add_object(e, BOUNDS_HEAP, 0, ev->dead);
      e->out->objects[dead].frame = ev->function;
      e->out->objects[dead].location = ev->location;
      free_under(e, dead, smt_true(e->ctx), ev->location);
      value = pointing(dead, word(e, 0));
    } else {
      if ((size_t)ev->source >= insn->argument_count ||
          args[ev->source].object == BOUNDS_NO_OBJECT) {
        continue;
      }
      value = args[ev->source];
      value.term = smt_mk2(e->ctx, SMT_K_BVADD, value.term,
                           smt_bv_i64(e->ctx, 64, ev->source_offset));
    }
    into.term = smt_mk2(e->ctx, SMT_K_BVADD, into.term,
                        smt_bv_i64(e->ctx, 64, ev->offset));
    store_cell(e, into, 8, value);
  }
}

static BoundsValue call_result(Enc *e, const BoundsSummary *s,
                               const IRInstruction *insn,
                               const BoundsValue *args) {
  BoundsValue result = plain(opaque(e, "o:result"));
  if (s->returns_known) {
    result = summary_result(e, s, args);
  } else if (s->returns_fresh && !e->quiet &&
             (!s->result_null || (s->result_null == 1 && s->null_when))) {
    SmtTerm size = 0;
    if (s->result_size) {
      BoundsTermMap map = {0};
      summary_map(e, s, args, &map);
      size = bounds_copy_term(s->ctx, e->ctx, s->result_size, &map);
      bounds_map_free(&map);
    }
    int object = add_object(e, BOUNDS_HEAP, size, NULL);
    note_allocation(e, object, insn, 0);
    if (s->result_nullable) {
      BoundsObject *o = &e->out->objects[object];
      o->nullable = 1;
      o->allocator = insn->text;
      o->tested = smt_fresh(e->ctx, "c:tested", smt_bool_sort(e->ctx));
    }
    if (s->result_null == 1) {
      SmtCtx *ctx = e->ctx;
      SmtTerm null = instantiate(e, s, s->null_when, args);
      SmtTerm base = opaque(e, "o:base");
      SmtTerm sane = smt_and(ctx, smt_mk2(ctx, SMT_K_BVULT, word(e, 65535), base),
                             smt_mk2(ctx, SMT_K_BVULT, base, word(e, 1ull << 47)));
      e->out->facts = smt_and(ctx, e->out->facts, smt_or(ctx, null, sane));
      e->out->objects[object].base = smt_ite(ctx, null, word(e, 0), base);
      status_of(e, object)->live = smt_not(ctx, null);
    }
    result = pointing(object, word(e, 0));
    for (int i = 0; i < s->out_count; i++) {
      const BoundsOut *out = &s->outs[i];
      if (out->parameter >= 0) {
        continue;
      }
      BoundsTermMap map = {0};
      summary_map(e, s, args, &map);
      SmtTerm value = bounds_copy_term(s->ctx, e->ctx, out->term, &map);
      bounds_map_free(&map);
      store_cell(e, pointing(object, smt_bv_i64(e->ctx, 64, out->offset)),
                 out->size, plain(value));
    }
  } else if (s->result_null == 2) {
    result = plain(word(e, 0));
  } else if (s->result_null == 1 && s->null_when && !e->quiet) {
    result = plain(smt_ite(e->ctx, instantiate(e, s, s->null_when, args),
                           word(e, 0), result.term));
  }
  if (s->field_count && !e->quiet) {
    result = summary_fields(e, s, args, insn->argument_count);
  }
  return result;
}

static void apply_outs(Enc *e, const BoundsSummary *s, const BoundsValue *args) {
  for (int i = 0; i < s->out_count; i++) {
    const BoundsOut *out = &s->outs[i];
    if (out->parameter < 0) {
      continue;
    }
    BoundsValue at = args[out->parameter];
    if (at.object == BOUNDS_NO_OBJECT) {
      continue;
    }
    BoundsTermMap map = {0};
    summary_map(e, s, args, &map);
    SmtTerm value = bounds_copy_term(s->ctx, e->ctx, out->term, &map);
    bounds_map_free(&map);
    at.term = smt_mk2(e->ctx, SMT_K_BVADD, at.term,
                      smt_bv_i64(e->ctx, 64, out->offset));
    e->exact_write = writes_exactly(s, (size_t)out->parameter);
    store_cell(e, at, out->size, plain(value));
    e->exact_write = 0;
  }
}

static int call_ends_path(Enc *e, const char *name, const BoundsSummary *s) {
  if (bounds_is_trap(name)) {
    e->trap = smt_or(e->ctx, e->trap, e->reach);
    e->reach = smt_false(e->ctx);
    return 1;
  }
  if (bounds_exits_process(name) || (s && s->never_returns)) {
    call_may_exit(e);
    e->reach = smt_false(e->ctx);
    return 1;
  }
  return 0;
}

static int step_runtime_call(Enc *e, const IRInstruction *insn,
                             const BoundsValue *args) {
  const char *name = insn->text;
  if (step_allocation(e, insn, args) || step_runtime_string(e, insn, args)) {
    return 1;
  }
  note_block_call(e, name, args, insn->argument_count);
  globals_may_be_read(e);
  if (!block_call_writes(e, name, args, insn->argument_count)) {
    return 0;
  }
  write_operand(e, &insn->dest, plain(opaque(e, "o:result")));
  return 1;
}

static void link_result(Enc *e, BoundsValue result) {
  SmtCtx *ctx = e->ctx;
  if (result.object != BOUNDS_NO_OBJECT || !result.term) {
    return;
  }
  for (size_t i = 0; i < e->link_count; i++) {
    SmtTerm same = smt_eq(ctx, smt_resize(ctx, result.term, 64, 1),
                          smt_resize(ctx, e->link_value[i], 64, 1));
    e->out->facts = smt_and(ctx, e->out->facts,
                            smt_or(ctx, smt_not(ctx, e->link_maybe[i]), same));
  }
}

static BoundsValue step_opaque_call(Enc *e, const IRInstruction *insn,
                                    const BoundsValue *args) {
  prepare_entries(e, NULL, args, insn->argument_count);
  for (size_t i = 0; i < insn->argument_count && !e->quiet; i++) {
    hand_over(e, args[i].object);
  }
  call_writes(e, NULL, args, insn->argument_count);
  return plain(opaque(e, "o:result"));
}

static BoundsValue step_summarized_call(Enc *e, BoundsSummary *s,
                                        const IRInstruction *insn,
                                        const BoundsValue *args) {
  prepare_entries(e, s, args, insn->argument_count);
  if (!e->quiet) {
    apply_summary_sites(e, s, insn, args);
    apply_temporal(e, s, insn, args);
  }
  for (size_t i = 0; i < insn->argument_count && !e->quiet; i++) {
    if (!s->writes_shared &&
        (!s->writes_argument[i] || writes_exactly(s, i))) {
      escape_held(e, args[i].object);
    } else {
      hand_over(e, args[i].object);
    }
  }
  call_writes(e, s, args, insn->argument_count);
  if (!e->quiet) {
    apply_keeps(e, s, insn, args);
    apply_outs(e, s, args);
  }
  BoundsValue result = call_result(e, s, insn, args);
  link_result(e, result);
  return result;
}

static void step_call(Enc *e, const IRInstruction *insn) {
  const char *name = insn->text;
  if (name && strncmp(name, "__mettle_", 9) == 0) {
    return;
  }
  BoundsSummary *s = name ? bounds_summary_of(e->out->summaries, name) : NULL;
  if (name && call_ends_path(e, name, s)) {
    return;
  }
  e->link_count = 0;
  BoundsValue *args =
      malloc((insn->argument_count + 1u) * sizeof(BoundsValue));
  for (size_t i = 0; i < insn->argument_count; i++) {
    args[i] = read_operand(e, &insn->arguments[i]);
  }
  if (name && !s) {
    if (step_runtime_call(e, insn, args)) {
      free(args);
      return;
    }
  } else {
    globals_may_be_read(e);
  }
  if (!name || (s && s->may_exit)) {
    call_may_exit(e);
  }
  BoundsValue result =
      summary_visible(e, s) && s->parameter_count == insn->argument_count
          ? step_summarized_call(e, s, insn, args)
          : step_opaque_call(e, insn, args);
  e->link_count = 0;
  write_operand(e, &insn->dest, result);
  free(args);
}

static void step_select(Enc *e, const IRInstruction *insn) {
  if (insn->text || insn->argument_count != 1u) {
    write_operand(e, &insn->dest, plain(opaque(e, "o:select")));
    return;
  }
  SmtTerm when = nonzero(e, read_operand(e, &insn->lhs));
  write_operand(e, &insn->dest,
                merged(e, when, read_operand(e, &insn->rhs),
                       read_operand(e, &insn->arguments[0])));
}

static int returned(Enc *e, BoundsValue result, int object) {
  if (result.object == object) {
    return 1;
  }
  if (result.object != BOUNDS_NO_OBJECT) {
    for (size_t i = 0; i < e->cells.count; i++) {
      if (e->cells.items[i].object == result.object &&
          e->cells.items[i].value.object == object) {
        return 1;
      }
    }
    return 0;
  }
  SmtTerm base = e->out->objects[object].base;
  return base && result.term && smt_term_contains(e->ctx, result.term, base);
}

static void check_leak(Enc *e, int object, SmtTerm reach, const char *how) {
  SmtCtx *ctx = e->ctx;
  if (e->replaying) {
    return;
  }
  const BoundsObject *o = &e->out->objects[object];
  int lost_global = strcmp(how, "overwrite") == 0 && o->kept_by_global &&
                    !o->escaped_other;
  SmtTerm fault = smt_and(
      ctx, live_of(e, object),
      smt_and(ctx, smt_not(ctx, freed_of(e, object)),
              lost_global ? smt_true(ctx)
                          : smt_not(ctx, escaped_of(e, object))));
  SmtTerm saved = e->reach;
  e->reach = reach;
  BoundsSite *site = add_check(e, BOUNDS_CHECK_LEAK, fault, object);
  e->reach = saved;
  if (site) {
    site->note_location = site->location;
    site->location = e->out->objects[object].location;
    site->what = how;
  }
}

static int returns_pointer_type(const IRFunction *fn) {
  const char *type = fn->return_type_name;
  size_t n = type ? strlen(type) : 0;
  return n && (type[n - 1u] == '*' || strcmp(type, "rawptr") == 0 ||
               strcmp(type, "cstring") == 0);
}

static void dangling(Enc *e, int local, const char *how) {
  BoundsSite *site =
      add_check(e, BOUNDS_CHECK_DANGLING, smt_true(e->ctx), local);
  if (site) {
    site->what = how;
  }
}

static void check_dangling(Enc *e, BoundsValue result, int by_value) {
  const BoundsObject *objects = e->out->objects;
  if (e->fn->name && strncmp(e->fn->name, IR_GLOBAL_INIT_PREFIX,
                             strlen(IR_GLOBAL_INIT_PREFIX)) == 0) {
    return;
  }
  if (result.object != BOUNDS_NO_OBJECT &&
      objects[result.object].kind == BOUNDS_LOCAL && !by_value &&
      returns_pointer_type(e->fn)) {
    dangling(e, result.object, "returns");
  }
  for (size_t i = 0; i < e->cells.count; i++) {
    const Cell *c = &e->cells.items[i];
    int local = c->value.object;
    if (local == BOUNDS_NO_OBJECT || objects[local].kind != BOUNDS_LOCAL) {
      continue;
    }
    int holder = objects[c->object].kind;
    int reachable = holder == BOUNDS_PARAMETER || holder == BOUNDS_DEREF ||
                    holder == BOUNDS_GLOBAL ||
                    (holder == BOUNDS_HEAP &&
                     (returned(e, result, c->object) ||
                      escaped_of(e, c->object) == smt_true(e->ctx))) ||
                    (holder == BOUNDS_LOCAL && c->object == result.object &&
                     (by_value || !returns_pointer_type(e->fn)));
    if (reachable) {
      dangling(e, local, "stores");
    }
  }
}

static void check_freed_result(Enc *e, int object) {
  int kind = e->out->objects[object].kind;
  if (kind != BOUNDS_HEAP && kind != BOUNDS_DEREF && kind != BOUNDS_UNION &&
      kind != BOUNDS_PARAMETER) {
    return;
  }
  BoundsSite *site =
      add_check(e, BOUNDS_CHECK_FREED_USE, freed_of(e, object), object);
  if (site) {
    site->what = "returns";
    site->origin = freed_where(e, object);
  }
}

static void check_returned_memory(Enc *e, BoundsValue result) {
  if (result.object == BOUNDS_NO_OBJECT) {
    return;
  }
  if (e->out->objects[result.object].kind != BOUNDS_LOCAL ||
      returns_pointer_type(e->fn)) {
    check_freed_result(e, result.object);
    return;
  }
  for (size_t i = 0; i < e->cells.count; i++) {
    const Cell *c = &e->cells.items[i];
    if (c->object == result.object && c->value.object != BOUNDS_NO_OBJECT) {
      check_freed_result(e, c->value.object);
    }
  }
}

static void check_return_leaks(Enc *e, BoundsValue result,
                               const IRInstruction *insn) {
  if (e->quiet || !e->fn->name) {
    return;
  }
  int by_value = is_name(&insn->lhs) &&
                 var_of(e, insn->lhs.name)->object == result.object &&
                 result.object != BOUNDS_NO_OBJECT;
  if (strcmp(e->fn->name, "main") != 0) {
    check_dangling(e, result, by_value);
  }
  for (size_t i = 0; i < e->status.count; i++) {
    int object = e->status.items[i].object;
    if (e->out->objects[object].allocated && e->status.items[i].live &&
        !returned(e, result, object)) {
      check_leak(e, object, e->reach, "return");
    }
  }
}

static int same_keep(const BoundsPathEvent *a, const BoundsPathEvent *b) {
  if (a->offset != b->offset || a->source != b->source ||
      a->source_offset != b->source_offset) {
    return 0;
  }
  if ((a->global == NULL) != (b->global == NULL) ||
      (a->global && strcmp(a->global, b->global) != 0)) {
    return 0;
  }
  if ((a->dead == NULL) != (b->dead == NULL) ||
      (a->dead && strcmp(a->dead, b->dead) != 0)) {
    return 0;
  }
  return a->global || same_path(&a->path, &b->path);
}

static void record_keeps(Enc *e, const IRInstruction *insn) {
  BoundsFunction *f = e->out;
  const BoundsObject *objects = f->objects;
  uint64_t words[4] = {0};
  if (e->quiet || !e->fn->name ||
      strncmp(e->fn->name, IR_GLOBAL_INIT_PREFIX,
              strlen(IR_GLOBAL_INIT_PREFIX)) == 0) {
    return;
  }
  for (size_t i = 0; i < e->cells.count; i++) {
    const Cell *c = &e->cells.items[i];
    int value = c->value.object;
    if (c->at || c->size != 8 || value == BOUNDS_NO_OBJECT) {
      continue;
    }
    BoundsPathEvent ev;
    memset(&ev, 0, sizeof(ev));
    const BoundsObject *to = &objects[c->object];
    if (to->kind == BOUNDS_GLOBAL && to->name) {
      ev.global = to->name;
      ev.path.parameter = -1;
    } else if ((to->kind != BOUNDS_PARAMETER && to->kind != BOUNDS_DEREF) ||
               !path_of(e, c->object, &ev.path)) {
      continue;
    }
    const BoundsObject *from = &objects[value];
    if (from->kind == BOUNDS_PARAMETER) {
      if (!smt_term_is_const(e->ctx, c->value.term) ||
          !smt_term_const_words(e->ctx, c->value.term, words)) {
        continue;
      }
      ev.source = (int)from->parameter;
      ev.source_offset = (long long)words[0];
    } else if (from->kind == BOUNDS_LOCAL) {
      ev.source = -1;
      ev.dead = from->name ? from->name : "a local";
    } else {
      continue;
    }
    ev.offset = c->offset;
    ev.reach = e->reach;
    ev.location = insn->location;
    ev.function = e->fn->name;
    size_t k = 0;
    while (k < f->keep_count && !same_keep(&f->keeps[k], &ev)) {
      k++;
    }
    if (k < f->keep_count) {
      f->keeps[k].reach = smt_or(e->ctx, f->keeps[k].reach, ev.reach);
      continue;
    }
    f->keeps = bounds_room(f->keeps, f->keep_count, sizeof(BoundsPathEvent));
    f->keeps[f->keep_count++] = ev;
  }
}

static int whole_word_size(long long size) {
  return size == 1 || size == 2 || size == 4 || size == 8;
}

static void collect_return_outs(Enc *e, BoundsReturn *r, BoundsValue result) {
  const BoundsFunction *f = e->out;
  for (size_t i = 0; i < e->cells.count && r->out_count < BOUNDS_OUTS; i++) {
    const Cell *c = &e->cells.items[i];
    const BoundsObject *o = &f->objects[c->object];
    int own = c->object == result.object && o->kind == BOUNDS_HEAP &&
              o->allocated;
    int derived = c->value.object != BOUNDS_NO_OBJECT &&
                  f->objects[c->value.object].kind == BOUNDS_DEREF &&
                  f->objects[c->value.object].base;
    SmtTerm value = derived ? as_word(e, c->value) : c->value.term;
    if (derived && smt_term_kind(e->ctx, value) == SMT_K_VAR) {
      continue;
    }
    if (c->at || (!own && (o->kind != BOUNDS_PARAMETER || o->argument < 0)) ||
        (c->value.object != BOUNDS_NO_OBJECT && !derived) || !value ||
        !whole_word_size(c->size) ||
        !bounds_vars_within(e->ctx, value, "p:", NULL)) {
      continue;
    }
    BoundsOut *out = &r->outs[r->out_count++];
    out->parameter = own ? -1 : o->argument;
    out->offset = c->offset;
    out->size = c->size;
    out->term = value;
  }
}

static void collect_return_fields(Enc *e, BoundsReturn *r, BoundsValue result,
                                  const IRInstruction *insn) {
  const BoundsFunction *f = e->out;
  if (result.object == BOUNDS_NO_OBJECT ||
      f->objects[result.object].kind != BOUNDS_LOCAL ||
      returns_pointer_type(e->fn)) {
    return;
  }
  for (size_t i = 0; i < e->cells.count; i++) {
    const Cell *c = &e->cells.items[i];
    BoundsPath path;
    memset(&path, 0, sizeof(path));
    if (c->object != result.object || c->at || c->size != 8 ||
        c->value.object == BOUNDS_NO_OBJECT ||
        r->field_count == BOUNDS_RESULT_FIELDS) {
      continue;
    }
    const BoundsObject *held = &f->objects[c->value.object];
    int dead = held->kind == BOUNDS_LOCAL &&
               c->value.object != result.object && e->fn->name;
    if (!dead && !path_of(e, c->value.object, &path)) {
      continue;
    }
    BoundsField *field = &r->fields[r->field_count++];
    memset(field, 0, sizeof(*field));
    field->offset = c->offset;
    field->path = path;
    if (dead) {
      field->dead = held->name ? held->name : "a local";
      field->frame = e->fn->name;
      field->location = insn->location;
    } else if (bounds_vars_within(e->ctx, c->value.term, "p:", NULL)) {
      field->term = c->value.term;
    }
  }
}

static void step_return(Enc *e, const IRInstruction *insn) {
  BoundsFunction *f = e->out;
  if (e->replaying) {
    e->reach = smt_false(e->ctx);
    return;
  }
  BoundsValue result = insn->lhs.kind == IR_OPERAND_NONE
                           ? plain(word(e, 0))
                           : read_operand(e, &insn->lhs);
  check_returned_memory(e, result);
  check_return_leaks(e, result, insn);
  f->returns = bounds_room(f->returns, f->return_count, sizeof(BoundsReturn));
  BoundsReturn *r = &f->returns[f->return_count++];
  r->reach = e->reach;
  r->value = result;
  r->field_count = 0;
  r->out_count = 0;
  collect_return_outs(e, r, result);
  collect_return_fields(e, r, result, insn);
  r->fresh = result.object != BOUNDS_NO_OBJECT &&
             f->objects[result.object].allocated &&
             freed_of(e, result.object) == smt_false(e->ctx) &&
             escaped_of(e, result.object) == smt_false(e->ctx);
  r->unchecked = result.object != BOUNDS_NO_OBJECT &&
                 f->objects[result.object].kind == BOUNDS_HEAP &&
                 f->objects[result.object].nullable == 1 &&
                 !tested_holds(e, f->objects[result.object].tested);
  record_keeps(e, insn);
  jump_out(e, e->count, e->reach);
  e->reach = smt_false(e->ctx);
}

static void step_unknown(Enc *e, const IRInstruction *insn) {
  const char *target = insn->op == IR_OP_CALL_INDIRECT
                           ? called_function(e, insn)
                           : NULL;
  if (target) {
    IRInstruction direct = *insn;
    direct.op = IR_OP_CALL;
    direct.text = (char *)target;
    step_call(e, &direct);
    return;
  }
  mark_all_unknown(e);
  globals_may_be_read(e);
  note_write(e, BOUNDS_NO_OBJECT);
  for (size_t i = 0; i < e->out->function->parameter_count; i++) {
    e->out->writes_argument[i] = 1;
  }
  if (insn->op == IR_OP_CALL_INDIRECT) {
    call_may_exit(e);
    forget_shared_memory(e);
  } else {
    kill_objects(e, dies_always, NULL);
  }
  write_operand(e, &insn->dest, plain(opaque(e, "o:unknown")));
}

static int errdefer_branch(Enc *e, size_t pc) {
  size_t target = e->target[pc];
  const char *label = target < e->count ? e->insns[target].text : NULL;
  return label && strncmp(label, "ir_errdefer_ok", 14) == 0;
}

static int leads_to_check_failure(Enc *e, size_t pc) {
  size_t target = e->target[pc];
  if (target >= e->count || target <= pc) {
    return 0;
  }
  const char *label = e->insns[target].text;
  if (!label || (strncmp(label, "trap_", 5) != 0 &&
                 strncmp(label, "ir_trap_", 8) != 0)) {
    return 0;
  }
  for (size_t at = target + 1u; at < e->count; at++) {
    const IRInstruction *insn = &e->insns[at];
    if (insn->op == IR_OP_CALL && insn->text && bounds_is_trap(insn->text)) {
      return 1;
    }
    if (insn->op != IR_OP_NOP) {
      return 0;
    }
  }
  return 0;
}

static int assign_small_aggregate(Enc *e, const IRInstruction *insn) {
  uint64_t words[4] = {0};
  if (!is_name(&insn->dest) || insn->lhs.kind != IR_OPERAND_TEMP ||
      !insn->lhs.name) {
    return 0;
  }
  Var *v = var_of(e, insn->dest.name);
  if (v->object == BOUNDS_NO_OBJECT || (v->addressed && v->size)) {
    return 0;
  }
  const BoundsObject *o = &e->out->objects[v->object];
  if (o->kind != BOUNDS_LOCAL || !o->size ||
      !smt_term_const_words(e->ctx, o->size, words) || words[0] == 0 ||
      words[0] > 8u) {
    return 0;
  }
  int object = v->object;
  store_cell(e, pointing(object, word(e, 0)), (int)words[0],
             read_operand(e, &insn->lhs));
  return 1;
}

static void step_insn(Enc *e, size_t pc);

static int filled_object(Enc *e, const IRInstruction *insn) {
  BoundsValue address = plain(0);
  if (insn->op == IR_OP_STORE) {
    address = read_operand(e, &insn->dest);
  } else if (insn->op == IR_OP_CALL && insn->argument_count) {
    address = read_operand(e, &insn->arguments[0]);
  } else if (insn->op == IR_OP_ASSIGN && is_name(&insn->dest)) {
    address.object = var_of(e, insn->dest.name)->object;
  }
  if (address.object == BOUNDS_NO_OBJECT ||
      e->out->objects[address.object].kind != BOUNDS_LOCAL) {
    return BOUNDS_NO_OBJECT;
  }
  for (size_t i = 0; i < e->var_count; i++) {
    if (e->vars[i].object == address.object) {
      return e->vars[i].escaped ? BOUNDS_NO_OBJECT : address.object;
    }
  }
  return BOUNDS_NO_OBJECT;
}

static void start_unwritten(Enc *e, int object, const IRInstruction *insn) {
  BoundsObject *o = &e->out->objects[object];
  o->unwritten = 1;
  o->location = insn->location;
  for (size_t i = 0; i < e->var_count; i++) {
    if (e->vars[i].object == object) {
      o->scalar = e->vars[i].addressed && e->vars[i].size;
      break;
    }
  }
  if (!e->quiet) {
    Status *s = status_of(e, object);
    s->written = smt_false(e->ctx);
    s->touched = smt_false(e->ctx);
  }
}

static void step(Enc *e, size_t pc) {
  const IRInstruction *insn = &e->insns[pc];
  if (insn->op == IR_OP_LABEL || insn->op == IR_OP_JUMP ||
      insn->op == IR_OP_BRANCH_ZERO || insn->op == IR_OP_BRANCH_EQ) {
    e->suspect_count = 0;
  }
  int filled = insn->zero_fill && e->reach != smt_false(e->ctx)
                   ? filled_object(e, insn)
                   : BOUNDS_NO_OBJECT;
  if (insn->op == IR_OP_ASSIGN && is_name(&insn->dest)) {
    const Var *to = var_of(e, insn->dest.name);
    if (to->object != BOUNDS_NO_OBJECT && !(to->addressed && to->size)) {
      settle_copies(e, &insn->lhs);
    }
  }
  step_insn(e, pc);
  if (filled != BOUNDS_NO_OBJECT) {
    start_unwritten(e, filled, insn);
  }
}

static void step_insn(Enc *e, size_t pc) {
  const IRInstruction *insn = &e->insns[pc];
  if (insn->op == IR_OP_LABEL) {
    merge_label(e, pc);
    return;
  }
  if (e->reach == smt_false(e->ctx)) {
    return;
  }
  SmtTerm condition;
  switch (insn->op) {
  case IR_OP_NOP:
    if (is_marker(insn)) {
      note_marker(e, insn);
    } else if (insn->text &&
               strncmp(insn->text, IR_PARALLEL_MARKER_PREFIX,
                       strlen(IR_PARALLEL_MARKER_PREFIX)) == 0) {
      e->parallel_next = 1;
    }
    return;
  case IR_OP_SAFETY_CHECK:
    return;
  case IR_OP_JUMP:
    add_edge(e, pc, smt_true(e->ctx));
    e->reach = smt_false(e->ctx);
    return;
  case IR_OP_BRANCH_ZERO: {
    BoundsValue tested = read_operand(e, &insn->lhs);
    condition = nonzero(e, tested);
    if (leads_to_check_failure(e, pc)) {
      e->trap = smt_or(e->ctx, e->trap,
                       smt_and(e->ctx, e->reach, smt_not(e->ctx, condition)));
      return;
    }
    if (tested.object != BOUNDS_NO_OBJECT && !errdefer_branch(e, pc)) {
      note_tested(e, tested);
    }
    add_edge(e, pc, smt_not(e->ctx, condition));
    e->reach = smt_and(e->ctx, e->reach, condition);
    return;
  }
  case IR_OP_BRANCH_EQ:
    condition = insn->is_float
                    ? nonzero(e, plain(opaque(e, "o:float")))
                    : smt_eq(e->ctx, read_word(e, &insn->lhs),
                             read_word(e, &insn->rhs));
    add_edge(e, pc, condition);
    e->reach = smt_and(e->ctx, e->reach, smt_not(e->ctx, condition));
    return;
  case IR_OP_DECLARE_LOCAL:
    step_declare(e, insn);
    return;
  case IR_OP_ASSIGN:
    if (!assign_small_aggregate(e, insn)) {
      write_operand(e, &insn->dest, read_operand(e, &insn->lhs));
    }
    return;
  case IR_OP_BINARY:
    step_binary(e, insn);
    return;
  case IR_OP_UNARY:
    step_unary(e, insn);
    return;
  case IR_OP_CAST:
    step_cast(e, insn);
    return;
  case IR_OP_SELECT:
    step_select(e, insn);
    return;
  case IR_OP_ADDRESS_OF:
    step_address(e, insn);
    return;
  case IR_OP_LOAD:
    step_load(e, insn);
    return;
  case IR_OP_STORE:
    step_store(e, insn);
    return;
  case IR_OP_NEW: {
    int object = add_object(e, BOUNDS_HEAP, read_word(e, &insn->rhs), NULL);
    note_allocation(e, object, insn, 0);
    write_operand(e, &insn->dest, pointing(object, word(e, 0)));
    return;
  }
  case IR_OP_CALL:
    step_call(e, insn);
    return;
  case IR_OP_RETURN:
    step_return(e, insn);
    return;
  default:
    step_unknown(e, insn);
    return;
  }
}

static void escape(Enc *e, size_t origin) {
  if (origin) {
    e->vars[origin - 1u].escaped = 1;
  }
}

static int flow(Enc *e, const IROperand *dest, size_t origin) {
  if (!origin || !is_name(dest)) {
    return 0;
  }
  Var *d = var_of(e, dest->name);
  if (d->origin == origin) {
    return 0;
  }
  if (d->origin) {
    escape(e, d->origin);
    escape(e, origin);
    return 0;
  }
  d->origin = origin;
  return 1;
}

static int holds_itself(Enc *e, const IROperand *op) {
  if (!is_name(op)) {
    return 0;
  }
  size_t id = var_id(e, op->name);
  return e->vars[id].origin == id + 1u;
}

static int flow_step(Enc *e, const IRInstruction *insn) {
  size_t a, b;
  switch (insn->op) {
  case IR_OP_ASSIGN:
  case IR_OP_CAST:
    return holds_itself(e, &insn->dest)
               ? 0
               : flow(e, &insn->dest, origin_of(e, &insn->lhs));
  case IR_OP_BINARY:
    if (!insn->text ||
        (strcmp(insn->text, "+") != 0 && strcmp(insn->text, "-") != 0)) {
      return 0;
    }
    a = origin_of(e, &insn->lhs);
    b = origin_of(e, &insn->rhs);
    if (a && b) {
      escape(e, a);
      escape(e, b);
    }
    return flow(e, &insn->dest, a ? a : b);
  case IR_OP_SELECT:
    return flow(e, &insn->dest, origin_of(e, &insn->rhs)) |
           (insn->argument_count
                ? flow(e, &insn->dest, origin_of(e, &insn->arguments[0]))
                : 0);
  default:
    return 0;
  }
}

static int keeps_address(const IRInstruction *insn) {
  switch (insn->op) {
  case IR_OP_NOP:
  case IR_OP_LABEL:
  case IR_OP_JUMP:
  case IR_OP_BRANCH_ZERO:
  case IR_OP_BRANCH_EQ:
  case IR_OP_DECLARE_LOCAL:
  case IR_OP_LOAD:
  case IR_OP_CAST:
  case IR_OP_SELECT:
  case IR_OP_SAFETY_CHECK:
    return 1;
  case IR_OP_BINARY:
    return insn->text && strchr("+-<>=!", insn->text[0]) != NULL;
  default:
    return 0;
  }
}

static void escape_step(Enc *e, const IRInstruction *insn) {
  int to_global = 0;
  if (insn->op != IR_OP_STORE && insn->dest.kind == IR_OPERAND_SYMBOL &&
      insn->dest.name) {
    const Var *d = var_of(e, insn->dest.name);
    to_global = !d->declared && !d->parameter;
  }
  if (!to_global && keeps_address(insn)) {
    return;
  }
  if (insn->op == IR_OP_ASSIGN && !to_global) {
    return;
  }
  if (insn->op == IR_OP_ADDRESS_OF) {
    size_t held = origin_of(e, &insn->lhs);
    if (held && insn->lhs.name && held != var_id(e, insn->lhs.name) + 1u) {
      escape(e, held);
    }
    return;
  }
  if (insn->op == IR_OP_STORE) {
    if (!holds_itself(e, &insn->lhs)) {
      escape(e, origin_of(e, &insn->lhs));
    }
    return;
  }
  const BoundsSummary *s =
      insn->op == IR_OP_CALL && insn->text && !to_global
          ? bounds_summary_of(e->out->summaries, insn->text)
          : NULL;
  if (summary_visible(e, s) && s->parameter_count == insn->argument_count &&
      !s->writes_shared && !s->keep_count && !s->returns_pointer) {
    for (size_t a = 0; a < insn->argument_count; a++) {
      int stashes = 0;
      for (size_t j = 0; j < insn->argument_count && !stashes; j++) {
        stashes = j != a && s->writes_argument[j];
      }
      if (stashes) {
        escape(e, origin_of(e, &insn->arguments[a]));
      }
    }
    return;
  }
  escape(e, origin_of(e, &insn->dest));
  escape(e, origin_of(e, &insn->lhs));
  escape(e, origin_of(e, &insn->rhs));
  for (size_t a = 0; a < insn->argument_count; a++) {
    escape(e, origin_of(e, &insn->arguments[a]));
  }
}

static void find_escapes(Enc *e) {
  for (size_t i = 0; i < e->var_count; i++) {
    if (e->vars[i].object != BOUNDS_NO_OBJECT &&
        e->out->objects[e->vars[i].object].kind == BOUNDS_LOCAL &&
        !e->vars[i].size) {
      e->vars[i].origin = i + 1u;
    }
  }
  for (size_t i = 0; i < e->count; i++) {
    const IRInstruction *insn = &e->insns[i];
    if (insn->op == IR_OP_ADDRESS_OF && is_name(&insn->lhs)) {
      flow(e, &insn->dest, var_id(e, insn->lhs.name) + 1u);
    }
  }
  int changed = 1;
  while (changed) {
    changed = 0;
    for (size_t i = 0; i < e->count; i++) {
      changed |= flow_step(e, &e->insns[i]);
    }
  }
  for (size_t i = 0; i < e->count; i++) {
    escape_step(e, &e->insns[i]);
  }
  for (size_t i = 0; i < e->var_count; i++) {
    if (e->vars[i].object != BOUNDS_NO_OBJECT) {
      BoundsObject *o = &e->out->objects[e->vars[i].object];
      o->is_private = o->kind == BOUNDS_LOCAL && !e->vars[i].escaped;
    }
  }
}

static void index_labels(Enc *e) {
  size_t cap = 16;
  while (cap < e->count * 2u) {
    cap *= 2u;
  }
  size_t *table = calloc(cap, sizeof(size_t));
  for (size_t pc = 0; pc < e->count; pc++) {
    const IRInstruction *insn = &e->insns[pc];
    if (insn->op != IR_OP_LABEL || !insn->text) {
      continue;
    }
    size_t at = mettle_fnv1a_hash(insn->text) & (cap - 1u);
    while (table[at]) {
      at = (at + 1u) & (cap - 1u);
    }
    table[at] = pc + 1u;
  }
  for (size_t pc = 0; pc < e->count; pc++) {
    const IRInstruction *insn = &e->insns[pc];
    e->target[pc] = e->count;
    if (!is_jump(insn) || !insn->text) {
      continue;
    }
    size_t at = mettle_fnv1a_hash(insn->text) & (cap - 1u);
    while (table[at] &&
           strcmp(e->insns[table[at] - 1u].text, insn->text) != 0) {
      at = (at + 1u) & (cap - 1u);
    }
    if (!table[at]) {
      e->failed = 1;
      continue;
    }
    e->target[pc] = table[at] - 1u;
    if (e->target[pc] <= pc && e->loop_end[e->target[pc]] < pc) {
      e->loop_end[e->target[pc]] = pc;
    }
  }
  free(table);
}

static void declare_parameter(Enc *e, size_t p) {
  BoundsFunction *f = e->out;
  const char *type = e->fn->parameter_types ? e->fn->parameter_types[p] : NULL;
  size_t id = var_id(e, e->fn->parameter_names[p]);
  Var *v = &e->vars[id];
  size_t n = type ? strlen(type) : 0;
  char name[200];
  snprintf(name, sizeof(name), "p:%s", v->name);
  f->parameters[p] = smt_var(e->ctx, name, smt_bv_sort(e->ctx, 64));
  v->parameter = 1;
  v->is_float = is_float_type(type);
  uint64_t bytes = 0;
  if (n && (type[n - 1u] == '*' || strcmp(type, "cstring") == 0 ||
            strcmp(type, "rawptr") == 0)) {
    int object = add_object(e, BOUNDS_PARAMETER, 0, v->name);
    f->objects[object].base = f->parameters[p];
    f->objects[object].parameter = p;
    f->objects[object].argument = (int)p;
    e->values[id] = pointing(object, word(e, 0));
  } else if (type && ir_smt_parse_scalar(type, &v->size, &v->is_unsigned)) {
    e->values[id] = plain(
        ir_smt_narrow(e->ctx, f->parameters[p], v->size, v->is_unsigned));
  } else if (!v->is_float && (bytes = aggregate_size(e, type, NULL)) != 0) {
    v->object = add_object(e, BOUNDS_LOCAL, word(e, bytes), v->name);
    f->objects[v->object].argument = (int)p;
  } else {
    e->values[id] = plain(opaque(e, "o:parameter"));
  }
}

static void declare_locals(Enc *e) {
  for (size_t pc = 0; pc < e->count; pc++) {
    const IRInstruction *insn = &e->insns[pc];
    if (insn->op != IR_OP_DECLARE_LOCAL || !insn->dest.name) {
      continue;
    }
    Var *v = var_of(e, insn->dest.name);
    if (v->declared) {
      continue;
    }
    v->declared = 1;
    v->declared_at = pc;
    v->is_float = is_float_type(insn->text);
    uint64_t bytes = 0;
    size_t length = insn->text ? strlen(insn->text) : 0;
    int pointer_type = length && insn->text[length - 1u] == '*';
    if (!v->is_float && !pointer_type && insn->text &&
        ir_smt_parse_scalar(insn->text, &v->size, &v->is_unsigned)) {
      bytes = v->addressed ? (uint64_t)v->size : 0;
    } else if (!v->is_float) {
      size_t n = insn->text ? strlen(insn->text) : 0;
      int pointer = n && insn->text[n - 1u] == '*';
      bytes = pointer ? 0 : aggregate_size(e, insn->text, insn->value_type);
      v->size = pointer ? 8 : 0;
      if (pointer && v->addressed) {
        v->object = add_object(e, BOUNDS_LOCAL, 0, v->name);
      }
    }
    if (bytes) {
      v->object = add_object(e, BOUNDS_LOCAL, word(e, bytes), v->name);
    }
  }
}

static void home_addressed_parameters(Enc *e) {
  for (size_t p = 0; p < e->fn->parameter_count; p++) {
    size_t id = var_id(e, e->fn->parameter_names[p]);
    Var *v = &e->vars[id];
    if (!v->addressed || v->object != BOUNDS_NO_OBJECT) {
      continue;
    }
    BoundsValue value = e->values[id];
    int known = v->size > 0;
    if (!known) {
      v->size = 8;
    }
    v->object = add_object(e, BOUNDS_LOCAL,
                           known ? word(e, (uint64_t)v->size) : 0, v->name);
    Cell cell = {v->object, v->size, 0, value, 0};
    cell_insert(&e->cells, cell);
  }
}

static void prepare_vars(Enc *e) {
  size_t block = 0;
  for (size_t p = 0; p < e->fn->parameter_count; p++) {
    Var *v = var_of(e, e->fn->parameter_names[p]);
    v->crosses = 1;
  }
  for (size_t pc = 0; pc < e->count; pc++) {
    const IRInstruction *insn = &e->insns[pc];
    block += insn->op == IR_OP_LABEL ||
             (pc > 0 && is_jump(&e->insns[pc - 1u]));
    note_use(e, &insn->dest, block);
    note_use(e, &insn->lhs, block);
    note_use(e, &insn->rhs, block);
    for (size_t a = 0; a < insn->argument_count; a++) {
      note_use(e, &insn->arguments[a], block);
    }
    const IROperand *reads[3] = {&insn->lhs, &insn->rhs,
                                 insn->op == IR_OP_STORE ? &insn->dest : NULL};
    for (int r = 0; r < 3; r++) {
      if (reads[r] && is_name(reads[r])) {
        var_of(e, reads[r]->name)->last_read = pc;
      }
    }
    for (size_t a = 0; a < insn->argument_count; a++) {
      if (is_name(&insn->arguments[a])) {
        var_of(e, insn->arguments[a].name)->last_read = pc;
      }
    }
    if (insn->op == IR_OP_ADDRESS_OF && is_name(&insn->lhs)) {
      var_of(e, insn->lhs.name)->addressed = 1;
    }
  }
}

static void free_enc(Enc *e) {
  for (size_t i = 0; e->edges && i < e->count; i++) {
    while (e->edges[i]) {
      Edge *next = e->edges[i]->next;
      free(e->edges[i]->values);
      free(e->edges[i]->cells.items);
      free(e->edges[i]->status.items);
      free(e->edges[i]->tested);
      free(e->edges[i]);
      e->edges[i] = next;
    }
  }
  free(e->edges);
  free(e->write_pcs);
  free(e->write_start);
  for (size_t i = 0; e->loop_facts && i < e->count; i++) {
    free(e->loop_facts[i].written);
    free(e->loop_facts[i].targets);
    free(e->loop_facts[i].spans);
  }
  free(e->loop_facts);
  free(e->entry_values);
  free(e->cells.items);
  free(e->status.items);
  free(e->tested);
  free(e->uses);
  free(e->exits);
  free(e->function_terms);
  free(e->function_names);
  free(e->touches);
  for (size_t i = 0; i < e->here_count; i++) {
    free(e->here[i].entry.items);
    free(e->here[i].latched);
    free(e->here[i].held.items);
    free(e->here[i].written);
    free(e->here[i].killed_kind);
    free(e->here[i].killed_what);
    while (e->here[i].latches) {
      Edge *next = e->here[i].latches->next;
      free_edge(e->here[i].latches);
      e->here[i].latches = next;
    }
  }
  free(e->vars);
  free(e->buckets);
  free(e->crossing);
  free(e->suspects);
  free(e->span_lo);
  free(e->span_hi);
  free(e->span_start);
  free(e->span_items);
  free(e->target);
  free(e->loop_end);
  free(e->values);
  free(e->here);
}

static int called_anywhere(const IRProgram *program, const char *name) {
  for (size_t i = 0; i < program->function_count; i++) {
    const IRFunction *fn = program->functions[i];
    for (size_t k = 0; fn && k < fn->instruction_count; k++) {
      const IRInstruction *in = &fn->instructions[k];
      if ((in->op == IR_OP_CALL && in->text && strcmp(in->text, name) == 0) ||
          (in->op == IR_OP_ADDRESS_OF && is_name(&in->lhs) &&
           strcmp(in->lhs.name, name) == 0)) {
        return 1;
      }
    }
  }
  return 0;
}

static void seed_globals(Enc *e) {
  const IRProgram *program = e->out->program;
  const char *home = e->count ? e->insns[0].location.filename : NULL;
  if (!e->fn->name || strcmp(e->fn->name, "main") != 0 || !home ||
      called_anywhere(program, "main")) {
    return;
  }
  for (size_t i = 0; i < program->module_symbol_count; i++) {
    const IRModuleSymbol *sym = &program->module_symbols[i];
    int size = 0, is_unsigned = 0;
    if (sym->kind != IR_MODSYM_VARIABLE || sym->is_extern || sym->is_volatile ||
        sym->has_unfoldable_initializer || sym->init_is_float || !sym->type ||
        !sym->name || !scalar_shape(sym->type, &size, &is_unsigned) ||
        size <= 0 || size > 8 || sym->init_string || sym->init_bytes ||
        sym->init_reloc_count || sym->init_symbol_ref ||
        sym->type->kind == MTLC_TYPE_POINTER || !sym->source_file ||
        strcmp(sym->source_file, home) != 0) {
      continue;
    }
    BoundsValue value = plain(smt_bv_i64(e->ctx, 64, sym->has_initializer
                                                         ? sym->init_bits
                                                         : 0));
    Var *v = var_of(e, sym->name);
    const IRModuleSymbol *self = NULL;
    int object = global_object(e, v, &self);
    if (object == BOUNDS_NO_OBJECT) {
      continue;
    }
    if (value.object == BOUNDS_NO_OBJECT) {
      value.term = ir_smt_narrow(e->ctx, value.term, size, is_unsigned);
    }
    Cell cell = {object, size, 0, value, 0};
    cell_insert(&e->cells, cell);
  }
}

int bounds_encode(BoundsFunction *f) {
  Enc e;
  memset(&e, 0, sizeof(e));
  e.out = f;
  e.ctx = f->ctx;
  e.fn = f->function;
  e.insns = f->function->instructions;
  e.count = f->function->instruction_count;
  e.target = calloc(e.count + 1u, sizeof(size_t));
  e.loop_end = calloc(e.count + 1u, sizeof(size_t));
  e.edges = calloc(e.count + 1u, sizeof(Edge *));
  f->facts = smt_true(f->ctx);
  f->parameters = calloc(e.fn->parameter_count + 1u, sizeof(SmtTerm));
  f->writes_argument = calloc(e.fn->parameter_count + 1u, 1);
  f->inexact_writes = calloc(e.fn->parameter_count + 1u, 1);
  for (size_t p = 0; p < e.fn->parameter_count; p++) {
    if (!e.fn->parameter_names[p]) {
      free_enc(&e);
      return 0;
    }
  }
  index_labels(&e);
  prepare_vars(&e);
  index_writes(&e);
  e.values = calloc(e.var_cap + 1u, sizeof(BoundsValue));
  for (size_t i = 0; i < e.var_count; i++) {
    e.values[i].object = BOUNDS_NO_OBJECT;
  }
  for (size_t p = 0; p < e.fn->parameter_count; p++) {
    declare_parameter(&e, p);
  }
  declare_locals(&e);
  home_addressed_parameters(&e);
  find_escapes(&e);
  e.crossing = malloc((e.var_count + 1u) * sizeof(size_t));
  for (size_t i = 0; i < e.var_count; i++) {
    if (e.vars[i].crosses) {
      e.crossing[e.crossing_count++] = i;
    }
  }
  measure_spans(&e);
  e.reach = smt_true(e.ctx);
  e.trap = smt_false(e.ctx);
  seed_globals(&e);
  for (size_t pc = 0; pc < e.count && !e.failed; pc++) {
    e.pc = pc;
    leave_loops(&e, pc);
    step(&e, pc);
  }
  leave_loops(&e, (size_t)-1);
  int ok = !e.failed && !smt_ctx_error(e.ctx, NULL);
  free_enc(&e);
  return ok;
}

void bounds_function_free(BoundsFunction *f) {
  for (size_t i = 0; i < f->site_count; i++) {
    free(f->sites[i].passes);
  }
  for (size_t i = 0; i < f->loop_count; i++) {
    free(f->loops[i].exits);
  }
  free(f->sites);
  free(f->loops);
  free(f->objects);
  free(f->returns);
  free(f->parameters);
  free(f->writes_argument);
  free(f->inexact_writes);
  free(f->entries);
  free(f->join_guard);
  free(f->join_reach);
  free(f->frees);
  free(f->uses);
  free(f->keeps);
  free(f->written_globals);
  if (f->ctx) {
    smt_ctx_free(f->ctx);
  }
  memset(f, 0, sizeof(*f));
}
