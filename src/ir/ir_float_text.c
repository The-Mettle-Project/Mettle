#include "ir_float_text.h"
#include <stdlib.h>
#include <string.h>

typedef struct {
  uint32_t *w;
  size_t n;
  size_t cap;
} FtBig;

static int ft_reserve(FtBig *b, size_t cap) {
  if (cap <= b->cap) {
    return 1;
  }
  size_t grown = b->cap ? b->cap * 2 : 8;
  while (grown < cap) {
    grown *= 2;
  }
  uint32_t *w = realloc(b->w, grown * sizeof(uint32_t));
  if (!w) {
    return 0;
  }
  memset(w + b->cap, 0, (grown - b->cap) * sizeof(uint32_t));
  b->w = w;
  b->cap = grown;
  return 1;
}

static void ft_trim(FtBig *b) {
  while (b->n > 0 && b->w[b->n - 1] == 0) {
    b->n--;
  }
}

static int ft_set(FtBig *b, uint64_t v) {
  if (!ft_reserve(b, 2)) {
    return 0;
  }
  b->w[0] = (uint32_t)v;
  b->w[1] = (uint32_t)(v >> 32);
  b->n = 2;
  ft_trim(b);
  return 1;
}

static int ft_mul_add(FtBig *b, uint32_t m, uint32_t a) {
  uint64_t carry = a;
  for (size_t i = 0; i < b->n; i++) {
    uint64_t t = (uint64_t)b->w[i] * m + carry;
    b->w[i] = (uint32_t)t;
    carry = t >> 32;
  }
  if (carry) {
    if (!ft_reserve(b, b->n + 1)) {
      return 0;
    }
    b->w[b->n++] = (uint32_t)carry;
  }
  return 1;
}

static int ft_mul_pow10(FtBig *b, uint64_t e) {
  while (e >= 9) {
    if (!ft_mul_add(b, 1000000000u, 0)) {
      return 0;
    }
    e -= 9;
  }
  uint32_t m = 1;
  while (e-- > 0) {
    m *= 10;
  }
  return m == 1 || ft_mul_add(b, m, 0);
}

static size_t ft_bitlen(const FtBig *b) {
  if (b->n == 0) {
    return 0;
  }
  uint32_t top = b->w[b->n - 1];
  size_t bits = 0;
  while (top) {
    bits++;
    top >>= 1;
  }
  return (b->n - 1) * 32 + bits;
}

static int ft_bit(const FtBig *b, size_t i) {
  size_t word = i / 32;
  return word < b->n ? (int)((b->w[word] >> (i % 32)) & 1u) : 0;
}

static int ft_any_below(const FtBig *b, size_t bits) {
  size_t whole = bits / 32;
  for (size_t i = 0; i < whole && i < b->n; i++) {
    if (b->w[i]) {
      return 1;
    }
  }
  size_t rest = bits % 32;
  return rest && whole < b->n && (b->w[whole] & ((1u << rest) - 1u)) != 0;
}

static int ft_shl(FtBig *b, size_t bits) {
  if (b->n == 0 || bits == 0) {
    return 1;
  }
  size_t words = bits / 32;
  unsigned rest = (unsigned)(bits % 32);
  if (!ft_reserve(b, b->n + words + 1)) {
    return 0;
  }
  b->w[b->n + words] = 0;
  for (size_t i = b->n; i-- > 0;) {
    uint64_t v = (uint64_t)b->w[i] << rest;
    b->w[i + words + 1] |= (uint32_t)(v >> 32);
    b->w[i + words] = (uint32_t)v;
  }
  for (size_t i = 0; i < words; i++) {
    b->w[i] = 0;
  }
  b->n += words + 1;
  ft_trim(b);
  return 1;
}

static void ft_shr(FtBig *b, size_t bits) {
  size_t words = bits / 32;
  unsigned rest = (unsigned)(bits % 32);
  if (words >= b->n) {
    b->n = 0;
    return;
  }
  for (size_t i = 0; i + words < b->n; i++) {
    uint64_t v = b->w[i + words];
    if (i + words + 1 < b->n) {
      v |= (uint64_t)b->w[i + words + 1] << 32;
    }
    b->w[i] = (uint32_t)(v >> rest);
  }
  b->n -= words;
  ft_trim(b);
}

static int ft_cmp(const FtBig *a, const FtBig *b) {
  if (a->n != b->n) {
    return a->n < b->n ? -1 : 1;
  }
  for (size_t i = a->n; i-- > 0;) {
    if (a->w[i] != b->w[i]) {
      return a->w[i] < b->w[i] ? -1 : 1;
    }
  }
  return 0;
}

static void ft_sub(FtBig *a, const FtBig *b) {
  int64_t borrow = 0;
  for (size_t i = 0; i < a->n; i++) {
    int64_t t = (int64_t)a->w[i] - (i < b->n ? (int64_t)b->w[i] : 0) - borrow;
    borrow = t < 0;
    a->w[i] = (uint32_t)(t + (borrow ? ((int64_t)1 << 32) : 0));
  }
  ft_trim(a);
}

static uint32_t ft_div_small(FtBig *b, uint32_t d) {
  uint64_t rem = 0;
  for (size_t i = b->n; i-- > 0;) {
    uint64_t cur = (rem << 32) | b->w[i];
    b->w[i] = (uint32_t)(cur / d);
    rem = cur % d;
  }
  ft_trim(b);
  return (uint32_t)rem;
}

static int ft_copy(FtBig *to, const FtBig *from) {
  if (!ft_reserve(to, from->n + 1)) {
    return 0;
  }
  memcpy(to->w, from->w, from->n * sizeof(uint32_t));
  to->n = from->n;
  return 1;
}

static char *ft_decimal(FtBig *b, size_t minimum, size_t *length) {
  size_t cap = b->n * 10 + minimum + 16;
  char *rev = malloc(cap);
  if (!rev) {
    return NULL;
  }
  size_t n = 0;
  while (b->n > 0) {
    uint32_t chunk = ft_div_small(b, 1000000000u);
    for (int k = 0; k < 9; k++) {
      rev[n++] = (char)('0' + chunk % 10);
      chunk /= 10;
    }
  }
  while (n > 1 && rev[n - 1] == '0') {
    n--;
  }
  if (n == 0) {
    rev[n++] = '0';
  }
  while (n < minimum) {
    rev[n++] = '0';
  }
  *length = n;
  return rev;
}

char *ir_float_fixed_text(uint64_t bits, int precision, size_t *length) {
  int negative = (int)(bits >> 63);
  uint64_t field = (bits >> 52) & 0x7ffu;
  uint64_t fraction = bits & ((1ull << 52) - 1u);
  const char *special = NULL;
  if (field == 0x7ffu) {
    special = fraction ? "nan" : (negative ? "-inf" : "inf");
  }
  if (special) {
    size_t n = strlen(special);
    char *out = malloc(n + 1);
    if (out) {
      memcpy(out, special, n + 1);
      *length = n;
    }
    return out;
  }
  if (precision < 0) {
    precision = 0;
  }
  uint64_t mantissa = field ? (fraction | (1ull << 52)) : fraction;
  long long exponent = field ? (long long)field - 1075 : -1074;
  FtBig value = {0};
  int ok = ft_set(&value, mantissa) && ft_mul_pow10(&value, (uint64_t)precision);
  if (ok && exponent >= 0) {
    ok = ft_shl(&value, (size_t)exponent);
  } else if (ok) {
    size_t shift = (size_t)(-exponent);
    int half = ft_bit(&value, shift - 1);
    int sticky = ft_any_below(&value, shift - 1);
    ft_shr(&value, shift);
    if (half && (sticky || ft_bit(&value, 0))) {
      ok = ft_mul_add(&value, 1, 1);
    }
  }
  size_t digits = 0;
  char *rev = ok ? ft_decimal(&value, (size_t)precision + 1, &digits) : NULL;
  free(value.w);
  if (!rev) {
    return NULL;
  }
  char *out = malloc(digits + 3);
  if (!out) {
    free(rev);
    return NULL;
  }
  size_t at = 0;
  if (negative) {
    out[at++] = '-';
  }
  for (size_t i = digits; i-- > 0;) {
    if (precision > 0 && i + 1 == (size_t)precision) {
      out[at++] = '.';
    }
    out[at++] = rev[i];
  }
  out[at] = '\0';
  free(rev);
  *length = at;
  return out;
}

static int ft_lower(char c) {
  return c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c;
}

static int ft_word(const char *text, size_t length, const char *word) {
  size_t n = strlen(word);
  if (length != n) {
    return 0;
  }
  for (size_t i = 0; i < n; i++) {
    if (ft_lower(text[i]) != word[i]) {
      return 0;
    }
  }
  return 1;
}

int ir_float_parse_text(const char *text, size_t length, uint64_t *bits) {
  size_t i = 0;
  uint64_t sign = 0;
  if (i < length && (text[i] == '+' || text[i] == '-')) {
    sign = text[i] == '-' ? 1ull << 63 : 0;
    i++;
  }
  if (ft_word(text + i, length - i, "inf") ||
      ft_word(text + i, length - i, "infinity")) {
    *bits = sign | (0x7ffull << 52);
    return 1;
  }
  if (ft_word(text + i, length - i, "nan")) {
    *bits = 0x7ff8000000000000ull;
    return 1;
  }
  FtBig num = {0};
  FtBig den = {0};
  long long scale = 0;
  long long significant = 0;
  int seen_digit = 0;
  int ok = 1;
  while (i < length && text[i] >= '0' && text[i] <= '9') {
    seen_digit = 1;
    if (num.n > 0 || text[i] != '0') {
      ok = ok && ft_mul_add(&num, 10, (uint32_t)(text[i] - '0'));
      significant++;
    }
    i++;
  }
  if (i < length && text[i] == '.') {
    i++;
    while (i < length && text[i] >= '0' && text[i] <= '9') {
      seen_digit = 1;
      if (num.n > 0 || text[i] != '0') {
        ok = ok && ft_mul_add(&num, 10, (uint32_t)(text[i] - '0'));
        significant++;
      }
      scale--;
      i++;
    }
  }
  if (!seen_digit) {
    free(num.w);
    return 0;
  }
  if (i < length && (text[i] == 'e' || text[i] == 'E')) {
    i++;
    int negative = 0;
    if (i < length && (text[i] == '+' || text[i] == '-')) {
      negative = text[i] == '-';
      i++;
    }
    if (i >= length || text[i] < '0' || text[i] > '9') {
      free(num.w);
      return 0;
    }
    long long e = 0;
    while (i < length && text[i] >= '0' && text[i] <= '9') {
      if (e < 1000000000) {
        e = e * 10 + (text[i] - '0');
      }
      i++;
    }
    scale += negative ? -e : e;
  }
  if (i != length || !ok) {
    free(num.w);
    return 0;
  }
  if (num.n == 0) {
    *bits = sign;
    free(num.w);
    return 1;
  }
  if (significant + scale > 310) {
    *bits = sign | (0x7ffull << 52);
    free(num.w);
    return 1;
  }
  if (significant + scale < -326) {
    *bits = sign;
    free(num.w);
    return 1;
  }
  ok = ft_set(&den, 1);
  if (ok && scale >= 0) {
    ok = ft_mul_pow10(&num, (uint64_t)scale);
  } else if (ok) {
    ok = ft_mul_pow10(&den, (uint64_t)(-scale));
  }
  long long shift = 55 - ((long long)ft_bitlen(&num) - (long long)ft_bitlen(&den));
  if (ok && shift > 0) {
    ok = ft_shl(&num, (size_t)shift);
  } else if (ok && shift < 0) {
    ok = ft_shl(&den, (size_t)(-shift));
  }
  FtBig step = {0};
  uint64_t q = 0;
  ok = ok && ft_copy(&step, &den) && ft_shl(&step, 56);
  for (int k = 56; ok && k >= 0; k--) {
    q <<= 1;
    if (ft_cmp(&num, &step) >= 0) {
      ft_sub(&num, &step);
      q |= 1;
    }
    ft_shr(&step, 1);
  }
  int sticky = num.n > 0;
  free(num.w);
  free(den.w);
  free(step.w);
  if (!ok) {
    return 0;
  }
  int width = 0;
  for (uint64_t t = q; t; t >>= 1) {
    width++;
  }
  long long drop = width - 53;
  long long exponent = drop - shift;
  if (exponent < -1074) {
    drop += -1074 - exponent;
    exponent = -1074;
  }
  uint64_t mantissa = drop >= 64 ? 0 : q >> drop;
  int half = drop - 1 < 64 ? (int)((q >> (drop - 1)) & 1u) : 0;
  int low = drop - 1 >= 64 ? q != 0
                           : (q & ((1ull << (drop - 1)) - 1u)) != 0;
  if (half && (low || sticky || (mantissa & 1u))) {
    mantissa++;
  }
  if (mantissa == (1ull << 53)) {
    mantissa >>= 1;
    exponent++;
  }
  if (mantissa >= (1ull << 52)) {
    long long biased = exponent + 1075;
    if (biased >= 2047) {
      *bits = sign | (0x7ffull << 52);
      return 1;
    }
    *bits = sign | ((uint64_t)biased << 52) | (mantissa & ((1ull << 52) - 1u));
    return 1;
  }
  *bits = sign | mantissa;
  return 1;
}

char *ir_float_integer_text(uint64_t value, int negative, int base,
                            int upper, size_t *length) {
  char digits[72];
  size_t n = 0;
  const char *set = upper ? "0123456789ABCDEF" : "0123456789abcdef";
  do {
    digits[n++] = set[value % (uint64_t)base];
    value /= (uint64_t)base;
  } while (value);
  char *out = malloc(n + 2);
  if (!out) {
    return NULL;
  }
  size_t at = 0;
  if (negative) {
    out[at++] = '-';
  }
  while (n > 0) {
    out[at++] = digits[--n];
  }
  out[at] = '\0';
  *length = at;
  return out;
}

char *ir_float_pad_text(const char *text, size_t length, long long spec,
                        size_t *out_length) {
  size_t width = (size_t)(spec & 0xffff);
  int align = (int)((spec >> 32) & 3);
  int zero = (int)((spec >> 34) & 1);
  int numeric = (int)((spec >> 48) & 1);
  char fill = (char)((spec >> 40) & 0xff);
  if (!fill) {
    fill = ' ';
  }
  size_t total = length > width ? length : width;
  char *out = malloc(total + 1);
  if (!out) {
    return NULL;
  }
  size_t pad = total - length;
  if (zero && numeric && align == 0) {
    size_t sign = length > 0 && (text[0] == '-' || text[0] == '+');
    memcpy(out, text, sign);
    memset(out + sign, '0', pad);
    memcpy(out + sign + pad, text + sign, length - sign);
  } else {
    if (align == 0) {
      align = numeric ? 2 : 1;
    }
    size_t before = align == 2 ? pad : align == 3 ? pad / 2 : 0;
    memset(out, fill, before);
    memcpy(out + before, text, length);
    memset(out + before + length, fill, pad - before);
  }
  out[total] = '\0';
  *out_length = total;
  return out;
}
