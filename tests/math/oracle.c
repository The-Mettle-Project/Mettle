// mpfr reference for tests/math: reads "name mode x [z] y" bit patterns, prints ulp error per mode
#include <math.h>
#include <mpfr.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int (*unary_fn)(mpfr_ptr, mpfr_srcptr, mpfr_rnd_t);
typedef int (*binary_fn)(mpfr_ptr, mpfr_srcptr, mpfr_srcptr, mpfr_rnd_t);

enum { WIDE = 320, MAX_ROWS = 1024 };

static int trunc_fn(mpfr_ptr r, mpfr_srcptr x, mpfr_rnd_t m) { return mpfr_rint_trunc(r, x, m); }
static int floor_fn(mpfr_ptr r, mpfr_srcptr x, mpfr_rnd_t m) { return mpfr_rint_floor(r, x, m); }
static int ceil_fn(mpfr_ptr r, mpfr_srcptr x, mpfr_rnd_t m) { return mpfr_rint_ceil(r, x, m); }
static int round_fn(mpfr_ptr r, mpfr_srcptr x, mpfr_rnd_t m) { return mpfr_rint_round(r, x, m); }
static int fabs_fn(mpfr_ptr r, mpfr_srcptr x, mpfr_rnd_t m) { return mpfr_abs(r, x, m); }

// x - floor(x), exact at WIDE bits for every double, then one rounding
static int fract_fn(mpfr_ptr r, mpfr_srcptr x, mpfr_rnd_t m) {
  mpfr_t whole;
  mpfr_init2(whole, WIDE);
  mpfr_floor(whole, x);
  int inexact = mpfr_sub(r, x, whole, m);
  mpfr_clear(whole);
  return inexact;
}

// 1 / (1 + e^-x) at WIDE bits, then one rounding
static int sigmoid_fn(mpfr_ptr r, mpfr_srcptr x, mpfr_rnd_t m) {
  mpfr_t t;
  mpfr_init2(t, WIDE);
  mpfr_neg(t, x, MPFR_RNDN);
  mpfr_exp(t, t, MPFR_RNDN);
  mpfr_add_ui(t, t, 1, MPFR_RNDN);
  int inexact = mpfr_ui_div(r, 1, t, m);
  mpfr_clear(t);
  return inexact;
}

// x / 2 (1 + erf(x / sqrt 2)) at WIDE bits, then one rounding
static int gelu_fn(mpfr_ptr r, mpfr_srcptr x, mpfr_rnd_t m) {
  if (mpfr_inf_p(x)) {
    if (mpfr_sgn(x) > 0) return mpfr_set(r, x, m);
    mpfr_set_zero(r, -1);
    return 0;
  }
  mpfr_t t;
  mpfr_init2(t, WIDE);
  mpfr_sqrt_ui(t, 2, MPFR_RNDN);
  mpfr_div(t, x, t, MPFR_RNDN);
  mpfr_erf(t, t, MPFR_RNDN);
  mpfr_add_ui(t, t, 1, MPFR_RNDN);
  mpfr_mul(t, t, x, MPFR_RNDN);
  int inexact = mpfr_div_2ui(r, t, 1, m);
  mpfr_clear(t);
  return inexact;
}

static int min_fn(mpfr_ptr r, mpfr_srcptr a, mpfr_srcptr b, mpfr_rnd_t m) {
  return mpfr_min(r, a, b, m);
}

static int max_fn(mpfr_ptr r, mpfr_srcptr a, mpfr_srcptr b, mpfr_rnd_t m) {
  return mpfr_max(r, a, b, m);
}

static int copysign_fn(mpfr_ptr r, mpfr_srcptr a, mpfr_srcptr b, mpfr_rnd_t m) {
  return mpfr_copysign(r, a, b, m);
}

static int fdim_fn(mpfr_ptr r, mpfr_srcptr a, mpfr_srcptr b, mpfr_rnd_t m) {
  if (mpfr_nan_p(a) || mpfr_nan_p(b)) return mpfr_add(r, a, b, m);
  if (mpfr_greater_p(a, b)) return mpfr_sub(r, a, b, m);
  mpfr_set_zero(r, 1);
  return 0;
}

static int remainder_fn(mpfr_ptr r, mpfr_srcptr a, mpfr_srcptr b, mpfr_rnd_t m) {
  return mpfr_remainder(r, a, b, m);
}

// logb gives the binary exponent of x as a float: -inf for zero, +inf for infinities
static int logb_fn(mpfr_ptr r, mpfr_srcptr x, mpfr_rnd_t m) {
  if (mpfr_nan_p(x)) return mpfr_set(r, x, m);
  if (mpfr_inf_p(x)) return mpfr_abs(r, x, m);
  if (mpfr_zero_p(x)) {
    mpfr_set_inf(r, -1);
    return 0;
  }
  return mpfr_set_si(r, (long)mpfr_get_exp(x) - 1, m);
}

// composite references compute at WIDE bits over the full exponent range, then round once
static int is_composite(unary_fn f) { return f == fract_fn || f == sigmoid_fn || f == gelu_fn; }

// ln |gamma(x)|, whose mpfr form also returns the sign
static int lgamma_fn(mpfr_ptr result, mpfr_srcptr x, mpfr_rnd_t mode) {
  int sign;
  return mpfr_lgamma(result, &sign, x, mode);
}

static const struct {
  const char *name;
  unary_fn one;
  binary_fn two;
} functions[] = {
    {"exp", mpfr_exp, NULL},        {"exp2", mpfr_exp2, NULL},
    {"exp10", mpfr_exp10, NULL},    {"exp2m1", mpfr_exp2m1, NULL},
    {"exp10m1", mpfr_exp10m1, NULL},  {"log2p1", mpfr_log2p1, NULL},
    {"log10p1", mpfr_log10p1, NULL},  {"sinpi", mpfr_sinpi, NULL},
    {"cospi", mpfr_cospi, NULL},    {"tanpi", mpfr_tanpi, NULL},
    {"asinpi", mpfr_asinpi, NULL},  {"acospi", mpfr_acospi, NULL},
    {"atanpi", mpfr_atanpi, NULL},  {"atan2pi", NULL, mpfr_atan2pi},
    {"expm1", mpfr_expm1, NULL},    {"log", mpfr_log, NULL},
    {"log2", mpfr_log2, NULL},      {"log10", mpfr_log10, NULL},
    {"log1p", mpfr_log1p, NULL},    {"sqrt", mpfr_sqrt, NULL},
    {"rsqrt", mpfr_rec_sqrt, NULL}, {"cbrt", mpfr_cbrt, NULL},
    {"sin", mpfr_sin, NULL},        {"cos", mpfr_cos, NULL},
    {"tan", mpfr_tan, NULL},        {"asin", mpfr_asin, NULL},
    {"acos", mpfr_acos, NULL},      {"atan", mpfr_atan, NULL},
    {"sinh", mpfr_sinh, NULL},      {"cosh", mpfr_cosh, NULL},
    {"tanh", mpfr_tanh, NULL},      {"asinh", mpfr_asinh, NULL},
    {"acosh", mpfr_acosh, NULL},    {"atanh", mpfr_atanh, NULL},
    {"erf", mpfr_erf, NULL},        {"erfc", mpfr_erfc, NULL},
    {"lgamma", lgamma_fn, NULL},    {"tgamma", mpfr_gamma, NULL},
    {"trunc", trunc_fn, NULL},      {"floor", floor_fn, NULL},
    {"ceil", ceil_fn, NULL},        {"round", round_fn, NULL},
    {"fabs", fabs_fn, NULL},        {"abs", fabs_fn, NULL},
    {"fract", fract_fn, NULL},      {"sigmoid", sigmoid_fn, NULL},
    {"gelu", gelu_fn, NULL},        {"pow", NULL, mpfr_pow},
    {"atan2", NULL, mpfr_atan2},    {"hypot", NULL, mpfr_hypot},
    {"fmod", NULL, mpfr_fmod},      {"fmin", NULL, min_fn},
    {"min", NULL, min_fn},          {"fmax", NULL, max_fn},
    {"max", NULL, max_fn},          {"copysign", NULL, copysign_fn},
    {"fdim", NULL, fdim_fn},        {"remainder", NULL, remainder_fn},
    {"logb", logb_fn, NULL},
};

static const mpfr_rnd_t modes[4] = {MPFR_RNDN, MPFR_RNDZ, MPFR_RNDD, MPFR_RNDU};
static const char *mode_names[4] = {"nearest", "zero", "down", "up"};

typedef struct {
  char name[32];
  int mode;
  long count;
  long not_rounded;
  long special;
  double worst;
  double worst_x;
  double worst_z;
  int worst_two;
  char special_line[160];
} Row;

static Row rows[MAX_ROWS];
static int row_count;

static Row *row_for(const char *name, int mode) {
  for (int i = 0; i < row_count; i++) {
    if (rows[i].mode == mode && strcmp(rows[i].name, name) == 0) return &rows[i];
  }
  if (row_count == MAX_ROWS) {
    fprintf(stderr, "too many functions\n");
    exit(2);
  }
  Row *row = &rows[row_count++];
  memset(row, 0, sizeof *row);
  snprintf(row->name, sizeof row->name, "%s", name);
  row->mode = mode;
  return row;
}

static double from_bits(uint64_t bits, int single) {
  if (single) {
    float f;
    uint32_t b = (uint32_t)bits;
    memcpy(&f, &b, 4);
    return f;
  }
  double d;
  memcpy(&d, &bits, 8);
  return d;
}

static uint64_t to_bits(double v, int single) {
  if (single) {
    float f = (float)v;
    uint32_t b;
    memcpy(&b, &f, 4);
    return b;
  }
  uint64_t b;
  memcpy(&b, &v, 8);
  return b;
}

// the result rounded once in the given mode, with the target's exponent range and subnormals
static double correct_result(int index, mpfr_srcptr x, mpfr_srcptr z, int single, mpfr_rnd_t mode) {
  mpfr_t wide;
  mpfr_init2(wide, WIDE);
  int composite = functions[index].one && is_composite(functions[index].one);
  if (composite) functions[index].one(wide, x, MPFR_RNDN);
  mpfr_exp_t old_min = mpfr_get_emin();
  mpfr_exp_t old_max = mpfr_get_emax();
  mpfr_set_emin(single ? -148 : -1073);
  mpfr_set_emax(single ? 128 : 1024);
  mpfr_t r;
  mpfr_init2(r, single ? 24 : 53);
  int inexact;
  if (composite) {
    inexact = mpfr_set(r, wide, mode);
  } else if (functions[index].one) {
    inexact = functions[index].one(r, x, mode);
  } else {
    inexact = functions[index].two(r, x, z, mode);
  }
  inexact = mpfr_check_range(r, inexact, mode);
  mpfr_subnormalize(r, inexact, mode);
  double result = mpfr_get_d(r, mode);
  mpfr_clear(r);
  mpfr_clear(wide);
  mpfr_set_emin(old_min);
  mpfr_set_emax(old_max);
  return result;
}

// |y - exact| in units of the target's last place at the exact value
static double ulp_error(int index, mpfr_srcptr x, mpfr_srcptr z, double y, int single) {
  mpfr_t exact, difference;
  mpfr_init2(exact, WIDE);
  mpfr_init2(difference, WIDE);
  if (functions[index].one) {
    functions[index].one(exact, x, MPFR_RNDN);
  } else {
    functions[index].two(exact, x, z, MPFR_RNDN);
  }
  int precision = single ? 24 : 53;
  long min_exponent = single ? -149 : -1074;
  long max_exponent = single ? 127 : 1023;
  long exponent = mpfr_zero_p(exact) ? min_exponent : (long)mpfr_get_exp(exact) - precision;
  if (exponent < min_exponent) exponent = min_exponent;
  if (exponent > max_exponent - precision + 1) exponent = max_exponent - precision + 1;
  mpfr_set_d(difference, y, MPFR_RNDN);
  mpfr_sub(difference, difference, exact, MPFR_RNDN);
  mpfr_abs(difference, difference, MPFR_RNDN);
  mpfr_div_2si(difference, difference, exponent, MPFR_RNDN);
  double error = mpfr_get_d(difference, MPFR_RNDU);
  mpfr_clear(exact);
  mpfr_clear(difference);
  return error;
}

static int function_index(const char *name) {
  for (size_t i = 0; i < sizeof functions / sizeof functions[0]; i++) {
    if (strcmp(functions[i].name, name) == 0) return (int)i;
  }
  return -1;
}

// exact functions: every output must match bit for bit, in each mode
static int exact_kind(const char *base) {
  static const char *names[] = {"fma",      "remquo", "modf",     "ldexp",     "scalbn",
                                "ilogb",    "lrint",  "lround",   "nextafter", "nextup",
                                "nextdown", "rint",   "nearbyint"};
  for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
    if (strcmp(names[i], base) == 0) return (int)i;
  }
  return -1;
}

// rounds an mpfr result into the target format with its exponent range and subnormals
static double finish(mpfr_ptr r, int inexact, mpfr_rnd_t mode) {
  inexact = mpfr_check_range(r, inexact, mode);
  mpfr_subnormalize(r, inexact, mode);
  return mpfr_get_d(r, mode);
}

static uint64_t next_bits(double x, double y, int single) {
  uint64_t sign = single ? 0x80000000u : 0x8000000000000000u;
  if (isnan(x) || isnan(y)) return to_bits(NAN, single);
  if (x == y) return to_bits(y, single);
  if (x == 0.0) return (to_bits(y, single) & sign) | 1;
  uint64_t bits = to_bits(x, single);
  return (x < y) == (x > 0.0) ? bits + 1 : bits - 1;
}

// lrint rounds in the given mode and lround rounds half away; nan and overflow give INT64_MIN
static uint64_t to_integer(mpfr_srcptr x, int away, mpfr_rnd_t mode) {
  if (mpfr_nan_p(x) || mpfr_inf_p(x)) return 0x8000000000000000u;
  mpfr_t t;
  mpfr_init2(t, 128);
  if (away) {
    mpfr_round(t, x);
  } else {
    mpfr_rint(t, x, mode);
  }
  uint64_t result = 0x8000000000000000u;
  if (mpfr_cmp_si_2exp(t, 1, 63) < 0 && mpfr_cmp_si_2exp(t, -1, 63) >= 0) {
    result = (uint64_t)(int64_t)mpfr_get_si(t, MPFR_RNDZ);
  }
  mpfr_clear(t);
  return result;
}

static int same_bits(uint64_t got, double want, int single) {
  if (isnan(want)) return isnan(from_bits(got, single));
  return got == to_bits(want, single);
}

static int check_exact(const char *name, const char *base, int single, int mode, const char *line) {
  int kind = exact_kind(base);
  if (kind < 0) return 0;
  uint64_t v[6] = {0};
  int count = 0;
  const char *cursor = line;
  char word[64];
  int used = 0;
  // skip the name and the mode
  for (int skip = 0; skip < 2 && sscanf(cursor, "%63s%n", word, &used) == 1; skip++) cursor += used;
  while (count < 6 && sscanf(cursor, "%63s%n", word, &used) == 1) {
    v[count++] = strtoull(word, NULL, 10);
    cursor += used;
  }
  mpfr_rnd_t rounding = modes[mode];
  mpfr_exp_t old_min = mpfr_get_emin();
  mpfr_exp_t old_max = mpfr_get_emax();
  mpfr_set_emin(single ? -148 : -1073);
  mpfr_set_emax(single ? 128 : 1024);
  mpfr_t a, b, c, r;
  mpfr_inits2(single ? 24 : 53, a, b, c, r, (mpfr_ptr)0);
  double x = from_bits(v[0], single);
  mpfr_set_d(a, x, MPFR_RNDN);
  int ok = 1;
  int wanted = 0;
  switch (kind) {
    case 0:
      wanted = 4;
      mpfr_set_d(b, from_bits(v[1], single), MPFR_RNDN);
      mpfr_set_d(c, from_bits(v[2], single), MPFR_RNDN);
      ok = same_bits(v[3], finish(r, mpfr_fma(r, a, b, c, rounding), rounding), single);
      break;
    case 1: {
      wanted = 4;
      long quotient = 0;
      mpfr_set_d(b, from_bits(v[1], single), MPFR_RNDN);
      double want = finish(r, mpfr_remquo(r, &quotient, a, b, rounding), rounding);
      long got = (long)(int64_t)v[3];
      ok = same_bits(v[2], want, single);
      if (!isnan(want) && (labs(quotient) & 7) != (labs(got) & 7)) ok = 0;
      if (!isnan(want) && (labs(quotient) & 7) != 0 && (quotient < 0) != (got < 0)) ok = 0;
      break;
    }
    case 2:
      wanted = 3;
      if (isinf(x)) {
        ok = same_bits(v[1], copysign(0.0, x), single) && same_bits(v[2], x, single);
      } else {
        ok = same_bits(v[1], finish(r, mpfr_frac(r, a, rounding), rounding), single);
        mpfr_trunc(r, a);
        ok = ok && same_bits(v[2], mpfr_get_d(r, rounding), single);
      }
      break;
    case 3:
    case 4:
      wanted = 3;
      ok = same_bits(v[2], finish(r, mpfr_mul_2si(r, a, (long)(int64_t)v[1], rounding), rounding),
                     single);
      break;
    case 5: {
      wanted = 2;
      int64_t want = mpfr_nan_p(a) || mpfr_zero_p(a) ? INT32_MIN
                     : mpfr_inf_p(a)                 ? INT32_MAX
                                                     : (int64_t)mpfr_get_exp(a) - 1;
      ok = (int64_t)v[1] == want;
      break;
    }
    case 6:
    case 7:
      wanted = 2;
      ok = v[1] == to_integer(a, kind == 7, rounding);
      break;
    case 8: {
      wanted = 3;
      uint64_t want = next_bits(x, from_bits(v[1], single), single);
      ok = same_bits(v[2], from_bits(want, single), single);
      break;
    }
    case 11:
    case 12:
      wanted = 2;
      ok = same_bits(v[1], finish(r, mpfr_rint(r, a, rounding), rounding), single);
      break;
    default: {
      wanted = 2;
      uint64_t want = next_bits(x, kind == 9 ? INFINITY : -INFINITY, single);
      ok = same_bits(v[1], from_bits(want, single), single);
      break;
    }
  }
  mpfr_clears(a, b, c, r, (mpfr_ptr)0);
  mpfr_set_emin(old_min);
  mpfr_set_emax(old_max);
  if (count != wanted) {
    fprintf(stderr, "wrong field count: %s", line);
    exit(2);
  }
  Row *row = row_for(name, mode);
  row->count++;
  if (row->count == 1) row->worst_x = x;
  if (!ok) {
    row->not_rounded++;
    row->special++;
    row->worst = INFINITY;
    row->worst_x = x;
    if (getenv("ORACLE_ALL")) fprintf(stderr, "%s", line);
    if (!row->special_line[0]) {
      snprintf(row->special_line, sizeof row->special_line, "%.150s", line);
      row->special_line[strcspn(row->special_line, "\n")] = 0;
    }
  }
  return 1;
}

static void check(const char *line) {
  char name[32];
  int mode;
  unsigned long long a, b, c;
  int fields = sscanf(line, "%31s %d %llu %llu %llu", name, &mode, &a, &b, &c);
  if (fields < 4 || mode < 0 || mode > 3) return;
  // libm_ marks std/rt/libm, fixed_ the 320-bit paths, digits_ exp's last path, accurate_ a
  // middle stage, f32_ single
  const char *base = strncmp(name, "libm_", 5) == 0 ? name + 5 : name;
  if (strncmp(base, "fixed_", 6) == 0) base += 6;
  if (strncmp(base, "digits_", 7) == 0) base += 7;
  if (strncmp(base, "accurate_", 9) == 0) base += 9;
  int single = strncmp(base, "f32_", 4) == 0;
  if (check_exact(name, single ? base + 4 : base, single, mode, line)) return;
  int index = function_index(single ? base + 4 : base);
  if (index < 0) {
    fprintf(stderr, "no reference for %s\n", name);
    exit(2);
  }
  int two = functions[index].two != NULL;
  if (two != (fields == 5)) {
    fprintf(stderr, "wrong field count: %s", line);
    exit(2);
  }
  double x = from_bits(a, single);
  double z = two ? from_bits(b, single) : 0.0;
  double y = from_bits(two ? c : b, single);
  mpfr_t mx, mz;
  mpfr_init2(mx, 64);
  mpfr_init2(mz, 64);
  mpfr_set_d(mx, x, MPFR_RNDN);
  mpfr_set_d(mz, z, MPFR_RNDN);
  double want = correct_result(index, mx, mz, single, modes[mode]);
  if (strcmp(functions[index].name, "copysign") == 0) {
    uint64_t sign = single ? 0x80000000u : 0x8000000000000000u;
    want = from_bits((to_bits(x, single) & ~sign) | (to_bits(z, single) & sign), single);
  }
  Row *row = row_for(name, mode);
  row->count++;
  int special = isnan(want) || isnan(y) || isinf(want) || isinf(y) || (want == 0.0 && y == 0.0);
  int same = (isnan(want) && isnan(y)) || to_bits(want, single) == to_bits(y, single);
  if (!same) row->not_rounded++;
  double error = 0.0;
  // ORACLE_NOTCR lists every result that is not the correct rounding
  if (getenv("ORACLE_NOTCR") && !same) {
    if (two) {
      fprintf(stderr, "%s %s: %a, %a gives %a, wants %a\n", name, mode_names[mode], x, z, y,
              want);
    } else {
      fprintf(stderr, "%s %s: %a gives %a, wants %a\n", name, mode_names[mode], x, y, want);
    }
  }
  if (getenv("ORACLE_ALL") && special && !same) {
    fprintf(stderr, "%s %s: %a%s gives %a, wants %a\n", name, mode_names[mode], x,
            two ? " and second argument" : "", y, want);
  }
  if (strcmp(functions[index].name, "copysign") == 0) {
    special = 1;
  }
  if (special && !same) {
    row->special++;
    error = INFINITY;
    if (!row->special_line[0]) {
      if (two) {
        snprintf(row->special_line, sizeof row->special_line, "%a, %a gives %a, wants %a", x, z, y,
                 want);
      } else {
        snprintf(row->special_line, sizeof row->special_line, "%a gives %a, wants %a", x, y, want);
      }
    }
  } else if (!special) {
    error = ulp_error(index, mx, mz, y, single);
    // a correctly rounded result passes, even where it saturates far from the exact value
    if (same && error > 1.0) error = 1.0;
  }
  if (row->count == 1 || error > row->worst) {
    row->worst = error;
    row->worst_x = x;
    row->worst_z = z;
    row->worst_two = two;
  }
  mpfr_clear(mx);
  mpfr_clear(mz);
}

// bounds lines read "name nearest directed"; a "-" leaves that mode unchecked
static int bound_for(FILE *bounds, const char *name, int mode, double *bound) {
  char line[256];
  int found = 0;
  rewind(bounds);
  while (fgets(line, sizeof line, bounds)) {
    char key[32], nearest[32], directed[32];
    if (line[0] == '#') continue;
    if (sscanf(line, "%31s %31s %31s", key, nearest, directed) != 3) continue;
    if (strcmp(key, name) != 0) continue;
    const char *text = mode == 0 ? nearest : directed;
    found = 1;
    *bound = strcmp(text, "-") == 0 ? -1.0 : strtod(text, NULL);
  }
  return found;
}

static int by_name(const void *a, const void *b) {
  const Row *x = a, *y = b;
  int order = strcmp(x->name, y->name);
  return order ? order : x->mode - y->mode;
}

int main(int argc, char **argv) {
  FILE *bounds = argc > 1 ? fopen(argv[1], "r") : NULL;
  if (argc > 1 && !bounds) {
    fprintf(stderr, "cannot read %s\n", argv[1]);
    return 2;
  }
  char line[512];
  while (fgets(line, sizeof line, stdin)) check(line);
  qsort(rows, row_count, sizeof rows[0], by_name);
  int failed = 0;
  printf("%-14s %-8s %7s %9s %8s %8s  %s\n", "function", "mode", "n", "max ulp", "not cr",
         "special", "worst input");
  for (int i = 0; i < row_count; i++) {
    Row *row = &rows[i];
    double bound = 0.0;
    int listed = bounds ? bound_for(bounds, row->name, row->mode, &bound) : 0;
    int checked = !bounds || (listed && bound >= 0.0);
    int over =
        (bounds && !listed) || (checked && (row->special > 0 || (bounds && row->worst > bound)));
    failed |= over;
    char worst[96];
    if (row->worst_two) {
      snprintf(worst, sizeof worst, "%a, %a", row->worst_x, row->worst_z);
    } else {
      snprintf(worst, sizeof worst, "%a", row->worst_x);
    }
    printf("%-14s %-8s %7ld %9.3f %8ld %8ld  %s%s\n", row->name, mode_names[row->mode], row->count,
           row->worst, row->not_rounded, row->special, worst, over ? "  FAIL" : "");
    if (row->special_line[0]) printf("  %s\n", row->special_line);
  }
  if (bounds) fclose(bounds);
  return failed;
}
