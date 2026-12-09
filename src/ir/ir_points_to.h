#ifndef METTLE_IR_POINTS_TO_H
#define METTLE_IR_POINTS_TO_H

#include "ir.h"
#include <stddef.h>

typedef struct IRPointsTo IRPointsTo;

IRPointsTo *ir_points_to_build(IRProgram *program);
void ir_points_to_free(IRPointsTo *pt);

size_t ir_points_to_store_targets(IRPointsTo *pt, size_t function_index,
                                  size_t instruction, const int **objects,
                                  int *exact);
size_t ir_points_to_operand_targets(IRPointsTo *pt, size_t function_index,
                                    const IROperand *operand,
                                    const int **objects, int *exact);
int ir_points_to_object_is_unknown(const IRPointsTo *pt, int object);
const char *ir_points_to_object_name(IRPointsTo *pt, int object);
long ir_points_to_operand_param(IRPointsTo *pt, size_t function_index,
                                const IROperand *operand);
int ir_points_to_function_is_open(const IRPointsTo *pt, size_t function_index);

#endif
