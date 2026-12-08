#ifndef STATIC_INIT_H
#define STATIC_INIT_H

#include "../error/error_reporter.h"
#include "../ir/ir.h"
#include "../parser/ast.h"

#define STATIC_INIT_PREFIX IR_GLOBAL_INIT_PREFIX

int static_init_wrap_program(ASTNode *program, ErrorReporter *reporter);

#endif
