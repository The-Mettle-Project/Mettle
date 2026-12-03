#ifndef IR_BOUNDS_H
#define IR_BOUNDS_H

#include "ir.h"

typedef struct {
  const char *code;
  const char *label;
  int certain;
  SourceLocation location;
  SourceLocation note_location;
  char message[400];
  char note[200];
  const char *suggestion;
} IRBoundsFinding;

typedef void (*IRBoundsReport)(void *context, const IRBoundsFinding *finding);

void ir_bounds_check(const IRProgram *program, IRBoundsReport report,
                     void *context);
void ir_bounds_strip(IRProgram *program);

#endif
