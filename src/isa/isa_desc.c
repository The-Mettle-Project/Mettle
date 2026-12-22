#include "isa/isa.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  const Program *program;
  IsaDesc *desc;
  IsaError *error;
} Reader;

static int fail(Reader *r, SourceLocation where, const char *code,
                const char *format, ...) {
  va_list args;
  va_start(args, format);
  vsnprintf(r->error->message, sizeof(r->error->message), format, args);
  va_end(args);
  r->error->where = where;
  snprintf(r->error->code, sizeof(r->error->code), "%s", code);
  return 0;
}

static int names_type(const char *type_name, const char *want) {
  size_t length;
  size_t want_length = strlen(want);
  if (!type_name) {
    return 0;
  }
  length = strlen(type_name);
  if (length == want_length && strcmp(type_name, want) == 0) {
    return 1;
  }
  return length > want_length + 1 &&
         strcmp(type_name + length - want_length, want) == 0 &&
         type_name[length - want_length - 1] == '_';
}

static const VarDeclaration *find_const(const Program *program,
                                        const char *name) {
  for (size_t i = 0; i < program->declaration_count; i++) {
    const ASTNode *decl = program->declarations[i];
    const VarDeclaration *var;
    if (!decl || decl->type != AST_VAR_DECLARATION || !decl->data) {
      continue;
    }
    var = (const VarDeclaration *)decl->data;
    if (var->name && var->is_const && names_type(var->name, name)) {
      return var;
    }
  }
  return NULL;
}

static int eval_int(const Program *program, const ASTNode *node,
                    long long *out, int depth) {
  if (!node || depth > 16) {
    return 0;
  }
  switch (node->type) {
  case AST_NUMBER_LITERAL: {
    const NumberLiteral *n = (const NumberLiteral *)node->data;
    if (!n || n->is_float) {
      return 0;
    }
    *out = n->int_value;
    return 1;
  }
  case AST_UNARY_EXPRESSION: {
    const UnaryExpression *u = (const UnaryExpression *)node->data;
    long long v;
    if (!u || !u->operator || !eval_int(program, u->operand, &v, depth + 1)) {
      return 0;
    }
    if (strcmp(u->operator, "-") == 0) {
      *out = -v;
      return 1;
    }
    if (strcmp(u->operator, "~") == 0) {
      *out = ~v;
      return 1;
    }
    return 0;
  }
  case AST_BINARY_EXPRESSION: {
    const BinaryExpression *b = (const BinaryExpression *)node->data;
    long long l;
    long long rt;
    if (!b || !b->operator || !eval_int(program, b->left, &l, depth + 1) ||
        !eval_int(program, b->right, &rt, depth + 1)) {
      return 0;
    }
    if (strcmp(b->operator, "+") == 0) {
      *out = l + rt;
    } else if (strcmp(b->operator, "-") == 0) {
      *out = l - rt;
    } else if (strcmp(b->operator, "*") == 0) {
      *out = l * rt;
    } else if (strcmp(b->operator, "<<") == 0 && rt >= 0 && rt < 64) {
      *out = (long long)((unsigned long long)l << rt);
    } else if (strcmp(b->operator, "|") == 0) {
      *out = l | rt;
    } else {
      return 0;
    }
    return 1;
  }
  case AST_CAST_EXPRESSION: {
    const CastExpression *cast = (const CastExpression *)node->data;
    return cast && eval_int(program, cast->operand, out, depth + 1);
  }
  case AST_IDENTIFIER: {
    const Identifier *id = (const Identifier *)node->data;
    const VarDeclaration *var = id ? find_const(program, id->name) : NULL;
    if (id && id->name && strcmp(id->name, "true") == 0) {
      *out = 1;
      return 1;
    }
    if (id && id->name && strcmp(id->name, "false") == 0) {
      *out = 0;
      return 1;
    }
    return var && eval_int(program, var->initializer, out, depth + 1);
  }
  default:
    return 0;
  }
}

static const char *string_of(const ASTNode *node) {
  if (!node || node->type != AST_STRING_LITERAL || !node->data) {
    return NULL;
  }
  return ((const StringLiteral *)node->data)->value;
}

static const AggregateLiteral *aggregate_of(const ASTNode *node) {
  if (!node || node->type != AST_AGGREGATE_LITERAL || !node->data) {
    return NULL;
  }
  return (const AggregateLiteral *)node->data;
}

static int copy_text(char *slot, size_t capacity, const char *text) {
  if (!text || strlen(text) + 1 > capacity) {
    return 0;
  }
  memcpy(slot, text, strlen(text) + 1);
  return 1;
}

static int read_string(Reader *r, const ASTNode *value, const char *field,
                       char *slot, size_t capacity) {
  const char *text = string_of(value);
  if (!text) {
    return fail(r, value ? value->location : r->desc->location, "N0101",
                "'%s' of an IsaDesc is a string literal", field);
  }
  if (!copy_text(slot, capacity, text)) {
    return fail(r, value->location, "N0101",
                "'%s' is longer than %zu characters", field, capacity - 1);
  }
  return 1;
}

static int read_int(Reader *r, const ASTNode *value, const char *field,
                    long long *out) {
  if (!eval_int(r->program, value, out, 0)) {
    return fail(r, value ? value->location : r->desc->location, "N0101",
                "'%s' of an IsaDesc is a number the compiler can read while "
                "compiling",
                field);
  }
  return 1;
}

static int read_names(Reader *r, const ASTNode *value, const char *field,
                      char (*slots)[16], size_t capacity, size_t *count) {
  const AggregateLiteral *list = aggregate_of(value);
  *count = 0;
  if (!list || list->is_struct) {
    return fail(r, value ? value->location : r->desc->location, "N0101",
                "'%s' is an array literal of strings", field);
  }
  if (list->element_count > capacity) {
    return fail(r, value->location, "N0101", "'%s' holds at most %zu names",
                field, capacity);
  }
  for (size_t i = 0; i < list->element_count; i++) {
    const char *text = string_of(list->elements[i]);
    if (!text || !copy_text(slots[i], 16, text)) {
      return fail(r, list->elements[i] ? list->elements[i]->location
                                        : value->location,
                  "N0101",
                  "each entry of '%s' is a string of at most 15 characters",
                  field);
    }
  }
  *count = list->element_count;
  return 1;
}

static int read_list(Reader *r, const ASTNode *value, const char *field,
                     IsaNameList *list) {
  return read_names(r, value, field, list->text, ISA_MAX_LIST, &list->count);
}

static int read_class(Reader *r, const ASTNode *row, IsaRegClass *out) {
  const AggregateLiteral *lit = aggregate_of(row);
  size_t named = 0;
  long long count = 0;
  memset(out, 0, sizeof(*out));
  if (!lit || !lit->is_struct) {
    return fail(r, row ? row->location : r->desc->location, "N0101",
                "a register class is `{ type_name: ..., field: ..., count: "
                "..., names: [...] }`");
  }
  for (size_t i = 0; i < lit->element_count; i++) {
    const char *field = lit->field_names ? lit->field_names[i] : NULL;
    const ASTNode *value = lit->elements[i];
    if (!field) {
      continue;
    }
    if (strcmp(field, "type_name") == 0) {
      if (!read_string(r, value, "type_name", out->type_name,
                       sizeof(out->type_name))) {
        return 0;
      }
    } else if (strcmp(field, "field") == 0) {
      if (!read_string(r, value, "field", out->field, sizeof(out->field))) {
        return 0;
      }
    } else if (strcmp(field, "count") == 0) {
      if (!read_int(r, value, "count", &count)) {
        return 0;
      }
    } else if (strcmp(field, "names") == 0) {
      if (!read_names(r, value, "names", out->names, ISA_MAX_NAMES, &named)) {
        return 0;
      }
    }
  }
  if (!out->type_name[0] || !out->field[0]) {
    return fail(r, row->location, "N0101",
                "a register class names its operand type in 'type_name' and "
                "the state field that holds it in 'field'");
  }
  if (count < 1 || count > ISA_MAX_NAMES) {
    return fail(r, row->location, "N0101",
                "register class '%s' has %lld registers, and a class has 1 to "
                "%d",
                out->type_name, count, ISA_MAX_NAMES);
  }
  if (named != 0 && named != (size_t)count) {
    return fail(r, row->location, "N0101",
                "register class '%s' has %lld registers and %zu names; give "
                "every register a name or none",
                out->type_name, count, named);
  }
  out->count = (int)count;
  return 1;
}

static int read_named(Reader *r, const ASTNode *row, IsaNamed *out) {
  const AggregateLiteral *lit = aggregate_of(row);
  size_t count = 0;
  memset(out, 0, sizeof(*out));
  if (!lit || !lit->is_struct) {
    return fail(r, row ? row->location : r->desc->location, "N0101",
                "named operand values are `{ type_name: ..., names: [...] }`");
  }
  for (size_t i = 0; i < lit->element_count; i++) {
    const char *field = lit->field_names ? lit->field_names[i] : NULL;
    if (!field) {
      continue;
    }
    if (strcmp(field, "type_name") == 0) {
      if (!read_string(r, lit->elements[i], "type_name", out->type_name,
                       sizeof(out->type_name))) {
        return 0;
      }
    } else if (strcmp(field, "names") == 0) {
      if (!read_names(r, lit->elements[i], "names", out->names, ISA_MAX_NAMES,
                      &count)) {
        return 0;
      }
    }
  }
  if (!out->type_name[0] || count == 0) {
    return fail(r, row->location, "N0101",
                "named operand values need a 'type_name' and 'names'");
  }
  out->count = (int)count;
  return 1;
}

static int read_rows(Reader *r, const ASTNode *value, const char *field,
                     size_t capacity, size_t *count,
                     int (*each)(Reader *, const ASTNode *, void *, size_t),
                     void *slots) {
  const AggregateLiteral *list = aggregate_of(value);
  *count = 0;
  if (!list || list->is_struct) {
    return fail(r, value ? value->location : r->desc->location, "N0101",
                "'%s' is an array literal", field);
  }
  if (list->element_count > capacity) {
    return fail(r, value->location, "N0101", "'%s' holds at most %zu entries",
                field, capacity);
  }
  for (size_t i = 0; i < list->element_count; i++) {
    if (!each(r, list->elements[i], slots, i)) {
      return 0;
    }
  }
  *count = list->element_count;
  return 1;
}

static int each_class(Reader *r, const ASTNode *row, void *slots, size_t i) {
  return read_class(r, row, &((IsaRegClass *)slots)[i]);
}

static int each_named(Reader *r, const ASTNode *row, void *slots, size_t i) {
  return read_named(r, row, &((IsaNamed *)slots)[i]);
}

static int read_literal(Reader *r, const ASTNode *node) {
  const AggregateLiteral *lit = aggregate_of(node);
  IsaDesc *d = r->desc;
  long long value = 0;
  int have_load = 0;
  int have_reset = 0;
  if (!lit || !lit->is_struct) {
    return fail(r, node ? node->location : d->location, "N0101",
                "'%s' is written as a struct literal of IsaDesc", d->constant);
  }
  snprintf(d->pc_field, sizeof(d->pc_field), "pc");
  d->stack_alignment = 0;
  for (size_t i = 0; i < lit->element_count; i++) {
    const char *field = lit->field_names ? lit->field_names[i] : NULL;
    const ASTNode *v = lit->elements[i];
    int ok = 1;
    if (!field) {
      continue;
    }
    if (strcmp(field, "name") == 0) {
      ok = read_string(r, v, field, d->name, sizeof(d->name));
    } else if (strcmp(field, "word_bits") == 0) {
      ok = read_int(r, v, field, &value);
      d->word_bits = (int)value;
    } else if (strcmp(field, "endian") == 0) {
      ok = read_int(r, v, field, &value);
      d->big_endian = value != 0;
    } else if (strcmp(field, "pc") == 0) {
      ok = read_string(r, v, field, d->pc_field, sizeof(d->pc_field));
    } else if (strcmp(field, "registers") == 0) {
      ok = read_rows(r, v, field, ISA_MAX_CLASSES, &d->class_count,
                     each_class, d->classes);
    } else if (strcmp(field, "operand_names") == 0) {
      ok = read_rows(r, v, field, ISA_MAX_NAMED, &d->named_count, each_named,
                     d->named);
    } else if (strcmp(field, "stack_pointer") == 0) {
      ok = read_string(r, v, field, d->stack_pointer, sizeof(d->stack_pointer));
    } else if (strcmp(field, "link_register") == 0) {
      ok = read_string(r, v, field, d->link_register, sizeof(d->link_register));
    } else if (strcmp(field, "int_args") == 0) {
      ok = read_list(r, v, field, &d->int_args);
    } else if (strcmp(field, "int_results") == 0) {
      ok = read_list(r, v, field, &d->int_results);
    } else if (strcmp(field, "callee_saved") == 0) {
      ok = read_list(r, v, field, &d->callee_saved);
    } else if (strcmp(field, "reserved") == 0) {
      ok = read_list(r, v, field, &d->reserved);
    } else if (strcmp(field, "stack_alignment") == 0) {
      ok = read_int(r, v, field, &d->stack_alignment);
    } else if (strcmp(field, "ram_base") == 0) {
      ok = read_int(r, v, field, &value);
      d->ram_base = (uint64_t)value;
    } else if (strcmp(field, "ram_bytes") == 0) {
      ok = read_int(r, v, field, &value);
      d->ram_bytes = (uint64_t)value;
    } else if (strcmp(field, "load_address") == 0) {
      ok = read_int(r, v, field, &value);
      d->load_address = (uint64_t)value;
      have_load = 1;
    } else if (strcmp(field, "reset") == 0) {
      ok = read_int(r, v, field, &value);
      d->reset = (uint64_t)value;
      have_reset = 1;
    } else if (strcmp(field, "elf_machine") == 0) {
      ok = read_int(r, v, field, &d->elf_machine);
    }
    if (!ok) {
      return 0;
    }
  }
  if (!have_load) {
    d->load_address = d->ram_base;
  }
  if (!have_reset) {
    d->reset = d->load_address;
  }
  return 1;
}

static const StructDeclaration *find_struct(const Program *program,
                                            const char *name) {
  for (size_t i = 0; i < program->declaration_count; i++) {
    const ASTNode *decl = program->declarations[i];
    const StructDeclaration *sd;
    if (!decl || decl->type != AST_STRUCT_DECLARATION || !decl->data) {
      continue;
    }
    sd = (const StructDeclaration *)decl->data;
    if (sd->name && strcmp(sd->name, name) == 0) {
      return sd;
    }
  }
  return NULL;
}

static const char *struct_field_type(const StructDeclaration *sd,
                                     const char *field) {
  for (size_t i = 0; i < sd->field_count; i++) {
    if (sd->field_names[i] && strcmp(sd->field_names[i], field) == 0) {
      return sd->field_types[i];
    }
  }
  return NULL;
}

static int unsigned_bits(const char *type) {
  if (!type) {
    return 0;
  }
  if (strcmp(type, "uint8") == 0) {
    return 8;
  }
  if (strcmp(type, "uint16") == 0) {
    return 16;
  }
  if (strcmp(type, "uint32") == 0) {
    return 32;
  }
  if (strcmp(type, "uint64") == 0) {
    return 64;
  }
  return 0;
}

static int integer_type(const char *type, int *bits, int *is_signed) {
  static const struct {
    const char *name;
    int bits;
    int is_signed;
  } table[] = {{"int8", 8, 1},    {"int16", 16, 1},  {"int32", 32, 1},
               {"int64", 64, 1},  {"uint8", 8, 0},   {"uint16", 16, 0},
               {"uint32", 32, 0}, {"uint64", 64, 0}, {"bool", 1, 0}};
  for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
    if (strcmp(type, table[i].name) == 0) {
      *bits = table[i].bits;
      *is_signed = table[i].is_signed;
      return 1;
    }
  }
  return 0;
}

static int check_state(Reader *r, SourceLocation where) {
  IsaDesc *d = r->desc;
  const StructDeclaration *sd = find_struct(r->program, d->state);
  const char *pc_type;
  if (!sd) {
    return fail(r, where, "N0102",
                "the instructions run on '%s', and no struct of that name is "
                "declared",
                d->state);
  }
  pc_type = struct_field_type(sd, d->pc_field);
  d->pc_bits = unsigned_bits(pc_type);
  if (!d->pc_bits) {
    return fail(r, where, "N0102",
                "'%s' needs a program counter field '%s' of an unsigned "
                "integer type",
                d->state, d->pc_field);
  }
  for (size_t i = 0; i < sd->field_count; i++) {
    if (sd->field_types[i] && names_type(sd->field_types[i], "Memory")) {
      if (d->memory_field[0]) {
        return fail(r, where, "N0102",
                    "'%s' has two Memory fields, '%s' and '%s'; a machine has "
                    "one address space",
                    d->state, d->memory_field, sd->field_names[i]);
      }
      copy_text(d->memory_field, sizeof(d->memory_field), sd->field_names[i]);
    }
  }
  if (!d->memory_field[0]) {
    return fail(r, where, "N0102",
                "'%s' has no field of std/isa's Memory, so its instructions "
                "have nowhere to fetch from",
                d->state);
  }
  for (size_t c = 0; c < d->class_count; c++) {
    IsaRegClass *cls = &d->classes[c];
    const char *type = struct_field_type(sd, cls->field);
    const char *bracket = type ? strchr(type, '[') : NULL;
    char element[ISA_NAME];
    long long count;
    if (!type || !bracket) {
      return fail(r, where, "N0102",
                  "register class '%s' lives in '%s.%s', which has to be a "
                  "fixed array of unsigned integers",
                  cls->type_name, d->state, cls->field);
    }
    snprintf(element, sizeof(element), "%.*s", (int)(bracket - type), type);
    cls->element_bits = unsigned_bits(element);
    count = strtoll(bracket + 1, NULL, 10);
    if (!cls->element_bits || count != cls->count) {
      return fail(r, where, "N0102",
                  "register class '%s' says %d registers, and '%s.%s' is "
                  "'%s'; it has to be an unsigned array of exactly that many",
                  cls->type_name, cls->count, d->state, cls->field, type);
    }
  }
  return 1;
}

static int find_class(const IsaDesc *d, const char *type_name) {
  for (size_t c = 0; c < d->class_count; c++) {
    if (strcmp(d->classes[c].type_name, type_name) == 0) {
      return (int)c;
    }
  }
  return -1;
}

static int find_named(const IsaDesc *d, const char *type_name) {
  for (size_t c = 0; c < d->named_count; c++) {
    if (strcmp(d->named[c].type_name, type_name) == 0) {
      return (int)c;
    }
  }
  return -1;
}

static IsaOperand *operand_named(IsaInsn *insn, const char *name) {
  for (size_t i = 0; i < insn->operand_count; i++) {
    if (strcmp(insn->operands[i].name, name) == 0) {
      return &insn->operands[i];
    }
  }
  return NULL;
}

typedef struct {
  IsaOperand *operand;
  int value_hi;
  int value_lo;
  int fixed;
  int bit;
} PatternItem;

static int read_number(const char **cursor, int *out) {
  const char *at = *cursor;
  int value = 0;
  if (!isdigit((unsigned char)*at)) {
    return 0;
  }
  while (isdigit((unsigned char)*at)) {
    value = value * 10 + (*at - '0');
    if (value > 4096) {
      return 0;
    }
    at++;
  }
  *cursor = at;
  *out = value;
  return 1;
}

typedef struct {
  PatternItem items[160];
  size_t count;
  int total;
} PatternWord;

static PatternItem *add_item(Reader *r, const IsaInsn *insn, PatternWord *w,
                             int width) {
  PatternItem *item;
  if (w->count >= sizeof(w->items) / sizeof(w->items[0])) {
    fail(r, insn->location, "N0103",
         "'%s' has more than %zu pattern items in one word", insn->name,
         sizeof(w->items) / sizeof(w->items[0]));
    return NULL;
  }
  item = &w->items[w->count++];
  memset(item, 0, sizeof(*item));
  w->total += width;
  return item;
}

static int add_field(Reader *r, const IsaInsn *insn, PatternWord *w,
                     IsaOperand *operand, int hi, int lo) {
  PatternItem *item = add_item(r, insn, w, hi - lo + 1);
  if (!item) {
    return 0;
  }
  item->operand = operand;
  item->value_hi = hi;
  item->value_lo = lo;
  return 1;
}

static size_t pattern_token_end(const char *text, size_t length, size_t at) {
  if (!isalpha((unsigned char)text[at]) && text[at] != '_') {
    while (at < length && !isspace((unsigned char)text[at])) {
      at++;
    }
    return at;
  }
  while (at < length && text[at] != ' ' && text[at] != '\t') {
    if (text[at] == '[') {
      while (at < length && text[at] != ']') {
        at++;
      }
    }
    if (at < length) {
      at++;
    }
  }
  return at;
}

static int parse_fixed_bits(Reader *r, const IsaInsn *insn, PatternWord *w,
                            const char *token) {
  for (const char *bit = token; *bit; bit++) {
    PatternItem *item;
    if (*bit != '0' && *bit != '1' && *bit != '.') {
      return fail(r, insn->location, "N0103",
                  "'%s' has the pattern token '%s'; a run of fixed bits "
                  "is only 0, 1 and . for a bit the decoder ignores",
                  insn->name, token);
    }
    item = add_item(r, insn, w, 1);
    if (!item) {
      return 0;
    }
    item->fixed = *bit == '.' ? 2 : 1;
    item->bit = *bit == '1';
  }
  return 1;
}

static int parse_slices(Reader *r, const IsaInsn *insn, PatternWord *w,
                        IsaOperand *operand, const char *token,
                        const char *cursor) {
  for (;;) {
    int hi;
    int lo;
    if (!read_number(&cursor, &hi)) {
      return fail(r, insn->location, "N0103",
                  "'%s' writes '%s'; a slice lists bit numbers such as "
                  "imm[12|10:5]",
                  insn->name, token);
    }
    lo = hi;
    if (*cursor == ':') {
      cursor++;
      if (!read_number(&cursor, &lo)) {
        return fail(r, insn->location, "N0103",
                    "'%s' writes '%s'; a range is hi:lo", insn->name, token);
      }
    }
    if (hi < lo || hi > 63) {
      return fail(r, insn->location, "N0103",
                  "'%s' writes the range %d:%d in '%s'; a range runs from "
                  "its high bit down to its low bit, below 64",
                  insn->name, hi, lo, token);
    }
    if (!add_field(r, insn, w, operand, hi, lo)) {
      return 0;
    }
    if (*cursor == '|') {
      cursor++;
      continue;
    }
    if (*cursor == ']' && cursor[1] == '\0') {
      return 1;
    }
    return fail(r, insn->location, "N0103",
                "'%s' writes '%s'; a slice closes with ']' after its last "
                "range",
                insn->name, token);
  }
}

static int parse_field(Reader *r, IsaInsn *insn, PatternWord *w,
                       const char *token) {
  char name[ISA_NAME];
  size_t n = 0;
  const char *cursor = token;
  IsaOperand *operand;
  while (*cursor && (isalnum((unsigned char)*cursor) || *cursor == '_') &&
         n + 1 < sizeof(name)) {
    name[n++] = *cursor++;
  }
  name[n] = '\0';
  operand = operand_named(insn, name);
  if (!operand) {
    return fail(r, insn->location, "N0103",
                "'%s' has the field '%s' in its pattern, and its "
                "semantics function '%s' has no parameter of that name",
                insn->name, name, insn->function);
  }
  if (*cursor == ':') {
    int width;
    cursor++;
    if (!read_number(&cursor, &width) || *cursor || width < 1 || width > 64) {
      return fail(r, insn->location, "N0103",
                  "'%s' writes '%s'; a field is name:width with a width "
                  "of 1 to 64",
                  insn->name, token);
    }
    return add_field(r, insn, w, operand, width - 1, 0);
  }
  if (*cursor != '[') {
    return fail(r, insn->location, "N0103",
                "'%s' writes '%s'; a field is name:width or "
                "name[hi:lo|bit|...]",
                insn->name, token);
  }
  return parse_slices(r, insn, w, operand, token, cursor + 1);
}

static int place_items(Reader *r, IsaInsn *insn, const PatternWord *w,
                       int word) {
  int position = w->total;
  for (size_t i = 0; i < w->count; i++) {
    const PatternItem *item = &w->items[i];
    IsaOperand *op = item->operand;
    if (item->fixed) {
      position--;
      if (item->fixed == 1) {
        insn->mask[word] |= 1ull << position;
        insn->value[word] |= (uint64_t)item->bit << position;
      }
      continue;
    }
    position -= item->value_hi - item->value_lo + 1;
    if (op->slice_count >= ISA_MAX_SLICES) {
      return fail(r, insn->location, "N0103",
                  "'%s' splits '%s' into more than %d pieces", insn->name,
                  op->name, ISA_MAX_SLICES);
    }
    op->slices[op->slice_count].word = word;
    op->slices[op->slice_count].word_lo = position;
    op->slices[op->slice_count].value_lo = item->value_lo;
    op->slices[op->slice_count].width = item->value_hi - item->value_lo + 1;
    op->slice_count++;
  }
  return 1;
}

static int parse_word(Reader *r, IsaInsn *insn, const char *text, size_t length,
                      int word) {
  PatternWord w;
  size_t at = 0;
  w.count = 0;
  w.total = 0;
  for (;;) {
    char token[96];
    size_t start;
    int fixed;
    while (at < length && isspace((unsigned char)text[at])) {
      at++;
    }
    if (at >= length) {
      break;
    }
    start = at;
    at = pattern_token_end(text, length, at);
    if (at - start >= sizeof(token)) {
      return fail(r, insn->location, "N0103",
                  "'%s' has a pattern token longer than %zu characters",
                  insn->name, sizeof(token) - 1);
    }
    memcpy(token, text + start, at - start);
    token[at - start] = '\0';
    fixed = token[0] == '0' || token[0] == '1' || token[0] == '.';
    if (!(fixed ? parse_fixed_bits(r, insn, &w, token)
                : parse_field(r, insn, &w, token))) {
      return 0;
    }
  }
  if (w.total == 0 || w.total % 8 != 0 || w.total > 64) {
    return fail(r, insn->location, "N0103",
                "word %d of '%s' is %d bits; a word is a whole number of "
                "bytes, up to 64 bits",
                word + 1, insn->name, w.total);
  }
  insn->word_bits[word] = w.total;
  insn->mask[word] = 0;
  insn->value[word] = 0;
  return place_items(r, insn, &w, word);
}

static uint64_t field_mask(int width) {
  return width >= 64 ? ~0ull : ((1ull << width) - 1);
}

static int finish_operand(Reader *r, IsaInsn *insn, IsaOperand *op) {
  uint64_t covered = 0;
  int lowest = -1;
  int highest = -1;
  if (op->slice_count == 0) {
    return fail(r, insn->location, "N0104",
                "'%s' takes '%s', and its pattern never encodes it",
                insn->name, op->name);
  }
  for (size_t s = 0; s < op->slice_count; s++) {
    const IsaSlice *slice = &op->slices[s];
    uint64_t bits = field_mask(slice->width) << slice->value_lo;
    if (covered & bits) {
      return fail(r, insn->location, "N0104",
                  "'%s' encodes a bit of '%s' twice", insn->name, op->name);
    }
    covered |= bits;
  }
  for (int b = 0; b < 64; b++) {
    if (covered & (1ull << b)) {
      if (lowest < 0) {
        lowest = b;
      }
      highest = b;
    }
  }
  for (int b = lowest; b <= highest; b++) {
    if (!(covered & (1ull << b))) {
      return fail(r, insn->location, "N0104",
                  "'%s' encodes bits %d to %d of '%s' and leaves out bit %d; "
                  "an operand's encoded bits run without a gap",
                  insn->name, lowest, highest, op->name, b);
    }
  }
  op->low_zero = lowest;
  op->value_bits = highest + 1;
  if (op->kind == ISA_OPERAND_REG || op->kind == ISA_OPERAND_NAMED) {
    int count = op->kind == ISA_OPERAND_REG
                    ? r->desc->classes[op->reg_class].count
                    : r->desc->named[op->named].count;
    if (op->low_zero != 0) {
      return fail(r, insn->location, "N0104",
                  "'%s' leaves the low bits of '%s' out, and a register or "
                  "named operand is encoded whole",
                  insn->name, op->name);
    }
    if (op->value_bits < 63 && (1ll << op->value_bits) < count) {
      return fail(r, insn->location, "N0104",
                  "'%s' gives '%s' %d bits, which cannot name all %d of its "
                  "values",
                  insn->name, op->name, op->value_bits, count);
    }
    return 1;
  }
  if (op->kind == ISA_OPERAND_IMM && op->value_bits > op->type_bits) {
    return fail(r, insn->location, "N0104",
                "'%s' encodes %d bits of '%s', and its type '%s' holds %d",
                insn->name, op->value_bits, op->name, op->type_name,
                op->type_bits);
  }
  if (op->kind == ISA_OPERAND_PCREL && op->value_bits < 2) {
    return fail(r, insn->location, "N0104",
                "'%s' encodes '%s' in fewer than two bits", insn->name,
                op->name);
  }
  return 1;
}

static const char *decorator_arg(const MetaDecorator *deco, const char *name) {
  for (size_t a = 0; a < deco->arg_count; a++) {
    if (deco->arg_names && deco->arg_names[a] &&
        strcmp(deco->arg_names[a], name) == 0) {
      return deco->args[a];
    }
  }
  return NULL;
}

static const char *decorator_positional(const MetaDecorator *deco,
                                        size_t index) {
  size_t seen = 0;
  for (size_t a = 0; a < deco->arg_count; a++) {
    if (deco->arg_names && deco->arg_names[a]) {
      continue;
    }
    if (seen++ == index) {
      return deco->args[a];
    }
  }
  return NULL;
}

static int state_of(const FunctionDeclaration *fd, char *out, size_t size) {
  const char *type;
  size_t length;
  if (fd->parameter_count < 1 || !fd->parameter_types[0]) {
    return 0;
  }
  type = fd->parameter_types[0];
  length = strlen(type);
  if (length < 2 || type[length - 1] != '*' || length >= size) {
    return 0;
  }
  memcpy(out, type, length - 1);
  out[length - 1] = '\0';
  return 1;
}

static int read_insn_arguments(Reader *r, IsaInsn *insn,
                               const MetaDecorator *deco) {
  const char *cycles = decorator_arg(deco, "cycles");
  const char *delay = decorator_arg(deco, "delay");
  for (size_t a = 0; a < deco->arg_count; a++) {
    const char *label = deco->arg_names ? deco->arg_names[a] : NULL;
    if (label && strcmp(label, "name") != 0 && strcmp(label, "asm") != 0 &&
        strcmp(label, "cycles") != 0 && strcmp(label, "delay") != 0) {
      return fail(r, deco->location, "N0103",
                  "'@insn' takes a bit pattern and then 'name', 'asm', "
                  "'cycles' and 'delay', and '%s' is none of those",
                  label);
    }
  }
  if (!decorator_positional(deco, 0) || decorator_positional(deco, 1)) {
    return fail(r, deco->location, "N0103",
                "'@insn' takes one bit pattern, such as \"0001 rd:4 ra:4 "
                "rb:4\"");
  }
  insn->cycles = 1;
  if (cycles) {
    char *stop = NULL;
    insn->cycles = strtoll(cycles, &stop, 0);
    if (!stop || *stop || insn->cycles < 1) {
      return fail(r, deco->location, "N0103",
                  "'%s' says it takes '%s' cycles; a count is a whole number "
                  "of at least 1",
                  insn->name, cycles);
    }
  }
  if (delay) {
    char *stop = NULL;
    long long slots = strtoll(delay, &stop, 0);
    if (!stop || *stop || slots < 0 || slots > 8) {
      return fail(r, deco->location, "N0103",
                  "'%s' has '%s' delay slots; a count is 0 to 8", insn->name,
                  delay);
    }
    insn->delay = (int)slots;
  }
  return 1;
}

static int read_insn_signature(Reader *r, const ASTNode *decl,
                               const FunctionDeclaration *fd) {
  IsaDesc *d = r->desc;
  char state[ISA_NAME];
  if (!state_of(fd, state, sizeof(state))) {
    return fail(r, decl->location, "N0102",
                "'%s' is an instruction, so its first parameter is a pointer "
                "to the machine state",
                fd->name);
  }
  if (!d->state[0]) {
    copy_text(d->state, sizeof(d->state), state);
  } else if (strcmp(d->state, state) != 0) {
    return fail(r, decl->location, "N0102",
                "'%s' runs on '%s', and the other instructions run on '%s'; a "
                "machine has one state",
                fd->name, state, d->state);
  }
  if (fd->return_type && strcmp(fd->return_type, "void") != 0) {
    return fail(r, decl->location, "N0102",
                "'%s' returns '%s'; an instruction changes the state it is "
                "given and returns nothing",
                fd->name, fd->return_type);
  }
  if (fd->parameter_count - 1 > ISA_MAX_OPERANDS) {
    return fail(r, decl->location, "N0102",
                "'%s' takes %zu operands, and an instruction takes at most %d",
                fd->name, fd->parameter_count - 1, ISA_MAX_OPERANDS);
  }
  return 1;
}

static int read_insn_operands(Reader *r, const ASTNode *decl,
                              const FunctionDeclaration *fd, IsaInsn *insn) {
  IsaDesc *d = r->desc;
  for (size_t p = 1; p < fd->parameter_count; p++) {
    IsaOperand *op = &insn->operands[insn->operand_count++];
    const char *type = fd->parameter_types[p];
    memset(op, 0, sizeof(*op));
    copy_text(op->name, sizeof(op->name), fd->parameter_names[p]);
    copy_text(op->type_name, sizeof(op->type_name), type ? type : "");
    op->reg_class = find_class(d, op->type_name);
    op->named = find_named(d, op->type_name);
    if (op->reg_class >= 0) {
      op->kind = ISA_OPERAND_REG;
    } else if (op->named >= 0) {
      op->kind = ISA_OPERAND_NAMED;
    } else if (names_type(op->type_name, "Pcrel")) {
      op->kind = ISA_OPERAND_PCREL;
      op->is_signed = 1;
      op->type_bits = 64;
    } else if (integer_type(op->type_name, &op->type_bits, &op->is_signed)) {
      op->kind = ISA_OPERAND_IMM;
    } else {
      return fail(r, decl->location, "N0104",
                  "'%s' takes '%s: %s'; an operand is a register class, a "
                  "named operand type, Pcrel, or an integer",
                  fd->name, op->name, op->type_name);
    }
  }
  return 1;
}

static int read_insn_pattern(Reader *r, IsaInsn *insn,
                             const MetaDecorator *deco) {
  const char *cursor = decorator_positional(deco, 0);
  int word = 0;
  while (*cursor) {
    const char *end = cursor;
    int depth = 0;
    while (*end && !(depth == 0 && *end == '|')) {
      if (*end == '[') {
        depth++;
      } else if (*end == ']') {
        depth--;
      }
      end++;
    }
    if (word >= ISA_MAX_WORDS) {
      return fail(r, deco->location, "N0103",
                  "'%s' is more than %d words long", insn->name,
                  ISA_MAX_WORDS);
    }
    if (!parse_word(r, insn, cursor, (size_t)(end - cursor), word)) {
      return 0;
    }
    insn->length += (size_t)insn->word_bits[word] / 8;
    word++;
    cursor = *end ? end + 1 : end;
  }
  insn->word_count = word;
  if (word == 0) {
    return fail(r, deco->location, "N0103", "'%s' has an empty pattern",
                insn->name);
  }
  if (insn->mask[0] == 0) {
    return fail(r, deco->location, "N0103",
                "'%s' has no fixed bit in its first word, so a decoder would "
                "take every word for it",
                insn->name);
  }
  for (size_t i = 0; i < insn->operand_count; i++) {
    if (!finish_operand(r, insn, &insn->operands[i])) {
      return 0;
    }
  }
  return 1;
}

static int read_insn_syntax(Reader *r, IsaInsn *insn,
                            const MetaDecorator *deco) {
  const char *syntax = decorator_arg(deco, "asm");
  size_t used = 0;
  if (syntax) {
    if (!copy_text(insn->syntax, sizeof(insn->syntax), syntax)) {
      return fail(r, deco->location, "N0103", "the asm form of '%s' is too long",
                  insn->name);
    }
    return 1;
  }
  insn->syntax[0] = '\0';
  for (size_t i = 0; i < insn->operand_count; i++) {
    int n = snprintf(insn->syntax + used, sizeof(insn->syntax) - used,
                     "%s{%s}", i ? ", " : "", insn->operands[i].name);
    if (n < 0 || (size_t)n >= sizeof(insn->syntax) - used) {
      return fail(r, deco->location, "N0103", "the asm form of '%s' is too long",
                  insn->name);
    }
    used += (size_t)n;
  }
  return 1;
}

static int read_insn(Reader *r, const ASTNode *decl,
                     const FunctionDeclaration *fd, const MetaDecorator *deco) {
  IsaDesc *d = r->desc;
  IsaInsn *insn;
  const char *mnemonic = decorator_arg(deco, "name");
  if (d->insn_count >= ISA_MAX_INSNS) {
    return fail(r, deco->location, "N0103",
                "a machine describes at most %d instructions", ISA_MAX_INSNS);
  }
  insn = &d->insns[d->insn_count];
  memset(insn, 0, sizeof(*insn));
  insn->location = decl->location;
  copy_text(insn->function, sizeof(insn->function), fd->name);
  if (!copy_text(insn->name, sizeof(insn->name), mnemonic ? mnemonic : fd->name)) {
    return fail(r, deco->location, "N0103", "the mnemonic of '%s' is too long",
                fd->name);
  }
  if (!read_insn_arguments(r, insn, deco) ||
      !read_insn_signature(r, decl, fd) ||
      !read_insn_operands(r, decl, fd, insn) ||
      !read_insn_pattern(r, insn, deco) || !read_insn_syntax(r, insn, deco)) {
    return 0;
  }
  if (insn->length > d->max_length) {
    d->max_length = insn->length;
  }
  d->insn_count++;
  return 1;
}

static int read_device(Reader *r, const ASTNode *decl,
                       const FunctionDeclaration *fd,
                       const MetaDecorator *deco) {
  IsaDevice *dev;
  const char *base = decorator_positional(deco, 0);
  const char *size = decorator_positional(deco, 1);
  static const char *const want[] = {"uint64", "int64", "uint64", "bool"};
  char *stop = NULL;
  if (r->desc->device_count >= ISA_MAX_DEVICES) {
    return fail(r, deco->location, "N0105", "a machine has at most %d devices",
                ISA_MAX_DEVICES);
  }
  dev = &r->desc->devices[r->desc->device_count];
  memset(dev, 0, sizeof(*dev));
  dev->location = decl->location;
  copy_text(dev->function, sizeof(dev->function), fd->name);
  if (!base || !size || decorator_positional(deco, 2)) {
    return fail(r, deco->location, "N0105",
                "'@device' takes a base address and a size in bytes");
  }
  dev->base = strtoull(base, &stop, 0);
  if (!stop || *stop) {
    return fail(r, deco->location, "N0105",
                "'@device' takes numbers, and '%s' is not one", base);
  }
  dev->size = strtoull(size, &stop, 0);
  if (!stop || *stop || dev->size == 0) {
    return fail(r, deco->location, "N0105",
                "'@device' covers at least one byte, and '%s' is not that",
                size);
  }
  if (fd->parameter_count != 4 || !fd->return_type ||
      strcmp(fd->return_type, "uint64") != 0) {
    return fail(r, decl->location, "N0105",
                "a device is `fn %s(offset: uint64, width: int64, value: "
                "uint64, store: bool) -> uint64`",
                fd->name);
  }
  for (size_t p = 0; p < 4; p++) {
    if (!fd->parameter_types[p] || strcmp(fd->parameter_types[p], want[p]) != 0) {
      return fail(r, decl->location, "N0105",
                  "a device is `fn %s(offset: uint64, width: int64, value: "
                  "uint64, store: bool) -> uint64`",
                  fd->name);
    }
  }
  for (size_t k = 0; k < r->desc->device_count; k++) {
    const IsaDevice *other = &r->desc->devices[k];
    if (dev->base < other->base + other->size &&
        other->base < dev->base + dev->size) {
      return fail(r, decl->location, "N0105",
                  "device '%s' overlaps device '%s'", fd->name,
                  other->function);
    }
  }
  r->desc->device_count++;
  return 1;
}

static int read_alias(Reader *r, const IsaInsn *insn,
                      const MetaDecorator *deco) {
  IsaAlias *alias;
  const char *form = decorator_positional(deco, 0);
  const char *operands = decorator_positional(deco, 1);
  size_t items = 0;
  int n;
  if (r->desc->alias_count >= ISA_MAX_ALIASES) {
    return fail(r, deco->location, "N0109", "a machine has at most %d aliases",
                ISA_MAX_ALIASES);
  }
  if (!form || decorator_positional(deco, 2) ||
      (deco->arg_names && deco->arg_names[0])) {
    return fail(r, deco->location, "N0109",
                "'@alias' takes the form to write, such as \"mv {rd},{rs}\", "
                "and the operands it stands for, such as \"{rd}, {rs}, 0\"");
  }
  alias = &r->desc->aliases[r->desc->alias_count];
  memset(alias, 0, sizeof(*alias));
  alias->insn = (size_t)(insn - r->desc->insns);
  if (!copy_text(alias->form, sizeof(alias->form), form)) {
    return fail(r, deco->location, "N0109", "the alias '%s' is too long", form);
  }
  if (operands && *operands) {
    items = 1;
    for (const char *p = operands; *p; p++) {
      items += *p == ',';
    }
  }
  if (items != insn->operand_count) {
    return fail(r, deco->location, "N0109",
                "the alias '%s' stands for %zu operand%s of '%s', which takes "
                "%zu",
                form, items, items == 1 ? "" : "s", insn->name,
                insn->operand_count);
  }
  n = snprintf(alias->means, sizeof(alias->means), "%s%s%s", insn->name,
               operands && *operands ? " " : "", operands ? operands : "");
  if (n < 0 || (size_t)n >= sizeof(alias->means)) {
    return fail(r, deco->location, "N0109", "the alias '%s' is too long", form);
  }
  r->desc->alias_count++;
  return 1;
}

static void byte_masks(const IsaDesc *d, const IsaInsn *insn,
                       unsigned char *mask, unsigned char *value) {
  size_t at = 0;
  for (int w = 0; w < insn->word_count; w++) {
    int bytes = insn->word_bits[w] / 8;
    for (int k = 0; k < bytes; k++) {
      int shift = d->big_endian ? 8 * (bytes - 1 - k) : 8 * k;
      mask[at] = (unsigned char)((insn->mask[w] >> shift) & 0xFF);
      value[at] = (unsigned char)((insn->value[w] >> shift) & 0xFF);
      at++;
    }
  }
}

static int check_disjoint(Reader *r) {
  IsaDesc *d = r->desc;
  for (size_t i = 0; i < d->insn_count; i++) {
    unsigned char mi[ISA_MAX_WORDS * 8];
    unsigned char vi[ISA_MAX_WORDS * 8];
    byte_masks(d, &d->insns[i], mi, vi);
    for (size_t j = 0; j < i; j++) {
      unsigned char mj[ISA_MAX_WORDS * 8];
      unsigned char vj[ISA_MAX_WORDS * 8];
      size_t common = d->insns[i].length < d->insns[j].length
                          ? d->insns[i].length
                          : d->insns[j].length;
      int apart = 0;
      byte_masks(d, &d->insns[j], mj, vj);
      for (size_t k = 0; k < common && !apart; k++) {
        if ((vi[k] ^ vj[k]) & mi[k] & mj[k]) {
          apart = 1;
        }
      }
      if (!apart) {
        return fail(r, d->insns[i].location, "N0106",
                    "'%s' and '%s' share an encoding: the same %zu-byte "
                    "sequence decodes as both",
                    d->insns[j].name, d->insns[i].name, common);
      }
    }
    for (size_t j = 0; j < i; j++) {
      if (strcmp(d->insns[i].name, d->insns[j].name) == 0 &&
          strcmp(d->insns[i].syntax, d->insns[j].syntax) == 0) {
        return fail(r, d->insns[i].location, "N0106",
                    "'%s' and '%s' are both written '%s %s', so the assembler "
                    "cannot tell them apart",
                    d->insns[j].function, d->insns[i].function,
                    d->insns[i].name, d->insns[i].syntax);
      }
    }
  }
  return 1;
}

int isa_reg_index(const IsaDesc *desc, int reg_class, const char *name) {
  const IsaRegClass *cls = &desc->classes[reg_class];
  size_t field_length = strlen(cls->field);
  for (int i = 0; i < cls->count; i++) {
    if (cls->names[i][0] && strcmp(cls->names[i], name) == 0) {
      return i;
    }
  }
  if (strncmp(name, cls->field, field_length) == 0 &&
      isdigit((unsigned char)name[field_length])) {
    char *stop = NULL;
    long index = strtol(name + field_length, &stop, 10);
    if (stop && !*stop && index >= 0 && index < cls->count) {
      return (int)index;
    }
  }
  return -1;
}

const char *isa_reg_name(const IsaDesc *desc, int reg_class, int index,
                         char *buffer, size_t size) {
  const IsaRegClass *cls = &desc->classes[reg_class];
  if (index >= 0 && index < cls->count && cls->names[index][0]) {
    return cls->names[index];
  }
  snprintf(buffer, size, "%s%d", cls->field, index);
  return buffer;
}

int isa_named_index(const IsaDesc *desc, int named, const char *name) {
  const IsaNamed *n = &desc->named[named];
  for (int i = 0; i < n->count; i++) {
    if (n->names[i][0] && strcmp(n->names[i], name) == 0) {
      return i;
    }
  }
  return -1;
}

static int find_register_anywhere(const IsaDesc *d, const char *name) {
  for (size_t c = 0; c < d->class_count; c++) {
    if (isa_reg_index(d, (int)c, name) >= 0) {
      return 1;
    }
  }
  return 0;
}

static int check_list(Reader *r, const IsaNameList *list, const char *field) {
  for (size_t i = 0; i < list->count; i++) {
    if (!find_register_anywhere(r->desc, list->text[i])) {
      return fail(r, r->desc->location, "N0107",
                  "'%s' names the register '%s', and no register class has "
                  "it",
                  field, list->text[i]);
    }
    for (size_t k = 0; k < i; k++) {
      if (strcmp(list->text[i], list->text[k]) == 0) {
        return fail(r, r->desc->location, "N0107",
                    "'%s' names '%s' twice", field, list->text[i]);
      }
    }
  }
  return 1;
}

static int in_list(const IsaNameList *list, const char *name) {
  for (size_t i = 0; i < list->count; i++) {
    if (strcmp(list->text[i], name) == 0) {
      return 1;
    }
  }
  return 0;
}

static int check_abi(Reader *r) {
  IsaDesc *d = r->desc;
  if (d->word_bits != 8 && d->word_bits != 16 && d->word_bits != 32 &&
      d->word_bits != 64) {
    return fail(r, d->location, "N0107",
                "'word_bits' is %d; a machine word is 8, 16, 32 or 64 bits",
                d->word_bits);
  }
  if (d->class_count == 0) {
    return fail(r, d->location, "N0107",
                "'registers' is empty; a machine has at least one register "
                "class");
  }
  if (d->ram_bytes == 0) {
    return fail(r, d->location, "N0107",
                "'ram_bytes' is zero; a machine needs memory to run from");
  }
  if (d->load_address < d->ram_base ||
      d->load_address - d->ram_base >= d->ram_bytes) {
    return fail(r, d->location, "N0107",
                "'load_address' 0x%llx is outside the memory at 0x%llx",
                (unsigned long long)d->load_address,
                (unsigned long long)d->ram_base);
  }
  if (d->stack_alignment < 0 ||
      (d->stack_alignment & (d->stack_alignment - 1)) != 0) {
    return fail(r, d->location, "N0107",
                "'stack_alignment' is %lld; it is a power of two",
                d->stack_alignment);
  }
  if (d->stack_pointer[0] && !find_register_anywhere(d, d->stack_pointer)) {
    return fail(r, d->location, "N0107",
                "'stack_pointer' is '%s', and no register class has it",
                d->stack_pointer);
  }
  if (d->link_register[0] && !find_register_anywhere(d, d->link_register)) {
    return fail(r, d->location, "N0107",
                "'link_register' is '%s', and no register class has it",
                d->link_register);
  }
  if (!check_list(r, &d->int_args, "int_args") ||
      !check_list(r, &d->int_results, "int_results") ||
      !check_list(r, &d->callee_saved, "callee_saved") ||
      !check_list(r, &d->reserved, "reserved")) {
    return 0;
  }
  if (d->stack_pointer[0] && (in_list(&d->int_args, d->stack_pointer) ||
                              in_list(&d->int_results, d->stack_pointer))) {
    return fail(r, d->location, "N0107",
                "the stack pointer '%s' also carries arguments or results",
                d->stack_pointer);
  }
  for (size_t i = 0; i < d->callee_saved.count; i++) {
    if (in_list(&d->int_args, d->callee_saved.text[i]) ||
        in_list(&d->int_results, d->callee_saved.text[i])) {
      return fail(r, d->location, "N0107",
                  "'%s' is callee-saved and also carries arguments or results, "
                  "so a call would have to keep it and change it",
                  d->callee_saved.text[i]);
    }
  }
  for (size_t i = 0; i < d->reserved.count; i++) {
    if (in_list(&d->int_args, d->reserved.text[i]) ||
        in_list(&d->int_results, d->reserved.text[i]) ||
        in_list(&d->callee_saved, d->reserved.text[i])) {
      return fail(r, d->location, "N0107",
                  "'%s' is reserved and also in the calling convention",
                  d->reserved.text[i]);
    }
  }
  return 1;
}

int isa_program_describes(const ASTNode *program_node) {
  const Program *program;
  if (!program_node || program_node->type != AST_PROGRAM || !program_node->data) {
    return 0;
  }
  program = (const Program *)program_node->data;
  for (size_t i = 0; i < program->declaration_count; i++) {
    const ASTNode *decl = program->declarations[i];
    if (decl && decl->type == AST_VAR_DECLARATION && decl->data &&
        names_type(((const VarDeclaration *)decl->data)->type_name, "IsaDesc")) {
      return 1;
    }
  }
  return 0;
}

int isa_desc_read(const ASTNode *program_node, IsaDesc *out, IsaError *error) {
  Reader r;
  const ASTNode *found = NULL;
  const VarDeclaration *var = NULL;
  memset(out, 0, sizeof(*out));
  memset(error, 0, sizeof(*error));
  r.desc = out;
  r.error = error;
  r.program = program_node && program_node->type == AST_PROGRAM
                  ? (const Program *)program_node->data
                  : NULL;
  if (!r.program) {
    return fail(&r, out->location, "N0101", "no program to read a machine from");
  }
  for (size_t i = 0; i < r.program->declaration_count; i++) {
    const ASTNode *decl = r.program->declarations[i];
    const VarDeclaration *candidate;
    if (!decl || decl->type != AST_VAR_DECLARATION || !decl->data) {
      continue;
    }
    candidate = (const VarDeclaration *)decl->data;
    if (!names_type(candidate->type_name, "IsaDesc")) {
      continue;
    }
    if (found) {
      return fail(&r, decl->location, "N0101",
                  "this file describes two machines, '%s' and '%s'",
                  var->name, candidate->name);
    }
    found = decl;
    var = candidate;
  }
  if (!found) {
    return fail(&r, out->location, "N0101",
                "this file describes no machine; a machine is a `const` of "
                "std/isa's IsaDesc");
  }
  out->location = found->location;
  copy_text(out->constant, sizeof(out->constant), var->name);
  if (!var->is_const) {
    return fail(&r, found->location, "N0101",
                "'%s' is read while compiling, so it is a `const`", var->name);
  }
  if (!read_literal(&r, var->initializer)) {
    return 0;
  }
  if (!out->name[0]) {
    copy_text(out->name, sizeof(out->name), var->name);
  }
  if (!check_abi(&r)) {
    return 0;
  }
  for (size_t i = 0; i < r.program->declaration_count; i++) {
    const ASTNode *decl = r.program->declarations[i];
    const FunctionDeclaration *fd;
    if (!decl || decl->type != AST_FUNCTION_DECLARATION || !decl->data) {
      continue;
    }
    fd = (const FunctionDeclaration *)decl->data;
    {
      const IsaInsn *made = NULL;
      for (size_t k = 0; k < fd->meta_decorator_count; k++) {
        const MetaDecorator *deco = &fd->meta_decorators[k];
        if (strcmp(deco->name, "insn") == 0) {
          if (made) {
            return fail(&r, deco->location, "N0103",
                        "'%s' is marked `@insn` twice; one function is one "
                        "instruction",
                        fd->name);
          }
          if (!read_insn(&r, decl, fd, deco)) {
            return 0;
          }
          made = &out->insns[out->insn_count - 1];
        } else if (strcmp(deco->name, "device") == 0) {
          if (!read_device(&r, decl, fd, deco)) {
            return 0;
          }
        }
      }
      for (size_t k = 0; k < fd->meta_decorator_count; k++) {
        const MetaDecorator *deco = &fd->meta_decorators[k];
        if (strcmp(deco->name, "alias") != 0) {
          continue;
        }
        if (!made) {
          return fail(&r, deco->location, "N0109",
                      "'@alias' names another way to write an instruction, "
                      "and '%s' is not one",
                      fd->name);
        }
        if (!read_alias(&r, made, deco)) {
          return 0;
        }
      }
    }
  }
  if (out->insn_count == 0) {
    return fail(&r, out->location, "N0103",
                "'%s' has no instructions; an instruction is a function "
                "marked `@insn(\"pattern\")`",
                out->name);
  }
  if (!check_state(&r, out->insns[0].location)) {
    return 0;
  }
  for (size_t i = 0; i < out->insn_count; i++) {
    IsaInsn *insn = &out->insns[i];
    for (int w = 1; w < insn->word_count; w++) {
      if (insn->word_bits[w] > 64) {
        return fail(&r, insn->location, "N0103", "'%s' has a word over 64 bits",
                    insn->name);
      }
    }
  }
  for (size_t c = 0; c < out->class_count; c++) {
    for (size_t k = 0; k < c; k++) {
      if (strcmp(out->classes[c].type_name, out->classes[k].type_name) == 0) {
        return fail(&r, out->location, "N0107",
                    "two register classes use the type '%s'",
                    out->classes[c].type_name);
      }
    }
  }
  return check_disjoint(&r);
}

const IsaInsn *isa_find(const IsaDesc *desc, const char *name) {
  for (size_t i = 0; i < desc->insn_count; i++) {
    if (strcmp(desc->insns[i].name, name) == 0) {
      return &desc->insns[i];
    }
  }
  return NULL;
}

int64_t isa_operand_min(const IsaOperand *op) {
  if (op->kind == ISA_OPERAND_IMM || op->kind == ISA_OPERAND_PCREL) {
    if (op->is_signed) {
      return op->value_bits >= 64 ? INT64_MIN
                                  : -(int64_t)(1ull << (op->value_bits - 1));
    }
  }
  return 0;
}

int64_t isa_operand_max(const IsaOperand *op) {
  uint64_t step = op->low_zero > 0 ? field_mask(op->low_zero) : 0;
  int64_t top;
  if (op->is_signed) {
    top = op->value_bits >= 64 ? INT64_MAX
                               : (int64_t)((1ull << (op->value_bits - 1)) - 1);
  } else {
    top = op->value_bits >= 63 ? INT64_MAX
                               : (int64_t)((1ull << op->value_bits) - 1);
  }
  return (int64_t)((uint64_t)top & ~step);
}

int isa_operand_fits(const IsaOperand *op, int64_t relative) {
  uint64_t low = op->low_zero > 0 ? field_mask(op->low_zero) : 0;
  if ((uint64_t)relative & low) {
    return 0;
  }
  if (op->kind == ISA_OPERAND_IMM && !op->is_signed && op->value_bits >= 64) {
    return 1;
  }
  return relative >= isa_operand_min(op) && relative <= isa_operand_max(op);
}

int isa_encode(const IsaDesc *desc, const IsaInsn *insn, const int64_t *values,
               uint64_t address, unsigned char *out, char *error,
               size_t error_size) {
  uint64_t words[ISA_MAX_WORDS];
  size_t at = 0;
  for (int w = 0; w < insn->word_count; w++) {
    words[w] = insn->value[w];
  }
  for (size_t i = 0; i < insn->operand_count; i++) {
    const IsaOperand *op = &insn->operands[i];
    int64_t v = values[i];
    if (op->kind == ISA_OPERAND_PCREL) {
      v = (int64_t)((uint64_t)v - address);
    }
    if (op->kind == ISA_OPERAND_REG || op->kind == ISA_OPERAND_NAMED) {
      int count = op->kind == ISA_OPERAND_REG
                      ? desc->classes[op->reg_class].count
                      : desc->named[op->named].count;
      if (v < 0 || v >= count) {
        snprintf(error, error_size, "'%s' has no %s number %lld", insn->name,
                 op->name, (long long)v);
        return 0;
      }
    } else if (!isa_operand_fits(op, v)) {
      if (op->low_zero > 0 &&
          ((uint64_t)v & field_mask(op->low_zero)) != 0) {
        snprintf(error, error_size,
                 "'%s' encodes '%s' in steps of %llu, and %lld is not a "
                 "multiple",
                 insn->name, op->name, 1ull << op->low_zero, (long long)v);
      } else {
        snprintf(error, error_size,
                 "'%s' holds '%s' from %lld to %lld, and %lld is outside",
                 insn->name, op->name, (long long)isa_operand_min(op),
                 (long long)isa_operand_max(op), (long long)v);
      }
      return 0;
    }
    for (size_t s = 0; s < op->slice_count; s++) {
      const IsaSlice *slice = &op->slices[s];
      uint64_t piece = ((uint64_t)v >> slice->value_lo) & field_mask(slice->width);
      words[slice->word] |= piece << slice->word_lo;
    }
  }
  for (int w = 0; w < insn->word_count; w++) {
    int bytes = insn->word_bits[w] / 8;
    for (int k = 0; k < bytes; k++) {
      int shift = desc->big_endian ? 8 * (bytes - 1 - k) : 8 * k;
      out[at++] = (unsigned char)((words[w] >> shift) & 0xFF);
    }
  }
  return 1;
}

static uint64_t read_word(const IsaDesc *desc, const unsigned char *bytes,
                          int bits) {
  int count = bits / 8;
  uint64_t word = 0;
  for (int k = 0; k < count; k++) {
    int shift = desc->big_endian ? 8 * (count - 1 - k) : 8 * k;
    word |= (uint64_t)bytes[k] << shift;
  }
  return word;
}

int isa_decode(const IsaDesc *desc, const unsigned char *bytes, size_t length,
               uint64_t address, const IsaInsn **out, int64_t *values) {
  for (size_t i = 0; i < desc->insn_count; i++) {
    const IsaInsn *insn = &desc->insns[i];
    uint64_t words[ISA_MAX_WORDS];
    size_t at = 0;
    int match = 1;
    int valid = 1;
    if (insn->length > length) {
      continue;
    }
    for (int w = 0; w < insn->word_count && match; w++) {
      words[w] = read_word(desc, bytes + at, insn->word_bits[w]);
      at += (size_t)insn->word_bits[w] / 8;
      match = (words[w] & insn->mask[w]) == insn->value[w];
    }
    if (!match) {
      continue;
    }
    for (size_t o = 0; o < insn->operand_count; o++) {
      const IsaOperand *op = &insn->operands[o];
      uint64_t v = 0;
      for (size_t s = 0; s < op->slice_count; s++) {
        const IsaSlice *slice = &op->slices[s];
        v |= ((words[slice->word] >> slice->word_lo) & field_mask(slice->width))
             << slice->value_lo;
      }
      if (op->is_signed && op->value_bits < 64 &&
          (v >> (op->value_bits - 1)) & 1) {
        v |= ~field_mask(op->value_bits);
      }
      if (op->kind == ISA_OPERAND_PCREL) {
        v += address;
      }
      if (op->kind == ISA_OPERAND_REG &&
          (int64_t)v >= desc->classes[op->reg_class].count) {
        valid = 0;
      }
      if (op->kind == ISA_OPERAND_NAMED &&
          (int64_t)v >= desc->named[op->named].count) {
        valid = 0;
      }
      values[o] = (int64_t)v;
    }
    if (!valid) {
      return 0;
    }
    *out = insn;
    return 1;
  }
  return 0;
}

static const char *kind_word(IsaOperandKind kind) {
  switch (kind) {
  case ISA_OPERAND_REG:
    return "register";
  case ISA_OPERAND_NAMED:
    return "named";
  case ISA_OPERAND_PCREL:
    return "pc-relative";
  default:
    return "immediate";
  }
}

void isa_desc_print(FILE *out, const IsaDesc *d) {
  fprintf(out, "machine %s: %d-bit words, %s endian, state %s, %zu "
               "instruction%s\n",
          d->name, d->word_bits, d->big_endian ? "big" : "little", d->state,
          d->insn_count, d->insn_count == 1 ? "" : "s");
  for (size_t c = 0; c < d->class_count; c++) {
    fprintf(out, "  registers %s: %d of %d bits in %s.%s\n",
            d->classes[c].type_name, d->classes[c].count,
            d->classes[c].element_bits, d->state, d->classes[c].field);
  }
  fprintf(out, "  memory 0x%llx, %llu bytes; images load at 0x%llx and start "
               "at 0x%llx\n",
          (unsigned long long)d->ram_base, (unsigned long long)d->ram_bytes,
          (unsigned long long)d->load_address, (unsigned long long)d->reset);
  for (size_t k = 0; k < d->device_count; k++) {
    fprintf(out, "  device %s at 0x%llx, %llu bytes\n", d->devices[k].function,
            (unsigned long long)d->devices[k].base,
            (unsigned long long)d->devices[k].size);
  }
  for (size_t i = 0; i < d->insn_count; i++) {
    const IsaInsn *insn = &d->insns[i];
    fprintf(out, "  %-10s %zu byte%s, %lld cycle%s", insn->name, insn->length,
            insn->length == 1 ? "" : "s", insn->cycles,
            insn->cycles == 1 ? "" : "s");
    if (insn->delay) {
      fprintf(out, ", %d delay slot%s", insn->delay,
              insn->delay == 1 ? "" : "s");
    }
    for (size_t o = 0; o < insn->operand_count; o++) {
      const IsaOperand *op = &insn->operands[o];
      fprintf(out, "%s %s %s", o ? "," : ";", op->name, kind_word(op->kind));
      if (op->kind == ISA_OPERAND_IMM || op->kind == ISA_OPERAND_PCREL) {
        fprintf(out, " %lld..%lld", (long long)isa_operand_min(op),
                (long long)isa_operand_max(op));
        if (op->low_zero) {
          fprintf(out, " step %llu", 1ull << op->low_zero);
        }
      }
    }
    fprintf(out, "\n");
  }
}
