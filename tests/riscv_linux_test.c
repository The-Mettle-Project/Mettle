#include "codegen/binary/riscv.h"
#include "linker/riscv_link.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define T_ET_REL 1
#define T_ET_EXEC 2
#define T_SHT_PROGBITS 1
#define T_SHT_SYMTAB 2
#define T_SHT_STRTAB 3
#define T_SHT_RELA 4
#define T_SHT_NOBITS 8
#define T_SHF_WRITE 1u
#define T_SHF_ALLOC 2u
#define T_SHF_EXEC 4u
#define T_SHN_UNDEF 0
#define T_SHN_ABS 0xFFF1
#define T_STB_LOCAL 0
#define T_STB_GLOBAL 1
#define T_STB_WEAK 2
#define T_STT_NOTYPE 0
#define T_STT_OBJECT 1
#define T_STT_FUNC 2
#define T_PT_LOAD 1u
#define T_PT_GNU_STACK 0x6474E551u
#define T_PF_X 1u
#define T_PF_W 2u
#define T_PF_R 4u
#define T_EM_RISCV 243
#define T_EF_RVC 1u
#define T_EF_FLOAT_ABI 6u
#define T_EF_RVE 8u
#define T_R_32 1u
#define T_R_64 2u
#define T_R_JAL 17u
#define T_R_CALL_PLT 19u
#define T_R_PCREL_HI20 23u
#define T_R_PCREL_LO12_I 24u
#define T_R_PCREL_LO12_S 25u
#define T_R_HI20 26u
#define T_R_TLS_GD_HI20 22u
#define T_R_GOT32_PCREL 41u
#define T_R_SET_ULEB128 60u
#define T_BASE 0x10000u
#define T_PAGE 0x1000u

static int g_pass = 0;
static int g_fail = 0;

static void check(int ok, const char *fmt, ...) {
  va_list ap;
  if (ok) {
    g_pass++;
    return;
  }
  g_fail++;
  if (g_fail > 40) {
    return;
  }
  printf("FAIL: ");
  va_start(ap, fmt);
  vprintf(fmt, ap);
  va_end(ap);
  printf("\n");
}

typedef struct {
  unsigned char *bytes;
  size_t size;
} Blob;

static int read_blob(const char *path, Blob *blob) {
  FILE *file = fopen(path, "rb");
  long size;
  blob->bytes = NULL;
  blob->size = 0;
  if (!file) {
    return 0;
  }
  if (fseek(file, 0, SEEK_END) != 0 || (size = ftell(file)) < 0 ||
      fseek(file, 0, SEEK_SET) != 0) {
    fclose(file);
    return 0;
  }
  blob->bytes = malloc((size_t)size + 1);
  blob->size = (size_t)size;
  if (!blob->bytes || fread(blob->bytes, 1, blob->size, file) != blob->size) {
    fclose(file);
    return 0;
  }
  fclose(file);
  return 1;
}

static int write_blob(const char *path, const Blob *blob) {
  FILE *file = fopen(path, "wb");
  int ok;
  if (!file) {
    return 0;
  }
  ok = fwrite(blob->bytes, 1, blob->size, file) == blob->size;
  return fclose(file) == 0 && ok;
}

static uint64_t rd(const unsigned char *p, int bytes) {
  uint64_t value = 0;
  int i;
  for (i = 0; i < bytes; i++) {
    value |= (uint64_t)p[i] << (8 * i);
  }
  return value;
}

static void wr(unsigned char *p, uint64_t value, int bytes) {
  int i;
  for (i = 0; i < bytes; i++) {
    p[i] = (unsigned char)(value >> (8 * i));
  }
}

typedef struct {
  uint32_t name, type, link, info;
  uint64_t flags, addr, offset, size, align, entsize;
  size_t header_at;
} Sec;

typedef struct {
  uint32_t name;
  uint64_t value, size;
  unsigned bind, type;
  unsigned shndx;
  size_t entry_at;
} Sym;

typedef struct {
  uint64_t offset;
  uint32_t sym, type;
  int64_t addend;
  size_t entry_at;
} Rel;

typedef struct {
  uint32_t type, flags;
  uint64_t offset, vaddr, paddr, filesz, memsz, align;
} Seg;

typedef struct {
  const char *path;
  Blob blob;
  int xlen;
  unsigned type, machine, flags, ehsize, phentsize, phnum, shentsize, shnum,
      shstrndx;
  uint64_t entry, phoff, shoff;
  Sec *secs;
  Seg *segs;
  Sym *syms;
  size_t nsyms;
  size_t symtab;
  size_t first_global;
} Elf;

static int parse_header(Elf *e) {
  const unsigned char *b = e->blob.bytes;
  const unsigned char *p;
  int w;
  if (e->blob.size < 52 || memcmp(b, "\177ELF", 4) != 0) {
    return 0;
  }
  e->xlen = b[4] == 2 ? 64 : (b[4] == 1 ? 32 : 0);
  if (!e->xlen || b[5] != 1 || b[6] != 1) {
    return 0;
  }
  w = e->xlen / 8;
  e->type = (unsigned)rd(b + 16, 2);
  e->machine = (unsigned)rd(b + 18, 2);
  if (rd(b + 20, 4) != 1) {
    return 0;
  }
  p = b + 24;
  e->entry = rd(p, w);
  e->phoff = rd(p + w, w);
  e->shoff = rd(p + 2 * w, w);
  p += 3 * w;
  e->flags = (unsigned)rd(p, 4);
  e->ehsize = (unsigned)rd(p + 4, 2);
  e->phentsize = (unsigned)rd(p + 6, 2);
  e->phnum = (unsigned)rd(p + 8, 2);
  e->shentsize = (unsigned)rd(p + 10, 2);
  e->shnum = (unsigned)rd(p + 12, 2);
  e->shstrndx = (unsigned)rd(p + 14, 2);
  return 1;
}

static int parse_sections(Elf *e) {
  int w = e->xlen / 8;
  unsigned i;
  if (e->shoff + (uint64_t)e->shnum * e->shentsize > e->blob.size ||
      e->shentsize != (e->xlen == 64 ? 64u : 40u)) {
    return 0;
  }
  e->secs = calloc(e->shnum + 1u, sizeof(Sec));
  for (i = 0; i < e->shnum; i++) {
    const unsigned char *p =
        e->blob.bytes + e->shoff + (size_t)i * e->shentsize;
    Sec *s = &e->secs[i];
    s->header_at = (size_t)(p - e->blob.bytes);
    s->name = (uint32_t)rd(p, 4);
    s->type = (uint32_t)rd(p + 4, 4);
    s->flags = rd(p + 8, w);
    s->addr = rd(p + 8 + w, w);
    s->offset = rd(p + 8 + 2 * w, w);
    s->size = rd(p + 8 + 3 * w, w);
    s->link = (uint32_t)rd(p + 8 + 4 * w, 4);
    s->info = (uint32_t)rd(p + 12 + 4 * w, 4);
    s->align = rd(p + 16 + 4 * w, w);
    s->entsize = rd(p + 16 + 5 * w, w);
    if (s->type != T_SHT_NOBITS && s->type != 0 &&
        s->offset + s->size > e->blob.size) {
      return 0;
    }
  }
  return 1;
}

static int parse_segments(Elf *e) {
  unsigned i;
  if (e->phnum == 0) {
    return 1;
  }
  if (e->phoff + (uint64_t)e->phnum * e->phentsize > e->blob.size ||
      e->phentsize != (e->xlen == 64 ? 56u : 32u)) {
    return 0;
  }
  e->segs = calloc(e->phnum + 1u, sizeof(Seg));
  for (i = 0; i < e->phnum; i++) {
    const unsigned char *p =
        e->blob.bytes + e->phoff + (size_t)i * e->phentsize;
    Seg *s = &e->segs[i];
    s->type = (uint32_t)rd(p, 4);
    if (e->xlen == 64) {
      s->flags = (uint32_t)rd(p + 4, 4);
      s->offset = rd(p + 8, 8);
      s->vaddr = rd(p + 16, 8);
      s->paddr = rd(p + 24, 8);
      s->filesz = rd(p + 32, 8);
      s->memsz = rd(p + 40, 8);
      s->align = rd(p + 48, 8);
    } else {
      s->offset = rd(p + 4, 4);
      s->vaddr = rd(p + 8, 4);
      s->paddr = rd(p + 12, 4);
      s->filesz = rd(p + 16, 4);
      s->memsz = rd(p + 20, 4);
      s->flags = (uint32_t)rd(p + 24, 4);
      s->align = rd(p + 28, 4);
    }
  }
  return 1;
}

static int parse_symbols(Elf *e) {
  size_t entry = e->xlen == 64 ? 24 : 16;
  unsigned i;
  size_t k;
  e->symtab = 0;
  for (i = 1; i < e->shnum; i++) {
    if (e->secs[i].type == T_SHT_SYMTAB) {
      if (e->symtab) {
        return 0;
      }
      e->symtab = i;
    }
  }
  if (!e->symtab) {
    return 1;
  }
  if (e->secs[e->symtab].entsize != entry) {
    return 0;
  }
  e->nsyms = (size_t)(e->secs[e->symtab].size / entry);
  e->first_global = e->secs[e->symtab].info;
  e->syms = calloc(e->nsyms + 1, sizeof(Sym));
  for (k = 0; k < e->nsyms; k++) {
    const unsigned char *p =
        e->blob.bytes + e->secs[e->symtab].offset + k * entry;
    Sym *s = &e->syms[k];
    unsigned info;
    s->entry_at = (size_t)(p - e->blob.bytes);
    s->name = (uint32_t)rd(p, 4);
    if (e->xlen == 64) {
      info = p[4];
      s->shndx = (unsigned)rd(p + 6, 2);
      s->value = rd(p + 8, 8);
      s->size = rd(p + 16, 8);
    } else {
      s->value = rd(p + 4, 4);
      s->size = rd(p + 8, 4);
      info = p[12];
      s->shndx = (unsigned)rd(p + 14, 2);
    }
    s->bind = info >> 4;
    s->type = info & 15;
  }
  return 1;
}

static int parse_elf(const char *path, Elf *e) {
  memset(e, 0, sizeof(*e));
  e->path = path;
  return read_blob(path, &e->blob) && parse_header(e) && parse_sections(e) &&
         parse_segments(e) && parse_symbols(e);
}

static const char *str_at(const Elf *e, unsigned table, uint64_t at) {
  const Sec *s;
  if (table >= e->shnum) {
    return "";
  }
  s = &e->secs[table];
  if (s->type != T_SHT_STRTAB || at >= s->size ||
      e->blob.bytes[s->offset + s->size - 1] != 0) {
    return "";
  }
  return (const char *)e->blob.bytes + s->offset + at;
}

static const char *sec_name(const Elf *e, unsigned index) {
  return str_at(e, e->shstrndx, e->secs[index].name);
}

static const char *sym_name(const Elf *e, size_t index) {
  return str_at(e, e->secs[e->symtab].link, e->syms[index].name);
}

static size_t rel_count(const Elf *e, unsigned section) {
  return (size_t)(e->secs[section].size / (e->xlen == 64 ? 24 : 12));
}

static Rel rel_at(const Elf *e, unsigned section, size_t index) {
  size_t entry = e->xlen == 64 ? 24 : 12;
  const unsigned char *p =
      e->blob.bytes + e->secs[section].offset + index * entry;
  Rel r;
  r.entry_at = (size_t)(p - e->blob.bytes);
  if (e->xlen == 64) {
    uint64_t info = rd(p + 8, 8);
    r.offset = rd(p, 8);
    r.sym = (uint32_t)(info >> 32);
    r.type = (uint32_t)info;
    r.addend = (int64_t)rd(p + 16, 8);
  } else {
    uint32_t info = (uint32_t)rd(p + 4, 4);
    r.offset = rd(p, 4);
    r.sym = info >> 8;
    r.type = info & 255;
    r.addend = (int32_t)rd(p + 8, 4);
  }
  return r;
}

static int find_section(const Elf *e, const char *name) {
  unsigned i;
  for (i = 1; i < e->shnum; i++) {
    if (strcmp(sec_name(e, i), name) == 0) {
      return (int)i;
    }
  }
  return -1;
}

static void check_file_header(const Elf *e, int xlen, unsigned type) {
  check(e->xlen == xlen, "%s: ELF class is for RV%d, expected RV%d", e->path,
        e->xlen, xlen);
  check(e->type == type, "%s: e_type %u, expected %u", e->path, e->type, type);
  check(e->machine == T_EM_RISCV, "%s: e_machine %u, expected 243", e->path,
        e->machine);
  check(e->ehsize == (xlen == 64 ? 64u : 52u), "%s: e_ehsize %u", e->path,
        e->ehsize);
  check((e->flags & T_EF_FLOAT_ABI) == 0, "%s: e_flags 0x%x does not say "
        "soft-float", e->path, e->flags);
  check((e->flags & T_EF_RVE) == 0, "%s: e_flags 0x%x says RVE", e->path,
        e->flags);
  check((e->flags & ~T_EF_RVC) == 0, "%s: e_flags 0x%x has bits beyond RVC",
        e->path, e->flags);
  check(e->shstrndx < e->shnum &&
            e->secs[e->shstrndx].type == T_SHT_STRTAB,
        "%s: e_shstrndx %u is not a string table", e->path, e->shstrndx);
  check(e->secs[0].type == 0 && e->secs[0].size == 0 && e->secs[0].offset == 0,
        "%s: section 0 is not the null section", e->path);
}

static int has_compressed(const Elf *e, const Sec *text) {
  uint64_t at = 0;
  while (at + 2 <= text->size) {
    uint32_t parcel = (uint32_t)rd(e->blob.bytes + text->offset + at, 2);
    int length = riscv_instruction_length(parcel);
    if (length == 2) {
      return 1;
    }
    at += length > 0 ? (uint64_t)length : 2;
  }
  return 0;
}

static int named(const char *name, const char *base) {
  size_t n = strlen(base);
  return strncmp(name, base, n) == 0 && (name[n] == '\0' || name[n] == '.');
}

static void check_content_section(const Elf *e, unsigned i) {
  const Sec *s = &e->secs[i];
  const char *name = sec_name(e, i);
  uint64_t want = 0;
  uint32_t type = T_SHT_PROGBITS;
  if (named(name, ".text")) {
    want = T_SHF_ALLOC | T_SHF_EXEC;
    check(s->align >= 2, "%s: .text is aligned to %llu", e->path,
          (unsigned long long)s->align);
    if (!(e->flags & T_EF_RVC)) {
      check(s->size % 4 == 0 && !has_compressed(e, s),
            "%s: e_flags lacks RVC but .text has 16-bit instructions",
            e->path);
    }
  } else if (named(name, ".rodata")) {
    want = T_SHF_ALLOC;
  } else if (named(name, ".data")) {
    want = T_SHF_ALLOC | T_SHF_WRITE;
  } else if (named(name, ".bss")) {
    want = T_SHF_ALLOC | T_SHF_WRITE;
    type = T_SHT_NOBITS;
  } else {
    return;
  }
  check(s->type == type, "%s: %s has type %u", e->path, name, s->type);
  check(s->flags == want, "%s: %s has flags 0x%llx, expected 0x%llx", e->path,
        name, (unsigned long long)s->flags, (unsigned long long)want);
  check(s->align != 0 && (s->align & (s->align - 1)) == 0,
        "%s: %s alignment %llu is not a power of two", e->path, name,
        (unsigned long long)s->align);
  check(s->type == T_SHT_NOBITS || s->offset % s->align == 0,
        "%s: %s starts at file offset 0x%llx, not on its alignment", e->path,
        name, (unsigned long long)s->offset);
}

static void check_symbol_table(const Elf *e, int relocatable) {
  size_t k;
  const Sec *t;
  if (!e->symtab) {
    check(!relocatable, "%s: no symbol table", e->path);
    return;
  }
  t = &e->secs[e->symtab];
  check(t->link < e->shnum && e->secs[t->link].type == T_SHT_STRTAB,
        "%s: .symtab's sh_link is not a string table", e->path);
  check(e->first_global >= 1 && e->first_global <= e->nsyms,
        "%s: .symtab's sh_info %zu is out of range", e->path, e->first_global);
  check(e->nsyms > 0 && e->syms[0].name == 0 && e->syms[0].shndx == 0 &&
            e->syms[0].value == 0,
        "%s: symbol 0 is not the null symbol", e->path);
  for (k = 1; k < e->nsyms; k++) {
    const Sym *s = &e->syms[k];
    const char *name = sym_name(e, k);
    check((k < e->first_global) == (s->bind == T_STB_LOCAL),
          "%s: symbol %zu '%s' has binding %u on the wrong side of sh_info",
          e->path, k, name, s->bind);
    check(s->bind == T_STB_LOCAL || s->bind == T_STB_GLOBAL ||
              s->bind == T_STB_WEAK,
          "%s: symbol '%s' has binding %u", e->path, name, s->bind);
    check(name[0] != '\0', "%s: symbol %zu has no name", e->path, k);
    if (s->shndx == T_SHN_UNDEF) {
      check(relocatable && s->bind == T_STB_GLOBAL && s->value == 0,
            "%s: undefined symbol '%s' is malformed", e->path, name);
      continue;
    }
    if (s->shndx == T_SHN_ABS) {
      continue;
    }
    check(s->shndx < e->shnum, "%s: symbol '%s' names section %u", e->path,
          name, s->shndx);
    if (s->shndx >= e->shnum) {
      continue;
    }
    if (relocatable) {
      check(s->value <= e->secs[s->shndx].size &&
                s->size <= e->secs[s->shndx].size - s->value,
            "%s: symbol '%s' (0x%llx+%llu) runs past section '%s'", e->path,
            name, (unsigned long long)s->value, (unsigned long long)s->size,
            sec_name(e, s->shndx));
    } else {
      const Sec *in = &e->secs[s->shndx];
      check(s->value >= in->addr && s->value <= in->addr + in->size,
            "%s: symbol '%s' at 0x%llx is outside '%s'", e->path, name,
            (unsigned long long)s->value, sec_name(e, s->shndx));
    }
    check(s->type == T_STT_NOTYPE || s->type == T_STT_OBJECT ||
              s->type == T_STT_FUNC,
          "%s: symbol '%s' has type %u", e->path, name, s->type);
    if (s->type == T_STT_FUNC) {
      check((e->secs[s->shndx].flags & T_SHF_EXEC) != 0,
            "%s: function '%s' is not in an executable section", e->path,
            name);
    }
  }
}

static uint32_t word_at(const Elf *e, const Sec *s, uint64_t offset) {
  return (uint32_t)rd(e->blob.bytes + s->offset + offset, 4);
}

static int decode_at(const Elf *e, const Sec *s, uint64_t offset,
                     RiscvInst *inst) {
  return offset + 4 <= s->size &&
         riscv_decode(e->xlen, word_at(e, s, offset), inst);
}

static RiscvFormat format_of(const RiscvInst *inst) {
  return riscv_op_info(inst->op)->format;
}

static long upper_for(const Elf *e, unsigned rela, const Rel *lower) {
  const Sym *label;
  size_t i;
  if (lower->sym >= e->nsyms) {
    return -1;
  }
  label = &e->syms[lower->sym];
  if (label->shndx != e->secs[rela].info) {
    return -1;
  }
  for (i = 0; i < rel_count(e, rela); i++) {
    Rel r = rel_at(e, rela, i);
    if (r.type == T_R_PCREL_HI20 && r.offset == label->value) {
      return (long)i;
    }
  }
  return -1;
}

static void check_object_relocation(const Elf *e, unsigned rela, size_t index) {
  Rel r = rel_at(e, rela, index);
  const Sec *target = &e->secs[e->secs[rela].info];
  const char *where = sec_name(e, e->secs[rela].info);
  int in_code = (target->flags & T_SHF_EXEC) != 0;
  RiscvInst a;
  RiscvInst b;
  check(r.sym > 0 && r.sym < e->nsyms, "%s: relocation %zu of %s names "
        "symbol %u", e->path, index, where, r.sym);
  if (r.sym == 0 || r.sym >= e->nsyms) {
    return;
  }
  switch (r.type) {
  case T_R_64:
  case T_R_32:
    check(!in_code, "%s: an absolute address in code at %s+0x%llx", e->path,
          where, (unsigned long long)r.offset);
    check(r.type == (e->xlen == 64 ? T_R_64 : T_R_32),
          "%s: relocation type %u is the wrong width for RV%d", e->path,
          r.type, e->xlen);
    check(r.offset + (uint64_t)e->xlen / 8 <= target->size,
          "%s: address relocation at %s+0x%llx runs past the section",
          e->path, where, (unsigned long long)r.offset);
    break;
  case T_R_CALL_PLT:
    check(in_code && decode_at(e, target, r.offset, &a) &&
              decode_at(e, target, r.offset + 4, &b) &&
              a.op == RISCV_OP_AUIPC && b.op == RISCV_OP_JALR &&
              b.rs1 == a.rd && a.imm == 0 && b.imm == 0,
          "%s: R_RISCV_CALL_PLT at %s+0x%llx is not on an unpatched auipc "
          "and jalr through the same register",
          e->path, where, (unsigned long long)r.offset);
    break;
  case T_R_JAL:
    check(in_code && decode_at(e, target, r.offset, &a) &&
              a.op == RISCV_OP_JAL && a.imm == 0,
          "%s: R_RISCV_JAL at %s+0x%llx is not on an unpatched jal", e->path,
          where, (unsigned long long)r.offset);
    break;
  case T_R_PCREL_HI20:
    check(in_code && decode_at(e, target, r.offset, &a) &&
              a.op == RISCV_OP_AUIPC && a.imm == 0,
          "%s: R_RISCV_PCREL_HI20 at %s+0x%llx is not on an unpatched auipc",
          e->path, where, (unsigned long long)r.offset);
    break;
  case T_R_PCREL_LO12_I:
  case T_R_PCREL_LO12_S: {
    long upper = upper_for(e, rela, &r);
    int ok = in_code && decode_at(e, target, r.offset, &a);
    check(ok, "%s: PCREL_LO12 at %s+0x%llx is not on an instruction", e->path,
          where, (unsigned long long)r.offset);
    if (ok && r.type == T_R_PCREL_LO12_S) {
      check(format_of(&a) == RISCV_FMT_S,
            "%s: R_RISCV_PCREL_LO12_S at %s+0x%llx is on '%s', not a store",
            e->path, where, (unsigned long long)r.offset,
            riscv_op_info(a.op)->mnemonic);
    } else if (ok) {
      check(format_of(&a) == RISCV_FMT_I || format_of(&a) == RISCV_FMT_LOAD,
            "%s: R_RISCV_PCREL_LO12_I at %s+0x%llx is on '%s'", e->path, where,
            (unsigned long long)r.offset, riscv_op_info(a.op)->mnemonic);
    }
    check(r.addend == 0, "%s: PCREL_LO12 at %s+0x%llx has addend %lld",
          e->path, where, (unsigned long long)r.offset, (long long)r.addend);
    check(upper >= 0, "%s: PCREL_LO12 at %s+0x%llx names '%s', which marks "
          "no PCREL_HI20 in this section", e->path, where,
          (unsigned long long)r.offset, sym_name(e, r.sym));
    check(e->syms[r.sym].bind == T_STB_LOCAL,
          "%s: the label '%s' of a PCREL_LO12 is not local", e->path,
          sym_name(e, r.sym));
    if (ok && upper >= 0) {
      Rel hi = rel_at(e, rela, (size_t)upper);
      decode_at(e, target, hi.offset, &b);
      check(a.rs1 == b.rd, "%s: PCREL_LO12 at %s+0x%llx uses %s as its base, "
            "and its auipc wrote %s", e->path, where,
            (unsigned long long)r.offset, riscv_reg_name(a.rs1),
            riscv_reg_name(b.rd));
    }
    break;
  }
  default:
    check(0, "%s: relocation type %u at %s+0x%llx is not one the object "
          "writer is documented to emit", e->path, r.type, where,
          (unsigned long long)r.offset);
    break;
  }
}

static void check_relocation_tables(const Elf *e) {
  unsigned i;
  size_t k;
  for (i = 1; i < e->shnum; i++) {
    const Sec *s = &e->secs[i];
    char want[80];
    if (s->type != T_SHT_RELA) {
      check(s->type != 9, "%s: section '%s' is SHT_REL", e->path,
            sec_name(e, i));
      continue;
    }
    check(s->link == e->symtab, "%s: %s's sh_link is not .symtab", e->path,
          sec_name(e, i));
    check(s->entsize == (e->xlen == 64 ? 24u : 12u) &&
              s->size % (e->xlen == 64 ? 24u : 12u) == 0,
          "%s: %s has entry size %llu", e->path, sec_name(e, i),
          (unsigned long long)s->entsize);
    check(s->info > 0 && s->info < e->shnum &&
              (e->secs[s->info].flags & T_SHF_ALLOC) &&
              e->secs[s->info].type == T_SHT_PROGBITS,
          "%s: %s relocates section %u, which holds no bytes", e->path,
          sec_name(e, i), s->info);
    if (s->info == 0 || s->info >= e->shnum) {
      continue;
    }
    snprintf(want, sizeof(want), ".rela%s", sec_name(e, s->info));
    check(strcmp(want, sec_name(e, i)) == 0, "%s: '%s' relocates '%s'",
          e->path, sec_name(e, i), sec_name(e, s->info));
    for (k = 0; k < rel_count(e, i); k++) {
      check_object_relocation(e, i, k);
    }
  }
}

static int has_text(const Elf *e) {
  unsigned i;
  for (i = 1; i < e->shnum; i++) {
    if (named(sec_name(e, i), ".text")) {
      return 1;
    }
  }
  return 0;
}

static int check_object(const char *path, int xlen) {
  Elf e;
  unsigned i;
  if (!parse_elf(path, &e)) {
    check(0, "%s: not a well-formed ELF file", path);
    return 0;
  }
  check_file_header(&e, xlen, T_ET_REL);
  check(e.phnum == 0 && e.entry == 0, "%s: an object has program headers or "
        "an entry point", path);
  check(has_text(&e), "%s: no .text", path);
  for (i = 1; i < e.shnum; i++) {
    check(e.secs[i].addr == 0, "%s: section '%s' has an address", path,
          sec_name(&e, i));
    check_content_section(&e, i);
  }
  check_symbol_table(&e, 1);
  check_relocation_tables(&e);
  return 1;
}

static const Seg *segment_holding(const Elf *e, uint64_t addr, uint64_t size) {
  unsigned i;
  for (i = 0; i < e->phnum; i++) {
    const Seg *s = &e->segs[i];
    if (s->type == T_PT_LOAD && addr >= s->vaddr &&
        addr + size <= s->vaddr + s->memsz) {
      return s;
    }
  }
  return NULL;
}

static void check_segments(const Elf *e) {
  unsigned i;
  unsigned loads = 0;
  unsigned stacks = 0;
  uint64_t last_end = 0;
  for (i = 0; i < e->phnum; i++) {
    const Seg *s = &e->segs[i];
    if (s->type == T_PT_GNU_STACK) {
      stacks++;
      check((s->flags & T_PF_X) == 0, "%s: the stack is executable", e->path);
      continue;
    }
    check(s->type == T_PT_LOAD, "%s: program header %u has type 0x%x",
          e->path, i, s->type);
    if (s->type != T_PT_LOAD) {
      continue;
    }
    loads++;
    check(s->align == T_PAGE, "%s: segment %u is aligned to 0x%llx", e->path,
          i, (unsigned long long)s->align);
    check(s->offset % T_PAGE == s->vaddr % T_PAGE,
          "%s: segment %u: file offset 0x%llx and address 0x%llx differ "
          "within the page", e->path, i, (unsigned long long)s->offset,
          (unsigned long long)s->vaddr);
    check(s->filesz <= s->memsz, "%s: segment %u has more file bytes than "
          "memory", e->path, i);
    check(s->offset + s->filesz <= e->blob.size,
          "%s: segment %u runs past the file", e->path, i);
    check(s->vaddr >= last_end, "%s: segment %u at 0x%llx overlaps the page "
          "of the one before it", e->path, i, (unsigned long long)s->vaddr);
    check((s->flags & T_PF_R) != 0, "%s: segment %u is not readable", e->path,
          i);
    check(!((s->flags & T_PF_W) && (s->flags & T_PF_X)),
          "%s: segment %u is writable and executable", e->path, i);
    check(s->vaddr == s->paddr, "%s: segment %u has a different physical "
          "address", e->path, i);
    last_end = (s->vaddr + s->memsz + T_PAGE - 1) / T_PAGE * T_PAGE;
  }
  check(loads >= 1, "%s: no loadable segment", e->path);
  check(stacks == 1, "%s: %u PT_GNU_STACK headers", e->path, stacks);
  check(e->segs[0].type == T_PT_LOAD && e->segs[0].offset == 0 &&
            e->segs[0].flags == (T_PF_R | T_PF_X) &&
            e->segs[0].vaddr % T_PAGE == 0,
        "%s: the first segment is not the headers and code, readable and "
        "executable, from file offset 0", e->path);
}

static void check_output_section(const Elf *e, const char *name,
                                 uint32_t flags) {
  int index = find_section(e, name);
  const Sec *s;
  const Seg *seg;
  check(index > 0, "%s: no %s section", e->path, name);
  if (index <= 0) {
    return;
  }
  s = &e->secs[index];
  check_content_section(e, (unsigned)index);
  if (s->size == 0) {
    return;
  }
  seg = segment_holding(e, s->addr, s->size);
  check(seg != NULL, "%s: %s (0x%llx, %llu bytes) is in no segment", e->path,
        name, (unsigned long long)s->addr, (unsigned long long)s->size);
  if (!seg) {
    return;
  }
  check(seg->flags == flags, "%s: %s is in a segment with flags %u, expected "
        "%u", e->path, name, seg->flags, flags);
  check(s->addr % s->align == 0, "%s: %s at 0x%llx is not on its alignment",
        e->path, name, (unsigned long long)s->addr);
  if (s->type == T_SHT_NOBITS) {
    check(s->addr >= seg->vaddr + seg->filesz,
          "%s: .bss at 0x%llx overlaps the segment's file bytes (which end "
          "at 0x%llx)", e->path, (unsigned long long)s->addr,
          (unsigned long long)(seg->vaddr + seg->filesz));
    check(s->addr + s->size == seg->vaddr + seg->memsz,
          "%s: the writable segment's memory ends at 0x%llx, .bss at 0x%llx",
          e->path, (unsigned long long)(seg->vaddr + seg->memsz),
          (unsigned long long)(s->addr + s->size));
  } else {
    check(s->addr - seg->vaddr == s->offset - seg->offset,
          "%s: %s is at file offset 0x%llx, which its segment maps elsewhere",
          e->path, name, (unsigned long long)s->offset);
    check(s->addr + s->size <= seg->vaddr + seg->filesz,
          "%s: %s runs past its segment's file bytes", e->path, name);
  }
}

static void check_data_segment(const Elf *e) {
  int data = find_section(e, ".data");
  int bss = find_section(e, ".bss");
  const Seg *seg;
  if (data <= 0 || bss <= 0 ||
      (e->secs[data].size == 0 && e->secs[bss].size == 0)) {
    return;
  }
  seg = segment_holding(e, e->secs[bss].size ? e->secs[bss].addr
                                             : e->secs[data].addr, 1);
  if (!seg) {
    return;
  }
  check(seg->filesz == e->secs[data].size,
        "%s: the writable segment has %llu file bytes and .data is %llu",
        e->path, (unsigned long long)seg->filesz,
        (unsigned long long)e->secs[data].size);
  check(seg->memsz - seg->filesz >= e->secs[bss].size,
        "%s: the writable segment leaves %llu bytes for a .bss of %llu",
        e->path, (unsigned long long)(seg->memsz - seg->filesz),
        (unsigned long long)e->secs[bss].size);
}

static const Sym *find_symbol(const Elf *e, const char *name, unsigned bind) {
  size_t k;
  for (k = 1; k < e->nsyms; k++) {
    if (e->syms[k].bind == bind && e->syms[k].shndx != T_SHN_UNDEF &&
        strcmp(sym_name(e, k), name) == 0) {
      return &e->syms[k];
    }
  }
  return NULL;
}

static void check_executable_file(const Elf *e, int xlen) {
  int text = find_section(e, ".text");
  check_file_header(e, xlen, T_ET_EXEC);
  check(e->phnum >= 2 && e->phoff == e->ehsize,
        "%s: the program headers do not follow the file header", e->path);
  if (e->phnum < 1) {
    return;
  }
  check_segments(e);
  check_output_section(e, ".text", T_PF_R | T_PF_X);
  check_output_section(e, ".rodata", T_PF_R);
  check_output_section(e, ".data", T_PF_R | T_PF_W);
  check_output_section(e, ".bss", T_PF_R | T_PF_W);
  check_data_segment(e);
  if (text > 0) {
    const Sec *s = &e->secs[text];
    check(e->entry >= s->addr && e->entry < s->addr + s->size &&
              e->entry % 2 == 0,
          "%s: the entry point 0x%llx is not an instruction address in "
          ".text", e->path, (unsigned long long)e->entry);
    check(e->segs[0].vaddr + e->segs[0].filesz == s->addr + s->size,
          "%s: the code segment does not end with .text", e->path);
  }
  check_symbol_table(e, 0);
  if (e->symtab) {
    const Sym *start = find_symbol(e, "_start", T_STB_GLOBAL);
    const Sym *crash = find_symbol(e, "mettle_crash_start", T_STB_GLOBAL);
    check((start && start->value == e->entry) ||
              (crash && crash->value == e->entry),
          "%s: the entry point is neither _start nor mettle_crash_start",
          e->path);
  }
}

static int check_executable(const char *path, int xlen) {
  Elf e;
  if (!parse_elf(path, &e)) {
    check(0, "%s: not a well-formed ELF file", path);
    return 0;
  }
  check_executable_file(&e, xlen);
  if (strstr(path, "symbols_")) {
    check(e.symtab != 0 && find_symbol(&e, "main", T_STB_GLOBAL) != NULL,
          "%s: built with -g, and it has no symbol table with main in it",
          path);
  } else {
    check(e.symtab == 0, "%s: built without a debug option, and it carries "
          "a symbol table", path);
  }
  check(e.segs && e.segs[0].vaddr == T_BASE, "%s: the image does not load at "
        "0x%x", path, T_BASE);
  return 1;
}

#define KIND_TEXT 0
#define KIND_RODATA 1
#define KIND_DATA 2
#define KIND_BSS 3

typedef struct {
  Elf *objects;
  size_t count;
  uint64_t **placed;
  int **kind;
  Elf exe;
  uint64_t out_addr[4];
  uint64_t out_size[4];
  uint64_t out_offset[4];
  int xlen;
  int padded;
} Link;

static int kind_of(const Sec *s) {
  if (!(s->flags & T_SHF_ALLOC)) {
    return -1;
  }
  if (s->type == T_SHT_NOBITS) {
    return KIND_BSS;
  }
  if (s->flags & T_SHF_EXEC) {
    return KIND_TEXT;
  }
  return (s->flags & T_SHF_WRITE) ? KIND_DATA : KIND_RODATA;
}

static int winner(const Link *l, const char *name, size_t *object,
                  size_t *symbol);

static int kept_by_name(const char *name) {
  static const char *const kept[] = {".init", ".fini", ".ctors", ".dtors",
                                     ".preinit_array", ".note"};
  size_t i;
  for (i = 0; i < sizeof(kept) / sizeof(kept[0]); i++) {
    if (strncmp(name, kept[i], strlen(kept[i])) == 0) {
      return 1;
    }
  }
  return 0;
}

static int mark_live(const Link *l, unsigned char **live, size_t object,
                     size_t symbol) {
  const Elf *o = &l->objects[object];
  const Sym *s = &o->syms[symbol];
  size_t i = object;
  size_t k = symbol;
  if (s->bind != T_STB_LOCAL && !winner(l, sym_name(o, symbol), &i, &k)) {
    return 0;
  }
  s = &l->objects[i].syms[k];
  if (s->shndx == T_SHN_UNDEF || s->shndx >= l->objects[i].shnum ||
      live[i][s->shndx]) {
    return 0;
  }
  live[i][s->shndx] = 1;
  return 1;
}

static int mark_root(const Link *l, unsigned char **live, const char *name) {
  size_t i;
  size_t k;
  return winner(l, name, &i, &k) && mark_live(l, live, i, k);
}

static int follow(const Link *l, unsigned char **live) {
  int grew = 0;
  size_t i;
  unsigned k;
  size_t r;
  for (i = 0; i < l->count; i++) {
    const Elf *o = &l->objects[i];
    for (k = 1; k < o->shnum; k++) {
      if (o->secs[k].type != T_SHT_RELA || o->secs[k].info >= o->shnum ||
          !live[i][o->secs[k].info]) {
        continue;
      }
      for (r = 0; r < rel_count(o, k); r++) {
        Rel rel = rel_at(o, k, r);
        if (rel.sym > 0 && rel.sym < o->nsyms) {
          grew |= mark_live(l, live, i, rel.sym);
        }
      }
    }
  }
  return grew;
}

static unsigned char **sweep(const Link *l) {
  unsigned char **live = calloc(l->count + 1, sizeof(*live));
  size_t i;
  unsigned k;
  for (i = 0; i < l->count; i++) {
    const Elf *o = &l->objects[i];
    live[i] = calloc(o->shnum + 1u, 1);
    for (k = 1; k < o->shnum; k++) {
      live[i][k] = kept_by_name(sec_name(o, k));
    }
  }
  mark_root(l, live, "_start");
  mark_root(l, live, "mettle_linux_tls_entry");
  mark_root(l, live, "mettle_linux_pie_entry");
  while (follow(l, live)) {
  }
  return live;
}

static void lay_out(Link *l) {
  static const char *const names[4] = {".text", ".rodata", ".data", ".bss"};
  uint64_t size[4] = {0, 0, 0, 0};
  unsigned char **live = sweep(l);
  size_t i;
  unsigned k;
  for (i = 0; i < l->count; i++) {
    Elf *o = &l->objects[i];
    l->placed[i] = calloc(o->shnum + 1u, sizeof(uint64_t));
    l->kind[i] = calloc(o->shnum + 1u, sizeof(int));
    for (k = 0; k < o->shnum; k++) {
      int kind = live[i][k] ? kind_of(&o->secs[k]) : -1;
      uint64_t align = o->secs[k].align ? o->secs[k].align : 1;
      l->kind[i][k] = kind;
      if (kind < 0) {
        continue;
      }
      if (size[kind] % align != 0 && o->secs[k].size != 0) {
        l->padded++;
      }
      size[kind] = (size[kind] + align - 1) / align * align;
      l->placed[i][k] = size[kind];
      size[kind] += o->secs[k].size;
    }
    free(live[i]);
  }
  free(live);
  for (k = 0; k < 4; k++) {
    int index = find_section(&l->exe, names[k]);
    check(index > 0, "the linked program has no %s section", names[k]);
    if (index <= 0) {
      continue;
    }
    l->out_addr[k] = l->exe.secs[index].addr;
    l->out_offset[k] = l->exe.secs[index].offset;
    l->out_size[k] = l->exe.secs[index].size;
    check(l->out_size[k] == size[k], "%s is %llu bytes in the program; the "
          "objects' sections add up to %llu", names[k],
          (unsigned long long)l->out_size[k], (unsigned long long)size[k]);
  }
}

static int defined_address(const Link *l, size_t object, size_t symbol,
                           uint64_t *address) {
  const Elf *o = &l->objects[object];
  const Sym *s = &o->syms[symbol];
  if (s->shndx == T_SHN_ABS) {
    *address = s->value;
    return 1;
  }
  if (s->shndx == T_SHN_UNDEF || s->shndx >= o->shnum ||
      l->kind[object][s->shndx] < 0) {
    return 0;
  }
  *address = l->out_addr[l->kind[object][s->shndx]] +
             l->placed[object][s->shndx] + s->value;
  return 1;
}

static int winner_in(const Link *l, const char *name, unsigned bind,
                     size_t *object, size_t *symbol) {
  size_t i;
  size_t k;
  for (i = 0; i < l->count; i++) {
    const Elf *other = &l->objects[i];
    for (k = other->first_global; k < other->nsyms; k++) {
      if (other->syms[k].shndx != T_SHN_UNDEF &&
          other->syms[k].bind == bind &&
          strcmp(sym_name(other, k), name) == 0) {
        *object = i;
        *symbol = k;
        return 1;
      }
    }
  }
  return 0;
}

static int winner(const Link *l, const char *name, size_t *object,
                  size_t *symbol) {
  return winner_in(l, name, T_STB_GLOBAL, object, symbol) ||
         winner_in(l, name, T_STB_WEAK, object, symbol);
}

static int symbol_address(const Link *l, size_t object, size_t symbol,
                          uint64_t *address) {
  const Elf *o = &l->objects[object];
  size_t i;
  size_t k;
  if (o->syms[symbol].bind == T_STB_LOCAL) {
    return defined_address(l, object, symbol, address);
  }
  if (!winner(l, sym_name(o, symbol), &i, &k)) {
    if (strcmp(sym_name(o, symbol), "__global_pointer$") == 0) {
      *address = l->out_addr[KIND_DATA] + 0x800u;
      return 1;
    }
    return 0;
  }
  return defined_address(l, i, k, address);
}

static const unsigned char *exe_bytes(const Link *l, size_t object,
                                      unsigned section, uint64_t offset) {
  int kind = l->kind[object][section];
  return l->exe.blob.bytes + l->out_offset[kind] + l->placed[object][section] +
         offset;
}

static uint64_t place_of(const Link *l, size_t object, unsigned section,
                         uint64_t offset) {
  return l->out_addr[l->kind[object][section]] + l->placed[object][section] +
         offset;
}

static int64_t wrap(const Link *l, uint64_t value) {
  return l->xlen == 32 ? (int64_t)(int32_t)(uint32_t)value : (int64_t)value;
}

static int decode_exe(const Link *l, const unsigned char *at, RiscvInst *inst) {
  return riscv_decode(l->xlen, (uint32_t)rd(at, 4), inst);
}

static void check_pair(const Link *l, size_t object, unsigned section,
                       uint64_t upper_at, uint64_t lower_at, uint64_t target,
                       const char *what, const char *name) {
  RiscvInst hi;
  RiscvInst lo;
  int64_t want = wrap(l, target - place_of(l, object, section, upper_at));
  int64_t got;
  if (!decode_exe(l, exe_bytes(l, object, section, upper_at), &hi) ||
      !decode_exe(l, exe_bytes(l, object, section, lower_at), &lo) ||
      hi.op != RISCV_OP_AUIPC) {
    check(0, "%s: %s to '%s' at %s+0x%llx does not decode as an auipc pair",
          l->objects[object].path, what, name,
          sec_name(&l->objects[object], section),
          (unsigned long long)upper_at);
    return;
  }
  got = wrap(l, (uint64_t)(hi.imm * 4096 + lo.imm));
  check(got == want, "%s: %s to '%s' at %s+0x%llx: the instructions reach "
        "%lld bytes away, the symbol is %lld bytes away (auipc %lld, low "
        "part %lld)", l->objects[object].path, what, name,
        sec_name(&l->objects[object], section), (unsigned long long)upper_at,
        (long long)got, (long long)want, (long long)hi.imm, (long long)lo.imm);
}

static void check_linked_relocation(const Link *l, size_t object,
                                    unsigned rela, size_t index,
                                    size_t *checked) {
  const Elf *o = &l->objects[object];
  Rel r = rel_at(o, rela, index);
  unsigned section = o->secs[rela].info;
  const char *name = sym_name(o, r.sym);
  uint64_t target = 0;
  if (r.type == T_R_PCREL_LO12_I || r.type == T_R_PCREL_LO12_S) {
    long upper = upper_for(o, rela, &r);
    Rel hi;
    if (upper < 0) {
      check(0, "%s: a PCREL_LO12 has no PCREL_HI20", o->path);
      return;
    }
    hi = rel_at(o, rela, (size_t)upper);
    if (!symbol_address(l, object, hi.sym, &target)) {
      check(0, "%s: '%s' has no address", o->path, sym_name(o, hi.sym));
      return;
    }
    check_pair(l, object, section, hi.offset, r.offset,
               target + (uint64_t)hi.addend, "PCREL_HI20/LO12",
               sym_name(o, hi.sym));
    (*checked)++;
    return;
  }
  if (!symbol_address(l, object, r.sym, &target)) {
    check(0, "%s: '%s' has no address in the linked program", o->path, name);
    return;
  }
  target += (uint64_t)r.addend;
  if (r.type == T_R_CALL_PLT) {
    check_pair(l, object, section, r.offset, r.offset + 4, target, "CALL_PLT",
               name);
  } else if (r.type == T_R_JAL) {
    RiscvInst jal;
    int64_t want = wrap(l, target - place_of(l, object, section, r.offset));
    check(decode_exe(l, exe_bytes(l, object, section, r.offset), &jal) &&
              jal.op == RISCV_OP_JAL && jal.imm == want,
          "%s: JAL to '%s' at %s+0x%llx does not reach %lld bytes away",
          o->path, name, sec_name(o, section), (unsigned long long)r.offset,
          (long long)want);
  } else if (r.type == T_R_PCREL_HI20) {
    RiscvInst hi;
    int64_t want = wrap(l, target - place_of(l, object, section, r.offset));
    check(decode_exe(l, exe_bytes(l, object, section, r.offset), &hi) &&
              hi.op == RISCV_OP_AUIPC &&
              hi.imm == ((want + 0x800) >> 12),
          "%s: PCREL_HI20 to '%s' at %s+0x%llx carries %lld, expected %lld",
          o->path, name, sec_name(o, section), (unsigned long long)r.offset,
          (long long)hi.imm, (long long)((want + 0x800) >> 12));
  } else if (r.type == T_R_64 || r.type == T_R_32) {
    int bytes = r.type == T_R_64 ? 8 : 4;
    uint64_t got = rd(exe_bytes(l, object, section, r.offset), bytes);
    uint64_t want = bytes == 8 ? target : (uint32_t)target;
    check(got == want, "%s: the address of '%s' at %s+0x%llx is 0x%llx, "
          "expected 0x%llx", o->path, name, sec_name(o, section),
          (unsigned long long)r.offset, (unsigned long long)got,
          (unsigned long long)want);
  } else {
    check(0, "%s: relocation type %u is not one this test knows", o->path,
          r.type);
  }
  (*checked)++;
}

static void check_untouched(const Link *l, size_t object, unsigned section) {
  const Elf *o = &l->objects[object];
  const Sec *s = &o->secs[section];
  unsigned char *covered = calloc((size_t)s->size + 9, 1);
  const unsigned char *linked = exe_bytes(l, object, section, 0);
  const unsigned char *before = o->blob.bytes + s->offset;
  uint64_t at;
  unsigned i;
  size_t k;
  size_t differing = 0;
  for (i = 1; i < o->shnum; i++) {
    if (o->secs[i].type != T_SHT_RELA || o->secs[i].info != section) {
      continue;
    }
    for (k = 0; k < rel_count(o, i); k++) {
      Rel r = rel_at(o, i, k);
      size_t width = r.type == T_R_CALL_PLT ? 8 : (r.type == T_R_64 ? 8 : 4);
      RiscvInst was;
      RiscvInst now;
      if (r.offset + width > s->size) {
        continue;
      }
      memset(covered + r.offset, 1, width);
      if (r.type == T_R_64 || r.type == T_R_32) {
        continue;
      }
      if (riscv_decode(l->xlen, (uint32_t)rd(before + r.offset, 4), &was) &&
          riscv_decode(l->xlen, (uint32_t)rd(linked + r.offset, 4), &now)) {
        check(was.op == now.op && was.rd == now.rd && was.rs1 == now.rs1 &&
                  was.rs2 == now.rs2,
              "%s: the instruction at %s+0x%llx changed its operation or "
              "registers when it was relocated", o->path, sec_name(o, section),
              (unsigned long long)r.offset);
      }
    }
  }
  for (at = 0; at < s->size; at++) {
    if (!covered[at] && linked[at] != before[at]) {
      differing++;
    }
  }
  check(differing == 0, "%s: %zu bytes of %s that no relocation covers "
        "differ in the linked program", o->path, differing,
        sec_name(o, section));
  free(covered);
}

static void check_global_symbols(const Link *l) {
  size_t i;
  size_t k;
  size_t compared = 0;
  for (i = 0; i < l->count; i++) {
    const Elf *o = &l->objects[i];
    for (k = o->first_global; k < o->nsyms; k++) {
      const Sym *linked;
      uint64_t want = 0;
      size_t at;
      size_t slot;
      if (o->syms[k].shndx == T_SHN_UNDEF ||
          !winner(l, sym_name(o, k), &at, &slot) || at != i || slot != k ||
          !defined_address(l, i, k, &want)) {
        continue;
      }
      linked = find_symbol(&l->exe, sym_name(o, k), o->syms[k].bind);
      check(linked && linked->value == want, "'%s' of %s is at 0x%llx in the "
            "program's symbol table, expected 0x%llx", sym_name(o, k), o->path,
            (unsigned long long)(linked ? linked->value : 0),
            (unsigned long long)want);
      compared++;
    }
  }
  check(compared > 0, "the objects define no global symbol to compare");
}

static size_t check_all_relocations(const Link *l) {
  size_t checked = 0;
  size_t i;
  unsigned s;
  size_t k;
  for (i = 0; i < l->count; i++) {
    const Elf *o = &l->objects[i];
    for (s = 1; s < o->shnum; s++) {
      if (l->kind[i][s] >= 0 && l->kind[i][s] != KIND_BSS) {
        check_untouched(l, i, s);
      }
      if (o->secs[s].type != T_SHT_RELA ||
          l->kind[i][o->secs[s].info] < 0) {
        continue;
      }
      for (k = 0; k < rel_count(o, s); k++) {
        check_linked_relocation(l, i, s, k, &checked);
      }
    }
  }
  return checked;
}

static void check_bss(const Link *l) {
  int bss = find_section(&l->exe, ".bss");
  const Seg *seg;
  if (bss <= 0 || l->exe.secs[bss].size == 0) {
    return;
  }
  seg = segment_holding(&l->exe, l->exe.secs[bss].addr,
                        l->exe.secs[bss].size);
  check(seg != NULL && (seg->flags & T_PF_W),
        "the program's .bss is not in a writable segment");
  if (seg) {
    check(seg->memsz - seg->filesz >= l->out_size[KIND_BSS],
          "the writable segment has %llu bytes beyond the file and the "
          "objects need %llu of .bss",
          (unsigned long long)(seg->memsz - seg->filesz),
          (unsigned long long)l->out_size[KIND_BSS]);
    check(l->exe.secs[bss].addr >= seg->vaddr + seg->filesz,
          ".bss overlaps bytes the file initialises");
  }
}

static int link_objects(const char *const *paths, size_t count,
                        const char *output, char *error, size_t capacity) {
  RiscvLinkOptions options;
  memset(&options, 0, sizeof(options));
  return riscv_link_executable(paths, count, output, &options, error,
                               capacity);
}

static void expect_refusal(const char *what, const char *const *paths,
                           size_t count, const char *output,
                           const char *needle) {
  char error[2048] = {0};
  int linked = link_objects(paths, count, output, error, sizeof(error));
  check(!linked, "%s: the link succeeded", what);
  check(strstr(error, needle) != NULL, "%s: the refusal does not name '%s': "
        "%s", what, needle, error);
  if (!linked) {
    FILE *left = fopen(output, "rb");
    check(left == NULL, "%s: a refused link left an output file", what);
    if (left) {
      fclose(left);
    }
  }
  remove(output);
}

static int retyped_copy(const Elf *o, const char *path, uint32_t from,
                        uint32_t to) {
  Blob copy;
  unsigned i;
  size_t k;
  int done = 0;
  copy.size = o->blob.size;
  copy.bytes = malloc(copy.size);
  memcpy(copy.bytes, o->blob.bytes, copy.size);
  for (i = 1; i < o->shnum && !done; i++) {
    if (o->secs[i].type != T_SHT_RELA) {
      continue;
    }
    for (k = 0; k < rel_count(o, i) && !done; k++) {
      Rel r = rel_at(o, i, k);
      if (r.type != from) {
        continue;
      }
      if (o->xlen == 64) {
        wr(copy.bytes + r.entry_at + 8, ((uint64_t)r.sym << 32) | to, 8);
      } else {
        wr(copy.bytes + r.entry_at + 4, ((uint64_t)r.sym << 8) | to, 4);
      }
      done = 1;
    }
  }
  done = done && write_blob(path, &copy);
  free(copy.bytes);
  return done;
}

static int patched_copy(const Elf *o, const char *path, size_t at,
                        uint64_t value, int bytes) {
  Blob copy;
  int ok;
  copy.size = o->blob.size;
  copy.bytes = malloc(copy.size);
  memcpy(copy.bytes, o->blob.bytes, copy.size);
  wr(copy.bytes + at, value, bytes);
  ok = write_blob(path, &copy);
  free(copy.bytes);
  return ok;
}

static void check_refusals(const Link *l, const char *workdir,
                           const char *const *paths) {
  static const struct {
    uint32_t type;
    const char *name;
  } outside[] = {{T_R_JAL, "R_RISCV_JAL"},
                 {T_R_HI20, "R_RISCV_HI20"},
                 {T_R_TLS_GD_HI20, "R_RISCV_TLS_GD_HI20"},
                 {T_R_GOT32_PCREL, "R_RISCV_GOT32_PCREL"},
                 {T_R_SET_ULEB128, "R_RISCV_SET_ULEB128"}};
  const Elf *first = &l->objects[l->count - 1];
  size_t slot = l->count - 1;
  const char **again = calloc(l->count + 2, sizeof(*again));
  char copy[1024];
  char output[1024];
  size_t i;
  size_t global = 0;
  snprintf(copy, sizeof(copy), "%s/refused.o", workdir);
  snprintf(output, sizeof(output), "%s/refused.out", workdir);
  for (i = 0; i < l->count; i++) {
    again[i] = paths[i];
  }
  again[slot] = copy;
  for (i = 0; i < sizeof(outside) / sizeof(outside[0]); i++) {
    if (!retyped_copy(first, copy, T_R_CALL_PLT, outside[i].type)) {
      check(0, "the program's object has no R_RISCV_CALL_PLT to retype");
      continue;
    }
    expect_refusal(outside[i].name, again, l->count, output, outside[i].name);
  }
  if (patched_copy(first, copy, 18, 62, 2)) {
    expect_refusal("an x86-64 object", again, l->count, output, "RISC-V");
  }
  if (patched_copy(first, copy, 16, T_ET_EXEC, 2)) {
    expect_refusal("an executable as input", again, l->count, output,
                   "relocatable");
  }
  if (l->count > 1 && patched_copy(first, copy, first->xlen == 64 ? 48 : 36,
                                   first->flags | 4u, 4)) {
    expect_refusal("an lp64d or ilp32d object beside a soft-float one", again,
                   l->count, output, "calling convention");
  }
  for (i = first->first_global; i < first->nsyms; i++) {
    if (first->syms[i].shndx != T_SHN_UNDEF) {
      global = i;
      break;
    }
  }
  if (global) {
    again[slot] = paths[slot];
    again[l->count] = paths[slot];
    expect_refusal("an object given twice", again, l->count + 1, output,
                   sym_name(first, global));
  }
  if (l->count > 1) {
    const Elf *library = &l->objects[0];
    const char *needed = NULL;
    for (i = library->first_global; i < library->nsyms; i++) {
      if (library->syms[i].shndx == T_SHN_UNDEF) {
        needed = sym_name(library, i);
        break;
      }
    }
    check(needed != NULL, "the library object leaves nothing undefined, so "
          "it does not show a symbol the link cannot find");
    if (needed) {
      expect_refusal("the library object alone", &paths[0], 1, output,
                     needed);
    }
    expect_refusal("the program without its library", &paths[slot], 1, output,
                   "is not defined by any object");
  }
  free(again);
}

static int check_link(int xlen, const char *workdir, const char *const *paths,
                      size_t count) {
  Link l;
  char output[1024];
  char error[2048] = {0};
  size_t i;
  size_t checked;
  memset(&l, 0, sizeof(l));
  l.xlen = xlen;
  l.count = count;
  l.objects = calloc(count, sizeof(Elf));
  l.placed = calloc(count, sizeof(*l.placed));
  l.kind = calloc(count, sizeof(*l.kind));
  for (i = 0; i < count; i++) {
    if (!parse_elf(paths[i], &l.objects[i]) || !l.objects[i].symtab) {
      check(0, "%s: not a well-formed object", paths[i]);
      return 0;
    }
  }
  snprintf(output, sizeof(output), "%s/linked.out", workdir);
  if (!link_objects(paths, count, output, error, sizeof(error))) {
    check(0, "the link failed: %s", error);
    return 0;
  }
  if (!parse_elf(output, &l.exe)) {
    check(0, "%s: the linker's output is not a well-formed ELF file", output);
    return 0;
  }
  check_executable_file(&l.exe, xlen);
  check(l.exe.symtab != 0, "the linked program has no symbol table");
  lay_out(&l);
  check(l.padded > 0, "no section of this link needed padding to its "
        "alignment, so the alignment rule went unchecked; give the first "
        "object a section whose size is not a multiple of 8");
  if (g_fail == 0 && l.exe.symtab) {
    uint64_t start = 0;
    size_t program = count - 1;
    const Sym *linked = find_symbol(&l.exe, "_start", T_STB_GLOBAL);
    check_global_symbols(&l);
    checked = check_all_relocations(&l);
    check(checked >= 8, "only %zu relocations were there to check", checked);
    check_bss(&l);
    check(linked && l.exe.entry == linked->value, "e_entry is not _start");
    for (i = 0; i < l.objects[program].nsyms; i++) {
      if (strcmp(sym_name(&l.objects[program], i), "_start") == 0 &&
          defined_address(&l, program, i, &start)) {
        check(l.exe.entry == start, "e_entry is 0x%llx and the program's "
              "_start is laid out at 0x%llx",
              (unsigned long long)l.exe.entry, (unsigned long long)start);
      }
    }
    check(start != 0, "the last object does not define _start");
    printf("link: %zu relocations recomputed, %d placements padded\n", checked,
           l.padded);
  }
  check_refusals(&l, workdir, paths);
  remove(output);
  return 1;
}

int main(int argc, char **argv) {
  int xlen = argc > 2 ? atoi(argv[2]) : 0;
  int i;
  if (argc < 4 || (xlen != 32 && xlen != 64)) {
    fprintf(stderr, "usage: riscv_linux_test object|executable <32|64> "
                    "<file>...\n       riscv_linux_test link <32|64> "
                    "<workdir> <library.o> <program.o>\n");
    return 2;
  }
  if (strcmp(argv[1], "object") == 0) {
    for (i = 3; i < argc; i++) {
      check_object(argv[i], xlen);
    }
  } else if (strcmp(argv[1], "executable") == 0) {
    for (i = 3; i < argc; i++) {
      check_executable(argv[i], xlen);
    }
  } else if (strcmp(argv[1], "link") == 0 && argc >= 5) {
    check_link(xlen, argv[3], (const char *const *)&argv[4],
               (size_t)(argc - 4));
  } else {
    fprintf(stderr, "unknown mode '%s'\n", argv[1]);
    return 2;
  }
  printf("%d passed, %d failed\n", g_pass, g_fail);
  printf("RESULT: %s\n", g_fail == 0 ? "PASS" : "FAIL");
  return g_fail == 0 ? 0 : 1;
}
