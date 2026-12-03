#include "linker/riscv_export.h"
#include "common.h"

#include "parser/ast.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int rx_fail(char *error, size_t capacity, const char *fmt, ...) {
  va_list args;
  if (error && capacity) {
    va_start(args, fmt);
    vsnprintf(error, capacity, fmt, args);
    va_end(args);
  }
  return 0;
}

static uint64_t rx_read(const unsigned char *at, int bytes) {
  uint64_t value = 0;
  int i;
  for (i = bytes - 1; i >= 0; i--) {
    value = (value << 8) | at[i];
  }
  return value;
}

static unsigned char *rx_load(const char *path, size_t *size) {
  FILE *file = fopen(path, "rb");
  unsigned char *data = NULL;
  long length;
  if (!file) {
    return NULL;
  }
  if (fseek(file, 0, SEEK_END) == 0 && (length = ftell(file)) > 0 &&
      fseek(file, 0, SEEK_SET) == 0) {
    data = malloc((size_t)length);
    if (data && fread(data, 1, (size_t)length, file) != (size_t)length) {
      free(data);
      data = NULL;
    }
    *size = (size_t)length;
  }
  fclose(file);
  return data;
}

typedef struct {
  const unsigned char *data;
  size_t size;
  int wide;
} RxElf;

static int rx_section(const RxElf *elf, size_t index, uint32_t *type,
                      uint64_t *offset, uint64_t *size, uint32_t *link) {
  uint64_t table = rx_read(elf->data + (elf->wide ? 0x28 : 0x20),
                           elf->wide ? 8 : 4);
  size_t entry = (size_t)rx_read(elf->data + (elf->wide ? 0x3A : 0x2E), 2);
  const unsigned char *at = elf->data + table + index * entry;
  if (table + (index + 1) * entry > elf->size) {
    return 0;
  }
  *type = (uint32_t)rx_read(at + 4, 4);
  *offset = rx_read(at + (elf->wide ? 24 : 16), elf->wide ? 8 : 4);
  *size = rx_read(at + (elf->wide ? 32 : 20), elf->wide ? 8 : 4);
  *link = (uint32_t)rx_read(at + (elf->wide ? 40 : 24), 4);
  return *offset + *size <= elf->size;
}

typedef struct {
  char *names;
  size_t length;
  size_t capacity;
  size_t count;
} RxNames;

static int rx_add_name(RxNames *names, const char *name) {
  size_t need = strlen(name) + 1;
  if (names->length + need > names->capacity) {
    size_t capacity = (names->capacity + need) * 2;
    char *grown = realloc(names->names, capacity);
    if (!grown) {
      return 0;
    }
    names->names = grown;
    names->capacity = capacity;
  }
  memcpy(names->names + names->length, name, need);
  names->length += need;
  names->count++;
  return 1;
}

static int rx_defined_names(const RxElf *elf, RxNames *names) {
  size_t count = (size_t)rx_read(elf->data + (elf->wide ? 0x3C : 0x30), 2);
  size_t s;
  for (s = 0; s < count; s++) {
    uint32_t type;
    uint32_t link;
    uint32_t ignored;
    uint64_t offset;
    uint64_t size;
    uint64_t strings;
    uint64_t strings_size;
    size_t entry = elf->wide ? 24 : 16;
    size_t k;
    if (!rx_section(elf, s, &type, &offset, &size, &link)) {
      return 0;
    }
    if (type != 2) {
      continue;
    }
    if (!rx_section(elf, link, &ignored, &strings, &strings_size, &ignored)) {
      return 0;
    }
    for (k = 1; k < size / entry; k++) {
      const unsigned char *sym = elf->data + offset + k * entry;
      uint32_t name = (uint32_t)rx_read(sym, 4);
      unsigned info = sym[elf->wide ? 4 : 12];
      unsigned shndx = (unsigned)rx_read(sym + (elf->wide ? 6 : 14), 2);
      unsigned bind = info >> 4;
      if ((bind != 1 && bind != 2) || shndx == 0 || name >= strings_size ||
          !memchr(elf->data + strings + name, 0, strings_size - name)) {
        continue;
      }
      if (!rx_add_name(names, (const char *)elf->data + strings + name)) {
        return 0;
      }
    }
  }
  return 1;
}

static void rx_header(FILE *file, const char *name, size_t size,
                      const char *mode) {
  fprintf(file, "%-16s%-12s%-6s%-6s%-8s%-10lu`\n", name, "0", "0", "0", mode,
          (unsigned long)size);
}

static void rx_word(FILE *file, uint32_t value) {
  fputc((int)((value >> 24) & 0xFF), file);
  fputc((int)((value >> 16) & 0xFF), file);
  fputc((int)((value >> 8) & 0xFF), file);
  fputc((int)(value & 0xFF), file);
}

static void rx_member_name(const char *archive, char *out, size_t capacity) {
  const char *base = mettle_path_base(archive);
  size_t length;
  length = 0;
  while (base[length] && base[length] != '.') {
    length++;
  }
  if (length == 0 || length > 12) {
    length = length == 0 ? 0 : 12;
  }
  snprintf(out, capacity, "%.*s%s.o/", (int)length, length ? base : "",
           length ? "" : "mettle");
}

static int rx_write_archive(const char *path, const RxNames *names,
                            const unsigned char *object, size_t object_size,
                            const char *member) {
  FILE *file = fopen(path, "wb");
  size_t table = 4 + 4 * names->count + names->length;
  size_t padded = table + (table & 1);
  uint32_t at = (uint32_t)(8 + 60 + padded);
  size_t i;
  int ok;
  if (!file) {
    return 0;
  }
  fputs("!<arch>\n", file);
  rx_header(file, "/", table, "0");
  rx_word(file, (uint32_t)names->count);
  for (i = 0; i < names->count; i++) {
    rx_word(file, at);
  }
  fwrite(names->names, 1, names->length, file);
  if (table & 1) {
    fputc('\n', file);
  }
  rx_header(file, member, object_size, "644");
  fwrite(object, 1, object_size, file);
  if (object_size & 1) {
    fputc('\n', file);
  }
  ok = !ferror(file);
  return fclose(file) == 0 && ok;
}

int riscv_export_archive(const char *object, const char *archive,
                         char *error, size_t error_capacity) {
  RxElf elf;
  RxNames names;
  char member[32];
  size_t size = 0;
  unsigned char *data = rx_load(object, &size);
  int ok;
  memset(&names, 0, sizeof(names));
  if (!data || size < 0x40 || memcmp(data, "\177ELF", 4) != 0) {
    free(data);
    return rx_fail(error, error_capacity, "cannot read the object '%s'",
                   object);
  }
  elf.data = data;
  elf.size = size;
  elf.wide = data[4] == 2;
  rx_member_name(archive, member, sizeof(member));
  ok = rx_defined_names(&elf, &names);
  if (!ok) {
    rx_fail(error, error_capacity, "the object '%s' has a damaged symbol "
                                   "table",
            object);
  } else if (!rx_write_archive(archive, &names, data, size, member)) {
    ok = rx_fail(error, error_capacity, "cannot write the archive '%s'",
                 archive);
  }
  free(names.names);
  free(data);
  return ok;
}

typedef struct {
  char *data;
  size_t length;
  size_t capacity;
  int failed;
} RxText;

static void rx_put(RxText *text, const char *fmt, ...) {
  va_list args;
  int need;
  va_start(args, fmt);
  need = vsnprintf(NULL, 0, fmt, args);
  va_end(args);
  if (need < 0 || text->failed) {
    text->failed = 1;
    return;
  }
  if (text->length + (size_t)need + 1 > text->capacity) {
    size_t capacity = (text->length + (size_t)need + 1) * 2;
    char *grown = realloc(text->data, capacity);
    if (!grown) {
      text->failed = 1;
      return;
    }
    text->data = grown;
    text->capacity = capacity;
  }
  va_start(args, fmt);
  vsnprintf(text->data + text->length, (size_t)need + 1, fmt, args);
  va_end(args);
  text->length += (size_t)need;
}

typedef struct {
  const Program *program;
  const char *source;
  char *error;
  size_t error_capacity;
  const char **structs;
  size_t struct_count;
} RxHeader;

static const char *rx_scalar(const char *type) {
  static const char *const names[][2] = {
      {"int8", "int8_t"},       {"int16", "int16_t"},  {"int32", "int32_t"},
      {"int64", "int64_t"},     {"uint8", "uint8_t"},  {"uint16", "uint16_t"},
      {"uint32", "uint32_t"},   {"uint64", "uint64_t"}, {"bool", "bool"},
      {"float32", "float"},     {"float64", "double"}, {"rawptr", "void *"},
      {"cstring", "const char *"}, {"void", "void"}};
  size_t i;
  for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
    if (strcmp(type, names[i][0]) == 0) {
      return names[i][1];
    }
  }
  return NULL;
}

static int rx_mine(const RxHeader *h, const ASTNode *node) {
  const char *file = node->location.filename;
  return !file || !h->source || strcmp(file, h->source) == 0;
}

static const StructDeclaration *rx_struct(const RxHeader *h,
                                          const char *name) {
  size_t i;
  for (i = 0; i < h->program->declaration_count; i++) {
    const ASTNode *node = h->program->declarations[i];
    const StructDeclaration *s;
    if (!node || node->type != AST_STRUCT_DECLARATION || !node->data) {
      continue;
    }
    s = (const StructDeclaration *)node->data;
    if (s->name && s->type_param_count == 0 && strcmp(s->name, name) == 0) {
      return s;
    }
  }
  return NULL;
}

static int rx_note_struct(RxHeader *h, const char *name) {
  size_t i;
  const char **grown;
  for (i = 0; i < h->struct_count; i++) {
    if (strcmp(h->structs[i], name) == 0) {
      return 1;
    }
  }
  grown = realloc((void *)h->structs, (h->struct_count + 1) * sizeof(*grown));
  if (!grown) {
    return 0;
  }
  h->structs = grown;
  h->structs[h->struct_count++] = name;
  return 1;
}

static void rx_squeeze(const char *in, char *out, size_t capacity) {
  size_t n = 0;
  for (; in && *in && n + 1 < capacity; in++) {
    if (!isspace((unsigned char)*in)) {
      out[n++] = *in;
    }
  }
  out[n] = '\0';
}

static int rx_declarator(RxHeader *h, const char *type, const char *name,
                         char *out, size_t capacity);

static int rx_function_pointer(RxHeader *h, const char *type,
                               const char *name, char *out, size_t capacity) {
  char params[512] = "";
  char inner[160];
  char piece[256];
  const char *at = type + 3;
  const char *close = strrchr(type, ')');
  const char *ret = close ? strstr(close, "->") : NULL;
  size_t used = 0;
  if (!close) {
    return 0;
  }
  while (at < close) {
    const char *end = at;
    int depth = 0;
    while (end < close && (depth > 0 || *end != ',')) {
      depth += *end == '(' ? 1 : *end == ')' ? -1 : 0;
      end++;
    }
    snprintf(piece, sizeof(piece), "%.*s", (int)(end - at), at);
    if (!rx_declarator(h, piece, "", inner, sizeof(inner))) {
      return 0;
    }
    used += (size_t)snprintf(params + used, sizeof(params) - used, "%s%s",
                             used ? ", " : "", inner);
    if (used >= sizeof(params)) {
      return 0;
    }
    at = end < close ? end + 1 : end;
  }
  snprintf(piece, sizeof(piece), "(*%s)(%s)", name, used ? params : "void");
  return rx_declarator(h, ret ? ret + 2 : "void", piece, out, capacity);
}

static int rx_declarator(RxHeader *h, const char *raw, const char *name,
                         char *out, size_t capacity) {
  char type[256];
  const char *scalar;
  size_t length;
  rx_squeeze(raw, type, sizeof(type));
  length = strlen(type);
  if (strncmp(type, "fn(", 3) == 0) {
    return rx_function_pointer(h, type, name, out, capacity);
  }
  if (length > 1 && type[length - 1] == '*') {
    char inner[256];
    char star[200];
    snprintf(star, sizeof(star), "*%s", name);
    type[length - 1] = '\0';
    if (rx_struct(h, type)) {
      if (!rx_note_struct(h, rx_struct(h, type)->name)) {
        return 0;
      }
      snprintf(out, capacity, "struct %s %s", type, star);
      return 1;
    }
    if (strcmp(type, "void") == 0) {
      snprintf(out, capacity, "void %s", star);
      return 1;
    }
    if (!rx_declarator(h, type, star, inner, sizeof(inner))) {
      return 0;
    }
    snprintf(out, capacity, "%s", inner);
    return 1;
  }
  scalar = rx_scalar(type);
  if (!scalar) {
    return 0;
  }
  length = strlen(scalar);
  snprintf(out, capacity, "%s%s%s", scalar,
           name[0] && scalar[length - 1] != '*' ? " " : "", name);
  return 1;
}

static int rx_refuse(RxHeader *h, const char *what, const char *name,
                     const char *type) {
  const StructDeclaration *s = h->program ? rx_struct(h, type) : NULL;
  return rx_fail(h->error, h->error_capacity,
                 "%s '%s' %s '%s', which has no C spelling%s", what, name,
                 strcmp(what, "variable") == 0 ? "has the type" : "uses",
                 type,
                 s ? "; pass the struct by pointer"
                   : "; C headers cover integers, floats, bool, pointers, "
                     "function pointers and structs by pointer");
}

static int rx_function(RxHeader *h, const FunctionDeclaration *f,
                       RxText *out) {
  char params[1024] = "";
  char piece[300];
  char head[1400];
  const char *name = f->link_name ? f->link_name : f->name;
  size_t used = 0;
  size_t i;
  if (f->return_type_count > 1) {
    return rx_fail(h->error, h->error_capacity,
                   "function '%s' returns several values, which C cannot "
                   "spell; return a struct through a pointer",
                   f->name);
  }
  for (i = 0; i < f->parameter_count; i++) {
    if (!rx_declarator(h, f->parameter_types[i], f->parameter_names[i], piece,
                       sizeof(piece))) {
      return rx_refuse(h, "function", f->name, f->parameter_types[i]);
    }
    used += (size_t)snprintf(params + used, sizeof(params) - used, "%s%s",
                             used ? ", " : "", piece);
    if (used >= sizeof(params)) {
      return rx_fail(h->error, h->error_capacity,
                     "function '%s' has too long a parameter list", f->name);
    }
  }
  snprintf(piece, sizeof(piece), "%s(%s)", name, used ? params : "void");
  if (!rx_declarator(h, f->return_type && f->return_type[0] ? f->return_type
                                                           : "void",
                     piece, head, sizeof(head))) {
    return rx_refuse(h, "function", f->name, f->return_type);
  }
  rx_put(out, "%s;\n", head);
  return 1;
}

static int rx_variable(RxHeader *h, const VarDeclaration *v, RxText *out) {
  char line[400];
  const char *name = v->link_name ? v->link_name : v->name;
  if (!v->type_name || !rx_declarator(h, v->type_name, name, line,
                                      sizeof(line))) {
    return rx_refuse(h, "variable", v->name,
                     v->type_name ? v->type_name : "(inferred)");
  }
  rx_put(out, "extern %s;\n", line);
  return 1;
}

static int rx_declarations(RxHeader *h, RxText *out) {
  size_t i;
  for (i = 0; i < h->program->declaration_count; i++) {
    const ASTNode *node = h->program->declarations[i];
    if (!node || !node->data || !rx_mine(h, node)) {
      continue;
    }
    if (node->type == AST_FUNCTION_DECLARATION) {
      const FunctionDeclaration *f = (const FunctionDeclaration *)node->data;
      if (f->is_exported && !f->is_extern && f->body &&
          f->type_param_count == 0 && !rx_function(h, f, out)) {
        return 0;
      }
    } else if (node->type == AST_VAR_DECLARATION) {
      const VarDeclaration *v = (const VarDeclaration *)node->data;
      if (v->is_exported && !v->is_extern && !rx_variable(h, v, out)) {
        return 0;
      }
    }
  }
  return 1;
}

static void rx_struct_bodies(RxHeader *h, FILE *out) {
  size_t i;
  for (i = 0; i < h->struct_count; i++) {
    const StructDeclaration *s = rx_struct(h, h->structs[i]);
    char line[400];
    size_t k;
    int whole = 1;
    for (k = 0; k < s->field_count && whole; k++) {
      size_t before = h->struct_count;
      whole = rx_declarator(h, s->field_types[k], s->field_names[k], line,
                            sizeof(line)) &&
              h->struct_count == before;
      h->struct_count = before;
    }
    if (!whole) {
      fprintf(out, "struct %s;\n\n", s->name);
      continue;
    }
    fprintf(out, "struct %s {\n", s->name);
    for (k = 0; k < s->field_count; k++) {
      rx_declarator(h, s->field_types[k], s->field_names[k], line,
                    sizeof(line));
      fprintf(out, "  %s;\n", line);
    }
    fprintf(out, "};\n\n");
  }
}

static void rx_guard(const char *path, char *out, size_t capacity) {
  const char *base = mettle_path_base(path);
  size_t n = 0;
  for (; *base && n + 3 < capacity; base++) {
    out[n++] = isalnum((unsigned char)*base)
                   ? (char)toupper((unsigned char)*base)
                   : '_';
  }
  out[n] = '\0';
  if (!n || isdigit((unsigned char)out[0])) {
    snprintf(out, capacity, "METTLE_H");
  }
}

int riscv_export_header(const ASTNode *program, const char *source,
                        const char *path, char *error, size_t error_capacity) {
  RxHeader h;
  RxText body;
  FILE *out = NULL;
  char guard[128];
  int ok;
  memset(&h, 0, sizeof(h));
  memset(&body, 0, sizeof(body));
  h.program = program ? (const Program *)program->data : NULL;
  h.source = source;
  h.error = error;
  h.error_capacity = error_capacity;
  if (!h.program) {
    return rx_fail(error, error_capacity, "no program to describe");
  }
  ok = rx_declarations(&h, &body);
  if (ok && body.failed) {
    ok = rx_fail(error, error_capacity, "out of memory writing the header");
  }
  out = ok ? fopen(path, "wb") : NULL;
  if (ok && !out) {
    ok = rx_fail(error, error_capacity, "cannot write '%s'", path);
  }
  if (ok) {
    rx_guard(path, guard, sizeof(guard));
    fprintf(out, "#ifndef %s\n#define %s\n\n#include <stdbool.h>\n"
                 "#include <stdint.h>\n\n#ifdef __cplusplus\n"
                 "extern \"C\" {\n#endif\n\n",
            guard, guard);
    rx_struct_bodies(&h, out);
    fwrite(body.data ? body.data : "", 1, body.length, out);
    fprintf(out, "\n#ifdef __cplusplus\n}\n#endif\n\n#endif\n");
    ok = !ferror(out);
    ok = fclose(out) == 0 && ok;
  }
  free(body.data);
  free((void *)h.structs);
  return ok;
}
