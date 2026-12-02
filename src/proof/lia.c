#include "lia.h"
#include <stdlib.h>
#include <string.h>

#define LIA_MAX_BITS (LIA_LIMBS * 32u - 2u)

static void big_trim(LiaBig *a) {
  while (a->len && !a->d[a->len - 1u]) {
    a->len--;
  }
  if (!a->len) {
    a->neg = 0;
  }
}

static void big_put(LiaBig *r, const LiaBig *t) {
  r->neg = t->neg;
  r->len = t->len;
  for (unsigned i = 0; i < t->len; i++) {
    r->d[i] = t->d[i];
  }
}

static unsigned big_bits(const LiaBig *a) {
  return a->len ? (a->len - 1u) * 32u + 32u -
                      (unsigned)__builtin_clz(a->d[a->len - 1u])
                : 0u;
}

static int mag_cmp(const LiaBig *a, const LiaBig *b) {
  if (a->len != b->len) {
    return a->len < b->len ? -1 : 1;
  }
  for (unsigned i = a->len; i-- > 0;) {
    if (a->d[i] != b->d[i]) {
      return a->d[i] < b->d[i] ? -1 : 1;
    }
  }
  return 0;
}

static int fits64(const LiaBig *a) { return a->len <= 2u; }

static uint64_t low64(const LiaBig *a) {
  uint64_t v = a->len > 0 ? a->d[0] : 0u;
  if (a->len > 1) {
    v |= (uint64_t)a->d[1] << 32;
  }
  return v;
}

static void set_mag64(LiaBig *a, uint64_t v) {
  a->d[0] = (uint32_t)v;
  a->d[1] = (uint32_t)(v >> 32);
  a->len = v >> 32 ? 2u : v ? 1u : 0u;
}

static int fits128(const LiaBig *a) { return a->len <= 4u; }

static unsigned __int128 low128(const LiaBig *a) {
  unsigned __int128 v = 0;
  for (unsigned i = a->len; i-- > 0;) {
    v = (v << 32) | a->d[i];
  }
  return v;
}

static void set_mag128(LiaBig *a, unsigned __int128 v) {
  a->len = 0;
  while (v) {
    a->d[a->len++] = (uint32_t)v;
    v >>= 32;
  }
}

static unsigned ctz128(unsigned __int128 v) {
  uint64_t lo = (uint64_t)v;
  return lo ? (unsigned)__builtin_ctzll(lo)
            : 64u + (unsigned)__builtin_ctzll((uint64_t)(v >> 64));
}

static unsigned __int128 gcd128(unsigned __int128 x, unsigned __int128 y) {
  if (!x) {
    return y;
  }
  if (!y) {
    return x;
  }
  unsigned shift = ctz128(x | y);
  x >>= ctz128(x);
  while (y) {
    y >>= ctz128(y);
    if (x > y) {
      unsigned __int128 t = x;
      x = y;
      y = t;
    }
    y -= x;
  }
  return x << shift;
}

static void mag_add(LiaBig *out, const LiaBig *a, const LiaBig *b) {
  unsigned n = a->len > b->len ? a->len : b->len;
  uint64_t carry = 0;
  for (unsigned i = 0; i < n; i++) {
    uint64_t s = carry;
    s += i < a->len ? a->d[i] : 0u;
    s += i < b->len ? b->d[i] : 0u;
    out->d[i] = (uint32_t)s;
    carry = s >> 32;
  }
  out->len = n;
  if (carry && n < LIA_LIMBS) {
    out->d[n] = (uint32_t)carry;
    out->len = n + 1u;
  } else if (carry) {
    out->len = LIA_LIMBS + 1u;
  }
}

static void mag_sub(LiaBig *out, const LiaBig *a, const LiaBig *b) {
  int64_t borrow = 0;
  for (unsigned i = 0; i < a->len; i++) {
    int64_t s = (int64_t)a->d[i] - (i < b->len ? b->d[i] : 0u) - borrow;
    borrow = s < 0;
    out->d[i] = (uint32_t)(s + (borrow ? ((int64_t)1 << 32) : 0));
  }
  out->len = a->len;
  big_trim(out);
}

static void mag_divmod(LiaBig *q, LiaBig *r, const LiaBig *a,
                       const LiaBig *b) {
  LiaBig quot, rem;
  quot.neg = 0;
  rem.neg = 0;
  if (fits64(a) && fits64(b)) {
    uint64_t x = low64(a), y = low64(b);
    set_mag64(&quot, x / y);
    set_mag64(&rem, x % y);
  } else if (b->len == 1u) {
    uint64_t div = b->d[0], carry = 0;
    for (unsigned i = a->len; i-- > 0;) {
      uint64_t cur = (carry << 32) | a->d[i];
      quot.d[i] = (uint32_t)(cur / div);
      carry = cur % div;
    }
    quot.len = a->len;
    big_trim(&quot);
    set_mag64(&rem, carry);
  } else {
    quot.len = a->len;
    for (unsigned i = 0; i < quot.len; i++) {
      quot.d[i] = 0;
    }
    rem.len = 0;
    for (unsigned i = big_bits(a); i-- > 0;) {
      uint32_t top = 0;
      for (unsigned k = 0; k < rem.len; k++) {
        uint32_t next = rem.d[k] >> 31;
        rem.d[k] = (rem.d[k] << 1) | top;
        top = next;
      }
      if (top) {
        rem.d[rem.len++] = top;
      }
      if ((a->d[i / 32u] >> (i % 32u)) & 1u) {
        if (!rem.len) {
          rem.len = 1;
          rem.d[0] = 0;
        }
        rem.d[0] |= 1u;
      }
      if (mag_cmp(&rem, b) >= 0) {
        mag_sub(&rem, &rem, b);
        quot.d[i / 32u] |= 1u << (i % 32u);
      }
    }
    big_trim(&quot);
  }
  if (q) {
    big_put(q, &quot);
  }
  if (r) {
    big_put(r, &rem);
  }
}

void lia_big_zero(LiaBig *a) {
  a->neg = 0;
  a->len = 0;
}

void lia_big_from_u64(LiaBig *a, uint64_t v) {
  a->neg = 0;
  set_mag64(a, v);
}

void lia_big_from_i64(LiaBig *a, int64_t v) {
  uint64_t m = v < 0 ? (uint64_t)0 - (uint64_t)v : (uint64_t)v;
  lia_big_from_u64(a, m);
  a->neg = v < 0;
}

void lia_big_pow2(LiaBig *a, unsigned k) {
  lia_big_zero(a);
  if (k < LIA_LIMBS * 32u) {
    a->len = k / 32u + 1u;
    for (unsigned i = 0; i < a->len; i++) {
      a->d[i] = 0;
    }
    a->d[k / 32u] = 1u << (k % 32u);
  }
}

int lia_big_is_zero(const LiaBig *a) { return a->len == 0; }

int lia_big_cmp(const LiaBig *a, const LiaBig *b) {
  int an = a->neg && a->len, bn = b->neg && b->len;
  if (an != bn) {
    return an ? -1 : 1;
  }
  int c = mag_cmp(a, b);
  return an ? -c : c;
}

int lia_big_add(LiaBig *r, const LiaBig *a, const LiaBig *b) {
  LiaBig out;
  if (a->neg == b->neg || !a->len || !b->len) {
    int neg = a->len ? a->neg : b->neg;
    if (fits64(a) && fits64(b)) {
      uint64_t x = low64(a), y = low64(b), s = x + y;
      out.neg = neg;
      set_mag64(&out, s);
      if (s < x) {
        out.d[2] = 1;
        out.len = 3;
      }
      big_trim(&out);
      big_put(r, &out);
      return 1;
    }
    mag_add(&out, a, b);
    if (out.len > LIA_LIMBS) {
      return 0;
    }
    out.neg = neg;
  } else if (mag_cmp(a, b) >= 0) {
    mag_sub(&out, a, b);
    out.neg = a->neg;
  } else {
    mag_sub(&out, b, a);
    out.neg = b->neg;
  }
  big_trim(&out);
  if (big_bits(&out) > LIA_MAX_BITS) {
    return 0;
  }
  big_put(r, &out);
  return 1;
}

void lia_big_neg(LiaBig *r, const LiaBig *a) {
  big_put(r, a);
  r->neg = a->len ? !a->neg : 0;
}

int lia_big_sub(LiaBig *r, const LiaBig *a, const LiaBig *b) {
  LiaBig nb;
  lia_big_neg(&nb, b);
  return lia_big_add(r, a, &nb);
}

int lia_big_mul(LiaBig *r, const LiaBig *a, const LiaBig *b) {
  if (big_bits(a) + big_bits(b) > LIA_MAX_BITS) {
    return 0;
  }
  LiaBig out;
  out.neg = (a->neg != b->neg) && a->len && b->len;
  if (fits64(a) && fits64(b)) {
    set_mag128(&out, (unsigned __int128)low64(a) * low64(b));
    out.neg = (a->neg != b->neg) && out.len;
    big_put(r, &out);
    return 1;
  }
  unsigned n = a->len + b->len;
  uint64_t acc[LIA_LIMBS * 2u];
  for (unsigned i = 0; i < n; i++) {
    acc[i] = 0;
  }
  for (unsigned i = 0; i < a->len; i++) {
    if (!a->d[i]) {
      continue;
    }
    uint64_t carry = 0;
    for (unsigned j = 0; j < b->len; j++) {
      uint64_t cur = acc[i + j] + (uint64_t)a->d[i] * b->d[j] + carry;
      acc[i + j] = cur & 0xffffffffu;
      carry = cur >> 32;
    }
    for (unsigned k = i + b->len; carry && k < n; k++) {
      uint64_t cur = acc[k] + carry;
      acc[k] = cur & 0xffffffffu;
      carry = cur >> 32;
    }
  }
  out.len = n < LIA_LIMBS ? n : LIA_LIMBS;
  for (unsigned i = 0; i < out.len; i++) {
    out.d[i] = (uint32_t)acc[i];
  }
  big_trim(&out);
  out.neg = (a->neg != b->neg) && out.len;
  big_put(r, &out);
  return 1;
}

int lia_big_floordiv(LiaBig *q, const LiaBig *a, const LiaBig *b) {
  if (!b->len || b->neg) {
    return 0;
  }
  LiaBig quot, rem;
  mag_divmod(&quot, &rem, a, b);
  quot.neg = 0;
  if (a->neg && a->len) {
    if (rem.len) {
      LiaBig one, sum;
      lia_big_from_u64(&one, 1);
      mag_add(&sum, &quot, &one);
      if (sum.len > LIA_LIMBS) {
        sum.len = LIA_LIMBS;
      }
      big_put(&quot, &sum);
      big_trim(&quot);
    }
    quot.neg = quot.len != 0;
  }
  big_put(q, &quot);
  return 1;
}

static uint64_t gcd64(uint64_t x, uint64_t y) {
  if (!x) {
    return y;
  }
  if (!y) {
    return x;
  }
  unsigned shift = (unsigned)__builtin_ctzll(x | y);
  x >>= __builtin_ctzll(x);
  while (y) {
    y >>= __builtin_ctzll(y);
    if (x > y) {
      uint64_t t = x;
      x = y;
      y = t;
    }
    y -= x;
  }
  return x << shift;
}

static void mag_shr1(LiaBig *a) {
  for (unsigned i = 0; i < a->len; i++) {
    a->d[i] = (a->d[i] >> 1) |
              (i + 1u < a->len ? a->d[i + 1u] << 31 : 0u);
  }
  big_trim(a);
}

static void mag_shl1(LiaBig *a) {
  uint32_t top = 0;
  for (unsigned i = 0; i < a->len; i++) {
    uint32_t next = a->d[i] >> 31;
    a->d[i] = (a->d[i] << 1) | top;
    top = next;
  }
  if (top && a->len < LIA_LIMBS) {
    a->d[a->len++] = top;
  }
}

void lia_big_gcd(LiaBig *r, const LiaBig *a, const LiaBig *b) {
  LiaBig x, y;
  big_put(&x, a);
  big_put(&y, b);
  x.neg = 0;
  y.neg = 0;
  if (fits64(&x) && fits64(&y)) {
    lia_big_from_u64(r, gcd64(low64(&x), low64(&y)));
    return;
  }
  if (fits128(&x) && fits128(&y)) {
    r->neg = 0;
    set_mag128(r, gcd128(low128(&x), low128(&y)));
    return;
  }
  if (!x.len) {
    big_put(r, &y);
    return;
  }
  if (!y.len) {
    big_put(r, &x);
    return;
  }
  unsigned shift = 0;
  while (!((x.d[0] | y.d[0]) & 1u)) {
    mag_shr1(&x);
    mag_shr1(&y);
    shift++;
  }
  while (!(x.d[0] & 1u)) {
    mag_shr1(&x);
  }
  while (y.len) {
    while (!(y.d[0] & 1u)) {
      mag_shr1(&y);
    }
    if (mag_cmp(&x, &y) > 0) {
      LiaBig t = x;
      x = y;
      y = t;
    }
    mag_sub(&y, &y, &x);
  }
  while (shift--) {
    mag_shl1(&x);
  }
  big_put(r, &x);
}

int lia_big_to_i64(const LiaBig *a, int64_t *out) {
  if (big_bits(a) > 63) {
    return 0;
  }
  int64_t v = (int64_t)low64(a);
  *out = a->neg ? -v : v;
  return 1;
}

typedef struct {
  LiaBig *c;
  LiaBig b;
} LiaRow;

struct LiaSystem {
  unsigned nvars;
  unsigned var_cap;
  LiaRow *rows;
  size_t nrows;
  size_t cap;
};

LiaSystem *lia_new(unsigned nvars) {
  LiaSystem *s = calloc(1, sizeof(LiaSystem));
  s->nvars = nvars;
  s->var_cap = nvars < 8 ? 8 : nvars;
  return s;
}

static void row_free(LiaRow *r) { free(r->c); }

void lia_free(LiaSystem *s) {
  if (!s) {
    return;
  }
  for (size_t i = 0; i < s->nrows; i++) {
    row_free(&s->rows[i]);
  }
  free(s->rows);
  free(s);
}

unsigned lia_var_count(const LiaSystem *s) { return s->nvars; }

unsigned lia_add_var(LiaSystem *s) {
  unsigned v = s->nvars++;
  if (s->nvars > s->var_cap) {
    unsigned cap = s->var_cap * 2;
    for (size_t i = 0; i < s->nrows; i++) {
      s->rows[i].c = realloc(s->rows[i].c, cap * sizeof(LiaBig));
      for (unsigned k = s->var_cap; k < cap; k++) {
        lia_big_zero(&s->rows[i].c[k]);
      }
    }
    s->var_cap = cap;
  }
  for (size_t i = 0; i < s->nrows; i++) {
    lia_big_zero(&s->rows[i].c[v]);
  }
  return v;
}

static LiaRow *push_row(LiaSystem *s) {
  if (s->nrows == s->cap) {
    s->cap = s->cap ? s->cap * 2 : 32;
    s->rows = realloc(s->rows, s->cap * sizeof(LiaRow));
  }
  LiaRow *r = &s->rows[s->nrows++];
  r->c = malloc(s->var_cap * sizeof(LiaBig));
  for (unsigned k = 0; k < s->var_cap; k++) {
    lia_big_zero(&r->c[k]);
  }
  lia_big_zero(&r->b);
  return r;
}

void lia_add_le(LiaSystem *s, const LiaBig *coeffs, const LiaBig *rhs) {
  LiaRow *r = push_row(s);
  for (unsigned k = 0; k < s->nvars; k++) {
    big_put(&r->c[k], &coeffs[k]);
  }
  big_put(&r->b, rhs);
}

LiaSystem *lia_copy(const LiaSystem *s) {
  LiaSystem *c = lia_new(s->nvars);
  c->var_cap = s->var_cap;
  for (size_t i = 0; i < s->nrows; i++) {
    LiaRow *r = push_row(c);
    for (unsigned k = 0; k < s->nvars; k++) {
      big_put(&r->c[k], &s->rows[i].c[k]);
    }
    big_put(&r->b, &s->rows[i].b);
  }
  return c;
}

enum { ROW_OK, ROW_TRIVIAL, ROW_CONTRADICTION, ROW_OVERFLOW };

static int row_normalize(LiaRow *r, unsigned nvars) {
  LiaBig g;
  lia_big_zero(&g);
  for (unsigned i = 0; i < nvars; i++) {
    if (!lia_big_is_zero(&r->c[i])) {
      lia_big_gcd(&g, &g, &r->c[i]);
    }
  }
  if (lia_big_is_zero(&g)) {
    LiaBig zero;
    lia_big_zero(&zero);
    return lia_big_cmp(&r->b, &zero) < 0 ? ROW_CONTRADICTION : ROW_TRIVIAL;
  }
  LiaBig one;
  lia_big_from_u64(&one, 1);
  if (lia_big_cmp(&g, &one) != 0) {
    for (unsigned i = 0; i < nvars; i++) {
      if (!lia_big_is_zero(&r->c[i])) {
        int neg = r->c[i].neg;
        LiaBig q;
        LiaBig mag;
        big_put(&mag, &r->c[i]);
        mag.neg = 0;
        lia_big_floordiv(&q, &mag, &g);
        q.neg = neg && !lia_big_is_zero(&q);
        big_put(&r->c[i], &q);
      }
    }
    LiaBig q;
    if (!lia_big_floordiv(&q, &r->b, &g)) {
      return ROW_OVERFLOW;
    }
    big_put(&r->b, &q);
  }
  return ROW_OK;
}

static int rows_same_lhs(const LiaRow *a, const LiaRow *b, unsigned nvars) {
  for (unsigned i = 0; i < nvars; i++) {
    if (lia_big_cmp(&a->c[i], &b->c[i]) != 0) {
      return 0;
    }
  }
  return 1;
}

#define LIA_MAX_ROWS 2000u

static LiaVerdict row_verdict(int st) {
  return st == ROW_CONTRADICTION ? LIA_INFEASIBLE : LIA_TOO_BIG;
}

static LiaVerdict normalize_rows(LiaSystem *s) {
  LiaVerdict verdict = LIA_FEASIBLE_OR_UNKNOWN;
  size_t j = 0;
  for (size_t i = 0; i < s->nrows; i++) {
    int st = row_normalize(&s->rows[i], s->nvars);
    if (st == ROW_CONTRADICTION || st == ROW_OVERFLOW) {
      verdict = row_verdict(st);
      for (size_t k = i; k < s->nrows; k++) {
        s->rows[j++] = s->rows[k];
      }
      break;
    }
    if (st == ROW_TRIVIAL) {
      row_free(&s->rows[i]);
      continue;
    }
    s->rows[j++] = s->rows[i];
  }
  s->nrows = j;
  return verdict;
}

static int big_is_negation(const LiaBig *a, const LiaBig *b) {
  if (a->len != b->len) {
    return 0;
  }
  if (a->len && (a->neg != 0) == (b->neg != 0)) {
    return 0;
  }
  return memcmp(a->d, b->d, a->len * sizeof(uint32_t)) == 0;
}

static unsigned equality_unit(const LiaSystem *s, const LiaRow *ra,
                              const LiaRow *rb) {
  unsigned n = s->nvars;
  if (!big_is_negation(&ra->b, &rb->b)) {
    return n;
  }
  unsigned unit = n;
  for (unsigned k = 0; k < n; k++) {
    if (!big_is_negation(&ra->c[k], &rb->c[k])) {
      return n;
    }
    if (unit == n && ra->c[k].len == 1u && ra->c[k].d[0] == 1u) {
      unit = k;
    }
  }
  return unit;
}

static int substitute_row(LiaRow *r, const LiaRow *eq, unsigned unit,
                          unsigned n) {
  LiaBig f;
  big_put(&f, &r->c[unit]);
  if (!eq->c[unit].neg) {
    lia_big_neg(&f, &f);
  }
  int ok = 1;
  for (unsigned v = 0; v < n && ok; v++) {
    if (!eq->c[v].len) {
      continue;
    }
    LiaBig prod;
    ok = lia_big_mul(&prod, &eq->c[v], &f) &&
         lia_big_add(&r->c[v], &r->c[v], &prod);
  }
  LiaBig prod;
  ok = ok && lia_big_mul(&prod, &eq->b, &f) && lia_big_add(&r->b, &r->b, &prod);
  return ok ? row_normalize(r, n) : ROW_OVERFLOW;
}

static uint64_t big_hash(uint64_t h, const LiaBig *a, int flip) {
  int neg = a->len && ((a->neg != 0) != flip);
  h = (h ^ (uint64_t)(neg + 2u * a->len)) * 0x100000001B3ull;
  for (unsigned i = 0; i < a->len; i++) {
    h = (h ^ a->d[i]) * 0x100000001B3ull;
  }
  return h;
}

static uint64_t row_hash(const LiaSystem *s, const LiaRow *r, int flip) {
  uint64_t h = big_hash(0xCBF29CE484222325ull, &r->b, flip);
  for (unsigned k = 0; k < s->nvars; k++) {
    h = big_hash(h, &r->c[k], flip);
  }
  return h;
}

static void row_keys(const LiaSystem *s, size_t i, uint64_t *keys) {
  keys[2u * i] = row_hash(s, &s->rows[i], 0);
  keys[2u * i + 1u] = row_hash(s, &s->rows[i], 1);
}

static void move_row(LiaSystem *s, uint64_t *keys, size_t to, size_t from) {
  s->rows[to] = s->rows[from];
  keys[2u * to] = keys[2u * from];
  keys[2u * to + 1u] = keys[2u * from + 1u];
}

static LiaVerdict substitute_equality(LiaSystem *s, uint64_t *keys, size_t a,
                                      size_t b, unsigned unit) {
  unsigned n = s->nvars;
  LiaVerdict verdict = LIA_FEASIBLE_OR_UNKNOWN;
  LiaRow eq;
  eq.c = malloc(s->var_cap * sizeof(LiaBig));
  for (unsigned k = 0; k < n; k++) {
    big_put(&eq.c[k], &s->rows[a].c[k]);
  }
  big_put(&eq.b, &s->rows[a].b);
  row_free(&s->rows[b]);
  row_free(&s->rows[a]);
  move_row(s, keys, b, --s->nrows);
  move_row(s, keys, a, --s->nrows);
  size_t keep = 0;
  size_t k = 0;
  for (; k < s->nrows; k++) {
    LiaRow *r = &s->rows[k];
    if (!lia_big_is_zero(&r->c[unit])) {
      int st = substitute_row(r, &eq, unit, n);
      if (st == ROW_CONTRADICTION || st == ROW_OVERFLOW) {
        verdict = row_verdict(st);
        break;
      }
      if (st == ROW_TRIVIAL) {
        row_free(r);
        continue;
      }
      row_keys(s, k, keys);
    }
    move_row(s, keys, keep++, k);
  }
  for (; k < s->nrows; k++) {
    move_row(s, keys, keep++, k);
  }
  s->nrows = keep;
  free(eq.c);
  return verdict;
}

static LiaVerdict substitute_equalities(LiaSystem *s) {
  LiaVerdict verdict = LIA_FEASIBLE_OR_UNKNOWN;
  uint64_t *keys = malloc((s->nrows ? s->nrows : 1u) * 2u * sizeof(uint64_t));
  for (size_t i = 0; i < s->nrows; i++) {
    row_keys(s, i, keys);
  }
  for (int changed = 1; changed && verdict == LIA_FEASIBLE_OR_UNKNOWN;) {
    changed = 0;
    for (size_t a = 0; a < s->nrows && !changed; a++) {
      for (size_t b = a + 1; b < s->nrows && !changed; b++) {
        if (keys[2u * a] != keys[2u * b + 1u]) {
          continue;
        }
        unsigned unit = equality_unit(s, &s->rows[a], &s->rows[b]);
        if (unit == s->nvars) {
          continue;
        }
        verdict = substitute_equality(s, keys, a, b, unit);
        changed = 1;
      }
    }
  }
  free(keys);
  return verdict;
}

static int pick_variable(const LiaSystem *s, unsigned char *gone,
                         unsigned *out) {
  long best = 0;
  int found = 0;
  for (unsigned v = 0; v < s->nvars; v++) {
    if (gone[v]) {
      continue;
    }
    long pos = 0, neg = 0;
    for (size_t i = 0; i < s->nrows; i++) {
      if (!lia_big_is_zero(&s->rows[i].c[v])) {
        neg += s->rows[i].c[v].neg != 0;
        pos += s->rows[i].c[v].neg == 0;
      }
    }
    if (pos + neg == 0) {
      gone[v] = 1;
      continue;
    }
    long cost = pos * neg - pos - neg;
    if (!found || cost < best) {
      best = cost;
      *out = v;
      found = 1;
    }
  }
  return found;
}

static int combine_rows(LiaRow *r, const LiaRow *rp, const LiaRow *rq,
                        unsigned v, unsigned n) {
  LiaBig fp, fq;
  big_put(&fp, &rq->c[v]);
  big_put(&fq, &rp->c[v]);
  fp.neg = 0;
  int ok = 1;
  for (unsigned k = 0; k < n && ok; k++) {
    if (!rp->c[k].len && !rq->c[k].len) {
      continue;
    }
    LiaBig x, y;
    ok = lia_big_mul(&x, &rp->c[k], &fp) && lia_big_mul(&y, &rq->c[k], &fq) &&
         lia_big_add(&r->c[k], &x, &y);
  }
  LiaBig x, y;
  ok = ok && lia_big_mul(&x, &rp->b, &fp) && lia_big_mul(&y, &rq->b, &fq) &&
       lia_big_add(&r->b, &x, &y);
  lia_big_zero(&r->c[v]);
  return ok ? row_normalize(r, n) : ROW_OVERFLOW;
}

static void drop_duplicate_row(LiaSystem *s) {
  LiaRow *r = &s->rows[s->nrows - 1u];
  for (size_t e = 0; e + 1 < s->nrows; e++) {
    if (rows_same_lhs(&s->rows[e], r, s->nvars)) {
      if (lia_big_cmp(&r->b, &s->rows[e].b) < 0) {
        big_put(&s->rows[e].b, &r->b);
      }
      row_free(r);
      s->nrows--;
      return;
    }
  }
}

static LiaVerdict eliminate_variable(LiaSystem *s, unsigned v) {
  unsigned n = s->nvars;
  LiaVerdict verdict = LIA_FEASIBLE_OR_UNKNOWN;
  size_t old = s->nrows;
  LiaRow *rows = s->rows;
  s->rows = NULL;
  s->nrows = 0;
  s->cap = 0;
  for (size_t i = 0; i < old; i++) {
    if (lia_big_is_zero(&rows[i].c[v])) {
      if (s->nrows == s->cap) {
        s->cap = s->cap ? s->cap * 2 : 32;
        s->rows = realloc(s->rows, s->cap * sizeof(LiaRow));
      }
      s->rows[s->nrows++] = rows[i];
      rows[i].c = NULL;
    }
  }
  for (size_t p = 0; p < old && verdict == LIA_FEASIBLE_OR_UNKNOWN; p++) {
    if (!rows[p].c || lia_big_is_zero(&rows[p].c[v]) || rows[p].c[v].neg) {
      continue;
    }
    for (size_t q = 0; q < old; q++) {
      if (!rows[q].c || lia_big_is_zero(&rows[q].c[v]) || !rows[q].c[v].neg) {
        continue;
      }
      if (s->nrows >= LIA_MAX_ROWS) {
        verdict = LIA_TOO_BIG;
        break;
      }
      int st = combine_rows(push_row(s), &rows[p], &rows[q], v, n);
      if (st == ROW_CONTRADICTION || st == ROW_OVERFLOW) {
        verdict = row_verdict(st);
        break;
      }
      if (st == ROW_TRIVIAL) {
        row_free(&s->rows[s->nrows - 1u]);
        s->nrows--;
        continue;
      }
      drop_duplicate_row(s);
    }
  }
  for (size_t i = 0; i < old; i++) {
    row_free(&rows[i]);
  }
  free(rows);
  return verdict;
}

LiaVerdict lia_check(const LiaSystem *input) {
  LiaSystem *s = lia_copy(input);
  LiaVerdict verdict = normalize_rows(s);
  if (verdict == LIA_FEASIBLE_OR_UNKNOWN) {
    verdict = substitute_equalities(s);
  }
  unsigned char *gone = calloc(s->nvars ? s->nvars : 1, 1);
  unsigned v;
  while (verdict == LIA_FEASIBLE_OR_UNKNOWN && pick_variable(s, gone, &v)) {
    gone[v] = 1;
    verdict = eliminate_variable(s, v);
  }
  free(gone);
  lia_free(s);
  return verdict;
}
