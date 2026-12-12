#include "ir_explore.h"
#include "ir_interp.h"
#include "../common.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define EXPLORE_MAX_INPUT 4096u
#define EXPLORE_FUEL 100000LL
#define EXPLORE_RUNS 60000
#define EXPLORE_QUEUE 512u
#define EXPLORE_SHRINK_RUNS 400
#define EXPLORE_SOLVED 24
#define EXPLORE_PENDING 256u
#define EXPLORE_DOUBLE_MAX 128u
#define EXPLORE_SOLVED_SYSTEMATIC 8u
#define EXPLORE_EXPANSIONS 250
#define EXPLORE_STEPS 6000000LL
#define EXPLORE_BUG_STEPS 8000000LL
#define EXPLORE_SEARCH_SECONDS 10.0
#define EXPLORE_ROOTS 16u

typedef struct {
  unsigned char *data;
  size_t length;
} Input;

typedef struct {
  unsigned long long *slots;
  size_t cap;
  size_t count;
} Seen;

typedef struct {
  unsigned char bytes[8];
  int length;
} Token;

typedef struct {
  int status;
  int leak;
  SourceLocation location;
  char message[320];
  int fresh;
} Outcome;

typedef struct {
  IRProgram *program;
  IRFunction *main_fn;
  char path[600];
  Input queue[EXPLORE_QUEUE];
  size_t queue_count;
  Seen seen;
  Seen tried;
  long long fuel;
  long long steps;
  long long bug_steps;
  Input roots[EXPLORE_ROOTS];
  size_t root_count;
  size_t root_next;
  Token *tokens;
  size_t token_count;
  unsigned long long rng;
  IRExploreFinding *found;
  size_t found_count;
  int runs;
  IRConcolic *cc;
  size_t solved_upto;
  double solve_ms;
  int systematic;
  int expansions;
  double end;
  Input pending[EXPLORE_PENDING];
  size_t pending_head;
  size_t pending_count;
} Explore;

static unsigned long long next_random(Explore *x) {
  unsigned long long v = x->rng;
  v ^= v << 13;
  v ^= v >> 7;
  v ^= v << 17;
  x->rng = v;
  return v;
}

static size_t pick(Explore *x, size_t n) {
  return n ? (size_t)(next_random(x) % n) : 0;
}

static int seen_add(Seen *s, unsigned long long key) {
  key |= 1ull << 63;
  if ((s->count + 1u) * 2u > s->cap) {
    size_t cap = s->cap ? s->cap * 2u : 4096u;
    unsigned long long *slots = calloc(cap, sizeof(*slots));
    for (size_t i = 0; i < s->cap; i++) {
      if (!s->slots[i]) {
        continue;
      }
      size_t at = (size_t)(s->slots[i] * 0x9E3779B97F4A7C15ull) & (cap - 1u);
      while (slots[at]) {
        at = (at + 1u) & (cap - 1u);
      }
      slots[at] = s->slots[i];
    }
    free(s->slots);
    s->slots = slots;
    s->cap = cap;
  }
  size_t at = (size_t)(key * 0x9E3779B97F4A7C15ull) & (s->cap - 1u);
  while (s->slots[at]) {
    if (s->slots[at] == key) {
      return 0;
    }
    at = (at + 1u) & (s->cap - 1u);
  }
  s->slots[at] = key;
  s->count++;
  return 1;
}

static void add_token(Explore *x, unsigned long long value, int length) {
  Token t;
  memset(&t, 0, sizeof(t));
  t.length = length;
  for (int i = 0; i < length; i++) {
    t.bytes[i] = (unsigned char)(value >> (8 * i));
  }
  for (size_t i = 0; i < x->token_count; i++) {
    if (x->tokens[i].length == length &&
        memcmp(x->tokens[i].bytes, t.bytes, (size_t)length) == 0) {
      return;
    }
  }
  x->tokens = realloc(x->tokens, (x->token_count + 1u) * sizeof(Token));
  x->tokens[x->token_count++] = t;
}

static void add_value(Explore *x, long long v) {
  for (long long d = -1; d <= 1; d++) {
    long long w = v + d;
    if (w >= 0 && w <= 0xFF) {
      add_token(x, (unsigned long long)w, 1);
    } else if (w > 0xFF && w <= 0xFFFF) {
      add_token(x, (unsigned long long)w, 2);
    } else if (w > 0xFFFF && w <= 0xFFFFFFFFll) {
      add_token(x, (unsigned long long)w, 4);
    }
  }
}

static int is_compare(const char *op) {
  return op && (strcmp(op, "==") == 0 || strcmp(op, "!=") == 0 ||
                strcmp(op, "<") == 0 || strcmp(op, "<=") == 0 ||
                strcmp(op, ">") == 0 || strcmp(op, ">=") == 0);
}

static void collect_tokens(Explore *x) {
  static const long long defaults[] = {0,    '\n', ' ',    ',',        '0',
                                       '9',  'a',  'z',    0x7F,       0x80,
                                       0xFF, 0x8000, 0xFFFF, 0x80000000ll};
  for (size_t i = 0; i < sizeof(defaults) / sizeof(defaults[0]); i++) {
    add_value(x, defaults[i]);
  }
  for (size_t f = 0; f < x->program->function_count; f++) {
    const IRFunction *fn = x->program->functions[f];
    for (size_t i = 0; fn && i < fn->instruction_count; i++) {
      const IRInstruction *insn = &fn->instructions[i];
      if (insn->op == IR_OP_BINARY && is_compare(insn->text)) {
        if (insn->rhs.kind == IR_OPERAND_INT) {
          add_value(x, insn->rhs.int_value);
        }
        if (insn->lhs.kind == IR_OPERAND_INT) {
          add_value(x, insn->lhs.int_value);
        }
      }
      if (insn->lhs.kind == IR_OPERAND_STRING && insn->lhs.name) {
        size_t n = strlen(insn->lhs.name);
        unsigned long long v = 0;
        for (size_t k = 0; k < n && k < 8; k++) {
          v |= (unsigned long long)(unsigned char)insn->lhs.name[k] << (8 * k);
        }
        if (n && n <= 8) {
          add_token(x, v, (int)n);
        }
      }
    }
  }
}

static int bucket(long long count) {
  if (count < 4) {
    return (int)count;
  }
  if (count < 8) {
    return 4;
  }
  if (count < 16) {
    return 5;
  }
  if (count < 32) {
    return 6;
  }
  if (count < 128) {
    return 7;
  }
  return 8;
}

static unsigned long long write_pointer(unsigned char *at, unsigned long long v,
                                        unsigned bytes) {
  for (unsigned i = 0; i < bytes; i++) {
    at[i] = (unsigned char)(v >> (8 * i));
  }
  return v;
}

static int describe_trap(int status, const char *fault, char *out, size_t cap) {
  if (status == IR_INTERP_TRAP) {
    if (strncmp(fault, "reads ", 6) != 0 && strncmp(fault, "writes ", 7) != 0 &&
        strncmp(fault, "frees ", 6) != 0) {
      return 0;
    }
    snprintf(out, cap, "%s", fault);
    return 1;
  }
  if (strstr(fault, "index out of bounds") || strstr(fault, "outside its bounds")) {
    snprintf(out, cap, "indexes an array outside its bounds");
    return 1;
  }
  if (strstr(fault, "null pointer")) {
    snprintf(out, cap, "dereferences a null pointer");
    return 1;
  }
  return 0;
}

static void run_one(Explore *x, const Input *in, Outcome *o, IRConcolic *cc) {
  memset(o, 0, sizeof(*o));
  o->status = IR_INTERP_UNSUPPORTED;
  IRInterpMachine *m = ir_interp_create(x->program);
  if (!m) {
    return;
  }
  ir_interp_set_explore(m, 1);
  ir_interp_set_input(m, x->path, in->data, (long long)in->length);
  if (cc) {
    ir_interp_set_concolic(m, cc);
  }
  ir_interp_enable_counting(m);
  unsigned bytes = ir_interp_pointer_bytes(m);
  IRInterpValue args[2];
  memset(args, 0, sizeof(args));
  size_t arg_count = 0;
  if (x->main_fn->parameter_count == 2u) {
    unsigned long long name = ir_interp_add_buffer(m, "prog", 5);
    unsigned long long file =
        ir_interp_add_buffer(m, x->path, (long long)strlen(x->path) + 1);
    unsigned char table[24];
    memset(table, 0, sizeof(table));
    write_pointer(table, name, bytes);
    write_pointer(table + bytes, file, bytes);
    unsigned long long argv = ir_interp_add_buffer(m, table, 3 * bytes);
    args[0].i = 2;
    args[1].i = (long long)argv;
    arg_count = 2;
  }
  IRInterpValue result;
  memset(&result, 0, sizeof(result));
  o->status = ir_interp_run(m, x->main_fn, args, arg_count, &result, x->fuel);
  long long used = x->fuel - ir_interp_fuel_remaining(m);
  long long extra = used > EXPLORE_FUEL ? used - EXPLORE_FUEL : 0;
  x->bug_steps += extra;
  x->steps += used - extra;
  x->runs++;
  for (size_t f = 0; f < x->program->function_count; f++) {
    IRFunction *fn = x->program->functions[f];
    size_t n = 0;
    const long long *counts = fn ? ir_interp_get_counts(m, fn, &n) : NULL;
    for (size_t i = 0; counts && i < n; i++) {
      if (counts[i] &&
          seen_add(&x->seen, ((unsigned long long)f << 36) ^
                                 ((unsigned long long)i << 4) ^
                                 (unsigned long long)bucket(counts[i]))) {
        o->fresh = 1;
      }
    }
  }
  const IRInstruction *at = NULL;
  const char *fault = ir_interp_fault(m, &at);
  int doubtful = ir_interp_branched_on_undefined(m);
  if ((o->status == IR_INTERP_TRAP || o->status == IR_INTERP_GUARD_TRAP) && at &&
      at->location.line && !doubtful &&
      !(strstr(fault, "null") && ir_interp_extern_trace_count(m))) {
    if (describe_trap(o->status, fault, o->message, sizeof(o->message))) {
      o->location = at->location;
    }
  } else if (o->status == IR_INTERP_OK && !doubtful) {
    for (size_t b = 0; b < ir_interp_buffer_count(m); b++) {
      size_t line = 0;
      const char *file = NULL;
      long long size = 0;
      if (ir_interp_live_heap(m, b, &line, &file, &size) && line && file) {
        o->leak = 1;
        o->location.filename = file;
        o->location.line = line;
        snprintf(o->message, sizeof(o->message),
                 "allocates a %lld byte block that is never freed", size);
        break;
      }
    }
  }
  ir_interp_destroy(m);
}

static int same_finding(const Outcome *o, const SourceLocation *where, int leak) {
  return o->location.line && o->location.line == where->line &&
         o->leak == leak && o->location.filename && where->filename &&
         strcmp(o->location.filename, where->filename) == 0;
}

static void escape_input(const Input *in, char *out, size_t cap) {
  size_t used = 0;
  for (size_t i = 0; i < in->length && used + 8 < cap; i++) {
    unsigned char c = in->data[i];
    if (c == '\n') {
      used += (size_t)snprintf(out + used, cap - used, "\\n");
    } else if (c == '\t') {
      used += (size_t)snprintf(out + used, cap - used, "\\t");
    } else if (c == '\\' || c == '`') {
      used += (size_t)snprintf(out + used, cap - used, "\\%c", c);
    } else if (c >= 32 && c < 127) {
      out[used++] = (char)c;
      out[used] = '\0';
    } else {
      used += (size_t)snprintf(out + used, cap - used, "\\x%02x", c);
    }
    if (used + 8 >= cap && i + 1 < in->length) {
      snprintf(out + used, cap - used, "...");
      return;
    }
  }
  out[used] = '\0';
}

static void shrink(Explore *x, Input *in, const SourceLocation *where, int leak) {
  int budget = EXPLORE_SHRINK_RUNS;
  for (size_t chunk = in->length / 2u ? in->length / 2u : 1u; chunk && budget > 0;
       chunk /= 2u) {
    size_t at = 0;
    while (at < in->length && budget > 0) {
      size_t take = at + chunk <= in->length ? chunk : in->length - at;
      Input trial;
      trial.length = in->length - take;
      trial.data = malloc(trial.length + 1u);
      memcpy(trial.data, in->data, at);
      memcpy(trial.data + at, in->data + at + take, in->length - at - take);
      Outcome o;
      run_one(x, &trial, &o, NULL);
      budget--;
      if (same_finding(&o, where, leak)) {
        free(in->data);
        *in = trial;
      } else {
        free(trial.data);
        at += take;
      }
    }
  }
}

static void tidy(Explore *x, Input *in, const SourceLocation *where, int leak) {
  int budget = 160;
  for (size_t i = 0; i < in->length && budget > 0; i++) {
    unsigned char c = in->data[i];
    if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '\n') {
      continue;
    }
    in->data[i] = 'a';
    Outcome o;
    run_one(x, in, &o, NULL);
    budget--;
    if (!same_finding(&o, where, leak)) {
      in->data[i] = c;
    }
  }
}

static int already_found(Explore *x, const Outcome *o) {
  for (size_t i = 0; i < x->found_count; i++) {
    if (same_finding(o, &x->found[i].location, x->found[i].leak)) {
      return 1;
    }
  }
  return 0;
}

static void record(Explore *x, const Input *in, const Outcome *o) {
  if (already_found(x, o)) {
    return;
  }
  Input small;
  small.length = in->length;
  small.data = malloc(in->length + 1u);
  memcpy(small.data, in->data, in->length);
  shrink(x, &small, &o->location, o->leak);
  tidy(x, &small, &o->location, o->leak);
  x->found = realloc(x->found, (x->found_count + 1u) * sizeof(IRExploreFinding));
  IRExploreFinding *f = &x->found[x->found_count++];
  memset(f, 0, sizeof(*f));
  f->location = o->location;
  f->leak = o->leak;
  snprintf(f->message, sizeof(f->message), "%s", o->message);
  escape_input(&small, f->input, sizeof(f->input));
  f->input_length = small.length;
  free(small.data);
}

static void insert_bytes(Input *in, size_t at, const unsigned char *bytes,
                         size_t n) {
  if (in->length + n > EXPLORE_MAX_INPUT) {
    return;
  }
  in->data = realloc(in->data, in->length + n + 1u);
  memmove(in->data + at + n, in->data + at, in->length - at);
  memcpy(in->data + at, bytes, n);
  in->length += n;
}

static const Token *some_token(Explore *x) {
  return &x->tokens[pick(x, x->token_count)];
}

static Input mutate(Explore *x, const Input *from) {
  Input out;
  out.length = from->length;
  out.data = malloc(from->length + 1u);
  memcpy(out.data, from->data, from->length);
  int steps = 1 + (int)pick(x, 4);
  for (int s = 0; s < steps; s++) {
    size_t at = pick(x, out.length + 1u);
    switch (pick(x, 11)) {
    case 0:
      if (out.length) {
        out.data[pick(x, out.length)] ^= (unsigned char)(1u << pick(x, 8));
      }
      break;
    case 1:
      if (out.length) {
        out.data[pick(x, out.length)] = (unsigned char)next_random(x);
      }
      break;
    case 2: {
      const Token *t = some_token(x);
      if (out.length >= (size_t)t->length) {
        size_t p = pick(x, out.length - (size_t)t->length + 1u);
        memcpy(out.data + p, t->bytes, (size_t)t->length);
      }
      break;
    }
    case 3: {
      const Token *t = some_token(x);
      insert_bytes(&out, at, t->bytes, (size_t)t->length);
      break;
    }
    case 4:
      if (out.length) {
        size_t p = pick(x, out.length);
        size_t n = 1u + pick(x, 16);
        if (p + n > out.length) {
          n = out.length - p;
        }
        memmove(out.data + p, out.data + p + n, out.length - p - n);
        out.length -= n;
      }
      break;
    case 5:
      if (out.length) {
        size_t p = pick(x, out.length);
        size_t n = 1u + pick(x, 16);
        if (p + n > out.length) {
          n = out.length - p;
        }
        unsigned char chunk[16];
        memcpy(chunk, out.data + p, n);
        size_t times = 1u + pick(x, 64);
        for (size_t r = 0; r < times; r++) {
          insert_bytes(&out, p, chunk, n);
        }
      }
      break;
    case 6: {
      unsigned char c = x->token_count && pick(x, 2)
                            ? some_token(x)->bytes[0]
                            : (unsigned char)(33 + pick(x, 94));
      size_t n = 1u + pick(x, 80);
      for (size_t r = 0; r < n; r++) {
        insert_bytes(&out, at, &c, 1);
      }
      break;
    }
    case 7: {
      unsigned char nl = '\n';
      insert_bytes(&out, out.length, &nl, 1);
      break;
    }
    case 8:
      if (x->queue_count > 1u) {
        const Input *other = &x->queue[pick(x, x->queue_count)];
        size_t keep = pick(x, out.length + 1u);
        size_t from_at = pick(x, other->length + 1u);
        out.length = keep;
        insert_bytes(&out, keep, other->data + from_at, other->length - from_at);
      }
      break;
    case 9: {
      const Token *t = some_token(x);
      for (int tries = 0; tries < 16 && t->length < 2; tries++) {
        t = some_token(x);
      }
      size_t need = 2u * (size_t)t->length;
      if (out.length < need) {
        unsigned char zero[16] = {0};
        insert_bytes(&out, out.length, zero, need - out.length);
      }
      if (out.length >= need) {
        size_t p = pick(x, out.length - need + 1u);
        memcpy(out.data + p, t->bytes, (size_t)t->length);
        memcpy(out.data + p + (size_t)t->length, t->bytes, (size_t)t->length);
      }
      break;
    }
    default: {
      unsigned char chunk[20];
      size_t n = 1u + pick(x, 20);
      for (size_t r = 0; r < n; r++) {
        chunk[r] = (unsigned char)(32 + pick(x, 95));
      }
      insert_bytes(&out, at, chunk, n);
      break;
    }
    }
  }
  return out;
}

static void keep_input(Explore *x, Input in) {
  if (x->queue_count < EXPLORE_QUEUE) {
    x->queue[x->queue_count++] = in;
    return;
  }
  size_t slot = 1u + pick(x, EXPLORE_QUEUE - 1u);
  free(x->queue[slot].data);
  x->queue[slot] = in;
}

static unsigned long long input_hash(const Input *in) {
  unsigned long long h = 1469598103934665603ull;
  for (size_t i = 0; i < in->length; i++) {
    h = (h ^ in->data[i]) * 1099511628211ull;
  }
  return (h ^ (in->length * 0x9E3779B97F4A7C15ull)) | 1ull;
}

static int seen_has(const Seen *s, unsigned long long key) {
  key |= 1ull << 63;
  if (!s->cap) {
    return 0;
  }
  size_t at = (size_t)(key * 0x9E3779B97F4A7C15ull) & (s->cap - 1u);
  while (s->slots[at]) {
    if (s->slots[at] == key) {
      return 1;
    }
    at = (at + 1u) & (s->cap - 1u);
  }
  return 0;
}

static int input_known(Explore *x, const Input *in) {
  return seen_has(&x->tried, input_hash(in));
}

static int try_input(Explore *x, Input in) {
  if (!seen_add(&x->tried, input_hash(&in))) {
    free(in.data);
    return IR_INTERP_OK;
  }
  Outcome o;
  run_one(x, &in, &o, NULL);
  if (o.location.line) {
    record(x, &in, &o);
  }
  if (o.fresh) {
    keep_input(x, in);
  } else {
    free(in.data);
  }
  return o.status;
}

static double now_seconds(void) {
  return mettle_now_ms() / 1000.0;
}

static Input copy_input(const Input *from) {
  Input in;
  in.length = from->length;
  in.data = malloc(from->length + 1u);
  memcpy(in.data, from->data, from->length);
  return in;
}

static void solve_from(Explore *x, Input base, double deadline_ms,
                       IRConcolic *cc) {
  Outcome o;
  double start = mettle_now_ms();
  run_one(x, &base, &o, cc);
  IRConcolicInput made[EXPLORE_SOLVED];
  size_t count = ir_concolic_solve(
      cc, made, x->systematic ? EXPLORE_SOLVED_SYSTEMATIC : EXPLORE_SOLVED,
      deadline_ms);
  x->solve_ms += mettle_now_ms() - start;
  for (size_t n = 0; n < count; n++) {
    size_t i = count - 1u - n;
    Input in = {made[i].data, made[i].length};
    if (input_known(x, &in)) {
      free(in.data);
      continue;
    }
    if (x->pending_count == EXPLORE_PENDING) {
      free(x->pending[x->pending_head].data);
      x->pending_head = (x->pending_head + 1u) % EXPLORE_PENDING;
      x->pending_count--;
    }
    x->pending[(x->pending_head + x->pending_count++) % EXPLORE_PENDING] =
        copy_input(&in);
    x->fuel = made[i].bug && x->bug_steps < EXPLORE_BUG_STEPS
                  ? EXPLORE_FUEL + EXPLORE_BUG_STEPS - x->bug_steps
                  : EXPLORE_FUEL;
    try_input(x, in);
    x->fuel = EXPLORE_FUEL;
  }
  free(base.data);
}

static void try_shape(Explore *x, const Input *base) {
  if (base->length + 1u < EXPLORE_MAX_INPUT) {
    Input longer;
    longer.length = base->length + 1u;
    longer.data = malloc(longer.length + 1u);
    memcpy(longer.data, base->data, base->length);
    longer.data[base->length] =
        base->length ? base->data[base->length - 1u] : 'a';
    try_input(x, longer);
  }
  if (base->length && base->length <= EXPLORE_DOUBLE_MAX) {
    Input twice;
    twice.length = base->length * 2u;
    twice.data = malloc(twice.length + 1u);
    memcpy(twice.data, base->data, base->length);
    memcpy(twice.data + base->length, base->data, base->length);
    try_input(x, twice);
  }
  if (base->length > 1u) {
    Input shorter;
    shorter.length = base->length - 1u;
    shorter.data = malloc(shorter.length + 1u);
    memcpy(shorter.data, base->data, shorter.length);
    try_input(x, shorter);
  }
}

static void search(Explore *x, IRConcolic *cc) {
  while (x->expansions < EXPLORE_EXPANSIONS && x->steps < EXPLORE_STEPS &&
         now_seconds() < x->end) {
    Input base;
    if (x->root_next < x->root_count) {
      base = x->roots[x->root_next++];
    } else if (x->solved_upto < x->queue_count &&
               (!x->pending_count || x->expansions % 2)) {
      base = copy_input(&x->queue[x->solved_upto++]);
    } else if (x->pending_count) {
      x->pending_count--;
      base = x->pending[(x->pending_head + x->pending_count) % EXPLORE_PENDING];
    } else {
      return;
    }
    x->expansions++;
    try_shape(x, &base);
    solve_from(x, base, x->end * 1000.0, cc);
  }
}

static IRFunction *find_main(IRProgram *program) {
  for (size_t i = 0; i < program->function_count; i++) {
    IRFunction *fn = program->functions[i];
    if (fn && fn->name && strcmp(fn->name, "main") == 0 && fn->instruction_count) {
      return fn;
    }
  }
  return NULL;
}

size_t ir_explore_program(IRProgram *program, double seconds, int systematic,
                          IRExploreFinding **out) {
  *out = NULL;
  Explore x;
  memset(&x, 0, sizeof(x));
  x.fuel = EXPLORE_FUEL;
  x.program = program;
  x.main_fn = program ? find_main(program) : NULL;
  if (!x.main_fn || x.main_fn->parameter_count != 2u) {
    return 0;
  }
  snprintf(x.path, sizeof(x.path), "mettle-explore-input");
  x.rng = 0x9E3779B97F4A7C15ull;
  collect_tokens(&x);
  static const char *const seeds[] = {
      "", "a\n", "0\n", "a b\n", "a=1\n", "1,2\n", "#a\n",
      "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\n",
      "a b c d e f g h i j k l m n o p q r s t u v w x y z\n",
      "0 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19\n"};
  size_t seed_count = sizeof(seeds) / sizeof(seeds[0]);
  double start = now_seconds();
  for (size_t i = 0; i < seed_count; i++) {
    Input in;
    in.length = strlen(seeds[i]);
    in.data = malloc(in.length + 1u);
    memcpy(in.data, seeds[i], in.length);
    if (x.root_count < EXPLORE_ROOTS) {
      x.roots[x.root_count++] = copy_input(&in);
    }
    int status = try_input(&x, in);
    if (i == 0 && status == IR_INTERP_UNSUPPORTED && !x.queue_count) {
      for (size_t r = 0; r < x.root_count; r++) {
        free(x.roots[r].data);
      }
      free(x.tokens);
      free(x.seen.slots);
      free(x.tried.slots);
      return 0;
    }
  }
  static const size_t repeats[] = {4u, 16u, 64u};
  for (size_t t = 0; t < x.token_count; t++) {
    if (x.tokens[t].length != 1 || x.tokens[t].bytes[0] == '\n') {
      continue;
    }
    for (size_t r = 0; r < sizeof(repeats) / sizeof(repeats[0]); r++) {
      Input in;
      in.length = repeats[r] + 1u;
      in.data = malloc(in.length + 1u);
      memset(in.data, x.tokens[t].bytes[0], repeats[r]);
      in.data[repeats[r]] = '\n';
      try_input(&x, in);
    }
  }
  if (!x.queue_count) {
    Input empty = {malloc(1), 0};
    keep_input(&x, empty);
  }
  x.cc = ir_concolic_create();
  x.end = start + EXPLORE_SEARCH_SECONDS;
  x.systematic = 1;
  if (x.cc) {
    ir_concolic_set_flip_limit(x.cc, 1024);
    search(&x, x.cc);
    ir_concolic_set_flip_limit(x.cc, 0);
  }
  x.systematic = 0;
  start = now_seconds();
  while (!systematic && x.runs < EXPLORE_RUNS &&
         now_seconds() - start < seconds) {
    double elapsed_ms = (now_seconds() - start) * 1000.0;
    if (x.cc && (x.solved_upto < x.queue_count || x.pending_count) &&
        x.solve_ms <= elapsed_ms * 0.6) {
      double end_ms = (start + seconds) * 1000.0;
      double cap_ms = mettle_now_ms() + seconds * 250.0;
      Input base;
      if (x.solved_upto < x.queue_count) {
        base = copy_input(&x.queue[x.solved_upto++]);
      } else {
        base = x.pending[x.pending_head];
        x.pending_head = (x.pending_head + 1u) % EXPLORE_PENDING;
        x.pending_count--;
      }
      solve_from(&x, base, cap_ms < end_ms ? cap_ms : end_ms, x.cc);
      continue;
    }
    size_t index = x.queue_count > 4u && pick(&x, 2)
                       ? x.queue_count - 1u - pick(&x, 4)
                       : pick(&x, x.queue_count);
    try_input(&x, mutate(&x, &x.queue[index]));
  }
  ir_concolic_destroy(x.cc);
  while (x.pending_count) {
    free(x.pending[x.pending_head].data);
    x.pending_head = (x.pending_head + 1u) % EXPLORE_PENDING;
    x.pending_count--;
  }
  for (size_t i = 0; i < x.queue_count; i++) {
    free(x.queue[i].data);
  }
  free(x.tokens);
  free(x.seen.slots);
  free(x.tried.slots);
  for (size_t i = x.root_next; i < x.root_count; i++) {
    free(x.roots[i].data);
  }
  *out = x.found;
  return x.found_count;
}
