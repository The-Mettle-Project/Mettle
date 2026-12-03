#ifndef IR_INTERP_LAZY_H
#define IR_INTERP_LAZY_H

#include <stddef.h>

void *ir_interp_lazy_reserve(size_t size);
void ir_interp_lazy_release(void *memory, size_t size);

#endif
