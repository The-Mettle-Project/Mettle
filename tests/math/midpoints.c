// reads "name x wide" lines, x a float32 and wide a double as bit patterns, and prints
// "name x side" with side 1 when |f(x)| is above |wide|, -1 below and 0 on it
#include <mpfr.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int lngamma(mpfr_ptr y, mpfr_srcptr x, mpfr_rnd_t rounding) {
  int sign;
  return mpfr_lgamma(y, &sign, x, rounding);
}

static const struct {
  const char *name;
  int (*f)(mpfr_ptr, mpfr_srcptr, mpfr_rnd_t);
} functions[] = {
  {"sin", mpfr_sin},     {"cos", mpfr_cos},     {"tan", mpfr_tan},       {"asin", mpfr_asin},
  {"acos", mpfr_acos},   {"atan", mpfr_atan},   {"sinh", mpfr_sinh},     {"cosh", mpfr_cosh},
  {"tanh", mpfr_tanh},   {"asinh", mpfr_asinh}, {"acosh", mpfr_acosh},   {"atanh", mpfr_atanh},
  {"exp", mpfr_exp},     {"exp2", mpfr_exp2},   {"expm1", mpfr_expm1},   {"log", mpfr_log},
  {"log2", mpfr_log2},   {"log10", mpfr_log10}, {"log1p", mpfr_log1p},   {"cbrt", mpfr_cbrt},
  {"rsqrt", mpfr_rec_sqrt}, {"erf", mpfr_erf},  {"erfc", mpfr_erfc},     {"lgamma", lngamma},
  {"tgamma", mpfr_gamma},
};

int main(void) {
  char name[32];
  unsigned long long x_bits;
  unsigned long long wide_bits;
  mpfr_t x, y, wide;
  mpfr_inits2(400, x, y, wide, (mpfr_ptr)0);
  while (scanf("%31s %llu %llu", name, &x_bits, &wide_bits) == 3) {
    size_t i = 0;
    while (i < sizeof functions / sizeof functions[0] && strcmp(functions[i].name, name) != 0) {
      i++;
    }
    if (i == sizeof functions / sizeof functions[0]) {
      fprintf(stderr, "no function %s\n", name);
      return 1;
    }
    uint32_t narrow = (uint32_t)x_bits;
    float input;
    double near;
    memcpy(&input, &narrow, 4);
    memcpy(&near, &wide_bits, 8);
    mpfr_set_d(x, input, MPFR_RNDN);
    mpfr_set_d(wide, near, MPFR_RNDN);
    functions[i].f(y, x, MPFR_RNDN);
    int side = mpfr_cmpabs(y, wide);
    printf("%s %llu %d\n", name, x_bits, side > 0 ? 1 : side < 0 ? -1 : 0);
  }
  return 0;
}
