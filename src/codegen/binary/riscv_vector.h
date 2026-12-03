#ifndef CODEGEN_BINARY_RISCV_VECTOR_H
#define CODEGEN_BINARY_RISCV_VECTOR_H

#include "codegen/binary/riscv.h"

#include <stddef.h>
#include <stdint.h>

typedef enum {
  RVV_OPIVV = 0,
  RVV_OPFVV = 1,
  RVV_OPMVV = 2,
  RVV_OPIVI = 3,
  RVV_OPIVX = 4,
  RVV_OPFVF = 5,
  RVV_OPMVX = 6,
  RVV_OPCFG = 7,
  RVV_LOAD = 8,
  RVV_STORE = 9
} RiscvVectorCategory;

#define RVV_FLOAT 1u
#define RVV_MASK_DEST 2u
#define RVV_REDUCE 4u
#define RVV_WHOLE 8u
#define RVV_SEGMENT 16u
#define RVV_BYTES 32u

typedef struct {
  const char *name;
  unsigned char category;
  unsigned char funct6;
  const char *operands;
  unsigned char sub1;
  unsigned char sub2;
  unsigned char flags;
} RiscvVectorRow;

int riscv_vector_row_count(void);
const RiscvVectorRow *riscv_vector_row(int index);
int riscv_vector_known(const char *mnemonic);
int riscv_vector_assemble(const RiscvIsa *isa, const char *mnemonic,
                          const char *const *operands, int count,
                          uint32_t *word, char *error, size_t size);
int riscv_vector_format(const RiscvIsa *isa, uint32_t word, char *buffer,
                        size_t size);
int riscv_vector_vtype_text(unsigned vtype, char *buffer, size_t size);

#endif
