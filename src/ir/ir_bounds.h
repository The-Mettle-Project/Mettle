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

typedef struct {
  size_t function_count;
  unsigned char **proven;
  size_t checks;
  size_t why[8];
  size_t removed;
  size_t removed_by_callers;
  size_t versioned;
  uint32_t **calls;
  size_t *direct_calls;
  unsigned char *taken;
} IRBoundsProofs;

void ir_bounds_check(const IRProgram *program, IRBoundsReport report,
                     void *context, IRBoundsProofs *proofs);
void ir_bounds_strip(IRProgram *program, IRBoundsProofs *proofs);
void ir_bounds_proofs_free(IRBoundsProofs *proofs);
size_t ir_bounds_version_loops(IRFunction *f);

#endif
