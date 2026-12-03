#include "codegen/binary/riscv_mir_bits.h"

uint64_t rm_kb_mask(int width) {
  return width >= 64 ? ~(uint64_t)0 : (((uint64_t)1 << width) - 1);
}

RmKb rm_kb_none(void) {
  RmKb r;
  r.zero = 0;
  r.one = 0;
  return r;
}

RmKb rm_kb_fit(RmKb a, int width) {
  uint64_t m = rm_kb_mask(width);
  a.zero &= m;
  a.one &= m;
  if (a.zero & a.one) {
    return rm_kb_none();
  }
  return a;
}

RmKb rm_kb_const(int64_t value, int width) {
  RmKb r;
  r.one = (uint64_t)value;
  r.zero = ~(uint64_t)value;
  return rm_kb_fit(r, width);
}

int rm_kb_known(RmKb a, int width) {
  return ((a.zero | a.one) & rm_kb_mask(width)) == rm_kb_mask(width);
}

int rm_kb_clash(RmKb a, RmKb b, int width) {
  return ((a.zero & b.one) | (a.one & b.zero)) & rm_kb_mask(width) ? 1 : 0;
}

RmKb rm_kb_meet(RmKb a, RmKb b) {
  a.zero &= b.zero;
  a.one &= b.one;
  return a;
}

RmKb rm_kb_join(RmKb a, RmKb b) {
  RmKb r;
  r.zero = a.zero | b.zero;
  r.one = a.one | b.one;
  return (r.zero & r.one) ? a : r;
}

RmKb rm_kb_and(RmKb a, RmKb b) {
  RmKb r;
  r.zero = a.zero | b.zero;
  r.one = a.one & b.one;
  return r;
}

RmKb rm_kb_or(RmKb a, RmKb b) {
  RmKb r;
  r.zero = a.zero & b.zero;
  r.one = a.one | b.one;
  return r;
}

RmKb rm_kb_xor(RmKb a, RmKb b) {
  RmKb r;
  r.zero = (a.zero & b.zero) | (a.one & b.one);
  r.one = (a.zero & b.one) | (a.one & b.zero);
  return r;
}

RmKb rm_kb_not(RmKb a, int width) {
  RmKb r;
  r.zero = a.one;
  r.one = a.zero;
  return rm_kb_fit(r, width);
}

RmKb rm_kb_shl(RmKb a, int s, int width) {
  RmKb r;
  if (s < 0 || s >= width) {
    return rm_kb_none();
  }
  a = rm_kb_fit(a, width);
  r.zero = (a.zero << s) | rm_kb_mask(s);
  r.one = a.one << s;
  return rm_kb_fit(r, width);
}

RmKb rm_kb_lshr(RmKb a, int s, int width) {
  RmKb r;
  if (s < 0 || s >= width) {
    return rm_kb_none();
  }
  a = rm_kb_fit(a, width);
  r.zero = (a.zero >> s) | (rm_kb_mask(width) & ~(rm_kb_mask(width) >> s));
  r.one = a.one >> s;
  return rm_kb_fit(r, width);
}

RmKb rm_kb_ashr(RmKb a, int s, int width) {
  RmKb r;
  uint64_t sign = (uint64_t)1 << (width - 1);
  uint64_t high;
  if (s < 0 || s >= width) {
    return rm_kb_none();
  }
  a = rm_kb_fit(a, width);
  high = rm_kb_mask(width) & ~(rm_kb_mask(width) >> s);
  r.zero = a.zero >> s;
  r.one = a.one >> s;
  if (a.zero & sign) {
    r.zero |= high;
  }
  if (a.one & sign) {
    r.one |= high;
  }
  return rm_kb_fit(r, width);
}

static RmKb rm_kb_shift_one(RmKb a, int s, int kind, int width) {
  if (kind == 0) {
    return rm_kb_shl(a, s, width);
  }
  return kind == 1 ? rm_kb_lshr(a, s, width) : rm_kb_ashr(a, s, width);
}

RmKb rm_kb_shift_by(RmKb a, RmKb amount, int kind, int width) {
  RmKb r;
  int seen = 0;
  int s;
  uint64_t low = (uint64_t)(width - 1);
  r = rm_kb_none();
  for (s = 0; s < width; s++) {
    RmKb one;
    if (((uint64_t)s & amount.zero & low) ||
        ((~(uint64_t)s) & amount.one & low)) {
      continue;
    }
    one = rm_kb_shift_one(a, s, kind, width);
    r = seen ? rm_kb_meet(r, one) : one;
    seen = 1;
  }
  return seen ? r : rm_kb_none();
}

static RmKb rm_kb_carry(RmKb a, RmKb b, int carry_zero, int carry_one,
                            int width) {
  uint64_t sum_zero = ~a.zero + ~b.zero + (carry_zero ? 0 : 1);
  uint64_t sum_one = a.one + b.one + (carry_one ? 1 : 0);
  uint64_t carry_known_zero = ~(sum_zero ^ a.zero ^ b.zero);
  uint64_t carry_known_one = sum_one ^ a.one ^ b.one;
  uint64_t known = (a.zero | a.one) & (b.zero | b.one) &
                   (carry_known_zero | carry_known_one);
  RmKb r;
  r.zero = ~sum_zero & known;
  r.one = sum_one & known;
  return rm_kb_fit(r, width);
}

RmKb rm_kb_add(RmKb a, RmKb b, int width) {
  return rm_kb_carry(rm_kb_fit(a, width), rm_kb_fit(b, width), 1, 0,
                       width);
}

RmKb rm_kb_sub(RmKb a, RmKb b, int width) {
  RmKb nb;
  b = rm_kb_fit(b, width);
  nb.zero = b.one;
  nb.one = b.zero;
  return rm_kb_carry(rm_kb_fit(a, width), nb, 0, 1, width);
}

static int rm_kb_trailing(uint64_t known, int width) {
  int n = 0;
  while (n < width && (known >> n & 1)) {
    n++;
  }
  return n;
}

RmKb rm_kb_mul(RmKb a, RmKb b, int width) {
  RmKb r;
  int ka;
  int kb;
  int k;
  int zeros;
  a = rm_kb_fit(a, width);
  b = rm_kb_fit(b, width);
  ka = rm_kb_trailing(a.zero | a.one, width);
  kb = rm_kb_trailing(b.zero | b.one, width);
  k = ka < kb ? ka : kb;
  zeros = rm_kb_trailing(a.zero, width) + rm_kb_trailing(b.zero, width);
  if (zeros > width) {
    zeros = width;
  }
  r.one = (a.one * b.one) & rm_kb_mask(k);
  r.zero = (~(a.one * b.one) & rm_kb_mask(k)) | rm_kb_mask(zeros);
  return rm_kb_fit(r, width);
}

RmKb rm_kb_ext(RmKb a, int from, int sign, int width) {
  uint64_t low = rm_kb_mask(from);
  uint64_t high = rm_kb_mask(width) & ~low;
  uint64_t top = (uint64_t)1 << (from - 1);
  RmKb r;
  if (from >= width) {
    return rm_kb_fit(a, width);
  }
  r.zero = a.zero & low;
  r.one = a.one & low;
  if (!sign || (a.zero & top)) {
    r.zero |= high;
  } else if (a.one & top) {
    r.one |= high;
  }
  return rm_kb_fit(r, width);
}

RmKb rm_kb_bool(int width) {
  RmKb r;
  r.zero = rm_kb_mask(width) & ~(uint64_t)1;
  r.one = 0;
  return r;
}

RmKb rm_kb_equal(RmKb a, RmKb b, int width) {
  return rm_kb_fit(rm_kb_join(a, b), width);
}

RmKb rm_kb_differ(RmKb a, RmKb b, int width) {
  uint64_t m = rm_kb_mask(width);
  uint64_t open = m & ~(a.zero | a.one);
  if (!rm_kb_known(b, width) || !open || (open & (open - 1)) ||
      rm_kb_clash(a, b, width)) {
    return a;
  }
  if (b.one & open) {
    a.zero |= open;
  } else {
    a.one |= open;
  }
  return a;
}
