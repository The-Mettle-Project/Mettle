#include "codegen/asm/arm64_asm.h"
#include "codegen/binary/arm64.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define A64_MAX_OPERANDS 6
#define A64_LINE_MAX 1024

enum { A64_GP = 1, A64_SPREG, A64_FP };

enum {
  A64_MEM_OFFSET = 1,
  A64_MEM_PRE,
  A64_MEM_POST,
  A64_MEM_REGISTER,
  A64_MEM_LO12
};

typedef struct {
  int cls;
  int num;
  int is64;
  int bytes;
} A64Reg;

typedef struct {
  char name[128];
  int64_t addend;
  int page;
  int pageoff;
} A64Sym;

typedef struct {
  int kind;
  A64Reg base;
  int64_t imm;
  A64Reg index;
  int option;
  int shift_given;
  int amount;
  A64Sym sym;
} A64Mem;

typedef struct {
  char name[128];
  size_t offset;
} A64Label;

typedef struct {
  long long number;
  size_t offset;
} A64Numeric;

typedef struct {
  const Arm64AsmConfig *config;
  int pass;
  size_t pc;
  unsigned char *code;
  size_t capacity;
  Arm64AsmFixup *fixups;
  size_t fixup_count;
  size_t fixup_capacity;
  A64Label *labels;
  size_t label_count;
  size_t label_capacity;
  A64Numeric *numerics;
  size_t numeric_count;
  size_t numeric_capacity;
  int line;
  int failed;
  char *error;
  size_t error_size;
} A64;

static int a64_fail(A64 *a, const char *format, ...) {
  if (!a->failed) {
    va_list args;
    va_start(args, format);
    if (a->error && a->error_size) {
      vsnprintf(a->error, a->error_size, format, args);
    }
    va_end(args);
    a->failed = 1;
  }
  return 0;
}

static int a64_emit_bytes(A64 *a, const void *bytes, size_t count) {
  if (a->pass == 2) {
    if (a->pc + count > a->capacity) {
      size_t capacity = a->capacity ? a->capacity : 64;
      unsigned char *grown;
      while (capacity < a->pc + count) capacity *= 2;
      grown = (unsigned char *)realloc(a->code, capacity);
      if (!grown) return a64_fail(a, "out of memory assembling the block");
      memset(grown + a->capacity, 0, capacity - a->capacity);
      a->code = grown;
      a->capacity = capacity;
    }
    if (bytes) memcpy(a->code + a->pc, bytes, count);
  }
  a->pc += count;
  return 1;
}

static int a64_emit(A64 *a, uint32_t word) {
  unsigned char bytes[4];
  bytes[0] = (unsigned char)(word & 0xFFu);
  bytes[1] = (unsigned char)((word >> 8) & 0xFFu);
  bytes[2] = (unsigned char)((word >> 16) & 0xFFu);
  bytes[3] = (unsigned char)((word >> 24) & 0xFFu);
  return a64_emit_bytes(a, bytes, 4);
}

static int a64_fixup(A64 *a, Arm64AsmFixupKind kind, const A64Sym *sym,
                     int block_local, int64_t local_offset, int ldst_shift) {
  Arm64AsmFixup *fixup;
  if (a->pass != 2) return 1;
  if (a->fixup_count == a->fixup_capacity) {
    size_t capacity = a->fixup_capacity ? a->fixup_capacity * 2 : 8;
    Arm64AsmFixup *grown = (Arm64AsmFixup *)realloc(
        a->fixups, capacity * sizeof(Arm64AsmFixup));
    if (!grown) return a64_fail(a, "out of memory recording a relocation");
    a->fixups = grown;
    a->fixup_capacity = capacity;
  }
  fixup = &a->fixups[a->fixup_count];
  memset(fixup, 0, sizeof(*fixup));
  fixup->offset = a->pc;
  fixup->kind = kind;
  fixup->ldst_shift = ldst_shift;
  if (block_local) {
    fixup->symbol = NULL;
    fixup->addend = local_offset + (sym ? sym->addend : 0);
  } else {
    size_t length = strlen(sym->name);
    fixup->symbol = (char *)malloc(length + 1);
    if (!fixup->symbol) return a64_fail(a, "out of memory naming a symbol");
    memcpy(fixup->symbol, sym->name, length + 1);
    fixup->addend = sym->addend;
  }
  a->fixup_count++;
  return 1;
}

static void a64_trim(char *s) {
  size_t length = strlen(s);
  size_t start = 0;
  while (length && isspace((unsigned char)s[length - 1])) s[--length] = '\0';
  while (s[start] && isspace((unsigned char)s[start])) start++;
  if (start) memmove(s, s + start, length - start + 1);
}

static void a64_lower(const char *in, char *out, size_t size) {
  size_t i = 0;
  for (; in[i] && i + 1 < size; i++) out[i] = (char)tolower((unsigned char)in[i]);
  out[i] = '\0';
}

static int a64_is_ident_start(int c) {
  return isalpha(c) || c == '_' || c == '.' || c == '$';
}

static int a64_is_ident(int c) {
  return isalnum(c) || c == '_' || c == '.' || c == '$';
}

static int a64_parse_reg(const char *text, A64Reg *reg) {
  char s[32];
  char *end = NULL;
  long long n;
  char buffer[32];
  size_t length = strlen(text);
  if (length == 0 || length >= sizeof(buffer)) return 0;
  memcpy(buffer, text, length + 1);
  a64_trim(buffer);
  a64_lower(buffer, s, sizeof(s));
  memset(reg, 0, sizeof(*reg));
  if (strcmp(s, "sp") == 0 || strcmp(s, "wsp") == 0) {
    reg->cls = A64_SPREG;
    reg->num = 31;
    reg->is64 = s[0] == 's';
    return 1;
  }
  if (strcmp(s, "xzr") == 0 || strcmp(s, "wzr") == 0) {
    reg->cls = A64_GP;
    reg->num = 31;
    reg->is64 = s[0] == 'x';
    return 1;
  }
  if (strcmp(s, "lr") == 0 || strcmp(s, "fp") == 0 || strcmp(s, "ip0") == 0 ||
      strcmp(s, "ip1") == 0) {
    reg->cls = A64_GP;
    reg->is64 = 1;
    reg->num = s[0] == 'l' ? 30 : s[0] == 'f' ? 29 : s[2] == '0' ? 16 : 17;
    return 1;
  }
  if (!isdigit((unsigned char)s[1])) return 0;
  n = strtoll(s + 1, &end, 10);
  if (!end || *end != '\0' || n < 0) return 0;
  switch (s[0]) {
  case 'x':
  case 'w':
    if (n > 30) return 0;
    reg->cls = A64_GP;
    reg->num = (int)n;
    reg->is64 = s[0] == 'x';
    return 1;
  case 'b':
  case 'h':
  case 's':
  case 'd':
  case 'q':
  case 'v':
    if (n > 31) return 0;
    reg->cls = A64_FP;
    reg->num = (int)n;
    reg->bytes = s[0] == 'b' ? 1 : s[0] == 'h' ? 2 : s[0] == 's' ? 4
                 : s[0] == 'd' ? 8 : 16;
    return 1;
  default:
    return 0;
  }
}

typedef struct {
  const char *p;
  int ok;
} A64Expr;

static void a64_skip(A64Expr *e) {
  while (*e->p && isspace((unsigned char)*e->p)) e->p++;
}

static int64_t a64_expr_or(A64Expr *e);

static int64_t a64_expr_primary(A64Expr *e) {
  int64_t value = 0;
  a64_skip(e);
  if (*e->p == '(') {
    e->p++;
    value = a64_expr_or(e);
    a64_skip(e);
    if (*e->p != ')') {
      e->ok = 0;
      return 0;
    }
    e->p++;
    return value;
  }
  if (*e->p == '-') {
    e->p++;
    return -a64_expr_primary(e);
  }
  if (*e->p == '+') {
    e->p++;
    return a64_expr_primary(e);
  }
  if (*e->p == '~') {
    e->p++;
    return ~a64_expr_primary(e);
  }
  if (*e->p == '\'') {
    if (e->p[1] == '\\' && e->p[2] && e->p[3] == '\'') {
      char c = e->p[2];
      value = c == 'n' ? '\n' : c == 't' ? '\t' : c == '0' ? 0 : c;
      e->p += 4;
      return value;
    }
    if (e->p[1] && e->p[2] == '\'') {
      value = (unsigned char)e->p[1];
      e->p += 3;
      return value;
    }
    e->ok = 0;
    return 0;
  }
  if (!isdigit((unsigned char)*e->p)) {
    e->ok = 0;
    return 0;
  }
  {
    char *end = NULL;
    unsigned long long raw;
    if (e->p[0] == '0' && (e->p[1] == 'b' || e->p[1] == 'B')) {
      raw = strtoull(e->p + 2, &end, 2);
    } else {
      raw = strtoull(e->p, &end, 0);
    }
    if (end == e->p || a64_is_ident(*end)) {
      e->ok = 0;
      return 0;
    }
    e->p = end;
    return (int64_t)raw;
  }
}

static int64_t a64_expr_mul(A64Expr *e) {
  int64_t value = a64_expr_primary(e);
  for (;;) {
    a64_skip(e);
    if (*e->p == '*') {
      e->p++;
      value *= a64_expr_primary(e);
    } else if (*e->p == '/' && e->p[1] != '/') {
      int64_t divisor;
      e->p++;
      divisor = a64_expr_primary(e);
      if (divisor == 0) {
        e->ok = 0;
        return 0;
      }
      value /= divisor;
    } else {
      return value;
    }
  }
}

static int64_t a64_expr_add(A64Expr *e) {
  int64_t value = a64_expr_mul(e);
  for (;;) {
    a64_skip(e);
    if (*e->p == '+') {
      e->p++;
      value += a64_expr_mul(e);
    } else if (*e->p == '-') {
      e->p++;
      value -= a64_expr_mul(e);
    } else {
      return value;
    }
  }
}

static int64_t a64_expr_shift(A64Expr *e) {
  int64_t value = a64_expr_add(e);
  for (;;) {
    a64_skip(e);
    if (e->p[0] == '<' && e->p[1] == '<') {
      e->p += 2;
      value = (int64_t)((uint64_t)value << (a64_expr_add(e) & 63));
    } else if (e->p[0] == '>' && e->p[1] == '>') {
      e->p += 2;
      value = (int64_t)((uint64_t)value >> (a64_expr_add(e) & 63));
    } else {
      return value;
    }
  }
}

static int64_t a64_expr_or(A64Expr *e) {
  int64_t value = a64_expr_shift(e);
  for (;;) {
    a64_skip(e);
    if (*e->p == '&') {
      e->p++;
      value &= a64_expr_shift(e);
    } else if (*e->p == '|') {
      e->p++;
      value |= a64_expr_shift(e);
    } else if (*e->p == '^') {
      e->p++;
      value ^= a64_expr_shift(e);
    } else {
      return value;
    }
  }
}

static int a64_parse_int(const char *text, int64_t *out) {
  A64Expr e;
  const char *p = text;
  while (*p && isspace((unsigned char)*p)) p++;
  if (*p == '#') p++;
  e.p = p;
  e.ok = 1;
  *out = a64_expr_or(&e);
  a64_skip(&e);
  return e.ok && *e.p == '\0';
}

static int a64_parse_symbol(const char *text, A64Sym *sym) {
  const char *p = text;
  size_t length = 0;
  memset(sym, 0, sizeof(*sym));
  while (*p && isspace((unsigned char)*p)) p++;
  if (!a64_is_ident_start((unsigned char)*p) ||
      (p[0] == '.' && p[1] == '\0')) {
    return 0;
  }
  while (a64_is_ident((unsigned char)p[length])) length++;
  if (length >= sizeof(sym->name)) return 0;
  memcpy(sym->name, p, length);
  sym->name[length] = '\0';
  p += length;
  if (*p == '@') {
    char suffix[16];
    size_t n = 0;
    p++;
    while (isalpha((unsigned char)p[n]) && n + 1 < sizeof(suffix)) {
      suffix[n] = (char)tolower((unsigned char)p[n]);
      n++;
    }
    suffix[n] = '\0';
    if (strcmp(suffix, "page") == 0) {
      sym->page = 1;
    } else if (strcmp(suffix, "pageoff") == 0) {
      sym->pageoff = 1;
    } else {
      return 0;
    }
    p += n;
  }
  while (*p && isspace((unsigned char)*p)) p++;
  if (*p == '+' || *p == '-') {
    int64_t addend = 0;
    if (!a64_parse_int(p, &addend)) return 0;
    sym->addend = addend;
    return 1;
  }
  return *p == '\0';
}

static int a64_parse_lo12(const char *text, A64Sym *sym) {
  const char *p = text;
  while (*p && isspace((unsigned char)*p)) p++;
  if (*p == '#') p++;
  if (strncmp(p, ":lo12:", 6) == 0) {
    return a64_parse_symbol(p + 6, sym);
  }
  return a64_parse_symbol(p, sym) && sym->pageoff;
}

static int a64_find_label(const A64 *a, const char *name, size_t *offset) {
  size_t i;
  for (i = 0; i < a->label_count; i++) {
    if (strcmp(a->labels[i].name, name) == 0) {
      *offset = a->labels[i].offset;
      return 1;
    }
  }
  return 0;
}

static int a64_define_label(A64 *a, const char *name) {
  size_t existing = 0;
  if (a->pass == 2) return 1;
  if (isdigit((unsigned char)name[0])) {
    A64Numeric *slot;
    if (a->numeric_count == a->numeric_capacity) {
      size_t capacity = a->numeric_capacity ? a->numeric_capacity * 2 : 8;
      A64Numeric *grown =
          (A64Numeric *)realloc(a->numerics, capacity * sizeof(A64Numeric));
      if (!grown) return a64_fail(a, "out of memory recording a label");
      a->numerics = grown;
      a->numeric_capacity = capacity;
    }
    slot = &a->numerics[a->numeric_count++];
    slot->number = strtoll(name, NULL, 10);
    slot->offset = a->pc;
    return 1;
  }
  if (a64_find_label(a, name, &existing)) {
    return a64_fail(a, "label `%s` is defined twice in this block", name);
  }
  if (strlen(name) >= sizeof(a->labels[0].name)) {
    return a64_fail(a, "label `%s` is too long", name);
  }
  if (a->label_count == a->label_capacity) {
    size_t capacity = a->label_capacity ? a->label_capacity * 2 : 8;
    A64Label *grown = (A64Label *)realloc(a->labels, capacity * sizeof(A64Label));
    if (!grown) return a64_fail(a, "out of memory recording a label");
    a->labels = grown;
    a->label_capacity = capacity;
  }
  strcpy(a->labels[a->label_count].name, name);
  a->labels[a->label_count].offset = a->pc;
  a->label_count++;
  return 1;
}

static int a64_numeric_target(A64 *a, const char *text, size_t *offset) {
  char *end = NULL;
  long long number = strtoll(text, &end, 10);
  size_t i;
  int forward;
  if (!end || (end[0] != 'f' && end[0] != 'b') || end[1] != '\0') return 0;
  forward = end[0] == 'f';
  if (forward) {
    for (i = 0; i < a->numeric_count; i++) {
      if (a->numerics[i].number == number && a->numerics[i].offset > a->pc) {
        *offset = a->numerics[i].offset;
        return 1;
      }
    }
  } else {
    for (i = a->numeric_count; i > 0; i--) {
      if (a->numerics[i - 1].number == number &&
          a->numerics[i - 1].offset <= a->pc) {
        *offset = a->numerics[i - 1].offset;
        return 1;
      }
    }
  }
  if (a->pass == 1) {
    *offset = a->pc;
    return 1;
  }
  return a64_fail(a, "local label %lld%s has no %s definition", number,
                  forward ? "f" : "b", forward ? "following" : "earlier");
}

enum { A64_TARGET_LOCAL = 1, A64_TARGET_SYMBOL = 2 };

static int a64_target(A64 *a, const char *text, size_t *offset, A64Sym *sym) {
  char buffer[160];
  size_t length = strlen(text);
  if (length >= sizeof(buffer)) return a64_fail(a, "operand `%s` is too long", text);
  memcpy(buffer, text, length + 1);
  a64_trim(buffer);
  if (isdigit((unsigned char)buffer[0])) {
    if (!a64_numeric_target(a, buffer, offset)) {
      if (!a->failed) a64_fail(a, "`%s` is not a branch target", buffer);
      return 0;
    }
    memset(sym, 0, sizeof(*sym));
    return A64_TARGET_LOCAL;
  }
  if (!a64_parse_symbol(buffer, sym)) {
    return a64_fail(a, "`%s` is not a label or symbol", buffer);
  }
  if (a64_find_label(a, sym->name, offset)) {
    *offset = (size_t)((int64_t)*offset + sym->addend);
    return A64_TARGET_LOCAL;
  }
  if (a->pass == 1) {
    *offset = a->pc;
    return A64_TARGET_SYMBOL;
  }
  return A64_TARGET_SYMBOL;
}

static int a64_split(char *text, char **parts, int max) {
  int count = 0;
  int depth = 0;
  int quote = 0;
  char *start = text;
  char *p;
  if (!*text) return 0;
  for (p = text;; p++) {
    char c = *p;
    if (quote) {
      if (c == '\\' && p[1]) {
        p++;
        continue;
      }
      if (c == '"') quote = 0;
      if (c) continue;
    }
    if (c == '"') {
      quote = 1;
      continue;
    }
    if (c == '[' || c == '{' || c == '(') depth++;
    if (c == ']' || c == '}' || c == ')') depth--;
    if ((c == ',' && depth == 0) || c == '\0') {
      if (count == max) return -1;
      *p = '\0';
      a64_trim(start);
      parts[count++] = start;
      start = p + 1;
      if (c == '\0') break;
    }
  }
  return count;
}

static int a64_cond(const char *text, int *cond) {
  static const char *const names[] = {"eq", "ne", "cs", "cc", "mi", "pl",
                                      "vs", "vc", "hi", "ls", "ge", "lt",
                                      "gt", "le", "al", "nv"};
  char s[8];
  int i;
  if (strlen(text) >= sizeof(s)) return 0;
  a64_lower(text, s, sizeof(s));
  if (strcmp(s, "hs") == 0) {
    *cond = 2;
    return 1;
  }
  if (strcmp(s, "lo") == 0) {
    *cond = 3;
    return 1;
  }
  for (i = 0; i < 16; i++) {
    if (strcmp(s, names[i]) == 0) {
      *cond = i;
      return 1;
    }
  }
  return 0;
}

static int a64_gp(A64 *a, const char *text, A64Reg *reg) {
  if (!a64_parse_reg(text, reg) || reg->cls != A64_GP) {
    return a64_fail(a, "`%s` is not a general-purpose register", text);
  }
  return 1;
}

static int a64_gp_or_sp(A64 *a, const char *text, A64Reg *reg) {
  if (!a64_parse_reg(text, reg) ||
      (reg->cls != A64_GP && reg->cls != A64_SPREG)) {
    return a64_fail(a, "`%s` is not a general-purpose register", text);
  }
  return 1;
}

static int a64_fp(A64 *a, const char *text, A64Reg *reg) {
  if (!a64_parse_reg(text, reg) || reg->cls != A64_FP) {
    return a64_fail(a, "`%s` is not a floating-point register", text);
  }
  return 1;
}

static int a64_x(A64 *a, const char *text, A64Reg *reg) {
  if (!a64_gp_or_sp(a, text, reg)) return 0;
  if (!reg->is64) return a64_fail(a, "`%s` must be a 64-bit register", text);
  return 1;
}

static int a64_same_width(A64 *a, const A64Reg *x, const A64Reg *y) {
  if (x->is64 != y->is64) {
    return a64_fail(a, "operands mix 32-bit and 64-bit registers");
  }
  return 1;
}

static int a64_imm(A64 *a, const char *text, int64_t *value) {
  if (!a64_parse_int(text, value)) {
    return a64_fail(a, "`%s` is not an immediate", text);
  }
  return 1;
}

static int a64_shift_name(const char *text, int *type, int64_t *amount) {
  char s[32];
  const char *p;
  if (strlen(text) >= sizeof(s)) return 0;
  a64_lower(text, s, sizeof(s));
  if (strncmp(s, "lsl", 3) == 0) {
    *type = 0;
  } else if (strncmp(s, "lsr", 3) == 0) {
    *type = 1;
  } else if (strncmp(s, "asr", 3) == 0) {
    *type = 2;
  } else if (strncmp(s, "ror", 3) == 0) {
    *type = 3;
  } else {
    return 0;
  }
  p = text + 3;
  while (*p && isspace((unsigned char)*p)) p++;
  return a64_parse_int(p, amount);
}

static int a64_extend_name(const char *text, int *option, int64_t *amount,
                           int *amount_given) {
  static const char *const names[] = {"uxtb", "uxth", "uxtw", "uxtx",
                                      "sxtb", "sxth", "sxtw", "sxtx"};
  char s[32];
  int i;
  if (strlen(text) >= sizeof(s)) return 0;
  a64_lower(text, s, sizeof(s));
  for (i = 0; i < 8; i++) {
    if (strncmp(s, names[i], 4) == 0) {
      const char *p = text + 4;
      *option = i;
      while (*p && isspace((unsigned char)*p)) p++;
      *amount_given = *p != '\0';
      *amount = 0;
      return *p == '\0' || a64_parse_int(p, amount);
    }
  }
  return 0;
}

static int a64_parse_mem(A64 *a, const char *text, A64Mem *mem) {
  char buffer[160];
  char *parts[4];
  char *close;
  int count;
  size_t length = strlen(text);
  memset(mem, 0, sizeof(*mem));
  if (length >= sizeof(buffer) || text[0] != '[') {
    return a64_fail(a, "`%s` is not a memory operand", text);
  }
  memcpy(buffer, text + 1, length);
  close = strrchr(buffer, ']');
  if (!close) return a64_fail(a, "`%s` has no closing bracket", text);
  mem->kind = A64_MEM_OFFSET;
  {
    char *after = close + 1;
    while (*after && isspace((unsigned char)*after)) after++;
    if (*after == '!') {
      mem->kind = A64_MEM_PRE;
      after++;
      while (*after && isspace((unsigned char)*after)) after++;
    }
    if (*after) return a64_fail(a, "`%s` has text after the bracket", text);
  }
  *close = '\0';
  count = a64_split(buffer, parts, 4);
  if (count < 1) return a64_fail(a, "`%s` names no base register", text);
  if (!a64_x(a, parts[0], &mem->base)) return 0;
  if (count == 1) return 1;
  if (a64_parse_lo12(parts[1], &mem->sym)) {
    if (mem->kind == A64_MEM_PRE || count > 2) {
      return a64_fail(a, "`%s` mixes a page offset with an index", text);
    }
    mem->kind = A64_MEM_LO12;
    return 1;
  }
  if (a64_parse_reg(parts[1], &mem->index)) {
    int64_t amount = 0;
    int type = 0;
    if (mem->index.cls != A64_GP) {
      return a64_fail(a, "`%s` is not an index register", parts[1]);
    }
    if (mem->kind == A64_MEM_PRE) {
      return a64_fail(a, "a register index has no pre-indexed form");
    }
    mem->kind = A64_MEM_REGISTER;
    mem->option = mem->index.is64 ? 3 : -1;
    if (count == 3) {
      if (a64_shift_name(parts[2], &type, &amount)) {
        if (type != 0) return a64_fail(a, "an index shifts left only");
        if (!mem->index.is64) {
          return a64_fail(a, "a 32-bit index needs uxtw or sxtw");
        }
        mem->shift_given = 1;
        mem->amount = (int)amount;
      } else {
        int option = 0;
        int given = 0;
        if (!a64_extend_name(parts[2], &option, &amount, &given) ||
            (option != 2 && option != 3 && option != 6 && option != 7)) {
          return a64_fail(a, "`%s` is not an index extension", parts[2]);
        }
        if ((option == 2 || option == 6) == mem->index.is64) {
          return a64_fail(a, "`%s` does not fit index register `%s`", parts[2],
                          parts[1]);
        }
        mem->option = option;
        mem->shift_given = given;
        mem->amount = (int)amount;
      }
    } else if (count > 3) {
      return a64_fail(a, "`%s` has too many parts", text);
    }
    if (mem->option < 0) return a64_fail(a, "a 32-bit index needs uxtw or sxtw");
    return 1;
  }
  if (count != 2) return a64_fail(a, "`%s` has too many parts", text);
  return a64_imm(a, parts[1], &mem->imm);
}

static int a64_binding(A64 *a, const char *text, Arm64AsmBinding *binding) {
  char name[128];
  char message[256];
  size_t length = strlen(text);
  if (length < 3 || text[0] != '{' || text[length - 1] != '}') return 0;
  if (length - 2 >= sizeof(name)) {
    return a64_fail(a, "binding `%s` is too long", text);
  }
  memcpy(name, text + 1, length - 2);
  name[length - 2] = '\0';
  a64_trim(name);
  memset(binding, 0, sizeof(*binding));
  message[0] = '\0';
  if (!a->config || !a->config->resolve_binding) {
    return a64_fail(a, "`{%s}` has nothing to bind to here", name);
  }
  if (!a->config->resolve_binding(a->config->binding_context, name, binding,
                                  message, sizeof(message))) {
    return a64_fail(a, "%s", message[0] ? message : "unresolved binding");
  }
  return 1;
}

static void a64_free_binding(Arm64AsmBinding *binding) {
  free(binding->symbol);
  binding->symbol = NULL;
}

static uint32_t a64_sf(const A64Reg *reg) { return reg->is64 ? 0x80000000u : 0u; }

static int a64_add_imm_word(A64 *a, int sub, int setflags, const A64Reg *rd,
                            const A64Reg *rn, int64_t value, int shift12) {
  if (value < 0) {
    sub = !sub;
    value = -value;
  }
  if (!shift12 && value > 4095 && (value & 0xFFF) == 0 && (value >> 12) <= 4095) {
    shift12 = 1;
    value >>= 12;
  }
  if (value > 4095) {
    return a64_fail(a, "immediate %lld does not fit an add or subtract",
                    (long long)(sub ? -value : value));
  }
  return a64_emit(a, 0x11000000u | a64_sf(rd) | ((uint32_t)sub << 30) |
                         ((uint32_t)setflags << 29) | ((uint32_t)shift12 << 22) |
                         ((uint32_t)value << 10) | ((uint32_t)rn->num << 5) |
                         (uint32_t)rd->num);
}

static int a64_addsub_imm(A64 *a, int sub, int setflags, const A64Reg *rd,
                          const A64Reg *rn, int64_t value, char **ops, int count) {
  int shift12 = 0;
  if (count > 1) {
    int type = 0;
    int64_t amount = 0;
    if (!a64_shift_name(ops[1], &type, &amount) || type != 0 ||
        (amount != 0 && amount != 12)) {
      return a64_fail(a, "an add or subtract immediate shifts by lsl #12 only");
    }
    shift12 = amount == 12;
  }
  if (rn->cls == A64_GP && rn->num == 31) {
    return a64_fail(a, "an add or subtract immediate cannot read the zero "
                       "register");
  }
  return a64_add_imm_word(a, sub, setflags, rd, rn, value, shift12);
}

static int a64_addsub_extended(A64 *a, int sub, int setflags, const A64Reg *rd,
                               const A64Reg *rn, const A64Reg *rm, const char *rm_text,
                               int option, int64_t amount) {
  if (option < 0) option = rd->is64 ? 3 : 2;
  if (rn->cls == A64_GP && rn->num == 31) {
    return a64_fail(a, "an extended add or subtract cannot read the zero "
                       "register");
  }
  if (!setflags && rd->cls == A64_GP && rd->num == 31) {
    return a64_fail(a, "an extended add or subtract cannot write the zero "
                       "register");
  }
  if (amount < 0 || amount > 4) {
    return a64_fail(a, "an extension shifts by 0 to 4");
  }
  if (rd->is64 && ((option & 3) == 3) != rm->is64) {
    return a64_fail(a, "`%s` does not fit the extension", rm_text);
  }
  if (!rd->is64 && rm->is64) {
    return a64_fail(a, "a 32-bit operation extends a 32-bit register");
  }
  return a64_emit(a, 0x0B200000u | a64_sf(rd) | ((uint32_t)sub << 30) |
                         ((uint32_t)setflags << 29) |
                         ((uint32_t)rm->num << 16) |
                         ((uint32_t)option << 13) |
                         ((uint32_t)amount << 10) |
                         ((uint32_t)rn->num << 5) | (uint32_t)rd->num);
}

static int a64_addsub_shifted(A64 *a, int sub, int setflags, const A64Reg *rd,
                              const A64Reg *rn, const A64Reg *rm, int type,
                              int64_t amount) {
  if (!a64_same_width(a, rd, rm)) return 0;
  if (type == 3) return a64_fail(a, "add and subtract do not rotate");
  if (amount < 0 || amount > (rd->is64 ? 63 : 31)) {
    return a64_fail(a, "shift amount %lld is out of range", (long long)amount);
  }
  return a64_emit(a, 0x0B000000u | a64_sf(rd) | ((uint32_t)sub << 30) |
                         ((uint32_t)setflags << 29) | ((uint32_t)type << 22) |
                         ((uint32_t)rm->num << 16) | ((uint32_t)amount << 10) |
                         ((uint32_t)rn->num << 5) | (uint32_t)rd->num);
}

static int a64_addsub(A64 *a, int sub, int setflags, const A64Reg *rd,
                      const A64Reg *rn, char **ops, int count) {
  A64Reg rm;
  int64_t value = 0;
  int option = -1;
  int64_t amount = 0;
  int given = 0;
  int type = 0;
  int extended;
  if (count < 1) return a64_fail(a, "missing the second operand");
  if (setflags && rd->cls == A64_SPREG) {
    return a64_fail(a, "a flag-setting add or subtract cannot write sp");
  }
  if (!a64_same_width(a, rd, rn)) return 0;
  if (a64_parse_int(ops[0], &value)) {
    return a64_addsub_imm(a, sub, setflags, rd, rn, value, ops, count);
  }
  if (!a64_gp(a, ops[0], &rm)) return 0;
  extended = rd->cls == A64_SPREG || rn->cls == A64_SPREG;
  if (count > 1 && a64_extend_name(ops[1], &option, &amount, &given)) {
    extended = 1;
  } else if (count > 1) {
    if (!a64_shift_name(ops[1], &type, &amount)) {
      return a64_fail(a, "`%s` is not a shift or extension", ops[1]);
    }
    if (extended) {
      if (type != 0) return a64_fail(a, "sp takes an lsl only");
      option = rd->is64 ? 3 : 2;
    }
  }
  if (extended) {
    return a64_addsub_extended(a, sub, setflags, rd, rn, &rm, ops[0], option, amount);
  }
  return a64_addsub_shifted(a, sub, setflags, rd, rn, &rm, type, amount);
}

static int a64_bitmask(int is64, int64_t value, uint32_t *fields) {
  uint64_t v = (uint64_t)value;
  if (!is64) {
    uint64_t low = v & 0xFFFFFFFFull;
    if ((v >> 32) != 0 && (v >> 32) != 0xFFFFFFFFull) return 0;
    v = low | (low << 32);
  }
  if (!arm64_logical_imm(v, fields)) return 0;
  return is64 || ((*fields >> 12) & 1u) == 0;
}

static int a64_logical(A64 *a, int opc, int invert, const A64Reg *rd,
                       const A64Reg *rn, char **ops, int count) {
  A64Reg rm;
  int64_t value = 0;
  if (count < 1) return a64_fail(a, "missing the second operand");
  if (!a64_same_width(a, rd, rn)) return 0;
  if (a64_parse_int(ops[0], &value)) {
    uint32_t fields = 0;
    if (count > 1) return a64_fail(a, "a logical immediate is not a shift operand");
    if (invert) value = ~value;
    if (!a64_bitmask(rd->is64, value, &fields)) {
      return a64_fail(a, "%s is not a logical immediate", ops[0]);
    }
    if (opc == 3 && rd->cls == A64_SPREG) {
      return a64_fail(a, "ands cannot write sp");
    }
    return a64_emit(a, 0x12000000u | a64_sf(rd) | ((uint32_t)opc << 29) |
                           (((fields >> 12) & 1u) << 22) |
                           (((fields >> 6) & 0x3Fu) << 16) |
                           ((fields & 0x3Fu) << 10) | ((uint32_t)rn->num << 5) |
                           (uint32_t)rd->num);
  }
  if (rd->cls == A64_SPREG || rn->cls == A64_SPREG) {
    return a64_fail(a, "a register logical operation cannot use sp");
  }
  if (!a64_gp(a, ops[0], &rm) || !a64_same_width(a, rd, &rm)) return 0;
  {
    int type = 0;
    int64_t amount = 0;
    if (count > 1 && !a64_shift_name(ops[1], &type, &amount)) {
      return a64_fail(a, "`%s` is not a shift", ops[1]);
    }
    if (amount < 0 || amount > (rd->is64 ? 63 : 31)) {
      return a64_fail(a, "shift amount %lld is out of range", (long long)amount);
    }
    return a64_emit(a, 0x0A000000u | a64_sf(rd) | ((uint32_t)opc << 29) |
                           ((uint32_t)type << 22) | ((uint32_t)invert << 21) |
                           ((uint32_t)rm.num << 16) | ((uint32_t)amount << 10) |
                           ((uint32_t)rn->num << 5) | (uint32_t)rd->num);
  }
}

static int a64_move_wide(A64 *a, uint32_t base, const A64Reg *rd,
                         int64_t value, int shift) {
  int limit = rd->is64 ? 48 : 16;
  if (shift < 0 || shift > limit || shift % 16 != 0) {
    return a64_fail(a, "a move-wide shift is lsl #0, 16%s", rd->is64 ? ", 32 or 48" : "");
  }
  if (value < 0 || value > 0xFFFF) {
    return a64_fail(a, "a move-wide immediate is 0 to 65535");
  }
  return a64_emit(a, base | a64_sf(rd) | ((uint32_t)(shift / 16) << 21) |
                         ((uint32_t)value << 5) | (uint32_t)rd->num);
}

static int a64_mov_imm(A64 *a, const A64Reg *rd, int64_t value) {
  uint64_t v = (uint64_t)value;
  uint64_t mask = rd->is64 ? ~0ull : 0xFFFFFFFFull;
  int halves = rd->is64 ? 4 : 2;
  int i;
  uint32_t fields = 0;
  if (!rd->is64 && (v >> 32) != 0 && (v >> 32) != 0xFFFFFFFFull) {
    return a64_fail(a, "%lld does not fit a 32-bit register", (long long)value);
  }
  v &= mask;
  if (rd->cls != A64_SPREG) {
    for (i = 0; i < halves; i++) {
      if ((v & ~(0xFFFFull << (16 * i)) & mask) == 0) {
        return a64_move_wide(a, 0x52800000u, rd, (int64_t)((v >> (16 * i)) & 0xFFFF),
                             16 * i);
      }
    }
    for (i = 0; i < halves; i++) {
      uint64_t inverted = ~v & mask;
      if ((inverted & ~(0xFFFFull << (16 * i)) & mask) == 0) {
        return a64_move_wide(a, 0x12800000u, rd,
                             (int64_t)((inverted >> (16 * i)) & 0xFFFF), 16 * i);
      }
    }
  }
  if (a64_bitmask(rd->is64, (int64_t)v, &fields)) {
    return a64_emit(a, 0x32000000u | a64_sf(rd) | (((fields >> 12) & 1u) << 22) |
                           (((fields >> 6) & 0x3Fu) << 16) |
                           ((fields & 0x3Fu) << 10) | (31u << 5) |
                           (uint32_t)rd->num);
  }
  return a64_fail(a, "%lld takes more than one instruction; build it with "
                     "movz and movk",
                  (long long)value);
}

static int a64_bitfield(A64 *a, uint32_t opc, const A64Reg *rd,
                        const A64Reg *rn, int64_t immr, int64_t imms) {
  int width = rd->is64 ? 64 : 32;
  if (!a64_same_width(a, rd, rn)) return 0;
  if (immr < 0 || immr >= width || imms < 0 || imms >= width) {
    return a64_fail(a, "bitfield position out of range");
  }
  return a64_emit(a, 0x13000000u | a64_sf(rd) | (opc << 29) |
                         ((uint32_t)rd->is64 << 22) | ((uint32_t)immr << 16) |
                         ((uint32_t)imms << 10) | ((uint32_t)rn->num << 5) |
                         (uint32_t)rd->num);
}

static int a64_three(A64 *a, uint32_t base, char **ops, int count,
                     int need) {
  A64Reg r[4];
  int i;
  if (count != need) return a64_fail(a, "expects %d operands", need);
  for (i = 0; i < need; i++) {
    if (!a64_gp(a, ops[i], &r[i])) return 0;
    if (i && !a64_same_width(a, &r[0], &r[i])) return 0;
  }
  return a64_emit(a, base | a64_sf(&r[0]) | ((uint32_t)r[2].num << 16) |
                         (need == 4 ? ((uint32_t)r[3].num << 10) : 0u) |
                         ((uint32_t)r[1].num << 5) | (uint32_t)r[0].num);
}

static int a64_long_multiply(A64 *a, uint32_t base, char **ops, int count,
                             int accumulate) {
  A64Reg rd, rn, rm, ra;
  if (count != (accumulate ? 4 : 3)) {
    return a64_fail(a, "expects %d operands", accumulate ? 4 : 3);
  }
  if (!a64_gp(a, ops[0], &rd) || !a64_gp(a, ops[1], &rn) ||
      !a64_gp(a, ops[2], &rm)) {
    return 0;
  }
  ra.num = 31;
  if (accumulate && !a64_gp(a, ops[3], &ra)) return 0;
  if (!rd.is64 || rn.is64 || rm.is64 || (accumulate && !ra.is64)) {
    return a64_fail(a, "a long multiply writes an x register from w registers");
  }
  return a64_emit(a, base | ((uint32_t)rm.num << 16) | ((uint32_t)ra.num << 10) |
                         ((uint32_t)rn.num << 5) | (uint32_t)rd.num);
}

typedef struct {
  int size;
  int opc;
  int vec;
  int scale;
  int unscaled_only;
  int bytes;
} A64LsForm;

static int a64_ls_form(A64 *a, const char *mnemonic, const A64Reg *rt,
                       A64LsForm *form) {
  char m[16];
  int load;
  int unscaled = 0;
  memset(form, 0, sizeof(*form));
  if (strlen(mnemonic) >= sizeof(m)) return 0;
  strcpy(m, mnemonic);
  if (strncmp(m, "ldur", 4) == 0 || strncmp(m, "stur", 4) == 0) {
    unscaled = 1;
    memmove(m + 2, m + 3, strlen(m + 3) + 1);
  }
  load = m[0] == 'l';
  if (strcmp(m + 2, "r") == 0) {
    if (rt->cls == A64_FP) {
      form->vec = 1;
      switch (rt->bytes) {
      case 1: form->size = 0; form->opc = load; break;
      case 2: form->size = 1; form->opc = load; break;
      case 4: form->size = 2; form->opc = load; break;
      case 8: form->size = 3; form->opc = load; break;
      default: form->size = 0; form->opc = load ? 3 : 2; break;
      }
      form->scale = rt->bytes == 16 ? 4 : form->size;
    } else if (rt->cls == A64_GP) {
      form->size = rt->is64 ? 3 : 2;
      form->opc = load;
      form->scale = form->size;
    } else {
      return a64_fail(a, "`sp` cannot be loaded or stored");
    }
  } else if (strcmp(m + 2, "rb") == 0 || strcmp(m + 2, "rh") == 0) {
    if (rt->cls != A64_GP || rt->is64) {
      return a64_fail(a, "%s moves a w register", mnemonic);
    }
    form->size = m[3] == 'b' ? 0 : 1;
    form->opc = load;
    form->scale = form->size;
  } else if (load && (strcmp(m + 2, "rsb") == 0 || strcmp(m + 2, "rsh") == 0)) {
    if (rt->cls != A64_GP) return a64_fail(a, "%s loads a general register", mnemonic);
    form->size = m[4] == 'b' ? 0 : 1;
    form->opc = rt->is64 ? 2 : 3;
    form->scale = form->size;
  } else if (load && strcmp(m + 2, "rsw") == 0) {
    if (rt->cls != A64_GP || !rt->is64) {
      return a64_fail(a, "%s loads an x register", mnemonic);
    }
    form->size = 2;
    form->opc = 2;
    form->scale = 2;
  } else {
    return 0;
  }
  form->unscaled_only = unscaled;
  form->bytes = 1 << form->scale;
  return 1;
}

static uint32_t a64_ls_word(uint32_t base, const A64LsForm *form) {
  return base | ((uint32_t)form->size << 30) | ((uint32_t)form->vec << 26) |
         ((uint32_t)form->opc << 22);
}

static int a64_ls_offset(A64 *a, const A64LsForm *form, int rt, int rn,
                         int64_t offset) {
  int64_t unit = (int64_t)1 << form->scale;
  if (!form->unscaled_only && offset >= 0 && offset % unit == 0 &&
      offset / unit <= 4095) {
    return a64_emit(a, a64_ls_word(0x39000000u, form) |
                           ((uint32_t)(offset / unit) << 10) |
                           ((uint32_t)rn << 5) | (uint32_t)rt);
  }
  if (offset >= -256 && offset <= 255) {
    return a64_emit(a, a64_ls_word(0x38000000u, form) |
                           (((uint32_t)offset & 0x1FFu) << 12) |
                           ((uint32_t)rn << 5) | (uint32_t)rt);
  }
  return a64_fail(a, "offset %lld does not fit the addressing mode",
                  (long long)offset);
}

static int a64_add_base_offset(A64 *a, int rd, int base, int64_t offset) {
  A64Reg d = {A64_SPREG, rd, 1, 0};
  A64Reg b = {A64_SPREG, base, 1, 0};
  int sub = offset < 0;
  int64_t magnitude = sub ? -offset : offset;
  if (magnitude > 0xFFFFFF) {
    return a64_fail(a, "a stack binding at offset %lld is out of reach",
                    (long long)offset);
  }
  if (magnitude <= 0xFFF || (magnitude & 0xFFF) == 0) {
    return a64_add_imm_word(a, sub, 0, &d, &b, magnitude, 0);
  }
  if (!a64_add_imm_word(a, sub, 0, &d, &b, magnitude & 0xFFF, 0)) return 0;
  return a64_add_imm_word(a, sub, 0, &d, &d, magnitude >> 12, 1);
}

static int a64_symbol_address(A64 *a, int rd, const A64Sym *sym) {
  A64Reg d = {A64_GP, rd, 1, 0};
  if (!a64_fixup(a, ARM64_ASM_FIXUP_PAGE21, sym, 0, 0, 0) ||
      !a64_emit(a, 0x90000000u | (uint32_t)rd)) {
    return 0;
  }
  if (!a64_fixup(a, ARM64_ASM_FIXUP_ADD_LO12, sym, 0, 0, 0)) return 0;
  return a64_add_imm_word(a, 0, 0, &d, &d, 0, 0);
}

static int a64_binding_symbol(A64 *a, const Arm64AsmBinding *binding,
                              A64Sym *sym) {
  memset(sym, 0, sizeof(*sym));
  if (!binding->symbol || strlen(binding->symbol) >= sizeof(sym->name)) {
    return a64_fail(a, "binding has no usable symbol name");
  }
  strcpy(sym->name, binding->symbol);
  return 1;
}

static int a64_ls_binding(A64 *a, const char *mnemonic, const A64LsForm *form,
                          const A64Reg *rt, const Arm64AsmBinding *binding,
                          int load) {
  int scratch;
  if (form->bytes > binding->bytes) {
    return a64_fail(a, "%s moves %d bytes and the binding holds %d", mnemonic,
                    form->bytes, binding->bytes);
  }
  if (binding->kind == ARM64_ASM_BINDING_STACK) {
    int64_t unit = (int64_t)1 << form->scale;
    int64_t offset = binding->offset;
    if ((!form->unscaled_only && offset >= 0 && offset % unit == 0 &&
         offset / unit <= 4095) ||
        (offset >= -256 && offset <= 255)) {
      return a64_ls_offset(a, form, rt->num, binding->base, offset);
    }
    scratch = rt->cls == A64_GP && rt->num == 16 ? 17 : 16;
    if (!a64_add_base_offset(a, scratch, binding->base, offset)) return 0;
    return a64_ls_offset(a, form, rt->num, scratch, 0);
  }
  {
    A64Sym sym;
    if (!a64_binding_symbol(a, binding, &sym)) return 0;
    if (load && rt->cls == A64_GP && rt->num != 31) {
      scratch = rt->num;
    } else {
      scratch = rt->cls == A64_GP && rt->num == 16 ? 17 : 16;
    }
    if (!a64_symbol_address(a, scratch, &sym)) return 0;
    return a64_ls_offset(a, form, rt->num, scratch, 0);
  }
}

static uint32_t a64_literal_base(const char *mnemonic, const A64LsForm *form,
                                 const A64Reg *rt) {
  if (form->vec) {
    if (rt->bytes == 4) return 0x1C000000u;
    if (rt->bytes == 8) return 0x5C000000u;
    return rt->bytes == 16 ? 0x9C000000u : 0u;
  }
  if (strcmp(mnemonic, "ldrsw") == 0) return 0x98000000u;
  if (strcmp(mnemonic, "ldr") == 0) return rt->is64 ? 0x58000000u : 0x18000000u;
  return 0u;
}

static int a64_ls_literal(A64 *a, const char *mnemonic, const A64LsForm *form,
                          const A64Reg *rt, char **ops, int count) {
  size_t offset = 0;
  A64Sym sym;
  int target;
  int64_t delta;
  uint32_t base;
  if (mnemonic[0] != 'l' || form->unscaled_only || count != 2) {
    return a64_fail(a, "`%s` is not a memory operand", ops[1]);
  }
  base = a64_literal_base(mnemonic, form, rt);
  if (!base) return a64_fail(a, "%s has no literal form", mnemonic);
  if (ops[1][0] == '=') {
    return a64_fail(a, "this assembler keeps no literal pool; build the "
                       "value with mov, or movz and movk");
  }
  target = a64_target(a, ops[1], &offset, &sym);
  if (!target) return 0;
  if (target == A64_TARGET_SYMBOL && a->pass == 2) {
    return a64_fail(a, "a literal load reaches labels in this block only");
  }
  delta = (int64_t)offset - (int64_t)a->pc;
  if (delta % 4 || delta < -(1 << 20) || delta >= (1 << 20)) {
    return a64_fail(a, "literal `%s` is out of reach", ops[1]);
  }
  return a64_emit(a, base | (((uint32_t)(delta >> 2) & 0x7FFFFu) << 5) |
                         (uint32_t)rt->num);
}

static int a64_ls_writeback(A64 *a, const char *mnemonic, const A64LsForm *form,
                            const A64Reg *rt, const A64Mem *mem) {
  if (form->unscaled_only) return a64_fail(a, "%s has no writeback form", mnemonic);
  if (mem->imm < -256 || mem->imm > 255) {
    return a64_fail(a, "writeback offset %lld is out of range", (long long)mem->imm);
  }
  return a64_emit(a, a64_ls_word(mem->kind == A64_MEM_PRE ? 0x38000C00u : 0x38000400u,
                                 form) |
                         (((uint32_t)mem->imm & 0x1FFu) << 12) |
                         ((uint32_t)mem->base.num << 5) | (uint32_t)rt->num);
}

static int a64_ls_register(A64 *a, const char *mnemonic, const A64LsForm *form,
                           const A64Reg *rt, const A64Mem *mem) {
  uint32_t s = 0;
  if (form->unscaled_only) return a64_fail(a, "%s has no register index", mnemonic);
  if (mem->shift_given) {
    if (mem->amount == form->scale && (mem->amount != 0 || form->scale == 0)) {
      s = 1;
    } else if (mem->amount != 0) {
      return a64_fail(a, "the index shifts by 0 or %d here", form->scale);
    }
  }
  return a64_emit(a, a64_ls_word(0x38200800u, form) |
                         ((uint32_t)mem->index.num << 16) |
                         ((uint32_t)mem->option << 13) | (s << 12) |
                         ((uint32_t)mem->base.num << 5) | (uint32_t)rt->num);
}

static int a64_ls_lo12(A64 *a, const char *mnemonic, const A64LsForm *form,
                       const A64Reg *rt, const A64Mem *mem) {
  size_t local = 0;
  int found;
  if (form->unscaled_only) return a64_fail(a, "%s takes no page offset", mnemonic);
  found = a64_find_label(a, mem->sym.name, &local);
  if (!a64_fixup(a, ARM64_ASM_FIXUP_LDST_LO12, &mem->sym, found,
                 found ? (int64_t)local : 0, form->scale)) {
    return 0;
  }
  return a64_emit(a, a64_ls_word(0x39000000u, form) |
                         ((uint32_t)mem->base.num << 5) | (uint32_t)rt->num);
}

static int a64_post_index(A64 *a, const char *text, const char *post_text,
                          A64Mem *mem, int require_zero) {
  int64_t post = 0;
  if (mem->kind != A64_MEM_OFFSET || (require_zero && mem->imm != 0) ||
      strchr(text, ',') != NULL) {
    return a64_fail(a, "a post-index follows a bare base register");
  }
  if (!a64_imm(a, post_text, &post)) return 0;
  mem->kind = A64_MEM_POST;
  mem->imm = post;
  return 1;
}

static int a64_ls_bound(A64 *a, const char *mnemonic, const A64LsForm *form,
                        const A64Reg *rt, char **ops, int count) {
  Arm64AsmBinding binding;
  int ok;
  if (count != 2) return a64_fail(a, "a binding is the whole address");
  if (!a64_binding(a, ops[1], &binding)) return 0;
  ok = a64_ls_binding(a, mnemonic, form, rt, &binding, mnemonic[0] == 'l');
  a64_free_binding(&binding);
  return ok;
}

static int a64_load_store(A64 *a, const char *mnemonic, char **ops, int count) {
  A64Reg rt;
  A64LsForm form;
  A64Mem mem;
  if (count < 2) return a64_fail(a, "%s expects a register and an address", mnemonic);
  if (!a64_parse_reg(ops[0], &rt)) {
    return a64_fail(a, "`%s` is not a register", ops[0]);
  }
  if (!a64_ls_form(a, mnemonic, &rt, &form)) {
    if (!a->failed) a64_fail(a, "unknown load or store `%s`", mnemonic);
    return 0;
  }
  if (ops[1][0] == '{') return a64_ls_bound(a, mnemonic, &form, &rt, ops, count);
  if (ops[1][0] != '[') return a64_ls_literal(a, mnemonic, &form, &rt, ops, count);
  if (!a64_parse_mem(a, ops[1], &mem)) return 0;
  if (count == 3) {
    if (!a64_post_index(a, ops[1], ops[2], &mem, 1)) return 0;
  } else if (count != 2) {
    return a64_fail(a, "%s expects a register and an address", mnemonic);
  }
  switch (mem.kind) {
  case A64_MEM_OFFSET:
    return a64_ls_offset(a, &form, rt.num, mem.base.num, mem.imm);
  case A64_MEM_PRE:
  case A64_MEM_POST:
    return a64_ls_writeback(a, mnemonic, &form, &rt, &mem);
  case A64_MEM_REGISTER:
    return a64_ls_register(a, mnemonic, &form, &rt, &mem);
  case A64_MEM_LO12:
    return a64_ls_lo12(a, mnemonic, &form, &rt, &mem);
  default:
    return a64_fail(a, "unsupported address");
  }
}

static int a64_pair_size(A64 *a, const char *mnemonic, const A64Reg *rt,
                         const A64Reg *rt2, uint32_t *opc, uint32_t *vec, int *scale) {
  int sw = strcmp(mnemonic, "ldpsw") == 0;
  if (rt->cls == A64_FP) {
    if (rt->bytes != rt2->bytes || rt->bytes < 4 || sw) {
      return a64_fail(a, "%s takes two s, d or q registers", mnemonic);
    }
    *vec = 1;
    *opc = rt->bytes == 4 ? 0 : rt->bytes == 8 ? 1 : 2;
    *scale = rt->bytes == 4 ? 2 : rt->bytes == 8 ? 3 : 4;
    return 1;
  }
  if (rt->is64 != rt2->is64) return a64_fail(a, "%s mixes register widths", mnemonic);
  if (sw) {
    if (!rt->is64) return a64_fail(a, "ldpsw loads x registers");
    *opc = 1;
    *scale = 2;
    return 1;
  }
  *opc = rt->is64 ? 2 : 0;
  *scale = rt->is64 ? 3 : 2;
  return 1;
}

static int a64_pair_binding(A64 *a, const char *mnemonic, const char *text, int scale,
                            A64Mem *mem) {
  Arm64AsmBinding binding;
  if (!a64_binding(a, text, &binding)) return 0;
  if (binding.kind != ARM64_ASM_BINDING_STACK) {
    a64_free_binding(&binding);
    return a64_fail(a, "a pair reaches a local or parameter binding only");
  }
  if (binding.bytes < (2 << scale)) {
    a64_free_binding(&binding);
    return a64_fail(a, "%s moves %d bytes and the binding holds %d", mnemonic,
                    2 << scale, binding.bytes);
  }
  memset(mem, 0, sizeof(*mem));
  mem->kind = A64_MEM_OFFSET;
  mem->base.num = binding.base;
  mem->imm = binding.offset;
  a64_free_binding(&binding);
  return 1;
}

static int a64_pair_address(A64 *a, const char *mnemonic, char **ops, int count,
                            int scale, A64Mem *mem) {
  if (ops[2][0] == '{') {
    if (count != 3) return a64_fail(a, "a binding is the whole address");
    return a64_pair_binding(a, mnemonic, ops[2], scale, mem);
  }
  if (!a64_parse_mem(a, ops[2], mem)) return 0;
  if (count == 4) return a64_post_index(a, ops[2], ops[3], mem, 0);
  if (count != 3) {
    return a64_fail(a, "%s expects two registers and an address", mnemonic);
  }
  return 1;
}

static int a64_pair(A64 *a, const char *mnemonic, char **ops, int count) {
  A64Reg rt, rt2;
  A64Mem mem;
  int load = mnemonic[0] == 'l';
  int nontemporal = mnemonic[2] == 'n';
  uint32_t opc = 0;
  uint32_t vec = 0;
  int scale = 2;
  uint32_t base;
  if (count < 3) return a64_fail(a, "%s expects two registers and an address", mnemonic);
  if (!a64_parse_reg(ops[0], &rt) || !a64_parse_reg(ops[1], &rt2) ||
      rt.cls != rt2.cls || rt.cls == A64_SPREG) {
    return a64_fail(a, "%s takes two registers of one kind", mnemonic);
  }
  if (!a64_pair_size(a, mnemonic, &rt, &rt2, &opc, &vec, &scale)) return 0;
  if (!a64_pair_address(a, mnemonic, ops, count, scale, &mem)) return 0;
  if (mem.kind != A64_MEM_OFFSET && mem.kind != A64_MEM_PRE &&
      mem.kind != A64_MEM_POST) {
    return a64_fail(a, "%s takes a base and an immediate offset", mnemonic);
  }
  if (nontemporal && mem.kind != A64_MEM_OFFSET) {
    return a64_fail(a, "%s has no writeback form", mnemonic);
  }
  if (mem.imm % (1 << scale) || mem.imm / (1 << scale) < -64 ||
      mem.imm / (1 << scale) > 63) {
    return a64_fail(a, "pair offset %lld is out of range", (long long)mem.imm);
  }
  base = nontemporal ? 0x28000000u
         : mem.kind == A64_MEM_OFFSET ? 0x29000000u
         : mem.kind == A64_MEM_PRE ? 0x29800000u : 0x28800000u;
  return a64_emit(a, base | (opc << 30) | (vec << 26) | ((uint32_t)load << 22) |
                         (((uint32_t)(mem.imm >> scale) & 0x7Fu) << 15) |
                         ((uint32_t)rt2.num << 10) |
                         ((uint32_t)mem.base.num << 5) | (uint32_t)rt.num);
}

static int a64_bare_base(A64 *a, const char *text, A64Reg *base) {
  A64Mem mem;
  if (!a64_parse_mem(a, text, &mem)) return 0;
  if (mem.kind != A64_MEM_OFFSET || mem.imm != 0) {
    return a64_fail(a, "`%s` must be a bare base register", text);
  }
  *base = mem.base;
  return 1;
}

static int a64_size_suffix(const char *suffix, const A64Reg *rt, uint32_t *size) {
  if (strcmp(suffix, "b") == 0) {
    *size = 0;
  } else if (strcmp(suffix, "h") == 0) {
    *size = 1;
  } else if (suffix[0] == '\0') {
    *size = rt->is64 ? 3 : 2;
  } else {
    return 0;
  }
  return 1;
}

static int a64_exclusive(A64 *a, const char *m, char **ops, int count) {
  static const struct {
    const char *name;
    uint32_t base;
    int store_status;
    int store;
  } forms[] = {
      {"ldxr", 0x085F7C00u, 0, 0},  {"ldaxr", 0x085FFC00u, 0, 0},
      {"stxr", 0x08007C00u, 1, 1},  {"stlxr", 0x0800FC00u, 1, 1},
      {"ldar", 0x08DFFC00u, 0, 0},  {"stlr", 0x089FFC00u, 0, 1},
  };
  size_t i;
  for (i = 0; i < sizeof(forms) / sizeof(forms[0]); i++) {
    size_t length = strlen(forms[i].name);
    const char *suffix;
    A64Reg rs, rt, base;
    uint32_t size = 0;
    int at = 0;
    if (strncmp(m, forms[i].name, length) != 0) continue;
    suffix = m + length;
    if (strcmp(suffix, "b") != 0 && strcmp(suffix, "h") != 0 && suffix[0] != '\0') {
      continue;
    }
    if (count != 2 + forms[i].store_status) {
      return a64_fail(a, "%s expects %d operands", m, 2 + forms[i].store_status);
    }
    rs.num = 31;
    if (forms[i].store_status) {
      if (!a64_gp(a, ops[0], &rs)) return 0;
      if (rs.is64) return a64_fail(a, "the status register is a w register");
      at = 1;
    }
    if (!a64_gp(a, ops[at], &rt) || !a64_bare_base(a, ops[at + 1], &base)) return 0;
    if (suffix[0] && rt.is64) return a64_fail(a, "%s moves a w register", m);
    a64_size_suffix(suffix, &rt, &size);
    return a64_emit(a, forms[i].base | (size << 30) |
                           (forms[i].store_status ? ((uint32_t)rs.num << 16) : 0u) |
                           ((uint32_t)base.num << 5) | (uint32_t)rt.num);
  }
  return -1;
}

static int a64_atomic(A64 *a, const char *m, char **ops, int count) {
  static const char *const ops_names[] = {"add",  "clr",  "eor",  "set",
                                          "smax", "smin", "umax", "umin"};
  const char *rest = NULL;
  int load;
  int swap = 0;
  int cas = 0;
  uint32_t opc = 0;
  uint32_t acquire = 0;
  uint32_t release = 0;
  char suffix[4];
  A64Reg rs, rt, base;
  uint32_t size = 0;
  if (strncmp(m, "swp", 3) == 0) {
    swap = 1;
    load = 1;
    rest = m + 3;
  } else if (strncmp(m, "cas", 3) == 0) {
    cas = 1;
    load = 1;
    rest = m + 3;
  } else if (strncmp(m, "ld", 2) == 0 || strncmp(m, "st", 2) == 0) {
    size_t i;
    load = m[0] == 'l';
    for (i = 0; i < 8; i++) {
      size_t length = strlen(ops_names[i]);
      if (strncmp(m + 2, ops_names[i], length) == 0) {
        opc = (uint32_t)i;
        rest = m + 2 + length;
        break;
      }
    }
    if (!rest) return -1;
  } else {
    return -1;
  }
  if (load && rest[0] == 'a') {
    acquire = 1;
    rest++;
  }
  if (rest[0] == 'l') {
    release = 1;
    rest++;
  }
  if (strlen(rest) > 1) return -1;
  strcpy(suffix, rest);
  if (suffix[0] && suffix[0] != 'b' && suffix[0] != 'h') return -1;
  if (load) {
    if (count != 3) return a64_fail(a, "%s expects two registers and an address", m);
    if (!a64_gp(a, ops[0], &rs) || !a64_gp(a, ops[1], &rt) ||
        !a64_bare_base(a, ops[2], &base) || !a64_same_width(a, &rs, &rt)) {
      return 0;
    }
  } else {
    if (count != 2) return a64_fail(a, "%s expects a register and an address", m);
    if (!a64_gp(a, ops[0], &rs) || !a64_bare_base(a, ops[1], &base)) return 0;
    rt = rs;
    rt.num = 31;
  }
  if (suffix[0] && rs.is64) return a64_fail(a, "%s moves w registers", m);
  a64_size_suffix(suffix, &rs, &size);
  if (cas) {
    return a64_emit(a, 0x08A07C00u | (size << 30) | (acquire << 22) |
                           ((uint32_t)rs.num << 16) | (release << 15) |
                           ((uint32_t)base.num << 5) | (uint32_t)rt.num);
  }
  return a64_emit(a, 0x38200000u | (size << 30) | (acquire << 23) |
                         (release << 22) | ((uint32_t)rs.num << 16) |
                         ((uint32_t)swap << 15) | (opc << 12) |
                         ((uint32_t)base.num << 5) | (uint32_t)rt.num);
}

static int a64_branch_word(A64 *a, uint32_t base, int bits, int lsb,
                           const char *text, int allow_symbol, int call) {
  size_t offset = 0;
  A64Sym sym;
  int64_t delta;
  int64_t limit = (int64_t)1 << (bits + 1);
  int target = a64_target(a, text, &offset, &sym);
  if (!target) return 0;
  if (target == A64_TARGET_SYMBOL) {
    if (!allow_symbol) {
      if (a->pass == 2) {
        return a64_fail(a, "`%s` is not a label in this block", sym.name);
      }
      return a64_emit(a, base);
    }
    if (!a64_fixup(a, call ? ARM64_ASM_FIXUP_CALL26 : ARM64_ASM_FIXUP_JUMP26,
                   &sym, 0, 0, 0)) {
      return 0;
    }
    return a64_emit(a, base);
  }
  delta = (int64_t)offset - (int64_t)a->pc;
  if (delta % 4 || delta < -limit || delta >= limit) {
    return a64_fail(a, "`%s` is out of reach of this branch", text);
  }
  return a64_emit(a, base | ((((uint32_t)(delta >> 2)) & ((1u << bits) - 1u))
                             << lsb));
}

static int a64_adr(A64 *a, int page, char **ops, int count) {
  A64Reg rd;
  size_t offset = 0;
  A64Sym sym;
  int target;
  if (count != 2) return a64_fail(a, "%s expects a register and a target", page ? "adrp" : "adr");
  if (!a64_gp(a, ops[0], &rd) || !rd.is64) {
    return a64_fail(a, "%s writes an x register", page ? "adrp" : "adr");
  }
  if (ops[1][0] == '{') {
    Arm64AsmBinding binding;
    int ok;
    if (page) return a64_fail(a, "take a binding's address with adr");
    if (!a64_binding(a, ops[1], &binding)) return 0;
    if (binding.kind == ARM64_ASM_BINDING_STACK) {
      ok = a64_add_base_offset(a, rd.num, binding.base, binding.offset);
    } else {
      A64Sym bound;
      ok = a64_binding_symbol(a, &binding, &bound) &&
           a64_symbol_address(a, rd.num, &bound);
    }
    a64_free_binding(&binding);
    return ok;
  }
  target = a64_target(a, ops[1], &offset, &sym);
  if (!target) return 0;
  if (page) {
    if (target == A64_TARGET_LOCAL) {
      if (!a64_fixup(a, ARM64_ASM_FIXUP_PAGE21, NULL, 1, (int64_t)offset, 0)) return 0;
    } else if (!a64_fixup(a, ARM64_ASM_FIXUP_PAGE21, &sym, 0, 0, 0)) {
      return 0;
    }
    return a64_emit(a, 0x90000000u | (uint32_t)rd.num);
  }
  if (target == A64_TARGET_SYMBOL) {
    if (a->pass == 2) {
      return a64_fail(a, "adr reaches labels in this block; use adrp and add "
                         "for `%s`",
                      sym.name);
    }
    return a64_emit(a, 0x10000000u | (uint32_t)rd.num);
  }
  {
    int64_t delta = (int64_t)offset - (int64_t)a->pc;
    if (delta < -(1 << 20) || delta >= (1 << 20)) {
      return a64_fail(a, "`%s` is out of reach of adr", ops[1]);
    }
    return a64_emit(a, 0x10000000u | (((uint32_t)delta & 3u) << 29) |
                           ((((uint32_t)(delta >> 2)) & 0x7FFFFu) << 5) |
                           (uint32_t)rd.num);
  }
}

typedef struct {
  const char *name;
  int op0;
  int op1;
  int crn;
  int crm;
  int op2;
} A64SysReg;

static const A64SysReg A64_SYSREGS[] = {
    {"nzcv", 3, 3, 4, 2, 0},          {"daif", 3, 3, 4, 2, 1},
    {"fpcr", 3, 3, 4, 4, 0},          {"fpsr", 3, 3, 4, 4, 1},
    {"tpidr_el0", 3, 3, 13, 0, 2},    {"tpidrro_el0", 3, 3, 13, 0, 3},
    {"tpidr_el1", 3, 0, 13, 0, 4},    {"cntfrq_el0", 3, 3, 14, 0, 0},
    {"cntpct_el0", 3, 3, 14, 0, 1},   {"cntvct_el0", 3, 3, 14, 0, 2},
    {"cntp_tval_el0", 3, 3, 14, 2, 0}, {"cntp_ctl_el0", 3, 3, 14, 2, 1},
    {"cntp_cval_el0", 3, 3, 14, 2, 2}, {"cntv_tval_el0", 3, 3, 14, 3, 0},
    {"cntv_ctl_el0", 3, 3, 14, 3, 1}, {"cntv_cval_el0", 3, 3, 14, 3, 2},
    {"ctr_el0", 3, 3, 0, 0, 1},       {"dczid_el0", 3, 3, 0, 0, 7},
    {"midr_el1", 3, 0, 0, 0, 0},      {"mpidr_el1", 3, 0, 0, 0, 5},
    {"currentel", 3, 0, 4, 2, 2},     {"spsel", 3, 0, 4, 2, 0},
    {"sp_el0", 3, 0, 4, 1, 0},        {"spsr_el1", 3, 0, 4, 0, 0},
    {"elr_el1", 3, 0, 4, 0, 1},       {"sctlr_el1", 3, 0, 1, 0, 0},
    {"cpacr_el1", 3, 0, 1, 0, 2},     {"ttbr0_el1", 3, 0, 2, 0, 0},
    {"ttbr1_el1", 3, 0, 2, 0, 1},     {"tcr_el1", 3, 0, 2, 0, 2},
    {"esr_el1", 3, 0, 5, 2, 0},       {"far_el1", 3, 0, 6, 0, 0},
    {"mair_el1", 3, 0, 10, 2, 0},     {"vbar_el1", 3, 0, 12, 0, 0},
    {"id_aa64pfr0_el1", 3, 0, 0, 4, 0}, {"id_aa64isar0_el1", 3, 0, 0, 6, 0},
    {"id_aa64mmfr0_el1", 3, 0, 0, 7, 0},
};

static int a64_sysreg(const char *text, uint32_t *encoded) {
  char s[40];
  size_t i;
  int op0, op1, crn, crm, op2;
  if (strlen(text) >= sizeof(s)) return 0;
  a64_lower(text, s, sizeof(s));
  for (i = 0; i < sizeof(A64_SYSREGS) / sizeof(A64_SYSREGS[0]); i++) {
    if (strcmp(s, A64_SYSREGS[i].name) == 0) {
      op0 = A64_SYSREGS[i].op0;
      op1 = A64_SYSREGS[i].op1;
      crn = A64_SYSREGS[i].crn;
      crm = A64_SYSREGS[i].crm;
      op2 = A64_SYSREGS[i].op2;
      goto found;
    }
  }
  {
    char tail;
    if (sscanf(s, "s%d_%d_c%d_c%d_%d%c", &op0, &op1, &crn, &crm, &op2, &tail) != 5 ||
        op0 < 2 || op0 > 3 || op1 < 0 || op1 > 7 || crn < 0 || crn > 15 ||
        crm < 0 || crm > 15 || op2 < 0 || op2 > 7) {
      return 0;
    }
  }
found:
  *encoded = ((uint32_t)(op0 - 2) << 19) | ((uint32_t)op1 << 16) |
             ((uint32_t)crn << 12) | ((uint32_t)crm << 8) | ((uint32_t)op2 << 5);
  return 1;
}

static int a64_barrier_option(const char *text, uint32_t *crm) {
  static const struct {
    const char *name;
    uint32_t value;
  } options[] = {{"sy", 15},   {"st", 14},    {"ld", 13},    {"ish", 11},
                 {"ishst", 10}, {"ishld", 9}, {"nsh", 7},    {"nshst", 6},
                 {"nshld", 5}, {"osh", 3},    {"oshst", 2},  {"oshld", 1}};
  char s[16];
  size_t i;
  int64_t value = 0;
  if (strlen(text) >= sizeof(s)) return 0;
  a64_lower(text, s, sizeof(s));
  for (i = 0; i < sizeof(options) / sizeof(options[0]); i++) {
    if (strcmp(s, options[i].name) == 0) {
      *crm = options[i].value;
      return 1;
    }
  }
  if (a64_parse_int(text, &value) && value >= 0 && value <= 15) {
    *crm = (uint32_t)value;
    return 1;
  }
  return 0;
}

static int a64_one_of(const char *m, const char *const *names) {
  for (; *names; names++) {
    if (strcmp(m, *names) == 0) return 1;
  }
  return 0;
}

static int a64_hint(A64 *a, const char *m, char **ops, int count) {
  static const struct {
    const char *name;
    uint32_t word;
  } bare[] = {{"nop", 0xD503201Fu},  {"yield", 0xD503203Fu},
              {"wfe", 0xD503205Fu},  {"wfi", 0xD503207Fu},
              {"sev", 0xD503209Fu},  {"sevl", 0xD50320BFu},
              {"eret", 0xD69F03E0u}, {"xpaclri", 0xD50320FFu},
              {"csdb", 0xD503229Fu}};
  static const struct {
    const char *name;
    uint32_t base;
  } exceptions[] = {{"svc", 0xD4000001u}, {"hvc", 0xD4000002u},
                    {"smc", 0xD4000003u}, {"brk", 0xD4200000u},
                    {"hlt", 0xD4400000u}};
  size_t i;
  for (i = 0; i < sizeof(bare) / sizeof(bare[0]); i++) {
    if (strcmp(m, bare[i].name) == 0) {
      if (count) return a64_fail(a, "%s takes no operands", m);
      return a64_emit(a, bare[i].word);
    }
  }
  for (i = 0; i < sizeof(exceptions) / sizeof(exceptions[0]); i++) {
    if (strcmp(m, exceptions[i].name) == 0) {
      int64_t value = 0;
      if (count != 1 || !a64_imm(a, ops[0], &value)) {
        return a->failed ? 0 : a64_fail(a, "%s takes one immediate", m);
      }
      if (value < 0 || value > 0xFFFF) return a64_fail(a, "%s takes 0 to 65535", m);
      return a64_emit(a, exceptions[i].base | ((uint32_t)value << 5));
    }
  }
  return -1;
}

static int a64_barrier(A64 *a, const char *m, char **ops, int count) {
  uint32_t crm = 15;
  uint32_t base = m[0] == 'c' ? 0xD503305Fu : m[1] == 's' && m[0] == 'd' ? 0xD503309Fu
                  : m[0] == 'd' ? 0xD50330BFu : 0xD50330DFu;
  if (count > 1 || (count == 1 && !a64_barrier_option(ops[0], &crm))) {
    return a64_fail(a, "%s takes one barrier option", m);
  }
  if (count == 0 && (m[0] == 'd')) return a64_fail(a, "%s needs an option such as ish or sy", m);
  return a64_emit(a, base | (crm << 8));
}

static int a64_mrs(A64 *a, char **ops, int count) {
  A64Reg rt;
  uint32_t reg = 0;
  if (count != 2 || !a64_gp(a, ops[0], &rt)) {
    return a->failed ? 0 : a64_fail(a, "mrs expects a register and a system register");
  }
  if (!rt.is64) return a64_fail(a, "mrs writes an x register");
  if (!a64_sysreg(ops[1], &reg)) return a64_fail(a, "`%s` is not a system register", ops[1]);
  return a64_emit(a, 0xD5300000u | reg | (uint32_t)rt.num);
}

static int a64_msr_field(A64 *a, char **ops) {
  static const char *const fields[] = {"daifset", "daifclr", "spsel", NULL};
  char field[16];
  int64_t value = 0;
  uint32_t op1;
  uint32_t op2;
  if (strlen(ops[0]) >= sizeof(field)) return -1;
  a64_lower(ops[0], field, sizeof(field));
  if (!a64_one_of(field, fields) || !a64_parse_int(ops[1], &value)) return -1;
  op1 = field[0] == 's' ? 0u : 3u;
  op2 = field[0] == 's' ? 5u : strcmp(field, "daifset") == 0 ? 6u : 7u;
  if (value < 0 || value > 15) return a64_fail(a, "msr immediate is 0 to 15");
  return a64_emit(a, 0xD500401Fu | (op1 << 16) | ((uint32_t)value << 8) | (op2 << 5));
}

static int a64_msr(A64 *a, char **ops, int count) {
  A64Reg rt;
  uint32_t reg = 0;
  int handled;
  if (count != 2) return a64_fail(a, "msr expects a system register and a value");
  if ((handled = a64_msr_field(a, ops)) >= 0) return handled;
  if (!a64_sysreg(ops[0], &reg)) return a64_fail(a, "`%s` is not a system register", ops[0]);
  if (!a64_gp(a, ops[1], &rt)) return 0;
  if (!rt.is64) return a64_fail(a, "msr reads an x register");
  return a64_emit(a, 0xD5100000u | reg | (uint32_t)rt.num);
}

static int a64_maintenance(A64 *a, const char *m, char **ops, int count) {
  static const struct {
    const char *name;
    int op1;
    int crn;
    int crm;
    int op2;
    int takes_register;
  } maintenance[] = {
      {"dc zva", 3, 7, 4, 1, 1},    {"dc civac", 3, 7, 14, 1, 1},
      {"dc cvac", 3, 7, 10, 1, 1},  {"dc cvau", 3, 7, 11, 1, 1},
      {"dc ivac", 0, 7, 6, 1, 1},   {"dc cvap", 3, 7, 12, 1, 1},
      {"ic iallu", 0, 7, 5, 0, 0},  {"ic ialluis", 0, 7, 1, 0, 0},
      {"ic ivau", 3, 7, 5, 1, 1},   {"tlbi vmalle1", 0, 8, 7, 0, 0},
      {"tlbi vmalle1is", 0, 8, 3, 0, 0}, {"tlbi vae1", 0, 8, 7, 1, 1},
      {"tlbi vae1is", 0, 8, 3, 1, 1}, {"tlbi vale1", 0, 8, 7, 5, 1},
      {"tlbi aside1", 0, 8, 7, 2, 1},
  };
  char full[40];
  char lowered[32];
  size_t i;
  if (count < 1 || strlen(ops[0]) >= sizeof(lowered)) {
    return a64_fail(a, "%s needs an operation", m);
  }
  a64_lower(ops[0], lowered, sizeof(lowered));
  snprintf(full, sizeof(full), "%s %s", m, lowered);
  for (i = 0; i < sizeof(maintenance) / sizeof(maintenance[0]); i++) {
    A64Reg rt;
    if (strcmp(full, maintenance[i].name) != 0) continue;
    rt.num = 31;
    if (maintenance[i].takes_register) {
      if (count != 2 || !a64_gp(a, ops[1], &rt)) {
        return a->failed ? 0 : a64_fail(a, "%s takes an address register", full);
      }
      if (!rt.is64) return a64_fail(a, "%s takes an x register", full);
    } else if (count != 1) {
      return a64_fail(a, "%s takes no register", full);
    }
    return a64_emit(a, 0xD5080000u | ((uint32_t)maintenance[i].op1 << 16) |
                           ((uint32_t)maintenance[i].crn << 12) |
                           ((uint32_t)maintenance[i].crm << 8) |
                           ((uint32_t)maintenance[i].op2 << 5) | (uint32_t)rt.num);
  }
  return a64_fail(a, "`%s` is not a known maintenance operation", full);
}

static int64_t a64_prefetch_operation(const char *text) {
  static const char *const kinds[] = {"pld", "pli", "pst"};
  static const char *const levels[] = {"l1", "l2", "l3"};
  static const char *const policies[] = {"keep", "strm"};
  char name[24];
  size_t k, l, p;
  if (strlen(text) >= sizeof(name)) return -1;
  a64_lower(text, name, sizeof(name));
  for (k = 0; k < 3; k++) {
    for (l = 0; l < 3; l++) {
      for (p = 0; p < 2; p++) {
        char candidate[24];
        snprintf(candidate, sizeof(candidate), "%s%s%s", kinds[k], levels[l], policies[p]);
        if (strcmp(candidate, name) == 0) return (int64_t)((k << 3) | (l << 1) | p);
      }
    }
  }
  return -1;
}

static int a64_prfm(A64 *a, char **ops, int count) {
  int64_t value;
  A64Mem mem;
  if (count != 2) return a64_fail(a, "prfm expects an operation and an address");
  value = a64_prefetch_operation(ops[0]);
  if (value < 0 && (!a64_parse_int(ops[0], &value) || value < 0 || value > 31)) {
    return a64_fail(a, "`%s` is not a prefetch operation", ops[0]);
  }
  if (!a64_parse_mem(a, ops[1], &mem)) return 0;
  if (mem.kind != A64_MEM_OFFSET) return a64_fail(a, "prfm takes a base and offset");
  if (mem.imm >= 0 && mem.imm % 8 == 0 && mem.imm / 8 <= 4095) {
    return a64_emit(a, 0xF9800000u | ((uint32_t)(mem.imm / 8) << 10) |
                           ((uint32_t)mem.base.num << 5) | (uint32_t)value);
  }
  if (mem.imm >= -256 && mem.imm <= 255) {
    return a64_emit(a, 0xF8800000u | (((uint32_t)mem.imm & 0x1FFu) << 12) |
                           ((uint32_t)mem.base.num << 5) | (uint32_t)value);
  }
  return a64_fail(a, "prefetch offset out of range");
}

static int a64_system(A64 *a, const char *m, char **ops, int count) {
  static const char *const barriers[] = {"dsb", "dmb", "isb", "clrex", NULL};
  static const char *const maintenance[] = {"dc", "ic", "tlbi", NULL};
  int handled;
  if ((handled = a64_hint(a, m, ops, count)) >= 0) return handled;
  if (a64_one_of(m, barriers)) return a64_barrier(a, m, ops, count);
  if (strcmp(m, "mrs") == 0) return a64_mrs(a, ops, count);
  if (strcmp(m, "msr") == 0) return a64_msr(a, ops, count);
  if (a64_one_of(m, maintenance)) return a64_maintenance(a, m, ops, count);
  if (strcmp(m, "prfm") == 0) return a64_prfm(a, ops, count);
  return -1;
}

static uint32_t a64_ftype(const A64Reg *r) {
  return r->bytes == 4 ? 0u : r->bytes == 8 ? 1u : 3u;
}

static int a64_fp_scalar(A64 *a, const A64Reg *r) {
  if (r->bytes != 2 && r->bytes != 4 && r->bytes != 8) {
    return a64_fail(a, "floating-point arithmetic takes h, s or d registers");
  }
  return 1;
}

static int a64_fp_two(A64 *a, const char *m, char **ops, int count) {
  static const struct {
    const char *name;
    uint32_t base;
  } two[] = {{"fmul", 0x1E200800u}, {"fdiv", 0x1E201800u},
             {"fadd", 0x1E202800u}, {"fsub", 0x1E203800u},
             {"fmax", 0x1E204800u}, {"fmin", 0x1E205800u},
             {"fmaxnm", 0x1E206800u}, {"fminnm", 0x1E207800u},
             {"fnmul", 0x1E208800u}};
  size_t i;
  A64Reg d, n, r;
  for (i = 0; i < sizeof(two) / sizeof(two[0]); i++) {
    if (strcmp(m, two[i].name) != 0) continue;
    if (count != 3 || !a64_fp(a, ops[0], &d) || !a64_fp(a, ops[1], &n) ||
        !a64_fp(a, ops[2], &r)) {
      return a->failed ? 0 : a64_fail(a, "%s expects three registers", m);
    }
    if (!a64_fp_scalar(a, &d)) return 0;
    if (d.bytes != n.bytes || d.bytes != r.bytes) return a64_fail(a, "%s mixes widths", m);
    return a64_emit(a, two[i].base | (a64_ftype(&d) << 22) | ((uint32_t)r.num << 16) |
                           ((uint32_t)n.num << 5) | (uint32_t)d.num);
  }
  return -1;
}

static int a64_fp_one(A64 *a, const char *m, char **ops, int count) {
  static const struct {
    const char *name;
    uint32_t base;
  } one[] = {{"fabs", 0x1E20C000u}, {"fneg", 0x1E214000u},
             {"fsqrt", 0x1E21C000u}, {"frintn", 0x1E244000u},
             {"frintp", 0x1E24C000u}, {"frintm", 0x1E254000u},
             {"frintz", 0x1E25C000u}, {"frinta", 0x1E264000u},
             {"frintx", 0x1E274000u}, {"frinti", 0x1E27C000u}};
  size_t i;
  A64Reg d, n;
  for (i = 0; i < sizeof(one) / sizeof(one[0]); i++) {
    if (strcmp(m, one[i].name) != 0) continue;
    if (count != 2 || !a64_fp(a, ops[0], &d) || !a64_fp(a, ops[1], &n)) {
      return a->failed ? 0 : a64_fail(a, "%s expects two registers", m);
    }
    if (!a64_fp_scalar(a, &d)) return 0;
    if (d.bytes != n.bytes) return a64_fail(a, "%s mixes widths", m);
    return a64_emit(a, one[i].base | (a64_ftype(&d) << 22) | ((uint32_t)n.num << 5) |
                           (uint32_t)d.num);
  }
  return -1;
}

static int a64_fp_fused(A64 *a, const char *m, char **ops, int count) {
  static const struct {
    const char *name;
    uint32_t base;
  } fused[] = {{"fmadd", 0x1F000000u}, {"fmsub", 0x1F008000u},
               {"fnmadd", 0x1F200000u}, {"fnmsub", 0x1F208000u}};
  size_t i;
  A64Reg d, n, r, x;
  for (i = 0; i < sizeof(fused) / sizeof(fused[0]); i++) {
    if (strcmp(m, fused[i].name) != 0) continue;
    if (count != 4 || !a64_fp(a, ops[0], &d) || !a64_fp(a, ops[1], &n) ||
        !a64_fp(a, ops[2], &r) || !a64_fp(a, ops[3], &x)) {
      return a->failed ? 0 : a64_fail(a, "%s expects four registers", m);
    }
    if (!a64_fp_scalar(a, &d)) return 0;
    if (d.bytes != n.bytes || d.bytes != r.bytes || d.bytes != x.bytes) {
      return a64_fail(a, "%s mixes widths", m);
    }
    return a64_emit(a, fused[i].base | (a64_ftype(&d) << 22) | ((uint32_t)r.num << 16) |
                           ((uint32_t)x.num << 10) | ((uint32_t)n.num << 5) |
                           (uint32_t)d.num);
  }
  return -1;
}

static int a64_fp_convert(A64 *a, const char *m, char **ops, int count) {
  static const struct {
    const char *name;
    uint32_t base;
    int to_float;
  } convert[] = {{"scvtf", 0x1E220000u, 1}, {"ucvtf", 0x1E230000u, 1},
                 {"fcvtzs", 0x1E380000u, 0}, {"fcvtzu", 0x1E390000u, 0},
                 {"fcvtns", 0x1E200000u, 0}, {"fcvtnu", 0x1E210000u, 0},
                 {"fcvtps", 0x1E280000u, 0}, {"fcvtpu", 0x1E290000u, 0},
                 {"fcvtms", 0x1E300000u, 0}, {"fcvtmu", 0x1E310000u, 0},
                 {"fcvtas", 0x1E240000u, 0}, {"fcvtau", 0x1E250000u, 0}};
  size_t i;
  A64Reg d, n;
  for (i = 0; i < sizeof(convert) / sizeof(convert[0]); i++) {
    int to_float = convert[i].to_float;
    A64Reg *fp_reg = to_float ? &d : &n;
    A64Reg *gp_reg = to_float ? &n : &d;
    if (strcmp(m, convert[i].name) != 0) continue;
    if (count != 2) return a64_fail(a, "%s expects two registers", m);
    if (to_float && (!a64_fp(a, ops[0], &d) || !a64_gp(a, ops[1], &n))) return 0;
    if (!to_float && (!a64_gp(a, ops[0], &d) || !a64_fp(a, ops[1], &n))) return 0;
    if (!a64_fp_scalar(a, fp_reg)) return 0;
    return a64_emit(a, convert[i].base | a64_sf(gp_reg) | (a64_ftype(fp_reg) << 22) |
                           ((uint32_t)n.num << 5) | (uint32_t)d.num);
  }
  return -1;
}

static int a64_fcmp(A64 *a, const char *m, char **ops, int count) {
  A64Reg n, r;
  const char *p;
  uint32_t signal = m[4] == 'e' ? 0x10u : 0u;
  if (count != 2 || !a64_fp(a, ops[0], &n)) {
    return a->failed ? 0 : a64_fail(a, "%s expects two operands", m);
  }
  if (!a64_fp_scalar(a, &n)) return 0;
  if (a64_parse_reg(ops[1], &r)) {
    if (r.cls != A64_FP || r.bytes != n.bytes) return a64_fail(a, "%s mixes widths", m);
    return a64_emit(a, 0x1E202000u | signal | (a64_ftype(&n) << 22) |
                           ((uint32_t)r.num << 16) | ((uint32_t)n.num << 5));
  }
  p = ops[1];
  if (*p == '#') p++;
  if (strcmp(p, "0.0") != 0 && strcmp(p, "0") != 0) {
    return a64_fail(a, "%s compares with a register or #0.0", m);
  }
  return a64_emit(a, 0x1E202008u | signal | (a64_ftype(&n) << 22) | ((uint32_t)n.num << 5));
}

static int a64_fcsel(A64 *a, char **ops, int count) {
  A64Reg d, n, r;
  int cond = 0;
  if (count != 4 || !a64_fp(a, ops[0], &d) || !a64_fp(a, ops[1], &n) ||
      !a64_fp(a, ops[2], &r) || !a64_cond(ops[3], &cond)) {
    return a->failed ? 0 : a64_fail(a, "fcsel expects three registers and a condition");
  }
  if (!a64_fp_scalar(a, &d)) return 0;
  return a64_emit(a, 0x1E200C00u | (a64_ftype(&d) << 22) | ((uint32_t)r.num << 16) |
                         ((uint32_t)cond << 12) | ((uint32_t)n.num << 5) | (uint32_t)d.num);
}

static int a64_fcvt(A64 *a, char **ops, int count) {
  A64Reg d, n;
  uint32_t opc;
  if (count != 2 || !a64_fp(a, ops[0], &d) || !a64_fp(a, ops[1], &n)) {
    return a->failed ? 0 : a64_fail(a, "fcvt expects two registers");
  }
  if (!a64_fp_scalar(a, &d) || !a64_fp_scalar(a, &n)) return 0;
  if (d.bytes == n.bytes) return a64_fail(a, "fcvt changes precision");
  opc = d.bytes == 4 ? 0u : d.bytes == 8 ? 1u : 3u;
  return a64_emit(a, 0x1E224000u | (a64_ftype(&n) << 22) | (opc << 15) |
                         ((uint32_t)n.num << 5) | (uint32_t)d.num);
}

static int a64_fmov_gp(A64 *a, const A64Reg *fp, const A64Reg *gp, uint32_t x_word,
                       uint32_t w_word, const A64Reg *d, const A64Reg *n) {
  if ((fp->bytes == 8) != gp->is64 || (fp->bytes != 4 && fp->bytes != 8)) {
    return a64_fail(a, "fmov pairs s with w and d with x");
  }
  return a64_emit(a, (gp->is64 ? x_word : w_word) | ((uint32_t)n->num << 5) |
                         (uint32_t)d->num);
}

static int a64_fmov(A64 *a, char **ops, int count) {
  A64Reg d, n;
  if (count != 2) return a64_fail(a, "fmov expects two operands");
  if (!a64_parse_reg(ops[0], &d) || !a64_parse_reg(ops[1], &n)) {
    return a64_fail(a, "fmov moves between registers");
  }
  if (d.cls == A64_FP && n.cls == A64_FP) {
    if (!a64_fp_scalar(a, &d)) return 0;
    if (d.bytes != n.bytes) return a64_fail(a, "fmov mixes widths");
    return a64_emit(a, 0x1E204000u | (a64_ftype(&d) << 22) | ((uint32_t)n.num << 5) |
                           (uint32_t)d.num);
  }
  if (d.cls == A64_FP && n.cls == A64_GP) {
    return a64_fmov_gp(a, &d, &n, 0x9E670000u, 0x1E270000u, &d, &n);
  }
  if (d.cls == A64_GP && n.cls == A64_FP) {
    return a64_fmov_gp(a, &n, &d, 0x9E660000u, 0x1E260000u, &d, &n);
  }
  return a64_fail(a, "fmov moves to or from a floating-point register");
}

static int a64_float(A64 *a, const char *m, char **ops, int count) {
  int handled;
  if ((handled = a64_fp_two(a, m, ops, count)) >= 0) return handled;
  if ((handled = a64_fp_one(a, m, ops, count)) >= 0) return handled;
  if ((handled = a64_fp_fused(a, m, ops, count)) >= 0) return handled;
  if ((handled = a64_fp_convert(a, m, ops, count)) >= 0) return handled;
  if (strcmp(m, "fcmp") == 0 || strcmp(m, "fcmpe") == 0) return a64_fcmp(a, m, ops, count);
  if (strcmp(m, "fcsel") == 0) return a64_fcsel(a, ops, count);
  if (strcmp(m, "fcvt") == 0) return a64_fcvt(a, ops, count);
  if (strcmp(m, "fmov") == 0) return a64_fmov(a, ops, count);
  return -1;
}

static int a64_data_bytes(A64 *a, int width, char **ops, int count) {
  int i;
  for (i = 0; i < count; i++) {
    int64_t value = 0;
    unsigned char bytes[8];
    int b;
    if (!a64_parse_int(ops[i], &value)) {
      A64Sym sym;
      size_t offset = 0;
      int target;
      if (width != 8) {
        return a64_fail(a, "a %d-byte datum must be a constant", width);
      }
      target = a64_target(a, ops[i], &offset, &sym);
      if (!target) return 0;
      if (target == A64_TARGET_LOCAL) {
        if (!a64_fixup(a, ARM64_ASM_FIXUP_ABS64, NULL, 1, (int64_t)offset, 0)) return 0;
      } else if (!a64_fixup(a, ARM64_ASM_FIXUP_ABS64, &sym, 0, 0, 0)) {
        return 0;
      }
      value = 0;
    }
    for (b = 0; b < width; b++) bytes[b] = (unsigned char)(((uint64_t)value >> (8 * b)) & 0xFFu);
    if (!a64_emit_bytes(a, bytes, (size_t)width)) return 0;
  }
  return 1;
}

static int a64_align(A64 *a, int64_t alignment) {
  if (alignment <= 0 || (alignment & (alignment - 1)) || alignment > 4096) {
    return a64_fail(a, "alignment %lld is not a power of two up to 4096",
                    (long long)alignment);
  }
  while (a->pc % (size_t)alignment) {
    if (a->pc % 4 == 0 && (size_t)alignment - a->pc % (size_t)alignment >= 4) {
      if (!a64_emit(a, 0xD503201Fu)) return 0;
    } else {
      unsigned char zero = 0;
      if (!a64_emit_bytes(a, &zero, 1)) return 0;
    }
  }
  return 1;
}

static int a64_string(A64 *a, const char *text, int terminate) {
  const char *p = text;
  while (*p && isspace((unsigned char)*p)) p++;
  if (*p != '"') return a64_fail(a, "a string directive takes a quoted string");
  p++;
  while (*p && *p != '"') {
    unsigned char c = (unsigned char)*p++;
    if (c == '\\') {
      char e = *p++;
      switch (e) {
      case 'n': c = '\n'; break;
      case 't': c = '\t'; break;
      case 'r': c = '\r'; break;
      case '0': c = 0; break;
      case '\\': c = '\\'; break;
      case '"': c = '"'; break;
      case 'x': {
        unsigned value = 0;
        int digits = 0;
        while (digits < 2 && isxdigit((unsigned char)*p)) {
          value = value * 16 + (unsigned)(isdigit((unsigned char)*p) ? *p - '0'
                                                                    : (tolower((unsigned char)*p) - 'a' + 10));
          p++;
          digits++;
        }
        if (!digits) return a64_fail(a, "\\x needs hex digits");
        c = (unsigned char)value;
        break;
      }
      default:
        return a64_fail(a, "unknown escape \\%c", e ? e : ' ');
      }
    }
    if (!a64_emit_bytes(a, &c, 1)) return 0;
  }
  if (*p != '"') return a64_fail(a, "unterminated string");
  p++;
  while (*p && isspace((unsigned char)*p)) p++;
  if (*p) return a64_fail(a, "text after the string");
  if (terminate) {
    unsigned char zero = 0;
    return a64_emit_bytes(a, &zero, 1);
  }
  return 1;
}

static int a64_directive(A64 *a, const char *m, char **ops, int count,
                         const char *raw) {
  int64_t value = 0;
  if (strcmp(m, ".byte") == 0) return a64_data_bytes(a, 1, ops, count);
  if (strcmp(m, ".hword") == 0 || strcmp(m, ".short") == 0 || strcmp(m, ".2byte") == 0) {
    return a64_data_bytes(a, 2, ops, count);
  }
  if (strcmp(m, ".word") == 0 || strcmp(m, ".long") == 0 || strcmp(m, ".4byte") == 0 ||
      strcmp(m, ".inst") == 0) {
    return a64_data_bytes(a, 4, ops, count);
  }
  if (strcmp(m, ".quad") == 0 || strcmp(m, ".xword") == 0 || strcmp(m, ".dword") == 0 ||
      strcmp(m, ".8byte") == 0) {
    return a64_data_bytes(a, 8, ops, count);
  }
  if (strcmp(m, ".align") == 0 || strcmp(m, ".p2align") == 0) {
    if (count < 1 || !a64_imm(a, ops[0], &value)) return a->failed ? 0 : a64_fail(a, "%s takes a power", m);
    if (value < 0 || value > 12) return a64_fail(a, "%s takes 0 to 12", m);
    return a64_align(a, (int64_t)1 << value);
  }
  if (strcmp(m, ".balign") == 0) {
    if (count < 1 || !a64_imm(a, ops[0], &value)) return a->failed ? 0 : a64_fail(a, ".balign takes a size");
    return a64_align(a, value);
  }
  if (strcmp(m, ".zero") == 0 || strcmp(m, ".space") == 0 || strcmp(m, ".skip") == 0) {
    int64_t fill = 0;
    unsigned char byte;
    if (count < 1 || !a64_imm(a, ops[0], &value)) return a->failed ? 0 : a64_fail(a, "%s takes a size", m);
    if (count > 1 && !a64_imm(a, ops[1], &fill)) return 0;
    if (value < 0 || value > (1 << 20)) return a64_fail(a, "%s size out of range", m);
    byte = (unsigned char)fill;
    while (value-- > 0) {
      if (!a64_emit_bytes(a, &byte, 1)) return 0;
    }
    return 1;
  }
  if (strcmp(m, ".ascii") == 0) return a64_string(a, raw, 0);
  if (strcmp(m, ".asciz") == 0 || strcmp(m, ".string") == 0) return a64_string(a, raw, 1);
  return a64_fail(a, "unknown directive `%s`", m);
}

static int a64_shift_alias(A64 *a, const char *m, char **ops, int count) {
  A64Reg rd, rn, rm;
  int64_t amount = 0;
  int width;
  uint32_t op2 = m[0] == 'l' ? (m[2] == 'l' ? 0u : 1u) : m[0] == 'a' ? 2u : 3u;
  if (count != 3) return a64_fail(a, "%s expects three operands", m);
  if (!a64_gp(a, ops[0], &rd) || !a64_gp(a, ops[1], &rn) || !a64_same_width(a, &rd, &rn)) {
    return 0;
  }
  width = rd.is64 ? 64 : 32;
  if (a64_parse_reg(ops[2], &rm)) {
    if (rm.cls != A64_GP || !a64_same_width(a, &rd, &rm)) {
      return a->failed ? 0 : a64_fail(a, "`%s` is not a shift register", ops[2]);
    }
    return a64_emit(a, 0x1AC02000u | a64_sf(&rd) | ((uint32_t)rm.num << 16) |
                           (op2 << 10) | ((uint32_t)rn.num << 5) | (uint32_t)rd.num);
  }
  if (!a64_imm(a, ops[2], &amount)) return 0;
  if (amount < 0 || amount >= width) return a64_fail(a, "shift %lld out of range", (long long)amount);
  switch (op2) {
  case 0:
    return a64_bitfield(a, 2, &rd, &rn, (width - amount) % width, width - 1 - amount);
  case 1:
    return a64_bitfield(a, 2, &rd, &rn, amount, width - 1);
  case 2:
    return a64_bitfield(a, 0, &rd, &rn, amount, width - 1);
  default:
    return a64_emit(a, 0x13800000u | a64_sf(&rd) | ((uint32_t)rd.is64 << 22) |
                           ((uint32_t)rn.num << 16) | ((uint32_t)amount << 10) |
                           ((uint32_t)rn.num << 5) | (uint32_t)rd.num);
  }
}

static int a64_extend_alias(A64 *a, const char *m, char **ops, int count) {
  A64Reg rd, rn;
  int bits = m[3] == 'b' ? 7 : m[3] == 'h' ? 15 : 31;
  if (count != 2 || !a64_gp(a, ops[0], &rd) || !a64_gp(a, ops[1], &rn)) {
    return a->failed ? 0 : a64_fail(a, "%s expects two registers", m);
  }
  if (rn.is64) return a64_fail(a, "%s reads a w register", m);
  if (m[0] == 'u') {
    if (rd.is64) return a64_fail(a, "%s writes a w register", m);
    return a64_bitfield(a, 2, &rd, &rn, 0, bits);
  }
  if (bits == 31 && !rd.is64) return a64_fail(a, "sxtw writes an x register");
  rn.is64 = rd.is64;
  return a64_bitfield(a, 0, &rd, &rn, 0, bits);
}

static int a64_bitfield_move(A64 *a, const char *m, char **ops, int count) {
  A64Reg rd, rn;
  int64_t r = 0, s = 0;
  if (count != 4 || !a64_gp(a, ops[0], &rd) || !a64_gp(a, ops[1], &rn) ||
      !a64_imm(a, ops[2], &r) || !a64_imm(a, ops[3], &s)) {
    return a->failed ? 0 : a64_fail(a, "%s expects two registers and two positions", m);
  }
  return a64_bitfield(a, m[0] == 's' ? 0u : m[0] == 'b' ? 1u : 2u, &rd, &rn, r, s);
}

static int a64_extr(A64 *a, char **ops, int count) {
  A64Reg rd, rn, rm;
  int64_t lsb = 0;
  if (count != 4 || !a64_gp(a, ops[0], &rd) || !a64_gp(a, ops[1], &rn) ||
      !a64_gp(a, ops[2], &rm) || !a64_imm(a, ops[3], &lsb)) {
    return a->failed ? 0 : a64_fail(a, "extr expects three registers and a position");
  }
  if (!a64_same_width(a, &rd, &rn) || !a64_same_width(a, &rd, &rm)) return 0;
  if (lsb < 0 || lsb >= (rd.is64 ? 64 : 32)) return a64_fail(a, "extr position out of range");
  return a64_emit(a, 0x13800000u | a64_sf(&rd) | ((uint32_t)rd.is64 << 22) |
                         ((uint32_t)rm.num << 16) | ((uint32_t)lsb << 10) |
                         ((uint32_t)rn.num << 5) | (uint32_t)rd.num);
}

static int a64_bfc(A64 *a, char **ops, int count) {
  A64Reg rd, rn;
  int64_t lsb = 0, width_bits = 0;
  int width;
  if (count != 3 || !a64_gp(a, ops[0], &rd) || !a64_imm(a, ops[1], &lsb) ||
      !a64_imm(a, ops[2], &width_bits)) {
    return a->failed ? 0 : a64_fail(a, "bfc expects a register, a position and a width");
  }
  rn = rd;
  rn.num = 31;
  width = rd.is64 ? 64 : 32;
  if (lsb < 0 || width_bits < 1 || lsb + width_bits > width) {
    return a64_fail(a, "bitfield out of range");
  }
  return a64_bitfield(a, 1, &rd, &rn, (width - lsb) % width, width_bits - 1);
}

static int a64_bitfield_field(A64 *a, const char *m, char **ops, int count) {
  static const struct {
    const char *name;
    uint32_t opc;
    int insert;
  } fields[] = {{"ubfx", 2, 0},  {"sbfx", 0, 0},  {"bfxil", 1, 0},
                {"ubfiz", 2, 1}, {"sbfiz", 0, 1}, {"bfi", 1, 1}};
  A64Reg rd, rn;
  int64_t lsb = 0, width_bits = 0;
  int width;
  size_t i;
  for (i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
    if (strcmp(m, fields[i].name) == 0) break;
  }
  if (i == sizeof(fields) / sizeof(fields[0])) return -1;
  if (count != 4 || !a64_gp(a, ops[0], &rd) || !a64_gp(a, ops[1], &rn) ||
      !a64_imm(a, ops[2], &lsb) || !a64_imm(a, ops[3], &width_bits)) {
    return a->failed ? 0 : a64_fail(a, "%s expects two registers, a position and a width", m);
  }
  width = rd.is64 ? 64 : 32;
  if (lsb < 0 || width_bits < 1 || lsb + width_bits > width) {
    return a64_fail(a, "bitfield out of range");
  }
  if (fields[i].insert) {
    return a64_bitfield(a, fields[i].opc, &rd, &rn, (width - lsb) % width, width_bits - 1);
  }
  return a64_bitfield(a, fields[i].opc, &rd, &rn, lsb, lsb + width_bits - 1);
}

static int a64_bitfield_alias(A64 *a, const char *m, char **ops, int count) {
  static const char *const extends[] = {"sxtb", "sxth", "sxtw", "uxtb", "uxth", NULL};
  static const char *const moves[] = {"sbfm", "bfm", "ubfm", NULL};
  if (a64_one_of(m, extends)) return a64_extend_alias(a, m, ops, count);
  if (a64_one_of(m, moves)) return a64_bitfield_move(a, m, ops, count);
  if (strcmp(m, "extr") == 0) return a64_extr(a, ops, count);
  if (strcmp(m, "bfc") == 0) return a64_bfc(a, ops, count);
  return a64_bitfield_field(a, m, ops, count);
}

static int a64_select(A64 *a, const char *m, char **ops, int count) {
  static const struct {
    const char *name;
    uint32_t base;
  } select[] = {{"csel", 0x1A800000u}, {"csinc", 0x1A800400u},
                {"csinv", 0x5A800000u}, {"csneg", 0x5A800400u}};
  A64Reg rd, rn, rm;
  int cond = 0;
  size_t i;
  for (i = 0; i < 4; i++) {
    if (strcmp(m, select[i].name) != 0) continue;
    if (count != 4 || !a64_gp(a, ops[0], &rd) || !a64_gp(a, ops[1], &rn) ||
        !a64_gp(a, ops[2], &rm) || !a64_cond(ops[3], &cond)) {
      return a->failed ? 0 : a64_fail(a, "%s expects three registers and a condition", m);
    }
    if (!a64_same_width(a, &rd, &rn) || !a64_same_width(a, &rd, &rm)) return 0;
    return a64_emit(a, select[i].base | a64_sf(&rd) | ((uint32_t)rm.num << 16) |
                           ((uint32_t)cond << 12) | ((uint32_t)rn.num << 5) |
                           (uint32_t)rd.num);
  }
  return -1;
}

static int a64_cset(A64 *a, const char *m, char **ops, int count) {
  A64Reg rd;
  int cond = 0;
  if (count != 2 || !a64_gp(a, ops[0], &rd) || !a64_cond(ops[1], &cond)) {
    return a->failed ? 0 : a64_fail(a, "%s expects a register and a condition", m);
  }
  if (cond >= 14) return a64_fail(a, "%s cannot use al or nv", m);
  return a64_emit(a, (m[4] == 'm' ? 0x5A800000u : 0x1A800400u) | a64_sf(&rd) |
                         (31u << 16) | ((uint32_t)(cond ^ 1) << 12) | (31u << 5) |
                         (uint32_t)rd.num);
}

static int a64_cinc(A64 *a, const char *m, char **ops, int count) {
  A64Reg rd, rn;
  int cond = 0;
  uint32_t base = strcmp(m, "cinc") == 0 ? 0x1A800400u
                  : m[3] == 'v' ? 0x5A800000u : 0x5A800400u;
  if (count != 3 || !a64_gp(a, ops[0], &rd) || !a64_gp(a, ops[1], &rn) ||
      !a64_cond(ops[2], &cond)) {
    return a->failed ? 0 : a64_fail(a, "%s expects two registers and a condition", m);
  }
  if (cond >= 14) return a64_fail(a, "%s cannot use al or nv", m);
  if (!a64_same_width(a, &rd, &rn)) return 0;
  return a64_emit(a, base | a64_sf(&rd) | ((uint32_t)rn.num << 16) |
                         ((uint32_t)(cond ^ 1) << 12) | ((uint32_t)rn.num << 5) |
                         (uint32_t)rd.num);
}

static int a64_ccmp(A64 *a, const char *m, char **ops, int count) {
  A64Reg rn, rm;
  int cond = 0;
  int64_t nzcv = 0;
  int64_t imm = 0;
  uint32_t base = m[3] == 'p' ? 0x7A400000u : 0x3A400000u;
  if (count != 4 || !a64_gp(a, ops[0], &rn) || !a64_imm(a, ops[2], &nzcv) ||
      !a64_cond(ops[3], &cond)) {
    return a->failed ? 0 : a64_fail(a, "%s expects a register, an operand, flags and a condition", m);
  }
  if (nzcv < 0 || nzcv > 15) return a64_fail(a, "flags are 0 to 15");
  if (a64_parse_reg(ops[1], &rm)) {
    if (rm.cls != A64_GP || !a64_same_width(a, &rn, &rm)) {
      return a->failed ? 0 : a64_fail(a, "`%s` is not a register to compare", ops[1]);
    }
    return a64_emit(a, base | a64_sf(&rn) | ((uint32_t)rm.num << 16) |
                           ((uint32_t)cond << 12) | ((uint32_t)rn.num << 5) |
                           (uint32_t)nzcv);
  }
  if (!a64_imm(a, ops[1], &imm)) return 0;
  if (imm < 0 || imm > 31) return a64_fail(a, "%s immediate is 0 to 31", m);
  return a64_emit(a, base | 0x800u | a64_sf(&rn) | ((uint32_t)imm << 16) |
                         ((uint32_t)cond << 12) | ((uint32_t)rn.num << 5) | (uint32_t)nzcv);
}

static int a64_conditional(A64 *a, const char *m, char **ops, int count) {
  static const char *const sets[] = {"cset", "csetm", NULL};
  static const char *const increments[] = {"cinc", "cinv", "cneg", NULL};
  static const char *const compares[] = {"ccmp", "ccmn", NULL};
  int handled;
  if ((handled = a64_select(a, m, ops, count)) >= 0) return handled;
  if (a64_one_of(m, sets)) return a64_cset(a, m, ops, count);
  if (a64_one_of(m, increments)) return a64_cinc(a, m, ops, count);
  if (a64_one_of(m, compares)) return a64_ccmp(a, m, ops, count);
  return -1;
}

static int a64_add_lo12(A64 *a, const char *m, const A64Reg *rd, const A64Reg *rn,
                        const A64Sym *sym, int count) {
  size_t local = 0;
  int found;
  if (m[0] != 'a' || m[3] == 's' || count != 3) {
    return a64_fail(a, "a page offset goes in add");
  }
  found = a64_find_label(a, sym->name, &local);
  if (!a64_fixup(a, ARM64_ASM_FIXUP_ADD_LO12, sym, found, found ? (int64_t)local : 0, 0)) {
    return 0;
  }
  return a64_add_imm_word(a, 0, 0, rd, rn, 0, 0);
}

static int a64_add_sub(A64 *a, const char *m, char **ops, int count) {
  A64Reg rd, rn;
  A64Sym sym;
  if (count < 3) return a64_fail(a, "%s expects three operands", m);
  if (!a64_gp_or_sp(a, ops[0], &rd) || !a64_gp_or_sp(a, ops[1], &rn)) return 0;
  if (a64_parse_lo12(ops[2], &sym)) return a64_add_lo12(a, m, &rd, &rn, &sym, count);
  return a64_addsub(a, m[0] == 's', m[3] == 's', &rd, &rn, ops + 2, count - 2);
}

static int a64_compare(A64 *a, const char *m, char **ops, int count) {
  A64Reg rd, rn;
  if (count < 2 || !a64_gp_or_sp(a, ops[0], &rn)) {
    return a->failed ? 0 : a64_fail(a, "%s expects two operands", m);
  }
  rd = rn;
  rd.cls = A64_GP;
  rd.num = 31;
  return a64_addsub(a, m[2] == 'p', 1, &rd, &rn, ops + 1, count - 1);
}

static int a64_negate(A64 *a, const char *m, char **ops, int count) {
  A64Reg rd, rm;
  int type = 0;
  int64_t amount = 0;
  if (count < 2 || !a64_gp(a, ops[0], &rd) || !a64_gp(a, ops[1], &rm)) {
    return a->failed ? 0 : a64_fail(a, "%s expects two registers", m);
  }
  if (!a64_same_width(a, &rd, &rm)) return 0;
  if (count > 2 && (!a64_shift_name(ops[2], &type, &amount) || type == 3)) {
    return a64_fail(a, "`%s` is not a shift", ops[2]);
  }
  return a64_emit(a, 0x4B0003E0u | a64_sf(&rd) | ((uint32_t)(m[3] == 's') << 29) |
                         ((uint32_t)type << 22) | ((uint32_t)rm.num << 16) |
                         ((uint32_t)amount << 10) | (uint32_t)rd.num);
}

static int a64_arithmetic(A64 *a, const char *m, char **ops, int count) {
  static const char *const add_sub[] = {"add", "adds", "sub", "subs", NULL};
  static const char *const compares[] = {"cmp", "cmn", NULL};
  static const char *const negates[] = {"neg", "negs", NULL};
  if (a64_one_of(m, add_sub)) return a64_add_sub(a, m, ops, count);
  if (a64_one_of(m, compares)) return a64_compare(a, m, ops, count);
  if (a64_one_of(m, negates)) return a64_negate(a, m, ops, count);
  return -1;
}

static int a64_logical_op(A64 *a, const char *m, char **ops, int count) {
  static const char *const inverted[] = {"bic", "orn", "eon", "bics", NULL};
  A64Reg rd, rn;
  int opc = m[0] == 'a' ? (m[3] == 's' ? 3 : 0)
            : m[0] == 'o' ? 1
            : m[0] == 'e' ? 2
            : (m[3] == 's' ? 3 : 0);
  if (count < 3 || !a64_gp_or_sp(a, ops[0], &rd) || !a64_gp(a, ops[1], &rn)) {
    return a->failed ? 0 : a64_fail(a, "%s expects three operands", m);
  }
  return a64_logical(a, opc, a64_one_of(m, inverted), &rd, &rn, ops + 2, count - 2);
}

static int a64_tst(A64 *a, char **ops, int count) {
  A64Reg rd, rn;
  if (count < 2 || !a64_gp(a, ops[0], &rn)) {
    return a->failed ? 0 : a64_fail(a, "tst expects two operands");
  }
  rd = rn;
  rd.num = 31;
  return a64_logical(a, 3, 0, &rd, &rn, ops + 1, count - 1);
}

static int a64_mvn(A64 *a, char **ops, int count) {
  A64Reg rd, rn, rm;
  if (count < 2 || !a64_gp(a, ops[0], &rd)) {
    return a->failed ? 0 : a64_fail(a, "mvn expects two operands");
  }
  rn = rd;
  rn.num = 31;
  if (!a64_parse_reg(ops[1], &rm)) return a64_fail(a, "mvn takes a register");
  return a64_logical(a, 1, 1, &rd, &rn, ops + 1, count - 1);
}

static int a64_logic_group(A64 *a, const char *m, char **ops, int count) {
  static const char *const logical[] = {"and", "orr", "eor", "ands", "bic",
                                        "orn", "eon", "bics", NULL};
  if (a64_one_of(m, logical)) return a64_logical_op(a, m, ops, count);
  if (strcmp(m, "tst") == 0) return a64_tst(a, ops, count);
  if (strcmp(m, "mvn") == 0) return a64_mvn(a, ops, count);
  return -1;
}

static int a64_mov(A64 *a, char **ops, int count) {
  A64Reg rd, rn;
  int64_t value = 0;
  if (count != 2) return a64_fail(a, "mov expects two operands");
  if (!a64_parse_reg(ops[0], &rd)) return a64_fail(a, "`%s` is not a register", ops[0]);
  if (rd.cls == A64_FP) return a64_fail(a, "move a floating-point register with fmov");
  if (a64_parse_int(ops[1], &value)) return a64_mov_imm(a, &rd, value);
  if (!a64_gp_or_sp(a, ops[1], &rn) || !a64_same_width(a, &rd, &rn)) return 0;
  if (rd.cls == A64_SPREG || rn.cls == A64_SPREG) {
    return a64_add_imm_word(a, 0, 0, &rd, &rn, 0, 0);
  }
  return a64_emit(a, 0x2A0003E0u | a64_sf(&rd) | ((uint32_t)rn.num << 16) | (uint32_t)rd.num);
}

static int a64_mov_wide_op(A64 *a, const char *m, char **ops, int count) {
  A64Reg rd;
  int64_t value = 0;
  int64_t shift = 0;
  int type = 0;
  if (count < 2 || !a64_gp(a, ops[0], &rd) || !a64_imm(a, ops[1], &value)) {
    return a->failed ? 0 : a64_fail(a, "%s expects a register and an immediate", m);
  }
  if (count > 2 && (!a64_shift_name(ops[2], &type, &shift) || type != 0)) {
    return a64_fail(a, "%s shifts with lsl", m);
  }
  return a64_move_wide(a, m[3] == 'z' ? 0x52800000u : m[3] == 'n' ? 0x12800000u : 0x72800000u,
                       &rd, value, (int)shift);
}

static int a64_moves(A64 *a, const char *m, char **ops, int count) {
  static const char *const wide[] = {"movz", "movn", "movk", NULL};
  if (strcmp(m, "mov") == 0) return a64_mov(a, ops, count);
  if (a64_one_of(m, wide)) return a64_mov_wide_op(a, m, ops, count);
  return -1;
}

static int a64_fixed_three(A64 *a, const char *m, char **ops, int count) {
  static const struct {
    const char *name;
    uint32_t word;
    int operands;
  } three[] = {{"lslv", 0x1AC02000u, 3}, {"lsrv", 0x1AC02400u, 3},
               {"asrv", 0x1AC02800u, 3}, {"rorv", 0x1AC02C00u, 3},
               {"mul", 0x1B007C00u, 3},  {"mneg", 0x1B00FC00u, 3},
               {"madd", 0x1B000000u, 4}, {"msub", 0x1B008000u, 4},
               {"sdiv", 0x1AC00C00u, 3}, {"udiv", 0x1AC00800u, 3},
               {"adc", 0x1A000000u, 3},  {"adcs", 0x3A000000u, 3},
               {"sbc", 0x5A000000u, 3},  {"sbcs", 0x7A000000u, 3}};
  static const struct {
    const char *name;
    uint32_t word;
    int accumulate;
  } long_multiply[] = {{"smull", 0x9B207C00u, 0},  {"umull", 0x9BA07C00u, 0},
                       {"smnegl", 0x9B20FC00u, 0}, {"umnegl", 0x9BA0FC00u, 0},
                       {"smaddl", 0x9B200000u, 1}, {"umaddl", 0x9BA00000u, 1},
                       {"smsubl", 0x9B208000u, 1}, {"umsubl", 0x9BA08000u, 1}};
  size_t i;
  for (i = 0; i < sizeof(three) / sizeof(three[0]); i++) {
    if (strcmp(m, three[i].name) == 0) {
      return a64_three(a, three[i].word, ops, count, three[i].operands);
    }
  }
  for (i = 0; i < sizeof(long_multiply) / sizeof(long_multiply[0]); i++) {
    if (strcmp(m, long_multiply[i].name) == 0) {
      return a64_long_multiply(a, long_multiply[i].word, ops, count,
                               long_multiply[i].accumulate);
    }
  }
  return -1;
}

static int a64_ngc(A64 *a, const char *m, char **ops, int count) {
  A64Reg rd, rm;
  if (count != 2 || !a64_gp(a, ops[0], &rd) || !a64_gp(a, ops[1], &rm) ||
      !a64_same_width(a, &rd, &rm)) {
    return a->failed ? 0 : a64_fail(a, "%s expects two registers", m);
  }
  return a64_emit(a, (m[3] == 's' ? 0x7A0003E0u : 0x5A0003E0u) | a64_sf(&rd) |
                         ((uint32_t)rm.num << 16) | (uint32_t)rd.num);
}

static int a64_multiply_high(A64 *a, const char *m, char **ops, int count) {
  A64Reg rd, rn, rm;
  if (count != 3 || !a64_gp(a, ops[0], &rd) || !a64_gp(a, ops[1], &rn) ||
      !a64_gp(a, ops[2], &rm)) {
    return a->failed ? 0 : a64_fail(a, "%s expects three registers", m);
  }
  if (!rd.is64 || !rn.is64 || !rm.is64) return a64_fail(a, "%s takes x registers", m);
  return a64_emit(a, (m[0] == 's' ? 0x9B407C00u : 0x9BC07C00u) | ((uint32_t)rm.num << 16) |
                         ((uint32_t)rn.num << 5) | (uint32_t)rd.num);
}

static int a64_bit_reverse(A64 *a, const char *m, char **ops, int count) {
  static const struct {
    const char *name;
    uint32_t opcode;
    int x_only;
  } ops_table[] = {{"rbit", 0, 0},  {"rev16", 1, 0}, {"rev32", 2, 1},
                   {"rev", 3, 0},   {"rev64", 3, 1}, {"clz", 4, 0},
                   {"cls", 5, 0}};
  A64Reg rd, rn;
  uint32_t opcode;
  size_t i;
  for (i = 0; i < sizeof(ops_table) / sizeof(ops_table[0]); i++) {
    if (strcmp(m, ops_table[i].name) == 0) break;
  }
  if (i == sizeof(ops_table) / sizeof(ops_table[0])) return -1;
  if (count != 2 || !a64_gp(a, ops[0], &rd) || !a64_gp(a, ops[1], &rn) ||
      !a64_same_width(a, &rd, &rn)) {
    return a->failed ? 0 : a64_fail(a, "%s expects two registers", m);
  }
  opcode = ops_table[i].opcode;
  if (strcmp(m, "rev") == 0 && !rd.is64) opcode = 2;
  if (ops_table[i].x_only && !rd.is64) return a64_fail(a, "%s takes x registers", m);
  return a64_emit(a, 0x5AC00000u | a64_sf(&rd) | (opcode << 10) | ((uint32_t)rn.num << 5) |
                         (uint32_t)rd.num);
}

static int a64_data_processing(A64 *a, const char *m, char **ops, int count) {
  static const char *const shifts[] = {"lsl", "lsr", "asr", "ror", NULL};
  static const char *const negate_carry[] = {"ngc", "ngcs", NULL};
  static const char *const multiply_high[] = {"smulh", "umulh", NULL};
  int handled;
  if (a64_one_of(m, shifts)) return a64_shift_alias(a, m, ops, count);
  if ((handled = a64_fixed_three(a, m, ops, count)) >= 0) return handled;
  if (a64_one_of(m, negate_carry)) return a64_ngc(a, m, ops, count);
  if (a64_one_of(m, multiply_high)) return a64_multiply_high(a, m, ops, count);
  return a64_bit_reverse(a, m, ops, count);
}

static int a64_compare_branch(A64 *a, const char *m, char **ops, int count) {
  A64Reg rd;
  if (count != 2 || !a64_gp(a, ops[0], &rd)) {
    return a->failed ? 0 : a64_fail(a, "%s expects a register and a target", m);
  }
  return a64_branch_word(a, (m[2] == 'n' ? 0x35000000u : 0x34000000u) | a64_sf(&rd) |
                                (uint32_t)rd.num,
                         19, 5, ops[1], 0, 0);
}

static int a64_test_branch(A64 *a, const char *m, char **ops, int count) {
  A64Reg rd;
  int64_t bit = 0;
  if (count != 3 || !a64_gp(a, ops[0], &rd) || !a64_imm(a, ops[1], &bit)) {
    return a->failed ? 0 : a64_fail(a, "%s expects a register, a bit and a target", m);
  }
  if (bit < 0 || bit >= (rd.is64 ? 64 : 32)) {
    return a64_fail(a, "bit %lld out of range", (long long)bit);
  }
  return a64_branch_word(a, (m[2] == 'n' ? 0x37000000u : 0x36000000u) |
                                ((uint32_t)(bit >> 5) << 31) |
                                ((uint32_t)(bit & 31) << 19) | (uint32_t)rd.num,
                         14, 5, ops[2], 0, 0);
}

static int a64_register_branch(A64 *a, const char *m, char **ops, int count) {
  A64Reg rn;
  uint32_t base = m[0] == 'r' ? 0xD65F0000u : m[1] == 'l' ? 0xD63F0000u : 0xD61F0000u;
  rn.num = 30;
  if (count > 1 || (count == 0 && m[0] != 'r')) return a64_fail(a, "%s expects one register", m);
  if (count == 1 && (!a64_gp(a, ops[0], &rn) || !rn.is64)) {
    return a->failed ? 0 : a64_fail(a, "%s takes an x register", m);
  }
  return a64_emit(a, base | ((uint32_t)rn.num << 5));
}

static int a64_conditional_branch(A64 *a, const char *m, char **ops, int count) {
  int cond = 0;
  if (!a64_cond(m + 2, &cond)) return a64_fail(a, "unknown condition `%s`", m + 2);
  if (count != 1) return a64_fail(a, "%s expects a target", m);
  return a64_branch_word(a, 0x54000000u | (uint32_t)cond, 19, 5, ops[0], 0, 0);
}

static int a64_branches(A64 *a, const char *m, char **ops, int count) {
  static const char *const direct[] = {"b", "bl", NULL};
  static const char *const compare[] = {"cbz", "cbnz", NULL};
  static const char *const test[] = {"tbz", "tbnz", NULL};
  static const char *const indirect[] = {"br", "blr", "ret", NULL};
  if (a64_one_of(m, direct)) {
    if (count != 1) return a64_fail(a, "%s expects a target", m);
    return a64_branch_word(a, m[1] ? 0x94000000u : 0x14000000u, 26, 0, ops[0], 1,
                           m[1] != '\0');
  }
  if (m[0] == 'b' && m[1] == '.') return a64_conditional_branch(a, m, ops, count);
  if (a64_one_of(m, compare)) return a64_compare_branch(a, m, ops, count);
  if (a64_one_of(m, test)) return a64_test_branch(a, m, ops, count);
  if (a64_one_of(m, indirect)) return a64_register_branch(a, m, ops, count);
  return -1;
}

static int a64_memory(A64 *a, const char *m, char **ops, int count) {
  static const char *const addresses[] = {"adr", "adrp", NULL};
  static const char *const pairs[] = {"ldp", "stp", "ldpsw", "ldnp", "stnp", NULL};
  int handled;
  if (a64_one_of(m, addresses)) return a64_adr(a, m[3] == 'p', ops, count);
  if (a64_one_of(m, pairs)) return a64_pair(a, m, ops, count);
  if ((handled = a64_exclusive(a, m, ops, count)) >= 0) return handled;
  if (strncmp(m, "ldr", 3) == 0 || strncmp(m, "str", 3) == 0 ||
      strncmp(m, "ldur", 4) == 0 || strncmp(m, "stur", 4) == 0) {
    return a64_load_store(a, m, ops, count);
  }
  return a64_atomic(a, m, ops, count);
}

static int a64_instruction(A64 *a, const char *m, char **ops, int count,
                           const char *raw) {
  int (*const groups[])(A64 *, const char *, char **, int) = {
      a64_system,      a64_float,  a64_conditional,     a64_bitfield_alias,
      a64_arithmetic,  a64_logic_group, a64_moves, a64_data_processing,
      a64_branches,    a64_memory};
  size_t i;
  if (m[0] == '.') return a64_directive(a, m, ops, count, raw);
  for (i = 0; i < sizeof(groups) / sizeof(groups[0]); i++) {
    int handled = groups[i](a, m, ops, count);
    if (handled >= 0) return handled;
  }
  return a64_fail(a, "unknown instruction `%s`", m);
}

static void a64_strip_block_comments(char *text) {
  char *p = text;
  int quote = 0;
  while (*p) {
    if (quote) {
      if (*p == '\\' && p[1]) {
        p += 2;
        continue;
      }
      if (*p == '"') quote = 0;
      p++;
      continue;
    }
    if (*p == '"') {
      quote = 1;
      p++;
      continue;
    }
    if (p[0] == '/' && p[1] == '*') {
      while (*p && !(p[0] == '*' && p[1] == '/')) {
        if (*p != '\n') *p = ' ';
        p++;
      }
      if (*p) {
        p[0] = ' ';
        p[1] = ' ';
        p += 2;
      }
      continue;
    }
    p++;
  }
}

static void a64_strip_line_comment(char *line) {
  char *p = line;
  int quote = 0;
  for (; *p; p++) {
    if (quote) {
      if (*p == '\\' && p[1]) {
        p++;
        continue;
      }
      if (*p == '"') quote = 0;
      continue;
    }
    if (*p == '"') {
      quote = 1;
    } else if ((p[0] == '/' && p[1] == '/') || p[0] == ';') {
      *p = '\0';
      return;
    }
  }
}

static int a64_line(A64 *a, char *line) {
  char *p;
  char mnemonic[32];
  char *ops[A64_MAX_OPERANDS];
  int count;
  size_t length = 0;
  a64_strip_line_comment(line);
  a64_trim(line);
  for (;;) {
    char *q = line;
    if (isdigit((unsigned char)*q)) {
      while (isdigit((unsigned char)*q)) q++;
    } else if (a64_is_ident_start((unsigned char)*q)) {
      while (a64_is_ident((unsigned char)*q)) q++;
    } else {
      break;
    }
    {
      char *r = q;
      while (*r == ' ' || *r == '\t') r++;
      if (*r != ':') break;
      *q = '\0';
      if (!a64_define_label(a, line)) return 0;
      memmove(line, r + 1, strlen(r + 1) + 1);
      a64_trim(line);
    }
  }
  if (!*line) return 1;
  p = line;
  while (*p && !isspace((unsigned char)*p)) {
    if (length + 1 >= sizeof(mnemonic)) return a64_fail(a, "instruction name too long");
    mnemonic[length++] = (char)tolower((unsigned char)*p);
    p++;
  }
  mnemonic[length] = '\0';
  while (*p && isspace((unsigned char)*p)) p++;
  {
    char raw[A64_LINE_MAX];
    size_t raw_length = strlen(p);
    if (raw_length >= sizeof(raw)) return a64_fail(a, "line too long");
    memcpy(raw, p, raw_length + 1);
    count = a64_split(p, ops, A64_MAX_OPERANDS);
    if (count < 0) return a64_fail(a, "too many operands");
    return a64_instruction(a, mnemonic, ops, count, raw);
  }
}

static int a64_pass(A64 *a, const char *text) {
  const char *cursor = text;
  a->pc = 0;
  a->line = 0;
  while (*cursor && !a->failed) {
    const char *end = strchr(cursor, '\n');
    size_t length = end ? (size_t)(end - cursor) : strlen(cursor);
    char line[A64_LINE_MAX];
    a->line++;
    if (length >= sizeof(line)) return a64_fail(a, "line too long");
    memcpy(line, cursor, length);
    line[length] = '\0';
    if (!a64_line(a, line)) return 0;
    if (!end) break;
    cursor = end + 1;
  }
  return !a->failed;
}

int arm64_asm_assemble(const char *text, const Arm64AsmConfig *config,
                       Arm64AsmResult *result, char *error, size_t error_size,
                       int *error_line) {
  A64 a;
  char *copy;
  size_t length;
  int ok;
  if (!text || !result) return 0;
  memset(result, 0, sizeof(*result));
  memset(&a, 0, sizeof(a));
  a.config = config;
  a.error = error;
  a.error_size = error_size;
  if (error && error_size) error[0] = '\0';
  length = strlen(text);
  copy = (char *)malloc(length + 1);
  if (!copy) {
    if (error && error_size) snprintf(error, error_size, "out of memory");
    return 0;
  }
  memcpy(copy, text, length + 1);
  a64_strip_block_comments(copy);
  a.pass = 1;
  ok = a64_pass(&a, copy);
  if (ok) {
    size_t layout = a.pc;
    a.pass = 2;
    ok = a64_pass(&a, copy);
    if (ok && a.pc != layout) {
      ok = a64_fail(&a, "the block's layout changed between passes");
    }
  }
  free(copy);
  if (error_line) *error_line = ok ? 0 : a.line;
  free(a.labels);
  free(a.numerics);
  if (!ok) {
    size_t i;
    for (i = 0; i < a.fixup_count; i++) free(a.fixups[i].symbol);
    free(a.fixups);
    free(a.code);
    return 0;
  }
  result->code = a.code;
  result->size = a.pc;
  result->fixups = a.fixups;
  result->fixup_count = a.fixup_count;
  return 1;
}

void arm64_asm_result_destroy(Arm64AsmResult *result) {
  size_t i;
  if (!result) return;
  for (i = 0; i < result->fixup_count; i++) free(result->fixups[i].symbol);
  free(result->fixups);
  free(result->code);
  memset(result, 0, sizeof(*result));
}
