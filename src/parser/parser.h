#ifndef PARSER_H
#define PARSER_H

#include "../error/error_reporter.h"
#include "../lexer/lexer.h"
#include "ast.h"

#define PARSER_PREV_TEXT_MAX 32

typedef struct {
  Lexer *lexer;
  Token current_token;
  Token peek_token;
  int has_error;
  int had_error;
  size_t error_count;
  char *error_message;
  ErrorReporter *error_reporter;
  int error_recovery_mode;
  TokenType previous_token_type;
  char previous_token_text[PARSER_PREV_TEXT_MAX];
  int brace_depth;
  const char *group_context;
  int params_c_variadic;
  int recover_at_body_brace;
  int saw_lexical_error;
  size_t last_lexical_error_line;
  size_t joined_line_warned;
  int unclosed_reported;
  const char *field_context;
  const char *source_filename;
  int gpu_mode;
  int in_kernel_body;
  const AstKernelRoles *kernel_roles;
  int comptime_depth;
  ASTNode *pending_composed_names[32];
  size_t pending_composed_count;
  int expression_depth;
  int type_depth;
  ASTNode **extra_declarations;
  size_t extra_declaration_count;
  size_t extra_declaration_capacity;
  int next_value_scope;
  const char **active_labels;
  size_t active_label_count;
  int loop_else_blocked;
  int bare_value_arm;
  int in_case_label;
  size_t *failed_types;
  size_t failed_type_cap;
  size_t failed_type_count;
} Parser;

#define PARSER_STACK_BYTES_PER_LEVEL 16384

extern int parser_max_depth;
void parser_set_stack_bytes(size_t bytes);

Parser *parser_create(Lexer *lexer);
Parser *parser_create_with_error_reporter(Lexer *lexer,
                                          ErrorReporter *error_reporter);
void parser_destroy(Parser *parser);
ASTNode *parser_parse_program(Parser *parser);
ASTNode *parser_parse_declaration(Parser *parser);
ASTNode *parser_parse_statement(Parser *parser);
ASTNode *parser_parse_expression(Parser *parser);

ASTNode *parser_parse_primary_expression(Parser *parser);
ASTNode *parser_parse_unary_expression(Parser *parser);
ASTNode *parser_parse_binary_expression(Parser *parser, int min_precedence);
ASTNode *parser_parse_postfix_expression(Parser *parser);
ASTNode *parser_parse_cast_expression(Parser *parser);

ASTNode *parser_parse_import_declaration(Parser *parser);
ASTNode *parser_parse_var_declaration(Parser *parser);
ASTNode *parser_parse_barrier_statement(Parser *parser);
ASTNode *parser_parse_function_declaration(Parser *parser);
ASTNode *parser_parse_struct_declaration(Parser *parser);
ASTNode *parser_parse_enum_declaration(Parser *parser);
ASTNode *parser_parse_trait_declaration(Parser *parser);
ASTNode *parser_parse_impl_declaration(Parser *parser);
ASTNode *parser_parse_method_declaration(Parser *parser);
ASTNode *parser_parse_inline_asm(Parser *parser);
ASTNode *parser_parse_return_statement(Parser *parser);
ASTNode *parser_parse_if_statement(Parser *parser);
ASTNode *parser_parse_while_statement(Parser *parser);
ASTNode *parser_parse_for_statement(Parser *parser);
ASTNode *parser_parse_switch_statement(Parser *parser);
ASTNode *parser_parse_match_statement(Parser *parser);
ASTNode *parser_parse_match_expression(Parser *parser);
ASTNode *parser_parse_break_statement(Parser *parser);
ASTNode *parser_parse_continue_statement(Parser *parser);
ASTNode *parser_parse_defer_statement(Parser *parser);
ASTNode *parser_parse_errdefer_statement(Parser *parser);
ASTNode *parser_parse_block(Parser *parser);

void parser_advance(Parser *parser);
int parser_match(Parser *parser, TokenType type);
int parser_expect(Parser *parser, TokenType type);
void parser_set_error(Parser *parser, const char *message);
void parser_set_error_with_suggestion(Parser *parser, const char *message,
                                      const char *suggestion);
void parser_refine_error(Parser *parser, const char *message);
void parser_report_expression_too_deep(Parser *parser);
void parser_report_block_too_deep(Parser *parser);
void parser_recover_from_error(Parser *parser);
void parser_synchronize(Parser *parser);
void parser_recover_in_block(Parser *parser, int block_depth);
void parser_recover_to_declaration(Parser *parser);
int parser_get_operator_precedence(TokenType type);
int parser_is_binary_operator(TokenType type);
int parser_is_unary_operator(TokenType type);
int parser_is_identifier_like(TokenType type);
int parser_is_type_keyword(TokenType type);
int parser_is_builtin_type_name(const char *text);
int parser_is_assignment_token(TokenType type);

#endif
