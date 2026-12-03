#include "codegen/binary/riscv_mir_range.h"

RmRange rm_range_make(int64_t lo, int64_t hi) {
  RmRange r;
  r.lo = lo;
  r.hi = hi;
  return r;
}

RmRange rm_range_full(void) { return rm_range_make(INT64_MIN, INT64_MAX); }

RmRange rm_range_none(void) { return rm_range_make(1, 0); }

RmRange rm_range_point(int64_t v) { return rm_range_make(v, v); }

int rm_range_empty(RmRange r) { return r.lo > r.hi; }

int rm_range_is_full(RmRange r) {
  return r.lo == INT64_MIN && r.hi == INT64_MAX;
}

int rm_range_same(RmRange a, RmRange b) {
  if (rm_range_empty(a) || rm_range_empty(b)) {
    return rm_range_empty(a) && rm_range_empty(b);
  }
  return a.lo == b.lo && a.hi == b.hi;
}

RmRange rm_range_join(RmRange a, RmRange b) {
  if (rm_range_empty(a)) {
    return b;
  }
  if (rm_range_empty(b)) {
    return a;
  }
  return rm_range_make(a.lo < b.lo ? a.lo : b.lo, a.hi > b.hi ? a.hi : b.hi);
}

RmRange rm_range_meet(RmRange a, RmRange b) {
  if (rm_range_empty(a) || rm_range_empty(b)) {
    return rm_range_none();
  }
  return rm_range_make(a.lo > b.lo ? a.lo : b.lo, a.hi < b.hi ? a.hi : b.hi);
}

int rm_range_within(RmRange a, RmRange b) {
  return rm_range_empty(a) || (!rm_range_empty(b) && a.lo >= b.lo &&
                               a.hi <= b.hi);
}

RmRange rm_range_width(int width, int is_unsigned) {
  int bits = width * 8;
  if (width >= RV_SLOT || width <= 0) {
    return rm_range_full();
  }
  if (is_unsigned) {
    return rm_range_make(0, ((int64_t)1 << bits) - 1);
  }
  return rm_range_make(-((int64_t)1 << (bits - 1)),
                       ((int64_t)1 << (bits - 1)) - 1);
}

RmRange rm_range_fit(RmRange r, RmRange type) {
  if (rm_range_empty(r)) {
    return r;
  }
  return rm_range_within(r, type) ? r : type;
}

int rm_range_add_ok(int64_t a, int64_t b, int64_t *out) {
  if ((b > 0 && a > INT64_MAX - b) || (b < 0 && a < INT64_MIN - b)) {
    return 0;
  }
  *out = a + b;
  return 1;
}

static int rm_range_sub_ok(int64_t a, int64_t b, int64_t *out) {
  if ((b < 0 && a > INT64_MAX + b) || (b > 0 && a < INT64_MIN + b)) {
    return 0;
  }
  *out = a - b;
  return 1;
}

int rm_range_mul_ok(int64_t a, int64_t b, int64_t *out) {
  int over;
  if (a == 0 || b == 0) {
    *out = 0;
    return 1;
  }
  if (a > 0) {
    over = b > 0 ? a > INT64_MAX / b : b < INT64_MIN / a;
  } else {
    over = b > 0 ? a < INT64_MIN / b : b < INT64_MAX / a;
  }
  if (over) {
    return 0;
  }
  *out = a * b;
  return 1;
}

RmRange rm_range_add(RmRange a, RmRange b) {
  RmRange r;
  if (!rm_range_add_ok(a.lo, b.lo, &r.lo) ||
      !rm_range_add_ok(a.hi, b.hi, &r.hi)) {
    return rm_range_full();
  }
  return r;
}

RmRange rm_range_sub(RmRange a, RmRange b) {
  RmRange r;
  if (!rm_range_sub_ok(a.lo, b.hi, &r.lo) ||
      !rm_range_sub_ok(a.hi, b.lo, &r.hi)) {
    return rm_range_full();
  }
  return r;
}

RmRange rm_range_mul(RmRange a, RmRange b) {
  int64_t p[4];
  RmRange r;
  int k;
  if (!rm_range_mul_ok(a.lo, b.lo, &p[0]) ||
      !rm_range_mul_ok(a.lo, b.hi, &p[1]) ||
      !rm_range_mul_ok(a.hi, b.lo, &p[2]) ||
      !rm_range_mul_ok(a.hi, b.hi, &p[3])) {
    return rm_range_full();
  }
  r = rm_range_point(p[0]);
  for (k = 1; k < 4; k++) {
    r = rm_range_join(r, rm_range_point(p[k]));
  }
  return r;
}

RmRange rm_range_negate(RmRange a) {
  if (a.lo == INT64_MIN) {
    return rm_range_full();
  }
  return rm_range_make(-a.hi, -a.lo);
}

RmRange rm_range_invert(RmRange a) { return rm_range_make(~a.hi, ~a.lo); }

static int64_t rm_range_mask(int64_t top) {
  int64_t mask = 0;
  while (mask < top) {
    mask = mask * 2 + 1;
  }
  return mask;
}

static int64_t rm_range_reach(RmRange a) {
  int64_t low = a.lo < 0 ? ~a.lo : a.lo;
  int64_t high = a.hi < 0 ? ~a.hi : a.hi;
  return low > high ? low : high;
}

static RmRange rm_range_bits(RmRange a, RmRange b) {
  int64_t ra = rm_range_reach(a);
  int64_t rb = rm_range_reach(b);
  int64_t mask = rm_range_mask(ra > rb ? ra : rb);
  return rm_range_make(a.lo < 0 || b.lo < 0 ? ~mask : 0, mask);
}

RmRange rm_range_and(RmRange a, RmRange b) {
  if (a.lo >= 0 && b.lo >= 0) {
    return rm_range_make(0, a.hi < b.hi ? a.hi : b.hi);
  }
  if (a.lo >= 0) {
    return rm_range_make(0, a.hi);
  }
  if (b.lo >= 0) {
    return rm_range_make(0, b.hi);
  }
  return rm_range_bits(a, b);
}

RmRange rm_range_or(RmRange a, RmRange b) {
  RmRange r = rm_range_bits(a, b);
  if (a.lo >= 0 && b.lo >= 0) {
    r.lo = a.lo > b.lo ? a.lo : b.lo;
  }
  return r;
}

RmRange rm_range_xor(RmRange a, RmRange b) { return rm_range_bits(a, b); }

static int64_t rm_range_floor_shift(int64_t v, int k) {
  return v >= 0 ? v >> k : ~((~v) >> k);
}

RmRange rm_range_shift_left(RmRange a, RmRange b, int bits) {
  if (b.lo != b.hi || b.lo < 0 || b.lo >= bits || b.lo > 62) {
    return rm_range_full();
  }
  return rm_range_mul(a, rm_range_point((int64_t)1 << b.lo));
}

static RmRange rm_range_shift_any(RmRange a, int is_unsigned) {
  if (a.lo >= 0) {
    return rm_range_make(0, a.hi);
  }
  if (is_unsigned) {
    return rm_range_full();
  }
  return rm_range_make(a.lo, a.hi < 0 ? -1 : a.hi);
}

RmRange rm_range_shift_right(RmRange a, RmRange b, int bits,
                             int is_unsigned) {
  int k;
  if (b.lo != b.hi) {
    return rm_range_shift_any(a, is_unsigned);
  }
  if (b.lo < 0 || b.lo >= bits) {
    return rm_range_full();
  }
  k = (int)b.lo;
  if (k == 0) {
    return a;
  }
  if (is_unsigned && a.lo < 0) {
    return rm_range_make(0, INT64_MAX >> (k - 1));
  }
  return rm_range_make(rm_range_floor_shift(a.lo, k),
                       rm_range_floor_shift(a.hi, k));
}

static int64_t rm_range_magnitude(RmRange a) {
  int64_t low = a.lo < 0 ? -a.lo : a.lo;
  int64_t high = a.hi < 0 ? -a.hi : a.hi;
  return low > high ? low : high;
}

RmRange rm_range_divide(RmRange a, RmRange b, int is_unsigned) {
  int64_t m;
  if (b.lo <= 0 && b.hi >= 0) {
    return rm_range_full();
  }
  if (is_unsigned && (a.lo < 0 || b.lo < 0)) {
    return rm_range_full();
  }
  if (b.lo > 0) {
    return rm_range_make(a.lo < 0 ? a.lo / b.lo : a.lo / b.hi,
                         a.hi < 0 ? a.hi / b.hi : a.hi / b.lo);
  }
  if (a.lo == INT64_MIN) {
    return rm_range_full();
  }
  m = rm_range_magnitude(a);
  return rm_range_make(-m, m);
}

RmRange rm_range_remainder(RmRange a, RmRange b, int is_unsigned) {
  int64_t m;
  int64_t reach;
  RmRange r;
  if (b.lo <= 0 && b.hi >= 0) {
    return rm_range_full();
  }
  if (is_unsigned && (a.lo < 0 || b.lo < 0)) {
    return rm_range_full();
  }
  if (b.lo == INT64_MIN) {
    return rm_range_full();
  }
  m = rm_range_magnitude(b) - 1;
  reach = a.lo == INT64_MIN ? INT64_MAX : rm_range_magnitude(a);
  if (reach < m) {
    m = reach;
  }
  r.lo = a.lo < 0 ? -m : 0;
  r.hi = a.hi > 0 ? m : 0;
  return r;
}

static RmRange rm_range_guard_unsigned(int rel, RmRange cur, RmRange other) {
  RmRange r = rm_range_full();
  if (rel == RM_RC_LT || rel == RM_RC_LE) {
    if (other.lo < 0) {
      return r;
    }
    if (rel == RM_RC_LT && other.hi == 0) {
      return rm_range_none();
    }
    return rm_range_make(0, rel == RM_RC_LT ? other.hi - 1 : other.hi);
  }
  if (cur.lo < 0 || other.lo < 0) {
    return r;
  }
  if (rel == RM_RC_GT && other.lo == INT64_MAX) {
    return rm_range_none();
  }
  r.lo = rel == RM_RC_GT ? other.lo + 1 : other.lo;
  return r;
}

static RmRange rm_range_guard_signed(int rel, RmRange other) {
  RmRange r = rm_range_full();
  switch (rel) {
  case RM_RC_LT:
    if (other.hi == INT64_MIN) {
      return rm_range_none();
    }
    r.hi = other.hi - 1;
    break;
  case RM_RC_LE:
    r.hi = other.hi;
    break;
  case RM_RC_GT:
    if (other.lo == INT64_MAX) {
      return rm_range_none();
    }
    r.lo = other.lo + 1;
    break;
  default:
    r.lo = other.lo;
    break;
  }
  return r;
}

RmRange rm_range_guard(int rel, int is_unsigned, RmRange cur,
                       RmRange other) {
  RmRange r = rm_range_full();
  if (rm_range_empty(other) || rm_range_empty(cur)) {
    return rm_range_none();
  }
  if (rel == RM_RC_EQ) {
    return other;
  }
  if (rel == RM_RC_NE) {
    if (other.lo != other.hi) {
      return r;
    }
    if (cur.lo == other.lo && cur.lo < INT64_MAX) {
      r.lo = cur.lo + 1;
    }
    if (cur.hi == other.lo && cur.hi > INT64_MIN) {
      r.hi = cur.hi - 1;
    }
    return r;
  }
  return is_unsigned ? rm_range_guard_unsigned(rel, cur, other)
                     : rm_range_guard_signed(rel, other);
}
