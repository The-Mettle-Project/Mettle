#ifndef CODEGEN_BINARY_RISCV_ANNOTATE_H
#define CODEGEN_BINARY_RISCV_ANNOTATE_H

#include "codegen/binary/riscv_ir_internal.h"

void riscv_annotate_configure(int enabled, const char *output,
                              const char *flat, const char *source, int lo,
                              int hi, const char *only, int hot);
int riscv_annotate_enabled(void);
void riscv_annotate_code(const RvProgram *p);
void riscv_annotate_flush(int ok);

#endif
