#ifndef GENERIC_FORMS_H
#define GENERIC_FORMS_H

#include "../error/error_reporter.h"
#include "../parser/ast.h"

typedef int (*TypeTextVisitor)(char **slot, ASTNode *owner, void *context);

int ast_visit_type_texts(ASTNode *node, TypeTextVisitor visit, void *context);

void generic_forms_reset(void);

int generic_forms_settle(ASTNode *program, ErrorReporter *reporter);

char *generic_forms_fold_constant(const char *text);

int generic_argument_is_constant(const char *text);

#endif
