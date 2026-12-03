#ifndef LINKER_RISCV_EXPORT_H
#define LINKER_RISCV_EXPORT_H

#include <stddef.h>

struct ASTNode;

int riscv_export_archive(const char *object, const char *archive,
                         char *error, size_t error_capacity);

int riscv_export_header(const struct ASTNode *program, const char *source,
                        const char *path, char *error, size_t error_capacity);

#endif
