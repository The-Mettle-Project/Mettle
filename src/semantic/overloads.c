#include "overloads.h"
#include "common.h"
#include "string_intern.h"
#include "symbol_table.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static OverloadSet *g_sets = NULL;
static size_t g_set_count = 0;
static size_t *g_set_slots = NULL;
static size_t g_set_slot_count = 0;

typedef struct {
  const char *written;
  const char *actual;
} RenamedFunction;

static RenamedFunction *g_renamed = NULL;
static size_t g_renamed_count = 0;

void overloads_reset(void) {
  for (size_t i = 0; i < g_set_count; i++) {
    free(g_sets[i].members);
  }
  free(g_sets);
  free(g_set_slots);
  free(g_renamed);
  g_sets = NULL;
  g_set_slots = NULL;
  g_renamed = NULL;
  g_set_count = 0;
  g_set_slot_count = 0;
  g_renamed_count = 0;
}

static size_t set_slot(const char *name) {
  size_t mask = g_set_slot_count - 1;
  size_t at = mettle_fnv1a_hash(name) & mask;
  while (g_set_slots[at] && strcmp(g_sets[g_set_slots[at] - 1].name, name)) {
    at = (at + 1) & mask;
  }
  return at;
}

const OverloadSet *overloads_find(const char *name) {
  size_t at;
  if (!name || !g_set_slot_count) {
    return NULL;
  }
  at = set_slot(name);
  return g_set_slots[at] ? &g_sets[g_set_slots[at] - 1] : NULL;
}

const char *overloads_written_name(const char *name) {
  for (size_t i = 0; name && i < g_renamed_count; i++) {
    if (strcmp(g_renamed[i].actual, name) == 0) {
      return g_renamed[i].written;
    }
  }
  return NULL;
}

static OverloadSet *add_set(const char *name) {
  size_t at;
  OverloadSet *grown;
  if ((g_set_count + 1) * 2 > g_set_slot_count) {
    size_t slots = g_set_slot_count ? g_set_slot_count * 2 : 64;
    size_t *wider = calloc(slots, sizeof(size_t));
    if (!wider) {
      return NULL;
    }
    free(g_set_slots);
    g_set_slots = wider;
    g_set_slot_count = slots;
    for (size_t i = 0; i < g_set_count; i++) {
      g_set_slots[set_slot(g_sets[i].name)] = i + 1;
    }
  }
  at = set_slot(name);
  if (g_set_slots[at]) {
    return &g_sets[g_set_slots[at] - 1];
  }
  grown = realloc(g_sets, (g_set_count + 1) * sizeof(OverloadSet));
  if (!grown) {
    return NULL;
  }
  g_sets = grown;
  memset(&g_sets[g_set_count], 0, sizeof(OverloadSet));
  g_sets[g_set_count].name = string_intern(name);
  g_set_slots[at] = ++g_set_count;
  return &g_sets[g_set_count - 1];
}

static const FunctionDeclaration *function_of(const ASTNode *node) {
  const FunctionDeclaration *fd =
      node && node->type == AST_FUNCTION_DECLARATION
          ? (const FunctionDeclaration *)node->data
          : NULL;
  return fd && fd->name ? fd : NULL;
}

static int is_word(char c) { return isalnum((unsigned char)c) || c == '_'; }

static size_t append_parameter(char *out, size_t used, size_t capacity,
                               const FunctionDeclaration *fd,
                               const char *type) {
  size_t i = 0;
  while (type && type[i] && used + 24 < capacity) {
    size_t run = 0;
    int param = -1;
    while (is_word(type[i + run])) {
      run++;
    }
    for (size_t p = 0; run > 0 && p < fd->type_param_count && param < 0; p++) {
      if (strlen(fd->type_params[p]) == run &&
          strncmp(fd->type_params[p], type + i, run) == 0) {
        param = (int)p;
      }
    }
    if (param >= 0) {
      used += (size_t)snprintf(out + used, capacity - used, "$%d", param);
      i += run;
      continue;
    }
    run = run ? run : 1;
    for (size_t c = 0; c < run && used + 2 < capacity; c++) {
      if (type[i + c] != ' ') {
        out[used++] = type[i + c];
      }
    }
    i += run;
  }
  out[used] = '\0';
  return used;
}

static const char *signature_of(const FunctionDeclaration *fd) {
  size_t capacity = 64;
  size_t used = 0;
  char *text;
  const char *kept;
  for (size_t i = 0; i < fd->parameter_count; i++) {
    capacity += (fd->parameter_types[i] ? strlen(fd->parameter_types[i]) : 0) *
                    2 +
                32;
  }
  text = malloc(capacity);
  if (!text) {
    return "";
  }
  used = (size_t)snprintf(text, capacity, "%s",
                          fd->type_param_count ? "<>" : "");
  for (size_t i = 0; i < fd->parameter_count; i++) {
    if (i > 0 && used + 2 < capacity) {
      text[used++] = ',';
    }
    used = append_parameter(text, used, capacity, fd, fd->parameter_types[i]);
  }
  text[used] = '\0';
  kept = string_intern(text);
  free(text);
  return kept;
}

static const char *separate_name(const char *name, const char *signature) {
  size_t length = strlen(name) + strlen(signature) * 4 + 16;
  char *text = malloc(length);
  size_t used;
  const char *kept;
  if (!text) {
    return name;
  }
  used = (size_t)snprintf(text, length, "%s__for", name);
  for (const char *p = signature; *p; p++) {
    if (p == signature || *p == ',') {
      text[used++] = '_';
      if (*p == ',') {
        continue;
      }
    }
    if (*p == '*') {
      used += (size_t)snprintf(text + used, length - used, "_ptr");
    } else if (*p == '$') {
      text[used++] = 'T';
    } else {
      text[used++] = is_word(*p) ? *p : '_';
    }
  }
  text[used] = '\0';
  kept = string_intern(text);
  free(text);
  return kept;
}

static int may_be_overloaded(const FunctionDeclaration *fd) {
  return !fd->is_extern && !fd->is_kernel && !fd->is_interrupt &&
         !fd->is_naked && !fd->is_test && !fd->is_rule && !fd->rewrite_role &&
         fd->meta_role == META_ROLE_NONE && strcmp(fd->name, "main") != 0;
}

typedef struct {
  const char *name;
  ASTNode *node;
  size_t position;
} NamedFunction;

static int named_function_order(const void *a, const void *b) {
  const NamedFunction *x = (const NamedFunction *)a;
  const NamedFunction *y = (const NamedFunction *)b;
  int order = strcmp(x->name, y->name);
  if (order != 0) {
    return order;
  }
  return x->position < y->position ? -1 : x->position > y->position;
}

static int forward_declarations_are_defined(const NamedFunction *group,
                                            size_t count) {
  for (size_t i = 0; i < count; i++) {
    const FunctionDeclaration *fd = function_of(group[i].node);
    int defined = fd->body != NULL;
    for (size_t j = 0; j < count && !defined; j++) {
      const FunctionDeclaration *other = function_of(group[j].node);
      defined = other->body && signature_of(other) == signature_of(fd);
    }
    if (!defined) {
      return 0;
    }
  }
  return 1;
}

static int group_is_overloaded(const NamedFunction *group, size_t count) {
  const char *first = NULL;
  int plain = 0;
  int generic = 0;
  int differs = 0;
  for (size_t i = 0; i < count; i++) {
    const FunctionDeclaration *fd = function_of(group[i].node);
    const char *signature = signature_of(fd);
    if (!may_be_overloaded(fd)) {
      return 0;
    }
    plain += fd->type_param_count == 0;
    generic += fd->type_param_count > 0;
    differs = differs || (first && first != signature);
    first = first ? first : signature;
  }
  return differs && (plain + generic) > 1 &&
         forward_declarations_are_defined(group, count);
}

static void add_overload(OverloadSet *set, FunctionDeclaration *fd) {
  const char *signature = signature_of(fd);
  const char *actual = separate_name(set->name, signature);
  Overload *grown;
  RenamedFunction *renamed;
  fd->overload_name = set->name;
  fd->name = (char *)actual;
  for (size_t i = 0; i < set->count; i++) {
    if (set->members[i].name == actual) {
      return;
    }
  }
  grown = realloc(set->members, (set->count + 1) * sizeof(Overload));
  renamed = realloc(g_renamed, (g_renamed_count + 1) * sizeof(RenamedFunction));
  if (renamed) {
    g_renamed = renamed;
    g_renamed[g_renamed_count].written = set->name;
    g_renamed[g_renamed_count++].actual = actual;
  }
  if (!grown) {
    return;
  }
  set->members = grown;
  set->members[set->count].name = actual;
  set->members[set->count].signature = signature;
  set->members[set->count].type_param_count = fd->type_param_count;
  set->members[set->count++].parameter_count = fd->parameter_count;
}

int overloads_separate(ASTNode *program) {
  Program *prog = program ? (Program *)program->data : NULL;
  NamedFunction *functions;
  size_t count = 0;
  if (!prog || prog->declaration_count == 0) {
    return 1;
  }
  functions = malloc(prog->declaration_count * sizeof(NamedFunction));
  if (!functions) {
    return 0;
  }
  for (size_t i = 0; i < prog->declaration_count; i++) {
    const FunctionDeclaration *fd = function_of(prog->declarations[i]);
    if (fd && !fd->overload_name) {
      functions[count].name = fd->name;
      functions[count].node = prog->declarations[i];
      functions[count++].position = i;
    }
  }
  qsort(functions, count, sizeof(NamedFunction), named_function_order);
  for (size_t at = 0; at < count;) {
    size_t end = at + 1;
    while (end < count && strcmp(functions[end].name, functions[at].name) == 0) {
      end++;
    }
    if (overloads_find(functions[at].name) ||
        (end - at > 1 && group_is_overloaded(functions + at, end - at))) {
      OverloadSet *set = add_set(functions[at].name);
      for (size_t i = at; set && i < end; i++) {
        add_overload(set, (FunctionDeclaration *)functions[i].node->data);
      }
    }
    at = end;
  }
  free(functions);
  return 1;
}

const char *operator_method_name(const char *op, int is_unary) {
  static const struct {
    const char *op;
    const char *name;
  } BINARY[] = {{"+", "add"},     {"-", "sub"},     {"*", "mul"},
                {"/", "div"},     {"%", "rem"},     {"&", "bit_and"},
                {"|", "bit_or"},  {"^", "bit_xor"}, {"<<", "shl"},
                {">>", "shr"},    {"==", "eq"},     {"!=", "eq"},
                {"<", "cmp"},     {"<=", "cmp"},    {">", "cmp"},
                {">=", "cmp"}},
    UNARY[] = {{"-", "neg"}, {"~", "bit_not"}};
  size_t count = is_unary ? sizeof(UNARY) / sizeof(UNARY[0])
                          : sizeof(BINARY) / sizeof(BINARY[0]);
  for (size_t i = 0; op && i < count; i++) {
    if (strcmp(is_unary ? UNARY[i].op : BINARY[i].op, op) == 0) {
      return is_unary ? UNARY[i].name : BINARY[i].name;
    }
  }
  return NULL;
}

static int names_its_operand(const char *name, size_t stem,
                             const FunctionDeclaration *fd) {
  for (size_t i = 0; i < fd->parameter_count && i < 2; i++) {
    const char *type = fd->parameter_types[i];
    size_t length = 0;
    while (type && (isalnum((unsigned char)type[length]) ||
                    type[length] == '_')) {
      length++;
    }
    if (length == stem && strncmp(type, name, stem) == 0) {
      return 1;
    }
  }
  return 0;
}

static int ends_with_operator(const char *name, const FunctionDeclaration *fd) {
  static const char *const NAMES[] = {
      "add", "sub", "mul", "div", "rem",     "bit_and", "bit_or", "bit_xor",
      "shl", "shr", "eq",  "cmp", "neg",     "bit_not", "index",  "index__ptr"};
  size_t length = strlen(name);
  for (size_t i = 0; i < sizeof(NAMES) / sizeof(NAMES[0]); i++) {
    size_t tail = strlen(NAMES[i]);
    if (length > tail + 1 && name[length - tail - 1] == '_' &&
        strcmp(name + length - tail, NAMES[i]) == 0 &&
        names_its_operand(name, length - tail - 1, fd)) {
      return 1;
    }
  }
  return 0;
}

int overloads_declare_operators(const Program *program) {
  for (size_t i = 0; program && i < program->declaration_count; i++) {
    const FunctionDeclaration *fd = function_of(program->declarations[i]);
    if (fd && ends_with_operator(
                  fd->overload_name ? fd->overload_name : fd->name, fd)) {
      return 1;
    }
  }
  return 0;
}

static int become_made(ASTNode *node, ASTNode *made) {
  if (!made) {
    return 0;
  }
  free(node->data);
  free(node->children);
  node->type = made->type;
  node->data = made->data;
  node->children = made->children;
  node->child_count = made->child_count;
  node->child_capacity = made->child_capacity;
  node->child_capacity_owner = made->child_capacity_owner;
  node->resolved_type = NULL;
  free(made);
  return 1;
}

int operator_become_call(ASTNode *expression, const char *function,
                         int through_pointer) {
  SourceLocation at = expression->location;
  ASTNode *made = NULL;
  if (expression->type == AST_BINARY_EXPRESSION) {
    BinaryExpression *binary = (BinaryExpression *)expression->data;
    const char *op = binary->operator;
    const char *method = operator_method_name(op, 0);
    ASTNode *arguments[2] = {binary->left, binary->right};
    made = ast_create_call_expression(function, arguments, 2, at);
    if (made && strcmp(op, "!=") == 0) {
      made = ast_create_unary_expression("!", made, at);
    } else if (made && strcmp(method, "cmp") == 0) {
      made = ast_create_binary_expression(
          made, op, ast_create_number_literal(0, at, 10), at);
    }
  } else if (expression->type == AST_UNARY_EXPRESSION) {
    UnaryExpression *unary = (UnaryExpression *)expression->data;
    made = ast_create_call_expression(function, &unary->operand, 1, at);
  } else if (expression->type == AST_INDEX_EXPRESSION) {
    ArrayIndexExpression *index = (ArrayIndexExpression *)expression->data;
    ASTNode *arguments[2] = {index->array, index->index};
    if (through_pointer) {
      arguments[0] = ast_create_unary_expression("&", index->array,
                                                 index->array->location);
    }
    made = ast_create_call_expression(function, arguments, 2, at);
    if (made && through_pointer) {
      made = ast_create_unary_expression("*", made, at);
    }
  }
  return become_made(expression, made);
}
