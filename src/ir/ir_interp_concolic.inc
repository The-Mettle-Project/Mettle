#include "../proof/smt.h"

#define CC_PATH_CAP 4096u
#define CC_QUERY_CAP 1024u
#define CC_SHADOW_LIMIT (1LL << 20)
#define CC_CONFLICTS 5000u
#define CC_FLIP_CIRCUIT_LIMIT 400000u
#define CC_SESSION_USES 128u
#define CC_QUERY_CONFLICTS 400000u
#define CC_QUERY_FIRST 50000u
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

struct IRConcolic {
  SmtCtx *ctx;
  SmtSort bv8;
  SmtSort bv64;
  SmtTerm *inputs;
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
  unsigned session_uses;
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
  return cc_note(c, c->inputs[k], c->data[k], 1ull << (k & 63u));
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

static void cc_query(IRInterpMachine *m, SmtTerm bad, uint64_t mask) {
  IRConcolic *c = m->cc;
  if (!bad || c->truncated || smt_term_kind(c->ctx, bad) == SMT_K_FALSE) {
    return;
  }
  unsigned seen = cc_site_count(c, m->current_insn);
  if (seen > 64u || (seen & (seen - 1u)) != 0) {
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
           cc_mask(c, addr) | cc_mask(c, length) | cc_mask(c, buf->cc_size));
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

static int cc_solve_one(IRConcolic *c, SmtTerm goal, uint64_t mask,
                        uint64_t conflicts, size_t prefix, const void *site,
                        unsigned kind, unsigned limit, IRConcolicInput *out) {
  SmtCtx *ctx = c->ctx;
  unsigned char *take = (unsigned char *)calloc(prefix ? prefix : 1u, 1);
  if (!take) {
    return 0;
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
    if (take[i]) {
      all = smt_and(ctx, all, c->path[i].cond);
    }
  }
  free(take);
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
      if (in && !free_here && (want & (1ull << (k & 63u)))) {
        pinned = smt_and(ctx, pinned,
                         smt_eq(ctx, in, smt_bv_u64(ctx, 8, c->data[k])));
      }
    }
    free(moving);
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
  if (kind == 1) {
    unsigned *level = cc_tried_slot(c, (((unsigned long long)(uintptr_t)site << 4) ^ 9u) | 1ull << 63);
    unsigned step = level ? *level : 0;
    conflicts = CC_QUERY_FIRST << (step < 3 ? step : 3);
    smt_solver_set_conflict_limit(s, conflicts);
    SmtResult r = smt_session_prove(c->session, smt_not(ctx, pinned));
    if (r == SMT_UNKNOWN && level && step < 3) {
      (*level)++;
    }
    if (r == SMT_UNSAT && pinned != all) {
      r = smt_session_prove(c->session, smt_not(ctx, all));
    }
    return cc_take_model(c, s, all, r, out);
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
    out->data = (unsigned char *)malloc(c->length ? c->length : 1u);
    if (out->data) {
      memcpy(out->data, c->data, c->length);
      out->length = c->length;
      unsigned used = 0;
      SmtTerm *vars = cc_vars(ctx, all, &used);
      for (unsigned j = 0; vars && j < used; j++) {
        const char *name = smt_term_name(ctx, vars[j]);
        size_t k = 0;
        uint64_t words[4] = {0};
        if (name && name[0] == 'i' && name[1] == 'n' &&
            sscanf(name + 2, "%zu", &k) == 1 && k < c->length &&
            k < c->input_cap && c->inputs[k] == vars[j] &&
            smt_solver_value(s, vars[j], words)) {
          out->data[k] = (unsigned char)words[0];
        }
      }
      free(vars);
      made = memcmp(out->data, c->data, c->length) != 0;
      if (!made) {
        free(out->data);
        out->data = NULL;
      }
    }
  }
  return made;
}

size_t ir_concolic_solve(IRConcolic *c, IRConcolicInput *out, size_t cap,
                         double deadline_ms) {
  size_t made = 0;
  if (!c) {
    return 0;
  }
  for (size_t i = 0; i < c->query_count && made < cap; i++) {
    if (mettle_now_ms() > deadline_ms) {
      return made;
    }
    const IICcQuery *q = &c->queries[i];
    if (cc_solve_one(c, q->bad, q->mask, CC_QUERY_CONFLICTS, q->path, q->at, 1,
                     24, &out[made])) {
      made++;
    }
  }
  struct {
    const void *site;
    unsigned direction;
    unsigned count;
  } local[256];
  size_t local_count = 0;
  for (size_t n = 0; n < c->path_count && made < cap; n++) {
    if (mettle_now_ms() > deadline_ms) {
      return made;
    }
    size_t i = c->flip_limit ? c->path_count - 1u - n : n;
    const IICcStep *s = &c->path[i];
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
      if (local[at].count++ >= c->flip_limit / 64u) {
        continue;
      }
    }
    if (cc_solve_one(c, smt_not(c->ctx, s->cond), s->mask, CC_CONFLICTS, i,
                     s->at, 2u + direction,
                     c->flip_limit ? c->flip_limit : 4, &out[made])) {
      made++;
    }
  }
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
