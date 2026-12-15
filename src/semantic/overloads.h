#ifndef OVERLOADS_H
#define OVERLOADS_H

#include "../parser/ast.h"

typedef struct {
  const char *name;
  const char *signature;
  size_t type_param_count;
  size_t parameter_count;
} Overload;

typedef struct {
  const char *name;
  Overload *members;
  size_t count;
} OverloadSet;

void overloads_reset(void);

int overloads_separate(ASTNode *program);

const OverloadSet *overloads_find(const char *name);

const char *overloads_written_name(const char *name);

const char *operator_method_name(const char *op, int is_unary);

int overloads_declare_operators(const Program *program);

int operator_become_call(ASTNode *expression, const char *function,
                         int through_pointer);

#endif
