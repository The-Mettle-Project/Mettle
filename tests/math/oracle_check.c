// lines for ops ieee 754 rounds exactly in every mode; with an argument each result is one bit off
#include <fenv.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static uint64_t state = 0x9E3779B97F4A7C15u;

static uint64_t next(void) {
  state ^= state << 13;
  state ^= state >> 7;
  state ^= state << 17;
  return state;
}

static double any_double(void) {
  uint64_t bits = next();
  if (((bits >> 52) & 0x7FF) == 0x7FF) bits &= ~((uint64_t)1 << 62);
  double d;
  memcpy(&d, &bits, 8);
  return d;
}

static float any_float(void) {
  uint32_t bits = (uint32_t)next();
  if (((bits >> 23) & 0xFF) == 0xFF) bits &= ~((uint32_t)1 << 30);
  float f;
  memcpy(&f, &bits, 4);
  return f;
}

static uint64_t bits64(double v, int nudge) {
  uint64_t b;
  memcpy(&b, &v, 8);
  if (nudge && !isnan(v)) b += isinf(v) ? -1 : 1;
  return b;
}

static uint32_t bits32(float v, int nudge) {
  uint32_t b;
  memcpy(&b, &v, 4);
  if (nudge && !isnan(v)) b += isinf(v) ? -1 : 1;
  return b;
}

static unsigned long long u64(double v) { return (unsigned long long)bits64(v, 0); }

static const int modes[4] = {FE_TONEAREST, FE_TOWARDZERO, FE_DOWNWARD, FE_UPWARD};

int main(int argc, char **argv) {
  (void)argv;
  int nudge = argc > 1;
  for (int i = 0; i < 2000; i++) {
    double x = any_double(), z = any_double();
    float f = any_float(), g = any_float();
    for (int m = 0; m < 4; m++) {
      fesetround(modes[m]);
      double results[] = {sqrt(fabs(x)), trunc(x), floor(x), ceil(x), round(x), fabs(x)};
      const char *names[] = {"sqrt", "trunc", "floor", "ceil", "round", "fabs"};
      double ax = fabs(x);
      for (int k = 0; k < 6; k++) {
        double input = k == 0 ? ax : x;
        printf("%s %d %llu %llu\n", names[k], m, (unsigned long long)bits64(input, 0),
               (unsigned long long)bits64(results[k], nudge));
      }
      printf("fmod %d %llu %llu %llu\n", m, (unsigned long long)bits64(x, 0),
             (unsigned long long)bits64(z, 0), (unsigned long long)bits64(fmod(x, z), nudge));
      printf("fmin %d %llu %llu %llu\n", m, (unsigned long long)bits64(x, 0),
             (unsigned long long)bits64(z, 0), (unsigned long long)bits64(fmin(x, z), nudge));
      printf("copysign %d %llu %llu %llu\n", m, (unsigned long long)bits64(x, 0),
             (unsigned long long)bits64(z, 0), (unsigned long long)bits64(copysign(x, z), nudge));
      printf("f32_sqrt %d %u %u\n", m, bits32(fabsf(f), 0), bits32(sqrtf(fabsf(f)), nudge));
      printf("f32_floor %d %u %u\n", m, bits32(f, 0), bits32(floorf(f), nudge));
      printf("f32_max %d %u %u %u\n", m, bits32(f, 0), bits32(g, 0), bits32(fmaxf(f, g), nudge));
      double w = any_double();
      double near_tie = (double)((long long)(next() % 4000001) - 2000000) / 4.0;
      double whole = 0.0;
      int quotient = 0;
      int shift = (int)(next() % 4201) - 2100;
      double r = remquo(x, z, &quotient);
      printf("fma %d %llu %llu %llu %llu\n", m, u64(x), u64(z), u64(w),
             (unsigned long long)bits64(fma(x, z, w), nudge));
      printf("fma %d %llu %llu %llu %llu\n", m, u64(x), u64(z), u64(-(x * z)),
             (unsigned long long)bits64(fma(x, z, -(x * z)), nudge));
      printf("remquo %d %llu %llu %llu %d\n", m, u64(x), u64(z),
             (unsigned long long)bits64(r, nudge), quotient);
      double fraction = modf(near_tie, &whole);
      printf("modf %d %llu %llu %llu\n", m, u64(near_tie),
             (unsigned long long)bits64(fraction, nudge), u64(whole));
      printf("ldexp %d %llu %d %llu\n", m, u64(x), shift,
             (unsigned long long)bits64(ldexp(x, shift), nudge));
      printf("ilogb %d %llu %d\n", m, u64(x), ilogb(x) + nudge);
      printf("lrint %d %llu %ld\n", m, u64(near_tie), lrint(near_tie) + nudge);
      printf("lround %d %llu %ld\n", m, u64(near_tie), lround(near_tie) + nudge);
      printf("nextafter %d %llu %llu %llu\n", m, u64(x), u64(z),
             (unsigned long long)bits64(nextafter(x, z), nudge));
      printf("rint %d %llu %llu\n", m, u64(near_tie),
             (unsigned long long)bits64(rint(near_tie), nudge));
      printf("fdim %d %llu %llu %llu\n", m, u64(x), u64(z),
             (unsigned long long)bits64(fdim(x, z), nudge));
      printf("remainder %d %llu %llu %llu\n", m, u64(x), u64(z),
             (unsigned long long)bits64(remainder(x, z), nudge));
      printf("logb %d %llu %llu\n", m, u64(x), (unsigned long long)bits64(logb(x), nudge));
      printf("f32_fma %d %u %u %u %u\n", m, bits32(f, 0), bits32(g, 0), bits32(f, 0),
             bits32(fmaf(f, g, f), nudge));
      printf("f32_nextafter %d %u %u %u\n", m, bits32(f, 0), bits32(g, 0),
             bits32(nextafterf(f, g), nudge));
    }
  }
  fesetround(FE_TONEAREST);
  return 0;
}
