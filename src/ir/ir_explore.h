#ifndef IR_EXPLORE_H
#define IR_EXPLORE_H

#include "ir.h"

typedef struct {
  SourceLocation location;
  char message[320];
  char input[160];
  size_t input_length;
  int leak;
} IRExploreFinding;

size_t ir_explore_program(IRProgram *program, double seconds, int systematic,
                          IRExploreFinding **out);

#endif
