#include "codegen/binary/riscv_image.h"
#include "common.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  unsigned char *bytes;
  size_t size;
  int xlen;
  RiscvElfHeader header;
  RiscvElfSection *sections;
  RiscvElfBuffer out;
  RiscvElfBuffer names;
  RiscvElfSection added[8];
  size_t added_count;
} RvAppend;

static int rv_append_fail(char *error, size_t size, const char *fmt, ...) {
  va_list args;
  if (error && size) {
    va_start(args, fmt);
    vsnprintf(error, size, fmt, args);
    va_end(args);
  }
  return 0;
}

static int rv_append_read(RvAppend *a, const char *path) {
  FILE *file = fopen(path, "rb");
  long length;
  int ok;
  if (!file) {
    return 0;
  }
  ok = fseek(file, 0, SEEK_END) == 0 && (length = ftell(file)) > 0 &&
       fseek(file, 0, SEEK_SET) == 0;
  if (ok) {
    a->size = (size_t)length;
    a->bytes = malloc(a->size);
    ok = a->bytes && fread(a->bytes, 1, a->size, file) == a->size;
  }
  fclose(file);
  return ok;
}

static int rv_append_parse(RvAppend *a) {
  size_t entry;
  size_t k;
  if (!riscv_elf_decode_header(a->bytes, a->size, &a->xlen, &a->header)) {
    return 0;
  }
  entry = riscv_elf_section_size(a->xlen);
  if (a->header.shnum == 0 || a->header.shstrndx >= a->header.shnum ||
      a->header.shoff > a->size ||
      a->size - a->header.shoff < a->header.shnum * entry) {
    return 0;
  }
  a->sections = calloc(a->header.shnum, sizeof(*a->sections));
  for (k = 0; a->sections && k < a->header.shnum; k++) {
    riscv_elf_decode_section(a->bytes + a->header.shoff + k * entry, a->xlen,
                             &a->sections[k]);
    if (a->sections[k].type != RISCV_ELF_SHT_NOBITS &&
        (a->sections[k].offset > a->size ||
         a->size - a->sections[k].offset < a->sections[k].size)) {
      return 0;
    }
  }
  return a->sections != NULL;
}

static int rv_append_symbol(const RvAppend *a, const RvDwarfFunction *f,
                            uint64_t *start) {
  size_t entry = riscv_elf_symbol_size(a->xlen);
  int found = 0;
  size_t k;
  for (k = 0; k < a->header.shnum; k++) {
    const RiscvElfSection *symtab = &a->sections[k];
    const RiscvElfSection *strtab;
    size_t s;
    if (symtab->type != RISCV_ELF_SHT_SYMTAB ||
        symtab->link >= a->header.shnum) {
      continue;
    }
    strtab = &a->sections[symtab->link];
    for (s = 1; s < symtab->size / entry; s++) {
      RiscvElfSymbol symbol;
      riscv_elf_decode_symbol(a->bytes + symtab->offset + s * entry, a->xlen,
                              &symbol);
      if ((symbol.info & 0xFu) != RISCV_ELF_STT_FUNC ||
          symbol.name >= strtab->size ||
          strcmp((const char *)a->bytes + strtab->offset + symbol.name,
                 f->linkage) != 0 ||
          (found && symbol.size != f->end - f->start)) {
        continue;
      }
      *start = symbol.value;
      found = 1;
    }
  }
  return found;
}

static int rv_append_section(RvAppend *a, const char *name,
                             const RiscvElfBuffer *bytes, size_t align) {
  RiscvElfSection *s = &a->added[a->added_count++];
  memset(s, 0, sizeof(*s));
  if (!riscv_elf_buffer_string(&a->names, name, &s->name) ||
      !riscv_elf_buffer_align(&a->out, align)) {
    return 0;
  }
  s->type = RISCV_ELF_SHT_PROGBITS;
  s->offset = a->out.size;
  s->size = bytes->size;
  s->addralign = align;
  return riscv_elf_buffer_put(&a->out, bytes->data, bytes->size);
}

static int rv_append_debug(RvAppend *a, const RvDwarfOutput *d) {
  return rv_append_section(a, ".debug_abbrev", &d->abbrev, 1) &&
         rv_append_section(a, ".debug_info", &d->info, 1) &&
         rv_append_section(a, ".debug_line", &d->line, 1) &&
         rv_append_section(a, ".debug_aranges", &d->aranges, 1) &&
         rv_append_section(a, ".debug_ranges", &d->ranges, 1) &&
         rv_append_section(a, ".debug_str", &d->str, 1) &&
         (d->loc.size == 0 ||
          rv_append_section(a, ".debug_loc", &d->loc, 1)) &&
         rv_append_section(a, ".debug_frame", &d->frame,
                           (size_t)a->xlen / 8);
}

static int rv_append_tables(RvAppend *a) {
  RiscvElfSection *names = &a->sections[a->header.shstrndx];
  size_t entry = riscv_elf_section_size(a->xlen);
  unsigned char bytes[64];
  size_t k;
  names->offset = a->out.size;
  names->size = a->names.size;
  if (!riscv_elf_buffer_put(&a->out, a->names.data, a->names.size) ||
      !riscv_elf_buffer_align(&a->out, 8)) {
    return 0;
  }
  a->header.shoff = a->out.size;
  for (k = 0; k < a->header.shnum; k++) {
    riscv_elf_encode_section(bytes, a->xlen, &a->sections[k]);
    if (!riscv_elf_buffer_put(&a->out, bytes, entry)) {
      return 0;
    }
  }
  for (k = 0; k < a->added_count; k++) {
    riscv_elf_encode_section(bytes, a->xlen, &a->added[k]);
    if (!riscv_elf_buffer_put(&a->out, bytes, entry)) {
      return 0;
    }
  }
  a->header.shnum = (uint16_t)(a->header.shnum + a->added_count);
  riscv_elf_encode_header(a->out.data, a->xlen, &a->header);
  return 1;
}

static int rv_append_object(const RvAppend *a, const char *linkage,
                            uint64_t *address) {
  size_t entry = riscv_elf_symbol_size(a->xlen);
  size_t k;
  for (k = 0; k < a->header.shnum; k++) {
    const RiscvElfSection *symtab = &a->sections[k];
    const RiscvElfSection *strtab;
    size_t s;
    if (symtab->type != RISCV_ELF_SHT_SYMTAB ||
        symtab->link >= a->header.shnum) {
      continue;
    }
    strtab = &a->sections[symtab->link];
    for (s = 1; s < symtab->size / entry; s++) {
      RiscvElfSymbol symbol;
      riscv_elf_decode_symbol(a->bytes + symtab->offset + s * entry, a->xlen,
                              &symbol);
      if ((symbol.info & 0xFu) == RISCV_ELF_STT_OBJECT &&
          symbol.name < strtab->size && symbol.shndx != 0 &&
          strcmp((const char *)a->bytes + strtab->offset + symbol.name,
                 linkage) == 0) {
        *address = symbol.value;
        return 1;
      }
    }
  }
  return 0;
}

static void rv_append_globals(const RvAppend *a, RvImageDebug *d) {
  RvDwarfTypes *t = &d->types;
  size_t kept = 0;
  size_t k;
  for (k = 0; k < t->global_count; k++) {
    RvDwarfGlobal g = t->globals[k];
    if (!rv_append_object(a, g.linkage, &g.address)) {
      free(g.name);
      free(g.linkage);
      continue;
    }
    t->globals[kept++] = g;
  }
  t->global_count = kept;
}

static int rv_append_build(RvAppend *a, RvImageDebug *d) {
  uint64_t *starts = calloc(d->function_count + 1, sizeof(*starts));
  int *found = calloc(d->function_count + 1, sizeof(*found));
  const RiscvElfSection *names = &a->sections[a->header.shstrndx];
  size_t keep = a->header.shoff + a->header.shnum *
                                      riscv_elf_section_size(a->xlen) ==
                        a->size
                    ? a->header.shoff
                    : a->size;
  RvDwarfOutput dwarf;
  size_t k;
  int ok = starts && found;
  memset(&dwarf, 0, sizeof(dwarf));
  for (k = 0; ok && k < d->function_count; k++) {
    found[k] = rv_append_symbol(a, &d->functions[k], &starts[k]);
  }
  if (ok) {
    rv_append_globals(a, d);
  }
  ok = ok && rv_image_rebase(d, starts, found) &&
       rv_image_build(d, a->xlen, &dwarf) &&
       riscv_elf_buffer_put(&a->out, a->bytes, keep) &&
       riscv_elf_buffer_put(&a->names, a->bytes + names->offset,
                            names->size) &&
       rv_append_debug(a, &dwarf) && rv_append_tables(a);
  rv_dwarf_free(&dwarf);
  free(starts);
  free(found);
  return ok;
}

int riscv_image_annotate(const char *path, char *error, size_t error_size) {
  RvImageDebug *d = rv_image_take_pending();
  RvAppend a;
  int ok;
  if (!d) {
    return 1;
  }
  memset(&a, 0, sizeof(a));
  ok = rv_append_read(&a, path) && rv_append_parse(&a);
  if (!ok) {
    rv_append_fail(error, error_size,
                   "could not read back '%s' to add its debug information",
                   path);
  } else if (!rv_append_build(&a, d) ||
             !riscv_elf_buffer_save(&a.out, path, 1)) {
    ok = rv_append_fail(error, error_size,
                        "could not add debug information to '%s'", path);
  }
  rv_image_debug_free(d);
  riscv_elf_buffer_free(&a.out);
  riscv_elf_buffer_free(&a.names);
  free(a.sections);
  free(a.bytes);
  return ok;
}
