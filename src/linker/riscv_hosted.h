#ifndef LINKER_RISCV_HOSTED_H
#define LINKER_RISCV_HOSTED_H

#include "ir/ir.h"

#include <stddef.h>
#include <stdint.h>

int riscv_hosted_is_object_path(const char *path);

void riscv_hosted_keep_runtime_apart(IRProgram *program);
void riscv_hosted_share_modules(IRProgram *program, const char *root);

int riscv_hosted_lock_heap(IRProgram *program);
int riscv_hosted_reaches_thread(IRProgram *program, int *reached);
int riscv_hosted_system_calls(IRProgram *program, int bits);
int riscv_hosted_needs_thread_locals(const char *const *link_arguments,
                                     size_t link_argument_count);
int riscv_hosted_thread_locals(IRProgram *program,
                               const char *const *link_arguments,
                               size_t link_argument_count);

int riscv_hosted_c_names(const IRProgram *program, int xlen,
                         const char *const *link_arguments,
                         size_t link_argument_count, char *error,
                         size_t error_capacity);
int riscv_hosted_c_name_narrow(const char *name);

#define RISCV_HOSTED_SPLIT 2

int riscv_hosted_write_object(const IRProgram *program, const char *path,
                              int xlen, int library, int pie,
                              int export_dynamic,
                              const char *const *link_arguments,
                              size_t link_argument_count, char *error,
                              size_t error_capacity);

char *riscv_hosted_find_archive(const char *name, const char *const *dirs,
                                size_t dir_count, char *error,
                                size_t error_capacity);

typedef struct {
  int shared;
  int export_dynamic;
  const char *soname;
  const char *interp;
  const char *runpath;
} RiscvHostedDynamic;

int riscv_hosted_link(const char *object, const char *executable,
                      const char *const *link_arguments,
                      size_t link_argument_count, uint64_t image_base,
                      int strip_symbols, int pie,
                      const RiscvHostedDynamic *dynamic, char *error,
                      size_t error_capacity);

#endif
