#ifndef IMPORT_RESOLVER_H
#define IMPORT_RESOLVER_H

#include "../error/error_reporter.h"
#include "../parser/ast.h"
#include <stddef.h>

typedef struct {
  const char **import_directories;
  size_t import_directory_count;
  const char *stdlib_directory;
  int target_is_elf;
  int target_is_macos;
  int target_is_arm64;
  int target_is_bare;
  int target_is_uefi;
  int target_riscv_linux_bits;
  int target_riscv_bare;
  /* 64 or 32 on any riscv target, linux or a board; 0 otherwise */
  int target_riscv_bits;
  const char *runtime_directory;
  int gpu_provider_metal;
  const char *board;
  const char *board_chip;
} ImportResolverOptions;

typedef void (*ImportPackageVisitor)(const char *name, const char *root,
                                     void *data);
void import_resolver_each_package(const char *file_path,
                                  ImportPackageVisitor visit, void *data);
int resolve_imports(ASTNode *program, const char *base_path,
                    ErrorReporter *reporter);
int resolve_imports_with_options(ASTNode *program, const char *base_path,
                                 ErrorReporter *reporter,
                                 const ImportResolverOptions *options);
char *import_resolver_read_embedded(const char *from_file, const char *path,
                                    size_t *length_out);

int resolve_imports_of_generated(ASTNode *fragment, const char *base_path,
                                 ErrorReporter *reporter);
int resolve_imports_isolated(ASTNode *program, const char *base_path,
                             ErrorReporter *reporter);

const char *import_resolver_method_name(const char *expected,
                                        const char *from_file,
                                        int expected_exists,
                                        const char **hidden_in);

const char *import_resolver_alias_holding(const char *file, const char *name);
const char *import_resolver_alias_module(const char *file, const char *alias);
int import_resolver_file_imports(const char *file, const char *module);

void import_resolver_strip_check_only(ASTNode *program);

const char *import_resolver_module_for_file(const char *resolved_path);
size_t import_resolver_file_count(void);
const char *import_resolver_file_at(size_t index);

#endif
