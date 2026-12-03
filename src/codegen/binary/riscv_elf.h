#ifndef CODEGEN_BINARY_RISCV_ELF_H
#define CODEGEN_BINARY_RISCV_ELF_H

#include "codegen/binary_emitter.h"

#include <stddef.h>
#include <stdint.h>

#define RISCV_ELF_MACHINE 243u
#define RISCV_ELF_FLAG_RVC 0x1u
#define RISCV_ELF_FLAG_FLOAT_ABI 0x6u
#define RISCV_ELF_FLAG_RVE 0x8u
#define RISCV_ELF_FLAG_TSO 0x10u

#define RISCV_ELF_ET_REL 1u
#define RISCV_ELF_ET_EXEC 2u
#define RISCV_ELF_ET_DYN 3u

#define RISCV_ELF_SHT_NULL 0u
#define RISCV_ELF_SHT_PROGBITS 1u
#define RISCV_ELF_SHT_SYMTAB 2u
#define RISCV_ELF_SHT_STRTAB 3u
#define RISCV_ELF_SHT_RELA 4u
#define RISCV_ELF_SHT_DYNAMIC 6u
#define RISCV_ELF_SHT_NOBITS 8u

#define RISCV_ELF_SHF_WRITE 0x1u
#define RISCV_ELF_SHF_ALLOC 0x2u
#define RISCV_ELF_SHF_EXECINSTR 0x4u
#define RISCV_ELF_SHF_TLS 0x400u

#define RISCV_ELF_SHN_UNDEF 0u
#define RISCV_ELF_SHN_ABS 0xFFF1u
#define RISCV_ELF_SHN_COMMON 0xFFF2u

#define RISCV_ELF_STB_LOCAL 0u
#define RISCV_ELF_STB_GLOBAL 1u
#define RISCV_ELF_STB_WEAK 2u
#define RISCV_ELF_STT_NOTYPE 0u
#define RISCV_ELF_STT_OBJECT 1u
#define RISCV_ELF_STT_FUNC 2u
#define RISCV_ELF_STT_SECTION 3u
#define RISCV_ELF_STT_FILE 4u
#define RISCV_ELF_STT_TLS 6u

#define RISCV_ELF_PT_LOAD 1u
#define RISCV_ELF_PT_DYNAMIC 2u
#define RISCV_ELF_PT_TLS 7u
#define RISCV_ELF_PT_GNU_STACK 0x6474E551u
#define RISCV_ELF_PF_X 1u
#define RISCV_ELF_PF_W 2u
#define RISCV_ELF_PF_R 4u

#define RISCV_ELF_R_NONE 0u
#define RISCV_ELF_R_32 1u
#define RISCV_ELF_R_64 2u
#define RISCV_ELF_R_JAL 17u
#define RISCV_ELF_R_CALL 18u
#define RISCV_ELF_R_CALL_PLT 19u
#define RISCV_ELF_R_PCREL_HI20 23u
#define RISCV_ELF_R_PCREL_LO12_I 24u
#define RISCV_ELF_R_PCREL_LO12_S 25u

typedef struct {
  unsigned char *data;
  size_t size;
  size_t capacity;
  int failed;
} RiscvElfBuffer;

typedef struct {
  uint16_t type;
  uint16_t machine;
  uint64_t entry;
  uint64_t phoff;
  uint64_t shoff;
  uint32_t flags;
  uint16_t phnum;
  uint16_t shnum;
  uint16_t shstrndx;
} RiscvElfHeader;

typedef struct {
  uint32_t name;
  uint32_t type;
  uint64_t flags;
  uint64_t addr;
  uint64_t offset;
  uint64_t size;
  uint32_t link;
  uint32_t info;
  uint64_t addralign;
  uint64_t entsize;
} RiscvElfSection;

typedef struct {
  uint32_t name;
  uint64_t value;
  uint64_t size;
  unsigned char info;
  unsigned char other;
  uint16_t shndx;
} RiscvElfSymbol;

typedef struct {
  uint64_t offset;
  uint32_t symbol;
  uint32_t type;
  int64_t addend;
} RiscvElfRela;

typedef struct {
  uint32_t type;
  uint32_t flags;
  uint64_t offset;
  uint64_t vaddr;
  uint64_t filesz;
  uint64_t memsz;
  uint64_t align;
} RiscvElfSegment;

void riscv_elf_buffer_init(RiscvElfBuffer *buffer);
void riscv_elf_buffer_free(RiscvElfBuffer *buffer);
int riscv_elf_buffer_reserve(RiscvElfBuffer *buffer, size_t extra);
int riscv_elf_buffer_put(RiscvElfBuffer *buffer, const void *bytes,
                         size_t size);
int riscv_elf_buffer_zeros(RiscvElfBuffer *buffer, size_t size);
int riscv_elf_buffer_align(RiscvElfBuffer *buffer, size_t alignment);
int riscv_elf_buffer_string(RiscvElfBuffer *buffer, const char *text,
                            uint32_t *offset);
int riscv_elf_buffer_save(const RiscvElfBuffer *buffer, const char *path,
                          int executable);

uint64_t riscv_elf_read(const unsigned char *bytes, size_t size);
void riscv_elf_write(unsigned char *bytes, uint64_t value, size_t size);

size_t riscv_elf_header_size(int xlen);
size_t riscv_elf_section_size(int xlen);
size_t riscv_elf_symbol_size(int xlen);
size_t riscv_elf_rela_size(int xlen);
size_t riscv_elf_segment_size(int xlen);

void riscv_elf_encode_header(unsigned char *out, int xlen,
                             const RiscvElfHeader *header);
void riscv_elf_encode_section(unsigned char *out, int xlen,
                              const RiscvElfSection *section);
void riscv_elf_encode_symbol(unsigned char *out, int xlen,
                             const RiscvElfSymbol *symbol);
void riscv_elf_encode_rela(unsigned char *out, int xlen,
                           const RiscvElfRela *rela);
void riscv_elf_encode_segment(unsigned char *out, int xlen,
                              const RiscvElfSegment *segment);

int riscv_elf_decode_header(const unsigned char *in, size_t size, int *xlen,
                            RiscvElfHeader *header);
void riscv_elf_decode_section(const unsigned char *in, int xlen,
                              RiscvElfSection *section);
void riscv_elf_decode_symbol(const unsigned char *in, int xlen,
                             RiscvElfSymbol *symbol);
void riscv_elf_decode_rela(const unsigned char *in, int xlen,
                           RiscvElfRela *rela);

const char *riscv_elf_relocation_name(uint32_t type);
int riscv_elf_is_linux_layout_symbol(const char *name);

int riscv_elf_patch_upper(unsigned char *site, int64_t displacement);
void riscv_elf_patch_lower(unsigned char *site, int64_t displacement,
                           int store_form);

int riscv_elf_write_object(const BinaryEmitter *emitter, int xlen,
                           unsigned flags, const RiscvElfBuffer *attributes,
                           int split, const char *path, char *error,
                           size_t error_capacity);

#endif
