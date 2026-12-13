#ifndef IR_BLOCK_CYCLES_H
#define IR_BLOCK_CYCLES_H

#include "ir.h"
#include <stddef.h>

typedef struct IRBlockCycles IRBlockCycles;

IRBlockCycles *ir_block_cycles_load(const char *path, const char *build,
                                    char *error, size_t error_size);
void ir_block_cycles_free(IRBlockCycles *cycles);

unsigned long long ir_block_cycles_key(const IRFunction *function,
                                       const IRBasicBlock *block,
                                       size_t index);

int ir_block_cycles_find(IRBlockCycles *cycles, unsigned long long key,
                         long long *most, long long *runs);
size_t ir_block_cycles_used(const IRBlockCycles *cycles);

int ir_block_cycles_instrument(IRProgram *program, const char *build,
                               size_t *blocks_out, char *error,
                               size_t error_size);

#endif
