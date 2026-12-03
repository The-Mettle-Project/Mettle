#ifndef CODEGEN_BINARY_RISCV_ASM_H
#define CODEGEN_BINARY_RISCV_ASM_H

#include "codegen/binary/riscv_emit.h"

#include <stddef.h>
#include <stdint.h>

typedef enum {
  RISCV_ASM_REF_NONE = 0,
  RISCV_ASM_REF_FRAME,
  RISCV_ASM_REF_SYMBOL,
  RISCV_ASM_REF_LABEL
} RiscvAsmRefKind;

typedef struct {
  RiscvAsmRefKind kind;
  int64_t offset;
  int label;
  const char *symbol;
} RiscvAsmRef;

typedef int (*RiscvAsmResolve)(void *context, const char *name, int binding,
                               RiscvAsmRef *out, char *error,
                               size_t capacity);

typedef struct {
  RiscvAsmResolve resolve;
  void *context;
} RiscvAsmEnv;

int riscv_asm_assemble(RiscvEmit *e, const char *text, const RiscvAsmEnv *env,
                       char *error, size_t capacity, int *line);

typedef void (*RiscvAsmNameVisitor)(void *context, const char *name);

int riscv_asm_each_name(const char *text, RiscvAsmNameVisitor visit,
                        void *context);

#endif
