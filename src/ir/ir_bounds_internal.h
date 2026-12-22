#ifndef IR_BOUNDS_INTERNAL_H
#define IR_BOUNDS_INTERNAL_H

#include "../proof/smt.h"
#include "ir_bounds.h"
#include <stdlib.h>

#define BOUNDS_MARKER_PREFIX "@@bounds:"
#define BOUNDS_NO_OBJECT (-1)

static inline void *bounds_room(void *items, size_t count, size_t size) {
  if (count == 0 || (count >= 8u && (count & (count - 1u)) == 0)) {
    return realloc(items, (count ? count * 2u : 8u) * size);
  }
  return items;
}

enum {
  BOUNDS_LOCAL,
  BOUNDS_GLOBAL,
  BOUNDS_HEAP,
  BOUNDS_PARAMETER,
  BOUNDS_LITERAL,
  BOUNDS_DEREF,
  BOUNDS_UNION
};

enum {
  BOUNDS_CHECK_INDEX,
  BOUNDS_CHECK_FREED_USE,
  BOUNDS_CHECK_DOUBLE_FREE,
  BOUNDS_CHECK_BAD_FREE,
  BOUNDS_CHECK_NULL,
  BOUNDS_CHECK_UNWRITTEN,
  BOUNDS_CHECK_LEAK,
  BOUNDS_CHECK_DANGLING,
  BOUNDS_CHECK_RACE
};

#define BOUNDS_PATH_DEPTH 2

typedef struct {
  int parameter;
  const char *global;
  int depth;
  long long offset[BOUNDS_PATH_DEPTH];
} BoundsPath;

typedef struct {
  int kind;
  int is_private;
  int argument;
  size_t parameter;
  SmtTerm size;
  SmtTerm base;
  const char *name;
  int parent;
  long long offset;
  int depth;
  int allocated;
  int unwritten;
  int scalar;
  int nullable;
  int rewritten;
  SmtTerm tested;
  const char *allocator;
  int was;
  size_t was_loop;
  int either;
  int or_else;
  SmtTerm when;
  SourceLocation location;
  const char *frame;
  int kept_by_global;
  int escaped_other;
} BoundsObject;

typedef struct {
  int object;
  SmtTerm term;
} BoundsValue;

typedef struct {
  SmtTerm pass;
  SmtTerm entry_reach;
  SmtTerm valid;
  SmtTerm test_here;
  SmtTerm test_next;
  SmtTerm *exits;
  size_t exit_count;
  size_t parent;
  int counted;
  int exact;
} BoundsLoop;

typedef struct {
  int kind;
  SmtTerm fault;
  SourceLocation note_location;
  SourceLocation origin;
  const char *what;
  SmtTerm reach;
  SmtTerm trap;
  SmtTerm index;
  SmtTerm extent;
  uint64_t width;
  SmtTerm length;
  int object;
  const char *object_name;
  const char *text;
  const char *function;
  const char *callee;
  SourceLocation location;
  SourceLocation call_location;
  SmtTerm call_reach;
  SmtTerm *passes;
  size_t pass_count;
  size_t loop;
  const char *allocator;
  int replayed;
  size_t marker;
  size_t read_pc;
  size_t via_function;
  size_t via_marker;
  int store;
} BoundsSite;

#define BOUNDS_RESULT_FIELDS 4

typedef struct {
  long long offset;
  BoundsPath path;
  SmtTerm term;
  const char *dead;
  const char *frame;
  SourceLocation location;
} BoundsField;

#define BOUNDS_OUTS 4

typedef struct {
  int parameter;
  long long offset;
  int size;
  SmtTerm term;
} BoundsOut;

typedef struct {
  SmtTerm reach;
  BoundsValue value;
  int fresh;
  int unchecked;
  BoundsField fields[BOUNDS_RESULT_FIELDS];
  int field_count;
  BoundsOut outs[BOUNDS_OUTS];
  int out_count;
} BoundsReturn;

typedef struct {
  SmtTerm var;
  int parameter;
  long long offset;
  int size;
} BoundsEntry;

struct BoundsSummaries;

typedef struct {
  const IRProgram *program;
  const IRFunction *function;
  struct BoundsSummaries *summaries;
  size_t order;
  SmtCtx *ctx;
  SmtTerm *parameters;
  BoundsObject *objects;
  size_t object_count;
  BoundsSite *sites;
  size_t site_count;
  size_t site_cap;
  BoundsLoop *loops;
  size_t loop_count;
  BoundsReturn *returns;
  size_t return_count;
  SmtTerm facts;
  SmtTerm *join_guard;
  SmtTerm *join_reach;
  size_t join_count;
  size_t join_cap;
  unsigned char *writes_argument;
  unsigned char *inexact_writes;
  int writes_shared;
  const char **written_globals;
  size_t written_global_count;
  struct BoundsPathEvent *frees;
  size_t free_count;
  struct BoundsPathEvent *uses;
  size_t use_count;
  struct BoundsPathEvent *keeps;
  size_t keep_count;
  BoundsEntry *entries;
  size_t entry_count;
} BoundsFunction;

typedef struct BoundsPathEvent {
  BoundsPath path;
  const char *global;
  long long offset;
  int maybe;
  SmtTerm result_when;
  SmtTerm reach;
  SmtTerm defined;
  SmtTerm *vars;
  unsigned var_count;
  SourceLocation location;
  const char *function;
  int source;
  long long source_offset;
  const char *dead;
  long long at;
  int at_known;
} BoundsPathEvent;

typedef struct {
  int object_parameter;
  SmtTerm index;
  SmtTerm extent;
  SmtTerm reach;
  uint64_t width;
  SmtTerm length;
  SmtTerm *passes;
  size_t pass_count;
  const char *object_name;
  const char *text;
  const char *function;
  SourceLocation location;
  size_t marker;
  int store;
} BoundsSummarySite;

typedef struct {
  int ready;
  int never_returns;
  int may_exit;
  size_t order;
  SmtCtx *ctx;
  int writes_shared;
  const char **written_globals;
  size_t written_global_count;
  unsigned char *writes_argument;
  unsigned char *exact_writes;
  SmtTerm *parameters;
  size_t parameter_count;
  BoundsSummarySite *sites;
  size_t site_count;
  int returns_known;
  int result_parameter;
  const char *result_global;
  SmtTerm result;
  int result_null;
  int returns_pointer;
  int returns_fresh;
  int result_nullable;
  SmtTerm result_size;
  BoundsOut outs[BOUNDS_OUTS];
  int out_count;
  BoundsEntry *entries;
  size_t entry_count;
  BoundsField fields[BOUNDS_RESULT_FIELDS];
  int field_count;
  struct BoundsPathEvent *null_when;
  BoundsPathEvent *frees;
  size_t free_count;
  BoundsPathEvent *uses;
  size_t use_count;
  BoundsPathEvent *keeps;
  size_t keep_count;
} BoundsSummary;

typedef struct BoundsSummaries {
  const IRProgram *program;
  BoundsSummary *items;
  size_t *buckets;
  size_t bucket_count;
} BoundsSummaries;

typedef struct {
  SmtTerm *from;
  SmtTerm *to;
  size_t count;
  size_t cap;
} BoundsTermMap;

typedef struct {
  SmtTerm *keys;
  uint64_t *vals;
  uint32_t *stamps;
  uint32_t current;
  size_t cap;
  size_t count;
} BoundsEval;

void bounds_eval_set(BoundsEval *ev, SmtTerm t, uint64_t value);
void bounds_eval_clear(BoundsEval *ev);
void bounds_eval_free(BoundsEval *ev);
int bounds_eval(SmtCtx *ctx, BoundsEval *ev, SmtTerm t, uint64_t *out);

BoundsSummary *bounds_summary_of(BoundsSummaries *all, const char *name);
int bounds_exits_process(const char *name);
int bounds_is_trap(const char *name);

int bounds_encode(BoundsFunction *f);
void bounds_function_free(BoundsFunction *f);

SmtTerm bounds_copy_term(SmtCtx *from, SmtCtx *to, SmtTerm t,
                         BoundsTermMap *map);
void bounds_map_put(BoundsTermMap *map, SmtTerm from, SmtTerm to);
int bounds_map_has(const BoundsTermMap *map, SmtTerm from);
void bounds_map_free(BoundsTermMap *map);
int bounds_var_is(const SmtCtx *ctx, SmtTerm t, const char *prefix);
int bounds_vars_within(SmtCtx *ctx, SmtTerm t, const char *a, const char *b);
unsigned bounds_free_vars(SmtCtx *ctx, SmtTerm t, SmtTerm **out);

#endif
