#ifndef MTLC_ARM64_ASM_H
#define MTLC_ARM64_ASM_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  ARM64_ASM_BINDING_STACK = 1,
  ARM64_ASM_BINDING_SYMBOL
} Arm64AsmBindingKind;

typedef struct {
  Arm64AsmBindingKind kind;
  int base;
  int64_t offset;
  int bytes;
  char *symbol;
} Arm64AsmBinding;

typedef enum {
  ARM64_ASM_FIXUP_CALL26 = 0,
  ARM64_ASM_FIXUP_JUMP26,
  ARM64_ASM_FIXUP_PAGE21,
  ARM64_ASM_FIXUP_ADD_LO12,
  ARM64_ASM_FIXUP_LDST_LO12,
  ARM64_ASM_FIXUP_ABS64
} Arm64AsmFixupKind;

typedef struct {
  char *symbol;
  size_t offset;
  Arm64AsmFixupKind kind;
  int ldst_shift;
  int64_t addend;
} Arm64AsmFixup;

typedef int (*Arm64AsmBindingResolver)(void *context, const char *name,
                                       Arm64AsmBinding *out, char *error,
                                       size_t error_size);

typedef struct {
  Arm64AsmBindingResolver resolve_binding;
  void *binding_context;
} Arm64AsmConfig;

typedef struct {
  unsigned char *code;
  size_t size;
  Arm64AsmFixup *fixups;
  size_t fixup_count;
} Arm64AsmResult;

int arm64_asm_assemble(const char *text, const Arm64AsmConfig *config,
                       Arm64AsmResult *result, char *error, size_t error_size,
                       int *error_line);

void arm64_asm_result_destroy(Arm64AsmResult *result);

#ifdef __cplusplus
}
#endif

#endif
