#ifndef IR_LEAK_RECORD_H
#define IR_LEAK_RECORD_H

#include "ir.h"

int ir_leak_record_instrument(IRProgram *program, size_t *out_sites);

#endif
