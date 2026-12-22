#include "ir_smt.h"
#include "../common.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define IRS_MAX_INLINE_DEPTH 4u

typedef struct {
  const char *name;
  uint32_t hash;
  int size;
  int is_unsigned;
  int declared;
  int param;
  int addressed;
  int slot;
  SmtTerm addr;
  uint64_t region_size;
  size_t origin;
  int escaped;
  int aggregate;
  int temp;
  int mentioned;
  int fp;
} IrsVar;

typedef struct {
  size_t target;
  SmtTerm reach;
  SmtTerm *env;
} IrsEdge;

typedef struct IrsEnc {
  IRSmtFrame *frame;
  SmtCtx *ctx;
  const IRFunction *fn;
  const IRInstruction *insns;
  size_t count;
  IrsVar *vars;
  size_t nvars;
  size_t var_cap;
  uint32_t *buckets;
  size_t bucket_cap;
  SmtTerm *env;
  SmtTerm *params;
  SmtTerm reach;
  IrsEdge *edges;
  size_t nedges;
  size_t edge_cap;
  SmtTerm result;
  SmtTerm trap;
  SmtTerm returned;
  const char *prefix;
  size_t *loop_end;
  const char **block_label;
  size_t *inv_marker;
  size_t *inv_start;
  unsigned global_epoch;
  size_t mem_id;
  unsigned side;
  SmtTerm mem_in;
  SmtTerm mem_out;
  size_t ev_id;
  SmtTerm ev_in;
  SmtTerm ev_out;
  int failed;
  char why[192];
  const struct IrsEnc *parent;
} IrsEnc;

static SmtTerm irs_eval_invariant(IrsEnc *e, size_t header);
static void irs_trap(IrsEnc *e, SmtTerm cond);
static void irs_note_access(IrsEnc *e, SmtTerm addr, int size);
static int irs_is_foreign(const IRSmtFrame *f, SmtTerm t);
static SmtTerm irs_shared_global(IrsEnc *e, const char *kind, const char *name,
                                 SmtSort sort);
static SmtTerm irs_event_obligations(IRSmtFrame *f);
static size_t irs_lockstep_find(IrsEnc *e, const char *label);
static void irs_apply_phis(IrsEnc *e, size_t target, const char *from,
                           SmtTerm *env);
static void irs_lockstep_visit(IrsEnc *e, size_t loop, int back, SmtTerm reach);
static void irs_record_site(IrsEnc *e, SmtTerm reach, SmtTerm cond,
                            const SourceLocation *at, int kind);

static const char *const irs_abstract_first =
    "float operations are tried as uninterpreted functions first";

static uint64_t g_irs_conflict_limit = 10000;
static uint64_t g_irs_propagation_cap = 0;
static int g_irs_proof_cache = 0;

static int g_irs_pair_renamed;

void ir_smt_set_effort(uint64_t conflict_limit, uint64_t propagation_cap,
                       int use_proof_cache, int pair_renamed) {
  g_irs_conflict_limit = conflict_limit;
  g_irs_propagation_cap = propagation_cap;
  g_irs_proof_cache = use_proof_cache;
  g_irs_pair_renamed = pair_renamed;
}

static uint32_t irs_hash(const char *s) {
  uint32_t h = 2166136261u;
  while (*s) {
    h = (h ^ (uint8_t)*s++) * 16777619u;
  }
  return h;
}

static void irs_fail(IrsEnc *e, const char *what, const char *detail) {
  if (e->failed) {
    return;
  }
  e->failed = 1;
  snprintf(e->why, sizeof(e->why), "%s%s%s", what, detail ? " " : "",
           detail ? detail : "");
}

static SmtSort irs_word(SmtCtx *ctx) { return smt_bv_sort(ctx, 64); }

static int irs_parse_scalar(const char *type, int *size, int *is_unsigned) {
  static const struct {
    const char *name;
    int size;
    int is_unsigned;
  } scalars[] = {{"int8", 1, 0},   {"int16", 2, 0},  {"int32", 4, 0},
                 {"int64", 8, 0},  {"uint8", 1, 1},  {"uint16", 2, 1},
                 {"uint32", 4, 1}, {"uint64", 8, 1}, {"bool", 1, 1}};
  if (!type) {
    return 0;
  }
  size_t len = strlen(type);
  if ((len > 0 && type[len - 1] == '*') || strcmp(type, "cstring") == 0 ||
      strcmp(type, "rawptr") == 0 || strncmp(type, "fn(", 3) == 0) {
    *size = 8;
    *is_unsigned = 1;
    return 1;
  }
  for (size_t i = 0; i < sizeof(scalars) / sizeof(scalars[0]); i++) {
    if (strcmp(type, scalars[i].name) == 0) {
      *size = scalars[i].size;
      *is_unsigned = scalars[i].is_unsigned;
      return 1;
    }
  }
  const char *alias = ir_scalar_alias(type);
  return alias && strcmp(alias, type) != 0 &&
         irs_parse_scalar(alias, size, is_unsigned);
}

int ir_smt_parse_scalar(const char *type, int *size, int *is_unsigned) {
  return irs_parse_scalar(type, size, is_unsigned);
}

SmtTerm ir_smt_narrow(SmtCtx *ctx, SmtTerm v, int size, int is_unsigned) {
  if (size <= 0 || size >= 8) {
    return v;
  }
  SmtTerm low = smt_extract(ctx, v, (unsigned)size * 8u - 1u, 0);
  unsigned extra = 64u - (unsigned)size * 8u;
  return is_unsigned ? smt_zext(ctx, low, extra) : smt_sext(ctx, low, extra);
}

static SmtTerm irs_bool_word(SmtCtx *ctx, SmtTerm b) {
  return smt_ite(ctx, b, smt_bv_u64(ctx, 64, 1), smt_bv_u64(ctx, 64, 0));
}

static SmtTerm irs_nonzero(SmtCtx *ctx, SmtTerm v) {
  return smt_not(ctx, smt_eq(ctx, v, smt_bv_u64(ctx, 64, 0)));
}

static SmtTerm irs_compare(SmtCtx *ctx, const char *op, int is_unsigned,
                           SmtTerm a, SmtTerm b, int *ok) {
  *ok = 1;
  if (strcmp(op, "==") == 0) {
    return smt_eq(ctx, a, b);
  }
  if (strcmp(op, "!=") == 0) {
    return smt_not(ctx, smt_eq(ctx, a, b));
  }
  SmtKind lt = is_unsigned ? SMT_K_BVULT : SMT_K_BVSLT;
  SmtKind le = is_unsigned ? SMT_K_BVULE : SMT_K_BVSLE;
  if (strcmp(op, "<") == 0) {
    return smt_mk2(ctx, lt, a, b);
  }
  if (strcmp(op, "<=") == 0) {
    return smt_mk2(ctx, le, a, b);
  }
  if (strcmp(op, ">") == 0) {
    return smt_mk2(ctx, lt, b, a);
  }
  if (strcmp(op, ">=") == 0) {
    return smt_mk2(ctx, le, b, a);
  }
  *ok = 0;
  return 0;
}

SmtTerm ir_smt_binary(SmtCtx *ctx, const char *op, int is_unsigned, SmtTerm a,
                      SmtTerm b, SmtTerm *trap) {
  SmtTerm six3 = smt_bv_u64(ctx, 64, 63);
  if (trap) {
    *trap = smt_false(ctx);
  }
  if (strcmp(op, "+") == 0) {
    return smt_mk2(ctx, SMT_K_BVADD, a, b);
  }
  if (strcmp(op, "-") == 0) {
    return smt_mk2(ctx, SMT_K_BVSUB, a, b);
  }
  if (strcmp(op, "*") == 0) {
    return smt_mk2(ctx, SMT_K_BVMUL, a, b);
  }
  if (strcmp(op, "&") == 0) {
    return smt_mk2(ctx, SMT_K_BVAND, a, b);
  }
  if (strcmp(op, "|") == 0) {
    return smt_mk2(ctx, SMT_K_BVOR, a, b);
  }
  if (strcmp(op, "^") == 0) {
    return smt_mk2(ctx, SMT_K_BVXOR, a, b);
  }
  if (strcmp(op, "<<") == 0) {
    return smt_mk2(ctx, SMT_K_BVSHL, a, smt_mk2(ctx, SMT_K_BVAND, b, six3));
  }
  if (strcmp(op, ">>") == 0) {
    return smt_mk2(ctx, is_unsigned ? SMT_K_BVLSHR : SMT_K_BVASHR, a,
                   smt_mk2(ctx, SMT_K_BVAND, b, six3));
  }
  if (strcmp(op, "/") == 0 || strcmp(op, "%") == 0) {
    int div = op[0] == '/';
    SmtTerm zero = smt_bv_u64(ctx, 64, 0);
    if (trap) {
      *trap = smt_eq(ctx, b, zero);
    }
    if (is_unsigned) {
      return smt_mk2(ctx, div ? SMT_K_BVUDIV : SMT_K_BVUREM, a, b);
    }
    SmtTerm minus_one = smt_bv_i64(ctx, 64, -1);
    SmtTerm special = div ? smt_mk1(ctx, SMT_K_BVNEG, a) : zero;
    SmtTerm normal = smt_mk2(ctx, div ? SMT_K_BVSDIV : SMT_K_BVSREM, a, b);
    return smt_ite(ctx, smt_eq(ctx, b, minus_one), special, normal);
  }
  if (strcmp(op, "&&") == 0) {
    return irs_bool_word(
        ctx, smt_and(ctx, irs_nonzero(ctx, a), irs_nonzero(ctx, b)));
  }
  if (strcmp(op, "||") == 0) {
    return irs_bool_word(ctx,
                         smt_or(ctx, irs_nonzero(ctx, a), irs_nonzero(ctx, b)));
  }
  int ok;
  SmtTerm c = irs_compare(ctx, op, is_unsigned, a, b, &ok);
  if (ok) {
    return irs_bool_word(ctx, c);
  }
  return 0;
}

static size_t irs_var_lookup(IrsEnc *e, const char *name, int create) {
  uint32_t h = irs_hash(name);
  if (e->bucket_cap) {
    size_t slot = h & (e->bucket_cap - 1u);
    while (e->buckets[slot]) {
      IrsVar *v = &e->vars[e->buckets[slot] - 1u];
      if (v->hash == h && strcmp(v->name, name) == 0) {
        return e->buckets[slot] - 1u;
      }
      slot = (slot + 1u) & (e->bucket_cap - 1u);
    }
  }
  if (!create) {
    return (size_t)-1;
  }
  if ((e->nvars + 1u) * 2u > e->bucket_cap) {
    size_t cap = e->bucket_cap ? e->bucket_cap * 2u : 64u;
    uint32_t *buckets = calloc(cap, sizeof(uint32_t));
    for (size_t i = 0; i < e->nvars; i++) {
      size_t slot = e->vars[i].hash & (cap - 1u);
      while (buckets[slot]) {
        slot = (slot + 1u) & (cap - 1u);
      }
      buckets[slot] = (uint32_t)(i + 1u);
    }
    free(e->buckets);
    e->buckets = buckets;
    e->bucket_cap = cap;
  }
  if (e->nvars == e->var_cap) {
    e->var_cap = e->var_cap ? e->var_cap * 2u : 32u;
    e->vars = realloc(e->vars, e->var_cap * sizeof(IrsVar));
  }
  IrsVar *v = &e->vars[e->nvars];
  memset(v, 0, sizeof(*v));
  v->name = name;
  v->hash = h;
  size_t slot = h & (e->bucket_cap - 1u);
  while (e->buckets[slot]) {
    slot = (slot + 1u) & (e->bucket_cap - 1u);
  }
  e->buckets[slot] = (uint32_t)(e->nvars + 1u);
  return e->nvars++;
}

static void irs_note_operand(IrsEnc *e, const IROperand *op) {
  if ((op->kind == IR_OPERAND_TEMP || op->kind == IR_OPERAND_SYMBOL) &&
      op->name) {
    size_t id = irs_var_lookup(e, op->name, 1);
    e->vars[id].temp |= op->kind == IR_OPERAND_TEMP;
    e->vars[id].mentioned = 1;
  }
}

static SmtSort irs_memory_sort(SmtCtx *ctx) {
  return smt_array_sort(ctx, smt_bv_sort(ctx, 64), smt_bv_sort(ctx, 8));
}

static void irs_place_shared(uint32_t *buckets, size_t cap, uint32_t hash,
                             size_t index) {
  size_t slot = hash & (cap - 1u);
  while (buckets[slot]) {
    slot = (slot + 1u) & (cap - 1u);
  }
  buckets[slot] = (uint32_t)(index + 1u);
}

static void irs_index_shared(IRSmtFrame *f) {
  if (f->shared_count * 2u <= f->shared_bucket_cap) {
    irs_place_shared(f->shared_buckets, f->shared_bucket_cap,
                     f->shared[f->shared_count - 1u].hash, f->shared_count - 1u);
    return;
  }
  size_t cap = f->shared_bucket_cap ? f->shared_bucket_cap * 2u : 64u;
  uint32_t *buckets = calloc(cap, sizeof(uint32_t));
  for (size_t i = 0; i < f->shared_count; i++) {
    irs_place_shared(buckets, cap, f->shared[i].hash, i);
  }
  free(f->shared_buckets);
  f->shared_buckets = buckets;
  f->shared_bucket_cap = cap;
}

static SmtTerm irs_shared_sorted(IrsEnc *e, const char *kind, const char *name,
                                 SmtSort sort) {
  IRSmtFrame *f = e->frame;
  char key[256];
  snprintf(key, sizeof(key), "%s%s:%s", e->prefix ? e->prefix : "", kind, name);
  uint32_t h = irs_hash(key);
  size_t mask = f->shared_bucket_cap - 1u;
  if (f->shared_bucket_cap) {
    for (size_t slot = h & mask; f->shared_buckets[slot]; slot = (slot + 1u) & mask) {
      IRSmtShared *s = &f->shared[f->shared_buckets[slot] - 1u];
      if (s->hash == h && strcmp(s->name, key) == 0) {
        return s->term;
      }
    }
  }
  if (f->shared_count == f->shared_cap) {
    f->shared_cap = f->shared_cap ? f->shared_cap * 2u : 32u;
    f->shared = realloc(f->shared, f->shared_cap * sizeof(IRSmtShared));
  }
  SmtTerm t = smt_var(e->ctx, key, sort);
  f->shared[f->shared_count].name = mettle_strdup(key);
  f->shared[f->shared_count].term = t;
  f->shared[f->shared_count].hash = h;
  f->shared_count++;
  irs_index_shared(f);
  return t;
}

static SmtTerm irs_shared(IrsEnc *e, const char *kind, const char *name) {
  return irs_shared_sorted(e, kind, name, irs_word(e->ctx));
}

static SmtTerm irs_address(SmtCtx *ctx, SmtTerm base, unsigned offset) {
  if (offset == 0) {
    return base;
  }
  return smt_mk2(ctx, SMT_K_BVADD, base, smt_bv_u64(ctx, 64, offset));
}

static size_t irs_region_of(const IRSmtFrame *f, SmtCtx *ctx, SmtTerm addr,
                            int size);

static SmtTerm irs_skip_other_regions(const IRSmtFrame *f, SmtCtx *ctx,
                                      SmtTerm mem, SmtTerm addr) {
  size_t mine = irs_region_of(f, ctx, addr, 1);
  int mine_private = mine != (size_t)-1 && f->region_private[mine];
  int mine_foreign = mine == (size_t)-1 && irs_is_foreign(f, addr);
  if (mine == (size_t)-1 && !mine_foreign) {
    return mem;
  }
  while (smt_term_kind(ctx, mem) == SMT_K_STORE) {
    SmtTerm at = smt_term_arg(ctx, mem, 1);
    size_t theirs = irs_region_of(f, ctx, at, 1);
    int apart = 0;
    if (mine != (size_t)-1) {
      apart = theirs != (size_t)-1 ? theirs != mine
                                   : mine_private && irs_is_foreign(f, at);
    } else {
      apart = theirs != (size_t)-1 && f->region_private[theirs];
    }
    if (!apart) {
      break;
    }
    mem = smt_term_arg(ctx, mem, 0);
  }
  return mem;
}

static int irs_frame_inside_region(const IRSmtFrame *f, SmtCtx *ctx,
                                   SmtTerm addr, int size) {
  return irs_region_of(f, ctx, addr, size) != (size_t)-1;
}

static size_t irs_region_of(const IRSmtFrame *f, SmtCtx *ctx, SmtTerm addr,
                            int size) {
  SmtTerm base = addr;
  uint64_t offset = 0;
  if (smt_term_kind(ctx, addr) == SMT_K_BVADD &&
      smt_term_nargs(ctx, addr) == 2) {
    SmtTerm x = smt_term_arg(ctx, addr, 0), y = smt_term_arg(ctx, addr, 1);
    uint64_t w[4];
    if (smt_term_is_const(ctx, y) && smt_term_const_words(ctx, y, w)) {
      base = x;
      offset = w[0];
    } else if (smt_term_is_const(ctx, x) && smt_term_const_words(ctx, x, w)) {
      base = y;
      offset = w[0];
    }
  }
  for (size_t i = 0; i < f->region_count; i++) {
    if (f->region_base[i] == base) {
      return offset < f->region_size[i] &&
                     (uint64_t)size <= f->region_size[i] - offset
                 ? i
                 : (size_t)-1;
    }
  }
  return (size_t)-1;
}

typedef struct {
  SmtTerm *from;
  SmtTerm *to;
  size_t count;
  size_t cap;
} IrsMemo;

static SmtTerm irs_strip_dead_stores(const IRSmtFrame *f, SmtCtx *ctx,
                                     SmtTerm mem, IrsMemo *memo,
                                     int only_private) {
  for (size_t i = 0; i < memo->count; i++) {
    if (memo->from[i] == mem) {
      return memo->to[i];
    }
  }
  SmtTerm out = mem;
  SmtKind kind = smt_term_kind(ctx, mem);
  if (kind == SMT_K_STORE) {
    SmtTerm inner = irs_strip_dead_stores(f, ctx, smt_term_arg(ctx, mem, 0),
                                          memo, only_private);
    SmtTerm addr = smt_term_arg(ctx, mem, 1);
    size_t region = irs_region_of(f, ctx, addr, 1);
    int dead = region != (size_t)-1 && (only_private
                                            ? f->region_private[region]
                                            : !f->region_global[region]);
    out = dead ? inner : smt_store(ctx, inner, addr, smt_term_arg(ctx, mem, 2));
  } else if (kind == SMT_K_ITE) {
    out = smt_ite(ctx, smt_term_arg(ctx, mem, 0),
                  irs_strip_dead_stores(f, ctx, smt_term_arg(ctx, mem, 1),
                                        memo, only_private),
                  irs_strip_dead_stores(f, ctx, smt_term_arg(ctx, mem, 2),
                                        memo, only_private));
  }
  if (memo->count == memo->cap) {
    memo->cap = memo->cap ? memo->cap * 2u : 64u;
    memo->from = realloc(memo->from, memo->cap * sizeof(SmtTerm));
    memo->to = realloc(memo->to, memo->cap * sizeof(SmtTerm));
  }
  memo->from[memo->count] = mem;
  memo->to[memo->count] = out;
  memo->count++;
  return out;
}

static SmtTerm irs_access_trap(IrsEnc *e, SmtTerm addr, int size) {
  SmtCtx *ctx = e->ctx;
  if (irs_frame_inside_region(e->frame, ctx, addr, size)) {
    return smt_false(ctx);
  }
  irs_note_access(e, addr, size);
  char name[48];
  snprintf(name, sizeof(name), "invalid_address_%d", size);
  SmtSort domain = irs_word(ctx);
  SmtFunc invalid = smt_func(ctx, name, 1, &domain, smt_bool_sort(ctx));
  return smt_or(ctx, smt_eq(ctx, addr, smt_bv_u64(ctx, 64, 0)),
                smt_apply(ctx, invalid, 1, &addr));
}

static SmtTerm irs_float_constant(SmtCtx *ctx, double value, int bits) {
  if (bits == 32) {
    float narrow = (float)value;
    uint32_t raw;
    memcpy(&raw, &narrow, sizeof(raw));
    return smt_bv_u64(ctx, 64, raw);
  }
  uint64_t raw;
  memcpy(&raw, &value, sizeof(raw));
  return smt_bv_u64(ctx, 64, raw);
}

static int irs_float_bits_of_type(const char *type) {
  if (!type) {
    return 0;
  }
  if (strcmp(type, "float64") == 0) {
    return 64;
  }
  if (strcmp(type, "float32") == 0) {
    return 32;
  }
  return 0;
}

static int irs_access_size(IrsEnc *e, const IRInstruction *insn) {
  if (insn->is_float && insn->rhs.kind == IR_OPERAND_INT &&
      insn->rhs.int_value != 4 && insn->rhs.int_value != 8) {
    irs_fail(e, "it loads or stores a half-precision float", NULL);
    return 0;
  }
  if (insn->rhs.kind != IR_OPERAND_INT ||
      (insn->rhs.int_value != 1 && insn->rhs.int_value != 2 &&
       insn->rhs.int_value != 4 && insn->rhs.int_value != 8)) {
    irs_fail(e, "it copies a block of memory", NULL);
    return 0;
  }
  return (int)insn->rhs.int_value;
}

static SmtTerm irs_load_bytes(IrsEnc *e, SmtTerm addr, int size,
                              int is_unsigned) {
  SmtCtx *ctx = e->ctx;
  SmtTerm mem = e->env[e->mem_id];
  SmtTerm v = 0;
  for (int i = 0; i < size; i++) {
    SmtTerm at = irs_address(ctx, addr, (unsigned)i);
    SmtTerm byte =
        smt_select(ctx, irs_skip_other_regions(e->frame, ctx, mem, at), at);
    v = v ? smt_mk2(ctx, SMT_K_CONCAT, byte, v) : byte;
  }
  unsigned extra = 64u - (unsigned)size * 8u;
  if (extra) {
    v = is_unsigned ? smt_zext(ctx, v, extra) : smt_sext(ctx, v, extra);
  }
  return v;
}

static void irs_store_bytes(IrsEnc *e, SmtTerm addr, int size, SmtTerm value) {
  SmtCtx *ctx = e->ctx;
  SmtTerm mem = e->env[e->mem_id];
  for (int i = 0; i < size; i++) {
    SmtTerm byte =
        smt_extract(ctx, value, (unsigned)i * 8u + 7u, (unsigned)i * 8u);
    mem = smt_store(ctx, mem, irs_address(ctx, addr, (unsigned)i), byte);
  }
  e->env[e->mem_id] = mem;
}

static uint64_t irs_aggregate_size(const IRInstruction *insn) {
  if (insn->text && strcmp(insn->text, "string") == 0) {
    return 16;
  }
  const MtlcType *vt = insn->value_type;
  if (vt && (vt->kind == MTLC_TYPE_STRUCT || vt->kind == MTLC_TYPE_ARRAY) &&
      vt->size > 0) {
    return (uint64_t)vt->size;
  }
  const char *type = insn->text;
  if (!type) {
    return 0;
  }
  const char *open = strchr(type, '[');
  if (!open || open == type) {
    return 0;
  }
  char elem[64];
  size_t len = (size_t)(open - type);
  if (len >= sizeof(elem)) {
    return 0;
  }
  memcpy(elem, type, len);
  elem[len] = '\0';
  int size = 0, is_unsigned = 0;
  if (strcmp(elem, "float64") == 0) {
    size = 8;
  } else if (strcmp(elem, "float32") == 0) {
    size = 4;
  } else if (!irs_parse_scalar(elem, &size, &is_unsigned)) {
    return 0;
  }
  uint64_t total = (uint64_t)size;
  const char *at = open;
  while (*at == '[') {
    char *end = NULL;
    unsigned long long n = strtoull(at + 1, &end, 10);
    if (!end || *end != ']' || n == 0 || n > (1ull << 32)) {
      return 0;
    }
    total *= n;
    at = end + 1;
  }
  return *at == '\0' ? total : 0;
}

static SmtTerm irs_region(IrsEnc *e, const char *name, uint64_t size,
                          int private_region) {
  SmtCtx *ctx = e->ctx;
  IRSmtFrame *f = e->frame;
  SmtTerm base = irs_shared(e, "frame", name);
  for (size_t i = 0; i < f->region_count; i++) {
    if (f->region_base[i] == base) {
      f->region_private[i] &= (unsigned char)(private_region != 0);
      return base;
    }
  }
  if (size == 0) {
    size = 1;
  }
  SmtTerm last = irs_address(ctx, base, 0);
  if (size > 1) {
    last = smt_mk2(ctx, SMT_K_BVADD, base, smt_bv_u64(ctx, 64, size - 1u));
  }
  SmtTerm fact =
      smt_and(ctx, smt_not(ctx, smt_eq(ctx, base, smt_bv_u64(ctx, 64, 0))),
              smt_mk2(ctx, SMT_K_BVULE, base, last));
  for (size_t i = 0; i < f->region_count; i++) {
    SmtTerm other = f->region_base[i];
    SmtTerm other_last = smt_mk2(ctx, SMT_K_BVADD, other,
                                 smt_bv_u64(ctx, 64, f->region_size[i] - 1u));
    fact = smt_and(ctx, fact,
                   smt_or(ctx, smt_mk2(ctx, SMT_K_BVULT, last, other),
                          smt_mk2(ctx, SMT_K_BVULT, other_last, base)));
  }
  f->assume = smt_and(ctx, f->assume ? f->assume : smt_true(ctx), fact);
  if (f->region_count == f->region_cap) {
    f->region_cap = f->region_cap ? f->region_cap * 2u : 16u;
    f->region_base = realloc(f->region_base, f->region_cap * sizeof(SmtTerm));
    f->region_size = realloc(f->region_size, f->region_cap * sizeof(uint64_t));
    f->region_private = realloc(f->region_private, f->region_cap);
    f->region_global = realloc(f->region_global, f->region_cap);
  }
  f->region_base[f->region_count] = base;
  f->region_size[f->region_count] = size;
  f->region_private[f->region_count] = (unsigned char)(private_region != 0);
  f->region_global[f->region_count] = 0;
  f->region_count++;
  return base;
}

static int irs_mentions_region(const IRSmtFrame *f, SmtCtx *ctx, SmtTerm t,
                               SmtTerm *seen, size_t *nseen, size_t cap) {
  for (size_t i = 0; i < *nseen; i++) {
    if (seen[i] == t) {
      return 0;
    }
  }
  if (*nseen == cap) {
    return 1;
  }
  seen[(*nseen)++] = t;
  unsigned n = smt_term_nargs(ctx, t);
  if (n == 0) {
    for (size_t i = 0; i < f->region_count; i++) {
      if (f->region_base[i] == t) {
        return 1;
      }
    }
    return 0;
  }
  for (unsigned i = 0; i < n; i++) {
    if (irs_mentions_region(f, ctx, smt_term_arg(ctx, t, i), seen, nseen,
                            cap)) {
      return 1;
    }
  }
  return 0;
}

static int irs_is_foreign(const IRSmtFrame *f, SmtTerm t) {
  if (!f->foreign_cap) {
    return 0;
  }
  size_t slot = (t * 2654435761u) & (f->foreign_cap - 1u);
  while (f->foreign[slot]) {
    if (f->foreign[slot] == t) {
      return 1;
    }
    slot = (slot + 1u) & (f->foreign_cap - 1u);
  }
  return 0;
}

static void irs_add_foreign(IRSmtFrame *f, SmtTerm t) {
  if (irs_is_foreign(f, t)) {
    return;
  }
  if ((f->foreign_count + 1u) * 2u > f->foreign_cap) {
    size_t cap = f->foreign_cap ? f->foreign_cap * 2u : 64u;
    SmtTerm *table = calloc(cap, sizeof(SmtTerm));
    for (size_t i = 0; i < f->foreign_cap; i++) {
      if (f->foreign[i]) {
        size_t slot = (f->foreign[i] * 2654435761u) & (cap - 1u);
        while (table[slot]) {
          slot = (slot + 1u) & (cap - 1u);
        }
        table[slot] = f->foreign[i];
      }
    }
    free(f->foreign);
    f->foreign = table;
    f->foreign_cap = cap;
  }
  size_t slot = (t * 2654435761u) & (f->foreign_cap - 1u);
  while (f->foreign[slot]) {
    slot = (slot + 1u) & (f->foreign_cap - 1u);
  }
  f->foreign[slot] = t;
  f->foreign_count++;
}

static void irs_note_access(IrsEnc *e, SmtTerm addr, int size) {
  IRSmtFrame *f = e->frame;
  SmtTerm seen[512];
  size_t nseen = 0;
  if (f->access_count >= 512u ||
      irs_mentions_region(f, e->ctx, addr, seen, &nseen, 512u)) {
    return;
  }
  for (size_t i = 0; i < f->access_count; i++) {
    if (f->access_addr[i] == addr && f->access_size[i] == (uint64_t)size) {
      return;
    }
  }
  if (f->access_count == f->access_cap) {
    f->access_cap = f->access_cap ? f->access_cap * 2u : 32u;
    f->access_addr = realloc(f->access_addr, f->access_cap * sizeof(SmtTerm));
    f->access_size = realloc(f->access_size, f->access_cap * sizeof(uint64_t));
  }
  f->access_addr[f->access_count] = addr;
  f->access_size[f->access_count] = (uint64_t)size;
  f->access_count++;
  for (int i = 0; i < size; i++) {
    irs_add_foreign(f, irs_address(e->ctx, addr, (unsigned)i));
  }
}

SmtTerm ir_smt_frame_assumption(IRSmtFrame *f) {
  SmtCtx *ctx = f->ctx;
  SmtTerm out = f->assume ? f->assume : smt_true(ctx);
  for (size_t a = 0; a < f->access_count; a++) {
    SmtTerm lo = f->access_addr[a];
    SmtTerm hi = smt_mk2(ctx, SMT_K_BVADD, lo,
                         smt_bv_u64(ctx, 64, f->access_size[a] - 1u));
    int any = 0;
    for (size_t r = 0; r < f->region_count; r++) {
      if (!f->region_private[r]) {
        continue;
      }
      SmtTerm base = f->region_base[r];
      SmtTerm last = smt_mk2(ctx, SMT_K_BVADD, base,
                             smt_bv_u64(ctx, 64, f->region_size[r] - 1u));
      out = smt_and(ctx, out,
                    smt_or(ctx, smt_mk2(ctx, SMT_K_BVULT, hi, base),
                           smt_mk2(ctx, SMT_K_BVULT, last, lo)));
      any = 1;
    }
    if (any) {
      out = smt_and(ctx, out, smt_mk2(ctx, SMT_K_BVULE, lo, hi));
    }
  }
  return out;
}

static int irs_global_shape(IrsEnc *e, const char *name, int *size,
                            int *is_unsigned, int *fp, uint64_t *bytes) {
  const IRModuleSymbol *sym =
      e->frame->program ? ir_program_lookup_symbol(e->frame->program, name)
                        : NULL;
  if (!sym || sym->kind != IR_MODSYM_VARIABLE || !sym->type ||
      sym->type->size == 0) {
    return 0;
  }
  const MtlcType *t = sym->type;
  *fp = 0;
  *bytes = (uint64_t)t->size;
  switch (t->kind) {
  case MTLC_TYPE_INT8:
  case MTLC_TYPE_INT16:
  case MTLC_TYPE_INT32:
  case MTLC_TYPE_INT64:
    *size = (int)t->size;
    *is_unsigned = 0;
    return 1;
  case MTLC_TYPE_UINT8:
  case MTLC_TYPE_UINT16:
  case MTLC_TYPE_UINT32:
  case MTLC_TYPE_UINT64:
  case MTLC_TYPE_BOOL:
  case MTLC_TYPE_POINTER:
  case MTLC_TYPE_ENUM:
    *size = (int)t->size;
    *is_unsigned = t->kind != MTLC_TYPE_ENUM;
    return 1;
  case MTLC_TYPE_FLOAT32:
  case MTLC_TYPE_FLOAT64:
    *size = (int)t->size;
    *is_unsigned = 1;
    *fp = (int)t->size * 8;
    return 1;
  case MTLC_TYPE_STRUCT:
  case MTLC_TYPE_ARRAY:
    *size = 0;
    *is_unsigned = 1;
    return 2;
  default:
    return 0;
  }
}

static SmtTerm irs_global_base(IrsEnc *e, const char *name, uint64_t bytes) {
  const char *saved = e->prefix;
  char key[200];
  snprintf(key, sizeof(key), "global@%s", name);
  e->prefix = NULL;
  SmtTerm base = irs_region(e, key, bytes, 0);
  e->prefix = saved;
  IRSmtFrame *f = e->frame;
  for (size_t i = 0; i < f->region_count; i++) {
    if (f->region_base[i] == base) {
      f->region_global[i] = 1;
    }
  }
  return base;
}

static int irs_holds_aggregate(IrsEnc *e, const IROperand *op) {
  if ((op->kind != IR_OPERAND_TEMP && op->kind != IR_OPERAND_SYMBOL) ||
      !op->name) {
    return 0;
  }
  IrsVar *v = &e->vars[irs_var_lookup(e, op->name, 1)];
  return v->aggregate || (v->addr && !v->slot);
}

static void irs_copy_bytes(IrsEnc *e, SmtTerm dst, SmtTerm src,
                           long long size) {
  SmtCtx *ctx = e->ctx;
  if (size <= 0 || size > 256) {
    irs_fail(e, "it copies a block of memory larger than 256 bytes", NULL);
    return;
  }
  int n = (int)size;
  irs_trap(e, irs_access_trap(e, src, n));
  irs_trap(e, irs_access_trap(e, dst, n));
  SmtTerm before = e->env[e->mem_id];
  SmtTerm mem = before;
  for (int i = 0; i < n; i++) {
    SmtTerm from = irs_address(ctx, src, (unsigned)i);
    SmtTerm byte = smt_select(
        ctx, irs_skip_other_regions(e->frame, ctx, before, from), from);
    mem = smt_store(ctx, mem, irs_address(ctx, dst, (unsigned)i), byte);
  }
  e->env[e->mem_id] = mem;
}

static int irs_returns_aggregate(const IRFunction *fn) {
  const char *type = fn ? fn->return_type_name : NULL;
  int size, is_unsigned;
  return type && strcmp(type, "void") != 0 &&
         !irs_parse_scalar(type, &size, &is_unsigned);
}

static void irs_mark_aggregate(IrsEnc *e, const IROperand *dest) {
  if ((dest->kind == IR_OPERAND_TEMP || dest->kind == IR_OPERAND_SYMBOL) &&
      dest->name) {
    e->vars[irs_var_lookup(e, dest->name, 1)].aggregate = 1;
  }
}

static SmtTerm irs_read(IrsEnc *e, const IROperand *op) {
  SmtCtx *ctx = e->ctx;
  switch (op->kind) {
  case IR_OPERAND_INT:
    return smt_bv_i64(ctx, 64, op->int_value);
  case IR_OPERAND_TEMP:
  case IR_OPERAND_SYMBOL: {
    if (!op->name) {
      irs_fail(e, "an operand has no name", NULL);
      return smt_bv_u64(ctx, 64, 0);
    }
    size_t id = irs_var_lookup(e, op->name, 1);
    if (e->vars[id].slot) {
      return irs_load_bytes(e, e->vars[id].addr, e->vars[id].size,
                            e->vars[id].is_unsigned);
    }
    if (e->env[id]) {
      return e->env[id];
    }
    IrsVar *v = &e->vars[id];
    if (op->kind == IR_OPERAND_SYMBOL && !v->declared && !v->param) {
      int size, is_unsigned, fp;
      uint64_t bytes;
      int shape = irs_global_shape(e, op->name, &size, &is_unsigned, &fp, &bytes);
      if (shape) {
        SmtTerm base = irs_global_base(e, op->name, bytes);
        if (shape == 2) {
          v->aggregate = 1;
          return base;
        }
        v->fp = fp;
        return irs_load_bytes(e, base, size, is_unsigned);
      }
      if (e->frame->uf_calls && e->global_epoch) {
        char kind[32];
        snprintf(kind, sizeof(kind), "global@%u", e->global_epoch);
        return irs_shared(e, kind, op->name);
      }
      return irs_shared(e, "global", op->name);
    }
    return irs_shared(e, "undefined", op->name);
  }
  case IR_OPERAND_FLOAT:
    return irs_float_constant(ctx, op->float_value,
                              op->float_bits == 32 ? 32 : 64);
  case IR_OPERAND_STRING: {
    IRSmtFrame *f = e->frame;
    size_t len = ir_operand_string_length(op);
    const char *text = op->name ? op->name : "";
    size_t index = 0;
    while (index < f->literal_count &&
           !(f->literal_length[index] == len &&
             memcmp(f->literal_text[index], text, len) == 0)) {
      index++;
    }
    if (index == f->literal_count) {
      f->literal_text = realloc(f->literal_text,
                                (f->literal_count + 1u) * sizeof(char *));
      f->literal_length = realloc(f->literal_length,
                                  (f->literal_count + 1u) * sizeof(size_t));
      f->literal_text[index] = text;
      f->literal_length[index] = len;
      f->literal_count++;
    }
    char name[32];
    snprintf(name, sizeof(name), "string#%zu", index);
    return irs_global_base(e, name, 16);
  }
  default:
    irs_fail(e, "it uses an operand the encoder does not model", NULL);
    break;
  }
  return smt_bv_u64(ctx, 64, 0);
}

static void irs_write(IrsEnc *e, const IROperand *dest, SmtTerm value) {
  if (dest->kind == IR_OPERAND_NONE) {
    return;
  }
  if ((dest->kind != IR_OPERAND_TEMP && dest->kind != IR_OPERAND_SYMBOL) ||
      !dest->name) {
    irs_fail(e, "it writes an operand the encoder does not model", NULL);
    return;
  }
  size_t id = irs_var_lookup(e, dest->name, 1);
  IrsVar *v = &e->vars[id];
  if (dest->kind == IR_OPERAND_SYMBOL && !v->declared && !v->param) {
    int size, is_unsigned, fp;
    uint64_t bytes;
    int shape =
        irs_global_shape(e, dest->name, &size, &is_unsigned, &fp, &bytes);
    if (!shape) {
      irs_fail(e, "it writes the global", dest->name);
      return;
    }
    SmtTerm base = irs_global_base(e, dest->name, bytes);
    if (shape == 2) {
      irs_copy_bytes(e, base, value, (long long)bytes);
    } else {
      irs_store_bytes(e, base, size, value);
    }
    return;
  }
  if (v->slot) {
    irs_store_bytes(e, v->addr, v->size, value);
    return;
  }
  if (v->size > 0 && v->size < 8) {
    value = ir_smt_narrow(e->ctx, value, v->size, v->is_unsigned);
  }
  e->env[id] = value;
}

static int irs_operand_float_bits(IrsEnc *e, const IROperand *op) {
  if (op->kind == IR_OPERAND_FLOAT) {
    return op->float_bits == 32 ? 32 : 64;
  }
  if ((op->kind != IR_OPERAND_TEMP && op->kind != IR_OPERAND_SYMBOL) ||
      !op->name) {
    return 0;
  }
  if (op->float_bits) {
    return op->float_bits == 32 ? 32 : 64;
  }
  size_t id = irs_var_lookup(e, op->name, 0);
  return id == (size_t)-1 ? 0 : e->vars[id].fp;
}

static void irs_mark_fp(IrsEnc *e, const IROperand *dest, int bits) {
  if ((dest->kind == IR_OPERAND_TEMP || dest->kind == IR_OPERAND_SYMBOL) &&
      dest->name && bits) {
    e->vars[irs_var_lookup(e, dest->name, 1)].fp = bits;
  }
}

static SmtTerm irs_widen_float(SmtCtx *ctx, SmtTerm narrow) {
  unsigned w = smt_sort_width(ctx, smt_term_sort(ctx, narrow));
  return w >= 64u ? narrow : smt_zext(ctx, narrow, 64u - w);
}

static SmtTerm irs_read_float(IrsEnc *e, const IROperand *op, int bits) {
  if (op->kind == IR_OPERAND_FLOAT) {
    return irs_float_constant(e->ctx, op->float_value, bits);
  }
  return irs_read(e, op);
}

static SmtTerm irs_float_nan(IrsEnc *e, const char *op, int bits, SmtTerm x,
                             SmtTerm y) {
  SmtCtx *ctx = e->ctx;
  char name[48];
  snprintf(name, sizeof(name), "fp.nan.%s.%d", op, bits);
  e->frame->chose_nan = 1;
  SmtSort word = smt_bv_sort(ctx, (unsigned)bits);
  SmtSort domain[2] = {word, word};
  SmtFunc f = smt_func(ctx, name, 2, domain, word);
  SmtTerm args[2] = {x, y};
  return smt_fp_quiet_nan(ctx, bits == 32 ? 8 : 11, bits == 32 ? 24 : 53,
                          smt_apply(ctx, f, 2, args));
}

static SmtTerm irs_float_uf(IrsEnc *e, const char *op, unsigned in_bits,
                            unsigned out_bits, unsigned n, SmtTerm *args) {
  SmtCtx *ctx = e->ctx;
  char name[48];
  snprintf(name, sizeof(name), "fp.uf.%s.%u.%u", op, in_bits, out_bits);
  e->frame->saw_float = 1;
  SmtSort in = smt_bv_sort(ctx, in_bits);
  SmtSort domain[2] = {in, in};
  SmtFunc f = smt_func(ctx, name, n, domain, smt_bv_sort(ctx, out_bits));
  return smt_apply(ctx, f, n, args);
}

static const char *irs_float_uf_name(const char *op) {
  static const char *const ops[][2] = {
      {"+", "add"}, {"-", "sub"}, {"*", "mul"}, {"/", "div"}};
  for (size_t i = 0; i < sizeof(ops) / sizeof(ops[0]); i++) {
    if (strcmp(op, ops[i][0]) == 0) {
      return ops[i][1];
    }
  }
  return NULL;
}

static SmtTerm irs_float_binary(IrsEnc *e, const char *op, int bits, SmtTerm a,
                                SmtTerm b) {
  SmtCtx *ctx = e->ctx;
  unsigned eb = bits == 32 ? 8 : 11, sb = bits == 32 ? 24 : 53;
  SmtTerm x = smt_extract(ctx, a, (unsigned)bits - 1u, 0);
  SmtTerm y = smt_extract(ctx, b, (unsigned)bits - 1u, 0);
  e->frame->saw_float = 1;
  const char *uf = e->frame->float_uf ? irs_float_uf_name(op) : NULL;
  if (uf) {
    SmtTerm args[2] = {x, y};
    return irs_widen_float(
        ctx, irs_float_uf(e, uf, (unsigned)bits, (unsigned)bits, 2, args));
  }
  if (strcmp(op, "+") == 0) {
    return irs_widen_float(
        ctx,
        smt_fp_add(ctx, eb, sb, x, y, irs_float_nan(e, "add", bits, x, y)));
  }
  if (strcmp(op, "-") == 0) {
    return irs_widen_float(
        ctx,
        smt_fp_sub(ctx, eb, sb, x, y, irs_float_nan(e, "sub", bits, x, y)));
  }
  if (strcmp(op, "*") == 0) {
    return irs_widen_float(
        ctx,
        smt_fp_mul(ctx, eb, sb, x, y, irs_float_nan(e, "mul", bits, x, y)));
  }
  if (strcmp(op, "/") == 0) {
    return irs_widen_float(
        ctx,
        smt_fp_div(ctx, eb, sb, x, y, irs_float_nan(e, "div", bits, x, y)));
  }
  SmtTerm truth;
  if (strcmp(op, "==") == 0) {
    truth = smt_fp_eq(ctx, eb, sb, x, y);
  } else if (strcmp(op, "!=") == 0) {
    truth = smt_not(ctx, smt_fp_eq(ctx, eb, sb, x, y));
  } else if (strcmp(op, "<") == 0) {
    truth = smt_fp_lt(ctx, eb, sb, x, y);
  } else if (strcmp(op, "<=") == 0) {
    truth = smt_fp_le(ctx, eb, sb, x, y);
  } else if (strcmp(op, ">") == 0) {
    truth = smt_fp_lt(ctx, eb, sb, y, x);
  } else if (strcmp(op, ">=") == 0) {
    truth = smt_fp_le(ctx, eb, sb, y, x);
  } else {
    irs_fail(e, "it uses the float operator", op);
    return 0;
  }
  return irs_bool_word(ctx, truth);
}

static SmtTerm irs_float_cast(IrsEnc *e, SmtTerm a, int bits, const char *type,
                              int target_bits) {
  SmtCtx *ctx = e->ctx;
  unsigned eb = bits == 32 ? 8 : 11, sb = bits == 32 ? 24 : 53;
  SmtTerm x = smt_extract(ctx, a, (unsigned)bits - 1u, 0);
  e->frame->saw_float = 1;
  if (target_bits == bits) {
    return irs_widen_float(ctx, x);
  }
  if (target_bits && e->frame->float_uf) {
    return irs_widen_float(ctx, irs_float_uf(e, "convert", (unsigned)bits,
                                             (unsigned)target_bits, 1, &x));
  }
  if (target_bits) {
    unsigned teb = target_bits == 32 ? 8 : 11,
             tsb = target_bits == 32 ? 24 : 53;
    char name[48];
    snprintf(name, sizeof(name), "fp.nan.convert.%d.%d", bits, target_bits);
    e->frame->chose_nan = 1;
    SmtSort from = smt_bv_sort(ctx, (unsigned)bits);
    SmtFunc f =
        smt_func(ctx, name, 1, &from, smt_bv_sort(ctx, (unsigned)target_bits));
    SmtTerm nan = smt_fp_quiet_nan(ctx, teb, tsb, smt_apply(ctx, f, 1, &x));
    return irs_widen_float(ctx, smt_fp_convert(ctx, eb, sb, teb, tsb, x, nan));
  }
  if (strcmp(type, "bool") == 0) {
    SmtTerm magnitude = smt_extract(ctx, x, (unsigned)bits - 2u, 0);
    return irs_bool_word(
        ctx, smt_not(ctx, smt_eq(ctx, magnitude,
                                 smt_bv_u64(ctx, (unsigned)bits - 1u, 0))));
  }
  int size, is_unsigned;
  size_t len = strlen(type);
  if ((len > 0 && type[len - 1] == '*') ||
      !irs_parse_scalar(type, &size, &is_unsigned)) {
    irs_fail(e, "it casts a float to", type);
    return 0;
  }
  int signed_result = !(size == 8 && is_unsigned);
  if (e->frame->float_uf) {
    return ir_smt_narrow(ctx,
                         irs_float_uf(e, signed_result ? "to_s" : "to_u",
                                      (unsigned)bits, 64u, 1, &x),
                         size, is_unsigned);
  }
  SmtTerm invalid = smt_bv_u64(ctx, 64, 0x8000000000000000ull);
  if (!signed_result) {
    invalid = smt_fp_to_int(ctx, eb, sb, x, 1, invalid);
  }
  SmtTerm v = smt_fp_to_int(ctx, eb, sb, x, signed_result, invalid);
  return ir_smt_narrow(ctx, v, size, is_unsigned);
}

static size_t irs_label(IrsEnc *e, const char *name) {
  for (size_t i = 0; i < e->count; i++) {
    if (e->insns[i].op == IR_OP_LABEL && e->insns[i].text &&
        strcmp(e->insns[i].text, name) == 0) {
      return i;
    }
  }
  return (size_t)-1;
}

static void irs_edge(IrsEnc *e, size_t at, const char *label, SmtTerm cond) {
  if (!label) {
    irs_fail(e, "a jump has no target", NULL);
    return;
  }
  size_t target = irs_label(e, label);
  if (target == (size_t)-1) {
    irs_fail(e, "a jump targets an unknown label", label);
    return;
  }
  if (target <= at) {
    if (!e->frame->havoc_loops || !e->loop_end) {
      irs_fail(e, e->prefix ? "a callee it inlines has a loop" : "it has a loop",
               NULL);
      return;
    }
    size_t loop = irs_lockstep_find(e, label);
    if (loop != (size_t)-1) {
      SmtTerm *saved_env = e->env;
      SmtTerm *copy = malloc((e->nvars ? e->nvars : 1u) * sizeof(SmtTerm));
      memcpy(copy, e->env, e->nvars * sizeof(SmtTerm));
      irs_apply_phis(e, target, e->block_label[at], copy);
      e->env = copy;
      irs_lockstep_visit(e, loop, 1, smt_and(e->ctx, e->reach, cond));
      e->env = saved_env;
      free(copy);
    }
    if (e->inv_marker && e->inv_marker[target]) {
      SmtTerm reach = smt_and(e->ctx, e->reach, cond);
      if (reach != smt_false(e->ctx)) {
        SmtTerm saved = e->reach;
        e->reach = reach;
        SmtTerm step = irs_eval_invariant(e, target);
        e->reach = saved;
        irs_record_site(e, reach, step,
                        &e->insns[e->inv_marker[target]].location,
                        IR_SMT_SITE_INVARIANT_STEP);
      }
    }
    return;
  }
  SmtTerm reach = smt_and(e->ctx, e->reach, cond);
  if (reach == smt_false(e->ctx)) {
    return;
  }
  if (e->nedges == e->edge_cap) {
    e->edge_cap = e->edge_cap ? e->edge_cap * 2u : 16u;
    e->edges = realloc(e->edges, e->edge_cap * sizeof(IrsEdge));
  }
  IrsEdge *edge = &e->edges[e->nedges++];
  edge->target = target;
  edge->reach = reach;
  edge->env = malloc((e->nvars ? e->nvars : 1u) * sizeof(SmtTerm));
  memcpy(edge->env, e->env, e->nvars * sizeof(SmtTerm));
  irs_apply_phis(e, target, e->block_label[at], edge->env);
}

static SmtTerm irs_materialize(IrsEnc *e, size_t id, SmtTerm v) {
  if (v) {
    return v;
  }
  IROperand op;
  memset(&op, 0, sizeof(op));
  op.kind = e->vars[id].declared || e->vars[id].param ? IR_OPERAND_TEMP
                                                      : IR_OPERAND_SYMBOL;
  op.name = (char *)e->vars[id].name;
  SmtTerm saved = e->env[id];
  e->env[id] = 0;
  SmtTerm out = irs_read(e, &op);
  e->env[id] = saved;
  return out;
}

static void irs_apply_phis(IrsEnc *e, size_t target, const char *from,
                           SmtTerm *env) {
  size_t first = target + 1u, last = first;
  while (last < e->count && e->insns[last].op == IR_OP_PHI) {
    last++;
  }
  if (first == last) {
    return;
  }
  size_t n = last - first;
  SmtTerm *values = calloc(n, sizeof(SmtTerm));
  SmtTerm *saved = e->env;
  e->env = env;
  for (size_t k = 0; k < n && !e->failed; k++) {
    const IRInstruction *phi = &e->insns[first + k];
    const IROperand *pick = NULL;
    int matches = 0;
    for (size_t a = 0; a + 1u < phi->argument_count; a += 2u) {
      const IROperand *label = &phi->arguments[a + 1u];
      int same = from ? label->kind == IR_OPERAND_LABEL && label->name &&
                            strcmp(label->name, from) == 0
                      : label->kind == IR_OPERAND_NONE;
      if (same) {
        pick = &phi->arguments[a];
        matches++;
      }
    }
    if (matches != 1) {
      irs_fail(e, "a phi has no single value for an incoming edge", NULL);
      break;
    }
    values[k] = irs_read(e, pick);
  }
  for (size_t k = 0; k < n && !e->failed; k++) {
    irs_write(e, &e->insns[first + k].dest, values[k]);
  }
  e->env = saved;
  free(values);
}

static void irs_merge(IrsEnc *e, size_t at) {
  SmtCtx *ctx = e->ctx;
  int any = e->reach != smt_false(ctx);
  if (any && at > 0) {
    irs_apply_phis(e, at, e->block_label[at - 1u], e->env);
  }
  for (size_t k = 0; k < e->nedges; k++) {
    IrsEdge *edge = &e->edges[k];
    if (edge->target != at) {
      continue;
    }
    if (!any) {
      memcpy(e->env, edge->env, e->nvars * sizeof(SmtTerm));
      e->reach = edge->reach;
      any = 1;
    } else {
      for (size_t i = 0; i < e->nvars; i++) {
        SmtTerm here = e->env[i], there = edge->env[i];
        if (here == there) {
          continue;
        }
        here = irs_materialize(e, i, here);
        there = irs_materialize(e, i, there);
        e->env[i] = smt_ite(ctx, edge->reach, there, here);
      }
      e->reach = smt_or(ctx, e->reach, edge->reach);
    }
    free(edge->env);
    *edge = e->edges[--e->nedges];
    k--;
  }
}

static void irs_trap(IrsEnc *e, SmtTerm cond) {
  e->trap = smt_or(e->ctx, e->trap, smt_and(e->ctx, e->reach, cond));
}

static const IRFunction *irs_find_function(const IRProgram *program,
                                           const char *name) {
  if (!program || !name) {
    return NULL;
  }
  for (size_t i = 0; i < program->function_count; i++) {
    const IRFunction *f = program->functions[i];
    if (f && f->name && strcmp(f->name, name) == 0) {
      return f;
    }
  }
  return NULL;
}

static int irs_run(IrsEnc *e);

SmtFunc ir_smt_value_func(SmtCtx *ctx, const char *name, size_t arity) {
  SmtSort domain[16];
  for (size_t i = 0; i < arity && i < 16u; i++) {
    domain[i] = smt_bv_sort(ctx, 64);
  }
  return smt_func(ctx, name, (unsigned)arity, domain, smt_bv_sort(ctx, 64));
}

SmtFunc ir_smt_trap_func(SmtCtx *ctx, const char *name, size_t arity) {
  SmtSort domain[16];
  char trap_name[256];
  for (size_t i = 0; i < arity && i < 16u; i++) {
    domain[i] = smt_bv_sort(ctx, 64);
  }
  snprintf(trap_name, sizeof(trap_name), "%s!trap", name);
  return smt_func(ctx, trap_name, (unsigned)arity, domain, smt_bool_sort(ctx));
}

static int irs_is_trap_call(const char *name) {
  return name && (strcmp(name, "mettle_crash_trap") == 0 ||
                  strcmp(name, "mettle_crash_trap_ex") == 0 ||
                  strcmp(name, "mettle_crash_panic") == 0);
}

static int irs_callee_owns(const IRFunction *callee, const char *name) {
  for (size_t p = 0; p < callee->parameter_count; p++) {
    if (callee->parameter_names[p] &&
        strcmp(callee->parameter_names[p], name) == 0) {
      return 1;
    }
  }
  for (size_t i = 0; i < callee->instruction_count; i++) {
    const IRInstruction *insn = &callee->instructions[i];
    if (insn->op == IR_OP_DECLARE_LOCAL && insn->dest.name &&
        strcmp(insn->dest.name, name) == 0) {
      return 1;
    }
  }
  return 0;
}

static int irs_callee_keeps_memory(const IRFunction *callee) {
  for (size_t i = 0; i < callee->instruction_count; i++) {
    const IRInstruction *insn = &callee->instructions[i];
    if (insn->dest.kind == IR_OPERAND_SYMBOL && insn->dest.name &&
        insn->op != IR_OP_DECLARE_LOCAL &&
        !irs_callee_owns(callee, insn->dest.name)) {
      return 0;
    }
    switch (insn->op) {
    case IR_OP_NOP:
    case IR_OP_LABEL:
    case IR_OP_JUMP:
    case IR_OP_BRANCH_ZERO:
    case IR_OP_BRANCH_EQ:
    case IR_OP_DECLARE_LOCAL:
    case IR_OP_ASSIGN:
    case IR_OP_BINARY:
    case IR_OP_UNARY:
    case IR_OP_CAST:
    case IR_OP_SELECT:
    case IR_OP_RETURN:
    case IR_OP_LOAD:
      break;
    case IR_OP_CALL:
      if (insn->text && (strcmp(insn->text, IR_SMT_PROVE_CALL) == 0 ||
                         strcmp(insn->text, IR_SMT_INVARIANT_CALL) == 0 ||
                         irs_is_trap_call(insn->text))) {
        break;
      }
      return 0;
    default:
      return 0;
    }
  }
  return 1;
}

static void irs_keep_private(IrsEnc *e, SmtTerm mem) {
  SmtCtx *ctx = e->ctx;
  SmtTerm old = e->env[e->mem_id];
  for (size_t i = 0; i < e->nvars; i++) {
    IrsVar *v = &e->vars[i];
    if (!v->addr || v->escaped || v->region_size > 256u) {
      continue;
    }
    for (uint64_t k = 0; k < v->region_size; k++) {
      SmtTerm at = irs_address(ctx, v->addr, (unsigned)k);
      mem = smt_store(ctx, mem, at, smt_select(ctx, old, at));
    }
  }
  e->env[e->mem_id] = mem;
}

static void irs_after_call_memory(IrsEnc *e, const IRFunction *callee) {
  if (callee && callee->instruction_count && irs_callee_keeps_memory(callee)) {
    return;
  }
  irs_keep_private(e, smt_fresh(e->ctx, "memory@call", irs_memory_sort(e->ctx)));
}

static SmtTerm irs_shared_global(IrsEnc *e, const char *kind, const char *name,
                                 SmtSort sort) {
  const char *saved = e->prefix;
  e->prefix = NULL;
  SmtTerm t = irs_shared_sorted(e, kind, name, sort);
  e->prefix = saved;
  return t;
}

static int irs_count_cases(SmtCtx *ctx, SmtTerm count, SmtTerm cond,
                           SmtTerm *conds, uint64_t *indices, size_t *n,
                           size_t cap) {
  uint64_t w[4];
  if (smt_term_is_const(ctx, count) && smt_term_const_words(ctx, count, w)) {
    for (size_t i = 0; i < *n; i++) {
      if (indices[i] == w[0]) {
        conds[i] = smt_or(ctx, conds[i], cond);
        return 1;
      }
    }
    if (*n == cap) {
      return 0;
    }
    conds[*n] = cond;
    indices[*n] = w[0];
    (*n)++;
    return 1;
  }
  if (smt_term_kind(ctx, count) != SMT_K_ITE) {
    return 0;
  }
  SmtTerm c = smt_term_arg(ctx, count, 0);
  return irs_count_cases(ctx, smt_term_arg(ctx, count, 1),
                         smt_and(ctx, cond, c), conds, indices, n, cap) &&
         irs_count_cases(ctx, smt_term_arg(ctx, count, 2),
                         smt_and(ctx, cond, smt_not(ctx, c)), conds, indices,
                         n, cap);
}

static void irs_call_external(IrsEnc *e, const IRInstruction *insn) {
  SmtCtx *ctx = e->ctx;
  IRSmtFrame *f = e->frame;
  if (!insn->text || insn->argument_count > 16u) {
    irs_fail(e, "it calls", insn->text ? insn->text : "an unknown function");
    return;
  }
  SmtTerm args[16];
  for (size_t i = 0; i < insn->argument_count; i++) {
    args[i] = irs_read(e, &insn->arguments[i]);
  }
  if (e->failed) {
    return;
  }
  if (f->uf_calls) {
    char prefix[200];
    snprintf(prefix, sizeof(prefix), "%s@call", insn->text);
    irs_trap(e, smt_fresh(ctx, prefix, smt_bool_sort(ctx)));
    irs_keep_private(e, smt_fresh(ctx, "memory@call", irs_memory_sort(ctx)));
    irs_write(e, &insn->dest, smt_fresh(ctx, prefix, irs_word(ctx)));
    e->global_epoch++;
    return;
  }
  SmtTerm conds[8];
  uint64_t indices[8];
  size_t ways = 0;
  if (!irs_count_cases(ctx, e->env[e->ev_id], smt_true(ctx), conds, indices,
                       &ways, 8)) {
    irs_fail(e, "external calls happen in an order that depends on the path",
             NULL);
    return;
  }
  SmtTerm reach = smt_and(ctx, e->reach, smt_not(ctx, e->trap));
  SmtTerm trap = smt_false(ctx), memory = 0, result = 0, next = 0;
  for (size_t w = 0; w < ways; w++) {
    char slot[48];
    snprintf(slot, sizeof(slot), "%llu", (unsigned long long)indices[w]);
    if (f->event_count == f->event_cap) {
      f->event_cap = f->event_cap ? f->event_cap * 2u : 16u;
      f->events = realloc(f->events, f->event_cap * sizeof(IRSmtEvent));
    }
    IRSmtEvent *ev = &f->events[f->event_count++];
    ev->side = e->side;
    ev->index = indices[w];
    ev->callee = insn->text;
    ev->arg_count = insn->argument_count;
    memcpy(ev->args, args, insn->argument_count * sizeof(SmtTerm));
    ev->reach = smt_and(ctx, reach, conds[w]);
    ev->memory = e->env[e->mem_id];
    SmtTerm t = irs_shared_global(e, "external.trap", slot, smt_bool_sort(ctx));
    SmtTerm m =
        irs_shared_global(e, "external.memory", slot, irs_memory_sort(ctx));
    SmtTerm r = irs_shared_global(e, "external.result", slot, irs_word(ctx));
    SmtTerm n = smt_bv_u64(ctx, 64, indices[w] + 1u);
    trap = smt_or(ctx, trap, smt_and(ctx, conds[w], t));
    memory = memory ? smt_ite(ctx, conds[w], m, memory) : m;
    result = result ? smt_ite(ctx, conds[w], r, result) : r;
    next = next ? smt_ite(ctx, conds[w], n, next) : n;
  }
  irs_trap(e, trap);
  irs_keep_private(e, memory);
  irs_write(e, &insn->dest, result);
  e->env[e->ev_id] = next;
}

static void irs_call_uf(IrsEnc *e, const IRInstruction *insn) {
  SmtCtx *ctx = e->ctx;
  if (!insn->text) {
    irs_fail(e, "a call has no target", NULL);
    return;
  }
  if (insn->argument_count > 16u) {
    irs_fail(e, "a call passes more than 16 arguments to", insn->text);
    return;
  }
  const IRFunction *callee = irs_find_function(e->frame->program, insn->text);
  if (!callee) {
    irs_call_external(e, insn);
    return;
  }
  SmtTerm args[16];
  for (size_t i = 0; i < insn->argument_count; i++) {
    args[i] = irs_read(e, &insn->arguments[i]);
    int size = 8, is_unsigned = 0;
    if (i < callee->parameter_count && callee->parameter_types &&
        irs_parse_scalar(callee->parameter_types[i], &size, &is_unsigned)) {
      args[i] = ir_smt_narrow(ctx, args[i], size, is_unsigned);
    }
  }
  IRSmtFrame *f = e->frame;
  SmtTerm value, trap;
  if (f->deterministic &&
      !f->deterministic(f->deterministic_context, insn->text)) {
    char prefix[200];
    snprintf(prefix, sizeof(prefix), "%s@call", insn->text);
    value = smt_fresh(ctx, prefix, irs_word(ctx));
    trap = smt_fresh(ctx, prefix, smt_bool_sort(ctx));
    irs_trap(e, trap);
    irs_write(e, &insn->dest, value);
    if (irs_returns_aggregate(callee)) {
      irs_mark_aggregate(e, &insn->dest);
    }
    e->global_epoch++;
    irs_after_call_memory(e, callee);
    return;
  }
  SmtFunc vf = ir_smt_value_func(ctx, insn->text, insn->argument_count);
  SmtFunc tf = ir_smt_trap_func(ctx, insn->text, insn->argument_count);
  value = smt_apply(ctx, vf, (unsigned)insn->argument_count, args);
  trap = smt_apply(ctx, tf, (unsigned)insn->argument_count, args);
  if (f->call_count == f->call_cap) {
    f->call_cap = f->call_cap ? f->call_cap * 2u : 16u;
    f->calls = realloc(f->calls, f->call_cap * sizeof(IRSmtCallSite));
  }
  IRSmtCallSite *site = &f->calls[f->call_count++];
  site->callee = insn->text;
  site->arg_count = insn->argument_count;
  memcpy(site->args, args, insn->argument_count * sizeof(SmtTerm));
  site->reach = e->reach;
  irs_trap(e, trap);
  irs_write(e, &insn->dest, value);
  if (irs_returns_aggregate(callee)) {
    irs_mark_aggregate(e, &insn->dest);
  }
  e->global_epoch++;
  irs_after_call_memory(e, callee);
}

static void irs_call_opaque(IrsEnc *e, const IRInstruction *insn) {
  SmtCtx *ctx = e->ctx;
  const IRFunction *callee = irs_find_function(e->frame->program, insn->text);
  SmtTerm args[16];
  size_t used = 0;
  IRSmtFrame *f = e->frame;
  if (insn->argument_count > 16u) {
    irs_fail(e, "a call passes more than 16 arguments to", insn->text);
    return;
  }
  for (size_t i = 0; i < insn->argument_count; i++) {
    int size = 8, is_unsigned = 0;
    const char *type = callee && i < callee->parameter_count &&
                               callee->parameter_types
                           ? callee->parameter_types[i]
                           : NULL;
    if (type && !irs_parse_scalar(type, &size, &is_unsigned)) {
      continue;
    }
    args[used++] = ir_smt_narrow(ctx, irs_read(e, &insn->arguments[i]), size,
                                 is_unsigned);
  }
  if (e->failed) {
    return;
  }
  if (f->call_count == f->call_cap) {
    f->call_cap = f->call_cap ? f->call_cap * 2u : 16u;
    f->calls = realloc(f->calls, f->call_cap * sizeof(IRSmtCallSite));
  }
  IRSmtCallSite *site = &f->calls[f->call_count++];
  site->callee = insn->text;
  site->arg_count = used;
  memcpy(site->args, args, used * sizeof(SmtTerm));
  site->reach = smt_and(ctx, e->reach, smt_not(ctx, e->trap));
  if (insn->dest.kind != IR_OPERAND_NONE) {
    SmtFunc vf = ir_smt_value_func(ctx, insn->text, used);
    irs_write(e, &insn->dest, smt_apply(ctx, vf, (unsigned)used, args));
  }
}

static void irs_record_site(IrsEnc *e, SmtTerm reach, SmtTerm cond,
                            const SourceLocation *at, int kind) {
  IRSmtFrame *f = e->frame;
  if (f->prove_count == f->prove_cap) {
    f->prove_cap = f->prove_cap ? f->prove_cap * 2u : 8u;
    f->proves = realloc(f->proves, f->prove_cap * sizeof(IRSmtProveSite));
  }
  IRSmtProveSite *site = &f->proves[f->prove_count++];
  site->reach = reach;
  site->trap = e->trap;
  site->condition = cond;
  site->location = *at;
  site->kind = kind;
}

static void irs_step(IrsEnc *e, size_t pc);

static SmtTerm irs_eval_invariant(IrsEnc *e, size_t header) {
  SmtCtx *ctx = e->ctx;
  size_t marker = e->inv_marker[header];
  SmtTerm *saved_env = malloc((e->nvars ? e->nvars : 1u) * sizeof(SmtTerm));
  memcpy(saved_env, e->env, e->nvars * sizeof(SmtTerm));
  SmtTerm saved_reach = e->reach, saved_trap = e->trap;
  unsigned saved_epoch = e->global_epoch;
  IrsEdge *saved_edges = e->edges;
  size_t saved_count = e->nedges, saved_cap = e->edge_cap;
  e->edges = NULL;
  e->nedges = 0;
  e->edge_cap = 0;
  e->reach = smt_true(ctx);
  for (size_t pc = e->inv_start[header]; pc < marker && !e->failed; pc++) {
    irs_step(e, pc);
  }
  SmtTerm value = irs_nonzero(ctx, irs_read(e, &e->insns[marker].arguments[0]));
  for (size_t k = 0; k < e->nedges; k++) {
    free(e->edges[k].env);
  }
  free(e->edges);
  e->edges = saved_edges;
  e->nedges = saved_count;
  e->edge_cap = saved_cap;
  memcpy(e->env, saved_env, e->nvars * sizeof(SmtTerm));
  free(saved_env);
  e->reach = saved_reach;
  e->trap = saved_trap;
  e->global_epoch = saved_epoch;
  return value;
}

static void irs_find_invariants(IrsEnc *e) {
  e->inv_marker = calloc(e->count ? e->count : 1u, sizeof(size_t));
  e->inv_start = calloc(e->count ? e->count : 1u, sizeof(size_t));
  for (size_t h = 0; h < e->count; h++) {
    size_t end = e->loop_end[h];
    if (end <= h) {
      continue;
    }
    size_t marker = 0;
    for (size_t pc = h + 1; pc <= end; pc++) {
      const IRInstruction *insn = &e->insns[pc];
      if (insn->op == IR_OP_CALL && insn->text &&
          strcmp(insn->text, IR_SMT_INVARIANT_CALL) == 0 &&
          insn->argument_count == 1) {
        marker = pc;
        break;
      }
    }
    if (!marker) {
      continue;
    }
    size_t start = h + 1;
    for (size_t pc = h + 1; pc < marker; pc++) {
      const IRInstruction *insn = &e->insns[pc];
      if ((insn->op == IR_OP_BRANCH_ZERO || insn->op == IR_OP_BRANCH_EQ ||
           insn->op == IR_OP_JUMP) &&
          insn->text) {
        size_t target = irs_label(e, insn->text);
        if (target != (size_t)-1 && target > end) {
          start = pc + 1;
        }
      }
    }
    for (size_t pc = start; pc < marker; pc++) {
      const IRInstruction *insn = &e->insns[pc];
      if (insn->dest.kind == IR_OPERAND_SYMBOL || insn->op == IR_OP_STORE) {
        e->failed = 1;
        snprintf(e->why, sizeof(e->why),
                 "an invariant has to be the first statement of its loop's "
                 "body");
        return;
      }
    }
    e->inv_marker[h] = marker;
    e->inv_start[h] = start;
  }
}

static int irs_function_has_loop(const IRFunction *fn) {
  for (size_t pc = 0; pc < fn->instruction_count; pc++) {
    const IRInstruction *jump = &fn->instructions[pc];
    if ((jump->op != IR_OP_JUMP && jump->op != IR_OP_BRANCH_ZERO &&
         jump->op != IR_OP_BRANCH_EQ) ||
        !jump->text) {
      continue;
    }
    for (size_t at = 0; at <= pc; at++) {
      if (fn->instructions[at].op == IR_OP_LABEL &&
          fn->instructions[at].text &&
          strcmp(fn->instructions[at].text, jump->text) == 0) {
        return 1;
      }
    }
  }
  return 0;
}

static int irs_on_chain(const IrsEnc *e, const IRFunction *callee) {
  for (const IrsEnc *at = e; at; at = at->parent) {
    if (at->fn == callee ||
        (at->fn && at->fn->name && callee->name &&
         strcmp(at->fn->name, callee->name) == 0)) {
      return 1;
    }
  }
  return 0;
}

static void irs_call(IrsEnc *e, const IRInstruction *insn) {
  SmtCtx *ctx = e->ctx;
  if (insn->text && strcmp(insn->text, IR_SMT_INVARIANT_CALL) == 0) {
    return;
  }
  if (insn->text && strcmp(insn->text, IR_SMT_PROVE_CALL) == 0) {
    if (e->frame->record_proves && !e->prefix && insn->argument_count == 1) {
      SmtTerm cond = irs_nonzero(ctx, irs_read(e, &insn->arguments[0]));
      irs_record_site(e, e->reach, cond, &insn->location, IR_SMT_SITE_PROVE);
    }
    return;
  }
  if (irs_is_trap_call(insn->text)) {
    irs_trap(e, smt_true(ctx));
    e->reach = smt_false(ctx);
    return;
  }
  if (e->frame->opaque &&
      e->frame->opaque(e->frame->opaque_context, insn->text)) {
    irs_call_opaque(e, insn);
    return;
  }
  if (e->frame->uf_calls) {
    irs_call_uf(e, insn);
    return;
  }
  const IRFunction *callee = irs_find_function(e->frame->program, insn->text);
  if (!callee || callee->instruction_count == 0) {
    irs_call_external(e, insn);
    return;
  }
  if (e->frame->inline_depth >= IRS_MAX_INLINE_DEPTH ||
      irs_function_has_loop(callee) || irs_on_chain(e, callee)) {
    irs_call_external(e, insn);
    return;
  }
  if (callee->parameter_count != insn->argument_count) {
    irs_fail(e, "a call passes the wrong number of arguments to", insn->text);
    return;
  }
  SmtTerm args[16];
  if (insn->argument_count > 16u) {
    irs_fail(e, "a call passes more than 16 arguments to", insn->text);
    return;
  }
  for (size_t i = 0; i < insn->argument_count; i++) {
    args[i] = irs_read(e, &insn->arguments[i]);
  }
  IrsEnc sub;
  memset(&sub, 0, sizeof(sub));
  sub.frame = e->frame;
  sub.ctx = ctx;
  sub.fn = callee;
  sub.insns = callee->instructions;
  sub.count = callee->instruction_count;
  sub.params = args;
  sub.mem_in = e->env[e->mem_id];
  sub.ev_in = e->env[e->ev_id];
  sub.side = e->side;
  sub.parent = e;
  size_t ordinal = 0;
  for (const IRInstruction *at = e->insns; at < insn; at++) {
    ordinal += at->op == IR_OP_CALL && at->text &&
               strcmp(at->text, insn->text) == 0;
  }
  char prefix[160];
  snprintf(prefix, sizeof(prefix), "%s%s#%zu/", e->prefix ? e->prefix : "",
           callee->name, ordinal);
  sub.prefix = prefix;
  e->frame->inline_depth++;
  int ok = irs_run(&sub);
  e->frame->inline_depth--;
  if (!ok) {
    irs_fail(e, "a callee cannot be encoded:", sub.why);
  } else {
    irs_trap(e, sub.trap);
    irs_write(e, &insn->dest, sub.result);
    if (irs_returns_aggregate(callee)) {
      irs_mark_aggregate(e, &insn->dest);
    }
    e->env[e->mem_id] = sub.mem_out;
    e->env[e->ev_id] = sub.ev_out;
  }
  free(sub.vars);
  free(sub.buckets);
  free(sub.env);
  free(sub.loop_end);
  free(sub.block_label);
  for (size_t k = 0; k < sub.nedges; k++) {
    free(sub.edges[k].env);
  }
  free(sub.edges);
}

static size_t irs_lockstep_find(IrsEnc *e, const char *label) {
  IRSmtFrame *f = e->frame;
  if ((!f->lockstep && !f->infer) || e->prefix || !label) {
    return (size_t)-1;
  }
  for (size_t i = 0; i < f->loop_count; i++) {
    if (strcmp(f->loops[i].label, label) == 0) {
      return i;
    }
  }
  return (size_t)-1;
}

static const char *irs_loop_name(const IRSmtLoop *l, size_t i, unsigned side) {
  return side == 1u && l->renamed && l->renamed[i] ? l->renamed[i]
                                                   : l->names[i];
}

static void irs_lockstep_visit(IrsEnc *e, size_t loop, int back,
                               SmtTerm reach) {
  IRSmtFrame *f = e->frame;
  const IRSmtLoop *l = &f->loops[loop];
  if (f->visit_count == f->visit_cap) {
    f->visit_cap = f->visit_cap ? f->visit_cap * 2u : 16u;
    f->visits = realloc(f->visits, f->visit_cap * sizeof(IRSmtLoopVisit));
  }
  IRSmtLoopVisit *v = &f->visits[f->visit_count++];
  v->side = e->side;
  v->loop = loop;
  v->back = back;
  v->reach = smt_and(e->ctx, reach, smt_not(e->ctx, e->trap));
  v->memory = e->env[e->mem_id];
  v->values = calloc(l->name_count ? l->name_count : 1u, sizeof(SmtTerm));
  for (size_t i = 0; i < l->name_count; i++) {
    size_t id = irs_var_lookup(e, irs_loop_name(l, i, e->side), 0);
    if (id == (size_t)-1 || e->vars[id].slot || !e->vars[id].mentioned) {
      continue;
    }
    v->values[i] = irs_materialize(e, id, e->env[id]);
  }
}

static void irs_lockstep_havoc(IrsEnc *e, size_t loop) {
  SmtCtx *ctx = e->ctx;
  IRSmtLoop *l = &e->frame->loops[loop];
  char kind[200];
  snprintf(kind, sizeof(kind), "loop@%s", l->label);
  if (l->memory) {
    e->env[e->mem_id] =
        irs_shared_sorted(e, kind, "\x01memory", irs_memory_sort(ctx));
  }
  for (size_t i = 0; i < l->name_count; i++) {
    size_t id = irs_var_lookup(e, irs_loop_name(l, i, e->side), 0);
    if (id == (size_t)-1 || e->vars[id].slot || !e->vars[id].mentioned) {
      continue;
    }
    IrsVar *v = &e->vars[id];
    if (!v->declared && !v->param && !v->temp) {
      continue;
    }
    SmtTerm shared = irs_shared(e, kind, l->names[i]);
    e->env[id] = v->size > 0 && v->size < 8
                     ? ir_smt_narrow(ctx, shared, v->size, v->is_unsigned)
                     : shared;
    if (e->frame->infer) {
      if (!l->head) {
        l->head = calloc(l->name_count ? l->name_count : 1u, sizeof(SmtTerm));
      }
      l->head[i] = e->env[id];
    }
  }
}

static void irs_havoc_loop(IrsEnc *e, size_t header, size_t end) {
  SmtCtx *ctx = e->ctx;
  int calls = 0, stores = 0;
  for (size_t i = header; i <= end && i < e->count; i++) {
    if (e->insns[i].op == IR_OP_CALL && e->insns[i].text &&
        strcmp(e->insns[i].text, IR_SMT_PROVE_CALL) != 0 &&
        strcmp(e->insns[i].text, IR_SMT_INVARIANT_CALL) != 0 &&
        !irs_is_trap_call(e->insns[i].text)) {
      calls = 1;
    }
    stores |= e->insns[i].op == IR_OP_STORE;
    const IROperand *d = &e->insns[i].dest;
    if ((d->kind == IR_OPERAND_TEMP || d->kind == IR_OPERAND_SYMBOL) &&
        d->name) {
      IrsVar *dv = &e->vars[irs_var_lookup(e, d->name, 1)];
      stores |= dv->addressed ||
                (d->kind == IR_OPERAND_SYMBOL && !dv->declared && !dv->param);
    }
  }
  if (calls) {
    e->global_epoch++;
    e->env[e->ev_id] = smt_fresh(ctx, "loop:calls", irs_word(ctx));
  }
  if (calls || stores) {
    e->env[e->mem_id] = smt_fresh(ctx, "loop:memory", irs_memory_sort(ctx));
  }
  for (size_t i = header; i <= end && i < e->count; i++) {
    if (e->insns[i].op == IR_OP_STORE) {
      continue;
    }
    const IROperand *dest = &e->insns[i].dest;
    if ((dest->kind != IR_OPERAND_TEMP && dest->kind != IR_OPERAND_SYMBOL) ||
        !dest->name) {
      continue;
    }
    size_t id = irs_var_lookup(e, dest->name, 1);
    IrsVar *v = &e->vars[id];
    if (dest->kind == IR_OPERAND_SYMBOL && !v->declared && !v->param) {
      continue;
    }
    char prefix[160];
    snprintf(prefix, sizeof(prefix), "loop:%s", dest->name);
    SmtTerm fresh = smt_fresh(ctx, prefix, irs_word(ctx));
    e->env[id] = v->size > 0 && v->size < 8
                     ? ir_smt_narrow(ctx, fresh, v->size, v->is_unsigned)
                     : fresh;
  }
}

static void irs_step_label(IrsEnc *e, size_t pc, const IRInstruction *insn) {
  SmtCtx *ctx = e->ctx;
  irs_merge(e, pc);
  if (e->frame->havoc_loops && e->loop_end && e->loop_end[pc] > pc &&
      e->reach != smt_false(ctx)) {
    size_t marker = e->inv_marker ? e->inv_marker[pc] : 0;
    if (marker) {
      SmtTerm entry = irs_eval_invariant(e, pc);
      irs_record_site(e, e->reach, entry, &e->insns[marker].location,
                      IR_SMT_SITE_INVARIANT_ENTRY);
    }
    size_t loop = irs_lockstep_find(e, insn->text);
    if (loop != (size_t)-1) {
      irs_lockstep_visit(e, loop, 0, e->reach);
    }
    irs_havoc_loop(e, pc, e->loop_end[pc]);
    if (loop != (size_t)-1) {
      irs_lockstep_havoc(e, loop);
    }
    if (marker) {
      e->reach = smt_and(ctx, e->reach, irs_eval_invariant(e, pc));
    }
  }
  return;
}

static void irs_step_branch_eq(IrsEnc *e, size_t pc,
                               const IRInstruction *insn) {
  SmtCtx *ctx = e->ctx;
  int fa = irs_operand_float_bits(e, &insn->lhs);
  int fb = irs_operand_float_bits(e, &insn->rhs);
  SmtTerm eq;
  if (fa || fb) {
    if ((fa && fb && fa != fb)) {
      irs_fail(e, "a branch compares floats of two widths", NULL);
      return;
    }
    int bits = fa ? fa : fb;
    unsigned w = (unsigned)bits;
    eq = smt_fp_eq(
        ctx, bits == 32 ? 8 : 11, bits == 32 ? 24 : 53,
        smt_extract(ctx, irs_read_float(e, &insn->lhs, bits), w - 1u, 0),
        smt_extract(ctx, irs_read_float(e, &insn->rhs, bits), w - 1u, 0));
  } else {
    eq = smt_eq(ctx, irs_read(e, &insn->lhs), irs_read(e, &insn->rhs));
  }
  irs_edge(e, pc, insn->text, eq);
  e->reach = smt_and(ctx, e->reach, smt_not(ctx, eq));
  return;
}

static void irs_step_declare_local(IrsEnc *e, const IRInstruction *insn) {
  if (!insn->dest.name) {
    irs_fail(e, "a local has no name", NULL);
    return;
  }
  size_t id = irs_var_lookup(e, insn->dest.name, 1);
  int size, is_unsigned;
  int float_bits = irs_float_bits_of_type(insn->text);
  e->vars[id].fp = float_bits;
  if (float_bits) {
    size = float_bits / 8;
    is_unsigned = 1;
  } else if (!irs_parse_scalar(insn->text, &size, &is_unsigned)) {
    uint64_t bytes = irs_aggregate_size(insn);
    if (!bytes) {
      irs_fail(e, "it declares a local of type", insn->text);
      return;
    }
    SmtTerm base =
        irs_region(e, insn->dest.name, bytes, !e->vars[id].escaped);
    e->vars[id].addr = base;
    e->vars[id].region_size = bytes;
    e->vars[id].size = 8;
    e->vars[id].is_unsigned = 1;
    e->env[id] = base;
    return;
  }
  e->vars[id].size = size;
  e->vars[id].is_unsigned = is_unsigned;
  if (e->vars[id].addressed) {
    e->vars[id].addr =
        irs_region(e, insn->dest.name, (uint64_t)size, !e->vars[id].escaped);
    e->vars[id].region_size = (uint64_t)size;
    e->vars[id].slot = 1;
    return;
  }
  e->env[id] = irs_shared(e, "undefined", insn->dest.name);
  return;
}

static void irs_step_assign(IrsEnc *e, const IRInstruction *insn) {
  IrsVar *d = (insn->dest.kind == IR_OPERAND_TEMP ||
               insn->dest.kind == IR_OPERAND_SYMBOL) &&
                      insn->dest.name
                  ? &e->vars[irs_var_lookup(e, insn->dest.name, 1)]
                  : NULL;
  if (d && ((d->addr && !d->slot) || (d->param && d->aggregate))) {
    SmtTerm base =
        d->addr ? d->addr : e->env[irs_var_lookup(e, insn->dest.name, 1)];
    SmtTerm source = irs_read(e, &insn->lhs);
    if (irs_holds_aggregate(e, &insn->lhs) || d->region_size > 8u) {
      irs_copy_bytes(e, base, source, (long long)d->region_size);
    } else {
      irs_store_bytes(e, base, (int)d->region_size, source);
    }
    return;
  }
  if (d && irs_holds_aggregate(e, &insn->lhs)) {
    d->aggregate = 1;
  }
  irs_write(e, &insn->dest,
            d && d->fp ? irs_read_float(e, &insn->lhs, d->fp)
                       : irs_read(e, &insn->lhs));
  if (d && !d->fp) {
    irs_mark_fp(e, &insn->dest, irs_operand_float_bits(e, &insn->lhs));
  }
  return;
}

static void irs_step_binary(IrsEnc *e, const IRInstruction *insn) {
  SmtCtx *ctx = e->ctx;
  if (!insn->text) {
    irs_fail(e, "a binary operation has no operator", NULL);
    return;
  }
  if (insn->is_float) {
    int bits = insn->float_bits == 32 ? 32 : 64;
    SmtTerm v = irs_float_binary(e, insn->text, bits,
                                 irs_read_float(e, &insn->lhs, bits),
                                 irs_read_float(e, &insn->rhs, bits));
    if (v) {
      irs_write(e, &insn->dest, v);
      if (strchr("+-*/", insn->text[0]) && insn->text[1] == '\0') {
        irs_mark_fp(e, &insn->dest, bits);
      }
    }
    return;
  }
  SmtTerm a = irs_read(e, &insn->lhs), b = irs_read(e, &insn->rhs);
  SmtTerm trap;
  SmtTerm v = ir_smt_binary(ctx, insn->text, insn->is_unsigned, a, b, &trap);
  if (!v) {
    irs_fail(e, "it uses the operator", insn->text);
    return;
  }
  irs_trap(e, trap);
  irs_write(e, &insn->dest, v);
  return;
}

static void irs_step_unary(IrsEnc *e, const IRInstruction *insn) {
  SmtCtx *ctx = e->ctx;
  if (!insn->text) {
    irs_fail(e, "a unary operation has no operator", NULL);
    return;
  }
  if (strcmp(insn->text, "f32bits") == 0 ||
      (strcmp(insn->text, "bitsf") == 0 && insn->float_bits == 32)) {
    SmtTerm a = irs_read_float(e, &insn->lhs, 32);
    irs_write(e, &insn->dest,
              irs_widen_float(ctx, smt_extract(ctx, a, 31, 0)));
    if (strcmp(insn->text, "bitsf") == 0) {
      irs_mark_fp(e, &insn->dest, 32);
    }
    return;
  }
  if (strcmp(insn->text, "f64bits") == 0 ||
      strcmp(insn->text, "bitsf") == 0) {
    irs_write(e, &insn->dest, irs_read_float(e, &insn->lhs, 64));
    if (strcmp(insn->text, "bitsf") == 0) {
      irs_mark_fp(e, &insn->dest, 64);
    }
    return;
  }
  if (insn->is_float) {
    int bits = insn->float_bits == 32 ? 32 : 64;
    SmtTerm a = irs_read_float(e, &insn->lhs, bits);
    unsigned w = (unsigned)bits;
    SmtTerm narrow = smt_extract(ctx, a, w - 1u, 0);
    if (strcmp(insn->text, "-") == 0) {
      irs_write(
          e, &insn->dest,
          irs_widen_float(ctx, smt_fp_neg(ctx, bits == 32 ? 8 : 11,
                                          bits == 32 ? 24 : 53, narrow)));
    } else if (strcmp(insn->text, "+") == 0) {
      irs_write(e, &insn->dest, a);
    } else if (strcmp(insn->text, "sqrt") == 0 && e->frame->float_uf) {
      irs_write(e, &insn->dest,
                irs_widen_float(ctx, irs_float_uf(e, "sqrt", w, w, 1,
                                                  &narrow)));
    } else if (strcmp(insn->text, "sqrt") == 0) {
      e->frame->saw_float = 1;
      unsigned eb = bits == 32 ? 8 : 11, sb = bits == 32 ? 24 : 53;
      SmtTerm nan = irs_float_nan(e, "sqrt", bits, narrow, narrow);
      irs_write(e, &insn->dest,
                irs_widen_float(ctx, smt_fp_sqrt(ctx, eb, sb, narrow, nan)));
    } else {
      irs_fail(e, "it uses the float operator", insn->text);
    }
    irs_mark_fp(e, &insn->dest, bits);
    return;
  }
  SmtTerm a = irs_read(e, &insn->lhs), v;
  if (strcmp(insn->text, "-") == 0) {
    v = smt_mk1(ctx, SMT_K_BVNEG, a);
  } else if (strcmp(insn->text, "~") == 0) {
    v = smt_mk1(ctx, SMT_K_BVNOT, a);
  } else if (strcmp(insn->text, "!") == 0) {
    v = irs_bool_word(ctx, smt_eq(ctx, a, smt_bv_u64(ctx, 64, 0)));
  } else if (strcmp(insn->text, "+") == 0) {
    v = a;
  } else {
    irs_fail(e, "it uses the unary operator", insn->text);
    return;
  }
  irs_write(e, &insn->dest, v);
  return;
}

static void irs_step_cast(IrsEnc *e, const IRInstruction *insn) {
  SmtCtx *ctx = e->ctx;
  const char *type = insn->text ? insn->text : "";
  size_t len = strlen(type);
  int size, is_unsigned;
  int target_bits = irs_float_bits_of_type(type);
  if (insn->is_float) {
    int bits = insn->float_bits == 32 ? 32 : 64;
    SmtTerm a = irs_read_float(e, &insn->lhs, bits);
    SmtTerm v = irs_float_cast(e, a, bits, type, target_bits);
    if (v) {
      irs_write(e, &insn->dest, v);
      irs_mark_fp(e, &insn->dest, target_bits);
    }
    return;
  }
  SmtTerm a = irs_read(e, &insn->lhs);
  if (target_bits) {
    unsigned eb = target_bits == 32 ? 8 : 11,
             sb = target_bits == 32 ? 24 : 53;
    e->frame->saw_float = 1;
    SmtTerm v =
        e->frame->float_uf
            ? irs_float_uf(e, insn->is_unsigned ? "from_u" : "from_s",
                           smt_sort_width(ctx, smt_term_sort(ctx, a)),
                           (unsigned)target_bits, 1, &a)
            : smt_fp_from_int(ctx, eb, sb, a, !insn->is_unsigned);
    irs_write(e, &insn->dest, irs_widen_float(ctx, v));
    irs_mark_fp(e, &insn->dest, target_bits);
    return;
  }
  if ((len > 0 && type[len - 1] == '*') || strcmp(type, "cstring") == 0 ||
      strcmp(type, "rawptr") == 0 || strncmp(type, "fn(", 3) == 0) {
    irs_write(e, &insn->dest, a);
    return;
  }
  if (strcmp(type, "bool") == 0) {
    irs_write(e, &insn->dest, irs_bool_word(ctx, irs_nonzero(ctx, a)));
    return;
  }
  if (irs_parse_scalar(type, &size, &is_unsigned)) {
    irs_write(e, &insn->dest, ir_smt_narrow(ctx, a, size, is_unsigned));
    return;
  }
  if (insn->value_type && insn->value_type->kind == MTLC_TYPE_ENUM) {
    size_t s = insn->value_type->size;
    int bytes = (s == 1 || s == 2 || s == 8) ? (int)s : 4;
    irs_write(e, &insn->dest, ir_smt_narrow(ctx, a, bytes, 0));
    return;
  }
  irs_fail(e, "it casts to", type);
  return;
}

static void irs_step_select(IrsEnc *e, const IRInstruction *insn) {
  SmtCtx *ctx = e->ctx;
  SmtTerm truth;
  if (insn->text && insn->argument_count > 1) {
    int ok;
    if (irs_operand_float_bits(e, &insn->lhs) ||
        irs_operand_float_bits(e, &insn->arguments[1])) {
      irs_fail(e, "a select compares floats", NULL);
      return;
    }
    truth = irs_compare(ctx, insn->text, insn->is_unsigned,
                        irs_read(e, &insn->lhs),
                        irs_read(e, &insn->arguments[1]), &ok);
    if (!ok) {
      irs_fail(e, "a select compares with", insn->text);
      return;
    }
  } else {
    truth = irs_nonzero(ctx, irs_read(e, &insn->lhs));
  }
  if (insn->argument_count == 0) {
    irs_fail(e, "a select has no false value", NULL);
    return;
  }
  SmtTerm v = smt_ite(ctx, truth, irs_read(e, &insn->rhs),
                      irs_read(e, &insn->arguments[0]));
  irs_write(e, &insn->dest, v);
  int fp = irs_operand_float_bits(e, &insn->rhs);
  irs_mark_fp(e, &insn->dest,
              fp ? fp : irs_operand_float_bits(e, &insn->arguments[0]));
  return;
}

static void irs_step_load(IrsEnc *e, const IRInstruction *insn) {
  int size = irs_access_size(e, insn);
  if (!size) {
    return;
  }
  SmtTerm addr = irs_read(e, &insn->lhs);
  irs_trap(e, irs_access_trap(e, addr, size));
  if (insn->is_volatile) {
    SmtTerm read = smt_fresh(e->ctx, "volatile@read",
                             smt_bv_sort(e->ctx, (unsigned)size * 8u));
    unsigned extra = 64u - (unsigned)size * 8u;
    if (extra) {
      read = insn->is_unsigned || insn->is_float
                 ? smt_zext(e->ctx, read, extra)
                 : smt_sext(e->ctx, read, extra);
    }
    irs_write(e, &insn->dest, read);
  } else {
    irs_write(
        e, &insn->dest,
        irs_load_bytes(e, addr, size, insn->is_unsigned || insn->is_float));
  }
  if (insn->is_float) {
    irs_mark_fp(e, &insn->dest, size * 8);
  }
  return;
}

static void irs_step_store(IrsEnc *e, const IRInstruction *insn) {
  if (insn->rhs.kind == IR_OPERAND_INT && !insn->is_float &&
      (irs_holds_aggregate(e, &insn->lhs) ||
       (insn->rhs.int_value != 1 && insn->rhs.int_value != 2 &&
        insn->rhs.int_value != 4 && insn->rhs.int_value != 8))) {
    SmtTerm dst = irs_read(e, &insn->dest);
    SmtTerm src = irs_read(e, &insn->lhs);
    irs_copy_bytes(e, dst, src, insn->rhs.int_value);
    return;
  }
  int size = irs_access_size(e, insn);
  if (!size) {
    return;
  }
  SmtTerm addr = irs_read(e, &insn->dest);
  SmtTerm value = irs_read(e, &insn->lhs);
  irs_trap(e, irs_access_trap(e, addr, size));
  irs_store_bytes(e, addr, size, value);
  return;
}

static void irs_step_address_of(IrsEnc *e, const IRInstruction *insn) {
  if (insn->lhs.kind != IR_OPERAND_SYMBOL || !insn->lhs.name) {
    irs_fail(e, "it takes an address the encoder does not model", NULL);
    return;
  }
  size_t id = irs_var_lookup(e, insn->lhs.name, 1);
  IrsVar *v = &e->vars[id];
  if (v->slot) {
    irs_write(e, &insn->dest, v->addr);
    return;
  }
  if ((v->addr || (v->aggregate && v->param)) && e->env[id]) {
    irs_write(e, &insn->dest, e->env[id]);
    return;
  }
  if (!v->declared && !v->param) {
    int size, is_unsigned, fp;
    uint64_t bytes;
    if (irs_global_shape(e, insn->lhs.name, &size, &is_unsigned, &fp,
                         &bytes)) {
      irs_write(e, &insn->dest, irs_global_base(e, insn->lhs.name, bytes));
      return;
    }
  }
  irs_fail(e, "it takes the address of", insn->lhs.name);
  return;
}

static void irs_step(IrsEnc *e, size_t pc) {
  SmtCtx *ctx = e->ctx;
  const IRInstruction *insn = &e->insns[pc];
  if (insn->op == IR_OP_LABEL) {
    irs_step_label(e, pc, insn);
    return;
  }
  if (e->reach == smt_false(ctx) && insn->op != IR_OP_NOP) {
    return;
  }
  switch (insn->op) {
  case IR_OP_NOP:
  case IR_OP_PHI:
    return;
  case IR_OP_JUMP:
    irs_edge(e, pc, insn->text, smt_true(ctx));
    e->reach = smt_false(ctx);
    return;
  case IR_OP_BRANCH_ZERO: {
    SmtTerm v = irs_read(e, &insn->lhs);
    SmtTerm zero = smt_eq(ctx, v, smt_bv_u64(ctx, 64, 0));
    irs_edge(e, pc, insn->text, zero);
    e->reach = smt_and(ctx, e->reach, smt_not(ctx, zero));
    return;
  }
  case IR_OP_BRANCH_EQ:
    irs_step_branch_eq(e, pc, insn);
    return;
  case IR_OP_DECLARE_LOCAL:
    irs_step_declare_local(e, insn);
    return;
  case IR_OP_ASSIGN:
    if (insn->is_volatile && insn->lhs.kind == IR_OPERAND_SYMBOL &&
        (insn->dest.kind == IR_OPERAND_TEMP ||
         insn->dest.kind == IR_OPERAND_SYMBOL) &&
        !(insn->dest.name && insn->lhs.name &&
          strcmp(insn->dest.name, insn->lhs.name) == 0)) {
      irs_step_assign(e, insn);
      irs_write(e, &insn->dest, smt_fresh(ctx, "volatile@read", irs_word(ctx)));
      return;
    }
    irs_step_assign(e, insn);
    return;
  case IR_OP_BINARY:
    irs_step_binary(e, insn);
    return;
  case IR_OP_UNARY:
    irs_step_unary(e, insn);
    return;
  case IR_OP_CAST:
    irs_step_cast(e, insn);
    return;
  case IR_OP_SELECT:
    irs_step_select(e, insn);
    return;
  case IR_OP_RETURN: {
    SmtTerm v = insn->lhs.kind == IR_OPERAND_NONE ? smt_bv_u64(ctx, 64, 0)
                                                  : irs_read(e, &insn->lhs);
    e->result = smt_ite(ctx, e->reach, v, e->result);
    e->mem_out = smt_ite(ctx, e->reach, e->env[e->mem_id], e->mem_out);
    e->ev_out = smt_ite(ctx, e->reach, e->env[e->ev_id], e->ev_out);
    e->returned = smt_or(ctx, e->returned, e->reach);
    e->reach = smt_false(ctx);
    return;
  }
  case IR_OP_CALL:
    irs_call(e, insn);
    return;
  case IR_OP_LOAD:
    irs_step_load(e, insn);
    return;
  case IR_OP_STORE:
    irs_step_store(e, insn);
    return;
  case IR_OP_ADDRESS_OF:
    irs_step_address_of(e, insn);
    return;
  default:
    irs_fail(e, "it uses the instruction", ir_opcode_name(insn->op));
    return;
  }
}

static size_t irs_origin(IrsEnc *e, const IROperand *op) {
  if ((op->kind != IR_OPERAND_TEMP && op->kind != IR_OPERAND_SYMBOL) ||
      !op->name) {
    return 0;
  }
  return e->vars[irs_var_lookup(e, op->name, 1)].origin;
}

static int irs_is_region_decl(IrsEnc *e, const IROperand *op) {
  if ((op->kind != IR_OPERAND_TEMP && op->kind != IR_OPERAND_SYMBOL) ||
      !op->name) {
    return 0;
  }
  size_t id = irs_var_lookup(e, op->name, 1);
  return e->vars[id].origin == id + 1u;
}

static void irs_escape(IrsEnc *e, size_t origin) {
  if (origin) {
    e->vars[origin - 1u].escaped = 1;
  }
}

static int irs_flow(IrsEnc *e, const IROperand *dest, size_t origin) {
  if (!origin ||
      (dest->kind != IR_OPERAND_TEMP && dest->kind != IR_OPERAND_SYMBOL) ||
      !dest->name) {
    return 0;
  }
  IrsVar *d = &e->vars[irs_var_lookup(e, dest->name, 1)];
  if (d->origin == origin) {
    return 0;
  }
  if (d->origin) {
    irs_escape(e, d->origin);
    irs_escape(e, origin);
    return 0;
  }
  d->origin = origin;
  return 1;
}

static int irs_is_compare(const char *op) {
  static const char *const ops[] = {"==", "!=", "<", "<=", ">", ">="};
  for (size_t i = 0; op && i < sizeof(ops) / sizeof(ops[0]); i++) {
    if (strcmp(op, ops[i]) == 0) {
      return 1;
    }
  }
  return 0;
}

static void irs_find_escapes(IrsEnc *e) {
  for (size_t i = 0; i < e->count; i++) {
    const IRInstruction *insn = &e->insns[i];
    int size, is_unsigned;
    if (insn->op == IR_OP_ADDRESS_OF && insn->lhs.kind == IR_OPERAND_SYMBOL &&
        insn->lhs.name) {
      size_t id = irs_var_lookup(e, insn->lhs.name, 1);
      irs_flow(e, &insn->dest, id + 1u);
    } else if (insn->op == IR_OP_DECLARE_LOCAL && insn->dest.name &&
               !irs_parse_scalar(insn->text, &size, &is_unsigned)) {
      size_t id = irs_var_lookup(e, insn->dest.name, 1);
      e->vars[id].origin = id + 1u;
    }
  }
  int changed = 1;
  for (int round = 0; changed && round < 8; round++) {
    changed = 0;
    for (size_t i = 0; i < e->count; i++) {
      const IRInstruction *insn = &e->insns[i];
      switch (insn->op) {
      case IR_OP_ASSIGN:
      case IR_OP_CAST:
        if (irs_is_region_decl(e, &insn->dest)) {
          break;
        }
        changed |= irs_flow(e, &insn->dest, irs_origin(e, &insn->lhs));
        break;
      case IR_OP_BINARY:
        if (insn->text &&
            (strcmp(insn->text, "+") == 0 || strcmp(insn->text, "-") == 0)) {
          size_t a = irs_origin(e, &insn->lhs), b = irs_origin(e, &insn->rhs);
          if (a && b) {
            irs_escape(e, a);
            irs_escape(e, b);
          }
          changed |= irs_flow(e, &insn->dest, a ? a : b);
        }
        break;
      case IR_OP_SELECT:
        changed |= irs_flow(e, &insn->dest, irs_origin(e, &insn->rhs));
        if (insn->argument_count) {
          changed |=
              irs_flow(e, &insn->dest, irs_origin(e, &insn->arguments[0]));
        }
        break;
      default:
        break;
      }
    }
  }
  for (size_t i = 0; i < e->count; i++) {
    const IRInstruction *insn = &e->insns[i];
    if (insn->dest.kind == IR_OPERAND_SYMBOL && insn->dest.name &&
        insn->op != IR_OP_STORE && insn->op != IR_OP_DECLARE_LOCAL) {
      IrsVar *d = &e->vars[irs_var_lookup(e, insn->dest.name, 1)];
      if (!d->declared && !d->param) {
        irs_escape(e, irs_origin(e, &insn->lhs));
        irs_escape(e, irs_origin(e, &insn->rhs));
        for (size_t a = 0; a < insn->argument_count; a++) {
          irs_escape(e, irs_origin(e, &insn->arguments[a]));
        }
      }
    }
    switch (insn->op) {
    case IR_OP_ADDRESS_OF: {
      size_t held = irs_origin(e, &insn->lhs);
      if (held && insn->lhs.name &&
          held != irs_var_lookup(e, insn->lhs.name, 1) + 1u) {
        irs_escape(e, held);
      }
      break;
    }
    case IR_OP_LOAD:
    case IR_OP_DECLARE_LOCAL:
    case IR_OP_ASSIGN:
    case IR_OP_CAST:
    case IR_OP_BRANCH_ZERO:
    case IR_OP_BRANCH_EQ:
    case IR_OP_LABEL:
    case IR_OP_JUMP:
    case IR_OP_NOP:
      break;
    case IR_OP_STORE:
      if (insn->rhs.kind == IR_OPERAND_INT &&
          (irs_is_region_decl(e, &insn->lhs) ||
           (insn->rhs.int_value != 1 && insn->rhs.int_value != 2 &&
            insn->rhs.int_value != 4 && insn->rhs.int_value != 8))) {
        break;
      }
      irs_escape(e, irs_origin(e, &insn->lhs));
      break;
    case IR_OP_BINARY:
      if (!insn->text ||
          (strcmp(insn->text, "+") != 0 && strcmp(insn->text, "-") != 0 &&
           !irs_is_compare(insn->text))) {
        irs_escape(e, irs_origin(e, &insn->lhs));
        irs_escape(e, irs_origin(e, &insn->rhs));
      }
      break;
    case IR_OP_SELECT:
      break;
    case IR_OP_CALL:
      if (insn->text && (strcmp(insn->text, IR_SMT_PROVE_CALL) == 0 ||
                         strcmp(insn->text, IR_SMT_INVARIANT_CALL) == 0)) {
        break;
      }
      for (size_t a = 0; a < insn->argument_count; a++) {
        irs_escape(e, irs_origin(e, &insn->arguments[a]));
      }
      break;
    default:
      irs_escape(e, irs_origin(e, &insn->dest));
      irs_escape(e, irs_origin(e, &insn->lhs));
      irs_escape(e, irs_origin(e, &insn->rhs));
      for (size_t a = 0; a < insn->argument_count; a++) {
        irs_escape(e, irs_origin(e, &insn->arguments[a]));
      }
      break;
    }
  }
}

static int irs_run(IrsEnc *e) {
  SmtCtx *ctx = e->ctx;
  const IRFunction *fn = e->fn;
  for (size_t i = 0; i < fn->parameter_count; i++) {
    if (!fn->parameter_names[i]) {
      irs_fail(e, "a parameter has no name", NULL);
      return 0;
    }
    size_t id = irs_var_lookup(e, fn->parameter_names[i], 1);
    int size = 8, is_unsigned = 0;
    const char *type = fn->parameter_types ? fn->parameter_types[i] : NULL;
    e->vars[id].fp = irs_float_bits_of_type(type);
    if (e->vars[id].fp) {
      size = e->vars[id].fp / 8;
      is_unsigned = 1;
    } else if (type && !irs_parse_scalar(type, &size, &is_unsigned)) {
      const MtlcType *pt = e->frame->program
                               ? ir_program_lookup_type(e->frame->program, type)
                               : NULL;
      int is_string = strcmp(type, "string") == 0;
      if (!is_string &&
          (!pt || pt->size == 0 ||
           (pt->kind != MTLC_TYPE_STRUCT && pt->kind != MTLC_TYPE_ARRAY &&
            pt->kind != MTLC_TYPE_TAGGED_ENUM))) {
        irs_fail(e, "a parameter has type", type);
        return 0;
      }
      size = 8;
      is_unsigned = 1;
      e->vars[id].aggregate = 1;
      e->vars[id].region_size = is_string ? 16u : (uint64_t)pt->size;
    }
    e->vars[id].param = 1;
    e->vars[id].size = size;
    e->vars[id].is_unsigned = is_unsigned;
  }
  for (size_t i = 0; i < e->count; i++) {
    const IRInstruction *insn = &e->insns[i];
    irs_note_operand(e, &insn->dest);
    irs_note_operand(e, &insn->lhs);
    irs_note_operand(e, &insn->rhs);
    for (size_t a = 0; a < insn->argument_count; a++) {
      irs_note_operand(e, &insn->arguments[a]);
    }
    if (insn->op == IR_OP_DECLARE_LOCAL && insn->dest.name) {
      e->vars[irs_var_lookup(e, insn->dest.name, 1)].declared = 1;
    }
    if (insn->op == IR_OP_ADDRESS_OF && insn->lhs.kind == IR_OPERAND_SYMBOL &&
        insn->lhs.name) {
      e->vars[irs_var_lookup(e, insn->lhs.name, 1)].addressed = 1;
    }
  }
  if (!e->frame->assume) {
    e->frame->assume = smt_true(ctx);
  }
  irs_find_escapes(e);
  e->mem_id = irs_var_lookup(e, "\x01memory", 1);
  e->vars[e->mem_id].declared = 1;
  e->ev_id = irs_var_lookup(e, "\x01events", 1);
  e->vars[e->ev_id].declared = 1;
  e->env = calloc(e->nvars ? e->nvars : 1u, sizeof(SmtTerm));
  e->block_label = calloc(e->count ? e->count : 1u, sizeof(char *));
  const char *current_label = NULL;
  for (size_t i = 0; i < e->count; i++) {
    const IRInstruction *insn = &e->insns[i];
    if (insn->op == IR_OP_LABEL) {
      current_label = insn->text;
    } else if (i > 0 && (e->insns[i - 1u].op == IR_OP_JUMP ||
                         e->insns[i - 1u].op == IR_OP_BRANCH_ZERO ||
                         e->insns[i - 1u].op == IR_OP_BRANCH_EQ ||
                         e->insns[i - 1u].op == IR_OP_RETURN)) {
      current_label = NULL;
    }
    e->block_label[i] = current_label;
  }
  e->env[e->mem_id] =
      e->mem_in ? e->mem_in
                : irs_shared_sorted(e, "memory", "", irs_memory_sort(ctx));
  e->mem_out = e->env[e->mem_id];
  e->env[e->ev_id] = e->ev_in ? e->ev_in : smt_bv_u64(ctx, 64, 0);
  e->ev_out = e->env[e->ev_id];
  if (e->frame->havoc_loops && !e->prefix) {
    e->loop_end = calloc(e->count ? e->count : 1u, sizeof(size_t));
    for (size_t pc = 0; pc < e->count; pc++) {
      const IRInstruction *insn = &e->insns[pc];
      if ((insn->op != IR_OP_JUMP && insn->op != IR_OP_BRANCH_ZERO &&
           insn->op != IR_OP_BRANCH_EQ) ||
          !insn->text) {
        continue;
      }
      size_t target = irs_label(e, insn->text);
      if (target != (size_t)-1 && target <= pc && e->loop_end[target] < pc) {
        e->loop_end[target] = pc;
      }
    }
    if (e->frame->record_proves) {
      irs_find_invariants(e);
    }
  }
  for (size_t i = 0; i < fn->parameter_count; i++) {
    size_t id = irs_var_lookup(e, fn->parameter_names[i], 0);
    e->env[id] = ir_smt_narrow(ctx, e->params[i], e->vars[id].size,
                               e->vars[id].is_unsigned);
    if (e->vars[id].addressed && !e->vars[id].aggregate) {
      e->vars[id].addr =
          irs_region(e, fn->parameter_names[i], (uint64_t)e->vars[id].size,
                     !e->vars[id].escaped);
      e->vars[id].region_size = (uint64_t)e->vars[id].size;
      irs_store_bytes(e, e->vars[id].addr, e->vars[id].size, e->env[id]);
      e->vars[id].slot = 1;
      e->env[id] = 0;
    }
  }
  e->reach = smt_true(ctx);
  e->result = smt_bv_u64(ctx, 64, 0);
  e->trap = smt_false(ctx);
  e->returned = smt_false(ctx);
  for (size_t pc = 0; pc < e->count && !e->failed; pc++) {
    irs_step(e, pc);
    const char *err;
    if (smt_ctx_error(ctx, &err)) {
      irs_fail(e, "the encoder built an ill-sorted term:", err);
    }
  }
  if (!e->failed && e->nedges) {
    irs_fail(e, "a jump never reaches its label", NULL);
  }
  if (!e->failed) {
    e->mem_out = smt_ite(ctx, e->reach, e->env[e->mem_id], e->mem_out);
    e->ev_out = smt_ite(ctx, e->reach, e->env[e->ev_id], e->ev_out);
    e->returned = smt_or(ctx, e->returned, e->reach);
  }
  return !e->failed;
}

void ir_smt_frame_init(IRSmtFrame *frame, SmtCtx *ctx, const IRFunction *fn,
                       const IRProgram *program) {
  memset(frame, 0, sizeof(*frame));
  frame->ctx = ctx;
  frame->program = program;
  frame->param_count = fn ? fn->parameter_count : 0;
  frame->params =
      calloc(frame->param_count ? frame->param_count : 1u, sizeof(SmtTerm));
  for (size_t i = 0; i < frame->param_count; i++) {
    char name[160];
    snprintf(name, sizeof(name), "%s",
             fn->parameter_names[i] ? fn->parameter_names[i] : "p");
    frame->params[i] = smt_var(ctx, name, smt_bv_sort(ctx, 64));
  }
}

void ir_smt_frame_free(IRSmtFrame *frame) {
  for (size_t i = 0; i < frame->shared_count; i++) {
    mettle_free_string((char *)frame->shared[i].name);
  }
  free(frame->shared);
  free(frame->shared_buckets);
  free(frame->params);
  free(frame->calls);
  free(frame->proves);
  free(frame->region_base);
  free(frame->region_size);
  free(frame->region_private);
  free(frame->region_global);
  free(frame->access_addr);
  free(frame->access_size);
  free(frame->foreign);
  for (size_t i = 0; i < frame->loop_count; i++) {
    free(frame->loops[i].names);
    free(frame->loops[i].renamed);
    free(frame->loops[i].sides);
    free(frame->loops[i].head);
  }
  free(frame->loops);
  for (size_t i = 0; i < frame->visit_count; i++) {
    free(frame->visits[i].values);
  }
  free(frame->visits);
  free(frame->events);
  free(frame->literal_text);
  free(frame->literal_length);
  memset(frame, 0, sizeof(*frame));
}

int ir_smt_encode(IRSmtFrame *frame, const IRFunction *fn,
                  const IRInstruction *insns, size_t count, IRSmtOutcome *out) {
  IrsEnc e;
  memset(&e, 0, sizeof(e));
  e.frame = frame;
  e.ctx = frame->ctx;
  e.fn = fn;
  e.insns = insns;
  e.count = count;
  e.params = frame->params;
  e.side = frame->encode_index++;
  int ok = irs_run(&e);
  out->result = e.result;
  out->trap = e.trap;
  out->returned = e.returned;
  out->memory = e.mem_out;
  out->events = e.ev_out;
  snprintf(out->why, sizeof(out->why), "%s", e.why);
  free(e.vars);
  free(e.buckets);
  free(e.env);
  free(e.loop_end);
  free(e.block_label);
  free(e.inv_marker);
  free(e.inv_start);
  for (size_t k = 0; k < e.nedges; k++) {
    free(e.edges[k].env);
  }
  free(e.edges);
  return ok;
}

static size_t irs_label_in(const IRInstruction *insns, size_t count,
                           const char *name) {
  for (size_t i = 0; name && i < count; i++) {
    if (insns[i].op == IR_OP_LABEL && insns[i].text &&
        strcmp(insns[i].text, name) == 0) {
      return i;
    }
  }
  return (size_t)-1;
}

static void irs_loop_add_name(IRSmtLoop *l, const char *name, unsigned side) {
  for (size_t i = 0; i < l->name_count; i++) {
    if (strcmp(l->names[i], name) == 0) {
      l->sides[i] |= (unsigned char)(1u << side);
      return;
    }
  }
  l->names = realloc(l->names, (l->name_count + 1u) * sizeof(char *));
  l->sides = realloc(l->sides, l->name_count + 1u);
  l->sides[l->name_count] = (unsigned char)(1u << side);
  l->names[l->name_count++] = name;
}

static size_t irs_ssa_stem(const char *name) {
  size_t n = strlen(name);
  size_t d = n;
  while (d > 0 && name[d - 1u] >= '0' && name[d - 1u] <= '9') {
    d--;
  }
  if (d == n || d < 6u || strncmp(name + d - 5u, "__ssa", 5) != 0) {
    return n;
  }
  return d - 5u;
}

static int irs_same_stem(const char *a, const char *b) {
  size_t na = irs_ssa_stem(a), nb = irs_ssa_stem(b);
  return na == nb && strncmp(a, b, na) == 0;
}

static size_t irs_unique_stem(const IRSmtLoop *l, const char *name,
                              unsigned char sides) {
  size_t found = (size_t)-1;
  for (size_t i = 0; i < l->name_count; i++) {
    if (l->sides[i] == sides && irs_same_stem(l->names[i], name)) {
      if (found != (size_t)-1) {
        return (size_t)-2;
      }
      found = i;
    }
  }
  return found;
}

static void irs_pair_renamed(IRSmtLoop *l) {
  for (size_t j = 0; j < l->name_count; j++) {
    if (l->sides[j] != 2u) {
      continue;
    }
    size_t i = irs_unique_stem(l, l->names[j], 1u);
    if (i >= (size_t)-2 || irs_unique_stem(l, l->names[i], 2u) != j) {
      continue;
    }
    if (!l->renamed) {
      l->renamed = calloc(l->name_count, sizeof(char *));
    }
    l->renamed[i] = l->names[j];
    l->sides[i] = 3u;
    l->name_count--;
    l->names[j] = l->names[l->name_count];
    l->sides[j] = l->sides[l->name_count];
    l->renamed[j] = l->renamed[l->name_count];
    j--;
  }
}

typedef struct {
  const char *key;
  int taken;
  int declared;
  size_t label;
  size_t last_jump;
  size_t *reads;
  size_t read_count;
  size_t read_cap;
} IrsNameInfo;

typedef struct {
  IrsNameInfo *items;
  size_t cap;
} IrsNames;

static void irs_names_init(IrsNames *t, size_t expected) {
  t->cap = 16;
  while (t->cap < expected * 2u + 16u) {
    t->cap *= 2u;
  }
  t->items = calloc(t->cap, sizeof(IrsNameInfo));
}

static void irs_names_free(IrsNames *t) {
  for (size_t i = 0; i < t->cap; i++) {
    free(t->items[i].reads);
  }
  free(t->items);
}

static IrsNameInfo *irs_names_find(IrsNames *t, const char *key, int add) {
  size_t slot = mettle_fnv1a_hash(key) & (t->cap - 1u);
  while (t->items[slot].key) {
    if (strcmp(t->items[slot].key, key) == 0) {
      return &t->items[slot];
    }
    slot = (slot + 1u) & (t->cap - 1u);
  }
  if (!add) {
    return NULL;
  }
  t->items[slot].key = key;
  t->items[slot].label = (size_t)-1;
  return &t->items[slot];
}

static IrsNameInfo *irs_names_operand_info(IrsNames *t, const IROperand *op) {
  if ((op->kind != IR_OPERAND_TEMP && op->kind != IR_OPERAND_SYMBOL) ||
      !op->name) {
    return NULL;
  }
  return irs_names_find(t, op->name, 1);
}

static void irs_note_read(IrsNames *t, const IROperand *op, size_t pc) {
  IrsNameInfo *info = irs_names_operand_info(t, op);
  if (!info || (info->read_count && info->reads[info->read_count - 1u] == pc)) {
    return;
  }
  if (info->read_count == info->read_cap) {
    info->read_cap = info->read_cap ? info->read_cap * 2u : 8u;
    info->reads = realloc(info->reads, info->read_cap * sizeof(size_t));
  }
  info->reads[info->read_count++] = pc;
}

static int irs_is_jump(const IRInstruction *insn) {
  return (insn->op == IR_OP_JUMP || insn->op == IR_OP_BRANCH_ZERO ||
          insn->op == IR_OP_BRANCH_EQ) &&
         insn->text;
}

static void irs_index_function(IrsNames *names, IrsNames *labels,
                               const IRInstruction *insns, size_t count) {
  size_t operands = 0;
  for (size_t pc = 0; pc < count; pc++) {
    operands += 3u + insns[pc].argument_count;
  }
  irs_names_init(names, operands);
  irs_names_init(labels, count);
  for (size_t pc = 0; pc < count; pc++) {
    const IRInstruction *insn = &insns[pc];
    irs_note_read(names, &insn->lhs, pc);
    irs_note_read(names, &insn->rhs, pc);
    if (insn->op == IR_OP_STORE) {
      irs_note_read(names, &insn->dest, pc);
    }
    for (size_t a = 0; a < insn->argument_count; a++) {
      irs_note_read(names, &insn->arguments[a], pc);
    }
    if (insn->op == IR_OP_ADDRESS_OF) {
      IrsNameInfo *info = irs_names_operand_info(names, &insn->lhs);
      if (info) {
        info->taken = 1;
      }
    }
    if (insn->op == IR_OP_DECLARE_LOCAL) {
      IrsNameInfo *info = irs_names_operand_info(names, &insn->dest);
      if (info) {
        info->declared = 1;
      }
    }
    if (insn->op == IR_OP_LABEL && insn->text) {
      IrsNameInfo *info = irs_names_find(labels, insn->text, 1);
      if (info->label == (size_t)-1) {
        info->label = pc;
      }
    }
    if (irs_is_jump(insn)) {
      irs_names_find(labels, insn->text, 1)->last_jump = pc;
    }
  }
}

static int irs_read_between(const IrsNameInfo *info, size_t lo, size_t hi) {
  size_t a = 0, b = info->read_count;
  while (a < b) {
    size_t mid = (a + b) / 2u;
    if (info->reads[mid] < lo) {
      a = mid + 1u;
    } else {
      b = mid;
    }
  }
  return a < info->read_count && info->reads[a] <= hi;
}

static int irs_read_after(const IrsNameInfo *info, size_t pc) {
  return info->read_count && info->reads[info->read_count - 1u] > pc;
}

static IRSmtLoop *irs_loop_for(IRSmtFrame *f, const char *label) {
  size_t li = 0;
  while (li < f->loop_count && strcmp(f->loops[li].label, label) != 0) {
    li++;
  }
  if (li == f->loop_count) {
    f->loops = realloc(f->loops, (f->loop_count + 1u) * sizeof(IRSmtLoop));
    memset(&f->loops[li], 0, sizeof(IRSmtLoop));
    f->loops[li].label = label;
    f->loop_count++;
  }
  return &f->loops[li];
}

static int irs_touches_memory(const IRInstruction *insn) {
  return insn->op == IR_OP_STORE ||
         (insn->op == IR_OP_CALL && insn->text &&
          strcmp(insn->text, IR_SMT_PROVE_CALL) != 0 &&
          strcmp(insn->text, IR_SMT_INVARIANT_CALL) != 0 &&
          !irs_is_trap_call(insn->text));
}

static void irs_loop_scan(IRSmtLoop *l, IrsNames *names,
                          const IRInstruction *insns, size_t header,
                          size_t end, unsigned side) {
  for (size_t i = header; i <= end; i++) {
    const IRInstruction *insn = &insns[i];
    if (irs_touches_memory(insn)) {
      l->memory = 1;
    }
    const IROperand *d = &insn->dest;
    if (insn->op == IR_OP_STORE ||
        (d->kind != IR_OPERAND_TEMP && d->kind != IR_OPERAND_SYMBOL) ||
        !d->name) {
      continue;
    }
    IrsNameInfo *info = irs_names_find(names, d->name, 0);
    int taken = info && info->taken;
    int declared = d->kind == IR_OPERAND_TEMP || (info && info->declared);
    if (taken || !declared) {
      l->memory = 1;
    }
    if (info && (irs_read_between(info, header, i) ||
                 irs_read_after(info, end))) {
      irs_loop_add_name(l, d->name, side);
    }
  }
}

static int irs_collect_loops(IRSmtFrame *f, const IRInstruction *insns,
                             size_t count, unsigned side) {
  IrsNames names, labels;
  irs_index_function(&names, &labels, insns, count);
  int any = 0;
  for (size_t pc = 0; pc < count; pc++) {
    const IRInstruction *jump = &insns[pc];
    if (!irs_is_jump(jump)) {
      continue;
    }
    IrsNameInfo *target = irs_names_find(&labels, jump->text, 0);
    size_t header = target ? target->label : (size_t)-1;
    if (header == (size_t)-1 || header > pc) {
      continue;
    }
    any = 1;
    IRSmtLoop *l = irs_loop_for(f, jump->text);
    irs_loop_scan(l, &names, insns, header, target->last_jump, side);
  }
  irs_names_free(&names);
  irs_names_free(&labels);
  return any;
}

enum { IRS_GUARD_NONE, IRS_GUARD_PRIVATE, IRS_GUARD_FRAMES };

#define IRS_AGREE_LIMIT 1024u

typedef struct {
  SmtTerm *keys;
  SmtTerm *vals;
  size_t cap;
  size_t count;
} IrsTermMap;

static size_t irs_map_slot(const IrsTermMap *m, SmtTerm key) {
  size_t slot = ((size_t)key * 2654435761u) & (m->cap - 1u);
  while (m->keys[slot] && m->keys[slot] != key) {
    slot = (slot + 1u) & (m->cap - 1u);
  }
  return slot;
}

static SmtTerm irs_map_get(const IrsTermMap *m, SmtTerm key) {
  if (!m->cap) {
    return 0;
  }
  size_t slot = irs_map_slot(m, key);
  return m->keys[slot] ? m->vals[slot] : 0;
}

static void irs_map_put(IrsTermMap *m, SmtTerm key, SmtTerm value) {
  if ((m->count + 1u) * 2u > m->cap) {
    IrsTermMap grown = {NULL, NULL, m->cap ? m->cap * 2u : 64u, m->count};
    grown.keys = calloc(grown.cap, sizeof(SmtTerm));
    grown.vals = calloc(grown.cap, sizeof(SmtTerm));
    for (size_t i = 0; i < m->cap; i++) {
      if (m->keys[i]) {
        size_t slot = irs_map_slot(&grown, m->keys[i]);
        grown.keys[slot] = m->keys[i];
        grown.vals[slot] = m->vals[i];
      }
    }
    free(m->keys);
    free(m->vals);
    *m = grown;
  }
  size_t slot = irs_map_slot(m, key);
  if (!m->keys[slot]) {
    m->keys[slot] = key;
    m->count++;
  }
  m->vals[slot] = value;
}

static void irs_map_clear(IrsTermMap *m) {
  free(m->keys);
  free(m->vals);
  memset(m, 0, sizeof(*m));
}

static void irs_split_address(SmtCtx *ctx, SmtTerm addr, SmtTerm *base,
                              uint64_t *offset) {
  *base = addr;
  *offset = 0;
  if (smt_term_kind(ctx, addr) != SMT_K_BVADD ||
      smt_term_nargs(ctx, addr) != 2) {
    return;
  }
  SmtTerm x = smt_term_arg(ctx, addr, 0), y = smt_term_arg(ctx, addr, 1);
  uint64_t w[4];
  if (smt_term_is_const(ctx, y) && smt_term_const_words(ctx, y, w)) {
    *base = x;
    *offset = w[0];
  } else if (smt_term_is_const(ctx, x) && smt_term_const_words(ctx, x, w)) {
    *base = y;
    *offset = w[0];
  }
}

static int irs_addresses_apart(const IRSmtFrame *f, SmtCtx *ctx, SmtTerm a,
                               SmtTerm b) {
  SmtTerm ba, bb;
  uint64_t oa, ob;
  irs_split_address(ctx, a, &ba, &oa);
  irs_split_address(ctx, b, &bb, &ob);
  if (ba == bb) {
    return oa != ob;
  }
  size_t ra = irs_region_of(f, ctx, a, 1), rb = irs_region_of(f, ctx, b, 1);
  if (ra != (size_t)-1 && rb != (size_t)-1) {
    return ra != rb;
  }
  if (ra != (size_t)-1 && f->region_private[ra] && irs_is_foreign(f, b)) {
    return 1;
  }
  return rb != (size_t)-1 && f->region_private[rb] && irs_is_foreign(f, a);
}

typedef struct {
  const IRSmtFrame *f;
  SmtCtx *ctx;
  SmtTerm *addrs;
  size_t count;
  size_t cap;
  IrsTermMap seen;
  IrsTermMap known;
  int failed;
} IrsDomain;

static void irs_domain_walk(IrsDomain *d, SmtTerm mem) {
  SmtCtx *ctx = d->ctx;
  while (!d->failed && !irs_map_get(&d->seen, mem)) {
    irs_map_put(&d->seen, mem, mem);
    SmtKind kind = smt_term_kind(ctx, mem);
    if (kind == SMT_K_ITE) {
      irs_domain_walk(d, smt_term_arg(ctx, mem, 1));
      mem = smt_term_arg(ctx, mem, 2);
      continue;
    }
    if (kind != SMT_K_STORE) {
      d->failed = kind != SMT_K_VAR;
      return;
    }
    SmtTerm addr = smt_term_arg(ctx, mem, 1);
    if (!irs_map_get(&d->known, addr)) {
      if (d->count == IRS_AGREE_LIMIT) {
        d->failed = 1;
        return;
      }
      if (d->count == d->cap) {
        d->cap = d->cap ? d->cap * 2u : 64u;
        d->addrs = realloc(d->addrs, d->cap * sizeof(SmtTerm));
      }
      d->addrs[d->count++] = addr;
      irs_map_put(&d->known, addr, addr);
    }
    mem = smt_term_arg(ctx, mem, 0);
  }
}

static SmtTerm irs_skeleton(SmtCtx *ctx, IrsTermMap *memo, SmtTerm mem) {
  SmtTerm known = irs_map_get(memo, mem);
  if (known) {
    return known;
  }
  SmtTerm out = mem;
  SmtKind kind = smt_term_kind(ctx, mem);
  if (kind == SMT_K_STORE) {
    out = irs_skeleton(ctx, memo, smt_term_arg(ctx, mem, 0));
  } else if (kind == SMT_K_ITE) {
    out = smt_ite(ctx, smt_term_arg(ctx, mem, 0),
                  irs_skeleton(ctx, memo, smt_term_arg(ctx, mem, 1)),
                  irs_skeleton(ctx, memo, smt_term_arg(ctx, mem, 2)));
  }
  irs_map_put(memo, mem, out);
  return out;
}

static SmtTerm irs_value_at(IrsDomain *d, IrsTermMap *memo, SmtTerm mem,
                            SmtTerm addr) {
  SmtCtx *ctx = d->ctx;
  SmtTerm known = irs_map_get(memo, mem);
  if (known) {
    return known;
  }
  SmtTerm out;
  SmtKind kind = smt_term_kind(ctx, mem);
  if (kind == SMT_K_STORE) {
    SmtTerm at = smt_term_arg(ctx, mem, 1);
    SmtTerm value = smt_term_arg(ctx, mem, 2);
    SmtTerm rest = smt_term_arg(ctx, mem, 0);
    if (at == addr) {
      out = value;
    } else if (irs_addresses_apart(d->f, ctx, addr, at)) {
      out = irs_value_at(d, memo, rest, addr);
    } else {
      out = smt_ite(ctx, smt_eq(ctx, addr, at), value,
                    irs_value_at(d, memo, rest, addr));
    }
  } else if (kind == SMT_K_ITE) {
    out = smt_ite(ctx, smt_term_arg(ctx, mem, 0),
                  irs_value_at(d, memo, smt_term_arg(ctx, mem, 1), addr),
                  irs_value_at(d, memo, smt_term_arg(ctx, mem, 2), addr));
  } else {
    out = smt_select(ctx, mem, addr);
  }
  irs_map_put(memo, mem, out);
  return out;
}

static SmtTerm irs_outside_regions(const IRSmtFrame *f, SmtTerm k, int guard) {
  SmtCtx *ctx = f->ctx;
  SmtTerm outside = smt_true(ctx);
  for (size_t i = 0; i < f->region_count; i++) {
    int skip = guard == IRS_GUARD_PRIVATE ? !f->region_private[i]
                                          : f->region_global[i];
    if (skip) {
      continue;
    }
    SmtTerm base = f->region_base[i];
    SmtTerm last = smt_mk2(ctx, SMT_K_BVADD, base,
                           smt_bv_u64(ctx, 64, f->region_size[i] - 1u));
    outside = smt_and(ctx, outside,
                      smt_or(ctx, smt_mk2(ctx, SMT_K_BVULT, k, base),
                             smt_mk2(ctx, SMT_K_BVULT, last, k)));
  }
  return outside;
}

static SmtTerm irs_guard_at(const IRSmtFrame *f, SmtTerm addr, int guard) {
  SmtCtx *ctx = f->ctx;
  if (guard == IRS_GUARD_NONE) {
    return smt_true(ctx);
  }
  size_t r = irs_region_of(f, ctx, addr, 1);
  if (r == (size_t)-1) {
    return irs_outside_regions(f, addr, guard);
  }
  int inside = guard == IRS_GUARD_PRIVATE ? f->region_private[r]
                                          : !f->region_global[r];
  return inside ? smt_false(ctx) : smt_true(ctx);
}

#define IRS_LEAF_LIMIT 64u

static int irs_collect_leaves(SmtCtx *ctx, IrsTermMap *seen, SmtTerm skel,
                              SmtTerm *leaves, size_t *count) {
  if (irs_map_get(seen, skel)) {
    return 1;
  }
  irs_map_put(seen, skel, skel);
  SmtKind kind = smt_term_kind(ctx, skel);
  if (kind == SMT_K_ITE) {
    return irs_collect_leaves(ctx, seen, smt_term_arg(ctx, skel, 1), leaves,
                              count) &&
           irs_collect_leaves(ctx, seen, smt_term_arg(ctx, skel, 2), leaves,
                              count);
  }
  for (size_t i = 0; i < *count; i++) {
    if (leaves[i] == skel) {
      return 1;
    }
  }
  if (*count == IRS_LEAF_LIMIT) {
    return 0;
  }
  leaves[(*count)++] = skel;
  return 1;
}

static SmtTerm irs_selects_leaf(SmtCtx *ctx, IrsTermMap *memo, SmtTerm skel,
                                SmtTerm leaf) {
  if (smt_term_kind(ctx, skel) != SMT_K_ITE) {
    return skel == leaf ? smt_true(ctx) : smt_false(ctx);
  }
  SmtTerm known = irs_map_get(memo, skel);
  if (known) {
    return known;
  }
  SmtTerm c = smt_term_arg(ctx, skel, 0);
  SmtTerm out = smt_ite(ctx, c,
                        irs_selects_leaf(ctx, memo, smt_term_arg(ctx, skel, 1), leaf),
                        irs_selects_leaf(ctx, memo, smt_term_arg(ctx, skel, 2), leaf));
  irs_map_put(memo, skel, out);
  return out;
}

static SmtTerm irs_same_leaf(SmtCtx *ctx, SmtTerm s0, SmtTerm s1) {
  SmtTerm leaves[IRS_LEAF_LIMIT];
  size_t count = 0;
  IrsTermMap seen;
  memset(&seen, 0, sizeof(seen));
  int fits = irs_collect_leaves(ctx, &seen, s0, leaves, &count) &&
             irs_collect_leaves(ctx, &seen, s1, leaves, &count);
  irs_map_clear(&seen);
  if (!fits) {
    return 0;
  }
  SmtTerm same = smt_true(ctx);
  for (size_t i = 0; i < count; i++) {
    IrsTermMap memo;
    memset(&memo, 0, sizeof(memo));
    SmtTerm c0 = irs_selects_leaf(ctx, &memo, s0, leaves[i]);
    irs_map_clear(&memo);
    SmtTerm c1 = irs_selects_leaf(ctx, &memo, s1, leaves[i]);
    irs_map_clear(&memo);
    same = smt_and(ctx, same, smt_iff(ctx, c0, c1));
  }
  return same;
}

static SmtTerm irs_memories_agree(const IRSmtFrame *f, SmtTerm m0, SmtTerm m1,
                                  int guard) {
  SmtCtx *ctx = f->ctx;
  IrsDomain d;
  memset(&d, 0, sizeof(d));
  d.f = f;
  d.ctx = ctx;
  irs_domain_walk(&d, m0);
  irs_domain_walk(&d, m1);
  SmtTerm out = 0;
  IrsTermMap skel;
  memset(&skel, 0, sizeof(skel));
  SmtTerm s0 = d.failed ? 0 : irs_skeleton(ctx, &skel, m0);
  SmtTerm s1 = d.failed ? 0 : irs_skeleton(ctx, &skel, m1);
  SmtTerm same = d.failed ? 0
                 : s0 == s1 ? smt_true(ctx)
                            : irs_same_leaf(ctx, s0, s1);
  if (same) {
    out = same;
    for (size_t i = 0; i < d.count; i++) {
      IrsTermMap memo;
      memset(&memo, 0, sizeof(memo));
      SmtTerm v0 = irs_value_at(&d, &memo, m0, d.addrs[i]);
      SmtTerm v1 = irs_value_at(&d, &memo, m1, d.addrs[i]);
      irs_map_clear(&memo);
      out = smt_and(ctx, out,
                    smt_implies(ctx, irs_guard_at(f, d.addrs[i], guard),
                                smt_eq(ctx, v0, v1)));
    }
  }
  irs_map_clear(&skel);
  free(d.addrs);
  irs_map_clear(&d.seen);
  irs_map_clear(&d.known);
  return out;
}

static SmtTerm irs_memory_claim(const IRSmtFrame *f, SmtTerm m0, SmtTerm m1,
                                int guard) {
  SmtCtx *ctx = f->ctx;
  SmtTerm agree = irs_memories_agree(f, m0, m1, guard);
  if (agree) {
    return agree;
  }
  SmtTerm k = smt_fresh(ctx, "address", smt_bv_sort(ctx, 64));
  SmtTerm same = smt_eq(ctx, smt_select(ctx, m0, k), smt_select(ctx, m1, k));
  return guard == IRS_GUARD_NONE
             ? same
             : smt_implies(ctx, irs_outside_regions(f, k, guard), same);
}

static SmtTerm irs_lockstep_obligations(IRSmtFrame *f) {
  SmtCtx *ctx = f->ctx;
  SmtTerm all = smt_true(ctx);
  for (size_t li = 0; li < f->loop_count; li++) {
    const IRSmtLoop *l = &f->loops[li];
    for (int back = 0; back < 2; back++) {
      SmtTerm reach[2], mem[2];
      SmtTerm *vals[2];
      for (unsigned s = 0; s < 2; s++) {
        reach[s] = smt_false(ctx);
        mem[s] = 0;
        vals[s] = calloc(l->name_count ? l->name_count : 1u, sizeof(SmtTerm));
        for (size_t k = 0; k < f->visit_count; k++) {
          const IRSmtLoopVisit *v = &f->visits[k];
          if (v->side != s || v->loop != li || v->back != back) {
            continue;
          }
          mem[s] =
              mem[s] ? smt_ite(ctx, v->reach, v->memory, mem[s]) : v->memory;
          for (size_t i = 0; i < l->name_count; i++) {
            if (!v->values[i]) {
              continue;
            }
            vals[s][i] = vals[s][i]
                             ? smt_ite(ctx, v->reach, v->values[i], vals[s][i])
                             : v->values[i];
          }
          reach[s] = smt_or(ctx, reach[s], v->reach);
        }
      }
      SmtTerm same = smt_true(ctx);
      for (size_t i = 0; i < l->name_count; i++) {
        if (vals[0][i] && vals[1][i]) {
          same = smt_and(ctx, same, smt_eq(ctx, vals[0][i], vals[1][i]));
        }
      }
      if (mem[0] && mem[1] && mem[0] != mem[1]) {
        same = smt_and(ctx, same,
                       irs_memory_claim(f, mem[0], mem[1], IRS_GUARD_NONE));
      }
      all = smt_and(ctx, all,
                    smt_and(ctx, smt_iff(ctx, reach[0], reach[1]),
                            smt_implies(ctx, reach[0], same)));
      free(vals[0]);
      free(vals[1]);
    }
  }
  return all;
}

static SmtTerm irs_event_obligations(IRSmtFrame *f) {
  SmtCtx *ctx = f->ctx;
  SmtTerm all = smt_true(ctx);
  uint64_t top = 0;
  for (size_t i = 0; i < f->event_count; i++) {
    if (f->events[i].index + 1u > top) {
      top = f->events[i].index + 1u;
    }
  }
  const char *names[64];
  size_t name_count = 0;
  for (size_t i = 0; i < f->event_count; i++) {
    size_t n = 0;
    while (n < name_count && strcmp(names[n], f->events[i].callee) != 0) {
      n++;
    }
    if (n == name_count) {
      if (name_count == 64) {
        return smt_false(ctx);
      }
      names[name_count++] = f->events[i].callee;
    }
  }
  for (uint64_t index = 0; index < top; index++) {
    SmtTerm reach[2], mem[2], who[2], args[2][17];
    int seen[2] = {0, 0};
    for (unsigned s = 0; s < 2; s++) {
      reach[s] = smt_false(ctx);
      mem[s] = 0;
    }
    for (size_t i = 0; i < f->event_count; i++) {
      const IRSmtEvent *ev = &f->events[i];
      if (ev->index != index || ev->side > 1u) {
        continue;
      }
      size_t n = 0;
      while (strcmp(names[n], ev->callee) != 0) {
        n++;
      }
      SmtTerm id = smt_bv_u64(ctx, 16, n * 32u + ev->arg_count);
      SmtTerm padded[17];
      for (size_t a = 0; a < 17; a++) {
        padded[a] = a < ev->arg_count ? ev->args[a] : smt_bv_u64(ctx, 64, 0);
      }
      unsigned s = ev->side;
      if (!seen[s]) {
        mem[s] = ev->memory;
        who[s] = id;
        memcpy(args[s], padded, sizeof(padded));
        seen[s] = 1;
      } else {
        mem[s] = smt_ite(ctx, ev->reach, ev->memory, mem[s]);
        who[s] = smt_ite(ctx, ev->reach, id, who[s]);
        for (size_t a = 0; a < 17; a++) {
          args[s][a] = smt_ite(ctx, ev->reach, padded[a], args[s][a]);
        }
      }
      reach[s] = smt_or(ctx, reach[s], ev->reach);
    }
    if (!seen[0] || !seen[1]) {
      all = smt_and(ctx, all,
                    smt_not(ctx, seen[0] ? reach[0] : reach[1]));
      continue;
    }
    SmtTerm same = smt_eq(ctx, who[0], who[1]);
    for (size_t a = 0; a < 17; a++) {
      same = smt_and(ctx, same, smt_eq(ctx, args[0][a], args[1][a]));
    }
    if (mem[0] != mem[1]) {
      IrsMemo memo;
      memset(&memo, 0, sizeof(memo));
      SmtTerm outer0 = irs_strip_dead_stores(f, ctx, mem[0], &memo, 1);
      SmtTerm outer1 = irs_strip_dead_stores(f, ctx, mem[1], &memo, 1);
      free(memo.from);
      free(memo.to);
      same = smt_and(ctx, same,
                     irs_memory_claim(f, outer0, outer1, IRS_GUARD_PRIVATE));
    }
    all = smt_and(ctx, all,
                  smt_and(ctx, smt_iff(ctx, reach[0], reach[1]),
                          smt_implies(ctx, reach[0], same)));
  }
  return all;
}

void ir_smt_prepare_inference(IRSmtFrame *frame, const IRFunction *fn) {
  if (irs_collect_loops(frame, fn->instructions, fn->instruction_count, 0)) {
    frame->infer = 1;
  }
}

typedef struct {
  int op;
  size_t lhs;
  size_t rhs_name;
  SmtTerm rhs;
} IrsCandidate;

static SmtTerm irs_candidate_term(SmtCtx *ctx, const IrsCandidate *c,
                                  const SmtTerm *values) {
  SmtTerm a = values[c->lhs];
  SmtTerm b = c->rhs ? c->rhs : values[c->rhs_name];
  if (!a || !b) {
    return 0;
  }
  switch (c->op) {
  case 0:
    return smt_eq(ctx, a, b);
  case 1:
    return smt_mk2(ctx, SMT_K_BVSLE, a, b);
  case 2:
    return smt_mk2(ctx, SMT_K_BVSLE, b, a);
  case 3:
    return smt_mk2(ctx, SMT_K_BVULE, a, b);
  default:
    return smt_mk2(ctx, SMT_K_BVULE, b, a);
  }
}

static void irs_loop_constants(const IRFunction *fn, const char *label,
                               SmtCtx *ctx, SmtTerm *out, size_t *n,
                               size_t cap) {
  const IRInstruction *insns = fn->instructions;
  size_t count = fn->instruction_count;
  size_t header = irs_label_in(insns, count, label);
  if (header == (size_t)-1) {
    return;
  }
  size_t end = header;
  for (size_t pc = header; pc < count; pc++) {
    const IRInstruction *insn = &insns[pc];
    if ((insn->op == IR_OP_JUMP || insn->op == IR_OP_BRANCH_ZERO ||
         insn->op == IR_OP_BRANCH_EQ) &&
        insn->text && strcmp(insn->text, label) == 0) {
      end = pc;
    }
  }
  for (size_t pc = header; pc <= end && *n < cap; pc++) {
    const IROperand *ops[2] = {&insns[pc].lhs, &insns[pc].rhs};
    for (int k = 0; k < 2 && *n < cap; k++) {
      if (ops[k]->kind != IR_OPERAND_INT) {
        continue;
      }
      SmtTerm t = smt_bv_i64(ctx, 64, ops[k]->int_value);
      int seen = 0;
      for (size_t i = 0; i < *n; i++) {
        seen |= out[i] == t;
      }
      if (!seen) {
        out[(*n)++] = t;
      }
    }
  }
}

static int irs_houdini_round(SmtCtx *ctx, SmtTerm premise, SmtTerm claim,
                             SmtSolver **solver) {
  SmtResult r = smt_prove(ctx, smt_implies(ctx, premise, claim), 1, 20000,
                          solver);
  return r == SMT_UNSAT ? 1 : r == SMT_SAT ? 0 : -1;
}

static int irs_model_true(SmtSolver *solver, SmtTerm t) {
  uint64_t w[4] = {0};
  return smt_solver_value(solver, t, w) && (w[0] & 1u);
}

SmtTerm ir_smt_inferred_invariants(IRSmtFrame *frame, const IRFunction *fn,
                                   size_t *kept) {
  SmtCtx *ctx = frame->ctx;
  SmtTerm all = smt_true(ctx);
  SmtTerm assume = ir_smt_frame_assumption(frame);
  *kept = 0;
  for (size_t li = 0; li < frame->loop_count; li++) {
    const IRSmtLoop *l = &frame->loops[li];
    if (!l->head || !l->name_count) {
      continue;
    }
    const IRSmtLoopVisit *entry = NULL;
    int entries = 0;
    for (size_t k = 0; k < frame->visit_count; k++) {
      if (frame->visits[k].loop == li && !frame->visits[k].back) {
        entry = &frame->visits[k];
        entries++;
      }
    }
    if (entries != 1) {
      continue;
    }
    SmtTerm outer[48];
    size_t nouter = 0;
    outer[nouter++] = smt_bv_u64(ctx, 64, 0);
    outer[nouter++] = smt_bv_u64(ctx, 64, 1);
    for (size_t i = 0; i < frame->param_count && nouter < 24; i++) {
      int size = 8, is_unsigned = 0;
      if (fn->parameter_types && fn->parameter_types[i] &&
          !ir_smt_parse_scalar(fn->parameter_types[i], &size, &is_unsigned)) {
        continue;
      }
      outer[nouter++] =
          ir_smt_narrow(ctx, frame->params[i], size, is_unsigned);
    }
    irs_loop_constants(fn, l->label, ctx, outer, &nouter, 32);
    for (size_t i = 0; i < l->name_count && nouter < 48; i++) {
      if (entry->values[i]) {
        outer[nouter++] = entry->values[i];
      }
    }
    size_t cap = 4096, n = 0;
    IrsCandidate *cands = malloc(cap * sizeof(IrsCandidate));
    for (size_t v = 0; v < l->name_count; v++) {
      if (!l->head[v] || !entry->values[v]) {
        continue;
      }
      for (int op = 0; op < 5; op++) {
        for (size_t o = 0; o < nouter && n < cap; o++) {
          cands[n++] = (IrsCandidate){op, v, 0, outer[o]};
        }
        for (size_t w = v + 1u; w < l->name_count && n < cap; w++) {
          if (l->head[w] && entry->values[w]) {
            cands[n++] = (IrsCandidate){op, v, w, 0};
          }
        }
      }
    }
    unsigned char *alive = calloc(n ? n : 1u, 1);
    memset(alive, 1, n);
    int failed = 0, settled = 0;
    for (int round = 0; round < 40 && !failed; round++) {
      SmtTerm claim = smt_true(ctx);
      for (size_t c = 0; c < n; c++) {
        if (alive[c]) {
          claim = smt_and(ctx, claim,
                          irs_candidate_term(ctx, &cands[c], entry->values));
        }
      }
      SmtSolver *solver = NULL;
      int r = irs_houdini_round(ctx, smt_and(ctx, assume, entry->reach), claim,
                                &solver);
      if (r == 1) {
        settled++;
        smt_solver_free(solver);
        break;
      }
      int dropped = 0;
      for (size_t c = 0; r == 0 && c < n; c++) {
        if (alive[c] &&
            !irs_model_true(solver,
                            irs_candidate_term(ctx, &cands[c], entry->values))) {
          alive[c] = 0;
          dropped = 1;
        }
      }
      smt_solver_free(solver);
      failed = !dropped;
    }
    for (int round = 0; round < 60 && !failed; round++) {
      SmtTerm head = smt_true(ctx);
      for (size_t c = 0; c < n; c++) {
        if (alive[c]) {
          head = smt_and(ctx, head, irs_candidate_term(ctx, &cands[c], l->head));
        }
      }
      SmtTerm claim = smt_true(ctx);
      for (size_t k = 0; k < frame->visit_count; k++) {
        const IRSmtLoopVisit *b = &frame->visits[k];
        if (b->loop != li || !b->back) {
          continue;
        }
        SmtTerm keep = smt_true(ctx);
        for (size_t c = 0; c < n; c++) {
          if (!alive[c]) {
            continue;
          }
          SmtTerm t = irs_candidate_term(ctx, &cands[c], b->values);
          keep = smt_and(ctx, keep, t ? t : smt_false(ctx));
        }
        claim = smt_and(ctx, claim, smt_implies(ctx, b->reach, keep));
      }
      SmtSolver *solver = NULL;
      int r = irs_houdini_round(ctx, smt_and(ctx, assume, head), claim, &solver);
      if (r == 1) {
        settled++;
        smt_solver_free(solver);
        break;
      }
      int dropped = 0;
      for (size_t k = 0; r == 0 && k < frame->visit_count; k++) {
        const IRSmtLoopVisit *b = &frame->visits[k];
        if (b->loop != li || !b->back || !irs_model_true(solver, b->reach)) {
          continue;
        }
        for (size_t c = 0; c < n; c++) {
          SmtTerm t = alive[c] ? irs_candidate_term(ctx, &cands[c], b->values)
                               : 0;
          if (alive[c] && (!t || !irs_model_true(solver, t))) {
            alive[c] = 0;
            dropped = 1;
          }
        }
      }
      smt_solver_free(solver);
      failed = !dropped;
    }
    failed |= settled != 2;
    SmtTerm invariant = smt_true(ctx);
    size_t count = 0;
    for (size_t c = 0; c < n && !failed; c++) {
      if (alive[c]) {
        invariant =
            smt_and(ctx, invariant, irs_candidate_term(ctx, &cands[c], l->head));
        count++;
      }
    }
    if (!failed && count) {
      all = smt_and(ctx, all, smt_or(ctx, smt_not(ctx, entry->reach), invariant));
      *kept += count;
    }
    free(alive);
    free(cands);
  }
  return all;
}

static SmtTerm irs_same_result(SmtCtx *ctx, const IRFunction *a,
                               const IRFunction *b, SmtTerm ra, SmtTerm rb) {
  SmtTerm same = smt_eq(ctx, ra, rb);
  int bits = irs_float_bits_of_type(a->return_type_name);
  if (!bits || bits != irs_float_bits_of_type(b->return_type_name)) {
    return same;
  }
  unsigned w = (unsigned)bits;
  unsigned eb = w == 32 ? 8 : 11, sb = w == 32 ? 24 : 53;
  return smt_or(
      ctx, same,
      smt_and(ctx, smt_fp_is_nan(ctx, eb, sb, smt_extract(ctx, ra, w - 1u, 0)),
              smt_fp_is_nan(ctx, eb, sb, smt_extract(ctx, rb, w - 1u, 0))));
}

static void irs_check_equivalence(const IRProgram *program, const IRFunction *a,
                                  const IRInstruction *a_insns, size_t a_count,
                                  const IRFunction *b,
                                  const IRInstruction *b_insns, size_t b_count,
                                  const IRFunction *guard, int pair,
                                  int float_uf, int defer,
                                  IRSmtReport *report) {
  memset(report, 0, sizeof(*report));
  report->verdict = IR_SMT_UNKNOWN;
  if (a->parameter_count != b->parameter_count ||
      (guard && guard->parameter_count != a->parameter_count)) {
    snprintf(report->why, sizeof(report->why),
             "the two sides take different parameters");
    return;
  }
  double t0 = mettle_now_ms();
  SmtCtx *ctx = smt_ctx_new();
  IRSmtFrame frame;
  ir_smt_frame_init(&frame, ctx, a, program);
  frame.float_uf = float_uf;
  int loops = irs_collect_loops(&frame, a_insns, a_count, 0);
  loops |= irs_collect_loops(&frame, b_insns, b_count, 1);
  for (size_t li = 0; pair && li < frame.loop_count; li++) {
    irs_pair_renamed(&frame.loops[li]);
  }
  if (loops) {
    frame.lockstep = 1;
    frame.havoc_loops = 1;
  }
  IRSmtOutcome oa, ob, og;
  if (!ir_smt_encode(&frame, a, a_insns, a_count, &oa)) {
    snprintf(report->why, sizeof(report->why), "%s", oa.why);
    goto done;
  }
  if (!ir_smt_encode(&frame, b, b_insns, b_count, &ob)) {
    snprintf(report->why, sizeof(report->why), "%s", ob.why);
    goto done;
  }
  SmtTerm assume = smt_true(ctx);
  if (guard) {
    if (!ir_smt_encode(&frame, guard, guard->instructions,
                       guard->instruction_count, &og)) {
      snprintf(report->why, sizeof(report->why), "the guard: %s", og.why);
      goto done;
    }
    assume = smt_and(ctx, smt_not(ctx, og.trap), irs_nonzero(ctx, og.result));
  }
  assume = smt_and(ctx, assume, ir_smt_frame_assumption(&frame));
  SmtTerm same_trap = smt_iff(ctx, oa.trap, ob.trap);
  SmtTerm same_result = irs_same_result(ctx, a, b, oa.result, ob.result);
  int frames_dead = !irs_returns_aggregate(a) && !irs_returns_aggregate(b);
  if (oa.memory != ob.memory && frame.region_count && frames_dead) {
    IrsMemo memo;
    memset(&memo, 0, sizeof(memo));
    oa.memory = irs_strip_dead_stores(&frame, ctx, oa.memory, &memo, 0);
    ob.memory = irs_strip_dead_stores(&frame, ctx, ob.memory, &memo, 0);
    free(memo.from);
    free(memo.to);
  }
  if (oa.memory != ob.memory) {
    same_result = smt_and(
        ctx, same_result,
        irs_memory_claim(&frame, oa.memory, ob.memory,
                         frames_dead ? IRS_GUARD_FRAMES : IRS_GUARD_NONE));
  }
  SmtTerm same_value = smt_implies(ctx, smt_not(ctx, oa.trap), same_result);
  SmtTerm claim = smt_and(ctx, same_trap, same_value);
  if (frame.lockstep) {
    claim = smt_and(ctx, claim, irs_lockstep_obligations(&frame));
  }
  if (frame.event_count || oa.events != ob.events) {
    claim = smt_and(ctx, claim, irs_event_obligations(&frame));
    claim = smt_and(ctx, claim,
                    smt_implies(ctx, smt_not(ctx, oa.trap),
                                smt_eq(ctx, oa.events, ob.events)));
  }
  claim = smt_implies(ctx, assume, claim);
  if (defer && frame.saw_float) {
    snprintf(report->why, sizeof(report->why), "%s", irs_abstract_first);
    goto done;
  }
  if (!float_uf && frame.saw_float && g_irs_propagation_cap &&
      smt_circuit_size(ctx, claim) > g_irs_propagation_cap / 4u) {
    snprintf(report->why, sizeof(report->why), "%s", smt_size_reason());
    goto done;
  }
  SmtSolver *solver = NULL;
  smt_cache_use(g_irs_proof_cache);
  smt_set_propagation_cap(g_irs_propagation_cap);
  SmtResult r = smt_prove(ctx, claim, 1, g_irs_conflict_limit, &solver);
  smt_cache_use(0);
  SmtStats st;
  smt_solver_stats(solver, &st);
  if (r == SMT_SAT && st.cached && !frame.lockstep && !frame.chose_nan) {
    smt_solver_free(solver);
    r = smt_prove(ctx, claim, 1, g_irs_conflict_limit, &solver);
    smt_solver_stats(solver, &st);
  }
  smt_set_propagation_cap(0);
  report->clauses = st.clauses;
  report->conflicts = st.conflicts;
  report->lemmas = st.lemmas_checked;
  if (r == SMT_UNSAT) {
    report->verdict = IR_SMT_PROVED;
  } else if (r == SMT_SAT && frame.lockstep) {
    snprintf(report->why, sizeof(report->why), "the loops do not stay in step");
  } else if (r == SMT_SAT && frame.chose_nan) {
    snprintf(report->why, sizeof(report->why),
             "the sides may differ only in which NaN they produce");
  } else if (r == SMT_SAT) {
    report->verdict = IR_SMT_REFUTED;
    report->input_count = frame.param_count < 16u ? frame.param_count : 16u;
    for (size_t i = 0; i < report->input_count; i++) {
      uint64_t w[4];
      smt_solver_value(solver, frame.params[i], w);
      report->inputs[i] = (long long)w[0];
    }
  } else {
    snprintf(report->why, sizeof(report->why), "%s",
             smt_solver_reason(solver) ? smt_solver_reason(solver)
                                       : "the solver gave up");
  }
  smt_solver_free(solver);
done:
  report->seconds = (mettle_now_ms() - t0) / 1000.0;
  ir_smt_frame_free(&frame);
  smt_ctx_free(ctx);
}

void ir_smt_check_equivalence(const IRProgram *program, const IRFunction *a,
                              const IRInstruction *a_insns, size_t a_count,
                              const IRFunction *b, const IRInstruction *b_insns,
                              size_t b_count, const IRFunction *guard,
                              IRSmtReport *report) {
  irs_check_equivalence(program, a, a_insns, a_count, b, b_insns, b_count,
                        guard, g_irs_pair_renamed, 0, 1, report);
  double spent = report->seconds;
  if (report->verdict == IR_SMT_UNKNOWN &&
      strcmp(report->why, irs_abstract_first) == 0) {
    irs_check_equivalence(program, a, a_insns, a_count, b, b_insns, b_count,
                          guard, g_irs_pair_renamed, 1, 0, report);
    spent += report->seconds;
    if (report->verdict != IR_SMT_PROVED) {
      irs_check_equivalence(program, a, a_insns, a_count, b, b_insns, b_count,
                            guard, g_irs_pair_renamed, 0, 0, report);
      spent += report->seconds;
    }
  }
  report->seconds = spent;
}

static const char *irs_pattern_text(int kind, long long value, char *buf,
                                    size_t cap) {
  switch (kind) {
  case IR_IDPAT_VAR:
    return "x";
  case IR_IDPAT_INT:
    snprintf(buf, cap, "%lld", value);
    return buf;
  case IR_IDPAT_NONZERO:
    return "c!=0";
  case IR_IDPAT_POW2:
    return "2^k";
  case IR_IDPAT_SAME:
    return "x";
  case IR_IDPAT_NONNEG:
    return "x>=0";
  default:
    return "?";
  }
}

static const char *irs_action_text(const IRIdentityRow *row, char *buf,
                                   size_t cap) {
  switch (row->act_kind) {
  case IR_IDACT_KEEP:
    return "x";
  case IR_IDACT_CONST:
    snprintf(buf, cap, "%lld", row->act_value);
    return buf;
  case IR_IDACT_SHL:
    return "x << k";
  case IR_IDACT_SHR:
    return "x >> k";
  case IR_IDACT_AND_MASK:
    return "x & (2^k - 1)";
  default:
    return "?";
  }
}

static SmtTerm irs_operand_for(SmtCtx *ctx, int kind, long long value,
                               SmtTerm x, SmtTerm *assume, SmtTerm *shift,
                               int tag, long long kval) {
  SmtSort word = smt_bv_sort(ctx, 64);
  switch (kind) {
  case IR_IDPAT_VAR:
    return x;
  case IR_IDPAT_SAME:
    return x;
  case IR_IDPAT_INT:
    return smt_bv_i64(ctx, 64, value);
  case IR_IDPAT_NONZERO: {
    SmtTerm c = smt_var(ctx, tag ? "c1" : "c0", word);
    *assume = smt_and(ctx, *assume,
                      smt_not(ctx, smt_eq(ctx, c, smt_bv_u64(ctx, 64, 0))));
    return c;
  }
  case IR_IDPAT_POW2: {
    SmtTerm k = smt_bv_u64(ctx, 64, (uint64_t)kval);
    *shift = k;
    return smt_mk2(ctx, SMT_K_BVSHL, smt_bv_u64(ctx, 64, 1), k);
  }
  case IR_IDPAT_NONNEG:
    *assume = smt_and(ctx, *assume,
                      smt_mk2(ctx, SMT_K_BVSLE, smt_bv_u64(ctx, 64, 0), x));
    return x;
  default:
    return x;
  }
}

int ir_smt_prove_identity_table(FILE *out, int verbose) {
  size_t rows = ir_rewrite_identity_count();
  int failures = 0;
  size_t obligations = 0;
  double t0 = mettle_now_ms();
  for (size_t k = 0; k < rows; k++) {
    IRIdentityRow row;
    ir_rewrite_identity_row(k, &row);
    char abuf[32], bbuf[32], actbuf[32];
    const char *a_text =
        irs_pattern_text(row.a_kind, row.a_value, abuf, sizeof(abuf));
    const char *b_text =
        irs_pattern_text(row.b_kind, row.b_value, bbuf, sizeof(bbuf));
    if (row.a_kind != IR_IDPAT_VAR && row.a_kind != IR_IDPAT_NONNEG &&
        row.b_kind == IR_IDPAT_VAR) {
      a_text = irs_pattern_text(row.a_kind, row.a_value, abuf, sizeof(abuf));
      b_text = "x";
    }
    int row_ok = 1;
    char detail[256] = "";
    int has_pow2 = row.a_kind == IR_IDPAT_POW2 || row.b_kind == IR_IDPAT_POW2;
    long long k_last = has_pow2 ? 62 : 1;
    for (long long kval = 1; kval <= k_last; kval++)
      for (int sign = 0; sign < 2; sign++) {
        for (int swapped = 0; swapped < (row.commutative ? 2 : 1); swapped++) {
          SmtCtx *ctx = smt_ctx_new();
          SmtSort word = smt_bv_sort(ctx, 64);
          SmtTerm assume = smt_true(ctx);
          SmtTerm shift = 0;
          int var_on_left = row.a_kind == IR_IDPAT_VAR ||
                            row.a_kind == IR_IDPAT_NONNEG ||
                            row.b_kind != IR_IDPAT_VAR;
          SmtTerm x = smt_var(ctx, "x", word);
          SmtTerm av = irs_operand_for(ctx, row.a_kind, row.a_value, x, &assume,
                                       &shift, 0, kval);
          SmtTerm bv = irs_operand_for(ctx, row.b_kind, row.b_value, x, &assume,
                                       &shift, 1, kval);
          SmtTerm lhs = swapped ? bv : av;
          SmtTerm rhs = swapped ? av : bv;
          SmtTerm trap;
          SmtTerm before = ir_smt_binary(ctx, row.op, sign, lhs, rhs, &trap);
          SmtTerm var_operand = var_on_left ? av : bv;
          SmtTerm after = 0;
          switch (row.act_kind) {
          case IR_IDACT_KEEP:
            after = av;
            break;
          case IR_IDACT_CONST:
            after = smt_bv_i64(ctx, 64, row.act_value);
            break;
          case IR_IDACT_SHL:
            after = ir_smt_binary(ctx, "<<", sign, av, shift, NULL);
            break;
          case IR_IDACT_SHR:
            after = ir_smt_binary(ctx, ">>", sign, av, shift, NULL);
            break;
          case IR_IDACT_AND_MASK:
            after =
                smt_mk2(ctx, SMT_K_BVAND, av,
                        smt_mk2(ctx, SMT_K_BVSUB, bv, smt_bv_u64(ctx, 64, 1)));
            break;
          }
          (void)var_operand;
          obligations++;
          if (!before || !after) {
            row_ok = 0;
            snprintf(detail, sizeof(detail), "operator %s is not modelled",
                     row.op);
            smt_ctx_free(ctx);
            continue;
          }
          SmtTerm claim = smt_implies(
              ctx, assume,
              smt_and(ctx, smt_not(ctx, trap), smt_eq(ctx, before, after)));
          SmtSolver *solver = NULL;
          SmtResult r = smt_prove(ctx, claim, 1, 500000, &solver);
          if (r != SMT_UNSAT) {
            row_ok = 0;
            if (r == SMT_SAT) {
              uint64_t w[4];
              smt_solver_value(solver, x, w);
              snprintf(detail, sizeof(detail), "%s, %s: fails at x = %lld%s",
                       sign ? "unsigned" : "signed",
                       swapped ? "operands swapped" : "as written",
                       (long long)w[0], has_pow2 ? " for that k" : "");
            } else {
              snprintf(detail, sizeof(detail), "%s",
                       smt_solver_reason(solver) ? smt_solver_reason(solver)
                                                 : "unknown");
            }
          }
          smt_solver_free(solver);
          smt_ctx_free(ctx);
        }
      }
    if (!row_ok) {
      failures++;
    }
    if (verbose || !row_ok) {
      fprintf(out, "  %-8s %s %s %s  =>  %-14s %s%s%s\n",
              row_ok ? "proved" : "REFUTED", a_text, row.op, b_text,
              irs_action_text(&row, actbuf, sizeof(actbuf)),
              row.commutative ? "(both orders) " : "", row_ok ? "" : ": ",
              detail);
    }
  }
  fprintf(out,
          "%zu identities, %zu obligations over 64-bit signed and unsigned "
          "operands, %d refuted, %.1f ms\n",
          rows, obligations, failures, mettle_now_ms() - t0);
  return failures == 0;
}
