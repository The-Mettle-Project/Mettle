#ifndef CODEGEN_BINARY_RISCV_PGO_H
#define CODEGEN_BINARY_RISCV_PGO_H

#include "../../ir/ir.h"
#include <stddef.h>

int riscv_pgo_instrument(IRProgram *program, char *error, size_t error_size);
int riscv_pgo_use(const char *path, IRProgram *program, char *error,
                  size_t error_size);
int riscv_profile_instrument(IRProgram *program, int blocks, char *error,
                             size_t error_size);
int riscv_pgo_objective(const char *name, int current);

#endif
