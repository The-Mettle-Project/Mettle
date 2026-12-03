#include "codegen/binary/riscv_mir_egraph.h"

#include "common.h"

#include <stdlib.h>
#include <string.h>

#define RG_W32 1
#define RG_W64 2
#define RG_ANY (RG_W32 | RG_W64)
#define RG_PEEP 4
#define RG_TERMS 6144
#define RG_VARS 8
#define RG_NAME 8

typedef struct {
  const char *name;
  int widths;
  const char *lhs;
  const char *rhs;
  const char *when;
} RgRule;

#define RG_EXT_INNER(outer, inner, widths)                                    \
  {"ext-" outer "-" inner, widths, "(" outer " (" inner " x))",               \
   "(" outer " x)", ""}

#define RG_EXT_KEEP(outer, inner, widths)                                     \
  {"ext-" outer "-keeps-" inner, widths, "(" outer " (" inner " x))",         \
   "(" inner " x)", ""}

#define RG_WORD_KEEP(op, shape)                                               \
  {"word-" op "-is-extended", RG_W64, "(sext32 (" op " " shape "))",          \
   "(" op " " shape ")", ""}

#define RG_FIELD(shift, widths)                                               \
  {"field-" shift "-down", widths | RG_PEEP,                                  \
   "(slli (andi (" shift " x a) m) s)",                                        \
   "(andi (" shift " x (- a s)) (<< m s))",                                    \
   "(and (<u s a) (fits12 (<< m s)))"},                                        \
  {"field-" shift "-same", widths | RG_PEEP,                                  \
   "(slli (andi (" shift " x a) m) s)", "(andi x (<< m s))",                   \
   "(and (= a s) (and (fits12 (<< m s)) (<=s 0 (<< m s))))"},                  \
  {"field-" shift "-up", widths | RG_PEEP,                                    \
   "(slli (andi (" shift " x a) m) s)",                                        \
   "(andi (slli x (- s a)) (<< m s))",                                         \
   "(and (<u a s) (and (fits12 (<< m s)) (<=s 0 (<< m s))))"}

#define RG_PC_BITS(sub, s1)                                                   \
  "(" sub " x (and (" s1 " x 1) (li 1431655765)))"
#define RG_PC_PAIRS(sub, add, s1)                                             \
  "(" add " (and " RG_PC_BITS(sub, s1) " (li 858993459)) (and (" s1 " "       \
  RG_PC_BITS(sub, s1) " 2) (li 858993459)))"
#define RG_PC_FOLD(add, s4, v, k) "(" add " " v " (" s4 " " v " " k "))"
#define RG_PC_MASKED(sub, padd, fadd, s1, s4)                                 \
  "(and " RG_PC_FOLD(fadd, s4, RG_PC_PAIRS(sub, padd, s1), "4")               \
  " (li 252645135))"
#define RG_PC_EIGHT(sub, padd, fadd, s1, s4)                                  \
  RG_PC_FOLD(fadd, s4, RG_PC_MASKED(sub, padd, fadd, s1, s4), "8")
#define RG_POPCOUNT(name, widths, sub, padd, fadd, s1, s4, rhs)               \
  {"zbb-cpop-" name, widths | RG_PEEP,                                        \
   "(andi "                                                                   \
   RG_PC_FOLD(fadd, s4, RG_PC_EIGHT(sub, padd, fadd, s1, s4), "16") " 63)",   \
   rhs, ""}
#define RG_POPCOUNT64(name, sub, padd, fadd, s4)                              \
  RG_POPCOUNT("64-" name, RG_W64, sub, padd, fadd, "srliw", s4, "(cpopw x)")

#define RG_SHADD(n)                                                           \
  {"zba-sh" n "add", RG_ANY | RG_PEEP, "(add (slli x " n ") y)",              \
   "(sh" n "add x y)", ""},                                                   \
  {"zba-sh" n "add-uw", RG_W64 | RG_PEEP,                                     \
   "(add (slli (zext32 x) " n ") y)", "(sh" n "add.uw x y)", ""}

#define RG_SHADD_MORE(n)                                                      \
  {"zba-sh" n "add-uw-slli-uw", RG_W64 | RG_PEEP,                             \
   "(add (slli.uw x " n ") y)", "(sh" n "add.uw x y)", ""},                   \
  {"zba-sh" n "add-mask", RG_ANY | RG_PEEP,                                   \
   "(add (andi (slli x " n ") m) y)",                                         \
   "(sh" n "add (andi x (>>s m " n ")) y)",                                   \
   "(= (& m (- (<< 1 " n ") 1)) 0)"}

#define RG_MUL_SHADD(k, n)                                                    \
  {"zba-mul-" k, RG_ANY | RG_PEEP, "(mul x (li " k "))",                      \
   "(sh" n "add x x)", ""}

#define RG_NOT_OF(op, to)                                                     \
  {"zbb-" to, RG_ANY | RG_PEEP, "(" op " x (xori y -1))", "(" to " x y)", ""}

#define RG_PACKH(lo, hi, shift, widths)                                       \
  {"zbkb-packh-" lo "-" hi "-" shift, widths | RG_PEEP,                       \
   "(or " lo " (" shift " " hi " 8))", "(packh a b)", ""}

#define RG_BOOL(op, shape)                                                    \
  {"bool-nonzero-" op, RG_ANY, "(sltu (li 0) (" op " " shape "))",            \
   "(" op " " shape ")", ""},                                                 \
  {"bool-mask-" op, RG_ANY, "(andi (" op " " shape ") 1)",                    \
   "(" op " " shape ")", ""}

#define RG_BOOL_AND(op, shape)                                                \
  {"bool-and-nonzero-" op, RG_ANY, "(sltu (li 0) (and (" op " " shape ") y))", \
   "(and (" op " " shape ") y)", ""},                                         \
  {"bool-and-mask-" op, RG_ANY, "(andi (and (" op " " shape ") y) 1)",        \
   "(and (" op " " shape ") y)", ""}

static const RgRule g_rg_rules[] = {
    {"fold-add", RG_ANY, "(add (li a) (li b))", "(li (+ a b))", ""},
    {"fold-sub", RG_ANY, "(sub (li a) (li b))", "(li (- a b))", ""},
    {"fold-and", RG_ANY, "(and (li a) (li b))", "(li (& a b))", ""},
    {"fold-or", RG_ANY, "(or (li a) (li b))", "(li (| a b))", ""},
    {"fold-xor", RG_ANY, "(xor (li a) (li b))", "(li (^ a b))", ""},
    {"fold-mul", RG_ANY, "(mul (li a) (li b))", "(li (* a b))", ""},
    {"fold-sll", RG_ANY, "(sll (li a) (li b))",
     "(li (<< a (& b (- xlen 1))))", ""},
    {"fold-srl", RG_ANY, "(srl (li a) (li b))",
     "(li (>>u a (& b (- xlen 1))))", ""},
    {"fold-sra", RG_ANY, "(sra (li a) (li b))",
     "(li (>>s a (& b (- xlen 1))))", ""},
    {"fold-slt", RG_ANY, "(slt (li a) (li b))", "(li (lts a b))", ""},
    {"fold-sltu", RG_ANY, "(sltu (li a) (li b))", "(li (ltu a b))", ""},
    {"fold-divu", RG_ANY, "(divu (li a) (li b))", "(li (/u a b))",
     "(!= b 0)"},
    {"fold-remu", RG_ANY, "(remu (li a) (li b))", "(li (%u a b))",
     "(!= b 0)"},
    {"fold-div", RG_ANY, "(div (li a) (li b))", "(li (/s a b))",
     "(and (!= b 0) (!= b -1))"},
    {"fold-rem", RG_ANY, "(rem (li a) (li b))", "(li (%s a b))",
     "(and (!= b 0) (!= b -1))"},
    {"fold-addi", RG_ANY, "(addi (li a) c)", "(li (+ a c))", ""},
    {"fold-andi", RG_ANY, "(andi (li a) c)", "(li (& a c))", ""},
    {"fold-ori", RG_ANY, "(ori (li a) c)", "(li (| a c))", ""},
    {"fold-xori", RG_ANY, "(xori (li a) c)", "(li (^ a c))", ""},
    {"fold-slti", RG_ANY, "(slti (li a) c)", "(li (lts a c))", ""},
    {"fold-sltiu", RG_ANY, "(sltiu (li a) c)", "(li (ltu a c))", ""},
    {"fold-slli", RG_ANY, "(slli (li a) c)", "(li (<< a c))", ""},
    {"fold-srli", RG_ANY, "(srli (li a) c)", "(li (>>u a c))", ""},
    {"fold-srai", RG_ANY, "(srai (li a) c)", "(li (>>s a c))", ""},
    {"fold-sext8", RG_ANY, "(sext8 (li a))", "(li (sext8 a))", ""},
    {"fold-zext8", RG_ANY, "(zext8 (li a))", "(li (zext8 a))", ""},
    {"fold-sext16", RG_ANY, "(sext16 (li a))", "(li (sext16 a))", ""},
    {"fold-zext16", RG_ANY, "(zext16 (li a))", "(li (zext16 a))", ""},
    {"fold-sext32", RG_W64, "(sext32 (li a))", "(li (sext32 a))", ""},
    {"fold-zext32", RG_W64, "(zext32 (li a))", "(li (zext32 a))", ""},
    {"fold-addw", RG_W64, "(addw (li a) (li b))", "(li (sext32 (+ a b)))",
     ""},
    {"fold-subw", RG_W64, "(subw (li a) (li b))", "(li (sext32 (- a b)))",
     ""},
    {"fold-mulw", RG_W64, "(mulw (li a) (li b))", "(li (sext32 (* a b)))",
     ""},
    {"fold-addiw", RG_W64, "(addiw (li a) c)", "(li (sext32 (+ a c)))", ""},
    {"fold-slliw", RG_W64, "(slliw (li a) c)", "(li (sext32 (<< a c)))", ""},

    {"imm-add", RG_ANY, "(add x (li c))", "(addi x c)", "(fits12 c)"},
    {"imm-sub", RG_ANY, "(sub x (li c))", "(addi x (neg c))",
     "(fits12 (neg c))"},
    {"imm-and", RG_ANY, "(and x (li c))", "(andi x c)", "(fits12 c)"},
    {"imm-or", RG_ANY, "(or x (li c))", "(ori x c)", "(fits12 c)"},
    {"imm-xor", RG_ANY, "(xor x (li c))", "(xori x c)", "(fits12 c)"},
    {"imm-slt", RG_ANY, "(slt x (li c))", "(slti x c)", "(fits12 c)"},
    {"imm-sltu", RG_ANY, "(sltu x (li c))", "(sltiu x c)", "(fits12 c)"},
    {"imm-sll", RG_ANY, "(sll x (li c))", "(slli x (& c (- xlen 1)))", ""},
    {"imm-srl", RG_ANY, "(srl x (li c))", "(srli x (& c (- xlen 1)))", ""},
    {"imm-sra", RG_ANY, "(sra x (li c))", "(srai x (& c (- xlen 1)))", ""},
    {"imm-addw", RG_W64, "(addw x (li c))", "(addiw x c)", "(fits12 c)"},
    {"imm-subw", RG_W64, "(subw x (li c))", "(addiw x (neg c))",
     "(fits12 (neg c))"},
    {"imm-sllw", RG_W64, "(sllw x (li c))", "(slliw x (& c 31))", ""},
    {"imm-srlw", RG_W64, "(srlw x (li c))", "(srliw x (& c 31))", ""},
    {"imm-sraw", RG_W64, "(sraw x (li c))", "(sraiw x (& c 31))", ""},

    {"id-addi-0", RG_ANY, "(addi x 0)", "x", ""},
    {"id-andi-ones", RG_ANY, "(andi x -1)", "x", ""},
    {"id-andi-0", RG_ANY, "(andi x 0)", "(li 0)", ""},
    {"id-ori-0", RG_ANY, "(ori x 0)", "x", ""},
    {"id-ori-ones", RG_ANY, "(ori x -1)", "(li -1)", ""},
    {"id-xori-0", RG_ANY, "(xori x 0)", "x", ""},
    {"id-slli-0", RG_ANY, "(slli x 0)", "x", ""},
    {"id-srli-0", RG_ANY, "(srli x 0)", "x", ""},
    {"id-srai-0", RG_ANY, "(srai x 0)", "x", ""},
    {"id-sub-self", RG_ANY, "(sub x x)", "(li 0)", ""},
    {"id-xor-self", RG_ANY, "(xor x x)", "(li 0)", ""},
    {"id-and-self", RG_ANY, "(and x x)", "x", ""},
    {"id-or-self", RG_ANY, "(or x x)", "x", ""},
    {"id-mul-0", RG_ANY, "(mul x (li 0))", "(li 0)", ""},
    {"id-mul-1", RG_ANY, "(mul x (li 1))", "x", ""},
    {"id-slt-self", RG_ANY, "(slt x x)", "(li 0)", ""},
    {"id-sltu-self", RG_ANY, "(sltu x x)", "(li 0)", ""},
    {"id-sltiu-0", RG_ANY, "(sltiu x 0)", "(li 0)", ""},
    {"id-divu-1", RG_ANY, "(divu x (li 1))", "x", ""},
    {"id-div-1", RG_ANY, "(div x (li 1))", "x", ""},
    {"id-remu-1", RG_ANY, "(remu x (li 1))", "(li 0)", ""},
    {"id-rem-1", RG_ANY, "(rem x (li 1))", "(li 0)", ""},
    {"id-add-self", RG_ANY, "(add x x)", "(slli x 1)", ""},
    {"id-neg-neg", RG_ANY, "(sub (li 0) (sub (li 0) x))", "x", ""},
    {"id-xor-xor", RG_ANY, "(xor (xor x y) y)", "x", ""},
    {"id-add-sub", RG_ANY, "(add (sub x y) y)", "x", ""},
    {"id-sub-add", RG_ANY, "(sub (add x y) y)", "x", ""},
    {"id-sub-sum", RG_ANY, "(sub x (add x y))", "(sub (li 0) y)", ""},
    {"id-sub-sub", RG_ANY, "(sub x (sub x y))", "y", ""},
    {"id-and-or", RG_ANY, "(and x (or x y))", "x", ""},
    {"id-or-and", RG_ANY, "(or x (and x y))", "x", ""},

    {"join-xori", RG_ANY, "(xori (xori x c1) c2)", "(xori x (^ c1 c2))", ""},
    {"join-andi", RG_ANY, "(andi (andi x c1) c2)", "(andi x (& c1 c2))", ""},
    {"join-ori", RG_ANY, "(ori (ori x c1) c2)", "(ori x (| c1 c2))", ""},
    {"join-addi", RG_ANY, "(addi (addi x c1) c2)", "(addi x (+ c1 c2))",
     "(fits12 (+ c1 c2))"},
    {"join-slli", RG_ANY, "(slli (slli x c1) c2)", "(slli x (+ c1 c2))",
     "(<u (+ c1 c2) xlen)"},
    {"join-srli", RG_ANY, "(srli (srli x c1) c2)", "(srli x (+ c1 c2))",
     "(<u (+ c1 c2) xlen)"},
    {"join-srai", RG_ANY, "(srai (srai x c1) c2)", "(srai x (+ c1 c2))",
     "(<u (+ c1 c2) xlen)"},
    {"join-srai-srli", RG_ANY, "(srai (srli x c1) c2)", "(srli x (+ c1 c2))",
     "(and (<u 0 c1) (<u (+ c1 c2) xlen))"},
    {"join-srli-srliw", RG_W64, "(srli (srliw x c1) c2)",
     "(srliw x (+ c1 c2))", "(and (<u 0 c1) (<u (+ c1 c2) 32))"},
    {"join-srai-srliw", RG_W64, "(srai (srliw x c1) c2)",
     "(srliw x (+ c1 c2))", "(and (<u 0 c1) (<u (+ c1 c2) 32))"},
    {"lift-add-addi", RG_ANY, "(add (addi x c) y)", "(addi (add x y) c)", ""},
    {"lift-sub-addi", RG_ANY, "(sub (addi x c) y)", "(addi (sub x y) c)", ""},
    {"lift-sub-addi-right", RG_ANY, "(sub x (addi y c))",
     "(addi (sub x y) (neg c))", "(fits12 (neg c))"},
    {"lift-slli-addi", RG_ANY, "(slli (addi x c1) c2)",
     "(addi (slli x c2) (<< c1 c2))", "(fits12 (<< c1 c2))"},
    {"factor-slli", RG_ANY, "(add (slli x c) (slli y c))",
     "(slli (add x y) c)", ""},
    {"address-sym-addi", RG_ANY, "(addi (sym s k) c)", "(sym s (+ k c))", ""},
    {"address-frame-addi", RG_ANY, "(addi (frame o k) c)",
     "(frame o (+ k c))", ""},
    {"address-sym-add", RG_ANY, "(add (sym s k) (li c))", "(sym s (+ k c))",
     ""},
    {"address-frame-add", RG_ANY, "(add (frame o k) (li c))",
     "(frame o (+ k c))", ""},
    {"join-addiw", RG_W64, "(addiw (addiw x c1) c2)", "(addiw x (+ c1 c2))",
     "(fits12 (+ c1 c2))"},
    {"join-addiw-addi", RG_W64, "(addiw (addi x c1) c2)",
     "(addiw x (+ c1 c2))", "(fits12 (+ c1 c2))"},
    {"lift-addw-addi", RG_W64, "(addw (addi x c) y)", "(addiw (addw x y) c)",
     ""},
    {"lift-addw-addiw", RG_W64, "(addw (addiw x c) y)",
     "(addiw (addw x y) c)", ""},

    {"mul-power", RG_ANY, "(mul x (li c))", "(slli x (log2 c))", "(pow2 c)"},
    {"mul-power-plus", RG_ANY, "(mul x (li c))",
     "(add (slli x (log2 (- c 1))) x)", "(pow2 (- c 1))"},
    {"mul-power-minus", RG_ANY, "(mul x (li c))",
     "(sub (slli x (log2 (+ c 1))) x)", "(pow2 (+ c 1))"},
    {"mul-negate", RG_ANY, "(mul x (li -1))", "(sub (li 0) x)", ""},
    {"divu-power", RG_ANY, "(divu x (li c))", "(srli x (log2 c))",
     "(pow2 c)"},
    {"remu-power", RG_ANY, "(remu x (li c))", "(and x (li (- c 1)))",
     "(pow2 c)"},
    {"mulw-power", RG_W64, "(mulw x (li c))", "(slliw x (log2 c))",
     "(and (pow2 c) (<=u c 2147483648))"},
    {"divuw-power", RG_W64, "(divuw x (li c))", "(srliw x (log2 c))",
     "(and (pow2 c) (<=u c 2147483648))"},
    {"remuw-power", RG_W64, "(remuw x (li c))", "(and x (li (- c 1)))",
     "(and (pow2 c) (<=u c 2147483648))"},

    {"zext8-is-andi", RG_ANY, "(zext8 x)", "(andi x 255)", ""},
    {"andi-is-zext8", RG_ANY, "(andi x 255)", "(zext8 x)", ""},
    {"sext32-is-addiw", RG_W64, "(sext32 x)", "(addiw x 0)", ""},
    {"addiw-is-sext32", RG_W64, "(addiw x 0)", "(sext32 x)", ""},
    RG_EXT_INNER("sext8", "sext8", RG_ANY),
    RG_EXT_INNER("sext8", "zext8", RG_ANY),
    RG_EXT_INNER("zext8", "sext8", RG_ANY),
    RG_EXT_INNER("zext8", "zext8", RG_ANY),
    RG_EXT_INNER("sext8", "sext16", RG_ANY),
    RG_EXT_INNER("sext8", "zext16", RG_ANY),
    RG_EXT_INNER("zext8", "sext16", RG_ANY),
    RG_EXT_INNER("zext8", "zext16", RG_ANY),
    RG_EXT_INNER("sext16", "sext16", RG_ANY),
    RG_EXT_INNER("sext16", "zext16", RG_ANY),
    RG_EXT_INNER("zext16", "sext16", RG_ANY),
    RG_EXT_INNER("zext16", "zext16", RG_ANY),
    RG_EXT_INNER("sext8", "sext32", RG_W64),
    RG_EXT_INNER("sext8", "zext32", RG_W64),
    RG_EXT_INNER("zext8", "sext32", RG_W64),
    RG_EXT_INNER("zext8", "zext32", RG_W64),
    RG_EXT_INNER("sext16", "sext32", RG_W64),
    RG_EXT_INNER("sext16", "zext32", RG_W64),
    RG_EXT_INNER("zext16", "sext32", RG_W64),
    RG_EXT_INNER("zext16", "zext32", RG_W64),
    RG_EXT_INNER("sext32", "sext32", RG_W64),
    RG_EXT_INNER("sext32", "zext32", RG_W64),
    RG_EXT_INNER("zext32", "sext32", RG_W64),
    RG_EXT_INNER("zext32", "zext32", RG_W64),
    RG_EXT_KEEP("sext16", "sext8", RG_ANY),
    RG_EXT_KEEP("sext16", "zext8", RG_ANY),
    RG_EXT_KEEP("zext16", "zext8", RG_ANY),
    RG_EXT_KEEP("sext32", "sext8", RG_W64),
    RG_EXT_KEEP("sext32", "zext8", RG_W64),
    RG_EXT_KEEP("zext32", "zext8", RG_W64),
    RG_EXT_KEEP("sext32", "sext16", RG_W64),
    RG_EXT_KEEP("sext32", "zext16", RG_W64),
    RG_EXT_KEEP("zext32", "zext16", RG_W64),
    {"known-zext8", RG_ANY, "(zext8 x)", "x", "(hizeros x (- xlen 8))"},
    {"known-zext16", RG_ANY, "(zext16 x)", "x", "(hizeros x (- xlen 16))"},
    {"known-zext32", RG_W64, "(zext32 x)", "x", "(hizeros x 32)"},
    {"known-sext8", RG_ANY, "(sext8 x)", "x", "(hisigns x (- xlen 7))"},
    {"known-sext16", RG_ANY, "(sext16 x)", "x", "(hisigns x (- xlen 15))"},
    {"known-sext32", RG_W64, "(sext32 x)", "x", "(hisigns x 33)"},
    {"known-andi", RG_ANY, "(andi x c)", "x",
     "(and (pow2 (+ c 1)) (hizeros x (- xlen (log2 (+ c 1)))))"},
    {"known-shift-zero", RG_ANY, "(srli (slli x c) c)", "x", "(hizeros x c)"},
    {"known-shift-sign", RG_ANY, "(srai (slli x c) c)", "x",
     "(hisigns x (+ c 1))"},
    {"clear-low", RG_ANY, "(slli (srli x c) c)", "(andi x (<< -1 c))",
     "(fits12 (<< -1 c))"},

    RG_BOOL("sltu", "x y"),
    RG_BOOL("slt", "x y"),
    RG_BOOL("sltiu", "x c"),
    RG_BOOL("slti", "x c"),
    {"not-not", RG_ANY, "(sltiu (sltiu x 1) 1)", "(sltu (li 0) x)", ""},
    {"not-nonzero", RG_ANY, "(sltiu (sltu (li 0) x) 1)", "(sltiu x 1)", ""},
    {"equal-by-xor", RG_ANY, "(sltiu (sub x y) 1)", "(sltiu (xor x y) 1)",
     ""},
    {"differ-by-xor", RG_ANY, "(sltu (li 0) (sub x y))",
     "(sltu (li 0) (xor x y))", ""},
    {"range-by-offset", RG_ANY, "(and (xori (sltiu x a) 1) (sltiu x b))",
     "(sltiu (addi x (neg a)) (- b a))",
     "(and (<s 0 a) (and (<=s a b) (fits12 (- b a))))"},
    {"range-by-offset-swapped", RG_ANY,
     "(and (sltiu x b) (xori (sltiu x a) 1))",
     "(sltiu (addi x (neg a)) (- b a))",
     "(and (<s 0 a) (and (<=s a b) (fits12 (- b a))))"},

    {"word-add", RG_W64, "(sext32 (add x y))", "(addw x y)", ""},
    {"word-sub", RG_W64, "(sext32 (sub x y))", "(subw x y)", ""},
    {"word-mul", RG_W64, "(sext32 (mul x y))", "(mulw x y)", ""},
    {"word-addi", RG_W64, "(sext32 (addi x c))", "(addiw x c)", ""},
    {"word-slli", RG_W64, "(sext32 (slli x c))", "(slliw x c)", "(<u c 32)"},
    RG_WORD_KEEP("addw", "x y"),
    RG_WORD_KEEP("subw", "x y"),
    RG_WORD_KEEP("mulw", "x y"),
    RG_WORD_KEEP("sllw", "x y"),
    RG_WORD_KEEP("srlw", "x y"),
    RG_WORD_KEEP("sraw", "x y"),
    RG_WORD_KEEP("divw", "x y"),
    RG_WORD_KEEP("divuw", "x y"),
    RG_WORD_KEEP("remw", "x y"),
    RG_WORD_KEEP("remuw", "x y"),
    RG_WORD_KEEP("addiw", "x c"),
    RG_WORD_KEEP("slliw", "x c"),
    RG_WORD_KEEP("srliw", "x c"),
    RG_WORD_KEEP("sraiw", "x c"),
    {"word-low-addw-sext", RG_W64, "(addw (sext32 x) y)", "(addw x y)", ""},
    {"word-low-addw-zext", RG_W64, "(addw (zext32 x) y)", "(addw x y)", ""},
    {"word-low-subw-sext", RG_W64, "(subw (sext32 x) y)", "(subw x y)", ""},
    {"word-low-subw-zext", RG_W64, "(subw (zext32 x) y)", "(subw x y)", ""},
    {"word-low-subw-right-sext", RG_W64, "(subw x (sext32 y))", "(subw x y)",
     ""},
    {"word-low-subw-right-zext", RG_W64, "(subw x (zext32 y))", "(subw x y)",
     ""},
    {"word-low-mulw-sext", RG_W64, "(mulw (sext32 x) y)", "(mulw x y)", ""},
    {"word-low-mulw-zext", RG_W64, "(mulw (zext32 x) y)", "(mulw x y)", ""},
    {"word-low-addiw-sext", RG_W64, "(addiw (sext32 x) c)", "(addiw x c)",
     ""},
    {"word-low-addiw-zext", RG_W64, "(addiw (zext32 x) c)", "(addiw x c)",
     ""},
    {"word-low-slliw-sext", RG_W64, "(slliw (sext32 x) c)", "(slliw x c)",
     ""},
    {"word-low-slliw-zext", RG_W64, "(slliw (zext32 x) c)", "(slliw x c)",
     ""},
    RG_FIELD("srli", RG_ANY),
    RG_FIELD("srai", RG_ANY),
    RG_FIELD("srliw", RG_W64),
    RG_FIELD("sraiw", RG_W64),
    RG_SHADD("1"),
    RG_SHADD("2"),
    RG_SHADD("3"),
    RG_SHADD_MORE("1"),
    RG_SHADD_MORE("2"),
    RG_SHADD_MORE("3"),
    {"zba-add-uw", RG_W64 | RG_PEEP, "(add (zext32 x) y)", "(add.uw x y)", ""},
    {"zba-slli-uw", RG_W64 | RG_PEEP, "(slli (zext32 x) c)", "(slli.uw x c)",
     ""},
    RG_MUL_SHADD("3", "1"),
    RG_MUL_SHADD("5", "2"),
    RG_MUL_SHADD("9", "3"),
    RG_NOT_OF("and", "andn"),
    RG_NOT_OF("or", "orn"),
    RG_NOT_OF("xor", "xnor"),
    {"zbb-xnor-not", RG_ANY | RG_PEEP, "(xori (xor x y) -1)", "(xnor x y)",
     ""},
    {"zbb-rori", RG_ANY | RG_PEEP, "(or (slli x c1) (srli x c2))",
     "(rori x c2)", "(and (= (+ c1 c2) xlen) (<u 0 c1))"},
    {"zbb-roriw", RG_W64 | RG_PEEP, "(or (slliw x c1) (srliw x c2))",
     "(roriw x c2)", "(and (= (+ c1 c2) 32) (<u 0 c1))"},
    {"zbb-roriw-srliw", RG_W64 | RG_PEEP,
     "(sext32 (or (slli x c1) (srliw x c2)))", "(roriw x c2)",
     "(and (= (+ c1 c2) 32) (<u 0 c1))"},
    {"zbb-roriw-zext", RG_W64 | RG_PEEP,
     "(sext32 (or (slli (zext32 x) c1) (srli (zext32 x) c2)))",
     "(roriw x c2)", "(and (= (+ c1 c2) 32) (<u 0 c1))"},
    {"zbb-rev8-halves", RG_W32 | RG_PEEP,
     "(rori (or (and (srli x 8) (li 16711935)) "
     "(slli (and x (li 16711935)) 8)) 16)",
     "(rev8 x)", ""},
    {"zbb-rev8-bytes", RG_W32 | RG_PEEP,
     "(or (or (srli x 24) (and (srli x 8) (li 65280))) "
     "(or (and (slli x 8) (li 16711680)) (slli x 24)))",
     "(rev8 x)", ""},
    RG_POPCOUNT("32", RG_W32, "sub", "add", "add", "srli", "srli",
                "(cpop x)"),
    RG_POPCOUNT64("0", "sub", "add", "add", "srli"),
    RG_POPCOUNT64("1", "subw", "add", "add", "srli"),
    RG_POPCOUNT64("2", "sub", "addw", "add", "srli"),
    RG_POPCOUNT64("3", "subw", "addw", "add", "srli"),
    RG_POPCOUNT64("4", "sub", "add", "addw", "srliw"),
    RG_POPCOUNT64("5", "subw", "add", "addw", "srliw"),
    RG_POPCOUNT64("6", "sub", "addw", "addw", "srliw"),
    RG_POPCOUNT64("7", "subw", "addw", "addw", "srliw"),
    {"zbs-bset", RG_ANY | RG_PEEP, "(or x (sll (li 1) n))", "(bset x n)", ""},
    {"zbs-binv", RG_ANY | RG_PEEP, "(xor x (sll (li 1) n))", "(binv x n)",
     ""},
    {"zbs-bclr", RG_ANY | RG_PEEP, "(and x (xori (sll (li 1) n) -1))",
     "(bclr x n)", ""},
    {"zbs-bseti", RG_ANY | RG_PEEP, "(or x (li c))", "(bseti x (log2 c))",
     "(pow2 c)"},
    {"zbs-binvi", RG_ANY | RG_PEEP, "(xor x (li c))", "(binvi x (log2 c))",
     "(pow2 c)"},
    {"zbs-bclri", RG_ANY | RG_PEEP, "(and x (li (not c)))",
     "(bclri x (log2 c))", "(pow2 c)"},
    {"zbs-bext-srl", RG_ANY | RG_PEEP, "(andi (srl x n) 1)", "(bext x n)", ""},
    {"zbs-bext-sra", RG_ANY | RG_PEEP, "(andi (sra x n) 1)", "(bext x n)", ""},
    {"zbs-bexti-srli", RG_ANY | RG_PEEP, "(andi (srli x c) 1)", "(bexti x c)",
     ""},
    {"zbs-bexti-srai", RG_ANY | RG_PEEP, "(andi (srai x c) 1)", "(bexti x c)",
     ""},
    {"zbs-bexti-srliw", RG_W64 | RG_PEEP, "(andi (srliw x c) 1)",
     "(bexti x c)", ""},
    {"zbs-bexti-sraiw", RG_W64 | RG_PEEP, "(andi (sraiw x c) 1)",
     "(bexti x c)", ""},
    {"zbs-test-bit", RG_ANY | RG_PEEP, "(sltu (li 0) (and x (li c)))",
     "(sltu (li 0) (bexti x (log2 c)))", "(pow2 c)"},
    {"zbkb-pack-half", RG_W32 | RG_PEEP, "(or (zext16 a) (slli b 16))",
     "(pack a b)", ""},
    {"zbkb-pack-word", RG_W64 | RG_PEEP, "(or (zext32 a) (slli b 32))",
     "(pack a b)", ""},
    RG_PACKH("(andi a 255)", "(andi b 255)", "slli", RG_ANY),
    RG_PACKH("(andi a 255)", "(zext8 b)", "slli", RG_ANY),
    RG_PACKH("(zext8 a)", "(andi b 255)", "slli", RG_ANY),
    RG_PACKH("(zext8 a)", "(zext8 b)", "slli", RG_ANY),
    RG_PACKH("(andi a 255)", "(andi b 255)", "slliw", RG_W64),
    RG_PACKH("(andi a 255)", "(zext8 b)", "slliw", RG_W64),
    RG_PACKH("(zext8 a)", "(andi b 255)", "slliw", RG_W64),
    RG_PACKH("(zext8 a)", "(zext8 b)", "slliw", RG_W64),
    {"zbkb-packw", RG_W64 | RG_PEEP, "(sext32 (or (zext16 a) (slli b 16)))",
     "(packw a b)", ""},
    {"zbkb-packw-slliw", RG_W64 | RG_PEEP,
     "(sext32 (or (zext16 a) (slliw b 16)))", "(packw a b)", ""},
    {"zbkb-zext16-pack", RG_W32 | RG_PEEP, "(zext16 x)", "(pack x (li 0))",
     ""},
    {"zbkb-zext32-pack", RG_W64 | RG_PEEP, "(zext32 x)", "(pack x (li 0))",
     ""},
    {"zbkb-zext16-packw", RG_W64 | RG_PEEP, "(zext16 x)", "(packw x (li 0))",
     ""},
    {"mined-andi-addi-low", RG_ANY, "(andi (addi x c1) c2)", "(andi x c2)",
     "(and (pow2 (+ c2 1)) (= (& c1 c2) 0))"},
    RG_BOOL_AND("sltu", "a b"),
    RG_BOOL_AND("slt", "a b"),
    RG_BOOL_AND("sltiu", "a c"),
    RG_BOOL_AND("slti", "a c"),
};

#define RG_RULE_COUNT ((int)(sizeof(g_rg_rules) / sizeof(g_rg_rules[0])))

typedef enum {
  RT_VAR = 0,
  RT_OP,
  RT_LI,
  RT_EXT,
  RT_SYM,
  RT_FRAME,
  RT_NUM,
  RT_CVAR,
  RT_XLEN,
  RT_EXPR,
  RT_COND,
  RT_TRUE
} RgTag;

typedef enum {
  RX_ADD = 0,
  RX_SUB,
  RX_MUL,
  RX_AND,
  RX_OR,
  RX_XOR,
  RX_SHL,
  RX_SHRU,
  RX_SHRS,
  RX_DIVU,
  RX_REMU,
  RX_DIVS,
  RX_REMS,
  RX_LTS,
  RX_LTU,
  RX_NEG,
  RX_NOT,
  RX_LOG2,
  RX_SEXT8,
  RX_ZEXT8,
  RX_SEXT16,
  RX_ZEXT16,
  RX_SEXT32,
  RX_ZEXT32,
  RC_FITS12,
  RC_POW2,
  RC_EQ,
  RC_NE,
  RC_LTU,
  RC_LEU,
  RC_LTS,
  RC_LES,
  RC_AND,
  RC_HIZEROS,
  RC_HISIGNS
} RgOperator;

typedef struct {
  const char *name;
  unsigned char code;
  unsigned char arity;
} RgWord;

static const RgWord g_rg_expr_words[] = {
    {"+", RX_ADD, 2},       {"-", RX_SUB, 2},       {"*", RX_MUL, 2},
    {"&", RX_AND, 2},       {"|", RX_OR, 2},        {"^", RX_XOR, 2},
    {"<<", RX_SHL, 2},      {">>u", RX_SHRU, 2},    {">>s", RX_SHRS, 2},
    {"/u", RX_DIVU, 2},     {"%u", RX_REMU, 2},     {"/s", RX_DIVS, 2},
    {"%s", RX_REMS, 2},     {"lts", RX_LTS, 2},     {"ltu", RX_LTU, 2},
    {"neg", RX_NEG, 1},     {"not", RX_NOT, 1},     {"log2", RX_LOG2, 1},
    {"sext8", RX_SEXT8, 1}, {"zext8", RX_ZEXT8, 1}, {"sext16", RX_SEXT16, 1},
    {"zext16", RX_ZEXT16, 1}, {"sext32", RX_SEXT32, 1},
    {"zext32", RX_ZEXT32, 1}, {NULL, 0, 0}};

static const RgWord g_rg_cond_words[] = {
    {"fits12", RC_FITS12, 1}, {"pow2", RC_POW2, 1}, {"=", RC_EQ, 2},
    {"!=", RC_NE, 2},         {"<u", RC_LTU, 2},    {"<=u", RC_LEU, 2},
    {"<s", RC_LTS, 2},        {"<=s", RC_LES, 2},   {NULL, 0, 0}};

static const RgWord g_rg_ext_words[] = {
    {"sext8", 1, 0},  {"zext8", 1, 1},  {"sext16", 2, 0},
    {"zext16", 2, 1}, {"sext32", 4, 0}, {"zext32", 4, 1},
    {NULL, 0, 0}};

typedef struct {
  unsigned char tag;
  unsigned char op;
  unsigned char width;
  unsigned char flag;
  short a;
  short b;
  short var;
  int64_t num;
} RgTerm;

typedef struct {
  short lhs;
  short rhs;
  short when;
  short next;
} RgCompiled;

typedef struct {
  RgTerm terms[RG_TERMS];
  RgCompiled rule[RG_RULE_COUNT];
  short first[RISCV_OP_COUNT + 1];
  int count;
  int compiled;
  int ready;
} RgTable;

typedef struct {
  RgTable *t;
  const char *at;
  char names[RG_VARS][RG_NAME];
  int nnames;
  int failed;
} RgParser;

typedef struct {
  int cls[RG_VARS];
  int64_t con[RG_VARS];
  const char *sym[RG_VARS];
  int obj[RG_VARS];
  unsigned char set[RG_VARS];
} RgBind;

static MTLC_THREAD_LOCAL RgTable *g_rg_table = NULL;
static MTLC_THREAD_LOCAL int g_rg_dumped = 0;

static const RgWord *rg_word(const RgWord *words, const char *name) {
  for (; words->name; words++) {
    if (strcmp(words->name, name) == 0) {
      return words;
    }
  }
  return NULL;
}

static int rg_token(RgParser *p, char *out) {
  size_t n = 0;
  while (*p->at == ' ') {
    p->at++;
  }
  if (*p->at == '\0') {
    out[0] = '\0';
    return 0;
  }
  if (*p->at == '(' || *p->at == ')') {
    out[0] = *p->at++;
    out[1] = '\0';
    return 1;
  }
  while (*p->at && *p->at != ' ' && *p->at != '(' && *p->at != ')') {
    if (n + 1 < 16) {
      out[n++] = *p->at;
    }
    p->at++;
  }
  out[n] = '\0';
  return 1;
}

static int rg_term(RgParser *p, RgTag tag) {
  RgTerm *t;
  if (p->t->count >= RG_TERMS) {
    p->failed = 1;
    return 0;
  }
  t = &p->t->terms[p->t->count];
  memset(t, 0, sizeof(*t));
  t->tag = (unsigned char)tag;
  t->a = -1;
  t->b = -1;
  t->var = -1;
  return p->t->count++;
}

static int rg_name(RgParser *p, const char *name) {
  int k;
  for (k = 0; k < p->nnames; k++) {
    if (strcmp(p->names[k], name) == 0) {
      return k;
    }
  }
  if (p->nnames == RG_VARS || strlen(name) >= RG_NAME || !name[0]) {
    p->failed = 1;
    return 0;
  }
  strcpy(p->names[p->nnames], name);
  return p->nnames++;
}

static void rg_close(RgParser *p) {
  char tok[16];
  if (!rg_token(p, tok) || tok[0] != ')') {
    p->failed = 1;
  }
}

static int rg_is_number(const char *tok) {
  return (tok[0] >= '0' && tok[0] <= '9') ||
         (tok[0] == '-' && tok[1] >= '0' && tok[1] <= '9');
}

static int rg_parse_expr(RgParser *p) {
  char tok[16];
  const RgWord *word;
  int id;
  if (!rg_token(p, tok) || tok[0] == ')') {
    p->failed = 1;
    return 0;
  }
  if (tok[0] != '(') {
    if (rg_is_number(tok)) {
      id = rg_term(p, RT_NUM);
      p->t->terms[id].num = strtoll(tok, NULL, 10);
      return id;
    }
    if (strcmp(tok, "xlen") == 0) {
      return rg_term(p, RT_XLEN);
    }
    id = rg_term(p, RT_CVAR);
    p->t->terms[id].var = (short)rg_name(p, tok);
    return id;
  }
  rg_token(p, tok);
  word = rg_word(g_rg_expr_words, tok);
  if (!word) {
    p->failed = 1;
    return 0;
  }
  id = rg_term(p, RT_EXPR);
  p->t->terms[id].op = word->code;
  p->t->terms[id].a = (short)rg_parse_expr(p);
  if (word->arity == 2) {
    p->t->terms[id].b = (short)rg_parse_expr(p);
  }
  rg_close(p);
  return id;
}

static int rg_parse_value(RgParser *p);

static int rg_parse_form(RgParser *p, const char *head) {
  const RgWord *ext = rg_word(g_rg_ext_words, head);
  RiscvOp op = riscv_op_from_mnemonic(head);
  const RiscvOpInfo *info = riscv_op_info(op);
  int id;
  if (strcmp(head, "li") == 0) {
    id = rg_term(p, RT_LI);
    p->t->terms[id].a = (short)rg_parse_expr(p);
    return id;
  }
  if (strcmp(head, "sym") == 0 || strcmp(head, "frame") == 0) {
    char tok[16];
    id = rg_term(p, head[0] == 's' ? RT_SYM : RT_FRAME);
    rg_token(p, tok);
    p->t->terms[id].var = (short)rg_name(p, tok);
    p->t->terms[id].b = (short)rg_parse_expr(p);
    return id;
  }
  if (ext) {
    id = rg_term(p, RT_EXT);
    p->t->terms[id].width = ext->code;
    p->t->terms[id].flag = ext->arity;
    p->t->terms[id].a = (short)rg_parse_value(p);
    return id;
  }
  if (op == RISCV_OP_INVALID || !info ||
      (info->format != RISCV_FMT_R && info->format != RISCV_FMT_I &&
       info->format != RISCV_FMT_SHIFT && info->format != RISCV_FMT_UNARY)) {
    p->failed = 1;
    return 0;
  }
  id = rg_term(p, RT_OP);
  p->t->terms[id].op = (unsigned char)op;
  p->t->terms[id].flag = info->format == RISCV_FMT_R;
  p->t->terms[id].a = (short)rg_parse_value(p);
  if (info->format == RISCV_FMT_UNARY) {
    p->t->terms[id].b = -1;
    return id;
  }
  p->t->terms[id].b = (short)(info->format == RISCV_FMT_R ? rg_parse_value(p)
                                                          : rg_parse_expr(p));
  return id;
}

static int rg_parse_value(RgParser *p) {
  char tok[16];
  int id;
  if (!rg_token(p, tok) || tok[0] == ')') {
    p->failed = 1;
    return 0;
  }
  if (tok[0] != '(') {
    id = rg_term(p, RT_VAR);
    p->t->terms[id].var = (short)rg_name(p, tok);
    return id;
  }
  rg_token(p, tok);
  id = rg_parse_form(p, tok);
  rg_close(p);
  return id;
}

static int rg_parse_cond(RgParser *p) {
  char tok[16];
  const RgWord *word;
  int id;
  if (!rg_token(p, tok)) {
    return rg_term(p, RT_TRUE);
  }
  if (tok[0] != '(' || !rg_token(p, tok)) {
    p->failed = 1;
    return 0;
  }
  id = rg_term(p, RT_COND);
  word = rg_word(g_rg_cond_words, tok);
  if (word) {
    p->t->terms[id].op = word->code;
    p->t->terms[id].a = (short)rg_parse_expr(p);
    if (word->arity == 2) {
      p->t->terms[id].b = (short)rg_parse_expr(p);
    }
  } else if (strcmp(tok, "and") == 0) {
    p->t->terms[id].op = RC_AND;
    p->t->terms[id].a = (short)rg_parse_cond(p);
    p->t->terms[id].b = (short)rg_parse_cond(p);
  } else if (strcmp(tok, "hizeros") == 0 || strcmp(tok, "hisigns") == 0) {
    p->t->terms[id].op = tok[2] == 'z' ? RC_HIZEROS : RC_HISIGNS;
    rg_token(p, tok);
    p->t->terms[id].var = (short)rg_name(p, tok);
    p->t->terms[id].b = (short)rg_parse_expr(p);
  } else {
    p->failed = 1;
  }
  rg_close(p);
  return id;
}

static void rg_compile_rule(RgTable *t, int k) {
  const RgRule *rule = &g_rg_rules[k];
  RgCompiled *c = &t->rule[k];
  RgParser p;
  int mark = t->count;
  int slot;
  memset(&p, 0, sizeof(p));
  p.t = t;
  p.at = rule->lhs;
  c->lhs = (short)rg_parse_value(&p);
  p.at = rule->rhs;
  c->rhs = (short)rg_parse_value(&p);
  p.at = rule->when;
  c->when = (short)rg_parse_cond(&p);
  c->next = -1;
  if (p.failed || (t->terms[c->lhs].tag != RT_OP &&
                   t->terms[c->lhs].tag != RT_EXT)) {
    t->count = mark;
    c->lhs = -1;
    return;
  }
  slot = t->terms[c->lhs].tag == RT_OP ? t->terms[c->lhs].op : RISCV_OP_COUNT;
  c->next = t->first[slot];
  t->first[slot] = (short)k;
  t->compiled++;
}

static RgTable *rg_table(void) {
  RgTable *t = g_rg_table;
  int k;
  if (t) {
    return t->ready ? t : NULL;
  }
  t = calloc(1, sizeof(*t));
  if (!t) {
    return NULL;
  }
  g_rg_table = t;
  for (k = 0; k <= RISCV_OP_COUNT; k++) {
    t->first[k] = -1;
  }
  for (k = RG_RULE_COUNT - 1; k >= 0; k--) {
    rg_compile_rule(t, k);
  }
  t->ready = 1;
  return t;
}

int rg_rules_count(void) { return RG_RULE_COUNT; }

static uint64_t rg_bits(const RgGraph *g, int64_t v) {
  return g->xlen == 32 ? (uint64_t)(uint32_t)v : (uint64_t)v;
}

static int rg_is_power(const RgGraph *g, int64_t v) {
  uint64_t u = rg_bits(g, v);
  return u != 0 && (u & (u - 1)) == 0;
}

static int rg_log2(uint64_t u) {
  int n = 0;
  while (u > 1) {
    u >>= 1;
    n++;
  }
  return n;
}

static int rg_leading_zeros(const RgGraph *g, int64_t v) {
  uint64_t u = rg_bits(g, v);
  int n = 0;
  while (n < g->xlen && !((u >> (g->xlen - 1 - n)) & 1u)) {
    n++;
  }
  return n;
}

static int rg_eval_divide(const RgGraph *g, int op, int64_t a, int64_t b,
                          int64_t *out) {
  uint64_t ua = rg_bits(g, a);
  uint64_t ub = rg_bits(g, b);
  int64_t lowest = g->xlen == 32 ? (int64_t)INT32_MIN : INT64_MIN;
  if (ub == 0 || ((op == RX_DIVS || op == RX_REMS) && a == lowest && b == -1)) {
    return 0;
  }
  switch (op) {
  case RX_DIVU:
    *out = (int64_t)(ua / ub);
    return 1;
  case RX_REMU:
    *out = (int64_t)(ua % ub);
    return 1;
  case RX_DIVS:
    *out = a / b;
    return 1;
  default:
    *out = a % b;
    return 1;
  }
}

static int64_t rg_eval_shift(const RgGraph *g, int op, int64_t a, int64_t b) {
  uint64_t ua = rg_bits(g, a);
  uint64_t amount = rg_bits(g, b);
  if (amount >= (uint64_t)g->xlen) {
    return op == RX_SHRS && a < 0 ? -1 : 0;
  }
  if (op == RX_SHL) {
    return (int64_t)(ua << amount);
  }
  if (op == RX_SHRU || a >= 0) {
    return (int64_t)(ua >> amount);
  }
  return (int64_t)~(~(uint64_t)a >> amount);
}

static int rg_eval_binary(const RgGraph *g, int op, int64_t a, int64_t b,
                          int64_t *out) {
  uint64_t ua = (uint64_t)a;
  uint64_t ub = (uint64_t)b;
  switch (op) {
  case RX_ADD:
    *out = (int64_t)(ua + ub);
    return 1;
  case RX_SUB:
    *out = (int64_t)(ua - ub);
    return 1;
  case RX_MUL:
    *out = (int64_t)(ua * ub);
    return 1;
  case RX_AND:
    *out = a & b;
    return 1;
  case RX_OR:
    *out = a | b;
    return 1;
  case RX_XOR:
    *out = a ^ b;
    return 1;
  case RX_SHL:
  case RX_SHRU:
  case RX_SHRS:
    *out = rg_eval_shift(g, op, a, b);
    return 1;
  case RX_LTS:
    *out = a < b;
    return 1;
  case RX_LTU:
    *out = rg_bits(g, a) < rg_bits(g, b);
    return 1;
  default:
    return rg_eval_divide(g, op, a, b, out);
  }
}

static int rg_eval_unary(const RgGraph *g, int op, int64_t a, int64_t *out) {
  switch (op) {
  case RX_NEG:
    *out = (int64_t)(0 - (uint64_t)a);
    return 1;
  case RX_NOT:
    *out = ~a;
    return 1;
  case RX_LOG2:
    *out = rg_log2(rg_bits(g, a));
    return rg_is_power(g, a);
  case RX_SEXT8:
    *out = (int64_t)(int8_t)(uint8_t)a;
    return 1;
  case RX_ZEXT8:
    *out = a & 0xff;
    return 1;
  case RX_SEXT16:
    *out = (int64_t)(int16_t)(uint16_t)a;
    return 1;
  case RX_ZEXT16:
    *out = a & 0xffff;
    return 1;
  case RX_SEXT32:
    *out = (int64_t)(int32_t)(uint32_t)a;
    return 1;
  default:
    *out = (int64_t)(uint32_t)a;
    return 1;
  }
}

static int rg_eval(const RgGraph *g, const RgTable *t, const RgBind *bind,
                   int id, int64_t *out) {
  const RgTerm *e = &t->terms[id];
  int64_t a = 0;
  int64_t b = 0;
  int ok;
  switch (e->tag) {
  case RT_NUM:
    *out = rg_wrap(g, e->num);
    return 1;
  case RT_XLEN:
    *out = g->xlen;
    return 1;
  case RT_CVAR:
    *out = bind->con[e->var];
    return bind->set[e->var];
  case RT_EXPR:
    break;
  default:
    return 0;
  }
  if (!rg_eval(g, t, bind, e->a, &a) ||
      (e->b >= 0 && !rg_eval(g, t, bind, e->b, &b))) {
    return 0;
  }
  ok = e->b >= 0 ? rg_eval_binary(g, e->op, a, b, out)
                 : rg_eval_unary(g, e->op, a, out);
  *out = rg_wrap(g, *out);
  return ok;
}

static int rg_sign_copies(const RgGraph *g, int64_t v) {
  int64_t w = rg_wrap(g, v);
  return rg_leading_zeros(g, w < 0 ? ~w : w);
}

static int rg_known(const RgGraph *g, int cls, int op, int64_t need) {
  int root = rg_find(g, cls);
  int64_t value;
  int have;
  if (root < 0) {
    return 0;
  }
  if (rg_is_constant(g, root, &value)) {
    have = op == RC_HIZEROS ? rg_leading_zeros(g, value)
                            : rg_sign_copies(g, value);
  } else {
    have = op == RC_HIZEROS ? g->zeros[root] : g->signs[root];
  }
  return need <= (op == RC_HIZEROS ? 0 : 1) || have >= need;
}

static int rg_compare(const RgGraph *g, int op, int64_t a, int64_t b) {
  switch (op) {
  case RC_FITS12:
    return a >= -2048 && a <= 2047;
  case RC_POW2:
    return rg_is_power(g, a);
  case RC_EQ:
    return a == b;
  case RC_NE:
    return a != b;
  case RC_LTU:
    return rg_bits(g, a) < rg_bits(g, b);
  case RC_LEU:
    return rg_bits(g, a) <= rg_bits(g, b);
  case RC_LTS:
    return a < b;
  default:
    return a <= b;
  }
}

static int rg_holds(const RgGraph *g, const RgTable *t, const RgBind *bind,
                    int id) {
  const RgTerm *c = &t->terms[id];
  int64_t a = 0;
  int64_t b = 0;
  if (c->tag == RT_TRUE) {
    return 1;
  }
  if (c->op == RC_AND) {
    return rg_holds(g, t, bind, c->a) && rg_holds(g, t, bind, c->b);
  }
  if (c->op == RC_HIZEROS || c->op == RC_HISIGNS) {
    return bind->set[c->var] && rg_eval(g, t, bind, c->b, &b) &&
           rg_known(g, bind->cls[c->var], c->op, b);
  }
  if (!rg_eval(g, t, bind, c->a, &a) ||
      (c->b >= 0 && !rg_eval(g, t, bind, c->b, &b))) {
    return 0;
  }
  return rg_compare(g, c->op, a, b);
}

static int rg_bind_number(const RgGraph *g, const RgTable *t, RgBind *bind,
                          int id, int64_t value) {
  const RgTerm *e = &t->terms[id];
  int64_t want;
  if (e->tag == RT_CVAR && !bind->set[e->var]) {
    bind->set[e->var] = 1;
    bind->con[e->var] = value;
    return 1;
  }
  return rg_eval(g, t, bind, id, &want) && want == rg_wrap(g, value);
}

static int rg_match_node(const RgGraph *g, const RgTable *t, RgBind *bind,
                         int id, int node);

static int rg_match_address(const RgGraph *g, const RgTable *t, RgBind *bind,
                            const RgTerm *p, int root) {
  int want = p->tag == RT_SYM ? RG_ATTR_SYM : RG_ATTR_FRAME;
  if (!(g->attr[root] & want)) {
    return 0;
  }
  if (bind->set[p->var]) {
    if (p->tag == RT_SYM ? bind->sym[p->var] != g->attr_sym[root]
                         : bind->obj[p->var] != g->attr_obj[root]) {
      return 0;
    }
  } else {
    bind->set[p->var] = 1;
    bind->sym[p->var] = g->attr_sym[root];
    bind->obj[p->var] = g->attr_obj[root];
  }
  return rg_bind_number(g, t, bind, p->b, g->value[root]);
}

static int rg_match_class(const RgGraph *g, const RgTable *t, RgBind *bind,
                          int id, int cls) {
  const RgTerm *p = &t->terms[id];
  int root = rg_find(g, cls);
  int64_t value;
  int node;
  int seen = 0;
  if (root < 0) {
    return 0;
  }
  switch (p->tag) {
  case RT_VAR:
    if (bind->set[p->var]) {
      return rg_find(g, bind->cls[p->var]) == root;
    }
    bind->set[p->var] = 1;
    bind->cls[p->var] = root;
    return 1;
  case RT_LI:
    return rg_is_constant(g, root, &value) &&
           rg_bind_number(g, t, bind, p->a, value);
  case RT_SYM:
  case RT_FRAME:
    return rg_match_address(g, t, bind, p, root);
  default:
    break;
  }
  for (node = g->head[root]; node >= 0 && seen < RG_CLASS_SCAN;
       node = g->node[node].next, seen++) {
    RgBind saved = *bind;
    if (rg_match_node(g, t, bind, id, node)) {
      return 1;
    }
    *bind = saved;
  }
  return 0;
}

static int rg_match_node(const RgGraph *g, const RgTable *t, RgBind *bind,
                         int id, int node) {
  const RgTerm *p = &t->terms[id];
  const RgNode *n = &g->node[node];
  RgBind saved;
  if (p->tag == RT_EXT) {
    return n->kind == RG_EXT && n->width == p->width &&
           ((n->flags & RM_F_UNSIGNED) != 0) == (p->flag != 0) &&
           rg_match_class(g, t, bind, p->a, n->a);
  }
  if (p->tag != RT_OP || n->kind != RG_OP || n->op != p->op) {
    return 0;
  }
  if (!p->flag) {
    return rg_match_class(g, t, bind, p->a, n->a) &&
           rg_bind_number(g, t, bind, p->b, n->imm);
  }
  saved = *bind;
  if (rg_match_class(g, t, bind, p->a, n->a) &&
      rg_match_class(g, t, bind, p->b, n->b)) {
    return 1;
  }
  *bind = saved;
  return rg_commutative((RiscvOp)n->op) &&
         rg_match_class(g, t, bind, p->a, n->b) &&
         rg_match_class(g, t, bind, p->b, n->a);
}

static int rg_immediate_ok(const RgGraph *g, RiscvOp op, int64_t imm) {
  if (riscv_op_info(op)->format != RISCV_FMT_SHIFT) {
    return imm >= -2048 && imm <= 2047;
  }
  if (op == RISCV_OP_SLLIW || op == RISCV_OP_SRLIW || op == RISCV_OP_SRAIW) {
    return imm >= 0 && imm < 32;
  }
  return imm >= 0 && imm < g->xlen;
}

static int rg_instantiate(RgGraph *g, const RgTable *t, const RgBind *bind,
                          int id) {
  const RgTerm *p = &t->terms[id];
  RgNode n;
  int64_t value = 0;
  switch (p->tag) {
  case RT_VAR:
    return bind->set[p->var] ? rg_find(g, bind->cls[p->var]) : RG_NONE;
  case RT_LI:
    return rg_eval(g, t, bind, p->a, &value) ? rg_constant(g, value) : RG_NONE;
  case RT_SYM:
  case RT_FRAME:
    if (!bind->set[p->var] || !rg_eval(g, t, bind, p->b, &value)) {
      return RG_NONE;
    }
    rg_node_clear(&n, p->tag == RT_SYM ? RG_SYM : RG_FRAME);
    n.sym = p->tag == RT_SYM ? bind->sym[p->var] : NULL;
    n.obj = p->tag == RT_SYM ? RG_NONE : bind->obj[p->var];
    n.imm = value;
    return rg_make(g, &n);
  case RT_EXT:
    rg_node_clear(&n, RG_EXT);
    n.width = p->width;
    n.flags = p->flag ? RM_F_UNSIGNED : 0;
    n.a = rg_instantiate(g, t, bind, p->a);
    return n.a >= 0 ? rg_make(g, &n) : RG_NONE;
  case RT_OP:
    break;
  default:
    return RG_NONE;
  }
  rg_node_clear(&n, RG_OP);
  n.op = p->op;
  n.a = rg_instantiate(g, t, bind, p->a);
  if (n.a < 0) {
    return RG_NONE;
  }
  if (p->flag) {
    n.b = rg_instantiate(g, t, bind, p->b);
    return n.b >= 0 ? rg_make(g, &n) : RG_NONE;
  }
  if (!rg_eval(g, t, bind, p->b, &n.imm) ||
      !rg_immediate_ok(g, (RiscvOp)p->op, n.imm)) {
    return RG_NONE;
  }
  return rg_make(g, &n);
}

static int rg_rule_skipped(const RgRule *rule) {
  const char *only = getenv("METTLE_RISCV_RULE_OFF");
  return only && strcmp(only, rule->name) == 0;
}

int rg_rules_apply(RgGraph *g, int node) {
  const RgTable *t = rg_table();
  int width = g->xlen == 32 ? RG_W32 : RG_W64;
  int slot = g->node[node].kind == RG_OP ? g->node[node].op : RISCV_OP_COUNT;
  int applied = 0;
  int k;
  if (!t) {
    return 0;
  }
  for (k = t->first[slot]; k >= 0 && !g->over && !g->failed;
       k = t->rule[k].next) {
    const RgCompiled *c = &t->rule[k];
    RgBind bind;
    int made;
    if (!(g_rg_rules[k].widths & width) ||
        (g_rg_rules[k].widths & RG_PEEP)) {
      continue;
    }
    memset(&bind, 0, sizeof(bind));
    if (!rg_match_node(g, t, &bind, c->lhs, node) ||
        !rg_holds(g, t, &bind, c->when) || rg_rule_skipped(&g_rg_rules[k])) {
      continue;
    }
    if (++g->applied > g->max_rules) {
      g->over = 1;
      break;
    }
    rm_work(g->m, RG_WORK_RULE);
    made = rg_instantiate(g, t, &bind, c->rhs);
    if (made >= 0) {
      rg_union(g, node, made);
      applied++;
    }
  }
  return applied;
}

static void rg_dump_samples(FILE *out, RgTable *t, int xlen) {
  static const int64_t points[] = {0,     1,          2,          3,
                                   7,     8,          31,         32,
                                   33,    63,         64,         255,
                                   256,   2047,       2048,       -1,
                                   -2,    -2048,      -2049,      65535,
                                   65536, 2147483647, 2147483648, -2147483648,
                                   4294967295,        4294967296,
                                   INT64_MAX,         INT64_MIN,
                                   0x123456789abcdefLL, -0x123456789abcdefLL};
  int npoints = (int)(sizeof(points) / sizeof(points[0]));
  RgGraph g;
  RgBind bind;
  const RgWord *w;
  int mark = t->count;
  int i;
  int j;
  memset(&g, 0, sizeof(g));
  g.xlen = xlen;
  for (w = g_rg_expr_words; w->name; w++) {
    for (i = 0; i < npoints; i++) {
      for (j = 0; j < (w->arity == 2 ? npoints : 1); j++) {
        RgTerm *e = &t->terms[mark];
        int64_t value = 0;
        memset(&bind, 0, sizeof(bind));
        memset(e, 0, 3 * sizeof(*e));
        e[0].tag = RT_EXPR;
        e[0].op = w->code;
        e[0].a = (short)(mark + 1);
        e[0].b = (short)(w->arity == 2 ? mark + 2 : -1);
        e[1].tag = RT_CVAR;
        e[1].var = 0;
        e[2].tag = RT_CVAR;
        e[2].var = 1;
        bind.set[0] = 1;
        bind.set[1] = 1;
        bind.con[0] = rg_wrap(&g, points[i]);
        bind.con[1] = rg_wrap(&g, points[j]);
        if (rg_eval(&g, t, &bind, mark, &value)) {
          fprintf(out, "eval\t%d\t%s\t%d\t%lld\t%lld\t%lld\n", xlen, w->name,
                  w->arity, (long long)bind.con[0], (long long)bind.con[1],
                  (long long)value);
        }
      }
    }
  }
  for (w = g_rg_cond_words; w->name; w++) {
    for (i = 0; i < npoints; i++) {
      for (j = 0; j < (w->arity == 2 ? npoints : 1); j++) {
        int64_t a = rg_wrap(&g, points[i]);
        int64_t b = rg_wrap(&g, points[j]);
        fprintf(out, "test\t%d\t%s\t%d\t%lld\t%lld\t%d\n", xlen, w->name,
                w->arity, (long long)a, (long long)b,
                rg_compare(&g, w->code, a, b));
      }
    }
  }
}

void rg_rules_dump(FILE *out) {
  RgTable *t = rg_table();
  int k;
  if (!t) {
    return;
  }
  fprintf(out, "rules\t%d\t%d\n", RG_RULE_COUNT, t->compiled);
  for (k = 0; k < RG_RULE_COUNT; k++) {
    const RgRule *rule = &g_rg_rules[k];
    fprintf(out, "rule\t%s\t%s%s\t%s\t%s\t%s\n", rule->name,
            (rule->widths & RG_W32) ? "32" : "",
            (rule->widths & RG_W64) ? ((rule->widths & RG_W32) ? ",64" : "64")
                                    : "",
            rule->lhs, rule->rhs, rule->when[0] ? rule->when : "-");
  }
  if (t->count + 3 <= RG_TERMS) {
    rg_dump_samples(out, t, 32);
    rg_dump_samples(out, t, 64);
  }
}

void rg_rules_dump_once(void) {
  const char *path = getenv("METTLE_RISCV_RULES");
  FILE *out;
  if (g_rg_dumped || !path || !path[0]) {
    return;
  }
  g_rg_dumped = 1;
  out = fopen(path, "w");
  if (out) {
    rg_rules_dump(out);
    fclose(out);
  }
}
