#ifndef LINKER_RISCV_LINK_H
#define LINKER_RISCV_LINK_H

#include <stddef.h>
#include <stdint.h>

#define RISCV_LINK_DEFAULT_BASE 0x10000u
#define RISCV_LINK_PAGE 0x1000u

typedef struct {
  uint64_t image_base;
  const char *entry;
  int strip_symbols;
  int pie;
  int shared;
  int export_dynamic;
  const char *soname;
  const char *interp;
  const char *runpath;
} RiscvLinkOptions;

int riscv_link_executable(const char *const *objects, size_t object_count,
                          const char *output, const RiscvLinkOptions *options,
                          char *error, size_t error_capacity);

int riscv_link_undefined_names(const char *object, char ***names,
                               size_t *count, char *error,
                               size_t error_capacity);

int riscv_link_library_wants(const char *library, char ***names,
                             size_t *count, char *error,
                             size_t error_capacity);

void riscv_link_free_names(char **names, size_t count);

#endif
