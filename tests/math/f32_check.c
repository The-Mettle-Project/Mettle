// reads "name mode x result" lines, x and result float32 bit patterns and mode 0 to 3 for
// nearest, toward zero, down and up, up to a line "end 0 0 0", and prints each result that is
// not f(x) rounded in that mode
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
  {"tgamma", mpfr_gamma},   {"exp10", mpfr_exp10},     {"exp2m1", mpfr_exp2m1},
  {"exp10m1", mpfr_exp10m1}, {"log2p1", mpfr_log2p1},   {"log10p1", mpfr_log10p1},
  {"sinpi", mpfr_sinpi},     {"cospi", mpfr_cospi},     {"tanpi", mpfr_tanpi},
  {"asinpi", mpfr_asinpi},   {"acospi", mpfr_acospi},   {"atanpi", mpfr_atanpi},
};

static const mpfr_rnd_t modes[] = {MPFR_RNDN, MPFR_RNDZ, MPFR_RNDD, MPFR_RNDU};

int main(void) {
  char name[32];
  int mode;
  unsigned long long x_bits, result_bits;
  long checked = 0, wrong = 0;
  int ended = 0;
  mpfr_t x, y;
  mpfr_init2(x, 24);
  mpfr_init2(y, 24);
  while (scanf("%31s %d %llu %llu", name, &mode, &x_bits, &result_bits) == 4) {
    if (strcmp(name, "end") == 0) {
      ended = 1;
      break;
    }
    size_t i = 0;
    while (i < sizeof functions / sizeof functions[0] && strcmp(functions[i].name, name) != 0) {
      i++;
    }
    if (i == sizeof functions / sizeof functions[0] || mode < 0 || mode > 3) {
      fprintf(stderr, "bad line %s %d\n", name, mode);
      return 1;
    }
    uint32_t bits = (uint32_t)x_bits;
    float input;
    memcpy(&input, &bits, 4);
    mpfr_set_flt(x, input, MPFR_RNDN);
    // binary32's range, so that results round to subnormals and overflow as float32 does
    mpfr_set_emin(-148);
    mpfr_set_emax(128);
    int inexact = functions[i].f(y, x, modes[mode]);
    inexact = mpfr_check_range(y, inexact, modes[mode]);
    mpfr_subnormalize(y, inexact, modes[mode]);
    mpfr_set_emin(mpfr_get_emin_min());
    mpfr_set_emax(mpfr_get_emax_max());
    float want = mpfr_get_flt(y, modes[mode]);
    uint32_t want_bits;
    memcpy(&want_bits, &want, 4);
    int both_nan = want != want && (result_bits & 0x7FFFFFFF) > 0x7F800000;
    checked++;
    if (want_bits != (uint32_t)result_bits && !both_nan) {
      wrong++;
      printf("wrong %s %d %llu %llu want %u\n", name, mode, x_bits, result_bits, want_bits);
    }
  }
  printf("checked %ld wrong %ld%s\n", checked, wrong, ended ? "" : ", scan stopped early");
  return wrong != 0 || !ended;
}
