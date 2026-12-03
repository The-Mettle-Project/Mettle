#ifndef LINKER_RISCV_ARCHIVE_H
#define LINKER_RISCV_ARCHIVE_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
  const unsigned char *data;
  size_t size;
  size_t symbol_count;
  const char **symbol_names;
  uint64_t *symbol_members;
  const char *long_names;
  size_t long_names_size;
} RiscvArchive;

int riscv_archive_is(const unsigned char *data, size_t size);

int riscv_archive_open(RiscvArchive *archive, const unsigned char *data,
                       size_t size, const char **problem);

int riscv_archive_member(const RiscvArchive *archive, uint64_t offset,
                         const unsigned char **bytes, size_t *size,
                         char *name, size_t name_capacity);

void riscv_archive_close(RiscvArchive *archive);

#endif
