#include "isa/isa.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#define ISA_HOLES 16
#define ISA_SYMBOLS 4096

typedef struct {
  char name[ISA_NAME];
  int shift;
  char text[ISA_TEXT];
} Hole;

typedef struct {
  char name[ISA_NAME];
  int64_t value;
  int is_address;
} Symbol;

typedef struct {
  const IsaDesc *desc;
  Symbol *symbols;
  size_t symbol_count;
  uint64_t here;
  int final;
  int unknown;
  const char *path;
  size_t line;
  IsaError *error;
} Assembler;

static int asm_fail(Assembler *a, const char *format, ...) {
  va_list args;
  va_start(args, format);
  vsnprintf(a->error->message, sizeof(a->error->message), format, args);
  va_end(args);
  a->error->where.filename = a->path;
  a->error->where.line = a->line;
  a->error->where.column = 1;
  snprintf(a->error->code, sizeof(a->error->code), "N0110");
  return 0;
}

static const char *skip_space(const char *s) {
  while (*s == ' ' || *s == '\t') {
    s++;
  }
  return s;
}

static int parse_hole(const char *at, Hole *hole, const char **after) {
  size_t n = 0;
  memset(hole, 0, sizeof(*hole));
  if (*at != '{') {
    return 0;
  }
  at++;
  while (*at && (isalnum((unsigned char)*at) || *at == '_') &&
         n + 1 < sizeof(hole->name)) {
    hole->name[n++] = *at++;
  }
  hole->name[n] = '\0';
  if (at[0] == '>' && at[1] == '>') {
    char *stop = NULL;
    hole->shift = (int)strtol(at + 2, &stop, 10);
    at = stop;
  }
  if (*at != '}' || n == 0 || hole->shift < 0 || hole->shift > 63) {
    return 0;
  }
  *after = at + 1;
  return 1;
}

static int match_template(const char *template_text, const char *text,
                          Hole *holes, size_t *hole_count) {
  const char *t = template_text;
  const char *s = text;
  *hole_count = 0;
  for (;;) {
    t = skip_space(t);
    s = skip_space(s);
    if (!*t) {
      return *s == '\0';
    }
    if (*t == '{') {
      Hole hole;
      const char *after = NULL;
      const char *next;
      char stop;
      const char *k = s;
      int depth = 0;
      size_t length;
      if (!parse_hole(t, &hole, &after) || *hole_count >= ISA_HOLES) {
        return 0;
      }
      next = skip_space(after);
      stop = *next;
      while (*k) {
        if (depth == 0 && k > s && stop && *k == stop) {
          break;
        }
        if (*k == '(') {
          depth++;
        } else if (*k == ')') {
          depth--;
        } else if (*k == '\'' && k[1] && k[2] == '\'') {
          k += 2;
        }
        k++;
      }
      if (stop && *k != stop) {
        return 0;
      }
      length = (size_t)(k - s);
      while (length > 0 && (s[length - 1] == ' ' || s[length - 1] == '\t')) {
        length--;
      }
      if (length == 0 || length >= sizeof(hole.text)) {
        return 0;
      }
      memcpy(hole.text, s, length);
      hole.text[length] = '\0';
      holes[(*hole_count)++] = hole;
      t = after;
      s = k;
      continue;
    }
    if (*t != *s) {
      return 0;
    }
    t++;
    s++;
  }
}

typedef struct {
  const char *at;
  Assembler *a;
  int ok;
} Expr;

typedef struct {
  int64_t value;
  int weight;
} Value;

static Value expr_or(Expr *e);

static Symbol *find_symbol(Assembler *a, const char *name) {
  for (size_t i = 0; i < a->symbol_count; i++) {
    if (strcmp(a->symbols[i].name, name) == 0) {
      return &a->symbols[i];
    }
  }
  return NULL;
}

static Value expr_primary(Expr *e) {
  Value v = {0, 0};
  e->at = skip_space(e->at);
  if (*e->at == '(') {
    e->at++;
    v = expr_or(e);
    e->at = skip_space(e->at);
    if (*e->at != ')') {
      e->ok = 0;
      return v;
    }
    e->at++;
    return v;
  }
  if (*e->at == '-' || *e->at == '~' || *e->at == '+') {
    char op = *e->at++;
    v = expr_primary(e);
    if (op == '-') {
      v.value = (int64_t)(0 - (uint64_t)v.value);
      v.weight = -v.weight;
    } else if (op == '~') {
      v.value = ~v.value;
      v.weight = 0;
    }
    return v;
  }
  if (*e->at == '\'' && e->at[1] && e->at[2] == '\'') {
    v.value = (unsigned char)e->at[1];
    e->at += 3;
    return v;
  }
  if (isdigit((unsigned char)*e->at)) {
    char *stop = NULL;
    if (e->at[0] == '0' && (e->at[1] == 'b' || e->at[1] == 'B')) {
      v.value = (int64_t)strtoull(e->at + 2, &stop, 2);
    } else {
      v.value = (int64_t)strtoull(e->at, &stop, 0);
    }
    e->at = stop;
    return v;
  }
  if (*e->at == '.' && !isalnum((unsigned char)e->at[1]) && e->at[1] != '_') {
    e->at++;
    v.value = (int64_t)e->a->here;
    v.weight = 1;
    return v;
  }
  if (isalpha((unsigned char)*e->at) || *e->at == '_' || *e->at == '.') {
    char name[ISA_NAME];
    size_t n = 0;
    Symbol *symbol;
    while ((isalnum((unsigned char)*e->at) || *e->at == '_' || *e->at == '.') &&
           n + 1 < sizeof(name)) {
      name[n++] = *e->at++;
    }
    name[n] = '\0';
    symbol = find_symbol(e->a, name);
    if (!symbol) {
      e->a->unknown = 1;
      if (e->a->final) {
        e->ok = 0;
        asm_fail(e->a, "'%s' is not a label or a name set with .equ", name);
      }
      v.weight = 1;
      return v;
    }
    v.value = symbol->value;
    v.weight = symbol->is_address ? 1 : 0;
    return v;
  }
  e->ok = 0;
  return v;
}

static Value expr_mul(Expr *e) {
  Value l = expr_primary(e);
  for (;;) {
    char op;
    Value r;
    e->at = skip_space(e->at);
    op = *e->at;
    if (op != '*' && op != '/' && op != '%') {
      return l;
    }
    e->at++;
    r = expr_primary(e);
    if ((op == '/' || op == '%') && r.value == 0) {
      if (e->a->final) {
        e->ok = 0;
        asm_fail(e->a, "division by zero in an operand");
      }
      return l;
    }
    l.value = op == '*' ? (int64_t)((uint64_t)l.value * (uint64_t)r.value)
              : op == '/' ? l.value / r.value
                          : l.value % r.value;
    l.weight = 0;
  }
}

static Value expr_add(Expr *e) {
  Value l = expr_mul(e);
  for (;;) {
    char op;
    Value r;
    e->at = skip_space(e->at);
    op = *e->at;
    if (op != '+' && op != '-') {
      return l;
    }
    e->at++;
    r = expr_mul(e);
    if (op == '+') {
      l.value = (int64_t)((uint64_t)l.value + (uint64_t)r.value);
      l.weight += r.weight;
    } else {
      l.value = (int64_t)((uint64_t)l.value - (uint64_t)r.value);
      l.weight -= r.weight;
    }
  }
}

static Value expr_shift(Expr *e) {
  Value l = expr_add(e);
  for (;;) {
    Value r;
    int left;
    e->at = skip_space(e->at);
    if (!((e->at[0] == '<' && e->at[1] == '<') ||
          (e->at[0] == '>' && e->at[1] == '>'))) {
      return l;
    }
    left = e->at[0] == '<';
    e->at += 2;
    r = expr_add(e);
    if (r.value < 0 || r.value > 63) {
      e->ok = 0;
      return l;
    }
    l.value = left ? (int64_t)((uint64_t)l.value << r.value)
                   : l.value >> r.value;
    l.weight = 0;
  }
}

static Value expr_and(Expr *e) {
  Value l = expr_shift(e);
  for (;;) {
    Value r;
    e->at = skip_space(e->at);
    if (*e->at != '&') {
      return l;
    }
    e->at++;
    r = expr_shift(e);
    l.value &= r.value;
    l.weight = 0;
  }
}

static Value expr_xor(Expr *e) {
  Value l = expr_and(e);
  for (;;) {
    Value r;
    e->at = skip_space(e->at);
    if (*e->at != '^') {
      return l;
    }
    e->at++;
    r = expr_and(e);
    l.value ^= r.value;
    l.weight = 0;
  }
}

static Value expr_or(Expr *e) {
  Value l = expr_xor(e);
  for (;;) {
    Value r;
    e->at = skip_space(e->at);
    if (*e->at != '|') {
      return l;
    }
    e->at++;
    r = expr_xor(e);
    l.value |= r.value;
    l.weight = 0;
  }
}

static int evaluate(Assembler *a, const char *text, Value *out) {
  Expr e;
  e.at = text;
  e.a = a;
  e.ok = 1;
  *out = expr_or(&e);
  e.at = skip_space(e.at);
  if (!e.ok || *e.at) {
    if (a->error->message[0] == '\0') {
      asm_fail(a, "'%s' is not an expression the assembler reads", text);
    }
    return 0;
  }
  return 1;
}

static int operand_from_text(Assembler *a, const IsaInsn *insn, size_t index,
                             const char *text, int shift, int64_t *out) {
  const IsaOperand *op = &insn->operands[index];
  if (op->kind == ISA_OPERAND_REG) {
    int reg = isa_reg_index(a->desc, op->reg_class, text);
    if (reg < 0) {
      return asm_fail(a, "'%s' takes a %s register for '%s', and '%s' is not "
                         "one",
                      insn->name, op->type_name, op->name, text);
    }
    *out = reg;
    return 1;
  }
  if (op->kind == ISA_OPERAND_NAMED) {
    int which = isa_named_index(a->desc, op->named, text);
    if (which < 0) {
      Value v;
      if (!isdigit((unsigned char)text[0]) || !evaluate(a, text, &v)) {
        return asm_fail(a, "'%s' takes a %s for '%s', and '%s' is not one",
                        insn->name, op->type_name, op->name, text);
      }
      which = (int)v.value;
    }
    *out = which;
    return 1;
  }
  {
    Value v;
    if (!evaluate(a, text, &v)) {
      return 0;
    }
    if (op->kind == ISA_OPERAND_PCREL) {
      if (v.weight == 1) {
        *out = v.value;
      } else {
        *out = (int64_t)(a->here + ((uint64_t)v.value << shift));
      }
      return 1;
    }
    *out = (int64_t)((uint64_t)v.value << shift);
    if (op->is_signed && op->value_bits == op->type_bits &&
        op->value_bits < 64 && *out > isa_operand_max(op) &&
        (uint64_t)*out < (1ull << op->value_bits)) {
      *out = (int64_t)((uint64_t)*out - (1ull << op->value_bits));
    }
    return 1;
  }
}

typedef struct {
  char mnemonic[ISA_NAME];
  char items[ISA_MAX_OPERANDS][ISA_TEXT];
  size_t count;
} Means;

static int split_means(const char *text, Means *m) {
  size_t n = 0;
  const char *at = skip_space(text);
  memset(m, 0, sizeof(*m));
  while (*at && *at != ' ' && *at != '\t' && n + 1 < sizeof(m->mnemonic)) {
    m->mnemonic[n++] = *at++;
  }
  m->mnemonic[n] = '\0';
  at = skip_space(at);
  while (*at) {
    size_t k = 0;
    if (m->count >= ISA_MAX_OPERANDS) {
      return 0;
    }
    while (*at && *at != ',' && k + 1 < ISA_TEXT) {
      m->items[m->count][k++] = *at++;
    }
    while (k > 0 && (m->items[m->count][k - 1] == ' ' ||
                     m->items[m->count][k - 1] == '\t')) {
      k--;
    }
    m->items[m->count][k] = '\0';
    m->count++;
    if (*at == ',') {
      at = skip_space(at + 1);
    }
  }
  return n > 0;
}

static void split_form(const char *form, char *mnemonic, size_t size,
                       const char **rest) {
  size_t n = 0;
  const char *at = skip_space(form);
  while (*at && *at != ' ' && *at != '\t' && n + 1 < size) {
    mnemonic[n++] = *at++;
  }
  mnemonic[n] = '\0';
  *rest = skip_space(at);
}

static int format_operand(const IsaDesc *desc, const IsaOperand *op,
                          int64_t value, uint64_t address, int shift,
                          char *buffer, size_t size) {
  char reg[32];
  switch (op->kind) {
  case ISA_OPERAND_REG:
    return snprintf(buffer, size, "%s",
                    isa_reg_name(desc, op->reg_class, (int)value, reg,
                                 sizeof(reg)));
  case ISA_OPERAND_NAMED:
    if (value >= 0 && value < desc->named[op->named].count &&
        desc->named[op->named].names[value][0]) {
      return snprintf(buffer, size, "%s", desc->named[op->named].names[value]);
    }
    return snprintf(buffer, size, "%lld", (long long)value);
  case ISA_OPERAND_PCREL:
    return snprintf(buffer, size, "%lld",
                    (long long)((int64_t)((uint64_t)value - address) >> shift));
  default:
    if (op->is_signed) {
      return snprintf(buffer, size, "%lld", (long long)(value >> shift));
    }
    return snprintf(buffer, size, "%llu",
                    (unsigned long long)((uint64_t)value >> shift));
  }
}

static int render(const IsaDesc *desc, const IsaInsn *insn,
                  const int64_t *values, uint64_t address, const char *mnemonic,
                  const char *template_text, char *buffer, size_t size) {
  size_t used = 0;
  const char *t = template_text;
  int n = snprintf(buffer, size, "%s", mnemonic);
  if (n < 0 || (size_t)n >= size) {
    return -1;
  }
  used = (size_t)n;
  if (*skip_space(t)) {
    if (used + 1 >= size) {
      return -1;
    }
    buffer[used++] = ' ';
    buffer[used] = '\0';
  }
  t = skip_space(t);
  while (*t) {
    if (*t == '{') {
      Hole hole;
      const char *after = NULL;
      int index = -1;
      if (!parse_hole(t, &hole, &after)) {
        return -1;
      }
      for (size_t o = 0; o < insn->operand_count; o++) {
        if (strcmp(insn->operands[o].name, hole.name) == 0) {
          index = (int)o;
          break;
        }
      }
      if (index < 0) {
        return -1;
      }
      n = format_operand(desc, &insn->operands[index], values[index], address,
                         hole.shift, buffer + used, size - used);
      if (n < 0 || (size_t)n >= size - used) {
        return -1;
      }
      used += (size_t)n;
      t = after;
      continue;
    }
    if (used + 1 >= size) {
      return -1;
    }
    buffer[used++] = *t++;
    buffer[used] = '\0';
  }
  return (int)used;
}

static int constant_matches(const IsaDesc *desc, const IsaOperand *op,
                            const char *text, int64_t value) {
  if (op->kind == ISA_OPERAND_REG) {
    return isa_reg_index(desc, op->reg_class, text) == value;
  }
  if (op->kind == ISA_OPERAND_NAMED) {
    int which = isa_named_index(desc, op->named, text);
    if (which >= 0) {
      return which == value;
    }
  }
  {
    char *stop = NULL;
    long long v = strtoll(text, &stop, 0);
    return stop && !*stop && v == value;
  }
}

static int format_alias(const IsaDesc *desc, const IsaAlias *alias,
                        const IsaInsn *insn, const int64_t *values,
                        uint64_t address, char *buffer, size_t size) {
  Means means;
  char vars[ISA_MAX_OPERANDS][ISA_NAME];
  int var_operand[ISA_MAX_OPERANDS];
  size_t var_count = 0;
  char mnemonic[ISA_NAME];
  const char *rest = NULL;
  size_t used;
  int n;
  if (&desc->insns[alias->insn] != insn || !split_means(alias->means, &means) ||
      means.count != insn->operand_count) {
    return -1;
  }
  for (size_t k = 0; k < means.count; k++) {
    const char *item = means.items[k];
    if (item[0] == '{') {
      Hole hole;
      const char *after = NULL;
      int seen = -1;
      if (!parse_hole(item, &hole, &after) || *after) {
        return -1;
      }
      for (size_t v = 0; v < var_count; v++) {
        if (strcmp(vars[v], hole.name) == 0) {
          seen = (int)v;
        }
      }
      if (seen >= 0) {
        if (values[var_operand[seen]] != values[k]) {
          return -1;
        }
        continue;
      }
      snprintf(vars[var_count], ISA_NAME, "%s", hole.name);
      var_operand[var_count++] = (int)k;
      continue;
    }
    if (!constant_matches(desc, &insn->operands[k], item, values[k])) {
      return -1;
    }
  }
  split_form(alias->form, mnemonic, sizeof(mnemonic), &rest);
  n = snprintf(buffer, size, "%s%s", mnemonic, *rest ? " " : "");
  if (n < 0 || (size_t)n >= size) {
    return -1;
  }
  used = (size_t)n;
  while (*rest) {
    if (*rest == '{') {
      Hole hole;
      const char *after = NULL;
      int found = -1;
      if (!parse_hole(rest, &hole, &after)) {
        return -1;
      }
      for (size_t v = 0; v < var_count; v++) {
        if (strcmp(vars[v], hole.name) == 0) {
          found = var_operand[v];
        }
      }
      if (found < 0) {
        return -1;
      }
      n = format_operand(desc, &insn->operands[found], values[found], address,
                         hole.shift, buffer + used, size - used);
      if (n < 0 || (size_t)n >= size - used) {
        return -1;
      }
      used += (size_t)n;
      rest = after;
      continue;
    }
    if (used + 1 >= size) {
      return -1;
    }
    buffer[used++] = *rest++;
    buffer[used] = '\0';
  }
  return (int)used;
}

int isa_format(const IsaDesc *desc, const IsaInsn *insn, const int64_t *values,
               uint64_t address, int use_aliases, char *buffer, size_t size) {
  if (use_aliases) {
    for (size_t i = 0; i < desc->alias_count; i++) {
      int n = format_alias(desc, &desc->aliases[i], insn, values, address,
                           buffer, size);
      if (n >= 0) {
        return n;
      }
    }
  }
  return render(desc, insn, values, address, insn->name, insn->syntax, buffer,
                size);
}

static int image_reserve(IsaImage *image, size_t length) {
  if (length <= image->capacity) {
    return 1;
  }
  {
    size_t capacity = image->capacity ? image->capacity : 4096;
    unsigned char *grown;
    while (capacity < length) {
      capacity *= 2;
    }
    grown = realloc(image->bytes, capacity);
    if (!grown) {
      return 0;
    }
    memset(grown + image->capacity, 0, capacity - image->capacity);
    image->bytes = grown;
    image->capacity = capacity;
  }
  return 1;
}

static int emit(Assembler *a, IsaImage *image, const unsigned char *bytes,
                size_t count) {
  uint64_t offset;
  if (a->here < image->origin) {
    return asm_fail(a, "the assembler is at 0x%llx, below the image start "
                       "0x%llx",
                    (unsigned long long)a->here,
                    (unsigned long long)image->origin);
  }
  offset = a->here - image->origin;
  if (offset + count > (64ull << 20)) {
    return asm_fail(a, "the image would pass 64 MiB");
  }
  if (a->final) {
    if (!image_reserve(image, (size_t)(offset + count))) {
      return asm_fail(a, "out of memory");
    }
    memcpy(image->bytes + offset, bytes, count);
    if (offset + count > image->length) {
      image->length = (size_t)(offset + count);
    }
  }
  a->here += count;
  return 1;
}

static int define(Assembler *a, const char *name, int64_t value,
                  int is_address) {
  Symbol *symbol = find_symbol(a, name);
  if (symbol) {
    if (!a->final) {
      return asm_fail(a, "'%s' is defined twice", name);
    }
    symbol->value = value;
    return 1;
  }
  if (a->symbol_count >= ISA_SYMBOLS) {
    return asm_fail(a, "more than %d labels", ISA_SYMBOLS);
  }
  symbol = &a->symbols[a->symbol_count++];
  snprintf(symbol->name, sizeof(symbol->name), "%s", name);
  symbol->value = value;
  symbol->is_address = is_address;
  return 1;
}

static int try_insn(Assembler *a, const IsaInsn *insn, const char *operands,
                    int64_t *values) {
  Hole holes[ISA_HOLES];
  size_t count = 0;
  if (!match_template(insn->syntax, operands, holes, &count)) {
    return 0;
  }
  for (size_t o = 0; o < insn->operand_count; o++) {
    int found = 0;
    for (size_t h = 0; h < count; h++) {
      if (strcmp(holes[h].name, insn->operands[o].name) == 0) {
        if (!operand_from_text(a, insn, o, holes[h].text, holes[h].shift,
                               &values[o])) {
          return -1;
        }
        found = 1;
        break;
      }
    }
    if (!found) {
      values[o] = 0;
    }
  }
  return 1;
}

static int try_alias(Assembler *a, const IsaAlias *alias, const char *operands,
                     const IsaInsn **target, int64_t *values) {
  Hole holes[ISA_HOLES];
  size_t count = 0;
  Means means;
  char mnemonic[ISA_NAME];
  const char *rest = NULL;
  const IsaInsn *insn;
  split_form(alias->form, mnemonic, sizeof(mnemonic), &rest);
  if (!match_template(rest, operands, holes, &count)) {
    return 0;
  }
  if (!split_means(alias->means, &means)) {
    return asm_fail(a, "the alias '%s' means '%s', which is not an "
                       "instruction",
                    alias->form, alias->means);
  }
  insn = &a->desc->insns[alias->insn];
  if (insn->operand_count != means.count) {
    return asm_fail(a, "the alias '%s' means '%s', and the machine has no "
                       "such instruction with %zu operands",
                    alias->form, alias->means, means.count);
  }
  for (size_t k = 0; k < means.count; k++) {
    const char *item = means.items[k];
    if (item[0] == '{') {
      Hole want;
      const char *after = NULL;
      int found = 0;
      parse_hole(item, &want, &after);
      for (size_t h = 0; h < count; h++) {
        if (strcmp(holes[h].name, want.name) == 0) {
          if (!operand_from_text(a, insn, k, holes[h].text, holes[h].shift,
                                 &values[k])) {
            return -1;
          }
          found = 1;
          break;
        }
      }
      if (!found) {
        return asm_fail(a, "the alias '%s' uses '{%s}' in what it means and "
                           "not in its form",
                        alias->form, want.name);
      }
      continue;
    }
    if (insn->operands[k].kind == ISA_OPERAND_PCREL) {
      Value v;
      if (!evaluate(a, item, &v)) {
        return -1;
      }
      values[k] = (int64_t)(a->here + (uint64_t)v.value);
      continue;
    }
    if (!operand_from_text(a, insn, k, item, 0, &values[k])) {
      return -1;
    }
  }
  *target = insn;
  return 1;
}

static int assemble_instruction(Assembler *a, IsaImage *image,
                                const char *mnemonic, const char *operands) {
  const IsaInsn *insn = NULL;
  int64_t values[ISA_MAX_OPERANDS];
  unsigned char bytes[ISA_MAX_WORDS * 8];
  char error[256];
  int matched = 0;
  IsaError first;
  int failed = 0;
  memset(values, 0, sizeof(values));
  memset(&first, 0, sizeof(first));
  for (size_t i = 0; i < a->desc->insn_count && !matched; i++) {
    const IsaInsn *candidate = &a->desc->insns[i];
    int got;
    if (strcmp(candidate->name, mnemonic) != 0) {
      continue;
    }
    if (!insn) {
      insn = candidate;
    }
    a->error->message[0] = '\0';
    got = try_insn(a, candidate, operands, values);
    if (got > 0) {
      insn = candidate;
      matched = 1;
    } else if (got < 0 && !failed) {
      first = *a->error;
      failed = 1;
    }
  }
  if (!matched && failed) {
    *a->error = first;
    return 0;
  }
  a->error->message[0] = '\0';
  if (!matched) {
    for (size_t i = 0; i < a->desc->alias_count && !matched; i++) {
      char form_mnemonic[ISA_NAME];
      const char *rest = NULL;
      int got;
      split_form(a->desc->aliases[i].form, form_mnemonic,
                 sizeof(form_mnemonic), &rest);
      if (strcmp(form_mnemonic, mnemonic) != 0) {
        continue;
      }
      got = try_alias(a, &a->desc->aliases[i], operands, &insn, values);
      if (got < 0) {
        return 0;
      }
      matched = got;
    }
  }
  if (!matched) {
    if (insn) {
      return asm_fail(a, "'%s %s' does not match '%s %s'", mnemonic, operands,
                      insn->name, insn->syntax);
    }
    return asm_fail(a, "'%s' is not an instruction or alias of '%s'", mnemonic,
                    a->desc->name);
  }
  if (a->final) {
    if (!isa_encode(a->desc, insn, values, a->here, bytes, error,
                    sizeof(error))) {
      return asm_fail(a, "%s", error);
    }
  } else {
    memset(bytes, 0, sizeof(bytes));
  }
  return emit(a, image, bytes, insn->length);
}

static int parse_string(Assembler *a, const char *text, unsigned char *out,
                        size_t capacity, size_t *length) {
  const char *at = skip_space(text);
  *length = 0;
  if (*at != '"') {
    return asm_fail(a, "a string is written in double quotes");
  }
  at++;
  while (*at && *at != '"') {
    unsigned char c = (unsigned char)*at++;
    if (c == '\\') {
      char e = *at++;
      c = e == 'n'   ? '\n'
          : e == 't' ? '\t'
          : e == 'r' ? '\r'
          : e == '0' ? '\0'
                     : (unsigned char)e;
    }
    if (*length >= capacity) {
      return asm_fail(a, "a string is longer than %zu bytes", capacity);
    }
    out[(*length)++] = c;
  }
  if (*at != '"' || *skip_space(at + 1)) {
    return asm_fail(a, "a string ends with a double quote and nothing after");
  }
  return 1;
}

static int data_directive(Assembler *a, IsaImage *image, const char *args,
                          int width) {
  const char *at = args;
  while (*skip_space(at)) {
    char item[ISA_TEXT];
    size_t n = 0;
    int depth = 0;
    Value v;
    unsigned char bytes[8];
    at = skip_space(at);
    while (*at && !(depth == 0 && *at == ',') && n + 1 < sizeof(item)) {
      if (*at == '(') {
        depth++;
      } else if (*at == ')') {
        depth--;
      }
      item[n++] = *at++;
    }
    item[n] = '\0';
    if (*at == ',') {
      at++;
    }
    v.value = 0;
    if (a->final && !evaluate(a, item, &v)) {
      return 0;
    }
    for (int k = 0; k < width; k++) {
      int shift = a->desc->big_endian ? 8 * (width - 1 - k) : 8 * k;
      bytes[k] = (unsigned char)(((uint64_t)v.value >> shift) & 0xFF);
    }
    if (!emit(a, image, bytes, (size_t)width)) {
      return 0;
    }
  }
  return 1;
}

static int known_value(Assembler *a, const char *text, Value *v,
                       const char *what) {
  int was_final = a->final;
  a->unknown = 0;
  a->final = 1;
  if (!evaluate(a, text, v)) {
    a->final = was_final;
    return 0;
  }
  a->final = was_final;
  if (a->unknown) {
    return asm_fail(a, "%s needs a value known where it is written", what);
  }
  return 1;
}

static int directive(Assembler *a, IsaImage *image, const char *name,
                     const char *args) {
  Value v;
  if (strcmp(name, ".byte") == 0) {
    return data_directive(a, image, args, 1);
  }
  if (strcmp(name, ".half") == 0) {
    return data_directive(a, image, args, 2);
  }
  if (strcmp(name, ".word") == 0) {
    return data_directive(a, image, args, 4);
  }
  if (strcmp(name, ".dword") == 0) {
    return data_directive(a, image, args, 8);
  }
  if (strcmp(name, ".ascii") == 0 || strcmp(name, ".asciz") == 0) {
    unsigned char text[1024];
    size_t length = 0;
    if (!parse_string(a, args, text, sizeof(text) - 1, &length)) {
      return 0;
    }
    if (strcmp(name, ".asciz") == 0) {
      text[length++] = 0;
    }
    return emit(a, image, text, length);
  }
  if (strcmp(name, ".zero") == 0 || strcmp(name, ".space") == 0) {
    unsigned char zero[64];
    if (!known_value(a, args, &v, name)) {
      return 0;
    }
    if (v.value < 0 || v.value > (16 << 20)) {
      return asm_fail(a, "%s takes a count from 0 to 16 MiB", name);
    }
    memset(zero, 0, sizeof(zero));
    for (int64_t left = v.value; left > 0; left -= 64) {
      if (!emit(a, image, zero, (size_t)(left < 64 ? left : 64))) {
        return 0;
      }
    }
    return 1;
  }
  if (strcmp(name, ".align") == 0) {
    unsigned char zero[1] = {0};
    if (!known_value(a, args, &v, name)) {
      return 0;
    }
    if (v.value < 1 || (v.value & (v.value - 1)) != 0) {
      return asm_fail(a, ".align takes a power of two in bytes");
    }
    while (a->here % (uint64_t)v.value) {
      if (!emit(a, image, zero, 1)) {
        return 0;
      }
    }
    return 1;
  }
  if (strcmp(name, ".org") == 0) {
    unsigned char zero[1] = {0};
    if (!known_value(a, args, &v, name)) {
      return 0;
    }
    if ((uint64_t)v.value < a->here) {
      return asm_fail(a, ".org 0x%llx is behind the assembler at 0x%llx",
                      (unsigned long long)v.value,
                      (unsigned long long)a->here);
    }
    while (a->here < (uint64_t)v.value) {
      if (!emit(a, image, zero, 1)) {
        return 0;
      }
    }
    return 1;
  }
  if (strcmp(name, ".equ") == 0 || strcmp(name, ".set") == 0) {
    char symbol[ISA_NAME];
    const char *comma = strchr(args, ',');
    size_t n;
    if (!comma) {
      return asm_fail(a, "%s is `%s name, value`", name, name);
    }
    n = (size_t)(comma - args);
    while (n > 0 && (args[n - 1] == ' ' || args[n - 1] == '\t')) {
      n--;
    }
    if (n == 0 || n >= sizeof(symbol)) {
      return asm_fail(a, "%s is `%s name, value`", name, name);
    }
    memcpy(symbol, args, n);
    symbol[n] = '\0';
    if (!known_value(a, comma + 1, &v, name)) {
      return 0;
    }
    return define(a, symbol, v.value, v.weight == 1);
  }
  return asm_fail(a, "'%s' is not a directive; the assembler knows .byte, "
                     ".half, .word, .dword, .ascii, .asciz, .zero, .align, "
                     ".org and .equ",
                  name);
}

static int syntax_uses_hash(const IsaDesc *desc) {
  for (size_t i = 0; i < desc->insn_count; i++) {
    if (strchr(desc->insns[i].syntax, '#')) {
      return 1;
    }
  }
  for (size_t i = 0; i < desc->alias_count; i++) {
    if (strchr(desc->aliases[i].form, '#')) {
      return 1;
    }
  }
  return 0;
}

static void strip_comment(char *line, int hash_comments) {
  int quoted = 0;
  for (char *at = line; *at; at++) {
    if (*at == '"') {
      quoted = !quoted;
    }
    if (*at == '\'' && at[1] && at[2] == '\'') {
      at += 2;
      continue;
    }
    if (!quoted && ((hash_comments && *at == '#') || *at == ';' ||
                    (at[0] == '/' && at[1] == '/'))) {
      *at = '\0';
      return;
    }
  }
}

static int assemble_line(Assembler *a, IsaImage *image, char *line) {
  char *at;
  char *end;
  strip_comment(line, !syntax_uses_hash(a->desc));
  at = (char *)skip_space(line);
  for (;;) {
    char *colon = at;
    while (*colon && (isalnum((unsigned char)*colon) || *colon == '_' ||
                      *colon == '.')) {
      colon++;
    }
    if (colon > at && *colon == ':') {
      *colon = '\0';
      if (!define(a, at, (int64_t)a->here, 1)) {
        return 0;
      }
      at = (char *)skip_space(colon + 1);
      continue;
    }
    break;
  }
  end = at + strlen(at);
  while (end > at && isspace((unsigned char)end[-1])) {
    *--end = '\0';
  }
  if (!*at) {
    return 1;
  }
  {
    char mnemonic[ISA_NAME];
    size_t n = 0;
    while (*at && !isspace((unsigned char)*at) && n + 1 < sizeof(mnemonic)) {
      mnemonic[n++] = *at++;
    }
    mnemonic[n] = '\0';
    at = (char *)skip_space(at);
    if (mnemonic[0] == '.' && !isa_find(a->desc, mnemonic)) {
      return directive(a, image, mnemonic, at);
    }
    return assemble_instruction(a, image, mnemonic, at);
  }
}

static int run_pass(Assembler *a, IsaImage *image, const char *text,
                    uint64_t origin) {
  const char *at = text;
  a->here = origin;
  a->line = 0;
  while (*at) {
    char line[1024];
    size_t n = 0;
    a->line++;
    while (*at && *at != '\n') {
      if (*at != '\r' && n + 1 < sizeof(line)) {
        line[n++] = *at;
      }
      at++;
    }
    line[n] = '\0';
    if (*at == '\n') {
      at++;
    }
    if (!assemble_line(a, image, line)) {
      return 0;
    }
  }
  return 1;
}

int isa_assemble(const IsaDesc *desc, const char *path, const char *text,
                 uint64_t origin, IsaImage *image, IsaError *error) {
  Assembler a;
  memset(&a, 0, sizeof(a));
  memset(image, 0, sizeof(*image));
  memset(error, 0, sizeof(*error));
  image->origin = origin;
  a.desc = desc;
  a.path = path;
  a.error = error;
  a.symbols = calloc(ISA_SYMBOLS, sizeof(Symbol));
  if (!a.symbols) {
    snprintf(error->message, sizeof(error->message), "out of memory");
    return 0;
  }
  a.final = 0;
  if (!run_pass(&a, image, text, origin)) {
    free(a.symbols);
    return 0;
  }
  a.final = 1;
  if (!run_pass(&a, image, text, origin)) {
    free(a.symbols);
    return 0;
  }
  free(a.symbols);
  return 1;
}

void isa_image_free(IsaImage *image) {
  free(image->bytes);
  memset(image, 0, sizeof(*image));
}
