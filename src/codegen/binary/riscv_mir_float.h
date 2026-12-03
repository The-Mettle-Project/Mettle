#ifndef CODEGEN_BINARY_RISCV_MIR_FLOAT_H
#define CODEGEN_BINARY_RISCV_MIR_FLOAT_H

#include "codegen/binary/riscv_mir.h"

int rm_float_field(const RmInst *in, unsigned field);
int rm_float_present(const RmFunc *m);
unsigned char *rm_float_classes(const RmFunc *m);
int rm_float_consistent(RmFunc *m, const unsigned char *cls, char *why,
                        size_t size);
int rm_float_pairs(RmFunc *m, const unsigned char *cls);
int rm_float_constants(RmFunc *m);
int rm_float_direct(RmFunc *m);
int rm_float_unshare(RmFunc *m);
int rm_float_lower(RmFunc *m, int check, int d, char *why, size_t size);

#endif
