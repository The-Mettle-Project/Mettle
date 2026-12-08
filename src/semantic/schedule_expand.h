#ifndef METTLE_SCHEDULE_EXPAND_H
#define METTLE_SCHEDULE_EXPAND_H

#include "parser/ast.h"
#include "error/error_reporter.h"

typedef struct {
  size_t schedules;
  size_t phases;
  size_t generated;
} ScheduleStats;

struct TypeChecker;

int schedule_expand(struct TypeChecker *checker, ASTNode *program,
                    ErrorReporter *reporter, ScheduleStats *stats);

#endif
