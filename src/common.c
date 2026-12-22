#include "common.h"
#include "string_intern.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *const g_trust_modes[] = {
    "METTLE_TRUST_REFINEMENTS",
    "METTLE_TRUST_EFFECTS",
    "METTLE_TRUST_DEADLINES",
};

int mettle_env_flag(const char *name) {
  const char *value = getenv(name);
  return value && value[0] && !(value[0] == '0' && value[1] == 0);
}

int mettle_trust_mode_set(const char *name) { return mettle_env_flag(name); }

int mettle_trust_mode_active(const char **name_out) {
  size_t i;
  for (i = 0; i < sizeof(g_trust_modes) / sizeof(g_trust_modes[0]); i++) {
    if (mettle_trust_mode_set(g_trust_modes[i])) {
      if (name_out) {
        *name_out = g_trust_modes[i];
      }
      return 1;
    }
  }
  return 0;
}

void mettle_trust_mode_announce(void) {
  size_t i;
  for (i = 0; i < sizeof(g_trust_modes) / sizeof(g_trust_modes[0]); i++) {
    if (!mettle_trust_mode_set(g_trust_modes[i])) {
      continue;
    }
    fprintf(stderr,
            "warning[V0001]: %s is set, so this build records as established "
            "what it did not check\n",
            g_trust_modes[i]);
  }
}

#if defined(_WIN32)
typedef long long MettleClockTicks;
__declspec(dllimport) int __stdcall QueryPerformanceFrequency(MettleClockTicks *frequency);
__declspec(dllimport) int __stdcall QueryPerformanceCounter(MettleClockTicks *counter);
#else
#include <time.h>
#endif

double mettle_now_ms(void) {
#if defined(_WIN32)
  static MettleClockTicks frequency = 0;
  MettleClockTicks counter = 0;

  if (frequency == 0 && !QueryPerformanceFrequency(&frequency)) {
    return 0.0;
  }
  if (frequency == 0) {
    return 0.0;
  }
  QueryPerformanceCounter(&counter);
  return (double)counter * 1000.0 / (double)frequency;
#else
  struct timespec ts;

  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
    return 0.0;
  }
  return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1000000.0;
#endif
}

char *mettle_strdup(const char *text) {
  if (!text) {
    return NULL;
  }
  size_t length = strlen(text) + 1;
  char *copy = malloc(length);
  if (!copy) {
    return NULL;
  }
  memcpy(copy, text, length);
  return copy;
}

#define METTLE_HASH_MEMO_SLOTS 8192u

typedef struct {
  const char *key;
  size_t wide;
  unsigned int narrow;
  unsigned int length;
} MettleHashMemo;

static MTLC_THREAD_LOCAL MettleHashMemo g_hash_memo[METTLE_HASH_MEMO_SLOTS];
static MTLC_THREAD_LOCAL unsigned long long g_hash_memo_epoch;

static const MettleHashMemo *mettle_hash_memo(const char *str) {
  uintptr_t address = (uintptr_t)str;
  unsigned long long epoch = string_intern_epoch();
  MettleHashMemo *memo = NULL;
  const unsigned char *cursor = (const unsigned char *)str;
  size_t wide = METTLE_FNV1A_OFFSET_BASIS;
  unsigned int narrow = METTLE_FNV1A32_OFFSET_BASIS;

  if (!str) {
    return NULL;
  }

  if (g_hash_memo_epoch != epoch) {
    memset(g_hash_memo, 0, sizeof(g_hash_memo));
    g_hash_memo_epoch = epoch;
  }

  memo = &g_hash_memo[(address ^ (address >> 13)) & (METTLE_HASH_MEMO_SLOTS - 1u)];
  if (memo->key == str) {
    return memo;
  }

  if (!string_is_interned(str)) {
    return NULL;
  }

  for (; *cursor; cursor++) {
    wide ^= (size_t)*cursor;
    wide *= METTLE_FNV1A_PRIME;
    narrow ^= *cursor;
    narrow *= METTLE_FNV1A32_PRIME;
  }

  memo->key = str;
  memo->wide = wide;
  memo->narrow = narrow;
  memo->length = (unsigned int)(cursor - (const unsigned char *)str);
  return memo;
}

size_t mettle_fnv1a_hash(const char *str) {
  const MettleHashMemo *memo = mettle_hash_memo(str);
  size_t hash = METTLE_FNV1A_OFFSET_BASIS;

  if (memo) {
    return memo->wide;
  }

  for (const unsigned char *p = (const unsigned char *)str; *p; p++) {
    hash ^= (size_t)*p;
    hash *= METTLE_FNV1A_PRIME;
  }
  return hash;
}

unsigned int mettle_fnv1a32_hash(const char *str) {
  const MettleHashMemo *memo = mettle_hash_memo(str);
  unsigned int hash = METTLE_FNV1A32_OFFSET_BASIS;

  if (memo) {
    return memo->narrow;
  }

  for (const unsigned char *cursor = (const unsigned char *)str; *cursor; cursor++) {
    hash ^= *cursor;
    hash *= METTLE_FNV1A32_PRIME;
  }

  return hash;
}

int mettle_name_hash(const char *str, unsigned int *hash, size_t *length) {
  const MettleHashMemo *memo = mettle_hash_memo(str);
  const unsigned char *cursor = (const unsigned char *)str;
  unsigned int narrow = METTLE_FNV1A32_OFFSET_BASIS;

  if (memo) {
    *hash = memo->narrow;
    *length = memo->length;
    return 1;
  }

  for (; *cursor; cursor++) {
    narrow ^= *cursor;
    narrow *= METTLE_FNV1A32_PRIME;
  }

  *hash = narrow;
  *length = (size_t)(cursor - (const unsigned char *)str);
  return 0;
}

const char *mettle_text_find(const char *text, const char *needle) {
  char first = needle[0];
  if (!first) {
    return text;
  }

  for (const char *start = text; *start; start++) {
    size_t matched = 1;
    if (*start != first) {
      continue;
    }

    while (needle[matched] && start[matched] == needle[matched]) {
      matched++;
    }

    if (!needle[matched]) {
      return start;
    }
  }

  return NULL;
}

const char *mettle_env_once(MettleEnvOnce *once, const char *name) {
  if (!__atomic_load_n(&once->read, __ATOMIC_ACQUIRE)) {
    __atomic_store_n(&once->value, getenv(name), __ATOMIC_RELEASE);
    __atomic_store_n(&once->read, 1, __ATOMIC_RELEASE);
  }

  return __atomic_load_n(&once->value, __ATOMIC_ACQUIRE);
}

void mettle_set_error(char **dest, const char *fmt, ...) {
  char buffer[512];
  va_list args;

  if (!dest) {
    return;
  }

  va_start(args, fmt);
  vsnprintf(buffer, sizeof(buffer), fmt, args);
  va_end(args);

  char *copy = mettle_strdup(buffer);
  if (!copy) {
    return;
  }

  free(*dest);
  *dest = copy;
}

void mettle_free_string(char *str) {
  if (!str) {
    return;
  }
  if (!string_is_interned(str)) {
    free(str);
  }
}

void mettle_free_string_array(char **values, size_t count) {
  if (!values) {
    return;
  }
  for (size_t i = 0; i < count; i++) {
    free(values[i]);
  }
  free(values);
}

uint32_t mettle_f16bits_to_f32bits(uint16_t h) {
  uint32_t sign = ((uint32_t)h & (uint32_t)0x8000u) << (uint32_t)16;
  uint32_t exp = ((uint32_t)h >> (uint32_t)10) & (uint32_t)0x1Fu;
  uint32_t mant = (uint32_t)h & (uint32_t)0x3FFu;
  uint32_t out;
  if (exp == (uint32_t)0) {
    if (mant == (uint32_t)0) {
      return sign;
    }
    {
      uint32_t m = mant;
      int32_t e = (int32_t)-14;
      while ((m & (uint32_t)0x400u) == (uint32_t)0) {
        m <<= (uint32_t)1;
        e -= (int32_t)1;
      }
      m &= (uint32_t)0x3FFu;
      out = sign | ((uint32_t)(e + (int32_t)127) << (uint32_t)23) | (m << (uint32_t)13);
      return out;
    }
  }
  if (exp == (uint32_t)31) {
    if (mant == (uint32_t)0) {
      return sign | (uint32_t)0x7F800000u;
    }
    return sign | (uint32_t)0x7FC00000u | (mant << (uint32_t)13);
  }
  out = sign | ((uint32_t)(exp + (uint32_t)112) << (uint32_t)23) | (mant << (uint32_t)13);
  return out;
}

uint16_t mettle_f32bits_to_f16bits(uint32_t u) {
  uint32_t sign = (u >> (uint32_t)16) & (uint32_t)0x8000u;
  uint32_t exp = (u >> (uint32_t)23) & (uint32_t)0xFFu;
  uint32_t mant = u & (uint32_t)0x7FFFFFu;
  if (exp == (uint32_t)255) {
    if (mant == (uint32_t)0) {
      return (uint16_t)(sign | (uint32_t)0x7C00u);
    }
    return (uint16_t)(sign | (uint32_t)0x7E00u | ((mant >> (uint32_t)13) & (uint32_t)0x01FFu));
  }
  if (exp == (uint32_t)0) {
    return (uint16_t)sign;
  }
  {
    int32_t half_exp = (int32_t)exp - (int32_t)112;
    if (half_exp >= (int32_t)31) {
      return (uint16_t)(sign | (uint32_t)0x7C00u);
    }
    if (half_exp <= (int32_t)0) {
      if (half_exp < (int32_t)-10) {
        return (uint16_t)sign;
      }
      {
        uint32_t full = mant | (uint32_t)0x800000u;
        int32_t shift = (int32_t)14 - half_exp;
        uint32_t keep = full >> (uint32_t)shift;
        uint32_t mask = (shift >= (int32_t)32) ? (uint32_t)0xFFFFFFFFu : (((uint32_t)1 << (uint32_t)shift) - (uint32_t)1);
        uint32_t dropped = full & mask;
        uint32_t half = (uint32_t)1 << (uint32_t)(shift - (int32_t)1);
        if (dropped > half || (dropped == half && (keep & (uint32_t)1u) != (uint32_t)0)) {
          keep += (uint32_t)1;
        }
        if (keep >= (uint32_t)1024) {
          return (uint16_t)(sign | (uint32_t)0x0400u);
        }
        return (uint16_t)(sign | keep);
      }
    }
    {
      uint32_t dropped = mant & (uint32_t)0x1FFFu;
      uint32_t keep = mant >> (uint32_t)13;
      uint32_t half = (uint32_t)0x1000u;
      if (dropped > half || (dropped == half && (keep & (uint32_t)1u) != (uint32_t)0)) {
        keep += (uint32_t)1;
        if (keep >= (uint32_t)1024) {
          keep = (uint32_t)0;
          half_exp += (int32_t)1;
          if (half_exp >= (int32_t)31) {
            return (uint16_t)(sign | (uint32_t)0x7C00u);
          }
        }
      }
      return (uint16_t)(sign | ((uint32_t)half_exp << (uint32_t)10) | keep);
    }
  }
}

uint32_t mettle_bf16bits_to_f32bits(uint16_t h) {
  return ((uint32_t)h) << (uint32_t)16;
}

uint16_t mettle_f32bits_to_bf16bits(uint32_t u) {
  uint32_t exp = (u >> (uint32_t)23) & (uint32_t)0xFFu;
  uint32_t mant = u & (uint32_t)0x7FFFFFu;
  if (exp == (uint32_t)255) {
    if (mant == (uint32_t)0) {
      return (uint16_t)(u >> (uint32_t)16);
    }
    return (uint16_t)(((u >> (uint32_t)16) & (uint32_t)0xFF80u) | (uint32_t)0x0040u | ((u >> (uint32_t)16) & (uint32_t)0x8000u));
  }
  {
    uint32_t bias = (uint32_t)0x7FFFu + ((u >> (uint32_t)16) & (uint32_t)1u);
    return (uint16_t)((u + bias) >> (uint32_t)16);
  }
}

float mettle_f16bits_to_f32(uint16_t h) {
  uint32_t u = mettle_f16bits_to_f32bits(h);
  float f;
  memcpy(&f, &u, (size_t)4);
  return f;
}

uint16_t mettle_f32_to_f16bits(float f) {
  uint32_t u;
  memcpy(&u, &f, (size_t)4);
  return mettle_f32bits_to_f16bits(u);
}

float mettle_fmaf_exact(float a, float b, float c) {
  double product = (double)a * (double)b;
  double addend = (double)c;
  double sum = product + addend;
  double back = sum - product;
  double error = (product - (sum - back)) + (addend - back);
  if (error != 0.0 && sum == sum && sum - sum == 0.0) {
    uint64_t bits;
    memcpy(&bits, &sum, 8);
    if ((bits & 1u) == 0) {
      bits = (error > 0.0) == (sum > 0.0) ? bits + 1u : bits - 1u;
      memcpy(&sum, &bits, 8);
    }
  }
  return (float)sum;
}

static int mettle_clz128(uint64_t hi, uint64_t lo) {
  uint64_t word = hi ? hi : lo;
  int count = hi ? 0 : 64;
  while (word && !(word >> 63)) {
    word <<= 1;
    count++;
  }
  return word ? count : 128;
}

static void mettle_shl128(uint64_t *hi, uint64_t *lo, int n) {
  if (n >= 64) {
    *hi = *lo << (n - 64);
    *lo = 0;
  } else if (n > 0) {
    *hi = (*hi << n) | (*lo >> (64 - n));
    *lo <<= n;
  }
}

static void mettle_shr128_sticky(uint64_t *hi, uint64_t *lo, int n) {
  uint64_t sticky;
  if (n >= 128) {
    *lo = (*hi | *lo) != 0;
    *hi = 0;
  } else if (n >= 64) {
    sticky = *lo != 0 || (n > 64 && (*hi << (128 - n)) != 0);
    *lo = (*hi >> (n - 64)) | sticky;
    *hi = 0;
  } else if (n > 0) {
    sticky = (*lo << (64 - n)) != 0;
    *lo = (*lo >> n) | (*hi << (64 - n)) | sticky;
    *hi >>= n;
  }
}

static uint64_t mettle_mul64_wide(uint64_t a, uint64_t b, uint64_t *low) {
  uint64_t a_lo = a & 0xFFFFFFFFu;
  uint64_t a_hi = a >> 32;
  uint64_t b_lo = b & 0xFFFFFFFFu;
  uint64_t b_hi = b >> 32;
  uint64_t lo_lo = a_lo * b_lo;
  uint64_t hi_lo = a_hi * b_lo;
  uint64_t cross = (lo_lo >> 32) + (hi_lo & 0xFFFFFFFFu) + a_lo * b_hi;
  *low = (cross << 32) | (lo_lo & 0xFFFFFFFFu);
  return a_hi * b_hi + (hi_lo >> 32) + (cross >> 32);
}

static double mettle_fma_pack(uint64_t sign, uint64_t hi, uint64_t lo,
                              int exponent) {
  int zeros = mettle_clz128(hi, lo);
  int biased;
  int shift;
  uint64_t mantissa;
  uint64_t round;
  uint64_t sticky;
  uint64_t bits;
  double out;
  mettle_shl128(&hi, &lo, zeros);
  biased = exponent - zeros + 1150;
  if (biased >= 2047) {
    bits = sign | 0x7FF0000000000000ULL;
    memcpy(&out, &bits, 8);
    return out;
  }
  shift = biased >= 1 ? 11 : 12 - biased;
  if (shift >= 65) {
    mantissa = 0;
    round = 0;
    sticky = 1;
  } else if (shift == 64) {
    mantissa = 0;
    round = hi >> 63;
    sticky = (hi << 1) != 0 || lo != 0;
  } else {
    mantissa = hi >> shift;
    round = (hi >> (shift - 1)) & 1;
    sticky = (hi & ((1ULL << (shift - 1)) - 1)) != 0 || lo != 0;
  }
  if (round && (sticky || (mantissa & 1))) {
    mantissa++;
  }
  bits = sign | (((uint64_t)(biased >= 1 ? biased - 1 : 0) << 52) + mantissa);
  memcpy(&out, &bits, 8);
  return out;
}

double mettle_fma_exact(double a, double b, double c) {
  const uint64_t magnitude = 0x7FFFFFFFFFFFFFFFULL;
  const uint64_t infinity = 0x7FF0000000000000ULL;
  const uint64_t fraction = 0x000FFFFFFFFFFFFFULL;
  const uint64_t hidden = 0x0010000000000000ULL;
  uint64_t ua, ub, uc, xa, xb, xc, ma, mb, ph, pl, ch, cl;
  uint64_t bh, bl, sh, sl, rh, rl, sp, sc, bs;
  int ea, eb, ec, pe, ce, be, se;
  memcpy(&ua, &a, 8);
  memcpy(&ub, &b, 8);
  memcpy(&uc, &c, 8);
  xa = ua & magnitude;
  xb = ub & magnitude;
  xc = uc & magnitude;
  if (xa >= infinity || xb >= infinity || xa == 0 || xb == 0) {
    return a * b + c;
  }
  if (xc >= infinity) {
    return c + c;
  }
  ea = (int)(xa >> 52);
  eb = (int)(xb >> 52);
  ma = (xa & fraction) | (ea ? hidden : 0);
  mb = (xb & fraction) | (eb ? hidden : 0);
  ea = ea ? ea : 1;
  eb = eb ? eb : 1;
  sp = (ua ^ ub) & ~magnitude;
  ph = mettle_mul64_wide(ma, mb, &pl);
  pe = ea + eb - 2150 - (mettle_clz128(ph, pl) - 2);
  mettle_shl128(&ph, &pl, mettle_clz128(ph, pl) - 2);
  if (xc == 0) {
    return mettle_fma_pack(sp, ph, pl, pe);
  }
  ec = (int)(xc >> 52);
  ch = 0;
  cl = (xc & fraction) | (ec ? hidden : 0);
  ce = (ec ? ec : 1) - 1075 - (mettle_clz128(ch, cl) - 2);
  mettle_shl128(&ch, &cl, mettle_clz128(ch, cl) - 2);
  sc = uc & ~magnitude;
  bh = ph;
  bl = pl;
  be = pe;
  bs = sp;
  sh = ch;
  sl = cl;
  se = ce;
  if (ce > pe || (ce == pe && (ch > ph || (ch == ph && cl > pl)))) {
    bh = ch;
    bl = cl;
    be = ce;
    bs = sc;
    sh = ph;
    sl = pl;
    se = pe;
  }
  mettle_shr128_sticky(&sh, &sl, be - se);
  if (sp == sc) {
    rl = bl + sl;
    rh = bh + sh + (rl < bl);
  } else {
    rl = bl - sl;
    rh = bh - sh - (bl < sl);
    if ((rh | rl) == 0) {
      return 0.0;
    }
  }
  return mettle_fma_pack(bs, rh, rl, be);
}

float mettle_bf16bits_to_f32(uint16_t h) {
  uint32_t u = mettle_bf16bits_to_f32bits(h);
  float f;
  memcpy(&f, &u, (size_t)4);
  return f;
}

uint16_t mettle_f32_to_bf16bits(float f) {
  uint32_t u;
  memcpy(&u, &f, (size_t)4);
  return mettle_f32bits_to_bf16bits(u);
}

uint16_t mettle_f64bits_to_f16bits(uint64_t u) {
  double d;
  float f;
  uint32_t b;
  memcpy(&d, &u, (size_t)8);
  f = (float)d;
  memcpy(&b, &f, (size_t)4);
  return mettle_f32bits_to_f16bits(b);
}

uint16_t mettle_f64bits_to_bf16bits(uint64_t u) {
  double d;
  float f;
  uint32_t b;
  memcpy(&d, &u, (size_t)8);
  f = (float)d;
  memcpy(&b, &f, (size_t)4);
  return mettle_f32bits_to_bf16bits(b);
}

uint64_t mettle_float_to_integer_bits(double value, int to_uint64) {
  if (to_uint64 && value > -1.0 && value < 18446744073709551616.0) {
    return (uint64_t)value;
  }
  if (value >= -9223372036854775808.0 && value < 9223372036854775808.0) {
    return (uint64_t)(int64_t)value;
  }
  return 0x8000000000000000ull;
}

int mettle_f64_is_exact_f16(double d) {
  uint64_t u;
  uint16_t h;
  uint32_t back32;
  uint64_t backu;
  double back;
  memcpy(&u, &d, (size_t)8);
  if ((u & (uint64_t)0x7FF0000000000000ULL) == (uint64_t)0x7FF0000000000000ULL) {
    return 0;
  }
  h = mettle_f64bits_to_f16bits(u);
  back32 = mettle_f16bits_to_f32bits(h);
  {
    float bf;
    memcpy(&bf, &back32, (size_t)4);
    back = (double)bf;
  }
  memcpy(&backu, &back, (size_t)8);
  if ((u & (uint64_t)0x8000000000000000ULL) != (backu & (uint64_t)0x8000000000000000ULL)) {
    return 0;
  }
  return back == d;
}

int mettle_f64_is_exact_bf16(double d) {
  uint64_t u;
  uint16_t h;
  uint32_t back32;
  double back;
  memcpy(&u, &d, (size_t)8);
  if ((u & (uint64_t)0x7FF0000000000000ULL) == (uint64_t)0x7FF0000000000000ULL) {
    return 0;
  }
  h = mettle_f64bits_to_bf16bits(u);
  back32 = mettle_bf16bits_to_f32bits(h);
  {
    float bf;
    memcpy(&bf, &back32, (size_t)4);
    back = (double)bf;
  }
  return back == d;
}

int mettle_f32_is_exact_f16(float f) {
  uint32_t u;
  uint16_t h;
  uint32_t back;
  float bf;
  memcpy(&u, &f, (size_t)4);
  if ((u & (uint32_t)0x7F800000u) == (uint32_t)0x7F800000u) {
    return 0;
  }
  h = mettle_f32bits_to_f16bits(u);
  back = mettle_f16bits_to_f32bits(h);
  memcpy(&bf, &back, (size_t)4);
  return bf == f;
}

int mettle_f32_is_exact_bf16(float f) {
  uint32_t u;
  uint16_t h;
  uint32_t back;
  float bf;
  memcpy(&u, &f, (size_t)4);
  if ((u & (uint32_t)0x7F800000u) == (uint32_t)0x7F800000u) {
    return 0;
  }
  h = mettle_f32bits_to_bf16bits(u);
  back = mettle_bf16bits_to_f32bits(h);
  memcpy(&bf, &back, (size_t)4);
  return bf == f;
}

const char *mettle_path_find(const char *path, const char *part) {
  size_t i;
  size_t k;
  if (!path || !part) {
    return NULL;
  }
  for (i = 0; path[i]; i++) {
    for (k = 0; part[k]; k++) {
      char c = path[i + k];
      if (c != part[k] && !(part[k] == '/' && c == '\\')) {
        break;
      }
    }
    if (!part[k]) {
      return path + i;
    }
  }
  return NULL;
}

const char *mettle_path_base(const char *path) {
  const char *base = path;
  const char *p;
  if (!path) {
    return NULL;
  }
  for (p = path; *p; p++) {
    if (*p == '/' || *p == '\\') {
      base = p + 1;
    }
  }
  return base;
}
