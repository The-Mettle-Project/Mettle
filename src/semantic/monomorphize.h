#ifndef MONOMORPHIZE_H
#define MONOMORPHIZE_H

#include "../error/error_reporter.h"
#include "../parser/ast.h"

#define MONO_PTR_RECEIVER_SUFFIX "__ptr"

int monomorphize_program(ASTNode *program, ErrorReporter *reporter);

void mono_pointer_receiver_message(char *out, size_t size, const char *type,
                                   const char *method, const char *function,
                                   const ASTNode *receiver);

int monomorphize_generated(ASTNode *fragment, ASTNode *whole,
                           ErrorReporter *reporter, int *new_generics);

int monomorphize_revisit(ASTNode *whole, ErrorReporter *reporter);

char *mono_instance_type_name(const char *written);

char *mono_canonical_argument(const char *text);

char *mono_mangle_name(const char *base, char **args, size_t count);

char *mono_substitute_type_params(const char *text, char **params,
                                  char **args, size_t count);

int closure_convert_program(ASTNode *program, ErrorReporter *reporter);

int closure_adapt_program(ASTNode *program, ErrorReporter *reporter);

#endif
