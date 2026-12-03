#include "codegen/binary/riscv_ir.h"
#include "ir/ir_optimize.h"

#include <mtlc/build.h>
#include <mtlc/mtlc.h>
#include <mtlc/pipeline.h>

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PROGRAM_BASE 0x80100000ull

static int g_pass = 0;
static int g_fail = 0;
static int g_programs = 0;
static int g_skipped_opt = 0;
static const char *g_outdir = NULL;
static MtlcContext *g_ctx = NULL;

static void check(int ok, const char *fmt, ...) {
  va_list ap;
  if (ok) {
    g_pass++;
    return;
  }
  g_fail++;
  printf("FAIL: ");
  va_start(ap, fmt);
  vprintf(fmt, ap);
  va_end(ap);
  printf("\n");
}

typedef struct {
  MtlcTypeKind kind;
  const char *name;
  int bits;
  int is_unsigned;
} Kind;

static const Kind KINDS[] = {
    {MTLC_TYPE_INT8, "i8", 8, 0},    {MTLC_TYPE_UINT8, "u8", 8, 1},
    {MTLC_TYPE_INT16, "i16", 16, 0}, {MTLC_TYPE_UINT16, "u16", 16, 1},
    {MTLC_TYPE_INT32, "i32", 32, 0}, {MTLC_TYPE_UINT32, "u32", 32, 1},
    {MTLC_TYPE_INT64, "i64", 64, 0}, {MTLC_TYPE_UINT64, "u64", 64, 1},
};
#define KIND_COUNT ((int)(sizeof(KINDS) / sizeof(KINDS[0])))

enum { K_I8, K_U8, K_I16, K_U16, K_I32, K_U32, K_I64, K_U64 };

static const MtlcType *ty(int k) { return mtlc_type_scalar(KINDS[k].kind); }

static uint64_t canon(int k, uint64_t v) {
  switch (k) {
  case K_I8: return (uint64_t)(int64_t)(int8_t)(uint8_t)v;
  case K_U8: return (uint64_t)(uint8_t)v;
  case K_I16: return (uint64_t)(int64_t)(int16_t)(uint16_t)v;
  case K_U16: return (uint64_t)(uint16_t)v;
  case K_I32: return (uint64_t)(int64_t)(int32_t)(uint32_t)v;
  case K_U32: return (uint64_t)(uint32_t)v;
  default: return v;
  }
}

static uint64_t smax_of(int k) {
  return ((uint64_t)1 << (KINDS[k].bits - 1)) - 1;
}

static uint64_t smin_of(int k) { return canon(k, smax_of(k) + 1); }

#define DEFINE_MODEL(NAME, T, U, SIGNED)                                      \
  static uint64_t NAME##_out(T v) {                                           \
    return SIGNED ? (uint64_t)(int64_t)v : (uint64_t)v;                       \
  }                                                                           \
  static uint64_t NAME##_bin(const char *op, uint64_t ra, uint64_t rb) {      \
    T a = (T)ra;                                                              \
    T b = (T)rb;                                                              \
    uint64_t ua = (uint64_t)(U)ra;                                            \
    uint64_t ub = (uint64_t)(U)rb;                                            \
    unsigned n = (unsigned)(ub & 63u);                                        \
    if (!strcmp(op, "+")) return NAME##_out((T)(U)(ua + ub));                 \
    if (!strcmp(op, "-")) return NAME##_out((T)(U)(ua - ub));                 \
    if (!strcmp(op, "*")) return NAME##_out((T)(U)(ua * ub));                 \
    if (!strcmp(op, "/")) return NAME##_out((T)(a / b));                      \
    if (!strcmp(op, "%")) return NAME##_out((T)(a % b));                      \
    if (!strcmp(op, "&")) return NAME##_out((T)(U)(ua & ub));                 \
    if (!strcmp(op, "|")) return NAME##_out((T)(U)(ua | ub));                 \
    if (!strcmp(op, "^")) return NAME##_out((T)(U)(ua ^ ub));                 \
    if (!strcmp(op, "<<")) return NAME##_out((T)(U)(ua << n));                \
    if (!strcmp(op, ">>")) {                                                  \
      \
      if (SIGNED && ua > (uint64_t)((U)~(U)0 >> 1))                           \
        return NAME##_out((T)~((T)~a >> n));                                  \
      return NAME##_out((T)(a >> n));                                         \
    }                                                                         \
    if (!strcmp(op, "==")) return a == b;                                     \
    if (!strcmp(op, "!=")) return a != b;                                     \
    if (!strcmp(op, "<")) return a < b;                                       \
    if (!strcmp(op, "<=")) return a <= b;                                     \
    if (!strcmp(op, ">")) return a > b;                                       \
    if (!strcmp(op, ">=")) return a >= b;                                     \
    if (!strcmp(op, "&&")) return a != 0 && b != 0;                           \
    if (!strcmp(op, "||")) return a != 0 || b != 0;                           \
    fprintf(stderr, "model: unknown binary '%s'\n", op);                      \
    abort();                                                                  \
  }                                                                           \
  static uint64_t NAME##_un(const char *op, uint64_t ra) {                    \
    T a = (T)ra;                                                              \
    uint64_t ua = (uint64_t)(U)ra;                                            \
    if (!strcmp(op, "-")) return NAME##_out((T)(U)(0u - ua));                 \
    if (!strcmp(op, "~")) return NAME##_out((T)(U)~ua);                       \
    if (!strcmp(op, "!")) return a == 0;                                      \
    fprintf(stderr, "model: unknown unary '%s'\n", op);                       \
    abort();                                                                  \
  }

DEFINE_MODEL(m_i8, int8_t, uint8_t, 1)
DEFINE_MODEL(m_u8, uint8_t, uint8_t, 0)
DEFINE_MODEL(m_i16, int16_t, uint16_t, 1)
DEFINE_MODEL(m_u16, uint16_t, uint16_t, 0)
DEFINE_MODEL(m_i32, int32_t, uint32_t, 1)
DEFINE_MODEL(m_u32, uint32_t, uint32_t, 0)
DEFINE_MODEL(m_i64, int64_t, uint64_t, 1)
DEFINE_MODEL(m_u64, uint64_t, uint64_t, 0)

static uint64_t model_bin(int k, const char *op, uint64_t a, uint64_t b) {
  switch (k) {
  case K_I8: return m_i8_bin(op, a, b);
  case K_U8: return m_u8_bin(op, a, b);
  case K_I16: return m_i16_bin(op, a, b);
  case K_U16: return m_u16_bin(op, a, b);
  case K_I32: return m_i32_bin(op, a, b);
  case K_U32: return m_u32_bin(op, a, b);
  case K_I64: return m_i64_bin(op, a, b);
  default: return m_u64_bin(op, a, b);
  }
}

static uint64_t model_un(int k, const char *op, uint64_t a) {
  switch (k) {
  case K_I8: return m_i8_un(op, a);
  case K_U8: return m_u8_un(op, a);
  case K_I16: return m_i16_un(op, a);
  case K_U16: return m_u16_un(op, a);
  case K_I32: return m_i32_un(op, a);
  case K_U32: return m_u32_un(op, a);
  case K_I64: return m_i64_un(op, a);
  default: return m_u64_un(op, a);
  }
}

static void check_model(void) {
  check(model_bin(K_I32, "+", 0x7fffffff, 1) == 0xffffffff80000000ull,
        "model: int32 0x7fffffff + 1");
  check(model_bin(K_U32, "*", 0xffffffff, 3) == 0xfffffffdull,
        "model: uint32 0xffffffff * 3");
  check(model_bin(K_I32, "-", canon(K_I32, 0x80000000), 1) == 0x7fffffffull,
        "model: int32 -2147483648 - 1");
  check(model_bin(K_I8, ">>", canon(K_I8, 0x80), 7) == ~0ull,
        "model: int8 -128 >> 7");
  check(model_bin(K_U16, ">>", 0x8000, 15) == 1, "model: uint16 0x8000 >> 15");
  check(model_bin(K_I16, "/", canon(K_I16, (uint64_t)-7), 2) ==
            (uint64_t)-3,
        "model: int16 -7 / 2");
  check(model_bin(K_U32, "<", 0xffffffff, 1) == 0 &&
            model_bin(K_I32, "<", ~0ull, 1) == 1,
        "model: -1 < 1 signed vs unsigned");
  check(model_un(K_U8, "-", 1) == 0xff && model_un(K_I8, "~", 0) == ~0ull,
        "model: uint8 -1, int8 ~0");
  check(smin_of(K_I16) == 0xffffffffffff8000ull && smin_of(K_U16) == 0x8000,
        "model: smin");
}

typedef struct {
  char name[64];
  int optimize;
  MtlcBuilder *b;
  MtlcFn *fn;
  MtlcValue h;
  uint64_t model_h;
  int locals;
} Prog;

static void prog_init(Prog *p, const char *name, int optimize) {
  memset(p, 0, sizeof(*p));
  snprintf(p->name, sizeof p->name, "%s%s", name, optimize ? "_opt" : "");
  p->optimize = optimize;
  p->b = mtlc_builder_create();
}

static void prog_main(Prog *p) {
  const MtlcType *u64 = ty(K_U64);
  p->fn = mtlc_builder_function(p->b, "main", ty(K_I64), NULL, NULL, 0, 0);
  p->h = mtlc_local(p->fn, "h", u64);
  mtlc_assign(p->fn, p->h, mtlc_const_int(p->fn, u64, 7));
  p->model_h = 7;
}

static MtlcValue opaque(Prog *p, int k, uint64_t v) {
  char name[32];
  MtlcValue local;
  snprintf(name, sizeof name, "v%d", p->locals++);
  local = mtlc_local(p->fn, name, ty(k));
  mtlc_assign(p->fn, local,
              mtlc_const_int(p->fn, ty(k), (long long)canon(k, v)));
  return local;
}

static MtlcValue cst(Prog *p, int k, uint64_t v) {
  return mtlc_const_int(p->fn, ty(k), (long long)canon(k, v));
}

static void fold(Prog *p, MtlcValue value, uint64_t model_value) {
  const MtlcType *u64 = ty(K_U64);
  MtlcValue t = mtlc_binary(p->fn, "*", p->h, mtlc_const_int(p->fn, u64, 31),
                            u64);
  mtlc_assign(p->fn, p->h, mtlc_binary(p->fn, "+", t, value, u64));
  p->model_h = p->model_h * 31u + model_value;
}

static void fold_const(Prog *p, uint64_t v) {
  fold(p, mtlc_const_int(p->fn, ty(K_U64), (long long)v), v);
}

static void append_manifest(const char *name, int xlen, unsigned expected) {
  char path[1024];
  FILE *f;
  snprintf(path, sizeof path, "%s/manifest.txt", g_outdir);
  f = fopen(path, "a");
  check(f != NULL, "%s: cannot open %s", name, path);
  if (!f) {
    return;
  }
  fprintf(f, "%s %d %u\n", name, xlen, expected);
  fclose(f);
}

static void destroy_module(const Prog *p, MtlcModule *m) {
  uintptr_t ir = (uintptr_t)mtlc_module_ir(m);
  mtlc_module_destroy(m);
  check((uintptr_t)ir_optimize_get_program() != ir,
        "%s: the optimizer still holds the destroyed program", p->name);
}

static void prog_finish(Prog *p) {
  const MtlcType *u64 = ty(K_U64);
  MtlcModule *m;
  char path[1024];
  char error[512];
  int xlen;
  unsigned expected = (unsigned)((p->model_h % 251u) & 0xffu);
  MtlcValue r = mtlc_binary(p->fn, "%", p->h, mtlc_const_int(p->fn, u64, 251),
                            u64);
  mtlc_return(p->fn, r);
  if (!mtlc_builder_ok(p->b)) {
    check(0, "%s: builder: %s", p->name, mtlc_builder_error(p->b));
    mtlc_builder_destroy(p->b);
    return;
  }
  m = mtlc_builder_finish(p->b);
  p->b = NULL;
  check(m != NULL, "%s: mtlc_builder_finish", p->name);
  if (!m) {
    return;
  }
  if (p->optimize) {
    mtlc_context_clear_error(g_ctx);
    if (!mtlc_optimize_for(g_ctx, m, MTLC_ARCH_ARM64)) {
      const char *why = mtlc_context_last_error(g_ctx);
      printf("SKIP %s: mtlc_optimize_for(ARM64) refused the module: %s\n",
             p->name, why ? why : "(no message)");
      g_skipped_opt++;
      destroy_module(p, m);
      return;
    }
  }
  for (xlen = 64; xlen >= 32; xlen -= 32) {
    snprintf(path, sizeof path, "%s/%s.rv%d.bin", g_outdir, p->name, xlen);
    error[0] = '\0';
    if (!riscv_ir_write_flat((const IRProgram *)mtlc_module_ir(m), path,
                             PROGRAM_BASE, xlen, error, sizeof error)) {
      check(0, "%s (rv%d): riscv_ir_write_flat: %s", p->name, xlen, error);
      continue;
    }
    g_pass++;
    g_programs++;
    append_manifest(p->name, xlen, expected);
  }
  destroy_module(p, m);
}

typedef void (*BuildFn)(Prog *p, int k);

static void emit_program(const char *name, BuildFn build, int k) {
  int optimize;
  for (optimize = 0; optimize < 2; optimize++) {
    Prog p;
    prog_init(&p, name, optimize);
    build(&p, k);
    prog_finish(&p);
  }
}

static void emit_plain(const char *name, BuildFn build, int k) {
  Prog p;
  prog_init(&p, name, 0);
  build(&p, k);
  prog_finish(&p);
}

static void bin_rr(Prog *p, int k, const char *op, uint64_t a, uint64_t b) {
  uint64_t ca = canon(k, a), cb = canon(k, b);
  MtlcValue r = mtlc_binary(p->fn, op, opaque(p, k, ca), opaque(p, k, cb),
                            ty(k));
  fold(p, r, model_bin(k, op, ca, cb));
}

static void bin_ri(Prog *p, int k, const char *op, uint64_t a, uint64_t b) {
  uint64_t ca = canon(k, a), cb = canon(k, b);
  MtlcValue r = mtlc_binary(p->fn, op, opaque(p, k, ca), cst(p, k, cb), ty(k));
  fold(p, r, model_bin(k, op, ca, cb));
}

static void un_r(Prog *p, int k, const char *op, uint64_t a) {
  uint64_t ca = canon(k, a);
  MtlcValue r = mtlc_unary(p->fn, op, opaque(p, k, ca), ty(k));
  fold(p, r, model_un(k, op, ca));
}

#define PAT_A 0x5a5a5a5a5a5a5a5aull
#define PAT_B 0x3c3c3c3c3c3c3c3dull
#define PAT_C 0x8081828384858687ull

static void build_arith(Prog *p, int k) {
  static const char *const ops[] = {"+", "-", "*"};
  const uint64_t smax = smax_of(k), smin = smin_of(k);
  const uint64_t pairs[][2] = {
      {smax, 1},       {smin, 1},          {~0ull, 3},
      {smax, smax},    {smin, smin},       {PAT_A, PAT_B},
      {(uint64_t)-2, (uint64_t)-3},        {1, ~0ull},
      {smax, smin},    {PAT_C, 0x10001},
  };
  const uint64_t imms[] = {1, (uint64_t)-1, 3, 2047, (uint64_t)-2048};
  size_t o, i;
  prog_main(p);
  for (o = 0; o < 3; o++) {
    for (i = 0; i < sizeof pairs / sizeof pairs[0]; i++) {
      bin_rr(p, k, ops[o], pairs[i][0], pairs[i][1]);
    }
    for (i = 0; i < sizeof imms / sizeof imms[0]; i++) {
      bin_ri(p, k, ops[o], smax, imms[i]);
      bin_ri(p, k, ops[o], smin, imms[i]);
      bin_ri(p, k, ops[o], PAT_C, imms[i]);
    }
  }
}

static void build_divrem(Prog *p, int k) {
  static const char *const ops[] = {"/", "%"};
  const uint64_t smax = smax_of(k), smin = smin_of(k);
  const uint64_t pairs[][2] = {
      {smin, 3},
      {(uint64_t)-7, 2},
      {7, (uint64_t)-2},
      {(uint64_t)-7, (uint64_t)-2},
      {smax, ~0ull},
      {~0ull, 7},
      {smin, smax},
      {smax, smin},
      {PAT_A, PAT_B},
      {PAT_C, 10},
      {(uint64_t)-2, ~0ull},
      {smin, (uint64_t)-2},
  };
  size_t o, i;
  prog_main(p);
  for (o = 0; o < 2; o++) {
    for (i = 0; i < sizeof pairs / sizeof pairs[0]; i++) {
      uint64_t a = canon(k, pairs[i][0]), b = canon(k, pairs[i][1]);
      if (b == 0 || (!KINDS[k].is_unsigned && a == smin && b == ~0ull)) {
        continue;
      }
      bin_rr(p, k, ops[o], a, b);
      bin_ri(p, k, ops[o], a, b);
    }
  }
}

static uint64_t model_divedge(int k, const char *op, uint64_t a, uint64_t b) {
  if (!KINDS[k].is_unsigned && a == smin_of(k) && b == ~0ull) {
    return op[0] == '/' ? a : 0;
  }
  return model_bin(k, op, a, b);
}

static void build_divedge(Prog *p, int k) {
  static const char *const ops[] = {"/", "%"};
  const uint64_t smax = smax_of(k), smin = smin_of(k);
  const uint64_t pairs[][2] = {
      {smin, ~0ull},  {smin, 1},         {smax, ~0ull},
      {PAT_A, ~0ull}, {smin + 1, ~0ull}, {0, ~0ull},
      {1, ~0ull},     {smax, 1},         {~0ull, ~0ull},
      {0x100000000ull, ~0ull},
  };
  size_t o, i;
  prog_main(p);
  for (o = 0; o < 2; o++) {
    for (i = 0; i < sizeof pairs / sizeof pairs[0]; i++) {
      uint64_t a = canon(k, pairs[i][0]), b = canon(k, pairs[i][1]);
      MtlcValue r = mtlc_binary(p->fn, ops[o], opaque(p, k, a),
                                opaque(p, k, b), ty(k));
      fold(p, r, model_divedge(k, ops[o], a, b));
    }
  }
}

static void build_shift(Prog *p, int k) {
  static const char *const ops[] = {"<<", ">>"};
  const uint64_t values[] = {smin_of(k), ~0ull, PAT_A, 1, smax_of(k), PAT_C};
  const uint64_t counts[] = {0, 1, (uint64_t)(KINDS[k].bits - 1)};
  size_t o, v, c;
  prog_main(p);
  for (o = 0; o < 2; o++) {
    for (v = 0; v < sizeof values / sizeof values[0]; v++) {
      for (c = 0; c < 3; c++) {
        bin_rr(p, k, ops[o], values[v], counts[c]);
        bin_ri(p, k, ops[o], values[v], counts[c]);
      }
    }
  }
}

static void build_logic(Prog *p, int k) {
  static const char *const ops[] = {"&", "|", "^"};
  static const char *const logical[] = {"&&", "||"};
  static const char *const unary[] = {"-", "~", "!"};
  const uint64_t smax = smax_of(k), smin = smin_of(k);
  const uint64_t pairs[][2] = {
      {~0ull, smin}, {PAT_A, PAT_B}, {smax, (uint64_t)-2},
      {smin, 1},     {PAT_C, PAT_A}, {0, smax},
  };
  const uint64_t imms[] = {0x7ff, (uint64_t)-1, (uint64_t)-2048, 0x555};
  const uint64_t truthy[][2] = {{0, 5}, {3, 0}, {2, 4}, {0, 0}, {smin, smin}};
  const uint64_t values[] = {0, 1, smin, smax, ~0ull, PAT_A, PAT_C};
  size_t o, i;
  prog_main(p);
  for (o = 0; o < 3; o++) {
    for (i = 0; i < sizeof pairs / sizeof pairs[0]; i++) {
      bin_rr(p, k, ops[o], pairs[i][0], pairs[i][1]);
    }
    for (i = 0; i < sizeof imms / sizeof imms[0]; i++) {
      bin_ri(p, k, ops[o], PAT_C, imms[i]);
      bin_ri(p, k, ops[o], smin, imms[i]);
    }
  }
  for (o = 0; o < 2; o++) {
    for (i = 0; i < sizeof truthy / sizeof truthy[0]; i++) {
      bin_rr(p, k, logical[o], truthy[i][0], truthy[i][1]);
    }
  }
  for (o = 0; o < 3; o++) {
    for (i = 0; i < sizeof values / sizeof values[0]; i++) {
      un_r(p, k, unary[o], values[i]);
    }
  }
}

static void build_compare(Prog *p, int k) {
  static const char *const ops[] = {"==", "!=", "<", "<=", ">", ">="};
  const uint64_t smax = smax_of(k), smin = smin_of(k);
  const uint64_t pairs[][2] = {
      {~0ull, 1}, {1, ~0ull}, {smin, smax}, {smax, smin},
      {smin, 0},  {5, 5},     {PAT_C, PAT_A},
  };
  size_t o, i;
  uint64_t tag = 1000;
  prog_main(p);
  for (o = 0; o < 6; o++) {
    for (i = 0; i < sizeof pairs / sizeof pairs[0]; i++) {
      uint64_t a = canon(k, pairs[i][0]), b = canon(k, pairs[i][1]);
      uint64_t truth = model_bin(k, ops[o], a, b);
      int fused;
      bin_rr(p, k, ops[o], a, b);
      bin_ri(p, k, ops[o], a, b);
      for (fused = 0; fused < 2; fused++) {
        MtlcLabel no = mtlc_label_new(p->fn, "no");
        MtlcLabel end = mtlc_label_new(p->fn, "end");
        MtlcValue c = mtlc_binary(p->fn, ops[o], opaque(p, k, a),
                                  opaque(p, k, b), ty(k));
        uint64_t before = p->model_h;
        if (!fused) {
          fold(p, c, truth);
        }
        mtlc_branch_if_zero_to(p->fn, c, no);
        fold_const(p, tag);
        mtlc_jump_to(p->fn, end);
        mtlc_label_here(p->fn, no);
        fold_const(p, tag + 1);
        mtlc_label_here(p->fn, end);
        p->model_h = before;
        if (!fused) {
          p->model_h = p->model_h * 31u + truth;
        }
        p->model_h = p->model_h * 31u + (truth ? tag : tag + 1);
        tag += 2;
      }
    }
  }
}

static void build_cast_from(Prog *p, int k) {
  const uint64_t values[] = {smin_of(k), smax_of(k), ~0ull, PAT_A, PAT_C, 1,
                             0x17f};
  size_t i;
  int t;
  prog_main(p);
  for (i = 0; i < sizeof values / sizeof values[0]; i++) {
    uint64_t v = canon(k, values[i]);
    MtlcValue src = opaque(p, k, v);
    for (t = 0; t < KIND_COUNT; t++) {
      fold(p, mtlc_cast(p->fn, src, ty(t)), canon(t, v));
    }
  }
}

static void build_cast_chain(Prog *p, int k) {
  const uint64_t values[] = {PAT_C, 0xfedcba98765432f0ull,
                             0x00000000000000ffull, 0xffffffffffff7f80ull};
  static const int chain[] = {K_U8, K_I32, K_U16, K_I64};
  size_t i, c;
  (void)k;
  prog_main(p);
  for (i = 0; i < sizeof values / sizeof values[0]; i++) {
    int from_result;
    for (from_result = 0; from_result < 2; from_result++) {
      uint64_t v = values[i];
      MtlcValue cur;
      if (from_result) {
        cur = mtlc_binary(p->fn, "-", opaque(p, K_I64, v),
                          mtlc_const_int(p->fn, ty(K_I64), 1), ty(K_I64));
        v = v - 1;
      } else {
        cur = opaque(p, K_I64, v);
      }
      for (c = 0; c < sizeof chain / sizeof chain[0]; c++) {
        cur = mtlc_cast(p->fn, cur, ty(chain[c]));
        v = canon(chain[c], v);
        fold(p, cur, v);
      }
    }
  }
}

static void build_memory(Prog *p, int k) {
  static const struct {
    int kind;
    unsigned offset;
    uint64_t value;
  } stores[] = {
      {K_U64, 0, 0x80f17f02fe037f84ull},
      {K_I32, 8, 0x1234567880000001ull},
      {K_U16, 12, 0xdeadbeef00008001ull},
      {K_I8, 14, 0x77ffull},
      {K_U8, 15, 0x0180ull},
      {K_I16, 16, 0xfffffffffffffffeull},
      {K_U32, 20, 0xabcdef01fffffffeull},
      {K_I64, 24, 0xfffffffffffffffdull},
      {K_I16, 18, 0x0000000000017fffull},
      {K_U8, 1, 0xa5ull},
  };
  unsigned char bytes[32];
  const MtlcType *u64 = ty(K_U64);
  const MtlcType *ptr = mtlc_type_pointer(ty(K_U8));
  MtlcValue buf, base;
  size_t s;
  int t;
  (void)k;
  memset(bytes, 0, sizeof bytes);
  prog_main(p);
  buf = mtlc_local(p->fn, "buf", mtlc_type_array(u64, 4));
  base = mtlc_address_of(p->fn, buf, ptr);
  for (s = 0; s < 4; s++) {
    MtlcValue at = mtlc_binary(p->fn, "+", base,
                               mtlc_const_int(p->fn, u64, (long long)(s * 8)),
                               ptr);
    mtlc_store(p->fn, at, mtlc_const_int(p->fn, u64, 0), u64);
  }
  for (s = 0; s < sizeof stores / sizeof stores[0]; s++) {
    int sk = stores[s].kind;
    unsigned size = (unsigned)KINDS[sk].bits / 8u, j;
    MtlcValue v = opaque(p, K_I64, stores[s].value);
    MtlcValue at = mtlc_binary(
        p->fn, "+", base, mtlc_const_int(p->fn, u64, stores[s].offset), ptr);
    mtlc_store(p->fn, at, v, ty(sk));
    for (j = 0; j < size; j++) {
      bytes[stores[s].offset + j] = (unsigned char)(stores[s].value >> (8 * j));
    }
  }
  for (t = 0; t < KIND_COUNT; t++) {
    unsigned size = (unsigned)KINDS[t].bits / 8u, off;
    for (off = 0; off + size <= 32; off += size) {
      uint64_t raw = 0;
      unsigned j;
      MtlcValue at = mtlc_binary(p->fn, "+", base,
                                 mtlc_const_int(p->fn, u64, off), ptr);
      for (j = 0; j < size; j++) {
        raw |= (uint64_t)bytes[off + j] << (8 * j);
      }
      fold(p, mtlc_load(p->fn, at, ty(t)), canon(t, raw));
    }
  }
}

static void build_call(Prog *p, int k) {
  static const char *const names[] = {"a", "b"};
  const MtlcType *params[2];
  const uint64_t args[][2] = {
      {0x123456787fffffffull, 0xfedcba9800000003ull},
      {0x00000001ffffffffull, 0x80000000fffffffeull},
      {0xffffffff00000005ull, 0x0000000180000000ull},
      {0x7fffffff80000000ull, 0x00000000ffffffffull},
  };
  MtlcFn *fn;
  size_t i;
  (void)k;
  params[0] = ty(K_I32);
  params[1] = ty(K_U32);

  fn = mtlc_builder_function(p->b, "sub32", ty(K_I32), names, params, 2, 0);
  mtlc_fn_set_noinline(fn);
  mtlc_return(fn, mtlc_binary(fn, "-", mtlc_fn_param(fn, 0),
                              mtlc_fn_param(fn, 1), ty(K_I32)));

  fn = mtlc_builder_function(p->b, "mix32", ty(K_U32), names, params, 2, 0);
  mtlc_fn_set_noinline(fn);
  {
    MtlcValue prod = mtlc_binary(fn, "*", mtlc_fn_param(fn, 0),
                                 mtlc_fn_param(fn, 1), ty(K_U32));
    MtlcValue quot = mtlc_binary(fn, "/", mtlc_fn_param(fn, 1),
                                 mtlc_const_int(fn, ty(K_U32), 3), ty(K_U32));
    mtlc_return(fn, mtlc_binary(fn, "+", prod, quot, ty(K_U32)));
  }

  fn = mtlc_builder_function(p->b, "pa", ty(K_I64), names, params, 2, 0);
  mtlc_fn_set_noinline(fn);
  mtlc_return(fn, mtlc_cast(fn, mtlc_fn_param(fn, 0), ty(K_I64)));
  fn = mtlc_builder_function(p->b, "pb", ty(K_I64), names, params, 2, 0);
  mtlc_fn_set_noinline(fn);
  mtlc_return(fn, mtlc_cast(fn, mtlc_fn_param(fn, 1), ty(K_I64)));

  prog_main(p);
  for (i = 0; i < sizeof args / sizeof args[0]; i++) {
    MtlcValue av[2];
    int32_t a = (int32_t)(uint32_t)args[i][0];
    uint32_t b = (uint32_t)args[i][1];
    av[0] = opaque(p, K_I64, args[i][0]);
    av[1] = opaque(p, K_I64, args[i][1]);
    fold(p, mtlc_call(p->fn, "sub32", av, 2, ty(K_I32)),
         (uint64_t)(int64_t)(int32_t)((uint32_t)a - b));
    fold(p, mtlc_call(p->fn, "mix32", av, 2, ty(K_U32)),
         (uint64_t)(uint32_t)((uint32_t)a * b + b / 3u));
    fold(p, mtlc_call(p->fn, "pa", av, 2, ty(K_I64)),
         (uint64_t)(int64_t)a);
    fold(p, mtlc_call(p->fn, "pb", av, 2, ty(K_I64)), (uint64_t)b);
  }
}

int main(int argc, char **argv) {
  char path[1024];
  char name[64];
  FILE *f;
  int k;
  if (argc != 2) {
    fprintf(stderr, "usage: %s <outdir>\n", argv[0]);
    return 2;
  }
  g_outdir = argv[1];
  snprintf(path, sizeof path, "%s/manifest.txt", g_outdir);
  f = fopen(path, "w");
  if (!f) {
    fprintf(stderr, "cannot write %s\n", path);
    return 2;
  }
  fclose(f);
  g_ctx = mtlc_context_create();
  if (!g_ctx) {
    fprintf(stderr, "cannot create a context\n");
    return 2;
  }
  mtlc_context_set_opt_level(g_ctx, 1);

  check_model();
  for (k = 0; k < KIND_COUNT; k++) {
    snprintf(name, sizeof name, "arith_%s", KINDS[k].name);
    emit_program(name, build_arith, k);
    snprintf(name, sizeof name, "divrem_%s", KINDS[k].name);
    emit_program(name, build_divrem, k);
    snprintf(name, sizeof name, "shift_%s", KINDS[k].name);
    emit_program(name, build_shift, k);
    snprintf(name, sizeof name, "logic_%s", KINDS[k].name);
    emit_program(name, build_logic, k);
    snprintf(name, sizeof name, "cmp_%s", KINDS[k].name);
    emit_program(name, build_compare, k);
    snprintf(name, sizeof name, "cast_from_%s", KINDS[k].name);
    emit_program(name, build_cast_from, k);
    snprintf(name, sizeof name, "divedge_%s", KINDS[k].name);
    emit_plain(name, build_divedge, k);
  }
  emit_program("cast_chain", build_cast_chain, 0);
  emit_program("memory", build_memory, 0);
  emit_program("call_typed", build_call, 0);

  mtlc_context_destroy(g_ctx);
  printf("%d programs written, %d optimised variants skipped\n", g_programs,
         g_skipped_opt);
  printf("%d passed, %d failed\n", g_pass, g_fail);
  puts(g_fail ? "RESULT: FAIL" : "RESULT: PASS");
  return g_fail ? 1 : 0;
}
