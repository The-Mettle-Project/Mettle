#include "codegen/binary/riscv_image.h"

#include "codegen/target.h"
#include "common.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RV_ATTR_STACK_ALIGN 4u
#define RV_ATTR_ARCH 5u

unsigned rv_image_flags(const RvProgram *p) {
  RiscvExtSet extensions = riscv_emit_extensions(p->e);
  return ((extensions & RISCV_EXT_C) ? RISCV_ELF_FLAG_RVC : 0) |
         ((extensions & RISCV_EXT_E) ? RISCV_ELF_FLAG_RVE : 0) |
         (mtlc_target_riscv_float_abi() == 64   ? 0x4u
          : mtlc_target_riscv_float_abi() == 32 ? 0x2u
                                                : 0u);
}

static const char *rv_image_version(const char *name, size_t length) {
  static const char *const versions[][2] = {
      {"i", "2p1"},        {"e", "2p0"},     {"m", "2p0"},
      {"a", "2p1"},        {"f", "2p2"},     {"d", "2p2"},
      {"c", "2p0"},        {"zicsr", "2p0"}, {"zifencei", "2p0"},
      {"zicntr", "2p0"},   {"zihpm", "2p0"}, {"zihintpause", "2p0"}};
  size_t k;
  for (k = 0; k < sizeof(versions) / sizeof(versions[0]); k++) {
    if (strlen(versions[k][0]) == length &&
        strncmp(versions[k][0], name, length) == 0) {
      return versions[k][1];
    }
  }
  return "1p0";
}

static int rv_image_put_version(char *out, size_t size, size_t *used,
                                const char *name, size_t length) {
  int n = snprintf(out + *used, size - *used, "%s%.*s%s",
                   *used > 4 ? "_" : "", (int)length, name,
                   rv_image_version(name, length));
  if (n < 0 || (size_t)n >= size - *used) {
    return 0;
  }
  *used += (size_t)n;
  return 1;
}

static int rv_image_versioned(const char *arch, char *out, size_t size) {
  const char *at = arch + 4;
  size_t used = 4;
  int ok = strlen(arch) >= 4 && size > 4;
  if (ok) {
    memcpy(out, arch, 4);
    out[4] = '\0';
  }
  for (; ok && *at && *at != '_'; at++) {
    ok = rv_image_put_version(out, size, &used, at, 1);
  }
  while (ok && *at == '_') {
    const char *name = ++at;
    while (*at && *at != '_') {
      at++;
    }
    ok = rv_image_put_version(out, size, &used, name, (size_t)(at - name));
  }
  return ok;
}

int rv_image_attributes(const RvProgram *p, RiscvElfBuffer *out) {
  RiscvIsa isa;
  char plain[256];
  char arch[512];
  RiscvElfBuffer body;
  size_t vendor;
  int ok;
  isa.xlen = p->xlen;
  isa.extensions = riscv_emit_extensions(p->e);
  if (riscv_isa_format(&isa, plain, sizeof(plain)) < 0 ||
      !rv_image_versioned(plain, arch, sizeof(arch))) {
    return 0;
  }
  riscv_elf_buffer_init(&body);
  ok = rv_dwarf_uleb(&body, RV_ATTR_STACK_ALIGN) &&
       rv_dwarf_uleb(&body, (uint64_t)(p->abi && p->abi->e_base ? 4 : 16)) &&
       rv_dwarf_uleb(&body, RV_ATTR_ARCH) &&
       riscv_elf_buffer_put(&body, arch, strlen(arch) + 1);
  vendor = 4 + 6 + 1 + 4 + body.size;
  ok = ok && riscv_elf_buffer_put(out, "A", 1) &&
       rv_dwarf_word(out, vendor, 4) && riscv_elf_buffer_put(out, "riscv", 6) &&
       rv_dwarf_uleb(out, 1) && rv_dwarf_word(out, 1 + 4 + body.size, 4) &&
       riscv_elf_buffer_put(out, body.data, body.size);
  riscv_elf_buffer_free(&body);
  return ok && !out->failed;
}

static const char *rv_image_strip(const char *name) {
  while (strncmp(name, "__import_", 9) == 0) {
    const char *hex = name + 9;
    while ((*hex >= '0' && *hex <= '9') || (*hex >= 'a' && *hex <= 'f')) {
      hex++;
    }
    if (hex == name + 9 || *hex != '_' || !hex[1]) {
      break;
    }
    name = hex + 1;
  }
  return name;
}

static size_t rv_image_prefix(const char *link) {
  return (size_t)(rv_image_strip(link) - link);
}

static const char *rv_image_module_file(const RvProgram *p, const char *link) {
  size_t prefix = rv_image_prefix(link);
  size_t i;
  for (i = 0; i < p->fn_count; i++) {
    const IRFunction *fn = p->fns[i].fn;
    const char *other = fn && fn->name ? fn->name : "";
    if (p->fns[i].symbol && rv_link_name(p->fns[i].symbol)) {
      other = rv_link_name(p->fns[i].symbol);
    }
    if (fn && fn->location.filename &&
        (strcmp(other, link) == 0 ||
         (prefix > 0 && rv_image_prefix(other) == prefix &&
          strncmp(other, link, prefix) == 0))) {
      return fn->location.filename;
    }
  }
  return NULL;
}

static char *rv_image_qualified(const char *file, const char *name) {
  const char *base = mettle_path_base(file);
  const char *dot;
  size_t length;
  char *out;
  dot = strrchr(base, '.');
  length = dot && dot != base ? (size_t)(dot - base) : strlen(base);
  out = malloc(length + strlen(name) + 2);
  if (out) {
    memcpy(out, base, length);
    out[length] = '.';
    strcpy(out + length + 1, name);
  }
  return out;
}

char *rv_image_display_name(const RvProgram *p, const char *link,
                            const char *const *all, size_t count) {
  const char *name = rv_image_strip(link);
  const char *file;
  size_t clashes = 0;
  size_t i;
  for (i = 0; i < count; i++) {
    clashes += strcmp(rv_image_strip(all[i]), name) == 0;
  }
  file = clashes > 1 ? rv_image_module_file(p, link) : NULL;
  if (file) {
    return rv_image_qualified(file, name);
  }
  return mettle_strdup(clashes > 1 ? link : name);
}

static int rv_image_keeps(const BinarySymbol *s, const FlatImage *image) {
  size_t k;
  if (!s->name || !s->name[0] || s->name[0] == '.' ||
      s->binding == BINARY_SYMBOL_EXTERNAL) {
    return 0;
  }
  for (k = 0; k < image->count; k++) {
    if (image->places[k].section_index == s->section_index) {
      return 1;
    }
  }
  return 0;
}

static uint64_t rv_image_place(const FlatImage *image, size_t section) {
  size_t k;
  for (k = 0; k < image->count; k++) {
    if (image->places[k].section_index == section) {
      return image->places[k].address;
    }
  }
  return 0;
}

static int rv_image_by_address(const void *a, const void *b) {
  const RvImageSymbol *x = (const RvImageSymbol *)a;
  const RvImageSymbol *y = (const RvImageSymbol *)b;
  if (x->section != y->section) {
    return x->section < y->section ? -1 : 1;
  }
  if (x->address != y->address) {
    return x->address < y->address ? -1 : 1;
  }
  return 0;
}

static void rv_image_sizes(const BinaryEmitter *emitter,
                           const FlatImage *image, RvImageSymbol *symbols,
                           size_t count) {
  size_t i;
  qsort(symbols, count, sizeof(*symbols), rv_image_by_address);
  for (i = 0; i < count; i++) {
    const BinarySection *section =
        binary_emitter_get_section_const(emitter, symbols[i].section);
    uint64_t end = rv_image_place(image, symbols[i].section) + section->size;
    size_t k;
    for (k = i + 1; k < count && symbols[k].section == symbols[i].section;
         k++) {
      if (symbols[k].address > symbols[i].address) {
        end = symbols[k].address;
        break;
      }
    }
    if (symbols[i].size == 0 || symbols[i].function) {
      symbols[i].size = end - symbols[i].address;
    }
  }
}

int rv_image_symbols(const RvProgram *p, const BinaryEmitter *emitter,
                     const FlatImage *image, RvImageSymbol **out,
                     size_t *count) {
  const char **links = calloc(emitter->symbol_count + 1, sizeof(*links));
  RvImageSymbol *symbols =
      calloc(emitter->symbol_count + 1, sizeof(*symbols));
  size_t total = 0;
  size_t n = 0;
  size_t i;
  int ok = links && symbols;
  for (i = 0; ok && i < emitter->symbol_count; i++) {
    if (rv_image_keeps(&emitter->symbols[i], image)) {
      links[total++] = emitter->symbols[i].name;
    }
  }
  for (i = 0; ok && i < emitter->symbol_count; i++) {
    const BinarySymbol *s = &emitter->symbols[i];
    const BinarySection *section;
    if (!rv_image_keeps(s, image)) {
      continue;
    }
    section = binary_emitter_get_section_const(emitter, s->section_index);
    symbols[n].name = rv_image_display_name(p, s->name, links, total);
    symbols[n].link = s->name;
    symbols[n].address = rv_image_place(image, s->section_index) + s->value;
    symbols[n].size = s->size;
    symbols[n].section = s->section_index;
    symbols[n].function = section->kind == BINARY_SECTION_TEXT;
    ok = symbols[n++].name != NULL;
  }
  free(links);
  if (ok) {
    rv_image_sizes(emitter, image, symbols, n);
  }
  *out = symbols;
  *count = n;
  return ok;
}

void rv_image_symbols_free(RvImageSymbol *symbols, size_t count) {
  size_t i;
  for (i = 0; symbols && i < count; i++) {
    free((char *)symbols[i].name);
  }
  free(symbols);
}
