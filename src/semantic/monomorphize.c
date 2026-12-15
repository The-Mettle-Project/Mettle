#include "monomorphize.h"
#include "generic_forms.h"
#include "import_resolver.h"
#include "overloads.h"
#include "type_checker.h"
#include "codegen/target.h"
#include "common.h"
#include "string_intern.h"
#include "common.h"
#include "lexer/lexer.h"
#include "parser/parser.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  char *name;
  ASTNode **methods;
  size_t method_count;
  char **type_params;
  size_t type_param_count;
} TraitDef;

typedef struct {
  char *trait_name;
  char *for_type_name;
  ASTNode **methods;
  size_t method_count;
  char **type_params;
  char **type_param_traits;
  size_t type_param_count;
} TraitImpl;

typedef struct {
  char *generic_name;
  char **type_args;
  size_t type_arg_count;
  char *mangled_name;
  SourceLocation location;
  SourceLocation user_site;
  int emitted;
  long requested_by;
} Instantiation;

typedef struct {
  char *name;
  ASTNode *node;
  char **type_params;
  char **type_param_traits;
  size_t type_param_count;
  int is_struct;
} GenericDef;

typedef struct {
  ErrorReporter *reporter;
  int had_error;
  TraitDef *traits;
  size_t trait_count;
  TraitImpl *impls;
  size_t impl_count;
  GenericDef *defs;
  size_t def_count;
  Instantiation *instances;
  size_t instance_count;
  Program *module;
  ASTNode **decl_slots;
  size_t decl_slot_count;
  size_t decls_indexed;
  int generic_method_pass;
  size_t generic_method_rewrites;
  size_t unknown_receivers;
  size_t bindings_stated;
  const char **enum_uses;
  size_t enum_use_count;
  SourceLocation emitting_site;
  long emitting_index;
  const char **instance_keys;
  long *instance_slots;
  size_t instance_table_size;
  const char **recorded_uses;
  size_t recorded_use_count;
  size_t recorded_use_size;
  const char *expected_type;
  const char *return_type;
  int has_operators;
} MonoContext;

static char *substitute_type_string(const char *type_str, char **param_names,
                                    char **arg_names, size_t count,
                                    MonoContext *ctx);
static void substitute_types_in_ast(ASTNode *node, char **param_names,
                                    char **arg_names, size_t count,
                                    MonoContext *ctx);
static GenericDef *find_generic_def(MonoContext *ctx, const char *name);

typedef struct MonoTypeBinding MonoTypeBinding;
static int mono_unify(const char *pattern, const char *actual, char **params,
                      size_t count, MonoTypeBinding *bindings);
static int mono_same_type(const char *a, const char *b);
static char *mono_written_form(MonoContext *ctx, char *text);
static MonoTypeBinding *mono_match_impl(MonoContext *ctx, const TraitImpl *impl,
                                        const char *type_name);
static void mono_release_bindings(MonoTypeBinding *bindings, size_t count);
static ASTNode *mono_find_declaration(MonoContext *ctx, ASTNodeType type,
                                      const char *name, size_t *cursor);
static char *mono_substitute_written(const char *text, char **params,
                                     char **args, size_t count);

static int mono_is_type_query(const char *name) {
  return name && (strcmp(name, "sizeof") == 0 || strcmp(name, "typeof") == 0 ||
                  strcmp(name, "layoutof") == 0);
}

static char *written_generic_name(const char *base, char **type_args,
                                  size_t type_arg_count);
static int parse_generic_type_name(const char *type_str, char **out_base,
                                   char ***out_args, size_t *out_arg_count);
static void free_string_array(char **values, size_t count);

static int mono_is_word_char(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9') || c == '_';
}

static int mono_nesting_step(const char *text, const char *p) {
  if (*p == '<' || *p == '(')
    return 1;
  if (*p == ')')
    return -1;
  return *p == '>' && !(p > text && p[-1] == '-') ? -1 : 0;
}

static size_t mono_generic_extent(const char *text) {
  int depth = 0;
  for (const char *p = text; *p; p++) {
    depth += mono_nesting_step(text, p);
    if (depth == 0) {
      return (size_t)(p - text) + 1;
    }
  }
  return 0;
}

static char *mangle_name(const char *base, char **type_args,
                         size_t type_arg_count);

static const char **g_canonical_keys;
static const char **g_canonical_values;
static size_t g_canonical_size;
static size_t g_canonical_count;

static size_t mono_canonical_slot(const char *key) {
  uintptr_t v = (uintptr_t)key;
  v ^= v >> 17;
  v *= (uintptr_t)0x9E3779B97F4A7C15ull;
  v ^= v >> 29;
  size_t h = (size_t)v & (g_canonical_size - 1);
  while (g_canonical_keys[h] && g_canonical_keys[h] != key) {
    h = (h + 1) & (g_canonical_size - 1);
  }
  return h;
}

static void mono_canonical_remember(const char *key, const char *value) {
  if ((g_canonical_count + 1) * 2 > g_canonical_size) {
    size_t old_size = g_canonical_size;
    const char **old_keys = g_canonical_keys;
    const char **old_values = g_canonical_values;
    size_t size = old_size ? old_size * 2 : 256;
    const char **keys = calloc(size, sizeof(char *));
    const char **values = calloc(size, sizeof(char *));
    if (!keys || !values) {
      free(keys);
      free(values);
      return;
    }
    g_canonical_keys = keys;
    g_canonical_values = values;
    g_canonical_size = size;
    for (size_t i = 0; i < old_size; i++) {
      if (old_keys[i]) {
        size_t h = mono_canonical_slot(old_keys[i]);
        g_canonical_keys[h] = old_keys[i];
        g_canonical_values[h] = old_values[i];
      }
    }
    free(old_keys);
    free(old_values);
  }
  size_t h = mono_canonical_slot(key);
  if (!g_canonical_keys[h]) {
    g_canonical_keys[h] = key;
    g_canonical_values[h] = value;
    g_canonical_count++;
  }
}

static char *mono_canonical_compute(const char *text);

char *mono_canonical_argument(const char *text) {
  const char *key = text ? string_intern(text) : NULL;
  if (key && g_canonical_size) {
    size_t h = mono_canonical_slot(key);
    if (g_canonical_keys[h]) {
      return mettle_strdup(g_canonical_values[h]);
    }
  }
  char *out = mono_canonical_compute(text);
  if (key && out) {
    const char *value = string_intern(out);
    if (value) {
      mono_canonical_remember(key, value);
    }
  }
  return out;
}

static char *mono_canonical_compute(const char *text) {
  char *out = mettle_strdup(text);
  size_t from = 0;
  while (out && out[from]) {
    size_t run = 0;
    size_t extent;
    char *piece;
    char *base = NULL;
    char **args = NULL;
    size_t count = 0;
    while (mono_is_word_char(out[from + run])) {
      run++;
    }
    extent = run > 0 && out[from + run] == '<'
                 ? mono_generic_extent(out + from + run)
                 : 0;
    if (extent == 0) {
      from += run ? run : 1;
      continue;
    }
    piece = mettle_strdup(out + from);
    if (!piece) {
      return out;
    }
    piece[run + extent] = '\0';
    if (parse_generic_type_name(piece, &base, &args, &count)) {
      char *mangled = mangle_name(base, args, count);
      size_t length = strlen(mangled);
      char *joined = malloc(from + length + strlen(out + from + run + extent) +
                            1);
      if (joined) {
        memcpy(joined, out, from);
        memcpy(joined + from, mangled, length);
        strcpy(joined + from + length, out + from + run + extent);
        free(out);
        out = joined;
      }
      from += length;
      free(mangled);
      free(base);
      free_string_array(args, count);
    } else {
      from += run + extent;
    }
    free(piece);
  }
  return out;
}

static char *mono_displayed_argument(const char *text) {
  size_t capacity = strlen(text) * 2 + 64;
  size_t used = 0;
  char *out = malloc(capacity);
  while (out && *text) {
    char word[256];
    const char *shown = NULL;
    size_t run = 0;
    size_t length;
    while (mono_is_word_char(text[run])) {
      run++;
    }
    if (run > 0 && run < sizeof(word)) {
      memcpy(word, text, run);
      word[run] = '\0';
      shown = type_written_name(word);
    }
    run = run ? run : 1;
    length = shown ? strlen(shown) : run;
    if (used + length + 1 > capacity) {
      char *grown = realloc(out, (used + length + 1) * 2);
      if (!grown) {
        break;
      }
      out = grown;
      capacity = (used + length + 1) * 2;
    }
    memcpy(out + used, shown ? shown : text, length);
    used += length;
    text += run;
  }
  if (out) {
    out[used] = '\0';
  }
  return out;
}

static void mono_register_written(const char *mangled, const char *base,
                                  char **args, size_t count) {
  char **shown = calloc(count + 1, sizeof(char *));
  char *written;
  for (size_t i = 0; shown && i < count; i++) {
    shown[i] = mono_displayed_argument(args[i]);
  }
  written = shown ? written_generic_name(base, shown, count) : NULL;
  if (written) {
    type_written_name_register(mangled, written);
  }
  free(written);
  if (shown) {
    free_string_array(shown, count);
  }
}

static char *mangle_name(const char *base, char **type_args,
                         size_t type_arg_count) {
  size_t len = strlen(base);
  char **canonical = calloc(type_arg_count + 1, sizeof(char *));
  if (!canonical) {
    return NULL;
  }
  for (size_t i = 0; i < type_arg_count; i++) {
    canonical[i] = mono_canonical_argument(type_args[i]);
    len += 2 + strlen(canonical[i]) * 4;
  }
  len += 1;

  char *result = malloc(len + 64);
  if (!result) {
    free_string_array(canonical, type_arg_count);
    return NULL;
  }

  size_t base_len = strlen(base);
  memcpy(result, base, base_len);
  size_t pos = base_len;

  for (size_t i = 0; i < type_arg_count; i++) {
    result[pos++] = '_';
    result[pos++] = '_';
    for (const char *p = canonical[i]; *p; p++) {
      if (*p == '*') {
        memcpy(result + pos, "_ptr", 4);
        pos += 4;
      } else if (!isalnum((unsigned char)*p) && *p != '_') {
        result[pos++] = '_';
      } else {
        result[pos++] = *p;
      }
    }
  }
  result[pos] = '\0';

  free_string_array(canonical, type_arg_count);
  if (type_arg_count > 0) {
    mono_register_written(result, base, type_args, type_arg_count);
  }
  return result;
}

char *mono_mangle_name(const char *base, char **args, size_t count) {
  return mangle_name(base, args, count);
}

static char *written_generic_name(const char *base, char **type_args,
                                  size_t type_arg_count) {
  size_t len = strlen(base) + 3;
  for (size_t i = 0; i < type_arg_count; i++) {
    len += strlen(type_args[i]) + 2;
  }

  char *result = malloc(len);
  if (!result)
    return NULL;

  size_t pos = (size_t)snprintf(result, len, "%s<", base);
  for (size_t i = 0; i < type_arg_count; i++) {
    pos += (size_t)snprintf(result + pos, len - pos, "%s%s", i ? ", " : "",
                            type_args[i]);
  }
  snprintf(result + pos, len - pos, ">");

  return result;
}

static void mono_report_error(MonoContext *ctx, SourceLocation location,
                              const char *message) {
  if (!ctx) {
    return;
  }

  ctx->had_error = 1;
  if (ctx->reporter) {
    error_reporter_add_error(ctx->reporter, ERROR_SEMANTIC, location, message);
  }
}

static void free_string_array(char **values, size_t count) {
  mettle_free_string_array(values, count);
}

static int mono_trait_is_named(const TraitDef *trait, const char *reference) {
  size_t length = strcspn(reference, "<");
  return strncmp(trait->name, reference, length) == 0 &&
         trait->name[length] == '\0';
}

static TraitDef *mono_find_trait(MonoContext *ctx, const char *trait_name) {
  for (size_t i = 0; ctx && trait_name && i < ctx->trait_count; i++) {
    if (mono_trait_is_named(&ctx->traits[i], trait_name)) {
      return &ctx->traits[i];
    }
  }
  return NULL;
}

static int mono_trait_arguments(const char *reference, char ***args,
                                size_t *count) {
  char *base = NULL;
  *args = NULL;
  *count = 0;
  if (!strchr(reference, '<')) {
    return 1;
  }
  if (!parse_generic_type_name(reference, &base, args, count)) {
    return 0;
  }
  free(base);
  return 1;
}

static int mono_has_trait(MonoContext *ctx, const char *trait_name) {
  const TraitDef *trait = mono_find_trait(ctx, trait_name);
  char **args = NULL;
  size_t count = 0;
  int fits = trait && mono_trait_arguments(trait_name, &args, &count) &&
             count == trait->type_param_count;
  if (args) {
    free_string_array(args, count);
  }
  return fits;
}

static int mono_add_trait(MonoContext *ctx, const char *trait_name,
                          SourceLocation location) {
  if (!ctx || !trait_name) {
    return 0;
  }

  if (mono_find_trait(ctx, trait_name)) {
    char message[512];
    snprintf(message, sizeof(message), "Duplicate trait declaration '%s'",
             trait_name);
    mono_report_error(ctx, location, message);
    return 0;
  }

  TraitDef *grown =
      realloc(ctx->traits, (ctx->trait_count + 1) * sizeof(TraitDef));
  if (!grown) {
    mono_report_error(ctx, location,
                      "Failed to allocate storage for trait declaration");
    return 0;
  }

  ctx->traits = grown;
  ctx->traits[ctx->trait_count].name = strdup(trait_name);
  if (!ctx->traits[ctx->trait_count].name) {
    mono_report_error(ctx, location,
                      "Failed to allocate storage for trait declaration");
    return 0;
  }
  ctx->traits[ctx->trait_count].methods = NULL;
  ctx->traits[ctx->trait_count].method_count = 0;

  ctx->trait_count++;
  return 1;
}

static ASTNode *mono_find_function_method(ASTNode **methods,
                                          size_t method_count,
                                          const char *name) {
  if (!methods || !name) {
    return NULL;
  }

  for (size_t i = 0; i < method_count; i++) {
    ASTNode *method = methods[i];
    if (!method || method->type != AST_FUNCTION_DECLARATION) {
      continue;
    }
    FunctionDeclaration *decl = (FunctionDeclaration *)method->data;
    if (decl && decl->name && strcmp(decl->name, name) == 0) {
      return method;
    }
  }

  return NULL;
}

static char *mono_bound_text(const TraitImpl *impl, const char *text,
                             MonoTypeBinding *bindings);

static int mono_type_implements_trait(MonoContext *ctx, const char *trait_name,
                                      const char *type_name) {
  if (!ctx || !trait_name || !type_name) {
    return 0;
  }

  for (size_t i = 0; i < ctx->impl_count; i++) {
    MonoTypeBinding *bindings;
    char *implemented = NULL;
    int same;
    if (strcspn(ctx->impls[i].trait_name, "<") != strcspn(trait_name, "<") ||
        !(bindings = mono_match_impl(ctx, &ctx->impls[i], type_name))) {
      continue;
    }
    implemented = mono_bound_text(&ctx->impls[i], ctx->impls[i].trait_name,
                                  bindings);
    same = implemented && mono_same_type(implemented, trait_name);
    free(implemented);
    mono_release_bindings(bindings, ctx->impls[i].type_param_count);
    if (same) {
      return 1;
    }
  }

  return 0;
}

static char **mono_split_bounds(const char *bounds, size_t *out_count) {
  char **items = NULL;
  size_t count = 0;
  const char *start = bounds;

  if (out_count) {
    *out_count = 0;
  }
  if (!bounds || !out_count) {
    return NULL;
  }

  while (*start) {
    const char *end = strchr(start, '+');
    size_t len = end ? (size_t)(end - start) : strlen(start);

    while (len > 0 && (*start == ' ' || *start == '\t')) {
      start++;
      len--;
    }
    while (len > 0 && (start[len - 1] == ' ' || start[len - 1] == '\t')) {
      len--;
    }

    if (len > 0) {
      char **grown = realloc(items, (count + 1) * sizeof(char *));
      if (!grown) {
        free_string_array(items, count);
        return NULL;
      }
      items = grown;
      items[count] = malloc(len + 1);
      if (!items[count]) {
        free_string_array(items, count);
        return NULL;
      }
      memcpy(items[count], start, len);
      items[count][len] = '\0';
      count++;
    }

    if (!end) {
      break;
    }
    start = end + 1;
  }

  *out_count = count;
  return items;
}

static int mono_validate_bound_traits(MonoContext *ctx, const char *bounds,
                                      const char *generic_name,
                                      SourceLocation location) {
  char **traits = NULL;
  size_t trait_count = 0;
  int ok = 1;

  if (!bounds) {
    return 1;
  }

  traits = mono_split_bounds(bounds, &trait_count);
  if (!traits && trait_count == 0) {
    mono_report_error(ctx, location,
                      "Failed to allocate storage for generic bounds");
    return 0;
  }

  for (size_t i = 0; i < trait_count; i++) {
    if (!mono_has_trait(ctx, traits[i])) {
      char message[512];
      snprintf(message, sizeof(message),
               "Unknown trait '%s' in generic bound on '%s'", traits[i],
               generic_name);
      mono_report_error(ctx, location, message);
      ok = 0;
      break;
    }
  }

  free_string_array(traits, trait_count);
  return ok;
}

static int mono_type_satisfies_bounds(MonoContext *ctx, GenericDef *def,
                                      Instantiation *inst,
                                      const char *bounds, size_t arg_index) {
  char **traits = NULL;
  char *named = NULL;
  size_t trait_count = 0;
  int ok = 1;

  if (!bounds) {
    return 1;
  }

  named = mono_substitute_written(bounds, def->type_params, inst->type_args,
                                  inst->type_arg_count);
  traits = mono_split_bounds(named ? named : bounds, &trait_count);
  free(named);
  if (!traits && trait_count == 0) {
    mono_report_error(ctx, inst->location,
                      "Failed to allocate storage for generic bounds");
    return 0;
  }

  for (size_t i = 0; i < trait_count; i++) {
    if (!mono_has_trait(ctx, traits[i])) {
      char message[512];
      snprintf(message, sizeof(message),
               "Generic '%s' requires unknown trait '%s'", def->name,
               traits[i]);
      mono_report_error(ctx, inst->location, message);
      ok = 0;
      break;
    }

    if (!mono_type_implements_trait(ctx, traits[i], inst->type_args[arg_index])) {
      char message[512];
      snprintf(message, sizeof(message),
               "Type '%s' does not implement trait '%s' required by '%s'",
               inst->type_args[arg_index], traits[i], def->name);
      mono_report_error(ctx, inst->location, message);
      ok = 0;
      break;
    }
  }

  free_string_array(traits, trait_count);
  return ok;
}

static int mono_impl_is_repeated(const MonoContext *ctx,
                                 const ImplDeclaration *impl) {
  for (size_t i = 0; i < ctx->impl_count; i++) {
    const TraitImpl *other = &ctx->impls[i];
    if (mono_same_type(other->trait_name, impl->trait_name) &&
        mono_same_type(other->for_type_name, impl->for_type_name)) {
      return 1;
    }
  }
  return 0;
}

static int mono_add_impl(MonoContext *ctx, const ImplDeclaration *impl,
                         SourceLocation location) {
  const char *trait_name = impl->trait_name;
  const char *for_type_name = impl->for_type_name;
  if (!ctx || !trait_name || !for_type_name) {
    return 0;
  }

  if (!mono_has_trait(ctx, trait_name)) {
    char message[512];
    const TraitDef *named = mono_find_trait(ctx, trait_name);
    if (named) {
      snprintf(message, sizeof(message),
               "Trait '%s' takes %zu type argument%s, and this impl writes "
               "'%s'",
               named->name, named->type_param_count,
               named->type_param_count == 1 ? "" : "s", trait_name);
    } else {
      snprintf(message, sizeof(message),
               "Unknown trait '%s' in impl declaration", trait_name);
    }
    mono_report_error(ctx, location, message);
    return 0;
  }

  if (mono_impl_is_repeated(ctx, impl)) {
    char message[512];
    snprintf(message, sizeof(message), "Duplicate impl '%s for %s'", trait_name,
             for_type_name);
    mono_report_error(ctx, location, message);
    return 0;
  }

  TraitImpl *grown =
      realloc(ctx->impls, (ctx->impl_count + 1) * sizeof(TraitImpl));
  if (!grown) {
    mono_report_error(ctx, location,
                      "Failed to allocate storage for impl declaration");
    return 0;
  }

  ctx->impls = grown;
  ctx->impls[ctx->impl_count].trait_name = strdup(trait_name);
  ctx->impls[ctx->impl_count].for_type_name = strdup(for_type_name);
  ctx->impls[ctx->impl_count].methods = NULL;
  ctx->impls[ctx->impl_count].method_count = 0;
  ctx->impls[ctx->impl_count].type_params = impl->type_params;
  ctx->impls[ctx->impl_count].type_param_traits = impl->type_param_traits;
  ctx->impls[ctx->impl_count].type_param_count = impl->type_param_count;
  if (!ctx->impls[ctx->impl_count].trait_name ||
      !ctx->impls[ctx->impl_count].for_type_name) {
    free(ctx->impls[ctx->impl_count].trait_name);
    free(ctx->impls[ctx->impl_count].for_type_name);
    mono_report_error(ctx, location,
                      "Failed to allocate storage for impl declaration");
    return 0;
  }

  ctx->impl_count++;
  return 1;
}

static char *mono_sanitize_component(const char *value) {
  size_t len = value ? strlen(value) : 0;
  char *result = malloc(len + 1);
  if (!result) {
    return NULL;
  }

  for (size_t i = 0; i < len; i++) {
    char c = value[i];
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
        (c >= '0' && c <= '9') || c == '_') {
      result[i] = c;
    } else {
      result[i] = '_';
    }
  }
  result[len] = '\0';
  return result;
}

static char *mono_mangle_impl_method_name(const char *trait_name,
                                          const char *for_type_name,
                                          const char *method_name) {
  char *trait_part = mono_sanitize_component(trait_name);
  char *type_part = mono_sanitize_component(for_type_name);
  char *method_part = mono_sanitize_component(method_name);
  char *result = NULL;
  size_t len = 0;

  if (!trait_part || !type_part || !method_part) {
    free(trait_part);
    free(type_part);
    free(method_part);
    return NULL;
  }

  len = strlen("__trait_") + strlen(trait_part) + 2 + strlen(type_part) + 2 +
        strlen(method_part) + 1;
  result = malloc(len);
  if (result) {
    snprintf(result, len, "__trait_%s__%s__%s", trait_part, type_part,
             method_part);
  }

  free(trait_part);
  free(type_part);
  free(method_part);
  return result;
}

static int mono_signature_types_agree(const TraitDef *trait,
                                      const char *trait_type,
                                      const char *impl_type,
                                      const TraitImpl *impl) {
  char *self = "Self";
  char *named = impl->for_type_name;
  char **args = NULL;
  size_t count = 0;
  char *written;
  char *expected = NULL;
  char *actual;
  int agree;
  mono_trait_arguments(impl->trait_name, &args, &count);
  written = mono_substitute_written(trait_type, trait->type_params, args,
                                    count < trait->type_param_count
                                        ? count
                                        : trait->type_param_count);
  if (written) {
    expected = mono_substitute_written(written, &self, &named, 1);
  }
  actual = mono_substitute_written(impl_type, &self, &named, 1);
  agree = expected && actual && mono_same_type(expected, actual);
  free(written);
  free(expected);
  free(actual);
  if (args) {
    free_string_array(args, count);
  }
  return agree;
}

static int mono_validate_impl_methods(MonoContext *ctx, TraitImpl *impl,
                                      SourceLocation location) {
  TraitDef *trait = NULL;

  if (!ctx || !impl) {
    return 0;
  }

  trait = mono_find_trait(ctx, impl->trait_name);
  if (!trait) {
    return 0;
  }

  for (size_t i = 0; i < trait->method_count; i++) {
    ASTNode *trait_method = trait->methods[i];
    FunctionDeclaration *trait_fn =
        trait_method ? (FunctionDeclaration *)trait_method->data : NULL;
    ASTNode *impl_method = NULL;
    FunctionDeclaration *impl_fn = NULL;

    if (!trait_fn || !trait_fn->name) {
      continue;
    }

    impl_method =
        mono_find_function_method(impl->methods, impl->method_count,
                                  trait_fn->name);
    if (!impl_method) {
      char message[512];
      snprintf(message, sizeof(message),
               "Impl '%s for %s' is missing trait method '%s'",
               impl->trait_name, impl->for_type_name, trait_fn->name);
      mono_report_error(ctx, location, message);
      return 0;
    }

    impl_fn = (FunctionDeclaration *)impl_method->data;
    if (!impl_fn || impl_fn->parameter_count != trait_fn->parameter_count) {
      char message[512];
      snprintf(message, sizeof(message),
               "Impl method '%s' has a signature that does not match trait '%s'",
               trait_fn->name, impl->trait_name);
      mono_report_error(ctx, location, message);
      return 0;
    }

    for (size_t j = 0; j < trait_fn->parameter_count; j++) {
      if (!mono_signature_types_agree(trait, trait_fn->parameter_types[j],
                                      impl_fn->parameter_types[j], impl)) {
        char message[512];
        snprintf(message, sizeof(message),
                 "Impl method '%s' parameter %llu does not match trait '%s'",
                 trait_fn->name, (unsigned long long)(j + 1),
                 impl->trait_name);
        mono_report_error(ctx, location, message);
        return 0;
      }
    }

    if ((trait_fn->return_type || impl_fn->return_type) &&
        !mono_signature_types_agree(
            trait, trait_fn->return_type ? trait_fn->return_type : "void",
            impl_fn->return_type ? impl_fn->return_type : "void", impl)) {
      char message[512];
      snprintf(message, sizeof(message),
               "Impl method '%s' return type does not match trait '%s'",
               trait_fn->name, impl->trait_name);
      mono_report_error(ctx, location, message);
      return 0;
    }
  }

  return 1;
}

static char *mono_self_text(const char *text, const TraitImpl *impl) {
  char *self = "Self";
  char *named = impl->for_type_name;
  return mono_substitute_written(text, &self, &named, 1);
}

static int mono_name_self(char **slot, ASTNode *owner, void *context) {
  char *named = mono_self_text(*slot, (const TraitImpl *)context);
  (void)owner;
  if (named) {
    mettle_free_string(*slot);
    *slot = (char *)string_intern(named);
    free(named);
  }
  return 1;
}

static ASTNode *mono_create_impl_method_function(MonoContext *ctx,
                                                TraitImpl *impl,
                                                ASTNode *method) {
  ASTNode *clone = NULL;
  FunctionDeclaration *fn = NULL;
  char *mangled = NULL;

  if (!ctx || !impl || !method || method->type != AST_FUNCTION_DECLARATION) {
    return NULL;
  }

  clone = ast_clone_node(method);
  if (!clone) {
    return NULL;
  }

  fn = (FunctionDeclaration *)clone->data;
  if (!fn || !fn->name) {
    ast_destroy_node(clone);
    return NULL;
  }

  mangled = mono_mangle_impl_method_name(impl->trait_name, impl->for_type_name,
                                         fn->name);
  if (!mangled) {
    ast_destroy_node(clone);
    return NULL;
  }

  mettle_free_string(fn->name);
  fn->name = mangled;
  fn->is_exported = 0;

  for (size_t i = 0; i < fn->parameter_count; i++) {
    char *new_type = mono_self_text(fn->parameter_types[i], impl);
    if (new_type) {
      mettle_free_string(fn->parameter_types[i]);
      fn->parameter_types[i] = new_type;
    }
  }

  if (fn->return_type) {
    char *new_type = mono_self_text(fn->return_type, impl);
    if (new_type) {
      mettle_free_string(fn->return_type);
      fn->return_type = new_type;
    }
  }

  if (fn->body) {
    ast_visit_type_texts(fn->body, mono_name_self, impl);
  }
  if (impl->type_param_count > 0) {
    fn->type_param_count = impl->type_param_count;
    fn->type_params = calloc(impl->type_param_count, sizeof(char *));
    fn->type_param_traits = calloc(impl->type_param_count, sizeof(char *));
    for (size_t i = 0; fn->type_params && fn->type_param_traits &&
                       i < impl->type_param_count;
         i++) {
      fn->type_params[i] = (char *)string_intern(impl->type_params[i]);
      fn->type_param_traits[i] =
          impl->type_param_traits && impl->type_param_traits[i]
              ? (char *)string_intern(impl->type_param_traits[i])
              : NULL;
    }
  }

  return clone;
}

static size_t mono_pointer_hash(const char *key, size_t size) {
  uintptr_t v = (uintptr_t)key;
  v ^= v >> 17;
  v *= (uintptr_t)0x9E3779B97F4A7C15ull;
  v ^= v >> 29;
  return (size_t)v & (size - 1);
}

static int mono_instance_table_put(MonoContext *ctx, const char *key,
                                   long slot) {
  if ((ctx->instance_count + 1) * 2 > ctx->instance_table_size) {
    size_t size = ctx->instance_table_size ? ctx->instance_table_size * 2 : 64;
    const char **keys = calloc(size, sizeof(char *));
    long *slots = calloc(size, sizeof(long));
    if (!keys || !slots) {
      free(keys);
      free(slots);
      return 0;
    }
    for (size_t i = 0; i < ctx->instance_table_size; i++) {
      if (ctx->instance_keys[i]) {
        size_t h = mono_pointer_hash(ctx->instance_keys[i], size);
        while (keys[h]) {
          h = (h + 1) & (size - 1);
        }
        keys[h] = ctx->instance_keys[i];
        slots[h] = ctx->instance_slots[i];
      }
    }
    free(ctx->instance_keys);
    free(ctx->instance_slots);
    ctx->instance_keys = keys;
    ctx->instance_slots = slots;
    ctx->instance_table_size = size;
  }
  size_t h = mono_pointer_hash(key, ctx->instance_table_size);
  while (ctx->instance_keys[h] && ctx->instance_keys[h] != key) {
    h = (h + 1) & (ctx->instance_table_size - 1);
  }
  ctx->instance_keys[h] = key;
  ctx->instance_slots[h] = slot;
  return 1;
}

static long mono_instance_table_get(const MonoContext *ctx, const char *key) {
  if (!ctx->instance_table_size) {
    return 0;
  }
  size_t h = mono_pointer_hash(key, ctx->instance_table_size);
  while (ctx->instance_keys[h]) {
    if (ctx->instance_keys[h] == key) {
      return ctx->instance_slots[h];
    }
    h = (h + 1) & (ctx->instance_table_size - 1);
  }
  return 0;
}

static int mono_first_use(MonoContext *ctx, const char *key) {
  if ((ctx->recorded_use_count + 1) * 2 > ctx->recorded_use_size) {
    size_t size = ctx->recorded_use_size ? ctx->recorded_use_size * 2 : 64;
    const char **keys = calloc(size, sizeof(char *));
    if (!keys) {
      return 1;
    }
    for (size_t i = 0; i < ctx->recorded_use_size; i++) {
      if (ctx->recorded_uses[i]) {
        size_t h = mono_pointer_hash(ctx->recorded_uses[i], size);
        while (keys[h]) {
          h = (h + 1) & (size - 1);
        }
        keys[h] = ctx->recorded_uses[i];
      }
    }
    free(ctx->recorded_uses);
    ctx->recorded_uses = keys;
    ctx->recorded_use_size = size;
  }
  size_t h = mono_pointer_hash(key, ctx->recorded_use_size);
  while (ctx->recorded_uses[h]) {
    if (ctx->recorded_uses[h] == key) {
      return 0;
    }
    h = (h + 1) & (ctx->recorded_use_size - 1);
  }
  ctx->recorded_uses[h] = key;
  ctx->recorded_use_count++;
  return 1;
}

static void mono_spell_instance(const char *name, char **args, size_t count,
                                char *out, size_t cap) {
  size_t used = (size_t)snprintf(out, cap, "%s<", name);
  for (size_t i = 0; i < count && used < cap; i++) {
    char *shown = mono_displayed_argument(args[i]);
    used += (size_t)snprintf(out + used, cap - used, "%s%s", i ? ", " : "",
                             shown ? shown : args[i]);
    free(shown);
  }
  if (used < cap) {
    snprintf(out + used, cap - used, ">");
  }
}

static int mono_type_text_contains(const char *haystack, const char *needle) {
  size_t length = strlen(needle);
  if (length == 0 || strlen(haystack) <= length) {
    return 0;
  }
  for (const char *p = strstr(haystack, needle); p;
       p = strstr(p + 1, needle)) {
    int before = p == haystack || !mono_is_word_char(p[-1]);
    int after = !mono_is_word_char(p[length]);
    if (before && after) {
      return 1;
    }
  }
  return 0;
}

static int mono_add_instantiation(MonoContext *ctx, const char *generic_name,
                                  char **type_args, size_t type_arg_count,
                                  SourceLocation location) {
  char *mangled = NULL;
  int found = 0;
  Instantiation *inst = NULL;

  if (!ctx || !generic_name || !type_args) {
    return 0;
  }

  mangled = mangle_name(generic_name, type_args, type_arg_count);
  if (!mangled) {
    mono_report_error(ctx, location,
                      "Failed to allocate storage for generic instantiation");
    return 0;
  }

  const char *key = string_intern(mangled);
  found = key && mono_instance_table_get(ctx, key) > 0;

  if (found) {
    free(mangled);
    return 1;
  }

  for (long at = ctx->emitting_index; at > 0 && (size_t)at <= ctx->instance_count;
       at = ctx->instances[at - 1].requested_by) {
    const Instantiation *ancestor = &ctx->instances[at - 1];
    if (strcmp(ancestor->generic_name, generic_name) != 0 ||
        ancestor->type_arg_count != type_arg_count) {
      continue;
    }
    int grows = 0;
    int contains = 1;
    for (size_t i = 0; i < type_arg_count && contains; i++) {
      if (strcmp(ancestor->type_args[i], type_args[i]) == 0) {
        continue;
      }
      if (mono_type_text_contains(type_args[i], ancestor->type_args[i])) {
        grows = 1;
      } else {
        contains = 0;
      }
    }
    if (contains && grows) {
      char was[256];
      char wants[256];
      mono_spell_instance(generic_name, ancestor->type_args, type_arg_count,
                          was, sizeof(was));
      mono_spell_instance(generic_name, type_args, type_arg_count, wants,
                          sizeof(wants));
      char message[900];
      snprintf(message, sizeof(message),
               "'%s' needs copies without end: %s asks for %s, whose type "
               "arguments hold its own, and that copy would ask for a larger "
               "one again. Keep the type the same through the recursion, or "
               "recurse through a helper that is not generic",
               generic_name, was, wants);
      mono_report_error(ctx, location, message);
      free(mangled);
      return 0;
    }
  }

  Instantiation *grown = realloc(ctx->instances,
                                 (ctx->instance_count + 1) *
                                     sizeof(Instantiation));
  if (!grown) {
    free(mangled);
    mono_report_error(ctx, location,
                      "Failed to allocate storage for generic instantiation");
    return 0;
  }

  ctx->instances = grown;
  inst = &ctx->instances[ctx->instance_count];
  inst->generic_name = strdup(generic_name);
  inst->type_arg_count = type_arg_count;
  inst->type_args = malloc(type_arg_count * sizeof(char *));
  inst->mangled_name = mangled;
  inst->location = location;
  inst->user_site =
      ctx->emitting_site.line > 0 ? ctx->emitting_site : location;
  inst->emitted = 0;
  inst->requested_by = ctx->emitting_index;

  if (!inst->generic_name || !inst->type_args) {
    free(inst->generic_name);
    free(inst->type_args);
    free(inst->mangled_name);
    mono_report_error(ctx, location,
                      "Failed to allocate storage for generic instantiation");
    return 0;
  }

  for (size_t i = 0; i < type_arg_count; i++) {
    inst->type_args[i] = strdup(type_args[i]);
    if (!inst->type_args[i]) {
      free_string_array(inst->type_args, i);
      free(inst->generic_name);
      free(inst->mangled_name);
      mono_report_error(ctx, location,
                        "Failed to allocate storage for generic instantiation");
      return 0;
    }
  }

  if (!key || !mono_instance_table_put(ctx, key, (long)ctx->instance_count + 1)) {
    mono_report_error(ctx, location,
                      "Failed to allocate storage for generic instantiation");
    return 0;
  }
  ctx->instance_count++;
  return 1;
}

static int parse_generic_type_name(const char *type_str, char **out_base,
                                   char ***out_args, size_t *out_arg_count) {
  const char *lt = strchr(type_str, '<');
  if (!lt || strncmp(type_str, "Fn(", 3) == 0)
    return 0;

  size_t base_len = (size_t)(lt - type_str);
  *out_base = malloc(base_len + 1);
  memcpy(*out_base, type_str, base_len);
  (*out_base)[base_len] = '\0';

  const char *start = lt + 1;
  const char *end = type_str + strlen(type_str);

  const char *gt = NULL;
  int depth = 1;
  for (const char *p = start; *p; p++) {
    depth += mono_nesting_step(type_str, p);
    if (depth == 0) {
      gt = p;
      break;
    }
  }

  if (!gt) {
    free(*out_base);
    *out_base = NULL;
    return 0;
  }

  char **args = NULL;
  size_t count = 0;
  const char *p = start;

  while (p < gt) {
    while (p < gt && *p == ' ')
      p++;

    const char *arg_start = p;
    int inner_depth = 0;
    while (p < gt) {
      if (*p == ',' && inner_depth == 0)
        break;
      inner_depth += mono_nesting_step(type_str, p);
      p++;
    }

    const char *arg_end = p;
    while (arg_end > arg_start && *(arg_end - 1) == ' ')
      arg_end--;

    size_t arg_len = (size_t)(arg_end - arg_start);
    if (arg_len > 0) {
      args = realloc(args, (count + 1) * sizeof(char *));
      args[count] = malloc(arg_len + 1);
      memcpy(args[count], arg_start, arg_len);
      args[count][arg_len] = '\0';
      count++;
    }

    if (p < gt && *p == ',')
      p++;
  }

  const char *suffix = gt + 1;
  if (suffix < end && *suffix != '\0') {
  }

  *out_args = args;
  *out_arg_count = count;
  return 1;
}

static void record_generic_type_use(MonoContext *ctx, const char *type_name,
                                    SourceLocation location);

static char *mono_substitute_written(const char *text, char **params,
                                     char **args, size_t count);

static void mono_record_enum_payload_uses(MonoContext *ctx, const char *base,
                                          char **args, size_t arg_count,
                                          SourceLocation location) {
  const EnumDeclaration *found = NULL;
  const char *key = NULL;
  char *joined = NULL;
  size_t length = strlen(base) + 3;
  const char **grown = NULL;
  if (!ctx->module) {
    return;
  }
  for (size_t i = 0; i < ctx->module->declaration_count && !found; i++) {
    const ASTNode *decl = ctx->module->declarations[i];
    const EnumDeclaration *ed =
        decl && decl->type == AST_ENUM_DECLARATION
            ? (const EnumDeclaration *)decl->data
            : NULL;
    if (ed && ed->name && ed->type_param_count == arg_count &&
        strcmp(ed->name, base) == 0) {
      found = ed;
    }
  }
  if (!found) {
    return;
  }
  for (size_t i = 0; i < arg_count; i++) {
    length += strlen(args[i]) + 1;
  }
  joined = malloc(length);
  if (!joined) {
    return;
  }
  {
    size_t used = (size_t)snprintf(joined, length, "%s<", base);
    for (size_t i = 0; i < arg_count; i++) {
      used += (size_t)snprintf(joined + used, length - used, "%s%s",
                               i ? "," : "", args[i]);
    }
    snprintf(joined + used, length - used, ">");
  }
  key = string_intern(joined);
  free(joined);
  for (size_t i = 0; i < ctx->enum_use_count; i++) {
    if (ctx->enum_uses[i] == key) {
      return;
    }
  }
  grown = realloc(ctx->enum_uses, (ctx->enum_use_count + 1) * sizeof(char *));
  if (!grown) {
    return;
  }
  ctx->enum_uses = grown;
  ctx->enum_uses[ctx->enum_use_count++] = key;
  for (size_t v = 0; v < found->variant_count; v++) {
    char *payload = NULL;
    if (!found->variants[v].payload_type) {
      continue;
    }
    payload = mono_substitute_written(found->variants[v].payload_type,
                                      found->type_params, args, arg_count);
    if (payload) {
      record_generic_type_use(ctx, payload, location);
      free(payload);
    }
  }
}

static void record_generic_type_use(MonoContext *ctx, const char *type_name,
                                    SourceLocation location) {
  char *base = NULL;
  char **args = NULL;
  size_t arg_count = 0;

  if (!ctx || !type_name || !strchr(type_name, '<')) {
    return;
  }
  const char *key = string_intern(type_name);
  if (key && !mono_first_use(ctx, key)) {
    return;
  }

  if (!parse_generic_type_name(type_name, &base, &args, &arg_count)) {
    return;
  }

  for (size_t i = 0; i < arg_count; i++) {
    record_generic_type_use(ctx, args[i], location);
  }

  mono_add_instantiation(ctx, base, args, arg_count, location);
  mono_record_enum_payload_uses(ctx, base, args, arg_count, location);
  free(base);
  free_string_array(args, arg_count);
}

static char *substitute_type_string(const char *type_str, char **param_names,
                                    char **arg_names, size_t count,
                                    MonoContext *ctx);

static char *substitute_function_type_string(const char *type_str,
                                             char **param_names,
                                             char **arg_names, size_t count,
                                             MonoContext *ctx) {
  size_t head = 3;
  const char *params = type_str + head;
  const char *scan = params;
  int depth = 1;
  while (*scan && depth > 0) {
    if (*scan == '(')
      depth++;
    else if (*scan == ')')
      depth--;
    scan++;
  }
  if (depth != 0 || scan[0] != '-' || scan[1] != '>')
    return NULL;
  const char *params_end = scan - 1;
  const char *ret = scan + 2;
  const char *ret_end = ret;
  int angle = 0;
  while (*ret_end) {
    if (*ret_end == ' ' && angle == 0)
      break;
    angle += mono_nesting_step(type_str, ret_end);
    ret_end++;
  }

  size_t cap = strlen(type_str) * 4 + 64;
  for (size_t i = 0; i < count; i++)
    cap += strlen(arg_names[i]) * 8;
  char *out = malloc(cap);
  if (!out)
    return NULL;
  size_t len = 0;
  memcpy(out, type_str, head);
  len = head;

  const char *item = params;
  int item_angle = 0;
  for (const char *c = params; c <= params_end; c++) {
    int at_end = c == params_end;
    if (!at_end)
      item_angle += mono_nesting_step(type_str, c);
    if (at_end || (*c == ',' && item_angle == 0)) {
      if (c > item) {
        char *piece = malloc((size_t)(c - item) + 1);
        memcpy(piece, item, (size_t)(c - item));
        piece[c - item] = '\0';
        char *swapped =
            substitute_type_string(piece, param_names, arg_names, count, ctx);
        free(piece);
        size_t need = len + strlen(swapped) + strlen(ret_end) + 16;
        if (need > cap) {
          cap = need * 2;
          out = realloc(out, cap);
        }
        memcpy(out + len, swapped, strlen(swapped));
        len += strlen(swapped);
        free(swapped);
      }
      if (!at_end)
        out[len++] = ',';
      item = c + 1;
    }
  }
  out[len++] = ')';
  out[len++] = '-';
  out[len++] = '>';

  char *ret_piece = malloc((size_t)(ret_end - ret) + 1);
  memcpy(ret_piece, ret, (size_t)(ret_end - ret));
  ret_piece[ret_end - ret] = '\0';
  char *ret_swapped =
      substitute_type_string(ret_piece, param_names, arg_names, count, ctx);
  free(ret_piece);
  size_t need = len + strlen(ret_swapped) + strlen(ret_end) + 1;
  if (need > cap) {
    cap = need;
    out = realloc(out, cap);
  }
  memcpy(out + len, ret_swapped, strlen(ret_swapped));
  len += strlen(ret_swapped);
  free(ret_swapped);
  strcpy(out + len, ret_end);
  return out;
}

static char *substitute_type_string(const char *type_str, char **param_names,
                                    char **arg_names, size_t count,
                                    MonoContext *ctx) {
  if (!type_str)
    return NULL;

  if ((strncmp(type_str, "fn(", 3) == 0 || strncmp(type_str, "Fn(", 3) == 0)) {
    char *function_type = substitute_function_type_string(
        type_str, param_names, arg_names, count, ctx);
    if (function_type)
      return function_type;
  }

  size_t ts_len = strlen(type_str);

  size_t core_len = ts_len;
  size_t ptr_count = 0;
  char *array_suffix = NULL;

  const char *lbr = NULL;
  int depth = 0;
  for (size_t i = 0; i < ts_len; i++) {
    if (type_str[i] == '[' && depth == 0) {
      lbr = type_str + i;
      break;
    }
    depth += mono_nesting_step(type_str, type_str + i);
  }

  if (lbr) {
    array_suffix = mono_substitute_written(lbr, param_names, arg_names, count);
    core_len = (size_t)(lbr - type_str);
  }

  while (core_len > 0 && type_str[core_len - 1] == '*') {
    ptr_count++;
    core_len--;
  }

  char *core = malloc(core_len + 1);
  memcpy(core, type_str, core_len);
  core[core_len] = '\0';

  for (size_t i = 0; i < count; i++) {
    if (strcmp(core, param_names[i]) == 0) {
      free(core);
      int grouped = (ptr_count > 0 || array_suffix) &&
                    (strncmp(arg_names[i], "fn(", 3) == 0 ||
                     strncmp(arg_names[i], "Fn(", 3) == 0);
      size_t result_len = strlen(arg_names[i]) + ptr_count +
                          (array_suffix ? strlen(array_suffix) : 0) + 3;
      char *result = malloc(result_len);
      snprintf(result, result_len, grouped ? "(%s)" : "%s", arg_names[i]);
      for (size_t j = 0; j < ptr_count; j++)
        strcat(result, "*");
      if (array_suffix) {
        strcat(result, array_suffix);
        free(array_suffix);
      }
      return result;
    }
  }

  char *gen_base = NULL;
  char **gen_args = NULL;
  size_t gen_arg_count = 0;
  if (parse_generic_type_name(core, &gen_base, &gen_args, &gen_arg_count)) {
    char **subst_args = malloc(gen_arg_count * sizeof(char *));
    for (size_t i = 0; i < gen_arg_count; i++) {
      subst_args[i] =
          substitute_type_string(gen_args[i], param_names, arg_names, count, ctx);
    }

    int owned = !ctx || find_generic_def(ctx, gen_base) != NULL;
    char *mangled = owned ? mangle_name(gen_base, subst_args, gen_arg_count)
                          : written_generic_name(gen_base, subst_args,
                                                 gen_arg_count);

    if (ctx && owned) {
      int found = mangled && mono_instance_table_get(
                                 ctx, string_intern(mangled)) > 0;
      if (!found) {
        SourceLocation internal_location = {0, 0, NULL};
        mono_add_instantiation(ctx, gen_base, subst_args, gen_arg_count,
                               internal_location);
      }
    }

    size_t result_len =
        strlen(mangled) + ptr_count +
        (array_suffix ? strlen(array_suffix) : 0) + 1;
    char *result = malloc(result_len);
    strcpy(result, mangled);
    for (size_t j = 0; j < ptr_count; j++)
      strcat(result, "*");
    if (array_suffix) {
      strcat(result, array_suffix);
      free(array_suffix);
    }

    free(mangled);
    free(gen_base);
    for (size_t i = 0; i < gen_arg_count; i++) {
      free(gen_args[i]);
      free(subst_args[i]);
    }
    free(gen_args);
    free(subst_args);
    free(core);
    return result;
  }

  if (array_suffix && strcmp(array_suffix, lbr) != 0) {
    size_t result_len = core_len + ptr_count + strlen(array_suffix) + 1;
    char *result = malloc(result_len);
    snprintf(result, result_len, "%.*s%s", (int)(core_len + ptr_count),
             type_str, array_suffix);
    free(core);
    free(array_suffix);
    return result;
  }
  free(core);
  free(array_suffix);

  return strdup(type_str);
}

static void substitute_lambda_signature(FunctionDeclaration *lambda,
                                        char **param_names, char **arg_names,
                                        size_t count, MonoContext *ctx) {
  if (!lambda) {
    return;
  }
  for (size_t i = 0; i <= lambda->parameter_count; i++) {
    char **slot = i < lambda->parameter_count ? &lambda->parameter_types[i]
                                              : &lambda->return_type;
    char *new_type = *slot ? substitute_type_string(*slot, param_names,
                                                    arg_names, count, ctx)
                           : NULL;
    if (new_type) {
      mettle_free_string(*slot);
      *slot = new_type;
    }
  }
}

static int mono_walks_children(ASTNodeType type) {
  return type == AST_AGGREGATE_LITERAL || type == AST_FUNC_PTR_CALL ||
         type == AST_GPU_LAUNCH || type == AST_VALUE_SCOPE ||
         type == AST_YIELD_STATEMENT;
}

static void substitute_named_parameter(ASTNode *node, char **param_names,
                                       char **arg_names, size_t count) {
  Identifier *id = (Identifier *)node->data;
  for (size_t i = 0; id && id->name && i < count; i++) {
    if (strcmp(id->name, param_names[i]) != 0) {
      continue;
    }
    if (!generic_argument_is_constant(arg_names[i])) {
      mettle_free_string(id->name);
      id->name = (char *)string_intern(arg_names[i]);
      return;
    }
    ASTNode *number = ast_create_number_literal(
        strtoll(arg_names[i], NULL, 10), node->location, 10);
    if (number) {
      free(node->data);
      node->type = number->type;
      node->data = number->data;
      free(number);
    }
    return;
  }
}

static void substitute_types_in_ast(ASTNode *node, char **param_names,
                                    char **arg_names, size_t count,
                                    MonoContext *ctx) {
  if (!node)
    return;

  switch (node->type) {
  case AST_IDENTIFIER:
    substitute_named_parameter(node, param_names, arg_names, count);
    break;
  case AST_VAR_DECLARATION: {
    VarDeclaration *vd = (VarDeclaration *)node->data;
    if (vd && vd->type_name) {
      char *new_type =
          substitute_type_string(vd->type_name, param_names, arg_names, count, ctx);
      if (new_type) {
        mettle_free_string(vd->type_name);
        vd->type_name = new_type;
      }
    }
    if (vd && vd->initializer) {
      substitute_types_in_ast(vd->initializer, param_names, arg_names, count, ctx);
    }
    break;
  }
  case AST_NEW_EXPRESSION: {
    NewExpression *ne = (NewExpression *)node->data;
    if (ne && ne->type_name) {
      char *new_type =
          substitute_type_string(ne->type_name, param_names, arg_names, count, ctx);
      if (new_type) {
        mettle_free_string(ne->type_name);
        ne->type_name = new_type;
      }
    }
    for (size_t i = 0; i < node->child_count; i++) {
      substitute_types_in_ast(node->children[i], param_names, arg_names, count,
                              ctx);
    }
    break;
  }
  case AST_FUNCTION_CALL: {
    CallExpression *ce = (CallExpression *)node->data;
    if (ce) {
      if (ce->type_arg_count > 0 && ce->type_args) {
        for (size_t i = 0; i < ce->type_arg_count; i++) {
          char *new_arg = substitute_type_string(ce->type_args[i], param_names,
                                                 arg_names, count, ctx);
          if (new_arg) {
            mettle_free_string(ce->type_args[i]);
            ce->type_args[i] = new_arg;
          }
        }
      }
      if (mono_is_type_query(ce->function_name) &&
          ce->argument_count == 1 && ce->arguments[0] &&
          ce->arguments[0]->type == AST_IDENTIFIER) {
        Identifier *type_id = (Identifier *)ce->arguments[0]->data;
        char *new_name =
            type_id && type_id->name
                ? substitute_type_string(type_id->name, param_names, arg_names,
                                         count, ctx)
                : NULL;
        if (new_name) {
          mettle_free_string(type_id->name);
          type_id->name = new_name;
        }
      }
      for (size_t i = 0; i < ce->argument_count; i++) {
        substitute_types_in_ast(ce->arguments[i], param_names, arg_names, count,
                                ctx);
      }
      if (ce->object) {
        substitute_types_in_ast(ce->object, param_names, arg_names, count, ctx);
      }
    }
    break;
  }
  case AST_PROGRAM: {
    Program *prog = (Program *)node->data;
    if (prog) {
      for (size_t i = 0; i < prog->declaration_count; i++) {
        substitute_types_in_ast(prog->declarations[i], param_names, arg_names,
                                count, ctx);
      }
    }
    break;
  }
  case AST_RETURN_STATEMENT: {
    ReturnStatement *rs = (ReturnStatement *)node->data;
    if (rs && rs->value) {
      substitute_types_in_ast(rs->value, param_names, arg_names, count, ctx);
    }
    break;
  }
  case AST_ASSIGNMENT: {
    Assignment *as = (Assignment *)node->data;
    if (as) {
      if (as->value)
        substitute_types_in_ast(as->value, param_names, arg_names, count, ctx);
      if (as->target)
        substitute_types_in_ast(as->target, param_names, arg_names, count, ctx);
    }
    break;
  }
  case AST_IF_STATEMENT: {
    IfStatement *is = (IfStatement *)node->data;
    if (is) {
      substitute_types_in_ast(is->condition, param_names, arg_names, count, ctx);
      substitute_types_in_ast(is->then_branch, param_names, arg_names, count, ctx);
      for (size_t i = 0; i < is->else_if_count; i++) {
        substitute_types_in_ast(is->else_ifs[i].condition, param_names,
                                arg_names, count, ctx);
        substitute_types_in_ast(is->else_ifs[i].body, param_names, arg_names,
                                count, ctx);
      }
      if (is->else_branch)
        substitute_types_in_ast(is->else_branch, param_names, arg_names, count,
                                ctx);
    }
    break;
  }
  case AST_WHILE_STATEMENT: {
    WhileStatement *ws = (WhileStatement *)node->data;
    if (ws) {
      substitute_types_in_ast(ws->condition, param_names, arg_names, count, ctx);
      substitute_types_in_ast(ws->body, param_names, arg_names, count, ctx);
    }
    break;
  }
  case AST_FOR_STATEMENT: {
    ForStatement *fs = (ForStatement *)node->data;
    if (fs) {
      if (fs->initializer)
        substitute_types_in_ast(fs->initializer, param_names, arg_names, count,
                                ctx);
      if (fs->condition)
        substitute_types_in_ast(fs->condition, param_names, arg_names, count,
                                ctx);
      if (fs->increment)
        substitute_types_in_ast(fs->increment, param_names, arg_names, count,
                                ctx);
      if (fs->body)
        substitute_types_in_ast(fs->body, param_names, arg_names, count, ctx);
    }
    break;
  }
  case AST_SWITCH_STATEMENT: {
    SwitchStatement *ss = (SwitchStatement *)node->data;
    if (ss) {
      substitute_types_in_ast(ss->expression, param_names, arg_names, count,
                              ctx);
      for (size_t i = 0; i < ss->case_count; i++) {
        substitute_types_in_ast(ss->cases[i], param_names, arg_names, count,
                                ctx);
      }
    }
    break;
  }
  case AST_MATCH_STATEMENT: {
    MatchStatement *ms = (MatchStatement *)node->data;
    if (ms) {
      substitute_types_in_ast(ms->expression, param_names, arg_names, count, ctx);
      for (size_t i = 0; i < ms->arm_count; i++) {
        char *named = ms->arms[i].qualifier
                          ? substitute_type_string(ms->arms[i].qualifier,
                                                   param_names, arg_names,
                                                   count, ctx)
                          : NULL;
        if (named) {
          mettle_free_string(ms->arms[i].qualifier);
          ms->arms[i].qualifier = named;
        }
        substitute_types_in_ast(ms->arms[i].body, param_names, arg_names, count, ctx);
      }
    }
    break;
  }
  case AST_CASE_CLAUSE: {
    CaseClause *cc = (CaseClause *)node->data;
    if (cc) {
      if (cc->value)
        substitute_types_in_ast(cc->value, param_names, arg_names, count, ctx);
      if (cc->value_high)
        substitute_types_in_ast(cc->value_high, param_names, arg_names, count,
                                ctx);
      if (cc->body)
        substitute_types_in_ast(cc->body, param_names, arg_names, count, ctx);
    }
    break;
  }
  case AST_CAST_EXPRESSION: {
    CastExpression *ce = (CastExpression *)node->data;
    if (ce) {
      if (ce->type_name) {
        char *new_type = substitute_type_string(ce->type_name, param_names,
                                                arg_names, count, ctx);
        if (new_type) {
          mettle_free_string(ce->type_name);
          ce->type_name = new_type;
        }
      }
      substitute_types_in_ast(ce->operand, param_names, arg_names, count, ctx);
    }
    break;
  }
  case AST_BINARY_EXPRESSION: {
    BinaryExpression *be = (BinaryExpression *)node->data;
    if (be) {
      substitute_types_in_ast(be->left, param_names, arg_names, count, ctx);
      substitute_types_in_ast(be->right, param_names, arg_names, count, ctx);
    }
    break;
  }
  case AST_UNARY_EXPRESSION: {
    UnaryExpression *ue = (UnaryExpression *)node->data;
    if (ue && ue->operand) {
      substitute_types_in_ast(ue->operand, param_names, arg_names, count, ctx);
    }
    break;
  }
  case AST_MEMBER_ACCESS: {
    MemberAccess *ma = (MemberAccess *)node->data;
    if (ma && ma->object) {
      substitute_types_in_ast(ma->object, param_names, arg_names, count, ctx);
    }
    break;
  }
  case AST_INDEX_EXPRESSION: {
    ArrayIndexExpression *ie = (ArrayIndexExpression *)node->data;
    if (ie) {
      if (ie->array)
        substitute_types_in_ast(ie->array, param_names, arg_names, count, ctx);
      if (ie->index)
        substitute_types_in_ast(ie->index, param_names, arg_names, count, ctx);
    }
    break;
  }
  case AST_DEFER_STATEMENT:
  case AST_ERRDEFER_STATEMENT: {
    DeferStatement *ds = (DeferStatement *)node->data;
    if (ds && ds->statement)
      substitute_types_in_ast(ds->statement, param_names, arg_names, count, ctx);
    break;
  }
  case AST_LAMBDA_EXPRESSION: {
    substitute_lambda_signature((FunctionDeclaration *)node->data, param_names,
                                arg_names, count, ctx);
    for (size_t i = 0; i < node->child_count; i++) {
      substitute_types_in_ast(node->children[i], param_names, arg_names, count,
                              ctx);
    }
    break;
  }
  default:
    for (size_t i = 0; mono_walks_children(node->type) && i < node->child_count;
         i++) {
      substitute_types_in_ast(node->children[i], param_names, arg_names, count,
                              ctx);
    }
    break;
  }
}

static int mono_add_function_def(MonoContext *ctx, ASTNode *decl) {
  FunctionDeclaration *fd = (FunctionDeclaration *)decl->data;
  GenericDef *grown =
      realloc(ctx->defs, (ctx->def_count + 1) * sizeof(GenericDef));
  GenericDef *def;
  if (!grown) {
    mono_report_error(ctx, decl->location,
                      "Out of memory collecting generic definitions");
    return 0;
  }
  ctx->defs = grown;
  def = &ctx->defs[ctx->def_count++];
  def->name = strdup(fd->name);
  def->node = decl;
  def->type_param_count = fd->type_param_count;
  def->type_params = malloc(fd->type_param_count * sizeof(char *));
  def->type_param_traits = malloc(fd->type_param_count * sizeof(char *));
  def->is_struct = 0;
  for (size_t j = 0; j < fd->type_param_count; j++) {
    def->type_params[j] = strdup(fd->type_params[j]);
    def->type_param_traits[j] = fd->type_param_traits && fd->type_param_traits[j]
                                    ? strdup(fd->type_param_traits[j])
                                    : NULL;
    mono_validate_bound_traits(ctx, def->type_param_traits[j],
                               fd->overload_name ? fd->overload_name : fd->name,
                               decl->location);
  }
  return 1;
}

static void collect_generic_defs(ASTNode *program, MonoContext *ctx) {
  Program *prog = (Program *)program->data;
  if (!prog)
    return;

  for (size_t i = 0; i < prog->declaration_count; i++) {
    ASTNode *decl = prog->declarations[i];
    if (decl && decl->type == AST_TRAIT_DECLARATION) {
      TraitDeclaration *td = (TraitDeclaration *)decl->data;
      if (td && td->name) {
        if (mono_add_trait(ctx, td->name, decl->location)) {
          TraitDef *trait = mono_find_trait(ctx, td->name);
          if (trait) {
            trait->methods = td->methods;
            trait->method_count = td->method_count;
            trait->type_params = td->type_params;
            trait->type_param_count = td->type_param_count;
          }
        }
      }
    }
  }

  for (size_t i = 0; i < prog->declaration_count; i++) {
    ASTNode *decl = prog->declarations[i];
    if (!decl)
      continue;

    if (decl->type == AST_IMPL_DECLARATION) {
      ImplDeclaration *impl = (ImplDeclaration *)decl->data;
      if (impl && impl->trait_name && impl->for_type_name) {
        size_t old_count = ctx->impl_count;
        if (mono_add_impl(ctx, impl, decl->location) &&
            ctx->impl_count > old_count) {
          ctx->impls[ctx->impl_count - 1].methods = impl->methods;
          ctx->impls[ctx->impl_count - 1].method_count = impl->method_count;
          mono_validate_impl_methods(ctx, &ctx->impls[ctx->impl_count - 1],
                                     decl->location);
        }
      }
    } else if (decl->type == AST_STRUCT_DECLARATION) {
      StructDeclaration *sd = (StructDeclaration *)decl->data;
      if (sd && sd->type_param_count > 0) {
        GenericDef *new_defs =
            realloc(ctx->defs, (ctx->def_count + 1) * sizeof(GenericDef));
        if (!new_defs) {
          mono_report_error(ctx, decl->location,
                            "Out of memory collecting generic definitions");
          return;
        }
        ctx->defs = new_defs;
        GenericDef *def = &ctx->defs[ctx->def_count];
        def->name = strdup(sd->name);
        def->node = decl;
        def->type_param_count = sd->type_param_count;
        def->type_params = malloc(sd->type_param_count * sizeof(char *));
        def->type_param_traits = malloc(sd->type_param_count * sizeof(char *));
        for (size_t j = 0; j < sd->type_param_count; j++) {
          def->type_params[j] = strdup(sd->type_params[j]);
          def->type_param_traits[j] =
              sd->type_param_traits && sd->type_param_traits[j]
                  ? strdup(sd->type_param_traits[j])
                  : NULL;
          if (!mono_validate_bound_traits(ctx, def->type_param_traits[j],
                                          sd->name, decl->location)) {
            continue;
          }
        }
        def->is_struct = 1;
        ctx->def_count++;
      }
    } else if (decl->type == AST_FUNCTION_DECLARATION) {
      FunctionDeclaration *fd = (FunctionDeclaration *)decl->data;
      if (fd && fd->type_param_count > 0 &&
          !mono_add_function_def(ctx, decl)) {
        return;
      }
    }
  }
}

static void collect_type_instantiations(ASTNode *node, MonoContext *ctx);

static void collect_function_instantiations(ASTNode *node, MonoContext *ctx) {
  FunctionDeclaration *fd = (FunctionDeclaration *)node->data;
  if (!fd || fd->type_param_count != 0) {
    return;
  }
  long saved_index = ctx->emitting_index;
  if (fd->is_generic_instance && fd->name && fd->instance_number > 0 &&
      (size_t)fd->instance_number <= ctx->instance_count &&
      strcmp(ctx->instances[fd->instance_number - 1].mangled_name, fd->name) ==
          0) {
    ctx->emitting_index = fd->instance_number;
  }
  if (fd->body) {
    collect_type_instantiations(fd->body, ctx);
  }
  ctx->emitting_index = saved_index;
  for (size_t i = 0; i < fd->parameter_count; i++) {
    if (fd->parameter_types[i]) {
      record_generic_type_use(ctx, fd->parameter_types[i], node->location);
    }
  }
  if (fd->return_type) {
    record_generic_type_use(ctx, fd->return_type, node->location);
  }
}

static void record_queried_type(MonoContext *ctx, const CallExpression *call,
                                SourceLocation location) {
  const Identifier *named =
      mono_is_type_query(call->function_name) && call->argument_count >= 1 &&
              call->arguments[0] && call->arguments[0]->type == AST_IDENTIFIER
          ? (const Identifier *)call->arguments[0]->data
          : NULL;
  if (named && named->name && strchr(named->name, '<')) {
    record_generic_type_use(ctx, named->name, location);
  }
}

static void collect_type_instantiations(ASTNode *node, MonoContext *ctx) {
  if (!node)
    return;

  switch (node->type) {
  case AST_VAR_DECLARATION: {
    VarDeclaration *vd = (VarDeclaration *)node->data;
    if (vd && vd->type_name) {
      record_generic_type_use(ctx, vd->type_name, node->location);
    }
    if (vd && vd->initializer)
      collect_type_instantiations(vd->initializer, ctx);
    break;
  }
  case AST_NEW_EXPRESSION: {
    NewExpression *ne = (NewExpression *)node->data;
    if (ne && ne->type_name) {
      record_generic_type_use(ctx, ne->type_name, node->location);
    }
    break;
  }
  case AST_FUNCTION_CALL: {
    CallExpression *ce = (CallExpression *)node->data;
    if (ce && ce->type_arg_count > 0 && ce->function_name) {
      mono_add_instantiation(ctx, ce->function_name, ce->type_args,
                             ce->type_arg_count, node->location);
    }
    if (ce) {
      record_queried_type(ctx, ce, node->location);
      for (size_t i = 0; i < ce->argument_count; i++)
        collect_type_instantiations(ce->arguments[i], ctx);
      if (ce->object)
        collect_type_instantiations(ce->object, ctx);
    }
    break;
  }
  case AST_LAMBDA_EXPRESSION:
  case AST_FUNCTION_DECLARATION:
    collect_function_instantiations(node, ctx);
    break;
  case AST_STRUCT_DECLARATION: {
    StructDeclaration *sd = (StructDeclaration *)node->data;
    if (sd && sd->type_param_count == 0) {
      for (size_t i = 0; i < sd->field_count; i++) {
        record_generic_type_use(ctx, sd->field_types[i], node->location);
      }
      for (size_t i = 0; i < sd->method_count; i++) {
        ASTNode *method = sd->methods[i];
        FunctionDeclaration *md =
            method ? (FunctionDeclaration *)method->data : NULL;
        if (!md) {
          continue;
        }
        for (size_t p = 0; p < md->parameter_count; p++) {
          record_generic_type_use(ctx, md->parameter_types[p],
                                  method->location);
        }
        record_generic_type_use(ctx, md->return_type, method->location);
        if (md->body) {
          collect_type_instantiations(md->body, ctx);
        }
      }
    }
    break;
  }
  case AST_PROGRAM: {
    Program *prog = (Program *)node->data;
    if (prog) {
      for (size_t i = 0; i < prog->declaration_count; i++)
        collect_type_instantiations(prog->declarations[i], ctx);
    }
    break;
  }
  case AST_RETURN_STATEMENT: {
    ReturnStatement *rs = (ReturnStatement *)node->data;
    if (rs && rs->value)
      collect_type_instantiations(rs->value, ctx);
    break;
  }
  case AST_ASSIGNMENT: {
    Assignment *as = (Assignment *)node->data;
    if (as) {
      if (as->value)
        collect_type_instantiations(as->value, ctx);
      if (as->target)
        collect_type_instantiations(as->target, ctx);
    }
    break;
  }
  case AST_IF_STATEMENT: {
    IfStatement *is_stmt = (IfStatement *)node->data;
    if (is_stmt) {
      collect_type_instantiations(is_stmt->condition, ctx);
      collect_type_instantiations(is_stmt->then_branch, ctx);
      for (size_t i = 0; i < is_stmt->else_if_count; i++) {
        collect_type_instantiations(is_stmt->else_ifs[i].condition, ctx);
        collect_type_instantiations(is_stmt->else_ifs[i].body, ctx);
      }
      if (is_stmt->else_branch)
        collect_type_instantiations(is_stmt->else_branch, ctx);
    }
    break;
  }
  case AST_WHILE_STATEMENT: {
    WhileStatement *ws = (WhileStatement *)node->data;
    if (ws) {
      collect_type_instantiations(ws->condition, ctx);
      collect_type_instantiations(ws->body, ctx);
    }
    break;
  }
  case AST_FOR_STATEMENT: {
    ForStatement *fs = (ForStatement *)node->data;
    if (fs) {
      if (fs->initializer)
        collect_type_instantiations(fs->initializer, ctx);
      if (fs->condition)
        collect_type_instantiations(fs->condition, ctx);
      if (fs->increment)
        collect_type_instantiations(fs->increment, ctx);
      if (fs->body)
        collect_type_instantiations(fs->body, ctx);
    }
    break;
  }
  case AST_SWITCH_STATEMENT: {
    SwitchStatement *ss = (SwitchStatement *)node->data;
    if (ss) {
      collect_type_instantiations(ss->expression, ctx);
      for (size_t i = 0; i < ss->case_count; i++)
        collect_type_instantiations(ss->cases[i], ctx);
    }
    break;
  }
  case AST_MATCH_STATEMENT: {
    MatchStatement *ms = (MatchStatement *)node->data;
    if (ms) {
      collect_type_instantiations(ms->expression, ctx);
      for (size_t i = 0; i < ms->arm_count; i++)
        collect_type_instantiations(ms->arms[i].body, ctx);
    }
    break;
  }
  case AST_CASE_CLAUSE: {
    CaseClause *cc = (CaseClause *)node->data;
    if (cc) {
      if (cc->value)
        collect_type_instantiations(cc->value, ctx);
      if (cc->body)
        collect_type_instantiations(cc->body, ctx);
    }
    break;
  }
  case AST_CAST_EXPRESSION: {
    CastExpression *ce = (CastExpression *)node->data;
    if (ce && ce->operand)
      collect_type_instantiations(ce->operand, ctx);
    break;
  }
  case AST_BINARY_EXPRESSION: {
    BinaryExpression *be = (BinaryExpression *)node->data;
    if (be) {
      collect_type_instantiations(be->left, ctx);
      collect_type_instantiations(be->right, ctx);
    }
    break;
  }
  case AST_UNARY_EXPRESSION: {
    UnaryExpression *ue = (UnaryExpression *)node->data;
    if (ue && ue->operand)
      collect_type_instantiations(ue->operand, ctx);
    break;
  }
  case AST_MEMBER_ACCESS: {
    MemberAccess *ma = (MemberAccess *)node->data;
    if (ma && ma->object)
      collect_type_instantiations(ma->object, ctx);
    break;
  }
  case AST_INDEX_EXPRESSION: {
    ArrayIndexExpression *ie = (ArrayIndexExpression *)node->data;
    if (ie) {
      if (ie->array)
        collect_type_instantiations(ie->array, ctx);
      if (ie->index)
        collect_type_instantiations(ie->index, ctx);
    }
    break;
  }
  case AST_DEFER_STATEMENT:
  case AST_ERRDEFER_STATEMENT: {
    DeferStatement *ds = (DeferStatement *)node->data;
    if (ds && ds->statement)
      collect_type_instantiations(ds->statement, ctx);
    break;
  }
  default:
    for (size_t i = 0; mono_walks_children(node->type) && i < node->child_count;
         i++) {
      collect_type_instantiations(node->children[i], ctx);
    }
    break;
  }
}

static GenericDef *find_generic_def(MonoContext *ctx, const char *name);

static void rewrite_generic_type_name_in_place(char **slot,
                                               const char **type_params,
                                               const char **concrete_types,
                                               size_t type_param_count,
                                               MonoContext *ctx) {
  char *type_str = *slot;
  size_t len = strlen(type_str);
  size_t ptr_count = 0;
  char *base = NULL;
  char **args = NULL;
  size_t arg_count = 0;
  const char *array_suffix = NULL;
  int depth = 0;

  (void)type_params;
  (void)concrete_types;
  (void)type_param_count;

  for (size_t i = 0; i < len; i++) {
    if (type_str[i] == '[' && depth == 0) {
      array_suffix = type_str + i;
      len = i;
      break;
    }
    depth += mono_nesting_step(type_str, type_str + i);
  }

  while (len > 0 && type_str[len - 1] == '*') {
    ptr_count++;
    len--;
  }

  char *core = malloc(len + 1);
  memcpy(core, type_str, len);
  core[len] = '\0';

  if (parse_generic_type_name(core, &base, &args, &arg_count)) {
    if (ctx && !find_generic_def(ctx, base)) {
      free(base);
      for (size_t i = 0; i < arg_count; i++)
        free(args[i]);
      free(args);
      free(core);
      return;
    }
    char *mangled = mangle_name(base, args, arg_count);
    size_t new_len = strlen(mangled) + ptr_count +
                     (array_suffix ? strlen(array_suffix) : 0) + 1;
    char *new_type = malloc(new_len);
    strcpy(new_type, mangled);
    for (size_t i = 0; i < ptr_count; i++)
      strcat(new_type, "*");
    if (array_suffix)
      strcat(new_type, array_suffix);
    mettle_free_string(*slot);
    *slot = new_type;
    free(mangled);
    free(base);
    for (size_t i = 0; i < arg_count; i++)
      free(args[i]);
    free(args);
  }
  free(core);
}

static void rewrite_generic_references(ASTNode *node, MonoContext *ctx);

char *mono_instance_type_name(const char *written) {
  char *slot = written ? strdup(written) : NULL;
  if (slot) {
    rewrite_generic_type_name_in_place(&slot, NULL, NULL, 0, NULL);
  }
  return slot;
}

char *mono_substitute_type_params(const char *text, char **params,
                                  char **args, size_t count) {
  return text ? mono_substitute_written(text, params, args, count) : NULL;
}

static void rewrite_function_references(ASTNode *node, MonoContext *ctx) {
  FunctionDeclaration *fd = (FunctionDeclaration *)node->data;
  if (!fd || fd->type_param_count != 0) {
    return;
  }
  for (size_t i = 0; i < fd->parameter_count; i++) {
    if (fd->parameter_types[i]) {
      rewrite_generic_type_name_in_place(&fd->parameter_types[i], NULL, NULL, 0,
                                         ctx);
    }
  }
  if (fd->return_type) {
    rewrite_generic_type_name_in_place(&fd->return_type, NULL, NULL, 0, ctx);
  }
  if (fd->body) {
    rewrite_generic_references(fd->body, ctx);
  }
}

static void rewrite_generic_references(ASTNode *node, MonoContext *ctx) {
  if (!node)
    return;

  switch (node->type) {
  case AST_VAR_DECLARATION: {
    VarDeclaration *vd = (VarDeclaration *)node->data;
    if (vd && vd->type_name) {
      rewrite_generic_type_name_in_place(&vd->type_name, NULL, NULL, 0, ctx);
    }
    if (vd && vd->initializer)
      rewrite_generic_references(vd->initializer, ctx);
    break;
  }
  case AST_NEW_EXPRESSION: {
    NewExpression *ne = (NewExpression *)node->data;
    if (ne && ne->type_name) {
      char *base = NULL;
      char **args = NULL;
      size_t arg_count = 0;
      if (parse_generic_type_name(ne->type_name, &base, &args, &arg_count)) {
        char *mangled = mangle_name(base, args, arg_count);
        mettle_free_string(ne->type_name);
        ne->type_name = mangled;
        free(base);
        for (size_t i = 0; i < arg_count; i++)
          free(args[i]);
        free(args);
      }
    }
    break;
  }
  case AST_FUNCTION_CALL: {
    CallExpression *ce = (CallExpression *)node->data;
    if (ce && ce->type_arg_count > 0 && ce->function_name) {
      char *written = written_generic_name(ce->function_name, ce->type_args,
                                           ce->type_arg_count);
      char *mangled =
          mangle_name(ce->function_name, ce->type_args, ce->type_arg_count);
      mettle_free_string(ce->function_name);
      ce->function_name = mangled;
      if (written) {
        mettle_free_string(ce->written_name);
        ce->written_name = written;
      }
      for (size_t i = 0; i < ce->type_arg_count; i++)
        mettle_free_string(ce->type_args[i]);
      free(ce->type_args);
      ce->type_args = NULL;
      ce->type_arg_count = 0;
    }
    if (ce && ce->is_function_reference && ce->function_name &&
        ce->argument_count == 0) {
      ASTNode *identifier =
          ast_create_identifier(ce->function_name, node->location);
      if (identifier && identifier->data) {
        node->type = AST_IDENTIFIER;
        node->data = identifier->data;
        node->child_count = 0;
        free(identifier);
        free(ce);
        break;
      }
      if (identifier) {
        ast_destroy_node(identifier);
      }
    }
    if (ce) {
      for (size_t i = 0; i < ce->argument_count; i++)
        rewrite_generic_references(ce->arguments[i], ctx);
      if (ce->object)
        rewrite_generic_references(ce->object, ctx);
    }
    break;
  }
  case AST_LAMBDA_EXPRESSION:
  case AST_FUNCTION_DECLARATION:
    rewrite_function_references(node, ctx);
    break;
  case AST_STRUCT_DECLARATION: {
    StructDeclaration *sd = (StructDeclaration *)node->data;
    if (sd && sd->type_param_count == 0) {
      for (size_t i = 0; i < sd->field_count; i++) {
        if (sd->field_types[i]) {
          rewrite_generic_type_name_in_place(&sd->field_types[i], NULL, NULL,
                                             0, ctx);
        }
      }
      for (size_t i = 0; i < sd->method_count; i++) {
        ASTNode *method = sd->methods[i];
        FunctionDeclaration *md =
            method ? (FunctionDeclaration *)method->data : NULL;
        if (!md) {
          continue;
        }
        for (size_t p = 0; p < md->parameter_count; p++) {
          if (md->parameter_types[p]) {
            rewrite_generic_type_name_in_place(&md->parameter_types[p], NULL,
                                               NULL, 0, ctx);
          }
        }
        if (md->return_type) {
          rewrite_generic_type_name_in_place(&md->return_type, NULL, NULL, 0, ctx);
        }
        if (md->body) {
          rewrite_generic_references(md->body, ctx);
        }
      }
    }
    break;
  }
  case AST_PROGRAM: {
    Program *prog = (Program *)node->data;
    if (prog) {
      for (size_t i = 0; i < prog->declaration_count; i++)
        rewrite_generic_references(prog->declarations[i], ctx);
    }
    break;
  }
  case AST_RETURN_STATEMENT: {
    ReturnStatement *rs = (ReturnStatement *)node->data;
    if (rs && rs->value)
      rewrite_generic_references(rs->value, ctx);
    break;
  }
  case AST_ASSIGNMENT: {
    Assignment *as = (Assignment *)node->data;
    if (as) {
      if (as->value)
        rewrite_generic_references(as->value, ctx);
      if (as->target)
        rewrite_generic_references(as->target, ctx);
    }
    break;
  }
  case AST_IF_STATEMENT: {
    IfStatement *is_stmt = (IfStatement *)node->data;
    if (is_stmt) {
      rewrite_generic_references(is_stmt->condition, ctx);
      rewrite_generic_references(is_stmt->then_branch, ctx);
      for (size_t i = 0; i < is_stmt->else_if_count; i++) {
        rewrite_generic_references(is_stmt->else_ifs[i].condition, ctx);
        rewrite_generic_references(is_stmt->else_ifs[i].body, ctx);
      }
      if (is_stmt->else_branch)
        rewrite_generic_references(is_stmt->else_branch, ctx);
    }
    break;
  }
  case AST_WHILE_STATEMENT: {
    WhileStatement *ws = (WhileStatement *)node->data;
    if (ws) {
      rewrite_generic_references(ws->condition, ctx);
      rewrite_generic_references(ws->body, ctx);
    }
    break;
  }
  case AST_FOR_STATEMENT: {
    ForStatement *fs = (ForStatement *)node->data;
    if (fs) {
      if (fs->initializer)
        rewrite_generic_references(fs->initializer, ctx);
      if (fs->condition)
        rewrite_generic_references(fs->condition, ctx);
      if (fs->increment)
        rewrite_generic_references(fs->increment, ctx);
      if (fs->body)
        rewrite_generic_references(fs->body, ctx);
    }
    break;
  }
  case AST_SWITCH_STATEMENT: {
    SwitchStatement *ss = (SwitchStatement *)node->data;
    if (ss) {
      rewrite_generic_references(ss->expression, ctx);
      for (size_t i = 0; i < ss->case_count; i++)
        rewrite_generic_references(ss->cases[i], ctx);
    }
    break;
  }
  case AST_MATCH_STATEMENT: {
    MatchStatement *ms = (MatchStatement *)node->data;
    if (ms) {
      rewrite_generic_references(ms->expression, ctx);
      for (size_t i = 0; i < ms->arm_count; i++)
        rewrite_generic_references(ms->arms[i].body, ctx);
    }
    break;
  }
  case AST_CASE_CLAUSE: {
    CaseClause *cc = (CaseClause *)node->data;
    if (cc) {
      if (cc->value)
        rewrite_generic_references(cc->value, ctx);
      if (cc->body)
        rewrite_generic_references(cc->body, ctx);
    }
    break;
  }
  case AST_CAST_EXPRESSION: {
    CastExpression *ce = (CastExpression *)node->data;
    if (ce && ce->operand)
      rewrite_generic_references(ce->operand, ctx);
    break;
  }
  case AST_BINARY_EXPRESSION: {
    BinaryExpression *be = (BinaryExpression *)node->data;
    if (be) {
      rewrite_generic_references(be->left, ctx);
      rewrite_generic_references(be->right, ctx);
    }
    break;
  }
  case AST_UNARY_EXPRESSION: {
    UnaryExpression *ue = (UnaryExpression *)node->data;
    if (ue && ue->operand)
      rewrite_generic_references(ue->operand, ctx);
    break;
  }
  case AST_MEMBER_ACCESS: {
    MemberAccess *ma = (MemberAccess *)node->data;
    if (ma && ma->object)
      rewrite_generic_references(ma->object, ctx);
    break;
  }
  case AST_INDEX_EXPRESSION: {
    ArrayIndexExpression *ie = (ArrayIndexExpression *)node->data;
    if (ie) {
      if (ie->array)
        rewrite_generic_references(ie->array, ctx);
      if (ie->index)
        rewrite_generic_references(ie->index, ctx);
    }
    break;
  }
  case AST_DEFER_STATEMENT:
  case AST_ERRDEFER_STATEMENT: {
    DeferStatement *ds = (DeferStatement *)node->data;
    if (ds && ds->statement)
      rewrite_generic_references(ds->statement, ctx);
    break;
  }
  default:
    for (size_t i = 0; mono_walks_children(node->type) && i < node->child_count;
         i++) {
      rewrite_generic_references(node->children[i], ctx);
    }
    break;
  }
}

static GenericDef *find_generic_def(MonoContext *ctx, const char *name) {
  for (size_t i = 0; i < ctx->def_count; i++) {
    if (strcmp(ctx->defs[i].name, name) == 0)
      return &ctx->defs[i];
  }
  return NULL;
}

typedef struct {
  const char *param;
  int as_type;
  int as_constant;
} MonoParamUse;

static int mono_note_param_use(char **slot, ASTNode *owner, void *context) {
  MonoParamUse *use = (MonoParamUse *)context;
  const char *text = *slot;
  size_t length = strlen(use->param);
  int depth = 0;
  int angles = 0;
  (void)owner;
  for (size_t i = 0; text[i]; i++) {
    depth += text[i] == '[';
    depth -= text[i] == ']';
    angles += text[i] == '<';
    angles -= text[i] == '>' && !(i > 0 && text[i - 1] == '-');
    if ((i == 0 || !mono_is_word_char(text[i - 1])) &&
        strncmp(text + i, use->param, length) == 0 &&
        !mono_is_word_char(text[i + length])) {
      if (depth > 0) {
        use->as_constant = 1;
      } else if (angles == 0) {
        use->as_type = 1;
      }
    }
  }
  return 1;
}

static int mono_check_argument_kinds(MonoContext *ctx, GenericDef *def,
                                     Instantiation *inst) {
  for (size_t i = 0; i < def->type_param_count; i++) {
    MonoParamUse use = {def->type_params[i], 0, 0};
    int constant = generic_argument_is_constant(inst->type_args[i]);
    char message[512];
    ASTNode *shape = def->node;
    if (shape->type == AST_FUNCTION_DECLARATION) {
      FunctionDeclaration *fd = (FunctionDeclaration *)shape->data;
      for (size_t p = 0; p < fd->parameter_count; p++) {
        mono_note_param_use(&fd->parameter_types[p], shape, &use);
      }
      if (fd->return_type) {
        mono_note_param_use(&fd->return_type, shape, &use);
      }
    } else {
      StructDeclaration *sd = (StructDeclaration *)shape->data;
      for (size_t f = 0; f < sd->field_count; f++) {
        mono_note_param_use(&sd->field_types[f], shape, &use);
      }
    }
    if (use.as_constant && !use.as_type && !constant) {
      snprintf(message, sizeof(message),
               "'%s' of '%s' sizes an array, so it takes a number; '%s' is "
               "a type",
               def->type_params[i], def->name, inst->type_args[i]);
    } else if (use.as_type && !use.as_constant && constant) {
      snprintf(message, sizeof(message),
               "'%s' of '%s' is a type parameter, and '%s' is a number",
               def->type_params[i], def->name, inst->type_args[i]);
    } else {
      continue;
    }
    mono_report_error(ctx, inst->location, message);
    return 0;
  }
  return 1;
}

static int validate_instantiation(GenericDef *def, Instantiation *inst,
                                  MonoContext *ctx) {
  if (!def || !inst || !ctx) {
    return 0;
  }

  if (def->type_param_count != inst->type_arg_count) {
    char message[512];
    snprintf(message, sizeof(message),
             "Generic '%s' expects %zu type arguments but got %zu", def->name,
             def->type_param_count, inst->type_arg_count);
    mono_report_error(ctx, inst->location, message);
    return 0;
  }

  if (!mono_check_argument_kinds(ctx, def, inst)) {
    return 0;
  }

  for (size_t i = 0; i < def->type_param_count; i++) {
    const char *bounds =
        def->type_param_traits ? def->type_param_traits[i] : NULL;
    if (!mono_type_satisfies_bounds(ctx, def, inst, bounds, i)) {
      return 0;
    }
  }

  return 1;
}

static ASTNode *create_monomorphized_struct(GenericDef *def,
                                            Instantiation *inst,
                                            MonoContext *ctx) {
  ASTNode *clone = ast_clone_node(def->node);
  if (!clone)
    return NULL;

  StructDeclaration *sd = (StructDeclaration *)clone->data;

  char **type_args = inst->type_args;
  size_t type_arg_count = inst->type_arg_count;

  mettle_free_string(sd->name);
  sd->name = strdup(inst->mangled_name);

  for (size_t i = 0; i < sd->type_param_count; i++)
    mettle_free_string(sd->type_params[i]);
  free(sd->type_params);
  for (size_t i = 0; i < sd->type_param_count; i++)
    mettle_free_string(sd->type_param_traits[i]);
  free(sd->type_param_traits);
  sd->type_params = NULL;
  sd->type_param_traits = NULL;
  sd->type_param_count = 0;

  for (size_t i = 0; i < sd->field_count; i++) {
    char *new_type = substitute_type_string(
        sd->field_types[i], def->type_params, type_args,
        type_arg_count, ctx);
    if (new_type) {
      mettle_free_string(sd->field_types[i]);
      sd->field_types[i] = new_type;
    }
  }

  for (size_t i = 0; i < sd->method_count; i++) {
    ASTNode *method = sd->methods[i];
    FunctionDeclaration *md =
        method ? (FunctionDeclaration *)method->data : NULL;
    if (!md) {
      continue;
    }

    for (size_t p = 0; p < md->parameter_count; p++) {
      char *new_type = substitute_type_string(
          md->parameter_types[p], def->type_params, type_args,
          type_arg_count, ctx);
      if (new_type) {
        mettle_free_string(md->parameter_types[p]);
        md->parameter_types[p] = new_type;
      }
    }

    if (md->return_type) {
      char *new_type = substitute_type_string(
          md->return_type, def->type_params, type_args,
          type_arg_count, ctx);
      if (new_type) {
        mettle_free_string(md->return_type);
        md->return_type = new_type;
      }
    }

    if (md->body) {
      substitute_types_in_ast(md->body, def->type_params, type_args,
                              type_arg_count, ctx);
    }
  }

  return clone;
}

static ASTNode *create_monomorphized_function(GenericDef *def,
                                              Instantiation *inst,
                                              MonoContext *ctx) {
  ASTNode *clone = ast_clone_node(def->node);
  if (!clone)
    return NULL;

  FunctionDeclaration *fd = (FunctionDeclaration *)clone->data;

  char **type_args = inst->type_args;
  size_t type_arg_count = inst->type_arg_count;

  mettle_free_string(fd->name);
  fd->name = strdup(inst->mangled_name);
  fd->is_generic_instance = 1;
  fd->instance_number = (long)(inst - ctx->instances) + 1;
  fd->instance_site = inst->user_site;
  {
    char *written = written_generic_name(
        fd->overload_name ? fd->overload_name : inst->generic_name,
        inst->type_args, inst->type_arg_count);
    fd->instance_written = written ? string_intern(written) : NULL;
    if (written) {
      type_written_name_register(inst->mangled_name, written);
    }
    free(written);
  }

  for (size_t i = 0; i < fd->type_param_count; i++)
    mettle_free_string(fd->type_params[i]);
  free(fd->type_params);
  for (size_t i = 0; i < fd->type_param_count; i++)
    mettle_free_string(fd->type_param_traits[i]);
  free(fd->type_param_traits);
  fd->type_params = NULL;
  fd->type_param_traits = NULL;
  fd->type_param_count = 0;

  for (size_t i = 0; i < fd->parameter_count; i++) {
    char *new_type = substitute_type_string(
        fd->parameter_types[i], def->type_params, type_args,
        type_arg_count, ctx);
    if (new_type) {
      mettle_free_string(fd->parameter_types[i]);
      fd->parameter_types[i] = new_type;
    }
  }

  if (fd->return_type) {
    char *new_type = substitute_type_string(
        fd->return_type, def->type_params, type_args,
        type_arg_count, ctx);
    if (new_type) {
      mettle_free_string(fd->return_type);
      fd->return_type = new_type;
    }
  }

  if (fd->body) {
    substitute_types_in_ast(fd->body, def->type_params, type_args,
                            type_arg_count, ctx);
  }

  return clone;
}

typedef struct {
  char *name;
  char *type_name;
  const char *callable_type;
} MonoVarBinding;

typedef struct {
  MonoVarBinding *items;
  size_t count;
  size_t capacity;
} MonoVarEnv;

struct MonoTypeBinding {
  const char *name;
  char *bound;
};

static char *mono_static_type_of(MonoContext *ctx, ASTNode *expr,
                                 MonoVarEnv *env);
static char *mono_written_form(MonoContext *ctx, char *text);
static const char *mono_receiver_type_name(MonoContext *ctx, ASTNode *node,
                                           MonoVarEnv *env, int depth);
static ASTNode *mono_find_declaration(MonoContext *ctx, ASTNodeType type,
                                      const char *name, size_t *cursor);
static int mono_type_param_index(char **params, size_t count, const char *text);
static char *mono_text_trim_dup(const char *text);
static int mono_literal_fits_type(const ASTNode *argument, const char *type);
static int mono_is_numeric_constant(const ASTNode *node, int *has_float);
static char *mono_argument_type_of(MonoContext *ctx, ASTNode *expr,
                                   MonoVarEnv *env);
static char *mono_substitute_written(const char *text, char **params,
                                     char **args, size_t count);

static void mono_release_bindings(MonoTypeBinding *bindings, size_t count) {
  for (size_t i = 0; bindings && i < count; i++) {
    free(bindings[i].bound);
  }
  free(bindings);
}

static char *mono_type_key(const char *text) {
  char *key = text ? mono_canonical_argument(text) : NULL;
  size_t used = 0;
  for (size_t i = 0; key && key[i]; i++) {
    if (key[i] != ' ') {
      key[used++] = key[i];
    }
  }
  if (key) {
    key[used] = '\0';
  }
  return key;
}

static int mono_same_type(const char *a, const char *b) {
  char *left = mono_type_key(a);
  char *right = mono_type_key(b);
  int same = left && right && strcmp(left, right) == 0;
  free(left);
  free(right);
  return same;
}

static int mono_unify(const char *pattern, const char *actual, char **params,
                      size_t count, MonoTypeBinding *bindings);

static int mono_unify_instance(const char *pattern, const char *actual,
                               char **params, size_t count,
                               MonoTypeBinding *bindings) {
  char *p_base = NULL;
  char *a_base = NULL;
  char **p_args = NULL;
  char **a_args = NULL;
  size_t p_count = 0;
  size_t a_count = 0;
  int ok = parse_generic_type_name(pattern, &p_base, &p_args, &p_count) &&
           parse_generic_type_name(actual, &a_base, &a_args, &a_count) &&
           strcmp(p_base, a_base) == 0 && p_count == a_count;
  for (size_t i = 0; ok && i < p_count; i++) {
    ok = mono_unify(p_args[i], a_args[i], params, count, bindings);
  }
  free(p_base);
  free(a_base);
  if (p_args) {
    free_string_array(p_args, p_count);
  }
  if (a_args) {
    free_string_array(a_args, a_count);
  }
  return ok;
}

static char *mono_last_bracket(char *text) {
  size_t length = strlen(text);
  int depth = 0;
  for (size_t i = length; i > 0; i--) {
    depth += text[i - 1] == ']';
    depth -= text[i - 1] == '[';
    if (depth == 0) {
      return text + i - 1;
    }
  }
  return NULL;
}

static int mono_unify_extent(const char *pattern, const char *actual,
                             char **params, size_t count,
                             MonoTypeBinding *bindings) {
  int index;
  if (pattern[0] == '\0' || strcmp(pattern, actual) == 0) {
    return 1;
  }
  index = mono_type_param_index(params, count, pattern);
  if (index < 0 || actual[0] == '\0') {
    return 0;
  }
  char *folded = generic_forms_fold_constant(actual);
  if (!bindings[index].bound) {
    bindings[index].bound = folded;
    return 1;
  }
  int same = folded && strcmp(bindings[index].bound, folded) == 0;
  free(folded);
  return same;
}

static int mono_unify(const char *pattern, const char *actual, char **params,
                      size_t count, MonoTypeBinding *bindings) {
  char *p = mono_text_trim_dup(pattern);
  char *a = mono_text_trim_dup(actual);
  size_t p_length = p ? strlen(p) : 0;
  size_t a_length = a ? strlen(a) : 0;
  int index = p ? mono_type_param_index(params, count, p) : -1;
  int ok = 0;
  if (p_length == 0 || a_length == 0) {
    ok = 0;
  } else if (index >= 0 && bindings[index].bound) {
    ok = mono_same_type(bindings[index].bound, a);
  } else if (index >= 0) {
    bindings[index].bound = mettle_strdup(a);
    ok = 1;
  } else if (mono_same_type(p, a)) {
    ok = 1;
  } else if (p[p_length - 1] == '*' && a[a_length - 1] == '*') {
    p[p_length - 1] = '\0';
    a[a_length - 1] = '\0';
    ok = mono_unify(p, a, params, count, bindings);
  } else if (p[p_length - 1] == ']' && a[a_length - 1] == ']') {
    char *p_open = mono_last_bracket(p);
    char *a_open = mono_last_bracket(a);
    if (p_open && a_open) {
      p[p_length - 1] = '\0';
      a[a_length - 1] = '\0';
      *p_open = '\0';
      *a_open = '\0';
      ok = mono_unify(p, a, params, count, bindings) &&
           mono_unify_extent(p_open + 1, a_open + 1, params, count, bindings);
    }
  } else {
    ok = mono_unify_instance(p, a, params, count, bindings);
  }
  free(p);
  free(a);
  return ok;
}

static const char *mono_receiver_text(MonoContext *ctx, ASTNode *node,
                                      MonoVarEnv *env) {
  const char *known = mono_receiver_type_name(ctx, node, env, 0);
  char *text = known ? mettle_strdup(known)
                     : mono_static_type_of(ctx, node, env);
  const char *kept;
  text = mono_written_form(ctx, text);
  kept = text ? string_intern(text) : NULL;
  free(text);
  return kept;
}

static int mono_named_base(const char *type, char *base, size_t size) {
  size_t length = 0;
  const char *rest;
  if (!type || !(isalpha((unsigned char)type[0]) || type[0] == '_')) {
    return 0;
  }
  while (mono_is_word_char(type[length])) {
    length++;
  }
  rest = type + length;
  if (length + 1 > size) {
    return 0;
  }
  if (*rest == '<') {
    rest += mono_generic_extent(rest);
  }
  while (*rest == '*') {
    rest++;
  }
  if (*rest != '\0') {
    return 0;
  }
  memcpy(base, type, length);
  base[length] = '\0';
  return 1;
}

static int mono_function_is_generic(MonoContext *ctx, const char *name) {
  const OverloadSet *set = overloads_find(name);
  const GenericDef *def = find_generic_def(ctx, name);
  if (def && !def->is_struct) {
    return 1;
  }
  for (size_t i = 0; set && i < set->count; i++) {
    if (set->members[i].type_param_count > 0) {
      return 1;
    }
  }
  return 0;
}

static int mono_function_is_known(MonoContext *ctx, const char *name) {
  size_t cursor = 0;
  return mono_function_is_generic(ctx, name) || overloads_find(name) ||
         mono_find_declaration(ctx, AST_FUNCTION_DECLARATION, name, &cursor);
}

static const char *mono_method_function(MonoContext *ctx, const char *base,
                                        const char *method, const char *suffix,
                                        const char *file) {
  char expected[1024];
  const char *actual;
  int exists;
  if (snprintf(expected, sizeof(expected), "%s_%s%s", base, method, suffix) >=
      (int)sizeof(expected)) {
    return NULL;
  }
  exists = mono_function_is_known(ctx, expected);
  actual = import_resolver_method_name(expected, file, exists, NULL);
  if (actual && mono_function_is_known(ctx, actual)) {
    return actual;
  }
  return exists ? string_intern(expected) : NULL;
}

typedef struct {
  const char *name;
  const FunctionDeclaration *fd;
  int rank;
  size_t concrete;
} MonoCandidate;

static int mono_rank_plain(const FunctionDeclaration *fd, char **actual,
                           ASTNode *const *arguments, size_t count) {
  int rank = 0;
  for (size_t i = 0; i < count; i++) {
    const char *wanted = fd->parameter_types[i];
    int has_float = 0;
    if (!actual[i]) {
      rank = rank < 2 ? 2 : rank;
    } else if (mono_is_numeric_constant(arguments[i], &has_float)) {
      if (!mono_same_type(wanted, actual[i])) {
        if (!mono_literal_fits_type(arguments[i], wanted)) {
          return 99;
        }
        rank = rank < 2 ? 2 : rank;
      }
    } else if (!mono_same_type(wanted, actual[i])) {
      rank = 3;
    }
  }
  return rank;
}

static int mono_rank_generic(const FunctionDeclaration *fd, char **actual,
                             ASTNode *const *arguments, size_t count,
                             char **given, size_t given_count,
                             size_t *concrete) {
  MonoTypeBinding *bindings =
      calloc(fd->type_param_count + 1, sizeof(MonoTypeBinding));
  int rank = 1;
  *concrete = 0;
  if (given_count > fd->type_param_count) {
    rank = 99;
  }
  for (size_t i = 0; bindings && rank < 99 && i < given_count; i++) {
    bindings[i].bound = mettle_strdup(given[i]);
  }
  for (size_t i = 0; bindings && i < count && rank < 99; i++) {
    const char *wanted = fd->parameter_types[i];
    int has_float = 0;
    int bare = mono_type_param_index(fd->type_params, fd->type_param_count,
                                     wanted) >= 0;
    if (actual[i] && !bare &&
        mono_is_numeric_constant(arguments[i], &has_float) &&
        !strpbrk(wanted, "<*[")) {
      rank = !mono_literal_fits_type(arguments[i], wanted) ? 99
             : rank < 2                                     ? 2
                                                            : rank;
    } else if (actual[i] &&
               !mono_unify(wanted, actual[i], fd->type_params,
                           fd->type_param_count, bindings)) {
      rank = 99;
    }
    *concrete += strlen(wanted);
  }
  for (size_t i = 0; bindings && rank < 99 && i < fd->type_param_count; i++) {
    rank = bindings[i].bound ? rank : 4;
  }
  mono_release_bindings(bindings, fd->type_param_count);
  return rank;
}

static const FunctionDeclaration *mono_overload_declaration(MonoContext *ctx,
                                                            const char *name) {
  const GenericDef *def = find_generic_def(ctx, name);
  size_t cursor = 0;
  const ASTNode *decl =
      def && !def->is_struct
          ? def->node
          : mono_find_declaration(ctx, AST_FUNCTION_DECLARATION, name, &cursor);
  return decl ? (const FunctionDeclaration *)decl->data : NULL;
}

static MonoCandidate mono_choose_overload(MonoContext *ctx,
                                          const OverloadSet *set,
                                          ASTNode *const *arguments,
                                          char **actual, size_t count,
                                          char **given, size_t given_count) {
  int only_generic = given_count > 0;
  MonoCandidate best = {NULL, NULL, 99, 0};
  int tied = 0;
  for (size_t m = 0; m < set->count; m++) {
    MonoCandidate candidate = {set->members[m].name, NULL, 99, 0};
    candidate.fd = mono_overload_declaration(ctx, candidate.name);
    if (!candidate.fd || candidate.fd->parameter_count != count ||
        (only_generic && candidate.fd->type_param_count == 0)) {
      continue;
    }
    candidate.rank =
        candidate.fd->type_param_count > 0
            ? mono_rank_generic(candidate.fd, actual, arguments, count, given,
                                given_count, &candidate.concrete)
            : mono_rank_plain(candidate.fd, actual, arguments, count);
    if (candidate.rank == 99) {
      continue;
    }
    if (candidate.rank == best.rank && best.fd &&
        (best.fd->type_param_count == 0) !=
            (candidate.fd->type_param_count == 0)) {
      best = candidate.fd->type_param_count == 0 ? candidate : best;
      tied = 0;
      continue;
    }
    if (candidate.rank < best.rank ||
        (candidate.rank == best.rank && candidate.concrete > best.concrete)) {
      best = candidate;
      tied = 0;
    } else if (candidate.rank == best.rank &&
               candidate.concrete == best.concrete) {
      tied = 1;
    }
  }
  if (tied) {
    best.name = NULL;
  }
  return best;
}

static char **mono_argument_types(MonoContext *ctx, ASTNode *const *arguments,
                                  size_t count, MonoVarEnv *env) {
  char **actual = calloc(count + 1, sizeof(char *));
  for (size_t i = 0; actual && i < count; i++) {
    actual[i] =
        mono_written_form(ctx, mono_argument_type_of(ctx, arguments[i], env));
  }
  return actual;
}

static MonoCandidate mono_overload_for(MonoContext *ctx, const char *name,
                                       ASTNode *const *arguments, size_t count,
                                       char **given, size_t given_count,
                                       MonoVarEnv *env) {
  MonoCandidate none = {NULL, NULL, 99, 0};
  const OverloadSet *set = overloads_find(name);
  char **actual = set ? mono_argument_types(ctx, arguments, count, env) : NULL;
  if (actual) {
    none = mono_choose_overload(ctx, set, arguments, actual, count, given,
                                given_count);
    free_string_array(actual, count);
  }
  return none;
}

static char *mono_call_return_text(MonoContext *ctx, const char *name,
                                   ASTNode *const *arguments, size_t count,
                                   MonoVarEnv *env) {
  const FunctionDeclaration *fd = NULL;
  char **actual = NULL;
  MonoTypeBinding *bindings = NULL;
  char **bound = NULL;
  char *returned = NULL;
  int complete = 1;
  if (overloads_find(name)) {
    MonoCandidate chosen =
        mono_overload_for(ctx, name, arguments, count, NULL, 0, env);
    fd = chosen.name && chosen.rank < 3 ? chosen.fd : NULL;
  } else {
    fd = mono_overload_declaration(ctx, name);
  }
  if (!fd || !fd->return_type || strcmp(fd->return_type, "void") == 0 ||
      fd->meta_role != META_ROLE_NONE) {
    return NULL;
  }
  if (fd->type_param_count == 0) {
    return mettle_strdup(fd->return_type);
  }
  actual = mono_argument_types(ctx, arguments, count, env);
  bindings = calloc(fd->type_param_count + 1, sizeof(MonoTypeBinding));
  bound = calloc(fd->type_param_count + 1, sizeof(char *));
  if (actual && bindings && bound && fd->parameter_count == count) {
    for (size_t i = 0; i < count; i++) {
      if (actual[i]) {
        mono_unify(fd->parameter_types[i], actual[i], fd->type_params,
                   fd->type_param_count, bindings);
      }
    }
    for (size_t i = 0; i < fd->type_param_count; i++) {
      bound[i] = bindings[i].bound;
      complete = complete && bound[i];
    }
    returned = complete ? mono_substitute_written(fd->return_type,
                                                  fd->type_params, bound,
                                                  fd->type_param_count)
                        : NULL;
  }
  free(bound);
  mono_release_bindings(bindings, fd->type_param_count);
  if (actual) {
    free_string_array(actual, count);
  }
  return returned;
}

static const char *mono_operator_function(MonoContext *ctx, const ASTNode *site,
                                          const char *method,
                                          const char *suffix,
                                          const char *left,
                                          const char *right) {
  const char *operands[2] = {left, right};
  for (size_t i = 0; i < 2; i++) {
    char base[512];
    size_t length = operands[i] ? strlen(operands[i]) : 0;
    const char *name;
    if (length == 0 || operands[i][length - 1] == '*' ||
        !mono_named_base(operands[i], base, sizeof(base))) {
      continue;
    }
    name = mono_method_function(ctx, base, method, suffix,
                                site->location.filename);
    if (name) {
      return name;
    }
  }
  return NULL;
}

static const char *mono_operator_of(MonoContext *ctx, ASTNode *node,
                                    MonoVarEnv *env, int *through_pointer) {
  const char *method = NULL;
  const char *left = NULL;
  const char *right = NULL;
  const char *found = NULL;
  *through_pointer = 0;
  if (!node->data || !ctx->has_operators) {
    return NULL;
  }
  if (node->type == AST_BINARY_EXPRESSION) {
    const BinaryExpression *binary = (const BinaryExpression *)node->data;
    method = operator_method_name(binary->operator, 0);
    if (method) {
      left = mono_receiver_text(ctx, binary->left, env);
      right = mono_receiver_text(ctx, binary->right, env);
    }
  } else if (node->type == AST_UNARY_EXPRESSION) {
    const UnaryExpression *unary = (const UnaryExpression *)node->data;
    method = operator_method_name(unary->operator, 1);
    left = method ? mono_receiver_text(ctx, unary->operand, env) : NULL;
  } else if (node->type == AST_INDEX_EXPRESSION) {
    const ArrayIndexExpression *index = (const ArrayIndexExpression *)node->data;
    method = "index";
    left = mono_receiver_text(ctx, index->array, env);
    if (left && type_checker_is_lvalue_expression(index->array)) {
      found = mono_operator_function(ctx, node, method,
                                     MONO_PTR_RECEIVER_SUFFIX, left, NULL);
      *through_pointer = found != NULL;
    }
  }
  if (!method || found) {
    return found;
  }
  return mono_operator_function(ctx, node, method, "", left, right);
}

static char *mono_operator_type(MonoContext *ctx, ASTNode *node,
                                MonoVarEnv *env) {
  int through_pointer = 0;
  const char *function = mono_operator_of(ctx, node, env, &through_pointer);
  ASTNode *arguments[2] = {NULL, NULL};
  size_t count = 2;
  char *returned;
  size_t length;
  if (!function) {
    return NULL;
  }
  if (node->type == AST_BINARY_EXPRESSION) {
    const BinaryExpression *binary = (const BinaryExpression *)node->data;
    const char *method = operator_method_name(binary->operator, 0);
    if (strcmp(method, "eq") == 0 || strcmp(method, "cmp") == 0) {
      return mettle_strdup("bool");
    }
    arguments[0] = binary->left;
    arguments[1] = binary->right;
  } else if (node->type == AST_UNARY_EXPRESSION) {
    arguments[0] = ((const UnaryExpression *)node->data)->operand;
    count = 1;
  } else {
    arguments[0] = ((const ArrayIndexExpression *)node->data)->array;
    arguments[1] = ((const ArrayIndexExpression *)node->data)->index;
  }
  if (!through_pointer) {
    return mono_call_return_text(ctx, function, arguments, count, env);
  }
  arguments[0] = ast_create_unary_expression("&", ast_clone_node(arguments[0]),
                                             node->location);
  returned = mono_call_return_text(ctx, function, arguments, count, env);
  ast_destroy_node(arguments[0]);
  length = returned ? strlen(returned) : 0;
  if (length > 1 && returned[length - 1] == '*') {
    returned[length - 1] = '\0';
  }
  return returned;
}

static int mono_rewrite_generic_operator(MonoContext *ctx, ASTNode *node,
                                         MonoVarEnv *env) {
  int through_pointer = 0;
  const char *function = mono_operator_of(ctx, node, env, &through_pointer);
  if (!function || !mono_function_is_generic(ctx, function)) {
    return 1;
  }
  ctx->generic_method_rewrites++;
  return operator_become_call(node, function, through_pointer);
}

static int mono_env_add(MonoVarEnv *env, char *name, char *type_name) {
  if (!env || !name) {
    return 1;
  }

  if (env->count >= env->capacity) {
    size_t new_capacity = env->capacity ? env->capacity * 2 : 8;
    MonoVarBinding *grown =
        realloc(env->items, new_capacity * sizeof(MonoVarBinding));
    if (!grown) {
      return 0;
    }
    env->items = grown;
    env->capacity = new_capacity;
  }

  env->items[env->count].name = name;
  env->items[env->count].type_name = type_name;
  env->items[env->count].callable_type = NULL;
  env->count++;
  return 1;
}

static const MonoVarBinding *mono_env_find(const MonoVarEnv *env,
                                           const char *name) {
  if (!env || !name) {
    return NULL;
  }

  for (size_t i = env->count; i > 0; i--) {
    if (env->items[i - 1].name && strcmp(env->items[i - 1].name, name) == 0) {
      return &env->items[i - 1];
    }
  }

  return NULL;
}

static const char *mono_env_lookup(MonoVarEnv *env, const char *name) {
  const MonoVarBinding *binding = mono_env_find(env, name);
  return binding ? binding->type_name : NULL;
}

static int mono_node_opens_scope(const ASTNode *node) {
  return node->type == AST_PROGRAM || node->type == AST_FOR_STATEMENT ||
         node->type == AST_COMPTIME_FOR || node->type == AST_LAMBDA_EXPRESSION;
}

static char *mono_bound_text(const TraitImpl *impl, const char *text,
                             MonoTypeBinding *bindings) {
  char **args = calloc(impl->type_param_count + 1, sizeof(char *));
  char *bound = NULL;
  for (size_t i = 0; args && i < impl->type_param_count; i++) {
    args[i] = bindings[i].bound;
  }
  if (args) {
    bound = mono_substitute_written(text, impl->type_params, args,
                                    impl->type_param_count);
  }
  free(args);
  return bound;
}

static int mono_impl_bounds_hold(MonoContext *ctx, const TraitImpl *impl,
                                 MonoTypeBinding *bindings) {
  int ok = 1;
  for (size_t i = 0; ok && i < impl->type_param_count; i++) {
    size_t count = 0;
    char **traits = impl->type_param_traits && impl->type_param_traits[i]
                        ? mono_split_bounds(impl->type_param_traits[i], &count)
                        : NULL;
    for (size_t t = 0; ok && t < count; t++) {
      char *named = mono_bound_text(impl, traits[t], bindings);
      ok = named && mono_type_implements_trait(ctx, named, bindings[i].bound);
      free(named);
    }
    if (traits) {
      free_string_array(traits, count);
    }
  }
  return ok;
}

static MonoTypeBinding *mono_match_impl(MonoContext *ctx, const TraitImpl *impl,
                                        const char *type_name) {
  MonoTypeBinding *bindings =
      calloc(impl->type_param_count + 1, sizeof(MonoTypeBinding));
  char *written = mono_written_form(ctx, mettle_strdup(type_name));
  int ok = bindings && written && impl->for_type_name &&
           mono_unify(impl->for_type_name, written, impl->type_params,
                      impl->type_param_count, bindings);
  for (size_t i = 0; ok && i < impl->type_param_count; i++) {
    ok = bindings[i].bound != NULL;
  }
  ok = ok && mono_impl_bounds_hold(ctx, impl, bindings);
  free(written);
  if (!ok) {
    mono_release_bindings(bindings, impl->type_param_count);
    return NULL;
  }
  return bindings;
}

static TraitImpl *mono_find_impl_for_method(MonoContext *ctx,
                                            const char *type_name,
                                            const char *method_name,
                                            int *ambiguous) {
  TraitImpl *found = NULL;

  if (ambiguous) {
    *ambiguous = 0;
  }
  if (!ctx || !type_name || !method_name) {
    return NULL;
  }

  for (size_t i = 0; i < ctx->impl_count; i++) {
    TraitImpl *impl = &ctx->impls[i];
    MonoTypeBinding *bindings;
    if (!mono_find_function_method(impl->methods, impl->method_count,
                                   method_name) ||
        !(bindings = mono_match_impl(ctx, impl, type_name))) {
      continue;
    }
    mono_release_bindings(bindings, impl->type_param_count);
    if (found) {
      if (ambiguous) {
        *ambiguous = 1;
      }
      return NULL;
    }
    found = impl;
  }

  return found;
}

static const char *adapt_element_type(const char *type, int deref);
static const char *adapt_field_type(Program *prog, const char *struct_type,
                                    const char *field);

static const char *mono_receiver_type_name(MonoContext *ctx, ASTNode *node,
                                           MonoVarEnv *env, int depth);
static char *mono_substitute_written(const char *text, char **params,
                                     char **args, size_t count);
static const char *mono_apply_type_args(const char *text, const char *instance,
                                        char **params, size_t param_count);

static const char *mono_receiver_part_type(MonoContext *ctx, ASTNode *node,
                                           MonoVarEnv *env, int depth) {
  if (node->type == AST_INDEX_EXPRESSION) {
    ArrayIndexExpression *index = (ArrayIndexExpression *)node->data;
    return index ? adapt_element_type(mono_receiver_type_name(
                                          ctx, index->array, env, depth + 1),
                                      0)
                 : NULL;
  }
  if (node->type == AST_MEMBER_ACCESS) {
    MemberAccess *member = (MemberAccess *)node->data;
    return member && member->member
               ? adapt_field_type(ctx->module,
                                  mono_receiver_type_name(ctx, member->object,
                                                          env, depth + 1),
                                  member->member)
               : NULL;
  }
  if (node->type == AST_UNARY_EXPRESSION) {
    UnaryExpression *unary = (UnaryExpression *)node->data;
    const char *inner = unary && unary->operator
                            ? mono_receiver_type_name(ctx, unary->operand, env,
                                                      depth + 1)
                            : NULL;
    if (inner && strcmp(unary->operator, "&") == 0) {
      char pointer[512];
      snprintf(pointer, sizeof(pointer), "%s*", inner);
      return string_intern(pointer);
    }
    return inner && strcmp(unary->operator, "*") == 0
               ? adapt_element_type(inner, 1)
               : NULL;
  }
  return NULL;
}

static const char *mono_plain_call_result_type(MonoContext *ctx,
                                               CallExpression *call) {
  if (call->type_arg_count > 0) {
    GenericDef *generic = find_generic_def(ctx, call->function_name);
    FunctionDeclaration *generic_fd =
        generic && !generic->is_struct && generic->node
            ? (FunctionDeclaration *)generic->node->data
            : NULL;
    if (!generic_fd || !generic_fd->return_type ||
        call->type_arg_count != generic->type_param_count) {
      return NULL;
    }
    char *written = mono_substitute_written(generic_fd->return_type,
                                            generic->type_params,
                                            call->type_args,
                                            generic->type_param_count);
    const char *result = written ? string_intern(written) : NULL;
    free(written);
    return result;
  }
  for (size_t d = 0; ctx->module && d < ctx->module->declaration_count; d++) {
    ASTNode *decl = ctx->module->declarations[d];
    FunctionDeclaration *fd = decl && decl->type == AST_FUNCTION_DECLARATION
                                  ? (FunctionDeclaration *)decl->data
                                  : NULL;
    if (fd && fd->name && fd->type_param_count == 0 && fd->return_type &&
        strcmp(fd->name, call->function_name) == 0) {
      return fd->return_type;
    }
  }
  return NULL;
}

static const char *mono_receiver_type_name(MonoContext *ctx, ASTNode *node,
                                           MonoVarEnv *env, int depth) {
  CallExpression *call = NULL;
  const char *self_type = NULL;
  TraitImpl *impl = NULL;
  ASTNode *method = NULL;
  FunctionDeclaration *decl = NULL;
  int ambiguous = 0;

  if (!node || depth > 64) {
    return NULL;
  }
  if (node->type == AST_IDENTIFIER) {
    Identifier *identifier = (Identifier *)node->data;
    return identifier && identifier->name ? mono_env_lookup(env, identifier->name)
                                          : NULL;
  }
  if (node->type != AST_FUNCTION_CALL) {
    return mono_receiver_part_type(ctx, node, env, depth);
  }
  call = (CallExpression *)node->data;
  if (call && !call->object && call->function_name &&
      strncmp(call->function_name, "__trait_", 8) != 0) {
    return mono_plain_call_result_type(ctx, call);
  }
  if (!call || call->object || !call->written_name || !call->function_name ||
      strncmp(call->function_name, "__trait_", 8) != 0 ||
      call->argument_count == 0) {
    return NULL;
  }
  self_type = mono_receiver_type_name(ctx, call->arguments[0], env, depth + 1);
  impl = mono_find_impl_for_method(ctx, self_type, call->written_name,
                                   &ambiguous);
  method = impl ? mono_find_function_method(impl->methods, impl->method_count,
                                            call->written_name)
                : NULL;
  decl = method ? (FunctionDeclaration *)method->data : NULL;
  if (!decl || !decl->return_type) {
    return NULL;
  }
  if (strcmp(decl->return_type, "Self") == 0) {
    return impl->for_type_name;
  }
  return decl->return_type;
}

static int mono_prepend_receiver(ASTNode *node, CallExpression *call,
                                 ASTNode *receiver, char *function_name) {
  ASTNode *self_arg = ast_clone_node(receiver);
  ASTNode **new_args = malloc((call->argument_count + 1) * sizeof(ASTNode *));
  if (!self_arg || !new_args || !function_name) {
    if (self_arg) {
      ast_destroy_node(self_arg);
    }
    free(new_args);
    mettle_free_string(function_name);
    return 0;
  }
  new_args[0] = self_arg;
  for (size_t i = 0; i < call->argument_count; i++) {
    new_args[i + 1] = call->arguments[i];
  }
  free(call->arguments);
  call->arguments = new_args;
  call->argument_count++;
  if (call->object) {
    size_t kept = 0;
    for (size_t i = 0; i < node->child_count; i++) {
      if (node->children[i] != call->object) {
        node->children[kept++] = node->children[i];
      }
    }
    node->child_count = kept;
    ast_destroy_node(call->object);
  }
  ast_add_child(node, self_arg);
  if (!call->written_name) {
    call->written_name = strdup(call->function_name);
  }
  mettle_free_string(call->function_name);
  call->function_name = function_name;
  call->object = NULL;
  return 1;
}

void mono_pointer_receiver_message(char *out, size_t size, const char *type,
                                   const char *method, const char *function,
                                   const ASTNode *receiver) {
  const char *name = NULL;
  if (receiver && receiver->type == AST_IDENTIFIER && receiver->data) {
    name = ((const Identifier *)receiver->data)->name;
  }
  if (name) {
    snprintf(out, size,
             "Method '%s' on '%s' takes a pointer receiver ('%s'); call it "
             "through a pointer with '->', as '(&%s)->%s(...)'",
             method, type, function, name, method);
  } else {
    snprintf(out, size,
             "Method '%s' on '%s' takes a pointer receiver ('%s'); call it "
             "through a pointer with '->'",
             method, type, function);
  }
}

static int mono_takes_receiver(MonoContext *ctx, ASTNode *node,
                               CallExpression *call, ASTNode *receiver,
                               const char *function) {
  if (!mono_prepend_receiver(node, call, receiver, strdup(function))) {
    mono_report_error(ctx, node->location,
                      "Failed to rewrite a generic method call");
    return 0;
  }
  call->receiver_is_first = 1;
  ctx->generic_method_rewrites++;
  return 1;
}

static ASTNode *mono_dereferenced(ASTNode *receiver) {
  UnaryExpression *unary = receiver->type == AST_UNARY_EXPRESSION
                               ? (UnaryExpression *)receiver->data
                               : NULL;
  return unary && unary->operator && strcmp(unary->operator, "*") == 0
             ? unary->operand
             : NULL;
}

static int mono_call_through_address(MonoContext *ctx, ASTNode *node,
                                     CallExpression *call, const char *type,
                                     const char *function) {
  ASTNode *receiver = NULL;
  char message[1024];
  int rewritten;
  if (type[strlen(type) - 1] == '*') {
    return mono_takes_receiver(ctx, node, call, call->object, function);
  }
  if (!type_checker_is_lvalue_expression(call->object)) {
    mono_pointer_receiver_message(message, sizeof(message), type,
                                  call->function_name, function, call->object);
    mono_report_error(ctx, node->location, message);
    return 0;
  }
  receiver = ast_create_unary_expression("&", ast_clone_node(call->object),
                                         call->object->location);
  rewritten = receiver &&
              mono_takes_receiver(ctx, node, call, receiver, function);
  ast_destroy_node(receiver);
  return rewritten;
}

static int mono_rewrite_generic_method_call(MonoContext *ctx, ASTNode *node,
                                            MonoVarEnv *env) {
  CallExpression *call = (CallExpression *)node->data;
  ASTNode *pointer = NULL;
  const char *type = NULL;
  const char *by_value = NULL;
  const char *by_pointer = NULL;
  const char *file = node->location.filename;
  char base[512];
  int ambiguous = 0;

  if (!call || !call->object || !call->function_name) {
    return 1;
  }
  pointer = mono_dereferenced(call->object);
  type = pointer ? mono_receiver_text(ctx, pointer, env) : NULL;
  if (type && type[strlen(type) - 1] == '*' &&
      mono_named_base(type, base, sizeof(base))) {
    by_pointer = mono_method_function(ctx, base, call->function_name,
                                      MONO_PTR_RECEIVER_SUFFIX, file);
    if (by_pointer && mono_function_is_generic(ctx, by_pointer)) {
      return mono_takes_receiver(ctx, node, call, pointer, by_pointer);
    }
  }
  type = mono_receiver_text(ctx, call->object, env);
  if (!type) {
    const CallExpression *inner =
        call->object->type == AST_FUNCTION_CALL
            ? (const CallExpression *)call->object->data
            : NULL;
    if (inner && inner->function_name && inner->type_arg_count == 0 &&
        mono_function_is_generic(ctx, inner->function_name)) {
      ctx->generic_method_rewrites++;
    }
    ctx->unknown_receivers++;
    return 1;
  }
  if (!mono_named_base(type, base, sizeof(base))) {
    return 1;
  }
  by_value = mono_method_function(ctx, base, call->function_name, "", file);
  if (by_value && !mono_function_is_generic(ctx, by_value)) {
    return 1;
  }
  if (by_value && type[strlen(type) - 1] == '*') {
    ASTNode *loaded = ast_create_unary_expression(
        "*", ast_clone_node(call->object), call->object->location);
    int rewritten =
        loaded && mono_takes_receiver(ctx, node, call, loaded, by_value);
    ast_destroy_node(loaded);
    return rewritten;
  }
  if (by_value) {
    return mono_takes_receiver(ctx, node, call, call->object, by_value);
  }
  by_pointer = mono_method_function(ctx, base, call->function_name,
                                    MONO_PTR_RECEIVER_SUFFIX, file);
  if (!by_pointer || !mono_function_is_generic(ctx, by_pointer) ||
      mono_find_impl_for_method(ctx, type, call->function_name, &ambiguous) ||
      ambiguous) {
    return 1;
  }
  return mono_call_through_address(ctx, node, call, type, by_pointer);
}

static int mono_impl_method_takes_pointer(TraitImpl *impl, const char *name) {
  ASTNode *method =
      mono_find_function_method(impl->methods, impl->method_count, name);
  FunctionDeclaration *decl =
      method ? (FunctionDeclaration *)method->data : NULL;
  const char *self = decl && decl->parameter_count > 0 && decl->parameter_types
                         ? decl->parameter_types[0]
                         : NULL;
  size_t length = self ? strlen(self) : 0;
  if (length < 2 || self[length - 1] != '*') {
    return 0;
  }
  return strcmp(self, "Self*") == 0 ||
         (strlen(impl->for_type_name) == length - 1 &&
          strncmp(self, impl->for_type_name, length - 1) == 0);
}

/* a method that takes Self* gets the pointer itself, so (*d).m() passes d */
static int mono_address_trait_receiver(ASTNode *node, CallExpression *call) {
  ASTNode *object = call->object;
  ASTNode *receiver = NULL;
  int dereferenced = 0;
  UnaryExpression *unary = object->type == AST_UNARY_EXPRESSION
                               ? (UnaryExpression *)object->data
                               : NULL;
  if (unary && unary->operator && strcmp(unary->operator, "*") == 0 &&
      unary->operand) {
    receiver = unary->operand;
    unary->operand = NULL;
    object->child_count = 0;
    dereferenced = 1;
  } else if (object->type == AST_IDENTIFIER ||
             object->type == AST_MEMBER_ACCESS ||
             object->type == AST_INDEX_EXPRESSION) {
    receiver = ast_create_unary_expression("&", object, object->location);
    if (!receiver) {
      return 0;
    }
  } else {
    return 1;
  }
  for (size_t i = 0; i < node->child_count; i++) {
    if (node->children[i] == object) {
      node->children[i] = receiver;
      break;
    }
  }
  if (dereferenced) {
    ast_destroy_node(object);
  }
  call->object = receiver;
  return 1;
}

static int mono_take_impl_arguments(MonoContext *ctx, CallExpression *call,
                                    const TraitImpl *impl, const char *type) {
  MonoTypeBinding *bindings;
  if (impl->type_param_count == 0) {
    return 1;
  }
  bindings = mono_match_impl(ctx, impl, type);
  call->type_args = bindings ? calloc(impl->type_param_count, sizeof(char *))
                             : NULL;
  if (!call->type_args) {
    mono_release_bindings(bindings, impl->type_param_count);
    return 0;
  }
  for (size_t i = 0; i < impl->type_param_count; i++) {
    call->type_args[i] = bindings[i].bound;
    bindings[i].bound = NULL;
  }
  call->type_arg_count = impl->type_param_count;
  mono_release_bindings(bindings, impl->type_param_count);
  return 1;
}

static const FunctionDeclaration *mono_impl_method(const TraitImpl *impl,
                                                   const char *name) {
  const ASTNode *method =
      mono_find_function_method(impl->methods, impl->method_count, name);
  return method ? (const FunctionDeclaration *)method->data : NULL;
}

static TraitImpl *mono_impl_for_arguments(MonoContext *ctx, const char *type,
                                          const CallExpression *call,
                                          MonoVarEnv *env) {
  char **actual = mono_argument_types(ctx, call->arguments,
                                      call->argument_count, env);
  TraitImpl *found = NULL;
  int best = 99;
  for (size_t i = 0; actual && i < ctx->impl_count; i++) {
    TraitImpl *impl = &ctx->impls[i];
    const FunctionDeclaration *fd = mono_impl_method(impl, call->function_name);
    MonoTypeBinding *bindings = fd ? mono_match_impl(ctx, impl, type) : NULL;
    int rank = 0;
    if (!bindings) {
      continue;
    }
    for (size_t a = 0; a < call->argument_count &&
                       a + 1 < fd->parameter_count && rank < 99;
         a++) {
      char *wanted =
          mono_bound_text(impl, fd->parameter_types[a + 1], bindings);
      if (wanted && actual[a] && !mono_same_type(wanted, actual[a])) {
        rank = mono_literal_fits_type(call->arguments[a], wanted) ? rank + 1
                                                                  : 99;
      }
      free(wanted);
    }
    mono_release_bindings(bindings, impl->type_param_count);
    if (rank < best) {
      best = rank;
      found = impl;
    } else if (rank == best) {
      found = NULL;
    }
  }
  if (actual) {
    free_string_array(actual, call->argument_count);
  }
  return best < 99 ? found : NULL;
}

static const char *mono_named_type(MonoContext *ctx, const ASTNode *object,
                                   MonoVarEnv *env) {
  const char *name = object && object->type == AST_IDENTIFIER && object->data
                         ? ((const Identifier *)object->data)->name
                         : NULL;
  size_t cursor = 0;
  if (!name || mono_env_find(env, name) ||
      mono_find_declaration(ctx, AST_VAR_DECLARATION, name, &cursor)) {
    return NULL;
  }
  return name;
}

static int mono_rewrite_static_trait_call(MonoContext *ctx, ASTNode *node,
                                          CallExpression *call,
                                          const char *type) {
  int ambiguous = 0;
  TraitImpl *impl =
      mono_find_impl_for_method(ctx, type, call->function_name, &ambiguous);
  char *mangled;
  size_t kept = 0;
  if (ambiguous) {
    char message[512];
    snprintf(message, sizeof(message),
             "'%s.%s' is declared by more than one trait that '%s' implements",
             type, call->function_name, type);
    mono_report_error(ctx, node->location, message);
    return 0;
  }
  if (!impl) {
    return 1;
  }
  mangled = mono_mangle_impl_method_name(impl->trait_name, impl->for_type_name,
                                         call->function_name);
  if (!mangled || !mono_take_impl_arguments(ctx, call, impl, type)) {
    free(mangled);
    return 0;
  }
  for (size_t i = 0; i < node->child_count; i++) {
    if (node->children[i] != call->object) {
      node->children[kept++] = node->children[i];
    }
  }
  node->child_count = kept;
  ast_destroy_node(call->object);
  call->object = NULL;
  if (!call->written_name) {
    call->written_name = strdup(call->function_name);
  }
  mettle_free_string(call->function_name);
  call->function_name = mangled;
  return 1;
}

static int mono_rewrite_trait_method_call(MonoContext *ctx, ASTNode *node,
                                          MonoVarEnv *env) {
  CallExpression *call = NULL;
  const char *object_type = NULL;
  TraitImpl *impl = NULL;
  char *mangled = NULL;
  ASTNode **new_args = NULL;
  ASTNode *self_arg = NULL;
  int ambiguous = 0;

  if (ctx && ctx->generic_method_pass) {
    return node && node->type == AST_FUNCTION_CALL
               ? mono_rewrite_generic_method_call(ctx, node, env)
               : 1;
  }

  if (!ctx || !node || node->type != AST_FUNCTION_CALL || !env) {
    return 1;
  }

  call = (CallExpression *)node->data;
  if (!call || !call->object || !call->function_name) {
    return 1;
  }

  object_type = mono_receiver_text(ctx, call->object, env);
  if (!object_type) {
    const char *named = mono_named_type(ctx, call->object, env);
    return !named || mono_rewrite_static_trait_call(ctx, node, call, named);
  }

  impl = mono_find_impl_for_method(ctx, object_type, call->function_name,
                                   &ambiguous);
  int through_pointer = 0;
  const char *impl_type = object_type;
  size_t object_type_len = strlen(object_type);
  if (!impl && !ambiguous && object_type_len > 1 &&
      object_type[object_type_len - 1] == '*') {
    char pointee[512];
    if (object_type_len - 1 < sizeof(pointee)) {
      memcpy(pointee, object_type, object_type_len - 1);
      pointee[object_type_len - 1] = '\0';
      impl = mono_find_impl_for_method(ctx, pointee, call->function_name,
                                       &ambiguous);
      if (ambiguous) {
        impl = mono_impl_for_arguments(ctx, pointee, call, env);
        ambiguous = impl == NULL;
      }
      impl_type = string_intern(pointee);
      through_pointer = impl != NULL;
    }
  }
  if (ambiguous) {
    impl = mono_impl_for_arguments(ctx, object_type, call, env);
    ambiguous = impl == NULL;
  }
  if (ambiguous) {
    char message[512];
    snprintf(message, sizeof(message),
             "Trait method call '.%s' is ambiguous for type '%s'",
             call->function_name, object_type);
    mono_report_error(ctx, node->location, message);
    return 0;
  }
  if (!impl) {
    return 1;
  }

  int takes_pointer = mono_impl_method_takes_pointer(impl, call->function_name);
  if (through_pointer && !takes_pointer) {
    ASTNode *object = call->object;
    ASTNode *loaded =
        ast_create_unary_expression("*", object, object->location);
    if (!loaded) {
      mono_report_error(ctx, node->location,
                        "Failed to rewrite trait method call");
      return 0;
    }
    for (size_t i = 0; i < node->child_count; i++) {
      if (node->children[i] == object) {
        node->children[i] = loaded;
        break;
      }
    }
    call->object = loaded;
  }
  if (takes_pointer && !through_pointer &&
      !mono_address_trait_receiver(node, call)) {
    mono_report_error(ctx, node->location,
                      "Failed to rewrite trait method call");
    return 0;
  }
  const FunctionDeclaration *implementation =
      mono_impl_method(impl, call->function_name);
  if (implementation && implementation->parameter_count == 0) {
    char message[512];
    snprintf(message, sizeof(message),
             "'%s' takes no receiver; call it on the type, as '%s.%s()'",
             call->function_name, impl_type, call->function_name);
    mono_report_error(ctx, node->location, message);
    return 0;
  }
  if (!mono_take_impl_arguments(ctx, call, impl, impl_type)) {
    return 0;
  }
  mangled = mono_mangle_impl_method_name(impl->trait_name, impl->for_type_name,
                                         call->function_name);
  self_arg = call->object->type == AST_IDENTIFIER ? ast_clone_node(call->object)
                                                  : call->object;
  new_args = malloc((call->argument_count + 1) * sizeof(ASTNode *));
  if (!mangled || !self_arg || !new_args) {
    free(mangled);
    if (self_arg && self_arg != call->object) {
      ast_destroy_node(self_arg);
    }
    free(new_args);
    mono_report_error(ctx, node->location,
                      "Failed to rewrite trait method call");
    return 0;
  }

  new_args[0] = self_arg;
  for (size_t i = 0; i < call->argument_count; i++) {
    new_args[i + 1] = call->arguments[i];
  }
  free(call->arguments);
  call->arguments = new_args;
  call->argument_count++;
  if (self_arg != call->object) {
    ast_add_child(node, self_arg);
  }

  if (!call->written_name) {
    call->written_name = strdup(call->function_name);
  }
  mettle_free_string(call->function_name);
  call->function_name = mangled;
  call->object = NULL;
  return 1;
}

static const char *mono_match_payload_type(MonoContext *ctx,
                                           const char *enum_type,
                                           const char *variant) {
  const char *open = enum_type ? strchr(enum_type, '<') : NULL;
  size_t length = enum_type ? strlen(enum_type) : 0;
  if (!ctx->module || !variant || length == 0 ||
      (open && enum_type[length - 1] != '>')) {
    return NULL;
  }
  size_t named = open ? (size_t)(open - enum_type) : length;
  for (size_t d = 0; d < ctx->module->declaration_count; d++) {
    ASTNode *decl = ctx->module->declarations[d];
    EnumDeclaration *ed = decl && decl->type == AST_ENUM_DECLARATION
                              ? (EnumDeclaration *)decl->data
                              : NULL;
    if (!ed || !ed->name || (ed->type_param_count == 0) != (open == NULL) ||
        strlen(ed->name) != named ||
        strncmp(ed->name, enum_type, named) != 0) {
      continue;
    }
    for (size_t v = 0; v < ed->variant_count; v++) {
      if (!ed->variants[v].name || strcmp(ed->variants[v].name, variant) != 0 ||
          !ed->variants[v].payload_type) {
        continue;
      }
      return mono_apply_type_args(ed->variants[v].payload_type, enum_type,
                                  ed->type_params, ed->type_param_count);
    }
  }
  return NULL;
}

static int mono_rewrite_trait_method_calls_in_node(MonoContext *ctx,
                                                   ASTNode *node,
                                                   MonoVarEnv *env);

static int mono_rewrite_in_match(MonoContext *ctx, ASTNode *node,
                                 MonoVarEnv *env) {
  MatchStatement *ms = (MatchStatement *)node->data;
  const char *matched = NULL;
  if (!ms || !mono_rewrite_trait_method_calls_in_node(ctx, ms->expression, env)) {
    return ms ? 0 : 1;
  }
  matched = mono_receiver_text(ctx, ms->expression, env);
  for (size_t a = 0; a < ms->arm_count; a++) {
    size_t scope = env->count;
    const char *payload =
        ms->arms[a].binding_name
            ? mono_match_payload_type(ctx, matched, ms->arms[a].variant_name)
            : NULL;
    if (ms->arms[a].binding_name &&
        !mono_env_add(env, ms->arms[a].binding_name, (char *)payload)) {
      return 0;
    }
    if (!mono_rewrite_trait_method_calls_in_node(ctx, ms->arms[a].body, env)) {
      return 0;
    }
    env->count = scope;
  }
  return 1;
}

static int mono_rewrite_trait_method_calls_in_node(MonoContext *ctx,
                                                   ASTNode *node,
                                                   MonoVarEnv *env) {
  if (!node || !env) {
    return 1;
  }

  if (node->type == AST_MATCH_STATEMENT) {
    return mono_rewrite_in_match(ctx, node, env);
  }

  if (ctx->generic_method_pass && ctx->has_operators &&
      (node->type == AST_BINARY_EXPRESSION ||
       node->type == AST_UNARY_EXPRESSION ||
       node->type == AST_INDEX_EXPRESSION)) {
    for (size_t i = 0; i < node->child_count; i++) {
      if (!mono_rewrite_trait_method_calls_in_node(ctx, node->children[i],
                                                   env)) {
        return 0;
      }
    }
    return mono_rewrite_generic_operator(ctx, node, env);
  }

  if (node->type == AST_FUNCTION_CALL) {
    CallExpression *call = (CallExpression *)node->data;
    if (call) {
      for (size_t i = 0; i < call->argument_count; i++) {
        if (!mono_rewrite_trait_method_calls_in_node(ctx, call->arguments[i],
                                                     env)) {
          return 0;
        }
      }
      if (call->object &&
          !mono_rewrite_trait_method_calls_in_node(ctx, call->object, env)) {
        return 0;
      }
    }
    return mono_rewrite_trait_method_call(ctx, node, env);
  }

  if (node->type == AST_VAR_DECLARATION) {
    VarDeclaration *decl = (VarDeclaration *)node->data;
    if (decl && decl->initializer &&
        !mono_rewrite_trait_method_calls_in_node(ctx, decl->initializer, env)) {
      return 0;
    }
    const char *local_type = decl ? decl->type_name : NULL;
    if (decl && !local_type) {
      local_type = decl->capture_type
                       ? decl->capture_type
                       : mono_receiver_text(ctx, decl->initializer, env);
    }
    if (decl && !mono_env_add(env, decl->name, (char *)local_type)) {
      mono_report_error(ctx, node->location,
                        "Failed to track local type for trait method call");
      return 0;
    }
    return 1;
  }

  {
    size_t scope = env->count;
    if (node->type == AST_LAMBDA_EXPRESSION && node->data) {
      FunctionDeclaration *lambda = (FunctionDeclaration *)node->data;
      for (size_t p = 0; p < lambda->parameter_count; p++) {
        if (!mono_env_add(env, lambda->parameter_names[p],
                          lambda->parameter_types[p])) {
          return 0;
        }
      }
    }
    for (size_t i = 0; i < node->child_count; i++) {
      if (!mono_rewrite_trait_method_calls_in_node(ctx, node->children[i],
                                                   env)) {
        return 0;
      }
    }
    if (mono_node_opens_scope(node)) {
      env->count = scope;
    }
  }

  return 1;
}

static int mono_rewrite_trait_method_calls_in_function(MonoContext *ctx,
                                                       ASTNode *function) {
  FunctionDeclaration *fn = NULL;
  MonoVarEnv env = {0};
  int ok = 1;

  if (!ctx || !function || function->type != AST_FUNCTION_DECLARATION) {
    return 1;
  }

  fn = (FunctionDeclaration *)function->data;
  if (!fn || !fn->body) {
    return 1;
  }

  for (size_t i = 0; i < fn->parameter_count; i++) {
    if (!mono_env_add(&env, fn->parameter_names[i], fn->parameter_types[i])) {
      mono_report_error(ctx, function->location,
                        "Failed to track parameter type for trait method call");
      ok = 0;
      goto cleanup;
    }
  }

  ok = mono_rewrite_trait_method_calls_in_node(ctx, fn->body, &env);

cleanup:
  free(env.items);
  return ok;
}

static char *mono_text_trim_dup(const char *text) {
  size_t start = 0;
  size_t end;
  char *copy;

  if (!text) {
    return NULL;
  }
  end = strlen(text);
  while (start < end && (text[start] == ' ' || text[start] == '\t')) {
    start++;
  }
  while (end > start && (text[end - 1] == ' ' || text[end - 1] == '\t')) {
    end--;
  }
  copy = malloc(end - start + 1);
  if (!copy) {
    return NULL;
  }
  memcpy(copy, text + start, end - start);
  copy[end - start] = '\0';
  return copy;
}

static int mono_type_param_index(char **params, size_t count,
                                 const char *text) {
  size_t i;
  if (!params || !text) {
    return -1;
  }
  for (i = 0; i < count; i++) {
    if (params[i] && strcmp(params[i], text) == 0) {
      return (int)i;
    }
  }
  return -1;
}

static const char *mono_generic_args_start(const char *text) {
  const char *open = text ? strchr(text, '<') : NULL;
  if (!open || open == text) {
    return NULL;
  }
  if (text[strlen(text) - 1] != '>') {
    return NULL;
  }
  return open;
}

static int mono_match_type_text(const char *pattern, const char *actual,
                                char **params, size_t param_count,
                                MonoTypeBinding *bindings);
static int mono_unify_extent(const char *pattern, const char *actual,
                             char **params, size_t count,
                             MonoTypeBinding *bindings);

static int mono_match_generic_args(const char *pattern, const char *actual,
                                   char **params, size_t param_count,
                                   MonoTypeBinding *bindings) {
  const char *p_open = mono_generic_args_start(pattern);
  const char *a_open = mono_generic_args_start(actual);
  const char *p_scan;
  const char *a_scan;
  size_t p_head;
  size_t a_head;

  if (!p_open || !a_open) {
    return 1;
  }
  p_head = (size_t)(p_open - pattern);
  a_head = (size_t)(a_open - actual);
  if (p_head != a_head || strncmp(pattern, actual, p_head) != 0) {
    return 1;
  }

  p_scan = p_open + 1;
  a_scan = a_open + 1;
  while (*p_scan && *a_scan) {
    const char *p_end = p_scan;
    const char *a_end = a_scan;
    int depth = 0;
    char *p_arg;
    char *a_arg;
    int ok;
    while (*p_end && (depth > 0 || (*p_end != ',' && mono_nesting_step(pattern, p_end) >= 0))) {
      depth += mono_nesting_step(pattern, p_end);
      p_end++;
    }
    depth = 0;
    while (*a_end && (depth > 0 || (*a_end != ',' && mono_nesting_step(actual, a_end) >= 0))) {
      depth += mono_nesting_step(actual, a_end);
      a_end++;
    }
    p_arg = mono_text_trim_dup(p_scan);
    a_arg = mono_text_trim_dup(a_scan);
    if (p_arg && a_arg) {
      p_arg[p_end - p_scan] = '\0';
      a_arg[a_end - a_scan] = '\0';
    }
    ok = p_arg && a_arg
             ? mono_match_type_text(p_arg, a_arg, params, param_count, bindings)
             : 1;
    free(p_arg);
    free(a_arg);
    if (!ok) {
      return 0;
    }
    if (*p_end != ',' || *a_end != ',') {
      break;
    }
    p_scan = p_end + 1;
    a_scan = a_end + 1;
  }
  return 1;
}

static int mono_fn_type_head(const char *text) {
  return (text[0] == 'F' || text[0] == 'f') && text[1] == 'n' &&
         text[2] == '(';
}

static const char *mono_fn_part_end(const char *text, const char *p) {
  int depth = 0;
  for (; *p; p++) {
    if (*p == '[') {
      depth++;
    } else if (*p == ']') {
      depth--;
    } else {
      int step = mono_nesting_step(text, p);
      if (step < 0 && depth == 0) {
        return p;
      }
      depth += step;
    }
    if (depth == 0 && *p == ',') {
      return p;
    }
  }
  return p;
}

static char *mono_slice_dup(const char *start, size_t length) {
  char *copy = malloc(length + 1);
  if (copy) {
    memcpy(copy, start, length);
    copy[length] = '\0';
  }
  return copy;
}

static int mono_match_fn_type(const char *p, const char *a, char **params,
                              size_t param_count, MonoTypeBinding *bindings) {
  const char *p_scan = p + 3;
  const char *a_scan = a + 3;
  for (;;) {
    const char *p_end = mono_fn_part_end(p, p_scan);
    const char *a_end = mono_fn_part_end(a, a_scan);
    if ((*p_end == ')') != (*a_end == ')')) {
      return 1;
    }
    if (p_end > p_scan && a_end > a_scan) {
      char *p_part = mono_slice_dup(p_scan, (size_t)(p_end - p_scan));
      char *a_part = mono_slice_dup(a_scan, (size_t)(a_end - a_scan));
      int ok = p_part && a_part
                   ? mono_match_type_text(p_part, a_part, params, param_count,
                                          bindings)
                   : 1;
      free(p_part);
      free(a_part);
      if (!ok) {
        return 0;
      }
    }
    if (*p_end != ',' || *a_end != ',') {
      if (*p_end != ')' || *a_end != ')') {
        return 1;
      }
      p_scan = p_end + 1;
      a_scan = a_end + 1;
      break;
    }
    p_scan = p_end + 1;
    a_scan = a_end + 1;
  }
  if (strncmp(p_scan, "->", 2) != 0 || strncmp(a_scan, "->", 2) != 0) {
    return 1;
  }
  return mono_match_type_text(p_scan + 2, a_scan + 2, params, param_count,
                              bindings);
}

static int mono_match_type_text(const char *pattern, const char *actual,
                                char **params, size_t param_count,
                                MonoTypeBinding *bindings) {
  char *p = mono_text_trim_dup(pattern);
  char *a = mono_text_trim_dup(actual);
  int result = 1;
  int index;

  if (!p || !a || !*p || !*a) {
    free(p);
    free(a);
    return 1;
  }

  index = mono_type_param_index(params, param_count, p);
  if (index >= 0) {
    if (bindings[index].bound) {
      result = strcmp(bindings[index].bound, a) == 0;
    } else {
      bindings[index].bound = mettle_strdup(a);
    }
    free(p);
    free(a);
    return result;
  }

  if (mono_fn_type_head(p) && mono_fn_type_head(a)) {
    result = mono_match_fn_type(p, a, params, param_count, bindings);
    free(p);
    free(a);
    return result;
  }

  {
    size_t p_len = strlen(p);
    size_t a_len = strlen(a);
    if (p[p_len - 1] == '*' && a[a_len - 1] == '*') {
      p[p_len - 1] = '\0';
      a[a_len - 1] = '\0';
      result = mono_match_type_text(p, a, params, param_count, bindings);
      free(p);
      free(a);
      return result;
    }
    if (p[p_len - 1] == ']' && a[a_len - 1] == ']') {
      char *p_open = strrchr(p, '[');
      char *a_open = strrchr(a, '[');
      if (p_open && a_open) {
        p[p_len - 1] = '\0';
        a[a_len - 1] = '\0';
        *p_open = '\0';
        *a_open = '\0';
        if (mono_type_param_index(params, param_count, p_open + 1) >= 0 &&
            a_open[1] != '\0' &&
            !mono_unify_extent(p_open + 1, a_open + 1, params, param_count,
                               bindings)) {
          free(p);
          free(a);
          return 0;
        }
        result = mono_match_type_text(p, a, params, param_count, bindings);
        free(p);
        free(a);
        return result;
      }
    }
  }

  result = mono_match_generic_args(p, a, params, param_count, bindings);
  free(p);
  free(a);
  return result;
}

static const char *mono_decl_index_name(const ASTNode *decl) {
  if (!decl || !decl->data) {
    return NULL;
  }
  switch (decl->type) {
  case AST_FUNCTION_DECLARATION:
    return ((const FunctionDeclaration *)decl->data)->name;
  case AST_STRUCT_DECLARATION:
    return ((const StructDeclaration *)decl->data)->name;
  case AST_VAR_DECLARATION:
    return ((const VarDeclaration *)decl->data)->name;
  default:
    return NULL;
  }
}

static void mono_decl_index_put(MonoContext *ctx, ASTNode *decl) {
  const char *name = mono_decl_index_name(decl);
  size_t mask = ctx->decl_slot_count - 1;
  size_t slot;
  if (!name) {
    return;
  }
  slot = mettle_fnv1a_hash(name) & mask;
  while (ctx->decl_slots[slot]) {
    slot = (slot + 1) & mask;
  }
  ctx->decl_slots[slot] = decl;
}

static int mono_decl_index_sync(MonoContext *ctx) {
  size_t count = ctx->module ? ctx->module->declaration_count : 0;
  if (count == 0) {
    return 0;
  }
  if (count * 2 > ctx->decl_slot_count) {
    size_t slots = ctx->decl_slot_count ? ctx->decl_slot_count : 256;
    ASTNode **grown;
    while (count * 4 > slots) {
      slots *= 2;
    }
    grown = calloc(slots, sizeof(ASTNode *));
    if (!grown) {
      return 0;
    }
    free(ctx->decl_slots);
    ctx->decl_slots = grown;
    ctx->decl_slot_count = slots;
    ctx->decls_indexed = 0;
  }
  while (ctx->decls_indexed < count) {
    mono_decl_index_put(ctx, ctx->module->declarations[ctx->decls_indexed++]);
  }
  return 1;
}

static ASTNode *mono_find_declaration(MonoContext *ctx, ASTNodeType type,
                                      const char *name, size_t *cursor) {
  size_t mask;
  size_t slot;
  if (!name || !mono_decl_index_sync(ctx)) {
    return NULL;
  }
  mask = ctx->decl_slot_count - 1;
  slot = *cursor ? *cursor : (mettle_fnv1a_hash(name) & mask) + 1;
  for (slot -= 1; ctx->decl_slots[slot]; slot = (slot + 1) & mask) {
    ASTNode *decl = ctx->decl_slots[slot];
    if (decl->type == type && strcmp(mono_decl_index_name(decl), name) == 0) {
      *cursor = ((slot + 1) & mask) + 1;
      return decl;
    }
  }
  return NULL;
}

static char *mono_declared_return_text(const char *return_type) {
  if (!return_type || strcmp(return_type, "void") == 0) {
    return NULL;
  }
  return mettle_strdup(return_type);
}

static char *mono_function_return_text(MonoContext *ctx, const char *name) {
  size_t cursor = 0;
  ASTNode *decl;
  char *found = NULL;
  while ((decl = mono_find_declaration(ctx, AST_FUNCTION_DECLARATION, name,
                                       &cursor)) != NULL) {
    FunctionDeclaration *fd = (FunctionDeclaration *)decl->data;
    char *returned = mono_declared_return_text(fd->return_type);
    if (fd->type_param_count > 0 || fd->meta_role != META_ROLE_NONE ||
        !returned || (found && strcmp(found, returned) != 0)) {
      free(returned);
      free(found);
      return NULL;
    }
    free(found);
    found = returned;
  }
  return found;
}

static char *mono_substitute_written(const char *text, char **params,
                                     char **args, size_t count) {
  char *out = NULL;
  for (int pass = 0; pass < 2; pass++) {
    const char *p = text;
    size_t used = 0;
    while (*p) {
      size_t run = 0;
      const char *replacement = NULL;
      size_t copied;
      while (mono_is_word_char(p[run])) {
        run++;
      }
      for (size_t i = 0; run > 0 && i < count && !replacement; i++) {
        if (strlen(params[i]) == run && strncmp(p, params[i], run) == 0) {
          replacement = args[i];
        }
      }
      int grouped = replacement && (p[run] == '*' || p[run] == '[') &&
                    (strncmp(replacement, "fn(", 3) == 0 ||
                     strncmp(replacement, "Fn(", 3) == 0);
      if (run == 0) {
        run = 1;
      }
      copied = replacement ? strlen(replacement) : run;
      if (out) {
        if (grouped) {
          out[used] = '(';
        }
        memcpy(out + used + (grouped ? 1 : 0), replacement ? replacement : p,
               copied);
        if (grouped) {
          out[used + copied + 1] = ')';
        }
      }
      used += copied + (grouped ? 2 : 0);
      p += run;
    }
    if (out) {
      out[used] = '\0';
    } else {
      out = malloc(used + 1);
      if (!out) {
        return NULL;
      }
    }
  }
  return out;
}

static char *mono_written_form(MonoContext *ctx, char *text) {
  size_t core = 0;
  while (text && text[core] && text[core] != '*' && text[core] != '[') {
    core++;
  }
  for (size_t i = 0; core > 0 && i < ctx->instance_count; i++) {
    const Instantiation *instance = &ctx->instances[i];
    char *written;
    char *joined;
    size_t size;
    if (!instance->mangled_name || strlen(instance->mangled_name) != core ||
        strncmp(instance->mangled_name, text, core) != 0) {
      continue;
    }
    written = written_generic_name(instance->generic_name, instance->type_args,
                                   instance->type_arg_count);
    if (!written) {
      return text;
    }
    size = strlen(written) + strlen(text + core) + 1;
    joined = malloc(size);
    if (joined) {
      snprintf(joined, size, "%s%s", written, text + core);
      free(text);
      text = joined;
    }
    free(written);
    return text;
  }
  return text;
}

static char *mono_generic_return_text(MonoContext *ctx, CallExpression *call) {
  GenericDef *def = find_generic_def(ctx, call->function_name);
  FunctionDeclaration *fd;
  if (!def || def->is_struct || !def->node || call->type_arg_count == 0 ||
      call->type_arg_count != def->type_param_count) {
    return NULL;
  }
  fd = (FunctionDeclaration *)def->node->data;
  if (!fd || !fd->return_type || strcmp(fd->return_type, "void") == 0) {
    return NULL;
  }
  return mono_substitute_written(fd->return_type, def->type_params,
                                 call->type_args, def->type_param_count);
}

static char *mono_without_pointer(const char *text) {
  char *base = text ? mettle_strdup(text) : NULL;
  size_t len = base ? strlen(base) : 0;
  if (len > 0 && base[len - 1] == '*') {
    base[len - 1] = '\0';
  }
  return base;
}

typedef struct {
  StructDeclaration *sd;
  GenericDef *def;
  char **args;
  size_t arg_count;
  char *parsed_base;
  char **parsed_args;
} MonoStructView;

static int mono_struct_view(MonoContext *ctx, const char *base,
                            MonoStructView *view) {
  size_t cursor = 0;
  ASTNode *decl =
      mono_find_declaration(ctx, AST_STRUCT_DECLARATION, base, &cursor);
  memset(view, 0, sizeof(*view));
  if (decl && ((StructDeclaration *)decl->data)->type_param_count == 0) {
    view->sd = (StructDeclaration *)decl->data;
    return 1;
  }
  if (parse_generic_type_name(base, &view->parsed_base, &view->parsed_args,
                              &view->arg_count)) {
    view->def = find_generic_def(ctx, view->parsed_base);
    view->args = view->parsed_args;
  } else {
    long slot = mono_instance_table_get(ctx, string_intern(base));
    if (slot > 0) {
      const Instantiation *found = &ctx->instances[slot - 1];
      view->def = find_generic_def(ctx, found->generic_name);
      view->args = found->type_args;
      view->arg_count = found->type_arg_count;
    }
  }
  if (view->def && view->def->is_struct && view->def->node &&
      view->arg_count == view->def->type_param_count) {
    view->sd = (StructDeclaration *)view->def->node->data;
  }
  return view->sd != NULL;
}

static void mono_struct_view_free(MonoStructView *view) {
  for (size_t a = 0; view->parsed_args && a < view->arg_count; a++) {
    free(view->parsed_args[a]);
  }
  free(view->parsed_args);
  free(view->parsed_base);
}

static char *mono_struct_view_text(const MonoStructView *view,
                                   const char *declared) {
  if (!view->def) {
    return mettle_strdup(declared);
  }
  return mono_substitute_written(declared, view->def->type_params, view->args,
                                 view->arg_count);
}

static char *mono_trait_return_text(MonoContext *ctx, const char *type,
                                    const char *method) {
  int ambiguous = 0;
  const TraitImpl *impl =
      mono_find_impl_for_method(ctx, type, method, &ambiguous);
  const ASTNode *found =
      impl ? mono_find_function_method(impl->methods, impl->method_count,
                                       method)
           : NULL;
  const FunctionDeclaration *fd =
      found ? (const FunctionDeclaration *)found->data : NULL;
  if (!fd || !fd->return_type || strcmp(fd->return_type, "void") == 0 ||
      impl->type_param_count > 0) {
    return NULL;
  }
  return mettle_strdup(strcmp(fd->return_type, "Self") == 0
                           ? impl->for_type_name
                           : fd->return_type);
}

static char *mono_named_method_return(MonoContext *ctx, const char *receiver,
                                      const CallExpression *call,
                                      MonoVarEnv *env, const char *file) {
  char base[512];
  size_t length = strlen(receiver);
  int is_pointer = length > 0 && receiver[length - 1] == '*';
  ASTNode **arguments;
  const char *function;
  char *returned = NULL;
  if (!mono_named_base(receiver, base, sizeof(base))) {
    return NULL;
  }
  function = mono_method_function(ctx, base, call->function_name, "", file);
  arguments = calloc(call->argument_count + 2, sizeof(ASTNode *));
  if (!arguments) {
    return NULL;
  }
  if (!function) {
    ASTNode *pointed = mono_dereferenced(call->object);
    function = mono_method_function(ctx, base, call->function_name,
                                    MONO_PTR_RECEIVER_SUFFIX, file);
    arguments[0] = is_pointer ? ast_clone_node(call->object)
                   : pointed  ? ast_clone_node(pointed)
                              : ast_create_unary_expression(
                                    "&", ast_clone_node(call->object),
                                    call->object->location);
  } else {
    arguments[0] = is_pointer ? ast_create_unary_expression(
                                    "*", ast_clone_node(call->object),
                                    call->object->location)
                              : ast_clone_node(call->object);
  }
  for (size_t i = 0; i < call->argument_count; i++) {
    arguments[i + 1] = call->arguments[i];
  }
  if (function && arguments[0]) {
    returned = mono_call_return_text(ctx, function, arguments,
                                     call->argument_count + 1, env);
  }
  ast_destroy_node(arguments[0]);
  free(arguments);
  return returned;
}

static char *mono_method_return_text(MonoContext *ctx, const char *receiver,
                                     const CallExpression *call,
                                     MonoVarEnv *env, const char *file) {
  char *base = mono_without_pointer(receiver);
  char *found = NULL;
  MonoStructView view;
  if (!base) {
    return NULL;
  }
  if (mono_struct_view(ctx, base, &view)) {
    for (size_t m = 0; m < view.sd->method_count; m++) {
      FunctionDeclaration *md = (FunctionDeclaration *)view.sd->methods[m]->data;
      if (md && md->name && strcmp(md->name, call->function_name) == 0) {
        found = md->return_type && strcmp(md->return_type, "void") != 0
                    ? mono_struct_view_text(&view, md->return_type)
                    : NULL;
        mono_struct_view_free(&view);
        free(base);
        return found;
      }
    }
  }
  mono_struct_view_free(&view);
  found = mono_named_method_return(ctx, receiver, call, env, file);
  if (!found) {
    found = mono_trait_return_text(ctx, base, call->function_name);
  }
  free(base);
  return found;
}

static char *mono_pointer_call_return_text(const char *type) {
  int depth = 0;
  if (!type ||
      (strncmp(type, "fn(", 3) != 0 && strncmp(type, "Fn(", 3) != 0)) {
    return NULL;
  }
  for (const char *p = type + 2; *p; p++) {
    if (*p == '(') {
      depth++;
    } else if (*p == ')' && --depth == 0) {
      p++;
      while (*p == ' ') {
        p++;
      }
      if (p[0] != '-' || p[1] != '>') {
        return NULL;
      }
      p += 2;
      while (*p == ' ') {
        p++;
      }
      return mono_declared_return_text(p);
    }
  }
  return NULL;
}

static char *mono_static_type_of(MonoContext *ctx, ASTNode *expr,
                                 MonoVarEnv *env);

static char *mono_enum_holding(MonoContext *ctx, const char *enum_name,
                               const char *variant) {
  const char *found = NULL;
  for (size_t i = 0; ctx->module && variant &&
                     i < ctx->module->declaration_count;
       i++) {
    const ASTNode *decl = ctx->module->declarations[i];
    const EnumDeclaration *ed = decl && decl->type == AST_ENUM_DECLARATION
                                    ? (const EnumDeclaration *)decl->data
                                    : NULL;
    if (!ed || !ed->name ||
        (enum_name && strcmp(ed->name, enum_name) != 0)) {
      continue;
    }
    for (size_t v = 0; v < ed->variant_count; v++) {
      const char *name =
          enum_name ? ed->variants[v].name : ed->variants[v].bare_name;
      if (name && strcmp(name, variant) == 0) {
        if (found || ed->type_param_count > 0) {
          return NULL;
        }
        found = ed->name;
      }
    }
  }
  return found ? mettle_strdup(found) : NULL;
}

static char *mono_named_enum_value(MonoContext *ctx, const ASTNode *object,
                                   const char *variant, MonoVarEnv *env) {
  const char *name = object && object->type == AST_IDENTIFIER && object->data
                         ? ((const Identifier *)object->data)->name
                         : NULL;
  return name && !mono_env_find(env, name)
             ? mono_enum_holding(ctx, name, variant)
             : NULL;
}

static char *mono_static_return_type_of_call(MonoContext *ctx, ASTNode *expr,
                                             MonoVarEnv *env) {
  CallExpression *call = (CallExpression *)expr->data;
  const MonoVarBinding *bound;
  char *generic;
  if (!call || !call->function_name || !ctx->module) {
    return NULL;
  }
  if (call->object) {
    char *built =
        mono_named_enum_value(ctx, call->object, call->function_name, env);
    if (built) {
      return built;
    }
    char *receiver =
        mono_written_form(ctx, mono_static_type_of(ctx, call->object, env));
    char *returned = mono_method_return_text(ctx, receiver, call, env,
                                             expr->location.filename);
    free(receiver);
    return returned;
  }
  bound = mono_env_find(env, call->function_name);
  if (bound) {
    return mono_pointer_call_return_text(bound->type_name);
  }
  generic = mono_generic_return_text(ctx, call);
  if (!generic && overloads_find(call->function_name)) {
    return mono_call_return_text(ctx, call->function_name, call->arguments,
                                 call->argument_count, env);
  }
  if (!generic) {
    generic = mono_function_return_text(ctx, call->function_name);
  }
  if (!generic && !mono_function_is_known(ctx, call->function_name)) {
    generic = mono_enum_holding(ctx, NULL, call->function_name);
  }
  return generic;
}

static char *mono_field_type_text(MonoContext *ctx, const char *owner,
                                  const char *field) {
  char *base = mono_without_pointer(owner);
  char *found = NULL;
  MonoStructView view;
  size_t base_len = base ? strlen(base) : 0;
  if (!base) {
    return NULL;
  }
  if (strcmp(field, "length") == 0 &&
      (strcmp(base, "string") == 0 ||
       (base_len > 2 && base[base_len - 1] == ']'))) {
    found = mettle_strdup("int64");
    free(base);
    return found;
  }
  if (mono_struct_view(ctx, base, &view)) {
    for (size_t f = 0; f < view.sd->field_count; f++) {
      if (view.sd->field_names[f] &&
          strcmp(view.sd->field_names[f], field) == 0) {
        found = mono_struct_view_text(&view, view.sd->field_types[f]);
        break;
      }
    }
  }
  mono_struct_view_free(&view);
  free(base);
  return found;
}

static int mono_is_number_type(const char *type) {
  static const char *const NUMBERS[] = {"int8",   "int16",  "int32",   "int64",
                                        "uint8",  "uint16", "uint32",  "uint64",
                                        "float32", "float64"};
  for (size_t i = 0; i < sizeof(NUMBERS) / sizeof(NUMBERS[0]); i++) {
    if (strcmp(type, NUMBERS[i]) == 0) {
      return 1;
    }
  }
  return 0;
}

static int mono_is_int32_literal(const ASTNode *node) {
  const NumberLiteral *literal = NULL;
  if (node && node->type == AST_UNARY_EXPRESSION && node->data) {
    const UnaryExpression *unary = (const UnaryExpression *)node->data;
    if (unary->operator && strcmp(unary->operator, "-") == 0) {
      node = unary->operand;
    }
  }
  literal = node && node->type == AST_NUMBER_LITERAL
                ? (const NumberLiteral *)node->data
                : NULL;
  return literal && !literal->is_float && !literal->is_char &&
         strcmp(ast_integer_literal_type_name(literal), "int32") == 0;
}

static int mono_outranks_int32(const char *type) {
  return strcmp(type, "int64") == 0 || strcmp(type, "uint64") == 0 ||
         strcmp(type, "float32") == 0 || strcmp(type, "float64") == 0;
}

static int mono_is_integer_text(const char *type) {
  return mono_is_number_type(type) && strncmp(type, "float", 5) != 0;
}

static int mono_is_int_literal(const ASTNode *node) {
  if (node && node->type == AST_UNARY_EXPRESSION && node->data) {
    const UnaryExpression *unary = (const UnaryExpression *)node->data;
    if (unary->operator && strcmp(unary->operator, "-") == 0) {
      node = unary->operand;
    }
  }
  const NumberLiteral *literal = node && node->type == AST_NUMBER_LITERAL
                                     ? (const NumberLiteral *)node->data
                                     : NULL;
  return literal && !literal->is_float && !literal->is_char;
}

static int mono_is_float_literal(const ASTNode *node) {
  if (node && node->type == AST_UNARY_EXPRESSION && node->data) {
    const UnaryExpression *unary = (const UnaryExpression *)node->data;
    if (unary->operator && strcmp(unary->operator, "-") == 0) {
      node = unary->operand;
    }
  }
  const NumberLiteral *literal = node && node->type == AST_NUMBER_LITERAL
                                     ? (const NumberLiteral *)node->data
                                     : NULL;
  return literal && literal->is_float;
}

static int mono_number_rank(const char *type) {
  if (strncmp(type, "float", 5) == 0) {
    return strcmp(type, "float64") == 0 ? 6 : 5;
  }
  const char *digits = type[0] == 'u' ? type + 4 : type + 3;
  int bits = atoi(digits);
  return bits <= 8 ? 1 : bits <= 16 ? 2 : bits <= 32 ? 3 : 4;
}

static char *mono_promoted_number(const BinaryExpression *bin, char *left,
                                  char *right, int is_bits) {
  int left_float = !mono_is_integer_text(left);
  int right_float = !mono_is_integer_text(right);
  if (is_bits && (left_float || right_float)) {
    return NULL;
  }
  if (left_float && right_float) {
    if (mono_is_float_literal(bin->right)) {
      return left;
    }
    if (mono_is_float_literal(bin->left)) {
      return right;
    }
  } else if (left_float != right_float) {
    return left_float ? left : right;
  }
  return mono_number_rank(left) >= mono_number_rank(right) ? left : right;
}

static char *mono_exact_binary_type(BinaryExpression *bin, char *left,
                                    char *right) {
  const char *op = bin->operator;
  int is_shift = strcmp(op, "<<") == 0 || strcmp(op, ">>") == 0;
  int is_bits = is_shift || strcmp(op, "&") == 0 || strcmp(op, "|") == 0 ||
                strcmp(op, "^") == 0;
  char *result = NULL;
  if (strcmp(op, "==") == 0 || strcmp(op, "!=") == 0 || strcmp(op, "<") == 0 ||
      strcmp(op, ">") == 0 || strcmp(op, "<=") == 0 || strcmp(op, ">=") == 0 ||
      strcmp(op, "&&") == 0 || strcmp(op, "||") == 0) {
    free(left);
    free(right);
    return mettle_strdup("bool");
  }
  if (left && right) {
    size_t left_len = strlen(left);
    if (is_shift) {
      result = mono_is_integer_text(left) ? left : NULL;
    } else if (strcmp(left, right) == 0) {
      result = mono_is_number_type(left) ||
                       (strcmp(left, "string") == 0 && strcmp(op, "+") == 0)
                   ? left
                   : NULL;
    } else if (left_len > 0 && left[left_len - 1] == '*') {
      result = (strcmp(op, "+") == 0 || strcmp(op, "-") == 0) &&
                       mono_is_integer_text(right)
                   ? left
                   : NULL;
    } else if (mono_is_int32_literal(bin->right)) {
      result = mono_is_number_type(left) &&
                       (is_bits || mono_outranks_int32(left) ||
                        strcmp(left, "uint32") == 0)
                   ? left
                   : NULL;
    } else if (mono_is_int32_literal(bin->left)) {
      result = !is_bits && mono_outranks_int32(right) ? right : NULL;
    } else if (mono_is_number_type(left) && mono_is_number_type(right)) {
      result = mono_promoted_number(bin, left, right, is_bits);
    }
  }
  if (result != left) {
    free(left);
  }
  if (result != right) {
    free(right);
  }
  return result;
}

static char *mono_signature_text(const FunctionDeclaration *fd) {
  const char *ret = fd->return_type ? fd->return_type : "void";
  size_t length = strlen(ret) + 8;
  for (size_t i = 0; i < fd->parameter_count; i++) {
    if (!fd->parameter_types || !fd->parameter_types[i]) {
      return NULL;
    }
    length += strlen(fd->parameter_types[i]) + 1;
  }
  char *text = malloc(length);
  if (!text) {
    return NULL;
  }
  size_t used = (size_t)snprintf(text, length, "fn(");
  for (size_t i = 0; i < fd->parameter_count; i++) {
    used += (size_t)snprintf(text + used, length - used, "%s%s",
                             i ? "," : "", fd->parameter_types[i]);
  }
  snprintf(text + used, length - used, ")->%s", ret);
  return text;
}

static char *mono_function_reference_type(MonoContext *ctx, ASTNode *operand,
                                          MonoVarEnv *env) {
  size_t cursor = 0;
  if (!operand || operand->type != AST_IDENTIFIER || !operand->data) {
    return NULL;
  }
  Identifier *id = (Identifier *)operand->data;
  if (!id->name || mono_env_find(env, id->name)) {
    return NULL;
  }
  ASTNode *decl =
      mono_find_declaration(ctx, AST_FUNCTION_DECLARATION, id->name, &cursor);
  size_t again = cursor;
  if (!decl || !decl->data ||
      mono_find_declaration(ctx, AST_FUNCTION_DECLARATION, id->name, &again)) {
    return NULL;
  }
  FunctionDeclaration *fd = (FunctionDeclaration *)decl->data;
  if (fd->type_param_count > 0) {
    return NULL;
  }
  return mono_signature_text(fd);
}

static char *mono_callable_type_of(MonoContext *ctx, ASTNode *expr,
                                   MonoVarEnv *env) {
  if (!expr || !expr->data) {
    return NULL;
  }
  if (expr->type == AST_LAMBDA_EXPRESSION) {
    return mono_signature_text((FunctionDeclaration *)expr->data);
  }
  if (expr->type != AST_IDENTIFIER) {
    return NULL;
  }
  const MonoVarBinding *bound =
      mono_env_find(env, ((Identifier *)expr->data)->name);
  if (!bound) {
    return mono_function_reference_type(ctx, expr, env);
  }
  return bound->callable_type ? mettle_strdup(bound->callable_type) : NULL;
}

static char *mono_exact_unary_type(MonoContext *ctx, UnaryExpression *un,
                                   MonoVarEnv *env) {
  char *inner;
  size_t len;
  if (strcmp(un->operator, "!") == 0) {
    return mettle_strdup("bool");
  }
  inner = mono_static_type_of(ctx, un->operand, env);
  len = inner ? strlen(inner) : 0;
  if (len == 0) {
    free(inner);
    if (strcmp(un->operator, "&") == 0) {
      return mono_function_reference_type(ctx, un->operand, env);
    }
    return NULL;
  }
  if (strcmp(un->operator, "&") == 0) {
    char *text;
    if (inner[len - 1] == ']') {
      free(inner);
      return NULL;
    }
    text = malloc(len + 2);
    if (text) {
      snprintf(text, len + 2, "%s*", inner);
    }
    free(inner);
    return text;
  }
  if (strcmp(un->operator, "*") == 0) {
    if (inner[len - 1] == '*') {
      inner[len - 1] = '\0';
      return inner;
    }
    free(inner);
    return NULL;
  }
  if (mono_is_number_type(inner) &&
      !(un->operand && un->operand->type == AST_NUMBER_LITERAL &&
        strcmp(inner, "uint64") == 0)) {
    return inner;
  }
  free(inner);
  return NULL;
}

static char *mono_exact_index_type(MonoContext *ctx, ArrayIndexExpression *ix,
                                   MonoVarEnv *env) {
  char *base = mono_static_type_of(ctx, ix->array, env);
  size_t len = base ? strlen(base) : 0;
  if (base && strcmp(base, "string") == 0) {
    free(base);
    return mettle_strdup("char");
  }
  if (len > 0 && base[len - 1] == '*') {
    base[len - 1] = '\0';
    return base;
  }
  if (len > 0 && base[len - 1] == ']') {
    char *open = strchr(base, '[');
    if (open && open == strrchr(base, '[') && !strchr(open, ',')) {
      *open = '\0';
      return base;
    }
  }
  free(base);
  return NULL;
}

static char *mono_identifier_type(MonoContext *ctx, Identifier *id,
                                  MonoVarEnv *env) {
  const MonoVarBinding *bound = id ? mono_env_find(env, id->name) : NULL;
  size_t cursor = 0;
  ASTNode *global;
  if (bound) {
    return bound->type_name ? mettle_strdup(bound->type_name) : NULL;
  }
  if (!id || !id->name) {
    return NULL;
  }
  if (strcmp(id->name, "true") == 0 || strcmp(id->name, "false") == 0) {
    return mettle_strdup("bool");
  }
  global = mono_find_declaration(ctx, AST_VAR_DECLARATION, id->name, &cursor);
  if (global) {
    VarDeclaration *declared = (VarDeclaration *)global->data;
    if (declared->type_name) {
      return mettle_strdup(declared->type_name);
    }
    if (declared->initializer &&
        (declared->initializer->type == AST_NUMBER_LITERAL ||
         declared->initializer->type == AST_STRING_LITERAL)) {
      return mono_static_type_of(ctx, declared->initializer, NULL);
    }
  }
  size_t known = 0;
  if (!global && !mono_find_declaration(ctx, AST_FUNCTION_DECLARATION, id->name,
                                        &known)) {
    return mono_enum_holding(ctx, NULL, id->name);
  }
  return NULL;
}

static char *mono_new_expression_type(const NewExpression *ne) {
  char *text;
  size_t len;
  if (!ne || !ne->type_name || ne->extent_count > 0) {
    return NULL;
  }
  int grouped = strncmp(ne->type_name, "fn(", 3) == 0 ||
                strncmp(ne->type_name, "Fn(", 3) == 0;
  len = strlen(ne->type_name) + 5;
  text = malloc(len);
  if (text) {
    snprintf(text, len,
             ne->count ? (grouped ? "(%s)[]" : "%s[]")
                       : (grouped ? "(%s)*" : "%s*"),
             ne->type_name);
  }
  return text;
}

static int mono_value_scope_agreed_type(MonoContext *ctx, ASTNode *node,
                                        int scope_id, MonoVarEnv *env,
                                        char **agreed) {
  if (!node || node->type == AST_LAMBDA_EXPRESSION) {
    return 1;
  }
  if (node->type == AST_YIELD_STATEMENT && node->data) {
    YieldStatement *yield = (YieldStatement *)node->data;
    if (yield->scope_id == scope_id && yield->value) {
      char *type = mono_static_type_of(ctx, yield->value, env);
      if (!type) {
        return 0;
      }
      if (*agreed && strcmp(*agreed, type) != 0) {
        free(type);
        return 0;
      }
      if (*agreed) {
        free(type);
      } else {
        *agreed = type;
      }
    }
  }
  for (size_t i = 0; i < node->child_count; i++) {
    if (!mono_value_scope_agreed_type(ctx, node->children[i], scope_id, env,
                                      agreed)) {
      return 0;
    }
  }
  return 1;
}

static char *mono_try_type(MonoContext *ctx, const MatchStatement *match,
                           MonoVarEnv *env) {
  const char *subject = mono_receiver_text(ctx, match->expression, env);
  const char *carried = mono_match_payload_type(ctx, subject, "Ok");
  if (!carried) {
    carried = mono_match_payload_type(ctx, subject, "Some");
  }
  return carried ? mettle_strdup(carried) : NULL;
}

static char *mono_binary_type(MonoContext *ctx, ASTNode *expr,
                              BinaryExpression *bin, MonoVarEnv *env) {
  char *left = mono_static_type_of(ctx, bin->left, env);
  char *right = mono_static_type_of(ctx, bin->right, env);
  const char *method = ctx->has_operators
                           ? operator_method_name(bin->operator, 0)
                           : NULL;
  if (method && (left || right)) {
    char *left_written = mono_written_form(ctx, left ? mettle_strdup(left)
                                                     : NULL);
    char *right_written = mono_written_form(ctx, right ? mettle_strdup(right)
                                                       : NULL);
    const char *function = mono_operator_function(
        ctx, expr, method, "", left_written, right_written);
    free(left_written);
    free(right_written);
    if (function) {
      ASTNode *arguments[2] = {bin->left, bin->right};
      free(left);
      free(right);
      if (strcmp(method, "eq") == 0 || strcmp(method, "cmp") == 0) {
        return mettle_strdup("bool");
      }
      return mono_call_return_text(ctx, function, arguments, 2, env);
    }
  }
  return mono_exact_binary_type(bin, left, right);
}

static char *mono_static_type_of(MonoContext *ctx, ASTNode *expr,
                                 MonoVarEnv *env) {
  if (!expr) {
    return NULL;
  }
  if (ctx->has_operators && (expr->type == AST_UNARY_EXPRESSION ||
                             expr->type == AST_INDEX_EXPRESSION)) {
    char *by_operator = mono_operator_type(ctx, expr, env);
    if (by_operator) {
      return by_operator;
    }
  }
  if (expr->type == AST_VALUE_SCOPE && expr->data) {
    ValueScope *scope = (ValueScope *)expr->data;
    char *agreed = NULL;
    if (scope->body && scope->body->type == AST_MATCH_STATEMENT &&
        scope->body->data && ((MatchStatement *)scope->body->data)->is_try) {
      return mono_try_type(ctx, (MatchStatement *)scope->body->data, env);
    }
    if (!mono_value_scope_agreed_type(ctx, scope->body, scope->scope_id, env,
                                      &agreed)) {
      free(agreed);
      return NULL;
    }
    return agreed;
  }
  switch (expr->type) {
  case AST_NUMBER_LITERAL: {
    NumberLiteral *lit = (NumberLiteral *)expr->data;
    if (!lit) {
      return NULL;
    }
    if (lit->is_char) {
      return mettle_strdup("char");
    }
    return mettle_strdup(lit->is_float ? "float64"
                                       : ast_integer_literal_type_name(lit));
  }
  case AST_STRING_LITERAL:
    return mettle_strdup("string");
  case AST_IDENTIFIER:
    return mono_identifier_type(ctx, (Identifier *)expr->data, env);
  case AST_CAST_EXPRESSION: {
    CastExpression *cast = (CastExpression *)expr->data;
    return cast && cast->type_name ? mettle_strdup(cast->type_name) : NULL;
  }
  case AST_NEW_EXPRESSION:
    return mono_new_expression_type((NewExpression *)expr->data);
  case AST_UNARY_EXPRESSION: {
    UnaryExpression *un = (UnaryExpression *)expr->data;
    return un && un->operator ? mono_exact_unary_type(ctx, un, env) : NULL;
  }
  case AST_INDEX_EXPRESSION: {
    ArrayIndexExpression *ix = (ArrayIndexExpression *)expr->data;
    return ix ? mono_exact_index_type(ctx, ix, env) : NULL;
  }
  case AST_MEMBER_ACCESS: {
    MemberAccess *member = (MemberAccess *)expr->data;
    char *named = member ? mono_named_enum_value(ctx, member->object,
                                                 member->member, env)
                         : NULL;
    if (named) {
      return named;
    }
    char *owner = member ? mono_static_type_of(ctx, member->object, env) : NULL;
    char *field = owner ? mono_field_type_text(ctx, owner, member->member) : NULL;
    free(owner);
    return field;
  }
  case AST_BINARY_EXPRESSION: {
    BinaryExpression *bin = (BinaryExpression *)expr->data;
    return bin && bin->operator ? mono_binary_type(ctx, expr, bin, env) : NULL;
  }
  case AST_FUNCTION_CALL:
    return mono_static_return_type_of_call(ctx, expr, env);
  default:
    return NULL;
  }
}

static char *mono_argument_type_of(MonoContext *ctx, ASTNode *expr,
                                   MonoVarEnv *env) {
  char *type = mono_static_type_of(ctx, expr, env);
  if (!type && expr && expr->type == AST_UNARY_EXPRESSION && expr->data) {
    UnaryExpression *un = (UnaryExpression *)expr->data;
    if (un->operator && un->operand &&
        (strcmp(un->operator, "-") == 0 || strcmp(un->operator, "~") == 0 ||
         strcmp(un->operator, "+") == 0)) {
      return mono_argument_type_of(ctx, un->operand, env);
    }
  }
  BinaryExpression *bin = !type && expr && expr->type == AST_BINARY_EXPRESSION
                              ? (BinaryExpression *)expr->data
                              : NULL;
  if (!bin) {
    return type;
  }
  char *left = mono_argument_type_of(ctx, bin->left, env);
  char *right = mono_argument_type_of(ctx, bin->right, env);
  const char *op = bin->operator ? bin->operator : "";
  int is_bits =
      strcmp(op, "&") == 0 || strcmp(op, "|") == 0 || strcmp(op, "^") == 0;
  int mixes = is_bits || strcmp(op, "+") == 0 || strcmp(op, "-") == 0 ||
              strcmp(op, "*") == 0 || strcmp(op, "/") == 0 ||
              strcmp(op, "%") == 0;
  int left_literal = mono_is_int_literal(bin->left);
  int right_literal = mono_is_int_literal(bin->right);
  if (left && right && is_bits && left_literal != right_literal &&
      mono_is_integer_text(left) && mono_is_integer_text(right)) {
    type = left_literal ? right : left;
  } else if (left && right && mixes && mono_is_number_type(left) &&
             mono_is_number_type(right) && !mono_is_int32_literal(bin->left) &&
             !mono_is_int32_literal(bin->right)) {
    type = mono_promoted_number(bin, left, right, is_bits);
  }
  if (!type) {
    type = left ? left : right;
  }
  if (left != type) {
    free(left);
  }
  if (right != type) {
    free(right);
  }
  return type;
}

static int mono_is_numeric_constant(const ASTNode *node, int *has_float) {
  if (!node || !node->data) {
    return 0;
  }
  if (node->type == AST_NUMBER_LITERAL) {
    const NumberLiteral *literal = (const NumberLiteral *)node->data;
    if (literal->is_char) {
      return 0;
    }
    *has_float = *has_float || literal->is_float;
    return 1;
  }
  if (node->type == AST_UNARY_EXPRESSION) {
    const UnaryExpression *unary = (const UnaryExpression *)node->data;
    return unary->operator &&
           (strcmp(unary->operator, "-") == 0 ||
            strcmp(unary->operator, "+") == 0 ||
            strcmp(unary->operator, "~") == 0) &&
           mono_is_numeric_constant(unary->operand, has_float);
  }
  if (node->type == AST_BINARY_EXPRESSION) {
    const BinaryExpression *binary = (const BinaryExpression *)node->data;
    static const char *const arithmetic[] = {"+", "-", "*",  "/",  "%",
                                             "&", "|", "^", "<<", ">>"};
    int known = 0;
    for (size_t k = 0; binary->operator &&
                       k < sizeof(arithmetic) / sizeof(arithmetic[0]);
         k++) {
      known = known || strcmp(binary->operator, arithmetic[k]) == 0;
    }
    return known && mono_is_numeric_constant(binary->left, has_float) &&
           mono_is_numeric_constant(binary->right, has_float);
  }
  return 0;
}

static long mono_literal_param_index(const GenericDef *def,
                                     const char *parameter_type,
                                     const ASTNode *argument) {
  int has_float = 0;
  if (!mono_is_numeric_constant(argument, &has_float)) {
    return -1;
  }
  for (size_t p = 0; p < def->type_param_count; p++) {
    if (strcmp(parameter_type, def->type_params[p]) == 0) {
      return (long)p;
    }
  }
  return -1;
}

static long mono_bare_param_index(const GenericDef *def,
                                  const char *parameter_type) {
  for (size_t p = 0; p < def->type_param_count; p++) {
    if (strcmp(parameter_type, def->type_params[p]) == 0) {
      return (long)p;
    }
  }
  return -1;
}

static int mono_literal_fits_type(const ASTNode *argument, const char *type) {
  int has_float = 0;
  if (!mono_is_numeric_constant(argument, &has_float)) {
    return 0;
  }
  if (strncmp(type, "float", 5) == 0 || strncmp(type, "bfloat", 6) == 0) {
    return 1;
  }
  return !has_float &&
         (strncmp(type, "int", 3) == 0 || strncmp(type, "uint", 4) == 0);
}

static const char *mono_parameter_for_argument(const FunctionDeclaration *fd,
                                               size_t index, int *gathered) {
  const char *last = NULL;
  size_t length = 0;
  *gathered = 0;
  if (fd->parameter_count == 0) {
    return NULL;
  }
  last = fd->parameter_types[fd->parameter_count - 1];
  length = last ? strlen(last) : 0;
  if (index + 1 < fd->parameter_count) {
    return fd->parameter_types[index];
  }
  if (length > 4 && strcmp(last + length - 4, "[..]") == 0) {
    *gathered = 1;
    return string_intern_n(last, length - 4);
  }
  return index + 1 == fd->parameter_count ? last : NULL;
}

static int mono_names_plain_function(MonoContext *ctx, const char *name) {
  size_t cursor = 0;
  const ASTNode *decl;
  while ((decl = mono_find_declaration(ctx, AST_FUNCTION_DECLARATION, name,
                                       &cursor))) {
    const FunctionDeclaration *fd = (const FunctionDeclaration *)decl->data;
    if (fd && fd->type_param_count == 0) {
      return 1;
    }
  }
  return 0;
}

static int mono_receiver_is_value(MonoContext *ctx, ASTNode *receiver,
                                  MonoVarEnv *env) {
  char *type = NULL;
  int is_value = receiver->type != AST_IDENTIFIER;
  if (!is_value) {
    type = mono_static_type_of(ctx, receiver, env);
    is_value = type != NULL;
  }
  free(type);
  return is_value;
}

static GenericDef *mono_generic_called(MonoContext *ctx, CallExpression *call,
                                       MonoVarEnv *env) {
  GenericDef *def;
  if (!call || !call->function_name) {
    return NULL;
  }
  if (call->object && mono_receiver_is_value(ctx, call->object, env)) {
    return NULL;
  }
  if (!call->object && mono_env_find(env, call->function_name)) {
    return NULL;
  }
  if (overloads_find(call->function_name)) {
    MonoCandidate chosen =
        mono_overload_for(ctx, call->function_name, call->arguments,
                          call->argument_count, call->type_args,
                          call->type_arg_count, env);
    if (!chosen.name || !chosen.fd || chosen.fd->type_param_count == 0) {
      return NULL;
    }
    if (!call->written_name) {
      call->written_name = mettle_strdup(call->function_name);
    }
    mettle_free_string(call->function_name);
    call->function_name = strdup(chosen.name);
  }
  def = find_generic_def(ctx, call->function_name);
  if (!def || def->is_struct || def->type_param_count == 0 || !def->node ||
      !def->node->data || call->type_arg_count >= def->type_param_count) {
    return NULL;
  }
  return call->type_arg_count == 0 && !call->object &&
                 mono_names_plain_function(ctx, call->function_name)
             ? NULL
             : def;
}

static void mono_bind_given(const CallExpression *call,
                            const FunctionDeclaration *fd,
                            MonoTypeBinding *bindings, char *receiver) {
  size_t given = 0;
  if (call->receiver_is_first && receiver && fd->parameter_count > 0) {
    MonoTypeBinding *trial =
        calloc(fd->type_param_count + 1, sizeof(MonoTypeBinding));
    if (trial && mono_unify(fd->parameter_types[0], receiver, fd->type_params,
                            fd->type_param_count, trial)) {
      for (size_t i = 0; i < fd->type_param_count; i++) {
        bindings[i].bound = trial[i].bound;
        trial[i].bound = NULL;
      }
    }
    mono_release_bindings(trial, fd->type_param_count);
  }
  for (size_t i = 0; i < fd->type_param_count && given < call->type_arg_count;
       i++) {
    if (!bindings[i].bound) {
      bindings[i].bound = mettle_strdup(call->type_args[given++]);
    }
  }
}

static void mono_bind_expected(const CallExpression *call, const GenericDef *def,
                               const FunctionDeclaration *fd,
                               const char *expected,
                               MonoTypeBinding *bindings) {
  MonoTypeBinding *trial;
  if (!expected || !fd->return_type) {
    return;
  }
  trial = calloc(def->type_param_count + 1, sizeof(MonoTypeBinding));
  if (!trial) {
    return;
  }
  for (size_t i = 0; i < def->type_param_count; i++) {
    trial[i].bound =
        bindings[i].bound ? mettle_strdup(bindings[i].bound) : NULL;
  }
  if (mono_unify(fd->return_type, expected, def->type_params,
                 def->type_param_count, trial)) {
    for (size_t i = 0; i < call->argument_count; i++) {
      int gathered = 0;
      const char *parameter = mono_parameter_for_argument(fd, i, &gathered);
      long bare = parameter ? mono_literal_param_index(def, parameter,
                                                       call->arguments[i])
                            : -1;
      if (bare >= 0 && trial[bare].bound && !bindings[bare].bound &&
          !mono_literal_fits_type(call->arguments[i], trial[bare].bound)) {
        free(trial[bare].bound);
        trial[bare].bound = NULL;
      }
    }
    for (size_t i = 0; i < def->type_param_count; i++) {
      if (!bindings[i].bound) {
        bindings[i].bound = trial[i].bound;
        trial[i].bound = NULL;
      }
    }
  }
  mono_release_bindings(trial, def->type_param_count);
}

static int mono_bind_arguments(MonoContext *ctx, ASTNode *node,
                               const GenericDef *def,
                               const FunctionDeclaration *fd, int pass,
                               MonoTypeBinding *bindings, MonoVarEnv *env) {
  CallExpression *call = (CallExpression *)node->data;
  for (size_t i = 0; i < call->argument_count; i++) {
    int gathered = 0;
    const char *parameter_type = mono_parameter_for_argument(fd, i, &gathered);
    long literal_param = -1;
    char *actual = NULL;
    if (!parameter_type) {
      break;
    }
    literal_param =
        mono_literal_param_index(def, parameter_type, call->arguments[i]);
    actual = mono_argument_type_of(ctx, call->arguments[i], env);
    if (!actual && mono_fn_type_head(parameter_type)) {
      actual = mono_callable_type_of(ctx, call->arguments[i], env);
    }
    actual = mono_written_form(ctx, actual);
    long view_param = actual && strcmp(actual, "string") == 0
                          ? mono_bare_param_index(def, parameter_type)
                          : -1;
    if (!actual || (literal_param >= 0 || view_param >= 0) != (pass == 1) ||
        (view_param >= 0 && bindings[view_param].bound &&
         strcmp(bindings[view_param].bound, "String") == 0) ||
        (gathered && actual[0] && actual[strlen(actual) - 1] == ']') ||
        (literal_param >= 0 && bindings[literal_param].bound &&
         mono_literal_fits_type(call->arguments[i],
                                bindings[literal_param].bound))) {
      free(actual);
      continue;
    }
    if (!mono_match_type_text(parameter_type, actual, def->type_params,
                              def->type_param_count, bindings)) {
      char message[512];
      snprintf(message, sizeof(message),
               "Argument %zu of '%s' asks for a different type parameter "
               "than an earlier argument did. Name the types at the call",
               i + 1, call->function_name);
      mono_report_error(ctx, node->location, message);
      free(actual);
      return 0;
    }
    free(actual);
  }
  return 1;
}

static void mono_bind_defaults(const GenericDef *def,
                               const FunctionDeclaration *fd,
                               MonoTypeBinding *bindings) {
  for (size_t i = 0; fd->type_param_defaults && i < def->type_param_count;
       i++) {
    char **bound = calloc(i + 1, sizeof(char *));
    int complete = bound != NULL;
    for (size_t k = 0; complete && k < i; k++) {
      bound[k] = bindings[k].bound;
      complete = bound[k] != NULL;
    }
    if (complete && !bindings[i].bound && fd->type_param_defaults[i]) {
      bindings[i].bound = mono_substitute_written(fd->type_param_defaults[i],
                                                  def->type_params, bound, i);
    }
    free(bound);
  }
}

static int mono_infer_call_type_args(MonoContext *ctx, ASTNode *node,
                                     MonoVarEnv *env, const char *expected) {
  CallExpression *call = (CallExpression *)node->data;
  GenericDef *def = mono_generic_called(ctx, call, env);
  FunctionDeclaration *fd = NULL;
  MonoTypeBinding *bindings = NULL;
  char **grown;
  int ok = 1;
  if (!def) {
    return 1;
  }
  fd = (FunctionDeclaration *)def->node->data;
  bindings = calloc(def->type_param_count, sizeof(MonoTypeBinding));
  if (!bindings) {
    return 1;
  }
  for (size_t i = 0; i < def->type_param_count; i++) {
    bindings[i].name = def->type_params[i];
  }
  if (call->type_arg_count > 0) {
    char *receiver =
        call->receiver_is_first && call->argument_count > 0
            ? mono_written_form(
                  ctx, mono_argument_type_of(ctx, call->arguments[0], env))
            : NULL;
    mono_bind_given(call, fd, bindings, receiver);
    free(receiver);
  }
  ok = mono_bind_arguments(ctx, node, def, fd, 0, bindings, env);
  if (ok) {
    mono_bind_expected(call, def, fd, expected, bindings);
    ok = mono_bind_arguments(ctx, node, def, fd, 1, bindings, env);
  }
  mono_bind_defaults(def, fd, bindings);
  for (size_t i = 0; ok && i < def->type_param_count; i++) {
    if (!bindings[i].bound) {
      char message[512];
      const char *shown =
          call->written_name ? call->written_name : call->function_name;
      snprintf(message, sizeof(message),
               "Nothing in this call says what '%s' is in '%s'. Name it at "
               "the call, as '%s<sometype>(...)'",
               bindings[i].name, shown, shown);
      mono_report_error(ctx, node->location, message);
      ok = 0;
    }
  }
  grown = ok ? malloc(def->type_param_count * sizeof(char *)) : NULL;
  if (grown) {
    for (size_t i = 0; i < call->type_arg_count; i++) {
      mettle_free_string(call->type_args[i]);
    }
    free(call->type_args);
    call->type_args = grown;
    for (size_t i = 0; i < def->type_param_count; i++) {
      call->type_args[i] = bindings[i].bound;
      bindings[i].bound = NULL;
    }
    call->type_arg_count = def->type_param_count;
  }
  mono_release_bindings(bindings, def->type_param_count);
  return ok && grown;
}

static void mono_state_binding_type(MonoContext *ctx, VarDeclaration *decl,
                                    MonoVarEnv *env) {
  char *stated;
  if (decl->type_name || !decl->initializer) {
    return;
  }
  stated = mono_static_type_of(ctx, decl->initializer, env);
  if (stated) {
    ctx->bindings_stated++;
    if (decl->structural_type) {
      decl->capture_type = (char *)string_intern(stated);
    } else {
      decl->type_name = (char *)string_intern(stated);
      decl->type_is_inferred = 1;
    }
    free(stated);
  }
}

static int mono_infer_type_args_in_node(MonoContext *ctx, ASTNode *node,
                                        MonoVarEnv *env);

static int mono_number_preserves(const char *from, const char *to) {
  int from_unsigned = from[0] == 'u';
  int to_unsigned = to[0] == 'u';
  int from_rank = mono_number_rank(from);
  int to_rank = mono_number_rank(to);
  return from_unsigned == to_unsigned ? to_rank >= from_rank
                                      : from_unsigned && to_rank > from_rank;
}

static int mono_counter_takes_high(const ASTNode *start, const char *low,
                                   const char *high) {
  if (!mono_is_integer_text(low) || !mono_is_integer_text(high) ||
      strcmp(low, high) == 0) {
    return 0;
  }
  if (mono_is_int_literal(start)) {
    return mono_number_rank(high) >= 3 &&
           !(start->type == AST_UNARY_EXPRESSION && high[0] == 'u');
  }
  return mono_number_preserves(low, high);
}

static VarDeclaration *mono_range_counter(const ASTNode *node) {
  const ForStatement *loop = node->type == AST_FOR_STATEMENT
                                 ? (const ForStatement *)node->data
                                 : NULL;
  VarDeclaration *counter =
      loop && loop->is_range && loop->initializer && loop->condition &&
              loop->initializer->type == AST_VAR_DECLARATION &&
              loop->condition->type == AST_BINARY_EXPRESSION
          ? (VarDeclaration *)loop->initializer->data
          : NULL;
  return counter && counter->name && counter->initializer &&
                 !counter->type_name
             ? counter
             : NULL;
}

static int mono_infer_range_loop(MonoContext *ctx, ASTNode *node,
                                 VarDeclaration *counter, MonoVarEnv *env) {
  ForStatement *loop = (ForStatement *)node->data;
  ASTNode *end = ((BinaryExpression *)loop->condition->data)->right;
  size_t scope = env->count;
  char *low = NULL;
  char *high = NULL;
  int ok;
  if (!mono_infer_type_args_in_node(ctx, counter->initializer, env) ||
      !mono_infer_type_args_in_node(ctx, end, env)) {
    return 0;
  }
  low = mono_static_type_of(ctx, counter->initializer, env);
  high = mono_is_int_literal(end) ? NULL : mono_static_type_of(ctx, end, env);
  if (low) {
    counter->capture_type = (char *)string_intern(
        high && mono_counter_takes_high(counter->initializer, low, high)
            ? high
            : low);
  }
  free(low);
  free(high);
  ok = mono_env_add(env, counter->name, counter->capture_type) &&
       mono_infer_type_args_in_node(ctx, loop->body, env);
  env->count = scope;
  return ok;
}

static const char *mono_expected_text(MonoContext *ctx, const char *type) {
  char *text = mono_written_form(ctx, mettle_strdup(type));
  const char *kept = text ? string_intern(text) : NULL;
  free(text);
  return kept;
}

static const char *mono_plain_parameter_type(MonoContext *ctx,
                                             const CallExpression *call,
                                             size_t index, MonoVarEnv *env) {
  size_t cursor = 0;
  const ASTNode *decl;
  const FunctionDeclaration *fd;
  if (call->object || mono_env_find(env, call->function_name) ||
      call->arguments[index]->type != AST_FUNCTION_CALL) {
    return NULL;
  }
  decl = mono_find_declaration(ctx, AST_FUNCTION_DECLARATION,
                               call->function_name, &cursor);
  fd = decl ? (const FunctionDeclaration *)decl->data : NULL;
  return fd && fd->type_param_count == 0 && index < fd->parameter_count &&
                 !fd->is_variadic
             ? mono_expected_text(ctx, fd->parameter_types[index])
             : NULL;
}

static int mono_infer_remaining_values(MonoContext *ctx,
                                       const ReturnStatement *ret,
                                       MonoVarEnv *env) {
  for (size_t i = 1; i < ret->value_count; i++) {
    if (!mono_infer_type_args_in_node(ctx, ret->values[i], env)) {
      return 0;
    }
  }
  return 1;
}

static int mono_infer_assignment(MonoContext *ctx, const Assignment *assign,
                                 MonoVarEnv *env) {
  const MonoVarBinding *bound =
      assign->variable_name ? mono_env_find(env, assign->variable_name) : NULL;
  if (assign->target && !mono_infer_type_args_in_node(ctx, assign->target,
                                                      env)) {
    return 0;
  }
  if (assign->value->type == AST_FUNCTION_CALL) {
    ctx->expected_type =
        bound && bound->type_name
            ? mono_expected_text(ctx, bound->type_name)
            : assign->target ? mono_receiver_text(ctx, assign->target, env)
                             : NULL;
  }
  return mono_infer_type_args_in_node(ctx, assign->value, env);
}

static int mono_infer_type_args_in_node(MonoContext *ctx, ASTNode *node,
                                        MonoVarEnv *env) {
  size_t i;
  VarDeclaration *range_counter;

  if (!node) {
    return 1;
  }
  const char *expected = ctx->expected_type;
  ctx->expected_type = NULL;
  range_counter = mono_range_counter(node);
  if (range_counter) {
    return mono_infer_range_loop(ctx, node, range_counter, env);
  }

  if (node->type == AST_FUNCTION_CALL) {
    CallExpression *call = (CallExpression *)node->data;
    if (call) {
      for (i = 0; i < call->argument_count; i++) {
        ctx->expected_type = mono_plain_parameter_type(ctx, call, i, env);
        if (!mono_infer_type_args_in_node(ctx, call->arguments[i], env)) {
          return 0;
        }
      }
      if (call->object &&
          !mono_infer_type_args_in_node(ctx, call->object, env)) {
        return 0;
      }
    }
    if (!mono_infer_call_type_args(ctx, node, env, expected)) {
      return 0;
    }
    return 1;
  }

  if (node->type == AST_VAR_DECLARATION) {
    VarDeclaration *decl = (VarDeclaration *)node->data;
    ctx->expected_type = decl && decl->type_name
                             ? mono_expected_text(ctx, decl->type_name)
                             : NULL;
    if (decl && decl->initializer &&
        !mono_infer_type_args_in_node(ctx, decl->initializer, env)) {
      return 0;
    }
    if (decl && decl->name) {
      mono_state_binding_type(ctx, decl, env);
      if (!mono_env_add(env, decl->name,
                        decl->type_name ? decl->type_name
                                        : decl->capture_type)) {
        return 0;
      }
      MonoVarBinding *added = &env->items[env->count - 1];
      if (!added->type_name) {
        char *callable = mono_callable_type_of(ctx, decl->initializer, env);
        added->callable_type = callable ? string_intern(callable) : NULL;
        free(callable);
      }
    }
    return 1;
  }

  if (node->type == AST_RETURN_STATEMENT && node->data) {
    const ReturnStatement *ret = (const ReturnStatement *)node->data;
    ctx->expected_type = ret->value_count <= 1 ? ctx->return_type : NULL;
    return mono_infer_type_args_in_node(ctx, ret->value, env) &&
           mono_infer_remaining_values(ctx, ret, env);
  }

  if (node->type == AST_ASSIGNMENT && node->data) {
    const Assignment *assign = (const Assignment *)node->data;
    if (assign->value && assign->target_count == 0) {
      return mono_infer_assignment(ctx, assign, env);
    }
  }

  if (node->type == AST_MATCH_STATEMENT && node->data) {
    MatchStatement *match = (MatchStatement *)node->data;
    const char *matched = NULL;
    if (!mono_infer_type_args_in_node(ctx, match->expression, env)) {
      return 0;
    }
    matched = mono_receiver_text(ctx, match->expression, env);
    for (i = 0; i < match->arm_count; i++) {
      size_t scope = env->count;
      const char *payload =
          match->arms[i].binding_name
              ? mono_match_payload_type(ctx, matched, match->arms[i].variant_name)
              : NULL;
      if (!mono_env_add(env, match->arms[i].binding_name, (char *)payload) ||
          !mono_infer_type_args_in_node(ctx, match->arms[i].body, env)) {
        return 0;
      }
      env->count = scope;
    }
    return 1;
  }

  {
    size_t scope = env->count;
    if (node->type == AST_COMPTIME_FOR && node->data &&
        !mono_env_add(env, ((ComptimeForStatement *)node->data)->binding_name,
                      NULL)) {
      return 0;
    }
    const char *returned = ctx->return_type;
    if (node->type == AST_LAMBDA_EXPRESSION && node->data) {
      FunctionDeclaration *lambda = (FunctionDeclaration *)node->data;
      for (i = 0; i < lambda->parameter_count; i++) {
        if (!mono_env_add(env, lambda->parameter_names[i],
                          lambda->parameter_types[i])) {
          return 0;
        }
      }
      ctx->return_type =
          lambda->return_type ? mono_expected_text(ctx, lambda->return_type)
                              : NULL;
    }
    for (i = 0; i < node->child_count; i++) {
      if (!mono_infer_type_args_in_node(ctx, node->children[i], env)) {
        return 0;
      }
    }
    ctx->return_type = returned;
    if (mono_node_opens_scope(node)) {
      env->count = scope;
    }
  }
  return 1;
}

static int mono_infer_type_args_in_body(MonoContext *ctx,
                                        FunctionDeclaration *fn,
                                        char *receiver) {
  MonoVarEnv env = {0};
  int ok = 1;
  size_t i;

  if (receiver && !mono_env_add(&env, (char *)"this", receiver)) {
    ok = 0;
  }
  for (i = 0; i < fn->parameter_count && ok; i++) {
    if (!mono_env_add(&env, fn->parameter_names[i], fn->parameter_types[i])) {
      ok = 0;
    }
  }
  if (ok) {
    const char *outer = ctx->return_type;
    ctx->expected_type = NULL;
    ctx->return_type =
        fn->return_type ? mono_expected_text(ctx, fn->return_type) : NULL;
    ok = mono_infer_type_args_in_node(ctx, fn->body, &env);
    ctx->return_type = outer;
  }
  free(env.items);
  return ok;
}

static int mono_infer_type_args_in_function(MonoContext *ctx,
                                            ASTNode *function) {
  FunctionDeclaration *fn = NULL;

  if (!ctx || !function) {
    return 1;
  }
  if (function->type == AST_STRUCT_DECLARATION && function->data) {
    StructDeclaration *sd = (StructDeclaration *)function->data;
    for (size_t m = 0; sd->type_param_count == 0 && m < sd->method_count; m++) {
      FunctionDeclaration *method = (FunctionDeclaration *)sd->methods[m]->data;
      if (method && method->body &&
          !mono_infer_type_args_in_body(ctx, method, sd->name)) {
        return 0;
      }
    }
    return 1;
  }
  if (function->type != AST_FUNCTION_DECLARATION) {
    return 1;
  }
  fn = (FunctionDeclaration *)function->data;
  if (!fn || !fn->body || fn->type_param_count > 0) {
    return 1;
  }

  return mono_infer_type_args_in_body(ctx, fn, NULL);
}

static int mono_infer_type_args(MonoContext *ctx, ASTNode *program) {
  Program *prog = NULL;
  size_t i;

  if (!ctx || !program || program->type != AST_PROGRAM) {
    return 1;
  }
  prog = (Program *)program->data;
  if (!prog) {
    return 1;
  }
  for (i = 0; i < prog->declaration_count; i++) {
    if (!mono_infer_type_args_in_function(ctx, prog->declarations[i])) {
      return 0;
    }
  }
  return 1;
}

static int mono_rewrite_trait_method_calls(MonoContext *ctx, ASTNode *program) {
  Program *prog = NULL;

  if (!ctx || !program || program->type != AST_PROGRAM) {
    return 1;
  }

  prog = (Program *)program->data;
  if (!prog) {
    return 1;
  }

  for (size_t i = 0; i < prog->declaration_count; i++) {
    ASTNode *decl = prog->declarations[i];
    if (decl && decl->type == AST_FUNCTION_DECLARATION) {
      FunctionDeclaration *fn = (FunctionDeclaration *)decl->data;
      if (fn && (fn->type_param_count == 0 || ctx->generic_method_pass) &&
          !mono_rewrite_trait_method_calls_in_function(ctx, decl)) {
        return 0;
      }
    }
  }

  return 1;
}

static int mono_emit_impl_method_functions(MonoContext *ctx, ASTNode *program) {
  Program *prog = NULL;

  if (!ctx || !program || program->type != AST_PROGRAM) {
    return 1;
  }

  prog = (Program *)program->data;
  if (!prog) {
    return 1;
  }

  for (size_t i = 0; i < ctx->impl_count; i++) {
    TraitImpl *impl = &ctx->impls[i];
    for (size_t j = 0; j < impl->method_count; j++) {
      ASTNode *fn = mono_create_impl_method_function(ctx, impl, impl->methods[j]);
      ASTNode **grown = NULL;
      if (!fn) {
        mono_report_error(ctx, (SourceLocation){0, 0, NULL},
                          "Failed to create trait impl method function");
        return 0;
      }
      grown = realloc(prog->declarations,
                      (prog->declaration_count + 1) * sizeof(ASTNode *));
      if (!grown) {
        SourceLocation location = fn->location;
        ast_destroy_node(fn);
        mono_report_error(ctx, location,
                          "Failed to append trait impl method function");
        return 0;
      }
      prog->declarations = grown;
      prog->declarations[prog->declaration_count++] = fn;
      ast_add_child(program, fn);
      if (impl->type_param_count > 0 && !mono_add_function_def(ctx, fn)) {
        return 0;
      }
    }
  }

  return 1;
}

static void mono_this_to_deref(ASTNode *node) {
  if (!node) {
    return;
  }

  if (node->type == AST_IDENTIFIER) {
    Identifier *id = (Identifier *)node->data;
    if (id && id->name && strcmp(id->name, "this") == 0) {
      ASTNode *inner = ast_create_identifier("this", node->location);
      UnaryExpression *deref = inner ? malloc(sizeof(UnaryExpression)) : NULL;
      char *op = deref ? mettle_strdup("*") : NULL;
      if (!op) {
        free(deref);
        ast_destroy_node(inner);
        return;
      }
      deref->operator= op;
      deref->operand = inner;
      mettle_free_string(id->name);
      free(id);
      node->type = AST_UNARY_EXPRESSION;
      node->data = deref;
      ast_add_child(node, inner);
      return;
    }
  }

  for (size_t i = 0; i < node->child_count; i++) {
    mono_this_to_deref(node->children[i]);
  }
}

typedef struct {
  const char **names;
  size_t count;
  size_t capacity;
} MonoNameSet;

static int mono_name_set_has(const MonoNameSet *set, const char *name) {
  if (!set || !name) {
    return 0;
  }
  for (size_t i = 0; i < set->count; i++) {
    if (strcmp(set->names[i], name) == 0) {
      return 1;
    }
  }
  return 0;
}

static void mono_name_set_add(MonoNameSet *set, const char *name) {
  if (!name || mono_name_set_has(set, name)) {
    return;
  }
  if (set->count >= set->capacity) {
    size_t capacity = set->capacity ? set->capacity * 2 : 8;
    const char **grown = realloc(set->names, capacity * sizeof(const char *));
    if (!grown) {
      return;
    }
    set->names = grown;
    set->capacity = capacity;
  }
  set->names[set->count++] = name;
}

static void mono_collect_pointer_receiver_methods(ASTNode *node,
                                                  MonoNameSet *set) {
  if (!node) {
    return;
  }
  if (node->type == AST_FUNCTION_CALL) {
    CallExpression *call = (CallExpression *)node->data;
    if (call && call->function_name && call->object &&
        call->object->type == AST_UNARY_EXPRESSION) {
      UnaryExpression *unary = (UnaryExpression *)call->object->data;
      if (unary && unary->operator&& strcmp(unary->operator, "*") == 0) {
        mono_name_set_add(set, call->function_name);
      }
    }
  }
  for (size_t i = 0; i < node->child_count; i++) {
    mono_collect_pointer_receiver_methods(node->children[i], set);
  }
}

static int mono_place_is_this(const ASTNode *node) {
  while (node) {
    if (node->type == AST_IDENTIFIER) {
      const Identifier *id = (const Identifier *)node->data;
      return id && id->name && strcmp(id->name, "this") == 0;
    }
    if (node->type == AST_MEMBER_ACCESS) {
      const MemberAccess *member = (const MemberAccess *)node->data;
      node = member ? member->object : NULL;
    } else if (node->type == AST_INDEX_EXPRESSION) {
      const ArrayIndexExpression *index =
          (const ArrayIndexExpression *)node->data;
      node = index ? index->array : NULL;
    } else {
      return 0;
    }
  }
  return 0;
}

static int mono_method_writes_this(const ASTNode *node) {
  if (!node) {
    return 0;
  }
  if (node->type == AST_ASSIGNMENT) {
    const Assignment *assign = (const Assignment *)node->data;
    if (assign && assign->variable_name &&
        strcmp(assign->variable_name, "this") == 0) {
      return 1;
    }
    if (assign && mono_place_is_this(assign->target)) {
      return 1;
    }
    for (size_t t = 0; assign && t < assign->target_count; t++) {
      if (mono_place_is_this(assign->targets[t])) {
        return 1;
      }
    }
  }
  if (node->type == AST_UNARY_EXPRESSION) {
    const UnaryExpression *unary = (const UnaryExpression *)node->data;
    if (unary && unary->operator &&
        (strcmp(unary->operator, "&") == 0 ||
         strcmp(unary->operator, "++") == 0 ||
         strcmp(unary->operator, "--") == 0) &&
        mono_place_is_this(unary->operand)) {
      return 1;
    }
  }
  for (size_t i = 0; i < node->child_count; i++) {
    if (mono_method_writes_this(node->children[i])) {
      return 1;
    }
  }
  return 0;
}

static ASTNode *mono_lift_one_method(MonoContext *ctx, const char *struct_name,
                                     ASTNode *method, int receiver_is_pointer) {
  FunctionDeclaration *md = (FunctionDeclaration *)method->data;
  const char *suffix = receiver_is_pointer ? MONO_PTR_RECEIVER_SUFFIX : "";
  size_t mangled_len =
      strlen(struct_name) + 1 + strlen(md->name) + strlen(suffix) + 1;
  char *mangled = malloc(mangled_len);
  if (!mangled) {
    mono_report_error(ctx, method->location,
                      "Out of memory lifting a struct method");
    return NULL;
  }
  snprintf(mangled, mangled_len, "%s_%s%s", struct_name, md->name, suffix);

  size_t count = md->parameter_count + 1;
  char **names = calloc(count, sizeof(char *));
  char **types = calloc(count, sizeof(char *));
  if (!names || !types) {
    free(mangled);
    free(names);
    free(types);
    mono_report_error(ctx, method->location,
                      "Out of memory lifting a struct method");
    return NULL;
  }
  names[0] = mettle_strdup("this");
  if (receiver_is_pointer) {
    size_t len = strlen(struct_name) + 2;
    types[0] = malloc(len);
    if (types[0]) {
      snprintf(types[0], len, "%s*", struct_name);
    }
  } else {
    types[0] = mettle_strdup(struct_name);
  }
  int copied_ok = names[0] != NULL && types[0] != NULL;
  for (size_t p = 0; copied_ok && p < md->parameter_count; p++) {
    names[p + 1] = mettle_strdup(md->parameter_names[p]);
    types[p + 1] = mettle_strdup(md->parameter_types[p]);
    copied_ok = names[p + 1] != NULL && types[p + 1] != NULL;
  }

  ASTNode *body = NULL;
  if (copied_ok) {
    body = receiver_is_pointer ? ast_clone_node(md->body) : md->body;
    if (body && receiver_is_pointer) {
      mono_this_to_deref(body);
    }
  }

  ASTNode *fn_node =
      body ? ast_create_node(AST_FUNCTION_DECLARATION, method->location) : NULL;
  FunctionDeclaration *fn =
      fn_node ? calloc(1, sizeof(FunctionDeclaration)) : NULL;
  if (!fn) {
    for (size_t p = 0; p < count; p++) {
      mettle_free_string(names[p]);
      mettle_free_string(types[p]);
    }
    free(names);
    free(types);
    free(mangled);
    if (body && receiver_is_pointer) {
      ast_destroy_node(body);
    }
    if (fn_node) {
      ast_destroy_node(fn_node);
    }
    mono_report_error(ctx, method->location,
                      "Out of memory lifting a struct method");
    return NULL;
  }

  fn->name = mangled;
  fn->parameter_names = names;
  fn->parameter_types = types;
  fn->parameter_count = count;
  fn->return_type = md->return_type ? mettle_strdup(md->return_type) : NULL;
  fn->body = body;
  fn->is_inline = md->is_inline;
  fn->is_inline_contract = md->is_inline_contract;
  fn->is_noinline = md->is_noinline;
  fn->is_pure = md->is_pure;
  fn->reference_twin = md->reference_twin ? strdup(md->reference_twin) : NULL;
  fn->explain_code = md->explain_code ? strdup(md->explain_code) : NULL;
  fn->explain_text = md->explain_text ? strdup(md->explain_text) : NULL;
  fn->is_noalloc = md->is_noalloc;
  fn->is_swappable = md->is_swappable;
  fn->is_naked = md->is_naked;
  fn->is_interrupt = md->is_interrupt;
  fn->is_explicit = md->is_explicit;
  fn->simd_mode = md->simd_mode;
  if (!receiver_is_pointer) {
    md->body = NULL;
  }
  fn_node->data = fn;
  ast_add_child(fn_node, fn->body);
  return fn_node;
}

static int mono_lift_struct_methods(MonoContext *ctx, Program *prog,
                                    ASTNode *program) {
  MonoNameSet pointer_methods = {0};
  int ok = 1;
  size_t original_count = prog->declaration_count;

  mono_collect_pointer_receiver_methods(program, &pointer_methods);

  for (size_t d = 0; d < original_count; d++) {
    ASTNode *decl = prog->declarations[d];
    if (!decl || decl->type != AST_STRUCT_DECLARATION) {
      continue;
    }
    StructDeclaration *sd = (StructDeclaration *)decl->data;
    if (!sd || !sd->name || sd->method_count == 0) {
      continue;
    }
    if (sd->type_param_count > 0) {
      continue;
    }

    for (size_t m = 0; m < sd->method_count; m++) {
      ASTNode *method = sd->methods[m];
      if (!method || !method->data) {
        continue;
      }
      FunctionDeclaration *md = (FunctionDeclaration *)method->data;
      if (!md || !md->name || !md->body) {
        continue;
      }

      int is_destructor = strcmp(md->name, "drop") == 0;
      int writes_this = mono_method_writes_this(md->body);
      for (int ptr = 1; ptr >= 0; ptr--) {
        ASTNode *fn_node = NULL;
        ASTNode **grown = NULL;

        if (ptr && !is_destructor && !writes_this &&
            !mono_name_set_has(&pointer_methods, md->name)) {
          continue;
        }
        if (!ptr && (is_destructor || writes_this)) {
          continue;
        }

        fn_node = mono_lift_one_method(ctx, sd->name, method, ptr);
        if (!fn_node) {
          ok = 0;
          goto done;
        }

        grown = realloc(prog->declarations,
                        (prog->declaration_count + 1) * sizeof(ASTNode *));
        if (!grown) {
          ast_destroy_node(fn_node);
          mono_report_error(ctx, method->location,
                            "Failed to append a lifted struct method");
          ok = 0;
          goto done;
        }
        prog->declarations = grown;
        prog->declarations[prog->declaration_count++] = fn_node;
        ast_add_child(program, fn_node);
      }
    }
  }

done:
  free(pointer_methods.names);
  return ok;
}

static int mono_request_destructor(MonoContext *ctx, GenericDef *def,
                                   ASTNode *mono_node, size_t index) {
  char name[512];
  GenericDef *destructor = NULL;
  StructDeclaration *sd = (StructDeclaration *)mono_node->data;
  char **type_args = ctx->instances[index].type_args;
  size_t type_arg_count = ctx->instances[index].type_arg_count;
  if (!sd || !def->name) {
    return 1;
  }
  const char *found = mono_method_function(
      ctx, def->name, "drop", MONO_PTR_RECEIVER_SUFFIX,
      def->node->location.filename);
  snprintf(name, sizeof(name), "%s", found ? found : "");
  destructor = find_generic_def(ctx, name);
  if (!destructor || destructor->is_struct ||
      destructor->type_param_count != type_arg_count) {
    return 1;
  }
  sd->drop_function = mangle_name(name, type_args, type_arg_count);
  if (!sd->drop_function) {
    return 0;
  }
  return mono_add_instantiation(ctx, name, type_args, type_arg_count,
                                mono_node->location);
}

static int mono_settle_instance(MonoContext *ctx, ASTNode *node) {
  for (int round = 0; round < 8; round++) {
    size_t before = ctx->generic_method_rewrites;
    int rewritten;
    ctx->generic_method_rewrites = 0;
    ctx->generic_method_pass = 1;
    rewritten = mono_rewrite_trait_method_calls_in_function(ctx, node);
    ctx->generic_method_pass = 0;
    rewritten = rewritten && mono_infer_type_args_in_function(ctx, node);
    if (!rewritten) {
      return 0;
    }
    if (ctx->generic_method_rewrites == 0) {
      ctx->generic_method_rewrites = before;
      return 1;
    }
  }
  return 1;
}

static int mono_emit_instantiation(MonoContext *ctx, Program *prog,
                                   ASTNode *program, size_t index,
                                   int *success) {
  ASTNode *mono_node = NULL;
  GenericDef *def = NULL;
  Instantiation *inst = NULL;
  size_t deps_start = 0;

  if (!ctx || !prog || !program || !success || index >= ctx->instance_count) {
    return 1;
  }

  inst = &ctx->instances[index];
  if (inst->emitted) {
    return 1;
  }

  def = find_generic_def(ctx, inst->generic_name);
  if (!def) {
    return 1;
  }

  if (!validate_instantiation(def, inst, ctx)) {
    *success = 0;
    return 0;
  }

  deps_start = ctx->instance_count;

  {
    SourceLocation saved_site = ctx->emitting_site;
    long saved_index = ctx->emitting_index;
    ctx->emitting_site = inst->user_site;
    ctx->emitting_index = (long)index + 1;
    if (def->is_struct) {
      mono_node = create_monomorphized_struct(def, inst, ctx);
    } else {
      mono_node = create_monomorphized_function(def, inst, ctx);
    }
    ctx->emitting_site = saved_site;
    ctx->emitting_index = saved_index;
  }

  if (!mono_node) {
    return 1;
  }
  if (def->is_struct && !mono_request_destructor(ctx, def, mono_node, index)) {
    *success = 0;
    return 0;
  }

  for (size_t j = deps_start; j < ctx->instance_count; j++) {
    GenericDef *dep_def = find_generic_def(ctx, ctx->instances[j].generic_name);
    if (!dep_def || !dep_def->is_struct || ctx->instances[j].emitted) {
      continue;
    }
    if (!mono_emit_instantiation(ctx, prog, program, j, success)) {
      return 0;
    }
    if (!*success) {
      return 0;
    }
  }

  prog->declarations =
      realloc(prog->declarations,
              (prog->declaration_count + 1) * sizeof(ASTNode *));
  if (!prog->declarations) {
    *success = 0;
    return 0;
  }
  prog->declarations[prog->declaration_count] = mono_node;
  prog->declaration_count++;
  ast_add_child(program, mono_node);

  ctx->instances[index].emitted = 1;
  if (!mono_settle_instance(ctx, mono_node)) {
    *success = 0;
    return 0;
  }
  collect_type_instantiations(mono_node, ctx);
  return 1;
}

typedef struct {
  char **names;
  char **types;
  size_t count;
  size_t cap;
} CCEnv;

static int cc_env_has(const CCEnv *e, const char *name) {
  if (!name)
    return 0;
  for (size_t i = 0; i < e->count; i++)
    if (strcmp(e->names[i], name) == 0)
      return 1;
  return 0;
}

static const char *cc_env_type(const CCEnv *e, const char *name) {
  if (!name)
    return NULL;
  for (size_t i = e->count; i > 0; i--)
    if (strcmp(e->names[i - 1], name) == 0)
      return e->types[i - 1];
  return NULL;
}

static void cc_env_push(CCEnv *e, const char *name, const char *type) {
  if (!name)
    return;
  if (e->count == e->cap) {
    size_t ncap = e->cap ? e->cap * 2 : 8;
    char **gn = realloc(e->names, ncap * sizeof(char *));
    char **gt = realloc(e->types, ncap * sizeof(char *));
    if (!gn || !gt) {
      free(gn);
      free(gt);
      return;
    }
    e->names = gn;
    e->types = gt;
    e->cap = ncap;
  }
  e->names[e->count] = strdup(name);
  e->types[e->count] = type ? strdup(type) : NULL;
  e->count++;
}

static void cc_env_add(CCEnv *e, const char *name, const char *type) {
  if (!cc_env_has(e, name))
    cc_env_push(e, name, type);
}

static void cc_env_truncate(CCEnv *e, size_t count) {
  while (e->count > count) {
    e->count--;
    free(e->names[e->count]);
    free(e->types[e->count]);
  }
}

static void cc_env_free(CCEnv *e) {
  for (size_t i = 0; i < e->count; i++) {
    free(e->names[i]);
    free(e->types[i]);
  }
  free(e->names);
  free(e->types);
  e->names = NULL;
  e->types = NULL;
  e->count = 0;
  e->cap = 0;
}

static void cc_collect_vars(ASTNode *node, CCEnv *env) {
  if (!node || node->type == AST_LAMBDA_EXPRESSION)
    return;
  if (node->type == AST_VAR_DECLARATION) {
    VarDeclaration *vd = (VarDeclaration *)node->data;
    if (vd)
      cc_env_add(env, vd->name,
                 vd->type_name ? vd->type_name : vd->capture_type);
  }
  for (size_t i = 0; i < node->child_count; i++)
    cc_collect_vars(node->children[i], env);
}

static void cc_collect_fn_env(FunctionDeclaration *fd, CCEnv *env) {
  for (size_t i = 0; i < fd->parameter_count; i++)
    cc_env_add(env, fd->parameter_names[i], fd->parameter_types[i]);
  cc_collect_vars(fd->body, env);
}

static void cc_scan_captures(ASTNode *node, const CCEnv *enclosing,
                             const CCEnv *bound, CCEnv *caps) {
  if (!node || node->type == AST_LAMBDA_EXPRESSION)
    return;
  const char *use = NULL;
  if (node->type == AST_IDENTIFIER) {
    Identifier *id = (Identifier *)node->data;
    use = id ? id->name : NULL;
  } else if (node->type == AST_ASSIGNMENT) {
    Assignment *a = (Assignment *)node->data;
    use = a ? a->variable_name : NULL;
  } else if (node->type == AST_FUNCTION_CALL) {
    CallExpression *c = (CallExpression *)node->data;
    use = c ? c->function_name : NULL;
  }
  if (use && !cc_env_has(bound, use) && cc_env_has(enclosing, use))
    cc_env_add(caps, use, cc_env_type(enclosing, use));
  for (size_t i = 0; i < node->child_count; i++)
    cc_scan_captures(node->children[i], enclosing, bound, caps);
}

typedef struct {
  char *data;
  size_t len;
  size_t cap;
} CCBuf;

static void cc_buf_add(CCBuf *b, const char *s) {
  size_t n = strlen(s);
  if (b->len + n + 1 > b->cap) {
    size_t ncap = b->cap ? b->cap * 2 : 256;
    while (ncap < b->len + n + 1)
      ncap *= 2;
    char *grown = realloc(b->data, ncap);
    if (!grown)
      return;
    b->data = grown;
    b->cap = ncap;
  }
  memcpy(b->data + b->len, s, n + 1);
  b->len += n;
}

static void cc_buf_add_num(CCBuf *b, const char *prefix, size_t n) {
  char tmp[32];
  snprintf(tmp, sizeof(tmp), "%s%zu", prefix, n);
  cc_buf_add(b, tmp);
}

static int cc_cap_index(const CCEnv *caps, const char *name) {
  if (!name)
    return -1;
  for (size_t i = 0; i < caps->count; i++)
    if (strcmp(caps->names[i], name) == 0)
      return (int)i;
  return -1;
}

static ASTNode *cc_env_field_access(int idx, SourceLocation loc) {
  char field[32];
  snprintf(field, sizeof(field), "__cap%d", idx);
  ASTNode *env_id = ast_create_identifier("__env", loc);
  return env_id ? ast_create_member_access(env_id, field, loc) : NULL;
}

static void cc_rewrite_captures(ASTNode *node, const CCEnv *caps) {
  if (!node || node->type == AST_LAMBDA_EXPRESSION)
    return;

  if (node->type == AST_IDENTIFIER) {
    Identifier *id = (Identifier *)node->data;
    int idx = id ? cc_cap_index(caps, id->name) : -1;
    if (idx >= 0) {
      char field[32];
      snprintf(field, sizeof(field), "__cap%d", idx);
      ASTNode *env_id = ast_create_identifier("__env", node->location);
      MemberAccess *ma = env_id ? malloc(sizeof(MemberAccess)) : NULL;
      if (ma) {
        ma->object = env_id;
        ma->member = (char *)string_intern(field);
        node->type = AST_MEMBER_ACCESS;
        node->data = ma;
        node->resolved_type = NULL;
        ast_add_child(node, env_id);
      }
    }
    return;
  }

  if (node->type == AST_FUNCTION_CALL) {
    CallExpression *c = (CallExpression *)node->data;
    int idx = (c && !c->object) ? cc_cap_index(caps, c->function_name) : -1;
    if (idx >= 0) {
      ASTNode *member = cc_env_field_access(idx, node->location);
      FuncPtrCall *fp = member ? malloc(sizeof(FuncPtrCall)) : NULL;
      if (fp) {
        fp->function = member;
        fp->arguments = c->arguments;
        fp->argument_count = c->argument_count;
        fp->effect_signature = NULL;
        node->child_count = 0;
        node->type = AST_FUNC_PTR_CALL;
        node->data = fp;
        node->resolved_type = NULL;
        ast_add_child(node, member);
        for (size_t i = 0; i < fp->argument_count; i++)
          if (fp->arguments[i])
            ast_add_child(node, fp->arguments[i]);
      }
    }
  } else if (node->type == AST_ASSIGNMENT) {
    Assignment *a = (Assignment *)node->data;
    if (a && !a->target && a->variable_name) {
      int idx = cc_cap_index(caps, a->variable_name);
      if (idx >= 0) {
        ASTNode *member = cc_env_field_access(idx, node->location);
        if (member) {
          a->target = member;
          a->variable_name = NULL;
          ast_add_child(node, member);
        }
      }
    }
  }

  for (size_t i = 0; i < node->child_count; i++)
    cc_rewrite_captures(node->children[i], caps);
}

static int g_cc_counter;
static int g_closures_continue = 0;
static Program *g_adapt_whole = NULL;
static ASTNode *g_release_program = NULL;

static int cc_append_source(const char *text, ASTNode *program, Program *prog) {
  Lexer *lx = lexer_create(text);
  Parser *ps = lx ? parser_create(lx) : NULL;
  ASTNode *sub = ps ? parser_parse_program(ps) : NULL;
  Program *subp =
      (sub && sub->type == AST_PROGRAM) ? (Program *)sub->data : NULL;
  if (!subp) {
    return 0;
  }
  for (size_t i = 0; i < subp->declaration_count; i++) {
    ASTNode *d = subp->declarations[i];
    ASTNode **grown = realloc(prog->declarations,
                              (prog->declaration_count + 1) * sizeof(ASTNode *));
    if (!grown) {
      return 0;
    }
    prog->declarations = grown;
    prog->declarations[prog->declaration_count++] = d;
    ast_add_child(program, d);
  }
  return 1;
}

static int cc_ensure_release(ASTNode *program, Program *prog) {
  if (g_release_program == program) {
    return 1;
  }
  for (size_t i = 0; i < prog->declaration_count; i++) {
    ASTNode *d = prog->declarations[i];
    FunctionDeclaration *fd = d && d->type == AST_FUNCTION_DECLARATION
                                  ? (FunctionDeclaration *)d->data
                                  : NULL;
    if (fd && fd->name && strcmp(fd->name, "__closure_release") == 0) {
      g_release_program = program;
      return 1;
    }
  }
  if (!cc_append_source(
          "extern fn __closure_free(ptr: rawptr) = \"free\";\n"
          "struct __ClosHead {\n"
          "  __code: rawptr;\n"
          "  __drop: fn(__ClosHead*) -> void;\n"
          "}\n"
          "fn __closure_release(e: __ClosHead*) {\n"
          "  if (e != (__ClosHead*)0) {\n"
          "    var d: fn(__ClosHead*) -> void = e.__drop;\n"
          "    d(e);\n"
          "  }\n"
          "}\n",
          program, prog)) {
    return 0;
  }
  g_release_program = program;
  return 1;
}

static int cc_copy_effects(const FunctionDeclaration *from,
                           FunctionDeclaration *to) {
  return ast_function_set_effects(to, AST_EFFECT_CLAUSE_WITH, from->effects_with,
                                  from->effects_with_count) &&
         ast_function_set_effects(to, AST_EFFECT_CLAUSE_FORBIDS,
                                  from->effects_forbids,
                                  from->effects_forbids_count) &&
         ast_function_set_effects(to, AST_EFFECT_CLAUSE_REQUIRES,
                                  from->effects_requires,
                                  from->effects_requires_count) &&
         ast_function_set_effects(to, AST_EFFECT_CLAUSE_PROVIDES,
                                  from->effects_provides,
                                  from->effects_provides_count);
}

static void cc_add_env_drop(CCBuf *src, const char *drop_name,
                            const char *env_name) {
  cc_buf_add(src, "fn ");
  cc_buf_add(src, drop_name);
  cc_buf_add(src, "(__e: ");
  cc_buf_add(src, env_name);
  cc_buf_add(src, "*) {\n  drop(*__e);\n  __closure_free((rawptr)__e);\n}\n");
}

static CCBuf cc_closure_source(const FunctionDeclaration *fd,
                               const CCEnv *caps, const char *env_name,
                               const char *lam_name, const char *make_name,
                               const char *drop_name);
static void cc_move_lambda_body(ASTNode *lambda, FunctionDeclaration *fd,
                                ASTNode *lifted, CCEnv *caps, int *had_error);

static void cc_emit_capturing(ASTNode *lambda, FunctionDeclaration *fd,
                              CCEnv *caps, ASTNode *program, Program *prog,
                              ErrorReporter *reporter, int *had_error) {
  for (size_t i = 0; i < caps->count; i++) {
    if (!caps->types[i]) {
      char message[256];
      snprintf(message, sizeof(message),
               "cannot capture '%s' in a closure: a closure is built before "
               "types are checked, and its initializer does not state its type "
               "that early; write the type on the variable",
               caps->names[i]);
      if (reporter)
        error_reporter_add_error(reporter, ERROR_SEMANTIC, lambda->location,
                                 message);
      *had_error = 1;
      return;
    }
  }

  if (!cc_ensure_release(program, prog)) {
    if (reporter)
      error_reporter_add_error(reporter, ERROR_SEMANTIC, lambda->location,
                               "internal: failed to synthesize closure");
    *had_error = 1;
    return;
  }

  int id = g_cc_counter++;
  char env_name[32], lam_name[32], make_name[32], drop_name[32];
  snprintf(env_name, sizeof(env_name), "__ClosEnv_%d", id);
  snprintf(lam_name, sizeof(lam_name), "__lam_%d", id);
  snprintf(make_name, sizeof(make_name), "__make_lam_%d", id);
  snprintf(drop_name, sizeof(drop_name), "__drop_lam_%d", id);
  CCBuf src =
      cc_closure_source(fd, caps, env_name, lam_name, make_name, drop_name);

  if (!src.data) {
    *had_error = 1;
    return;
  }

  Lexer *lx = lexer_create(src.data);
  Parser *ps = lx ? parser_create(lx) : NULL;
  ASTNode *sub = ps ? parser_parse_program(ps) : NULL;
  Program *subp = (sub && sub->type == AST_PROGRAM) ? (Program *)sub->data : NULL;
  if (!subp || subp->declaration_count < 3) {
    if (reporter)
      error_reporter_add_error(reporter, ERROR_SEMANTIC, lambda->location,
                               "internal: failed to synthesize closure");
    *had_error = 1;
    free(src.data);
    return;
  }

  cc_move_lambda_body(lambda, fd, subp->declarations[1], caps, had_error);

  for (size_t i = 0; i < subp->declaration_count; i++) {
    ASTNode *d = subp->declarations[i];
    ASTNode **grown =
        realloc(prog->declarations,
                (prog->declaration_count + 1) * sizeof(ASTNode *));
    if (!grown) {
      *had_error = 1;
      break;
    }
    prog->declarations = grown;
    prog->declarations[prog->declaration_count++] = d;
    ast_add_child(program, d);
  }

  fd->name = (char *)string_intern(make_name);
  fd->env_struct_name = (char *)string_intern(env_name);
  fd->captured_count = caps->count;
  fd->captured_names = malloc(caps->count * sizeof(char *));
  fd->captured_types = malloc(caps->count * sizeof(char *));
  for (size_t i = 0; i < caps->count; i++) {
    fd->captured_names[i] = (char *)string_intern(caps->names[i]);
    fd->captured_types[i] = (char *)string_intern(caps->types[i]);
  }

  free(src.data);
}

static CCBuf cc_closure_source(const FunctionDeclaration *fd,
                               const CCEnv *caps, const char *env_name,
                               const char *lam_name, const char *make_name,
                               const char *drop_name) {
  const char *ret = fd->return_type ? fd->return_type : "void";
  CCBuf src = {0};
  cc_buf_add(&src, "struct ");
  cc_buf_add(&src, env_name);
  cc_buf_add(&src, " {\n  __code: fn(");
  cc_buf_add(&src, env_name);
  cc_buf_add(&src, "*");
  for (size_t i = 0; i < fd->parameter_count; i++) {
    cc_buf_add(&src, ", ");
    cc_buf_add(&src, fd->parameter_types[i]);
  }
  cc_buf_add(&src, ") -> ");
  cc_buf_add(&src, ret);
  cc_buf_add(&src, ";\n  __drop: fn(");
  cc_buf_add(&src, env_name);
  cc_buf_add(&src, "*) -> void;\n");
  for (size_t i = 0; i < caps->count; i++) {
    cc_buf_add(&src, "  ");
    cc_buf_add_num(&src, "__cap", i);
    cc_buf_add(&src, ": ");
    cc_buf_add(&src, caps->types[i]);
    cc_buf_add(&src, ";\n");
  }
  cc_buf_add(&src, "}\n");

  cc_buf_add(&src, "fn ");
  cc_buf_add(&src, lam_name);
  cc_buf_add(&src, "(__env: ");
  cc_buf_add(&src, env_name);
  cc_buf_add(&src, "*");
  for (size_t i = 0; i < fd->parameter_count; i++) {
    cc_buf_add(&src, ", ");
    cc_buf_add(&src, fd->parameter_names[i]);
    cc_buf_add(&src, ": ");
    cc_buf_add(&src, fd->parameter_types[i]);
  }
  cc_buf_add(&src, ") -> ");
  cc_buf_add(&src, ret);
  cc_buf_add(&src, " {\n}\n");

  cc_buf_add(&src, "fn ");
  cc_buf_add(&src, make_name);
  cc_buf_add(&src, "(");
  for (size_t i = 0; i < caps->count; i++) {
    cc_buf_add_num(&src, "__arg", i);
    cc_buf_add(&src, ": ");
    cc_buf_add(&src, caps->types[i]);
    if (i + 1 < caps->count)
      cc_buf_add(&src, ", ");
  }
  cc_buf_add(&src, ") -> ");
  cc_buf_add(&src, env_name);
  cc_buf_add(&src, "* {\n  var __e: ");
  cc_buf_add(&src, env_name);
  cc_buf_add(&src, "* = new ");
  cc_buf_add(&src, env_name);
  cc_buf_add(&src, ";\n  __e.__code = &");
  cc_buf_add(&src, lam_name);
  cc_buf_add(&src, ";\n  __e.__drop = &");
  cc_buf_add(&src, drop_name);
  cc_buf_add(&src, ";\n");
  for (size_t i = 0; i < caps->count; i++) {
    cc_buf_add(&src, "  forget(__e.");
    cc_buf_add_num(&src, "__cap", i);
    cc_buf_add(&src, ");\n  __e.");
    cc_buf_add_num(&src, "__cap", i);
    cc_buf_add(&src, " = ");
    cc_buf_add_num(&src, "__arg", i);
    cc_buf_add(&src, ";\n");
  }
  cc_buf_add(&src, "  return __e;\n}\n");
  cc_add_env_drop(&src, drop_name, env_name);
  return src;
}

static void cc_move_lambda_body(ASTNode *lambda, FunctionDeclaration *fd,
                                ASTNode *lifted, CCEnv *caps, int *had_error) {
  ASTNode *body = fd->body;
  fd->body = NULL;
  if (body) {
    for (size_t i = 0; i < lambda->child_count; i++) {
      if (lambda->children[i] == body) {
        for (size_t j = i + 1; j < lambda->child_count; j++)
          lambda->children[j - 1] = lambda->children[j];
        lambda->child_count--;
        break;
      }
    }
  }
  if (lifted && lifted->type == AST_FUNCTION_DECLARATION &&
      !cc_copy_effects(fd, (FunctionDeclaration *)lifted->data)) {
    *had_error = 1;
  }
  if (body && body->type == AST_PROGRAM && lifted &&
      lifted->type == AST_FUNCTION_DECLARATION) {
    FunctionDeclaration *lf = (FunctionDeclaration *)lifted->data;
    Program *lbody = lf->body ? (Program *)lf->body->data : NULL;
    Program *obody = (Program *)body->data;
    if (lbody && obody && obody->declaration_count > 0) {
      ASTNode **merged =
          realloc(lbody->declarations,
                  (lbody->declaration_count + obody->declaration_count) *
                      sizeof(ASTNode *));
      if (merged) {
        lbody->declarations = merged;
        for (size_t i = 0; i < obody->declaration_count; i++) {
          ASTNode *stmt = obody->declarations[i];
          lbody->declarations[lbody->declaration_count++] = stmt;
          ast_add_child(lf->body, stmt);
        }
        obody->declaration_count = 0;
        body->child_count = 0;
        for (size_t i = 0; i < lbody->declaration_count; i++)
          cc_rewrite_captures(lbody->declarations[i], caps);
      }
    }
  }
  if (body)
    ast_destroy_node(body);
}

static const char *g_cc_initializing[64];
static size_t g_cc_initializing_count;

static int cc_is_initializing(const char *name) {
  for (size_t i = 0; name && i < g_cc_initializing_count; i++) {
    if (g_cc_initializing[i] && strcmp(g_cc_initializing[i], name) == 0)
      return 1;
  }
  return 0;
}

static int cc_root_is(const ASTNode *node, const char *name) {
  while (node) {
    if (node->type == AST_IDENTIFIER) {
      const Identifier *id = (const Identifier *)node->data;
      return id && id->name && strcmp(id->name, name) == 0;
    }
    if (node->type == AST_MEMBER_ACCESS) {
      const MemberAccess *member = (const MemberAccess *)node->data;
      node = member ? member->object : NULL;
    } else if (node->type == AST_INDEX_EXPRESSION) {
      const ArrayIndexExpression *index =
          (const ArrayIndexExpression *)node->data;
      node = index ? index->array : NULL;
    } else {
      return 0;
    }
  }
  return 0;
}

static unsigned char cc_capture_uses(const ASTNode *node, const char *name) {
  unsigned char uses = 0;
  if (!node || node->type == AST_LAMBDA_EXPRESSION)
    return 0;
  if (node->type == AST_IDENTIFIER) {
    const Identifier *id = (const Identifier *)node->data;
    if (id && id->name && strcmp(id->name, name) == 0)
      uses |= 1;
  } else if (node->type == AST_ASSIGNMENT && node->data) {
    const Assignment *a = (const Assignment *)node->data;
    if ((a->variable_name && strcmp(a->variable_name, name) == 0) ||
        (a->target && cc_root_is(a->target, name)))
      uses |= 2;
    if (a->compound && (uses & 2))
      uses |= 1;
  }
  for (size_t i = 0; i < node->child_count; i++)
    uses |= cc_capture_uses(node->children[i], name);
  return uses;
}

static void cc_lift_lambda(ASTNode *lambda, ASTNode *program, Program *prog,
                           const CCEnv *enclosing, ErrorReporter *reporter,
                           int *had_error) {
  FunctionDeclaration *fd = (FunctionDeclaration *)lambda->data;
  if (!fd || fd->name)
    return;

  CCEnv bound = {0};
  cc_collect_fn_env(fd, &bound);
  CCEnv caps = {0};
  cc_scan_captures(fd->body, enclosing, &bound, &caps);
  cc_env_free(&bound);

  for (size_t i = 0; i < caps.count; i++) {
    if (cc_is_initializing(caps.names[i])) {
      char message[512];
      snprintf(message, sizeof(message),
               "closure captures '%s' while '%s' is being initialized; a "
               "closure copies what it captures when it is made, and '%s' "
               "has no value yet. For a closure that calls itself, declare a "
               "named function",
               caps.names[i], caps.names[i], caps.names[i]);
      if (reporter)
        error_reporter_add_error(reporter, ERROR_SEMANTIC, lambda->location,
                                 message);
      *had_error = 1;
      cc_env_free(&caps);
      return;
    }
  }

  if (caps.count > 0) {
    unsigned char *uses = malloc(caps.count);
    for (size_t i = 0; uses && i < caps.count; i++)
      uses[i] = cc_capture_uses(fd->body, caps.names[i]);
    cc_emit_capturing(lambda, fd, &caps, program, prog, reporter, had_error);
    if (fd->captured_count == caps.count && !fd->captured_uses) {
      fd->captured_uses = uses;
    } else {
      free(uses);
    }
    cc_env_free(&caps);
    return;
  }
  cc_env_free(&caps);

  char name[32];
  snprintf(name, sizeof(name), "__lam_%d", g_cc_counter++);

  ASTNode *body = fd->body;
  fd->body = NULL;
  if (body) {
    for (size_t i = 0; i < lambda->child_count; i++) {
      if (lambda->children[i] == body) {
        for (size_t j = i + 1; j < lambda->child_count; j++)
          lambda->children[j - 1] = lambda->children[j];
        lambda->child_count--;
        break;
      }
    }
  }

  ASTNode *fn = ast_create_function_declaration(
      name, fd->parameter_names, fd->parameter_types, fd->parameter_count,
      fd->return_type, body, lambda->location);
  if (!fn) {
    *had_error = 1;
    if (body)
      ast_destroy_node(body);
    return;
  }
  if (!cc_copy_effects(fd, (FunctionDeclaration *)fn->data)) {
    *had_error = 1;
  }

  ASTNode **grown =
      realloc(prog->declarations,
              (prog->declaration_count + 1) * sizeof(ASTNode *));
  if (!grown) {
    *had_error = 1;
    ast_destroy_node(fn);
    return;
  }
  prog->declarations = grown;
  prog->declarations[prog->declaration_count++] = fn;
  ast_add_child(program, fn);

  fd->name = (char *)string_intern(name);
}

static void cc_walk(ASTNode *node, CCEnv *enclosing, ASTNode *program,
                    Program *prog, ErrorReporter *reporter, int *had_error) {
  size_t scope;
  if (!node)
    return;
  if (node->type == AST_LAMBDA_EXPRESSION) {
    cc_lift_lambda(node, program, prog, enclosing, reporter, had_error);
    return;
  }
  if (node->type == AST_VAR_DECLARATION && node->data) {
    VarDeclaration *vd = (VarDeclaration *)node->data;
    size_t mark = g_cc_initializing_count;
    cc_env_push(enclosing, vd->name,
                vd->type_name ? vd->type_name : vd->capture_type);
    if (g_cc_initializing_count < 64)
      g_cc_initializing[g_cc_initializing_count++] = vd->name;
    for (size_t i = 0; i < node->child_count; i++)
      cc_walk(node->children[i], enclosing, program, prog, reporter,
              had_error);
    g_cc_initializing_count = mark;
    return;
  }
  if (node->type == AST_MATCH_STATEMENT && node->data) {
    MatchStatement *match = (MatchStatement *)node->data;
    cc_walk(match->expression, enclosing, program, prog, reporter, had_error);
    for (size_t i = 0; i < match->arm_count; i++) {
      size_t arm_scope = enclosing->count;
      cc_env_push(enclosing, match->arms[i].binding_name, NULL);
      cc_walk(match->arms[i].body, enclosing, program, prog, reporter,
              had_error);
      cc_env_truncate(enclosing, arm_scope);
    }
    return;
  }
  scope = enclosing->count;
  if (node->type == AST_COMPTIME_FOR && node->data) {
    cc_env_push(enclosing, ((ComptimeForStatement *)node->data)->binding_name,
                NULL);
  }
  for (size_t i = 0; i < node->child_count; i++)
    cc_walk(node->children[i], enclosing, program, prog, reporter, had_error);
  if (mono_node_opens_scope(node))
    cc_env_truncate(enclosing, scope);
}

static void cc_process_fn(ASTNode *fnnode, ASTNode *program, Program *prog,
                          ErrorReporter *reporter, int *had_error) {
  FunctionDeclaration *fd = (FunctionDeclaration *)fnnode->data;
  if (!fd || !fd->body)
    return;
  CCEnv locals = {0};
  for (size_t i = 0; i < fd->parameter_count; i++)
    cc_env_push(&locals, fd->parameter_names[i], fd->parameter_types[i]);
  cc_walk(fd->body, &locals, program, prog, reporter, had_error);
  cc_env_free(&locals);
}

int closure_convert_program(ASTNode *program, ErrorReporter *reporter) {
  if (!program || program->type != AST_PROGRAM)
    return 1;
  Program *prog = (Program *)program->data;
  if (!prog)
    return 1;

  if (!g_closures_continue) {
    g_cc_counter = 0;
  }
  int had_error = 0;

  for (size_t i = 0; i < prog->declaration_count; i++) {
    ASTNode *decl = prog->declarations[i];
    if (!decl)
      continue;
    if (decl->type == AST_FUNCTION_DECLARATION ||
        decl->type == AST_METHOD_DECLARATION) {
      cc_process_fn(decl, program, prog, reporter, &had_error);
    } else if (decl->type == AST_STRUCT_DECLARATION) {
      StructDeclaration *sd = (StructDeclaration *)decl->data;
      for (size_t m = 0; sd && m < sd->method_count; m++)
        cc_process_fn(sd->methods[m], program, prog, reporter, &had_error);
    } else if (decl->type == AST_IMPL_DECLARATION) {
      ImplDeclaration *id = (ImplDeclaration *)decl->data;
      for (size_t m = 0; id && m < id->method_count; m++)
        cc_process_fn(id->methods[m], program, prog, reporter, &had_error);
    } else if (decl->type == AST_VAR_DECLARATION) {
      VarDeclaration *vd = (VarDeclaration *)decl->data;
      if (vd && vd->initializer) {
        CCEnv empty = {0};
        cc_walk(vd->initializer, &empty, program, prog, reporter, &had_error);
        cc_env_free(&empty);
      }
    }
  }

  return had_error ? 0 : 1;
}

static void cc_detach_child(ASTNode *parent, ASTNode *child) {
  if (!parent || !child)
    return;
  for (size_t i = 0; i < parent->child_count; i++) {
    if (parent->children[i] == child) {
      for (size_t j = i + 1; j < parent->child_count; j++)
        parent->children[j - 1] = parent->children[j];
      parent->child_count--;
      return;
    }
  }
}

typedef struct {
  char **sigs;
  char **ctor_names;
  size_t count;
  size_t cap;
} AdaptCache;

static char *adapt_sig_key(char **param_types, size_t param_count,
                           const char *return_type) {
  CCBuf b = {0};
  for (size_t i = 0; i < param_count; i++) {
    if (i > 0)
      cc_buf_add(&b, ",");
    cc_buf_add(&b, param_types[i]);
  }
  cc_buf_add(&b, "->");
  cc_buf_add(&b, return_type ? return_type : "void");
  return b.data;
}

static const char *adapt_cache_find(const AdaptCache *c, const char *sig) {
  for (size_t i = 0; i < c->count; i++)
    if (strcmp(c->sigs[i], sig) == 0)
      return c->ctor_names[i];
  return NULL;
}

static void adapt_cache_add(AdaptCache *c, const char *sig,
                            const char *ctor_name) {
  if (c->count == c->cap) {
    size_t ncap = c->cap ? c->cap * 2 : 8;
    char **gs = realloc(c->sigs, ncap * sizeof(char *));
    char **gc = realloc(c->ctor_names, ncap * sizeof(char *));
    if (!gs || !gc) {
      free(gs);
      free(gc);
      return;
    }
    c->sigs = gs;
    c->ctor_names = gc;
    c->cap = ncap;
  }
  c->sigs[c->count] = strdup(sig);
  c->ctor_names[c->count] = strdup(ctor_name);
  c->count++;
}

static void adapt_cache_free(AdaptCache *c) {
  for (size_t i = 0; i < c->count; i++) {
    free(c->sigs[i]);
    free(c->ctor_names[i]);
  }
  free(c->sigs);
  free(c->ctor_names);
}

static int g_adapt_counter;

typedef struct {
  size_t *buckets;
  size_t bucket_count;
} AdaptFnIndex;

static AdaptFnIndex g_adapt_fn_index;

static void adapt_fn_index_build(ASTNode **top_decls, size_t top_count) {
  size_t nb = 64;
  while (nb < top_count * 2) {
    nb *= 2;
  }
  g_adapt_fn_index.buckets = calloc(nb, sizeof(size_t));
  g_adapt_fn_index.bucket_count = g_adapt_fn_index.buckets ? nb : 0;
  if (!g_adapt_fn_index.bucket_count) {
    return;
  }
  for (size_t i = 0; i < top_count; i++) {
    FunctionDeclaration *fd = (FunctionDeclaration *)top_decls[i]->data;
    if (!fd || !fd->name) {
      continue;
    }
    size_t b = mettle_fnv1a_hash(fd->name) & (nb - 1);
    while (g_adapt_fn_index.buckets[b]) {
      b = (b + 1) & (nb - 1);
    }
    g_adapt_fn_index.buckets[b] = i + 1;
  }
}

static void adapt_fn_index_free(void) {
  free(g_adapt_fn_index.buckets);
  g_adapt_fn_index.buckets = NULL;
  g_adapt_fn_index.bucket_count = 0;
}

static FunctionDeclaration *adapt_fn_index_find(ASTNode **top_decls,
                                                size_t top_count,
                                                const char *name,
                                                long long want_arity) {
  if (!g_adapt_fn_index.bucket_count) {
    for (size_t i = 0; i < top_count; i++) {
      FunctionDeclaration *fd = (FunctionDeclaration *)top_decls[i]->data;
      if (fd && fd->name && strcmp(fd->name, name) == 0 &&
          (want_arity < 0 || (long long)fd->parameter_count == want_arity)) {
        return fd;
      }
    }
    return NULL;
  }
  size_t nb = g_adapt_fn_index.bucket_count;
  size_t b = mettle_fnv1a_hash(name) & (nb - 1);
  while (g_adapt_fn_index.buckets[b]) {
    FunctionDeclaration *fd =
        (FunctionDeclaration *)top_decls[g_adapt_fn_index.buckets[b] - 1]->data;
    if (fd && fd->name && strcmp(fd->name, name) == 0 &&
        (want_arity < 0 || (long long)fd->parameter_count == want_arity)) {
      return fd;
    }
    b = (b + 1) & (nb - 1);
  }
  return NULL;
}

static const char *adapt_emit_adapter(char **param_types, size_t param_count,
                                      const char *return_type,
                                      ASTNode *program, Program *prog,
                                      int *had_error) {
  if (!cc_ensure_release(program, prog)) {
    *had_error = 1;
    return NULL;
  }
  int id = g_adapt_counter++;
  char struct_name[32], thunk_name[32], make_name[32], drop_name[32];
  snprintf(struct_name, sizeof(struct_name), "__Adapt_%d", id);
  snprintf(thunk_name, sizeof(thunk_name), "__athunk_%d", id);
  snprintf(make_name, sizeof(make_name), "__amake_%d", id);
  snprintf(drop_name, sizeof(drop_name), "__adrop_%d", id);
  const char *ret = return_type ? return_type : "void";

  CCBuf src = {0};
  cc_buf_add(&src, "struct ");
  cc_buf_add(&src, struct_name);
  cc_buf_add(&src, " {\n  __code: fn(");
  cc_buf_add(&src, struct_name);
  cc_buf_add(&src, "*");
  for (size_t i = 0; i < param_count; i++) {
    cc_buf_add(&src, ", ");
    cc_buf_add(&src, param_types[i]);
  }
  cc_buf_add(&src, ") -> ");
  cc_buf_add(&src, ret);
  cc_buf_add(&src, ";\n  __drop: fn(");
  cc_buf_add(&src, struct_name);
  cc_buf_add(&src, "*) -> void;\n  __real: fn(");
  for (size_t i = 0; i < param_count; i++) {
    if (i > 0)
      cc_buf_add(&src, ", ");
    cc_buf_add(&src, param_types[i]);
  }
  cc_buf_add(&src, ") -> ");
  cc_buf_add(&src, ret);
  cc_buf_add(&src, ";\n}\n");

  cc_buf_add(&src, "fn ");
  cc_buf_add(&src, thunk_name);
  cc_buf_add(&src, "(__env: ");
  cc_buf_add(&src, struct_name);
  cc_buf_add(&src, "*");
  for (size_t i = 0; i < param_count; i++) {
    cc_buf_add(&src, ", ");
    cc_buf_add_num(&src, "p", i);
    cc_buf_add(&src, ": ");
    cc_buf_add(&src, param_types[i]);
  }
  cc_buf_add(&src, ") -> ");
  cc_buf_add(&src, ret);
  cc_buf_add(&src, " {\n  ");
  cc_buf_add(&src, strcmp(ret, "void") == 0 ? "" : "return ");
  cc_buf_add(&src, "__env.__real(");
  for (size_t i = 0; i < param_count; i++) {
    if (i > 0)
      cc_buf_add(&src, ", ");
    cc_buf_add_num(&src, "p", i);
  }
  cc_buf_add(&src, ");\n}\n");

  cc_buf_add(&src, "fn ");
  cc_buf_add(&src, make_name);
  cc_buf_add(&src, "(__real: fn(");
  for (size_t i = 0; i < param_count; i++) {
    if (i > 0)
      cc_buf_add(&src, ", ");
    cc_buf_add(&src, param_types[i]);
  }
  cc_buf_add(&src, ") -> ");
  cc_buf_add(&src, ret);
  cc_buf_add(&src, ") -> ");
  cc_buf_add(&src, struct_name);
  cc_buf_add(&src, "* {\n  var __e: ");
  cc_buf_add(&src, struct_name);
  cc_buf_add(&src, "* = new ");
  cc_buf_add(&src, struct_name);
  cc_buf_add(&src, ";\n  __e.__code = &");
  cc_buf_add(&src, thunk_name);
  cc_buf_add(&src, ";\n  __e.__drop = &");
  cc_buf_add(&src, drop_name);
  cc_buf_add(&src, ";\n  __e.__real = __real;\n  return __e;\n}\n");
  cc_add_env_drop(&src, drop_name, struct_name);

  if (!src.data) {
    *had_error = 1;
    return NULL;
  }

  Lexer *lx = lexer_create(src.data);
  Parser *ps = lx ? parser_create(lx) : NULL;
  ASTNode *sub = ps ? parser_parse_program(ps) : NULL;
  Program *subp = (sub && sub->type == AST_PROGRAM) ? (Program *)sub->data : NULL;
  free(src.data);
  if (!subp || subp->declaration_count < 3) {
    *had_error = 1;
    return NULL;
  }

  for (size_t i = 0; i < subp->declaration_count; i++) {
    ASTNode *d = subp->declarations[i];
    ASTNode **grown =
        realloc(prog->declarations,
                (prog->declaration_count + 1) * sizeof(ASTNode *));
    if (!grown) {
      *had_error = 1;
      break;
    }
    prog->declarations = grown;
    prog->declarations[prog->declaration_count++] = d;
    ast_add_child(program, d);
  }

  return string_intern(make_name);
}

static const char *adapt_get_or_create(char **param_types, size_t param_count,
                                       const char *return_type,
                                       AdaptCache *cache, ASTNode *program,
                                       Program *prog, int *had_error) {
  char *sig = adapt_sig_key(param_types, param_count, return_type);
  if (!sig) {
    *had_error = 1;
    return NULL;
  }
  const char *existing = adapt_cache_find(cache, sig);
  if (existing) {
    free(sig);
    return existing;
  }
  const char *ctor =
      adapt_emit_adapter(param_types, param_count, return_type, program, prog,
                        had_error);
  if (ctor) {
    adapt_cache_add(cache, sig, ctor);
  }
  free(sig);
  return ctor;
}

static int adapt_type_is_closure_string(const char *s) {
  return s && strlen(s) >= 4 && strncmp(s, "Fn(", 3) == 0;
}

static int adapt_thin_signature(ASTNode *expr, ASTNode **top_decls,
                                size_t top_count, char ***out_param_types,
                                size_t *out_param_count,
                                char **out_return_type) {
  if (!expr)
    return 0;
  if (expr->type == AST_UNARY_EXPRESSION) {
    UnaryExpression *un = (UnaryExpression *)expr->data;
    if (!un || !un->operator || strcmp(un->operator, "&") != 0 || !un->operand ||
        un->operand->type != AST_IDENTIFIER) {
      return 0;
    }
    Identifier *id = (Identifier *)un->operand->data;
    if (!id || !id->name)
      return 0;
    FunctionDeclaration *fd =
        adapt_fn_index_find(top_decls, top_count, id->name, -1);
    if (fd) {
      *out_param_types = fd->parameter_types;
      *out_param_count = fd->parameter_count;
      *out_return_type = fd->return_type;
      return 1;
    }
    return 0;
  }
  if (expr->type == AST_LAMBDA_EXPRESSION) {
    FunctionDeclaration *fd = (FunctionDeclaration *)expr->data;
    if (!fd || fd->captured_count > 0)
      return 0;
    *out_param_types = fd->parameter_types;
    *out_param_count = fd->parameter_count;
    *out_return_type = fd->return_type;
    return 1;
  }
  return 0;
}

static int adapt_value_signature(ASTNode *expr, ASTNode **top_decls,
                                 size_t top_count, Program *prog,
                                 char ***out_param_types,
                                 size_t *out_param_count,
                                 char **out_return_type);

static void adapt_wrap_if_needed(ASTNode **slot, ASTNode *owner,
                                 const char *dest_type_str,
                                 ASTNode **top_decls, size_t top_count,
                                 AdaptCache *cache, ASTNode *program,
                                 Program *prog, int *had_error) {
  if (!slot || !*slot || !owner || !adapt_type_is_closure_string(dest_type_str))
    return;
  char **param_types = NULL;
  size_t param_count = 0;
  char *return_type = NULL;
  char **owned_types = NULL;
  if (!adapt_thin_signature(*slot, top_decls, top_count, &param_types,
                            &param_count, &return_type)) {
    if (!adapt_value_signature(*slot, top_decls, top_count, prog, &owned_types,
                               &param_count, &return_type)) {
      return;
    }
    param_types = owned_types;
  }
  const char *ctor = adapt_get_or_create(param_types, param_count, return_type,
                                        cache, program, prog, had_error);
  if (!ctor) {
    free(owned_types);
    *had_error = 1;
    return;
  }
  ASTNode *inner = *slot;
  ASTNode *wrapper = ast_create_closure_adapt(inner, ctor, param_types,
                                              param_count, return_type,
                                              inner->location);
  free(owned_types);
  if (!wrapper) {
    *had_error = 1;
    return;
  }
  cc_detach_child(owner, inner);
  ast_add_child(owner, wrapper);
  *slot = wrapper;
}

typedef struct {
  const char *name;
  const char *type_name;
} AdaptLocalType;

typedef struct {
  AdaptLocalType *items;
  size_t count;
  size_t capacity;
} AdaptLocals;

static void adapt_locals_add(AdaptLocals *locals, const char *name,
                             const char *type_name) {
  if (!name || !type_name) {
    return;
  }
  if (locals->count == locals->capacity) {
    size_t grown = locals->capacity ? locals->capacity * 2 : 8;
    AdaptLocalType *items = (AdaptLocalType *)realloc(
        locals->items, grown * sizeof(AdaptLocalType));
    if (!items) {
      return;
    }
    locals->items = items;
    locals->capacity = grown;
  }
  locals->items[locals->count].name = name;
  locals->items[locals->count].type_name = type_name;
  locals->count++;
}

static void adapt_locals_collect(ASTNode *node, AdaptLocals *locals) {
  if (!node) {
    return;
  }
  if (node->type == AST_VAR_DECLARATION) {
    VarDeclaration *vd = (VarDeclaration *)node->data;
    if (vd) {
      adapt_locals_add(locals, vd->name, vd->type_name);
    }
  }
  for (size_t i = 0; i < node->child_count; i++) {
    adapt_locals_collect(node->children[i], locals);
  }
}

static const char *adapt_fn_type_param(const char *type, size_t index) {
  const char *p = NULL;
  const char *start = NULL;
  size_t at = 0;
  int depth = 0;
  if (!type || (strncmp(type, "Fn(", 3) != 0 && strncmp(type, "fn(", 3) != 0)) {
    return NULL;
  }
  start = type + 3;
  for (p = start; *p; p++) {
    int closing = depth == 0 && *p == ')';
    if ((*p == ',' && depth == 0) || closing) {
      if (at == index) {
        while (start < p && *start == ' ') {
          start++;
        }
        return p > start ? string_intern_n(start, (size_t)(p - start)) : NULL;
      }
      if (closing) {
        return NULL;
      }
      at++;
      start = p + 1;
      continue;
    }
    depth += mono_nesting_step(type, p);
  }
  return NULL;
}

static const char *adapt_local_type(const AdaptLocals *locals,
                                    const char *name) {
  if (!locals || !name) {
    return NULL;
  }
  for (size_t i = locals->count; i-- > 0;) {
    if (locals->items[i].name && strcmp(locals->items[i].name, name) == 0) {
      return locals->items[i].type_name;
    }
  }
  return NULL;
}

static size_t mono_base_type_length(const char *type_str);

static size_t mono_split_type_args(const char *type, char **args, size_t max) {
  const char *open = type ? strchr(type, '<') : NULL;
  size_t length = type ? strlen(type) : 0;
  size_t count = 0;
  int depth = 0;
  const char *start = open ? open + 1 : NULL;
  if (!open || type[length - 1] != '>') {
    return 0;
  }
  for (const char *p = open + 1; p < type + length && count < max; p++) {
    depth += mono_nesting_step(type, p);
    if ((*p == ',' && depth == 0) || depth < 0) {
      while (*start == ' ') {
        start++;
      }
      args[count++] = (char *)string_intern_n(start, (size_t)(p - start));
      start = p + 1;
    }
  }
  return count;
}

static const char *mono_apply_type_args(const char *text, const char *instance,
                                        char **params, size_t param_count) {
  char *args[8];
  char *written = NULL;
  const char *result = NULL;
  if (!text || param_count == 0 ||
      mono_split_type_args(instance, args, 8) != param_count) {
    return text;
  }
  written = mono_substitute_written(text, params, args, param_count);
  result = written ? string_intern(written) : text;
  free(written);
  return result;
}

static const char *adapt_field_type(Program *prog, const char *struct_type,
                                    const char *field) {
  size_t base_length;
  const char *instance = NULL;
  const char *open = NULL;
  if (!prog || !struct_type || !field) {
    return NULL;
  }
  base_length = mono_base_type_length(struct_type);
  instance = string_intern_n(struct_type, base_length);
  open = strchr(instance, '<');
  if (open) {
    base_length = (size_t)(open - instance);
  }
  for (size_t i = 0; i < prog->declaration_count; i++) {
    ASTNode *decl = prog->declarations[i];
    StructDeclaration *sd = NULL;
    if (!decl || decl->type != AST_STRUCT_DECLARATION) {
      continue;
    }
    sd = (StructDeclaration *)decl->data;
    if (!sd || !sd->name || strlen(sd->name) != base_length ||
        strncmp(sd->name, struct_type, base_length) != 0) {
      continue;
    }
    for (size_t f = 0; f < sd->field_count; f++) {
      if (sd->field_names[f] && strcmp(sd->field_names[f], field) == 0) {
        return mono_apply_type_args(sd->field_types[f], instance,
                                    sd->type_params, sd->type_param_count);
      }
    }
    return NULL;
  }
  return NULL;
}

static const char *adapt_ungroup(const char *type, size_t length) {
  int depth = 0;
  if (length < 2 || type[0] != '(' || type[length - 1] != ')') {
    return string_intern_n(type, length);
  }
  for (size_t i = 0; i < length; i++) {
    depth += type[i] == '(' ? 1 : type[i] == ')' ? -1 : 0;
    if (depth == 0 && i + 1 < length) {
      return string_intern_n(type, length);
    }
  }
  return string_intern_n(type + 1, length - 2);
}

static const char *adapt_element_type(const char *type, int deref) {
  size_t length = type ? strlen(type) : 0;
  if (length == 0) {
    return NULL;
  }
  if (type[length - 1] == '*') {
    return adapt_ungroup(type, length - 1);
  }
  if (deref || type[length - 1] != ']') {
    return NULL;
  }
  for (size_t i = length; i-- > 0;) {
    if (type[i] == '[') {
      return i > 0 ? adapt_ungroup(type, i) : NULL;
    }
  }
  return NULL;
}

static const char *adapt_expression_type(ASTNode *node,
                                         const AdaptLocals *locals,
                                         Program *prog) {
  if (!node) {
    return NULL;
  }
  switch (node->type) {
  case AST_IDENTIFIER: {
    Identifier *id = (Identifier *)node->data;
    return id ? adapt_local_type(locals, id->name) : NULL;
  }
  case AST_INDEX_EXPRESSION: {
    ArrayIndexExpression *index = (ArrayIndexExpression *)node->data;
    return index ? adapt_element_type(
                       adapt_expression_type(index->array, locals, prog), 0)
                 : NULL;
  }
  case AST_UNARY_EXPRESSION: {
    UnaryExpression *unary = (UnaryExpression *)node->data;
    if (unary && unary->operator&& strcmp(unary->operator, "*") == 0) {
      return adapt_element_type(
          adapt_expression_type(unary->operand, locals, prog), 1);
    }
    return NULL;
  }
  case AST_MEMBER_ACCESS: {
    MemberAccess *member = (MemberAccess *)node->data;
    if (!member || !member->member) {
      return NULL;
    }
    return adapt_field_type(
        prog, adapt_expression_type(member->object, locals, prog),
        member->member);
  }
  default:
    return NULL;
  }
}

static const char *adapt_assignment_target_type(const Assignment *assign,
                                                const AdaptLocals *locals,
                                                Program *prog) {
  if (!assign) {
    return NULL;
  }
  if (!assign->target) {
    return adapt_local_type(locals, assign->variable_name);
  }
  return adapt_expression_type(assign->target, locals, prog);
}

static void adapt_wrap_value(ASTNode **slot, ASTNode *owner,
                             const char *dest_type_str, ASTNode **top_decls,
                             size_t top_count, AdaptCache *cache,
                             ASTNode *program, Program *prog, int *had_error);

static void adapt_wrap_yields(ASTNode *node, int scope_id,
                              const char *dest_type_str, ASTNode **top_decls,
                              size_t top_count, AdaptCache *cache,
                              ASTNode *program, Program *prog, int *had_error) {
  if (!node || node->type == AST_LAMBDA_EXPRESSION) {
    return;
  }
  if (node->type == AST_YIELD_STATEMENT && node->data) {
    YieldStatement *yield = (YieldStatement *)node->data;
    if (yield->scope_id == scope_id && yield->value) {
      adapt_wrap_value(&yield->value, node, dest_type_str, top_decls, top_count,
                       cache, program, prog, had_error);
      return;
    }
  }
  for (size_t i = 0; i < node->child_count; i++) {
    adapt_wrap_yields(node->children[i], scope_id, dest_type_str, top_decls,
                      top_count, cache, program, prog, had_error);
  }
}

static void adapt_wrap_value(ASTNode **slot, ASTNode *owner,
                             const char *dest_type_str, ASTNode **top_decls,
                             size_t top_count, AdaptCache *cache,
                             ASTNode *program, Program *prog, int *had_error) {
  if (slot && *slot && (*slot)->type == AST_VALUE_SCOPE && (*slot)->data) {
    ValueScope *scope = (ValueScope *)(*slot)->data;
    adapt_wrap_yields(scope->body, scope->scope_id, dest_type_str, top_decls,
                      top_count, cache, program, prog, had_error);
    return;
  }
  adapt_wrap_if_needed(slot, owner, dest_type_str, top_decls, top_count, cache,
                       program, prog, had_error);
}

static const char *adapt_call_result_type(CallExpression *maker,
                                          ASTNode **top_decls, size_t top_count,
                                          const AdaptLocals *locals,
                                          Program *prog) {
  FunctionDeclaration *made = NULL;
  const char *receiver = NULL;
  char method[256];
  size_t length = 0;
  if (!maker || !maker->function_name) {
    return NULL;
  }
  if (!maker->object) {
    made = adapt_fn_index_find(top_decls, top_count, maker->function_name,
                               (long long)maker->argument_count);
    return made ? made->return_type : NULL;
  }
  receiver = adapt_expression_type(maker->object, locals, prog);
  if (!receiver) {
    return NULL;
  }
  length = strlen(receiver);
  while (length > 0 && receiver[length - 1] == '*') {
    length--;
  }
  snprintf(method, sizeof(method), "%.*s_%s", (int)length, receiver,
           maker->function_name);
  made = adapt_fn_index_find(top_decls, top_count, method,
                             (long long)maker->argument_count + 1);
  if (!made) {
    snprintf(method, sizeof(method), "%.*s_%s__ptr", (int)length, receiver,
             maker->function_name);
    made = adapt_fn_index_find(top_decls, top_count, method,
                               (long long)maker->argument_count + 1);
  }
  return made ? made->return_type : NULL;
}

static const AdaptLocals *g_adapt_locals;

static const char *adapt_global_type(Program *prog, const char *name) {
  for (size_t i = 0; prog && name && i < prog->declaration_count; i++) {
    const ASTNode *decl = prog->declarations[i];
    const VarDeclaration *vd = decl && decl->type == AST_VAR_DECLARATION
                                   ? (const VarDeclaration *)decl->data
                                   : NULL;
    if (vd && vd->name && vd->type_name && strcmp(vd->name, name) == 0) {
      return vd->type_name;
    }
  }
  return NULL;
}

static const char *adapt_fn_type_result(const char *type) {
  int depth = 0;
  if (!type || strncmp(type, "fn(", 3) != 0) {
    return NULL;
  }
  for (const char *p = type + 2; *p; p++) {
    depth += mono_nesting_step(type, p);
    if (depth == 0 && *p == ')') {
      p++;
      while (*p == ' ') {
        p++;
      }
      if (strncmp(p, "->", 2) != 0) {
        return string_intern("void");
      }
      p += 2;
      while (*p == ' ') {
        p++;
      }
      return *p ? string_intern(p) : NULL;
    }
  }
  return NULL;
}

static int adapt_value_signature(ASTNode *expr, ASTNode **top_decls,
                                 size_t top_count, Program *prog,
                                 char ***out_param_types,
                                 size_t *out_param_count,
                                 char **out_return_type) {
  const char *type = adapt_expression_type(expr, g_adapt_locals, prog);
  size_t count = 0;
  char **params = NULL;
  if (!type && expr && expr->type == AST_IDENTIFIER && expr->data) {
    type = adapt_global_type(prog, ((Identifier *)expr->data)->name);
  }
  if (!type && expr && expr->type == AST_FUNCTION_CALL && expr->data) {
    type = adapt_call_result_type((CallExpression *)expr->data, top_decls,
                                  top_count, g_adapt_locals, prog);
  }
  if (!type || strncmp(type, "fn(", 3) != 0) {
    return 0;
  }
  while (adapt_fn_type_param(type, count)) {
    count++;
  }
  params = malloc((count ? count : 1) * sizeof(char *));
  if (!params) {
    return 0;
  }
  for (size_t i = 0; i < count; i++) {
    params[i] = (char *)adapt_fn_type_param(type, i);
  }
  *out_param_types = params;
  *out_param_count = count;
  *out_return_type = (char *)adapt_fn_type_result(type);
  return 1;
}

static void adapt_wrap_arguments(ASTNode **arguments, size_t count,
                                 ASTNode *owner, FunctionDeclaration *fd,
                                 const char *callee, ASTNode **top_decls,
                                 size_t top_count, AdaptCache *cache,
                                 ASTNode *program, Program *prog,
                                 int *had_error) {
  for (size_t a = 0; a < count && (fd || callee); a++) {
    const char *expected = fd ? fd->parameter_types[a] : adapt_fn_type_param(callee, a);
    if (expected) {
      adapt_wrap_value(&arguments[a], owner, expected, top_decls, top_count,
                       cache, program, prog, had_error);
    }
  }
}

static void adapt_walk(ASTNode *node, const char *current_return_type,
                       ASTNode **top_decls, size_t top_count,
                       AdaptCache *cache, ASTNode *program, Program *prog,
                       int *had_error, const AdaptLocals *locals) {
  if (!node || node->type == AST_LAMBDA_EXPRESSION ||
      node->type == AST_CLOSURE_ADAPT_EXPRESSION)
    return;

  if (node->type == AST_VAR_DECLARATION) {
    VarDeclaration *vd = (VarDeclaration *)node->data;
    if (vd && vd->initializer) {
      adapt_wrap_value(&vd->initializer, node, vd->type_name, top_decls,
                       top_count, cache, program, prog, had_error);
    }
  } else if (node->type == AST_RETURN_STATEMENT) {
    ReturnStatement *rs = (ReturnStatement *)node->data;
    if (rs && rs->value) {
      adapt_wrap_value(&rs->value, node, current_return_type, top_decls,
                       top_count, cache, program, prog, had_error);
      if (rs->values && rs->value_count > 0) {
        rs->values[0] = rs->value;
      }
    }
  } else if (node->type == AST_ASSIGNMENT) {
    Assignment *assign = (Assignment *)node->data;
    if (assign && assign->value) {
      adapt_wrap_value(&assign->value, node,
                       adapt_assignment_target_type(assign, locals, prog),
                       top_decls, top_count, cache, program, prog, had_error);
    }
  } else if (node->type == AST_FUNC_PTR_CALL) {
    FuncPtrCall *fp_call = (FuncPtrCall *)node->data;
    const char *callee = fp_call ? adapt_expression_type(fp_call->function, locals, prog) : NULL;
    if (!callee && fp_call && fp_call->function &&
        fp_call->function->type == AST_FUNCTION_CALL) {
      callee = adapt_call_result_type((CallExpression *)fp_call->function->data,
                                      top_decls, top_count, locals, prog);
    }
    if (fp_call) {
      adapt_wrap_arguments(fp_call->arguments, fp_call->argument_count, node,
                           NULL, callee, top_decls, top_count, cache, program,
                           prog, had_error);
    }
  } else if (node->type == AST_FUNCTION_CALL) {
    CallExpression *call = (CallExpression *)node->data;
    FunctionDeclaration *fd =
        call && !call->object && call->function_name
            ? adapt_fn_index_find(top_decls, top_count, call->function_name,
                                  (long long)call->argument_count)
            : NULL;
    const char *callee = NULL;
    if (call && call->object && call->function_name) {
      callee = adapt_field_type(prog, adapt_expression_type(call->object, locals, prog), call->function_name);
    } else if (call && !fd && call->function_name) {
      callee = adapt_local_type(locals, call->function_name);
    }
    if (call) {
      adapt_wrap_arguments(call->arguments, call->argument_count, node, fd,
                           callee, top_decls, top_count, cache, program, prog,
                           had_error);
    }
  }

  for (size_t i = 0; i < node->child_count; i++)
    adapt_walk(node->children[i], current_return_type, top_decls, top_count,
              cache, program, prog, had_error, locals);
}

static void adapt_process_fn(ASTNode *fnnode, ASTNode **top_decls,
                             size_t top_count, AdaptCache *cache,
                             ASTNode *program, Program *prog, int *had_error) {
  FunctionDeclaration *fd = (FunctionDeclaration *)fnnode->data;
  AdaptLocals locals = {0};
  if (!fd || !fd->body)
    return;
  for (size_t i = 0; i < fd->parameter_count; i++) {
    adapt_locals_add(&locals, fd->parameter_names ? fd->parameter_names[i] : NULL,
                     fd->parameter_types[i]);
  }
  adapt_locals_collect(fd->body, &locals);
  g_adapt_locals = &locals;
  adapt_walk(fd->body, fd->return_type, top_decls, top_count, cache, program,
            prog, had_error, &locals);
  g_adapt_locals = NULL;
  free(locals.items);
}

static int c_abi_type_is_aggregate(const char *type) {
  static const char *const scalars[] = {
      "void",    "int8",    "int16",   "int32",    "int64",  "uint8",
      "uint16",  "uint32",  "uint64",  "float16",  "bfloat16", "float32",
      "float64", "bool",    "char",    "cstring",  "rawptr",
  };
  size_t length = type ? strlen(type) : 0;
  if (length == 0 || type[length - 1] == '*' || strncmp(type, "fn(", 3) == 0 ||
      strncmp(type, "Fn(", 3) == 0) {
    return 0;
  }
  for (size_t i = 0; i < sizeof(scalars) / sizeof(scalars[0]); i++) {
    if (strcmp(type, scalars[i]) == 0) {
      return 0;
    }
  }
  return 1;
}

static int c_abi_function_needs_thunk(const FunctionDeclaration *fd) {
  if (!fd || fd->is_kernel || !(fd->is_exported || fd->is_extern || !fd->body) ||
      fd->return_type_count > 1) {
    return 0;
  }
  if (c_abi_type_is_aggregate(fd->return_type)) {
    return 1;
  }
  for (size_t i = 0; i < fd->parameter_count; i++) {
    if (c_abi_type_is_aggregate(fd->parameter_types[i])) {
      return 1;
    }
  }
  return 0;
}

static const char *c_abi_thunk_for(const FunctionDeclaration *fd,
                                   ASTNode *program, Program *prog,
                                   int *had_error) {
  char name[512];
  CCBuf src = {0};
  const char *ret = fd->return_type ? fd->return_type : "void";
  snprintf(name, sizeof(name), "__cabi_thunk_%s", fd->name);
  for (size_t i = 0; i < prog->declaration_count; i++) {
    ASTNode *d = prog->declarations[i];
    if (d && d->type == AST_FUNCTION_DECLARATION && d->data &&
        strcmp(((FunctionDeclaration *)d->data)->name, name) == 0) {
      return ((FunctionDeclaration *)d->data)->name;
    }
  }
  cc_buf_add(&src, "fn ");
  cc_buf_add(&src, name);
  cc_buf_add(&src, "(");
  for (size_t i = 0; i < fd->parameter_count; i++) {
    if (i > 0) {
      cc_buf_add(&src, ", ");
    }
    cc_buf_add_num(&src, "p", i);
    cc_buf_add(&src, ": ");
    cc_buf_add(&src, fd->parameter_types[i]);
  }
  cc_buf_add(&src, ") -> ");
  cc_buf_add(&src, ret);
  cc_buf_add(&src, " {\n  ");
  cc_buf_add(&src, strcmp(ret, "void") == 0 ? "" : "return ");
  cc_buf_add(&src, fd->name);
  cc_buf_add(&src, "(");
  for (size_t i = 0; i < fd->parameter_count; i++) {
    if (i > 0) {
      cc_buf_add(&src, ", ");
    }
    cc_buf_add_num(&src, "p", i);
  }
  cc_buf_add(&src, ");\n}\n");
  if (!src.data) {
    *had_error = 1;
    return NULL;
  }

  Lexer *lx = lexer_create(src.data);
  Parser *ps = lx ? parser_create(lx) : NULL;
  ASTNode *sub = ps ? parser_parse_program(ps) : NULL;
  Program *subp = (sub && sub->type == AST_PROGRAM) ? (Program *)sub->data : NULL;
  free(src.data);
  if (!subp || subp->declaration_count != 1) {
    *had_error = 1;
    return NULL;
  }
  ASTNode *d = subp->declarations[0];
  ASTNode **grown = realloc(prog->declarations,
                            (prog->declaration_count + 1) * sizeof(ASTNode *));
  if (!grown) {
    *had_error = 1;
    return NULL;
  }
  d->location = program->location;
  prog->declarations = grown;
  prog->declarations[prog->declaration_count++] = d;
  ast_add_child(program, d);
  return ((FunctionDeclaration *)d->data)->name;
}

static int c_abi_name_is_local(const AdaptLocals *locals,
                               const FunctionDeclaration *fn, const char *name) {
  for (size_t i = 0; locals && i < locals->count; i++) {
    if (strcmp(locals->items[i].name, name) == 0) {
      return 1;
    }
  }
  for (size_t i = 0; fn && i < fn->parameter_count; i++) {
    if (fn->parameter_names[i] && strcmp(fn->parameter_names[i], name) == 0) {
      return 1;
    }
  }
  return 0;
}

static Identifier *c_abi_taken_function(ASTNode *node) {
  if (node && node->type == AST_IDENTIFIER) {
    return (Identifier *)node->data;
  }
  if (node && node->type == AST_UNARY_EXPRESSION && node->data) {
    UnaryExpression *unary = (UnaryExpression *)node->data;
    if (unary->operator && strcmp(unary->operator, "&") == 0 && unary->operand &&
        unary->operand->type == AST_IDENTIFIER) {
      return (Identifier *)unary->operand->data;
    }
  }
  return NULL;
}

typedef struct {
  AdaptLocals locals;
  const FunctionDeclaration *fn;
} CAbiScope;

static void c_abi_thunk_walk(ASTNode *node, ASTNode **top_decls,
                             size_t top_count, ASTNode *program, Program *prog,
                             const CAbiScope *scope, int *had_error) {
  if (!node || *had_error) {
    return;
  }
  CAbiScope own = {{0}, NULL};
  if (node->type == AST_FUNCTION_DECLARATION && !scope && node->data) {
    FunctionDeclaration *fd = (FunctionDeclaration *)node->data;
    own.fn = fd;
    adapt_locals_collect(fd->body, &own.locals);
    scope = &own;
  }

  Identifier *taken = c_abi_taken_function(node);
  if (taken && taken->name &&
      !c_abi_name_is_local(scope ? &scope->locals : NULL, scope ? scope->fn : NULL,
                           taken->name)) {
    FunctionDeclaration *target =
        adapt_fn_index_find(top_decls, top_count, taken->name, -1);
    if (c_abi_function_needs_thunk(target)) {
      const char *thunk = c_abi_thunk_for(target, program, prog, had_error);
      if (thunk) {
        taken->name = (char *)string_intern(thunk);
      }
    }
  } else {
    int to_c = 0;
    const CallExpression *call = NULL;
    if (node->type == AST_FUNCTION_CALL && node->data) {
      call = (const CallExpression *)node->data;
      FunctionDeclaration *callee =
          call->function_name
              ? adapt_fn_index_find(top_decls, top_count, call->function_name, -1)
              : NULL;
      to_c = callee && (callee->is_extern || !callee->body);
    }
    for (size_t i = 0; i < node->child_count; i++) {
      ASTNode *child = node->children[i];
      if (to_c && c_abi_taken_function(child)) {
        continue;
      }
      c_abi_thunk_walk(child, top_decls, top_count, program, prog, scope,
                       had_error);
    }
  }
  free(own.locals.items);
}

int closure_adapt_program(ASTNode *program, ErrorReporter *reporter) {
  (void)reporter;
  if (!program || program->type != AST_PROGRAM)
    return 1;
  Program *prog = (Program *)program->data;
  if (!prog)
    return 1;

  if (!g_closures_continue) {
    g_adapt_counter = 0;
  }
  int had_error = 0;

  size_t whole_count = g_adapt_whole ? g_adapt_whole->declaration_count : 0;
  ASTNode **top_decls =
      malloc((prog->declaration_count + whole_count) * sizeof(ASTNode *));
  size_t top_count = 0;
  if (!top_decls && prog->declaration_count + whole_count > 0) {
    return 0;
  }
  for (size_t i = 0; i < prog->declaration_count; i++) {
    if (prog->declarations[i] &&
        prog->declarations[i]->type == AST_FUNCTION_DECLARATION) {
      top_decls[top_count++] = prog->declarations[i];
    }
  }
  for (size_t i = 0; i < whole_count; i++) {
    if (g_adapt_whole->declarations[i] &&
        g_adapt_whole->declarations[i]->type == AST_FUNCTION_DECLARATION) {
      top_decls[top_count++] = g_adapt_whole->declarations[i];
    }
  }

  AdaptCache cache = {0};
  adapt_fn_index_build(top_decls, top_count);

  for (size_t i = 0; i < prog->declaration_count; i++) {
    ASTNode *decl = prog->declarations[i];
    if (!decl)
      continue;
    if (decl->type == AST_FUNCTION_DECLARATION ||
        decl->type == AST_METHOD_DECLARATION) {
      adapt_process_fn(decl, top_decls, top_count, &cache, program, prog,
                       &had_error);
    } else if (decl->type == AST_STRUCT_DECLARATION) {
      StructDeclaration *sd = (StructDeclaration *)decl->data;
      for (size_t m = 0; sd && m < sd->method_count; m++)
        adapt_process_fn(sd->methods[m], top_decls, top_count, &cache,
                         program, prog, &had_error);
    } else if (decl->type == AST_IMPL_DECLARATION) {
      ImplDeclaration *id = (ImplDeclaration *)decl->data;
      for (size_t m = 0; id && m < id->method_count; m++)
        adapt_process_fn(id->methods[m], top_decls, top_count, &cache,
                         program, prog, &had_error);
    } else if (decl->type == AST_VAR_DECLARATION) {
      VarDeclaration *vd = (VarDeclaration *)decl->data;
      if (vd && vd->initializer) {
        adapt_wrap_if_needed(&vd->initializer, decl, vd->type_name, top_decls,
                             top_count, &cache, program, prog, &had_error);
      }
    }
  }

  if (!had_error && mtlc_target()->arch == MTLC_TARGET_ARCH_X86_64 &&
      mtlc_target()->os != MTLC_TARGET_OS_WINDOWS) {
    size_t written = prog->declaration_count;
    for (size_t i = 0; i < written; i++) {
      c_abi_thunk_walk(prog->declarations[i], top_decls, top_count, program,
                       prog, NULL, &had_error);
    }
  }

  adapt_fn_index_free();
  free(top_decls);
  adapt_cache_free(&cache);
  return had_error ? 0 : 1;
}

static size_t mono_base_type_length(const char *type_str) {
  size_t length = strlen(type_str);
  const char *bracket = strchr(type_str, '[');

  if (bracket) {
    length = (size_t)(bracket - type_str);
  }
  while (length > 0 && type_str[length - 1] == '*') {
    length--;
  }
  return length;
}

typedef struct {
  MonoContext *ctx;
  Program *prog;
  const char **names;
  size_t *places;
  size_t size;
  unsigned char *state;
  ASTNode **out;
  size_t out_count;
} MonoOrder;

static size_t mono_order_find(const MonoOrder *order, const char *name) {
  size_t h = mono_pointer_hash(name, order->size);
  while (order->names[h]) {
    if (order->names[h] == name) {
      return order->places[h];
    }
    h = (h + 1) & (order->size - 1);
  }
  return (size_t)-1;
}

static void mono_order_visit(MonoOrder *order, size_t index) {
  if (order->state[index]) {
    return;
  }
  order->state[index] = 1;
  ASTNode *decl = order->prog->declarations[index];
  StructDeclaration *sd = decl && decl->type == AST_STRUCT_DECLARATION
                              ? (StructDeclaration *)decl->data
                              : NULL;
  for (size_t f = 0; sd && f < sd->field_count; f++) {
    const char *field_type = sd->field_types[f];
    size_t base_length = field_type ? mono_base_type_length(field_type) : 0;
    if (base_length == 0) {
      continue;
    }
    char *base = malloc(base_length + 1);
    if (!base) {
      continue;
    }
    memcpy(base, field_type, base_length);
    base[base_length] = '\0';
    const char *key = string_intern(base);
    free(base);
    long slot = key ? mono_instance_table_get(order->ctx, key) : 0;
    if (slot <= 0 || !order->ctx->instances[slot - 1].emitted) {
      continue;
    }
    GenericDef *def =
        find_generic_def(order->ctx, order->ctx->instances[slot - 1].generic_name);
    if (!def || !def->is_struct) {
      continue;
    }
    size_t declared_at = mono_order_find(order, key);
    if (declared_at != (size_t)-1 && declared_at != index) {
      mono_order_visit(order, declared_at);
    }
  }
  order->state[index] = 2;
  order->out[order->out_count++] = decl;
}

static void mono_order_instantiations_before_use(MonoContext *ctx,
                                                 Program *prog) {
  if (!ctx || !prog || ctx->instance_count == 0 ||
      prog->declaration_count == 0) {
    return;
  }
  MonoOrder order = {0};
  size_t n = prog->declaration_count;
  order.ctx = ctx;
  order.prog = prog;
  order.size = 64;
  while (order.size < n * 2) {
    order.size *= 2;
  }
  order.names = calloc(order.size, sizeof(char *));
  order.places = calloc(order.size, sizeof(size_t));
  order.state = calloc(n, 1);
  order.out = malloc(n * sizeof(ASTNode *));
  if (!order.names || !order.places || !order.state || !order.out) {
    free(order.names);
    free(order.places);
    free(order.state);
    free(order.out);
    return;
  }
  for (size_t i = 0; i < n; i++) {
    ASTNode *decl = prog->declarations[i];
    StructDeclaration *sd = decl && decl->type == AST_STRUCT_DECLARATION
                                ? (StructDeclaration *)decl->data
                                : NULL;
    const char *key = sd && sd->name ? string_intern(sd->name) : NULL;
    if (!key) {
      continue;
    }
    size_t h = mono_pointer_hash(key, order.size);
    while (order.names[h] && order.names[h] != key) {
      h = (h + 1) & (order.size - 1);
    }
    if (!order.names[h]) {
      order.names[h] = key;
      order.places[h] = i;
    }
  }
  for (size_t i = 0; i < n; i++) {
    mono_order_visit(&order, i);
  }
  memcpy(prog->declarations, order.out, n * sizeof(ASTNode *));
  free(order.names);
  free(order.places);
  free(order.state);
  free(order.out);
}

static ASTNode **g_mono_retained = NULL;
static size_t g_mono_retained_count = 0;
static Instantiation *g_mono_pending = NULL;
static size_t g_mono_pending_count = 0;

static void mono_keep_pending(const Instantiation *instance) {
  Instantiation *grown = realloc(
      g_mono_pending, (g_mono_pending_count + 1) * sizeof(Instantiation));
  if (!grown) {
    return;
  }
  g_mono_pending = grown;
  Instantiation *kept = &g_mono_pending[g_mono_pending_count++];
  memset(kept, 0, sizeof(*kept));
  kept->generic_name = strdup(instance->generic_name);
  kept->type_arg_count = instance->type_arg_count;
  kept->location = instance->location;
  kept->type_args = calloc(instance->type_arg_count + 1, sizeof(char *));
  for (size_t i = 0; kept->type_args && i < instance->type_arg_count; i++) {
    kept->type_args[i] = strdup(instance->type_args[i]);
  }
}

static void mono_retain(ASTNode *decl) {
  for (size_t i = 0; i < g_mono_retained_count; i++) {
    if (g_mono_retained[i] == decl) {
      return;
    }
  }
  ASTNode **grown = realloc(g_mono_retained,
                            (g_mono_retained_count + 1) * sizeof(ASTNode *));
  if (grown) {
    g_mono_retained = grown;
    g_mono_retained[g_mono_retained_count++] = decl;
  }
}

static const char *mono_decl_name(const ASTNode *decl) {
  if (decl->type == AST_STRUCT_DECLARATION && decl->data) {
    return ((const StructDeclaration *)decl->data)->name;
  }
  if (decl->type == AST_FUNCTION_DECLARATION && decl->data) {
    return ((const FunctionDeclaration *)decl->data)->name;
  }
  return NULL;
}

static int mono_program_declares(const Program *program, const char *name) {
  for (size_t i = 0; i < program->declaration_count; i++) {
    const ASTNode *decl = program->declarations[i];
    const char *held = decl ? mono_decl_name(decl) : NULL;
    if (held && strcmp(held, name) == 0) {
      return 1;
    }
  }
  return 0;
}

int monomorphize_revisit(ASTNode *whole, ErrorReporter *reporter) {
  Program *prog = (Program *)whole->data;
  MonoContext ctx = {0};
  int success = 1;
  ASTNode *holder = ast_create_node(AST_PROGRAM, whole->location);
  Program *held = calloc(1, sizeof(Program));
  if (!holder || !held) {
    return 0;
  }
  held->declarations = g_mono_retained;
  held->declaration_count = g_mono_retained_count;
  holder->data = held;
  ctx.reporter = reporter;
  ctx.has_operators = overloads_declare_operators(prog);
  collect_generic_defs(holder, &ctx);
  if (ctx.had_error || ctx.def_count == 0) {
    return !ctx.had_error;
  }
  ctx.module = prog;
  if (!mono_infer_type_args(&ctx, whole)) {
    return 0;
  }
  collect_type_instantiations(whole, &ctx);
  for (size_t i = 0; i < g_mono_pending_count; i++) {
    mono_add_instantiation(&ctx, g_mono_pending[i].generic_name,
                           g_mono_pending[i].type_args,
                           g_mono_pending[i].type_arg_count,
                           g_mono_pending[i].location);
  }
  size_t processed = 0;
  while (processed < ctx.instance_count) {
    size_t current = ctx.instance_count;
    for (size_t i = processed; i < current; i++) {
      if (!mono_emit_instantiation(&ctx, prog, whole, i, &success) || !success) {
        return 0;
      }
    }
    processed = current;
  }
  rewrite_generic_references(whole, &ctx);
  mono_order_instantiations_before_use(&ctx, prog);
  size_t kept = 0;
  for (size_t i = 0; i < prog->declaration_count; i++) {
    ASTNode *decl = prog->declarations[i];
    const char *name = decl ? mono_decl_name(decl) : NULL;
    int duplicate = 0;
    for (size_t k = 0; name && k < ctx.instance_count && !duplicate; k++) {
      if (ctx.instances[k].mangled_name &&
          strcmp(ctx.instances[k].mangled_name, name) == 0) {
        for (size_t earlier = 0; earlier < kept && !duplicate; earlier++) {
          const char *other = mono_decl_name(prog->declarations[earlier]);
          duplicate = other && strcmp(other, name) == 0;
        }
      }
    }
    if (!duplicate) {
      prog->declarations[kept++] = decl;
    }
  }
  prog->declaration_count = kept;
  free(whole->children);
  whole->children = NULL;
  whole->child_count = 0;
  whole->child_capacity = 0;
  whole->child_capacity_owner = NULL;
  for (size_t i = 0; i < kept; i++) {
    ast_add_child(whole, prog->declarations[i]);
  }
  free(ctx.decl_slots);
  return !ctx.had_error;
}

int monomorphize_generated(ASTNode *fragment, ASTNode *whole,
                           ErrorReporter *reporter, int *new_generics) {
  Program *prog = (Program *)fragment->data;
  Program *whole_prog = (Program *)whole->data;
  size_t own_count = prog->declaration_count;
  size_t retained_count = g_mono_retained_count;
  size_t kept = 0;
  int ok = 1;
  ASTNode **own = malloc((own_count + 1) * sizeof(ASTNode *));
  ASTNode **joined =
      malloc((own_count + retained_count + 1) * sizeof(ASTNode *));
  if (!own || !joined) {
    return 0;
  }
  memcpy(own, prog->declarations, own_count * sizeof(ASTNode *));
  memcpy(joined, g_mono_retained, retained_count * sizeof(ASTNode *));
  memcpy(joined + retained_count, own, own_count * sizeof(ASTNode *));
  free(prog->declarations);
  prog->declarations = joined;
  prog->declaration_count = own_count + retained_count;
  ok = monomorphize_program(fragment, reporter);
  *new_generics = g_mono_retained_count > retained_count;
  if (ok) {
    for (size_t i = 0; i < prog->declaration_count; i++) {
      ASTNode *decl = prog->declarations[i];
      int was_own = 0;
      int was_retained = 0;
      const char *name = decl ? mono_decl_name(decl) : NULL;
      for (size_t k = 0; k < own_count && !was_own; k++) {
        was_own = own[k] == decl;
      }
      for (size_t k = 0; k < g_mono_retained_count && !was_retained; k++) {
        was_retained = g_mono_retained[k] == decl;
      }
      if (was_retained ||
          (!was_own && name && mono_program_declares(whole_prog, name))) {
        continue;
      }
      prog->declarations[kept++] = decl;
    }
    prog->declaration_count = kept;
    free(fragment->children);
    fragment->children = NULL;
    fragment->child_count = 0;
    fragment->child_capacity = 0;
    fragment->child_capacity_owner = NULL;
    for (size_t i = 0; i < kept; i++) {
      ast_add_child(fragment, prog->declarations[i]);
    }
    g_closures_continue = 1;
    g_adapt_whole = whole_prog;
    ok = closure_convert_program(fragment, reporter) &&
         closure_adapt_program(fragment, reporter);
    g_closures_continue = 0;
    g_adapt_whole = NULL;
  }
  free(own);
  return ok;
}

static int mono_infer_with_generic_methods(MonoContext *ctx, ASTNode *program) {
  for (int round = 0; round < 8; round++) {
    ctx->generic_method_rewrites = 0;
    ctx->unknown_receivers = 0;
    ctx->generic_method_pass = 1;
    if (!mono_rewrite_trait_method_calls(ctx, program)) {
      ctx->generic_method_pass = 0;
      return 0;
    }
    ctx->generic_method_pass = 0;
    ctx->bindings_stated = 0;
    if (!mono_infer_type_args(ctx, program)) {
      return 0;
    }
    if (ctx->generic_method_rewrites == 0 &&
        (ctx->unknown_receivers == 0 || ctx->bindings_stated == 0)) {
      break;
    }
  }
  return 1;
}

static int mono_emit_pending(MonoContext *ctx, Program *prog, ASTNode *program,
                             size_t *emitted, int *success) {
  while (*emitted < ctx->instance_count) {
    size_t index = (*emitted)++;
    if (!mono_emit_instantiation(ctx, prog, program, index, success) ||
        !*success) {
      return 0;
    }
  }
  return 1;
}

int monomorphize_program(ASTNode *program, ErrorReporter *reporter) {
  if (!program || program->type != AST_PROGRAM)
    return 1;

  Program *prog = (Program *)program->data;
  if (!prog)
    return 1;

  if (!generic_forms_settle(program, reporter) || !overloads_separate(program))
    return 0;

  MonoContext ctx = {0};
  int success = 1;
  ctx.reporter = reporter;
  ctx.has_operators = overloads_declare_operators(prog);

  collect_generic_defs(program, &ctx);
  if (ctx.had_error) {
    success = 0;
    goto cleanup;
  }

  if (!mono_emit_impl_method_functions(&ctx, program)) {
    success = 0;
    goto cleanup;
  }

  ctx.module = prog;
  if (!mono_infer_with_generic_methods(&ctx, program)) {
    success = 0;
    goto cleanup;
  }

  size_t emitted = 0;
  for (int pass = 0; pass < 64; pass++) {
    size_t known = ctx.instance_count;
    if (ctx.def_count > 0) {
      collect_type_instantiations(program, &ctx);
      if (!mono_emit_pending(&ctx, prog, program, &emitted, &success)) {
        goto cleanup;
      }
      rewrite_generic_references(program, &ctx);
    }
    if (pass > 0 && ctx.instance_count == known) {
      break;
    }
    if (!mono_rewrite_trait_method_calls(&ctx, program)) {
      success = 0;
      goto cleanup;
    }
  }
  if (ctx.def_count > 0) {
    mono_order_instantiations_before_use(&ctx, prog);
  }

  if (!mono_lift_struct_methods(&ctx, prog, program)) {
    success = 0;
    goto cleanup;
  }

  size_t write_idx = 0;
  for (size_t i = 0; i < prog->declaration_count; i++) {
    ASTNode *decl = prog->declarations[i];
    int is_generic = 0;
    int is_compile_time_trait_decl = 0;

    if (decl && decl->type == AST_STRUCT_DECLARATION) {
      StructDeclaration *sd = (StructDeclaration *)decl->data;
      if (sd && sd->type_param_count > 0)
        is_generic = 1;
    } else if (decl && decl->type == AST_FUNCTION_DECLARATION) {
      FunctionDeclaration *fd = (FunctionDeclaration *)decl->data;
      if (fd && fd->type_param_count > 0)
        is_generic = 1;
    } else if (decl &&
               (decl->type == AST_TRAIT_DECLARATION ||
                decl->type == AST_IMPL_DECLARATION)) {
      is_compile_time_trait_decl = 1;
      if (decl->type == AST_TRAIT_DECLARATION && decl->data &&
          ((TraitDeclaration *)decl->data)->meta_decorator_count > 0) {
        TraitDeclaration *td = (TraitDeclaration *)decl->data;
        is_compile_time_trait_decl = 0;
        td->implementors = calloc(ctx.impl_count + 1, sizeof(char *));
        td->implementor_count = 0;
        for (size_t k = 0; td->implementors && k < ctx.impl_count; k++) {
          if (ctx.impls[k].trait_name &&
              strcmp(ctx.impls[k].trait_name, td->name) == 0) {
            td->implementors[td->implementor_count++] =
                strdup(ctx.impls[k].for_type_name);
          }
        }
      }
    }

    if (is_generic || is_compile_time_trait_decl ||
        (decl && decl->type == AST_TRAIT_DECLARATION)) {
      mono_retain(decl);
    }
    if (!is_generic && !is_compile_time_trait_decl) {
      prog->declarations[write_idx++] = decl;
    }
  }
  prog->declaration_count = write_idx;

cleanup:
  free(ctx.decl_slots);
  for (size_t i = 0; i < ctx.trait_count; i++) {
    free(ctx.traits[i].name);
  }
  free(ctx.traits);

  for (size_t i = 0; i < ctx.impl_count; i++) {
    free(ctx.impls[i].trait_name);
    free(ctx.impls[i].for_type_name);
  }
  free(ctx.impls);

  for (size_t i = 0; i < ctx.def_count; i++) {
    free(ctx.defs[i].name);
    for (size_t j = 0; j < ctx.defs[i].type_param_count; j++)
      free(ctx.defs[i].type_params[j]);
    free(ctx.defs[i].type_params);
    for (size_t j = 0; j < ctx.defs[i].type_param_count; j++)
      free(ctx.defs[i].type_param_traits[j]);
    free(ctx.defs[i].type_param_traits);
  }
  free(ctx.defs);

  for (size_t i = 0; i < ctx.instance_count; i++) {
    if (!ctx.instances[i].emitted) {
      mono_keep_pending(&ctx.instances[i]);
    }
    free(ctx.instances[i].generic_name);
    free(ctx.instances[i].mangled_name);
    for (size_t j = 0; j < ctx.instances[i].type_arg_count; j++)
      free(ctx.instances[i].type_args[j]);
    free(ctx.instances[i].type_args);
  }
  free(ctx.instances);
  free(ctx.enum_uses);
  free(ctx.instance_keys);
  free(ctx.instance_slots);
  free(ctx.recorded_uses);

  return success && !ctx.had_error;
}
