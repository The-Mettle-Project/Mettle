#include "generic_forms.h"
#include "common.h"
#include "string_intern.h"
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FORM_MAX_DEPTH 64

typedef enum { FORM_GENERIC, FORM_ALIAS, FORM_TEMPLATE, FORM_CONSTANT } FormKind;

typedef struct {
  const char *name;
  FormKind kind;
  const char **params;
  const char **defaults;
  size_t param_count;
  const char *meaning;
  long long value;
} Form;

typedef struct {
  char *text;
  size_t length;
  size_t capacity;
} FormText;

typedef struct {
  ErrorReporter *reporter;
  const char **shadowed;
  size_t shadowed_count;
  SourceLocation location;
  int failed;
} FormContext;

static Form *g_forms = NULL;
static size_t g_form_count = 0;
static size_t *g_form_slots = NULL;
static size_t g_form_slot_count = 0;

static int is_word(char c) { return isalnum((unsigned char)c) || c == '_'; }

static int starts_word(char c) { return isalpha((unsigned char)c) || c == '_'; }

static size_t word_hash(const char *name, size_t length) {
  size_t hash = 1469598103934665603ull;
  for (size_t i = 0; i < length; i++) {
    hash = (hash ^ (unsigned char)name[i]) * 1099511628211ull;
  }
  return hash ^ (hash >> 29);
}

static size_t form_slot(const char *name, size_t length) {
  size_t mask = g_form_slot_count - 1;
  size_t at = word_hash(name, length) & mask;
  while (g_form_slots[at]) {
    const char *held = g_forms[g_form_slots[at] - 1].name;
    if (strncmp(held, name, length) == 0 && held[length] == '\0') {
      break;
    }
    at = (at + 1) & mask;
  }
  return at;
}

static Form *find_form(const char *name, size_t length) {
  size_t at;
  if (!g_form_slot_count) {
    return NULL;
  }
  at = form_slot(name, length);
  return g_form_slots[at] ? &g_forms[g_form_slots[at] - 1] : NULL;
}

static int grow_form_slots(void) {
  size_t slots = g_form_slot_count ? g_form_slot_count * 2 : 256;
  size_t *grown = calloc(slots, sizeof(size_t));
  if (!grown) {
    return 0;
  }
  free(g_form_slots);
  g_form_slots = grown;
  g_form_slot_count = slots;
  for (size_t i = 0; i < g_form_count; i++) {
    g_form_slots[form_slot(g_forms[i].name, strlen(g_forms[i].name))] = i + 1;
  }
  return 1;
}

static Form *add_form(const char *name, FormKind kind) {
  size_t at;
  if ((g_form_count + 1) * 2 > g_form_slot_count && !grow_form_slots()) {
    return NULL;
  }
  at = form_slot(name, strlen(name));
  if (!g_form_slots[at]) {
    Form *grown = realloc(g_forms, (g_form_count + 1) * sizeof(Form));
    if (!grown) {
      return NULL;
    }
    g_forms = grown;
    g_form_slots[at] = ++g_form_count;
  }
  Form *form = &g_forms[g_form_slots[at] - 1];
  memset(form, 0, sizeof(*form));
  form->name = string_intern(name);
  form->kind = kind;
  return form;
}

static const char **keep_names(char **names, size_t count) {
  const char **kept = names ? calloc(count + 1, sizeof(char *)) : NULL;
  for (size_t i = 0; kept && i < count; i++) {
    kept[i] = names[i] ? string_intern(names[i]) : NULL;
  }
  return kept;
}

static void add_generic_form(const char *name, FormKind kind, char **params,
                             char **defaults, size_t count,
                             const char *meaning) {
  Form *form = name ? add_form(name, kind) : NULL;
  if (form) {
    form->params = keep_names(params, count);
    form->defaults = keep_names(defaults, count);
    form->param_count = count;
    form->meaning = meaning ? string_intern(meaning) : NULL;
  }
}

void generic_forms_reset(void) {
  for (size_t i = 0; i < g_form_count; i++) {
    free((void *)g_forms[i].params);
    free((void *)g_forms[i].defaults);
  }
  free(g_forms);
  free(g_form_slots);
  g_forms = NULL;
  g_form_slots = NULL;
  g_form_count = 0;
  g_form_slot_count = 0;
}

static int fold_operator(const char *op, long long a, long long b,
                         long long *out) {
  if (strcmp(op, "+") == 0) {
    *out = (long long)((unsigned long long)a + (unsigned long long)b);
  } else if (strcmp(op, "-") == 0) {
    *out = (long long)((unsigned long long)a - (unsigned long long)b);
  } else if (strcmp(op, "*") == 0) {
    *out = (long long)((unsigned long long)a * (unsigned long long)b);
  } else if (strcmp(op, "/") == 0 && b != 0 && b != -1) {
    *out = a / b;
  } else if (strcmp(op, "%") == 0 && b != 0 && b != -1) {
    *out = a % b;
  } else if (strcmp(op, "<<") == 0 && b >= 0 && b < 63) {
    *out = (long long)((unsigned long long)a << b);
  } else if (strcmp(op, ">>") == 0 && b >= 0 && b < 63) {
    *out = a >> b;
  } else if (strcmp(op, "&") == 0) {
    *out = a & b;
  } else if (strcmp(op, "|") == 0) {
    *out = a | b;
  } else if (strcmp(op, "^") == 0) {
    *out = a ^ b;
  } else {
    return 0;
  }
  return 1;
}

static int fold_expression(const ASTNode *node, long long *out) {
  if (!node || !node->data) {
    return 0;
  }
  switch (node->type) {
  case AST_NUMBER_LITERAL: {
    const NumberLiteral *literal = (const NumberLiteral *)node->data;
    *out = literal->int_value;
    return !literal->is_float;
  }
  case AST_IDENTIFIER: {
    const char *name = ((const Identifier *)node->data)->name;
    const Form *form = name ? find_form(name, strlen(name)) : NULL;
    if (!form || form->kind != FORM_CONSTANT) {
      return 0;
    }
    *out = form->value;
    return 1;
  }
  case AST_CAST_EXPRESSION:
    return fold_expression(((const CastExpression *)node->data)->operand, out);
  case AST_UNARY_EXPRESSION: {
    const UnaryExpression *unary = (const UnaryExpression *)node->data;
    if (!unary->operator || !fold_expression(unary->operand, out)) {
      return 0;
    }
    if (strcmp(unary->operator, "-") == 0) {
      *out = (long long)(0ull - (unsigned long long)*out);
      return 1;
    }
    if (strcmp(unary->operator, "~") == 0) {
      *out = ~*out;
      return 1;
    }
    return 0;
  }
  case AST_BINARY_EXPRESSION: {
    const BinaryExpression *binary = (const BinaryExpression *)node->data;
    long long left = 0;
    long long right = 0;
    return binary->operator && fold_expression(binary->left, &left) &&
           fold_expression(binary->right, &right) &&
           fold_operator(binary->operator, left, right, out);
  }
  default:
    return 0;
  }
}

static void add_constant_form(const char *name, long long value) {
  Form *form = add_form(name, FORM_CONSTANT);
  if (form) {
    form->value = value;
  }
}

static void collect_enum_forms(const EnumDeclaration *decl) {
  long long value = 0;
  if (decl->type_param_count > 0) {
    add_generic_form(decl->name, FORM_GENERIC, decl->type_params,
                     decl->type_param_defaults, decl->type_param_count, NULL);
    return;
  }
  for (size_t i = 0; i < decl->variant_count; i++) {
    char qualified[512];
    if (decl->variants[i].value) {
      if (!fold_expression(decl->variants[i].value, &value)) {
        return;
      }
    }
    snprintf(qualified, sizeof(qualified), "%s.%s", decl->name,
             decl->variants[i].name);
    add_constant_form(qualified, value++);
  }
}

static int names_generic_instance(const char *base) {
  const char *open = base ? strchr(base, '<') : NULL;
  return open && open > base && starts_word(base[0]) &&
         strncmp(base, "fn(", 3) != 0 && strncmp(base, "Fn(", 3) != 0;
}

static int type_declaration_is_alias(const TypeDeclaration *decl) {
  const char *open;
  const Form *head;
  if (decl->predicate || !names_generic_instance(decl->base_type)) {
    return 0;
  }
  open = strchr(decl->base_type, '<');
  head = find_form(decl->base_type, (size_t)(open - decl->base_type));
  return !head || head->kind != FORM_TEMPLATE;
}

static void collect_forms(const Program *program) {
  for (size_t i = 0; i < program->declaration_count; i++) {
    const ASTNode *node = program->declarations[i];
    if (!node || !node->data) {
      continue;
    }
    if (node->type == AST_STRUCT_DECLARATION) {
      const StructDeclaration *decl = (const StructDeclaration *)node->data;
      if (decl->type_param_count > 0) {
        add_generic_form(decl->name, FORM_GENERIC, decl->type_params,
                         decl->type_param_defaults, decl->type_param_count,
                         NULL);
      }
    } else if (node->type == AST_TRAIT_DECLARATION) {
      const TraitDeclaration *decl = (const TraitDeclaration *)node->data;
      if (decl->type_param_count > 0) {
        add_generic_form(decl->name, FORM_GENERIC, decl->type_params,
                         decl->type_param_defaults, decl->type_param_count,
                         NULL);
      }
    } else if (node->type == AST_TYPE_DECLARATION) {
      const TypeDeclaration *decl = (const TypeDeclaration *)node->data;
      if (decl->type_param_count > 0 &&
          (decl->predicate || !names_generic_instance(decl->base_type))) {
        add_generic_form(decl->name, FORM_TEMPLATE, decl->type_params, NULL,
                         decl->type_param_count, NULL);
      }
    } else if (node->type == AST_VAR_DECLARATION) {
      const VarDeclaration *decl = (const VarDeclaration *)node->data;
      long long value = 0;
      if (decl->is_const && decl->name &&
          fold_expression(decl->initializer, &value)) {
        add_constant_form(decl->name, value);
      }
    }
  }
  for (size_t i = 0; i < program->declaration_count; i++) {
    const ASTNode *node = program->declarations[i];
    if (node && node->type == AST_ENUM_DECLARATION && node->data) {
      collect_enum_forms((const EnumDeclaration *)node->data);
    } else if (node && node->type == AST_TYPE_DECLARATION && node->data) {
      const TypeDeclaration *decl = (const TypeDeclaration *)node->data;
      if (type_declaration_is_alias(decl)) {
        add_generic_form(decl->name, FORM_ALIAS, decl->type_params, NULL,
                         decl->type_param_count, decl->base_type);
      }
    }
  }
}

static void text_add(FormText *out, const char *text, size_t length) {
  if (out->length + length + 1 > out->capacity) {
    size_t capacity = out->capacity ? out->capacity * 2 : 64;
    char *grown;
    while (capacity < out->length + length + 1) {
      capacity *= 2;
    }
    grown = realloc(out->text, capacity);
    if (!grown) {
      return;
    }
    out->text = grown;
    out->capacity = capacity;
  }
  memcpy(out->text + out->length, text, length);
  out->length += length;
  out->text[out->length] = '\0';
}

static void text_add_string(FormText *out, const char *text) {
  text_add(out, text, strlen(text));
}

static int nesting_step(const char *text, size_t at) {
  if (text[at] == '<' || text[at] == '(' || text[at] == '[') {
    return 1;
  }
  if (text[at] == ')' || text[at] == ']') {
    return -1;
  }
  return text[at] == '>' && !(at > 0 && text[at - 1] == '-') ? -1 : 0;
}

static char **split_arguments(const char *text, size_t *at, size_t *count) {
  char **args = NULL;
  size_t start = *at + 1;
  size_t i = start;
  int depth = 0;
  *count = 0;
  for (;; i++) {
    int step = text[i] ? nesting_step(text, i) : 0;
    if (!text[i] || (depth == 0 && (text[i] == ',' || step < 0))) {
      size_t from = start;
      size_t to = i;
      char **grown;
      while (from < to && text[from] == ' ') {
        from++;
      }
      while (to > from && text[to - 1] == ' ') {
        to--;
      }
      if (to > from) {
        grown = realloc(args, (*count + 1) * sizeof(char *));
        if (!grown) {
          break;
        }
        args = grown;
        args[*count] = malloc(to - from + 1);
        if (!args[*count]) {
          break;
        }
        memcpy(args[*count], text + from, to - from);
        args[(*count)++][to - from] = '\0';
      }
      if (text[i] != ',') {
        break;
      }
      start = i + 1;
      continue;
    }
    depth += step;
  }
  *at = text[i] ? i + 1 : i;
  return args;
}

static char *substitute_words(const char *text, const char *const *names,
                              char **values, size_t count) {
  FormText out = {0};
  size_t i = 0;
  text_add(&out, "", 0);
  while (text[i]) {
    size_t run = 0;
    const char *value = NULL;
    while (is_word(text[i + run])) {
      run++;
    }
    for (size_t k = 0; run > 0 && k < count && !value; k++) {
      if (names[k] && strlen(names[k]) == run &&
          strncmp(names[k], text + i, run) == 0) {
        value = values[k];
      }
    }
    if (run == 0) {
      run = 1;
    }
    if (value) {
      text_add_string(&out, value);
    } else {
      text_add(&out, text + i, run);
    }
    i += run;
  }
  return out.text;
}

static int form_is_shadowed(const FormContext *context, const char *name,
                            size_t length) {
  for (size_t i = 0; i < context->shadowed_count; i++) {
    if (strlen(context->shadowed[i]) == length &&
        strncmp(context->shadowed[i], name, length) == 0) {
      return 1;
    }
  }
  return 0;
}

static void form_error(FormContext *context, const char *message) {
  if (!context->failed && context->reporter) {
    error_reporter_add_error(context->reporter, ERROR_SEMANTIC,
                             context->location, message);
  }
  context->failed = 1;
}

int generic_argument_is_constant(const char *text) {
  size_t i = text && text[0] == '-' ? 1 : 0;
  if (!text || !isdigit((unsigned char)text[i])) {
    return 0;
  }
  while (isdigit((unsigned char)text[i])) {
    i++;
  }
  return text[i] == '\0';
}

char *generic_forms_fold_constant(const char *text) {
  const Form *form = text ? find_form(text, strlen(text)) : NULL;
  char folded[32];
  if (!form || form->kind != FORM_CONSTANT) {
    return text ? mettle_strdup(text) : NULL;
  }
  snprintf(folded, sizeof(folded), "%lld", form->value);
  return mettle_strdup(folded);
}

static char *settle_text(FormContext *context, const char *text, int depth);

static char *settle_argument(FormContext *context, const char *text,
                             int depth) {
  if (!form_is_shadowed(context, text, strlen(text))) {
    const Form *form = find_form(text, strlen(text));
    if (form && form->kind == FORM_CONSTANT) {
      return generic_forms_fold_constant(text);
    }
  }
  return settle_text(context, text, depth);
}

static void free_texts(char **texts, size_t count) {
  for (size_t i = 0; i < count; i++) {
    free(texts[i]);
  }
  free(texts);
}

static char **fill_defaults(FormContext *context, const Form *form,
                            char **args, size_t *count, int depth) {
  while (form->defaults && *count < form->param_count &&
         form->defaults[*count]) {
    char *written =
        substitute_words(form->defaults[*count], form->params, args, *count);
    char **grown = realloc(args, (*count + 1) * sizeof(char *));
    if (!written || !grown) {
      free(written);
      return grown ? grown : args;
    }
    args = grown;
    args[(*count)++] = settle_argument(context, written, depth + 1);
    free(written);
  }
  return args;
}

static void settle_named_form(FormContext *context, const Form *form,
                              const char *text, size_t *at, size_t run,
                              FormText *out, int depth) {
  size_t after = *at + run;
  size_t count = 0;
  char **args = NULL;
  if (text[after] == '<') {
    args = split_arguments(text, &after, &count);
    for (size_t i = 0; i < count; i++) {
      char *settled = settle_argument(context, args[i], depth + 1);
      free(args[i]);
      args[i] = settled;
    }
  }
  args = fill_defaults(context, form, args, &count, depth);
  *at = after;
  if (form->kind == FORM_ALIAS) {
    char *meaning;
    char *settled;
    if (count != form->param_count) {
      char message[512];
      snprintf(message, sizeof(message),
               "'%s' takes %zu type argument%s, and this names %zu", form->name,
               form->param_count, form->param_count == 1 ? "" : "s", count);
      form_error(context, message);
    }
    meaning = count == form->param_count
                  ? substitute_words(form->meaning, form->params, args, count)
                  : NULL;
    settled = meaning ? settle_text(context, meaning, depth + 1) : NULL;
    text_add_string(out, settled ? settled : form->name);
    free(settled);
    free(meaning);
    free_texts(args, count);
    return;
  }
  text_add_string(out, form->name);
  for (size_t i = 0; i < count; i++) {
    text_add_string(out, i ? "," : "<");
    text_add_string(out, args[i]);
  }
  if (count > 0) {
    text_add_string(out, ">");
  }
  free_texts(args, count);
}

static char *settle_text(FormContext *context, const char *text, int depth) {
  FormText out = {0};
  size_t i = 0;
  if (depth > FORM_MAX_DEPTH) {
    form_error(context, "This type name expands into itself without end");
    return mettle_strdup(text);
  }
  text_add(&out, "", 0);
  while (text[i]) {
    size_t run = 0;
    const Form *form;
    if (!starts_word(text[i])) {
      size_t skip = 1;
      while (isdigit((unsigned char)text[i]) && is_word(text[i + skip])) {
        skip++;
      }
      text_add(&out, text + i, skip);
      i += skip;
      continue;
    }
    while (is_word(text[i + run])) {
      run++;
    }
    form = (i > 0 && text[i - 1] == '.') ||
                   form_is_shadowed(context, text + i, run)
               ? NULL
               : find_form(text + i, run);
    if (form && (form->kind == FORM_ALIAS || form->kind == FORM_GENERIC)) {
      settle_named_form(context, form, text, &i, run, &out, depth);
      continue;
    }
    text_add(&out, text + i, run);
    i += run;
  }
  return out.text;
}

static int text_may_change(const char *text) {
  size_t i = 0;
  while (text[i]) {
    size_t run = 0;
    if (!starts_word(text[i])) {
      i++;
      continue;
    }
    while (is_word(text[i + run])) {
      run++;
    }
    const Form *form = find_form(text + i, run);
    if (form && (form->kind == FORM_ALIAS || form->kind == FORM_GENERIC)) {
      return 1;
    }
    i += run;
  }
  return 0;
}

static void set_text(char **slot, char *settled) {
  if (settled && strcmp(*slot, settled) != 0) {
    if (!string_is_interned(*slot)) {
      free(*slot);
    }
    *slot = (char *)string_intern(settled);
  }
  free(settled);
}

static int visit_slot(char **slot, ASTNode *owner, TypeTextVisitor visit,
                      void *context) {
  return !slot || !*slot || visit(slot, owner, context);
}

static int visit_slots(char **slots, size_t count, ASTNode *owner,
                       TypeTextVisitor visit, void *context) {
  for (size_t i = 0; slots && i < count; i++) {
    if (!visit_slot(&slots[i], owner, visit, context)) {
      return 0;
    }
  }
  return 1;
}

static int asks_about_a_type(const CallExpression *call) {
  return call->function_name && call->argument_count > 0 &&
         call->arguments[0] && call->arguments[0]->type == AST_IDENTIFIER &&
         (strcmp(call->function_name, "sizeof") == 0 ||
          strcmp(call->function_name, "typeof") == 0 ||
          strcmp(call->function_name, "layoutof") == 0);
}

static int visit_function_texts(ASTNode *node, FunctionDeclaration *fd,
                                TypeTextVisitor visit, void *context) {
  return visit_slots(fd->parameter_types, fd->parameter_count, node, visit,
                     context) &&
         visit_slot(&fd->return_type, node, visit, context) &&
         visit_slots(fd->return_types, fd->return_type_count, node, visit,
                     context) &&
         visit_slots(fd->type_param_traits, fd->type_param_count, node, visit,
                     context);
}

static int visit_own_texts(ASTNode *node, TypeTextVisitor visit,
                           void *context) {
  switch (node->type) {
  case AST_VAR_DECLARATION:
    return visit_slot(&((VarDeclaration *)node->data)->type_name, node, visit,
                      context);
  case AST_FUNCTION_DECLARATION:
  case AST_METHOD_DECLARATION:
  case AST_LAMBDA_EXPRESSION:
    return visit_function_texts(node, (FunctionDeclaration *)node->data, visit,
                                context);
  case AST_STRUCT_DECLARATION: {
    StructDeclaration *sd = (StructDeclaration *)node->data;
    return visit_slots(sd->field_types, sd->field_count, node, visit,
                       context) &&
           visit_slots(sd->type_param_traits, sd->type_param_count, node, visit,
                       context);
  }
  case AST_ENUM_DECLARATION: {
    EnumDeclaration *ed = (EnumDeclaration *)node->data;
    for (size_t i = 0; i < ed->variant_count; i++) {
      if (!visit_slot(&ed->variants[i].payload_type, node, visit, context)) {
        return 0;
      }
    }
    return 1;
  }
  case AST_TYPE_DECLARATION:
    return visit_slot(&((TypeDeclaration *)node->data)->base_type, node, visit,
                      context);
  case AST_TRAIT_DECLARATION: {
    TraitDeclaration *td = (TraitDeclaration *)node->data;
    return visit_slots(td->type_param_traits, td->type_param_count, node, visit,
                       context);
  }
  case AST_IMPL_DECLARATION: {
    ImplDeclaration *impl = (ImplDeclaration *)node->data;
    return visit_slot(&impl->trait_name, node, visit, context) &&
           visit_slot(&impl->for_type_name, node, visit, context) &&
           visit_slots(impl->type_param_traits, impl->type_param_count, node,
                       visit, context);
  }
  case AST_NEW_EXPRESSION:
    return visit_slot(&((NewExpression *)node->data)->type_name, node, visit,
                      context);
  case AST_CAST_EXPRESSION:
    return visit_slot(&((CastExpression *)node->data)->type_name, node, visit,
                      context);
  case AST_FUNCTION_CALL: {
    CallExpression *call = (CallExpression *)node->data;
    if (asks_about_a_type(call) &&
        !visit_slot(&((Identifier *)call->arguments[0]->data)->name, node,
                    visit, context)) {
      return 0;
    }
    if (call->object && call->object->type == AST_IDENTIFIER &&
        !visit_slot(&((Identifier *)call->object->data)->name, node, visit,
                    context)) {
      return 0;
    }
    return visit_slots(call->type_args, call->type_arg_count, node, visit,
                       context);
  }
  case AST_MATCH_STATEMENT: {
    MatchStatement *match = (MatchStatement *)node->data;
    for (size_t i = 0; i < match->arm_count; i++) {
      if (!visit_slot(&match->arms[i].qualifier, node, visit, context)) {
        return 0;
      }
    }
    return 1;
  }
  default:
    return 1;
  }
}

int ast_visit_type_texts(ASTNode *node, TypeTextVisitor visit, void *context) {
  if (!node) {
    return 1;
  }
  if (node->data && !visit_own_texts(node, visit, context)) {
    return 0;
  }
  for (size_t i = 0; i < node->child_count; i++) {
    if (!ast_visit_type_texts(node->children[i], visit, context)) {
      return 0;
    }
  }
  return 1;
}

static int settle_slot(char **slot, ASTNode *owner, void *opaque) {
  FormContext *context = (FormContext *)opaque;
  int is_argument = 0;
  context->location = owner->location;
  if (owner->type == AST_FUNCTION_CALL) {
    const CallExpression *call = (const CallExpression *)owner->data;
    is_argument = call->type_args && slot >= call->type_args &&
                  slot < call->type_args + call->type_arg_count;
  }
  if (is_argument) {
    set_text(slot, settle_argument(context, *slot, 0));
  } else if (text_may_change(*slot)) {
    set_text(slot, settle_text(context, *slot, 0));
  }
  return !context->failed;
}

static void shadow_params(FormContext *context, const ASTNode *node) {
  char **params = NULL;
  size_t count = 0;
  if (!node->data) {
    return;
  }
  switch (node->type) {
  case AST_FUNCTION_DECLARATION:
    params = ((FunctionDeclaration *)node->data)->type_params;
    count = ((FunctionDeclaration *)node->data)->type_param_count;
    break;
  case AST_STRUCT_DECLARATION:
    params = ((StructDeclaration *)node->data)->type_params;
    count = ((StructDeclaration *)node->data)->type_param_count;
    break;
  case AST_ENUM_DECLARATION:
    params = ((EnumDeclaration *)node->data)->type_params;
    count = ((EnumDeclaration *)node->data)->type_param_count;
    break;
  case AST_TRAIT_DECLARATION:
    params = ((TraitDeclaration *)node->data)->type_params;
    count = ((TraitDeclaration *)node->data)->type_param_count;
    break;
  case AST_IMPL_DECLARATION:
    params = ((ImplDeclaration *)node->data)->type_params;
    count = ((ImplDeclaration *)node->data)->type_param_count;
    break;
  default:
    break;
  }
  context->shadowed = (const char **)params;
  context->shadowed_count = params ? count : 0;
}

static int drop_aliases(ASTNode *program) {
  Program *prog = (Program *)program->data;
  size_t kept = 0;
  for (size_t i = 0; i < prog->declaration_count; i++) {
    const ASTNode *node = prog->declarations[i];
    const Form *form = NULL;
    if (node && node->type == AST_TYPE_DECLARATION && node->data) {
      const char *name = ((const TypeDeclaration *)node->data)->name;
      form = name ? find_form(name, strlen(name)) : NULL;
    }
    if (form && form->kind == FORM_ALIAS) {
      continue;
    }
    prog->declarations[kept++] = prog->declarations[i];
  }
  if (kept != prog->declaration_count) {
    prog->declaration_count = kept;
    program->child_count = 0;
    for (size_t i = 0; i < kept; i++) {
      ast_add_child(program, prog->declarations[i]);
    }
  }
  return 1;
}

int generic_forms_settle(ASTNode *program, ErrorReporter *reporter) {
  Program *prog = program ? (Program *)program->data : NULL;
  FormContext context = {0};
  if (!prog) {
    return 1;
  }
  context.reporter = reporter;
  collect_forms(prog);
  if (g_form_count == 0) {
    return 1;
  }
  for (size_t i = 0; i < prog->declaration_count && !context.failed; i++) {
    if (prog->declarations[i]) {
      shadow_params(&context, prog->declarations[i]);
      ast_visit_type_texts(prog->declarations[i], settle_slot, &context);
    }
  }
  return !context.failed && drop_aliases(program);
}
