#ifndef IR_PRUNE_H
#define IR_PRUNE_H

#include "ir.h"

#include <stddef.h>

typedef size_t (*IRPruneAliases)(const char *name, const char **out,
                                 size_t capacity);

#define IR_PRUNE_UNREACHED 0
#define IR_PRUNE_SOFT_FLOAT_ONLY 1

int ir_prune_unreached(IRProgram *program, IRPruneAliases aliases,
                       IRPruneAliases call_aliases, int mode);

int ir_prune_reaches(IRProgram *program, IRPruneAliases aliases,
                     IRPruneAliases call_aliases, const char *name,
                     int *reached);

#endif
