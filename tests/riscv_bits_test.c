#include "codegen/binary/riscv_mir_bits.h"

#include <stdio.h>

#define W 8
#define M 0xffu
#define MASKS 48

static int g_fail = 0;
static long g_pass = 0;
static uint32_t g_seed = 12345;

static uint32_t next_mask(void) {
  g_seed = g_seed * 1103515245u + 12345u;
  return (g_seed >> 16) & M;
}

static RmKb view(unsigned x, unsigned mask) {
  RmKb r;
  r.one = x & mask;
  r.zero = ~x & mask & M;
  return r;
}

static int holds(RmKb r, unsigned v) {
  v &= M;
  return !(r.one & ~(uint64_t)v) && !(r.zero & (uint64_t)v) &&
         !((r.zero | r.one) & ~(uint64_t)M);
}

static void check(const char *what, RmKb r, unsigned v, unsigned x,
                  unsigned y, int exact) {
  if (!holds(r, v) || (exact && !rm_kb_known(r, W))) {
    if (g_fail < 20) {
      printf("  FAIL %s x=%u y=%u got zero=%llx one=%llx want %u\n", what, x,
             y, (unsigned long long)r.zero, (unsigned long long)r.one,
             v & M);
    }
    g_fail++;
  } else {
    g_pass++;
  }
}

static unsigned sext8(unsigned v, int from) {
  unsigned m = (1u << from) - 1;
  v &= m;
  if (v >> (from - 1) & 1) {
    v |= M & ~m;
  }
  return v & M;
}

static void pair(unsigned x, unsigned y, unsigned ma, unsigned mb) {
  RmKb a = view(x, ma);
  RmKb b = view(y, mb);
  int exact = ma == M && mb == M;
  int s = (int)(y & (W - 1));
  check("and", rm_kb_and(a, b), x & y, x, y, exact);
  check("or", rm_kb_or(a, b), x | y, x, y, exact);
  check("xor", rm_kb_xor(a, b), x ^ y, x, y, exact);
  check("not", rm_kb_not(a, W), ~x, x, y, ma == M);
  check("add", rm_kb_add(a, b, W), x + y, x, y, exact);
  check("sub", rm_kb_sub(a, b, W), x - y, x, y, exact);
  check("mul", rm_kb_mul(a, b, W), x * y, x, y, exact);
  check("shl", rm_kb_shl(a, s, W), x << s, x, y, ma == M);
  check("lshr", rm_kb_lshr(a, s, W), x >> s, x, y, ma == M);
  check("ashr", rm_kb_ashr(a, s, W), (x >> s) | (x & 0x80 ? M & ~(M >> s) : 0),
        x, y, ma == M);
  check("shl_by", rm_kb_shift_by(a, b, 0, W), x << s, x, y, exact);
  check("lshr_by", rm_kb_shift_by(a, b, 1, W), x >> s, x, y, exact);
  check("ashr_by", rm_kb_shift_by(a, b, 2, W),
        (x >> s) | (x & 0x80 ? M & ~(M >> s) : 0), x, y, exact);
  check("zext4", rm_kb_ext(a, 4, 0, W), x & 15, x, y, (ma & 15) == 15);
  check("sext4", rm_kb_ext(a, 4, 1, W), sext8(x, 4), x, y, (ma & 15) == 15);
  check("meet", rm_kb_meet(a, view(x, mb)), x, x, y, 0);
  check("bool", rm_kb_bool(W), x < y, x, y, 0);
  if (x == y) {
    check("equal", rm_kb_equal(a, b, W), x, x, y, 0);
  } else {
    check("differ", rm_kb_differ(a, view(y, M), W), x, x, y, 0);
  }
  if (!holds(a, x) || (exact && rm_kb_clash(a, b, W) != (x != y))) {
    g_fail++;
  }
  if (rm_kb_clash(a, b, W) && x == y) {
    g_fail++;
  }
}

int main(void) {
  unsigned x;
  unsigned y;
  int k;
  for (x = 0; x <= M; x++) {
    for (y = 0; y <= M; y++) {
      pair(x, y, M, M);
      pair(x, y, 0, 0);
      for (k = 0; k < MASKS; k++) {
        pair(x, y, next_mask(), next_mask());
      }
    }
  }
  printf("riscv bits: %ld passed, %d failed\n", g_pass, g_fail);
  return g_fail != 0;
}
