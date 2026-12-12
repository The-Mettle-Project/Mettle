#include "../proof/smt.h"

#define CC_PATH_CAP 4096u
#define CC_MAX_LENGTH 4096u
#define CC_QUERY_CAP 1024u
#define CC_SHADOW_LIMIT (1LL << 20)
#define CC_CONFLICTS 2000u
#define CC_FLIP_CIRCUIT_LIMIT 60000u
#define CC_SESSION_USES 128u
#define CC_ENUMERATE_NODES 16u
#define CC_SWEEP_NODES 32u
#define CC_HINT_NODES 256u
#define CC_SAT_FLIPS 300u
#define CC_SAT_QUERIES 24u
#define CC_QUERY_BUDGET 200000u
#define CC_LENGTH_BUDGET 20000u
#define CC_SAT_SITE 128u
#define CC_QUERY_CONFLICTS 400000u
#define CC_QUERY_FIRST 20000u
#define CC_CIRCUIT_LIMIT 400000u
#define CC_SITE_SLOTS 4096u

typedef struct {
  SmtTerm cond;
  const IRInstruction *at;
  uint64_t mask;
} IICcStep;

typedef struct {
  SmtTerm bad;
  size_t path;
  const IRInstruction *at;
  uint64_t mask;
} IICcQuery;

typedef struct {
  const void *site;
  unsigned count;
} IICcSite;

typedef struct {
  SmtTerm t;
  SmtTerm a[3];
  unsigned char kind;
  unsigned char w;
  unsigned char wa;
  unsigned char wb;
  unsigned char n;
  unsigned char hi;
  unsigned char lo;
  unsigned char generic;
  signed char var;
} IICcOp;

struct IRConcolic {
  SmtCtx *ctx;
  SmtSort bv8;
  SmtSort bv64;
  SmtTerm *inputs;
  SmtTerm length_var;
  size_t input_cap;
  uint64_t *values;
  uint32_t *stamps;
  uint64_t *masks;
  size_t term_cap;
  uint32_t stamp;
  const unsigned char *data;
  size_t length;
  IICcStep *path;
  size_t path_count;
  size_t path_cap;
  int truncated;
  IICcQuery *queries;
  size_t query_count;
  size_t query_cap;
  IICcSite sites[CC_SITE_SLOTS];
  unsigned flip_limit;
  SmtSession *session;
  unsigned sat_flips;
  uint64_t query_conflicts;
  uint64_t length_conflicts;
  IICcOp *ops;
  size_t ops_cap;
  uint32_t *span_lo;
  uint32_t *span_hi;
  unsigned char *span_done;
  size_t span_cap;
  SmtTerm *span_stack;
  size_t span_stack_cap;
  unsigned sat_queries;
  unsigned sat_length_queries;
  unsigned session_uses;
  uint64_t *eval_values;
  uint32_t *eval_stamps;
  size_t eval_cap;
  uint32_t eval_now;
  SmtTerm *eval_stack;
  size_t eval_stack_cap;
  SmtTerm *eval_order;
  size_t eval_order_cap;
  size_t eval_order_count;
  size_t eval_dep_count;
  SmtTerm eval_root;
  unsigned *tried_counts;
  unsigned long long *tried;
  size_t tried_cap;
  size_t tried_count;
};

IRConcolic *ir_concolic_create(void) {
  IRConcolic *c = (IRConcolic *)calloc(1, sizeof(IRConcolic));
  if (!c) {
    return NULL;
  }
  c->ctx = smt_ctx_new();
  if (!c->ctx) {
    free(c);
    return NULL;
  }
  c->bv8 = smt_bv_sort(c->ctx, 8);
  c->bv64 = smt_bv_sort(c->ctx, 64);
  return c;
}

void ir_concolic_destroy(IRConcolic *c) {
  if (!c) {
    return;
  }
  smt_session_free(c->session);
  free(c->eval_values);
  free(c->eval_stamps);
  free(c->eval_stack);
  free(c->eval_order);
  free(c->ops);
  free(c->span_lo);
  free(c->span_hi);
  free(c->span_done);
  free(c->span_stack);
  smt_ctx_free(c->ctx);
  free(c->inputs);
  free(c->values);
  free(c->stamps);
  free(c->masks);
  free(c->path);
  free(c->queries);
  free(c->tried);
  free(c->tried_counts);
  free(c);
}

static int cc_room(IRConcolic *c, SmtTerm t) {
  if ((size_t)t < c->term_cap) {
    return 1;
  }
  size_t cap = c->term_cap ? c->term_cap : 4096u;
  while (cap <= (size_t)t) {
    cap *= 2u;
  }
  uint64_t *values = (uint64_t *)realloc(c->values, cap * sizeof(uint64_t));
  if (!values) {
    return 0;
  }
  c->values = values;
  uint32_t *stamps = (uint32_t *)realloc(c->stamps, cap * sizeof(uint32_t));
  if (!stamps) {
    return 0;
  }
  c->stamps = stamps;
  uint64_t *masks = (uint64_t *)realloc(c->masks, cap * sizeof(uint64_t));
  if (!masks) {
    return 0;
  }
  c->masks = masks;
  memset(c->stamps + c->term_cap, 0, (cap - c->term_cap) * sizeof(uint32_t));
  memset(c->masks + c->term_cap, 0, (cap - c->term_cap) * sizeof(uint64_t));
  c->term_cap = cap;
  return 1;
}

static SmtTerm cc_note(IRConcolic *c, SmtTerm t, uint64_t value, uint64_t mask) {
  if (!t || smt_term_is_const(c->ctx, t) || smt_term_kind(c->ctx, t) == SMT_K_TRUE ||
      smt_term_kind(c->ctx, t) == SMT_K_FALSE || !cc_room(c, t)) {
    return 0;
  }
  c->values[t] = value;
  c->stamps[t] = c->stamp;
  c->masks[t] |= mask;
  return t;
}

static int cc_span(IRConcolic *c, SmtTerm root, uint32_t *lo, uint32_t *hi) {
  SmtCtx *ctx = c->ctx;
  size_t need = smt_ctx_term_count(ctx) + 1u;
  if (need > c->span_cap) {
    size_t cap = c->span_cap ? c->span_cap : 4096u;
    while (cap < need) {
      cap *= 2u;
    }
    uint32_t *l = (uint32_t *)realloc(c->span_lo, cap * sizeof(uint32_t));
    if (!l) {
      return 0;
    }
    c->span_lo = l;
    uint32_t *h = (uint32_t *)realloc(c->span_hi, cap * sizeof(uint32_t));
    if (!h) {
      return 0;
    }
    c->span_hi = h;
    unsigned char *d = (unsigned char *)realloc(c->span_done, cap);
    if (!d) {
      return 0;
    }
    c->span_done = d;
    memset(c->span_done + c->span_cap, 0, cap - c->span_cap);
    c->span_cap = cap;
  }
  size_t top = 0;
  if (c->span_stack_cap == 0) {
    c->span_stack_cap = 1024u;
    c->span_stack = (SmtTerm *)malloc(c->span_stack_cap * sizeof(SmtTerm));
    if (!c->span_stack) {
      c->span_stack_cap = 0;
      return 0;
    }
  }
  c->span_stack[top++] = root;
  while (top) {
    SmtTerm t = c->span_stack[top - 1u];
    if (c->span_done[t]) {
      top--;
      continue;
    }
    unsigned n = smt_term_nargs(ctx, t);
    int ready = 1;
    for (unsigned i = 0; i < n; i++) {
      SmtTerm x = smt_term_arg(ctx, t, i);
      if (!c->span_done[x]) {
        if (top == c->span_stack_cap) {
          size_t cap = c->span_stack_cap * 2u;
          SmtTerm *stack = (SmtTerm *)realloc(c->span_stack, cap * sizeof(SmtTerm));
          if (!stack) {
            return 0;
          }
          c->span_stack = stack;
          c->span_stack_cap = cap;
        }
        c->span_stack[top++] = x;
        ready = 0;
      }
    }
    if (!ready) {
      continue;
    }
    uint32_t l = UINT32_MAX, h = 0;
    if (smt_term_kind(ctx, t) == SMT_K_VAR) {
      const char *name = smt_term_name(ctx, t);
      unsigned k = 0;
      if (name && name[0] == 'i' && name[1] == 'n' && sscanf(name + 2, "%u", &k) == 1) {
        l = h = k;
      }
    }
    for (unsigned i = 0; i < n; i++) {
      SmtTerm x = smt_term_arg(ctx, t, i);
      l = c->span_lo[x] < l ? c->span_lo[x] : l;
      h = c->span_hi[x] > h ? c->span_hi[x] : h;
    }
    c->span_lo[t] = l;
    c->span_hi[t] = h;
    c->span_done[t] = 1;
    top--;
  }
  *lo = c->span_lo[root];
  *hi = c->span_hi[root];
  return 1;
}

static uint64_t cc_mask(IRConcolic *c, SmtTerm t) {
  return t && (size_t)t < c->term_cap ? c->masks[t] : 0;
}

static int cc_known(IRConcolic *c, SmtTerm t, uint64_t *value) {
  if (!t || (size_t)t >= c->term_cap || c->stamps[t] != c->stamp) {
    return 0;
  }
  *value = c->values[t];
  return 1;
}

static SmtTerm cc_const(IRConcolic *c, uint64_t v) {
  return smt_bv_u64(c->ctx, 64, v);
}

static SmtTerm cc_input(IRConcolic *c, size_t k) {
  if (k >= c->length) {
    return 0;
  }
  if (k >= c->input_cap) {
    size_t cap = c->input_cap ? c->input_cap : 256u;
    while (cap <= k) {
      cap *= 2u;
    }
    SmtTerm *inputs = (SmtTerm *)realloc(c->inputs, cap * sizeof(SmtTerm));
    if (!inputs) {
      return 0;
    }
    memset(inputs + c->input_cap, 0, (cap - c->input_cap) * sizeof(SmtTerm));
    c->inputs = inputs;
    c->input_cap = cap;
  }
  if (!c->inputs[k]) {
    char name[32];
    snprintf(name, sizeof(name), "in%zu", k);
    c->inputs[k] = smt_var(c->ctx, name, c->bv8);
  }
  return cc_note(c, c->inputs[k], c->data[k], 1ull << (k % 63u));
}

static SmtTerm cc_of(IRInterpMachine *m, const IRInterpValue *v) {
  uint64_t known = 0;
  if (!m->cc || !v->term || v->is_float ||
      !cc_known(m->cc, v->term, &known) || known != (uint64_t)v->i) {
    return 0;
  }
  return v->term;
}

static SmtTerm cc_ext(IRConcolic *c, SmtTerm t, int size, int is_unsigned,
                      uint64_t value) {
  if (!t || size >= 8) {
    return t;
  }
  SmtTerm low = smt_extract(c->ctx, t, (unsigned)size * 8u - 1u, 0);
  SmtTerm wide = is_unsigned ? smt_zext(c->ctx, low, 64u - (unsigned)size * 8u)
                             : smt_sext(c->ctx, low, 64u - (unsigned)size * 8u);
  return cc_note(c, wide, value, cc_mask(c, t));
}

static SmtTerm cc_bool(IRConcolic *c, SmtTerm t, uint64_t mask) {
  if (!t) {
    return 0;
  }
  return cc_note(c, t, 0, mask);
}

static SmtTerm cc_truth(IRConcolic *c, SmtTerm value) {
  return cc_bool(c, smt_not(c->ctx, smt_eq(c->ctx, value, cc_const(c, 0))),
                 cc_mask(c, value));
}

static unsigned cc_site_count(IRConcolic *c, const void *site) {
  size_t slot = (size_t)(((uintptr_t)site >> 4) * 2654435761u) % CC_SITE_SLOTS;
  for (size_t probe = 0; probe < CC_SITE_SLOTS; probe++) {
    IICcSite *s = &c->sites[(slot + probe) % CC_SITE_SLOTS];
    if (s->site == site) {
      return ++s->count;
    }
    if (!s->site) {
      s->site = site;
      s->count = 1;
      return 1;
    }
  }
  return 1u << 20;
}

static void cc_step(IRInterpMachine *m, SmtTerm cond, int truth) {
  IRConcolic *c = m->cc;
  if (!c || !cond || c->truncated) {
    return;
  }
  SmtTerm taken = truth ? cond : smt_not(c->ctx, cond);
  if (smt_term_kind(c->ctx, taken) == SMT_K_TRUE) {
    return;
  }
  if (cc_mask(c, cond) == 1ull << 63) {
    unsigned seen = cc_site_count(
        c, (const void *)((uintptr_t)m->current_insn ^ 0x5bd1e995u));
    if (seen & (seen - 1u)) {
      return;
    }
  }
  if (c->path_count == c->path_cap) {
    if (c->path_cap >= CC_PATH_CAP) {
      c->truncated = 1;
      m->cc = NULL;
      return;
    }
    size_t cap = c->path_cap ? c->path_cap * 2u : 256u;
    IICcStep *path = (IICcStep *)realloc(c->path, cap * sizeof(IICcStep));
    if (!path) {
      c->truncated = 1;
      return;
    }
    c->path = path;
    c->path_cap = cap;
  }
  IICcStep *s = &c->path[c->path_count++];
  s->cond = taken;
  s->at = m->current_insn;
  s->mask = cc_mask(c, cond);
}

static void cc_query(IRInterpMachine *m, SmtTerm bad, uint64_t mask,
                     uint64_t part) {
  IRConcolic *c = m->cc;
  if (!bad || c->truncated || smt_term_kind(c->ctx, bad) == SMT_K_FALSE) {
    return;
  }
  unsigned seen = cc_site_count(
      c, (const void *)((uintptr_t)m->current_insn ^
                        (uintptr_t)(part * 0x9E3779B97F4A7C15ull)));
  if (seen > 65536u || (seen & (seen - 1u)) != 0) {
    return;
  }
  if (c->query_count == c->query_cap) {
    if (c->query_cap >= CC_QUERY_CAP) {
      return;
    }
    size_t cap = c->query_cap ? c->query_cap * 2u : 64u;
    IICcQuery *queries =
        (IICcQuery *)realloc(c->queries, cap * sizeof(IICcQuery));
    if (!queries) {
      return;
    }
    c->queries = queries;
    c->query_cap = cap;
  }
  IICcQuery *q = &c->queries[c->query_count++];
  q->bad = bad;
  q->path = c->path_count;
  q->at = m->current_insn;
  q->mask = mask;
}

static void cc_range(IRInterpMachine *m, IIBuffer *buf, SmtTerm addr,
                     SmtTerm length, long long concrete_length) {
  IRConcolic *c = m->cc;
  if (!buf || (!addr && !length && !buf->cc_size)) {
    return;
  }
  SmtTerm offset = addr ? smt_mk2(c->ctx, SMT_K_BVSUB, addr, cc_const(c, buf->base))
                        : 0;
  if (!offset) {
    return;
  }
  SmtTerm n = length ? length : cc_const(c, (uint64_t)concrete_length);
  SmtTerm size = buf->cc_size ? buf->cc_size : cc_const(c, (uint64_t)buf->size);
  SmtTerm ok = smt_and(c->ctx, smt_mk2(c->ctx, SMT_K_BVULE, n, size),
                       smt_mk2(c->ctx, SMT_K_BVULE, offset,
                               smt_mk2(c->ctx, SMT_K_BVSUB, size, n)));
  cc_query(m, smt_not(c->ctx, ok),
           cc_mask(c, addr) | cc_mask(c, length) | cc_mask(c, buf->cc_size),
           buf->base);
}

static void cc_block_range(IRInterpMachine *m, IIBuffer *buf,
                           const IRInterpValue *pointer,
                           const IRInterpValue *length) {
  if (!m->cc || !buf) {
    return;
  }
  SmtTerm addr = cc_of(m, pointer);
  SmtTerm n = cc_of(m, length);
  if (!addr && !n && !buf->cc_size) {
    return;
  }
  if (!addr) {
    addr = cc_const(m->cc, (uint64_t)pointer->i);
  }
  cc_range(m, buf, addr, n, length->i);
}

static SmtTerm cc_alloc_size(IRInterpMachine *m, const IRInterpValue *args,
                             size_t count, long long size) {
  IRConcolic *c = m->cc;
  SmtTerm a = cc_of(m, &args[0]);
  SmtTerm b = count == 2 ? cc_of(m, &args[1]) : 0;
  if (!a && !b) {
    return 0;
  }
  uint64_t mask = cc_mask(c, a) | cc_mask(c, b);
  SmtTerm t = a ? a : cc_const(c, (uint64_t)args[0].i);
  if (count == 2) {
    t = smt_mk2(c->ctx, SMT_K_BVMUL, t, b ? b : cc_const(c, (uint64_t)args[1].i));
  }
  t = cc_note(c, t, (uint64_t)size, mask);
  if (t && m->explore) {
    cc_step(m, cc_bool(c, smt_mk2(c->ctx, SMT_K_BVULE, t, cc_const(c, 1ull << 24)),
                       mask),
            1);
  }
  return t;
}

static SmtTerm cc_input_value(IRInterpMachine *m, long long offset) {
  if (!m->cc || offset < 0) {
    return 0;
  }
  SmtTerm in = cc_input(m->cc, (size_t)offset);
  if (!in) {
    return 0;
  }
  return cc_note(m->cc, smt_zext(m->cc->ctx, in, 56), m->cc->data[offset],
                 cc_mask(m->cc, in));
}

static void cc_input_byte_is(IRInterpMachine *m, long long offset, int byte,
                             int truth) {
  SmtTerm in = m->cc ? cc_input(m->cc, (size_t)offset) : 0;
  if (in) {
    cc_step(m,
            cc_bool(m->cc, smt_eq(m->cc->ctx, in, smt_bv_u64(m->cc->ctx, 8, (uint64_t)byte)),
                    cc_mask(m->cc, in)),
            truth);
  }
}

static SmtTerm cc_read_count(IRInterpMachine *m, long long offset,
                             long long count, long long n) {
  IRConcolic *c = m->cc;
  if (!c || n >= count || offset < 0 || (size_t)offset > c->length ||
      c->length > CC_MAX_LENGTH) {
    return 0;
  }
  if (!c->length_var) {
    c->length_var = smt_var(c->ctx, "len", smt_bv_sort(c->ctx, 64));
  }
  uint64_t mask = 1ull << 63;
  SmtTerm length = cc_note(c, c->length_var, c->length, mask);
  SmtTerm from = cc_const(c, (uint64_t)offset);
  cc_step(m, cc_bool(c, smt_mk2(c->ctx, SMT_K_BVULE, length,
                                cc_const(c, CC_MAX_LENGTH)), mask), 1);
  cc_step(m, cc_bool(c, smt_mk2(c->ctx, SMT_K_BVULE, from, length), mask), 1);
  SmtTerm got = smt_mk2(c->ctx, SMT_K_BVSUB, length, from);
  cc_step(m, cc_bool(c, smt_mk2(c->ctx, SMT_K_BVULT, got,
                                cc_const(c, (uint64_t)count)), mask), 1);
  return cc_note(c, got, (uint64_t)n, mask);
}

static int cc_shadow(IIBuffer *buf) {
  if (buf->shadow) {
    return 1;
  }
  if (buf->size <= 0 || buf->size > CC_SHADOW_LIMIT) {
    return 0;
  }
  buf->shadow = (uint32_t *)calloc((size_t)buf->size, sizeof(uint32_t));
  return buf->shadow != NULL;
}

static void cc_after_read(IRInterpMachine *m, IIBuffer *buf, long long offset,
                          int size) {
  IRConcolic *c = m->cc;
  SmtTerm addr = m->cc_aterm;
  m->cc_aterm = 0;
  m->cc_rterm = 0;
  if (addr || buf->cc_size) {
    if (!addr) {
      addr = cc_const(c, buf->base + (unsigned long long)offset);
    }
    cc_range(m, buf, addr, 0, size);
  }
  if (!buf->shadow || !buf->data) {
    return;
  }
  int any = 0;
  for (int i = 0; i < size; i++) {
    uint64_t known = 0;
    SmtTerm t = buf->shadow[offset + i];
    if (t && cc_known(c, t, &known) && known == buf->data[offset + i]) {
      any = 1;
    } else if (t) {
      buf->shadow[offset + i] = 0;
    }
  }
  if (!any) {
    return;
  }
  SmtTerm whole = 0;
  uint64_t mask = 0, value = 0;
  for (int i = size - 1; i >= 0; i--) {
    SmtTerm t = buf->shadow[offset + i];
    if (!t) {
      t = smt_bv_u64(c->ctx, 8, buf->data[offset + i]);
    }
    mask |= cc_mask(c, t);
    value = (value << 8) | buf->data[offset + i];
    whole = whole ? smt_mk2(c->ctx, SMT_K_CONCAT, whole, t) : t;
  }
  if (size < 8) {
    whole = smt_zext(c->ctx, whole, 64u - (unsigned)size * 8u);
  }
  m->cc_rterm = cc_note(c, whole, value, mask);
}

static void cc_after_write(IRInterpMachine *m, IIBuffer *buf, long long offset,
                           int size) {
  IRConcolic *c = m->cc;
  SmtTerm addr = m->cc_aterm;
  SmtTerm value = m->cc_wterm;
  m->cc_aterm = 0;
  m->cc_wterm = 0;
  if (addr || buf->cc_size) {
    if (!addr) {
      addr = cc_const(c, buf->base + (unsigned long long)offset);
    }
    cc_range(m, buf, addr, 0, size);
  }
  if (!value) {
    ii_sym_clear(buf, offset, size);
    return;
  }
  if (!cc_shadow(buf)) {
    return;
  }
  uint64_t mask = cc_mask(c, value);
  for (int i = 0; i < size; i++) {
    SmtTerm byte = smt_extract(c->ctx, value, (unsigned)i * 8u + 7u, (unsigned)i * 8u);
    buf->shadow[offset + i] = cc_note(c, byte, buf->data[offset + i], mask);
  }
}

static void cc_copy(IRInterpMachine *m, IIBuffer *to, long long to_off,
                    IIBuffer *from, long long from_off, long long n) {
  if (!m->cc || n <= 0) {
    return;
  }
  if (!from->shadow) {
    ii_sym_clear(to, to_off, n);
    return;
  }
  if (!cc_shadow(to)) {
    return;
  }
  memmove(to->shadow + to_off, from->shadow + from_off,
          (size_t)n * sizeof(uint32_t));
}

static void cc_mark_input(IRInterpMachine *m, IIBuffer *buf, long long offset,
                          long long n, long long input_offset) {
  if (!m->cc || n <= 0 || !cc_shadow(buf)) {
    return;
  }
  for (long long i = 0; i < n; i++) {
    buf->shadow[offset + i] = cc_input(m->cc, (size_t)(input_offset + i));
  }
}

static SmtTerm cc_binary(IRInterpMachine *m, const IRInstruction *insn,
                         int code, const IRInterpValue *a,
                         const IRInterpValue *b, const IRInterpValue *out) {
  IRConcolic *c = m->cc;
  SmtTerm ta = cc_of(m, a), tb = cc_of(m, b);
  if (!ta && !tb) {
    return 0;
  }
  uint64_t mask = cc_mask(c, ta) | cc_mask(c, tb);
  SmtTerm x = ta ? ta : cc_const(c, (uint64_t)a->i);
  SmtTerm y = tb ? tb : cc_const(c, (uint64_t)b->i);
  SmtCtx *ctx = c->ctx;
  int u = insn->is_unsigned;
  SmtTerm r = 0, cmp = 0;
  switch (code) {
  case II_BIN_ADD: r = smt_mk2(ctx, SMT_K_BVADD, x, y); break;
  case II_BIN_SUB: r = smt_mk2(ctx, SMT_K_BVSUB, x, y); break;
  case II_BIN_MUL: r = smt_mk2(ctx, SMT_K_BVMUL, x, y); break;
  case II_BIN_AND: r = smt_mk2(ctx, SMT_K_BVAND, x, y); break;
  case II_BIN_OR: r = smt_mk2(ctx, SMT_K_BVOR, x, y); break;
  case II_BIN_XOR: r = smt_mk2(ctx, SMT_K_BVXOR, x, y); break;
  case II_BIN_SHL:
  case II_BIN_SHR: {
    SmtTerm amount = smt_mk2(ctx, SMT_K_BVAND, y, cc_const(c, 63));
    r = smt_mk2(ctx,
                code == II_BIN_SHL ? SMT_K_BVSHL
                : u                ? SMT_K_BVLSHR
                                   : SMT_K_BVASHR,
                x, amount);
    break;
  }
  case II_BIN_DIV:
  case II_BIN_REM:
    if (tb) {
      cc_step(m, cc_bool(c, smt_not(ctx, smt_eq(ctx, y, cc_const(c, 0))), mask), 1);
    }
    r = smt_mk2(ctx,
                code == II_BIN_DIV ? (u ? SMT_K_BVUDIV : SMT_K_BVSDIV)
                                   : (u ? SMT_K_BVUREM : SMT_K_BVSREM),
                x, y);
    break;
  case II_BIN_EQ: cmp = smt_eq(ctx, x, y); break;
  case II_BIN_NE: cmp = smt_not(ctx, smt_eq(ctx, x, y)); break;
  case II_BIN_LT: cmp = smt_mk2(ctx, u ? SMT_K_BVULT : SMT_K_BVSLT, x, y); break;
  case II_BIN_LE: cmp = smt_mk2(ctx, u ? SMT_K_BVULE : SMT_K_BVSLE, x, y); break;
  case II_BIN_GT: cmp = smt_mk2(ctx, u ? SMT_K_BVULT : SMT_K_BVSLT, y, x); break;
  case II_BIN_GE: cmp = smt_mk2(ctx, u ? SMT_K_BVULE : SMT_K_BVSLE, y, x); break;
  case II_BIN_LAND:
    cmp = smt_and(ctx, smt_not(ctx, smt_eq(ctx, x, cc_const(c, 0))),
                  smt_not(ctx, smt_eq(ctx, y, cc_const(c, 0))));
    break;
  case II_BIN_LOR:
    cmp = smt_or(ctx, smt_not(ctx, smt_eq(ctx, x, cc_const(c, 0))),
                 smt_not(ctx, smt_eq(ctx, y, cc_const(c, 0))));
    break;
  default:
    return 0;
  }
  if (cmp) {
    r = smt_ite(ctx, cmp, cc_const(c, 1), cc_const(c, 0));
  }
  return cc_note(c, r, (uint64_t)out->i, mask);
}

static SmtTerm cc_cast(IRInterpMachine *m, const IRInstruction *insn,
                       const IRInterpValue *in, const IRInterpValue *out) {
  IRConcolic *c = m->cc;
  SmtTerm t = cc_of(m, in);
  if (!t || out->is_float) {
    return 0;
  }
  uint64_t want = (uint64_t)out->i;
  const char *type = insn->text ? insn->text : "";
  int size = 0, is_unsigned = 0;
  if (ii_integer_cast_width(type, &size, &is_unsigned)) {
    if (size >= 8) {
      return (uint64_t)in->i == want ? t : 0;
    }
    if ((uint64_t)ii_narrow_int(in->i, size, is_unsigned) == want) {
      return cc_ext(c, t, size, is_unsigned, want);
    }
    return 0;
  }
  if ((uint64_t)in->i == want) {
    return t;
  }
  static const int sizes[3] = {1, 2, 4};
  for (int i = 0; i < 3; i++) {
    for (int s = 0; s < 2; s++) {
      if ((uint64_t)ii_narrow_int(in->i, sizes[i], s) == want) {
        return cc_ext(c, t, sizes[i], s, want);
      }
    }
  }
  if (strcmp(type, "bool") == 0 && want == (in->i != 0)) {
    return cc_note(c, smt_ite(c->ctx, cc_truth(c, t), cc_const(c, 1), cc_const(c, 0)),
                   want, cc_mask(c, t));
  }
  return 0;
}

static SmtTerm cc_unary(IRInterpMachine *m, const char *op,
                        const IRInterpValue *in, const IRInterpValue *out) {
  IRConcolic *c = m->cc;
  SmtTerm t = cc_of(m, in);
  if (!t || out->is_float) {
    return 0;
  }
  SmtTerm r = 0;
  if (strcmp(op, "-") == 0) {
    r = smt_mk1(c->ctx, SMT_K_BVNEG, t);
  } else if (strcmp(op, "~") == 0) {
    r = smt_mk1(c->ctx, SMT_K_BVNOT, t);
  } else if (strcmp(op, "!") == 0) {
    r = smt_ite(c->ctx, smt_eq(c->ctx, t, cc_const(c, 0)), cc_const(c, 1),
                cc_const(c, 0));
  } else if (strcmp(op, "+") == 0) {
    return t;
  }
  return cc_note(c, r, (uint64_t)out->i, cc_mask(c, t));
}

static void cc_branch_zero(IRInterpMachine *m, const IRInterpValue *cond,
                           int jumped) {
  SmtTerm t = cc_of(m, cond);
  if (t) {
    cc_step(m, cc_truth(m->cc, t), !jumped);
  }
}

static void cc_branch_eq(IRInterpMachine *m, const IRInterpValue *a,
                         const IRInterpValue *b, int equal) {
  if (a->is_float || b->is_float) {
    return;
  }
  SmtTerm ta = cc_of(m, a), tb = cc_of(m, b);
  if (!ta && !tb) {
    return;
  }
  IRConcolic *c = m->cc;
  SmtTerm eq = smt_eq(c->ctx, ta ? ta : cc_const(c, (uint64_t)a->i),
                      tb ? tb : cc_const(c, (uint64_t)b->i));
  cc_step(m, cc_bool(c, eq, cc_mask(c, ta) | cc_mask(c, tb)), equal);
}

static void cc_compare_step(IRInterpMachine *m, const char *op, int is_unsigned,
                            const IRInterpValue *a, const IRInterpValue *b,
                            int truth) {
  SmtTerm ta = cc_of(m, a), tb = cc_of(m, b);
  if (!ta && !tb) {
    return;
  }
  IRConcolic *c = m->cc;
  SmtCtx *ctx = c->ctx;
  SmtTerm x = ta ? ta : cc_const(c, (uint64_t)a->i);
  SmtTerm y = tb ? tb : cc_const(c, (uint64_t)b->i);
  SmtTerm r;
  if (strcmp(op, "<") == 0) {
    r = smt_mk2(ctx, is_unsigned ? SMT_K_BVULT : SMT_K_BVSLT, x, y);
  } else if (strcmp(op, "<=") == 0) {
    r = smt_mk2(ctx, is_unsigned ? SMT_K_BVULE : SMT_K_BVSLE, x, y);
  } else if (strcmp(op, ">") == 0) {
    r = smt_mk2(ctx, is_unsigned ? SMT_K_BVULT : SMT_K_BVSLT, y, x);
  } else if (strcmp(op, ">=") == 0) {
    r = smt_mk2(ctx, is_unsigned ? SMT_K_BVULE : SMT_K_BVSLE, y, x);
  } else if (strcmp(op, "==") == 0) {
    r = smt_eq(ctx, x, y);
  } else {
    r = smt_not(ctx, smt_eq(ctx, x, y));
  }
  cc_step(m, cc_bool(c, r, cc_mask(c, ta) | cc_mask(c, tb)), truth);
}

static unsigned *cc_tried_slot(IRConcolic *c, unsigned long long key) {
  if (c->tried_count * 2u >= c->tried_cap) {
    size_t cap = c->tried_cap ? c->tried_cap * 2u : 1024u;
    unsigned long long *keys =
        (unsigned long long *)calloc(cap, sizeof(unsigned long long));
    unsigned *counts = (unsigned *)calloc(cap, sizeof(unsigned));
    if (!keys || !counts) {
      free(keys);
      free(counts);
      return NULL;
    }
    for (size_t i = 0; i < c->tried_cap; i++) {
      if (c->tried[i]) {
        size_t at = (size_t)((c->tried[i] * 0x9E3779B97F4A7C15ull) >> 20) & (cap - 1u);
        while (keys[at]) {
          at = (at + 1u) & (cap - 1u);
        }
        keys[at] = c->tried[i];
        counts[at] = c->tried_counts[i];
      }
    }
    free(c->tried);
    free(c->tried_counts);
    c->tried = keys;
    c->tried_counts = counts;
    c->tried_cap = cap;
  }
  size_t at = (size_t)((key * 0x9E3779B97F4A7C15ull) >> 20) & (c->tried_cap - 1u);
  while (c->tried[at] && c->tried[at] != key) {
    at = (at + 1u) & (c->tried_cap - 1u);
  }
  if (!c->tried[at]) {
    c->tried[at] = key;
    c->tried_count++;
  }
  return &c->tried_counts[at];
}

static int cc_tried(IRConcolic *c, const void *site, unsigned kind,
                    unsigned limit) {
  unsigned long long key =
      (((unsigned long long)(uintptr_t)site << 4) ^ kind) | 1ull << 63;
  unsigned *count = cc_tried_slot(c, key);
  if (!count || *count >= limit) {
    return 1;
  }
  (*count)++;
  return 0;
}

static SmtTerm *cc_vars(SmtCtx *ctx, SmtTerm t, unsigned *count) {
  unsigned room = 64;
  for (;;) {
    SmtTerm *vars = (SmtTerm *)malloc(room * sizeof(SmtTerm));
    if (!vars) {
      *count = 0;
      return NULL;
    }
    unsigned n = smt_term_free_vars(ctx, t, vars, room);
    if (n <= room) {
      *count = n;
      return vars;
    }
    free(vars);
    room = n;
  }
}

static int cc_take_model(IRConcolic *c, SmtSolver *s, SmtTerm all,
                         SmtResult first, IRConcolicInput *out);

static uint64_t cc_bits(unsigned w) {
  return w >= 64u ? ~0ull : (1ull << w) - 1u;
}

static int64_t cc_signed(uint64_t v, unsigned w) {
  if (w >= 64u) {
    return (int64_t)v;
  }
  uint64_t sign = 1ull << (w - 1u);
  return (int64_t)((v ^ sign) - sign);
}

static int cc_eval_room(IRConcolic *c, SmtTerm t) {
  if ((size_t)t < c->eval_cap) {
    return 1;
  }
  size_t cap = c->eval_cap ? c->eval_cap : 4096u;
  while (cap <= (size_t)t) {
    cap *= 2u;
  }
  uint64_t *values = (uint64_t *)realloc(c->eval_values, cap * sizeof(uint64_t));
  if (!values) {
    return 0;
  }
  c->eval_values = values;
  uint32_t *stamps = (uint32_t *)realloc(c->eval_stamps, cap * sizeof(uint32_t));
  if (!stamps) {
    return 0;
  }
  c->eval_stamps = stamps;
  memset(c->eval_stamps + c->eval_cap, 0, (cap - c->eval_cap) * sizeof(uint32_t));
  c->eval_cap = cap;
  return 1;
}

static int cc_eval_node(IRConcolic *c, SmtTerm t, const SmtTerm *vars,
                        const uint64_t *given, unsigned count, uint64_t *out) {
  SmtCtx *ctx = c->ctx;
  SmtKind k = smt_term_kind(ctx, t);
  SmtSort sort = smt_term_sort(ctx, t);
  unsigned w = smt_sort_is_bool(ctx, sort) ? 1u : smt_sort_width(ctx, sort);
  if (w == 0 || w > 64u) {
    return 0;
  }
  unsigned n = smt_term_nargs(ctx, t);
  uint64_t a = 0, b = 0;
  unsigned wa = 0;
  if (n >= 1) {
    SmtTerm x = smt_term_arg(ctx, t, 0);
    a = c->eval_values[x];
    SmtSort sx = smt_term_sort(ctx, x);
    wa = smt_sort_is_bool(ctx, sx) ? 1u : smt_sort_width(ctx, sx);
  }
  if (n >= 2) {
    b = c->eval_values[smt_term_arg(ctx, t, 1)];
  }
  uint64_t m = cc_bits(w), r = 0;
  switch (k) {
  case SMT_K_TRUE: r = 1; break;
  case SMT_K_FALSE: r = 0; break;
  case SMT_K_CONST: {
    uint64_t words[4] = {0};
    if (!smt_term_const_words(ctx, t, words)) {
      return 0;
    }
    r = words[0] & m;
    break;
  }
  case SMT_K_VAR: {
    unsigned j = 0;
    while (j < count && vars[j] != t) {
      j++;
    }
    if (j < count) {
      r = given[j];
      break;
    }
    const char *name = smt_term_name(ctx, t);
    size_t at = 0;
    if (!name || name[0] != 'i' || name[1] != 'n' ||
        sscanf(name + 2, "%zu", &at) != 1 || at >= c->length) {
      return 0;
    }
    r = c->data[at];
    break;
  }
  case SMT_K_NOT: r = !a; break;
  case SMT_K_AND:
  case SMT_K_OR:
  case SMT_K_XOR: {
    r = k == SMT_K_AND ? 1u : 0u;
    for (unsigned i = 0; i < n; i++) {
      uint64_t v = c->eval_values[smt_term_arg(ctx, t, i)] != 0;
      r = k == SMT_K_AND ? (r && v) : k == SMT_K_OR ? (r || v) : (r ^ v);
    }
    break;
  }
  case SMT_K_ITE:
    r = a ? b : c->eval_values[smt_term_arg(ctx, t, 2)];
    break;
  case SMT_K_EQ: r = a == b; break;
  case SMT_K_BVNOT: r = ~a & m; break;
  case SMT_K_BVNEG: r = (0u - a) & m; break;
  case SMT_K_BVAND:
  case SMT_K_BVOR:
  case SMT_K_BVXOR:
  case SMT_K_BVADD:
  case SMT_K_BVMUL: {
    r = a;
    for (unsigned i = 1; i < n; i++) {
      uint64_t v = c->eval_values[smt_term_arg(ctx, t, i)];
      r = k == SMT_K_BVAND   ? r & v
          : k == SMT_K_BVOR  ? r | v
          : k == SMT_K_BVXOR ? r ^ v
          : k == SMT_K_BVADD ? r + v
                             : r * v;
    }
    r &= m;
    break;
  }
  case SMT_K_BVSUB: r = (a - b) & m; break;
  case SMT_K_BVUDIV: r = b ? a / b : m; break;
  case SMT_K_BVUREM: r = b ? a % b : a; break;
  case SMT_K_BVSDIV:
  case SMT_K_BVSREM: {
    int64_t sa = cc_signed(a, w), sb = cc_signed(b, w);
    if (!b) {
      r = k == SMT_K_BVSDIV ? (sa < 0 ? 1u : m) : a;
    } else if (sb == -1) {
      r = k == SMT_K_BVSDIV ? (0u - a) & m : 0u;
    } else {
      r = (uint64_t)(k == SMT_K_BVSDIV ? sa / sb : sa % sb) & m;
    }
    break;
  }
  case SMT_K_BVSHL: r = b >= w ? 0u : (a << b) & m; break;
  case SMT_K_BVLSHR: r = b >= w ? 0u : a >> b; break;
  case SMT_K_BVASHR:
    r = (uint64_t)(cc_signed(a, w) >> (b >= w ? w - 1u : b)) & m;
    break;
  case SMT_K_CONCAT: {
    r = 0;
    for (unsigned i = 0; i < n; i++) {
      SmtTerm x = smt_term_arg(ctx, t, i);
      unsigned wx = smt_sort_width(ctx, smt_term_sort(ctx, x));
      r = (wx >= 64u ? 0u : r << wx) | c->eval_values[x];
    }
    r &= m;
    break;
  }
  case SMT_K_EXTRACT: {
    unsigned hi = smt_term_param(ctx, t, 0), lo = smt_term_param(ctx, t, 1);
    r = (a >> lo) & cc_bits(hi - lo + 1u);
    break;
  }
  case SMT_K_ZEXT: r = a; break;
  case SMT_K_SEXT: r = (uint64_t)cc_signed(a, wa) & m; break;
  case SMT_K_BVULT: r = a < b; break;
  case SMT_K_BVULE: r = a <= b; break;
  case SMT_K_BVSLT: r = cc_signed(a, wa) < cc_signed(b, wa); break;
  case SMT_K_BVSLE: r = cc_signed(a, wa) <= cc_signed(b, wa); break;
  default:
    return 0;
  }
  *out = r;
  return 1;
}

static int cc_eval(IRConcolic *c, SmtTerm root, const SmtTerm *vars,
                   const uint64_t *given, unsigned count, uint64_t *out,
                   size_t *visited) {
  SmtCtx *ctx = c->ctx;
  if (++c->eval_now == 0) {
    memset(c->eval_stamps, 0, c->eval_cap * sizeof(uint32_t));
    c->eval_now = 1;
  }
  size_t top = 0, seen = 0;
  if (!cc_eval_room(c, root)) {
    return 0;
  }
  if (c->eval_stack_cap == 0) {
    c->eval_stack_cap = 1024u;
    c->eval_stack = (SmtTerm *)malloc(c->eval_stack_cap * sizeof(SmtTerm));
    if (!c->eval_stack) {
      c->eval_stack_cap = 0;
      return 0;
    }
  }
  c->eval_stack[top++] = root;
  while (top) {
    SmtTerm t = c->eval_stack[top - 1u];
    if (c->eval_stamps[t] == c->eval_now) {
      top--;
      continue;
    }
    unsigned n = smt_term_nargs(ctx, t);
    int ready = 1;
    for (unsigned i = 0; i < n; i++) {
      SmtTerm x = smt_term_arg(ctx, t, i);
      if (!cc_eval_room(c, x)) {
        return 0;
      }
      if (c->eval_stamps[x] != c->eval_now) {
        if (top == c->eval_stack_cap) {
          size_t cap = c->eval_stack_cap * 2u;
          SmtTerm *stack = (SmtTerm *)realloc(c->eval_stack, cap * sizeof(SmtTerm));
          if (!stack) {
            return 0;
          }
          c->eval_stack = stack;
          c->eval_stack_cap = cap;
        }
        c->eval_stack[top++] = x;
        ready = 0;
      }
    }
    if (!ready) {
      continue;
    }
    uint64_t v = 0;
    if (!cc_eval_node(c, t, vars, given, count, &v)) {
      return 0;
    }
    c->eval_values[t] = v;
    c->eval_stamps[t] = c->eval_now;
    if (seen == c->eval_order_cap) {
      size_t cap = c->eval_order_cap ? c->eval_order_cap * 2u : 1024u;
      SmtTerm *order = (SmtTerm *)realloc(c->eval_order, cap * sizeof(SmtTerm));
      if (!order) {
        return 0;
      }
      c->eval_order = order;
      c->eval_order_cap = cap;
    }
    c->eval_order[seen++] = t;
    top--;
  }
  c->eval_order_count = seen;
  *out = c->eval_values[root];
  if (visited) {
    *visited = seen;
  }
  return 1;
}

static size_t cc_mark_dependent(IRConcolic *c, SmtTerm root,
                                const SmtTerm *vars, unsigned count) {
  SmtCtx *ctx = c->ctx;
  uint32_t mark = ++c->eval_now;
  c->eval_dep_count = 0;
  for (size_t i = 0; i < c->eval_order_count; i++) {
    SmtTerm t = c->eval_order[i];
    int dep = 0;
    for (unsigned j = 0; j < count && !dep; j++) {
      dep = vars[j] == t;
    }
    unsigned n = smt_term_nargs(ctx, t);
    for (unsigned a = 0; a < n && !dep; a++) {
      dep = c->eval_stamps[smt_term_arg(ctx, t, a)] == mark;
    }
    if (dep) {
      c->eval_stamps[t] = mark;
      c->eval_order[c->eval_dep_count++] = t;
    }
  }
  c->eval_root = root;
  return c->eval_dep_count;
}

static int cc_compile(IRConcolic *c, const SmtTerm *vars, unsigned count) {
  SmtCtx *ctx = c->ctx;
  if (c->eval_dep_count > c->ops_cap) {
    IICcOp *ops = (IICcOp *)realloc(c->ops, c->eval_dep_count * sizeof(IICcOp));
    if (!ops) {
      return 0;
    }
    c->ops = ops;
    c->ops_cap = c->eval_dep_count;
  }
  for (size_t i = 0; i < c->eval_dep_count; i++) {
    SmtTerm t = c->eval_order[i];
    IICcOp *op = &c->ops[i];
    memset(op, 0, sizeof(*op));
    op->t = t;
    op->kind = (unsigned char)smt_term_kind(ctx, t);
    SmtSort sort = smt_term_sort(ctx, t);
    op->w = (unsigned char)(smt_sort_is_bool(ctx, sort) ? 1u : smt_sort_width(ctx, sort));
    op->var = -1;
    for (unsigned j = 0; j < count; j++) {
      if (vars[j] == t) {
        op->var = (signed char)j;
      }
    }
    unsigned n = smt_term_nargs(ctx, t);
    op->n = (unsigned char)n;
    if (n > 3u) {
      op->generic = 1;
      continue;
    }
    for (unsigned a = 0; a < n; a++) {
      op->a[a] = smt_term_arg(ctx, t, a);
    }
    if (n >= 1) {
      SmtSort sa = smt_term_sort(ctx, op->a[0]);
      op->wa = (unsigned char)(smt_sort_is_bool(ctx, sa) ? 1u : smt_sort_width(ctx, sa));
    }
    if (n >= 2) {
      op->wb = (unsigned char)smt_sort_width(ctx, smt_term_sort(ctx, op->a[1]));
    }
    if (op->kind == SMT_K_EXTRACT) {
      op->hi = (unsigned char)smt_term_param(ctx, t, 0);
      op->lo = (unsigned char)smt_term_param(ctx, t, 1);
    }
  }
  return 1;
}

static int cc_op_eval(IRConcolic *c, const IICcOp *op, const SmtTerm *vars,
                      const uint64_t *given, unsigned count, uint64_t *out) {
  if (op->var >= 0) {
    *out = given[op->var];
    return 1;
  }
  if (op->generic) {
    return cc_eval_node(c, op->t, vars, given, count, out);
  }
  const uint64_t *v = c->eval_values;
  uint64_t a = op->n >= 1 ? v[op->a[0]] : 0, b = op->n >= 2 ? v[op->a[1]] : 0;
  unsigned w = op->w;
  uint64_t m = cc_bits(w), r;
  switch (op->kind) {
  case SMT_K_NOT: r = !a; break;
  case SMT_K_AND: r = a && b && (op->n < 3 || v[op->a[2]]); break;
  case SMT_K_OR: r = a || b || (op->n == 3 && v[op->a[2]]); break;
  case SMT_K_ITE: r = a ? b : v[op->a[2]]; break;
  case SMT_K_EQ: r = a == b; break;
  case SMT_K_BVNOT: r = ~a & m; break;
  case SMT_K_BVNEG: r = (0u - a) & m; break;
  case SMT_K_BVAND: r = a & b; break;
  case SMT_K_BVOR: r = a | b; break;
  case SMT_K_BVXOR: r = a ^ b; break;
  case SMT_K_BVADD: r = (a + b) & m; break;
  case SMT_K_BVSUB: r = (a - b) & m; break;
  case SMT_K_BVMUL: r = (a * b) & m; break;
  case SMT_K_BVSHL: r = b >= w ? 0u : (a << b) & m; break;
  case SMT_K_BVLSHR: r = b >= w ? 0u : a >> b; break;
  case SMT_K_CONCAT: r = ((op->wb >= 64u ? 0u : a << op->wb) | b) & m; break;
  case SMT_K_EXTRACT: r = (a >> op->lo) & cc_bits((unsigned)op->hi - op->lo + 1u); break;
  case SMT_K_ZEXT: r = a; break;
  case SMT_K_SEXT: r = (uint64_t)cc_signed(a, op->wa) & m; break;
  case SMT_K_BVULT: r = a < b; break;
  case SMT_K_BVULE: r = a <= b; break;
  case SMT_K_BVSLT: r = cc_signed(a, op->wa) < cc_signed(b, op->wa); break;
  case SMT_K_BVSLE: r = cc_signed(a, op->wa) <= cc_signed(b, op->wa); break;
  default:
    return cc_eval_node(c, op->t, vars, given, count, out);
  }
  *out = r;
  return 1;
}

static int cc_eval_again(IRConcolic *c, const SmtTerm *vars,
                         const uint64_t *given, unsigned count,
                         uint64_t *out) {
  for (size_t i = 0; i < c->eval_dep_count; i++) {
    const IICcOp *op = &c->ops[i];
    uint64_t v = 0;
    if (!cc_op_eval(c, op, vars, given, count, &v)) {
      return 0;
    }
    c->eval_values[op->t] = v;
  }
  *out = c->eval_values[c->eval_root];
  return 1;
}

static int cc_enumerated(IRConcolic *c, const size_t *index,
                         const uint64_t *values, unsigned moves,
                         IRConcolicInput *out) {
  out->data = (unsigned char *)malloc(c->length ? c->length : 1u);
  if (!out->data) {
    return 0;
  }
  memcpy(out->data, c->data, c->length);
  out->length = c->length;
  out->bug = 0;
  for (unsigned j = 0; j < moves; j++) {
    out->data[index[j]] = (unsigned char)values[j];
  }
  return 1;
}

static int cc_enumerate(IRConcolic *c, SmtTerm all, const SmtTerm *moving,
                        unsigned moves, IRConcolicInput *out) {
  size_t index[2] = {0, 0};
  for (unsigned j = 0; j < moves; j++) {
    const char *name = smt_term_name(c->ctx, moving[j]);
    if (!name || name[0] != 'i' || name[1] != 'n' ||
        sscanf(name + 2, "%zu", &index[j]) != 1 || index[j] >= c->length) {
      return -1;
    }
  }
  uint64_t given[2] = {c->data[index[0]], moves > 1 ? c->data[index[1]] : 0};
  uint64_t value = 0;
  size_t visited = 0;
  if (!cc_eval(c, all, moving, given, moves, &value, &visited)) {
    return -1;
  }
  size_t moving_nodes = cc_mark_dependent(c, all, moving, moves);
  if (moving_nodes <= CC_HINT_NODES && !cc_compile(c, moving, moves)) {
    return -1;
  }
  if ((moves == 2 && moving_nodes > CC_ENUMERATE_NODES) ||
      moving_nodes > CC_HINT_NODES) {
    return -1;
  }
  uint64_t try_values[2] = {0, 0};
  if (moves == 1) {
    unsigned char hint[256];
    unsigned hints = 0;
    unsigned char seen[256];
    memset(seen, 0, sizeof(seen));
    seen[given[0] & 255u] = 1;
    for (size_t i = 0; i < c->eval_dep_count && hints < 12u; i++) {
      SmtTerm t = c->eval_order[i];
      unsigned n = smt_term_nargs(c->ctx, t);
      for (unsigned a = 0; a < n; a++) {
        SmtTerm x = smt_term_arg(c->ctx, t, a);
        uint64_t words[4] = {0};
        if (!smt_term_is_const(c->ctx, x) || !smt_term_const_words(c->ctx, x, words)) {
          continue;
        }
        for (int d = -1; d <= 1; d++) {
          unsigned char v = (unsigned char)(words[0] + (uint64_t)(int64_t)d);
          if (!seen[v]) {
            seen[v] = 1;
            hint[hints++] = v;
          }
        }
      }
    }
    for (unsigned h = 0; h < hints; h++) {
      try_values[0] = hint[h];
      if (!cc_eval_again(c, moving, try_values, moves, &value)) {
        return -1;
      }
      if (value) {
        return cc_enumerated(c, index, try_values, moves, out);
      }
    }
    if (moving_nodes > CC_SWEEP_NODES) {
      return -1;
    }
  }
  unsigned total = moves == 1 ? 256u : 65536u;
  for (unsigned step = 1; step < total; step++) {
    unsigned code = (unsigned)(given[0] | (given[1] << 8)) + step;
    try_values[0] = code & 255u;
    try_values[1] = (code >> 8) & 255u;
    if (!cc_eval_again(c, moving, try_values, moves, &value)) {
      return -1;
    }
    if (value) {
      return cc_enumerated(c, index, try_values, moves, out);
    }
  }
  return 0;
}

static int cc_enumerate_cached(IRConcolic *c, SmtTerm quick,
                               const SmtTerm *near, unsigned near_count,
                               const size_t *at, IRConcolicInput *out) {
  unsigned var_count = 0;
  SmtTerm *vars = cc_vars(c->ctx, quick, &var_count);
  if (!vars) {
    return cc_enumerate(c, quick, near, near_count, out);
  }
  unsigned long long key = (unsigned long long)quick * 0x9E3779B97F4A7C15ull;
  for (unsigned i = 0; i < var_count; i++) {
    int moving = 0;
    for (unsigned j = 0; j < near_count; j++) {
      moving |= vars[i] == near[j];
    }
    if (moving) {
      continue;
    }
    const char *name = smt_term_name(c->ctx, vars[i]);
    size_t index = 0;
    if (!name || name[0] != 'i' || name[1] != 'n' ||
        sscanf(name + 2, "%zu", &index) != 1 || index >= c->length) {
      free(vars);
      return cc_enumerate(c, quick, near, near_count, out);
    }
    key = (key ^ (index * 0x100000001B3ull + c->data[index])) *
          0xBF58476D1CE4E5B9ull;
    key ^= key >> 31;
  }
  free(vars);
  unsigned *slot = cc_tried_slot(c, (key & ~15ull) | 13u | 1ull << 63);
  if (slot && *slot) {
    if (*slot < 3u) {
      return *slot == 1u ? 0 : -1;
    }
    for (unsigned j = 0; j < near_count; j++) {
      if (at[j] >= c->length) {
        return -1;
      }
    }
    uint64_t values[2] = {(*slot - 3u) & 255u, ((*slot - 3u) >> 8) & 255u};
    return cc_enumerated(c, at, values, near_count, out);
  }
  int r = cc_enumerate(c, quick, near, near_count, out);
  if (slot) {
    *slot = r == 0 ? 1u
            : r < 0 ? 2u
                    : 3u + (out->data[at[0]] |
                            (near_count > 1u ? (unsigned)out->data[at[1]] << 8
                                             : 0u));
  }
  return r;
}

static int cc_step_order(const void *a, const void *b) {
  const IICcStep *const *x = (const IICcStep *const *)a;
  const IICcStep *const *y = (const IICcStep *const *)b;
  uintptr_t p = (uintptr_t)(*x)->at, q = (uintptr_t)(*y)->at;
  return p < q ? -1 : p > q;
}

static void cc_mark_loops(IRConcolic *c, size_t prefix, unsigned char *take) {
  const IICcStep **order =
      (const IICcStep **)malloc((prefix ? prefix : 1u) * sizeof(*order));
  if (!order) {
    return;
  }
  for (size_t i = 0; i < prefix; i++) {
    order[i] = &c->path[i];
  }
  qsort(order, prefix, sizeof(*order), cc_step_order);
  for (size_t i = 0; i < prefix;) {
    size_t j = i + 1u;
    while (j < prefix && order[j]->at == order[i]->at) {
      j++;
    }
    size_t last = 0;
    for (size_t k = i; k < j; k++) {
      size_t at = (size_t)(order[k] - c->path);
      last = at > last ? at : last;
    }
    for (size_t k = i; j - i > 1u && k < j; k++) {
      size_t at = (size_t)(order[k] - c->path);
      take[at] = at == last ? 0 : 2;
    }
    i = j;
  }
  free(order);
}

static int cc_solve_one(IRConcolic *c, SmtTerm goal, uint64_t mask,
                        uint64_t conflicts, size_t prefix, const void *site,
                        unsigned kind, unsigned limit, int relax,
                        IRConcolicInput *out) {
  SmtCtx *ctx = c->ctx;
  int pinned_unsat = 0;
  unsigned near_count = 0;
  SmtTerm *near = cc_vars(ctx, goal, &near_count);
  if (!relax && near && near_count >= 1u && near_count <= 2u) {
    uint64_t bits = 0;
    int inputs = 1;
    size_t at[2] = {0, 0};
    for (unsigned j = 0; j < near_count && inputs; j++) {
      const char *name = smt_term_name(ctx, near[j]);
      inputs = name && name[0] == 'i' && name[1] == 'n' &&
               sscanf(name + 2, "%zu", &at[j]) == 1;
      bits |= 1ull << (at[j] % 63u);
    }
    SmtTerm quick = goal;
    for (size_t i = 0; inputs && i < prefix; i++) {
      uint32_t lo = 0, hi = 0;
      if (!(c->path[i].mask & bits)) {
        continue;
      }
      if (!cc_span(c, c->path[i].cond, &lo, &hi)) {
        inputs = 0;
        break;
      }
      int touches = 0;
      for (unsigned j = 0; j < near_count; j++) {
        touches |= lo <= at[j] && at[j] <= hi;
      }
      if (touches) {
        quick = smt_and(ctx, quick, c->path[i].cond);
      }
    }
    if (inputs) {
      if (smt_term_kind(ctx, quick) == SMT_K_FALSE ||
          cc_tried(c, site, kind + 16u, limit)) {
        free(near);
        return 0;
      }
      int r = cc_enumerate_cached(c, quick, near, near_count, at, out);
      if (r == 1 || (r == 0 && kind != 1)) {
        free(near);
        return r;
      }
      pinned_unsat = r == 0;
    }
  }
  free(near);
  unsigned char *take = (unsigned char *)calloc(prefix ? prefix : 1u, 1);
  if (!take) {
    return 0;
  }
  if (relax) {
    cc_mark_loops(c, prefix, take);
  }
  uint64_t want = mask;
  int grew = 1;
  while (grew) {
    grew = 0;
    for (size_t i = 0; i < prefix; i++) {
      if (!take[i] && (c->path[i].mask & want)) {
        take[i] = 1;
        want |= c->path[i].mask;
        grew = 1;
      }
    }
  }
  SmtTerm all = goal;
  for (size_t i = 0; i < prefix; i++) {
    if (take[i] == 1) {
      all = smt_and(ctx, all, c->path[i].cond);
    }
  }
  free(take);
  if (kind == 1 && ((mask >> 63) ? c->sat_length_queries : c->sat_queries) >=
                       CC_SAT_QUERIES) {
    return 0;
  }
  if (kind != 1) {
    if (c->sat_flips >= CC_SAT_FLIPS) {
      return 0;
    }
    limit = limit < CC_SAT_SITE ? limit : CC_SAT_SITE;
  }
  if (smt_term_kind(ctx, all) == SMT_K_FALSE ||
      cc_tried(c, (const void *)(uintptr_t)all, 7, 1) ||
      cc_tried(c, site, kind, limit) ||
      smt_circuit_size(ctx, all) >
          (kind == 1 ? CC_CIRCUIT_LIMIT : CC_FLIP_CIRCUIT_LIMIT)) {
    return 0;
  }
  SmtTerm pinned = all;
  unsigned moves = 0;
  SmtTerm *moving = cc_vars(ctx, goal, &moves);
  if (moving) {
    for (size_t k = 0; k < c->length && k < c->input_cap; k++) {
      SmtTerm in = c->inputs[k];
      int free_here = 0;
      for (unsigned j = 0; in && j < moves; j++) {
        free_here |= moving[j] == in;
      }
      if (in && !free_here && (want & (1ull << (k % 63u)))) {
        pinned = smt_and(ctx, pinned,
                         smt_eq(ctx, in, smt_bv_u64(ctx, 8, c->data[k])));
      }
    }
  }
  free(moving);
  if (pinned_unsat) {
    if (pinned == all) {
      return 0;
    }
    pinned = all;
  }
  if (c->session && ++c->session_uses > CC_SESSION_USES) {
    smt_session_free(c->session);
    c->session = NULL;
  }
  if (!c->session) {
    c->session_uses = 0;
    c->session = smt_session_new(ctx, conflicts);
    if (!c->session) {
      return 0;
    }
  }
  SmtSolver *s = smt_session_solver(c->session);
  smt_solver_set_conflict_limit(s, conflicts);
  c->sat_flips += kind != 1;
  c->sat_queries += kind == 1 && !(mask >> 63);
  c->sat_length_queries += kind == 1 && (mask >> 63);
  if (kind == 1) {
    unsigned *level = cc_tried_slot(c, (((unsigned long long)(uintptr_t)site << 4) ^ 9u) | 1ull << 63);
    unsigned step = level ? *level : 0;
    int on_length = (mask >> 63) != 0;
    uint64_t *spent = on_length ? &c->length_conflicts : &c->query_conflicts;
    uint64_t budget = on_length ? CC_LENGTH_BUDGET : CC_QUERY_BUDGET;
    conflicts = on_length ? CC_CONFLICTS : CC_QUERY_FIRST << (step < 3 ? step : 3);
    if (*spent + conflicts > budget) {
      conflicts = *spent < budget ? budget - *spent : 0;
    }
    if (conflicts < CC_CONFLICTS) {
      return 0;
    }
    *spent += conflicts;
    SmtSolver *fresh = smt_solver_new(ctx);
    if (!fresh) {
      return 0;
    }
    smt_solver_set_conflict_limit(fresh, conflicts);
    smt_solver_assert(fresh, pinned);
    SmtResult r = smt_solver_check(fresh);
    if (r == SMT_UNKNOWN && level && step < 3) {
      (*level)++;
    }
    if (r == SMT_UNSAT && pinned != all) {
      smt_solver_free(fresh);
      fresh = smt_solver_new(ctx);
      if (!fresh) {
        return 0;
      }
      smt_solver_set_conflict_limit(fresh, conflicts);
      smt_solver_assert(fresh, all);
      r = smt_solver_check(fresh);
    }
    int made = cc_take_model(c, fresh, all, r, out);
    smt_solver_free(fresh);
    return made;
  }
  SmtResult first = smt_session_prove(c->session, smt_not(ctx, pinned));
  if (first == SMT_UNSAT && pinned != all) {
    first = smt_session_prove(c->session, smt_not(ctx, all));
  }
  if (first == SMT_UNKNOWN) {
    unsigned *count = cc_tried_slot(
        c, (((unsigned long long)(uintptr_t)site << 4) ^ kind) | 1ull << 63);
    if (count && *count < limit) {
      *count = limit;
    }
  }
  return cc_take_model(c, s, all, first, out);
}

static int cc_take_model(IRConcolic *c, SmtSolver *s, SmtTerm all,
                         SmtResult first, IRConcolicInput *out) {
  SmtCtx *ctx = c->ctx;
  int made = 0;
  if (first == SMT_SAT) {
    unsigned used = 0;
    SmtTerm *vars = cc_vars(ctx, all, &used);
    size_t length = c->length;
    for (unsigned j = 0; vars && j < used; j++) {
      uint64_t words[4] = {0};
      if (vars[j] == c->length_var && smt_solver_value(s, vars[j], words) &&
          words[0] <= CC_MAX_LENGTH) {
        length = (size_t)words[0];
      }
    }
    out->data = (unsigned char *)malloc(length ? length : 1u);
    if (out->data) {
      for (size_t k = 0; k < length; k++) {
        out->data[k] = k < c->length ? c->data[k]
                       : c->length   ? c->data[k % c->length]
                                     : 'a';
      }
      out->length = length;
      out->bug = 0;
      for (unsigned j = 0; vars && j < used; j++) {
        const char *name = smt_term_name(ctx, vars[j]);
        size_t k = 0;
        uint64_t words[4] = {0};
        if (name && name[0] == 'i' && name[1] == 'n' &&
            sscanf(name + 2, "%zu", &k) == 1 && k < c->length &&
            k < length && k < c->input_cap && c->inputs[k] == vars[j] &&
            smt_solver_value(s, vars[j], words)) {
          out->data[k] = (unsigned char)words[0];
        }
      }
      made = length != c->length ||
             memcmp(out->data, c->data, c->length) != 0;
      if (!made) {
        free(out->data);
        out->data = NULL;
      }
    }
    free(vars);
  }
  return made;
}

typedef struct {
  unsigned tries;
  size_t index;
} IICcRank;

static int cc_rank_order(const void *a, const void *b) {
  const IICcRank *x = (const IICcRank *)a, *y = (const IICcRank *)b;
  if (x->tries != y->tries) {
    return x->tries < y->tries ? -1 : 1;
  }
  return x->index > y->index ? -1 : x->index < y->index ? 1 : 0;
}

size_t ir_concolic_solve(IRConcolic *c, IRConcolicInput *out, size_t cap,
                         double deadline_ms) {
  size_t made = 0;
  if (!c) {
    return 0;
  }
  for (size_t pass = 0; pass < 2u * c->query_count && made < cap; pass++) {
    if (mettle_now_ms() > deadline_ms) {
      return made;
    }
    size_t i = c->query_count - 1u - pass % c->query_count;
    const IICcQuery *q = &c->queries[i];
    if ((pass < c->query_count) == ((q->mask >> 63) != 0) ||
        cc_tried(c, (const void *)(uintptr_t)q->bad, 5, 2)) {
      continue;
    }
    if (cc_solve_one(c, q->bad, q->mask, CC_QUERY_CONFLICTS, q->path, q->at, 1,
                     24, 0, &out[made]) ||
        cc_solve_one(c, q->bad, q->mask, CC_QUERY_CONFLICTS, q->path, q->at, 1,
                     24, 1, &out[made])) {
      out[made++].bug = 1;
    }
  }
  struct {
    const void *site;
    unsigned direction;
    unsigned count;
  } local[256];
  size_t local_count = 0;
  IICcRank *rank = NULL;
  if (c->flip_limit && c->path_count) {
    rank = (IICcRank *)malloc(c->path_count * sizeof(IICcRank));
    for (size_t i = 0; rank && i < c->path_count; i++) {
      const IICcStep *s = &c->path[i];
      unsigned direction = smt_term_kind(c->ctx, s->cond) == SMT_K_NOT;
      unsigned *tries = cc_tried_slot(
          c, (((unsigned long long)(uintptr_t)s->at << 4) ^ (2u + direction)) |
                 1ull << 63);
      rank[i].tries = tries ? *tries : 0;
      rank[i].index = i;
    }
    if (rank) {
      qsort(rank, c->path_count, sizeof(IICcRank), cc_rank_order);
    }
  }
  for (size_t n = 0; n < c->path_count && made < cap; n++) {
    if (mettle_now_ms() > deadline_ms) {
      free(rank);
      return made;
    }
    size_t i = rank ? rank[n].index
                    : c->flip_limit ? c->path_count - 1u - n : n;
    const IICcStep *s = &c->path[i];
    if (s->mask == 1ull << 63) {
      continue;
    }
    unsigned direction = smt_term_kind(c->ctx, s->cond) == SMT_K_NOT;
    if (c->flip_limit) {
      size_t at = 0;
      while (at < local_count &&
             (local[at].site != s->at || local[at].direction != direction)) {
        at++;
      }
      if (at == local_count) {
        if (local_count == 256) {
          continue;
        }
        local[local_count].site = s->at;
        local[local_count].direction = direction;
        local[local_count].count = 0;
        local_count++;
      }
      if (local[at].count++ >= 8u) {
        continue;
      }
    }
    if (cc_solve_one(c, smt_not(c->ctx, s->cond), s->mask, CC_CONFLICTS, i,
                     s->at, 2u + direction,
                     c->flip_limit ? c->flip_limit : 4, 0, &out[made])) {
      made++;
    }
  }
  free(rank);
  return made;
}

void ir_concolic_set_flip_limit(IRConcolic *c, unsigned limit) {
  if (c) {
    c->flip_limit = limit;
  }
}

void ir_interp_set_concolic(IRInterpMachine *machine, IRConcolic *c) {
  machine->cc = c;
  if (!c) {
    return;
  }
  c->stamp++;
  if (!c->stamp) {
    memset(c->stamps, 0, c->term_cap * sizeof(uint32_t));
    c->stamp = 1;
  }
  c->data = machine->input;
  c->length = machine->input ? (size_t)machine->input_length : 0u;
  c->path_count = 0;
  c->query_count = 0;
  c->truncated = 0;
  memset(c->sites, 0, sizeof(c->sites));
}
