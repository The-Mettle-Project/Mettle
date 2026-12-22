#include "smt_internal.h"
#include "smt_stamp.h"
#include <stdlib.h>
#include <string.h>

SMT_SOURCE_STAMP(interval);

typedef __int128 Wide;

enum { VIEW_UNSIGNED = 0, VIEW_SIGNED = 1 };

#define ROUNDS 32u
#define DEPTH 512u
#define LIMIT ((Wide)1 << 100)

typedef struct {
  Wide lo;
  Wide hi;
  int known;
} Ival;

typedef struct {
  SmtTerm term;
  Ival view[2];
  Ival memo;
  uint32_t memo_gen;
  int8_t truth;
  int8_t fact;
  uint32_t truth_gen;
} Entry;

typedef struct {
  SmtCtx *ctx;
  Entry *entries;
  uint32_t count;
  uint32_t cap;
  uint32_t *slots;
  uint32_t slot_cap;
  uint32_t gen;
  int changed;
  int empty;
} Ranges;

typedef struct {
  SmtTerm term;
  int polarity;
} Atom;

static const Ival UNKNOWN = {0, 0, 0};

static Ival make(Wide lo, Wide hi) {
  Ival r = {lo, hi, 1};
  return r;
}

static uint32_t entry_of(Ranges *r, SmtTerm t) {
  if ((r->count + 1u) * 2u > r->slot_cap) {
    uint32_t cap = r->slot_cap ? r->slot_cap * 2u : 256u;
    uint32_t *slots = malloc(cap * sizeof(uint32_t));
    if (!slots) {
      r->empty = -1;
      return 0;
    }
    memset(slots, 0xff, cap * sizeof(uint32_t));
    for (uint32_t i = 0; i < r->count; i++) {
      uint32_t s = (r->entries[i].term * 2654435761u) & (cap - 1u);
      while (slots[s] != 0xffffffffu) {
        s = (s + 1u) & (cap - 1u);
      }
      slots[s] = i;
    }
    free(r->slots);
    r->slots = slots;
    r->slot_cap = cap;
  }
  uint32_t s = (t * 2654435761u) & (r->slot_cap - 1u);
  while (r->slots[s] != 0xffffffffu) {
    if (r->entries[r->slots[s]].term == t) {
      return r->slots[s];
    }
    s = (s + 1u) & (r->slot_cap - 1u);
  }
  if (r->count == r->cap) {
    uint32_t cap = r->cap ? r->cap + r->cap / 2u : 128u;
    Entry *entries = realloc(r->entries, cap * sizeof(Entry));
    if (!entries) {
      r->empty = -1;
      return 0;
    }
    r->entries = entries;
    r->cap = cap;
  }
  Entry *e = &r->entries[r->count];
  memset(e, 0, sizeof(*e));
  e->term = t;
  e->fact = -1;
  e->memo_gen = 0xffffffffu;
  e->truth_gen = 0xffffffffu;
  r->slots[s] = r->count;
  return r->count++;
}

static unsigned width_of(const SmtCtx *ctx, SmtTerm t) {
  const SmtSortInfo *s = &ctx->sorts[ctx->nodes[t].sort];
  return s->kind == SMT_SORT_BV ? s->width : 0u;
}

static Wide modulus(unsigned w) {
  return w >= 64u ? (Wide)UINT64_MAX + 1 : (Wide)((uint64_t)1 << w);
}

static Wide base_of(int view, unsigned w) {
  return view == VIEW_SIGNED ? -modulus(w - 1u) : 0;
}

static Ival full(int view, unsigned w) {
  Wide b = base_of(view, w);
  return make(b, b + modulus(w) - 1);
}

static Wide wrap(Wide x, Wide m) { return x & (m - 1); }

static int fit(Ival v, int view, unsigned w, Ival *out) {
  if (!v.known) {
    *out = full(view, w);
    return 0;
  }
  Wide m = modulus(w), b = base_of(view, w);
  Wide lo = b + wrap(v.lo - b, m);
  Wide hi = lo + (v.hi - v.lo);
  if (hi > b + m - 1) {
    *out = full(view, w);
    return 0;
  }
  *out = make(lo, hi);
  return 1;
}

static Ival in_view(Ival v, int view, unsigned w) {
  Ival out;
  fit(v, view, w, &out);
  return out;
}

static Ival norm(Wide lo, Wide hi, unsigned w) {
  if (lo > hi || hi - lo >= modulus(w) || lo < -LIMIT || hi > LIMIT) {
    return UNKNOWN;
  }
  Ival v = make(lo, hi), out;
  if (fit(v, VIEW_SIGNED, w, &out) || fit(v, VIEW_UNSIGNED, w, &out)) {
    return out;
  }
  Wide shifted = wrap(lo, modulus(w));
  return make(shifted, shifted + (hi - lo));
}

static Ival hull(Ival a, Ival b, unsigned w) {
  if (!a.known || !b.known) {
    return UNKNOWN;
  }
  return norm(a.lo < b.lo ? a.lo : b.lo, a.hi > b.hi ? a.hi : b.hi, w);
}

static Wide const_value(const SmtCtx *ctx, SmtTerm t, unsigned w) {
  uint64_t v = ctx->consts[ctx->nodes[t].p0].w[0];
  if (w < 64u) {
    v &= ((uint64_t)1 << w) - 1u;
  }
  return (Wide)v;
}

static int is_const(const SmtCtx *ctx, SmtTerm t) {
  return ctx->nodes[t].kind == SMT_K_CONST;
}

static int mul_overflows(Wide a, Wide b, Wide *out) {
  typedef unsigned __int128 Unsigned;
  Unsigned ua = a < 0 ? (Unsigned)0 - (Unsigned)a : (Unsigned)a;
  Unsigned ub = b < 0 ? (Unsigned)0 - (Unsigned)b : (Unsigned)b;
  Unsigned big = (Unsigned)UINT64_MAX + 1u;
  Unsigned half = (Unsigned)1 << 63;
  if (ua > big || ub > big || (ua >= half && ub >= half)) {
    return 1;
  }
  *out = a * b;
  return 0;
}

static Wide floor_div(Wide a, uint64_t b) {
  if (a >= 0) {
    return (Wide)((uint64_t)a / b);
  }
  uint64_t m = (uint64_t)(-a);
  return -(Wide)(m / b + (m % b != 0));
}

static Wide ceil_div(Wide a, uint64_t b) { return -floor_div(-a, b); }

static int small(Wide a) {
  return a >= -((Wide)1 << 63) && a <= (Wide)UINT64_MAX;
}

static Ival ival(Ranges *r, SmtTerm t, unsigned depth);
static int truth(Ranges *r, SmtTerm t, unsigned depth);

static Ival forward_bits(Ranges *r, SmtTerm t, unsigned w, unsigned depth) {
  SmtCtx *ctx = r->ctx;
  const SmtNode *n = &ctx->nodes[t];
  SmtTerm a0 = n->nargs > 0 ? smt_arg(ctx, t, 0) : 0;
  SmtTerm a1 = n->nargs > 1 ? smt_arg(ctx, t, 1) : 0;
  switch (n->kind) {
  case SMT_K_BVAND: {
    Ival a = in_view(ival(r, a0, depth), VIEW_UNSIGNED, w);
    Ival b = in_view(ival(r, a1, depth), VIEW_UNSIGNED, w);
    return norm(0, a.hi < b.hi ? a.hi : b.hi, w);
  }
  case SMT_K_BVLSHR:
  case SMT_K_BVASHR: {
    if (!is_const(ctx, a1) || const_value(ctx, a1, w) >= w) {
      return UNKNOWN;
    }
    int view = n->kind == SMT_K_BVASHR ? VIEW_SIGNED : VIEW_UNSIGNED;
    Ival a = in_view(ival(r, a0, depth), view, w);
    unsigned k = (unsigned)const_value(ctx, a1, w);
    uint64_t step = (uint64_t)1 << k;
    return norm(floor_div(a.lo, step), floor_div(a.hi, step), w);
  }
  case SMT_K_BVUDIV:
  case SMT_K_BVUREM: {
    if (!is_const(ctx, a1) || const_value(ctx, a1, w) == 0) {
      return UNKNOWN;
    }
    Wide c = const_value(ctx, a1, w);
    Ival a = in_view(ival(r, a0, depth), VIEW_UNSIGNED, w);
    if (n->kind == SMT_K_BVUDIV) {
      return norm((Wide)((uint64_t)a.lo / (uint64_t)c),
                  (Wide)((uint64_t)a.hi / (uint64_t)c), w);
    }
    return a.hi < c ? a : norm(0, c - 1, w);
  }
  case SMT_K_EXTRACT: {
    Ival a = ival(r, a0, depth);
    if (n->p1 != 0 || !a.known) {
      return UNKNOWN;
    }
    return norm(a.lo, a.hi, w);
  }
  case SMT_K_ZEXT:
  case SMT_K_SEXT: {
    unsigned iw = width_of(ctx, a0);
    if (!iw || iw > 64u) {
      return UNKNOWN;
    }
    Ival a = in_view(ival(r, a0, depth),
                     n->kind == SMT_K_SEXT ? VIEW_SIGNED : VIEW_UNSIGNED, iw);
    return norm(a.lo, a.hi, w);
  }
  case SMT_K_ITE: {
    int c = truth(r, a0, depth);
    SmtTerm a2 = smt_arg(ctx, t, 2);
    if (c == 1) {
      return ival(r, a1, depth);
    }
    if (c == 0) {
      return ival(r, a2, depth);
    }
    return hull(ival(r, a1, depth), ival(r, a2, depth), w);
  }
  default:
    return UNKNOWN;
  }
}

static Ival forward(Ranges *r, SmtTerm t, unsigned w, unsigned depth) {
  SmtCtx *ctx = r->ctx;
  const SmtNode *n = &ctx->nodes[t];
  SmtTerm a0 = n->nargs > 0 ? smt_arg(ctx, t, 0) : 0;
  SmtTerm a1 = n->nargs > 1 ? smt_arg(ctx, t, 1) : 0;
  switch (n->kind) {
  case SMT_K_CONST: {
    Wide v = const_value(ctx, t, w);
    return norm(v, v, w);
  }
  case SMT_K_BVADD: {
    Ival a = ival(r, a0, depth), b = ival(r, a1, depth);
    return a.known && b.known ? norm(a.lo + b.lo, a.hi + b.hi, w) : UNKNOWN;
  }
  case SMT_K_BVSUB: {
    Ival a = ival(r, a0, depth), b = ival(r, a1, depth);
    return a.known && b.known ? norm(a.lo - b.hi, a.hi - b.lo, w) : UNKNOWN;
  }
  case SMT_K_BVNEG: {
    Ival a = ival(r, a0, depth);
    return a.known ? norm(-a.hi, -a.lo, w) : UNKNOWN;
  }
  case SMT_K_BVMUL: {
    Ival a = ival(r, a0, depth), b = ival(r, a1, depth);
    if (!a.known || !b.known) {
      return UNKNOWN;
    }
    Wide p[4];
    if (mul_overflows(a.lo, b.lo, &p[0]) ||
        mul_overflows(a.lo, b.hi, &p[1]) ||
        mul_overflows(a.hi, b.lo, &p[2]) ||
        mul_overflows(a.hi, b.hi, &p[3])) {
      return UNKNOWN;
    }
    Wide lo = p[0], hi = p[0];
    for (int i = 1; i < 4; i++) {
      lo = p[i] < lo ? p[i] : lo;
      hi = p[i] > hi ? p[i] : hi;
    }
    return norm(lo, hi, w);
  }
  case SMT_K_BVSHL: {
    if (!is_const(ctx, a1) || const_value(ctx, a1, w) >= w) {
      return UNKNOWN;
    }
    Ival a = ival(r, a0, depth);
    Wide k = modulus((unsigned)const_value(ctx, a1, w));
    Wide lo, hi;
    if (!a.known || mul_overflows(a.lo, k, &lo) ||
        mul_overflows(a.hi, k, &hi)) {
      return UNKNOWN;
    }
    return norm(lo, hi, w);
  }
  default:
    return forward_bits(r, t, w, depth);
  }
}

static Ival meet(Ranges *r, Ival v, Ival bound, int view, unsigned w) {
  if (!bound.known) {
    return v;
  }
  Ival a = in_view(v, view, w);
  Wide lo = a.lo > bound.lo ? a.lo : bound.lo;
  Wide hi = a.hi < bound.hi ? a.hi : bound.hi;
  if (lo > hi) {
    r->empty = 1;
    return bound;
  }
  return norm(lo, hi, w);
}

static Ival ival(Ranges *r, SmtTerm t, unsigned depth) {
  unsigned w = width_of(r->ctx, t);
  if (!w || w > 64u || depth > DEPTH || r->empty) {
    return UNKNOWN;
  }
  uint32_t at = entry_of(r, t);
  if (r->empty) {
    return UNKNOWN;
  }
  if (r->entries[at].memo_gen == r->gen) {
    return r->entries[at].memo;
  }
  Ival v = forward(r, t, w, depth + 1u);
  for (int view = 0; view < 2; view++) {
    v = meet(r, v, r->entries[at].view[view], view, w);
  }
  r->entries[at].memo = v;
  r->entries[at].memo_gen = r->gen;
  return v;
}

static int compare(Ranges *r, SmtTerm a, SmtTerm b, int strict, int view,
                   unsigned depth) {
  unsigned w = width_of(r->ctx, a);
  if (!w || w > 64u) {
    return -1;
  }
  Ival x = in_view(ival(r, a, depth), view, w);
  Ival y = in_view(ival(r, b, depth), view, w);
  if (strict) {
    return x.hi < y.lo ? 1 : x.lo >= y.hi ? 0 : -1;
  }
  return x.hi <= y.lo ? 1 : x.lo > y.hi ? 0 : -1;
}

static int equal(Ranges *r, SmtTerm a, SmtTerm b, unsigned depth) {
  unsigned w = width_of(r->ctx, a);
  if (!w) {
    int x = truth(r, a, depth), y = truth(r, b, depth);
    return x < 0 || y < 0 ? -1 : x == y;
  }
  if (w > 64u) {
    return -1;
  }
  Ival x0 = ival(r, a, depth), y0 = ival(r, b, depth);
  for (int view = 0; view < 2; view++) {
    Ival x = in_view(x0, view, w), y = in_view(y0, view, w);
    if (x.hi < y.lo || y.hi < x.lo) {
      return 0;
    }
    if (x.lo == x.hi && y.lo == y.hi && x.lo == y.lo) {
      return 1;
    }
  }
  return -1;
}

static int truth_of(Ranges *r, SmtTerm t, unsigned depth) {
  SmtCtx *ctx = r->ctx;
  const SmtNode *n = &ctx->nodes[t];
  switch (n->kind) {
  case SMT_K_TRUE:
    return 1;
  case SMT_K_FALSE:
    return 0;
  case SMT_K_VAR:
    return r->entries[entry_of(r, t)].fact;
  case SMT_K_NOT: {
    int v = truth(r, smt_arg(ctx, t, 0), depth);
    return v < 0 ? -1 : !v;
  }
  case SMT_K_AND:
  case SMT_K_OR: {
    int stop = n->kind == SMT_K_OR, all = 1;
    for (unsigned i = 0; i < n->nargs; i++) {
      int v = truth(r, smt_arg(ctx, t, i), depth);
      if (v == stop) {
        return stop;
      }
      all &= v >= 0;
    }
    return all ? !stop : -1;
  }
  case SMT_K_XOR: {
    int a = truth(r, smt_arg(ctx, t, 0), depth);
    int b = truth(r, smt_arg(ctx, t, 1), depth);
    return a < 0 || b < 0 ? -1 : a ^ b;
  }
  case SMT_K_ITE: {
    int c = truth(r, smt_arg(ctx, t, 0), depth);
    int a = truth(r, smt_arg(ctx, t, 1), depth);
    int b = truth(r, smt_arg(ctx, t, 2), depth);
    return c == 1 ? a : c == 0 ? b : a == b ? a : -1;
  }
  case SMT_K_EQ:
    return equal(r, smt_arg(ctx, t, 0), smt_arg(ctx, t, 1), depth);
  case SMT_K_BVULT:
  case SMT_K_BVULE:
  case SMT_K_BVSLT:
  case SMT_K_BVSLE:
    return compare(r, smt_arg(ctx, t, 0), smt_arg(ctx, t, 1),
                   n->kind == SMT_K_BVULT || n->kind == SMT_K_BVSLT,
                   n->kind == SMT_K_BVSLT || n->kind == SMT_K_BVSLE
                       ? VIEW_SIGNED
                       : VIEW_UNSIGNED,
                   depth);
  default:
    return -1;
  }
}

static int truth(Ranges *r, SmtTerm t, unsigned depth) {
  if (depth > DEPTH || r->empty) {
    return -1;
  }
  uint32_t at = entry_of(r, t);
  if (r->empty) {
    return -1;
  }
  if (r->entries[at].truth_gen == r->gen) {
    return r->entries[at].truth;
  }
  int v = truth_of(r, t, depth + 1u);
  at = entry_of(r, t);
  r->entries[at].truth = (int8_t)v;
  r->entries[at].truth_gen = r->gen;
  return v;
}

static void put(Ranges *r, SmtTerm t, Ival v, int view, unsigned depth);

static void put_any(Ranges *r, SmtTerm t, Wide lo, Wide hi, unsigned depth) {
  unsigned w = width_of(r->ctx, t);
  if (!w || w > 64u || lo > hi || hi - lo >= modulus(w) || lo < -LIMIT ||
      hi > LIMIT) {
    return;
  }
  Ival out;
  for (int view = VIEW_SIGNED; view >= VIEW_UNSIGNED; view--) {
    if (fit(make(lo, hi), view, w, &out)) {
      put(r, t, out, view, depth);
      return;
    }
  }
}

static void put_scaled(Ranges *r, SmtTerm x, Wide c, Ival v, unsigned w,
                       unsigned depth) {
  for (int xv = 0; xv < 2; xv++) {
    Ival cur, target;
    if (!fit(ival(r, x, depth), xv, w, &cur) || !fit(v, xv, w, &target)) {
      continue;
    }
    Wide lo, hi;
    Ival room = full(xv, w);
    if (mul_overflows(cur.lo, c, &lo) ||
        mul_overflows(cur.hi, c, &hi) || lo < room.lo ||
        hi > room.hi) {
      continue;
    }
    if (!small(target.lo) || !small(target.hi) || c > (Wide)INT64_MAX) {
      continue;
    }
    put(r, x,
        make(ceil_div(target.lo, (uint64_t)c),
             floor_div(target.hi, (uint64_t)c)),
        xv, depth);
    return;
  }
}

static void push_extension(Ranges *r, SmtTerm a0, int is_signed, Ival v,
                           unsigned w, unsigned depth) {
  unsigned iw = width_of(r->ctx, a0);
  int inner = is_signed ? VIEW_SIGNED : VIEW_UNSIGNED;
  Ival target, room = full(inner, iw ? iw : 1u);
  if (!iw || iw > 64u || !fit(v, inner, w, &target)) {
    return;
  }
  Wide lo = target.lo > room.lo ? target.lo : room.lo;
  Wide hi = target.hi < room.hi ? target.hi : room.hi;
  if (lo > hi) {
    r->empty = 1;
    return;
  }
  put(r, a0, make(lo, hi), inner, depth);
}

static void push_extract(Ranges *r, SmtTerm a0, Ival v, unsigned w,
                         unsigned depth) {
  unsigned xw = width_of(r->ctx, a0);
  if (!xw || xw > 64u || xw <= w) {
    return;
  }
  Ival whole = ival(r, a0, depth);
  for (int xv = VIEW_SIGNED; xv >= VIEW_UNSIGNED; xv--) {
    Ival cur, room = full(xv, w), target;
    if (fit(whole, xv, xw, &cur) && cur.lo >= room.lo && cur.hi <= room.hi &&
        fit(v, xv, w, &target)) {
      put(r, a0, target, xv, depth);
      return;
    }
  }
}

static void push_down(Ranges *r, SmtTerm t, Ival v, int view, unsigned w,
                      unsigned depth) {
  SmtCtx *ctx = r->ctx;
  const SmtNode *n = &ctx->nodes[t];
  if (depth > DEPTH) {
    return;
  }
  SmtTerm a0 = n->nargs > 0 ? smt_arg(ctx, t, 0) : 0;
  SmtTerm a1 = n->nargs > 1 ? smt_arg(ctx, t, 1) : 0;
  switch (n->kind) {
  case SMT_K_BVADD:
    for (int side = 0; side < 2; side++) {
      SmtTerm c = side ? a1 : a0, x = side ? a0 : a1;
      if (is_const(ctx, c)) {
        Wide k = const_value(ctx, c, w);
        put_any(r, x, v.lo - k, v.hi - k, depth);
        return;
      }
    }
    return;
  case SMT_K_BVSUB:
    if (is_const(ctx, a1)) {
      Wide k = const_value(ctx, a1, w);
      put_any(r, a0, v.lo + k, v.hi + k, depth);
    } else if (is_const(ctx, a0)) {
      Wide k = const_value(ctx, a0, w);
      put_any(r, a1, k - v.hi, k - v.lo, depth);
    }
    return;
  case SMT_K_BVNEG:
    put_any(r, a0, -v.hi, -v.lo, depth);
    return;
  case SMT_K_BVMUL:
    for (int side = 0; side < 2; side++) {
      SmtTerm c = side ? a1 : a0, x = side ? a0 : a1;
      if (is_const(ctx, c)) {
        Wide k = in_view(norm(const_value(ctx, c, w), const_value(ctx, c, w),
                              w),
                         VIEW_SIGNED, w)
                     .lo;
        if (k > 0) {
          put_scaled(r, x, k, v, w, depth);
        }
        return;
      }
    }
    return;
  case SMT_K_ZEXT:
  case SMT_K_SEXT:
    push_extension(r, a0, n->kind == SMT_K_SEXT, v, w, depth);
    return;
  case SMT_K_EXTRACT:
    if (n->p1 == 0) {
      push_extract(r, a0, v, w, depth);
    }
    return;
  case SMT_K_ITE: {
    int c = truth(r, a0, depth);
    if (c >= 0) {
      put(r, c ? a1 : smt_arg(ctx, t, 2), v, view, depth);
    }
    return;
  }
  default:
    return;
  }
}

static void put(Ranges *r, SmtTerm t, Ival v, int view, unsigned depth) {
  unsigned w = width_of(r->ctx, t);
  if (!w || w > 64u || r->empty || depth > DEPTH ||
      r->ctx->nodes[t].kind == SMT_K_CONST) {
    return;
  }
  uint32_t at = entry_of(r, t);
  if (r->empty) {
    return;
  }
  Ival old = r->entries[at].view[view];
  Ival cur = old.known ? old : full(view, w);
  Wide lo = v.lo > cur.lo ? v.lo : cur.lo;
  Wide hi = v.hi < cur.hi ? v.hi : cur.hi;
  if (lo > hi) {
    r->empty = 1;
    return;
  }
  if (lo == cur.lo && hi == cur.hi) {
    return;
  }
  Ival next = make(lo, hi);
  r->entries[at].view[view] = next;
  r->changed = 1;
  push_down(r, t, next, view, w, depth + 1u);
}

static void less(Ranges *r, SmtTerm a, SmtTerm b, int strict, int view,
                 unsigned depth) {
  unsigned w = width_of(r->ctx, a);
  if (!w || w > 64u) {
    return;
  }
  Ival x = in_view(ival(r, a, depth), view, w);
  Ival y = in_view(ival(r, b, depth), view, w);
  Wide s = strict ? 1 : 0;
  if (x.lo + s > y.hi) {
    r->empty = 1;
    return;
  }
  put(r, a, make(x.lo, y.hi - s), view, depth);
  put(r, b, make(x.lo + s, y.hi), view, depth);
}

static void assert_term(Ranges *r, SmtTerm t, int pol, unsigned depth) {
  SmtCtx *ctx = r->ctx;
  if (depth > DEPTH || r->empty) {
    return;
  }
  int known = truth(r, t, depth);
  if (known >= 0) {
    if (known != pol) {
      r->empty = 1;
    }
    return;
  }
  const SmtNode *n = &ctx->nodes[t];
  SmtTerm a0 = n->nargs > 0 ? smt_arg(ctx, t, 0) : 0;
  SmtTerm a1 = n->nargs > 1 ? smt_arg(ctx, t, 1) : 0;
  switch (n->kind) {
  case SMT_K_NOT:
    assert_term(r, a0, !pol, depth + 1u);
    return;
  case SMT_K_AND:
  case SMT_K_OR: {
    int all = (n->kind == SMT_K_AND) == pol;
    if (all) {
      for (unsigned i = 0; i < n->nargs; i++) {
        assert_term(r, smt_arg(ctx, t, i), pol, depth + 1u);
      }
      return;
    }
    int open = -1;
    for (unsigned i = 0; i < n->nargs; i++) {
      int v = truth(r, smt_arg(ctx, t, i), depth);
      if (v == pol) {
        return;
      }
      if (v < 0) {
        if (open >= 0) {
          return;
        }
        open = (int)i;
      }
    }
    if (open >= 0) {
      assert_term(r, smt_arg(ctx, t, (unsigned)open), pol, depth + 1u);
    }
    return;
  }
  case SMT_K_VAR: {
    uint32_t at = entry_of(r, t);
    if (!r->empty && r->entries[at].fact < 0) {
      r->entries[at].fact = (int8_t)pol;
      r->changed = 1;
    }
    return;
  }
  case SMT_K_EQ: {
    unsigned w = width_of(ctx, a0);
    if (!w) {
      int x = truth(r, a0, depth), y = truth(r, a1, depth);
      if (x >= 0) {
        assert_term(r, a1, pol ? x : !x, depth + 1u);
      } else if (y >= 0) {
        assert_term(r, a0, pol ? y : !y, depth + 1u);
      }
      return;
    }
    if (!pol || w > 64u) {
      return;
    }
    for (int view = 0; view < 2 && !r->empty; view++) {
      Ival x = in_view(ival(r, a0, depth), view, w);
      Ival y = in_view(ival(r, a1, depth), view, w);
      put(r, a0, y, view, depth);
      put(r, a1, x, view, depth);
    }
    return;
  }
  case SMT_K_BVULT:
  case SMT_K_BVULE:
  case SMT_K_BVSLT:
  case SMT_K_BVSLE: {
    int strict = n->kind == SMT_K_BVULT || n->kind == SMT_K_BVSLT;
    int view = n->kind == SMT_K_BVSLT || n->kind == SMT_K_BVSLE
                   ? VIEW_SIGNED
                   : VIEW_UNSIGNED;
    if (pol) {
      less(r, a0, a1, strict, view, depth);
    } else {
      less(r, a1, a0, !strict, view, depth);
    }
    return;
  }
  default:
    return;
  }
}

static void gather(SmtCtx *ctx, SmtTerm formula, Atom **atoms, uint32_t *count,
                   uint32_t *cap) {
  uint32_t wn = 0, wc = 64;
  Atom *work = malloc(wc * sizeof(Atom));
  if (!work) {
    return;
  }
  work[wn].term = formula;
  work[wn++].polarity = 1;
  while (wn) {
    Atom a = work[--wn];
    const SmtNode *n = &ctx->nodes[a.term];
    int split = (n->kind == SMT_K_AND && a.polarity) ||
                (n->kind == SMT_K_OR && !a.polarity);
    if (n->kind == SMT_K_NOT || split) {
      unsigned k = n->kind == SMT_K_NOT ? 1u : n->nargs;
      if (wn + k > wc) {
        wc = (wn + k) * 2u;
        Atom *grown = realloc(work, wc * sizeof(Atom));
        if (!grown) {
          break;
        }
        work = grown;
      }
      for (unsigned i = 0; i < k; i++) {
        Atom next = {smt_arg(ctx, a.term, i),
                     n->kind == SMT_K_NOT ? !a.polarity : a.polarity};
        work[wn++] = next;
      }
      continue;
    }
    if (*count == *cap) {
      *cap = *cap ? *cap * 2u : 64u;
      Atom *grown = realloc(*atoms, *cap * sizeof(Atom));
      if (!grown) {
        break;
      }
      *atoms = grown;
    }
    (*atoms)[(*count)++] = a;
  }
  free(work);
}

static void settle(Ranges *r, const Atom *atoms, uint32_t count,
                   uint32_t rounds) {
  for (uint32_t round = 0; round < rounds && r->empty == 0; round++) {
    r->changed = 0;
    for (uint32_t i = 0; i < count && r->empty == 0; i++) {
      assert_term(r, atoms[i].term, atoms[i].polarity, 0);
    }
    if (!r->changed) {
      break;
    }
    r->gen++;
  }
}

static void ranges_free(Ranges *r) {
  free(r->entries);
  free(r->slots);
  memset(r, 0, sizeof(*r));
}

typedef struct {
  Atom *items;
  uint32_t count;
  uint32_t capacity;
} Atoms;

static void settle_formula(Ranges *ranges, SmtCtx *ctx, SmtTerm formula, Atoms *atoms) {
  memset(ranges, 0, sizeof(*ranges));
  ranges->ctx = ctx;
  gather(ctx, formula, &atoms->items, &atoms->count, &atoms->capacity);
  settle(ranges, atoms->items, atoms->count, ROUNDS);
}

#define POLICIES 4u

static Wide choose(Ival v, unsigned policy) {
  Wide zero = v.lo > 0 ? v.lo : v.hi < 0 ? v.hi : 0;
  switch (policy) {
  case 0:
    return zero;
  case 1:
    return v.lo;
  case 2:
    return v.hi;
  default:
    return v.lo + ((v.hi - v.lo) >> 1);
  }
}

static int atoms_hold(SmtEval *evaluator, const Atoms *atoms) {
  int hold = 1;
  for (uint32_t index = 0; index < atoms->count && hold; index++) {
    SmtBits value;
    hold = smt_eval(evaluator, atoms->items[index].term, &value) &&
           (int)(value.w[0] & 1u) == atoms->items[index].polarity;
  }

  return hold;
}

static int try_policy(
    SmtCtx *ctx,
    SmtTerm formula,
    const Atoms *atoms,
    const SmtTerm *vars,
    unsigned nvars,
    unsigned policy,
    Ranges *base,
    SmtModel *model
) {
  smt_model_free(model);
  smt_model_init(model);
  for (unsigned k = 0; k < nvars; k++) {
    SmtTerm v = vars[k];
    unsigned w = width_of(ctx, v);
    SmtBits bits;
    smt_bits_zero(&bits);
    if (!w) {
      int known = truth(base, v, 0);
      bits.w[0] = known >= 0 ? (uint64_t)known : (policy & 1u);
    } else if (w <= 64u) {
      Ival out;
      Ival now = ival(base, v, 0);
      int view = fit(now, VIEW_SIGNED, w, &out) ? VIEW_SIGNED : VIEW_UNSIGNED;
      Wide x = choose(in_view(now, view, w), policy);
      bits.w[0] = (uint64_t)x;
      if (w < 64u) {
        bits.w[0] &= ((uint64_t)1 << w) - 1u;
      }
    }
    smt_model_set(model, v, &bits);
  }
  SmtEval e;
  smt_eval_init(&e, ctx, model);
  SmtBits value;
  int found = atoms_hold(&e, atoms) && smt_eval(&e, formula, &value) && (value.w[0] & 1u);
  smt_eval_free(&e);
  return found;
}

static unsigned witness_variables(SmtCtx *ctx, SmtTerm formula, SmtTerm **out) {
  SmtTerm *variables = NULL;
  unsigned variable_count = 0;
  for (unsigned capacity = 64;; capacity = variable_count) {
    free(variables);
    variables = malloc(capacity * sizeof(SmtTerm));
    variable_count = variables ? smt_term_free_vars(ctx, formula, variables, capacity) : 0;
    if (!variables || variable_count <= capacity) {
      break;
    }
  }

  for (unsigned index = 0; index < variable_count; index++) {
    if (smt_sort_is_array(ctx, ctx->nodes[variables[index]].sort)) {
      free(variables);
      *out = NULL;
      return UINT32_MAX;
    }
  }

  *out = variables;
  return variable_count;
}

static int find_witness(
    SmtCtx *ctx,
    SmtTerm formula,
    const Atoms *atoms,
    const SmtTerm *variables,
    unsigned variable_count,
    Ranges *base,
    SmtModel *model
) {
  int found = 0;
  for (unsigned policy = 0; policy < POLICIES && !found && !base->empty; policy++) {
    found = try_policy(ctx, formula, atoms, variables, variable_count, policy, base, model);
  }
  return found;
}

SmtResult smt_interval_check(SmtCtx *ctx, SmtTerm formula, int refute, SmtModel *witness) {
  if (!formula || smt_ctx_error(ctx, NULL) || (!refute && !witness)) {
    return SMT_UNKNOWN;
  }

  if (formula == ctx->bool_false) {
    return refute ? SMT_UNSAT : SMT_UNKNOWN;
  }

  SmtTerm *variables = NULL;
  unsigned variable_count = 0;
  if (!refute) {
    variable_count = witness_variables(ctx, formula, &variables);
    if (variable_count == UINT32_MAX) {
      return SMT_UNKNOWN;
    }
  }

  Ranges base;
  Atoms atoms = {NULL, 0, 0};
  settle_formula(&base, ctx, formula, &atoms);
  SmtResult result = SMT_UNKNOWN;
  if (refute && base.empty == 1) {
    result = SMT_UNSAT;
  } else if (witness && !base.empty) {
    if (refute) {
      variable_count = witness_variables(ctx, formula, &variables);
    }

    if (variable_count != UINT32_MAX &&
        find_witness(ctx, formula, &atoms, variables, variable_count, &base, witness)) {
      result = SMT_SAT;
    }
  }

  free(variables);
  free(atoms.items);
  ranges_free(&base);
  return result;
}
