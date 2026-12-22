#include "parser.h"
#include "error/error_reporter.h"
#include "ir/ir.h"
#include "string_intern.h"
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PARSER_ERROR_BUF_SIZE 512
#define PARSER_SCRATCH_BUF_SIZE 1024

static ASTNode *parser_parse_if_core(Parser *parser, int as_value);
static ASTNode *parser_parse_switch_core(Parser *parser, int as_value);
static ASTNode *parser_parse_match_core(Parser *parser, int as_value);
static ASTNode *parser_parse_value_block(Parser *parser, const char *label);
static ASTNode *parser_parse_labeled_statement(Parser *parser);
static ASTNode *parser_parse_loop_expression(Parser *parser, const char *label);
static ASTNode *parser_finish_loop(Parser *parser, ASTNode *loop,
                                   const char *label, int as_value,
                                   SourceLocation location);
static int parser_brace_opens_aggregate(Parser *parser,
                                        int empty_is_aggregate);
static ASTNode *parser_parse_postfix_from(Parser *parser, ASTNode *expr);
static const AstKernelRole *parser_find_kernel_role(Parser *parser,
                                                    const char *name);
static ASTNode *parser_role_expression(Parser *parser, const AstKernelRole *role,
                                       SourceLocation location);
static int parser_device_member(Parser *parser, ASTNode *expr,
                                const char *member, SourceLocation location,
                                ASTNode **out);

static void parser_set_role_error(Parser *parser, const char *format,
                                  const char *name) {
  char message[192];
  snprintf(message, sizeof(message), format, name);
  parser_set_error(parser, message);
}
static ASTNode *parser_parse_binary_from(Parser *parser, ASTNode *left,
                                         int min_precedence);
static void parser_sink_function_body(Parser *parser, ASTNode *body,
                                      const char *name,
                                      const char *return_type,
                                      size_t return_type_count,
                                      int *out_must_yield);
static ASTNode *parser_open_block_around(ASTNode *statement);

static void parser_reach_open_brace(Parser *parser);

static void parser_skip_chain_continuation(Parser *parser) {
  while (parser->current_token.type == TOKEN_NEWLINE &&
         parser->peek_token.type == TOKEN_NEWLINE) {
    parser_advance(parser);
  }
  if (parser->current_token.type == TOKEN_NEWLINE &&
      (parser->peek_token.type == TOKEN_DOT ||
       parser->peek_token.type == TOKEN_ARROW)) {
    parser_advance(parser);
  }
}

static int parser_at_contextual_keyword(Parser *parser, const char *word,
                                        TokenType following) {
  return parser_is_identifier_like(parser->current_token.type) &&
         parser->current_token.value &&
         strcmp(parser->current_token.value, word) == 0 &&
         parser->peek_token.type == following;
}

static void parser_promote_kernel_keyword(Parser *parser) {
  if (parser->current_token.type == TOKEN_IDENTIFIER &&
      parser->current_token.value &&
      strcmp(parser->current_token.value, "kernel") == 0 &&
      (parser_is_identifier_like(parser->peek_token.type) ||
       parser->peek_token.type == TOKEN_LPAREN)) {
    parser->current_token.type = TOKEN_KERNEL;
  }
}

static const char *parser_source_at(const Parser *parser, size_t line,
                                    size_t column) {
  const char *source = parser->lexer ? parser->lexer->source : NULL;
  if (!source || line == 0 || column == 0)
    return NULL;
  size_t current = 1;
  const char *at = source;
  while (*at && current < line) {
    if (*at == '\n')
      current++;
    at++;
  }
  for (size_t i = 1; i < column && *at && *at != '\n'; i++)
    at++;
  return at;
}

static const char *parser_lexical_help(const Parser *parser,
                                       const Token *token,
                                       const char **label) {
  const char *text = token->value ? token->value : "";
  const char *at = parser_source_at(parser, token->line, token->column);
  if (strncmp(text, "Unknown character: #", 20) == 0) {
    if (at && strncmp(at, "#include", 8) == 0) {
      *label = "C preprocessor line";
      return "Mettle has no preprocessor: bring in a module with `import "
             "\"std/io\";`, and declare a C function with `extern fn "
             "name(arg: int32) -> int32;`";
    }
    if (at && at[1] == '[') {
      *label = "not a Mettle attribute";
      return "decorators start with '@' and go before the declaration, as in "
             "`@inline fn f() { ... }`";
    }
    *label = "not a comment";
    return "comments start with '//'";
  }
  if (strncmp(text, "Unknown character: ?", 20) == 0) {
    *label = "no '?' operator";
    return "a conditional value is written `if (condition) a else b`";
  }
  if (strncmp(text, "Unknown character: $", 20) == 0 ||
      strncmp(text, "Unknown character: `", 20) == 0) {
    *label = "not a Mettle character";
    return "to put a value in a string, write it in braces: \"x = {x}\"";
  }
  if (strncmp(text, "Character literal must contain", 30) == 0) {
    *label = "single quotes hold one character";
    return "a string uses double quotes: \"hello\"; single quotes hold one "
           "character, as in 'a'";
  }
  if (strncmp(text, "Unterminated string", 19) == 0) {
    *label = "this string never ends";
    return "add the closing '\"' before the end of the line";
  }
  if (strncmp(text, "Unterminated character", 22) == 0) {
    *label = "this character literal never ends";
    return "close it with a single quote, as in 'a'; text uses double quotes";
  }
  return NULL;
}

static void parser_report_lexer_token_error(Parser *parser,
                                            const Token *token) {
  if (!parser || !token || token->type != TOKEN_ERROR) {
    return;
  }

  const char *message = (token->value && token->value[0] != '\0')
                            ? token->value
                            : "Invalid token";
  char error_msg[PARSER_ERROR_BUF_SIZE];
  snprintf(error_msg, sizeof(error_msg), "Lexical error: %s", message);

  int repeat_on_line = parser->saw_lexical_error &&
                       parser->last_lexical_error_line == token->line;
  parser->has_error = 1;
  parser->had_error = 1;
  parser->saw_lexical_error = 1;
  parser->last_lexical_error_line = token->line;
  parser->error_count++;
  free(parser->error_message);
  parser->error_message = strdup(error_msg);

  if (parser->error_reporter && !repeat_on_line) {
    SourceLocation location =
        source_location_create(token->line, token->column);
    location.filename = parser->source_filename;
    const char *label = NULL;
    const char *help = parser_lexical_help(parser, token, &label);
    SourceSpan span = source_span_from_location(location, 1);
    error_reporter_add_error_with_span_and_suggestion(
        parser->error_reporter, ERROR_LEXICAL, span, error_msg, help);
    if (label)
      error_reporter_set_last_label(parser->error_reporter, label);
  }
}

static SourceLocation parser_current_location(Parser *parser) {
  SourceLocation location = source_location_create(
      parser ? parser->current_token.line : 0,
      parser ? parser->current_token.column : 0);
  location.filename = parser ? parser->source_filename : NULL;
  return location;
}

Parser *parser_create(Lexer *lexer) {
  return parser_create_with_error_reporter(lexer, NULL);
}

Parser *parser_create_with_error_reporter(Lexer *lexer,
                                          ErrorReporter *error_reporter) {
  if (!lexer) {
    return NULL;
  }

  Parser *parser = malloc(sizeof(Parser));
  if (!parser)
    return NULL;

  parser->lexer = lexer;
  parser->current_token = lexer_next_token(lexer);
  parser->peek_token = lexer_next_token(lexer);
  parser->has_error = 0;
  parser->had_error = 0;
  parser->error_count = 0;
  parser->error_message = NULL;
  parser->error_reporter = error_reporter;
  parser->joined_line_warned = 0;
  parser->error_recovery_mode = 0;
  parser->previous_token_type = TOKEN_EOF;
  parser->previous_token_text[0] = '\0';
  parser->brace_depth = 0;
  parser->group_context = NULL;
  parser->recover_at_body_brace = 0;
  parser->saw_lexical_error = 0;
  parser->last_lexical_error_line = 0;
  parser->unclosed_reported = 0;
  parser->field_context = NULL;
  parser->source_filename = error_reporter_current_filename(error_reporter);
  parser->gpu_mode = 0;
  parser->in_kernel_body = 0;
  parser->kernel_roles = NULL;
  parser->comptime_depth = 0;
  parser->pending_composed_count = 0;
  parser->expression_depth = 0;
  parser->type_depth = 0;
  parser->extra_declarations = NULL;
  parser->extra_declaration_count = 0;
  parser->extra_declaration_capacity = 0;
  parser->next_value_scope = 0;
  parser->active_labels = NULL;
  parser->active_label_count = 0;
  parser->loop_else_blocked = 0;
  parser->bare_value_arm = 0;
  parser->in_case_label = 0;
  parser->failed_types = NULL;
  parser->failed_type_cap = 0;
  parser->failed_type_count = 0;

  if (parser->current_token.type == TOKEN_ERROR) {
    parser_report_lexer_token_error(parser, &parser->current_token);
  } else if (parser->peek_token.type == TOKEN_ERROR) {
    parser_report_lexer_token_error(parser, &parser->peek_token);
  }

  return parser;
}

void parser_destroy(Parser *parser) {
  if (parser) {
    token_destroy(&parser->current_token);
    token_destroy(&parser->peek_token);
    for (size_t i = 0; i < parser->pending_composed_count; i++) {
      ast_destroy_node(parser->pending_composed_names[i]);
    }
    for (size_t i = 0; i < parser->extra_declaration_count; i++) {
      ast_destroy_node(parser->extra_declarations[i]);
    }
    free(parser->extra_declarations);
    free(parser->active_labels);
    free(parser->failed_types);
    free(parser->error_message);
    free(parser);
  }
}

void parser_advance(Parser *parser) {
  if (!parser || parser->current_token.type == TOKEN_EOF)
    return;

  parser->previous_token_type = parser->current_token.type;
  parser->previous_token_text[0] = '\0';
  if (parser->current_token.value) {
    snprintf(parser->previous_token_text, sizeof(parser->previous_token_text),
             "%s", parser->current_token.value);
  }
  if (parser->current_token.type == TOKEN_LBRACE)
    parser->brace_depth++;
  else if (parser->current_token.type == TOKEN_RBRACE && parser->brace_depth > 0)
    parser->brace_depth--;

  token_destroy(&parser->current_token);
  parser->current_token = parser->peek_token;

  parser->peek_token.type = TOKEN_EOF;
  parser->peek_token.value = NULL;
  parser->peek_token.lexeme.data = NULL;
  parser->peek_token.lexeme.length = 0;
  parser->peek_token.line = 0;
  parser->peek_token.column = 0;
  parser->peek_token.is_interned = 0;

  parser->peek_token = lexer_next_token(parser->lexer);

  if (parser->current_token.type == TOKEN_ERROR) {
    parser_report_lexer_token_error(parser, &parser->current_token);
  }
  if (parser->current_token.type == TOKEN_NEWLINE &&
      parser->peek_token.type == TOKEN_WHERE) {
    parser_advance(parser);
  }
}

int parser_match(Parser *parser, TokenType type) {
  if (!parser)
    return 0;
  return parser->current_token.type == type;
}

static const char *const TOKEN_TYPE_NAMES[TOKEN_KIND_COUNT] = {
    [TOKEN_EOF] = "end of file",
    [TOKEN_NEWLINE] = "the end of the line",
    [TOKEN_IDENTIFIER] = "identifier",
    [TOKEN_NUMBER] = "number",
    [TOKEN_STRING] = "string",
    [TOKEN_IMPORT] = "'import'",
    [TOKEN_IMPORT_STR] = "'import_str'",
    [TOKEN_EXTERN] = "'extern'",
    [TOKEN_EXPORT] = "'export'",
    [TOKEN_VAR] = "'var'",
    [TOKEN_WORKGROUP] = "'workgroup'",
    [TOKEN_PRIVATE] = "'private'",
    [TOKEN_BARRIER] = "'barrier'",
    [TOKEN_FUNCTION] = "'fn'",
    [TOKEN_FN] = "'fn'",
    [TOKEN_STRUCT] = "'struct'",
    [TOKEN_METHOD] = "'method'",
    [TOKEN_RETURN] = "'return'",
    [TOKEN_IF] = "'if'",
    [TOKEN_ELSE] = "'else'",
    [TOKEN_WHILE] = "'while'",
    [TOKEN_FOR] = "'for'",
    [TOKEN_SWITCH] = "'switch'",
    [TOKEN_CASE] = "'case'",
    [TOKEN_DEFAULT] = "'default'",
    [TOKEN_BREAK] = "'break'",
    [TOKEN_CONTINUE] = "'continue'",
    [TOKEN_DEFER] = "'defer'",
    [TOKEN_ERRDEFER] = "'errdefer'",
    [TOKEN_ASM] = "'asm'",
    [TOKEN_THIS] = "'this'",
    [TOKEN_NEW] = "'new'",
    [TOKEN_COLON] = "':'",
    [TOKEN_SEMICOLON] = "';'",
    [TOKEN_COMMA] = "','",
    [TOKEN_EQUALS] = "'='",
    [TOKEN_ARROW] = "'->'",
    [TOKEN_LPAREN] = "'('",
    [TOKEN_RPAREN] = "')'",
    [TOKEN_LBRACE] = "'{'",
    [TOKEN_RBRACE] = "'}'",
    [TOKEN_LBRACKET] = "'['",
    [TOKEN_RBRACKET] = "']'",
    [TOKEN_PLUS] = "'+'",
    [TOKEN_MINUS] = "'-'",
    [TOKEN_PLUS_PLUS] = "'++'",
    [TOKEN_MINUS_MINUS] = "'--'",
    [TOKEN_MULTIPLY] = "'*'",
    [TOKEN_AMPERSAND] = "'&'",
    [TOKEN_PIPE] = "'|'",
    [TOKEN_CARET] = "'^'",
    [TOKEN_LSHIFT] = "'<<'",
    [TOKEN_RSHIFT] = "'>>'",
    [TOKEN_TILDE] = "'~'",
    [TOKEN_AND_AND] = "'&&'",
    [TOKEN_OR_OR] = "'||'",
    [TOKEN_DIVIDE] = "'/'",
    [TOKEN_PERCENT] = "'%'",
    [TOKEN_DOT] = "'.'",
    [TOKEN_DOT_DOT] = "'..'",
    [TOKEN_AT] = "'@'",
    [TOKEN_NOT] = "'!'",
    [TOKEN_PLUS_EQUALS] = "'+='",
    [TOKEN_MINUS_EQUALS] = "'-='",
    [TOKEN_STAR_EQUALS] = "'*='",
    [TOKEN_SLASH_EQUALS] = "'/='",
    [TOKEN_PERCENT_EQUALS] = "'%='",
    [TOKEN_AMP_EQUALS] = "'&='",
    [TOKEN_PIPE_EQUALS] = "'|='",
    [TOKEN_CARET_EQUALS] = "'^='",
    [TOKEN_LSHIFT_EQUALS] = "'<<='",
    [TOKEN_RSHIFT_EQUALS] = "'>>='",
    [TOKEN_EQUALS_EQUALS] = "'=='",
    [TOKEN_NOT_EQUALS] = "'!='",
    [TOKEN_LESS_THAN] = "'<'",
    [TOKEN_GREATER_THAN] = "'>'",
    [TOKEN_LESS_EQUALS] = "'<='",
    [TOKEN_GREATER_EQUALS] = "'>='",
    [TOKEN_CONST] = "'const'",
    [TOKEN_ENUM] = "'enum'",
    [TOKEN_TRAIT] = "'trait'",
    [TOKEN_IMPL] = "'impl'",
    [TOKEN_WHERE] = "'where'",
    [TOKEN_MATCH] = "'match'",
    [TOKEN_KERNEL] = "'kernel'",
    [TOKEN_DISPATCH] = "'dispatch'",
    [TOKEN_INT8] = "'int8'",
    [TOKEN_INT16] = "'int16'",
    [TOKEN_INT32] = "'int32'",
    [TOKEN_INT64] = "'int64'",
    [TOKEN_UINT8] = "'uint8'",
    [TOKEN_UINT16] = "'uint16'",
    [TOKEN_UINT32] = "'uint32'",
    [TOKEN_UINT64] = "'uint64'",
    [TOKEN_FLOAT32] = "'float32'",
    [TOKEN_FLOAT64] = "'float64'",
    [TOKEN_STRING_TYPE] = "'string'",
    [TOKEN_MOV] = "'mov'",
    [TOKEN_ADD] = "'add'",
    [TOKEN_SUB] = "'sub'",
    [TOKEN_MUL] = "'mul'",
    [TOKEN_DIV] = "'div'",
    [TOKEN_IMUL] = "'imul'",
    [TOKEN_IDIV] = "'idiv'",
    [TOKEN_INC] = "'inc'",
    [TOKEN_DEC] = "'dec'",
    [TOKEN_CMP] = "'cmp'",
    [TOKEN_JMP] = "'jmp'",
    [TOKEN_JE] = "'je'",
    [TOKEN_JNE] = "'jne'",
    [TOKEN_JL] = "'jl'",
    [TOKEN_JLE] = "'jle'",
    [TOKEN_JG] = "'jg'",
    [TOKEN_JGE] = "'jge'",
    [TOKEN_CALL] = "'call'",
    [TOKEN_RET] = "'ret'",
    [TOKEN_PUSH] = "'push'",
    [TOKEN_POP] = "'pop'",
    [TOKEN_LEA] = "'lea'",
    [TOKEN_NOP] = "'nop'",
    [TOKEN_INT] = "'int'",
    [TOKEN_SYSCALL] = "'syscall'",
    [TOKEN_EAX] = "'eax'",
    [TOKEN_EBX] = "'ebx'",
    [TOKEN_ECX] = "'ecx'",
    [TOKEN_EDX] = "'edx'",
    [TOKEN_ESI] = "'esi'",
    [TOKEN_EDI] = "'edi'",
    [TOKEN_ESP] = "'esp'",
    [TOKEN_EBP] = "'ebp'",
    [TOKEN_RAX] = "'rax'",
    [TOKEN_RBX] = "'rbx'",
    [TOKEN_RCX] = "'rcx'",
    [TOKEN_RDX] = "'rdx'",
    [TOKEN_RSI] = "'rsi'",
    [TOKEN_RDI] = "'rdi'",
    [TOKEN_RSP] = "'rsp'",
    [TOKEN_RBP] = "'rbp'",
    [TOKEN_R8] = "'r8'",
    [TOKEN_R9] = "'r9'",
    [TOKEN_R10] = "'r10'",
    [TOKEN_R11] = "'r11'",
    [TOKEN_R12] = "'r12'",
    [TOKEN_R13] = "'r13'",
    [TOKEN_R14] = "'r14'",
    [TOKEN_R15] = "'r15'",
    [TOKEN_ERROR] = "lexical error",
};

static const char *token_type_to_string(TokenType type) {
  return (unsigned)type < (unsigned)TOKEN_KIND_COUNT
             ? TOKEN_TYPE_NAMES[type]
             : "unknown";
}

int parser_expect_statement_end(Parser *parser) {
  if (parser_match(parser, TOKEN_SEMICOLON) ||
      parser_match(parser, TOKEN_NEWLINE)) {
    parser_advance(parser);
    return 1;
  }

  while (parser_match(parser, TOKEN_NEWLINE)) {
    parser_advance(parser);
  }

  if (parser_match(parser, TOKEN_SEMICOLON)) {
    parser_advance(parser);
    return 1;
  }

  if (parser_match(parser, TOKEN_PLUS_PLUS) ||
      parser_match(parser, TOKEN_MINUS_MINUS)) {
    parser_set_error(parser,
                     "'++' and '--' are statements, not expressions: they "
                     "produce no value to use here");
    return 0;
  }

  parser_set_error(parser,
                   "Expected ';' or newline at the end of the statement");
  return 0;
}

typedef struct {
  size_t line;
  size_t column;
  size_t indent;
} ParserBraceOpen;

static size_t parser_line_indent(const char *line_start) {
  size_t indent = 0;
  while (line_start[indent] == ' ' || line_start[indent] == '\t')
    indent++;
  return indent;
}

static const char *parser_skip_comment_or_literal(const char *at,
                                                  size_t *line) {
  if (at[0] == '/' && at[1] == '/') {
    while (*at && *at != '\n')
      at++;
    return at;
  }
  if (at[0] == '/' && at[1] == '*') {
    at += 2;
    while (*at && !(at[0] == '*' && at[1] == '/')) {
      if (*at == '\n')
        (*line)++;
      at++;
    }
    return *at ? at + 2 : at;
  }
  char quote = *at;
  if (quote != '"' && quote != '\'')
    return NULL;
  at++;
  while (*at && *at != quote && *at != '\n') {
    if (*at == '\\' && at[1])
      at++;
    at++;
  }
  return *at == quote ? at + 1 : at;
}

static int parser_find_unclosed_brace(const char *source, size_t *out_line,
                                      size_t *out_column) {
  ParserBraceOpen stack[256];
  size_t depth = 0;
  size_t line = 1;
  const char *line_start = source;
  for (const char *at = source; at && *at;) {
    const char *skipped = parser_skip_comment_or_literal(at, &line);
    if (skipped) {
      at = skipped;
      continue;
    }
    if (*at == '\n') {
      line++;
      line_start = at + 1;
    } else if (*at == '{' && depth < 256) {
      stack[depth].line = line;
      stack[depth].column = (size_t)(at - line_start) + 1;
      stack[depth].indent = parser_line_indent(line_start);
      depth++;
    } else if (*at == '}' && depth > 0) {
      depth--;
      size_t indent = parser_line_indent(line_start);
      int leads_line = line_start + indent == at;
      if (leads_line && indent < stack[depth].indent) {
        *out_line = stack[depth].line;
        *out_column = stack[depth].column;
        return 1;
      }
    }
    at++;
  }
  if (depth == 0)
    return 0;
  *out_line = stack[depth - 1].line;
  *out_column = stack[depth - 1].column;
  return 1;
}

static void parser_note_unclosed_brace(Parser *parser) {
  size_t line = 0;
  size_t column = 0;
  if (!parser->error_reporter || !parser->lexer ||
      !parser_find_unclosed_brace(parser->lexer->source, &line, &column))
    return;
  SourceLocation location = source_location_create(line, column);
  location.filename = parser->source_filename;
  error_reporter_add_note_of_span(parser->error_reporter,
                                  source_span_from_location(location, 1),
                                  "this '{' is never closed");
}

int parser_expect(Parser *parser, TokenType type) {
  if (!parser)
    return 0;

  if (type == TOKEN_LBRACE) {
    parser_reach_open_brace(parser);
  }
  if (parser->current_token.type == type) {
    parser_advance(parser);
    return 1;
  }

  char error_msg[PARSER_ERROR_BUF_SIZE];
  const char *expected_str = token_type_to_string(type);
  const char *actual_str = token_type_to_string(parser->current_token.type);

  snprintf(error_msg, sizeof(error_msg), "Expected %s, found %s", expected_str,
           actual_str);

  const char *suggestion = NULL;
  char help_buf[PARSER_ERROR_BUF_SIZE];
  if (type == TOKEN_SEMICOLON) {
    suggestion = "add a semicolon ';' to end the statement";
  } else if (type == TOKEN_RPAREN &&
             parser->current_token.type == TOKEN_COMMA) {
    const char *ctx = parser->group_context;
    if (ctx && (strcmp(ctx, "parameter list") == 0 ||
                strcmp(ctx, "argument list") == 0)) {
      snprintf(help_buf, sizeof(help_buf),
               "the %s ends here; drop the trailing ',' or close the list", ctx);
    } else if (ctx) {
      snprintf(help_buf, sizeof(help_buf),
               "the %s holds one value, and Mettle has no tuples; remove the "
               "',' and everything after it",
               ctx);
    } else {
      snprintf(help_buf, sizeof(help_buf),
               "parentheses group one value, and Mettle has no tuples; remove "
               "the ',' and everything after it");
    }
    suggestion = help_buf;
  } else if (type == TOKEN_RBRACE && parser->current_token.type == TOKEN_EOF &&
             parser->unclosed_reported) {
    parser->has_error = 1;
    return 0;
  } else if (type == TOKEN_RBRACE && parser->current_token.type == TOKEN_EOF) {
    parser_set_error_with_suggestion(
        parser, "The file ends inside a block: a '{' has no matching '}'",
        "add the missing '}' where that block should end");
    if (!parser->saw_lexical_error)
      parser_note_unclosed_brace(parser);
    return 0;
  } else if (type == TOKEN_COLON &&
             parser->current_token.type == TOKEN_EQUALS) {
    suggestion = "use ':' for type annotations, '=' for assignments";
  }

  parser_set_error_with_suggestion(parser, error_msg, suggestion);
  return 0;
}

void parser_set_error(Parser *parser, const char *message) {
  parser_set_error_with_suggestion(parser, message, NULL);
}

static int parser_word_is(const Token *token, const char *word) {
  return token->value && strcmp(token->value, word) == 0 &&
         (token->type == TOKEN_IDENTIFIER || token->lexeme.length == strlen(word));
}

static char parser_char_after(const Token *token) {
  if (!token->lexeme.data || token->lexeme.length == 0)
    return '\0';
  return token->lexeme.data[token->lexeme.length];
}

static int parser_token_followed_by_field_colon(const Token *token) {
  if (!token->lexeme.data || token->lexeme.length == 0)
    return 0;
  const char *at = token->lexeme.data + token->lexeme.length;
  while (*at == ' ' || *at == '\t')
    at++;
  return at[0] == ':' && at[1] != ':' && at[1] != '=';
}

static int parser_field_hint(const Parser *parser, char *message, size_t mcap,
                             char *help, size_t hcap) {
  const char *field = parser->field_context;
  TokenType found = parser->current_token.type;
  if (!field) {
    return 0;
  }
  if (found == TOKEN_COMMA &&
      parser->previous_token_type != TOKEN_COLON) {
    snprintf(message, mcap, "A struct field ends with ';'");
    snprintf(help, hcap,
             "write each field as a name, a type and a ';': `%s: int32; "
             "next: int32;`",
             field);
    return 1;
  }
  if (parser->previous_token_type == TOKEN_IDENTIFIER &&
      (found == TOKEN_SEMICOLON || found == TOKEN_RBRACE ||
       found == TOKEN_COMMA || found == TOKEN_NEWLINE)) {
    snprintf(message, mcap, "Field '%s' needs a type", field);
    snprintf(help, hcap, "write `%s: int32;`, naming the field's type", field);
    return 1;
  }
  return 0;
}

static int parser_foreign_hint(Parser *parser, char *message, size_t mcap,
                               char *help, size_t hcap) {
  if (parser_field_hint(parser, message, mcap, help, hcap))
    return 1;
  const Token *current = &parser->current_token;
  const Token *peek = &parser->peek_token;
  const char *previous = parser->previous_token_text;
  int after_value = parser->previous_token_type == TOKEN_IDENTIFIER ||
                    parser->previous_token_type == TOKEN_NUMBER ||
                    parser->previous_token_type == TOKEN_RPAREN ||
                    parser->previous_token_type == TOKEN_RBRACKET;
  if (current->type == TOKEN_COLON && parser_char_after(current) == '=' &&
      parser->previous_token_type == TOKEN_IDENTIFIER) {
    snprintf(message, mcap, "':=' declares nothing in Mettle");
    snprintf(help, hcap,
             "declare with 'var': `var %s = ...;` (the type comes from the "
             "value), or `var %s: int32 = ...;`",
             previous, previous);
    return 1;
  }
  if (current->type == TOKEN_COLON && parser_char_after(current) == ':') {
    snprintf(message, mcap, "Mettle has no '::' paths");
    snprintf(help, hcap,
             "call a function by its name: a function that belongs to a "
             "type is named `Type_name`, as in `%s_new()`, and a module's "
             "functions come in with `import \"std/...\";`",
             previous[0] ? previous : "Type");
    return 1;
  }
  if (after_value && (parser_word_is(current, "as"))) {
    snprintf(message, mcap, "Mettle writes a cast before the value; 'as' "
                            "means nothing here");
    snprintf(help, hcap, "write `(%s)%s`",
             peek->value && peek->type != TOKEN_EOF ? peek->value : "int32",
             previous[0] ? previous : "value");
    return 1;
  }
  if (after_value &&
      (parser_word_is(current, "and") || parser_word_is(current, "or") ||
       parser_word_is(current, "not") || parser_word_is(current, "xor"))) {
    snprintf(message, mcap, "Mettle spells '%s' with symbols", current->value);
    snprintf(help, hcap,
             "write '&&' for and, '||' for or, '!' for not, '^' for xor");
    return 1;
  }
  if (current->type == TOKEN_LBRACE &&
      parser->previous_token_type == TOKEN_IDENTIFIER && previous[0] >= 'A' &&
      previous[0] <= 'Z' && peek->type == TOKEN_IDENTIFIER &&
      parser_token_followed_by_field_colon(peek)) {
    snprintf(message, mcap,
             "A struct literal takes its type from the declaration");
    snprintf(help, hcap,
             "name the type on the variable and drop it from the literal: "
             "`var v: %s = { ... };`",
             previous);
    return 1;
  }
  if (current->type == TOKEN_RBRACE && parser->brace_depth == 0) {
    snprintf(message, mcap, "This '}' closes nothing: no block is open here");
    snprintf(help, hcap,
             "remove it; if a block above ends too early, the '}' that "
             "closes it is one line too soon");
    return 1;
  }
  if (current->type == TOKEN_EQUALS && parser->group_context &&
      strncmp(parser->group_context, "condition", 9) == 0) {
    snprintf(message, mcap, "'=' assigns a value inside a condition");
    snprintf(help, hcap, "compare with '==': `%s == %s`",
             previous[0] ? previous : "x",
             peek->value && (peek->type == TOKEN_NUMBER ||
                             peek->type == TOKEN_IDENTIFIER)
                 ? peek->value
                 : "...");
    return 1;
  }
  return 0;
}

void parser_set_error_with_suggestion(Parser *parser, const char *message,
                                      const char *suggestion) {
  if (!parser || !message)
    return;

  char foreign_message[PARSER_ERROR_BUF_SIZE];
  char foreign_help[PARSER_ERROR_BUF_SIZE];
  if (parser_foreign_hint(parser, foreign_message, sizeof(foreign_message),
                          foreign_help, sizeof(foreign_help))) {
    message = foreign_message;
    suggestion = foreign_help;
  }

  parser->has_error = 1;
  parser->had_error = 1;
  parser->error_count++;
  free(parser->error_message);
  parser->error_message = strdup(message);

  if (parser->saw_lexical_error)
    return;

  if (parser->error_reporter) {
    SourceLocation location = source_location_create(
        parser->current_token.line, parser->current_token.column);
    location.filename = parser->source_filename;

    size_t span_len = 1;
    if (parser->current_token.lexeme.length > 0) {
      span_len = parser->current_token.lexeme.length;
    } else if (parser->current_token.value &&
               parser->current_token.value[0] != '\0') {
      span_len = strlen(parser->current_token.value);
    }
    SourceSpan span = source_span_from_location(location, span_len);

    if (suggestion) {
      error_reporter_add_error_with_span_and_suggestion(
          parser->error_reporter, ERROR_SYNTAX, span, message, suggestion);
    } else {
      const char *auto_suggestion = NULL;
      if (parser->current_token.value) {
        auto_suggestion =
            error_reporter_suggest_for_token(parser->current_token.value);
      }

      if (auto_suggestion) {
        error_reporter_add_error_with_span_and_suggestion(
            parser->error_reporter, ERROR_SYNTAX, span, message,
            auto_suggestion);
      } else {
        error_reporter_add_error_with_span(parser->error_reporter, ERROR_SYNTAX,
                                           span, message);
      }
    }
  }
}

void parser_refine_error(Parser *parser, const char *message) {
  if (!parser || !message)
    return;
  free(parser->error_message);
  parser->error_message = strdup(message);
  if (parser->error_reporter)
    error_reporter_refine_last(parser->error_reporter, message);
}

void parser_recover_from_error(Parser *parser) {
  if (!parser)
    return;

  parser->error_recovery_mode = 1;
  parser_synchronize(parser);

  parser->has_error = 0;
  free(parser->error_message);
  parser->error_message = NULL;
  parser->error_recovery_mode = 0;
}

void parser_synchronize(Parser *parser) {
  if (!parser)
    return;

  while (parser->current_token.type != TOKEN_EOF) {
    if (parser->current_token.type == TOKEN_SEMICOLON ||
        parser->current_token.type == TOKEN_NEWLINE) {
      parser_advance(parser);
      return;
    }

    switch (parser->current_token.type) {
    case TOKEN_FUNCTION:
    case TOKEN_FN:
    case TOKEN_VAR:
    case TOKEN_WORKGROUP:
    case TOKEN_PRIVATE:
    case TOKEN_BARRIER:
    case TOKEN_STRUCT:
    case TOKEN_RETURN:
    case TOKEN_IF:
    case TOKEN_WHILE:
    case TOKEN_FOR:
    case TOKEN_SWITCH:
    case TOKEN_MATCH:
    case TOKEN_BREAK:
    case TOKEN_CONTINUE:
    case TOKEN_RBRACE:
      return;
    default:
      break;
    }

    parser_advance(parser);
  }
}

void parser_recover_in_block(Parser *parser, int block_depth) {
  if (!parser)
    return;

  parser->error_recovery_mode = 1;
  while (parser->current_token.type != TOKEN_EOF) {
    if (parser->brace_depth <= block_depth) {
      if (parser->current_token.type == TOKEN_RBRACE)
        break;
      if (parser->current_token.type == TOKEN_LBRACE)
        break;
      if (!parser->recover_at_body_brace &&
          (parser->current_token.type == TOKEN_SEMICOLON ||
           parser->current_token.type == TOKEN_NEWLINE)) {
        parser_advance(parser);
        break;
      }
    }
    parser_advance(parser);
  }
  parser->error_recovery_mode = 0;
  parser->group_context = NULL;
  parser->recover_at_body_brace = 0;
}

static int parser_token_starts_declaration(TokenType type) {
  switch (type) {
  case TOKEN_IMPORT:
  case TOKEN_EXPORT:
  case TOKEN_EXTERN:
  case TOKEN_FN:
  case TOKEN_FUNCTION:
  case TOKEN_KERNEL:
  case TOKEN_STRUCT:
  case TOKEN_ENUM:
  case TOKEN_TRAIT:
  case TOKEN_IMPL:
  case TOKEN_VAR:
  case TOKEN_CONST:
  case TOKEN_AT:
    return 1;
  default:
    return 0;
  }
}

void parser_recover_to_declaration(Parser *parser) {
  if (!parser)
    return;

  parser->error_recovery_mode = 1;
  while (parser->current_token.type != TOKEN_EOF) {
    if (parser->brace_depth == 0 &&
        parser_token_starts_declaration(parser->current_token.type))
      break;
    parser_advance(parser);
  }
  parser->error_recovery_mode = 0;
  parser->group_context = NULL;

  parser->has_error = 0;
  free(parser->error_message);
  parser->error_message = NULL;
}

int parser_get_operator_precedence(TokenType type) {
  switch (type) {
  case TOKEN_DOT:
    return 13;
  case TOKEN_MULTIPLY:
  case TOKEN_DIVIDE:
  case TOKEN_PERCENT:
    return 11;
  case TOKEN_PLUS:
  case TOKEN_MINUS:
    return 10;
  case TOKEN_LSHIFT:
  case TOKEN_RSHIFT:
    return 9;
  case TOKEN_LESS_THAN:
  case TOKEN_LESS_EQUALS:
  case TOKEN_GREATER_THAN:
  case TOKEN_GREATER_EQUALS:
    return 8;
  case TOKEN_EQUALS_EQUALS:
  case TOKEN_NOT_EQUALS:
    return 7;
  case TOKEN_AMPERSAND:
    return 6;
  case TOKEN_CARET:
    return 5;
  case TOKEN_PIPE:
    return 4;
  case TOKEN_AND_AND:
    return 3;
  case TOKEN_OR_OR:
    return 2;
  default:
    return 0;
  }
}

int parser_is_binary_operator(TokenType type) {
  switch (type) {
  case TOKEN_PLUS:
  case TOKEN_MINUS:
  case TOKEN_MULTIPLY:
  case TOKEN_DIVIDE:
  case TOKEN_PERCENT:
  case TOKEN_EQUALS_EQUALS:
  case TOKEN_NOT_EQUALS:
  case TOKEN_LESS_THAN:
  case TOKEN_LESS_EQUALS:
  case TOKEN_GREATER_THAN:
  case TOKEN_GREATER_EQUALS:
  case TOKEN_AND_AND:
  case TOKEN_OR_OR:
  case TOKEN_AMPERSAND:
  case TOKEN_PIPE:
  case TOKEN_CARET:
  case TOKEN_LSHIFT:
  case TOKEN_RSHIFT:
  case TOKEN_DOT:
    return 1;
  default:
    return 0;
  }
}

static int parser_operator_opens_continuation_line(TokenType type) {
  switch (type) {
  case TOKEN_PLUS:
  case TOKEN_MINUS:
  case TOKEN_DIVIDE:
  case TOKEN_PERCENT:
  case TOKEN_EQUALS_EQUALS:
  case TOKEN_NOT_EQUALS:
  case TOKEN_LESS_THAN:
  case TOKEN_LESS_EQUALS:
  case TOKEN_GREATER_THAN:
  case TOKEN_GREATER_EQUALS:
  case TOKEN_AND_AND:
  case TOKEN_OR_OR:
  case TOKEN_AMPERSAND:
  case TOKEN_PIPE:
  case TOKEN_CARET:
  case TOKEN_LSHIFT:
  case TOKEN_RSHIFT:
    return 1;
  default:
    return 0;
  }
}

static void parser_warn_joined_line(Parser *parser, const ASTNode *left) {
  TokenType type = parser->peek_token.type;
  if ((type != TOKEN_MINUS && type != TOKEN_PLUS && type != TOKEN_AMPERSAND) ||
      !parser->error_reporter || parser->comptime_depth > 0 || !left ||
      parser->joined_line_warned == parser->peek_token.line) {
    return;
  }
  parser->joined_line_warned = parser->peek_token.line;
  const char *source = parser->lexer ? parser->lexer->source : NULL;
  const char *at = parser->peek_token.lexeme.data;
  if (!source || !at || at < source ||
      at > source + parser->lexer->length) {
    return;
  }
  const char *above = at;
  while (above > source && above[-1] != '\n') {
    above--;
  }
  for (;;) {
    if (above == source) {
      return;
    }
    above--;
    while (above > source && above[-1] != '\n') {
      above--;
    }
    const char *first = above;
    while (*first == ' ' || *first == '\t') {
      first++;
    }
    if (*first == '\n' || *first == '\r' || *first == '\0' ||
        strchr(".+-&|^/%<>=!", *first)) {
      continue;
    }
    break;
  }
  size_t indent = 1;
  while (above[indent - 1] == ' ' || above[indent - 1] == '\t') {
    indent++;
  }
  if (parser->peek_token.column > indent) {
    return;
  }
  SourceLocation location = source_location_create(parser->peek_token.line,
                                                   parser->peek_token.column);
  location.filename = parser->source_filename;
  char message[256];
  char help[320];
  snprintf(message, sizeof(message),
           "this line starts with '%s', so it continues the expression on "
           "the line above",
           parser->peek_token.value ? parser->peek_token.value : "?");
  snprintf(help, sizeof(help),
           "end the line above with ';' if this line is a statement of its "
           "own, or move the '%s' to the end of the line above to keep one "
           "expression",
           parser->peek_token.value ? parser->peek_token.value : "?");
  error_reporter_add_warning_span_suggestion(
      parser->error_reporter, ERROR_SEMANTIC,
      source_span_from_location(location, 1), message, help);
  error_reporter_set_last_code(parser->error_reporter, "M0144");
}

int parser_is_unary_operator(TokenType type) {
  switch (type) {
  case TOKEN_MINUS:
  case TOKEN_PLUS:
  case TOKEN_MULTIPLY:
  case TOKEN_AMPERSAND:
  case TOKEN_TILDE:
  case TOKEN_NOT:
    return 1;
  default:
    return 0;
  }
}

static int parser_push_extra_declaration(Parser *parser, ASTNode *node) {
  if (parser->extra_declaration_count == parser->extra_declaration_capacity) {
    size_t grown = parser->extra_declaration_capacity < 8
                       ? 8
                       : parser->extra_declaration_capacity * 2;
    ASTNode **slots =
        realloc(parser->extra_declarations, grown * sizeof(ASTNode *));
    if (!slots) {
      return 0;
    }
    parser->extra_declarations = slots;
    parser->extra_declaration_capacity = grown;
  }
  parser->extra_declarations[parser->extra_declaration_count++] = node;
  return 1;
}

ASTNode *parser_parse_program(Parser *parser) {
  if (!parser)
    return NULL;

  ASTNode *program = ast_create_program();
  if (!program)
    return NULL;

  Program *prog_data = (Program *)program->data;

  while (parser->current_token.type != TOKEN_EOF) {
    size_t token_pos_before = parser->lexer->position;

    if (parser->current_token.type == TOKEN_NEWLINE ||
        parser->current_token.type == TOKEN_SEMICOLON) {
      parser_advance(parser);
      continue;
    }

    ASTNode *declaration = parser_parse_declaration(parser);

    if (declaration) {
      prog_data->declarations =
          realloc(prog_data->declarations,
                  (prog_data->declaration_count + 1) * sizeof(ASTNode *));
      if (prog_data->declarations) {
        prog_data->declarations[prog_data->declaration_count] = declaration;
        prog_data->declaration_count++;
        ast_add_child(program, declaration);
      }
      for (size_t e = 0; e < parser->extra_declaration_count; e++) {
        ASTNode *extra = parser->extra_declarations[e];
        parser->extra_declarations[e] = NULL;
        prog_data->declarations =
            realloc(prog_data->declarations,
                    (prog_data->declaration_count + 1) * sizeof(ASTNode *));
        if (prog_data->declarations) {
          prog_data->declarations[prog_data->declaration_count] = extra;
          prog_data->declaration_count++;
          ast_add_child(program, extra);
        }
      }
      parser->extra_declaration_count = 0;
    } else {
      for (size_t e = 0; e < parser->extra_declaration_count; e++) {
        ast_destroy_node(parser->extra_declarations[e]);
      }
      parser->extra_declaration_count = 0;
      if (!parser->has_error) {
        parser_set_error(parser, "Failed to parse declaration");
        parser_advance(parser);
      }
    }

    if (parser->has_error) {
      parser_recover_to_declaration(parser);
      if (parser->current_token.type != TOKEN_EOF &&
          parser->lexer->position == token_pos_before) {
        parser_advance(parser);
      }
    }
  }

  return program;
}

static ASTNode *parser_parse_extern_var_declaration(Parser *parser);

typedef struct {
  int is_inline;
  int is_inline_contract;
  int is_noinline;
  int is_pure;
  int is_noalloc;
  int is_noreturn;
  int is_test;
  int is_swappable;
  int is_naked;
  int is_interrupt;
  int is_rule;
  int is_explicit;
  int simd_mode;
  int unroll_factor;
  unsigned long long alignment;
  int uniform_mode;
  int conflict_free_mode;
  int parallel_mode;
  char *numerics_contract;
  int meta_role;
  int meta_optimized;
  char *meta_point;
  MetaDecorator *meta;
  size_t meta_count;
} ParsedDecorators;

static int *parser_flag_decorator(ParsedDecorators *out, const char *name) {
  static const struct {
    const char *name;
    size_t offset;
  } flags[] = {
      {"noalloc", offsetof(ParsedDecorators, is_noalloc)},
      {"noreturn", offsetof(ParsedDecorators, is_noreturn)},
      {"noinline", offsetof(ParsedDecorators, is_noinline)},
      {"pure", offsetof(ParsedDecorators, is_pure)},
      {"test", offsetof(ParsedDecorators, is_test)},
      {"swappable", offsetof(ParsedDecorators, is_swappable)},
      {"naked", offsetof(ParsedDecorators, is_naked)},
      {"interrupt", offsetof(ParsedDecorators, is_interrupt)},
      {"rule", offsetof(ParsedDecorators, is_rule)},
      {"explicit", offsetof(ParsedDecorators, is_explicit)},
  };
  for (size_t i = 0; i < sizeof(flags) / sizeof(flags[0]); i++) {
    if (strcmp(name, flags[i].name) == 0) {
      return (int *)((char *)out + flags[i].offset);
    }
  }
  return NULL;
}

static int parser_take_flag_decorator(Parser *parser, int *flag,
                                      const char *name) {
  if (*flag) {
    char message[96];
    snprintf(message, sizeof(message), "Duplicate '@%s' decorator", name);
    parser_set_error(parser, message);
    return 0;
  }
  *flag = 1;
  parser_advance(parser);
  return 1;
}

static int parser_parse_meta_decorator(Parser *parser, ParsedDecorators *out) {
  MetaDecorator *grown =
      realloc(out->meta, (out->meta_count + 1) * sizeof(MetaDecorator));
  if (!grown) {
    return 0;
  }
  out->meta = grown;
  MetaDecorator *entry = &out->meta[out->meta_count++];
  memset(entry, 0, sizeof(*entry));
  entry->name = strdup(parser->current_token.value);
  entry->location = parser_current_location(parser);
  parser_advance(parser);
  if (parser->current_token.type != TOKEN_LPAREN) {
    return 1;
  }
  parser_advance(parser);
  while (parser->current_token.type != TOKEN_RPAREN) {
    char *label = NULL;
    int named = parser->current_token.type != TOKEN_STRING &&
                parser->current_token.type != TOKEN_NUMBER &&
                parser->current_token.value &&
                isalpha((unsigned char)parser->current_token.value[0]) &&
                parser->peek_token.type == TOKEN_COLON;
    if (!named && parser->current_token.type != TOKEN_STRING &&
        parser->current_token.type != TOKEN_NUMBER &&
        !parser_is_identifier_like(parser->current_token.type)) {
      parser_set_error(parser, "A decorator's arguments are names, numbers and "
                               "strings, because they are read before the "
                               "program has types");
      return 0;
    }
    if (named) {
      label = strdup(parser->current_token.value);
      parser_advance(parser);
      parser_advance(parser);
      if (parser->current_token.type != TOKEN_STRING &&
          parser->current_token.type != TOKEN_NUMBER &&
          !parser_is_identifier_like(parser->current_token.type)) {
        free(label);
        parser_set_error(parser, "A named decorator argument is `name: value`, "
                                 "and the value is a name, a number or a "
                                 "string");
        return 0;
      }
    }
    char **args =
        realloc(entry->args, (entry->arg_count + 1) * sizeof(char *));
    if (!args) {
      free(label);
      return 0;
    }
    entry->args = args;
    char **names =
        realloc(entry->arg_names, (entry->arg_count + 1) * sizeof(char *));
    if (!names) {
      free(label);
      return 0;
    }
    entry->arg_names = names;
    unsigned char *quoted = realloc(entry->arg_quoted, entry->arg_count + 1);
    if (!quoted) {
      free(label);
      return 0;
    }
    entry->arg_quoted = quoted;
    entry->arg_names[entry->arg_count] = label;
    entry->arg_quoted[entry->arg_count] =
        parser->current_token.type == TOKEN_STRING;
    entry->args[entry->arg_count++] = strdup(parser->current_token.value);
    parser_advance(parser);
    if (parser->current_token.type == TOKEN_COMMA) {
      parser_advance(parser);
    } else if (parser->current_token.type != TOKEN_RPAREN) {
      parser_set_error(parser, "Expected ',' or ')' in decorator arguments");
      return 0;
    }
  }
  parser_advance(parser);
  return 1;
}

static int parser_parse_numerics_decorator(Parser *parser,
                                           ParsedDecorators *out) {
  if (out->numerics_contract) {
    parser_set_error(parser, "Duplicate '@numerics' decorator");
    return 0;
  }
  parser_advance(parser);
  if (!parser_expect(parser, TOKEN_LPAREN)) {
    parser_set_error(parser, "Expected '(contract)' after '@numerics'");
    return 0;
  }
  if (!parser_is_identifier_like(parser->current_token.type)) {
    parser_set_error(parser,
                     "'@numerics' names a contract: a const of type Numerics");
    return 0;
  }
  out->numerics_contract = strdup(parser->current_token.value);
  parser_advance(parser);
  if (!parser_expect(parser, TOKEN_RPAREN)) {
    return 0;
  }
  return 1;
}

static int parser_parse_unroll_decorator(Parser *parser,
                                         ParsedDecorators *out) {
  if (out->unroll_factor) {
    parser_set_error(parser, "Duplicate '@unroll' decorator");
    return 0;
  }
  parser_advance(parser);
  if (parser->current_token.type != TOKEN_LPAREN) {
    out->unroll_factor = -1;
    return 1;
  }
  parser_advance(parser);
  if (parser->current_token.type != TOKEN_NUMBER ||
      strchr(parser->current_token.value, '.')) {
    parser_set_error(parser,
                     "Expected an integer unroll factor in '@unroll(n)'");
    return 0;
  }
  long long factor = strtoll(parser->current_token.value, NULL, 0);
  if (factor < 2 || factor > 64) {
    parser_set_error(parser, "'@unroll' factor must be between 2 and 64");
    return 0;
  }
  out->unroll_factor = (int)factor;
  parser_advance(parser);
  if (!parser_expect(parser, TOKEN_RPAREN)) {
    return 0;
  }
  return 1;
}

static int parser_parse_align_decorator(Parser *parser,
                                        ParsedDecorators *out) {
  static const char *const usage =
      "'@align(N)' takes one power of two up to 2097152, the number of "
      "bytes the address is a multiple of";
  char *end = NULL;
  unsigned long long alignment;
  if (out->alignment) {
    parser_set_error(parser, "Duplicate '@align' decorator");
    return 0;
  }
  parser_advance(parser);
  if (!parser_expect(parser, TOKEN_LPAREN)) {
    parser_set_error(parser, usage);
    return 0;
  }
  if (parser->current_token.type != TOKEN_NUMBER) {
    parser_set_error(parser, usage);
    return 0;
  }
  alignment = strtoull(parser->current_token.value, &end, 0);
  if (!alignment || (end && *end) || (alignment & (alignment - 1)) ||
      alignment > 0x200000ull) {
    parser_set_error(parser, usage);
    return 0;
  }
  out->alignment = alignment;
  parser_advance(parser);
  return parser_expect(parser, TOKEN_RPAREN);
}

static int parser_parse_one_decorator(Parser *parser,
                                      ParsedDecorators *out) {
  parser_advance(parser);
  if (!parser_is_identifier_like(parser->current_token.type)) {
    parser_set_error(parser,
                     "Expected a decorator name after '@' (one of 'inline', "
                     "'noinline', 'pure', 'noalloc', 'simd', 'swappable')");
    return 0;
  }
  const char *name = parser->current_token.value;
  if (strcmp(name, "inline") == 0) {
    if (out->is_inline) {
      parser_set_error(parser, "Duplicate '@inline' decorator");
      return 0;
    }
    out->is_inline = 1;
    parser_advance(parser);
    if (parser->current_token.type == TOKEN_NOT) {
      out->is_inline_contract = 1;
      parser_advance(parser);
    }
  } else if (parser_flag_decorator(out, name)) {
    return parser_take_flag_decorator(parser, parser_flag_decorator(out, name),
                                      name);
  } else if (strcmp(name, "conflict_free") == 0) {
    if (out->conflict_free_mode) {
      parser_set_error(parser, "Duplicate '@conflict_free' decorator");
      return 0;
    }
    parser_advance(parser);
    out->conflict_free_mode = 1;
    if (parser->current_token.type == TOKEN_NOT) {
      out->conflict_free_mode = 2;
      parser_advance(parser);
    }
  } else if (strcmp(name, "uniform") == 0) {
    if (out->uniform_mode) {
      parser_set_error(parser, "Duplicate '@uniform' decorator");
      return 0;
    }
    parser_advance(parser);
    out->uniform_mode = 1;
    if (parser->current_token.type == TOKEN_NOT) {
      out->uniform_mode = 2;
      parser_advance(parser);
    }
  } else if (strcmp(name, "simd") == 0) {
    if (out->simd_mode != SIMD_ATTR_NONE) {
      parser_set_error(parser, "Duplicate '@simd' decorator");
      return 0;
    }
    parser_advance(parser);
    out->simd_mode = SIMD_ATTR_HINT;
    if (parser->current_token.type == TOKEN_NOT) {
      out->simd_mode = SIMD_ATTR_CONTRACT;
      parser_advance(parser);
    }
  } else if (strcmp(name, "numerics") == 0) {
    if (!parser_parse_numerics_decorator(parser, out)) {
      return 0;
    }
  } else if (strcmp(name, "parallel") == 0) {
    if (out->parallel_mode) {
      parser_set_error(parser, "Duplicate '@parallel' decorator");
      return 0;
    }
    parser_advance(parser);
    out->parallel_mode = 1;
  } else if (strcmp(name, "unroll") == 0) {
    if (!parser_parse_unroll_decorator(parser, out)) {
      return 0;
    }
  } else if (strcmp(name, "align") == 0) {
    if (!parser_parse_align_decorator(parser, out)) {
      return 0;
    }
  } else if (strcmp(name, "pass") == 0 || strcmp(name, "regalloc") == 0) {
    if (out->meta_role != META_ROLE_NONE) {
      parser_set_error(parser, "A function is one metafunction: '@layout', "
                               "'@generate', '@pass' or '@regalloc', once");
      return 0;
    }
    int is_pass = strcmp(name, "pass") == 0;
    out->meta_role = is_pass ? META_ROLE_PASS : META_ROLE_REGALLOC;
    parser_advance(parser);
    if (is_pass) {
      if (parser->current_token.type != TOKEN_LPAREN) {
        parser_set_error(parser, "'@pass' names the optimizer point it runs at, "
                                 "as in '@pass(cleanup)'");
        return 0;
      }
      parser_advance(parser);
      if (!parser_is_identifier_like(parser->current_token.type)) {
        parser_set_error(parser, "'@pass' names the optimizer point it runs at, "
                                 "as in '@pass(cleanup)'");
        return 0;
      }
      out->meta_point = strdup(parser->current_token.value);
      parser_advance(parser);
      if (!parser_expect(parser, TOKEN_RPAREN)) {
        return 0;
      }
    }
  } else if (strcmp(name, "layout") == 0 || strcmp(name, "generate") == 0) {
    if (out->meta_role != META_ROLE_NONE) {
      parser_set_error(parser, "A function is one metafunction: '@layout', "
                               "'@generate', '@pass' or '@regalloc', once");
      return 0;
    }
    out->meta_role =
        strcmp(name, "layout") == 0 ? META_ROLE_LAYOUT : META_ROLE_GENERATE;
    int is_generator = out->meta_role == META_ROLE_GENERATE;
    parser_advance(parser);
    if (is_generator && parser->current_token.type == TOKEN_LPAREN) {
      parser_advance(parser);
      if (!parser_is_identifier_like(parser->current_token.type) ||
          strcmp(parser->current_token.value, "optimized") != 0) {
        parser_set_error(parser, "'@generate' takes one argument, 'optimized', "
                                 "to read the function after the optimizer");
        return 0;
      }
      out->meta_optimized = 1;
      parser_advance(parser);
      if (!parser_expect(parser, TOKEN_RPAREN)) {
        return 0;
      }
    }
  } else if (!parser_parse_meta_decorator(parser, out)) {
    return 0;
  }
  return 1;
}

static int parser_parse_decorator_chain(Parser *parser, ParsedDecorators *out) {
  out->is_inline = 0;
  out->is_inline_contract = 0;
  out->is_noinline = 0;
  out->is_pure = 0;
  out->is_noalloc = 0;
  out->is_noreturn = 0;
  out->is_test = 0;
  out->is_swappable = 0;
  out->is_naked = 0;
  out->is_interrupt = 0;
  out->is_rule = 0;
  out->is_explicit = 0;
  out->simd_mode = SIMD_ATTR_NONE;
  out->unroll_factor = 0;
  out->alignment = 0;
  out->uniform_mode = 0;
  out->conflict_free_mode = 0;
  out->parallel_mode = 0;
  out->numerics_contract = NULL;
  out->meta_role = META_ROLE_NONE;
  out->meta_optimized = 0;
  out->meta_point = NULL;
  out->meta = NULL;
  out->meta_count = 0;

  while (parser->current_token.type == TOKEN_AT) {
    if (!parser_parse_one_decorator(parser, out)) {
      return 0;
    }
    while (parser->current_token.type == TOKEN_NEWLINE) {
      parser_advance(parser);
    }
  }

  if (out->is_inline && out->is_noinline) {
    parser_set_error(parser,
                     "'@inline' and '@noinline' are mutually exclusive");
    return 0;
  }
  if (out->meta_role != META_ROLE_NONE &&
      (out->is_inline || out->is_noinline || out->is_pure || out->is_noalloc ||
       out->is_test || out->is_swappable || out->is_naked ||
       out->is_interrupt || out->is_rule || out->is_explicit ||
       out->simd_mode != SIMD_ATTR_NONE || out->meta_count > 0)) {
    parser_set_error(parser,
                     "'@layout' and '@generate' stand alone: a metafunction "
                     "runs while compiling and never becomes code, so no other "
                     "decorator applies to it");
    return 0;
  }
  if (out->is_rule &&
      (out->is_inline || out->is_noinline || out->is_pure || out->is_noalloc ||
       out->is_test || out->is_swappable || out->is_naked ||
       out->is_interrupt || out->is_explicit ||
       out->simd_mode != SIMD_ATTR_NONE)) {
    parser_set_error(parser,
                     "'@rule' stands alone: a rule runs while compiling and "
                     "never becomes code, so no other decorator applies to it");
    return 0;
  }
  if (out->is_swappable && out->is_inline) {
    parser_set_error(parser,
                     "'@swappable' and '@inline' are mutually exclusive: a "
                     "swap replaces a function at its call boundary, and "
                     "inlining removes that boundary");
    return 0;
  }
  return 1;
}

static ASTNode *parser_parse_comptime_for(Parser *parser, int declarations);
static ASTNode *parser_parse_type_declaration(Parser *parser);
static char *parser_parse_type_annotation(Parser *parser);

static int parser_has_function_decorator(const ParsedDecorators *decos) {
  return decos->is_inline || decos->is_noinline || decos->is_pure ||
         decos->is_noalloc || decos->is_test || decos->is_swappable ||
         decos->is_naked || decos->is_interrupt || decos->is_explicit ||
         decos->is_rule || decos->simd_mode != SIMD_ATTR_NONE;
}

static ASTNode *parser_parse_decorated_declaration(Parser *parser) {
  ParsedDecorators decos;
  if (!parser_parse_decorator_chain(parser, &decos))
    return NULL;
  ASTNode *decl = parser_parse_declaration(parser);
  if (!decl)
    return NULL;
  int only_library_decorators =
      decos.meta_count > 0 && !decos.is_noreturn && !decos.alignment &&
      !parser_has_function_decorator(&decos) &&
      decos.meta_role == META_ROLE_NONE;
  if (only_library_decorators && decl->type == AST_STRUCT_DECLARATION) {
    StructDeclaration *sd = (StructDeclaration *)decl->data;
    sd->meta_decorators = decos.meta;
    sd->meta_decorator_count = decos.meta_count;
    return decl;
  }
  if (only_library_decorators && decl->type == AST_TRAIT_DECLARATION) {
    TraitDeclaration *td = (TraitDeclaration *)decl->data;
    td->meta_decorators = decos.meta;
    td->meta_decorator_count = decos.meta_count;
    return decl;
  }
  if (decos.alignment && decl->type == AST_VAR_DECLARATION &&
      decos.meta_count == 0 && !decos.is_noreturn &&
      !parser_has_function_decorator(&decos) &&
      decos.meta_role == META_ROLE_NONE) {
    VarDeclaration *vd = (VarDeclaration *)decl->data;
    if (vd->is_extern) {
      parser_set_error(parser,
                       "'@align' places a variable, and an extern variable "
                       "is placed by the module that defines it");
      ast_destroy_node(decl);
      return NULL;
    }
    vd->alignment = decos.alignment;
    return decl;
  }
  if (decl->type != AST_FUNCTION_DECLARATION) {
    parser_set_error(parser,
                     "Decorators (@inline/@noinline/@pure/@simd) may only "
                     "precede a function declaration; '@align(N)' may "
                     "precede a global variable");
    ast_destroy_node(decl);
    return NULL;
  }
  FunctionDeclaration *fd = (FunctionDeclaration *)decl->data;
  fd->meta_decorators = decos.meta;
  fd->meta_decorator_count = decos.meta_count;
  fd->meta_role = decos.meta_role;
  fd->meta_optimized = decos.meta_optimized;
  fd->meta_point = decos.meta_point;
  int only_noreturn =
      decos.is_noreturn && !parser_has_function_decorator(&decos) &&
      decos.meta_count == 0 && decos.meta_role == META_ROLE_NONE;
  if (fd->is_extern && !only_noreturn) {
    parser_set_error(parser,
                     "Decorators cannot be applied to extern functions");
    ast_destroy_node(decl);
    return NULL;
  }
  if (decos.unroll_factor) {
    parser_set_error(parser,
                     "'@unroll' applies to a loop, not a function");
    ast_destroy_node(decl);
    return NULL;
  }
  fd->is_inline = decos.is_inline;
  fd->is_inline_contract = decos.is_inline_contract;
  fd->is_noinline = decos.is_noinline;
  fd->is_pure = decos.is_pure;
  fd->is_noalloc = decos.is_noalloc;
  fd->is_noreturn = decos.is_noreturn;
  fd->is_test = decos.is_test;
  fd->is_swappable = decos.is_swappable;
  fd->is_naked = decos.is_naked;
  fd->is_interrupt = decos.is_interrupt;
  fd->alignment = decos.alignment;
  fd->is_rule = decos.is_rule;
  fd->is_explicit = decos.is_explicit;
  fd->simd_mode = decos.simd_mode;
  fd->numerics_contract = decos.numerics_contract;
  if (fd->is_naked && fd->is_interrupt) {
    parser_set_error(parser,
                     "'@naked' and '@interrupt' are mutually exclusive: an "
                     "interrupt handler needs the entry stub '@naked' "
                     "removes");
    ast_destroy_node(decl);
    return NULL;
  }
  if ((fd->is_naked || fd->is_interrupt) && fd->is_inline) {
    parser_set_error(parser,
                     "'@naked' and '@interrupt' functions cannot be inlined");
    ast_destroy_node(decl);
    return NULL;
  }
  return decl;
}

static ASTNode *parser_parse_extern_declaration(Parser *parser) {
  parser_advance(parser);
  parser_promote_kernel_keyword(parser);
  if (parser->current_token.type == TOKEN_FUNCTION ||
      parser->current_token.type == TOKEN_FN ||
      parser->current_token.type == TOKEN_KERNEL) {
    ASTNode *decl = parser_parse_function_declaration(parser);
    if (decl && decl->data) {
      FunctionDeclaration *func_data = (FunctionDeclaration *)decl->data;
      if (func_data->body != NULL) {
        parser_set_error(parser,
                         func_data->is_kernel
                             ? "An 'extern kernel' declaration must not have "
                               "a body; the device module defines it"
                             : "Extern functions must not have a body");
        ast_destroy_node(decl);
        return NULL;
      }
      func_data->is_extern = 1;
    }
    return decl;
  }
  if (parser->current_token.type == TOKEN_VAR) {
    return parser_parse_extern_var_declaration(parser);
  }
  parser_set_error(parser, "Expected 'fn', 'kernel', or 'var' after 'extern'");
  return NULL;
}

static void parser_free_string_array(char **values, size_t count);

static ASTNode *parser_parse_effect_declaration(Parser *parser) {
  SourceLocation location = parser_current_location(parser);
  parser_advance(parser);
  if (!parser_is_identifier_like(parser->current_token.type)) {
    parser_set_error(parser, "Expected an effect name after 'effect'");
    return NULL;
  }
  char *name = strdup(parser->current_token.value);
  parser_advance(parser);
  if (parser->current_token.type != TOKEN_SEMICOLON) {
    parser_set_error(parser, "Expected ';' after the effect name: an effect "
                             "is declared as 'effect Name;'");
    free(name);
    return NULL;
  }
  parser_advance(parser);
  ASTNode *decl = ast_create_effect_declaration(name, location);
  free(name);
  return decl;
}

typedef struct {
  char **names[4];
  size_t counts[4];
} ParsedEffectClauses;

static void parser_free_effect_clauses(ParsedEffectClauses *clauses) {
  for (int c = 0; c < 4; c++) {
    parser_free_string_array(clauses->names[c], clauses->counts[c]);
    clauses->names[c] = NULL;
    clauses->counts[c] = 0;
  }
}

static int parser_effect_clause_index(const Parser *parser) {
  static const char *const words[4] = {"with", "forbids", "requires",
                                       "provides"};
  if (!parser_is_identifier_like(parser->current_token.type) ||
      !parser->current_token.value) {
    return -1;
  }
  for (int c = 0; c < 4; c++) {
    if (strcmp(parser->current_token.value, words[c]) == 0) {
      return c;
    }
  }
  return -1;
}

static int parser_at_effect_name(const Parser *parser) {
  return parser_is_identifier_like(parser->current_token.type) ||
         parser->current_token.type == TOKEN_ASM;
}

static int parser_parse_effect_name_list(Parser *parser, char ***out_names,
                                         size_t *out_count) {
  char **names = NULL;
  size_t count = 0;
  size_t capacity = 0;
  for (;;) {
    if (!parser_at_effect_name(parser)) {
      parser_set_error(parser, "Expected an effect name");
      parser_free_string_array(names, count);
      return 0;
    }
    if (count == capacity) {
      size_t next = capacity ? capacity * 2 : 4;
      char **grown = realloc(names, next * sizeof(char *));
      if (!grown) {
        parser_free_string_array(names, count);
        return 0;
      }
      names = grown;
      capacity = next;
    }
    names[count] = strdup(parser->current_token.type == TOKEN_ASM
                              ? "asm"
                              : parser->current_token.value);
    if (!names[count]) {
      parser_free_string_array(names, count);
      return 0;
    }
    count++;
    parser_advance(parser);
    if (parser->current_token.type != TOKEN_COMMA) {
      break;
    }
    if (parser_is_identifier_like(parser->peek_token.type)) {
      const Lexer *lexer = parser->lexer;
      size_t at = lexer->position;
      while (at < lexer->length &&
             (lexer->source[at] == ' ' || lexer->source[at] == '\t')) {
        at++;
      }
      if (at < lexer->length && lexer->source[at] == ':') {
        break;
      }
    }
    parser_advance(parser);
  }
  *out_names = names;
  *out_count = count;
  return 1;
}

static int parser_newline_continues_clause(Parser *parser,
                                           const char *const *words,
                                           int word_count) {
  while (parser->current_token.type == TOKEN_NEWLINE) {
    const Lexer *lexer = parser->lexer;
    size_t at = lexer->position;
    int found = 0;
    if (parser->peek_token.type == TOKEN_NEWLINE) {
      parser_advance(parser);
      continue;
    }
    if (!parser_is_identifier_like(parser->peek_token.type) ||
        !parser->peek_token.value) {
      return 0;
    }
    for (int c = 0; c < word_count; c++) {
      found |= strcmp(parser->peek_token.value, words[c]) == 0;
    }
    while (at < lexer->length &&
           (lexer->source[at] == ' ' || lexer->source[at] == '\t')) {
      at++;
    }
    if (!found || at >= lexer->length ||
        !(isalpha((unsigned char)lexer->source[at]) ||
          lexer->source[at] == '_')) {
      return 0;
    }
    parser_advance(parser);
    return 1;
  }
  return 0;
}

static int parser_parse_effect_clauses(Parser *parser,
                                       ParsedEffectClauses *clauses) {
  static const char *const words[4] = {"with", "forbids", "requires",
                                       "provides"};
  memset(clauses, 0, sizeof(*clauses));
  for (;;) {
    parser_newline_continues_clause(parser, words, 4);
    int clause = parser_effect_clause_index(parser);
    if (clause < 0) {
      return 1;
    }
    if (clauses->counts[clause] > 0) {
      char message[128];
      snprintf(message, sizeof(message),
               "'%s' appears twice on this function; list every effect in "
               "the one clause",
               words[clause]);
      parser_set_error(parser, message);
      parser_free_effect_clauses(clauses);
      return 0;
    }
    parser_advance(parser);
    if (!parser_parse_effect_name_list(parser, &clauses->names[clause],
                                       &clauses->counts[clause])) {
      parser_free_effect_clauses(clauses);
      return 0;
    }
  }
}

static int parser_parse_deadline_clause(Parser *parser, long long *out_cycles,
                                        int *out_present, int *out_inclusive) {
  *out_cycles = 0;
  *out_present = 0;
  *out_inclusive = 0;
  if (parser->current_token.type != TOKEN_WHERE) {
    return 1;
  }
  if (!parser_is_identifier_like(parser->peek_token.type) ||
      !parser->peek_token.value ||
      strcmp(parser->peek_token.value, "cycles") != 0) {
    return 1;
  }
  parser_advance(parser);
  parser_advance(parser);
  if (parser->current_token.type == TOKEN_LESS_THAN) {
    *out_inclusive = 0;
  } else if (parser->current_token.type == TOKEN_LESS_EQUALS) {
    *out_inclusive = 1;
  } else {
    parser_set_error(parser,
                     "A deadline is written 'where cycles < N' or 'where "
                     "cycles <= N'");
    return 0;
  }
  parser_advance(parser);
  if (parser->current_token.type != TOKEN_NUMBER ||
      !parser->current_token.value) {
    parser_set_error(parser,
                     "Expected the cycle count after 'cycles <': a deadline "
                     "is a number the compiler can compare against");
    return 0;
  }
  *out_cycles = strtoll(parser->current_token.value, NULL, 0);
  if (*out_cycles <= 0) {
    parser_set_error(parser, "A deadline has to be a positive cycle count");
    return 0;
  }
  *out_present = 1;
  parser_advance(parser);
  return 1;
}

static int parser_apply_effect_clauses(FunctionDeclaration *decl,
                                       ParsedEffectClauses *clauses) {
  for (int c = 0; c < 4; c++) {
    if (!ast_function_set_effects(decl, c, clauses->names[c],
                                  clauses->counts[c])) {
      return 0;
    }
  }
  parser_free_effect_clauses(clauses);
  return 1;
}

static int parser_consume_type_arg_close(Parser *parser);

static ASTNode *parser_parse_type_declaration(Parser *parser) {
  SourceLocation location = parser_current_location(parser);
  parser_advance(parser);
  if (!parser_is_identifier_like(parser->current_token.type)) {
    parser_set_error(parser, "Expected a type name after 'type'");
    return NULL;
  }
  char *name = strdup(parser->current_token.value);
  char *type_params[4];
  size_t type_param_count = 0;
  parser_advance(parser);
  if (parser->current_token.type == TOKEN_LESS_THAN) {
    parser_advance(parser);
    while (parser_is_identifier_like(parser->current_token.type)) {
      if (type_param_count >= 4) {
        parser_set_error(parser, "A declared type takes at most 4 parameters");
        free(name);
        return NULL;
      }
      type_params[type_param_count++] = strdup(parser->current_token.value);
      parser_advance(parser);
      if (parser->current_token.type != TOKEN_COMMA) {
        break;
      }
      parser_advance(parser);
    }
    if (!parser_consume_type_arg_close(parser) || type_param_count == 0) {
      parser_set_error(parser,
                       "Expected one or more parameter names inside '<...>'");
      for (size_t i = 0; i < type_param_count; i++) {
        free(type_params[i]);
      }
      free(name);
      return NULL;
    }
  }
  if (parser->current_token.type != TOKEN_EQUALS) {
    parser_set_error(parser,
                     "Expected '=' after the type name: a type is declared "
                     "as 'type Name = Base where predicate;'");
    for (size_t i = 0; i < type_param_count; i++) {
      free(type_params[i]);
    }
    free(name);
    return NULL;
  }
  parser_advance(parser);
  char *base = parser_parse_type_annotation(parser);
  if (!base) {
    free(name);
    return NULL;
  }
  ASTNode *predicate = NULL;
  char *binding = NULL;
  if (parser->current_token.type == TOKEN_WHERE) {
    parser_advance(parser);
    if (parser_is_identifier_like(parser->current_token.type) &&
        parser->peek_token.type == TOKEN_COLON) {
      binding = strdup(parser->current_token.value);
      parser_advance(parser);
      parser_advance(parser);
    }
    predicate = parser_parse_expression(parser);
    if (!predicate) {
      free(binding);
      free(name);
      free(base);
      return NULL;
    }
  }
  if (parser->current_token.type != TOKEN_SEMICOLON) {
    parser_set_error(parser, "Expected ';' after the type declaration");
    free(binding);
    free(name);
    free(base);
    if (predicate) {
      ast_destroy_node(predicate);
    }
    return NULL;
  }
  parser_advance(parser);
  ASTNode *decl =
      ast_create_type_declaration(name, base, binding, predicate, location);
  if (decl && decl->data && type_param_count > 0) {
    TypeDeclaration *data = (TypeDeclaration *)decl->data;
    data->type_params = malloc(type_param_count * sizeof(char *));
    if (data->type_params) {
      for (size_t i = 0; i < type_param_count; i++) {
        data->type_params[i] = (char *)string_intern(type_params[i]);
      }
      data->type_param_count = type_param_count;
    }
  }
  for (size_t i = 0; i < type_param_count; i++) {
    free(type_params[i]);
  }
  free(binding);
  free(name);
  free(base);
  return decl;
}

static ASTNode *parser_parse_exported_declaration(Parser *parser) {
  parser_advance(parser);
  ASTNode *decl = NULL;
  if (parser_at_contextual_keyword(parser, "type", TOKEN_IDENTIFIER)) {
    decl = parser_parse_type_declaration(parser);
    if (decl && decl->data) {
      ((TypeDeclaration *)decl->data)->is_exported = 1;
    }
  } else if (parser_at_contextual_keyword(parser, "effect", TOKEN_IDENTIFIER)) {
    decl = parser_parse_effect_declaration(parser);
    if (decl && decl->data) {
      ((EffectDeclaration *)decl->data)->is_exported = 1;
    }
  } else if (parser->current_token.type == TOKEN_FUNCTION ||
      parser->current_token.type == TOKEN_FN) {
    decl = parser_parse_function_declaration(parser);
    if (decl && decl->data) {
      ((FunctionDeclaration *)decl->data)->is_exported = 1;
    }
  } else if (parser->current_token.type == TOKEN_STRUCT) {
    decl = parser_parse_struct_declaration(parser);
    if (decl && decl->data) {
      ((StructDeclaration *)decl->data)->is_exported = 1;
    }
  } else if (parser->current_token.type == TOKEN_ENUM) {
    decl = parser_parse_enum_declaration(parser);
    if (decl && decl->data) {
      ((EnumDeclaration *)decl->data)->is_exported = 1;
    }
  } else if (parser->current_token.type == TOKEN_TRAIT) {
    decl = parser_parse_trait_declaration(parser);
    if (decl && decl->data) {
      ((TraitDeclaration *)decl->data)->is_exported = 1;
    }
  } else if (parser->current_token.type == TOKEN_VAR ||
             parser->current_token.type == TOKEN_CONST) {
    decl = parser_parse_var_declaration(parser);
    if (decl && decl->data) {
      ((VarDeclaration *)decl->data)->is_exported = 1;
    }
  } else if (parser->current_token.type == TOKEN_EXTERN) {
    parser_advance(parser);
    if (parser->current_token.type == TOKEN_FUNCTION ||
        parser->current_token.type == TOKEN_FN) {
      decl = parser_parse_function_declaration(parser);
      if (decl && decl->data) {
        FunctionDeclaration *func_data = (FunctionDeclaration *)decl->data;
        if (func_data->body != NULL) {
          parser_set_error(parser, "Extern functions must not have a body");
          ast_destroy_node(decl);
          return NULL;
        }
        func_data->is_extern = 1;
        func_data->is_exported = 1;
      }
    } else if (parser->current_token.type == TOKEN_VAR) {
      decl = parser_parse_extern_var_declaration(parser);
      if (decl && decl->data) {
        ((VarDeclaration *)decl->data)->is_exported = 1;
      }
    } else {
      parser_set_error(parser,
                       "Expected 'fn' or 'var' after 'export extern'");
      return NULL;
    }
  } else if (parser->current_token.type == TOKEN_AT) {
    parser_set_error(parser,
                     "Decorators must precede 'export' (write "
                     "'@inline export fn', not 'export @inline ...')");
    return NULL;
  } else {
    parser_set_error(parser, "Expected 'fn', 'var', 'const', 'struct', "
                             "'enum', 'trait', or 'extern' after 'export'");
    return NULL;
  }
  return decl;
}

static int parser_parse_parameter_list(Parser *parser, char ***out_names,
                                       char ***out_types, size_t *out_count);
static char *parser_parse_type_annotation(Parser *parser);

static void parser_free_rewrite_parts(char **param_names, char **param_types,
                                      size_t param_count, char *return_type,
                                      char *rule_name, ASTNode *from_expr,
                                      ASTNode *to_expr, ASTNode *where_expr) {
  for (size_t i = 0; i < param_count; i++) {
    free(param_names[i]);
    free(param_types[i]);
  }
  free(param_names);
  free(param_types);
  free(return_type);
  free(rule_name);
  ast_destroy_node(from_expr);
  ast_destroy_node(to_expr);
  ast_destroy_node(where_expr);
}

static ASTNode *parser_make_rewrite_side(const char *prefix,
                                         const char *rule_name,
                                         char **param_names,
                                         char **param_types,
                                         size_t param_count,
                                         const char *return_type,
                                         ASTNode *expr, SourceLocation location,
                                         int role) {
  ASTNode *return_stmt = ast_create_node(AST_RETURN_STATEMENT, expr->location);
  if (!return_stmt) {
    return NULL;
  }
  ReturnStatement *ret_data = malloc(sizeof(ReturnStatement));
  ASTNode **values = malloc(sizeof(ASTNode *));
  if (!ret_data || !values) {
    free(ret_data);
    free(values);
    free(return_stmt);
    return NULL;
  }
  values[0] = expr;
  ret_data->value = expr;
  ret_data->values = values;
  ret_data->value_count = 1;
  ret_data->implicit_tail = RETURN_WRITTEN;
  return_stmt->data = ret_data;
  ast_add_child(return_stmt, expr);

  ASTNode *body = ast_create_program();
  if (!body) {
    ast_destroy_node(return_stmt);
    return NULL;
  }
  Program *body_data = (Program *)body->data;
  body_data->declarations = malloc(sizeof(ASTNode *));
  if (!body_data->declarations) {
    ast_destroy_node(return_stmt);
    ast_destroy_node(body);
    return NULL;
  }
  body_data->declarations[0] = return_stmt;
  body_data->declaration_count = 1;
  ast_add_child(body, return_stmt);

  size_t name_length = strlen(prefix) + strlen(rule_name) + 1;
  char *name = malloc(name_length);
  if (!name) {
    ast_destroy_node(body);
    return NULL;
  }
  snprintf(name, name_length, "%s%s", prefix, rule_name);
  ASTNode *decl = ast_create_function_declaration(
      name, param_names, param_types, param_count, return_type, body,
      location);
  free(name);
  if (!decl) {
    ast_destroy_node(body);
    return NULL;
  }
  ((FunctionDeclaration *)decl->data)->rewrite_role = role;
  return decl;
}

static int parser_parse_rewrite_clause(Parser *parser, ASTNode **from_expr,
                                       ASTNode **to_expr,
                                       ASTNode **where_expr) {
  ASTNode **slot = NULL;
  const char *clause = NULL;
  char message[128];

  if (parser->current_token.type == TOKEN_NEWLINE ||
      parser->current_token.type == TOKEN_SEMICOLON) {
    parser_advance(parser);
    return 1;
  }
  if (parser->current_token.type == TOKEN_WHERE) {
    slot = where_expr;
    clause = "where";
  } else if (parser_is_identifier_like(parser->current_token.type) &&
             parser->current_token.value &&
             strcmp(parser->current_token.value, "from") == 0) {
    slot = from_expr;
    clause = "from";
  } else if (parser_is_identifier_like(parser->current_token.type) &&
             parser->current_token.value &&
             strcmp(parser->current_token.value, "to") == 0) {
    slot = to_expr;
    clause = "to";
  } else {
    parser_set_error(parser,
                     "Expected 'from', 'to' or 'where' inside a 'rewrite' "
                     "rule");
    return 0;
  }
  if (*slot) {
    snprintf(message, sizeof(message),
             "A 'rewrite' rule has one '%s' clause", clause);
    parser_set_error(parser, message);
    return 0;
  }
  parser_advance(parser);
  *slot = parser_parse_expression(parser);
  if (!*slot) {
    if (!parser->has_error) {
      snprintf(message, sizeof(message),
               "Expected an expression after '%s'", clause);
      parser_set_error(parser, message);
    }
    return 0;
  }
  if (parser->current_token.type != TOKEN_SEMICOLON &&
      parser->current_token.type != TOKEN_NEWLINE &&
      parser->current_token.type != TOKEN_RBRACE) {
    parser_set_error(parser, "Expected ';' after the clause's expression");
    return 0;
  }
  return 1;
}

static int parser_rewrite_proof(Parser *parser, const char *rule_name,
                                char **param_names, char **param_types,
                                size_t param_count, ASTNode *from_expr,
                                ASTNode *to_expr, ASTNode *where_expr,
                                SourceLocation location, ASTNode **out,
                                size_t *count);

typedef struct {
  char *rule_name;
  char **param_names;
  char **param_types;
  size_t param_count;
  char *return_type;
  ASTNode *from_expr;
  ASTNode *to_expr;
  ASTNode *where_expr;
} ParserRewriteParts;

static void parser_rewrite_parts_free(ParserRewriteParts *parts) {
  parser_free_rewrite_parts(parts->param_names, parts->param_types,
                            parts->param_count, parts->return_type,
                            parts->rule_name, parts->from_expr, parts->to_expr,
                            parts->where_expr);
}

static int parser_parse_rewrite_head(Parser *parser,
                                     ParserRewriteParts *parts) {
  if (!parser_is_identifier_like(parser->current_token.type)) {
    parser_set_error(parser, "Expected a rule name after 'rewrite'");
    return 0;
  }
  parts->rule_name = strdup(parser->current_token.value);
  parser_advance(parser);
  if (!parts->rule_name || !parser_expect(parser, TOKEN_LPAREN) ||
      !parser_parse_parameter_list(parser, &parts->param_names,
                                   &parts->param_types, &parts->param_count) ||
      !parser_expect(parser, TOKEN_RPAREN)) {
    return 0;
  }
  if (parts->param_count == 0) {
    parser_set_error(parser,
                     "A 'rewrite' rule needs at least one parameter: the "
                     "values its 'from' side matches");
    return 0;
  }
  if (parser->current_token.type != TOKEN_ARROW) {
    parser_set_error(parser,
                     "Expected '-> type' after the rule's parameters: the "
                     "type both sides of the rule compute");
    return 0;
  }
  parser_advance(parser);
  parts->return_type = parser_parse_type_annotation(parser);
  if (!parts->return_type && !parser->has_error) {
    parser_set_error(parser, "Expected the rule's result type after '->'");
  }
  return parts->return_type != NULL;
}

static int parser_parse_rewrite_body(Parser *parser,
                                     ParserRewriteParts *parts) {
  if (!parser_expect(parser, TOKEN_LBRACE)) {
    return 0;
  }
  while (parser->current_token.type != TOKEN_RBRACE &&
         parser->current_token.type != TOKEN_EOF) {
    if (!parser_parse_rewrite_clause(parser, &parts->from_expr,
                                     &parts->to_expr, &parts->where_expr)) {
      return 0;
    }
  }
  if (!parser_expect(parser, TOKEN_RBRACE)) {
    return 0;
  }
  if (!parts->from_expr || !parts->to_expr) {
    parser_set_error(parser,
                     !parts->from_expr
                         ? "A 'rewrite' rule needs a 'from' clause: the "
                           "expression it matches"
                         : "A 'rewrite' rule needs a 'to' clause: the "
                           "expression it replaces the match with");
    return 0;
  }
  return 1;
}

static ASTNode *parser_parse_rewrite_declaration(Parser *parser) {
  SourceLocation location = parser_current_location(parser);
  parser_advance(parser);

  if (parser->comptime_depth > 0) {
    parser_set_error(parser,
                     "A 'rewrite' rule cannot be generated by 'comptime for'");
    return NULL;
  }
  ParserRewriteParts parts;
  memset(&parts, 0, sizeof(parts));
  if (!parser_parse_rewrite_head(parser, &parts) ||
      !parser_parse_rewrite_body(parser, &parts)) {
    parser_rewrite_parts_free(&parts);
    return NULL;
  }
  char *rule_name = parts.rule_name;
  char **param_names = parts.param_names;
  char **param_types = parts.param_types;
  size_t param_count = parts.param_count;
  char *return_type = parts.return_type;
  ASTNode *from_expr = parts.from_expr;
  ASTNode *to_expr = parts.to_expr;
  ASTNode *where_expr = parts.where_expr;
  ASTNode *proof_decls[64];
  size_t proof_count = 0;
  if ((parser_is_identifier_like(parser->current_token.type) &&
       parser->current_token.value &&
       (strcmp(parser->current_token.value, "by") == 0 ||
        strcmp(parser->current_token.value, "proof") == 0)) &&
      !parser_rewrite_proof(parser, rule_name, param_names, param_types,
                            param_count, from_expr, to_expr, where_expr,
                            location, proof_decls, &proof_count)) {
    parser_free_rewrite_parts(param_names, param_types, param_count,
                              return_type, rule_name, from_expr, to_expr,
                              where_expr);
    return NULL;
  }

  ASTNode *from_decl = parser_make_rewrite_side(
      IR_REWRITE_FROM_PREFIX, rule_name, param_names, param_types,
      param_count, return_type, from_expr, location, IR_REWRITE_ROLE_FROM);
  ASTNode *to_decl = from_decl ? parser_make_rewrite_side(
      IR_REWRITE_TO_PREFIX, rule_name, param_names, param_types,
      param_count, return_type, to_expr, location, IR_REWRITE_ROLE_TO)
                               : NULL;
  ASTNode *where_decl = NULL;
  if (to_decl && where_expr) {
    where_decl = parser_make_rewrite_side(
        IR_REWRITE_WHERE_PREFIX, rule_name, param_names, param_types,
        param_count, "bool", where_expr, location, IR_REWRITE_ROLE_WHERE);
  }
  int built = from_decl && to_decl && (where_decl || !where_expr);
  parser_free_rewrite_parts(param_names, param_types, param_count,
                            return_type, rule_name,
                            from_decl ? NULL : from_expr,
                            to_decl ? NULL : to_expr,
                            (where_decl || !where_expr) ? NULL : where_expr);
  if (!built) {
    ast_destroy_node(from_decl);
    ast_destroy_node(to_decl);
    ast_destroy_node(where_decl);
    for (size_t i = 0; i < proof_count; i++) {
      ast_destroy_node(proof_decls[i]);
    }
    parser_set_error(parser, "Out of memory while building a 'rewrite' rule");
    return NULL;
  }
  parser->extra_declaration_count = 0;
  int pushed = parser_push_extra_declaration(parser, to_decl);
  if (pushed && where_decl) {
    pushed = parser_push_extra_declaration(parser, where_decl);
  }
  for (size_t i = 0; pushed && i < proof_count; i++) {
    pushed = parser_push_extra_declaration(parser, proof_decls[i]);
  }
  if (!pushed) {
    parser_set_error(parser, "Out of memory while building a 'rewrite' rule");
  }
  return from_decl;
}

typedef struct {
  char *name;
  char **types;
  size_t count;
} ParserTheoremSignature;

static ParserTheoremSignature *g_theorem_signatures = NULL;
static size_t g_theorem_signature_count = 0;

static const char *parser_theorem_param_type(const char *lemma, size_t index) {
  for (size_t i = g_theorem_signature_count; i-- > 0;) {
    ParserTheoremSignature *sig = &g_theorem_signatures[i];
    if (strcmp(sig->name, lemma) == 0) {
      return index < sig->count ? sig->types[index] : NULL;
    }
  }
  return NULL;
}

static void parser_remember_theorem(const char *name, char **types,
                                    size_t count) {
  ParserTheoremSignature *grown =
      realloc(g_theorem_signatures,
              (g_theorem_signature_count + 1) * sizeof(*grown));
  if (!grown) {
    return;
  }
  g_theorem_signatures = grown;
  ParserTheoremSignature *sig = &grown[g_theorem_signature_count++];
  sig->name = strdup(name);
  sig->count = count;
  sig->types = malloc((count ? count : 1) * sizeof(char *));
  for (size_t i = 0; i < count; i++) {
    sig->types[i] = strdup(types[i]);
  }
}

typedef struct {
  char *text;
  size_t length;
  size_t capacity;
} ParserScript;

static void parser_script_append(ParserScript *script, const char *text) {
  size_t n = strlen(text);
  if (script->length + n + 1 > script->capacity) {
    size_t capacity = script->capacity ? script->capacity * 2 : 256;
    while (capacity < script->length + n + 1) {
      capacity *= 2;
    }
    char *grown = realloc(script->text, capacity);
    if (!grown) {
      return;
    }
    script->text = grown;
    script->capacity = capacity;
  }
  memcpy(script->text + script->length, text, n + 1);
  script->length += n;
}

typedef struct {
  const char *theorem;
  char **param_names;
  char **param_types;
  size_t param_count;
  ASTNode **terms;
  size_t term_count;
  ParserScript script;
} ParserTheorem;

static int parser_theorem_term(Parser *parser, ParserTheorem *thm,
                               const char *return_type, ASTNode *expr) {
  char name[256];
  snprintf(name, sizeof(name), "%s__%zu", thm->theorem, thm->term_count);
  ASTNode *decl = parser_make_rewrite_side(
      IR_THEOREM_TERM_PREFIX, name, thm->param_names, thm->param_types,
      thm->param_count, return_type, expr, expr->location,
      IR_THEOREM_ROLE_TERM);
  if (!decl) {
    ast_destroy_node(expr);
    parser_set_error(parser, "Out of memory while building a theorem");
    return 0;
  }
  ASTNode **grown =
      realloc(thm->terms, (thm->term_count + 1) * sizeof(ASTNode *));
  if (!grown) {
    ast_destroy_node(decl);
    return 0;
  }
  thm->terms = grown;
  thm->terms[thm->term_count++] = decl;
  char ref[300];
  snprintf(ref, sizeof(ref), " %s%s", IR_THEOREM_TERM_PREFIX, name);
  parser_script_append(&thm->script, ref);
  return 1;
}

static int parser_tactic_word(Parser *parser, const char *word) {
  return parser_is_identifier_like(parser->current_token.type) &&
         parser->current_token.value &&
         strcmp(parser->current_token.value, word) == 0;
}

static int parser_parse_tactic(Parser *parser, ParserTheorem *thm) {
  char line[96];
  SourceLocation at = parser_current_location(parser);
  if (!parser_is_identifier_like(parser->current_token.type) ||
      !parser->current_token.value) {
    parser_set_error(parser, "Expected a tactic: smt, auto, unfold, "
                             "induction, cases, assert, use, rewrite, split, "
                             "simp or show");
    return 0;
  }
  char *tactic = strdup(parser->current_token.value);
  snprintf(line, sizeof(line), "%zu:%zu %s", at.line, at.column, tactic);
  parser_script_append(&thm->script, line);
  parser_advance(parser);
  int ok = 1;
  if (strcmp(tactic, "smt") == 0 || strcmp(tactic, "auto") == 0 ||
      strcmp(tactic, "simp") == 0 || strcmp(tactic, "show") == 0 ||
      strcmp(tactic, "split") == 0) {
  } else if (strcmp(tactic, "unfold") == 0) {
    while (parser_is_identifier_like(parser->current_token.type) &&
           parser->current_token.value) {
      parser_script_append(&thm->script, " ");
      parser_script_append(&thm->script, parser->current_token.value);
      parser_advance(parser);
      if (parser->current_token.type != TOKEN_COMMA) {
        break;
      }
      parser_advance(parser);
    }
  } else if (strcmp(tactic, "induction") == 0) {
    if (!parser_is_identifier_like(parser->current_token.type) ||
        !parser->current_token.value) {
      parser_set_error(parser, "Expected the parameter to induct on after "
                               "'induction'");
      ok = 0;
    } else {
      parser_script_append(&thm->script, " ");
      parser_script_append(&thm->script, parser->current_token.value);
      parser_advance(parser);
    }
  } else if (strcmp(tactic, "cases") == 0 || strcmp(tactic, "assert") == 0) {
    ASTNode *expr = parser_parse_expression(parser);
    if (!expr) {
      if (!parser->has_error) {
        parser_set_error(parser, "Expected a condition after the tactic");
      }
      ok = 0;
    } else {
      ok = parser_theorem_term(parser, thm, "bool", expr);
    }
  } else if (strcmp(tactic, "use") == 0 || strcmp(tactic, "rewrite") == 0) {
    if (!parser_is_identifier_like(parser->current_token.type) ||
        !parser->current_token.value) {
      parser_set_error(parser, "Expected a theorem name after the tactic");
      ok = 0;
    } else {
      char *lemma = strdup(parser->current_token.value);
      parser_script_append(&thm->script, " ");
      parser_script_append(&thm->script, lemma);
      parser_advance(parser);
      if (!parser_expect(parser, TOKEN_LPAREN)) {
        ok = 0;
      }
      size_t index = 0;
      while (ok && parser->current_token.type != TOKEN_RPAREN) {
        ASTNode *expr = parser_parse_expression(parser);
        if (!expr) {
          if (!parser->has_error) {
            parser_set_error(parser, "Expected an argument for the theorem");
          }
          ok = 0;
          break;
        }
        const char *type = parser_theorem_param_type(lemma, index++);
        ok = parser_theorem_term(parser, thm, type ? type : "int64", expr);
        if (parser->current_token.type == TOKEN_COMMA) {
          parser_advance(parser);
        } else if (parser->current_token.type != TOKEN_RPAREN) {
          parser_set_error(parser, "Expected ',' or ')' in the theorem's "
                                   "arguments");
          ok = 0;
        }
      }
      if (ok && !parser_expect(parser, TOKEN_RPAREN)) {
        ok = 0;
      }
      free(lemma);
    }
  } else {
    char message[200];
    snprintf(message, sizeof(message),
             "Unknown tactic '%s': expected smt, auto, unfold, induction, "
             "cases, assert, use, rewrite, split, simp or show",
             tactic);
    parser_set_error(parser, message);
    ok = 0;
  }
  free(tactic);
  parser_script_append(&thm->script, "\n");
  return ok;
}

static int parser_parse_proof_script(Parser *parser, ParserTheorem *thm,
                                     SourceLocation location) {
  int ok = 1;
  if (parser_tactic_word(parser, "by")) {
    parser_advance(parser);
    ok = parser_parse_tactic(parser, thm);
    if (ok && parser->current_token.type == TOKEN_SEMICOLON) {
      parser_advance(parser);
    }
  } else if (parser_tactic_word(parser, "proof")) {
    parser_advance(parser);
    ok = parser_expect(parser, TOKEN_LBRACE);
    while (ok && parser->current_token.type != TOKEN_RBRACE &&
           parser->current_token.type != TOKEN_EOF) {
      if (parser->current_token.type == TOKEN_SEMICOLON ||
          parser->current_token.type == TOKEN_NEWLINE) {
        parser_advance(parser);
        continue;
      }
      ok = parser_parse_tactic(parser, thm);
    }
    if (ok) {
      ok = parser_expect(parser, TOKEN_RBRACE);
    }
  } else {
    char line[64];
    snprintf(line, sizeof(line), "%zu:%zu auto\n", location.line,
             location.column);
    parser_script_append(&thm->script, line);
  }
  return ok;
}

static int parser_rewrite_proof(Parser *parser, const char *rule_name,
                                char **param_names, char **param_types,
                                size_t param_count, ASTNode *from_expr,
                                ASTNode *to_expr, ASTNode *where_expr,
                                SourceLocation location, ASTNode **out,
                                size_t *count) {
  char name[256];
  snprintf(name, sizeof(name), "rewrite_%s", rule_name);
  ParserTheorem thm;
  memset(&thm, 0, sizeof(thm));
  thm.theorem = name;
  thm.param_names = param_names;
  thm.param_types = param_types;
  thm.param_count = param_count;
  *count = 0;
  int ok = parser_parse_proof_script(parser, &thm, location);
  ASTNode *claim_decl = NULL, *where_decl = NULL;
  if (ok) {
    ASTNode *claim = ast_create_binary_expression(
        ast_clone_node(from_expr), "==", ast_clone_node(to_expr), location);
    claim_decl = claim ? parser_make_rewrite_side(
                             IR_THEOREM_CLAIM_PREFIX, name, param_names,
                             param_types, param_count, "bool", claim,
                             location, IR_THEOREM_ROLE_CLAIM)
                       : NULL;
    if (where_expr && claim_decl) {
      where_decl = parser_make_rewrite_side(
          IR_THEOREM_WHERE_PREFIX, name, param_names, param_types,
          param_count, "bool", ast_clone_node(where_expr), location,
          IR_THEOREM_ROLE_WHERE);
    }
    ok = claim_decl && (where_decl || !where_expr) &&
         thm.term_count + 4 <= 60;
  }
  if (ok) {
    ((FunctionDeclaration *)claim_decl->data)->theorem_script =
        thm.script.text;
    thm.script.text = NULL;
    out[(*count)++] = claim_decl;
    if (where_decl) {
      out[(*count)++] = where_decl;
    }
    for (size_t i = 0; i < thm.term_count; i++) {
      out[(*count)++] = thm.terms[i];
      thm.terms[i] = NULL;
    }
    parser_remember_theorem(name, param_types, param_count);
  } else {
    ast_destroy_node(claim_decl);
    ast_destroy_node(where_decl);
    if (!parser->has_error) {
      parser_set_error(parser, "The rule's proof could not be built");
    }
  }
  for (size_t i = 0; i < thm.term_count; i++) {
    ast_destroy_node(thm.terms[i]);
  }
  free(thm.terms);
  free(thm.script.text);
  return ok;
}

static ASTNode *parser_parse_theorem_declaration(Parser *parser) {
  SourceLocation location = parser_current_location(parser);
  parser_advance(parser);
  if (parser->comptime_depth > 0) {
    parser_set_error(parser, "A 'theorem' cannot be generated by "
                             "'comptime for'");
    return NULL;
  }
  if (!parser_is_identifier_like(parser->current_token.type)) {
    parser_set_error(parser, "Expected a name after 'theorem'");
    return NULL;
  }
  ParserTheorem thm;
  memset(&thm, 0, sizeof(thm));
  char *name = strdup(parser->current_token.value);
  thm.theorem = name;
  parser_advance(parser);
  ASTNode *claim = NULL;
  ASTNode *where = NULL;
  ASTNode *claim_decl = NULL;
  ASTNode *where_decl = NULL;
  int ok = parser_expect(parser, TOKEN_LPAREN) &&
           parser_parse_parameter_list(parser, &thm.param_names,
                                       &thm.param_types, &thm.param_count) &&
           parser_expect(parser, TOKEN_RPAREN);
  if (ok && parser->current_token.type == TOKEN_WHERE) {
    parser_advance(parser);
    where = parser_parse_expression(parser);
    if (!where) {
      if (!parser->has_error) {
        parser_set_error(parser, "Expected a condition after 'where'");
      }
      ok = 0;
    }
  }
  if (ok && !parser_expect(parser, TOKEN_LBRACE)) {
    ok = 0;
  }
  if (ok) {
    while (parser->current_token.type == TOKEN_NEWLINE) {
      parser_advance(parser);
    }
    claim = parser_parse_expression(parser);
    if (!claim) {
      if (!parser->has_error) {
        parser_set_error(parser, "Expected the theorem's claim, a bool "
                                 "expression, inside its braces");
      }
      ok = 0;
    }
  }
  while (ok && (parser->current_token.type == TOKEN_SEMICOLON ||
                parser->current_token.type == TOKEN_NEWLINE)) {
    parser_advance(parser);
  }
  if (ok && !parser_expect(parser, TOKEN_RBRACE)) {
    ok = 0;
  }
  if (ok) {
    parser_remember_theorem(name, thm.param_types, thm.param_count);
  }
  if (ok) {
    ok = parser_parse_proof_script(parser, &thm, location);
  }
  if (ok) {
    claim_decl = parser_make_rewrite_side(
        IR_THEOREM_CLAIM_PREFIX, name, thm.param_names, thm.param_types,
        thm.param_count, "bool", claim, location, IR_THEOREM_ROLE_CLAIM);
    claim = NULL;
    if (where) {
      where_decl = parser_make_rewrite_side(
          IR_THEOREM_WHERE_PREFIX, name, thm.param_names, thm.param_types,
          thm.param_count, "bool", where, location, IR_THEOREM_ROLE_WHERE);
      where = NULL;
    }
    if (!claim_decl || (thm.script.length == 0)) {
      if (!parser->has_error) {
        parser_set_error(parser,
                         claim_decl ? "A 'proof' block needs at least one step"
                                    : "Out of memory while building a theorem");
      }
      ok = 0;
    }
  }
  if (ok) {
    ((FunctionDeclaration *)claim_decl->data)->theorem_script =
        thm.script.text;
    thm.script.text = NULL;
    parser->extra_declaration_count = 0;
    if (where_decl && parser_push_extra_declaration(parser, where_decl)) {
      where_decl = NULL;
    }
    for (size_t i = 0; i < thm.term_count; i++) {
      if (parser_push_extra_declaration(parser, thm.terms[i])) {
        thm.terms[i] = NULL;
      }
    }
  }
  ast_destroy_node(claim);
  ast_destroy_node(where);
  ast_destroy_node(where_decl);
  for (size_t i = 0; i < thm.term_count; i++) {
    ast_destroy_node(thm.terms[i]);
  }
  free(thm.terms);
  free(thm.script.text);
  for (size_t i = 0; i < thm.param_count; i++) {
    free(thm.param_names[i]);
    free(thm.param_types[i]);
  }
  free(thm.param_names);
  free(thm.param_types);
  free(name);
  if (!ok) {
    ast_destroy_node(claim_decl);
    return NULL;
  }
  return claim_decl;
}

ASTNode *parser_parse_declaration(Parser *parser) {
  if (!parser)
    return NULL;

  parser_promote_kernel_keyword(parser);
  if (parser_at_contextual_keyword(parser, "comptime", TOKEN_FOR)) {
    return parser_parse_comptime_for(parser, 1);
  }
  if (parser_at_contextual_keyword(parser, "rewrite", TOKEN_IDENTIFIER)) {
    return parser_parse_rewrite_declaration(parser);
  }
  if (parser_at_contextual_keyword(parser, "theorem", TOKEN_IDENTIFIER)) {
    return parser_parse_theorem_declaration(parser);
  }
  if (parser_at_contextual_keyword(parser, "type", TOKEN_IDENTIFIER)) {
    return parser_parse_type_declaration(parser);
  }
  if (parser_at_contextual_keyword(parser, "effect", TOKEN_IDENTIFIER)) {
    return parser_parse_effect_declaration(parser);
  }

  if (parser->current_token.type == TOKEN_AT) {
    return parser_parse_decorated_declaration(parser);
  }

  switch (parser->current_token.type) {
  case TOKEN_IMPORT:
    return parser_parse_import_declaration(parser);
  case TOKEN_EXTERN:
    return parser_parse_extern_declaration(parser);
  case TOKEN_EXPORT:
    return parser_parse_exported_declaration(parser);
  case TOKEN_VAR:
  case TOKEN_CONST:
  case TOKEN_WORKGROUP:
  case TOKEN_PRIVATE:
    return parser_parse_var_declaration(parser);
  case TOKEN_BARRIER:
    return parser_parse_barrier_statement(parser);
  case TOKEN_DEFER:
    return parser_parse_defer_statement(parser);
  case TOKEN_ERRDEFER:
    return parser_parse_errdefer_statement(parser);
  case TOKEN_FUNCTION:
  case TOKEN_FN:
  case TOKEN_KERNEL:
    return parser_parse_function_declaration(parser);
  case TOKEN_STRUCT:
    return parser_parse_struct_declaration(parser);
  case TOKEN_ENUM:
    return parser_parse_enum_declaration(parser);
  case TOKEN_TRAIT:
    return parser_parse_trait_declaration(parser);
  case TOKEN_IMPL:
    return parser_parse_impl_declaration(parser);
  default:
    return parser_parse_statement(parser);
  }
}

static int parser_is_assignment_target(ASTNode *target) {
  if (!target) {
    return 0;
  }

  if (target->type == AST_IDENTIFIER || target->type == AST_MEMBER_ACCESS ||
      target->type == AST_INDEX_EXPRESSION) {
    return 1;
  }

  if (target->type == AST_UNARY_EXPRESSION) {
    UnaryExpression *unary = (UnaryExpression *)target->data;
    return unary && unary->operator && strcmp(unary->operator, "*") == 0;
  }

  return 0;
}

static void parser_report_bad_target(Parser *parser, ASTNode *target) {
  const char *message = "This expression has no storage, so it cannot be "
                        "assigned to";
  const char *help = "the left of '=' names a variable, a field, an element "
                     "or '*pointer'";
  const char *label = "cannot assign to the left side";
  switch (target ? target->type : AST_PROGRAM) {
  case AST_FUNCTION_CALL:
  case AST_FUNC_PTR_CALL:
    message = "A call's result has no storage, so it cannot be assigned to";
    help = "assign to a variable, a field or an element; to write through "
           "the result, have the function return a pointer and write "
           "'*f() = value'";
    break;
  case AST_NUMBER_LITERAL:
  case AST_STRING_LITERAL:
    message = "A literal cannot be assigned to";
    help = "the variable goes on the left of '=' and the value on the "
           "right: 'a = 5'";
    break;
  case AST_BINARY_EXPRESSION:
    message = "An operator's result has no storage, so it cannot be "
              "assigned to";
    help = "to compare two values, write '=='";
    break;
  case AST_CAST_EXPRESSION:
    message = "A cast's result has no storage, so it cannot be assigned to";
    help = "cast the value on the right instead: 'a = (int32)b'";
    break;
  default:
    break;
  }
  parser_set_error_with_suggestion(parser, message, help);
  if (parser->error_reporter)
    error_reporter_set_last_label(parser->error_reporter, label);
}

static const char *parser_compound_assign_op(TokenType type) {
  switch (type) {
  case TOKEN_PLUS_EQUALS:    return "+";
  case TOKEN_MINUS_EQUALS:   return "-";
  case TOKEN_STAR_EQUALS:    return "*";
  case TOKEN_SLASH_EQUALS:   return "/";
  case TOKEN_PERCENT_EQUALS: return "%";
  case TOKEN_AMP_EQUALS:     return "&";
  case TOKEN_PIPE_EQUALS:    return "|";
  case TOKEN_CARET_EQUALS:   return "^";
  case TOKEN_LSHIFT_EQUALS:  return "<<";
  case TOKEN_RSHIFT_EQUALS:  return ">>";
  default:                   return NULL;
  }
}

static const char *parser_increment_op(TokenType type) {
  switch (type) {
  case TOKEN_PLUS_PLUS:   return "+";
  case TOKEN_MINUS_MINUS: return "-";
  default:                return NULL;
  }
}

int parser_is_assignment_token(TokenType type) {
  return type == TOKEN_EQUALS || parser_compound_assign_op(type) != NULL ||
         parser_increment_op(type) != NULL;
}

static ASTNode *parser_make_place_assignment(ASTNode *target, ASTNode *value,
                                             int compound) {
  ASTNode *assign =
      ast_create_field_assignment(target, value, target->location);
  if (assign && assign->data) {
    ((Assignment *)assign->data)->compound = compound;
  }
  return assign;
}

static ASTNode *parser_parse_assignment_from_target(Parser *parser,
                                                    ASTNode *target) {
  if (!parser || !target) {
    return NULL;
  }

  if (!parser_is_assignment_target(target)) {
    parser_report_bad_target(parser, target);
    ast_destroy_node(target);
    return NULL;
  }

  TokenType assign_token = parser->current_token.type;
  const char *compound_op = parser_compound_assign_op(assign_token);
  const char *increment_op = parser_increment_op(assign_token);
  ASTNode *value = NULL;

  if (increment_op) {
    compound_op = increment_op;
  }

  parser_advance(parser);

  if (increment_op) {
    value = ast_create_number_literal(1, target->location, 10);
  } else {
    value = parser_parse_expression(parser);
  }
  if (!value) {
    ast_destroy_node(target);
    return NULL;
  }

  if (compound_op) {
    ASTNode *target_clone = ast_clone_node(target);
    if (!target_clone) {
      ast_destroy_node(target);
      ast_destroy_node(value);
      parser_set_error(parser, "Out of memory cloning compound assignment target");
      return NULL;
    }
    ASTNode *combined = ast_create_binary_expression(target_clone, compound_op,
                                                     value, target->location);
    if (!combined) {
      ast_destroy_node(target);
      ast_destroy_node(target_clone);
      ast_destroy_node(value);
      return NULL;
    }
    value = combined;
  }

  if (target->type == AST_IDENTIFIER) {
    Identifier *id = (Identifier *)target->data;
    if (!id || !id->name) {
      ast_destroy_node(target);
      ast_destroy_node(value);
      parser_set_error(parser, "Invalid assignment target");
      return NULL;
    }

    ASTNode *assign = ast_create_assignment(id->name, value, target->location);
    ast_destroy_node(target);
    return assign;
  }

  return parser_make_place_assignment(target, value, compound_op != NULL);
}

static ASTNode *parser_parse_prefix_increment(Parser *parser) {
  if (!parser) {
    return NULL;
  }

  const char *op = parser_increment_op(parser->current_token.type);
  if (!op) {
    return NULL;
  }

  parser_advance(parser);

  ASTNode *target = parser_parse_expression(parser);
  if (!target) {
    return NULL;
  }
  if (!parser_is_assignment_target(target)) {
    parser_report_bad_target(parser, target);
    ast_destroy_node(target);
    return NULL;
  }

  ASTNode *target_clone = ast_clone_node(target);
  if (!target_clone) {
    parser_set_error(parser, "Out of memory cloning increment target");
    ast_destroy_node(target);
    return NULL;
  }

  ASTNode *step = ast_create_number_literal(1, target->location, 10);
  if (!step) {
    ast_destroy_node(target);
    ast_destroy_node(target_clone);
    return NULL;
  }

  ASTNode *value =
      ast_create_binary_expression(target_clone, op, step, target->location);
  if (!value) {
    ast_destroy_node(target);
    ast_destroy_node(target_clone);
    ast_destroy_node(step);
    return NULL;
  }

  if (target->type == AST_IDENTIFIER) {
    Identifier *id = (Identifier *)target->data;
    if (!id || !id->name) {
      ast_destroy_node(target);
      ast_destroy_node(value);
      parser_set_error(parser, "Invalid assignment target");
      return NULL;
    }

    ASTNode *assign = ast_create_assignment(id->name, value, target->location);
    ast_destroy_node(target);
    return assign;
  }

  return parser_make_place_assignment(target, value, 1);
}

static ASTNode *parser_parse_dispatch_statement(Parser *parser);

static ASTNode *parser_parse_parenthesized_assignment(Parser *parser) {
  if (!parser || parser->current_token.type != TOKEN_LPAREN) {
    return NULL;
  }

  SourceLocation location = parser_current_location(parser);
  parser_advance(parser);
  size_t capacity = 4;
  size_t target_count = 0;
  ASTNode **targets = calloc(capacity, sizeof(ASTNode *));
  if (!targets) {
    return NULL;
  }

  ASTNode *first = parser_parse_expression(parser);
  if (!first) {
    free(targets);
    return NULL;
  }
  targets[target_count++] = first;
  if (parser->current_token.type != TOKEN_COMMA) {
    if (!parser_expect(parser, TOKEN_RPAREN)) {
      ast_destroy_node(first);
      free(targets);
      return NULL;
    }
    if (parser_is_assignment_token(parser->current_token.type)) {
      ASTNode *assignment = parser_parse_assignment_from_target(parser, first);
      free(targets);
      return assignment;
    }
    free(targets);
    return first;
  }

  while (parser->current_token.type == TOKEN_COMMA) {
    parser_advance(parser);
    ASTNode *target = parser_parse_expression(parser);
    if (!target) {
      for (size_t i = 0; i < target_count; i++) {
        ast_destroy_node(targets[i]);
      }
      free(targets);
      return NULL;
    }
    if (target_count == capacity) {
      capacity *= 2;
      ASTNode **grown = realloc(targets, capacity * sizeof(ASTNode *));
      if (!grown) {
        ast_destroy_node(target);
        for (size_t i = 0; i < target_count; i++) {
          ast_destroy_node(targets[i]);
        }
        free(targets);
        return NULL;
      }
      targets = grown;
    }
    targets[target_count++] = target;
  }

  if (!parser_expect(parser, TOKEN_RPAREN)) {
    for (size_t i = 0; i < target_count; i++) {
      ast_destroy_node(targets[i]);
    }
    free(targets);
    return NULL;
  }
  if (!parser_is_assignment_token(parser->current_token.type)) {
    parser_set_error(parser, "A multiple return list must assign to targets");
    for (size_t i = 0; i < target_count; i++) {
      ast_destroy_node(targets[i]);
    }
    free(targets);
    return NULL;
  }
  if (parser->current_token.type != TOKEN_EQUALS) {
    parser_set_error(parser, "Multiple return assignment only supports '='");
    for (size_t i = 0; i < target_count; i++) {
      ast_destroy_node(targets[i]);
    }
    free(targets);
    return NULL;
  }
  parser_advance(parser);
  ASTNode *value = parser_parse_expression(parser);
  if (!value) {
    for (size_t i = 0; i < target_count; i++) {
      ast_destroy_node(targets[i]);
    }
    free(targets);
    return NULL;
  }
  ASTNode *assignment = ast_create_multi_assignment(targets, target_count,
                                                     value, location);
  if (!assignment) {
    for (size_t i = 0; i < target_count; i++) {
      ast_destroy_node(targets[i]);
    }
    free(targets);
    ast_destroy_node(value);
  }
  return assignment;
}

typedef struct {
  size_t lexer_position;
  size_t lexer_line;
  size_t lexer_column;
  size_t lexer_continuation_depth;
  Token current_token;
  Token peek_token;
  int has_error;
  int had_error;
  size_t error_count;
  char *error_message;
  ErrorReporter *error_reporter;
} ParserSavedState;

static ParserSavedState parser_save_state(Parser *parser);
static void parser_restore_state(Parser *parser,
                                 const ParserSavedState *state);
static void parser_discard_saved_state(ParserSavedState *state);

static void parser_reach_open_brace(Parser *parser) {
  TokenType previous = parser->previous_token_type;
  int saw_lexical_error = parser->saw_lexical_error;
  size_t lexical_error_line = parser->last_lexical_error_line;
  ParserSavedState saved;
  if (parser->current_token.type != TOKEN_NEWLINE) {
    return;
  }
  saved = parser_save_state(parser);
  parser->error_reporter = NULL;
  while (parser->current_token.type == TOKEN_NEWLINE) {
    parser_advance(parser);
  }
  parser->error_reporter = saved.error_reporter;
  if (parser->current_token.type != TOKEN_LBRACE) {
    parser_restore_state(parser, &saved);
    parser->previous_token_type = previous;
    parser->saw_lexical_error = saw_lexical_error;
    parser->last_lexical_error_line = lexical_error_line;
  }
  parser_discard_saved_state(&saved);
}

static int parser_at_composed_name(Parser *parser) {
  return parser->comptime_depth > 0 &&
         parser_is_identifier_like(parser->current_token.type) &&
         parser->current_token.value &&
         strcmp(parser->current_token.value, "ident") == 0 &&
         parser->peek_token.type == TOKEN_LPAREN;
}

static size_t parser_composed_text_length(const char *start) {
  const char *p = strchr(start, '(');
  int depth = 0;
  if (!p) {
    return 0;
  }
  for (; *p; p++) {
    if (*p == '"') {
      for (p++; *p && *p != '"'; p++) {
        if (*p == '\\' && p[1]) {
          p++;
        }
      }
      if (!*p) {
        return 0;
      }
      continue;
    }
    if (*p == '(') {
      depth++;
    } else if (*p == ')' && --depth == 0) {
      return (size_t)(p - start) + 1;
    }
  }
  return 0;
}

static ASTNode *parser_parse_composed_name(Parser *parser) {
  SourceLocation location = parser_current_location(parser);
  parser_advance(parser);
  if (!parser_expect(parser, TOKEN_LPAREN)) {
    return NULL;
  }

  ASTNode **parts = NULL;
  size_t count = 0;
  while (parser->current_token.type != TOKEN_RPAREN &&
         parser->current_token.type != TOKEN_EOF && !parser->has_error) {
    if (count > 0 && !parser_expect(parser, TOKEN_COMMA)) {
      break;
    }
    ASTNode *part = parser_parse_expression(parser);
    if (!part) {
      if (!parser->has_error) {
        parser_set_error(parser,
                         "Expected a compile-time string in 'ident(...)'");
      }
      break;
    }
    ASTNode **grown = realloc(parts, (count + 1) * sizeof(ASTNode *));
    if (!grown) {
      ast_destroy_node(part);
      break;
    }
    parts = grown;
    parts[count++] = part;
  }

  if (parser->has_error || !parser_expect(parser, TOKEN_RPAREN)) {
    for (size_t i = 0; i < count; i++) {
      ast_destroy_node(parts[i]);
    }
    free(parts);
    return NULL;
  }
  if (count == 0) {
    parser_set_error(parser,
                     "'ident()' composes a name from compile-time strings and "
                     "needs at least one");
    free(parts);
    return NULL;
  }

  ASTNode *node = ast_create_call_expression("ident", parts, count, location);
  free(parts);
  if (!node) {
    return NULL;
  }
  return node;
}

static void parser_hold_composed_name(Parser *parser, ASTNode *composed) {
  size_t capacity = sizeof(parser->pending_composed_names) /
                    sizeof(parser->pending_composed_names[0]);
  if (composed && parser->pending_composed_count < capacity) {
    parser->pending_composed_names[parser->pending_composed_count++] = composed;
  }
}

static void parser_release_composed_name(Parser *parser, ASTNode *composed) {
  for (size_t i = parser->pending_composed_count; composed && i-- > 0;) {
    if (parser->pending_composed_names[i] == composed) {
      memmove(&parser->pending_composed_names[i],
              &parser->pending_composed_names[i + 1],
              (parser->pending_composed_count - i - 1) * sizeof(ASTNode *));
      parser->pending_composed_count--;
      return;
    }
  }
}

static int parser_parse_declaration_name(Parser *parser, const char *expected,
                                         char **out_name,
                                         ASTNode **out_composed) {
  *out_name = NULL;
  *out_composed = NULL;

  if (parser->comptime_depth == 0 &&
      parser_is_identifier_like(parser->current_token.type) &&
      parser->current_token.value &&
      strcmp(parser->current_token.value, "ident") == 0 &&
      parser->peek_token.type == TOKEN_LPAREN) {
    ParserSavedState saved = parser_save_state(parser);
    parser_advance(parser);
    parser_advance(parser);
    int composes = parser->current_token.type == TOKEN_STRING;
    parser_restore_state(parser, &saved);
    parser_discard_saved_state(&saved);
    if (composes) {
      parser_set_error(parser,
                       "'ident(...)' composes a name for generated code; it "
                       "needs a 'comptime for' around it to generate any");
      return 0;
    }
  }

  if (parser_at_composed_name(parser)) {
    *out_composed = parser_parse_composed_name(parser);
    if (!*out_composed) {
      return 0;
    }
    parser_hold_composed_name(parser, *out_composed);
    *out_name = strdup("<ident>");
    return *out_name != NULL;
  }

  if (!parser_is_identifier_like(parser->current_token.type)) {
    const char *word = parser->current_token.value;
    if (word && ((word[0] >= 'a' && word[0] <= 'z') || word[0] == '_') &&
        parser->current_token.type != TOKEN_STRING) {
      char message[PARSER_ERROR_BUF_SIZE];
      char help[PARSER_ERROR_BUF_SIZE];
      snprintf(message, sizeof(message),
               "'%s' is a keyword, so it cannot name a declaration", word);
      snprintf(help, sizeof(help), "pick another name, such as '%s_'", word);
      parser_set_error_with_suggestion(parser, message, help);
      if (parser->error_reporter)
        error_reporter_set_last_label(parser->error_reporter, "keyword");
      return 0;
    }
    parser_set_error(parser, expected);
    return 0;
  }
  *out_name = strdup(parser->current_token.value);
  parser_advance(parser);
  return *out_name != NULL;
}

static ASTNode *parser_parse_declaration_block(Parser *parser) {
  SourceLocation location = parser_current_location(parser);
  if (!parser_expect(parser, TOKEN_LBRACE)) {
    return NULL;
  }

  ASTNode *block = ast_create_program();
  if (!block) {
    return NULL;
  }
  block->location = location;
  Program *data = (Program *)block->data;

  while (parser->current_token.type != TOKEN_RBRACE &&
         parser->current_token.type != TOKEN_EOF && !parser->has_error) {
    if (parser->current_token.type == TOKEN_NEWLINE ||
        parser->current_token.type == TOKEN_SEMICOLON) {
      parser_advance(parser);
      continue;
    }
    ASTNode *declaration = parser_parse_declaration(parser);
    if (!declaration) {
      if (!parser->has_error) {
        parser_set_error(parser,
                         "Expected a declaration in this 'comptime for' body");
      }
      break;
    }
    ASTNode **grown =
        realloc(data->declarations,
                (data->declaration_count + 1) * sizeof(ASTNode *));
    if (!grown) {
      ast_destroy_node(declaration);
      break;
    }
    data->declarations = grown;
    data->declarations[data->declaration_count++] = declaration;
    ast_add_child(block, declaration);
  }

  if (parser->has_error || !parser_expect(parser, TOKEN_RBRACE)) {
    ast_destroy_node(block);
    return NULL;
  }
  return block;
}

static ASTNode *parser_parse_comptime_for(Parser *parser, int declarations) {
  SourceLocation location = parser_current_location(parser);
  parser_advance(parser);
  if (!parser_expect(parser, TOKEN_FOR)) {
    return NULL;
  }

  if (!parser_is_identifier_like(parser->current_token.type)) {
    parser_set_error(parser,
                     "Expected a binding name after 'comptime for'");
    return NULL;
  }
  char *binding_name = strdup(parser->current_token.value);
  if (!binding_name) {
    return NULL;
  }
  parser_advance(parser);

  if (parser->current_token.type == TOKEN_COLON) {
    parser_set_error(parser,
                     "A 'comptime for' binding is always a 'Field'; drop the "
                     "type annotation");
    free(binding_name);
    return NULL;
  }

  if (!parser_is_identifier_like(parser->current_token.type) ||
      strcmp(parser->current_token.value, "in") != 0) {
    parser_set_error(parser,
                     "Expected 'in' after the 'comptime for' binding");
    free(binding_name);
    return NULL;
  }
  parser_advance(parser);

  ASTNode *sequence = parser_parse_expression(parser);
  if (!sequence) {
    if (!parser->has_error) {
      parser_set_error(parser,
                       "Expected a compile-time sequence after 'in', for "
                       "example 'typeof(T).fields'");
    }
    free(binding_name);
    return NULL;
  }

  ASTNode *range_end = NULL;
  int range_inclusive = 0;
  if (parser->current_token.type == TOKEN_DOT_DOT) {
    parser_advance(parser);
    if (parser->current_token.type == TOKEN_EQUALS) {
      range_inclusive = 1;
      parser_advance(parser);
    }
    range_end = parser_parse_expression(parser);
    if (!range_end) {
      if (!parser->has_error) {
        parser_set_error(parser, "Expected the range's end after '..'");
      }
      free(binding_name);
      ast_destroy_node(sequence);
      return NULL;
    }
  }

  parser_reach_open_brace(parser);
  if (parser->current_token.type != TOKEN_LBRACE) {
    parser_set_error(parser, "Expected '{' to open the 'comptime for' body");
    free(binding_name);
    ast_destroy_node(sequence);
    ast_destroy_node(range_end);
    return NULL;
  }

  parser->comptime_depth++;
  ASTNode *body = declarations ? parser_parse_declaration_block(parser)
                               : parser_parse_block(parser);
  parser->comptime_depth--;
  if (!body) {
    free(binding_name);
    ast_destroy_node(sequence);
    ast_destroy_node(range_end);
    return NULL;
  }

  ASTNode *node =
      ast_create_comptime_for(binding_name, sequence, body, location);
  free(binding_name);
  if (!node) {
    ast_destroy_node(sequence);
    ast_destroy_node(range_end);
    ast_destroy_node(body);
    return NULL;
  }
  if (range_end) {
    ComptimeForStatement *directive = (ComptimeForStatement *)node->data;
    directive->range_end = range_end;
    directive->range_inclusive = range_inclusive;
    ast_add_child(node, range_end);
  }
  return node;
}

static const char *const kKeywordSpellings[] = {
    "return", "fn",    "var",      "const", "struct", "enum",
    "while",  "for",   "if",       "else",  "switch", "match",
    "import", "break", "continue", "defer", "trait",  "impl"};

static const struct {
  const char *word;
  const char *message;
  const char *fix;
} kForeignDeclarators[] = {
    {"let", "'let' declares nothing in Mettle",
     "locals start with 'var': `var %s = ...;` takes its type from the "
     "value, and `var %s: int32 = ...;` names it"},
    {"mut", "'mut' declares nothing in Mettle",
     "every 'var' can be reassigned: `var %s = ...;`"},
    {"auto", "'auto' declares nothing in Mettle",
     "write `var %s = ...;`; the type comes from the value"},
    {"def", "'def' declares nothing in Mettle",
     "functions start with 'fn': `fn %s(a: int32) -> int32 { ... }`"},
    {"func", "'func' declares nothing in Mettle",
     "functions start with 'fn': `fn %s(a: int32) -> int32 { ... }`"},
    {"int","'int' is not a Mettle type",
     "the integer types carry their width: `var %s: int32 = ...;`"},
    {"uint", "'uint' is not a Mettle type",
     "the unsigned types carry their width: `var %s: uint32 = ...;`"},
    {"unsigned", "'unsigned' is not a Mettle type",
     "the unsigned types carry their width: `var %s: uint32 = ...;`"},
    {"signed", "'signed' is not a Mettle type",
     "the signed types carry their width: `var %s: int32 = ...;`"},
    {"long", "'long' is not a Mettle type", "write `var %s: int64 = ...;`"},
    {"short", "'short' is not a Mettle type", "write `var %s: int16 = ...;`"},
    {"char", "Mettle declares a variable with 'var'",
     "write `var %s: char = ...;`, or `uint8` for a byte"},
    {"double", "'double' is not a Mettle type",
     "write `var %s: float64 = ...;`"},
    {"float", "'float' is not a Mettle type",
     "the float types carry their width: `var %s: float32 = ...;` or "
     "float64"},
    {"void", "'void' is not a Mettle type",
     "a function that returns nothing leaves the '-> type' off: `fn %s() { "
     "... }`"},
    {"use", "'use' imports nothing in Mettle",
     "import a module by its path: `import \"std/io\";`"},
    {"using", "'using' imports nothing in Mettle",
     "import a module by its path: `import \"std/io\";`"},
    {"include", "'include' imports nothing in Mettle",
     "import a module by its path: `import \"std/io\";`"},
    {"require", "'require' imports nothing in Mettle",
     "import a module by its path: `import \"std/io\";`"},
    {"from", "'from' imports nothing in Mettle",
     "import a module by its path: `import \"std/io\";`"},
    {"package", "Mettle has no packages declared in source",
     "a file is a module; other files bring it in with `import \"path\";`"},
    {"namespace", "Mettle has no namespaces",
     "a file is a module; other files bring it in with `import \"path\";`"},
    {"class", "Mettle has no classes",
     "declare the data with `struct %s { x: int32; }` and each method as a "
     "function named for the type: `fn %s_area(self: %s) -> int32 { ... }`"},
    {"interface", "Mettle has no interfaces",
     "a struct holds the data and functions named `Type_method` act on it; "
     "to bound a generic, declare `trait %s;`, mark types with `impl %s for "
     "Point;`, and require it with `<T: %s>`"},
    {"pub", "'pub' means nothing in Mettle",
     "every top-level name is visible in its file; `export` makes a name "
     "visible to importers"},
    {"public", "'public' means nothing in Mettle",
     "every top-level name is visible in its file; `export` makes a name "
     "visible to importers"},
    {"private", "'private' means nothing in Mettle",
     "a name without `export` stays in its file"},
    {"static", "'static' means nothing in Mettle",
     "a top-level `var` already lives for the whole program"},
    {"typedef", "'typedef' declares nothing in Mettle",
     "write `type Name = int32;`"},
};

static const char *parser_mettle_type_for(const char *word) {
  static const char *const pairs[][2] = {
      {"int", "int32"},     {"long", "int64"},   {"short", "int16"},
      {"unsigned", "uint32"}, {"uint", "uint32"}, {"double", "float64"},
      {"float", "float32"}, {"i8", "int8"},     {"i16", "int16"},
      {"i32", "int32"},     {"i64", "int64"},    {"u8", "uint8"},
      {"u16", "uint16"},    {"u32", "uint32"},   {"u64", "uint64"},
      {"f32", "float32"},   {"f64", "float64"},  {"usize", "uint64"},
      {"isize", "int64"},   {"size_t", "uint64"}, {"String", "string"},
      {"str", "string"},    {"boolean", "bool"}, {NULL, NULL}};
  for (size_t i = 0; word && pairs[i][0]; i++) {
    if (strcmp(pairs[i][0], word) == 0)
      return pairs[i][1];
  }
  return word ? word : "int32";
}

static int parser_count_format_names(const char *format) {
  int count = 0;
  for (const char *at = format; (at = strstr(at, "%s")) != NULL; at += 2)
    count++;
  return count;
}

static int parser_foreign_peek_ok(const Parser *parser) {
  TokenType peek = parser->peek_token.type;
  return peek == TOKEN_IDENTIFIER || parser_is_type_keyword(peek) ||
         peek == TOKEN_FN || peek == TOKEN_STRUCT || peek == TOKEN_VAR ||
         peek == TOKEN_CONST || peek == TOKEN_ENUM ||
         peek == TOKEN_STRING;
}

static int parser_reject_function_in_open_block(Parser *parser) {
  if (parser->current_token.type != TOKEN_FN ||
      parser->peek_token.type != TOKEN_IDENTIFIER || parser->brace_depth <= 0)
    return 0;
  char message[PARSER_ERROR_BUF_SIZE];
  snprintf(message, sizeof(message),
           "'fn %s' starts a function, but the block above it is still open",
           parser->peek_token.value ? parser->peek_token.value : "name");
  parser_set_error_with_suggestion(
      parser, message,
      "a block above is missing its closing '}'; add it before this line");
  if (!parser->saw_lexical_error)
    parser_note_unclosed_brace(parser);
  parser->unclosed_reported = 1;
  return 1;
}

static int parser_reject_foreign_declaration(Parser *parser) {
  if (parser_reject_function_in_open_block(parser))
    return 1;
  if (parser->current_token.type != TOKEN_IDENTIFIER &&
      !(parser->current_token.type >= TOKEN_MOV &&
        parser->current_token.type <= TOKEN_SYSCALL))
    return 0;
  if (!parser_foreign_peek_ok(parser))
    return 0;
  const char *word = parser->current_token.value;
  if (!word)
    return 0;

  const char *name =
      parser->peek_token.value && parser->peek_token.type == TOKEN_IDENTIFIER
          ? parser->peek_token.value
          : "name";
  if (strcmp(word, "let") == 0 && strcmp(name, "mut") == 0)
    name = "name";
  for (size_t i = 0; i < sizeof(kForeignDeclarators) / sizeof(*kForeignDeclarators);
       i++) {
    if (strcmp(word, kForeignDeclarators[i].word) != 0)
      continue;
    char help[PARSER_ERROR_BUF_SIZE];
    const char *fix = kForeignDeclarators[i].fix;
    switch (parser_count_format_names(fix)) {
    case 0:
      snprintf(help, sizeof(help), "%s", fix);
      break;
    case 1:
      snprintf(help, sizeof(help), fix, name);
      break;
    case 2:
      snprintf(help, sizeof(help), fix, name, name);
      break;
    default:
      snprintf(help, sizeof(help), fix, name, name, name);
      break;
    }
    parser_set_error_with_suggestion(parser, kForeignDeclarators[i].message,
                                     help);
    if (parser->error_reporter)
      error_reporter_set_last_label(parser->error_reporter,
                                    "not a Mettle declaration");
    return 1;
  }
  if (parser->peek_token.type != TOKEN_IDENTIFIER &&
      !parser_is_type_keyword(parser->peek_token.type))
    return 0;

  char message[PARSER_ERROR_BUF_SIZE];
  char help[PARSER_ERROR_BUF_SIZE];
  const char *nearest = NULL;
  size_t nearest_distance = 3;
  size_t word_length = strlen(word);
  for (size_t i = 0;
       i < sizeof(kKeywordSpellings) / sizeof(*kKeywordSpellings); i++) {
    size_t keyword_length = strlen(kKeywordSpellings[i]);
    size_t limit = keyword_length <= 3 ? 1 : 2;
    size_t distance =
        error_reporter_edit_distance(word, kKeywordSpellings[i]);
    if (word_length >= 2 && distance <= limit && distance < nearest_distance) {
      nearest = kKeywordSpellings[i];
      nearest_distance = distance;
    }
  }
  if (nearest) {
    snprintf(message, sizeof(message),
             "'%s' is not a keyword; the nearest one is '%s'", word, nearest);
    snprintf(help, sizeof(help), "write '%s' here", nearest);
    parser_set_error_with_suggestion(parser, message, help);
    if (parser->error_reporter) {
      char label[96];
      snprintf(label, sizeof(label), "did you mean '%s'?", nearest);
      error_reporter_set_last_label(parser->error_reporter, label);
    }
    return 1;
  }
  snprintf(message, sizeof(message),
           "Expected an operator or the end of the statement after '%s', found "
           "the name '%s'",
           word, parser->peek_token.value ? parser->peek_token.value : "it");
  snprintf(help, sizeof(help),
           "a declaration names the type after the variable: var %s: %s = ...;",
           parser->peek_token.value ? parser->peek_token.value : "name", word);
  parser_set_error_with_suggestion(parser, message, help);
  return 1;
}

static ASTNode *parser_parse_decorated_statement(Parser *parser) {
  ParsedDecorators decos;
  if (!parser_parse_decorator_chain(parser, &decos))
    return NULL;
  if (decos.meta_count > 0 || decos.meta_role != META_ROLE_NONE) {
    parser_set_error(parser,
                     "Unknown decorator after '@' before this statement: a "
                     "library decorator applies to a declaration");
    return NULL;
  }
  if (decos.is_inline || decos.is_noinline || decos.is_pure ||
      decos.is_noalloc || decos.is_noreturn || decos.is_swappable ||
      decos.is_rule || decos.is_explicit) {
    parser_set_error(parser,
                     "'@inline', '@noinline', '@pure', '@noalloc', "
                     "'@noreturn', '@swappable', '@explicit' and '@rule' apply "
                     "to a function, not a loop");
    return NULL;
  }
  if (decos.simd_mode == SIMD_ATTR_NONE && !decos.unroll_factor &&
      !decos.uniform_mode && !decos.conflict_free_mode &&
      !decos.parallel_mode) {
    parser_set_error(parser,
                     "Expected a '@simd', '@unroll', '@parallel', '@uniform' "
                     "or '@conflict_free' decorator before this statement");
    return NULL;
  }

  ASTNode *loop = parser_parse_statement(parser);
  if (!loop)
    return NULL;
  if (decos.conflict_free_mode) {
    loop->conflict_free_mode = decos.conflict_free_mode;
    if (decos.simd_mode == SIMD_ATTR_NONE && !decos.unroll_factor &&
        !decos.uniform_mode) {
      return loop;
    }
  }
  if (loop->type == AST_IF_STATEMENT) {
    if (decos.parallel_mode) {
      parser_set_error(parser,
                       "'@parallel' applies to a 'for' or 'while' loop");
      ast_destroy_node(loop);
      return NULL;
    }
    if (decos.simd_mode != SIMD_ATTR_NONE || decos.unroll_factor) {
      parser_set_error(
          parser, "'@simd' / '@unroll' must be applied to a 'for' or "
                  "'while' loop");
      ast_destroy_node(loop);
      return NULL;
    }
    ((IfStatement *)loop->data)->uniform_mode = decos.uniform_mode;
  } else if (loop->type == AST_FOR_STATEMENT) {
    ((ForStatement *)loop->data)->simd_mode = decos.simd_mode;
    ((ForStatement *)loop->data)->unroll_factor = decos.unroll_factor;
    ((ForStatement *)loop->data)->uniform_mode = decos.uniform_mode;
    ((ForStatement *)loop->data)->parallel_mode = decos.parallel_mode;
  } else if (loop->type == AST_WHILE_STATEMENT) {
    ((WhileStatement *)loop->data)->simd_mode = decos.simd_mode;
    ((WhileStatement *)loop->data)->unroll_factor = decos.unroll_factor;
    ((WhileStatement *)loop->data)->uniform_mode = decos.uniform_mode;
    ((WhileStatement *)loop->data)->parallel_mode = decos.parallel_mode;
  } else {
    parser_set_error(parser,
                     "'@simd' and '@unroll' apply to a 'for' or 'while' "
                     "loop, and '@uniform' to one of those or an 'if'");
    ast_destroy_node(loop);
    return NULL;
  }
  return loop;
}

static ParserSavedState parser_save_state(Parser *parser);
static void parser_restore_state(Parser *parser, const ParserSavedState *state);
static void parser_discard_saved_state(ParserSavedState *state);

static ASTNode *parser_parse_parenthesized_statement(Parser *parser) {
  ParserSavedState saved = parser_save_state(parser);
  int saved_brace_depth = parser->brace_depth;
  int saved_expression_depth = parser->expression_depth;
  parser->error_message = NULL;
  parser->error_reporter = NULL;
  ASTNode *statement = parser_parse_parenthesized_assignment(parser);
  TokenType next = parser->current_token.type;
  if (statement && !parser->has_error &&
      (statement->type == AST_ASSIGNMENT || next == TOKEN_SEMICOLON ||
       next == TOKEN_NEWLINE || next == TOKEN_RBRACE || next == TOKEN_EOF ||
       next == TOKEN_COMMA)) {
    parser->error_reporter = saved.error_reporter;
    parser_discard_saved_state(&saved);
    return statement;
  }
  ast_destroy_node(statement);
  parser_restore_state(parser, &saved);
  parser_discard_saved_state(&saved);
  parser->brace_depth = saved_brace_depth;
  parser->expression_depth = saved_expression_depth;

  ASTNode *expression = parser_parse_expression(parser);
  if (!expression) {
    return NULL;
  }
  if (parser_is_assignment_token(parser->current_token.type)) {
    return parser_parse_assignment_from_target(parser, expression);
  }
  return expression;
}

ASTNode *parser_parse_statement(Parser *parser) {
  if (!parser)
    return NULL;

  if (parser_at_contextual_keyword(parser, "comptime", TOKEN_FOR)) {
    return parser_parse_comptime_for(parser, 0);
  }

  if (parser_at_contextual_keyword(parser, "quiesce", TOKEN_SEMICOLON)) {
    SourceLocation location = parser_current_location(parser);
    parser_advance(parser);
    parser_advance(parser);
    return ast_create_quiesce_statement(location);
  }

  if (parser_at_contextual_keyword(parser, "fallthrough", TOKEN_SEMICOLON)) {
    SourceLocation location = parser_current_location(parser);
    parser_advance(parser);
    parser_advance(parser);
    return ast_create_fallthrough_statement(location);
  }

  if (parser->current_token.type == TOKEN_AT) {
    return parser_parse_decorated_statement(parser);
  }

  if (parser->current_token.type == TOKEN_IDENTIFIER &&
      parser->peek_token.type == TOKEN_COLON) {
    Token after_colon = lexer_peek_token(parser->lexer);
    TokenType after_type = after_colon.type;
    token_destroy(&after_colon);
    if (after_type == TOKEN_WHILE || after_type == TOKEN_FOR ||
        after_type == TOKEN_LBRACE) {
      return parser_parse_labeled_statement(parser);
    }
  }

  switch (parser->current_token.type) {
  case TOKEN_PLUS_PLUS:
  case TOKEN_MINUS_MINUS:
    return parser_parse_prefix_increment(parser);
  case TOKEN_EXTERN:
    return parser_parse_declaration(parser);
  case TOKEN_VAR:
  case TOKEN_CONST:
  case TOKEN_WORKGROUP:
  case TOKEN_PRIVATE:
    return parser_parse_var_declaration(parser);
  case TOKEN_BARRIER:
    return parser_parse_barrier_statement(parser);
  case TOKEN_RETURN:
    return parser_parse_return_statement(parser);
  case TOKEN_IF:
    return parser_parse_if_statement(parser);
  case TOKEN_WHILE: {
    SourceLocation location = parser_current_location(parser);
    return parser_finish_loop(parser, parser_parse_while_statement(parser),
                              NULL, 0, location);
  }
  case TOKEN_FOR: {
    SourceLocation location = parser_current_location(parser);
    return parser_finish_loop(parser, parser_parse_for_statement(parser), NULL,
                              0, location);
  }
  case TOKEN_DISPATCH:
    return parser_parse_dispatch_statement(parser);
  case TOKEN_SWITCH:
    return parser_parse_switch_statement(parser);
  case TOKEN_MATCH:
    return parser_parse_match_statement(parser);
  case TOKEN_BREAK:
    return parser_parse_break_statement(parser);
  case TOKEN_CONTINUE:
    return parser_parse_continue_statement(parser);
  case TOKEN_DEFER:
    return parser_parse_defer_statement(parser);
  case TOKEN_ERRDEFER:
    return parser_parse_errdefer_statement(parser);
  case TOKEN_ASM:
    return parser_parse_inline_asm(parser);
  case TOKEN_LBRACE:
    if (parser_brace_opens_aggregate(parser, 0)) {
      return parser_parse_expression(parser);
    }
    return parser_parse_block(parser);
  default:
    break;
  }

  if (parser->current_token.type == TOKEN_LPAREN &&
      parser->peek_token.type == TOKEN_IDENTIFIER) {
    return parser_parse_parenthesized_statement(parser);
  }

  if (parser_reject_foreign_declaration(parser))
    return NULL;

  ASTNode *expr = parser_parse_expression(parser);
  if (!expr) {
    return NULL;
  }

  if (parser_is_assignment_token(parser->current_token.type)) {
    return parser_parse_assignment_from_target(parser, expr);
  }

  return expr;
}

static ASTNode *parser_parse_defer_or_errdefer(Parser *parser,
                                               TokenType token_type) {
  if (!parser) {
    return NULL;
  }

  SourceLocation location = parser_current_location(parser);
  const char *keyword =
      (token_type == TOKEN_DEFER) ? "defer" : "errdefer";

  if (!parser_expect(parser, token_type)) {
    return NULL;
  }

  parser_reach_open_brace(parser);
  if (parser->current_token.type == TOKEN_SEMICOLON ||
      parser->current_token.type == TOKEN_NEWLINE) {
    char msg[PARSER_ERROR_BUF_SIZE];
    snprintf(msg, sizeof(msg), "Expected statement after '%s'", keyword);
    parser_set_error(parser, msg);
    return NULL;
  }

  ASTNode *stmt = parser_parse_statement(parser);
  if (!stmt) {
    if (!parser->has_error) {
      char msg[PARSER_ERROR_BUF_SIZE];
      snprintf(msg, sizeof(msg), "Expected statement after '%s'", keyword);
      parser_set_error(parser, msg);
    }
    return NULL;
  }

  if (parser->previous_token_type != TOKEN_RBRACE ||
      parser_match(parser, TOKEN_SEMICOLON) ||
      parser_match(parser, TOKEN_NEWLINE)) {
    parser_expect_statement_end(parser);
  }
  if (token_type == TOKEN_DEFER) {
    return ast_create_defer_statement(stmt, location);
  }
  return ast_create_errdefer_statement(stmt, location);
}

ASTNode *parser_parse_defer_statement(Parser *parser) {
  return parser_parse_defer_or_errdefer(parser, TOKEN_DEFER);
}

ASTNode *parser_parse_errdefer_statement(Parser *parser) {
  return parser_parse_defer_or_errdefer(parser, TOKEN_ERRDEFER);
}

int parser_max_depth = 4096;

void parser_set_stack_bytes(size_t bytes) {
  size_t levels = bytes / PARSER_STACK_BYTES_PER_LEVEL;
  parser_max_depth = levels > 4096u ? (int)levels : 4096;
}

void parser_report_expression_too_deep(Parser *parser) {
  char message[PARSER_ERROR_BUF_SIZE];
  snprintf(message, sizeof(message),
           "Expression nests more than %d levels deep, the most the "
           "compiler's stack holds",
           parser_max_depth);
  parser_set_error_with_suggestion(
      parser, message,
      "split it into named parts: each `var` holding a sub-expression is one "
      "level less");
}

void parser_report_block_too_deep(Parser *parser) {
  char message[PARSER_ERROR_BUF_SIZE];
  snprintf(message, sizeof(message), "Blocks nest more than %d levels deep",
           parser_max_depth);
  parser_set_error_with_suggestion(
      parser, message,
      "lift the inner blocks into functions of their own");
}

static void parser_report_type_too_deep(Parser *parser) {
  char message[PARSER_ERROR_BUF_SIZE];
  snprintf(message, sizeof(message), "Type nests more than %d levels deep",
           parser_max_depth);
  parser_set_error_with_suggestion(
      parser, message, "name the inner part with a `type` declaration");
}

ASTNode *parser_parse_expression(Parser *parser) {
  if (!parser)
    return NULL;

  if (parser->expression_depth >= parser_max_depth) {
    parser_report_expression_too_deep(parser);
    return NULL;
  }

  parser->expression_depth++;
  ASTNode *expression = parser_parse_binary_expression(parser, 0);
  parser->expression_depth--;
  return expression;
}

int parser_is_identifier_like(TokenType type) {
  return type == TOKEN_IDENTIFIER ||
         (type >= TOKEN_MOV && type <= TOKEN_SYSCALL) ||
         (type >= TOKEN_EAX && type <= TOKEN_R15);
}

static int parser_at_type_arg_close(const Parser *parser) {
  return parser->current_token.type == TOKEN_GREATER_THAN ||
         parser->current_token.type == TOKEN_RSHIFT;
}

static int parser_consume_type_arg_close(Parser *parser) {
  if (parser->current_token.type == TOKEN_GREATER_THAN) {
    parser_advance(parser);
    return 1;
  }
  if (parser->current_token.type == TOKEN_RSHIFT) {
    parser->current_token.type = TOKEN_GREATER_THAN;
    return 1;
  }
  return 0;
}

int parser_is_type_keyword(TokenType type) {
  return (type >= TOKEN_INT8 && type <= TOKEN_STRING_TYPE);
}

int parser_is_builtin_type_name(const char *text) {
  return text && (strcmp(text, "bool") == 0 || strcmp(text, "cstring") == 0 ||
                  strcmp(text, "rawptr") == 0 || strcmp(text, "float16") == 0 ||
                  strcmp(text, "bfloat16") == 0);
}

static void parser_free_string_array(char **values, size_t count) {
  if (!values) {
    return;
  }

  for (size_t i = 0; i < count; i++) {
    free(values[i]);
  }
  free(values);
}

static void parser_free_type_param_list(char **params, char **traits,
                                        size_t count) {
  parser_free_string_array(params, count);
  parser_free_string_array(traits, count);
}

static char *parser_parse_qualified_name(Parser *parser, const char *expected);
static char *parser_parse_type_arguments(Parser *parser, char *type_name);

static char *parser_parse_trait_reference(Parser *parser,
                                          const char *expected) {
  char *name = parser_parse_qualified_name(parser, expected);
  return name ? parser_parse_type_arguments(parser, name) : NULL;
}

static int parser_append_type_param_bound(char **bounds,
                                          const char *trait_name) {
  char *combined = NULL;
  size_t len = 0;

  if (!bounds || !trait_name) {
    return 0;
  }

  if (!*bounds) {
    *bounds = strdup(trait_name);
    return *bounds != NULL;
  }

  len = strlen(*bounds) + 1 + strlen(trait_name) + 1;
  combined = malloc(len);
  if (!combined) {
    return 0;
  }

  snprintf(combined, len, "%s+%s", *bounds, trait_name);
  free(*bounds);
  *bounds = combined;
  return 1;
}

static int parser_find_type_param_index(char **params, size_t count,
                                        const char *name, size_t *out_index) {
  if (!params || !name || !out_index) {
    return 0;
  }

  for (size_t i = 0; i < count; i++) {
    if (params[i] && strcmp(params[i], name) == 0) {
      *out_index = i;
      return 1;
    }
  }

  return 0;
}

static int parser_parse_bound_list(Parser *parser, char **out_bounds) {
  if (!parser || !out_bounds) {
    return 0;
  }

  do {
    char *trait_name =
        parser_parse_trait_reference(parser, "Expected trait name in bound");
    if (!trait_name) {
      return 0;
    }

    if (!parser_append_type_param_bound(out_bounds, trait_name)) {
      free(trait_name);
      parser_set_error(parser, "Out of memory while parsing trait bounds");
      return 0;
    }
    free(trait_name);

    if (parser->current_token.type != TOKEN_PLUS) {
      break;
    }
    parser_advance(parser);
  } while (1);

  return 1;
}

static int parser_parse_where_clause(Parser *parser, char **type_params,
                                     char **type_param_traits,
                                     size_t type_param_count) {
  if (!parser || parser->current_token.type != TOKEN_WHERE) {
    return 1;
  }

  parser_advance(parser);

  do {
    size_t param_index = 0;
    char *param_name = NULL;

    if (!parser_is_identifier_like(parser->current_token.type)) {
      parser_set_error(parser, "Expected type parameter name in where clause");
      return 0;
    }

    param_name = strdup(parser->current_token.value);
    if (!param_name) {
      parser_set_error(parser, "Out of memory while parsing where clause");
      return 0;
    }
    parser_advance(parser);

    if (!parser_find_type_param_index(type_params, type_param_count, param_name,
                                      &param_index)) {
      parser_set_error(parser,
                       "Where clause references unknown type parameter");
      free(param_name);
      return 0;
    }
    free(param_name);

    if (!parser_expect(parser, TOKEN_COLON)) {
      return 0;
    }

    if (!parser_parse_bound_list(parser, &type_param_traits[param_index])) {
      return 0;
    }

    if (parser->current_token.type != TOKEN_COMMA) {
      break;
    }
    parser_advance(parser);
  } while (1);

  return 1;
}

static char *parser_parse_qualified_name(Parser *parser, const char *expected) {
  char *name = NULL;

  if (!parser || !expected) {
    return NULL;
  }

  if (!parser_is_identifier_like(parser->current_token.type) &&
      !parser_is_type_keyword(parser->current_token.type)) {
    parser_set_error(parser, expected);
    return NULL;
  }

  name = strdup(parser->current_token.value);
  if (!name) {
    return NULL;
  }
  parser_advance(parser);

  while (parser->current_token.type == TOKEN_DOT) {
    char *qualified_name = NULL;
    size_t qualified_len = 0;

    parser_advance(parser);
    if (!parser_is_identifier_like(parser->current_token.type) &&
        !parser_is_type_keyword(parser->current_token.type)) {
      parser_set_error(parser, expected);
      free(name);
      return NULL;
    }

    qualified_len = strlen(name) + 1 + strlen(parser->current_token.value) + 1;
    qualified_name = malloc(qualified_len);
    if (!qualified_name) {
      free(name);
      return NULL;
    }

    snprintf(qualified_name, qualified_len, "%s.%s", name,
             parser->current_token.value);
    free(name);
    name = qualified_name;
    parser_advance(parser);
  }

  return name;
}

static char *parser_parse_type_argument(Parser *parser);

static int parser_parse_type_param_default(Parser *parser, char ***defaults,
                                           size_t index, size_t count) {
  char *written;
  char **grown;
  if (parser->current_token.type != TOKEN_EQUALS) {
    if (*defaults) {
      parser_set_error(parser, "A type parameter after one with a default "
                               "needs a default of its own");
      return 0;
    }
    return 1;
  }
  parser_advance(parser);
  written = parser_parse_type_argument(parser);
  if (!written) {
    if (!parser->has_error) {
      parser_set_error(parser, "Expected a type or a constant after '='");
    }
    return 0;
  }
  grown = realloc(*defaults, count * sizeof(char *));
  if (!grown) {
    free(written);
    parser_set_error(parser, "Out of memory in type parameter list");
    return 0;
  }
  if (!*defaults) {
    memset(grown, 0, count * sizeof(char *));
  }
  *defaults = grown;
  grown[index] = (char *)string_intern(written);
  free(written);
  return 1;
}

static char **parser_parse_type_param_list(Parser *parser, char ***out_traits,
                                           char ***out_defaults,
                                           size_t *out_count) {
  *out_count = 0;
  *out_traits = NULL;
  *out_defaults = NULL;
  if (parser->current_token.type != TOKEN_LESS_THAN)
    return NULL;
  parser_advance(parser);

  char **params = NULL;
  char **traits = NULL;
  char **defaults = NULL;
  size_t count = 0;

  while (parser->current_token.type != TOKEN_GREATER_THAN &&
         parser->current_token.type != TOKEN_EOF) {
    if (!parser_is_identifier_like(parser->current_token.type)) {
      parser_set_error(parser, "Expected type parameter name");
      free(defaults);
      parser_free_type_param_list(params, traits, count);
      return NULL;
    }
    params = realloc(params, (count + 1) * sizeof(char *));
    traits = realloc(traits, (count + 1) * sizeof(char *));
    params[count] = strdup(parser->current_token.value);
    traits[count] = NULL;
    count++;
    parser_advance(parser);

    if (parser->current_token.type == TOKEN_COLON) {
      parser_advance(parser);
      if (!parser_parse_bound_list(parser, &traits[count - 1])) {
        free(defaults);
        parser_free_type_param_list(params, traits, count);
        return NULL;
      }
    }

    if (!parser_parse_type_param_default(parser, &defaults, count - 1,
                                         count)) {
      free(defaults);
      parser_free_type_param_list(params, traits, count);
      return NULL;
    }

    if (parser->current_token.type == TOKEN_COMMA) {
      parser_advance(parser);
    } else if (parser->current_token.type != TOKEN_GREATER_THAN) {
      parser_set_error(parser, "Expected ',' or '>' in type parameter list");
      free(defaults);
      parser_free_type_param_list(params, traits, count);
      return NULL;
    }
  }

  if (!parser_expect(parser, TOKEN_GREATER_THAN)) {
    free(defaults);
    parser_free_type_param_list(params, traits, count);
    return NULL;
  }

  *out_count = count;
  *out_traits = traits;
  *out_defaults = defaults;
  return params;
}

static char *parser_parse_type_annotation(Parser *parser);
static char *parser_parse_type_annotation_ex(Parser *parser, int allow_array);

static int parser_at_volatile_type(Parser *parser) {
  return parser_is_identifier_like(parser->current_token.type) &&
         parser->current_token.value &&
         strcmp(parser->current_token.value, "volatile") == 0 &&
         parser->peek_token.type != TOKEN_COLON &&
         parser->peek_token.type != TOKEN_COMMA &&
         parser->peek_token.type != TOKEN_RPAREN;
}

static char *parser_parse_volatile_type(Parser *parser) {
  char *inner;
  char *qualified;
  parser_advance(parser);
  inner = parser_parse_type_annotation(parser);
  if (!inner) {
    return NULL;
  }
  if (strncmp(inner, "volatile ", 9) == 0) {
    return inner;
  }
  qualified = malloc(strlen(inner) + 10);
  if (!qualified) {
    free(inner);
    return NULL;
  }
  sprintf(qualified, "volatile %s", inner);
  free(inner);
  return qualified;
}

static int parser_at_closure_type(Parser *parser) {
  return parser_is_identifier_like(parser->current_token.type) &&
         parser->current_token.value &&
         strcmp(parser->current_token.value, "Fn") == 0 &&
         parser->peek_token.type == TOKEN_LPAREN;
}

static char *parser_parse_type_effect_clauses(Parser *parser, char *type_name) {
  static const char *const words[2] = {"with", "requires"};
  int seen[2] = {0, 0};
  for (;;) {
    int clause = -1;
    char **names = NULL;
    size_t count = 0;
    size_t length;
    parser_newline_continues_clause(parser, words, 2);
    if (parser_is_identifier_like(parser->current_token.type) &&
        parser->current_token.value) {
      for (int c = 0; c < 2; c++) {
        if (strcmp(parser->current_token.value, words[c]) == 0) {
          clause = c;
        }
      }
      if (clause < 0 && (strcmp(parser->current_token.value, "forbids") == 0 ||
                         strcmp(parser->current_token.value, "provides") == 0)) {
        parser_set_error(parser,
                         "a function type carries 'with' and 'requires'; "
                         "'forbids' and 'provides' describe a body, and a "
                         "type has none");
        free(type_name);
        return NULL;
      }
    }
    if (clause < 0) {
      return type_name;
    }
    if (seen[clause]) {
      parser_set_error(parser, "this clause appears twice on the function "
                               "type; list every effect in the one clause");
      free(type_name);
      return NULL;
    }
    seen[clause] = 1;
    parser_advance(parser);
    if (!parser_parse_effect_name_list(parser, &names, &count)) {
      free(type_name);
      return NULL;
    }
    length = strlen(type_name) + 1 + strlen(words[clause]) + 1;
    for (size_t i = 0; i < count; i++) {
      length += strlen(names[i]) + 1;
    }
    {
      char *grown = realloc(type_name, length + 1);
      if (!grown) {
        parser_free_string_array(names, count);
        free(type_name);
        return NULL;
      }
      type_name = grown;
    }
    strcat(type_name, " ");
    strcat(type_name, words[clause]);
    strcat(type_name, " ");
    for (size_t i = 0; i < count; i++) {
      if (i) {
        strcat(type_name, ",");
      }
      strcat(type_name, names[i]);
    }
    parser_free_string_array(names, count);
  }
}

static char *parser_parse_function_pointer_type(Parser *parser,
                                                int is_closure_fn) {
  char *params_buf;
  char *ret;
  char *type_name;
  size_t params_len = 0;
  size_t params_cap = 1024;
  size_t fn_len;
  int first = 1;

  parser_advance(parser);
  if (!parser_expect(parser, TOKEN_LPAREN)) {
    parser_set_error(parser,
                     "Expected '(' after 'fn' in function pointer type");
    return NULL;
  }
  params_buf = malloc(params_cap);
  if (!params_buf)
    return NULL;
  params_buf[0] = '\0';
  while (parser->current_token.type != TOKEN_RPAREN &&
         parser->current_token.type != TOKEN_EOF && !parser->has_error) {
    char *param;
    size_t plen;
    if (!first) {
      if (parser->current_token.type != TOKEN_COMMA) {
        parser_set_error(
            parser, "Expected ',' or ')' in function pointer parameter list");
        free(params_buf);
        return NULL;
      }
      parser_advance(parser);
      if (params_len + 1 >= params_cap) {
        params_cap *= 2;
        params_buf = realloc(params_buf, params_cap);
        if (!params_buf)
          return NULL;
      }
      params_buf[params_len++] = ',';
      params_buf[params_len] = '\0';
    }
    first = 0;
    if (parser->current_token.type == TOKEN_DOT_DOT && params_len > 0 &&
        !is_closure_fn) {
      parser_advance(parser);
      if (parser->current_token.type != TOKEN_RPAREN) {
        parser_set_error(parser, "'..' ends a function type's parameters: it "
                                 "stands for the C variadic arguments");
        free(params_buf);
        return NULL;
      }
      param = strdup("..");
    } else {
      param = parser_parse_type_annotation(parser);
    }
    if (!param) {
      if (!parser->has_error)
        parser_set_error(parser,
                         "Expected type in function pointer parameter list");
      free(params_buf);
      return NULL;
    }
    plen = strlen(param);
    while (params_len + plen + 1 >= params_cap) {
      params_cap *= 2;
      params_buf = realloc(params_buf, params_cap);
      if (!params_buf) {
        free(param);
        return NULL;
      }
    }
    memcpy(params_buf + params_len, param, plen + 1);
    params_len += plen;
    free(param);
  }
  if (!parser_expect(parser, TOKEN_RPAREN)) {
    free(params_buf);
    return NULL;
  }
  if (parser->current_token.type != TOKEN_ARROW) {
    parser_set_error(parser,
                     "Expected '->' after ')' in function pointer type: a "
                     "function type names its result, write '-> void' for none");
    free(params_buf);
    return NULL;
  }
  parser_advance(parser);
  ret = parser_parse_type_annotation(parser);
  if (!ret) {
    if (!parser->has_error)
      parser_set_error(
          parser, "Expected return type after '->' in function pointer type");
    free(params_buf);
    return NULL;
  }
  fn_len = 4 + params_len + 3 + strlen(ret) + 1;
  type_name = malloc(fn_len);
  if (!type_name) {
    free(params_buf);
    free(ret);
    return NULL;
  }
  snprintf(type_name, fn_len, is_closure_fn ? "Fn(%s)->%s" : "fn(%s)->%s",
           params_buf, ret);
  free(params_buf);
  free(ret);
  return parser_parse_type_effect_clauses(parser, type_name);
}

static char *parser_parse_qualified_type(Parser *parser, char *type_name) {
  while (parser->current_token.type == TOKEN_DOT) {
    char *qualified_type;
    size_t qualified_len;

    parser_advance(parser);
    if (!parser_is_identifier_like(parser->current_token.type) &&
        !parser_is_type_keyword(parser->current_token.type)) {
      parser_set_error(parser, "Expected type name after '.'");
      free(type_name);
      return NULL;
    }

    qualified_len =
        strlen(type_name) + 1 + strlen(parser->current_token.value) + 1;
    qualified_type = malloc(qualified_len);
    if (!qualified_type) {
      free(type_name);
      return NULL;
    }

    snprintf(qualified_type, qualified_len, "%s.%s", type_name,
             parser->current_token.value);
    free(type_name);
    type_name = qualified_type;
    parser_advance(parser);
  }
  return type_name;
}

static char *parser_parse_type_arguments(Parser *parser, char *type_name) {
  char *args_buf;
  char *full_type;
  size_t args_len = 0;
  size_t args_cap = 1024;
  size_t full_len;
  int first = 1;

  if (parser->current_token.type != TOKEN_LESS_THAN) {
    return type_name;
  }
  parser_advance(parser);

  args_buf = malloc(args_cap);
  args_buf[0] = '\0';

  while (!parser_at_type_arg_close(parser) &&
         parser->current_token.type != TOKEN_EOF && !parser->has_error) {
    char *arg;
    size_t arg_len;
    if (!first) {
      if (parser->current_token.type != TOKEN_COMMA) {
        parser_set_error(parser, "Expected ',' or '>' in type argument list");
        free(args_buf);
        free(type_name);
        return NULL;
      }
      parser_advance(parser);

      if (args_len + 1 >= args_cap) {
        char *new_args_buf;
        args_cap *= 2;
        new_args_buf = realloc(args_buf, args_cap);
        if (!new_args_buf) {
          free(args_buf);
          free(type_name);
          return NULL;
        }
        args_buf = new_args_buf;
      }
      args_buf[args_len++] = ',';
      args_buf[args_len] = '\0';
    }
    first = 0;

    arg = parser_parse_type_argument(parser);
    if (!arg) {
      if (!parser->has_error)
        parser_set_error(parser, "Expected type in type argument list");
      free(args_buf);
      free(type_name);
      return NULL;
    }

    arg_len = strlen(arg);
    while (args_len + arg_len + 1 >= args_cap) {
      char *new_args_buf;
      args_cap *= 2;
      new_args_buf = realloc(args_buf, args_cap);
      if (!new_args_buf) {
        free(arg);
        free(args_buf);
        free(type_name);
        return NULL;
      }
      args_buf = new_args_buf;
    }
    memcpy(args_buf + args_len, arg, arg_len);
    args_len += arg_len;
    args_buf[args_len] = '\0';
    free(arg);
  }

  if (!parser_consume_type_arg_close(parser)) {
    parser_set_error(parser, "Expected '>' to close the type argument list");
    free(args_buf);
    free(type_name);
    return NULL;
  }

  full_len = strlen(type_name) + 1 + args_len + 1 + 1;
  full_type = malloc(full_len);
  snprintf(full_type, full_len, "%s<%s>", type_name, args_buf);
  free(type_name);
  free(args_buf);
  return full_type;
}

static const char *parser_device_space_word(Parser *parser) {
  static const char *const words[] = {"global", "shared", "constant", "local"};
  size_t i;
  if (!parser_is_identifier_like(parser->current_token.type) ||
      !parser->current_token.value) {
    return NULL;
  }
  for (i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
    if (strcmp(parser->current_token.value, words[i]) == 0) {
      return words[i];
    }
  }
  return NULL;
}

static int parser_token_starts_pointer_suffix(TokenType type) {
  return type == TOKEN_MULTIPLY || type == TOKEN_LBRACKET;
}

static char *parser_append_qualifier(char *type_name, const char *word) {
  size_t length;
  char *next;
  if (!type_name || !word) {
    free(type_name);
    return NULL;
  }
  length = strlen(type_name) + strlen(word) + 2;
  next = malloc(length);
  if (!next) {
    free(type_name);
    return NULL;
  }
  snprintf(next, length, "%s %s", type_name, word);
  free(type_name);
  return next;
}

static int parser_peek_is_word(Parser *parser, const char *word) {
  return parser_is_identifier_like(parser->peek_token.type) &&
         parser->peek_token.value &&
         strcmp(parser->peek_token.value, word) == 0;
}

static int parser_qualifier_follows(Parser *parser) {
  return parser_token_starts_pointer_suffix(parser->peek_token.type) ||
         parser_peek_is_word(parser, "align") ||
         parser_peek_is_word(parser, "stream");
}

static char *parser_parse_stream_qualifier(Parser *parser, char *type_name,
                                           const char *space) {
  if (!parser_is_identifier_like(parser->current_token.type) ||
      !parser->current_token.value ||
      strcmp(parser->current_token.value, "stream") != 0 ||
      !(parser_token_starts_pointer_suffix(parser->peek_token.type) ||
        parser_peek_is_word(parser, "align"))) {
    return type_name;
  }
  if (space && (strcmp(space, "shared") == 0 || strcmp(space, "local") == 0)) {
    parser_set_error(parser,
                     strcmp(space, "shared") == 0
                         ? "'stream' asks the global caches to evict this data "
                           "first; 'shared' memory does not pass through them"
                         : "'stream' asks the global caches to evict this data "
                           "first; 'local' memory does not pass through them");
    free(type_name);
    return NULL;
  }
  parser_advance(parser);
  return parser_append_qualifier(type_name, "stream");
}

static char *parser_parse_space_qualifiers(Parser *parser, char *type_name) {
  const char *word;
  if (!type_name) {
    return NULL;
  }
  word = parser_device_space_word(parser);
  if (word && parser_qualifier_follows(parser)) {
    parser_advance(parser);
    type_name = parser_append_qualifier(type_name, word);
    if (!type_name) {
      return NULL;
    }
  } else {
    word = NULL;
  }
  type_name = parser_parse_stream_qualifier(parser, type_name, word);
  if (!type_name) {
    return NULL;
  }
  if (parser_at_contextual_keyword(parser, "align", TOKEN_LPAREN)) {
    char written[32];
    long long value;
    char *end = NULL;
    parser_advance(parser);
    parser_advance(parser);
    if (parser->current_token.type != TOKEN_NUMBER ||
        !parser->current_token.value) {
      parser_set_error(parser, "Expected a byte count inside 'align(...)'");
      free(type_name);
      return NULL;
    }
    value = strtoll(parser->current_token.value, &end, 0);
    if (value <= 0 || value > 4096 || (value & (value - 1)) != 0) {
      parser_set_error(parser,
                       "'align(N)' takes a power of two from 1 to 4096");
      free(type_name);
      return NULL;
    }
    parser_advance(parser);
    if (parser->current_token.type != TOKEN_RPAREN) {
      parser_set_error(parser, "Expected ')' to close 'align('");
      free(type_name);
      return NULL;
    }
    parser_advance(parser);
    snprintf(written, sizeof(written), "align(%lld)", value);
    type_name = parser_append_qualifier(type_name, written);
    if (!type_name) {
      return NULL;
    }
    if (!parser_token_starts_pointer_suffix(parser->current_token.type)) {
      parser_set_error(parser,
                       "'align(N)' qualifies a pointer, a slice or a view; "
                       "write it as 'T align(16)*' or 'T align(16)[]'");
      free(type_name);
      return NULL;
    }
  }
  return type_name;
}

static char *parser_parse_pointer_suffix(Parser *parser, char *type_name) {
  while (parser->current_token.type == TOKEN_MULTIPLY) {
    size_t next_len = strlen(type_name) + 2;
    char *next_type = malloc(next_len);
    if (!next_type) {
      free(type_name);
      return NULL;
    }

    snprintf(next_type, next_len, "%s*", type_name);
    free(type_name);
    type_name = next_type;
    parser_advance(parser);
  }
  return type_name;
}

static char *parser_parse_layout_suffix(Parser *parser, char *type_name) {
  char written[64];
  if (!type_name || !parser_at_contextual_keyword(parser, "layout",
                                                  TOKEN_IDENTIFIER)) {
    return type_name;
  }
  parser_advance(parser);
  snprintf(written, sizeof(written), "layout %s", parser->current_token.value);
  parser_advance(parser);
  if (parser->current_token.type == TOKEN_LPAREN) {
    char with_arg[80];
    parser_advance(parser);
    if (parser->current_token.type != TOKEN_NUMBER) {
      parser_set_error(parser, "Expected a count inside a layout's '(...)'");
      free(type_name);
      return NULL;
    }
    snprintf(with_arg, sizeof(with_arg), "%s(%s)", written,
             parser->current_token.value);
    parser_advance(parser);
    if (parser->current_token.type != TOKEN_RPAREN) {
      parser_set_error(parser, "Expected ')' to close a layout's argument");
      free(type_name);
      return NULL;
    }
    parser_advance(parser);
    snprintf(written, sizeof(written), "%s", with_arg);
  }
  return parser_append_qualifier(type_name, written);
}

static char *parser_parse_extent_text(Parser *parser) {
  int is_name = parser->current_token.type == TOKEN_IDENTIFIER;
  char *text = strdup(parser->current_token.value);
  parser_advance(parser);
  while (text && is_name && parser->current_token.type == TOKEN_DOT &&
         parser->peek_token.type == TOKEN_IDENTIFIER) {
    parser_advance(parser);
    size_t length = strlen(text) + strlen(parser->current_token.value) + 2;
    char *dotted = malloc(length);
    if (dotted) {
      snprintf(dotted, length, "%s.%s", text, parser->current_token.value);
    }
    free(text);
    text = dotted;
    parser_advance(parser);
  }
  return text;
}

static char *parser_parse_array_suffix(Parser *parser, char *type_name) {
  char *size_text;
  char *full_type;
  size_t full_len;

  if (parser->current_token.type != TOKEN_LBRACKET) {
    return type_name;
  }
  parser_advance(parser);

  if (parser->current_token.type == TOKEN_DOT_DOT) {
    size_t rest_len = strlen(type_name) + 5;
    char *rest_type = malloc(rest_len);
    parser_advance(parser);
    if (!rest_type) {
      free(type_name);
      return NULL;
    }
    snprintf(rest_type, rest_len, "%s[..]", type_name);
    free(type_name);
    if (!parser_expect(parser, TOKEN_RBRACKET)) {
      free(rest_type);
      return NULL;
    }
    return rest_type;
  }

  if (parser->current_token.type == TOKEN_RBRACKET) {
    size_t slice_len = strlen(type_name) + 3;
    char *slice_type = malloc(slice_len);
    parser_advance(parser);
    if (!slice_type) {
      free(type_name);
      return NULL;
    }
    snprintf(slice_type, slice_len, "%s[]", type_name);
    free(type_name);
    return parser_parse_array_suffix(parser, slice_type);
  }

  if (parser->current_token.type == TOKEN_COMMA) {
    size_t commas = 0;
    size_t view_len;
    char *view_type;
    while (parser->current_token.type == TOKEN_COMMA) {
      commas++;
      parser_advance(parser);
    }
    if (!parser_expect(parser, TOKEN_RBRACKET)) {
      free(type_name);
      return NULL;
    }
    view_len = strlen(type_name) + commas + 3;
    view_type = malloc(view_len);
    if (!view_type) {
      free(type_name);
      return NULL;
    }
    snprintf(view_type, view_len, "%s[", type_name);
    for (size_t i = 0; i < commas; i++) {
      strcat(view_type, ",");
    }
    strcat(view_type, "]");
    free(type_name);
    view_type = parser_parse_layout_suffix(parser, view_type);
    if (!view_type) {
      return NULL;
    }
    return parser_parse_array_suffix(parser, view_type);
  }

  if (parser->current_token.type != TOKEN_NUMBER &&
      parser->current_token.type != TOKEN_IDENTIFIER) {
    free(type_name);
    parser_set_error(parser, "Expected array size after '['");
    return NULL;
  }

  size_text = parser_parse_extent_text(parser);
  if (!size_text) {
    free(type_name);
    return NULL;
  }

  if (parser->current_token.type == TOKEN_COMMA) {
    size_t extents_len = strlen(type_name) + strlen(size_text) + 4;
    char *extents = malloc(extents_len);
    if (!extents) {
      free(type_name);
      free(size_text);
      return NULL;
    }
    snprintf(extents, extents_len, "%s[%s", type_name, size_text);
    free(type_name);
    free(size_text);
    while (parser->current_token.type == TOKEN_COMMA) {
      char *grown;
      size_t grown_len;
      parser_advance(parser);
      if (parser->current_token.type != TOKEN_NUMBER &&
          parser->current_token.type != TOKEN_IDENTIFIER) {
        parser_set_error(parser, "Expected an extent after ',' in a view type");
        free(extents);
        return NULL;
      }
      size_text = parser_parse_extent_text(parser);
      if (!size_text) {
        free(extents);
        return NULL;
      }
      grown_len = strlen(extents) + strlen(size_text) + 3;
      grown = malloc(grown_len);
      if (!grown) {
        free(size_text);
        free(extents);
        return NULL;
      }
      snprintf(grown, grown_len, "%s,%s", extents, size_text);
      free(size_text);
      free(extents);
      extents = grown;
    }
    if (!parser_expect(parser, TOKEN_RBRACKET)) {
      free(extents);
      return NULL;
    }
    {
      size_t closed_len = strlen(extents) + 2;
      char *closed = malloc(closed_len);
      if (!closed) {
        free(extents);
        return NULL;
      }
      snprintf(closed, closed_len, "%s]", extents);
      free(extents);
      return parser_parse_layout_suffix(parser, closed);
    }
  }

  if (!parser_expect(parser, TOKEN_RBRACKET)) {
    free(type_name);
    free(size_text);
    return NULL;
  }

  full_len = strlen(type_name) + strlen(size_text) + 3;
  full_type = malloc(full_len);
  if (!full_type) {
    free(type_name);
    free(size_text);
    return NULL;
  }

  snprintf(full_type, full_len, "%s[%s]", type_name, size_text);
  free(type_name);
  free(size_text);
  if (parser_at_contextual_keyword(parser, "layout", TOKEN_IDENTIFIER)) {
    return parser_parse_layout_suffix(parser, full_type);
  }
  return parser_parse_array_suffix(parser, full_type);
}

static char *parser_parse_type_layers(Parser *parser, int allow_array) {
  char *type_name = NULL;
  int is_closure_fn;

  if (parser_at_volatile_type(parser)) {
    return parser_parse_volatile_type(parser);
  }

  if (parser->current_token.type == TOKEN_LPAREN) {
    char *inner;
    char *grouped;
    size_t grouped_len;
    parser_advance(parser);
    inner = parser_parse_type_annotation(parser);
    if (!inner) {
      parser_set_error(parser, "Expected a type after '(' in a type");
      return NULL;
    }
    if (parser->current_token.type != TOKEN_RPAREN) {
      parser_set_error(parser, "Expected ')' after a parenthesised type");
      free(inner);
      return NULL;
    }
    parser_advance(parser);
    grouped_len = strlen(inner) + 3;
    grouped = malloc(grouped_len);
    if (!grouped) {
      free(inner);
      return NULL;
    }
    snprintf(grouped, grouped_len, "(%s)", inner);
    free(inner);
    grouped = parser_parse_pointer_suffix(parser, grouped);
    if (!grouped) {
      return NULL;
    }
    return allow_array ? parser_parse_array_suffix(parser, grouped) : grouped;
  }

  is_closure_fn = parser_at_closure_type(parser);
  if (parser->current_token.type == TOKEN_FN || is_closure_fn) {
    type_name = parser_parse_function_pointer_type(parser, is_closure_fn);
  } else if (parser_at_composed_name(parser)) {
    const char *start = parser->current_token.lexeme.data;
    ASTNode *composed = parser_parse_composed_name(parser);
    size_t length = start ? parser_composed_text_length(start) : 0;
    if (!composed || length == 0) {
      ast_destroy_node(composed);
      if (!parser->has_error) {
        parser_set_error(parser, "Expected 'ident(...)' to close");
      }
      return NULL;
    }
    ast_destroy_node(composed);
    type_name = malloc(length + 1);
    if (type_name) {
      memcpy(type_name, start, length);
      type_name[length] = '\0';
    }
  } else if (!parser_is_type_keyword(parser->current_token.type) &&
             !parser_is_identifier_like(parser->current_token.type)) {
    return NULL;
  } else {
    type_name = strdup(parser->current_token.value);
    parser_advance(parser);
  }
  if (!type_name) {
    return NULL;
  }

  type_name = parser_parse_qualified_type(parser, type_name);
  if (!type_name) {
    return NULL;
  }
  type_name = parser_parse_type_arguments(parser, type_name);
  if (!type_name) {
    return NULL;
  }
  type_name = parser_parse_space_qualifiers(parser, type_name);
  if (!type_name) {
    return NULL;
  }
  type_name = parser_parse_pointer_suffix(parser, type_name);
  if (!type_name) {
    return NULL;
  }
  return allow_array ? parser_parse_array_suffix(parser, type_name) : type_name;
}

static size_t parser_failed_type_slot(const Parser *parser, size_t key) {
  uint64_t h = (uint64_t)key * 0x9e3779b97f4a7c15ull;
  return (size_t)(h >> 32) & (parser->failed_type_cap - 1u);
}

static int parser_type_failed_before(const Parser *parser, size_t key) {
  if (!parser->failed_type_cap) {
    return 0;
  }
  for (size_t at = parser_failed_type_slot(parser, key);
       parser->failed_types[at]; at = (at + 1u) & (parser->failed_type_cap - 1u)) {
    if (parser->failed_types[at] == key) {
      return 1;
    }
  }
  return 0;
}

static void parser_note_failed_type(Parser *parser, size_t key) {
  if ((parser->failed_type_count + 1u) * 2u > parser->failed_type_cap) {
    size_t old_cap = parser->failed_type_cap;
    size_t *old = parser->failed_types;
    parser->failed_type_cap = old_cap ? old_cap * 2u : 64u;
    parser->failed_types = calloc(parser->failed_type_cap, sizeof(size_t));
    if (!parser->failed_types) {
      parser->failed_types = old;
      parser->failed_type_cap = old_cap;
      return;
    }
    for (size_t i = 0; i < old_cap; i++) {
      if (old[i]) {
        size_t at = parser_failed_type_slot(parser, old[i]);
        while (parser->failed_types[at]) {
          at = (at + 1u) & (parser->failed_type_cap - 1u);
        }
        parser->failed_types[at] = old[i];
      }
    }
    free(old);
  }
  size_t at = parser_failed_type_slot(parser, key);
  while (parser->failed_types[at] && parser->failed_types[at] != key) {
    at = (at + 1u) & (parser->failed_type_cap - 1u);
  }
  parser->failed_type_count += parser->failed_types[at] == 0;
  parser->failed_types[at] = key;
}

static char *parser_parse_type_annotation_ex(Parser *parser, int allow_array) {
  if (!parser)
    return NULL;

  if (parser->type_depth >= parser_max_depth) {
    parser_report_type_too_deep(parser);
    return NULL;
  }

  int speculating = parser->error_reporter == NULL;
  size_t key = (parser->lexer->position * 2u + (allow_array ? 1u : 0u)) + 1u;
  if (speculating && parser_type_failed_before(parser, key)) {
    parser->has_error = 1;
    return NULL;
  }
  parser->type_depth++;
  char *type_name = parser_parse_type_layers(parser, allow_array);
  parser->type_depth--;
  if (speculating && (!type_name || parser->has_error)) {
    parser_note_failed_type(parser, key);
  }
  return type_name;
}

static char *parser_parse_type_annotation(Parser *parser) {
  return parser_parse_type_annotation_ex(parser, 1);
}

static int parser_parse_integer_literal_string(Parser *parser,
                                               const char *text,
                                               long long *out_value,
                                               unsigned char *out_radix);

static char *parser_parse_type_argument(Parser *parser) {
  int negative = parser->current_token.type == TOKEN_MINUS &&
                 parser->peek_token.type == TOKEN_NUMBER;
  long long value = 0;
  unsigned char radix = 10;
  char text[32];
  if (!negative && parser->current_token.type != TOKEN_NUMBER) {
    return parser_parse_type_annotation(parser);
  }
  if (negative) {
    parser_advance(parser);
  }
  if (strpbrk(parser->current_token.value, ".") ||
      (parser->current_token.lexeme.data &&
       parser->current_token.lexeme.length > 0 &&
       parser->current_token.lexeme.data[0] == '\'')) {
    parser_set_error(parser, "A constant type argument is an integer");
    return NULL;
  }
  if (!parser_parse_integer_literal_string(parser, parser->current_token.value,
                                           &value, &radix)) {
    return NULL;
  }
  parser_advance(parser);
  snprintf(text, sizeof(text), "%s%lld", negative ? "-" : "", value);
  return strdup(text);
}

static int parser_literal_radix_hint(const char *value) {
  if (!value || value[0] != '0' || value[1] == '\0') {
    return 10;
  }
  if (value[1] == 'x' || value[1] == 'X') {
    return 16;
  }
  if (value[1] == 'b' || value[1] == 'B') {
    return 2;
  }
  return 10;
}

typedef enum {
  PARSER_LITERAL_OK = 0,
  PARSER_LITERAL_INVALID,
  PARSER_LITERAL_OVERFLOW
} ParserLiteralScan;

static ParserLiteralScan parser_scan_unsigned_literal(
    const char *text, unsigned base, unsigned long long *out_value) {
  const unsigned long long cutoff = ULLONG_MAX / base;
  const unsigned long long cutlim = ULLONG_MAX % base;
  unsigned long long value = 0;
  int any = 0;

  for (; *text != '\0'; text++) {
    char c = *text;
    unsigned digit;
    if (c >= '0' && c <= '9') {
      digit = (unsigned)(c - '0');
    } else if (c >= 'a' && c <= 'f') {
      digit = (unsigned)(c - 'a') + 10u;
    } else if (c >= 'A' && c <= 'F') {
      digit = (unsigned)(c - 'A') + 10u;
    } else {
      return PARSER_LITERAL_INVALID;
    }
    if (digit >= base) {
      return PARSER_LITERAL_INVALID;
    }
    if (value > cutoff ||
        (value == cutoff && (unsigned long long)digit > cutlim)) {
      return PARSER_LITERAL_OVERFLOW;
    }
    value = value * base + (unsigned long long)digit;
    any = 1;
  }

  if (!any) {
    return PARSER_LITERAL_INVALID;
  }
  *out_value = value;
  return PARSER_LITERAL_OK;
}

static int parser_parse_integer_literal_string(
    Parser *parser, const char *value, long long *out_value,
    unsigned char *out_radix) {
  if (!parser || !value || !out_value || !out_radix) {
    return 0;
  }

  int hint = parser_literal_radix_hint(value);
  unsigned long long u = 0;
  ParserLiteralScan scan;

  if (hint == 16) {
    scan = parser_scan_unsigned_literal(value + 2, 16u, &u);
    if (scan == PARSER_LITERAL_INVALID) {
      parser_set_error(parser, "Invalid hexadecimal literal");
      return 0;
    }
    if (scan == PARSER_LITERAL_OVERFLOW) {
      parser_set_error(parser, "Hexadecimal literal is out of range");
      return 0;
    }
    *out_radix = 16;
    *out_value = (long long)u;
    return 1;
  }

  if (hint == 2) {
    scan = parser_scan_unsigned_literal(value + 2, 2u, &u);
    if (scan == PARSER_LITERAL_INVALID) {
      parser_set_error(parser, "Invalid binary literal");
      return 0;
    }
    if (scan == PARSER_LITERAL_OVERFLOW) {
      parser_set_error(parser, "Binary literal is out of range");
      return 0;
    }
    *out_radix = 2;
    *out_value = (long long)u;
    return 1;
  }

  scan = parser_scan_unsigned_literal(value, 10u, &u);
  if (scan == PARSER_LITERAL_INVALID) {
    parser_set_error(parser, "Invalid integer literal");
    return 0;
  }
  if (scan == PARSER_LITERAL_OVERFLOW) {
    parser_set_error(parser, "Decimal integer literal is out of range");
    return 0;
  }
  *out_radix = 10;
  *out_value = (long long)u;
  return 1;
}

static ASTNode *parser_parse_for_initializer(Parser *parser) {
  if (!parser)
    return NULL;

  if (parser->current_token.type == TOKEN_SEMICOLON) {
    return NULL;
  }

  if (parser->current_token.type == TOKEN_VAR) {
    return parser_parse_var_declaration(parser);
  }

  ASTNode *expr = parser_parse_expression(parser);
  if (!expr)
    return NULL;

  if (parser_is_assignment_token(parser->current_token.type)) {
    return parser_parse_assignment_from_target(parser, expr);
  }

  return expr;
}

static int parser_identifier_name_is(ASTNode *expr, const char *name) {
  if (!expr || expr->type != AST_IDENTIFIER || !name) {
    return 0;
  }

  Identifier *id = (Identifier *)expr->data;
  return id && id->name && strcmp(id->name, name) == 0;
}

static int parser_parse_parameter_list(Parser *parser, char ***out_names,
                                       char ***out_types, size_t *out_count);

static char **parser_parse_multi_return_types(Parser *parser,
                                              size_t *out_count) {
  if (!parser || !out_count || parser->current_token.type != TOKEN_LPAREN) {
    return NULL;
  }

  *out_count = 0;
  parser_advance(parser);
  size_t capacity = 4;
  char **types = calloc(capacity, sizeof(char *));
  if (!types) {
    return NULL;
  }

  while (parser->current_token.type != TOKEN_RPAREN &&
         parser->current_token.type != TOKEN_EOF && !parser->has_error) {
    char *type = parser_parse_type_annotation(parser);
    if (!type) {
      if (!parser->has_error) {
        parser_set_error(parser, "Expected return type in multiple return list");
      }
      parser_free_string_array(types, *out_count);
      return NULL;
    }
    if (*out_count == capacity) {
      capacity *= 2;
      char **grown = realloc(types, capacity * sizeof(char *));
      if (!grown) {
        free(type);
        parser_free_string_array(types, *out_count);
        return NULL;
      }
      types = grown;
    }
    types[(*out_count)++] = type;
    if (parser->current_token.type != TOKEN_COMMA) {
      break;
    }
    parser_advance(parser);
  }

  if (!parser_expect(parser, TOKEN_RPAREN)) {
    parser_free_string_array(types, *out_count);
    *out_count = 0;
    return NULL;
  }
  if (*out_count == 1 && (parser->current_token.type == TOKEN_MULTIPLY ||
                          parser->current_token.type == TOKEN_LBRACKET)) {
    size_t len = strlen(types[0]) + 3;
    char *grouped = malloc(len);
    if (!grouped) {
      parser_free_string_array(types, *out_count);
      return NULL;
    }
    snprintf(grouped, len, "(%s)", types[0]);
    free(types[0]);
    grouped = parser_parse_pointer_suffix(parser, grouped);
    types[0] = grouped ? parser_parse_array_suffix(parser, grouped) : NULL;
    if (!types[0]) {
      free(types);
      *out_count = 0;
      return NULL;
    }
    return types;
  }
  if (*out_count < 2) {
    parser_set_error(parser, "Multiple return types require at least two types");
    parser_free_string_array(types, *out_count);
    *out_count = 0;
    return NULL;
  }
  return types;
}

static char *parser_make_multi_return_name(const char *function_name) {
  const char *prefix = "__mettle_multi_return_";
  if (!function_name) {
    return NULL;
  }
  size_t length = strlen(prefix) + strlen(function_name) + 1;
  char *name = malloc(length);
  if (name) {
    snprintf(name, length, "%s%s", prefix, function_name);
  }
  return name;
}

static char *parser_grouped_return_name(char ***types, size_t *count,
                                        const char *function_name) {
  if (!*types) {
    return NULL;
  }
  if (*count != 1) {
    return parser_make_multi_return_name(function_name);
  }
  char *single = (*types)[0];
  free(*types);
  *types = NULL;
  *count = 0;
  return single;
}

static ASTNode *parser_parse_expression_body(Parser *parser) {
  ASTNode *value = parser_parse_expression(parser);
  if (!value) {
    return NULL;
  }
  return parser_open_block_around(value);
}

static ASTNode *parser_parse_lambda_expression(Parser *parser) {
  SourceLocation location = parser_current_location(parser);
  parser_advance(parser);

  if (!parser_expect(parser, TOKEN_LPAREN)) {
    return NULL;
  }

  char **param_names = NULL;
  char **param_types = NULL;
  size_t param_count = 0;
  if (!parser_parse_parameter_list(parser, &param_names, &param_types,
                                   &param_count)) {
    return NULL;
  }

  if (!parser_expect(parser, TOKEN_RPAREN)) {
    for (size_t i = 0; i < param_count; i++) {
      free(param_names[i]);
      free(param_types[i]);
    }
    free(param_names);
    free(param_types);
    return NULL;
  }

  char *return_type = NULL;
  if (parser->current_token.type == TOKEN_ARROW ||
      parser->current_token.type == TOKEN_COLON) {
    parser_advance(parser);
    return_type = parser_parse_type_annotation(parser);
    if (!return_type) {
      if (!parser->has_error) {
        parser_set_error(parser, "Expected return type after '->' in lambda");
      }
      for (size_t i = 0; i < param_count; i++) {
        free(param_names[i]);
        free(param_types[i]);
      }
      free(param_names);
      free(param_types);
      return NULL;
    }
  } else {
    return_type = strdup("void");
  }

  ParsedEffectClauses effect_clauses;
  ASTNode *body = NULL;
  if (!parser_parse_effect_clauses(parser, &effect_clauses)) {
    memset(&effect_clauses, 0, sizeof(effect_clauses));
  } else if (parser->current_token.type == TOKEN_EQUALS) {
    parser_advance(parser);
    body = parser_parse_expression_body(parser);
  } else {
    parser_reach_open_brace(parser);
    if (parser->current_token.type == TOKEN_LBRACE) {
      body = parser_parse_block(parser);
    } else {
      parser_set_error(parser, "Expected '{' to begin lambda body");
    }
  }
  if (!body) {
    for (size_t i = 0; i < param_count; i++) {
      free(param_names[i]);
      free(param_types[i]);
    }
    free(param_names);
    free(param_types);
    free(return_type);
    parser_free_effect_clauses(&effect_clauses);
    return NULL;
  }

  int must_yield = 0;
  parser_sink_function_body(parser, body, NULL, return_type, 0, &must_yield);

  ASTNode *node = ast_create_function_declaration(
      NULL, param_names, param_types, param_count, return_type, body, location);
  for (size_t i = 0; i < param_count; i++) {
    free(param_names[i]);
    free(param_types[i]);
  }
  free(param_names);
  free(param_types);
  free(return_type);
  if (!node) {
    ast_destroy_node(body);
    parser_free_effect_clauses(&effect_clauses);
    return NULL;
  }
  ((FunctionDeclaration *)node->data)->tail_must_yield = must_yield;
  if (!parser_apply_effect_clauses((FunctionDeclaration *)node->data,
                                   &effect_clauses)) {
    ast_destroy_node(node);
    return NULL;
  }
  node->type = AST_LAMBDA_EXPRESSION;
  return node;
}

static void parser_free_aggregate_parts(ASTNode **elements, char **field_names,
                                        size_t count) {
  for (size_t i = 0; i < count; i++) {
    ast_destroy_node(elements ? elements[i] : NULL);
    free(field_names ? field_names[i] : NULL);
  }
  free(elements);
  free(field_names);
}

static int parser_aggregate_push(ASTNode ***elements, char ***field_names,
                                 size_t *count, size_t *capacity,
                                 ASTNode *element, char *field_name) {
  if (*count == *capacity) {
    size_t next = *capacity ? *capacity * 2 : 8;
    ASTNode **grown_elements =
        realloc(*elements, next * sizeof(**elements));
    if (!grown_elements) {
      return 0;
    }
    *elements = grown_elements;
    if (field_names) {
      char **grown_names = realloc(*field_names, next * sizeof(**field_names));
      if (!grown_names) {
        return 0;
      }
      *field_names = grown_names;
    }
    *capacity = next;
  }
  (*elements)[*count] = element;
  if (field_names) {
    (*field_names)[*count] = field_name;
  }
  (*count)++;
  return 1;
}

static ASTNode *parser_parse_array_literal(Parser *parser,
                                           SourceLocation location) {
  ASTNode **elements = NULL;
  size_t count = 0;
  size_t capacity = 0;
  ASTNode *repeat_count = NULL;

  parser_advance(parser);

  if (parser->current_token.type != TOKEN_RBRACKET) {
    for (;;) {
      ASTNode *element = parser_parse_expression(parser);
      if (!element) {
        parser_free_aggregate_parts(elements, NULL, count);
        return NULL;
      }
      if (!parser_aggregate_push(&elements, NULL, &count, &capacity, element,
                                 NULL)) {
        ast_destroy_node(element);
        parser_free_aggregate_parts(elements, NULL, count);
        parser_set_error(parser, "Out of memory in array literal");
        return NULL;
      }

      if (parser->current_token.type == TOKEN_SEMICOLON) {
        if (count != 1) {
          parser_set_error(parser,
                           "Repeat count in an array literal must follow a "
                           "single element: write '[value; count]'");
          parser_free_aggregate_parts(elements, NULL, count);
          return NULL;
        }
        parser_advance(parser);
        repeat_count = parser_parse_expression(parser);
        if (!repeat_count) {
          parser_free_aggregate_parts(elements, NULL, count);
          return NULL;
        }
        break;
      }

      if (parser->current_token.type != TOKEN_COMMA) {
        break;
      }
      parser_advance(parser);
      if (parser->current_token.type == TOKEN_RBRACKET) {
        break;
      }
    }
  }

  if (!parser_expect(parser, TOKEN_RBRACKET)) {
    ast_destroy_node(repeat_count);
    parser_free_aggregate_parts(elements, NULL, count);
    return NULL;
  }

  ASTNode *node = ast_create_aggregate_literal(0, elements, NULL, count,
                                               repeat_count, location);
  if (!node) {
    ast_destroy_node(repeat_count);
    parser_free_aggregate_parts(elements, NULL, count);
    parser_set_error(parser, "Out of memory in array literal");
    return NULL;
  }
  return node;
}

static ASTNode *parser_parse_struct_literal(Parser *parser,
                                            SourceLocation location) {
  ASTNode **elements = NULL;
  char **field_names = NULL;
  size_t count = 0;
  size_t capacity = 0;

  parser_advance(parser);
  while (parser->current_token.type == TOKEN_NEWLINE) {
    parser_advance(parser);
  }

  if (parser->current_token.type != TOKEN_RBRACE) {
    for (;;) {
      if (!parser_is_identifier_like(parser->current_token.type)) {
        parser_set_error(parser,
                         "Expected a field name in the struct literal: write "
                         "'{ field: value, ... }'");
        parser_free_aggregate_parts(elements, field_names, count);
        return NULL;
      }
      char *field_name = strdup(parser->current_token.value);
      if (!field_name) {
        parser_set_error(parser, "Out of memory in struct literal");
        parser_free_aggregate_parts(elements, field_names, count);
        return NULL;
      }
      parser_advance(parser);
      if (!parser_expect(parser, TOKEN_COLON)) {
        free(field_name);
        parser_free_aggregate_parts(elements, field_names, count);
        return NULL;
      }

      ASTNode *element = parser_parse_expression(parser);
      if (!element) {
        free(field_name);
        parser_free_aggregate_parts(elements, field_names, count);
        return NULL;
      }
      if (!parser_aggregate_push(&elements, &field_names, &count, &capacity,
                                 element, field_name)) {
        ast_destroy_node(element);
        free(field_name);
        parser_free_aggregate_parts(elements, field_names, count);
        parser_set_error(parser, "Out of memory in struct literal");
        return NULL;
      }

      while (parser->current_token.type == TOKEN_NEWLINE) {
        parser_advance(parser);
      }
      if (parser->current_token.type != TOKEN_COMMA) {
        break;
      }
      parser_advance(parser);
      while (parser->current_token.type == TOKEN_NEWLINE) {
        parser_advance(parser);
      }
      if (parser->current_token.type == TOKEN_RBRACE) {
        break;
      }
    }
  }

  if (!parser_expect(parser, TOKEN_RBRACE)) {
    parser_free_aggregate_parts(elements, field_names, count);
    return NULL;
  }

  ASTNode *node =
      ast_create_aggregate_literal(1, elements, field_names, count, NULL,
                                   location);
  if (!node) {
    parser_free_aggregate_parts(elements, field_names, count);
    parser_set_error(parser, "Out of memory in struct literal");
    return NULL;
  }
  return node;
}

static void parser_describe_token(const Token *token, char *out, size_t cap) {
  switch (token->type) {
  case TOKEN_EOF:
    snprintf(out, cap, "the end of the file");
    return;
  case TOKEN_NEWLINE:
    snprintf(out, cap, "the end of the line");
    return;
  case TOKEN_STRING:
    snprintf(out, cap, "a string literal");
    return;
  case TOKEN_ERROR:
    snprintf(out, cap, "an invalid token");
    return;
  default:
    break;
  }
  if (token->value && token->value[0] != '\0') {
    snprintf(out, cap, "'%s'", token->value);
    return;
  }
  snprintf(out, cap, "%s", token_type_to_string(token->type));
}

static int parser_token_starts_statement(TokenType type) {
  switch (type) {
  case TOKEN_IF:
  case TOKEN_ELSE:
  case TOKEN_WHILE:
  case TOKEN_FOR:
  case TOKEN_RETURN:
  case TOKEN_BREAK:
  case TOKEN_CONTINUE:
  case TOKEN_SWITCH:
  case TOKEN_CASE:
  case TOKEN_DEFAULT:
  case TOKEN_VAR:
  case TOKEN_CONST:
  case TOKEN_FN:
  case TOKEN_FUNCTION:
  case TOKEN_STRUCT:
  case TOKEN_ENUM:
  case TOKEN_IMPORT:
  case TOKEN_EXPORT:
  case TOKEN_DEFER:
  case TOKEN_ERRDEFER:
    return 1;
  default:
    return 0;
  }
}

static void parser_label_expected_expression(Parser *parser) {
  char foreign_message[PARSER_ERROR_BUF_SIZE];
  char foreign_help[PARSER_ERROR_BUF_SIZE];
  if (!parser->error_reporter || parser->saw_lexical_error ||
      parser_foreign_hint(parser, foreign_message, sizeof(foreign_message),
                          foreign_help, sizeof(foreign_help)))
    return;
  error_reporter_set_last_label(parser->error_reporter,
                                "expected an expression here");
}

static void parser_error_expected_expression(Parser *parser) {
  char found[PARSER_PREV_TEXT_MAX + 24];
  parser_describe_token(&parser->current_token, found, sizeof(found));

  char after[PARSER_PREV_TEXT_MAX + 16];
  after[0] = '\0';
  switch (parser->previous_token_type) {
  case TOKEN_EQUALS:
  case TOKEN_PLUS:
  case TOKEN_MINUS:
  case TOKEN_MULTIPLY:
  case TOKEN_DIVIDE:
  case TOKEN_PERCENT:
  case TOKEN_AMPERSAND:
  case TOKEN_PIPE:
  case TOKEN_CARET:
  case TOKEN_LSHIFT:
  case TOKEN_RSHIFT:
  case TOKEN_AND_AND:
  case TOKEN_OR_OR:
  case TOKEN_EQUALS_EQUALS:
  case TOKEN_NOT_EQUALS:
  case TOKEN_LESS_THAN:
  case TOKEN_LESS_EQUALS:
  case TOKEN_GREATER_THAN:
  case TOKEN_GREATER_EQUALS:
  case TOKEN_NOT:
  case TOKEN_TILDE:
  case TOKEN_DOT_DOT:
  case TOKEN_COMMA:
  case TOKEN_LPAREN:
  case TOKEN_LBRACKET:
  case TOKEN_RETURN:
  case TOKEN_DISPATCH:
  case TOKEN_NEW:
    if (parser->previous_token_text[0] != '\0')
      snprintf(after, sizeof(after), " after '%s'",
               parser->previous_token_text);
    else
      snprintf(after, sizeof(after), " after %s",
               token_type_to_string(parser->previous_token_type));
    break;
  default:
    break;
  }

  char message[PARSER_ERROR_BUF_SIZE];
  snprintf(message, sizeof(message), "Expected an expression%s, found %s",
           after, found);

  char help[PARSER_ERROR_BUF_SIZE];
  const char *suggestion = NULL;
  TokenType found_type = parser->current_token.type;

  if (found_type == TOKEN_SEMICOLON || found_type == TOKEN_NEWLINE) {
    if (after[0] != '\0') {
      snprintf(help, sizeof(help), "write the value that belongs%s", after);
      suggestion = help;
    } else {
      suggestion = "the statement stops before it says anything; write a value";
    }
  } else if (found_type == TOKEN_EOF) {
    suggestion = "the file ends in the middle of an expression";
  } else if (found_type == TOKEN_RPAREN || found_type == TOKEN_RBRACKET ||
             found_type == TOKEN_RBRACE) {
    if (after[0] != '\0')
      snprintf(help, sizeof(help), "the value that belongs%s is missing", after);
    else
      snprintf(help, sizeof(help), "%s closes a group that holds no value",
               found);
    suggestion = help;
  } else if (found_type == TOKEN_COMMA) {
    suggestion = "an item is missing between the commas";
  } else if (found_type == TOKEN_EQUALS) {
    suggestion = "'=' assigns a value; to compare two values write '=='";
  } else if (parser_is_binary_operator(found_type)) {
    snprintf(help, sizeof(help), "'%s' needs a value on its left",
             parser->current_token.value ? parser->current_token.value : "?");
    suggestion = help;
  } else if (parser_token_starts_statement(found_type)) {
    snprintf(help, sizeof(help),
             "'%s' starts a statement and cannot stand in for a value",
             parser->current_token.value ? parser->current_token.value : "it");
    suggestion = help;
  }

  parser_set_error_with_suggestion(parser, message, suggestion);
  parser_label_expected_expression(parser);
}

static void parser_interp_patch_locations(ASTNode *node,
                                          SourceLocation location) {
  if (!node)
    return;
  node->location = location;
  for (size_t i = 0; i < node->child_count; i++) {
    parser_interp_patch_locations(node->children[i], location);
  }
}

static ASTNode *parser_interp_append(ASTNode *chain, ASTNode *part,
                                     SourceLocation location) {
  if (!chain)
    return part;
  ASTNode *joined = ast_create_binary_expression(chain, "+", part, location);
  if (!joined) {
    ast_destroy_node(chain);
    ast_destroy_node(part);
  }
  return joined;
}

static long parser_interp_spec_colon(const char *fragment) {
  int depth = 0;
  char quote = 0;
  long colon = -1;
  for (long i = 0; fragment[i]; i++) {
    char c = fragment[i];
    if (quote) {
      if (c == '\\' && fragment[i + 1]) {
        i++;
      } else if (c == quote) {
        quote = 0;
      }
      continue;
    }
    if (c == '"' || c == '\'') {
      quote = c;
    } else if (c == '(' || c == '[' || c == '{') {
      depth++;
    } else if (c == ')' || c == ']' || c == '}') {
      depth--;
    } else if (c == ':' && depth == 0) {
      colon = i;
    }
  }
  return colon;
}

static int parser_interp_parse_spec(const char *spec, long long *packed) {
  size_t at = 0;
  long long fill = 0;
  long long align = 0;
  long long zero = 0;
  long long width = 0;
  long long precision = -1;
  long long kind = 0;
  const char *aligns = "<>^";
  if (spec[0] && spec[1] && strchr(aligns, spec[1]) && spec[0] != '{' &&
      spec[0] != '}') {
    fill = (unsigned char)spec[0];
    align = strchr(aligns, spec[1]) - aligns + 1;
    at = 2;
  } else if (spec[0] && strchr(aligns, spec[0])) {
    align = strchr(aligns, spec[0]) - aligns + 1;
    at = 1;
  }
  if (spec[at] == '0') {
    zero = 1;
    at++;
  }
  while (spec[at] >= '0' && spec[at] <= '9') {
    width = width * 10 + (spec[at] - '0');
    if (width > 65535) {
      return 0;
    }
    at++;
  }
  if (spec[at] == '.') {
    at++;
    if (spec[at] < '0' || spec[at] > '9') {
      return 0;
    }
    precision = 0;
    while (spec[at] >= '0' && spec[at] <= '9') {
      precision = precision * 10 + (spec[at] - '0');
      if (precision > 65000) {
        return 0;
      }
      at++;
    }
  }
  if (spec[at]) {
    const char *kinds = "xXbof";
    const char *found = strchr(kinds, spec[at]);
    if (!found || spec[at + 1]) {
      return 0;
    }
    kind = found - kinds + 1;
    at++;
  }
  if (kind == 5) {
    kind = 0;
    if (precision < 0) {
      precision = 6;
    }
  }
  if (kind != 0 && precision >= 0) {
    return 0;
  }
  *packed = width | ((precision + 1) << 16) | (align << 32) | (zero << 34) |
            (kind << 36) | (fill << 40);
  return 1;
}

static ASTNode *parser_interp_parse_fragment(Parser *parser,
                                             const char *fragment,
                                             SourceLocation location) {
  Lexer *sub_lexer = lexer_create(fragment);
  Parser *sub_parser = sub_lexer ? parser_create(sub_lexer) : NULL;
  ASTNode *expr = sub_parser ? parser_parse_expression(sub_parser) : NULL;

  if (expr && sub_parser) {
    while (sub_parser->current_token.type == TOKEN_NEWLINE ||
           sub_parser->current_token.type == TOKEN_SEMICOLON) {
      parser_advance(sub_parser);
    }
    if (sub_parser->current_token.type != TOKEN_EOF) {
      ast_destroy_node(expr);
      expr = NULL;
    }
  }
  if (sub_parser && sub_parser->has_error && expr) {
    ast_destroy_node(expr);
    expr = NULL;
  }
  if (!expr) {
    char message[512];
    const char *detail =
        sub_parser && sub_parser->error_message ? sub_parser->error_message
                                                : "expected one expression";
    snprintf(message, sizeof(message),
             "Invalid expression in string interpolation '{%s}': %s", fragment,
             detail);
    parser_destroy(sub_parser);
    lexer_destroy(sub_lexer);
    parser_set_error(parser, message);
    return NULL;
  }
  parser_destroy(sub_parser);
  lexer_destroy(sub_lexer);
  parser_interp_patch_locations(expr, location);
  return expr;
}

static ASTNode *parser_parse_interpolated_string(Parser *parser,
                                                 const char *value,
                                                 size_t length,
                                                 SourceLocation location) {
  char *literal = malloc(length + 1);
  size_t literal_length = 0;
  ASTNode *chain = NULL;
  int has_expression_part = 0;
  size_t i = 0;

  if (!literal) {
    parser_set_error(parser, "Out of memory in string interpolation");
    return NULL;
  }

  while (i < length) {
    char c = value[i];
    if (c == '{' && i + 1 < length && value[i + 1] == '{') {
      literal[literal_length++] = '{';
      i += 2;
      continue;
    }
    if (c != '{') {
      literal[literal_length++] = c;
      i++;
      continue;
    }

    size_t start = ++i;
    i = lexer_interpolation_end(value, length, start);
    if (i >= length) {
      parser_set_error(parser,
                       "Unterminated '{' in string literal; write '{{' for a "
                       "literal brace");
      goto fail;
    }
    size_t expr_length = i - start;
    i++;
    if (expr_length == 0) {
      parser_set_error(parser, "Empty '{}' in string literal");
      goto fail;
    }

    if (literal_length > 0) {
      literal[literal_length] = '\0';
      ASTNode *part = ast_create_string_literal(literal, literal_length,
                                                location);
      if (!part)
        goto fail;
      chain = parser_interp_append(chain, part, location);
      if (!chain)
        goto fail;
      literal_length = 0;
    }

    char *fragment = malloc(expr_length + 1);
    if (!fragment) {
      parser_set_error(parser, "Out of memory in string interpolation");
      goto fail;
    }
    memcpy(fragment, value + start, expr_length);
    fragment[expr_length] = '\0';
    long colon = parser_interp_spec_colon(fragment);
    long long packed = 0;
    if (colon >= 0) {
      if (!parser_interp_parse_spec(fragment + colon + 1, &packed)) {
        char message[512];
        snprintf(message, sizeof(message),
                 "Bad format '%s' in '{%s}': write [[fill]align][0][width]"
                 "[.precision][x|X|b|o|f], as in {price:.2}, {id:08}, "
                 "{name:<12} or {mask:x}",
                 fragment + colon + 1, fragment);
        parser_set_error(parser, message);
        free(fragment);
        goto fail;
      }
      fragment[colon] = '\0';
    }
    ASTNode *expr = parser_interp_parse_fragment(parser, fragment, location);
    free(fragment);
    if (!expr)
      goto fail;

    ASTNode *argument[2];
    argument[0] = expr;
    argument[1] = colon >= 0 ? ast_create_number_literal(packed, location, 10)
                             : NULL;
    if (colon >= 0 && !argument[1]) {
      ast_destroy_node(expr);
      goto fail;
    }
    ASTNode *converted =
        colon >= 0
            ? ast_create_call_expression("__mtl_interp_fmt", argument, 2,
                                         location)
            : ast_create_call_expression("__mtl_interp", argument, 1,
                                         location);
    if (!converted) {
      ast_destroy_node(expr);
      goto fail;
    }
    has_expression_part = 1;
    chain = parser_interp_append(chain, converted, location);
    if (!chain)
      goto fail;
  }

  literal[literal_length] = '\0';
  if (!has_expression_part) {
    ASTNode *only = ast_create_string_literal(literal, literal_length,
                                              location);
    free(literal);
    return only;
  }
  if (literal_length > 0) {
    ASTNode *part = ast_create_string_literal(literal, literal_length,
                                              location);
    if (!part)
      goto fail;
    chain = parser_interp_append(chain, part, location);
    if (!chain)
      goto fail;
  }
  free(literal);
  return chain;

fail:
  if (!parser->has_error) {
    parser_set_error(parser, "Out of memory in string interpolation");
  }
  ast_destroy_node(chain);
  free(literal);
  return NULL;
}

static ASTNode *parser_parse_number_literal(Parser *parser, SourceLocation location) {
    char *value = parser->current_token.value;
    ASTNode *result;

    int has_radix_prefix =
        value[0] == '0' && (value[1] == 'x' || value[1] == 'X' ||
                            value[1] == 'b' || value[1] == 'B');
    int is_float_literal =
        strchr(value, '.') != NULL ||
        (!has_radix_prefix &&
         (strchr(value, 'e') != NULL || strchr(value, 'E') != NULL));

    if (is_float_literal) {
      double float_val = atof(value);
      result = ast_create_float_literal(float_val, location);
    } else {
      long long int_val = 0;
      unsigned char int_radix = 10;
      if (!parser_parse_integer_literal_string(parser, value, &int_val,
                                               &int_radix)) {
        return NULL;
      }
      result = ast_create_number_literal(int_val, location, int_radix);
      if (!result) {
        return NULL;
      }
      if (parser->current_token.lexeme.data &&
          parser->current_token.lexeme.length > 0 &&
          parser->current_token.lexeme.data[0] == '\'') {
        ((NumberLiteral *)result->data)->is_char = 1;
      }
    }

    parser_advance(parser);
    return result;
}

static ASTNode *parser_parse_import_str(Parser *parser,
                                        SourceLocation location) {
  parser_advance(parser);
  if (parser->current_token.type != TOKEN_STRING ||
      memchr(parser->current_token.value, '{',
             parser->current_token.lexeme.length)) {
    ASTNode *path = parser_parse_unary_expression(parser);
    return path ? ast_create_import_str_of(path, location) : NULL;
  }
  char *file_path = strdup(parser->current_token.value);
  parser_advance(parser);
  ASTNode *node = ast_create_import_str(file_path, location);
  free(file_path);
  return node;
}

ASTNode *parser_parse_primary_expression(Parser *parser) {
  if (!parser)
    return NULL;

  SourceLocation location = parser_current_location(parser);

  if (parser->current_token.type == TOKEN_IDENTIFIER &&
      parser->peek_token.type == TOKEN_COLON && !parser->in_case_label) {
    Token after_colon = lexer_peek_token(parser->lexer);
    TokenType after_type = after_colon.type;
    token_destroy(&after_colon);
    if (after_type == TOKEN_WHILE || after_type == TOKEN_FOR ||
        after_type == TOKEN_LBRACE) {
      char *label = strdup(parser->current_token.value);
      ASTNode *labeled = NULL;
      parser_advance(parser);
      parser_advance(parser);
      labeled = after_type == TOKEN_LBRACE
                    ? parser_parse_value_block(parser, label)
                    : parser_parse_loop_expression(parser, label);
      free(label);
      return labeled;
    }
  }

  if (parser_is_identifier_like(parser->current_token.type) ||
      parser_is_type_keyword(parser->current_token.type)) {
    ASTNode *result =
        ast_create_identifier(parser->current_token.value, location);
    parser_advance(parser);
    return result;
  }

  switch (parser->current_token.type) {
  case TOKEN_NUMBER:
    return parser_parse_number_literal(parser, location);

  case TOKEN_STRING: {
    ASTNode *result;
    size_t token_length = parser->current_token.lexeme.length;
    if (parser->current_token.value &&
        memchr(parser->current_token.value, '{', token_length)) {
      result = parser_parse_interpolated_string(
          parser, parser->current_token.value, token_length, location);
    } else {
      result = ast_create_string_literal(parser->current_token.value,
                                         token_length, location);
    }
    parser_advance(parser);
    return result;
  }
  case TOKEN_IMPORT_STR:
    return parser_parse_import_str(parser, location);
  case TOKEN_LPAREN: {
    parser_advance(parser);
    const char *saved_group = parser->group_context;
    parser->group_context = "grouped expression";
    ASTNode *expr = parser_parse_expression(parser);
    parser->group_context = "grouped expression";
    if (!parser_expect(parser, TOKEN_RPAREN)) {
      ast_destroy_node(expr);
      return NULL;
    }
    parser->group_context = saved_group;
    if (expr && expr->type == AST_BINARY_EXPRESSION && expr->data) {
      ((BinaryExpression *)expr->data)->parenthesized = 1;
    }
    return expr;
  }
  case TOKEN_LBRACKET:
    return parser_parse_array_literal(parser, location);
  case TOKEN_LBRACE:
    if (parser_brace_opens_aggregate(parser, 1)) {
      return parser_parse_struct_literal(parser, location);
    }
    return parser_parse_value_block(parser, NULL);
  case TOKEN_FN:
  case TOKEN_FUNCTION:
    return parser_parse_lambda_expression(parser);
  case TOKEN_MATCH:
    return parser_parse_match_expression(parser);
  case TOKEN_IF:
    return parser_parse_if_core(parser, 1);
  case TOKEN_SWITCH:
    return parser_parse_switch_core(parser, 1);
  case TOKEN_WHILE:
  case TOKEN_FOR:
    return parser_parse_loop_expression(parser, NULL);
  case TOKEN_THIS: {
    parser_advance(parser);
    return ast_create_identifier("this", location);
  }
  case TOKEN_NEW: {
    parser_advance(parser);
    if (!parser_is_identifier_like(parser->current_token.type) &&
        !parser_is_type_keyword(parser->current_token.type) &&
        parser->current_token.type != TOKEN_FN) {
      parser_set_error(parser, "Expected type name after 'new'");
      return NULL;
    }
    char *type_name = parser_parse_type_annotation_ex(parser, 0);
    ASTNode *new_expr = NULL;
    if (!type_name) {
      return NULL;
    }

    if (parser->current_token.type == TOKEN_LBRACKET) {
      ASTNode *count = NULL;
      parser_advance(parser);
      count = parser_parse_expression(parser);
      if (!count) {
        free(type_name);
        return NULL;
      }
      new_expr = ast_create_new_array_expression(type_name, count, location);
      free(type_name);
      if (!new_expr) {
        ast_destroy_node(count);
        return NULL;
      }
      while (parser->current_token.type == TOKEN_COMMA) {
        ASTNode *extent = NULL;
        parser_advance(parser);
        extent = parser_parse_expression(parser);
        if (!extent || !ast_new_expression_add_extent(new_expr, extent)) {
          ast_destroy_node(extent);
          ast_destroy_node(new_expr);
          return NULL;
        }
      }
      if (!parser_expect(parser, TOKEN_RBRACKET)) {
        ast_destroy_node(new_expr);
        return NULL;
      }
      return new_expr;
    }

    new_expr = ast_create_new_expression(type_name, location);
    free(type_name);
    return new_expr;
  }
  default:
    parser_error_expected_expression(parser);
    return NULL;
  }
}

static ParserSavedState parser_save_state(Parser *parser) {
  ParserSavedState state;
  state.lexer_position = parser->lexer->position;
  state.lexer_line = parser->lexer->line;
  state.lexer_column = parser->lexer->column;
  state.lexer_continuation_depth = parser->lexer->continuation_depth;
  state.current_token = token_clone(&parser->current_token);
  state.peek_token = token_clone(&parser->peek_token);
  state.has_error = parser->has_error;
  state.had_error = parser->had_error;
  state.error_count = parser->error_count;
  state.error_message =
      parser->error_message ? strdup(parser->error_message) : NULL;
  state.error_reporter = parser->error_reporter;
  return state;
}

static void parser_restore_state(Parser *parser,
                                 const ParserSavedState *state) {
  parser->lexer->position = state->lexer_position;
  parser->lexer->line = state->lexer_line;
  parser->lexer->column = state->lexer_column;
  parser->lexer->continuation_depth = state->lexer_continuation_depth;

  token_destroy(&parser->current_token);
  parser->current_token = token_clone(&state->current_token);
  token_destroy(&parser->peek_token);
  parser->peek_token = token_clone(&state->peek_token);

  parser->has_error = state->has_error;
  parser->had_error = state->had_error;
  parser->error_count = state->error_count;
  parser->error_reporter = state->error_reporter;
  free(parser->error_message);
  parser->error_message =
      state->error_message ? strdup(state->error_message) : NULL;
}

static void parser_discard_saved_state(ParserSavedState *state) {
  token_destroy(&state->current_token);
  token_destroy(&state->peek_token);
  free(state->error_message);
}

static int parser_type_wraps_group(const char *type_name) {
  size_t n = strlen(type_name);
  return type_name[0] == '(' && n > 0 &&
         (type_name[n - 1] == '*' || type_name[n - 1] == ']');
}

ASTNode *parser_parse_cast_expression(Parser *parser) {
  if (!parser || parser->current_token.type != TOKEN_LPAREN)
    return NULL;

  int grouped = parser->peek_token.type == TOKEN_LPAREN;
  if (!parser_is_type_keyword(parser->peek_token.type) &&
      !parser_is_identifier_like(parser->peek_token.type) &&
      parser->peek_token.type != TOKEN_FN && !grouped) {
    return NULL;
  }

  ParserSavedState saved = parser_save_state(parser);
  parser->error_message = NULL;
  parser->error_reporter = NULL;

  SourceLocation location = parser_current_location(parser);

  parser_advance(parser);

  int type_starts_with_keyword =
      parser_is_type_keyword(parser->current_token.type) ||
      parser_is_builtin_type_name(parser->current_token.value);

  char *type_name = parser_parse_type_annotation(parser);
  if (!type_name || parser->has_error ||
      parser->current_token.type != TOKEN_RPAREN ||
      (grouped && !parser_type_wraps_group(type_name))) {
    free(type_name);
    parser_restore_state(parser, &saved);
    parser_discard_saved_state(&saved);
    return NULL;
  }

  parser->error_reporter = saved.error_reporter;

  parser_advance(parser);

  int looks_like_type =
      type_starts_with_keyword || strpbrk(type_name, "*<(") != NULL;

  int is_binary = parser_is_binary_operator(parser->current_token.type);
  int is_unary = parser_is_unary_operator(parser->current_token.type);
  if (parser->current_token.type == TOKEN_RPAREN ||
      parser->current_token.type == TOKEN_COMMA ||
      parser->current_token.type == TOKEN_SEMICOLON ||
      parser->current_token.type == TOKEN_EOF ||
      parser->current_token.type == TOKEN_RBRACE ||
      parser->current_token.type == TOKEN_RBRACKET ||
      parser->current_token.type == TOKEN_COLON ||
      parser->current_token.type == TOKEN_ARROW ||
      parser->current_token.type == TOKEN_DOT ||
      (parser->current_token.type == TOKEN_LBRACKET && !looks_like_type) ||
      (parser->current_token.type == TOKEN_NEWLINE && !looks_like_type) ||
      (is_binary && !is_unary) ||
      (is_binary && is_unary && !looks_like_type)) {
    free(type_name);
    parser_restore_state(parser, &saved);
    parser_discard_saved_state(&saved);
    return NULL;
  }

  parser_discard_saved_state(&saved);
  parser->has_error = 0;
  free(parser->error_message);
  parser->error_message = NULL;

  ASTNode *operand = parser_parse_unary_expression(parser);
  if (!operand) {
    free(type_name);
    return NULL;
  }

  ASTNode *cast_expr = ast_create_cast_expression(type_name, operand, location);
  free(type_name);
  return cast_expr;
}

static int parser_try_parse_generic_call_type_args(Parser *parser,
                                                   char ***out_type_args,
                                                   size_t *out_type_arg_count,
                                                   int bare_ok);

static ASTNode *parser_parse_try_expression(Parser *parser);

static int parser_at_try(const Parser *parser) {
  return parser->current_token.type == TOKEN_IDENTIFIER &&
         parser->current_token.value &&
         strcmp(parser->current_token.value, "try") == 0 &&
         (parser_is_identifier_like(parser->peek_token.type) ||
          parser->peek_token.type == TOKEN_THIS ||
          parser->peek_token.type == TOKEN_MATCH);
}

ASTNode *parser_parse_unary_expression(Parser *parser) {
  if (!parser)
    return NULL;

  SourceLocation location = parser_current_location(parser);

  if (parser->expression_depth >= parser_max_depth) {
    parser_report_expression_too_deep(parser);
    return NULL;
  }

  if (parser->current_token.type == TOKEN_LPAREN) {
    parser->expression_depth++;
    ASTNode *cast = parser_parse_cast_expression(parser);
    parser->expression_depth--;
    if (cast) {
      return cast;
    }
  }

  if (parser_at_try(parser)) {
    parser->expression_depth++;
    ASTNode *attempt = parser_parse_try_expression(parser);
    parser->expression_depth--;
    return attempt;
  }

  if (parser_is_unary_operator(parser->current_token.type)) {
    const char *operator = parser->current_token.value;
    parser_advance(parser);

    parser->expression_depth++;
    ASTNode *operand = parser_parse_unary_expression(parser);
    parser->expression_depth--;
    if (!operand) {
      return NULL;
    }

    if (operator && strcmp(operator, "&") == 0 &&
        operand->type == AST_IDENTIFIER &&
        parser->current_token.type == TOKEN_LESS_THAN) {
      char **reference_type_args = NULL;
      size_t reference_type_arg_count = 0;
      if (parser_try_parse_generic_call_type_args(
              parser, &reference_type_args, &reference_type_arg_count, 1)) {
        Identifier *name = (Identifier *)operand->data;
        ASTNode *reference =
            ast_create_call_expression(name->name, NULL, 0, operand->location);
        if (reference && reference->data) {
          CallExpression *call = (CallExpression *)reference->data;
          call->type_args = reference_type_args;
          call->type_arg_count = reference_type_arg_count;
          call->is_function_reference = 1;
          ast_destroy_node(operand);
          operand = reference;
        } else {
          for (size_t i = 0; i < reference_type_arg_count; i++)
            free(reference_type_args[i]);
          free(reference_type_args);
        }
      }
    }

    return ast_create_unary_expression(operator, operand, location);
  }

  return parser_parse_postfix_expression(parser);
}

static int parser_try_parse_generic_call_type_args(Parser *parser,
                                                   char ***out_type_args,
                                                   size_t *out_type_arg_count,
                                                   int bare_ok) {
  *out_type_args = NULL;
  *out_type_arg_count = 0;

  if (parser->current_token.type != TOKEN_LESS_THAN)
    return 0;

  ParserSavedState saved = parser_save_state(parser);
  parser->error_message = NULL;
  parser->error_reporter = NULL;

  parser_advance(parser);

  char **type_args = NULL;
  size_t type_arg_count = 0;
  int success = 1;

  while (!parser_at_type_arg_close(parser) &&
         parser->current_token.type != TOKEN_EOF) {
    if (type_arg_count > 0) {
      if (parser->current_token.type != TOKEN_COMMA) {
        success = 0;
        break;
      }
      parser_advance(parser);
    }

    char *arg = parser_parse_type_argument(parser);
    if (!arg || parser->has_error) {
      free(arg);
      success = 0;
      break;
    }

    type_args = realloc(type_args, (type_arg_count + 1) * sizeof(char *));
    type_args[type_arg_count++] = arg;
  }

  if (success && parser_consume_type_arg_close(parser)) {
    if (bare_ok || parser->current_token.type == TOKEN_LPAREN) {
      *out_type_args = type_args;
      *out_type_arg_count = type_arg_count;
      parser->error_reporter = saved.error_reporter;
      parser_discard_saved_state(&saved);
      parser->has_error = 0;
      free(parser->error_message);
      parser->error_message = NULL;
      return 1;
    }
  }

  for (size_t i = 0; i < type_arg_count; i++)
    free(type_args[i]);
  free(type_args);

  parser_restore_state(parser, &saved);
  parser_discard_saved_state(&saved);

  return 0;
}

static const char *parser_gpu_index_intrinsic(const char *obj,
                                              const char *axis) {
  if (!obj || !axis || axis[0] == 0 || axis[1] != 0) {
    return NULL;
  }
  char a = axis[0];
  if (a != 'x' && a != 'y' && a != 'z') {
    return NULL;
  }
  const char *base = NULL;
  if (strcmp(obj, "thread") == 0) {
    base = "gpu_tid_";
  } else if (strcmp(obj, "block") == 0) {
    base = "gpu_ctaid_";
  } else if (strcmp(obj, "block_dim") == 0) {
    base = "gpu_ntid_";
  } else if (strcmp(obj, "grid_dim") == 0) {
    base = "gpu_nctaid_";
  } else {
    return NULL;
  }
  static char buf[24];
  snprintf(buf, sizeof(buf), "%s%c", base, a);
  return buf;
}

static int parser_device_member(Parser *parser, ASTNode *expr,
                                const char *member, SourceLocation location,
                                ASTNode **out) {
  const char *object;
  const char *index;
  *out = NULL;
  if (!(parser->gpu_mode || parser->in_kernel_body) ||
      expr->type != AST_IDENTIFIER || !expr->data) {
    return 1;
  }
  object = ((Identifier *)expr->data)->name;
  if (parser->in_kernel_body && parser->kernel_roles &&
      parser->kernel_roles->count && strcmp(object, "role") == 0) {
    const AstKernelRole *role = parser_find_kernel_role(parser, member);
    if (!role) {
      parser_set_role_error(parser, "This kernel declares no role '%s'",
                            member);
      return 0;
    }
    *out = parser_role_expression(parser, role, location);
    return *out != NULL;
  }
  index = parser_gpu_index_intrinsic(object, member);
  if (!index) {
    return 1;
  }
  *out = ast_create_call_expression(index, NULL, 0, location);
  if (!*out) {
    return 0;
  }
  ((CallExpression *)(*out)->data)->is_gpu_index = 1;
  return 1;
}

static int parser_call_names_arguments(ASTNode *expr) {
  static const char *const names[] = {"tensor_mma",
                                      "tensor_matmul",
                                      "tensor_epilogue",
                                      "tensor_scale_rows",
                                      "tensor_transfer_workgroup",
                                      "tile_load",
                                      "tile_store",
                                      "atomic_fetch_add",
                                      "atomic_fetch_sub",
                                      "atomic_fetch_min",
                                      "atomic_fetch_max",
                                      "atomic_fetch_and",
                                      "atomic_fetch_or",
                                      "atomic_fetch_xor",
                                      "atomic_load",
                                      "atomic_store",
                                      "atomic_exchange",
                                      "atomic_compare_exchange",
                                      "async_copy_workgroup"};
  for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
    if (parser_identifier_name_is(expr, names[i])) return 1;
  }
  return 0;
}

typedef struct {
  ASTNode **items;
  char **names;
  size_t count;
} ParsedArguments;

static void parser_free_argument_names(ParsedArguments *arguments) {
  for (size_t i = 0; arguments->names && i < arguments->count; i++) {
    free(arguments->names[i]);
  }
  free(arguments->names);
  arguments->names = NULL;
}

static void parser_free_arguments(ParsedArguments *arguments) {
  parser_free_argument_names(arguments);
  for (size_t i = 0; i < arguments->count; i++) {
    ast_destroy_node(arguments->items[i]);
  }
  free(arguments->items);
}

static void parser_free_type_args(char **type_args, size_t count) {
  for (size_t i = 0; i < count; i++) {
    free(type_args[i]);
  }
  free(type_args);
}

static void parser_push_argument(ParsedArguments *arguments, ASTNode *argument,
                                 char *name) {
  size_t count = arguments->count + 1;
  arguments->items = realloc(arguments->items, count * sizeof(ASTNode *));
  arguments->names = realloc(arguments->names, count * sizeof(char *));
  arguments->items[arguments->count] = argument;
  arguments->names[arguments->count] = name;
  arguments->count = count;
}

static int parser_another_argument_follows(Parser *parser) {
  if (parser->current_token.type == TOKEN_COMMA) {
    parser_advance(parser);
    return 1;
  }
  if (parser->current_token.type != TOKEN_RPAREN) {
    parser_set_error(parser, "Expected ',' or ')' in argument list");
  }
  return 0;
}

static ASTNode *parser_parse_argument(Parser *parser, int takes_names,
                                      char **name) {
  ASTNode *argument = NULL;
  *name = NULL;
  if (takes_names && parser->current_token.type == TOKEN_IDENTIFIER &&
      parser->peek_token.type == TOKEN_COLON) {
    *name = strdup(parser->current_token.value);
    parser_advance(parser);
    parser_advance(parser);
  }
  if (*name && parser->current_token.type == TOKEN_WORKGROUP) {
    argument =
        ast_create_identifier("workgroup", parser_current_location(parser));
    parser_advance(parser);
  } else {
    argument = parser_parse_expression(parser);
  }
  if (!argument) {
    free(*name);
    *name = NULL;
  }
  return argument;
}

static void parser_parse_value_arguments(Parser *parser, int takes_names,
                                         ParsedArguments *arguments) {
  const char *group = parser->group_context;
  if (parser->current_token.type == TOKEN_RPAREN) {
    return;
  }
  do {
    char *name = NULL;
    parser->group_context = group;
    ASTNode *argument = parser_parse_argument(parser, takes_names, &name);
    if (!argument) {
      return;
    }
    parser_push_argument(arguments, argument, name);
  } while (parser_another_argument_follows(parser));
}

static int parser_parse_typeof_argument(Parser *parser,
                                        ParsedArguments *arguments) {
  ParserSavedState saved = parser_save_state(parser);
  SourceLocation location = parser_current_location(parser);
  char *type_name;
  int is_type;
  parser->error_message = NULL;
  parser->error_reporter = NULL;

  type_name = parser_parse_type_annotation(parser);
  is_type = type_name && !parser->has_error &&
            parser->current_token.type == TOKEN_RPAREN &&
            (strchr(type_name, '*') || strchr(type_name, '['));

  parser->error_reporter = saved.error_reporter;
  if (!is_type) {
    parser_restore_state(parser, &saved);
  }
  parser_discard_saved_state(&saved);
  if (is_type) {
    ASTNode *argument = ast_create_identifier(type_name, location);
    if (argument) {
      parser_push_argument(arguments, argument, NULL);
    } else {
      parser_set_error(parser, "Out of memory parsing typeof");
    }
  }
  free(type_name);
  return is_type;
}

static int parser_parse_sizeof_argument(Parser *parser,
                                        ParsedArguments *arguments) {
  SourceLocation location = parser_current_location(parser);
  char *type_name = NULL;
  ASTNode *argument;
  if (parser->current_token.type != TOKEN_RPAREN) {
    type_name = parser_parse_type_annotation(parser);
  }
  if (!type_name) {
    if (!parser->has_error) {
      parser_set_error(parser, "Expected type name in sizeof");
    }
    return 0;
  }
  argument = ast_create_identifier(type_name, location);
  free(type_name);
  if (!argument) {
    return 0;
  }
  parser_push_argument(arguments, argument, NULL);
  if (parser->current_token.type == TOKEN_COMMA) {
    parser_set_error(parser, "sizeof expects exactly one type argument");
    return 0;
  }
  return 1;
}

static int parser_parse_call_arguments(Parser *parser, ASTNode *callee,
                                       int takes_names,
                                       ParsedArguments *arguments) {
  if (parser_identifier_name_is(callee, "sizeof")) {
    return parser_parse_sizeof_argument(parser, arguments);
  }
  if (parser_identifier_name_is(callee, "typeof") &&
      parser->current_token.type != TOKEN_RPAREN &&
      parser_parse_typeof_argument(parser, arguments)) {
    return arguments->count == 1;
  }
  parser_parse_value_arguments(parser, takes_names, arguments);
  return 1;
}

static ASTNode *parser_method_call_from(ASTNode *callee,
                                        const ParsedArguments *arguments,
                                        SourceLocation location) {
  MemberAccess *access = (MemberAccess *)callee->data;
  char *method_name = strdup(access->member);
  ASTNode *object = access->object;
  ASTNode *call;
  access->object = NULL;
  free(callee->children);
  callee->children = NULL;
  callee->child_count = 0;
  ast_destroy_node(callee);
  call = ast_create_method_call(object, method_name, arguments->items,
                                arguments->count, location);
  free(method_name);
  return call;
}

static ASTNode *parser_function_call_from(ASTNode *callee,
                                          const ParsedArguments *arguments,
                                          SourceLocation location) {
  char *name = strdup(((Identifier *)callee->data)->name);
  ASTNode *call;
  ast_destroy_node(callee);
  call = ast_create_call_expression(name, arguments->items, arguments->count,
                                    location);
  free(name);
  return call;
}

static int parser_is_qualified_callee(const ASTNode *expr) {
  const MemberAccess *access =
      expr->type == AST_MEMBER_ACCESS ? (const MemberAccess *)expr->data : NULL;
  return access && access->object && access->object->type == AST_IDENTIFIER;
}

static int parser_at_generic_call(Parser *parser, const ASTNode *expr,
                                  char ***type_args, size_t *type_arg_count) {
  return parser->current_token.type == TOKEN_LESS_THAN &&
         (expr->type == AST_IDENTIFIER || parser_is_qualified_callee(expr)) &&
         parser_try_parse_generic_call_type_args(parser, type_args,
                                                 type_arg_count, 0);
}

static ASTNode *parser_parse_generic_call(Parser *parser, ASTNode *callee,
                                          char **type_args,
                                          size_t type_arg_count,
                                          SourceLocation location) {
  ParsedArguments arguments = {0};
  const char *saved_group = parser->group_context;
  ASTNode *call;
  parser_advance(parser);
  parser->group_context = "argument list";
  parser_parse_value_arguments(parser, 0, &arguments);
  parser->group_context = "argument list";
  if (!parser_expect(parser, TOKEN_RPAREN)) {
    parser_free_arguments(&arguments);
    parser_free_type_args(type_args, type_arg_count);
    ast_destroy_node(callee);
    return NULL;
  }
  parser->group_context = saved_group;
  call = parser_is_qualified_callee(callee)
             ? parser_method_call_from(callee, &arguments, location)
             : parser_function_call_from(callee, &arguments, location);
  parser_free_argument_names(&arguments);
  if (call && call->data) {
    ((CallExpression *)call->data)->type_args = type_args;
    ((CallExpression *)call->data)->type_arg_count = type_arg_count;
  } else {
    parser_free_type_args(type_args, type_arg_count);
  }
  return call;
}

static ASTNode *parser_parse_call(Parser *parser, ASTNode *callee,
                                  SourceLocation location) {
  ParsedArguments arguments = {0};
  ASTNode *call;
  int takes_names = parser_call_names_arguments(callee);
  parser_advance(parser);
  if (!parser_parse_call_arguments(parser, callee, takes_names, &arguments)) {
    parser_free_arguments(&arguments);
    ast_destroy_node(callee);
    return NULL;
  }
  parser->group_context = "argument list";
  if (!parser_expect(parser, TOKEN_RPAREN)) {
    parser_free_arguments(&arguments);
    ast_destroy_node(callee);
    return NULL;
  }
  parser->group_context = NULL;

  if (callee->type == AST_MEMBER_ACCESS) {
    call = parser_method_call_from(callee, &arguments, location);
  } else if (callee->type == AST_IDENTIFIER) {
    call = parser_function_call_from(callee, &arguments, location);
    if (takes_names && call && call->data) {
      ((CallExpression *)call->data)->argument_names = arguments.names;
      arguments.names = NULL;
    }
  } else {
    call = ast_create_func_ptr_call(callee, arguments.items, arguments.count,
                                    location);
    free(arguments.items);
  }
  parser_free_argument_names(&arguments);
  return call;
}

static int parser_names_member(const Token *token) {
  return token->value &&
         (parser_is_identifier_like(token->type) ||
          parser_is_type_keyword(token->type) ||
          (token->type >= TOKEN_IMPORT && token->type <= TOKEN_BARRIER));
}

static char *parser_take_member_name(Parser *parser, const char *missing) {
  char *member;
  parser_advance(parser);
  if (!parser_names_member(&parser->current_token)) {
    parser_set_error(parser, missing);
    return NULL;
  }
  member = strdup(parser->current_token.value);
  parser_advance(parser);
  return member;
}

static ASTNode *parser_parse_dot(Parser *parser, ASTNode *expr,
                                 SourceLocation location) {
  ASTNode *device = NULL;
  ASTNode *access = NULL;
  char *member =
      parser_take_member_name(parser, "Expected member name after '.'");
  if (!member ||
      !parser_device_member(parser, expr, member, location, &device)) {
    free(member);
    ast_destroy_node(expr);
    return NULL;
  }
  if (device) {
    ast_destroy_node(expr);
    access = device;
  } else {
    access = ast_create_member_access(expr, member, location);
  }
  free(member);
  return access;
}

static ASTNode *parser_parse_arrow(Parser *parser, ASTNode *expr,
                                   SourceLocation location) {
  ASTNode *access = NULL;
  char *member =
      parser_take_member_name(parser, "Expected member name after '->'");
  ASTNode *deref =
      member ? ast_create_unary_expression("*", expr, location) : NULL;
  if (deref) {
    access = ast_create_member_access(deref, member, location);
  } else {
    ast_destroy_node(expr);
  }
  free(member);
  return access;
}

static ASTNode *parser_parse_index(Parser *parser, ASTNode *expr,
                                   SourceLocation location) {
  ASTNode *index;
  parser_advance(parser);
  index = parser_parse_expression(parser);
  if (!index || !parser_expect(parser, TOKEN_RBRACKET)) {
    ast_destroy_node(index);
    ast_destroy_node(expr);
    return NULL;
  }
  return ast_create_array_index_expression(expr, index, location);
}

ASTNode *parser_parse_postfix_expression(Parser *parser) {
  if (!parser)
    return NULL;

  ASTNode *expr = parser_parse_primary_expression(parser);
  if (!expr)
    return NULL;

  return parser_parse_postfix_from(parser, expr);
}

static ASTNode *parser_parse_postfix_from(Parser *parser, ASTNode *expr) {
  while (expr) {
    char **type_args = NULL;
    size_t type_arg_count = 0;
    parser_skip_chain_continuation(parser);
    SourceLocation location = parser_current_location(parser);
    if (parser_at_generic_call(parser, expr, &type_args, &type_arg_count)) {
      expr = parser_parse_generic_call(parser, expr, type_args, type_arg_count,
                                       location);
      continue;
    }
    switch (parser->current_token.type) {
    case TOKEN_LPAREN:
      expr = parser_parse_call(parser, expr, location);
      break;
    case TOKEN_DOT:
      expr = parser_parse_dot(parser, expr, location);
      break;
    case TOKEN_ARROW:
      expr = parser_parse_arrow(parser, expr, location);
      break;
    case TOKEN_LBRACKET:
      expr = parser_parse_index(parser, expr, location);
      break;
    default:
      return expr;
    }
  }
  return NULL;
}

ASTNode *parser_parse_binary_expression(Parser *parser, int min_precedence) {
  if (!parser)
    return NULL;

  ASTNode *left = parser_parse_unary_expression(parser);
  if (!left)
    return NULL;

  return parser_parse_binary_from(parser, left, min_precedence);
}

static ASTNode *parser_parse_binary_from(Parser *parser, ASTNode *left,
                                         int min_precedence) {
  int enclosing_depth = parser->expression_depth;

  for (;;) {
    while (parser->current_token.type == TOKEN_NEWLINE &&
           parser->peek_token.type == TOKEN_NEWLINE) {
      parser_advance(parser);
    }
    if (parser->current_token.type == TOKEN_NEWLINE &&
        parser_operator_opens_continuation_line(parser->peek_token.type) &&
        parser_get_operator_precedence(parser->peek_token.type) >=
            min_precedence) {
      parser_warn_joined_line(parser, left);
      parser_advance(parser);
    }
    if (!parser_is_binary_operator(parser->current_token.type)) {
      break;
    }
    SourceLocation location = parser_current_location(parser);
    int precedence = parser_get_operator_precedence(parser->current_token.type);
    if (precedence < min_precedence)
      break;

    if (parser->expression_depth >= parser_max_depth) {
      parser->expression_depth = enclosing_depth;
      ast_destroy_node(left);
      parser_report_expression_too_deep(parser);
      return NULL;
    }
    parser->expression_depth++;

    char *operator = strdup(parser->current_token.value);
    parser_advance(parser);

    while (parser->current_token.type == TOKEN_NEWLINE) {
      parser_advance(parser);
    }

    ASTNode *right = parser_parse_binary_expression(parser, precedence + 1);
    if (!right) {
      free(operator);
      ast_destroy_node(left);
      parser->expression_depth = enclosing_depth;
      return NULL;
    }

    left = ast_create_binary_expression(left, operator, right, location);
    free(operator);
  }

  parser->expression_depth = enclosing_depth;
  return left;
}

static int parser_parse_import_guard(Parser *parser, char **out_guard) {
  *out_guard = NULL;
  if (parser->current_token.type != TOKEN_IF) {
    return 1;
  }
  parser_advance(parser);
  if (!parser_is_identifier_like(parser->current_token.type) ||
      !parser->current_token.value) {
    parser_set_error(parser,
                     "Expected platform name after 'if' in import guard");
    return 0;
  }
  const char *name = parser->current_token.value;
  if (strcmp(name, "windows") != 0 && strcmp(name, "linux") != 0 &&
      strcmp(name, "macos") != 0 && strcmp(name, "posix") != 0 &&
      strcmp(name, "x86_64") != 0 && strcmp(name, "aarch64") != 0 &&
      strcmp(name, "riscv64") != 0 && strcmp(name, "riscv32") != 0) {
    parser_set_error(parser, "Import guard must be 'windows', 'linux', "
                             "'macos', 'posix', 'x86_64', 'aarch64', "
                             "'riscv64' or 'riscv32'");
    return 0;
  }
  *out_guard = strdup(name);
  parser_advance(parser);
  if (!*out_guard) {
    parser_set_error(parser, "Out of memory parsing import guard");
    return 0;
  }
  return 1;
}

ASTNode *parser_parse_import_declaration(Parser *parser) {
  if (!parser)
    return NULL;

  SourceLocation location = parser_current_location(parser);
  parser_advance(parser);

  if (parser->current_token.type == TOKEN_LBRACE) {
    parser_advance(parser);

    char **selected = NULL;
    size_t selected_count = 0;
    size_t selected_capacity = 0;

    while (parser->current_token.type != TOKEN_RBRACE &&
           parser->current_token.type != TOKEN_EOF) {
      if (!parser_is_identifier_like(parser->current_token.type)) {
        parser_set_error(parser, "Expected identifier in import list");
        for (size_t i = 0; i < selected_count; i++) free(selected[i]);
        free(selected);
        return NULL;
      }

      if (selected_count >= selected_capacity) {
        size_t new_cap = selected_capacity == 0 ? 8 : selected_capacity * 2;
        char **grown = realloc(selected, new_cap * sizeof(char *));
        if (!grown) {
          for (size_t i = 0; i < selected_count; i++) free(selected[i]);
          free(selected);
          parser_set_error(parser, "Out of memory parsing import list");
          return NULL;
        }
        selected = grown;
        selected_capacity = new_cap;
      }

      selected[selected_count++] = strdup(parser->current_token.value);
      parser_advance(parser);

      if (parser->current_token.type == TOKEN_COMMA) {
        parser_advance(parser);
      } else {
        break;
      }
    }

    if (parser->current_token.type != TOKEN_RBRACE) {
      parser_set_error(parser, "Expected '}' after import list");
      for (size_t i = 0; i < selected_count; i++) free(selected[i]);
      free(selected);
      return NULL;
    }
    parser_advance(parser);

    if (!parser_is_identifier_like(parser->current_token.type) ||
        !parser->current_token.value ||
        strcmp(parser->current_token.value, "from") != 0) {
      parser_set_error(parser, "Expected 'from' after import list");
      for (size_t i = 0; i < selected_count; i++) free(selected[i]);
      free(selected);
      return NULL;
    }
    parser_advance(parser);

    if (parser->current_token.type != TOKEN_STRING) {
      parser_set_error(parser, "Expected string literal after 'from'");
      for (size_t i = 0; i < selected_count; i++) free(selected[i]);
      free(selected);
      return NULL;
    }

    char *module_name = strdup(parser->current_token.value);
    parser_advance(parser);

    char *guard = NULL;
    if (!parser_parse_import_guard(parser, &guard)) {
      free(module_name);
      for (size_t i = 0; i < selected_count; i++) free(selected[i]);
      free(selected);
      return NULL;
    }

    if (!parser_expect_statement_end(parser)) {
      free(guard);
      free(module_name);
      for (size_t i = 0; i < selected_count; i++) free(selected[i]);
      free(selected);
      return NULL;
    }

    ASTNode *node = ast_create_import_declaration(
        module_name, NULL, (const char **)selected, selected_count, location);
    if (node && node->data && guard) {
      ((ImportDeclaration *)node->data)->platform_guard = guard;
    } else {
      free(guard);
    }
    free(module_name);
    for (size_t i = 0; i < selected_count; i++) free(selected[i]);
    free(selected);
    return node;
  }

  if (parser->current_token.type != TOKEN_STRING) {
    parser_set_error(parser, "Expected string literal after 'import'");
    return NULL;
  }

  char *module_name = strdup(parser->current_token.value);
  char *namespace_alias = NULL;
  parser_advance(parser);

  if (parser_is_identifier_like(parser->current_token.type) &&
      parser->current_token.value &&
      strcmp(parser->current_token.value, "as") == 0) {
    parser_advance(parser);
    if (!parser_is_identifier_like(parser->current_token.type)) {
      free(module_name);
      parser_set_error(parser, "Expected namespace alias after 'as'");
      return NULL;
    }
    namespace_alias = strdup(parser->current_token.value);
    parser_advance(parser);
  }

  char *guard = NULL;
  if (!parser_parse_import_guard(parser, &guard)) {
    free(module_name);
    free(namespace_alias);
    return NULL;
  }

  if (!parser_expect_statement_end(parser)) {
    free(guard);
    free(module_name);
    free(namespace_alias);
    return NULL;
  }

  ASTNode *node =
      ast_create_import_declaration(module_name, namespace_alias, NULL, 0, location);
  if (node && node->data && guard) {
    ((ImportDeclaration *)node->data)->platform_guard = guard;
  } else {
    free(guard);
  }
  free(module_name);
  free(namespace_alias);

  return node;
}

static ASTNode *parser_parse_extern_var_declaration(Parser *parser) {
  if (!parser) {
    return NULL;
  }

  SourceLocation location = parser_current_location(parser);
  if (!parser_expect(parser, TOKEN_VAR)) {
    return NULL;
  }

  if (!parser_is_identifier_like(parser->current_token.type)) {
    parser_set_error(parser, "Expected variable name after 'extern var'");
    return NULL;
  }

  char *var_name = strdup(parser->current_token.value);
  parser_advance(parser);
  if (!var_name) {
    parser_set_error(parser, "Memory allocation failed");
    return NULL;
  }

  if (parser->current_token.type != TOKEN_COLON) {
    parser_set_error(parser,
                     "Extern variable declarations require an explicit type");
    free(var_name);
    return NULL;
  }
  parser_advance(parser);

  char *type_name = parser_parse_type_annotation(parser);
  if (!type_name) {
    free(var_name);
    parser_set_error(parser, "Extern variable declarations require a type");
    return NULL;
  }

  char *link_name = NULL;
  if (parser->current_token.type == TOKEN_EQUALS) {
    parser_advance(parser);
    if (parser->current_token.type != TOKEN_STRING) {
      parser_set_error(
          parser,
          "Extern variable declarations cannot have an initializer; expected "
          "string literal link name after '='");
      free(var_name);
      free(type_name);
      return NULL;
    }
    link_name = strdup(parser->current_token.value);
    parser_advance(parser);
    if (!link_name) {
      parser_set_error(parser, "Memory allocation failed for link name");
      free(var_name);
      free(type_name);
      return NULL;
    }
  }

  if (!parser_expect_statement_end(parser)) {
    free(var_name);
    free(type_name);
    free(link_name);
    return NULL;
  }

  ASTNode *var_decl =
      ast_create_var_declaration(var_name, type_name, NULL, location);
  free(var_name);
  free(type_name);
  if (!var_decl || !var_decl->data) {
    free(link_name);
    return var_decl;
  }

  VarDeclaration *var_data = (VarDeclaration *)var_decl->data;
  var_data->is_extern = 1;
  if (link_name) {
    var_data->link_name = strdup(link_name);
    if (!var_data->link_name) {
      free(link_name);
      ast_destroy_node(var_decl);
      parser_set_error(parser, "Memory allocation failed for link name");
      return NULL;
    }
  }
  free(link_name);

  return var_decl;
}

static int parser_brace_holds_bare_list(const Parser *parser) {
  const Token *open = &parser->current_token;
  if (open->type != TOKEN_LBRACE || !open->lexeme.data)
    return 0;
  int depth = 0;
  int commas = 0;
  int in_string = 0;
  for (const char *at = open->lexeme.data; *at; at++) {
    char c = *at;
    if (in_string) {
      if (c == '\\' && at[1])
        at++;
      else if (c == '"')
        in_string = 0;
      continue;
    }
    if (c == '"') {
      in_string = 1;
    } else if (c == '{' || c == '(' || c == '[') {
      depth++;
    } else if (c == '}' || c == ')' || c == ']') {
      if (--depth == 0)
        return commas > 0;
    } else if (depth == 1 && (c == ':' || c == ';')) {
      return 0;
    } else if (depth == 1 && c == ',') {
      commas++;
    }
  }
  return 0;
}

ASTNode *parser_parse_var_declaration(Parser *parser) {
  if (!parser)
    return NULL;

  SourceLocation location = parser_current_location(parser);
  AstAddressSpace address_space = AST_ADDRESS_SPACE_DEFAULT;
  if (parser->current_token.type == TOKEN_WORKGROUP ||
      parser->current_token.type == TOKEN_PRIVATE) {
    address_space = parser->current_token.type == TOKEN_WORKGROUP
                        ? AST_ADDRESS_SPACE_WORKGROUP
                        : AST_ADDRESS_SPACE_PRIVATE;
    parser_advance(parser);
    if (parser->current_token.type != TOKEN_VAR) {
      parser_set_error(parser,
                       "Expected 'var' after GPU address-space qualifier");
      return NULL;
    }
  }
  int is_const = (parser->current_token.type == TOKEN_CONST);
  if (is_const) {
    parser_advance(parser);
  } else if (!parser_expect(parser, TOKEN_VAR)) {
    return NULL;
  }

  char *var_name = NULL;
  ASTNode *composed_name = NULL;
  if (!parser_parse_declaration_name(parser,
                                     is_const
                                         ? "Expected identifier after 'const'"
                                         : "Expected identifier after 'var'",
                                     &var_name, &composed_name)) {
    return NULL;
  }

  char *type_name = NULL;
  ASTNode *initializer = NULL;

  if (parser->current_token.type == TOKEN_COLON) {
    parser_advance(parser);

    type_name = parser_parse_type_annotation(parser);
    if (!type_name) {
      if (!parser->has_error) {
        parser_set_error(parser, "Expected type after ':'");
      }
      free(var_name);
      return NULL;
    }
  }

  if (parser->current_token.type == TOKEN_EQUALS) {
    parser_advance(parser);

    if (type_name && strchr(type_name, '[') &&
        parser_brace_holds_bare_list(parser)) {
      parser_set_error_with_suggestion(
          parser, "An array literal uses square brackets",
          "write the elements in brackets: `[1, 2, 3]`; braces hold a "
          "struct's named fields");
      if (parser->error_reporter)
        error_reporter_set_last_label(parser->error_reporter,
                                      "C-style array initializer");
      int open = parser->brace_depth;
      parser_advance(parser);
      while (parser->current_token.type != TOKEN_EOF &&
             parser->brace_depth > open) {
        parser_advance(parser);
      }
      if (parser->current_token.type == TOKEN_SEMICOLON) {
        parser_advance(parser);
      }
      free(var_name);
      free(type_name);
      return NULL;
    }
    initializer = parser_parse_expression(parser);
    if (!initializer) {
      free(var_name);
      free(type_name);
      return NULL;
    }
  }

  if (is_const && !initializer) {
    parser_set_error(parser, "Constant declaration requires an initializer");
    free(var_name);
    free(type_name);
    return NULL;
  }

  if (!type_name && !initializer) {
    parser_set_error(parser, "Variable declaration must have either a type "
                             "annotation or an initializer");
    free(var_name);
    return NULL;
  }

  parser_expect_statement_end(parser);

  ast_widen_literal_arithmetic(type_name, initializer);
  ASTNode *var_decl =
      ast_create_var_declaration(var_name, type_name, initializer, location);
  if (var_decl && var_decl->data) {
    VarDeclaration *data = (VarDeclaration *)var_decl->data;
    data->is_const = is_const;
    data->address_space = address_space;
    data->composed_name = composed_name;
    parser_release_composed_name(parser, composed_name);
    composed_name = NULL;
  }
  parser_release_composed_name(parser, composed_name);
  ast_destroy_node(composed_name);

  free(var_name);
  free(type_name);

  return var_decl;
}

ASTNode *parser_parse_barrier_statement(Parser *parser) {
  if (!parser || parser->current_token.type != TOKEN_BARRIER) return NULL;
  SourceLocation location = parser_current_location(parser);
  unsigned regions = 0;
  AstMemoryOrder order = AST_MEMORY_ORDER_SEQ_CST;
  int saw_order = 0;
  int subgroup = 0;
  const AstKernelRole *role = NULL;
  parser_advance(parser);
  if (!parser_expect(parser, TOKEN_LPAREN)) return NULL;
  while (parser->current_token.type != TOKEN_RPAREN &&
         parser->current_token.type != TOKEN_EOF) {
    const char *item = parser->current_token.value;
    if (!item) {
      parser_set_error(parser, "Expected barrier memory region or order");
      return NULL;
    }
    unsigned region = 0;
    AstMemoryOrder parsed_order = AST_MEMORY_ORDER_SEQ_CST;
    int is_order = 0;
    if (strcmp(item, "role") == 0 && parser->peek_token.type == TOKEN_COLON) {
      if (role || subgroup) {
        parser_set_error(parser, "Duplicate barrier execution scope");
        return NULL;
      }
      parser_advance(parser);
      parser_advance(parser);
      role = parser->current_token.value
                 ? parser_find_kernel_role(parser, parser->current_token.value)
                 : NULL;
      if (!role) {
        parser_set_role_error(parser, "This kernel declares no role '%s'",
                              parser->current_token.value
                                  ? parser->current_token.value
                                  : "");
        return NULL;
      }
      parser_advance(parser);
      if (parser->current_token.type == TOKEN_COMMA) {
        parser_advance(parser);
        if (parser->current_token.type == TOKEN_RPAREN) {
          parser_set_error(parser, "Trailing comma in barrier contract");
          return NULL;
        }
      } else if (parser->current_token.type != TOKEN_RPAREN) {
        parser_set_error(parser, "Expected ',' or ')' in barrier contract");
        return NULL;
      }
      continue;
    }
    if (strcmp(item, "subgroup") == 0) {
      if (subgroup || role) {
        parser_set_error(parser, "Duplicate barrier execution scope");
        return NULL;
      }
      subgroup = 1;
      parser_advance(parser);
      if (parser->current_token.type == TOKEN_COMMA) {
        parser_advance(parser);
        if (parser->current_token.type == TOKEN_RPAREN) {
          parser_set_error(parser, "Trailing comma in barrier contract");
          return NULL;
        }
      } else if (parser->current_token.type != TOKEN_RPAREN) {
        parser_set_error(parser, "Expected ',' or ')' in barrier contract");
        return NULL;
      }
      continue;
    }
    if (strcmp(item, "workgroup") == 0) {
      region = AST_MEMORY_REGION_WORKGROUP;
    } else if (strcmp(item, "global") == 0) {
      region = AST_MEMORY_REGION_GLOBAL;
    } else if (strcmp(item, "acquire") == 0) {
      parsed_order = AST_MEMORY_ORDER_ACQUIRE;
      is_order = 1;
    } else if (strcmp(item, "release") == 0) {
      parsed_order = AST_MEMORY_ORDER_RELEASE;
      is_order = 1;
    } else if (strcmp(item, "acq_rel") == 0) {
      parsed_order = AST_MEMORY_ORDER_ACQ_REL;
      is_order = 1;
    } else if (strcmp(item, "seq_cst") == 0) {
      parsed_order = AST_MEMORY_ORDER_SEQ_CST;
      is_order = 1;
    } else {
      parser_set_error(parser,
                       "Barrier arguments are the subgroup execution scope, "
                       "workgroup/global memory regions, or "
                       "acquire/release/acq_rel/seq_cst orders");
      return NULL;
    }
    if (is_order) {
      if (saw_order) {
        parser_set_error(parser, "Barrier accepts exactly one memory order");
        return NULL;
      }
      saw_order = 1;
      order = parsed_order;
    } else {
      if (regions & region) {
        parser_set_error(parser, "Duplicate barrier memory region");
        return NULL;
      }
      regions |= region;
    }
    parser_advance(parser);
    if (parser->current_token.type == TOKEN_COMMA) {
      parser_advance(parser);
      if (parser->current_token.type == TOKEN_RPAREN) {
        parser_set_error(parser, "Trailing comma in barrier contract");
        return NULL;
      }
    } else if (parser->current_token.type != TOKEN_RPAREN) {
      parser_set_error(parser, "Expected ',' or ')' in barrier contract");
      return NULL;
    }
  }
  if (!parser_expect(parser, TOKEN_RPAREN)) return NULL;
  if (regions == 0) regions = AST_MEMORY_REGION_WORKGROUP;
  parser_expect_statement_end(parser);
  ASTNode *node = ast_create_barrier_statement(regions, order, location);
  if (node && node->data) {
    BarrierStatement *barrier = (BarrierStatement *)node->data;
    barrier->subgroup = subgroup;
    if (role) {
      barrier->role_first = role->first;
      barrier->role_size = role->size;
      barrier->role_instances = role->instances;
      barrier->role_id = role->barrier_id;
    }
  }
  return node;
}

static int parser_parse_parameter_list(Parser *parser, char ***out_names,
                                       char ***out_types,
                                       size_t *out_count) {
  char **param_names = NULL;
  char **param_types = NULL;
  size_t param_count = 0;
  parser->group_context = "parameter list";
  parser->params_c_variadic = 0;

  if (parser->current_token.type != TOKEN_RPAREN) {
    do {
      if (parser->current_token.type == TOKEN_DOT_DOT && param_count > 0) {
        parser_advance(parser);
        parser->params_c_variadic = 1;
        if (parser->current_token.type != TOKEN_RPAREN) {
          parser_set_error(parser, "'..' ends a parameter list: it stands for the C variadic arguments");
          goto fail;
        }
        break;
      }
      if (!parser_is_identifier_like(parser->current_token.type)) {
        if (parser->current_token.type == TOKEN_RPAREN && param_count > 0) {
          parser_set_error_with_suggestion(
              parser, "Expected a parameter name, found ')'",
              "the parameter list ends with a ','; remove it");
        } else if (parser_is_type_keyword(parser->current_token.type) &&
                   parser->peek_token.type == TOKEN_IDENTIFIER &&
                   parser->current_token.value && parser->peek_token.value) {
          char help[PARSER_ERROR_BUF_SIZE];
          snprintf(help, sizeof(help),
                   "the name comes first, then a colon and the type: `%s: %s`",
                   parser->peek_token.value, parser->current_token.value);
          parser_set_error_with_suggestion(
              parser, "Expected a parameter name before its type", help);
        } else {
          parser_set_error(parser, "Expected a parameter name");
        }
        goto fail;
      }

      param_names = realloc(param_names, (param_count + 1) * sizeof(char *));
      param_types = realloc(param_types, (param_count + 1) * sizeof(char *));

      param_names[param_count] = strdup(parser->current_token.value);
      parser_advance(parser);

      if (parser->current_token.type != TOKEN_COLON &&
          (parser->current_token.type == TOKEN_IDENTIFIER ||
           parser_is_type_keyword(parser->current_token.type)) &&
          parser->current_token.value) {
        char help[PARSER_ERROR_BUF_SIZE];
        const char *first = param_names[param_count];
        const char *second = parser->current_token.value;
        int first_is_type = parser_mettle_type_for(first) != first ||
                            (first[0] >= 'A' && first[0] <= 'Z');
        int second_is_type = parser_mettle_type_for(second) != second ||
                             parser_is_type_keyword(parser->current_token.type);
        int c_order = first_is_type && !second_is_type;
        const char *name =
            c_order ? parser->current_token.value : param_names[param_count];
        const char *type =
            c_order ? parser_mettle_type_for(param_names[param_count])
                    : parser_mettle_type_for(parser->current_token.value);
        snprintf(help, sizeof(help),
                 "a parameter is its name, a colon, then its type: `%s: %s`",
                 name, type);
        parser_set_error_with_suggestion(
            parser, "Expected ':' between the parameter name and its type",
            help);
        free(param_names[param_count]);
        goto fail;
      }
      if (!parser_expect(parser, TOKEN_COLON)) {
        free(param_names[param_count]);
        goto fail;
      }

      if (parser->current_token.type == TOKEN_DOT_DOT) {
        parser_advance(parser);
        param_types[param_count] = strdup("uint64[..]");
        param_count++;
        parser->params_c_variadic = 1;
        if (parser->current_token.type != TOKEN_RPAREN) {
          parser_set_error(parser, "'name: ..' ends a parameter list: it gathers the C variadic arguments");
          goto fail;
        }
        break;
      }

      param_types[param_count] = parser_parse_type_annotation(parser);
      if (!param_types[param_count]) {
        if (!parser->has_error) {
          parser_set_error(parser, "Expected parameter type");
        }
        free(param_names[param_count]);
        goto fail;
      }
      param_count++;

      if (parser->current_token.type == TOKEN_COMMA) {
        parser_advance(parser);
      } else if (parser->current_token.type == TOKEN_RPAREN) {
        break;
      } else {
        parser_set_error(parser, "Expected ',' or ')' in parameter list");
        goto fail;
      }
    } while (1);
  }

  *out_names = param_names;
  *out_types = param_types;
  *out_count = param_count;
  parser->group_context = NULL;
  return 1;

fail:
  for (size_t i = 0; i < param_count; i++) {
    free(param_names[i]);
    free(param_types[i]);
  }
  free(param_names);
  free(param_types);
  parser->group_context = NULL;
  return 0;
}

static const AstKernelRole *parser_find_kernel_role(Parser *parser,
                                                    const char *name) {
  const AstKernelRoles *roles = parser->kernel_roles;
  for (int i = 0; roles && name && i < roles->count; i++) {
    if (strcmp(roles->roles[i].name, name) == 0) return &roles->roles[i];
  }
  return NULL;
}

static ASTNode *parser_role_subgroup_offset(const AstKernelRole *role,
                                            SourceLocation location) {
  ASTNode *thread = ast_create_call_expression("gpu_tid_x", NULL, 0, location);
  ASTNode *warp;
  ASTNode *index;
  if (!thread) return NULL;
  ((CallExpression *)thread->data)->is_gpu_index = 1;
  warp = ast_create_binary_expression(
      thread, ">>", ast_create_number_literal(5, location, 10), location);
  index = warp ? ast_create_cast_expression("uint32", warp, location) : NULL;
  if (!index) return NULL;
  return ast_create_binary_expression(
      index, "-",
      ast_create_cast_expression(
          "uint32", ast_create_number_literal(role->first, location, 10),
          location),
      location);
}

static ASTNode *parser_role_expression(Parser *parser, const AstKernelRole *role,
                                       SourceLocation location) {
  ASTNode *offset = parser_role_subgroup_offset(role, location);
  const char *part = NULL;
  if (!offset) return NULL;
  if (parser->current_token.type == TOKEN_DOT &&
      parser->peek_token.value &&
      (strcmp(parser->peek_token.value, "instance") == 0 ||
       strcmp(parser->peek_token.value, "subgroup") == 0)) {
    parser_advance(parser);
    part = strcmp(parser->current_token.value, "instance") == 0 ? "/" : "%";
    parser_advance(parser);
    return ast_create_binary_expression(
        offset, part,
        ast_create_cast_expression(
            "uint32", ast_create_number_literal(role->size, location, 10),
            location),
        location);
  }
  {
    ASTNode *inside = ast_create_binary_expression(
        offset, "<",
        ast_create_cast_expression(
            "uint32",
            ast_create_number_literal((long long)role->size * role->instances,
                                      location, 10),
            location),
        location);
    ASTNode *call;
    if (!inside) return NULL;
    call = ast_create_call_expression("gpu_role_test", &inside, 1, location);
    if (!call) {
      ast_destroy_node(inside);
      return NULL;
    }
    ((CallExpression *)call->data)->is_role_test = 1;
    return call;
  }
}

static int parser_parse_kernel_roles(Parser *parser, AstKernelRoles *roles) {
  int next_subgroup = 0;
  int next_barrier = 1;
  if (!parser_expect(parser, TOKEN_EQUALS) ||
      !parser_expect(parser, TOKEN_LPAREN)) {
    return 0;
  }
  while (parser->current_token.type != TOKEN_RPAREN) {
    AstKernelRole *role;
    long long value;
    if (roles->count) {
      if (!parser_expect(parser, TOKEN_COMMA)) return 0;
    }
    if (parser->current_token.type != TOKEN_IDENTIFIER ||
        !parser->current_token.value) {
      parser_set_error(parser,
                       "Expected a role name (roles = (compute: 8, loader: 1))");
      return 0;
    }
    if (roles->count >= AST_KERNEL_ROLES_MAX) {
      parser_set_error(parser, "A kernel has at most 8 roles");
      return 0;
    }
    if (strlen(parser->current_token.value) >= sizeof(roles->roles[0].name)) {
      parser_set_error(parser, "A role name is at most 31 characters");
      return 0;
    }
    for (int i = 0; i < roles->count; i++) {
      if (strcmp(roles->roles[i].name, parser->current_token.value) == 0) {
        parser_set_role_error(parser, "Role '%s' is declared twice",
                              roles->roles[i].name);
        return 0;
      }
    }
    role = &roles->roles[roles->count];
    memset(role, 0, sizeof(*role));
    strcpy(role->name, parser->current_token.value);
    role->instances = 1;
    parser_advance(parser);
    if (parser->current_token.type == TOKEN_LBRACKET) {
      parser_advance(parser);
      if (parser->current_token.type != TOKEN_NUMBER) {
        parser_set_role_error(
            parser, "Expected how many groups role '%s' has (pair[4]: 2)",
            role->name);
        return 0;
      }
      value = strtoll(parser->current_token.value, NULL, 0);
      if (value < 1 || value > AST_KERNEL_ROLE_BARRIERS_MAX) {
        parser_set_role_error(parser, "Role '%s' has between 1 and 15 groups",
                              role->name);
        return 0;
      }
      role->instances = (int)value;
      parser_advance(parser);
      if (!parser_expect(parser, TOKEN_RBRACKET)) return 0;
    }
    if (!parser_expect(parser, TOKEN_COLON)) return 0;
    if (parser->current_token.type != TOKEN_NUMBER) {
      parser_set_role_error(
          parser, "Expected how many subgroups role '%s' takes", role->name);
      return 0;
    }
    value = strtoll(parser->current_token.value, NULL, 0);
    if (value < 1 || value > 32) {
      parser_set_role_error(parser,
                            "Role '%s' takes between 1 and 32 subgroups",
                            role->name);
      return 0;
    }
    role->size = (int)value;
    role->first = next_subgroup;
    role->barrier_id = next_barrier;
    next_subgroup += role->size * role->instances;
    next_barrier += role->instances;
    if (next_barrier > AST_KERNEL_ROLE_BARRIERS_MAX + 1) {
      parser_set_error(parser,
                       "A kernel's roles have at most 15 groups between them, "
                       "one barrier each");
      return 0;
    }
    parser_advance(parser);
    roles->count++;
  }
  if (!roles->count) {
    parser_set_error(parser, "A kernel's role list names at least one role");
    return 0;
  }
  return parser_expect(parser, TOKEN_RPAREN);
}

static int parser_parse_kernel_needs(Parser *parser, int *kernel_needs,
                                     char *kernel_needs_variant) {
  const char *target;
  char *end = NULL;
  long arch;
  parser_advance(parser);
  if (!parser_expect(parser, TOKEN_EQUALS)) return 0;
  target = parser->current_token.type == TOKEN_IDENTIFIER
               ? parser->current_token.value
               : NULL;
  arch = target && strncmp(target, "sm_", 3) == 0
             ? strtol(target + 3, &end, 10)
             : 0;
  if (arch < 30 || arch > 999 || !end ||
      (end[0] != '\0' && (end[0] != 'a' || end[1] != '\0'))) {
    parser_set_error(parser,
                     "Expected the lowest target the kernel runs on "
                     "(needs = sm_90, or needs = sm_90a for one "
                     "architecture only)");
    return 0;
  }
  *kernel_needs = (int)arch;
  *kernel_needs_variant = end[0];
  parser_advance(parser);
  return 1;
}

static int parser_parse_kernel_per(Parser *parser, long long product,
                                   int *kernel_threads_per_item) {
  parser_advance(parser);
  if (!parser_expect(parser, TOKEN_EQUALS)) {
    return 0;
  }
  if (parser->current_token.type != TOKEN_IDENTIFIER) {
    parser_set_error(parser, "Expected 'thread' or 'warp' after 'per ='");
    return 0;
  }
  if (strcmp(parser->current_token.value, "warp") == 0) {
    (*kernel_threads_per_item) = 32;
  } else if (strcmp(parser->current_token.value, "thread") == 0) {
    (*kernel_threads_per_item) = 1;
  } else {
    parser_set_error(parser, "Kernel 'per' must be 'thread' or 'warp'");
    return 0;
  }
  if (product % (*kernel_threads_per_item) != 0) {
    parser_set_error(parser,
                     "A 'per = warp' kernel needs a block volume that is a "
                     "whole number of 32-lane warps");
    return 0;
  }
  parser_advance(parser);
  return 1;
}

static int parser_parse_kernel_attributes(Parser *parser,
                                          int *kernel_block,
                                          ASTNode **block_expression,
                                          int *kernel_threads_per_item,
                                          AstKernelRoles *roles,
                                          int *kernel_needs,
                                          char *kernel_needs_variant) {
  parser_advance(parser);
  if (parser->current_token.type != TOKEN_IDENTIFIER ||
      strcmp(parser->current_token.value, "block") != 0) {
    parser_set_error(parser,
                     "Expected 'block' in kernel attribute list "
                     "(kernel(block = N) or kernel(block = (x, y, z)))");
    return 0;
  }
  parser_advance(parser);
  if (!parser_expect(parser, TOKEN_EQUALS)) {
    return 0;
  }
  int dims = 1;
  int grouped = parser->current_token.type == TOKEN_LPAREN;
  if (grouped) {
    parser_advance(parser);
    dims = 3;
  }
  long long product = 1;
  if (!grouped && parser->current_token.type != TOKEN_NUMBER) {
    *block_expression = parser_parse_expression(parser);
    if (!*block_expression) {
      if (!parser->has_error) {
        parser_set_error(parser,
                         "Expected the kernel's block size: a compile-time "
                         "integer");
      }
      return 0;
    }
    dims = 0;
    product = 32;
  }
  for (int d = 0; d < dims; d++) {
    if (d && !parser_expect(parser, TOKEN_COMMA)) {
      return 0;
    }
    if (parser->current_token.type != TOKEN_NUMBER ||
        strchr(parser->current_token.value, '.')) {
      parser_set_error(parser,
                       "Kernel block dimensions must be positive integer "
                       "literals");
      return 0;
    }
    long long value = strtoll(parser->current_token.value, NULL, 0);
    if (value < 1 || value > 1024) {
      parser_set_error(parser,
                       "Kernel block dimension must be between 1 and 1024");
      return 0;
    }
    kernel_block[d] = (int)value;
    product *= value;
    parser_advance(parser);
  }
  if (grouped && !parser_expect(parser, TOKEN_RPAREN)) {
    return 0;
  }
  if (dims <= 1) {
    kernel_block[1] = 1;
    kernel_block[2] = 1;
  }
  if (product > 1024) {
    parser_set_error(parser,
                     "Kernel block volume must not exceed 1024 work-items");
    return 0;
  }
  while (parser->current_token.type == TOKEN_COMMA) {
    const char *option;
    parser_advance(parser);
    option = parser->current_token.type == TOKEN_IDENTIFIER
                 ? parser->current_token.value
                 : "";
    if (strcmp(option, "roles") == 0 && !roles->count) {
      parser_advance(parser);
      if (!parser_parse_kernel_roles(parser, roles)) return 0;
    } else if (strcmp(option, "needs") == 0 && !*kernel_needs) {
      if (!parser_parse_kernel_needs(parser, kernel_needs,
                                     kernel_needs_variant)) {
        return 0;
      }
    } else if (strcmp(option, "per") == 0 && !*kernel_threads_per_item) {
      if (!parser_parse_kernel_per(parser, product, kernel_threads_per_item)) {
        return 0;
      }
    } else {
      parser_set_error(parser,
                       "Expected 'per', 'roles' or 'needs' after the kernel "
                       "block shape (kernel(block = N, per = warp), "
                       "kernel(block = N, roles = (compute: 8, loader: 1)), "
                       "kernel(block = N, needs = sm_90))");
      return 0;
    }
  }
  if (!parser_expect(parser, TOKEN_RPAREN)) {
    return 0;
  }
  return 1;
}

ASTNode *parser_parse_function_declaration(Parser *parser) {
  if (!parser)
    return NULL;

  SourceLocation location = parser_current_location(parser);
  if (parser->current_token.type != TOKEN_FUNCTION &&
      parser->current_token.type != TOKEN_FN &&
      parser->current_token.type != TOKEN_KERNEL) {
    parser_set_error(parser, "Expected 'fn' or 'kernel'");
    return NULL;
  }
  int is_kernel = parser->current_token.type == TOKEN_KERNEL;
  parser_advance(parser);

  int kernel_block[3] = {0, 0, 0};
  ASTNode *kernel_block_expression = NULL;
  int kernel_threads_per_item = 0;
  AstKernelRoles kernel_roles;
  int kernel_needs = 0;
  char kernel_needs_variant = 0;
  memset(&kernel_roles, 0, sizeof(kernel_roles));
  if (is_kernel && parser->current_token.type == TOKEN_LPAREN &&
      !parser_parse_kernel_attributes(parser, kernel_block,
                                      &kernel_block_expression,
                                      &kernel_threads_per_item,
                                      &kernel_roles, &kernel_needs,
                                      &kernel_needs_variant)) {
    ast_destroy_node(kernel_block_expression);
    return NULL;
  }

  char *func_name = NULL;
  ASTNode *composed_name = NULL;
  if (!parser_parse_declaration_name(parser, "Expected function name after 'fn'",
                                     &func_name, &composed_name)) {
    return NULL;
  }

  char **func_type_params = NULL;
  char **func_type_param_traits = NULL;
  char **func_type_param_defaults = NULL;
  size_t func_type_param_count = 0;
  if (parser->current_token.type == TOKEN_LESS_THAN) {
    func_type_params = parser_parse_type_param_list(
        parser, &func_type_param_traits, &func_type_param_defaults,
        &func_type_param_count);
    if (!func_type_params && parser->has_error) {
      free(func_name);
      return NULL;
    }
  }

  if (!parser_expect(parser, TOKEN_LPAREN)) {
    parser_free_type_param_list(func_type_params, func_type_param_traits,
                                func_type_param_count);
    free(func_name);
    return NULL;
  }

  char **param_names = NULL;
  char **param_types = NULL;
  size_t param_count = 0;

  if (!parser_parse_parameter_list(parser, &param_names, &param_types,
                                   &param_count)) {
    parser_free_type_param_list(func_type_params, func_type_param_traits,
                                func_type_param_count);
    free(func_name);
    return NULL;
  }
  int c_variadic = parser->params_c_variadic;

  if (!parser_expect(parser, TOKEN_RPAREN)) {
    for (size_t i = 0; i < param_count; i++) {
      free(param_names[i]);
      free(param_types[i]);
    }
    free(param_names);
    free(param_types);
    parser_free_type_param_list(func_type_params, func_type_param_traits,
                                func_type_param_count);
    free(func_name);
    return NULL;
  }

  char *return_type = NULL;
  char **return_types = NULL;
  size_t return_type_count = 0;
  char *link_name = NULL;
  if (parser->current_token.type == TOKEN_ARROW ||
      parser->current_token.type == TOKEN_COLON) {
    parser_advance(parser);

    if (parser->current_token.type == TOKEN_LPAREN) {
      return_types = parser_parse_multi_return_types(parser, &return_type_count);
      return_type = parser_grouped_return_name(&return_types,
                                               &return_type_count, func_name);
    } else {
      return_type = parser_parse_type_annotation(parser);
    }
    if (!return_type) {
      if (!parser->has_error) {
        parser_set_error(parser, "Expected return type after return separator");
      }
      for (size_t i = 0; i < param_count; i++) {
        free(param_names[i]);
        free(param_types[i]);
      }
      free(param_names);
      free(param_types);
      parser_free_type_param_list(func_type_params, func_type_param_traits,
                                  func_type_param_count);
      free(func_name);
      free(link_name);
      parser_free_string_array(return_types, return_type_count);
      return NULL;
    }
  }

  long long deadline_cycles = 0;
  int has_deadline = 0;
  int deadline_inclusive = 0;
  if (!parser_parse_deadline_clause(parser, &deadline_cycles, &has_deadline,
                                    &deadline_inclusive)) {
    for (size_t i = 0; i < param_count; i++) {
      free(param_names[i]);
      free(param_types[i]);
    }
    free(param_names);
    free(param_types);
    parser_free_type_param_list(func_type_params, func_type_param_traits,
                                func_type_param_count);
    free(func_name);
    free(return_type);
    free(link_name);
    parser_free_string_array(return_types, return_type_count);
    return NULL;
  }

  if (parser->current_token.type == TOKEN_WHERE &&
      !parser_parse_where_clause(parser, func_type_params,
                                 func_type_param_traits,
                                 func_type_param_count)) {
    for (size_t i = 0; i < param_count; i++) {
      free(param_names[i]);
      free(param_types[i]);
    }
    free(param_names);
    free(param_types);
    parser_free_type_param_list(func_type_params, func_type_param_traits,
                                func_type_param_count);
    free(func_name);
    free(return_type);
    free(link_name);
    parser_free_string_array(return_types, return_type_count);
    return NULL;
  }

  if (!has_deadline &&
      !parser_parse_deadline_clause(parser, &deadline_cycles, &has_deadline,
                                    &deadline_inclusive)) {
    for (size_t i = 0; i < param_count; i++) {
      free(param_names[i]);
      free(param_types[i]);
    }
    free(param_names);
    free(param_types);
    parser_free_type_param_list(func_type_params, func_type_param_traits,
                                func_type_param_count);
    free(func_name);
    free(return_type);
    free(link_name);
    parser_free_string_array(return_types, return_type_count);
    return NULL;
  }

  ParsedEffectClauses effect_clauses;
  if (!parser_parse_effect_clauses(parser, &effect_clauses)) {
    for (size_t i = 0; i < param_count; i++) {
      free(param_names[i]);
      free(param_types[i]);
    }
    free(param_names);
    free(param_types);
    parser_free_type_param_list(func_type_params, func_type_param_traits,
                                func_type_param_count);
    free(func_name);
    free(return_type);
    free(link_name);
    parser_free_string_array(return_types, return_type_count);
    return NULL;
  }

  if (!has_deadline &&
      !parser_parse_deadline_clause(parser, &deadline_cycles, &has_deadline,
                                    &deadline_inclusive)) {
    for (size_t i = 0; i < param_count; i++) {
      free(param_names[i]);
      free(param_types[i]);
    }
    free(param_names);
    free(param_types);
    parser_free_type_param_list(func_type_params, func_type_param_traits,
                                func_type_param_count);
    parser_free_effect_clauses(&effect_clauses);
    free(func_name);
    free(return_type);
    free(link_name);
    parser_free_string_array(return_types, return_type_count);
    return NULL;
  }

  char *reference_twin = NULL;
  char *explain_code = NULL;
  char *explain_text = NULL;
  if (parser_is_identifier_like(parser->current_token.type) &&
      parser->current_token.value &&
      strcmp(parser->current_token.value, "reference") == 0) {
    parser_advance(parser);
    if (!parser_is_identifier_like(parser->current_token.type) ||
        !parser->current_token.value) {
      parser_set_error(parser,
                       "Expected the name of the reference function after "
                       "'reference'");
    } else {
      reference_twin = strdup(parser->current_token.value);
      parser_advance(parser);
    }
  }
  if (parser_is_identifier_like(parser->current_token.type) &&
      parser->current_token.value &&
      strcmp(parser->current_token.value, "explain") == 0) {
    parser_advance(parser);
    if (!parser_is_identifier_like(parser->current_token.type) ||
        !parser->current_token.value ||
        parser->current_token.value[0] != 'R') {
      parser_set_error(parser,
                       "Expected a diagnostic code such as R1001 after "
                       "'explain'");
    } else {
      explain_code = strdup(parser->current_token.value);
      parser_advance(parser);
      if (parser->current_token.type != TOKEN_STRING) {
        parser_set_error(parser,
                         "Expected the explanation text after the code");
      } else {
        explain_text = strdup(parser->current_token.value);
        parser_advance(parser);
      }
    }
  }

  int expression_body = 0;
  if (parser->current_token.type == TOKEN_EQUALS) {
    parser_advance(parser);
    if (parser->current_token.type == TOKEN_STRING &&
        (parser->peek_token.type == TOKEN_SEMICOLON ||
         parser->peek_token.type == TOKEN_NEWLINE ||
         parser->peek_token.type == TOKEN_LBRACE ||
         parser->peek_token.type == TOKEN_EOF)) {
      link_name = strdup(parser->current_token.value);
      parser_advance(parser);
      if (!link_name) {
        parser_set_error(parser, "Memory allocation failed for link name");
        for (size_t i = 0; i < param_count; i++) {
          free(param_names[i]);
          free(param_types[i]);
        }
        free(param_names);
        free(param_types);
        free(func_name);
        free(return_type);
        parser_free_string_array(return_types, return_type_count);
        parser_free_effect_clauses(&effect_clauses);
        return NULL;
      }
    } else {
      expression_body = 1;
    }
  }

  ASTNode *body = NULL;
  int must_yield = 0;
  parser_reach_open_brace(parser);
  if (expression_body) {
    int outer_kernel_body = parser->in_kernel_body;
    const AstKernelRoles *outer_roles = parser->kernel_roles;
    parser->in_kernel_body = is_kernel;
    parser->kernel_roles = &kernel_roles;
    body = parser_parse_expression_body(parser);
    parser->in_kernel_body = outer_kernel_body;
    parser->kernel_roles = outer_roles;
    if (!body) {
      for (size_t i = 0; i < param_count; i++) {
        free(param_names[i]);
        free(param_types[i]);
      }
      free(param_names);
      free(param_types);
      parser_free_type_param_list(func_type_params, func_type_param_traits,
                                  func_type_param_count);
      free(func_name);
      free(return_type);
      parser_free_string_array(return_types, return_type_count);
      parser_free_effect_clauses(&effect_clauses);
      return NULL;
    }
    if (parser->current_token.type == TOKEN_SEMICOLON ||
        parser->current_token.type == TOKEN_NEWLINE) {
      parser_expect_statement_end(parser);
    }
  } else if (parser->current_token.type == TOKEN_LBRACE) {
    int outer_kernel_body = parser->in_kernel_body;
    const AstKernelRoles *outer_roles = parser->kernel_roles;
    parser->in_kernel_body = is_kernel;
    parser->kernel_roles = &kernel_roles;
    body = parser_parse_block(parser);
    parser->in_kernel_body = outer_kernel_body;
    parser->kernel_roles = outer_roles;
    if (!body && parser->has_error) {
      for (size_t i = 0; i < param_count; i++) {
        free(param_names[i]);
        free(param_types[i]);
      }
      free(param_names);
      free(param_types);
      parser_free_type_param_list(func_type_params, func_type_param_traits,
                                  func_type_param_count);
      free(func_name);
      free(return_type);
      free(link_name);
      parser_free_string_array(return_types, return_type_count);
      parser_free_effect_clauses(&effect_clauses);
      return NULL;
    }
  } else if (parser->current_token.type == TOKEN_SEMICOLON ||
             parser->current_token.type == TOKEN_NEWLINE) {
    parser_expect_statement_end(parser);
  } else {
    parser_set_error(parser,
                     "Expected function body ('{') or declaration terminator");
    for (size_t i = 0; i < param_count; i++) {
      free(param_names[i]);
      free(param_types[i]);
    }
    free(param_names);
    free(param_types);
    parser_free_type_param_list(func_type_params, func_type_param_traits,
                                func_type_param_count);
    free(func_name);
    free(return_type);
    free(link_name);
    parser_free_string_array(return_types, return_type_count);
    parser_free_effect_clauses(&effect_clauses);
    return NULL;
  }

  parser_sink_function_body(parser, body, func_name, return_type,
                            return_type_count, &must_yield);

  ASTNode *func_decl =
      ast_create_function_declaration(func_name, param_names, param_types,
                                      param_count, return_type, body, location);
  if (func_decl && func_decl->data &&
      !parser_apply_effect_clauses((FunctionDeclaration *)func_decl->data,
                                   &effect_clauses)) {
    parser_set_error(parser, "Memory allocation failed for effect clauses");
  }
  parser_free_effect_clauses(&effect_clauses);
  if (func_decl && func_decl->data) {
    FunctionDeclaration *func_data = (FunctionDeclaration *)func_decl->data;
    func_data->is_c_variadic = c_variadic;
    func_data->tail_must_yield = must_yield;
    func_data->deadline_cycles = deadline_cycles;
    func_data->has_deadline = has_deadline;
    func_data->deadline_inclusive = deadline_inclusive;
    func_data->reference_twin = reference_twin;
    reference_twin = NULL;
    func_data->explain_code = explain_code;
    func_data->explain_text = explain_text;
    explain_code = NULL;
    explain_text = NULL;
    func_data->composed_name = composed_name;
    parser_release_composed_name(parser, composed_name);
    composed_name = NULL;
    func_data->return_types = return_types;
    func_data->return_type_count = return_type_count;
    return_types = NULL;
    return_type_count = 0;
    func_data->is_kernel = is_kernel;
    func_data->kernel_block[0] = kernel_block[0];
    func_data->kernel_block[1] = kernel_block[1];
    func_data->kernel_block[2] = kernel_block[2];
    func_data->kernel_block_expression = kernel_block_expression;
    kernel_block_expression = NULL;
    func_data->kernel_threads_per_item = kernel_threads_per_item;
    func_data->kernel_roles = kernel_roles;
    func_data->kernel_needs = kernel_needs;
    func_data->kernel_needs_variant = kernel_needs_variant;
    if (link_name) {
      func_data->link_name = strdup(link_name);
      if (!func_data->link_name) {
        ast_destroy_node(func_decl);
        func_decl = NULL;
        parser_set_error(parser, "Memory allocation failed for link name");
      }
    }
  }
  if (func_decl && func_decl->data && func_type_param_count > 0) {
    FunctionDeclaration *fd = (FunctionDeclaration *)func_decl->data;
    fd->type_params = malloc(func_type_param_count * sizeof(char *));
    fd->type_param_traits = malloc(func_type_param_count * sizeof(char *));
    fd->type_param_count = func_type_param_count;
    fd->type_param_defaults = func_type_param_defaults;
    for (size_t i = 0; i < func_type_param_count; i++) {
      fd->type_params[i] = (char *)string_intern(func_type_params[i]);
      fd->type_param_traits[i] = func_type_param_traits[i]
                                     ? (char *)string_intern(
                                           func_type_param_traits[i])
                                     : NULL;
    }
  }
  parser_free_type_param_list(func_type_params, func_type_param_traits,
                              func_type_param_count);

  free(func_name);
  free(return_type);
  free(link_name);
  free(reference_twin);
  free(explain_code);
  free(explain_text);
  parser_free_string_array(return_types, return_type_count);
  for (size_t i = 0; i < param_count; i++) {
    free(param_names[i]);
    free(param_types[i]);
  }
  free(param_names);
  free(param_types);

  return func_decl;
}

static char **parser_intern_names(char **names, size_t count) {
  char **copy = calloc(count ? count : 1, sizeof(char *));
  for (size_t i = 0; copy && names && i < count; i++) {
    copy[i] = names[i] ? (char *)string_intern(names[i]) : NULL;
  }
  return copy;
}

ASTNode *parser_parse_trait_declaration(Parser *parser) {
  if (!parser) {
    return NULL;
  }

  SourceLocation location = parser_current_location(parser);
  if (!parser_expect(parser, TOKEN_TRAIT)) {
    return NULL;
  }

  if (!parser_is_identifier_like(parser->current_token.type)) {
    parser_set_error(parser, "Expected trait name after 'trait'");
    return NULL;
  }

  char *trait_name = strdup(parser->current_token.value);
  ASTNode *trait_decl = NULL;
  ASTNode **methods = NULL;
  size_t method_count = 0;
  char **type_params = NULL;
  char **type_param_traits = NULL;
  char **type_param_defaults = NULL;
  size_t type_param_count = 0;
  parser_advance(parser);

  if (!trait_name) {
    return NULL;
  }
  if (parser->current_token.type == TOKEN_LESS_THAN) {
    type_params = parser_parse_type_param_list(
        parser, &type_param_traits, &type_param_defaults, &type_param_count);
    if (!type_params && parser->has_error) {
      free(trait_name);
      return NULL;
    }
  }

  parser_reach_open_brace(parser);
  if (parser->current_token.type == TOKEN_LBRACE) {
    parser_advance(parser);
    while (parser->current_token.type != TOKEN_RBRACE &&
           parser->current_token.type != TOKEN_EOF && !parser->has_error) {
      if (parser->current_token.type == TOKEN_NEWLINE ||
          parser->current_token.type == TOKEN_SEMICOLON) {
        parser_advance(parser);
        continue;
      }
      if (parser->current_token.type != TOKEN_FUNCTION &&
          parser->current_token.type != TOKEN_FN) {
        parser_set_error(parser,
                         "Expected function signature in trait declaration");
        goto trait_cleanup;
      }
      ASTNode *method = parser_parse_function_declaration(parser);
      if (!method) {
        goto trait_cleanup;
      }
      FunctionDeclaration *method_decl = (FunctionDeclaration *)method->data;
      if (method_decl && method_decl->body) {
        parser_set_error(parser, "Trait method declarations must not have a body");
        ast_destroy_node(method);
        goto trait_cleanup;
      }
      ASTNode **grown = realloc(methods, (method_count + 1) * sizeof(ASTNode *));
      if (!grown) {
        parser_set_error(parser, "Out of memory while parsing trait methods");
        ast_destroy_node(method);
        goto trait_cleanup;
      }
      methods = grown;
      methods[method_count++] = method;
    }
    if (!parser_expect(parser, TOKEN_RBRACE)) {
      goto trait_cleanup;
    }
  } else if (!parser_expect_statement_end(parser)) {
    goto trait_cleanup;
  }

  trait_decl = ast_create_trait_declaration(trait_name, location);
  if (trait_decl && trait_decl->data && type_param_count > 0) {
    TraitDeclaration *data = (TraitDeclaration *)trait_decl->data;
    data->type_params = parser_intern_names(type_params, type_param_count);
    data->type_param_traits =
        parser_intern_names(type_param_traits, type_param_count);
    data->type_param_defaults = type_param_defaults;
    data->type_param_count = type_param_count;
    type_param_defaults = NULL;
  }
  if (trait_decl && trait_decl->data && method_count > 0) {
    TraitDeclaration *data = (TraitDeclaration *)trait_decl->data;
    data->methods = malloc(method_count * sizeof(ASTNode *));
    if (!data->methods) {
      parser_set_error(parser, "Out of memory while parsing trait methods");
      ast_destroy_node(trait_decl);
      trait_decl = NULL;
      goto trait_cleanup;
    }
    data->method_count = method_count;
    for (size_t i = 0; i < method_count; i++) {
      data->methods[i] = methods[i];
      ast_add_child(trait_decl, methods[i]);
      methods[i] = NULL;
    }
  }

trait_cleanup:
  for (size_t i = 0; i < method_count; i++) {
    if (methods[i]) {
      ast_destroy_node(methods[i]);
    }
  }
  free(methods);
  free(trait_name);
  free(type_param_defaults);
  parser_free_type_param_list(type_params, type_param_traits,
                              type_param_count);
  return trait_decl;
}

ASTNode *parser_parse_impl_declaration(Parser *parser) {
  if (!parser) {
    return NULL;
  }

  SourceLocation location = parser_current_location(parser);
  char *trait_name = NULL;
  char *for_type_name = NULL;
  ASTNode *impl_decl = NULL;
  ASTNode **methods = NULL;
  size_t method_count = 0;

  char **type_params = NULL;
  char **type_param_traits = NULL;
  char **type_param_defaults = NULL;
  size_t type_param_count = 0;

  if (!parser_expect(parser, TOKEN_IMPL)) {
    return NULL;
  }

  if (parser->current_token.type == TOKEN_LESS_THAN) {
    type_params = parser_parse_type_param_list(
        parser, &type_param_traits, &type_param_defaults, &type_param_count);
    if (type_param_defaults) {
      parser_set_error(parser, "An impl's type parameters take no defaults");
      free(type_param_defaults);
    }
    if (parser->has_error) {
      parser_free_type_param_list(type_params, type_param_traits,
                                  type_param_count);
      return NULL;
    }
  }

  trait_name =
      parser_parse_trait_reference(parser, "Expected trait name after 'impl'");
  if (!trait_name) {
    parser_free_type_param_list(type_params, type_param_traits,
                                type_param_count);
    return NULL;
  }

  parser_reach_open_brace(parser);
  if (parser->current_token.type == TOKEN_LBRACE) {
    char help[PARSER_ERROR_BUF_SIZE];
    snprintf(help, sizeof(help),
             "a method is a top-level function named for its type, `fn "
             "%s_area(self: %s) -> int32 { ... }`, called as `v.area()`; "
             "`impl Trait for %s` marks a type with a trait",
             trait_name, trait_name, trait_name);
    parser_set_error_with_suggestion(
        parser, "'impl' needs a trait: Mettle has no impl blocks for methods",
        help);
    goto impl_cleanup;
  }
  if (!parser_expect(parser, TOKEN_FOR)) {
    goto impl_cleanup;
  }

  for_type_name = parser_parse_type_annotation(parser);
  if (!for_type_name) {
    if (!parser->has_error) {
      parser_set_error(parser, "Expected type name after 'for' in impl");
    }
    goto impl_cleanup;
  }

  parser_reach_open_brace(parser);
  if (parser->current_token.type == TOKEN_LBRACE) {
    parser_advance(parser);
    while (parser->current_token.type != TOKEN_RBRACE &&
           parser->current_token.type != TOKEN_EOF && !parser->has_error) {
      if (parser->current_token.type == TOKEN_NEWLINE ||
          parser->current_token.type == TOKEN_SEMICOLON) {
        parser_advance(parser);
        continue;
      }
      if (parser->current_token.type != TOKEN_FUNCTION &&
          parser->current_token.type != TOKEN_FN) {
        parser_set_error(parser, "Expected function declaration in impl block");
        goto impl_cleanup;
      }
      ASTNode *method = parser_parse_function_declaration(parser);
      if (!method) {
        goto impl_cleanup;
      }
      FunctionDeclaration *method_decl = (FunctionDeclaration *)method->data;
      if (method_decl && !method_decl->body) {
        parser_set_error(parser, "Impl method declarations must have a body");
        ast_destroy_node(method);
        goto impl_cleanup;
      }
      ASTNode **grown = realloc(methods, (method_count + 1) * sizeof(ASTNode *));
      if (!grown) {
        parser_set_error(parser, "Out of memory while parsing impl methods");
        ast_destroy_node(method);
        goto impl_cleanup;
      }
      methods = grown;
      methods[method_count++] = method;
    }
    if (!parser_expect(parser, TOKEN_RBRACE)) {
      goto impl_cleanup;
    }
  } else if (!parser_expect_statement_end(parser)) {
    goto impl_cleanup;
  }

  impl_decl = ast_create_impl_declaration(trait_name, for_type_name, location);
  if (impl_decl && impl_decl->data && type_param_count > 0) {
    ImplDeclaration *data = (ImplDeclaration *)impl_decl->data;
    data->type_params = parser_intern_names(type_params, type_param_count);
    data->type_param_traits =
        parser_intern_names(type_param_traits, type_param_count);
    data->type_param_count = type_param_count;
  }
  if (impl_decl && impl_decl->data && method_count > 0) {
    ImplDeclaration *data = (ImplDeclaration *)impl_decl->data;
    data->methods = malloc(method_count * sizeof(ASTNode *));
    if (!data->methods) {
      parser_set_error(parser, "Out of memory while parsing impl methods");
      ast_destroy_node(impl_decl);
      impl_decl = NULL;
      goto impl_cleanup;
    }
    data->method_count = method_count;
    for (size_t i = 0; i < method_count; i++) {
      data->methods[i] = methods[i];
      ast_add_child(impl_decl, methods[i]);
      methods[i] = NULL;
    }
  }

impl_cleanup:
  for (size_t i = 0; i < method_count; i++) {
    if (methods[i]) {
      ast_destroy_node(methods[i]);
    }
  }
  free(methods);
  free(trait_name);
  free(for_type_name);
  parser_free_type_param_list(type_params, type_param_traits,
                              type_param_count);
  return impl_decl;
}

static char *parser_variant_values_struct(Parser *parser, const char *enum_name,
                                          const char *variant_name,
                                          char **type_params,
                                          size_t type_param_count,
                                          char **value_types,
                                          size_t value_count,
                                          SourceLocation location) {
  size_t name_length = strlen(enum_name) + strlen(variant_name) + 11;
  char *struct_name = malloc(name_length);
  char **field_names = calloc(value_count, sizeof(char *));
  ASTNode *decl = NULL;
  char *payload = NULL;
  if (!struct_name || !field_names) {
    free(struct_name);
    free(field_names);
    return NULL;
  }
  snprintf(struct_name, name_length, "%s__%s__values", enum_name,
           variant_name);
  for (size_t i = 0; i < value_count; i++) {
    char field[32];
    snprintf(field, sizeof(field), "_%zu", i);
    field_names[i] = strdup(field);
  }
  decl = ast_create_struct_declaration(struct_name, field_names, value_types,
                                       value_count, NULL, 0, location);
  for (size_t i = 0; i < value_count; i++) {
    free(field_names[i]);
  }
  free(field_names);
  if (!decl) {
    free(struct_name);
    return NULL;
  }
  StructDeclaration *sd = (StructDeclaration *)decl->data;
  sd->variant_values = value_count;
  sd->variant_enum = (char *)string_intern(enum_name);
  sd->variant_name = (char *)string_intern(variant_name);
  if (type_param_count > 0) {
    size_t length = strlen(struct_name) + 3;
    sd->type_params = malloc(type_param_count * sizeof(char *));
    sd->type_param_traits = calloc(type_param_count, sizeof(char *));
    if (!sd->type_params || !sd->type_param_traits) {
      ast_destroy_node(decl);
      free(struct_name);
      return NULL;
    }
    sd->type_param_count = type_param_count;
    for (size_t i = 0; i < type_param_count; i++) {
      sd->type_params[i] = (char *)string_intern(type_params[i]);
      length += strlen(type_params[i]) + 2;
    }
    payload = malloc(length);
    if (payload) {
      size_t used = (size_t)snprintf(payload, length, "%s<", struct_name);
      for (size_t i = 0; i < type_param_count; i++) {
        used += (size_t)snprintf(payload + used, length - used, "%s%s",
                                 i ? ", " : "", type_params[i]);
      }
      snprintf(payload + used, length - used, ">");
    }
    free(struct_name);
  } else {
    payload = struct_name;
  }
  if (!payload || !parser_push_extra_declaration(parser, decl)) {
    ast_destroy_node(decl);
    free(payload);
    return NULL;
  }
  return payload;
}

static void parser_free_names(char **names, size_t count) {
  for (size_t i = 0; i < count; i++) {
    free(names[i]);
  }
  free(names);
}

static void parser_free_variants(EnumVariant *variants, size_t count,
                                 int with_values) {
  for (size_t i = 0; i < count; i++) {
    free(variants[i].name);
    free(variants[i].payload_type);
    if (with_values) {
      ast_destroy_node(variants[i].value);
    }
  }
  free(variants);
}

static int parser_parse_enum_type_params(Parser *parser, char ***out,
                                         char ***out_defaults,
                                         size_t *out_count) {
  if (parser->current_token.type != TOKEN_LESS_THAN) {
    return 1;
  }
  parser_advance(parser);
  while (parser->current_token.type != TOKEN_GREATER_THAN &&
         parser->current_token.type != TOKEN_EOF && !parser->has_error) {
    if (parser->current_token.type == TOKEN_COMMA ||
        parser->current_token.type == TOKEN_NEWLINE) {
      parser_advance(parser);
      continue;
    }
    if (!parser_is_identifier_like(parser->current_token.type) &&
        !parser_is_type_keyword(parser->current_token.type)) {
      parser_set_error(parser, "Expected type parameter name");
      break;
    }
    char **grown = realloc(*out, (*out_count + 1) * sizeof(char *));
    if (!grown) {
      parser_set_error(parser, "Out of memory in enum type parameters");
      break;
    }
    *out = grown;
    (*out)[(*out_count)++] = strdup(parser->current_token.value);
    parser_advance(parser);
    if (!parser_parse_type_param_default(parser, out_defaults, *out_count - 1,
                                         *out_count)) {
      break;
    }
  }
  return parser->has_error || parser_expect(parser, TOKEN_GREATER_THAN);
}

static int parser_parse_variant_payload(Parser *parser, const char *enum_name,
                                        const char *variant_name,
                                        char **type_params,
                                        size_t type_param_count,
                                        SourceLocation location,
                                        char **payload_type) {
  char **value_types = NULL;
  size_t value_count = 0;
  int values_ok = 1;
  parser_advance(parser);
  while (values_ok) {
    if (!parser_is_identifier_like(parser->current_token.type) &&
        !parser_is_type_keyword(parser->current_token.type)) {
      parser_set_error(parser, "Expected payload type in variant");
      values_ok = 0;
      break;
    }
    char *value_type = parser_parse_type_annotation(parser);
    if (!value_type) {
      if (!parser->has_error)
        parser_set_error(parser, "Expected payload type in variant");
      values_ok = 0;
      break;
    }
    char **grown = realloc(value_types, (value_count + 1) * sizeof(char *));
    if (!grown) {
      free(value_type);
      parser_set_error(parser, "Out of memory in enum variant");
      values_ok = 0;
      break;
    }
    value_types = grown;
    value_types[value_count++] = value_type;
    if (parser->current_token.type != TOKEN_COMMA) {
      break;
    }
    parser_advance(parser);
  }
  if (values_ok && !parser_expect(parser, TOKEN_RPAREN)) {
    values_ok = 0;
  }
  if (values_ok && value_count == 1) {
    *payload_type = value_types[0];
    value_types[0] = NULL;
  } else if (values_ok) {
    *payload_type = parser_variant_values_struct(
        parser, enum_name, variant_name, type_params, type_param_count,
        value_types, value_count, location);
    if (!*payload_type) {
      parser_set_error(parser, "Out of memory in enum variant");
      values_ok = 0;
    }
  }
  parser_free_names(value_types, value_count);
  return values_ok;
}

ASTNode *parser_parse_enum_declaration(Parser *parser) {
  if (!parser)
    return NULL;

  SourceLocation location = parser_current_location(parser);
  if (!parser_expect(parser, TOKEN_ENUM))
    return NULL;

  if (!parser_is_identifier_like(parser->current_token.type)) {
    parser_set_error(parser, "Expected enum name after 'enum'");
    return NULL;
  }
  char *enum_name = strdup(parser->current_token.value);
  parser_advance(parser);

  char **type_params = NULL;
  char **type_param_defaults = NULL;
  size_t type_param_count = 0;
  char *base_type = NULL;
  if (!parser_parse_enum_type_params(parser, &type_params,
                                     &type_param_defaults,
                                     &type_param_count) ||
      (parser->current_token.type == TOKEN_COLON &&
       (parser_advance(parser),
        !(base_type = parser_parse_type_annotation(parser)))) ||
      !parser_expect(parser, TOKEN_LBRACE)) {
    free(base_type);
    free(type_param_defaults);
    parser_free_names(type_params, type_param_count);
    free(enum_name);
    return NULL;
  }

  EnumVariant *variants = NULL;
  size_t variant_count = 0;

  while (parser->current_token.type != TOKEN_RBRACE &&
         parser->current_token.type != TOKEN_EOF && !parser->has_error) {
    if (parser->current_token.type == TOKEN_NEWLINE ||
        parser->current_token.type == TOKEN_COMMA) {
      parser_advance(parser);
      continue;
    }

    if (!parser_is_identifier_like(parser->current_token.type)) {
      parser_set_error(parser, "Expected enum variant name");
      break;
    }
    char *variant_name = strdup(parser->current_token.value);
    parser_advance(parser);

    char *payload_type = NULL;
    if (parser->current_token.type == TOKEN_LPAREN &&
        !parser_parse_variant_payload(parser, enum_name, variant_name,
                                      type_params, type_param_count, location,
                                      &payload_type)) {
      free(variant_name);
      break;
    }

    ASTNode *value = NULL;
    if (parser->current_token.type == TOKEN_EQUALS) {
      parser_advance(parser);
      value = parser_parse_expression(parser);
      if (!value) {
        if (!parser->has_error)
          parser_set_error(parser, "Expected expression after '='");
        free(payload_type);
        free(variant_name);
        break;
      }
    }

    EnumVariant *new_v =
        realloc(variants, (variant_count + 1) * sizeof(EnumVariant));
    if (!new_v) {
      parser_set_error(parser, "Out of memory");
      free(payload_type);
      free(variant_name);
      ast_destroy_node(value);
      break;
    }
    variants = new_v;
    variants[variant_count].name = variant_name;
    variants[variant_count].payload_type = payload_type;
    variants[variant_count].value = value;
    variant_count++;

    if (parser->current_token.type == TOKEN_COMMA ||
        parser->current_token.type == TOKEN_NEWLINE) {
      parser_advance(parser);
    }
  }

  if (parser->has_error || !parser_expect(parser, TOKEN_RBRACE)) {
    parser_free_variants(variants, variant_count, 1);
    parser_free_names(type_params, type_param_count);
    free(enum_name);
    free(base_type);
    return NULL;
  }

  ASTNode *node =
      ast_create_enum_declaration(enum_name, variants, variant_count, location);

  if (node) {
    EnumDeclaration *decl = (EnumDeclaration *)node->data;
    if (decl && base_type) {
      decl->base_type = (char *)string_intern(base_type);
    }
    if (decl && type_param_count > 0) {
      decl->type_params = type_params;
      decl->type_param_defaults = type_param_defaults;
      decl->type_param_count = type_param_count;
      type_params = NULL;
      type_param_count = 0;
    }
  }

  free(enum_name);
  free(base_type);
  parser_free_variants(variants, variant_count, 0);
  parser_free_names(type_params, type_param_count);

  return node;
}

ASTNode *parser_parse_struct_declaration(Parser *parser) {
  if (!parser)
    return NULL;

  SourceLocation location = parser_current_location(parser);
  if (!parser_expect(parser, TOKEN_STRUCT)) {
    return NULL;
  }

  char *struct_name = NULL;
  ASTNode *composed_name = NULL;
  if (!parser_parse_declaration_name(
          parser, "Expected struct name after 'struct'", &struct_name,
          &composed_name)) {
    return NULL;
  }

  char **type_params = NULL;
  char **type_param_traits = NULL;
  char **type_param_defaults = NULL;
  size_t type_param_count = 0;
  if (parser->current_token.type == TOKEN_LESS_THAN) {
    type_params = parser_parse_type_param_list(
        parser, &type_param_traits, &type_param_defaults, &type_param_count);
    if (!type_params && parser->has_error) {
      free(struct_name);
      return NULL;
    }
  }

  if (parser->current_token.type == TOKEN_WHERE &&
      !parser_parse_where_clause(parser, type_params, type_param_traits,
                                 type_param_count)) {
    parser_free_type_param_list(type_params, type_param_traits,
                                type_param_count);
    free(struct_name);
    return NULL;
  }

  if (!parser_expect(parser, TOKEN_LBRACE)) {
    parser_free_type_param_list(type_params, type_param_traits,
                                type_param_count);
    free(struct_name);
    return NULL;
  }

  char **field_names = NULL;
  char **field_types = NULL;
  size_t field_count = 0;
  ASTNode **methods = NULL;
  size_t method_count = 0;

  while (parser->current_token.type != TOKEN_RBRACE &&
         parser->current_token.type != TOKEN_EOF && !parser->has_error) {

    if (parser->current_token.type == TOKEN_NEWLINE ||
        parser->current_token.type == TOKEN_SEMICOLON) {
      parser_advance(parser);
      continue;
    }

    if (parser->current_token.type == TOKEN_METHOD) {
      ASTNode *method = parser_parse_method_declaration(parser);
      if (method) {
        methods = realloc(methods, (method_count + 1) * sizeof(ASTNode *));
        methods[method_count] = method;
        method_count++;
      } else if (parser->has_error) {
        for (size_t i = 0; i < field_count; i++) {
          free(field_names[i]);
          free(field_types[i]);
        }
        free(field_names);
        free(field_types);
        for (size_t i = 0; i < method_count; i++) {
          ast_destroy_node(methods[i]);
        }
        free(methods);
        parser_free_type_param_list(type_params, type_param_traits,
                                    type_param_count);
        free(struct_name);
        return NULL;
      }
    } else {
      if (!parser_is_identifier_like(parser->current_token.type)) {
        parser_set_error(parser, "Expected field name or method declaration");
        for (size_t i = 0; i < field_count; i++) {
          free(field_names[i]);
          free(field_types[i]);
        }
        free(field_names);
        free(field_types);
        for (size_t i = 0; i < method_count; i++) {
          ast_destroy_node(methods[i]);
        }
        free(methods);
        parser_free_type_param_list(type_params, type_param_traits,
                                    type_param_count);
        free(struct_name);
        return NULL;
      }

      field_names = realloc(field_names, (field_count + 1) * sizeof(char *));
      field_types = realloc(field_types, (field_count + 1) * sizeof(char *));

      field_names[field_count] = strdup(parser->current_token.value);
      parser->field_context = field_names[field_count];
      parser_advance(parser);

      if (!parser_expect(parser, TOKEN_COLON)) {
        parser->field_context = NULL;
        for (size_t i = 0; i <= field_count; i++) {
          free(field_names[i]);
          if (i < field_count)
            free(field_types[i]);
        }
        free(field_names);
        free(field_types);
        for (size_t i = 0; i < method_count; i++) {
          ast_destroy_node(methods[i]);
        }
        free(methods);
        parser_free_type_param_list(type_params, type_param_traits,
                                    type_param_count);
        free(struct_name);
        return NULL;
      }

      field_types[field_count] = parser_parse_type_annotation(parser);
      if (!field_types[field_count]) {
        if (!parser->has_error) {
          parser_set_error(parser, "Expected field type");
        }
        parser->field_context = NULL;
        for (size_t i = 0; i <= field_count; i++) {
          free(field_names[i]);
          if (i < field_count)
            free(field_types[i]);
        }
        free(field_names);
        free(field_types);
        for (size_t i = 0; i < method_count; i++) {
          ast_destroy_node(methods[i]);
        }
        free(methods);
        parser_free_type_param_list(type_params, type_param_traits,
                                    type_param_count);
        free(struct_name);
        return NULL;
      }
      field_count++;

      parser_expect_statement_end(parser);
      parser->field_context = NULL;
    }
  }

  if (!parser_expect(parser, TOKEN_RBRACE)) {
    for (size_t i = 0; i < field_count; i++) {
      free(field_names[i]);
      free(field_types[i]);
    }
    free(field_names);
    free(field_types);
    for (size_t i = 0; i < method_count; i++) {
      ast_destroy_node(methods[i]);
    }
    free(methods);
    parser_free_type_param_list(type_params, type_param_traits,
                                type_param_count);
    free(struct_name);
    return NULL;
  }

  ASTNode *struct_decl = ast_create_struct_declaration(
      struct_name, field_names, field_types, field_count, methods, method_count,
      location);

  if (struct_decl && struct_decl->data) {
    ((StructDeclaration *)struct_decl->data)->composed_name = composed_name;
    parser_release_composed_name(parser, composed_name);
    composed_name = NULL;
  }
  parser_release_composed_name(parser, composed_name);
  ast_destroy_node(composed_name);

  if (struct_decl && struct_decl->data && type_param_count > 0) {
    StructDeclaration *sd = (StructDeclaration *)struct_decl->data;
    sd->type_params = malloc(type_param_count * sizeof(char *));
    sd->type_param_traits = malloc(type_param_count * sizeof(char *));
    sd->type_param_count = type_param_count;
    sd->type_param_defaults = type_param_defaults;
    for (size_t i = 0; i < type_param_count; i++) {
      sd->type_params[i] = (char *)string_intern(type_params[i]);
      sd->type_param_traits[i] =
          type_param_traits[i] ? (char *)string_intern(type_param_traits[i])
                               : NULL;
    }
  }
  parser_free_type_param_list(type_params, type_param_traits, type_param_count);

  free(struct_name);
  for (size_t i = 0; i < field_count; i++) {
    free(field_names[i]);
    free(field_types[i]);
  }
  free(field_names);
  free(field_types);

  return struct_decl;
}

ASTNode *parser_parse_inline_asm(Parser *parser) {
  if (!parser)
    return NULL;

  SourceLocation location = parser_current_location(parser);
  if (!parser_expect(parser, TOKEN_ASM)) {
    return NULL;
  }

  parser_reach_open_brace(parser);
  if (!parser_match(parser, TOKEN_LBRACE)) {
    parser_set_error(parser, "expected '{' to open an asm block");
    return NULL;
  }

  const char *source = parser->lexer->source;
  if (!source || !parser->current_token.lexeme.data) {
    parser_set_error(parser, "asm block source text is unavailable");
    return NULL;
  }

  size_t open_offset = (size_t)(parser->current_token.lexeme.data - source);
  size_t scan = open_offset + 1;
  size_t start_line = parser->current_token.line;
  int depth = 1;
  size_t line = start_line;

  while (source[scan] && depth > 0) {
    char c = source[scan];
    if (c == '\n') {
      line++;
      scan++;
      continue;
    }
    if (c == ';' || (c == '/' && source[scan + 1] == '/')) {
      while (source[scan] && source[scan] != '\n') {
        scan++;
      }
      continue;
    }
    if (c == '/' && source[scan + 1] == '*') {
      scan += 2;
      while (source[scan] && !(source[scan] == '*' && source[scan + 1] == '/')) {
        if (source[scan] == '\n') {
          line++;
        }
        scan++;
      }
      if (source[scan]) {
        scan += 2;
      }
      continue;
    }
    if (c == '\'' || c == '"') {
      char quote = c;
      scan++;
      while (source[scan] && source[scan] != quote) {
        if (source[scan] == '\\' && source[scan + 1]) {
          scan++;
        } else if (source[scan] == '\n') {
          line++;
        }
        scan++;
      }
      if (source[scan]) {
        scan++;
      }
      continue;
    }
    if (c == '{') {
      depth++;
    } else if (c == '}') {
      depth--;
      if (depth == 0) {
        break;
      }
    }
    scan++;
  }

  if (depth != 0) {
    parser_set_error(parser, "unterminated asm block: expected '}'");
    return NULL;
  }

  size_t body_length = scan - (open_offset + 1);
  char *assembly_code = (char *)malloc(body_length + 1);
  if (!assembly_code) {
    parser_set_error(parser, "Memory allocation failed");
    return NULL;
  }
  memcpy(assembly_code, source + open_offset + 1, body_length);
  assembly_code[body_length] = '\0';

  token_destroy(&parser->current_token);
  token_destroy(&parser->peek_token);
  memset(&parser->current_token, 0, sizeof(parser->current_token));
  memset(&parser->peek_token, 0, sizeof(parser->peek_token));

  parser->lexer->position = scan + 1;
  parser->lexer->line = line;
  parser->lexer->column = 1;
  parser->lexer->continuation_depth = 0;
  parser->lexer->last_significant = TOKEN_RBRACE;
  parser->current_token = lexer_next_token(parser->lexer);
  parser->peek_token = lexer_next_token(parser->lexer);
  parser->previous_token_type = TOKEN_RBRACE;
  snprintf(parser->previous_token_text, sizeof(parser->previous_token_text),
           "}");

  ASTNode *inline_asm = ast_create_inline_asm(assembly_code, location);
  free(assembly_code);
  return inline_asm;
}

ASTNode *parser_parse_return_statement(Parser *parser) {
  if (!parser)
    return NULL;

  SourceLocation location = parser_current_location(parser);
  parser_advance(parser);

  ASTNode *value = NULL;
  ASTNode **values = NULL;
  size_t value_count = 0;
  if (parser->current_token.type != TOKEN_SEMICOLON &&
      parser->current_token.type != TOKEN_NEWLINE &&
      parser->current_token.type != TOKEN_RBRACE &&
      parser->current_token.type != TOKEN_COMMA &&
      parser->current_token.type != TOKEN_ELSE &&
      parser->current_token.type != TOKEN_CASE &&
      parser->current_token.type != TOKEN_DEFAULT) {
    if (parser->current_token.type == TOKEN_LPAREN) {
      ParserSavedState saved = parser_save_state(parser);
      parser->error_message = NULL;
      parser->error_reporter = NULL;
      value = parser_parse_expression(parser);
      if (value && parser->current_token.type != TOKEN_COMMA) {
        parser->error_reporter = saved.error_reporter;
        parser_discard_saved_state(&saved);
      } else {
        if (value) {
          ast_destroy_node(value);
          value = NULL;
        }
        parser_restore_state(parser, &saved);
        parser_discard_saved_state(&saved);

        parser_advance(parser);
        value = parser_parse_expression(parser);
        if (!value) {
          return NULL;
        }
        size_t capacity = 4;
        values = calloc(capacity, sizeof(ASTNode *));
        if (!values) {
          ast_destroy_node(value);
          return NULL;
        }
        values[value_count++] = value;
        while (parser->current_token.type == TOKEN_COMMA) {
          parser_advance(parser);
          ASTNode *next = parser_parse_expression(parser);
          if (!next) {
            for (size_t i = 0; i < value_count; i++) {
              ast_destroy_node(values[i]);
            }
            free(values);
            return NULL;
          }
          if (value_count == capacity) {
            capacity *= 2;
            ASTNode **grown = realloc(values, capacity * sizeof(ASTNode *));
            if (!grown) {
              ast_destroy_node(next);
              for (size_t i = 0; i < value_count; i++) {
                ast_destroy_node(values[i]);
              }
              free(values);
              return NULL;
            }
            values = grown;
          }
          values[value_count++] = next;
        }
        if (!parser_expect(parser, TOKEN_RPAREN)) {
          for (size_t i = 0; i < value_count; i++) {
            ast_destroy_node(values[i]);
          }
          free(values);
          return NULL;
        }
      }
    } else {
      value = parser_parse_expression(parser);
    }
  }

  ASTNode *return_stmt = ast_create_node(AST_RETURN_STATEMENT, location);
  if (return_stmt && value) {
    ReturnStatement *ret_data = malloc(sizeof(ReturnStatement));
    if (!ret_data) {
      ast_destroy_node(value);
      free(values);
      free(return_stmt);
      return NULL;
    }
    if (value_count == 0) {
      values = malloc(sizeof(ASTNode *));
      if (!values) {
        ast_destroy_node(value);
        free(ret_data);
        free(return_stmt);
        return NULL;
      }
      values[0] = value;
      value_count = 1;
    }
    ret_data->value = values[0];
    ret_data->values = values;
    ret_data->value_count = value_count;
    ret_data->implicit_tail = RETURN_WRITTEN;
    return_stmt->data = ret_data;
    for (size_t i = 0; i < value_count; i++) {
      ast_add_child(return_stmt, values[i]);
    }
  }

  return return_stmt;
}

static void parser_skip_newlines(Parser *parser) {
  while (parser->current_token.type == TOKEN_NEWLINE) {
    parser_advance(parser);
  }
}

static int parser_node_is_value(const ASTNode *node) {
  switch (node->type) {
  case AST_IDENTIFIER:
  case AST_NUMBER_LITERAL:
  case AST_STRING_LITERAL:
  case AST_BINARY_EXPRESSION:
  case AST_UNARY_EXPRESSION:
  case AST_MEMBER_ACCESS:
  case AST_INDEX_EXPRESSION:
  case AST_NEW_EXPRESSION:
  case AST_CAST_EXPRESSION:
  case AST_LAMBDA_EXPRESSION:
  case AST_CLOSURE_ADAPT_EXPRESSION:
  case AST_AGGREGATE_LITERAL:
  case AST_FUNCTION_CALL:
  case AST_FUNC_PTR_CALL:
  case AST_IMPORT_STR:
  case AST_VALUE_SCOPE:
    return 1;
  default:
    return 0;
  }
}

static int parser_brace_opens_aggregate(Parser *parser,
                                        int empty_is_aggregate) {
  Lexer *lexer = parser->lexer;
  size_t saved_position = lexer->position;
  size_t saved_line = lexer->line;
  size_t saved_column = lexer->column;
  size_t saved_continuation_depth = lexer->continuation_depth;
  TokenType saved_last_significant = lexer->last_significant;
  TokenType seen[3] = {TOKEN_EOF, TOKEN_EOF, TOKEN_EOF};
  size_t count = 0;

  if (parser->peek_token.type == TOKEN_RBRACE) {
    return empty_is_aggregate;
  }
  if (parser->peek_token.type != TOKEN_NEWLINE) {
    if (!parser_is_identifier_like(parser->peek_token.type)) {
      return 0;
    }
    seen[count++] = parser->peek_token.type;
  }
  while (count < 3) {
    Token token = lexer_next_token(lexer);
    TokenType type = token.type;
    token_destroy(&token);
    if (type == TOKEN_NEWLINE) {
      continue;
    }
    seen[count++] = type;
    if (type == TOKEN_EOF) {
      break;
    }
  }
  lexer->position = saved_position;
  lexer->line = saved_line;
  lexer->column = saved_column;
  lexer->continuation_depth = saved_continuation_depth;
  lexer->last_significant = saved_last_significant;

  if (seen[0] == TOKEN_RBRACE) {
    return empty_is_aggregate;
  }
  return parser_is_identifier_like(seen[0]) && seen[1] == TOKEN_COLON &&
         seen[2] != TOKEN_FOR && seen[2] != TOKEN_WHILE;
}

static ASTNode *parser_open_block_around(ASTNode *statement) {
  ASTNode *block = ast_create_program();
  Program *program = block ? (Program *)block->data : NULL;
  if (!program) {
    return statement;
  }
  program->declarations = malloc(sizeof(ASTNode *));
  if (!program->declarations) {
    ast_destroy_node(block);
    return statement;
  }
  program->declarations[0] = statement;
  program->declaration_count = 1;
  program->tail_open = 1;
  block->location = statement->location;
  ast_add_child(block, statement);
  return block;
}

static ASTNode *parser_parse_branch(Parser *parser, int as_value,
                                    int empty_is_aggregate) {
  parser_skip_newlines(parser);
  if (parser->current_token.type == TOKEN_LBRACE) {
    if (parser_brace_opens_aggregate(parser, empty_is_aggregate)) {
      ASTNode *literal = parser_parse_expression(parser);
      return literal ? parser_open_block_around(literal) : NULL;
    }
    return parser_parse_block(parser);
  }
  if (as_value) {
    if (parser->current_token.type == TOKEN_RETURN ||
        parser->current_token.type == TOKEN_BREAK ||
        parser->current_token.type == TOKEN_CONTINUE) {
      int saved = parser->bare_value_arm;
      parser->bare_value_arm = 1;
      ASTNode *jump = parser_parse_statement(parser);
      parser->bare_value_arm = saved;
      return jump;
    }
    ASTNode *value = parser_parse_expression(parser);
    return value ? parser_open_block_around(value) : NULL;
  }
  int saved_blocked = parser->loop_else_blocked;
  parser->loop_else_blocked = 1;
  ASTNode *statement = parser_parse_statement(parser);
  parser->loop_else_blocked = saved_blocked;
  if (statement && parser_node_is_value(statement) &&
      parser->current_token.type != TOKEN_SEMICOLON) {
    return parser_open_block_around(statement);
  }
  return statement;
}

typedef struct {
  int scope_id;
  int to_return;
  int is_main;
  int saw_value;
} TailSink;

static ASTNode *parser_sink_tail(Parser *parser, ASTNode *node, TailSink *sink);

static ASTNode *parser_sink_value(ASTNode *node, TailSink *sink) {
  if (!sink->to_return) {
    return ast_create_yield_statement(node, sink->scope_id, node->location);
  }
  int is_call =
      node->type == AST_FUNCTION_CALL || node->type == AST_FUNC_PTR_CALL;
  if (!is_call) {
    sink->saw_value = 1;
    return ast_create_implicit_return(node, RETURN_TAIL_VALUE, node->location);
  }
  return ast_create_implicit_return(
      node, sink->is_main ? RETURN_TAIL_MAIN_CALL : RETURN_TAIL_CALL,
      node->location);
}

static void parser_sink_slot(Parser *parser, ASTNode *parent, ASTNode **slot,
                             TailSink *sink) {
  ASTNode *old_node = *slot;
  ASTNode *new_node = parser_sink_tail(parser, old_node, sink);
  if (new_node != old_node) {
    *slot = new_node;
    ast_replace_child(parent, old_node, new_node);
  }
}

static const char *parser_loop_label(const ASTNode *loop) {
  if (loop->type == AST_WHILE_STATEMENT) {
    return ((const WhileStatement *)loop->data)->label;
  }
  if (loop->type == AST_FOR_STATEMENT) {
    return ((const ForStatement *)loop->data)->label;
  }
  return NULL;
}

static ASTNode *parser_loop_core(ASTNode *node) {
  if (node && node->type == AST_PROGRAM) {
    Program *block = (Program *)node->data;
    if (block && block->declaration_count > 0) {
      return block->declarations[block->declaration_count - 1];
    }
  }
  return node;
}

static ASTNode *parser_loop_body(ASTNode *loop) {
  if (loop->type == AST_WHILE_STATEMENT) {
    return ((WhileStatement *)loop->data)->body;
  }
  if (loop->type == AST_FOR_STATEMENT) {
    return ((ForStatement *)loop->data)->body;
  }
  return NULL;
}

static size_t parser_scan_breaks(ASTNode *node, const char *label,
                                 int match_plain, int in_switch,
                                 int only_values, int convert_to_scope) {
  size_t found = 0;
  if (!node || node->type == AST_LAMBDA_EXPRESSION) {
    return 0;
  }
  if (node->type == AST_WHILE_STATEMENT || node->type == AST_FOR_STATEMENT) {
    match_plain = 0;
  } else if (node->type == AST_SWITCH_STATEMENT) {
    in_switch = 1;
  }
  for (size_t i = 0; i < node->child_count; i++) {
    found += parser_scan_breaks(node->children[i], label, match_plain,
                                in_switch, only_values, convert_to_scope);
  }
  if (node->type == AST_BREAK_STATEMENT && node->data) {
    LoopControlStatement *ctrl = (LoopControlStatement *)node->data;
    int targets = ctrl->target_label
                      ? (label && strcmp(ctrl->target_label, label) == 0)
                      : (match_plain && (!in_switch || ctrl->value));
    if (targets && (!only_values || ctrl->value)) {
      found++;
      if (convert_to_scope > 0) {
        ast_convert_break_to_yield(node, convert_to_scope);
      }
    }
  }
  return found;
}

static ASTNode *parser_sink_loop(Parser *parser, ASTNode *node,
                                 TailSink *sink) {
  ASTNode *core = parser_loop_core(node);
  const char *label = parser_loop_label(core);
  ASTNode *loop_body = parser_loop_body(core);
  if (!loop_body || parser_scan_breaks(loop_body, label, 1, 0, 1, 0) == 0) {
    return node;
  }
  int scope_id = ++parser->next_value_scope;
  parser_scan_breaks(loop_body, label, 1, 0, 0, scope_id);
  ASTNode *scope = ast_create_value_scope(node, scope_id, VALUE_SCOPE_LOOP,
                                          label, node->location);
  return scope ? parser_sink_value(scope, sink) : node;
}

static ASTNode *parser_sink_if(Parser *parser, ASTNode *node, TailSink *sink) {
  IfStatement *branch = (IfStatement *)node->data;
  if (!branch || !branch->else_branch) {
    return node;
  }
  parser_sink_slot(parser, node, &branch->then_branch, sink);
  for (size_t i = 0; i < branch->else_if_count; i++) {
    parser_sink_slot(parser, node, &branch->else_ifs[i].body, sink);
  }
  parser_sink_slot(parser, node, &branch->else_branch, sink);
  return node;
}

static ASTNode *parser_sink_tail(Parser *parser, ASTNode *node,
                                 TailSink *sink) {
  if (!node) {
    return NULL;
  }
  switch (node->type) {
  case AST_PROGRAM: {
    Program *block = (Program *)node->data;
    if (block && block->tail_open && block->declaration_count > 0) {
      parser_sink_slot(parser, node,
                       &block->declarations[block->declaration_count - 1],
                       sink);
    }
    return node;
  }
  case AST_IF_STATEMENT:
    return parser_sink_if(parser, node, sink);
  case AST_MATCH_STATEMENT: {
    MatchStatement *match = (MatchStatement *)node->data;
    for (size_t i = 0; match && i < match->arm_count; i++) {
      parser_sink_slot(parser, node, &match->arms[i].body, sink);
    }
    return node;
  }
  case AST_SWITCH_STATEMENT: {
    SwitchStatement *branch = (SwitchStatement *)node->data;
    for (size_t i = 0; branch && i < branch->case_count; i++) {
      CaseClause *clause = (CaseClause *)branch->cases[i]->data;
      if (clause && clause->body) {
        parser_sink_slot(parser, branch->cases[i], &clause->body, sink);
      }
    }
    return node;
  }
  case AST_WHILE_STATEMENT:
  case AST_FOR_STATEMENT:
    return parser_sink_loop(parser, node, sink);
  case AST_VALUE_SCOPE: {
    ValueScope *scope = (ValueScope *)node->data;
    if (scope && scope->tail_pending) {
      TailSink inner = {scope->scope_id, 0, 0, 0};
      scope->tail_pending = 0;
      parser_sink_slot(parser, node, &scope->body, &inner);
    }
    return parser_sink_value(node, sink);
  }
  default:
    return parser_node_is_value(node) ? parser_sink_value(node, sink) : node;
  }
}

static ASTNode *parser_make_value_scope(Parser *parser, ASTNode *body,
                                        ValueScopeKind kind, const char *label,
                                        SourceLocation location) {
  int scope_id = ++parser->next_value_scope;
  TailSink sink = {scope_id, 0, 0, 0};
  if (!body) {
    return NULL;
  }
  ASTNode *sunk = parser_sink_tail(parser, body, &sink);
  return ast_create_value_scope(sunk, scope_id, kind, label, location);
}

static void parser_sink_function_body(Parser *parser, ASTNode *body,
                                      const char *name,
                                      const char *return_type,
                                      size_t return_type_count,
                                      int *out_must_yield) {
  TailSink sink = {0, 1, name && strcmp(name, "main") == 0, 0};
  if (!body || !return_type || return_type_count > 0 ||
      strcmp(return_type, "void") == 0) {
    return;
  }
  parser_sink_tail(parser, body, &sink);
  *out_must_yield = sink.saw_value;
}

static int parser_token_continues_condition(TokenType type) {
  return type == TOKEN_ARROW ||
         (parser_is_binary_operator(type) && type != TOKEN_MULTIPLY);
}

static int parser_token_starts_cast_operand(TokenType type) {
  return parser_is_identifier_like(type) || type == TOKEN_NUMBER ||
         type == TOKEN_STRING || type == TOKEN_LPAREN ||
         parser_is_unary_operator(type);
}

static int parser_condition_opens_with_cast(Parser *parser,
                                            int *out_type_like) {
  parser_advance(parser);
  int type_like = parser_is_type_keyword(parser->current_token.type) ||
                  parser_is_builtin_type_name(parser->current_token.value);
  if (!type_like && !parser_is_identifier_like(parser->current_token.type)) {
    return 0;
  }
  char *type_name = parser_parse_type_annotation(parser);
  int cast = type_name && !parser->has_error &&
             parser->current_token.type == TOKEN_RPAREN;
  if (cast) {
    *out_type_like = type_like || strpbrk(type_name, "*<(") != NULL;
    parser_advance(parser);
    cast = parser_token_starts_cast_operand(parser->current_token.type);
  }
  free(type_name);
  return cast;
}

static ASTNode *parser_parse_cast_condition(Parser *parser,
                                            const char *group) {
  ParserSavedState saved = parser_save_state(parser);
  int saved_brace_depth = parser->brace_depth;
  int saved_expression_depth = parser->expression_depth;
  parser->error_message = NULL;
  parser->error_reporter = NULL;
  int type_like = 0;
  ASTNode *condition = NULL;
  if (parser_condition_opens_with_cast(parser, &type_like)) {
    parser_restore_state(parser, &saved);
    parser->error_reporter = NULL;
    parser->group_context = group;
    condition = parser_parse_expression(parser);
  }
  if (condition && !parser->has_error &&
      (type_like || parser->current_token.type == TOKEN_LBRACE)) {
    parser->error_reporter = saved.error_reporter;
    parser_discard_saved_state(&saved);
    return condition;
  }
  ast_destroy_node(condition);
  parser_restore_state(parser, &saved);
  parser_discard_saved_state(&saved);
  parser->brace_depth = saved_brace_depth;
  parser->expression_depth = saved_expression_depth;
  return NULL;
}

static ASTNode *parser_condition_or_prefixed_arm(Parser *parser,
                                                 ASTNode *condition,
                                                 int *out_needs_block) {
  ParserSavedState saved = parser_save_state(parser);
  int saved_brace_depth = parser->brace_depth;
  int saved_expression_depth = parser->expression_depth;
  ASTNode *copy = ast_clone_node(condition);
  ASTNode *continued = NULL;
  parser->error_message = NULL;
  parser->error_reporter = NULL;
  if (copy) {
    continued = parser_parse_binary_from(parser, copy, 0);
  }
  if (continued && !parser->has_error) {
    parser_skip_newlines(parser);
    if (parser->current_token.type == TOKEN_LBRACE) {
      parser->error_reporter = saved.error_reporter;
      parser_discard_saved_state(&saved);
      ast_destroy_node(condition);
      *out_needs_block = 1;
      return continued;
    }
  }
  ast_destroy_node(continued);
  parser_restore_state(parser, &saved);
  parser_discard_saved_state(&saved);
  parser->brace_depth = saved_brace_depth;
  parser->expression_depth = saved_expression_depth;
  *out_needs_block = 0;
  return condition;
}

static ASTNode *parser_parse_condition(Parser *parser, const char *group,
                                       int *out_needs_block) {
  *out_needs_block = 0;
  if (parser->current_token.type != TOKEN_LPAREN) {
    *out_needs_block = 1;
    if (parser->current_token.type == TOKEN_LBRACE) {
      char message[PARSER_ERROR_BUF_SIZE];
      snprintf(message, sizeof(message), "Expected the %s before '{'", group);
      parser_set_error(parser, message);
      return NULL;
    }
    parser->group_context = group;
    return parser_parse_expression(parser);
  }

  ASTNode *cast_condition = parser_parse_cast_condition(parser, group);
  if (cast_condition) {
    *out_needs_block = 1;
    return cast_condition;
  }
  parser_advance(parser);
  parser->group_context = group;
  ASTNode *condition = parser_parse_expression(parser);
  if (!condition) {
    return NULL;
  }
  parser->group_context = group;
  if (!parser_expect(parser, TOKEN_RPAREN)) {
    char message[PARSER_ERROR_BUF_SIZE];
    snprintf(message, sizeof(message), "Expected ')' after the %s", group);
    parser_set_error(parser, message);
    ast_destroy_node(condition);
    return NULL;
  }
  if (parser->current_token.type == TOKEN_MINUS ||
      parser->current_token.type == TOKEN_PLUS ||
      parser->current_token.type == TOKEN_AMPERSAND) {
    return parser_condition_or_prefixed_arm(parser, condition,
                                            out_needs_block);
  }
  if (parser_token_continues_condition(parser->current_token.type)) {
    *out_needs_block = 1;
    if (parser->current_token.type == TOKEN_DOT ||
        parser->current_token.type == TOKEN_ARROW) {
      condition = parser_parse_postfix_from(parser, condition);
      if (!condition) {
        return NULL;
      }
    }
    condition = parser_parse_binary_from(parser, condition, 0);
  }
  return condition;
}

static int parser_expect_open_brace_after(Parser *parser, const char *group) {
  parser_skip_newlines(parser);
  if (parser->current_token.type == TOKEN_LBRACE) {
    return 1;
  }
  char message[PARSER_ERROR_BUF_SIZE];
  snprintf(message, sizeof(message),
           "Expected '{' after the %s; a condition without parentheses needs "
           "a braced body",
           group);
  parser_set_error(parser, message);
  return 0;
}

static int parser_expect_subject_body(Parser *parser, const char *keyword,
                                      int subject_is_bare) {
  parser_skip_newlines(parser);
  if (subject_is_bare && parser->current_token.type != TOKEN_LBRACE) {
    char message[PARSER_ERROR_BUF_SIZE];
    snprintf(message, sizeof(message),
             "Expected '(' after '%s', or a subject and then '{'", keyword);
    parser_set_error(parser, message);
    return 0;
  }
  return parser_expect(parser, TOKEN_LBRACE);
}

static ASTNode *parser_parse_if_arm(Parser *parser, int as_value,
                                    int needs_block, const char *group) {
  if (needs_block && !parser_expect_open_brace_after(parser, group)) {
    return NULL;
  }
  return parser_parse_branch(parser, as_value, 0);
}

ASTNode *parser_parse_if_statement(Parser *parser) {
  return parser_parse_if_core(parser, 0);
}

static ASTNode *parser_parse_if_core(Parser *parser, int as_value) {
  if (!parser)
    return NULL;

  SourceLocation location = parser_current_location(parser);

  if (!parser_expect(parser, TOKEN_IF)) {
    return NULL;
  }

  int needs_block = 0;
  ASTNode *condition =
      parser_parse_condition(parser, "condition of 'if'", &needs_block);
  if (!condition) {
    return NULL;
  }

  ASTNode *then_branch =
      parser_parse_if_arm(parser, as_value, needs_block, "condition of 'if'");
  if (!then_branch) {
    ast_destroy_node(condition);
    return NULL;
  }

  while (parser->current_token.type == TOKEN_NEWLINE) {
    parser_advance(parser);
  }

  ElseIfClause *else_ifs = NULL;
  size_t else_if_count = 0;
  ASTNode *else_branch = NULL;

  if (parser_word_is(&parser->current_token, "elif") ||
      parser_word_is(&parser->current_token, "elsif") ||
      parser_word_is(&parser->current_token, "elseif")) {
    char message[PARSER_ERROR_BUF_SIZE];
    snprintf(message, sizeof(message), "'%s' is spelled 'else if' in Mettle",
             parser->current_token.value);
    parser_set_error_with_suggestion(parser, message,
                                     "write `else if (condition) { ... }`");
    goto cleanup;
  }

  while (parser->current_token.type == TOKEN_ELSE) {
    if (parser->peek_token.type == TOKEN_IF) {
      parser_advance(parser);
      parser_advance(parser);

      int elif_needs_block = 0;
      ASTNode *elif_cond = parser_parse_condition(
          parser, "condition of 'else if'", &elif_needs_block);
      if (!elif_cond)
        goto cleanup;

      ASTNode *elif_body =
          parser_parse_if_arm(parser, as_value, elif_needs_block,
                              "condition of 'else if'");
      if (!elif_body) {
        ast_destroy_node(elif_cond);
        goto cleanup;
      }

      else_ifs = realloc(else_ifs, (else_if_count + 1) * sizeof(ElseIfClause));
      else_ifs[else_if_count].condition = elif_cond;
      else_ifs[else_if_count].body = elif_body;
      else_if_count++;

      while (parser->current_token.type == TOKEN_NEWLINE) {
        parser_advance(parser);
      }
    } else {
      parser_advance(parser);
      else_branch = parser_parse_branch(parser, as_value, 0);
      if (!else_branch)
        goto cleanup;
      break;
    }
  }

  if (as_value && !else_branch) {
    parser_set_error_with_suggestion(
        parser, "An 'if' used as a value needs an 'else'",
        "add 'else { ... }' so every path gives a value");
    goto cleanup;
  }

  ASTNode *if_node = ast_create_node(AST_IF_STATEMENT, location);
  if (!if_node)
    goto cleanup;

  IfStatement *if_data = malloc(sizeof(IfStatement));
  if (!if_data) {
    ast_destroy_node(if_node);
    goto cleanup;
  }

  if_data->condition = condition;
  if_data->then_branch = then_branch;
  if_data->else_ifs = else_ifs;
  if_data->else_if_count = else_if_count;
  if_data->else_branch = else_branch;
  if_data->uniform_mode = 0;
  if_data->condition_uniform = 0;
  if_data->warp_uniform = 0;
  if_node->data = if_data;

  ast_add_child(if_node, condition);
  ast_add_child(if_node, then_branch);
  for (size_t i = 0; i < else_if_count; i++) {
    ast_add_child(if_node, else_ifs[i].condition);
    ast_add_child(if_node, else_ifs[i].body);
  }
  if (else_branch)
    ast_add_child(if_node, else_branch);

  if (as_value) {
    return parser_make_value_scope(parser, if_node, VALUE_SCOPE_IF, NULL,
                                   location);
  }
  return if_node;

cleanup:
  ast_destroy_node(condition);
  ast_destroy_node(then_branch);
  for (size_t i = 0; i < else_if_count; i++) {
    ast_destroy_node(else_ifs[i].condition);
    ast_destroy_node(else_ifs[i].body);
  }
  free(else_ifs);
  if (else_branch)
    ast_destroy_node(else_branch);
  return NULL;
}

ASTNode *parser_parse_while_statement(Parser *parser) {
  if (!parser)
    return NULL;

  SourceLocation location = parser_current_location(parser);

  if (!parser_expect(parser, TOKEN_WHILE)) {
    return NULL;
  }

  int needs_block = 0;
  ASTNode *condition =
      parser_parse_condition(parser, "condition of 'while'", &needs_block);
  if (!condition) {
    return NULL;
  }

  if (needs_block &&
      !parser_expect_open_brace_after(parser, "condition of 'while'")) {
    ast_destroy_node(condition);
    return NULL;
  }
  parser_skip_newlines(parser);

  ASTNode *body = (parser->current_token.type == TOKEN_LBRACE)
                      ? parser_parse_block(parser)
                      : parser_parse_statement(parser);
  if (!body) {
    ast_destroy_node(condition);
    return NULL;
  }

  ASTNode *while_node = ast_create_node(AST_WHILE_STATEMENT, location);
  if (!while_node) {
    ast_destroy_node(condition);
    ast_destroy_node(body);
    return NULL;
  }

  WhileStatement *while_data = malloc(sizeof(WhileStatement));
  if (!while_data) {
    ast_destroy_node(while_node);
    ast_destroy_node(condition);
    ast_destroy_node(body);
    return NULL;
  }

  while_data->condition = condition;
  while_data->body = body;
  while_data->label = NULL;
  while_data->simd_mode = SIMD_ATTR_NONE;
  while_data->unroll_factor = 0;
  while_data->uniform_mode = 0;
  while_data->warp_uniform = 0;
  while_data->parallel_mode = 0;
  while_node->data = while_data;

  ast_add_child(while_node, condition);
  ast_add_child(while_node, body);

  return while_node;
}

static int parser_label_is_active(const Parser *parser, const char *name) {
  for (size_t i = parser->active_label_count; i > 0; i--) {
    if (strcmp(parser->active_labels[i - 1], name) == 0) {
      return 1;
    }
  }
  return 0;
}

static int parser_at_jump_end(const Parser *parser) {
  switch (parser->current_token.type) {
  case TOKEN_SEMICOLON:
  case TOKEN_NEWLINE:
  case TOKEN_RBRACE:
  case TOKEN_COMMA:
  case TOKEN_ELSE:
  case TOKEN_CASE:
  case TOKEN_DEFAULT:
  case TOKEN_EOF:
    return 1;
  default:
    return 0;
  }
}

static ASTNode *parser_parse_break_or_continue(Parser *parser,
                                               TokenType token_type) {
  if (!parser)
    return NULL;

  SourceLocation location = parser_current_location(parser);
  if (!parser_expect(parser, token_type)) {
    return NULL;
  }

  char *target_label = NULL;
  ASTNode *value = NULL;
  if (token_type == TOKEN_BREAK) {
    if (parser->current_token.type == TOKEN_IDENTIFIER &&
        parser_label_is_active(parser, parser->current_token.value)) {
      target_label = strdup(parser->current_token.value);
      parser_advance(parser);
    }
    if (!parser_at_jump_end(parser)) {
      value = parser_parse_expression(parser);
      if (!value) {
        free(target_label);
        return NULL;
      }
    }
  } else if (parser->current_token.type == TOKEN_IDENTIFIER) {
    target_label = strdup(parser->current_token.value);
    parser_advance(parser);
  }

  if (!parser->bare_value_arm && !parser_match(parser, TOKEN_RBRACE)) {
    parser_expect_statement_end(parser);
  }
  ASTNode *node = (token_type == TOKEN_BREAK)
                      ? ast_create_break_with_value(target_label, value, location)
                      : ast_create_labeled_continue_statement(target_label, location);
  free(target_label);
  return node;
}

static int parser_push_label(Parser *parser, const char *label) {
  const char **grown =
      realloc(parser->active_labels,
              (parser->active_label_count + 1) * sizeof(const char *));
  if (!grown) {
    parser_set_error(parser, "Out of memory tracking loop labels");
    return 0;
  }
  parser->active_labels = grown;
  parser->active_labels[parser->active_label_count++] = label;
  return 1;
}

static void parser_pop_label(Parser *parser) {
  if (parser->active_label_count > 0) {
    parser->active_label_count--;
  }
}

static ASTNode *parser_finish_loop(Parser *parser, ASTNode *loop,
                                   const char *label, int as_value,
                                   SourceLocation location) {
  ASTNode *else_arm = NULL;
  if (!loop) {
    return NULL;
  }
  if (as_value || !parser->loop_else_blocked) {
    while (parser->current_token.type == TOKEN_NEWLINE &&
           parser->peek_token.type == TOKEN_NEWLINE) {
      parser_advance(parser);
    }
    if (parser->current_token.type == TOKEN_NEWLINE &&
        parser->peek_token.type == TOKEN_ELSE) {
      parser_advance(parser);
    }
    if (parser->current_token.type == TOKEN_ELSE) {
      parser_advance(parser);
      else_arm = parser_parse_branch(parser, as_value, 0);
      if (!else_arm) {
        ast_destroy_node(loop);
        return NULL;
      }
    }
  }
  if (!as_value && !else_arm) {
    return loop;
  }

  ASTNode *core = parser_loop_core(loop);
  ASTNode *body = loop;
  int scope_id = ++parser->next_value_scope;
  parser_scan_breaks(parser_loop_body(core), label, 1, 0, 0, scope_id);
  if (else_arm) {
    body = ast_create_program();
    if (!body) {
      return NULL;
    }
    Program *block = (Program *)body->data;
    block->declarations = malloc(2 * sizeof(ASTNode *));
    block->declarations[0] = loop;
    block->declarations[1] = else_arm;
    block->declaration_count = 2;
    block->tail_open = 1;
    body->location = location;
    ast_add_child(body, loop);
    ast_add_child(body, else_arm);
  }
  ASTNode *scope = ast_create_value_scope(body, scope_id, VALUE_SCOPE_LOOP,
                                          label, location);
  if (!scope) {
    return NULL;
  }
  ((ValueScope *)scope->data)->tail_pending = 1;
  if (as_value) {
    TailSink sink = {scope_id, 0, 0, 0};
    ((ValueScope *)scope->data)->tail_pending = 0;
    parser_sink_slot(parser, scope, &((ValueScope *)scope->data)->body, &sink);
  }
  return scope;
}

static ASTNode *parser_parse_labeled_loop(Parser *parser, const char *label) {
  ASTNode *loop = parser->current_token.type == TOKEN_WHILE
                      ? parser_parse_while_statement(parser)
                      : parser_parse_for_statement(parser);
  if (!loop) {
    return NULL;
  }
  ASTNode *core = parser_loop_core(loop);
  if (core->type == AST_WHILE_STATEMENT) {
    ((WhileStatement *)core->data)->label = strdup(label);
  } else if (core->type == AST_FOR_STATEMENT) {
    ((ForStatement *)core->data)->label = strdup(label);
  }
  return loop;
}

static ASTNode *parser_parse_loop_expression(Parser *parser,
                                             const char *label) {
  SourceLocation location = parser_current_location(parser);
  ASTNode *loop = NULL;
  if (label) {
    if (!parser_push_label(parser, label)) {
      return NULL;
    }
    loop = parser_parse_labeled_loop(parser, label);
    parser_pop_label(parser);
  } else {
    loop = parser->current_token.type == TOKEN_WHILE
               ? parser_parse_while_statement(parser)
               : parser_parse_for_statement(parser);
  }
  return parser_finish_loop(parser, loop, label, 1, location);
}

static ASTNode *parser_parse_value_block(Parser *parser, const char *label) {
  SourceLocation location = parser_current_location(parser);
  if (label && !parser_push_label(parser, label)) {
    return NULL;
  }
  ASTNode *block = parser_parse_block(parser);
  if (label) {
    parser_pop_label(parser);
  }
  if (!block) {
    return NULL;
  }
  ASTNode *scope = parser_make_value_scope(parser, block, VALUE_SCOPE_BLOCK,
                                           label, location);
  if (scope && label) {
    parser_scan_breaks(block, label, 0, 0, 0,
                       ((ValueScope *)scope->data)->scope_id);
  }
  return scope;
}

static ASTNode *parser_parse_labeled_statement(Parser *parser) {
  SourceLocation location = parser_current_location(parser);
  char *label = strdup(parser->current_token.value);
  ASTNode *result = NULL;
  if (!label) {
    return NULL;
  }
  parser_advance(parser);
  parser_advance(parser);
  if (!parser_push_label(parser, label)) {
    free(label);
    return NULL;
  }
  if (parser->current_token.type == TOKEN_LBRACE) {
    ASTNode *block = parser_parse_block(parser);
    parser_pop_label(parser);
    if (block) {
      int scope_id = ++parser->next_value_scope;
      parser_scan_breaks(block, label, 0, 0, 0, scope_id);
      result = ast_create_value_scope(block, scope_id, VALUE_SCOPE_BLOCK, label,
                                      location);
      if (result) {
        ((ValueScope *)result->data)->tail_pending = 1;
      }
    }
  } else {
    ASTNode *loop = parser_parse_labeled_loop(parser, label);
    parser_pop_label(parser);
    result = parser_finish_loop(parser, loop, label, 0, location);
  }
  free(label);
  return result;
}

ASTNode *parser_parse_break_statement(Parser *parser) {
  return parser_parse_break_or_continue(parser, TOKEN_BREAK);
}

ASTNode *parser_parse_continue_statement(Parser *parser) {
  return parser_parse_break_or_continue(parser, TOKEN_CONTINUE);
}

static ASTNode *parser_finish_string_for(Parser *parser, SourceLocation location,
                                         char *var_name, char *type_name,
                                         ASTNode *subject) {
  static int serial = 0;
  char subject_name[32];
  char index_name[32];
  ASTNode *block = NULL;
  ASTNode *subject_decl = NULL;
  ASTNode *index_decl = NULL;
  ASTNode *condition = NULL;
  ASTNode *increment = NULL;
  ASTNode *element_decl = NULL;
  ASTNode *body = NULL;
  ASTNode *loop = NULL;
  int subject_is_named = 0;

  serial++;
  snprintf(index_name, sizeof(index_name), ".fori%d", serial);
  if (subject && subject->type == AST_IDENTIFIER) {
    Identifier *named = (Identifier *)subject->data;
    if (named && named->name &&
        strlen(named->name) < sizeof(subject_name)) {
      snprintf(subject_name, sizeof(subject_name), "%s", named->name);
      ast_destroy_node(subject);
      subject = NULL;
      subject_is_named = 1;
    }
  }
  if (!subject_is_named) {
    snprintf(subject_name, sizeof(subject_name), ".fors%d", serial);
  }

  parser_skip_newlines(parser);
  body = (parser->current_token.type == TOKEN_LBRACE)
             ? parser_parse_block(parser)
             : parser_parse_statement(parser);
  if (!body) {
    goto fail;
  }

  if (!subject_is_named) {
    subject_decl =
        ast_create_var_declaration(subject_name, NULL, subject, location);
    if (!subject_decl) {
      goto fail;
    }
    subject = NULL;
    ((VarDeclaration *)subject_decl->data)->structural_type = 1;
  }

  element_decl = ast_create_var_declaration(
      var_name, type_name,
      ast_create_array_index_expression(
          ast_create_identifier(subject_name, location),
          ast_create_identifier(index_name, location), location),
      location);
  if (!element_decl) {
    goto fail;
  }
  ((VarDeclaration *)element_decl->data)->is_loop_element = 1;
  if (!type_name) {
    ((VarDeclaration *)element_decl->data)->structural_type = 1;
  }

  {
    ASTNode *inner = ast_create_program();
    Program *inner_data = inner ? (Program *)inner->data : NULL;
    ASTNode **grown =
        inner_data ? realloc(inner_data->declarations, 2 * sizeof(ASTNode *))
                   : NULL;
    if (!grown) {
      if (inner) {
        ast_destroy_node(inner);
      }
      goto fail;
    }
    inner_data->declarations = grown;
    inner_data->declarations[0] = element_decl;
    inner_data->declarations[1] = body;
    inner_data->declaration_count = 2;
    ast_add_child(inner, element_decl);
    ast_add_child(inner, body);
    element_decl = NULL;
    body = inner;
  }

  index_decl = ast_create_var_declaration(
      index_name, NULL, ast_create_number_literal(0, location, 10), location);
  if (!index_decl) {
    goto fail;
  }
  ((VarDeclaration *)index_decl->data)->structural_type = 1;

  condition = ast_create_binary_expression(
      ast_create_identifier(index_name, location), "<",
      ast_create_cast_expression(
          "int64",
          ast_create_member_access(
              ast_create_identifier(subject_name, location), "length",
              location),
          location),
      location);
  increment = ast_create_assignment(
      index_name,
      ast_create_binary_expression(
          ast_create_identifier(index_name, location), "+",
          ast_create_number_literal(1, location, 10), location),
      location);
  if (!condition || !increment) {
    goto fail;
  }

  loop = ast_create_for_statement(index_decl, condition, increment, body,
                                  location);
  if (!loop) {
    goto fail;
  }
  index_decl = NULL;
  condition = NULL;
  increment = NULL;
  body = NULL;

  if (subject_is_named) {
    free(var_name);
    free(type_name);
    return loop;
  }

  block = ast_create_program();
  {
    Program *block_data = block ? (Program *)block->data : NULL;
    ASTNode **grown =
        block_data ? realloc(block_data->declarations, 2 * sizeof(ASTNode *))
                   : NULL;
    if (!grown) {
      goto fail;
    }
    block_data->declarations = grown;
    block_data->declarations[0] = subject_decl;
    block_data->declarations[1] = loop;
    block_data->declaration_count = 2;
    ast_add_child(block, subject_decl);
    ast_add_child(block, loop);
  }

  free(var_name);
  free(type_name);
  return block;

fail:
  if (!parser->has_error) {
    parser_set_error(parser, "Out of memory desugaring 'for' over a string");
  }
  free(var_name);
  free(type_name);
  if (subject) {
    ast_destroy_node(subject);
  }
  if (subject_decl) {
    ast_destroy_node(subject_decl);
  }
  if (element_decl) {
    ast_destroy_node(element_decl);
  }
  if (index_decl) {
    ast_destroy_node(index_decl);
  }
  if (condition) {
    ast_destroy_node(condition);
  }
  if (increment) {
    ast_destroy_node(increment);
  }
  if (body) {
    ast_destroy_node(body);
  }
  if (loop) {
    ast_destroy_node(loop);
  }
  if (block) {
    ast_destroy_node(block);
  }
  return NULL;
}

static ASTNode *parser_parse_range_for(Parser *parser, SourceLocation location) {
  if (!parser_is_identifier_like(parser->current_token.type)) {
    parser_set_error(parser, "Expected '(' or a loop variable after 'for'");
    return NULL;
  }
  char *var_name = strdup(parser->current_token.value);
  parser_advance(parser);

  char *type_name = NULL;
  if (parser->current_token.type == TOKEN_COLON) {
    parser_advance(parser);
    type_name = parser_parse_type_annotation(parser);
    if (!type_name) {
      if (!parser->has_error)
        parser_set_error(parser, "Expected type after ':'");
      free(var_name);
      return NULL;
    }
  }

  if (!parser_is_identifier_like(parser->current_token.type) ||
      strcmp(parser->current_token.value, "in") != 0) {
    if (parser->current_token.type == TOKEN_EQUALS) {
      char help[PARSER_ERROR_BUF_SIZE];
      snprintf(help, sizeof(help),
               "write the range as 'for %s in 0..n { ... }', or the counted "
               "header inside parentheses as 'for (var %s: int64 = 0; %s < n; "
               "%s = %s + 1) { ... }'",
               var_name, var_name, var_name, var_name, var_name);
      parser_set_error_with_suggestion(
          parser, "A 'for' header needs 'in' or parentheses", help);
      parser->recover_at_body_brace = 1;
    } else {
      parser_set_error(parser, "Expected 'in' in range-based for loop");
    }
    free(var_name);
    free(type_name);
    return NULL;
  }
  parser_advance(parser);

  ASTNode *start = parser_parse_expression(parser);
  if (!start) {
    free(var_name);
    free(type_name);
    return NULL;
  }

  if (parser->current_token.type != TOKEN_DOT_DOT) {
    return parser_finish_string_for(parser, location, var_name, type_name,
                                    start);
  }
  parser_advance(parser);
  int inclusive = 0;
  if (parser->current_token.type == TOKEN_EQUALS) {
    inclusive = 1;
    parser_advance(parser);
  }

  ASTNode *end = parser_parse_expression(parser);
  if (!end) {
    free(var_name);
    free(type_name);
    ast_destroy_node(start);
    return NULL;
  }

  parser_skip_newlines(parser);
  ASTNode *body = (parser->current_token.type == TOKEN_LBRACE)
                      ? parser_parse_block(parser)
                      : parser_parse_statement(parser);
  if (!body) {
    free(var_name);
    free(type_name);
    ast_destroy_node(start);
    ast_destroy_node(end);
    return NULL;
  }

  ASTNode *initializer =
      ast_create_var_declaration(var_name, type_name, start, location);
  if (initializer && !type_name) {
    ((VarDeclaration *)initializer->data)->structural_type = 1;
  }
  ASTNode *condition = ast_create_binary_expression(
      ast_create_identifier(var_name, location), inclusive ? "<=" : "<", end,
      location);
  ASTNode *step_value = ast_create_binary_expression(
      ast_create_identifier(var_name, location), "+",
      ast_create_number_literal(1, location, 10), location);
  ASTNode *increment = ast_create_assignment(var_name, step_value, location);

  free(var_name);
  free(type_name);

  if (!initializer || !condition || !increment) {
    if (initializer)
      ast_destroy_node(initializer);
    if (condition)
      ast_destroy_node(condition);
    if (increment)
      ast_destroy_node(increment);
    ast_destroy_node(body);
    parser_set_error(parser, "Out of memory desugaring range-based for loop");
    return NULL;
  }

  ASTNode *loop = ast_create_for_statement(initializer, condition, increment,
                                           body, location);
  if (loop && loop->data) {
    ((ForStatement *)loop->data)->range_inclusive = inclusive;
    ((ForStatement *)loop->data)->is_range = 1;
  }
  return loop;
}

typedef struct {
  ASTNode *grid[3];
  ASTNode *block[3];
  ASTNode *shared;
  ASTNode *stream;
  ASTNode *work;
  ASTNode *grid_indirect;
  int stream_was_named;
} DispatchControls;

static void dispatch_controls_destroy(DispatchControls *c) {
  for (size_t d = 0; d < 3; d++) {
    ast_destroy_node(c->grid[d]);
    ast_destroy_node(c->block[d]);
  }
  ast_destroy_node(c->shared);
  ast_destroy_node(c->stream);
  ast_destroy_node(c->work);
  ast_destroy_node(c->grid_indirect);
}

static int parser_dispatch_control_option(const char *name) {
  static const char *const names[] = {"grid",   "block", "shared",
                                      "stream", "work",  "grid_indirect"};
  for (int i = 0; i < 6; i++) {
    if (!strcmp(name, names[i])) return i + 1;
  }
  return 0;
}

static int parser_parse_dispatch_tuple(Parser *parser, ASTNode **dimensions) {
  if (!parser_expect(parser, TOKEN_LPAREN)) {
    parser_set_error(parser, "Expected a three-dimensional dispatch tuple");
    return 0;
  }
  for (size_t d = 0; d < 3; d++) {
    dimensions[d] = parser_parse_expression(parser);
    if (!dimensions[d]) return 0;
    if (d < 2 && !parser_expect(parser, TOKEN_COMMA)) {
      parser_set_error(parser,
                       "Dispatch grid and block require exactly three dimensions");
      return 0;
    }
  }
  if (!parser_expect(parser, TOKEN_RPAREN)) {
    parser_set_error(parser,
                     "Dispatch grid and block require exactly three dimensions");
    return 0;
  }
  return 1;
}

static int parser_parse_dispatch_named_control(Parser *parser,
                                               DispatchControls *c) {
  if (parser->current_token.type != TOKEN_IDENTIFIER ||
      parser->peek_token.type != TOKEN_COLON) {
    parser_set_error(parser,
                     "Expected grid:, grid_indirect:, block:, shared:, or "
                     "stream: in dispatch controls");
    return 0;
  }
  int option = parser_dispatch_control_option(parser->current_token.value);
  if (!option) {
    parser_set_error(parser, "Unknown named dispatch control");
    return 0;
  }
  ASTNode *seen[6] = {c->grid[0], c->block[0], c->shared,
                      c->stream,  c->work,     c->grid_indirect};
  if (seen[option - 1]) {
    parser_set_error(parser, "Duplicate named dispatch control");
    return 0;
  }
  parser_advance(parser);
  if (!parser_expect(parser, TOKEN_COLON)) return 0;
  if (option <= 2) {
    return parser_parse_dispatch_tuple(parser,
                                       option == 1 ? c->grid : c->block);
  }
  ASTNode **slots[4] = {&c->shared, &c->stream, &c->work, &c->grid_indirect};
  ASTNode **value = slots[option - 3];
  *value = parser_parse_expression(parser);
  if (option == 4) c->stream_was_named = 1;
  return *value != NULL;
}

static int parser_check_dispatch_named_controls(Parser *parser,
                                                DispatchControls *c,
                                                SourceLocation loc) {
  if (c->grid_indirect) {
    if (c->grid[0] || c->work) {
      parser_set_error(parser,
                       "Dispatch 'grid_indirect:' reads the grid from the "
                       "device; drop 'grid:' and 'work:'");
      return 0;
    }
    if (!c->block[0]) {
      parser_set_error(parser, "Dispatch 'grid_indirect:' needs 'block:'");
      return 0;
    }
    for (size_t d = 0; d < 3; d++)
      c->grid[d] = ast_create_number_literal(1, loc, 10);
  } else if (c->work) {
    if (c->grid[0]) {
      parser_set_error(parser,
                       "Dispatch 'work:' computes the grid; drop 'grid:'");
      return 0;
    }
  } else if (!c->grid[0] || !c->block[0]) {
    parser_set_error(parser,
                     "Named dispatch controls require grid and block, or "
                     "'work:' to size the launch from the kernel's "
                     "declared block");
    return 0;
  }
  return 1;
}

static int parser_parse_dispatch_named_controls(Parser *parser,
                                                DispatchControls *c,
                                                SourceLocation loc) {
  while (parser->current_token.type != TOKEN_RBRACKET) {
    if (!parser_parse_dispatch_named_control(parser, c)) return 0;
    if (parser->current_token.type == TOKEN_COMMA) {
      parser_advance(parser);
      if (parser->current_token.type == TOKEN_RBRACKET) {
        parser_set_error(parser, "Trailing comma in named dispatch controls");
        return 0;
      }
    } else if (parser->current_token.type != TOKEN_RBRACKET) {
      parser_set_error(parser, "Expected ',' between named dispatch controls");
      return 0;
    }
  }
  if (!parser_check_dispatch_named_controls(parser, c, loc)) return 0;
  return parser_expect(parser, TOKEN_RBRACKET);
}

static int parser_parse_dispatch_compact_controls(Parser *parser,
                                                  DispatchControls *c,
                                                  SourceLocation loc) {
  c->grid[0] = parser_parse_expression(parser);
  if (!c->grid[0] || !parser_expect(parser, TOKEN_COMMA)) {
    if (c->grid[0] && !parser->has_error)
      parser_set_error(parser,
                       "Expected ',' between grid and block in dispatch");
    return 0;
  }
  c->block[0] = parser_parse_expression(parser);
  if (!c->block[0] || !parser_expect(parser, TOKEN_RBRACKET)) {
    return 0;
  }
  c->grid[1] = ast_create_number_literal(1, loc, 10);
  c->grid[2] = ast_create_number_literal(1, loc, 10);
  c->block[1] = ast_create_number_literal(1, loc, 10);
  c->block[2] = ast_create_number_literal(1, loc, 10);
  return 1;
}

static int parser_parse_dispatch_controls(Parser *parser, DispatchControls *c,
                                          SourceLocation loc) {
  if (!parser_expect(parser, TOKEN_LBRACKET)) {
    parser_set_error(parser, "Expected launch controls after the dispatch kernel");
    return 0;
  }
  int named = parser->current_token.type == TOKEN_IDENTIFIER &&
              parser->peek_token.type == TOKEN_COLON;
  if (!(named ? parser_parse_dispatch_named_controls(parser, c, loc)
              : parser_parse_dispatch_compact_controls(parser, c, loc))) {
    return 0;
  }
  if (!c->shared) c->shared = ast_create_number_literal(0, loc, 10);
  if (!c->stream) c->stream = ast_create_number_literal(0, loc, 10);
  if (c->work) {
    for (size_t d = 0; d < 3; d++) {
      if (!c->grid[d]) c->grid[d] = ast_create_number_literal(1, loc, 10);
      if (!c->block[d]) c->block[d] = ast_create_number_literal(1, loc, 10);
    }
  }
  if (!c->grid[0] || !c->grid[1] || !c->grid[2] || !c->block[1] ||
      !c->block[2] || !c->shared || !c->stream) {
    parser_set_error(parser, "Out of memory creating GPU launch controls");
    return 0;
  }
  return 1;
}

static ASTNode *parser_parse_dispatch_statement(Parser *parser) {
  SourceLocation loc = parser_current_location(parser);
  parser_advance(parser);

  if (parser->current_token.type != TOKEN_IDENTIFIER) {
    parser_set_error(parser,
                     "Expected a kernel handle (identifier) after 'dispatch'");
    return NULL;
  }
  ASTNode *kernel =
      ast_create_identifier(parser->current_token.value, loc);
  parser_advance(parser);

  DispatchControls c;
  memset(&c, 0, sizeof(c));
  ASTNode *args[64];
  size_t nargs = 0;

#define DISP_FAIL()                                                            \
  do {                                                                         \
    ast_destroy_node(kernel);                                                  \
    dispatch_controls_destroy(&c);                                             \
    for (size_t _i = 0; _i < nargs; _i++)                                      \
      ast_destroy_node(args[_i]);                                              \
    return NULL;                                                               \
  } while (0)

  if (!kernel) {
    parser_set_error(parser, "Out of memory creating GPU launch handle");
    DISP_FAIL();
  }
  if (!parser_parse_dispatch_controls(parser, &c, loc)) DISP_FAIL();

  if (!parser_expect(parser, TOKEN_LPAREN)) {
    parser_set_error(parser, "Expected '(' before dispatch arguments");
    DISP_FAIL();
  }
  if (parser->current_token.type != TOKEN_RPAREN) {
    while (1) {
      if (nargs >= 64) {
        parser_set_error(parser, "too many dispatch arguments (max 64)");
        DISP_FAIL();
      }
      ASTNode *a = parser_parse_expression(parser);
      if (!a) {
        DISP_FAIL();
      }
      args[nargs++] = a;
      if (parser->current_token.type == TOKEN_COMMA) {
        parser_advance(parser);
        continue;
      }
      break;
    }
  }
  if (!parser_expect(parser, TOKEN_RPAREN)) {
    DISP_FAIL();
  }

  if (parser->current_token.type == TOKEN_IDENTIFIER &&
      strcmp(parser->current_token.value, "on") == 0) {
    if (c.stream_was_named) {
      parser_set_error(parser,
                       "Dispatch stream is already given by the named "
                       "'stream:' control; drop one of the two");
      DISP_FAIL();
    }
    parser_advance(parser);
    ast_destroy_node(c.stream);
    c.stream = parser_parse_expression(parser);
    if (!c.stream) {
      if (!parser->has_error)
        parser_set_error(parser, "Expected a stream expression after 'on'");
      DISP_FAIL();
    }
  }

  ASTNode *launch = ast_create_gpu_launch(kernel, c.grid, c.block, c.shared,
                                          c.stream, args, nargs, loc);
  if (!launch) {
    parser_set_error(parser, "Out of memory creating GPU launch");
    DISP_FAIL();
  }
  GpuLaunchStatement *data = (GpuLaunchStatement *)launch->data;
  data->work = c.work;
  ast_add_child(launch, c.work);
  data->grid_indirect = c.grid_indirect;
  ast_add_child(launch, c.grid_indirect);
#undef DISP_FAIL
  return launch;
}

ASTNode *parser_parse_for_statement(Parser *parser) {
  if (!parser)
    return NULL;

  SourceLocation location = parser_current_location(parser);
  if (!parser_expect(parser, TOKEN_FOR)) {
    return NULL;
  }

  if (parser->current_token.type != TOKEN_LPAREN) {
    return parser_parse_range_for(parser, location);
  }

  if (!parser_expect(parser, TOKEN_LPAREN)) {
    parser_set_error(parser, "Expected '(' after 'for'");
    return NULL;
  }

  if ((parser_is_identifier_like(parser->current_token.type) ||
       parser_is_type_keyword(parser->current_token.type)) &&
      parser->current_token.type != TOKEN_VAR &&
      parser->peek_token.type == TOKEN_IDENTIFIER) {
    char help[PARSER_ERROR_BUF_SIZE];
    const char *name = parser->peek_token.value ? parser->peek_token.value : "i";
    snprintf(help, sizeof(help),
             "declare the counter with 'var': `for (var %s: int32 = 0; %s < n; "
             "%s++)`, or count over a range: `for %s in 0..n { ... }`",
             name, name, name, name);
    parser_set_error_with_suggestion(
        parser, "A loop counter is declared with 'var'", help);
    if (parser->error_reporter)
      error_reporter_set_last_label(parser->error_reporter,
                                    "C-style declaration");
    parser->recover_at_body_brace = 1;
    return NULL;
  }

  ASTNode *initializer = parser_parse_for_initializer(parser);
  if (parser->has_error) {
    if (initializer)
      ast_destroy_node(initializer);
    return NULL;
  }

  if (parser->current_token.type == TOKEN_SEMICOLON) {
    parser_advance(parser);
  } else if (!initializer || initializer->type != AST_VAR_DECLARATION) {
    parser_set_error(parser, "Expected ';' after for-loop initializer");
    if (initializer)
      ast_destroy_node(initializer);
    return NULL;
  }

  ASTNode *condition = NULL;
  if (parser->current_token.type != TOKEN_SEMICOLON) {
    condition = parser_parse_expression(parser);
    if (!condition) {
      if (initializer)
        ast_destroy_node(initializer);
      return NULL;
    }
  }

  if (!parser_expect(parser, TOKEN_SEMICOLON)) {
    if (initializer)
      ast_destroy_node(initializer);
    if (condition)
      ast_destroy_node(condition);
    return NULL;
  }

  ASTNode *increment = NULL;
  if (parser->current_token.type != TOKEN_RPAREN) {
    ASTNode *expr = parser_parse_expression(parser);
    if (!expr) {
      if (initializer)
        ast_destroy_node(initializer);
      if (condition)
        ast_destroy_node(condition);
      return NULL;
    }

    if (parser_is_assignment_token(parser->current_token.type)) {
      increment = parser_parse_assignment_from_target(parser, expr);
      if (!increment) {
        if (initializer)
          ast_destroy_node(initializer);
        if (condition)
          ast_destroy_node(condition);
        return NULL;
      }
    } else {
      increment = expr;
    }
  }

  if (!parser_expect(parser, TOKEN_RPAREN)) {
    if (initializer)
      ast_destroy_node(initializer);
    if (condition)
      ast_destroy_node(condition);
    if (increment)
      ast_destroy_node(increment);
    return NULL;
  }

  parser_skip_newlines(parser);
  ASTNode *body = (parser->current_token.type == TOKEN_LBRACE)
                      ? parser_parse_block(parser)
                      : parser_parse_statement(parser);
  if (!body) {
    if (initializer)
      ast_destroy_node(initializer);
    if (condition)
      ast_destroy_node(condition);
    if (increment)
      ast_destroy_node(increment);
    return NULL;
  }

  return ast_create_for_statement(initializer, condition, increment, body,
                                  location);
}

ASTNode *parser_parse_switch_statement(Parser *parser) {
  return parser_parse_switch_core(parser, 0);
}

static int parser_parse_case_label(Parser *parser, ASTNode **out_value,
                                   ASTNode **out_high) {
  parser->in_case_label++;
  *out_value = parser_parse_expression(parser);
  parser->in_case_label--;
  *out_high = NULL;
  if (!*out_value) {
    parser_set_error(parser, "Expected constant expression after 'case'");
    return 0;
  }
  if (parser->current_token.type != TOKEN_DOT_DOT) {
    return 1;
  }
  parser_advance(parser);
  parser->in_case_label++;
  *out_high = parser_parse_expression(parser);
  parser->in_case_label--;
  if (!*out_high) {
    parser_set_error(parser, "Expected upper bound expression after '..'");
    ast_destroy_node(*out_value);
    *out_value = NULL;
    return 0;
  }
  return 1;
}

static ASTNode *parser_shared_case_label(Parser *parser, ASTNode *value,
                                         ASTNode *high,
                                         SourceLocation location) {
  ASTNode *body = ast_create_program();
  ASTNode *clause = body ? ast_create_case_clause(value, body, 0, location)
                         : NULL;
  if (!clause) {
    ast_destroy_node(body);
    ast_destroy_node(value);
    ast_destroy_node(high);
    parser_set_error(parser, "Memory allocation failed for switch case");
    return NULL;
  }
  if (high) {
    ((CaseClause *)clause->data)->value_high = high;
    ast_add_child(clause, high);
  }
  return clause;
}

static int parser_parse_case_labels(Parser *parser, ASTNode ***cases,
                                    size_t *case_count, ASTNode **value,
                                    ASTNode **high, SourceLocation *location) {
  if (!parser_parse_case_label(parser, value, high)) {
    return 0;
  }
  while (parser->current_token.type == TOKEN_COMMA) {
    ASTNode *shared = parser_shared_case_label(parser, *value, *high, *location);
    *value = *high = NULL;
    if (!shared) {
      return 0;
    }
    *cases = realloc(*cases, (*case_count + 1) * sizeof(ASTNode *));
    (*cases)[(*case_count)++] = shared;
    parser_advance(parser);
    parser_skip_newlines(parser);
    *location = parser_current_location(parser);
    if (!parser_parse_case_label(parser, value, high)) {
      return 0;
    }
  }
  return 1;
}

static ASTNode *parser_parse_switch_core(Parser *parser, int as_value) {
  if (!parser)
    return NULL;

  SourceLocation location = parser_current_location(parser);
  if (!parser_expect(parser, TOKEN_SWITCH)) {
    return NULL;
  }

  int subject_needs_block = 0;
  ASTNode *expression =
      parser_parse_condition(parser, "subject of 'switch'",
                             &subject_needs_block);
  if (!expression) {
    return NULL;
  }

  if (!parser_expect_subject_body(parser, "switch", subject_needs_block)) {
    ast_destroy_node(expression);
    return NULL;
  }

  ASTNode **cases = NULL;
  size_t case_count = 0;
  int seen_default = 0;

  while (parser->current_token.type != TOKEN_RBRACE &&
         parser->current_token.type != TOKEN_EOF) {
    while (parser->current_token.type == TOKEN_NEWLINE ||
           parser->current_token.type == TOKEN_SEMICOLON) {
      parser_advance(parser);
    }

    if (parser->current_token.type == TOKEN_RBRACE) {
      break;
    }

    int is_default = 0;
    ASTNode *case_value = NULL;
    ASTNode *case_high = NULL;
    SourceLocation case_loc = parser_current_location(parser);

    if (parser->current_token.type == TOKEN_CASE) {
      parser_advance(parser);
      if (!parser_parse_case_labels(parser, &cases, &case_count, &case_value,
                                    &case_high, &case_loc)) {
        break;
      }
    } else if (parser->current_token.type == TOKEN_DEFAULT) {
      if (seen_default) {
        parser_set_error(parser, "Only one default case is allowed");
        break;
      }
      seen_default = 1;
      is_default = 1;
      parser_advance(parser);
    } else {
      parser_set_error(parser, "Expected 'case' or 'default' in switch");
      break;
    }

    if (!parser_expect(parser, TOKEN_COLON)) {
      if (case_value)
        ast_destroy_node(case_value);
      if (case_high)
        ast_destroy_node(case_high);
      break;
    }

    ASTNode *case_body = ast_create_program();
    if (!case_body) {
      if (case_value)
        ast_destroy_node(case_value);
      if (case_high)
        ast_destroy_node(case_high);
      parser_set_error(parser, "Memory allocation failed for switch case");
      break;
    }

    Program *body_prog = (Program *)case_body->data;
    while (parser->current_token.type != TOKEN_EOF &&
           parser->current_token.type != TOKEN_CASE &&
           parser->current_token.type != TOKEN_DEFAULT &&
           parser->current_token.type != TOKEN_RBRACE) {
      if (parser->current_token.type == TOKEN_NEWLINE ||
          parser->current_token.type == TOKEN_SEMICOLON ||
          parser->current_token.type == TOKEN_COMMA) {
        if (parser->current_token.type == TOKEN_SEMICOLON && !as_value) {
          body_prog->tail_open = 0;
        }
        parser_advance(parser);
        continue;
      }

      int saved_arm = parser->bare_value_arm;
      parser->bare_value_arm = as_value;
      ASTNode *stmt = parser_parse_statement(parser);
      parser->bare_value_arm = saved_arm;
      if (stmt) {
        body_prog->tail_open = 1;
      }
      if (!stmt) {
        ast_destroy_node(case_body);
        if (case_value)
          ast_destroy_node(case_value);
        if (case_high)
          ast_destroy_node(case_high);
        for (size_t i = 0; i < case_count; i++)
          ast_destroy_node(cases[i]);
        free(cases);
        ast_destroy_node(expression);
        return NULL;
      }

      body_prog->declarations =
          realloc(body_prog->declarations,
                  (body_prog->declaration_count + 1) * sizeof(ASTNode *));
      body_prog->declarations[body_prog->declaration_count++] = stmt;
      ast_add_child(case_body, stmt);
    }

    ASTNode *case_node =
        ast_create_case_clause(case_value, case_body, is_default, case_loc);
    if (!case_node) {
      ast_destroy_node(case_body);
      if (case_value)
        ast_destroy_node(case_value);
      if (case_high)
        ast_destroy_node(case_high);
      parser_set_error(parser, "Failed to create switch case clause");
      break;
    }

    if (case_high) {
      ((CaseClause *)case_node->data)->value_high = case_high;
      ast_add_child(case_node, case_high);
    }

    cases = realloc(cases, (case_count + 1) * sizeof(ASTNode *));
    cases[case_count++] = case_node;
  }

  if (!parser_expect(parser, TOKEN_RBRACE)) {
    for (size_t i = 0; i < case_count; i++)
      ast_destroy_node(cases[i]);
    free(cases);
    ast_destroy_node(expression);
    return NULL;
  }

  ASTNode *switch_node =
      ast_create_switch_statement(expression, cases, case_count, location);
  free(cases);
  if (as_value && !seen_default) {
    parser_set_error_with_suggestion(
        parser, "A 'switch' used as a value needs a 'default'",
        "add 'default: ...' so every value of the subject gives a result");
    ast_destroy_node(switch_node);
    return NULL;
  }
  if (as_value) {
    return parser_make_value_scope(parser, switch_node, VALUE_SCOPE_SWITCH,
                                   NULL, location);
  }
  return switch_node;
}

static void parser_free_value_names(char **names, size_t count) {
  for (size_t i = 0; i < count; i++) {
    free(names[i]);
  }
  free(names);
}

static ASTNode *parser_spread_match_values(ASTNode *body, const char *payload,
                                           char **names, size_t count) {
  SourceLocation location = body->location;
  ASTNode **decls = calloc(count, sizeof(ASTNode *));
  ASTNode *block = body;
  Program *program = NULL;
  size_t made = 0;
  if (!decls) {
    return NULL;
  }
  for (size_t i = 0; i < count; i++) {
    char field[32];
    ASTNode *object = NULL;
    ASTNode *access = NULL;
    if (strcmp(names[i], "_") == 0) {
      continue;
    }
    snprintf(field, sizeof(field), "_%zu", i);
    object = ast_create_identifier(payload, location);
    access = object ? ast_create_member_access(object, field, location) : NULL;
    decls[made] =
        access ? ast_create_var_declaration(names[i], NULL, access, location)
               : NULL;
    if (!decls[made]) {
      ast_destroy_node(access ? access : object);
      for (size_t d = 0; d < made; d++) {
        ast_destroy_node(decls[d]);
      }
      free(decls);
      return NULL;
    }
    made++;
  }
  if (block->type != AST_PROGRAM) {
    block = ast_create_program();
    program = block ? (Program *)block->data : NULL;
    if (!program) {
      ast_destroy_node(block);
      for (size_t d = 0; d < made; d++) {
        ast_destroy_node(decls[d]);
      }
      free(decls);
      return NULL;
    }
    block->location = location;
    program->declarations = malloc(sizeof(ASTNode *));
    if (!program->declarations) {
      ast_destroy_node(block);
      for (size_t d = 0; d < made; d++) {
        ast_destroy_node(decls[d]);
      }
      free(decls);
      return NULL;
    }
    program->declarations[0] = body;
    program->declaration_count = 1;
    ast_add_child(block, body);
  }
  program = (Program *)block->data;
  {
    size_t total = made + program->declaration_count;
    size_t children = made + block->child_count;
    ASTNode **statements = malloc((total ? total : 1) * sizeof(ASTNode *));
    ASTNode **kids = malloc((children ? children : 1) * sizeof(ASTNode *));
    if (!statements || !kids) {
      free(statements);
      free(kids);
      for (size_t d = 0; d < made; d++) {
        ast_destroy_node(decls[d]);
      }
      free(decls);
      return NULL;
    }
    memcpy(statements, decls, made * sizeof(ASTNode *));
    memcpy(statements + made, program->declarations,
           program->declaration_count * sizeof(ASTNode *));
    memcpy(kids, decls, made * sizeof(ASTNode *));
    memcpy(kids + made, block->children, block->child_count * sizeof(ASTNode *));
    free(program->declarations);
    if (block->children == block->child_capacity_owner) {
      free(block->children);
    }
    program->declarations = statements;
    program->declaration_count = total;
    block->children = kids;
    block->child_count = children;
    block->child_capacity = children;
    block->child_capacity_owner = kids;
  }
  free(decls);
  return block;
}

static char *parser_join_qualifier(const char *qualifier, const char *name) {
  size_t length = (qualifier ? strlen(qualifier) + 1 : 0) + strlen(name) + 1;
  char *joined = malloc(length);
  if (joined) {
    snprintf(joined, length, "%s%s%s", qualifier ? qualifier : "",
             qualifier ? "." : "", name);
  }
  return joined;
}

static ASTNode *parser_try_arm_block(ASTNode *statement, int is_value) {
  ASTNode *block = parser_open_block_around(statement);
  if (block && block->type == AST_PROGRAM && block->data) {
    ((Program *)block->data)->tail_open = is_value;
  }
  return block;
}

static ASTNode *parser_try_return(const char *variant, const char *binding,
                                  SourceLocation location) {
  ASTNode *value = NULL;
  if (binding) {
    ASTNode *carried = ast_create_identifier(binding, location);
    value = ast_create_call_expression(variant, &carried, 1, location);
  } else {
    value = ast_create_identifier(variant, location);
  }
  return ast_create_implicit_return(value, RETURN_WRITTEN, location);
}

static ASTNode *parser_parse_try_expression(Parser *parser) {
  SourceLocation location = parser_current_location(parser);
  MatchArm arms[4];
  ASTNode *operand = NULL;
  ASTNode *node = NULL;
  parser_advance(parser);
  operand = parser_parse_unary_expression(parser);
  if (!operand) {
    if (!parser->has_error) {
      parser_set_error(parser, "Expected an expression after 'try'");
    }
    return NULL;
  }
  memset(arms, 0, sizeof(arms));
  arms[0].variant_name = "Ok";
  arms[0].binding_name = "__try_value";
  arms[0].body = parser_try_arm_block(
      ast_create_identifier("__try_value", location), 1);
  arms[1].variant_name = "Err";
  arms[1].binding_name = "__try_error";
  arms[1].body = parser_try_arm_block(
      parser_try_return("Err", "__try_error", location), 0);
  arms[2].variant_name = "Some";
  arms[2].binding_name = "__try_value";
  arms[2].body = parser_try_arm_block(
      ast_create_identifier("__try_value", location), 1);
  arms[3].variant_name = "None";
  arms[3].body =
      parser_try_arm_block(parser_try_return("None", NULL, location), 0);
  for (size_t i = 0; i < 4; i++) {
    arms[i].binding_count = arms[i].binding_name ? 1 : 0;
  }
  node = ast_create_match_statement(operand, arms, 4, location);
  if (!node) {
    return NULL;
  }
  ((MatchStatement *)node->data)->is_try = 1;
  return parser_make_value_scope(parser, node, VALUE_SCOPE_MATCH, NULL,
                                 location);
}

static ASTNode *parser_parse_match_core(Parser *parser, int is_expression) {
  if (!parser)
    return NULL;

  SourceLocation location = parser_current_location(parser);
  if (!parser_expect(parser, TOKEN_MATCH))
    return NULL;

  int subject_needs_block = 0;
  ASTNode *expr =
      parser_parse_condition(parser, "subject of 'match'", &subject_needs_block);
  if (!expr)
    return NULL;
  if (!parser_expect_subject_body(parser, "match", subject_needs_block)) {
    ast_destroy_node(expr);
    return NULL;
  }

  MatchArm *arms = NULL;
  size_t arm_count = 0;
  int seen_default = 0;

  while (parser->current_token.type != TOKEN_RBRACE &&
         parser->current_token.type != TOKEN_EOF && !parser->has_error) {
    while (parser->current_token.type == TOKEN_NEWLINE ||
           parser->current_token.type == TOKEN_SEMICOLON)
      parser_advance(parser);
    if (parser->current_token.type == TOKEN_RBRACE)
      break;

    MatchArm arm = {0};
    char **value_names = NULL;
    size_t value_name_count = 0;

    if (parser->current_token.type == TOKEN_DEFAULT) {
      if (seen_default) {
        parser_set_error(parser, "Only one default arm is allowed in match");
        break;
      }
      seen_default = 1;
      arm.is_default = 1;
      arm.variant_name = strdup("default");
      parser_advance(parser);
    } else if (parser->current_token.type == TOKEN_CASE) {
      parser_advance(parser);
      if (!parser_is_identifier_like(parser->current_token.type)) {
        parser_set_error_with_suggestion(
            parser, "Expected variant name after 'case' in match",
            "'match' takes the variants of an enum, as in `case Circle(r):`; "
            "to branch on a number, use `switch (x) { case 1: { ... } "
            "default: { ... } }`");
        break;
      }
      arm.variant_name = strdup(parser->current_token.value);
      parser_advance(parser);
      while (parser->current_token.type == TOKEN_DOT &&
             parser_is_identifier_like(parser->peek_token.type)) {
        char *longer = parser_join_qualifier(arm.qualifier, arm.variant_name);
        free(arm.qualifier);
        free(arm.variant_name);
        arm.qualifier = longer;
        parser_advance(parser);
        arm.variant_name = strdup(parser->current_token.value);
        parser_advance(parser);
      }

      if (parser->current_token.type == TOKEN_LPAREN) {
        parser_advance(parser);
        if (!parser_is_identifier_like(parser->current_token.type)) {
          parser_set_error(parser, "Expected binding name in match arm");
          free(arm.variant_name);
          break;
        }
        arm.binding_name = strdup(parser->current_token.value);
        arm.binding_count = 1;
        parser_advance(parser);
        while (parser->current_token.type == TOKEN_COMMA) {
          char **grown = NULL;
          parser_advance(parser);
          if (!parser_is_identifier_like(parser->current_token.type)) {
            parser_set_error(parser, "Expected binding name in match arm");
            break;
          }
          if (value_name_count == 0) {
            value_names = malloc(sizeof(char *));
            if (!value_names) {
              parser_set_error(parser, "Out of memory in match arm");
              break;
            }
            value_names[value_name_count++] = arm.binding_name;
            arm.binding_name = strdup("__values");
          }
          grown = realloc(value_names, (value_name_count + 1) * sizeof(char *));
          if (!grown) {
            parser_set_error(parser, "Out of memory in match arm");
            break;
          }
          value_names = grown;
          value_names[value_name_count++] = strdup(parser->current_token.value);
          arm.binding_count = value_name_count;
          parser_advance(parser);
        }
        if (parser->has_error || !parser_expect(parser, TOKEN_RPAREN)) {
          parser_free_value_names(value_names, value_name_count);
          free(arm.binding_name);
          free(arm.variant_name);
          break;
        }
      }
    } else {
      parser_set_error_with_suggestion(
          parser, "Expected 'case' or 'default' in match",
          "each arm is `case Variant(binding): { ... }`, and `default: { "
          "... }` takes the rest; to branch on a number, use `switch (x) { "
          "case 1: { ... } default: { ... } }`");
      break;
    }

    if (!parser_expect(parser, TOKEN_COLON)) {
      parser_free_value_names(value_names, value_name_count);
      free(arm.binding_name);
      free(arm.variant_name);
      break;
    }

    arm.body = parser_parse_branch(parser, is_expression, is_expression);
    if (!arm.body) {
      if (!parser->has_error)
        parser_set_error(parser, "Expected a body in match arm");
      parser_free_value_names(value_names, value_name_count);
      free(arm.binding_name);
      free(arm.variant_name);
      break;
    }
    if (value_name_count > 0) {
      ASTNode *spread = parser_spread_match_values(
          arm.body, arm.binding_name, value_names, value_name_count);
      parser_free_value_names(value_names, value_name_count);
      if (!spread) {
        parser_set_error(parser, "Out of memory in match arm");
        ast_destroy_node(arm.body);
        free(arm.binding_name);
        free(arm.variant_name);
        break;
      }
      arm.body = spread;
    }

    MatchArm *new_arms = realloc(arms, (arm_count + 1) * sizeof(MatchArm));
    if (!new_arms) {
      parser_set_error(parser, "Out of memory in match statement");
      ast_destroy_node(arm.body);
      free(arm.binding_name);
      free(arm.variant_name);
      break;
    }
    arms = new_arms;
    arms[arm_count++] = arm;

    if (parser->current_token.type == TOKEN_COMMA)
      parser_advance(parser);

    while (parser->current_token.type == TOKEN_NEWLINE ||
           parser->current_token.type == TOKEN_SEMICOLON)
      parser_advance(parser);
  }

  if (parser->has_error) {
    for (size_t i = 0; i < arm_count; i++) {
      free(arms[i].variant_name);
      free(arms[i].binding_name);
      ast_destroy_node(arms[i].body);
    }
    free(arms);
    ast_destroy_node(expr);
    return NULL;
  }

  if (!parser_expect(parser, TOKEN_RBRACE)) {
    for (size_t i = 0; i < arm_count; i++) {
      free(arms[i].variant_name);
      free(arms[i].binding_name);
      ast_destroy_node(arms[i].body);
    }
    free(arms);
    ast_destroy_node(expr);
    return NULL;
  }

  ASTNode *node = ast_create_match_statement(expr, arms, arm_count, location);
  for (size_t i = 0; i < arm_count; i++) {
    free(arms[i].variant_name);
    free(arms[i].qualifier);
    free(arms[i].binding_name);
  }
  free(arms);
  if (is_expression) {
    return parser_make_value_scope(parser, node, VALUE_SCOPE_MATCH, NULL,
                                   location);
  }
  return node;
}

ASTNode *parser_parse_match_statement(Parser *parser) {
  return parser_parse_match_core(parser, 0);
}

ASTNode *parser_parse_match_expression(Parser *parser) {
  return parser_parse_match_core(parser, 1);
}

ASTNode *parser_parse_block(Parser *parser) {
  if (!parser)
    return NULL;

  if (!parser_expect(parser, TOKEN_LBRACE)) {
    return NULL;
  }

  if (parser->brace_depth >= parser_max_depth) {
    parser_report_block_too_deep(parser);
    return NULL;
  }

  ASTNode *block = ast_create_program();
  if (!block)
    return NULL;

  Program *block_data = (Program *)block->data;

  const int body_depth = parser->brace_depth;
  int saved_blocked = parser->loop_else_blocked;
  int saved_arm = parser->bare_value_arm;
  parser->loop_else_blocked = 0;
  parser->bare_value_arm = 0;

  while (parser->current_token.type != TOKEN_RBRACE &&
         parser->current_token.type != TOKEN_EOF) {

    if (parser->current_token.type == TOKEN_NEWLINE ||
        parser->current_token.type == TOKEN_SEMICOLON) {
      if (parser->current_token.type == TOKEN_SEMICOLON) {
        block_data->tail_open = 0;
      }
      parser_advance(parser);
      continue;
    }

    ASTNode *stmt = parser_parse_statement(parser);
    if (stmt) {
      block_data->declarations =
          realloc(block_data->declarations,
                  (block_data->declaration_count + 1) * sizeof(ASTNode *));
      if (block_data->declarations) {
        block_data->declarations[block_data->declaration_count] = stmt;
        block_data->declaration_count++;
        ast_add_child(block, stmt);
      }

      block_data->tail_open =
          parser->current_token.type != TOKEN_SEMICOLON &&
          parser->previous_token_type != TOKEN_SEMICOLON;

      if (stmt->type != AST_DEFER_STATEMENT &&
          (parser->current_token.type == TOKEN_SEMICOLON ||
           parser->current_token.type == TOKEN_NEWLINE)) {
        parser_expect_statement_end(parser);
      }
      if (parser->has_error) {
        parser_recover_in_block(parser, body_depth);
        parser->has_error = 0;
        free(parser->error_message);
        parser->error_message = NULL;
      }
    } else {
      if (!parser->has_error)
        parser_set_error(parser, "Expected a statement");
      parser_recover_in_block(parser, body_depth);
      parser->has_error = 0;
      free(parser->error_message);
      parser->error_message = NULL;
    }
  }

  parser->loop_else_blocked = saved_blocked;
  parser->bare_value_arm = saved_arm;

  if (parser->current_token.type == TOKEN_RBRACE) {
    block->location = parser_current_location(parser);
  }
  if (!parser_expect(parser, TOKEN_RBRACE)) {
    ast_destroy_node(block);
    return NULL;
  }

  return block;
}

ASTNode *parser_parse_method_declaration(Parser *parser) {
  if (!parser)
    return NULL;

  SourceLocation location = parser_current_location(parser);
  if (!parser_expect(parser, TOKEN_METHOD)) {
    return NULL;
  }

  if (!parser_names_member(&parser->current_token)) {
    parser_set_error(parser, "Expected method name after 'method'");
    return NULL;
  }

  char *method_name = strdup(parser->current_token.value);
  parser_advance(parser);

  if (!parser_expect(parser, TOKEN_LPAREN)) {
    free(method_name);
    return NULL;
  }

  char **param_names = NULL;
  char **param_types = NULL;
  size_t param_count = 0;

  if (!parser_parse_parameter_list(parser, &param_names, &param_types,
                                   &param_count)) {
    free(method_name);
    return NULL;
  }

  if (!parser_expect(parser, TOKEN_RPAREN)) {
    for (size_t i = 0; i < param_count; i++) {
      free(param_names[i]);
      free(param_types[i]);
    }
    free(param_names);
    free(param_types);
    free(method_name);
    return NULL;
  }

  char *return_type = NULL;
  if (parser->current_token.type == TOKEN_ARROW ||
      parser->current_token.type == TOKEN_COLON) {
    parser_advance(parser);

    return_type = parser_parse_type_annotation(parser);
    if (!return_type) {
      if (!parser->has_error) {
        parser_set_error(parser, "Expected return type after return separator");
      }
      for (size_t i = 0; i < param_count; i++) {
        free(param_names[i]);
        free(param_types[i]);
      }
      free(param_names);
      free(param_types);
      free(method_name);
      return NULL;
    }
  }

  ParsedEffectClauses effect_clauses;
  if (!parser_parse_effect_clauses(parser, &effect_clauses)) {
    for (size_t i = 0; i < param_count; i++) {
      free(param_names[i]);
      free(param_types[i]);
    }
    free(param_names);
    free(param_types);
    free(method_name);
    free(return_type);
    return NULL;
  }

  ASTNode *body = NULL;
  parser_reach_open_brace(parser);
  if (parser->current_token.type == TOKEN_LBRACE) {
    body = parser_parse_block(parser);
    if (!body && parser->has_error) {
      for (size_t i = 0; i < param_count; i++) {
        free(param_names[i]);
        free(param_types[i]);
      }
      free(param_names);
      free(param_types);
      free(method_name);
      free(return_type);
      parser_free_effect_clauses(&effect_clauses);
      return NULL;
    }
    int method_must_yield = 0;
    parser_sink_function_body(parser, body, method_name, return_type, 0,
                              &method_must_yield);
  } else {
    parser_set_error(parser, "Expected method body ('{')");
    for (size_t i = 0; i < param_count; i++) {
      free(param_names[i]);
      free(param_types[i]);
    }
    free(param_names);
    free(param_types);
    free(method_name);
    free(return_type);
    parser_free_effect_clauses(&effect_clauses);
    return NULL;
  }

  ASTNode *method_decl = ast_create_node(AST_METHOD_DECLARATION, location);
  if (!method_decl) {
    for (size_t i = 0; i < param_count; i++) {
      free(param_names[i]);
      free(param_types[i]);
    }
    free(param_names);
    free(param_types);
    free(method_name);
    free(return_type);
    parser_free_effect_clauses(&effect_clauses);
    if (body)
      ast_destroy_node(body);
    return NULL;
  }

  FunctionDeclaration *method_data = calloc(1, sizeof(FunctionDeclaration));
  if (!method_data) {
    for (size_t i = 0; i < param_count; i++) {
      free(param_names[i]);
      free(param_types[i]);
    }
    free(param_names);
    free(param_types);
    free(method_name);
    free(return_type);
    parser_free_effect_clauses(&effect_clauses);
    if (body)
      ast_destroy_node(body);
    ast_destroy_node(method_decl);
    return NULL;
  }
  memset(method_data, 0, sizeof(FunctionDeclaration));
  if (!parser_apply_effect_clauses(method_data, &effect_clauses)) {
    parser_set_error(parser, "Memory allocation failed for effect clauses");
  }
  parser_free_effect_clauses(&effect_clauses);

  method_data->name = (char *)string_intern(method_name);
  method_data->return_type =
      return_type ? (char *)string_intern(return_type) : NULL;
  method_data->parameter_count = param_count;
  method_data->body = body;

  if (param_count > 0) {
    method_data->parameter_names = malloc(param_count * sizeof(char *));
    method_data->parameter_types = malloc(param_count * sizeof(char *));

    for (size_t i = 0; i < param_count; i++) {
      method_data->parameter_names[i] = (char *)string_intern(param_names[i]);
      method_data->parameter_types[i] = (char *)string_intern(param_types[i]);
    }
  } else {
    method_data->parameter_names = NULL;
    method_data->parameter_types = NULL;
  }

  method_decl->data = method_data;

  if (body) {
    ast_add_child(method_decl, body);
  }

  free(method_name);
  free(return_type);
  for (size_t i = 0; i < param_count; i++) {
    free(param_names[i]);
    free(param_types[i]);
  }
  free(param_names);
  free(param_types);

  return method_decl;
}
