#include "codegen/binary/riscv_ir.h"
#include "common.h"
#include "mtlc/type.h"

#include <stdlib.h>
#include <string.h>

#define RV_SI_SAVED 12
#define RV_SI_LIMIT 4096
#define RV_SI_CALL 4
#define RV_SI_SAVE 2
#define RV_SI_SPILL 4

typedef struct {
  const char *name;
  int words;
} RvSiName;

typedef struct {
  const IRFunction *fn;
  int word;
  RvSiName *names;
  size_t count;
  size_t cap;
  size_t sets;
  unsigned long long *in;
  long *target;
} RvSi;

static MTLC_THREAD_LOCAL int g_rv_si_word = 4;
static MTLC_THREAD_LOCAL const IRFunction *g_rv_si_fn = NULL;
static MTLC_THREAD_LOCAL int g_rv_si_last = 0;
static MTLC_THREAD_LOCAL int g_rv_si_fanout = 2;

static int rv_si_order(const void *a, const void *b) {
  return strcmp(((const RvSiName *)a)->name, ((const RvSiName *)b)->name);
}

static int rv_si_writes(IROpcode op) {
  switch (op) {
  case IR_OP_ASSIGN:
  case IR_OP_ADDRESS_OF:
  case IR_OP_LOAD:
  case IR_OP_BINARY:
  case IR_OP_UNARY:
  case IR_OP_CAST:
  case IR_OP_SELECT:
  case IR_OP_CALL:
  case IR_OP_CALL_INDIRECT:
  case IR_OP_PHI:
    return 1;
  default:
    return 0;
  }
}

static int rv_si_words(const RvSi *s, const MtlcType *type) {
  size_t size = type ? mtlc_type_size(type) : (size_t)s->word;
  if (type && (mtlc_type_is_aggregate(type) || size > 8)) {
    return 0;
  }
  return size > (size_t)s->word ? 2 : 1;
}

static int rv_si_param_words(const RvSi *s, const char *type) {
  if (type && strchr(type, '[')) {
    return 0;
  }
  return s->word == 4 && type && strstr(type, "64") && !strchr(type, '*')
             ? 2
             : 1;
}

static int rv_si_add(RvSi *s, const IROperand *op, int words) {
  if ((op->kind != IR_OPERAND_TEMP && op->kind != IR_OPERAND_SYMBOL) ||
      !op->name) {
    return 1;
  }
  if (s->count == s->cap) {
    size_t cap = s->cap ? s->cap * 2 : 64;
    RvSiName *grown = realloc(s->names, cap * sizeof(*grown));
    if (!grown) {
      return 0;
    }
    s->names = grown;
    s->cap = cap;
  }
  s->names[s->count].name = op->name;
  s->names[s->count++].words = words;
  return 1;
}

static long rv_si_find(const RvSi *s, const IROperand *op) {
  RvSiName key;
  const RvSiName *hit;
  if ((op->kind != IR_OPERAND_TEMP && op->kind != IR_OPERAND_SYMBOL) ||
      !op->name || s->count == 0) {
    return -1;
  }
  key.name = op->name;
  key.words = 0;
  hit = bsearch(&key, s->names, s->count, sizeof(*hit), rv_si_order);
  return hit ? (long)(hit - s->names) : -1;
}

static int rv_si_collect(RvSi *s) {
  const IRFunction *fn = s->fn;
  size_t i;
  size_t k;
  size_t kept = 0;
  for (i = 0; i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    int words = in->op == IR_OP_DECLARE_LOCAL
                    ? rv_si_param_words(s, in->text)
                    : rv_si_words(s, in->value_type);
    if (in->op == IR_OP_ADDRESS_OF && !rv_si_add(s, &in->lhs, 0)) {
      return 0;
    }
    if ((rv_si_writes(in->op) || in->op == IR_OP_DECLARE_LOCAL) &&
        !rv_si_add(s, &in->dest, words)) {
      return 0;
    }
  }
  for (k = 0; k < fn->parameter_count; k++) {
    IROperand op;
    memset(&op, 0, sizeof(op));
    op.kind = IR_OPERAND_SYMBOL;
    op.name = fn->parameter_names[k];
    if (!rv_si_add(s, &op, rv_si_param_words(
                               s, fn->parameter_types
                                      ? fn->parameter_types[k]
                                      : NULL))) {
      return 0;
    }
  }
  qsort(s->names, s->count, sizeof(*s->names), rv_si_order);
  for (i = 0; i < s->count; i++) {
    if (kept > 0 && strcmp(s->names[kept - 1].name, s->names[i].name) == 0) {
      if (s->names[i].words == 0 || s->names[kept - 1].words == 0) {
        s->names[kept - 1].words = 0;
      } else if (s->names[i].words > s->names[kept - 1].words) {
        s->names[kept - 1].words = s->names[i].words;
      }
      continue;
    }
    s->names[kept++] = s->names[i];
  }
  s->count = kept;
  return 1;
}

static long rv_si_label(const IRFunction *fn, const char *name) {
  size_t i;
  for (i = 0; i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    if (in->op == IR_OP_LABEL && in->text && strcmp(in->text, name) == 0) {
      return (long)i;
    }
  }
  return -1;
}

static unsigned long long *rv_si_set(const RvSi *s, size_t at) {
  return &s->in[at * s->sets];
}

static void rv_si_use(const RvSi *s, unsigned long long *set,
                      const IROperand *op) {
  long k = rv_si_find(s, op);
  if (k >= 0) {
    set[k / 64] |= 1ull << (k % 64);
  }
}

static int rv_si_step(RvSi *s, size_t at, unsigned long long *out,
                      unsigned long long *now) {
  const IRInstruction *in = &s->fn->instructions[at];
  size_t n = s->fn->instruction_count;
  size_t w;
  size_t k;
  long def = rv_si_writes(in->op) ? rv_si_find(s, &in->dest) : -1;
  int changed = 0;
  memset(out, 0, s->sets * sizeof(*out));
  if (in->op != IR_OP_JUMP && in->op != IR_OP_RETURN && at + 1 < n) {
    for (w = 0; w < s->sets; w++) {
      out[w] |= rv_si_set(s, at + 1)[w];
    }
  }
  if (s->target[at] >= 0) {
    for (w = 0; w < s->sets; w++) {
      out[w] |= rv_si_set(s, (size_t)s->target[at])[w];
    }
  }
  memcpy(now, out, s->sets * sizeof(*now));
  if (def >= 0) {
    now[def / 64] &= ~(1ull << (def % 64));
  }
  if (in->op != IR_OP_DECLARE_LOCAL && in->op != IR_OP_LABEL &&
      in->op != IR_OP_NOP) {
    rv_si_use(s, now, &in->lhs);
    rv_si_use(s, now, &in->rhs);
    for (k = 0; k < in->argument_count; k++) {
      rv_si_use(s, now, &in->arguments[k]);
    }
    if (!rv_si_writes(in->op)) {
      rv_si_use(s, now, &in->dest);
    }
  }
  for (w = 0; w < s->sets; w++) {
    changed |= now[w] != rv_si_set(s, at)[w];
    rv_si_set(s, at)[w] = now[w];
  }
  return changed;
}

static int rv_si_across(const RvSi *s, const unsigned long long *live,
                        const IRInstruction *call) {
  long skip = rv_si_writes(call->op) ? rv_si_find(s, &call->dest) : -1;
  int words = 0;
  size_t k;
  for (k = 0; k < s->count; k++) {
    if ((long)k != skip && ((live[k / 64] >> (k % 64)) & 1ull)) {
      words += s->names[k].words;
    }
  }
  return words;
}

static int rv_si_pressure(const IRFunction *fn, int word) {
  RvSi s;
  size_t n = fn->instruction_count;
  unsigned long long *out = NULL;
  unsigned long long *now = NULL;
  size_t i;
  int most = -1;
  int changed = 1;
  int rounds = 0;
  memset(&s, 0, sizeof(s));
  s.fn = fn;
  s.word = word;
  if (n == 0 || n > RV_SI_LIMIT || !rv_si_collect(&s)) {
    goto done;
  }
  s.sets = s.count / 64 + 1;
  s.in = calloc((n + 1) * s.sets, sizeof(*s.in));
  s.target = malloc((n + 1) * sizeof(*s.target));
  out = calloc(s.sets, sizeof(*out));
  now = calloc(s.sets, sizeof(*now));
  if (!s.in || !s.target || !out || !now) {
    goto done;
  }
  for (i = 0; i < n; i++) {
    const IRInstruction *in = &fn->instructions[i];
    s.target[i] = in->op != IR_OP_LABEL && in->text ? rv_si_label(fn, in->text)
                                                    : -1;
  }
  while (changed && rounds++ < 64) {
    changed = 0;
    for (i = n; i-- > 0;) {
      changed |= rv_si_step(&s, i, out, now);
    }
  }
  most = changed ? -1 : 0;
  for (i = 0; most >= 0 && i + 1 < n; i++) {
    const IRInstruction *in = &fn->instructions[i];
    int words;
    if (in->op != IR_OP_CALL || !in->text || !fn->name ||
        strcmp(in->text, fn->name) != 0) {
      continue;
    }
    words = rv_si_across(&s, rv_si_set(&s, i + 1), in);
    most = words > most ? words : most;
  }
done:
  free(s.names);
  free(s.in);
  free(s.target);
  free(out);
  free(now);
  return most;
}

static int rv_si_calls(const IRFunction *fn) {
  int calls = 0;
  size_t i;
  for (i = 0; i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    calls += in->op == IR_OP_CALL && in->text && fn->name &&
             strcmp(in->text, fn->name) == 0;
    calls += in->op == IR_OP_LABEL && in->text &&
             strncmp(in->text, "__tre_loop_", 11) == 0;
  }
  return calls;
}

static long rv_si_call_cost(const IRFunction *fn, int live) {
  RvSi s;
  long cost = RV_SI_CALL;
  size_t k;
  memset(&s, 0, sizeof(s));
  s.word = g_rv_si_word;
  for (k = 0; k < fn->parameter_count; k++) {
    cost += RV_SI_SAVE * rv_si_param_words(
                             &s, fn->parameter_types ? fn->parameter_types[k]
                                                     : NULL);
  }
  if (live <= RV_SI_SAVED) {
    return cost + RV_SI_SAVE * live;
  }
  return cost + RV_SI_SAVE * RV_SI_SAVED +
         RV_SI_SPILL * (long)(live - RV_SI_SAVED);
}

static int rv_si_ok(const IRFunction *fn, int depth) {
  int now = rv_si_pressure(fn, g_rv_si_word);
  int next = 2 * now;
  long fanout;
  if (now < 0) {
    g_rv_si_fn = NULL;
    return 0;
  }
  if (depth > 0 && fn == g_rv_si_fn && g_rv_si_last > 0) {
    next = (now * now + g_rv_si_last - 1) / g_rv_si_last;
  } else {
    g_rv_si_fanout = rv_si_calls(fn);
  }
  g_rv_si_fn = fn;
  g_rv_si_last = now;
  fanout = g_rv_si_fanout > 2 ? g_rv_si_fanout : 2;
  return fanout * rv_si_call_cost(fn, now) > rv_si_call_cost(fn, next);
}

RiscvSelfInlineGate riscv_self_inline_gate(int xlen) {
  g_rv_si_word = xlen / 8;
  g_rv_si_fn = NULL;
  g_rv_si_last = 0;
  return rv_si_ok;
}
