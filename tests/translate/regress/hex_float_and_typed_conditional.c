#include <stdio.h>
#include <stdint.h>

static uint32_t mask(int n, int sh) {
  uint32_t m = (n == 2 ? 0xFFFFu : 0xFFu) << sh;
  return m;
}

static uint32_t bits(int a, int b) { return (a ? 1u : 0) | (b ? 2u : 0); }

static uint64_t wide(int n) { return (n ? 0xFFFFFFFFull : 1ull) << 4; }

int main(void) {
  float f = 0x1p-24f;
  double d = 0x1.8p3;
  double e = 0xAp-2;
  double g = 0x.8P+1;
  printf("%u %u %u\n", mask(2, 4), mask(1, 28), bits(1, 1));
  printf("%llu\n", (unsigned long long)wide(1));
  printf("%.10e %g %g %g\n", (double)f, d, e, g);
  return 0;
}
