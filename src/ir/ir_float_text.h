#ifndef IR_FLOAT_TEXT_H
#define IR_FLOAT_TEXT_H

#include <stddef.h>
#include <stdint.h>

char *ir_float_fixed_text(uint64_t bits, int precision, size_t *length);
int ir_float_parse_text(const char *text, size_t length, uint64_t *bits);
char *ir_float_integer_text(uint64_t value, int negative, int base,
                            int upper, size_t *length);
char *ir_float_pad_text(const char *text, size_t length, long long spec,
                        size_t *out_length);

#endif
