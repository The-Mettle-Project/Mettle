#ifndef IR_SOFT_FLOAT_H
#define IR_SOFT_FLOAT_H

#include "ir.h"

#include <stddef.h>

#define IR_SOFT_FLOAT_F32 1u
#define IR_SOFT_FLOAT_F64 2u
#define IR_SOFT_FLOAT_ALL (IR_SOFT_FLOAT_F32 | IR_SOFT_FLOAT_F64)
#define IR_SOFT_FLOAT_WORD32 4u
#define IR_SOFT_FLOAT_HARD32 8u
#define IR_SOFT_FLOAT_HARD64 16u
#define IR_SOFT_FLOAT_HARD16 32u
#define IR_SOFT_FLOAT_SOFT_WIDE 64u
#define IR_SOFT_FLOAT_FENV 128u
#define IR_SOFT_FLOAT_FUSED32 256u
#define IR_SOFT_FLOAT_FUSED64 512u

int ir_soft_float_legalize(IRProgram *program, unsigned widths, char *error,
                           size_t error_capacity);

#endif
