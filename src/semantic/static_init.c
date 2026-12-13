#include "static_init.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int static_init_builtin(const char *name) {
  static const char *const builtins[] = {"sizeof", "offsetof", "alignof",
                                         "typeof", "textof",   "layoutof"};
  for (size_t i = 0; i < sizeof(builtins) / sizeof(builtins[0]); i++) {
    if (strcmp(name, builtins[i]) == 0) {
      return 1;
    }
  }
  return 0;
}

static int static_init_runs_code(const ASTNode *node, int values_run) {
  if (!node) {
    return 0;
  }
  switch (node->type) {
  case AST_FUNCTION_CALL: {
    const CallExpression *call = (const CallExpression *)node->data;
    if (!call || !call->function_name || call->object ||
        !static_init_builtin(call->function_name)) {
      return 1;
    }
    break;
  }
  case AST_FUNC_PTR_CALL:
  case AST_NEW_EXPRESSION:
  case AST_LAMBDA_EXPRESSION:
    return 1;
  case AST_VALUE_SCOPE:
    if (values_run) {
      return 1;
    }
    break;
  default:
    break;
  }
  for (size_t i = 0; i < node->child_count; i++) {
    if (static_init_runs_code(node->children[i], values_run)) {
      return 1;
    }
  }
  return 0;
}

static int static_init_plain(const ASTNode *node, int top) {
  if (!node) {
    return 1;
  }
  switch (node->type) {
  case AST_NUMBER_LITERAL:
  case AST_STRING_LITERAL:
  case AST_IDENTIFIER:
    return 1;
  case AST_UNARY_EXPRESSION: {
    const UnaryExpression *unary = (const UnaryExpression *)node->data;
    if (!unary || !unary->operator) {
      return 0;
    }
    if (strcmp(unary->operator, "&") == 0) {
      return top && unary->operand &&
             unary->operand->type == AST_IDENTIFIER;
    }
    return static_init_plain(unary->operand, 0);
  }
  case AST_BINARY_EXPRESSION: {
    const BinaryExpression *binary = (const BinaryExpression *)node->data;
    return binary && static_init_plain(binary->left, 0) &&
           static_init_plain(binary->right, 0);
  }
  case AST_CAST_EXPRESSION: {
    const CastExpression *cast = (const CastExpression *)node->data;
    return cast && static_init_plain(cast->operand, 0);
  }
  case AST_AGGREGATE_LITERAL: {
    const AggregateLiteral *literal = (const AggregateLiteral *)node->data;
    for (size_t i = 0; literal && i < literal->element_count; i++) {
      if (!static_init_plain(literal->elements[i], 1)) {
        return 0;
      }
    }
    return literal != NULL;
  }
  case AST_MEMBER_ACCESS: {
    const MemberAccess *member = (const MemberAccess *)node->data;
    return member && member->object &&
           member->object->type == AST_IDENTIFIER;
  }
  case AST_FUNCTION_CALL:
    return !static_init_runs_code(node, 1);
  default:
    return 0;
  }
}

static int static_init_reads(const ASTNode *node, const char *const *names,
                             size_t count) {
  if (!node) {
    return 0;
  }
  if (node->type == AST_IDENTIFIER && node->data) {
    const char *name = ((const Identifier *)node->data)->name;
    for (size_t i = 0; name && i < count; i++) {
      if (strcmp(names[i], name) == 0) {
        return 1;
      }
    }
  }
  for (size_t i = 0; i < node->child_count; i++) {
    if (static_init_reads(node->children[i], names, count)) {
      return 1;
    }
  }
  return 0;
}

static int static_init_wanted(const VarDeclaration *var,
                              const char *const *computed, size_t count) {
  static const char *const numbers[] = {
      "int8",    "int16",   "int32",   "int64",   "uint8",  "uint16",
      "uint32",  "uint64",  "float16", "bfloat16", "float32", "float64",
      "bool",    "char"};
  static const char *const compile_time_only[] = {"Type", "Field", "Row",
                                                  "Sequence"};
  int numeric = 0;
  for (size_t i = 0;
       i < sizeof(compile_time_only) / sizeof(compile_time_only[0]); i++) {
    if (strcmp(var->type_name, compile_time_only[i]) == 0) {
      return 0;
    }
  }
  for (size_t i = 0; i < sizeof(numbers) / sizeof(numbers[0]); i++) {
    numeric |= strcmp(var->type_name, numbers[i]) == 0;
  }
  if (static_init_runs_code(var->initializer, !(numeric && var->is_const)) ||
      static_init_reads(var->initializer, computed, count)) {
    return 1;
  }
  if (strcmp(var->type_name, "string") == 0) {
    return !var->is_const && var->initializer->type != AST_STRING_LITERAL;
  }
  if (numeric) {
    return !var->is_const && !static_init_plain(var->initializer, 1);
  }
  return !static_init_plain(var->initializer, 1);
}

static int static_init_append(ASTNode *program, Program *data, ASTNode *decl) {
  ASTNode **grown = realloc(data->declarations,
                            (data->declaration_count + 1) * sizeof(ASTNode *));
  if (!grown) {
    return 0;
  }
  data->declarations = grown;
  data->declarations[data->declaration_count++] = decl;
  ast_add_child(program, decl);
  return 1;
}

static int static_init_wrap(ASTNode *program, Program *data, ASTNode *decl) {
  VarDeclaration *var = (VarDeclaration *)decl->data;
  ASTNode *value = var->initializer;
  SourceLocation at = value->location;
  size_t length = strlen(STATIC_INIT_PREFIX) + strlen(var->name) + 1;
  char *name = malloc(length);
  ASTNode *ret = NULL;
  ASTNode *body = NULL;
  ASTNode *function = NULL;
  ASTNode *call = NULL;
  Program *block = NULL;
  if (!name) {
    return 0;
  }
  snprintf(name, length, "%s%s", STATIC_INIT_PREFIX, var->name);
  ret = ast_create_implicit_return(value, RETURN_WRITTEN, at);
  body = ret ? ast_create_program() : NULL;
  block = body ? (Program *)body->data : NULL;
  if (!block) {
    free(name);
    return 0;
  }
  block->declarations = malloc(sizeof(ASTNode *));
  if (!block->declarations) {
    free(name);
    return 0;
  }
  block->declarations[0] = ret;
  block->declaration_count = 1;
  body->location = at;
  ast_add_child(body, ret);
  function = ast_create_function_declaration(name, NULL, NULL, 0,
                                             var->type_name, body, at);
  call = function ? ast_create_call_expression(name, NULL, 0, at) : NULL;
  free(name);
  if (!call || !static_init_append(program, data, function)) {
    return 0;
  }
  for (size_t i = 0; i < decl->child_count; i++) {
    if (decl->children[i] == value) {
      decl->children[i] = call;
    }
  }
  var->initializer = call;
  var->computed_initializer = 1;
  return 1;
}

int static_init_wrap_program(ASTNode *program, ErrorReporter *reporter) {
  Program *data = program && program->type == AST_PROGRAM
                      ? (Program *)program->data
                      : NULL;
  size_t count = data ? data->declaration_count : 0;
  const char **computed = calloc(count ? count : 1, sizeof(char *));
  size_t computed_count = 0;
  if (!computed) {
    return 0;
  }
  for (size_t i = 0; i < count; i++) {
    ASTNode *decl = data->declarations[i];
    VarDeclaration *var = decl && decl->type == AST_VAR_DECLARATION
                              ? (VarDeclaration *)decl->data
                              : NULL;
    if (!var || var->is_extern || !var->initializer || !var->type_name) {
      continue;
    }
    if (!var->computed_initializer &&
        !static_init_wanted(var, computed, computed_count)) {
      continue;
    }
    if (!var->computed_initializer && !static_init_wrap(program, data, decl)) {
      if (reporter) {
        error_reporter_add_error(reporter, ERROR_SEMANTIC, decl->location,
                                 "Out of memory preparing a global's "
                                 "initializer");
      }
      free(computed);
      return 0;
    }
    computed[computed_count++] = var->name;
  }
  free(computed);
  return 1;
}
